// IR-level tests of the optional shader optimization passes (step 5.6): every rewrite each pass
// makes, and the cases it must leave alone.
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/DeadCodeElimination.h"
#include "graphics/shader/recompiler/ir/passes/LaunchedLaneFolding.h"
#include "graphics/shader/recompiler/ir/passes/Optimizations.h"
#include "graphics/shader/recompiler/ir/passes/PrivateLaneSlots.h"
#include "graphics/shader/recompiler/ir/passes/SelectForwarding.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace Libs::Graphics::ShaderRecompiler::IR;
using Libs::Graphics::ShaderType;

namespace {

void Check(bool condition, const char* message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

struct Fixture {
	Program program;
	Block*  block = nullptr;

	Fixture() {
		program.stage           = Libs::Graphics::ShaderType::Compute;
		program.user_data_count = 64;
		block                   = AddBlock();
	}

	Block* AddBlock() {
		auto  storage = std::make_unique<Block>();
		auto* result  = storage.get();
		program.block_storage.push_back(std::move(storage));
		program.blocks.push_back(result);
		result->id = static_cast<uint32_t>(program.blocks.size() - 1u);
		return result;
	}

	Value Emit(ValueOpcode opcode, std::initializer_list<Value> args = {}, uint64_t flags = 0,
	           Block* destination = nullptr) {
		auto& inst = (destination != nullptr ? destination : block)->AppendNewInst(opcode, args, flags);
		return Value(&inst);
	}

	// Keeps a value alive the way a store does.
	void Use(Value value, Block* destination = nullptr) {
		Emit(ValueOpcode::ReferenceU32, {value}, 0, destination);
	}

	void Simplify() {
		RemoveIdentities(program);
		EliminateDeadCode(program.blocks);
	}

	[[nodiscard]] size_t Count(ValueOpcode opcode) const {
		size_t count = 0;
		for (const auto* each: program.blocks)
			for (const auto& inst: *each)
				count += inst.GetOpcode() == opcode ? 1u : 0u;
		return count;
	}
};

Value UserData(Fixture& fixture, uint32_t index, Block* block = nullptr) {
	return fixture.Emit(ValueOpcode::GetUserData, {Value(static_cast<ScalarReg>(index))}, 0, block);
}

// Launched-lane folding: the vertex-shader entry test lane < popcount(Ballot(true)), built from
// ESVertCount as ~0 >> ((0 - (count | 1 << 28)) & 63) and a per-lane bit test.
struct LaneTestShape {
	ShaderType stage          = ShaderType::Vertex;
	uint32_t   wave_size      = 64;
	bool       ballot_true    = true;
	bool       ballot_late    = false; // ballot evaluated after a branch instead of in the entry block
	uint32_t   merged_bits    = 1u << 28u;
	bool       merge          = true;
	bool       swap_halves    = false;
	bool       commuted       = false;
	bool       subtract_64    = false; // ~0 >> (64 - (count & low_bits)), the other guest form
	uint32_t   low_bits       = 0xffu;
	bool       from_64        = true; // KYTY_SHADER_OPT_LANES_64
};

struct LaneTestResult {
	uint32_t folded;
	size_t   compares;
	size_t   wide_shifts;
	size_t   ballots;
};

LaneTestResult RunLaneTest(const LaneTestShape& shape) {
	Fixture f;
	f.program.stage     = shape.stage;
	f.program.wave_size = shape.wave_size;
	auto* entry         = f.block;
	auto* body          = f.AddBlock();
	entry->AddBranch(body);
	auto*      ballot_block = shape.ballot_late ? body : entry;
	const auto predicate    = shape.ballot_true ? Value(true) : f.Emit(ValueOpcode::SLessThan32, {UserData(f, 1), Value(0u)});
	const auto ballot       = f.Emit(ValueOpcode::Ballot, {predicate}, 0, ballot_block);
	const auto lo_count = f.Emit(ValueOpcode::BitCount32, {f.Emit(ValueOpcode::CompositeExtractU32x4, {ballot, Value(0u)}, 0, ballot_block)}, 0, ballot_block);
	const auto hi_count = f.Emit(ValueOpcode::BitCount32, {f.Emit(ValueOpcode::CompositeExtractU32x4, {ballot, Value(1u)}, 0, ballot_block)}, 0, ballot_block);
	auto count = f.Emit(ValueOpcode::IAdd32, {shape.commuted ? hi_count : lo_count, shape.commuted ? lo_count : hi_count}, 0, ballot_block);
	if (shape.merge) {
		count = shape.commuted ? f.Emit(ValueOpcode::BitwiseOr32, {Value(shape.merged_bits), count}, 0, ballot_block)
		                       : f.Emit(ValueOpcode::BitwiseOr32, {count, Value(shape.merged_bits)}, 0, ballot_block);
	}
	// The guest computes the mask after the branch, from the value it kept in s3.
	if (shape.subtract_64) {
		count = shape.commuted ? f.Emit(ValueOpcode::BitwiseAnd32, {Value(shape.low_bits), count}, 0, body)
		                       : f.Emit(ValueOpcode::BitwiseAnd32, {count, Value(shape.low_bits)}, 0, body);
	}
	const auto negative = f.Emit(ValueOpcode::ISub32, {Value(shape.subtract_64 ? 64u : 0u), count}, 0, body);
	const auto mask     = f.Emit(ValueOpcode::ShiftRightLogical64, {Value(~uint64_t {0}), negative}, 0, body);
	const auto lo       = f.Emit(ValueOpcode::CompositeExtractU64, {mask, Value(shape.swap_halves ? 1u : 0u)}, 0, body);
	const auto hi       = f.Emit(ValueOpcode::CompositeExtractU64, {mask, Value(shape.swap_halves ? 0u : 1u)}, 0, body);
	const auto lane     = f.Emit(ValueOpcode::LaneId, {}, 0, body);
	const auto low_half = f.Emit(ValueOpcode::ULessThan32, {lane, Value(32u)}, 0, body);
	const auto word     = f.Emit(ValueOpcode::SelectU32, {low_half, lo, hi}, 0, body);
	const auto amount   = f.Emit(ValueOpcode::BitwiseAnd32, {shape.commuted ? Value(31u) : lane, shape.commuted ? lane : Value(31u)}, 0, body);
	const auto shifted  = f.Emit(ValueOpcode::ShiftRightLogical32, {word, amount}, 0, body);
	const auto bit      = f.Emit(ValueOpcode::BitwiseAnd32, {shape.commuted ? Value(1u) : shifted, shape.commuted ? shifted : Value(1u)}, 0, body);
	const auto active   = f.Emit(ValueOpcode::INotEqual32, {shape.commuted ? Value(0u) : bit, shape.commuted ? bit : Value(0u)}, 0, body);
	// An EXEC-masked VGPR write: the select keeps the old value in lanes the test rejects.
	const auto written  = f.Emit(ValueOpcode::SelectU32, {active, UserData(f, 2, body), UserData(f, 3, body)}, 0, body);
	f.Use(written, body);
	const auto folded = FoldLaunchedLaneTests(f.program, shape.from_64);
	f.Simplify();
	return {folded, f.Count(ValueOpcode::INotEqual32), f.Count(ValueOpcode::ShiftRightLogical64), f.Count(ValueOpcode::Ballot)};
}

// The entry test folds to true, and the mask arithmetic and the ballot become dead.
void TestLaunchedLaneFold() {
	const auto result = RunLaneTest({});
	Check(result.folded == 1u, "lanes: test folded");
	Check(result.compares == 0u && result.wide_shifts == 0u && result.ballots == 0u, "lanes: mask arithmetic removed");
	LaneTestShape commuted;
	commuted.commuted = true;
	Check(RunLaneTest(commuted).folded == 1u, "lanes: commuted operands folded");
	LaneTestShape plain;
	plain.merge = false;
	Check(RunLaneTest(plain).folded == 1u, "lanes: count without merged bits folded");
	LaneTestShape aligned;
	aligned.merged_bits = 0x40u;
	Check(RunLaneTest(aligned).folded == 1u, "lanes: merged bits above the shift range folded");
	LaneTestShape negated;
	negated.from_64 = false;
	Check(RunLaneTest(negated).folded == 1u, "lanes: 0 - count folded without the 64 form");
	LaneTestShape wide;
	wide.subtract_64       = true;
	const auto wide_result = RunLaneTest(wide);
	Check(wide_result.folded == 1u && wide_result.wide_shifts == 0u && wide_result.ballots == 0u,
	      "lanes: 64 - (count & 0xff) folded");
	wide.commuted = true;
	Check(RunLaneTest(wide).folded == 1u, "lanes: commuted 64 - (count & 0xff) folded");
}

// Anything that is not that exact test, or not a wave64 vertex shader, is left alone.
void TestLaunchedLaneKept() {
	const auto kept = [](const LaneTestShape& shape, const char* message) {
		const auto result = RunLaneTest(shape);
		Check(result.folded == 0u && result.compares == 1u && result.ballots == 1u, message);
	};
	LaneTestShape shape;
	shape.stage = ShaderType::Pixel;
	kept(shape, "lanes: pixel shader kept");
	shape           = {};
	shape.wave_size = 32;
	kept(shape, "lanes: wave32 kept");
	shape             = {};
	shape.ballot_true = false;
	kept(shape, "lanes: ballot of a predicate kept");
	shape             = {};
	shape.ballot_late = true;
	kept(shape, "lanes: ballot outside the entry block kept");
	shape             = {};
	shape.merged_bits = (1u << 28u) | 1u;
	kept(shape, "lanes: merged bits inside the shift range kept");
	shape             = {};
	shape.swap_halves = true;
	kept(shape, "lanes: swapped mask halves kept");
	shape             = {};
	shape.subtract_64 = true;
	shape.from_64     = false;
	kept(shape, "lanes: 64 - (count & 0xff) kept with the switch off");
	shape.from_64     = true;
	shape.low_bits    = 0x3fu;
	kept(shape, "lanes: 64 - (count & 0x3f) kept");
	shape.low_bits    = 0xffu;
	shape.merged_bits = 0x80u;
	kept(shape, "lanes: merged bits inside the count byte kept");
	shape.merged_bits = 1u << 28u;
	shape.ballot_late = true;
	kept(shape, "lanes: 64 form, ballot outside the entry block kept");
}

// Select(a, x, y) read under b && a, or by an access predicated by it, reads x. Each user that does
// not imply a keeps it.
enum class SelectUser : uint32_t {
	And,         // Select(b && a, value + 1, old)
	Nested,      // Select(b, Select(a, value + 1, old), old2)
	Load,        // LoadBufferU32 at that address, predicated by b && a
	StoreData,   // StoreBufferU32 of it, predicated by b && a
	AtomicData,  // BufferAtomicUMin32 of it, predicated by b && a
	AndTerm,     // a && (value < 5) as a condition
	FirstTerm,   // (value < 5) && a: the first term guards the second, not the reverse
	Vote,        // Select(Vote(a), value + 1, old)
	Other,       // Select(b, value + 1, old)
	Descriptor,  // the resource operand of a predicated load
	Phi,         // a Phi read under a
	Shuffle,     // another lane reads it
	TwoUsers,    // And, and a plain use
};

size_t RunDemandedSelect(SelectUser user) {
	Fixture     f;
	const auto  a     = f.Emit(ValueOpcode::SLessThan32, {UserData(f, 0), Value(7u)});
	const auto  b     = f.Emit(ValueOpcode::SLessThan32, {UserData(f, 1), Value(9u)});
	const auto  old   = UserData(f, 2);
	const auto  other = UserData(f, 3);
	const auto  x     = f.Emit(ValueOpcode::IAdd32, {UserData(f, 4), Value(3u)});
	const auto  value = f.Emit(ValueOpcode::SelectU32, {a, x, other});
	const auto  both  = f.Emit(ValueOpcode::LogicalAnd, {b, a});
	const auto  next  = [&] { return f.Emit(ValueOpcode::IAdd32, {value, Value(1u)}); };
	const auto  buffer = [&](Value word) {
		return f.Emit(ValueOpcode::GetBufferResource, {word, Value(0u), Value(0u), Value(0u)});
	};
	const auto keep = [&](Value condition) { f.Use(f.Emit(ValueOpcode::SelectU32, {condition, next(), old})); };
	switch (user) {
		case SelectUser::And: keep(both); break;
		case SelectUser::Nested:
			f.Use(f.Emit(ValueOpcode::SelectU32,
			             {b, f.Emit(ValueOpcode::SelectU32, {a, next(), old}), UserData(f, 5)}));
			break;
		case SelectUser::Load:
			f.Use(f.Emit(ValueOpcode::LoadBufferU32, {buffer(Value(0u)), next(), Value(0u), Value(0u), both}));
			break;
		case SelectUser::StoreData:
			f.Emit(ValueOpcode::StoreBufferU32, {buffer(Value(0u)), Value(0u), Value(0u), Value(0u), next(), both});
			break;
		case SelectUser::AtomicData:
			f.Emit(ValueOpcode::BufferAtomicUMin32,
			       {buffer(Value(0u)), Value(0u), Value(0u), Value(0u), next(), both});
			break;
		case SelectUser::AndTerm:
		case SelectUser::FirstTerm: {
			const auto term = f.Emit(ValueOpcode::SLessThan32, {value, Value(5u)});
			f.Use(f.Emit(ValueOpcode::SelectU32,
			             {user == SelectUser::AndTerm ? f.Emit(ValueOpcode::LogicalAnd, {a, term})
			                                          : f.Emit(ValueOpcode::LogicalAnd, {term, a}),
			              UserData(f, 6), UserData(f, 7)}));
			break;
		}
		case SelectUser::Vote: keep(f.Emit(ValueOpcode::ConditionRef, {a})); break;
		case SelectUser::Other: keep(b); break;
		case SelectUser::Descriptor:
			f.Use(f.Emit(ValueOpcode::LoadBufferU32, {buffer(next()), Value(0u), Value(0u), Value(0u), both}));
			break;
		case SelectUser::Phi: {
			auto* join = f.AddBlock();
			f.block->AddBranch(join);
			auto& phi = join->AppendNewInst(ValueOpcode::Phi, {}, static_cast<uint64_t>(Type::U32));
			phi.AddPhiOperand(f.block, next());
			f.Use(f.Emit(ValueOpcode::SelectU32, {a, Value(&phi), old}, 0, join), join);
			break;
		}
		case SelectUser::Shuffle:
			f.Use(f.Emit(ValueOpcode::SelectU32,
			             {a, f.Emit(ValueOpcode::ReadLane, {next(), Value(0u)}), old}));
			break;
		case SelectUser::TwoUsers:
			keep(both);
			f.Use(value);
			break;
	}
	ForwardDemandedSelects(f.program.blocks);
	f.Simplify();
	size_t reads = 0;
	for (const auto* block: f.program.blocks) {
		for (const auto& inst: *block) {
			reads += inst.GetOpcode() == ValueOpcode::SelectU32 && inst.Arg(0) == a && inst.Arg(1) == x;
		}
	}
	return reads;
}

void TestDemandedSelects() {
	Check(RunDemandedSelect(SelectUser::And) == 0u, "demand: select under a wider condition");
	Check(RunDemandedSelect(SelectUser::Nested) == 0u, "demand: nested selects");
	Check(RunDemandedSelect(SelectUser::Load) == 0u, "demand: predicated load address");
	Check(RunDemandedSelect(SelectUser::StoreData) == 0u, "demand: predicated store data");
	Check(RunDemandedSelect(SelectUser::AtomicData) == 0u, "demand: predicated atomic data");
	Check(RunDemandedSelect(SelectUser::AndTerm) == 0u, "demand: second term of a logical and");
	Check(RunDemandedSelect(SelectUser::FirstTerm) == 1u, "demand: first term kept");
	Check(RunDemandedSelect(SelectUser::Vote) == 1u, "demand: wave vote kept");
	Check(RunDemandedSelect(SelectUser::Other) == 1u, "demand: unrelated condition kept");
	Check(RunDemandedSelect(SelectUser::Descriptor) == 1u, "demand: descriptor word kept");
	Check(RunDemandedSelect(SelectUser::Phi) == 1u, "demand: value carried by a Phi kept");
	Check(RunDemandedSelect(SelectUser::Shuffle) == 1u, "demand: value another lane reads kept");
	Check(RunDemandedSelect(SelectUser::TwoUsers) == 1u, "demand: select with an unguarded use kept");
}

// A store and a load at 4 * LaneId + offset in a private LDS array of `dwords` words.
struct LaneSlotShape {
	ShaderType   stage     = ShaderType::Pixel;
	uint32_t     dwords    = 128;
	uint32_t     offset    = 256;
	uint32_t     shift     = 2;
	bool         lane      = true;               // false: another per-invocation value
	ResourceKind extra     = ResourceKind::None; // one more access of this kind, unknown address
	uint32_t     secondary = 0;
};

uint32_t RunLaneSlots(const LaneSlotShape& shape) {
	Fixture f;
	f.program.stage   = shape.stage;
	const auto memory = [&](ResourceKind kind, uint32_t offset) {
		MemoryInfo info;
		info.kind             = kind;
		info.offset           = offset;
		info.secondary_offset = shape.secondary;
		f.program.memory_info.push_back(info);
		return static_cast<uint64_t>(f.program.memory_info.size() - 1u);
	};
	const auto lane    = shape.lane ? f.Emit(ValueOpcode::LaneId) : UserData(f, 0);
	const auto address = f.Emit(ValueOpcode::ShiftLeftLogical32, {lane, Value(shape.shift)});
	const auto store   = f.Emit(ValueOpcode::WriteSharedU32, {address, UserData(f, 1), Value(true)},
	                            memory(ResourceKind::Lds, 0));
	const auto load    = f.Emit(ValueOpcode::LoadSharedU32, {address, Value(true)},
	                            memory(ResourceKind::Lds, shape.offset));
	f.Use(load);
	if (shape.extra != ResourceKind::None) {
		f.Use(f.Emit(ValueOpcode::LoadSharedU32, {UserData(f, 2), Value(true)}, memory(shape.extra, 0)));
	}
	const auto folded   = FoldPrivateLaneSlots(f.program, shape.dwords);
	const bool constant = store.Instruction()->Arg(0).IsImmediate() &&
	                      load.Instruction()->Arg(0).IsImmediate();
	Check(constant == (folded != 0u), "lane slots: reported accesses");
	return folded;
}

void TestPrivateLaneSlots() {
	Check(RunLaneSlots({}) == 2u, "lane slots: pixel shader folded");
	LaneSlotShape shape;
	shape.stage = ShaderType::Vertex;
	Check(RunLaneSlots(shape) == 2u, "lane slots: vertex shader folded");
	shape       = {};
	shape.extra = ResourceKind::Gds;
	Check(RunLaneSlots(shape) == 2u, "lane slots: GDS access ignored");
	const auto kept = [](const LaneSlotShape& each, const char* message) {
		Check(RunLaneSlots(each) == 0u, message);
	};
	shape       = {};
	shape.stage = ShaderType::Compute;
	kept(shape, "lane slots: shared LDS kept");
	shape        = {};
	shape.dwords = 127;
	kept(shape, "lane slots: lane 63 out of bounds kept");
	shape       = {};
	shape.shift = 3;
	kept(shape, "lane slots: other stride kept");
	shape      = {};
	shape.lane = false;
	kept(shape, "lane slots: other index kept");
	shape       = {};
	shape.extra = ResourceKind::Lds;
	kept(shape, "lane slots: unknown LDS address kept");
	shape           = {};
	shape.secondary = 4;
	kept(shape, "lane slots: paired access kept");
	shape        = {};
	shape.offset = 254;
	kept(shape, "lane slots: unaligned offset kept");
}

// Dead-code elimination: a program with nothing dead is left as it is, and dead values (a chain
// across blocks and a Phi cycle) still go.
void TestDeadCode() {
	Check(HasSideEffects(ValueOpcode::ReferenceU32) && !HasSideEffects(ValueOpcode::IAdd32),
	      "dce: side-effect table");

	Fixture f;
	auto*      body = f.AddBlock();
	const auto data = UserData(f, 0);
	const auto sum  = f.Emit(ValueOpcode::IAdd32, {data, Value(1u)});
	f.Use(f.Emit(ValueOpcode::IMul32, {sum, data}, 0, body), body);
	EliminateDeadCode(f.program.blocks);
	Check(f.Count(ValueOpcode::IAdd32) == 1 && f.Count(ValueOpcode::IMul32) == 1 &&
	          f.Count(ValueOpcode::ReferenceU32) == 1 && sum.Instruction()->UseCount() == 1 &&
	          data.Instruction()->UseCount() == 2,
	      "dce: all-live program kept");

	const auto dead = f.Emit(ValueOpcode::IAdd32, {data, Value(2u)});
	f.Emit(ValueOpcode::IMul32, {dead, dead}, 0, body);
	auto& phi = *f.Emit(ValueOpcode::Phi, {}, 0, body).Instruction();
	const auto step = f.Emit(ValueOpcode::IAdd32, {Value(&phi), Value(1u)}, 0, body);
	phi.AddPhiOperand(f.block, data);
	phi.AddPhiOperand(body, step);
	EliminateDeadCode(f.program.blocks);
	Check(f.Count(ValueOpcode::IAdd32) == 1 && f.Count(ValueOpcode::IMul32) == 1 &&
	          f.Count(ValueOpcode::Phi) == 0 && data.Instruction()->UseCount() == 2,
	      "dce: dead chain and Phi cycle removed");

	// A value read only by a retained instruction outside the blocks stays, with its operands.
	const auto kept    = f.Emit(ValueOpcode::IAdd32, {data, Value(3u)});
	const auto product = f.Emit(ValueOpcode::IMul32, {kept, kept}, 0, body);
	auto&      root    = f.program.value_storage.emplace_back(ValueOpcode::ReferenceU32);
	root.SetArg(0, product);
	EliminateDeadCode(f.program.blocks);
	Check(f.Count(ValueOpcode::IAdd32) == 2 && f.Count(ValueOpcode::IMul32) == 2 &&
	          kept.Instruction()->UseCount() == 2,
	      "dce: operands of a retained instruction kept");
	root.Invalidate();
}

// IR validation: dominance on a CFG of more than 64 blocks (a straight run, then a diamond).
void TestValidationDominance() {
	enum class Shape { Valid, DefinitionInArm, UseBeforeDefinition };
	const auto fails = [](Shape shape) {
		Fixture f;
		auto*      tail   = f.block;
		const auto branch = [](Block* from, Block* to) {
			from->AddBranch(to);
			from->terminator.kind       = Libs::Graphics::ShaderRecompiler::CFG::TerminatorKind::Branch;
			from->terminator.true_block = to;
		};
		for (int index = 0; index < 66; index++) {
			auto* next = f.AddBlock();
			branch(tail, next);
			tail = next;
		}
		auto* left  = f.AddBlock();
		auto* right = f.AddBlock();
		auto* join  = f.AddBlock();
		auto* home  = shape == Shape::DefinitionInArm ? left : tail;
		const auto value = f.Emit(ValueOpcode::IAdd32, {UserData(f, 1, home), Value(1u)}, 0, home);
		if (shape == Shape::UseBeforeDefinition)
			tail->PrependNewInst(tail->begin(), ValueOpcode::ReferenceU32, {value});
		const auto condition = f.Emit(ValueOpcode::ULessThan32, {UserData(f, 0, tail), Value(4u)}, 0, tail);
		tail->AddBranch(left);
		tail->AddBranch(right);
		tail->terminator.kind        = Libs::Graphics::ShaderRecompiler::CFG::TerminatorKind::ConditionalBranch;
		tail->terminator.true_block  = left;
		tail->terminator.false_block = right;
		tail->SetCondition(condition);
		branch(left, join);
		branch(right, join);
		f.Use(value, join);
		try {
			ValidateProgram(f.program);
		} catch (const std::runtime_error&) {
			return true;
		}
		return false;
	};
	Check(!fails(Shape::Valid), "validation: dominating definition accepted");
	Check(fails(Shape::DefinitionInArm), "validation: definition in one arm rejected at the join");
	Check(fails(Shape::UseBeforeDefinition), "validation: same-block use before definition rejected");
}

} // namespace

// The IR asserts report through these; the passes under test never reach them.
namespace Common {

void DbgExitIfHandler(const char*, const char*, int) {
	std::abort();
}

void DbgExitHandler(const char*, int, std::string_view text) {
	throw std::runtime_error(std::string(text));
}

} // namespace Common

int main(int argc, char** argv) {
	(void)argc;
	(void)argv;
	try {
		const auto Run = [](const char* name, auto test) {
			try {
				test();
			} catch (const std::exception& exception) {
				throw std::runtime_error(std::string(name) + ": " + exception.what());
			}
		};
		Run("lanes fold", TestLaunchedLaneFold);
		Run("lanes kept", TestLaunchedLaneKept);
		Run("demanded selects", TestDemandedSelects);
		Run("private lane slots", TestPrivateLaneSlots);
		Run("dead code", TestDeadCode);
		Run("validation dominance", TestValidationDominance);
	} catch (const std::exception& exception) {
		std::fprintf(stderr, "FAILED: %s\n", exception.what());
		return 1;
	}
	std::printf("shader optimization tests passed\n");
	return 0;
}

#include "graphics/shader/recompiler/ir/Block.cpp"
#include "graphics/shader/recompiler/ir/Program.cpp"
#include "graphics/shader/recompiler/ir/Type.cpp"
#include "graphics/shader/recompiler/ir/Value.cpp"
#include "graphics/shader/recompiler/ir/opcodes/ValueOpcodes.cpp"
#include "graphics/shader/recompiler/ir/passes/DeadCodeElimination.cpp"
#include "graphics/shader/recompiler/ir/passes/LaunchedLaneFolding.cpp"
#include "graphics/shader/recompiler/ir/passes/Optimizations.cpp"
#include "graphics/shader/recompiler/ir/passes/PrivateLaneSlots.cpp"
#include "graphics/shader/recompiler/ir/passes/SelectForwarding.cpp"
