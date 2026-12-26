#include "graphics/shader/recompiler/ir/passes/SelectForwarding.h"
#include "graphics/shader/recompiler/ir/passes/DeadCodeElimination.h"

#include <algorithm>
#include <functional>
#include <iterator>
#include <unordered_map>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::IR {

namespace {

// Results depend only on operands of the same lane, with no side effect or fault.
bool IsLaneLocal(ValueOpcode op) {
	switch (op) {
		case ValueOpcode::BitCastU16F16:
		case ValueOpcode::BitCastF16U16:
		case ValueOpcode::BitCastU32F32:
		case ValueOpcode::BitCastF32U32:
		case ValueOpcode::BitCastU64F64:
		case ValueOpcode::BitCastF64U64:
		case ValueOpcode::ConvertU16U32:
		case ValueOpcode::ConvertU32U16:
		case ValueOpcode::ConvertU8U32:
		case ValueOpcode::ConvertU32U8:
		case ValueOpcode::ConvertF32F16:
		case ValueOpcode::ConvertF16F32:
		case ValueOpcode::ConvertS32F32:
		case ValueOpcode::ConvertU32F32:
		case ValueOpcode::ConvertS32F64:
		case ValueOpcode::ConvertU32F64:
		case ValueOpcode::ConvertF32S32:
		case ValueOpcode::ConvertF64S32:
		case ValueOpcode::ConvertF32F64:
		case ValueOpcode::ConvertF64F32:
		case ValueOpcode::ConvertF32U32:
		case ValueOpcode::ConvertF64U32:
		case ValueOpcode::CompositeConstructU64:
		case ValueOpcode::CompositeConstructU32x2:
		case ValueOpcode::CompositeConstructU32x3:
		case ValueOpcode::CompositeConstructF32x2:
		case ValueOpcode::CompositeConstructU32x4:
		case ValueOpcode::CompositeExtractU64:
		case ValueOpcode::CompositeExtractU32x2:
		case ValueOpcode::CompositeExtractU32x3:
		case ValueOpcode::CompositeExtractU32x4:
		case ValueOpcode::PackHalf2x16:
		case ValueOpcode::PackSnorm2x16:
		case ValueOpcode::PackUnorm2x16:
		case ValueOpcode::PackFloat2x16Rtz:
		case ValueOpcode::FPAbs32:
		case ValueOpcode::FPNeg32:
		case ValueOpcode::FPSaturate32:
		case ValueOpcode::BitFieldInsert:
		case ValueOpcode::BitFieldUExtract:
		case ValueOpcode::BitFieldSExtract:
		case ValueOpcode::SelectU1:
		case ValueOpcode::SelectF32:
		case ValueOpcode::SelectU32:
		case ValueOpcode::IAdd32:
		case ValueOpcode::IAdd64:
		case ValueOpcode::ISub32:
		case ValueOpcode::ISub64:
		case ValueOpcode::IMul32:
		case ValueOpcode::SMulHi:
		case ValueOpcode::UMulHi:
		case ValueOpcode::IAbs32:
		case ValueOpcode::ShiftLeftLogical32:
		case ValueOpcode::ShiftLeftLogical64:
		case ValueOpcode::ShiftRightLogical32:
		case ValueOpcode::ShiftRightLogical64:
		case ValueOpcode::ShiftRightArithmetic32:
		case ValueOpcode::ShiftRightArithmetic64:
		case ValueOpcode::BitwiseAnd32:
		case ValueOpcode::BitwiseAnd64:
		case ValueOpcode::BitwiseOr32:
		case ValueOpcode::BitwiseXor32:
		case ValueOpcode::BitwiseNot32:
		case ValueOpcode::BitReverse32:
		case ValueOpcode::BitCount32:
		case ValueOpcode::FindUMsb32:
		case ValueOpcode::FindILsb32:
		case ValueOpcode::SMin32:
		case ValueOpcode::UMin32:
		case ValueOpcode::SMax32:
		case ValueOpcode::UMax32:
		case ValueOpcode::SMinTri32:
		case ValueOpcode::UMinTri32:
		case ValueOpcode::SMaxTri32:
		case ValueOpcode::UMaxTri32:
		case ValueOpcode::SMedTri32:
		case ValueOpcode::UMedTri32:
		case ValueOpcode::SLessThan32:
		case ValueOpcode::SLessThan64:
		case ValueOpcode::SLessThanEqual64:
		case ValueOpcode::ULessThanEqual64:
		case ValueOpcode::UGreaterThanEqual64:
		case ValueOpcode::ULessThan32:
		case ValueOpcode::ULessThan64:
		case ValueOpcode::IEqual32:
		case ValueOpcode::IEqual64:
		case ValueOpcode::SLessThanEqual32:
		case ValueOpcode::ULessThanEqual32:
		case ValueOpcode::SGreaterThan32:
		case ValueOpcode::UGreaterThan32:
		case ValueOpcode::UGreaterThan64:
		case ValueOpcode::INotEqual32:
		case ValueOpcode::INotEqual64:
		case ValueOpcode::SGreaterThanEqual32:
		case ValueOpcode::UGreaterThanEqual32:
		case ValueOpcode::LogicalOr:
		case ValueOpcode::LogicalAnd:
		case ValueOpcode::LogicalXor:
		case ValueOpcode::LogicalNot:
		case ValueOpcode::FPOrdEqual32:
		case ValueOpcode::FPOrdEqual64:
		case ValueOpcode::FPOrdLessThanEqual64:
		case ValueOpcode::FPOrdGreaterThanEqual64:
		case ValueOpcode::FPUnordEqual32:
		case ValueOpcode::FPOrdNotEqual32:
		case ValueOpcode::FPUnordNotEqual32:
		case ValueOpcode::FPOrdLessThan32:
		case ValueOpcode::FPUnordLessThan32:
		case ValueOpcode::FPOrdGreaterThan32:
		case ValueOpcode::FPUnordGreaterThan32:
		case ValueOpcode::FPOrdLessThanEqual32:
		case ValueOpcode::FPUnordLessThanEqual32:
		case ValueOpcode::FPOrdGreaterThanEqual32:
		case ValueOpcode::FPUnordGreaterThanEqual32:
		case ValueOpcode::FPIsNan32:
		case ValueOpcode::FPCmpClass32:
		case ValueOpcode::FPCmpClass16:
		case ValueOpcode::FPAdd32:
		case ValueOpcode::FPSub32:
		case ValueOpcode::FPFma32:
		case ValueOpcode::FPMad32:
		case ValueOpcode::FPMul32:
		case ValueOpcode::FPAdd64:
		case ValueOpcode::FPMul64:
		case ValueOpcode::FPFma64:
		case ValueOpcode::FPRecip64:
		case ValueOpcode::FPRecipSqrt64:
		case ValueOpcode::FPSqrt64:
		case ValueOpcode::FPMin32:
		case ValueOpcode::FPMax32:
		case ValueOpcode::FPMin64:
		case ValueOpcode::FPMax64:
		case ValueOpcode::FPMinTri32:
		case ValueOpcode::FPMaxTri32:
		case ValueOpcode::FPMedTri32:
		case ValueOpcode::FPRecip32:
		case ValueOpcode::FPRecipIFlag32:
		case ValueOpcode::FPRecipSqrt32:
		case ValueOpcode::FPSqrt:
		case ValueOpcode::FPSin:
		case ValueOpcode::FPCos:
		case ValueOpcode::FPExp2:
		case ValueOpcode::FPLog2:
		case ValueOpcode::FPLdexp:
		case ValueOpcode::FPRoundEven32:
		case ValueOpcode::FPRoundEven64:
		case ValueOpcode::FPFloor32:
		case ValueOpcode::FPCeil32:
		case ValueOpcode::FPTrunc32:
		case ValueOpcode::FPFloor64:
		case ValueOpcode::FPCeil64:
		case ValueOpcode::FPTrunc64:
		case ValueOpcode::FPFract32:
		case ValueOpcode::FPFract64: return true;
		default: return false;
	}
}

bool IsSelect(ValueOpcode op) {
	return op == ValueOpcode::SelectU1 || op == ValueOpcode::SelectF32 ||
	       op == ValueOpcode::SelectU32;
}

// The condition every use of an instruction is guarded by, or an empty value. A result is
// guarded by c when each use is the selected operand of Select(c, ., .) or a lane-local
// instruction that is itself guarded by c. Users are visited first: in reverse order, a
// non-Phi user follows the definition it reads.
std::unordered_map<const Inst*, Value> ComputeGuards(const BlockList& blocks) {
	std::unordered_map<const Inst*, Value> guards;
	for (auto block = blocks.rbegin(); block != blocks.rend(); ++block) {
		auto& instructions = (*block)->Instructions();
		for (auto inst = instructions.rbegin(); inst != instructions.rend(); ++inst) {
			if (!IsLaneLocal(inst->GetOpcode()) || !inst->HasUses()) continue;
			Value guard {};
			bool  valid = true;
			for (const auto& use: inst->Uses()) {
				const auto* user = use.user;
				Value       condition {};
				if (user->Parent() != nullptr && IsSelect(user->GetOpcode()) && use.operand == 1) {
					condition = user->Arg(0);
				} else if (user->Parent() != nullptr && IsLaneLocal(user->GetOpcode())) {
					if (const auto found = guards.find(user); found != guards.end()) {
						condition = found->second;
					}
				}
				if (condition.IsEmpty() || (!guard.IsEmpty() && !(guard == condition))) {
					valid = false;
					break;
				}
				guard = condition;
			}
			if (valid) guards.emplace(&*inst, guard);
		}
	}
	return guards;
}

// Buffer accesses whose last operand is the EXEC bit the emitter tests before it reads any other
// per-lane operand.
bool IsPredicatedAccess(ValueOpcode op) {
	switch (op) {
		case ValueOpcode::LoadBufferU8:
		case ValueOpcode::LoadBufferU16:
		case ValueOpcode::LoadBufferU32:
		case ValueOpcode::LoadBufferU32x2:
		case ValueOpcode::LoadBufferU32x3:
		case ValueOpcode::LoadBufferU32x4:
		case ValueOpcode::StoreBufferU8:
		case ValueOpcode::StoreBufferU16:
		case ValueOpcode::StoreBufferU32:
		case ValueOpcode::StoreBufferU32x2:
		case ValueOpcode::StoreBufferU32x3:
		case ValueOpcode::StoreBufferU32x4:
		case ValueOpcode::BufferAtomicSwap32:
		case ValueOpcode::BufferAtomicCmpSwap32:
		case ValueOpcode::BufferAtomicSwap64:
		case ValueOpcode::BufferAtomicCmpSwap64:
		case ValueOpcode::BufferAtomicISub64:
		case ValueOpcode::BufferAtomicSMin64:
		case ValueOpcode::BufferAtomicSMax64:
		case ValueOpcode::BufferAtomicUMax64:
		case ValueOpcode::BufferAtomicXor64:
		case ValueOpcode::BufferAtomicIAdd32:
		case ValueOpcode::BufferAtomicIAdd64:
		case ValueOpcode::BufferAtomicISub32:
		case ValueOpcode::BufferAtomicSMin32:
		case ValueOpcode::BufferAtomicUMin32:
		case ValueOpcode::BufferAtomicUMin64:
		case ValueOpcode::BufferAtomicSMax32:
		case ValueOpcode::BufferAtomicUMax32:
		case ValueOpcode::BufferAtomicAnd32:
		case ValueOpcode::BufferAtomicAnd64:
		case ValueOpcode::BufferAtomicOr32:
		case ValueOpcode::BufferAtomicOr64:
		case ValueOpcode::BufferAtomicXor32: return true;
		default: return false;
	}
}

using Conditions = std::vector<const Inst*>; // sorted
using Demands    = std::unordered_map<const Inst*, Conditions>;

bool Contains(const Conditions& conditions, const Inst* condition) {
	return std::ranges::binary_search(conditions, condition, std::less<> {});
}

// Adds a condition and every term it is a logical and of.
void AddCondition(Conditions& conditions, Value condition) {
	const auto* inst = condition.TryInstruction();
	if (inst == nullptr) return;
	const auto at = std::ranges::lower_bound(conditions, inst, std::less<> {});
	if (at != conditions.end() && *at == inst) return;
	conditions.insert(at, inst);
	const bool masked = inst->GetOpcode() == ValueOpcode::SelectU1 && inst->Arg(2).IsImmediate() &&
	                    !inst->Arg(2).U1();
	if (inst->GetOpcode() == ValueOpcode::LogicalAnd || masked) {
		AddCondition(conditions, inst->Arg(0));
		AddCondition(conditions, inst->Arg(1));
	}
}

// The conditions under which `user` needs its operand. A logical and only guards its second
// operand: each guarding the other would let both be replaced.
Conditions OperandDemand(const Demands& demands, const Inst& user, size_t operand) {
	if (user.Parent() == nullptr) return {};
	const auto op = user.GetOpcode();
	if (IsPredicatedAccess(op)) {
		Conditions conditions;
		if (operand != 0 && operand + 1u < user.NumArgs()) {
			AddCondition(conditions, user.Arg(user.NumArgs() - 1u));
		}
		return conditions;
	}
	if (!IsLaneLocal(op)) return {};
	const auto found      = demands.find(&user);
	auto       conditions = found != demands.end() ? found->second : Conditions {};
	if (operand == 1 && (IsSelect(op) || op == ValueOpcode::LogicalAnd)) {
		AddCondition(conditions, user.Arg(0));
	}
	return conditions;
}

// The conditions every use of an instruction needs it under.
Demands ComputeDemands(const BlockList& blocks) {
	Demands demands;
	for (auto block = blocks.rbegin(); block != blocks.rend(); ++block) {
		auto& instructions = (*block)->Instructions();
		for (auto inst = instructions.rbegin(); inst != instructions.rend(); ++inst) {
			if (!IsLaneLocal(inst->GetOpcode()) || !inst->HasUses()) continue;
			Conditions common;
			bool       first = true;
			for (const auto& use: inst->Uses()) {
				auto conditions = OperandDemand(demands, *use.user, use.operand);
				if (first) {
					common = std::move(conditions);
				} else {
					Conditions both;
					std::ranges::set_intersection(common, conditions, std::back_inserter(both),
					                              std::less<> {});
					common = std::move(both);
				}
				first = false;
				if (common.empty()) break;
			}
			if (!common.empty()) demands.emplace(&*inst, std::move(common));
		}
	}
	return demands;
}

} // namespace

