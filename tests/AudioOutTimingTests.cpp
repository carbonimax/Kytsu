// Exercise production output scheduling with a deterministic clock and consuming SDL queues.
#include "common/threads.h"
#include "libs/dualSenseHaptics.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

// Counts the allocations as large as a block of sound.
static std::atomic_int g_large_allocations {0};

void* operator new(size_t size) {
	if (size >= 4096) {
		g_large_allocations++;
	}
	void* memory = std::malloc(size != 0 ? size : 1);
	if (memory == nullptr) {
		std::abort();
	}
	return memory;
}

void operator delete(void* memory) noexcept {
	std::free(memory);
}

void operator delete(void* memory, size_t) noexcept {
	std::free(memory);
}

namespace {
void Check(bool condition, const char* message) {
	if (!condition) {
		std::fprintf(stderr, "AudioOutTimingTests: %s\n", message);
		std::abort();
	}
}

struct Stream {
	SDL_AudioSpec spec;
	uint64_t      frames = 0; // Millionths of a frame retain exact simulated consumption.
	uint64_t      updated;
	std::vector<uint8_t> pcm;
};

uint64_t                             now       = 1000000;
uint32_t                             oversleep = 0, processing = 0;
std::vector<uint32_t>                sleeps;
std::vector<std::unique_ptr<Stream>> streams;
bool                                 fail_open = false, fail_put = false, stalled = false;
bool                                 pad_connected = false, pad_bluetooth = false;
uint64_t                             pad_queue_us = 0;
int                                  active_controller = 0;
std::vector<const void*>             pad_attached; // Fake haptic streams holding a controller device.
int                                  pad_detaches = 0;
const float*                         queued_pad_gains = nullptr;
bool                                 queued_pad_deferred = false;
int                                  clears = 0;

Stream& GetStream(SDL_AudioStream* stream) {
	return *reinterpret_cast<Stream*>(stream);
}

void Drain(Stream& stream) {
	if (!stalled) {
		const auto consumed = (now - stream.updated) * stream.spec.freq;
		stream.frames -= std::min(stream.frames, consumed);
	}
	stream.updated = now;
}
} // namespace

namespace Fake {
bool InitSubSystem(SDL_InitFlags) {
	return true;
}
void QuitSubSystem(SDL_InitFlags) {}
bool ResumeAudioStreamDevice(SDL_AudioStream*) {
	return true;
}

SDL_AudioStream* OpenAudioDeviceStream(SDL_AudioDeviceID, const SDL_AudioSpec* spec,
                                       SDL_AudioStreamCallback, void*) {
	if (fail_open) {
		return nullptr;
	}

	streams.push_back(std::make_unique<Stream>(Stream {*spec, 0, now, {}}));
	return reinterpret_cast<SDL_AudioStream*>(streams.back().get());
}

void DestroyAudioStream(SDL_AudioStream* stream) {
	const auto it = std::find_if(streams.begin(), streams.end(), [stream](const auto& value) {
		return value.get() == &GetStream(stream);
	});
	Check(it != streams.end(), "unknown stream destroyed");
	streams.erase(it);
}

int GetAudioStreamQueued(SDL_AudioStream* stream) {
	auto& state = GetStream(stream);
	Drain(state);
	return static_cast<int>(state.frames / 1000000 * SDL_AUDIO_BYTESIZE(state.spec.format) *
	                        state.spec.channels);
}

bool PutAudioStreamData(SDL_AudioStream* stream, const void* data, int bytes) {
	now += processing;
	if (fail_put) {
		return false;
	}
	auto& state = GetStream(stream);
	const auto* pcm = static_cast<const uint8_t*>(data);
	state.pcm.assign(pcm, pcm + bytes);
	Drain(state);
	state.frames += static_cast<uint64_t>(bytes) * 1000000 /
	                (SDL_AUDIO_BYTESIZE(state.spec.format) * state.spec.channels);
	return true;
}

#if defined(KYTY_FEX_GUEST)
bool PutAudioStreamDataNoCopy(SDL_AudioStream* stream, const void* data, int bytes, SDL_AudioStreamDataCompleteCallback complete, void* userdata) {
	if (!PutAudioStreamData(stream, data, bytes)) return false;
	complete(userdata, data, bytes);
	return true;
}
#endif

bool ClearAudioStream(SDL_AudioStream* stream) {
	auto& state   = GetStream(stream);
	state.frames  = 0;
	state.updated = now;
	clears++;
	return true;
}
} // namespace Fake

namespace Common::TimingThread {
using namespace Thread;
inline void SleepMicro(uint32_t micros) {
	sleeps.push_back(micros);
	now += micros + oversleep;
}
} // namespace Common::TimingThread

