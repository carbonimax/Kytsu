#include "graphics/shader/recompiler/ir/passes/MovRelPruning.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <map>
#include <numeric>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::IR {
namespace {

bool IsRegisterIndex(const Inst* inst) {
	if (inst == nullptr) return false;
	const auto opcode = inst->GetOpcode();
	return (opcode == ValueOpcode::IEqual32 || opcode == ValueOpcode::ULessThan32) &&
	       inst->Flags<IntegerCompareFlags>().register_index;
}

// V_MOVRELD matches M0 by IEqual32(M0, index); V_MOVRELS bisects it by ULessThan32(first, M0).
size_t IndexOperand(const Inst& compare) {
	return compare.GetOpcode() == ValueOpcode::IEqual32 ? 0u : 1u;
}

constexpr uint32_t LowestBit(uint32_t bits) { return bits & (0u - bits); }

// What a value can be: at most `maximum`, with no bit outside `bits` set, and a multiple of `step`
// (0 when only zero is left). The step is at least the lowest bit that can be set.
struct Range {
	uint32_t maximum = 0;
	uint32_t bits    = 0;
	uint32_t step    = LowestBit(bits);

	bool operator==(const Range&) const = default;
};

// Whether a value of `range` can lie in [first, first + count).
bool Reaches(const Range& range, uint32_t first, uint32_t count) {
	if (range.step == 0u) return first == 0u;
	const auto next = (uint64_t {first} + range.step - 1u) / range.step * range.step;
	return next < uint64_t {first} + count && next <= range.maximum;
}

constexpr Range AnyU32 {UINT32_MAX, UINT32_MAX};

Range Exactly(uint32_t value) { return {value, value, value}; }

Range Join(Range a, Range b) {
	return {std::max(a.maximum, b.maximum), a.bits | b.bits, std::gcd(a.step, b.step)};
}

// Every bit from bit `count` up.
uint32_t BitsFrom(uint32_t count) { return count < 32u ? UINT32_MAX << count : 0u; }

Range Add(Range a, Range b) {
	const auto low = BitsFrom(std::countr_zero(a.bits | b.bits));
	const auto sum = uint64_t {a.maximum} + b.maximum;
	if (sum > UINT32_MAX) return {UINT32_MAX, low};
	return {static_cast<uint32_t>(sum), low & ~BitsFrom(std::bit_width(static_cast<uint32_t>(sum))),
	        std::gcd(a.step, b.step)};
}

// Bounds of the operations whose bound follows from their operands' bounds.
template <typename Bound>
std::optional<Range> Combine(const Inst& inst, Bound&& bound) {
	switch (inst.GetOpcode()) {
		case ValueOpcode::LogicalAnd:
		case ValueOpcode::BitwiseAnd32: {
			const Range a = bound(0), b = bound(1);
			return Range {std::min(a.maximum, b.maximum), a.bits & b.bits};
		}
		case ValueOpcode::IMul32: {
			const Range a = bound(0), b = bound(1);
			const auto  product = uint64_t {a.maximum} * b.maximum;
			const auto  bits    = BitsFrom(std::countr_zero(a.bits) + std::countr_zero(b.bits));
			// A product that wraps keeps its low zero bits only.
			if (product > UINT32_MAX) return Range {UINT32_MAX, bits};
			return Range {static_cast<uint32_t>(product), bits, a.step * b.step};
		}
		case ValueOpcode::IAdd32: return Add(bound(0), bound(1));
		case ValueOpcode::ShiftLeftLogical32: {
			const auto shift = inst.Arg(1).Resolve();
			if (!shift.IsImmediate() || shift.U32() >= 32u) return AnyU32;
			const Range value = bound(0);
			const auto  maximum = uint64_t {value.maximum} << shift.U32();
			const auto  bits    = value.bits << shift.U32();
			if (maximum > UINT32_MAX) return Range {UINT32_MAX, bits};
			return Range {static_cast<uint32_t>(maximum), bits, value.step << shift.U32()};
		}
		case ValueOpcode::BitFieldUExtract: {
			const auto offset = inst.Arg(1).Resolve(), width = inst.Arg(2).Resolve();
			if (!offset.IsImmediate() || !width.IsImmediate() || offset.U32() >= 32u ||
			    width.U32() > 32u - offset.U32())
				return AnyU32;
			const auto  mask  = width.U32() == 32u ? UINT32_MAX : (1u << width.U32()) - 1u;
			const Range value = bound(0);
			return Range {std::min(value.maximum >> offset.U32(), mask),
			              (value.bits >> offset.U32()) & mask};
		}
		default: return std::nullopt;
	}
}

// Upper bounds of the values reaching M0, as a fixpoint from zero: a location's bound only grows,
// and its growth re-evaluates the locations that read it.
class Pruning {
public:
	uint32_t Run(const BlockList& blocks) {
		std::vector<Inst*> compares;
		for (auto* block: blocks)
			for (auto& inst: *block)
				if (IsRegisterIndex(&inst)) compares.push_back(&inst);
		for (auto* compare: compares) {
			const auto* first = compare->Arg(IndexOperand(*compare)).Resolve().TryInstruction();
			if (first != nullptr && first->GetOpcode() == ValueOpcode::ReadFirstLane &&
			    Confined(*compare, first->Arg(1)))
				m_confined.insert(compare);
			Locate(compare, false);
		}
		// A walk reruns whenever a location it reads grows, so walks wait for the rest to settle.
		while (!m_pending.empty() || !m_walks.empty()) {
			auto& queue    = m_pending.empty() ? m_walks : m_pending;
			auto* location = queue.back();
			queue.pop_back();
			location->queued = false;
			m_reader         = location;
			const auto next  = Join(location->range, Evaluate(*location));
			if (next == location->range) continue;
			// Widen a growing loop-carried bound; only stable finite bounds can prune registers.
			// The possible bits and the step need none: they can change 32 times at most.
			const bool widen = location->inst->GetOpcode() == ValueOpcode::Phi &&
			                   location->range.maximum != 0 && next.maximum != location->range.maximum;
			location->range = {widen ? UINT32_MAX : next.maximum, next.bits, next.step};
			for (auto* reader: location->readers) Queue(*reader);
		}
		uint32_t                                  most = 0;
		std::unordered_map<const Inst*, uint32_t> left;
		for (auto* compare: compares) {
			const auto span = compare->Flags<IntegerCompareFlags>().register_span;
			const auto m0   = Index(*compare);
			compare->SetFlags(IntegerCompareFlags {});
			if (m_locations.at({compare, false}).range.maximum == 0) {
				compare->ReplaceUsesWith(Value(false));
			} else if (span != 0u && !Reaches(m0, compare->Arg(0).Resolve().U32() + 1u - span, span)) {
				// Nor can M0 be in the lower half: only the upper one is left.
				compare->ReplaceUsesWith(Value(true));
			} else {
				const auto* m0 = compare->Arg(IndexOperand(*compare)).Resolve().TryInstruction();
				most           = std::max(most, ++left[m0]);
			}
		}
		return most;
	}

private:
	struct Location {
		const Inst* inst = nullptr;
		// The bound of a ReadFirstLane source over the lanes its EXEC enables.
		bool                          active = false;
		Range                         range;
		bool                          queued = false;
		std::unordered_set<Location*> readers;
	};

