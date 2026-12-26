#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SHADERRECOMPILER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SHADERRECOMPILER_H_

#include "common/common.h"
#include "common/stringUtils.h"
#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"
#include "graphics/shader/recompiler/ir/passes/Optimizations.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/recompiler/frontend/decode/ShaderDecoder.h"
#include "graphics/shader/shader.h"

#include <array>
#include <bitset>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler {

struct CompileOptions {
	ShaderType                  stage           = ShaderType::Compute;
	uint32_t                    wave_size       = 64;
	uint32_t                    user_data_base  = 0;
	uint64_t                    shader_hash     = 0;
	bool                        dump_ir                    = true;
	bool                        early_dump                 = false;
	bool                        emit_debug_info            = false;
	// Experimental: link S_SWAPPC calls whose target is read from a function table at an entry
	// selected by GPU data. Off by default because such callees may read descriptors through
	// pointers that are also selected by GPU data, which resource tracking cannot plan yet.
	// Set from Config::FunctionTableCallsEnabled() (--function-table-calls / launcher option).
	bool                        function_table_calls       = false;
	const Spirv::Profile*       profile                    = &Spirv::DefaultProfile;
	const char*                 dump_label                 = nullptr;
	std::span<const uint32_t>   user_data;
	std::span<const uint32_t>   back_code;
	ShaderStageInputInfo        input_info;
	ShaderHostFeatures        host_features;
	// IR::ShaderOptimization bits of the optional passes.
	uint32_t                    optimizations = IR::ShaderOptimizationsFromEnvironment();
};

struct TranslateResult {
	IR::Program program;
	std::string decoded_dump;
	std::string cfg_dump;
};

struct CompileResult {
	std::vector<uint32_t>  spirv;
	std::string            decoded_dump;
	std::string            ir_dump;
	IR::Program            program;
};

// Decoded source and typed scalar call queries are retained once per cache source.
struct ShaderSource {
	// One S_SWAPPC_B64 call site, in program order.
	struct Call {
		uint32_t instruction;
		std::array<IR::Value, 2> target;
		// Caller registers whose target queries cross this call: its callee must preserve them.
		std::bitset<128> preserved_registers;
		// Callee address evaluated by the last refresh.
		uint64_t address = 0;
		// A call through a function table in a GPU buffer: the target pair is read at an entry
		// selected by GPU data. Every distinct entry is linked, and a compare chain on the
		// target pair picks the callee.
		struct Table {
			std::array<IR::Value, 4> descriptor;     // V# dwords of the table buffer
			uint32_t                 stride     = 0; // bytes between entries
			uint32_t                 low_offset = 0; // byte offset of the target's low word
		};
		std::optional<Table> table;
		std::vector<uint64_t> table_targets; // distinct raw (unaligned) targets, last refresh
	};
	// The caller followed by one copy of the callee per call site, in call-site order. Each copy
	// returns to its own call site, so a callee called from two sites is linked twice.
	struct Linked {
		struct Function {
			uint32_t offset; // words from the start of the linked code
			uint32_t size;   // words
		};
		std::vector<uint32_t> code;
		Decoder::Program decoded;
		std::vector<Function> functions;      // one per entry of callees
		std::vector<uint64_t> callees;        // aligned addresses in link order
		std::vector<std::vector<uint64_t>> tables; // table_targets per call site at link time
		std::vector<uint32_t> observed_function;
	};
	std::vector<uint32_t> code;
	Decoder::Program decoded;
	IR::ResourcePlan call_targets;
	std::vector<Call> calls;
	uint32_t unsupported_call_pc = UINT32_MAX;
	// Set when a call cannot be linked from the values read by the current refresh (an empty or
	// unreadable function table, or unreadable leaf code): the dispatch must be skipped. Refresh
	// clears it first, so a later table upload can link the same source.
	uint32_t unlinkable_call_pc = UINT32_MAX;
	uint32_t wave_size = 64;
	std::optional<Linked> linked;
	uint64_t revision = 0;
	std::vector<std::pair<uint64_t, uint64_t>> reads;
	// Ranges read to resolve function-table targets, tracked separately from `reads` so the
	// pipeline can reject writes that would make a linked target stale.
	std::vector<std::pair<uint64_t, uint64_t>> table_reads;
};

[[nodiscard]] ShaderSource PrepareShaderSource(std::span<const uint32_t> code,
	                                           const CompileOptions& options);
const Decoder::Program& RefreshShaderSource(ShaderSource& source, const IR::SrtRuntime& runtime);
[[nodiscard]] TranslateResult TranslateProgram(const Decoder::Program& decoded,
	                                           const CompileOptions& options);

[[nodiscard]] TranslateResult TranslateProgram(std::span<const uint32_t> code,
                                               const CompileOptions& options);
[[nodiscard]] CompileResult CompileProgram(TranslateResult translated,
                                           const CompileOptions& options,
                                           const IR::ResourceSpecialization& specialization,
	                                       IR::PushData::Window push_data = {});

// The shader a fatal stop happened in, for its report.
struct FatalShader {
	ShaderType                stage = ShaderType::Compute;
	uint64_t                  hash  = 0;
	std::span<const uint32_t> code;
	std::span<const uint32_t> back_code;
};

// Writes the stage and hash, then the decoded listing (each half of a split shader on its own, the
// back half at the PCs of the fused program), one part per call, so a decoder stop keeps the parts
// already written.
void DescribeFatalShader(const FatalShader&                                shader,
                         const std::function<void(std::string_view text)>& write);

} // namespace Libs::Graphics::ShaderRecompiler

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SHADERRECOMPILER_H_ */
