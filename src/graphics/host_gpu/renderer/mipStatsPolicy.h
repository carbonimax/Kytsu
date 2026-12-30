#ifndef GRAPHICS_HOST_GPU_RENDERER_MIP_STATS_POLICY_H_
#define GRAPHICS_HOST_GPU_RENDERER_MIP_STATS_POLICY_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <map>
#include <span>
#include <unordered_map>

namespace Libs::Graphics::MipStats {

// The textures sampled since the last report. Every draw marks its textures here: no lock and no
// clock, and no write for a texture already marked.
class Samples {
public:
	// A draw samples the texture at `address` with counter `id`; `min_lod` is u4.8.
	void Mark(uint32_t id, uint64_t address, uint32_t base_level, uint32_t min_lod) noexcept {
		id &= 0xffu;
		const bool     reduced = min_lod > base_level << 8u;
		const uint32_t lod     = reduced ? min_lod & 0xfffu : (base_level & 0xfu) << 8u;
		// T# addresses are 40 bits of 256-byte blocks.
		const uint64_t key   = Used | (reduced ? Reduced : 0) |
		                       (address >> 8u & 0xffffffffffu) << 20u | uint64_t {id} << 12u | lod;
		const auto     first = static_cast<uint32_t>((key * 0x9E3779B97F4A7C15ull) >> 54u);
		for (uint32_t i = 0; i < MaxProbes; i++) {
			auto&    slot = m_textures[(first + i) % m_textures.size()];
			uint64_t held = slot.load(std::memory_order_relaxed);
			if (held == key ||
			    (held == 0 && slot.compare_exchange_strong(held, key, std::memory_order_relaxed)) ||
			    held == key) {
				return;
			}
		}
		// shortcut: no room left, so this texture is drawn but does not ask for more in this
		// report; a larger table if a game draws that many textures between two reports.
		const auto bit = static_cast<uint16_t>(1u << (lod >> 8u));
		if ((m_levels[id].load(std::memory_order_relaxed) & bit) == 0) {
			m_levels[id].fetch_or(bit, std::memory_order_relaxed);
		}
	}

	// An image heap element: its draws are unknown, so its counter always reports mip 0.
	void MarkHeap(uint32_t id) noexcept {
		m_heap[id & 0xffu].store(true, std::memory_order_relaxed);
	}

private:
	friend class Policy;

	static constexpr uint64_t Used      = uint64_t {1} << 63u;
	static constexpr uint64_t Reduced   = uint64_t {1} << 62u; // held back by its MIN_LOD
	static constexpr uint32_t MaxProbes = 16;

	std::array<std::atomic<uint64_t>, 1024> m_textures {};
	std::array<std::atomic<uint16_t>, 256>  m_levels {}; // by counter: the finest mips allowed
	std::array<std::atomic<bool>, 256>      m_heap {};
};

// What GET_LOD_STATS says of each mip statistics counter. One counter is 64 bits: samples held back
// by the T# MIN_LOD in bits 0-23, the counter id in bits 24-31, other samples in bits 32-55 and the
// finest mip sampled in bits 56-59 (15: none).
//
// The emulator knows which textures a draw binds, not which mips it samples. A bound texture whose
// MIN_LOD is not above its base level reports the finest mip its T# allows; one with a higher
// MIN_LOD is reduced and asks for mip 0. The console only asks for what the picture needs; here the
// textures in view can ask for more than the game's texture memory holds. The game then drops a
// texture it has just loaded, before it hears of it again, is asked for it at once, and reads the
// same files for ever.
//
// So a texture seen reduced again shortly after its whole file was read does not ask for a while:
// HoldFirst, doubled each time the game loads it again only to drop it. The game may also load the
// other textures of a material for the one that asks, and drop them before its turn comes: a
// texture that has asked for Patience in vain rests in the same way. A texture that comes back in
// view asks at once. The game may also load a texture without its first mips and keep its MIN_LOD:
// memory filled by the larger read of its file is a whole texture, which has nothing to ask for.
class Policy {
public:
	using Time = std::chrono::steady_clock::time_point;

	static constexpr std::chrono::seconds HoldFirst {15};
	static constexpr std::chrono::seconds HoldMax {60};
	static constexpr std::chrono::seconds Patience {2};
	// The game that needs this hears of a texture every 16 frames only.
	static constexpr std::chrono::seconds OutOfView {2};

