#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"

#include "common/assert.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/shader/recompiler/BufferFormat.h"
#include "graphics/shader/recompiler/ir/Serialize.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/shaderBindings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <forward_list>
#include <fmt/format.h>
#include <functional>
#include <numeric>
#include <optional>
#include <unordered_set>
#define XXH_INLINE_ALL
#include <xxhash.h>

namespace Libs::Graphics::ShaderRecompiler::IR {

uint64_t BufferBindingSize(const BufferResource& resource, const ShaderBufferResource& descriptor) {
	const auto size = descriptor.GetSize();
	// OOB_SELECT=2 tests only NumRecords != 0. A zero-stride vector access still spans its payload.
	if (!resource.scalar && size != 0u && descriptor.Stride() == 0u && descriptor.OutOfBounds() == 2u)
		return std::max(size, uint64_t {resource.max_byte_extent});
	return size;
}

namespace {

constexpr uint64_t AddressMask            = 0x0000ffffffffffffull;

bool SpecializationFail(std::string_view message) {
	std::fprintf(stderr, "shader resource specialization failed: %.*s\n",
	             static_cast<int>(message.size()), message.data());
	return false;
}

Decoder::ImageDimension DescriptorDimension(const DescriptorValue&  descriptor,
                                            Decoder::ImageDimension requested) {
	const bool is_array = requested == Decoder::ImageDimension::Dim1DArray ||
	                      requested == Decoder::ImageDimension::Dim2DArray ||
	                      requested == Decoder::ImageDimension::Dim2DMsaaArray;
	switch (static_cast<Prospero::ImageType>((descriptor.dwords[3] >> 28u) & 0xfu)) {
		case Prospero::ImageType::kColor1D: return Decoder::ImageDimension::Dim1D;
		case Prospero::ImageType::kColor1DArray:
			if (is_array) {
				return Decoder::ImageDimension::Dim1DArray;
			}
			return Decoder::ImageDimension::Dim1D;
		case Prospero::ImageType::kColor3D: return Decoder::ImageDimension::Dim3D;
		case Prospero::ImageType::kCube: return Decoder::ImageDimension::Dim2DArray;
		case Prospero::ImageType::kColor2DArray:
			if (is_array) {
				return Decoder::ImageDimension::Dim2DArray;
			}
			return Decoder::ImageDimension::Dim2D;
		case Prospero::ImageType::kColor2DMsaaArray:
			if (is_array) {
				return Decoder::ImageDimension::Dim2DMsaaArray;
			}
			return Decoder::ImageDimension::Dim2DMsaa;
		case Prospero::ImageType::kColor2D: return Decoder::ImageDimension::Dim2D;
		case Prospero::ImageType::kColor2DMsaa: return Decoder::ImageDimension::Dim2DMsaa;
		default: return Decoder::ImageDimension::Unknown;
	}
}

bool ReadsFirstSample(const ImageResource& image, const DescriptorValue& descriptor) {
	const auto tile = static_cast<Prospero::TileMode>((descriptor.dwords[3] >> 20u) & 0x1fu);
	return image.resource_class == ImageResourceClass::Sampled &&
	       image.dimension == Decoder::ImageDimension::Dim2D && image.sample_access_only &&
	       (!image.depth_compare || tile == Prospero::TileMode::kDepth) && !image.r128;
}

bool NullImageDescriptor(const DescriptorValue& descriptor) {
	return descriptor.dwords[0] == 0 && (descriptor.dwords[1] & 0xffu) == 0;
}

bool NullBufferDescriptor(Value value) {
	const auto* handle = value.Resolve().TryInstruction();
	if (handle == nullptr || handle->GetOpcode() != ValueOpcode::GetBufferResource ||
	    handle->NumArgs() != 4u) return false;
	for (size_t index = 0; index < 4u; ++index)
		if (handle->Arg(index).Resolve() != Value(0u)) return false;
	return true;
}

bool ValidImageDescriptor(const DescriptorValue& descriptor, bool r128 = false) {
	const auto& words = descriptor.dwords;
	// Reject texture descriptors with nonzero reserved bits.
	if ((words[1] & 0x20000000u) != 0u || (words[2] & 0x70003000u) != 0u ||
	    (!r128 && ((words[4] & 0xe000e000u) != 0u || (words[5] & 0xf9000000u) != 0u ||
	               (words[6] & 0x00007b00u) != 0u))) {
		return false;
	}
	const auto type   = static_cast<Prospero::ImageType>((descriptor.dwords[3] >> 28u) & 0xfu);
	const auto format = static_cast<Prospero::BufferFormat>((descriptor.dwords[1] >> 20u) & 0x1ffu);
	if (type < Prospero::ImageType::kColor1D || format == Prospero::BufferFormat::kInvalid ||
	    format > Prospero::BufferFormat::kBc7Srgb) {
		return false;
	}
	// A format in a gap of the encoding names nothing: bind a null image instead of failing
	// specialization (upstream #1019). Logged once per format value, not per draw.
	if (!Prospero::IsDefinedBufferFormat(format)) {
		static std::array<std::atomic<uint64_t>, 8> reported {};
		const auto value = static_cast<uint32_t>(format);
		const auto bit   = uint64_t {1} << (value & 63u);
		if ((reported[value >> 6u].fetch_or(bit, std::memory_order_relaxed) & bit) == 0u) {
			std::fprintf(stderr,
			             "image descriptor with undefined format %u is not a descriptor, binding null: "
			             "%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
			             value, words[0], words[1], words[2], words[3], words[4], words[5], words[6],
			             words[7]);
		}
		return false;
	}
	if (r128 && type != Prospero::ImageType::kColor1D && type != Prospero::ImageType::kColor2D &&
	    type != Prospero::ImageType::kColor2DMsaa) {
		return false;
	}
	if (!IsValidImageSwizzle(words[3] & 0xfffu)) return false;
	const bool array = type == Prospero::ImageType::kColor1DArray ||
	                   type == Prospero::ImageType::kColor2DArray ||
	                   type == Prospero::ImageType::kColor2DMsaaArray ||
	                   type == Prospero::ImageType::kCube;
	if (array && ((words[4] >> 16u) & 0x1fffu) > (words[4] & 0x1fffu)) {
		return false;
	}
	const auto base_level = (words[3] >> 12u) & 0xfu;
	const auto last_level = (words[3] >> 16u) & 0xfu;
	if (type == Prospero::ImageType::kColor2DMsaa ||
	    type == Prospero::ImageType::kColor2DMsaaArray) {
		const auto max_mip    = (descriptor.dwords[5] >> 4u) & 0xfu;
		const auto tile       = static_cast<Prospero::TileMode>((words[3] >> 20u) & 0x1fu);
		const bool msaa_depth = !r128 && (words[6] & (1u << 10u)) != 0u;
		if (base_level != 0 || last_level < 1 || last_level > 3 || (!r128 && max_mip != last_level)) {
			return false;
		}
		// Only the render-target and depth tilings store samples.
		if (tile == Prospero::TileMode::kDepth ||
		    (tile == Prospero::TileMode::kRenderTarget && !msaa_depth)) {
			return true;
		}
		static std::atomic<uint32_t> binds {0};
		if (const auto count = binds.fetch_add(1, std::memory_order_relaxed) + 1;
		    std::has_single_bit(count)) {
			std::fprintf(stderr,
			             "Warning: binding nothing for a multisampled texture whose tiling stores no "
			             "samples (%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x, %u binds so far)\n",
			             words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7],
			             count);
		}
		return false;
	}
	return base_level <= last_level;
}

uint32_t DescriptorImageSwizzle(const DescriptorValue& descriptor) {
	return descriptor.dwords[3] & 0xfffu;
}

// Reads the format's channels in order, a missing Y or Z as 0 and a missing W as 1.
uint32_t FormatFillSwizzle(Prospero::BufferFormat format) {
	switch (Format::GetFormatInfo(format).component_count) {
		case 1: return DstSel(4, 0, 0, 1);
		case 2: return DstSel(4, 5, 0, 1);
		case 3: return DstSel(4, 5, 6, 1);
		default: return ShaderImageIdentitySwizzle;
	}
}

Prospero::BufferFormat ImageConversionFormat(Prospero::BufferFormat format) {
	return Prospero::RemapTextureFormat(format) != format ? format
	                                                      : Prospero::BufferFormat::kInvalid;
}

bool ValidatePackedUnormSampling(const ResourcePlan& program, const ResourceSnapshot& snapshot,
                                 uint32_t image_index) {
	ShaderTextureResource texture;
	std::copy_n(snapshot.images[image_index].dwords.begin(), std::size(texture.fields),
	            texture.fields);
	if (texture.Type() != Prospero::ImageType::kColor2D ||
	    texture.BaseLevel() != texture.LastLevel() || texture.MinLod() != 0u ||
	    texture.CornerSample()) {
		return SpecializationFail("packed UNorm sampling requires a centered, single-mip 2D image");
	}
	for (const auto& pair: program.info.sampled_pairs) {
		if (pair.image != image_index) continue;
		if (pair.sampler >= snapshot.samplers.size() ||
		    program.descriptor_sources[program.info.samplers[pair.sampler].source].indirect_descriptor) {
			return SpecializationFail("packed UNorm sampling requires a direct sampler");
		}
		ShaderSamplerResource sampler;
		std::copy_n(snapshot.samplers[pair.sampler].dwords.begin(), std::size(sampler.fields),
		            sampler.fields);
		const auto linear = static_cast<uint32_t>(Prospero::SamplerFilter::kBilinear);
		const auto clamp = static_cast<uint32_t>(Prospero::SamplerClampMode::kClampLastTexel);
		if (sampler.XyMagFilter() != linear || sampler.XyMinFilter() != linear ||
		    sampler.ClampX() != clamp || sampler.ClampY() != clamp ||
		    sampler.ForceUnormCoords() || sampler.MaxAnisoRatio() != 0u ||
		    sampler.FilterMode() != 0u || sampler.MinLod() != 0u || sampler.ForceSrgb() ||
		    sampler.TruncCoord() || (sampler.fields[0] & (1u << 19u)) != 0u) { // MC_COORD_TRUNC
			return SpecializationFail(fmt::format(
			    "packed UNorm image {} requires normalized bilinear clamp sampling (sampler {})",
			    image_index, pair.sampler));
		}
	}
	return true;
}

// Manual: the plain sample of a shader-compared image (manual_compare) needs a variant without the
// S# comparison, which another image of the same guest sampler may still use natively.
// Cube: the host samples a cube as a 2D array of faces, so its address mode must differ from the one
// a 2D image needs from the same guest sampler. shortcut: an integer cube, or a table that mixes cubes
// with other images, keeps the guest address mode; split those when a title filters one across an edge.
enum class SamplerClass : uint8_t { Float, Integer, Manual, Cube, Count };

SamplerClass ClassifySampler(const std::vector<ImageResource>& images, const ImageResource& image) {
	if (image.manual_compare != 0u) return SamplerClass::Manual;
	if (image.numeric_class == Prospero::TextureNumericClass::Uint ||
	    image.numeric_class == Prospero::TextureNumericClass::Sint) {
		return SamplerClass::Integer;
	}
	if (!image.cube) return SamplerClass::Float;
	const auto& root = image.indirect_root < images.size() ? images[image.indirect_root] : image;
	return std::ranges::all_of(root.indirect_resources,
	                           [&](uint32_t candidate) { return images.at(candidate).cube; })
	           ? SamplerClass::Cube : SamplerClass::Float;
}

bool DescriptorIsCube(const DescriptorValue& descriptor) {
	return static_cast<Prospero::ImageType>((descriptor.dwords[3] >> 28u) & 0xfu) ==
	       Prospero::ImageType::kCube;
}

uint32_t ImageMipCount(const ImageResource& image, const DescriptorValue& descriptor) {
	if (image.mip_mode != ImageMipMode::Dynamic || NullImageDescriptor(descriptor)) {
		return 1;
	}
	const auto base = (descriptor.dwords[3] >> 12u) & 0xfu;
	const auto last = (descriptor.dwords[3] >> 16u) & 0xfu;
	return last - base + 1u;
}

bool DecodeBufferDescriptor(const DescriptorValue& descriptor, ShaderBufferResource& result) {
	if (descriptor.dword_count != std::size(result.fields)) {
		return false;
	}
	std::copy_n(descriptor.dwords.begin(), std::size(result.fields), result.fields);
	return true;
}

const DescriptorSource* Source(const ResourcePlan& program, uint32_t source) {
	if (source >= program.descriptor_sources.size()) {
		return nullptr;
	}
	return &program.descriptor_sources[source];
}

bool ReadTable(uint64_t base, uint64_t size, uint64_t offset,
               const SrtRuntime& runtime, std::span<uint32_t> words) {
	const auto count = std::min<uint64_t>(words.size(), offset < size ? (size - offset) / 4u : 0u);
	std::ranges::fill(words.subspan(count), 0u);
	if (count == 0u) {
		return true;
	}
	if (base > AddressMask || offset > AddressMask - base) {
		return false;
	}
	const auto address = base + offset;
	const auto prefix = words.first(count);
	return prefix.size_bytes() - 1u <= AddressMask - address &&
	       runtime.read_specialization_memory != nullptr &&
	       runtime.read_specialization_memory(runtime.userdata, address, prefix);
}

bool ReadScalarTable(uint64_t base, uint64_t size, uint64_t offset,
                     const SrtRuntime& runtime, std::span<uint32_t> words) {
	return ReadTable(base & AddressMask & ~uint64_t {3}, size, offset & ~uint64_t {3}, runtime, words);
}

bool BufferWriteOverlaps(const BufferResource& resource, const DescriptorValue& value,
                         std::span<const std::pair<uint64_t, uint64_t>> reads) {
	ShaderBufferResource descriptor;
	if (!DecodeBufferDescriptor(value, descriptor)) return true;
	const auto begin = descriptor.Base48();
	const auto size = BufferBindingSize(resource, descriptor);
	return begin != 0u && size != 0u && std::ranges::any_of(reads, [&](const auto& read) {
		return read.second != 0u && read.first < begin + size && begin < read.first + read.second;
	});
}

bool NormalizeIndirectBuffer(DescriptorValue& value, bool indexed, const BufferResource& resource,
                             bool bounded_table, bool unproven_key) {
	// A key with no maximum and no count reaches entries the shader never uses: read those as null.
	const auto unusable = [&](std::string_view message) {
		if (!unproven_key) return SpecializationFail(message);
		value.dwords.fill(0u);
		return true;
	};
	ShaderBufferResource descriptor;
	if (!DecodeBufferDescriptor(value, descriptor)) return false;
	const bool formatted_read = resource.formatted && resource.read && !resource.written;
	if (descriptor.Type() != 0u || descriptor.Format() == Prospero::BufferFormat::kInvalid ||
	    (bounded_table && resource.formatted && descriptor.RawFormat() >
	        static_cast<uint32_t>(Prospero::BufferFormat::k32_32_32_32Float)) ||
	    (!formatted_read && (descriptor.Base48() == 0u || descriptor.GetSize() == 0u))) {
		value.dwords.fill(0u);
		return true;
	}
	if (!indexed && !resource.formatted && !descriptor.SwizzleEnabled() && !descriptor.AddTid() &&
	    descriptor.OutOfBounds() == 0u) {
		// A record array reached through byte offsets only: direct buffers treat it as the
		// whole [base, base + stride * records) range, so express that as raw byte bounds.
		const uint64_t bytes = descriptor.Stride() != 0u
		                           ? uint64_t {descriptor.Stride()} * descriptor.NumRecords()
		                           : uint64_t {descriptor.NumRecords()};
		if (bytes > UINT32_MAX) {
			return unusable("indirect buffer byte range exceeds 32 bits");
		}
		value.dwords[1] = (value.dwords[1] & ~(0x3fffu << 16u)) | (1u << 16u);
		value.dwords[2] = static_cast<uint32_t>(bytes);
		value.dwords[3] |= 3u << 28u;
		if (!DecodeBufferDescriptor(value, descriptor)) return false;
	}
	if (descriptor.SwizzleEnabled() || descriptor.AddTid() ||
	    descriptor.OutOfBounds() != (indexed ? 0u : 3u)) {
		if (unproven_key) return unusable({});
		return SpecializationFail(fmt::format(
		    "indirect buffers require exact linear index or byte bounds: "
		    "descriptor={:08x},{:08x},{:08x},{:08x} swizzle={} add_tid={} oob={} "
		    "indexed={} formatted={} read={} written={} max_extent={}",
		    value.dwords[0], value.dwords[1], value.dwords[2], value.dwords[3],
		    descriptor.SwizzleEnabled(), descriptor.AddTid(), descriptor.OutOfBounds(), indexed,
		    resource.formatted, resource.read, resource.written, resource.max_byte_extent));
	}
	if (resource.formatted) {
		const auto format = Format::GetFormatInfo(descriptor.Format());
		if (!indexed || format.type == Format::ComponentType::Unknown)
			return unusable("indirect formatted buffers require a supported indexed format");
		if (!formatted_read) {
			const bool scalar = resource.max_byte_extent == 4u &&
			    (descriptor.Format() == Prospero::BufferFormat::k32UInt ||
			     descriptor.Format() == Prospero::BufferFormat::k8SInt);
			const bool rgba16 = resource.max_byte_extent == 16u &&
			    descriptor.Format() == Prospero::BufferFormat::k16_16_16_16Float;
			// Constant channels do not address memory in a single-component store.
			const auto swizzle = descriptor.DstSelXYZW();
			const bool identity = rgba16 ? swizzle == DstSel(4, 5, 6, 7)
			                             : (swizzle & ~DstSel(0, 1, 1, 1)) == DstSel(4);
			if ((!scalar && !rgba16) || descriptor.Stride() != format.byte_size || !identity)
				return unusable("indirect formatted stores require tight identity SInt8, UInt32 or "
				                "RGBA16Float records");
		}
		if (formatted_read &&
		    (descriptor.Base48() == 0u || descriptor.Stride() == 0u || descriptor.NumRecords() == 0u)) {
			// Every index is out of bounds. Preserve the format and swizzle constants.
			value.dwords[1] &= ~(0x3fffu << 16u);
			value.dwords[2] = 0u;
			return true;
		}
		const auto alignment = std::min(4u, format.byte_size);
		if (descriptor.Stride() < format.byte_size ||
		    (descriptor.Stride() & (alignment - 1u)) != 0u ||
		    (descriptor.Base48() & (alignment - 1u)) != 0u)
			return unusable("indirect formatted buffers require aligned full-format records");
	} else if ((!indexed && descriptor.Stride() != 1u) ||
	           (indexed && resource.max_byte_extent != 1u &&
	            (descriptor.Stride() < resource.max_byte_extent || (descriptor.Stride() & 3u) != 0u))) {
		return unusable(
		    "indirect buffer stores require byte addressing or aligned records covering the write");
	}
	return true;
}

bool IsBoundedDescriptorTable(const ResourcePlan& program,
                              const DescriptorSource::IndirectDescriptor& indirect) {
	const auto* table = Source(program, indirect.table_source);
	return indirect.sources.empty() && (!indirect.selector || indirect.table_scalar) &&
	       (indirect.key_count.IsEmpty() || indirect.table_maximum) && indirect.workgroup_axis == UINT32_MAX &&
	       table != nullptr && (table->dword_count == 4u || indirect.table_scalar);
}

bool CanReadIndexedSelector(const ShaderBufferResource& material, uint32_t offset) {
	if (material.Type() != 0u || material.SwizzleEnabled() || material.AddTid() ||
	    material.OutOfBounds() != 0u) return false;
	if (material.Format() == Prospero::BufferFormat::kInvalid || material.NumRecords() == 0u ||
	    offset >= material.Stride()) return true;
	return material.Base48() != 0u &&
	       ((material.Base48() | material.Stride() | offset) & 3u) == 0u &&
	       material.NumRecords() <= MaxIndirectDescriptorProbes &&
	       uint64_t {material.NumRecords() - 1u} * material.Stride() + offset + 4u <=
	           uint64_t {UINT32_MAX} + 1u;
}

bool EvaluateIndirectCount(const ResourcePlan& program, const DescriptorSource::IndirectDescriptor& indirect,
                           const SrtRuntime& runtime, uint32_t& count) {
	count = UINT32_MAX;
	if (indirect.workgroup_axis != UINT32_MAX) {
		if (runtime.workgroup_counts.size() != 3u || indirect.workgroup_axis >= 3u) return false;
		count = std::ranges::find(runtime.workgroup_counts, 0u) != runtime.workgroup_counts.end()
		    ? 0u : runtime.workgroup_counts[indirect.workgroup_axis];
		if (indirect.key_count.IsEmpty()) return true;
	}
	uint32_t bound;
	if (!WalkedValue(program, indirect.key_count, bound)) return false;
	count = indirect.signed_count && std::bit_cast<int32_t>(bound) < 0 ? 0u : std::min(count, bound);
	return true;
}

bool ResolveSelectorKeys(const ResourcePlan& program, const DescriptorSource::IndirectDescriptor& indirect,
                         const DescriptorValue& material_value, const SrtRuntime& runtime,
                         std::vector<uint32_t>& keys) {
	const auto* selector = &*indirect.selector;
	keys.clear();
	const auto read_selector = [&](uint64_t base, uint64_t size, uint64_t offset,
	                               std::span<uint32_t> words) {
		return selector->global ? ReadTable(base, size, offset, runtime, words)
		                        : ReadScalarTable(base, size, offset, runtime, words);
	};
	const auto read_keys = [&](uint64_t base, uint64_t size, uint64_t first,
	                           uint64_t step, uint64_t count) {
		keys.resize(count);
		if (count == 0u) return true;
		if (step == 4u) {
			return read_selector(base, size, first, keys);
		}
		if (step < 4u) return false;
		for (uint64_t copied = 0; copied < count;) {
			const auto offset = first + copied * step;
			// Scalar reads align each strided offset independently.
			const auto bias = selector->global ? 0u : offset & 3u;
			const auto length = std::min(count - copied,
			    1u + (uint64_t {MaxIndirectDescriptorProbes - 1u} * 4u - bias) / step);
			keys.resize(count + (bias + (length - 1u) * step) / 4u + 1u);
			const auto batch = std::span(keys).subspan(count);
			if (!read_selector(base, size, offset, batch)) {
				keys.resize(count);
				return false;
			}
			for (uint64_t index = 0; index < length; ++index)
				keys[copied + index] = batch[(bias + index * step) / 4u];
			copied += length;
		}
		keys.resize(count);
		return true;
	};
	// Reads the key of each record whose rank is set.
	const auto read_ranks = [&](uint64_t base, uint64_t size, uint64_t first, uint64_t step,
	                            uint32_t ranks) {
		keys.reserve(std::popcount(ranks));
		for (; ranks != 0u; ranks &= ranks - 1u) {
			const auto offset = first + std::countr_zero(ranks) * step;
			uint32_t key = 0;
			if (offset > UINT32_MAX || !read_selector(base, size, offset, {&key, 1})) return false;
			keys.push_back(key);
		}
		return true;
	};
	if (selector->rows) {
		const auto& rows = *selector->rows;
		DescriptorValue count_value;
		ShaderBufferResource counts, material;
		if (!WalkedDescriptor(program, rows.source, count_value) ||
		    !DecodeBufferDescriptor(count_value, counts) ||
		    !DecodeBufferDescriptor(material_value, material) || selector->stride != 4u ||
		    selector->offset != 0u || rows.stride == 0u || (rows.stride & 3u) != 0u ||
		    counts.GetSize() / 4u > MaxIndirectDescriptorProbes) return false;
		std::vector<uint32_t> lengths(counts.GetSize() / 4u);
		if (!ReadScalarTable(counts.Base48(), counts.GetSize(), 0u, runtime, lengths)) return false;
		uint32_t total = 0;
		for (size_t row = 0; row < lengths.size(); ++row) {
			const auto length = lengths[row];
			if (length > MaxIndirectDescriptorProbes - total ||
			    (length != 0u && uint64_t {row} * rows.stride + uint64_t {length} * 4u >
			                         UINT32_MAX + 1ull)) return false;
			total += length;
		}
		keys.reserve(total);
		std::vector<uint32_t> batch;
		for (size_t row = 0; row < lengths.size();) {
			if (lengths[row] == 0u) { ++row; continue; }
			const auto first = uint64_t {row} * rows.stride / 4u;
			auto end = first + lengths[row];
			size_t next = row + 1u;
			for (; next < lengths.size(); ++next) {
				if (lengths[next] == 0u) continue;
				const auto candidate_end =
				    std::max(end, uint64_t {next} * rows.stride / 4u + lengths[next]);
				if (candidate_end - first > MaxIndirectDescriptorProbes) break;
				end = candidate_end;
			}
			// Coalesce small gaps, but interpret only selected prefixes. The specialization
			// reader captures the entire fetched span for writable-alias rejection.
			batch.resize(end - first);
			if (!ReadScalarTable(material.Base48(), material.GetSize(), first * 4u, runtime, batch))
				return false;
			for (; row < next; ++row) {
				if (lengths[row] == 0u) continue;
				const auto begin = batch.begin() + (uint64_t {row} * rows.stride / 4u - first);
				keys.insert(keys.end(), begin, begin + lengths[row]);
			}
		}
	} else if (selector->bitset) {
		ShaderBufferResource material;
		std::array<uint32_t, 8> storage {};
		const auto record_words = std::min<size_t>(selector->stride / 4u, storage.size());
		const auto masks = std::span(storage).first(record_words);
		uint32_t first = 0, count = 0;
		if (!DecodeBufferDescriptor(material_value, material) ||
		    !WalkedValue(program, indirect.selector_first, first) ||
		    !EvaluateIndirectCount(program, indirect, runtime, count) || count != masks.size() * 32u ||
		    selector->stride != masks.size_bytes() || selector->offset != 0u ||
		    material.Type() != 0u || material.Stride() != selector->stride ||
		    material.SwizzleEnabled() || material.AddTid() || material.OutOfBounds() != 0u ||
		    (material.Base48() & 3u) != 0u) return false;
		if (material.Format() != Prospero::BufferFormat::kInvalid) {
			const auto words = material.GetSize() / sizeof(uint32_t);
			// Bitmap storage can grow with resolution while its candidate domain stays at 32 keys
			// per record word. Bound scratch memory, preserving each coherent read's capture.
			for (uint64_t first_word = 0; first_word < words; first_word += keys.size()) {
				keys.resize(std::min<uint64_t>(words - first_word, MaxIndirectDescriptorProbes));
				if (!ReadScalarTable(material.Base48(), material.GetSize(), first_word * 4u,
				                     runtime, keys)) return false;
				for (size_t word = 0; word < keys.size(); ++word) masks[word % masks.size()] |= keys[word];
				if (std::ranges::all_of(masks, [](uint32_t mask) { return mask == UINT32_MAX; })) break;
			}
			keys.clear();
			for (uint32_t word = 0; word < masks.size(); ++word) {
				auto mask = masks[word];
				while (mask != 0u) {
					const auto rank = word * 32u + std::countr_zero(mask);
					keys.push_back(first + count - 1u - rank);
					mask &= mask - 1u;
				}
			}
		}
	} else if (!selector->byte_ranges.empty()) {
		if (material_value.dword_count != 2u) return false;
		const auto base = (uint64_t {material_value.dwords[1]} << 32u) | material_value.dwords[0];
		std::array<bool, 256> selected {};
		for (const auto [offset, size]: selector->byte_ranges) {
			if (size > MaxIndirectDescriptorProbes || ((offset | size) & 3u) != 0u) return false;
			keys.resize(size / 4u);
			if (!ReadScalarTable(base, UINT64_MAX, offset, runtime, keys)) return false;
			for (const auto word: keys)
				for (uint32_t shift = 0; shift < 32u; shift += 8u)
					selected[(word >> shift) & 255u] = true;
		}
		keys.clear();
		for (uint32_t key = 0; key < selected.size(); ++key)
			if (selected[key]) keys.push_back(key);
	} else if (!indirect.selector_first.IsEmpty()) {
		ShaderBufferResource material;
		uint64_t             base = 0, size = UINT64_MAX;
		uint32_t             first = 0, count = 0;
		if (material_value.dword_count == 2u) {
			if (selector->stride == 0u) return false;
			base = (uint64_t {material_value.dwords[1]} << 32u) | material_value.dwords[0];
		} else {
			if (!DecodeBufferDescriptor(material_value, material)) return false;
			base = material.Base48();
			size = material.GetSize();
		}
		if (!WalkedValue(program, indirect.selector_first, first) ||
		    !EvaluateIndirectCount(program, indirect, runtime, count) || count > MaxIndirectDescriptorProbes)
			return false;
		// SMEM uses its instruction's byte stride; V# stride only supplies its bounds.
		const auto step = selector->stride != 0u ? selector->stride : material.Stride();
		if (selector->stride == 0u &&
		    (material.Type() != 0u || material.SwizzleEnabled() || material.AddTid() ||
		     material.OutOfBounds() != 0u || uint64_t {selector->offset} + 4u > step ||
		     uint64_t {first} + count > material.NumRecords())) return false;
		const auto last = count != 0u ? uint64_t {first} + count - 1u : 0u;
		if (last > UINT32_MAX) return false;
		// Out-of-bounds scalar reads return zero.
		const auto end = count != 0u ? last * step + selector->offset + 4u : 0u;
		if (end > uint64_t {UINT32_MAX} + 1u) return false;
		const auto start = uint64_t {first} * step + selector->offset;
		if (selector->ranks) {
			// A scan selects the ranks some word of its mask's address class sets.
			const auto& mask = *selector->ranks;
			DescriptorValue mask_value;
			ShaderBufferResource masks;
			if (count > 32u || !WalkedDescriptor(program, mask.source, mask_value) ||
			    !DecodeBufferDescriptor(mask_value, masks)) return false;
			// Each chunk holds whole strides of the power-of-two class, or one of its words.
			const auto words = mask.stride / 4u;
			const auto chunk =
			    words <= MaxIndirectDescriptorProbes ? MaxIndirectDescriptorProbes : 1u;
			uint32_t ranks = 0;
			for (auto at = uint64_t {mask.offset}; at + 4u <= masks.GetSize();
			     at += uint64_t {std::max(chunk, words)} * 4u) {
				keys.resize(std::min<uint64_t>((masks.GetSize() - at) / 4u, chunk));
				if (!ReadScalarTable(masks.Base48(), masks.GetSize(), at, runtime, keys))
					return false;
				for (size_t word = 0; word < keys.size(); word += words) ranks |= keys[word];
			}
			keys.clear();
			if (count < 32u) ranks &= (1u << count) - 1u;
			if (!read_ranks(base, size, start, step, ranks)) return false;
		} else if (!read_keys(base, size, start, step, count)) {
			return false;
		}
	} else if (!indirect.selector_mask.IsEmpty()) {
		uint32_t mask = 0;
		uint32_t count = 0;
		if (material_value.dword_count != 2u ||
		    !WalkedValue(program, indirect.selector_mask, mask) ||
		    !EvaluateIndirectCount(program, indirect, runtime, count) || count == 0u || count > 32u) {
			return false;
		}
		if (count < 32u) mask &= (1u << count) - 1u;
		const auto material_base =
		    (static_cast<uint64_t>(material_value.dwords[1]) << 32u) | material_value.dwords[0];
		if (!read_ranks(material_base, UINT64_MAX, selector->offset, selector->stride, mask))
			return false;
	} else if (selector->stride == 0u) {
		ShaderBufferResource material;
		if (!DecodeBufferDescriptor(material_value, material) ||
		    !CanReadIndexedSelector(material, selector->offset)) return false;
		const auto records = material.NumRecords();
		if (material.Format() != Prospero::BufferFormat::kInvalid && records > selector->first_record &&
		    selector->offset < material.Stride() &&
		    !read_keys(material.Base48(), material.GetSize(),
		               uint64_t {selector->first_record} * material.Stride() + selector->offset,
		               uint64_t {selector->record_step} * material.Stride(),
		               (records - selector->first_record - 1u) / selector->record_step + 1u)) return false;
		keys.push_back(0u); // Every out-of-bounds indexed load returns zero.
	} else {
		ShaderBufferResource material;
		if (!DecodeBufferDescriptor(material_value, material) || selector->stride < 4u ||
		    !std::has_single_bit(selector->stride) || (selector->offset & 3u) != 0u)
			return false;
		// Empty selector bounds denote the complete U32 congruence class. SMEM
		// adds its aligned immediate after the dynamic offset, without U32 wrap.
		const auto domain_count = (uint64_t {1} << 32u) / selector->stride;
		const auto available = material.GetSize() > selector->offset
		    ? material.GetSize() - selector->offset : 0u;
		const auto count = std::min(domain_count,
		    available < 4u ? 0u : (available - 4u) / selector->stride + 1u);
		if (count > MaxIndirectDescriptorProbes ||
		    !read_keys(material.Base48(), material.GetSize(), selector->offset, selector->stride, count)) return false;
		if (count < domain_count) keys.push_back(0u); // An out-of-bounds scalar read returns zero.
	}
	if (selector->byte_ranges.empty()) {
		for (auto& key: keys) {
			auto field = (key >> selector->bit_offset) & selector->bit_mask;
			if (field > selector->zero_above) field = 0u;
			key = std::min(field, selector->maximum);
		}
		if (selector->excluded) std::erase(keys, *selector->excluded);
		if (indirect.selector_nonnegative)
			std::erase_if(keys, [](uint32_t key) { return key >= 0x80000000u; });
		std::ranges::sort(keys);
		keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
	}
	return true;
}

// Table addresses of a material pointer chain, read once per materialization and shared
// by every descriptor slot that follows the same records.
struct MaterialChain {
	uint32_t              source = 0;
	uint32_t              stride = 0;
	uint32_t              offset = 0;
	std::vector<uint32_t> hops;
	std::vector<uint64_t> bases;
};
// Stable addresses for returned bases; unlike MSVC's std::deque it allocates nothing until a chain is read.
using MaterialChains = std::forward_list<MaterialChain>;

uint64_t PointerValue(const std::array<uint32_t, 2>& words) {
	return ((static_cast<uint64_t>(words[1]) << 32u) | words[0]) & AddressMask;
}

const std::vector<uint64_t>* ReadMaterialChain(const ResourcePlan& program,
                                               const DescriptorSource::IndirectDescriptor& indirect,
                                               const SrtRuntime& runtime, MaterialChains& chains) {
	if (!indirect.selector || !indirect.chain || indirect.selector->stride == 0u) return nullptr;
	const auto& selector = *indirect.selector;
	for (const auto& chain: chains) {
		if (chain.source == selector.source && chain.stride == selector.stride &&
		    chain.offset == selector.offset && chain.hops == indirect.chain->hops)
			return &chain.bases;
	}
	DescriptorValue      value;
	ShaderBufferResource table;
	if (!WalkedDescriptor(program, selector.source, value) || !DecodeBufferDescriptor(value, table))
		return nullptr;
	// S_BUFFER_LOAD bounds the record index only by the V# byte size.
	const uint64_t count = table.Base48() == 0u ? 0u : table.GetSize() / selector.stride;
	if (count > MaxIndirectDescriptorProbes) {
		SpecializationFail(
		    fmt::format("material table has {} records of {} bytes", count, selector.stride));
		return nullptr;
	}
	MaterialChain chain {
	    selector.source, selector.stride, selector.offset, indirect.chain->hops, {}};
	chain.bases.resize(count);
	std::vector<uint32_t> records;
	if (selector.stride <= 64u) {
		records.resize(count * selector.stride / 4u);
		if (!ReadScalarTable(table.Base48(), table.GetSize(), 0u, runtime, records)) return nullptr;
	}
	for (uint64_t record = 0; record < count; ++record) {
		std::array<uint32_t, 2> pointer {};
		const auto              at = record * selector.stride + selector.offset;
		if (!records.empty()) {
			std::copy_n(records.begin() + at / 4u, 2u, pointer.begin());
		} else if (!ReadScalarTable(table.Base48(), table.GetSize(), at, runtime, pointer)) {
			return nullptr;
		}
		auto base = PointerValue(pointer);
		for (const auto hop: chain.hops) {
			// Records past the ones a draw uses may hold no readable tables; they select null.
			if (base == 0u || !ReadScalarTable(base, UINT64_MAX, hop, runtime, pointer)) {
				base = 0u;
				break;
			}
			base = PointerValue(pointer);
		}
		chain.bases[record] = base;
	}
	return &chains.emplace_front(std::move(chain)).bases;
}

bool ReadChainDescriptor(uint64_t base, uint32_t offset, const SrtRuntime& runtime,
                         std::span<uint32_t> words) {
	std::ranges::fill(words, 0u);
	if (base != 0u && ReadScalarTable(base, UINT64_MAX, offset, runtime, words)) return true;
	std::ranges::fill(words, 0u);
	return false;
}

// Material records share one sampler binding, so every readable record must agree. Zeroed
// S#s are skipped: unused records past the ones a draw selects commonly hold no sampler.
bool MaterializeChainSampler(const ResourcePlan& program, const DescriptorSource::IndirectDescriptor& indirect,
                             const SrtRuntime& runtime, MaterialChains& chains,
                             DescriptorValue& value) {
	const auto* bases = ReadMaterialChain(program, indirect, runtime, chains);
	if (bases == nullptr) return false;
	value          = {.dword_count = 4u};
	uint64_t first = UINT64_MAX;
	for (uint64_t record = 0; record < bases->size(); ++record) {
		DescriptorValue candidate {.dword_count = 4u};
		if (!ReadChainDescriptor((*bases)[record], indirect.table_offset, runtime,
		                         std::span(candidate.dwords).first(4u)) ||
		    std::ranges::all_of(candidate.dwords, [](uint32_t word) { return word == 0u; }))
			continue;
		if (first == UINT64_MAX) {
			value = candidate;
			first = record;
		} else if (candidate != value) {
			return SpecializationFail(fmt::format(
			    "material records {} and {} select different samplers at table offset {}", first,
			    record, indirect.table_offset));
		}
	}
	return true;
}

template <typename Specialization, typename Normalize>
bool MaterializeIndirectDescriptor(const ResourcePlan&                         program,
                                   uint32_t source_index,
                                   uint32_t resource_index, uint32_t dword_count, uint32_t read_dwords,
                                   const SrtRuntime& runtime, ResourceSnapshot& snapshot,
                                   std::vector<DescriptorValue>& descriptors,
                                   std::vector<Specialization>&  specializations,
                                   Normalize&& normalize, MaterialChains* chains = nullptr,
                                   bool* validate_buffer_keys = nullptr) {
	const auto& indirect = *program.descriptor_sources[source_index].indirect_descriptor;
	const auto  descriptor_bytes = read_dwords * sizeof(uint32_t);
	const auto& sources = indirect.sources;
	const auto* selector = indirect.selector ? &*indirect.selector : nullptr;
	const bool byte_keys = !indirect.chain && IsBoundedDescriptorTable(program, indirect);
	const bool buffer_selector = validate_buffer_keys != nullptr && byte_keys && selector != nullptr;
	const bool absolute_offsets = byte_keys && !buffer_selector;
	// Material chains enumerate their own records instead of a shared selector domain.
	auto* selector_keys = selector != nullptr && !indirect.chain
	    ? &program.selector_keys[program.selector_groups[source_index]] : nullptr;
	auto& keys = selector_keys != nullptr ? selector_keys->values : program.material_keys;
	auto& byte_offsets = program.material_keys;
	const auto children_begin = descriptors.size();
	const auto root_resource = specializations[resource_index];
	const auto intern_candidate = [&](const DescriptorValue& candidate) {
		if (candidate == descriptors[resource_index]) return 0u;
		const auto found = std::find(descriptors.begin() + children_begin, descriptors.end(), candidate);
		const auto ordinal = static_cast<uint32_t>(found - descriptors.begin() - children_begin + 1u);
		if (found == descriptors.end()) {
			descriptors.push_back(candidate);
			auto child = root_resource;
			child.indirect_root = resource_index;
			specializations.push_back(child);
		}
		return ordinal;
	};
	uint64_t table_base = 0;
	uint64_t table_size = UINT64_MAX; // Scalar addresses have no buffer descriptor bounds.
	DescriptorValue table_value;
	ShaderBufferResource table;
	const auto failed = [&](std::string_view reason, std::string_view details = {}) {
		const auto* pointer = indirect.pointer_table ? &*indirect.pointer_table : nullptr;
		return SpecializationFail(fmt::format(
		    "indirect {} resource={} source={} table_source={} words={:08x},{:08x},{:08x},{:08x} "
		    "base={:#x} size={} type={} runtime_stride={} records={} swizzle={} addtid={} oob={} "
		    "maximum={} offset={} immediate={} record_bytes={} child_count={} child_stride={} "
		    "child_offset={} indexed_pointer={} candidates={} {}",
		    reason, resource_index, source_index, indirect.table_source,
		    table_value.dwords[0], table_value.dwords[1], table_value.dwords[2], table_value.dwords[3],
		    table_base, table_size, table.Type(), table.Stride(), table.NumRecords(),
		    table.SwizzleEnabled(), table.AddTid(), table.OutOfBounds(),
		    indirect.table_maximum ? fmt::format("{}", *indirect.table_maximum) : "none",
		    indirect.table_offset, indirect.table_immediate, indirect.table_record_bytes,
		    pointer != nullptr ? pointer->count : 1u, pointer != nullptr ? pointer->stride : 0u,
		    pointer != nullptr ? pointer->offset : 0u, pointer != nullptr && pointer->indexed,
		    descriptors.size(), details));
	};
	const auto read_failed = [&](std::string_view reason, uint32_t row, uint32_t child,
	                             uint64_t base, uint64_t offset, size_t bytes) {
		return failed(reason, fmt::format("row={} child={} read_base={:#x} read_offset={:#x} "
		                                 "read_address={:#x} requested_bytes={}", row, child, base, offset,
		    (base & AddressMask & ~uint64_t {3}) + (offset & ~uint64_t {3}), bytes));
	};
	const auto normalization_failed = [&](uint64_t offset, uint32_t key, uint64_t step,
	                                      std::string_view key_kind) {
		return failed("candidate", fmt::format("candidate_offset={:#x} {}={} stride={} step={}",
		    offset & ~uint64_t {3}, key_kind, key, indirect.table_stride, step));
	};
	const std::vector<uint64_t>* chain_bases = nullptr;
	if (indirect.chain) {
		// Every record of the table is a key; the GPU key is the record index.
		if (chains == nullptr ||
		    (chain_bases = ReadMaterialChain(program, indirect, runtime, *chains)) == nullptr)
			return false;
		keys.resize(chain_bases->size());
		std::iota(keys.begin(), keys.end(), 0u);
	} else if (sources.empty()) {
		if (selector == nullptr) keys.clear();
		DescriptorValue material_value;
		if ((selector != nullptr && (byte_keys || !selector_keys->resolved) &&
		     !WalkedDescriptor(program, selector->source, material_value)) ||
		    !WalkedDescriptor(program, indirect.table_source, table_value)) {
			return false;
		}
		if (table_value.dword_count == 2u) {
			table_base = (static_cast<uint64_t>(table_value.dwords[1]) << 32u) | table_value.dwords[0];
			// A bounded address table's heap spans the slots of keys 0 through its maximum.
			if (byte_keys) {
				table_base += uint64_t {indirect.table_offset} + (indirect.table_immediate & ~3u);
				table_size = (uint64_t {*indirect.table_maximum} + 1u) * indirect.table_stride;
			}
		} else if (DecodeBufferDescriptor(table_value, table)) {
			table_base = table.Base48();
			table_size = table.GetSize();
		} else {
			return false;
		}
		if (byte_keys && table_size > UINT32_MAX) return failed("table geometry");
		bool use_selector = selector != nullptr;
		if (absolute_offsets && selector != nullptr) {
			ShaderBufferResource material;
			if (!DecodeBufferDescriptor(material_value, material)) return false;
			use_selector = CanReadIndexedSelector(material, selector->offset);
			if (use_selector && material.Format() != Prospero::BufferFormat::kInvalid &&
			    material.NumRecords() != 0u && selector->offset < material.Stride()) {
				const auto begin = material.Base48() + selector->offset;
				const std::array reads {std::pair {begin, uint64_t {material.NumRecords() - 1u} * material.Stride() + 4u}};
				for (uint32_t i = 0; i < program.info.buffers.size(); ++i) {
					const auto& buffer = program.info.buffers[i];
					if (!buffer.written) continue;
					if (program.descriptor_sources[buffer.source].indirect_descriptor ||
					    BufferWriteOverlaps(buffer, snapshot.buffers[i], reads)) {
						use_selector = false;
						break;
					}
				}
			}
		}
		const auto* pointer = indirect.pointer_table ? &*indirect.pointer_table : nullptr;
		const bool indexed_pointer = pointer != nullptr && pointer->indexed;
		const auto child_count = pointer != nullptr ? pointer->count : 1u;
		const bool affine = indirect.table_stride != 0u || indexed_pointer;
		const bool image_heap = dword_count == 8u && pointer == nullptr;
		uint64_t step = 0u, first = 0u, count = 0u;
		// Only tables past MaxIndirectDescriptorProbes, which used to fail, take the bulk scan.
		bool large_table = false;
		if (byte_keys && (!use_selector || buffer_selector)) {
			if (!indirect.table_scalar && table.Format() == Prospero::BufferFormat::kInvalid) {
				descriptors[resource_index] = {.dword_count = dword_count};
				return true;
			}
			if (indirect.table_record_bytes != 0u &&
			     (table.Type() != 0u || table.SwizzleEnabled() || table.AddTid() ||
			      table.OutOfBounds() != 0u || (table_base & 3u) != 0u ||
			      (table.Stride() & 3u) != 0u || table.Stride() < indirect.table_record_bytes))
				return failed("table geometry");
			uint64_t domain = indirect.table_maximum ? uint64_t {*indirect.table_maximum} + 1u
			                                       : uint64_t {1} << 32u;
			if (!indirect.key_count.IsEmpty()) {
				uint32_t key_count = 0u;
				if (!EvaluateIndirectCount(program, indirect, runtime, key_count)) return false;
				domain = std::min(domain, uint64_t {key_count});
			}
			if (indexed_pointer &&
			    (!indirect.table_maximum || table.Type() != 0u || table.SwizzleEnabled() || table.AddTid() ||
			     table.OutOfBounds() != 0u || (table_base & 3u) != 0u || (table.Stride() & 3u) != 0u ||
			     uint64_t {indirect.table_immediate} + 8u > table.Stride() ||
			     domain > table.NumRecords()))
				return failed("indexed pointer geometry", fmt::format("rows={}", domain));
			step = indexed_pointer ? table.Stride()
			    : indirect.table_maximum ? indirect.table_stride
			    : affine ? std::max(uint64_t {1} << std::countr_zero(indirect.table_stride), uint64_t {4})
			             : 4u;
			if (table_value.dword_count != 2u)
				first = ((indirect.table_maximum ? indirect.table_offset : indirect.table_offset % step) &
				         ~uint64_t {3}) + (indirect.table_immediate & ~3u);
			if (!indirect.table_maximum) domain /= step;
			count = table_size >= first + 4u
			    ? std::min((table_size - first - 4u) / step + 1u, domain)
			    : 0u;
			const bool too_many = count * child_count > MaxIndirectDescriptorProbes;
			// Keep a bounded buffer's complete GPU-selectable table whenever it fits.
			use_selector = buffer_selector && too_many;
			// A flat table found by the bounded-table store fallback may hold more rows: they are
			// scanned in bulk and cached below. Every other table keeps the probe cap, checked
			// before any read.
			const uint64_t row_limit = indirect.table_large && pointer == nullptr
			                               ? MaxIndirectScalarTableRows
			                               : MaxIndirectDescriptorProbes;
			if (use_selector) *validate_buffer_keys = true;
			else if (child_count == 0u || (!image_heap && count * child_count > row_limit))
				return failed("candidate count", fmt::format("rows={} limit={}", count, row_limit));
			large_table = !use_selector && !image_heap && too_many;
		}
		if (byte_keys && !use_selector) {
			descriptors[resource_index] = {.dword_count = dword_count};
			if constexpr (std::is_same_v<Specialization, ResourceSpecialization::Image>) {
				const auto& image = program.info.images[resource_index];
				// A resident heap maps slot words instead of materializing its entries.
				ImageHeapView view;
				if (image_heap && runtime.image_heap != nullptr &&
				    image.resource_class == ImageResourceClass::Sampled &&
				    image.mip_mode != ImageMipMode::Dynamic &&
				    runtime.image_heap->Acquire({table_base, table_size, step, first, count, &image},
				                                view)) {
					snapshot.specialization_reads.emplace_back(table_base, table_size);
					if (view.kinds.empty()) return true;
					auto root = root_resource;
					root.indirect_root = resource_index;
					root.indirect_mapping_offset = static_cast<uint32_t>(snapshot.flattened_srt.size());
					root.heap = true;
					specializations[resource_index] = root;
					snapshot.flattened_srt.insert(snapshot.flattened_srt.end(),
					    {view.slot_count, static_cast<uint32_t>(view.slots), static_cast<uint32_t>(view.slots >> 32u)});
					for (const auto& kind: view.kinds) {
						descriptors.push_back(kind);
						specializations.push_back(root);
					}
					return true;
				}
			}
			// Affine SMEM offsets wrap in U32 before adding the aligned immediate.
			// Image heaps retain one bulk snapshot and their absolute byte-offset mapping.
			auto& heap_words = program.material_keys;
			if (image_heap) {
				heap_words.resize(table_size / 4u);
				if (!ReadScalarTable(table_base, table_size, 0u, runtime, heap_words))
					return read_failed("image heap read", 0u, 0u, table_base, 0u, heap_words.size() * sizeof(uint32_t));
			}
			// Large flat tables are read once instead of one guest-memory call per row.
			bool bulk_table = false;
			if (large_table && pointer == nullptr && table_size >= 4u &&
			    table_size <= (uint64_t {64} << 20u)) {
				heap_words.resize(table_size / 4u);
				bulk_table = ReadScalarTable(table_base, table_size, 0u, runtime, heap_words);
			}
			const auto mapping_offset = snapshot.flattened_srt.size();
			// The scan of an unchanged table gives the same candidates and mapping again: every
			// input (the table geometry, the root descriptor and the bytes) is part of the key.
			ScanCacheEntry  cache_key;
			ScanCacheEntry* cache_slot     = nullptr;
			const bool      cache_eligible = bulk_table && descriptors.size() == children_begin;
			bool            cache_hit      = false;
			if (cache_eligible) {
				cache_key.source_index     = source_index;
				cache_key.resource_index   = resource_index;
				cache_key.table_base       = table_base;
				cache_key.table_size       = table_size;
				cache_key.first            = first;
				cache_key.step             = step;
				cache_key.count            = count;
				cache_key.dword_count      = dword_count;
				cache_key.read_dwords      = read_dwords;
				cache_key.root             = descriptors[resource_index].dwords;
				cache_key.root_dword_count = descriptors[resource_index].dword_count;
				cache_key.content_hash =
				    XXH3_64bits(heap_words.data(), heap_words.size() * sizeof(uint32_t));
				for (auto& entry: program.scan_cache) {
					if (entry.SameInputs(cache_key)) {
						cache_slot = &entry;
						cache_hit  = entry.content_hash == cache_key.content_hash;
						break;
					}
				}
			}
			if (cache_hit) {
				const auto& children = cache_slot->children;
				for (size_t at = 0; at + ScanCacheEntry::ChildWords <= children.size();
				     at += ScanCacheEntry::ChildWords) {
					DescriptorValue child_value;
					std::copy_n(children.begin() + static_cast<std::ptrdiff_t>(at),
					            child_value.dwords.size(), child_value.dwords.begin());
					child_value.dword_count = children[at + child_value.dwords.size()];
					descriptors.push_back(child_value);
					auto child          = root_resource;
					child.indirect_root = resource_index;
					specializations.push_back(child);
				}
				snapshot.flattened_srt.insert(snapshot.flattened_srt.end(),
				                              cache_slot->mapping.begin(),
				                              cache_slot->mapping.end());
			} else {
				snapshot.flattened_srt.resize(mapping_offset + 2u, 0u);
			}
			const uint64_t scan_rows = cache_hit ? 0u : count;
			for (uint32_t word = 0; word < scan_rows; ++word) {
				const auto table_offset = affine ? first + word * step : uint64_t {word} * 4u;
				uint64_t pointer_base = 0u;
				if (pointer != nullptr) {
					std::array<uint32_t, 2> address {};
					if (!ReadScalarTable(table_base, table_size, table_offset, runtime, address))
						return read_failed("parent pointer read", word, 0u, table_base, table_offset, sizeof(address));
					pointer_base = (uint64_t {address[1]} << 32u) | address[0];
				}
				for (uint32_t child = 0; child < child_count; ++child) {
					DescriptorValue candidate {.dword_count = dword_count};
					if (pointer != nullptr) {
						if (!ReadScalarTable(pointer_base, UINT64_MAX,
						        uint64_t {child} * pointer->stride + pointer->offset, runtime,
						        std::span(candidate.dwords).first(read_dwords)))
							return read_failed("child descriptor read", word, child, pointer_base,
							    uint64_t {child} * pointer->stride + pointer->offset, descriptor_bytes);
					} else if (bulk_table) {
						// Same result as ReadScalarTable: dwords past the table end stay zero.
						const auto   table_word = table_offset / 4u;
						const size_t available =
						    table_word < heap_words.size() ? heap_words.size() - table_word : 0u;
						std::copy_n(heap_words.begin() + table_word,
						            std::min<size_t>(read_dwords, available),
						            candidate.dwords.begin());
					} else if (!image_heap) {
						if (!ReadScalarTable(table_base, table_size, table_offset, runtime,
						                     std::span(candidate.dwords).first(read_dwords))) return false;
					} else {
						const auto table_word = table_offset / 4u;
						std::copy_n(heap_words.begin() + table_word,
						            std::min<size_t>(read_dwords, heap_words.size() - table_word),
						            candidate.dwords.begin());
					}
					if (!normalize(candidate,
					               !indirect.table_maximum && indirect.key_count.IsEmpty()))
						return normalization_failed(table_offset, word, step,
						                            indirect.table_maximum ? "key" : "probe");
					const auto ordinal = intern_candidate(candidate);
					if (ordinal == 0u) continue;
					const auto mapping_word = image_heap ? table_offset / 4u : word * child_count + child;
					snapshot.flattened_srt.resize(mapping_offset + 2u + mapping_word, 0u);
					snapshot.flattened_srt[mapping_offset + 1u + mapping_word] = ordinal;
				}
			}
			if (cache_eligible && !cache_hit) {
				if (cache_slot == nullptr) {
					if (program.scan_cache.size() >= ScanCacheEntry::MaxEntries)
						program.scan_cache.clear();
					cache_slot = &program.scan_cache.emplace_back();
				}
				cache_key.children.clear();
				for (auto it = descriptors.begin() + static_cast<std::ptrdiff_t>(children_begin);
				     it != descriptors.end(); ++it) {
					cache_key.children.insert(cache_key.children.end(), it->dwords.begin(),
					                          it->dwords.end());
					cache_key.children.push_back(it->dword_count);
				}
				cache_key.mapping.assign(snapshot.flattened_srt.begin() +
				                             static_cast<std::ptrdiff_t>(mapping_offset),
				                         snapshot.flattened_srt.end());
				*cache_slot = std::move(cache_key);
			}

			if (descriptors.size() == children_begin) {
				snapshot.flattened_srt.resize(mapping_offset);
			} else {
				snapshot.flattened_srt[mapping_offset] =
				    static_cast<uint32_t>(snapshot.flattened_srt.size() - mapping_offset - 1u);
				auto& root = specializations[resource_index];
				root.indirect_root = resource_index;
				root.indirect_mapping_offset = static_cast<uint32_t>(mapping_offset);
				root.indirect_search_iterations = 0u;
			}
			return true;
		}
		if (selector == nullptr) {
			uint32_t key_count = 0;
			uint32_t first_key = 0;
			if (!EvaluateIndirectCount(program, indirect, runtime, key_count)) return false;
			if (!indirect.selector_first.IsEmpty() && !WalkedValue(program, indirect.selector_first, first_key))
				return false;
			if (indirect.table_stride == 0u || key_count > MaxIndirectDescriptorProbes ||
			    (indirect.selector_first.IsEmpty() && key_count != 0u &&
			         uint64_t {indirect.table_offset} + indirect.table_immediate +
			         uint64_t {key_count - 1u} * indirect.table_stride + descriptor_bytes >
			             UINT32_MAX + 1ull)) {
				return false;
			}
			keys.resize(key_count);
			std::iota(keys.begin(), keys.end(), first_key);
			if (!keys.empty() && keys.back() < keys.front())
				std::rotate(keys.begin(), keys.begin() + (UINT32_MAX - first_key + 1ull), keys.end());
			if (indirect.workgroup_shift != 0u) {
				for (auto& key: keys)
					key = static_cast<uint32_t>(uint64_t {key} * indirect.workgroup_multiplier >>
					                            indirect.workgroup_shift);
				keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
			}
		} else {
			if (!indirect.selector_mask.IsEmpty() && table_value.dword_count != 2u) return false;
			if (!selector_keys->resolved) {
				if (!ResolveSelectorKeys(program, indirect, material_value, runtime, keys)) return false;
				selector_keys->resolved = true;
			}
		}
		if (absolute_offsets) {
			// Keep cached selector values independent of each destination table's
			// U32 arithmetic, and use the same byte keys as the full-heap GPU path.
			byte_offsets.clear();
			byte_offsets.reserve(keys.size());
			for (const auto key: keys) {
				const auto offset = uint64_t {(key * indirect.table_stride + indirect.table_offset) & ~3u} +
				                    (indirect.table_immediate & ~3u);
				byte_offsets.push_back(offset <= UINT32_MAX ? static_cast<uint32_t>(offset) : UINT32_MAX);
			}
			std::ranges::sort(byte_offsets);
			byte_offsets.erase(std::unique(byte_offsets.begin(), byte_offsets.end()), byte_offsets.end());
		}
	}

	const auto mapping_offset = snapshot.flattened_srt.size();
	const auto selected_keys = absolute_offsets ? std::span<const uint32_t>(byte_offsets)
	                                           : std::span<const uint32_t>(keys);
	const auto key_count = sources.empty() ? selected_keys.size() : sources.size();
	snapshot.flattened_srt.resize(mapping_offset + 1u + key_count * 2u);
	snapshot.flattened_srt[mapping_offset] = static_cast<uint32_t>(key_count);
	for (uint32_t entry = 0; entry < key_count; ++entry) {
		const auto key = sources.empty() ? selected_keys[entry] : entry;
		uint64_t table_offset = 0;
		DescriptorValue candidate;
		candidate.dword_count = dword_count;
		if (chain_bases != nullptr) {
			ReadChainDescriptor((*chain_bases)[key], indirect.table_offset, runtime,
			                    std::span(candidate.dwords).first(read_dwords));
		} else if (sources.empty()) {
			table_offset = absolute_offsets ? key
			    : uint64_t {(key * indirect.table_stride + indirect.table_offset) & ~3u} +
			          (indirect.table_immediate & ~3u);
			if (!(absolute_offsets && key == UINT32_MAX) &&
			    !ReadScalarTable(table_base, table_size, table_offset, runtime,
			                     std::span(candidate.dwords).first(read_dwords))) {
				return read_failed("table descriptor read", key, 0u, table_base, table_offset, descriptor_bytes);
			}
		} else if (!WalkedDescriptor(program, sources[entry], candidate)) {
			return false;
		}
		if (!normalize(candidate, false))
			return normalization_failed(table_offset, key, indirect.table_stride, "key");
		uint32_t ordinal = 0;
		if (entry == 0 && !byte_keys) {
			descriptors[resource_index] = candidate;
		} else {
			ordinal = intern_candidate(candidate);
		}
		// Bounded buffer selections use a DWORD offset in both dense and sparse mappings.
		snapshot.flattened_srt[mapping_offset + 1u + entry * 2u] = buffer_selector ? key * 4u : key;
		snapshot.flattened_srt[mapping_offset + 2u + entry * 2u] = ordinal;
	}
	if (descriptors.size() == children_begin) {
		snapshot.flattened_srt.resize(mapping_offset);
	} else {
		auto& root                      = specializations[resource_index];
		root.indirect_root              = resource_index;
		root.indirect_mapping_offset = static_cast<uint32_t>(mapping_offset);
		root.indirect_search_iterations = std::bit_width(key_count);
	}
	return true;
}

} // namespace

