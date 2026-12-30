#include "graphics/shader/recompiler/ir/passes/ExecBranches.h"

#include "graphics/shader/recompiler/frontend/decode/ShaderDecoder.h"
#include "graphics/shader/recompiler/ir/passes/DeadCodeElimination.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Exactness. The guest enters the region with the whole wave when any lane of c is set; lanes
// where c is false run it too, but every VALU write keeps their old value (Select(c, new, old)),
// and memory accesses are guarded by EXEC. A per-lane branch on c gives the same result on every
// lane when, on lanes where c is false:
// - no instruction of the region has an effect: every write or atomic is guarded by a predicate
//   that implies c;
// - each value leaving the region (a phi of the merge block) equals the value it had before the
//   region: Select(k, x, y) and y || k with k => c keep y, a phi keeps its operands, and a
//   predicate that implies c stays false;
// and when no instruction reads another lane, except votes and ballots whose result the inactive
// lanes cannot change (a predicate that implies c, or a uniform one).
// The region must have one entry and leave only through the merge block (no return, no else arm),
// so that both forms reconverge at the same point.

namespace Libs::Graphics::ShaderRecompiler::IR {

namespace {

using Op = ValueOpcode;

Inst* Def(Value value) {
	return value.IsEmpty() ? nullptr : value.Resolve().TryInstruction();
}

bool IsSelect(Op op) {
	return op == Op::SelectU1 || op == Op::SelectU32 || op == Op::SelectF32 || op == Op::SelectF64;
}

// Pure instructions that read other lanes, or helper and derivative state.
bool ReadsOtherLanes(Op op) {
	switch (op) {
		case Op::Ballot:
		case Op::LiveMask:
		case Op::ReadFirstLane:
		case Op::ReadLane:
		case Op::WriteLane:
		case Op::SubgroupReduceU32:
		case Op::Permlane16U32:
		case Op::PermuteU32:
		case Op::BpermuteU32:
		case Op::SwizzleU32:
		case Op::DppMoveU32:
		case Op::DppUpdateU32:
		case Op::ConditionRef:
		case Op::ImageQueryLod:
		case Op::BvhIntersect:
		case Op::Bvh8Intersect:
		case Op::Bvh8Extract:
		case Op::BvhStack:
		case Op::RayQueryValid:
		case Op::RayQueryCandidate:
		case Op::RayQueryCandidateInstance:
		case Op::RayQueryCandidateFrontFace:
		case Op::ReadRealtimeClock:
		case Op::MeshDrawParameter:
		case Op::GetShaderBase: return true;
		default: return false;
	}
}

// A memory write or atomic guarded by its last operand, the EXEC predicate.
bool IsGuardedEffect(Op op) {
	const auto buffer = BufferAccessOf(op);
	const auto shared = SharedAccessOf(op);
	const auto image  = ImageOpcodeInfoOf(op).access;
	return buffer == BufferAccess::Write || buffer == BufferAccess::Atomic ||
	       shared == SharedAccess::Write || shared == SharedAccess::ReadWrite ||
	       shared == SharedAccess::Atomic || AddressOpcodeInfoOf(op).access == AddressAccess::Write ||
	       image == ImageAccess::Write || image == ImageAccess::Atomic;
}

// Values that differ between lanes whatever their operands.
bool IsLaneSource(const Inst& inst) {
	const auto op = inst.GetOpcode();
	if (op == Op::ReadConstBuffer) return false;
	return op == Op::GetBuiltin || op == Op::LaneId || op == Op::GetVectorRegArray ||
	       op == Op::GetTessellationAttribute || op == Op::GetAttribute || op == Op::GetAttributeF16 || op == Op::GetInterpolationParameter ||
	       op == Op::UndefU1 || op == Op::UndefU32 || BufferAccessOf(op) != BufferAccess::None ||
	       SharedAccessOf(op) != SharedAccess::None ||
	       AddressOpcodeInfoOf(op).access != AddressAccess::None ||
	       ImageOpcodeInfoOf(op).access != ImageAccess::None || op == Op::ImageQueryDimensions;
}

class Converter {
public:
	explicit Converter(Program& program): program(program) {}