	Location& Locate(const Inst* inst, bool active) {
		const auto [found, inserted] =
		    m_locations.try_emplace({inst, active}, Location {.inst = inst, .active = active});
		if (inserted) Queue(found->second);
		return found->second;
	}

	void Queue(Location& location) {
		if (!std::exchange(location.queued, true))
			(location.active ? m_walks : m_pending).push_back(&location);
	}

	Range Read(const Inst* inst, bool active) {
		auto& location = Locate(inst, active);
		location.readers.insert(m_reader);
		return location.range;
	}

	Range Bound(Value value) {
		value = value.Resolve();
		if (!value.IsImmediate()) return Read(value.TryInstruction(), false);
		return Exactly(value.GetType() == Type::U1 ? value.U1() : value.U32());
	}

	// The bound of the M0 a register-index comparison tests.
	Range Index(const Inst& compare) {
		const auto m0 = compare.Arg(IndexOperand(compare));
		return m_confined.contains(&compare) ? Read(m0.Resolve().TryInstruction(), true) : Bound(m0);
	}

	Range Evaluate(const Location& location) {
		const auto& inst = *location.inst;
		if (location.active) {
			m_memo.clear();
			return Active(inst.Arg(0), inst.Arg(1).Resolve().TryInstruction(), true);
		}
		const auto bound = [&](size_t arg) -> Range {
			return IsRegisterIndex(&inst) && arg == IndexOperand(inst) ? Index(inst) : Bound(inst.Arg(arg));
		};
		switch (inst.GetOpcode()) {
			case ValueOpcode::Phi: {
				Range result;
				for (size_t arg = 0; arg < inst.NumArgs(); ++arg) result = Join(result, bound(arg));
				return result;
			}
			case ValueOpcode::SelectU32:
				return bound(0).maximum == 0 ? bound(2) : Join(bound(1), bound(2));
			// ReadFirstLane takes lane zero for empty EXEC, so the source bound covers every lane.
			case ValueOpcode::ReadFirstLane: return bound(0);
			case ValueOpcode::IEqual32:
				for (size_t arg = 0; arg < 2; ++arg) {
					const auto value = inst.Arg(arg).Resolve();
					if (!value.IsImmediate()) continue;
					const auto other = bound(arg ^ 1u);
					if (value.U32() > other.maximum || (value.U32() & ~other.bits) != 0u ||
					    !Reaches(other, value.U32(), 1u))
						return Exactly(0);
				}
				return Exactly(1);
			case ValueOpcode::ULessThan32: {
				const auto left  = inst.Arg(0).Resolve();
				const auto right = bound(1);
				// A V_MOVRELS test decides only between the registers of its two halves: the lower one
				// is right for every M0 that gets there when M0 cannot be in the upper one.
				const auto span = IsRegisterIndex(&inst) ? inst.Flags<IntegerCompareFlags>().register_span : 0u;
				if (span != 0u && !Reaches(right, left.U32() + 1u, span)) return Exactly(0);
				return Exactly(!left.IsImmediate() || left.U32() < right.maximum);
			}
			default:
				return Combine(inst, bound).value_or(inst.GetType() == Type::U1 ? Exactly(1) : AnyU32);
		}
	}

