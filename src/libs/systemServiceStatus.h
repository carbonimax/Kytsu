// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstdint>
namespace Libs::SystemService {
struct SystemServiceStatus {
 int32_t event_num=0;
 bool is_system_ui_overlaid=false;
 bool is_in_background_execution=false;
 bool is_vr_play_area_overlaid=false;
 uint8_t reserved[127]={};
};
static_assert(sizeof(SystemServiceStatus)==136);
}
