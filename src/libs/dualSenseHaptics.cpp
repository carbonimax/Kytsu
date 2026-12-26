#include "libs/dualSenseHaptics.h"

#include "common/logging/log.h"
#include "common/threads.h"
#include "libs/dualSenseBluetooth.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace Libs::Controller::DualSenseHaptics {

struct Device {
	SDL_AudioDeviceID           id        = 0;
	SDL_AudioStream*            sdl       = nullptr;
	DualSenseBluetooth::Stream* bluetooth = nullptr;
};

// One device lookup and open, run on the device thread for a stream with deferred devices.
struct OpenJob {
	uint32_t          freq;
	bool              speaker;
	int               controller;
	bool              wireless;
	SDL_AudioDeviceID current; // Attached USB endpoint, 0 when none.
	// Under g_jobs_mutex.
	bool   done = false, cancelled = false, unchanged = false;
	Device result;
};

struct Stream {
	uint32_t                    freq       = 0;
	bool                        speaker    = false;
	int                         controller = -1;
	SDL_AudioStream*            sdl        = nullptr;
	DualSenseBluetooth::Stream* bluetooth  = nullptr;
	SDL_AudioDeviceID           device     = 0;
	uint64_t                    next_check = 0;
	std::vector<float>          buffer;
	std::array<uint16_t, 2>     rumble {};
	uint64_t                    rumble_sent = 0;
	bool                        deferred    = false;
	std::shared_ptr<OpenJob>    job;
};

namespace {

constexpr int      FRAME_BYTES  = 4 * sizeof(float);
constexpr uint32_t MAX_QUEUE_MS = 80;
// Haptic audio below this peak is texture a rumble motor cannot render; it only buzzes.
// Applied only with KYTY_PAD_RUMBLE_FLOOR=1 (off by default: every level reaches the motors).
constexpr float    RUMBLE_HAPTIC_FLOOR = 0.05f;
bool RumbleFloorEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_PAD_RUMBLE_FLOOR");
		return value != nullptr && value[0] == '1';
	}();
	return enabled;
}
// Rumble is a blocking HID write on some pads; resend unchanged motors only before they expire.
constexpr uint32_t RUMBLE_DURATION_MS = 100;
constexpr uint32_t RUMBLE_REFRESH_MS  = 50;
constexpr uint32_t RUMBLE_INTERVAL_MS = 16;
Common::Mutex      g_mutex;
int                g_controller      = -1;
int                g_haptics_streams = 0;
uint8_t            g_large_motor = 0, g_small_motor = 0;
uint64_t           g_rumble_until = 0, g_haptics_until = 0;
int                g_speaker_controller = -1;
std::map<int, int> g_speaker_streams;
// Device thread: opening or closing a CoreAudio endpoint or a Bluetooth HID device can block for
// seconds, so streams with deferred devices never do it on the caller's (audio) thread.
std::mutex                        g_jobs_mutex;
std::condition_variable           g_jobs_wake;
std::deque<std::function<void()>> g_jobs;
SDL_Thread*                       g_jobs_thread   = nullptr;
bool                              g_jobs_stopping = false;
bool                              g_jobs_audio    = false;
int                               g_unusable_controller = -1, g_unusable_state = 0;

void ApplyRumble(bool force = false) { // Caller holds g_mutex; no calls into Audio or Controller.
	SDL_LockJoysticks();
	if (auto* pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(g_controller));
	    pad != nullptr) {
		const auto now   = SDL_GetTicks();
		const bool muted = g_haptics_until > now || g_rumble_until <= now;
		if (force && !muted) {
			// SDL caches motor strengths. Force a report after raw speaker routing changed the
			// controller's motor mode without changing that cache.
			(void)SDL_RumbleGamepad(pad, 0, 0, 0);
		}
		(void)SDL_RumbleGamepad(
		    pad, muted ? 0 : g_large_motor * 0x101U, muted ? 0 : g_small_motor * 0x101U,
		    g_rumble_until > now ? static_cast<uint32_t>(g_rumble_until - now) : 0);
	}
	SDL_UnlockJoysticks();
}

