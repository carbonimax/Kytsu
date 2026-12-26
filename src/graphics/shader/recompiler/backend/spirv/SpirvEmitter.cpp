#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"

#include "common/assert.h"
#include "graphics/shader/recompiler/backend/spirv/spirvEmitterInternal.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <cstdio>
#include <cstdlib>

namespace Libs::Graphics::ShaderRecompiler::Spirv {

namespace {

[[noreturn]] void Fail(const IR::Program& program, const char* reason) {
	EXIT("SPIR-V validation failed: hash=0x%016" PRIx64 " stage=%u reason=%s\n",
	     program.shader_hash, static_cast<unsigned>(program.stage), reason);
	std::abort();
}

} // namespace

std::vector<uint32_t> EmitProgram(IR::Program& program, ShaderStageInputInfo input_info,
                                  IR::PushData::Window push_data, const Profile& profile,
                                  bool emit_debug_info, ShaderHostFeatures host_features) {
	using namespace Emitter;

	if (!program.srt_plan_complete || !program.resource_tracking_complete ||
	    !program.shader_info_complete) {
		Fail(program, "SPIR-V emitter requires a fully planned native shader program");
	}
	IR::ValidateProgram(program);
	program.bindings = {};
	EmitterState state(program, input_info, profile);
	state.push_data        = push_data;
	state.resource_min_lod = host_features.resource_min_lod;
	// FP_DENORM[5:4] = 3 (FLOAT_MODE 0xf0) keeps f32 denormals; hosts flush them by default.
	state.f32_denorms_preserved =
	    profile.denorm_preserve_f32 && program.stage == ShaderType::Compute &&
	    input_info.compute != nullptr && ((input_info.compute->float_mode >> 4u) & 3u) == 3u;
	if (!host_features.buffer_int64_atomics && program.info.buffer_int64_atomics) {
		Fail(program,
		     "shader requires shaderBufferInt64Atomics, which is not enabled on the host GPU");
	}
	// LDS kept in a storage buffer uses the buffer feature.
	if (program.info.shared_int64_atomics &&
	    !(state.lds_storage_class == spv::StorageClassStorageBuffer
	          ? host_features.buffer_int64_atomics
	          : host_features.shared_int64_atomics)) {
		Fail(program, "shader requires 64-bit shared atomics, which are not enabled on the host GPU");
	}
	if (!host_features.cull_distance &&
	    std::ranges::any_of(program.info.outputs, [](const auto& output) {
		    return output.kind == IR::StageOutputKind::CullDistance;
	    })) {
		Fail(program, "shader requires shaderCullDistance, which is not enabled on the host GPU");
	}
	if (emit_debug_info) {
		char name[64];
		std::snprintf(name, sizeof(name), "rdna2-%016" PRIx64 "-block-byte-pc-plus-one",
		              program.shader_hash);
		state.debug_source = state.builder.AddString(name);
		state.builder.EnableNames();
	}
	const auto* workgroup = ShaderWorkgroupInput(program.stage, input_info);
	// A wave32 pixel shader cannot require a 32-lane subgroup on drivers without fragment
	// subgroup size control (amdvlk: compute only). Packing is also correct in a 32-lane subgroup.
	state.packed_wave32 =
	    (workgroup != nullptr && program.wave_size == 32u && workgroup->host_subgroup_size == 64u) ||
	    (program.stage == ShaderType::Pixel && program.wave_size == 32u &&
	     Emitter::PackedPixelWave32Enabled()) ||
	    (workgroup == nullptr && program.wave_size == 32u &&
	     (program.stage == ShaderType::Vertex || program.stage == ShaderType::Local ||
	      program.stage == ShaderType::TessellationEvaluation) &&
	     host_features.subgroup_size == 64u && Emitter::PackedVertexWave32Enabled());
	state.emulated_lane_id =
	    !host_features.vertex_subgroups &&
	    (program.stage == ShaderType::Vertex || program.stage == ShaderType::Local ||
	     program.stage == ShaderType::TessellationEvaluation);
	state.lane_count =
	    workgroup != nullptr && program.wave_size == 64u && workgroup->host_subgroup_size == 32u
	        ? 2u
	        : 1u;
	// f64 modules keep the software conversion: their 64-bit float modes stay undeclared.
	state.f16_native = profile.native_f16_rte && !program.info.float64;
	DefineModule(state);
	EmitProgram(state);
	if (profile.nonwritable_buffers) {
		DecorateReadOnlyBuffers(state);
	}
	if (state.f16_native_used) {
		// The device's 16- and 64-bit modes may not be independent: declare both widths.
		state.builder.RequireCapability(spv::CapabilityFloat16);
		state.builder.RequireCapability(spv::CapabilityRoundingModeRTE);
		state.builder.RequireCapability(spv::CapabilityDenormPreserve);
		for (const uint32_t width: {16u, 64u}) {
			state.builder.AddExecutionMode(state.main_func, spv::ExecutionModeRoundingModeRTE, width);
			state.builder.AddExecutionMode(state.main_func, spv::ExecutionModeDenormPreserve, width);
		}
		state.builder.AddExecutionMode(state.main_func, spv::ExecutionModeSignedZeroInfNanPreserve,
		                               16u);
	}
	state.builder.AddEntryPoint(ExecutionModelForStage(state.program.stage), state.main_func,
	                            "main", state.interface_variables);

	return state.builder.Build();
}

} // namespace Libs::Graphics::ShaderRecompiler::Spirv
