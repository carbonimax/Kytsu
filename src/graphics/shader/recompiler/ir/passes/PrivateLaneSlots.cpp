#include "graphics/shader/recompiler/ir/passes/PrivateLaneSlots.h"

#include <vector>

namespace Libs::Graphics::ShaderRecompiler::IR {
namespace {

// Highest byte offset the lane term reaches: lane 63.
constexpr uint64_t LaneTermBytes = 63u * 4u;

bool IsLaneTerm(Value address) {
	const auto* shift = address.Resolve().TryInstruction();
	if (shift == nullptr || shift->GetOpcode() != ValueOpcode::ShiftLeftLogical32) return false;
	const auto  amount = shift->Arg(1).Resolve();
	const auto* lane   = shift->Arg(0).Resolve().TryInstruction();
	return amount.IsImmediate() && amount.U32() == 2u && lane != nullptr &&
	       lane->GetOpcode() == ValueOpcode::LaneId;
}

} // namespace

uint32_t FoldPrivateLaneSlots(Program& program, uint32_t lds_dwords) {
	if (program.stage != ShaderType::Pixel && program.stage != ShaderType::Vertex) return 0;
	std::vector<Inst*> accesses;
	for (auto* block: program.blocks) {
		for (auto& inst: *block) {
			const auto op = inst.GetOpcode();
			if (op == ValueOpcode::BvhStack) return 0;
			if (SharedAccessOf(op) == SharedAccess::None &&
			    AddressOpcodeInfoOf(op).access == AddressAccess::None)
				continue;
			const auto& memory = program.memory_info.at(inst.Flags<MemoryFlags>().index);
			if (memory.kind == ResourceKind::Flat || memory.kind == ResourceKind::FlatLocal) return 0;
			if (memory.kind != ResourceKind::Lds) continue;
			if ((op != ValueOpcode::LoadSharedU32 && op != ValueOpcode::WriteSharedU32) ||
			    memory.data_bits != 32u || memory.secondary_offset != 0u ||
			    (memory.offset & 3u) != 0u ||
			    uint64_t {memory.offset} + LaneTermBytes + 4u > uint64_t {lds_dwords} * 4u ||
			    !IsLaneTerm(inst.Arg(0)))
				return 0;
			accesses.push_back(&inst);
		}
	}
	for (auto* access: accesses) access->SetArg(0, Value(0u));
	return static_cast<uint32_t>(accesses.size());
}

} // namespace Libs::Graphics::ShaderRecompiler::IR
