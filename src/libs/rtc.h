// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstdint>

namespace Libs::LibRtc::Rtc {

struct RtcTick {
	uint64_t tick;
};

static_assert(sizeof(RtcTick) == 8 && alignof(RtcTick) == 8);

} // namespace Libs::LibRtc::Rtc