struct SamplerPlan {
	struct Binding {
		uint32_t     source;
		SamplerClass type;
	};
	std::vector<std::array<uint32_t, static_cast<size_t>(SamplerClass::Count)>> mapping;
	std::vector<Binding>                bindings;
};

template <typename T, typename Keep>
void CompactImages(std::vector<T>& images, Keep&& keep) {
	size_t count = 0;
	for (size_t index = 0; index < images.size(); ++index) {
		if (!keep(index)) continue;
		if (count != index) images[count] = std::move(images[index]);
		++count;
	}
	images.resize(count);
}

struct ImageRemap {
	explicit ImageRemap(const ResourceSpecialization& specialization)
	    : indices(specialization.images.size()),
	      source_count(static_cast<uint32_t>(specialization.images.size())) {
		for (uint32_t index = 0; index < source_count; index++) {
			indices[index] = specialization.images[index].fmask ? UINT32_MAX : count++;
		}
	}

	uint32_t operator[](uint32_t index) const {
		EXIT_IF(index >= source_count);
		return indices[index];
	}

	template <typename T>
	void Apply(std::vector<T>& images) const {
		EXIT_IF(images.size() != source_count);
		if (count == source_count) {
			return;
		}
		CompactImages(images, [&](size_t index) { return indices[index] != UINT32_MAX; });
	}

private:
	std::vector<uint32_t> indices;
	uint32_t                                    source_count;
	uint32_t                                    count = 0;
};