	uint32_t Run() {
		for (size_t index = 0; index < program.blocks.size(); index++) {
			order.emplace(program.blocks[index], index);
		}
		uint32_t converted = 0;
		for (auto* block: program.blocks) {
			if (TryConvert(*block)) {
				converted++;
				uniform.clear();
			}
		}
		if (converted != 0) {
			Fold();
			RemoveIdentities(program);
			EliminateDeadCode(program.blocks);
		}
		return converted;
	}

private:
	// k is false on every lane where c is false. Phis on the current path are assumed to hold:
	// every iteration of a loop inside the region starts from operands that do.
	bool Implies(Value k, const Inst* c, uint32_t depth = 0) {
		for (;;) {
			if (++steps > StepBudget || depth > 64) return false;
			k = k.Resolve();
			if (k.IsImmediate()) return k.GetType() == Type::U1 && !k.U1();
			const auto* inst = k.TryInstruction();
			if (inst == nullptr) return false;
			if (inst == c) return true;
			switch (inst->GetOpcode()) {
				case Op::LogicalAnd:
					if (Implies(inst->Arg(1), c, depth + 1)) return true;
					k = inst->Arg(0); // Long EXEC chains nest on the left: iterate, do not recurse.
					continue;
				case Op::LogicalOr:
					return Implies(inst->Arg(0), c, depth + 1) && Implies(inst->Arg(1), c, depth + 1);
				case Op::SelectU1:
					return Implies(inst->Arg(1), c, depth + 1) && Implies(inst->Arg(2), c, depth + 1);
				case Op::Phi: {
					// A phi before c only reaches c around a loop: the lanes of an earlier iteration.
					if (order.at(inst->Parent()) <= order.at(c->Parent())) return false;
					if (std::ranges::find(path, inst) != path.end()) return true;
					path.push_back(inst);
					bool result = true;
					for (size_t index = 0; index < inst->NumArgs() && result; index++) {
						result = Implies(inst->Arg(index), c, depth + 1);
					}
					path.pop_back();
					return result;
				}
				default: return false;
			}
		}
	}

	bool ImpliesFresh(Value k, const Inst* c) {
		steps = 0;
		return Implies(k, c);
	}

	// The same on every lane of the wave in the guest program.
	bool Uniform(Value value, uint32_t depth = 0) {
		value = value.Resolve();
		if (value.IsImmediate()) return true;
		const auto* inst = value.TryInstruction();
		if (inst == nullptr || depth > 256) return false;
		if (const auto found = uniform.find(inst); found != uniform.end()) return found->second;
		const auto op = inst->GetOpcode();
		bool result   = false;
		if (op == Op::GetUserData || op == Op::ReadConst || op == Op::ReadConstBuffer ||
		    op == Op::GetSrtResource || op == Op::Ballot) {
			result = true;
		} else if (op == Op::Phi && merges.contains(inst->Parent())) {
			result = false;
		} else if (!inst->MayHaveSideEffects() && !ReadsOtherLanes(op) && !IsLaneSource(*inst)) {
			uniform.emplace(inst, false); // A loop phi reaching itself is not proven.
			result = true;
			for (size_t index = 0; index < inst->NumArgs() && result; index++) {
				result = Uniform(inst->Arg(index), depth + 1);
			}
		}
		uniform[inst] = result;
		return result;
	}

