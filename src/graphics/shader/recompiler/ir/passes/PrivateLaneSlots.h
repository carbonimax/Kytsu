#pragma once

#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <cstdint>

namespace Libs::Graphics::ShaderRecompiler::IR {

// Pixel and vertex shaders keep LDS in one private array per invocation, and DS_*_ADDTID address
// it at 4 * LaneId + offset. When every access has that form each lane only sees its own words, so
// the lane term can go: the addresses become constants, which a driver can keep in registers.
// `lds_dwords` is the size of the private array. Returns the number of rewritten accesses.
[[nodiscard]] uint32_t FoldPrivateLaneSlots(Program& program, uint32_t lds_dwords);

} // namespace Libs::Graphics::ShaderRecompiler::IR