// The guest formats of DEPTH_FORMAT_POLICIES (imageInfo.h, which needs Vulkan; a static_assert there
// keeps both lists equal): only they get a depth view.
static bool HasDepthView(Prospero::BufferFormat format) {
	return format == Prospero::BufferFormat::k16UNorm || format == Prospero::BufferFormat::k32Float;
}

// 1 + the DEPTH_COMPARE_FUNC every sampler of image `index` carries, or 0 (native) when they
// differ. A sampler shared with a native comparison image gets a Manual variant (SamplerClass).
static uint32_t ManualCompareFunction(const ResourcePlan& program, const ResourceSnapshot& snapshot,
                                      uint32_t index) {
	uint32_t function = 0;
	for (const auto& pair: program.info.sampled_pairs) {
		if (pair.image != index) continue;
		if (pair.sampler >= snapshot.samplers.size()) return 0;
		const auto value = 1u + ((snapshot.samplers[pair.sampler].dwords[0] >> 12u) & 0x7u);
		if (function != 0 && function != value) return 0;
		function = value;
	}
	return function;
}

static bool BuildResourceSpecialization(const ResourcePlan& program, ResourceSnapshot& snapshot, ResourceSpecialization& specialization, bool null_descriptor_supported, bool emulate_image_min_lod) {
	for (uint32_t i = 0; i < specialization.images.size(); i++) {
		const auto& descriptor = snapshot.images[i];
		auto&       image      = specialization.images[i];
		const auto  base_index = i < program.info.images.size() ? i : image.indirect_root;
		if (base_index >= program.info.images.size()) {
			return SpecializationFail(fmt::format("image resource {} has an invalid root", i));
		}
		const auto& base = program.info.images[base_index];
		if (base.resource_class == ImageResourceClass::None ||
		    (base.atomic && base.resource_class != ImageResourceClass::Storage)) {
			return SpecializationFail(fmt::format("image resource {} has an invalid class", i));
		}
		image.mip_count = ImageMipCount(base, descriptor);
		// A null T# reads zero; it keeps the dimension and cube its instructions declare.
		if (NullImageDescriptor(descriptor)) {
			image.null_fallback = !null_descriptor_supported;
			image.numeric_class = base.atomic ? Prospero::TextureNumericClass::Uint
			                                  : Prospero::TextureNumericClass::Float;
			continue;
		}
		auto descriptor_dimension = DescriptorDimension(descriptor, base.dimension);
		if (descriptor_dimension == Decoder::ImageDimension::Dim2DMsaa &&
		    image.indirect_root == ImageResource::NoIndirectImage && ReadsFirstSample(base, descriptor)) {
			descriptor_dimension = Decoder::ImageDimension::Dim2D;
		}
		if (descriptor_dimension == Decoder::ImageDimension::Unknown) {
			return SpecializationFail(fmt::format(
			    "image descriptor {} has unsupported type {}: {:08x},{:08x},{:08x},{:08x},"
			    "{:08x},{:08x},{:08x},{:08x}",
			    i, (descriptor.dwords[3] >> 28u) & 0xfu, descriptor.dwords[0], descriptor.dwords[1],
			    descriptor.dwords[2], descriptor.dwords[3], descriptor.dwords[4],
			    descriptor.dwords[5], descriptor.dwords[6], descriptor.dwords[7]));
		}
		image.dimension = descriptor_dimension;
		image.cube      = DescriptorIsCube(descriptor);
		const auto format =
		    static_cast<Prospero::BufferFormat>((descriptor.dwords[1] >> 20u) & 0x1ffu);
		if (base.atomic && !IsSupportedAtomicImageFormat(format, base.atomic64) &&
		    !DropsAtomicUpdates(base, format)) {
			return SpecializationFail(
			    fmt::format("atomic image descriptor {} uses unsupported format {}", i,
			                static_cast<uint32_t>(format)));
		}
		const bool storage      = base.resource_class == ImageResourceClass::Storage;
		image.fmask             = Prospero::IsFmaskTextureFormat(format);
		if (image.fmask) {
			if (storage || base.depth_compare ||
			    image.indirect_root != ImageResource::NoIndirectImage ||
			    std::ranges::any_of(program.info.sampled_pairs,
			                        [&](const auto& pair) { return pair.image == i; })) {
				return SpecializationFail("FMASK requires a direct image load");
			}
		}
		// See ReadsDepthBits; raw loads only, since filtering would blend the codes.
		const bool depth_bits =
		    !storage && base.unfiltered_access_only && format == Prospero::BufferFormat::k16UInt &&
		    static_cast<Prospero::TileMode>((descriptor.dwords[3] >> 20u) & 0x1fu) ==
		        Prospero::TileMode::kDepth;
		image.conversion_format = depth_bits ? format : ImageConversionFormat(format);
		// SKIP_DEGAMMA (S# bit 31) reads sRGB texels as stored.
		image.skip_degamma = Prospero::IsSrgbFormat(format) &&
		    std::ranges::any_of(program.info.sampled_pairs, [&](const auto& pair) {
			    return pair.image == base_index && pair.sampler < snapshot.samplers.size() &&
			           (snapshot.samplers[pair.sampler].dwords[0] >> 31u) != 0u;
		    });
		// shortcut: direct images only, and the shader compares the filtered texel (not PCF of four
		// texels); extend to indirect tables and gathers with weights if a title needs them.
		if (DepthCompareColorEnabled() && !storage && base.depth_compare && !base.heap && i == base_index &&
		    image.indirect_root == ImageResource::NoIndirectImage &&
		    !HasDepthView(CompareFormat(base, format))) { // the format the host view takes
			image.manual_compare = ManualCompareFunction(program, snapshot, i);
		}
		// The shader decodes direct 8 and 8_8 sRGB textures where the device has no sRGB view.
		if (!storage && !base.depth_compare && !image.skip_degamma &&
		    image.indirect_root == ImageResource::NoIndirectImage &&
		    (format == Prospero::BufferFormat::k8Srgb || format == Prospero::BufferFormat::k8_8Srgb)) {
			image.srgb_decode = format;
		}
		const auto raw_sint_format = RawSignedStorageFormat(base, format);
		const bool raw_sint_storage = raw_sint_format != Prospero::BufferFormat::kInvalid;
		if (raw_sint_storage && raw_sint_format != Prospero::BufferFormat::k32UInt)
			image.conversion_format = format;
		// An unconverted storage view applies its swizzle only to stores, which drop the channels
		// its format lacks, so a swizzle that only fills those is the identity. Indirect table
		// candidates keep theirs: a table with filtered accesses requires equal swizzles.
		const auto swizzle = DescriptorImageSwizzle(descriptor);
		if (image.conversion_format != Prospero::BufferFormat::kInvalid ||
		    (storage && (image.indirect_root != ImageResource::NoIndirectImage ||
		                 swizzle != FormatFillSwizzle(format)))) {
			image.shader_swizzle = swizzle;
		}
		// shortcut: 10_11_11 only; the other formats the host keeps swapped (5_6_5, 5_5_5_1,
		// 1_5_5_5, 4_4_4_4, 2_10_10_10) need the same once a title writes them through storage.
		image.storage_swaps_xz = storage && format == Prospero::BufferFormat::k10_11_11Float;
		image.numeric_class = Prospero::SampledTextureNumericClass(
		    depth_bits ? Prospero::BufferFormat::k16UNorm
		               : Prospero::RemapTextureFormat(CompareFormat(base, format)));
		if (!storage && format == Prospero::BufferFormat::k11_11_10UNorm) {
			if (image.indirect_root != ImageResource::NoIndirectImage) {
				return SpecializationFail("packed UNorm sampling requires a direct image");
			}
			if (std::ranges::any_of(program.info.sampled_pairs,
			                       [&](const auto& pair) { return pair.image == i; }) &&
			    !ValidatePackedUnormSampling(program, snapshot, i)) return false;
		}
		if (storage) {
			if (raw_sint_storage || base.atomic) {
				image.numeric_class = Prospero::TextureNumericClass::Uint;
			} else if (image.numeric_class == Prospero::TextureNumericClass::Sint ||
			           image.numeric_class == Prospero::TextureNumericClass::Unsupported) {
				return SpecializationFail(
				    fmt::format("storage image descriptor {} uses unsupported format {}", i,
				                static_cast<uint32_t>(format)));
			}
		} else if (image.numeric_class == Prospero::TextureNumericClass::Unsupported ||
		           (base.depth_compare &&
		            image.numeric_class != Prospero::TextureNumericClass::Float)) {
			auto message = fmt::format(
			    "sampled image descriptor {} uses unsupported format {}: root={} source={} "
			    "first_use_pc={:#x} r128={} words={:08x},{:08x},{:08x},{:08x},"
			    "{:08x},{:08x},{:08x},{:08x}",
			    i, static_cast<uint32_t>(format), base_index, base.source, base.first_use_pc,
			    base.r128, descriptor.dwords[0], descriptor.dwords[1], descriptor.dwords[2],
			    descriptor.dwords[3], descriptor.dwords[4], descriptor.dwords[5],
			    descriptor.dwords[6], descriptor.dwords[7]);
			const auto* source = Source(program, base.source);
			if (i >= program.info.images.size() && source != nullptr &&
			    source->indirect_descriptor &&
			    IsBoundedDescriptorTable(program, *source->indirect_descriptor) &&
			    specialization.images[base_index].indirect_search_iterations == 0u &&
			    !source->indirect_descriptor->pointer_table) {
				const auto& indirect = *source->indirect_descriptor;
				const size_t mapping = specialization.images[base_index].indirect_mapping_offset;
				const auto& flat = snapshot.flattened_srt;
				if (mapping < flat.size() && flat[mapping] <= flat.size() - mapping - 1u) {
					uint32_t ordinal = 0;
					for (size_t child = program.info.images.size(); child <= i; ++child)
						ordinal += specialization.images[child].indirect_root == base_index;
					uint32_t matches = 0;
					uint64_t first_offset = 0;
					for (uint32_t probe = 0; probe < flat[mapping]; ++probe) {
						if (flat[mapping + 1u + probe] != ordinal) continue;
						if (matches++ == 0u) first_offset = uint64_t {probe} * 4u;
					}
					message += fmt::format(" table_source={} ordinal={} dense_matches={} "
					                       "first_candidate_offset={:#x}",
					                       indirect.table_source, ordinal, matches, first_offset);
				}
			}
			return SpecializationFail(message);
		}
	}
	for (uint32_t root_index = 0; root_index < specialization.images.size(); root_index++) {
		auto& root = specialization.images[root_index];
		if (root.indirect_root != root_index) {
			continue;
		}
		const auto key_count = root.indirect_mapping_offset < snapshot.flattened_srt.size()
		                           ? snapshot.flattened_srt[root.indirect_mapping_offset]
		                           : 0u;
		// A heap maps its slot count and slot address; tables map each key.
		size_t mapping_words = 3u;
		if (!root.heap)
			mapping_words = 1u + size_t {key_count} * (root.indirect_search_iterations == 0u ? 1u : 2u);
		if (key_count == 0u ||
		    root.indirect_mapping_offset + mapping_words > snapshot.flattened_srt.size()) {
			return SpecializationFail("indirect image specialization has an invalid key mapping");
		}
		uint32_t exemplar       = ImageResource::NoIndirectImage;
		uint32_t resource_count = 0;
		for (uint32_t resource = 0; resource < specialization.images.size(); resource++) {
			if (specialization.images[resource].indirect_root != root_index) {
				continue;
			}
			resource_count++;
			if (exemplar == ImageResource::NoIndirectImage &&
			    !NullImageDescriptor(snapshot.images[resource])) {
				exemplar = resource;
			}
		}
		if (resource_count < 2u || exemplar == ImageResource::NoIndirectImage) {
			return SpecializationFail("indirect image specialization has no typed candidate");
		}
		const auto& image_class = specialization.images[exemplar];
		const auto& base = program.info.images[root_index];
		const bool storage_swizzle = base.unfiltered_access_only &&
		    base.resource_class == ImageResourceClass::Storage;
		const bool decodes_per_candidate =
		    base.resource_class != ImageResourceClass::Storage && !base.depth_compare;
		const auto is_2d = [](Decoder::ImageDimension dimension) {
			return dimension == Decoder::ImageDimension::Dim2D ||
			       dimension == Decoder::ImageDimension::Dim2DArray;
		};
		const auto is_1d_or_2d = [](Decoder::ImageDimension dimension) {
			return dimension == Decoder::ImageDimension::Dim1D ||
			       dimension == Decoder::ImageDimension::Dim2D;
		};
		// The descriptor's type selects the address layout. A 2D or 3D candidate reads the leading
		// coordinates of an equal or larger dimension, but an array with more than one slice reads
		// the next as its slice. Derivative, LOD, clamp and mip operands shift with the dimension.
		const auto leading = [&](Decoder::ImageDimension dimension, const DescriptorValue& value) {
			const bool sliced =
			    static_cast<Prospero::ImageType>((value.dwords[3] >> 28u) & 0xfu) ==
			        Prospero::ImageType::kColor2DArray &&
			    (value.dwords[4] & 0x1fffu) != ((value.dwords[4] >> 16u) & 0x1fffu);
			return !sliced &&
			       (dimension == Decoder::ImageDimension::Dim2D || dimension == base.dimension);
		};
		const bool leading_coordinates = (base.dimension == Decoder::ImageDimension::Dim2D ||
		                                  base.dimension == Decoder::ImageDimension::Dim3D) &&
		    leading(image_class.dimension, snapshot.images[exemplar]) &&
		    std::ranges::none_of(program.memory_info, [&](const MemoryInfo& memory) {
			    return memory.kind == ResourceKind::Image && memory.resource == root_index &&
			           (memory.image_has_mip || (memory.image_sample_flags &
			               (Decoder::ImageSampleFlagLod | Decoder::ImageSampleFlagDerivative |
			                Decoder::ImageSampleFlagLodClamp)) != 0u);
		    });
		for (uint32_t candidate = 0; candidate < specialization.images.size(); candidate++) {
			auto& image = specialization.images[candidate];
			if (image.indirect_root != root_index) {
				continue;
			}
			if (NullImageDescriptor(snapshot.images[candidate])) {
				image.numeric_class     = image_class.numeric_class;
				image.dimension         = image_class.dimension;
				image.mip_count         = image_class.mip_count;
				image.conversion_format = image_class.conversion_format;
				image.shader_swizzle    = image_class.shader_swizzle;
				image.storage_swaps_xz  = image_class.storage_swaps_xz;
				image.cube              = image_class.cube;
			}
			const bool same_coordinates = image.dimension == image_class.dimension &&
			                              image.cube == image_class.cube;
			const bool unfiltered_coordinates = base.unfiltered_access_only &&
			    base.dimension == Decoder::ImageDimension::Dim2D &&
			    !image.cube && !image_class.cube && is_1d_or_2d(image.dimension) &&
			    is_1d_or_2d(image_class.dimension);
			const bool prefix_coordinates =
			    leading_coordinates && leading(image.dimension, snapshot.images[candidate]);
			if ((!same_coordinates && !(is_2d(image.dimension) && is_2d(image_class.dimension)) &&
			     !unfiltered_coordinates && !prefix_coordinates) ||
			    (!decodes_per_candidate &&
			     (image.conversion_format != image_class.conversion_format ||
			      image.storage_swaps_xz != image_class.storage_swaps_xz ||
			      (!storage_swizzle && image.shader_swizzle != image_class.shader_swizzle)))) {
				return SpecializationFail(
				    fmt::format("indirect image table at pc 0x{:08x} has incompatible candidates",
				                program.info.images[root_index].first_use_pc));
			}
		}
	}
	// Without VK_EXT_image_view_min_lod, a sampled image's minimum LOD becomes a shader clamp.
	if (emulate_image_min_lod) {
		for (uint32_t i = 0; i < specialization.images.size(); i++) {
			const auto& value = snapshot.images[i];
			if (NullImageDescriptor(value)) continue;
			ShaderTextureResource texture {};
			std::copy_n(value.dwords.begin(), 8, texture.fields);
			const auto base_lod = texture.BaseLevel() * 256u;
			// Past the last level, the minimum LOD selects the last level.
			const auto min_lod = std::min<uint32_t>(texture.MinLod(), texture.LastLevel() * 256u);
			if (min_lod <= base_lod) continue;
			auto& image = specialization.images[i];
			const auto base_index = i < program.info.images.size() ? i : image.indirect_root;
			// Dynamic per-mip views already apply the descriptor minimum in the existing shader path.
			if (program.info.images[base_index].mip_mode == ImageMipMode::Dynamic) continue;
			if (image.indirect_root != ImageResource::NoIndirectImage ||
			    i >= program.info.images.size() ||
			    program.info.images[i].resource_class != ImageResourceClass::Sampled ||
			    image.conversion_format != Prospero::BufferFormat::kInvalid || image.fmask ||
			    !program.info.images[i].min_lod_sampler_exact || texture.CornerSample()) {
				return SpecializationFail(
				    fmt::format("image {} cannot emulate its minimum LOD", i));
			}
			const auto relative_lod = min_lod - base_lod;
			// Shift the view base to preserve the historical biased minimum-LOD path.
			const auto level = relative_lod / 256u;
			bool biased_aniso = false;
			bool shift_safe = program.stage == ShaderType::Pixel && program.info.images[i].implicit_only && image.dimension == Decoder::ImageDimension::Dim2D && !image.cube && level != 0u && relative_lod % 256u == 0u;
			for (const auto& pair: program.info.sampled_pairs) {
				if (pair.image != i) continue;
				if (pair.sampler >= snapshot.samplers.size() || specialization.samplers[pair.sampler].indirect_root != SamplerResource::NoIndirectSampler) {
					shift_safe = false;
					continue;
				}
				ShaderSamplerResource sampler {};
				std::copy_n(snapshot.samplers[pair.sampler].dwords.begin(), 4, sampler.fields);
				const int32_t bias = (static_cast<int32_t>(sampler.LodBias()) ^ 0x2000) - 0x2000;
				biased_aniso = biased_aniso || (sampler.XyMinFilter() >= 2u && sampler.MaxAnisoRatio() != 0u && sampler.LodBias() != 0u);
				shift_safe = shift_safe && !sampler.ForceUnormCoords() && sampler.XyMagFilter() == sampler.XyMinFilter() && sampler.LodBiasSec() == 0u && bias >= -512 && bias <= 512 && sampler.MipFilter() != 0u && sampler.MipFilter() <= 2u && sampler.MinLod() == 0u && sampler.MaxLod() >= (texture.LastLevel() - texture.BaseLevel()) * 256u;
			}
			const auto halves = [&](uint32_t size) {
				const auto base_size = size >> texture.BaseLevel();
				return base_size >= (1u << level) && (base_size & ((1u << level) - 1u)) == 0u;
			};
			if (biased_aniso && shift_safe && halves(texture.Width5() + 1u) && halves(texture.Height5() + 1u)) {
				image.view_min_level = level;
				continue;
			}
			bool       mipmapped    = false;
			bool       unmipmapped  = false;
			bool       anisotropic = false;
			for (const auto& pair: program.info.sampled_pairs) {
				if (pair.image != i) continue;
				if (pair.sampler >= snapshot.samplers.size() ||
				    specialization.samplers[pair.sampler].indirect_root != SamplerResource::NoIndirectSampler) {
					return SpecializationFail("minimum LOD sample has no sampler");
				}
				ShaderSamplerResource sampler {};
				std::copy_n(snapshot.samplers[pair.sampler].dwords.begin(), 4, sampler.fields);
				const bool aniso = sampler.XyMinFilter() >= 2u && sampler.MaxAnisoRatio() != 0u;
				const bool aniso_min_lod = aniso && program.stage == ShaderType::Pixel && program.info.images[i].implicit_only &&
				    program.info.images[i].mip_mode != ImageMipMode::Dynamic && sampler.LodBias() == 0u && sampler.LodBiasSec() == 0u;
				anisotropic = anisotropic || aniso;
				if (sampler.ForceUnormCoords() || sampler.XyMagFilter() != sampler.XyMinFilter() ||
				    (aniso && !aniso_min_lod) || sampler.MipFilter() > 2u ||
				    (sampler.MipFilter() != 0u && sampler.MinLod() > sampler.MaxLod())) {
					return SpecializationFail(fmt::format("image {} minimum LOD has unsupported sampler {} state (unorm={} mag={} min={} aniso={} mip={} min_lod={} max_lod={})", i, pair.sampler, sampler.ForceUnormCoords(), sampler.XyMagFilter(), sampler.XyMinFilter(), sampler.MaxAnisoRatio(), sampler.MipFilter(), sampler.MinLod(), sampler.MaxLod()));
				}
				(sampler.MipFilter() == static_cast<uint8_t>(Prospero::SamplerMipFilter::kNone)
				     ? unmipmapped
				     : mipmapped) = true;
			}
			if (unmipmapped) {
				// A170 keeps the original view; mixed samplers would shift its anisotropic footprint.
				if (anisotropic) return SpecializationFail(fmt::format("image {} minimum LOD cannot shift an anisotropic sampler view", i));
				if (mipmapped && relative_lod % 256u != 0u) {
					return SpecializationFail(
					    fmt::format("image {} mixes mipmapped and unmipmapped samplers at "
					                "fractional minimum LOD {}",
					                i, relative_lod));
				}
				// Unmipmapped sampling selects floor(MIN_LOD); mixed samplers require an integral view shift.
				image.view_min_level = relative_lod / 256u;
				continue;
			}
			image.sample_min_lod = relative_lod;
			for (const auto& pair: program.info.sampled_pairs) {
				if (pair.image != i) continue;
				ShaderSamplerResource sampler {};
				std::copy_n(snapshot.samplers[pair.sampler].dwords.begin(), 4, sampler.fields);
				const bool aniso = sampler.XyMinFilter() >= 2u && sampler.MaxAnisoRatio() != 0u;
				// A170 joins an unbiased implicit MinLod operand and the sampler minimum in one max().
				const bool aniso_min_lod = aniso && program.stage == ShaderType::Pixel && program.info.images[i].implicit_only &&
				    program.info.images[i].mip_mode != ImageMipMode::Dynamic && sampler.LodBias() == 0u && sampler.LodBiasSec() == 0u;
				if (sampler.ForceUnormCoords() || sampler.XyMagFilter() != sampler.XyMinFilter() ||
				    (aniso && !aniso_min_lod) ||
				    sampler.MipFilter() ==
				        static_cast<uint8_t>(Prospero::SamplerMipFilter::kNone) ||
				    sampler.MaxLod() < image.sample_min_lod) {
					return SpecializationFail(fmt::format(
					    "image {} minimum LOD {} cannot be moved before sampler {} "
					    "clamp/filter selection (unorm={} mag={} min={} aniso={} mip={} "
					    "max_lod={})",
					    i, image.sample_min_lod, pair.sampler, sampler.ForceUnormCoords(),
					    sampler.XyMagFilter(), sampler.XyMinFilter(), sampler.MaxAnisoRatio(),
					    sampler.MipFilter(), sampler.MaxLod()));
				}
			}
		}
	}
	CompactImages(snapshot.images, [&](size_t index) { return !specialization.images[index].fmask; });
	return true;
}