void ForwardDemandedSelects(const BlockList& blocks) {
	for (bool changed = true; changed;) {
		changed = false;
		EliminateDeadCode(blocks); // a dead user would hide its operands' demands
		const auto demands = ComputeDemands(blocks);
		// As in ForwardGuardedSelects, a select is only forwarded when all its uses can be.
		const auto skips = [](const Inst& user, size_t operand, const Inst& select) {
			return user.GetOpcode() == select.GetOpcode() && operand == 2 &&
			       user.Arg(0) == select.Arg(0);
		};
		std::vector<Inst*> selects;
		for (auto* block: blocks) {
			for (auto& inst: *block) {
				if (!IsSelect(inst.GetOpcode()) || !inst.HasUses()) continue;
				const auto* condition = inst.Arg(0).TryInstruction();
				if (condition == nullptr) continue;
				if (std::ranges::all_of(inst.Uses(), [&](const Use& use) {
					    return skips(*use.user, use.operand, inst) ||
					           Contains(OperandDemand(demands, *use.user, use.operand), condition);
				    })) {
					selects.push_back(&inst);
				}
			}
		}
		for (auto* select: selects) {
			const auto uses = select->Uses();
			for (const auto& use: uses) {
				use.user->SetArg(use.operand, skips(*use.user, use.operand, *select) ? select->Arg(2)
				                                                                     : select->Arg(1));
				changed = true;
			}
		}
	}
}