	// The bound of `value` on the lanes `exec` enables (any lane when null), where a predicated
	// VGPR write whose predicate `exec` implies holds its new value. A back edge carries a value
	// from an earlier iteration, whose predicates `exec` does not describe.
	Range Active(Value value, Inst* exec, bool whole) {
		value      = value.Resolve();
		auto* inst = value.TryInstruction();
		if (inst == nullptr) return Bound(value);
		// A Phi arm that is the Phi itself adds no value; another cycle takes the global bound.
		const auto* innermost = m_phis.empty() ? nullptr : m_phis.back();
		if (whole && inst == innermost) return {};
		if (exec != nullptr && inst->GetOpcode() == ValueOpcode::Phi && MovRelCountedLoops()) {
			if (const auto counted = Counted(*inst, Value(exec))) return *counted;
		}
		if (std::ranges::find(m_phis, inst) != m_phis.end()) return Bound(value);
		// Cutting the innermost Phi's own arm makes a result hold only under that Phi; an outer Phi
		// gives its global bound, which holds anywhere.
		const auto key = std::tuple {inst, exec, whole, innermost};
		if (const auto found = m_memo.find(key); found != m_memo.end()) return found->second;
		const auto arm = [&](size_t index) { return Active(inst->Arg(index), exec, whole); };
		Range      result;
		switch (inst->GetOpcode()) {
			case ValueOpcode::SelectU32:
				if (exec != nullptr && Implies(Value(exec), inst->Arg(0))) {
					result = arm(1);
				} else if (Bound(inst->Arg(0)).maximum == 0) {
					result = arm(2);
				} else {
					result = Join(arm(1), arm(2));
				}
				break;
			case ValueOpcode::Phi:
				m_phis.push_back(inst);
				for (size_t index = 0; index < inst->NumArgs(); ++index) {
					const bool carried = Dominates(inst->Parent(), inst->PhiBlock(index));
					result = Join(result, Active(inst->Arg(index), carried ? nullptr : exec, true));
				}
				m_phis.pop_back();
				break;
			default: {
				const auto combined = Combine(
				    *inst, [&](size_t index) { return Active(inst->Arg(index), exec, false); });
				result = combined ? *combined : Bound(value);
			}
		}
		return m_memo[key] = result;
	}

