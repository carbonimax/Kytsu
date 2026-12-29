#include "graphics/shader/recompiler/ir/passes/MovRelPruning.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <vector>

namespace {

using namespace Libs::Graphics::ShaderRecompiler::IR;

// Compares the first lane of `value` with register index 9; returns the EXEC-masked use.
Inst& AppendFirstLaneIndexUse(Block& block, Value value) {
	const Value exec(&block.AppendNewInst(ValueOpcode::IEqual32, {Value(1u), Value(2u)}));
	const Value lane(&block.AppendNewInst(ValueOpcode::ReadFirstLane, {value, exec}));
	auto&       compare = block.AppendNewInst(ValueOpcode::IEqual32, {lane, Value(9u)});
	compare.SetFlags(IntegerCompareFlags {.register_index = true});
	return block.AppendNewInst(ValueOpcode::LogicalAnd, {exec, Value(&compare)});
}

// Each diamond merges a masked copy of the previous value with the value itself, so the walk
// reaches every earlier Phi both as a whole arm and through BitwiseAnd32. Pruning must visit each
// once, not once per path.
TEST(MovRelPruning, DiamondChainBoundsFirstLaneIndex) {
	constexpr uint32_t                  diamonds = 64;
	std::vector<std::unique_ptr<Block>> storage;
	BlockList                           blocks;
	const auto                          add = [&] {
		blocks.push_back(storage.emplace_back(std::make_unique<Block>()).get());
		return blocks.back();
	};
	auto* head = add();
	Value value(5u);
	for (uint32_t i = 0; i < diamonds; ++i) {
		auto* then  = add();
		auto* merge = add();
		head->AddBranch(then);
		head->AddBranch(merge);
		then->AddBranch(merge);
		const Value masked(&then->AppendNewInst(ValueOpcode::BitwiseAnd32, {value, Value(0xffu)}));
		auto&       phi = merge->AppendNewInst(ValueOpcode::Phi);
		phi.SetFlags(Type::U32);
		phi.AddPhiOperand(then, masked);
		phi.AddPhiOperand(head, value);
		value = Value(&phi);
		head  = merge;
	}
	auto& use = AppendFirstLaneIndexUse(*head, value);

	PruneMovRelCandidates(blocks);

	// Lane values never exceed 5, so index 9 is out of reach.
	EXPECT_EQ(use.Arg(1), Value(false));
	// Values cross blocks, so detach them before any block is destroyed.
	for (auto* block: blocks)
		for (auto& inst: *block) inst.DropArgs();
}

// Whether the V_MOVRELD comparison of the index `make` builds with `reg` is still there after pruning.
template <typename Make>
bool Reachable(Make&& make, uint32_t reg) {
	Block       block;
	const Value index   = make([&](ValueOpcode op, std::initializer_list<Value> args) {
		return Value(&block.AppendNewInst(op, args));
	});
	auto&       compare = block.AppendNewInst(ValueOpcode::IEqual32, {index, Value(reg)});
	compare.SetFlags(IntegerCompareFlags {.register_index = true});
	const auto& use = block.AppendNewInst(ValueOpcode::SelectU32, {Value(&compare), Value(7u), Value(8u)});
	PruneMovRelCandidates({&block});
	return use.Arg(0) != Value(false);
}

// A sum reaches the sum of the largest terms and no further; one that can pass 32 bits comes back to
// any register, and so does one with an unknown term.
TEST(MovRelPruning, SumBoundsIndex) {
	const auto sum = [](Value left, Value right, uint32_t mask) {
		return [=](auto&& emit) {
			const Value any = emit(ValueOpcode::LaneId, {});
			const auto  low = emit(ValueOpcode::BitwiseAnd32, {any, Value(mask)});
			return emit(ValueOpcode::IAdd32, {left.IsEmpty() ? low : left, right.IsEmpty() ? any : right});
		};
	};
	EXPECT_TRUE(Reachable(sum({}, Value(4u), 3u), 7));
	EXPECT_FALSE(Reachable(sum({}, Value(4u), 3u), 8));
	EXPECT_TRUE(Reachable(sum({}, Value(UINT32_MAX - 2u), 3u), 0));
	EXPECT_TRUE(Reachable(sum({}, Value(UINT32_MAX - 2u), 3u), 200));
	EXPECT_TRUE(Reachable(sum({}, {}, 3u), 200));
}

// A product reaches the multiples of its factor only, a sum those of what its terms share. One that
// can pass 32 bits comes back to any register.
TEST(MovRelPruning, StepBoundsIndex) {
	const auto field = [](auto&& emit) {
		return emit(ValueOpcode::BitFieldUExtract, {emit(ValueOpcode::LaneId, {}), Value(12u), Value(3u)});
	};
	const auto by_5 = [&](auto&& emit) { return emit(ValueOpcode::IMul32, {field(emit), Value(5u)}); };
	for (uint32_t reg = 0; reg < 48; ++reg)
		EXPECT_EQ(Reachable(by_5, reg), reg <= 35 && reg % 5 == 0) << reg;
	const auto sum = [&](auto&& emit) {
		const Value by_10 = emit(ValueOpcode::ShiftLeftLogical32, {by_5(emit), Value(1u)});
		return emit(ValueOpcode::IAdd32, {by_10, Value(15u)});
	};
	EXPECT_TRUE(Reachable(sum, 25));
	EXPECT_FALSE(Reachable(sum, 24));
	const auto wraps = [](auto&& emit) {
		return emit(ValueOpcode::IMul32, {emit(ValueOpcode::LaneId, {}), Value(5u)});
	};
	EXPECT_TRUE(Reachable(wraps, 7));
	const auto sum_wraps = [&](auto&& emit) {
		return emit(ValueOpcode::IAdd32, {by_5(emit), Value(UINT32_MAX - 5u)}); // -6, not a multiple
	};
	EXPECT_TRUE(Reachable(sum_wraps, 9));
}

// for (i = 0;; i += step): the counter wraps, so it only keeps the powers of two of its step.
TEST(MovRelPruning, EndlessCounterKeepsPowersOfTwo) {
	const auto reachable = [](uint32_t step, uint32_t reg) {
		Block entry, loop;
		entry.AddBranch(&loop);
		loop.AddBranch(&loop);
		auto& phi = loop.AppendNewInst(ValueOpcode::Phi);
		phi.SetFlags(Type::U32);
		auto& compare = loop.AppendNewInst(ValueOpcode::IEqual32, {Value(&phi), Value(reg)});
		compare.SetFlags(IntegerCompareFlags {.register_index = true});
		const auto& use  = loop.AppendNewInst(ValueOpcode::SelectU32, {Value(&compare), Value(7u), Value(8u)});
		const Value next(&loop.AppendNewInst(ValueOpcode::IAdd32, {Value(&phi), Value(step)}));
		phi.AddPhiOperand(&entry, Value(0u));
		phi.AddPhiOperand(&loop, next);
		PruneMovRelCandidates({&entry, &loop});
		const bool kept = use.Arg(0) != Value(false);
		for (auto& inst: loop) inst.DropArgs();
		return kept;
	};
	EXPECT_TRUE(reachable(5, 7));
	EXPECT_TRUE(reachable(12, 8));
	EXPECT_FALSE(reachable(12, 6));
}

// M0 = field * 5: a test between two halves goes when one of them has no multiple of 5.
TEST(MovRelPruning, StepFoldsTestsTowardsEitherHalf) {
	Block       block;
	const Value lane(&block.AppendNewInst(ValueOpcode::LaneId));
	const Value field(&block.AppendNewInst(ValueOpcode::BitwiseAnd32, {lane, Value(7u)}));
	const Value m0(&block.AppendNewInst(ValueOpcode::IMul32, {field, Value(5u)}));
	const auto  test = [&](Value index, uint32_t first, uint16_t span) {
		auto& compare = block.AppendNewInst(ValueOpcode::ULessThan32, {Value(first - 1u), index});
		compare.SetFlags(IntegerCompareFlags {.register_index = true, .register_span = span});
		return &block.AppendNewInst(ValueOpcode::SelectU32, {Value(&compare), Value(7u), Value(8u)});
	};
	const auto* lower    = test(m0, 11, 1); // {10} or {11}
	const auto* upper    = test(m0, 5, 1);  // {4} or {5}
	const auto* both     = test(m0, 4, 4);  // {0..3} or {4..7}
	const auto* past_end = test(m0, 5, 0);
	const auto* unknown  = test(lane, 5, 1);

	PruneMovRelCandidates({&block});

	EXPECT_EQ(lower->Arg(0), Value(false));
	EXPECT_EQ(upper->Arg(0), Value(true));
	for (const auto* kept: {both, past_end, unknown}) EXPECT_FALSE(kept->Arg(0).IsImmediate());
}

// M0 = value << 2 reaches only every fourth register: the tests that pick between registers of one
// vector fold, those between vectors and the one that can hold the v0 of an M0 past the window stay.
TEST(MovRelPruning, StrideFoldsTestsInsideAVector) {
	Block       block;
	const Value index(&block.AppendNewInst(ValueOpcode::LaneId));
	const auto  test = [&](Value m0, uint32_t first, uint16_t span) {
		auto& compare = block.AppendNewInst(ValueOpcode::ULessThan32, {Value(first - 1u), m0});
		compare.SetFlags(IntegerCompareFlags {.register_index = true, .register_span = span});
		return &block.AppendNewInst(ValueOpcode::SelectU32, {Value(&compare), Value(7u), Value(8u)});
	};
	const Value m0(&block.AppendNewInst(ValueOpcode::ShiftLeftLogical32, {index, Value(2u)}));
	const auto* inside_1 = test(m0, 5, 1);
	const auto* inside_2 = test(m0, 6, 2);
	const auto* between  = test(m0, 4, 4);
	const auto* past_end = test(m0, 9, 0);
	const auto* unknown  = test(index, 5, 1);

	PruneMovRelCandidates({&block});

	EXPECT_EQ(inside_1->Arg(0), Value(false));
	EXPECT_EQ(inside_2->Arg(0), Value(false));
	EXPECT_NE(between->Arg(0), Value(false));
	EXPECT_NE(past_end->Arg(0), Value(false));
	EXPECT_NE(unknown->Arg(0), Value(false));
}

// Reads that share an M0 do not add up: each has its own selects.
TEST(MovRelPruning, CountsTheTestsOfOneMovRel) {
	Block       block;
	const Value index(&block.AppendNewInst(ValueOpcode::LaneId));
	for (uint32_t read = 0; read < 4; ++read) {
		for (uint32_t reg = 0; reg < 5 + read; ++reg) {
			auto& compare = block.AppendNewInst(ValueOpcode::IEqual32, {index, Value(reg)});
			compare.SetFlags(IntegerCompareFlags {.register_index = true, .pc = 4u * read});
			block.AppendNewInst(ValueOpcode::SelectU32, {Value(&compare), Value(7u), Value(8u)});
		}
	}
	EXPECT_EQ(PruneMovRelCandidates({&block}), 8u);
}

enum class CountedLoop { Bounded, NotLive, NoCounter, InnerLoop };

// The guest loop `for (t = 0; exec &= t < 5, exec != 0; t++) { v[index]; index += carry; }`, whose
// index starts at 0 on the lanes of the first EXEC and anywhere on the others. Returns whether the
// comparison of the index with register 9 folds; 4 is the last index of a live lane.
bool CountedLoopFolds(CountedLoop variant) {
	std::vector<std::unique_ptr<Block>> storage;
	BlockList                           blocks;
	const auto                          add = [&] {
		blocks.push_back(storage.emplace_back(std::make_unique<Block>()).get());
		return blocks.back();
	};
	auto *entry = add(), *header = add(), *inner = add(), *latch = add();
	entry->AddBranch(header);
	header->AddBranch(inner);
	if (variant == CountedLoop::InnerLoop) inner->AddBranch(inner);
	inner->AddBranch(latch);
	latch->AddBranch(header);
	const auto emit = [](Block* block, ValueOpcode op, std::initializer_list<Value> args) {
		return Value(&block->AppendNewInst(op, args));
	};
	const auto unknown = [&](Block* block) {
		return emit(block, ValueOpcode::IEqual32, {emit(block, ValueOpcode::LaneId, {}), Value(3u)});
	};
	const auto phi = [](Block* block, Type type) {
		auto* result = &block->AppendNewInst(ValueOpcode::Phi);
		result->SetFlags(type);
		return result;
	};
	const auto first = unknown(entry);
	const auto stale = emit(entry, ValueOpcode::LaneId, {});
	const auto start = emit(entry, ValueOpcode::SelectU32, {first, Value(0u), stale});
	auto *live = phi(header, Type::U1), *turn = phi(header, Type::U32), *index = phi(header, Type::U32);
	const auto below = emit(header, ValueOpcode::SLessThan32,
	                        {variant == CountedLoop::NoCounter ? stale : Value(turn), Value(5u)});
	const auto exec  = variant == CountedLoop::NotLive
	                       ? below
	                       : emit(header, ValueOpcode::LogicalAnd, {Value(live), below});
	const auto lane  = emit(header, ValueOpcode::ReadFirstLane, {Value(index), exec});
	auto&      test  = header->AppendNewInst(ValueOpcode::IEqual32, {lane, Value(9u)});
	test.SetFlags(IntegerCompareFlags {.register_index = true});
	auto& use = header->AppendNewInst(ValueOpcode::LogicalAnd, {exec, Value(&test)});

	auto* base = index;
	if (variant == CountedLoop::InnerLoop) base = phi(inner, Type::U32);
	const auto carry = emit(inner, ValueOpcode::SelectU32, {unknown(inner), Value(1u), Value(0u)});
	const auto more  = emit(inner, ValueOpcode::IAdd32, {Value(base), carry});
	const auto next  = emit(inner, ValueOpcode::SelectU32, {exec, more, Value(base)});
	if (variant == CountedLoop::InnerLoop) {
		base->AddPhiOperand(header, Value(index));
		base->AddPhiOperand(inner, next);
	}
	const auto turned = emit(latch, ValueOpcode::IAdd32, {Value(turn), Value(1u)});
	live->AddPhiOperand(entry, first);
	live->AddPhiOperand(latch, exec);
	turn->AddPhiOperand(entry, Value(0u));
	turn->AddPhiOperand(latch, turned);
	index->AddPhiOperand(entry, start);
	index->AddPhiOperand(latch, next);

	PruneMovRelCandidates(blocks);

	const bool folded = use.Arg(1) == Value(false);
	for (auto* block: blocks)
		for (auto& inst: *block) inst.DropArgs();
	return folded;
}

TEST(MovRelPruning, LoopCounterBoundsIncrementedIndex) {
	EXPECT_TRUE(CountedLoopFolds(CountedLoop::Bounded));
	// A lane that can come back from the dead brings its stale index.
	EXPECT_FALSE(CountedLoopFolds(CountedLoop::NotLive));
	EXPECT_FALSE(CountedLoopFolds(CountedLoop::NoCounter));
	// An inner loop can increment more than once per turn.
	EXPECT_FALSE(CountedLoopFolds(CountedLoop::InnerLoop));
}

// A walk over a Select tree reads one location per leaf and condition, and each of them grows
// once. Rerunning the walk on every growth would cost the tree size squared.
TEST(MovRelPruning, SelectTreeWalkWaitsForItsReads) {
	constexpr uint32_t depth = 14;
	Block              block;
	std::vector<Value> level;
	for (uint32_t i = 0; i < (1u << depth); ++i)
		level.emplace_back(&block.AppendNewInst(ValueOpcode::ISub32, {Value(i), Value(1u)}));
	for (; level.size() > 1; level.resize(level.size() / 2)) {
		for (size_t i = 0; i < level.size() / 2; ++i) {
			const Value condition(&block.AppendNewInst(ValueOpcode::LogicalNot, {Value(false)}));
			level[i] = Value(&block.AppendNewInst(ValueOpcode::SelectU32,
			                                      {condition, level[2 * i], level[2 * i + 1]}));
		}
	}
	auto& use = AppendFirstLaneIndexUse(block, level[0]);

	const auto begin = std::chrono::steady_clock::now();
	PruneMovRelCandidates({&block});

	// Linear work takes milliseconds; rerunning the walk on every growth takes about a minute.
	EXPECT_LT(std::chrono::steady_clock::now() - begin, std::chrono::seconds(10));
	// The leaves are unbounded, so the index stays reachable.
	EXPECT_NE(use.Arg(1), Value(false));
}

} // namespace

int main(int argc, char** argv) {
	testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
