#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SPIRVEMITTER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SPIRVEMITTER_H_

#include "common/common.h"
#include "common/stringUtils.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"

#include <span>
#include <vector>

namespace Libs::Graphics::ShaderRecompiler::Spirv {

// How storage buffer accesses past the bound range read zero and drop writes (KYTY_BOUNDS_MODE).
enum class StorageBounds : uint8_t {
	Shader, // A branch around every access.
	Select, // Loads read a clamped element and select zero past the end; stores branch.
	// robustBufferAccess2 and nullDescriptor bound the access. Loads and plain stores of dword-only
	// bindings have no check: their range is cut to whole dwords (StorageDeviceRange). Bindings
	// with 8/16-bit views keep the exact range, which the device rounds up to
	// storage_bounds_alignment, so their loads select zero past it and their stores branch.
	Device,
};

// Counters of KYTY_BOUNDS_MODE=2, at Profile::storage_bounds_verify_address.
enum class StorageBoundsCounter : uint32_t {
	OutOfRangeLoads,   // Loads without a branch that the shader check would read as zero.
	NonZeroLoads,      // Of those, unchecked device loads that did not read zero (must stay 0).
	OutOfRangeStores,  // Unchecked stores that the shader check would drop.
	TailReads,         // Selected loads whose device value past the range was not zero.
	Count,
};

// Host device capabilities and user options that change the emitted SPIR-V. Built once per device.
struct Profile {
	bool maintenance8         = false; // Dynamic texel offsets on image samples.
	bool native_float_min_max = false; // NMin/NMax give the guest's NaN and signed-zero results.
	// shaderDenormPreserveFloat32 with a denormBehaviorIndependence other than NONE.
	bool denorm_preserve_f32 = false;
	// OpConvertFToU/FToS saturate and give 0 for NaN, as V_CVT_U32/I32_F32 do. SPIR-V leaves
	// out-of-range conversions undefined, so only a device known to convert this way sets it.
	bool native_float_to_int = false;
	// Guard buffer prefix additions with a compare and select instead of the equivalent umin.
	bool select_prefix_guard = false;
	// OpReadClockKHR tick in picoseconds; 0 without a usable shader clock.
	uint32_t device_clock_period_ps = 0;
	bool subgroup_clock = false; // Subgroup fallback when the device clock is unavailable.
	StorageBounds storage_bounds = StorageBounds::Shader;
	// robustStorageBufferAccessSizeAlignment (1 or 4) with StorageBounds::Device.
	uint32_t storage_bounds_alignment = 4;
	// KYTY_BOUNDS_MODE=2: device address of the StorageBoundsCounter words, 0 otherwise.
	uint64_t storage_bounds_verify_address = 0;
	// 8 and 8_8 sRGB textures sample through sRGB views; without one the shader decodes them.
	bool r8_srgb_views   = false;
	bool r8g8_srgb_views = false;
	// Native float ops: NaN, signed-zero and denormal results may differ from the guest.
	bool relaxed_float = false;
	// Ray queries: recognized traversal loops trace the dispatch's host TLAS.
	bool ray_query = false;
	// shaderEarlyAndLateFragmentTests (VK_AMD_shader_early_and_late_fragment_tests).
	bool early_and_late_fragment_tests = false;
	// OpFConvert to f16 under RoundingModeRTE 16 gives the bits of EmitF32BitsToF16RteBits
	// (v_cvt_f16_f32): AMD with shaderFloat16 and the 16/64-bit float controls it needs.
	bool native_f16_rte = false;
	// A DPP operand that reads within its row of 16 lanes is built from fixed-mask shuffle-xors (DPP
	// row_xmask on AMD) instead of a shuffle by a computed lane, which the AMD driver lowers to a
	// readlane loop over the distinct lanes in a wave64.
	bool dpp_row_xor = false;
	// Pixel shader DPP quad_perm reads go through quad operations, which keep the helper lanes (KYTY_DPP_QUAD_OPS=0: off).
	bool dpp_quad_ops = false;
	// On unless KYTY_SPV_NONWRITABLE=0: the guest buffer arrays of a program that does not write them and
	// has no GLC/DLC access are NonWritable, so the AMD driver loads uniform values (the guest's
	// scalar loads) through the scalar cache instead of holding them in vector registers.
	bool nonwritable_buffers = false;
	// Guest regions skipped when EXEC is empty branch per lane (IR::BranchExecRegions). Votes after
	// the region then need the lanes to reconverge at its merge block, which AMD does and the modules
	// do not ask for (no maximal reconvergence).
	bool exec_branches = false;
	// A Device AcquireRelease fence follows each atomic in pixel shaders and single-wave workgroups,
	// as before multi-wave workgroups dropped it. The AMD driver turns it into waits and L0/L1
	// invalidations; RDNA atomics carry no fence of their own. The emulator leaves it out unless
	// KYTY_PS_ATOMIC_BARRIER=1.
	bool single_wave_atomic_barrier = true;
	// KYTY_CONST_READ_ALIAS (default on, =0 turns it off): a program that writes guest buffers reads its guest scalar loads through
	// a NonWritable view of the same binding, so the AMD driver loads them through the scalar cache
	// instead of vector registers. The guest's scalar loads do not see the program's own writes either
	// (scalar data cache) unless it runs S_DCACHE_INV, which keeps the plain path, as do coherent
	// access and writes through a device address.
	bool const_read_alias = false;
	// A pixel shader reads its centroid (or sample) I and J from one InterpolateAtCentroid (or
	// InterpolateAtSample) of BaryCoordKHR instead of one call per component: with two calls, each
	// read on its own component, the AMD driver returned I for J. On for AMD;
	// KYTY_BARY_INTERP_ONCE=0 turns it off, any other value on.
	bool bary_interp_once = false;
	// The driver compiles a memory fence, or an Acquire or Release atomic, on buffer or image memory to
	// a wait of the whole workgroup (s_barrier): FenceJoinsWorkgroup.
	bool fence_joins_workgroup = false;
};

// Descriptor range of a storage binding of `range` bytes whose shader leaves loads and plain stores
// to the device. Without 8/16-bit views every access is a whole dword, so cutting the range to
// whole dwords makes the device drop exactly the dwords the shader check drops, whatever the
// robustness alignment. 0 means a null descriptor.
[[nodiscard]] constexpr uint64_t StorageDeviceRange(const Profile& profile, uint64_t range,
                                                   bool subword) {
	if (profile.storage_bounds != StorageBounds::Device || subword ||
	    profile.storage_bounds_alignment == 1u) {
		return range;
	}
	return range & ~uint64_t {3};
}

inline constexpr Profile DefaultProfile {};

// Locations of the pixel parameter inputs read only per-vertex or flat. Both stages declare these
// varyings as integers so their 32-bit words cross the stage interface unchanged.
[[nodiscard]] uint32_t PixelRawParameterMask(const ShaderPixelInputInfo&     info,
                                             std::span<const IR::StageInput> inputs);

// Resets and writes backend IDs and descriptor indices; do not emit the same program concurrently.
std::vector<uint32_t> EmitProgram(IR::Program& program, ShaderStageInputInfo input_info,
                                  IR::PushData::Window push_data       = {},
                                  const Profile&       profile         = DefaultProfile,
                                  bool                 emit_debug_info = false,
                                  ShaderHostFeatures   host_features   = {});

} // namespace Libs::Graphics::ShaderRecompiler::Spirv

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_RECOMPILER_SPIRVEMITTER_H_ */