	// The bound, on the lanes `exec` enables, of a loop Phi that a counted loop increments. The loop
	// header also has a Phi `live` (the guest's EXEC) and a counter from 0, and a lane stays live
	// only while it was live and the counter was below `turns`. So a live lane has finished at most
	// `turns` iterations, each of them live, and gained at most `step` in each. Lanes that are not
	// live can hold anything.
	std::optional<Range> Counted(const Inst& phi, Value exec) {
		constexpr uint32_t max_turns = 256;
		const auto*        header    = phi.Parent();
		if (phi.NumArgs() != 2 || phi.GetType() != Type::U32) return std::nullopt;
		const bool back_first = Dominates(header, phi.PhiBlock(0));
		if (back_first == Dominates(header, phi.PhiBlock(1))) return std::nullopt;
		const auto* back = phi.PhiBlock(back_first ? 0 : 1);
		const auto  arm  = [&](const Inst& other, bool carried) {
			return other.Arg((other.PhiBlock(0) == back) == carried ? 0 : 1).Resolve();
		};
		for (const auto& live: *header) {
			if (live.GetOpcode() != ValueOpcode::Phi) break;
			const Value now(const_cast<Inst*>(&live));
			if (live.GetType() != Type::U1 || !Implies(exec, now)) continue;
			const auto next = arm(live, true);
			if (!Implies(next, now)) continue;
			for (const auto& counter: *header) {
				if (counter.GetOpcode() != ValueOpcode::Phi) break;
				if (counter.GetType() != Type::U32 || arm(counter, false) != Value(0u)) continue;
				const Value count(const_cast<Inst*>(&counter));
				const auto* increment = arm(counter, true).TryInstruction();
				if (increment == nullptr || increment->GetOpcode() != ValueOpcode::IAdd32 ||
				    !((increment->Arg(0).Resolve() == count && increment->Arg(1).Resolve() == Value(1u)) ||
				      (increment->Arg(1).Resolve() == count && increment->Arg(0).Resolve() == Value(1u))))
					continue;
				for (const auto& use: counter.Uses()) {
					const auto& test = *use.user;
					if ((test.GetOpcode() != ValueOpcode::SLessThan32 &&
					     test.GetOpcode() != ValueOpcode::ULessThan32) ||
					    use.operand != 0u)
						continue;
					const auto turns = test.Arg(1).Resolve();
					if (!turns.IsImmediate() || turns.U32() == 0u || turns.U32() > max_turns) continue;
					const Value below(use.user);
					if (!Implies(next, below)) continue;
					uint32_t   budget = 64;
					const auto step   = Growth(arm(phi, true), phi, next, budget);
					if (!step) return std::nullopt;
					const auto  first   = arm(live, false);
					const Range start   = Active(arm(phi, false), first.TryInstruction(), false);
					const auto  done    = turns.U32() - (Implies(exec, below) ? 1u : 0u);
					const auto  maximum = start.maximum + uint64_t {*step} * done;
					if (maximum > UINT32_MAX) return std::nullopt;
					return Range {static_cast<uint32_t>(maximum),
					              ~BitsFrom(std::bit_width(static_cast<uint32_t>(maximum)))};
				}
			}
		}
		return std::nullopt;
	}

	// The most `value` exceeds `phi`, computed in the same iteration, on the lanes `exec` enables.
	// Nothing inside an inner loop counts: it could add once per inner iteration.
	std::optional<uint32_t> Growth(Value value, const Inst& phi, Value exec, uint32_t& budget) {
		const auto* inst = value.Resolve().TryInstruction();
		if (inst == &phi) return 0u;
		if (inst == nullptr || budget == 0u) return std::nullopt;
		budget--;
		const auto most = [&](size_t first, size_t end) -> std::optional<uint32_t> {
			uint32_t result = 0;
			for (size_t index = first; index < end; index++) {
				const auto growth = Growth(inst->Arg(index), phi, exec, budget);
				if (!growth) return std::nullopt;
				result = std::max(result, *growth);
			}
			return result;
		};
		switch (inst->GetOpcode()) {
			case ValueOpcode::SelectU32: return most(1, Implies(exec, inst->Arg(0)) ? 2 : 3);
			case ValueOpcode::Phi:
				for (size_t index = 0; index < inst->NumArgs(); index++)
					if (Dominates(inst->Parent(), inst->PhiBlock(index))) return std::nullopt;
				return most(0, inst->NumArgs());
			case ValueOpcode::IAdd32:
				for (size_t index = 0; index < 2; index++) {
					const auto growth = Growth(inst->Arg(index), phi, exec, budget);
					if (!growth) continue;
					const auto sum = uint64_t {*growth} + Bound(inst->Arg(index ^ 1u)).maximum;
					// A sum past 32 bits would wrap.
					if (sum > UINT16_MAX) return std::nullopt;
					return static_cast<uint32_t>(sum);
				}
				return std::nullopt;
			default: return std::nullopt;
		}
	}

