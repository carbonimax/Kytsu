#include "graphics/shader/shader.h"

#include "common/alignment.h"
#include "graphics/guest_gpu/gpuCapture.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/emulatorConfig.h"
#include "common/guestMemory.h"
#if defined(KYTY_FEX_GUEST)
#include "fex/fexGuest.h"
#endif
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/Tessellation.h"
#include "graphics/shader/recompiler/frontend/decode/ShaderDecoder.h"
#include "graphics/shader/shaderCompiler.h"
#include "graphics/shader/shaderPretranslate.h"
#include "graphics/shader/shaderVertexMetadata.h"
#include "kernel/memory.h"
#include "libs/errno.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <chrono>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <xxhash.h>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h>
#endif

namespace Libs::Graphics {

struct OwnedShaderMetadata {
	ShaderUserData users {};
	std::vector<uint16_t> direct;
	std::array<std::vector<ShaderSharp>,4> sharp;
	std::vector<ShaderSemantic> semantics;
};
// A mapped shader and its vertex metadata, parsed once when it is mapped.
struct ShaderMapData: ShaderMappedData {
	ShaderVertexMetadata vertex;
	const char*          vertex_error = nullptr;
	std::shared_ptr<OwnedShaderMetadata> owned;
};

struct ShaderMapEntry {
	ShaderMapData data;
	uint64_t      hash;
};

static std::unique_ptr<std::unordered_map<uint64_t, ShaderMapEntry>> g_shader_map;
static std::mutex                                                      g_shader_map_mutex;
// Grows with every change of the map, under its mutex: a kept entry (ShaderMapMemoSlot) holds until then.
static std::atomic<uint64_t>                                           g_shader_map_edits {1};
static std::unordered_map<uint64_t, ShaderTessellationInputInfo>       g_tess_layouts;
static std::mutex                                                      g_tess_layouts_mutex;

void ShaderInit() {
	EXIT_IF(g_shader_map != nullptr);

	g_shader_map = std::make_unique<std::unordered_map<uint64_t, ShaderMapEntry>>();
}

// The program's code and, at align16(code size), its literal buffer, as sized by the 0x30-byte
// footer that ends a binary; the whole binary when the footer is unknown.
static uint32_t ShaderProgramSize(const uint32_t* binary, uint32_t size) {
	constexpr uint32_t FooterSize = 0x30;
	if (size < FooterSize) return size;
	// Magic, then version, code size and literal buffer size at +0x10.
	const auto* footer = binary + (size - FooterSize) / 4;
	const auto  end    = Common::AlignUp(uint64_t {footer[5]}, 16) + footer[6];
	if (std::memcmp(footer, "barefoot", 8) != 0 || footer[4] != 1 || footer[5] == 0 ||
	    end % 4 != 0 || end > size - FooterSize) {
		return size;
	}
	return static_cast<uint32_t>(end);
}

void ShaderMapUserData(uint64_t addr, const ShaderMappedData& data) {
	EXIT_IF(g_shader_map == nullptr);

	if (addr == 0 || data.code_size_bytes == 0 || data.code_size_bytes % sizeof(uint32_t) != 0) {
		EXIT("ShaderMapUserData shader=0x%016" PRIx64 " has invalid shader_size=0x%08" PRIx32 "\n",
		     addr, data.code_size_bytes);
	}
	const bool guest = Common::GuestMemory::base != 0;
	if (!guest && GpuCapture::Enabled()) {
		GpuCapture::Shader shader {.address             = addr,
		                           .user_data           = reinterpret_cast<uint64_t>(data.user_data),
		                           .input_semantics     = reinterpret_cast<uint64_t>(data.input_semantics),
		                           .type                = static_cast<uint32_t>(data.type),
		                           .code_size_bytes     = data.code_size_bytes,
		                           .scratch_size_dwords = data.scratch_size_dwords,
		                           .num_input_semantics = data.num_input_semantics};
		static_assert(sizeof(GpuCapture::Shader::Register) == sizeof(ShaderRegister));
		const auto* cx = reinterpret_cast<const GpuCapture::Shader::Register*>(data.cx_registers);
		const auto* sh = reinterpret_cast<const GpuCapture::Shader::Register*>(data.sh_registers);
		shader.cx_registers.assign(cx, cx + (cx != nullptr ? data.num_cx_registers : 0));
		shader.sh_registers.assign(sh, sh + (sh != nullptr ? data.num_sh_registers : 0));
		GpuCapture::KeepShader(std::move(shader));
	}
	const auto*   binary = reinterpret_cast<const uint32_t*>(addr);
	ShaderMapData mapped {data};
	// Later lookups read this copy instead of the guest header.
	if (data.input_semantics != nullptr) {
		std::copy_n(data.input_semantics,
		            std::min(data.num_input_semantics, ShaderMappedData::MaxInputSemantics),
		            mapped.input_semantics_snapshot.begin());
	}
	// Translation reads the bytes the hash covers.
	if (!guest) mapped.code_size_bytes = ShaderProgramSize(binary, data.code_size_bytes);
	const auto hash = guest ? uint64_t {0} : XXH3_64bits(binary, mapped.code_size_bytes);
	if (!guest && PerfStats::CompileLogEnabled()) {
		PerfStats::CompileLogLine("R %" PRIu64 " %016" PRIx64 " %u %u", PerfStats::SteadyUs(), hash,
		                          static_cast<uint32_t>(data.type), mapped.code_size_bytes / 4u);
	}
	if (!guest) {
		// Pretranslation keys on the same code size as translation.
		ShaderPretranslate::OnShaderRegistered(addr, hash, mapped);
	}
	if (guest) {
		mapped.owned=std::make_shared<OwnedShaderMetadata>();
		auto& owner=*mapped.owned;
		if (data.num_input_semantics) {
			EXIT_IF(!data.input_semantics);
			owner.semantics.assign(data.input_semantics,data.input_semantics+data.num_input_semantics);
			mapped.input_semantics=owner.semantics.data();
		}
		if (data.user_data) {
			owner.users=*data.user_data;
			if (owner.users.direct_resource_count) {
				EXIT_IF(!owner.users.direct_resource_offset);
				owner.direct.assign(owner.users.direct_resource_offset,owner.users.direct_resource_offset+owner.users.direct_resource_count);
			}
			owner.users.direct_resource_offset=owner.direct.data();
			for (size_t i=0;i<owner.sharp.size();++i) {
				if (owner.users.sharp_resource_count[i]) {
					EXIT_IF(!owner.users.sharp_resource_offset[i]);
					owner.sharp[i].assign(owner.users.sharp_resource_offset[i],owner.users.sharp_resource_offset[i]+owner.users.sharp_resource_count[i]);
				}
				owner.users.sharp_resource_offset[i]=owner.sharp[i].data();
			}
			mapped.user_data=&owner.users;
		}
	}
	// The register pointers are only valid during this call.
	mapped.cx_registers = mapped.sh_registers = nullptr;
	mapped.num_cx_registers = mapped.num_sh_registers = 0;
	mapped.vertex_error =
	    ShaderReadVertexMetadata(data, HW::UserSgprInfo::SGPRS_MAX, mapped.vertex);
	std::scoped_lock lock(g_shader_map_mutex);
	(*g_shader_map)[addr] = {mapped, hash};
	g_shader_map_edits.fetch_add(1, std::memory_order_release);
}

uint32_t DrawLookupMemoMode() noexcept {
	static const uint32_t mode = [] {
		const char* value = std::getenv("KYTY_DRAW_LOOKUP_MEMO");
		const auto  m     = value == nullptr ? 1u : static_cast<uint32_t>(std::strtoul(value, nullptr, 10));
		if (value != nullptr) {
			std::printf("KYTY_DRAW_LOOKUP_MEMO=%u\n", m);
		}
		return m;
	}();
	return mode == 1 && PerfStats::AbOff("draw_lookup_memo") ? 0u : mode;
}

// KYTY_DRAW_LOOKUP_MEMO: an entry of the shader map as read when the map had `edits` changes.
struct ShaderMapMemoSlot {
	uint64_t       address = 0;
	uint64_t       edits   = 0;
	ShaderMapEntry entry {};
};

// KYTY_DRAW_LOOKUP_MEMO=2: a kept entry against the map's.
static void ShaderCheckKeptEntry(uint64_t addr, const ShaderMapEntry& kept, const ShaderMapEntry& entry) {
	const auto& a = kept.data;
	const auto& b = entry.data;
	if (kept.hash == entry.hash && a.type == b.type && a.user_data == b.user_data &&
	    a.input_semantics == b.input_semantics && a.num_input_semantics == b.num_input_semantics &&
	    a.code_size_bytes == b.code_size_bytes && a.scratch_size_dwords == b.scratch_size_dwords &&
	    a.vertex_error == b.vertex_error && a.vertex.vertex_buffer_reg == b.vertex.vertex_buffer_reg &&
	    a.vertex.vertex_attrib_reg == b.vertex.vertex_attrib_reg &&
	    a.vertex.input_semantics.data() == b.vertex.input_semantics.data() &&
	    a.vertex.input_semantics.size() == b.vertex.input_semantics.size() &&
	    std::memcmp(a.input_semantics_snapshot.data(), b.input_semantics_snapshot.data(),
	                sizeof(a.input_semantics_snapshot)) == 0) {
		return;
	}
	PerfStats::Add(PerfStats::Counter::DlDiffs, 1);
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 32u) {
		std::printf("KYTY_DRAW_LOOKUP_MEMO=2: shader 0x%016" PRIx64 " kept hash=%016" PRIx64 " map hash=%016" PRIx64 "\n",
		            addr, kept.hash, entry.hash);
	}
}

