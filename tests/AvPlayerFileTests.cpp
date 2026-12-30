#include "libs/avPlayer.cpp"
#include "common/archive.h"
#include "ArchiveTestFixture.h"

#include <array>
#include <chrono>
#include <cstdlib>
#include <new>
#include <thread>

namespace {
std::filesystem::path content_root;
}

namespace Libs::Graphics::PerfStats {
uint64_t SteadyUs() noexcept {
	static const auto epoch = std::chrono::steady_clock::now();
	return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - epoch).count();
}
}

namespace Libs::LibKernel {
struct PthreadPrivate {
	std::thread thread;
};
bool g_thread_create_fails = false;
int KYTY_SYSV_ABI PthreadCreate(Pthread* thread, const PthreadAttr*, pthread_entry_func_t entry,
                              void* arg, const char*) {
	if (g_thread_create_fails) {
		return EAGAIN;
	}
	*thread = new PthreadPrivate {std::thread([=] { entry(arg); })};
	return 0;
}
int KYTY_SYSV_ABI PthreadJoin(Pthread thread, void**) {
	thread->thread.join();
	delete thread;
	return 0;
}
int KYTY_SYSV_ABI PthreadDetach(Pthread thread) {
	thread->thread.detach();
	delete thread;
	return 0;
}
namespace FileSystem {
std::filesystem::path GetRealFilename(const std::string& path) {
	return path.starts_with("/app0/") ? content_root / path.substr(6) : std::filesystem::path {};
}
}
}