void SelectController(int controller) {
	if (g_controller != controller) {
		g_haptics_until = g_rumble_until = 0;
		ApplyRumble();
		g_controller  = controller;
		g_large_motor = g_small_motor = 0;
	}
}

bool RouteSpeaker(int controller, bool speaker) { // Caller holds g_mutex.
	// Route the right channel to the speaker and mute the headphones with the values Linux uses
	// without headphones (output report 0x02). Plugged-in headphones are not checked.
	std::array<uint8_t, 38> report {};
	report[0] = 0x80; // Audio control valid
	if (speaker) {
		report[0] |= 0x20; // Speaker volume valid
		report[1]  = 0x80; // Audio control 2 valid
		report[5]  = 0x64; // Speaker volume
		report[7]  = 0x30; // Output path: right channel to the speaker, headphones muted
		report[37] = 0x02; // Speaker preamp +6 dB
	}
	bool routed = false;
	SDL_LockJoysticks();
	if (auto* pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(controller)); pad != nullptr) {
		routed = SDL_SendGamepadEffect(pad, report.data(), static_cast<int>(report.size()));
	}
	SDL_UnlockJoysticks();
	if (routed && controller == g_controller) {
		ApplyRumble(true);
	}
	return routed;
}

bool SelectSpeaker(int controller) { // Caller holds g_mutex; -1 restores headphone routing.
	if (g_speaker_controller == controller) {
		return true;
	}
	if (g_speaker_controller != -1) {
		RouteSpeaker(g_speaker_controller, false);
	}
	g_speaker_controller = -1;
	if (controller != -1 && !RouteSpeaker(controller, true)) {
		return false;
	}
	g_speaker_controller = controller;
	return true;
}

void SDLCALL UpdateRumble(void*, SDL_AudioStream*, int, int) {
	Common::LockGuard lock(g_mutex);
	if (g_haptics_until != 0 && SDL_GetTicks() >= g_haptics_until) {
		g_haptics_until = 0;
		ApplyRumble();
	}
}

void UpdateBluetoothRumble() {
	UpdateRumble(nullptr, nullptr, 0, 0);
}

void ReleaseDevice(const Device& device, bool speaker, int controller) {
	if (device.sdl == nullptr && device.bluetooth == nullptr) {
		return;
	}
	DualSenseBluetooth::Close(device.bluetooth);
	// Destroy outside g_mutex: SDL waits for any running get callback.
	SDL_DestroyAudioStream(device.sdl);
	Common::LockGuard lock(g_mutex);
	if (!speaker && --g_haptics_streams == 0 && g_haptics_until != 0) {
		g_haptics_until = 0;
		ApplyRumble();
	}
	// Route back to the headphones once no speaker port plays on the controller.
	if (speaker && --g_speaker_streams.at(controller) == 0) {
		g_speaker_streams.erase(controller);
		if (g_speaker_controller == controller) {
			SelectSpeaker(-1);
		}
	}
}

bool RunDeviceJob() { // Runs one queued job on the calling thread; the fixture steps with it.
	std::function<void()> job;
	{
		std::lock_guard lock(g_jobs_mutex);
		if (g_jobs.empty()) {
			return false;
		}
		job = std::move(g_jobs.front());
		g_jobs.pop_front();
	}
	job();
	return true;
}

int SDLCALL DeviceThread(void*) {
	std::unique_lock lock(g_jobs_mutex);
	for (;;) {
		g_jobs_wake.wait(lock, [] { return g_jobs_stopping || !g_jobs.empty(); });
		if (g_jobs.empty()) {
			return 0; // Stopping, after every queued job ran.
		}
		lock.unlock();
		RunDeviceJob();
		lock.lock();
	}
}