static ShaderMapEntry ShaderGetMappedData(uint64_t addr, const char* label) {
	EXIT_IF(g_shader_map == nullptr);

	// A recorded capture notes every lookup, and biased entries own their metadata: both use the map.
	const uint32_t memo = Common::GuestMemory::base == 0 && !GpuCapture::Recording() ? DrawLookupMemoMode() : 0u;
	ShaderMapMemoSlot* slot = nullptr;
	if (memo != 0) {
		static thread_local std::unique_ptr<std::array<ShaderMapMemoSlot, 256>> slots;
		if (slots == nullptr) {
			slots = std::make_unique<std::array<ShaderMapMemoSlot, 256>>();
		}
		// Shader code is aligned to 256 bytes.
		slot = &(*slots)[((addr >> 8u) ^ (addr >> 16u)) % slots->size()];
		if (slot->address == addr && slot->edits == g_shader_map_edits.load(std::memory_order_acquire)) {
			if (memo == 1) {
				return slot->entry;
			}
		} else {
			PerfStats::Add(PerfStats::Counter::DlShaderMisses, 1);
		}
	}

	std::scoped_lock lock(g_shader_map_mutex);

	if (auto iter = g_shader_map->find(addr); iter != g_shader_map->end()) {
		if (Common::GuestMemory::base == 0 && GpuCapture::Recording()) GpuCapture::UseShader(addr);
		if (slot != nullptr) {
			const auto edits = g_shader_map_edits.load(std::memory_order_relaxed);
			if (slot->address == addr && slot->edits == edits) {
				ShaderCheckKeptEntry(addr, slot->entry, iter->second);
			}
			*slot = {addr, edits, iter->second};
		}
		return iter->second;
	}

	EXIT("%s shader=0x%016" PRIx64 " is missing from ShaderMap\n", label, addr);
}

ShaderMappedData ShaderGetMappedMetadata(uint64_t address,std::shared_ptr<const void>* owner) {
	auto entry=ShaderGetMappedData(address,"ShaderGetMappedMetadata");
	*owner=entry.data.owned;
	return entry.data;
}
#include "graphics/shader/gpuCodeCapture.inc.h"
static ShaderMapEntry ShaderGetProgramData(uint64_t address,const char* label,const std::shared_ptr<const ComputeCodeSnapshot>& snapshot) {
	if (!snapshot) { EXIT_NOT_IMPLEMENTED(Common::GuestMemory::base!=0); return ShaderGetMappedData(address,label); }
	EXIT_IF(snapshot->guest_address!=address || !ComputeCodeSnapshotCurrent(*snapshot));
	ShaderMapData data {snapshot->metadata};
	data.vertex_error=ShaderReadVertexMetadata(snapshot->metadata,HW::UserSgprInfo::SGPRS_MAX,data.vertex);
	return {std::move(data),snapshot->hash};
}
static ShaderParams GetShaderParams(uint64_t shader_addr, uint64_t hash,
	                                std::span<const uint32_t> user_data,
	                                const ShaderMappedData& data, uint32_t user_data_base = 0,const std::shared_ptr<const ComputeCodeSnapshot>& snapshot = {}) {
	const auto code_words = data.code_size_bytes / sizeof(uint32_t);
	EXIT_NOT_IMPLEMENTED(Common::GuestMemory::base!=0 && (!snapshot || !ComputeCodeSnapshotCurrent(*snapshot)));
	const auto code = snapshot ? std::span<const uint32_t>(snapshot->code) : std::span {reinterpret_cast<const uint32_t*>(shader_addr), code_words};
	ShaderParams params {
	    .code            = code,
	    .user_data_count = static_cast<uint32_t>(user_data.size()) + user_data_base,
	    .hash            = hash,
	    .guest_address   = snapshot ? shader_addr : 0,
	    .guest_snapshot  = snapshot,
	};
	EXIT_IF(user_data.size() > HW::UserSgprInfo::SGPRS_MAX ||
	        params.user_data_count > params.user_data.size());
	std::copy(user_data.begin(), user_data.end(), params.user_data.begin() + user_data_base);
	return params;
}

static void ShaderDetectBuffers(ShaderVertexInputInfo& info) {
	KYTY_PROFILER_FUNCTION();

	info.buffers_num = 0;

	for (int ri = 0; ri < info.resources_num; ri++) {
		const auto& r = info.resources[ri];

		auto& destination = info.resources_dst[ri];
		int bi = 0;
		for (; bi < info.buffers_num; bi++) {
			auto& b = info.buffers[bi];

			uint64_t stride = b.stride;

			if (stride == r.Stride() &&
			    b.fetch_index == destination.fetch_index) {
				uint64_t rbase   = r.Base48();
				uint64_t base    = std::min(rbase, b.addr);
				uint64_t offset1 = rbase - base;
				uint64_t offset2 = b.addr - base;

				if (offset1 < stride && offset2 < stride) {
					EXIT_NOT_IMPLEMENTED(b.num_records != r.NumRecords());
					b.addr = base;
					break;
				}
			}
		}

		if (bi == info.buffers_num) {
			EXIT_NOT_IMPLEMENTED(info.buffers_num >= ShaderVertexInputInfo::RES_MAX);
			info.buffers[bi] = {.addr = r.Base48(),
			                    .stride = r.Stride(),
			                    .num_records = r.NumRecords(),
			                    .fetch_index = destination.fetch_index};
			info.buffers_num++;
		}
		destination.buffer_index = bi;
	}
}

static void ShaderApplyAttribSemantics(ShaderVertexInputInfo& info,
                                       std::span<const ShaderSemantic> input_semantics,
                                       const uint32_t* attrib, const uint32_t* buffer) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(attrib == nullptr || buffer == nullptr);

	const bool debug_dump = Config::GraphicsDebugDumpEnabled();

	for (uint32_t i = 0; i < input_semantics.size(); i++) {
		const auto& in = input_semantics[i];

		EXIT_NOT_IMPLEMENTED(in.static_vb_index == 1 || in.static_attribute == 1);

		uint32_t reg  = in.hardware_mapping;
		uint32_t size = in.size_in_elements;

		if (debug_dump) {
			LOGF("reg = %u, size = %u, va[%u] = 0x%08" PRIx32 "\n", reg, size, i,
			     attrib[in.semantic]);
		}

		size_t index = attrib[in.semantic] & 0x1fu;
		auto   format =
		    static_cast<Prospero::VertexAttribFormat>((attrib[in.semantic] >> 5u) & 0x1ffu);
		uint32_t offset      = (attrib[in.semantic] >> 14u) & 0xfffu;
		uint32_t fetch_index = (attrib[in.semantic] >> 26u) & 0x1u;

		EXIT_NOT_IMPLEMENTED(index >= ShaderVertexInputInfo::RES_MAX);

		const auto* sharp = &buffer[index * 4];

		EXIT_NOT_IMPLEMENTED(info.resources_num >= ShaderVertexInputInfo::RES_MAX);

		auto& r           = info.resources[info.resources_num];
		auto& rd          = info.resources_dst[info.resources_num];
		rd.register_start = static_cast<int>(reg);
		rd.registers_num  = static_cast<int>(size);
		rd.attr_id        = static_cast<int>(in.semantic);
		rd.fetch_index    = fetch_index;
		r.fields[0]       = sharp[0];
		r.fields[1]       = sharp[1];
		r.fields[2]       = sharp[2];
		r.fields[3]       = sharp[3];
		EXIT_NOT_IMPLEMENTED(r.AddTid());
		EXIT_NOT_IMPLEMENTED(r.SwizzleEnabled());
		if (format != Prospero::VertexAttribFormat::kInvalid) {
			const auto                   format_raw    = static_cast<uint32_t>(format);
			const auto                   buffer_format = format_raw >> 2u;
			const auto                   channels      = (format_raw & 3u) + 1u;
			// Vertex attribute formats encode the buffer format above the two channel-count bits.
			// The fetch prolog selects X001, XY01, XYZ1, or XYZW from that count.
			r.fields[3] = (r.fields[3] & ~((0x7fu << 12u) | 0xfffu)) |
			              (buffer_format << 12u) |
			              DstSel(4, channels > 1u ? 5u : 0u, channels > 2u ? 6u : 0u,
			                     channels > 3u ? 7u : 1u);
		}
		if (offset != 0) {
			r.UpdateAddress48(r.Base48() + offset);
		}

		info.resources_num++;
	}
}

static constexpr uint32_t PsInputSupportedBits = 0x0000ffffu;

// SPI_PS_INPUT_ENA/ADDR combinations the pixel input layout supports.
static bool ShaderPsInputsSupported(uint32_t ps_input_ena, uint32_t ps_input_addr) {
	return (ps_input_ena & ~PsInputSupportedBits) == 0 && (ps_input_addr & ~PsInputSupportedBits) == 0;
}

static uint32_t ShaderCalcPsSystemInputBase(uint32_t ps_input_ena, uint32_t ps_input_addr) {
	constexpr uint32_t ps_input_persp_sample    = 0x00000001u;
	constexpr uint32_t ps_input_persp_center    = 0x00000002u;
	constexpr uint32_t ps_input_persp_centroid  = 0x00000004u;
	constexpr uint32_t ps_input_persp_pull      = 0x00000008u;
	constexpr uint32_t ps_input_linear_sample   = 0x00000010u;
	constexpr uint32_t ps_input_linear_center   = 0x00000020u;
	constexpr uint32_t ps_input_linear_centroid = 0x00000040u;
	constexpr uint32_t ps_input_line_stipple    = 0x00000080u;
	constexpr uint32_t ps_input_pos_xy          = 0x00000300u;
	constexpr uint32_t ps_input_pos_z           = 0x00000400u;
	constexpr uint32_t ps_input_pos_w           = 0x00000800u;
	constexpr uint32_t ps_input_front_face      = 0x00001000u;
	constexpr uint32_t ps_input_ancillary       = 0x00002000u;
	constexpr uint32_t ps_input_sample_coverage = 0x00004000u;
	constexpr uint32_t ps_input_pos_fixed_pt    = 0x00008000u;
	constexpr uint32_t supported_ps_input_bits =
	    ps_input_persp_sample | ps_input_persp_center | ps_input_persp_centroid |
	    ps_input_persp_pull | ps_input_linear_sample | ps_input_linear_center |
	    ps_input_linear_centroid | ps_input_line_stipple | ps_input_pos_xy | ps_input_pos_z |
	    ps_input_pos_w | ps_input_front_face | ps_input_ancillary | ps_input_sample_coverage |
	    ps_input_pos_fixed_pt;

	static_assert(supported_ps_input_bits == PsInputSupportedBits);
	EXIT_NOT_IMPLEMENTED((ps_input_ena & ~supported_ps_input_bits) != 0);
	EXIT_NOT_IMPLEMENTED((ps_input_addr & ~supported_ps_input_bits) != 0);
	// SPI_PS_INPUT_ADDR lays the VGPRs out; SPI_PS_INPUT_ENA is the part of them the hardware
	// fills, an input in ADDR alone keeps its VGPRs with undefined values.
	if (ps_input_ena != ps_input_addr) {
		static std::atomic_flag logged = ATOMIC_FLAG_INIT;
		if (!logged.test_and_set(std::memory_order_relaxed)) {
			LOGF("PS inputs: SPI_PS_INPUT_ENA = 0x%08" PRIx32 ", SPI_PS_INPUT_ADDR = 0x%08" PRIx32
			     ", the VGPRs laid out as ADDR (first pair only)\n",
			     ps_input_ena, ps_input_addr);
		}
	}

	const uint32_t inputs = ps_input_addr;
	uint32_t       reg    = 0;
	if ((inputs & ps_input_persp_sample) != 0) {
		reg += 2;
	}
	if ((inputs & ps_input_persp_center) != 0) {
		reg += 2;
	}
	if ((inputs & ps_input_persp_centroid) != 0) {
		reg += 2;
	}
	if ((inputs & ps_input_persp_pull) != 0) {
		reg += 3;
	}
	if ((inputs & ps_input_linear_sample) != 0) {
		reg += 2;
	}
	if ((inputs & ps_input_linear_center) != 0) {
		reg += 2;
	}
	if ((inputs & ps_input_linear_centroid) != 0) {
		reg += 2;
	}
	if ((inputs & ps_input_line_stipple) != 0) {
		reg += 1;
	}
	return reg;
}