bool BuildSamplerPlan(const ShaderInfo& base, SamplerPlan& plan) {
	plan.mapping.resize(base.samplers.size());
	plan.bindings.resize(base.samplers.size());
	std::vector<uint8_t> usage(base.samplers.size());
	for (const auto& pair: base.sampled_pairs) {
		if (pair.image >= base.images.size() || pair.sampler >= base.samplers.size()) {
			return false;
		}
		usage[pair.sampler] |= 1u << static_cast<uint32_t>(ClassifySampler(base.images, base.images[pair.image]));
		for (const auto candidate: base.images[pair.image].indirect_resources) {
			if (candidate >= base.images.size()) return false;
			usage[pair.sampler] |= 1u << static_cast<uint32_t>(ClassifySampler(base.images, base.images[candidate]));
		}
		for (const auto candidate: base.samplers[pair.sampler].indirect_resources) {
			if (candidate >= base.samplers.size()) return false;
			usage[candidate] |= usage[pair.sampler];
		}
	}
	for (uint32_t index = 0; index < base.samplers.size(); index++) {
		auto& mapping = plan.mapping[index];
		mapping.fill(UINT32_MAX);
		const auto classes = usage[index] == 0u ? 1u : usage[index];
		bool       first   = true;
		for (uint32_t type = 0; type < mapping.size(); type++) {
			if ((classes & (1u << type)) == 0u) continue;
			const auto target = first ? index : static_cast<uint32_t>(plan.bindings.size());
			if (!first) plan.bindings.emplace_back();
			mapping[type]         = target;
			plan.bindings[target] = {index, static_cast<SamplerClass>(type)};
			first                = false;
		}
	}
	return true;
}