namespace {
using namespace Libs::Audio::AvPlayer;

void Check(bool condition, const char* message) {
	if (!condition) {
		std::fprintf(stderr, "AvPlayerFileTests: %s\n", message);
		std::abort();
	}
}

void CheckStream(FileStreamer& stream, const std::vector<uint8_t>& data) {
	auto* io = stream.Context();
	Check(io->seek(io->opaque, 0, AVSEEK_SIZE) == static_cast<int64_t>(data.size()), "query size");
	Check(io->seek(io->opaque, 65531, SEEK_SET | AVSEEK_FORCE) == 65531, "seek across block boundary");
	std::array<uint8_t, 32> bytes {};
	Check(io->read_packet(io->opaque, bytes.data(), bytes.size()) == bytes.size() &&
	          std::equal(bytes.begin(), bytes.end(), data.begin() + 65531), "read across block boundary");
	Check(io->seek(io->opaque, -16, SEEK_CUR) == 65547, "seek relative to cursor");
	Check(io->seek(io->opaque, INT64_MIN, SEEK_CUR) < 0 &&
	          io->seek(io->opaque, INT64_MAX, SEEK_END) < 0 &&
	          io->seek(io->opaque, 0, 12345) < 0, "reject invalid and overflowing seeks");
	Check(io->seek(io->opaque, 0, SEEK_CUR) == 65547, "rejected seeks preserve the cursor");
	Check(io->seek(io->opaque, -7, SEEK_END) == static_cast<int64_t>(data.size() - 7), "seek near end");
	Check(io->read_packet(io->opaque, bytes.data(), bytes.size()) == 7 &&
	          std::equal(bytes.begin(), bytes.begin() + 7, data.end() - 7), "short read at end");
	Check(io->read_packet(io->opaque, bytes.data(), bytes.size()) == AVERROR_EOF, "report EOF");
	Check(io->seek(io->opaque, 11, SEEK_END) == static_cast<int64_t>(data.size() + 11) &&
	          io->read_packet(io->opaque, bytes.data(), bytes.size()) == AVERROR_EOF, "read beyond end");
	Check(io->seek(io->opaque, 0, SEEK_SET) == 0, "rewind");
	std::vector<uint8_t> buffered(data.size());
	Check(avio_read(io, buffered.data(), static_cast<int>(buffered.size())) == buffered.size() &&
	          buffered == data, "FFmpeg buffered reads preserve content");
	Check(avio_seek(io, 123, SEEK_SET) == 123 &&
	          avio_read(io, bytes.data(), bytes.size()) == bytes.size() &&
	          std::equal(bytes.begin(), bytes.end(), data.begin() + 123), "FFmpeg seeks reset buffered reads");
}

struct GuestHeap {
	std::vector<std::pair<uint8_t*, uint32_t>> live;
	unsigned allocations = 0;
	bool Owns(const uint8_t* buffer, uint32_t size) const {
		return std::any_of(live.begin(), live.end(), [&](const auto& block) {
			return buffer >= block.first && buffer + size <= block.first + block.second;
		});
	}
};

template <typename Wait, typename Notify>
void CheckStopWakesWaiter(Wait wait, Notify notify, const char* message) {
	constexpr unsigned rounds = 20000;
	constexpr unsigned delays = 400;
	std::atomic_bool   stop {false};
	std::atomic_uint   started {0};
	std::atomic_uint   finished {0};
	std::thread waiter([&] {
		for (unsigned round = 1; round <= rounds; ++round) {
			while (started < round) {
			}
			wait(stop);
			finished = round;
		}
	});
	for (unsigned round = 1; round <= rounds; ++round) {
		stop    = false;
		started = round;
		for (volatile unsigned i = 0; i < round % delays; i = i + 1) {
		}
		stop = true;
		notify();
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (finished < round) {
			Check(std::chrono::steady_clock::now() < deadline, message);
		}
	}
	waiter.join();
}

void CheckNotifyIsNotLost() {
	const std::atomic_bool finished {false};
	PacketMonitor          monitor;
	PacketQueue            packets(monitor, AVPLAYER_DEMUX_BUFFER_MIN);
	CheckStopWakesWaiter([&](const std::atomic_bool& stop) { packets.WaitPop(stop, finished); },
	                     [&] { packets.Notify(); }, "stop wakes a packet queue waiter");
	WorkQueue<int> work;
	CheckStopWakesWaiter([&](const std::atomic_bool& stop) { work.WaitPop(stop); },
	                     [&] { work.Notify(); }, "stop wakes a work queue waiter");
}

struct Callbacks {
	const std::vector<uint8_t>& data;
	unsigned opens = 0;
	unsigned closes = 0;
	bool premature_eof = false;
	// When set, every read must land in a buffer from this allocator: the game's callback may
	// read through AMPR, which accepts only guest memory.
	const GuestHeap* heap = nullptr;
	bool foreign_buffer = false;
	uint64_t missing_bytes = 0; // reported by Size, absent from data
};
int KYTY_SYSV_ABI Open(void* object, const char*) {
	++static_cast<Callbacks*>(object)->opens;
	return 0;
}
int KYTY_SYSV_ABI Close(void* object) {
	++static_cast<Callbacks*>(object)->closes;
	return 0;
}
int KYTY_SYSV_ABI Read(void* object, uint8_t* buffer, uint64_t offset, uint32_t size) {
	auto& state = *static_cast<Callbacks*>(object);
	if (state.heap != nullptr && !state.heap->Owns(buffer, size)) {
		state.foreign_buffer = true;
	}
	if (state.premature_eof) {
		return 0;
	}
	const auto bytes = std::min<uint64_t>(size, state.data.size() - offset);
	std::memcpy(buffer, state.data.data() + offset, bytes);
	return static_cast<int>(bytes);
}
uint64_t KYTY_SYSV_ABI Size(void* object) {
	const auto& state = *static_cast<Callbacks*>(object);
	return state.data.size() + state.missing_bytes;
}

struct VideoMemory {
	unsigned allocations        = 0;
	unsigned deallocations      = 0;
	void*    protected_buffer   = nullptr;
	bool     released_protected = false;
};
void* KYTY_SYSV_ABI Allocate(void* object, uint32_t alignment, uint32_t size) {
	Check(alignment == 0x100, "video allocation alignment");
	++static_cast<VideoMemory*>(object)->allocations;
	return ::operator new(size, std::align_val_t(alignment), std::nothrow);
}
void KYTY_SYSV_ABI Deallocate(void* object, void* data) {
	auto& memory = *static_cast<VideoMemory*>(object);
	++memory.deallocations;
	memory.released_protected |= data == memory.protected_buffer;
	::operator delete(data, std::align_val_t(0x100));
}

constexpr unsigned FILM_FRAMES = 90;

std::array<uint8_t, 50> VideoFrame(unsigned index) {
	// A 16x16 red MPEG-4 intra frame at 30 Hz; repeat it with increasing VOP times.
	std::array<uint8_t, 50> frame {
	    0x00, 0x00, 0x01, 0xb0, 0x01, 0x00, 0x00, 0x01, 0xb5, 0x89,
	    0x13, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x20, 0x00,
	    0xc4, 0x8d, 0x88, 0x00, 0xf5, 0x00, 0x84, 0x02, 0x14, 0x63,
	    0x00, 0x00, 0x01, 0xb3, 0x00, 0x10, 0x07, 0x00, 0x00, 0x01,
	    0xb6, 0x10, 0x60, 0x51, 0x85, 0x06, 0xd8, 0x2c, 0x81, 0xe0};
	frame[41] = static_cast<uint8_t>(0x10 + index / 2);
	frame[42] = index % 2 == 0 ? 0x60 : 0xe0;
	return frame;
}

void CheckVideoReadAhead(const std::filesystem::path& root) {
	{
		Common::File output;
		Check(output.Create(root / "movie.m4v"), "create video fixture");
		for (unsigned i = 0; i < 24; ++i) {
			const auto frame = VideoFrame(i);
			output.Write(frame.data(), frame.size());
		}
	}
	VideoMemory memory;
	const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
	Source source(allocator, {}, {}, 6, false, 0);
	Check(source.Init("/app0/movie.m4v", AvPlayerSourceFileMp4, 0) == 0, "open video fixture");
	source.SetSync(1);
	Check(source.Start() == 0, "start video workers");
	AvPlayerFrameInfoEx info {};
	for (unsigned i = 0; i < 8; ++i) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
		while (!source.Video(&info)) {
			Check(std::chrono::steady_clock::now() < deadline, "decode steady-state video");
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}
	// Let the producer refill, then model the game's immediate late-frame retries.
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	for (unsigned i = 0; i < 3; ++i) {
		const auto previous = info.time_stamp;
		Check(source.Video(&info), "six output buffers keep three video frames ready beside two held ones");
		Check(info.time_stamp > previous, "video retries return successive frames");
	}
	Check(source.Pause() == 0, "pause video");
	memory.protected_buffer = info.data;
	std::array<uint8_t, 256> current {};
	std::memcpy(current.data(), info.data, current.size());
	Check(!source.Video(&info) && info.data == memory.protected_buffer,
	      "failed video get preserves output");
	Check(source.Start() == 0, "restart video with retained current output");
	Check(!memory.released_protected &&
	          std::memcmp(current.data(), memory.protected_buffer, current.size()) == 0,
	      "restart preserves output until the next successful video get");
	Check(memory.allocations - memory.deallocations == 6, "restart keeps held buffers without allocating more");
	Check(source.Stop() == 0 && memory.allocations == memory.deallocations,
	      "stop releases all video buffers");
}

void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
	_putenv_s(name, value);
#else
	setenv(name, value, 1);
#endif
}

