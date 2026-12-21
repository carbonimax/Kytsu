// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include <type_traits>
namespace Libs::LibMouse::Mouse {
struct MouseData {
	uint64_t timestamp;
	bool     connected;
	uint8_t  padding[3];
	uint32_t buttons;
	int32_t  x_axis;
	int32_t  y_axis;
	int32_t  wheel;
	int32_t  tilt;
	uint8_t  reserved[8];
};
static_assert(sizeof(int)==4 && sizeof(int32_t)==4 && sizeof(bool)==1 && sizeof(MouseData)==40 && alignof(MouseData)==8 && std::is_trivially_copyable_v<MouseData>,"MouseRead guest ABI");
static_assert(offsetof(MouseData,timestamp)==0 && offsetof(MouseData,connected)==8 && offsetof(MouseData,padding)==9 && offsetof(MouseData,buttons)==12 && offsetof(MouseData,x_axis)==16 && offsetof(MouseData,y_axis)==20 && offsetof(MouseData,wheel)==24 && offsetof(MouseData,tilt)==28 && offsetof(MouseData,reserved)==32,"MouseRead output layout");
}