template <typename Predicate>
static std::vector<ResourceBlock> ResourceControlFlow(const Program& program, const Predicate& predicate) {
	// Address writes can change the values control flow reads.
	if (program.has_address_writes) {
		return {};
	}
	std::unordered_map<const Block*, uint32_t> indices;
	for (uint32_t i = 0; i < program.blocks.size(); i++) {
		if (!indices.emplace(program.blocks[i], i).second) {
			return {};
		}
	}
	std::vector<ResourceBlock> blocks(program.blocks.size());
	for (uint32_t i = 0; i < blocks.size(); i++) {
		auto&                 block      = blocks[i];
		const auto&             info       = *program.blocks[i];
		const auto&           terminator = info.terminator;
		const std::array        targets {terminator.true_block, terminator.false_block};
		std::span<Block* const> successors;
		switch (terminator.kind) {
			case CFG::TerminatorKind::Branch: successors = std::span(targets).first(1); break;
			case CFG::TerminatorKind::ConditionalBranch:
				successors      = targets;
				block.condition = info.Condition();
				break;
			case CFG::TerminatorKind::IndirectBranch: successors = info.ImmSuccessors(); break;
			case CFG::TerminatorKind::Return: break;
			default: return {};
		}
		for (const auto successor: successors) {
			const auto found = indices.find(successor);
			if (found == indices.end()) {
				return {};
			}
			block.successors.push_back(found->second);
		}
		for (const auto& inst: *program.blocks[i]) {
			const auto op     = inst.GetOpcode();
			if (op == ValueOpcode::ReadConst) {
				block.srt_reads.push_back(inst.Arg(1).Resolve().U32());
				continue;
			}
			const auto buffer = BufferAccessOf(op);
			const auto image  = ImageOpcodeInfoOf(op);
			if (buffer == BufferAccess::None && image.access == ImageAccess::None) {
				continue;
			}
			const auto& memory = program.memory_info.at(inst.Flags<MemoryFlags>().index);
			if (memory.planning_only || memory.kind == ResourceKind::IndirectBuffer) {
				continue;
			}
			if (buffer != BufferAccess::None) {
				block.sources.push_back(program.info.buffers.at(memory.resource).source);
			} else {
				block.sources.push_back(program.info.images.at(memory.resource).source);
				block.images.push_back(memory.resource);
				if (image.needs_sampler) {
					block.sources.push_back(program.info.samplers.at(memory.sampler).source);
				}
			}
		}
		for (auto* list: {&block.sources, &block.images}) {
			std::ranges::sort(*list);
			list->erase(std::unique(list->begin(), list->end()), list->end());
		}
	}
	// A condition whose successors reach no resources cannot change the active set; following
	// both edges is exact for it, and it must not capture scalar reads (e.g. assert traps).
	std::vector<uint8_t> reaches_resources(blocks.size());
	for (bool changed = true; changed;) {
		changed = false;
		for (uint32_t i = 0; i < blocks.size(); i++) {
			if (reaches_resources[i]) continue;
			const auto& block = blocks[i];
			if (!block.sources.empty() || !block.srt_reads.empty() ||
			    std::ranges::any_of(block.successors,
			                        [&](uint32_t successor) { return reaches_resources[successor] != 0; })) {
				reaches_resources[i] = 1;
				changed              = true;
			}
		}
	}
	for (auto& block: blocks) {
		const bool relevant = std::ranges::any_of(
		    block.successors, [&](uint32_t successor) { return reaches_resources[successor] != 0; });
		block.condition = relevant ? predicate(block.condition) : Value {};
	}
	if (std::ranges::none_of(
	        blocks, [](const ResourceBlock& block) { return !block.condition.IsEmpty(); })) {
		return {};
	}
	return blocks;
}

// ResolveComputeBufferFill proves complete workgroups and matching requested extents, so every
// dispatch-bound predicate accepted here is true for every invocation covered by the fill.
static bool IsFullDispatchPredicate(Value value, uint32_t depth = 0) {
	value = value.Resolve();
	if (value == Value(true)) return true;
	const auto* inst = value.TryInstruction();
	if (inst == nullptr || depth > 32) return false;
	if (inst->GetOpcode() == ValueOpcode::LogicalAnd) {
		return IsFullDispatchPredicate(inst->Arg(0), depth + 1) &&
		       IsFullDispatchPredicate(inst->Arg(1), depth + 1);
	}
	if (inst->GetOpcode() != ValueOpcode::ULessThan32) return false;
	const auto* global = inst->Arg(0).Resolve().TryInstruction();
	const auto* extent = inst->Arg(1).Resolve().TryInstruction();
	if (global == nullptr || global->GetOpcode() != ValueOpcode::GetBuiltin ||
	    global->Arg(0).Resolve() != Value(static_cast<uint32_t>(StageInputKind::GlobalInvocationId)) ||
	    extent == nullptr || extent->GetOpcode() != ValueOpcode::GetDispatchThreadExtent)
		return false;
	const auto axis = global->Arg(1).Resolve();
	return axis.IsImmediate() && axis.U32() < 3 && extent->Arg(0).Resolve() == axis;
}

static std::optional<std::array<uint64_t, 3>> FillIndex(Value value, uint32_t axis, Value guard) {
	return AffineIndex<3>(value, [&](Value at) { return ResolveActiveU32(at, guard); },
	    [&](Value at) -> std::optional<size_t> {
		    const auto* inst = at.TryInstruction();
		    if (inst == nullptr || inst->GetOpcode() != ValueOpcode::GetBuiltin ||
		        inst->Arg(1) != Value(axis)) return {};
		    if (inst->Arg(0) == Value(static_cast<uint32_t>(StageInputKind::LocalInvocationId))) return 1u;
		    if (inst->Arg(0) == Value(static_cast<uint32_t>(StageInputKind::WorkgroupId))) return 2u;
		    return {};
	    });
}

// Largest value an unsigned selector can take, when the expression bounds it.
static std::optional<uint32_t> SelectorUpperBound(Value value, uint32_t depth = 0) {
	value = value.Resolve();
	if (value.IsImmediate()) {
		return value.GetType() == Type::U32 ? std::optional(value.U32()) : std::nullopt;
	}
	const auto* inst = value.TryInstruction();
	if (inst == nullptr || depth > 16) return {};
	switch (inst->GetOpcode()) {
		case ValueOpcode::BitwiseAnd32: {
			const auto left  = SelectorUpperBound(inst->Arg(0), depth + 1);
			const auto right = SelectorUpperBound(inst->Arg(1), depth + 1);
			if (left && right) return std::min(*left, *right);
			return left ? left : right;
		}
		case ValueOpcode::ReadFirstLane: return SelectorUpperBound(inst->Arg(0), depth + 1);
		case ValueOpcode::SelectU32: {
			const auto left  = SelectorUpperBound(inst->Arg(1), depth + 1);
			const auto right = SelectorUpperBound(inst->Arg(2), depth + 1);
			if (!left || !right) return {};
			return std::max(*left, *right);
		}
		default: return {};
	}
}

// Collects a superset of the values a store can write. Selects are followed on both sides except
// equality tests against constants their selector cannot reach (dynamic register indexing), and
// Phis contribute every incoming value. Fails when the set outgrows the plan capacity.
static bool CollectStoredValues(Value value, std::unordered_set<const Inst*>& visited,
                                std::vector<Value>& leaves, uint32_t depth = 0) {
	value = value.Resolve();
	const auto* inst = value.TryInstruction();
	if (depth > 64) return false;
	if (inst != nullptr && (inst->GetOpcode() == ValueOpcode::SelectU32 ||
	                        inst->GetOpcode() == ValueOpcode::Phi)) {
		if (!visited.insert(inst).second) return true;
		if (inst->GetOpcode() == ValueOpcode::Phi) {
			for (size_t i = 0; i < inst->NumArgs(); ++i) {
				if (!CollectStoredValues(inst->Arg(i), visited, leaves, depth + 1)) return false;
			}
			return true;
		}
		const auto* test = inst->Arg(0).Resolve().TryInstruction();
		if (test != nullptr && test->GetOpcode() == ValueOpcode::IEqual32) {
			for (uint32_t side = 0; side < 2; ++side) {
				const auto constant = test->Arg(side).Resolve();
				const auto bound    = SelectorUpperBound(test->Arg(1 - side));
				if (constant.IsImmediate() && bound && constant.U32() > *bound) {
					return CollectStoredValues(inst->Arg(2), visited, leaves, depth + 1);
				}
			}
		}
		// The V_MOVRELS multiplexer tests selector bits and guards the range with selector < count:
		// a bit above the selector's bound is never set, and a count above it always passes.
		if (test != nullptr && test->GetOpcode() == ValueOpcode::INotEqual32 &&
		    test->Arg(1).Resolve() == Value(0u)) {
			const auto* bits = test->Arg(0).Resolve().TryInstruction();
			const auto  mask = bits != nullptr && bits->GetOpcode() == ValueOpcode::BitwiseAnd32
			                       ? bits->Arg(1).Resolve() : Value {};
			const auto  bound = bits != nullptr && !mask.IsEmpty() && mask.IsImmediate()
			                        ? SelectorUpperBound(bits->Arg(0)) : std::nullopt;
			if (bound && *bound < 0x80000000u &&
			    (mask.U32() & (std::bit_ceil(*bound + 1u) - 1u)) == 0u) {
				return CollectStoredValues(inst->Arg(2), visited, leaves, depth + 1);
			}
		}
		if (test != nullptr && test->GetOpcode() == ValueOpcode::ULessThan32) {
			const auto count = test->Arg(1).Resolve();
			const auto bound = SelectorUpperBound(test->Arg(0));
			if (count.IsImmediate() && bound && *bound < count.U32()) {
				return CollectStoredValues(inst->Arg(1), visited, leaves, depth + 1);
			}
			// The V_MOVRELS binary search takes its upper half when first - 1 < selector: never
			// when the selector's bound is at most first - 1.
			const auto first_minus_one = test->Arg(0).Resolve();
			const auto selector_bound  = SelectorUpperBound(test->Arg(1));
			if (first_minus_one.IsImmediate() && first_minus_one.GetType() == Type::U32 &&
			    selector_bound && *selector_bound <= first_minus_one.U32()) {
				return CollectStoredValues(inst->Arg(2), visited, leaves, depth + 1);
			}
		}
		return CollectStoredValues(inst->Arg(1), visited, leaves, depth + 1) &&
		       CollectStoredValues(inst->Arg(2), visited, leaves, depth + 1);
	}
	if (std::ranges::find(leaves, value) == leaves.end()) leaves.push_back(value);
	return leaves.size() <= std::tuple_size_v<decltype(UniformFillPlan::values)>;
}

