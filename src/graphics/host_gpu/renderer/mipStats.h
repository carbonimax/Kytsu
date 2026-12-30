#ifndef GRAPHICS_HOST_GPU_RENDERER_MIP_STATS_H_
#define GRAPHICS_HOST_GPU_RENDERER_MIP_STATS_H_

#include <cstdint>

// GET_LOD_STATS reports, which a game's texture streamer reads to choose the textures to load in
// full and to drop (see mipStatsPolicy.h).
//
// A report is a 64-byte header whose first dword marks it complete, then one 64-bit value per mip
// statistics counter (a sampled texture's MIP_STATS_CNT_ID, descriptor dword 6, counted when dword
// 5 bit 25 is set).
//
// KYTY_MIP_STATS_RELIEF=0 restores the old report (all zeros).
namespace Libs::Graphics::MipStats {

bool Enabled();
// The game asks for reports: file reads are worth noting.
bool Reporting() noexcept;
// A draw samples a texture whose descriptor enables mip statistics counter `id`.
void Mark(uint32_t id, uint64_t address, uint32_t base_level, uint32_t min_lod) noexcept;
// An image heap element enables counter `id`.
void MarkHeap(uint32_t id) noexcept;
// Writes a GET_LOD_STATS report of `size` bytes to `dst`, then starts counting anew if `reset`.
void Report(void* dst, uint32_t size, bool reset);
// `size` bytes of a file were read to guest memory at `destination`.
void NoteFileRead(uint64_t file_key, uint64_t offset, uint64_t destination, uint64_t size);

} // namespace Libs::Graphics::MipStats

#endif