// Returns false, without running it, for an open job when no device thread takes it.
bool PostDeviceJob(std::function<void()> job, bool open = false) {
	{
		std::lock_guard lock(g_jobs_mutex);
		if (g_jobs_thread != nullptr && !g_jobs_stopping) {
			g_jobs.push_back(std::move(job));
			g_jobs_wake.notify_one();
			return true;
		}
	}
	if (open) {
		return false; // Never open a device on the caller's thread: the stream falls back and retries.
	}
	job(); // A release already due: run it here, as without deferred devices.
	return true;
}

void CloseDevice(Stream* stream) {
	if (stream->job != nullptr) {
		std::unique_lock lock(g_jobs_mutex);
		const auto job  = std::move(stream->job);
		const bool done = job->done;
		job->cancelled  = !done; // The device thread releases what a cancelled job opens.
		lock.unlock();
		if (done && !job->unchanged &&
		    (job->result.sdl != nullptr || job->result.bluetooth != nullptr)) {
			PostDeviceJob([result = job->result, speaker = stream->speaker, controller = job->controller] {
				ReleaseDevice(result, speaker, controller);
			});
		}
	}
	const Device device {stream->device, stream->sdl, stream->bluetooth};
	stream->sdl       = nullptr;
	stream->bluetooth = nullptr;
	if (stream->deferred && (device.sdl != nullptr || device.bluetooth != nullptr)) {
		PostDeviceJob([device, speaker = stream->speaker, controller = stream->controller] {
			ReleaseDevice(device, speaker, controller);
		});
	} else {
		ReleaseDevice(device, stream->speaker, stream->controller);
	}
}

bool IsWireless(int controller) {
	SDL_LockJoysticks();
	auto*      pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(controller));
	const bool wireless =
	    pad != nullptr && SDL_GetGamepadConnectionState(pad) == SDL_JOYSTICK_CONNECTION_WIRELESS;
	SDL_UnlockJoysticks();
	return wireless;
}

void LogUnusable(int controller) { // Once per controller and state: why a DualSense gets no audio.
	SDL_LockJoysticks();
	auto*     pad   = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(controller));
	const int state = pad != nullptr ? static_cast<int>(SDL_GetGamepadConnectionState(pad)) : -2;
	SDL_UnlockJoysticks();
	Common::LockGuard lock(g_mutex);
	if (controller != g_unusable_controller || state != g_unusable_state) {
		g_unusable_controller = controller;
		g_unusable_state      = state;
		LOGF("DualSenseHaptics: no controller audio for controller %d: connection state %d is not "
		     "wireless, and USB needs exactly one wired DualSense\n",
		     controller, state);
	}
}

bool CanUseDevice(int controller) {
	// SDL exposes no portable association between a gamepad and its USB audio endpoint.
	// Require one wired DualSense; guessing with multiple pads could play on the wrong one.
	SDL_LockJoysticks();
	int   count                 = 0;
	auto* pads                  = SDL_GetGamepads(&count);
	int   wired_dualsense_count = 0;
	bool  found                 = false;
	for (int i = 0; i < count; i++) {
		auto* candidate = SDL_GetGamepadFromID(pads[i]);
		if (candidate != nullptr && SDL_GetGamepadTypeForID(pads[i]) == SDL_GAMEPAD_TYPE_PS5 &&
		    SDL_GetGamepadConnectionState(candidate) == SDL_JOYSTICK_CONNECTION_WIRED) {
			wired_dualsense_count++;
			found |= pads[i] == static_cast<SDL_JoystickID>(controller);
		}
	}
	SDL_free(pads);
	SDL_UnlockJoysticks();
	return found && wired_dualsense_count == 1;
}

