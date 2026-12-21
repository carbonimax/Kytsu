#ifndef EMULATOR_INCLUDE_EMULATOR_AUDIO_INTERNAL_H_
#define EMULATOR_INCLUDE_EMULATOR_AUDIO_INTERNAL_H_

#include "common/common.h"
#include "common/emulatorConfig.h"

namespace Libs::Audio {

constexpr int AUDIO_OUT_PORT_TYPE_MAIN      = 0;
constexpr int AUDIO_OUT_PORT_TYPE_BGM       = 1;
constexpr int AUDIO_OUT_PORT_TYPE_VOICE     = 2;
constexpr int AUDIO_OUT_PORT_TYPE_PERSONAL  = 3;
constexpr int AUDIO_OUT_PORT_TYPE_PADSPK    = 4;
constexpr int AUDIO_OUT_PORT_TYPE_VIBRATION = 10;
constexpr int AUDIO_OUT_PORT_TYPE_AUDIO3D   = 126;
constexpr int AUDIO_OUT_PORT_TYPE_AUX       = 127;

// System loudness reads its minimum unless a loudness measurement is started.
constexpr float AUDIO_OUT_STATE_LOUDNESS_MIN = -70.0f;

} // namespace Libs::Audio
#include "common/threads.h"
#include <algorithm>
#include <chrono>
#include <source_location>

namespace Libs::Audio::AudioInternal {

enum class Format {
	Unknown,
	Signed16bitMono,
	Signed16bitStereo,
	Signed16bit8Ch,
	FloatMono,
	FloatStereo,
	Float8Ch,
	Signed16bit8ChStd,
	Float8ChStd,
	Float12Ch,
	Float6Ch,
};

struct OutputParam {
	int          handle = 0;
	const void*  data   = nullptr;
	const float* gains  = nullptr;
};

static constexpr int OUT_PORTS_MAX = 32;

// Port state output bits, channel count and volume of a route for the configured audio output.
struct PortOutput {
	uint16_t output;
	uint8_t  channels;
	int16_t  volume = -1; // Only pad speaker ports report a volume.
};

inline PortOutput GetMainOutput() {
	switch (Config::GetAudioOutput()) {
		case Config::AudioOutput::AVReceiver: return {1, 8};
		case Config::AudioOutput::SoundBar: return {1, 6};
		case Config::AudioOutput::Headphones: return {0x40, 2};
		default: return {1, 2};
	}
}

inline PortOutput GetPortOutput(int type) {
	const auto main = GetMainOutput();
	switch (type) {
		// Personal ports play only on headphones.
		case AUDIO_OUT_PORT_TYPE_PERSONAL: return main.output == 0x40 ? main : PortOutput {0, 0};
		case AUDIO_OUT_PORT_TYPE_PADSPK: return {4, 1, 127};
		case AUDIO_OUT_PORT_TYPE_VIBRATION: return {4, 2};
		case AUDIO_OUT_PORT_TYPE_AUX: return {1, main.channels};
		default: return main;
	}
}
struct OutputReport {
	const char* status = "accepted";
	const char* reason = nullptr;
	uint32_t planned = 0, submitted = 0, no_device = 0, clears = 0, committed_grains = 0, controller = 0;
	uint64_t bytes = 0, fnv = 0xcbf29ce484222325ull;
	bool accepted = false, queue_incremented = false;
	uint64_t refused_object_handle = 0;
	uint32_t refused_object_mode = 0;
	const char* first_reason = nullptr;
	const char* first_file = nullptr;
	const char* first_kind = nullptr;
	uint32_t first_line = 0;
	bool first_clock_valid = false, first_deadline_valid = false;
	uint64_t first_now_us = 0, first_deadline_us = 0;
	bool Fail(const char* why, bool aborted = false, std::source_location site = std::source_location::current(), const char* kind = "DirectFail", bool clock_valid = false, uint64_t now_us = 0, bool deadline_valid = false, uint64_t deadline_us = 0) {
		if (first_reason == nullptr) {
			first_reason = why; first_file = site.file_name(); first_line = site.line(); first_kind = kind;
			first_clock_valid = clock_valid; first_now_us = now_us; first_deadline_valid = deadline_valid; first_deadline_us = deadline_us;
		}
		accepted = false; reason = why; status = (submitted || controller || clears || queue_incremented || committed_grains) ? "partial" : aborted ? "aborted" : "failed"; return false;
	}
};

struct OutputControl {
	static uint64_t MonotonicMicros() { return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
	bool (*stopping)() = nullptr;
	uint64_t (*now)() = MonotonicMicros;
	// Expiry stops the guest: a loaded host can make a push late by seconds.
	uint64_t deadline = MonotonicMicros() + 30000000;
	bool Check(OutputReport& report, std::source_location site = std::source_location::current(), const char* kind = "Check") const {
		if (now == nullptr) return report.Fail("AUDIOOUT2_PUSH_CLOCK", false, site, kind, false, 0, true, deadline);
		if (stopping && stopping()) return report.Fail("AUDIOOUT2_PUSH_STOP", true, site, kind, false, 0, true, deadline);
		const auto current = now();
		if (current >= deadline) return report.Fail("AUDIOOUT2_PUSH_DEADLINE", true, site, kind, true, current, true, deadline);
		return true;
	}
	bool Pause(uint64_t micros, OutputReport& report, std::source_location site = std::source_location::current()) const {
		if (!Check(report, site, "PauseEntryCheck")) return false;
		const auto current = now();
		if (current >= deadline) return report.Fail("AUDIOOUT2_PUSH_DEADLINE", true, site, "PauseBeforeSleep", true, current, true, deadline);
		Common::Thread::SleepMicro(static_cast<uint32_t>(std::min<uint64_t>({10000, micros, deadline - current})));
		return Check(report, site, "PauseAfterSleep");
	}
};

struct OutputLock {
	Common::Mutex& mutex;
	bool held = false;
	OutputLock(Common::Mutex& m, const OutputControl& control, OutputReport& report, std::source_location site = std::source_location::current()): mutex(m) {
		while (control.Check(report, site, "LockBeforeTry")) {
			if (mutex.TryLock()) { held = true; if (!control.Check(report, site, "LockAfterAcquire")) { mutex.Unlock(); held = false; } return; }
			if (!control.Pause(1000, report, site)) return;
		}
	}
	~OutputLock() { if (held) mutex.Unlock(); }
	OutputLock(const OutputLock&) = delete;
	OutputLock& operator=(const OutputLock&) = delete;
};

int      AudioOutOpen(int type, uint32_t samples_num, uint32_t freq, Format format);
void     AudioOutClose(int handle);
bool     AudioOutHasDevice(int handle);
uint32_t AudioOutOutputs(const OutputParam* params, uint32_t num, bool blocking = true);

#if defined(KYTY_FEX_GUEST)
constexpr bool IsControlledAudioOut2GrainSize(uint32_t samples) {
	return samples == 256 || samples == 512;
}

// Application waits cooperate with stop/deadline; opaque SDL calls are checked before/after, with a hard process wall bound supplied by the frontend supervisor.
bool AudioOutHasDeviceControlled(int handle, const OutputControl& control, OutputReport& report);
void AudioOutOutputsControlled(const OutputParam* params, uint32_t num, bool blocking, const OutputControl& control, OutputReport& report, bool legacy = false);
#endif

} // namespace Libs::Audio::AudioInternal

#endif // EMULATOR_INCLUDE_EMULATOR_AUDIO_INTERNAL_H_
