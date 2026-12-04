#pragma once

#include "graphics/shader/recompiler/ir/ShaderIR.h"

namespace Libs::Graphics::ShaderRecompiler::IR {

// A guest region skipped when EXEC is empty (S_CBRANCH_EXECZ over an S_AND_SAVEEXEC) is entered
// by the whole wave and keeps inactive lanes through Select(exec, new, old) on every write. Where
// that is exact, the region instead branches on the lane's own EXEC bit, so its selects fold
// away. Returns the number of regions converted. Structured programs with one guest lane per
// host invocation only.
uint32_t BranchExecRegions(Program& program);

} // namespace Libs::Graphics::ShaderRecompiler::IR