#define Thread                      TimingThread
#define SDL_InitSubSystem           Fake::InitSubSystem
#define SDL_QuitSubSystem           Fake::QuitSubSystem
#define SDL_OpenAudioDeviceStream   Fake::OpenAudioDeviceStream
#define SDL_ResumeAudioStreamDevice Fake::ResumeAudioStreamDevice
#define SDL_DestroyAudioStream      Fake::DestroyAudioStream
#define SDL_GetAudioStreamQueued    Fake::GetAudioStreamQueued
#define SDL_PutAudioStreamData      Fake::PutAudioStreamData
#define SDL_ClearAudioStream        Fake::ClearAudioStream
#define SDL_PutAudioStreamDataNoCopy Fake::PutAudioStreamDataNoCopy
#include "libs/audio.cpp"
#if defined(KYTY_FEX_GUEST)
#include "libs/libAudio2.cpp"
#endif
#undef Thread
#undef SDL_InitSubSystem
#undef SDL_QuitSubSystem
#undef SDL_OpenAudioDeviceStream
#undef SDL_ResumeAudioStreamDevice
#undef SDL_DestroyAudioStream
#undef SDL_GetAudioStreamQueued
#undef SDL_PutAudioStreamData
#undef SDL_ClearAudioStream
#undef SDL_PutAudioStreamDataNoCopy

namespace Libs::Controller {
int GetActiveControllerId() {
	return active_controller;
}
float GetSettingScale(Setting) {
	return 1.0f;
}

namespace DualSenseHaptics {
Stream* Open(uint32_t, bool) {
	static std::array<int, 8> pad_streams;
	static size_t             next = 0;
	return pad_connected ? reinterpret_cast<Stream*>(&pad_streams[next++ % pad_streams.size()]) : nullptr;
}
void     Close(Stream* stream) {
	std::erase(pad_attached, stream);
}
void Detach(Stream* stream) {
	pad_detaches += static_cast<int>(std::erase(pad_attached, stream));
}
bool UsesBluetooth(const Stream* stream) {
	return stream != nullptr && pad_bluetooth;
}
uint64_t Queue(Stream* stream, int, const void*, uint32_t, uint32_t, bool, const int*, float, const float* gains, bool deferred_devices) {
	queued_pad_gains = gains;
	queued_pad_deferred = deferred_devices;
	if (stream != nullptr && pad_queue_us != 0 && std::find(pad_attached.begin(), pad_attached.end(), stream) == pad_attached.end()) pad_attached.push_back(stream);
	return stream != nullptr ? pad_queue_us : 0;
}
} // namespace DualSenseHaptics
} // namespace Libs::Controller

namespace Libs::LibKernel {
uint64_t KYTY_SYSV_ABI KernelGetProcessTime() {
	return now;
}
#if defined(KYTY_FEX_GUEST)
int KYTY_SYSV_ABI KernelGetProsperoCompiledSdkVersion(uint32_t* version) {
	*version = 0x09000000;
	return OK;
}
#endif
} // namespace Libs::LibKernel

namespace Loader::Timer {
double GetTimeMs() {
	return static_cast<double>(now) / 1000;
}
} // namespace Loader::Timer

namespace {
using Audio = Libs::Audio::Audio;

struct Fixture {
	Audio                   audio;
	std::array<float, 2048> pcm {};

	Fixture() {
		Check(streams.empty(), "stream leaked between tests");
		now        = 1000000;
		processing = oversleep = 0;
		clears                 = 0;
		fail_open = fail_put = stalled = false;
		pad_connected = pad_bluetooth = false;
		pad_queue_us = 0;
		active_controller = 0;
		pad_attached.clear();
		pad_detaches = 0;
		queued_pad_gains = nullptr;
		queued_pad_deferred = false;
		sleeps.clear();
	}

	Audio::Id Open(uint32_t frames = 256, int type = 0) {
		const auto id = audio.AudioOutOpen(type, frames, 48000, Audio::Format::FloatStereo);
		Check(id.IsValid(), "port open failed");
		return id;
	}

	void Output(Audio::Id port, bool blocking = true) {
		Audio::OutputParam param {port, pcm.data()};
		audio.AudioOutOutputs(&param, 1, blocking);
	}