	bool TryConvert(Block& header) {
		const auto& term = header.terminator;
		if (term.kind != CFG::TerminatorKind::ConditionalBranch || term.loop_header ||
		    term.merge_block == nullptr) {
			return false;
		}
		auto* condition = Def(header.Condition());
		bool  negate    = false;
		if (condition != nullptr && condition->GetOpcode() == Op::LogicalNot) {
			negate    = true;
			condition = Def(condition->Arg(0));
		}
		if (condition == nullptr || condition->GetOpcode() != Op::ConditionRef ||
		    condition->Flags<CFG::BranchCondition>() != CFG::BranchCondition::ExecNonZero) {
			return false;
		}
		const auto active = condition->Arg(0).Resolve();
		auto*      c      = active.TryInstruction();
		auto*      body   = negate ? term.false_block : term.true_block;
		auto*      merge  = term.merge_block;
		if (c == nullptr || body == merge || (negate ? term.true_block : term.false_block) != merge ||
		    body->ImmPredecessors().size() != 1) {
			return false;
		}
		// The vote must only decide this branch.
		for (const auto& use: condition->Uses()) {
			const auto op = use.user->GetOpcode();
			if (op == Op::LogicalNot && negate) {
				if (!std::ranges::all_of(use.user->Uses(), [](const Use& inner) {
					    return inner.user->GetOpcode() == Op::Reference;
				    })) {
					return false;
				}
			} else if (op != Op::Reference) {
				return false;
			}
		}
		std::unordered_set<const Block*> region;
		std::vector<Block*>              work {body};
		while (!work.empty()) {
			auto* block = work.back();
			work.pop_back();
			if (block == merge || region.contains(block)) continue;
			const auto kind = block->terminator.kind;
			if (block == &header || block->ImmSuccessors().empty() ||
			    (kind != CFG::TerminatorKind::Branch &&
			     kind != CFG::TerminatorKind::ConditionalBranch)) {
				return false;
			}
			region.insert(block);
			for (auto* next: block->ImmSuccessors()) work.push_back(next);
		}
		for (auto* pred: merge->ImmPredecessors()) {
			if (pred != &header && !region.contains(pred)) return false;
		}
		for (const auto* block: region) {
			if (block == body) continue;
			for (auto* pred: block->ImmPredecessors()) {
				if (!region.contains(pred)) return false;
			}
		}
		for (const auto* block: region) {
			for (const auto& inst: *block) {
				if (!Allowed(inst, c)) return false;
			}
		}
		for (const auto& phi: *merge) {
			if (phi.GetOpcode() != Op::Phi) continue;
			if (!LeavesUnchanged(phi, header, region, c)) return false;
		}
		// Lanes where c is false no longer enter: inside, c holds.
		condition->ReplaceUsesWith(active);
		const auto uses = c->Uses();
		for (const auto& use: uses) {
			if (use.user->Parent() != nullptr && region.contains(use.user->Parent())) {
				use.user->SetArg(use.operand, Value(true));
			}
		}
		merges.insert(merge);
		return true;
	}

	bool Allowed(const Inst& inst, const Inst* c) {
		const auto op = inst.GetOpcode();
		if (op == Op::Reference || op == Op::ReferenceU32 || op == Op::Phi) return true;
		if (op == Op::ConditionRef) {
			const auto kind = inst.Flags<CFG::BranchCondition>();
			if (kind == CFG::BranchCondition::ScalarInstruction) return true;
			// Any-votes ignore lanes whose predicate is false; all-votes need a uniform one.
			const bool any = kind == CFG::BranchCondition::ExecNonZero ||
			                 kind == CFG::BranchCondition::VccNonZero ||
			                 kind == CFG::BranchCondition::SccNonZero;
			return (any && ImpliesFresh(inst.Arg(0), c)) || Uniform(inst.Arg(0));
		}
		if (op == Op::Ballot) return ImpliesFresh(inst.Arg(0), c);
		if (op == Op::ImageSampleRaw && program.stage == ShaderType::Pixel) {
			// Implicit derivatives are undefined in divergent control flow.
			const auto flags = program.memory_info.at(inst.Flags<MemoryFlags>().index).image_sample_flags;
			return (flags & (Decoder::ImageSampleFlagLod | Decoder::ImageSampleFlagDerivative |
			                 Decoder::ImageSampleFlagLevelZero)) != 0u;
		}
		if (IsGuardedEffect(op)) {
			const auto guard = inst.Arg(inst.NumArgs() - 1).Resolve();
			return guard.GetType() == Type::U1 && ImpliesFresh(guard, c);
		}
		return !inst.MayHaveSideEffects() && !ReadsOtherLanes(op) &&
		       SharedAccessOf(op) != SharedAccess::Append && SharedAccessOf(op) != SharedAccess::Consume;
	}

