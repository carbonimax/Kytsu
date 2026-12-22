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

// M0 = value << 2 reaches only every fourth register: the tests that pick between registers of one
// vector fold, those between vectors and the one that can hold the v0 of an M0 past the window stay.
TEST(MovRelPruning, StrideFoldsTestsInsideAVector) {
	Block       block;
	const Value index(&block.AppendNewInst(ValueOpcode::IAdd32, {Value(1u), Value(2u)}));
	const auto  test = [&](Value m0, uint32_t first, uint32_t span) {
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

// A walk over a Select tree reads one location per leaf and condition, and each of them grows
// once. Rerunning the walk on every growth would cost the tree size squared.
TEST(MovRelPruning, SelectTreeWalkWaitsForItsReads) {
	constexpr uint32_t depth = 14;
	Block              block;
	std::vector<Value> level;
	for (uint32_t i = 0; i < (1u << depth); ++i)
		level.emplace_back(&block.AppendNewInst(ValueOpcode::IAdd32, {Value(i), Value(1u)}));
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