// True when the branch condition is "some lane has guard set", so the not-taken side is a skip
// over a region in which no lane is active.
static bool IsAnyLaneCondition(Value condition, Value& guard) {
	condition        = condition.Resolve();
	const auto* inst = condition.TryInstruction();
	if (inst == nullptr) return false;
	if (inst->GetOpcode() == ValueOpcode::ConditionRef &&
	    inst->Flags<CFG::BranchCondition>() == CFG::BranchCondition::ExecNonZero) {
		guard = inst->Arg(0).Resolve();
		return true;
	}
	if (inst->GetOpcode() != ValueOpcode::LogicalNot) return false;
	const auto* ref = inst->Arg(0).Resolve().TryInstruction();
	if (ref == nullptr || ref->GetOpcode() != ValueOpcode::ConditionRef ||
	    ref->Flags<CFG::BranchCondition>() != CFG::BranchCondition::ExecZero)
		return false;
	const auto* negated = ref->Arg(0).Resolve().TryInstruction();
	if (negated == nullptr || negated->GetOpcode() != ValueOpcode::LogicalNot) return false;
	guard = negated->Arg(0).Resolve();
	return true;
}

static UniformFillPlan AnalyzeUniformFill(const Program& program) {
	if (program.stage != ShaderType::Compute || program.blocks.empty() ||
	    !program.info.samplers.empty()) {
		return {};
	}
	std::unordered_set<const Block*> visited;
	const auto*                      block = program.blocks.front();
	const Inst*                      store = nullptr;
	// Guards of wave-level skips, taken only when no lane has the guard set; the store must use
	// the same guard.
	std::vector<Value> skip_guards;
	for (;;) {
		if (block == nullptr || !visited.insert(block).second) return {};
		for (const auto& inst: *block) {
			if (AddressOpcodeInfoOf(inst.GetOpcode()).access != AddressAccess::None) return {};
			if (!inst.MayHaveSideEffects()) continue;
			// Condition references only keep branch conditions alive.
			if (inst.GetOpcode() == ValueOpcode::Reference) continue;
			if (store != nullptr || (BufferAccessOf(inst.GetOpcode()) != BufferAccess::Write &&
			                         inst.GetOpcode() != ValueOpcode::ImageWrite))
				return {};
			store = &inst;
		}
		const auto& term = block->terminator;
		if (term.kind == CFG::TerminatorKind::Return) break;
		if (term.kind == CFG::TerminatorKind::Branch) {
			block = term.true_block;
			continue;
		}
		if (term.kind != CFG::TerminatorKind::ConditionalBranch) return {};
		// A loop latch: its body was walked already and holds no store (a store repeated in a
		// loop would write the same address with values of the same collected set).
		if (term.true_block != nullptr && visited.contains(term.true_block) &&
		    term.false_block != nullptr && !visited.contains(term.false_block)) {
			block = term.false_block;
			continue;
		}
		// A forward skip to the merge block, taken when no lane would store.
		Value guard;
		if (store != nullptr || term.false_block == nullptr ||
		    term.false_block != term.merge_block || !IsAnyLaneCondition(block->Condition(), guard))
			return {};
		skip_guards.push_back(guard);
		block = term.true_block;
	}
	if (store == nullptr || visited.size() != program.blocks.size()) return {};
	for (const auto& buffer: program.info.buffers) {
		if (buffer.read && (!buffer.scalar || buffer.written)) return {};
	}
	const auto& memory = program.memory_info.at(store->Flags<MemoryFlags>().index);
	UniformFillPlan result;
	result.fill.resource = memory.resource;
	Value data;
	Value guard(true);
	if (store->GetOpcode() == ValueOpcode::ImageWrite) {
		if (program.info.images.size() != 1 || memory.dmask != 1 || memory.data_bits != 32 ||
		    memory.image_has_mip || memory.image_sample_flags != 0 || memory.image_r128 ||
		    memory.image_dimension != Decoder::ImageDimension::Dim2DArray ||
		    store->Arg(3).Resolve() != Value(true)) return {};
		const auto& image = program.info.images[memory.resource];
		if (image.read || image.atomic || image.mip_mode != ImageMipMode::None) return {};
		const auto* address = store->Arg(1).ResolveInstruction();
		if (address == nullptr || address->GetOpcode() != ValueOpcode::MakeImageAddress) return {};
		for (uint32_t axis = 0; axis < 3; ++axis) {
			const auto index = FillIndex(address->Arg(axis), axis, guard);
			if (!index || (*index)[0] != 0) return {};
			if (axis < 2) {
				if ((*index)[1] != 1 || (*index)[2] == 0) return {};
			} else if ((*index)[1] != 0 || (*index)[2] != 1) {
				return {};
			}
			result.fill.group_stride[axis] = static_cast<uint32_t>((*index)[2]);
		}
		const auto* values = store->Arg(2).ResolveInstruction();
		if (values == nullptr || values->GetOpcode() != ValueOpcode::CompositeConstructU32x4)
			return {};
		result.fill.kind  = UniformFillKind::Image;
		result.fill.words = 1;
		data = values->Arg(0);
		if (!skip_guards.empty()) return {};
	} else {
		if (!program.info.images.empty()) return {};
		const auto           op = store->GetOpcode();
		constexpr std::array stores {ValueOpcode::StoreBufferU32, ValueOpcode::StoreBufferU32x2,
		                             ValueOpcode::StoreBufferU32x3, ValueOpcode::StoreBufferU32x4};
		const auto           store_op = std::ranges::find(stores, op);
		if (store_op == stores.end() || store->Arg(2).Resolve() != Value(0u) ||
		    store->Arg(3).Resolve() != Value(0u))
			return {};
		guard = store->Arg(5).Resolve();
		if (!IsFullDispatchPredicate(guard)) {
			// The store is bounded by its own element index: index < count, a runtime value.
			const auto* compare = guard.TryInstruction();
			if (compare == nullptr) return {};
			Value index;
			Value count;
			if (compare->GetOpcode() == ValueOpcode::ULessThan32) {
				index = compare->Arg(0).Resolve();
				count = compare->Arg(1).Resolve();
			} else if (compare->GetOpcode() == ValueOpcode::UGreaterThan32) {
				index = compare->Arg(1).Resolve();
				count = compare->Arg(0).Resolve();
			} else {
				return {};
			}
			if (index != store->Arg(1).Resolve() || count.GetType() != Type::U32 ||
			    !ValidateRuntimeValue(program, count, RuntimeValueType::Integer))
				return {};
			result.element_count = count;
		}
		if (!memory.formatted || memory.typed || !memory.idxen || memory.offen || memory.offset != 0 ||
		    memory.data_bits != 32 ||
		    memory.data_dwords != static_cast<uint32_t>(store_op - stores.begin() + 1))
			return {};
		const auto address = FillIndex(store->Arg(1), 0, guard);
		if (!address || (*address)[0] != 0 || (*address)[1] != 1 || (*address)[2] == 0) return {};
		result.fill.kind = UniformFillKind::Buffer;
		result.fill.group_stride[0] = static_cast<uint32_t>((*address)[2]);
		result.fill.words = memory.data_dwords;
		data = store->Arg(4);
	}
	for (const auto& skip: skip_guards) {
		if (skip != guard) return {};
	}
	data = ResolveActiveU32(data, guard);
	const auto*          vector = data.TryInstruction();
	constexpr std::array composites {ValueOpcode::CompositeConstructU32x2,
	                                 ValueOpcode::CompositeConstructU32x3,
	                                 ValueOpcode::CompositeConstructU32x4};
	if (result.fill.words > 1 &&
	    (vector == nullptr || vector->GetOpcode() != composites[result.fill.words - 2]))
		return {};
	std::unordered_set<const Inst*> visited_values;
	std::vector<Value>              leaves;
	for (uint32_t i = 0; i < result.fill.words; ++i) {
		const auto word = ResolveActiveU32(result.fill.words == 1 ? data : vector->Arg(i), guard);
		if (word.IsEmpty() || !CollectStoredValues(word, visited_values, leaves)) return {};
	}
	for (const auto& word: leaves) {
		if (word.GetType() != Type::U32 ||
		    !ValidateRuntimeValue(program, word, RuntimeValueType::Integer))
			return {};
		result.values[result.value_count++] = word;
	}
	return result;
}

// State an extracted or loaded plan derives from its fields: one key set per selector group, which
// extraction numbers densely in order of first use (false when they are not), and the walker.
static bool DerivePlanState(ResourcePlan& plan) {
	for (const auto group: plan.selector_groups) {
		if (group == plan.selector_keys.size()) plan.selector_keys.emplace_back();
		if (group != UINT32_MAX && group >= plan.selector_keys.size()) return false;
	}
	if (plan.srt_plan_complete && plan.resource_tracking_complete) CompileSrtWalker(plan);
	return true;
}

ResourcePlan ExtractResourcePlan(const Program& program) {
	ResourcePlan plan;
	plan.stage                      = program.stage;
	plan.shader_hash                = program.shader_hash;
	plan.user_data_base             = program.user_data_base;
	plan.user_data_count            = program.user_data_count;
	plan.info                       = program.info;
	plan.memory_info                = program.memory_info;
	plan.source_reads               = program.source_reads;
	plan.srt_plan_complete          = program.srt_plan_complete;
	plan.resource_tracking_complete = program.resource_tracking_complete;

	std::unordered_map<const Inst*, Inst*> cloned;
	std::unordered_map<const Inst*, Value> forwarded; // The clone of an operation that has none.
	std::function<Value(Value)>            Clone = [&](Value value) -> Value {
		value              = value.Resolve();
		const auto* source = value.TryInstruction();
		if (source == nullptr) {
			return value;
		}
		if (source->GetOpcode() == ValueOpcode::ReadConst) {
			const auto slot = source->Arg(1).Resolve();
			EXIT_IF(!slot.IsImmediate() || slot.GetType() != Type::U32 ||
			        slot.U32() >= program.srt_reads.size());
			return Clone(program.srt_reads[slot.U32()].value);
		}
		if (const auto found = cloned.find(source); found != cloned.end()) {
			return Value(found->second);
		}
		if (const auto found = forwarded.find(source); found != forwarded.end()) {
			return found->second;
		}
		if (source->GetOpcode() == ValueOpcode::ReadFirstLane &&
		    ValidateRuntimeValue(program, source->Arg(0))) {
			// Uniform values need no new EXEC context; preserve their shared evaluation memo.
			return forwarded[source] = Clone(source->Arg(0));
		}
		if (source->GetOpcode() == ValueOpcode::Phi) {
			const auto invariant = ResolveInvariantPhi(program, value);
			if (!invariant.IsEmpty() && invariant != value) {
				return forwarded[source] = Clone(invariant);
			}
		}
		if (source->GetOpcode() == ValueOpcode::LoadBufferU32) plan.capture_specialization_reads = true;
		auto& target =
		    plan.value_storage.emplace_back(source->GetOpcode(), source->Flags<uint64_t>());
		if (source->GetOpcode() == ValueOpcode::LoadAddressU32 ||
		    source->GetOpcode() == ValueOpcode::ReadConstBuffer ||
		    source->GetOpcode() == ValueOpcode::LoadBufferU32) {
			target.SetFlags(MemoryFlags {.index = source->Flags<MemoryFlags>().index});
		}
		cloned.emplace(source, &target);
		if (source->GetOpcode() == ValueOpcode::Phi) {
			for (size_t index = 0; index < source->NumArgs(); index++) {
				target.AddPhiOperand(nullptr, Clone(source->Arg(index)));
			}
		} else {
			for (size_t index = 0; index < source->NumArgs(); index++) {
				target.SetArg(index, Clone(source->Arg(index)));
			}
		}
		return Value(&target);
	};

	bool capture_indirect_reads = false;
	plan.descriptor_sources.reserve(program.descriptor_sources.size());
	for (const auto& source: program.descriptor_sources) {
		auto& target          = plan.descriptor_sources.emplace_back();
		target.dword_count    = source.dword_count;
		target.indirect_descriptor = source.indirect_descriptor;
		if (target.indirect_descriptor.has_value()) {
			capture_indirect_reads = true;
			target.indirect_descriptor->key_count = Clone(target.indirect_descriptor->key_count);
			target.indirect_descriptor->selector_first =
			    Clone(target.indirect_descriptor->selector_first);
			target.indirect_descriptor->selector_mask =
			    Clone(target.indirect_descriptor->selector_mask);
		}
		for (uint32_t dword = 0; dword < source.dword_count; dword++) {
			target.dwords[dword] = Clone(source.dwords[dword]);
		}
	}
	// Destination tables share keys when their complete selector domains agree.
	// Resolve those domains lazily at dispatch time, without repeated guest reads.
	std::vector<uint32_t> group_sources; // The first source of each group.
	plan.selector_groups.resize(plan.descriptor_sources.size(), UINT32_MAX);
	for (uint32_t source = 0; source < plan.descriptor_sources.size(); ++source) {
		const auto& descriptor = program.descriptor_sources[source].indirect_descriptor;
		if (!descriptor || !descriptor->selector || descriptor->chain) continue;
		const auto& a = *descriptor;
		uint32_t group = 0;
		for (; group < group_sources.size(); ++group) {
			const auto& b = *program.descriptor_sources[group_sources[group]].indirect_descriptor;
			if (EquivalentSelectorDomain(program, a, b)) break;
		}
		if (group == group_sources.size()) group_sources.push_back(source);
		plan.selector_groups[source] = group;
	}
	plan.srt_reads.reserve(program.srt_reads.size());
	for (const auto& read: program.srt_reads) {
		plan.srt_reads.push_back({Clone(read.value), read.flat_offset});
	}
	// Retain integer control expressions with opaque varying leaves. Their identities
	// matter when an EXEC factor also guards a selected value; never clone float work.
	bool capture_control_reads = false;
	bool uniform_control = false;
	const auto control_value_count = plan.value_storage.size();
	struct ControlValue {
		Value value;
		bool complete = false;
	};
	std::unordered_map<const Inst*, ControlValue> predicates;

	const auto reads_written_buffer = [&](Value value) {
		std::vector<Value>              pending {value};
		std::unordered_set<const Inst*> visited;
		while (!pending.empty()) {
			const auto* inst = pending.back().Resolve().TryInstruction();
			pending.pop_back();
			if (inst == nullptr || !visited.insert(inst).second) continue;
			if (inst->GetOpcode() == ValueOpcode::LoadBufferU32) {
				const auto& memory = program.memory_info.at(inst->Flags<MemoryFlags>().index);
				// Planning-only memory keeps its SGPR quad index in `resource`, not a buffer index.
				if (memory.kind == ResourceKind::Buffer && !memory.planning_only &&
				    memory.resource < program.info.buffers.size() &&
				    program.info.buffers[memory.resource].written)
					return true;
			}
			for (size_t index = 0; index < inst->NumArgs(); ++index)
				pending.push_back(inst->Arg(index));
		}
		return false;
	};
	std::unordered_map<const Block*, uint32_t> block_indices;
	for (uint32_t index = 0; index < program.blocks.size(); ++index) {
		block_indices.emplace(program.blocks[index], index);
	}
	std::function<Value(Value)> ClonePredicate = [&](Value value) -> Value {
		value = value.Resolve();
		if (value.IsEmpty()) return {};
		const auto* inst = value.TryInstruction();
		if (inst == nullptr) {
			uniform_control |= value.GetType() == Type::U1;
			return ValidateRuntimeValue(program, value, RuntimeValueType::Integer) ? value : Value {};
		}
		const auto [found, inserted] = predicates.try_emplace(inst);
		auto& entry = found->second;
		auto& result = entry.value;
		const auto opaque = [&]() -> Value {
			if (value.GetType() != Type::U1 && value.GetType() != Type::U32) return {};
			return result = Value(&plan.value_storage.emplace_back(
			    value.GetType() == Type::U1 ? ValueOpcode::UndefU1 : ValueOpcode::UndefU32));
		};
		// A recursive projection remains opaque, including unstructured loop Phis.
		if (!inserted) return entry.complete || !result.IsEmpty() ? result : opaque();
		const auto finish = [&](Value projected) {
			entry.complete = true;
			return result = projected;
		};
		if (ValidateRuntimeValue(program, value, RuntimeValueType::Integer) &&
		    !reads_written_buffer(value)) {
			uniform_control = true;
			capture_control_reads = capture_control_reads ||
			    !ValidateRuntimeValue(program, value, RuntimeValueType::ImmutableInteger);
			return finish(Clone(value));
		}
		const auto op = inst->GetOpcode();
		if (op == ValueOpcode::ConditionRef) return finish(ClonePredicate(inst->Arg(0)));
		if (op == ValueOpcode::Phi) {
			if (inst->Parent() == nullptr || inst->Parent()->terminator.loop_header ||
			    inst->NumPhiBlocks() != inst->NumArgs() || inst->NumArgs() == 0u ||
			    (value.GetType() != Type::U1 && value.GetType() != Type::U32)) return finish(opaque());
			std::vector<uint32_t> predecessors;
			for (size_t index = 0; index < inst->NumArgs(); ++index) {
				const auto predecessor = block_indices.find(inst->PhiBlock(index));
				if (predecessor == block_indices.end()) return finish(opaque());
				predecessors.push_back(predecessor->second);
			}
			auto& node = plan.value_storage.emplace_back(op, inst->Flags<uint64_t>());
			plan.control_phi_predecessors.emplace(&node, std::move(predecessors));
			for (size_t index = 0; index < inst->NumArgs(); ++index)
				node.AddPhiOperand(nullptr, ClonePredicate(inst->Arg(index)));
			return finish(Value(&node));
		}
		if (op != ValueOpcode::LogicalAnd && op != ValueOpcode::LogicalOr &&
		    op != ValueOpcode::LogicalNot && op != ValueOpcode::IEqual32 &&
		    op != ValueOpcode::INotEqual32 && op != ValueOpcode::ULessThan32 &&
		    op != ValueOpcode::ULessThanEqual32 &&
		    op != ValueOpcode::SelectU1 && op != ValueOpcode::SelectU32) return finish(opaque());
		auto& node = plan.value_storage.emplace_back(op);
		for (size_t index = 0; index < inst->NumArgs(); ++index)
			node.SetArg(index, ClonePredicate(inst->Arg(index)));
		return finish(Value(&node));
	};
	plan.control_flow = ResourceControlFlow(program, ClonePredicate);
	if (!uniform_control) {
		plan.control_flow.clear();
		plan.control_phi_predecessors.clear();
		auto first = std::next(plan.value_storage.begin(), control_value_count);
		for (auto it = first; it != plan.value_storage.end(); ++it) it->Invalidate();
		plan.value_storage.erase(first, plan.value_storage.end());
	}
	plan.uniform_fill = program.uniform_fill.fill.kind != UniformFillKind::None
	    ? program.uniform_fill : AnalyzeUniformFill(program);
	for (auto& value: plan.uniform_fill.values) value = Clone(value);
	plan.uniform_fill.pattern_size = Clone(plan.uniform_fill.pattern_size);
	plan.uniform_fill.element_count = Clone(plan.uniform_fill.element_count);
	plan.capture_specialization_reads |=
	    capture_indirect_reads || capture_control_reads || !plan.source_reads.empty();
	if (capture_indirect_reads || !plan.source_reads.empty())
		plan.resource_tracking_complete &= !program.has_address_writes;
	DerivePlanState(plan);
	return plan;
}