SDL_AudioDeviceID FindDevice() {
	int               count   = 0;
	auto*             devices = SDL_GetAudioPlaybackDevices(&count);
	SDL_AudioDeviceID device  = 0;
	for (int i = 0; i < count; i++) {
		const char*   name = SDL_GetAudioDeviceName(devices[i]);
		SDL_AudioSpec spec {};
		const bool is_dualsense_name =
		    name != nullptr &&
		    (SDL_strcasestr(name, "DualSense") != nullptr ||
		     SDL_strcasestr(name, "Wireless Controller") != nullptr);
		if (is_dualsense_name &&
		    SDL_GetAudioDeviceFormat(devices[i], &spec, nullptr) && spec.channels == 4) {
			if (device != 0) {
				device = 0; // Multiple matching endpoints cannot be associated reliably either.
				break;
			}
			device = devices[i];
		}
	}
	SDL_free(devices);
	return device;
}

// Opens the USB endpoint or the Bluetooth session, then counts it and routes the speaker to it.
Device OpenController(uint32_t freq, bool speaker, int controller, bool wireless,
                      SDL_AudioDeviceID id) {
	Device device {id};
	bool   ready;
	if (wireless) {
		device.bluetooth =
		    DualSenseBluetooth::Open(freq, speaker, controller, UpdateBluetoothRumble);
		ready = device.bluetooth != nullptr;
	} else {
		const SDL_AudioSpec desired {SDL_AUDIO_F32, 4, static_cast<int>(freq)};
		SDL_AudioSpec       actual {};
		device.sdl = SDL_OpenAudioDeviceStream(id, &desired, UpdateRumble, nullptr);
		ready      = device.sdl != nullptr &&
		        SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(device.sdl), &actual, nullptr) &&
		        actual.channels == 4 && SDL_ResumeAudioStreamDevice(device.sdl);
	}
	if (ready) {
		Common::LockGuard lock(g_mutex);
		if (speaker) {
			ready = SelectSpeaker(controller);
			if (ready) {
				g_speaker_streams[controller]++;
			}
		} else {
			g_haptics_streams++;
		}
	}
	if (ready) {
		return device;
	}
	DualSenseBluetooth::Close(device.bluetooth);
	SDL_DestroyAudioStream(device.sdl);
	if (!wireless) {
		LOGF("DualSenseHaptics: cannot open quad output: %s\n", SDL_GetError());
	} else if (speaker && device.bluetooth != nullptr) {
		LOGF("DualSenseHaptics: cannot route the speaker of Bluetooth controller %d\n", controller);
	}
	return {id};
}

void RunOpenJob(const std::shared_ptr<OpenJob>& job) { // On the device thread, without audio locks.
	{
		// A job cancelled before it runs opens nothing, so it never moves the speaker routing.
		std::lock_guard lock(g_jobs_mutex);
		if (job->cancelled) {
			return;
		}
	}
	Device result {job->wireless ? 0 : FindDevice()};
	const bool unchanged = job->current != 0 && result.id == job->current;
	if (!unchanged && (job->wireless || result.id != 0)) {
		result = OpenController(job->freq, job->speaker, job->controller, job->wireless, result.id);
	}
	std::unique_lock lock(g_jobs_mutex);
	if (job->cancelled) {
		lock.unlock();
		ReleaseDevice(result, job->speaker, job->controller);
		return;
	}
	job->done      = true;
	job->unchanged = unchanged;
	job->result    = result;
}

