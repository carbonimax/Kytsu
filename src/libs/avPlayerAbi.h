// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "common/abi.h"

#include <cstddef>
#include <cstdint>

namespace Libs::Audio::AvPlayer {

using AvPlayerAllocate          = KYTY_SYSV_ABI void* (*)(void*, uint32_t, uint32_t);
using AvPlayerDeallocate        = KYTY_SYSV_ABI void (*)(void*, void*);
using AvPlayerAllocateTexture   = KYTY_SYSV_ABI void* (*)(void*, uint32_t, uint32_t);
using AvPlayerDeallocateTexture = KYTY_SYSV_ABI void (*)(void*, void*);
using AvPlayerOpenFile          = KYTY_SYSV_ABI int (*)(void*, const char*);
using AvPlayerCloseFile         = KYTY_SYSV_ABI int (*)(void*);
using AvPlayerReadOffsetFile    = KYTY_SYSV_ABI int (*)(void*, uint8_t*, uint64_t, uint32_t);
using AvPlayerSizeFile          = KYTY_SYSV_ABI uint64_t (*)(void*);
using AvPlayerEventCallback     = KYTY_SYSV_ABI void (*)(void*, int32_t, int32_t, void*);

enum AvPlayerDebuglevels : int {
	AvplayerDbgNone,
	AvplayerDbgInfo,
	AvplayerDbgWarnings,
	AvplayerDbgAll
};

enum AvPlayerVideoDecoderType : uint32_t {
	AvPlayerVideoDecoderDefault   = 0,
	AvPlayerVideoDecoderSoftware2 = 1
};
enum AvPlayerAudioDecoderType : uint32_t { AvPlayerAudioDecoderDefault = 0 };
enum AvPlayerAudioChannelOrder : uint32_t {
	AvPlayerAudioChannelOrderDefault = 0,
	AvPlayerAudioChannelOrderExt     = 1,
	AvPlayerAudioChannelOrderLsRs    = 2
};

struct AvPlayerMemAllocator {
	void*                     object_pointer     = nullptr;
	AvPlayerAllocate          allocate           = nullptr;
	AvPlayerDeallocate        deallocate         = nullptr;
	AvPlayerAllocateTexture   allocate_texture   = nullptr;
	AvPlayerDeallocateTexture deallocate_texture = nullptr;
};
struct AvPlayerFileReplacement {
	void*                  object_pointer = nullptr;
	AvPlayerOpenFile       open           = nullptr;
	AvPlayerCloseFile      close          = nullptr;
	AvPlayerReadOffsetFile read_offset    = nullptr;
	AvPlayerSizeFile       size           = nullptr;
};
struct AvPlayerEventReplacement {
	void*                 object_pointer = nullptr;
	AvPlayerEventCallback event_callback = nullptr;
};

struct AvPlayerInitData {
	AvPlayerMemAllocator     memory_replacement;
	AvPlayerFileReplacement  file_replacement;
	AvPlayerEventReplacement event_replacement;
	AvPlayerDebuglevels      debug_level                   = AvplayerDbgNone;
	uint32_t                 base_priority                 = 0;
	int32_t                  num_output_video_framebuffers = 0;
	uint8_t                  auto_start                    = 0;
	uint8_t                  reserved[3]                   = {};
	const char*              default_language              = nullptr;
};

struct AvPlayerThreadInfo {
	uint32_t priority     = 0;
	uint32_t stack_size   = 0;
	uint64_t affinity     = 0;
	uint8_t  reserved[32] = {};
};
struct AvPlayerInitDataEx {
	size_t                   this_size = 0;
	AvPlayerMemAllocator     memory_replacement;
	AvPlayerFileReplacement  file_replacement;
	AvPlayerEventReplacement event_replacement;
	const char*              default_language = nullptr;
	AvPlayerDebuglevels      debug_level      = AvplayerDbgNone;
	uint8_t                  auto_start       = 0;
	uint8_t                  reserved[3]      = {};
	AvPlayerThreadInfo       audio_decoder;
	AvPlayerThreadInfo       video_decoder;
	AvPlayerThreadInfo       demuxer;
	AvPlayerThreadInfo       event;
	AvPlayerThreadInfo       call_queue;
	AvPlayerThreadInfo       http_command_processor;
	AvPlayerThreadInfo       http_segment_manager;
	AvPlayerThreadInfo       http_streamlist;
	AvPlayerThreadInfo       file_streaming;
	int32_t                  num_output_video_framebuffers = 0;
	uint8_t                  reserved2[4]                  = {};
};
enum AvPlayerUriType : uint32_t { AvPlayerUriTypeSource = 0 };
enum AvPlayerSourceType : uint32_t {
	AvPlayerSourceUnknown  = 0,
	AvPlayerSourceFileMp4  = 1,
	AvPlayerSourceFileWebm = 2,
	AvPlayerSourceHls      = 8
};
struct AvPlayerUri {
	const char* name   = nullptr;
	uint32_t    length = 0;
};
struct AvPlayerSourceDetails {
	AvPlayerUri        uri;
	uint8_t            reserved1[64] = {};
	AvPlayerSourceType source_type   = AvPlayerSourceUnknown;
	uint8_t            reserved2[44] = {};
};

struct AvPlayerDecoderInit {
	union {
		AvPlayerVideoDecoderType video_type;
		AvPlayerAudioDecoderType audio_type;
		uint8_t                  reserved[4];
	} decoder_type {};
	uint8_t reserved[4] = {};
	union {
		struct {
			uint64_t cpu_affinity_mask;
			int32_t  cpu_thread_priority;
			uint8_t  decode_input_queue_depth;
			uint8_t  compute_pipe_id;
			uint8_t  compute_queue_id;
			uint8_t  reserved[17];
		} video_sw2;
		struct {
			AvPlayerAudioChannelOrder audio_channel_order;
			uint8_t                   reserved[28];
		} audio;
		uint8_t reserved[32];
	} decoder_params {};
};
struct AvPlayerHttpContext {
	uint32_t http_context_id = 0;
	uint32_t ssl_context_id  = 0;
};
struct AvPlayerPostInitData {
	uint32_t            demux_video_buffer_size = 0;
	uint8_t             reserved[4]             = {};
	AvPlayerDecoderInit video_decoder_init;
	AvPlayerDecoderInit audio_decoder_init;
	AvPlayerHttpContext http_context;
	uint8_t             reserved2[56] = {};
};

static_assert(sizeof(AvPlayerInitData) == 120 && alignof(AvPlayerInitData) == 8);
static_assert(offsetof(AvPlayerInitData, file_replacement) == 40 && offsetof(AvPlayerInitData, event_replacement) == 80);
static_assert(offsetof(AvPlayerInitData, debug_level) == 96 && offsetof(AvPlayerInitData, default_language) == 112);
static_assert(sizeof(AvPlayerInitDataEx) == 560 && alignof(AvPlayerInitDataEx) == 8);
static_assert(offsetof(AvPlayerInitDataEx, default_language) == 104 && offsetof(AvPlayerInitDataEx, num_output_video_framebuffers) == 552);
static_assert(sizeof(AvPlayerSourceDetails) == 128 && alignof(AvPlayerSourceDetails) == 8);
static_assert(offsetof(AvPlayerUri, length) == 8 && offsetof(AvPlayerSourceDetails, source_type) == 80);
static_assert(sizeof(AvPlayerPostInitData) == 152 && alignof(AvPlayerPostInitData) == 8);
static_assert(offsetof(AvPlayerPostInitData, video_decoder_init) == 8);

struct AvPlayerInternal;
void AvPlayerHoldGuestCallbacks(AvPlayerInternal& player) noexcept;
// Source probing can use bridged file/event callbacks before guest decoding is enabled.
bool AvPlayerBindGuestProbe(AvPlayerInternal& player,const AvPlayerFileReplacement& file,const AvPlayerEventReplacement& event,uint64_t media_limit) noexcept;
bool AvPlayerBindGuestPlayback(AvPlayerInternal& player,const AvPlayerMemAllocator& allocator);
void AvPlayerCommitGuestVideoFrame(AvPlayerInternal& player) noexcept;
inline constexpr size_t AvPlayerStreamInfoBytes=32;
inline constexpr size_t AvPlayerStreamInfoExBytes=104;
inline constexpr size_t AvPlayerFrameInfoExBytes=104;
inline constexpr size_t AvPlayerFrameInfoExTimestampOffset=16;

} // namespace Libs::Audio::AvPlayer