static bool OnlyDirectDescriptors(const ResourcePlan& program) {
	return program.call_table_reads.empty() &&
	       std::ranges::none_of(program.descriptor_sources,
	                            [](const DescriptorSource& source) { return source.indirect_descriptor.has_value(); }) &&
	       std::ranges::none_of(program.info.images, [](const ImageResource& image) {
		       return image.heap || image.indirect_root != ImageResource::NoIndirectImage;
	       });
}

// Fills the descriptors of a plan with OnlyDirectDescriptors as MaterializeResources does, and lists in `shape.next`
// every field of them that its loops and BuildResourceSpecialization read. Fails when an emulated minimum LOD takes
// effect, whose clamp depends on more fields.
// A field added there must be added here; KYTY_SPEC_SHAPE_MEMO=2 finds one that is missing.
template <typename Evaluate>
static bool ReadSpecializationShape(const ResourcePlan& program, bool null_descriptor_supported, bool emulate_image_min_lod,
                                    const Evaluate& evaluate,
                                    ResourceSnapshot& snapshot, SpecializationShape& shape) {
	auto& words = shape.next;
	words.clear();
	words.push_back(null_descriptor_supported ? 1u : 0u);
	snapshot.buffers.resize(program.info.buffers.size());
	for (size_t i = 0; i < snapshot.buffers.size(); ++i) {
		const auto&          base  = program.info.buffers[i];
		auto&                value = snapshot.buffers[i];
		ShaderBufferResource descriptor;
		if (!evaluate(base.source, value) || !DecodeBufferDescriptor(value, descriptor)) return false;
		if (descriptor.Type() != 0) {
			value.dwords.fill(0);
			descriptor = {};
		}
		const bool empty = descriptor.GetSize() == 0u;
		// The stride and its swizzle; then index stride, thread id and bounds mode, with the format and the
		// channels of a formatted access.
		words.push_back((descriptor.fields[1] & 0xbfff0000u) | (base.scalar && empty ? 1u : 0u) |
		                (!null_descriptor_supported && (empty || descriptor.Base48() == 0u) ? 2u : 0u));
		words.push_back(descriptor.fields[3] & (base.formatted ? 0x30e7ffffu : 0x30e00000u));
	}
	snapshot.images.resize(program.info.images.size());
	for (uint32_t i = 0; i < snapshot.images.size(); ++i) {
		const auto& base  = program.info.images[i];
		auto&       value = snapshot.images[i];
		if (!evaluate(base.source, value)) return false;
		if (!WalkedImageActive(program, i) || !ValidImageDescriptor(value, base.r128)) value.dwords.fill(0);
		if (NullImageDescriptor(value)) {
			words.push_back(0u);
			words.push_back(0u);
			continue;
		}
		const auto format = static_cast<Prospero::BufferFormat>((value.dwords[1] >> 20u) & 0x1ffu);
		if (Prospero::IsFmaskTextureFormat(format) || (format == Prospero::BufferFormat::k11_11_10UNorm &&
		                                               base.resource_class != ImageResourceClass::Storage)) {
			shape.direct = false; // an image leaves the list, or more of its fields are checked
			return false;
		}
		if (emulate_image_min_lod && base.mip_mode != ImageMipMode::Dynamic) {
			ShaderTextureResource texture {};
			std::copy_n(value.dwords.begin(), 8, texture.fields);
			if (std::min<uint32_t>(texture.MinLod(), texture.LastLevel() * 256u) > texture.BaseLevel() * 256u) return false;
		}
		// The format; then channels, tiling and type, with the levels of a per-level view.
		words.push_back((value.dwords[1] & 0x1ff00000u) | 1u);
		words.push_back(base.mip_mode == ImageMipMode::Dynamic ? value.dwords[3] : value.dwords[3] & ~0x000ff000u);
	}
	snapshot.samplers.resize(program.info.samplers.size());
	for (size_t i = 0; i < snapshot.samplers.size(); ++i) {
		const auto& base  = program.info.samplers[i];
		auto&       value = snapshot.samplers[i];
		if (!evaluate(base.source, value)) return false;
		// Comparison function, unnormalized coordinates and SKIP_DEGAMMA.
		words.push_back(value.dwords[0] & 0x8000f000u);
		if ((value.dwords[0] & (1u << 15u)) != 0u || base.texel_coords || base.gather_lod) {
			words.push_back(value.dwords[1]);
			words.push_back(value.dwords[2]);
		}
	}
	return true;
}

bool MaterializeResources(const ResourcePlan& program, const SrtRuntime& runtime, ResourceSnapshot& snapshot, ResourceSpecialization& specialization, bool emulate_image_min_lod, bool* retry, SpecializationShape* shape) {
	const bool shape_held = shape != nullptr && std::exchange(shape->valid, false); // none until this call succeeds
	if (shape != nullptr) shape->same = shape->differs = false;
	for (auto& keys: program.selector_keys) keys.resolved = false;
	if (!program.resource_tracking_complete) {
		// A table-linked call adds captured reads, so an incomplete plan can come from a global
		// store into the table. Skip this dispatch; the next refresh re-reads it and re-links.
		if (retry != nullptr && !program.call_table_reads.empty()) *retry = true;
		return false;
	}
	const auto uses_workgroup_count = [](const DescriptorSource& source) {
		return source.indirect_descriptor && source.indirect_descriptor->workgroup_axis != UINT32_MAX;
	};
	const bool capture_reads = program.capture_specialization_reads || !program.source_reads.empty() ||
	    (runtime.indirect_args_address != 0u &&
	     std::ranges::any_of(program.descriptor_sources, uses_workgroup_count));
	auto& reads = snapshot.specialization_reads;
	reads = program.source_reads;
	auto&      times      = t_materialize_times;
	const auto now        = [] { return std::chrono::steady_clock::now(); };
	const auto elapsed_ns = [](std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point to) {
		return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count());
	};
	auto mark = times.enabled ? now() : std::chrono::steady_clock::time_point {};
	const bool walked_srt = WalkSrt(program, runtime, snapshot.flattened_srt, capture_reads ? &reads : nullptr);
	if (times.enabled) {
		const auto walked = now();
		times.walk_ns += elapsed_ns(mark, walked);
		mark = walked;
	}
	if (!walked_srt) {
		return SpecializationFail(fmt::format("SRT refresh complete={} reads={} user_data={}",
		    program.srt_plan_complete, program.srt_reads.size(), runtime.user_data.size()));
	}
	SrtReadCapture capture {runtime, reads};
	auto observed = capture_reads ? capture.ObservedRuntime() : runtime;
	snapshot.workgroup_counts = false;
	for (uint32_t source = 0; source < program.descriptor_sources.size() && !snapshot.workgroup_counts;
	     ++source) {
		snapshot.workgroup_counts = WalkedActive(program, source) &&
		                            uses_workgroup_count(program.descriptor_sources[source]);
	}
	std::array<uint32_t, 3> workgroup_counts {};
	if (runtime.indirect_args_address != 0u && snapshot.workgroup_counts) {
		if ((runtime.indirect_args_address & 3u) != 0u ||
		    !ReadTable(runtime.indirect_args_address, sizeof(workgroup_counts), 0u,
		               observed, workgroup_counts)) return false;
		observed.workgroup_counts = workgroup_counts;
	}
	snapshot.uniform_fill = {};
	const auto& fill = program.uniform_fill;
	auto words = fill.fill.words;
	std::array<uint32_t, std::tuple_size_v<decltype(fill.values)>> stored {};
	bool uniform_fill = words != 0;
	if (uniform_fill && !fill.pattern_size.IsEmpty())
		uniform_fill = WalkedValue(program, fill.pattern_size, words) && words >= 1 && words <= 4;
	uint32_t elements = 0;
	if (uniform_fill && !fill.element_count.IsEmpty())
		uniform_fill = WalkedValue(program, fill.element_count, elements) && elements != 0;
	// An analyzed fill lists every value the store can write; a recognized pattern one per word.
	const uint32_t count = fill.value_count != 0 ? fill.value_count : words;
	for (uint32_t i = 0; i < count && uniform_fill; ++i) {
		uniform_fill = WalkedValue(program, fill.values[i], stored[i]) && stored[i] == stored[0];
	}
	if (uniform_fill) {
		snapshot.uniform_fill = fill.fill;
		snapshot.uniform_fill.value = stored[0];
		snapshot.uniform_fill.bounded_elements = elements;
	}
	const auto evaluate = [&](uint32_t source, DescriptorValue& value) {
		if (source >= program.descriptor_sources.size()) {
			return false;
		}
		if (WalkedActive(program, source)) {
			return WalkedDescriptor(program, source, value) ||
			    SpecializationFail(fmt::format("descriptor evaluation source={}", source));
		}
		value = {};
		value.dword_count = program.descriptor_sources[source].dword_count;
		return true;
	};
	const auto resource_failed = [&](std::string_view kind, uint32_t resource, uint32_t source,
	                                 size_t candidates) {
		return SpecializationFail(fmt::format("indirect {} resource={} source={} candidates={}",
		    kind, resource, source, candidates));
	};
	bool shape_read = false;
	std::optional<std::pair<ResourceSnapshot, ResourceSpecialization>> shaped; // SpecializationShape::check
	if (shape != nullptr) {
		if (!shape->direct) shape->direct = OnlyDirectDescriptors(program);
		shape_read = *shape->direct &&
		             ReadSpecializationShape(program, runtime.null_descriptor_supported, emulate_image_min_lod, evaluate, snapshot,
		                                     *shape);
		shape->same = shape_read && shape_held && shape->next == shape->words;
		if (shape->same) {
			snapshot.user_data.assign(runtime.user_data.begin(), runtime.user_data.end());
			if (!shape->check) {
				if (times.enabled) times.eval_ns += elapsed_ns(mark, now());
				shape->valid = true;
				return true;
			}
			shaped.emplace(snapshot, specialization);
			shape->differs = true; // until the end finds them equal
		}
	}
	bool validate_buffer_keys = false;
	snapshot.buffers.resize(program.info.buffers.size());
	specialization.buffers.assign(program.info.buffers.size(), {});
	for (uint32_t i = 0; i < snapshot.buffers.size(); ++i) {
		const auto base_index =
		    i < program.info.buffers.size() ? i : specialization.buffers[i].indirect_root;
		if (base_index >= program.info.buffers.size()) return false;
		const auto& base = program.info.buffers[base_index];
		if (i < program.info.buffers.size()) {
			const auto* source = Source(program, base.source);
			if (source == nullptr) return false;
			if (source->indirect_descriptor.has_value()) {
				snapshot.buffers[i] = {.dword_count = 4u};
				if (WalkedActive(program, base.source)) {
					const bool bounded_table = IsBoundedDescriptorTable(program, *source->indirect_descriptor);
					if (!MaterializeIndirectDescriptor(
					        program, base.source, i, 4u, 4u, observed, snapshot,
					        snapshot.buffers, specialization.buffers,
					        [&](DescriptorValue& value, bool unproven_key) {
						        return NormalizeIndirectBuffer(value,
						                                       source->indirect_descriptor->indexed,
						                                       base, bounded_table, unproven_key);
					        }, nullptr, &validate_buffer_keys))
						return resource_failed("buffer", i, base.source, snapshot.buffers.size());
				}
			} else if (!evaluate(base.source, snapshot.buffers[i])) {
				return false;
			}
		}
		auto&                descriptor_value = snapshot.buffers[i];
		ShaderBufferResource descriptor;
		if (!DecodeBufferDescriptor(descriptor_value, descriptor)) {
			return SpecializationFail(fmt::format("buffer descriptor {} has invalid width", i));
		}
		if (descriptor.Type() != 0) {
			descriptor_value.dwords.fill(0);
			descriptor = {};
		}
		auto       packed_stride = descriptor.PackedStride();
		const auto stride        = packed_stride & 0x3fffu;
		const bool swizzle       = stride != 0u && ((packed_stride >> 14u) & 1u) != 0u;
		if (stride == 0u) {
			packed_stride &= ~((1u << 14u) | (3u << 16u));
		} else if (!swizzle) {
			packed_stride &= ~(3u << 16u);
		}
		auto& buffer         = specialization.buffers[i];
		buffer.packed_stride = packed_stride;
		buffer.descriptor_format =
		    base.formatted ? descriptor.Format() : Prospero::BufferFormat::kInvalid;
		buffer.descriptor_swizzle = base.formatted ? descriptor.DstSelXYZW() : DstSel(4, 5, 6, 7);
		buffer.zero_stride_oob    = descriptor.OutOfBounds() == 0u && stride == 0u;
		buffer.scalar_empty       = base.scalar && descriptor.GetSize() == 0u;
		buffer.null_fallback      = !runtime.null_descriptor_supported && (descriptor.Base48() == 0u || descriptor.GetSize() == 0u);
	}
	MaterialChains chains;
	if (validate_buffer_keys || !program.call_table_reads.empty()) {
		// Only the resolved destinations can write. Check after all indirect children exist.
		for (uint32_t i = 0; i < snapshot.buffers.size(); ++i) {
			const auto root = i < program.info.buffers.size() ? i : specialization.buffers[i].indirect_root;
			const auto& resource = program.info.buffers[root];
			if (!resource.written) continue;
			// A linked call resolves its target from the function table. A store into that range
			// would make the shader run the refresh-time link instead of the target it loaded, so
			// reject the dispatch; the next dispatch refreshes the table and re-links. The table is
			// also part of "reads", so classify it before the non-retryable selection overlap.
			if (!program.call_table_reads.empty() &&
			    BufferWriteOverlaps(resource, snapshot.buffers[i], program.call_table_reads)) {
				if (retry != nullptr) *retry = true;
				return SpecializationFail("buffer write overlaps a captured call table");
			}
			if (validate_buffer_keys && BufferWriteOverlaps(resource, snapshot.buffers[i], reads))
				return SpecializationFail("buffer write overlaps its descriptor selection");
		}
	}
	snapshot.images.resize(program.info.images.size());
	specialization.images.resize(program.info.images.size());
	for (uint32_t i = 0; i < program.info.images.size(); ++i) {
		const auto& image = program.info.images[i];
		specialization.images[i] = {
		    .numeric_class = image.numeric_class,
		    .dimension = image.dimension,
		    .mip_count = image.mip_count,
		    .conversion_format = image.conversion_format,
		    .shader_swizzle = image.shader_swizzle,
		    .indirect_root = image.indirect_root,
		    .indirect_mapping_offset = image.indirect_mapping_offset,
		    .indirect_search_iterations = image.indirect_search_iterations,
		    .cube = image.cube,
		};
		const auto* source = Source(program, image.source);
		if (source == nullptr) {
			return false;
		}
		if (source->indirect_descriptor.has_value()) {
			snapshot.images[i] = {.dword_count = 8u};
			if (!WalkedActive(program, image.source) || !WalkedImageActive(program, i)) {
				continue;
			}
			const auto& indirect = *source->indirect_descriptor;
			const bool bounded_table = IsBoundedDescriptorTable(program, indirect);
			if (!MaterializeIndirectDescriptor(
			        program, image.source, i, 8u, image.r128 ? 4u : 8u, observed, snapshot,
			        snapshot.images, specialization.images, [&](DescriptorValue& value, bool) {
				        // A broad heap also contains resources for other typed image operations.
				        // A sample of a T# whose channels all select 0 reads 0 at any address.
				        if (NullImageDescriptor(value) || !ValidImageDescriptor(value, image.r128) ||
				            (image.sample_access_only && !image.depth_compare &&
				             DescriptorImageSwizzle(value) == 0u) ||
				            (bounded_table && DescriptorDimension(value, image.dimension) != image.dimension))
					        value.dwords.fill(0u);
				        return true;
			        }, &chains)) {
				return resource_failed("image", i, image.source, snapshot.images.size());
			}
		} else {
			if (!evaluate(image.source, snapshot.images[i])) {
				return false;
			}
			// An image listed only by unreached blocks reads zero, not its source's descriptor.
			if (!WalkedImageActive(program, i) ||
			    !ValidImageDescriptor(snapshot.images[i], image.r128)) {
				snapshot.images[i].dwords.fill(0);
			}
		}
	}
	snapshot.samplers.resize(program.info.samplers.size());
	specialization.samplers.assign(program.info.samplers.size(), {});
	for (uint32_t i = 0; i < snapshot.samplers.size(); ++i) {
		const auto base_index =
		    i < program.info.samplers.size() ? i : specialization.samplers[i].indirect_root;
		if (base_index >= program.info.samplers.size()) return false;
		if (i < program.info.samplers.size()) {
			auto source = program.info.samplers[i].source;
			const auto* descriptor = Source(program, source);
			if (descriptor == nullptr) return false;
			const auto* indirect = descriptor->indirect_descriptor ? &*descriptor->indirect_descriptor : nullptr;
			if (indirect != nullptr && indirect->chain) {
				// A material-chain sampler is one S# shared by every record.
				snapshot.samplers[i] = {.dword_count = 4u};
				if (WalkedActive(program, source) &&
				    !MaterializeChainSampler(program, *indirect, observed, chains, snapshot.samplers[i]))
					return resource_failed("sampler", i, source, snapshot.samplers.size());
			} else if (indirect != nullptr && indirect->sources.empty()) {
				snapshot.samplers[i] = {.dword_count = 4u};
				if (WalkedActive(program, source) &&
				    !MaterializeIndirectDescriptor(program, source, i, 4u, 4u, observed, snapshot,
				                                   snapshot.samplers, specialization.samplers,
				                                   [](DescriptorValue&, bool) { return true; }))
					return resource_failed("sampler", i, source, snapshot.samplers.size());
			} else {
				if (indirect != nullptr) source = indirect->sources[0];
				if (!evaluate(source, snapshot.samplers[i])) return false;
			}
		}
		auto&       specialized  = specialization.samplers[i];
		const auto& words        = snapshot.samplers[i].dwords;
		specialized.unnormalized = (words[0] & (1u << 15u)) != 0u;
		if (specialized.unnormalized || program.info.samplers[base_index].texel_coords) {
			const bool mips            = ((words[2] >> 26u) & 3u) != 0u;
			specialized.texel_lods     = mips ? words[1] & 0xffffffu : 0u;
			specialized.texel_lod_bias = words[2] & 0x3fffu;
		}
		if (program.info.samplers[base_index].gather_lod) {
			const auto control = snapshot.samplers[i].dwords[2];
			const auto filter = (control >> 26u) & 3u;
			const auto perf_mip = (snapshot.samplers[i].dwords[1] >> 24u) & 15u;
			// MipNone always selects the base level. Point/linear selection requires zero
			// primary/secondary bias; linear mip snapping is not implemented.
			if (filter > 2u || (filter != 0u && (control & 0xfffffu) != 0u) ||
			    (filter == 2u && perf_mip != 0u)) {
				return SpecializationFail(
				    "explicit-LOD gather requires None, unbiased Point, or unbiased Linear without mip snapping");
			}
		}
	}
	snapshot.user_data.assign(runtime.user_data.begin(), runtime.user_data.end());
	const auto evaluated = times.enabled ? now() : mark;
	const bool built = BuildResourceSpecialization(program, snapshot, specialization, runtime.null_descriptor_supported, emulate_image_min_lod);
	if (times.enabled) {
		times.eval_ns += elapsed_ns(mark, evaluated);
		times.spec_ns += elapsed_ns(evaluated, now());
	}
	if (built && shape_read) {
		if (shaped) shape->differs = shaped->first != snapshot || shaped->second != specialization;
		shape->words.swap(shape->next);
		shape->valid = true;
	}
	return built;
}

