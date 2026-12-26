#ifndef EMULATOR_INCLUDE_EMULATOR_DUALSENSE_HAPTICS_H_
#define EMULATOR_INCLUDE_EMULATOR_DUALSENSE_HAPTICS_H_

#include <cstdint>

namespace Libs::Controller::DualSenseHaptics {

struct Stream;

// A speaker stream plays a pad speaker port and routes the speaker to it; the others play vibration
// ports on the actuators.
Stream* Open(uint32_t freq, bool speaker);
void    Close(Stream* stream);
// Closes the controller device of this stream, if any, and restores its speaker routing; the
// stream stays usable and the next Queue reopens a device. Idempotent. A stream with deferred
// devices closes it on the device thread.
void Detach(Stream* stream);
// True while this stream is routed through the asynchronous Bluetooth HID sender.
bool UsesBluetooth(const Stream* stream);
// Returns how long the queued audio still plays, in microseconds, or 0 when no DualSense took it
// (the active pad has no usable controller audio device or its speaker cannot be routed).
// Ambiguous USB or Bluetooth endpoints are not selected. With deferred_devices, this stream opens
// and closes its USB or Bluetooth device on a device thread from then on: Queue returns 0 while the
// device opens, and a failed open is retried after 2 s.
uint64_t Queue(Stream* stream, int controller, const void* data, uint32_t frames, uint32_t channels,
               bool is_float, const int* volume, float gain = 1.0f,
               const float* gains = nullptr, bool deferred_devices = false);
// Returns false for other gamepad types, which retain the normal rumble path.
bool SetVibration(int controller, uint8_t large_motor, uint8_t small_motor,
                  uint32_t duration_ms = 0xffff);
// Starts the device thread of streams with deferred devices; call on the main thread. Without it,
// those streams keep falling back instead of opening a device on the caller's thread.
void Start();
// Also restores the headphone routing, after the device thread finished its queued work.
void Shutdown();

} // namespace Libs::Controller::DualSenseHaptics

#endif // EMULATOR_INCLUDE_EMULATOR_DUALSENSE_HAPTICS_H_