	// Whether every lane `predicate` enables has `condition`. A loop Phi does when every arm does
	// and `condition` is defined before the loop: back edges then only combine the Phis being
	// proven with further masks.
	bool Implies(Value predicate, Value condition) {
		predicate = predicate.Resolve();
		condition = condition.Resolve();
		if (predicate == condition) return true;
		const auto* inst = predicate.TryInstruction();
		if (inst == nullptr) return false;
		if (inst->GetOpcode() == ValueOpcode::LogicalAnd)
			return Implies(inst->Arg(0), condition) || Implies(inst->Arg(1), condition);
		if (inst->GetOpcode() != ValueOpcode::Phi) return false;
		if (std::ranges::find(m_assumed, inst) != m_assumed.end()) return true;
		const auto* defined = condition.TryInstruction();
		if (defined == nullptr || defined->Parent() == inst->Parent() ||
		    !Dominates(defined->Parent(), inst->Parent()))
			return false;
		m_assumed.push_back(inst);
		bool all = true;
		for (size_t index = 0; all && index < inst->NumArgs(); ++index)
			all = Implies(inst->Arg(index), condition);
		m_assumed.pop_back();
		return all;
	}

	// Whether a register-index comparison only decides lanes whose EXEC implies `exec`: V_MOVRELD
	// masks its match with EXEC, and V_MOVRELS bisects into a value it writes under EXEC.
	bool Confined(const Inst& value, Value exec) {
		return std::ranges::all_of(value.Uses(), [&](const Use& use) {
			const auto& user = *use.user;
			switch (user.GetOpcode()) {
				case ValueOpcode::LogicalAnd: return Implies(user.Arg(use.operand ^ 1u), exec);
				case ValueOpcode::SelectU32:
					if (use.operand == 0u || IsRegisterIndex(user.Arg(0).Resolve().TryInstruction()))
						return Confined(user, exec);
					return use.operand == 1u && Implies(user.Arg(0), exec);
				default: return false;
			}
		});
	}

	bool Dominates(const Block* dominator, const Block* block) {
		const auto [found, inserted] = m_dominance.try_emplace({dominator, block}, true);
		if (!inserted) return found->second;
		std::vector<const Block*>        pending {block};
		std::unordered_set<const Block*> visited {block};
		while (!pending.empty()) {
			const auto* current = pending.back();
			pending.pop_back();
			if (current == dominator) continue;
			if (current->ImmPredecessors().empty()) return found->second = false;
			for (const auto* previous: current->ImmPredecessors())
				if (visited.insert(previous).second) pending.push_back(previous);
		}
		return true;
	}

	std::unordered_set<const Inst*>                                             m_confined;
	std::map<std::pair<const Inst*, bool>, Location>                            m_locations;
	std::vector<Location*>                                                      m_pending;
	std::vector<Location*>                                                      m_walks;
	Location*                                                                   m_reader = nullptr;
	std::vector<const Inst*>                                                    m_phis;
	std::map<std::tuple<const Inst*, const Inst*, bool, const Inst*>, Range> m_memo;
	std::vector<const Inst*>                                                    m_assumed;
	std::map<std::pair<const Block*, const Block*>, bool>                       m_dominance;
};

} // namespace

bool MovRelCountedLoops() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_MOVREL_COUNTED");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

uint32_t PruneMovRelCandidates(const BlockList& blocks) { return Pruning().Run(blocks); }

} // namespace Libs::Graphics::ShaderRecompiler::IR