	void Prime(Audio::Id port) {
		const auto start = now;
		for (int i = 0; i < 8; i++) {
			Output(port);
		}
		Check(now == start, "priming was paced before the 40 ms cushion filled");
		Output(port);
		Check(now - start >= 5333 && now - start <= 5334,
		      "priming accumulated a multi-block deadline");
		Drain(*streams.front());
		Check(streams.front()->frames >= uint64_t {7 * 256} * 1000000,
		      "first paced output consumed the priming cushion");
	}
};

void TestPrimingAndSteadyCadence() {
	Fixture    f;
	const auto port = f.Open();
	f.Prime(port);
	processing = 125;
	oversleep  = 175;
	for (int i = 0; i < 10; i++) {
		f.Output(port);
	}
	const auto start = now;
	for (int i = 0; i < 3000; i++) {
		f.Output(port);
	}
	Check(now - start >= 15999999 && now - start <= 16000001,
	      "processing, sleep overshoot, or fractional periods accumulated timing drift");
}

void TestUnderrunAndStalledQueueRecovery() {
	Fixture    f;
	const auto port = f.Open();
	f.Prime(port);
	now += 1000000;
	f.Prime(port);

	// A stopped device must clear its stale queue and restart priming, not catch up old deadlines.
	stalled = true;
	for (int i = 0; i < 3 && clears == 0; i++) {
		f.Output(port);
	}
	Check(clears == 1, "stalled playback queue was not cleared");
	stalled          = false;
	const auto start = now;
	for (int i = 0; i < 7; i++) {
		f.Output(port);
	}
	Check(now == start, "queue clear did not restart unpaced priming");
	f.Output(port);
	Check(now - start >= 5333 && now - start <= 5334,
	      "queue clear retained an old pacing deadline");
}

void TestFallbackClockAndLongGap() {
	using namespace Libs::Audio::AudioInternal;
	static uint32_t clock_calls = 0, stopping_calls = 0;
	clock_calls = stopping_calls = 0;
	OutputControl control {.stopping = +[] { ++stopping_calls; return false; }, .now = +[] { ++clock_calls; return now; }, .deadline = 1100};
	OutputReport report;
	const auto before = report;
	const auto effects_unchanged = [&] { return report.accepted == before.accepted && report.queue_incremented == before.queue_incremented && report.planned == before.planned && report.submitted == before.submitted && report.no_device == before.no_device && report.clears == before.clears && report.bytes == before.bytes && report.fnv == before.fnv && report.refused_object_handle == before.refused_object_handle && report.refused_object_mode == before.refused_object_mode; };
	const auto saved_now = now;
	const auto saved_oversleep = oversleep;
	std::vector<uint32_t> saved_sleeps;
	saved_sleeps.swap(sleeps);
	const auto restore = [&] { now = saved_now; oversleep = saved_oversleep; sleeps.swap(saved_sleeps); };
	bool first_ok = false, final_ok = false, snapshot_ok = false;
	{
		struct RestoreSimulation { decltype(restore)& action; ~RestoreSimulation() { action(); } } restore_simulation{restore};
		now = 1000; oversleep = 100;
		const auto pause_line = __LINE__ + 1;
		const bool paused = control.Pause(25, report);
		first_ok = !paused && report.reason && std::strcmp(report.reason, "AUDIOOUT2_PUSH_DEADLINE") == 0 && std::strcmp(report.status, "aborted") == 0 && effects_unchanged() && report.first_reason == report.reason && report.first_file && std::strcmp(report.first_file, __FILE__) == 0 && report.first_line == pause_line && report.first_kind && std::strcmp(report.first_kind, "PauseAfterSleep") == 0 && report.first_clock_valid && report.first_now_us == 1125 && report.first_now_us >= control.deadline && report.first_deadline_valid && report.first_deadline_us == control.deadline && sleeps.size() == 1 && sleeps.front() == 25 && 1000 + sleeps.front() < control.deadline && clock_calls == 3 && stopping_calls == 2;
		const auto first = report;
		control.now = nullptr;
		const auto check_line = __LINE__ + 1;
		const bool checked = control.Check(report);
		final_ok = !checked && check_line != pause_line && report.reason && std::strcmp(report.reason, "AUDIOOUT2_PUSH_CLOCK") == 0 && std::strcmp(report.status, "failed") == 0 && effects_unchanged() && clock_calls == 3 && stopping_calls == 2;
		snapshot_ok = report.first_reason == first.first_reason && report.first_file == first.first_file && report.first_line == first.first_line && report.first_kind == first.first_kind && report.first_clock_valid == first.first_clock_valid && report.first_now_us == first.first_now_us && report.first_deadline_valid == first.first_deadline_valid && report.first_deadline_us == first.first_deadline_us;
	}
	Check(first_ok, "Pause oversleep must preserve the external first deadline refusal without audio effects");
	Check(final_ok, "null clock must replace final reason/status without consulting stop or time");
	Check(snapshot_ok, "later clock refusal must leave every first-refusal field intact");
	Fixture f;
	fail_open       = true;
	const auto port = f.Open();
	f.Output(port);
	const auto start = now;
	oversleep        = 175;
	for (int i = 0; i < 3000; i++) {
		now += 125;
		f.Output(port);
	}
	Check(now - start >= 16000174 && now - start <= 16000176,
	      "device-free output accumulated timing drift");
	now += 1000000;
	f.Output(port);
	const auto resumed = now;
	f.Output(port);
	Check(now - resumed >= 5333 && now - resumed <= 5509,
	      "long interruption caused a burst of device-free catch-up submissions");
}

void TestAsyncDoesNotAccumulateDeadlines() {
	Fixture    f;
	const auto port  = f.Open();
	const auto start = now;
	for (int i = 0; i < 8; i++) {
		f.Output(port, false);
	}
	Check(now == start, "asynchronous output slept");
	f.Output(port);
	Check(now - start <= 5334, "asynchronous submissions accumulated a blocking deadline");
	for (int i = 0; i < 3; i++) {
		f.Output(port);
	}
	now += 1000000;
	f.Output(port, false);
	const auto resumed = now;
	for (int i = 0; i < 7; i++) {
		f.Output(port);
	}
	Check(now == resumed, "async-to-blocking transition did not reset an emptied queue");
}

void TestSynchronizedBatchAndInactivePorts() {
	Fixture            f;
	const auto         vibration  = f.Open(256, 10);
	const auto         main       = f.Open();
	const auto         background = f.Open();
	Audio::OutputParam batch[] {
	    {vibration, f.pcm.data()}, {main, f.pcm.data()}, {background, f.pcm.data()}};
	const auto start = now;
	for (int i = 0; i < 8; i++) {
		f.audio.AudioOutOutputs(batch, 3);
	}
	Check(now == start, "vibration fallback slowed a device-backed batch's priming");
	for (int i = 0; i < 3; i++) {
		sleeps.clear();
		f.audio.AudioOutOutputs(batch, 3);
		Check(sleeps.size() == 1 && sleeps.front() >= 5333 && sleeps.front() <= 5334,
		      "synchronized streams accumulated separate pacing waits");
	}

	Audio::OutputParam inactive[] {{main, nullptr}, {vibration, f.pcm.data()}};
	now += 1000000;
	f.audio.AudioOutOutputs(inactive, 2);
	const auto resumed = now;
	f.audio.AudioOutOutputs(inactive, 2);
	Check(now - resumed >= 5333 && now - resumed <= 5334,
	      "a device without PCM disabled fallback pacing");
}

void TestFallbackUsesEachPortsPeriod() {
	Fixture f;
	fail_open                     = true;
	const auto         short_port = f.Open(128);
	const auto         long_port  = f.Open(256);
	Audio::OutputParam batch[] {{short_port, f.pcm.data()}, {long_port, f.pcm.data()}};
	f.audio.AudioOutOutputs(batch, 2);
	const auto start = now;
	f.audio.AudioOutOutputs(batch, 2);
	Check(now - start >= 5333 && now - start <= 5334,
	      "fallback batch used the first port's period for every port");
}

void TestFailedQueueUsesFallbackClock() {
	Fixture    f;
	const auto port = f.Open();
	fail_put        = true;
	f.Output(port);
	const auto start = now;
	for (int i = 0; i < 3; i++) {
		f.Output(port);
	}
	Check(now - start == 16000, "repeated queue failures reset fallback pacing");
}

void TestControllerSpeakerPacing() {
	Fixture f;
	fail_open     = true; // No PC audio device paces the pad speaker.
	pad_connected = true;
	pad_queue_us  = 80000;
	const auto speaker = f.Open(256, 4);

	pad_bluetooth = true;
	f.Output(speaker);
	const auto bluetooth_start = now;
	f.Output(speaker);
	Check(now - bluetooth_start >= 5333 && now - bluetooth_start <= 5334,
	      "Bluetooth speaker waited on its HID queue instead of the sample clock");

	pad_bluetooth = false;
	const auto usb_start = now;
	f.Output(speaker);
	Check(now - usb_start >= 5333 && now - usb_start <= 5334,
	      "stalled USB speaker waited longer than one audio block");
}

void TestInvalidBatchSize() {
	Libs::Audio::AudioOut::AudioOutOutputParam param {};
	for (const auto count: {0u, 33u}) {
		Check(Libs::Audio::AudioOut::AudioOutOutputs(&param, count) ==
		          Libs::Audio::AUDIO_OUT_ERROR_INVALID_SIZE,
		      "invalid batch size was not rejected before accessing ports");
	}
}

void TestZeroOutputFrequency() {
	Fixture f;
	Check(Libs::Audio::AudioOut::AudioOutOpen(0, 0, 0, 256, 0, 4) ==
	          Libs::Audio::AUDIO_OUT_ERROR_INVALID_SAMPLE_FREQ,
	      "public output open accepted zero frequency");
	Check(!f.audio.AudioOutOpen(10, 256, 0, Audio::Format::FloatStereo).IsValid(),
	      "internal output open accepted zero frequency");
	Check(f.Open().ToInt() == 1, "rejected output port occupied a handle");
}

template <typename T>
void CheckOutputSamples(std::initializer_list<T> expected, const char* message) {
	const auto& pcm = streams.back()->pcm;
	Check(pcm.size() == expected.size() * sizeof(T) &&
	          std::memcmp(pcm.data(), expected.begin(), pcm.size()) == 0, message);
}

void TestChannelGains() {
	Fixture f;
	const std::array pcm {0.25f, -0.5f, 0.75f, -1.0f};
	const auto stereo = f.audio.AudioOutOpen(0, 2, 48000, Audio::Format::FloatStereo);
	std::array gains {2.0f, 0.5f};
	Audio::OutputParam output {stereo, pcm.data(), gains.data()};
	for (int push = 0; push < 2; push++) {
		f.audio.AudioOutOutputs(&output, 1, false);
		CheckOutputSamples({0.5f, -0.25f, 1.5f, -0.5f}, "float channel gains were not applied independently");
	}
	const int volume[] {16384, 32768};
	f.audio.AudioOutSetVolume(stereo, 3, volume);
	f.audio.AudioOutOutputs(&output, 1, false);
	CheckOutputSamples({0.25f, -0.25f, 0.75f, -0.5f}, "channel gain did not combine with port volume");
	gains = {0.0f, 0.0f};
	f.audio.AudioOutOutputs(&output, 1, false);
	CheckOutputSamples({0.0f, -0.0f, 0.0f, -0.0f}, "zero channel gains did not mute");
	output.gains = nullptr;
	f.audio.AudioOutOutputs(&output, 1, false);
	CheckOutputSamples({0.125f, -0.5f, 0.375f, -1.0f}, "channel scaling changed original float PCM");

	const std::array<int16_t, 2> integer_pcm {20000, -20000};
	const auto integer = f.audio.AudioOutOpen(0, 1, 48000, Audio::Format::Signed16bitStereo);
	output = {integer, integer_pcm.data(), gains.data()};
	for (const auto gain: {2.0f, std::numeric_limits<float>::max()}) {
		gains = {gain, gain};
		f.audio.AudioOutOutputs(&output, 1, false);
		CheckOutputSamples<int16_t>({32767, -32768}, "integer gain overflowed instead of saturating");
	}
	gains = {0.5f, 0.25f};
	f.audio.AudioOutOutputs(&output, 1, false);
	CheckOutputSamples<int16_t>({10000, -5000}, "integer channel gains changed original PCM");

	const std::array surround_pcm {1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f, 9.0f, 10.0f, 11.0f, 12.0f};
	for (const auto format: {Audio::Format::Float8Ch, Audio::Format::Float12Ch}) {
		const auto surround = f.audio.AudioOutOpen(0, 1, 48000, format);
		output = {surround, surround_pcm.data(), surround_pcm.data()};
		f.audio.AudioOutOutputs(&output, 1, false);
		if (format == Audio::Format::Float8Ch) {
			CheckOutputSamples({1.0f, 4.0f, 9.0f, 16.0f, 49.0f, 64.0f, 25.0f, 36.0f},
			                   "channel reordering used destination channel gains");
		} else {
			CheckOutputSamples({82.0f, 104.0f, 9.0f, 16.0f, 170.0f, 208.0f, 25.0f, 36.0f},
			                   "height downmix lost per-channel gains");
		}
	}
	pad_connected = true;
	const auto speaker = f.Open(2, 4);
	gains = {0.75f, 0.25f};
	output = {speaker, pcm.data(), gains.data()};
	f.audio.AudioOutOutputs(&output, 1, false);
	Check(queued_pad_gains != nullptr && queued_pad_gains[0] == gains[0] && queued_pad_gains[1] == gains[1],
	      "connected controller did not receive channel gains");
}

void TestSystemState() {
	Libs::Audio::AudioOut::AudioOutSystemState state;
	std::memset(&state, 0xab, sizeof(state));
	Check(Libs::Audio::AudioOut::AudioOutGetSystemState(&state) == OK && state.loudness == -70.0f &&
	          state.reserved8[0] == 0 && state.reserved64[2] == 0,
	      "system state is not a -70 loudness with zeroed reserved fields");
}

void TestPortState() {
	namespace AudioOut = Libs::Audio::AudioOut;
	Fixture f;
	Libs::Audio::Initialize();
	const auto check = [](int type, uint32_t param, uint16_t output, uint8_t channel, int16_t volume,
	                      const char* message) {
		const int port = AudioOut::AudioOutOpen(1000, type, 0, 256, 48000, param);
		AudioOut::AudioOutPortState state {};
		Check(AudioOut::AudioOutGetPortState(port, &state) == OK && state.output == output &&
		          state.channel == channel && state.volume == volume,
		      message);
		AudioOut::AudioOutClose(port);
	};
	check(0, 4, 1, 2, -1, "main port is not on the primary output");
	check(2, 4, 1, 2, -1, "voice port did not follow the main output");
	check(3, 4, 0, 0, -1, "personal port played without headphones");
	check(3, 4 | 0x20000, 1, 2, -1, "mixed personal port is not on the primary output");
	check(4, 4, 4, 1, 127, "pad speaker port is not on the controller");
	check(10, 4, 4, 2, -1, "vibration port is not on the controller");
	check(127, 4, 1, 2, -1, "aux port is not on the primary output");
	Config::ConfigOptions options;
	options.audio_output = Config::AudioOutput::Headphones;
	Config::Load(options);
	check(0, 4, 0x40, 2, -1, "main port is not on headphones");
	check(3, 4, 0x40, 2, -1, "personal port is not on headphones");
	Libs::Audio::Shutdown();
}

#if defined(KYTY_FEX_GUEST)
void TestControlledAudioOut2Grain() {
	using namespace Libs::Audio::AudioOut2;
	using Libs::Audio::AudioInternal::OutputControl;
	using Libs::Audio::AudioInternal::OutputReport;
	Fixture fixture;
	Libs::Audio::Initialize();
	AudioOut2ContextParam context_params {};
	AudioOut2ContextResetParam(&context_params);
	context_params.max_object_ports = 1;
	AudioOut2ContextHandle context = 0;
	AudioOut2UserHandle user = 0;
	Check(AudioOut2ContextCreate(&context_params, nullptr, 0, &context) == OK, "controlled context create failed");
	Check(AudioOut2UserCreate(1000, &user) == OK, "controlled user create failed");
	AudioOut2PortParam port_params {.data_format = 0x800, .sampling_freq = 48000, .user_handle = user};
	AudioOut2PortHandle bed = 0, object = 0;
	Check(AudioOut2PortCreate(context, &port_params, &bed) == OK, "controlled bed create failed");
	port_params.port_type = port_params.data_format = 0x100;
	Check(AudioOut2PortCreate(context, &port_params, &object) == OK, "controlled object create failed");
	std::array<float, 256 * 8> bed_pcm {};
	std::array<float, 256> object_pcm {};
	const AudioOut2Pcm bed_data {bed_pcm.data()}, object_data {object_pcm.data()};
	const AudioOut2Attribute bed_attr {0, 0, &bed_data, sizeof(bed_data)}, object_attr {0, 0, &object_data, sizeof(object_data)};
	Check(AudioOut2PortSetAttributes(bed, &bed_attr, 1) == OK && AudioOut2PortSetAttributes(object, &object_attr, 1) == OK, "controlled PCM setup failed");
	OutputControl control;
	control.now = +[] { return now; };
	control.deadline = now + 1000000;
	Check(AudioOut2ContextAdvance(context) == OK, "initial advance failed");
	OutputReport asynchronous;
	const int result = AudioOut2ContextPushControlled(context, 0, control, asynchronous);
	if (asynchronous.reason) std::fprintf(stderr, "controlled push refused: %s\n", asynchronous.reason);
	Check(result == OK && asynchronous.submitted == 2 && streams[0]->pcm.size() == sizeof(object_pcm) * 2 && streams[1]->pcm.size() == sizeof(bed_pcm), "256-frame bed and object must reach SDL at their exact sizes");
	Check(AudioOut2ContextAdvance(context) == AUDIO_OUT2_ERROR_NOT_READY, "asynchronous push must keep the queue full until drain");
	OutputReport without_reservation;
	Check(AudioOut2ContextPushControlled(context, 1, control, without_reservation) == OK && !without_reservation.submitted && !sleeps.empty(), "blocking push without a reservation must wait for room without replaying PCM");
	Check(AudioOut2PortSetAttributes(bed, &bed_attr, 1) == OK, "controlled bed refill failed");
	OutputReport pending;
	Check(AudioOut2ContextPushControlled(context, 0, control, pending) == OK && !pending.submitted, "PCM must stay pending without a reservation");
	Check(AudioOut2ContextAdvance(context) == OK, "drained queue did not admit another advance");
	OutputReport device_paced;
	Check(AudioOut2ContextPushControlled(context, 1, control, device_paced) == OK && device_paced.submitted == 1 && !device_paced.queue_incremented && AudioOut2ContextAdvance(context) == OK, "device-paced push must consume the reservation and leave the queue entry free");
	AudioOut2ContextDestroy(context);
	AudioOut2UserDestroy(user);
	Libs::Audio::Shutdown();
	std::puts("AudioOutTimingTests: 256-frame controlled AudioOut2 passed");
}

void TestControlledAudioOut2ReservedGrains() {
	using namespace Libs::Audio::AudioOut2;
	Fixture fixture;
	Libs::Audio::Initialize();
	AudioOut2ContextParam context_params {};
	AudioOut2ContextResetParam(&context_params);
	context_params.queue_depth = 4;
	context_params.max_object_ports = 1;
	AudioOut2ContextHandle context = 0;
	AudioOut2UserHandle user = 0;
	Check(AudioOut2ContextCreate(&context_params, nullptr, 0, &context) == OK && AudioOut2UserCreate(1000, &user) == OK, "reserved grain context create failed");
	AudioOut2PortParam port_params {.data_format = 0x800, .sampling_freq = 48000, .user_handle = user};
	AudioOut2PortHandle bed = 0, object = 0;
	Check(AudioOut2PortCreate(context, &port_params, &bed) == OK, "reserved grain bed create failed");
	port_params.port_type = port_params.data_format = 0x100;
	Check(AudioOut2PortCreate(context, &port_params, &object) == OK, "reserved grain object create failed");
	const auto set = [](AudioOut2PortHandle port, std::vector<float> pcm) {
		const AudioOut2Pcm data {pcm.data()};
		const AudioOut2Attribute attribute {0, 0, &data, sizeof(data)};
		Check(AudioOut2PortSetAttributes(port, &attribute, 1) == OK, "reserved grain PCM setup failed");
	};
	const auto first_sample = [](const auto& stream) {
		float sample = 0;
		std::memcpy(&sample, stream.pcm.data(), sizeof(sample));
		return sample;
	};
	Libs::Audio::AudioInternal::OutputControl control;
	control.now = +[] { return now; };
	control.deadline = now + 1000000;
	const auto push = [&] {
		Libs::Audio::AudioInternal::OutputReport report;
		Check(AudioOut2ContextPushControlled(context, 0, control, report) == OK && report.accepted, "controlled push of reserved grains failed");
		Check(report.planned == report.submitted, "controlled push did not play what it planned");
		return report;
	};
	// Bed and object in the first grain, bed alone in the second: the object bus ends in silence.
	set(bed, std::vector<float>(256 * 8, 0.25f));
	set(object, std::vector<float>(256, 0.5f));
	Check(AudioOut2ContextAdvance(context) == OK, "first advance failed");
	set(bed, std::vector<float>(256 * 8, 0.75f));
	Check(AudioOut2ContextAdvance(context) == OK, "second advance failed");
	set(bed, std::vector<float>(256 * 8, -0.5f));
	auto report = push();
	Check(report.committed_grains == 2 && report.submitted == 3 && streams[1]->frames / 1000000 == 2 * 256u && streams[0]->frames / 1000000 == 256u, "a controlled push did not play both reserved grains");
	Check(first_sample(*streams[1]) == 0.75f, "a controlled push played its reserved grains out of order");
	Check(AudioOut2ContextAdvance(context) == OK, "third advance failed");
	report = push();
	Check(report.committed_grains == 1 && report.submitted == 1 && first_sample(*streams[1]) == -0.5f, "PCM set after the last advance was lost");
	AudioOut2ContextDestroy(context);
	AudioOut2UserDestroy(user);
	Libs::Audio::Shutdown();
}

void TestControlledPadPortsUseController() {
	using Libs::Audio::AudioInternal::OutputControl;
	using Libs::Audio::AudioInternal::OutputParam;
	using Libs::Audio::AudioInternal::OutputReport;
	Fixture f;
	pad_connected = true; // The fake active controller is physical (id 0).
	const auto speaker = f.audio.AudioOutOpen(Libs::Audio::AUDIO_OUT_PORT_TYPE_PADSPK, 256, 48000, Audio::Format::FloatMono);
	const auto vibration = f.audio.AudioOutOpen(Libs::Audio::AUDIO_OUT_PORT_TYPE_VIBRATION, 256, 48000, Audio::Format::FloatStereo);
	Check(speaker.IsValid() && vibration.IsValid() && streams.size() == 1, "pad ports must open one main-output stream, for the speaker only");
	const OutputParam params[2] {{speaker.ToInt(), f.pcm.data()}, {vibration.ToInt(), f.pcm.data()}};
	OutputControl control;
	control.now = +[] { return now; };
	control.deadline = now + 1000000;
	pad_queue_us = 1000;
	OutputReport taken;
	f.audio.AudioOutOutputsControlled(params, 2, false, control, taken, false);
	Check(!taken.reason && taken.accepted && taken.controller == 2 && !taken.submitted && !taken.no_device && std::strcmp(taken.status, "submitted") == 0 && streams[0]->pcm.empty(), "a controller that takes both pad ports must leave the main output silent");
	Check(queued_pad_deferred, "controlled pad ports must open and close the controller device off the push");
	// Queue returns 0 while the device thread opens the controller device, or after a failed open.
	pad_queue_us = 0;
	OutputReport fallback;
	f.audio.AudioOutOutputsControlled(params, 2, false, control, fallback, false);
	Check(!fallback.reason && fallback.accepted && !fallback.controller && fallback.submitted == 1 && fallback.no_device == 1 && streams[0]->pcm.size() == 256 * sizeof(float), "samples no controller takes must keep the speaker main output and vibration no_device");
	// The last physical pad disappears and player 1 falls back to the keyboard, then a pad returns.
	pad_queue_us = 1000;
	OutputReport attached;
	f.audio.AudioOutOutputsControlled(params, 2, false, control, attached, false);
	Check(attached.controller == 2 && pad_attached.size() == 2 && pad_detaches == 0, "both pad ports must hold the controller device");
	active_controller = Libs::Controller::HOST_INPUT_CONTROLLER_ID;
	for (int push = 0; push < 2; push++) {
		OutputReport keyboard;
		f.audio.AudioOutOutputsControlled(params, 2, false, control, keyboard, false);
		Check(!keyboard.reason && keyboard.accepted && !keyboard.controller && keyboard.submitted == 1 && keyboard.no_device == 1 && streams[0]->frames / 1000000 == (2 + push) * 256u, "keyboard input must play the pad speaker on the main output and count vibration no_device");
		Check(pad_attached.empty() && pad_detaches == 2, "each pad port must release its controller device exactly once");
	}
	active_controller = 0;
	OutputReport resumed;
	f.audio.AudioOutOutputsControlled(params, 2, false, control, resumed, false);
	Check(!resumed.reason && resumed.controller == 2 && !resumed.submitted && !resumed.no_device && pad_attached.size() == 2 && pad_detaches == 2 && streams[0]->frames / 1000000 == 3 * 256u, "a returning physical pad must take both pad ports again");
	f.audio.AudioOutClose(speaker);
	f.audio.AudioOutClose(vibration);
}
#endif
void TestAudio3dObjectPlayback() {
	using namespace Libs::Audio::Audio3d;
	Config::Load(Config::ConfigOptions {});
	Libs::Audio::Initialize();
	Audio3dOpenParameters params;
	Audio3dGetDefaultOpenParameters(&params);
	params.max_objects = 1;
	params.queue_depth = 1;
	uint32_t port, object, spare;
	Check(Audio3dInitialize(0) == 0 && Audio3dPortOpen(255, &params, &port) == 0, "Audio3d open failed");
	Check(Audio3dObjectReserve(port, &object) == 0 && Audio3dObjectReserve(port, &spare) < 0,
	      "Audio3d object limit ignored");
	std::array<int16_t, 128> samples;
	samples.fill(8192);
	const Audio3dPcm pcm {0, samples.data(), samples.size()};
	const float gain = 1;
	const std::array pos {4.f, 0.f, 0.f};
	const Audio3dAttribute attrs[] {{1, 0, &pcm, sizeof(pcm)}, {3, 0, &pos, sizeof(pos)}, {5, 0, &gain, sizeof(gain)}};
	Check(Audio3dObjectSetAttributes(port, object, std::size(attrs), attrs) == 0, "Audio3d attributes failed");
	samples.fill(0);
	Check(Audio3dObjectUnreserve(port, object) == 0 && Audio3dObjectSetAttribute(port, object, 5, &gain, sizeof(gain)) < 0,
	      "unreserved object remained accessible");
	Check(Audio3dPortAdvance(port) == 0 && Audio3dPortAdvance(port) < 0, "Audio3d advance overfilled the queue");
	uint32_t level, available;
	Check(Audio3dPortGetQueueLevel(port, &level, &available) == 0 && level == 1 && available == 0, "wrong ready queue level");
	Check(Audio3dPortPush(port, 1) == 0 && streams.size() == 1, "Audio3d push failed");
	const auto& stream = *streams.front();
	Check(stream.spec.channels == 2 && stream.pcm.size() == 256 * 2 * sizeof(float), "wrong SDL object grain");
	std::array<float, 512> out;
	std::memcpy(out.data(), stream.pcm.data(), stream.pcm.size());
	Check(out[129] > 0.1f && std::abs(out[128]) < out[129] / 2 && out[511] == 0, "wrong PCM ownership, position or padding");
	Check(Audio3dObjectReserve(port, &spare) == 0 && spare != object, "Audio3d slot reuse failed");
	Check(Audio3dPortAdvance(port) == 0 && Audio3dPortPush(port, 1) == 0, "empty grain failed");
	std::memcpy(out.data(), stream.pcm.data(), stream.pcm.size());
	Check(std::all_of(out.begin(), out.end(), [](float s) { return std::abs(s) < 1e-6f; }),
	      "Audio3d replayed the previous grain after unreserve");
	Check(Audio3dPortClose(port) == 0 && streams.empty() && Audio3dPortAdvance(port) < 0, "Audio3d close leaked output");
	Libs::Audio::Shutdown();
}
} // namespace