	// `id` identifies a file and the offset read; the bytes went to `destination`.
	void NoteFileRead(uint64_t id, uint64_t destination, uint64_t size, Time now) {
		if (size == 0) {
			return;
		}
		const auto [found, first] = m_files.try_emplace(id, File {size, size, now});
		auto& file                = found->second;
		if (!first && size > file.reduced) {
			const bool again = file.whole > file.reduced && now - file.loaded < 2 * file.hold;
			file = {file.reduced, size, now, again ? std::min(file.hold * 2, HoldMax) : HoldFirst,
			        file.view};
		} else {
			file.reduced = size;
		}
		auto it = m_reads.lower_bound(destination);
		if (it != m_reads.begin() &&
		    std::prev(it)->first + std::prev(it)->second.size > destination) {
			--it;
		}
		while (it != m_reads.end() && it->first < destination + size) {
			it = m_reads.erase(it);
		}
		m_reads.emplace(destination, Read {size, id});
	}

	// Writes the counters to `values`, then forgets the samples if `reset`.
	void Report(Samples& samples, bool reset, Time now, std::span<uint64_t> values) {
		const auto take = [reset](auto& sample) {
			const auto value = sample.load(std::memory_order_relaxed);
			return value != 0 && reset ? sample.exchange(0, std::memory_order_relaxed) : value;
		};
		struct Counter {
			uint32_t levels  = 0;
			bool     clamped = false;
			bool     free    = false;
		};
		std::array<Counter, 256> counters {};
		for (auto& slot: samples.m_textures) {
			if (const uint64_t key = take(slot); key != 0) {
				auto&          counter = counters[key >> 12u & 0xffu];
				const uint64_t address = (key >> 20u & 0xffffffffffu) << 8u;
				const bool     reduced = (key & Samples::Reduced) != 0;
				const bool     whole   = SeeWhole(address, now);
				const bool     asks    = reduced && !whole && Asks(address, now);
				counter.levels |= (reduced && whole) || asks ? 1u : 1u << (key >> 8u & 0xfu);
				(asks ? counter.clamped : counter.free) = true;
			}
		}
		for (uint64_t id = 0; id < std::min(values.size(), counters.size()); id++) {
			auto&          counter = counters[id];
			const uint32_t whole   = take(samples.m_levels[id]);
			counter.levels |= whole;
			counter.free          = counter.free || whole != 0;
			const uint64_t finest = counter.levels == 0 ? 15u : std::countr_zero(counter.levels);
			values[id] = samples.m_heap[id].load(std::memory_order_relaxed)
			                 ? 0
			                 : finest << 56u | uint64_t {counter.free} << 32u | id << 24u |
			                       uint64_t {counter.clamped};
		}
	}

private:
	struct View {
		Time                 asked; // when it began to ask
		Time                 seen;  // the last draw
		std::chrono::seconds rest = HoldFirst;
	};
	struct File {
		uint64_t             reduced = 0; // the smallest read: the reduced texture
		uint64_t             whole   = 0; // the last larger one
		Time                 loaded;
		std::chrono::seconds hold = HoldFirst;
		View                 view {};
	};
	struct Read {
		uint64_t size = 0;
		uint64_t file = 0;
	};

	// The read that filled the memory at `address`.
	[[nodiscard]] const Read* FindRead(uint64_t address) const {
		auto it = m_reads.upper_bound(address);
		if (it == m_reads.begin()) {
			return nullptr;
		}
		--it;
		return address < it->first + it->second.size ? &it->second : nullptr;
	}

	// Whether the memory at `address`, drawn now, holds a whole texture.
	bool SeeWhole(uint64_t address, Time now) {
		const auto* read = FindRead(address);
		auto*       file = read != nullptr ? &m_files.at(read->file) : nullptr;
		if (file == nullptr || read->size <= file->reduced) {
			return false;
		}
		file->view = {now, now};
		return true;
	}

	// Whether the reduced texture at `address`, seen now, asks for its details.
	bool Asks(uint64_t address, Time now) {
		const auto* read = FindRead(address);
		auto*       file = read != nullptr ? &m_files.at(read->file) : nullptr;
		// The game gives the memory of a texture to another one: follow the file if it is known.
		auto& view = file != nullptr ? file->view : m_views[address];
		if (now - view.seen > OutOfView) {
			view = {now, now};
			if (file != nullptr) {
				file->whole = file->reduced;
			}
		}
		view.seen = now;
		if (file != nullptr && file->whole > file->reduced && now - file->loaded < file->hold) {
			view = {now, now};
			return false;
		}
		if (now - view.asked >= Patience + view.rest) {
			view.asked = now;
			view.rest  = std::min(view.rest * 2, HoldMax);
		}
		return now - view.asked < Patience;
	}

	std::map<uint64_t, Read>           m_reads; // by destination, without overlaps
	std::unordered_map<uint64_t, File> m_files;
	std::unordered_map<uint64_t, View> m_views; // by address, for memory no known read filled
};

} // namespace Libs::Graphics::MipStats

#endif