// The pixel input VGPR layout (what translation reads, see BuildStageTranslationKey) from
// SPI_PS_INPUT_ENA, SPI_PS_INPUT_ADDR and SPI_PS_IN_CONTROL.
static void ShaderSetPixelInputLayout(uint32_t ps_input_ena, uint32_t ps_input_addr,
                                      uint32_t ps_in_control, ShaderPixelInputInfo& ps_info) {
	// SPI_PS_IN_CONTROL: NUM_INTERP occupies bits 5:0 and PS_W32_EN is bit 15.
	ps_info.input_num = ps_in_control & 0x3fu;
	if ((ps_in_control & 0x8000u) != 0) {
		ps_info.wave_size = 32;
	}
	ps_info.ps_system_input_base = ShaderCalcPsSystemInputBase(ps_input_ena, ps_input_addr);
	// The VGPRs follow ADDR (layout_inputs); the barycentric pairs are read only when the hardware
	// fills them too (active_inputs). A system VGPR in ADDR alone keeps its slot and gets a value
	// anyway, so the VGPRs after it stay where the shader reads them.
	const uint32_t layout_inputs = ps_input_addr;
	const uint32_t active_inputs = ps_input_ena & ps_input_addr;
	if ((active_inputs & 0x00000001u) != 0) {
		ps_info.ps_perspective_sample_vgpr = 0;
	}
	if ((active_inputs & 0x00000002u) != 0) {
		ps_info.ps_perspective_center_vgpr = (layout_inputs & 0x00000001u) != 0 ? 2u : 0u;
	}
	if ((active_inputs & 0x00000004u) != 0) {
		ps_info.ps_perspective_centroid_vgpr = 2u * std::popcount(layout_inputs & 0x3u);
	}
	ps_info.ps_pos_x      = (layout_inputs & 0x00000100u) != 0;
	ps_info.ps_pos_y      = (layout_inputs & 0x00000200u) != 0;
	ps_info.ps_pos_z      = (layout_inputs & 0x00000400u) != 0;
	ps_info.ps_pos_w      = (layout_inputs & 0x00000800u) != 0;
	ps_info.ps_front_face = (layout_inputs & 0x00001000u) != 0;
	ps_info.ps_ancillary  = (layout_inputs & 0x00002000u) != 0;
	ps_info.ps_sample_coverage_input = (layout_inputs & 0x00004000u) != 0;
	ps_info.ps_pos_fixed_pt          = (layout_inputs & 0x00008000u) != 0;
	if (ps_info.ps_sample_coverage_input) {
		static std::atomic_flag logged = ATOMIC_FLAG_INIT;
		if (!logged.test_and_set(std::memory_order_relaxed)) {
			LOGF("ShaderSetPixelInputLayout(): SPI_PS_INPUT_ENA.SAMPLE_COVERAGE is reserved but "
			     "not implemented yet; the register reads as zero\n");
		}
	}
}

// Biased draws: the used part of the vertex attribute and buffer tables.
struct GuestVertexTables {
	uint64_t                                                  attrib       = 0;
	uint64_t                                                  buffer       = 0;
	uint32_t                                                  attrib_count = 0;
	std::array<uint32_t, 64>                                  attrib_words {};
	std::array<uint32_t, ShaderVertexInputInfo::RES_MAX * 4u> buffer_words {};
};
// Read once by ShaderPrefetchGuestVertexTablesGuest outside the render context lock; the static
// vertex input path of the same draw consumes this copy.
static thread_local std::optional<GuestVertexTables> g_guest_vertex_tables;

static void ShaderGuestVertexTableAddresses(const ShaderVertexMetadata& metadata, const HW::UserSgprInfo& user_sgpr, GuestVertexTables& tables) {
	tables.attrib = static_cast<uint64_t>(user_sgpr.value[metadata.vertex_attrib_reg]) | (static_cast<uint64_t>(user_sgpr.value[metadata.vertex_attrib_reg + 1]) << 32u);
	tables.buffer = static_cast<uint64_t>(user_sgpr.value[metadata.vertex_buffer_reg]) | (static_cast<uint64_t>(user_sgpr.value[metadata.vertex_buffer_reg + 1]) << 32u);
	tables.attrib_count = 0;
	for (const auto& in: metadata.input_semantics) tables.attrib_count = std::max<uint32_t>(tables.attrib_count, static_cast<uint32_t>(in.semantic) + 1u);
}

// One checked read set over both tables. A GPU deadline selects GPU authority and requires GPU_READ.
static Libs::LibKernel::Memory::DirectCpuStatus ShaderReadGuestVertexTables(const ShaderVertexMetadata& metadata, GuestVertexTables& tables, uint64_t& failed_address, uint32_t& failed_dwords, std::optional<std::chrono::steady_clock::time_point> gpu_deadline = {}, bool retry_at_packet_boundary = false) {
	using namespace Libs::LibKernel::Memory;
	DirectCpuSrtReadSet reads;
	if (gpu_deadline) {
		if (retry_at_packet_boundary && std::chrono::steady_clock::now() >= *gpu_deadline) return DirectCpuStatus::RetryAuthority;
		if (const auto status = reads.BeginGpuRead(*gpu_deadline, retry_at_packet_boundary); status != DirectCpuStatus::Ready) return status;
	}
	const auto read = [&](uint64_t address, uint32_t* out, uint32_t dwords) {
		if (dwords == 0 || reads.Read(address, {out, dwords})) return true;
		failed_address = address;
		failed_dwords  = dwords;
		return false;
	};
	const auto status = [&] { return reads.Status(); };
	if (!read(tables.attrib, tables.attrib_words.data(), tables.attrib_count)) return status();
	uint32_t buffer_count = 0;
	for (const auto& in: metadata.input_semantics) buffer_count = std::max(buffer_count, (tables.attrib_words[in.semantic] & 0x1fu) + 1u);
	buffer_count = std::min<uint32_t>(buffer_count, ShaderVertexInputInfo::RES_MAX);
	if (!read(tables.buffer, tables.buffer_words.data(), buffer_count * 4u)) return status();
	return reads.Seal();
}

