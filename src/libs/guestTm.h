// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include <type_traits>
namespace Libs::LibC {
// Kyty's existing nine-field console layout; host tm extensions are not guest ABI.
struct GuestTm {
 int32_t tm_sec,tm_min,tm_hour,tm_mday,tm_mon,tm_year,tm_wday,tm_yday,tm_isdst;
};
static_assert(std::is_standard_layout_v<GuestTm> && sizeof(GuestTm)==36 && alignof(GuestTm)==4);
static_assert(offsetof(GuestTm,tm_sec)==0 && offsetof(GuestTm,tm_min)==4 && offsetof(GuestTm,tm_hour)==8 && offsetof(GuestTm,tm_mday)==12 && offsetof(GuestTm,tm_mon)==16 && offsetof(GuestTm,tm_year)==20 && offsetof(GuestTm,tm_wday)==24 && offsetof(GuestTm,tm_yday)==28 && offsetof(GuestTm,tm_isdst)==32);
}