uint32_t ImageHeapKind(const ImageResource& root, DescriptorValue& value) {
	// Mirrors BuildResourceSpecialization for sampled roots: entries it would reject, entries of
	// another dimension and entries that need shader-side conversion read as null instead of
	// failing the draw.
	const auto format = static_cast<Prospero::BufferFormat>((value.dwords[1] >> 20u) & 0x1ffu);
	const auto tile = static_cast<Prospero::TileMode>((value.dwords[3] >> 20u) & 0x1fu);
	const auto numeric_class = Prospero::SampledTextureNumericClass(
	    Prospero::RemapTextureFormat(CompareFormat(root, format)));
	if (NullImageDescriptor(value) || !ValidImageDescriptor(value, root.r128) ||
	    DescriptorDimension(value, root.dimension) != root.dimension ||
	    Prospero::IsFmaskTextureFormat(format) || format == Prospero::BufferFormat::k11_11_10UNorm ||
	    ImageConversionFormat(format) != Prospero::BufferFormat::kInvalid ||
	    (root.unfiltered_access_only && format == Prospero::BufferFormat::k16UInt &&
	     tile == Prospero::TileMode::kDepth) ||
	    numeric_class == Prospero::TextureNumericClass::Unsupported ||
	    (root.depth_compare && numeric_class != Prospero::TextureNumericClass::Float)) {
		value.dwords.fill(0u);
		return 0u;
	}
	return 1u + static_cast<uint32_t>(numeric_class) * 2u + (DescriptorIsCube(value) ? 1u : 0u);
}

ImageResource ImageHeapResource(const ImageResource& root, uint32_t kind) {
	ImageResource resource;
	resource.resource_class         = ImageResourceClass::Sampled;
	resource.read                   = true;
	resource.heap                   = true;
	resource.dimension              = root.dimension;
	resource.unfiltered_access_only = root.unfiltered_access_only;
	resource.depth_compare          = root.depth_compare;
	resource.r128                   = root.r128;
	if (kind != 0u) {
		resource.numeric_class = static_cast<Prospero::TextureNumericClass>((kind - 1u) / 2u);
		resource.cube          = ((kind - 1u) & 1u) != 0u;
	}
	return resource;
}

bool DepthCompareColorEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_DEPTH_COMPARE_COLOR");
		return value == nullptr || value[0] != '0';
	}();
	return enabled;
}

void ApplyResourceSpecialization(Program& program, const ResourceSpecialization& specialization) {
	EXIT_IF(!program.resource_tracking_complete || program.shader_info_complete);
	EXIT_IF(program.info.buffers.size() > specialization.buffers.size() ||
	        program.info.images.size() > specialization.images.size() ||
	        program.info.samplers.size() > specialization.samplers.size());

	auto& buffers = program.info.buffers;
	const auto original_buffer_count = buffers.size();
	buffers.reserve(specialization.buffers.size());
	for (uint32_t index = 0; index < specialization.buffers.size(); ++index) {
		const auto& source = specialization.buffers[index];
		if (index >= buffers.size()) {
			EXIT_IF(source.indirect_root >= original_buffer_count);
			buffers.push_back(buffers[source.indirect_root]);
		}
		auto& buffer                      = buffers[index];
		buffer.packed_stride              = source.packed_stride;
		buffer.descriptor_format          = source.descriptor_format;
		buffer.descriptor_swizzle         = source.descriptor_swizzle;
		buffer.null_fallback              = source.null_fallback;
		buffer.indirect_root              = source.indirect_root;
		buffer.indirect_mapping_offset    = source.indirect_mapping_offset;
		buffer.indirect_search_iterations = source.indirect_search_iterations;
		buffer.indirect_resources.clear();
	}
	for (uint32_t index = 0; index < buffers.size(); ++index) {
		const auto root = buffers[index].indirect_root;
		if (root != BufferResource::NoIndirectBuffer) {
			EXIT_IF(root >= buffers.size());
			buffers[root].indirect_resources.push_back(index);
		}
	}
	auto& images = program.info.images;
	const auto original_image_count = images.size();
	images.reserve(specialization.images.size());
	for (uint32_t index = 0; index < specialization.images.size(); index++) {
		const auto& source = specialization.images[index];
		if (index >= images.size()) {
			EXIT_IF(source.indirect_root >= original_image_count);
			images.push_back(images[source.indirect_root]);
		}
		auto& image                      = images[index];
		image.numeric_class              = source.numeric_class;
		image.dimension                  = source.dimension;
		image.mip_count                  = source.mip_count;
		image.conversion_format          = source.conversion_format;
		image.shader_swizzle             = source.shader_swizzle;
		image.srgb_decode                = source.srgb_decode;
		image.indirect_root              = source.indirect_root;
		image.indirect_mapping_offset    = source.indirect_mapping_offset;
		image.indirect_search_iterations = source.indirect_search_iterations;
		image.cube                       = source.cube;
		image.sample_min_lod             = source.sample_min_lod;
		image.view_min_level             = source.view_min_level;
		image.storage_swaps_xz           = source.storage_swaps_xz;
		image.null_fallback              = source.null_fallback;
		image.skip_degamma               = source.skip_degamma;
		image.manual_compare             = source.manual_compare;
		// A shader comparison samples a plain color view through a non-comparison sampler.
		if (source.manual_compare != 0u) image.depth_compare = false;
		image.heap                       = source.heap;
		image.indirect_resources.clear();
	}
	for (uint32_t index = 0; index < images.size(); index++) {
		const auto root = images[index].indirect_root;
		if (root != ImageResource::NoIndirectImage) {
			EXIT_IF(root >= images.size());
			images[root].indirect_resources.push_back(index);
		}
	}

	auto& samplers      = program.info.samplers;
	auto& sampled_pairs = program.info.sampled_pairs;
	const auto base_sampler_count = samplers.size();
	samplers.reserve(specialization.samplers.size());
	for (uint32_t index = 0; index < specialization.samplers.size(); ++index) {
		const auto& source = specialization.samplers[index];
		if (index >= samplers.size()) {
			EXIT_IF(source.indirect_root >= base_sampler_count);
			samplers.push_back(samplers[source.indirect_root]);
			samplers.back().indirect_resources.clear();
		}
		samplers[index].indirect_root = source.indirect_root;
		samplers[index].indirect_mapping_offset = source.indirect_mapping_offset;
		samplers[index].indirect_search_iterations = source.indirect_search_iterations;
		samplers[index].unnormalized               = source.unnormalized;
		samplers[index].texel_lods                 = source.texel_lods;
		samplers[index].texel_lod_bias             = source.texel_lod_bias;
	}
	for (uint32_t index = 0; index < samplers.size(); ++index) {
		const auto root = samplers[index].indirect_root;
		if (root != SamplerResource::NoIndirectSampler) {
			EXIT_IF(root >= samplers.size());
			samplers[root].indirect_resources.push_back(index);
		}
	}
	SamplerPlan sampler_plan;
	EXIT_IF(!BuildSamplerPlan(program.info, sampler_plan));
	const auto original_sampler_count = samplers.size();
	samplers.reserve(sampler_plan.bindings.size());
	for (uint32_t index = 0; index < sampler_plan.bindings.size(); index++) {
		const auto& binding = sampler_plan.bindings[index];
		if (index >= original_sampler_count) {
			samplers.push_back(samplers[binding.source]);
		}
		samplers[index].snapshot_index = binding.source;
		samplers[index].force_point_filtering = binding.type == SamplerClass::Integer;
		samplers[index].integer_border        = binding.type == SamplerClass::Integer;
		samplers[index].cube_faces            = binding.type == SamplerClass::Cube;
	}
	for (uint32_t index = 0; index < sampler_plan.bindings.size(); index++) {
		const auto& binding = sampler_plan.bindings[index];
		for (auto& candidate: samplers[index].indirect_resources) {
			candidate = sampler_plan.mapping[candidate][static_cast<uint32_t>(binding.type)];
			EXIT_IF(candidate == UINT32_MAX);
		}
	}
	for (auto& pair: sampled_pairs) {
		const auto type = static_cast<uint32_t>(ClassifySampler(images, images[pair.image]));
		pair.sampler = sampler_plan.mapping[pair.sampler][type];
		EXIT_IF(pair.sampler == UINT32_MAX);
		samplers[pair.sampler].depth_compare |= images[pair.image].depth_compare;
		for (const auto candidate: samplers[pair.sampler].indirect_resources)
			samplers[candidate].depth_compare |= images[pair.image].depth_compare;
	}

	auto& memory_info = program.memory_info;
	// Resolve empty scalar-table words before folding the indirect descriptors that use them.
	for (auto* block: program.blocks) {
		for (auto& inst: *block) {
			if (inst.GetOpcode() != ValueOpcode::ReadConstBuffer) continue;
			const auto& memory = memory_info[inst.Flags<MemoryFlags>().index];
			if (memory.kind == ResourceKind::ScalarBuffer && !memory.planning_only &&
			    specialization.buffers[memory.resource].scalar_empty &&
			    buffers[memory.resource].indirect_root == BufferResource::NoIndirectBuffer)
				inst.ReplaceUsesWith(Value(0u));
		}
	}
	const ImageRemap image_remap(specialization);
	for (auto* block: program.blocks) {
		for (auto it = block->begin(); it != block->end(); ++it) {
			auto& inst = *it;
			if (inst.GetOpcode() == ValueOpcode::GetImageResource) {
				inst.SetFlags(image_remap[inst.Flags<uint32_t>()]);
				continue;
			}
			if (BufferAccessOf(inst.GetOpcode()) == BufferAccess::Read) {
				const auto& memory = memory_info[inst.Flags<MemoryFlags>().index];
				const bool  native_oob =
				    memory.kind == ResourceKind::Buffer && !memory.planning_only &&
				    specialization.buffers[memory.resource].zero_stride_oob &&
				    buffers[memory.resource].indirect_root == BufferResource::NoIndirectBuffer;
				const bool null_indirect = memory.kind == ResourceKind::IndirectBuffer &&
				    NullBufferDescriptor(inst.Arg(0));
				if (native_oob || null_indirect) {
					// Bounds mode 0 checks offset >= stride, so zero stride
					// makes every vector read out of bounds. An all-zero V# is unbound.
					const auto count = BufferComponentCount(inst.GetOpcode());
					std::array<Value, 4> values {Value(0u), Value(0u), Value(0u), Value(0u)};
					if (native_oob && memory.formatted && !memory.typed) {
						const auto& buffer = buffers[memory.resource];
						const auto format = Format::GetFormatInfo(buffer.descriptor_format);
						const bool d16 = memory.data_bits == 16u;
						const auto components = d16 ? memory.component_count : count;
						std::array<uint32_t, 4> constants {};
						for (uint32_t component = 0; component < components; component++) {
							if (format.type == Format::ComponentType::Unknown ||
							    GetDstSel(buffer.descriptor_swizzle, component) != 1u) continue;
							auto one = Format::FormattedConstantBits(
							    format, Format::FormattedSourceKind::One);
							if (d16 && one == 0x3f800000u) one = 0x3c00u;
							constants[d16 ? component / 2u : component] |=
							    one << (d16 ? (component % 2u) * 16u : 0u);
						}
						for (uint32_t component = 0; component < count; component++) {
							if (constants[component] == 0u) continue;
							values[component] = Value(&*block->PrependNewInst(
							    it, ValueOpcode::SelectU32,
							    {inst.Arg(inst.NumArgs() - 1), Value(constants[component]), Value(0u)}));
						}
					}
					Value result = values[0];
					switch (inst.GetType()) {
						case Type::U8: result = Value(uint8_t {0}); break;
						case Type::U16: result = Value(uint16_t {0}); break;
						case Type::U32x2:
							result = Value(&*block->PrependNewInst(it, ValueOpcode::CompositeConstructU32x2,
							                                      {values[0], values[1]}));
							break;
						case Type::U32x3:
							result = Value(&*block->PrependNewInst(it, ValueOpcode::CompositeConstructU32x3,
							                                      {values[0], values[1], values[2]}));
							break;
						case Type::U32x4:
							result = Value(&*block->PrependNewInst(it, ValueOpcode::CompositeConstructU32x4,
							                                      {values[0], values[1], values[2], values[3]}));
							break;
						default: break;
					}
					inst.ReplaceUsesWith(result);
				}
				continue;
			}
			const auto image_opcode = ImageOpcodeInfoOf(inst.GetOpcode());
			if (image_opcode.access == ImageAccess::None) {
				continue;
			}
			const auto index = inst.Flags<MemoryFlags>().index;
			EXIT_IF(index >= memory_info.size());
			auto& memory = memory_info[index];
			EXIT_IF(memory.resource >= images.size());
			const auto& image = images[memory.resource];
			if (specialization.images[memory.resource].fmask) {
				EXIT_IF(inst.GetOpcode() != ValueOpcode::ImageRead || memory.data_bits != 32u);
				// Vulkan MSAA stores each sample directly; FMASK's four-bit fragment indices
				// therefore map each coverage sample to the same host sample.
				constexpr uint32_t indices[] = {0x76543210u, 0xfedcba98u};
				std::array<Value, 2> fragments;
				for (uint32_t component = 0; component < fragments.size(); component++) {
					const auto selected = block->PrependNewInst(
					    it, ValueOpcode::SelectU32, {inst.Arg(2), Value(indices[component]), Value(0u)});
					fragments[component] = Value(&*selected);
				}
				const auto result = block->PrependNewInst(
				    it, ValueOpcode::CompositeConstructU32x4,
				    {fragments[0], fragments[1], Value(0u), Value(0u)});
				inst.ReplaceUsesWith(Value(&*result));
				continue;
			}
			if (image_opcode.needs_sampler &&
			    memory.sampler < original_sampler_count) {
				const auto type = static_cast<uint32_t>(ClassifySampler(images, image));
				memory.sampler = sampler_plan.mapping[memory.sampler][type];
				EXIT_IF(memory.sampler == UINT32_MAX);
			}
			EXIT_IF(image.indirect_root == memory.resource &&
			        inst.GetOpcode() != ValueOpcode::ImageSampleRaw &&
			        inst.GetOpcode() != ValueOpcode::ImageGatherRaw &&
			        inst.GetOpcode() != ValueOpcode::ImageQueryDimensions &&
			        inst.GetOpcode() != ValueOpcode::ImageQueryLod &&
			        inst.GetOpcode() != ValueOpcode::ImageRead &&
			        inst.GetOpcode() != ValueOpcode::ImageWrite);
			memory.resource = image_remap[memory.resource];
		}
	}
	for (auto& buffer: buffers) {
		if (buffer.image_alias < BufferResource::UnknownImageAlias) {
			buffer.image_alias = image_remap[buffer.image_alias];
		}
	}
	for (auto& pair: sampled_pairs) {
		pair.image = image_remap[pair.image];
	}
	for (auto& image: images) {
		if (image.indirect_root != ImageResource::NoIndirectImage) {
			image.indirect_root = image_remap[image.indirect_root];
		}
		for (auto& resource: image.indirect_resources) {
			resource = image_remap[resource];
		}
	}
	image_remap.Apply(images);
}

namespace {

using ControlPhis = decltype(ResourcePlan::control_phi_predecessors);

// Instructions come first, so that any value can refer to them by index, then their arguments.
// Plan Phis have no blocks; a control Phi lists the plan blocks of its arguments after them.
void IoValues(Writer& writer, const std::list<Inst>& values, const ControlPhis& phis) {
	IoAll(writer, static_cast<uint32_t>(values.size()));
	for (const auto& inst: values) {
		writer.index.emplace(&inst, static_cast<uint32_t>(writer.index.size()));
		IoAll(writer, inst.GetOpcode(), inst.Flags<uint64_t>());
	}
	for (const auto& inst: values) {
		if (inst.GetOpcode() != ValueOpcode::Phi) {
			for (size_t index = 0; index < inst.NumArgs(); ++index) IoAll(writer, inst.Arg(index));
			continue;
		}
		std::vector<Value> args;
		for (size_t index = 0; index < inst.NumArgs(); ++index) {
			EXIT_IF(inst.PhiBlock(index) != nullptr);
			args.push_back(inst.Arg(index));
		}
		const auto found = phis.find(&inst);
		IoAll(writer, args, found != phis.end() ? found->second : std::vector<uint32_t> {});
	}
}

void IoValues(Reader& reader, std::list<Inst>& values, ControlPhis& phis) {
	uint32_t count = 0;
	Io(reader, count);
	count = reader.Count(count);
	for (uint32_t index = 0; index < count && reader.ok; ++index) {
		ValueOpcode opcode {};
		uint64_t    flags = 0;
		IoAll(reader, opcode, flags);
		reader.ok = reader.ok && opcode < ValueOpcode::Count;
		if (reader.ok) reader.insts.push_back(&values.emplace_back(opcode, flags));
	}
	for (auto* inst: reader.insts) {
		if (inst->GetOpcode() != ValueOpcode::Phi) {
			for (size_t index = 0; index < inst->NumArgs(); ++index) {
				Value arg;
				Io(reader, arg);
				inst->SetArg(index, arg);
			}
			continue;
		}
		std::vector<Value>    args;
		std::vector<uint32_t> predecessors;
		IoAll(reader, args, predecessors);
		for (const auto arg: args) inst->AddPhiOperand(nullptr, arg);
		if (!predecessors.empty()) phis.emplace(inst, std::move(predecessors));
	}
}

// Binds every plan field: one added later fails to compile here until it is stored or derived.
template <class S, class P> void IoPlan(S& io, P& plan) {
	auto& [stage, shader_hash, user_data_base, user_data_count, values, memory_info, descriptor_sources,
	       selector_groups, control_flow, control_phis, srt_reads, source_reads,
	       // Not stored: programs with linked calls are never written to the shader store.
	       call_table_reads, capture_specialization_reads,
	       srt_plan_complete, resource_tracking_complete, info, uniform_fill,
	       // Derived on load (the walker and its scratch), or GPU-thread walk state (KYTY_SRT_WALK_REUSE).
	       srt_code, srt_code_check, srt_user_data, srt_outputs, srt_captures, srt_restart, srt_scratch, srt_memo_user_data,
	       srt_memo_flat, srt_memo_shader_base, srt_memo_loads, material_keys, selector_keys,
	       scan_cache] = plan;
	IoValues(io, values, control_phis);
	IoAll(io, stage, shader_hash, user_data_base, user_data_count, memory_info, descriptor_sources,
	      selector_groups, control_flow, srt_reads, source_reads, capture_specialization_reads,
	      srt_plan_complete, resource_tracking_complete, info, uniform_fill);
}

} // namespace

std::vector<uint8_t> SaveResourcePlan(const ResourcePlan& plan) {
	Writer writer;
	IoPlan(writer, plan);
	return std::move(writer.bytes);
}

bool LoadResourcePlan(std::span<const uint8_t> bytes, ResourcePlan& plan) {
	Reader reader {bytes};
	IoPlan(reader, plan);
	return reader.ok && reader.bytes.empty() && DerivePlanState(plan);
}

} // namespace Libs::Graphics::ShaderRecompiler::IR
