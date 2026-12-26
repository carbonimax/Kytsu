// SPDX-License-Identifier: GPL-2.0-only
#pragma once
// E consumes native canonical contracts; do not duplicate their result/control types here.
#include "kernel/fileSystem.h"
#include "kernel/eventQueue.h"
#include "common/logging/log.h"
#include "libs/audio.h"
#include "libs/audio_internal.h"
namespace Libs::Audio::AudioOut2 {
#if defined(KYTY_FEX_GUEST)
int AudioOut2ContextPushControlled(AudioOut2ContextHandle ctx,uint32_t blocking,const AudioInternal::OutputControl& control,AudioInternal::OutputReport& report);
bool AudioOut2PortPcmBytes(AudioOut2PortHandle port,size_t* bytes);
#endif
}
#if defined(KYTY_FEX_GUEST)
namespace Libs::Font {
// Called under the font mutation mutex with retained backing; no image/output writes.
bool FontRenderImageCheck(void* handle, uint32_t code, float x, float y, bool coordinates);
}
#endif
