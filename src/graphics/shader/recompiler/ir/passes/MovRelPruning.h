#pragma once

#include "graphics/shader/recompiler/ir/Block.h"

namespace Libs::Graphics::ShaderRecompiler::IR {

// V_MOVRELS and V_MOVRELD compare M0 with every VGPR index they may reach. Folds to false each
// comparison that an upper bound of M0 rules out; constant propagation then drops the VGPRs past
// that bound. Returns the most comparisons left on one M0.
uint32_t PruneMovRelCandidates(const BlockList& blocks);

// Whether the counter of a loop bounds an M0 that the loop increments (KYTY_MOVREL_COUNTED=0: no).
bool MovRelCountedLoops();

} // namespace Libs::Graphics::ShaderRecompiler::IR