static bool ShaderGetStaticVertexInputInfo(uint64_t shader_addr, const HW::UserSgprInfo& user_sgpr,
                                           uint32_t user_sgpr_num, const HW::ShaderRegisters& sh,
                                           const ShaderMapData&   data,
                                           ShaderVertexInputInfo& info) {
	KYTY_PROFILER_FUNCTION();

	info = {};

	info.pa_cl_vs_out_cntl = sh.m_paClVsOutCntl;

	EXIT_NOT_IMPLEMENTED(shader_addr == 0);
	info.scratch_size_dwords = data.scratch_size_dwords;

	if (data.user_data == nullptr) {
		LOGF("ShaderGetVertexInputInfo(): no user data for shader=0x%016" PRIx64
		     " user_sgpr_num=%u\n",
		     shader_addr, user_sgpr_num);
	}
	if (data.vertex_error != nullptr) {
		LOGF("ShaderGetVertexInputInfo(): invalid vertex metadata shader=0x%016" PRIx64 ": %s\n",
		     shader_addr, data.vertex_error);
		return false;
	}
	const auto& metadata = data.vertex;

	if (metadata.vertex_attrib_reg >= 0) {
		// The metadata check bounds the registers by SGPRS_MAX; the draw only loads user_sgpr_num.
		if (metadata.vertex_buffer_reg < 0 || user_sgpr_num > HW::UserSgprInfo::SGPRS_MAX ||
		    static_cast<uint32_t>(metadata.vertex_attrib_reg) + 1u >= user_sgpr_num ||
		    static_cast<uint32_t>(metadata.vertex_buffer_reg) + 1u >= user_sgpr_num) {
			LOGF("ShaderGetVertexInputInfo(): vertex table pointer exceeds user SGPRs "
			     "shader=0x%016" PRIx64 " user_sgpr_num=%u attrib_reg=%d buffer_reg=%d\n",
			     shader_addr, user_sgpr_num, metadata.vertex_attrib_reg, metadata.vertex_buffer_reg);
			return false;
		}
		info.fetch_external   = false;
		info.fetch_embedded   = true;
		info.fetch_attrib_reg = metadata.vertex_attrib_reg;
		info.fetch_buffer_reg = metadata.vertex_buffer_reg;

		const auto* attrib = reinterpret_cast<const uint32_t*>(
		    static_cast<uint64_t>(user_sgpr.value[metadata.vertex_attrib_reg]) |
		    (static_cast<uint64_t>(user_sgpr.value[metadata.vertex_attrib_reg + 1]) << 32u));
		const auto* buffer = reinterpret_cast<const uint32_t*>(
		    static_cast<uint64_t>(user_sgpr.value[metadata.vertex_buffer_reg]) |
		    (static_cast<uint64_t>(user_sgpr.value[metadata.vertex_buffer_reg + 1]) << 32u));

		if (attrib == nullptr || buffer == nullptr) {
			LOGF("ShaderGetVertexInputInfo(): null vertex table pointer shader=0x%016" PRIx64 "\n",
			     shader_addr);
			return false;
		}
		// Copy the used part of both tables through the backing: a table sharing a 4 KiB page
		// with GPU-written bytes would otherwise fault on the GPU thread and drain the GPU; only
		// GPU-written bytes the read covers are synchronized.
		// KYTY_VERTEX_TABLE_BACKING_READS=0 reads them in place.
		static std::atomic<int64_t> backing_reads_once {Common::OnceUnset};
		const auto backing_reads = static_cast<bool>(Common::Once(backing_reads_once, [] {
			const char* value = std::getenv("KYTY_VERTEX_TABLE_BACKING_READS");
			return value == nullptr || std::strcmp(value, "0") != 0;
		}));
		std::array<uint32_t, 64>                                   attrib_copy {};
		std::array<uint32_t, ShaderVertexInputInfo::RES_MAX * 4u> buffer_copy {};
		uint32_t attrib_count = 0;
		for (const auto& in: metadata.input_semantics) {
			attrib_count = std::max<uint32_t>(attrib_count, static_cast<uint32_t>(in.semantic) + 1u);
		}
		if (Common::GuestMemory::base == 0 && GpuCapture::Recording()) {
			GpuCapture::Touch(reinterpret_cast<uint64_t>(attrib), uint64_t {attrib_count} * sizeof(uint32_t));
			GpuCapture::Touch(reinterpret_cast<uint64_t>(buffer), sizeof(buffer_copy));
		}
		if (Common::GuestMemory::base != 0) {
			// Biased domain: the copy the draw prefetched, else one CPU read set; never the guest pointer.
			if (attrib_count > attrib_copy.size()) EXIT("GUEST_DRAW_REFUSED phase=vertex_table attribs=%u\n", attrib_count);
			GuestVertexTables tables;
			ShaderGuestVertexTableAddresses(metadata, user_sgpr, tables);
			const auto& frozen = g_guest_vertex_tables;
			if (frozen && frozen->attrib == tables.attrib && frozen->buffer == tables.buffer && frozen->attrib_count == tables.attrib_count) {
				tables = *frozen;
			} else {
				uint64_t failed_address = 0;
				uint32_t failed_dwords  = 0;
				if (const auto status = ShaderReadGuestVertexTables(metadata, tables, failed_address, failed_dwords); status != Libs::LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=vertex_table address=%llx dwords=%u status=%u route=cpu\n", static_cast<unsigned long long>(failed_address), failed_dwords, unsigned(status));
			}
			attrib_copy = tables.attrib_words;
			buffer_copy = tables.buffer_words;
			attrib = attrib_copy.data();
			buffer = buffer_copy.data();
		} else if (backing_reads && GuestGpu::IsGpuThread() && attrib_count <= attrib_copy.size()) {
			const auto read_table = [](const uint32_t* table, uint32_t* out, uint32_t dwords) {
				const auto address = reinterpret_cast<uint64_t>(table);
				if (dwords != 0 && !Libs::LibKernel::Memory::TryReadBufferBacking(
				                       address, out, dwords * sizeof(uint32_t))) {
					Libs::LibKernel::Memory::GuardNativeRawRead("shader_table", address, uint64_t(dwords) * sizeof(uint32_t));
					std::memcpy(out, table, dwords * sizeof(uint32_t));
				}
			};
			read_table(attrib, attrib_copy.data(), attrib_count);
			uint32_t buffer_count = 0;
			for (const auto& in: metadata.input_semantics) {
				buffer_count = std::max(buffer_count, (attrib_copy[in.semantic] & 0x1fu) + 1u);
			}
			buffer_count = std::min<uint32_t>(buffer_count, ShaderVertexInputInfo::RES_MAX);
			read_table(buffer, buffer_copy.data(), buffer_count * 4u);
			attrib = attrib_copy.data();
			buffer = buffer_copy.data();
		}
		ShaderApplyAttribSemantics(info, metadata.input_semantics, attrib, buffer);
		ShaderDetectBuffers(info);
	}
	return true;
}

static void ShaderGetStaticInputInfoPS(
    const HW::PixelShaderInfo& regs, const HW::ShaderRegisters& sh,
    std::span<const Prospero::ColorComponentMapping, 8> target_export_mapping,
	const ShaderMappedData& data, ShaderPixelInputInfo& ps_info) {
	KYTY_PROFILER_FUNCTION();

	ps_info = {};
	ps_info.float_mode          = regs.ps_regs.rsrc1.float_mode;
	ps_info.scratch_size_dwords = data.scratch_size_dwords;
	ps_info.lds_size_dwords     = static_cast<uint32_t>(regs.ps_regs.rsrc2.extra_lds_size) * 128u;

	ShaderSetPixelInputLayout(sh.ps_input_ena, sh.ps_input_addr, sh.ps_in_control, ps_info);
	EXIT_NOT_IMPLEMENTED(ps_info.input_num > std::size(ps_info.interpolator_settings));
	const uint32_t active_inputs = sh.ps_input_ena & sh.ps_input_addr;
	for (uint32_t i = 0; i < data.num_input_semantics && i < ps_info.input_num &&
	                     i < ShaderMappedData::MaxInputSemantics;
	     i++) {
		const auto& semantic = data.input_semantics_snapshot[i];
		if (semantic.is_custom != 0 && semantic.is_f16 == 0) {
			ps_info.custom_interpolation_mask |= 1u << i;
		}
	}
	// SPI_BARYC_CNTL.FRONT_FACE_ALL_BITS selects integer masks instead of float +/-1.
	ps_info.ps_front_face_all_bits       = (sh.baryc_cntl & 0x01000000u) != 0;
	ps_info.ps_sample_shading            = (active_inputs & 0x00000011u) != 0;
	ps_info.ps_no_perspective            = (sh.ps_input_ena & sh.ps_input_addr & 0x00000020u) != 0;
	const auto& db = sh.db_shader_control;
	ps_info.ps_pixel_kill_enable         = db.shader_kill_enable;
	ps_info.ps_depth_export_enable       = db.shader_z_export_enable;
	ps_info.ps_sample_mask_export_enable = db.shader_mask_export_enable;
	// DEPTH_BEFORE_SHADER forces the depth test before the shader even when it kills or exports.
	// Otherwise alpha-to-mask coverage must gate depth writes, so it rules out early fragment tests.
	ps_info.ps_early_z = db.depth_before_shader ||
	                     (db.shader_z_behavior == 1 && !db.shader_kill_enable &&
	                      !db.shader_z_export_enable && !db.shader_mask_export_enable &&
	                      !sh.AlphaToMask());
	// EARLY_Z_THEN_RE_Z tests before the shader and writes after it, so kill is allowed. Depth or
	// mask export and alpha-to-mask stay on the late-only path, as above.
	ps_info.ps_early_late_z = db.shader_z_behavior == 3 && !db.shader_z_export_enable &&
	                          !db.shader_mask_export_enable && !sh.AlphaToMask();

	for (uint32_t i = 0; i < ps_info.input_num; i++) {
		ps_info.interpolator_settings[i] = sh.ps_interpolator_settings[i];
	}

	ps_info.target_shader_mask = sh.m_cbShaderMask;
	for (int i = 0; i < 8; i++) {
		const auto slot = ShaderPixelExportTarget(ps_info.target_shader_mask, i);
		ps_info.target_output_mode[i]    = sh.target_output_mode[i];
		ps_info.target_export_mapping[i] = sh.target_output_mode[i] != 0 && slot < 8
		                                       ? target_export_mapping[slot]
		                                       : Prospero::ColorComponentMapping {};
	}
}

static void ShaderGetStaticInputInfoCS(const HW::ComputeShaderInfo& regs,
                                       const ShaderMappedData& data, ShaderComputeInputInfo& info) {
	info.threads_num[0]      = regs.cs_regs.num_thread_x;
	info.threads_num[1]      = regs.cs_regs.num_thread_y;
	info.threads_num[2]      = regs.cs_regs.num_thread_z;
	info.lds_size_dwords     = static_cast<uint32_t>(regs.cs_regs.lds_size) * 128u;
	info.scratch_size_dwords = data.scratch_size_dwords;
	info.float_mode          = regs.cs_regs.float_mode;
	info.group_id[0]         = regs.cs_regs.tgid_x_en != 0;
	info.group_id[1]         = regs.cs_regs.tgid_y_en != 0;
	info.group_id[2]         = regs.cs_regs.tgid_z_en != 0;
	info.wave_size           = regs.cs_regs.wave_size;
	info.thread_ids_num      = regs.cs_regs.tidig_comp_cnt + 1;
	info.tg_size_en          = regs.cs_regs.tg_size_en != 0;

	info.workgroup_register = regs.cs_regs.user_sgpr;
}

// Earlier guest mesh programs ignore the index passed by value.
static constexpr uint32_t GuestMeshPrologueKey = 0x3248534du;
// Only a merged LS+HS program carries VGPRs, so fused programs keep their keys.
static void AppendTessellationCarry(const ShaderTessellationInputInfo& tess,
                                    std::vector<uint32_t>&             key) {
	if (tess.carried_count == 0) return;
	key.push_back(tess.carried_count);
	for (const auto& carry: tess.Carried()) {
		key.insert(key.end(), {uint32_t {carry.vgpr}, uint32_t {carry.offset}});
	}
}

void BuildStageStaticKey(const ShaderVertexInputInfo& info, std::vector<uint32_t>& key) {
	EXIT_IF(info.resources_num < 0 || info.resources_num > ShaderVertexInputInfo::RES_MAX);
	key.clear();
	if (info.pixel_input != nullptr) {
		key.push_back(1u);
		key.push_back(info.pixel_input->input_num);
		key.push_back(static_cast<uint32_t>(info.pixel_input->parameter_mode));
		for (uint32_t i = 0; i < info.pixel_input->input_num && i < 32u; i++) {
			key.push_back(info.pixel_input->interpolator_settings[i]);
		}
		key.push_back(info.pixel_input->custom_interpolation_mask);
	} else {
		key.push_back(0u);
	}
	key.push_back(static_cast<uint32_t>(info.fetch_embedded));
	key.push_back(static_cast<uint32_t>(info.fetch_attrib_reg));
	key.push_back(static_cast<uint32_t>(info.fetch_buffer_reg));
	key.push_back(info.resources_num);
	key.push_back(info.wave_size | (uint32_t {ShaderFlushF16Inputs(info.float_mode)} << 8u));
	key.push_back(info.scratch_size_dwords);
	key.push_back(info.lds_size_dwords);
	key.push_back(info.pa_cl_vs_out_cntl);
	// UCP_ENA uses the low 6 bits; the indirect mesh variant goes above them, so other keys are
	// unchanged.
	key.push_back(info.user_clip_planes |
	              (info.indirect_draw ? 1u << 31u | uint32_t {info.indirect_offsets.vertex} << 8u |
	                                        uint32_t {info.indirect_offsets.instance} << 16u
	                                  : 0u));
	key.push_back(info.raw_parameter_mask);
	key.push_back(static_cast<uint32_t>(info.clip_space.enabled));
	if (info.clip_space.enabled) {
		for (const float value: info.clip_space.scale) {
			key.push_back(std::bit_cast<uint32_t>(value));
		}
		for (const float value: info.clip_space.offset) {
			key.push_back(std::bit_cast<uint32_t>(value));
		}
		for (const float value: info.clip_space.half_extent) {
			key.push_back(std::bit_cast<uint32_t>(value));
		}
	}

	key.push_back(info.mesh.threads_num[0]);
	if (info.mesh.threads_num[0] != 0) {
		const auto& mesh = info.mesh;
		key.insert(key.end(),
		           {mesh.wave_size, mesh.host_subgroup_size, mesh.lds_size_dwords,
		            mesh.scratch_size_dwords, mesh.input_primitive, mesh.output_primitive_size,
		            mesh.primitives_per_group, mesh.vertices_per_group, mesh.max_vertices,
		            mesh.max_primitives, mesh.provoking_vertex, mesh.layer_window,
		            static_cast<uint32_t>(mesh.fast_launch),
		            static_cast<uint32_t>(mesh.input_primitive_id),
		            static_cast<uint32_t>(mesh.output_primitive_id)});
		if (mesh.guest_auto) key.push_back(GuestMeshPrologueKey);
	}
	// Each tessellation stage keys only the layout fields its module depends on.
	const auto& tess = info.tess;
	switch (info.logical_stage) {
		case ShaderType::Local: key.push_back(tess.ls_stride); break;
		case ShaderType::TessellationControl:
			key.insert(key.end(), {tess.input_control_points, tess.output_control_points,
			                       tess.ls_stride, tess.hs_stride, tess.patch_base,
			                       tess.patch_size, tess.domain});
			AppendTessellationCarry(tess, key);
			break;
		case ShaderType::TessellationEvaluation:
			key.insert(key.end(), {tess.output_control_points, tess.hs_stride, tess.patch_base,
			                       tess.patch_size, tess.domain, tess.partitioning,
			                       tess.output_topology});
			break;
		default: break;
	}

	for (int i = 0; i < info.resources_num; i++) {
		const auto& resource    = info.resources[i];
		const auto& destination = info.resources_dst[i];
		key.push_back(destination.registers_num);
		key.push_back(static_cast<uint32_t>(destination.attr_id));
		key.push_back(resource.fields[3] & 0x7ffffu); // Channels and format used by embedded fetch.
	}
}

void BuildStageStaticKey(const ShaderPixelInputInfo& info, std::vector<uint32_t>& key) {
	EXIT_IF(info.input_num > std::size(info.interpolator_settings));
	key.clear();
	key.push_back(info.scratch_size_dwords);
	key.push_back(info.lds_size_dwords);
	key.push_back(info.input_num);
	key.push_back(info.wave_size | (uint32_t {ShaderFlushF16Inputs(info.float_mode)} << 8u));
	key.push_back(info.ps_system_input_base);
	key.push_back(info.custom_interpolation_mask);
	key.push_back(info.ps_perspective_center_vgpr);
	key.push_back(info.ps_perspective_sample_vgpr);
	key.push_back(info.ps_perspective_centroid_vgpr);
	key.push_back(static_cast<uint32_t>(info.ps_single_sample));
	key.push_back(static_cast<uint32_t>(info.ps_pos_x));
	key.push_back(static_cast<uint32_t>(info.ps_pos_y));
	key.push_back(static_cast<uint32_t>(info.ps_pos_z));
	key.push_back(static_cast<uint32_t>(info.ps_pos_w));
	key.push_back(static_cast<uint32_t>(info.ps_front_face));
	key.push_back(static_cast<uint32_t>(info.ps_front_face_all_bits));
	key.push_back(static_cast<uint32_t>(info.ps_ancillary) |
	              (static_cast<uint32_t>(info.ps_sample_coverage_input) << 1u) |
	              (static_cast<uint32_t>(info.ps_pos_fixed_pt) << 2u) |
	              (static_cast<uint32_t>(info.ps_pixel_sample_mask) << 3u));
	key.push_back(static_cast<uint32_t>(info.ps_no_perspective));
	key.push_back(static_cast<uint32_t>(info.parameter_mode));
	key.push_back(static_cast<uint32_t>(info.ps_depth_export_enable));
	key.push_back(static_cast<uint32_t>(info.ps_sample_mask_export_enable));
	key.push_back(static_cast<uint32_t>(info.ps_stencil_export));
	key.push_back(static_cast<uint32_t>(info.ps_early_z));
	key.push_back(static_cast<uint32_t>(info.ps_early_late_z));
	key.push_back(static_cast<uint32_t>(info.dual_source_blending));
	key.push_back(static_cast<uint32_t>(info.object_primitive_id));
	key.push_back(static_cast<uint32_t>(info.mesh_layer_window));
	key.push_back(static_cast<uint32_t>(info.alpha_blend_source));
	key.insert(key.end(), std::begin(info.target_merge_slot), std::end(info.target_merge_slot));
	key.insert(key.end(), std::begin(info.target_merge_mask), std::end(info.target_merge_mask));
	key.push_back(static_cast<uint32_t>(info.target_merge_alpha_source));
	key.insert(key.end(), std::begin(info.target_output_mode), std::end(info.target_output_mode));
	key.push_back(info.target_packed_unorm_mask | (uint32_t {info.target_round_mode} << 8u) |
	              (uint32_t {info.target_uint_mask} << 16u) |
	              (uint32_t {info.target_sint_mask} << 24u));
	const auto mask = info.target_shader_mask;
	key.push_back((mask | (mask >> 1u) | (mask >> 2u) | (mask >> 3u)) & 0x11111111u);
	for (uint32_t base = 0; base < info.target_export_mapping.size(); base += 4u) {
		uint32_t packed = 0;
		for (uint32_t i = 0; i < 4u; i++) {
			packed |= static_cast<uint32_t>(info.target_export_mapping[base + i].packed)
			          << (i * 8u);
		}
		key.push_back(packed);
	}
	key.insert(key.end(), std::begin(info.interpolator_settings),
	           std::begin(info.interpolator_settings) + info.input_num);
}

void BuildStageStaticKey(const ShaderComputeInputInfo& info, std::vector<uint32_t>& key) {
	key.clear();
	key.push_back(info.workgroup_register);
	key.push_back(info.wave_size | (static_cast<uint32_t>(info.float_mode) << 8u));
	key.push_back(info.host_subgroup_size);
	key.push_back(info.thread_ids_num);
	key.push_back(info.lds_size_dwords);
	key.push_back(info.scratch_size_dwords);
	key.push_back(static_cast<uint32_t>(info.dispatch_thread_dimensions));
	for (int i = 0; i < 3; i++) {
		key.push_back(info.threads_num[i]);
		key.push_back(static_cast<uint32_t>(info.group_id[i]));
	}
	key.push_back(static_cast<uint32_t>(info.tg_size_en));
}

void BuildStageTranslationKey(const ShaderVertexInputInfo& info, std::vector<uint32_t>& key) {
	// The static key without the fields only the SPIR-V emission reads: the pixel interpolation
	// (pixel_input), PA_CL_VS_OUT_CNTL, user clip planes and the clip-space transform.
	EXIT_IF(info.resources_num < 0 || info.resources_num > ShaderVertexInputInfo::RES_MAX);
	key.clear();
	key.push_back(static_cast<uint32_t>(info.logical_stage));
	key.push_back(static_cast<uint32_t>(info.fetch_embedded));
	key.push_back(static_cast<uint32_t>(info.fetch_attrib_reg));
	key.push_back(static_cast<uint32_t>(info.fetch_buffer_reg));
	key.push_back(info.resources_num);
	key.push_back(info.wave_size);
	key.push_back(info.scratch_size_dwords);
	key.push_back(info.lds_size_dwords);
	key.push_back(info.mesh.threads_num[0]);
	if (info.mesh.threads_num[0] != 0) {
		const auto& mesh = info.mesh;
		key.insert(key.end(), {mesh.threads_num[1], mesh.threads_num[2], mesh.wave_size,
		                       mesh.host_subgroup_size, mesh.lds_size_dwords,
		                       mesh.scratch_size_dwords, mesh.input_primitive,
		                       mesh.primitives_per_group, mesh.vertices_per_group,
		                       mesh.max_vertices, mesh.max_primitives, mesh.provoking_vertex,
		                       static_cast<uint32_t>(mesh.fast_launch),
		                       static_cast<uint32_t>(mesh.input_primitive_id)});
		if (mesh.guest_auto) key.push_back(GuestMeshPrologueKey);
	}
	key.push_back(info.tess.input_control_points);
	if (info.tess.input_control_points != 0) {
		const auto& tess = info.tess;
		key.insert(key.end(), {tess.output_control_points, tess.ls_stride, tess.hs_stride,
		                       tess.patch_base, tess.patch_size, tess.domain, tess.partitioning,
		                       tess.output_topology});
		AppendTessellationCarry(tess, key);
	}
	for (int i = 0; i < info.resources_num; i++) {
		const auto& resource    = info.resources[i];
		const auto& destination = info.resources_dst[i];
		key.push_back(destination.registers_num);
		key.push_back(static_cast<uint32_t>(destination.attr_id));
		key.push_back(resource.fields[3] & 0x7ffffu); // Channels and format used by embedded fetch.
	}
}

void BuildStageTranslationKey(const ShaderPixelInputInfo& info, std::vector<uint32_t>& key) {
	// Translation reads the pixel input VGPR layout; exports, interpolation and the render-target
	// state are read by the SPIR-V emission only.
	key.clear();
	key.push_back(info.scratch_size_dwords);
	key.push_back(info.lds_size_dwords);
	key.push_back(info.wave_size);
	key.push_back(info.ps_system_input_base);
	key.push_back(info.ps_perspective_center_vgpr);
	key.push_back(info.ps_perspective_sample_vgpr);
	key.push_back(info.ps_perspective_centroid_vgpr);
	key.push_back(static_cast<uint32_t>(info.ps_pos_x) | (static_cast<uint32_t>(info.ps_pos_y) << 1u) |
	              (static_cast<uint32_t>(info.ps_pos_z) << 2u) |
	              (static_cast<uint32_t>(info.ps_pos_w) << 3u) |
	              (static_cast<uint32_t>(info.ps_front_face) << 4u) |
	              (static_cast<uint32_t>(info.ps_ancillary) << 5u) |
	              (static_cast<uint32_t>(info.ps_sample_coverage_input) << 6u) |
	              (static_cast<uint32_t>(info.ps_pos_fixed_pt) << 7u));
}

void BuildStageTranslationKey(const ShaderComputeInputInfo& info, std::vector<uint32_t>& key) {
	BuildStageStaticKey(info, key);
}

void AppendProgramTranslationKey(std::vector<uint32_t>& key, ShaderType stage,
                                 uint32_t user_data_count, size_t code_words, size_t back_code_words,
                                 uint32_t wave_size, uint32_t user_data_base) {
	key.insert(key.end(), {static_cast<uint32_t>(stage), user_data_count,
	                       static_cast<uint32_t>(code_words), static_cast<uint32_t>(back_code_words),
	                       wave_size, user_data_base});
}

static const ShaderRegister* FindMappedRegister(const ShaderRegister* regs, uint32_t count,
                                                uint32_t offset) {
	for (uint32_t i = 0; regs != nullptr && i < count; i++) {
		if (regs[i].offset == offset) {
			return regs + i;
		}
	}
	return nullptr;
}

bool ShaderPredictPixelProgram(const ShaderMappedData& data, ShaderPixelInputInfo& info,
                               uint32_t& user_data_count) {
	const auto* ena     = FindMappedRegister(data.cx_registers, data.num_cx_registers, Pm4::SPI_PS_INPUT_ENA);
	const auto* addr    = FindMappedRegister(data.cx_registers, data.num_cx_registers, Pm4::SPI_PS_INPUT_ADDR);
	const auto* control = FindMappedRegister(data.cx_registers, data.num_cx_registers, Pm4::SPI_PS_IN_CONTROL);
	const auto* rsrc2   = FindMappedRegister(data.sh_registers, data.num_sh_registers,
	                                         Pm4::SPI_SHADER_PGM_RSRC2_PS);
	if (data.type != Prospero::ShaderBinaryType::kPs || ena == nullptr || addr == nullptr ||
	    control == nullptr || rsrc2 == nullptr ||
	    !ShaderPsInputsSupported(ena->value, addr->value)) {
		return false;
	}
	info                     = {};
	info.scratch_size_dwords = data.scratch_size_dwords;
	info.lds_size_dwords =
	    static_cast<uint32_t>(KYTY_PM4_GET(rsrc2->value, SPI_SHADER_PGM_RSRC2_PS, EXTRA_LDS_SIZE)) * 128u;
	ShaderSetPixelInputLayout(ena->value, addr->value, control->value, info);
	user_data_count = KYTY_PM4_GET(rsrc2->value, SPI_SHADER_PGM_RSRC2_PS, USER_SGPR) +
	                  (KYTY_PM4_GET(rsrc2->value, SPI_SHADER_PGM_RSRC2_PS, USER_SGPR_MSB) << 5u);
	return user_data_count <= HW::UserSgprInfo::SGPRS_MAX;
}

bool ShaderVertexStageIsMesh(const HW::VertexShaderInfo& regs, const HW::Context& context) {
	if ((context.GetShaderStages() & 0x20u) != 0) {
		return true;
	}
	if (regs.gs_regs.rsrc2.lds_size == 0 || g_shader_map == nullptr) {
		return false;
	}
	std::scoped_lock lock(g_shader_map_mutex);
	const auto       iter = g_shader_map->find(regs.es_regs.data_addr);
	return iter != g_shader_map->end() &&
	       iter->second.data.type == Prospero::ShaderBinaryType::kGs;
}

Libs::LibKernel::Memory::DirectCpuStatus ShaderPrefetchGuestVertexTablesGuest(const HW::VertexShaderInfo& regs, const HW::Context& context, const std::shared_ptr<const ComputeCodeSnapshot>& snapshot, const GpuCodeRequest& request) {
	using Libs::LibKernel::Memory::DirectCpuStatus;
	g_guest_vertex_tables.reset();
	const auto [data, hash] = ShaderGetProgramData(regs.es_regs.data_addr, "ShaderPrefetchGuestVertexTables():", snapshot);
	// Same route choice as PrepareProgram: only its static vertex input path reads these tables.
	const bool merged     = (context.GetShaderStages() & 0x20u) != 0;
	const bool native_ngg = !merged && data.type == Prospero::ShaderBinaryType::kGs && regs.gs_regs.rsrc2.lds_size != 0;
	if (merged || native_ngg || data.vertex_error != nullptr || data.vertex.vertex_attrib_reg < 0) return DirectCpuStatus::Ready;
	GuestVertexTables tables;
	ShaderGuestVertexTableAddresses(data.vertex, regs.gs_user_sgpr, tables);
	// The static path logs a null table and refuses an oversized one itself.
	if (tables.attrib == 0 || tables.buffer == 0 || tables.attrib_count > tables.attrib_words.size()) return DirectCpuStatus::Ready;
	uint64_t failed_address = 0;
	uint32_t failed_dwords  = 0;
	LibKernel::Memory::GpuCodeRefusal refusal{};
	const LibKernel::Memory::GpuCodeRefusalScope scope(refusal);
	auto status = ShaderReadGuestVertexTables(data.vertex, tables, failed_address, failed_dwords);
	const char* route = "cpu";
	if (status == DirectCpuStatus::AccessDenied || status == DirectCpuStatus::UnsupportedDomain) {
		route = "gpu";
		refusal = {};
		failed_address = 0;
		failed_dwords = 0;
		const bool pm4 = request.IsDraw();
		const auto deadline = pm4 ? BeginGuestDrawPreparation(request.submit) : std::chrono::steady_clock::now() + Libs::LibKernel::Memory::GuestStallLimit;
		status = ShaderReadGuestVertexTables(data.vertex, tables, failed_address, failed_dwords, deadline, pm4);
	}
	if (status == DirectCpuStatus::RetryMutation || status == DirectCpuStatus::RetryAuthority) {
		RecordGuestDrawSuspension("vertex_tables",status,refusal.site);
		return status;
	}
	if (status != DirectCpuStatus::Ready) EXIT("GUEST_DRAW_REFUSED phase=vertex_table address=%llx dwords=%u status=%u route=%s site=%s detail=%s\n", static_cast<unsigned long long>(failed_address), failed_dwords, unsigned(status), route, refusal.site ? refusal.site : "absent", refusal.literal ? refusal.literal : "absent");
	g_guest_vertex_tables = tables;
	return DirectCpuStatus::Ready;
}

void ShaderClearGuestVertexTables() noexcept { g_guest_vertex_tables.reset(); }

static void SetGuestGraphicsEud(ShaderParams& params,const ShaderMappedData& data,Prospero::ShaderBinaryType stage,bool scratch_enabled,uint32_t user_data_base=0) {
	if (!Common::GuestMemory::base || !data.user_data || !data.user_data->eud_size_dw) return;
	if (const char* reason=GraphicsCodeMetadataReason(data,stage)) EXIT("GUEST_DRAW_REFUSED phase=eud_metadata reason=%s\n",reason);
	const auto reg=user_data_base+data.user_data->direct_resource_offset[uint32_t(DirectResourceType::PtrExtendedUserData)];
	if (reg+1u>=params.user_data_count || scratch_enabled) EXIT("GUEST_DRAW_REFUSED phase=eud_sgprs pair=%u count=%u scratch=%u\n",unsigned(reg),params.user_data_count,unsigned(scratch_enabled));
	const auto address=uint64_t(params.user_data[reg])|(uint64_t(params.user_data[reg+1u])<<32u);
	const uint32_t bytes=data.user_data->eud_size_dw*sizeof(uint32_t);
	if (!address || (address&3u) || !Common::GuestMemory::Valid(address,bytes)) EXIT("GUEST_DRAW_REFUSED phase=eud_address address=%llx bytes=%u\n",static_cast<unsigned long long>(address),bytes);
	params.guest_eud_address=address;
	params.guest_eud_bytes=bytes;
	params.guest_eud_sgpr=reg;
}

ShaderParams PrepareProgram(const HW::VertexShaderInfo& regs, const HW::Context& context,
                            const HW::UserConfig& user_config, ShaderVertexInputInfo& info,const std::shared_ptr<const ComputeCodeSnapshot>& snapshot,const std::shared_ptr<const ComputeCodeSnapshot>& back_snapshot) {
	const auto& sh     = context.GetShaderRegisters();
	const auto [data, hash] = ShaderGetProgramData(regs.es_regs.data_addr, "ShaderGetInputInfoVS():",snapshot);
	const bool merged = (context.GetShaderStages() & 0x20u) != 0;
	// GS_EN controls amplification, not whether an NGG shader uses a workgroup.
	const bool native_ngg = !merged && data.type == Prospero::ShaderBinaryType::kGs &&
	                        regs.gs_regs.rsrc2.lds_size != 0;
	const uint32_t user_data_base = merged || native_ngg ? 8u : 0u;
	auto        params = GetShaderParams(
	    regs.es_regs.data_addr, hash,
	    std::span<const uint32_t>(regs.gs_user_sgpr.value, regs.gs_regs.rsrc2.user_sgpr), data,
	    user_data_base,snapshot);
	if (!merged || data.type==Prospero::ShaderBinaryType::kGs) SetGuestGraphicsEud(params,data,Prospero::ShaderBinaryType::kGs,regs.gs_regs.rsrc2.scratch_en,user_data_base);
	info.float_mode = regs.gs_regs.rsrc1.float_mode;
	if (!merged && !native_ngg) {
		if (!ShaderGetStaticVertexInputInfo(regs.es_regs.data_addr, regs.gs_user_sgpr,
		                                    regs.gs_regs.rsrc2.user_sgpr, sh, data, info)) {
			EXIT("failed to prepare vertex shader program\n");
		}
		info.wave_size = (context.GetShaderStages() & 0x00400000u) != 0 ? 32u : 64u;
		info.lds_size_dwords = static_cast<uint32_t>(regs.gs_regs.rsrc2.lds_size) * 128u;
		return params;
	}
	// NGG user SGPRs start at s8; a separately compiled GS back half also receives
	// its user-data pointer in s0:s1.
	info                     = {};
	info.logical_stage       = ShaderType::Mesh;
	info.pa_cl_vs_out_cntl   = sh.m_paClVsOutCntl;
	auto& mesh               = info.mesh;
	mesh.input_primitive     = static_cast<uint32_t>(user_config.GetPrimType());
	mesh.input_primitive_id  = sh.primitive_id_enable && regs.gs_regs.rsrc1.gs_vgpr_component_count >= 2;
	mesh.wave_size           = (context.GetShaderStages() & 0x00400000u) != 0 ? 32u : 64u;
	mesh.max_vertices        = sh.m_geMaxOutputPerSubgroup;
	mesh.lds_size_dwords     = static_cast<uint32_t>(regs.gs_regs.rsrc2.lds_size) * 128u;
	mesh.scratch_size_dwords = data.scratch_size_dwords;
	// VGT_GS_OUT_PRIM_TYPE 0, 1 and 2 output points, lines and triangles.
	mesh.output_primitive_size = sh.m_vgtGsOutPrimType + 1u;
	mesh.provoking_vertex =
	    context.GetModeControl().provoking_vtx_last ? mesh.output_primitive_size - 1u : 0u;
	const auto fast_launch = (context.GetShaderStages() >> 19u) & 3u;
	EXIT_NOT_IMPLEMENTED(fast_launch > 1u);
	mesh.fast_launch = fast_launch != 0;
	mesh.guest_auto = merged && bool(snapshot);
	if (data.type == Prospero::ShaderBinaryType::kGsFront) {
		EXIT_IF(regs.gs_regs.data_addr == 0);
		const auto [back, back_hash] = ShaderGetProgramData(regs.gs_regs.data_addr, "ShaderGetInputInfoGS():",back_snapshot);
		const auto back_params =
		    GetShaderParams(regs.gs_regs.data_addr, back_hash, {}, back,0,back_snapshot);
		params.back_code = back_params.code;
		params.guest_back_snapshot = back_snapshot;
		params.user_data[0] = static_cast<uint32_t>(regs.gs_regs.user_data_addr);
		params.user_data[1] = static_cast<uint32_t>(regs.gs_regs.user_data_addr >> 32u);
		if (Common::GuestMemory::base && back.user_data && back.user_data->eud_size_dw) {
			if (const auto* reason=GraphicsCodeMetadataReason(back,Prospero::ShaderBinaryType::kGsBack))
				EXIT("GUEST_DRAW_REFUSED phase=gs_eud_metadata reason=%s\n",reason);
			// This back shader loads s[28:29] from s[0:1]+0x50 in its scalar prologue.
			constexpr uint64_t pointer_offset=0x50;
			const auto user_table=regs.gs_regs.user_data_addr;
			if (back_hash!=0xc2799e2240ead27full || regs.gs_regs.rsrc2.scratch_en || !user_table ||
			    (user_table&3u) || !Common::GuestMemory::Valid(user_table,pointer_offset+8))
				EXIT("GUEST_DRAW_REFUSED phase=gs_eud_prologue hash=%llx\n",static_cast<unsigned long long>(back_hash));
			params.guest_eud_pointer_address=user_table+pointer_offset;
			params.guest_eud_bytes=back.user_data->eud_size_dw*sizeof(uint32_t);
		}
		const uint64_t hashes[] = {params.hash, back_params.hash};
		params.hash = XXH3_64bits(hashes, sizeof(hashes));
		mesh.scratch_size_dwords = std::max(mesh.scratch_size_dwords, back.scratch_size_dwords);
	}
	const auto& group = user_config.GetGeControl();
	// A geometry shader allowed no output vertex draws nothing: primitives_per_group stays 0 and the
	// caller drops the draw. A native NGG shader leaves the register at 0 and still draws.
	if (!native_ngg && sh.m_vgtGsMaxVertOut == 0u) {
		return params;
	}
	if (mesh.fast_launch) {
		const auto& user_vgpr = user_config.GetGeUserVgprEn();
		EXIT_NOT_IMPLEMENTED(data.type != Prospero::ShaderBinaryType::kGs ||
		                     regs.gs_regs.rsrc1.gs_vgpr_component_count != 0u ||
		                     regs.gs_regs.rsrc2.es_vgpr_component_count != 1u ||
		                     user_config.GetPrimType() != Prospero::PrimitiveType::kPointList ||
		                     group.primitive_group_size != 1u || group.vertex_group_size != 1u ||
		                     user_vgpr.vgpr1 || user_vgpr.vgpr2 || user_vgpr.vgpr3 ||
		                     mesh.max_vertices != sh.m_vgtGsMaxVertOut);
	}
	if ((user_config.GetPrimType() != Prospero::PrimitiveType::kPointList &&
	     user_config.GetPrimType() != Prospero::PrimitiveType::kLineList &&
	     user_config.GetPrimType() != Prospero::PrimitiveType::kTriFan &&
	     user_config.GetPrimType() != Prospero::PrimitiveType::kTriStrip &&
	     user_config.GetPrimType() != Prospero::PrimitiveType::kTriList) ||
	    sh.m_vgtGsOutPrimType > 2u ||
	    (!native_ngg && sh.m_vgtGsMaxVertOut < mesh.output_primitive_size) ||
	    group.vertex_group_size < mesh.InputPrimitiveSize() ||
	    mesh.max_vertices == 0u) {
		EXIT("unsupported GS assembly: input=%u output=%u vertices=%u GE=%u/%u max_output=%u\n",
		     mesh.input_primitive, sh.m_vgtGsOutPrimType, sh.m_vgtGsMaxVertOut,
		     group.primitive_group_size, group.vertex_group_size, mesh.max_vertices);
	}
	mesh.primitives_per_group = std::min({static_cast<uint32_t>(group.primitive_group_size),
	                                      mesh.InputPrimitiveCount(group.vertex_group_size),
	                                      native_ngg ? mesh.InputPrimitiveCount(mesh.max_vertices) :
	                                          mesh.max_vertices / sh.m_vgtGsMaxVertOut});
	EXIT_IF(mesh.primitives_per_group == 0u);
	mesh.vertices_per_group = mesh.InputVertexCount(mesh.primitives_per_group);
	mesh.max_primitives = mesh.primitives_per_group * (sh.m_geNggSubgrpCntl & 0x1ffu);
	const auto threads = std::max(native_ngg && !mesh.fast_launch ? mesh.vertices_per_group
	                                                            : mesh.max_vertices,
	                              mesh.max_primitives);
	mesh.threads_num[0] = ((threads + mesh.wave_size - 1u) / mesh.wave_size) * mesh.wave_size;
	mesh.threads_num[1] = mesh.threads_num[2] = 1u;
	return params;
}

struct MergedHullSplit {
	ShaderRecompiler::MergedHullHalves halves;
	uint64_t                           local_hash   = 0;
	uint64_t                           control_hash = 0;
};

// The halves outlive the draw: ShaderParams::code points into them.
static const MergedHullSplit& ShaderSplitMergedHull(std::span<const uint32_t> code, uint64_t hash) {
	static std::mutex                                    mutex;
	static std::unordered_map<uint64_t, MergedHullSplit> splits;
	std::scoped_lock                                     lock(mutex);
	const auto [entry, inserted] = splits.try_emplace(hash);
	auto& split                  = entry->second;
	if (inserted) {
		split.halves = ShaderRecompiler::SplitMergedHullProgram(code);
		split.local_hash =
		    XXH3_64bits(split.halves.local.data(), split.halves.local.size() * sizeof(uint32_t));
		split.control_hash = XXH3_64bits(split.halves.control.data(),
		                                 split.halves.control.size() * sizeof(uint32_t));
	}
	return split;
}

std::array<ShaderParams, 3>
PrepareTessellationPrograms(const HW::VertexShaderInfo& regs, const HW::Context& context,
                            std::array<ShaderVertexInputInfo, 3>& input_info) {
	const auto& sh        = context.GetShaderRegisters();
	const auto [local, local_hash] = ShaderGetMappedData(regs.ls_regs.data_addr, "ShaderGetInputInfoLS():");
	// A merged LS+HS program (one kHs binary) is split here into the two fused halves.
	const bool merged          = local.type == Prospero::ShaderBinaryType::kHs;
	const auto control_address = merged ? regs.ls_regs.data_addr : regs.hs_regs.data_addr;
	const auto [control, control_hash] =
	    merged ? ShaderMapEntry {local, local_hash}
	           : ShaderGetMappedData(control_address, "ShaderGetInputInfoHS():");
	const auto [evaluation, evaluation_hash] = ShaderGetMappedData(regs.es_regs.data_addr, "ShaderGetInputInfoTES():");
	EXIT_NOT_IMPLEMENTED((!merged && (local.type != Prospero::ShaderBinaryType::kHsFront ||
	                                  control.type != Prospero::ShaderBinaryType::kHsBack)) ||
	                     evaluation.type != Prospero::ShaderBinaryType::kGs);
	const auto stages = context.GetShaderStages();
	EXIT_NOT_IMPLEMENTED((stages & 0x4u) == 0);
	EXIT_IF(!merged && regs.hs_regs.user_data_addr == 0);

	const auto local_users      = std::span(regs.hs_user_sgpr.value, regs.hs_regs.rsrc2.user_sgpr);
	const auto evaluation_users = std::span(regs.gs_user_sgpr.value, regs.gs_regs.rsrc2.user_sgpr);
	std::array<ShaderParams, 3> params {
	    GetShaderParams(regs.ls_regs.data_addr, local_hash, local_users, local),
	    GetShaderParams(control_address, control_hash, local_users, control, 8u),
	    GetShaderParams(regs.es_regs.data_addr, evaluation_hash, evaluation_users,
	                    evaluation),
	};
	if (merged) {
		const auto& split = ShaderSplitMergedHull(params[0].code, local_hash);
		params[0].code    = split.halves.local;
		params[0].hash    = split.local_hash;
		params[1].code    = split.halves.control;
		params[1].hash    = split.control_hash;
	}
	// The fused HS back half receives its separate user-data address in s0:s1.
	// RDNA2 reserves s0:s7 before the native HS user SGPRs.
	params[1].user_data[0] = static_cast<uint32_t>(regs.hs_regs.user_data_addr);
	params[1].user_data[1] = static_cast<uint32_t>(regs.hs_regs.user_data_addr >> 32u);

	input_info = {};
	if (!ShaderGetStaticVertexInputInfo(regs.ls_regs.data_addr, regs.hs_user_sgpr,
	                                    regs.hs_regs.rsrc2.user_sgpr, sh, local, input_info[0])) {
		EXIT("failed to prepare local shader program\n");
	}
	// LS and HS share the HS wave; the TES runs in the GS wave.
	input_info[0].float_mode          = regs.hs_regs.rsrc1.float_mode;
	input_info[0].logical_stage       = ShaderType::Local;
	input_info[0].wave_size           = (stages & 0x00200000u) != 0 ? 32u : 64u;
	input_info[1].logical_stage       = ShaderType::TessellationControl;
	input_info[1].wave_size           = input_info[0].wave_size;
	input_info[1].float_mode          = input_info[0].float_mode;
	input_info[1].scratch_size_dwords = control.scratch_size_dwords;
	input_info[2].logical_stage       = ShaderType::TessellationEvaluation;
	input_info[2].wave_size           = (stages & 0x00400000u) != 0 ? 32u : 64u;
	input_info[2].float_mode          = regs.gs_regs.rsrc1.float_mode;
	input_info[2].scratch_size_dwords = evaluation.scratch_size_dwords;
	input_info[2].pa_cl_vs_out_cntl   = sh.m_paClVsOutCntl;

	ShaderTessellationInputInfo tess {
	    .input_control_points  = (sh.m_vgtLsHsConfig >> 8u) & 0x3fu,
	    .output_control_points = (sh.m_vgtLsHsConfig >> 14u) & 0x3fu,
	    .domain                = sh.m_vgtTfParam & 0x3u,
	    .partitioning          = (sh.m_vgtTfParam >> 2u) & 0x3u,
	    .output_topology       = (sh.m_vgtTfParam >> 5u) & 0x3u,
	};
	EXIT_IF(tess.input_control_points == 0 || tess.input_control_points > 32 ||
	        tess.output_control_points == 0 || tess.output_control_points > 32);
	// Reflection decodes both programs; the key also covers the VGT fields cached in tess.
	const uint64_t key[] = {local_hash, control_hash,
	                        uint64_t {sh.m_vgtLsHsConfig & 0xfff00u} << 32u | sh.m_vgtTfParam};
	{
		std::scoped_lock lock(g_tess_layouts_mutex);
		auto [entry, inserted] = g_tess_layouts.try_emplace(XXH3_64bits(key, sizeof(key)), tess);
		if (inserted) {
			ShaderRecompiler::AnalyzeTessellationPrograms(params[0].code, params[1].code,
			                                              entry->second, merged);
		}
		tess = entry->second;
	}
	for (auto& stage: input_info) {
		stage.tess = tess;
	}
	return params;
}

ShaderParams PrepareProgram(
    const HW::PixelShaderInfo& regs, const HW::ShaderRegisters& sh,
    std::span<const Prospero::ColorComponentMapping, 8> target_export_mapping,
    ShaderPixelInputInfo&                               ps_info,const std::shared_ptr<const ComputeCodeSnapshot>& snapshot) {
	const auto [data, hash] = ShaderGetProgramData(regs.ps_regs.data_addr, "ShaderGetInputInfoPS():",snapshot);
	ShaderGetStaticInputInfoPS(regs, sh, target_export_mapping, data, ps_info);
	const auto count=regs.ps_regs.rsrc2.user_sgpr;
	EXIT_IF(count>HW::UserSgprInfo::SGPRS_MAX);
	auto params=GetShaderParams(regs.ps_regs.data_addr,hash,std::span(regs.ps_user_sgpr.value).first(count),data,0,snapshot);
	SetGuestGraphicsEud(params,data,Prospero::ShaderBinaryType::kPs,regs.ps_regs.rsrc2.scratch_en);
	return params;
}

ShaderParams PrepareProgram(const HW::ComputeShaderInfo& regs, ShaderComputeInputInfo& info,const std::shared_ptr<const ComputeCodeSnapshot>& snapshot) {
	const auto [data, hash] = ShaderGetProgramData(regs.cs_regs.data_addr, "ShaderGetInputInfoCS():",snapshot);
	ShaderGetStaticInputInfoCS(regs, data, info);
	return GetShaderParams(
	    regs.cs_regs.data_addr, hash,
	    std::span<const uint32_t>(regs.cs_user_sgpr.value, regs.cs_regs.user_sgpr), data,0,snapshot);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void ShaderDbgDumpInputInfo(const ShaderVertexInputInfo& info) {
	KYTY_PROFILER_BLOCK("ShaderDbgDumpInputInfo(Vs)");

	LOGF("ShaderDbgDumpInputInfo()\n");

	LOGF("\t fetch_external = %s\n"
	     "\t fetch_embedded = %s\n",
	     info.fetch_external ? "true" : "false", info.fetch_embedded ? "true" : "false");

	for (int i = 0; i < info.resources_num; i++) {
		LOGF("\t input %d\n", i);

		const auto& r  = info.resources[i];
		const auto& rd = info.resources_dst[i];

		LOGF("\t\t register_start   = %d\n"
		     "\t\t registers_num    = %d\n"
		     "\t\t fetch_index      = %" PRIu32 "\n"
		     "\t\t buffer_index     = %d\n",
		     rd.register_start, rd.registers_num, rd.fetch_index, rd.buffer_index);
		LOGF("\t\t fields           = %08" PRIx32 "%08" PRIx32 "%08" PRIx32 "%08" PRIx32 "\n",
		     r.fields[3], r.fields[2], r.fields[1], r.fields[0]);
		LOGF("\t\t Base()           = %" PRIx64 "\n"
		     "\t\t Stride()         = %" PRIu16 "\n"
		     "\t\t SwizzleEnabled() = %s\n"
		     "\t\t NumRecords()     = %" PRIu32 "\n"
		     "\t\t DstSelX()        = %" PRIu8 "\n"
		     "\t\t DstSelY()        = %" PRIu8 "\n"
		     "\t\t DstSelZ()        = %" PRIu8 "\n"
		     "\t\t DstSelW()        = %" PRIu8 "\n",
		     r.Base48(), r.Stride(), r.SwizzleEnabled() ? "true" : "false", r.NumRecords(),
		     r.DstSelX(), r.DstSelY(), r.DstSelZ(), r.DstSelW());
		LOGF("\t\t Format()         = %" PRIu8 "\n"
		     "\t\t OutOfBounds()    = %" PRIu8 "\n",
		     r.RawFormat(), r.OutOfBounds());
		LOGF("\t\t AddTid()         = %s\n", r.AddTid() ? "true" : "false");
	}

	for (int i = 0; i < info.buffers_num; i++) {
		LOGF("\t buffer %d\n", i);

		const auto& r = info.buffers[i];
		LOGF("\t\t addr        = %" PRIx64 "\n"
		     "\t\t stride      = %" PRIu32 "\n"
		     "\t\t num_records = %" PRIu32 "\n"
		     "\t\t fetch_index = %" PRIu32 "\n",
		     r.addr, r.stride, r.num_records, r.fetch_index);
	}
}

void ShaderDbgDumpInputInfo(const ShaderPixelInputInfo& info) {
	KYTY_PROFILER_BLOCK("ShaderDbgDumpInputInfo(Ps)");

	LOGF("ShaderDbgDumpInputInfo()\n");

	LOGF("\t input_num            = %u\n"
	     "\t ps_system_input_base = %u\n"
	     "\t custom_interpolation_mask = 0x%08" PRIx32 "\n"
	     "\t ps_perspective_center_vgpr = %" PRIu32 "\n"
	     "\t ps_perspective_sample_vgpr = %" PRIu32 "\n"
	     "\t ps_perspective_centroid_vgpr = %" PRIu32 "\n"
	     "\t ps_pos_x             = %s\n"
	     "\t ps_pos_y             = %s\n"
	     "\t ps_pos_z             = %s\n"
	     "\t ps_pos_w             = %s\n"
	     "\t ps_front_face        = %s\n"
	     "\t ps_front_face_all_bits = %s\n"
	     "\t ps_ancillary         = %s\n"
	     "\t ps_sample_coverage_input = %s\n"
	     "\t ps_pos_fixed_pt      = %s\n"
	     "\t ps_sample_shading    = %s\n"
	     "\t ps_no_perspective    = %s\n"
	     "\t ps_pixel_kill_enable = %s\n"
	     "\t ps_early_z           = %s\n"
	     "\t ps_early_late_z      = %s\n"
	     "\t lds_size_dwords      = %u\n",
	     info.input_num, info.ps_system_input_base, info.custom_interpolation_mask,
	     info.ps_perspective_center_vgpr, info.ps_perspective_sample_vgpr,
	     info.ps_perspective_centroid_vgpr, info.ps_pos_x ? "true" : "false",
	     info.ps_pos_y ? "true" : "false", info.ps_pos_z ? "true" : "false",
	     info.ps_pos_w ? "true" : "false", info.ps_front_face ? "true" : "false",
	     info.ps_front_face_all_bits ? "true" : "false", info.ps_ancillary ? "true" : "false",
	     info.ps_sample_coverage_input ? "true" : "false", info.ps_pos_fixed_pt ? "true" : "false",
	     info.ps_sample_shading ? "true" : "false", info.ps_no_perspective ? "true" : "false",
	     info.ps_pixel_kill_enable ? "true" : "false", info.ps_early_z ? "true" : "false",
	     info.ps_early_late_z ? "true" : "false", info.lds_size_dwords);

	for (uint32_t i = 0; i < info.input_num; i++) {
		LOGF("\t interpolator_settings[%u] = %u\n", i, info.interpolator_settings[i]);
	}
}

void ShaderDbgDumpInputInfo(const ShaderComputeInputInfo& info) {
	LOGF("ShaderDbgDumpInputInfo()\n");

	LOGF("\t workgroup_register = %d\n"
	     "\t thread_ids_num     = %d\n"
	     "\t wave_size          = %u\n"
	     "\t lds_size_dwords    = %u\n"
	     "\t threads_num        = {%u, %u, %u}\n"
	     "\t tg_size_en         = %s\n",
	     info.workgroup_register, info.thread_ids_num, info.wave_size, info.lds_size_dwords,
	     info.threads_num[0], info.threads_num[1], info.threads_num[2],
	     info.tg_size_en ? "true" : "false");
	LOGF("\t threadgroup_id     = {%s, %s, %s}\n", info.group_id[0] ? "true" : "false",
	     info.group_id[1] ? "true" : "false", info.group_id[2] ? "true" : "false");
}

} // namespace Libs::Graphics