void RefreshDevice(Stream* stream, int controller, bool wireless) {
	if (stream->controller != controller || (wireless && stream->sdl != nullptr) ||
	    (!wireless && stream->bluetooth != nullptr) ||
	    (stream->job != nullptr && stream->job->wireless != wireless)) {
		CloseDevice(stream);
		stream->controller = controller;
		stream->next_check = 0;
	}
	if (stream->job != nullptr) {
		std::unique_lock lock(g_jobs_mutex);
		if (!stream->job->done) {
			return; // Still opening: the caller falls back meanwhile.
		}
		const auto job = std::move(stream->job);
		lock.unlock();
		if (!job->unchanged) {
			CloseDevice(stream);
			stream->device    = job->result.id;
			stream->sdl       = job->result.sdl;
			stream->bluetooth = job->result.bluetooth;
			if (stream->sdl == nullptr && stream->bluetooth == nullptr) {
				stream->next_check = SDL_GetTicks() + 2000; // Retry a failed open later.
			}
		}
		return;
	}
	const auto now = SDL_GetTicks();
	if (stream->bluetooth != nullptr || now < stream->next_check) {
		return;
	}
	stream->next_check = now + 2000;
	if (stream->deferred) {
		stream->job = std::make_shared<OpenJob>(OpenJob {stream->freq, stream->speaker, controller,
		                                                 wireless,
		                                                 stream->sdl != nullptr ? stream->device : 0});
		if (!PostDeviceJob([job = stream->job] { RunOpenJob(job); }, true)) {
			stream->job = nullptr; // No device thread: retried after 2 s, falling back meanwhile.
		}
		return;
	}
	const auto device = wireless ? 0 : FindDevice();
	if (stream->device == device && stream->sdl != nullptr) {
		return;
	}
	CloseDevice(stream);
	stream->device = device;
	if (!wireless && device == 0) {
		return;
	}
	const auto opened = OpenController(stream->freq, stream->speaker, controller, wireless, device);
	stream->sdl       = opened.sdl;
	stream->bluetooth = opened.bluetooth;
}

uint64_t QueueUsbAudio(Stream* stream, uint32_t frames) {
	auto      queued = std::max(0, SDL_GetAudioStreamQueued(stream->sdl));
	const int bytes  = static_cast<int>(frames * FRAME_BYTES);
	const int max_bytes =
	    static_cast<int>(static_cast<uint64_t>(stream->freq) * FRAME_BYTES * MAX_QUEUE_MS / 1000);
	if (queued + bytes > max_bytes) {
		// Keep the newest sound after a brief device stall. Clearing the entire
		// stream produces a gap that is much longer than one audio block.
		SDL_AudioSpec              target {};
		std::array<uint8_t, 16384> discarded {};
		if (SDL_GetAudioStreamFormat(stream->sdl, nullptr, &target)) {
			const int frame_bytes = SDL_AUDIO_FRAMESIZE(target);
			if (frame_bytes > 0) {
				const int chunk_frames =
				    std::min<int>(static_cast<int>(discarded.size()) / frame_bytes,
				                  static_cast<int>((static_cast<uint64_t>(frames) * target.freq +
				                                    stream->freq - 1) /
				                                   stream->freq));
				while (queued + bytes > max_bytes && chunk_frames > 0 &&
				       SDL_GetAudioStreamData(stream->sdl, discarded.data(),
				                              chunk_frames * frame_bytes) > 0) {
					queued = std::max(0, SDL_GetAudioStreamQueued(stream->sdl));
				}
			}
		}
		if (queued + bytes > max_bytes) {
			SDL_ClearAudioStream(stream->sdl);
			queued = 0;
		}
	}
	if (!SDL_PutAudioStreamData(stream->sdl, stream->buffer.data(), bytes)) {
		return 0;
	}
	return static_cast<uint64_t>(queued + bytes) * 1000000 / (stream->freq * FRAME_BYTES);
}

} // namespace

Stream* Open(uint32_t freq, bool speaker) {
	if (freq == 0 || !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
		return nullptr;
	}
	return new Stream {.freq = freq, .speaker = speaker};
}

void Close(Stream* stream) {
	if (stream != nullptr) {
		CloseDevice(stream);
		delete stream;
		SDL_QuitSubSystem(SDL_INIT_AUDIO);
	}
}

void Detach(Stream* stream) {
	if (stream != nullptr) {
		CloseDevice(stream); // No-op once nothing is attached.
		stream->next_check = 0;
	}
}

bool UsesBluetooth(const Stream* stream) {
	return stream != nullptr && stream->bluetooth != nullptr;
}