	// On lanes where c is false, each incoming value from the region equals the one the header
	// passes.
	bool LeavesUnchanged(const Inst& phi, const Block& header, const std::unordered_set<const Block*>& region,
	                     const Inst* c) {
		Value before {};
		for (size_t index = 0; index < phi.NumArgs(); index++) {
			if (phi.PhiBlock(index) == &header) {
				if (!before.IsEmpty()) return false;
				before = phi.Arg(index).Resolve();
			}
		}
		if (before.IsEmpty()) return false;
		const bool before_off = before.GetType() == Type::U1 && ImpliesFresh(before, c);
		for (size_t index = 0; index < phi.NumArgs(); index++) {
			if (phi.PhiBlock(index) == &header) continue;
			std::vector<Value>               work {phi.Arg(index)};
			std::unordered_set<const Inst*> seen;
			while (!work.empty()) {
				const auto value = work.back().Resolve();
				work.pop_back();
				if (value == before) continue;
				if (before_off && ImpliesFresh(value, c)) continue;
				const auto* inst = value.TryInstruction();
				if (inst == nullptr || inst->Parent() == nullptr || !region.contains(inst->Parent())) {
					return false;
				}
				if (!seen.insert(inst).second) continue;
				if (IsSelect(inst->GetOpcode()) && ImpliesFresh(inst->Arg(0), c)) {
					work.push_back(inst->Arg(2));
				} else if (inst->GetOpcode() == Op::Phi) {
					for (size_t arg = 0; arg < inst->NumArgs(); arg++) work.push_back(inst->Arg(arg));
				} else if (inst->GetOpcode() == Op::LogicalOr && ImpliesFresh(inst->Arg(1), c)) {
					work.push_back(inst->Arg(0));
				} else if (inst->GetOpcode() == Op::LogicalOr && ImpliesFresh(inst->Arg(0), c)) {
					work.push_back(inst->Arg(1));
				} else {
					return false;
				}
			}
		}
		return true;
	}

	// Constant predicates left by the conversion.
	void Fold() {
		for (bool changed = true; changed;) {
			changed = false;
			for (auto* block: program.blocks) {
				for (auto& inst: *block) {
					const auto op  = inst.GetOpcode();
					const auto arg = [&](size_t index) { return inst.Arg(index).Resolve(); };
					const auto imm = [&](size_t index, bool value) {
						const auto v = arg(index);
						return v.IsImmediate() && v.GetType() == Type::U1 && v.U1() == value;
					};
					Value replacement {};
					if (IsSelect(op) && (imm(0, true) || imm(0, false))) {
						replacement = arg(imm(0, true) ? 1 : 2);
					} else if (op == Op::LogicalAnd) {
						if (imm(0, true)) replacement = arg(1);
						else if (imm(1, true)) replacement = arg(0);
						else if (imm(0, false) || imm(1, false)) replacement = Value(false);
					} else if (op == Op::LogicalOr) {
						if (imm(0, false)) replacement = arg(1);
						else if (imm(1, false)) replacement = arg(0);
						else if (imm(0, true) || imm(1, true)) replacement = Value(true);
					} else if (op == Op::LogicalNot && (imm(0, true) || imm(0, false))) {
						replacement = Value(imm(0, false));
					} else if (op == Op::ConditionRef && (imm(0, true) || imm(0, false))) {
						replacement = arg(0);
					}
					if (!replacement.IsEmpty()) {
						inst.ReplaceUsesWith(replacement);
						changed = true;
					}
				}
			}
		}
	}

	static constexpr uint32_t StepBudget = 1u << 14u;

	Program&                                 program;
	std::unordered_map<const Block*, size_t> order; // Position in program.blocks, dominators first.
	std::unordered_map<const Inst*, bool>    uniform;
	std::unordered_set<const Block*>         merges;
	std::vector<const Inst*>                 path;
	uint32_t                                 steps = 0;
};

} // namespace

uint32_t BranchExecRegions(Program& program) {
	if (program.dispatcher_fallback) return 0;
	return Converter(program).Run();
}

} // namespace Libs::Graphics::ShaderRecompiler::IR
