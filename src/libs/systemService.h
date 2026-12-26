#ifndef EMULATOR_LIBS_SYSTEMSERVICE_H_
#define EMULATOR_LIBS_SYSTEMSERVICE_H_

#include <cstdint>

namespace Libs::SystemService {

struct SystemServiceEvent {
	int32_t event_type;
	uint8_t data[8192];
};
static_assert(sizeof(SystemServiceEvent)==8196 && alignof(SystemServiceEvent)==4);

constexpr int32_t SYSTEM_SERVICE_EVENT_ENTITLEMENT_UPDATE = 0x10000003;
constexpr int32_t SYSTEM_SERVICE_EVENT_GAME_INTENT        = 0x10000017;

void NotifyEvent(int32_t event_type);

} // namespace Libs::SystemService

#endif