uint64_t Queue(Stream* stream, int controller, const void* data, uint32_t frames, uint32_t channels,
               bool is_float, const int* volume, float gain, const float* gains,
               bool deferred_devices) {
	if (stream == nullptr || data == nullptr || frames == 0 || channels == 0 || volume == nullptr) {
		return 0;
	}
	stream->deferred |= deferred_devices;
	const auto max_frames =
	    static_cast<uint32_t>(static_cast<uint64_t>(stream->freq) * MAX_QUEUE_MS / 1000);
	const auto first_frame = frames > max_frames ? frames - max_frames : 0;
	frames -= first_frame;
	if (frames == 0) {
		return 0;
	}
	if (!stream->speaker &&
	    SDL_GetGamepadTypeForID(static_cast<SDL_JoystickID>(controller)) != SDL_GAMEPAD_TYPE_PS5) {
		CloseDevice(stream);
		stream->next_check = 0;
		// Non-DualSense pads have no haptic audio path: approximate it with the rumble motors.
		float peak[2] = {0.0f, 0.0f};
		for (uint32_t frame = 0; frame < frames; frame++) {
			for (uint32_t ch = 0; ch < 2; ch++) {
				const auto src_ch = channels == 1 ? 0 : ch;
				const auto index  = (static_cast<size_t>(first_frame) + frame) * channels + src_ch;
				float      value  = is_float ? static_cast<const float*>(data)[index]
				                             : static_cast<const int16_t*>(data)[index] / 32768.0f;
				value *= volume[src_ch] / 32768.0f * gain * (gains != nullptr ? gains[src_ch] : 1.0f);
				peak[ch] = std::max(peak[ch], std::fabs(value));
			}
		}
		// gain already carries the vibration intensity setting (audio.cpp).
		const auto to_motor = [floor = RumbleFloorEnabled() ? RUMBLE_HAPTIC_FLOOR : 0.0f](float v) {
			if (v < floor) return uint16_t {0};
			return static_cast<uint16_t>(std::clamp(v * 2.0f, 0.0f, 1.0f) * 65535.0f);
		};
		const std::array<uint16_t, 2> rumble {to_motor(peak[0]), to_motor(peak[1])};
		const auto now = SDL_GetTicks();
		const bool idle = rumble[0] == 0 && rumble[1] == 0;
		const auto elapsed = now - stream->rumble_sent;
		// Stopping is sent at once; level changes are rate limited to one write per interval.
		if ((rumble != stream->rumble && (idle || elapsed >= RUMBLE_INTERVAL_MS)) ||
		    (!idle && elapsed >= RUMBLE_REFRESH_MS)) {
			SDL_LockJoysticks();
			if (auto* pad = SDL_GetGamepadFromID(static_cast<SDL_JoystickID>(controller));
			    pad != nullptr) {
				(void) SDL_RumbleGamepad(pad, rumble[0], rumble[1], RUMBLE_DURATION_MS);
			}
			SDL_UnlockJoysticks();
			stream->rumble      = rumble;
			stream->rumble_sent = now;
		}
		return static_cast<uint64_t>(frames) * 1000000 / stream->freq;
	}
	const bool wireless = IsWireless(controller);
	if (!wireless && !CanUseDevice(controller)) {
		LogUnusable(controller);
		CloseDevice(stream);
		stream->next_check = 0; // Look for the device as soon as a DualSense is active again.
		return 0;
	}
	RefreshDevice(stream, controller, wireless);
	if (stream->sdl == nullptr && stream->bluetooth == nullptr) {
		return 0;
	}
	if (stream->speaker) {
		bool routed;
		{
			Common::LockGuard lock(g_mutex);
			routed = SelectSpeaker(controller);
		}
		if (!routed) {
			CloseDevice(stream);
			return 0;
		}
	}
	const uint32_t output_channels = wireless ? 2 : 4;
	const uint32_t channel_offset  = wireless || stream->speaker ? 0 : 2;
	stream->buffer.assign(static_cast<size_t>(frames) * output_channels, 0.0f);
	bool audible = false;
	for (uint32_t frame = 0; frame < frames; frame++) {
		for (uint32_t ch = 0; ch < 2; ch++) {
			const auto src_ch = channels == 1 ? 0 : ch;
			const auto index  = (static_cast<size_t>(first_frame) + frame) * channels + src_ch;
			float      value  = is_float ? static_cast<const float*>(data)[index]
			                             : static_cast<const int16_t*>(data)[index] / 32768.0f;
			value *= volume[src_ch] / 32768.0f * gain * (gains != nullptr ? gains[src_ch] : 1.0f);
			// USB places the speaker in front and the actuators in back; Bluetooth takes stereo.
			stream->buffer[static_cast<size_t>(frame) * output_channels + ch + channel_offset] =
			    value;
			audible |= std::isfinite(value) && std::fabs(value) > 1.0f / 1024;
		}
	}
	const auto queued_us =
	    wireless ? DualSenseBluetooth::Queue(stream->bluetooth, stream->buffer.data(), frames)
	             : QueueUsbAudio(stream, frames);
	if (queued_us == 0) {
		CloseDevice(stream);
		stream->next_check = SDL_GetTicks() + 2000;
		return 0;
	}
	if (audible && !stream->speaker) {
		Common::LockGuard lock(g_mutex);
		SelectController(controller);
		const auto now      = SDL_GetTicks();
		const bool starting = g_haptics_until <= now;
		g_haptics_until =
		    std::max(g_haptics_until, now + std::max<uint64_t>(queued_us / 1000, 250));
		if (starting) {
			ApplyRumble();
		}
	}
	return queued_us;
}