void TestOutputReusesItsBuffer() {
	Fixture                    f;
	const auto                 id = f.audio.AudioOutOpen(0, 512, 48000, Audio::Format::Float8Ch);
	std::array<float, 8 * 512> pcm {};
	Audio::OutputParam         output {id, pcm.data()};
	for (int i = 0; i < 16; i++) {
		if (i == 8) {
			g_large_allocations = 0;
		}
		f.audio.AudioOutOutputs(&output, 1);
	}
	Check(g_large_allocations == 0, "a steady output allocated a block of sound");
}

int main() {
	Config::Initialize();
	TestPrimingAndSteadyCadence();
	TestUnderrunAndStalledQueueRecovery();
	TestFallbackClockAndLongGap();
	TestAsyncDoesNotAccumulateDeadlines();
	TestSynchronizedBatchAndInactivePorts();
	TestFallbackUsesEachPortsPeriod();
	TestFailedQueueUsesFallbackClock();
	TestControllerSpeakerPacing();
	TestInvalidBatchSize();
	TestZeroOutputFrequency();
	TestChannelGains();
	TestOutputReusesItsBuffer();
	TestSystemState();
	TestPortState();
#if defined(KYTY_FEX_GUEST)
	TestControlledAudioOut2Grain();
	TestControlledAudioOut2ReservedGrains();
	TestControlledPadPortsUseController();
#endif
	TestAudio3dObjectPlayback();
	Check(streams.empty(), "output stream leaked");
	std::puts("AudioOutTimingTests: all cases passed");
}