void ForwardGuardedSelects(const BlockList& blocks) {
	for (bool changed = true; changed;) {
		changed           = false;
		const auto guards = ComputeGuards(blocks);
		// Only a select whose every use can be rewritten is forwarded: it then dies, so its true
		// operand replaces it instead of staying live beside it.
		const auto removable = [&](const Inst& select) {
			for (const auto& use: select.Uses()) {
				const auto* user = use.user;
				if (IsSelect(user->GetOpcode()) && user->GetOpcode() == select.GetOpcode() &&
				    use.operand == 2 && user->Arg(0) == select.Arg(0)) {
					continue;
				}
				const auto found = guards.find(user);
				if ((IsSelect(user->GetOpcode()) && use.operand == 0) || found == guards.end() ||
				    !(found->second == select.Arg(0))) {
					return false;
				}
			}
			return true;
		};
		for (auto* block: blocks) {
			for (auto& inst: *block) {
				// Select(c, x, Select(c, y, z)) only reads z through its false operand.
				if (IsSelect(inst.GetOpcode())) {
					const auto* inner = inst.Arg(2).TryInstruction();
					if (inner != nullptr && inner->GetOpcode() == inst.GetOpcode() &&
					    inner->Arg(0) == inst.Arg(0) && removable(*inner)) {
						inst.SetArg(2, inner->Arg(2));
						changed = true;
					}
				}
				const auto found = guards.find(&inst);
				if (found == guards.end()) continue;
				const auto guard = found->second;
				for (size_t arg = IsSelect(inst.GetOpcode()) ? 1 : 0; arg < inst.NumArgs(); ++arg) {
					const auto* select = inst.Arg(arg).TryInstruction();
					if (select != nullptr && IsSelect(select->GetOpcode()) &&
					    select->Arg(0) == guard && removable(*select)) {
						inst.SetArg(arg, select->Arg(1));
						changed = true;
					}
				}
			}
		}
	}
}

} // namespace Libs::Graphics::ShaderRecompiler::IR