bool SetVibration(int controller, uint8_t large_motor, uint8_t small_motor, uint32_t duration_ms) {
	if (SDL_GetGamepadTypeForID(static_cast<SDL_JoystickID>(controller)) != SDL_GAMEPAD_TYPE_PS5) {
		return false;
	}
	Common::LockGuard lock(g_mutex);
	SelectController(controller);
	g_large_motor  = large_motor;
	g_small_motor  = small_motor;
	g_rumble_until = SDL_GetTicks() + duration_ms;
	ApplyRumble();
	return true;
}

void Start() {
	std::lock_guard lock(g_jobs_mutex);
	if (g_jobs_thread != nullptr || g_jobs_stopping) {
		return;
	}
	// One audio subsystem reference until Shutdown, so a stream the thread releases outlives a port
	// Close. Taken here on the main thread: SDL's reference counts are not thread safe.
	g_jobs_audio = SDL_InitSubSystem(SDL_INIT_AUDIO);
	if (!g_jobs_audio) {
		return; // No device thread: deferred streams keep falling back.
	}
	g_jobs_thread = SDL_CreateThread(DeviceThread, "DualSense audio devices", nullptr);
	if (g_jobs_thread == nullptr) {
		SDL_QuitSubSystem(SDL_INIT_AUDIO);
		g_jobs_audio = false;
	}
}

void Shutdown() {
	SDL_Thread* thread;
	{
		std::lock_guard lock(g_jobs_mutex);
		g_jobs_stopping = true;
		thread          = g_jobs_thread;
		g_jobs_wake.notify_one();
	}
	if (thread != nullptr) {
		SDL_WaitThread(thread, nullptr);
	}
	while (RunDeviceJob()) {
	}
	bool audio;
	{
		std::lock_guard lock(g_jobs_mutex);
		audio           = g_jobs_audio;
		g_jobs_audio    = false;
		g_jobs_thread   = nullptr;
		g_jobs_stopping = false;
	}
	if (audio) {
		SDL_QuitSubSystem(SDL_INIT_AUDIO);
	}
	DualSenseBluetooth::Shutdown();
	Common::LockGuard lock(g_mutex);
	SelectController(-1);
	SelectSpeaker(-1);
}

} // namespace Libs::Controller::DualSenseHaptics