// Marks a delivered frame the way a game's late copy would see it, then counts the Video() calls after which the
// decoder (blocked on a free buffer, given 50 ms each time) has not rewritten it yet.
unsigned DeliveriesBeforeRewrite(const char* hold, int buffers) {
	SetEnv("KYTY_AVPLAYER_HOLD", hold);
	VideoMemory memory;
	const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
	Source source(allocator, {}, {}, buffers, false, 0);
	Check(source.Init("/app0/movie.m4v", AvPlayerSourceFileMp4, 0) == 0, "open held-buffer fixture");
	source.SetSync(1);
	Check(source.Start() == 0, "start held-buffer fixture");
	AvPlayerFrameInfoEx info {};
	auto next = [&] {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
		while (!source.Video(&info)) {
			Check(std::chrono::steady_clock::now() < deadline, "decode held-buffer fixture");
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	};
	next();
	auto* marked = static_cast<uint8_t*>(info.data);
	std::memset(marked, 0xa5, 256);
	unsigned survived = 0;
	for (; survived < 4; ++survived) {
		next();
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		if (std::any_of(marked, marked + 256, [](uint8_t b) { return b != 0xa5; })) {
			break;
		}
	}
	Check(memory.allocations == static_cast<unsigned>(buffers), "holding buffers allocates nothing more");
	Check(source.Stop() == 0 && memory.allocations == memory.deallocations, "stop releases held buffers");
	SetEnv("KYTY_AVPLAYER_HOLD", "");
	return survived;
}

void CheckHeldBuffers() {
	Check(DeliveriesBeforeRewrite("0", 6) == 0, "hold 0 gives a replaced buffer straight back to the decoder");
	Check(DeliveriesBeforeRewrite("1", 6) == 1, "hold 1 keeps a buffer through one more delivery");
	Check(DeliveriesBeforeRewrite("", 6) == 2, "the default keeps a buffer through two more deliveries");
	Check(DeliveriesBeforeRewrite("", 3) == 1, "three buffers shrink the hold to one");
	Check(DeliveriesBeforeRewrite("", 2) == 0, "two buffers leave nothing to hold");
}

// Polls a clock-synced source 300 ms after its start, with six frames of the 30 Hz fixture ready and all due.
uint64_t FirstFrameAfterLatePoll(const char* skip) {
	SetEnv("KYTY_AVPLAYER_SKIP_LATE", skip);
	VideoMemory memory;
	const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
	Source source(allocator, {}, {}, 6, false, 0);
	Check(source.Init("/app0/movie.m4v", AvPlayerSourceFileMp4, 0) == 0, "open late-poll fixture");
	Check(source.Start() == 0, "start late-poll fixture");
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	AvPlayerFrameInfoEx info {};
	Check(!source.Video(&info), "the first poll after Start gets no frame, even a late one");
	Check(source.Video(&info), "a late poll gets a frame");
	Check(source.Stop() == 0 && memory.allocations == memory.deallocations, "stop releases skipped buffers");
	SetEnv("KYTY_AVPLAYER_SKIP_LATE", "");
	return info.time_stamp;
}

void CheckSkipLateVideo() {
	Check(FirstFrameAfterLatePoll("0") == 0, "KYTY_AVPLAYER_SKIP_LATE=0 gets the oldest ready frame");
	Check(FirstFrameAfterLatePoll("") >= 100, "by default a late poll gets the newest due frame");
}

void CheckFileUriSource() {
	VideoMemory memory;
	const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
	Source source(allocator, {}, {}, 2, false, 0);
	Check(source.Init("FILE:///app0/movie.m4v", AvPlayerSourceUnknown, 0) == 0,
	      "open a file:// source and detect its type from the path");
	Source missing(allocator, {}, {}, 2, false, 0);
	Check(missing.Init("file://", AvPlayerSourceFileMp4, 0) != 0, "reject an empty file:// source");
}

// Events arrive on the player's event thread: Is() waits for the expected count, then a little
// longer so that an extra event would be seen.
struct Events {
	std::mutex              mutex;
	std::condition_variable condition;
	std::vector<int32_t>    ids;
	bool                    Is(int32_t id, unsigned expected) {
		const auto count = [&] { return static_cast<unsigned>(std::count(ids.begin(), ids.end(), id)); };
		std::unique_lock lock(mutex);
		condition.wait_for(lock, std::chrono::seconds(2), [&] { return count() >= expected; });
		condition.wait_for(lock, std::chrono::milliseconds(30), [&] { return count() > expected; });
		return count() == expected;
	}
};
void KYTY_SYSV_ABI RecordStopEvent(void* object, int32_t id, int32_t, void*) {
	auto&           events = *static_cast<Events*>(object);
	std::lock_guard lock(events.mutex);
	events.ids.push_back(id);
	events.condition.notify_all();
}

// Plays the 24-frame fixture to its end and returns the number of video frames received.
unsigned PlayToEnd(AvPlayerInternal* player) {
	unsigned            frames   = 0;
	const auto          deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	AvPlayerFrameInfoEx info {};
	while (AvPlayerIsActive(player) != 0) {
		Check(std::chrono::steady_clock::now() < deadline, "play the stream to its end");
		frames += AvPlayerGetVideoDataEx(player, &info);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return frames;
}

void CheckStopAtEndOfStream() {
	VideoMemory memory;
	Events      events;
	const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
	AvPlayerInitDataEx init{.this_size = sizeof(init), .memory_replacement = allocator, .event_replacement = {&events, RecordStopEvent}, .num_output_video_framebuffers = 6};
	AvPlayerInternal* player = nullptr;
	Check(AvPlayerInitEx(&init, &player) == 0 && player != nullptr, "create extended player");
	constexpr std::string_view path = "/app0/movie.m4v";
	const AvPlayerSourceDetails details{.uri = {path.data(), uint32_t(path.size())}, .source_type = AvPlayerSourceFileMp4};
	Check(AvPlayerAddSourceEx(player, AvPlayerUriTypeSource, &details) == 0, "add counted video source");
	AvPlayerStreamInfoEx stream{};
	Check(AvPlayerGetStreamInfoEx(player, 0, &stream) == 0 && stream.this_size == sizeof(stream) &&
	          stream.type == AvPlayerStreamVideo && stream.details.video.width == 16 && stream.details.video.height == 16,
	      "return extended video stream metadata");
	Check(AvPlayerGetStreamInfoEx(player, UINT32_MAX, &stream) == AVPLAYER_ERROR_OPERATION_FAILED &&
	          stream.this_size == sizeof(stream) && stream.type == AvPlayerStreamUnknown && stream.details.video.width == 0,
	      "clear extended metadata and keep the size on invalid stream index");
	Check(AvPlayerSetAvSyncMode(player, 1) == 0, "free-running video");
	Check(AvPlayerIsActive(player) != 0 && events.Is(AVPLAYER_EVENT_STATE_STOP, 0),
	      "a source that has not started does not stop");

	Check(AvPlayerStart(player) == 0, "start playback");
	Check(PlayToEnd(player) == 24, "receive every video frame");
	Check(events.Is(AVPLAYER_EVENT_STATE_STOP, 1), "the natural end reports STATE_STOP");
	AvPlayerFrameInfoEx info {};
	Check(AvPlayerGetVideoDataEx(player, &info) == 0 && AvPlayerIsActive(player) == 0 &&
	          events.Is(AVPLAYER_EVENT_STATE_STOP, 1),
	      "polling after the end does not repeat STATE_STOP");
	Check(AvPlayerStop(player) == 0 && events.Is(AVPLAYER_EVENT_STATE_STOP, 1),
	      "stopping an ended stream does not repeat STATE_STOP");

	Check(AvPlayerStart(player) == 0, "restart playback");
	Check(PlayToEnd(player) == 24 && events.Is(AVPLAYER_EVENT_STATE_STOP, 2),
	      "a restarted stream reports its end again");

	Check(AvPlayerSetLooping(player, 1) == 0 && AvPlayerStart(player) == 0, "start looping");
	unsigned   frames   = 0;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
	while (frames < 60) {
		Check(std::chrono::steady_clock::now() < deadline, "loop past the end of the stream");
		Check(AvPlayerIsActive(player) != 0, "a looping stream stays active");
		frames += AvPlayerGetVideoDataEx(player, &info);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	Check(events.Is(AVPLAYER_EVENT_STATE_STOP, 2), "a looping stream does not report its end");
	Check(AvPlayerStop(player) == 0 && events.Is(AVPLAYER_EVENT_STATE_STOP, 3),
	      "an explicit stop reports STATE_STOP");
	Check(AvPlayerClose(player) == 0 && events.Is(AVPLAYER_EVENT_STATE_STOP, 3) &&
	          memory.allocations == memory.deallocations,
	      "close a stopped player");
}
// The end of a stream reaches a game twice: IsActive turns false for the threads that poll it, and
// STATE_STOP arrives on the event thread. The event must not come first for any polling thread.
void CheckStopWaitsForPollers() {
	using Clock = std::chrono::steady_clock;
	using std::chrono::milliseconds;
	enum class Then { Poll, Nothing, Stop, Start, Jump, Close };
	for (const auto then: {Then::Poll, Then::Nothing, Then::Stop, Then::Start, Then::Jump, Then::Close}) {
		VideoMemory memory;
		Events      events;
		const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
		auto* player = create_player(allocator, {}, {&events, RecordStopEvent}, false, 6);
		Check(add_source(player, "/app0/movie.m4v", AvPlayerSourceFileMp4) == 0, "add video source");
		Check(AvPlayerSetAvSyncMode(player, 1) == 0, "free-running video");
		Check(AvPlayerStart(player) == 0, "start playback");
		Check(AvPlayerIsActive(player) != 0, "the slow thread polls the playing player");
		Clock::time_point end;
		std::thread([&] {
			PlayToEnd(player);
			end = Clock::now();
		}).join();
		Check(events.Is(AVPLAYER_EVENT_STATE_STOP, 0), "STATE_STOP waits for the slow thread");
		unsigned expected = 0;
		switch (then) {
			case Then::Poll:
				std::this_thread::sleep_for(milliseconds(100));
				Check(events.Is(AVPLAYER_EVENT_STATE_STOP, 0), "STATE_STOP still waits for the slow thread");
				Check(AvPlayerIsActive(player) == 0 && events.Is(AVPLAYER_EVENT_STATE_STOP, 1) &&
				          Clock::now() - end < AVPLAYER_END_EVENT_LIMIT,
				      "STATE_STOP follows the last thread that learns the end");
				expected = 1;
				break;
			case Then::Nothing:
				Check(events.Is(AVPLAYER_EVENT_STATE_STOP, 1) &&
				          Clock::now() - end >= AVPLAYER_END_EVENT_LIMIT - milliseconds(20),
				      "a thread that stopped polling delays STATE_STOP only for a while");
				expected = 1;
				break;
			case Then::Stop:
				Check(AvPlayerStop(player) == 0, "stop the ended player");
				expected = 1;
				break;
			case Then::Start: Check(AvPlayerStart(player) == 0, "restart the ended player"); break;
			case Then::Jump: Check(AvPlayerJumpToTime(player, 0) == 0, "jump in the ended player"); break;
			case Then::Close: Check(AvPlayerClose(player) == 0, "close the ended player"); break;
		}
		std::this_thread::sleep_for(AVPLAYER_END_EVENT_LIMIT + milliseconds(100));
		Check(events.Is(AVPLAYER_EVENT_STATE_STOP, expected), "no stale or repeated STATE_STOP");
		if (then != Then::Close) {
			Check(AvPlayerClose(player) == 0, "close the player");
		}
	}

	VideoMemory memory;
	Events      events;
	const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
	auto* player = create_player(allocator, {}, {&events, RecordStopEvent}, false, 6);
	Check(add_source(player, "/app0/movie.m4v", AvPlayerSourceFileMp4) == 0, "add video source");
	Check(AvPlayerSetAvSyncMode(player, 1) == 0, "free-running video");
	Check(AvPlayerStart(player) == 0, "start playback");
	const auto          deadline = Clock::now() + std::chrono::seconds(2);
	auto                last     = Clock::now();
	AvPlayerFrameInfoEx info {};
	const auto          stopped = [&] {
		std::lock_guard lock(events.mutex);
		return !events.ids.empty() && events.ids.back() == AVPLAYER_EVENT_STATE_STOP;
	};
	while (!stopped()) {
		Check(Clock::now() < deadline, "a game that never polls IsActive gets STATE_STOP");
		if (AvPlayerGetVideoDataEx(player, &info) != 0) {
			last = Clock::now();
		}
		std::this_thread::sleep_for(milliseconds(1));
	}
	Check(Clock::now() - last < AVPLAYER_END_EVENT_LIMIT, "without IsActive STATE_STOP comes at once");
	Check(AvPlayerClose(player) == 0, "close the player");
}

void* KYTY_SYSV_ABI HeapAllocate(void* object, uint32_t, uint32_t size) {
	auto& heap = *static_cast<GuestHeap*>(object);
	auto* block = new uint8_t[size];
	heap.live.emplace_back(block, size);
	++heap.allocations;
	return block;
}
void KYTY_SYSV_ABI HeapDeallocate(void* object, void* memory) {
	auto& live = static_cast<GuestHeap*>(object)->live;
	const auto it = std::find_if(live.begin(), live.end(),
	                             [&](const auto& block) { return block.first == memory; });
	Check(it != live.end(), "deallocate a block of this allocator");
	delete[] it->first;
	live.erase(it);
}

struct EventLog {
	std::mutex              mutex;
	std::condition_variable condition;
	std::vector<int32_t>    ids;
	std::thread::id         thread;
	AvPlayerInternal*       close_on_ready          = nullptr;
	bool                    add_source_returned     = false;
	bool                    ready_waited_for_caller = false;
};
void KYTY_SYSV_ABI RecordEvent(void* object, int32_t id, int32_t, void*) {
	auto&            log = *static_cast<EventLog*>(object);
	std::unique_lock lock(log.mutex);
	if (id == AVPLAYER_EVENT_STATE_READY) {
		log.ready_waited_for_caller = log.condition.wait_for(
		    lock, std::chrono::seconds(2), [&] { return log.add_source_returned; });
		if (log.close_on_ready != nullptr) {
			Check(AvPlayerClose(log.close_on_ready) == 0, "close the player from its READY handler");
		}
	}
	log.ids.push_back(id);
	log.thread = std::this_thread::get_id();
	log.condition.notify_all();
}

void CheckStateEvents() {
	struct Case {
		bool auto_start;
		bool close_on_ready;
		bool stop;
	};
	for (const auto test: {Case {false, false, false}, Case {true, false, false}, Case {true, true, false},
	                       Case {true, false, true}}) {
		VideoMemory                memory;
		EventLog                   log;
		const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
		auto* player = create_player(allocator, {}, {&log, RecordEvent}, test.auto_start, 6);
		log.close_on_ready = test.close_on_ready ? player : nullptr;
		Check(add_source(player, "/app0/movie.m4v", AvPlayerSourceFileMp4) == 0, "add video source");
		std::unique_lock lock(log.mutex);
		log.add_source_returned = true;
		log.condition.notify_all();
		auto expected = test.auto_start && !test.close_on_ready
		                          ? std::vector {AVPLAYER_EVENT_STATE_READY, AVPLAYER_EVENT_STATE_PLAY}
		                          : std::vector {AVPLAYER_EVENT_STATE_READY};
		Check(log.condition.wait_for(lock, std::chrono::seconds(5),
		                             [&] { return log.ids.size() == expected.size(); }),
		      "deliver the state events");
		Check(log.ready_waited_for_caller && log.thread != std::this_thread::get_id(),
		      "AddSource returns while the READY handler runs on the player's event thread");
		if (test.stop) {
			lock.unlock();
			Check(AvPlayerStop(player) == 0, "stop the playing player");
			lock.lock();
			expected.push_back(AVPLAYER_EVENT_STATE_STOP);
			Check(log.condition.wait_for(lock, std::chrono::seconds(5),
			                             [&] { return log.ids.size() == expected.size(); }),
			      "deliver STOP after PLAY");
		}
		lock.unlock();
		if (test.close_on_ready) {
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		} else {
			Check(AvPlayerClose(player) == 0, "close the player");
		}
		std::lock_guard final_lock(log.mutex);
		Check(log.ids == expected, "state events keep their order and stop at close");
	}
	VideoMemory                memory;
	EventLog                   log;
	const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
	Libs::LibKernel::g_thread_create_fails = true;
	auto* silent = create_player(allocator, {}, {}, false, 6);
	Check(create_player(allocator, {}, {&log, RecordEvent}, false, 6) == nullptr && silent != nullptr,
	      "a player with an event callback needs its event thread");
	Libs::LibKernel::g_thread_create_fails = false;
	Check(AvPlayerClose(silent) == 0, "close the player without events");
}

void CheckManualStartAndPause() {
	VideoMemory                memory;
	EventLog                   log;
	const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
	auto* player = create_player(allocator, {}, {&log, RecordEvent}, false, 6);
	Check(add_source(player, "/app0/movie.m4v", AvPlayerSourceFileMp4) == 0, "add manual source");
	Check(memory.allocations == 0, "a manual source allocates no buffer before start");
	{
		std::lock_guard lock(log.mutex);
		log.add_source_returned = true;
		log.condition.notify_all();
	}
	Check(AvPlayerStart(player) == 0, "start the manual video source");
	std::unique_lock     lock(log.mutex);
	std::vector<int32_t> expected {AVPLAYER_EVENT_STATE_READY, AVPLAYER_EVENT_STATE_PLAY};
	Check(log.condition.wait_for(lock, std::chrono::seconds(5),
	                             [&] { return log.ids.size() == expected.size(); }),
	      "deliver PLAY when an explicit start succeeds");
	lock.unlock();
	Check(AvPlayerPause(player) == 0, "pause the playing video");
	lock.lock();
	expected.push_back(AVPLAYER_EVENT_STATE_PAUSE);
	Check(log.condition.wait_for(lock, std::chrono::seconds(5),
	                             [&] { return log.ids.size() == expected.size(); }),
	      "deliver PAUSE when the video pauses");
	Check(log.ids == expected, "an explicit start and pause keep their ids");
	lock.unlock();
	Check(AvPlayerClose(player) == 0, "close the manual player");
}

void CheckFailedAutoStartEvents() {
	VideoMemory                memory;
	EventLog                   log;
	const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
	auto* player = create_player(allocator, {}, {&log, RecordEvent}, true, 6);
	Libs::LibKernel::g_thread_create_fails = true;
	const auto rc = add_source(player, "/app0/movie.m4v", AvPlayerSourceFileMp4);
	Libs::LibKernel::g_thread_create_fails = false;
	Check(rc != 0, "report a failed auto-start");
	{
		std::lock_guard lock(log.mutex);
		log.add_source_returned = true;
		log.condition.notify_all();
	}
	const std::vector<int32_t> expected {AVPLAYER_EVENT_STATE_READY};
	std::unique_lock          lock(log.mutex);
	Check(log.condition.wait_for(lock, std::chrono::seconds(5),
	                             [&] { return !log.ids.empty(); }),
	      "deliver READY for the failed auto-start");
	Check(!log.condition.wait_for(lock, std::chrono::milliseconds(200),
	                              [&] { return log.ids.size() > expected.size(); }),
	      "a failed auto-start delivers no PLAY");
	Check(log.ids == expected, "a failed auto-start delivers only READY");
	lock.unlock();
	Check(AvPlayerClose(player) == 0, "close the failed-start player");
}

void CheckAudioStopEvent(const std::filesystem::path& root) {
	const std::vector<uint8_t> samples(4096);
	std::vector<uint8_t>       wave(44 + samples.size(), 0);
	std::memcpy(wave.data(), "RIFF", 4);
	const auto riff_size = static_cast<uint32_t>(wave.size() - 8);
	std::memcpy(wave.data() + 4, &riff_size, 4);
	std::memcpy(wave.data() + 8, "WAVEfmt ", 8);
	const uint32_t fmt_size    = 16;
	const uint32_t format      = 1;
	const uint32_t channels    = 1;
	const uint32_t sample_rate = 44100;
	const uint32_t bits        = 16;
	const uint32_t block_align = channels * bits / 8;
	const uint32_t byte_rate   = sample_rate * block_align;
	std::memcpy(wave.data() + 16, &fmt_size, 4);
	std::memcpy(wave.data() + 20, &format, 2);
	std::memcpy(wave.data() + 22, &channels, 2);
	std::memcpy(wave.data() + 24, &sample_rate, 4);
	std::memcpy(wave.data() + 28, &byte_rate, 4);
	std::memcpy(wave.data() + 32, &block_align, 2);
	std::memcpy(wave.data() + 34, &bits, 2);
	std::memcpy(wave.data() + 36, "data", 4);
	const auto data_size = static_cast<uint32_t>(samples.size());
	std::memcpy(wave.data() + 40, &data_size, 4);
	std::memcpy(wave.data() + 44, samples.data(), samples.size());
	{
		Common::File output;
		Check(output.Create(root / "audio.m4v"), "create audio fixture");
		output.Write(wave.data(), static_cast<uint32_t>(wave.size()));
	}
	VideoMemory                memory;
	EventLog                   log;
	const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
	auto* player = create_player(allocator, {}, {&log, RecordEvent}, true, 6);
	Check(add_source(player, "/app0/audio.m4v", AvPlayerSourceFileMp4) == 0, "add audio source");
	Check(AvPlayerSetLooping(player, 1) == 0, "loop the audio source");
	std::unique_lock     lock(log.mutex);
	std::vector<int32_t> expected {AVPLAYER_EVENT_STATE_READY, AVPLAYER_EVENT_STATE_PLAY};
	log.add_source_returned = true;
	log.condition.notify_all();
	Check(log.condition.wait_for(lock, std::chrono::seconds(5),
	                             [&] { return log.ids.size() == expected.size(); }),
	      "deliver the audio state events");
	lock.unlock();
	Check(AvPlayerStop(player) == 0, "stop the audio source");
	lock.lock();
	expected.push_back(AVPLAYER_EVENT_STATE_STOP);
	Check(log.condition.wait_for(lock, std::chrono::seconds(5),
	                             [&] { return log.ids.size() == expected.size(); }),
	      "deliver STOP for an audio source");
	Check(log.ids == expected, "an audio stop keeps its event order");
	lock.unlock();
	Check(AvPlayerClose(player) == 0, "close the audio player");
}

void WriteFilm(const std::filesystem::path& path) {
	constexpr uint32_t frame_bytes = 8192;
	constexpr uint32_t sound_bytes = 48000 / 30 * 2;
	std::vector<uint8_t> film;
	const auto text = [&](const char* value) { film.insert(film.end(), value, value + 4); };
	const auto numbers = [&](std::initializer_list<uint32_t> values, int bytes) {
		for (const auto value: values) {
			for (int i = 0; i < bytes; ++i) {
				film.push_back(static_cast<uint8_t>(value >> (8 * i)));
			}
		}
	};
	const auto chunk = [&](const char* name, const auto& body) {
		text(name);
		const auto start = film.size();
		numbers({0}, 4);
		body();
		const auto size = static_cast<uint32_t>(film.size() - start - 4);
		for (int i = 0; i < 4; ++i) {
			film[start + i] = static_cast<uint8_t>(size >> (8 * i));
		}
	};
	chunk("RIFF", [&] {
		text("AVI ");
		chunk("LIST", [&] {
			text("hdrl");
			chunk("avih", [&] {
				numbers({33333, 0, 0, 0, FILM_FRAMES, 0, 2, 0, 16, 16, 0, 0, 0, 0}, 4);
			});
			chunk("LIST", [&] {
				text("strl");
				chunk("strh", [&] {
					text("vids");
					text("FMP4");
					numbers({0, 0, 0, 1, 30, 0, FILM_FRAMES, frame_bytes, 0, 0, 0, 0}, 4);
				});
				chunk("strf", [&] {
					numbers({40, 16, 16}, 4);
					numbers({1, 24}, 2);
					text("FMP4");
					numbers({768, 0, 0, 0, 0}, 4);
				});
			});
			chunk("LIST", [&] {
				text("strl");
				chunk("strh", [&] {
					text("auds");
					numbers({0, 0, 0, 0, 2, 96000, 0, FILM_FRAMES * sound_bytes / 2, sound_bytes, 0,
					         2, 0, 0}, 4);
				});
				chunk("strf", [&] {
					numbers({1, 1}, 2);
					numbers({48000, 96000}, 4);
					numbers({2, 16}, 2);
				});
			});
		});
		chunk("LIST", [&] {
			text("movi");
			for (unsigned i = 0; i < FILM_FRAMES; ++i) {
				chunk("00dc", [&] {
					const auto frame = VideoFrame(0);
					film.insert(film.end(), frame.begin(), frame.end());
					film.resize(film.size() + frame_bytes - frame.size());
				});
				chunk("01wb", [&] { film.resize(film.size() + sound_bytes); });
			}
		});
	});
	Common::File output;
	Check(output.Create(path), "create film fixture");
	output.Write(film.data(), static_cast<uint32_t>(film.size()));
}

template <typename Info>
void TakeWholeStream(Source& source, bool (Source::*take)(Info*), const char* message) {
	constexpr uint64_t last_ms = (FILM_FRAMES - 1) * 1000 / 30;
	Info info {};
	do {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!(source.*take)(&info)) {
			Check(std::chrono::steady_clock::now() < deadline, message);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	} while (info.time_stamp < last_ms);
}

void* KYTY_SYSV_ABI AllocateReadBuffer(void* object, uint32_t, uint32_t size) {
	return Allocate(object, 0x100, size);
}

// A damaged packet costs its frame, and playback that cannot go on still ends for the game.
void CheckDamagedStreams(const std::filesystem::path& root) {
	std::vector<uint8_t> movie;
	for (unsigned i = 0; i < 24; ++i) {
		auto frame = VideoFrame(i);
		if (i == 12) {
			frame[43] &= 0x1f; // quantizer 0, which no MPEG-4 frame has
		}
		movie.insert(movie.end(), frame.begin(), frame.end());
	}
	{
		Common::File output;
		Check(output.Create(root / "damaged.m4v"), "create damaged fixture");
		output.Write(movie.data(), static_cast<uint32_t>(movie.size()));
	}
	const auto play = [](const AvPlayerFileReplacement& files, const char* path, bool looping) {
		VideoMemory memory;
		Events      events;
		const AvPlayerMemAllocator allocator {&memory, AllocateReadBuffer, Deallocate, Allocate, Deallocate};
		auto* player = create_player(allocator, files, {&events, RecordStopEvent}, false, 6);
		Check(add_source(player, path, AvPlayerSourceFileMp4) == 0, "add damaged source");
		Check(AvPlayerSetAvSyncMode(player, 1) == 0, "free-running damaged video");
		Check(AvPlayerSetLooping(player, looping) == 0, "set looping");
		Check(AvPlayerStart(player) == 0, "start damaged playback");
		const auto frames = PlayToEnd(player);
		Check(events.Is(AVPLAYER_EVENT_STATE_STOP, 1), "a damaged stream did not report its end");
		Check(AvPlayerClose(player) == 0, "close damaged player");
		return frames;
	};
	Check(play({}, "/app0/damaged.m4v", false) == 23, "a damaged packet cost more than its frame");
	// The file is shorter than its size says, so reading it fails even when it loops.
	Callbacks callbacks {movie};
	callbacks.missing_bytes = 1;
	const AvPlayerFileReplacement files {&callbacks, Open, Close, Read, Size};
	for (const bool looping: {false, true}) {
		play(files, "callback", looping);
	}
}

void CheckStreamsAreIndependent(const std::filesystem::path& root) {
	WriteFilm(root / "film.avi");
	VideoMemory memory;
	const AvPlayerMemAllocator allocator {&memory, Allocate, Deallocate, Allocate, Deallocate};
	const auto open = [&](Source& source) {
		Check(source.Init("/app0/film.avi", AvPlayerSourceFileMp4, 0) == 0, "open film fixture");
		source.SetSync(1);
		Check(source.Start() == 0, "start film workers");
	};
	{
		Source source(allocator, {}, {}, 6, false, AVPLAYER_DEMUX_BUFFER_MIN);
		open(source);
		TakeWholeStream(source, &Source::Audio, "sound arrives while no picture is taken");
		TakeWholeStream(source, &Source::Video, "the pictures arrive after the sound");
	}
	{
		Source source(allocator, {}, {}, 6, false, AVPLAYER_DEMUX_BUFFER_MIN);
		open(source);
		TakeWholeStream(source, &Source::Video, "pictures arrive while no sound is taken");
		TakeWholeStream(source, &Source::Audio, "the sound arrives after the pictures");
	}
	Check(memory.allocations == memory.deallocations, "both sources release their buffers");
}

void CheckPacketLimits() {
	constexpr int packet_bytes = 1000;
	const auto packet = [](int size) {
		Packet value(av_packet_alloc());
		value->size = size;
		return DemuxPacket {std::move(value)};
	};
	std::atomic_bool stop     = false;
	std::atomic_bool finished = false;
	PacketMonitor monitor;
	PacketQueue   video(monitor, packet_bytes);
	PacketQueue   audio(monitor, packet_bytes);
	Check(audio.Push(packet(1), &video, stop) && video.Push(packet(packet_bytes), &audio, stop),
	      "fill the video queue");
	const auto push_in_thread = [&](int size, std::atomic_bool& pushed) {
		return std::thread([&, size] { pushed = video.Push(packet(size), &audio, stop); });
	};
	const auto stays_blocked = [](const std::atomic_bool& pushed) {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		return !pushed;
	};
	std::atomic_bool second = false;
	auto             thread = push_in_thread(packet_bytes, second);
	Check(stays_blocked(second), "a full queue waits while the other stream has packets");
	Check(audio.WaitPop(stop, finished).has_value(), "drain the other stream");
	thread.join();
	Check(second, "a full queue grows once the other stream is empty");
	Check(audio.Push(packet(1), &video, stop), "refill the other stream");
	std::atomic_bool third = false;
	thread = push_in_thread(1, third);
	Check(stays_blocked(third), "a grown queue waits again once the other stream has packets");
	Check(audio.WaitPop(stop, finished).has_value(), "drain the other stream again");
	thread.join();
	Check(third, "a grown queue goes on growing while the other stream is empty");
	std::atomic_bool fourth = false;
	thread = push_in_thread(AVPLAYER_DEMUX_STARVED_MAX, fourth);
	Check(stays_blocked(fourth), "a starved stream does not lift the upper limit");
	{
		std::lock_guard lock(monitor.mutex);
		stop = true;
	}
	video.Notify();
	thread.join();
	Check(!fourth, "stop ends the wait");
}
}

int main() {
	const auto root = std::filesystem::temp_directory_path() /
	    ("kyty_avio_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	Check(std::filesystem::create_directories(root), "create fixture directory");
	std::vector<uint8_t> payload(128 * 1024 + 37);
	for (size_t i = 0; i < payload.size(); ++i) {
		payload[i] = static_cast<uint8_t>(i * 37);
	}
	{
		Common::File output;
		Check(output.Create(root / "movie.bin"), "create native fixture");
		output.Write(payload.data(), static_cast<uint32_t>(payload.size()));
	}
	Check(ArchiveTests::CreateArchive(root / "game.zar", payload), "create archive fixture");
	content_root = root;
	{
		FileStreamer native({}, {});
		Check(native.Init("/app0/movie.bin"), "open native stream");
		CheckStream(native, payload);
	}
	content_root = Common::MakeArchivePath(root / "game.zar");
	{
		FileStreamer archive({}, {});
		Check(archive.Init("/app0/assets/subdir/data.bin"), "open archived stream");
		CheckStream(archive, payload);
	}
	CheckNotifyIsNotLost();
	Callbacks callbacks {payload};
	const AvPlayerFileReplacement replacement {&callbacks, Open, Close, Read, Size};
	{
		FileStreamer callback(replacement, {});
		Check(callback.Init("callback"), "open guest callback stream");
		CheckStream(callback, payload);
		callbacks.premature_eof = true;
		auto* io = callback.Context();
		Check(io->seek(io->opaque, 0, SEEK_SET) == 0, "rewind callback");
		uint8_t byte = 0;
		Check(io->read_packet(io->opaque, &byte, 1) == AVERROR(EIO), "reject premature EOF");
	}
	Check(callbacks.opens == 1 && callbacks.closes == 1, "close callback exactly once");
	{
		GuestHeap heap;
		Callbacks guest {payload};
		guest.heap = &heap;
		const AvPlayerFileReplacement guest_files {&guest, Open, Close, Read, Size};
		const AvPlayerMemAllocator    guest_memory {&heap, HeapAllocate, HeapDeallocate, nullptr, nullptr};
		{
			FileStreamer callback(guest_files, guest_memory);
			Check(callback.Init("callback"), "open guest callback stream with a guest allocator");
			CheckStream(callback, payload);
		}
		Check(!guest.foreign_buffer, "the read callback got a buffer outside the guest allocator");
		Check(heap.allocations > 0 && heap.live.empty(), "free every guest read buffer");
	}
	{
		FileStreamer missing({}, {});
		Check(!missing.Init("/unmounted/movie.bin"), "reject unmapped media");
	}
	content_root = root;
	CheckVideoReadAhead(root);
	CheckHeldBuffers();
	CheckSkipLateVideo();
	CheckFileUriSource();
	CheckStopAtEndOfStream();
	CheckStopWaitsForPollers();
	CheckStateEvents();
	CheckManualStartAndPause();
	CheckFailedAutoStartEvents();
	CheckAudioStopEvent(root);
	CheckStreamsAreIndependent(root);
	CheckPacketLimits();
	CheckDamagedStreams(root);
	std::error_code error;
	std::filesystem::remove_all(root, error);
	Check(!error, "release all archive handles");
	std::puts("AvPlayerFileTests: all cases passed");
}
