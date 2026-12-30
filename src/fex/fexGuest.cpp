// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
#include "kernel/processTimeCounter.h"
#include "kernel/syncOnAddress.h"
#endif
// FEXCore guest engine for Kyty on Darwin arm64 (from the standalone harness, generalised to real imports).
#include "fex/fexGuest.h"
#include "fex/pthreadHandles.h"
#include "libs/systemServiceStatus.h"
#include "libs/systemService.h"
#include "libs/saveDataMemoryTypes.h"
#include "fex/hleCatalogue.h"
#include "fex/platformContracts.h"
namespace Libs::LibKernel { bool IsAllowedExceptionSignal(int signum); }
namespace Libs::LibNet { int* KYTY_SYSV_ABI GetNetErrorAddr(); }
namespace Libs::LibJson2 { struct JsonValue; JsonValue* JsonValueNew(); void JsonValueDelete(JsonValue*); bool JsonValueIsStaticNull(const JsonValue*); }
#if defined(KYTY_FEX_GUEST)
#include "libs/errno.h"
#endif
#include "common/alignment.h"
#include "common/guestMemory.h"
#if defined(KYTY_FEX_GUEST)
#include "graphics/host_gpu/renderer/image/imageInfo.h"
#endif
#include "graphics/host_gpu/pageManager.h"
#if defined(KYTY_FEX_GUEST)
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/cmdRecord.h"
#endif
#include "graphics/host_gpu/regionDefinitions.h"
#include "graphics/presentation/videoOut.h"
#include "kernel/eventQueue.h"
#include "kernel/module.h"
#if defined(KYTY_FEX_GUEST)
#include "kernel/semaphore.h"
#endif
#include "common/emulatorConfig.h"
#include "libs/controller.h"
#include "libs/padData.h"
#include "libs/mouseData.h"
#include "libs/ime.h"
#if defined(KYTY_FEX_GUEST)
#include "libs/udsEventTypes.h"
#endif
#include "libs/agc.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/shader/shader.h"
#include "libs/audio.h"
#include "libs/avPlayerAbi.h"
#include "libs/audio_internal.h"
#include "libs/rtc.h"
namespace Libs::LibAmpr::Ampr { const char* AprCommandBufferReadFileGuest(uint64_t command_buffer, uint32_t file_id, uint64_t destination, uint64_t size, uint64_t stack_args, bool (*map)(uint64_t, uint64_t, bool, uint64_t*), int* result, std::array<uint64_t,8>* refusal_snapshot); }
namespace Libs::LibAmpr::Ampr { const char* AprSubmitCommandBufferAndGetResultGuest(uint64_t command_buffer, uint32_t priority, uint64_t result, uint64_t out_submission_id, bool (*map)(uint64_t, uint64_t, bool, uint64_t*), bool (*write)(uint64_t, const void*, uint64_t), int* out); }
namespace Libs::LibAmpr::Ampr { int AprWaitCommandBufferSlice(uint32_t submission_id); }
namespace Libs::LibAmpr::Ampr { bool AprGuestWritesForCapture(std::vector<std::pair<uint64_t,uint64_t>>&,std::vector<std::shared_ptr<const void>>&,bool annotate_authority=false); }
namespace Libs::AprShared { const char* ResolvePathsToIdsAndSizesGuest(uint64_t path_list, uint32_t count, uint64_t ids, uint64_t sizes, uint64_t error_index, bool (*map)(uint64_t, uint64_t, bool, uint64_t*), int* result); }
#if defined(KYTY_FEX_GUEST)
#include "common/logging/log.h"
#include <thread>
#include <condition_variable>
#endif
#include "common/threads.h"

#include "loader/hleAdapter.h"
#include "loader/symbolDatabase.h"
#include "common/singleton.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"
#include "libs/libs.h"
#include "libs/libC.h"
#if defined(KYTY_FEX_GUEST)
#include "kernel/fileSystem.h"
#endif
#if defined(KYTY_FEX_GUEST)
#include "kernel/memory.h"
#endif
#if defined(KYTY_FEX_GUEST)
#include "kernel/memory.h"
#include <CommonCrypto/CommonDigest.h>
#endif
#if defined(KYTY_FEX_GUEST)
#include "libs/guestPrintf.h"
#include "libs/vaContext.h"
#endif

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/ArchHelpers/Arm64.h>
#include <FEXCore/Utils/LogManager.h>
#include <CodeEmitter/Buffer.h>
#if defined(KYTY_FEX_GUEST)
#include <Interface/Core/CPUBackend.h>
#endif

#include <algorithm>
#include <cassert>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <limits>
#include <deque>
#include <csignal>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <mach/mach_traps.h>
#include <mach/mach_vm.h>
#include <os/arch/arm64.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <mutex>
#include <condition_variable>
#include <memory>
#include <optional>
#include <type_traits>
#if defined(KYTY_FEX_GUEST)
#include <exception>
#include <shared_mutex>
#if defined(KYTY_FEX_TEST_HOOKS)
#include <thread>
#endif
#endif

#if !defined(__APPLE__) || !defined(__aarch64__)
#error FexGuest is the Darwin arm64 guest engine
#endif

// Fault handler: whether the host page under `host` has these rights now (the identity fault handler asks for read rights too).
static bool KeyWatchHostWritable(uint64_t host, vm_prot_t rights = VM_PROT_WRITE) {
	mach_vm_address_t a = host; mach_vm_size_t extent = 0; vm_region_basic_info_data_64_t info {}; mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object = MACH_PORT_NULL;
	const auto rc = mach_vm_region(mach_task_self(), &a, &extent, VM_REGION_BASIC_INFO_64, reinterpret_cast<vm_region_info_t>(&info), &count, &object);
	if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
	return rc == KERN_SUCCESS && a <= host && host - a < extent && (info.protection & rights) == rights;
}

extern "C" void FexCallbackTrampoline();
#if defined(KYTY_FEX_GUEST)
namespace Libs::LibC { void SetGuestEnvironment(int32_t argc, uint64_t argv, uint64_t envp); }
#endif

namespace Libs::UserService {
struct UserServiceGamePresets {
 size_t   this_size;
 uint32_t difficulty;
 uint32_t priority;
 uint32_t invert_vertical_view_for_1st_person_view;
 uint32_t invert_horizontal_view_for_1st_person_view;
 uint32_t invert_vertical_view_for_3rd_person_view;
 uint32_t invert_horizontal_view_for_3rd_person_view;
 uint32_t display_sub_titles;
 uint32_t audio_language;
};
static_assert(sizeof(size_t)==8 && sizeof(UserServiceGamePresets)==40 && alignof(UserServiceGamePresets)==8 && offsetof(UserServiceGamePresets,this_size)==0 && offsetof(UserServiceGamePresets,difficulty)==8 && offsetof(UserServiceGamePresets,priority)==12 && offsetof(UserServiceGamePresets,invert_vertical_view_for_1st_person_view)==16 && offsetof(UserServiceGamePresets,invert_horizontal_view_for_1st_person_view)==20 && offsetof(UserServiceGamePresets,invert_vertical_view_for_3rd_person_view)==24 && offsetof(UserServiceGamePresets,invert_horizontal_view_for_3rd_person_view)==28 && offsetof(UserServiceGamePresets,display_sub_titles)==32 && offsetof(UserServiceGamePresets,audio_language)==36);
}

namespace Libs::Font {
struct FontRenderSurface {
	void*   buffer;
	int32_t width_byte;
	int8_t  pixel_size_byte;
	uint8_t system_ext0;
	uint8_t system_ext1;
	uint8_t system_ext2;
	int32_t width;
	int32_t height;
	struct {
		uint32_t x0;
		uint32_t y0;
		uint32_t x1;
		uint32_t y1;
	} scissor;
	uint32_t system_use[22];
};
struct FontGlyphMetrics {
	float width;
	float height;
	struct {
		float bearing_x;
		float bearing_y;
		float advance;
	} horizontal;
	struct {
		float bearing_x;
		float bearing_y;
		float advance;
	} vertical;
};
struct FontTransImage {
	uint8_t* address;
	uint32_t width_byte;
	uint32_t image_width;
	uint32_t image_height;
};

struct FontSurfaceImage {
	uint8_t* address;
	uint32_t width_byte;
	uint8_t  pixel_size_byte;
	uint8_t  pixel_format;
};

struct FontGlyphImageMetrics {
	float    bearing_x;
	float    bearing_y;
	float    advance;
	float    stride;
	uint32_t width;
	uint32_t height;
};

struct FontRenderResult {
	const FontTransImage* trans_image;
	FontSurfaceImage      surface_image;
	struct {
		uint32_t x;
		uint32_t y;
		uint32_t w;
		uint32_t h;
	} update_rect;
	FontGlyphImageMetrics image_metrics;
};

struct FontHorizontalLayout {
	float base_line_y;
	float line_height;
	float effect_height;
};
struct FontVerticalLayout {
	float base_line_x;
	float line_width;
	float effect_width;
};
}

// GuestCopyFixup(dst,src,bytes): copies 4-byte words from guest memory (src) to host memory (dst). A size of 0 or not a
// multiple of 4 copies nothing and returns false. A leaf with no stack, call or lock: a fault on a guest load inside
// [function,end) resumes at the fail label, which returns false (FaultHandler, before anything else). The caller then takes
// its current path, outside the signal. Fail equals end. When src and dst are both 8-byte aligned, 32 bytes go per iteration
// as four aligned 8-byte loads (each single-copy atomic, so no 4-byte word is torn), the tail word by word as before.
extern "C" bool kyty_guest_copy_fixup(void* dst,const void* src,uint64_t bytes);
extern "C" const char kyty_guest_copy_fixup_end[],kyty_guest_copy_fixup_fail[];
// .alt_entry keeps the labels inside the function's atom: ld64 never splits or reorders them away from the loop.
asm(R"(
	.pushsection __TEXT,__text,regular,pure_instructions
	.p2align 2
	.globl _kyty_guest_copy_fixup
	.globl _kyty_guest_copy_fixup_end
	.globl _kyty_guest_copy_fixup_fail
	.alt_entry _kyty_guest_copy_fixup_end
	.alt_entry _kyty_guest_copy_fixup_fail
_kyty_guest_copy_fixup:
	cbz x2, 2f
	tst x2, #3
	b.ne 2f
	orr x3, x0, x1
	tst x3, #7
	b.ne 1f
3:	cmp x2, #32
	b.lo 4f
	ldp x3, x4, [x1]
	ldp x5, x6, [x1, #16]
	add x1, x1, #32
	stp x3, x4, [x0]
	stp x5, x6, [x0, #16]
	add x0, x0, #32
	sub x2, x2, #32
	b 3b
4:	cbz x2, 5f
	cmp x2, #8
	b.lo 1f
	ldr x3, [x1], #8
	str x3, [x0], #8
	sub x2, x2, #8
	b 4b
1:	ldr w3, [x1], #4
	str w3, [x0], #4
	subs x2, x2, #4
	b.ne 1b
5:	mov w0, #1
	ret
_kyty_guest_copy_fixup_end:
_kyty_guest_copy_fixup_fail:
2:	mov w0, #0
	ret
	.popsection
)");
// kyty_guest_store_fixup(dst,value,bytes): one store-release of the low 4 or 8 bytes of value to guest memory (dst, aligned by the
// caller): a single stlr, never two words. Any other size stores nothing and returns false. Same contract as GuestCopyFixup:
// a fault on the store inside [function,end) resumes at the fail label, which returns false.
extern "C" bool kyty_guest_store_fixup(void* dst,uint64_t value,uint64_t bytes);
extern "C" const char kyty_guest_store_fixup_end[],kyty_guest_store_fixup_fail[];
asm(R"(
	.pushsection __TEXT,__text,regular,pure_instructions
	.p2align 2
	.globl _kyty_guest_store_fixup
	.globl _kyty_guest_store_fixup_end
	.globl _kyty_guest_store_fixup_fail
	.alt_entry _kyty_guest_store_fixup_end
	.alt_entry _kyty_guest_store_fixup_fail
_kyty_guest_store_fixup:
	cmp x2, #8
	b.eq 8f
	cmp x2, #4
	b.ne 2f
	stlr w1, [x0]
	b 1f
8:	stlr x1, [x0]
1:	mov w0, #1
	ret
_kyty_guest_store_fixup_end:
_kyty_guest_store_fixup_fail:
2:	mov w0, #0
	ret
	.popsection
)");

namespace Loader::FexGuest {
RunResult Run(uint64_t rip,const uint64_t (&gp_args)[6],const uint64_t (&xmm_args)[8][2],uint64_t stack_top,const char* label,const char* return_stack_refusal=nullptr);
namespace {
using namespace FEXCore::X86State;

// Import thunk: `mov r10, rcx; syscall; ret`. `syscall` overwrites RCX (return RIP) and R11 (RFLAGS); RCX is the
// 4th SysV argument, so it travels in R10 (as in the Linux syscall ABI). FEX reports RIP at the `syscall`.
constexpr uint64_t ThunkPageSize = 0x40000, ThunkSlot = 16, ThunkSyscall = 3, ThunkSize = 8;
constexpr uint8_t kImportThunkBytes[ThunkSize] = {
    0x49, 0x89, 0xca, // mov r10, rcx
    0x0f, 0x05,       // syscall: HLE dispatch
    0xc3,             // ret
    0xeb, 0xfb        // jmp rel8 (-5 -> slot + 3, syscall restart after signal delivery)
};
// AGC CX stubs (2 in this build): 1 resolves Gen5::AgcSetCxRegIndirectPatchAddRegisters,
// 2 also its Uc and Sh variants, to a guest x86-64 copy of their native body (libs/agc.cpp reg_indirect_patch_add_registers),
// one per type in the last AgcStubReserve bytes of the thunk page, out of the import slots. Installed only under the x86
// path, where the identity fault handler serves the store. A stub serves a non-null, 4-aligned
// packet of its opcode and 5 dwords with a plain guest store (JIT fault, scope and watch paths, like any game store). Any
// other packet jumps to the unchanged HLE slot, and so does one accepted packet in 256 of each type, from the first: that
// audit runs the full HLE checks, whose named refusals (table, code, inventory, alias, CPU destination) the stub cannot see.
constexpr int agc_stub_mode=2;
struct AgcStubType { const char* dbg_name; const char* tag; uint8_t opcode; };
// Opcodes of graphics/guest_gpu/pm4.h: IT_SET_CONTEXT_REG_INDIRECT, IT_SET_UCONFIG_REG_INDIRECT, IT_SET_SH_REG_INDIRECT.
constexpr AgcStubType kAgcStubTypes[]={{"Gen5::AgcSetCxRegIndirectPatchAddRegisters","cx",0x9f},{"Gen5::AgcSetUcRegIndirectPatchAddRegisters","uc",0x64},{"Gen5::AgcSetShRegIndirectPatchAddRegisters","sh",0x63}};
// One 128-byte stride per stub, then the three 32-bit accepted-packet counters: guest data, never declared executable.
constexpr uint64_t AgcStubStride=128,AgcStubReserve=4*AgcStubStride,AgcStubOffset=ThunkPageSize-AgcStubReserve,AgcStubCounters=AgcStubOffset+3*AgcStubStride;
constexpr uint64_t AgcStubOpcode=20,AgcStubCounterDisp=34,AgcStubCounterNext=38,AgcStubJump=67;
constexpr uint8_t kAgcStubBytes[]={
    0x48, 0x85, 0xff,                   //  0 test rdi, rdi
    0x74, 0x3e,                         //  3 je   67 (HLE)
    0x40, 0xf6, 0xc7, 0x03,             //  5 test dil, 3
    0x75, 0x38,                         //  9 jne  67 (HLE)
    0x8b, 0x07,                         // 11 mov  eax, [rdi]
    0x25, 0x00, 0xff, 0xff, 0x3f,       // 13 and  eax, 0x3fffff00 (opcode, count)
    0x3d, 0x00, 0x00, 0x03, 0x00,       // 18 cmp  eax, 0x0003XX00 (opcode XX at 20, filled at install; KYTY_PM4_LEN 5)
    0x75, 0x2a,                         // 23 jne  67 (HLE)
    0xb8, 0x01, 0x00, 0x00, 0x00,       // 25 mov  eax, 1
    0xf0, 0x0f, 0xc1, 0x05,             // 30 lock xadd [rip+disp32], eax: this type's counter (disp32 at 34, filled at install)
    0x00, 0x00, 0x00, 0x00,             // 34
    0x84, 0xc0,                         // 38 test al, al
    0x74, 0x19,                         // 40 je   67 (HLE audit: old count % 256 == 0)
    0x8b, 0x47, 0x10,                   // 42 mov  eax, [rdi+16]
    0x8d, 0x14, 0x30,                   // 45 lea  edx, [rax+rsi]
    0x81, 0xe2, 0xff, 0x3f, 0x00, 0x00, // 48 and  edx, 0x3fff
    0x25, 0x00, 0xc0, 0xff, 0xff,       // 54 and  eax, 0xffffc000
    0x09, 0xd0,                         // 59 or   eax, edx
    0x89, 0x47, 0x10,                   // 61 mov  [rdi+16], eax
    0x31, 0xc0,                         // 64 xor  eax, eax (OK)
    0xc3,                               // 66 ret
    0xe9, 0x00, 0x00, 0x00, 0x00        // 67 jmp  rel32 -> this type's HLE slot (filled at install); only rax, flags changed
};
// FEX may probe 30 bytes past the start of the last decoded instruction (SampleParkedJitBlock): keep them in the stride.
static_assert(sizeof(kAgcStubBytes)==AgcStubJump+5 && AgcStubJump+30<=AgcStubStride && AgcStubOffset%ThunkSlot==0 && AgcStubCounters+4*std::size(kAgcStubTypes)<=ThunkPageSize);
static_assert(kAgcStubBytes[3+1]==AgcStubJump-5 && kAgcStubBytes[9+1]==AgcStubJump-11 && kAgcStubBytes[23+1]==AgcStubJump-25 && kAgcStubBytes[40+1]==AgcStubJump-42 && kAgcStubBytes[AgcStubJump]==0xe9);
static_assert(kAgcStubBytes[AgcStubOpcode-2]==0x3d && kAgcStubBytes[AgcStubOpcode+1]==0x03 && kAgcStubBytes[AgcStubCounterDisp-1]==0x05 && AgcStubCounterNext==AgcStubCounterDisp+4 && kAgcStubBytes[AgcStubCounterNext]==0x84);
std::atomic<uint64_t> agc_stub_slots[std::size(kAgcStubTypes)]{}; // the HLE slot each installed stub falls back to; 0 until installed
// AGC DCB stubs (1 in this build): resolves the DCB packet builders (kDcbStubTypes) to guest
// x86-64 stubs, one per type in the DcbStubReserve bytes below the PatchAdd reserve, out of the import slots. Installed only
// under the x86 path, as the CX stubs. A stub appends its builder's packet at cursor_up and advances
// cursor_up with plain guest stores, as the native library would, when the header is in AgcGuestPacket's success set, the
// packet fits without the growth callback and the arguments are in the stub's class. Any other call, and one accepted packet
// in 256 per type from the first (audit), jumps to the unchanged HLE slot. No lock, no E, no host write: a store on a watched
// page takes the JIT fault path of any game store. 2: the stub writes the packet at cursor_up without advancing it and jumps
// to the HLE with rax = DcbStubMagic<<32 | dwords; the HLE serves the call and compares its packet with the stub's
// (DcbStubProbe). The three *RegistersIndirect builders have no parity measure in game: they stay on the HLE. The arrays are llvm-mc output of an x86-64 source kept outside the tree; each line names
// the instruction it encodes.
constexpr int agc_dcb_stub_mode=1;
constexpr bool agc_dcb_stub_indirect=false; // the *RegistersIndirect builders stay on the HLE
constexpr uint8_t kDcbStub_pop[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x49,0x83,0xfa,0x02,                                           // 05f cmp r10, 0x2
    0x72,0x9b,                                                     // 063 jb 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 065 mov r11d, 0x1
    0xf0,                                                          // 06b lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 06c xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 074 test r11b, r11b
    0x74,0x87,                                                     // 077 je 000
    0xc7,0x00,0x30,0x10,0x00,0xc0,                                 // 079 mov dword ptr [rax], 0xc0001030
    0xc7,0x40,0x04,0x00,0x00,0x00,0x00,                            // 07f mov dword ptr [rax + 0x4], 0x0
    0x41,0xba,0x02,0x00,0x00,0x00,                                 // 086 mov r10d, 0x2
    0x66,0x90,                                                     // 08c nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 08e lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 092 mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 096 ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 097 movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 0a1 or r10, r11
    0x4c,0x89,0xd0,                                                // 0a4 mov rax, r10
    0xe9,0x56,0xff,0xff,0xff,                                      // 0a7 jmp 002
};
constexpr uint8_t kDcbStub_event[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x40,0x80,0xfe,0x3f,                                           // 05f cmp sil, 0x3f
    0x77,0x9b,                                                     // 063 ja 000
    0x44,0x0f,0xb6,0xde,                                           // 065 movzx r11d, sil
    0x41,0x81,0xe3,0xfe,0x00,0x00,0x00,                            // 069 and r11d, 0xfe
    0x41,0x83,0xfb,0x38,                                           // 070 cmp r11d, 0x38
    0x74,0x8a,                                                     // 074 je 000
    0x49,0x83,0xfa,0x02,                                           // 076 cmp r10, 0x2
    0x72,0x84,                                                     // 07a jb 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 07c mov r11d, 0x1
    0xf0,                                                          // 082 lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 083 xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 08b test r11b, r11b
    0x0f,0x84,0x6c,0xff,0xff,0xff,                                 // 08e je 000
    0xc7,0x00,0x00,0x46,0x00,0xc0,                                 // 094 mov dword ptr [rax], 0xc0004600
    0x44,0x0f,0xb6,0xde,                                           // 09a movzx r11d, sil
    0x41,0x83,0xfb,0x07,                                           // 09e cmp r11d, 0x7
    0x74,0x0c,                                                     // 0a2 je 0b0
    0x41,0x83,0xfb,0x0f,                                           // 0a4 cmp r11d, 0xf
    0x74,0x06,                                                     // 0a8 je 0b0
    0x41,0x83,0xfb,0x10,                                           // 0aa cmp r11d, 0x10
    0x75,0x07,                                                     // 0ae jne 0b7
    0x41,0x81,0xcb,0x00,0x04,0x00,0x00,                            // 0b0 or r11d, 0x400
    0x44,0x89,0x58,0x04,                                           // 0b7 mov dword ptr [rax + 0x4], r11d
    0x41,0xba,0x02,0x00,0x00,0x00,                                 // 0bb mov r10d, 0x2
    0x66,0x90,                                                     // 0c1 nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 0c3 lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 0c7 mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 0cb ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 0cc movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 0d6 or r10, r11
    0x4c,0x89,0xd0,                                                // 0d9 mov rax, r10
    0xe9,0x21,0xff,0xff,0xff,                                      // 0dc jmp 002
};
constexpr uint8_t kDcbStub_wait[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x40,0x80,0xfe,0x01,                                           // 05f cmp sil, 0x1
    0x77,0x9b,                                                     // 063 ja 000
    0x4d,0x85,0xc9,                                                // 065 test r9, r9
    0x74,0x1e,                                                     // 068 je 088
    0x4d,0x89,0xcb,                                                // 06a mov r11, r9
    0x49,0xc1,0xeb,0x28,                                           // 06d shr r11, 0x28
    0x75,0x8d,                                                     // 071 jne 000
    0x49,0x83,0xf9,0x08,                                           // 073 cmp r9, 0x8
    0x73,0x0f,                                                     // 077 jae 088
    0x49,0x83,0xf9,0x04,                                           // 079 cmp r9, 0x4
    0x72,0x81,                                                     // 07d jb 000
    0x40,0x84,0xf6,                                                // 07f test sil, sil
    0x0f,0x85,0x78,0xff,0xff,0xff,                                 // 082 jne 000
    0x49,0x83,0xfa,0x0e,                                           // 088 cmp r10, 0xe
    0x0f,0x82,0x6e,0xff,0xff,0xff,                                 // 08c jb 000
    0x40,0x84,0xf6,                                                // 092 test sil, sil
    0x74,0x0a,                                                     // 095 je 0a1
    0x49,0x83,0xfa,0x10,                                           // 097 cmp r10, 0x10
    0x0f,0x82,0x5f,0xff,0xff,0xff,                                 // 09b jb 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 0a1 mov r11d, 0x1
    0xf0,                                                          // 0a7 lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 0a8 xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 0b0 test r11b, r11b
    0x0f,0x84,0x47,0xff,0xff,0xff,                                 // 0b3 je 000
    0xc7,0x00,0x04,0x79,0x02,0xc0,                                 // 0b9 mov dword ptr [rax], 0xc0027904
    0xc7,0x40,0x04,0x42,0x03,0x00,0x00,                            // 0bf mov dword ptr [rax + 0x4], 0x342
    0x4d,0x89,0xcb,                                                // 0c6 mov r11, r9
    0x49,0xc1,0xeb,0x20,                                           // 0c9 shr r11, 0x20
    0x41,0x81,0xe3,0xff,0xff,0x00,0x00,                            // 0cd and r11d, 0xffff
    0x41,0xba,0x00,0x00,0x01,0xc8,                                 // 0d4 mov r10d, 0xc8010000
    0x40,0x84,0xf6,                                                // 0da test sil, sil
    0x74,0x06,                                                     // 0dd je 0e5
    0x41,0xba,0x00,0x00,0x02,0xc8,                                 // 0df mov r10d, 0xc8020000
    0x45,0x09,0xd3,                                                // 0e5 or r11d, r10d
    0x44,0x89,0x58,0x08,                                           // 0e8 mov dword ptr [rax + 0x8], r11d
    0x44,0x89,0x48,0x0c,                                           // 0ec mov dword ptr [rax + 0xc], r9d
    0x44,0x0f,0xb6,0xda,                                           // 0f0 movzx r11d, dl
    0x41,0x83,0xe3,0x07,                                           // 0f4 and r11d, 0x7
    0x41,0x83,0xcb,0x10,                                           // 0f8 or r11d, 0x10
    0x45,0x0f,0xb6,0xd0,                                           // 0fc movzx r10d, r8b
    0x41,0x83,0xe2,0x03,                                           // 100 and r10d, 0x3
    0x41,0xc1,0xe2,0x19,                                           // 104 shl r10d, 0x19
    0x45,0x09,0xd3,                                                // 108 or r11d, r10d
    0x40,0x84,0xf6,                                                // 10b test sil, sil
    0x0f,0x85,0x94,0x00,0x00,0x00,                                 // 10e jne 1a8
    0x44,0x0f,0xb6,0xd1,                                           // 114 movzx r10d, cl
    0x41,0x83,0xe2,0x03,                                           // 118 and r10d, 0x3
    0x41,0xc1,0xe2,0x08,                                           // 11c shl r10d, 0x8
    0x45,0x09,0xd3,                                                // 120 or r11d, r10d
    0x44,0x0f,0xb6,0xd1,                                           // 123 movzx r10d, cl
    0x41,0x83,0xe2,0x0c,                                           // 127 and r10d, 0xc
    0x41,0xc1,0xe2,0x04,                                           // 12b shl r10d, 0x4
    0x45,0x09,0xd3,                                                // 12f or r11d, r10d
    0xc7,0x40,0x10,0x00,0x3c,0x05,0xc0,                            // 132 mov dword ptr [rax + 0x10], 0xc0053c00
    0x44,0x89,0x58,0x14,                                           // 139 mov dword ptr [rax + 0x14], r11d
    0x45,0x89,0xcb,                                                // 13d mov r11d, r9d
    0x41,0x83,0xe3,0xfc,                                           // 140 and r11d, -0x4
    0x44,0x89,0x58,0x18,                                           // 144 mov dword ptr [rax + 0x18], r11d
    0x4d,0x89,0xcb,                                                // 148 mov r11, r9
    0x49,0xc1,0xeb,0x20,                                           // 14b shr r11, 0x20
    0x41,0x81,0xe3,0xff,0xff,0x03,0x00,                            // 14f and r11d, 0x3ffff
    0x44,0x89,0x58,0x1c,                                           // 156 mov dword ptr [rax + 0x1c], r11d
    0x44,0x8b,0x5c,0x24,0x08,                                      // 15a mov r11d, dword ptr [rsp + 0x8]
    0x44,0x89,0x58,0x20,                                           // 15f mov dword ptr [rax + 0x20], r11d
    0x44,0x8b,0x5c,0x24,0x10,                                      // 163 mov r11d, dword ptr [rsp + 0x10]
    0x44,0x89,0x58,0x24,                                           // 168 mov dword ptr [rax + 0x24], r11d
    0x44,0x8b,0x5c,0x24,0x18,                                      // 16c mov r11d, dword ptr [rsp + 0x18]
    0x41,0xc1,0xeb,0x04,                                           // 171 shr r11d, 0x4
    0x41,0x81,0xfb,0xff,0xff,0x00,0x00,                            // 175 cmp r11d, 0xffff
    0x76,0x06,                                                     // 17c jbe 184
    0x41,0xbb,0xff,0xff,0x00,0x00,                                 // 17e mov r11d, 0xffff
    0x44,0x89,0x58,0x28,                                           // 184 mov dword ptr [rax + 0x28], r11d
    0xc7,0x40,0x2c,0x04,0x79,0x01,0xc0,                            // 188 mov dword ptr [rax + 0x2c], 0xc0017904
    0xc7,0x40,0x30,0x42,0x03,0x00,0x00,                            // 18f mov dword ptr [rax + 0x30], 0x342
    0xc7,0x40,0x34,0x00,0x00,0x00,0xc8,                            // 196 mov dword ptr [rax + 0x34], 0xc8000000
    0x41,0xba,0x0e,0x00,0x00,0x00,                                 // 19d mov r10d, 0xe
    0xe9,0xa1,0x00,0x00,0x00,                                      // 1a3 jmp 249
    0x44,0x0f,0xb6,0xd1,                                           // 1a8 movzx r10d, cl
    0x41,0x83,0xe2,0x01,                                           // 1ac and r10d, 0x1
    0x41,0xc1,0xe2,0x08,                                           // 1b0 shl r10d, 0x8
    0x45,0x09,0xd3,                                                // 1b4 or r11d, r10d
    0x44,0x0f,0xb6,0xd1,                                           // 1b7 movzx r10d, cl
    0x41,0x83,0xe2,0x06,                                           // 1bb and r10d, 0x6
    0x41,0xc1,0xe2,0x05,                                           // 1bf shl r10d, 0x5
    0x45,0x09,0xd3,                                                // 1c3 or r11d, r10d
    0xc7,0x40,0x10,0x00,0x93,0x07,0xc0,                            // 1c6 mov dword ptr [rax + 0x10], 0xc0079300
    0x44,0x89,0x58,0x14,                                           // 1cd mov dword ptr [rax + 0x14], r11d
    0x45,0x89,0xcb,                                                // 1d1 mov r11d, r9d
    0x41,0x83,0xe3,0xf8,                                           // 1d4 and r11d, -0x8
    0x44,0x89,0x58,0x18,                                           // 1d8 mov dword ptr [rax + 0x18], r11d
    0x4d,0x89,0xcb,                                                // 1dc mov r11, r9
    0x49,0xc1,0xeb,0x20,                                           // 1df shr r11, 0x20
    0x41,0x81,0xe3,0xff,0xff,0x03,0x00,                            // 1e3 and r11d, 0x3ffff
    0x44,0x89,0x58,0x1c,                                           // 1ea mov dword ptr [rax + 0x1c], r11d
    0x44,0x8b,0x5c,0x24,0x08,                                      // 1ee mov r11d, dword ptr [rsp + 0x8]
    0x44,0x89,0x58,0x20,                                           // 1f3 mov dword ptr [rax + 0x20], r11d
    0x44,0x8b,0x5c,0x24,0x0c,                                      // 1f7 mov r11d, dword ptr [rsp + 0xc]
    0x44,0x89,0x58,0x24,                                           // 1fc mov dword ptr [rax + 0x24], r11d
    0x44,0x8b,0x5c,0x24,0x10,                                      // 200 mov r11d, dword ptr [rsp + 0x10]
    0x44,0x89,0x58,0x28,                                           // 205 mov dword ptr [rax + 0x28], r11d
    0x44,0x8b,0x5c,0x24,0x14,                                      // 209 mov r11d, dword ptr [rsp + 0x14]
    0x44,0x89,0x58,0x2c,                                           // 20e mov dword ptr [rax + 0x2c], r11d
    0x44,0x8b,0x5c,0x24,0x18,                                      // 212 mov r11d, dword ptr [rsp + 0x18]
    0x41,0xc1,0xeb,0x04,                                           // 217 shr r11d, 0x4
    0x41,0x81,0xfb,0xff,0xff,0x00,0x00,                            // 21b cmp r11d, 0xffff
    0x76,0x06,                                                     // 222 jbe 22a
    0x41,0xbb,0xff,0xff,0x00,0x00,                                 // 224 mov r11d, 0xffff
    0x44,0x89,0x58,0x30,                                           // 22a mov dword ptr [rax + 0x30], r11d
    0xc7,0x40,0x34,0x04,0x79,0x01,0xc0,                            // 22e mov dword ptr [rax + 0x34], 0xc0017904
    0xc7,0x40,0x38,0x42,0x03,0x00,0x00,                            // 235 mov dword ptr [rax + 0x38], 0x342
    0xc7,0x40,0x3c,0x00,0x00,0x00,0xc8,                            // 23c mov dword ptr [rax + 0x3c], 0xc8000000
    0x41,0xba,0x10,0x00,0x00,0x00,                                 // 243 mov r10d, 0x10
    0x66,0x90,                                                     // 249 nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 24b lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 24f mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 253 ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 254 movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 25e or r10, r11
    0x4c,0x89,0xd0,                                                // 261 mov rax, r10
    0xe9,0x99,0xfd,0xff,0xff,                                      // 264 jmp 002
};
constexpr uint8_t kDcbStub_data[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x4d,0x85,0xc0,                                                // 05f test r8, r8
    0x74,0x9c,                                                     // 062 je 000
    0x41,0x81,0xf9,0xfe,0x3f,0x00,0x00,                            // 064 cmp r9d, 0x3ffe
    0x73,0x93,                                                     // 06b jae 000
    0x45,0x85,0xc9,                                                // 06d test r9d, r9d
    0x74,0x8e,                                                     // 070 je 000
    0x45,0x89,0xcb,                                                // 072 mov r11d, r9d
    0x49,0x83,0xc3,0x04,                                           // 075 add r11, 0x4
    0x4d,0x39,0xd3,                                                // 079 cmp r11, r10
    0x77,0x82,                                                     // 07c ja 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 07e mov r11d, 0x1
    0xf0,                                                          // 084 lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 085 xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 08d test r11b, r11b
    0x0f,0x84,0x6a,0xff,0xff,0xff,                                 // 090 je 000
    0x45,0x89,0xcb,                                                // 096 mov r11d, r9d
    0x41,0x83,0xc3,0x02,                                           // 099 add r11d, 0x2
    0x41,0xc1,0xe3,0x10,                                           // 09d shl r11d, 0x10
    0x41,0x81,0xcb,0x00,0x37,0x00,0xc0,                            // 0a1 or r11d, 0xc0003700
    0x44,0x89,0x18,                                                // 0a8 mov dword ptr [rax], r11d
    0x44,0x0f,0xb6,0xd6,                                           // 0ab movzx r10d, sil
    0x41,0x83,0xe2,0x01,                                           // 0af and r10d, 0x1
    0x41,0xc1,0xe2,0x1e,                                           // 0b3 shl r10d, 0x1e
    0x44,0x0f,0xb6,0xde,                                           // 0b7 movzx r11d, sil
    0x41,0x83,0xe3,0x1e,                                           // 0bb and r11d, 0x1e
    0x41,0xc1,0xe3,0x07,                                           // 0bf shl r11d, 0x7
    0x45,0x09,0xda,                                                // 0c3 or r10d, r11d
    0x44,0x0f,0xb6,0x5c,0x24,0x08,                                 // 0c6 movzx r11d, byte ptr [rsp + 0x8]
    0x41,0x83,0xe3,0x01,                                           // 0cc and r11d, 0x1
    0x41,0xc1,0xe3,0x10,                                           // 0d0 shl r11d, 0x10
    0x45,0x09,0xda,                                                // 0d4 or r10d, r11d
    0x44,0x0f,0xb6,0xda,                                           // 0d7 movzx r11d, dl
    0x41,0x83,0xe3,0x03,                                           // 0db and r11d, 0x3
    0x41,0xc1,0xe3,0x19,                                           // 0df shl r11d, 0x19
    0x45,0x09,0xda,                                                // 0e3 or r10d, r11d
    0x40,0x84,0xf6,                                                // 0e6 test sil, sil
    0x74,0x11,                                                     // 0e9 je 0fc
    0x44,0x0f,0xb6,0x5c,0x24,0x10,                                 // 0eb movzx r11d, byte ptr [rsp + 0x10]
    0x41,0x83,0xe3,0x01,                                           // 0f1 and r11d, 0x1
    0x41,0xc1,0xe3,0x14,                                           // 0f5 shl r11d, 0x14
    0x45,0x09,0xda,                                                // 0f9 or r10d, r11d
    0x44,0x89,0x50,0x04,                                           // 0fc mov dword ptr [rax + 0x4], r10d
    0x41,0x89,0xcb,                                                // 100 mov r11d, ecx
    0x41,0x83,0xe3,0xfc,                                           // 103 and r11d, -0x4
    0x44,0x89,0x58,0x08,                                           // 107 mov dword ptr [rax + 0x8], r11d
    0x49,0x89,0xcb,                                                // 10b mov r11, rcx
    0x49,0xc1,0xeb,0x20,                                           // 10e shr r11, 0x20
    0x44,0x89,0x58,0x0c,                                           // 112 mov dword ptr [rax + 0xc], r11d
    0x45,0x31,0xd2,                                                // 116 xor r10d, r10d
    0x45,0x39,0xca,                                                // 119 cmp r10d, r9d
    0x73,0x0e,                                                     // 11c jae 12c
    0x47,0x8b,0x1c,0x90,                                           // 11e mov r11d, dword ptr [r8 + 4*r10]
    0x46,0x89,0x5c,0x90,0x10,                                      // 122 mov dword ptr [rax + 4*r10 + 0x10], r11d
    0x41,0xff,0xc2,                                                // 127 inc r10d
    0xeb,0xed,                                                     // 12a jmp 119
    0x45,0x89,0xca,                                                // 12c mov r10d, r9d
    0x49,0x83,0xc2,0x04,                                           // 12f add r10, 0x4
    0x66,0x90,                                                     // 133 nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 135 lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 139 mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 13d ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 13e movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 148 or r10, r11
    0x4c,0x89,0xd0,                                                // 14b mov rax, r10
    0xe9,0xaf,0xfe,0xff,0xff,                                      // 14e jmp 002
};
constexpr uint8_t kDcbStub_shrange[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x81,0xf9,0xff,0x3f,0x00,0x00,                                 // 05f cmp ecx, 0x3fff
    0x77,0x99,                                                     // 065 ja 000
    0xf6,0xc2,0x03,                                                // 067 test dl, 0x3
    0x74,0x04,                                                     // 06a je 070
    0x85,0xc9,                                                     // 06c test ecx, ecx
    0x75,0x90,                                                     // 06e jne 000
    0x41,0x89,0xcb,                                                // 070 mov r11d, ecx
    0x49,0x83,0xc3,0x02,                                           // 073 add r11, 0x2
    0x4d,0x39,0xd3,                                                // 077 cmp r11, r10
    0x77,0x84,                                                     // 07a ja 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 07c mov r11d, 0x1
    0xf0,                                                          // 082 lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 083 xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 08b test r11b, r11b
    0x0f,0x84,0x6c,0xff,0xff,0xff,                                 // 08e je 000
    0x41,0x89,0xcb,                                                // 094 mov r11d, ecx
    0x41,0xc1,0xe3,0x10,                                           // 097 shl r11d, 0x10
    0x41,0x81,0xcb,0x00,0x76,0x00,0xc0,                            // 09b or r11d, 0xc0007600
    0x44,0x89,0x18,                                                // 0a2 mov dword ptr [rax], r11d
    0x44,0x0f,0xb7,0xde,                                           // 0a5 movzx r11d, si
    0x44,0x89,0x58,0x04,                                           // 0a9 mov dword ptr [rax + 0x4], r11d
    0x48,0x85,0xd2,                                                // 0ad test rdx, rdx
    0x74,0x16,                                                     // 0b0 je 0c8
    0x45,0x31,0xd2,                                                // 0b2 xor r10d, r10d
    0x41,0x39,0xca,                                                // 0b5 cmp r10d, ecx
    0x73,0x0e,                                                     // 0b8 jae 0c8
    0x46,0x8b,0x1c,0x92,                                           // 0ba mov r11d, dword ptr [rdx + 4*r10]
    0x46,0x89,0x5c,0x90,0x08,                                      // 0be mov dword ptr [rax + 4*r10 + 0x8], r11d
    0x41,0xff,0xc2,                                                // 0c3 inc r10d
    0xeb,0xed,                                                     // 0c6 jmp 0b5
    0x41,0x89,0xca,                                                // 0c8 mov r10d, ecx
    0x49,0x83,0xc2,0x02,                                           // 0cb add r10, 0x2
    0x66,0x90,                                                     // 0cf nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 0d1 lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 0d5 mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 0d9 ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 0da movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 0e4 or r10, r11
    0x4c,0x89,0xd0,                                                // 0e7 mov rax, r10
    0xe9,0x13,0xff,0xff,0xff,                                      // 0ea jmp 002
};
constexpr uint8_t kDcbStub_acq[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x49,0x83,0xfa,0x08,                                           // 05f cmp r10, 0x8
    0x72,0x9b,                                                     // 063 jb 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 065 mov r11d, 0x1
    0xf0,                                                          // 06b lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 06c xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 074 test r11b, r11b
    0x74,0x87,                                                     // 077 je 000
    0xc7,0x00,0x00,0x58,0x06,0xc0,                                 // 079 mov dword ptr [rax], 0xc0065800
    0x44,0x8b,0x5c,0x24,0x08,                                      // 07f mov r11d, dword ptr [rsp + 0x8]
    0x41,0xc1,0xeb,0x04,                                           // 084 shr r11d, 0x4
    0x41,0x81,0xfb,0xff,0xff,0x00,0x00,                            // 088 cmp r11d, 0xffff
    0x76,0x06,                                                     // 08f jbe 097
    0x41,0xbb,0xff,0xff,0x00,0x00,                                 // 091 mov r11d, 0xffff
    0x44,0x89,0x58,0x18,                                           // 097 mov dword ptr [rax + 0x18], r11d
    0x44,0x0f,0xb6,0xd6,                                           // 09b movzx r10d, sil
    0x41,0xc1,0xe2,0x1f,                                           // 09f shl r10d, 0x1f
    0x41,0x89,0xd3,                                                // 0a3 mov r11d, edx
    0x41,0x81,0xe3,0xc0,0x7f,0x00,0x06,                            // 0a6 and r11d, 0x6007fc0
    0x45,0x09,0xda,                                                // 0ad or r10d, r11d
    0xf7,0xc2,0x00,0x00,0x00,0x04,                                 // 0b0 test edx, 0x4000000
    0x74,0x3c,                                                     // 0b6 je 0f4
    0x41,0x81,0xca,0x00,0x40,0x00,0x00,                            // 0b8 or r10d, 0x4000
    0x44,0x89,0x50,0x04,                                           // 0bf mov dword ptr [rax + 0x4], r10d
    0xc7,0x40,0x08,0xfe,0xff,0xff,0xff,                            // 0c3 mov dword ptr [rax + 0x8], 0xfffffffe
    0xc7,0x40,0x0c,0xff,0x00,0x00,0x00,                            // 0ca mov dword ptr [rax + 0xc], 0xff
    0xc7,0x40,0x10,0x01,0x00,0x00,0x00,                            // 0d1 mov dword ptr [rax + 0x10], 0x1
    0xc7,0x40,0x14,0x00,0x00,0x00,0x00,                            // 0d8 mov dword ptr [rax + 0x14], 0x0
    0x41,0x89,0xcb,                                                // 0df mov r11d, ecx
    0x41,0x81,0xe3,0xf4,0xef,0xff,0xff,                            // 0e2 and r11d, 0xffffeff4
    0xf6,0xc1,0x03,                                                // 0e9 test cl, 0x3
    0x74,0x65,                                                     // 0ec je 153
    0x41,0x83,0xcb,0x01,                                           // 0ee or r11d, 0x1
    0xeb,0x5f,                                                     // 0f2 jmp 153
    0x44,0x89,0x50,0x04,                                           // 0f4 mov dword ptr [rax + 0x4], r10d
    0x45,0x0f,0xb6,0xd0,                                           // 0f8 movzx r10d, r8b
    0x4d,0x01,0xca,                                                // 0fc add r10, r9
    0x49,0xc1,0xe2,0x10,                                           // 0ff shl r10, 0x10
    0x49,0xc1,0xea,0x10,                                           // 103 shr r10, 0x10
    0x49,0x81,0xc2,0xff,0x00,0x00,0x00,                            // 107 add r10, 0xff
    0x49,0xbb,0x00,0xff,0xff,0xff,0xff,0xff,0x00,0x00,             // 10e movabs r11, 0xffffffffff00
    0x4d,0x29,0xc3,                                                // 118 sub r11, r8
    0x4d,0x39,0xda,                                                // 11b cmp r10, r11
    0x76,0x03,                                                     // 11e jbe 123
    0x4d,0x89,0xda,                                                // 120 mov r10, r11
    0x49,0xc1,0xea,0x08,                                           // 123 shr r10, 0x8
    0x44,0x89,0x50,0x08,                                           // 127 mov dword ptr [rax + 0x8], r10d
    0x49,0xc1,0xea,0x20,                                           // 12b shr r10, 0x20
    0x41,0x81,0xe2,0xff,0x00,0x00,0x00,                            // 12f and r10d, 0xff
    0x44,0x89,0x50,0x0c,                                           // 136 mov dword ptr [rax + 0xc], r10d
    0x4d,0x89,0xc2,                                                // 13a mov r10, r8
    0x49,0xc1,0xea,0x08,                                           // 13d shr r10, 0x8
    0x44,0x89,0x50,0x10,                                           // 141 mov dword ptr [rax + 0x10], r10d
    0x4d,0x89,0xc2,                                                // 145 mov r10, r8
    0x49,0xc1,0xea,0x28,                                           // 148 shr r10, 0x28
    0x44,0x89,0x50,0x14,                                           // 14c mov dword ptr [rax + 0x14], r10d
    0x41,0x89,0xcb,                                                // 150 mov r11d, ecx
    0x45,0x89,0xda,                                                // 153 mov r10d, r11d
    0x41,0x81,0xe2,0x00,0x40,0x00,0x00,                            // 156 and r10d, 0x4000
    0x41,0xd1,0xe2,                                                // 15d shl r10d
    0x45,0x09,0xd3,                                                // 160 or r11d, r10d
    0x41,0x81,0xe3,0xff,0xff,0x07,0x00,                            // 163 and r11d, 0x7ffff
    0x44,0x89,0x58,0x1c,                                           // 16a mov dword ptr [rax + 0x1c], r11d
    0x41,0xba,0x08,0x00,0x00,0x00,                                 // 16e mov r10d, 0x8
    0x66,0x90,                                                     // 174 nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 176 lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 17a mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 17e ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 17f movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 189 or r10, r11
    0x4c,0x89,0xd0,                                                // 18c mov rax, r10
    0xe9,0x6e,0xfe,0xff,0xff,                                      // 18f jmp 002
};
constexpr uint8_t kDcbStub_cxind[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x81,0xfa,0xff,0x3f,0x00,0x00,                                 // 05f cmp edx, 0x3fff
    0x77,0x99,                                                     // 065 ja 000
    0x85,0xd2,                                                     // 067 test edx, edx
    0x74,0x95,                                                     // 069 je 000
    0x48,0x85,0xf6,                                                // 06b test rsi, rsi
    0x74,0x90,                                                     // 06e je 000
    0x49,0x89,0xf3,                                                // 070 mov r11, rsi
    0x49,0xc1,0xeb,0x28,                                           // 073 shr r11, 0x28
    0x75,0x87,                                                     // 077 jne 000
    0x41,0x89,0xd3,                                                // 079 mov r11d, edx
    0x4e,0x8d,0x1c,0xde,                                           // 07c lea r11, [rsi + 8*r11]
    0x49,0xff,0xcb,                                                // 080 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 083 shr r11, 0x28
    0x0f,0x85,0x73,0xff,0xff,0xff,                                 // 087 jne 000
    0x49,0x83,0xfa,0x05,                                           // 08d cmp r10, 0x5
    0x0f,0x82,0x69,0xff,0xff,0xff,                                 // 091 jb 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 097 mov r11d, 0x1
    0xf0,                                                          // 09d lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 09e xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 0a6 test r11b, r11b
    0x0f,0x84,0x51,0xff,0xff,0xff,                                 // 0a9 je 000
    0xc7,0x00,0x00,0x9f,0x03,0xc0,                                 // 0af mov dword ptr [rax], 0xc0039f00
    0x41,0x89,0xf3,                                                // 0b5 mov r11d, esi
    0x41,0x83,0xe3,0xfc,                                           // 0b8 and r11d, -0x4
    0x44,0x89,0x58,0x04,                                           // 0bc mov dword ptr [rax + 0x4], r11d
    0x49,0x89,0xf3,                                                // 0c0 mov r11, rsi
    0x49,0xc1,0xeb,0x20,                                           // 0c3 shr r11, 0x20
    0x44,0x89,0x58,0x08,                                           // 0c7 mov dword ptr [rax + 0x8], r11d
    0xc7,0x40,0x0c,0x00,0x00,0x00,0x80,                            // 0cb mov dword ptr [rax + 0xc], 0x80000000
    0x89,0x50,0x10,                                                // 0d2 mov dword ptr [rax + 0x10], edx
    0x41,0xba,0x05,0x00,0x00,0x00,                                 // 0d5 mov r10d, 0x5
    0x66,0x90,                                                     // 0db nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 0dd lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 0e1 mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 0e5 ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 0e6 movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 0f0 or r10, r11
    0x4c,0x89,0xd0,                                                // 0f3 mov rax, r10
    0xe9,0x07,0xff,0xff,0xff,                                      // 0f6 jmp 002
};
constexpr uint8_t kDcbStub_shind[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x81,0xfa,0xff,0x3f,0x00,0x00,                                 // 05f cmp edx, 0x3fff
    0x77,0x99,                                                     // 065 ja 000
    0x85,0xd2,                                                     // 067 test edx, edx
    0x74,0x95,                                                     // 069 je 000
    0x48,0x85,0xf6,                                                // 06b test rsi, rsi
    0x74,0x90,                                                     // 06e je 000
    0x49,0x89,0xf3,                                                // 070 mov r11, rsi
    0x49,0xc1,0xeb,0x28,                                           // 073 shr r11, 0x28
    0x75,0x87,                                                     // 077 jne 000
    0x41,0x89,0xd3,                                                // 079 mov r11d, edx
    0x4e,0x8d,0x1c,0xde,                                           // 07c lea r11, [rsi + 8*r11]
    0x49,0xff,0xcb,                                                // 080 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 083 shr r11, 0x28
    0x0f,0x85,0x73,0xff,0xff,0xff,                                 // 087 jne 000
    0x49,0x83,0xfa,0x05,                                           // 08d cmp r10, 0x5
    0x0f,0x82,0x69,0xff,0xff,0xff,                                 // 091 jb 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 097 mov r11d, 0x1
    0xf0,                                                          // 09d lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 09e xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 0a6 test r11b, r11b
    0x0f,0x84,0x51,0xff,0xff,0xff,                                 // 0a9 je 000
    0xc7,0x00,0x00,0x63,0x03,0xc0,                                 // 0af mov dword ptr [rax], 0xc0036300
    0x41,0x89,0xf3,                                                // 0b5 mov r11d, esi
    0x41,0x83,0xe3,0xfc,                                           // 0b8 and r11d, -0x4
    0x44,0x89,0x58,0x04,                                           // 0bc mov dword ptr [rax + 0x4], r11d
    0x49,0x89,0xf3,                                                // 0c0 mov r11, rsi
    0x49,0xc1,0xeb,0x20,                                           // 0c3 shr r11, 0x20
    0x44,0x89,0x58,0x08,                                           // 0c7 mov dword ptr [rax + 0x8], r11d
    0xc7,0x40,0x0c,0x00,0x00,0x00,0x80,                            // 0cb mov dword ptr [rax + 0xc], 0x80000000
    0x89,0x50,0x10,                                                // 0d2 mov dword ptr [rax + 0x10], edx
    0x41,0xba,0x05,0x00,0x00,0x00,                                 // 0d5 mov r10d, 0x5
    0x66,0x90,                                                     // 0db nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 0dd lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 0e1 mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 0e5 ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 0e6 movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 0f0 or r10, r11
    0x4c,0x89,0xd0,                                                // 0f3 mov rax, r10
    0xe9,0x07,0xff,0xff,0xff,                                      // 0f6 jmp 002
};
constexpr uint8_t kDcbStub_ucind[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x81,0xfa,0xff,0x3f,0x00,0x00,                                 // 05f cmp edx, 0x3fff
    0x77,0x99,                                                     // 065 ja 000
    0x85,0xd2,                                                     // 067 test edx, edx
    0x74,0x95,                                                     // 069 je 000
    0x48,0x85,0xf6,                                                // 06b test rsi, rsi
    0x74,0x90,                                                     // 06e je 000
    0x49,0x89,0xf3,                                                // 070 mov r11, rsi
    0x49,0xc1,0xeb,0x28,                                           // 073 shr r11, 0x28
    0x75,0x87,                                                     // 077 jne 000
    0x41,0x89,0xd3,                                                // 079 mov r11d, edx
    0x4e,0x8d,0x1c,0xde,                                           // 07c lea r11, [rsi + 8*r11]
    0x49,0xff,0xcb,                                                // 080 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 083 shr r11, 0x28
    0x0f,0x85,0x73,0xff,0xff,0xff,                                 // 087 jne 000
    0x49,0x83,0xfa,0x05,                                           // 08d cmp r10, 0x5
    0x0f,0x82,0x69,0xff,0xff,0xff,                                 // 091 jb 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 097 mov r11d, 0x1
    0xf0,                                                          // 09d lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 09e xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 0a6 test r11b, r11b
    0x0f,0x84,0x51,0xff,0xff,0xff,                                 // 0a9 je 000
    0xc7,0x00,0x00,0x64,0x03,0xc0,                                 // 0af mov dword ptr [rax], 0xc0036400
    0x41,0x89,0xf3,                                                // 0b5 mov r11d, esi
    0x41,0x83,0xe3,0xfc,                                           // 0b8 and r11d, -0x4
    0x44,0x89,0x58,0x04,                                           // 0bc mov dword ptr [rax + 0x4], r11d
    0x49,0x89,0xf3,                                                // 0c0 mov r11, rsi
    0x49,0xc1,0xeb,0x20,                                           // 0c3 shr r11, 0x20
    0x44,0x89,0x58,0x08,                                           // 0c7 mov dword ptr [rax + 0x8], r11d
    0xc7,0x40,0x0c,0x00,0x00,0x00,0x80,                            // 0cb mov dword ptr [rax + 0xc], 0x80000000
    0x89,0x50,0x10,                                                // 0d2 mov dword ptr [rax + 0x10], edx
    0x41,0xba,0x05,0x00,0x00,0x00,                                 // 0d5 mov r10d, 0x5
    0x66,0x90,                                                     // 0db nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 0dd lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 0e1 mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 0e5 ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 0e6 movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 0f0 or r10, r11
    0x4c,0x89,0xd0,                                                // 0f3 mov rax, r10
    0xe9,0x07,0xff,0xff,0xff,                                      // 0f6 jmp 002
};
constexpr uint8_t kDcbStub_draw[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x49,0x83,0xfa,0x03,                                           // 05f cmp r10, 0x3
    0x72,0x9b,                                                     // 063 jb 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 065 mov r11d, 0x1
    0xf0,                                                          // 06b lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 06c xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 074 test r11b, r11b
    0x74,0x87,                                                     // 077 je 000
    0xc7,0x00,0x00,0x2d,0x01,0xc0,                                 // 079 mov dword ptr [rax], 0xc0012d00
    0x89,0x70,0x04,                                                // 07f mov dword ptr [rax + 0x4], esi
    0x49,0x89,0xd3,                                                // 082 mov r11, rdx
    0x49,0xc1,0xeb,0x20,                                           // 085 shr r11, 0x20
    0x41,0xf6,0xc3,0x01,                                           // 089 test r11b, 0x1
    0x41,0xbb,0x00,0x00,0x00,0x00,                                 // 08d mov r11d, 0x0
    0x75,0x0b,                                                     // 093 jne 0a0
    0x41,0x89,0xd3,                                                // 095 mov r11d, edx
    0x41,0xc1,0xeb,0x03,                                           // 098 shr r11d, 0x3
    0x41,0x83,0xe3,0x20,                                           // 09c and r11d, 0x20
    0x41,0x83,0xcb,0x02,                                           // 0a0 or r11d, 0x2
    0x44,0x89,0x58,0x08,                                           // 0a4 mov dword ptr [rax + 0x8], r11d
    0x41,0xba,0x03,0x00,0x00,0x00,                                 // 0a8 mov r10d, 0x3
    0x66,0x90,                                                     // 0ae nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 0b0 lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 0b4 mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 0b8 ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 0b9 movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 0c3 or r10, r11
    0x4c,0x89,0xd0,                                                // 0c6 mov rax, r10
    0xe9,0x34,0xff,0xff,0xff,                                      // 0c9 jmp 002
};
constexpr uint8_t kDcbStub_nop[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x81,0xfe,0x01,0x40,0x00,0x00,                                 // 05f cmp esi, 0x4001
    0x77,0x99,                                                     // 065 ja 000
    0x83,0xfe,0x02,                                                // 067 cmp esi, 0x2
    0x72,0x94,                                                     // 06a jb 000
    0x41,0x89,0xf3,                                                // 06c mov r11d, esi
    0x4d,0x39,0xd3,                                                // 06f cmp r11, r10
    0x77,0x8c,                                                     // 072 ja 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 074 mov r11d, 0x1
    0xf0,                                                          // 07a lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 07b xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 083 test r11b, r11b
    0x0f,0x84,0x74,0xff,0xff,0xff,                                 // 086 je 000
    0x41,0x89,0xf3,                                                // 08c mov r11d, esi
    0x41,0x83,0xeb,0x02,                                           // 08f sub r11d, 0x2
    0x41,0xc1,0xe3,0x10,                                           // 093 shl r11d, 0x10
    0x41,0x81,0xcb,0x00,0x10,0x00,0xc0,                            // 097 or r11d, 0xc0001000
    0x44,0x89,0x18,                                                // 09e mov dword ptr [rax], r11d
    0x41,0xba,0x01,0x00,0x00,0x00,                                 // 0a1 mov r10d, 0x1
    0x41,0x39,0xf2,                                                // 0a7 cmp r10d, esi
    0x73,0x0d,                                                     // 0aa jae 0b9
    0x42,0xc7,0x04,0x90,0x00,0x00,0x00,0x00,                       // 0ac mov dword ptr [rax + 4*r10], 0x0
    0x41,0xff,0xc2,                                                // 0b4 inc r10d
    0xeb,0xee,                                                     // 0b7 jmp 0a7
    0x41,0x89,0xf2,                                                // 0b9 mov r10d, esi
    0x66,0x90,                                                     // 0bc nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 0be lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 0c2 mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 0c6 ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 0c7 movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 0d1 or r10, r11
    0x4c,0x89,0xd0,                                                // 0d4 mov rax, r10
    0xe9,0x26,0xff,0xff,0xff,                                      // 0d7 jmp 002
};
constexpr uint8_t kDcbStub_krz[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x48,0x8b,0x47,0x10,                                           // 013 mov rax, qword ptr [rdi + 0x10]
    0x4c,0x8b,0x57,0x18,                                           // 017 mov r10, qword ptr [rdi + 0x18]
    0x4c,0x8b,0x1f,                                                // 01b mov r11, qword ptr [rdi]
    0x4d,0x85,0xdb,                                                // 01e test r11, r11
    0x74,0xdd,                                                     // 021 je 000
    0x4c,0x39,0xd8,                                                // 023 cmp rax, r11
    0x72,0xd8,                                                     // 026 jb 000
    0x49,0x09,0xc3,                                                // 028 or r11, rax
    0x4d,0x09,0xd3,                                                // 02b or r11, r10
    0x4c,0x0b,0x5f,0x08,                                           // 02e or r11, qword ptr [rdi + 0x8]
    0x41,0xf6,0xc3,0x03,                                           // 032 test r11b, 0x3
    0x75,0xc8,                                                     // 036 jne 000
    0x49,0x39,0xc2,                                                // 038 cmp r10, rax
    0x72,0xc3,                                                     // 03b jb 000
    0x4c,0x8b,0x5f,0x08,                                           // 03d mov r11, qword ptr [rdi + 0x8]
    0x4d,0x39,0xd3,                                                // 041 cmp r11, r10
    0x72,0xba,                                                     // 044 jb 000
    0x49,0xff,0xcb,                                                // 046 dec r11
    0x49,0xc1,0xeb,0x28,                                           // 049 shr r11, 0x28
    0x75,0xb1,                                                     // 04d jne 000
    0x49,0x29,0xc2,                                                // 04f sub r10, rax
    0x49,0xc1,0xea,0x02,                                           // 052 shr r10, 0x2
    0x44,0x8b,0x5f,0x30,                                           // 056 mov r11d, dword ptr [rdi + 0x30]
    0x4d,0x29,0xda,                                                // 05a sub r10, r11
    0x76,0xa1,                                                     // 05d jbe 000
    0x49,0x83,0xfa,0x03,                                           // 05f cmp r10, 0x3
    0x72,0x9b,                                                     // 063 jb 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 065 mov r11d, 0x1
    0xf0,                                                          // 06b lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 06c xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 074 test r11b, r11b
    0x74,0x87,                                                     // 077 je 000
    0xc7,0x00,0x00,0x7a,0x01,0xc0,                                 // 079 mov dword ptr [rax], 0xc0017a00
    0xc7,0x40,0x04,0x43,0x02,0x00,0x20,                            // 07f mov dword ptr [rax + 0x4], 0x20000243
    0x41,0x89,0xf3,                                                // 086 mov r11d, esi
    0x41,0x83,0xe3,0x03,                                           // 089 and r11d, 0x3
    0x41,0x81,0xcb,0x00,0x04,0x00,0x00,                            // 08d or r11d, 0x400
    0x41,0x89,0xd2,                                                // 094 mov r10d, edx
    0x41,0x83,0xe2,0x03,                                           // 097 and r10d, 0x3
    0x41,0xc1,0xe2,0x06,                                           // 09b shl r10d, 0x6
    0x45,0x09,0xd3,                                                // 09f or r11d, r10d
    0x41,0x89,0xca,                                                // 0a2 mov r10d, ecx
    0x41,0x83,0xe2,0x01,                                           // 0a5 and r10d, 0x1
    0x41,0xc1,0xe2,0x0e,                                           // 0a9 shl r10d, 0xe
    0x45,0x09,0xd3,                                                // 0ad or r11d, r10d
    0x44,0x89,0x58,0x08,                                           // 0b0 mov dword ptr [rax + 0x8], r11d
    0x41,0xba,0x03,0x00,0x00,0x00,                                 // 0b4 mov r10d, 0x3
    0x66,0x90,                                                     // 0ba nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4e,0x8d,0x1c,0x90,                                           // 0bc lea r11, [rax + 4*r10]
    0x4c,0x89,0x5f,0x10,                                           // 0c0 mov qword ptr [rdi + 0x10], r11
    0xc3,                                                          // 0c4 ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 0c5 movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 0cf or r10, r11
    0x4c,0x89,0xd0,                                                // 0d2 mov rax, r10
    0xe9,0x28,0xff,0xff,0xff,                                      // 0d5 jmp 002
};
// Gen5::AgcGetDataPacketPayloadAddress: no CommandBuffer prologue, rdi is the output cell. Before the served point r11 = the
// value (NULL, cmd+4, cmd+8), r10 = its code (1, 4, 8); mode 1 stores r11 at [rdi], mode 2 stores nothing and hands the code.
constexpr uint8_t kDcbStub_pay[]={
    0x31,0xc0,                                                     // 000 xor eax, eax
    0xe9,0x00,0x00,0x00,0x00,                                      // 002 jmp rel32: the HLE slot, filled at install
    0xcc,                                                          // 007 int3
    0x48,0x85,0xff,                                                // 008 test rdi, rdi
    0x74,0xf3,                                                     // 00b je 000
    0x40,0xf6,0xc7,0x07,                                           // 00d test dil, 0x7
    0x75,0xed,                                                     // 011 jne 000
    0x49,0x89,0xfb,                                                // 013 mov r11, rdi
    0x49,0xc1,0xeb,0x28,                                           // 016 shr r11, 0x28
    0x75,0xe4,                                                     // 01a jne 000
    0x48,0x85,0xf6,                                                // 01c test rsi, rsi
    0x74,0xdf,                                                     // 01f je 000
    0x40,0xf6,0xc6,0x03,                                           // 021 test sil, 0x3
    0x75,0xd9,                                                     // 025 jne 000
    0x49,0x89,0xf3,                                                // 027 mov r11, rsi
    0x49,0xc1,0xeb,0x28,                                           // 02a shr r11, 0x28
    0x75,0xd0,                                                     // 02e jne 000
    0x4c,0x8d,0x5e,0x08,                                           // 030 lea r11, [rsi + 0x8]
    0x49,0xc1,0xeb,0x28,                                           // 034 shr r11, 0x28
    0x75,0xc6,                                                     // 038 jne 000
    0x41,0xbb,0x01,0x00,0x00,0x00,                                 // 03a mov r11d, 0x1
    0xf0,                                                          // 040 lock
    0x44,0x0f,0xc1,0x1d,0x00,0x00,0x00,0x00,                       // 041 xadd dword ptr [rip], r11d (disp32: this type's audit counter, filled at install)
    0x45,0x84,0xdb,                                                // 049 test r11b, r11b
    0x74,0xb2,                                                     // 04c je 000
    0x4c,0x8d,0x5e,0x08,                                           // 04e lea r11, [rsi + 0x8]
    0x41,0xba,0x08,0x00,0x00,0x00,                                 // 052 mov r10d, 0x8
    0x85,0xd2,                                                     // 058 test edx, edx
    0x75,0x28,                                                     // 05a jne 084
    0x44,0x8b,0x16,                                                // 05c mov r10d, dword ptr [rsi]
    0x41,0x81,0xe2,0x00,0x00,0xff,0x3f,                            // 05f and r10d, 0x3fff0000
    0x41,0x81,0xfa,0x00,0x00,0xff,0x3f,                            // 066 cmp r10d, 0x3fff0000
    0x74,0x0c,                                                     // 06d je 07b
    0x4c,0x8d,0x5e,0x04,                                           // 06f lea r11, [rsi + 0x4]
    0x41,0xba,0x04,0x00,0x00,0x00,                                 // 073 mov r10d, 0x4
    0xeb,0x09,                                                     // 079 jmp 084
    0x45,0x31,0xdb,                                                // 07b xor r11d, r11d
    0x41,0xba,0x01,0x00,0x00,0x00,                                 // 07e mov r10d, 0x1
    0x66,0x90,                                                     // 084 nop (patched at install: eb 09 in mode 2, jmp m2)
    0x4c,0x89,0x1f,                                                // 086 mov qword ptr [rdi], r11
    0x31,0xc0,                                                     // 089 xor eax, eax
    0x0f,0x1f,0x00,                                                // 08b nop dword ptr [rax]
    0xc3,                                                          // 08e ret
    0x49,0xbb,0x00,0x00,0x00,0x00,0x32,0x42,0x43,0x44,             // 08f movabs r11, 0x4443423200000000
    0x4d,0x09,0xda,                                                // 099 or r10, r11
    0x4c,0x89,0xd0,                                                // 09c mov rax, r10
    0xe9,0x5e,0xff,0xff,0xff,                                      // 09f jmp 002
};
// counter_next: end of the stub's lock xadd [rip+disp32] (disp32 in the 4 bytes before it).
// cell: the stub writes one pointer at [rdi] instead of a packet at a CommandBuffer cursor (no prologue).
struct DcbStubType { const char* dbg_name; const char* tag; const uint8_t* bytes; uint64_t size; uint64_t counter_next; bool cell=false; };
constexpr DcbStubType kDcbStubTypes[]={{"Gen5::AgcDcbPopMarker","pop",kDcbStub_pop,sizeof(kDcbStub_pop),0x74},
                                       {"Gen5::AgcDcbEventWrite","event",kDcbStub_event,sizeof(kDcbStub_event),0x8b},
                                       {"Gen5::AgcDcbWaitRegMem","wait",kDcbStub_wait,sizeof(kDcbStub_wait),0xb0},
                                       {"Gen5::AgcDcbWriteData","data",kDcbStub_data,sizeof(kDcbStub_data),0x8d},
                                       {"Gen5::AgcCbSetShRegisterRangeDirect","shrange",kDcbStub_shrange,sizeof(kDcbStub_shrange),0x8b},
                                       {"Gen5::AgcDcbAcquireMem","acq",kDcbStub_acq,sizeof(kDcbStub_acq),0x74},
                                       {"Gen5::AgcDcbSetCxRegistersIndirect","cxind",kDcbStub_cxind,sizeof(kDcbStub_cxind),0xa6},
                                       {"Gen5::AgcDcbSetShRegistersIndirect","shind",kDcbStub_shind,sizeof(kDcbStub_shind),0xa6},
                                       {"Gen5::AgcDcbSetUcRegistersIndirect","ucind",kDcbStub_ucind,sizeof(kDcbStub_ucind),0xa6}, // R=0: not installed in trinity mode
                                       {"Gen5::AgcDcbDrawIndexAuto","draw",kDcbStub_draw,sizeof(kDcbStub_draw),0x74},
                                       {"Gen5::AgcCbNop","nop",kDcbStub_nop,sizeof(kDcbStub_nop),0x83},
                                       {"Gen5::AgcDcbSetIndexSize_0600","krz",kDcbStub_krz,sizeof(kDcbStub_krz),0x74},
                                       {"Gen5::AgcGetDataPacketPayloadAddress","pay",kDcbStub_pay,sizeof(kDcbStub_pay),0x49,true}};
constexpr uint64_t DcbStubCount=std::size(kDcbStubTypes),DcbStubStride=0x290,DcbStubReserve=DcbStubCount*DcbStubStride+64; // +64: 4-byte audit counters, ThunkSlot-aligned
constexpr uint64_t DcbStubOffset=AgcStubOffset-DcbStubReserve,DcbStubCounters=DcbStubOffset+DcbStubCount*DcbStubStride;
constexpr uint64_t DcbStubJump=2,DcbStubEntry=8,DcbStubPrologue=0x5f,DcbStubServed=32,DcbStubMagic=0x44434232; // served: size-32
constexpr bool DcbStubShape(const DcbStubType& t) {
 const auto* b=t.bytes;
 for(uint64_t i=0;i<(t.cell ? DcbStubEntry : DcbStubPrologue);++i) if(b[i]!=kDcbStub_pop[i]) return false; // HEAD and PROLOGUE: one byte string
 const auto s=t.size-DcbStubServed,c=t.counter_next;
 return t.size+30<=DcbStubStride && b[DcbStubJump]==0xe9 && b[DcbStubEntry-1]==0xcc && (t.cell || (b[DcbStubPrologue-2]==0x76 && b[DcbStubPrologue-1]==uint8_t(-int(DcbStubPrologue)))) &&
        b[c-9]==0xf0 && b[c-8]==0x44 && b[c-7]==0x0f && b[c-6]==0xc1 && b[c-5]==0x1d && b[c]==0x45 && b[c+1]==0x84 && b[c+2]==0xdb &&
        b[s]==0x66 && b[s+1]==0x90 && b[s+10]==0xc3 && b[s+11]==0x49 && b[s+12]==0xbb && b[s+17]==0x32 && b[s+18]==0x42 && b[s+19]==0x43 && b[s+20]==0x44 &&
        b[s+27]==0xe9 && int32_t(uint32_t(b[s+28])|uint32_t(b[s+29])<<8|uint32_t(b[s+30])<<16|uint32_t(b[s+31])<<24)==int32_t(DcbStubJump)-int32_t(t.size);
}
constexpr bool DcbStubHas(const DcbStubType& t,uint32_t value) {
 for(uint64_t i=0;i+4<=t.size;++i) if((uint32_t(t.bytes[i])|uint32_t(t.bytes[i+1])<<8|uint32_t(t.bytes[i+2])<<16|uint32_t(t.bytes[i+3])<<24)==value) return true;
 return false;
}
static_assert(DcbStubShape(kDcbStubTypes[0]) && DcbStubShape(kDcbStubTypes[1]) && DcbStubShape(kDcbStubTypes[2]) && DcbStubShape(kDcbStubTypes[3]) && DcbStubShape(kDcbStubTypes[4]) && DcbStubShape(kDcbStubTypes[5]));
static_assert(DcbStubShape(kDcbStubTypes[6]) && DcbStubShape(kDcbStubTypes[7]) && DcbStubShape(kDcbStubTypes[8]) && DcbStubShape(kDcbStubTypes[9]) && DcbStubShape(kDcbStubTypes[10]) && DcbStubShape(kDcbStubTypes[11]));
static_assert(DcbStubOffset%ThunkSlot==0 && DcbStubCounters+4*DcbStubCount<=AgcStubOffset && (uint64_t(DcbStubMagic)<<32)>Common::GuestMemory::Domain);
namespace Pm4=Libs::Graphics::Pm4; // KYTY_PM4 names Pm4::
// Packet words the stubs store, against graphics/guest_gpu/pm4.h; the wait tags are libs/agc.cpp AGC_WAIT_USER_DATA_*_TAG.
static_assert(DcbStubHas(kDcbStubTypes[0],KYTY_PM4(2,Pm4::IT_NOP,Pm4::R_POP_MARKER)) && DcbStubHas(kDcbStubTypes[1],KYTY_PM4(2,Pm4::IT_EVENT_WRITE,0u)));
static_assert(DcbStubHas(kDcbStubTypes[2],KYTY_PM4(4,Pm4::IT_SET_UCONFIG_REG,1u)) && DcbStubHas(kDcbStubTypes[2],Pm4::SQ_THREAD_TRACE_USERDATA_2) && DcbStubHas(kDcbStubTypes[2],KYTY_PM4(7,Pm4::IT_WAIT_REG_MEM,0u)) &&
              DcbStubHas(kDcbStubTypes[2],KYTY_PM4(9,Pm4::IT_WAIT_REG_MEM_64,0u)) && DcbStubHas(kDcbStubTypes[2],KYTY_PM4(3,Pm4::IT_SET_UCONFIG_REG,1u)) &&
              DcbStubHas(kDcbStubTypes[2],0xc8010000u) && DcbStubHas(kDcbStubTypes[2],0xc8020000u) && DcbStubHas(kDcbStubTypes[2],0xc8000000u));
static_assert(KYTY_PM4(2,Pm4::IT_WRITE_DATA,0u)==0xc0003700u && DcbStubHas(kDcbStubTypes[3],0xc0003700u) && KYTY_PM4(2,Pm4::IT_SET_SH_REG,0u)==0xc0007600u && DcbStubHas(kDcbStubTypes[4],0xc0007600u));
static_assert(DcbStubHas(kDcbStubTypes[5],KYTY_PM4(8,Pm4::IT_ACQUIRE_MEM,0u)));
static_assert(DcbStubHas(kDcbStubTypes[6],KYTY_PM4(5,Pm4::IT_SET_CONTEXT_REG_INDIRECT,0u)) && DcbStubHas(kDcbStubTypes[7],KYTY_PM4(5,Pm4::IT_SET_SH_REG_INDIRECT,0u)) &&
              DcbStubHas(kDcbStubTypes[8],KYTY_PM4(5,Pm4::IT_SET_UCONFIG_REG_INDIRECT,0u)) && DcbStubHas(kDcbStubTypes[6],0x80000000u) && DcbStubHas(kDcbStubTypes[7],0x80000000u) && DcbStubHas(kDcbStubTypes[8],0x80000000u));
static_assert(DcbStubHas(kDcbStubTypes[9],KYTY_PM4(3,Pm4::IT_DRAW_INDEX_AUTO,0u)) && DcbStubHas(kDcbStubTypes[10],KYTY_PM4(2,Pm4::IT_NOP,Pm4::R_ZERO)) &&
              DcbStubHas(kDcbStubTypes[11],0xc0017a00u) && DcbStubHas(kDcbStubTypes[11],0x20000243u));
static_assert(DcbStubShape(kDcbStubTypes[12]) && kDcbStubTypes[12].cell && DcbStubHas(kDcbStubTypes[12],0x3fff0000u)); // libs/agc.cpp AgcGetDataPacketPayloadAddress mask
std::atomic<uint64_t> agc_dcb_slots[DcbStubCount]{}; // the HLE slot each installed stub falls back to; 0 until installed
std::atomic<uint64_t> dcb_stub_compared[DcbStubCount]{},dcb_stub_mismatched[DcbStubCount]{}; // DCB stub mode 2: DcbStubProbe, printed by no report
uint64_t ImportSlotBytes() { return agc_dcb_stub_mode ? DcbStubOffset : agc_stub_mode ? AgcStubOffset : ThunkPageSize; } // import slots stop below the stubs
uint64_t ImportEntry(uint64_t thunk_page,uint64_t slot) {
 for(size_t t=0;slot && t<std::size(kAgcStubTypes);++t) if(slot==agc_stub_slots[t].load(std::memory_order_acquire)) return thunk_page+AgcStubOffset+t*AgcStubStride;
 for(size_t t=0;slot && t<DcbStubCount;++t) if(slot==agc_dcb_slots[t].load(std::memory_order_acquire)) return thunk_page+DcbStubOffset+t*DcbStubStride+DcbStubEntry;
 return slot;
}
// The installed stub whose bytes hold this guest address, or -1. Lock-free: QueryGuestExecutableRange and FaultHandler.
int AgcStubAt(uint64_t thunk_page,uint64_t address) {
 const uint64_t offset=address-thunk_page-AgcStubOffset;
 return agc_stub_mode && thunk_page && offset<3*AgcStubStride && offset%AgcStubStride<sizeof(kAgcStubBytes) && agc_stub_slots[offset/AgcStubStride].load(std::memory_order_acquire) ? int(offset/AgcStubStride) : -1;
}
// The same for the DCB stubs (kDcbStubTypes index).
int DcbStubAt(uint64_t thunk_page,uint64_t address) {
 const uint64_t offset=address-thunk_page-DcbStubOffset,t=offset/DcbStubStride;
 return agc_dcb_stub_mode && thunk_page && t<DcbStubCount && offset%DcbStubStride<kDcbStubTypes[t].size && agc_dcb_slots[t].load(std::memory_order_acquire) ? int(t) : -1;
}

enum class ImportKind { Hle, Unresolved };


// Import::name and dbg_name compared with a char array (the ~390 literals of HandleSyscall) are tested size first, inlined
// at each site, so the literal length folds at compile time instead of a strlen per comparison. Equality is unchanged.
constexpr bool hle_name_fast_on=true;
[[gnu::noinline]] inline bool HleNameEqualStd(const std::string& a,const char* b) { return a==b; }
// The dispatch of HandleSyscall tests identifiers resolved once per
// import at load (AddImportThunk) instead of strings (dispatch by id, as in the Metaspero fork by Shafil Alam, GPL-2.0).
// - Name and NID get a key: size, first 8 and last 8 bytes. A test against a char array compares the key, the literal's
//   key folded at compile time; head and tail cover every byte up to 16, past it the bytes between are compared too, so
//   equality is exact.
// - The name-only lookups of every dispatch (semaphore and event flag operations, plugin binding, runtime service) are
//   resolved once: pure functions of the import's name, NID and signature.
constexpr bool hle_dispatch_id_on=true;
struct HleNameKey { uint64_t size=UINT64_MAX,head=0,tail=0; }; // size UINT64_MAX: no key
__attribute__((always_inline)) inline HleNameKey HleNameKeyOf(const char* p,size_t n) {
	HleNameKey k;
	k.size=n;
	const size_t m=n<8 ? n : 8;
	__builtin_memcpy(&k.head,p,m);
	__builtin_memcpy(&k.tail,p+(n-m),m);
	return k;
}
struct HleNameGuest : std::string {
	using std::string::string;
	HleNameGuest() = default;
	HleNameGuest(const std::string& s) : std::string(s) {}
	HleNameGuest(std::string&& s) : std::string(std::move(s)) {}
	// Any assignment but a copy of another HleNameGuest drops the key, so a key never describes other bytes.
	template<class T> requires (!std::is_same_v<std::remove_cvref_t<T>,HleNameGuest>) HleNameGuest& operator=(T&& v) { std::string::operator=(std::forward<T>(v)); key_guest={}; return *this; }
	HleNameKey key_guest; // Set by AddImportThunk after the last assignment
	void SetKey() { key_guest=HleNameKeyOf(data(),size()); }
	// Hidden friends (ADL only, no namespace-scope operator hidden): an exact match on both arguments, preferred over std's
	// operator== (derived-to-base on the left), with no call site changes.
	template<size_t N> friend __attribute__((always_inline)) bool operator==(const HleNameGuest& a,const char (&b)[N]) {
		if(const auto& key=a.key_guest;key.size!=UINT64_MAX) {
			const size_t n=__builtin_strlen(b); // a constant for a literal, and so is its key
			const auto literal=HleNameKeyOf(b,n);
			return key.size==n && key.tail==literal.tail && key.head==literal.head && (n<=16 || __builtin_memcmp(a.data(),b,n)==0);
		}
		if(!hle_name_fast_on) return HleNameEqualStd(a,b);
		const size_t n=__builtin_strlen(b); // a constant for a literal; exact for any other char array
		return a.size()==n && __builtin_memcmp(a.data(),b,n)==0;
	}
	template<size_t N> friend __attribute__((always_inline)) bool operator!=(const HleNameGuest& a,const char (&b)[N]) { return !(a==b); }
};

struct Import {
	ImportKind  kind = ImportKind::Hle;
	const HleSignature* signature = nullptr;
	uint64_t    host_function = 0, adapter = 0, calls = 0;
	HleNameGuest name, dbg_name;
	bool        admitted_guest = false; // hle_table_on: DescribeHle admission of the fields above, set once by AddImportThunk
	uint8_t     thread_model_kind = 0; // Thread model: ThreadModelKind of an admitted import, set once by AddImportThunk
	// The name-only lookups of the dispatch, resolved once by AddImportThunk when id_resolved is set
	bool        id_resolved = false;
	uint8_t     sema_op = 0, event_flag_op = 0; // SemaOp, EventFlagOp (declared after this struct)
#if defined(KYTY_FEX_GUEST)
	const PluginHleBinding* plugin_guest = nullptr;
#endif
#if defined(KYTY_FEX_GUEST)
	RuntimeService runtime_guest = RuntimeService::None;
#endif
};

struct GuestRange {
	uint64_t    base = 0, size = 0, translations = 0, first_block = 0;
	std::string module;
	bool live = true;
};

// Immutable structural lists only; pointees and owner-local statistics remain in their State.
struct State;
struct TableReadView {
 const State* owner=nullptr;
 uint64_t generation=0;
 std::vector<Import*> imports;
 std::vector<GuestRange*> ranges;
};
static_assert(std::atomic<const TableReadView*>::is_always_lock_free);

#if defined(KYTY_FEX_GUEST)
constexpr int kRendezvousSignal=SIGUSR2;
constexpr uint64_t kRendezvousClaim=uint64_t{1}<<63;
enum class RendezvousPhase : uint64_t { Parked, Native, Guest, Finished };
struct RendezvousParticipant {
 std::atomic<uint64_t> available{0},phase{uint64_t(RendezvousPhase::Parked)},request{0},request_incarnation{0},ack{0},release{0},departed{0},deliveries{0};
 std::atomic<uint64_t> code_sample_request{0};
 std::atomic<uint64_t> pending_exception_mask{0};
 std::atomic<uint64_t> umtx_wait_guest{0}; // guest word of this thread's UMTX wait, so a raiser can interrupt it; 0 outside
 std::atomic<const char*> active_hle_name{nullptr};
 std::atomic<uint64_t> active_hle_seq{0};
 const char* released_hle_name=nullptr; // Shared E writes, exclusive E reads. Diagnostic only.
 uint64_t parked_code_guest=0,parked_code_size=0; // Signal publishes these before ack for the requested generation.
 std::atomic<uint64_t> wait_release_hle{0},sema_release_hle{0};
 std::atomic<uint64_t> scope_wait_far{0}; // guest address while the fault handler waits for a GPU scope (diagnostic)
 bool native_wait_release=false; // Kind of wait_release_hle, published and cleared under E.
 uint64_t sema_release_token=0,sema_release_ticket=0;
 uint64_t token=0,incarnation=0;
 pthread_t native=nullptr;
 FEXCore::Context::Context* context=nullptr;
 FEXCore::Core::InternalThreadState* thread=nullptr;
};
struct RendezvousExclusive {
 struct Member { std::shared_ptr<RendezvousParticipant> participant; uint64_t token,incarnation; };
 std::vector<Member> members;
 uint64_t generation=0,previous_phase=uint64_t(RendezvousPhase::Parked);
 int saved_errno=errno;
 int release_timeout_exit=10;
 bool held=false,acquired=false,neutral_release=false,retained_init=false,retained_complete=false,retained_runtime=false;
 bool pauses_wait_word_polls=false;
 uint64_t retained_module=0,retained_token=0,retained_incarnation=0;
 void* retained_state=nullptr;
 void* retained_frame=nullptr;
 pthread_t retained_native=nullptr;
 unsigned retained_depth=0;
 std::array<unsigned,5> retained_calls{};
 uint64_t retained_cxa_limit=0;
 const Program* retained_program=nullptr;
 std::array<uint64_t,4> retained_pthread_cells{};
 std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max();
 RendezvousPhase release_phase=RendezvousPhase::Guest;
 // E writer census: class and hold start of a successful Acquire (0 when the census is off).
 unsigned census_kind=0;
 int64_t census_since=0;
 inline static uint64_t next_generation=0;
 const char* Acquire(bool neutral_cp=false,std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max(),bool sample_active_code=false,bool loader_install=false);
 const char* BeginRetainedInit(uint64_t module,bool runtime_module=false);
 const char* ReacquireRetainedInit();
 void CompleteRetainedInit();
 void Release();
 ~RendezvousExclusive();
 RendezvousExclusive()=default;
 RendezvousExclusive(const RendezvousExclusive&)=delete;
 RendezvousExclusive& operator=(const RendezvousExclusive&)=delete;
};
thread_local RendezvousExclusive* runtime_module_staging=nullptr;
static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
thread_local RendezvousParticipant* rendezvous_current=nullptr;
std::atomic<uint64_t> rendezvous_incarnation{0};
#endif

#if defined(KYTY_FEX_GUEST)
#define KYTY_IME_KEYBOARD_BRIDGE 1
struct KeyboardRegistration {
 State* owner=nullptr;
 std::shared_ptr<RendezvousParticipant> participant;
 uint64_t token=0,incarnation=0,fs=0,handler=0,arg=0;
 int32_t user=0;
 DeferredContext retention{};
 ~KeyboardRegistration() noexcept;
};
struct KeyboardDispatch {
 std::shared_ptr<KeyboardRegistration> registration;
 const char* error=nullptr;
 bool callback_started=false;
};
#endif

// Each thread-model guest pthread owns an engine state, Context, compiler/cache and fault attribution.
std::atomic<bool> prechild_history{false}; // Process-monotone: any guest Run/compile or secondary-context attempt closes admission.
thread_local bool prechild_load_active=false;
struct State {
 bool initialized=false;
#if defined(KYTY_FEX_GUEST)
 std::shared_ptr<RendezvousParticipant> rendezvous_guest;
#endif
#if defined(KYTY_FEX_GUEST) && !defined(KYTY_FEX_GUEST)
 // Per-State table of kernel-sema; process-registry replaces it by the process registry (guestKernelSema.inc.h), never a per-context copy.
 std::array<Libs::LibKernel::Memory::KernelSemaObject,64> kernel_semas {};
 size_t kernel_sema_count=0;
#endif
	Options                                     options;
 std::atomic<bool> exec_query_refused{false}; // Monotone for this fresh Context; clones keep their own default.
	fextl::unique_ptr<FEXCore::Context::Context> ctx;
 std::unique_ptr<FEXCore::SignalDelegator> signals;
	FEXCore::Core::InternalThreadState*         thread = nullptr;
	std::array<FEXCore::Core::CPUState::gdt_segment, 32> gdt {};
	void*                                       call_ret = nullptr;
	uint64_t                                    thunk_page = 0, done = 0, error_trap = 0;
 uint64_t heap_trace_mapping=0; // Principal-owned, initialized before guest execution, immutable until process teardown.
	std::deque<Import>                          imports; // stable references: HLE calls may load modules (new thunks)
	std::unordered_map<std::string, size_t>     import_index;
	std::deque<GuestRange>                      ranges;
 std::atomic<const TableReadView*> table_view{nullptr};
 std::vector<std::unique_ptr<TableReadView>> table_views; // Retained until this State dies.
 bool tables_dirty=true;
	StopPolicy                                  policy = nullptr;
	ResultPolicy                                result_policy = nullptr;
	std::string                                 stop_reason;
#if defined(KYTY_FEX_GUEST)
 std::atomic<uint64_t> vm_generation_guest{0};
 uint64_t creation_generation=0;
#endif
#if defined(KYTY_FEX_GUEST)
 uint64_t active_fiber_guest=0;
 std::array<uint64_t,10> fiber_thread_context {};
 uint64_t fiber_thread_fp=0; // MXCSR control bits and x87 FCW of the thread continuation
#endif
	bool                                        running = false;
 bool child=false;
#if defined(KYTY_FEX_GUEST)
 std::vector<Libs::LibKernel::Memory::FiberProtectedRange> tls_ranges;
#if defined(KYTY_FEX_GUEST)
 // Keep the address after release so inventory can distinguish a freed TCB from a missing record.
 Libs::LibKernel::Memory::FiberProtectedRange tcb_allocation {};
#endif
 std::array<uint64_t,4> wait_handles {};
 std::array<uint64_t,4> suspended_wait_handles {};
#endif
#if defined(KYTY_FEX_GUEST)
 uint64_t localtime_mapping=0; // Owned by this guest engine State, never by host TLS.
#endif
#if defined(KYTY_FEX_GUEST)
 uint64_t errno_mapping=0;
 uint64_t boot_env_mapping=0,boot_env_used=0;
 struct BootEnvValue { std::string value; uint64_t guest; };
 std::unordered_map<std::string,BootEnvValue> boot_env_values;
#endif
#if defined(KYTY_FEX_GUEST)
 std::atomic<uint64_t> agc_defaults_mapping{0};
 std::atomic<uint64_t> agc_internal_defaults_mapping{0};
#endif
#if defined(KYTY_FEX_GUEST)
 std::array<std::atomic<uint64_t>,31> guest_exception_handlers{};
 bool delivering_exception=false;
 std::atomic<uint64_t> scripting_get_mem_guest{0};
 uint64_t scripting_get_mem_target=0;
#endif
 uint64_t thread_dtors=0;
#if defined(KYTY_FEX_GUEST)
 bool exit_requested=false; uint64_t exit_result=0;
#endif
	pthread_t                                   guest_thread = nullptr;
#if defined(KYTY_FEX_GUEST)
 struct AtexitEntry { uint64_t callback=0; DeferredContext context; bool internal=false; };
 std::array<AtexitEntry,64> atexit_callbacks {};
 size_t atexit_count=0;
#endif
#if defined(KYTY_IME_KEYBOARD_BRIDGE)
 std::shared_ptr<KeyboardRegistration> ime_keyboard;
 KeyboardDispatch* ime_dispatch=nullptr;
#endif
	unsigned call_depth = 0, deferred_mutant = 0;
	uint64_t deferred_pending = 0, deferred_attempted = 0, deferred_completed = 0;
	uint64_t                                    hle_calls = 0, completed_hle_calls = 0, translations = 0;
	std::vector<size_t>                         first_calls; // import indices in first-call order
};
#if defined(KYTY_FEX_GUEST)
thread_local State* g=nullptr;
// FEX keeps the guest SSE rounding mode and FTZ in the host FPCR: LDMXCSR sets them, nothing refills them from mxcsr,
// and neither the dispatcher nor the syscall path restores the native ones. Host code runs with the native FPCR.
uint64_t ReadFpcr() { uint64_t v=0; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
void WriteFpcr(uint64_t v) { __asm__ volatile("msr fpcr, %0" :: "r"(v)); }
uint64_t GuestFpcr(uint64_t fpcr,uint32_t mxcsr) { const uint64_t rc=(mxcsr>>13)&3; return (fpcr&~(uint64_t(7)<<22))|(((rc&1)<<1)|(rc>>1))<<22|uint64_t((mxcsr>>15)&1)<<24; }
thread_local uint64_t native_fpcr=0; // FPCR of the host code that entered the guest on this thread
struct GuestFpcrScope { // around ExecuteThread
 uint64_t saved=ReadFpcr(),outer=native_fpcr;
 explicit GuestFpcrScope(uint32_t mxcsr) { native_fpcr=saved; WriteFpcr(GuestFpcr(saved,mxcsr)); }
 ~GuestFpcrScope() { WriteFpcr(saved); native_fpcr=outer; }
};
struct HostFpcrScope { // around HLE host code
 const uint32_t& mxcsr;
 explicit HostFpcrScope(const uint32_t& guest_mxcsr) : mxcsr(guest_mxcsr) { WriteFpcr(native_fpcr); }
 ~HostFpcrScope() { WriteFpcr(GuestFpcr(ReadFpcr(),mxcsr)); }
};
#include "guestLockOrder.inc.h"
std::mutex jit_lifecycle_mutex;
RegistryMutex child_registry_mutex;
#if defined(KYTY_FEX_GUEST)
inline bool X86HleLean(unsigned bit); // defined in hleCost.inc.h
struct AgcGrowthClaim {
 using Request=Libs::Graphics::Agc::GuestCommandBufferGrowth;
 static constexpr uint64_t HeaderBytes=56;
 Request request{};
 uint64_t generation=0;
 std::vector<Libs::LibKernel::Memory::DirectSpan> direct;
 static inline std::vector<const AgcGrowthClaim*> active;

 // Call under the registry and memory guards, held through any publication.
 static const char* Check(uint64_t address,uint64_t size,const Request* owner=nullptr) {
  namespace M=Libs::LibKernel::Memory;
  if(active.empty() || !Common::GuestMemory::Valid(address,size)) return nullptr;
  std::optional<std::vector<M::DirectSpan>> spans;
  for(const auto* claim:active) {
   if(&claim->request==owner) continue;
   const uint64_t header=claim->request.buffer;
   if(address<header+HeaderBytes && header<address+size) return "AGC_GUEST_GROW_BUSY";
   if(!claim->direct.empty()) {
    if(!spans && !M::DirectSpans(address,size,spans.emplace())) return "AGC_GUEST_GROW_ALIAS_UNPROVEN";
    for(const auto& a:*spans) for(const auto& b:claim->direct) {
     if(a.offset<b.offset+b.size && b.offset<a.offset+a.size) return "AGC_GUEST_GROW_BUSY";
    }
   }
   if(!M::VmRangeUnchanged(claim->generation,header,HeaderBytes)) {
    const M::FiberProtectedRange current{header,HeaderBytes,"agc_growth_header"};
    const long alias=M::DirectAliasEntry(address,size,&current,1);
    if(alias==-2) return "AGC_GUEST_GROW_ALIAS_UNPROVEN";
    if(alias>=0) return "AGC_GUEST_GROW_BUSY";
   }
  }
  return nullptr;
 }

 const char* Mark() {
  namespace M=Libs::LibKernel::Memory;
  const auto current=M::VmGeneration();
  if(!M::VmRangeUnchanged(current,request.buffer,HeaderBytes) || !M::DirectSpans(request.buffer,HeaderBytes,direct)) return "AGC_GUEST_GROW_HEADER_UNPROVEN";
  active.push_back(this);
  generation=current;
  return nullptr;
 }

 ~AgcGrowthClaim() {
  if(!generation) return;
  std::lock_guard registry(child_registry_mutex);
  std::optional<Libs::LibKernel::Memory::FiberMemoryGuard> memory; // X86HleLean(2): Mark and Check hold G only
  if(X86HleLean(2)) memory.emplace();
  std::erase(active,this);
 }
};
thread_local uint64_t agc_growth_outer_rsp=0;
#endif
std::atomic<uint64_t> process_translations{0}, process_deferred_pending{0};
std::atomic<int> deferred_tls_owner{0};
#if defined(KYTY_FEX_GUEST)
// Defined in guestDeferred.inc.h, in this same unnamed namespace.
void AddAuthorityGuest(uint64_t base, uint64_t size, const std::string& module);
bool AddAuthorityUntil(uint64_t base, uint64_t size, const std::string& module, std::chrono::steady_clock::time_point until);
#if defined(KYTY_FEX_GUEST)
uint64_t PinAvPlayerCode(uint64_t address);
void UnpinAvPlayerCode(uint64_t id);
#endif
const char* AcquireDeferredInternal(uint64_t slot, DeferredContext* context);
#endif
std::atomic<uint64_t> live_children{0},live_contexts{0},live_stacks{0},live_tls{0},live_altstacks{0},live_callrets{0},created_children{0},exited_children{0},joined_children{0};
unsigned thread_mutant=0;
#if defined(KYTY_FEX_TEST_HOOKS)
bool admission_cause=false;               // admission cause witness enabled by the fixture
thread_local bool mprotect_admission=false; // set by the mprotect admission around its child admission
#endif
#if defined(KYTY_FEX_GUEST)
// Logical contexts (multi-child): published members not retired (plus the candidate after its publication), and
// retired members whose FEX context is not destroyed yet. live_contexts stays the physical count, never an admission term.
std::atomic<uint64_t> usable_contexts{0},retiring_contexts{0};
// One entry of the multi-child inventory: class 1..8, owner token (or tid), owning call (wait-output) or transaction (creation-cell).
struct InventoryEntry { uint64_t address,size; unsigned cls; uint64_t owner,call; const char* resource; };
// Operations of the exclusion matrix.
enum : unsigned { OpCreateOutput=1,OpCreateStack,OpGuard,OpRangeName,OpSemaOutput,OpWaitRead,OpWaitWrite,OpCancelOutput,OpJoinOutput,OpResetParamOutput,OpQueryMemory,OpContextCreate,OpUserCreate,OpPortCreate,OpPortGetState,OpSpeakerInfo,OpPortSetAttributes,OpQueueLevel,OpUserPresets,OpUserVibration,OpPadInfo,OpPadRead,OpPadTriggerState,OpImeKeyboardCallback,OpConvertKeyboardType,OpMouseRead,OpSaveMemoryGet2,OpUdsCreateEvent,OpSaveTransferMount,OpNpAccountId,OpEqueueWait,OpAgcPushMarker,OpAgcResetQueue,OpAgcCxIndirect,OpAgcReleaseMem,OpAgcPopMarker,OpAgcWaitRegMem,OpAgcNumInstances,OpAgcShRange,OpAgcPayloadAddress,OpAgcDispatch,OpAgcAcbEventWrite,OpAgcContextStateOp,OpAgcAcbAcquireMem,OpAgcDcbEventWrite,OpAgcCreatePrimState,OpAgcDrawIndexAuto,OpAgcCbNop,OpAgcWriteData,OpAgcWriteDataPatch,OpAgcWaitPatchAddress,OpAgcEopPatchAddress,OpAgcDcbAcquireMem,OpAgcSetIndexCount,OpAgcUnknownKRz,OpAgcSetIndexBuffer,OpAgcAcbDmaData,OpAgcSetBaseIndirectArgs,OpAgcStallParser,OpAgcDispatchIndirect,OpAgcDcbDmaData,OpAgcDrawIndexIndirect,OpAgcWaitSafeRendering,OpAgcGetLodStats,OpAgcSetFlip,OpSystemEvent };
// The lean HLE bridge bit 1 skips the inventory and Direct-alias exclusion (no check at all, no exclusivity) only for the
// operations of every frame or wait: the AGC submissions, the kernel semaphore and event flag waits (OpWaitRead, OpWaitWrite,
// immediate returns included) and equeue waits, the pad and mouse reads and the audio queue level, port state and port
// attributes (SystemServiceReceiveEvent checks the whole inventory through InventorySetFlip, not here). Semaphore creation,
// POSIX semaphore init, destroy and getvalue and the cancel outputs (OpSemaOutput, OpCancelOutput) are not waits: like
// every other operation from OpSemaOutput on, they check the outputs other calls still hold.
// OpEqueueWait is not skipped: its outputs stay checked against the outputs other calls retain, Direct aliases included.
inline bool LeanInventoryOp(unsigned op) { return (op>=OpAgcPushMarker && op<=OpAgcSetFlip) || op==OpWaitRead || op==OpWaitWrite || op==OpPadInfo || op==OpPadRead || op==OpPadTriggerState || op==OpMouseRead || op==OpQueueLevel || op==OpPortGetState || op==OpPortSetAttributes; }
const char* Inventory(std::vector<InventoryEntry>* inventory);
#if defined(KYTY_FEX_GUEST)
struct LoaderIdentity {
 uint64_t token=0,incarnation=0,sequence=0,state=0,context=0,thread=0,participant=0,creation=0,view=0,native=0,request=0,ack=0,release=0,phase=0;
 std::array<uint64_t,4> handles{};
 uint64_t wait_kind=0,sema_token=0,sema_ticket=0;
 bool operator==(const LoaderIdentity&) const=default;
};
} // unnamed namespace
struct LoaderAuthority {
 LoaderIdentity principal;
 std::vector<LoaderIdentity> children;
 std::vector<std::shared_ptr<const void>> owners;
 std::vector<InventoryEntry> inventory;
 std::vector<std::pair<uint64_t,uint64_t>> operations,excluded;
 std::vector<std::shared_ptr<const void>> operation_owners;
 bool qualified=false;
 std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max();
 LoaderAuthority() { operations.reserve(256); operation_owners.reserve(256); }
 // Destroy the rendezvous first: Child/participant owners outlive release/departed and E.
 std::optional<RendezvousExclusive> rendezvous;
};
namespace {
const char* LoaderObservation(LoaderAuthority& authority);
bool LoaderObservationDisposable();
#endif
#if defined(KYTY_FEX_GUEST)
bool HeapTraceThreadsClosed();
#endif
// Branch of the last MULTI_CHILD_INVENTORY_UNPROVEN of this thread, named by the caller's decision witness.
thread_local const char* unproven_branch="none";
#if defined(KYTY_FEX_GUEST)
struct FiberRunGuest {
 uint64_t stack=0,size=0,entry=0,initial=0,generation=0,owner=0,runner=0,run_output=0,yield_output=0,thread_return=0,saved_return=0,saved_fp=0;
 std::array<uint64_t,10> saved {};
 std::array<uint64_t,6> run_args {};
 bool suspended=false;
};
// Mutations hold registry then memory. APR copies hold memory only and never take the registry.
std::unordered_map<uint64_t,FiberRunGuest> fibers_guest;
uint64_t fiber_generation=0;
void FiberInventory(std::vector<InventoryEntry>* inventory);
void FiberLifecycleRanges(std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges,uint64_t target);
const char* FiberTransfer(FEXCore::Core::CPUState& s,Import* import);
const char* InventorySetFlip(uint64_t address,uint64_t size,uint64_t self,uint64_t active_fiber);
#endif
const char* InventoryOutput(unsigned op,uint64_t address,uint64_t size,const std::vector<Libs::LibKernel::Memory::FiberProtectedRange>& historical,const InventoryEntry** hit);
void InventoryRefusal(unsigned op,uint64_t address,uint64_t size,const InventoryEntry& hit);
void RetainOutput(uint64_t address,uint64_t hle,uint64_t size=4);
void RebindOutput(uint64_t old_hle,uint64_t new_hle);
void ReleaseOutput(uint64_t hle);
bool ActiveCodeGuest(uint64_t address,uint64_t size,const char** branch);
uint64_t Members(uint64_t* usable);
const char* MembersStable(const char** branch,uint64_t* token,bool allow_join_claimed=false);
void MemberRefusal(const char* branch,uint64_t token);
const char* MembersEngine(const State* reference=nullptr);
const char* MembersEngineFlip(const State* reference);
bool AdmissionRefusal(const char* error);
#endif
#if defined(KYTY_FEX_GUEST)
State* principal_guest=nullptr;
uint64_t first_principal_token=0;
std::atomic<unsigned> first_stop_state{0};
uint64_t first_stop_tid=0,first_stop_hle=0;
std::string first_stop_reason;
std::atomic<unsigned> context_witness{0};
std::atomic<bool> finish_owner{false};
void FirstStopGuest(const std::string& reason);
void ContextWitness();
const char* PendingOperationGuest(const std::string& name);
#endif
bool GuestThreadCall(const std::string& name, SysvCall& call, const char** error);
#if defined(KYTY_FEX_GUEST)
const char* GuestPthreadGetschedparam(SysvCall& call,uint64_t rsp);
const char* GuestPthreadSetschedparam(SysvCall& call);
#endif
#if defined(KYTY_FEX_GUEST)
std::atomic<bool> fiber_poisoned{false};
#if defined(KYTY_FEX_TEST_HOOKS)
void (*child_point_hook)(unsigned)=nullptr;
#endif
const char* AdmitFiberChild(std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges,uint64_t* token,const char** branch=nullptr);
#if defined(KYTY_FEX_GUEST)
const char* AdmitFiberTransaction(std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges,uint64_t* token,const char** branch,uint64_t stack,uint64_t stack_size);
#endif
#if defined(KYTY_FEX_GUEST)
const char* AdmitSemaChildren(std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges,uint64_t* token,size_t* live);
void SemaChildRanges(const State* except,std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges);
bool SemaPrincipalRanges(uint64_t stack,uint64_t stack_size,std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges);
bool SemaOwnStack(uint64_t stack,uint64_t stack_size,std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges);
void SemaPoint(unsigned point,uint64_t token,uint64_t ticket);
#endif
#if defined(KYTY_FEX_GUEST)
const char* CheckMprotectState(uint64_t token);
#if defined(KYTY_FEX_GUEST)
State* MprotectChildState(uint64_t token);
#endif
const char* AdmitMprotectChild(std::vector<Libs::LibKernel::Memory::FiberProtectedRange>* ranges,uint64_t* token);
#if defined(KYTY_FEX_GUEST)
constexpr std::string_view kPosixPthreadCreateNid="OxhIB8LB-PQ[Posix_v1][libkernel_v1.1][Func]";
const char* CreatePreflight(const Import& import,SysvCall& call,uint64_t rsp);
#endif
#endif
#endif
#else
State* g=nullptr;
#endif
thread_local std::atomic<const Import*> g_current_import {nullptr};
// PERF g_holder: names the guard holder of G by its HLE import (dbg_name lives in the stable imports deque).
[[maybe_unused]] const bool g_hle_import_name_hook=(Libs::LibKernel::Memory::g_hle_import_name=+[]() noexcept -> const char* {
 const auto* import=g_current_import.load(std::memory_order_relaxed);
 return import ? import->dbg_name.c_str() : nullptr;
},true);
void (*g_fault_test_hook)() = nullptr;
std::atomic<uint64_t>      g_unaligned {0};
std::atomic<uint64_t>      g_callbacks {0};
// diagnostic: cumulative host time of UnwindInfo imports and guest exception raises, printed on their existing trace lines
std::atomic<uint64_t> g_unwind_calls{0},g_unwind_host_ns{0},g_unwind_route_ns{0},g_unwind_snapshot_ns{0},g_raise_ns{0};
// diagnostic: route split (size read, result copy), output-interval memo hits, dispatch tail after the measured host part,
// and the guest gap between two calls of one thread (gaps under 1 ms only: the stack walk itself).
std::atomic<uint64_t> g_unwind_read_ns{0},g_unwind_write_ns{0},g_unwind_known{0},g_unwind_tail_ns{0},g_unwind_gap_ns{0},g_unwind_gaps{0};
// diagnostic: the current burst of UnwindInfo calls (a pause over 5 s starts a new one); the first burst of 10000 calls or
// more is reported once, when it ends. Times are steady-clock ns from the first UnwindInfo call of the process.
std::atomic<int64_t> g_unwind_origin{0},g_unwind_burst_first{0},g_unwind_burst_last{0};
std::atomic<uint64_t> g_unwind_burst_calls{0};
thread_local std::chrono::steady_clock::time_point g_unwind_exit_at{};
thread_local volatile sig_atomic_t      g_in_fault = 0;
// guest_identity: this thread is in the GPU tracker's service of a native access (FaultHandler, MemoryInterval). A fault
// taken inside it is refused by name: the service holds non-recursive cache mutexes a second service would wait for.
thread_local volatile sig_atomic_t      g_gpu_fault_serving = 0;
// guest_identity: consecutive services of one (pc, host page) that left the page without the faulting access's rights.
thread_local uint64_t                   g_gpu_fault_stall_pc = 0, g_gpu_fault_stall_page = 0;
thread_local unsigned                   g_gpu_fault_stalls = 0;
thread_local uint64_t                   g_gpu_fault_stall_since = 0;
thread_local std::atomic<uint64_t> g_deferred_order {0}, g_deferred_address {0}, g_deferred_object {0};
constexpr size_t           CallRetGuard = 16384, CallRetSize = FEXCore::Core::InternalThreadState::CALLRET_STACK_SIZE;

// Async-signal-safe line builder (fault handler output).
class SafeLine {
public:
	SafeLine& Str(const char* text) {
		while (*text != '\0' && m_size < sizeof(m_buffer) - 1) {
			m_buffer[m_size++] = *text++;
		}
		return *this;
	}
	SafeLine& Hex(uint64_t value) {
		char digits[19] = "0x";
		for (int i = 0; i < 16; i++) {
			digits[2 + i] = "0123456789abcdef"[(value >> (60 - 4 * i)) & 0xf];
		}
		digits[18] = '\0';
		return Str(digits);
	}
	SafeLine& Dec(uint64_t value) {
		char   digits[21] {};
		size_t first = sizeof(digits) - 1;
		do {
			digits[--first] = static_cast<char>('0' + value % 10);
			value /= 10;
		} while (value != 0);
		return Str(digits + first);
	}
	void Emit(int fd) {
		m_buffer[m_size++] = '\n';
		(void)!write(fd, m_buffer, m_size);
	}

private:
	char   m_buffer[768] {};
	size_t m_size = 0;
};

#if defined(KYTY_IME_KEYBOARD_BRIDGE)
constexpr char ime_registry_busy[]="IME_UPDATE_REGISTRY_BUSY";
constexpr char ime_memory_busy[]="IME_UPDATE_MEMORY_BUSY";
struct ImeRegistrySample {
 RegistryOwner owner{};
 uint64_t phase=0;
 bool sampled=false;
};
const char* ImeRegistryBusy(ImeRegistrySample& sample,uint64_t phase) {
 sample.owner=child_registry_mutex.OwnerGuest(); sample.phase=phase; sample.sampled=true;
 return ime_registry_busy;
}
void EmitImeRegistryOwner(const ImeRegistrySample& sample,uint64_t token,uint64_t incarnation,uint64_t hle,bool prepared,bool copied,int fd) {
 if(!sample.sampled) return;
 const int saved_errno=errno;
 SafeLine().Str("IME_UPDATE_REGISTRY_OWNER tid=").Hex(token).Str(" incarnation=").Hex(incarnation).Str(" hle=").Hex(hle).Str(" phase=").Hex(sample.phase).Str(" prepared=").Hex(prepared).Str(" copied=").Hex(copied).Str(" sequence=").Hex(sample.owner.sequence).Str(" stable=").Hex(sample.owner.stable).Str(" owner_tid=").Hex(sample.owner.tid).Str(" owner_hle=").Hex(sample.owner.hle).Str(" owner_incarnation=").Hex(sample.owner.incarnation).Str(" owner_state=").Hex(sample.owner.state).Emit(fd);
 errno=saved_errno;
}
template<class Attempt,class Live>
const char* ContinueImeProjection(Attempt&& attempt,Live&& live,std::chrono::steady_clock::time_point deadline) {
 const char* busy=ime_registry_busy;
 const char* error=Libs::LibKernel::Memory::RetryVmContention(ime_memory_busy,[&]() -> const char* {
  if(!live()) return "IME_UPDATE_OWNER_CHANGED";
  const char* result=attempt();
  if(result!=ime_registry_busy && result!=ime_memory_busy) return result;
  busy=result;
  return ime_memory_busy;
 },deadline);
 return error==ime_memory_busy ? (live() ? busy : "IME_UPDATE_OWNER_CHANGED") : error;
}
#endif

bool HleBridge2TraceDiscarded(int fd); // hleCost.inc.h: the trace descriptor is /dev/null
bool TraceOffDropped(const char* format); // hleCost.inc.h: the format names no stop, refusal or fault
void Trace(const char* format, ...) __attribute__((format(printf, 1, 2)));
void Trace(const char* format, ...) {
	if (HleBridge2TraceDiscarded(g != nullptr ? g->options.trace_fd : 2)) return; // its line would go nowhere
	if (TraceOffDropped(format)) return; // decided on the format literal, before any formatting or write
	char    line[2048];
	va_list args;
	va_start(args, format);
	#if defined(KYTY_FEX_GUEST)
 const int prefix=snprintf(line,sizeof(line),"[tid=%llx] ",(unsigned long long)PthreadCurrentToken());
 const int body=vsnprintf(line+prefix,sizeof(line)-prefix-1,format,args);
 const int size=body<0 ? body : prefix+body;
#else
 const int size = vsnprintf(line, sizeof(line) - 1, format, args);
#endif
	va_end(args);
	if (size > 0) {
		const size_t length = std::min<size_t>(static_cast<size_t>(size), sizeof(line) - 2);
		line[length]        = '\n';
		(void)!write(g != nullptr ? g->options.trace_fd : 2, line, length + 1);
	}
}

// diagnostic: host time and call count of one UnwindInfo dispatch, the guest gap since this thread's previous one, and the
// burst bounds. The first burst of 10000 calls or more is reported once, by the first call after it ends.
void UnwindCallMeasured(std::chrono::steady_clock::time_point entry,std::chrono::steady_clock::time_point measured) {
 using std::chrono::nanoseconds;
 using std::chrono::duration_cast;
 g_unwind_host_ns.fetch_add(uint64_t(duration_cast<nanoseconds>(measured-entry).count()),std::memory_order_relaxed);
 g_unwind_calls.fetch_add(1,std::memory_order_relaxed);
 if(g_unwind_exit_at!=std::chrono::steady_clock::time_point{} && entry-g_unwind_exit_at<std::chrono::milliseconds(1)) {
  g_unwind_gap_ns.fetch_add(uint64_t(duration_cast<nanoseconds>(entry-g_unwind_exit_at).count()),std::memory_order_relaxed);
  g_unwind_gaps.fetch_add(1,std::memory_order_relaxed);
 }
 int64_t origin=0;
 const int64_t now=duration_cast<nanoseconds>(entry.time_since_epoch()).count();
 g_unwind_origin.compare_exchange_strong(origin,now,std::memory_order_relaxed);
 origin=g_unwind_origin.load(std::memory_order_relaxed);
 const int64_t at=now-origin;
 const int64_t last=g_unwind_burst_last.exchange(at,std::memory_order_relaxed);
 if(g_unwind_burst_calls.load(std::memory_order_relaxed)==0 || at-last>5000000000) {
  const auto calls=g_unwind_burst_calls.exchange(0,std::memory_order_relaxed);
  const auto first=g_unwind_burst_first.exchange(at,std::memory_order_relaxed);
 }
 // The end-of-burst report needs a later call; also mark every 50000 calls so a scan that ends the calls is still timed.
 if(const auto n=g_unwind_burst_calls.fetch_add(1,std::memory_order_relaxed)+1;n%50000==0)
  Trace("UNWIND_SCAN_MARK calls=%llu first_s=%.3f at_s=%.3f host_ns_total=%llu",(unsigned long long)n,double(g_unwind_burst_first.load(std::memory_order_relaxed))/1e9,
        double(at)/1e9,(unsigned long long)g_unwind_host_ns.load(std::memory_order_relaxed));
}

// diagnostic: guest stack walks seen through UnwindInfo, keyed by their first 12 frames (a query at the previous address + 1,
// the second query of the same frame, is not a new frame). A walk starts at a libc.prx frame (the guest unwinder). Each key
// counts walks, queries, walks that reached the host boundary and walks with a refused query; the table (512 keys, overflow
// counted) is printed when the walk total reaches 16, 32, 64...
// The end of each walk is its last query (address, result, module name) and the one before it: the first 16 ends are
// printed as they close, and each table print also lists the distinct last (address, result) pairs (16, overflow counted).
// shortcut: a libc.prx frame in the middle of a stack also starts a walk; such keys begin with a deep libc address.
void UnwindWalkRecord(uint64_t addr,const char* name,bool answered,int result) {
 struct Key { std::array<uint64_t,12> addr{}; uint64_t walks=0,calls=0,boundary=0,refused=0; };
 struct Walk { std::array<uint64_t,12> addr{}; size_t frames=0; uint64_t calls=0; bool boundary=false,refused=false; uint64_t last=0,prev=0; int last_result=0,prev_result=0; char last_name[24]{}; };
 struct Stop { uint64_t addr=0,walks=0,calls=0; int result=0; };
 static std::mutex mutex;
 static std::array<Key,512> keys{};
 static std::array<Stop,16> stops{};
 static uint64_t total=0,dropped=0,stops_dropped=0;
 thread_local Walk walk;
 if(answered && std::strncmp(name,"libc.prx",8)==0 && walk.calls) {
  std::lock_guard lock(mutex);
  auto* stop=std::find_if(stops.begin(),stops.end(),[&](const Stop& s) { return s.walks==0 || (s.addr==walk.last && s.result==walk.last_result); });
  if(stop==stops.end()) stops_dropped++;
  else { stop->addr=walk.last; stop->result=walk.last_result; stop->walks++; stop->calls+=walk.calls; }
  auto* key=std::find_if(keys.begin(),keys.end(),[&](const Key& k) { return k.walks==0 || k.addr==walk.addr; });
  if(key==keys.end()) dropped++;
  else { key->addr=walk.addr; key->walks++; key->calls+=walk.calls; key->boundary+=walk.boundary; key->refused+=walk.refused; }
  if(++total>=16 && (total&(total-1))==0) {
   std::array<const Key*,512> order{};
   size_t used=0;
   for(const auto& k:keys) if(k.walks) order[used++]=&k;
   std::sort(order.begin(),order.begin()+used,[](const Key* x,const Key* y) { return x->walks>y->walks; });
   for(size_t i=0;i<used && i<32;i++) {
    const auto& k=*order[i];
    char frames[12*17+1]{};
    for(size_t f=0,at=0;f<k.addr.size() && k.addr[f];f++) at+=snprintf(frames+at,sizeof(frames)-at,f ? ",%llx" : "%llx",(unsigned long long)k.addr[f]);
   }
   Trace("UNWIND_WALK_STOPS dropped=%llu",(unsigned long long)stops_dropped);
   for(const auto& s:stops) if(s.walks) Trace("UNWIND_WALK_STOP last=%llx result=%x walks=%llu calls=%llu",(unsigned long long)s.addr,uint32_t(s.result),(unsigned long long)s.walks,(unsigned long long)s.calls);
  }
  walk={};
 }
 if(walk.frames<walk.addr.size() && (!walk.frames || addr!=walk.addr[walk.frames-1]+1)) walk.addr[walk.frames++]=addr;
 walk.calls++;
 walk.boundary|=answered && std::strncmp(name,"KytyHostBoundary",16)==0;
 walk.refused|=!answered;
 walk.prev=walk.last; walk.prev_result=walk.last_result; walk.last=addr; walk.last_result=result;
 snprintf(walk.last_name,sizeof(walk.last_name),"%s",answered ? name : "");
}

#if defined(KYTY_FEX_GUEST)
[[noreturn]] void CandidateBindingsTerminal(const CandidateBindings& bindings,const Libs::LibKernel::Memory::LoaderStagingReceipt& staging,uint64_t generation,const char* first_reason,const char* reason,std::chrono::steady_clock::time_point deadline) noexcept {
 if(std::chrono::steady_clock::now()>=deadline) _exit(75);
 char line[2048];
 const auto unresolved=bindings.counts[3]+bindings.counts[4];
 const bool complete=!reason && bindings.complete && bindings.plan_complete && !unresolved && bindings.processed==bindings.total && staging.complete && staging.relocations_complete && staging.relocation_stores==bindings.total && staging.relocation_verified==bindings.total;
 const char* status=complete ? "PRIVATE_RELOCATIONS_COMPLETE" : staging.effect_started ? "POST_EFFECT_FATAL" : "REFUSED";
 const int length=snprintf(line,sizeof(line),"CANDIDATE_BINDINGS_TERMINAL status=%s reason=%s first_reason=%s generation=%llu total=%llu processed=%llu guest_store=%llu hle_thunk=%llu object_mirror=%llu unresolved_stub=%llu unresolved_sentinel=%llu unresolved=%llu first_table=%s first_index=%llu stage=%s base=%llx size=%llx vm_before=%llu vm_generation=%llu effect_started=%u retained=%u segments=%llu copied_bytes=%llu verified_bytes=%llu relocation_stores=%llu relocation_verified=%llu distinct_hle=%llu distinct_objects=%llu live_resources_created=0 bootstrap_resources_in_initial_views=1 old_data_stores=0 fex_published_live=0 effect_validation=REQUIRED cleanup=NOT_RUN install_ready=0 module_success=0\n",status,reason ? reason : "none",first_reason ? first_reason : "none",(unsigned long long)generation,(unsigned long long)bindings.total,(unsigned long long)bindings.processed,(unsigned long long)bindings.counts[0],(unsigned long long)bindings.counts[1],(unsigned long long)bindings.counts[2],(unsigned long long)bindings.counts[3],(unsigned long long)bindings.counts[4],(unsigned long long)unresolved,bindings.first_jmprela ? "JMPRELA" : "RELA",(unsigned long long)bindings.first_index,staging.stage,(unsigned long long)staging.base,(unsigned long long)staging.size,(unsigned long long)staging.generation_before,(unsigned long long)staging.generation,unsigned(staging.effect_started),unsigned(staging.retained),(unsigned long long)staging.segments,(unsigned long long)staging.copied,(unsigned long long)staging.verified,(unsigned long long)staging.relocation_stores,(unsigned long long)staging.relocation_verified,(unsigned long long)bindings.distinct_hle,(unsigned long long)bindings.distinct_objects);
 if(length<0 || size_t(length)>=sizeof(line) || !g) _exit(74);
 if(std::chrono::steady_clock::now()>=deadline) _exit(75);
 const auto written=write(g->options.trace_fd,line,size_t(length));
 if(written!=length) _exit(74);
 if(std::chrono::steady_clock::now()>=deadline) _exit(75);
 _exit(complete ? 10 : 77);
}
#endif

// Owner-thread/quiescent boundary only: batch bootstrap additions, never seal once per import.
bool SealStateTables(State& state,std::unique_ptr<TableReadView> prepared=nullptr) try {
 const auto* previous=state.table_view.load(std::memory_order_acquire);
 if(previous && !state.tables_dirty) return true;
 if(previous && previous->generation==UINT64_MAX) return false;
 auto view=prepared ? std::move(prepared) : std::make_unique<TableReadView>(); view->owner=&state; view->generation=previous ? previous->generation+1 : 1;
 view->imports.clear(); view->ranges.clear();
 view->imports.reserve(state.imports.size()); view->ranges.reserve(state.ranges.size());
 for(auto& item:state.imports) view->imports.push_back(&item);
 for(auto& range:state.ranges) view->ranges.push_back(&range);
 const auto* published=view.get(); state.table_views.push_back(std::move(view));
 state.table_view.store(published,std::memory_order_release); state.tables_dirty=false;
 return true;
} catch(...) { return false; }
const TableReadView* ReadStateTables() { return g ? g->table_view.load(std::memory_order_acquire) : nullptr; }
// Shared with the fault signal: no live-container traversal, lock, allocation or ownership operation.
const GuestRange* FindRangeInView(const TableReadView* view,uint64_t address,uint64_t* ordinal=nullptr) {
 if(!view) return nullptr;
 for(size_t i=0;i<view->ranges.size();++i) {
  const auto* range=view->ranges[i];
  if(address>=range->base && address-range->base<range->size) { if(ordinal) *ordinal=i+1; return range; }
 }
 return nullptr;
}
const GuestRange* FindRange(uint64_t address,uint64_t* ordinal=nullptr) { return FindRangeInView(ReadStateTables(),address,ordinal); }

bool IsGuestCodeOrThunk(uint64_t address,uint64_t size) {
 if(g==nullptr || size==0 || size>UINT64_MAX-address) return true;
 if(g->thunk_page!=0 && address<g->thunk_page+ThunkPageSize && g->thunk_page<address+size) return true;
 // Retired ranges may still be referenced by a context or its translations.
 for(const auto& range:g->ranges) if(address<range.base+range.size && range.base<address+size) return true;
 return false;
}

std::string WhereInView(const TableReadView* view,uint64_t address) {
	const auto* range = FindRangeInView(view,address);
	char        text[256];
	if (range == nullptr) {
		snprintf(text, sizeof(text), "0x%016llx", static_cast<unsigned long long>(address));
	} else {
		snprintf(text, sizeof(text), "0x%016llx(%s+0x%llx)", static_cast<unsigned long long>(address),
		         range->module.c_str(), static_cast<unsigned long long>(address - range->base));
	}
	return text;
}
std::string Where(uint64_t address) { return WhereInView(ReadStateTables(),address); }


// Stops the guest at the next block boundary: the error trap is never declared executable, so FEX exits (NoExec).
enum class RetainedOutput { Foreign, Environment, Errno, Localtime };
#if defined(KYTY_FEX_GUEST)
struct BootCallbackFrame {
 std::span<const Libs::LibKernel::Memory::FiberProtectedRange> cells;
 bool module_init=false;
 PthreadCallbackLocks locks{};
 const Import* import=nullptr;
 uint64_t hle=0;
 bool output_refused=false;
};
thread_local BootCallbackFrame* boot_callback_frame=nullptr;
struct BootCallbackScope {
 explicit BootCallbackScope(BootCallbackFrame& frame) {
  assert(!boot_callback_frame);
  boot_callback_frame=&frame;
 }
 ~BootCallbackScope() { boot_callback_frame=nullptr; }
};

bool BootCallbackOutputRefused(uint64_t guest,uint64_t size,RetainedOutput owner=RetainedOutput::Foreign) {
 if(!boot_callback_frame) return false;
 namespace M=Libs::LibKernel::Memory;
 M::FiberRangesCause cause{};
 const auto cells=boot_callback_frame->cells;
 if(!M::CheckFiberRanges(guest,size,cells.data(),cells.size(),&cause)) {
  if(!boot_callback_frame->module_init) return false;
  const M::FiberProtectedRange pages[]={
   {g->boot_env_mapping,0x4000,"main_boot_env"},
   {g->errno_mapping,0x4000,"main_errno"},
#if defined(KYTY_FEX_GUEST)
   {g->localtime_mapping,0x4000,"main_localtime"},
#else
   {},
#endif
  };
  const RetainedOutput owners[]={RetainedOutput::Environment,RetainedOutput::Errno,RetainedOutput::Localtime};
  size_t i=0;
  for(;i<std::size(pages);++i) {
   if(pages[i].address && owner!=owners[i] && M::CheckFiberRanges(guest,size,&pages[i],1,&cause)) break;
  }
  if(i==std::size(pages)) return false;
  boot_callback_frame->output_refused=true;
  Trace("BOOT_MODULE_INIT_OUTPUT_REFUSED resource=%s guest=%llx bytes=%llu detail=%s",pages[i].resource,(unsigned long long)guest,(unsigned long long)size,cause.why ? cause.why : "range");
  return true;
 }
 boot_callback_frame->output_refused=true;
 Trace("%s_OUTPUT_REFUSED resource=%s guest=%llx bytes=%llu detail=%s",boot_callback_frame->module_init ? "BOOT_MODULE_INIT" : "BOOT_ONCE",cells[cause.index].resource,(unsigned long long)guest,(unsigned long long)size,cause.why ? cause.why : "range");
 return true;
}
#endif

void Stop(FEXCore::Core::CPUState& state, const std::string& reason) {
 const auto& stop_reason=
#if defined(KYTY_FEX_GUEST)
 boot_callback_frame && boot_callback_frame->output_refused ? std::string(boot_callback_frame->module_init ? "BOOT_MODULE_INIT_PROTECTED_OUTPUT" : "BOOT_ONCE_PROTECTED_OUTPUT") :
#endif
 reason;
#if defined(KYTY_FEX_GUEST)
 if(boot_callback_frame && boot_callback_frame->import) {
  const auto& frame=*boot_callback_frame;
  Trace("%s_NESTED_STOP fn=%s nid=%s hle=%llu reason=%s",frame.module_init ? "BOOT_MODULE_INIT" : "BOOT_ONCE",frame.import->dbg_name.c_str(),frame.import->name.c_str(),(unsigned long long)frame.hle,stop_reason.c_str());
 }
#endif
#if defined(KYTY_FEX_GUEST)
 FirstStopGuest(stop_reason);
#endif
	if (g->stop_reason.empty()) {
		g->stop_reason = stop_reason;
	}
	state.rip = g->error_trap;
}

bool Feature(const char* name) {
	int    value = 0;
	size_t size  = sizeof(value);
	return sysctlbyname(name, &value, &size, nullptr, 0) == 0 && value == 1;
}

FEXCore::HostFeatures DarwinHostFeatures() {
	FEXCore::HostFeatures f {};
	int64_t               line = 0;
	size_t                size = sizeof(line);
	if (sysctlbyname("hw.cachelinesize", &line, &size, nullptr, 0) != 0 || line < 4) {
		line = 64;
	}
	f.DCacheLineLog2       = __builtin_ctzll(static_cast<uint64_t>(line) / 4);
	f.SupportsAES          = Feature("hw.optional.arm.FEAT_AES");
	f.SupportsCRC          = Feature("hw.optional.arm.FEAT_CRC32");
	f.SupportsSHA          = Feature("hw.optional.arm.FEAT_SHA1") && Feature("hw.optional.arm.FEAT_SHA256");
	f.SupportsAtomics      = Feature("hw.optional.arm.FEAT_LSE");
	f.SupportsRAND         = Feature("hw.optional.arm.FEAT_RNG");
	f.SupportsAFP          = Feature("hw.optional.arm.FEAT_AFP");
	f.SupportsRCPC         = Feature("hw.optional.arm.FEAT_LRCPC");
	f.SupportsTSOImm9      = Feature("hw.optional.arm.FEAT_LRCPC2");
	f.SupportsPMULL_128Bit = Feature("hw.optional.arm.FEAT_PMULL");
	f.SupportsCSSC         = Feature("hw.optional.arm.FEAT_CSSC");
	f.SupportsFCMA         = Feature("hw.optional.arm.FEAT_FCMA");
	f.SupportsFlagM        = Feature("hw.optional.arm.FEAT_FlagM");
	f.SupportsFlagM2       = Feature("hw.optional.arm.FEAT_FlagM2");
	f.SupportsFRINTTS      = Feature("hw.optional.arm.FEAT_FRINTTS");
	f.SupportsRPRES        = Feature("hw.optional.arm.FEAT_RPRES");
	f.SupportsECV          = Feature("hw.optional.arm.FEAT_ECV");
	f.SupportsWFXT         = Feature("hw.optional.arm.FEAT_WFxT");
	f.SupportsI8MM         = Feature("hw.optional.arm.FEAT_I8MM");
	f.SupportsDotProd      = Feature("hw.optional.arm.FEAT_DotProd");
	// Apple silicon exposes no SVE; AVX is emulated with 128-bit NEON (FEX AVX128).
	f.SupportsAVX                = true;
	f.SupportsAES256             = f.SupportsAES;
	f.SupportsPreserveAllABI     = FEX_HAS_PRESERVE_ALL_ATTR;
	f.SupportsCPUIndexInTPIDRRO  = false; // TPIDRRO_EL0 holds the Darwin thread pointer, not a CPU index
	f.HostType                   = FEXCore::HostFeatures::HostTypeEnum::Linux;
	f.ProcessPID                 = static_cast<uint32_t>(getpid());
	return f;
}

[[noreturn]] void ThrowHandler(const char* message) {
	SafeLine().Str("FEX_ASSERT: ").Str(message).Emit(2);
	_exit(70);
}

void MsgHandler(LogMan::DebugLevels level, const char* message) {
	if (level <= LogMan::INFO) {
		Trace("FEX[%u]: %s", static_cast<unsigned>(level), message);
	}
}


#include "hleCost.inc.h"

// This thread's last HlePointer/MemoryInterval refusal reason, for the stop messages (HlePointerRefusal). Written on refusals only.
thread_local const char* hle_pointer_refusal=nullptr;
// guest_identity: threads that never serve a GPU tracker fault inline. The CP back thread's service would publish GPU
// bytes concurrently with the GPU thread (its pipeline drain is a no-op there); the GPU thread waits for the recorder thread.
// Under the texture cache lock, the service's wait for priority operations deadlocks with their label delivery, which takes
// that lock. Thread-local flags and a lock owner word: read in the fault handler too.
static const char* IdentityServeRefusal() noexcept {
#if defined(KYTY_FEX_GUEST)
 if(Libs::LibKernel::Memory::AddressSpaceExclusiveHeld()) return "gpu_fault_address_space_exclusive";
 if(Libs::LibKernel::Memory::TextureCacheLockHeld()) return "gpu_fault_texture_cache_lock";
#endif
#if defined(KYTY_FEX_GUEST)
 if(Libs::Graphics::CpPipeline::IsBackThread()) return "gpu_fault_cp_back_thread";
 if(Libs::Graphics::CmdRecord::IsRecorderThread()) return "gpu_fault_recorder_thread";
#endif
 return nullptr;
}
// A served access whose page still lacks its rights. The x86 handler retries without a limit: the GPU can rewrite an image on this
// page every frame, and each service then only waits for one write-back. True after 16 services in a row at one (pc, page) that
// also lasted limit_ns: a page nobody will release. Callable from the
// fault handler, which restores errno after it.
static bool GpuFaultStalled(uint64_t pc,uint64_t page,bool write,int fd,uint64_t limit_ns) {
 const uint64_t now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
 if(g_gpu_fault_stall_pc!=pc || g_gpu_fault_stall_page!=page) { g_gpu_fault_stall_pc=pc; g_gpu_fault_stall_page=page; g_gpu_fault_stalls=0; }
 if(!g_gpu_fault_stalls++) g_gpu_fault_stall_since=now;
 if(g_gpu_fault_stalls<16) return false;
 const bool expired=now-g_gpu_fault_stall_since>=limit_ns;
 if(g_gpu_fault_stalls==16 || expired)
  SafeLine().Str("GPU_FAULT_STALL page=").Hex(page).Str(write ? " write" : " read").Str(" services=").Hex(g_gpu_fault_stalls).Str(" us=").Hex((now-g_gpu_fault_stall_since)/1000)
      .Str(" readable=").Hex(KeyWatchHostWritable(page,VM_PROT_READ)).Emit(fd);
 if(!expired) { const timespec pause {0,500'000}; (void)nanosleep(&pause,nullptr); return false; }
 g_gpu_fault_stalls=0;
 return true;
}
static bool IdentityGpuServe(uint64_t address,bool write) {
 if(!Common::GuestMemory::guest_identity || g_in_fault || g_gpu_fault_serving || IdentityServeRefusal()) return false;
 const auto access=write ? Libs::Graphics::PageFaultAccess::Write : Libs::Graphics::PageFaultAccess::Read;
 g_gpu_fault_serving=1;
 const bool ok=Libs::LibKernel::Memory::WaitBackingRemap(address) || Libs::LibKernel::Memory::HandleGpuFault(access,address,0);
 g_gpu_fault_serving=0;
 return ok;
}
// Contract validation checks the entire guest interval and host protections before any native dereference.
bool MemoryInterval(uint64_t address, uint64_t size, bool write, uint64_t* host, bool guest_domain, [[maybe_unused]] RetainedOutput owner=RetainedOutput::Foreign, [[maybe_unused]] bool allow_gpu_watch=true) {
#if defined(KYTY_FEX_GUEST)
 if(write && guest_domain && BootCallbackOutputRefused(address,size,owner)) { hle_pointer_refusal="boot_callback_output"; return false; }
#endif
	const auto refuse=[&](const char* reason,uint64_t cursor,int status,int protection) {
		hle_pointer_refusal=reason;
		const auto* import=g_current_import.load(std::memory_order_relaxed);
		if (!write && import && import->dbg_name=="Gen5::AgcCbSetShRegistersDirect")
			Trace("AGC_SH_DIRECT_MAP_REFUSED reason=%s address=%llx bytes=%llx cursor=%llx status=%d protection=%x",
			      reason,(unsigned long long)address,(unsigned long long)size,(unsigned long long)cursor,status,unsigned(protection));
		return false;
	};
	if (address == 0 || size == 0 || size > UINT64_MAX - address || (guest_domain && !Common::GuestMemory::Valid(address, size)))
		return refuse("bounds",address,0,0);
#if defined(KYTY_FEX_GUEST)
 // Host mappings can be readable for GPU tracking. Only logical CPU rights authorize an HLE CPU access.
 if(guest_domain) for(uint64_t current=address;current<address+size;) {
  void* first=nullptr; void* last=nullptr; int protection=0;
  const auto status=[&] { return Libs::LibKernel::Memory::KernelQueryMemoryProtection(reinterpret_cast<void*>(current),&first,&last,&protection); }();
  if(status!=0) return refuse("guest_mapping",current,status,protection);
  const auto start=reinterpret_cast<uint64_t>(first),end=reinterpret_cast<uint64_t>(last);
  if(current<start || end<=current) return refuse("guest_extent",current,status,protection);
  const auto next=std::min(address+size,end);
  const auto* code=write || (protection&4)==0 ? nullptr : FindRange(current);
  const bool instruction=!write && (protection&4)!=0 && code && code->live && next-current<=code->size && current-code->base<=code->size-(next-current);
  if(write ? (protection&2)==0 : ((protection&3)==0 && !instruction)) return refuse("guest_cpu_rights",current,status,protection);
  current=next;
 }
#endif
	const auto begin = Common::GuestMemory::HostAddress(address, size);
	const auto end = begin + size;
	[[maybe_unused]] uint64_t served = 0;
	[[maybe_unused]] unsigned served_tries = 0;
	for (auto current = begin; current < end;) {
		mach_vm_address_t region = current;
		mach_vm_size_t length = 0;
		vm_region_basic_info_data_64_t info {};
		mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t object = MACH_PORT_NULL;
		const auto* hit = hle_fastpath_on ? HostRightsHit(current, 1) : nullptr;
		const auto query = hle_fastpath_on && !hit ? std::optional<HostRightsQuery>(std::in_place) : std::nullopt;
		const auto result = hit ? (region = hit->start, length = hit->end - hit->start, info.protection = hit->protection, KERN_SUCCESS) : [&] {
			const auto r = mach_vm_region(mach_task_self(), &region, &length, VM_REGION_BASIC_INFO_64, reinterpret_cast<vm_region_info_t>(&info), &count, &object);
			if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
			return r;
		}();
		const auto rights = VM_PROT_READ | (write ? VM_PROT_WRITE : 0);
		if (result != KERN_SUCCESS || region > current || length == 0 || length > UINT64_MAX - region || region + length <= current)
			return refuse("host_mapping",address+current-begin,result,info.protection);
		if (query) query->Fill(region, region + length, info.protection);
		if ((info.protection & rights) != rights) {
			// X86Path (base 0): the x86 tracker watches the page. Served as the identity fault handler serves a
			// native access (WaitBackingRemap, then HandleGpuFault), then the same address again, at most 4 times per address: a
			// native access faults again after a served write-back wait (HandleFault returns before lifting the watch), a remap
			// restores the watch, or the CP watches a neighbour on the same host page again. Not in a signal. Served under the
			// memory guard too, as that handler serves a native access there (the AGC encoders write under it).
			if (allow_gpu_watch && guest_domain && (current != served || served_tries < 4) && Common::GuestMemory::X86Path()) {
				const bool ok = IdentityGpuServe(current, write);
				if (ok) { served_tries = current == served ? served_tries + 1 : 1; served = current; continue; }
			}
			return refuse("host_cpu_rights",address+current-begin,result,info.protection);
		}
		current = std::min(end, region + length);
	}
	*host = begin;
	return true;
}

#if defined(KYTY_FEX_GUEST)
extern State* principal_guest;
#endif
// interval_known: the caller proved this interval writable at the current VM generation; only the mapping walk is skipped.
bool HlePointerForOutput(uint64_t address, uint64_t size, bool write, uint64_t* host,RetainedOutput owner,bool allow_gpu_watch=true,bool interval_known=false) {
 const uint64_t heap=HeapTraceGuestPage();
 if(write && heap && (size>UINT64_MAX-address || (address<heap+0x4000 && heap<address+size))) { hle_pointer_refusal="heap_trace_page"; return false; }
#if defined(KYTY_FEX_GUEST)
 // Published mirrors permit guest stores, but never become foreign HLE outputs, including historical mono bridges.
 if(write && principal_guest) for(const uint64_t page:{principal_guest->agc_defaults_mapping.load(),principal_guest->agc_internal_defaults_mapping.load()}) if(page && (size>UINT64_MAX-address || (address<page+0x4000 && page<address+size))) { hle_pointer_refusal="agc_defaults_mirror"; return false; }
#endif
 if(interval_known) return MemoryInterval(address,size,write,host,false,owner,false);
 return MemoryInterval(address,size,write,host,true,owner,allow_gpu_watch);
}
bool HlePointer(uint64_t address, uint64_t size, bool write, uint64_t* host) {
 return HlePointerForOutput(address,size,write,host,RetainedOutput::Foreign);
}

// A GPU write can watch a page again between MemoryInterval and a Mach copy into it. The copy does not
// fault (KERN_PROTECTION_FAILURE), so the HLE watch bridge never sees it: serve the range again (MemoryInterval) and retry,
// 16 times, then refuse. A refused copy fails its HLE call; it never reads or writes the watched (stale) bytes.
template <typename Copy>
static kern_return_t ResidentMachCopy(mach_vm_address_t host, uint64_t size, bool write, Copy untimed_copy, [[maybe_unused]] RetainedOutput owner=RetainedOutput::Foreign) {
	const auto copy = [&] { return untimed_copy(); };
	auto result = copy();
#if defined(KYTY_FEX_GUEST)
	const auto base = Common::GuestMemory::base;
	// X86Path: a Mach copy into an x86-watched page does not fault either; MemoryInterval serves it (base 0).
	if (result == KERN_SUCCESS || !Common::GuestMemory::X86Path() || host < base || !Common::GuestMemory::Valid(host - base, size)) return result;
	using C = Libs::Graphics::PerfStats::Counter;
	int attempt = 0;
	const char* refusal = "attempts";
	for (; attempt < 16; ++attempt) {
		uint64_t served = 0;
		if (!MemoryInterval(host - base, size, write, &served, true,owner)) { refusal = hle_pointer_refusal; break; }
		if (served != host) { refusal = "host_moved"; break; }
		Libs::Graphics::PerfStats::Add(C::ResidentKernelCopyRetried, 1);
		if ((result = copy()) == KERN_SUCCESS) {
			Libs::Graphics::PerfStats::Add(C::ResidentKernelCopyServed, 1);
			return result;
		}
	}
	Libs::Graphics::PerfStats::Add(C::ResidentKernelCopyRefused, 1);
	static std::atomic<uint32_t> refused {0};
	if (refused.fetch_add(1, std::memory_order_relaxed) < 16)
		Trace("RESIDENT_COPY_REFUSED host=%llx size=%llx write=%d kern=%d attempt=%d reason=%s", (unsigned long long)host, (unsigned long long)size, int(write), int(result), attempt, refusal ? refusal : "unknown");
#endif
	return result;
}
// Copy of at least 4 bytes that returns false on a fault instead of serving it in the signal handler: the whole words, then the
// last 4 bytes again for a tail (they lie inside the source). Shorter copies are refused.
static bool GuestFaultSafeCopy(void* dst, const void* src, uint64_t size) {
	if (size < 4) return false;
	const uint64_t head = size & ~uint64_t(3);
	if (!kyty_guest_copy_fixup(dst, src, head)) return false;
	if (head == size) return true;
	uint32_t tail = 0;
	if (!kyty_guest_copy_fixup(&tail, static_cast<const char*>(src) + size - 4, 4)) return false;
	std::memcpy(static_cast<char*>(dst) + size - 4, &tail, 4);
	return true;
}
static kern_return_t GuestMachRead(mach_vm_address_t host, mach_vm_size_t size, mach_vm_address_t data, mach_vm_size_t* got) {
	// hle_fastpath_on: readable at the memo's answer with no host change since. A range unmapped or watched by another
	// thread in the instant between this check and the copy makes the controlled copy fail, and the Mach copy below decides.
	if (hle_fastpath_on && size != 0 && HostRightsHit(host, size) &&
	    GuestFaultSafeCopy(reinterpret_cast<void*>(data), reinterpret_cast<const void*>(host), size)) {
		*got = size;
		return KERN_SUCCESS;
	}
	return ResidentMachCopy(host, size, false, [&] { return mach_vm_read_overwrite(mach_task_self(), host, size, data, got); });
}
static kern_return_t GuestMachWrite(mach_vm_address_t host, vm_offset_t data, mach_msg_type_number_t size, RetainedOutput owner=RetainedOutput::Foreign) {
#if defined(KYTY_FEX_GUEST)
 if(boot_callback_frame && boot_callback_frame->module_init && host>=Common::GuestMemory::base &&
    Common::GuestMemory::Valid(host-Common::GuestMemory::base,size) && BootCallbackOutputRefused(host-Common::GuestMemory::base,size,owner)) return KERN_PROTECTION_FAILURE;
#endif
	// Host page by host page: a page the GPU watches again only fails its own copy, not the pages already written.
	for (uint64_t done = 0; done < size;) {
		const auto at    = host + done;
		const auto bytes = std::min<uint64_t>(size - done, 0x4000 - (at & 0x3fff));
		const auto result = ResidentMachCopy(at, bytes, true, [&] { return mach_vm_write(mach_task_self(), at, data + done, mach_msg_type_number_t(bytes)); },owner);
		if (result != KERN_SUCCESS) return result;
		done += bytes;
	}
	return KERN_SUCCESS;
}
// DCB stub mode 2: a call the stub encoded (rax = DcbStubMagic<<32 | dwords at the HLE entry) keeps the stub's
// packet, read at cursor_up after E is taken; the exit compares it, the returned packet and the new cursor with what the
// HLE wrote. Host reads by the Mach copy path: a failed read counts as a mismatch, never a host fault. A cell type stores
// nothing at 2: rax's low word is the code of its value (1 NULL, 4 cmd+4, 8 cmd+8), compared with the cell and a 0 result.
struct DcbStubProbe {
 int type=-1;
 uint64_t header=0,up=0;
 uint32_t dwords=0;
 std::vector<uint32_t> stub; // its own, not thread_local: a nested HLE entry of this thread keeps its packet apart
 static bool Read(uint64_t address,uint64_t size,void* out) {
  uint64_t host=0;
  mach_vm_size_t copied=0;
  return HlePointer(address,size,false,&host) && GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(out),&copied)==KERN_SUCCESS && copied==size;
 }
 void Take(const std::string& name,uint64_t buffer,uint64_t command,uint64_t rax) {
  for(size_t t=0;t<DcbStubCount;++t) if(name==kDcbStubTypes[t].dbg_name) type=int(t);
  if(type<0) return;
  header=buffer; dwords=uint32_t(rax);
  if(kDcbStubTypes[type].cell) {
   if(dwords!=1 && dwords!=4 && dwords!=8) { up=0; return; }
   const uint64_t value=dwords==1 ? 0 : command+dwords;
   up=buffer; dwords=2; stub={uint32_t(value),uint32_t(value>>32)};
   return;
  }
  // The largest stub packet is WriteData, 4 + 0x3ffd dwords.
  if(!dwords || dwords>0x4001 || !Read(header+16,8,&up)) { up=0; return; }
  stub.resize(dwords);
  if(!Read(up,uint64_t(dwords)*4,stub.data())) up=0;
 }
 void Compare(uint64_t result) const {
  if(type<0) return;
  dcb_stub_compared[type].fetch_add(1,std::memory_order_relaxed);
  uint64_t next=0;
  std::vector<uint32_t> hle(dwords);
  const bool cell=kDcbStubTypes[type].cell;
  const char* field=!up ? "stub_read" : result!=(cell ? 0 : up) ? "result" : !cell && !Read(header+16,8,&next) ? "cursor_read" : !cell && next!=up+uint64_t(dwords)*4 ? "cursor" : !Read(up,uint64_t(dwords)*4,hle.data()) ? "packet_read" : nullptr;
  uint32_t at=0;
  if(!field) { while(at<dwords && hle[at]==stub[at]) ++at; if(at<dwords) field="packet"; }
  if(!field) return;
  static std::atomic<uint32_t> printed[DcbStubCount]{};
  dcb_stub_mismatched[type].fetch_add(1,std::memory_order_relaxed);
  if(printed[type].fetch_add(1,std::memory_order_relaxed)<8)
   std::fprintf(stderr,"AGC_DCB_STUB_MISMATCH type=%s field=%s buffer=%llx packet=%llx dwords=%u result=%llx cursor=%llx dword=%u stub=%08x hle=%08x\n",kDcbStubTypes[type].tag,field,(unsigned long long)header,(unsigned long long)up,dwords,(unsigned long long)result,(unsigned long long)next,at,
                at<dwords && up ? stub[at] : 0u,at<dwords && std::strcmp(field,"packet")==0 ? hle[at] : 0u);
 }
};
bool HleString(uint64_t address, uint64_t* host) {
	for (uint64_t size = 1; size <= 32; ++size) {
		if (!HlePointer(address, size, false, host)) return false;
		if (reinterpret_cast<const char*>(*host)[size - 1] == '\0') return true;
	}
	return false;
}

#if defined(KYTY_FEX_GUEST)
using HttpEpollOwner=std::unique_ptr<Libs::Network::Http::HttpEpoll,Libs::Network::Http::HttpEpollDeleter>;
struct HttpEpollEntry { int context; HttpEpollOwner owner; };
std::mutex http_epoll_mutex;
std::unordered_map<uint64_t,HttpEpollEntry> http_epolls;
uint64_t next_http_epoll=0x9000000000000000ull; // Separate from JSON bit63 family; noncanonical, never an address.
#if defined(KYTY_FEX_TEST_HOOKS)
std::atomic<bool> http_epoll_rollback_for_test{false};
#endif
#endif

// Native JsonString is one 8-byte impl pointer allocated on the host: the guest slot holds a registry token instead
// (bit 63 set, bit 47 clear: non-canonical, never a host or guest address); the host impl lives here until JsonStringDtor.
std::mutex json_string_mutex;
struct JsonStringOwner {
 std::unique_ptr<std::string> impl;
 uint64_t guest = 0;
 uint64_t projection = 0;
};
std::unordered_map<uint64_t, JsonStringOwner> json_strings;
constexpr uint64_t JsonNullBorrow = 0x8000000000000000ull;
uint64_t next_json_string = JsonNullBorrow;

// Bounded copy of a guest C string, one host page at a time: native only ever reads the host copy.
const char* JsonGuestString(uint64_t address, std::string* copy, bool allow_gpu_watch=true) {
	constexpr uint64_t Limit = 64 * 1024;
	const auto page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
	std::array<char,4096> bytes;
	for (uint64_t offset = 0; offset < Limit;) {
		if (address > UINT64_MAX - offset) return "JSON_STRING_CTOR_STR_MEMORY";
		const uint64_t at = address + offset, chunk = std::min({page - at % page, Limit - offset, uint64_t(bytes.size())});
		uint64_t host = 0;
		mach_vm_size_t got = 0;
		if (!HlePointerForOutput(at,chunk,false,&host,RetainedOutput::Foreign,allow_gpu_watch)) return "JSON_STRING_CTOR_STR_MEMORY";
		const auto dest=reinterpret_cast<mach_vm_address_t>(bytes.data());
		const auto rc=allow_gpu_watch ? GuestMachRead(host,chunk,dest,&got) : mach_vm_read_overwrite(mach_task_self(),host,chunk,dest,&got);
		if (rc!=KERN_SUCCESS || got!=chunk) return "JSON_STRING_CTOR_STR_MEMORY";
		if (const auto* end = static_cast<const char*>(std::memchr(bytes.data(), 0, chunk))) { copy->append(bytes.data(), static_cast<size_t>(end - bytes.data())); return nullptr; }
		copy->append(bytes.data(), chunk);
		offset += chunk;
	}
	return "JSON_STRING_CTOR_STR_LIMIT";
}

// A String JsonValue embeds a native host JsonString* at +16: the guest union holds a token of this second map instead
// (same mutex and counter, so a token of one kind is unknown to the other). Layout: parent, rootparam, union +16, padding, type +28.
std::unordered_map<uint64_t, void*> json_value_strings;

// Caller holds json_string_mutex. Copies the 32 guest bytes into a host cell native may run on: a String token becomes its
// host JsonString*, *old names it for release; Array/Object/other types and unknown tokens are refused before any effect.
const char* JsonValueHostCell(uint64_t self_host, uint8_t* cell, uint64_t* old) {
	std::memcpy(cell, reinterpret_cast<const void*>(self_host), 32);
	uint32_t type = 0;
	std::memcpy(&type, cell + 28, sizeof(type));
	*old = 0;
	if (type > 5) return "_NON_SCALAR";
	if (type == 5) {
		uint64_t token = 0;
		std::memcpy(&token, cell + 16, sizeof(token));
		const auto it = json_value_strings.find(token);
		if (it == json_value_strings.end()) return "_UNKNOWN_TOKEN";
		std::memcpy(cell + 16, &it->second, sizeof(void*));
		*old = token;
	}
	return nullptr;
}

// After native ran on the cell (it freed any old host string): erase the old token, register a host JsonString* left by a
// String result under a fresh token, then write the 32 bytes back; no host address reaches guest memory.
void JsonValueGuestWrite(uint64_t self_host, uint8_t* cell, uint64_t old) {
	if (old != 0) json_value_strings.erase(old);
	uint32_t type = 0;
	std::memcpy(&type, cell + 28, sizeof(type));
	if (type == 5) {
		void* string = nullptr;
		std::memcpy(&string, cell + 16, sizeof(string));
		if(next_json_string>=0x8fffffffffffffffull) { std::fprintf(stderr,"STOP JSON_TOKEN_EXHAUSTED resume=0\n"); std::fflush(stderr); std::_Exit(77); }
		const uint64_t token = ++next_json_string;
		json_value_strings.emplace(token, string);
		std::memcpy(cell + 16, &token, sizeof(token));
	}
	std::memcpy(reinterpret_cast<void*>(self_host), cell, 32);
}

// Native FontCreateLibraryWithEdition writes a host LibraryState* to *library: the guest slot holds a token of this registry
// instead (kFontLibraryTokenBase+n). Own mutex and counter, so no Json token resolves here and no Font token resolves there.
std::mutex font_library_mutex;
std::unordered_map<uint64_t, void*> font_libraries;
uint64_t next_font_library = kFontLibraryTokenBase;
// RendererState stays host-owned; DestroyRenderer retires its token without following borrowed fields.
std::mutex font_renderer_mutex;
std::unordered_map<uint64_t, void*> font_renderers;
uint64_t next_font_renderer = kFontRendererTokenBase;
// FontState stays host-owned; Close retires its token and separate guest image projection.
std::mutex font_handle_mutex;
// shortcut: reserve main's maximum glyph extent to keep the guest descriptor stable; split/grow pixels if measured per-font VM cost warrants it.
constexpr uint64_t FontImageDimensionLimit=4096;
constexpr uint64_t FontImageProjectionBytes=sizeof(Libs::Font::FontTransImage)+FontImageDimensionLimit*FontImageDimensionLimit;
struct FontHandleEntry { void* host; uint64_t guest_data; uint32_t size; uint64_t image_guest=0; const Libs::Font::FontTransImage* image_native=nullptr; };
std::unordered_map<uint64_t, FontHandleEntry> font_handles;
uint64_t next_font_handle = kFontHandleTokenBase;
// font_handle_mutex protects both registries and native font lifetimes; glyph Attribute/Delete never follow borrowed fonts.
std::unordered_map<uint64_t, void*> font_glyphs;
uint64_t next_font_glyph = kFontGlyphTokenBase;

#include "guestLocaltime.inc.h"
#include "guestTime.inc.h"
#include "guestSystemParam.inc.h"
#include "guestPuts.inc.h"
#include "guestPrintf.inc.h"
// vm_pending (an open VM creation) is transient: rerun a step that refused on it, for GuestStallLimit at most. The step takes and drops
// the registry and memory locks itself, so the sleep holds neither (the creator retakes both before it ends). A shared E
// stays held: a multi-child creation holds E exclusive, so only an E-shared private allocation can be pending here.
template<class Step> auto RetryVmPending(const char*& vm,Step&& step) {
 const auto deadline=std::chrono::steady_clock::now()+Libs::LibKernel::Memory::GuestStallLimit;
 for(;;) {
  vm=nullptr;
  auto result=step();
  if(!vm || std::string_view(vm)!="vm_pending" || std::chrono::steady_clock::now()>=deadline) return result;
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
  assert(!(lock_ranks&~1u) && !memory_depth); // only E may be held while sleeping
#endif
  std::this_thread::sleep_for(std::chrono::milliseconds(1));
 }
}
#if defined(KYTY_FEX_GUEST)
void PublishMappingGeneration(uint64_t before);
#endif
#include "guestOpen.inc.h"
#if defined(KYTY_FEX_GUEST)
// APR engine-thread writes: revalidated at each write, GPU caches invalidated by guest identity, fault-safe copy.
// Returns the name of the failed step, or nullptr once the bytes are written.
static const char* AprGuestWriteStep(uint64_t guest, const void* bytes, uint64_t size) {
#if defined(KYTY_FEX_GUEST)
 std::unique_lock registry(child_registry_mutex);
 if(principal_guest) for(const uint64_t page:{principal_guest->agc_defaults_mapping.load(),principal_guest->agc_internal_defaults_mapping.load()}) if(page && (!Common::GuestMemory::Valid(guest,size) || (guest<page+0x4000 && page<guest+size))) return "agc_defaults";
#endif
#if defined(KYTY_FEX_GUEST)
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(!Libs::LibKernel::Memory::CheckGuestWrite(guest,size)) return "fiber_guard";
#endif
 uint64_t host=0;
 if(!HlePointer(guest,size,true,&host)) return "map";
 if(!Libs::LibKernel::Memory::CpuDestination(guest,host,size)) return "cpu_destination";
 if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(bytes),mach_msg_type_number_t(size))!=KERN_SUCCESS) return "mach_write";
 return nullptr;
}
// diagnostic: a failed APR write is otherwise silent (a failed result write only surfaces later as EFAULT from the wait).
// At most 28 lines: successes counted at 1, 4, 16, ... 4^10; the first 16 failures named, then one FULL line.
bool AprGuestWrite(uint64_t guest, const void* bytes, uint64_t size) {
 static std::atomic<uint64_t> written{0},failed{0};
 const char* step=AprGuestWriteStep(guest,bytes,size);
 if(step==nullptr) {
  const uint64_t n=written.fetch_add(1,std::memory_order_relaxed)+1;
  return true;
 }
 const uint64_t n=failed.fetch_add(1,std::memory_order_relaxed);
 if(n<16) Trace("APR_GUEST_WRITE_FAILED step=%s guest=%llx size=%llx n=%llu written=%llu",step,(unsigned long long)guest,(unsigned long long)size,(unsigned long long)n,(unsigned long long)written.load(std::memory_order_relaxed));
 else if(n==16) Trace("APR_GUEST_WRITE_FAILED_FULL");
 return false;
}
#endif
#include "guestWrite.inc.h"
#include "guestClose.inc.h"
#if defined(KYTY_FEX_TEST_HOOKS)
void NativeEntry(const std::string& name);
#endif
#include "guestSysmodule.inc.h"
#include "guestSemaphores.inc.h"
#include "guestEpoch.inc.h"

// Descriptive samples only: E shared/R/G stabilize cooperating mappings, not guest stores or deferred GPU use.
std::atomic<bool> agc_submit_observed{false};
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS) && defined(KYTY_FEX_GUEST)
thread_local AgcSubmitObservationForTest agc_submit_test;
#endif
void ObserveAgcSubmitAcb(const Import& import,const SysvCall& call,uint64_t caller) noexcept {
 if(import.dbg_name!="Gen5Driver::AgcDriverSubmitAcb" || import.name!="gSRnr79F8tQ[Graphics5Driver_v1][Graphics5Driver_v1.1][Func]") return;
 const int saved_errno=errno;
 bool expected=false;
 if(!agc_submit_observed.compare_exchange_strong(expected,true,std::memory_order_acq_rel)) { errno=saved_errno; return; }
 struct Samples {
  std::array<uint8_t,16> h0{},h1{},h2{};
  std::array<uint8_t,4648> a{},b{};
  const char* status="unknown_context";
  const char* stage="context";
  uint64_t addr=0,declared=0,requested=0,copied=0;
  uint32_t words=0,capture=0,header_copies=0,payload_copies=0,payload_bytes=0;
  unsigned lines=0,trace_bytes=0,max_line=0;
  bool truncated=false;
 } sample;
#if defined(KYTY_FEX_GUEST)
 const char* saved_branch=unproven_branch;
 try {
  const auto collect=[&] {
   if(g==nullptr || g->thread==nullptr || epoch_depth_guest!=1 || epoch_released_guest || epoch_exclusive_guest) return;
   if(call.gp[1]==0) { sample.status="packet_null"; return; }
   std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::try_to_lock);
   if(!registry.owns_lock()) { sample.status="unknown_inventory_busy"; return; }
   Libs::LibKernel::Memory::FiberMemoryGuard memory;
   std::vector<InventoryEntry> inventory;
   if(Inventory(&inventory)!=nullptr) { sample.status="unknown_inventory"; return; }
   const uint64_t self=PthreadCurrentToken();
   const auto contains=[](uint64_t base,uint64_t length,uint64_t address,uint64_t size) { return address>=base && size<=length && address-base<=length-size; };
   const auto overlap=[](uint64_t a,uint64_t n,uint64_t b,uint64_t m) { return a<b+m && b<a+n; };
   const auto usable=[&](const InventoryEntry& e) {
    if(e.owner!=self || self==0) return false;
    const std::string_view resource(e.resource);
    if(g->active_fiber_guest==0) return (e.cls==1 && resource=="main_stack") || (e.cls==4 && resource=="stack");
    const auto f=fibers_guest.find(g->active_fiber_guest);
    return e.cls==9 && resource=="fiber_stack" && f!=fibers_guest.end() && f->second.runner==self && f->second.generation==e.call;
   };
   for(const auto& e:inventory) if(e.resource==nullptr || !Common::GuestMemory::Valid(e.address,e.size)) { sample.status="unknown_inventory_bounds"; return; }
   const auto readable=[&](uint64_t address,uint64_t size,uint64_t* host) {
    if(address==0 || size==0 || size>UINT64_MAX-address || !Common::GuestMemory::Valid(address,size)) { sample.status="unknown_read_domain"; return false; }
    if(!HlePointer(address,size,false,host)) { sample.status="unknown_read_protection"; return false; }
    const char* branch=nullptr;
    if(ActiveCodeGuest(address,size,&branch)) { sample.status="unknown_code_or_direct_mapping"; return false; }
    bool own=false;
    for(const auto& e:inventory) if(usable(e) && contains(e.address,e.size,address,size)) own=true;
    std::vector<Libs::LibKernel::Memory::FiberProtectedRange> protected_ranges;
    for(const auto& e:inventory) {
     const bool exempt=own && ((usable(e) && contains(e.address,e.size,address,size)) || (g->active_fiber_guest==0 && e.cls==4 && e.owner==self && std::string_view(e.resource)=="stack_mapping"));
     if(exempt) continue;
     if(overlap(address,size,e.address,e.size)) { sample.status="unknown_resource_virtual"; return false; }
     protected_ranges.push_back({e.address,e.size,e.resource});
    }
    const long alias=Libs::LibKernel::Memory::DirectAliasEntry(address,size,protected_ranges.data(),protected_ranges.size());
    if(alias==-2) { sample.status="unknown_resource_direct_mapping"; return false; }
    if(alias>=0) { sample.status="unknown_resource_physical"; return false; }
    return true;
   };
   const auto copy=[&](uint64_t address,uint64_t size,uint8_t* output) {
    uint64_t host=0;
    if(!readable(address,size,&host)) return false;
    mach_vm_size_t count=0;
    sample.requested+=size;
    const auto kr=GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(output),&count);
    sample.copied+=std::min<uint64_t>(count,size);
    if(kr!=KERN_SUCCESS || count!=size) { sample.status="unknown_mach_short_or_error"; return false; }
    return true;
   };
   sample.stage="H0";
   if(!copy(call.gp[1],16,sample.h0.data())) return;
   ++sample.header_copies;
   std::memcpy(&sample.addr,sample.h0.data(),8);
   std::memcpy(&sample.words,sample.h0.data()+8,4);
   sample.declared=uint64_t(sample.words)*4;
   const char* empty=sample.addr==0 ? (sample.words==0 ? "source_empty_addr_null_count_zero" : "source_empty_addr_null") : sample.words==0 ? "source_empty_count_zero" : nullptr;
   if(empty==nullptr) {
    sample.stage="declared_extent";
    if(sample.declared>UINT64_MAX-sample.addr || !Common::GuestMemory::Valid(sample.addr,sample.declared)) { sample.status="unknown_declared_extent"; return; }
    sample.capture=uint32_t(std::min<uint64_t>(sample.declared,sample.a.size()));
    sample.truncated=sample.declared>sample.a.size();
    if(overlap(sample.addr,sample.declared,call.gp[1],16)) { sample.status="unknown_header_payload_virtual_alias"; return; }
    const Libs::LibKernel::Memory::FiberProtectedRange header{call.gp[1],16,"acb_header"};
    const long alias=Libs::LibKernel::Memory::DirectAliasEntry(sample.addr,sample.capture,&header,1);
    if(alias==-2) { sample.status="unknown_header_payload_direct_mapping"; return; }
    if(alias>=0) { sample.status="unknown_header_payload_physical_alias"; return; }
    sample.stage="A";
    if(!copy(sample.addr,sample.capture,sample.a.data())) return;
    ++sample.payload_copies; sample.payload_bytes=sample.capture;
   }
   sample.stage="H1";
   if(!copy(call.gp[1],16,sample.h1.data())) return;
   ++sample.header_copies;
   if(sample.h0!=sample.h1) { sample.status="changed_header_H1"; return; }
#if defined(KYTY_FEX_TEST_HOOKS)
   // Point16: H0/A/H1 complete, before B/H2, with E shared/R/G held. Hook changes bytes only, takes no product lock.
   EpochPoint(16,call.gp[1],sample.addr);
#endif
   if(empty==nullptr) {
    sample.stage="B";
    if(!copy(sample.addr,sample.capture,sample.b.data())) return;
    ++sample.payload_copies;
   }
   sample.stage="H2";
   if(!copy(call.gp[1],16,sample.h2.data())) return;
   ++sample.header_copies;
   if(sample.h0!=sample.h2) { sample.status="changed_header_H2"; return; }
   if(empty==nullptr && !std::equal(sample.a.begin(),sample.a.begin()+sample.capture,sample.b.begin())) { sample.status="changed_payload"; return; }
   sample.status=empty!=nullptr ? empty : "equal_samples";
   sample.stage="complete";
  };
  collect(); // All locks release before any capsule formatting or logging, including exceptional exits.
 } catch(...) { sample.status="unknown_exception"; }
 unproven_branch=saved_branch;
#endif
 #if defined(KYTY_FEX_GUEST)
 const uint64_t tid=PthreadCurrentToken();
#else
 const uint64_t tid=0;
#endif
 const uint64_t hle=g!=nullptr ? g->hle_calls : 0;
 char prefix[32];
 const unsigned prefix_size=unsigned(snprintf(prefix,sizeof(prefix),"[tid=%llx] ",(unsigned long long)tid));
 const auto emit=[&](const char* format,auto... args) {
  char line[480];
  const int n=snprintf(line,sizeof(line),format,args...);
  if(n<0 || size_t(n)>=sizeof(line)) return;
  const unsigned size=unsigned(n)+prefix_size+1;
  if(size>=512 || sample.trace_bytes+size>16384) return;
  Trace("%s",line); ++sample.lines; sample.trace_bytes+=size; sample.max_line=std::max(sample.max_line,size);
 };
 emit("ACB_OBS BEGIN v=1 call=%llx:%llu nid=%s fn=Gen5Driver::AgcDriverSubmitAcb",(unsigned long long)tid,(unsigned long long)hle,import.name.c_str());
 emit("ACB_OBS META call=%llx:%llu caller=%llx queue=%08x packet=%llx bias=%llx alignment=%u",(unsigned long long)tid,(unsigned long long)hle,(unsigned long long)caller,uint32_t(call.gp[0]),(unsigned long long)call.gp[1],(unsigned long long)Common::GuestMemory::base,unsigned(call.gp[1]&7));
 const auto hex=[](const uint8_t* data,size_t size,char* out) { constexpr char digits[]="0123456789abcdef"; for(size_t i=0;i<size;++i) { out[2*i]=digits[data[i]>>4]; out[2*i+1]=digits[data[i]&15]; } out[size*2]=0; };
 if(sample.header_copies!=0) {
  char raw[33]; hex(sample.h0.data(),16,raw);
  emit("ACB_OBS H0 call=%llx:%llu offset=0 bytes=16 hex=%s addr=%llx dw_num=%u flags=%02x reserved=%02x%02x%02x",(unsigned long long)tid,(unsigned long long)hle,raw,(unsigned long long)sample.addr,sample.words,unsigned(sample.h0[12]),unsigned(sample.h0[13]),unsigned(sample.h0[14]),unsigned(sample.h0[15]));
 }
 for(uint32_t offset=0,index=0;offset<sample.payload_bytes;offset+=128,++index) {
  const uint32_t bytes=std::min<uint32_t>(128,sample.payload_bytes-offset);
  char raw[257]; hex(sample.a.data()+offset,bytes,raw);
  emit("ACB_OBS DATA call=%llx:%llu index=%u offset=%u bytes=%u hex=%s",(unsigned long long)tid,(unsigned long long)hle,index,offset,bytes,raw);
 }
 emit("ACB_OBS STATUS call=%llx:%llu status=%s stage=%s declared=%llu capture=%u TRUNCATED=%u full_span_readability=%s",(unsigned long long)tid,(unsigned long long)hle,sample.status,sample.stage,(unsigned long long)sample.declared,sample.payload_bytes,unsigned(sample.truncated),sample.truncated ? "NOT_CHECKED" : std::string_view(sample.stage)=="complete" ? (sample.payload_bytes ? "SAMPLED" : "SOURCE_EMPTY_NOT_READ") : "UNKNOWN");
 emit("ACB_OBS END call=%llx:%llu header_copies=%u payload_copies=%u payload_bytes=%u chunks=%u requested=%llu copied=%llu preceding_lines=%u preceding_trace_bytes=%u meaning=samples_only admission=0",(unsigned long long)tid,(unsigned long long)hle,sample.header_copies,sample.payload_copies,sample.payload_bytes,(sample.payload_bytes+127)/128,(unsigned long long)sample.requested,(unsigned long long)sample.copied,sample.lines,sample.trace_bytes);
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS) && defined(KYTY_FEX_GUEST)
 agc_submit_test={agc_submit_test.observations+1,sample.status,sample.stage,sample.header_copies,sample.payload_copies,sample.payload_bytes,sample.lines,sample.trace_bytes,sample.max_line,sample.requested,sample.copied,sample.truncated,sample.h0,sample.a};
#endif
 errno=saved_errno;
}
#if defined(KYTY_FEX_GUEST)
void RegistryMutex::lock() {
 RegistryBaseMutex::lock();
 (void)RegistryWriterExclude(std::chrono::steady_clock::time_point::max(),false); // bit 32: drain the readers (never refused untimed)
#if defined(KYTY_FEX_TEST_HOOKS) && defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 if(registry_probe_tag) RegistryRawAcquire();
#endif
 PublishOwner();
}
void RegistryMutex::PublishOwner() {
 const auto* participant=rendezvous_current;
 const uint64_t phase=participant ? participant->phase.load(std::memory_order_acquire) : 4;
 ++sequence_guest;
 tid_guest.store(PthreadCurrentToken()); hle_guest.store(call_hle_guest); incarnation_guest.store(participant ? participant->incarnation : 0);
 // Bit 0 is ownership, bits 1-3 the acquisition phase, bits 4-5 exclusive/released E, bits 8+ dispatch depth.
 state_guest.store(1 | (phase<<1) | (uint64_t(epoch_exclusive_guest)<<4) | (uint64_t(epoch_released_guest)<<5) | (uint64_t(epoch_depth_guest)<<8));
 ++sequence_guest;
}
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS) && defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
// Immutable installation while the fixture's child/coordinator exist; no State or participant is borrowed by control.
RegistryProbe* registry_probe=nullptr;
void (*registry_probe_unhold)()=nullptr;
struct RegistryHook {
 RegistryProbe& c;
 int saved_errno=errno;
 explicit RegistryHook(RegistryProbe& control):c(control) { c.hooks_live.fetch_add(1,std::memory_order_acq_rel); }
 ~RegistryHook() { c.hooks_live.fetch_sub(1,std::memory_order_release); errno=saved_errno; }
};
bool RegistryLatch(RegistryProbe& c,const std::atomic<uint64_t>& latch) {
 const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
 while(!latch.load(std::memory_order_acquire)) {
  if(c.cancel.load(std::memory_order_acquire)) return false;
  if(std::chrono::steady_clock::now()>=deadline) { c.failures.fetch_or(1); c.cancel.store(1,std::memory_order_release); return false; }
  std::this_thread::yield(); // TEST-only latch, never an acquisition retry.
 }
 return !c.cancel.load(std::memory_order_acquire);
}
void RegistryRawAcquire() {
 auto& c=*registry_probe_tag;
 RegistryHook hook(c);
 const auto* p=rendezvous_current; // Own TLS participant; never exported or dereferenced by another thread.
 c.raw_token.store(PthreadCurrentToken()); c.raw_incarnation.store(p ? p->incarnation : 0); c.raw_hle.store(call_hle_guest);
 c.raw_site.store(1); c.raw_waiting.store(0); c.raw_phase.store(p ? p->phase.load(std::memory_order_acquire) : 4);
 c.raw_epoch_depth.store(epoch_depth_guest); c.raw_epoch_released.store(epoch_released_guest); c.raw_epoch_exclusive.store(epoch_exclusive_guest);
 c.raw_owned.store(1,std::memory_order_release);
 (void)RegistryLatch(c,c.probe_sampled);
}
struct RegistryCondTag {
 RegistryProbe* previous=registry_probe_tag;
 RegistryProbe* selected=nullptr;
 explicit RegistryCondTag(bool waiting) {
  auto* c=registry_probe;
  if(c && !waiting && c->token.load(std::memory_order_acquire)==PthreadCurrentToken() && !c->cancel.load(std::memory_order_acquire) && c->armed.exchange(0,std::memory_order_acq_rel)) {
   selected=c; selected->hooks_live.fetch_add(1,std::memory_order_acq_rel); registry_probe_tag=c;
  }
 }
 ~RegistryCondTag() { registry_probe_tag=previous; if(selected) selected->hooks_live.fetch_sub(1,std::memory_order_release); }
};
void RegistrySample(const RegistryOwner& owner,const RendezvousExclusive& rendezvous);
void RegistryBeforeProbe(const RendezvousExclusive& rendezvous) {
 auto* control=registry_probe;
 if(!control || control->before.exchange(1,std::memory_order_acq_rel)) return;
 auto& c=*control; RegistryHook hook(c);
 c.main_token.store(PthreadCurrentToken()); c.main_incarnation.store(rendezvous_current ? rendezvous_current->incarnation : 0); c.main_hle.store(call_hle_guest);
 c.main_epoch_depth.store(epoch_depth_guest); c.main_epoch_exclusive.store(epoch_exclusive_guest); c.main_ranks.store(lock_ranks); c.generation.store(rendezvous.generation);
 const auto member=std::find_if(rendezvous.members.begin(),rendezvous.members.end(),[&](const auto& m) { return m.token==c.token.load(std::memory_order_acquire); });
 // The rendezvous owns this shared_ptr through the failed probe and its eventual release; no registry lookup is needed.
 const auto participant=member==rendezvous.members.end() ? std::shared_ptr<RendezvousParticipant>{} : member->participant;
 if(!participant || participant->incarnation!=member->incarnation || participant->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Parked) || participant->ack.load(std::memory_order_acquire)!=rendezvous.generation || participant->request_incarnation.load(std::memory_order_acquire)!=member->incarnation || participant->release.load(std::memory_order_acquire)==rendezvous.generation || !rendezvous.held || !epoch_exclusive_guest || epoch_depth_guest!=0 || (lock_ranks&~1u)) { c.failures.fetch_or(2); c.cancel.store(1,std::memory_order_release); }
 if(!c.cancel.load(std::memory_order_acquire)) c.armed.store(1,std::memory_order_release);
 registry_probe_unhold();
 if(RegistryLatch(c,c.raw_owned)) c.raw_owned_before_probe.store(1,std::memory_order_release);
 RegistrySample(child_registry_mutex.OwnerGuest(),rendezvous);
 c.preimages_before_release.store(c.preimages && c.preimages(),std::memory_order_release);
 c.wait_start_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
 c.acquisition_started.store(1,std::memory_order_release);
}
void RegistrySample(const RegistryOwner& owner,const RendezvousExclusive& rendezvous) {
 auto* control=registry_probe;
 if(!control || !control->before.load(std::memory_order_acquire)) return;
 auto& c=*control; RegistryHook hook(c);
 c.snapshot_sequence.store(owner.sequence); c.snapshot_stable.store(owner.stable); c.snapshot_state.store(owner.state);
 c.snapshot_token.store(owner.tid); c.snapshot_incarnation.store(owner.incarnation); c.snapshot_hle.store(owner.hle); c.generation.store(rendezvous.generation);
 const auto member=std::find_if(rendezvous.members.begin(),rendezvous.members.end(),[&](const auto& m) { return m.token==c.token.load(std::memory_order_acquire); });
 const auto participant=member==rendezvous.members.end() ? std::shared_ptr<RendezvousParticipant>{} : member->participant;
 if(participant) {
  c.participant_token.store(participant->token); c.participant_incarnation.store(participant->incarnation); c.participant_phase.store(participant->phase.load(std::memory_order_acquire));
  c.request.store(participant->request.load(std::memory_order_acquire)); c.request_incarnation.store(participant->request_incarnation.load(std::memory_order_acquire));
  c.ack.store(participant->ack.load(std::memory_order_acquire)); c.release.store(participant->release.load(std::memory_order_acquire)); c.departed.store(participant->departed.load(std::memory_order_acquire));
 } else { c.failures.fetch_or(4); c.cancel.store(1,std::memory_order_release); }
}
void RegistryAcquired(const RendezvousExclusive& rendezvous) {
 auto* control=registry_probe;
 if(!control || !control->before.load(std::memory_order_acquire)) return;
 auto& c=*control; RegistryHook hook(c);
 c.acquired.store(1,std::memory_order_release);
 c.wait_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()-c.wait_start_ns.load());
 const auto member=std::find_if(rendezvous.members.begin(),rendezvous.members.end(),[&](const auto& m) { return m.token==c.token.load(std::memory_order_acquire); });
 const auto participant=member==rendezvous.members.end() ? std::shared_ptr<RendezvousParticipant>{} : member->participant;
 if(RegistryLatch(c,c.raw_released) && participant) {
  const auto release=participant->release.load(std::memory_order_acquire); c.release_after_raw.store(release);
  c.raw_released_before_rendezvous_release.store(rendezvous.held && epoch_exclusive_guest && release!=rendezvous.generation,std::memory_order_release);
 }
}
#endif
#include "guestKernelSema.inc.h"
#include "registryReaders.inc.h"
#if defined(KYTY_FEX_GUEST)
#endif
#include "guestRead.inc.h"
#include "guestKernelCreateSema.inc.h"
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
using SetFlipCallerCheck=std::array<char,sizeof("vm(18446744073709551615,18446744073709551615)")>;
const char* SetFlipGuest(const RendezvousExclusive* caller_epoch,uint64_t rsp,uint64_t return_address,const SysvCall& call,uint64_t* result,SetFlipCallerCheck& caller_check);
const char* MapNamedFlexibleCall(const RendezvousExclusive& rendezvous,uint64_t rsp,SysvCall& call,bool anonymous);
const char* SystemEventCall(const Import& import,SysvCall& call,const RendezvousExclusive* rendezvous,uint64_t rsp,uint64_t body);
const char* OwnedOutputCall(const RendezvousExclusive* authority,uint64_t rsp,uint64_t body,uint64_t output,uint64_t bytes,bool& entered,const std::function<const char*(uint64_t)>& terminal,const std::function<const char*(const char*)>& completed,Libs::LibKernel::Memory::CommandOriginGuest origin,bool yield_epoch=false);
const char* HttpEpollCall(const Import& import,SysvCall& call,const RendezvousExclusive* rendezvous,uint64_t rsp,uint64_t body);
const char* AgcFusedSizeCall(const Import& import,SysvCall& call,const RendezvousExclusive* rendezvous,uint64_t rsp,uint64_t body);
const char* AgcFuseHalvesCall(const Import& import,SysvCall& call,const RendezvousExclusive* rendezvous,uint64_t rsp,uint64_t body);
#endif
thread_local const RendezvousExclusive* init_rendezvous=nullptr;
thread_local bool init_teardown=false;
const char* InitMemoryEffect(uint64_t address,uint64_t size,bool elf,uint64_t own_page,bool output,const std::function<const char*()>& effect);
const char* InitContextGuest();
bool InitCode(uint64_t address,uint64_t size);
#endif
#if defined(KYTY_IME_KEYBOARD_BRIDGE)
const char* KeyboardCall(const Import& import,SysvCall& call);
void KeyboardFinish();
#endif
#include "guestMprotect.inc.h"
#include "guestRangeName.inc.h"
#include "guestEnvironment.inc.h"
#include "guestAtexit.inc.h"
#if defined(KYTY_FEX_TEST_HOOKS)
// child-caller native entry witness: the real adapter call point of the dispatcher counts the entries of one watched HLE (by
// default PthreadSetaffinity, whose bridge must never reach it); join test points of the affinity race (no product lock held).
std::mutex native_watch_mutex;
std::string native_watch="LibKernel::PthreadSetaffinity";
std::atomic<uint64_t> native_entries{0};
void NativeEntry(const std::string& name) { std::lock_guard lock(native_watch_mutex); if(name==native_watch) ++native_entries; }
void (*join_hook)(unsigned point,uint64_t token)=nullptr;
#endif
#include "guestUsleep.inc.h"

#if defined(KYTY_FEX_GUEST)
void ReleaseAgcDefaultsPage(uint64_t guest,const char* phase) {
 bool freed=false;
#if defined(KYTY_FEX_GUEST)
 State* const owner=g;
 const char* error=InitMemoryEffect(guest,0x4000,false,guest,false,[&]() -> const char* {
  if(!Libs::LibKernel::Memory::PrivateRuntimePage(guest)) return "AGC_DEFAULTS_FREE_OWNERSHIP";
  // Already on the closed CP lane (or CPU-only fixture); Free's Unmap takes no queue wait here.
  freed=owner->options.free_guest && owner->options.free_guest(guest,0x4000);
  if(freed) {
   if(owner->agc_defaults_mapping==guest) owner->agc_defaults_mapping=0;
   if(owner->agc_internal_defaults_mapping==guest) owner->agc_internal_defaults_mapping=0;
  }
  return freed ? nullptr : "AGC_DEFAULTS_FREE_FAILED";
 });
 if(error) Trace("AGC_DEFAULTS_FREE_REFUSED phase=%s reason=%s",phase,error);
#endif
 if(!freed) { Trace("AGC_DEFAULTS_FREE_FAILED phase=%s guest=%llx size=4000 retry=0",phase,(unsigned long long)guest); std::fflush(nullptr); _exit(76); }
 Trace("AGC_DEFAULTS_RELEASE phase=%s guest=%llx size=4000",phase,(unsigned long long)guest);
}

const char* AgcRegisterDefaultsCall(const Import& import,SysvCall& call) {
 call.rax=0;
 if(uint32_t(call.gp[0])!=13) return "AGC_DEFAULTS_VERSION";
#if defined(KYTY_FEX_GUEST)
 namespace M=Libs::LibKernel::Memory;
 if(const auto error=InitContextGuest()) return error;
 State* const owner=g;
 const bool internal=import.dbg_name=="Gen5::AgcGetRegisterDefaults2Internal";
 auto& mapping=internal ? owner->agc_internal_defaults_mapping : owner->agc_defaults_mapping;
 if(!owner->options.alloc_guest || !owner->options.free_guest) return "AGC_DEFAULTS_STORAGE_LIFECYCLE";
 uint64_t guest=0; bool cached=false;
 {
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
  guest=mapping; cached=guest!=0;
 }
 bool fresh=false;
 if(!cached) {
  if(!M::BeginCreateVm()) return "AGC_DEFAULTS_ALLOC_BUSY";
  struct AllocationEnd { ~AllocationEnd() { M::RuntimeAllocation(false); M::EndCreateVm(); } } end;
  M::RuntimeAllocation(true,true);
  try { guest=owner->options.alloc_guest(0x4000); } catch(const std::bad_alloc&) { return "AGC_DEFAULTS_ALLOC"; }
  if(!guest) return "AGC_DEFAULTS_ALLOC";
  // Fresh Private ownership, not a plausible returned address, is the sole authority to rollback/free.
  fresh=M::FreshRuntimePage(guest);
  if(!fresh) return "AGC_DEFAULTS_STORAGE";
 }
 const char* error=InitMemoryEffect(guest,0x4000,false,cached ? guest : 0,false,[&]() -> const char* {
  if(!M::PrivateRuntimePage(guest) || mapping!=(cached ? guest : 0)) return "AGC_DEFAULTS_STORAGE";
  const uint64_t other=internal ? owner->agc_defaults_mapping : owner->agc_internal_defaults_mapping;
  if(other==guest) return "AGC_DEFAULTS_STORAGE";
  uint64_t host=0;
  if(!HlePointer(guest,0x4000,!cached,&host)) return "AGC_DEFAULTS_STORAGE";
  SysvCall native=call; native.memory_base=0; native.guest_args=false;
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  if(native.unsupported) return native.unsupported;
  std::array<uint8_t,0x4000> image{};
  const auto image_fn=internal ? Libs::Graphics::Agc::AgcRegisterDefaultsInternal13Image : Libs::Graphics::Agc::AgcRegisterDefaultsPublic13Image;
  if(const char* invalid=image_fn(reinterpret_cast<const void*>(native.rax),guest,cached ? nullptr : &image)) return invalid;
  if(!cached) {
   if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(image.data()),image.size())!=KERN_SUCCESS) return "AGC_DEFAULTS_COPY";
   mapping=guest;
  }
  return nullptr;
 });
 if(error) { if(fresh) ReleaseAgcDefaultsPage(guest,"rollback"); return error; }
 call.rax=guest;
 Trace("AGC_DEFAULTS_%s13 guest=%llx size=4000 cached=%d",internal ? "INTERNAL" : "PUBLIC",(unsigned long long)guest,int(cached));
 return nullptr;
#else
 return "AGC_DEFAULTS_PREREQUISITES_DISABLED";
#endif
}
#endif

#if defined(KYTY_FEX_GUEST)
using UdsEvent=Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEvent;
using UdsProperty=Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObject;
using UdsArray=Libs::LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArray;
std::mutex uds_event_mutex;
std::unordered_map<uint64_t,std::unique_ptr<UdsArray>> uds_arrays;
std::unordered_map<uint64_t,std::unique_ptr<UdsEvent>> uds_events;
// Owner keys of nameless holders that only carry a standalone property object (the guest sees key+1).
std::unordered_set<uint64_t> uds_standalone;
uint64_t next_uds_event=kUdsEventTokenBase;
// UDS bridges copy under the dispatch epoch and the fiber memory guard, which the CP may need to progress: never serve
// a GPU-watched page (an unbounded CP wait), never fall back to the CP after a Mach failure and never memcpy. A watched,
// unmapped or reprotected page refuses the call. expected_host revalidates an output checked earlier.
const char* UdsCopy(uint64_t guest,void* cell,size_t bytes,bool write,uint64_t expected_host=0) {
 uint64_t host=0; mach_vm_size_t got=0;
 if(!HlePointerForOutput(guest,bytes,write,&host,RetainedOutput::Foreign,false) || (expected_host!=0 && host!=expected_host)) return "UDS_GUEST_MEMORY";
 if(!write) return mach_vm_read_overwrite(mach_task_self(),host,bytes,reinterpret_cast<mach_vm_address_t>(cell),&got)==KERN_SUCCESS && got==bytes ? nullptr : "UDS_GUEST_COPY";
 if(mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(cell),mach_msg_type_number_t(bytes))!=KERN_SUCCESS) return "UDS_GUEST_COPY";
 return nullptr;
}
// NUL-terminated guest string; *limit when 4096 bytes hold no NUL. Throws std::bad_alloc like the callers expect.
bool UdsString(uint64_t guest,std::string& out,bool* limit) {
 *limit=false;
 // shortcut: strings allow 4096 bytes including NUL, enlarge only for an observed longer input.
 for(uint64_t i=0;i<4096;++i) {
  char byte=0;
  if(guest>UINT64_MAX-i || UdsCopy(guest+i,&byte,1,false)) return false;
  if(byte==0) return true;
  out.push_back(byte);
 }
 *limit=true;
 return false;
}
#if defined(KYTY_FEX_GUEST)
const char* CheckHleOutputResources(uint64_t out,uint64_t bytes,uint64_t rsp,const char* fiber_error);
// Caller holds child_registry_mutex and the fiber memory guard. One eight-byte UDS token output: OpUdsCreateEvent inventory, then the
// HLE return cell, fiber canary/terminal and thread return cells (virtual overlap and Direct aliases), then rights.
const char* UdsOutput(uint64_t out,uint64_t rsp,uint64_t* host) {
 if(!Common::GuestMemory::Valid(out,8)) return "UDS_OUTPUT_BOUNDS";
 const char* branch=nullptr;
 if(ActiveCodeGuest(out,8,&branch)) return "UDS_OUTPUT_CODE_REFUSED";
 const InventoryEntry* hit=nullptr;
 if(const char* error=InventoryOutput(OpUdsCreateEvent,out,8,{},&hit)) { if(hit) InventoryRefusal(OpUdsCreateEvent,out,8,*hit); return error; }
 if(const char* error=CheckHleOutputResources(out,8,rsp,"UDS_OUTPUT_FIBER")) return error;
 return HlePointerForOutput(out,8,true,host,RetainedOutput::Foreign,false) ? nullptr : "UDS_OUTPUT";
}
#endif
const char* UdsArraySetStringCall(const Import& import,SysvCall& call) {
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 std::string value;
 try {
  {
#if defined(KYTY_FEX_GUEST)
   Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
   // Native logs value before checking either NULL argument.
   if(call.gp[1]!=0) {
    bool limit=false;
    if(!UdsString(call.gp[1],value,&limit)) return limit ? "UDS_ARRAY_SET_STRING_VALUE_LIMIT" : "UDS_ARRAY_SET_STRING_VALUE";
    native.gp[1]=reinterpret_cast<uint64_t>(value.c_str());
   }
  }
  std::lock_guard objects(uds_event_mutex);
  if(call.gp[0]!=0) {
   const auto it=uds_arrays.find(call.gp[0]);
   if(it==uds_arrays.end() || !it->second) return "UDS_ARRAY_SET_STRING_TOKEN";
   native.gp[0]=reinterpret_cast<uint64_t>(it->second.get());
  }
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
 } catch(const std::bad_alloc&) { return "UDS_ARRAY_SET_STRING_ALLOC"; }
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
const char* UdsSetArrayCall(const Import& import,SysvCall& call,uint64_t rsp) {
 static_assert(sizeof(UdsArray*)==8,"UDS array output is an eight-byte token cell");
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 UdsArray* array=nullptr;
 native.gp[2]=0; native.gp[3]=call.gp[3] ? reinterpret_cast<uint64_t>(&array) : 0;
 std::string key;
 try {
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  // Native logs key before its NULL checks.
  if(call.gp[1]!=0) {
   bool limit=false;
   if(!UdsString(call.gp[1],key,&limit)) return limit ? "UDS_SET_ARRAY_KEY_LIMIT" : "UDS_SET_ARRAY_KEY";
   native.gp[1]=reinterpret_cast<uint64_t>(key.c_str());
  }
 } catch(const std::bad_alloc&) { return "UDS_SET_ARRAY_KEY_ALLOC"; }
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 // NULL errors never follow value or write value_ptr in the native implementation.
 if(call.gp[0]==0 || call.gp[1]==0) {
  std::lock_guard objects(uds_event_mutex);
  if(call.gp[0]!=0) {
   const auto it=uds_events.find(call.gp[0]-1);
   if(it==uds_events.end() || !it->second) return "UDS_SET_ARRAY_PROPERTY_TOKEN";
   native.gp[0]=reinterpret_cast<uint64_t>(&it->second->properties);
  }
  try { invoke(); } catch(const std::bad_alloc&) { return "UDS_SET_ARRAY_NATIVE_ALLOC"; }
  return nullptr;
 }
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0,output_host=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child && call.gp[3]!=0) {
  if(!own_known) return "INVENTORY_UNPROVEN";
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(call.gp[3]!=0) {
  if(const char* error=UdsOutput(call.gp[3],rsp,&output_host)) return error;
 }
 std::lock_guard objects(uds_event_mutex);
 const auto event=uds_events.find(call.gp[0]-1);
 if(event==uds_events.end() || !event->second) return "UDS_SET_ARRAY_PROPERTY_TOKEN";
 native.gp[0]=reinterpret_cast<uint64_t>(&event->second->properties);
 if(call.gp[2]!=0) {
  const auto source=uds_arrays.find(call.gp[2]);
  if(source==uds_arrays.end() || !source->second) return "UDS_SET_ARRAY_VALUE_TOKEN";
  native.gp[2]=reinterpret_cast<uint64_t>(source->second.get());
 }
 const bool creates=call.gp[2]==0 && call.gp[3]!=0;
 uint64_t token=call.gp[2];
 if(creates) {
  if(next_uds_event>UINT64_MAX-3 || ((next_uds_event+3)>>24)!=(kUdsEventTokenBase>>24)) return "UDS_SET_ARRAY_TOKEN_EXHAUSTED";
  token=next_uds_event+2;
  try { if(!uds_arrays.emplace(token,nullptr).second) return "UDS_SET_ARRAY_TOKEN_COLLISION"; }
  catch(const std::bad_alloc&) { return "UDS_SET_ARRAY_MAP_ALLOC"; }
 }
 try { invoke(); }
 catch(const std::bad_alloc&) { if(creates) { delete array; uds_arrays.erase(token); } return "UDS_SET_ARRAY_NATIVE_ALLOC"; }
 if(creates) uds_arrays.find(token)->second.reset(array);
 if(native.unsupported!=nullptr || native.rax!=0) { if(creates) uds_arrays.erase(token); return nullptr; }
 if(call.gp[3]==0) return nullptr;
 if(array==nullptr || (!creates && reinterpret_cast<uint64_t>(array)!=native.gp[2])) { if(creates) uds_arrays.erase(token); return "UDS_SET_ARRAY_NATIVE_RESULT"; }
 // Arrays are independent native allocations. Keep their owners even if publication later fails.
 if(creates) next_uds_event=token;
 if(UdsCopy(call.gp[3],&token,8,true,output_host)) return "UDS_SET_ARRAY_COPY";
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* UdsSetStringCall(const Import& import,SysvCall& call,bool string_value=true) {
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 std::string strings[2];
 try {
  {
#if defined(KYTY_FEX_GUEST)
   Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
   // Native logs both strings before checking NULL arguments.
   for(unsigned slot=1;slot<=(string_value ? 2u : 1u);++slot) if(call.gp[slot]!=0) {
    bool limit=false;
    if(!UdsString(call.gp[slot],strings[slot-1],&limit)) return limit ? slot==1 ? "UDS_SET_STRING_KEY_LIMIT" : "UDS_SET_STRING_VALUE_LIMIT" : slot==1 ? "UDS_SET_STRING_KEY" : "UDS_SET_STRING_VALUE";
    native.gp[slot]=reinterpret_cast<uint64_t>(strings[slot-1].c_str());
   }
  }
  std::lock_guard objects(uds_event_mutex);
  if(call.gp[0]!=0) {
   const auto it=uds_events.find(call.gp[0]-1);
   if(it==uds_events.end() || !it->second) return "UDS_SET_STRING_PROPERTY_TOKEN";
   native.gp[0]=reinterpret_cast<uint64_t>(&it->second->properties);
  }
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
 } catch(const std::bad_alloc&) { return "UDS_SET_STRING_ALLOC"; }
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
const char* UdsDestroyEventCall(const Import& import,SysvCall& call) {
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 std::lock_guard objects(uds_event_mutex);
 if(call.gp[0]!=0) {
  const auto it=uds_events.find(call.gp[0]);
  // A standalone property holder is internal: never an event.
  if(it==uds_events.end() || !it->second || uds_standalone.contains(call.gp[0])) return "UDS_DESTROY_EVENT_TOKEN";
  // Native deletes the event. Retire both tokens before transfer, even if the adapter later reports failure.
  native.gp[0]=reinterpret_cast<uint64_t>(it->second.release());
  uds_events.erase(it);
 }
#if defined(KYTY_FEX_TEST_HOOKS)
 NativeEntry(import.dbg_name);
#endif
 try { HleAdapterCall(import,&native); }
 catch(const std::bad_alloc&) { return "UDS_DESTROY_EVENT_NATIVE_ALLOC"; }
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
const char* UdsPostEventCall(const Import& import,SysvCall& call) {
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 const auto invoke=[&]() -> const char* {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  try { HleAdapterCall(import,&native); }
  catch(const std::bad_alloc&) { return "UDS_POST_EVENT_NATIVE_ALLOC"; }
  call.rax=native.rax; call.unsupported=native.unsupported;
  return nullptr;
 };
 if(call.gp[2]==0) return invoke();
 // Keep the owner alive through native trophy locking and synchronous file writes.
 std::lock_guard objects(uds_event_mutex);
 const auto it=uds_events.find(call.gp[2]);
 // A standalone property holder is internal: never an event.
 if(it==uds_events.end() || !it->second || uds_standalone.contains(call.gp[2])) return "UDS_POST_EVENT_TOKEN";
 native.gp[2]=reinterpret_cast<uint64_t>(it->second.get());
 return invoke();
}
const char* UdsCreateEventCall(const Import& import,SysvCall& call,uint64_t rsp) {
 static_assert(sizeof(UdsEvent*)==8 && sizeof(UdsProperty*)==8 && sizeof(uint64_t)==8,"UDS guest pointer cells are eight bytes");
 UdsEvent* event=nullptr;
 UdsProperty* property=nullptr;
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 native.gp[1]=0; native.gp[2]=call.gp[2] ? reinterpret_cast<uint64_t>(&event) : 0; native.gp[3]=call.gp[3] ? reinterpret_cast<uint64_t>(&property) : 0;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 // Native returns before following any argument when either required pointer is NULL.
 if(call.gp[0]==0 || call.gp[2]==0) { native.gp[0]=call.gp[0] ? reinterpret_cast<uint64_t>("") : 0; invoke(); return nullptr; }
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child) {
  if(!own_known) { Trace("REFUSAL_CAUSE branch=inventory_unproven_principal_stack op=OpUdsCreateEvent"); return "INVENTORY_UNPROVEN"; }
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 struct Output { uint64_t address,host,token; };
 Output outputs[]={{call.gp[2],0,0},{call.gp[3],0,0}};
 for(auto& out:outputs) if(out.address!=0) {
  if(const char* error=UdsOutput(out.address,rsp,&out.host)) return error;
 }
 if(outputs[1].address!=0) {
  const Libs::LibKernel::Memory::FiberProtectedRange first{outputs[0].address,8,"event_output"};
  if(outputs[0].address<outputs[1].address+8 && outputs[1].address<outputs[0].address+8) return "UDS_CREATE_EVENT_OUTPUT_OVERLAP";
  const long alias=Libs::LibKernel::Memory::DirectAliasEntry(outputs[1].address,8,&first,1);
  if(alias==-2) return "INVENTORY_UNPROVEN";
  if(alias>=0) return "UDS_CREATE_EVENT_OUTPUT_OVERLAP";
 }
 std::string name;
 try {
  bool limit=false;
  if(!UdsString(call.gp[0],name,&limit)) return limit ? "UDS_CREATE_EVENT_NAME_LIMIT" : "UDS_CREATE_EVENT_NAME";
 } catch(const std::bad_alloc&) { return "UDS_CREATE_EVENT_NAME_ALLOC"; }
 native.gp[0]=reinterpret_cast<uint64_t>(name.c_str());
 std::lock_guard objects(uds_event_mutex);
 if(call.gp[1]!=0) {
  const auto it=uds_events.find(call.gp[1]-1);
  if(it==uds_events.end() || !it->second) return "UDS_CREATE_EVENT_PROPERTY_TOKEN";
  native.gp[1]=reinterpret_cast<uint64_t>(&it->second->properties);
 }
 if(next_uds_event>UINT64_MAX-3 || ((next_uds_event+3)>>24)!=(kUdsEventTokenBase>>24)) return "UDS_CREATE_EVENT_TOKEN_EXHAUSTED";
 const uint64_t token=next_uds_event+2;
 try { if(!uds_events.emplace(token,nullptr).second) return "UDS_CREATE_EVENT_TOKEN_COLLISION"; }
 catch(const std::bad_alloc&) { return "UDS_CREATE_EVENT_MAP_ALLOC"; }
 try { invoke(); }
 catch(const std::bad_alloc&) { delete event; uds_events.erase(token); return "UDS_CREATE_EVENT_NATIVE_ALLOC"; }
 auto& owner=uds_events.find(token)->second;
 owner.reset(event);
 if(native.unsupported!=nullptr || native.rax!=0) { uds_events.erase(token); return nullptr; }
 if(event==nullptr || (call.gp[3]!=0 && property!=&event->properties)) { uds_events.erase(token); return "UDS_CREATE_EVENT_NATIVE_RESULT"; }
 next_uds_event=token; outputs[0].token=token; outputs[1].token=token+1;
 // Keep ownership if a later Mach copy fails after an earlier token was published.
 for(auto& out:outputs) if(out.address!=0) {
  if(UdsCopy(out.address,&out.token,8,true,out.host)) return "UDS_CREATE_EVENT_COPY";
 }
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
enum class UdsTokenOp { CreateProperty, CreateArray, ObjectSetObject, ArraySetObject, ArraySetArray };
// Native publishes a raw host `new` or alias pointer through the last argument: publish a registry token instead.
const char* UdsTokenCall(const Import& import,SysvCall& call,UdsTokenOp op,uint64_t rsp) {
 static_assert(sizeof(UdsProperty*)==8 && sizeof(UdsArray*)==8,"UDS guest pointer cells are eight bytes");
 const bool create=op==UdsTokenOp::CreateProperty || op==UdsTokenOp::CreateArray;
 const bool array_value=op==UdsTokenOp::CreateArray || op==UdsTokenOp::ArraySetArray;
 const unsigned out=create ? 0 : op==UdsTokenOp::ObjectSetObject ? 3 : 2, value=out-1;
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 const auto invoke=[&]() -> const char* {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  try { HleAdapterCall(import,&native); } catch(const std::bad_alloc&) { return "UDS_TOKEN_NATIVE_ALLOC"; }
  call.rax=native.rax; call.unsupported=native.unsupported;
  return nullptr;
 };
 // Native returns INVALID_ARGUMENT before following any argument when a required one is NULL.
 if(call.gp[0]==0 || (op==UdsTokenOp::ObjectSetObject && call.gp[1]==0)) { native.gp[0]=native.gp[1]=native.gp[2]=native.gp[3]=0; return invoke(); }
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0,output_host=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child && call.gp[out]!=0) {
  if(!own_known) return "INVENTORY_UNPROVEN";
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(call.gp[out]!=0) {
  if(const char* error=UdsOutput(call.gp[out],rsp,&output_host)) return error;
 }
 std::string key;
 if(op==UdsTokenOp::ObjectSetObject) {
  try {
   bool limit=false;
   if(!UdsString(call.gp[1],key,&limit)) return limit ? "UDS_SET_OBJECT_KEY_LIMIT" : "UDS_SET_OBJECT_KEY";
  } catch(const std::bad_alloc&) { return "UDS_SET_OBJECT_KEY_ALLOC"; }
  native.gp[1]=reinterpret_cast<uint64_t>(key.c_str());
 }
 std::lock_guard objects(uds_event_mutex);
 if(!create) {
  if(op==UdsTokenOp::ObjectSetObject) {
   const auto it=uds_events.find(call.gp[0]-1);
   if(it==uds_events.end() || !it->second) return "UDS_SET_OBJECT_PROPERTY_TOKEN";
   native.gp[0]=reinterpret_cast<uint64_t>(&it->second->properties);
  } else {
   const auto it=uds_arrays.find(call.gp[0]);
   if(it==uds_arrays.end() || !it->second) return "UDS_ARRAY_SET_TOKEN";
   native.gp[0]=reinterpret_cast<uint64_t>(it->second.get());
  }
  if(call.gp[value]!=0) {
   if(array_value) {
    const auto it=uds_arrays.find(call.gp[value]);
    if(it==uds_arrays.end() || !it->second) return "UDS_TOKEN_VALUE_ARRAY";
    native.gp[value]=reinterpret_cast<uint64_t>(it->second.get());
   } else {
    const auto it=uds_events.find(call.gp[value]-1);
    if(it==uds_events.end() || !it->second) return "UDS_TOKEN_VALUE_PROPERTY";
    native.gp[value]=reinterpret_cast<uint64_t>(&it->second->properties);
   }
  }
  // NULL output: native neither allocates nor publishes a host pointer.
  native.gp[out]=0;
  if(const char* error=invoke()) return error;
  if(native.unsupported!=nullptr || native.rax!=0 || call.gp[out]==0) return nullptr;
 }
 // Native aliases a non-NULL value and allocates a fresh unattached object otherwise.
 uint64_t token=create ? 0 : call.gp[value];
 if(token==0) {
  if(next_uds_event>UINT64_MAX-3 || ((next_uds_event+3)>>24)!=(kUdsEventTokenBase>>24)) return "UDS_TOKEN_EXHAUSTED";
  const uint64_t owner=next_uds_event+2;
  try {
   if(array_value) { if(!uds_arrays.emplace(owner,std::make_unique<UdsArray>()).second) return "UDS_TOKEN_COLLISION"; }
   else {
    if(!uds_events.emplace(owner,std::make_unique<UdsEvent>()).second) return "UDS_TOKEN_COLLISION";
    uds_standalone.insert(owner);
   }
  } catch(const std::bad_alloc&) { if(array_value) uds_arrays.erase(owner); else { uds_events.erase(owner); uds_standalone.erase(owner); } return "UDS_TOKEN_ALLOC"; }
  // Keep the owner even if the copy below fails: the token is never reused.
  next_uds_event=owner;
  token=array_value ? owner : owner+1;
 }
 if(UdsCopy(call.gp[out],&token,8,true,output_host)) return "UDS_TOKEN_COPY";
 if(create) { call.rax=0; call.unsupported=nullptr; }
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
// Native deletes its argument: only NULL reaches it. Registry tokens are retired without native deletion.
const char* UdsDestroyTokenCall(const Import& import,SysvCall& call,bool array) {
 if(call.gp[0]==0) {
  SysvCall native=call; native.memory_base=0; native.guest_args=false;
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  try { HleAdapterCall(import,&native); } catch(const std::bad_alloc&) { return "UDS_DESTROY_TOKEN_NATIVE_ALLOC"; }
  call.rax=native.rax; call.unsupported=native.unsupported;
  return nullptr;
 }
 std::lock_guard objects(uds_event_mutex);
 if(array) {
  // Every live array is an independent allocation, which native may delete.
  const auto it=uds_arrays.find(call.gp[0]);
  if(it==uds_arrays.end() || !it->second) return "UDS_DESTROY_ARRAY_TOKEN";
  uds_arrays.erase(it);
 } else {
  // An event's embedded property is a subobject: only standalone holders may be destroyed.
  const uint64_t owner=call.gp[0]-1;
  const auto it=uds_events.find(owner);
  if(it==uds_events.end() || !it->second) return "UDS_DESTROY_PROPERTY_TOKEN";
  if(!uds_standalone.contains(owner)) return "UDS_DESTROY_PROPERTY_BORROWED";
  uds_standalone.erase(owner); uds_events.erase(owner);
 }
 call.rax=0; call.unsupported=nullptr;
 return nullptr;
}
const char* SaveTransferMountCall(const Import& import,SysvCall& call) {
 using namespace Libs::SaveData;
 struct SaveDataTransferringMount mount{};
 SceSaveDataTitleId title{};
 SceSaveDataDirName directory{};
 SaveDataMountResult result{};
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[0]=call.gp[0] ? reinterpret_cast<uint64_t>(&mount) : 0; native.gp[1]=call.gp[1] ? reinterpret_cast<uint64_t>(&result) : 0;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 if(call.gp[0]==0 || call.gp[1]==0) { invoke(); return nullptr; }
 const auto read=[](uint64_t address,void* output,size_t size) { uint64_t host=0; mach_vm_size_t got=0; return HlePointer(address,size,false,&host) && GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(output),&got)==KERN_SUCCESS && got==size; };
 const auto valid=[](const auto& name) { const auto end=std::find(name,name+sizeof(name),'\0'); if(end==name+sizeof(name)) return false; const std::string_view value(name,size_t(end-name)); return !value.empty() && value!="." && value!=".." && value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.@")==std::string_view::npos; };
 uint64_t title_at=0,directory_at=0;
 {
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  if(!read(call.gp[0],&mount,offsetof(SaveDataTransferringMount,fingerprint))) return "SAVE_TRANSFER_MOUNT_HEADER";
  title_at=reinterpret_cast<uint64_t>(mount.title_id); directory_at=reinterpret_cast<uint64_t>(mount.dir_name);
  mount.title_id=title_at ? &title : nullptr; mount.dir_name=directory_at ? &directory : nullptr;
  if(title_at==0 || directory_at==0) { invoke(); return nullptr; }
  if(!read(title_at,title.data,sizeof(title.data))) return "SAVE_TRANSFER_MOUNT_NAMES";
  if(!valid(title.data)) { invoke(); return nullptr; }
  if(!read(directory_at,directory.data,sizeof(directory.data))) return "SAVE_TRANSFER_MOUNT_NAMES";
  if(!valid(directory.data) || mount.user_id<0) { invoke(); return nullptr; }
 }
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child) {
  if(!own_known) { Trace("REFUSAL_CAUSE branch=inventory_unproven_principal_stack op=OpSaveTransferMount"); return "INVENTORY_UNPROVEN"; }
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 const uint64_t output=call.gp[1];
 if(!Common::GuestMemory::Valid(output,sizeof(result))) return "SAVE_TRANSFER_MOUNT_OUTPUT_BOUNDS";
 const char* branch=nullptr;
 if(ActiveCodeGuest(output,sizeof(result),&branch)) return "SAVE_TRANSFER_MOUNT_CODE_REFUSED";
 const InventoryEntry* hit=nullptr;
 if(const char* error=InventoryOutput(OpSaveTransferMount,output,sizeof(result),{},&hit)) { if(hit) InventoryRefusal(OpSaveTransferMount,output,sizeof(result),*hit); return error; }
 const Libs::LibKernel::Memory::FiberProtectedRange inputs[]={{call.gp[0],offsetof(SaveDataTransferringMount,fingerprint),"mount_header"},{title_at,sizeof(title.data),"title"},{directory_at,sizeof(directory.data),"directory"}};
 for(const auto& input:inputs) if(output<input.address+input.size && input.address<output+sizeof(result)) return "SAVE_TRANSFER_MOUNT_INPUT_OVERLAP";
 const long alias=Libs::LibKernel::Memory::DirectAliasEntry(output,sizeof(result),inputs,3);
 if(alias==-2) return "INVENTORY_UNPROVEN";
 if(alias>=0) return "SAVE_TRANSFER_MOUNT_INPUT_OVERLAP";
 uint64_t host=0;
 if(!HlePointer(output,sizeof(result),true,&host)) return "SAVE_TRANSFER_MOUNT_OUTPUT";
 invoke();
 // Native zeroes the result before checking mount state, including its three state errors.
 const bool copied=native.unsupported==nullptr && (native.rax==0 || native.rax==uint64_t(int64_t(SAVE_DATA_ERROR_BUSY)) || native.rax==uint64_t(int64_t(SAVE_DATA_ERROR_MOUNT_FULL)) || native.rax==uint64_t(int64_t(SAVE_DATA_ERROR_NOT_FOUND)));
 if(copied) {
  uint64_t current=0;
  if(!HlePointer(output,sizeof(result),true,&current) || current!=host || GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&result),sizeof(result))!=KERN_SUCCESS) return "SAVE_TRANSFER_MOUNT_COPY";
 }
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* SaveMemorySyncCall(const Import& import,SysvCall& call) {
 using Libs::SaveData::SaveDataMemorySync;
 constexpr auto bytes=offsetof(SaveDataMemorySync,reserved);
 SaveDataMemorySync input{};
 if(call.gp[0]!=0) {
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  uint64_t host=0;
  mach_vm_size_t got=0;
  if(!HlePointer(call.gp[0],bytes,false,&host) || GuestMachRead(host,bytes,reinterpret_cast<mach_vm_address_t>(&input),&got)!=KERN_SUCCESS || got!=bytes) return "SAVE_SYNC_INPUT";
 }
 SysvCall native=call;
 native.memory_base=0; native.guest_args=false;
 native.gp[0]=call.gp[0] ? reinterpret_cast<uint64_t>(&input) : 0;
 {
#if defined(KYTY_FEX_GUEST)
  EpochBlockGuest epoch;
  epoch.Release();
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
 }
 call.rax=native.rax;
 call.unsupported=native.unsupported;
 return nullptr;
}
const char* SaveMemorySet2Call(const Import& import,SysvCall& call) {
 using namespace Libs::SaveData;
 SaveDataMemorySet2 set{};
 std::array<SaveDataMemoryData,5> data{};
 SaveDataParam param{};
 uint8_t empty=0;
 const auto read=[](uint64_t address,void* output,size_t size) { uint64_t host=0; mach_vm_size_t got=0; return HlePointer(address,size,false,&host) && GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(output),&got)==KERN_SUCCESS && got==size; };
 {
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  if(call.gp[0]!=0 && !read(call.gp[0],&set,offsetof(SaveDataMemorySet2,reserved))) return "SAVE_SET2_HEADER";
 }
 const uint64_t descriptors=reinterpret_cast<uint64_t>(set.data),parameter=reinterpret_cast<uint64_t>(set.param);
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[0]=call.gp[0] ? reinterpret_cast<uint64_t>(&set) : 0;
 set.data=descriptors ? data.data() : nullptr; set.param=parameter ? &param : nullptr; set.icon=nullptr;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 // Native rejects these before following any embedded pointer.
 if(call.gp[0]==0 || set.slot_id>=4 || set.data_num>5 || (descriptors==0 && set.data_num!=0) || set.user_id<0) { invoke(); return nullptr; }
#if defined(KYTY_FEX_GUEST)
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 const uint32_t count=descriptors!=0 && set.data_num==0 ? 1 : set.data_num;
 std::array<uint64_t,5> sources{};
 for(uint32_t i=0;i<count;++i) {
  if(descriptors>UINT64_MAX-i*sizeof(SaveDataMemoryData) || !read(descriptors+i*sizeof(SaveDataMemoryData),&data[i],offsetof(SaveDataMemoryData,reserved))) return "SAVE_SET2_DATA_HEADER";
  sources[i]=reinterpret_cast<uint64_t>(data[i].buf);
  data[i].buf=sources[i] ? &empty : nullptr;
  // No native slot can accept this range, so no payload or parameter can be consumed.
  if(sources[i]==0 || data[i].offset<0 || uint64_t(data[i].offset)>SAVE_DATA_MEMORY_MAX_SIZE || data[i].buf_size>SAVE_DATA_MEMORY_MAX_SIZE-uint64_t(data[i].offset)) { invoke(); return nullptr; }
 }
 std::array<std::vector<uint8_t>,5> buffers;
 try {
  for(uint32_t i=0;i<count;++i) {
   buffers[i].resize(data[i].buf_size);
   if(!buffers[i].empty() && !read(sources[i],buffers[i].data(),buffers[i].size())) return "SAVE_SET2_DATA";
   data[i].buf=buffers[i].empty() ? &empty : buffers[i].data();
  }
 } catch(const std::bad_alloc&) { return "SAVE_SET2_ALLOCATION"; }
 if(parameter!=0 && !read(parameter,&param,sizeof(param))) return "SAVE_SET2_PARAM";
 try { invoke(); } catch(const std::bad_alloc&) { return "SAVE_SET2_NATIVE_ALLOCATION"; }
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* SaveMemoryGet2Call(const Import& import,SysvCall& call) {
 using namespace Libs::SaveData;
 SaveDataMemoryGet2 get{};
 SaveDataMemoryData data{};
 SaveDataParam param{};
 SaveDataIcon icon{};
 uint8_t empty=0;
 const auto read=[](uint64_t address,void* output,size_t size) { uint64_t host=0; mach_vm_size_t got=0; return HlePointer(address,size,false,&host) && GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(output),&got)==KERN_SUCCESS && got==size; };
 {
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  if(call.gp[0]!=0 && !read(call.gp[0],&get,sizeof(get))) return "SAVE_GET2_HEADER";
 }
 const uint64_t descriptor=reinterpret_cast<uint64_t>(get.data),parameter=reinterpret_cast<uint64_t>(get.param),image=reinterpret_cast<uint64_t>(get.icon);
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[0]=call.gp[0] ? reinterpret_cast<uint64_t>(&get) : 0;
 get.data=descriptor ? &data : nullptr; get.param=parameter ? &param : nullptr; get.icon=image ? &icon : nullptr;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 // Native rejects these before following any embedded pointer.
 if(call.gp[0]==0 || get.slot_id>=4 || get.user_id<0) { invoke(); return nullptr; }
 {
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  if(descriptor!=0 && !read(descriptor,&data,offsetof(SaveDataMemoryData,reserved))) return "SAVE_GET2_DATA_HEADER";
 }
 const uint64_t destination=reinterpret_cast<uint64_t>(data.buf);
 data.buf=destination ? &empty : nullptr;
 // Every native slot is bounded by this shared maximum; these ranges cannot reach memcpy.
 if(descriptor!=0 && (destination==0 || data.offset<0 || uint64_t(data.offset)>SAVE_DATA_MEMORY_MAX_SIZE || data.buf_size>SAVE_DATA_MEMORY_MAX_SIZE-uint64_t(data.offset))) { invoke(); return nullptr; }
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child) {
  if(!own_known) { Trace("REFUSAL_CAUSE branch=inventory_unproven_principal_stack op=OpSaveMemoryGet2"); return "INVENTORY_UNPROVEN"; }
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(image!=0 && !Common::GuestMemory::Valid(image,offsetof(SaveDataIcon,data_size)+sizeof(icon.data_size))) return "SAVE_GET2_ICON_BOUNDS";
 struct Output { uint64_t address,size,host; const void* bytes; };
 Output outputs[]={{destination,descriptor ? data.buf_size : 0,0,nullptr},{parameter,parameter ? sizeof(param) : 0,0,&param},{image ? image+offsetof(SaveDataIcon,data_size) : 0,image ? sizeof(icon.data_size) : 0,0,&icon.data_size}};
 const Libs::LibKernel::Memory::FiberProtectedRange headers[]={{call.gp[0],sizeof(get),"get_param"},{descriptor,descriptor ? offsetof(SaveDataMemoryData,reserved) : 0,"data_descriptor"}};
 for(auto& out:outputs) if(out.size!=0) {
  if(!Common::GuestMemory::Valid(out.address,out.size)) return "SAVE_GET2_OUTPUT_BOUNDS";
  const char* branch=nullptr;
  if(ActiveCodeGuest(out.address,out.size,&branch)) return "SAVE_GET2_CODE_REFUSED";
  const InventoryEntry* hit=nullptr;
  if(const char* error=InventoryOutput(OpSaveMemoryGet2,out.address,out.size,{},&hit)) { if(hit) InventoryRefusal(OpSaveMemoryGet2,out.address,out.size,*hit); return error; }
  for(const auto& header:headers) if(header.size!=0 && out.address<header.address+header.size && header.address<out.address+out.size) return "SAVE_GET2_HEADER_OVERLAP";
  const long alias=Libs::LibKernel::Memory::DirectAliasEntry(out.address,out.size,headers,descriptor ? 2 : 1);
  if(alias==-2) return "INVENTORY_UNPROVEN";
  if(alias>=0) return "SAVE_GET2_HEADER_OVERLAP";
  if(!HlePointer(out.address,out.size,true,&out.host)) return "SAVE_GET2_OUTPUT";
 }
 std::vector<uint8_t> buffer;
 try { buffer.resize(outputs[0].size); } catch(const std::bad_alloc&) { return "SAVE_GET2_ALLOCATION"; }
 if(descriptor!=0) data.buf=buffer.empty() ? &empty : buffer.data();
 outputs[0].bytes=buffer.data();
 invoke();
 const bool copied=native.unsupported==nullptr && native.rax==0;
 if(copied) for(const auto& out:outputs) if(out.size!=0) {
  uint64_t host=0;
  if(!HlePointer(out.address,out.size,true,&host) || host!=out.host || GuestMachWrite(host,reinterpret_cast<vm_offset_t>(out.bytes),mach_msg_type_number_t(out.size))!=KERN_SUCCESS) return "SAVE_GET2_COPY";
 }
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* ConvertKeyboardTypeCall(const Import& import,SysvCall& call) {
 const uint64_t output=call.gp[1];
 uint32_t local{};
 static_assert(sizeof(local)==4 && sizeof(int32_t)==4 && sizeof(int)==4,"ConvertKeycode guest ABI");
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=output ? reinterpret_cast<uint64_t>(&local) : 0;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 // Native checks NULL before negative user_id; neither error touches output.
 if(output==0 || int32_t(call.gp[0])<0) { invoke(); return nullptr; }
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child) {
  if(!own_known) { Trace("REFUSAL_CAUSE branch=inventory_unproven_principal_stack op=OpConvertKeyboardType"); return "INVENTORY_UNPROVEN"; }
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(!Common::GuestMemory::Valid(output,sizeof(local))) return "CONVERT_KEYBOARD_TYPE_BOUNDS";
 const char* branch=nullptr;
 if(ActiveCodeGuest(output,sizeof(local),&branch)) return "CONVERT_KEYBOARD_TYPE_CODE_REFUSED";
 const InventoryEntry* hit=nullptr;
 if(const char* error=InventoryOutput(OpConvertKeyboardType,output,sizeof(local),{},&hit)) { if(hit) InventoryRefusal(OpConvertKeyboardType,output,sizeof(local),*hit); return error; }
 uint64_t host=0;
 if(!HlePointer(output,sizeof(local),true,&host)) return "CONVERT_KEYBOARD_TYPE_OUTPUT";
 invoke();
 if(native.unsupported==nullptr && native.rax==0 && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&local),sizeof(local))!=KERN_SUCCESS) return "CONVERT_KEYBOARD_TYPE_COPY";
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* PadTriggerStateCall(const Import& import,SysvCall& call) {
 const uint64_t output=call.gp[1];
 Libs::Controller::PadTriggerEffectStateInformation local{};
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=output ? reinterpret_cast<uint64_t>(&local) : 0;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 // Current main checks its routed handle before NULL; neither error touches a guest output.
 const int handle_error=Libs::Controller::PadCheckHandle(int32_t(call.gp[0]));
 if(handle_error!=0) { SetSysvResult(&call,handle_error); return nullptr; }
 if(output==0) { invoke(); return nullptr; }
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child) {
  if(!own_known) { Trace("REFUSAL_CAUSE branch=inventory_unproven_principal_stack op=OpPadTriggerState"); return "INVENTORY_UNPROVEN"; }
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(!Common::GuestMemory::Valid(output,sizeof(local))) return "PAD_TRIGGER_STATE_BOUNDS";
 const char* branch=nullptr;
 if(ActiveCodeGuest(output,sizeof(local),&branch)) return "PAD_TRIGGER_STATE_CODE_REFUSED";
 const InventoryEntry* hit=nullptr;
 if(const char* error=InventoryOutput(OpPadTriggerState,output,sizeof(local),{},&hit)) { if(hit) InventoryRefusal(OpPadTriggerState,output,sizeof(local),*hit); return error; }
 uint64_t host=0;
 if(!HlePointer(output,sizeof(local),true,&host)) return "PAD_TRIGGER_STATE_OUTPUT";
 invoke();
 if(native.unsupported==nullptr && native.rax==0 && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&local),sizeof(local))!=KERN_SUCCESS) return "PAD_TRIGGER_STATE_COPY";
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* PadTriggerEffectCall(const Import& import,SysvCall& call) {
 const uint64_t input=call.gp[1];
 Libs::Controller::PadTriggerEffectParam local{};
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=input ? reinterpret_cast<uint64_t>(&local) : 0;
 const int handle_error=Libs::Controller::PadCheckHandle(int32_t(call.gp[0]));
 if(handle_error!=0) { SetSysvResult(&call,handle_error); return nullptr; }
 // Native checks handle before NULL and reads no input bytes on either error.
 if(input!=0) {
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  uint64_t host=0;
  if(!HlePointer(input,sizeof(local),false,&host)) return "PAD_TRIGGER_EFFECT_INPUT";
  mach_vm_size_t got=0;
  if(GuestMachRead(host,sizeof(local),reinterpret_cast<mach_vm_address_t>(&local),&got)!=KERN_SUCCESS || got!=sizeof(local)) return "PAD_TRIGGER_EFFECT_COPY";
 }
#if defined(KYTY_FEX_TEST_HOOKS)
 NativeEntry(import.dbg_name);
#endif
 HleAdapterCall(import,&native);
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
const char* PadVibrationCall(const Import& import,SysvCall& call) {
 const uint64_t input=call.gp[1];
 Libs::Controller::PadVibrationParam local{};
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=input ? reinterpret_cast<uint64_t>(&local) : 0;
 const int handle_error=Libs::Controller::PadCheckHandle(int32_t(call.gp[0]));
 if(handle_error!=0) { SetSysvResult(&call,handle_error); return nullptr; }
 // Native checks handle before NULL and reads neither byte on either error.
 if(input!=0) {
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  uint64_t host=0;
  if(!HlePointer(input,sizeof(local),false,&host)) return "PAD_VIBRATION_INPUT";
  mach_vm_size_t got=0;
  if(GuestMachRead(host,sizeof(local),reinterpret_cast<mach_vm_address_t>(&local),&got)!=KERN_SUCCESS || got!=sizeof(local)) return "PAD_VIBRATION_COPY";
 }
#if defined(KYTY_FEX_TEST_HOOKS)
 NativeEntry(import.dbg_name);
#endif
 HleAdapterCall(import,&native);
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
const char* PadLightBarCall(const Import& import,SysvCall& call) {
 const uint64_t input=call.gp[1];
 Libs::Controller::PadLightBarParam local{};
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=input ? reinterpret_cast<uint64_t>(&local) : 0;
 const int handle_error=Libs::Controller::PadCheckHandle(int32_t(call.gp[0]));
 if(handle_error!=0) { SetSysvResult(&call,handle_error); return nullptr; }
 // Native checks handle before NULL and reads no input bytes on either error.
 if(input!=0) {
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  uint64_t host=0;
  if(!HlePointer(input,sizeof(local),false,&host)) return "PAD_LIGHT_BAR_INPUT";
  mach_vm_size_t got=0;
  if(GuestMachRead(host,sizeof(local),reinterpret_cast<mach_vm_address_t>(&local),&got)!=KERN_SUCCESS || got!=sizeof(local)) return "PAD_LIGHT_BAR_COPY";
 }
#if defined(KYTY_FEX_TEST_HOOKS)
 NativeEntry(import.dbg_name);
#endif
 HleAdapterCall(import,&native);
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
const char* MouseReadCall(const Import& import,SysvCall& call) {
 const int count=int32_t(call.gp[2]);
 const uint64_t output=call.gp[1],bytes=count>0 ? uint64_t(count)*sizeof(Libs::LibMouse::Mouse::MouseData) : 0;
 Libs::LibMouse::Mouse::MouseData local[64]{};
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=output ? reinterpret_cast<uint64_t>(local) : 0;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 if(int32_t(call.gp[0])<=0 || output==0 || count<=0) { invoke(); return nullptr; }
 // shortcut: positive capacities above 64 STOP; replace the fixed local only when a real caller needs more.
 if(count>64) return "MOUSE_READ_COUNT";
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child) {
  if(!own_known) { Trace("REFUSAL_CAUSE branch=inventory_unproven_principal_stack op=OpMouseRead"); return "INVENTORY_UNPROVEN"; }
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(!Common::GuestMemory::Valid(output,bytes)) return "MOUSE_READ_BOUNDS";
 const char* branch=nullptr;
 if(ActiveCodeGuest(output,bytes,&branch)) return "MOUSE_READ_CODE_REFUSED";
 const InventoryEntry* hit=nullptr;
 if(const char* error=InventoryOutput(OpMouseRead,output,bytes,{},&hit)) { if(hit) InventoryRefusal(OpMouseRead,output,bytes,*hit); return error; }
 uint64_t host=0;
 if(!HlePointer(output,bytes,true,&host)) return "MOUSE_READ_OUTPUT";
 invoke();
 if(native.unsupported!=nullptr || int32_t(native.rax)<0) return nullptr;
 if(native.rax!=0) return "MOUSE_READ_RESULT_RANGE";
 // MouseRead clears the whole capacity even though it returns zero states.
 if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(local),mach_msg_type_number_t(bytes))!=KERN_SUCCESS) return "MOUSE_READ_COPY";
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* PadReadCall(const Import& import,SysvCall& call) {
 const int count=int32_t(call.gp[2]);
 if(count<1 || count>64) return "PAD_READ_COUNT";
 const uint64_t output=call.gp[1],bytes=uint64_t(count)*sizeof(Libs::Controller::PadData);
 Libs::Controller::PadData local[64]{};
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=output ? reinterpret_cast<uint64_t>(local) : 0;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 const int handle_error=Libs::Controller::PadCheckHandle(int32_t(call.gp[0]));
 if(handle_error!=0) { SetSysvResult(&call,handle_error); return nullptr; }
 if(output==0) { invoke(); return nullptr; }
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child) {
  if(!own_known) { Trace("REFUSAL_CAUSE branch=inventory_unproven_principal_stack op=OpPadRead"); return "INVENTORY_UNPROVEN"; }
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(!Common::GuestMemory::Valid(output,bytes)) return "PAD_READ_BOUNDS";
 const char* branch=nullptr;
 if(ActiveCodeGuest(output,bytes,&branch)) return "PAD_READ_CODE_REFUSED";
 const InventoryEntry* hit=nullptr;
 if(const char* error=InventoryOutput(OpPadRead,output,bytes,{},&hit)) { if(hit) InventoryRefusal(OpPadRead,output,bytes,*hit); return error; }
 uint64_t host=0;
 if(!HlePointer(output,bytes,true,&host)) return "PAD_READ_OUTPUT";
 invoke();
 if(native.unsupported!=nullptr || int32_t(native.rax)<0) return nullptr;
 if(native.rax<1 || native.rax>uint64_t(count)) return "PAD_READ_RESULT_RANGE";
 // Native clears the whole capacity, including entries beyond its returned count.
 if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(local),mach_msg_type_number_t(bytes))!=KERN_SUCCESS) return "PAD_READ_COPY";
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* PadInfoCall(const Import& import,SysvCall& call) {
 const uint64_t output=call.gp[1];
 Libs::Controller::PadControllerInformation local{};
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=output ? reinterpret_cast<uint64_t>(&local) : 0;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 // Current main checks its routed handle before NULL; neither error touches a guest output.
 const int handle_error=Libs::Controller::PadCheckHandle(int32_t(call.gp[0]));
 if(handle_error!=0) { SetSysvResult(&call,handle_error); return nullptr; }
 if(output==0) { invoke(); return nullptr; }
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child) {
  if(!own_known) { Trace("REFUSAL_CAUSE branch=inventory_unproven_principal_stack op=OpPadInfo"); return "INVENTORY_UNPROVEN"; }
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(!Common::GuestMemory::Valid(output,sizeof(local))) return "PAD_INFO_BOUNDS";
 const char* branch=nullptr;
 if(ActiveCodeGuest(output,sizeof(local),&branch)) return "PAD_INFO_CODE_REFUSED";
 const InventoryEntry* hit=nullptr;
 if(const char* error=InventoryOutput(OpPadInfo,output,sizeof(local),{},&hit)) { if(hit) InventoryRefusal(OpPadInfo,output,sizeof(local),*hit); return error; }
 uint64_t host=0;
 if(!HlePointer(output,sizeof(local),true,&host)) return "PAD_INFO_OUTPUT";
 invoke();
 if(native.unsupported==nullptr && native.rax==0 && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&local),sizeof(local))!=KERN_SUCCESS) return "PAD_INFO_COPY";
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* NpAccountIdCall(const Import& import,SysvCall& call) {
 const uint64_t output=call.gp[1];
 if(output==0) return "NP_ACCOUNT_ID_NULL";
 if(output%alignof(uint64_t)!=0) return "NP_ACCOUNT_ID_ALIGNMENT";
 static_assert(sizeof(int)==4 && sizeof(uint64_t)==8 && alignof(uint64_t)==8,"NpGetAccountIdA ABI");
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child) {
  if(!own_known) return "INVENTORY_UNPROVEN";
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(!Common::GuestMemory::Valid(output,8)) return "NP_ACCOUNT_ID_BOUNDS";
 const char* branch=nullptr;
 if(ActiveCodeGuest(output,8,&branch)) return "NP_ACCOUNT_ID_CODE_REFUSED";
 const InventoryEntry* hit=nullptr;
 if(const char* error=InventoryOutput(OpNpAccountId,output,8,{},&hit)) { if(hit) InventoryRefusal(OpNpAccountId,output,8,*hit); return error; }
 uint64_t host=0;
 if(!HlePointer(output,8,true,&host)) return "NP_ACCOUNT_ID_OUTPUT";
 uint64_t local=0;
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=reinterpret_cast<uint64_t>(&local);
 HleAdapterCall(import,&native);
 call.rax=native.rax; call.unsupported=native.unsupported;
 if(native.unsupported!=nullptr) return native.unsupported;
 // This native error follows its output store, so success-only copyout would lose an observable write.
 if(native.rax!=uint64_t(int64_t(-2141913082))) return "NP_ACCOUNT_ID_NATIVE_RESULT";
 if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&local),8)!=KERN_SUCCESS) return "NP_ACCOUNT_ID_COPY";
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* UserVibrationCall(const Import& import,SysvCall& call) {
 const uint64_t output=call.gp[1];
 alignas(int32_t) int32_t local=0;
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=output ? reinterpret_cast<uint64_t>(&local) : 0;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 // Native orders NULL before user, so neither error inspects the guest output.
 // Current main resolves all logged-in players. It writes only this local scalar before guest admission.
 invoke();
 if(output==0 || native.unsupported!=nullptr || native.rax!=0) return nullptr;
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child) {
  if(!own_known) { Trace("REFUSAL_CAUSE branch=inventory_unproven_principal_stack op=OpUserVibration"); return "INVENTORY_UNPROVEN"; }
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 if(!Common::GuestMemory::Valid(output,4)) return "USER_VIBRATION_BOUNDS";
 const char* branch=nullptr;
 if(ActiveCodeGuest(output,4,&branch)) return "USER_VIBRATION_CODE_REFUSED";
 const InventoryEntry* hit=nullptr;
 if(const char* error=InventoryOutput(OpUserVibration,output,4,{},&hit)) { if(hit) InventoryRefusal(OpUserVibration,output,4,*hit); return error; }
 uint64_t host=0;
 if(!HlePointer(output,4,true,&host)) return "USER_VIBRATION_OUTPUT";
 if(native.unsupported==nullptr && native.rax==0 && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&local),4)!=KERN_SUCCESS) return "USER_VIBRATION_COPY";
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* UserPresetsCall(const Import& import,SysvCall& call) {
 using Libs::UserService::UserServiceGamePresets;
 const uint64_t output=call.gp[1];
 UserServiceGamePresets local{};
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=output ? reinterpret_cast<uint64_t>(&local) : 0;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 // Native tests NULL before user and never touches a non-NULL output for the wrong user.
 // Current main first checks NULL and the routed login state, then zeroes the requested prefix and writes size=40.
 // Running once on a full local zero-sized request preserves its result without touching an invalid user's guest header.
 invoke();
 if(output==0 || native.unsupported!=nullptr || native.rax!=0) return nullptr;
#if defined(KYTY_FEX_GUEST)
 uint64_t own_stack=0,own_size=0;
 const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
 std::lock_guard registry(child_registry_mutex);
 if(!g->child) {
  if(!own_known) { Trace("REFUSAL_CAUSE branch=inventory_unproven_principal_stack op=OpUserPresets"); return "INVENTORY_UNPROVEN"; }
  principal_stack_guest=own_stack; principal_stack_size=own_size;
 }
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 const auto validate=[&](uint64_t bytes,bool write,uint64_t* host) -> const char* {
  if(!Common::GuestMemory::Valid(output,bytes)) return "USER_PRESETS_BOUNDS";
  const char* branch=nullptr;
  if(ActiveCodeGuest(output,bytes,&branch)) return "USER_PRESETS_CODE_REFUSED";
  const InventoryEntry* hit=nullptr;
  if(const char* error=InventoryOutput(OpUserPresets,output,bytes,{},&hit)) { if(hit) InventoryRefusal(OpUserPresets,output,bytes,*hit); return error; }
  return HlePointer(output,bytes,write,host) ? nullptr : write ? "USER_PRESETS_OUTPUT" : "USER_PRESETS_HEADER";
 };
 uint64_t host=0;
 if(const char* error=validate(8,false,&host)) return error;
 mach_vm_size_t got=0;
 uint64_t requested_size=0;
 if(GuestMachRead(host,8,reinterpret_cast<mach_vm_address_t>(&requested_size),&got)!=KERN_SUCCESS || got!=8) return "USER_PRESETS_HEADER";
 const uint64_t n=requested_size==0 || requested_size>sizeof(local) ? sizeof(local) : requested_size;
 const uint64_t footprint=std::max<uint64_t>(8,n);
 if(const char* error=validate(footprint,true,&host)) return error;
 if(native.unsupported==nullptr && native.rax==0 && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&local),mach_msg_type_number_t(footprint))!=KERN_SUCCESS) return "USER_PRESETS_COPY";
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
#endif

// AudioOut2ContextResetParam, with or without bias: native stops the process on a NULL params, otherwise it writes the
// 64-byte AudioOut2ContextParam (4-byte aligned, static_asserted in libAudio2.cpp) and reads or retains nothing. Every
// refusal comes before native. The memory guard keeps the validated protections until native has written; with children
// live (E is held shared by this dispatch, so none can be created meanwhile) the output must also avoid every inventoried
// resource but the caller's own stack (OpResetParamOutput).
const char* AudioOut2ResetParamCall(const Import& import,SysvCall& call) {
 const uint64_t params=call.gp[0];
 if(params==0) return "AUDIOOUT2_RESET_PARAM_NULL";
 if(params%4!=0) return "AUDIOOUT2_RESET_PARAM_ALIGNMENT";
#if defined(KYTY_FEX_GUEST)
 std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
 if(live_children.load()!=0) registry.lock();
#endif
#if defined(KYTY_FEX_GUEST)
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 if(!HlePointer(params,64,true,&native.gp[0])) return "AUDIOOUT2_RESET_PARAM_OUTPUT";
#if defined(KYTY_FEX_GUEST)
 if(registry.owns_lock()) { const InventoryEntry* hit=nullptr; if(const char* error=InventoryOutput(OpResetParamOutput,params,64,{},&hit)) { if(hit) InventoryRefusal(OpResetParamOutput,params,64,*hit); return error; } }
#endif
 HleAdapterCall(import,&native);
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
// AudioOut2ContextQueryMemory, same route and order as ResetParam: native stops the process on either NULL, otherwise reads
// the 64-byte params (only queue_depth) then writes the 8-byte size_t once. Every refusal comes before native. Overlapping
// guest intervals are refused (a physical Direct alias between the two is not looked for: native reads its only input
// before its single write). With children live, neither interval may touch an inventoried resource but the caller's own
// stack (OpQueryMemory): another thread's resources are neither read nor written. *size is the written value, read under the guard.
const char* AudioOut2QueryMemoryCall(const Import& import,SysvCall& call,uint64_t* size) {
 const uint64_t params=call.gp[0],out=call.gp[1];
 if(params==0 || out==0) return "AUDIOOUT2_QUERY_MEMORY_NULL";
 if(params%alignof(uint32_t)!=0 || out%alignof(uint64_t)!=0) return "AUDIOOUT2_QUERY_MEMORY_ALIGNMENT";
#if defined(KYTY_FEX_GUEST)
 std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
 if(live_children.load()!=0) registry.lock();
#endif
#if defined(KYTY_FEX_GUEST)
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 if(!HlePointer(params,64,false,&native.gp[0])) return "AUDIOOUT2_QUERY_MEMORY_PARAMS";
 if(!HlePointer(out,8,true,&native.gp[1])) return "AUDIOOUT2_QUERY_MEMORY_OUTPUT";
 // Both intervals are inside the guest domain here, so the sums cannot wrap.
 if(params<out+8 && out<params+64) return "AUDIOOUT2_QUERY_MEMORY_ALIAS";
#if defined(KYTY_FEX_GUEST)
 if(registry.owns_lock()) for(const auto& [address,bytes]:{std::pair{params,uint64_t(64)},std::pair{out,uint64_t(8)}}) { const InventoryEntry* hit=nullptr; if(const char* error=InventoryOutput(OpQueryMemory,address,bytes,{},&hit)) { if(hit) InventoryRefusal(OpQueryMemory,address,bytes,*hit); return error; } }
#endif
 HleAdapterCall(import,&native);
 *size=*reinterpret_cast<const uint64_t*>(native.gp[1]);
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
#if defined(KYTY_FEX_GUEST)
const char* AudioPropagationOutputCall(const Import& import,SysvCall& call,uint64_t rsp,size_t output_index,uint64_t bytes) {
 namespace M=Libs::LibKernel::Memory;
 const auto out=call.gp[output_index];
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[0]=0; native.gp[1]=0; native.gp[2]=0;
 std::lock_guard registry(child_registry_mutex);
 M::FiberMemoryGuard memory;
 if(out!=0) {
  const auto alignment=bytes==sizeof(uint32_t) ? alignof(uint32_t) : alignof(uint64_t);
  if(out%alignment!=0 || !HlePointer(out,bytes,true,&native.gp[output_index])) return "AUDIO_PROPAGATION_OUTPUT";
  const char* code_branch=nullptr;
  if(ActiveCodeGuest(out,bytes,&code_branch)) return "AUDIO_PROPAGATION_OUTPUT_CODE";
  const auto self=PthreadCurrentToken(),active=g->active_fiber_guest;
  std::array<M::FiberProtectedRange,4> cells{{{rsp,8,"hle_return_cell"}}};
  size_t count=1;
  if(active || Libs::Fiber::HasActiveContext()) {
   const auto fiber=fibers_guest.find(active);
   if(!Libs::Fiber::fex_active_context || fiber==fibers_guest.end() || fiber->second.runner!=self) return "AUDIO_PROPAGATION_FIBER";
   const auto& f=fiber->second;
   if(!Common::GuestMemory::Valid(f.stack,f.size) || f.size<16 || rsp<f.stack || rsp-f.stack>f.size-8) return "AUDIO_PROPAGATION_FIBER";
   cells[1]={f.stack,8,"fiber_low_canary"};
   cells[2]={((f.stack+f.size)&~uint64_t(15))-8,8,"fiber_terminal_cell"};
   cells[3]={g->fiber_thread_context[8],8,"thread_return_cell"};
   count=cells.size();
  }
  if(const char* error=M::CheckFiberRanges(out,bytes,cells.data(),count)) return error;
  if(const char* error=InventorySetFlip(out,bytes,self,active)) return error;
 }
 HleAdapterCall(import,&native);
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
#endif
// A/C only: fresh translation and inventory under E -> R -> G. B never retains a guest host pointer.
struct AudioOut2OutputTrace { bool native_entered=false, epoch_released=false, rollback_attempted=false, rolled_back=false; int rollback_result=0; unsigned held=0xff, written=0; };
#if defined(KYTY_FEX_TEST_HOOKS)
// Error fixtures keep the registered exact-NID binding and its adapter immutable.
thread_local AudioOut2QueueLevelFunctionForTest audio_queue_level_native_for_test=nullptr;
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
void (*audio_phase_hook)(unsigned route,unsigned point,uint64_t address,uint64_t value)=nullptr;
#endif
bool AudioOut2Stopping() {
#if defined(KYTY_FEX_GUEST)
 return EventFlagStopping(); // Only called synchronously on the dispatch thread; g is thread-local.
#elif defined(KYTY_FEX_GUEST)
 return g->exit_requested || !g->stop_reason.empty();
#else
 return !g->stop_reason.empty();
#endif
}
// Caller holds the VM guard. Refuse watched cells instead of waiting for the CP under that guard.
bool ReadHleSnapshot(uint64_t guest,void* cell,size_t bytes,size_t alignment) {
 uint64_t host=0;
 mach_vm_size_t got=0;
 return guest%alignment==0 && HlePointerForOutput(guest,bytes,false,&host,RetainedOutput::Foreign,false) &&
        mach_vm_read_overwrite(mach_task_self(),host,bytes,reinterpret_cast<mach_vm_address_t>(cell),&got)==KERN_SUCCESS && got==bytes;
}
#if defined(KYTY_FEX_GUEST)
// After a refused snapshot, caller under E alone (no registry, port lock or memory guard): opens the pages the GPU owns.
// nullptr: validate and copy everything again, 16 copies at most per round counter. The service can wait for the GPU
// thread, so E is released for it, as ServeIdentityGpuFault does; never from a guest callback, which borrows its parent's E.
const char* OpenHleInput(uint64_t address,uint64_t bytes,unsigned& round,const char* refused,const char* aborted) {
 namespace M=Libs::LibKernel::Memory;
 if(!Common::GuestMemory::guest_identity || !Common::GuestMemory::Valid(address,bytes) || g->call_depth!=1 || ++round>=16) return refused;
 {
  M::FiberMemoryGuard memory; // no half-made mapping change
  if(!M::IsCpuReadable(address,bytes)) return refused; // the game itself may not read it
 }
 uint64_t page=address&~uint64_t(0x3fff);
 while(page<address+bytes && KeyWatchHostWritable(page,VM_PROT_READ)) page+=0x4000;
 if(page>=address+bytes) return nullptr; // another thread opened the pages meanwhile
 EpochBlockGuest epoch;
 epoch.Release();
 if(!epoch.Released()) return refused;
 bool open=true;
 for(;open && page<address+bytes;page+=0x4000) open=KeyWatchHostWritable(page,VM_PROT_READ) || IdentityGpuServe(std::max(page,address),false);
 epoch.Reacquire();
 return AudioOut2Stopping() ? aborted : open ? nullptr : refused;
}
const char* CheckHleOutputResources(uint64_t out,uint64_t bytes,uint64_t rsp,const char* fiber_error) {
 namespace M=Libs::LibKernel::Memory;
 const auto self=PthreadCurrentToken(),active=g->active_fiber_guest;
 if(!g->child) {
  uint64_t stack=0,size=0;
  if(g!=principal_guest || !PthreadGuestStack(&stack,&size) || !Common::GuestMemory::Valid(stack,size)) return "INVENTORY_UNPROVEN";
  if(!x86_hle_lean_hold) { principal_stack_guest=stack; principal_stack_size=size; } // X86HleLean(2): R not held
 }
 std::array<M::FiberProtectedRange,4> cells{{{rsp,8,"hle_return_cell"}}};
 size_t count=1;
 if(active || Libs::Fiber::HasActiveContext()) {
  const auto fiber=fibers_guest.find(active);
  if(!Libs::Fiber::fex_active_context || fiber==fibers_guest.end() || fiber->second.runner!=self) return fiber_error;
  const auto& f=fiber->second;
  if(!Common::GuestMemory::Valid(f.stack,f.size) || f.size<16 || rsp<f.stack || rsp-f.stack>f.size-8) return fiber_error;
  cells[1]={f.stack,8,"fiber_low_canary"};
  cells[2]={((f.stack+f.size)&~uint64_t(15))-8,8,"fiber_terminal_cell"};
  cells[3]={g->fiber_thread_context[8],8,"thread_return_cell"};
  count=cells.size();
 }
 if(const char* error=M::CheckFiberRanges(out,bytes,cells.data(),count)) return error;
 if(x86_hle_lean_hold || X86HleLean(1)) return nullptr; // X86HleLean: no flip inventory (the fiber cells stay)
 if(const char* error=InventorySetFlip(out,bytes,self,active)) return error;
 return nullptr;
}
#include "guestCalendar.inc.h"
#if defined(KYTY_FEX_GUEST)
const char* LegacyAudioOutCall(std::string_view name,SysvCall& call) {
 namespace A=Libs::Audio::AudioInternal;
 namespace M=Libs::LibKernel::Memory;
 using namespace Libs::Audio;
 using Libs::Audio::AudioOut::AudioOutClose;
 using Libs::Audio::AudioOut::AudioOutOpen;
 struct Port { uint64_t generation=0; uint32_t frames=0,bytes=0,alignment=0; };
 static Common::Mutex ports_mutex;
 static std::array<Port,A::OUT_PORTS_MAX> ports{};
 static uint64_t next_generation=0;
 const auto valid=[](int32_t handle) { return handle>0 && handle<=A::OUT_PORTS_MAX; };
 A::OutputControl control; control.stopping=AudioOut2Stopping;
 A::OutputReport report;
 if(name=="AudioOut::AudioOutOpen" || name=="AudioOut::AudioOutClose") {
  const bool opening=name=="AudioOut::AudioOutOpen";
  const auto type=int32_t(call.gp[1]),index=int32_t(call.gp[2]);
  const auto frames=uint32_t(call.gp[3]),freq=uint32_t(call.gp[4]),param=uint32_t(call.gp[5]);
  const auto format=param&0xffu;
  if(opening && (type<Libs::Audio::AUDIO_OUT_PORT_TYPE_MAIN || type>Libs::Audio::AUDIO_OUT_PORT_TYPE_VOICE || index || !frames || frames>4096 || freq<8000 || freq>192000 || param!=format || format>7)) return "AUDIOOUT_OPEN_SHAPE";
  EpochBlockGuest epoch;
  epoch.ReleaseNativeWait();
  if(!epoch.Released()) return "AUDIOOUT_LIFECYCLE_EPOCH";
  {
   A::OutputLock lock(ports_mutex,control,report);
   if(!lock.held) return report.reason;
   if(opening) {
    if(next_generation==UINT64_MAX) return "AUDIOOUT_GENERATION_LIMIT";
    const auto handle=AudioOutOpen(int32_t(call.gp[0]),type,index,frames,freq,param);
    if(handle>0) {
     if(!valid(handle) || ports[handle-1].generation) return "AUDIOOUT_OPEN_HANDLE";
     if(!A::AudioOutHasDeviceControlled(handle,control,report)) {
      AudioOutClose(handle);
      return report.reason ? report.reason : "AUDIOOUT_OPEN_NO_DEVICE";
     }
     constexpr uint32_t channels[]={1,2,8,1,2,8,8,8};
     const uint32_t sample_bytes=(format>=3 && format!=6) ? 4 : 2;
     ports[handle-1]={++next_generation,frames,frames*channels[format]*sample_bytes,sample_bytes};
    }
    SetSysvResult(&call,handle);
   } else {
    const auto handle=int32_t(call.gp[0]);
    if(!valid(handle) || !ports[handle-1].generation) SetSysvResult(&call,AUDIO_OUT_ERROR_INVALID_PORT);
    else {
     const auto result=AudioOutClose(handle);
     if(!result) ports[handle-1]={};
     SetSysvResult(&call,result);
    }
   }
  }
  epoch.Reacquire();
  return AudioOut2Stopping() ? "AUDIOOUT_LIFECYCLE_ABORTED" : nullptr;
 }
 struct GuestOutput { int32_t handle; uint32_t padding; uint64_t pcm; };
 static_assert(sizeof(GuestOutput)==16 && alignof(GuestOutput)==8);
 std::array<GuestOutput,A::OUT_PORTS_MAX> entries{};
 const bool batch=name=="AudioOut::AudioOutOutputs";
 const uint32_t count=batch ? uint32_t(call.gp[1]) : 1;
 if(batch && !call.gp[0]) return "AUDIOOUT_OUTPUTS_NULL";
 if(!count || count>entries.size()) {
  SetSysvResult(&call,AUDIO_OUT_ERROR_INVALID_SIZE);
  return nullptr;
 }
 if(batch) {
  const auto copy=[&] { M::FiberMemoryGuard memory; return ReadHleSnapshot(call.gp[0],entries.data(),count*sizeof(GuestOutput),alignof(GuestOutput)); };
  unsigned round=0;
  while(!copy()) if(const char* error=OpenHleInput(call.gp[0],count*sizeof(GuestOutput),round,"AUDIOOUT_OUTPUT_TABLE","AUDIOOUT_OUTPUT_ABORTED")) return error;
 } else entries[0]={int32_t(call.gp[0]),0,call.gp[1]};
 std::array<Port,A::OUT_PORTS_MAX> snapshots{};
 {
  EpochBlockGuest epoch;
  epoch.ReleaseNativeWait();
  if(!epoch.Released()) return "AUDIOOUT_OUTPUT_EPOCH";
  A::OutputLock lock(ports_mutex,control,report);
  if(!lock.held) return report.reason;
  for(uint32_t i=0;i<count;++i) {
   const auto handle=entries[i].handle;
   if(!valid(handle) || !ports[handle-1].generation) {
    SetSysvResult(&call,AUDIO_OUT_ERROR_INVALID_PORT);
    return nullptr;
   }
   snapshots[i]=ports[handle-1];
  }
 }
 std::array<A::OutputParam,A::OUT_PORTS_MAX> outputs{};
 std::array<std::vector<uint32_t>,A::OUT_PORTS_MAX> pcm;
 std::array<unsigned,A::OUT_PORTS_MAX> rounds{};
 uint32_t closed=0;
 const auto copy_pcm=[&] {
  M::FiberMemoryGuard memory;
  for(uint32_t i=0;i<count;++i) {
   outputs[i].handle=entries[i].handle;
   if(!entries[i].pcm) continue;
   const auto& port=snapshots[i];
   pcm[i].resize((port.bytes+3)/4);
   if(!ReadHleSnapshot(entries[i].pcm,pcm[i].data(),port.bytes,port.alignment)) { closed=i; return false; }
   outputs[i].data=pcm[i].data();
  }
  return true;
 };
 while(!copy_pcm()) if(const char* error=OpenHleInput(entries[closed].pcm,snapshots[closed].bytes,rounds[closed],"AUDIOOUT_OUTPUT_PCM","AUDIOOUT_OUTPUT_ABORTED")) return error;
 {
  EpochBlockGuest epoch;
  epoch.ReleaseNativeWait();
  if(!epoch.Released()) return "AUDIOOUT_OUTPUT_EPOCH";
  A::OutputLock lock(ports_mutex,control,report);
  if(!lock.held) return report.reason;
  for(uint32_t i=0;i<count;++i) {
   if(ports[outputs[i].handle-1].generation!=snapshots[i].generation) return "AUDIOOUT_OUTPUT_PORT_CHANGED";
  }
  A::AudioOutOutputsControlled(outputs.data(),count,true,control,report,true);
 }
 if(report.reason) return report.reason;
 if(AudioOut2Stopping() || !report.accepted) return "AUDIOOUT_OUTPUT_ABORTED";
 SetSysvResult(&call,int(snapshots[0].frames));
 return nullptr;
}

#if defined(KYTY_FEX_GUEST)
const char* NanosleepCall(bool posix,SysvCall& call,uint64_t rsp) {
 using namespace Libs::LibKernel;
 namespace M=Memory;
 using Clock=std::chrono::steady_clock;
 static_assert(sizeof(KernelTimespec)==16 && alignof(KernelTimespec)==8);
 const auto finish=[&](int result) -> const char* {
  if(posix && result!=0) {
   uint64_t host=0;
   if(const auto* error=ErrnoStorage(&host)) return error;
   const int mapped=KernelToPosix(result);
   if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&mapped),sizeof(mapped),RetainedOutput::Errno)!=KERN_SUCCESS) return "NANOSLEEP_ERRNO_COPY";
   result=-1;
  }
  SetSysvResult(&call,result);
  return nullptr;
 };
 const auto request=call.gp[0],remain=call.gp[1];
 if(!request) return finish(KERNEL_ERROR_EFAULT);
 KernelTimespec duration{};
 {
  M::FiberMemoryGuard memory;
  if(!ReadHleSnapshot(request,&duration,sizeof(duration),alignof(KernelTimespec))) return "NANOSLEEP_REQUEST";
 }
 if(duration.tv_sec<0 || duration.tv_nsec<0 || duration.tv_nsec>=1000000000 ||
    uint64_t(duration.tv_sec)>(UINT64_MAX-uint64_t(duration.tv_nsec))/1000000000) return finish(KERNEL_ERROR_EINVAL);
 const auto nanos=uint64_t(duration.tv_sec)*1000000000+uint64_t(duration.tv_nsec);
 const auto output=[&](uint64_t& host) -> const char* {
  const char* branch=nullptr;
  if(remain%alignof(KernelTimespec) || !HlePointerForOutput(remain,sizeof(duration),true,&host,RetainedOutput::Foreign,false) ||
     ActiveCodeGuest(remain,sizeof(duration),&branch)) return "NANOSLEEP_REMAINDER";
  return CheckHleOutputResources(remain,sizeof(duration),rsp,"NANOSLEEP_FIBER_OUTPUT");
 };
 uint64_t generation=0;
 if(remain) {
  const char* vm=nullptr;
  if(const char* error=RetryVmPending(vm,[&]() -> const char* {
   std::lock_guard registry(child_registry_mutex);
   M::FiberMemoryGuard memory;
   uint64_t host=0;
   if(const auto* error=output(host)) return error;
   generation=M::VmGeneration();
   if(!M::VmRangeUnchanged(generation,remain,sizeof(duration),&vm)) return "NANOSLEEP_REMAINDER_VM";
   return nullptr;
  })) return error;
 }
 if(PthreadHasAnyPendingSignal(PthreadSelfOrNull()) || GuestExceptionWaitInterruptPending()) return "NANOSLEEP_SIGNAL_UNQUALIFIED";
 if(nanos) {
  EpochBlockGuest epoch;
  epoch.ReleaseNativeWait();
  if(!epoch.Released()) return "NANOSLEEP_EPOCH";
  const auto start=Clock::now();
  for(uint64_t elapsed=0;elapsed<nanos;elapsed=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count())) {
   if(AudioOut2Stopping()) return "NANOSLEEP_ABORTED";
   if(PthreadHasAnyPendingSignal(PthreadSelfOrNull()) || GuestExceptionWaitInterruptPending()) return "NANOSLEEP_SIGNAL_UNQUALIFIED";
   std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<uint64_t>(nanos-elapsed,10000000)));
  }
 }
 if(AudioOut2Stopping()) return "NANOSLEEP_ABORTED";
 if(PthreadHasAnyPendingSignal(PthreadSelfOrNull()) || GuestExceptionWaitInterruptPending()) return "NANOSLEEP_SIGNAL_UNQUALIFIED";
 if(remain) {
  const char* vm=nullptr;
  if(const char* error=RetryVmPending(vm,[&]() -> const char* {
   std::lock_guard registry(child_registry_mutex);
   M::FiberMemoryGuard memory;
   uint64_t host=0;
   if(!M::VmRangeUnchanged(generation,remain,sizeof(duration),&vm)) return "NANOSLEEP_REMAINDER_CHANGED";
   if(const auto* error=output(host)) return error;
   if(!M::CpuDestination(remain,host,sizeof(duration))) return "NANOSLEEP_CPU_DESTINATION";
   const KernelTimespec zero{};
   if(mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(&zero),sizeof(zero))!=KERN_SUCCESS) return "NANOSLEEP_REMAINDER_COPY";
   return nullptr;
  })) return error;
 }
 return finish(OK);
}
#endif

#if defined(KYTY_FEX_GUEST)
bool NetHleStopping() {
 return EventFlagStopping() || first_stop_state.load(std::memory_order_acquire)!=0;
}
const char* NetErrnoCall(std::string_view name,SysvCall& call) {
 const bool address=name=="LibNet::GetNetErrorAddr";
 // Only these admitted natives update the NET TLS cell through FinishNetCall.
 if(!address && (call.unsupported || int32_t(call.rax)>=0 ||
    (name!="LibNet::NetSocket" && name!="LibNet::NetSetsockopt" && name!="LibNet::NetSocketClose" &&
     name!="LibNet::NetInetPton" && name!="LibNet::NetPoolCreate" && name!="LibNet::NetPoolDestroy" &&
     name!="LibNet::NetResolverDestroy"))) return nullptr;
 if(NetHleStopping()) return "NET_ABORTED";
 uint64_t host=0;
 if(const char* error=ErrnoStorage(&host,NetErrnoOffset)) return error;
 if(address) {
  call.rax=g->errno_mapping+NetErrnoOffset;
  return nullptr;
 }
 const int32_t value=*Libs::LibNet::GetNetErrorAddr();
 if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&value),sizeof(value),RetainedOutput::Errno)!=KERN_SUCCESS) return "NET_GUEST_ERRNO_COPY";
 return nullptr;
}
#endif

#if defined(__APPLE__) && defined(__aarch64__) && defined(KYTY_FEX_GUEST)
const char* SaveDataPathCall(const Import& import,SysvCall& call,uint64_t rsp) {
 namespace M=Libs::LibKernel::Memory;
 using namespace Libs::SaveData;
 const bool mounting=import.dbg_name=="::Libs::SaveData::SaveDataMount3";
 const uint64_t input=call.gp[0],output=mounting ? call.gp[1] : 0;
 struct SaveDataMount3 mount{};
 SceSaveDataDirName directory{};
 SaveDataMountResult result{};
 SaveDataMountPoint point{};
 SaveDataParam payload{};
 const auto type=uint32_t(call.gp[1]);
 const size_t size=call.gp[3];
 constexpr size_t mount_bytes=offsetof(SaveDataMount3,reserved);
 uint64_t guest_directory=0,output_host=0,vm_generation=0,mount_generation=0;
 const SaveDataMount3* mount_input=nullptr;
 const void* param_input=nullptr;
 const auto validate_output=[&](uint64_t& host) -> const char* {
  const char* branch=nullptr;
  if(output%alignof(SaveDataMountResult) || !HlePointerForOutput(output,sizeof(result),true,&host,RetainedOutput::Foreign,false) ||
     ActiveCodeGuest(output,sizeof(result),&branch)) return "SAVE_DATA_MOUNT3_OUTPUT";
  if(const auto* error=CheckHleOutputResources(output,sizeof(result),rsp,"SAVE_DATA_MOUNT3_FIBER_OUTPUT")) return error;
  // The x86 path skips the flip inventory above: the outputs other calls still hold and their Direct aliases are checked here
  // (OpSaveTransferMount is not exempt), at admission and again before the copy. The registry is held at both.
  if(X86HleLean(1)) { const InventoryEntry* hit=nullptr; if(const char* error=InventoryOutput(OpSaveTransferMount,output,sizeof(result),{},&hit)) { if(hit) InventoryRefusal(OpSaveTransferMount,output,sizeof(result),*hit); return error; } }
  const M::FiberProtectedRange inputs[]={{input,mount_bytes,"save_mount_input"},{guest_directory,sizeof(directory),"save_mount_directory"}};
  if(M::CheckFiberRanges(output,sizeof(result),inputs,std::size(inputs))) return "SAVE_DATA_MOUNT3_OUTPUT_ALIAS";
  return nullptr;
 };
 if(mounting && input && output) {
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
  if(!ReadHleSnapshot(input,&mount,mount_bytes,alignof(SaveDataMount3))) return "SAVE_DATA_MOUNT3_INPUT";
  guest_directory=reinterpret_cast<uint64_t>(mount.dir_name);
  mount_input=&mount;
  if(guest_directory) {
   if(!ReadHleSnapshot(guest_directory,&directory,sizeof(directory),alignof(SceSaveDataDirName))) return "SAVE_DATA_MOUNT3_DIRECTORY_MEMORY";
   mount.dir_name=&directory;
   if(mount.user_id>=0) {
    if(const auto* error=validate_output(output_host)) return error;
    vm_generation=M::VmGeneration();
    if(!M::VmRangeUnchanged(vm_generation,output,sizeof(result))) return "SAVE_DATA_MOUNT3_OUTPUT_VM";
   }
  }
 } else if(!mounting && input && call.gp[2] && type<=4) {
  const size_t extents[]={sizeof(payload),sizeof(payload.title)-1,sizeof(payload.sub_title)-1,sizeof(payload.detail)-1,sizeof(payload.user_param)};
  const size_t bytes=type==0 || type==4 ? (size>=extents[type] ? extents[type] : 0) : std::min(size,extents[type]);
  if(bytes) {
   std::pair<uint64_t,uint64_t> closed{};
   const auto copy=[&]() -> const char* {
    M::FiberMemoryGuard memory;
    if(!ReadHleSnapshot(input,&point,sizeof(point),alignof(SaveDataMountPoint))) { closed={input,sizeof(point)}; return "SAVE_DATA_SET_PARAM_MOUNT_POINT_MEMORY"; }
    if(std::memchr(point.data,0,sizeof(point.data))) {
     if(!ReadHleSnapshot(call.gp[2],&payload,bytes,1)) { closed={call.gp[2],bytes}; return "SAVE_DATA_SET_PARAM_INPUT"; }
     param_input=&payload;
    }
    return nullptr;
   };
   unsigned round=0;
   while(const char* refused=copy()) if(const char* error=OpenHleInput(closed.first,closed.second,round,refused,"SAVE_DATA_PATH_ABORTED")) return error;
  }
 }
 EpochBlockGuest epoch;
 epoch.ReleaseNativeWait();
 if(!epoch.Released()) return "SAVE_DATA_PATH_EPOCH";
 if(EventFlagStopping()) return "SAVE_DATA_PATH_ABORTED";
#if defined(KYTY_FEX_TEST_HOOKS)
 NativeEntry(import.dbg_name);
#endif
 const char* refusal=nullptr;
 const int rc=mounting ? SaveDataMount3Private(mount_input,output ? &result : nullptr,&refusal,&mount_generation)
                      : SaveDataSetParamPrivate(input ? &point : nullptr,type,param_input,size,&refusal);
 epoch.Reacquire();
 if(refusal) return refusal;
 if(mounting && rc==OK) {
  const char* vm=nullptr;
  const auto publish=[&]() -> const char* {
   std::lock_guard registry(child_registry_mutex);
   M::FiberMemoryGuard memory;
   uint64_t host=0;
   if(EventFlagStopping()) return "SAVE_DATA_PATH_ABORTED";
   if(!M::VmRangeUnchanged(vm_generation,output,sizeof(result),&vm)) return "SAVE_DATA_MOUNT3_OUTPUT_CHANGED";
   if(const auto* error=validate_output(host)) return error;
   if(host!=output_host || !M::CpuDestination(output,host,sizeof(result))) return "SAVE_DATA_MOUNT3_CPU_DESTINATION";
   if(mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(&result),sizeof(result))!=KERN_SUCCESS) return "SAVE_DATA_MOUNT3_COPY";
   return nullptr;
  };
  const char* error=nullptr;
  try { error=RetryVmPending(vm,publish); }
  catch(const std::bad_alloc&) { error="SAVE_DATA_MOUNT3_OUTPUT_ALLOCATION"; }
  if(error) {
   epoch.ReleaseNativeWait();
   if(!epoch.Released()) return "SAVE_DATA_MOUNT3_CANCEL_EPOCH";
   SaveDataCancelMountPrivate(result.mount_point,mount_generation);
   return error;
  }
 }
 SetSysvResult(&call,rc);
 return nullptr;
}
#endif

#if defined(KYTY_FEX_GUEST)
// A committed view goes away as on the console. On the drained CP: the GPU-written bytes of its pages and of the other views
// of the same Direct bytes return to guest memory and leave the caches, then the exclusive authority removes the mapping.
// The caller holds no lock; the HLE dispatch holds E shared.
const char* MunmapLiveGuestCall(SysvCall& call) {
 namespace M=Libs::LibKernel::Memory;
 // The span starts at the page of the guest address; UnmapReservedGuest has already bounded it.
 const uint64_t address=call.gp[0]&~uint64_t(0x3fff),len=call.gp[1]+(call.gp[0]-address);
 EpochBlockGuest epoch;
 epoch.Release();
 static constexpr std::string_view transient[]={"AGC_SET_FLIP_RETRY_AUTHORITY","MUNMAP_GUEST_MAPPING_CHANGED","MUNMAP_GUEST_PM4_LIVE","MUNMAP_GUEST_CPU_LEASE"};
 const auto deadline=std::chrono::steady_clock::now()+Libs::LibKernel::Memory::GuestStallLimit;
 int result=0;
 const char* error=epoch.Released() ? nullptr : "MUNMAP_GUEST_EPOCH";
 if(!error) for(;;) {
  if(EventFlagStopping()) { error="MUNMAP_GUEST_ABORTED"; break; }
  // Identity view: while in-place PM4 holds the span, skip the GPU drain and the stop-the-world of an attempt that would refuse.
  const bool pm4_live=M::IdentityPm4Busy(address,(len+0x3fff)&~uint64_t(0x3fff),true);
  error=pm4_live ? "MUNMAP_GUEST_PM4_LIVE" : M::SetFlipMemoryEffectGuest([&]() -> const char* {
   std::vector<M::AgcSetFlipView> views;
   {
    M::FiberMemoryGuard memory(std::try_to_lock);
    if(!memory.owns_lock()) return "AGC_SET_FLIP_RETRY_AUTHORITY";
    if(const char* e=M::UnmapLiveGuestViews(address,len,views)) return e;
   }
   if(const char* e=M::PrepareUnmapGuestViews(address,len,views)) return e;
   const AuthorityStopWorld stop_world; // unmap: keeps the rendezvous under thread model bit 8 (runs on the CP)
   GpuCodeAuthority authority;
   switch(authority.TryAcquire(std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(10)))) {
    case M::DirectCpuStatus::Ready: break;
    case M::DirectCpuStatus::RetryAuthority: return "AGC_SET_FLIP_RETRY_AUTHORITY";
    default: return "MUNMAP_GUEST_AUTHORITY";
   }
   std::vector<M::AgcSetFlipView> current;
   if(const char* e=M::UnmapLiveGuestViews(address,len,current)) return e;
   if(current!=views) return "MUNMAP_GUEST_MAPPING_CHANGED";
   const M::DirectCpuAlias span{address,(len+0x3fff)&~uint64_t(0x3fff)};
   if(!authority.Allows(std::span(&span,1))) return "MUNMAP_GUEST_PROTECTED";
   const auto before=M::VmGeneration();
   if(const char* e=M::UnmapLiveGuest(address,len,&result)) return e;
   PublishMappingGeneration(before);
   return nullptr;
  },M::CommandOriginGuest::UnmapMemory);
  if(!error || std::ranges::find(transient,std::string_view(error))==std::end(transient)) break;
  if(std::chrono::steady_clock::now()>=deadline) {
   if(std::string_view(error)=="AGC_SET_FLIP_RETRY_AUTHORITY") error="MUNMAP_GUEST_AUTHORITY_TIMEOUT";
   break;
  }
  // The CP releases the span when it leaves the buffer: wait for real instead of spinning on the CP queue.
  if(M::IdentityPm4Guard() && std::string_view(error)=="MUNMAP_GUEST_PM4_LIVE") std::this_thread::sleep_for(std::chrono::microseconds(500));
  else std::this_thread::yield();
 }
 epoch.Reacquire();
 if(error) return error;
 SetSysvResult(&call,result);
 return nullptr;
}
#endif

const char* PluginHleCall(const PluginHleBinding& binding,const Import& import,SysvCall& call,uint64_t rsp) try {
 namespace M=Libs::LibKernel::Memory;
 using Route=PluginHleRoute;
#if defined(KYTY_FEX_GUEST)
 if(binding.route==Route::Nanosleep) return NanosleepCall(binding.name=="nanosleep",call,rsp);
#endif
#if defined(KYTY_FEX_GUEST)
 if(binding.route==Route::SyncWake) {
  const auto guest=call.gp[0];
  if(guest && !Common::GuestMemory::Valid(guest,1)) return "SYNC_ON_ADDRESS_WAKE_DOMAIN";
  SetSysvResult(&call,Libs::LibKernel::SyncOnAddress::WakeGuest(guest,int32_t(call.gp[1])));
  return nullptr;
 }
#endif
#if defined(__APPLE__) && defined(__aarch64__) && defined(KYTY_FEX_GUEST)
 if(binding.route==Route::SaveDataPath) return SaveDataPathCall(import,call,rsp);
#endif
 if(binding.route==Route::AudioOut) return LegacyAudioOutCall(binding.name,call);
 if(binding.route==Route::MemoryRelease) {
  bool live=false;
  {
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
#if defined(KYTY_FEX_GUEST)
  const auto before=M::VmGeneration();
#endif
  int result=0;
  const char* error=binding.name=="Memory::KernelMunmap" ?
      M::UnmapReservedGuest(call.gp[0],call.gp[1],&result,&live) :
      M::ReleaseUnmappedDirectGuest(int64_t(call.gp[0]),call.gp[1],binding.name=="Memory::KernelCheckedReleaseDirectMemory",&result);
  if(!error && !live) {
#if defined(KYTY_FEX_GUEST)
   PublishMappingGeneration(before);
#endif
   SetSysvResult(&call,result);
  }
  if(error || !live) return error;
  }
#if defined(KYTY_FEX_GUEST)
  return MunmapLiveGuestCall(call);
#else
  return "MUNMAP_GUEST_LIVE_MAPPING";
#endif
 }
#if defined(KYTY_FEX_GUEST)
 if(binding.route==Route::Fsync) {
  const bool truncate=binding.name!="FileSystem::KernelFsync";
  // Posix::ftruncate wraps the kernel call in POSIX_CALL: -1 and the guest errno. The libkernel aliases return the kernel status.
  const bool posix=binding.name=="Posix::ftruncate";
  uint64_t errno_host=0;
  if(posix) if(const char* error=ErrnoStorage(&errno_host)) return error;
  EpochBlockGuest epoch;
  epoch.ReleaseNativeWait();
  if(epoch.Released() && EventFlagStopping()) return truncate ? "KERNEL_FTRUNCATE_ABORTED" : "KERNEL_FSYNC_ABORTED";
  if(truncate && !epoch.Released()) return "KERNEL_FTRUNCATE_EPOCH";
  const auto result=truncate ? Libs::LibKernel::FileSystem::FtruncateSaveData(int32_t(call.gp[0]),int64_t(call.gp[1]))
                             : Libs::LibKernel::FileSystem::FsyncGuest(int32_t(call.gp[0]),epoch.Released());
  epoch.Reacquire();
  if(result.refusal) return result.refusal;
  if(!result.SaveRootCurrent()) return "KERNEL_SAVE_ROOT_RETIRED";
  if(EventFlagStopping()) return truncate ? "KERNEL_FTRUNCATE_ABORTED" : "KERNEL_FSYNC_ABORTED";
  int value=result.result;
  if(posix && value<0) {
   uint64_t current=0;
   if(ErrnoStorage(&current) || current!=errno_host) return "KERNEL_FTRUNCATE_ERRNO_CHANGED";
   const int error=Libs::LibKernel::KernelToPosix(value);
   if(GuestMachWrite(errno_host,reinterpret_cast<vm_offset_t>(&error),sizeof(error),RetainedOutput::Errno)!=KERN_SUCCESS) return "KERNEL_FTRUNCATE_ERRNO_COPY";
   value=-1;
  }
  SetSysvResult(&call,value);
  return nullptr;
 }
#endif
 if(binding.route==Route::KernelWrite) {
  using namespace Libs::LibKernel;
  const int fd=int32_t(call.gp[0]);
  const auto address=call.gp[1],bytes=call.gp[2];
  const bool positional=binding.name=="FileSystem::KernelPwrite";
  const int64_t offset=int64_t(call.gp[3]);
  if(positional && fd<3) {
   SetSysvResult(&call,int64_t(KERNEL_ERROR_EPERM));
   return nullptr;
  }
  if(!address || fd<=0 || (positional && offset<0)) {
   SetSysvResult(&call,int64_t(!address ? KERNEL_ERROR_EFAULT : fd<=0 ? KERNEL_ERROR_EBADF : KERNEL_ERROR_EINVAL));
   return nullptr;
  }
#if !defined(KYTY_FEX_GUEST)
  if(fd!=1 && fd!=2) return "KERNEL_WRITE_DESCRIPTOR";
#endif
  if(bytes>FileSystem::SAVE_WRITE_LIMIT) return "KERNEL_WRITE_SIZE";
  std::vector<std::byte> snapshot(std::max<uint64_t>(1,bytes));
  const auto copy=[&] { M::FiberMemoryGuard memory; return ReadHleSnapshot(address,snapshot.data(),bytes,1); };
  unsigned round=0;
  while(bytes!=0 && !copy()) if(const char* error=OpenHleInput(address,bytes,round,"KERNEL_WRITE_INPUT","KERNEL_WRITE_ABORTED")) return error;
  EpochBlockGuest epoch;
  epoch.ReleaseNativeWait();
  if(!epoch.Released()) return "KERNEL_WRITE_EPOCH";
  if(AudioOut2Stopping()) return "KERNEL_WRITE_ABORTED";
#if defined(KYTY_FEX_GUEST)
  if(fd>=3) {
   const auto result=FileSystem::WriteSaveData(fd,snapshot.data(),bytes,positional ? &offset : nullptr);
   epoch.Reacquire();
   if(result.refusal) return result.refusal;
   if(!result.SaveRootCurrent()) return "KERNEL_SAVE_ROOT_RETIRED";
   if(AudioOut2Stopping()) return "KERNEL_WRITE_ABORTED";
   SetSysvResult(&call,int64_t(result.result));
   return nullptr;
  }
#endif
  const auto result=FileSystem::KernelWrite(fd,snapshot.data(),bytes);
  epoch.Reacquire();
  if(AudioOut2Stopping()) return "KERNEL_WRITE_ABORTED";
  SetSysvResult(&call,result);
  return nullptr;
 }
 SysvCall native=call;
 native.memory_base=0; native.guest_args=false;
 if(binding.route==Route::Random && call.gp[1]>64) native.gp[0]=0; // Native error, no output.
 if(binding.route==Route::SystemName && call.gp[1] && call.gp[2]) {
  if(int32_t(call.gp[0])!=6) return "SYSTEM_SERVICE_STRING_PARAM_ID";
  if(call.gp[2]<5) native.gp[1]=0;
 }
 const bool auth_early=binding.route==Route::AuthComplete && (int32_t(call.gp[0])<=0 || !call.gp[1] || !call.gp[2]);
 if(binding.route==Route::AuthId && int32_t(call.gp[0])<INT32_MIN+0x10000001) return "NP_AUTH_REQUEST_ID_OVERFLOW";
 std::array<std::string,6> strings;
 const bool strict_strings=binding.name.starts_with("LibHttp2::") || binding.route==Route::InetPton || binding.route==Route::HttpUri || binding.route==Route::Net || binding.route==Route::Unlink || binding.route==Route::Rename;
 uint64_t closed_char=0; // address the strict copy could not read, 0 for another refusal
 const auto snapshot_strings=[&] {
  closed_char=0;
  for(unsigned slot=0;slot<strings.size();++slot) if((binding.strings&(1u<<slot)) && call.gp[slot]) {
   if(strict_strings) {
    strings[slot].clear();
    for(uint64_t i=0;;++i) {
     char byte=0;
     if(i==4096 || call.gp[slot]>UINT64_MAX-i) return false;
     if(!ReadHleSnapshot(call.gp[slot]+i,&byte,1,1)) { closed_char=call.gp[slot]+i; return false; }
     if(!byte) break;
     strings[slot].push_back(byte);
    }
   } else if(JsonGuestString(call.gp[slot],&strings[slot])) return false;
   native.gp[slot]=reinterpret_cast<uint64_t>(strings[slot].c_str());
  }
  return true;
 };
#if defined(KYTY_FEX_GUEST)
 if(binding.route==Route::Unlink || binding.route==Route::Rename) {
  using namespace Libs::LibKernel;
  const bool rename=binding.route==Route::Rename;
  const bool rmdir=binding.name=="FileSystem::KernelRmdir",truncate=binding.name=="FileSystem::KernelTruncate";
  const size_t kind=rename ? 0 : rmdir ? 2 : truncate ? 3 : 1;
  static constexpr const char* path_refusal[]={"KERNEL_RENAME_PATH_MEMORY_OR_LIMIT","KERNEL_UNLINK_PATH_MEMORY_OR_LIMIT","KERNEL_RMDIR_PATH_MEMORY_OR_LIMIT","KERNEL_TRUNCATE_PATH_MEMORY_OR_LIMIT"};
  static constexpr const char* epoch_refusal[]={"KERNEL_RENAME_EPOCH","KERNEL_UNLINK_EPOCH","KERNEL_RMDIR_EPOCH","KERNEL_TRUNCATE_EPOCH"};
  static constexpr const char* aborted[]={"KERNEL_RENAME_ABORTED","KERNEL_UNLINK_ABORTED","KERNEL_RMDIR_ABORTED","KERNEL_TRUNCATE_ABORTED"};
  if(!call.gp[0] || (rename && !call.gp[1])) {
   SetSysvResult(&call,rmdir || truncate ? KERNEL_ERROR_EFAULT : KERNEL_ERROR_EINVAL);
   return nullptr;
  }
  const auto copy=[&] { M::FiberMemoryGuard memory; return snapshot_strings(); };
  unsigned round=0;
  while(!copy()) if(const char* error=OpenHleInput(closed_char,1,round,path_refusal[kind],aborted[kind])) return error;
  EpochBlockGuest epoch;
  epoch.ReleaseNativeWait();
  if(!epoch.Released()) return epoch_refusal[kind];
  if(EventFlagStopping()) return aborted[kind];
  const auto result=rename ? FileSystem::RenameSaveData(strings[0],strings[1])
                   : rmdir ? FileSystem::RmdirSaveData(strings[0])
                   : truncate ? FileSystem::TruncateSaveData(strings[0],int64_t(call.gp[1]))
                   : FileSystem::IsSaveDataPath(strings[0]) && !strings[0].starts_with("/temp0") ? FileSystem::UnlinkSaveData(strings[0])
                                                                                                      : FileSystem::UnlinkTemp(strings[0]);
  epoch.Reacquire();
  if(result.refusal) return result.refusal;
  if(!result.SaveRootCurrent()) return "KERNEL_SAVE_ROOT_RETIRED";
  if(EventFlagStopping()) return aborted[kind];
  SetSysvResult(&call,result.result);
  return nullptr;
 }
#endif
 if(binding.route==Route::SaveData) {
  using namespace Libs::SaveData;
  const bool prepare=binding.name=="::Libs::SaveData::SaveDataPrepare";
  const bool unmount=binding.name=="::Libs::SaveData::SaveDataUmount2";
  SaveDataMountPoint point{};
  SaveDataPrepareParam prepare_param{};
  SaveDataCommitParam commit_param{};
  std::pair<uint64_t,uint64_t> closed{};
  const auto copy=[&]() -> const char* {
   M::FiberMemoryGuard memory;
   closed={};
   if((prepare && call.gp[0] && call.gp[1]) || (unmount && call.gp[1])) {
    const size_t slot=unmount ? 1 : 0;
    if(!ReadHleSnapshot(call.gp[slot],&point,sizeof(point),alignof(SaveDataMountPoint))) { closed={call.gp[slot],sizeof(point)}; return "SAVE_DATA_MOUNT_POINT_MEMORY"; }
    if(!std::memchr(point.data,0,sizeof(point.data))) return "SAVE_DATA_MOUNT_POINT_LIMIT";
    native.gp[slot]=reinterpret_cast<uint64_t>(&point);
   }
   if(prepare) {
    if(!call.gp[0] || !call.gp[1]) native.gp[0]=native.gp[1]=0;
    else {
     if(!ReadHleSnapshot(call.gp[1],&prepare_param,offsetof(SaveDataPrepareParam,reserved),alignof(SaveDataPrepareParam))) { closed={call.gp[1],offsetof(SaveDataPrepareParam,reserved)}; return "SAVE_DATA_PREPARE_MEMORY"; }
     native.gp[1]=reinterpret_cast<uint64_t>(&prepare_param);
    }
   } else if(!unmount && call.gp[0]) {
    if(!ReadHleSnapshot(call.gp[0],&commit_param,offsetof(SaveDataCommitParam,reserved),alignof(SaveDataCommitParam))) { closed={call.gp[0],offsetof(SaveDataCommitParam,reserved)}; return "SAVE_DATA_COMMIT_MEMORY"; }
    native.gp[0]=reinterpret_cast<uint64_t>(&commit_param);
   }
   return nullptr;
  };
  unsigned round=0;
  while(const char* refused=copy()) if(const char* error=OpenHleInput(closed.first,closed.second,round,refused,"SAVE_DATA_ABORTED")) return error;
  EpochBlockGuest epoch;
  if(!prepare) {
   epoch.ReleaseNativeWait();
   if(!epoch.Released()) return "SAVE_DATA_EPOCH";
   if(EventFlagStopping()) return "SAVE_DATA_ABORTED";
  }
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  epoch.Reacquire();
  call.rax=native.rax;
  call.unsupported=native.unsupported;
  return nullptr;
 }
#if defined(KYTY_FEX_GUEST)
 if(binding.route==Route::Net) {
  if(binding.name=="LibNet::GetNetErrorAddr") return NetErrnoCall(binding.name,call);
  const bool setsockopt=binding.name=="LibNet::NetSetsockopt";
  int option=0;
  {
   M::FiberMemoryGuard memory;
   if(!snapshot_strings()) return "NET_NAME_MEMORY";
   if(setsockopt) {
    const auto level=int32_t(call.gp[1]),name=int32_t(call.gp[2]);
    if(level!=0xffff || (name!=0x1200 && name!=0x4) || uint32_t(call.gp[4])!=sizeof(option)) return "NET_SETSOCKOPT_SHAPE";
    if(name==0x4) native.gp[3]=call.gp[3] ? reinterpret_cast<uint64_t>(&option) : 0; // Native refuses before reading the value.
    else if(call.gp[3]) {
     if(!ReadHleSnapshot(call.gp[3],&option,sizeof(option),1)) return "NET_SETSOCKOPT_INPUT";
     native.gp[3]=reinterpret_cast<uint64_t>(&option);
    }
   }
  }
  if(NetHleStopping()) return "NET_ABORTED";
  EpochBlockGuest epoch;
  epoch.ReleaseNativeWait();
  if(!epoch.Released()) return "NET_EPOCH";
  if(NetHleStopping()) return "NET_ABORTED";
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  const auto adapter=reinterpret_cast<HleAdapterFn>(import.adapter);
  int posix_error=0;
  if(setsockopt) posix_error=InvokeNetSetsockopt(adapter,import.host_function,native);
  else {
   adapter(import.host_function,&native);
   if(!native.unsupported && int32_t(native.rax)<0 && binding.name=="LibNet::NetSocket") posix_error=*Libs::Posix::GetErrorAddr();
  }
  epoch.Reacquire();
  if(NetHleStopping()) return "NET_ABORTED";
  if(native.unsupported) return "NET_ADAPTER";
  if(posix_error) {
   uint64_t host=0;
   if(const auto* error=ErrnoStorage(&host)) return error;
   if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&posix_error),sizeof(posix_error),RetainedOutput::Errno)!=KERN_SUCCESS) return "NET_ERRNO_COPY";
  }
  call.rax=native.rax;
  return nullptr;
 }
#endif
 if(!strict_strings && !snapshot_strings()) return "PLUGIN_HLE_STRING";
 if(binding.route==Route::IntentReceive && call.gp[0]) {
  const auto& activity=Config::GetLaunchActivity();
  if(activity.size()>32 || !std::ranges::all_of(activity,[](char c) { return c>=' ' && c<='~'; })) return "NP_GAME_INTENT_ACTIVITY";
 }
 std::lock_guard registry(child_registry_mutex);
 M::FiberMemoryGuard memory;
 if(strict_strings && !snapshot_strings()) return "PLUGIN_HLE_STRING";
 const auto validate_output=[&](uint64_t guest,uint64_t bytes,uint64_t& host,bool prepare=true) -> const char* {
  const char* branch=nullptr;
  if(!HlePointerForOutput(guest,bytes,true,&host,RetainedOutput::Foreign,false)) return "PLUGIN_HLE_MEMORY";
  if(ActiveCodeGuest(guest,bytes,&branch)) return "PLUGIN_HLE_OUTPUT_CODE";
  if(const auto* error=CheckHleOutputResources(guest,bytes,rsp,"PLUGIN_HLE_OUTPUT_FIBER")) return error;
  if(prepare && !M::CpuDestination(guest,host,bytes)) return "PLUGIN_HLE_CPU_DESTINATION";
  return nullptr;
 };
 if(binding.route==Route::AjmCreate || binding.route==Route::InetPton) {
  const bool ajm=binding.route==Route::AjmCreate;
  const auto guest=call.gp[ajm ? 3 : 2];
  const int family=int32_t(call.gp[0]);
  alignas(8) std::array<std::byte,16> address{};
  uint32_t instance=0;
  const uint64_t bytes=ajm ? sizeof(instance) : family==2 ? 4 : family==28 ? 16 : 0;
  if(guest) native.gp[ajm ? 3 : 2]=reinterpret_cast<uint64_t>(ajm ? static_cast<void*>(&instance) : address.data());
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  if(!native.unsupported && int32_t(native.rax)==(ajm ? 0 : 1)) {
   const auto rollback=[&](const char* why) {
    if(ajm && Libs::Audio::Ajm::AjmInstanceDestroy(uint32_t(call.gp[0]),instance)!=0) return "AJM_CREATE_ROLLBACK";
    return why;
   };
   if(!guest || !bytes || (ajm && guest%alignof(uint32_t))) return rollback("PLUGIN_HLE_RESULT_SHAPE");
   uint64_t host=0;
   if(const auto* error=validate_output(guest,bytes,host,false)) return rollback(error);
   if(!ajm && call.gp[1]) {
    const M::FiberProtectedRange source{call.gp[1],strings[1].size()+1,"inet_pton_source"};
    if(M::CheckFiberRanges(guest,bytes,&source,1)) return "NET_INET_PTON_ALIAS";
   }
   if(!M::CpuDestination(guest,host,bytes)) return rollback("PLUGIN_HLE_CPU_DESTINATION");
   const auto* cell=ajm ? reinterpret_cast<const std::byte*>(&instance) : address.data();
   if(mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(cell),mach_msg_type_number_t(bytes))!=KERN_SUCCESS) return rollback("PLUGIN_HLE_RESULT_COPY");
  }
  call.rax=native.rax;
  call.unsupported=native.unsupported;
  return nullptr;
 }
 if(binding.route==Route::HttpUri) {
  constexpr int32_t out_of_memory=-2143088606; // HTTP_ERROR_OUT_OF_MEMORY
  const auto out=call.gp[0],source=call.gp[1],pool=call.gp[2],required=call.gp[3],capacity=call.gp[4];
  if(source && out && pool && !capacity) return "HTTP_URI_POOL_CAPACITY";
  alignas(8) std::array<std::byte,80> uri{};
  size_t needed=0;
  // Each copied part is a disjoint substring of the URL plus a terminator. The empty URI uses four bytes.
  std::vector<std::byte> bytes(out && pool ? strings[1].size()+8 : 0);
  if(out) native.gp[0]=reinterpret_cast<uint64_t>(uri.data());
  if(pool) native.gp[2]=reinterpret_cast<uint64_t>(bytes.empty() ? uri.data() : bytes.data());
  if(out || pool || required) native.gp[3]=reinterpret_cast<uint64_t>(&needed);
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  const auto result=int32_t(native.rax);
  if(!native.unsupported && (result==0 || result==out_of_memory)) {
   const size_t written=out && pool && result==0 ? needed : 0;
   if(written>bytes.size()) return "HTTP_URI_POOL_RESULT";
   struct Output { uint64_t address,size,alignment; const void* cell; };
   const Output outputs[]={{required,sizeof(needed),8,&needed},{out,uri.size(),8,uri.data()},{pool,written,1,bytes.data()}};
   std::array<uint64_t,3> hosts{};
   for(size_t i=0;i<hosts.size();++i) {
    const auto& cell=outputs[i];
    if(!cell.address || !cell.size) continue;
    if(cell.address%cell.alignment) return "HTTP_URI_OUTPUT_ALIGNMENT";
    if(const auto* error=validate_output(cell.address,cell.size,hosts[i],false)) return error;
    const M::FiberProtectedRange input{source,strings[1].size()+1,"http_uri_source"};
    if(M::CheckFiberRanges(cell.address,cell.size,&input,1)) return "HTTP_URI_INPUT_ALIAS";
    for(size_t j=0;j<i;++j) if(hosts[j]) {
     const M::FiberProtectedRange other{outputs[j].address,outputs[j].size,"http_uri_output"};
     if(M::CheckFiberRanges(cell.address,cell.size,&other,1)) return "HTTP_URI_OUTPUT_ALIAS";
    }
   }
   for(size_t pos=8;pos<=56;pos+=8) {
    uint64_t pointer=0;
    std::memcpy(&pointer,uri.data()+pos,sizeof(pointer));
    if(!pointer) continue;
    const auto base=reinterpret_cast<uint64_t>(bytes.data());
    if(pointer<base || pointer-base>=written) return "HTTP_URI_POINTER_RESULT";
    pointer=pool+(pointer-base);
    std::memcpy(uri.data()+pos,&pointer,sizeof(pointer));
   }
   for(size_t i=0;i<hosts.size();++i) if(hosts[i] &&
       !M::CpuDestination(outputs[i].address,hosts[i],outputs[i].size)) return "HTTP_URI_CPU_DESTINATION";
   for(size_t i=0;i<hosts.size();++i) if(hosts[i] &&
       mach_vm_write(mach_task_self(),hosts[i],reinterpret_cast<vm_offset_t>(outputs[i].cell),mach_msg_type_number_t(outputs[i].size))!=KERN_SUCCESS) return "HTTP_URI_OUTPUT_COPY";
  }
  call.rax=native.rax;
  call.unsupported=native.unsupported;
  return nullptr;
 }
 alignas(8) std::array<std::byte,16> nat{};
 alignas(8) std::array<std::byte,32> web_option{};
 uint64_t web_status=0,web_response_size=0,web_error=0;
 char web_error_byte=0;
 if(binding.route==Route::WebSend && call.gp[3]) {
  const auto guest=call.gp[3];
  if(guest>UINT64_MAX-web_option.size() || guest%8) return "NP_WEBAPI2_RESPONSE_OPTION";
  std::array<uint64_t,2> error_option{};
  if(!ReadHleSnapshot(guest+8,&error_option,sizeof(error_option),8)) return "NP_WEBAPI2_RESPONSE_OPTION";
  if(const auto* error=validate_output(guest,4,web_status)) return error;
  if(const auto* error=validate_output(guest+24,8,web_response_size)) return error;
  if(error_option[0] && error_option[1]) {
   if(const auto* error=validate_output(error_option[0],1,web_error)) return error;
   error_option[0]=reinterpret_cast<uint64_t>(&web_error_byte);
  } else error_option[0]=0;
  std::memcpy(web_option.data()+8,error_option.data(),sizeof(error_option));
  native.gp[3]=reinterpret_cast<uint64_t>(web_option.data());
 }
 uint64_t rtc_tick=0;
 if(binding.route==Route::NatInfo) {
  uint32_t size=0;
  if(!ReadHleSnapshot(call.gp[0],&size,sizeof(size),alignof(uint32_t)) || size!=nat.size()) return "NET_CTL_NAT_INFO_SIZE";
  std::memcpy(nat.data(),&size,sizeof(size));
 }
 if(binding.route==Route::RtcFormat && call.gp[0]) {
  const int32_t minutes=int32_t(call.gp[2]);
  if(minutes < -1439 || minutes > 1439) return "RTC_FORMAT_TIMEZONE";
  if(call.gp[1]) {
   if(!ReadHleSnapshot(call.gp[1],&rtc_tick,sizeof(rtc_tick),alignof(uint64_t)) || rtc_tick>uint64_t(INT64_MAX)-uint64_t(std::max(0,minutes))*60000000ull) return "RTC_FORMAT_TICK";
   native.gp[1]=reinterpret_cast<uint64_t>(&rtc_tick);
  }
 }
 if(binding.spans.back().alignment && binding.spans.back().slot==6) {
  if(!ReadHleSnapshot(call.stack_args,&native.stack0,sizeof(native.stack0),alignof(uint64_t))) return "PLUGIN_HLE_STACK";
  native.has_stack0=true;
 }
 if(binding.route==Route::TimeConvert) {
  using Libs::LibKernel::KernelTimesec;
  static_assert(sizeof(KernelTimesec)==16 && alignof(KernelTimesec)==8);
  alignas(8) std::array<std::array<std::byte,16>,3> cells{};
  std::array<uint64_t,3> hosts{};
  for(size_t i=0;i<3;++i) {
   const auto& span=binding.spans[i];
   const auto address=call.gp[span.slot];
   if(!address) continue;
   if(address%span.alignment) return "KERNEL_TIME_OUTPUT_ALIGNMENT";
   if(const auto* error=validate_output(address,span.bytes,hosts[i],false)) return error;
   native.gp[span.slot]=reinterpret_cast<uint64_t>(cells[i].data());
   for(size_t j=0;j<i;++j) {
    const auto& prior=binding.spans[j];
    const auto other=call.gp[prior.slot];
    if(!other) continue;
    const M::FiberProtectedRange range{other,prior.bytes,"time_output"};
    if(M::CheckFiberRanges(address,span.bytes,&range,1)) return "KERNEL_TIME_OUTPUT_ALIAS";
   }
  }
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  if(!native.unsupported && int32_t(native.rax)==0) {
   for(size_t i=0;i<3;++i) if(hosts[i]) {
    const auto& span=binding.spans[i];
    if(!M::CpuDestination(call.gp[span.slot],hosts[i],span.bytes)) return "KERNEL_TIME_CPU_DESTINATION";
   }
   for(size_t i=0;i<3;++i) if(hosts[i] &&
       mach_vm_write(mach_task_self(),hosts[i],reinterpret_cast<vm_offset_t>(cells[i].data()),binding.spans[i].bytes)!=KERN_SUCCESS) return "KERNEL_TIME_OUTPUT_COPY";
  }
  call.rax=native.rax;
  call.unsupported=native.unsupported;
  return nullptr;
 }
 uint64_t nat_output=0;
 if(!auth_early) for(const auto& span:binding.spans) {
  if(!span.alignment) break;
  auto& arg=span.slot==6 ? native.stack0 : native.gp[span.slot];
  if(!arg) {
   if(span.required) return "PLUGIN_HLE_REQUIRED_POINTER";
   continue;
  }
  uint64_t bytes=span.bytes;
  if(span.capacity_slot>=0) {
   const auto capacity=call.gp[span.capacity_slot];
   if(bytes) bytes=std::min(bytes,capacity);
   else {
    // shortcut: the bridge caps raw buffers at 64 KiB, raise the cap after observing a larger valid caller.
    if(capacity>65536) return "PLUGIN_HLE_BUFFER_LIMIT";
    bytes=capacity;
   }
   if(!bytes) continue;
  }
  if(arg%span.alignment || arg>UINT64_MAX-span.offset) return "PLUGIN_HLE_MEMORY";
  const auto guest=arg+span.offset;
  uint64_t host=0;
  if(span.write) {
   if(const auto* error=validate_output(guest,bytes,host)) return error;
  } else if(!HlePointerForOutput(guest,bytes,false,&host,RetainedOutput::Foreign,false)) return "PLUGIN_HLE_MEMORY";
  if(binding.route==Route::NatInfo) {
   nat_output=host;
   arg=reinterpret_cast<uint64_t>(nat.data());
  } else arg=host-span.offset;
 }
#if defined(KYTY_FEX_TEST_HOOKS)
 NativeEntry(import.dbg_name);
#endif
 HleAdapterCall(import,&native);
 if(!native.unsupported && web_status && uint32_t(native.rax)==0x80553407u) {
  if(mach_vm_write(mach_task_self(),web_status,reinterpret_cast<vm_offset_t>(web_option.data()),4)!=KERN_SUCCESS ||
     mach_vm_write(mach_task_self(),web_response_size,reinterpret_cast<vm_offset_t>(web_option.data()+24),8)!=KERN_SUCCESS ||
     (web_error && mach_vm_write(mach_task_self(),web_error,reinterpret_cast<vm_offset_t>(&web_error_byte),1)!=KERN_SUCCESS)) return "NP_WEBAPI2_RESPONSE_COPY";
 }
 if(!native.unsupported && nat_output && native.rax==0 &&
    mach_vm_write(mach_task_self(),nat_output,reinterpret_cast<vm_offset_t>(nat.data()+4),12)!=KERN_SUCCESS) return "NET_CTL_NAT_INFO_COPY";
 if(!native.unsupported && binding.return_self>=0) {
  if(native.rax!=native.gp[binding.return_self]) return "PLUGIN_HLE_RETURN_SELF";
  native.rax=call.gp[binding.return_self];
 }
 call.rax=native.rax;
 call.unsupported=native.unsupported;
 return nullptr;
} catch(const std::bad_alloc&) {
 return "PLUGIN_HLE_ALLOCATION";
}
#endif
#if defined(KYTY_FEX_GUEST)
template<class T,class Invoke>
const char* FixedHleOutput(uint64_t guest,uint64_t rsp,SysvCall& call,Invoke invoke) try {
 if(!guest) return invoke(nullptr);
 namespace M=Libs::LibKernel::Memory;
 std::lock_guard registry(child_registry_mutex);
 M::FiberMemoryGuard memory;
 uint64_t host=0;
 const char* branch=nullptr;
 constexpr size_t bytes=sizeof(T);
 if(guest%alignof(T) || !M::CheckGuestWrite(guest,bytes) || !HlePointerForOutput(guest,bytes,true,&host,RetainedOutput::Foreign,false) || ActiveCodeGuest(guest,bytes,&branch)) return "HLE_FIXED_OUTPUT_MEMORY";
 if(const char* error=CheckHleOutputResources(guest,bytes,rsp,"HLE_FIXED_OUTPUT_FIBER")) return error;
 T cell{};
 if(const char* error=invoke(&cell)) return error;
 if(call.rax!=0) return nullptr;
#if defined(KYTY_FEX_GUEST)
 if(!M::CpuDestination(guest,host,bytes)) return "HLE_FIXED_OUTPUT_CPU_DESTINATION";
#endif
 if(mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(&cell),bytes)!=KERN_SUCCESS) return "HLE_FIXED_OUTPUT_COPY";
 return nullptr;
} catch(const std::bad_alloc&) {
 return "HLE_FIXED_OUTPUT_ALLOCATION";
}

const char* AgcCreateInterpolantMapping2Call(SysvCall& call,uint64_t rsp) try {
 using namespace Libs::Graphics;
 namespace M=Libs::LibKernel::Memory;
 static_assert(std::is_same_v<decltype(&Agc::AgcCreateInterpolantMapping2),int (KYTY_SYSV_ABI *)(ShaderRegister*,const Shader*,const Shader*)>);
 static_assert(sizeof(ShaderRegister)==8 && alignof(ShaderRegister)==4 && sizeof(ShaderSemantic)==4 && alignof(ShaderSemantic)==4);
 static_assert(alignof(Shader)==8 && offsetof(Shader,input_semantics)==0x30 && offsetof(Shader,output_semantics)==0x38 && offsetof(Shader,num_input_semantics)==0x50 && offsetof(Shader,num_output_semantics)==0x56);
 const auto out=call.gp[0],gs=call.gp[1],ps=call.gp[2];
 if(!out || out%alignof(ShaderRegister)) return "AGC_INTERPOLANT2_OUTPUT";
 std::array<ShaderRegister,ShaderMappedData::MaxInputSemantics> registers{};
 static_assert(sizeof(registers)==256);
 std::unique_lock registry(child_registry_mutex,std::defer_lock);
 std::optional<RegistryReadHold> lean; // X86HleLean(2): no R, no inventory read (CheckHleOutputResources)
 if(X86HleLean(2)) lean.emplace(); else registry.lock();
 M::FiberMemoryGuard memory;
 std::array<M::FiberProtectedRange,6> reads{};
 size_t read_count=0;
 const auto snapshot=[&](uint64_t address,void* cell,size_t size,size_t alignment) {
  if(read_count==reads.size() || !ReadHleSnapshot(address,cell,size,alignment)) return false;
  reads[read_count++]={address,size,"agc_interpolant_semantics"};
  return true;
 };
 const auto field=[&](uint64_t base,size_t offset,auto& cell) {
  return base%alignof(Shader)==0 && base<=UINT64_MAX-offset && snapshot(base+offset,&cell,sizeof(cell),alignof(decltype(cell)));
 };
 Shader pixel{},geometry{};
 if(ps && !field(ps,offsetof(Shader,num_input_semantics),pixel.num_input_semantics)) return "AGC_INTERPOLANT2_PS_HEADER";
 if(pixel.num_input_semantics>registers.size()) return "AGC_INTERPOLANT2_COUNT";
 std::array<ShaderSemantic,ShaderMappedData::MaxInputSemantics> inputs{};
 std::vector<ShaderSemantic> outputs;
 if(pixel.num_input_semantics) {
  uint64_t address=0;
  if(!field(ps,offsetof(Shader,input_semantics),address) || !snapshot(address,inputs.data(),pixel.num_input_semantics*sizeof(ShaderSemantic),alignof(ShaderSemantic))) return "AGC_INTERPOLANT2_PS_SEMANTICS";
  pixel.input_semantics=inputs.data();
  if(!gs || !field(gs,offsetof(Shader,num_output_semantics),geometry.num_output_semantics)) return "AGC_INTERPOLANT2_GS_HEADER";
  if(geometry.num_output_semantics) {
   if(!field(gs,offsetof(Shader,output_semantics),address) || !address) return "AGC_INTERPOLANT2_GS_SEMANTICS";
   outputs.resize(geometry.num_output_semantics);
   if(!snapshot(address,outputs.data(),outputs.size()*sizeof(ShaderSemantic),alignof(ShaderSemantic))) return "AGC_INTERPOLANT2_GS_SEMANTICS";
   geometry.output_semantics=outputs.data();
  }
 }
 uint64_t host=0;
 const char* branch=nullptr;
 constexpr size_t bytes=sizeof(registers);
 if(!M::CheckGuestWrite(out,bytes) || !HlePointerForOutput(out,bytes,true,&host,RetainedOutput::Foreign,false) || ActiveCodeGuest(out,bytes,&branch)) return "AGC_INTERPOLANT2_OUTPUT";
 if(const char* error=CheckHleOutputResources(out,bytes,rsp,"AGC_INTERPOLANT2_FIBER")) return error;
 if(M::CheckFiberRanges(out,bytes,reads.data(),read_count)) return "AGC_INTERPOLANT2_INPUT_ALIAS_OR_UNPROVEN";
 const int result=Agc::AgcCreateInterpolantMapping2(registers.data(),pixel.num_input_semantics ? &geometry : nullptr,ps ? &pixel : nullptr);
 if(result==0) {
#if defined(KYTY_FEX_GUEST)
  if(!M::CpuDestination(out,host,bytes)) return "AGC_INTERPOLANT2_CPU_DESTINATION";
#endif
  if(mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(registers.data()),bytes)!=KERN_SUCCESS) return "AGC_INTERPOLANT2_COPY";
 }
 SetSysvResult(&call,result);
 return nullptr;
} catch(const std::bad_alloc&) {
 return "AGC_INTERPOLANT2_ALLOCATION";
}
#endif
const char* FontVerticalLayoutCall(const Import& import,SysvCall& call,uint64_t rsp) {
 namespace M=Libs::LibKernel::Memory;
 Libs::Font::FontVerticalLayout layout{};
 static_assert(sizeof(layout)==12 && alignof(Libs::Font::FontVerticalLayout)==4);
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 const auto out=call.gp[1];
 if(!call.gp[0] || !out) {
  native.gp[0]=native.gp[1]=0;
  invoke();
  return nullptr;
 }
 std::lock_guard registry(child_registry_mutex);
 M::FiberMemoryGuard memory;
 uint64_t host=0;
 if(!M::CheckGuestWrite(out,sizeof(layout)) || !HlePointer(out,sizeof(layout),true,&host)) return "FONT_VERTICAL_LAYOUT_OUTPUT";
 const char* code=nullptr;
 if(ActiveCodeGuest(out,sizeof(layout),&code)) return "FONT_VERTICAL_LAYOUT_CODE";
 if(const char* error=CheckHleOutputResources(out,sizeof(layout),rsp,"FONT_VERTICAL_LAYOUT_FIBER")) return error;
 // The native only logs the handle; its guest bits need no registry lookup.
 native.gp[1]=reinterpret_cast<uint64_t>(&layout);
 invoke();
 if(!native.unsupported && int(native.rax)==0) {
  if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&layout),sizeof(layout))!=KERN_SUCCESS) return "FONT_VERTICAL_LAYOUT_COPY";
 }
 return nullptr;
}
const char* VideoOutCall(VideoOutService service,const Import& import,SysvCall& call,uint64_t rsp) {
 namespace M=Libs::LibKernel::Memory;
 using V=VideoOutService;
 using namespace Libs::VideoOut;
 using Libs::LibKernel::EventQueue::KernelEvent;
 static_assert(sizeof(KernelEvent)==32 && alignof(KernelEvent)==8 && offsetof(KernelEvent,udata)==24);
 if(!import.host_function || !import.adapter || reinterpret_cast<HleAdapterFn>(import.adapter)!=import.signature->adapter) return "VIDEO_OUT_ADAPTER_BINDING";
 auto adapter=reinterpret_cast<HleAdapterFn>(import.adapter);
 SysvCall native=call;
 native.memory_base=0; native.guest_args=false;
 native.pointer=nullptr;
 const auto invoke=[&](bool release_epoch) -> const char* {
  EpochBlockGuest epoch;
  if(release_epoch) {
   epoch.Release();
   if(!epoch.Released()) return "VIDEO_OUT_EPOCH";
  }
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  try { adapter(import.host_function,&native); }
  catch(const std::bad_alloc&) { return "VIDEO_OUT_NATIVE_ALLOCATION"; }
  epoch.Reacquire();
  if(release_epoch && EventFlagStopping()) return "VIDEO_OUT_ABORTED";
  if(native.unsupported) return "VIDEO_OUT_ADAPTER";
  call.rax=native.rax;
  return nullptr;
 };
 const auto input=[](uint64_t guest,auto& cell) {
  M::FiberMemoryGuard memory;
  return ReadHleSnapshot(guest,&cell,sizeof(cell),alignof(std::remove_reference_t<decltype(cell)>));
 };
 const auto output=[&](unsigned arg,auto& cell,bool release_epoch,bool reads_option=false) -> const char* {
  using T=std::remove_reference_t<decltype(cell)>;
  const auto guest=call.gp[arg];
  if(!guest) return invoke(release_epoch);
  const auto validate=[&](uint64_t* host) -> const char* {
   if(guest%alignof(T) || !M::CheckGuestWrite(guest,sizeof(T)) || !HlePointerForOutput(guest,sizeof(T),true,host,RetainedOutput::Foreign,false)) return service==V::VblankStatus ? "VIDEO_VBLANK_STATUS_OUTPUT" : "VIDEO_OUT_OUTPUT_MEMORY";
   const char* branch=nullptr;
   if(ActiveCodeGuest(guest,sizeof(T),&branch)) return "VIDEO_OUT_OUTPUT_CODE";
   return CheckHleOutputResources(guest,sizeof(T),rsp,"VIDEO_OUT_OUTPUT_FIBER");
  };
  uint64_t host=0, generation=0;
  {
   std::lock_guard registry(child_registry_mutex);
   M::FiberMemoryGuard memory;
   if(const char* error=validate(&host)) return error;
   if(M::TryGpuCodeVmGeneration(generation)!=M::DirectCpuStatus::Ready) return "VIDEO_OUT_OUTPUT_VM_UNPROVEN";
   if constexpr(std::is_same_v<T,VideoOutBufferAttribute2>) {
    if(reads_option && !ReadHleSnapshot(guest+offsetof(T,option),&cell.option,sizeof(cell.option),alignof(uint64_t))) return "VIDEO_OUT_ATTRIBUTE_INPUT";
   }
  }
  native.gp[arg]=reinterpret_cast<uint64_t>(&cell);
  if(const char* error=invoke(release_epoch)) return error;
  if constexpr(!std::is_same_v<T,VideoOutBufferAttribute2>) if(int32_t(native.rax)!=0) return nullptr;
  size_t offset=0, bytes=sizeof(T);
  if constexpr(std::is_same_v<T,VideoOutBufferAttribute2>) {
   if(reads_option) { offset=offsetof(T,option); bytes=sizeof(cell.option); }
  }
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
  if(EventFlagStopping()) return "VIDEO_OUT_ABORTED";
  uint64_t current_generation=0;
  if(M::TryGpuCodeVmGeneration(current_generation)!=M::DirectCpuStatus::Ready) return "VIDEO_OUT_OUTPUT_VM_UNPROVEN";
#if defined(KYTY_FEX_GUEST)
  // Only a VM change on this output, or on a current view of its bytes, refuses; an edit elsewhere does not.
  const char* vm=nullptr;
  if(current_generation!=generation && !M::VmRangeUnchanged(generation,guest,sizeof(T),&vm)) { return "VIDEO_OUT_OUTPUT_VM_CHANGED"; }
#else
  if(current_generation!=generation) return "VIDEO_OUT_OUTPUT_VM_CHANGED";
#endif
  if(const char* error=validate(&host)) return error;
  // No watch replay while holding the registry and VM guards.
  if(mach_vm_write(mach_task_self(),host+offset,reinterpret_cast<vm_offset_t>(&cell)+offset,mach_msg_type_number_t(bytes))!=KERN_SUCCESS) return "VIDEO_OUT_OUTPUT_COPY";
  return nullptr;
 };
 switch(service) {
 case V::Scalar: return invoke(false);
 case V::Driver: return invoke(true);
 case V::FlipStatus: { VideoOutFlipStatus status{}; return output(1,status,true); }
 case V::VblankStatus: { VideoOutVblankStatus status{}; return output(1,status,true); }
 case V::OutputStatus: { VideoOutOutputStatus status{}; return output(1,status,true); }
 case V::InitOptions: { VideoOutOutputOptions options{}; return output(0,options,false); }
 case V::AddAttributeOption:
 case V::SetAttribute: {
  if(!call.gp[0]) return "VIDEO_OUT_ATTRIBUTE_NULL";
  std::array<uint64_t,2> slots{};
  if(service==V::SetAttribute) {
   if(!input(call.stack_args,slots)) return "VIDEO_OUT_ATTRIBUTE_STACK";
   native.stack_args=reinterpret_cast<uint64_t>(slots.data());
   native.has_stack0=false;
  }
  VideoOutBufferAttribute2 attribute{};
  return output(0,attribute,false,service==V::AddAttributeOption);
 }
 case V::ChangeAttribute: {
  VideoOutBufferAttribute2 attribute{};
  if(call.gp[2]) {
   if(!call.gp[3] && !input(call.gp[2],attribute)) return "VIDEO_OUT_ATTRIBUTE_INPUT";
   native.gp[2]=reinterpret_cast<uint64_t>(&attribute);
  }
  return invoke(true);
 }
 case V::RegisterBuffers:
  try { return VideoOutRegisterBuffers2Guest(call,import.host_function,adapter,&call); }
  catch(const std::bad_alloc&) { return "VIDEO_OUT_NATIVE_ALLOCATION"; }
 case V::ReadEvent:
 case V::EventData: {
  KernelEvent event{};
  if(call.gp[0] && (service==V::ReadEvent || call.gp[1])) {
   if(!input(call.gp[0],event)) return "VIDEO_OUT_EVENT_INPUT";
   native.gp[0]=reinterpret_cast<uint64_t>(&event);
  } else native.gp[0]=0;
  if(service==V::ReadEvent || !call.gp[0]) return invoke(false);
  int64_t data=0;
  return output(1,data,false);
 }
 }
 return "VIDEO_OUT_BRIDGE_ROUTE";
}
#if defined(KYTY_FEX_GUEST)
#include "guestAvPlayer.inc.h"
#endif
using JsonParserRoot=std::unique_ptr<Libs::LibJson2::JsonValue,decltype(&Libs::LibJson2::JsonValueDelete)>;
struct JsonParserOwner {
 uint64_t guest;
 uint32_t type;
 JsonParserRoot root;
};
std::unordered_map<uint64_t,JsonParserOwner> json_parser_roots;
struct JsonParserBorrow {
 uint64_t owner;
 const Libs::LibJson2::JsonValue* value;
 uint64_t scalar_projection=0;
};
std::unordered_map<uint64_t,JsonParserBorrow> json_parser_borrows;

// Called with the child registry, JSON registry and guest VM guards held.
const char* ResolveJsonValue(uint64_t self,std::array<uint8_t,32>& cell,uint64_t& owner,
                             uint32_t& type,const Libs::LibJson2::JsonValue*& value) {
 using Libs::LibJson2::JsonValue;
 if(self>JsonNullBorrow) {
  const auto borrowed=json_parser_borrows.find(self);
  if(borrowed==json_parser_borrows.end()) return "JSON_VALUE_BORROW_UNKNOWN";
  owner=borrowed->second.owner;
  value=borrowed->second.value;
  std::memcpy(&type,reinterpret_cast<const uint8_t*>(value)+28,sizeof(type));
 } else if(self && self!=JsonNullBorrow) {
  uint64_t host=0,token=0;
  mach_vm_size_t got=0;
  if(self%8 || !HlePointer(self,cell.size(),false,&host) ||
     GuestMachRead(host,cell.size(),reinterpret_cast<mach_vm_address_t>(cell.data()),&got)!=KERN_SUCCESS || got!=cell.size()) return "JSON_VALUE_READ_MEMORY";
  std::memcpy(&type,cell.data()+28,sizeof(type));
  std::memcpy(&token,cell.data()+16,sizeof(token));
  if(type>7) return "JSON_VALUE_READ_TYPE";
  const auto root=type>=5 ? json_parser_roots.find(token) : json_parser_roots.end();
  if(root!=json_parser_roots.end()) {
   if(root->second.guest!=self || root->second.type!=type) return "JSON_PARSE_TOKEN_OWNER";
   owner=token;
   value=root->second.root.get();
  } else {
   if(type>=6) return "JSON_VALUE_READ_TOKEN";
   if(type==5) {
    const auto str=json_value_strings.find(token);
    if(str==json_value_strings.end()) return "JSON_VALUE_READ_TOKEN";
    std::memcpy(cell.data()+16,&str->second,sizeof(str->second));
   }
   std::fill_n(cell.begin(),16,0);
   value=reinterpret_cast<const JsonValue*>(cell.data());
  }
 }
 return nullptr;
}

const char* JsonReadValue(const Import& import,SysvCall& call) {
 namespace M=Libs::LibKernel::Memory;
 using Libs::LibJson2::JsonValue;
 std::lock_guard registry(child_registry_mutex);
 std::lock_guard json(json_string_mutex);
 M::FiberMemoryGuard memory;
 const bool index_string=import.dbg_name=="LibJson2::JsonValueIndexString";
 const bool refer_key=import.dbg_name=="LibJson2::JsonValueReferValueKey";
 const bool index=index_string || refer_key || import.dbg_name=="LibJson2::JsonValueIndexUInt";
 alignas(8) std::array<uint8_t,32> cell{};
 uint64_t owner=0;
 uint32_t type=0;
 const JsonValue* value=nullptr;
 if(const auto* error=ResolveJsonValue(call.gp[0],cell,owner,type,value)) return error;
 try {
  std::string key;
  if(index_string && type==7 && call.gp[1] && JsonGuestString(call.gp[1],&key)) return "JSON_VALUE_INDEX_KEY";
  SysvCall native=call; native.memory_base=0; native.guest_args=false;
  native.gp[0]=reinterpret_cast<uint64_t>(value);
  if(index_string) native.gp[1]=type==7 && call.gp[1] ? reinterpret_cast<uint64_t>(key.c_str()) : 0;
  std::string* key_impl=nullptr;
  if(refer_key) {
   native.gp[1]=0;
   if(type==7 && call.gp[1]) {
    uint64_t host=0,token=0;
    mach_vm_size_t got=0;
    if(call.gp[1]%8 || !HlePointer(call.gp[1],sizeof(token),false,&host) ||
       GuestMachRead(host,sizeof(token),reinterpret_cast<mach_vm_address_t>(&token),&got)!=KERN_SUCCESS || got!=sizeof(token))
     return "JSON_VALUE_REFER_KEY_MEMORY";
    if(token) {
     const auto entry=json_strings.find(token);
     if(entry==json_strings.end() || entry->second.guest!=call.gp[1]) return "JSON_VALUE_REFER_KEY_OWNER";
     key_impl=entry->second.impl.get();
     native.gp[1]=reinterpret_cast<uint64_t>(&key_impl);
    }
   }
  }
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.unsupported=native.unsupported;
  if(native.unsupported) {
   call.rax=native.rax;
   return nullptr;
  }
  const bool boolean=import.dbg_name=="LibJson2::JsonValueGetBoolean";
  const bool integer=import.dbg_name=="LibJson2::JsonValueGetInteger";
  if(boolean || integer || import.dbg_name=="LibJson2::JsonValueGetReal") {
   static_assert(sizeof(bool)==1);
   const auto* scalar=reinterpret_cast<const std::byte*>(native.rax);
   const auto* result_error=integer ? "JSON_VALUE_INTEGER_RESULT" : (boolean ? "JSON_VALUE_BOOLEAN_RESULT" : "JSON_VALUE_REAL_RESULT");
   if(!scalar) return result_error;
   const bool matching_type=integer ? (type==2 || type==3) : type==(boolean ? 1u : 4u);
   if(matching_type && !owner) {
    if(scalar!=reinterpret_cast<const std::byte*>(cell.data()+16)) return result_error;
    call.rax=call.gp[0]+16;
    return nullptr;
   }
   static uint64_t false_projection=0,real_zero_projection=0,integer_zero_projection=0;
   auto& fallback=integer ? integer_zero_projection : (boolean ? false_projection : real_zero_projection);
   auto& projection=matching_type ? json_parser_borrows.at(call.gp[0]).scalar_projection : fallback;
   if(!projection) {
    const auto size=integer ? sizeof(int64_t) : (boolean ? sizeof(bool) : sizeof(double));
    projection=M::PublishJsonProjection({scalar,size});
    if(!projection) return integer ? "JSON_VALUE_INTEGER_PROJECTION" : (boolean ? "JSON_VALUE_BOOLEAN_PROJECTION" : "JSON_VALUE_REAL_PROJECTION");
   }
   call.rax=projection;
   return nullptr;
  }
  if(!index) {
   call.rax=native.rax;
   return nullptr;
  }
  const auto* member=reinterpret_cast<const JsonValue*>(native.rax);
  if(refer_key && !member) {
   call.rax=0;
  } else if(Libs::LibJson2::JsonValueIsStaticNull(member)) {
   call.rax=JsonNullBorrow;
  } else {
   if(!owner || !member) return "JSON_VALUE_INDEX_NATIVE_RESULT";
   const auto prior=std::find_if(json_parser_borrows.begin(),json_parser_borrows.end(),[&](const auto& entry) {
    return entry.second.owner==owner && entry.second.value==member;
   });
   if(prior!=json_parser_borrows.end()) {
    call.rax=prior->first;
   } else {
    if(next_json_string>=0x8fffffffffffffffull) return "JSON_TOKEN_EXHAUSTED";
    const auto token=++next_json_string;
    json_parser_borrows.emplace(token,JsonParserBorrow{owner,member});
    call.rax=token;
   }
  }
  return nullptr;
 } catch(const std::bad_alloc&) { return "JSON_VALUE_READ_ALLOCATION"; }
}
const char* JsonStringReadCall(const Import& import,SysvCall& call,uint64_t rsp) {
 namespace M=Libs::LibKernel::Memory;
 const bool length=import.dbg_name=="LibJson2::JsonStringLength";
 const bool convert=import.dbg_name=="LibJson2::JsonValueToString";
 const uint64_t self=call.gp[convert ? 1 : 0];
 if(convert && !self) return nullptr;
 std::lock_guard registry(child_registry_mutex);
 std::lock_guard json(json_string_mutex);
 M::FiberMemoryGuard memory;
 uint64_t token=0,host=0;
 if(self) {
  mach_vm_size_t got=0;
  if(self%8 || !HlePointer(self,sizeof(token),convert,&host) ||
     GuestMachRead(host,sizeof(token),reinterpret_cast<mach_vm_address_t>(&token),&got)!=KERN_SUCCESS ||
     got!=sizeof(token)) return "JSON_STRING_MEMORY";
 }
 auto entry=json_strings.find(token);
 if((convert || token) && (entry==json_strings.end() || entry->second.guest!=self))
  return "JSON_STRING_OWNER";

 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
  call.unsupported=native.unsupported;
 };
 try {
  if(length) {
   auto* impl=token ? entry->second.impl.get() : nullptr;
   native.gp[0]=reinterpret_cast<uint64_t>(&impl);
   invoke();
   call.rax=native.rax;
  } else if(convert) {
   const char* code=nullptr;
   if(ActiveCodeGuest(self,sizeof(token),&code)) return "JSON_STRING_OUTPUT_CODE";
   if(const auto* error=CheckHleOutputResources(self,sizeof(token),rsp,"JSON_STRING_FIBER")) return error;
   alignas(8) std::array<uint8_t,32> cell{};
   uint64_t owner=0;
   uint32_t type=0;
   const Libs::LibJson2::JsonValue* value=nullptr;
   if(const auto* error=ResolveJsonValue(call.gp[0],cell,owner,type,value)) return error;
   std::string converted;
   auto* impl=&converted;
   native.gp[0]=reinterpret_cast<uint64_t>(value);
   native.gp[1]=reinterpret_cast<uint64_t>(&impl);
   invoke();
   if(native.unsupported) return nullptr;
   auto& string=entry->second;
   if(string.projection && !M::ReleaseJsonProjection(string.projection)) return "JSON_STRING_PROJECTION_RELEASE";
   string.projection=0;
   string.impl->swap(converted);
   call.rax=native.rax;
  } else {
   static uint64_t empty_projection=0;
   auto& projection=token ? entry->second.projection : empty_projection;
   if(!projection) {
    auto* impl=token ? entry->second.impl.get() : nullptr;
    native.gp[0]=reinterpret_cast<uint64_t>(&impl);
    invoke();
    if(native.unsupported) return nullptr;
    const auto* bytes=reinterpret_cast<const char*>(native.rax);
    const auto width=impl ? impl->size()+1 : 1;
    if(!bytes || bytes[width-1]!='\0') return "JSON_STRING_NATIVE_RESULT";
    projection=M::PublishJsonProjection(std::as_bytes(std::span(bytes,width)));
    if(!projection) return "JSON_STRING_PROJECTION_ALLOC";
   }
   call.rax=projection;
  }
 } catch(const std::bad_alloc&) { return "JSON_STRING_ALLOCATION"; }
 return nullptr;
}

const char* JsonValueLifecycleCall(const Import& import,SysvCall& call,uint64_t rsp,bool& handled) {
 namespace M=Libs::LibKernel::Memory;
 constexpr size_t value_bytes=32;
 const bool parse=import.dbg_name=="LibJson2::JsonParserParse";
 const bool assign=import.dbg_name=="LibJson2::JsonValueAssign";
 const bool creates_value=parse || assign;
 handled=creates_value;
 const auto out=call.gp[0],src=call.gp[1],size=call.gp[2];
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 const auto invoke=[&] {
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 if(parse && (!out || !src)) { native.gp[0]=native.gp[1]=0; invoke(); return nullptr; }
 if(assign && (!out || !src || out==src)) { call.rax=out; return nullptr; }
 if(!out) return nullptr;
 std::lock_guard registry(child_registry_mutex);
 std::lock_guard json(json_string_mutex);
 if(!creates_value && json_parser_roots.empty()) return nullptr;
 // Existing String setters may validate guest memory while holding the JSON mutex.
 M::FiberMemoryGuard memory;
 uint64_t host=0;
 if(!HlePointer(out,value_bytes,true,&host)) return creates_value ? "JSON_PARSE_OUTPUT" : nullptr;
 std::array<uint8_t,value_bytes> image{};
 mach_vm_size_t got=0;
 if(GuestMachRead(host,image.size(),reinterpret_cast<mach_vm_address_t>(image.data()),&got)!=KERN_SUCCESS || got!=image.size()) return creates_value ? "JSON_PARSE_OUTPUT_READ" : nullptr;
 uint32_t type=0;
 uint64_t token=0;
 std::memcpy(&type,image.data()+28,sizeof(type));
 std::memcpy(&token,image.data()+16,sizeof(token));
 const auto owned=type>=5 ? json_parser_roots.find(token) : json_parser_roots.end();
 if(!creates_value && owned==json_parser_roots.end()) return nullptr;
 handled=true;
 if(owned!=json_parser_roots.end() && (owned->second.guest!=out || owned->second.type!=type)) return "JSON_PARSE_TOKEN_OWNER";
 // Assign clears then copies, as on x86: a Null or scalar destination owns nothing; a String/Array/Object token is refused.
 const bool scalar_destination=assign && type<=4;
 if(creates_value && ((!scalar_destination && type!=0) ||
    std::any_of(image.begin(),image.begin()+(scalar_destination ? 16 : 24),[](uint8_t byte){return byte!=0;})))
  return assign ? "JSON_ASSIGN_DESTINATION" : "JSON_PARSE_DESTINATION";
 const char* code=nullptr;
 if(out%8 || !M::CheckGuestWrite(out,value_bytes)) return "JSON_PARSE_OUTPUT";
 if(ActiveCodeGuest(out,value_bytes,&code)) return "JSON_PARSE_OUTPUT_CODE";
 if(const char* error=CheckHleOutputResources(out,value_bytes,rsp,"JSON_PARSE_FIBER")) return error;
 const auto publish=[&] {
  return GuestMachWrite(host,reinterpret_cast<vm_offset_t>(image.data()),image.size())==KERN_SUCCESS;
 };
 if(!creates_value) {
  try {
   for(auto& [_,borrow]:json_parser_borrows) if(borrow.owner==token && borrow.scalar_projection) {
    if(!M::ReleaseJsonProjection(borrow.scalar_projection)) return "JSON_VALUE_SCALAR_RELEASE";
    borrow.scalar_projection=0;
   }
  } catch(const std::bad_alloc&) { return "JSON_VALUE_SCALAR_RELEASE"; }
  std::fill_n(image.begin(),24,0); std::fill(image.begin()+28,image.end(),0);
  if(!publish()) return "JSON_PARSE_OUTPUT_COPY";
  std::erase_if(json_parser_borrows,[token](const auto& entry) { return entry.second.owner==token; });
  native.gp[0]=reinterpret_cast<uint64_t>(owned->second.root.get());
  invoke();
  json_parser_roots.erase(owned);
  return nullptr;
 }
 std::vector<char> text;
 alignas(8) std::array<uint8_t,value_bytes> source_cell{};
 if(assign) {
  // The source is a live borrow, static Null or a guest JsonValue (a value the game assigned earlier): resolve it as any reader self.
  uint64_t source_owner=0;
  uint32_t source_type=0;
  const Libs::LibJson2::JsonValue* source=nullptr;
  if(const auto* error=ResolveJsonValue(src,source_cell,source_owner,source_type,source)) return error;
  native.gp[1]=reinterpret_cast<uint64_t>(source ? static_cast<const void*>(source) : source_cell.data());
 } else {
  // The parser holds the VM guard while consuming the copy; a game can parse multi-KiB documents, so bound at 16 MiB.
  if(size>(uint64_t(16)<<20)) return "JSON_PARSE_INPUT_LIMIT";
  try { text.assign(size+1,'\0'); } catch(const std::bad_alloc&) { return "JSON_PARSE_INPUT_LIMIT"; }
  uint64_t source=0;
  if(size && (!HlePointer(src,size,false,&source) ||
      GuestMachRead(source,size,reinterpret_cast<mach_vm_address_t>(text.data()),&got)!=KERN_SUCCESS || got!=size)) return "JSON_PARSE_INPUT";
  native.gp[1]=reinterpret_cast<uint64_t>(text.data());
 }
 try {
  JsonParserRoot root(Libs::LibJson2::JsonValueNew(),Libs::LibJson2::JsonValueDelete);
  native.gp[0]=reinterpret_cast<uint64_t>(root.get());
#if defined(KYTY_FEX_TEST_HOOKS)
  if(assign) NativeEntry(import.dbg_name);
#endif
  invoke();
  if(assign) {
   call.rax=out;
   if(!native.unsupported && native.rax!=native.gp[0]) return "JSON_ASSIGN_NATIVE_RESULT";
  }
  if(native.unsupported || (parse && int32_t(native.rax)!=0)) return nullptr;
  const auto* bytes=reinterpret_cast<const uint8_t*>(root.get());
  std::copy_n(bytes+16,8,image.begin()+16);
  std::copy_n(bytes+28,4,image.begin()+28);
  std::memcpy(&type,image.data()+28,sizeof(type));
  if(type>7) return "JSON_PARSE_NATIVE_TYPE";
  token=0;
  if(type>=5) {
   if(next_json_string>=0x8fffffffffffffffull) return "JSON_TOKEN_EXHAUSTED";
   token=++next_json_string;
   json_parser_roots.emplace(token,JsonParserOwner{out,type,std::move(root)});
   std::memcpy(image.data()+16,&token,sizeof(token));
  }
  if(!publish()) { if(token) json_parser_roots.erase(token); return "JSON_PARSE_OUTPUT_COPY"; }
  if(assign) Trace("JSON_ASSIGN_RESULT type=%u owned=%d",type,int(token!=0));
  else Trace("JSON_PARSE_RESULT bytes=%llu type=%u owned=%d",(unsigned long long)size,type,int(token!=0));
 } catch(const std::bad_alloc&) { return "JSON_PARSE_ALLOCATION"; }
 return nullptr;
}
#endif
const char* EqueueWaitCall(const Import& import,SysvCall& call,[[maybe_unused]] uint64_t rsp) {
 if(import.name!="fzyMKs9kim0[libkernel_v1][libkernel_v1.1][Func]") return "EQUEUE_WAIT_BINDING_REFUSED";
#if defined(KYTY_FEX_GUEST)
 namespace EQ=Libs::LibKernel::EventQueue;
 namespace M=Libs::LibKernel::Memory;
 using Libs::LibKernel::KernelUseconds;
 static_assert(sizeof(EQ::KernelEvent)==32 && alignof(EQ::KernelEvent)==8 && offsetof(EQ::KernelEvent,ident)==0 && offsetof(EQ::KernelEvent,filter)==8 && offsetof(EQ::KernelEvent,flags)==10 && offsetof(EQ::KernelEvent,fflags)==12 && offsetof(EQ::KernelEvent,data)==16 && offsetof(EQ::KernelEvent,udata)==24);
 static_assert(sizeof(int)==4 && sizeof(KernelUseconds)==4 && sizeof(uintptr_t)==8 && sizeof(intptr_t)==8 && sizeof(void*)==8);
 const auto owner=EQ::KernelPinEqueue(int64_t(call.gp[0]));
 const auto early=[&](int result) { SetSysvResult(&call,result); };
 if(!owner) { early(Libs::LibKernel::KERNEL_ERROR_EBADF); return nullptr; }
 const uint64_t events=call.gp[1],out=call.gp[3],timo=call.gp[4];
 const int num=int32_t(call.gp[2]);
 if(events==0) { early(Libs::LibKernel::KERNEL_ERROR_EFAULT); return nullptr; }
 if(num<1) { early(Libs::LibKernel::KERNEL_ERROR_EINVAL); return nullptr; }
 if(out==0) return "EQUEUE_WAIT_COUNT_NULL"; // Native EXIT_NOT_IMPLEMENTED, never an invented errno.
 const uint64_t bytes=uint64_t(num)*sizeof(EQ::KernelEvent);
 // shortcut: the existing inventory bounds each resource at 64MiB, qualify a larger event span only when observed.
 if(bytes>64*1024*1024) return "EQUEUE_WAIT_CAPACITY_UNQUALIFIED";
 if(events%8!=0 || out%4!=0 || (timo!=0 && timo%4!=0)) return "EQUEUE_WAIT_ALIGNMENT";
 struct Retained { bool on=false; ~Retained() { if(on) ReleaseOutput(call_hle_guest); } } retained;
 KernelUseconds timeout=0;
 const auto cells=[&](uint64_t* event_host,uint64_t* count_host) -> const char* {
  const M::FiberProtectedRange return_cell{rsp,8,"hle_return_cell"};
  for(const auto& [address,size]:{std::pair{events,bytes},std::pair{out,uint64_t(4)}}) {
   if(!Common::GuestMemory::Valid(address,size)) return "EQUEUE_WAIT_OUTPUT_BOUNDS";
   if(const char* error=M::CheckFiberRanges(address,size,&return_cell,1)) return error;
   const char* branch=nullptr;
   if(ActiveCodeGuest(address,size,&branch)) return "EQUEUE_WAIT_OUTPUT_CODE";
   const InventoryEntry* hit=nullptr;
   if(const char* error=InventoryOutput(OpEqueueWait,address,size,{},&hit)) { if(hit) InventoryRefusal(OpEqueueWait,address,size,*hit); return error; }
  }
  // Never send a synchronous watch request to the CP under the registry and VM guards.
  if(!HlePointerForOutput(events,bytes,true,event_host,RetainedOutput::Foreign,false) || !HlePointerForOutput(out,4,true,count_host,RetainedOutput::Foreign,false)) return "EQUEUE_WAIT_OUTPUT_MEMORY";
  if(events<out+4 && out<events+bytes) return "EQUEUE_WAIT_ALIAS";
  const Libs::LibKernel::Memory::FiberProtectedRange count_range{out,4,"equeue_count"};
  const long alias=Libs::LibKernel::Memory::DirectAliasEntry(events,bytes,&count_range,1);
  if(alias==-2) return "INVENTORY_UNPROVEN";
  if(alias>=0) return "EQUEUE_WAIT_ALIAS";
  return nullptr;
 };
 {
  uint64_t own_stack=0,own_size=0;
  const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
  std::lock_guard registry(child_registry_mutex);
  if(!g->child) {
   if(!own_known) return "INVENTORY_UNPROVEN";
   principal_stack_guest=own_stack; principal_stack_size=own_size;
  }
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
  uint64_t event_host=0,count_host=0;
  if(const char* error=cells(&event_host,&count_host)) return error;
  if(timo!=0) {
   uint64_t host=0;
   if(!HlePointerForOutput(timo,4,false,&host,RetainedOutput::Foreign,false)) return "EQUEUE_WAIT_TIMEOUT_MEMORY";
   const InventoryEntry* hit=nullptr;
   if(const char* error=InventoryOutput(OpEqueueWait,timo,4,{},&hit)) { if(hit) InventoryRefusal(OpEqueueWait,timo,4,*hit); return error; }
   const Libs::LibKernel::Memory::FiberProtectedRange outputs[]={{events,bytes,"equeue_events"},{out,4,"equeue_count"}};
   for(const auto& target:outputs) if(timo<target.address+target.size && target.address<timo+4) return "EQUEUE_WAIT_ALIAS";
   const long alias=Libs::LibKernel::Memory::DirectAliasEntry(timo,4,outputs,2);
   if(alias==-2) return "INVENTORY_UNPROVEN";
   if(alias>=0) return "EQUEUE_WAIT_ALIAS";
   mach_vm_size_t got=0;
   if(mach_vm_read_overwrite(mach_task_self(),host,4,reinterpret_cast<mach_vm_address_t>(&timeout),&got)!=KERN_SUCCESS || got!=4) return "EQUEUE_WAIT_TIMEOUT_COPY";
  }
  RetainOutput(events,call_hle_guest,bytes); retained.on=true;
  RetainOutput(out,call_hle_guest);
 }
 // A restart after a guest signal keeps the deadline of the interrupted wait.
 std::chrono::steady_clock::time_point deadline{};
 if(timo!=0) {
  deadline=std::chrono::steady_clock::now()+std::chrono::microseconds(timeout);
  std::chrono::steady_clock::time_point saved{};
  if(TakeSuspendedGuestWaitDeadline(&saved)) {
   deadline=saved;
   const auto left=std::chrono::duration_cast<std::chrono::microseconds>(deadline-std::chrono::steady_clock::now()).count();
   timeout=KernelUseconds(std::max<int64_t>(0,left));
  }
 }
 std::vector<EQ::KernelEvent> local;
 try { local.resize(size_t(num)); } catch(const std::bad_alloc&) { return "EQUEUE_WAIT_ALLOCATION"; }
 int count=0;
 EpochBlockGuest epoch;
 epoch.ReleaseNativeWait();
 if(!epoch.Released()) return "EQUEUE_WAIT_EPOCH_NOT_RELEASED";
#if defined(KYTY_FEX_TEST_HOOKS)
 EpochPoint(14,events,1); // E released, no product lock held, wait-output covers both outputs.
#endif
 // The predicate runs at the top of each poll, before PollEventsPinned: true never follows a consumed event.
 // GuestExceptionWaitInterruptPending needs E released, so its answer is kept for after the reacquire.
 static thread_local bool equeue_signal;
 equeue_signal=false;
 const auto result=EQ::KernelWaitEqueuePinned(owner,local.data(),num,&count,timo!=0 ? &timeout : nullptr,[]() {
  if(EventFlagStopping()) return true;
  equeue_signal=GuestExceptionWaitInterruptPending();
  return equeue_signal;
 });
#if defined(KYTY_FEX_TEST_HOOKS)
 EpochPoint(15,events,uint64_t(count)); // Native effects decided, E still released, no product lock held.
#endif
 epoch.Reacquire();
 if(!result && equeue_signal && !EventFlagStopping()) {
  // Nothing consumed: deliver the signal at the HLE exit, then the thunk restarts the wait (SA_RESTART).
  if(timo!=0) SaveSuspendedGuestWaitDeadline(deadline);
  MarkGuestWaitInterruptedForSignal();
  return nullptr;
 }
 if(!result || EventFlagStopping()) return "EQUEUE_WAIT_ABORTED";
 if((*result==0 && (count<1 || count>num)) || (*result==Libs::LibKernel::KERNEL_ERROR_ETIMEDOUT && count!=0) || (*result==Libs::LibKernel::KERNEL_ERROR_EBADF && count!=Libs::LibKernel::KERNEL_ERROR_EBADF)) return "EQUEUE_WAIT_NATIVE_RESULT";
 {
  std::lock_guard registry(child_registry_mutex);
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
  uint64_t event_host=0,count_host=0;
  if(cells(&event_host,&count_host)) { return "EQUEUE_WAIT_OUTPUT_CHANGED"; }
  const uint64_t written=*result==0 ? uint64_t(count)*sizeof(EQ::KernelEvent) : 0;
  if(written!=0 && mach_vm_write(mach_task_self(),event_host,reinterpret_cast<vm_offset_t>(local.data()),mach_msg_type_number_t(written))!=KERN_SUCCESS) return "EQUEUE_WAIT_EVENTS_COPY";
  if(mach_vm_write(mach_task_self(),count_host,reinterpret_cast<vm_offset_t>(&count),4)!=KERN_SUCCESS) return "EQUEUE_WAIT_COUNT_COPY_AFTER_EVENTS";
 }
 SetSysvResult(&call,*result);
 return nullptr;
#else
 return "INVENTORY_UNPROVEN";
#endif
}
const char* AudioOut2OutputPhase(uint64_t address,uint64_t bytes,unsigned op,const char* error,const void* cell=nullptr) {
#if defined(KYTY_FEX_GUEST)
 std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
 if(live_children.load()!=0) registry.lock();
#endif
#if defined(KYTY_FEX_GUEST)
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
 if(cell && AudioOut2Stopping()) return op==13 ? "AUDIOOUT2_USER_CREATE_ABORTED" : "AUDIOOUT2_PORT_GET_STATE_ABORTED";
 uint64_t host=0;
 if(!HlePointer(address,bytes,true,&host)) return error;
#if defined(KYTY_FEX_GUEST)
 if(registry.owns_lock()) { const InventoryEntry* hit=nullptr; if(const char* refused=InventoryOutput(op,address,bytes,{},&hit)) { if(hit) InventoryRefusal(op,address,bytes,*hit); return cell ? error : refused; } }
#endif
 if(cell && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(cell),mach_msg_type_number_t(bytes))!=KERN_SUCCESS) return error;
 return nullptr;
}
// OpUserCreate: host cell only in B, E/R/G absent; C validates current writable output before publishing once.
const char* AudioOut2UserCreateCall(const Import& import,SysvCall& call,uint64_t* handle,AudioOut2OutputTrace* t) {
 const uint64_t out=call.gp[1];
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 if(out && out%alignof(uint64_t)!=0) return "AUDIOOUT2_USER_CREATE_ALIGNMENT";
 if(out) if(const char* error=AudioOut2OutputPhase(out,8,13,"AUDIOOUT2_USER_CREATE_OUTPUT")) return error;
 uintptr_t cell=0; native.gp[1]=out ? reinterpret_cast<uint64_t>(&cell) : 0;
#if defined(KYTY_FEX_GUEST)
 EpochBlockGuest epoch; epoch.Release(); t->epoch_released=epoch.Released();
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 t->held=lock_ranks|(memory_depth ? 4u : 0u);
 if(audio_phase_hook) audio_phase_hook(13,0,out,0);
#endif
 t->native_entered=true;
 try { HleAdapterCall(import,&native); }
 catch(const std::bad_alloc&) { return "AUDIOOUT2_USER_CREATE_NATIVE_ALLOC"; }
 const bool created=int32_t(native.rax)==0;
 *handle=cell;
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 if(audio_phase_hook) audio_phase_hook(13,1,out,cell);
#endif
#if defined(KYTY_FEX_GUEST)
 epoch.Reacquire();
#endif
 const char* late=AudioOut2Stopping() ? "AUDIOOUT2_USER_CREATE_ABORTED" : created ? AudioOut2OutputPhase(out,8,13,"AUDIOOUT2_USER_CREATE_OUTPUT_LATE",&cell) : nullptr;
 if(late && created) {
#if defined(KYTY_FEX_GUEST)
  epoch.Release();
#endif
  t->rollback_attempted=true;
  t->rollback_result=Libs::Audio::AudioOut2::AudioOut2UserDestroy(cell);
  t->rolled_back=t->rollback_result==0;
#if defined(KYTY_FEX_GUEST)
  epoch.Reacquire();
#endif
  if(!t->rolled_back) return "AUDIOOUT2_USER_CREATE_ROLLBACK_FAILED";
 }
 call.rax=native.rax; call.unsupported=native.unsupported;
 return late;
}
// OpPortGetState: the native's unknown-port defaults remain unchanged; only its current output is published in C.
const char* AudioOut2PortGetStateCall(const Import& import,SysvCall& call,std::byte* cell,AudioOut2OutputTrace* t) {
 const uint64_t state=call.gp[1];
 if(state==0) return "AUDIOOUT2_PORT_GET_STATE_NULL";
 if(state%alignof(uint64_t)!=0) return "AUDIOOUT2_PORT_GET_STATE_ALIGNMENT";
 if(const char* error=AudioOut2OutputPhase(state,64,15,"AUDIOOUT2_PORT_GET_STATE_OUTPUT")) return error;
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=reinterpret_cast<uint64_t>(cell);
#if defined(KYTY_FEX_GUEST)
 EpochBlockGuest epoch; epoch.Release(); t->epoch_released=epoch.Released();
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 t->held=lock_ranks|(memory_depth ? 4u : 0u);
 if(audio_phase_hook) audio_phase_hook(15,0,state,0);
#endif
 t->native_entered=true;
 HleAdapterCall(import,&native);
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 if(audio_phase_hook) audio_phase_hook(15,1,state,0);
#endif
#if defined(KYTY_FEX_GUEST)
 epoch.Reacquire();
#endif
 if(AudioOut2Stopping()) return "AUDIOOUT2_PORT_GET_STATE_ABORTED";
 if(int32_t(native.rax)==0) if(const char* error=AudioOut2OutputPhase(state,64,15,"AUDIOOUT2_PORT_GET_STATE_OUTPUT_LATE",cell)) return error;
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
// Validate both optional outputs before either copy; exact alias keeps native's available-queues-last order. The two copies
// are not one transaction: written gets bit 0 once queue_level is published and bit 1 once available_queues is, and a
// failed available_queues copy after a published queue_level has its own refusal.
const char* AudioOut2QueueLevelPhase(const SysvCall& call,const uint32_t* cells=nullptr,unsigned* written=nullptr) {
#if defined(KYTY_FEX_GUEST)
 std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
 if(live_children.load()!=0) registry.lock();
#endif
#if defined(KYTY_FEX_GUEST)
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
 if(AudioOut2Stopping()) return "AUDIOOUT2_QUEUE_LEVEL_ABORTED";
 uint64_t hosts[2]={};
 for(unsigned i=0;i<2;++i) {
  const auto address=call.gp[i+1];
  if(address==0) continue;
  if(address%alignof(uint32_t)!=0) return "AUDIOOUT2_QUEUE_LEVEL_ALIGNMENT";
  if(!HlePointer(address,4,true,&hosts[i])) return cells ? "AUDIOOUT2_QUEUE_LEVEL_OUTPUT_LATE" : "AUDIOOUT2_QUEUE_LEVEL_OUTPUT";
#if defined(KYTY_FEX_GUEST)
  if(registry.owns_lock()) { const InventoryEntry* hit=nullptr; if(const char* error=InventoryOutput(OpQueueLevel,address,4,{},&hit)) { if(hit) InventoryRefusal(OpQueueLevel,address,4,*hit); return cells ? "AUDIOOUT2_QUEUE_LEVEL_OUTPUT_LATE" : error; } }
#endif
 }
 if(cells) for(unsigned i=0;i<2;++i) if(call.gp[i+1]!=0) {
  if(GuestMachWrite(hosts[i],reinterpret_cast<vm_offset_t>(&cells[i]),4)!=KERN_SUCCESS) return written && *written!=0 ? "AUDIOOUT2_QUEUE_LEVEL_AVAILABLE_COPY_AFTER_QUEUE" : "AUDIOOUT2_QUEUE_LEVEL_OUTPUT_LATE";
  if(written) *written|=1u<<i;
 }
 return nullptr;
}
const char* AudioOut2QueueLevelCall(const Import& import,SysvCall& call,uint32_t* cells,AudioOut2OutputTrace* t) {
 if(const char* error=AudioOut2QueueLevelPhase(call)) return error;
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 for(unsigned i=0;i<2;++i) native.gp[i+1]=call.gp[i+1] ? reinterpret_cast<uint64_t>(&cells[i]) : 0;
#if defined(KYTY_FEX_GUEST)
 EpochBlockGuest epoch; epoch.Release(); t->epoch_released=epoch.Released();
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 t->held=lock_ranks|(memory_depth ? 4u : 0u);
 if(audio_phase_hook) audio_phase_hook(20,0,call.gp[1],call.gp[2]);
#endif
 t->native_entered=true;
 uint64_t host_function=import.host_function;
#if defined(KYTY_FEX_TEST_HOOKS)
 if(audio_queue_level_native_for_test) host_function=reinterpret_cast<uint64_t>(audio_queue_level_native_for_test);
#endif
 reinterpret_cast<HleAdapterFn>(import.adapter)(host_function,&native);
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 if(audio_phase_hook) audio_phase_hook(20,1,call.gp[1],call.gp[2]);
#endif
#if defined(KYTY_FEX_GUEST)
 epoch.Reacquire();
#endif
 if(AudioOut2Stopping()) return "AUDIOOUT2_QUEUE_LEVEL_ABORTED";
 if(int32_t(native.rax)==0) if(const char* error=AudioOut2QueueLevelPhase(call,cells,&t->written)) return error;
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
// AudioOut2GetSpeakerInfo, with or without bias. info is a NON-nullable guest output of exactly 80 bytes (4-byte aligned,
// static_asserted in libAudio2.cpp); flags is a uint32 scalar (low 32 bits of rsi) that native never reads. Native stops the
// process on a NULL info; otherwise it zeroes the 80 bytes and sets the constant stereo layout (type 0, available_bits 3,
// flags 0, angles -30/30 degrees), always OK. No lock, no device, no wait, no guest callback and no handle: nothing makes it
// long, so E, the registry and the guard stay held and no later export changes that. Native writes every one of the 80
// bytes and keeps nothing, so it runs on a host cell and the guest gets one 80-byte copy, only on OK (always).
// With children live the output must avoid every inventoried resource but the caller's own stack (OpSpeakerInfo).
const char* AudioOut2GetSpeakerInfoCall(const Import& import,SysvCall& call,std::byte* cell) {
 const uint64_t info=call.gp[0];
 if(info==0) return "AUDIOOUT2_SPEAKER_INFO_NULL";
 if(info%alignof(uint32_t)!=0) return "AUDIOOUT2_SPEAKER_INFO_ALIGNMENT";
#if defined(KYTY_FEX_GUEST)
 std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
 if(live_children.load()!=0) registry.lock();
#endif
#if defined(KYTY_FEX_GUEST)
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
 uint64_t host=0;
 if(!HlePointer(info,80,true,&host)) return "AUDIOOUT2_SPEAKER_INFO_OUTPUT";
#if defined(KYTY_FEX_GUEST)
 if(registry.owns_lock()) { const InventoryEntry* hit=nullptr; if(const char* error=InventoryOutput(OpSpeakerInfo,info,80,{},&hit)) { if(hit) InventoryRefusal(OpSpeakerInfo,info,80,*hit); return error; } }
#endif
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[0]=reinterpret_cast<uint64_t>(cell);
 HleAdapterCall(import,&native);
 if(int32_t(native.rax)==0 && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(cell),80)!=KERN_SUCCESS) return "AUDIOOUT2_SPEAKER_INFO_OUTPUT";
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
// ContextCreate test point 1 (PortCreate: point 2), on the calling thread: native returned (handle: its value, 0 on a native error), E released
// and nothing held. The hook may change guest protections or raise the process stop to drive the late checks.
void (*context_create_hook)(unsigned point,uint64_t ctx,uint64_t handle)=nullptr;
#endif
// Witness of one ContextCreate call for its trace line: the six named params fields as copied, the native outcome.
struct AudioOut2CreateTrace { uint32_t fields[6],result; uint64_t handle,native_us; bool native_entered,epoch_released,rolled_back; };
// AudioOut2ContextCreate, with or without bias. Native stops the process on a NULL params or ctx; otherwise it reads only
// num_grains, max_object_ports and queue_depth of the 64-byte params (two of them twice, the second time after its own
// unlock), opens a real audio port when max_object_ports != 0 (SDL/CoreAudio, unknown duration, on this thread), takes one
// of 16 context slots, writes a counter handle (from 1, never an address) to ctx on success only, and only logs buffer and
// buffer_size. Three phases:
// A, under E (dispatch), the child registry (children live) then the memory guard: params translated (read-only accepted)
//   and copied to the host, ctx translated writable, alias and inventory (OpContextCreate, own stack exempt) checked; nothing written.
// B, with E released and nothing held (the open may last past the E stall bound, and the guard is the global lock of every
//   guest memory operation): native on the host copy and a host handle, so it touches no guest byte and no TOCTOU exists.
// C, E then registry then guard retaken: a process stop seen here, or a ctx no longer writable or now inside another
//   member's resource, rolls a created context back by the native Destroy with E released and nothing held, then names the
//   refusal; otherwise the 8-byte handle is written once. A native error is returned as is, ctx untouched, nothing to undo.
// buffer is opaque: never translated, read, written or retained by the route or native. Native would accept NULL and
// succeed, and the PS5 meaning of a NULL buffer is not audited, so NULL is a named stop (neither a success nor an invented
// error code); its extent is not checked because nothing ever accesses it.
const char* AudioOut2ContextCreateCall(const Import& import,SysvCall& call,AudioOut2CreateTrace* t) {
 const uint64_t params=call.gp[0],buffer=call.gp[1],ctx=call.gp[3];
 if(params==0 || ctx==0) return "AUDIOOUT2_CONTEXT_CREATE_NULL";
 if(buffer==0) return "AUDIOOUT2_CONTEXT_CREATE_BUFFER";
 if(params%alignof(uint32_t)!=0 || ctx%alignof(uint64_t)!=0) return "AUDIOOUT2_CONTEXT_CREATE_ALIGNMENT";
 alignas(uint32_t) std::byte copy[64];
 {
#if defined(KYTY_FEX_GUEST)
  std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
  if(live_children.load()!=0) registry.lock();
#endif
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  uint64_t host=0;
  if(!HlePointer(params,64,false,&host)) return "AUDIOOUT2_CONTEXT_CREATE_PARAMS";
  mach_vm_size_t got=0;
  if(GuestMachRead(host,64,reinterpret_cast<mach_vm_address_t>(copy),&got)!=KERN_SUCCESS || got!=64) return "AUDIOOUT2_CONTEXT_CREATE_PARAMS";
  if(!HlePointer(ctx,8,true,&host)) return "AUDIOOUT2_CONTEXT_CREATE_OUTPUT";
  // Both intervals are inside the guest domain here, so the sums cannot wrap.
  if(params<ctx+8 && ctx<params+64) return "AUDIOOUT2_CONTEXT_CREATE_ALIAS";
#if defined(KYTY_FEX_GUEST)
  if(registry.owns_lock()) for(const auto& [address,bytes]:{std::pair{params,uint64_t(64)},std::pair{ctx,uint64_t(8)}}) { const InventoryEntry* hit=nullptr; if(const char* error=InventoryOutput(OpContextCreate,address,bytes,{},&hit)) { if(hit) InventoryRefusal(OpContextCreate,address,bytes,*hit); return error; } }
#endif
 }
 std::memcpy(t->fields,copy,sizeof(t->fields));
 uint64_t handle=0;
 // buffer (gp[1]) and buffer_size (gp[2]) stay the guest bits: native only logs them.
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[0]=reinterpret_cast<uint64_t>(copy); native.gp[3]=reinterpret_cast<uint64_t>(&handle);
#if defined(KYTY_FEX_GUEST)
 EpochBlockGuest epoch;
 epoch.Release(); t->epoch_released=epoch.Released();
#endif
 const auto start=std::chrono::steady_clock::now();
 t->native_entered=true;
 HleAdapterCall(import,&native);
 t->native_us=uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count());
 t->handle=handle; t->result=uint32_t(native.rax);
 const bool created=int32_t(native.rax)==0;
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 if(context_create_hook) context_create_hook(1,ctx,handle);
#endif
#if defined(KYTY_FEX_GUEST)
 epoch.Reacquire(); // nothing held
#endif
 const char* late=nullptr;
 {
#if defined(KYTY_FEX_GUEST)
  std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
  if(live_children.load()!=0) registry.lock();
#endif
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
#if defined(KYTY_FEX_GUEST)
  const bool stopping=EventFlagStopping();
#else
  const bool stopping=g->exit_requested || !g->stop_reason.empty();
#endif
  uint64_t host=0;
  if(stopping) late="AUDIOOUT2_CONTEXT_CREATE_ABORTED";
  else if(created && !HlePointer(ctx,8,true,&host)) late="AUDIOOUT2_CONTEXT_CREATE_OUTPUT_LATE";
#if defined(KYTY_FEX_GUEST)
  else if(created && registry.owns_lock()) { const InventoryEntry* hit=nullptr; if(InventoryOutput(OpContextCreate,ctx,8,{},&hit)!=nullptr) { if(hit) InventoryRefusal(OpContextCreate,ctx,8,*hit); late="AUDIOOUT2_CONTEXT_CREATE_OUTPUT_LATE"; } }
#endif
  if(late==nullptr && created && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&handle),8)!=KERN_SUCCESS) late="AUDIOOUT2_CONTEXT_CREATE_OUTPUT_LATE";
 }
 if(late!=nullptr) {
  if(created) {
#if defined(KYTY_FEX_GUEST)
   epoch.Release();
#endif
   Libs::Audio::AudioOut2::AudioOut2ContextDestroy(handle); // closes its audio port and frees the slot; no guest memory
#if defined(KYTY_FEX_GUEST)
   epoch.Reacquire();
#endif
   t->rolled_back=true;
  }
  return late;
 }
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
// Witness of one PortCreate call for its trace line: the named params fields as copied, the native outcome.
struct AudioOut2PortTrace { uint32_t port_type,data_format,sampling_freq,flags,result; uint64_t user,handle,native_us; bool native_entered,epoch_released,rolled_back; };
// AudioOut2PortCreate, with or without bias. ctx is a scalar handle (native compares it with its context slots). Native stops
// the process on a NULL params or port; otherwise it reads port_type, data_format, sampling_freq and user_handle of the
// 64-byte AudioOut2PortParam ({u16 port_type, u16 pad, u32 data_format, sampling_freq, flags; uintptr user_handle; u32
// reserved[10]}, 8-byte aligned; pad, flags and reserved unread), several of them again after its own unlock; it takes a
// counter value (from 1, never an address, consumed even by its own errors), reserves one of 256 port slots under its state
// mutex, opens a real audio port for a known non-object format outside that mutex (SDL/CoreAudio, or DualSense haptics for
// the vibration and pad speaker types, unknown duration, on this thread), revalidates its reservation and writes the handle
// to port on success only. user_handle is a UserCreate counter value, never an address. Same three phases as ContextCreate:
// A (E, registry, guard): params copied to the host, port translated writable, alias and inventory (OpPortCreate, own stack exempt);
// B (E released, nothing held): native on the host copy and a host handle; C (E, registry, guard retaken): a process stop
// or a port no longer writable or inside another member's resource destroys the created port by the native PortDestroy
// (E released, nothing held) and names the refusal; otherwise the 8 bytes are written once. A native error is returned as
// is, port untouched, nothing to undo.
const char* AudioOut2PortCreateCall(const Import& import,SysvCall& call,AudioOut2PortTrace* t) {
 const uint64_t params=call.gp[1],port=call.gp[2];
 if(params==0 || port==0) return "AUDIOOUT2_PORT_CREATE_NULL";
 if(params%alignof(uint64_t)!=0 || port%alignof(uint64_t)!=0) return "AUDIOOUT2_PORT_CREATE_ALIGNMENT";
 alignas(uint64_t) std::byte copy[64];
 {
#if defined(KYTY_FEX_GUEST)
  std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
  if(live_children.load()!=0) registry.lock();
#endif
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  uint64_t host=0;
  if(!HlePointer(params,64,false,&host)) return "AUDIOOUT2_PORT_CREATE_PARAMS";
  mach_vm_size_t got=0;
  if(GuestMachRead(host,64,reinterpret_cast<mach_vm_address_t>(copy),&got)!=KERN_SUCCESS || got!=64) return "AUDIOOUT2_PORT_CREATE_PARAMS";
  if(!HlePointer(port,8,true,&host)) return "AUDIOOUT2_PORT_CREATE_OUTPUT";
  // Both intervals are inside the guest domain here, so the sums cannot wrap.
  if(params<port+8 && port<params+64) return "AUDIOOUT2_PORT_CREATE_ALIAS";
#if defined(KYTY_FEX_GUEST)
  if(registry.owns_lock()) for(const auto& [address,bytes]:{std::pair{params,uint64_t(64)},std::pair{port,uint64_t(8)}}) { const InventoryEntry* hit=nullptr; if(const char* error=InventoryOutput(OpPortCreate,address,bytes,{},&hit)) { if(hit) InventoryRefusal(OpPortCreate,address,bytes,*hit); return error; } }
#endif
 }
 uint16_t port_type=0; std::memcpy(&port_type,copy,2); t->port_type=port_type;
 std::memcpy(&t->data_format,copy+4,4); std::memcpy(&t->sampling_freq,copy+8,4); std::memcpy(&t->flags,copy+12,4); std::memcpy(&t->user,copy+16,8);
 uint64_t handle=0;
 // ctx (gp[0]) stays the guest scalar.
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=reinterpret_cast<uint64_t>(copy); native.gp[2]=reinterpret_cast<uint64_t>(&handle);
#if defined(KYTY_FEX_GUEST)
 EpochBlockGuest epoch;
 epoch.Release(); t->epoch_released=epoch.Released();
#endif
 const auto start=std::chrono::steady_clock::now();
 t->native_entered=true;
 HleAdapterCall(import,&native);
 t->native_us=uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-start).count());
 t->handle=handle; t->result=uint32_t(native.rax);
 const bool created=int32_t(native.rax)==0;
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 if(context_create_hook) context_create_hook(2,port,handle); // point 2: PortCreate, same state as point 1
#endif
#if defined(KYTY_FEX_GUEST)
 epoch.Reacquire(); // nothing held
#endif
 const char* late=nullptr;
 {
#if defined(KYTY_FEX_GUEST)
  std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
  if(live_children.load()!=0) registry.lock();
#endif
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
#if defined(KYTY_FEX_GUEST)
  const bool stopping=EventFlagStopping();
#else
  const bool stopping=g->exit_requested || !g->stop_reason.empty();
#endif
  uint64_t host=0;
  if(stopping) late="AUDIOOUT2_PORT_CREATE_ABORTED";
  else if(created && !HlePointer(port,8,true,&host)) late="AUDIOOUT2_PORT_CREATE_OUTPUT_LATE";
#if defined(KYTY_FEX_GUEST)
  else if(created && registry.owns_lock()) { const InventoryEntry* hit=nullptr; if(InventoryOutput(OpPortCreate,port,8,{},&hit)!=nullptr) { if(hit) InventoryRefusal(OpPortCreate,port,8,*hit); late="AUDIOOUT2_PORT_CREATE_OUTPUT_LATE"; } }
#endif
  if(late==nullptr && created && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&handle),8)!=KERN_SUCCESS) late="AUDIOOUT2_PORT_CREATE_OUTPUT_LATE";
 }
 if(late!=nullptr) {
  if(created) {
#if defined(KYTY_FEX_GUEST)
   epoch.Release();
#endif
   Libs::Audio::AudioOut2::AudioOut2PortDestroy(handle); // closes its audio port and frees the slot; no guest memory
#if defined(KYTY_FEX_GUEST)
   epoch.Reacquire();
#endif
   t->rolled_back=true;
  }
  return late;
 }
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}
// Witness of one PortSetAttributes call for its trace lines, bounded: the first four entries as copied (id, value_size;
// shown is 0 until the table is copied), the guest Pcm.data, the size and FNV-1a of the PCM copy, the native outcome and,
// in multi-child test builds, the lock ranks this thread holds when native is entered (0xff: not measured). No PCM byte is printed.
struct AudioOut2AttributesTrace { uint32_t ids[4],shown,result,translated; uint64_t sizes[4],pcm_data,pcm_bytes,pcm_fnv1a; unsigned held=0xff; bool port_known,pcm_copied,native_entered; };
// Route bounds: the observed callers pass 2 entries and a 16 KiB PCM (512 grains x 8 channels x 4 bytes). 32 entries keep the host table
// at 768 bytes; 1 MiB covers 16384 grains at 16 float channels. They bound what the route allocates, not process memory:
// an allocation may still fail below them (named refusal before native for the route's own copy).
constexpr uint32_t kAudioOut2AttributesMax=32;
constexpr size_t kAudioOut2PcmMax=size_t(1)<<20;
// AudioOut2PortSetAttributes, with or without bias. port is a scalar handle (a PortCreate counter value, never reused, never
// an address); attributes is a guest table of num 24-byte entries {u32 id, i32 reserved, const void* value, size_t
// value_size} (8-byte aligned, layout static_asserted in libAudio2.cpp); num is the low 32 bits of rdx. Native reads three
// guest levels: the table, each recognized value (PCM 0: 8 bytes {const void* data}; GAIN 1: value_size bytes, which must be
// 4 x the port channels; AMBISONICS 8: 4 bytes), then Pcm.data for the port PCM size; it ignores every other id without
// reading its value, refuses a duplicate recognized id before reading it or any later entry, validates the whole table
// before its only mutation, copies the PCM bytes into a host vector under its state mutex and retains no guest address.
// So the route gives native host copies only, never a raw or biased guest pointer:
// - before any lock: num 0 or a NULL table reaches native with a NULL table (its own codes: the port lookup with nothing
//   read, or INVALID_PARAM); a misaligned table, num above 32 are named refusals; the PCM size of the port comes from the
//   native accessor (state mutex only, nothing else held).
// - under E (dispatch), the registry (children live) then the guard: the table, each value native would read (by id and
//   size: none for an unknown id, a bad size or after the first duplicate) and the first PCM are translated read-only,
//   checked against the inventory (OpPortSetAttributes, own stack exempt; reads of another thread's resources are refused) before they are
//   copied into stable host cells; values native does not read become NULL; Pcm.data becomes the host copy, or NULL for an
//   Unknown format (native clears without reading) or an unknown port (native returns INVALID_PORT).
// - both the size query and the native call release E/R/G; native receives host copies only. No guest output.
// A concurrently created guessed handle still stops PORT_RACE. Native allocation failure may leave partial gains.
const char* AudioOut2PortSetAttributesCall(const Import& import,SysvCall& call,AudioOut2AttributesTrace* t) {
 const uint64_t port=call.gp[0],attributes=call.gp[1]; const uint32_t num=uint32_t(call.gp[2]);
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 if(num>kAudioOut2AttributesMax) return "AUDIOOUT2_PORT_SET_ATTRIBUTES_COUNT";
 if(num==0 || attributes==0) {
#if defined(KYTY_FEX_GUEST)
  EpochBlockGuest epoch; epoch.Release();
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
  t->held=lock_ranks|(memory_depth ? 4u : 0u);
  if(audio_phase_hook) audio_phase_hook(17,0,attributes,0);
#endif
  native.gp[1]=0; t->native_entered=true; HleAdapterCall(import,&native); t->result=uint32_t(native.rax);
#if defined(KYTY_FEX_GUEST)
  epoch.Reacquire();
#endif
  if(AudioOut2Stopping()) return "AUDIOOUT2_PORT_SET_ATTRIBUTES_ABORTED";
  call.rax=native.rax; call.unsupported=native.unsupported; return nullptr;
 }
 if(attributes%8!=0) return "AUDIOOUT2_PORT_SET_ATTRIBUTES_ALIGNMENT";
 size_t pcm_bytes=0;
 {
#if defined(KYTY_FEX_GUEST)
  EpochBlockGuest epoch; epoch.Release();
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
  if(audio_phase_hook) audio_phase_hook(17,2,attributes,0);
#endif
  t->port_known=Libs::Audio::AudioOut2::AudioOut2PortPcmBytes(port,&pcm_bytes);
 }
 if(AudioOut2Stopping()) return "AUDIOOUT2_PORT_SET_ATTRIBUTES_ABORTED";
 // Host copies stay at fixed addresses until native returns: arrays, and one PCM buffer allocated once.
 alignas(8) std::byte table[kAudioOut2AttributesMax*24];
 alignas(8) std::byte cells[kAudioOut2AttributesMax][64]={};
 std::unique_ptr<uint8_t[]> pcm;
 bool pcm_silenced=false;
 {
#if defined(KYTY_FEX_GUEST)
  std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
  if(live_children.load()!=0) registry.lock();
#endif
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  // copy: translate read-only, check the inventory, only then read the guest bytes.
  const auto copy=[&](uint64_t address,uint64_t bytes,const char* error,void* to) -> const char* {
   uint64_t host=0;
   if(!HlePointer(address,bytes,false,&host)) return error;
#if defined(KYTY_FEX_GUEST)
   if(registry.owns_lock()) { const InventoryEntry* hit=nullptr; if(const char* refused=InventoryOutput(OpPortSetAttributes,address,bytes,{},&hit)) { if(hit) InventoryRefusal(OpPortSetAttributes,address,bytes,*hit); return refused; } }
#endif
   mach_vm_size_t got=0;
   if(GuestMachRead(host,bytes,reinterpret_cast<mach_vm_address_t>(to),&got)!=KERN_SUCCESS || got!=bytes) return error;
   return nullptr;
  };
  if(const char* error=copy(attributes,uint64_t(num)*24,"AUDIOOUT2_PORT_SET_ATTRIBUTES_TABLE",table)) return error;
  uint32_t seen=0; bool past_duplicate=false;
  for(uint32_t i=0;i<num;++i) {
   std::byte* entry=table+24*i;
   uint32_t id=0; uint64_t value=0,size=0; std::memcpy(&id,entry,4); std::memcpy(&value,entry+8,8); std::memcpy(&size,entry+16,8);
   if(i<4) { t->ids[i]=id; t->sizes[i]=size; t->shown=i+1; }
   const bool recognized=id==0 || id==1 || id==8;
   if(recognized && (seen&(1u<<id))!=0) past_duplicate=true;
   const void* translated=nullptr;
   if(recognized && !past_duplicate && value!=0) {
    seen|=1u<<id;
    const uint64_t need=id==0 ? (size>=8 ? 8 : 0) : id==1 ? (size>=4 && size<=64 && size%4==0 ? size : 0) : (size==4 ? 4 : 0);
    translated=cells[i]; // a bad size: native refuses on the size and reads nothing
    if(need!=0) { if(const char* error=copy(value,need,"AUDIOOUT2_PORT_SET_ATTRIBUTES_VALUE",cells[i])) return error; ++t->translated; }
    uint64_t data=0;
    if(id==0 && need!=0) std::memcpy(&data,cells[i],8);
    if(data!=0) {
     t->pcm_data=data;
     const void* host_pcm=nullptr;
     if(!t->port_known) pcm_silenced=true;
     else if(pcm_bytes>kAudioOut2PcmMax) return "AUDIOOUT2_PORT_SET_ATTRIBUTES_PCM_SIZE";
     else if(pcm_bytes!=0) {
      pcm.reset(new(std::nothrow) uint8_t[pcm_bytes]);
      if(!pcm) return "AUDIOOUT2_PORT_SET_ATTRIBUTES_ALLOC";
      if(const char* error=copy(data,pcm_bytes,"AUDIOOUT2_PORT_SET_ATTRIBUTES_PCM",pcm.get())) return error;
      host_pcm=pcm.get(); t->pcm_bytes=pcm_bytes; t->pcm_copied=true;
     }
     std::memcpy(cells[i],&host_pcm,8);
    }
   } else if(recognized && !past_duplicate) seen|=1u<<id; // NULL value: native's INVALID_PARAM, or ignored while locked
   std::memcpy(entry+8,&translated,8);
  }
 }
 native.gp[1]=reinterpret_cast<uint64_t>(table);
#if defined(KYTY_FEX_GUEST)
 EpochBlockGuest epoch; epoch.Release();
#endif
 // The diagnostic hash reads only the private copy and needs no guest-memory locks.
 if(pcm) {
  uint64_t fnv=0xcbf29ce484222325ull;
  for(size_t b=0;b<pcm_bytes;++b) fnv=(fnv^pcm[b])*0x100000001b3ull;
  t->pcm_fnv1a=fnv;
 }
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 t->held=lock_ranks|(memory_depth ? 4u : 0u);
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
 if(audio_phase_hook) audio_phase_hook(17,0,attributes,0);
#endif
 t->native_entered=true;
 try { HleAdapterCall(import,&native); }
 catch(const std::bad_alloc&) { return "AUDIOOUT2_PORT_SET_ATTRIBUTES_NATIVE_ALLOC"; }
 t->result=uint32_t(native.rax);
#if defined(KYTY_FEX_GUEST)
 epoch.Reacquire();
#endif
 if(AudioOut2Stopping()) return "AUDIOOUT2_PORT_SET_ATTRIBUTES_ABORTED";
 if(pcm_silenced && int32_t(native.rax)==0) return "AUDIOOUT2_PORT_SET_ATTRIBUTES_PORT_RACE";
 call.rax=native.rax; call.unsupported=native.unsupported;
 return nullptr;
}

const char* FixedDirectRemapRefusal(uint64_t target,uint64_t flags) {
 if(!target || (flags&0x90)!=0x10) return nullptr;
#if defined(KYTY_FEX_GUEST)
 if(environment_params!=0) return "ENV_FIXED_REMAP_REFUSED";
#endif
 if(HasDeferredCallbacks()) return "CXA_FIXED_REMAP_LIFETIME_REFUSED";
#if defined(KYTY_FEX_GUEST)
 if(live_children.load()!=0) return "FIXED_REMAP_WHILE_CHILDREN_LIVE_REFUSED";
#endif
 return nullptr;
}

const char* BiasedContract(const Import& import, Loader::SysvCall& call) {
#if defined(KYTY_FEX_GUEST)
 if(import.dbg_name=="LibKernel::PthreadYield") return nullptr;
#endif
 if(AuditedScalarStub(import.dbg_name,import.name,import.signature)) return nullptr;
 if(import.dbg_name=="Gen5::AgcSuspendPoint") return nullptr;
 if(import.dbg_name=="Gen5::AgcDriverRegisterOwner") return nullptr;
 if(import.dbg_name=="Controller::PadInit") return nullptr;
 if(import.dbg_name=="PadSetTiltCorrectionState") return nullptr;
 if(import.dbg_name=="Mouse::MouseInit") return nullptr;
 if(import.dbg_name=="ImeUpdate") return nullptr;
 if(import.dbg_name=="LibShare::ShareInitialize") return nullptr;
 if(import.dbg_name=="NetCtl::NetCtlInit") return nullptr;
 if(import.dbg_name=="NpManager::NpCheckCallback") return nullptr;
 if(import.dbg_name=="Rudp::RudpEnableInternalIOThread") return nullptr;
 if(import.dbg_name=="Ssl::SslInit") return nullptr;
 if(import.dbg_name=="Http::HttpInit") return nullptr;
 if(import.dbg_name=="LibHttp2::Http2Init") return nullptr;
 if(import.dbg_name=="LibNpWebApi2::NpWebApi2Initialize") return nullptr;
 if(import.dbg_name=="LibNpWebApi2::NpWebApi2CreateUserContext") return nullptr;
 if(import.dbg_name=="LibNpWebApi2::NpWebApi2PushEventCreateHandle") return nullptr;
 if(import.dbg_name=="LibNpTrophy2::NpTrophy2RegisterContext") return nullptr;
 if(import.dbg_name=="LibNpTrophy2::NpTrophy2DestroyHandle") return nullptr;
 if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemRegisterContext") return nullptr;
 if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemDestroyHandle") return nullptr;
 if(import.dbg_name=="PlayGo::PlayGoTerminate") return nullptr;
 if(import.dbg_name=="SystemService::SystemServiceHideSplashScreen") return nullptr;
 if(import.dbg_name=="AudioOut2::AudioOut2Initialize") return nullptr;
 // Dedicated released-epoch routes below; no guest intervals in either scalar argument.
 if(import.dbg_name=="AudioOut2::AudioOut2ContextAdvance" || import.dbg_name=="AudioOut2::AudioOut2ContextPush") return nullptr;
 if(import.dbg_name=="AudioOut2::AudioOut2ContextGetQueueLevel") return nullptr;
 if(import.dbg_name=="VideoOut::VideoOutIsFlipPending") return nullptr;
#if defined(KYTY_FEX_GUEST)
 if(import.dbg_name=="CommonDialog::CommonDialogInitialize") return nullptr;
#endif
#if defined(KYTY_FEX_GUEST)
 if(import.dbg_name=="LibKernel::KernelGetProcessTime") return nullptr;
#endif
#if defined(KYTY_FEX_GUEST)
 if(import.dbg_name=="LibKernel::KernelGetProcessTimeCounter" || import.dbg_name=="LibKernel::KernelGetProcessTimeCounterFrequency" || import.dbg_name=="LibKernel::KernelReadTsc" || import.dbg_name=="LibKernel::KernelGetTscFrequency") return nullptr;
#endif
	const auto& name = import.dbg_name;
	call.memory_base = Common::GuestMemory::base;
#if defined(KYTY_FEX_GUEST)
 if(name=="LibKernel::PthreadGetthreadid") return nullptr;
#endif
	if (name == "LibC::cxa_atexit" || name == "LibC::cxa_finalize") return nullptr;
	if (name == "LibKernel::KernelGetProcParam" || name == "Memory::KernelGetDirectMemorySize" || name == "LibKernel::KernelIsTrinityMode" || name == "Memory::KernelIsAddressSanitizerEnabled" || name == "LibKernel::KernelGetGPI") return nullptr;
	if (name == "LibKernel::KernelSetThreadDtors" || name == "LibKernel::KernelSetThreadAtexitCount" || name == "LibKernel::KernelSetThreadAtexitReport") {
#if defined(KYTY_FEX_GUEST)
  if(live_children.load()!=0) return "THREAD_CALLBACK_TABLE_FROZEN_WHILE_CHILDREN_LIVE";
#endif
		return FindRange(call.gp[0]) != nullptr ? nullptr : "guest callback address outside code";
	}
	uint64_t size = 0;
	bool write = false;
	unsigned arg = 0;
	if (name == "LibKernel::KernelRtldSetApplicationHeapAPI") {
#if defined(KYTY_FEX_GUEST)
		if (principal_guest && principal_guest->scripting_get_mem_guest.load(std::memory_order_acquire) != 0) return "BOOT_HEAP_API_FROZEN";
#endif
		size = 10 * sizeof(uint64_t);
	}
	else if (name == "LibcInternalExt::LibcHeapGetTraceInfo") { size = 32; write = true; }
	else if (name == "Memory::KernelAllocateDirectMemory") { arg = 5; size = 8; write = true; }
	else if (name == "LibKernel::tls_get_addr") size = 16;
	else if (name == "Memory::KernelMapNamedDirectMemory" || name == "Memory::KernelMapDirectMemory") {
		uint64_t cell = 0;
		if (!HlePointer(call.gp[0], 8, true, &cell)) return "mapping cell is not a guest read/write uint64";
		uint64_t target = 0;
		std::memcpy(&target, reinterpret_cast<const void*>(cell), 8);
		// FIXED|NO_OVERWRITE is checked atomically by the VM and cannot replace live resources.
		Trace("ARM64_DIRECT_MAP target=%llx size=%llx flags=%llx",(unsigned long long)target,(unsigned long long)call.gp[1],(unsigned long long)call.gp[3]);
  if(const char* refusal=FixedDirectRemapRefusal(target,call.gp[3])) return refusal;
		if (!Common::GuestMemory::Valid(target, call.gp[1])) return "mapping target outside 40-bit guest domain";
		if (name == "Memory::KernelMapNamedDirectMemory") {
			uint64_t slot = 0, string = 0;
			if (!HlePointer(call.stack_args, 8, false, &slot)) return "mapping name stack slot unreadable";
			std::memcpy(&string, reinterpret_cast<const void*>(slot), 8);
			if (!HleString(string, &call.stack0)) return "mapping name is not a bounded guest string";
			call.has_stack0 = true;
		}
		call.gp[0] = cell; // Cell location is host; its contents and returned address stay guest.
		return nullptr;
	} else return "HLE contract not implemented under bias";
	uint64_t host = 0;
	if (!HlePointer(call.gp[arg], size, write, &host)) return "HLE guest pointer interval/protection rejected";
	if (name == "LibcInternalExt::LibcHeapGetTraceInfo") {
		uint64_t declared = 0;
		std::memcpy(&declared, reinterpret_cast<const void*>(host), 8);
		if (declared != 32) return "heap trace Info.size must be 32";
	}
	call.gp[arg] = host;
	return nullptr;
}

bool PthreadGuestCallback(uint64_t address, bool execute) {
#if defined(KYTY_FEX_GUEST)
 const auto range=FindRange(address);
 if(range==nullptr || !range->live) return false;
#endif
	uint64_t host = 0;
	if (FindRange(address) == nullptr || !HlePointer(address, 1, false, &host)) return false;
	if (!execute) return true;
	const auto result = Call(address, {}, 0, "pthread once callback");
	if (!result.returned) Trace("PTHREAD_ONCE_CALLBACK_STOP %s", result.reason.c_str());
	return result.returned;
}

// Thread model bit 16: a timed umtx WAIT slept to its deadline before E leaves to the full path with
// this entry's hle and word; UmtxCall then returns ETIMEDOUT instead of sleeping again (threadModel.inc.h).
thread_local uint64_t umtx_direct_timeout_hle=0,umtx_direct_timeout_guest=0;
#if defined(KYTY_FEX_GUEST)
bool RuntimeServicePrincipal() {
 return !g->child && !g->active_fiber_guest && !Libs::Fiber::HasActiveContext();
}

const char* CheckRuntimeModuleContexts(std::chrono::steady_clock::time_point until=std::chrono::steady_clock::time_point::max());
const char* PublishLoaderCode(RendezvousExclusive& rendezvous,const TableReadView& prior,std::chrono::steady_clock::time_point until=std::chrono::steady_clock::time_point::max());
const char* StoreUmtxErrno(int result) {
 uint64_t host=0;
 if(const char* error=ErrnoStorage(&host)) return error;
 const int mapped=Libs::LibKernel::KernelToPosix(result);
 if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&mapped),sizeof(mapped),RetainedOutput::Errno)!=KERN_SUCCESS) return "UMTX_ERRNO_COPY";
 return nullptr;
}

const char* UmtxCall(SysvCall& call,bool& defer_eintr) {
 using namespace Libs::LibKernel;
 namespace M=Libs::LibKernel::Memory;
 namespace Sync=Libs::LibKernel::SyncOnAddress;
 const auto guest=call.gp[0],value=call.gp[2],timeout_guest=call.gp[4];
 const int operation=int32_t(call.gp[1]);
 // The marker belongs to this entry only; any other path leaves it stale, so it is consumed here first.
 const bool direct_timed_out=umtx_direct_timeout_hle!=0 && umtx_direct_timeout_hle==call_hle_guest && umtx_direct_timeout_guest==guest;
 if(umtx_direct_timeout_hle!=0 && !direct_timed_out) {
  static std::atomic<bool> named{false}; // witness: a marker this entry does not match would double every direct timeout
  if(!named.exchange(true,std::memory_order_relaxed)) std::fprintf(stderr,"THREAD_MODEL_TIMED_MARKER_MISMATCH marker_hle=%llu call_hle=%llu marker_word=%llx word=%llx\n",(unsigned long long)umtx_direct_timeout_hle,(unsigned long long)call_hle_guest,(unsigned long long)umtx_direct_timeout_guest,(unsigned long long)guest);
 }
 umtx_direct_timeout_hle=umtx_direct_timeout_guest=0;
 if(call.gp[3] || (operation!=2 && operation!=3)) return "UMTX_OPERATION_UNQUALIFIED";
 if(g->active_fiber_guest || Libs::Fiber::HasActiveContext()) return "UMTX_FIBER";
 uint64_t errno_host=0;
 if(const char* error=ErrnoStorage(&errno_host)) return error;
 const auto finish=[&](int result) -> const char* {
  if(result!=OK && !defer_eintr) if(const char* error=StoreUmtxErrno(result)) return error;
  SetSysvResult(&call,result==OK ? 0 : -1);
  return nullptr;
 };
 if(operation==3) {
  // Wake matches a numeric guest address, with no dereference or retained host address.
  if(guest && !Common::GuestMemory::Valid(guest,1)) return "UMTX_WAKE_DOMAIN";
  return finish(Sync::WakeGuest(guest,int32_t(value)));
 }
 std::optional<std::chrono::nanoseconds> timeout;
 if(timeout_guest) {
  KernelTimespec duration{};
  uint64_t host=0; mach_vm_size_t got=0;
  if(!HlePointer(timeout_guest,sizeof(duration),false,&host) ||
     GuestMachRead(host,sizeof(duration),reinterpret_cast<mach_vm_address_t>(&duration),&got)!=KERN_SUCCESS || got!=sizeof(duration)) return "UMTX_TIMEOUT_MEMORY";
  if(duration.tv_sec<0 || duration.tv_nsec<0 || duration.tv_nsec>=1000000000) return finish(KERNEL_ERROR_EINVAL);
  const auto max=std::chrono::nanoseconds::max().count();
  timeout=std::chrono::nanoseconds(duration.tv_sec>(max-duration.tv_nsec)/1000000000 ? max : duration.tv_sec*1000000000+duration.tv_nsec);
 }
 if(!guest || guest%alignof(uint64_t)) return finish(KERNEL_ERROR_EINVAL);
 struct Word {
  M::GuestWaitWord mapping;
  EpochBlockGuest epoch{};
  const char* refusal=nullptr;
  bool unreadable=false; // published only when the wait ends in EFAULT: a WAKE granted meanwhile makes this read irrelevant
  void Read(std::optional<uint64_t>& value) {
   // The legacy pthread signal queue has no FEX delivery path.
   if(PthreadHasAnyPendingSignal(PthreadSelfOrNull())) refusal="UMTX_WAIT_GUEST_SIGNAL_UNQUALIFIED";
   if(first_stop_state.load(std::memory_order_acquire)) refusal="UMTX_WAIT_STOP_PENDING";
   if(refusal) return;
   uint64_t word=0;
   switch(mapping.Read(&word)) {
    case M::GuestWaitWord::ReadStatus::Ready: value=word; break;
    case M::GuestWaitWord::ReadStatus::Invalid: break;
    case M::GuestWaitWord::ReadStatus::HostUnreadable: unreadable=true; break;
   }
  }
 } word{M::GuestWaitWord(guest)};
 const auto signal_pending=[] { return PthreadHasAnyPendingSignal(PthreadSelfOrNull()); };
 std::optional<uint64_t> initial;
 word.Read(initial);
 if(!initial) return word.refusal ? word.refusal : word.unreadable ? "UMTX_WAIT_HOST_READ_UNQUALIFIED" : "UMTX_WAIT_MEMORY";
 if(*initial!=value) return signal_pending() ? "UMTX_WAIT_GUEST_SIGNAL_UNQUALIFIED" : finish(OK);
 // Its timeout already ran out in the direct wait (bit 16): the result a native timed WAIT gives now, without a second sleep.
 if(direct_timed_out && timeout) {
  static std::atomic<bool> named{false}; // witness: the marker reached its entry
  if(!named.exchange(true,std::memory_order_relaxed)) std::fputs("THREAD_MODEL_TIMED_TIMEOUT_SERVED\n",stderr);
  return signal_pending() ? "UMTX_WAIT_GUEST_SIGNAL_UNQUALIFIED" : finish(KERNEL_ERROR_ETIMEDOUT);
 }
 const auto registered=+[](void* context) {
  auto& epoch=static_cast<Word*>(context)->epoch;
  epoch.ReleaseNativeWait();
  if(!epoch.Released()) return false;
  EpochPoint(25,PthreadCurrentToken(),call_hle_guest); // Waiter registered and E released.
  return true;
 };
 const auto poll=+[](void* context,std::optional<uint64_t>& value) { static_cast<Word*>(context)->Read(value); };
 // Publish the word before the wait tests the exception bit: with the raiser's fence, either it finds this word or the
 // wait sees its bit. A missed or stale word only costs a poll slice.
 if(rendezvous_current) { rendezvous_current->umtx_wait_guest.store(guest,std::memory_order_relaxed); std::atomic_thread_fence(std::memory_order_seq_cst); }
 const int result=Sync::WaitGuest64(guest,value,timeout,registered,poll,&word,GuestExceptionWaitInterruptPending,&word.mapping.Replaced());
 if(rendezvous_current) rendezvous_current->umtx_wait_guest.store(0,std::memory_order_relaxed);
 if(!word.epoch.Released()) return "UMTX_WAIT_EPOCH";
 word.epoch.Reacquire();
 if(word.refusal) return word.refusal;
 if(result==KERNEL_ERROR_EFAULT && word.unreadable) return "UMTX_WAIT_HOST_READ_UNQUALIFIED";
 if(signal_pending()) return "UMTX_WAIT_GUEST_SIGNAL_UNQUALIFIED";
 // WAIT ends even with SA_RESTART, but libc publishes errno only after the handler returns.
 defer_eintr=result==KERNEL_ERROR_EINTR;
 return finish(result);
}

const char* RaiseGuestExceptionCall(SysvCall& call,uint64_t rsp,int* result);
const char* RuntimeServiceCall(RuntimeService route,const Import& import,SysvCall& call,uint64_t rsp) {
 using namespace Libs::LibKernel;
 namespace M=Libs::LibKernel::Memory;
 static_assert(sizeof(int)==4 && sizeof(KernelTimespec)==16 && sizeof(KernelTimeval)==16);
 const auto read=[](uint64_t guest,void* data,size_t size) {
  uint64_t host=0;
  mach_vm_size_t got=0;
  return HlePointer(guest,size,false,&host) && GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(data),&got)==KERN_SUCCESS && got==size;
 };
 const auto output=[&](uint64_t guest,const auto& value) {
  using T=std::remove_cvref_t<decltype(value)>;
  return CopyDirectoryOutput(guest,rsp,&value,sizeof(T),alignof(T));
 };
 const auto pair_output=[&](uint64_t first,const auto& left,uint64_t second,const auto& right) {
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
  uint64_t left_host=0,right_host=0;
  if(first) if(const char* error=ValidateDirectoryOutput(first,rsp,sizeof(left),alignof(std::remove_cvref_t<decltype(left)>),&left_host)) return error;
  if(second) if(const char* error=ValidateDirectoryOutput(second,rsp,sizeof(right),alignof(std::remove_cvref_t<decltype(right)>),&right_host)) return error;
  if((first && !M::CpuDestination(first,left_host,sizeof(left))) || (second && !M::CpuDestination(second,right_host,sizeof(right)))) return "BOOT_RUNTIME_OUTPUT_CPU";
  if(first && GuestMachWrite(left_host,reinterpret_cast<vm_offset_t>(&left),sizeof(left))!=KERN_SUCCESS) return "BOOT_RUNTIME_OUTPUT_MACH_FIRST";
  if(second && GuestMachWrite(right_host,reinterpret_cast<vm_offset_t>(&right),sizeof(right))!=KERN_SUCCESS) return "BOOT_RUNTIME_OUTPUT_MACH_SECOND";
  return static_cast<const char*>(nullptr);
 };
 const auto a=call.gp[0], b=call.gp[1], c=call.gp[2], d=call.gp[3];
 struct ModuleEpochScope {
  ModuleEpochScope() {
   assert(epoch_depth_guest==1 && epoch_released_guest && !epoch_exclusive_guest);
   epoch_depth_guest=0;
   epoch_released_guest=false;
   if(runtime_module_epoch.fetch_add(1,std::memory_order_acq_rel)&1) _exit(10);
  }
  ~ModuleEpochScope() {
   assert(!epoch_depth_guest && !epoch_released_guest && !epoch_exclusive_guest);
   epoch_depth_guest=1;
   epoch_released_guest=true;
   runtime_module_epoch.fetch_add(1,std::memory_order_release);
  }
 };
 struct ModuleFatalScope {
  ModuleFatalScope() {
   Common::SetFatalRetiresThread(+[](std::string_view report) {
    std::fprintf(stderr,"STOP BOOT_MODULE_NATIVE_FATAL published_handle=0 resume=0\n%.*s\n",int(report.size()),report.data());
    std::fflush(nullptr);
    _exit(10);
   });
  }
  ~ModuleFatalScope() { Common::SetFatalRetiresThread(nullptr); }
 };
 struct StageModuleTables {
  explicit StageModuleTables(RendezvousExclusive* hold) { assert(!runtime_module_staging); runtime_module_staging=hold; }
  ~StageModuleTables() { runtime_module_staging=nullptr; }
 };
 int result=OK;
 switch(route) {
 case RuntimeService::None:
 case RuntimeService::Read:
 case RuntimeService::PosixOpen:
 case RuntimeService::PosixClose:
 case RuntimeService::PosixFstat:
 case RuntimeService::Stat: return "BOOT_RUNTIME_BINDING";
 case RuntimeService::Once: {
  if(!a || !b) break;
  if(!Common::GuestMemory::FexDomain() || !RuntimeServicePrincipal() || a%alignof(int)) return "BOOT_ONCE_CONTEXT";
  if(!PthreadGuestCallback(b,false) || !M::CheckFiberEntry(b) || (b>=g->thunk_page && b-g->thunk_page<ThunkPageSize) || b==g->done || b==g->error_trap) return "BOOT_ONCE_CALLBACK";
  if(rsp<256) return "BOOT_ONCE_STACK";
  // Nested Call uses the stack below rsp-256. The context cell sits below the outer SysV red zone.
  const uint64_t scratch=(rsp-144)&~uint64_t{7};
  uint64_t stack=0,stack_size=0,saved=0,generation=0;
  if(!PthreadGuestStack(&stack,&stack_size) || !Common::GuestMemory::Valid(stack,stack_size) || scratch<stack || stack_size<8 || rsp-stack>stack_size-8 ||
     (a>=stack && a<rsp) || (a<stack && stack-a<sizeof(int))) return "BOOT_ONCE_STACK";
  const auto write_locked=[&](uint64_t address,const auto& value) noexcept {
   try {
    uint64_t host=0;
    return !ValidateDirectoryOutput(address,rsp,sizeof(value),alignof(std::remove_cvref_t<decltype(value)>),&host) &&
           M::CpuDestination(address,host,sizeof(value)) &&
           GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&value),sizeof(value))==KERN_SUCCESS;
   } catch(...) { return false; }
  };
  const auto restore=[&](uint64_t address,const auto& value) noexcept {
   try { return M::VmRangeUnchanged(generation,address,sizeof(value)) && write_locked(address,value); }
   catch(...) { return false; }
  };
  {
   std::lock_guard registry(child_registry_mutex);
   M::FiberMemoryGuard memory;
   uint64_t flag_host=0,scratch_host=0;
   if(const char* error=ValidateDirectoryOutput(a,rsp,sizeof(int),alignof(int),&flag_host)) return error;
   if(const char* error=ValidateDirectoryOutput(scratch,rsp,sizeof(saved),alignof(uint64_t),&scratch_host)) return error;
   int state=0;
   if(!read(a,&state,sizeof(state))) return "BOOT_ONCE_FLAG";
   if(state==1) { result=1; break; }
   if(state!=0) return "BOOT_ONCE_RECURSIVE_OR_INVALID";
   if(!read(scratch,&saved,sizeof(saved))) return "BOOT_ONCE_STACK_READ";
   generation=M::VmGeneration();
   if(!M::VmRangeUnchanged(generation,a,sizeof(state))) return "BOOT_ONCE_VM_PRECHECK";
   const uint64_t zero=0;
   if(!write_locked(scratch,zero)) {
    if(!restore(scratch,saved)) return "BOOT_ONCE_CONTEXT_RESTORE_FAILED";
    return "BOOT_ONCE_CONTEXT_PUBLISH_FAILED";
   }
   if(!write_locked(a,2)) {
    const bool context_ok=restore(scratch,saved);
    const bool flag_ok=restore(a,0);
    if(!context_ok || !flag_ok) {
     Trace("STOP BOOT_ONCE_RESTORE_FAILED context_restored=%d flag_restored=%d",context_ok,flag_ok);
     return "BOOT_ONCE_RESTORE_FAILED";
    }
    return "BOOT_ONCE_FLAG_PUBLISH_FAILED";
   }
  }
  RunResult callback;
  const M::FiberProtectedRange cells[]={{rsp,8,"once_outer_return"},{scratch,8,"once_context"},{a,sizeof(int),"once_flag"}};
  BootCallbackFrame frame{cells};
  {
   BootCallbackScope active(frame);
   try { callback=Call(b,{0,c,scratch},0,"std_execute_once callback"); }
   catch(...) { Trace("STOP BOOT_ONCE_CALLBACK_EXCEPTION"); }
  }
  {
   std::lock_guard registry(child_registry_mutex);
   M::FiberMemoryGuard memory;
   const bool context_ok=restore(scratch,saved);
   int state=0;
   bool flag_intact=false;
   try { flag_intact=M::VmRangeUnchanged(generation,a,sizeof(state)) && read(a,&state,sizeof(state)) && state==2; }
   catch(...) {}
   result=context_ok && flag_intact && callback.returned ? int32_t(callback.rax) : 0;
   const bool flag_ok=restore(a,int(result!=0));
   if(!context_ok || !flag_ok) {
    const bool reset_ok=flag_ok || (result!=0 && restore(a,0));
    Trace("STOP BOOT_ONCE_RESTORE_FAILED context_restored=%d flag_restored=%d",context_ok,reset_ok);
    return "BOOT_ONCE_RESTORE_FAILED";
   }
   if(!flag_intact) return "BOOT_ONCE_FLAG_CHANGED";
  }
  if(!callback.returned) return "BOOT_ONCE_CALLBACK_STOP";
  frame.locks.count=0;
  break;
 }
 case RuntimeService::Strtoul: {
  // shortcut: bound conversion text at 4096 bytes; extend if a guest caller needs longer numeric input.
  std::array<char,4096> text{};
  size_t size=0;
  for(;size<text.size();++size) {
   if(!Common::GuestMemory::Valid(a,size+1) || !read(a+size,&text[size],1)) return "BOOT_STRTOUL_STRING";
   if(!text[size]) break;
  }
  if(size==text.size()) return "BOOT_STRTOUL_LIMIT";
  uint64_t errno_host=0;
  if(const char* error=ErrnoStorage(&errno_host)) return error;
  const int saved_errno=errno;
  errno=0;
  char* end=text.data();
  const auto value=std::strtoul(text.data(),&end,int32_t(c));
  const int conversion_errno=errno;
  errno=saved_errno;
  if(conversion_errno!=0 && conversion_errno!=ERANGE && conversion_errno!=EINVAL) return "BOOT_STRTOUL_ERRNO";
  if(!end || end<text.data() || end>text.data()+size) return "BOOT_STRTOUL_END";
  if(b) if(const char* error=output(b,a+uint64_t(end-text.data()))) return error;
  if(conversion_errno) {
   const int guest_errno=conversion_errno==ERANGE ? Libs::Posix::POSIX_ERANGE : Libs::Posix::POSIX_EINVAL;
   if(GuestMachWrite(errno_host,reinterpret_cast<vm_offset_t>(&guest_errno),sizeof(guest_errno),RetainedOutput::Errno)!=KERN_SUCCESS) return "BOOT_STRTOUL_ERRNO_COPY";
  }
  SetSysvResult(&call,value);
  return nullptr;
 }
 case RuntimeService::Equal:
  result=a==b;
  break;
 case RuntimeService::Clock: {
  uint64_t errno_host=0;
  if(const char* error=ErrnoStorage(&errno_host)) return error;
  KernelTimespec local{};
  result=KernelClockGettime(int32_t(a),b ? &local : nullptr);
  if(result==OK) {
   if(const char* error=output(b,local)) return error;
  } else {
   const int error=KernelToPosix(result);
   if(GuestMachWrite(errno_host,reinterpret_cast<vm_offset_t>(&error),sizeof(error),RetainedOutput::Errno)!=KERN_SUCCESS) return "BOOT_CLOCK_ERRNO_COPY";
   result=-1;
  }
  break;
 }
 case RuntimeService::Gettimeofday: {
  KernelTimeval local{};
  result=KernelGettimeofday(a ? &local : nullptr);
  if(result==OK) if(const char* error=output(a,local)) return error;
  break;
 }
 case RuntimeService::PosixTimeofday: {
  KernelTimeval local{};
  if(a) {
   uint64_t errno_host=0;
   if(const char* error=ErrnoStorage(&errno_host)) return error;
   result=KernelGettimeofday(&local);
   if(result!=OK) {
    const int error=KernelToPosix(result);
    if(GuestMachWrite(errno_host,reinterpret_cast<vm_offset_t>(&error),sizeof(error),RetainedOutput::Errno)!=KERN_SUCCESS) return "BOOT_TIMEOFDAY_ERRNO_COPY";
    result=-1;
    break;
   }
  }
  const std::array<int32_t,2> timezone{};
  if(const char* error=pair_output(a,local,b,timezone)) return error;
  break;
 }
 case RuntimeService::IsSignalReturn:
 case RuntimeService::Sigprocmask: // shortcut: Match the x86 no-op until guest signal masks are implemented.
  break;
 case RuntimeService::UnwindInfo:
 case RuntimeService::ModuleInfoFromAddr:
 case RuntimeService::ModuleHandleMatchesAddr: {
  if(!epoch_depth_guest || epoch_released_guest) return "UNWIND_MODULE_EPOCH";
  const auto generation=M::VmGeneration();
  const auto copy=[](uint64_t guest,void* data,size_t size) {
   M::FiberMemoryGuard memory;
   uint64_t host=0;
   mach_vm_size_t got=0;
   return HlePointerForOutput(guest,size,false,&host,RetainedOutput::Foreign,false) &&
          mach_vm_read_overwrite(mach_task_self(),host,size,reinterpret_cast<mach_vm_address_t>(data),&got)==KERN_SUCCESS && got==size;
  };
  bool interval_known=false;
  const auto write=[&](uint64_t guest,const void* data,size_t size) {
   const char* branch=nullptr;
   const char* detail="none";
   if(RetryVmPending(branch,[&] {
    std::lock_guard registry(child_registry_mutex);
    M::FiberMemoryGuard memory;
    uint64_t host=0;
    detail="none";
    if(!M::VmRangeUnchanged(generation,guest,size,&branch)) return false;
    if(const char* error=ValidateDirectoryOutput(guest,rsp,size,1,&host,false,interval_known)) { branch="directory_output"; detail=error; }
    else if(!M::CpuDestination(guest,host,size)) branch="cpu_destination";
    else if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(data),mach_msg_type_number_t(size))!=KERN_SUCCESS) branch="mach_write";
    else return true;
    return false;
   })) return true;
   Trace("UNWIND_OUTPUT_REFUSED route=%d branch=%s detail=%s guest=%llx size=%zx generation=%llu current=%llu",int(route),branch,detail,(unsigned long long)guest,size,(unsigned long long)generation,(unsigned long long)M::VmGeneration());
   return false;
  };
  if(route==RuntimeService::UnwindInfo) {
   using std::chrono::steady_clock;
   const auto ns=[](steady_clock::duration d) { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); };
   // A stack walk passes the same few output cells on each frame. Each thread keeps its last 4 written output intervals with
   // the VM generation of that write: at the same generation, the size read and the result copy skip the mapping walk (guest
   // query and host region lookup). Every refusal on that path reruns the full checks.
   struct UnwindOutputMemo { uint64_t guest=0,generation=0; };
   thread_local std::array<UnwindOutputMemo,4> unwind_outputs {};
   thread_local size_t unwind_output_victim=0;
   const auto route_t0=steady_clock::now();
   const auto flags=int32_t(b);
   ModuleInfoForUnwind local{};
   uint64_t size=0;
   auto* output_slot=std::find_if(unwind_outputs.begin(),unwind_outputs.end(),[&](const UnwindOutputMemo& m) { return m.guest==c; });
   interval_known=c && output_slot!=unwind_outputs.end() && output_slot->generation==generation && !boot_callback_frame;
   if(c && flags<3) {
    bool read=false;
    if(interval_known) {
     M::FiberMemoryGuard memory;
     mach_vm_size_t got=0;
     read=M::VmRangeUnchanged(generation,c,sizeof(size),nullptr) &&
          mach_vm_read_overwrite(mach_task_self(),Common::GuestMemory::HostAddress(c,sizeof(size)),sizeof(size),reinterpret_cast<mach_vm_address_t>(&size),&got)==KERN_SUCCESS && got==sizeof(size);
    }
    if(!read && !copy(c,&size,sizeof(size))) return "UNWIND_SIZE_READ";
   }
   local.st_size=size;
   const auto snapshot_t0=steady_clock::now();
   if(const char* error=SnapshotGuestModuleInfoForUnwind(a,flags,c ? &local : nullptr,copy,generation,&result)) return error;
   const auto snapshot_t1=steady_clock::now();
   if(c && (flags>=3 || result==OK)) {
    if(!write(c,&local,sizeof(local))) return "UNWIND_INFO_OUTPUT";
    if(output_slot==unwind_outputs.end()) { output_slot=&unwind_outputs[unwind_output_victim]; unwind_output_victim=(unwind_output_victim+1)%unwind_outputs.size(); }
    *output_slot={c,generation};
   }
   const auto route_t1=steady_clock::now();
   g_unwind_read_ns.fetch_add(ns(snapshot_t0-route_t0),std::memory_order_relaxed);
   g_unwind_snapshot_ns.fetch_add(ns(snapshot_t1-snapshot_t0),std::memory_order_relaxed);
   g_unwind_write_ns.fetch_add(ns(route_t1-snapshot_t1),std::memory_order_relaxed);
   g_unwind_route_ns.fetch_add(ns(route_t1-route_t0),std::memory_order_relaxed);
   if(interval_known) g_unwind_known.fetch_add(1,std::memory_order_relaxed);
   // diagnostic: sample unwind queries (first 64, then 1 in 1000); the per-call BOOT_RUNTIME_RESULT line is not written for
   // this route. Totals are taken before this call's own host time is added.
   static std::atomic<uint64_t> unwind_queries{0};
   if(const auto n=unwind_queries.fetch_add(1,std::memory_order_relaxed); n<64 || n%1000==0) {
   }
   UnwindWalkRecord(a,local.name,c && flags<3 && result==OK,int(result));
   break;
  }
  const bool from_addr=route==RuntimeService::ModuleInfoFromAddr;
  const uint64_t guest=from_addr ? c : a;
  if(!guest || !Common::GuestMemory::Valid(guest,offsetof(ModuleInfo,handle)+sizeof(KernelModule)) ||
     (from_addr && int32_t(b)!=2)) return "UNWIND_MODULE_HANDLE_ARGUMENT";
  const uint64_t handle_addr=guest+offsetof(ModuleInfo,handle);
  ModuleInfo local{};
  if(!from_addr && !copy(handle_addr,&local.handle,sizeof(local.handle))) return "UNWIND_MODULE_HANDLE_READ";
  if(!import.adapter || !import.host_function) return "UNWIND_MODULE_HANDLE_BINDING";
  SysvCall native=call;
  native.memory_base=0; native.guest_args=false;
  native.gp[from_addr ? 2 : 0]=reinterpret_cast<uint64_t>(&local);
  HleAdapterCall(import,&native);
  if(native.unsupported) return "UNWIND_MODULE_HANDLE_BINDING";
  result=int32_t(native.rax);
  if(from_addr && !write(handle_addr,&local.handle,sizeof(local.handle))) return "UNWIND_MODULE_HANDLE_OUTPUT";
  break;
 }
 case RuntimeService::InstallExceptionHandler:
 case RuntimeService::RemoveExceptionHandler: {
  const int signum=int32_t(a);
  if(!IsAllowedExceptionSignal(signum)) { result=KERNEL_ERROR_EINVAL; break; }
  if(!principal_guest || size_t(signum)>=principal_guest->guest_exception_handlers.size()) return "KERNEL_EXCEPTION_HANDLER_STATE";
  auto& slot=principal_guest->guest_exception_handlers[signum];
  if(route==RuntimeService::RemoveExceptionHandler) slot.store(0,std::memory_order_release);
  else {
   uint64_t empty=0;
   if(!slot.compare_exchange_strong(empty,b,std::memory_order_acq_rel,std::memory_order_relaxed)) result=KERNEL_ERROR_EAGAIN;
  }
  break;
 }
 case RuntimeService::RaiseException: {
  if(const char* error=RaiseGuestExceptionCall(call,rsp,&result)) return error;
  break;
 }
 case RuntimeService::DirectQuery: {
  // Native writes start, end and memory type, leaving the trailing ABI padding untouched.
  alignas(int64_t) std::array<uint8_t,24> local{};
  result=M::KernelDirectMemoryQuery(int64_t(a),int32_t(b),c ? local.data() : nullptr,d);
  if(result==OK) if(const char* error=CopyDirectoryOutput(c,rsp,local.data(),20,alignof(int64_t))) return error;
  break;
 }
 case RuntimeService::VirtualQuery: {
  M::VirtualQueryInfo local{};
  result=M::KernelVirtualQuery(reinterpret_cast<const void*>(a),int32_t(b),c ? &local : nullptr,d);
  if(result==OK) if(const char* error=output(c,local)) return error;
  break;
 }
 case RuntimeService::IsStack: {
  void* start=nullptr;
  void* end=nullptr;
  result=M::KernelIsStack(reinterpret_cast<void*>(a),&start,&end);
  if(result==OK) if(const char* error=pair_output(b,reinterpret_cast<uint64_t>(start),c,reinterpret_cast<uint64_t>(end))) return error;
  break;
 }
 case RuntimeService::Reserve: {
  if(!a) { result=KERNEL_ERROR_EINVAL; break; }
  std::unique_lock<RegistryMutex> registry(child_registry_mutex);
  std::optional<M::FiberMemoryGuard> memory(std::in_place);
  uint64_t host=0,hint=0;
  if(const char* error=ValidateDirectoryOutput(a,rsp,8,8,&host)) return error;
  if(!read(a,&hint,8) || !M::CpuDestination(a,host,8)) return "BOOT_RESERVE_CELL";
  if(M::FixedReserveReplacesGuest(hint,b,int32_t(c),d)) {
   // The fixed address is already in the cell, so only the mapping changes; refuse a cell that would go away with it.
   if(a<hint+b && hint<a+8) return "RESERVE_FIXED_CELL";
#if defined(KYTY_FEX_GUEST)
   if(environment_params>=hint && environment_params-hint<b) return "RESERVE_FIXED_ENVIRONMENT";
#endif
   memory.reset();
   registry.unlock();
   EpochBlockGuest epoch;
   epoch.Release();
   if(!epoch.Released()) return "RESERVE_FIXED_EPOCH";
   constexpr std::string_view retry="RESERVE_FIXED_RETRY_AUTHORITY";
   const auto deadline=std::chrono::steady_clock::now()+Libs::LibKernel::Memory::GuestStallLimit;
   GpuCodeAuthority* held=nullptr;
   const auto with_epoch=[&](const std::function<const char*()>& operation) -> const char* {
    const AuthorityStopWorld stop_world; // reserve fixed: keeps the rendezvous under thread model bit 8
    GpuCodeAuthority authority;
    const auto status=authority.TryAcquire(std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(10)));
    if(status==M::DirectCpuStatus::RetryAuthority) return retry.data();
    if(status!=M::DirectCpuStatus::Ready) return "RESERVE_FIXED_AUTHORITY";
    held=&authority;
    const char* error=operation();
    held=nullptr;
    return error;
   };
   const auto effect=[&]() -> const char* {
    const M::DirectCpuAlias range{hint,b};
    if(!held->Allows(std::span(&range,1))) return "RESERVE_FIXED_PROTECTED";
    const auto before=M::VmGeneration();
    if(const char* error=M::ReplaceFixedRangeWithReservedGuest(hint,b,&result)) return error;
    PublishMappingGeneration(before);
    return nullptr;
   };
   const char* error=nullptr;
   // Identity view: in-place PM4 over the range is transient (the CP releases it when it leaves the buffer), retried as a busy
   // authority until the deadline, with real sleeps and without the drain and stop-the-world of a refused attempt.
   constexpr std::string_view pm4_busy="RESERVE_FIXED_PM4_BUSY";
   const bool pm4_retry=M::IdentityPm4Guard();
   do {
    if(EventFlagStopping()) return "RESERVE_FIXED_ABORTED";
    if(std::chrono::steady_clock::now()>=deadline) return error && std::string_view(error)==pm4_busy ? pm4_busy.data() : "RESERVE_FIXED_AUTHORITY_TIMEOUT";
    error=pm4_retry && M::IdentityPm4Busy(hint,b,true) ? pm4_busy.data() : M::SetFlipMemoryEffectGuest(effect,M::CommandOriginGuest::UnmapMemory,with_epoch);
    if(!error) break;
    if(pm4_retry && std::string_view(error)==pm4_busy) std::this_thread::sleep_for(std::chrono::microseconds(500));
    else if(std::string_view(error)==retry) std::this_thread::yield();
    else break;
   } while(true);
   epoch.Reacquire();
   if(error) return error;
   break;
  }
  const auto publish=+[](uint64_t address,void* context) {
   const auto host=*static_cast<const uint64_t*>(context);
   return GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&address),sizeof(address))==KERN_SUCCESS;
  };
  const auto before=M::VmGeneration();
  if(const char* error=M::ReserveFreeVirtualRange(hint,b,int32_t(c),d,publish,&host,&result)) return error;
  if(result!=OK) Trace("RESERVE_FAILED hint=%llx size=%llx flags=%x alignment=%llx result=%x",(unsigned long long)hint,(unsigned long long)b,unsigned(c),(unsigned long long)d,unsigned(result));
  PublishMappingGeneration(before);
  break;
 }
 case RuntimeService::Seek:
 case RuntimeService::PosixSeek: {
  if(g->active_fiber_guest || Libs::Fiber::HasActiveContext()) return "SEEK_FIBER";
  uint64_t error_host=0;
  if(route==RuntimeService::PosixSeek) if(const char* error=ErrnoStorage(&error_host)) return error;
  auto position=FileSystem::SeekGuest(int32_t(a),int64_t(b),int32_t(c));
  if(position<0 && route==RuntimeService::PosixSeek) {
   const int error=KernelToPosix(int32_t(position));
   if(GuestMachWrite(error_host,reinterpret_cast<vm_offset_t>(&error),4,RetainedOutput::Errno)!=KERN_SUCCESS) return "BOOT_SEEK_ERRNO_COPY";
   position=-1;
  }
  SetSysvResult(&call,position);
  return nullptr;
 }
 case RuntimeService::LoadModule: {
  // Any guest thread may call this, as on the console. A child is admitted for a reload only (no rendezvous, no init).
  if(g->active_fiber_guest || Libs::Fiber::HasActiveContext() || (g->child ? !principal_guest || g==principal_guest : g!=principal_guest) ||
     g->call_depth!=1 || epoch_depth_guest!=1 || epoch_released_guest || epoch_exclusive_guest) return "BOOT_MODULE_CONTEXT";
  if(uint32_t(d) || call.gp[4] || b>0x10000 || (b && !c)) return "BOOT_MODULE_ARGUMENTS";
  if(b) {
   uint64_t host=0;
   if(!HlePointer(c,b,false,&host)) return "BOOT_MODULE_ARGUMENT_RANGE";
  }
  uint64_t caller=0;
  if(!read(rsp,&caller,sizeof(caller))) return "BOOT_MODULE_CALLER_CELL";
  const auto result_guest=call.gp[5];
  std::array<char,4096> path{};
  size_t path_size=0;
  for(;path_size<path.size();++path_size) {
   if(!Common::GuestMemory::Valid(a,path_size+1) || !read(a+path_size,&path[path_size],1)) return "BOOT_MODULE_PATH";
   if(!path[path_size]) break;
  }
  if(path_size==path.size() || !std::string_view(path.data(),path_size).starts_with("/app0/")) return "BOOT_MODULE_PATH_SCOPE";
  if(result_guest) {
   std::lock_guard registry(child_registry_mutex);
   M::FiberMemoryGuard memory;
   uint64_t host=0;
   if(const char* error=ValidateDirectoryOutput(result_guest,rsp,4,4,&host)) return error;
  }
  auto* linker=Common::Singleton<RuntimeLinker>::Instance();
  if(auto* old=linker->FindProgramByFileName(path.data())) {
   auto count=old->load_count.load(std::memory_order_relaxed);
   if(!old->boot_runtime_module || !old->initialized || old->initializing || !count || count==UINT32_MAX) return "BOOT_MODULE_DUPLICATE_OWNER";
   if(result_guest) if(const char* error=output(result_guest,int{OK})) return error;
   // Every caller holds E shared, so adoption and init (E exclusive or retained) cannot interleave; reloads from
   // several threads can, hence the CAS.
   do {
    if(!count || count==UINT32_MAX) return "BOOT_MODULE_DUPLICATE_OWNER";
   } while(!old->load_count.compare_exchange_weak(count,count+1,std::memory_order_relaxed));
   SetSysvResult(&call,old->unique_id);
   return nullptr;
  }
  // shortcut: a first load from a child is refused; adoption, publication and retained init are principal-only. Lift
  // the principal checks in StagingRuntimeModule, PublishLoaderCode and BeginRetainedInit/RetainedInitOwner when needed.
  if(g->child) {
   return "BOOT_MODULE_CHILD_FIRST_LOAD";
  }
  EpochBlockGuest capture_epoch;
  capture_epoch.Release();
  if(!capture_epoch.Released()) return "BOOT_MODULE_CAPTURE_EPOCH";
  const auto retained=FileSystem::RetainReadOnly(path.data());
  if(retained.refusal) return retained.refusal;
  if(!retained.file) {
   if(retained.error!=Libs::Posix::POSIX_ENOENT) return "BOOT_MODULE_OPEN";
   capture_epoch.Reacquire();
   const int missing=KERNEL_ERROR_ENOENT;
   if(result_guest) if(const char* error=output(result_guest,missing)) return error;
   SetSysvResult(&call,missing);
   return nullptr;
  }
  // shortcut: bound preview memory at 512 MiB (largest runtime module seen: ~120 MiB); raise it if a module needs more.
  if(retained.size<sizeof(Elf64_Ehdr) || retained.size>512*1024*1024) return "BOOT_MODULE_SIZE";
  std::vector<uint8_t> image;
  try { image.resize(retained.size); }
  catch(const std::bad_alloc&) { return "BOOT_MODULE_CAPTURE_ALLOCATION"; }
  struct Capture { const std::shared_ptr<const FileSystem::ReadOnlyFile>& file; uint8_t* output; } capture{retained.file,image.data()};
  const auto validate=+[](void* context) -> const char* {
   const auto& capture=*static_cast<const Capture*>(context);
   return FileSystem::IsRetainedReadOnly(capture.file) ? nullptr : "BOOT_MODULE_ROOT_RETIRED";
  };
  const auto copy=+[](const void* input,uint64_t size,void* context) -> const char* {
   std::memcpy(static_cast<Capture*>(context)->output,input,size);
   return nullptr;
  };
  for(uint64_t offset=0;offset<retained.size;) {
   capture.output=image.data()+offset;
   const auto count=std::min<uint64_t>(0x10000,retained.size-offset);
   const auto captured=FileSystem::ReadAtGuest(retained.file,offset,count,validate,copy,&capture);
   if(captured.refusal) return captured.refusal;
   if(captured.bytes<=0 || uint64_t(captured.bytes)>count) return "BOOT_MODULE_CAPTURE_READ";
   offset+=uint64_t(captured.bytes);
  }
  if(!FileSystem::IsRetainedReadOnly(retained.file)) return "BOOT_MODULE_ROOT_RETIRED";
  const char* error=nullptr;
  auto prepared=linker->PrepareModule(path.data(),&error,&image);
  if(!prepared) return error ? error : "BOOT_MODULE_PREPARE";
  // Temporarily replace the released dispatch epoch with the module rendezvous. Restore it after release.
  ModuleEpochScope module_epoch;
  constexpr auto acquire_timeout=Libs::LibKernel::Memory::GuestStallLimit;
  // A VM or loader lock found busy before adoption is transient (CP effect, another thread's VM transaction). Never wait
  // for it under E: drop the fatal sink and the rendezvous (E exclusive, parked participants), let RetryVmContention
  // pause and wake the CP, then admit again from the start. Order: E (rendezvous) > g_program_gpu_domain > VM operation.
  static constexpr char module_busy[]="BOOT_MODULE_LOCK_BUSY";
  std::optional<RendezvousExclusive> hold;
  std::optional<ModuleFatalScope> fatal_scope;
  const TableReadView* prior=nullptr;
  decltype(M::VmGeneration()) vm_before{};
  Program* program=nullptr;
  const char* busy_cause=nullptr;
  unsigned attempts=0;
  const auto busy_start=std::chrono::steady_clock::now();
  const char* admitted=M::RetryVmContention(module_busy,[&]() -> const char* {
  ++attempts;
  auto& module_hold=hold.emplace();
  const char* acquire=module_hold.Acquire(false,std::chrono::steady_clock::now()+acquire_timeout,true);
  if(acquire) return std::string_view(acquire)=="LOADER_LIVE_DEADLINE" ? "BOOT_MODULE_EPOCH_ACQUIRE_TIMEOUT" : acquire;
  // An admitted publication keeps its participants parked through the constructors.
  module_hold.deadline=std::chrono::steady_clock::time_point::max();
  if(const char* stop=CheckRuntimeModuleContexts()) return stop;
  if(!FileSystem::IsRetainedReadOnly(retained.file)) return "BOOT_MODULE_ROOT_RETIRED";
  uint64_t captured_caller=0;
  if(!read(rsp,&captured_caller,sizeof(captured_caller)) || captured_caller!=caller) return "BOOT_MODULE_OUTER_FRAME";
  if(b) {
   uint64_t host=0;
   if(!HlePointer(c,b,false,&host)) return "BOOT_MODULE_ARGUMENT_RANGE";
  }
  if(result_guest) {
   std::lock_guard registry(child_registry_mutex);
   M::FiberMemoryGuard memory;
   uint64_t host=0;
   if(const char* stop=ValidateDirectoryOutput(result_guest,rsp,4,4,&host)) return stop;
  }
  // Legacy loader assertions use the current thread's fatal sink. After adoption can begin,
  // report those failures with this bridge's terminal exit and never enter shutdown with a half-loaded module.
  fatal_scope.emplace();
  prior=ReadStateTables();
  if(!prior || prior->owner!=g || g->tables_dirty) return "BOOT_MODULE_TABLE_PREIMAGE";
  vm_before=M::VmGeneration();
  {
   StageModuleTables stage(&module_hold);
   program=linker->LoadBootRuntimeModule(prepared,&error);
  }
  if(program) return nullptr;
  if(error && (std::string_view(error).starts_with("FROZEN_MEMORY_BUSY") || std::string_view(error)=="BOOT_MODULE_THUNK_PREFLIGHT_BUSY")) {
   // Nothing was mapped or adopted; prepared is intact. Release in declaration-reverse order.
   if(!busy_cause) Trace("BOOT_MODULE_BUSY_FIRST cause=%s",error);
   busy_cause=error; fatal_scope.reset(); hold.reset();
   return module_busy;
  }
  return error ? error : "BOOT_MODULE_ADOPT";
  });
  const auto waited_ms=(long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-busy_start).count();
  if(admitted==module_busy) {
   Trace("BOOT_MODULE_BUSY_TIMEOUT last=%s attempts=%u waited_ms=%lld",busy_cause ? busy_cause : "none",attempts,waited_ms);
   return std::string_view(busy_cause ? busy_cause : "")=="BOOT_MODULE_THUNK_PREFLIGHT_BUSY" ? "BOOT_MODULE_THUNK_PREFLIGHT_BUSY_TIMEOUT" : "FROZEN_MEMORY_BUSY_TIMEOUT";
  }
  if(admitted) {
   if(attempts>1) Trace("BOOT_MODULE_BUSY_THEN_STOP reason=%s last=%s attempts=%u waited_ms=%lld",admitted,busy_cause ? busy_cause : "none",attempts,waited_ms);
   return admitted;
  }
  if(attempts>1) Trace("BOOT_MODULE_BUSY_RETRIED last=%s attempts=%u waited_ms=%lld",busy_cause ? busy_cause : "none",attempts,waited_ms);
  auto& module_hold=*hold;
  const auto terminal=[](const char* reason) -> const char* {
   Trace("STOP %s published_handle=0 resume=0",reason);
   std::fflush(nullptr);
   _exit(10);
  };
  try {
   const auto& info=*program->dynamic_info;
   if(const char* stop=PublishLoaderCode(module_hold,*prior)) return terminal(stop);
   const auto entry_is_owned=[&](uint64_t address) {
    const auto* hdr=program->elf->GetEhdr();
    const auto* seg=program->elf->GetPhdr();
    if(address<program->base_vaddr || !PthreadGuestCallback(address,false)) return false;
    const auto offset=address-program->base_vaddr;
    for(uint16_t i=0;i<hdr->e_phnum;++i) if(seg[i].p_type==PT_LOAD && (seg[i].p_flags&PF_X) &&
       offset>=seg[i].p_vaddr && offset-seg[i].p_vaddr<seg[i].p_filesz) return true;
    return false;
   };
   int init_result=0;
   const auto initialize=[&]() -> const char* {
    const M::FiberProtectedRange cells[]={{rsp,8,"module_outer_return"},{result_guest,4,"module_result"}};
    BootCallbackFrame frame{std::span(cells,result_guest ? 2 : 1),true};
    BootCallbackScope active(frame);
    if(info.init_vaddr) {
     const auto address=program->base_vaddr+info.init_vaddr;
     if(!entry_is_owned(address)) return "BOOT_MODULE_INIT_ENTRY";
     const auto initialized=Call(address,{b,c,0},0,"runtime module init");
     if(!initialized.returned || int32_t(initialized.rax)<0 || g->exit_requested) return "BOOT_MODULE_INIT_STOP";
     init_result=int32_t(initialized.rax);
    }
    for(uint64_t i=0;i<info.init_array_size;i+=8) {
     uint64_t address=0;
     if(!read(program->base_vaddr+info.init_array_vaddr+i,&address,8)) return "BOOT_MODULE_INIT_ARRAY_READ";
     if(!address || address==UINT64_MAX) continue;
     if(!entry_is_owned(address)) return "BOOT_MODULE_INIT_ARRAY_ENTRY";
     if(!Call(address,{},0,"runtime module init array").returned || g->exit_requested) return "BOOT_MODULE_INIT_ARRAY_STOP";
    }
    if(frame.locks.count) return "BOOT_MODULE_INIT_LOCKS_OUTSTANDING";
    return nullptr;
   };
   // Keep the parked participants reserved while the owner executes nested HLE under shared E.
   if(const char* stop=module_hold.BeginRetainedInit(program->base_vaddr,true)) return terminal(stop);
   const auto outer_hle=call_hle_guest;
   const auto* outer_name=call_name;
   if(const char* stop=initialize()) return terminal(stop);
   call_hle_guest=outer_hle;
   call_name=outer_name;
   if(const char* stop=module_hold.ReacquireRetainedInit()) return terminal(stop);
   uint64_t after=0;
   if(!RuntimeServicePrincipal() || !epoch_exclusive_guest || !read(rsp,&after,sizeof(after)) || after!=caller || !g->stop_reason.empty()) return terminal("BOOT_MODULE_OUTER_FRAME");
   try {
    const auto patch=[&](uint64_t guest,uint64_t expected,uint64_t value,bool write) {
     if(!PthreadGuestCallback(value,false) || (value>=g->thunk_page && value-g->thunk_page<ThunkPageSize) || value==g->done || value==g->error_trap) return false;
     std::lock_guard registry(child_registry_mutex);
     M::FiberMemoryGuard memory;
     // Live guest rights of the export after its constructors: executable code, not writable (SetProgramMemoryProtection per segment).
     if(!M::CheckFiberEntry(value) || M::CheckGuestWrite(value,1)) return false;
     const M::FiberProtectedRange result_cell{result_guest,4,"module_result"};
     if(result_guest && M::CheckFiberRanges(guest,8,&result_cell,1)) return false;
     uint64_t host=0,observed=0;
     if(ValidateDirectoryOutput(guest,rsp,8,8,&host) || !read(guest,&observed,8) || observed!=expected) return false;
     if(!write) return true;
     return M::CpuDestination(guest,host,8) && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&value),8)==KERN_SUCCESS;
    };
    if(const char* error=linker->BindBootMainPlt(program,patch)) return terminal(error);
   } catch(...) { return terminal("BOOT_MODULE_PLT_EXCEPTION"); }
   if(result_guest) if(const char* error=output(result_guest,init_result)) return terminal(error);
   {
    std::lock_guard registry(child_registry_mutex);
    M::FiberMemoryGuard memory;
    PublishMappingGeneration(vm_before);
   }
   program->load_count=1;
   program->initializing=false;
   program->initialized=true;
   program->boot_runtime_module=true;
   module_hold.CompleteRetainedInit();
   SetSysvResult(&call,program->unique_id);
   return nullptr;
  } catch(...) { return terminal("BOOT_MODULE_INIT_EXCEPTION"); }
 }
 case RuntimeService::Dlsym: {
  const int32_t handle=int32_t(a);
  if(handle<0) return "BOOT_MODULE_DLSYM_HANDLE";
  constexpr auto acquire_timeout=Libs::LibKernel::Memory::GuestStallLimit;
  const auto acquire_deadline=std::chrono::steady_clock::now()+acquire_timeout;
  auto* const linker=Common::Singleton<RuntimeLinker>::Instance();
  Program* program=nullptr;
  if(handle==0) {
   if(!linker->TryMainProgramUntil(acquire_deadline,&program)) return "BOOT_DLSYM_LINKER_TIMEOUT";
  } else {
   program=linker->FindProgramById(handle);
  }
  if(handle==0) {
   if(!program || !program->elf || program->elf->IsShared() || !program->export_symbols) return "BOOT_MODULE_DLSYM_HANDLE";
  } else if(!program || !program->boot_runtime_module || !program->initialized || program->initializing || !program->load_count.load(std::memory_order_relaxed)) {
   return "BOOT_MODULE_DLSYM_HANDLE";
  }
  if(!c) { result=KERNEL_ERROR_EFAULT; break; }
  const auto read_without_gpu=[](uint64_t guest,void* data,size_t size) {
   uint64_t host=0;
   mach_vm_size_t got=0;
   return HlePointerForOutput(guest,size,false,&host,RetainedOutput::Foreign,false) &&
          mach_vm_read_overwrite(mach_task_self(),host,size,reinterpret_cast<mach_vm_address_t>(data),&got)==KERN_SUCCESS && got==size;
  };
  std::array<char,4096> symbol{};
  if(b) {
   std::optional<M::FiberMemoryGuard> memory;
   if(handle==0 && !memory.emplace(acquire_deadline,true).owns_lock()) return "BOOT_DLSYM_MEMORY_TIMEOUT";
   size_t i=0;
   for(;i<symbol.size();++i) {
    if(handle==0 && std::chrono::steady_clock::now()>=acquire_deadline) return "BOOT_MODULE_EPOCH_ACQUIRE_TIMEOUT";
    if(!Common::GuestMemory::Valid(b,i+1) || !(handle==0 ? read_without_gpu(b+i,&symbol[i],1) : read(b+i,&symbol[i],1))) return "BOOT_MODULE_DLSYM_STRING";
    if(!symbol[i]) break;
   }
   if(i==symbol.size()) return "BOOT_MODULE_DLSYM_STRING_LIMIT";
  }
  if(!import.adapter || !import.host_function) return "BOOT_MODULE_DLSYM_BINDING";
  uint64_t address=0;
  if(handle==0) {
   if(std::chrono::steady_clock::now()>=acquire_deadline) return "BOOT_MODULE_EPOCH_ACQUIRE_TIMEOUT";
   result=ResolveMainGuestDlsym(*program,b ? symbol.data() : nullptr,&address);
   if(std::chrono::steady_clock::now()>=acquire_deadline) return "BOOT_MODULE_EPOCH_ACQUIRE_TIMEOUT";
  } else {
   void* local=nullptr;
   SysvCall native=call;
   native.memory_base=0; native.guest_args=false;
   native.gp[1]=b ? reinterpret_cast<uint64_t>(symbol.data()) : 0;
   native.gp[2]=reinterpret_cast<uint64_t>(&local);
   HleAdapterCall(import,&native);
   if(native.unsupported) return "BOOT_MODULE_DLSYM_BINDING";
   address=reinterpret_cast<uint64_t>(local);
   result=int32_t(native.rax);
  }
  const auto prepare_output=[&](auto deadline,uint64_t* host) -> const char* {
   {
    M::FiberMemoryGuard ranges(deadline,true);
    if(!ranges.owns_lock()) return "BOOT_DLSYM_MEMORY_TIMEOUT";
    if(const char* error=ValidateDirectoryOutput(c,rsp,8,8,host,false)) return error;
   }
   return M::CpuDestinationUntil(c,*host,8,deadline);
  };
  const auto write_output=[](uint64_t host,const uint64_t& value) {
   return mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(&value),sizeof(value))==KERN_SUCCESS;
  };
  if(result==OK) {
   const auto* hdr=program->elf->GetEhdr();
   const auto* seg=program->elf->GetPhdr();
   if(address<program->base_vaddr || !Common::GuestMemory::Valid(address,1)) return "BOOT_MODULE_DLSYM_ADDRESS";
   const auto offset=address-program->base_vaddr;
   if(std::none_of(seg,seg+hdr->e_phnum,[&](const auto& range) {
    return (range.p_type==PT_LOAD || range.p_type==PT_OS_RELRO) && range.p_flags &&
           offset>=range.p_vaddr && offset-range.p_vaddr<range.p_memsz;
   })) return "BOOT_MODULE_DLSYM_ADDRESS";
  } else if(address) {
   return "BOOT_MODULE_DLSYM_ERROR_ADDRESS";
  } else if(handle==0 && result==KERNEL_ERROR_ESRCH && b && std::string_view(symbol.data())=="scriptingGetMem") {
   if(!principal_guest) return "BOOT_DLSYM_SCRIPTING_CALLER";
   static constexpr uint64_t kStubPageSize=0x4000;
   static constexpr size_t kStubSize=78;
   const auto build_stub=[](uint64_t target) {
    std::array<uint8_t,kStubSize> stub={
     0xb8,0x10,0x00,0x00,0x00,               // mov eax, 0x10
     0x48,0x83,0xff,0x10,                     // cmp rdi, 0x10
     0x48,0x0f,0x42,0xf8,                     // cmovb rdi, rax
     0x48,0x8d,0x47,0xff,                     // lea rax, [rdi - 1]
     0x48,0x85,0xf8,                           // test rax, rdi
     0x75,0x35,                                 // jne +0x35 (.fail @ 0x4b)
     0x48,0x83,0xec,0x18,                     // sub rsp, 0x18
     0x48,0xc7,0x04,0x24,0x00,0x00,0x00,0x00, // mov qword ptr [rsp], 0
     0x48,0x89,0xf2,                           // mov rdx, rsi
     0x48,0x89,0xfe,                           // mov rsi, rdi
     0x48,0x89,0xe7,                           // mov rdi, rsp
     0x48,0xb8,0,0,0,0,0,0,0,0,               // movabs rax, api6
     0xff,0xd0,                                 // call rax
     0x85,0xc0,                                 // test eax, eax
     0x48,0x8b,0x04,0x24,                     // mov rax, qword ptr [rsp]
     0xba,0x00,0x00,0x00,0x00,                 // mov edx, 0
     0x48,0x0f,0x45,0xc2,                     // cmovne rax, rdx
     0x48,0x83,0xc4,0x18,                     // add rsp, 0x18
     0xc3,                                     // ret
     0x31,0xc0,                                 // .fail: xor eax, eax
     0xc3                                      // ret
    };
    for(size_t i=0;i<sizeof(target);++i) stub[0x2d+i]=uint8_t(target>>(i*8));
    return stub;
   };
   const auto readback_stub_page=[](uint64_t guest,const std::array<uint8_t,kStubSize>& expected) {
    std::vector<uint8_t> readback(kStubPageSize);
    mach_vm_size_t got=0;
    return mach_vm_read_overwrite(mach_task_self(),Common::GuestMemory::HostAddress(guest,kStubPageSize),kStubPageSize,
                                  reinterpret_cast<mach_vm_address_t>(readback.data()),&got)==KERN_SUCCESS &&
           got==kStubPageSize && std::memcmp(readback.data(),expected.data(),expected.size())==0 &&
           std::all_of(readback.data()+expected.size(),readback.data()+readback.size(),[](uint8_t byte) { return byte==0xcc; });
   };
   if(const uint64_t published=principal_guest->scripting_get_mem_guest.load(std::memory_order_acquire)) {
    uint64_t current_api6=0;
    if(!linker->TryApplicationHeapPosixMemalignGuestUntil(acquire_deadline,&current_api6)) return "BOOT_DLSYM_LINKER_TIMEOUT";
    if(current_api6!=principal_guest->scripting_get_mem_target) return "BOOT_DLSYM_HEAP_API_CHANGED";
    const auto* const code_range=FindRange(published);
    if((published & (kStubPageSize-1)) || !code_range || !code_range->live || code_range->base!=published ||
       code_range->size!=kStubPageSize || !Common::GuestMemory::Valid(published,kStubPageSize)) return "BOOT_DLSYM_STUB_READBACK";
    const auto expected_stub=build_stub(principal_guest->scripting_get_mem_target);
    {
     std::unique_lock registry(child_registry_mutex,std::defer_lock);
     if(!registry.try_lock_until(acquire_deadline) || std::chrono::steady_clock::now()>=acquire_deadline) return "RENDEZVOUS_REGISTRY_TIMEOUT";
     M::FiberMemoryGuard memory(acquire_deadline);
     if(!memory.owns_lock()) return "BOOT_DLSYM_MEMORY_TIMEOUT";
     if(!M::CheckImmutableCodeRange(published,kStubPageSize,acquire_deadline)) {
      return std::chrono::steady_clock::now()>=acquire_deadline ? "BOOT_DLSYM_MEMORY_TIMEOUT" : "BOOT_DLSYM_STUB_PROTECTION";
     }
     if(!readback_stub_page(published,expected_stub)) return "BOOT_DLSYM_STUB_READBACK";
     uint64_t out_host=0;
     if(const char* error=prepare_output(acquire_deadline,&out_host)) return error;
     if(std::chrono::steady_clock::now()>=acquire_deadline) return "BOOT_MODULE_EPOCH_ACQUIRE_TIMEOUT";
     if(!write_output(out_host,published)) return "KERNEL_DIRECTORY_OUTPUT_COPY";
    }
    SetSysvResult(&call,OK);
    return nullptr;
   }
   if(!RuntimeServicePrincipal() || g!=principal_guest || g->call_depth!=1 ||
      epoch_depth_guest!=1 || epoch_released_guest || epoch_exclusive_guest ||
      g->exit_requested || !g->stop_reason.empty() ||
      first_stop_state.load(std::memory_order_acquire) ||
      fiber_poisoned.load(std::memory_order_acquire)) return "BOOT_DLSYM_SCRIPTING_CALLER";
   const auto valid_target_bounds=[&](uint64_t target) {
    const auto* range=FindRange(target);
    return target && range && range->live &&
           !(target>=g->thunk_page && target-g->thunk_page<ThunkPageSize) &&
           target!=g->done && target!=g->error_trap;
   };
   uint64_t pre_api6=0;
   if(!linker->TryApplicationHeapPosixMemalignGuestUntil(acquire_deadline,&pre_api6)) return "BOOT_DLSYM_LINKER_TIMEOUT";
   uint64_t caller=0;
   {
    std::unique_lock registry(child_registry_mutex,std::defer_lock);
    if(!registry.try_lock_until(acquire_deadline) || std::chrono::steady_clock::now()>=acquire_deadline) return "RENDEZVOUS_REGISTRY_TIMEOUT";
    M::FiberMemoryGuard memory(acquire_deadline,true);
    if(!memory.owns_lock()) return "BOOT_DLSYM_MEMORY_TIMEOUT";
    if(!read_without_gpu(rsp,&caller,sizeof(caller))) return "BOOT_DLSYM_SCRIPTING_CALLER";
    uint64_t host=0;
    if(const char* error=ValidateDirectoryOutput(c,rsp,8,8,&host,false)) return error;
    if(!valid_target_bounds(pre_api6) || !M::CheckFiberEntry(pre_api6) || M::CheckGuestWrite(pre_api6,1)) return "BOOT_DLSYM_HEAP_API";
   }
   if(std::chrono::steady_clock::now()>=acquire_deadline) return "BOOT_MODULE_EPOCH_ACQUIRE_TIMEOUT";
   uint64_t stub_guest=0;
   {
    EpochBlockGuest stub_epoch;
    stub_epoch.Release();
    if(!stub_epoch.Released()) return "BOOT_DLSYM_SCRIPTING_CALLER";
    ModuleEpochScope module_epoch;
    RendezvousExclusive module_hold;
    module_hold.release_timeout_exit=77;
    const char* acquire=module_hold.Acquire(false,acquire_deadline,true);
    if(acquire) return std::string_view(acquire)=="LOADER_LIVE_DEADLINE" ? "BOOT_MODULE_EPOCH_ACQUIRE_TIMEOUT" : acquire;
    // Acquisition succeeded within its deadline; Release() retains its own kDiag departure deadline.
    module_hold.deadline=std::chrono::steady_clock::time_point::max();
    if(const char* stop=CheckRuntimeModuleContexts(acquire_deadline)) return stop;
    if(principal_guest->scripting_get_mem_guest.load(std::memory_order_acquire)!=0) return "BOOT_DLSYM_STUB_INSTALL";
    uint64_t api6=0;
    if(!linker->TryApplicationHeapPosixMemalignGuestUntil(acquire_deadline,&api6)) return "BOOT_DLSYM_LINKER_TIMEOUT";
    {
     std::unique_lock registry(child_registry_mutex,std::defer_lock);
     if(!registry.try_lock_until(acquire_deadline) || std::chrono::steady_clock::now()>=acquire_deadline) return "RENDEZVOUS_REGISTRY_TIMEOUT";
     M::FiberMemoryGuard memory(acquire_deadline,true);
     if(!memory.owns_lock()) return "BOOT_DLSYM_MEMORY_TIMEOUT";
     uint64_t captured_caller=0;
     if(!read_without_gpu(rsp,&captured_caller,sizeof(captured_caller)) || captured_caller!=caller) return "BOOT_DLSYM_SCRIPTING_CALLER";
     uint64_t host=0;
     if(const char* error=ValidateDirectoryOutput(c,rsp,8,8,&host,false)) return error;
     if(!valid_target_bounds(api6) || !M::CheckFiberEntry(api6) || M::CheckGuestWrite(api6,1)) return "BOOT_DLSYM_HEAP_API";
    }
    const auto* const prior=ReadStateTables();
    if(!prior || prior->owner!=g || g->tables_dirty) return "BOOT_MODULE_TABLE_PREIMAGE";
    if(std::chrono::steady_clock::now()>=acquire_deadline) return "BOOT_MODULE_EPOCH_ACQUIRE_TIMEOUT";
    const auto stub=build_stub(api6);
    ModuleFatalScope fatal_scope;
    const auto terminal=[](const char* reason) -> const char* {
     Trace("STOP %s published_handle=0 resume=0",reason);
     std::_Exit(77);
    };
    uint64_t vm_before=0;
    bool mutated=false;
    const char* install_error=nullptr;
    {
     StageModuleTables stage(&module_hold);
     stub_guest=linker->InstallGuestCodeStub(stub,"scriptingGetMem",acquire_deadline,&vm_before,&mutated,&install_error);
    }
    if(!stub_guest) {
     const char* reason=install_error ? install_error : "BOOT_DLSYM_STUB_INSTALL";
     return mutated ? terminal(reason) : reason;
    }
    const auto publish_deadline=std::chrono::steady_clock::now()+acquire_timeout;
    try {
     if(const char* stop=PublishLoaderCode(module_hold,*prior,publish_deadline)) return terminal(stop);
     if((stub_guest & (kStubPageSize-1)) || !Common::GuestMemory::Valid(stub_guest,kStubPageSize)) return terminal("BOOT_DLSYM_STUB_READBACK");
     const auto* const code_range=FindRange(stub_guest);
     if(!code_range || !code_range->live || code_range->base!=stub_guest || code_range->size!=kStubPageSize) return terminal("BOOT_DLSYM_STUB_READBACK");
     {
      std::unique_lock registry(child_registry_mutex,std::defer_lock);
      if(!registry.try_lock_until(publish_deadline) || std::chrono::steady_clock::now()>=publish_deadline) return terminal("RENDEZVOUS_REGISTRY_TIMEOUT");
      M::FiberMemoryGuard memory(publish_deadline);
      if(!memory.owns_lock()) return terminal("BOOT_DLSYM_MEMORY_TIMEOUT");
      if(!M::CheckImmutableCodeRange(stub_guest,kStubPageSize,publish_deadline)) {
       return terminal(std::chrono::steady_clock::now()>=publish_deadline ? "BOOT_DLSYM_MEMORY_TIMEOUT" : "BOOT_DLSYM_STUB_PROTECTION");
      }
      if(!readback_stub_page(stub_guest,stub)) return terminal("BOOT_DLSYM_STUB_READBACK");
      uint64_t out_host=0;
      if(const char* error=prepare_output(publish_deadline,&out_host)) return terminal(error);
      if(std::chrono::steady_clock::now()>=publish_deadline) return terminal("BOOT_DLSYM_PUBLISH_TIMEOUT");
      PublishMappingGeneration(vm_before);
      principal_guest->scripting_get_mem_target=api6;
      principal_guest->scripting_get_mem_guest.store(stub_guest,std::memory_order_release);
      if(std::chrono::steady_clock::now()>=publish_deadline) return terminal("BOOT_DLSYM_PUBLISH_TIMEOUT");
      if(!write_output(out_host,stub_guest)) return terminal("KERNEL_DIRECTORY_OUTPUT_COPY");
     }
    } catch(...) { return terminal("BOOT_DLSYM_STUB_EXCEPTION"); }
   }
   SetSysvResult(&call,OK);
   return nullptr;
  }
  if(handle==0) {
   std::unique_lock registry(child_registry_mutex,std::defer_lock);
   if(!registry.try_lock_until(acquire_deadline) || std::chrono::steady_clock::now()>=acquire_deadline) return "RENDEZVOUS_REGISTRY_TIMEOUT";
   M::FiberMemoryGuard memory(acquire_deadline);
   if(!memory.owns_lock()) return "BOOT_DLSYM_MEMORY_TIMEOUT";
   uint64_t out_host=0;
   if(const char* error=prepare_output(acquire_deadline,&out_host)) return error;
   if(std::chrono::steady_clock::now()>=acquire_deadline) return "BOOT_MODULE_EPOCH_ACQUIRE_TIMEOUT";
   if(!write_output(out_host,address)) return "KERNEL_DIRECTORY_OUTPUT_COPY";
  } else if(const char* error=output(c,address)) return error;
  break;
 }
 case RuntimeService::Mkdir: {
  if(g->active_fiber_guest || Libs::Fiber::HasActiveContext()) return "MKDIR_FIBER";
  std::array<char,256> path{};
  size_t i=0;
  bool terminated=false;
  bool save=false;
  const auto refuse=[&](const char* reason) {
   Trace("KERNEL_MKDIR_REFUSED reason=%s path=%.*s path_guest=%llx complete=%u",reason,int(i),path.data(),(unsigned long long)a,unsigned(terminated));
   return reason;
  };
  if(a) {
   for(;i<path.size();++i) {
    if(!Common::GuestMemory::Valid(a,i+1) || !read(a+i,&path[i],1)) return refuse("BOOT_MKDIR_PATH");
    if(!path[i]) { terminated=true; break; }
   }
   if(!terminated) result=KERNEL_ERROR_ENAMETOOLONG;
   else {
    const std::string owned(path.data(),i);
    save=FileSystem::IsSaveDataPath(owned);
    EpochBlockGuest epoch;
    if(save) {
     epoch.ReleaseNativeWait();
     if(!epoch.Released()) return refuse("KERNEL_MKDIR_EPOCH");
     if(EventFlagStopping()) return refuse("KERNEL_MKDIR_ABORTED");
    }
    const auto created=FileSystem::MkdirGuest(owned);
    if(save) epoch.Reacquire();
    if(created.refusal) return refuse(created.refusal);
    if(!created.SaveRootCurrent()) return refuse("KERNEL_SAVE_ROOT_RETIRED");
    if(save && EventFlagStopping()) return refuse("KERNEL_MKDIR_ABORTED");
    result=created.result;
   }
  } else result=KERNEL_ERROR_EINVAL;
  int error=0;
  if(import.dbg_name=="mkdir" && (!save || result<0)) {
   uint64_t error_host=0;
   if(const char* reason=ErrnoStorage(&error_host)) return refuse(reason);
   error=KernelToPosix(result);
   if(GuestMachWrite(error_host,reinterpret_cast<vm_offset_t>(&error),sizeof(error),RetainedOutput::Errno)!=KERN_SUCCESS) return refuse("BOOT_MKDIR_ERRNO_COPY");
   result=-1;
  }
  break;
 }
 case RuntimeService::Getenv: {
  if(g->active_fiber_guest || Libs::Fiber::HasActiveContext() || !g->options.alloc_guest || !g->options.free_guest) return "GUEST_GETENV_CONTEXT";
  std::array<char,4096> name{};
  if(a) {
   size_t i=0;
   for(;i<name.size();++i) {
    if(!Common::GuestMemory::Valid(a,i+1) || !read(a+i,&name[i],1)) return "BOOT_MODULE_INIT_GETENV_INPUT";
    if(!name[i]) break;
   }
   if(i==name.size()) return "BOOT_MODULE_INIT_GETENV_INPUT_LIMIT";
  }
  const auto snapshot=Libs::LibC::SnapshotGuestEnvironmentVariable(a ? name.data() : nullptr);
  if(!snapshot) {
   SetSysvResult(&call,uint64_t{0});
   return nullptr;
  }
  const auto* value=snapshot->c_str();
  constexpr uint64_t capacity=0x4000;
  const auto length=snapshot->size();
  if(length>=capacity) return "BOOT_MODULE_INIT_GETENV_CAPACITY";
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
  auto* const owner=principal_guest;
  if(!owner) return "GUEST_GETENV_OWNER";
  const std::string_view current(value,length);
  const auto previous=owner->boot_env_values.find(name.data());
  if(previous!=owner->boot_env_values.end() && previous->second.value==current) {
   std::string observed(length+1,'\0');
   if(!read(previous->second.guest,observed.data(),observed.size()) ||
      std::memcmp(observed.data(),value,observed.size())!=0) return "BOOT_MODULE_INIT_GETENV_PROJECTION_CHANGED";
   SetSysvResult(&call,previous->second.guest);
   return nullptr;
  }
  // shortcut: retain old projections in one process-lifetime page, extend if a caller exhausts it.
  assert(owner->boot_env_used<=capacity);
  const auto size=length+1;
  if(size>capacity-owner->boot_env_used) return "BOOT_MODULE_INIT_GETENV_CAPACITY";
  if(!owner->boot_env_mapping) {
   const auto before=M::VmGeneration();
   owner->boot_env_mapping=owner->options.alloc_guest(capacity);
   PublishMappingGeneration(before);
   if(!owner->boot_env_mapping) return "BOOT_MODULE_INIT_GETENV_ALLOCATION";
  }
  const auto guest=owner->boot_env_mapping+owner->boot_env_used;
  const M::FiberProtectedRange return_cell{rsp,8,"hle_return_cell"};
  uint64_t host=0;
  // This is a write to the owned projection, which the general output inventory protects.
  if(!HlePointerForOutput(guest,size,true,&host,RetainedOutput::Environment) || M::CheckFiberRanges(guest,size,&return_cell,1) ||
     !M::CpuDestination(guest,host,size)) return "BOOT_MODULE_INIT_GETENV_DESTINATION";
  if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(value),size,RetainedOutput::Environment)!=KERN_SUCCESS) return "BOOT_MODULE_INIT_GETENV_COPY";
  owner->boot_env_values.insert_or_assign(name.data(),State::BootEnvValue{std::string(current),guest});
  owner->boot_env_used+=size;
  SetSysvResult(&call,guest);
  return nullptr;
 }
 case RuntimeService::Setenv: {
  if(g->active_fiber_guest || Libs::Fiber::HasActiveContext() || !import.adapter || !import.host_function) return "BOOT_SETENV_CONTEXT";
  SysvCall native=call;
  native.memory_base=0; native.guest_args=false;
  std::array<std::array<char,4096>,2> text{};
  for(size_t arg=0;arg<text.size();++arg) {
   const auto guest=call.gp[arg];
   if(!guest) continue;
   size_t i=0;
   for(;i<text[arg].size();++i) {
    if(!Common::GuestMemory::Valid(guest,i+1) || !read(guest+i,&text[arg][i],1)) return "BOOT_SETENV_INPUT";
    if(!text[arg][i]) break;
   }
   if(i==text[arg].size()) return "BOOT_SETENV_INPUT_LIMIT";
   native.gp[arg]=reinterpret_cast<uint64_t>(text[arg].data());
  }
  uint64_t error_host=0;
  if(const char* error=ErrnoStorage(&error_host)) return error;
  struct RestoreErrno { int* cell=Libs::Posix::GetErrorAddr(); int saved=*cell; ~RestoreErrno() { *cell=saved; } } host_errno;
  HleAdapterCall(import,&native);
  if(native.unsupported) return "BOOT_SETENV_ADAPTER";
  result=int32_t(native.rax);
  if(result && GuestMachWrite(error_host,reinterpret_cast<vm_offset_t>(host_errno.cell),4,RetainedOutput::Errno)!=KERN_SUCCESS) return "BOOT_SETENV_ERRNO_COPY";
  break;
 }
 case RuntimeService::UserSetting:
 case RuntimeService::PadInfo:
 case RuntimeService::Uuid:
 case RuntimeService::ScalarSetting:
 case RuntimeService::OutputSupport:
 case RuntimeService::OutputConfigure:
 case RuntimeService::EqContext:
 case RuntimeService::AppSpace:
 case RuntimeService::AppTempMount: {
  if(!import.adapter || !import.host_function) return "BOOT_SERVICE_BINDING";
  SysvCall native=call;
  native.memory_base=0; native.guest_args=false;
  alignas(uint64_t) unsigned char local[128]{};
  alignas(uint64_t) unsigned char input[64]{};
  uint64_t out=0, size=0, alignment=1;
  switch(route) {
  case RuntimeService::UserSetting: out=b; size=4; alignment=4; break;
  case RuntimeService::PadInfo: out=b; size=20; alignment=4; break;
  case RuntimeService::AppTempMount: out=b; size=16; break;
  case RuntimeService::Uuid: out=a; size=16; alignment=4; break;
  case RuntimeService::OutputSupport:
  case RuntimeService::OutputConfigure:
   result=Libs::VideoOut::ValidateOutputConfigHeader(int32_t(a),reinterpret_cast<const void*>(d),call.gp[4]);
   if(result!=OK) break;
   if(c && !read(c,input,sizeof(input))) return "BOOT_VIDEO_OPTIONS_INPUT";
   if(c) native.gp[2]=reinterpret_cast<uint64_t>(input);
   break;
  case RuntimeService::EqContext:
   static_assert(sizeof(EventQueue::KernelEvent)==32);
   if(!read(a,input,sizeof(EventQueue::KernelEvent))) return "BOOT_AGC_EVENT_INPUT";
   native.gp[0]=reinterpret_cast<uint64_t>(input);
   break;
  case RuntimeService::AppSpace:
   if(a && b && !read(a,input,16)) return "BOOT_APP_SPACE_MOUNT_INPUT";
   if(a && b) native.gp[0]=reinterpret_cast<uint64_t>(input);
   out=b; size=8; alignment=8;
   break;
  default: break;
  }
  if(result!=OK) break;
  if(out) native.gp[route==RuntimeService::Uuid ? 0 : 1]=reinterpret_cast<uint64_t>(local);
  if(out && route==RuntimeService::Uuid) {
   std::lock_guard registry(child_registry_mutex);
   M::FiberMemoryGuard memory;
   uint64_t host=0;
   if(const char* error=ValidateDirectoryOutput(out,rsp,size,alignment,&host)) return error;
  }
  HleAdapterCall(import,&native);
  if(native.unsupported) return "BOOT_SERVICE_ADAPTER";
  if(out && int32_t(native.rax)==OK) if(const char* error=CopyDirectoryOutput(out,rsp,local,size,alignment)) return error;
  call.rax=native.rax;
  return nullptr;
 }
 case RuntimeService::OperationMode: {
  int mode=0, submode=0;
  if(!import.adapter || !import.host_function) return "BOOT_OPERATION_MODE_BINDING";
  SysvCall native=call;
  native.memory_base=0; native.guest_args=false;
  native.gp[0]=reinterpret_cast<uint64_t>(&mode);
  native.gp[1]=reinterpret_cast<uint64_t>(&submode);
  HleAdapterCall(import,&native);
  if(native.unsupported) return "BOOT_OPERATION_MODE_ADAPTER";
  result=int32_t(native.rax);
  if(result==OK) {
   if(!a || !b) return "BOOT_OPERATION_MODE_OUTPUT";
   if(const char* error=pair_output(a,mode,b,submode)) return error;
  }
  break;
 }
 }
 SetSysvResult(&call,result);
 return nullptr;
}
#endif

#include "guestFiberRun.inc.h"

// GPU fault slice, fixture only (GpuFaultSliceForTest): a guest JIT store on a watched page goes through the store bridge
// alone, and its service is the native resolver HandleGpuFault, one call per fault. No lease, E, G, scope retry or other
// service. Counters and times are global: the fixture arms it around one store on its own guest thread.
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
struct GpuFaultSlice {
 static constexpr uint64_t Budget=4; // faults served per arming; the next one replays without progress
 std::atomic<bool> on {false};
 std::atomic<uint64_t> entries {0},returns {0},served {0},replays {0};
 std::atomic<uint64_t> resolver_ns[Budget],signal_to_replay_ns[Budget];
};
GpuFaultSlice gpu_fault_slice_guest;
bool GpuFaultSliceOn() noexcept { return gpu_fault_slice_guest.on.load(std::memory_order_relaxed); }
uint64_t GpuFaultSliceNowNs() noexcept {
 timespec now {};
 return clock_gettime(CLOCK_MONOTONIC,&now)==0 ? uint64_t(now.tv_sec)*1000000000ull+uint64_t(now.tv_nsec) : 0;
}
// Async-signal-safe. Every exit taken while the slice is armed first reports how far the resolver got.
void GpuFaultSliceTerminal(int fd,const char* cause) noexcept {
 // KYTY_FEX_FIXTURE_ALIAS_READ: every handler exit taken under the selection reports the alias read counters first.
 if(Common::GuestMemory::AliasReadFixture()) {
  namespace M=Libs::LibKernel::Memory; using R=M::AliasReadRefusal;
  SafeLine().Str("ALIAS_READ_TERMINAL cause=").Str(cause).Emit(fd);
  SafeLine().Str("ALIAS_READ_COUNTERS alias_refuse=private:").Dec(M::AliasReadRefusalCount(R::Private)).Str(",mixed:").Dec(M::AliasReadRefusalCount(R::Mixed)).Str(",lost:").Dec(M::AliasReadRefusalCount(R::Lost))
      .Str(" seed_gpu_dirty=").Dec(M::AliasReadRefusalCount(R::SeedGpuDirty)).Str(" raw_read_gpu_dirty=").Dec(M::AliasReadRefusalCount(R::RawReadGpuDirty)).Str(" replay_stuck=").Dec(M::AliasReadRefusalCount(R::ReplayStuck))
      .Str(" publish_lost=").Dec(M::AliasReadRefusalCount(R::PublishLost)).Emit(fd);
  return;
 }
 if(!GpuFaultSliceOn()) return;
 auto& s=gpu_fault_slice_guest;
 SafeLine().Str("FEX_GPU_FAULT_SLICE_TERMINAL cause=").Str(cause).Str(" entries=").Hex(s.entries.load()).Str(" returns=").Hex(s.returns.load())
     .Str(" served=").Hex(s.served.load()).Str(" replays=").Hex(s.replays.load()).Emit(fd);
}
#else
constexpr bool GpuFaultSliceOn() noexcept { return false; }
inline void GpuFaultSliceTerminal(int,const char*) noexcept {}
#endif

#if defined(KYTY_FEX_GUEST)
// Replay of a JIT store refused only by a persistent CPU write watch (no scope ticket). The fault handler saves the
// interrupted Darwin context and Frame->State and enters this thread's FEX pause stub (spill SRA, SleepThread, hlt #0).
// SleepThread serves the page outside the signal; the HLT restores the saved context, so the faulting store runs once.
// A write-protect-only store still uses the fixture service. No-access GPU pages use the CP.
enum class WatchAccess : uint8_t { Store, Load, GpuStore };
struct WatchStoreBridge {
 bool armed,served;
 WatchAccess access;
 int signal;
 const char* refusal;
 const State* state;
 FEXCore::Core::CpuStateFrame* frame;
 uint64_t guest_far,stub_sp;
#if defined(KYTY_FEX_TEST_HOOKS)
 uint64_t slice_signal_ns; // GPU fault slice: when the handler entered the bridge
#endif
 __darwin_mcontext64 context;
 alignas(16) unsigned char guest[sizeof(FEXCore::Core::CPUState)];
};
static_assert(std::is_trivially_default_constructible_v<WatchStoreBridge>); // no lazy TLV initializer in the handler
thread_local WatchStoreBridge watch_store;
bool DeliverPendingExceptionAtHleExit(FEXCore::Core::CPUState& s,uint64_t return_rip,bool defer_umtx_eintr);
bool (*watch_store_service)(uint64_t guest_address)=nullptr;
// Load variant: a JIT load from a NoAccess (GPU-dirty) page. The service waits for the readback outside E.
bool (*watch_load_service)(uint64_t guest_address)=nullptr;
#if defined(KYTY_FEX_TEST_HOOKS)
thread_local uint64_t watch_live_writer_address=0;
#endif
std::atomic<uint64_t> watch_store_replays {0};
const char* ServeGpuWatch(const WatchStoreBridge& b);
#if defined(KYTY_FEX_TEST_HOOKS)
// GPU fault slice service, outside the signal, after ServeWatchStore's thread checks. A true result replays the store
// even on a page that stays protected, as Rosetta retries after HandleFault: the next fault is served the same way.
const char* ServeGpuFaultSlice(const WatchStoreBridge& b) {
 auto& s=gpu_fault_slice_guest;
 if(b.access==WatchAccess::Load) return "slice_load";
 const auto fault=s.entries.load(std::memory_order_relaxed);
 if(fault>=GpuFaultSlice::Budget) return "slice_no_progress";
 // Before the call: a resolver that exits or never returns still leaves its entry in the trace.
 SafeLine().Str("FEX_GPU_FAULT_SLICE_ENTER guest_far=").Hex(b.guest_far).Str(" fault=").Hex(fault)
     .Str(b.access==WatchAccess::GpuStore ? " page=no_access" : " page=write_watch").Emit(g->options.trace_fd);
 s.entries.fetch_add(1,std::memory_order_relaxed);
 const auto start=GpuFaultSliceNowNs();
 const bool served=Libs::LibKernel::Memory::HandleGpuFault(Libs::Graphics::PageFaultAccess::Write,b.guest_far);
 s.resolver_ns[fault].store(GpuFaultSliceNowNs()-start,std::memory_order_relaxed);
 s.returns.fetch_add(1,std::memory_order_relaxed);
 if(!served) return "slice_resolver";
 s.served.fetch_add(1,std::memory_order_relaxed);
 return nullptr;
}
#endif
// Signal-safe, once before the FEX_FAULT exit: the thread state that refused a JIT access to a watched page.
void WatchThreadState(int fd,const char* site) noexcept {
 SafeLine().Str("FEX_WATCH_THREAD_STATE site=").Str(site).Str(" tid=").Hex(PthreadCurrentToken()).Str(" call_depth=").Hex(g->call_depth).Str(" epoch_depth=").Hex(epoch_depth_guest)
     .Str(" released=").Hex(epoch_released_guest).Str(" exclusive=").Hex(epoch_exclusive_guest).Str(" ranks=").Hex(lock_ranks).Str(" memory=").Hex(memory_depth)
     .Str(" import=").Hex(g_current_import.load()!=nullptr).Emit(fd);
}
// A nested guest callback keeps its HLE parent's dispatch depth with E released (RendezvousRun::EnterGuest, or
// AvPlayerDetachedEpoch): it holds what top-level guest code holds. The service runs as top-level guest code, so its
// dispatches take and release E themselves; the parent's depth and attribution come back, E still released.
struct GuestCallbackServiceEpoch {
 const unsigned depth=epoch_depth_guest;
 const bool released=epoch_released_guest;
 const uint64_t hle=call_hle_guest;
 const char* const name=call_name;
 GuestCallbackServiceEpoch() { epoch_depth_guest=0; epoch_released_guest=false; }
 ~GuestCallbackServiceEpoch() { epoch_depth_guest=depth; epoch_released_guest=released; call_hle_guest=hle; call_name=name; }
 GuestCallbackServiceEpoch(const GuestCallbackServiceEpoch&)=delete;
 GuestCallbackServiceEpoch& operator=(const GuestCallbackServiceEpoch&)=delete;
};
// guest_identity: the tracker's service of a JIT access, outside the signal. Parked with E released as a blocking HLE
// (ServeGpuWatch), so a rendezvous claims this thread's ack instead of timing out while the service waits for the GPU
// thread; E is taken again (after any rendezvous) before the replay. A service that leaves the page without the access's
// rights for 10 s at one (pc, page) is refused by name, as in the fault handler (GpuFaultStalled).
const char* ServeIdentityGpuFault(const WatchStoreBridge& b) {
 const bool write=b.access!=WatchAccess::Load;
 { EpochDispatch epoch(false,g->hle_calls); RendezvousPhaseSet(RendezvousPhase::Parked); EpochUnlockShared(); epoch_released_guest=true; }
 const bool served=IdentityGpuServe(b.guest_far,write);
 const bool progress=served && KeyWatchHostWritable(b.guest_far,write ? VM_PROT_READ|VM_PROT_WRITE : VM_PROT_READ);
 if(progress) g_gpu_fault_stalls=0;
 const bool stalled=served && !progress && GpuFaultStalled(b.context.__ss.__pc,b.guest_far&~uint64_t(0x3fff),write,g->options.trace_fd,10'000'000'000ull); // sleeps parked
 { EpochDispatch epoch(false,g->hle_calls); } // back to Guest
 return !served ? "unserved" : stalled ? "gpu_fault_no_progress" : nullptr;
}
const char* ServeWatchStore(const WatchStoreBridge& b) {
 stack_t altstack {};
 if(sigaltstack(nullptr,&altstack)!=0 || (altstack.ss_flags&SS_ONSTACK) || g_in_fault) return "signal_context";
 // Any call depth: E must be released by this thread, with no ranked lock or memory guard held.
 if(g_current_import.load() || !g->running || (epoch_depth_guest && !epoch_released_guest) || epoch_exclusive_guest || EpochHeldBySelf() || lock_ranks || memory_depth) {
  WatchThreadState(g->options.trace_fd,"bridge");
  return "thread_state";
 }
#if defined(KYTY_FEX_GUEST)
 if(g->active_fiber_guest || Libs::Fiber::HasActiveContext()) return "fiber";
#endif
 const GuestCallbackServiceEpoch callback_epoch;
#if defined(KYTY_FEX_TEST_HOOKS)
 if(GpuFaultSliceOn()) return ServeGpuFaultSlice(b); // no ServeGpuWatch and no fixture service
#endif
 if(Common::GuestMemory::guest_identity) return ServeIdentityGpuFault(b);
 if(b.access!=WatchAccess::Store) return ServeGpuWatch(b);
 if(!watch_store_service) return "no_watch_proof";
 // E first and alone: the dispatch hold parks this thread for a rendezvous and returns it to Guest on exit.
 EpochDispatch epoch(false,g->hle_calls);
 void* first=nullptr; void* last=nullptr; int protection=0;
 if(Libs::LibKernel::Memory::KernelQueryMemoryProtection(reinterpret_cast<void*>(b.guest_far),&first,&last,&protection)!=0 || !(protection&2)) return "not_cpu_writable";
 if(!watch_store_service(b.guest_far)) return "service";
 // One replay only: the host page must already accept the store.
 uint64_t host=0;
 if(!MemoryInterval(b.guest_far,1,true,&host,false)) return "still_protected";
 return nullptr;
}
// Same thread checks as the store. The page lease is taken and revalidated under E; the readback wait holds no E, G or
// renderer lock, and this thread is parked for rendezvous meanwhile (it takes E again before any guest effect).
const char* ServeGpuWatch(const WatchStoreBridge& b) {
#if defined(KYTY_FEX_GUEST)
 Libs::LibKernel::Memory::CpuGpuWatch watch; // the lease drops after E
 const bool write=b.access!=WatchAccess::Load;
 // The guest rights of the page (PROT_CPU_READ=1, PROT_CPU_WRITE=2), under E as in ServeWatchStore.
 {
  EpochDispatch epoch(false,g->hle_calls);
  bool busy=false;
  if(!Libs::LibKernel::Memory::PrepareCpuGpuWatch(b.guest_far,write,watch,&busy)) return "not_single_direct_view";
  // As a blocking HLE: parked before E is released, so a rendezvous never waits for this host frame.
  RendezvousPhaseSet(RendezvousPhase::Parked); EpochUnlockShared(); epoch_released_guest=true;
 }
 if(epoch_depth_guest || epoch_exclusive_guest || EpochHeldBySelf() || lock_ranks || memory_depth) return "thread_state";
 const auto test_service=write ? nullptr : watch_load_service;
 const bool served=test_service ? test_service(b.guest_far) : Libs::LibKernel::Memory::ServeCpuGpuWatch(watch);
 EpochDispatch epoch(false,g->hle_calls);
 if(!served && test_service) return "service";
 bool busy=false;
 const bool valid=Libs::LibKernel::Memory::RevalidateCpuGpuWatch(watch,&busy);
 // A publication can retire while the service is queued. Check the pinned view either way.
 uint64_t host=0;
 return !valid ? "revalidate" : !MemoryInterval(b.guest_far,1,write,&host,false) ? (served ? "still_protected" : "service") : nullptr;
#else
 (void)b; return "no_watch_proof";
#endif
}
#endif


#if defined(KYTY_HLE_LEAF_FALLBACKS)
// Whether this entry may be served before E (the thread model, threadModel.inc.h). Reads only this thread's State and thread_locals, atomics
// and the import's own fields; no lock, no allocation, no guest memory. Every refusal leaves the call to the full path.
bool HleLeafAdmit(const Import& import) {
 auto* p=rendezvous_current;
 if(!p || p->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Guest)) return false;
 // A rendezvous signal acks only in JIT code: a requested thread takes the full path, whose E take parks it at once.
 if(const auto request=p->request.load(std::memory_order_acquire); request && !(request & kRendezvousClaim)) return false;
 if(p->pending_exception_mask.load(std::memory_order_acquire)!=0) return false; // delivered only at a full-path exit
 if(epoch_depth_guest || epoch_exclusive_guest || epoch_released_guest || boot_callback_frame || agc_growth_outer_rsp) return false;
 if(g->active_fiber_guest || Libs::Fiber::HasActiveContext() || (av_player_probe && av_player_probe->callback)) return false;
 if(retained_init_set.load(std::memory_order_acquire)) return false;
 // calls==0: the first call of this State records first_calls (allocation) and runs the bodies' lazy statics.
 return import.kind==ImportKind::Hle && import.calls!=0 && g->result_policy==nullptr && g->options.compact_hle_trace && g->hle_calls!=UINT64_MAX &&
        !g->tables_dirty && !g->exit_requested && g->stop_reason.empty();
}
#endif
#include "threadModel.inc.h"


class Hle final: public FEXCore::HLE::SyscallHandler {
public:
 void PreCompile() override {
  if(prechild_load_active) { std::fputs("PRECHILD_COMPILE_REENTRY\n",stderr); std::_Exit(76); }
  prechild_history.store(true,std::memory_order_release);
 }
 void SleepThread(FEXCore::Context::Context*,FEXCore::Core::CpuStateFrame* frame) override {
#if defined(KYTY_FEX_GUEST)
  auto& b=watch_store;
  // The pause stub probe also lands here on a scratch frame: only this thread's armed frame is served.
  if(!b.armed || b.served || b.refusal || b.state!=g || b.frame!=frame) return;
  WriteFpcr(native_fpcr); // host code; the HLT restores the guest FPCR with the saved context
  b.refusal=ServeWatchStore(b);
  b.served=!b.refusal;
  using Served=Libs::Graphics::PerfStats::Counter;
  if(b.served) Libs::Graphics::PerfStats::Add(b.access==WatchAccess::Load ? Served::WatchServedLoad : b.access==WatchAccess::GpuStore ? Served::WatchServedGpuStore : Served::WatchServedStore,1);
#endif
 }
	void HandleSyscall(FEXCore::Core::CpuStateFrame* frame) override {
		auto&          s   = frame->State;
		const uint64_t rip = s.rip;
  [[maybe_unused]] const auto hle_t0=std::chrono::steady_clock::now(); // diagnostic: UnwindInfo host time from HLE entry
  // diagnostic: declared first, destroyed last: an UnwindInfo dispatch adds its tail (measured end to HLE exit) on the way out.
  struct UnwindExitStamp {
   std::chrono::steady_clock::time_point measured{};
   void Measured(std::chrono::steady_clock::time_point entry) { measured=std::chrono::steady_clock::now(); UnwindCallMeasured(entry,measured); }
   ~UnwindExitStamp() {
    if(measured==std::chrono::steady_clock::time_point{}) return;
    g_unwind_exit_at=std::chrono::steady_clock::now();
    g_unwind_tail_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(g_unwind_exit_at-measured).count()),std::memory_order_relaxed);
   }
  } unwind_exit;
  HostFpcrScope host_fpcr(s.mxcsr); // a fiber transfer may change mxcsr; the guest FPCR is rebuilt from it on return
#if defined(KYTY_FEX_GUEST)
  if(agc_growth_outer_rsp && s.gregs[REG_RSP]>=agc_growth_outer_rsp) return Stop(s,"AGC_GUEST_GROW_RETURN_STACK");
#endif
#if defined(KYTY_FEX_GUEST)
  struct HleExitExceptionGuard {
   FEXCore::Core::CPUState& state;
   bool ready=false;
   uint64_t return_rip=0;
   bool defer_umtx_eintr=false;
   ~HleExitExceptionGuard() {
    if(ready && !DeliverPendingExceptionAtHleExit(state,return_rip,defer_umtx_eintr) && defer_umtx_eintr)
     Stop(state,"UMTX_INTERRUPT_DELIVERY_REFUSED");
   }
  } hle_exit_exception{s};
#endif
#if defined(KYTY_FEX_GUEST)
  if(boot_callback_frame && rip==g->done+10) {
   const bool module=boot_callback_frame->module_init;
   const char* reason=module ? "BOOT_MODULE_INIT_FIBER_TRANSFER" : "BOOT_ONCE_FIBER_TRANSFER";
   Trace("%s_NESTED_STOP fn=<fiber-transfer> nid=<none> hle=%llu reason=%s",module ? "BOOT_MODULE_INIT" : "BOOT_ONCE",(unsigned long long)(g->hle_calls+1),reason);
   return Stop(s,reason);
  }
#endif
#if defined(KYTY_FEX_GUEST)
  if(rip==g->done+10) { if(const char* error=FiberTransfer(s,nullptr)) Stop(s,error); return; }
#endif
  const auto* tables=ReadStateTables();
		if (!tables || rip < g->thunk_page + ThunkSlot || (rip - g->thunk_page) % ThunkSlot != ThunkSyscall ||
		    (rip - g->thunk_page) / ThunkSlot > tables->imports.size()) {
#if defined(KYTY_FEX_GUEST)
   if(boot_callback_frame) {
    const bool module=boot_callback_frame->module_init;
    const char* reason=module ? "BOOT_MODULE_INIT_UNREGISTERED_SYSCALL" : "BOOT_ONCE_UNREGISTERED_SYSCALL";
    Trace("%s_NESTED_STOP fn=<unresolved> nid=<none> hle=%llu reason=%s",module ? "BOOT_MODULE_INIT" : "BOOT_ONCE",(unsigned long long)(g->hle_calls+1),reason);
    if(module) {
     Trace("STOP syscall outside a registered HLE thunk at %s",Where(rip).c_str());
     return Stop(s,reason);
    }
   }
#endif
			Trace("STOP syscall outside a registered HLE thunk at %s", Where(rip).c_str());
			return Stop(s, "syscall outside a registered HLE thunk");
		}
		const size_t   index  = (rip - g->thunk_page) / ThunkSlot - 1;
		auto&          import = *tables->imports[index];
#if defined(KYTY_HLE_LEAF_FALLBACKS)
  // Thread model: a guest thread primitive that never sleeps, served before E like a leaf (threadModel.inc.h).
  if(import.thread_model_kind && ThreadModelServe(import,s)) {
   ++g->hle_calls; ++import.calls; ++g->completed_hle_calls;
   s.rip=rip+2; // the thunk's own ret, as below
   return;
  }
#endif
#if defined(KYTY_FEX_GUEST)
  if(agc_growth_outer_rsp && (import.dbg_name=="LibKernel::PthreadExit" || import.dbg_name=="Posix::pthread_exit")) return Stop(s,"AGC_GUEST_GROW_THREAD_EXIT");
#endif
#if defined(KYTY_FEX_GUEST)
  struct ActiveHleTraceScope {
   RendezvousParticipant* p=rendezvous_current;
   const char* prev_name=nullptr;
   uint64_t prev_seq=0;
   ActiveHleTraceScope(const char* name,uint64_t seq) {
    if(p) {
     prev_name=p->active_hle_name.load(std::memory_order_relaxed);
     prev_seq=p->active_hle_seq.load(std::memory_order_relaxed);
     p->active_hle_seq.store(seq,std::memory_order_relaxed);
     p->active_hle_name.store(name,std::memory_order_release);
    }
   }
   ~ActiveHleTraceScope() {
    if(p) {
     p->active_hle_name.store(prev_name,std::memory_order_release);
     p->active_hle_seq.store(prev_seq,std::memory_order_relaxed);
    }
   }
  } active_hle_trace_scope(import.dbg_name.c_str(),g->hle_calls+1);
#endif
#if defined(KYTY_FEX_GUEST)
  enum class CallbackLock { None, Mutex, Read, Write };
  auto nonblocking_lock=CallbackLock::None;
  struct NestedOnceHle {
   BootCallbackFrame* frame=boot_callback_frame;
   ~NestedOnceHle() { if(frame) { frame->import=nullptr; frame->output_refused=false; } }
  } nested_once;
  if(auto* once=nested_once.frame) {
   once->import=&import;
   once->hle=g->hle_calls+1;
   once->output_refused=false;
   if(import.dbg_name=="LibC::std_execute_once") return Stop(s,once->module_init ? "BOOT_MODULE_INIT_NESTED_DEPTH" : "BOOT_ONCE_NESTED_DEPTH");
   const auto rsp=s.gregs[REG_RSP];
   if(BootCallbackOutputRefused(rsp,8)) return Stop(s,once->module_init ? "BOOT_MODULE_INIT_PROTECTED_OUTPUT" : "BOOT_ONCE_PROTECTED_OUTPUT");
   const auto contract=DescribeHle(import.dbg_name,import.signature,import.name);
   if(!contract.admitted) return Stop(s,std::string("catalogue refusal: ")+import.dbg_name+": "+contract.translation);
   const auto kernel=[&](std::string_view fn,std::string_view prefix) {
    return import.dbg_name==fn && import.name.starts_with(prefix) && std::string_view(import.name).substr(prefix.size())=="[libkernel_v1][libkernel_v1.1][Func]";
   };
   const auto posix=[&](std::string_view fn,std::string_view prefix) {
    return import.dbg_name==fn && import.name.starts_with(prefix) &&
           (std::string_view(import.name).substr(prefix.size())=="[Posix_v1][libkernel_v1.1][Func]" || std::string_view(import.name).substr(prefix.size())=="[libkernel_v1][libkernel_v1.1][Func]");
   };
   if(kernel("LibKernel::PthreadMutexLock","9UK1vLZQft4") || posix("Posix::pthread_mutex_lock","7H0iTOciTLo")) nonblocking_lock=CallbackLock::Mutex;
   if(once->module_init) {
    if(kernel("LibKernel::PthreadRwlockRdlock","Ox9i0c7L5w0") || posix("Posix::pthread_rwlock_rdlock","iGjsr1WAtI0")) nonblocking_lock=CallbackLock::Read;
    if(kernel("LibKernel::PthreadRwlockWrlock","mqdNorrB+gI") || posix("Posix::pthread_rwlock_wrlock","sIlRvQqsN2Y")) nonblocking_lock=CallbackLock::Write;
    if(import.dbg_name=="Fiber::FiberRun" || import.dbg_name=="Fiber::FiberSwitch" || import.dbg_name=="Fiber::FiberReturnToThread") return Stop(s,"BOOT_MODULE_INIT_FIBER_TRANSFER");
    // All other imports use the ordinary nested multi-child dispatch and the shared output checks.
   } else {
    const bool pthread_setup=nonblocking_lock!=CallbackLock::None ||
     kernel("LibKernel::PthreadMutexUnlock","tn3VlD0hG60") ||
     kernel("LibKernel::PthreadMutexTrylock","upoVrzMHFeE") ||
     posix("Posix::pthread_mutex_unlock","2Z+PpY6CaJg") ||
     kernel("LibKernel::PthreadMutexattrInit","F8bUHwAG284") ||
     kernel("LibKernel::PthreadMutexattrSettype","iMp8QpE+XO4") ||
     kernel("LibKernel::PthreadMutexattrSetprotocol","1FGvU0i9saQ") ||
     kernel("LibKernel::PthreadMutexInit","cmo1RIYva9o") ||
     kernel("LibKernel::PthreadMutexattrDestroy","smWEktiyyG0") ||
     kernel("LibKernel::PthreadCondInit","2Tb92quprl0") ||
     kernel("LibKernel::PthreadCondattrInit","m5-2bsNfv7s") ||
     kernel("LibKernel::PthreadCondattrDestroy","waPcxYiR3WA") ||
     kernel("LibKernel::PthreadRwlockInit","6ULAa0fq4jA") ||
     kernel("LibKernel::PthreadRwlockattrInit","yOfGg-I1ZII") ||
     kernel("LibKernel::PthreadRwlockattrInit","xFebsA4YsFI") ||
     kernel("LibKernel::PthreadRwlockattrSettype","h-OifiouBd8");
    const bool deferred=(import.dbg_name=="LibC::cxa_atexit" && import.name=="tsvEmnenz48[libc_v1][libc_v1.1][Func]") ||
                        (import.dbg_name=="LibC::atexit" && import.name=="8G2LB+A3rzg[libc_v1][libc_v1.1][Func]");
    if(!pthread_setup && !deferred) return Stop(s,"BOOT_ONCE_NESTED_OUTPUT_UNQUALIFIED");
    if(pthread_setup && BootCallbackOutputRefused(s.gregs[REG_RDI],8)) return Stop(s,"BOOT_ONCE_PROTECTED_OUTPUT");
   }
  }
#endif
#if defined(KYTY_FEX_GUEST)
  if(av_player_probe && av_player_probe->callback) {
   const bool mutex=import.name=="9UK1vLZQft4[libkernel_v1][libkernel_v1.1][Func]";
   const bool apr=av_player_probe->file_callback && import.name=="rqwFKI4PAiM[libkernel_v1][libkernel_v1.1][Func]";
   if((BlockingHle(import.dbg_name) && !mutex && !apr) ||
      import.dbg_name=="LibKernel::PthreadCreate" || import.dbg_name=="Posix::pthread_create" ||
      import.dbg_name=="Sysmodule::SysmoduleLoadModule" || import.dbg_name.starts_with("Fiber::")) return Stop(s,"AV_PLAYER_CALLBACK_HLE");
  }
#endif
  // Declared before loader guards: an unreportable refusal exits only after their normal teardown.
  struct LoaderStopFailure {
   bool failed=false;
   ~LoaderStopFailure() noexcept {
    if(!failed) return;
    static constexpr char message[]="STOP LOADER_LIVE_STOP_REPORT_FAILED resume=0\n";
    (void)!write(2,message,sizeof(message)-1);
    _exit(10);
   }
  } loader_stop_failure;
  const auto loader_stop=[&](const char* reason) noexcept {
   try { Stop(s,reason); }
   catch(...) { loader_stop_failure.failed=true; } // The stop report may be half-published: never retry it.
  };
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="Fiber::FiberFinalize") if(const auto handled=FiberRunningFinalize(s,import);handled.has_value()) { if(*handled) Stop(s,*handled); return; }
  if(import.dbg_name=="Fiber::FiberRun" || import.dbg_name=="Fiber::FiberSwitch" || import.dbg_name=="Fiber::FiberReturnToThread") { if(const char* error=FiberTransfer(s,&import)) Stop(s,error); return; }
#endif
#if defined(KYTY_FEX_GUEST)
  bool retained_loader_init_dispatch=false;
  // hle_bridge_fast_on: only the reservation's owner thread acts below, and it stored the mirror itself before this
  // dispatch (BeginRetainedInit, same thread); for any other thread a false mirror gives the locked answer (no owner match).
  if(!hle_bridge_fast_on || retained_init_set.load(std::memory_order_acquire)) {
   std::unique_lock lock(retained_init_mutex,std::defer_lock);
   { lock.lock(); }
   if(retained_init_guest && RetainedInitOwner(*retained_init_guest) && !retained_init_guest->retained_complete && !retained_init_guest->retained_runtime) {
    static constexpr const char* names[]={"LibKernel::PthreadMutexattrInit","LibKernel::PthreadMutexattrSettype","LibKernel::PthreadMutexInit","LibKernel::PthreadMutexattrDestroy","LibC::cxa_atexit"};
    size_t i=0; for(;i<5 && import.dbg_name!=names[i];++i) {}
    auto& init=*retained_init_guest;
    if(i==5 || g->call_depth!=2 || ++init.retained_calls[i]>(i==4 ? init.retained_cxa_limit : 1u)) {
     if(init.retained_program) Trace("STOP LOADER_INIT_HLE_LIMIT fn=%s depth=%u calls=%u,%u,%u,%u,%u mutex_cell=%llx",import.dbg_name.c_str(),unsigned(g->call_depth),init.retained_calls[0],init.retained_calls[1],init.retained_calls[2],init.retained_calls[3],init.retained_calls[4],(unsigned long long)init.retained_pthread_cells[2]);
     _exit(77);
    }
    retained_loader_init_dispatch=true;
    if(const auto* program=init.retained_program; program && i<4) {
     const uint64_t cell=s.gregs[REG_RDI];
     const auto overlaps=[](uint64_t a,uint64_t size,uint64_t mutex) {
      return a && mutex && (a<=mutex ? mutex-a<size : a-mutex<8);
     };
     bool qualified=true;
     if(i==2) {
      const auto offset=cell-program->base_vaddr;
      const auto* header=program->elf->GetEhdr();
      const auto* segments=program->elf->GetPhdr();
      qualified=Common::GuestMemory::Valid(cell,8) && cell>=program->base_vaddr && cell%8==0 && program->base_size>=8 && offset<=program->base_size-8 && std::any_of(segments,segments+header->e_phnum,[&](const auto& seg) { return seg.p_type==PT_LOAD && seg.p_flags==(PF_R|PF_W) && seg.p_memsz>=8 && offset>=seg.p_vaddr && offset-seg.p_vaddr<=seg.p_memsz-8; });
      const auto reloc_overlap=[&](const auto& row) { return row.r_offset<=offset ? offset-row.r_offset<8 : row.r_offset-offset<8; };
      const auto& d=*program->dynamic_info;
      // Public views of the same records (frozen modules point them at their owned copies); a missing table with a size refuses.
      const auto rows_clear=[&](const Elf64_Rela* table,uint64_t bytes) { return bytes==0 || (table!=nullptr && !std::any_of(table,table+bytes/sizeof(Elf64_Rela),reloc_overlap)); };
      qualified=qualified && rows_clear(d.rela_table,d.rela_table_total_size) && rows_clear(d.jmprela_table,d.jmprela_table_size);
      for(const auto previous:init.retained_pthread_cells) qualified=qualified && !overlaps(previous,8,cell);
      // The pthread bridge bounds the optional name to 256 bytes.
      qualified=qualified && !overlaps(s.gregs[REG_RSI],8,cell) && !overlaps(s.gregs[REG_RDX],256,cell);
      uint64_t preimage=0;
      mach_vm_size_t got=0;
      qualified=qualified && GuestMachRead(Common::GuestMemory::HostAddress(cell,8),8,reinterpret_cast<mach_vm_address_t>(&preimage),&got)==KERN_SUCCESS && got==8 && preimage==0;
     } else {
      qualified=!overlaps(cell,8,init.retained_pthread_cells[2]);
     }
     if(!qualified) {
      Trace("STOP LOADER_INIT_MUTEX_CELL fn=%s cell=%llx native_entered=0 guest_writes=0",import.dbg_name.c_str(),(unsigned long long)cell);
      _exit(77);
     }
     init.retained_pthread_cells[i]=cell;
    }
   }
  }
  if(g->hle_calls==UINT64_MAX) { Trace("STOP HLE_SEQUENCE_WRAP"); _exit(10); }
  // Call identity before E: only this thread increments its hle_calls, so the next number is the one
  // the HLE line below prints. Create and Fiber take E exclusively in their own paths; other top-level HLEs hold it shared
  // until the end of this dispatch. Under E a pending creation is impossible: the old refusal is now an assertion.
  const bool loader_call=import.dbg_name=="Sysmodule::SysmoduleLoadModule" && uint16_t(s.gregs[REG_RDI])==0x115;
  bool loader_transaction=false;
#if defined(KYTY_FEX_GUEST)
  std::optional<LoaderAuthority> loader_authority_guest;
#endif
  if(loader_call) {
#if defined(KYTY_FEX_GUEST)
   const auto loader_deadline=std::chrono::steady_clock::now()+kDiag;
#endif
   const auto preadmission_terminal=[&](const char* reason) noexcept {
#if defined(KYTY_FEX_GUEST)
    if(LoaderObservationDisposable()) { Trace("STOP LOADER_INSTALL_FAILED reason=%s resume=0",reason); _exit(77); }
    return loader_stop(reason);
#else
    (void)reason;
    _exit(77);
#endif
   };
#if !defined(KYTY_FEX_GUEST)
   return preadmission_terminal("LOADER_LIVE_AUTHORITY_UNAVAILABLE");
#endif
   if(import.name!="g8cM39EUZ6o[Sysmodule_v1][Sysmodule_v1.1][Func]" || import.kind!=ImportKind::Hle || !import.host_function || !import.adapter || !import.signature || !import.signature->arguments || !HleContractMatches(import.dbg_name,import.signature) || !HleSimpleBindingMatches(import.dbg_name,import.signature) || import.signature->adapter!=reinterpret_cast<HleAdapterFn>(import.adapter)) return preadmission_terminal("LOADER_LIVE_BINDING_REFUSED");
#if defined(KYTY_FEX_GUEST)
   if(!g->initialized || !g->thread || g->thread->CurrentFrame!=frame || g->child || g!=principal_guest || !first_principal_token || PthreadCurrentToken()!=first_principal_token || g->call_depth!=1 || !g->running || epoch_depth_guest || epoch_exclusive_guest || EpochHeldBySelf() || g->exit_requested || !g->stop_reason.empty() || first_stop_state.load(std::memory_order_acquire) || g->active_fiber_guest || Libs::Fiber::HasActiveContext() || fiber_poisoned.load(std::memory_order_acquire) || g->exec_query_refused.load(std::memory_order_acquire)) return preadmission_terminal("LOADER_LIVE_CALLER_REFUSED");
   call_hle_guest=g->hle_calls+1;
   const auto acquire_terminal=[&](const char* reason) noexcept {
    if(LoaderObservationDisposable()) { Trace("STOP LOADER_INSTALL_FAILED reason=%s resume=0",reason); _exit(77); }
    if(loader_authority_guest && loader_authority_guest->rendezvous && loader_authority_guest->rendezvous->held) return loader_stop(reason);
    try { Trace("LOADER_READINESS_TERMINAL generation=0 reason=%s held=0",reason); } catch(...) {}
    _exit(10);
   };
   try {
    // A completed module only needs a service reference under the normal shared dispatch.
    if(!LoaderObservationDisposable() || !Libs::Sysmodule::LoaderModuleInitialized()) {
     loader_authority_guest.emplace(); loader_authority_guest->deadline=loader_deadline; loader_authority_guest->rendezvous.emplace();
     if(const char* error=loader_authority_guest->rendezvous->Acquire(false,loader_deadline,/*sample_active_code=*/false,/*loader_install=*/true)) return acquire_terminal(error);
     loader_transaction=true;
    }
   } catch(const std::bad_alloc&) { return acquire_terminal("LOADER_LIVE_ALLOCATION_REFUSED"); }
   catch(...) { return acquire_terminal("LOADER_LIVE_ACQUIRE_EXCEPTION"); }
#else
   return preadmission_terminal("LOADER_LIVE_AUTHORITY_UNAVAILABLE");
#endif
  }
  const bool create_guest=import.dbg_name=="LibKernel::PthreadCreate" || import.dbg_name=="Posix::pthread_create";
  std::optional<RendezvousExclusive> fiber_rendezvous;
  bool fiber_transaction=false,set_flip_transaction=false,set_flip_exclusive=false,system_event_transaction=false,http_epoll_transaction=false,agc_fused_transaction=false,map_named_flexible_transaction=false;
#if defined(KYTY_FEX_GUEST)
  std::optional<RendezvousExclusive> map_named_flexible_hold;
  const bool anonymous_flexible=import.dbg_name=="Memory::KernelMapFlexibleMemory" && import.name==kAnonymousMapFlexibleNid;
  if(anonymous_flexible || (import.dbg_name=="Memory::KernelMapNamedFlexibleMemory" && import.name=="mL8NDH86iQI[libkernel_v1][libkernel_v1.1][Func]")) {
   if(!g->initialized || !g->running || g->child || g!=principal_guest || g->call_depth!=1 || !g->thread || g->thread->CurrentFrame!=frame || epoch_depth_guest || epoch_exclusive_guest || EpochHeldBySelf() || g->exit_requested || !g->stop_reason.empty() || g->active_fiber_guest || Libs::Fiber::HasActiveContext() || fiber_poisoned.load(std::memory_order_acquire) || first_stop_state.load(std::memory_order_acquire) || g->exec_query_refused.load(std::memory_order_acquire) || !RetainedInitNeutralFree()) return Stop(s,"MAP_NAMED_FLEXIBLE_CALLER_REFUSED");
   call_hle_guest=g->hle_calls+1;
   map_named_flexible_hold.emplace();
   if(const char* error=map_named_flexible_hold->Acquire()) return Stop(s,error);
   map_named_flexible_transaction=true;
  }
  std::optional<RendezvousExclusive> agc_fused_hold;
  if(((import.dbg_name=="Gen5::AgcGetFusedShaderSize" && import.name=="dolOmWH+huQ[Graphics5_v1][Graphics5_v1.1][Func]") || (import.dbg_name=="Gen5::AgcFuseShaderHalves_0200" && import.name=="fd5Bp5tGTgo[Graphics5_v1][Graphics5_v1.1][Func]")) && s.gregs[REG_RDI]!=0 && s.gregs[REG_RSI]!=0 && s.gregs[REG_RDX]!=0) {
   if(g->call_depth!=1 || epoch_depth_guest || epoch_exclusive_guest || EpochHeldBySelf()) return Stop(s,"AGC_FUSED_SIZE_NESTED_AUTHORITY_REFUSED");
   if(g->exit_requested || !g->stop_reason.empty() || g->active_fiber_guest || Libs::Fiber::HasActiveContext() || (!g->child && g!=principal_guest)) return Stop(s,"AGC_FUSED_SIZE_CALLER_REFUSED");
   call_hle_guest=g->hle_calls+1;
   agc_fused_hold.emplace();
   if(const char* error=agc_fused_hold->Acquire()) return Stop(s,error);
   agc_fused_transaction=true;
  }
  std::optional<RendezvousExclusive> system_event_hold;
  if(import.dbg_name=="SystemService::SystemServiceReceiveEvent" && import.name=="656LMQSrg6U[SystemService_v1][SystemService_v1.1][Func]" && s.gregs[REG_RDI]!=0) {
   if(g->call_depth!=1 || epoch_depth_guest || epoch_exclusive_guest || EpochHeldBySelf()) return Stop(s,"SYSTEM_EVENT_NESTED_AUTHORITY_REFUSED");
   if(g->exit_requested || !g->stop_reason.empty() || g->active_fiber_guest || Libs::Fiber::HasActiveContext() || (!g->child && g!=principal_guest)) return Stop(s,"SYSTEM_EVENT_CALLER_REFUSED");
   call_hle_guest=g->hle_calls+1;
   system_event_hold.emplace();
   if(const char* error=system_event_hold->Acquire()) return Stop(s,error);
   system_event_transaction=true;
  }
  std::optional<RendezvousExclusive> http_epoll_hold;
  if(import.dbg_name=="Http::HttpCreateEpoll" && import.name=="6381dWF+xsQ[Http_v1][Http_v1.1][Func]" && s.gregs[REG_RSI]!=0) {
   if(g->call_depth!=1 || epoch_depth_guest || epoch_exclusive_guest || EpochHeldBySelf()) return Stop(s,"HTTP_EPOLL_NESTED_AUTHORITY_REFUSED");
   if(g->exit_requested || !g->stop_reason.empty() || g->active_fiber_guest || Libs::Fiber::HasActiveContext() || (!g->child && g!=principal_guest)) return Stop(s,"HTTP_EPOLL_CALLER_REFUSED");
   call_hle_guest=g->hle_calls+1;
   http_epoll_hold.emplace();
   if(const char* error=http_epoll_hold->Acquire()) return Stop(s,error);
   http_epoll_transaction=true;
  }
  std::optional<RendezvousExclusive> set_flip_hold;
  // X86PathFlip: no rendezvous; the bridge below writes the packet in place.
  if(import.dbg_name=="Gen5::AgcDcbSetFlip" && import.name=="YUeqkyT7mEQ[Graphics5_v1][Graphics5_v1.1][Func]" && s.gregs[REG_RDI]!=0 && !Common::GuestMemory::X86PathFlip()) {
   if(g->call_depth!=1 || epoch_depth_guest || epoch_exclusive_guest || EpochHeldBySelf()) return Stop(s,"AGC_SET_FLIP_NESTED_AUTHORITY_REFUSED");
   if(g->exit_requested || !g->stop_reason.empty() || (g->child && (g->active_fiber_guest || Libs::Fiber::HasActiveContext())) || (!g->child && (g!=principal_guest || (Libs::Fiber::HasActiveContext() && !(Libs::Fiber::fex_active_context && g->active_fiber_guest))))) return Stop(s,"AGC_SET_FLIP_CALLER_REFUSED");
   if(!Libs::LibKernel::Memory::SetFlipHasRenderer()) {
    call_hle_guest=g->hle_calls+1;
    set_flip_hold.emplace();
    if(const char* error=set_flip_hold->Acquire()) return Stop(s,error);
    set_flip_exclusive=true;
   }
   set_flip_transaction=true;
  }
#endif
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="Fiber::FiberInitialize" || import.dbg_name=="Fiber::FiberFinalize") {
   const char* error=nullptr;
   if(g->child && (g->call_depth!=1 || !g->running || !g->thread || g->thread->CurrentFrame!=frame || g->exit_requested || !g->stop_reason.empty() || first_stop_state.load(std::memory_order_acquire) || g->exec_query_refused.load(std::memory_order_acquire) || fiber_poisoned.load(std::memory_order_acquire) || g->active_fiber_guest || Libs::Fiber::HasActiveContext())) error="CHILD_CALL_REFUSED";
   else if(epoch_depth_guest!=0 || epoch_exclusive_guest || EpochHeldBySelf()) error="RENDEZVOUS_NESTED_EPOCH";
   else if(import.name!=(import.dbg_name=="Fiber::FiberFinalize" ? "JeNX5F-NzQU[Fiber_v1][Fiber_v1.1][Func]" : "hVYD7Ou2pCQ[Fiber_v1][Fiber_v1.1][Func]")) error="BINDING_REFUSED";
   else if(Libs::Fiber::HasActiveContext() && !(Libs::Fiber::fex_active_context && g->active_fiber_guest && g->call_depth==1)) error="ACTIVE_FIBER_REFUSED";
   if(!error) {
    call_hle_guest=g->hle_calls+1;
    fiber_rendezvous.emplace();
    error=fiber_rendezvous->Acquire();
   }
   if(error) {
    uint64_t caller=0; (void)Libs::LibKernel::Memory::DecodeFiberFrame(s.gregs[REG_RSP],&caller);
    Trace("RENDEZVOUS_REFUSAL nid=%s fn=%s caller=%s rip=%llx rsp=%llx active=%llx args=[%llx %llx %llx %llx %llx %llx] reason=%s",import.name.c_str(),import.dbg_name.c_str(),Where(caller).c_str(),(unsigned long long)rip,(unsigned long long)s.gregs[REG_RSP],(unsigned long long)g->active_fiber_guest,(unsigned long long)s.gregs[REG_RDI],(unsigned long long)s.gregs[REG_RSI],(unsigned long long)s.gregs[REG_RDX],(unsigned long long)s.gregs[REG_R10],(unsigned long long)s.gregs[REG_R8],(unsigned long long)s.gregs[REG_R9],error);
    Trace("STOP %s mutated=0 native_entered=0 phase=rendezvous",error); return Stop(s,error);
   }
   fiber_transaction=true;
  }
#endif
#if defined(KYTY_FEX_GUEST)
  // Run has released the writer's hold. Only this mutex dispatch may take and release its own.
  struct AgcGrowthMutexEpoch {
   const uint64_t hle=call_hle_guest;
   const char* const name=call_name;
   AgcGrowthMutexEpoch() { epoch_depth_guest=0; epoch_released_guest=false; }
   ~AgcGrowthMutexEpoch() {
    call_hle_guest=hle; call_name=name;
    epoch_depth_guest=1; epoch_released_guest=true;
   }
  };
  std::optional<AgcGrowthMutexEpoch> growth_mutex_epoch;
  if(agc_growth_outer_rsp && g->call_depth==2 && import.dbg_name=="LibKernel::PthreadMutexLock" && import.name=="9UK1vLZQft4[libkernel_v1][libkernel_v1.1][Func]") {
   if(epoch_depth_guest!=1 || !epoch_released_guest || epoch_exclusive_guest) return Stop(s,"AGC_GUEST_GROW_MUTEX_EPOCH");
   growth_mutex_epoch.emplace();
  }
#endif
#if defined(KYTY_FEX_GUEST)
  const bool elf_call=import.dbg_name=="Memory::KernelMprotect" && import.name=="vSMAm3cxYTY[libkernel_v1][libkernel_v1.1][Func]" && s.gregs[REG_RSI]!=0 && (int32_t(s.gregs[REG_RDX])==0x11 || int32_t(s.gregs[REG_RDX])==0x12);
  const bool agc_call=(import.dbg_name=="Gen5::AgcGetRegisterDefaults2" && import.name=="2JtWUUiYBXs[Graphics5_v1][Graphics5_v1.1][Func]") || (import.dbg_name=="Gen5::AgcGetRegisterDefaults2Internal" && import.name=="wRbq6ZjNop4[Graphics5_v1][Graphics5_v1.1][Func]") || (import.dbg_name=="Gen5::AgcInit" && import.name=="23LRUSvYu1M[Graphics5_v1][Graphics5_v1.1][Func]") || (import.dbg_name=="Gen5::AgcGetIsTrinityMode" && import.name=="BfBDZGbti7A[Graphics5_v1][Graphics5_v1.1][Func]");
  std::optional<RendezvousExclusive> init_hold;
  struct InitReset { const RendezvousExclusive* previous=init_rendezvous; ~InitReset() { init_rendezvous=previous; } } init_reset;
  if(elf_call || agc_call) {
   if(g->child || g->call_depth!=1 || g->active_fiber_guest || Libs::Fiber::HasActiveContext()) return Stop(s,"INIT_CALLER_REFUSED");
   call_hle_guest=g->hle_calls+1;
   init_hold.emplace();
   if(const char* error=init_hold->Acquire()) return Stop(s,error);
   init_rendezvous=&*init_hold;
  }
  EpochDispatch epoch_guest(create_guest,g->hle_calls+1,loader_transaction || fiber_transaction || init_hold.has_value() || set_flip_exclusive || system_event_transaction || http_epoll_transaction || agc_fused_transaction || map_named_flexible_transaction);
#else
  EpochDispatch epoch_guest(create_guest,g->hle_calls+1,loader_transaction || fiber_transaction || set_flip_exclusive || system_event_transaction || http_epoll_transaction || agc_fused_transaction || map_named_flexible_transaction);
#endif
  if(!epoch_guest.nested) call_name=import.dbg_name.c_str();
  if(!epoch_guest.nested && !create_guest) if(const char* pending=[&] { return PendingOperationGuest(import.dbg_name); }()) { Trace("ASSERT pending_operation=%s fn=%s",pending,import.dbg_name.c_str()); _exit(10); }
#elif defined(KYTY_FEX_GUEST)
  if(const char* pending=PendingOperationGuest(import.dbg_name)) {
   uint64_t pending_caller=0; const auto pending_rsp=s.gregs[REG_RSP]; uint64_t pending_host=0;
   if(HlePointer(pending_rsp,8,false,&pending_host)) std::memcpy(&pending_caller,reinterpret_cast<const void*>(pending_host),8);
   const auto pending_seq=++g->hle_calls;
   Trace("PENDING_REFUSAL fn=%s reason=%s mutated=0",import.dbg_name.c_str(),pending); return Stop(s,pending);
  }
#endif
		const uint64_t rsp    = s.gregs[REG_RSP];
		uint64_t       caller = 0;
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
  std::unique_lock<RegistryMutex> fiber_child_lock(child_registry_mutex,std::defer_lock);
  std::vector<Libs::LibKernel::Memory::FiberProtectedRange> fiber_child_ranges;
  uint64_t fiber_child_token=0;
#endif
  std::optional<Libs::LibKernel::Memory::FiberMemoryGuard> fiber_memory_lock;
  bool fiber_active_caller_admitted=false;
  if(import.dbg_name=="Fiber::FiberInitialize" || import.dbg_name=="Fiber::FiberFinalize") {
#if !defined(KYTY_FEX_GUEST)
   if(import.dbg_name=="Fiber::FiberFinalize") { Trace("STOP FINALIZE_RENDEZVOUS_REQUIRED mutated=0 native_entered=0"); return Stop(s,"FINALIZE_RENDEZVOUS_REQUIRED"); }
#endif
#if defined(KYTY_FEX_GUEST)
   uint64_t main_stack=0,main_stack_size=0;
#if defined(KYTY_FEX_GUEST)
   const bool child_lifecycle=g->child;
#else
   constexpr bool child_lifecycle=false;
#endif
   // Snapshot host attributes before retaining the child registry; never invert the handle-registry order.
   const bool main_stack_known=(!g->child || child_lifecycle) && PthreadGuestStack(&main_stack,&main_stack_size);
   const char* error=nullptr;
   const char* branch="child_call";
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
   if(!g->child) RegistryBeforeProbe(*fiber_rendezvous);
#endif
#if defined(KYTY_FEX_GUEST)
   // Completed exclusive rendezvous excludes E owners; native accounting releases R before resuming E.
   if(!g->child || child_lifecycle) fiber_child_lock.lock();
#if defined(KYTY_FEX_TEST_HOOKS)
   if(!g->child) RegistryAcquired(*fiber_rendezvous);
#endif
#endif
   if(g->child && !child_lifecycle) error="CHILD_CALL_REFUSED";
#if defined(KYTY_FEX_GUEST)
   else if(!fiber_child_lock.owns_lock()) {
#else
   else if(!fiber_child_lock.try_lock()) {
#endif
    branch="registry_busy"; error="CHILD_NOT_QUIESCENT";
#if defined(KYTY_FEX_GUEST)
    const int saved_errno=errno;
    const auto owner=child_registry_mutex.OwnerGuest();
    const auto& members=fiber_rendezvous->members;
    const auto member=std::find_if(members.begin(),members.end(),[&](const auto& m) { return owner.stable && (owner.state&1) && m.token==owner.tid && m.incarnation==owner.incarnation; });
    const auto* participant=member==members.end() ? nullptr : member->participant.get();
    Trace("REGISTRY_BUSY sample=after_try_failure stable=%d sequence=%llu published_held=%llu owner_tid=%llx owner_hle=%llu owner_incarnation=%llu acquired_phase=%llu acquired_epoch_exclusive=%llu acquired_epoch_released=%llu acquired_epoch_depth=%llu owner_member=%d live_phase=%llu request=%llu ack=%llu release=%llu departed=%llu rendezvous=%llu",owner.stable,(unsigned long long)owner.sequence,(unsigned long long)(owner.state&1),(unsigned long long)owner.tid,(unsigned long long)owner.hle,(unsigned long long)owner.incarnation,(unsigned long long)((owner.state>>1)&7),(unsigned long long)((owner.state>>4)&1),(unsigned long long)((owner.state>>5)&1),(unsigned long long)(owner.state>>8),participant!=nullptr,(unsigned long long)(participant ? participant->phase.load(std::memory_order_acquire) : 4),(unsigned long long)(participant ? participant->request.load(std::memory_order_acquire) : 0),(unsigned long long)(participant ? participant->ack.load(std::memory_order_acquire) : 0),(unsigned long long)(participant ? participant->release.load(std::memory_order_acquire) : 0),(unsigned long long)(participant ? participant->departed.load(std::memory_order_acquire) : 0),(unsigned long long)fiber_rendezvous->generation);
    errno=saved_errno;
#endif
   }
   else {
#if defined(KYTY_FEX_GUEST)
    if(main_stack_known && !g->child) { principal_stack_guest=main_stack; principal_stack_size=main_stack_size; }
    fiber_memory_lock.emplace();
    error=AdmitFiberTransaction(&fiber_child_ranges,&fiber_child_token,&branch,main_stack,main_stack_size);
    // The zero-child shortcut has no inventory; lifecycle calls from a fiber still exclude principal resources.
    if(!error && (import.dbg_name=="Fiber::FiberFinalize" || Libs::Fiber::fex_active_context) && fiber_child_token==0) {
     error=MembersStable(&branch,&fiber_child_token);
     std::vector<InventoryEntry> inventory;
     if(!error) error=Inventory(&inventory);
     if(!error && (inventory.size()>4096 || !principal_guest || principal_guest->tls_ranges.size()>128)) error="CHILD_STATE_REFUSED";
     const InventoryEntry* main=nullptr;
     if(!error) for(const auto& e:inventory) {
      if(e.cls<1 || e.cls>9 || e.size>64*1024*1024) { error="CHILD_STATE_REFUSED"; break; }
      if(e.cls==1) { if(main || e.owner!=PthreadCurrentToken() || std::string_view(e.resource)!="main_stack") { error="CHILD_STATE_REFUSED"; break; } main=&e; }
      else fiber_child_ranges.push_back({e.address,e.size,e.resource});
     }
     if(!error && !main) error="CHILD_STATE_REFUSED";
     if(!error) fiber_child_ranges.push_back({main->address,main->size,"main_stack"});
    }
#else
    error=AdmitFiberChild(&fiber_child_ranges,&fiber_child_token,&branch);
#endif
   }
   const uint64_t fiber_frame_size=import.dbg_name=="Fiber::FiberFinalize" ? 8 : 20;
   uint64_t caller_fiber_stack=0,caller_fiber_size=0;
#if defined(KYTY_FEX_GUEST)
   if(!error && Libs::Fiber::fex_active_context) {
    branch="active_lifecycle_caller";
    const auto active=fibers_guest.find(g->active_fiber_guest);
    using Object=Libs::Fiber::GuestFiberObject;
    Object object {};
    if(active==fibers_guest.end() || active->first==s.gregs[REG_RDI] || active->second.runner!=PthreadCurrentToken() || active->second.owner!=PthreadCurrentToken()) error="FIBER_OWNER_REFUSED";
    else if((error=Libs::LibKernel::Memory::CheckFiberData(active->first,sizeof(Object),IsGuestCodeOrThunk,nullptr,0))==nullptr) {
     const auto& f=active->second;
     if(!FiberRead(active->first,&object,sizeof(object)) || object.magic_start!=0xdef1649c || object.magic_end!=0xb37592a0 || object.state!=1 || object.addr_context!=f.stack || object.size_context!=f.size || object.entry!=f.entry || object.arg_on_initialize!=f.initial || f.size<512 || f.size>64*1024*1024 || !Common::GuestMemory::Valid(f.stack,f.size) || object.context_start!=f.stack || object.context_end!=f.stack+f.size) error="FIBER_GENERATION_REFUSED";
     else { caller_fiber_stack=f.stack; caller_fiber_size=f.size; }
    }
   }
#endif
   if(!error && (fiber_child_token!=0 || import.dbg_name=="Fiber::FiberFinalize" || caller_fiber_stack)) {
    if(!main_stack_known) { branch="main_stack_unknown"; error="CHILD_STATE_REFUSED"; }
    else if(caller_fiber_stack ? (rsp<caller_fiber_stack+8 || rsp-caller_fiber_stack>caller_fiber_size-fiber_frame_size) : (rsp<main_stack || main_stack_size<fiber_frame_size || rsp-main_stack>main_stack_size-fiber_frame_size)) { branch=caller_fiber_stack ? "rsp_outside_fiber_stack" : "rsp_outside_main_stack"; error="STACK_ARGUMENTS_REFUSED"; }
#if defined(KYTY_FEX_GUEST)
    else if(!child_lifecycle && (fiber_child_ranges.empty() || fiber_child_ranges.back().address!=main_stack || fiber_child_ranges.back().size!=main_stack_size)) { branch="main_stack_changed"; error="CHILD_STATE_REFUSED"; }
#else
    else fiber_child_ranges.push_back({main_stack,main_stack_size,"main_stack"});
#endif
   }
   if(!error) {
#if defined(KYTY_FEX_GUEST)
    const auto active=fibers_guest.find(s.gregs[REG_RDI]);
    // An idle fiber belongs to no thread: any thread may run it (FiberTransfer), finalize it or initialize it again.
    if(active!=fibers_guest.end() && active->second.runner) error="FIBER_RUNNING_LIFECYCLE_REFUSED";
    if(!error) FiberLifecycleRanges(&fiber_child_ranges,s.gregs[REG_RDI]);
#endif
    if(!fiber_memory_lock) fiber_memory_lock.emplace();
    branch="protected_ranges";
    if(!error) error=Libs::LibKernel::Memory::CheckFiberRanges(0,0,fiber_child_ranges.data(),fiber_child_ranges.size());
   }
   if(!error) {
    branch="rsp_protected_range";
    if(caller_fiber_stack) {
     // Only the frame read borrows the current fiber stack. Target writes retain every protected range.
     auto frame_ranges=fiber_child_ranges;
     std::erase_if(frame_ranges,[&](const auto& r) { return r.address==caller_fiber_stack && r.size==caller_fiber_size && std::string_view(r.resource)=="fiber_stack"; });
     frame_ranges.push_back({caller_fiber_stack,8,"fiber_low_canary"});
     frame_ranges.push_back({((caller_fiber_stack+caller_fiber_size)&~uint64_t(15))-8,8,"fiber_terminal_cell"});
     error=Libs::LibKernel::Memory::CheckFiberRanges(rsp,fiber_frame_size,frame_ranges.data(),frame_ranges.size());
    } else if(child_lifecycle) {
     auto frame_ranges=fiber_child_ranges;
     std::erase_if(frame_ranges,[](const auto& r) { const std::string_view role=r.resource; return role=="caller_stack" || role=="caller_stack_mapping"; });
     error=Libs::LibKernel::Memory::CheckFiberRanges(rsp,fiber_frame_size,frame_ranges.data(),frame_ranges.size());
    } else error=Libs::LibKernel::Memory::CheckFiberRanges(rsp,fiber_frame_size,fiber_child_ranges.data(),fiber_child_ranges.size()-((fiber_child_token!=0 || import.dbg_name=="Fiber::FiberFinalize") ? 1u : 0u));
   }
   if(error) {
    const int saved_errno=errno;
    Trace("FIBER_REFUSAL import=%zu rip=%llx nid=%s fn=%s hle_expected=%llu branch=%s reason=%s rsp=%llx args=[%llx %llx %llx %llx %llx %llx] registry_held=%d mutated=0 native_entered=0",index,(unsigned long long)rip,import.name.c_str(),import.dbg_name.c_str(),(unsigned long long)(g->hle_calls+1),branch,error,(unsigned long long)rsp,(unsigned long long)s.gregs[REG_RDI],(unsigned long long)s.gregs[REG_RSI],(unsigned long long)s.gregs[REG_RDX],(unsigned long long)s.gregs[REG_R10],(unsigned long long)s.gregs[REG_R8],(unsigned long long)s.gregs[REG_R9],fiber_child_lock.owns_lock());
    errno=saved_errno;
    fiber_memory_lock.reset(); if(fiber_child_lock.owns_lock()) fiber_child_lock.unlock(); Trace("STOP %s mutated=0 native_entered=0 phase=admission",error); return Stop(s,error);
   }
   fiber_active_caller_admitted=caller_fiber_stack!=0;
   for(const auto& r:fiber_child_ranges) Trace("CHILD_RANGE token=%llx resource=%s guest=%llx size=%llx",(unsigned long long)fiber_child_token,r.resource,(unsigned long long)r.address,(unsigned long long)r.size);
#else
   fiber_memory_lock.emplace();
#endif
  }
#endif
  const auto halt=[&](const std::string& reason,const char* caller_check="") {
#if defined(KYTY_FEX_GUEST)
   fiber_memory_lock.reset();
#if defined(KYTY_FEX_GUEST)
   if(fiber_child_lock.owns_lock()) fiber_child_lock.unlock();
#endif
#endif
   if (g->options.compact_hle_trace) {
    Trace("HLE_STOP fn=%s nid=%s caller=0x%016llx%s%s", import.dbg_name.c_str(), import.name.c_str(), static_cast<unsigned long long>(caller), *caller_check ? " caller_check=" : "", caller_check);
   }
   Stop(s,reason);
  };
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="Fiber::FiberInitialize" || import.dbg_name=="Fiber::FiberFinalize") {
   uint64_t opt=0; uint32_t version=0;
   if(!Libs::LibKernel::Memory::DecodeFiberFrame(rsp,&caller,import.dbg_name=="Fiber::FiberFinalize" ? nullptr : &opt,import.dbg_name=="Fiber::FiberFinalize" ? nullptr : &version)) {
    Trace("STOP STACK_ARGUMENTS_REFUSED mutated=0 native_entered=0 phase=frame"); return halt("STACK_ARGUMENTS_REFUSED");
   }
   const auto* range=FindRange(caller); uint64_t host=0;
   if(!range || !range->live || (caller>=g->thunk_page && caller<g->thunk_page+ThunkPageSize) || !HlePointer(caller,1,false,&host)) {
    Trace("STOP RETURN_REFUSED mutated=0 native_entered=0"); return halt("RETURN_REFUSED");
   }
  } else
#endif
  {
   uint64_t host=0;
   mach_vm_size_t copied=0;
   if(rsp>UINT64_MAX-sizeof(caller) || !HlePointer(rsp,sizeof(caller),false,&host) || GuestMachRead(host,sizeof(caller),reinterpret_cast<mach_vm_address_t>(&caller),&copied)!=KERN_SUCCESS || copied!=sizeof(caller)) {
    Trace("STOP HLE_RETURN_CELL_REFUSED mutated=0 native_entered=0");
    return halt("HLE_RETURN_CELL_REFUSED");
   }
  }
		Loader::SysvCall call {};
		call.incoming_al = static_cast<uint8_t>(s.gregs[REG_RAX]);
		const std::array<uint32_t, 6> gp = {REG_RDI, REG_RSI, REG_RDX, REG_R10, REG_R8, REG_R9};
		for (size_t i = 0; i < gp.size(); i++) {
			call.gp[i] = s.gregs[gp[i]];
		}
		for (size_t i = 0; i < 8; i++) {
			call.xmm[i][0] = s.xmm.sse.data[i][0];
			call.xmm[i][1] = s.xmm.sse.data[i][1];
		}
		call.stack_args  = rsp + 8;
  DcbStubProbe dcb_stub_probe; // DCB stub mode 2: a stub-encoded call, compared at exit
  if(agc_dcb_stub_mode==2 && (s.gregs[REG_RAX]>>32)==DcbStubMagic) dcb_stub_probe.Take(import.dbg_name,call.gp[0],call.gp[1],s.gregs[REG_RAX]);
		const auto seq   = ++g->hle_calls;
		if (import.calls++ == 0) {
			g->first_calls.push_back(index);
		}
		if (!g->options.compact_hle_trace) {
		}
#if defined(KYTY_FEX_GUEST)
  if(!epoch_guest.nested && seq!=call_hle_guest) { Trace("ASSERT call_identity hle=%llu attributed=%llu",(unsigned long long)seq,(unsigned long long)call_hle_guest); _exit(10); }
  // A guest callback run from inside an HLE dispatches under the outer shared hold: it may neither wait
  // (its release would end the outer section early) nor create (exclusive under shared). Refused before any effect.
  if((epoch_guest.nested
#if defined(KYTY_FEX_GUEST)
     || boot_callback_frame
#endif
     ) && (create_guest || (BlockingHle(import.dbg_name)
#if defined(KYTY_FEX_GUEST)
     && nonblocking_lock==CallbackLock::None
#endif
     ))) {
   Trace("REFUSAL_CAUSE call=%llx:%llu branch=nested_epoch outer=%llu create=%d blocking=%d",(unsigned long long)PthreadCurrentToken(),(unsigned long long)seq,(unsigned long long)call_hle_guest,create_guest,!create_guest);
   Trace("STOP NESTED_EPOCH_REFUSED mutated=0 native_entered=0"); return halt("NESTED_EPOCH_REFUSED");
  }
#endif
		if (import.kind == ImportKind::Unresolved) {
 Trace("STOP import absent: %s",import.name.c_str());
 return halt("import absent: "+import.name);
 }
		if (import.adapter == 0) {
			Trace("STOP HLE function without SysV adapter: %s %s", import.name.c_str(), import.dbg_name.c_str());
			return halt( "HLE function without SysV adapter: " + import.dbg_name);
		}
  // An import admitted at load skips the two pure checks below (same fields, same functions).
  const bool table_guest=hle_table_on && import.admitted_guest;
		if (!table_guest && (!HleContractMatches(import.dbg_name, import.signature) || !HleSimpleBindingMatches(import.dbg_name, import.signature) || (import.signature != nullptr && import.signature->adapter != reinterpret_cast<HleAdapterFn>(import.adapter)))) {
			Trace("STOP HLE_CONTRACT_SIGNATURE_MISMATCH phase=dispatch nid=%s fn=%s native_entered=0", import.name.c_str(), import.dbg_name.c_str());
			return halt( "HLE_CONTRACT_SIGNATURE_MISMATCH: " + import.dbg_name);
		}
		#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
  // Only the exact cxa_atexit is admitted from a child; every other LibC::cxa_* (finalize) stays refused.
  if(g->child && import.dbg_name.starts_with("LibC::cxa_") && import.dbg_name!="LibC::cxa_atexit") return halt("CHILD_PROCESS_DESTRUCTOR_REFUSED");
#else
  if(g->child && import.dbg_name.starts_with("LibC::cxa_")) return halt("CHILD_PROCESS_DESTRUCTOR_REFUSED");
#endif
#endif
  if (g->policy != nullptr) {
			if (const char* reason = g->policy(import.name, import.dbg_name); reason != nullptr) {
				Trace("STOP %s: %s %s", reason, import.name.c_str(), import.dbg_name.c_str());
				return halt( std::string(reason) + ": " + import.dbg_name);
			}
		}
		if (!table_guest) {
			const auto contract = DescribeHle(import.dbg_name, import.signature, import.name);
			if (!contract.admitted) {
                ObserveAgcSubmitAcb(import,call,caller);
				Trace("STOP catalogue: nid=%s fn=%s status=%s reason=%s", import.name.c_str(), import.dbg_name.c_str(), contract.status, contract.translation);
				return halt( "catalogue refusal: " + import.dbg_name + ": " + contract.translation);
			}
		}
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibKernel::PthreadSetaffinity" && import.name!=kSetaffinityNid) { Trace("STOP BINDING_REFUSED mutated=0 native_entered=0"); return halt("BINDING_REFUSED"); }
#endif
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="CommonDialog::CommonDialogInitialize" && import.name!="uoUpLGNkygk[CommonDialog_v1][CommonDialog_v1.1][Func]") {
   Trace("STOP BINDING_REFUSED native_entered=0"); return halt("BINDING_REFUSED");
  }
#endif
		if (import.dbg_name == "LibKernel::tls_get_addr") {
			uint64_t tls_info = 0;
			if (!HlePointer(call.gp[0], 16, false, &tls_info)) return halt( "HLE guest pointer interval/protection rejected: tls_get_addr");
		}
#if defined(KYTY_FEX_GUEST)
  if(Libs::Fiber::fex_active_context && (import.dbg_name=="LibKernel::PthreadExit" || import.dbg_name=="Posix::pthread_exit")) return halt("ACTIVE_FIBER_EXIT_REFUSED");
#endif
		call.memory_base = Common::GuestMemory::base;
		call.guest_args = true;
		call.pointer = HlePointer;
		uint64_t guest_args[6];
		std::memcpy(guest_args, call.gp, sizeof(guest_args));
		const char* pthread_error = nullptr;
		g_current_import.store(&import);
  bool kernel_sema_call=false;
  if(import.dbg_name=="EventQueue::KernelWaitEqueue") {
   if(const char* error=EqueueWaitCall(import,call,rsp)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   kernel_sema_call=true;
  }
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
  const bool event_flag_create=import.dbg_name=="EventFlag::KernelCreateEventFlag";
#else
  const bool event_flag_create=false;
#endif
  if(import.dbg_name=="Semaphore::KernelCreateSema" || event_flag_create) {
   if(const char* error=KernelCreateSemaCall(import,call,rsp,event_flag_create)) {
    g_current_import.store(nullptr);
    const bool fatal=std::string_view(error)=="ROLLBACK_FAILED";
    { uint64_t stack=0,size=0; (void)PthreadGuestStack(&stack,&size);
      const auto& cause=kernel_sema_cause;
      Trace("STOP %s mutated=%s native_entered=0 site=%s why=%s resource=%s resource_range=%llx+%llx child=%d out=%llx name=%llx rsp=%llx own_stack=%llx+%llx",error,fatal ? "unknown" : "0",kernel_sema_site,cause.why ? cause.why : "-",cause.resource.resource ? cause.resource.resource : "-",(unsigned long long)cause.resource.address,(unsigned long long)cause.resource.size,g->child ? 1 : 0,(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],(unsigned long long)rsp,(unsigned long long)stack,(unsigned long long)size); }
    if(fatal) { fiber_poisoned.store(true); Trace("POISONED_EXIT child_resume=0 principal_resume=0"); _exit(10); }
    return halt(error);
   }
   kernel_sema_call=true;
  }
#endif
#if defined(KYTY_FEX_GUEST)
  if(const auto op=import.id_resolved ? SemaOp(import.sema_op) : SemaOperation(import.dbg_name);op!=SemaOp::None) {
   if(const char* error=SemaCall(op,import,call,rsp)) { g_current_import.store(nullptr); Trace("STOP %s %snative_entered=0",error,
#if defined(KYTY_FEX_GUEST)
    AdmissionRefusal(error) ? "mutated=0 " : ""
#else
    ""
#endif
    ); return halt(error); }
   kernel_sema_call=true;
  }
  if(const auto ef_op=import.id_resolved ? EventFlagOp(import.event_flag_op) : EventFlagOperation(import.dbg_name);ef_op!=EventFlagOp::None) {
   if(const char* error=EventFlagCall(ef_op,import,call)) { g_current_import.store(nullptr); Trace("STOP %s %snative_entered=0",error,
#if defined(KYTY_FEX_GUEST)
    AdmissionRefusal(error) ? "mutated=0 " : ""
#else
    ""
#endif
    ); return halt(error); }
   kernel_sema_call=true;
  }
#endif
  bool fiber_init_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="Fiber::FiberFinalize") {
#if defined(KYTY_FEX_GUEST)
   try {
    int32_t result=0;
    if(const char* error=Libs::LibKernel::Memory::FinalizeFiber(call.gp[0],IsGuestCodeOrThunk,&result,fiber_child_ranges.data(),fiber_child_ranges.size())) {
     g_current_import.store(nullptr); Trace("STOP %s mutated=0 native_entered=0",error); return halt(error);
    }
    if(result==0) fibers_guest.erase(call.gp[0]);
    SetSysvResult(&call,result); fiber_init_call=true;
   } catch(...) { Trace("STOP FINALIZE_EXCEPTION effect=uncertain child_resume=0 principal_resume=0 release=0"); _exit(10); }
   fiber_memory_lock.reset();
   if(fiber_child_lock.owns_lock()) fiber_child_lock.unlock();
#else
   g_current_import.store(nullptr); return halt("FINALIZE_RENDEZVOUS_REQUIRED");
#endif
  }
  if(import.dbg_name=="Fiber::FiberInitialize") {
   auto refuse=[&](const char* error) {
    g_current_import.store(nullptr);
    Trace("STOP %s mutated=%s native_entered=0",error,std::string_view(error)=="ROLLBACK_FAILED" ? "unknown" : "0");
    if(std::string_view(error)=="ROLLBACK_FAILED") { Trace("FATAL_EXIT child_resume=0 principal_resume=0 release=0"); _exit(10); }
    halt(error);
   };
   if(import.name!="hVYD7Ou2pCQ[Fiber_v1][Fiber_v1.1][Func]") { refuse("BINDING_REFUSED"); return; }
   if(Libs::Fiber::HasActiveContext() && !fiber_active_caller_admitted) { refuse("ACTIVE_FIBER_REFUSED"); return; }
   auto is_code=IsGuestCodeOrThunk;
   auto is_entry=[](uint64_t a) { const auto* r=FindRange(a); uint64_t host=0; return r && r->live && !(a>=g->thunk_page && a<g->thunk_page+ThunkPageSize) && a!=g->done && a!=g->error_trap && HlePointer(a,1,false,&host); };
   int32_t result=0;
#if defined(KYTY_FEX_GUEST)
   try {
    if(const char* error=Libs::LibKernel::Memory::InitializeFiber(call.gp,call.stack_args,rsp,is_code,is_entry,&result,fiber_child_ranges.data(),fiber_child_ranges.size())) { refuse(error); return; }
   } catch(...) { Trace("STOP TRANSACTION_EXCEPTION child_resume=0 principal_resume=0 release=0"); _exit(10); }
#if defined(KYTY_FEX_GUEST)
#else
   const char* admitted_state="cond_wait";
#endif
#else
   if(const char* error=Libs::LibKernel::Memory::InitializeFiber(call.gp,call.stack_args,rsp,is_code,is_entry,&result)) { refuse(error); return; }
#endif
#if defined(KYTY_FEX_GUEST)
   if(result==0) fibers_guest.erase(call.gp[0]);
#endif
   fiber_memory_lock.reset();
#if defined(KYTY_FEX_GUEST)
   if(fiber_child_lock.owns_lock()) fiber_child_lock.unlock();
#endif
   SetSysvResult(&call,result); fiber_init_call=true;
  }
#endif
  bool range_name_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="Memory::KernelSetVirtualRangeName"
#if defined(KYTY_FEX_GUEST)
     || import.dbg_name=="Memory::KernelClearVirtualRangeName"
#endif
  ) {
#if defined(KYTY_FEX_GUEST)
   if(import.dbg_name=="Memory::KernelClearVirtualRangeName" || live_children.load()!=0 || g->child) {
    if(const char* error=RangeNameCall(import,call,rsp)) { g_current_import.store(nullptr); Trace("STOP range name contract: %s mutated=0",error); return halt(error); }
    range_name_call=true;
   } else {
#endif
   if(!import.name.starts_with("DGMG3JshrZU[libkernel_v1][libkernel_v1.1][")) { g_current_import.store(nullptr); return halt("RANGE_NAME_NID"); }
#if defined(KYTY_FEX_GUEST)
   if(live_children.load()!=0 || g->child) { g_current_import.store(nullptr); return halt("ACTIVE_THREADS_REFUSED"); }
#endif
   auto read_byte=[](uint64_t address,char* out) { uint64_t host=0; mach_vm_size_t got=0; return HlePointer(address,1,false,&host) && GuestMachRead(host,1,reinterpret_cast<mach_vm_address_t>(out),&got)==KERN_SUCCESS && got==1; };
   auto is_code=IsGuestCodeOrThunk;
   const bool allow_whole_direct_gpu=import.name=="DGMG3JshrZU[libkernel_v1][libkernel_v1.1][Func]";
   if(const char* error=Libs::LibKernel::Memory::SetVirtualRangeNameGuest(call.gp[0],call.gp[1],call.gp[2],read_byte,is_code,allow_whole_direct_gpu)) { g_current_import.store(nullptr); Trace("STOP range name contract: %s mutated=0",error); return halt(error); }
   SetSysvResult(&call,int(0)); range_name_call=true;
#if defined(KYTY_FEX_GUEST)
   }
#endif
  }
#endif
  bool mprotect_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="Memory::KernelMprotect") {
#if defined(KYTY_FEX_GUEST)
   if(const char* error=MprotectCall(import,call,rsp,caller)) { g_current_import.store(nullptr); Trace("STOP %s mutated=0 native_entered=0",error); return halt(error); }
   mprotect_call=true;
#else
   if(!import.name.starts_with("vSMAm3cxYTY[")) { g_current_import.store(nullptr); return halt("MPROTECT_NID"); }
#if defined(KYTY_FEX_GUEST)
   // With no children, creation and this synchronous HLE run serially on the sole guest thread.
   if(live_children.load()!=0 || g->child) { g_current_import.store(nullptr); return halt("ACTIVE_THREADS_REFUSED"); }
#endif
   auto is_code=IsGuestCodeOrThunk;
   int result=0;
   if(const char* error=Libs::LibKernel::Memory::MprotectGuest(call.gp[0],call.gp[1],int32_t(call.gp[2]),is_code,&result)) { g_current_import.store(nullptr); Trace("STOP mprotect contract: %s mutated=0",error); return halt(error); }
   SetSysvResult(&call,result); mprotect_call=true;
#endif
  }
#endif
  bool write_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibKernel::write") {
   if(const char* error=WriteCall(import,call)) { g_current_import.store(nullptr); Trace("STOP write contract: %s returned=0",error); return halt(error); }
   write_call=true;
  }
#endif
  bool open_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibKernel::open" || import.dbg_name=="LibKernel::get_error_addr") {
   if(const char* error=OpenCall(import,call)) { g_current_import.store(nullptr); Trace("STOP open contract: %s returned=0",error); return halt(error); }
   open_call=true;
  }
#endif
  bool semaphore_call=false;
#if defined(KYTY_FEX_GUEST)
  if(SemaphoreSignature(import.dbg_name)!=nullptr) {
   if(const char* error=SemaphoreCall(import,call)) { g_current_import.store(nullptr); Trace("STOP semaphore contract: %s returned=0",error); return halt(error); }
   semaphore_call=true;
  }
#endif
  bool sysmodule_call=false;
#if defined(KYTY_FEX_GUEST)
 if(import.dbg_name=="Sysmodule::SysmoduleLoadModule" || import.dbg_name=="Sysmodule::SysmoduleIsLoaded") {
 LoaderAuthority* loader_authority=nullptr;
#if defined(KYTY_FEX_GUEST)
 if(loader_authority_guest) loader_authority=&*loader_authority_guest;
#endif
 if(const char* error=SysmoduleCall(import,call,loader_authority)) {
  g_current_import.store(nullptr); Trace("STOP sysmodule contract: %s returned=0 native_entered=0",error);
  if(import.dbg_name=="Sysmodule::SysmoduleLoadModule" && uint16_t(call.gp[0])==0x115) return loader_stop(error);
  return halt(error);
 }
 sysmodule_call=true;
 }
#endif
  bool close_call=false;
#if defined(KYTY_FEX_GUEST)
 if(import.dbg_name=="LibKernel::close") {
 if(const char* error=CloseCall(import,call)) { g_current_import.store(nullptr); Trace("STOP close contract: %s returned=0",error); return halt(error); }
 close_call=true;
 }
#endif
 bool read_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibKernel::read" || import.dbg_name=="FileSystem::KernelRead") {
   if(const char* error=ReadCall(import,call,rsp)) { g_current_import.store(nullptr); Trace("STOP read contract: %s returned=0",error); return halt(error); }
   read_call=true;
  }
#endif
  bool printf_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibC::libc_printf") {
   if(!import.name.starts_with("hcuQgD53UxM[")) { g_current_import.store(nullptr); return halt("PRINTF_NID"); }
   if(const char* error=PrintfCall(call)) { g_current_import.store(nullptr); Trace("STOP printf contract: %s returned=0",error); return halt(error); }
   printf_call=true;
  }
#endif
  bool map_named_flexible_call=false;
#if defined(KYTY_FEX_GUEST)
  if(anonymous_flexible || import.dbg_name=="Memory::KernelMapNamedFlexibleMemory") {
   if(!map_named_flexible_transaction || !map_named_flexible_hold) { g_current_import.store(nullptr); return halt("MAP_NAMED_FLEXIBLE_BINDING_REFUSED"); }
   if(const char* error=MapNamedFlexibleCall(*map_named_flexible_hold,rsp,call,anonymous_flexible)) { g_current_import.store(nullptr); Trace("STOP MAP_NAMED_FLEXIBLE reason=%s native_entered=0",error); return halt(error); }
   map_named_flexible_call=true;
  }
#endif
  bool snprintf_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibcInternal::snprintf") {
   if(import.name!="eLdDw6l0-bU[LibcInternal_v1][LibcInternal_v1.1][Func]") { g_current_import.store(nullptr); return halt("SNPRINTF_NID"); }
   if(const char* error=SnprintfCall(call)) { g_current_import.store(nullptr); return halt(error); }
   snprintf_call=true;
  }
#endif
  bool localtime_call=false;
  bool calendar_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibC::libc_localtime") {
   if(const char* error=LocaltimeCall(call)) { g_current_import.store(nullptr); Trace("STOP localtime contract: %s returned=0",error); return halt(error); }
   localtime_call=true;
  }
  if(import.dbg_name=="LibC::libc_gmtime") {
   if(import.name!="1mecP7RgI2A[libc_v1][libc_v1.1][Func]") { g_current_import.store(nullptr); return halt("LIBC_GMTIME_NID"); }
   if(const char* error=GmtimeCall(call)) { g_current_import.store(nullptr); Trace("STOP libc gmtime: %s returned=0",error); return halt(error); }
   calendar_call=true;
  }
#endif
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibC::libc_mktime" || import.dbg_name=="LibC::libc_strftime") {
   const bool mktime_call=import.dbg_name=="LibC::libc_mktime";
   if(import.name!=(mktime_call ? "n7AepwR0s34[libc_v1][libc_v1.1][Func]" : "Av3zjWi64Kw[libc_v1][libc_v1.1][Func]")) { g_current_import.store(nullptr); return halt("LIBC_CALENDAR_NID"); }
   if(const char* error=mktime_call ? MktimeCall(call,rsp) : StrftimeCall(call,rsp)) { g_current_import.store(nullptr); Trace("STOP libc calendar: %s returned=0",error); return halt(error); }
   calendar_call=true;
  }
#endif
  bool wall_time_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibC::libc_time") {
   if(const char* error=TimeCall(import,call)) { g_current_import.store(nullptr); Trace("STOP time contract: %s returned=0",error); return halt(error); }
   wall_time_call=true;
  }
#endif
  bool ime_keyboard_call=false;
  if(import.dbg_name=="ImeKeyboardOpen" || import.dbg_name=="ImeUpdate" || import.dbg_name=="ImeKeyboardClose") {
#if defined(KYTY_IME_KEYBOARD_BRIDGE)
   if(const char* error=KeyboardCall(import,call)) { g_current_import.store(nullptr); return halt(error); }
   ime_keyboard_call=true;
#else
   g_current_import.store(nullptr); return halt("IME_KEYBOARD_PREREQUISITES_DISABLED");
#endif
  }
  bool system_param_call=false;
#if defined(KYTY_FEX_GUEST)
  if(const auto* binding=import.id_resolved ? import.plugin_guest : FindPluginHle(import.dbg_name,import.name)) {
   const auto* error=binding->route==PluginHleRoute::UdsProperty ? UdsSetStringCall(import,call,false)
                    : binding->route==PluginHleRoute::JsonString ? JsonStringReadCall(import,call,rsp)
                    : PluginHleCall(*binding,import,call,rsp);
   if(error) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
#endif
#if defined(KYTY_FEX_GUEST)
  if(UmtxBinding(import.dbg_name,import.name,import.signature)) {
   if(const char* error=UmtxCall(call,hle_exit_exception.defer_umtx_eintr)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
  const auto boot_runtime=import.id_resolved ? import.runtime_guest : RuntimeServiceContract(import.dbg_name,import.name,import.signature);
  const bool posix_stat=boot_runtime==RuntimeService::Stat;
  const bool posix_fstat=boot_runtime==RuntimeService::PosixFstat;
  const bool common_file=posix_stat || posix_fstat || boot_runtime==RuntimeService::PosixOpen ||
      boot_runtime==RuntimeService::PosixClose || boot_runtime==RuntimeService::Read;
  const bool skip_stack_registration=boot_runtime==RuntimeService::Sigprocmask ||
      boot_runtime==RuntimeService::InstallExceptionHandler || boot_runtime==RuntimeService::RemoveExceptionHandler ||
      boot_runtime==RuntimeService::RaiseException;
  if(boot_runtime!=RuntimeService::None && !common_file && !skip_stack_registration && !g->child) {
   uint64_t stack=0, size=0;
   if(PthreadGuestStack(&stack,&size)) {
    std::lock_guard registry(child_registry_mutex);
    principal_stack_guest=stack;
    principal_stack_size=size;
   }
  }
  if(boot_runtime!=RuntimeService::None && !common_file) {
   if(const char* error=RuntimeServiceCall(boot_runtime,import,call,rsp)) {
    g_current_import.store(nullptr);
    Trace("STOP BOOT_RUNTIME fn=%s reason=%s",import.dbg_name.c_str(),error);
    return halt(error);
   }
   system_param_call=true;
   // UnwindInfo (hundreds of thousands of calls in a stack-capture burst) reports through its sampled UNWIND_INFO line.
   if(boot_runtime==RuntimeService::UnwindInfo) unwind_exit.Measured(hle_t0);
   else if(!GuestWaitInterruptedForSignal()) Trace("BOOT_RUNTIME_RESULT fn=%s rax=%llx",import.dbg_name.c_str(),(unsigned long long)call.rax);
  }
#else
  [[maybe_unused]] constexpr bool posix_stat=false,posix_fstat=false;
#endif
#if defined(KYTY_FEX_GUEST)
  if(const auto offset=SanitizerTableOffset(import.dbg_name,import.name,import.signature)) {
   const uint64_t page=HeapTraceGuestPage();
   uint64_t host=0;
   if(!page || !HlePointer(page+offset,offset==kSanitizerNewOffset ? kSanitizerNewSize : kSanitizerMallocSize,false,&host)) {
    g_current_import.store(nullptr);
    return halt("SANITIZER_TABLE_STORAGE_REFUSED");
   }
   call.rax=page+offset;
   system_param_call=true;
  }
#endif

  if(import.dbg_name=="Gen5::AgcSuspendPoint" && import.name=="h9z6+0hEydk[Graphics5_v1][Graphics5_v1.1][Func]") {
#if defined(KYTY_FEX_GUEST)
   if(!epoch_guest.top || epoch_guest.nested || epoch_depth_guest!=1 || epoch_exclusive_guest || epoch_released_guest || fiber_child_lock.owns_lock() || fiber_memory_lock.has_value() || !import.adapter || !import.host_function) { g_current_import.store(nullptr); Trace("STOP AGC_SUSPEND_POINT_EPOCH_CONTEXT mutated=0 native_entered=0"); return halt("AGC_SUSPEND_POINT_EPOCH_CONTEXT"); }
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   {
    // Dispatch reaches this route with E only; no R/G or native object mutex is held across the wait or reacquisition.
    EpochBlockGuest epoch; epoch.Release();
    if(!epoch.Released()) { g_current_import.store(nullptr); Trace("STOP AGC_SUSPEND_POINT_EPOCH_RELEASE mutated=0 native_entered=0"); return halt("AGC_SUSPEND_POINT_EPOCH_RELEASE"); }
#if defined(KYTY_FEX_TEST_HOOKS)
    NativeEntry(import.dbg_name);
#endif
    HleAdapterCall(import,&native);
    epoch.Reacquire();
#if defined(KYTY_FEX_TEST_HOOKS)
    EpochPoint(17,0,0); // Fixture witness after E restoration, before the guest result.
#endif
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
#else
   g_current_import.store(nullptr); Trace("STOP AGC_SUSPEND_POINT_EPOCH_UNAVAILABLE mutated=0 native_entered=0"); return halt("AGC_SUSPEND_POINT_EPOCH_UNAVAILABLE");
#endif
  }
#if !defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="::Libs::SaveData::SaveDataSyncSaveDataMemory") { g_current_import.store(nullptr); return halt("SAVE_SYNC_DISABLED"); }
  if(import.dbg_name=="ConvertKeycode::ConvertKeycodeGetImeKeyboardType") { g_current_import.store(nullptr); return halt("CONVERT_KEYBOARD_TYPE_DISABLED"); }
  if(import.dbg_name=="Controller::PadGetTriggerEffectState") { g_current_import.store(nullptr); return halt("PAD_TRIGGER_STATE_DISABLED"); }
  if(import.dbg_name=="Controller::PadSetTriggerEffect") { g_current_import.store(nullptr); return halt("PAD_TRIGGER_EFFECT_DISABLED"); }
  if(import.dbg_name=="Controller::PadSetVibration") { g_current_import.store(nullptr); return halt("PAD_VIBRATION_DISABLED"); }
  if(import.dbg_name=="Controller::PadSetLightBar") { g_current_import.store(nullptr); return halt("PAD_LIGHT_BAR_DISABLED"); }
  if(import.dbg_name=="Controller::PadRead") { g_current_import.store(nullptr); return halt("PAD_READ_DISABLED"); }
  if(import.dbg_name=="Mouse::MouseRead") { g_current_import.store(nullptr); return halt("MOUSE_READ_DISABLED"); }
  if(import.dbg_name=="Controller::PadGetControllerInformation") { g_current_import.store(nullptr); return halt("PAD_INFO_DISABLED"); }
#endif
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="Gen5::AgcGetRegisterDefaults2" || import.dbg_name=="Gen5::AgcGetRegisterDefaults2Internal") {
   if(const char* error=AgcRegisterDefaultsCall(import,call)) { g_current_import.store(nullptr); Trace("AGC_DEFAULTS_REFUSED reason=%s",error); return halt(error); }
   system_param_call=true;
  }
#endif
#if !defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="Gen5::AgcGetRegisterDefaults2" || import.dbg_name=="Gen5::AgcGetRegisterDefaults2Internal") { g_current_import.store(nullptr); return halt("AGC_DEFAULTS_PREREQUISITES_DISABLED"); }
#endif
  if(import.dbg_name=="Gen5::AgcGetIsTrinityMode") {
#if defined(KYTY_FEX_GUEST)
   const uint64_t destination=call.gp[0];
   if(const char* error=InitMemoryEffect(destination,1,false,0,true,[&]() -> const char* {
    uint64_t host=0;
    if(!Libs::LibKernel::Memory::CheckGuestWrite(destination,1) || !HlePointer(destination,1,true,&host)) return "AGC_TRINITY_OUTPUT";
    uint8_t value=0xa5;
    SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[0]=reinterpret_cast<uint64_t>(&value);
#if defined(KYTY_FEX_TEST_HOOKS)
    NativeEntry(import.dbg_name);
#endif
    HleAdapterCall(import,&native);
    if(native.unsupported) return native.unsupported;
    if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&value),1)!=KERN_SUCCESS) return "AGC_TRINITY_COPY";
    call.rax=native.rax; call.unsupported=native.unsupported;
    return nullptr;
   })) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
#else
   g_current_import.store(nullptr); return halt("AGC_TRINITY_PREREQUISITES_DISABLED");
#endif
  }
  if(import.dbg_name=="Gen5::AgcInit") {
   if(uint32_t(call.gp[1])!=13) { g_current_import.store(nullptr); return halt("AGC_INIT_VERSION"); }
#if defined(KYTY_FEX_GUEST)
   if(const char* error=InitContextGuest()) { g_current_import.store(nullptr); return halt(error); }
#else
   g_current_import.store(nullptr); return halt("AGC_INIT_PREREQUISITES_DISABLED");
#endif
   // The pinned native only logs state bits; it never accesses or retains that guest address.
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
#if defined(KYTY_FEX_TEST_HOOKS)
   NativeEntry(import.dbg_name);
#endif
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
  if(AgcCreateInterpolantMapping2Binding(import.dbg_name,import.name,import.signature)) {
   if(const char* error=AgcCreateInterpolantMapping2Call(call,rsp)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
  if(RtcGetCurrentTickBinding(import.dbg_name,import.name,import.signature)) {
   using Libs::LibRtc::Rtc::RtcTick;
   const auto invoke=[&](RtcTick* tick) -> const char* {
    SysvCall native=call;
    native.memory_base=0; native.guest_args=false;
    native.gp[0]=reinterpret_cast<uint64_t>(tick);
    HleAdapterCall(import,&native);
    if(native.unsupported) return native.unsupported;
    call.rax=native.rax;
    return nullptr;
   };
   if(const char* error=FixedHleOutput<RtcTick>(call.gp[0],rsp,call,invoke)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
  if(AjmInitializeBinding(import.dbg_name,import.name,import.signature)) {
   using Libs::Audio::Ajm::AjmInitialize;
   static_assert(std::is_same_v<decltype(&AjmInitialize),int (KYTY_SYSV_ABI *)(int64_t,uint32_t*)>);
   if(!call.gp[1]) { g_current_import.store(nullptr); return halt("AJM_INITIALIZE_NULL_CONTEXT"); }
   const auto invoke=[&](uint32_t* context) {
    SetSysvResult(&call,AjmInitialize(int64_t(call.gp[0]),context));
    return nullptr;
   };
   if(const char* error=FixedHleOutput<uint32_t>(call.gp[1],rsp,call,invoke)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
  if(AjmModuleRegisterBinding(import.dbg_name,import.name,import.signature)) {
   using Libs::Audio::Ajm::AjmModuleRegister;
   static_assert(std::is_same_v<decltype(&AjmModuleRegister),int (KYTY_SYSV_ABI *)(uint32_t,uint32_t,int64_t)>);
   SetSysvResult(&call,AjmModuleRegister(uint32_t(call.gp[0]),uint32_t(call.gp[1]),int64_t(call.gp[2])));
   system_param_call=true;
  }
  if(AjmBatchInitializeBinding(import.dbg_name,import.name,import.signature)) {
   using namespace Libs::Audio::Ajm;
   static_assert(std::is_same_v<decltype(&AjmBatchInitialize),int (KYTY_SYSV_ABI *)(void*,size_t,AjmBatchInfo*)>);
   static_assert(sizeof(AjmBatchInfo)==40 && alignof(AjmBatchInfo)==8 && offsetof(AjmBatchInfo,buffer)==0 && offsetof(AjmBatchInfo,offset)==8 && offsetof(AjmBatchInfo,size)==16 && offsetof(AjmBatchInfo,last_good_job)==24 && offsetof(AjmBatchInfo,last_good_job_ra)==32);
   const auto buffer=call.gp[0],size=call.gp[1],out=buffer ? call.gp[2] : 0;
   if(out && !Common::GuestMemory::Valid(buffer,std::max<uint64_t>(size,1))) { g_current_import.store(nullptr); return halt("AJM_BATCH_BUFFER_BOUNDS"); }
   const auto invoke=[&](AjmBatchInfo* info) {
    SetSysvResult(&call,AjmBatchInitialize(reinterpret_cast<void*>(buffer),size,info));
    return nullptr;
   };
   if(const char* error=FixedHleOutput<AjmBatchInfo>(out,rsp,call,invoke)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
#endif
  if(const auto* video=FindVideoOutBinding(import.dbg_name)) {
   if(const char* error=VideoOutCall(video->service,import,call,rsp)) {
    g_current_import.store(nullptr);
    Trace("STOP VIDEO_OUT_BRIDGE fn=%s reason=%s",import.dbg_name.c_str(),error);
    return halt(error);
   }
   system_param_call=true;
  }
  if(AgcDriverSetTFRingBinding(import.dbg_name,import.name,import.signature)) {
   static_assert(std::is_same_v<decltype(&Libs::Graphics::AgcDriver::AgcDriverSetTFRing),int (KYTY_SYSV_ABI *)(const volatile void*,uint32_t)>);
   // The setter retains only address bits. Serialize concurrent FEX writes to the native ring state.
   static std::mutex tf_ring_mutex;
   std::lock_guard lock(tf_ring_mutex);
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
#if defined(KYTY_FEX_TEST_HOOKS)
   NativeEntry(import.dbg_name);
#endif
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(AgcDriverSetHsOffchipParamBinding(import.dbg_name,import.name,import.signature)) {
   static_assert(std::is_same_v<decltype(&Libs::Graphics::AgcDriver::AgcDriverSetHsOffchipParam),int (KYTY_SYSV_ABI *)(uint64_t,uint64_t,uint64_t)>);
   // Serialize the three metadata writes across FEX callers.
   static std::mutex hs_offchip_mutex;
   std::lock_guard lock(hs_offchip_mutex);
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
#if defined(KYTY_FEX_TEST_HOOKS)
   NativeEntry(import.dbg_name);
#endif
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
#endif
  if(import.dbg_name=="VideoOut::VideoOutOpen") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[3]=0;
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Http::HttpsSetSslCallback" || import.dbg_name=="Rudp::RudpInit" || import.dbg_name=="Rudp::RudpSetEventHandler" || import.dbg_name=="LibNpGameIntent::NpGameIntentInitialize" || import.dbg_name=="Font::FontSupportSystemFonts" || import.dbg_name=="Font::FontSupportExternalFonts" || import.dbg_name=="Font::FontAttachDeviceCacheBuffer" || import.dbg_name=="Mouse::MouseOpen" || import.dbg_name=="Controller::PadOpen" || import.dbg_name=="Share::ShareRegisterContentEventCallback" || import.dbg_name=="LibJson2::JsonInitializerInitializeV1" || import.dbg_name=="LibJson2::JsonInitializerSetGlobalNullAccessCallback") {
   // HttpsSetSslCallback retains opaque guest callback/arg bits in host slots and inherited copies, never reads/dereferences/invokes them; future invocation requires the guest callback bridge and lifetime review. Preserve native id validation/result.
   // JsonInitializerInitializeV1 and JsonInitializerSetGlobalNullAccessCallback only log their pointer arguments as integers, then return 0; all stay opaque guest bits, no callback is invoked or retained.
   // ShareRegisterContentEventCallback callback and user_data are only printed, never called, read or retained (opaque guest bits). PadOpen and MouseOpen param is only printed (user_id/type/index are scalars the same adapter reads as their low 32 bits); RudpInit mem_pool, NpGameIntentInitialize init_param and the library (a registry token) of FontSupportSystemFonts/FontSupportExternalFonts/FontAttachDeviceCacheBuffer are only printed (ExternalFonts font_max/formats and AttachDeviceCacheBuffer size are plain scalars the same adapter reads as their low 32 bits; the AttachDeviceCacheBuffer buffer is an opaque guest pointer native never reads or writes); RudpSetEventHandler stores handler/arg as guest bits in host slots never read or called. Pass them unbiased.
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontMemoryInit") {
   // Native writes the 64-byte FontMemory and copies address/mem_interface/mspace/callback/object without touching them: those five stay guest bits, only the writable output is translated. destroy_object is the first stack slot, read once into stack0 (memory_base 0 would make the adapter read the guest address as a host one).
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   uint64_t slot=0;
   if(!HlePointer(call.stack_args,8,false,&slot)) { Trace("FONT_MEMORY_INIT_REFUSED reason=FONT_MEMORY_INIT_STACK font_memory=%llx stack=%llx",(unsigned long long)call.gp[0],(unsigned long long)call.stack_args); return halt("FONT_MEMORY_INIT_STACK"); }
   std::memcpy(&native.stack0,reinterpret_cast<const void*>(slot),8); native.has_stack0=true;
   if(call.gp[0]!=0 && !HlePointer(call.gp[0],64,true,&native.gp[0])) { Trace("FONT_MEMORY_INIT_REFUSED reason=FONT_MEMORY_INIT_OUTPUT font_memory=%llx stack=%llx",(unsigned long long)call.gp[0],(unsigned long long)call.stack_args); return halt("FONT_MEMORY_INIT_OUTPUT"); }
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="PlayGo::PlayGoOpen") {
   // Native writes *out_handle only on success and only compares param with NULL: the 4-byte aligned output is translated, param stays unbiased guest bits. NULL out_handle reaches native (BAD_POINTER).
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   if(call.gp[0]!=0 && (call.gp[0]%alignof(int)!=0 || !HlePointer(call.gp[0],sizeof(int),true,&native.gp[0]))) { Trace("PLAYGO_OPEN_REFUSED reason=PLAYGO_OPEN_OUTPUT out_handle=%llx param=%llx",(unsigned long long)call.gp[0],(unsigned long long)call.gp[1]); return halt("PLAYGO_OPEN_OUTPUT"); }
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="AudioOut2::AudioOut2ContextResetParam") {
   if(const char* error=AudioOut2ResetParamCall(import,call)) { g_current_import.store(nullptr); Trace("AUDIOOUT2_RESET_PARAM_REFUSED reason=%s params=%llx mutated=0 native_entered=0",error,(unsigned long long)call.gp[0]); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="AudioOut2::AudioOut2ContextQueryMemory") {
   uint64_t size=0;
   if(const char* error=AudioOut2QueryMemoryCall(import,call,&size)) { g_current_import.store(nullptr); Trace("AUDIOOUT2_QUERY_MEMORY_REFUSED reason=%s params=%llx memory_size=%llx mutated=0 native_entered=0",error,(unsigned long long)call.gp[0],(unsigned long long)call.gp[1]); return halt(error); }
   system_param_call=true;
  }
#if defined(KYTY_FEX_GUEST)
  const bool propagation_query=import.dbg_name=="LibAudioPropagation::AudioPropagationSystemQueryMemory";
  const bool propagation_create=import.dbg_name=="LibAudioPropagation::AudioPropagationSystemCreate";
  const bool propagation_material=import.dbg_name=="LibAudioPropagation::AudioPropagationSystemRegisterMaterial";
  const bool propagation_rays=import.dbg_name=="LibAudioPropagation::AudioPropagationSystemGetRays";
  if(propagation_query || propagation_create || propagation_material || propagation_rays || import.dbg_name=="LibAudioPropagation::AudioPropagationRoomCreate") {
   const size_t output_index=propagation_create || propagation_material || propagation_rays ? 2 : 1;
   const unsigned bytes=propagation_query ? 48 : propagation_rays ? 4 : 8;
   const auto out=call.gp[output_index];
   const char* operation=propagation_query ? "QUERY_MEMORY" : propagation_create ? "SYSTEM_CREATE" : propagation_material ? "REGISTER_MATERIAL" : propagation_rays ? "GET_RAYS" : "ROOM_CREATE";
   if(const char* error=AudioPropagationOutputCall(import,call,rsp,output_index,bytes)) { g_current_import.store(nullptr); Trace("AUDIO_PROPAGATION_%s_REFUSED reason=%s out=%llx mutated=0 native_entered=0",operation,error,(unsigned long long)out); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="LibAudioPropagation::AudioPropagationSystemSetAttributes") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=0;
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported;
   system_param_call=true;
  }
#endif
  if(import.dbg_name=="AudioOut2::AudioOut2UserCreate") {
   uint64_t handle=0; AudioOut2OutputTrace t;
   if(const char* error=AudioOut2UserCreateCall(import,call,&handle,&t)) { g_current_import.store(nullptr); Trace("AUDIOOUT2_USER_CREATE_REFUSED reason=%s user_id=%x handle_ptr=%llx guest_written=0 native_entered=%d handle=%llx rollback_attempted=%d rolled_back=%d rollback_result=%x epoch_released=%d held=%x",error,uint32_t(call.gp[0]),(unsigned long long)call.gp[1],int(t.native_entered),(unsigned long long)handle,int(t.rollback_attempted),int(t.rolled_back),uint32_t(t.rollback_result),int(t.epoch_released),t.held); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="AudioOut2::AudioOut2PortGetState") {
   alignas(uint64_t) std::byte cell[64]={}; AudioOut2OutputTrace t;
   if(const char* error=AudioOut2PortGetStateCall(import,call,cell,&t)) { g_current_import.store(nullptr); Trace("AUDIOOUT2_PORT_GET_STATE_REFUSED reason=%s port=%llx state=%llx guest_written=0 native_entered=%d epoch_released=%d held=%x",error,(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],int(t.native_entered),int(t.epoch_released),t.held); return halt(error); }
   uint16_t output=0,reroute=0; int16_t volume=0; uint32_t flags=0; std::memcpy(&output,cell,2); std::memcpy(&volume,cell+4,2); std::memcpy(&reroute,cell+6,2); std::memcpy(&flags,cell+8,4);
   system_param_call=true;
  }
  if(import.dbg_name=="AudioOut2::AudioOut2ContextGetQueueLevel") {
   uint32_t cells[2]={}; AudioOut2OutputTrace t;
   if(const char* error=AudioOut2QueueLevelCall(import,call,cells,&t)) { g_current_import.store(nullptr); Trace("AUDIOOUT2_QUEUE_LEVEL_REFUSED reason=%s ctx=%llx queue=%llx available=%llx queue_written=%u available_written=%u native_entered=%d epoch_released=%d held=%x",error,(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],(unsigned long long)call.gp[2],t.written&1u,(t.written>>1)&1u,int(t.native_entered),int(t.epoch_released),t.held); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="AudioOut2::AudioOut2GetSpeakerInfo") {
   alignas(uint32_t) std::byte cell[80]={};
   if(const char* error=AudioOut2GetSpeakerInfoCall(import,call,cell)) { g_current_import.store(nullptr); Trace("AUDIOOUT2_SPEAKER_INFO_REFUSED reason=%s info=%llx flags=%x mutated=0 native_entered=0",error,(unsigned long long)call.gp[0],uint32_t(call.gp[1])); return halt(error); }
   uint32_t available=0,flags=0; int16_t az0=0,el0=0,az1=0,el1=0; std::memcpy(&available,cell+4,4); std::memcpy(&flags,cell+8,4); std::memcpy(&az0,cell+16,2); std::memcpy(&el0,cell+18,2); std::memcpy(&az1,cell+20,2); std::memcpy(&el1,cell+22,2);
   Trace("AUDIOOUT2_SPEAKER_INFO_RESULT result=%x info=%llx flags_arg=%x type=%u available_bits=%x flags=%x angle0=%d,%d angle1=%d,%d",uint32_t(call.rax),(unsigned long long)call.gp[0],uint32_t(call.gp[1]),unsigned(uint8_t(cell[0])),available,flags,int(az0),int(el0),int(az1),int(el1));
   system_param_call=true;
  }
  if(import.dbg_name=="AudioOut2::AudioOut2ContextAdvance" || import.dbg_name=="AudioOut2::AudioOut2ContextPush") {
   const bool push=import.dbg_name=="AudioOut2::AudioOut2ContextPush";
   Libs::Audio::AudioInternal::OutputControl control; control.stopping=AudioOut2Stopping;
   Libs::Audio::AudioInternal::OutputReport report;
   unsigned held=0xff; bool released=false; uint64_t native_us=0;
   {
#if defined(KYTY_FEX_GUEST)
    EpochBlockGuest epoch; epoch.Release(); released=epoch.Released();
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
    held=lock_ranks|(memory_depth ? 4u : 0u);
    if(audio_phase_hook) audio_phase_hook(push ? 18 : 19,0,call.gp[0],uint32_t(call.gp[1]));
#endif
    const auto native_start=std::chrono::steady_clock::now();
    if(push) call.rax=uint32_t(Libs::Audio::AudioOut2::AudioOut2ContextPushControlled(call.gp[0],uint32_t(call.gp[1]),control,report));
    else { SysvCall native=call; native.memory_base=0; native.guest_args=false; HleAdapterCall(import,&native); call.rax=native.rax; call.unsupported=native.unsupported; }
    native_us=uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-native_start).count());
   }
   if(AudioOut2Stopping() && !report.reason) report.Fail("AUDIOOUT2_TRANSPORT_ABORTED",true);
   char object_mode[96]={};
   if(report.reason && std::strcmp(report.reason,"AUDIOOUT2_PUSH_OBJECT_MODE")==0) std::snprintf(object_mode,sizeof(object_mode)," refused_object_handle=%llx refused_object_mode=%u",(unsigned long long)report.refused_object_handle,report.refused_object_mode);
   char first_refusal[1024]={};
   if(report.first_reason) std::snprintf(first_refusal,sizeof(first_refusal)," first_reason=%s first_file=%s first_line=%u first_kind=%s first_clock_valid=%d first_now_us=%llu first_deadline_valid=%d first_deadline_us=%llu",report.first_reason,report.first_file,report.first_line,report.first_kind,int(report.first_clock_valid),(unsigned long long)report.first_now_us,int(report.first_deadline_valid),(unsigned long long)report.first_deadline_us);
   if(report.reason) { g_current_import.store(nullptr); return halt(report.reason); }
   system_param_call=true;
  }
  if(import.dbg_name=="AudioOut2::AudioOut2ContextCreate") {
   // The six fields come from the host copy native used (the guest may rewrite params after ResetParam); no guest byte is written on any refusal.
   AudioOut2CreateTrace t {};
   if(const char* error=AudioOut2ContextCreateCall(import,call,&t)) { g_current_import.store(nullptr); Trace("AUDIOOUT2_CONTEXT_CREATE_REFUSED reason=%s params=%llx buffer=%llx size=%llx ctx=%llx mutated=0 native_entered=%d result=%x handle=%llx rolled_back=%d native_us=%llu epoch_released=%d max_object_ports=%u",error,(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],(unsigned long long)call.gp[2],(unsigned long long)call.gp[3],int(t.native_entered),t.result,(unsigned long long)t.handle,int(t.rolled_back),(unsigned long long)t.native_us,int(t.epoch_released),t.fields[1]); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="AudioOut2::AudioOut2PortCreate") {
   // The fields come from the host copy native used; no guest byte is written on any refusal.
   AudioOut2PortTrace t {};
   if(const char* error=AudioOut2PortCreateCall(import,call,&t)) { g_current_import.store(nullptr); Trace("AUDIOOUT2_PORT_CREATE_REFUSED reason=%s ctx=%llx params=%llx port=%llx mutated=0 native_entered=%d result=%x handle=%llx rolled_back=%d native_us=%llu epoch_released=%d",error,(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],(unsigned long long)call.gp[2],int(t.native_entered),t.result,(unsigned long long)t.handle,int(t.rolled_back),(unsigned long long)t.native_us,int(t.epoch_released)); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="AudioOut2::AudioOut2PortSetAttributes") {
   // Bounded witness, no PCM bytes. A native allocation refusal can leave partial gains/ambisonics effects.
   AudioOut2AttributesTrace t {};
   const char* error=AudioOut2PortSetAttributesCall(import,call,&t);
   char entries[160]={}; for(unsigned i=0,n=0;i<t.shown;++i) n+=std::snprintf(entries+n,sizeof(entries)-n,"%s%x:%llx",i ? "," : "",t.ids[i],(unsigned long long)t.sizes[i]);
   if(error) { g_current_import.store(nullptr); Trace("AUDIOOUT2_PORT_SET_ATTRIBUTES_REFUSED reason=%s port=%llx attrs=%llx num=%u entries=%s native_effects_possible=%d native_entered=%d result=%x port_known=%d pcm_data=%llx",error,(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],uint32_t(call.gp[2]),entries,int(t.native_entered),int(t.native_entered),t.result,int(t.port_known),(unsigned long long)t.pcm_data); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="FontFt::FontSelectLibraryFt" || import.dbg_name=="FontFt::FontSelectRendererFt") {
   // Preserve the native static update without publishing its host address; creation retains only the opaque token.
   const bool renderer=import.dbg_name=="FontFt::FontSelectRendererFt";
   const uint64_t token=renderer ? kFontRendererSelectionToken : kFontLibrarySelectionToken;
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   HleAdapterCall(import,&native);
   call.rax=token; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontCreateLibraryWithEdition") {
   // Native allocates a host LibraryState {memory, edition} and writes its address to *library: it runs on a host cell, the guest slot gets a registry token. memory and selection are never read by native (memory is retained as given): unbiased guest bits. NULL library keeps native -1 with no allocation.
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   uint64_t slot=0; void* cell=nullptr;
   if(call.gp[3]!=0) {
    if(!HlePointer(call.gp[3],8,true,&slot)) { Trace("FONT_CREATE_LIBRARY_REFUSED reason=FONT_CREATE_LIBRARY_OUTPUT memory=%llx selection=%llx edition=%llx library=%llx",(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],(unsigned long long)call.gp[2],(unsigned long long)call.gp[3]); return halt("FONT_CREATE_LIBRARY_OUTPUT"); }
    native.gp[3]=reinterpret_cast<uint64_t>(&cell);
   }
   HleAdapterCall(import,&native);
   uint64_t token=0;
   if(cell!=nullptr) {
    std::lock_guard lock(font_library_mutex);
    token=++next_font_library;
    font_libraries.emplace(token,cell);
    std::memcpy(reinterpret_cast<void*>(slot),&token,sizeof(token));
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontCreateRendererWithEdition") {
   // Native retains both opaque inputs; only its host-local output is replaced by a guest token.
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   uint64_t slot=0; void* cell=nullptr;
   if(call.gp[3]!=0) {
    if(!HlePointer(call.gp[3],8,true,&slot)) { Trace("FONT_CREATE_RENDERER_REFUSED reason=FONT_CREATE_RENDERER_OUTPUT memory=%llx selection=%llx edition=%llx renderer=%llx",(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],(unsigned long long)call.gp[2],(unsigned long long)call.gp[3]); return halt("FONT_CREATE_RENDERER_OUTPUT"); }
    native.gp[3]=reinterpret_cast<uint64_t>(&cell);
   }
   HleAdapterCall(import,&native);
   uint64_t token=0;
   if(native.unsupported==nullptr && native.rax==0 && cell!=nullptr) {
    std::lock_guard lock(font_renderer_mutex);
    token=++next_font_renderer;
    font_renderers.emplace(token,cell);
    std::memcpy(reinterpret_cast<void*>(slot),&token,sizeof(token));
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontOpenFontSet" || import.dbg_name=="Font::FontOpenFontMemory") {
   const bool memory_open=import.dbg_name=="Font::FontOpenFontMemory";
   // Memory borrows translated readable bytes; Set retains zero-extent detail bits. Neither path resolves library bits.
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   uint64_t slot=0; void* cell=nullptr;
   if(call.gp[4]!=0) {
    if(!HlePointer(call.gp[4],8,true,&slot)) { Trace("%s_REFUSED reason=%s library=%llx arg1=%llx arg2=%x detail=%llx handle=%llx",memory_open ? "FONT_OPEN_MEMORY" : "FONT_OPEN_SET",memory_open ? "FONT_OPEN_MEMORY_OUTPUT" : "FONT_OPEN_SET_OUTPUT",(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],uint32_t(call.gp[2]),(unsigned long long)call.gp[3],(unsigned long long)call.gp[4]); return halt(memory_open ? "FONT_OPEN_MEMORY_OUTPUT" : "FONT_OPEN_SET_OUTPUT"); }
    if(memory_open && call.gp[1]!=0 && uint32_t(call.gp[2])>=12 && !HlePointer(call.gp[1],uint32_t(call.gp[2]),false,&native.gp[1])) { Trace("FONT_OPEN_MEMORY_REFUSED reason=FONT_OPEN_MEMORY_DATA library=%llx data=%llx size=%x detail=%llx handle=%llx",(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],uint32_t(call.gp[2]),(unsigned long long)call.gp[3],(unsigned long long)call.gp[4]); return halt("FONT_OPEN_MEMORY_DATA"); }
    native.gp[4]=reinterpret_cast<uint64_t>(&cell);
   }
   HleAdapterCall(import,&native);
   uint64_t token=0;
   if(cell!=nullptr) {
    std::lock_guard lock(font_handle_mutex);
    token=++next_font_handle;
    font_handles.emplace(token,FontHandleEntry{cell,memory_open ? call.gp[1] : call.gp[3],memory_open ? uint32_t(call.gp[2]) : 0});
    std::memcpy(reinterpret_cast<void*>(slot),&token,sizeof(token));
   }
   if(memory_open) Trace("FONT_OPEN_MEMORY library=%llx data=%llx size=%x detail=%llx handle=%llx token=%llx result=%d",(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],uint32_t(call.gp[2]),(unsigned long long)call.gp[3],(unsigned long long)call.gp[4],(unsigned long long)token,int(int32_t(native.rax)));
   else Trace("FONT_OPEN_SET library=%llx type=%x mode=%x detail=%llx handle=%llx token=%llx result=%d",(unsigned long long)call.gp[0],uint32_t(call.gp[1]),uint32_t(call.gp[2]),(unsigned long long)call.gp[3],(unsigned long long)call.gp[4],(unsigned long long)token,int(int32_t(native.rax)));
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontOpenFontInstance") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   uint64_t slot=0; void* cell=nullptr;
   std::lock_guard lock(font_handle_mutex);
   FontHandleEntry source{nullptr,call.gp[1],0};
   if(call.gp[2]!=0) {
    if(!HlePointer(call.gp[2],8,true,&slot)) return halt("FONT_OPEN_INSTANCE_OUTPUT");
    if(call.gp[0]!=0) {
     const auto it=font_handles.find(call.gp[0]);
     if(it==font_handles.end()) return halt("FONT_OPEN_INSTANCE_SOURCE");
     source=it->second;
     uint64_t data_host=0;
     if(source.guest_data!=0 && source.size>=12 && !HlePointer(source.guest_data,source.size,false,&data_host)) return halt("FONT_OPEN_INSTANCE_DATA");
     native.gp[0]=reinterpret_cast<uint64_t>(source.host);
    }
    native.gp[2]=reinterpret_cast<uint64_t>(&cell);
   }
   HleAdapterCall(import,&native);
   uint64_t token=0;
   if(native.unsupported==nullptr && native.rax==0 && cell!=nullptr) {
    token=++next_font_handle;
    font_handles.emplace(token,FontHandleEntry{cell,source.guest_data,source.size});
    std::memcpy(reinterpret_cast<void*>(slot),&token,sizeof(token));
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontUnbindRenderer") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   {
    std::lock_guard lock(font_handle_mutex);
    if(call.gp[0]!=0) {
     const auto it=font_handles.find(call.gp[0]);
     if(it==font_handles.end()) return halt("FONT_UNBIND_RENDERER_FONT");
     native.gp[0]=reinterpret_cast<uint64_t>(it->second.host);
    }
    HleAdapterCall(import,&native);
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontBindRenderer") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   {
    std::lock_guard lock(font_handle_mutex);
    if(call.gp[0]!=0) {
     const auto it=font_handles.find(call.gp[0]);
     if(it==font_handles.end()) return halt("FONT_BIND_RENDERER_FONT");
     native.gp[0]=reinterpret_cast<uint64_t>(it->second.host);
     if(call.gp[1]!=0) {
      std::lock_guard renderer_lock(font_renderer_mutex);
      const auto it=font_renderers.find(call.gp[1]);
      if(it==font_renderers.end()) return halt("FONT_BIND_RENDERER_RENDERER");
      native.gp[1]=reinterpret_cast<uint64_t>(it->second);
     }
    }
    HleAdapterCall(import,&native);
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontSetScalePixel" || import.dbg_name=="Font::FontSetEffectSlant" || import.dbg_name=="Font::FontSetEffectWeight" || import.dbg_name=="Font::FontSetupRenderScalePixel" || import.dbg_name=="Font::FontSetupRenderEffectSlant" || import.dbg_name=="Font::FontSetupRenderEffectWeight") {
   const bool render_weight=import.dbg_name=="Font::FontSetupRenderEffectWeight",render_slant=import.dbg_name=="Font::FontSetupRenderEffectSlant",slant=render_slant || import.dbg_name=="Font::FontSetEffectSlant",weight=render_weight || import.dbg_name=="Font::FontSetEffectWeight",render_scale=import.dbg_name=="Font::FontSetupRenderScalePixel";
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   {
    std::lock_guard lock(font_handle_mutex);
    if(call.gp[0]!=0) {
     const auto it=font_handles.find(call.gp[0]);
     if(it==font_handles.end()) return halt(render_weight ? "FONT_RENDER_EFFECT_WEIGHT_FONT" : render_slant ? "FONT_RENDER_EFFECT_SLANT_FONT" : render_scale ? "FONT_RENDER_SCALE_PIXEL_FONT" : weight ? "FONT_SET_EFFECT_WEIGHT_FONT" : slant ? "FONT_SET_EFFECT_SLANT_FONT" : "FONT_SET_SCALE_PIXEL_FONT");
     native.gp[0]=reinterpret_cast<uint64_t>(it->second.host);
    }
    HleAdapterCall(import,&native);
   }
   if(weight) Trace("%s font=%llx x_bits=%x y_bits=%x mode=%x result=%d",render_weight ? "FONT_RENDER_EFFECT_WEIGHT" : "FONT_SET_EFFECT_WEIGHT",(unsigned long long)call.gp[0],uint32_t(call.xmm[0][0]),uint32_t(call.xmm[1][0]),uint32_t(call.gp[1]),int(int32_t(native.rax)));
   else if(slant) Trace("%s font=%llx slant_bits=%x result=%d",render_slant ? "FONT_RENDER_EFFECT_SLANT" : "FONT_SET_EFFECT_SLANT",(unsigned long long)call.gp[0],uint32_t(call.xmm[0][0]),int(int32_t(native.rax)));
   else Trace("%s font=%llx w_bits=%x h_bits=%x result=%d",render_scale ? "FONT_RENDER_SCALE_PIXEL" : "FONT_SET_SCALE_PIXEL",(unsigned long long)call.gp[0],uint32_t(call.xmm[0][0]),uint32_t(call.xmm[1][0]),int(int32_t(native.rax)));
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="Font::FontRenderCharGlyphImageHorizontal") {
   using namespace Libs::Font;
   static_assert(sizeof(FontRenderSurface)==128 && alignof(FontRenderSurface)==8 && offsetof(FontRenderSurface,buffer)==0 && offsetof(FontRenderSurface,width_byte)==8 && offsetof(FontRenderSurface,pixel_size_byte)==12 && offsetof(FontRenderSurface,width)==16 && offsetof(FontRenderSurface,height)==20 && offsetof(FontRenderSurface,scissor)==24 && offsetof(FontRenderSurface,system_use)==40);
   static_assert(sizeof(FontGlyphMetrics)==32 && alignof(FontGlyphMetrics)==4 && offsetof(FontGlyphMetrics,horizontal)==8 && offsetof(FontGlyphMetrics,vertical)==20);
   static_assert(sizeof(FontTransImage)==24 && alignof(FontTransImage)==8 && offsetof(FontTransImage,address)==0 && offsetof(FontTransImage,width_byte)==8 && offsetof(FontTransImage,image_width)==12 && offsetof(FontTransImage,image_height)==16);
   static_assert(sizeof(FontSurfaceImage)==16 && offsetof(FontSurfaceImage,address)==0 && offsetof(FontSurfaceImage,width_byte)==8 && offsetof(FontSurfaceImage,pixel_size_byte)==12 && offsetof(FontSurfaceImage,pixel_format)==13);
   static_assert(sizeof(FontRenderResult)==64 && alignof(FontRenderResult)==8 && offsetof(FontRenderResult,trans_image)==0 && offsetof(FontRenderResult,surface_image)==8 && offsetof(FontRenderResult,update_rect)==24 && offsetof(FontRenderResult,image_metrics)==40 && sizeof(FontGlyphImageMetrics)==24);
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   std::lock_guard lock(font_handle_mutex);
   if(call.gp[0]!=0) {
    const auto it=font_handles.find(call.gp[0]);
    if(it==font_handles.end()) return halt("FONT_RENDER_IMAGE_FONT");
    auto& font=it->second;
    uint64_t data=0,surface_host=0,metrics_host=0,result_host=0,buffer_host=0,buffer_guest=0,buffer_size=0,projection_host=0;
    if(font.guest_data!=0 && font.size>=12 && !HlePointer(font.guest_data,font.size,false,&data)) return halt("FONT_RENDER_IMAGE_DATA");
    FontRenderSurface surface{}; FontGlyphMetrics metrics{}; FontRenderResult result{}; uint8_t result_padding[2]{};
    if(call.gp[2]!=0) {
     if(!HlePointer(call.gp[2],sizeof(surface),false,&surface_host)) return halt("FONT_RENDER_IMAGE_SURFACE");
     std::memcpy(&surface,reinterpret_cast<const void*>(surface_host),sizeof(surface));
     buffer_guest=reinterpret_cast<uint64_t>(surface.buffer);
    }
    if(call.gp[3]!=0 && !HlePointer(call.gp[3],sizeof(metrics),true,&metrics_host)) return halt("FONT_RENDER_IMAGE_METRICS");
    if(call.gp[4]!=0) {
     if(!HlePointer(call.gp[4],sizeof(result),true,&result_host)) return halt("FONT_RENDER_IMAGE_RESULT");
     std::memcpy(&result,reinterpret_cast<const void*>(result_host),sizeof(result));
     std::memcpy(result_padding,reinterpret_cast<const uint8_t*>(&result)+22,2);
    }
    const bool drawing=surface_host!=0 && buffer_guest!=0 && surface.width>0 && surface.height>0 && surface.width_byte>0 && surface.pixel_size_byte>0;
    if(drawing) {
     const uint64_t row=uint64_t(surface.width)*unsigned(surface.pixel_size_byte),last_row=uint64_t(surface.height-1)*unsigned(surface.width_byte),last_pixel=uint64_t(surface.width-1)*unsigned(surface.pixel_size_byte);
     if(last_row>INT32_MAX || last_pixel>INT32_MAX || row>UINT64_MAX-last_row) return halt("FONT_RENDER_IMAGE_SURFACE_ARITHMETIC");
     buffer_size=last_row+row;
     if(!HlePointer(buffer_guest,buffer_size,true,&buffer_host)) return halt("FONT_RENDER_IMAGE_BUFFER");
     surface.buffer=reinterpret_cast<void*>(buffer_host);
    }
    struct Interval { uint64_t at,size; bool write; };
    const auto overlaps=[](Interval a,Interval b) { return a.size!=0 && b.size!=0 && a.at<b.at+b.size && b.at<a.at+a.size; };
    std::array<Interval,5> ranges{{{call.gp[2],surface_host ? sizeof(surface) : 0,false},{buffer_guest,buffer_size,true},{call.gp[3],metrics_host ? sizeof(metrics) : 0,true},{call.gp[4],result_host ? sizeof(result) : 0,true},{font.image_guest,font.image_guest ? FontImageProjectionBytes : 0u,true}}};
    const auto aliases=[&] {
     for(size_t i=0;i<ranges.size();++i) for(size_t j=0;j<i;++j) if((ranges[i].write || ranges[j].write) && overlaps(ranges[i],ranges[j])) return true;
     for(const auto& pair:font_handles) for(const auto range:ranges) if(range.write) {
      const auto& other=pair.second;
      if(other.guest_data!=0 && other.size>=12 && overlaps(range,{other.guest_data,other.size,false})) return true;
      if(other.image_guest!=0 && !(range.at==font.image_guest && range.size==FontImageProjectionBytes && pair.first==call.gp[0]) && overlaps(range,{other.image_guest,FontImageProjectionBytes,true})) return true;
     }
     return false;
    };
    if(font.image_guest!=0 && !HlePointer(font.image_guest,FontImageProjectionBytes,true,&projection_host)) return halt("FONT_RENDER_IMAGE_PROJECTION");
    if(aliases()) return halt("FONT_RENDER_IMAGE_OVERLAP");
    float x=0,y=0; const uint32_t xb=uint32_t(call.xmm[0][0]),yb=uint32_t(call.xmm[1][0]); std::memcpy(&x,&xb,4); std::memcpy(&y,&yb,4);
    try {
     if(!FontRenderImageCheck(font.host,uint32_t(call.gp[1]),x,y,drawing || result_host!=0)) return halt("FONT_RENDER_IMAGE_NUMERIC");
     if(result_host!=0 && font.image_guest==0) {
      font.image_guest=g->options.alloc_guest(FontImageProjectionBytes);
      if(font.image_guest==0) return halt("FONT_RENDER_IMAGE_ALLOC");
      if(font.image_guest%alignof(FontTransImage)!=0 || !HlePointer(font.image_guest,FontImageProjectionBytes,true,&projection_host)) return halt("FONT_RENDER_IMAGE_PROJECTION");
      ranges[4]={font.image_guest,FontImageProjectionBytes,true};
      if(aliases()) return halt("FONT_RENDER_IMAGE_OVERLAP");
     }
     native.gp[0]=reinterpret_cast<uint64_t>(font.host);
     native.gp[2]=surface_host ? reinterpret_cast<uint64_t>(&surface) : 0;
     native.gp[3]=metrics_host ? reinterpret_cast<uint64_t>(&metrics) : 0;
     native.gp[4]=result_host ? reinterpret_cast<uint64_t>(&result) : 0;
     HleAdapterCall(import,&native);
    } catch(const std::bad_alloc&) { return halt("FONT_RENDER_IMAGE_NATIVE_ALLOC"); }
    if(native.unsupported==nullptr && native.rax==0) {
     const bool first_image=font.image_native==nullptr;
     if(result_host!=0) font.image_native=result.trans_image;
     if(font.image_native!=nullptr) {
      FontTransImage image{};
      std::memcpy(&image,font.image_native,sizeof(image));
      if(image.width_byte>FontImageDimensionLimit || image.image_width>image.width_byte || image.image_height>FontImageDimensionLimit) return halt("FONT_RENDER_IMAGE_EXTENT");
      const uint64_t image_bytes=uint64_t(image.width_byte)*image.image_height;
      const auto* pixels=image.address;
      if(image_bytes!=0 && pixels==nullptr) return halt("FONT_RENDER_IMAGE_STORAGE");
      uint64_t current_projection=0;
      if(!HlePointer(font.image_guest,FontImageProjectionBytes,true,&current_projection) || current_projection!=projection_host) return halt("FONT_RENDER_IMAGE_PROJECTION_CHANGED");
      if(first_image) std::memset(reinterpret_cast<void*>(projection_host),0,24);
      image.address=pixels==nullptr ? nullptr : reinterpret_cast<uint8_t*>(font.image_guest+sizeof(image));
      std::memcpy(reinterpret_cast<void*>(projection_host),&image,20);
      if(image_bytes!=0) std::memcpy(reinterpret_cast<void*>(projection_host+sizeof(image)),pixels,image_bytes);
      else *reinterpret_cast<uint8_t*>(projection_host+sizeof(image))=0;
     }
     if(metrics_host!=0) std::memcpy(reinterpret_cast<void*>(metrics_host),&metrics,sizeof(metrics));
     if(result_host!=0) {
      result.trans_image=reinterpret_cast<const FontTransImage*>(font.image_guest);
      result.surface_image.address=reinterpret_cast<uint8_t*>(buffer_guest);
      std::memcpy(reinterpret_cast<uint8_t*>(&result)+22,result_padding,2);
      std::memcpy(reinterpret_cast<void*>(result_host),&result,sizeof(result));
     }
    }
   } else {
    HleAdapterCall(import,&native);
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
#endif
  if(import.dbg_name=="Font::FontCloseFont") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   uint64_t image_guest=0;
   {
    std::lock_guard lock(font_handle_mutex);
    if(call.gp[0]!=0) {
     const auto it=font_handles.find(call.gp[0]);
     if(it==font_handles.end()) return halt("FONT_CLOSE_FONT_FONT");
     image_guest=it->second.image_guest;
     if(image_guest!=0 && g->options.free_guest==nullptr) return halt("FONT_CLOSE_FONT_FREE_UNAVAILABLE");
     native.gp[0]=reinterpret_cast<uint64_t>(it->second.host);
    }
    HleAdapterCall(import,&native);
    // Native entry may have destroyed the object even on error; retire its token and cached image pointer together.
    if(call.gp[0]!=0) font_handles.erase(call.gp[0]);
   }
   if(image_guest!=0) {
    try { if(!g->options.free_guest(image_guest,FontImageProjectionBytes)) return halt("FONT_CLOSE_FONT_FREE_FAILED"); }
    catch(const std::bad_alloc&) { return halt("FONT_CLOSE_FONT_FREE_ALLOC"); }
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontDestroyRenderer") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   uint64_t slot=0,token=0; void* cell=nullptr;
   if(call.gp[0]!=0 && !HlePointer(call.gp[0],8,true,&slot)) return halt("FONT_DESTROY_RENDERER_SLOT");
   {
    std::lock_guard lock(font_handle_mutex);
    std::lock_guard renderer_lock(font_renderer_mutex);
    if(slot!=0) {
     std::memcpy(&token,reinterpret_cast<const void*>(slot),sizeof(token));
     if(token!=0) {
      const auto it=font_renderers.find(token);
      if(it==font_renderers.end()) return halt("FONT_DESTROY_RENDERER_RENDERER");
      cell=it->second;
     }
     native.gp[0]=reinterpret_cast<uint64_t>(&cell);
    }
    HleAdapterCall(import,&native);
    // Even an error may have freed the host object; retire every copy of the original token.
    if(token!=0) font_renderers.erase(token);
    if(slot!=0 && native.unsupported==nullptr && native.rax==0) {
     if(cell!=nullptr) return halt("FONT_DESTROY_RENDERER_RESULT");
     const uint64_t zero=0; std::memcpy(reinterpret_cast<void*>(slot),&zero,sizeof(zero));
    }
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontDeleteGlyph") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   uint64_t slot=0,token=0; void* cell=nullptr;
   if(call.gp[1]!=0 && !HlePointer(call.gp[1],8,true,&slot)) return halt("FONT_DELETE_GLYPH_SLOT");
   {
    std::lock_guard lock(font_handle_mutex);
    if(slot!=0) {
     std::memcpy(&token,reinterpret_cast<const void*>(slot),sizeof(token));
     if(token!=0) {
      const auto it=font_glyphs.find(token);
      if(it==font_glyphs.end()) return halt("FONT_DELETE_GLYPH_GLYPH");
      cell=it->second;
     }
     native.gp[1]=reinterpret_cast<uint64_t>(&cell);
    }
    HleAdapterCall(import,&native);
    // Even an error may have freed the host object; never let any copy of its token resolve again.
    if(token!=0) font_glyphs.erase(token);
    if(slot!=0 && native.unsupported==nullptr && native.rax==0) {
     if(cell!=nullptr) return halt("FONT_DELETE_GLYPH_RESULT");
     const uint64_t zero=0; std::memcpy(reinterpret_cast<void*>(slot),&zero,sizeof(zero));
    }
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontGlyphDefineAttribute") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   int old_attribute=0; uint64_t output=0;
   static_assert(sizeof(old_attribute)==4);
   if(call.gp[2]!=0 && !HlePointer(call.gp[2],sizeof(old_attribute),true,&output)) return halt("FONT_GLYPH_ATTRIBUTE_OUTPUT");
   {
    std::lock_guard lock(font_handle_mutex);
    if(call.gp[0]!=0) {
     const auto it=font_glyphs.find(call.gp[0]);
     if(it==font_glyphs.end()) return halt("FONT_GLYPH_ATTRIBUTE_GLYPH");
     native.gp[0]=reinterpret_cast<uint64_t>(it->second);
    }
    native.gp[2]=output!=0 ? reinterpret_cast<uint64_t>(&old_attribute) : 0;
    HleAdapterCall(import,&native);
    if(output!=0 && native.unsupported==nullptr && native.rax==0) std::memcpy(reinterpret_cast<void*>(output),&old_attribute,sizeof(old_attribute));
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontGenerateCharGlyph") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   // The guest detail is opaque to this bridge. Request the legacy glyph without an outline.
   native.gp[2]=0;
   uint64_t slot=0,token=0; void* cell=nullptr;
   {
    std::lock_guard lock(font_handle_mutex);
    if(call.gp[0]!=0 && call.gp[3]!=0) {
     if(!HlePointer(call.gp[3],8,true,&slot)) return halt("FONT_GENERATE_GLYPH_OUTPUT");
     const auto it=font_handles.find(call.gp[0]);
     if(it==font_handles.end()) return halt("FONT_GENERATE_GLYPH_FONT");
     uint64_t data_host=0;
     if(it->second.guest_data!=0 && it->second.size>=12 && !HlePointer(it->second.guest_data,it->second.size,false,&data_host)) return halt("FONT_GENERATE_GLYPH_DATA");
#if defined(KYTY_FEX_GUEST)
     try {
      if(!Libs::Font::FontRenderImageCheck(it->second.host,uint32_t(call.gp[1]),0.0f,0.0f,false)) return halt("FONT_GENERATE_GLYPH_NUMERIC");
     } catch(const std::bad_alloc&) { return halt("FONT_GENERATE_GLYPH_PREFLIGHT_ALLOC"); }
#else
     return halt("FONT_GENERATE_GLYPH_PREFLIGHT_UNAVAILABLE");
#endif
     if(next_font_glyph==UINT64_MAX || ((next_font_glyph+1)>>24)!=(kFontGlyphTokenBase>>24)) return halt("FONT_GENERATE_GLYPH_TOKEN_EXHAUSTED");
     token=next_font_glyph+1;
     try { if(!font_glyphs.emplace(token,nullptr).second) return halt("FONT_GENERATE_GLYPH_TOKEN_COLLISION"); }
     catch(const std::bad_alloc&) { return halt("FONT_GENERATE_GLYPH_MAP_ALLOC"); }
     native.gp[0]=reinterpret_cast<uint64_t>(it->second.host);
     native.gp[3]=reinterpret_cast<uint64_t>(&cell);
    }
    // Native may allocate before a later allocation fails; discarding our empty reservation cannot roll those effects back.
    try { HleAdapterCall(import,&native); }
    catch(const std::bad_alloc&) { if(token!=0) font_glyphs.erase(token); return halt("FONT_GENERATE_GLYPH_NATIVE_ALLOC"); }
    if(token!=0) {
     if(native.unsupported==nullptr && native.rax==0 && cell!=nullptr) {
      font_glyphs.find(token)->second=cell;
      next_font_glyph=token;
      std::memcpy(reinterpret_cast<void*>(slot),&token,sizeof(token));
     } else { font_glyphs.erase(token); token=0; }
    }
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontRenderSurfaceInit") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   Libs::Font::FontRenderSurface surface{};
   static_assert(sizeof(surface)==128 && alignof(Libs::Font::FontRenderSurface)==8);
   uint64_t output=0;
   if(call.gp[0]!=0) {
    if(!HlePointer(call.gp[0],sizeof(surface),true,&output)) return halt("FONT_RENDER_SURFACE_INIT_OUTPUT");
    native.gp[0]=reinterpret_cast<uint64_t>(&surface);
   }
   HleAdapterCall(import,&native);
   if(output!=0 && native.unsupported==nullptr) std::memcpy(reinterpret_cast<void*>(output),&surface,sizeof(surface));
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontGetRenderCharGlyphMetrics") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   Libs::Font::FontGlyphMetrics metrics{};
   static_assert(sizeof(float)==4 && sizeof(metrics)==32 && alignof(Libs::Font::FontGlyphMetrics)==4);
   uint64_t output=0;
   {
    // Lazy face initialization and scale reads share the existing font mutation lock.
    std::lock_guard lock(font_handle_mutex);
    if(call.gp[2]!=0) {
     if(!HlePointer(call.gp[2],sizeof(metrics),true,&output)) return halt("FONT_RENDER_GLYPH_METRICS_OUTPUT");
     if(call.gp[0]!=0) {
      const auto it=font_handles.find(call.gp[0]);
      if(it==font_handles.end()) return halt("FONT_RENDER_GLYPH_METRICS_FONT");
      uint64_t data_host=0;
      if(it->second.guest_data!=0 && it->second.size>=12 && !HlePointer(it->second.guest_data,it->second.size,false,&data_host)) return halt("FONT_RENDER_GLYPH_METRICS_DATA");
      native.gp[0]=reinterpret_cast<uint64_t>(it->second.host);
     }
     native.gp[2]=reinterpret_cast<uint64_t>(&metrics);
    }
    HleAdapterCall(import,&native);
    if(output!=0 && native.unsupported==nullptr && native.rax==0) std::memcpy(reinterpret_cast<void*>(output),&metrics,sizeof(metrics));
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Font::FontGetHorizontalLayout") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   Libs::Font::FontHorizontalLayout layout{};
   static_assert(sizeof(float)==4 && alignof(float)==4 && sizeof(layout)==12);
   uint64_t output=0;
   {
    // Lazy face initialization and scale reads share the existing font mutation lock.
    std::lock_guard lock(font_handle_mutex);
    if(call.gp[0]!=0 && call.gp[1]!=0) {
     if(!HlePointer(call.gp[1],sizeof(layout),true,&output)) return halt("FONT_HORIZONTAL_LAYOUT_OUTPUT");
     const auto it=font_handles.find(call.gp[0]);
     if(it==font_handles.end()) return halt("FONT_HORIZONTAL_LAYOUT_FONT");
     uint64_t data_host=0;
     if(it->second.guest_data!=0 && it->second.size>=12 && !HlePointer(it->second.guest_data,it->second.size,false,&data_host)) return halt("FONT_HORIZONTAL_LAYOUT_DATA");
     native.gp[0]=reinterpret_cast<uint64_t>(it->second.host);
     native.gp[1]=reinterpret_cast<uint64_t>(&layout);
    }
    HleAdapterCall(import,&native);
    if(output!=0 && native.unsupported==nullptr && native.rax==0) std::memcpy(reinterpret_cast<void*>(output),&layout,sizeof(layout));
   }
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="LibJson2::JsonMemAllocatorCtor" || import.dbg_name=="LibJson2::JsonInitializerCtor") {
   // Native only returns self without touching memory: pass the guest bits unbiased so rax is the guest self, never a host address.
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="LibJson2::JsonValueCtor") {
   // Native zeroes sizeof(JsonValue)=32 bytes at self (NULL is a no-op) and returns self; nothing is retained. Translate the writable extent, return the guest self, never the host view.
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   if(call.gp[0]!=0 && !HlePointer(call.gp[0],32,true,&native.gp[0])) return halt("JSON_VALUE_CTOR_MEMORY");
   HleAdapterCall(import,&native);
   call.rax=call.gp[0]; call.unsupported=native.unsupported; system_param_call=true;
  }
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="AudioOut2::AudioOut2PortDestroy") {
   if(AudioOut2Stopping()) { g_current_import.store(nullptr); return halt("AUDIOOUT2_PORT_DESTROY_ABORTED"); }
   EpochBlockGuest epoch;
   epoch.Release();
   if(!epoch.Released()) { g_current_import.store(nullptr); return halt("AUDIOOUT2_PORT_DESTROY_EPOCH"); }
   SysvCall native=call;
   native.memory_base=0; native.guest_args=false;
   HleAdapterCall(import,&native);
   epoch.Reacquire();
   if(AudioOut2Stopping()) { g_current_import.store(nullptr); return halt("AUDIOOUT2_PORT_DESTROY_ABORTED"); }
   call.rax=native.rax;
   call.unsupported=native.unsupported;
   system_param_call=true;
  }
#endif
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="AvPlayer::AvPlayerInit" || import.dbg_name=="AvPlayer::AvPlayerInitEx" ||
     import.dbg_name=="AvPlayer::AvPlayerPostInit" || import.dbg_name=="AvPlayer::AvPlayerClose" ||
     import.dbg_name=="AvPlayer::AvPlayerJumpToTime" ||
     import.dbg_name=="AvPlayer::AvPlayerAddSource" || import.dbg_name=="AvPlayer::AvPlayerAddSourceEx" ||
     import.dbg_name=="AvPlayer::AvPlayerStreamCount" || import.dbg_name=="AvPlayer::AvPlayerGetStreamInfo" ||
     import.dbg_name=="AvPlayer::AvPlayerGetStreamInfoEx" || import.dbg_name=="AvPlayer::AvPlayerEnableStream" ||
     import.dbg_name=="AvPlayer::AvPlayerSetAvSyncMode" || import.dbg_name=="AvPlayer::AvPlayerSetLooping" ||
     import.dbg_name=="AvPlayer::AvPlayerStart" || import.dbg_name=="AvPlayer::AvPlayerStop" ||
     import.dbg_name=="AvPlayer::AvPlayerGetVideoDataEx" || import.dbg_name=="AvPlayer::AvPlayerPause" ||
     import.dbg_name=="AvPlayer::AvPlayerResume" || import.dbg_name=="AvPlayer::AvPlayerIsActive") {
   if(const char* error=AvPlayerCall(import,call,rsp)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
#endif
  if(import.dbg_name=="Font::FontGetVerticalLayout") {
   if(const char* error=FontVerticalLayoutCall(import,call,rsp)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="LibJson2::JsonValueIndexString" || import.dbg_name=="LibJson2::JsonValueIndexUInt" || import.dbg_name=="LibJson2::JsonValueReferValueKey" || import.dbg_name=="LibJson2::JsonValueGetType" || import.dbg_name=="LibJson2::JsonValueCount" || import.dbg_name=="LibJson2::JsonValueGetReal" || import.dbg_name=="LibJson2::JsonValueGetBoolean" || import.dbg_name=="LibJson2::JsonValueGetInteger") {
   if(const char* error=JsonReadValue(import,call)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="LibJson2::JsonValueToString" || import.dbg_name=="LibJson2::JsonStringCStr") {
   if(const char* error=JsonStringReadCall(import,call,rsp)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="LibJson2::JsonParserParse" || import.dbg_name=="LibJson2::JsonValueAssign" || import.dbg_name=="LibJson2::JsonValueDtor") {
   bool handled=false;
   if(const char* error=JsonValueLifecycleCall(import,call,rsp,handled)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=handled;
  }
#endif
  const char* json_value_op=import.dbg_name=="LibJson2::JsonValueSetBool" ? "JSON_VALUE_SET_BOOL" : import.dbg_name=="LibJson2::JsonValueSetInt" ? "JSON_VALUE_SET_INT" : import.dbg_name=="LibJson2::JsonValueSetUInt" ? "JSON_VALUE_SET_UINT" : import.dbg_name=="LibJson2::JsonValueSetDouble" ? "JSON_VALUE_SET_DOUBLE" : import.dbg_name=="LibJson2::JsonValueSetString" ? "JSON_VALUE_SET_STRING" : import.dbg_name=="LibJson2::JsonValueSetType" ? "JSON_VALUE_SET_TYPE" : import.dbg_name=="LibJson2::JsonValueDtor" ? "JSON_VALUE_DTOR" : nullptr;
  if(json_value_op!=nullptr && !system_param_call) {
   // Native JsonValueClear frees the host JsonString* of a String value, then the setter stores its scalar (a double travels in xmm0, copied unchanged) or a new host JsonString*.
   // Native only ever sees host cells: the 32 guest bytes with a String token resolved, and for SetString the source JsonString impl resolved from its token; Array/Object, other types and unknown tokens are refused before any effect.
   // SetType clears then stores an empty value of the requested type (String gets a fresh ""); only 0..5 are admitted, the 32-bit argument is the low half of rsi.
   const std::string op=json_value_op; const bool set_string=op=="JSON_VALUE_SET_STRING",set_type=op=="JSON_VALUE_SET_TYPE";
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   if(set_string) native.gp[1]=0;
   if(set_type) native.gp[1]=static_cast<uint32_t>(call.gp[1]);
   if(call.gp[0]!=0) {
    uint64_t self_host=0,old=0; alignas(8) uint8_t cell[32]; void* source=nullptr;
    if(!HlePointer(call.gp[0],32,true,&self_host)) return halt(op+"_MEMORY");
    std::lock_guard lock(json_string_mutex);
    if(const char* error=JsonValueHostCell(self_host,cell,&old)) { uint32_t type=0; std::memcpy(&type,cell+28,sizeof(type)); Trace("%s_REFUSED self=%llx type=%u reason=%s",op.c_str(),(unsigned long long)call.gp[0],type,error+1); return halt(op+error); }
    if(set_type && native.gp[1]>5) { Trace("%s_REFUSED self=%llx requested=%llu",op.c_str(),(unsigned long long)call.gp[0],(unsigned long long)native.gp[1]); return halt(op+(native.gp[1]<8 ? "_CONTAINER" : "_INVALID_TYPE")); }
    if(set_string && call.gp[1]!=0) {
     uint64_t value_host=0,token=0;
     if(!HlePointer(call.gp[1],8,false,&value_host)) return halt(op+"_VALUE_MEMORY");
     std::memcpy(&token,reinterpret_cast<const void*>(value_host),sizeof(token));
     if(token!=0) {
      const auto it=json_strings.find(token);
      if(it==json_strings.end() || it->second.guest!=call.gp[1]) { Trace("%s_REFUSED self=%llx value=%llx token=%llx",op.c_str(),(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],(unsigned long long)token); return halt(op+"_UNKNOWN_SOURCE"); }
      source=it->second.impl.get();
     }
     native.gp[1]=reinterpret_cast<uint64_t>(&source);
    }
    native.gp[0]=reinterpret_cast<uint64_t>(cell);
    HleAdapterCall(import,&native);
    JsonValueGuestWrite(self_host,cell,old);
   } else HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="LibJson2::JsonStringCtor" || import.dbg_name=="LibJson2::JsonStringCStringCtor" ||
     import.dbg_name=="LibJson2::JsonStringDtor") {
   namespace M=Libs::LibKernel::Memory;
   const bool cstring=import.dbg_name=="LibJson2::JsonStringCStringCtor";
   const bool destroy=import.dbg_name=="LibJson2::JsonStringDtor";
   const auto self=call.gp[0];
#if defined(KYTY_FEX_GUEST)
   std::lock_guard registry(child_registry_mutex);
#endif
   std::lock_guard json(json_string_mutex);
#if defined(KYTY_FEX_GUEST)
   M::FiberMemoryGuard memory;
#endif
   SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[1]=0;
   uint64_t host=0,token=0;
   std::string* impl=nullptr;
   try {
    std::string copy;
    if(self) {
     if(self%8 || !HlePointer(self,sizeof(token),true,&host))
      return halt(destroy ? "JSON_STRING_DTOR_SELF_MEMORY" : "JSON_STRING_CTOR_SELF_MEMORY");
#if defined(KYTY_FEX_GUEST)
     const char* code=nullptr;
     if(ActiveCodeGuest(self,sizeof(token),&code)) return halt("JSON_STRING_OUTPUT_CODE");
     if(const auto* error=CheckHleOutputResources(self,sizeof(token),rsp,"JSON_STRING_FIBER")) return halt(error);
#endif
     native.gp[0]=reinterpret_cast<uint64_t>(&impl);
     if(cstring && call.gp[1]) {
      if(const auto* error=JsonGuestString(call.gp[1],&copy)) return halt(error);
      native.gp[1]=reinterpret_cast<uint64_t>(copy.c_str());
     }
     if(destroy) {
      mach_vm_size_t got=0;
      if(GuestMachRead(host,sizeof(token),reinterpret_cast<mach_vm_address_t>(&token),&got)!=KERN_SUCCESS ||
         got!=sizeof(token)) return halt("JSON_STRING_DTOR_SELF_MEMORY");
      auto entry=json_strings.find(token);
      if(token && (entry==json_strings.end() || entry->second.guest!=self)) return halt("JSON_STRING_DTOR_UNKNOWN_TOKEN");
#if defined(KYTY_FEX_GUEST)
      if(token && entry->second.projection) {
       if(!M::ReleaseJsonProjection(entry->second.projection)) return halt("JSON_STRING_PROJECTION_RELEASE");
       entry->second.projection=0;
      }
#endif
      const uint64_t zero=0;
      if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&zero),sizeof(zero))!=KERN_SUCCESS)
       return halt("JSON_STRING_DTOR_COPY");
      if(token) {
       impl=entry->second.impl.release();
       json_strings.erase(entry);
      }
     } else if(next_json_string>=0x8fffffffffffffffull) {
      return halt("JSON_TOKEN_EXHAUSTED");
     }
    }
#if defined(KYTY_FEX_TEST_HOOKS)
    NativeEntry(import.dbg_name);
#endif
    HleAdapterCall(import,&native);
    if(self && !destroy && !native.unsupported) {
     std::unique_ptr<std::string> owned(impl);
     if(!owned || native.rax!=native.gp[0]) return halt("JSON_STRING_CTOR_NATIVE_RESULT");
     token=++next_json_string;
     json_strings.emplace(token,JsonStringOwner{std::move(owned),self});
     if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&token),sizeof(token))!=KERN_SUCCESS) {
      json_strings.erase(token);
      return halt("JSON_STRING_CTOR_COPY");
     }
    }
   } catch(const std::bad_alloc&) { return halt("JSON_STRING_ALLOCATION"); }
   call.rax=destroy ? native.rax : self;
   call.unsupported=native.unsupported; system_param_call=true;
  }

  // Native EXITs the host on any param id above 4 (and on a NULL value, which the simple contract already refuses): stop by name first.
  if(import.dbg_name=="AppContent::AppContentAppParamGetInt" && static_cast<uint32_t>(call.gp[0])>4) return halt("APPCONTENT_PARAM_ID");
  // Native EXITs the host on size==0 or flags!=0 (int arguments: low 32 bits) and dereferences name unconditionally (NULL refused by the simple contract): stop by name first.
  if(import.dbg_name=="LibNet::NetPoolCreate" && (static_cast<uint32_t>(call.gp[1])==0 || static_cast<uint32_t>(call.gp[2])!=0)) return halt("NET_POOL_CREATE_SIZE_OR_FLAGS");
  // Native EXITs the host on pool_size==0 (uint64_t argument: all 64 bits, unlike the int arguments above): stop by name first.
  if(import.dbg_name=="Ssl::SslInit" && call.gp[0]==0) return halt("SSL_INIT_POOL_SIZE0");
  if(import.dbg_name=="Http::HttpInit" && call.gp[2]==0) return halt("HTTP_INIT_POOL_SIZE0");
  if(import.dbg_name=="Ampr::CommandBufferSetBuffer") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   if(call.gp[0]!=0 && !HlePointer(call.gp[0],24,true,&native.gp[0])) return halt("AMPR_SET_BUFFER_HEADER");
   // Native stores this value in guest memory and state, but does not dereference it.
   if(call.gp[1]!=0 && !Common::GuestMemory::Valid(call.gp[1],1)) return halt("AMPR_SET_BUFFER_DOMAIN");
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Ampr::CommandBufferGetNumCommands" || import.dbg_name=="Ampr::CommandBufferGetCurrentOffset") {
   // Both natives read one uint32_t only; check the header through that field, without touching the backing.
   const bool offset=import.dbg_name=="Ampr::CommandBufferGetCurrentOffset";
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   if(call.gp[0]!=0 && !HlePointer(call.gp[0],offset ? 8 : 12,false,&native.gp[0])) return halt(offset ? "AMPR_GET_CURRENT_OFFSET_HEADER" : "AMPR_GET_NUM_COMMANDS_HEADER");
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Ampr::CommandBufferReset") {
   // Native rewrites only the 24-byte header (and the host registry keyed by it); the backing stays a guest VA that is never dereferenced. NULL keeps the native EPERM.
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   if(call.gp[0]!=0 && !HlePointer(call.gp[0],24,true,&native.gp[0])) return halt("AMPR_RESET_HEADER");
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Gen5Driver::AgcDriverAddEqEvent") {
   // Queue 0 keeps the native EBADF; any other queue needs the renderer, which native would assert on.
   if(call.gp[0]!=0 && !Libs::Graphics::AgcDriver::AgcDriverRendererPresent()) return halt("AGC_ADD_EQ_EVENT_RENDERER_ABSENT");
   // udata is an opaque guest value the renderer stores without dereferencing: pass it and the handle unbiased.
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(Common::GuestMemory::X86Path() && (import.dbg_name=="Gen5Driver::AgcDriverSubmitAcb" || import.dbg_name=="Gen5Driver::AgcDriverSubmitDcb")) {
   // X86Path: the upstream driver function, as on x86 (and as Metaspero): the CP reads the commands in place
   // (identity view). The submission queue's mutex orders this thread's command writes before the CP reads them.
   const bool dcb=import.dbg_name=="Gen5Driver::AgcDriverSubmitDcb";
   if(!Libs::Graphics::AgcDriver::AgcDriverRendererPresent()) return halt(dcb ? "AGC_SUBMIT_DCB_RENDERER_ABSENT" : "AGC_SUBMIT_ACB_RENDERER_ABSENT");
   if(dcb && call.gp[0]==0) return halt("AGC_SUBMIT_DCB_PACKET_NULL");
   if(!dcb && (uint32_t(call.gp[0])<0x20 || uint32_t(call.gp[0])>=0x58)) return halt("AGC_SUBMIT_ACB_QUEUE_DOMAIN"); // the compute queues of agc.cpp's routing
   // The Packet descriptor (addr, dw_num) is read once into a local copy, which the native receives: the commands it names,
   // read in place by the CP, must be a readable guest interval (a null ACB packet is a native no-op). The native reads the
   // descriptor's fields at once and keeps no pointer to it (agc.cpp AgcDriverSubmitDcb/Acb).
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   Libs::Graphics::AgcDriver::Packet descriptor {};
   // The commands are registered before their validation and stay so until the submission holds its
   // own registration: an unmap then refuses, so the CP reads the validated mapping.
   std::shared_ptr<const void> commands_hold;
   if(const uint64_t packet=call.gp[dcb ? 0 : 1]; packet!=0) {
    uint64_t packet_host=0,commands_host=0;
    mach_vm_size_t got=0;
    if(!HlePointer(packet,sizeof(descriptor),false,&packet_host) ||
       GuestMachRead(packet_host,sizeof(descriptor),reinterpret_cast<mach_vm_address_t>(&descriptor),&got)!=KERN_SUCCESS || got!=sizeof(descriptor))
     return halt(dcb ? "AGC_SUBMIT_DCB_PACKET_UNREADABLE" : "AGC_SUBMIT_ACB_PACKET_UNREADABLE");
    if(descriptor.dw_num!=0) {
     namespace M=Libs::LibKernel::Memory;
     const uint64_t commands=reinterpret_cast<uint64_t>(descriptor.addr),bytes=uint64_t(descriptor.dw_num)*4;
     auto status=M::HoldIdentityPm4(commands,bytes,commands_hold,false);
     if(status==M::DirectCpuStatus::RetryMutation || status==M::DirectCpuStatus::RetryAuthority) {
      // A pending VM mutation over the commands: wait it out with E dropped (E is never held across a wait).
#if defined(KYTY_FEX_GUEST)
      EpochBlockGuest epoch;
      epoch.Release();
      if(!epoch.Released()) return halt(dcb ? "AGC_SUBMIT_DCB_COMMANDS_EPOCH" : "AGC_SUBMIT_ACB_COMMANDS_EPOCH");
#endif
      status=M::HoldIdentityPm4(commands,bytes,commands_hold,true);
#if defined(KYTY_FEX_GUEST)
      epoch.Reacquire();
#endif
     }
     if(status!=M::DirectCpuStatus::Ready) return halt(dcb ? "AGC_SUBMIT_DCB_COMMANDS_MUTATING" : "AGC_SUBMIT_ACB_COMMANDS_MUTATING");
    }
    if(descriptor.dw_num!=0 && !HlePointer(reinterpret_cast<uint64_t>(descriptor.addr),uint64_t(descriptor.dw_num)*4,false,&commands_host))
     return halt(dcb ? "AGC_SUBMIT_DCB_COMMANDS_UNREADABLE" : "AGC_SUBMIT_ACB_COMMANDS_UNREADABLE");
    native.gp[dcb ? 0 : 1]=reinterpret_cast<uint64_t>(&descriptor);
   }
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  } else if(import.dbg_name=="Gen5Driver::AgcDriverSubmitAcb" || import.dbg_name=="Gen5Driver::AgcDriverSubmitDcb") {
   const bool dcb=import.dbg_name=="Gen5Driver::AgcDriverSubmitDcb";
   // This graphics bridge precedes the common pthread fence; publish before even the diagnostic read.
   std::atomic_thread_fence(std::memory_order_seq_cst);
   if(!Libs::Graphics::AgcDriver::AgcDriverRendererPresent()) {
    if(!dcb) ObserveAgcSubmitAcb(import,call,caller);
    return halt(dcb ? "AGC_SUBMIT_DCB_RENDERER_ABSENT" : "AGC_SUBMIT_ACB_RENDERER_ABSENT");
   }
   const uint32_t queue=dcb ? 0u : uint32_t(call.gp[0]);
   const uint64_t packet_address=call.gp[dcb ? 0 : 1];
   if(dcb && packet_address==0) return halt("AGC_SUBMIT_DCB_PACKET_NULL");
   if(!dcb && !Libs::Graphics::AgcDriver::GuestAcbQueueSupported(queue)) return halt("AGC_SUBMIT_ACB_QUEUE_DOMAIN");
   std::shared_ptr<const Libs::LibKernel::Memory::DirectPm4ReadLease> root;
   uint64_t root_address=0;
   uint32_t root_words=0;
   uint8_t root_flags=0;
   bool packet_copied=false;
   if(packet_address!=0) {
#if defined(KYTY_FEX_GUEST)
    // A live DirectCpu access or a pending mutation over the root's bytes ends on its own (seen: a GPU-thread page lease of a
    // resource on this command buffer page). The submit then waits parked, E released, and prepares again from the start, 10 s
    // at most in a row; past it, or when E cannot be released, the last attempt refuses as before and prints its details.
    const auto root_start=std::chrono::steady_clock::now(),root_deadline=root_start+std::chrono::seconds(10);
    bool root_wait=true,root_busy=false;
    const auto prepare=[&]() -> const char* {
     if(g==nullptr || g->thread==nullptr || epoch_depth_guest!=1 || epoch_released_guest || epoch_exclusive_guest) return "AGC_SUBMIT_ACB_EPOCH_CONTEXT";
     uint64_t own_stack=0,own_size=0;
     const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
     std::lock_guard registry(child_registry_mutex);
     if(!g->child) {
      if(!own_known) return "INVENTORY_UNPROVEN";
      principal_stack_guest=own_stack;principal_stack_size=own_size;
     }
     Libs::LibKernel::Memory::FiberMemoryGuard memory;
     std::vector<InventoryEntry> inventory;
     if(const char* error=Inventory(&inventory)) return error;
     const uint64_t self=PthreadCurrentToken();
     const auto contains=[](uint64_t base,uint64_t length,uint64_t address,uint64_t size) { return address>=base && size<=length && address-base<=length-size; };
     const auto usable=[&](const InventoryEntry& e) {
      if(e.owner!=self || self==0) return false;
      const std::string_view resource(e.resource);
      if(g->active_fiber_guest==0) return (e.cls==1 && resource=="main_stack") || (e.cls==4 && resource=="stack");
      const auto f=fibers_guest.find(g->active_fiber_guest);
      return e.cls==9 && resource=="fiber_stack" && f!=fibers_guest.end() && f->second.runner==self && f->second.generation==e.call;
     };
     for(const auto& e:inventory) if(e.resource==nullptr || !Common::GuestMemory::Valid(e.address,e.size)) return "INVENTORY_UNPROVEN";
     const auto readable=[&](uint64_t address,uint64_t size,bool allow_own_stack,uint64_t* host) -> const char* {
      if(address==0 || size==0 || !Common::GuestMemory::Valid(address,size)) return "AGC_SUBMIT_ACB_READ_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_SUBMIT_ACB_READ_CODE";
      bool own=false;
      for(const auto& e:inventory) if(usable(e) && contains(e.address,e.size,address,size)) own=true;
      std::vector<Libs::LibKernel::Memory::FiberProtectedRange> protected_ranges;
      for(const auto& e:inventory) {
       const bool exempt=allow_own_stack && own && ((usable(e) && contains(e.address,e.size,address,size)) || (g->active_fiber_guest==0 && e.cls==4 && e.owner==self && std::string_view(e.resource)=="stack_mapping"));
       if(exempt) continue;
       if(address<e.address+e.size && e.address<address+size) return "AGC_SUBMIT_ACB_RESOURCE_VIRTUAL";
       protected_ranges.push_back({e.address,e.size,e.resource});
      }
      const long alias=Libs::LibKernel::Memory::DirectAliasEntry(address,size,protected_ranges.data(),protected_ranges.size());
      if(alias==-2) return "INVENTORY_UNPROVEN";
      if(alias>=0) return "AGC_SUBMIT_ACB_RESOURCE_PHYSICAL";
      return HlePointer(address,size,false,host) ? nullptr : "AGC_SUBMIT_ACB_READ_PROTECTION";
     };
     uint64_t host=0;
     if(const char* error=readable(packet_address,16,true,&host)) return error;
     Libs::Graphics::AgcDriver::Packet packet {};
     mach_vm_size_t copied=0;
     if(GuestMachRead(host,sizeof(packet),reinterpret_cast<mach_vm_address_t>(&packet),&copied)!=KERN_SUCCESS || copied!=sizeof(packet)) return "AGC_SUBMIT_ACB_PACKET_COPY";
     root_address=reinterpret_cast<uint64_t>(packet.addr);root_words=packet.dw_num;root_flags=packet.flags;packet_copied=true;
     if(packet.flags!=0) return "AGC_SUBMIT_ACB_FLAGS_DOMAIN";
     if(root_address==0 || root_words==0) return dcb ? "AGC_SUBMIT_DCB_EMPTY_ROOT" : nullptr;
     if((dcb ? root_words>0xfffffu : !Libs::Graphics::AgcDriver::GuestAcbRootCountSupported(root_words)) || (root_address & 3u)!=0) return "AGC_SUBMIT_ACB_ROOT_DOMAIN";
     const uint64_t bytes=uint64_t(root_words)*sizeof(uint32_t);
     if(const char* error=readable(root_address,bytes,false,&host)) return error;
     if(root_address<packet_address+16 && packet_address<root_address+bytes) return "AGC_SUBMIT_ACB_HEADER_ROOT_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange header{packet_address,16,dcb ? "dcb_header" : "acb_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(root_address,bytes,&header,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_SUBMIT_ACB_HEADER_ROOT_ALIAS";
     root=Libs::LibKernel::Memory::RetainDirectPm4Root(root_address,root_words,root_wait && std::chrono::steady_clock::now()<root_deadline ? &root_busy : nullptr);
     return root ? nullptr : "AGC_SUBMIT_ACB_ROOT_STORAGE";
    };
    const char* error=nullptr;
    for(uint32_t retries=0;;++retries) {
     root_busy=false;root_address=0;root_words=0;root_flags=0;packet_copied=false;
     error=prepare();
     if(!error || !root_busy) {
      if(static std::atomic<uint32_t> printed{0};retries && printed.fetch_add(1,std::memory_order_relaxed)<16)
       Trace("AGC_SUBMIT_ROOT_BUSY_WAIT tid=%llx dcb=%d root=%llx dwords=%u retries=%u waited_us=%lld result=%s",(unsigned long long)PthreadCurrentToken(),int(dcb),(unsigned long long)root_address,root_words,retries,
             (long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-root_start).count(),error ? error : "ready");
      break;
     }
     // No lock of prepare() is held here: E is the only one, released for the wait (as MunmapLiveGuestCall) and taken back
     // before the next attempt. 200 us between attempts: each one takes the memory operation mutex the GPU thread tries.
     EpochBlockGuest epoch;
     epoch.Release();
     if(!epoch.Released() || EventFlagStopping()) { root_wait=false; continue; }
     std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    if(error) {
     constexpr std::string_view acb_prefix="AGC_SUBMIT_ACB_";
     const auto reason=dcb && std::string_view(error).starts_with(acb_prefix) ? "AGC_SUBMIT_DCB_"+std::string(error+acb_prefix.size()) : std::string(error);
     if(dcb) Trace("AGC_SUBMIT_DCB_REFUSED caller=%s tid=%llx queue=0 packet=%llx copied=%u root=%llx dwords=%u flags=%u guard=%s async=1 completion=NOT_ENQUEUED",Where(caller).c_str(),(unsigned long long)PthreadCurrentToken(),(unsigned long long)packet_address,unsigned(packet_copied),(unsigned long long)root_address,root_words,unsigned(root_flags),reason.c_str());
     else Trace("AGC_SUBMIT_ACB_REFUSED caller=%s tid=%llx queue=%x packet=%llx copied=%u root=%llx dwords=%u flags=%u guard=%s root_cap_policy=fffff async=1 completion=NOT_ENQUEUED",Where(caller).c_str(),(unsigned long long)PthreadCurrentToken(),queue,(unsigned long long)packet_address,unsigned(packet_copied),(unsigned long long)root_address,root_words,unsigned(root_flags),reason.c_str());
     return halt(reason);
    }
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   if(root) {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const bool enqueued=dcb ? Libs::Graphics::AgcDriver::AgcDriverSubmitGuestRootGraphics(std::move(root)) : Libs::Graphics::AgcDriver::AgcDriverSubmitGuestRoot(queue,std::move(root));
    if(!enqueued) return halt(dcb ? "AGC_SUBMIT_DCB_ENQUEUE_CONTEXT" : "AGC_SUBMIT_ACB_ENQUEUE_CONTEXT");
    if(dcb) Trace("AGC_SUBMIT_DCB_ENQUEUED caller=%s tid=%llx queue=0 packet=%llx root=%llx dwords=%u flags=%u guard=PASS async=1 completion=NOT_WAITED",Where(caller).c_str(),(unsigned long long)PthreadCurrentToken(),(unsigned long long)packet_address,(unsigned long long)root_address,root_words,unsigned(root_flags));
    else Trace("AGC_SUBMIT_ACB_ENQUEUED caller=%s tid=%llx queue=%x packet=%llx copied=%u root=%llx dwords=%u flags=%u root_cap_policy=fffff completion=NOT_WAITED",Where(caller).c_str(),(unsigned long long)PthreadCurrentToken(),queue,(unsigned long long)packet_address,unsigned(packet_copied),(unsigned long long)root_address,root_words,unsigned(root_flags));
   }
   call.rax=0;system_param_call=true;
  }
#if defined(KYTY_FEX_GUEST)
  const Libs::Graphics::Agc::GuestCommandBufferMap packet_map{HlePointer,nullptr,AgcGrowthClaim::Check};
#else
  const Libs::Graphics::Agc::GuestCommandBufferMap packet_map{HlePointer};
#endif
#if defined(KYTY_FEX_GUEST)
  const auto write_agc_packet=[&](Libs::Graphics::Agc::GuestCommandBufferMap map,auto&& write) -> const char* {
   namespace M=Libs::LibKernel::Memory;
#if defined(KYTY_FEX_GUEST)
   AgcGrowthClaim claim;
   auto& growth=claim.request;
   map.growth=&growth;
   const auto gp=std::to_array(call.gp);
#endif
   const auto attempt=[&]() -> const char* {
    uint64_t own_stack=0,own_size=0;
    const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
    RegistryReadHold registry; // read-only hold (writes no inventory source but principal_stack_guest); bit 32: a reader of R
    if(!g->child) {
     if(!own_known) return "INVENTORY_UNPROVEN";
     registry.Principal(own_stack,own_size);
    }
    M::FiberMemoryGuard memory;
#if defined(KYTY_FEX_GUEST)
    if(growth.return_cell) {
     if(!M::VmRangeUnchanged(claim.generation,growth.buffer,AgcGrowthClaim::HeaderBytes)) return "AGC_GUEST_GROW_HEADER_CHANGED";
     uint64_t host=0,actual=0;
     mach_vm_size_t copied=0;
     if(!HlePointer(rsp,sizeof(actual),false,&host) || GuestMachRead(host,sizeof(actual),reinterpret_cast<mach_vm_address_t>(&actual),&copied)!=KERN_SUCCESS || copied!=sizeof(actual) || actual!=caller) return "AGC_GUEST_GROW_RETURN_CELL";
     if(gp!=std::to_array(call.gp)) return "AGC_GUEST_GROW_INPUT_CHANGED";
    }
#endif
    const char* error=write(map);
#if defined(KYTY_FEX_GUEST)
    if(!error && growth.entry && !growth.return_cell) return claim.Mark();
#endif
    return error;
   };
   if(const char* error=attempt()) return error;
#if defined(KYTY_FEX_GUEST)
   if(!growth.entry) return nullptr;
   if(g->call_depth!=1 || !Common::GuestMemory::FexDomain() || g->active_fiber_guest || Libs::Fiber::HasActiveContext() || g->exit_requested || !g->stop_reason.empty() || first_stop_state.load(std::memory_order_acquire) || fiber_child_lock.owns_lock() || fiber_memory_lock.has_value()) return "AGC_GUEST_GROW_CONTEXT";
   if(epoch_depth_guest!=1 || epoch_exclusive_guest || epoch_released_guest) return "AGC_GUEST_GROW_EPOCH";
   g_current_import.store(&import);
   if(!PthreadGuestCallback(growth.entry,false) || !M::CheckFiberEntry(growth.entry) ||
      growth.entry==g->done || growth.entry==g->error_trap ||
      (growth.entry>=g->thunk_page && growth.entry-g->thunk_page<ThunkPageSize)) return "AGC_GUEST_GROW_TARGET";
#if defined(KYTY_FEX_TEST_HOOKS)
   LockOrderCheck(4,"agc_grow_callback");
#endif
   constexpr const char* return_stack_refusal="AGC_GUEST_GROW_RETURN_STACK";
   const uint64_t args[6]={growth.buffer,growth.minimum_dw,growth.user_data};
   const uint64_t xmm[8][2]={};
   RunResult callback;
   try {
    struct GrowthCallbackScope {
     explicit GrowthCallbackScope(uint64_t rsp) { agc_growth_outer_rsp=rsp; }
     ~GrowthCallbackScope() { agc_growth_outer_rsp=0; }
    } scope(rsp);
    callback=Run(growth.entry,args,xmm,0,"AGC command buffer growth",return_stack_refusal);
   }
   catch(...) { return "AGC_GUEST_GROW_EXCEPTION"; }
   if(callback.thread_exit) { g->exit_requested=false; return "AGC_GUEST_GROW_THREAD_EXIT"; }
   if(!callback.returned) return callback.reason==return_stack_refusal ? return_stack_refusal : "AGC_GUEST_GROW_STOP";
   const auto accepted=uint8_t(callback.rax);
   if(accepted>1) return "AGC_GUEST_GROW_RESULT";
   if(!accepted) return "AGC_GUEST_GROW_FAILED";
   if(first_stop_state.load(std::memory_order_acquire)) return "AGC_GUEST_GROW_STOP";
   growth.return_cell=rsp;
   return attempt();
#else
   return nullptr;
#endif
  };
#endif
  if(import.dbg_name=="Gen5::AgcAcbPushMarker" || import.dbg_name=="Gen5::AgcDcbPushMarker") {
   const bool acb=import.dbg_name=="Gen5::AgcAcbPushMarker";
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcAcbOrDcbPushMarkerGuest(acb,0,call.gp[1],uint32_t(call.gp[2]),packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes,uint64_t string,uint64_t length) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_PUSH_MARKER_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_PUSH_MARKER_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcPushMarker,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcPushMarker,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_PUSH_MARKER_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_marker_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_PUSH_MARKER_HEADER_ALIAS";
     if(string!=0) {
      const Libs::LibKernel::Memory::FiberProtectedRange input{string,length,"agc_marker_string"};
      for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
       if(address<string+length && string<address+size) return "AGC_PUSH_MARKER_STRING_ALIAS";
       const long string_alias=Libs::LibKernel::Memory::DirectAliasEntry(address,size,&input,1);
       if(string_alias==-2) return "INVENTORY_UNPROVEN";
       if(string_alias>=0) return "AGC_PUSH_MARKER_STRING_ALIAS";
      }
     }
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_PUSH_MARKER_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_PUSH_MARKER_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_PUSH_MARKER_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcAcbOrDcbPushMarkerGuest(acb,call.gp[0],call.gp[1],uint32_t(call.gp[2]),writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbContextStateOp") {
   uint64_t result=0;
   if(call.gp[0]==0 || uint32_t(call.gp[1])>3) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbContextStateOpGuest(0,uint32_t(call.gp[1]),packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_CONTEXT_STATE_OP_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_CONTEXT_STATE_OP_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcContextStateOp,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcContextStateOp,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_CONTEXT_STATE_OP_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_context_state_op_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_CONTEXT_STATE_OP_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_CONTEXT_STATE_OP_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_CONTEXT_STATE_OP_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_CONTEXT_STATE_OP_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbContextStateOpGuest(call.gp[0],uint32_t(call.gp[1]),writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcAcbAcquireMem") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcAcbAcquireMemGuest(0,uint32_t(call.gp[1]),call.gp[2],call.gp[3],uint32_t(call.gp[4]),packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_ACB_ACQUIRE_MEM_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_ACB_ACQUIRE_MEM_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcAcbAcquireMem,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcAcbAcquireMem,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_ACB_ACQUIRE_MEM_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_acb_acquire_mem_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_ACB_ACQUIRE_MEM_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_ACB_ACQUIRE_MEM_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_ACB_ACQUIRE_MEM_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_ACB_ACQUIRE_MEM_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcAcbAcquireMemGuest(call.gp[0],uint32_t(call.gp[1]),call.gp[2],call.gp[3],uint32_t(call.gp[4]),writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcAcbDmaData") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcAcbDmaDataGuest(call.gp,call.stack_args,packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_ACB_DMA_DATA_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_ACB_DMA_DATA_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcAcbDmaData,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcAcbDmaData,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_ACB_DMA_DATA_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_acb_dma_data_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_ACB_DMA_DATA_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_ACB_DMA_DATA_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_ACB_DMA_DATA_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_ACB_DMA_DATA_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcAcbDmaDataGuest(call.gp,call.stack_args,writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbAcquireMem") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbAcquireMemGuest(call.gp,call.stack_args,packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_DCB_ACQUIRE_MEM_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_DCB_ACQUIRE_MEM_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcDcbAcquireMem,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcDcbAcquireMem,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_DCB_ACQUIRE_MEM_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_dcb_acquire_mem_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_DCB_ACQUIRE_MEM_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_DCB_ACQUIRE_MEM_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_DCB_ACQUIRE_MEM_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_DCB_ACQUIRE_MEM_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbAcquireMemGuest(call.gp,call.stack_args,writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbWriteData") {
   uint64_t result=0;
   if(call.gp[0]==0 || call.gp[4]==0 || uint32_t(call.gp[5])>=0x3ffeu) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbWriteDataGuest(call.gp,call.stack_args,packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes,uint64_t source,uint64_t source_bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_WRITE_DATA_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_WRITE_DATA_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcWriteData,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcWriteData,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_WRITE_DATA_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_write_data_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_WRITE_DATA_HEADER_ALIAS";
     if(source_bytes!=0) {
      if((source<header+56 && header<source+source_bytes) || (source<packet+bytes && packet<source+source_bytes)) return "AGC_WRITE_DATA_SOURCE_ALIAS";
      const Libs::LibKernel::Memory::FiberProtectedRange ranges[]{{header,56,"agc_write_data_header"},{packet,bytes,"agc_write_data_packet"}};
      const long source_alias=Libs::LibKernel::Memory::DirectAliasEntry(source,source_bytes,ranges,2);
      if(source_alias==-2) return "INVENTORY_UNPROVEN";
      if(source_alias>=0) return "AGC_WRITE_DATA_SOURCE_ALIAS";
     }
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_WRITE_DATA_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_WRITE_DATA_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_WRITE_DATA_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbWriteDataGuest(call.gp,call.stack_args,writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcCbNop") {
   uint64_t result=0;
   const auto count=uint32_t(call.gp[1]);
   if(call.gp[0]==0 || count<2) {
#if defined(KYTY_FEX_GUEST)
    std::unique_lock registry(child_registry_mutex,std::defer_lock);
    std::optional<Libs::LibKernel::Memory::FiberMemoryGuard> memory;
    if(call.gp[0] && count==1) {
     registry.lock();
     memory.emplace();
    }
#endif
    if(const char* error=Libs::Graphics::Agc::AgcCbNopGuest(call.gp[0],count,packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_CB_NOP_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_CB_NOP_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcCbNop,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcCbNop,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_CB_NOP_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_cb_nop_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_CB_NOP_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_CB_NOP_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_CB_NOP_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_CB_NOP_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcCbNopGuest(call.gp[0],count,writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  const auto draw_packet=[&](uint64_t& result,auto encode) -> const char* {
   if(call.gp[0]==0) return encode(packet_map,nullptr);
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_DRAW_INDEX_AUTO_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_DRAW_INDEX_AUTO_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcDrawIndexAuto,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcDrawIndexAuto,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_DRAW_INDEX_AUTO_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_draw_index_auto_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_DRAW_INDEX_AUTO_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_DRAW_INDEX_AUTO_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_DRAW_INDEX_AUTO_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_DRAW_INDEX_AUTO_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    return write_agc_packet(packet_map,[&](auto map) { return encode(map,outputs); });
#else
    return "INVENTORY_UNPROVEN";
#endif
  };
#if defined(KYTY_FEX_GUEST)
  if(AgcDcbDrawIndexBinding(import.dbg_name,import.name,import.signature) || import.dbg_name=="Gen5::AgcDcbDrawIndirect") {
   const bool indirect=import.dbg_name=="Gen5::AgcDcbDrawIndirect";
   if(!Common::GuestMemory::FexDomain()) { g_current_import.store(nullptr); return halt("AGC_DRAW_INDEX_BIASED_RENDERER_REQUIRED"); }
   uint64_t result=0;
   const auto encode=[&](auto map,Libs::Graphics::Agc::GuestPacketOutputsFn outputs) {
    const auto checked_outputs=[outputs,rsp](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     if(!outputs) return "AGC_GUEST_OUTPUT_AUTHORITY";
     if(const char* error=outputs(header,packet,bytes)) return error;
     if(const char* error=CheckHleOutputResources(header+16,8,rsp,"AGC_DRAW_INDEX_OUTPUT_FIBER")) return error;
     return CheckHleOutputResources(packet,bytes,rsp,"AGC_DRAW_INDEX_OUTPUT_FIBER");
    };
    using namespace Libs::Graphics::Agc;
    return indirect ? AgcDcbDrawIndirectGuest(call.gp[0],uint32_t(call.gp[1]),call.gp[2],map,checked_outputs,&result) :
                      AgcDcbDrawIndexGuest(call.gp[0],uint32_t(call.gp[1]),call.gp[2],call.gp[3],map,checked_outputs,&result);
   };
   if(const char* error=draw_packet(result,encode)) { g_current_import.store(nullptr); return halt(error); }
   call.rax=result; system_param_call=true;
  }
#endif
  if(import.dbg_name=="Gen5::AgcDcbDrawIndexAuto" || import.dbg_name=="Gen5::AgcDcbDrawIndexOffset") {
   const bool offset=import.dbg_name=="Gen5::AgcDcbDrawIndexOffset";
   uint64_t result=0;
   const auto encode=[&](auto map,Libs::Graphics::Agc::GuestPacketOutputsFn outputs) {
    using namespace Libs::Graphics::Agc;
    return offset ? AgcDcbDrawIndexOffsetGuest(call.gp[0],uint32_t(call.gp[1]),uint32_t(call.gp[2]),call.gp[3],map,outputs,&result)
                  : AgcDcbDrawIndexAutoGuest(call.gp[0],uint32_t(call.gp[1]),call.gp[2],map,outputs,&result);
   };
   if(const char* error=draw_packet(result,encode)) return halt(error);
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbEventWrite") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbEventWriteGuest(0,uint8_t(call.gp[1]),call.gp[2],packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_DCB_EVENT_WRITE_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_DCB_EVENT_WRITE_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcDcbEventWrite,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcDcbEventWrite,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_DCB_EVENT_WRITE_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_dcb_event_write_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_DCB_EVENT_WRITE_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_DCB_EVENT_WRITE_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_DCB_EVENT_WRITE_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_DCB_EVENT_WRITE_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbEventWriteGuest(call.gp[0],uint8_t(call.gp[1]),call.gp[2],writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcAcbEventWrite") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcAcbEventWriteGuest(0,uint8_t(call.gp[1]),packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_ACB_EVENT_WRITE_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_ACB_EVENT_WRITE_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcAcbEventWrite,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcAcbEventWrite,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_ACB_EVENT_WRITE_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_acb_event_write_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_ACB_EVENT_WRITE_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_ACB_EVENT_WRITE_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_ACB_EVENT_WRITE_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_ACB_EVENT_WRITE_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcAcbEventWriteGuest(call.gp[0],uint8_t(call.gp[1]),writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcCbDispatch") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcCbDispatchGuest(0,uint32_t(call.gp[1]),uint32_t(call.gp[2]),uint32_t(call.gp[3]),uint32_t(call.gp[4]),packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_DISPATCH_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_DISPATCH_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcDispatch,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcDispatch,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_DISPATCH_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_dispatch_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_DISPATCH_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_DISPATCH_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_DISPATCH_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_DISPATCH_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcCbDispatchGuest(call.gp[0],uint32_t(call.gp[1]),uint32_t(call.gp[2]),uint32_t(call.gp[3]),uint32_t(call.gp[4]),writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbSetIndexBuffer") {
   uint64_t result=0;
   if(call.gp[0]!=0 && (call.gp[1]&1u)!=0) return halt("AGC_SET_INDEX_BUFFER_ADDRESS");
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbSetIndexBufferGuest(call.gp[0],call.gp[1],packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_SET_INDEX_BUFFER_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_SET_INDEX_BUFFER_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcSetIndexBuffer,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcSetIndexBuffer,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_SET_INDEX_BUFFER_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_set_index_buffer_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_SET_INDEX_BUFFER_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_SET_INDEX_BUFFER_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_SET_INDEX_BUFFER_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_SET_INDEX_BUFFER_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbSetIndexBufferGuest(call.gp[0],call.gp[1],writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbSetBaseIndirectArgs") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbSetBaseIndirectArgsGuest(call.gp[0],uint32_t(call.gp[1]),reinterpret_cast<const volatile void*>(call.gp[2]),packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_SET_BASE_INDIRECT_ARGS_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_SET_BASE_INDIRECT_ARGS_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcSetBaseIndirectArgs,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcSetBaseIndirectArgs,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_SET_BASE_INDIRECT_ARGS_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_set_base_indirect_args_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_SET_BASE_INDIRECT_ARGS_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_SET_BASE_INDIRECT_ARGS_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_SET_BASE_INDIRECT_ARGS_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_SET_BASE_INDIRECT_ARGS_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbSetBaseIndirectArgsGuest(call.gp[0],uint32_t(call.gp[1]),reinterpret_cast<const volatile void*>(call.gp[2]),writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbStallCommandBufferParser") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbStallCommandBufferParserGuest(0,packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_STALL_COMMAND_BUFFER_PARSER_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_STALL_COMMAND_BUFFER_PARSER_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcStallParser,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcStallParser,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_STALL_COMMAND_BUFFER_PARSER_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_stall_command_buffer_parser_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_STALL_COMMAND_BUFFER_PARSER_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_STALL_COMMAND_BUFFER_PARSER_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_STALL_COMMAND_BUFFER_PARSER_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_STALL_COMMAND_BUFFER_PARSER_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbStallCommandBufferParserGuest(call.gp[0],writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbSetIndexCount") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbSetIndexCountGuest(0,uint32_t(call.gp[1]),packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_SET_INDEX_COUNT_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_SET_INDEX_COUNT_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcSetIndexCount,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcSetIndexCount,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_SET_INDEX_COUNT_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_set_index_count_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_SET_INDEX_COUNT_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_SET_INDEX_COUNT_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_SET_INDEX_COUNT_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_SET_INDEX_COUNT_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbSetIndexCountGuest(call.gp[0],uint32_t(call.gp[1]),writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbDmaData") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbDmaDataGuest(call.gp,call.stack_args,packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_DCB_DMA_DATA_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_DCB_DMA_DATA_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcDcbDmaData,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcDcbDmaData,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_DCB_DMA_DATA_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_dcb_dma_data_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_DCB_DMA_DATA_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_DCB_DMA_DATA_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_DCB_DMA_DATA_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_DCB_DMA_DATA_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbDmaDataGuest(call.gp,call.stack_args,writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbGetLodStats") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbGetLodStatsGuest(call.gp,call.stack_args,packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_GET_LOD_STATS_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_GET_LOD_STATS_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcGetLodStats,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcGetLodStats,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_GET_LOD_STATS_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_get_lod_stats_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_GET_LOD_STATS_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_GET_LOD_STATS_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_GET_LOD_STATS_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_GET_LOD_STATS_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbGetLodStatsGuest(call.gp,call.stack_args,writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbDrawIndexIndirect") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbDrawIndexIndirectGuest(0,uint32_t(call.gp[1]),call.gp[2],packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_DRAW_INDEX_INDIRECT_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_DRAW_INDEX_INDIRECT_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcDrawIndexIndirect,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcDrawIndexIndirect,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_DRAW_INDEX_INDIRECT_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_draw_index_indirect_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_DRAW_INDEX_INDIRECT_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_DRAW_INDEX_INDIRECT_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_DRAW_INDEX_INDIRECT_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_DRAW_INDEX_INDIRECT_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbDrawIndexIndirectGuest(call.gp[0],uint32_t(call.gp[1]),call.gp[2],writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbWaitUntilSafeForRendering") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbWaitUntilSafeForRenderingGuest(0,uint32_t(call.gp[1]),uint32_t(call.gp[2]),packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    uint64_t own_stack=0,own_size=0;
    const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
    RegistryReadHold registry; // read-only hold (writes no inventory source but principal_stack_guest); bit 32: a reader of R
    if(!g->child) {
     if(!own_known) return halt("INVENTORY_UNPROVEN");
     registry.Principal(own_stack,own_size);
    }
    Libs::LibKernel::Memory::FiberMemoryGuard memory;
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_WAIT_SAFE_RENDERING_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_WAIT_SAFE_RENDERING_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcWaitSafeRendering,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcWaitSafeRendering,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_WAIT_SAFE_RENDERING_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_wait_safe_rendering_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_WAIT_SAFE_RENDERING_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_WAIT_SAFE_RENDERING_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_WAIT_SAFE_RENDERING_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_WAIT_SAFE_RENDERING_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=Libs::Graphics::Agc::AgcDcbWaitUntilSafeForRenderingGuest(call.gp[0],uint32_t(call.gp[1]),uint32_t(call.gp[2]),packet_map,outputs,&result)) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbDispatchIndirect" || import.dbg_name=="Gen5::AgcAcbDispatchIndirect") {
   const bool absolute=import.dbg_name=="Gen5::AgcAcbDispatchIndirect";
   uint64_t result=0;
   const auto encode=[&](auto map,Libs::Graphics::Agc::GuestPacketOutputsFn outputs) {
    using namespace Libs::Graphics::Agc;
    return absolute ? AgcAcbDispatchIndirectGuest(call.gp[0],call.gp[1],uint32_t(call.gp[2]),map,outputs,&result)
                    : AgcDcbDispatchIndirectGuest(call.gp[0],uint32_t(call.gp[1]),uint32_t(call.gp[2]),map,outputs,&result);
   };
   if(call.gp[0]==0) {
    if(const char* error=encode(packet_map,nullptr)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_DISPATCH_INDIRECT_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_DISPATCH_INDIRECT_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcDispatchIndirect,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcDispatchIndirect,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_DISPATCH_INDIRECT_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_dispatch_indirect_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_DISPATCH_INDIRECT_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_DISPATCH_INDIRECT_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_DISPATCH_INDIRECT_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_DISPATCH_INDIRECT_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto map) { return encode(map,outputs); })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbSetIndexSize_0600") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcUnknownKRzWekV120Guest(0,uint32_t(call.gp[1]),uint32_t(call.gp[2]),uint32_t(call.gp[3]),packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_UNKNOWN_KRZ_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_UNKNOWN_KRZ_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcUnknownKRz,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcUnknownKRz,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_UNKNOWN_KRZ_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_unknown_krz_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_UNKNOWN_KRZ_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_UNKNOWN_KRZ_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_UNKNOWN_KRZ_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_UNKNOWN_KRZ_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcUnknownKRzWekV120Guest(call.gp[0],uint32_t(call.gp[1]),uint32_t(call.gp[2]),uint32_t(call.gp[3]),writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbSetNumInstances") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbSetNumInstancesGuest(0,uint32_t(call.gp[1]),packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_NUM_INSTANCES_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_NUM_INSTANCES_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcNumInstances,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcNumInstances,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_NUM_INSTANCES_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_num_instances_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_NUM_INSTANCES_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_NUM_INSTANCES_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_NUM_INSTANCES_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_NUM_INSTANCES_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbSetNumInstancesGuest(call.gp[0],uint32_t(call.gp[1]),writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbSetFlip") {
   if(!call.gp[0]) return halt("AGC_SET_FLIP_NULL_BUFFER");
   if(Common::GuestMemory::X86PathFlip()) {
    // X86PathFlip: the 6-dword R_FLIP packet and the cursor written in place by this thread, as on x86 and as Metaspero
    // (identity view, HlePointer serves a page the x86 tracker watches). The CP runs it in DCB order (CpOpLegacyFlip, drained
    // before as a non-pipelined packet, then Flip: completion deferred behind the labels). The submission queue's mutex orders
    // these writes before the CP reads them. Capacity is checked first: a grow callback is guest code and refuses by name.
    // As the other AGC encoders (AgcGuestPacket, write_agc_packet): an aligned header, written under G, no output on active
    // code or on a header a growth claims, and the packet does not overlap the header.
    if(call.gp[0]%8) return halt("AGC_SET_FLIP_HEADER_ALIGNMENT");
    uint64_t result=0;
    const char* error=[&]() -> const char* {
#if defined(KYTY_FEX_GUEST)
     namespace M=Libs::LibKernel::Memory;
     M::FiberMemoryGuard memory;
     // The cells this call must keep, as CheckHleOutputResources: its return cell and, in a fiber, the fiber's canary,
     // terminal cell and thread return cell. Fiber mutations hold the memory guard held here. The writer checks each output on
     // the address it writes (map below, captureless: the cells are this thread's).
     static thread_local std::array<M::FiberProtectedRange,4> flip_cells;
     static thread_local size_t flip_cell_count=0;
     flip_cells[0]={rsp,8,"hle_return_cell"}; flip_cell_count=1;
     if(g->active_fiber_guest || Libs::Fiber::HasActiveContext()) {
      const auto fiber=fibers_guest.find(g->active_fiber_guest);
      if(!Libs::Fiber::fex_active_context || fiber==fibers_guest.end() || fiber->second.runner!=PthreadCurrentToken()) return "AGC_SET_FLIP_FIBER_REFUSED";
      const auto& f=fiber->second;
      if(!Common::GuestMemory::Valid(f.stack,f.size) || f.size<16 || rsp<f.stack || rsp-f.stack>f.size-8) return "AGC_SET_FLIP_FIBER_REFUSED";
      flip_cells[1]={f.stack,8,"fiber_low_canary"};
      flip_cells[2]={((f.stack+f.size)&~uint64_t(15))-8,8,"fiber_terminal_cell"};
      flip_cells[3]={g->fiber_thread_context[8],8,"thread_return_cell"};
      flip_cell_count=flip_cells.size();
     }
     const Libs::Graphics::Agc::GuestRangeFn map=+[](uint64_t address,uint64_t size,bool write,uint64_t* host) -> bool {
      const char* branch=nullptr;
      return HlePointer(address,size,write,host) && (!write || (!ActiveCodeGuest(address,size,&branch) && AgcGrowthClaim::Check(address,size)==nullptr &&
                                                              M::CheckFiberRanges(address,size,flip_cells.data(),flip_cell_count)==nullptr));
     };
#else
     const Libs::Graphics::Agc::GuestRangeFn map=HlePointer;
#endif
     // The packet's overlap with the header is refused inside, on the header snapshot it writes from.
     return Libs::Graphics::Agc::AgcDcbSetFlipGuest(call.gp[0],uint32_t(call.gp[1]),int32_t(uint32_t(call.gp[2])),uint32_t(call.gp[3]),int64_t(call.gp[4]),map,&result);
    }();
    if(error) return halt(error);
    call.rax=result; system_param_call=true;
   } else {
#if defined(KYTY_FEX_GUEST)
   if(!set_flip_transaction) return halt("AGC_SET_FLIP_AUTHORITY_REFUSED");
   uint64_t result=0;
   SetFlipCallerCheck caller_check;
   caller_check[0]='\0';
   const char* error=SetFlipGuest(set_flip_hold ? &*set_flip_hold : nullptr,rsp,caller,call,&result,caller_check);
   if(error) return halt(error,caller_check.data());
   call.rax=result; system_param_call=true;
#else
   return halt("AGC_SET_FLIP_PREREQUISITES_DISABLED");
#endif
   }
  }
  if(import.dbg_name=="Gen5::AgcDcbPopMarker" || import.dbg_name=="Gen5::AgcAcbPopMarker") {
   uint64_t result=0;
   if(call.gp[0]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcDcbPopMarkerGuest(0,packet_map,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_POP_MARKER_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_POP_MARKER_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcPopMarker,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcPopMarker,address,size,*hit); return error; }
     }
     if(packet<header+56 && header<packet+bytes) return "AGC_POP_MARKER_HEADER_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_pop_marker_header"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_POP_MARKER_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
     uint64_t cursor_host=0,packet_host=0;
     if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_POP_MARKER_OUTPUT";
     if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_POP_MARKER_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_POP_MARKER_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
     return Libs::Graphics::Agc::AgcDcbPopMarkerGuest(call.gp[0],writer_map,outputs,&result);
    })) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   call.rax=result; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcDcbWaitRegMem" || import.dbg_name=="Gen5::AgcAcbWaitRegMem") {
#if defined(KYTY_FEX_GUEST)
   namespace M=Libs::LibKernel::Memory;
   const bool acb=import.dbg_name=="Gen5::AgcAcbWaitRegMem";
   uint64_t result=0;
   const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes,uint64_t target,uint64_t target_bytes) -> const char* {
    for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
     if(!Common::GuestMemory::Valid(address,size)) return "AGC_WAIT_REG_MEM_OUTPUT_BOUNDS";
     const char* branch=nullptr;
     if(ActiveCodeGuest(address,size,&branch)) return "AGC_WAIT_REG_MEM_OUTPUT_CODE";
     const InventoryEntry* hit=nullptr;
     if(const char* error=InventoryOutput(OpAgcWaitRegMem,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcWaitRegMem,address,size,*hit); return error; }
    }
    const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_wait_reg_mem_header"};
    for(const auto& [address,size]:{std::pair{packet,bytes},std::pair{target,target_bytes}}) {
     if(size==0) continue;
     if(address<header+56 && header<address+size) return "AGC_WAIT_REG_MEM_HEADER_ALIAS";
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(address,size,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_WAIT_REG_MEM_HEADER_ALIAS";
    }
    if(target_bytes!=0) {
     if(packet<target+target_bytes && target<packet+bytes) return "AGC_WAIT_REG_MEM_ADDRESS_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange input{target,target_bytes,"agc_wait_reg_mem_address"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&input,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_WAIT_REG_MEM_ADDRESS_ALIAS";
    }
#if defined(KYTY_FEX_GUEST)
    uint64_t cursor_host=0,packet_host=0;
    if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_WAIT_REG_MEM_OUTPUT";
    if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_WAIT_REG_MEM_CPU_DESTINATION";
    return nullptr;
#else
    return "AGC_WAIT_REG_MEM_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   if(const char* error=write_agc_packet(packet_map,[&](auto map) {
    return Libs::Graphics::Agc::AgcWaitRegMemGuest(acb,call.gp,call.stack_args,map,outputs,&result);
   })) return halt(error);
   call.rax=result; system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
  }
  if(import.dbg_name=="Gen5::AgcCbReleaseMem") {
#if defined(KYTY_FEX_GUEST)
   const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes,uint64_t destination,uint64_t destination_bytes,bool reference_clock) -> const char* {
    namespace M=Libs::LibKernel::Memory;
    uint64_t destination_host=0;
    const bool host_write=destination_bytes && HlePointer(destination,destination_bytes,true,&destination_host);
#if defined(KYTY_FEX_GUEST)
    const bool deferred_direct=reference_clock && M::AgcReferenceClockDirectDestination(destination);
#else
    (void)reference_clock;
    const bool deferred_direct=false;
#endif
    if(destination_bytes && !host_write && !deferred_direct) return "AGC_RELEASE_MEM_DESTINATION";
    for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes},std::pair{destination,destination_bytes}}) {
     if(size==0) continue;
     if(!Common::GuestMemory::Valid(address,size)) return "AGC_RELEASE_MEM_OUTPUT_BOUNDS";
     const char* branch=nullptr;
     if(ActiveCodeGuest(address,size,&branch)) return "AGC_RELEASE_MEM_OUTPUT_CODE";
     const InventoryEntry* hit=nullptr;
     if(const char* error=InventoryOutput(OpAgcReleaseMem,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcReleaseMem,address,size,*hit); return error; }
    }
    const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_release_mem_header"};
    for(const auto& [address,size]:{std::pair{packet,bytes},std::pair{destination,destination_bytes}}) {
     if(size==0) continue;
     if(address<header+56 && header<address+size) return "AGC_RELEASE_MEM_HEADER_ALIAS";
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(address,size,&range,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_RELEASE_MEM_HEADER_ALIAS";
    }
    if(destination_bytes!=0) {
     if(packet<destination+destination_bytes && destination<packet+bytes) return "AGC_RELEASE_MEM_DESTINATION_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange target{destination,destination_bytes,"agc_release_mem_destination"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&target,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_RELEASE_MEM_DESTINATION_ALIAS";
    }
#if defined(KYTY_FEX_GUEST)
    for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
     uint64_t host=0;
     if(!HlePointer(address,size,true,&host)) return "AGC_RELEASE_MEM_OUTPUT";
     if(!M::CpuDestination(address,host,size)) return "AGC_RELEASE_MEM_CPU_DESTINATION";
    }
    if(destination_bytes && !deferred_direct) {
     if(!HlePointer(destination,destination_bytes,true,&destination_host)) return "AGC_RELEASE_MEM_OUTPUT";
     if(!M::CpuDestination(destination,destination_host,destination_bytes)) return "AGC_RELEASE_MEM_CPU_DESTINATION";
    }
    return nullptr;
#else
    return "AGC_RELEASE_MEM_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   uint64_t result=0;
   if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
    return Libs::Graphics::Agc::AgcCbReleaseMemGuest(call.gp,call.stack_args,writer_map,outputs,&result);
   })) return halt(error);
   call.rax=result; system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
  }
  if(import.dbg_name=="Gen5::AgcAcbResetQueue" || import.dbg_name=="Gen5::AgcDcbResetQueue") {
#if defined(KYTY_FEX_GUEST)
   const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes) -> const char* {
    for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
     if(!Common::GuestMemory::Valid(address,size)) return "AGC_RESET_QUEUE_OUTPUT_BOUNDS";
     const char* branch=nullptr;
     if(ActiveCodeGuest(address,size,&branch)) return "AGC_RESET_QUEUE_OUTPUT_CODE";
     const InventoryEntry* hit=nullptr;
     if(const char* error=InventoryOutput(OpAgcResetQueue,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcResetQueue,address,size,*hit); return error; }
    }
    if(packet<header+56 && header<packet+bytes) return "AGC_RESET_QUEUE_HEADER_ALIAS";
    const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_reset_queue_header"};
    const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
    if(alias==-2) return "INVENTORY_UNPROVEN";
    if(alias>=0) return "AGC_RESET_QUEUE_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
    uint64_t cursor_host=0,packet_host=0;
    if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_RESET_QUEUE_OUTPUT";
    if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_RESET_QUEUE_CPU_DESTINATION";
    return nullptr;
#else
    return "AGC_RESET_QUEUE_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   const bool acb=import.dbg_name=="Gen5::AgcAcbResetQueue";
   uint64_t result=0;
   if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
    return Libs::Graphics::Agc::AgcAcbOrDcbResetQueueGuest(acb,call.gp[0],uint32_t(call.gp[1]),acb ? 0 : uint32_t(call.gp[2]),writer_map,outputs,&result);
   })) return halt(error);
   call.rax=result; system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
  }
  if(import.dbg_name=="Gen5::AgcWriteDataPatchSetAddressOrOffset") {
#if defined(KYTY_FEX_GUEST)
   uint64_t own_stack=0,own_size=0;
   const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
   RegistryReadHold registry; // read-only hold (writes no inventory source but principal_stack_guest); bit 32: a reader of R
   if(!g->child) {
    if(!own_known) return halt("INVENTORY_UNPROVEN");
    registry.Principal(own_stack,own_size);
   }
   Libs::LibKernel::Memory::FiberMemoryGuard memory;
   const auto outputs=+[](uint64_t address,uint64_t bytes) -> const char* {
    if(!Common::GuestMemory::Valid(address,bytes)) return "AGC_WRITE_DATA_PATCH_OUTPUT_BOUNDS";
    const char* branch=nullptr;
    if(ActiveCodeGuest(address,bytes,&branch)) return "AGC_WRITE_DATA_PATCH_OUTPUT_CODE";
    const InventoryEntry* hit=nullptr;
    if(const char* error=InventoryOutput(OpAgcWriteDataPatch,address,bytes,{},&hit)) { if(hit) InventoryRefusal(OpAgcWriteDataPatch,address,bytes,*hit); return error; }
#if defined(KYTY_FEX_GUEST)
    uint64_t host=0;
    if(!HlePointer(address,bytes,true,&host)) return "AGC_WRITE_DATA_PATCH_OUTPUT";
    if(!Libs::LibKernel::Memory::CpuDestination(address,host,bytes)) return "AGC_WRITE_DATA_PATCH_CPU_DESTINATION";
    return nullptr;
#else
    return "AGC_WRITE_DATA_PATCH_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   int result=0;
   if(const char* error=Libs::Graphics::Agc::AgcWriteDataPatchSetAddressOrOffsetGuest(call.gp[0],call.gp[1],HlePointer,outputs,&result)) return halt(error);
   call.rax=uint64_t(int64_t(result)); system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
  }
  if(import.dbg_name=="Gen5::AgcWaitRegMemPatchAddress") {
#if defined(KYTY_FEX_GUEST)
   uint64_t own_stack=0,own_size=0;
   const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
   RegistryReadHold registry; // read-only hold (writes no inventory source but principal_stack_guest); bit 32: a reader of R
   if(!g->child) {
    if(!own_known) return halt("INVENTORY_UNPROVEN");
    registry.Principal(own_stack,own_size);
   }
   Libs::LibKernel::Memory::FiberMemoryGuard memory;
   const auto outputs=+[](uint64_t address,uint64_t bytes) -> const char* {
    if(!Common::GuestMemory::Valid(address,bytes)) return "AGC_WAIT_PATCH_OUTPUT_BOUNDS";
    const char* branch=nullptr;
    if(ActiveCodeGuest(address,bytes,&branch)) return "AGC_WAIT_PATCH_OUTPUT_CODE";
    const InventoryEntry* hit=nullptr;
    if(const char* error=InventoryOutput(OpAgcWaitPatchAddress,address,bytes,{},&hit)) { if(hit) InventoryRefusal(OpAgcWaitPatchAddress,address,bytes,*hit); return error; }
#if defined(KYTY_FEX_GUEST)
    uint64_t host=0;
    if(!HlePointer(address,bytes,true,&host)) return "AGC_WAIT_PATCH_OUTPUT";
    if(!Libs::LibKernel::Memory::CpuDestination(address,host,bytes)) return "AGC_WAIT_PATCH_CPU_DESTINATION";
    return nullptr;
#else
    return "AGC_WAIT_PATCH_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   int result=0;
   if(const char* error=Libs::Graphics::Agc::AgcWaitRegMemPatchAddressGuest(call.gp[0],call.gp[1],HlePointer,outputs,&result)) return halt(error);
   call.rax=uint64_t(int64_t(result)); system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
  }
  if(import.dbg_name=="Gen5::AgcQueueEndOfPipeActionPatchAddress") {
#if defined(KYTY_FEX_GUEST)
   uint64_t own_stack=0,own_size=0;
   const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
   RegistryReadHold registry; // read-only hold (writes no inventory source but principal_stack_guest); bit 32: a reader of R
   if(!g->child) {
    if(!own_known) return halt("INVENTORY_UNPROVEN");
    registry.Principal(own_stack,own_size);
   }
   Libs::LibKernel::Memory::FiberMemoryGuard memory;
   const auto outputs=+[](uint64_t address,uint64_t bytes) -> const char* {
    if(!Common::GuestMemory::Valid(address,bytes)) return "AGC_EOP_PATCH_OUTPUT_BOUNDS";
    const char* branch=nullptr;
    if(ActiveCodeGuest(address,bytes,&branch)) return "AGC_EOP_PATCH_OUTPUT_CODE";
    const InventoryEntry* hit=nullptr;
    if(const char* error=InventoryOutput(OpAgcEopPatchAddress,address,bytes,{},&hit)) { if(hit) InventoryRefusal(OpAgcEopPatchAddress,address,bytes,*hit); return error; }
#if defined(KYTY_FEX_GUEST)
    uint64_t host=0;
    if(!HlePointer(address,bytes,true,&host)) return "AGC_EOP_PATCH_OUTPUT";
    if(!Libs::LibKernel::Memory::CpuDestination(address,host,bytes)) return "AGC_EOP_PATCH_CPU_DESTINATION";
    return nullptr;
#else
    return "AGC_EOP_PATCH_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   int result=0;
   if(const char* error=Libs::Graphics::Agc::AgcQueueEndOfPipeActionPatchAddressGuest(call.gp[0],call.gp[1],HlePointer,outputs,&result)) return halt(error);
   call.rax=uint64_t(int64_t(result)); system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
  }
  if(import.dbg_name=="Gen5::AgcGetDataPacketPayloadAddress") {
   if(call.gp[0]==0) return halt("AGC_PAYLOAD_ADDRESS_NULL");
#if defined(KYTY_FEX_GUEST)
   uint64_t own_stack=0,own_size=0;
   const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
   RegistryReadHold registry; // read-only hold (writes no inventory source but principal_stack_guest); bit 32: a reader of R
   if(!g->child) {
    if(!own_known) return halt("INVENTORY_UNPROVEN");
    registry.Principal(own_stack,own_size);
   }
   Libs::LibKernel::Memory::FiberMemoryGuard memory;
   const auto outputs=+[](uint64_t address) -> const char* {
    const char* branch=nullptr;
    if(ActiveCodeGuest(address,8,&branch)) return "AGC_PAYLOAD_ADDRESS_OUTPUT_CODE";
    const InventoryEntry* hit=nullptr;
    if(const char* error=InventoryOutput(OpAgcPayloadAddress,address,8,{},&hit)) { if(hit) InventoryRefusal(OpAgcPayloadAddress,address,8,*hit); return error; }
#if defined(KYTY_FEX_GUEST)
    uint64_t host=0;
    if(!HlePointer(address,8,true,&host)) return "AGC_PAYLOAD_ADDRESS_OUTPUT";
    if(!Libs::LibKernel::Memory::CpuDestination(address,host,8)) return "AGC_PAYLOAD_ADDRESS_CPU_DESTINATION";
    return nullptr;
#else
    return "AGC_PAYLOAD_ADDRESS_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   int type=0; const uint32_t type_bits=uint32_t(call.gp[2]); std::memcpy(&type,&type_bits,sizeof(type));
   int result=0;
   if(const char* error=Libs::Graphics::Agc::AgcGetDataPacketPayloadAddressGuest(call.gp[0],call.gp[1],type,HlePointer,outputs,&result)) return halt(error);
   SetSysvResult(&call,result); system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
  }
  if(import.dbg_name=="Gen5::AgcCbSetShRegisterRangeDirect") {
   if(call.gp[0]==0) return halt("AGC_SH_RANGE_NULL");
#if defined(KYTY_FEX_GUEST)
   const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes,uint64_t values,uint64_t value_bytes) -> const char* {
    for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
     if(!Common::GuestMemory::Valid(address,size)) return "AGC_SH_RANGE_OUTPUT_BOUNDS";
     const char* branch=nullptr;
     if(ActiveCodeGuest(address,size,&branch)) return "AGC_SH_RANGE_OUTPUT_CODE";
     const InventoryEntry* hit=nullptr;
     if(const char* error=InventoryOutput(OpAgcShRange,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcShRange,address,size,*hit); return error; }
    }
    if(value_bytes!=0) {
     const Libs::LibKernel::Memory::FiberProtectedRange input{values,value_bytes,"agc_sh_range_values"};
     for(const auto& [address,size]:{std::pair{header,uint64_t(56)},std::pair{packet,bytes}}) {
      if(address<values+value_bytes && values<address+size) return "AGC_SH_RANGE_VALUES_ALIAS";
      const long alias=Libs::LibKernel::Memory::DirectAliasEntry(address,size,&input,1);
      if(alias==-2) return "INVENTORY_UNPROVEN";
      if(alias>=0) return "AGC_SH_RANGE_VALUES_ALIAS";
     }
    }
    if(packet<header+56 && header<packet+bytes) return "AGC_SH_RANGE_HEADER_ALIAS";
    const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_sh_range_header"};
    const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
    if(alias==-2) return "INVENTORY_UNPROVEN";
    if(alias>=0) return "AGC_SH_RANGE_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
    uint64_t cursor_host=0,packet_host=0;
    if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_SH_RANGE_OUTPUT";
    if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_SH_RANGE_CPU_DESTINATION";
    return nullptr;
#else
    return "AGC_SH_RANGE_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   uint64_t result=0;
   if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
    return Libs::Graphics::Agc::AgcCbSetShRegisterRangeDirectGuest(call.gp[0],uint32_t(call.gp[1]),call.gp[2],uint32_t(call.gp[3]),writer_map,outputs,&result);
   })) return halt(error);
   call.rax=result; system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
  }
  if(import.dbg_name=="Gen5::AgcCbSetShRegistersDirect" || import.dbg_name=="Gen5::AgcCbSetUcRegistersDirect") {
   using namespace Libs::Graphics::Agc;
   const bool uconfig=import.dbg_name=="Gen5::AgcCbSetUcRegistersDirect";
   const auto native=uconfig ? AgcCbSetUcRegistersDirect : AgcCbSetShRegistersDirect;
   const GuestRangeFn map=uconfig ? +[](uint64_t address,uint64_t size,bool write,uint64_t* host) {
    return HlePointerForOutput(address,size,write,host,RetainedOutput::Foreign,false);
   } : HlePointer;
   const GuestCommandBufferMap register_map{map,nullptr,packet_map.check};
   if(uint32_t(call.gp[2])==0 || call.gp[0]==0 || call.gp[1]==0) {
    uint64_t result=0;
    if(const char* error=AgcCbSetRegistersDirectGuest(native,call.gp[0],call.gp[1],uint32_t(call.gp[2]),register_map,{},&result)) return halt(error);
    call.rax=result; system_param_call=true;
   } else {
#if defined(KYTY_FEX_GUEST)
   const auto outputs=[&](uint64_t header,uint64_t packet,uint64_t bytes,uint64_t registers,uint64_t register_bytes) -> const char* {
    for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
     if(!Common::GuestMemory::Valid(address,size)) return "AGC_SH_DIRECT_OUTPUT_BOUNDS";
     const char* branch=nullptr;
     if(ActiveCodeGuest(address,size,&branch)) return "AGC_SH_DIRECT_OUTPUT_CODE";
#if defined(KYTY_FEX_GUEST)
     if(uconfig) if(const auto* error=CheckHleOutputResources(address,size,rsp,"AGC_UC_DIRECT_OUTPUT_FIBER")) return error;
#endif
     const InventoryEntry* hit=nullptr;
     if(const char* error=InventoryOutput(OpAgcCxIndirect,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcCxIndirect,address,size,*hit); return error; }
    }
    if(register_bytes!=0) {
     const Libs::LibKernel::Memory::FiberProtectedRange input{registers,register_bytes,"agc_sh_direct_registers"};
     for(const auto& [address,size]:{std::pair{header,uint64_t(56)},std::pair{packet,bytes}}) {
      if(address<registers+register_bytes && registers<address+size) return "AGC_SH_DIRECT_REGISTERS_ALIAS";
      const long alias=Libs::LibKernel::Memory::DirectAliasEntry(address,size,&input,1);
      if(alias==-2) return "INVENTORY_UNPROVEN";
      if(alias>=0) return "AGC_SH_DIRECT_REGISTERS_ALIAS";
     }
    }
    if(packet<header+56 && header<packet+bytes) return "AGC_SH_DIRECT_HEADER_ALIAS";
    const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_sh_direct_header"};
    const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
    if(alias==-2) return "INVENTORY_UNPROVEN";
    if(alias>=0) return "AGC_SH_DIRECT_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
    uint64_t cursor_host=0,packet_host=0;
    if(!map(header+16,8,true,&cursor_host) || !map(packet,bytes,true,&packet_host)) return "AGC_SH_DIRECT_OUTPUT";
    if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_SH_DIRECT_CPU_DESTINATION";
    return nullptr;
#else
    return "AGC_SH_DIRECT_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   uint64_t result=0;
   if(const char* error=write_agc_packet(register_map,[&](auto writer_map) {
    return AgcCbSetRegistersDirectGuest(native,call.gp[0],call.gp[1],uint32_t(call.gp[2]),writer_map,outputs,&result);
   })) return halt(error);
   call.rax=result; system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
   }
  }
  if(import.dbg_name=="Gen5::AgcDcbSetCxRegistersIndirect" || import.dbg_name=="Gen5::AgcDcbSetUcRegistersIndirect" || import.dbg_name=="Gen5::AgcDcbSetShRegistersIndirect") {
#if defined(KYTY_FEX_GUEST)
   const bool uc=import.dbg_name=="Gen5::AgcDcbSetUcRegistersIndirect",sh=import.dbg_name=="Gen5::AgcDcbSetShRegistersIndirect";
   const auto native=sh?Libs::Graphics::Agc::AgcDcbSetShRegistersIndirect:uc?Libs::Graphics::Agc::AgcDcbSetUcRegistersIndirect:Libs::Graphics::Agc::AgcDcbSetCxRegistersIndirect;
   const auto outputs=+[](uint64_t header,uint64_t packet,uint64_t bytes,uint64_t registers,uint64_t register_bytes) -> const char* {
    for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
     if(!Common::GuestMemory::Valid(address,size)) return "AGC_REG_INDIRECT_OUTPUT_BOUNDS";
     const char* branch=nullptr;
     if(ActiveCodeGuest(address,size,&branch)) return "AGC_REG_INDIRECT_OUTPUT_CODE";
     const InventoryEntry* hit=nullptr;
     if(const char* error=InventoryOutput(OpAgcCxIndirect,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcCxIndirect,address,size,*hit); return error; }
    }
    if(register_bytes!=0) {
     const Libs::LibKernel::Memory::FiberProtectedRange input{registers,register_bytes,"agc_cx_indirect_registers"};
     for(const auto& [address,size]:{std::pair{header+16,uint64_t(8)},std::pair{packet,bytes}}) {
      if(address<registers+register_bytes && registers<address+size) return "AGC_REG_INDIRECT_REGISTERS_ALIAS";
      const long alias=Libs::LibKernel::Memory::DirectAliasEntry(address,size,&input,1);
      if(alias==-2) return "INVENTORY_UNPROVEN";
      if(alias>=0) return "AGC_REG_INDIRECT_REGISTERS_ALIAS";
     }
    }
    if(packet<header+56 && header<packet+bytes) return "AGC_REG_INDIRECT_HEADER_ALIAS";
    const Libs::LibKernel::Memory::FiberProtectedRange range{header,56,"agc_cx_indirect_header"};
    const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&range,1);
    if(alias==-2) return "INVENTORY_UNPROVEN";
    if(alias>=0) return "AGC_REG_INDIRECT_HEADER_ALIAS";
#if defined(KYTY_FEX_GUEST)
    uint64_t cursor_host=0,packet_host=0;
    if(!HlePointer(header+16,8,true,&cursor_host) || !HlePointer(packet,bytes,true,&packet_host)) return "AGC_REG_INDIRECT_OUTPUT";
    if(!Libs::LibKernel::Memory::CpuDestination(header+16,cursor_host,8) || !Libs::LibKernel::Memory::CpuDestination(packet,packet_host,bytes)) return "AGC_REG_INDIRECT_CPU_DESTINATION";
    return nullptr;
#else
    return "AGC_REG_INDIRECT_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   uint64_t result=0;
   if(const char* error=write_agc_packet(packet_map,[&](auto writer_map) {
    return Libs::Graphics::Agc::AgcDcbSetRegistersIndirectGuest(native,call.gp[0],call.gp[1],uint32_t(call.gp[2]),writer_map,outputs,&result);
   })) return halt(error);
   call.rax=result; system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
  }
  if(import.dbg_name=="Gen5::AgcSetCxRegIndirectPatchSetAddress" || import.dbg_name=="Gen5::AgcSetUcRegIndirectPatchSetAddress" || import.dbg_name=="Gen5::AgcSetShRegIndirectPatchSetAddress") {
#if defined(KYTY_FEX_GUEST)
   const bool uc=import.dbg_name=="Gen5::AgcSetUcRegIndirectPatchSetAddress";
   const bool sh=import.dbg_name=="Gen5::AgcSetShRegIndirectPatchSetAddress";
   const auto native=sh?Libs::Graphics::Agc::AgcSetShRegIndirectPatchSetAddress:uc?Libs::Graphics::Agc::AgcSetUcRegIndirectPatchSetAddress:Libs::Graphics::Agc::AgcSetCxRegIndirectPatchSetAddress;
   uint64_t own_stack=0,own_size=0;
   const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
   RegistryReadHold registry; // read-only hold (writes no inventory source but principal_stack_guest); bit 32: a reader of R
   if(!g->child) {
    if(!own_known) return halt("INVENTORY_UNPROVEN");
    registry.Principal(own_stack,own_size);
   }
   Libs::LibKernel::Memory::FiberMemoryGuard memory;
   const auto outputs=+[](uint64_t packet,uint64_t bytes,uint64_t registers,uint64_t register_bytes) -> const char* {
    if(!Common::GuestMemory::Valid(packet,bytes)) return "AGC_CX_PATCH_ADDRESS_OUTPUT_BOUNDS";
    const char* branch=nullptr;
    if(ActiveCodeGuest(packet,bytes,&branch)) return "AGC_CX_PATCH_ADDRESS_OUTPUT_CODE";
    const InventoryEntry* hit=nullptr;
    if(const char* error=InventoryOutput(OpAgcCxIndirect,packet,bytes,{},&hit)) { if(hit) InventoryRefusal(OpAgcCxIndirect,packet,bytes,*hit); return error; }
    if(register_bytes!=0) {
     if(packet<registers+register_bytes && registers<packet+bytes) return "AGC_CX_PATCH_ADDRESS_REGISTERS_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange input{registers,register_bytes,"agc_cx_patch_address_registers"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&input,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_CX_PATCH_ADDRESS_REGISTERS_ALIAS";
    }
#if defined(KYTY_FEX_GUEST)
    uint64_t host=0;
    if(!HlePointer(packet,bytes,true,&host)) return "AGC_CX_PATCH_ADDRESS_OUTPUT";
    if(!Libs::LibKernel::Memory::CpuDestination(packet,host,bytes)) return "AGC_CX_PATCH_ADDRESS_CPU_DESTINATION";
    return nullptr;
#else
    return "AGC_CX_PATCH_ADDRESS_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   int result=0;
   if(const char* error=Libs::Graphics::Agc::AgcSetRegIndirectPatchSetAddressGuest(native,call.gp[0],call.gp[1],HlePointer,outputs,&result)) return halt(error);
   call.rax=uint64_t(int64_t(result)); system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
  }
  if(import.dbg_name=="Gen5::AgcSetCxRegIndirectPatchAddRegisters" || import.dbg_name=="Gen5::AgcSetUcRegIndirectPatchAddRegisters" || import.dbg_name=="Gen5::AgcSetShRegIndirectPatchAddRegisters") {
#if defined(KYTY_FEX_GUEST)
   const bool uc=import.dbg_name=="Gen5::AgcSetUcRegIndirectPatchAddRegisters";
   const bool sh=import.dbg_name=="Gen5::AgcSetShRegIndirectPatchAddRegisters";
   const auto native=sh?Libs::Graphics::Agc::AgcSetShRegIndirectPatchAddRegisters:uc?Libs::Graphics::Agc::AgcSetUcRegIndirectPatchAddRegisters:Libs::Graphics::Agc::AgcSetCxRegIndirectPatchAddRegisters;
   uint64_t own_stack=0,own_size=0;
   const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
   const auto command=call.gp[0];
   std::optional<std::array<uint32_t,5>> preimage;
#if defined(KYTY_FEX_GUEST)
   namespace M=Libs::LibKernel::Memory;
   using Libs::Graphics::PageFaultAccess;
   constexpr uint64_t packet_bytes=5*sizeof(uint32_t);
   const std::array<uint64_t,2> endpoints{command,command+packet_bytes-1};
   std::array<Libs::Graphics::GuestGpuScopeRetry,2> tickets{};
   uint64_t generation=0;
   std::chrono::steady_clock::time_point deadline{};
#endif
   int result=0;
   const auto outputs=+[](uint64_t packet,uint64_t bytes,uint64_t registers,uint64_t register_bytes) -> const char* {
    if(!Common::GuestMemory::Valid(packet,bytes)) return "AGC_CX_PATCH_ADD_OUTPUT_BOUNDS";
    const char* branch=nullptr;
    if(ActiveCodeGuest(packet,bytes,&branch)) return "AGC_CX_PATCH_ADD_OUTPUT_CODE";
    const InventoryEntry* hit=nullptr;
    if(const char* error=InventoryOutput(OpAgcCxIndirect,packet,bytes,{},&hit)) { if(hit) InventoryRefusal(OpAgcCxIndirect,packet,bytes,*hit); return error; }
    if(register_bytes!=0) {
     if(packet<registers+register_bytes && registers<packet+bytes) return "AGC_CX_PATCH_ADD_REGISTERS_ALIAS";
     const Libs::LibKernel::Memory::FiberProtectedRange input{registers,register_bytes,"agc_cx_patch_add_registers"};
     const long alias=Libs::LibKernel::Memory::DirectAliasEntry(packet,bytes,&input,1);
     if(alias==-2) return "INVENTORY_UNPROVEN";
     if(alias>=0) return "AGC_CX_PATCH_ADD_REGISTERS_ALIAS";
    }
#if defined(KYTY_FEX_GUEST)
    uint64_t host=0;
    if(!HlePointer(packet,bytes,true,&host)) return "AGC_CX_PATCH_ADD_OUTPUT";
    if(!Libs::LibKernel::Memory::CpuDestination(packet,host,bytes)) return "AGC_CX_PATCH_ADD_CPU_DESTINATION";
    return nullptr;
#else
    return "AGC_CX_PATCH_ADD_CPU_DESTINATION_UNQUALIFIED";
#endif
   };
   const auto patch=[&]() -> const char* {
    RegistryReadHold registry; // read-only hold (writes no inventory source but principal_stack_guest); bit 32: a reader of R
    if(!g->child) {
     if(!own_known) return "INVENTORY_UNPROVEN";
     registry.Principal(own_stack,own_size);
    }
    Libs::LibKernel::Memory::FiberMemoryGuard memory;
#if defined(KYTY_FEX_GUEST)
    const bool recheck=preimage.has_value();
    if(recheck) {
     if(std::chrono::steady_clock::now()>=deadline || g->exit_requested || !g->stop_reason.empty() ||
        first_stop_state.load(std::memory_order_acquire)) return "AGC_CX_PATCH_ADD_SCOPE_EXPIRED";
     if(M::VmGeneration()!=generation) return "AGC_CX_PATCH_ADD_PREIMAGE_CHANGED";
     for(size_t i=0;i<tickets.size();++i) if(tickets[i].ticket) {
      const auto current=M::GpuScopeFault(endpoints[i],PageFaultAccess::Write);
      if(current.ticket!=tickets[i].ticket || current.waiting) return "AGC_CX_PATCH_ADD_SCOPE_CHANGED";
     }
    }
#endif
    const auto* error=Libs::Graphics::Agc::AgcSetRegIndirectPatchAddRegistersGuest(native,command,uint32_t(call.gp[1]),HlePointer,outputs,&result,&preimage);
#if defined(KYTY_FEX_GUEST)
    if(!recheck && preimage && error && std::string_view(error)=="AGC_CX_PATCH_ADD_OUTPUT") {
     const bool mapped=M::CheckGuestWrite(command,packet_bytes);
     if(mapped) {
      for(size_t i=0;i<tickets.size();++i) tickets[i]=M::GpuScopeFault(endpoints[i],PageFaultAccess::Write);
      generation=M::VmGeneration();
      deadline=std::chrono::steady_clock::now()+std::chrono::seconds(Libs::Graphics::GuestGpuScopeRetireWaitSeconds);
     }
     Trace("AGC_CX_PATCH_ADD_WRITE_SCOPE packet=%llx nominal=%u tickets=%llx,%llx waiting=%u,%u",
           (unsigned long long)command,unsigned(mapped),(unsigned long long)tickets[0].ticket,(unsigned long long)tickets[1].ticket,
           unsigned(tickets[0].waiting),unsigned(tickets[1].waiting));
    }
#endif
    return error;
   };
   auto* error=patch();
#if defined(KYTY_FEX_GUEST)
   if(error && epoch_guest.top && !fiber_child_lock.owns_lock() && !fiber_memory_lock &&
      std::ranges::any_of(tickets,[](const auto& ticket) { return ticket.ticket!=0; })) {
    bool restored=true;
    if(std::ranges::any_of(tickets,[](const auto& ticket) { return ticket.waiting; })) {
     EpochBlockGuest epoch; epoch.Release();
     restored=epoch.Released();
     while(restored) {
      bool waiting=false;
      for(size_t i=0;i<tickets.size();++i) if(tickets[i].ticket) {
       const auto current=M::GpuScopeFault(endpoints[i],PageFaultAccess::Write);
       if(current.ticket!=tickets[i].ticket) { restored=false; break; }
       waiting|=current.waiting;
      }
      if(std::chrono::steady_clock::now()>=deadline) restored=false;
      if(!restored || !waiting) break;
      std::this_thread::sleep_for(std::chrono::microseconds(100));
     }
    }
    if(restored) {
     error=patch();
    }
   }
#endif
   if(error) return halt(error);
   call.rax=uint64_t(int64_t(result)); system_param_call=true;
#else
   return halt("INVENTORY_UNPROVEN");
#endif
  }
  if(import.dbg_name=="Gen5::AgcCreateShader") {
   int result=0;
   if(const char* error=Libs::Graphics::Agc::AgcCreateShaderGuest(call.gp[0],call.gp[1],call.gp[2],HlePointer,&result)) return halt(error);
   SetSysvResult(&call,result); system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcCreatePrimState") {
   int result=0;
   if(call.gp[0]==0 && call.gp[1]==0) {
    if(const char* error=Libs::Graphics::Agc::AgcCreatePrimStateGuest(0,0,call.gp[2],call.gp[3],uint32_t(call.gp[4]),HlePointer,nullptr,&result)) return halt(error);
   } else {
#if defined(KYTY_FEX_GUEST)
    uint64_t own_stack=0,own_size=0;
    const bool own_known=g->child || (PthreadGuestStack(&own_stack,&own_size) && Common::GuestMemory::Valid(own_stack,own_size));
    RegistryReadHold registry; // read-only hold (writes no inventory source but principal_stack_guest); bit 32: a reader of R
    if(!g->child) {
     if(!own_known) return halt("INVENTORY_UNPROVEN");
     registry.Principal(own_stack,own_size);
    }
    Libs::LibKernel::Memory::FiberMemoryGuard memory;
    const auto outputs=+[](uint64_t cx,uint64_t uc,const std::array<uint64_t,2>* reads,size_t count) -> const char* {
     const std::array<std::array<uint64_t,2>,2> destinations{{{cx,16},{uc,24}}};
     for(const auto& out:destinations) {
      const auto [address,size]=out;
      if(address==0) continue;
      if(!Common::GuestMemory::Valid(address,size)) return "AGC_CREATE_PRIM_STATE_OUTPUT_BOUNDS";
      const char* branch=nullptr;
      if(ActiveCodeGuest(address,size,&branch)) return "AGC_CREATE_PRIM_STATE_OUTPUT_CODE";
      const InventoryEntry* hit=nullptr;
      if(const char* error=InventoryOutput(OpAgcCreatePrimState,address,size,{},&hit)) { if(hit) InventoryRefusal(OpAgcCreatePrimState,address,size,*hit); return error; }
     }
     for(size_t i=0;i<destinations.size();++i) {
      const auto [address,size]=destinations[i];
      if(address==0) continue;
      const auto alias=[&](uint64_t other,uint64_t bytes) -> const char* {
       if(address<other+bytes && other<address+size) return "AGC_CREATE_PRIM_STATE_ALIAS";
       const Libs::LibKernel::Memory::FiberProtectedRange range{other,bytes,"agc_create_prim_state_read_or_output"};
       const long hit=Libs::LibKernel::Memory::DirectAliasEntry(address,size,&range,1);
       if(hit==-2) return "INVENTORY_UNPROVEN";
       return hit>=0 ? "AGC_CREATE_PRIM_STATE_ALIAS" : nullptr;
      };
      if(i==0 && uc!=0) if(const char* error=alias(uc,24)) return error;
      for(size_t j=0;j<count;++j) if(const char* error=alias(reads[j][0],reads[j][1])) return error;
     }
#if defined(KYTY_FEX_GUEST)
     std::array<uint64_t,2> hosts{};
     for(size_t i=0;i<destinations.size();++i) if(destinations[i][0]!=0 && !HlePointer(destinations[i][0],destinations[i][1],true,&hosts[i])) return "AGC_CREATE_PRIM_STATE_OUTPUT";
     for(size_t i=0;i<destinations.size();++i) if(destinations[i][0]!=0 && !Libs::LibKernel::Memory::CpuDestination(destinations[i][0],hosts[i],destinations[i][1])) return "AGC_CREATE_PRIM_STATE_CPU_DESTINATION";
     return nullptr;
#else
     return "AGC_CREATE_PRIM_STATE_CPU_DESTINATION_UNQUALIFIED";
#endif
    };
    if(const char* error=Libs::Graphics::Agc::AgcCreatePrimStateGuest(call.gp[0],call.gp[1],call.gp[2],call.gp[3],uint32_t(call.gp[4]),HlePointer,outputs,&result)) return halt(error);
#else
    return halt("INVENTORY_UNPROVEN");
#endif
   }
   SetSysvResult(&call,result); system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcFuseShaderHalves_0200") {
#if defined(KYTY_FEX_GUEST)
   if(const char* error=AgcFuseHalvesCall(import,call,agc_fused_hold ? &*agc_fused_hold : nullptr,rsp,caller)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
#else
   return halt("AGC_FUSE_PREREQUISITES_DISABLED");
#endif
  }
  if(import.dbg_name=="Gen5::AgcCreateInterpolantMapping") {
   int result=0;
   if(const char* error=Libs::Graphics::Agc::AgcCreateInterpolantMappingGuest(call.gp[0],call.gp[1],call.gp[2],HlePointer,&result)) return halt(error);
   SetSysvResult(&call,result); system_param_call=true;
  }
  if(import.dbg_name=="Ampr::AprCommandBufferReadFile") {
   // Arguments 1-2 are unused by native; file_offset is read from the validated first stack slot.
   int result=0; std::array<uint64_t,8> snapshot{};
   if(const char* error=Libs::LibAmpr::Ampr::AprCommandBufferReadFileGuest(call.gp[0],uint32_t(call.gp[3]),call.gp[4],call.gp[5],call.stack_args,HlePointer,&result,&snapshot)) { Trace("APR_READ_FILE_REFUSED reason=%s header=%llx destination=%llx size=%llx stack=%llx file_id=%x lookup_captured=%llu next_id=%llx id_entries=%llu path_entries=%llu id_present=%llu owner_live=%llu path_id_matches=%llu native_id_present=%llu",error,(unsigned long long)call.gp[0],(unsigned long long)call.gp[4],(unsigned long long)call.gp[5],(unsigned long long)call.stack_args,unsigned(uint32_t(call.gp[3])),(unsigned long long)snapshot[0],(unsigned long long)snapshot[1],(unsigned long long)snapshot[2],(unsigned long long)snapshot[3],(unsigned long long)snapshot[4],(unsigned long long)snapshot[5],(unsigned long long)snapshot[6],(unsigned long long)snapshot[7]); return halt(error); }
   SetSysvResult(&call,result); system_param_call=true;
  }
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="Apr::ResolveFilepathsToIdsAndFileSizes") {
   // Errno storage is validated before any effect, so a native kernel error is never lost or invented.
   uint64_t error_host=0; if(const char* error=ErrnoStorage(&error_host)) return halt(error);
   int result=0;
   if(const char* error=Libs::AprShared::ResolvePathsToIdsAndSizesGuest(call.gp[0],uint32_t(call.gp[1]),call.gp[2],call.gp[3],call.gp[4],HlePointer,&result)) return halt(error);
   // Native KernelSyscallResult: a kernel error becomes -1 and the PS5 errno, written to the guest cell, never host TLS.
   if(result<0) { const int32_t value=Libs::LibKernel::KernelToPosix(result); std::memcpy(reinterpret_cast<void*>(error_host),&value,4); result=-1; }
   SetSysvResult(&call,result); system_param_call=true;
  }
#if defined(KYTY_FEX_GUEST)
  const bool av_file_callback=AvPlayerFileCallback();
  if(import.dbg_name=="FileSystem::KernelPread") {
   if(!av_file_callback || call.gp[1]!=av_player_probe->scratch || call.gp[2]>av_player_probe->scratch_size) return halt("AV_PLAYER_PREAD_DESTINATION");
   using namespace Libs::LibKernel;
   const auto offset=call.gp[3];
   if(int64_t(offset)<0) SetSysvResult(&call,KERNEL_ERROR_EINVAL);
   else if(int32_t(call.gp[0])<3) SetSysvResult(&call,KERNEL_ERROR_EPERM);
   else {
    GuestDestination destination{call.gp[1],call.gp[2],0,nullptr,call.gp[1]};
    const auto result=FileSystem::ReadFex(int32_t(call.gp[0]),call.gp[2],ValidateRead,CopyRead,&destination,&offset,PrepareRead);
    if(result.refusal) return halt(result.refusal);
    SetSysvResult(&call,result.bytes<0 ? KERNEL_ERROR_UNKNOWN+result.error : result.bytes);
   }
   system_param_call=true;
  }
#else
  constexpr bool av_file_callback=false;
#endif
#if defined(KYTY_FEX_GUEST)
  if(posix_fstat || import.dbg_name=="FileSystem::KernelFstat") {
   using namespace Libs::LibKernel::FileSystem;
   const int fd=int32_t(call.gp[0]);
   const uint64_t out=call.gp[1];
   FileStat local {};
   uint64_t error_host=0;
   if(posix_fstat) if(const char* error=ErrnoStorage(&error_host)) return halt(error);
   const auto result=Fstat(fd,out ? &local : nullptr);
   if(!result.SaveRootCurrent()) return halt("KERNEL_SAVE_ROOT_RETIRED");
   const auto refuse=[&](const char* reason) {
    Trace("KERNEL_FSTAT_REFUSED reason=%s fd=%d out=%llx",reason,fd,(unsigned long long)out);
    halt(reason);
   };
   if(result.refusal) return refuse(result.refusal);
   if(result.result==0) {
    if(const char* error=CopyDirectoryOutput(out,rsp,&local,sizeof(local),alignof(FileStat))) return refuse(error);
   }
   if(posix_fstat && result.result!=0) {
    const int error=Libs::LibKernel::KernelToPosix(result.result);
    if(GuestMachWrite(error_host,reinterpret_cast<vm_offset_t>(&error),4,RetainedOutput::Errno)!=KERN_SUCCESS) return refuse("FSTAT_ERRNO_COPY");
    SetSysvResult(&call,int64_t(-1));
   } else SetSysvResult(&call,result.result);
   system_param_call=true;
  }
  if(import.dbg_name=="FileSystem::KernelGetdents") {
   using namespace Libs::LibKernel;
   const int fd=int32_t(call.gp[0]),nbytes=int32_t(call.gp[2]);
   const uint64_t out=call.gp[1];
   struct Output { uint64_t address,rsp; } output{out,rsp};
   const auto copy=+[](const void* data,uint64_t size,void* context) {
    const auto& target=*static_cast<const Output*>(context);
    return CopyDirectoryOutput(target.address,target.rsp,data,size,1);
   };
   if(fd>=3 && out && (g->call_depth!=1 || g->active_fiber_guest || Libs::Fiber::HasActiveContext())) return halt("KERNEL_GETDENTS_CALLER");
   FileSystem::KernelResult result{KERNEL_ERROR_EFAULT};
   if(fd<3 || out) {
    std::vector<uint8_t> snapshot;
    const auto capture=+[](const void* data,uint64_t size,void* context) -> const char* {
     auto& bytes=*static_cast<std::vector<uint8_t>*>(context);
     const auto* first=static_cast<const uint8_t*>(data);
     try { bytes.assign(first,first+size); }
     catch(const std::bad_alloc&) { return "KERNEL_GETDENTS_SAVE_ALLOC"; }
     return nullptr;
    };
    bool save=false;
    const auto generation=Memory::VmGeneration();
    EpochBlockGuest epoch;
    epoch.ReleaseNativeWait();
    if(epoch.Released()) {
     if(EventFlagStopping()) return halt("KERNEL_GETDENTS_ABORTED");
     result=FileSystem::ReadDirectoryGuest(fd,nbytes,capture,&snapshot,&save);
     epoch.Reacquire();
    }
    if(!save) result=FileSystem::ReadDirectoryGuest(fd,nbytes,copy,&output);
    else if(!result.refusal) {
     if(!result.SaveRootCurrent()) return halt("KERNEL_SAVE_ROOT_RETIRED");
     if(EventFlagStopping()) return halt("KERNEL_GETDENTS_ABORTED");
     if(!snapshot.empty()) {
      if(const char* error=CopyDirectoryOutput(out,rsp,snapshot.data(),snapshot.size(),1,&result,generation)) return halt(error);
     }
    }
   }
   if(result.refusal) {
    Trace("KERNEL_GETDENTS_REFUSED reason=%s fd=%d out=%llx nbytes=%d",result.refusal,fd,(unsigned long long)out,nbytes);
    return halt(result.refusal);
   }
   SetSysvResult(&call,result.result); system_param_call=true;
  }
#endif
#if defined(KYTY_FEX_GUEST)
  if(!system_param_call && import.dbg_name=="FileSystem::KernelClose") {
#if defined(KYTY_FEX_GUEST)
   const bool fiber_active=g->active_fiber_guest || Libs::Fiber::HasActiveContext();
#elif defined(KYTY_FEX_GUEST)
   const bool fiber_active=Libs::Fiber::HasActiveContext();
#else
   constexpr bool fiber_active=false;
#endif
   using namespace Libs::LibKernel;
   const int fd=int32_t(call.gp[0]);
   int result=KERNEL_ERROR_EPERM;
   if(fd>=3) {
    const bool legacy_kernel=import.name=="UK2Tl2DWUns[libkernel_v1][libkernel_v1.1][Func]";
    if(fiber_active && !legacy_kernel) return halt("CLOSE_FIBER");
    const auto closed=FileSystem::CloseGuest(fd,fiber_active,av_file_callback);
    if(closed.refusal) {
     Trace("KERNEL_CLOSE_REFUSED reason=%s fd=%d",closed.refusal,fd);
     return halt(closed.refusal);
    }
    result=closed.value==0 ? 0 : KERNEL_ERROR_UNKNOWN+closed.error;
   }
   SetSysvResult(&call,result); system_param_call=true;
  }
#endif
  if(posix_stat || import.dbg_name=="FileSystem::KernelStat" || (!system_param_call && import.dbg_name=="FileSystem::KernelOpen")) {
   const bool opening=import.dbg_name=="FileSystem::KernelOpen";
   // Validate the stat output first. On refusal, still snapshot any readable path for the trace.
   using Libs::LibKernel::FileSystem::FileStat;
   const uint64_t path=call.gp[0],sb=call.gp[1];
   std::string copy;
   bool terminated=false;
   const auto refuse=[&](const char* reason) {
    if(opening) Trace("KERNEL_OPEN_REFUSED reason=%s path=%s path_guest=%llx complete=%u flags=%x",reason,copy.c_str(),(unsigned long long)path,unsigned(terminated),uint32_t(sb));
    else Trace("KERNEL_STAT_REFUSED reason=%s path=%s path_guest=%llx complete=%u sb=%llx",reason,copy.c_str(),(unsigned long long)path,unsigned(terminated),(unsigned long long)sb);
    halt(reason);
   };
   int result=0;
   uint64_t stat_errno=0;
   bool save=false;
   Libs::LibKernel::FileSystem::KernelResult saved;
   const char* stat_refusal=posix_stat ? ErrnoStorage(&stat_errno) : nullptr;
   if(path==0 || (!opening && sb==0)) {
    if(stat_refusal) return refuse(stat_refusal);
    result=opening ? Libs::LibKernel::KERNEL_ERROR_EINVAL : Libs::LibKernel::FileSystem::KernelStat(nullptr,nullptr);
   } else {
    uint64_t host=0;
    if(!opening && !stat_refusal && (sb%alignof(FileStat)!=0 || !HlePointer(sb,sizeof(FileStat),true,&host))) stat_refusal="KERNEL_STAT_OUTPUT";
    std::array<char,0x1000> bytes {};
    const auto refuse_path=[&](const char* reason) { refuse(stat_refusal ? stat_refusal : reason); };
    for(uint64_t offset=0;offset<4096 && !terminated;) {
     const uint64_t at=path+offset,chunk=std::min<uint64_t>(4096-offset,0x1000-(at&0xfff)); mach_vm_size_t got=0;
     if(path>UINT64_MAX-offset || !HlePointer(at,chunk,false,&host) || GuestMachRead(host,chunk,reinterpret_cast<mach_vm_address_t>(bytes.data()),&got)!=KERN_SUCCESS || got!=chunk) return refuse_path(opening ? "KERNEL_OPEN_PATH_MEMORY" : "KERNEL_STAT_PATH_MEMORY");
     const auto* end=static_cast<const char*>(std::memchr(bytes.data(),0,chunk));
     copy.append(bytes.data(),end!=nullptr ? size_t(end-bytes.data()) : size_t(chunk)); terminated=end!=nullptr; offset+=chunk;
    }
    if(!terminated) return refuse_path(opening ? "KERNEL_OPEN_PATH_LIMIT" : "KERNEL_STAT_PATH_LIMIT");
    if(stat_refusal) return refuse(stat_refusal);
    save=Libs::LibKernel::FileSystem::IsSaveDataPath(copy);
    if(opening) {
#if defined(KYTY_FEX_GUEST)
     const bool fiber_active=g->active_fiber_guest || Libs::Fiber::HasActiveContext();
#elif defined(KYTY_FEX_GUEST)
     const bool fiber_active=Libs::Fiber::HasActiveContext();
#else
     constexpr bool fiber_active=false;
#endif
     using namespace Libs::LibKernel;
     const bool legacy_kernel=import.name=="1G3lF1Gg1k8[libkernel_v1][libkernel_v1.1][Func]";
     if(save) {
      if(fiber_active) return refuse("KERNEL_SAVE_OPEN_FIBER");
      EpochBlockGuest epoch;
      epoch.ReleaseNativeWait();
      if(!epoch.Released()) return refuse("KERNEL_SAVE_OPEN_EPOCH");
      if(EventFlagStopping()) return refuse("KERNEL_SAVE_OPEN_ABORTED");
      saved=FileSystem::OpenSaveData(copy,int32_t(sb));
      epoch.Reacquire();
      if(saved.refusal) return refuse(saved.refusal);
      if(EventFlagStopping()) return refuse("KERNEL_SAVE_OPEN_ABORTED");
      result=saved.result;
     } else if(uint32_t(sb)!=0x20000 || !legacy_kernel) {
      const auto opened=FileSystem::OpenReadOnly(copy,int32_t(sb),fiber_active,legacy_kernel && av_file_callback && uint32_t(sb)==0);
      if(opened.refusal) return refuse(opened.refusal);
      result=opened.descriptor<0 ? KERNEL_ERROR_UNKNOWN+opened.error : opened.descriptor;
     } else {
      const auto opened=FileSystem::OpenDirectory(copy);
      if(opened.refusal) return refuse(opened.refusal);
      result=opened.result;
     }
    } else {
     FileStat metadata {};
     uint64_t generation=0;
     EpochBlockGuest epoch;
     if(save) {
#if defined(KYTY_FEX_GUEST)
      generation=Libs::LibKernel::Memory::VmGeneration();
      epoch.ReleaseNativeWait();
      if(!epoch.Released()) return refuse("KERNEL_SAVE_STAT_EPOCH");
      if(EventFlagStopping()) return refuse("KERNEL_SAVE_STAT_ABORTED");
#else
      return refuse("KERNEL_SAVE_PLATFORM_CONFINEMENT");
#endif
     }
     const auto stated=Libs::LibKernel::FileSystem::StatGuest(copy,&metadata);
     if(save) {
      epoch.Reacquire();
      saved=stated;
     }
     if(stated.refusal!=nullptr) return refuse(stated.refusal);
     if(!stated.SaveRootCurrent()) return refuse("KERNEL_SAVE_ROOT_RETIRED");
     if(save && EventFlagStopping()) return refuse("KERNEL_SAVE_STAT_ABORTED");
     result=stated.result;
     if(result==0) {
#if defined(KYTY_FEX_GUEST)
      if(posix_stat || save) {
       if(const char* error=CopyDirectoryOutput(sb,rsp,&metadata,sizeof(metadata),alignof(FileStat),save ? &stated : nullptr,generation)) return refuse(error);
      } else
#endif
      if(!HlePointer(sb,sizeof(FileStat),true,&host) || GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&metadata),sizeof(FileStat))!=KERN_SUCCESS) return refuse("KERNEL_STAT_OUTPUT_COPY");
     }
    }
   }
   int error=0;
   if(posix_stat && result!=OK) {
    if(save) {
     uint64_t current=0;
     if(ErrnoStorage(&current) || current!=stat_errno) return refuse("BOOT_STAT_ERRNO_CHANGED");
     if(!saved.SaveRootCurrent()) return refuse("KERNEL_SAVE_ROOT_RETIRED");
    }
    error=Libs::LibKernel::KernelToPosix(result);
    if(GuestMachWrite(stat_errno,reinterpret_cast<vm_offset_t>(&error),sizeof(error),RetainedOutput::Errno)!=KERN_SUCCESS) return refuse("BOOT_STAT_ERRNO_COPY");
    result=-1;
   }
   if(opening) Trace("KERNEL_OPEN_RESULT result=%x",uint32_t(result));
   else Trace("KERNEL_STAT_RESULT result=%x sb=%llx path=%s ps5_errno=%d",uint32_t(result),(unsigned long long)sb,copy.c_str(),error);
   if(opening && !saved.SaveRootCurrent()) return refuse("KERNEL_SAVE_ROOT_RETIRED");
   SetSysvResult(&call,result); system_param_call=true;
  }
#endif
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="Apr::SubmitCommandBufferAndGetResult") {
   // As for the resolver: errno storage first, then a native kernel error becomes -1 and the guest errno.
   uint64_t error_host=0; if(const char* error=ErrnoStorage(&error_host)) return halt(error);
   int result=0;
   if(const char* error=Libs::LibAmpr::Ampr::AprSubmitCommandBufferAndGetResultGuest(call.gp[0],uint32_t(call.gp[1]),call.gp[2],call.gp[3],HlePointer,AprGuestWrite,&result)) { Trace("APR_SUBMIT_REFUSED reason=%s header=%llx priority=%llx result=%llx id=%llx",error,(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],(unsigned long long)call.gp[2],(unsigned long long)call.gp[3]); return halt(error); }
   if(result<0) { const int32_t value=Libs::LibKernel::KernelToPosix(result); std::memcpy(reinterpret_cast<void*>(error_host),&value,4); result=-1; }
   SetSysvResult(&call,result); system_param_call=true;
  }
  if(import.dbg_name=="Apr::WaitCommandBuffer") {
   // Scalar id (edi). Errno storage first; the engine thread completes the submission, so wait in slices, off the
   // multi-child epoch, until it does. Success leaves errno alone; an unknown or retired id is -1 and guest ESRCH.
   uint64_t error_host=0; if(const char* error=ErrnoStorage(&error_host)) return halt(error);
   int result=1; bool exiting=false; const char* stop=nullptr;
   {
#if defined(KYTY_FEX_GUEST)
    EpochBlockGuest epoch_wait;
    epoch_wait.Release();
#endif
    const auto start=std::chrono::steady_clock::now();
    while((result=Libs::LibAmpr::Ampr::AprWaitCommandBufferSlice(uint32_t(call.gp[0])))>0) {
     if(g->exit_requested) { exiting=true; break; }
     if(!g->stop_reason.empty()) { stop=g->stop_reason.c_str(); break; }
     if(std::chrono::steady_clock::now()-start>=std::chrono::seconds(10)) { stop="APR_WAIT_BUDGET"; break; }
    }
#if defined(KYTY_FEX_GUEST)
    epoch_wait.Reacquire();
#endif
   }
   if(stop!=nullptr) return halt(stop);
   if(exiting) system_param_call=true;
   else {
    // The cell is revalidated after the wait: a long sleep leaves room for a protection change.
    if(result<0) { if(ErrnoStorage(&error_host)) return halt("APR_WAIT_ERRNO_CHANGED"); const int32_t value=Libs::LibKernel::KernelToPosix(result); std::memcpy(reinterpret_cast<void*>(error_host),&value,4); result=-1; }
    SetSysvResult(&call,result); system_param_call=true;
   }
  }
#endif
  if(import.dbg_name=="Ampr::AprCommandBufferConstructor") {
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   if(call.gp[0]==0) { native.gp[1]=0; native.gp[2]=0; }
   else {
    // The object is only a base for default cells; pass explicit translated outputs to native.
    if(!Common::GuestMemory::Valid(call.gp[0],1)) return halt("APR_CONSTRUCTOR_OBJECT_DOMAIN");
    for(unsigned i=1;i<=2;++i) {
     const uint64_t address=call.gp[i]!=0 ? call.gp[i] : call.gp[0]+(i==1 ? 24 : 32);
     if(!HlePointer(address,8,true,&native.gp[i])) return halt("APR_CONSTRUCTOR_OUTPUT_MEMORY");
    }
    native.gp[0]=Common::GuestMemory::HostAddress(call.gp[0]);
   }
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetString") {
   if(const char* error=UdsArraySetStringCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetArray") {
   if(const char* error=UdsSetArrayCall(import,call,rsp)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetString") {
   if(const char* error=UdsSetStringCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemDestroyEvent") {
   if(const char* error=UdsDestroyEventCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemPostEvent") {
   if(const char* error=UdsPostEventCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemCreateEvent") {
   if(const char* error=UdsCreateEventCall(import,call,rsp)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(const auto uds_token=[&]() -> std::optional<UdsTokenOp> {
     if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemCreateEventPropertyObject") return UdsTokenOp::CreateProperty;
     if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemCreateEventPropertyArray") return UdsTokenOp::CreateArray;
     if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyObjectSetObject") return UdsTokenOp::ObjectSetObject;
     if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetObject") return UdsTokenOp::ArraySetObject;
     if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemEventPropertyArraySetArray") return UdsTokenOp::ArraySetArray;
     return std::nullopt;
    }()) {
   if(const char* error=UdsTokenCall(import,call,*uds_token,rsp)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemDestroyEventPropertyObject" || import.dbg_name=="LibNpUniversalDataSystem::NpUniversalDataSystemDestroyEventPropertyArray") {
   if(const char* error=UdsDestroyTokenCall(import,call,import.dbg_name.ends_with("Array"))) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="::Libs::SaveData::SaveDataTransferringMount") {
   if(const char* error=SaveTransferMountCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="::Libs::SaveData::SaveDataSyncSaveDataMemory") {
   if(const char* error=SaveMemorySyncCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="::Libs::SaveData::SaveDataSetSaveDataMemory2") {
   if(const char* error=SaveMemorySet2Call(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="::Libs::SaveData::SaveDataGetSaveDataMemory2") {
   if(const char* error=SaveMemoryGet2Call(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="::Libs::SaveData::SaveDataSetupSaveDataMemory2") {
   if(const char* error=SaveMemorySetupCall(import,call)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="UserService::UserServiceInitialize" || import.dbg_name=="::Libs::SaveData::SaveDataInitialize3") {
   // Native initializer ignores params; do not turn an unused guest value into a host pointer.
   SysvCall native=call; native.memory_base=0; native.guest_args=false; native.gp[0]=0;
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported; system_param_call=true;
  }
  if(import.dbg_name=="Gen5::AgcGetFusedShaderSize") {
#if defined(KYTY_FEX_GUEST)
   if(const char* error=AgcFusedSizeCall(import,call,agc_fused_hold ? &*agc_fused_hold : nullptr,rsp,caller)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
#else
   return halt("AGC_FUSED_SIZE_PREREQUISITES_DISABLED");
#endif
  }
  if(import.dbg_name=="SystemService::SystemServiceReceiveEvent") {
#if defined(KYTY_FEX_GUEST)
   if(const char* error=SystemEventCall(import,call,system_event_hold ? &*system_event_hold : nullptr,rsp,caller)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
#else
   return halt("SYSTEM_EVENT_PREREQUISITES_DISABLED");
#endif
  }
  if(import.dbg_name=="Http::HttpCreateEpoll") {
#if defined(KYTY_FEX_GUEST)
   if(const char* error=HttpEpollCall(import,call,http_epoll_hold ? &*http_epoll_hold : nullptr,rsp,caller)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
#else
   return halt("HTTP_EPOLL_PREREQUISITES_DISABLED");
#endif
  }
  if(import.dbg_name=="SystemService::SystemServiceGetStatus") {
   if(const char* error=SystemStatusCall(import,call)) { g_current_import.store(nullptr); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="ConvertKeycode::ConvertKeycodeGetImeKeyboardType") {
   if(const char* error=ConvertKeyboardTypeCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="Controller::PadGetTriggerEffectState") {
   if(const char* error=PadTriggerStateCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="Controller::PadSetTriggerEffect") {
   if(const char* error=PadTriggerEffectCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="Controller::PadSetVibration") {
   if(const char* error=PadVibrationCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="Controller::PadSetLightBar") {
   if(const char* error=PadLightBarCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="Mouse::MouseRead") {
   if(const char* error=MouseReadCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="Controller::PadRead") {
   if(const char* error=PadReadCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="Controller::PadGetControllerInformation") {
   if(const char* error=PadInfoCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="NpManager::NpGetAccountIdA") {
   if(const char* error=NpAccountIdCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="UserService::UserServiceGetGamePresets") {
   if(const char* error=UserPresetsCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="UserService::UserServiceGetAccessibilityVibration" || import.dbg_name=="UserService::UserServiceGetAccessibilityTriggerEffect") {
   if(const char* error=UserVibrationCall(import,call)) { g_current_import.store(nullptr); Trace("STOP %s",error); return halt(error); }
   system_param_call=true;
  }
  if(import.dbg_name=="UserService::UserServicePlatformPrivacyWs1Stub") {
   // Current main takes six opaque scalars and ignores them; no guest memory is read, written or retained.
   SysvCall native=call; native.memory_base=0; native.guest_args=false;
   HleAdapterCall(import,&native);
   call.rax=native.rax; call.unsupported=native.unsupported;
   system_param_call=true;
  }
  if(import.dbg_name=="SystemService::SystemServiceParamGetInt") {
   if(const char* error=SystemParamCall(import,call)) { g_current_import.store(nullptr); Trace("STOP system param contract: %s returned=0",error); return halt(error); }
   system_param_call=true;
  }
#endif
  bool puts_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibC::puts") {
   if(const char* error=PutsCall(call)) { g_current_import.store(nullptr); Trace("STOP puts contract: %s returned=0",error); return halt(error); }
   puts_call=true;
  }
#endif
  bool timer_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibKernel::KernelUsleep") {
   if(const char* error=Usleep(import,call)) { g_current_import.store(nullptr); Trace("STOP %s mutated=0 native_entered=0",error); return halt(error); }
   timer_call=true;
  }
  if(import.dbg_name=="LibKernel::KernelSleep") {
   if(const char* error=SleepSeconds(import,call)) { g_current_import.store(nullptr); Trace("STOP %s mutated=0 native_entered=0",error); return halt(error); }
   timer_call=true;
  }
#endif
  bool atexit_call=false;
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibKernel::KernelGetProcessTime") {
   if(!import.name.starts_with("4J2sUJmuHZQ[libkernel_v1][libkernel_v1.1][")) { g_current_import.store(nullptr); return halt("PROCESS_TIME_NID"); }
   uint64_t ticks=0;
   if(const char* error=Libs::LibKernel::ProcessTimeCounter::TryRead(&ticks)) {
    const char* refusal=std::string_view(error)=="CLOCK_GETTIME_FAILED" ? "CLOCK_GETTIME_FAILED" : std::string_view(error)=="CLOCK_REGRESSION" ? "CLOCK_REGRESSION" : "CLOCK_VALUE_INVALID";
    g_current_import.store(nullptr); return halt(refusal);
   }
   call.rax=ticks/1000;
   timer_call=true;
  }
#endif
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibKernel::KernelGetProcessTimeCounter") {
   if(const char* error=Libs::LibKernel::ProcessTimeCounter::TryRead(&call.rax)) { g_current_import.store(nullptr); return halt(error); }
   timer_call=true;
  }
#endif
#if defined(KYTY_FEX_GUEST)
  atexit_call=AtexitCall(import,call,&pthread_error);
#endif
  bool environment_call=ime_keyboard_call || kernel_sema_call || fiber_init_call || range_name_call || mprotect_call || write_call || semaphore_call || sysmodule_call || close_call || read_call || open_call || printf_call || snprintf_call || map_named_flexible_call || localtime_call || calendar_call || wall_time_call || system_param_call || puts_call || timer_call || atexit_call;
#if defined(KYTY_FEX_GUEST)
  environment_call=ime_keyboard_call || kernel_sema_call || fiber_init_call || range_name_call || mprotect_call || write_call || semaphore_call || sysmodule_call || close_call || read_call || open_call || printf_call || snprintf_call || map_named_flexible_call || localtime_call || calendar_call || wall_time_call || system_param_call || puts_call || timer_call || atexit_call || EnvironmentCall(import,call,&pthread_error);
#endif
#if defined(KYTY_FEX_GUEST)
  if(nonblocking_lock!=CallbackLock::None) {
   const auto try_lock=[&](const char* name,auto function) {
    return PthreadCall(name,reinterpret_cast<uint64_t>(function),&HleAdapter<decltype(function)>::Call,call,HlePointer,PthreadGuestCallback,g->options.alloc_guest,&pthread_error,&boot_callback_frame->locks);
   };
   using namespace Libs::LibKernel;
   const bool mutex=nonblocking_lock==CallbackLock::Mutex;
   const bool handled=mutex ? try_lock("LibKernel::PthreadMutexTrylock",&PthreadMutexTrylock) :
    nonblocking_lock==CallbackLock::Read ? try_lock("LibKernel::PthreadRwlockTryrdlock",&PthreadRwlockTryrdlock) :
    try_lock("LibKernel::PthreadRwlockTrywrlock",&PthreadRwlockTrywrlock);
   if(!handled) return halt(mutex ? "BOOT_ONCE_MUTEX_BRIDGE" : "BOOT_MODULE_INIT_RWLOCK_BRIDGE");
   if(!pthread_error && int32_t(call.rax)!=OK) return halt(!mutex ? "BOOT_MODULE_INIT_RWLOCK_WOULD_WAIT_OR_FAILED" :
    boot_callback_frame->module_init ? "BOOT_MODULE_INIT_MUTEX_WOULD_WAIT_OR_FAILED" : "BOOT_ONCE_MUTEX_WOULD_WAIT_OR_FAILED");
   environment_call=true;
  }
#endif
		#if defined(KYTY_FEX_GUEST)
  std::atomic_thread_fence(std::memory_order_seq_cst);
#if defined(KYTY_FEX_GUEST)
  // Check the POSIX binding even before the first child, so it cannot fall through to legacy creation.
  const bool preflight_call=!environment_call && (import.dbg_name=="LibKernel::PthreadCreate" || import.dbg_name=="Posix::pthread_create") && (live_children.load()!=0 || g->child
 || (import.dbg_name=="Posix::pthread_create" && import.name==kPosixPthreadCreateNid)
#if defined(KYTY_FEX_GUEST)
 || Libs::Fiber::HasActiveContext() || g->active_fiber_guest
#endif
);
  if(preflight_call) pthread_error=CreatePreflight(import,call,rsp);
  const bool thread_call=preflight_call || (!environment_call && GuestThreadCall(import.dbg_name,call,&pthread_error));
#if defined(KYTY_FEX_GUEST)
  // Multi-child admission refusals (class a) are strict STOPs of the open call, after their decision witness.
  if(thread_call && AdmissionRefusal(pthread_error)) { g_current_import.store(nullptr); Trace("STOP %s mutated=0 native_entered=0",pthread_error); return halt(pthread_error); }
#endif
#else
  const bool thread_call=!environment_call && GuestThreadCall(import.dbg_name,call,&pthread_error);
#endif
  if(thread_call && pthread_error==nullptr && (import.dbg_name.ends_with("Exit") || import.dbg_name.ends_with("pthread_exit"))) { g_current_import.store(nullptr); std::atomic_thread_fence(std::memory_order_seq_cst); Trace("THREAD_EXIT_REQUEST result=%llx",(unsigned long long)call.rax); s.gregs[REG_RAX]=call.rax; s.rip=g->done; return; }
#if defined(KYTY_FEX_GUEST)
  // Affinity bridge: the token is resolved in the guest registry; only the guest mirror attribute is changed (never the adapter).
  // Under the child-caller hooks native_entered is the measured count of the dispatcher's adapter call point for the watched HLE
  // (never a literal).
#if defined(KYTY_FEX_TEST_HOOKS)
#define NATIVE_ENTRY_FMT " native_entered=%llu"
#define NATIVE_ENTRY_ARG ,static_cast<unsigned long long>(NativeEntriesForTest())
#else
#define NATIVE_ENTRY_FMT ""
#define NATIVE_ENTRY_ARG
#endif
  bool affinity_call=false;
  if(!environment_call && !thread_call && import.dbg_name=="LibKernel::PthreadSetaffinity") {
   affinity_call=true; uint64_t before=0,after=0;
   pthread_error=PthreadSetaffinityGuest(call,&before,&after);
   // Written in every case by the bridge; on a refusal nothing was resolved, so no mask is reported.
   if(pthread_error==nullptr) Trace("SETAFFINITY hle=%llu token=%llx mask=%llx result=%d before=%llx after=%llx mutated=%d route=bridge" NATIVE_ENTRY_FMT,(unsigned long long)call_hle_guest,(unsigned long long)call.gp[0],(unsigned long long)call.gp[1],static_cast<int32_t>(call.rax),(unsigned long long)before,(unsigned long long)after,before!=after NATIVE_ENTRY_ARG);
   else Trace("SETAFFINITY hle=%llu token=%llx mask=%llx result=refused route=bridge" NATIVE_ENTRY_FMT,(unsigned long long)call_hle_guest,(unsigned long long)call.gp[0],(unsigned long long)call.gp[1] NATIVE_ENTRY_ARG);
  }
  // Same bridge for PthreadSetprio: the guest priority lives in the mirror attribute, the adapter is never entered.
  bool setprio_call=false;
  if(!environment_call && !thread_call && import.dbg_name=="LibKernel::PthreadSetprio") {
   setprio_call=true; int before=0,after=0;
   pthread_error=PthreadSetprioGuest(call,&before,&after);
   if(pthread_error==nullptr && call.gp[0]==0) Trace("SETPRIO hle=%llu token=0 prio=%d result=%d mutated=0 route=bridge" NATIVE_ENTRY_FMT,(unsigned long long)call_hle_guest,static_cast<int32_t>(call.gp[1]),static_cast<int32_t>(call.rax) NATIVE_ENTRY_ARG);
   else if(pthread_error==nullptr) Trace("SETPRIO hle=%llu token=%llx prio=%d result=%d before=%d after=%d mutated=%d route=bridge" NATIVE_ENTRY_FMT,(unsigned long long)call_hle_guest,(unsigned long long)call.gp[0],static_cast<int32_t>(call.gp[1]),static_cast<int32_t>(call.rax),before,after,before!=after NATIVE_ENTRY_ARG);
   else Trace("SETPRIO hle=%llu token=%llx prio=%d result=refused route=bridge" NATIVE_ENTRY_FMT,(unsigned long long)call_hle_guest,(unsigned long long)call.gp[0],static_cast<int32_t>(call.gp[1]) NATIVE_ENTRY_ARG);
  }
  const bool getschedparam_call=!environment_call && !thread_call && import.dbg_name=="Posix::pthread_getschedparam";
  if(getschedparam_call) pthread_error=GuestPthreadGetschedparam(call,rsp);
  const bool setschedparam_call=!environment_call && !thread_call && import.dbg_name=="Posix::pthread_setschedparam";
  if(setschedparam_call) pthread_error=GuestPthreadSetschedparam(call);
  bool rename_call=false;
  if(!environment_call && !thread_call && import.dbg_name=="LibKernel::PthreadRename") {
   rename_call=true;
   pthread_error=PthreadRenameGuest(call);
   // Native reads the name up to its NUL before succeeding: an unreadable or unterminated name is refused, never a silent 0.
   std::string name;
   if(pthread_error==nullptr && call.gp[0]!=0 && call.gp[1]!=0 && JsonGuestString(call.gp[1],&name)!=nullptr) pthread_error="PTHREAD_RENAME_NAME_UNREADABLE";
  }
#undef NATIVE_ENTRY_FMT
#undef NATIVE_ENTRY_ARG
  const bool pthread_call=environment_call || thread_call || affinity_call || setprio_call || getschedparam_call || setschedparam_call || rename_call || PthreadCall(
#else
  const bool pthread_call=environment_call || thread_call || PthreadCall(
#endif
#else
  const bool pthread_call = environment_call || PthreadCall(
#endif
import.dbg_name, import.host_function, reinterpret_cast<Loader::HleAdapterFn>(import.adapter), call, HlePointer, PthreadGuestCallback, g->options.alloc_guest, &pthread_error
#if defined(KYTY_FEX_GUEST)
 ,boot_callback_frame ? &boot_callback_frame->locks : nullptr
#endif
);
		g_current_import.store(nullptr);
#if defined(KYTY_FEX_GUEST)
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if(g->exit_requested) { ClearSuspendedGuestWaitState(); s.gregs[REG_RAX]=g->exit_result; s.rip=g->done; return; }
#endif
#if defined(KYTY_FEX_GUEST)
  // A stop published while the growth callback waited must not let it write the command buffer header.
  if(growth_mutex_epoch && first_stop_state.load(std::memory_order_acquire)) { ClearSuspendedGuestWaitState(); return halt("AGC_GUEST_GROW_STOP"); }
#endif
#if defined(KYTY_FEX_GUEST)
  if(ConsumeGuestWaitInterruptedForSignal()) {
   if(!g->stop_reason.empty()) { ClearSuspendedGuestWaitState(); return halt(g->stop_reason); }
   if(!SealStateTables(*g)) { ClearSuspendedGuestWaitState(); Stop(s,"STATE_TABLE_VIEW_PUBLICATION_FAILED"); return; }
   // Deliver the pending guest signal at the verified HLE-exit boundary with a definite
   // syscall result (EINTR) and resume at the thunk's restart jump (slot + 6 -> jmp slot + 3).
   s.gregs[REG_RAX]=static_cast<uint64_t>(static_cast<int64_t>(Libs::LibKernel::KERNEL_ERROR_EINTR));
   s.rip=rip+3;
   hle_exit_exception.ready=true;
   hle_exit_exception.return_rip=s.rip;
   return;
  }
#endif
  if (pthread_error != nullptr) {
			Trace("STOP %s contract: %s: %s", atexit_call ? "atexit" : environment_call ? "environment" : "pthread", import.dbg_name.c_str(), pthread_error);
			return halt( std::string(atexit_call ? "atexit contract: " : environment_call ? "environment contract: " : "pthread contract: ") + import.dbg_name + ": " + pthread_error);
		}
#if defined(KYTY_FEX_GUEST)
  std::unique_lock<RegistryMutex> mapping_registry(child_registry_mutex,std::defer_lock);
  std::optional<Libs::LibKernel::Memory::FiberMemoryGuard> mapping_memory;
  if(import.dbg_name=="Memory::KernelMapDirectMemory" || import.dbg_name=="Memory::KernelMapNamedDirectMemory" || import.dbg_name=="Memory::KernelAllocateDirectMemory") {
   mapping_registry.lock(); mapping_memory.emplace();
   std::vector<InventoryEntry> inventory; FiberInventory(&inventory);
   if(const uint64_t heap=HeapTraceGuestPage()) inventory.push_back({heap,0x4000,3,first_principal_token,0,"main_heap_trace"});
   if(principal_guest && principal_guest->agc_defaults_mapping) inventory.push_back({principal_guest->agc_defaults_mapping,0x4000,3,first_principal_token,0,"main_agc_public_defaults"});
   if(principal_guest && principal_guest->agc_internal_defaults_mapping) inventory.push_back({principal_guest->agc_internal_defaults_mapping,0x4000,3,first_principal_token,0,"main_agc_internal_defaults"});
   std::vector<Libs::LibKernel::Memory::FiberProtectedRange> protected_ranges;
   for(const auto& e:inventory) protected_ranges.push_back({e.address,e.size,e.resource});
   const auto check=[&](uint64_t a,uint64_t n) { return Libs::LibKernel::Memory::CheckFiberRanges(a,n,protected_ranges.data(),protected_ranges.size()); };
   const bool allocation=import.dbg_name=="Memory::KernelAllocateDirectMemory";
   const uint64_t cell=guest_args[allocation ? 5 : 0],self=PthreadCurrentToken();
   const auto active=fibers_guest.find(g->active_fiber_guest);
   std::vector<Libs::LibKernel::Memory::FiberProtectedRange> cell_ranges;
   for(const auto& e:inventory) {
    if(active!=fibers_guest.end() && e.call==active->second.generation && e.owner==self && active->second.runner==self && std::string_view(e.resource)=="fiber_stack" && active->second.size>=8 && cell>=active->second.stack && cell-active->second.stack<=active->second.size-8) continue;
    cell_ranges.push_back({e.address,e.size,e.resource});
   }
   if(active!=fibers_guest.end()) {
    const auto& f=active->second;
    cell_ranges.push_back({f.stack,8,"fiber_low_canary"});
    cell_ranges.push_back({((f.stack+f.size)&~uint64_t(15))-8,8,"fiber_terminal_cell"});
    cell_ranges.push_back({s.gregs[REG_RSP],8,"fiber_return_cell"});
    cell_ranges.push_back({g->fiber_thread_context[8],8,"thread_return_cell"});
   }
   if(const char* error=Libs::LibKernel::Memory::CheckFiberRanges(cell,8,cell_ranges.data(),cell_ranges.size())) return halt(error);
   if(!allocation && !protected_ranges.empty()) {
    uint64_t target=0;
    if(!FiberRead(guest_args[0],&target,8)) return halt("FIBER_MAPPING_CELL_REFUSED");
    if((uint32_t(guest_args[3])&0x10u)!=0) if(const char* error=check(target,guest_args[1])) return halt(error);
    if(const char* error=Libs::LibKernel::Memory::CheckFiberBacking(guest_args[4],guest_args[1],protected_ranges.data(),protected_ranges.size())) return halt(error);
   }
  }
#endif
  bool reserved_direct_call=false;
#if defined(KYTY_FEX_GUEST)
  const bool named_reserved_direct=import.dbg_name=="Memory::KernelMapNamedDirectMemory" && import.name=="NcaWUxfMNIQ[libkernel_v1][libkernel_v1.1][Func]";
  uint64_t target=0;
  if(!pthread_call && !g->active_fiber_guest && !Libs::Fiber::HasActiveContext() && (call.gp[3]&0x90)==0x10 &&
     (named_reserved_direct || (import.dbg_name=="Memory::KernelMapDirectMemory" && import.name=="L-Q3LEjIbgA[libkernel_v1][libkernel_v1.1][Func]")) &&
     FiberRead(call.gp[0],&target,8)) {
   namespace M=Libs::LibKernel::Memory;
   if(!mapping_registry.owns_lock() || !mapping_memory) return halt("BOOT_DIRECT_RESERVED_AUTHORITY");
   Trace("ARM64_DIRECT_MAP target=%llx size=%llx flags=%llx",(unsigned long long)target,(unsigned long long)call.gp[1],(unsigned long long)call.gp[3]);
   struct Publication { uint64_t host,cell,stack_args,rsp; bool named; } publication{0,call.gp[0],call.stack_args,rsp,named_reserved_direct};
   const auto prepare=+[](char* name,void* context) -> const char* {
    auto& publication=*static_cast<Publication*>(context);
    if(const char* error=ValidateDirectoryOutput(publication.cell,publication.rsp,8,8,&publication.host)) return error;
    if(publication.named) {
     uint64_t at=0,source=0;
     if(!FiberRead(publication.stack_args,&at,8)) return "BOOT_DIRECT_RESERVED_NAME_SLOT";
     size_t i=0;
     for(;i<M::KERNEL_MAXIMUM_NAME_LENGTH;++i) {
      mach_vm_size_t got=0;
      if(!Common::GuestMemory::Valid(at,i+1) || !HlePointer(at+i,1,false,&source) ||
         GuestMachRead(source,1,reinterpret_cast<mach_vm_address_t>(&name[i]),&got)!=KERN_SUCCESS || got!=1) return "BOOT_DIRECT_RESERVED_NAME";
      if(!name[i]) break;
     }
     if(i==M::KERNEL_MAXIMUM_NAME_LENGTH) return "BOOT_DIRECT_RESERVED_NAME";
    }
    return M::CpuDestination(publication.cell,publication.host,8) ? nullptr : "BOOT_DIRECT_RESERVED_CELL";
   };
   const auto publish=+[](uint64_t address,void* context) {
    const auto host=static_cast<const Publication*>(context)->host;
    return GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&address),sizeof(address))==KERN_SUCCESS;
   };
   int result=0;
   const auto before=M::VmGeneration();
   if(const char* error=M::MapReservedDirectMemory(target,call.gp[1],int32_t(call.gp[2]),int32_t(call.gp[3]),int64_t(call.gp[4]),call.gp[5],prepare,publish,&publication,&result)) {
    if(std::string_view(error)!="BOOT_DIRECT_RESERVED_REQUIRED") return halt(error);
    if(const char* refusal=FixedDirectRemapRefusal(target,call.gp[3])) return halt(refusal);
   } else {
    PublishMappingGeneration(before);
    SetSysvResult(&call,result);
    reserved_direct_call=true;
   }
  }
#endif
		if (!pthread_call && !reserved_direct_call && (!kSimplePointersEnabled || SimpleContractFor(import.dbg_name)==nullptr) && (Common::GuestMemory::FexDomain() || import.dbg_name == "Memory::KernelMapDirectMemory" || import.dbg_name == "Memory::KernelMapNamedDirectMemory")) {
			if (const char* error = BiasedContract(import, call); error != nullptr) {
				Trace("STOP HLE contract: %s: %s", import.dbg_name.c_str(), error);
				return halt( "HLE contract: " + import.dbg_name + ": " + error);
			}
		}
		if (!pthread_call && !reserved_direct_call) {
#if defined(KYTY_FEX_TEST_HOOKS)
   NativeEntry(import.dbg_name);
#endif
			g_current_import.store(&import);
			reinterpret_cast<Loader::HleAdapterFn>(import.adapter)(import.host_function, &call);
			g_current_import.store(nullptr);
#if defined(KYTY_FEX_GUEST)
#endif
		}
#if defined(KYTY_FEX_GUEST)
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if(g->exit_requested) { ClearSuspendedGuestWaitState(); s.gregs[REG_RAX]=g->exit_result; s.rip=g->done; return; }
#endif
#if defined(KYTY_FEX_GUEST)
  if(boot_callback_frame && boot_callback_frame->module_init && boot_callback_frame->output_refused) return halt("BOOT_MODULE_INIT_PROTECTED_OUTPUT");
#endif
		if (!g->stop_reason.empty()) return halt( g->stop_reason);
		if (call.unsupported != nullptr) {
			Trace("STOP unsupported HLE signature (%s): %s", call.unsupported, import.dbg_name.c_str());
			return halt( std::string("unsupported HLE signature: ") + import.dbg_name + ": " + call.unsupported);
		}
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name.starts_with("LibNet::Net")) if(const char* error=NetErrnoCall(import.dbg_name,call)) return halt(error);
#endif
#if defined(KYTY_FEX_GUEST)
  if(import.dbg_name=="LibKernel::KernelSetThreadDtors") g->thread_dtors=guest_args[0];
#endif
#if defined(KYTY_FEX_GUEST)
  if(retained_loader_init_dispatch && int32_t(call.rax)!=0) return halt("LOADER_INIT_HLE_RESULT");
#endif
  ++g->completed_hle_calls;
  // Temporary diagnostic: the compact trace hides generic HLE results. Name the first time each import returns each
  // negative 32-bit status (SCE error or -1), 127 distinct pairs (umtx timeouts skipped) then one FULL line, lock-free; pointers, counters and
  // 64-bit values are skipped (a zero-extended value counts only as an 0x80xxxxxx SCE error).
  if(const uint32_t high=uint32_t(call.rax>>32), low=uint32_t(call.rax); int32_t(low)<0 && (high==UINT32_MAX || (high==0 && (low>>24)==0x80u)) && import.dbg_name!="Posix::UmtxOp") {
   static std::atomic<uint64_t> seen[127] {};
   static std::atomic<bool> full {false};
   const uint64_t key=(uint64_t(std::hash<std::string>{}(import.dbg_name))<<20)^low^1;
   bool known=false;
   for(auto& slot: seen) {
    uint64_t expected=0;
    if(slot.load(std::memory_order_relaxed)==key || (!slot.compare_exchange_strong(expected,key,std::memory_order_relaxed) && expected==key)) { known=true; break; }
    if(expected==0) {
     Trace("HLE_ERROR_FIRST fn=%s nid=%s rax=%llx hle=%llu caller=%s",import.dbg_name.c_str(),import.name.c_str(),(unsigned long long)call.rax,(unsigned long long)seq,Where(caller).c_str());
     known=true;
     break;
    }
   }
   if(!known && !full.exchange(true,std::memory_order_relaxed)) Trace("HLE_ERROR_FIRST_FULL fn=%s rax=%llx hle=%llu",import.dbg_name.c_str(),(unsigned long long)call.rax,(unsigned long long)seq);
  }
  dcb_stub_probe.Compare(call.rax);
		s.gregs[REG_RAX] = call.rax;
		if (call.sets_xmm0) {
			s.xmm.sse.data[0][0] = call.xmm0[0];
			s.xmm.sse.data[0][1] = call.xmm0[1];
		}
		if (!g->options.compact_hle_trace) {
		}
		if (g->result_policy != nullptr) {
			if (const auto reason = g->result_policy(import.dbg_name, guest_args, call.rax); !reason.empty()) {
				Trace("STOP %s", reason.c_str());
				return halt( reason);
			}
		}
  if(!SealStateTables(*g)) { Stop(s,"STATE_TABLE_VIEW_PUBLICATION_FAILED"); return; }
  (void)TakeSuspendedGuestWaitDeadline(nullptr);
		// Resume at the thunk's own `ret` so FEX's call-return prediction stack stays balanced.
		s.rip = rip + 2;
#if defined(KYTY_FEX_GUEST)
  hle_exit_exception.ready=true;
  hle_exit_exception.return_rip=s.rip;
#endif
	}

	FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t address) override {
  const auto refused=[&](const char* reason) {
   if(!g->exec_query_refused.exchange(true,std::memory_order_release)) Trace("EXEC_QUERY_FIRST_REFUSAL address=0x%llx reason=%s child=%d hle=%llu running=%d",(unsigned long long)address,reason,g->child,(unsigned long long)g->hle_calls,g->running);
  };
  const auto* tables=ReadStateTables();
  if(!tables) { refused("view_absent"); return {address,0,false}; }
#if defined(KYTY_FEX_GUEST)
  if(address==g->done+10) return {g->done+10,2,false};
#endif
		if (address == g->done) {
			return {g->done, 1, false};
		}
		if (const int t = AgcStubAt(g->thunk_page, address); t >= 0) {
			return {g->thunk_page + AgcStubOffset + uint64_t(t) * AgcStubStride, sizeof(kAgcStubBytes), false};
		}
		if (const int t = DcbStubAt(g->thunk_page, address); t >= 0) {
			return {g->thunk_page + DcbStubOffset + uint64_t(t) * DcbStubStride, kDcbStubTypes[t].size, false};
		}
		if (address >= g->thunk_page + ThunkSlot && (address - g->thunk_page) / ThunkSlot <= tables->imports.size()) {
			const auto slot = g->thunk_page + (address - g->thunk_page) / ThunkSlot * ThunkSlot;
			if (address - slot < ThunkSize) {
				return {slot, ThunkSize, false};
			}
		}
		for (auto* item: tables->ranges) {
   auto& range=*item;
			if (range.live && address >= range.base && address - range.base < range.size) {
				#if defined(KYTY_FEX_GUEST)
    const auto translated=process_translations.fetch_add(1);
#else
    const auto translated=g->translations;
#endif
    if (g->options.translation_budget != 0 && translated >= g->options.translation_budget) {
					if (g->stop_reason.empty()) {
						g->stop_reason = "translation budget exhausted";
						Trace("STOP translation budget exhausted (%llu blocks) at %s",
						      static_cast<unsigned long long>(g->translations), WhereInView(tables,address).c_str());
					}
     refused("budget");
					return {address, 0, false};
				}
				++g->translations;
				if (range.translations++ == 0) {
					range.first_block = address;
				}
				return {range.base, range.size, false};
			}
		}
  refused("range_absent");
		return {address, 0, false};
	}

	std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
		return std::nullopt;
	}
};

void RequireEngine(const char* caller) {
	if (g == nullptr || g->thread == nullptr) {
		SafeLine().Str("FEX_ERROR: FexGuest used before Initialize: ").Str(caller).Emit(2);
		_exit(73);
	}
}

class NoGuestSignals final: public FEXCore::SignalDelegator {};

Hle g_hle;

#if defined(KYTY_FEX_GUEST)
const char* RetryGuestGpuScopeFault(uint64_t address,uint64_t pc,int fd,Libs::Graphics::PageFaultAccess access) noexcept {
 using Libs::LibKernel::Memory::GpuScopeFault;
 auto scope=GpuScopeFault(address,access);
 auto ticket=scope.ticket;
 if(!ticket) return "no_ticket";
 uint64_t waited_ns=0,ticket_changes=0,rendezvous_acks=0;
 if(scope.waiting) {
  timespec start{};
  if(clock_gettime(CLOCK_MONOTONIC,&start)!=0) return "clock";
  const auto start_ns=uint64_t(start.tv_sec)*1000000000ull+uint64_t(start.tv_nsec);
  // A store can wait as long as the renderer allows retirement.
  const auto wait_seconds=access==Libs::Graphics::PageFaultAccess::Write ? Libs::Graphics::GuestGpuScopeRetireWaitSeconds : 2;
  const auto wait_ns=wait_seconds*1000000000ull;
  const timespec pause{0,100000};
  struct ScopeWaitMark {
   RendezvousParticipant* p=rendezvous_current;
   explicit ScopeWaitMark(uint64_t far) { if(p) p->scope_wait_far.store(far,std::memory_order_release); }
   ~ScopeWaitMark() { if(p) p->scope_wait_far.store(0,std::memory_order_release); }
  } mark(address);
  const auto now_ns=[](uint64_t& out) { timespec t{}; if(clock_gettime(CLOCK_MONOTONIC,&t)!=0) return false; out=uint64_t(t.tv_sec)*1000000000ull+uint64_t(t.tv_nsec); return true; };
  uint64_t parked_ns=0;
  do {
   // The renderer drops the scope on its own. No GPU calls or locks belong in this handler.
   if(pselect(0,nullptr,nullptr,nullptr,&pause,nullptr)<0 && errno!=EINTR) return "wait";
   // The scope may be a CP operation waiting for this thread's rendezvous ack: park here as the signal handler would.
   // The parked time is the CP's, not this scope's: it does not count against the deadline.
   uint64_t before=0,after=0;
   if(!now_ns(before)) return "clock";
   if(RendezvousAck(pc,true)) {
    ++rendezvous_acks;
    if(!now_ns(after)) return "clock";
    parked_ns+=after-before;
   }
   // Read the scope before the deadline test: a scope released during the last pause or park is not a timeout.
   scope=GpuScopeFault(address,access);
   if(!scope.ticket) return "no_ticket";
   // The page's scope ended and a later one opened between two polls: wait for that one too, under the same deadline.
   if(scope.ticket!=ticket) { ticket=scope.ticket; ++ticket_changes; }
   uint64_t now=0;
   if(!now_ns(now)) return "clock";
   waited_ns=now-start_ns-std::min(parked_ns,now-start_ns);
   if(!scope.waiting) break;
   if(waited_ns>=wait_ns) return "deadline";
  } while(true);
 }
 // A fault already in delivery can arrive after restoration. Retry once for that scope.
 struct Retry { uint64_t address,pc,ticket; };
 static thread_local Retry previous{};
 if(previous.address==address && previous.pc==pc && previous.ticket==ticket) return "duplicate";
 previous={address,pc,ticket};
 SafeLine line;
 line.Str(access==Libs::Graphics::PageFaultAccess::Read ? "FEX_GPU_WRITE_SCOPE_LOAD_RETRY guest_far=" : "FEX_GPU_SCOPE_STORE_RETRY guest_far=").Hex(address).Str(" ticket=").Hex(ticket).Str(" tid=").Hex(PthreadCurrentToken()).Str(" waited_ns=").Hex(waited_ns);
 if(ticket_changes) line.Str(" ticket_changes=").Hex(ticket_changes);
 if(rendezvous_acks) line.Str(" rendezvous_acks=").Hex(rendezvous_acks);
 line.Emit(fd);
 return nullptr;
}
// Saves the interrupted context and enters this thread's pause stub while the JIT block's SRA registers are live.
const char* EnterWatchStoreBridge(ucontext_t* uc,int signal,uint64_t guest_far,WatchAccess access) noexcept {
 auto& b=watch_store;
 if(access==WatchAccess::Store && !watch_store_service && !GpuFaultSliceOn() && !Common::GuestMemory::guest_identity) return "no_watch_proof";
#if !defined(KYTY_FEX_GUEST)
 if(access!=WatchAccess::Store && (!watch_load_service || access==WatchAccess::GpuStore)) return "no_watch_proof";
#endif
 if(b.armed) return "bridge_busy";
 if(g_current_import.load()) return "hle";
#if defined(KYTY_FEX_GUEST)
 if(g->active_fiber_guest) return "fiber";
#endif
 auto* frame=g->thread->CurrentFrame;
 auto& ss=uc->uc_mcontext->__ss;
 const auto& config=g->signals->GetConfig();
 if(!frame || ss.__x[28]!=reinterpret_cast<uint64_t>(frame) || frame->State.DeferredSignalRefCount.Load()!=0 ||
    !config.ThreadPauseHandlerAddressSpillSRA || config.PauseReturnInstruction<=config.ThreadPauseHandlerAddressSpillSRA) return "frame";
 b.context=*uc->uc_mcontext;
 std::memcpy(b.guest,&frame->State,sizeof(b.guest));
 b.signal=signal; b.state=g; b.frame=frame; b.guest_far=guest_far; b.refusal=nullptr; b.served=false; b.access=access;
#if defined(KYTY_FEX_TEST_HOOKS)
 b.slice_signal_ns=GpuFaultSliceOn() ? GpuFaultSliceNowNs() : 0;
#endif
 b.stub_sp=(ss.__sp-128)&~uint64_t(15); // below any host red zone
 ++frame->SignalHandlerRefCounter; // keeps the faulting block's code buffer until the HLT
 b.armed=true;
 ss.__sp=b.stub_sp;
 ss.__pc=config.ThreadPauseHandlerAddressSpillSRA;
 return nullptr;
}
// guest_identity: a JIT access of a guest thread that holds no E, ranked lock or memory guard, outside an HLE and a
// fiber, leaves the signal for the store bridge, whose service waits parked (ServeIdentityGpuFault). False: served in the
// handler as before (HLE, host and fiber threads).
bool EnterIdentityBridge(ucontext_t* uc,int signal,uint64_t pc,uint64_t far,bool write) noexcept {
 if(!g || !g->thread || !g->running || !g->ctx->IsAddressInCodeBuffer(g->thread,pc)) return false;
 if((epoch_depth_guest && !epoch_released_guest) || epoch_exclusive_guest || lock_ranks || memory_depth) return false;
#if defined(KYTY_FEX_GUEST)
 if(Libs::Fiber::HasActiveContext()) return false;
#endif
 return EnterWatchStoreBridge(uc,signal,far,write ? WatchAccess::Store : WatchAccess::Load)==nullptr;
}
// The pause stub's HLT: check the bridge identity, then restore the full saved context and replay the store.
void ResumeWatchStoreBridge(ucontext_t* uc,int fd) noexcept {
 auto& b=watch_store;
 auto& ss=uc->uc_mcontext->__ss;
 const bool identity=b.state==g && g->thread && b.frame==g->thread->CurrentFrame && ss.__x[28]==reinterpret_cast<uint64_t>(b.frame) && ss.__sp==b.stub_sp;
 // CX stubs: the stub of a refused access, read while the faulting block's code buffer is still held.
 const int stub_type=identity && !b.served ? AgcStubAt(g->thunk_page,g->ctx->RestoreRIPFromHostPC(g->thread,b.context.__ss.__pc)) : -1;
 const int dcb_stub_type=identity && !b.served ? DcbStubAt(g->thunk_page,g->ctx->RestoreRIPFromHostPC(g->thread,b.context.__ss.__pc)) : -1;
 if(identity) --b.frame->SignalHandlerRefCounter;
 b.armed=false;
 const auto& saved=b.context;
 if(!identity || !b.served) {
  SafeLine line;
  line.Str("FEX_FAULT signal=").Hex(static_cast<uint64_t>(b.signal)).Str(" tid=").Hex(PthreadCurrentToken()).Str(" host_pc=").Hex(saved.__ss.__pc).Str(" far=").Hex(saved.__es.__far)
      .Str(" esr=").Hex(saved.__es.__esr).Str(" class=guest-jit guest_far=").Hex(b.guest_far).Str(" scope_retry=no_ticket bridge=").Str(b.access==WatchAccess::Load ? "load:" : b.access==WatchAccess::GpuStore ? "gpu_store:" : "").Str(!identity ? "identity" : b.refusal ? b.refusal : "unserved");
  if(stub_type>=0) line.Str(" agc_patch_stub=").Str(kAgcStubTypes[stub_type].tag);
  if(dcb_stub_type>=0) line.Str(" agc_dcb_stub=").Str(kDcbStubTypes[dcb_stub_type].tag);
  line.Emit(fd);
  GpuFaultSliceTerminal(fd,!identity ? "identity" : b.refusal ? b.refusal : "unserved");
  _exit(3);
 }
 std::memcpy(&b.frame->State,b.guest,sizeof(b.guest));
 ss=saved.__ss;
 uc->uc_mcontext->__ns=saved.__ns;
 watch_store_replays.fetch_add(1,std::memory_order_relaxed);
#if defined(KYTY_FEX_TEST_HOOKS)
 if(GpuFaultSliceOn())
  if(const auto fault=gpu_fault_slice_guest.replays.fetch_add(1,std::memory_order_relaxed);fault<GpuFaultSlice::Budget)
   gpu_fault_slice_guest.signal_to_replay_ns[fault].store(GpuFaultSliceNowNs()-b.slice_signal_ns,std::memory_order_relaxed);
#endif
 // guest_identity: every tracker fault of JIT code takes this bridge, untraced as when it was served in the handler.
 if(!Common::GuestMemory::guest_identity) SafeLine().Str(b.access==WatchAccess::Load ? "FEX_WATCH_LOAD_REPLAY guest_far=" : b.access==WatchAccess::GpuStore ? "FEX_WATCH_GPU_STORE_REPLAY guest_far=" : "FEX_WATCH_STORE_REPLAY guest_far=").Hex(b.guest_far).Str(" tid=").Hex(PthreadCurrentToken()).Emit(fd);
}
#endif

bool GuestCopyFixup(std::span<uint32_t> destination,uint64_t address) {
 return !destination.empty() && kyty_guest_copy_fixup(destination.data(),reinterpret_cast<const void*>(Common::GuestMemory::HostAddress(address,destination.size_bytes())),destination.size_bytes());
}

// Synchronous faults only. Unaligned atomics in JIT blocks are backpatched and resumed; everything else is classified
// (JIT PC vs guest RIP vs FAR/ESR), reported with async-signal-safe writes and terminates the process.
void FaultHandler(int signal, siginfo_t* info, void* context) {
	auto*          uc  = static_cast<ucontext_t*>(context);
	auto&          ss  = uc->uc_mcontext->__ss;
	const auto&    es  = uc->uc_mcontext->__es;
	const uint64_t pc  = ss.__pc;
	const uint64_t far = es.__far, esr = es.__esr;
 // GuestCopyFixup and kyty_guest_store_fixup first, on any thread: no TLS, lock, counter or write but the resumed pc. A fault on the
 // copy's dst is not in the guest domain and falls through to the terminal report.
 const bool copy_fixup=pc>=reinterpret_cast<uint64_t>(&kyty_guest_copy_fixup) && pc<reinterpret_cast<uint64_t>(kyty_guest_copy_fixup_end);
 const bool store_fixup=pc>=reinterpret_cast<uint64_t>(&kyty_guest_store_fixup) && pc<reinterpret_cast<uint64_t>(kyty_guest_store_fixup_end);
 if((signal==SIGSEGV || signal==SIGBUS) && (copy_fixup || store_fixup) &&
    ((Common::GuestMemory::base==Common::GuestMemory::Bias && far>=Common::GuestMemory::Bias && far-Common::GuestMemory::Bias<Common::GuestMemory::Domain) ||
     (Common::GuestMemory::guest_identity && Libs::LibKernel::Memory::GuestAddressOwnedNoLock(far)))) {
  ss.__pc=reinterpret_cast<uint64_t>(copy_fixup ? kyty_guest_copy_fixup_fail : kyty_guest_store_fixup_fail);
  return;
 }
 // guest_identity: far is the guest address. A data abort on a page of the guest reservation, from any thread (JIT,
 // HLE, CP, host), is served as the x86 handler does (KytyExceptionHandler): a backing remap in progress, then the GPU tracker
 // (HandleGpuFault), then the access is replayed. Same blocking contract as that handler, with two named refusals that end
 // in the terminal report below instead of a hang: a fault inside this thread's own service (its cache mutexes are not
 // recursive), and a tracker answer that leaves the page without the access's rights for 10 s at one (pc, page)
 // (an untracked protected page of a GPU mapping would replay forever). A served write-back wait or a watch the CP arms
 // again before the replay costs one such answer, then the next service lifts the watch. Anything else takes the paths below.
 const char* identity_refusal=nullptr;
 // Only translation, access-flag and permission faults (DFSC 0x04-0x0f): another data abort on a page with the access's rights
 // would replay forever. A JIT access whose thread holds no E leaves the signal for its service (EnterIdentityBridge).
 if(Common::GuestMemory::guest_identity && (signal==SIGSEGV || signal==SIGBUS) && (((esr>>26)&0x3f)==0x24 || ((esr>>26)&0x3f)==0x25) &&
    (esr&0x3f)>=0x04 && (esr&0x3f)<=0x0f && Libs::LibKernel::Memory::GuestAddressOwnedNoLock(far)) {
  if(g_gpu_fault_serving) identity_refusal="gpu_fault_reentry";
  else if(const char* thread=IdentityServeRefusal()) identity_refusal=thread;
#if defined(KYTY_FEX_GUEST)
  else if(EnterIdentityBridge(uc,signal,pc,far,(esr&0x40)!=0)) return;
#endif
  else {
   const int saved_errno=errno;
   const bool write=(esr&0x40)!=0;
   const auto access=write ? Libs::Graphics::PageFaultAccess::Write : Libs::Graphics::PageFaultAccess::Read;
   g_gpu_fault_serving=1;
   const bool remap=Libs::LibKernel::Memory::WaitBackingRemap(far);
   const bool served=remap || Libs::LibKernel::Memory::HandleGpuFault(access,far,pc);
   g_gpu_fault_serving=0;
   const bool progress=served && (remap || KeyWatchHostWritable(far,write ? VM_PROT_READ|VM_PROT_WRITE : VM_PROT_READ));
   if(progress) g_gpu_fault_stalls=0;
   // 1 s while this thread keeps E, which others wait for.
   const bool stalled=served && !progress && GpuFaultStalled(pc,far&~uint64_t(0x3fff),write,g ? g->options.trace_fd : 2,epoch_depth_guest && !epoch_released_guest ? 1'000'000'000ull : 10'000'000'000ull);
   errno=saved_errno;
   if(served && !stalled) return;
   if(stalled) identity_refusal="gpu_fault_no_progress";
  }
 }
	const int      fd  = g != nullptr ? g->options.trace_fd : 2;
 const auto* tables=ReadStateTables();
	if (g_in_fault != 0) {
		SafeLine().Str("FEX_FAULT recursive signal=").Hex(static_cast<uint64_t>(signal)).Str(" pc=").Hex(pc).Str(" far=").Hex(far).Emit(fd);
		GpuFaultSliceTerminal(fd,"recursive");
		_exit(71);
	}
	g_in_fault             = 1;
	if (g_fault_test_hook != nullptr) {
		g_fault_test_hook();
	}
#if defined(KYTY_FEX_GUEST)
 if(signal==SIGILL && watch_store.armed && g!=nullptr && pc==g->signals->GetConfig().PauseReturnInstruction) {
  uint32_t word=0;
  std::memcpy(&word,reinterpret_cast<const void*>(pc),sizeof(word));
  if(word==0xd4400000u) { ResumeWatchStoreBridge(uc,fd); g_in_fault=0; return; } // hlt #0
 }
#endif
	auto*      thread      = g != nullptr ? g->thread : nullptr;
	const bool in_jit      = thread != nullptr && g->ctx->IsAddressInCodeBuffer(thread, pc);
	if (in_jit && signal == SIGILL && Common::GuestMemory::FexDomain()) {
		uint32_t opcode = 0;
		std::memcpy(&opcode, reinterpret_cast<const void*>(pc), sizeof(opcode));
		const char* reason = opcode == FEXCore::Context::Context::GuestOutOfDomainMarker ? "out-of-domain" : opcode == FEXCore::Context::Context::GuestUnsupportedMarker ? "unsupported-family" : "unknown-SIGILL";
  SafeLine trap;
  trap.Str("TRAP ").Str(reason);
#if defined(KYTY_FEX_GUEST)
  trap.Str(" tid=").Hex(PthreadCurrentToken());
#endif
  trap.Str(" host_pc=").Hex(pc).Str(" guest_rip=").Hex(g->ctx->RestoreRIPFromHostPC(thread, pc)).Str(" hle_calls=").Hex(g->hle_calls).Emit(fd);
		GpuFaultSliceTerminal(fd,"jit_sigill");
		_exit(9);
	}
	const auto dfsc        = esr & 0x3f;
#if defined(KYTY_FEX_GUEST)
 // Recover the observed mprotect faults only with a page ticket and retry the saved instruction unchanged.
 const auto access=(esr&0x40) ? Libs::Graphics::PageFaultAccess::Write : Libs::Graphics::PageFaultAccess::Read;
 // Darwin reports a translation fault for accesses to a scope with no host permissions. It can also deliver an access flag
 // fault (0xb) for a JIT store its VM map refuses (SIGBUS): the same refused store as 0xf, served by the same checks.
 const bool access_flag=in_jit && access==Libs::Graphics::PageFaultAccess::Write && dfsc==0xb;
 const bool scope_fault=dfsc==0x7 || access_flag || (access==Libs::Graphics::PageFaultAccess::Write && dfsc==0xf);
 const char* scope_retry_failure=nullptr;
 const char* bridge_failure=nullptr;
 if(in_jit && scope_fault && (signal==SIGBUS || signal==SIGSEGV) && ((esr>>26)&0x3f)==0x24 &&
    !(esr&0x400) && Common::GuestMemory::base==Common::GuestMemory::Bias &&
    far>=Common::GuestMemory::Bias && far-Common::GuestMemory::Bias<Common::GuestMemory::Domain) {
  // Any call depth (a nested guest callback included): E released by this thread, no ranked lock or memory guard held.
  if(g->running && (!epoch_depth_guest || epoch_released_guest) && !epoch_exclusive_guest && !lock_ranks && !memory_depth) {
   const uint64_t guest_far=far-Common::GuestMemory::Bias;
   if(access_flag) SafeLine().Str("FEX_ACCESS_FLAG_STORE guest_far=").Hex(guest_far).Str(" tid=").Hex(PthreadCurrentToken()).Emit(fd);
   const bool load=access==Libs::Graphics::PageFaultAccess::Read && dfsc==0x7;
#if defined(KYTY_FEX_TEST_HOOKS)
   // The fixture's service publishes the image and ends its scope.
   const bool service_live_writer=load && watch_live_writer_address && guest_far==watch_live_writer_address;
#else
   const bool service_live_writer=false;
#endif
   const bool slice=GpuFaultSliceOn(); // fixture only: no scope retry, the bridge alone, served by HandleGpuFault
   // KYTY_FEX_FIXTURE_ALIAS_READ: its sub-case makes no JIT access to a watched page, and no service without DirectCpu is bounded to
   // an established range and rights yet. Such a fault is terminal here, before any scope retry, bridge or resolver.
   const bool alias_read=Common::GuestMemory::AliasReadFixture();
   if(alias_read) bridge_failure="alias_read_unexpected_fault";
   if(!alias_read && !service_live_writer && !slice) {
    const int saved_errno=errno;
    scope_retry_failure=RetryGuestGpuScopeFault(guest_far,pc,fd,access);
    errno=saved_errno;
    if(!scope_retry_failure) { g_in_fault=0; return; }
   }
   // No-access pages with no scope ticket can belong to a pending GPU writeback.
   if(!alias_read && (service_live_writer || slice || std::strcmp(scope_retry_failure,"no_ticket")==0)) {
    const auto watch=load ? WatchAccess::Load : dfsc==0x7 ? WatchAccess::GpuStore : WatchAccess::Store;
    bridge_failure=EnterWatchStoreBridge(uc,signal,guest_far,watch);
    if(!bridge_failure) { g_in_fault=0; return; }
   }
  } else {
   WatchThreadState(fd,"scope_retry");
   scope_retry_failure="thread_state";
  }
 }
#endif
#if defined(KYTY_FEX_GUEST)
 const bool alignment=dfsc==0x21; // Darwin also reports BUS_ADRALN for translation faults; ESR identifies alignment.
#else
	const bool alignment   = info->si_code == BUS_ADRALN || dfsc == 0x21;
#endif
	if (in_jit && signal == SIGBUS && alignment) {
		stack_t altstack {};
		const bool on_altstack = sigaltstack(nullptr, &altstack) == 0 && (altstack.ss_flags & SS_ONSTACK) != 0;
		SafeLine().Str("FEX_UNALIGNED host_pc=").Hex(pc).Str(" far=").Hex(far).Str(" esr=").Hex(esr).Str(" guest_rip=")
		    .Hex(g->ctx->RestoreRIPFromHostPC(thread, pc)).Str(on_altstack ? " on_sigaltstack=1" : " on_sigaltstack=0").Emit(fd);
		const auto skip = FEXCore::ArchHelpers::Arm64::HandleUnalignedAccess(
		    thread, FEXCore::ArchHelpers::Arm64::UnalignedHandlerType::HalfBarrier, pc, &ss.__x[0], true);
		if (skip.has_value()) {
			ss.__pc = pc + *skip;
			g_unaligned.fetch_add(1);
			g_in_fault = 0;
			return;
		}
	}
	// Host code (an HLE function) branched to a guest address: x86 code is not host-executable, so this is an instruction
	// abort at the target. Resume in a host trampoline that runs the target through FEX (nested) and returns the result
	// to the HLE caller (x30). Only on the guest thread, inside guest execution.
	const auto ec = (esr >> 26) & 0x3f;
	if (!Common::GuestMemory::FexDomain() && !in_jit && g != nullptr && g->running && pthread_self() == g->guest_thread && (ec == 0x20 || ec == 0x21) && far == pc &&
	    FindRangeInView(tables,pc) != nullptr) {
		ss.__x[16] = pc;
		ss.__pc    = reinterpret_cast<uint64_t>(&FexCallbackTrampoline);
		g_in_fault = 0;
		return;
	}
	SafeLine line;
	line.Str("FEX_FAULT signal=").Hex(static_cast<uint64_t>(signal)).Str(" code=").Hex(static_cast<uint64_t>(info->si_code));
	#if defined(KYTY_FEX_GUEST)
 line.Str(" tid=").Hex(PthreadCurrentToken());
#endif
	line.Str(" host_pc=").Hex(pc).Str(" far=").Hex(far).Str(" esr=").Hex(esr);
	int code = 6;
	if (in_jit) {
		const uint64_t guest_rip = g->ctx->RestoreRIPFromHostPC(thread, pc);
		line.Str(" class=guest-jit guest_rip=").Hex(guest_rip);
		// CX stubs: a packet the HLE would have refused by name faults here in its JIT stub.
		if (const int t = AgcStubAt(g->thunk_page, guest_rip); t >= 0) line.Str(" agc_patch_stub=").Str(kAgcStubTypes[t].tag);
		if (const int t = DcbStubAt(g->thunk_page, guest_rip); t >= 0) line.Str(" agc_dcb_stub=").Str(kDcbStubTypes[t].tag);
		if (Common::GuestMemory::base != 0 && far >= Common::GuestMemory::Bias && far - Common::GuestMemory::Bias < Common::GuestMemory::Domain) line.Str(" guest_far=").Hex(far - Common::GuestMemory::Bias);
		code = 3;
	} else if (const auto* import = g_current_import.load(); import != nullptr) {
		line.Str(" class=hle-call nid=").Str(import->name.c_str()).Str(" fn=").Str(import->dbg_name.c_str());
		code = 4;
	} else if (FindRangeInView(tables,pc) != nullptr) {
		line.Str(" class=host-jumped-into-guest-code (HLE->guest callback without FEX)");
		code = 5;
	} else {
		line.Str(" class=unknown");
	}
	if (g != nullptr) {
		line.Str(" hle_calls=").Hex(g->hle_calls).Str(" translations=").Hex(g->translations).Str(" callbacks=").Hex(g_callbacks.load());
	}
	if (identity_refusal) line.Str(" identity_fault=").Str(identity_refusal);
	if (g_deferred_order.load() != 0) {
		line.Str(" deferred_order=").Hex(g_deferred_order.load()).Str(" callback_guest=").Hex(g_deferred_address.load()).Str(" object_guest=").Hex(g_deferred_object.load()).Str(" finalize_success=0");
		if (code == 6) line.Str(" context=cxa-deferred-callback provenance=unresolved");
	}
#if defined(KYTY_FEX_GUEST)
 if(scope_retry_failure) line.Str(" scope_retry=").Str(scope_retry_failure);
 if(bridge_failure) line.Str(" bridge=").Str(bridge_failure);
 GpuFaultSliceTerminal(fd,bridge_failure ? bridge_failure : scope_retry_failure ? scope_retry_failure : "unrouted");
#endif
	line.Emit(fd);
	_exit(code);
}

void InstallFaultHandler() {
	struct sigaction action {};
	action.sa_sigaction = FaultHandler;
	// SA_NODEFER: a fault inside the handler re-enters it and ends on the recursion check instead of a kernel kill.
	action.sa_flags     = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
	if(sigemptyset(&action.sa_mask)!=0) _exit(74);
#if defined(KYTY_FEX_GUEST)
 if(sigaddset(&action.sa_mask,kRendezvousSignal)!=0) _exit(74);
#endif
 if(sigaction(SIGSEGV,&action,nullptr)!=0 || sigaction(SIGBUS,&action,nullptr)!=0 || sigaction(SIGILL,&action,nullptr)!=0) _exit(74);
}

sigset_t AsyncSignals() {
	sigset_t set;
	sigfillset(&set);
	for (int sync: {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP}) {
		sigdelset(&set, sync);
	}
	return set;
}

struct ThreadStart {
	void* (*entry)(void*);
	void*    arg;
	sigset_t mask;
};

#if defined(KYTY_FEX_GUEST)
thread_local void* signal_stack=nullptr;
thread_local stack_t previous_signal_stack {};
void ReleaseCurrentSignalStack() {
 if(signal_stack==nullptr) return;
 if(previous_signal_stack.ss_sp==nullptr) { previous_signal_stack.ss_flags=SS_DISABLE; previous_signal_stack.ss_size=MINSIGSTKSZ; } // Darwin validates size even when disabling.
 if(sigaltstack(&previous_signal_stack,nullptr)!=0) { SafeLine().Str("ALTSTACK_RESTORE errno=").Hex(errno).Str(" flags=").Hex(previous_signal_stack.ss_flags).Emit(2); _exit(72); }
 if(munmap(signal_stack,256*1024)!=0) _exit(72);
 signal_stack=nullptr;
 --live_altstacks;
}
#endif
void* JitThreadMain(void* param) {
	auto start = *static_cast<ThreadStart*>(param);
	delete static_cast<ThreadStart*>(param);
	PrepareCurrentThread();
	if (pthread_sigmask(SIG_SETMASK, &start.mask, nullptr) != 0) {
		SafeLine().Str("FEX_ERROR: new JIT thread signal mask").Emit(2);
		_exit(74);
	}
	auto* result=start.entry(start.arg);
#if defined(KYTY_FEX_GUEST)
 ReleaseCurrentSignalStack();
#endif
 return result;
}

} // namespace


#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
size_t UdsArrayForTest(uint64_t token,const void** array) {
 std::lock_guard lock(uds_event_mutex);
 const auto it=uds_arrays.find(token);
 if(array) *array=it!=uds_arrays.end() ? it->second.get() : nullptr;
 return uds_arrays.size();
}
size_t UdsEventForTest(uint64_t token,const void** event,const void** property) {
 std::lock_guard lock(uds_event_mutex);
 const auto it=uds_events.find(token);
 const auto* object=it!=uds_events.end() ? it->second.get() : nullptr;
 if(event) *event=object;
 if(property) *property=object ? &object->properties : nullptr;
 return uds_events.size();
}
#endif

// Fixture witness only: live font library registry size and, for a live token, the host LibraryState it names.
size_t FontLibraryForTest(uint64_t token, const void** host) {
	std::lock_guard lock(font_library_mutex);
	const auto it = font_libraries.find(token);
	if (host != nullptr) *host = it != font_libraries.end() ? it->second : nullptr;
	return font_libraries.size();
}

// Fixture witness only, following FontLibraryForTest; host RendererState never reaches guest memory.
size_t FontRendererForTest(uint64_t token, const void** host) {
	std::lock_guard lock(font_renderer_mutex);
	const auto it = font_renderers.find(token);
	if (host != nullptr) *host = it != font_renderers.end() ? it->second : nullptr;
	return font_renderers.size();
}

// Fixture witness only; host glyphs never reach guest memory.
size_t FontGlyphForTest(uint64_t token, const void** host) {
 std::lock_guard lock(font_handle_mutex);
 const auto it=font_glyphs.find(token);
 if(host!=nullptr) *host=it!=font_glyphs.end() ? it->second : nullptr;
 return font_glyphs.size();
}

// Fixture witnesses for owned Epoll handles; host pointers never enter guest memory.
#if defined(KYTY_FEX_TEST_HOOKS) && defined(KYTY_FEX_GUEST)
size_t HttpEpollForTest(uint64_t token,const void** host) {
 std::lock_guard lock(http_epoll_mutex);
 const auto it=http_epolls.find(token);
 if(host) *host=it==http_epolls.end() ? nullptr : it->second.owner.get();
 return http_epolls.size();
}
void ClearHttpEpollForTest() {
 std::lock_guard lock(http_epoll_mutex);
 http_epolls.clear(); // Fixture only, after proving no other users.
}
void HttpEpollRollbackForTest(bool enabled) { http_epoll_rollback_for_test=enabled; }
#endif
// Fixture witness only: live font handle registry size and its host FontState, never copied into guest memory.
size_t FontHandleForTest(uint64_t token, const void** host) {
	std::lock_guard lock(font_handle_mutex);
	const auto it = font_handles.find(token);
	if (host != nullptr) *host = it != font_handles.end() ? it->second.host : nullptr;
	return font_handles.size();
}

#if defined(KYTY_FEX_GUEST)
// Fixture witness only: live JsonString registry size and, for a live token, the host string it owns.
size_t JsonStringForTest(uint64_t token, std::string* value) {
	std::lock_guard lock(json_string_mutex);
	const auto it = json_strings.find(token);
	if (it != json_strings.end() && value != nullptr) *value = *it->second.impl;
	return json_strings.size();
}

// Fixture witness only: live String JsonValue registry size and, for a live token, the impl of the host JsonString it owns (its first 8 bytes).
size_t JsonValueStringForTest(uint64_t token, std::string* value) {
	std::lock_guard lock(json_string_mutex);
	const auto it = json_value_strings.find(token);
	if (it != json_value_strings.end() && value != nullptr) {
		const std::string* impl = nullptr;
		std::memcpy(&impl, it->second, sizeof(impl));
		*value = impl != nullptr ? *impl : std::string("<null impl>");
	}
	return json_value_strings.size();
}
#endif

void PrepareCurrentThread() {
	#if defined(KYTY_FEX_GUEST)
 if(signal_stack!=nullptr) return;
 if(sigaltstack(nullptr,&previous_signal_stack)!=0) _exit(72);
#endif
#if defined(KYTY_FEX_GUEST)
 rendezvous_current=nullptr;
 (void)g; g_in_fault=0;
 volatile int* errno_slot=&errno; const int saved_errno=*errno_slot; *errno_slot=saved_errno;
 std::atomic<uint64_t> lockfree_probe{0};
 if(!lockfree_probe.is_lock_free()) _exit(74);
#endif
 ARMEmitter::Buffer::ScopedCodeWrite::PrepareThread();
 constexpr size_t size = 256 * 1024;
	stack_t          stack {};
	stack.ss_sp   = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	stack.ss_size = size;
	if (stack.ss_sp == MAP_FAILED || sigaltstack(&stack, nullptr) != 0) {
		if(stack.ss_sp!=MAP_FAILED) munmap(stack.ss_sp,size);
		SafeLine().Str("FEX_ERROR: sigaltstack").Emit(2);
  _exit(72);
 }
#if defined(KYTY_FEX_GUEST)
 signal_stack=stack.ss_sp; ++live_altstacks;
#endif
}

#if defined(KYTY_FEX_GUEST)
Libs::LibKernel::Memory::DirectCpuStatus CheckVideoOutFootprint(const Libs::Graphics::ImageInfo& image,const char*& stage) {
 using Libs::LibKernel::Memory::DirectCpuStatus;
 stage="none";
 if(!Common::GuestMemory::base) return DirectCpuStatus::Ready;
 const auto& metadata=image.metadata.range;
 const bool has_metadata=image.HasMetadata();
 if(has_metadata && !metadata.Valid()) { stage="metadata_range"; return DirectCpuStatus::InvalidRange; }
 return Libs::LibKernel::Memory::CheckVideoOutGpuReadMapping(image.data.address,image.data.size,metadata.address,has_metadata ? metadata.size : 0,stage);
}
#endif

const char* VideoOutRegisterBuffers2Guest(const SysvCall& call,uint64_t host_function,HleAdapterFn adapter,SysvCall* result) {
 using namespace Libs::VideoOut;
 std::array<uint64_t,2> slots{};
 VideoOutBufferAttribute2 attribute{};
 std::array<VideoOutBuffers,16> buffers{};
 SysvCall native=call;
 native.memory_base=0; native.guest_args=false;
 native.stack_args=reinterpret_cast<uint64_t>(slots.data());
 native.has_stack0=false;
 native.pointer=nullptr;
 std::pair<uint64_t,uint64_t> closed{};
 const auto copy=[&]() -> const char* {
#if defined(KYTY_FEX_GUEST)
  Libs::LibKernel::Memory::FiberMemoryGuard memory;
#endif
  closed={};
  if(!ReadHleSnapshot(call.stack_args,slots.data(),sizeof(slots),alignof(uint64_t))) { closed={call.stack_args,sizeof(slots)}; return "VIDEO_REGISTER_BUFFERS_STACK"; }
  if(call.gp[5]) {
   if(!ReadHleSnapshot(call.gp[5],&attribute,sizeof(attribute),alignof(VideoOutBufferAttribute2))) { closed={call.gp[5],sizeof(attribute)}; return "VIDEO_REGISTER_BUFFERS_ATTRIBUTE"; }
   native.gp[5]=reinterpret_cast<uint64_t>(&attribute);
  }
  if(call.gp[3]) {
   const int count=int32_t(call.gp[4]);
   if(!slots[1] && call.gp[5] && count>=1 && count<=int(buffers.size())) {
    // The HMD category can dereference a reprojection descriptor and its nested source pointer.
    if(int32_t(slots[0])==0x10) return "VIDEO_REGISTER_BUFFERS_HMD_REPROJECTION_UNQUALIFIED";
    if(!ReadHleSnapshot(call.gp[3],buffers.data(),sizeof(VideoOutBuffers)*count,alignof(VideoOutBuffers))) { closed={call.gp[3],sizeof(VideoOutBuffers)*count}; return "VIDEO_REGISTER_BUFFERS_ARRAY"; }
    for(int i=0;i<count;++i) for(const auto* pointer:{buffers[i].data,buffers[i].metadata}) {
     if(pointer && !Common::GuestMemory::Valid(reinterpret_cast<uint64_t>(pointer),1)) return "VIDEO_REGISTER_BUFFERS_ADDRESS_DOMAIN";
    }
   }
   native.gp[3]=reinterpret_cast<uint64_t>(buffers.data());
  }
  return nullptr;
 };
 unsigned round=0;
 while(const char* refused=copy()) if(const char* error=OpenHleInput(closed.first,closed.second,round,refused,"VIDEO_OUT_ABORTED")) return error;
 adapter(host_function,&native);
 if(native.unsupported) return "VIDEO_OUT_ADAPTER";
 result->rax=native.rax;
 result->unsupported=native.unsupported;
 return nullptr;
}

int CreateJitThread(pthread_t* thread, void* (*entry)(void*), void* arg, ThreadCreateFn create) {
 if(prechild_load_active) return EBUSY;
 prechild_history.store(true,std::memory_order_release);
	// The record belongs to the new thread once create() succeeds (it frees it, possibly before create() returns):
	// the caller's own mask stays in a local.
	sigset_t       caller_mask;
	const sigset_t async = AsyncSignals();
	if (const int error = pthread_sigmask(SIG_BLOCK, &async, &caller_mask); error != 0) { // inherited until prepared
		return error;
	}
	auto*     start  = new ThreadStart {entry, arg, caller_mask};
	const int result = create(thread, nullptr, JitThreadMain, start);
	if (result != 0) {
		delete start; // never handed over
	}
	if (pthread_sigmask(SIG_SETMASK, &caller_mask, nullptr) != 0) {
		SafeLine().Str("FEX_ERROR: caller signal mask not restored after thread creation").Emit(2);
		_exit(74);
	}
	return result;
}

namespace {
// Set only by a KERN_SUCCESS of thread_set_x86_64_compat(1) on this host thread. The SDK has no getter: this witness and
// the litmus fixtures are the only evidence. The setting is per thread and not inherited by new threads.
thread_local bool hardware_tso_thread=false;
bool EnableHardwareTsoThread() {
 bool supported=false;
 if(__builtin_available(macOS 26.6,*)) supported=os_cross_arch_is_supported(OS_CROSS_ARCH_X86_64);
 kern_return_t kr=KERN_NOT_SUPPORTED;
#if defined(KYTY_FEX_GUEST)
 if(supported && g->child && thread_mutant==10) kr=KERN_DENIED; // fixture: child refused after an enabled principal
 else
#endif
 if(supported) kr=thread_set_x86_64_compat(1);
 hardware_tso_thread=kr==KERN_SUCCESS;
 if(!hardware_tso_thread) SafeLine().Str(g->child ? "HW_TSO_REFUSED thread=child kr=" : "HW_TSO_REFUSED thread=principal kr=").Hex(static_cast<uint32_t>(kr)).Str(supported ? " os_supported=1" : " os_supported=0").Emit(2);
 return hardware_tso_thread;
}
// The lifecycle lock protects FEX construction/destruction only; ExecuteThread never owns it.
bool InitializeThreadContext() {
 if(prechild_load_active) return false;
 if(g->child) prechild_history.store(true,std::memory_order_release);
 if(!SealStateTables(*g)) return false; // A new clone seals pointers to its own copied objects.
#if defined(KYTY_FEX_GUEST)
 sigset_t entry_mask;
 if(pthread_sigmask(SIG_BLOCK,nullptr,&entry_mask)!=0 || sigismember(&entry_mask,kRendezvousSignal)!=0) return false;
 RendezvousSignalMask rendezvous_mask;
#endif
#if defined(KYTY_FEX_GUEST)
 if(!g->child) { principal_guest=g; first_principal_token=PthreadCurrentToken(); }
#endif
 // Before any FEX allocation: a refused thread leaves nothing to roll back and no barrier-free code is ever compiled.
 if(g->options.hardware_tso && !EnableHardwareTsoThread()) return false;
#if defined(KYTY_FEX_GUEST)
 std::lock_guard lock(jit_lifecycle_mutex);
#endif
	g->ctx = FEXCore::Context::Context::CreateNewContext(DarwinHostFeatures());
#if defined(KYTY_FEX_GUEST)
 if(g->child && thread_mutant==7) return false;
#endif
	g->signals=std::make_unique<NoGuestSignals>();
 g->ctx->SetSignalDelegator(g->signals.get());
	g->ctx->SetSyscallHandler(&g_hle);
	g->ctx->EnableExitOnHLT();
 g->ctx->SetHardwareTSOSupport(g->options.hardware_tso && hardware_tso_thread); // true only after this thread's KERN_SUCCESS
	if (!g->ctx->SetGuestMemoryBase(Common::GuestMemory::base)) return false;
	if (!g->ctx->InitCore()) {
		return false;
	}
	g->thread = g->ctx->CreateThread();
	// What FEX's Linux ThreadManager does per thread: a GDT with a flat 64-bit user CS and a guarded call-return stack.
	auto& s = g->thread->CurrentFrame->State;
	s.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = g->gdt.data();
	s.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = g->gdt.data();
	s.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
	auto* cs = FEXCore::Core::CPUState::GetSegmentFromIndex(s, s.cs_idx);
	FEXCore::Core::CPUState::SetGDTLimit(cs, 0xFFFFF);
	cs->L       = 1;
	s.cs_cached = 0;
	g->call_ret = mmap(nullptr, CallRetSize + 2 * CallRetGuard, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (g->call_ret == MAP_FAILED) {
		return false;
	}
#if defined(KYTY_FEX_GUEST)
 ++live_callrets;
 if(g->child && thread_mutant==8) return false;
#endif
	g->thread->CallRetStackBase = static_cast<uint8_t*>(g->call_ret) + CallRetGuard;
	if (mprotect(g->thread->CallRetStackBase, CallRetSize, PROT_READ | PROT_WRITE) != 0) {
		return false;
	}
	g->ctx->SetFlagsFromCompactedEFLAGS(g->thread, 0x202);
#if defined(KYTY_FEX_GUEST)
 return PublishRendezvousParticipant();
#else
 return true;
#endif
}
// First half: guest memory owned by the State (errno and localtime pages). Multi-child: inside the exit section, under E.
void DestroyThreadGuestMemory() {
#if defined(KYTY_FEX_GUEST)
 if(g->boot_env_mapping!=0) {
  if(!g->options.free_guest(g->boot_env_mapping,0x4000)) { Trace("EXIT76 site=boot_env_free"); _exit(76); }
  g->boot_env_mapping=0;
  g->boot_env_used=0;
  g->boot_env_values.clear();
 }
 if(g->errno_mapping!=0) { if(!g->options.free_guest(g->errno_mapping,0x4000)) { Trace("EXIT76 site=errno_free"); _exit(76); } g->errno_mapping=0; }
#endif
#if defined(KYTY_FEX_GUEST)
 if(g->localtime_mapping!=0) { if(!g->options.free_guest(g->localtime_mapping,0x4000)) { Trace("EXIT76 site=localtime_free"); _exit(76); } g->localtime_mapping=0; }
#endif
}
// Second half: FEX thread, call-return stack and context, under the lifecycle lock only. It touches neither guest memory
// nor the inventory; multi-child: after the exit section, E released, so it may run during another child's creation.
void DestroyThreadFex() {
#if defined(KYTY_FEX_GUEST)
 RendezvousSignalMask rendezvous_mask;
 if(rendezvous_current) rendezvous_current->available.store(0,std::memory_order_release);
 rendezvous_current=nullptr;
#endif
#if defined(KYTY_FEX_GUEST)
 std::lock_guard lock(jit_lifecycle_mutex);
#endif
 if(g->thread!=nullptr) { g->ctx->DestroyThread(g->thread); g->thread=nullptr; }
 if(g->call_ret!=nullptr && g->call_ret!=MAP_FAILED) { if(munmap(g->call_ret,CallRetSize+2*CallRetGuard)!=0) { Trace("EXIT76 site=call_ret_unmap"); _exit(76); }
#if defined(KYTY_FEX_GUEST)
 --live_callrets;
#endif
 }
 g->call_ret=nullptr; g->ctx.reset(); g->signals.reset();
 // Runs on the guest thread itself (GuestChildMain), after its last JIT code: give the thread back its default model.
 if(hardware_tso_thread) { const kern_return_t kr=thread_set_x86_64_compat(0); hardware_tso_thread=kr!=KERN_SUCCESS; }
}
void DestroyThreadContext() { if(prechild_load_active) { Trace("EXIT76 site=destroy_context_prechild"); _exit(76); } DestroyThreadGuestMemory(); DestroyThreadFex(); }
}

#if defined(KYTY_FEX_GUEST)
// 1-based index, in source order, of the first LoaderReadHeldGuest condition that fails; 0 when the authority is held.
static unsigned LoaderReadMiss(const LoaderAuthority& a) noexcept {
 unsigned n=0;
 const auto miss=[&](bool held) { ++n;return !held; };
 if(miss(a.qualified) || miss(a.rendezvous.has_value()) || miss(a.rendezvous->held) || miss(!a.rendezvous->neutral_release) || miss(epoch_exclusive_guest) || miss(!epoch_depth_guest) || miss(g!=nullptr) || miss(g==principal_guest) || miss(g->running) || miss(!g->child) || miss(g->call_depth==1) || miss(PthreadCurrentToken()==a.principal.token) || miss(reinterpret_cast<uint64_t>(g)==a.principal.state) || miss(g->hle_calls==a.principal.sequence) || miss(reinterpret_cast<uint64_t>(g->rendezvous_guest.get())==a.principal.participant) || miss(pthread_equal(pthread_self(),reinterpret_cast<pthread_t>(a.principal.native))!=0)) return n;
 return 0;
}
bool LoaderReadHeldGuest(const LoaderAuthority& a) noexcept {
 return LoaderReadMiss(a)==0;
}
bool LoaderReadStub(const LoaderAuthority& a,uint64_t value,const std::string& name) noexcept {
 if(!LoaderReadHeldGuest(a) || value<g->thunk_page+ThunkSlot || (value-g->thunk_page)%ThunkSlot) return false;
 const auto index=(value-g->thunk_page)/ThunkSlot-1;
 if(index>=g->imports.size()) return false;
 const auto& import=g->imports[index];
 return import.kind==ImportKind::Unresolved && import.name==name && !import.host_function && !import.adapter && !import.signature;
}
bool LoaderReadAllows(const LoaderAuthority& a,uint64_t address,uint64_t size) noexcept {
 if(!LoaderReadHeldGuest(a) || !size || !Common::GuestMemory::Valid(address,size)) return false;
 for(const auto& r:a.inventory) if(address<r.address+r.size && r.address<address+size) return false;
 for(const auto& [at,bytes]:a.excluded) if(address<at+bytes && at<address+size) return false;
 for(const auto& [at,bytes]:a.operations) if(address<at+bytes && at<address+size) return false;
 return true;
}
#endif
#if defined(KYTY_FEX_GUEST)
size_t SemaphoreCount() { std::lock_guard lock(sem_registry); return semaphores_guest.size(); }
const char* ShutdownSemaphores() {
 if(live_children.load()!=0) return "TEARDOWN_CHILDREN_LIVE";
 std::lock_guard lock(sem_registry);
 for(const auto& [address,object]:semaphores_guest) if(object->users!=0) return "TEARDOWN_USERS_LIVE";
 semaphores_guest.clear(); return nullptr;
}
#endif
#if defined(KYTY_FEX_GUEST)
uint64_t WriteAccepted() { std::lock_guard lock(write_mutex); return write_accepted; }
#endif
static std::atomic<bool> host_thread_hardware_tso{false};
void SetHostThreadHardwareTso(bool hardware_tso) { host_thread_hardware_tso.store(hardware_tso,std::memory_order_release); }
void EnableHardwareTsoHostThread(const char* who) {
 // The identity view's x86 paths were validated on a TSO host only (the frontend records --tso-hw then).
 if(!Common::GuestMemory::guest_identity || !host_thread_hardware_tso.load(std::memory_order_acquire)) return;
 bool supported=false;
 if(__builtin_available(macOS 26.6,*)) supported=os_cross_arch_is_supported(OS_CROSS_ARCH_X86_64);
 uint64_t fpcr_before=0,fpcr_after=0; // the compat mode is undocumented outside TSO: FPCR read on both sides of the trap
 __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr_before));
 const kern_return_t kr=supported ? thread_set_x86_64_compat(1) : KERN_NOT_SUPPORTED;
 __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr_after));
 SafeLine().Str("HW_TSO_THREAD ").Str(who).Str(" kr=").Hex(static_cast<uint32_t>(kr)).Str(supported ? " os_supported=1" : " os_supported=0").Str(kr==KERN_SUCCESS ? " enabled=1" : " enabled=0").Str(" fpcr_before=").Hex(fpcr_before).Str(" fpcr_after=").Hex(fpcr_after).Emit(2);
 // guest_identity (and X86Path): they rely on this thread being TSO (plain stores of commands, labels and readbacks).
 if(kr!=KERN_SUCCESS && Common::GuestMemory::guest_identity) { SafeLine().Str("X86_PATH_REFUSED reason=host_thread_hw_tso who=").Str(who).Emit(2); _exit(2); }
}
bool Initialize(const Options& options, RuntimeLinker& linker) {
 if(prechild_load_active) return false;
	if (RuntimeLinker::HasProcessRuntime() || g != nullptr || options.alloc_guest == nullptr || options.continue_unresolved || (!options.tso && !options.allow_no_tso) || (options.hardware_tso && !options.tso)) {
		return false;
	}
#if defined(KYTY_FEX_GUEST)
 if(options.free_guest==nullptr) return false;
#endif
#if defined(KYTY_FEX_GUEST)
 write_accepted=0; write_poisoned.store(false);
#endif
	PrepareCurrentThread();
#if defined(KYTY_FEX_GUEST)
 if(!InstallRendezvousSignal()) return false;
#endif
 if(!linker.ClaimProcessRuntime()) return false;
	g          = new State;
	g->options = options;
	g->guest_thread = pthread_self();
	g->thunk_page = options.alloc_guest(ThunkPageSize);
	if (g->thunk_page == 0) {
		return false;
	}
	auto* page = Common::GuestMemory::Pointer<uint8_t>(g->thunk_page, ThunkPageSize);
	std::memset(page, 0xcc, ThunkPageSize);
	g->done   = g->thunk_page;
	page[0]   = 0xf4; // hlt: leaves ExecuteThread (EnableExitOnHLT)
#if defined(KYTY_FEX_GUEST)
 page[10]=0x0f; page[11]=0x05;
#endif
	g->error_trap = g->thunk_page + 8; // inside the hlt slot, never declared executable
	InstallFaultHandler();
	LogMan::Throw::InstallHandler(ThrowHandler);
	LogMan::Msg::InstallHandler(MsgHandler);
	FEXCore::Config::Initialize();
	if (const char* directory = std::getenv("KYTY_FEX_CACHE_DIR"); directory != nullptr) FEXCore::Config::SetCacheDirectory(directory);
	else if (Common::GuestMemory::FexDomain()) return false;
	FEXCore::Config::Load();
	FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
	FEXCore::Config::Set(FEXCore::Config::CONFIG_TSOENABLED, options.tso ? "1" : "0");
#if defined(KYTY_FEX_GUEST)
 FEXCore::Config::Set(FEXCore::Config::CONFIG_VECTORTSOENABLED,options.tso ? "1" : "0");
 FEXCore::Config::Set(FEXCore::Config::CONFIG_MEMCPYSETTSOENABLED,options.tso ? "1" : "0");
#endif
	FEXCore::Config::Set(FEXCore::Config::CONFIG_DISKCACHE, "0"); // persistent code cache stays off on Darwin (main-TLS)
	if (Common::GuestMemory::FexDomain()) {
		FEXCore::Config::Set(FEXCore::Config::CONFIG_SMCCHECKS, "0");
		FEXCore::Config::Set(FEXCore::Config::CONFIG_X86DISASSEMBLE, "0");
	}
 if(!InitializeThreadContext()) { std::fputs("HEAP_TRACE_INIT_CONTEXT_REFUSED\n",stderr); return false; }
#if defined(KYTY_FEX_GUEST)
 if(Common::GuestMemory::FexDomain()) {
  namespace M=Libs::LibKernel::Memory;
  // No dispatch epoch is held: a private allocation may use the existing CP lane without waiting under shared E.
  if(!M::BeginCreateVm()) { std::fputs("HEAP_TRACE_INIT_CREATE_VM_BUSY\n",stderr); return false; }
  struct AllocationEnd { ~AllocationEnd() { M::RuntimeAllocation(false); M::EndCreateVm(); } } end;
  M::RuntimeAllocation(true,true);
  const uint64_t page=options.alloc_guest(0x4000);
  if(!page) { std::fputs("HEAP_TRACE_INIT_ALLOC_FAILED\n",stderr); return false; }
  if(!M::FreshRuntimePage(page)) { std::fflush(nullptr); _exit(76); }
  std::memset(Common::GuestMemory::Pointer<void>(page,0x4000),0,0x4000);
  *Common::GuestMemory::Pointer<uint64_t>(page+kSanitizerNewOffset,8)=kSanitizerNewSize;
  *Common::GuestMemory::Pointer<uint64_t>(page+kSanitizerMallocOffset,8)=kSanitizerMallocSize;
  { std::lock_guard registry(child_registry_mutex); g->heap_trace_mapping=page; }
 }
#endif
 g->initialized=true;
 return true;
}

uint64_t HeapTraceGuestPage() {
#if defined(KYTY_FEX_GUEST)
 const State* owner=g && g->child ? principal_guest : g;
 return owner ? owner->heap_trace_mapping : 0;
#else
 return 0;
#endif
}

bool HasProcessRuntime() { return RuntimeLinker::HasProcessRuntime(); }

GuestCallContext ClassifyGuestCall(uint64_t expected_tcb) {
 if(!g || !pthread_equal(pthread_self(),g->guest_thread)) return GuestCallContext::Refused;
 if(!g->initialized || !g->ctx || !g->thread || g->thread->CTX!=g->ctx.get() || !g->thread->CurrentFrame || g->thread->CurrentFrame->Thread!=g->thread) return GuestCallContext::Refused;
 if(!g->running) return g->call_depth==0 ? GuestCallContext::Boot : GuestCallContext::Refused;
#if defined(KYTY_FEX_GUEST)
 const bool valid=expected_tcb && g==principal_guest && !g->child && g->call_depth==1 && !g->active_fiber_guest && !Libs::Fiber::HasActiveContext() && !g->exit_requested && g->stop_reason.empty() && first_stop_state.load(std::memory_order_acquire)==0 && !g->exec_query_refused.load(std::memory_order_acquire) && epoch_depth_guest==1 && !epoch_released_guest && !epoch_exclusive_guest && g->thread->CurrentFrame->State.fs_cached==expected_tcb;
 return valid ? GuestCallContext::Nested : GuestCallContext::Refused;
#else
 (void)expected_tcb;
 return GuestCallContext::Refused;
#endif
}
#if defined(KYTY_FEX_TEST_HOOKS)
bool GuestTlsForTest(uint64_t* fs,uint64_t* gs,uint64_t new_gs,bool write_gs) {
 if(!g || !pthread_equal(pthread_self(),g->guest_thread) || !g->initialized || !g->ctx || !g->thread || g->thread->CTX!=g->ctx.get() || !g->thread->CurrentFrame || g->thread->CurrentFrame->Thread!=g->thread || !fs || !gs) return false;
 auto& state=g->thread->CurrentFrame->State;
 if(write_gs) state.gs_cached=new_gs;
 *fs=state.fs_cached; *gs=state.gs_cached;
 return true;
}
#endif

bool IsInitialized() {
	return g != nullptr && g->thread != nullptr;
}

#if defined(KYTY_FEX_GUEST)
bool StagingRuntimeModule() {
 const auto* hold=runtime_module_staging;
 return hold && hold->held && !hold->retained_init && epoch_exclusive_guest && !epoch_depth_guest && !epoch_released_guest &&
        hold->generation==RendezvousExclusive::next_generation && g==principal_guest && !g->child && g->call_depth==1;
}
bool RuntimeModuleCodeOverlaps(uint64_t guest,uint64_t size) {
 if(!size || !StagingRuntimeModule()) return false;
 for(const auto& member:runtime_module_staging->members) {
  const auto& p=*member.participant;
  if(p.phase.load(std::memory_order_acquire)==uint64_t(RendezvousPhase::Guest) && p.parked_code_size &&
     p.parked_code_guest<guest+size && guest<p.parked_code_guest+p.parked_code_size) return true;
 }
 return false;
}
constexpr size_t FirstOverlappingThunk(uint64_t block,uint64_t size,uint64_t first,uint64_t end) {
 const auto start=std::max(block,first),limit=std::min(block+size,end);
 if(start>=limit) return 0;
 const auto offset=start-first;
 const auto slot=offset/ThunkSlot+(offset%ThunkSlot>=ThunkSize);
 return first+slot*ThunkSlot<limit ? slot+1 : 0;
}
static_assert(FirstOverlappingThunk(0x10f,1,0x100,0x130)==0 &&
              FirstOverlappingThunk(0x10f,2,0x100,0x130)==2 &&
              FirstOverlappingThunk(0x0ff,2,0x100,0x130)==1);
size_t RuntimeModuleFirstThunkOverlap() {
 if(!StagingRuntimeModule()) return 0;
 const auto first=g->thunk_page+ThunkSlot*(g->imports.size()+1),end=g->thunk_page+ImportSlotBytes();
 size_t earliest=0;
 for(const auto& member:runtime_module_staging->members) {
  const auto& p=*member.participant;
  if(p.phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Guest) || !p.parked_code_size) continue;
  const auto slot=FirstOverlappingThunk(p.parked_code_guest,p.parked_code_size,first,end);
  if(slot && (!earliest || slot<earliest)) earliest=slot;
 }
 return earliest;
}
bool RuntimeModuleHasImport(const std::string& name) {
 assert(StagingRuntimeModule());
 return g->import_index.contains(name);
}
#endif

uint64_t AddImportThunk(uint64_t host_function, uint64_t hle_adapter, const std::string& name, const std::string& dbg_name, const HleSignature* signature) {
	RequireEngine("AddImportThunk");
#if defined(KYTY_FEX_GUEST)
 if(live_children.load()!=0 && !g->import_index.contains(name)
#if defined(KYTY_FEX_GUEST)
    && !StagingRuntimeModule()
#endif
 ) { RequestStop("IMPORT_TABLE_FROZEN_WHILE_CHILDREN_LIVE"); return 0; }
#endif
	if (!HleContractMatches(dbg_name, signature) || !HleSimpleBindingMatches(dbg_name, signature) || (signature != nullptr && signature->adapter != reinterpret_cast<HleAdapterFn>(hle_adapter))) {
		Trace("HLE_CONTRACT_SIGNATURE_MISMATCH phase=load nid=%s fn=%s native_entered=0", name.c_str(), dbg_name.c_str());
		return 0;
	}
	if (auto it = g->import_index.find(name); it != g->import_index.end()) {
		const auto& old = g->imports[it->second];
		if (old.host_function != host_function || old.adapter != hle_adapter || old.signature != signature || old.dbg_name != dbg_name) {
			Trace("HLE_BINDING_CONFLICT phase=load nid=%s fn=%s", name.c_str(), dbg_name.c_str());
			return 0;
		}
		return ImportEntry(g->thunk_page, g->thunk_page + ThunkSlot * (it->second + 1));
	}
	if ((g->imports.size() + 2) * ThunkSlot > ImportSlotBytes()) {
		return 0;
	}
	Import import;
	import.signature = signature;
	import.host_function = host_function;
	import.adapter       = hle_adapter;
	import.name          = name;
	import.dbg_name      = dbg_name;
	const auto contract = DescribeHle(dbg_name, signature, name);
	import.admitted_guest = contract.admitted; // the contract, binding and adapter checks above passed for these fields
	import.thread_model_kind = contract.admitted ? ThreadModelKind(dbg_name, name, signature) : ThreadKindNone;
	if (x86_hle_lean_bits != 0) if (static std::atomic<bool> printed {false}; !printed.exchange(true)) std::fprintf(stderr, "X86_HLE_LEAN bits=%u effective=%d inventory=%d agc_registry=%d\n", x86_hle_lean_bits, int(Common::GuestMemory::X86Path()), int(X86HleLean(1)), int(X86HleLean(2)));
	if (hle_dispatch_id_on) { // after the last assignment of name and dbg_name; the same calls as at each dispatch
		import.name.SetKey();
		import.dbg_name.SetKey();
		import.id_resolved = true;
#if defined(KYTY_FEX_GUEST)
		import.sema_op = uint8_t(SemaOperation(dbg_name));
		import.event_flag_op = uint8_t(EventFlagOperation(dbg_name));
#endif
#if defined(KYTY_FEX_GUEST)
		import.plugin_guest = FindPluginHle(dbg_name, name);
#endif
#if defined(KYTY_FEX_GUEST)
		import.runtime_guest = RuntimeServiceContract(dbg_name, name, signature);
#endif
		if (static std::atomic<bool> printed {false}; !printed.exchange(true)) std::fprintf(stderr, "HLE_DISPATCH_ID on=1 key=name,nid lookups=sema,event_flag,plugin,runtime\n");
	}
#if defined(KYTY_FEX_GUEST)
	// child-caller contract diff witness: the baseline contract evaluated in this binary, each field compared with the rich contract.
	{
	 const auto base = DescribeHle(dbg_name, signature, name, false);
	 bool differs = false;
	 const auto field = [&](const char* f, const char* b, const char* j) { if (std::string_view(b) != j) { differs = true; } };
	 field("classification", base.classification, contract.classification); field("direction", base.direction, contract.direction);
	 field("translation", base.translation, contract.translation); field("status", base.status, contract.status);
	 field("admitted", base.admitted ? "1" : "0", contract.admitted ? "1" : "0");
	 if (differs) {
	  std::string sig = signature == nullptr ? "none" : std::string(signature->result.shape) + ":" + std::to_string(signature->result.bytes) + "(";
	  if (signature != nullptr) { for (size_t i = 0; i < signature->count; ++i) sig += (i ? "," : "") + std::string(signature->arguments[i].shape) + ":" + std::to_string(signature->arguments[i].bytes); sig += signature->variadic ? ",...)" : ")"; }
	 }
	}
#endif
	g->imports.push_back(import); g->tables_dirty=true;
	g->import_index.emplace(name, g->imports.size() - 1);
	const uint64_t slot = g->thunk_page + ThunkSlot * g->imports.size();
	std::memcpy(Common::GuestMemory::Pointer<void>(slot, sizeof(kImportThunkBytes)), kImportThunkBytes, sizeof(kImportThunkBytes));
	for (size_t t = 0; Common::GuestMemory::X86Path() && t < size_t(agc_stub_mode == 2 ? 3 : agc_stub_mode); ++t) {
		if (dbg_name != kAgcStubTypes[t].dbg_name || agc_stub_slots[t].load(std::memory_order_acquire)) continue;
		const uint64_t stub = g->thunk_page + AgcStubOffset + t * AgcStubStride, counter = g->thunk_page + AgcStubCounters + 4 * t;
		uint8_t bytes[sizeof(kAgcStubBytes)];
		std::memcpy(bytes, kAgcStubBytes, sizeof(bytes));
		bytes[AgcStubOpcode] = kAgcStubTypes[t].opcode;
		const auto disp = int32_t(int64_t(counter) - int64_t(stub + AgcStubCounterNext));
		const auto rel = int32_t(int64_t(slot) - int64_t(stub + sizeof(bytes)));
		std::memcpy(bytes + AgcStubCounterDisp, &disp, sizeof(disp));
		std::memcpy(bytes + AgcStubJump + 1, &rel, sizeof(rel));
		std::memset(Common::GuestMemory::Pointer<void>(counter, 4), 0, 4); // the page was filled with 0xcc
		std::memcpy(Common::GuestMemory::Pointer<void>(stub, sizeof(bytes)), bytes, sizeof(bytes));
		agc_stub_slots[t].store(slot, std::memory_order_release);
		// stderr, not Trace: the proof of installation must survive the dropped traces.
		std::fprintf(stderr, "AGC_PATCH_ADD_STUB_INSTALLED type=%s nid=%s stub=%llx slot=%llx\n", kAgcStubTypes[t].tag, name.c_str(), (unsigned long long)stub, (unsigned long long)slot);
	}
	for (size_t t = 0; agc_dcb_stub_mode && Common::GuestMemory::X86Path() && t < DcbStubCount; ++t) {
		const auto& type = kDcbStubTypes[t];
		if (dbg_name != type.dbg_name || agc_dcb_slots[t].load(std::memory_order_acquire)) continue;
		if (!agc_dcb_stub_indirect && std::strstr(type.dbg_name, "RegistersIndirect")) { // never published: every consumer keeps the HLE slot
			std::fprintf(stderr, "AGC_DCB_STUB_REFUSED type=%s mode=%d nid=%s reason=indirect_no_parity\n", type.tag, agc_dcb_stub_mode, name.c_str());
			continue;
		}
		if (std::strcmp(type.tag, "ucind") == 0 && Loader::SystemContentIsTrinityMode()) continue; // its header is R=0 (libs/agc.cpp reg_indirect_pm4_r)
		const uint64_t stub = g->thunk_page + DcbStubOffset + t * DcbStubStride, counter = g->thunk_page + DcbStubCounters + 4 * t;
		uint8_t bytes[DcbStubStride];
		std::memcpy(bytes, type.bytes, type.size);
		const auto disp = int32_t(int64_t(counter) - int64_t(stub + type.counter_next));
		const auto rel = int32_t(int64_t(slot) - int64_t(stub + DcbStubJump + 5));
		std::memcpy(bytes + type.counter_next - 4, &disp, sizeof(disp));
		std::memcpy(bytes + DcbStubJump + 1, &rel, sizeof(rel));
		if (agc_dcb_stub_mode == 2) { bytes[type.size - DcbStubServed] = 0xeb; bytes[type.size - DcbStubServed + 1] = 0x09; } // jmp m2
		std::memset(Common::GuestMemory::Pointer<void>(counter, 4), 0, 4); // the page was filled with 0xcc
		std::memcpy(Common::GuestMemory::Pointer<void>(stub, type.size), bytes, type.size);
		agc_dcb_slots[t].store(slot, std::memory_order_release);
		// stderr, not Trace: as AGC_PATCH_ADD_STUB_INSTALLED.
		std::fprintf(stderr, "AGC_DCB_STUB_INSTALLED type=%s mode=%d nid=%s stub=%llx slot=%llx\n", type.tag, agc_dcb_stub_mode, name.c_str(), (unsigned long long)stub, (unsigned long long)slot);
	}
	return ImportEntry(g->thunk_page, slot);
}

uint64_t AddUnresolvedThunk(const std::string& name) {
	RequireEngine("AddUnresolvedThunk");
	const bool existing = g->import_index.contains(name);
	const auto slot = AddImportThunk(0, 0, name, "<unresolved>");
	if (slot != 0) {
		auto& import = g->imports[(slot - g->thunk_page) / ThunkSlot - 1];
		if (existing) {
			if (import.kind != ImportKind::Unresolved) { Trace("UNRESOLVED_KIND_CONFLICT phase=load nid=%s", name.c_str()); return 0; }
		} else import.kind = ImportKind::Unresolved;
	}
	return slot;
}

bool AddGuestCodeUntil(uint64_t base, uint64_t size, const std::string& module, std::chrono::steady_clock::time_point until) {
	RequireEngine("AddGuestCode");
#if defined(KYTY_FEX_GUEST)
 if(live_children.load()!=0
#if defined(KYTY_FEX_GUEST)
    && !StagingRuntimeModule()
#endif
 ) { RequestStop("CODE_TABLE_FROZEN_WHILE_CHILDREN_LIVE"); return false; }
#endif
	// Code-range publication shares the existing registry with the neutral CP reader.
#if defined(KYTY_FEX_GUEST)
 std::unique_lock registry(child_registry_mutex,std::defer_lock);
 if(until==std::chrono::steady_clock::time_point::max()) registry.lock();
 else if(!registry.try_lock_until(until) || std::chrono::steady_clock::now()>=until) return false;
#else
 if(until!=std::chrono::steady_clock::time_point::max() && std::chrono::steady_clock::now()>=until) return false;
#endif
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
 if(!StagingRuntimeModule())
#endif
 {
  if(until==std::chrono::steady_clock::time_point::max()) AddAuthorityGuest(base, size, module);
  else if(!AddAuthorityUntil(base, size, module, until)) return false;
 }
#endif
 g->ranges.push_back({base, size, 0, 0, module}); g->tables_dirty=true;
 return true;
}

void AddGuestCode(uint64_t base, uint64_t size, const std::string& module) {
 (void)AddGuestCodeUntil(base, size, module, std::chrono::steady_clock::time_point::max());
}

#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS) && defined(KYTY_FEX_GUEST)
bool SealStateTablesForTest() { return g && !g->running && live_children.load()==0 && SealStateTables(*g); }
StateTableViewTest StateTableViewForTest(uint64_t thunk,uint64_t address,uint64_t retained_view) {
 StateTableViewTest result{};
 if(!g) return result;
 const auto* view=ReadStateTables();
 if(retained_view) {
  view=nullptr;
  for(const auto& owned:g->table_views) if(reinterpret_cast<uint64_t>(owned.get())==retained_view) { view=owned.get(); break; }
 }
 if(!view || view->owner!=g) return result;
 result.exec_query_refused=g->exec_query_refused.load(std::memory_order_acquire);
 result.owner=reinterpret_cast<uint64_t>(g); result.view=reinterpret_cast<uint64_t>(view); result.generation=view->generation; result.imports=view->imports.size(); result.ranges=view->ranges.size(); result.retained=g->table_views.size();
 if(thunk>=g->thunk_page+ThunkSlot && (thunk-g->thunk_page)%ThunkSlot==0) {
  const auto index=(thunk-g->thunk_page)/ThunkSlot-1;
  if(index<view->imports.size()) { const auto* item=view->imports[index]; result.import_object=reinterpret_cast<uint64_t>(item); result.calls=item->calls; result.signature=reinterpret_cast<uint64_t>(item->signature); result.unresolved=item->kind==ImportKind::Unresolved; }
 }
 if(const auto* range=FindRangeInView(view,address,&result.ordinal)) { result.range_object=reinterpret_cast<uint64_t>(range); result.translations=range->translations; result.first_block=range->first_block; result.live=range->live; }
 return result;
}
NoExecRefusalWitnessTest NoExecRefusalWitnessForTest(uint64_t valid_address) {
 NoExecRefusalWitnessTest result{};
 if(prechild_load_active) return result;
 if(!g || g->running || live_children.load()!=0 || !pthread_equal(pthread_self(),g->guest_thread) || !g->ctx || !g->thread || g->thread->CTX!=g->ctx.get() || g->thread->CurrentFrame->Thread!=g->thread || g->tables_dirty || g->exec_query_refused.load(std::memory_order_acquire)) return result;
 const auto* view=ReadStateTables();
 if(!view || view->owner!=g || view->imports.size()!=g->imports.size() || view->imports.size()+1>=ThunkPageSize/ThunkSlot || !Common::GuestMemory::Valid(g->thunk_page,ThunkPageSize)) return result;
 const auto* valid=FindRangeInView(view,valid_address);
 if(!valid || !valid->live) return result;
 for(const auto* range:view->ranges) if(range->live && range->base<g->thunk_page+ThunkPageSize && (range->base>=g->thunk_page || g->thunk_page-range->base<range->size)) return result;
 const auto host_entry=[&](uint64_t address) -> uint64_t {
  const auto& cpu=g->thread->CurrentFrame->State;
  if(!cpu.L1Pointer) return 0;
  // shortcut: pinned FEX L1 is {HostCode,GuestCode} with a byte-scaled mask; recheck if FEX changes.
  std::array<uint64_t,2> entry{};
  std::memcpy(entry.data(),reinterpret_cast<const void*>(cpu.L1Pointer+((address & (cpu.L1Mask>>4))*sizeof(entry))),sizeof(entry));
  return entry[1]==address ? entry[0] : 0;
 };
 result.future_slot=g->thunk_page+ThunkSlot*(view->imports.size()+1);
 if(host_entry(result.future_slot)) return {};
 prechild_history.store(true,std::memory_order_release);
 // CompileBlock takes its own shared Context lock; the quiescent owner holds no exclusive Context lock here.
 g->ctx->CompileRIPCount(g->thread,result.future_slot,1);
 result.refused_host=host_entry(result.future_slot); result.after_refused=g->exec_query_refused.load(std::memory_order_acquire);
 if(!result.refused_host || !result.after_refused) return result;
 g->ctx->CompileRIPCount(g->thread,result.future_slot,1);
 result.cached_host=host_entry(result.future_slot); result.after_cached=g->exec_query_refused.load(std::memory_order_acquire);
 if(result.cached_host!=result.refused_host || !result.after_cached) return result;
 g->ctx->CompileRIPCount(g->thread,valid_address,1);
 result.valid_host=host_entry(valid_address); result.after_valid=g->exec_query_refused.load(std::memory_order_acquire);
 return result;
}
void ResetAgcSubmitObservationForTest() { agc_submit_observed.store(false,std::memory_order_release); agc_submit_test={}; }
AgcSubmitObservationForTest AgcSubmitObservationForTestRead() { return agc_submit_test; }
StopPolicy ExchangeAgcSubmitPolicyForTest(StopPolicy policy) { const auto previous=g->policy; g->policy=policy; return previous; }
#endif

void SetStopPolicy(StopPolicy policy) {
	g->policy = policy;
}

void SetResultPolicy(ResultPolicy policy) {
	g->result_policy = policy;
}

void SetFsBase(uint64_t fs_base) {
	auto& s     = g->thread->CurrentFrame->State;
	s.fs_cached = fs_base;
	s.gs_cached = 0;
}

// Runs guest code at `rip` with SysV registers. Outside guest execution it starts on `stack_top`; while the guest is
// inside an HLE call (callback, module init from HLE) it nests below the current guest stack and restores the
// interrupted guest state, including the dispatcher's host return-stack slot, before returning to the HLE function.
RunResult Run(uint64_t rip, const uint64_t (&gp_args)[6], const uint64_t (&xmm_args)[8][2], uint64_t stack_top, const char* label, const char* return_stack_refusal) {
	RunResult  result;
 if(prechild_load_active) { result.reason="PRECHILD_REENTRY"; return result; }
 prechild_history.store(true,std::memory_order_release);
#if defined(KYTY_FEX_GUEST)
 if(g->exit_requested) { result.thread_exit=true; result.rax=g->exit_result; return result; }
#endif
#if defined(KYTY_FEX_GUEST)
 (void)PthreadGuestSelf();
#endif
#if defined(KYTY_FEX_GUEST)
 // The principal publishes its own token, registered just above, before any guest code, HLE call or creation can
 // read it (InitializeThreadContext ran before the registration and stored 0). Written once, before any child exists.
 if(!g->child && first_principal_token==0) first_principal_token=PthreadCurrentToken();
#endif
#if defined(KYTY_FEX_GUEST)
 { RendezvousSignalMask mask; if(rendezvous_current && !rendezvous_current->token) rendezvous_current->token=PthreadCurrentToken(); }
 RendezvousRun rendezvous_run;
 // A callback that crossed E revokes the outer wait permanently; its RAII owner still reacquires E.
 if(g->rendezvous_guest) {
  auto& p=*g->rendezvous_guest;
  p.released_hle_name=nullptr;
  p.wait_release_hle.store(0,std::memory_order_release); p.native_wait_release=false;
  p.sema_release_hle.store(0,std::memory_order_release); p.sema_release_token=0; p.sema_release_ticket=0;
 }
#endif
 if(!SealStateTables(*g)) { result.reason="STATE_TABLE_VIEW_PUBLICATION_FAILED"; RequestStop(result.reason); return result; }
 auto*      frame  = g->thread->CurrentFrame;
	auto&      s      = frame->State;
	const bool nested = g->running;
	FEXCore::Core::CPUState saved;
 std::array<unsigned char,sizeof(frame->SynchronousFaultData)> saved_fault;
	uint64_t                saved_returning  = 0;
	uint64_t                saved_in_syscall = 0;
	std::string             saved_stop;
	const Import*           saved_import = g_current_import.load();
	uint64_t                base         = stack_top;
	uint64_t                callret      = reinterpret_cast<uint64_t>(g->thread->CallRetStackBase) + CallRetSize / 4;
	if (nested) {
		std::memcpy(&saved, &s, sizeof(saved));
  std::memcpy(saved_fault.data(),&frame->SynchronousFaultData,saved_fault.size());
		saved_returning  = frame->ReturningStackLocation;
		saved_in_syscall = frame->InSyscallInfo;
		saved_stop       = g->stop_reason;
		base             = s.gregs[REG_RSP] - 256; // below the interrupted frame and its 128-byte red zone
#if defined(KYTY_FEX_GUEST)
  if(AvPlayerCallback()) base-=av_player_probe->scratch_size;
#endif
		callret         = s.callret_sp - 0x100;
	}
	uint64_t stack_host = 0;
	const auto callret_begin = reinterpret_cast<uint64_t>(g->thread->CallRetStackBase);
	if (g->call_depth >= 32 || base < 0x1000 || !MemoryInterval(base - 0x1000, 0x1000, true, &stack_host, Common::GuestMemory::FexDomain()) || callret < callret_begin + 0x100 || callret > callret_begin + CallRetSize - 0x100) {
		result.reason = "GUEST_CALLBACK_STACK_OR_DEPTH_REFUSED";
		RequestStop(result.reason);
		return result;
	}
 bool restore_saved_stop=false;
 const auto restore_frame=[&]() noexcept {
  if(nested) {
   const auto live_l1_ptr=s.L1Pointer;
   const auto live_l1_mask=s.L1Mask;
   std::memcpy(&s,&saved,sizeof(saved));
   s.L1Pointer=live_l1_ptr;
   s.L1Mask=live_l1_mask;
   std::memcpy(&frame->SynchronousFaultData,saved_fault.data(),saved_fault.size());
   frame->ReturningStackLocation=saved_returning;
   frame->InSyscallInfo=saved_in_syscall;
   if(restore_saved_stop || g->stop_reason.empty()) g->stop_reason.swap(saved_stop); // an unwind without a new stop keeps the outer one
   g_current_import.store(saved_import);
  } else {
   g->running=false;
  }
  --g->call_depth;
 };
 struct RestoreRunFrame {
  const decltype(restore_frame)& restore;
  ~RestoreRunFrame() { restore(); }
 };
	++g->call_depth;
 const RestoreRunFrame run_frame{restore_frame};
	if (nested) {
		frame->InSyscallInfo = 0;
	}
	std::memset(s.gregs, 0, sizeof(s.gregs));
	const std::array<uint32_t, 6> gp = {REG_RDI, REG_RSI, REG_RDX, REG_RCX, REG_R8, REG_R9};
	for (size_t i = 0; i < gp.size(); i++) {
		s.gregs[gp[i]] = gp_args[i];
	}
	for (size_t i = 0; i < 8; i++) {
		s.xmm.sse.data[i][0] = xmm_args[i][0];
		s.xmm.sse.data[i][1] = xmm_args[i][1];
	}
	// SysV entry state: RSP % 16 == 8 after the return address push.
	const uint64_t rsp = (base & ~uint64_t {15}) - 8;
	std::memcpy(Common::GuestMemory::Pointer<void>(rsp, sizeof(uint64_t)), &g->done, sizeof(uint64_t));
	s.gregs[REG_RSP] = rsp;
	s.rip            = rip;
	s.callret_sp     = callret;
	g->stop_reason.clear();
	g_current_import.store(nullptr);
	g->running = true;
	if (g->deferred_mutant == 6 && g_deferred_order.load()!=0) *reinterpret_cast<volatile uint64_t*>(0x1234)=1; // Synthetic host fault inside a nested guest callback call, before JIT entry.
	const auto execution_begin = std::chrono::steady_clock::now();
#if defined(KYTY_FEX_GUEST)
  struct JitActiveHleClearScope {
   RendezvousParticipant* p=rendezvous_current;
   const char* saved_name=nullptr;
   uint64_t saved_seq=0;
   JitActiveHleClearScope() {
    if(p) {
     saved_name=p->active_hle_name.exchange(nullptr,std::memory_order_acq_rel);
     saved_seq=p->active_hle_seq.exchange(0,std::memory_order_relaxed);
    }
   }
   ~JitActiveHleClearScope() {
    if(p) {
     p->active_hle_seq.store(saved_seq,std::memory_order_relaxed);
     p->active_hle_name.store(saved_name,std::memory_order_release);
    }
   }
  } jit_active_hle_clear_scope;
#endif
 {
#if defined(KYTY_FEX_GUEST)
  struct ResumeRunEpoch {
   RendezvousRun& run;
   explicit ResumeRunEpoch(RendezvousRun& run) : run(run) { run.EnterGuest(); }
   ~ResumeRunEpoch() { run.Returned(); }
  } resume_epoch{rendezvous_run};
  EpochPoint(12,PthreadCurrentToken(),0);
#endif
  GuestFpcrScope guest_fpcr(s.mxcsr);
  g->ctx->ExecuteThread(g->thread);
 }
#if defined(KYTY_FEX_GUEST)
 EpochPoint(9,PthreadCurrentToken(),0);
#endif
	const auto execution_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - execution_begin).count();
	Trace("EXECUTE_WALL label=%s seconds=%.9f includes=JIT,HLE,trace excludes=ELF-loading", label, execution_seconds);
#if defined(KYTY_FEX_GUEST)
 if(!nested && std::strcmp(label,"main entry")==0 && g->stop_reason.empty() && s.rip==g->done) { if(const auto refusal=PthreadTlsExitRefusal(); refusal!=nullptr) RequestStop(refusal); }
#endif
#if defined(KYTY_FEX_GUEST)
 if(!nested && std::strcmp(label,"main entry")==0 && g->atexit_count!=0 && g->stop_reason.empty() && s.rip==g->done) RequestStop("ATEXIT_EXECUTION_CLOSED");
#endif
	result.rip = s.rip;
	result.rax = s.gregs[REG_RAX];
	std::memcpy(result.xmm0, s.xmm.sse.data[0], sizeof(result.xmm0));
#if defined(KYTY_FEX_GUEST)
 if(g->exit_requested) { result.thread_exit=true; result.rax=g->exit_result; }
 else
#endif
	if (!g->stop_reason.empty()) {
		result.reason = g->stop_reason;
	} else if (result.rip == g->done && frame->SynchronousFaultData.TrapNo == X86_TRAPNO_GP) {
		// A nonlocal exit can reach a different invocation's copy of the same return trap.
		if (return_stack_refusal && s.gregs[REG_RSP] != rsp + sizeof(uint64_t)) result.reason = return_stack_refusal;
		else result.returned = true;
	} else {
		char text[160];
		snprintf(text, sizeof(text), "guest exit at rip without handler: signal=%u trap=%u",
		         static_cast<unsigned>(frame->SynchronousFaultData.Signal), static_cast<unsigned>(frame->SynchronousFaultData.TrapNo));
		result.reason = text;
	}
 restore_saved_stop=result.returned;
#if defined(KYTY_FEX_GUEST)
 restore_saved_stop=restore_saved_stop || result.thread_exit;
#endif
	return result;
}

RunResult Call(uint64_t rip, std::initializer_list<uint64_t> args, uint64_t stack_top, const char* label) {
	RequireEngine("Call");
	uint64_t gp[6] {};
	uint64_t xmm[8][2] {};
	if (args.size() > 6) {
		RunResult result;
		result.reason = "more than six integer arguments";
		return result;
	}
	std::copy(args.begin(), args.end(), gp);
	return Run(rip, gp, xmm, stack_top, label);
}

#if defined(KYTY_IME_KEYBOARD_BRIDGE)
namespace {
[[noreturn]] void KeyboardFatal(const char* reason) noexcept {
 SafeLine().Str("STOP IME_KEYBOARD_FATAL reason=").Str(reason).Str(" resume=0 pins_retained=1").Emit(2);
 std::_Exit(77);
}
KeyboardRegistration::~KeyboardRegistration() noexcept {
 if(retention.ticket) {
  if(const char* error=ReleaseDeferredCallback(retention)) KeyboardFatal(error);
  SafeLine().Str("IME_KEYBOARD_RELEASE ticket=").Hex(retention.ticket).Emit(2);
 }
}
bool KeyboardOwner(const std::shared_ptr<KeyboardRegistration>& registration={}) {
 if(!IsGuestContext() || g!=principal_guest || g->child || !g->thread || !g->thread->CurrentFrame || !epoch_depth_guest || epoch_released_guest || epoch_exclusive_guest || g->active_fiber_guest || Libs::Fiber::HasActiveContext() || g->exit_requested || !g->stop_reason.empty()) return false;
 const auto& p=g->rendezvous_guest;
 if(!p || p.get()!=rendezvous_current || !p->available.load(std::memory_order_acquire) || !p->incarnation || p->token!=first_principal_token || p->token!=PthreadCurrentToken() || p->context!=g->ctx.get() || p->thread!=g->thread || !pthread_equal(p->native,g->guest_thread)) return false;
 return !registration || (registration->owner==g && registration->participant==p && registration->token==p->token && registration->incarnation==p->incarnation && registration->fs==g->thread->CurrentFrame->State.fs_cached);
}
void KYTY_SYSV_ABI KeyboardShim(void* arg,const Libs::Ime::Event* event) noexcept {
 try {
  if(!g || !g->ime_dispatch) KeyboardFatal("IME_UPDATE_DISPATCH_ABSENT");
  auto& frame=*g->ime_dispatch;
  if(frame.error) return;
  if(!frame.registration || arg!=frame.registration.get() || !KeyboardOwner(frame.registration)) { frame.error="IME_UPDATE_SESSION_CHANGED"; RequestStop(frame.error); return; }
  frame.callback_started=true;
  if(const char* error=ImeKeyboardCallback(frame.registration->handler,frame.registration->arg,event)) { frame.error=error; RequestStop(error); }
 } catch(...) { KeyboardFatal("IME_UPDATE_CALLBACK_EXCEPTION"); }
}
const char* KeyboardCall(const Import& import,SysvCall& call) {
 static_assert(sizeof(Libs::Ime::KeyboardParam)==32 && alignof(Libs::Ime::KeyboardParam)==8 && offsetof(Libs::Ime::KeyboardParam,arg)==8 && offsetof(Libs::Ime::KeyboardParam,handler)==16 && offsetof(Libs::Ime::KeyboardParam,reserved2)==24);
 static_assert(sizeof(Libs::Ime::Event)==72 && offsetof(Libs::Ime::Event,param)==8 && sizeof(Libs::Ime::KeyboardResourceIdArray)==24);
 if(!KeyboardOwner()) return "IME_KEYBOARD_OWNER_REFUSED";
 const bool open=import.dbg_name=="ImeKeyboardOpen",update=import.dbg_name=="ImeUpdate";
 const char* nid=open ? "eaFXjfJv3xs[Ime_v1][Ime_v1.1][Func]" : update ? "-4GCfYdNF1s[Ime_v1][Ime_v1.1][Func]" : "PMVehSlfZ94[Ime_v1][Ime_v1.1][Func]";
 if(import.name!=nid || !import.adapter || !import.host_function) return "IME_KEYBOARD_BINDING_REFUSED";
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 bool entered=false;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  entered=true;
  HleAdapterCall(import,&native);
  call.rax=native.rax; call.unsupported=native.unsupported;
 };
 if(open) {
  Libs::Ime::KeyboardParam param{};
  std::array<uint64_t,4> words{};
  uint64_t handler=0,arg=0; bool snapshot=false;
  if(call.gp[1] && int32_t(call.gp[0])!=-1) {
   uint64_t host=0; mach_vm_size_t got=0;
   {
    std::lock_guard registry(child_registry_mutex);
    Libs::LibKernel::Memory::FiberMemoryGuard memory;
    if(!HlePointer(call.gp[1],sizeof(param),false,&host) || GuestMachRead(host,sizeof(param),reinterpret_cast<mach_vm_address_t>(&param),&got)!=KERN_SUCCESS || got!=sizeof(param)) return "IME_KEYBOARD_PARAM_MEMORY";
   }
   std::memcpy(words.data(),&param,sizeof(param));
   std::memcpy(&arg,&param.arg,8); std::memcpy(&handler,&param.handler,8); snapshot=true;
  }
  param.arg=nullptr; param.handler=handler ? KeyboardShim : nullptr;
  native.gp[1]=call.gp[1] ? reinterpret_cast<uint64_t>(&param) : 0;
  const bool reserved=std::any_of(std::begin(param.reserved1),std::end(param.reserved1),[](int8_t x) { return x!=0; }) || std::any_of(std::begin(param.reserved2),std::end(param.reserved2),[](int8_t x) { return x!=0; });
  std::shared_ptr<KeyboardRegistration> registration;
  if(snapshot && handler && !(param.option&~uint32_t(0x3f)) && !reserved && !g->ime_keyboard) {
   uint64_t host=0;
   const auto* range=FindRange(handler);
   if(!range || !range->live || handler==g->done || handler==g->error_trap || (handler>=g->thunk_page && handler-g->thunk_page<ThunkPageSize) || !HlePointer(handler,1,false,&host)) return "IME_KEYBOARD_CALLBACK_CODE";
   try { registration=std::make_shared<KeyboardRegistration>(); } catch(const std::bad_alloc&) { return "IME_KEYBOARD_REGISTRATION_ALLOC"; }
   registration->owner=g; registration->participant=g->rendezvous_guest; registration->token=PthreadCurrentToken(); registration->incarnation=registration->participant->incarnation; registration->fs=g->thread->CurrentFrame->State.fs_cached; registration->handler=handler; registration->arg=arg; registration->user=int32_t(call.gp[0]);
   if(const char* error=AcquireDeferredModule(handler,&registration->retention)) return error;
   CommitDeferredCallback(registration->retention);
   param.arg=registration.get();
  }
  try { invoke(); } catch(const std::bad_alloc&) { return "IME_KEYBOARD_OPEN_ALLOC"; } catch(...) { KeyboardFatal("IME_KEYBOARD_OPEN_EXCEPTION"); }
  if(native.unsupported) KeyboardFatal("IME_KEYBOARD_OPEN_ADAPTER");
  if(int32_t(native.rax)==0) {
   if(!registration || g->ime_keyboard) KeyboardFatal("IME_KEYBOARD_OPEN_RETENTION");
   g->ime_keyboard=registration;
  }
  return nullptr;
 }
 if(update) {
  KeyboardDispatch frame{g->ime_keyboard};
  struct Restore { State* state; KeyboardDispatch* previous; ~Restore() { state->ime_dispatch=previous; } } restore{g,g->ime_dispatch};
  g->ime_dispatch=&frame;
  const bool match=frame.registration && call.gp[0]==frame.registration->handler;
  native.gp[0]=match ? reinterpret_cast<uint64_t>(&KeyboardShim) : 0;
  if(match) {
   if(!KeyboardOwner(frame.registration) || !ValidateLoaderDeferredTicket(frame.registration->handler,frame.registration->retention,true)) return "IME_UPDATE_RETENTION";
   if(const char* error=ImeKeyboardCallback(frame.registration->handler,frame.registration->arg,nullptr)) return error;
  }
  try { invoke(); } catch(const std::bad_alloc&) { if(frame.callback_started) KeyboardFatal("IME_UPDATE_RUN_EXCEPTION"); return "IME_UPDATE_BATCH_ALLOC"; } catch(...) { KeyboardFatal("IME_UPDATE_NATIVE_EXCEPTION"); }
  return frame.error;
 }
 try { invoke(); } catch(...) { KeyboardFatal("IME_KEYBOARD_CLOSE_EXCEPTION"); }
 if(native.unsupported) KeyboardFatal("IME_KEYBOARD_CLOSE_ADAPTER");
 if(int32_t(native.rax)==0) g->ime_keyboard.reset();
 return nullptr;
}
void KeyboardFinish() {
 const auto registration=g->ime_keyboard;
 if(!registration) return;
 const auto& p=g->rendezvous_guest;
 if(g!=principal_guest || g->child || g->running || g->call_depth || g->ime_dispatch || !g->thread || !g->thread->CurrentFrame || registration->owner!=g || registration->participant!=p || !p || registration->token!=p->token || registration->incarnation!=p->incarnation || registration->fs!=g->thread->CurrentFrame->State.fs_cached || !pthread_equal(pthread_self(),g->guest_thread)) return;
 int result=0;
 try { result=Libs::Ime::ImeKeyboardClose(registration->user); } catch(...) { KeyboardFatal("IME_KEYBOARD_FINISH_EXCEPTION"); }
 if(result==0) g->ime_keyboard.reset();
}
} // namespace
#endif


void RequestStop(const std::string& reason) {
#if defined(KYTY_FEX_GUEST)
 FirstStopGuest(reason);
#endif
 if (g && g->stop_reason.empty()) g->stop_reason=reason; Trace("STOP %s",reason.c_str()); }
#if defined(KYTY_FEX_GUEST)
#include "guestDeferred.inc.h"
#else
const char* RetainDeferredCallback(uint64_t callback, DeferredContext* context) {
 uint64_t host = 0;
 uint64_t ordinal=0;
 const auto* range = FindRange(callback,&ordinal);
 if (!g->running || !pthread_equal(pthread_self(), g->guest_thread)) return "CXA_GUEST_CONTEXT_REFUSED";
 if (callback == 0 || range == nullptr || !range->live || !HlePointer(callback, 1, false, &host)) return "CXA_CALLBACK_CODE_REFUSED";
 context->code = ordinal;
 context->fs = g->thread->CurrentFrame->State.fs_cached;
 ++g->deferred_pending;
#if defined(KYTY_FEX_GUEST)
 deferred_tls_owner.store(Common::Thread::GetThreadIdUnique());
 ++process_deferred_pending;
#endif
 return nullptr;
}
bool InvokeDeferredCallback(uint64_t callback, uint64_t object, const DeferredContext& context, uint64_t order) {
 ++g->deferred_attempted;
 uint64_t host = 0;
 uint64_t ordinal=0;
 const auto* range = FindRange(callback,&ordinal);
 if (!g->running || !pthread_equal(pthread_self(), g->guest_thread) || context.fs != g->thread->CurrentFrame->State.fs_cached) { RequestStop("CXA_GUEST_TLS_CONTEXT_REFUSED"); return false; }
 if (range == nullptr || !range->live || context.code != ordinal || !HlePointer(callback, 1, false, &host)) { RequestStop("CXA_CALLBACK_OWNER_INVALIDATED"); return false; }
 const auto target = g->deferred_mutant == 1 ? callback + Common::GuestMemory::Bias : callback;
 if (FindRange(target) != range || !HlePointer(target, 1, false, &host)) { RequestStop("CXA_CALLBACK_TARGET_CHANGED"); return false; }
 const auto saved_order = g_deferred_order.exchange(order);
 const auto saved_address = g_deferred_address.exchange(callback);
 const auto saved_object = g_deferred_object.exchange(object);
 const auto result = Call(target, {g->deferred_mutant == 2 ? object + Common::GuestMemory::Bias : object}, 0, "cxa deferred callback");
 g_deferred_order.store(saved_order); g_deferred_address.store(saved_address); g_deferred_object.store(saved_object);
#if defined(KYTY_FEX_GUEST)
 if(result.thread_exit) return false;
#endif
 if (!result.returned) { RequestStop("CXA_CALLBACK_FAULT: " + result.reason); return false; }
 ++g->deferred_completed;
 return true;
}
void ReleaseDeferredCallback() {
 if(g->deferred_pending==0) return;
 --g->deferred_pending;
#if defined(KYTY_FEX_GUEST)
 --process_deferred_pending;
#endif
}
bool IsGuestContext() { return IsInitialized() && g->running && pthread_equal(pthread_self(), g->guest_thread); }
bool HasDeferredCallbacks() {
#if defined(KYTY_FEX_GUEST)
 return process_deferred_pending.load()!=0;
#else
 return IsInitialized() && g->deferred_pending!=0;
#endif
}
#if defined(KYTY_FEX_GUEST)
bool DeferredTlsPinned(int thread_id) { return process_deferred_pending.load()!=0 && deferred_tls_owner.load()==thread_id; }
#endif
void InvalidateGuestCodeForTest(uint64_t address) { for (auto& range : g->ranges) if (address >= range.base && address - range.base < range.size) range.live = false; }
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
bool GuestCodeOrThunkForTest(uint64_t address,uint64_t size) { return IsGuestCodeOrThunk(address,size); }
#endif
void ReplaceImportSignatureForTest(uint64_t thunk, const HleSignature* signature) { auto& import = g->imports.at((thunk - g->thunk_page) / ThunkSlot - 1); import.signature = signature; import.admitted_guest = false; import.id_resolved = false; }
void DeferredMutationForTest(unsigned mode) { g->deferred_mutant = mode; }
unsigned DeferredMutation() { return g->deferred_mutant; }

uint64_t Callbacks() {
	return g_callbacks.load();
}

// Called by FexCallbackTrampoline with x0..x7 then q0..q7 saved in `regs`; results go back to regs[0] (x0) and regs[8..9] (q0).
extern "C" void FexCallbackBridge(uint64_t* regs, uint64_t target) {
	g_callbacks.fetch_add(1);
	uint64_t gp[6];
	uint64_t xmm[8][2];
	std::memcpy(gp, regs, sizeof(gp));
	std::memcpy(xmm, regs + 8, sizeof(xmm));
	const auto result = Run(target, gp, xmm, 0, "callback");
#if defined(KYTY_FEX_GUEST)
 if(result.thread_exit) return;
#endif
	if (!result.returned) {
		Finish(result);
	}
	regs[0] = result.rax;
	regs[8] = result.xmm0[0];
	regs[9] = result.xmm0[1];
}

// Entered (instead of the guest address) with the AAPCS64 arguments live and x16 = guest target, x30 = HLE return.
extern "C" __attribute__((naked)) void FexCallbackTrampoline() {
	asm volatile("stp x29, x30, [sp, #-16]!\n"
	             "mov x29, sp\n"
	             "sub sp, sp, #192\n"
	             "stp x0, x1, [sp, #0]\n"
	             "stp x2, x3, [sp, #16]\n"
	             "stp x4, x5, [sp, #32]\n"
	             "stp x6, x7, [sp, #48]\n"
	             "stp q0, q1, [sp, #64]\n"
	             "stp q2, q3, [sp, #96]\n"
	             "stp q4, q5, [sp, #128]\n"
	             "stp q6, q7, [sp, #160]\n"
	             "mov x0, sp\n"
	             "mov x1, x16\n"
	             "bl _FexCallbackBridge\n"
	             "ldr x0, [sp, #0]\n"
	             "ldr q0, [sp, #64]\n"
	             "add sp, sp, #192\n"
	             "ldp x29, x30, [sp], #16\n"
	             "ret\n");
}

void PrintSummary(const char* why) {
	if (g == nullptr) {
		return;
	}
 const auto* tables=ReadStateTables();
 if(!tables) return;
	Trace("SUMMARY why=%s hle_calls=%llu completed_hle_calls=%llu distinct_imports_called=%zu thunks=%zu translations=%llu unaligned_fixups=%llu "
	      "host_to_guest_callbacks=%llu",
	      why, static_cast<unsigned long long>(g->hle_calls), static_cast<unsigned long long>(g->completed_hle_calls), g->first_calls.size(), tables->imports.size(),
	      static_cast<unsigned long long>(g->translations), static_cast<unsigned long long>(g_unaligned.load()),
	      static_cast<unsigned long long>(g_callbacks.load()));
#if defined(KYTY_FEX_GUEST)
	{
	 uint64_t pending = 0;
	 const auto snapshot = DeferredSummary(&pending); // summary prefix kept exactly; retention-ticket fields only as a suffix, same L2 snapshot
	 Trace("CXA_SUMMARY pending=%llu attempted=%llu completed=%llu %s", (unsigned long long)pending, (unsigned long long)g->deferred_attempted, (unsigned long long)g->deferred_completed, snapshot.c_str());
	}
#else
	Trace("CXA_SUMMARY pending=%llu attempted=%llu completed=%llu", (unsigned long long)g->deferred_pending, (unsigned long long)g->deferred_attempted, (unsigned long long)g->deferred_completed);
#endif
	for (const auto* item: tables->ranges) {
  const auto& range=*item;
		Trace("SUMMARY module=%s translations=%llu first_block=%s", range.module.c_str(),
		      static_cast<unsigned long long>(range.translations), range.translations != 0 ? WhereInView(tables,range.first_block).c_str() : "-");
	}
	size_t order = 0;
	for (auto index: g->first_calls) {
  if(index>=tables->imports.size()) { Trace("SUMMARY unpublished_import_index=%zu",index); continue; }
		const auto& import = *tables->imports[index];
		Trace("FIRST_CALL %zu nid=%s fn=%s calls=%llu", ++order, import.name.c_str(), import.dbg_name.c_str(),
		      static_cast<unsigned long long>(import.calls));
	}
}

void Finish(const RunResult& result) {
 if(prechild_load_active) { Trace("EXIT76 site=finish_prechild"); _exit(76); }
#if defined(KYTY_FEX_GUEST)
 if(!result.returned) FirstStopGuest(result.reason);
 if(finish_owner.exchange(true,std::memory_order_acq_rel)) { while(true) std::this_thread::yield(); }
 ContextWitness();
#endif
#if defined(KYTY_FEX_GUEST)
 if(write_poisoned.load()) { Trace("SINK_POISONED_EXIT reason=%s flush_retry=0",result.reason.c_str()); _exit(10); }
#endif
#if defined(KYTY_FEX_GUEST)
 if(live_children.load()==0) { if(const auto error=ShutdownSemaphores()) Trace("TEARDOWN_REFUSED %s",error); }
#endif
	Trace("STOPPED reason=%s rip=%s", result.reason.c_str(), Where(result.rip).c_str());
	PrintSummary(result.returned ? "returned" : "stopped");
#if defined(KYTY_FEX_GUEST)
 if(g->agc_defaults_mapping || g->agc_internal_defaults_mapping) {
#if defined(KYTY_FEX_GUEST)
  if(g->child || g->running || g->call_depth || live_children.load()!=0 || !fibers_guest.empty()) { Trace("AGC_DEFAULTS_CONTEXT phase=teardown"); std::fflush(nullptr); _exit(76); }
  RendezvousExclusive rendezvous;
  if(const char* error=rendezvous.Acquire()) { Trace("AGC_DEFAULTS_TEARDOWN_REFUSED %s",error); std::fflush(nullptr); _exit(76); }
  init_rendezvous=&rendezvous; init_teardown=true;
  if(g->agc_internal_defaults_mapping && g->agc_internal_defaults_mapping==g->agc_defaults_mapping) { Trace("AGC_DEFAULTS_STORAGE phase=teardown alias=1"); std::fflush(nullptr); _exit(76); }
  if(g->agc_defaults_mapping) ReleaseAgcDefaultsPage(g->agc_defaults_mapping,"teardown-public");
  if(g->agc_internal_defaults_mapping) ReleaseAgcDefaultsPage(g->agc_internal_defaults_mapping,"teardown-internal");
  init_teardown=false; init_rendezvous=nullptr;
#else
  Trace("AGC_DEFAULTS_TEARDOWN_PREREQUISITES_DISABLED"); std::fflush(nullptr); _exit(76);
#endif
 }
#endif
#if defined(KYTY_FEX_GUEST)
 if(g->heap_trace_mapping) {
  if(g->child || g->running || g->call_depth || live_children.load()!=0 || live_contexts.load()!=0 || retiring_contexts.load()!=0 || !HeapTraceThreadsClosed() || !fibers_guest.empty()) { Trace("HEAP_TRACE_TEARDOWN_CONTEXT_REFUSED"); (void)!write(STDERR_FILENO,"HEAP_TRACE_TEARDOWN_CONTEXT_REFUSED\n",sizeof("HEAP_TRACE_TEARDOWN_CONTEXT_REFUSED\n")-1); std::fflush(nullptr); _exit(76); }
  RendezvousExclusive rendezvous;
  if(const char* error=rendezvous.Acquire()) { Trace("HEAP_TRACE_TEARDOWN_REFUSED %s",error); std::fflush(nullptr); _exit(76); }
  init_rendezvous=&rendezvous; init_teardown=true;
  State* const owner=g; // The effect may run on the neutral CP lane, which has no guest TLS.
  const uint64_t page=owner->heap_trace_mapping;
  const char* error=InitMemoryEffect(page,0x4000,false,page,false,[&]() -> const char* {
   if(!Libs::LibKernel::Memory::PrivateRuntimePage(page) || !owner->options.free_guest(page,0x4000)) return "HEAP_TRACE_FREE_FAILED";
   owner->heap_trace_mapping=0;
   return nullptr;
  });
  init_teardown=false; init_rendezvous=nullptr;
  if(error) { Trace("HEAP_TRACE_TEARDOWN_REFUSED %s",error); std::fflush(nullptr); _exit(76); }
 }
#endif
#if defined(KYTY_IME_KEYBOARD_BRIDGE)
 KeyboardFinish();
#endif
	if (g->options.on_finish != nullptr) {
		g->options.on_finish();
	}

	std::fflush(nullptr);
	_exit(result.returned ? 0 : 10);
}

#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
bool KernelSemaStateForTest(uint64_t token,KernelSemaState* state) {
 const auto s=FindSema(token); if(!s || !state) return false;
 std::lock_guard lock(s->mutex); *state={s->count,s->maximum,s->initial,s->attr,s->inside,s->queue.size(),s->deleted}; return true;
}
size_t KernelSemaLiveForTest() { return LiveSemas(); }
size_t KernelSemaCapacityForTest() { return kSemaCapacity; }
void KernelSemaHook(void (*hook)(unsigned point,uint64_t token,uint64_t ticket)) { sema_hook=hook; }
// Test-only: wake every waiter of the object without any state change (spurious wakeup), and drop an object that the
// product refuses to delete (attr other than FIFO) so that the registry returns to its baseline.
bool KernelSemaNotifyForTest(uint64_t token) { const auto s=FindSema(token); if(!s) return false; s->cv.notify_all(); return true; }
bool KernelSemaDropForTest(uint64_t token) { return RemoveSema(token); }
// Test-only views of the event flag records: published state, live count, and a drop that returns the registry to its
// baseline (no product Delete is qualified).
bool KernelEventFlagStateForTest(uint64_t token,KernelEventFlagState* state) {
 std::lock_guard registry(sema_registry_guest);
 const auto it=event_flags.find(token); if(it==event_flags.end() || !it->second->published || !state) return false;
 const auto& f=*it->second; std::lock_guard lock(it->second->mutex);
 *state={f.attr,f.bits,f.name,f.waiters}; return true;
}
size_t KernelEventFlagLiveForTest() { return LiveEventFlags(); }
bool KernelEventFlagDropForTest(uint64_t token) { return RemoveEventFlag(token); }
// Test-only wakeup at a Wait hook without guest dispatch; set 0 is a spurious wakeup. And the process-stop signal seen
// by a waiter, without the Finish that would end the fixture.
bool KernelEventFlagSetForTest(uint64_t token,uint64_t set) {
 const auto f=FindEventFlag(token); if(!f) return false;
 { std::lock_guard lock(f->mutex); if(f->deleted) return false; EventFlagSetLocked(*f,set); }
 f->cv.notify_all(); return true;
}
void KernelEventFlagAbortForTest(bool on) { event_flag_abort.store(on,std::memory_order_release); }
// Test-only: the output copy of a semaphore call on the calling thread, without the halt that ends the whole process
// when a child guest call is refused. The trace line, on that thread, names the refusal and the resource it falls into.
const char* KernelSemaOutputForTest(uint64_t address) {
 uint32_t value=0; const char* range="-";
 const char* error=SemaGuestU32(address,&value,true,&range);
 return error;
}
// Test-only: the product EventFlag Create on the calling thread (a child at its Wait enqueue point, nothing held), without
// the halt that ends the process when a child call is refused. rsp is taken inside the caller's own stack (shortcut: the
// guest rsp of a thread parked in an HLE is not exposed; the real-dispatch success case covers the actual rsp).
const char* KernelEventFlagCreateForTest(uint64_t out,uint64_t name,uint32_t attr,uint64_t pattern,int32_t* result) {
 uint64_t stack=0,size=0; if(!PthreadGuestStack(&stack,&size)) return "TEST_STACK_UNKNOWN";
 Import import; import.name="BpFoboUJoZU[libkernel_v1][libkernel_v1.1][Func]";
 SysvCall call {}; call.gp[0]=out; call.gp[1]=name; call.gp[2]=attr; call.gp[3]=pattern; call.rax=0xdeadbeefu;
 const char* error=KernelCreateSemaCall(import,call,stack+size-0x100,true);
 if(result) *result=int32_t(call.rax);
 return error;
}
#endif
uint64_t HleCalls() {
	return g != nullptr ? g->hle_calls : 0;
}

uint64_t UnalignedFixups() {
	return g_unaligned.load();
}

uint64_t Translations() {
	return g != nullptr ? g->translations : 0;
}

void SetFaultHookForTest(void (*hook)()) {
	g_fault_test_hook = hook;
}
#if defined(KYTY_FEX_TEST_HOOKS)
void AudioOut2QueueLevelNativeForTest(AudioOut2QueueLevelFunctionForTest function) { audio_queue_level_native_for_test=function; }
// Read only: this thread's dispatcher pause stub (spill SRA, SleepThread, hlt #0) for the HLT resume fixture.
bool PauseStubForTest(uint64_t* spill_sra,uint64_t* pause_return,size_t* frame_size) {
 if(g==nullptr || g->signals==nullptr) return false;
 const auto& config=g->signals->GetConfig();
 *spill_sra=config.ThreadPauseHandlerAddressSpillSRA; *pause_return=config.PauseReturnInstruction; *frame_size=sizeof(FEXCore::Core::CpuStateFrame);
 return *spill_sra!=0 && *pause_return>*spill_sra;
}
#if defined(KYTY_FEX_GUEST)
// Arms the watched-store bridge with a fixture service (nullptr disarms); returns the replays done so far.
uint64_t WatchStoreBridgeForTest(bool (*service)(uint64_t)) { watch_store_service=service; return watch_store_replays.load(); }
uint64_t WatchLoadBridgeForTest(bool (*service)(uint64_t),uint64_t live_writer_address) {
 watch_load_service=service;
 watch_live_writer_address=service ? live_writer_address : 0;
 return watch_store_replays.load();
}
// Arms the GPU fault slice with zeroed counters, or disarms it and copies into `stats` (up to `count`): entries, returns,
// served, replays, then for each fault i < GpuFaultSlice::Budget its resolver ns and its signal-to-replay ns.
void GpuFaultSliceForTest(bool on,uint64_t* stats,size_t count) {
 auto& s=gpu_fault_slice_guest;
 if(on) {
  for(auto* counter:{&s.entries,&s.returns,&s.served,&s.replays}) counter->store(0);
  for(uint64_t i=0;i<GpuFaultSlice::Budget;++i) { s.resolver_ns[i].store(0); s.signal_to_replay_ns[i].store(0); }
  s.on.store(true);
  return;
 }
 s.on.store(false);
 size_t n=0;
 const auto put=[&](uint64_t value) { if(n<count) stats[n]=value; ++n; };
 put(s.entries.load()); put(s.returns.load()); put(s.served.load()); put(s.replays.load());
 for(uint64_t i=0;i<GpuFaultSlice::Budget;++i) { put(s.resolver_ns[i].load()); put(s.signal_to_replay_ns[i].load()); }
}
// The HLE interval check HlePointer ends with, without its heap and mirror refusals.
bool HleIntervalForTest(uint64_t address,uint64_t size,bool write,uint64_t* host) { return MemoryInterval(address,size,write,host,true); }
// A guest Mach read as the HLE functions copy (GuestMachRead).
bool MachReadForTest(uint64_t host,uint64_t size,void* out) { mach_vm_size_t got=0; return GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(out),&got)==KERN_SUCCESS && got==size; }
#endif
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
void AudioOut2PhaseHookForTest(void (*hook)(unsigned,unsigned,uint64_t,uint64_t)) { audio_phase_hook=hook; }
unsigned AudioOut2HeldForTest() { return lock_ranks|(memory_depth ? 4u : 0u); }
bool TryExclusiveEpochForTest(void (*held)()) {
 std::unique_lock epoch(vm_epoch,std::try_to_lock);
 if(!epoch.owns_lock()) return false;
 if(held) held();
 return true;
}
#endif

uint64_t DoneAddress() {
	return g->done;
}

#if defined(KYTY_FEX_GUEST)
#include "fex/guestThreads.inc.h"
#endif

#if defined(KYTY_FEX_GUEST)
namespace {
constexpr int kGuestSigUsr1=30;
constexpr uint64_t kGuestSigUsr1Bit=uint64_t{1}<<kGuestSigUsr1;
// Set by the target only: an interruptible wait saw kGuestSigUsr1Bit, so it now needs only E to reach its HLE exit.
constexpr uint64_t kGuestSigUsr1SeenBit=uint64_t{1}<<63;

// PS5 SceKernelUcontext layout: 0x40-byte header preceding FreeBSD amd64 mcontext_t.
// Verified against guest SIGUSR1 handlers: mc_rdi..mc_r15 occupy 0x48..0xb8 and mc_rsp is at 0xf8.
struct GuestExceptionUcontext {
 uint64_t uc_header[8];
 uint64_t mc_onstack;
 uint64_t mc_rdi;
 uint64_t mc_rsi;
 uint64_t mc_rdx;
 uint64_t mc_rcx;
 uint64_t mc_r8;
 uint64_t mc_r9;
 uint64_t mc_rax;
 uint64_t mc_rbx;
 uint64_t mc_rbp;
 uint64_t mc_r10;
 uint64_t mc_r11;
 uint64_t mc_r12;
 uint64_t mc_r13;
 uint64_t mc_r14;
 uint64_t mc_r15;
 uint32_t mc_trapno;
 uint16_t mc_fs;
 uint16_t mc_gs;
 uint64_t mc_addr;
 uint32_t mc_flags;
 uint16_t mc_es;
 uint16_t mc_ds;
 uint64_t mc_err;
 uint64_t mc_rip;
 uint64_t mc_cs;
 uint64_t mc_rflags;
 uint64_t mc_rsp;
 uint64_t mc_ss;
 uint64_t mc_len;
 uint64_t mc_fpformat;
 uint64_t mc_ownedfp;
 uint64_t mc_lbrfrom;
 uint64_t mc_lbrto;
 uint64_t mc_aux1;
 uint64_t mc_aux2;
 uint64_t mc_fpstate[104];
 uint64_t mc_fsbase;
 uint64_t mc_gsbase;
 uint64_t mc_spare[6];
};
static_assert(offsetof(GuestExceptionUcontext,mc_onstack)==0x40);
static_assert(offsetof(GuestExceptionUcontext,mc_rdi)==0x48);
static_assert(offsetof(GuestExceptionUcontext,mc_rax)==0x78);
static_assert(offsetof(GuestExceptionUcontext,mc_r15)==0xb8);
static_assert(offsetof(GuestExceptionUcontext,mc_rip)==0xe0);
static_assert(offsetof(GuestExceptionUcontext,mc_rsp)==0xf8);
static_assert(offsetof(GuestExceptionUcontext,mc_ss)==0x100);
static_assert(sizeof(GuestExceptionUcontext)==0x4c0);

bool ValidateGuestExceptionHandlerLocked(uint64_t handler) {
 uint64_t code_host=0;
 const auto* range=FindRange(handler);
 return handler!=0 && range!=nullptr && range->live && handler!=g->done && handler!=g->error_trap &&
        !(handler>=g->thunk_page && handler-g->thunk_page<ThunkPageSize) &&
        HlePointer(handler,1,false,&code_host);
}

bool GuestExceptionStopping() {
 if(first_stop_state.load(std::memory_order_acquire)!=0) return true;
#if defined(KYTY_FEX_GUEST)
 if(EventFlagStopping()) return true;
#endif
 return !g || g->exit_requested || !g->stop_reason.empty();
}

// Runs the registered guest exception handler on the current thread with E unheld (epoch_depth_guest == 0).
// Returns empty string on normal handler return, or a stop reason on failure/stop/exit. Always leaves E unheld in Parked phase.
std::string InvokeGuestExceptionHandler(int signum,uint64_t handler,uint64_t interrupted_rip) {
 using namespace FEXCore::X86State;
 namespace M=Libs::LibKernel::Memory;
 if(!g || !g->initialized || !g->running || !g->thread || !g->thread->CurrentFrame || interrupted_rip==0) return "KERNEL_RAISE_EXCEPTION_CONTEXT";
 if(g->delivering_exception) return "KERNEL_RAISE_EXCEPTION_REENTRANT";
 auto& s=g->thread->CurrentFrame->State;
 constexpr uint64_t kUctxReserve=(sizeof(GuestExceptionUcontext)+15u)&~uint64_t(15);
 constexpr uint64_t kNestedRunReserve=256u+0x1000u;
 const uint64_t orig_rsp=s.gregs[REG_RSP];
 uint64_t stack_base=0,stack_size=0;
 if(!PthreadGuestStack(&stack_base,&stack_size) || !Common::GuestMemory::Valid(stack_base,stack_size) ||
    orig_rsp<stack_base || stack_size<sizeof(uint64_t) || orig_rsp-stack_base>stack_size-sizeof(uint64_t) ||
    orig_rsp-stack_base<256u+kUctxReserve) {
  return "KERNEL_RAISE_EXCEPTION_STACK";
 }
 const uint64_t uctx_guest=(orig_rsp-256u-kUctxReserve)&~uint64_t(63);
 if(uctx_guest<stack_base || uctx_guest-stack_base<kNestedRunReserve) return "KERNEL_RAISE_EXCEPTION_STACK";
 const uint64_t nested_low=uctx_guest-kNestedRunReserve;
 const uint64_t frame_span=orig_rsp-nested_low;
 const auto callret_begin=reinterpret_cast<uint64_t>(g->thread->CallRetStackBase);
 if(g->call_depth>=32 || s.callret_sp<0x100u || s.callret_sp-0x100u<callret_begin+0x100u ||
    s.callret_sp-0x100u>callret_begin+CallRetSize-0x100u) {
  return "KERNEL_RAISE_EXCEPTION_STACK";
 }
 std::array<uint64_t,4> saved_wait_handles{};
 {
  EpochSection section("exception_prepare",PthreadCurrentToken(),0);
  struct ParkOnExit { ~ParkOnExit() { RendezvousPhaseSet(RendezvousPhase::Parked); } } park;
  if(!ValidateGuestExceptionHandlerLocked(handler)) return "KERNEL_RAISE_EXCEPTION_HANDLER_CODE";
  GuestExceptionUcontext uctx{};
  uctx.mc_rdi=s.gregs[REG_RDI];
  uctx.mc_rsi=s.gregs[REG_RSI];
  uctx.mc_rdx=s.gregs[REG_RDX];
  uctx.mc_rcx=s.gregs[REG_RCX];
  uctx.mc_r8=s.gregs[REG_R8];
  uctx.mc_r9=s.gregs[REG_R9];
  uctx.mc_rax=s.gregs[REG_RAX];
  uctx.mc_rbx=s.gregs[REG_RBX];
  uctx.mc_rbp=s.gregs[REG_RBP];
  uctx.mc_r10=s.gregs[REG_R10];
  uctx.mc_r11=s.gregs[REG_R11];
  uctx.mc_r12=s.gregs[REG_R12];
  uctx.mc_r13=s.gregs[REG_R13];
  uctx.mc_r14=s.gregs[REG_R14];
  uctx.mc_r15=s.gregs[REG_R15];
  uctx.mc_rip=interrupted_rip;
  uctx.mc_cs=s.cs_idx;
  uctx.mc_rflags=g->ctx->ReconstructCompactedEFLAGS(g->thread,false,nullptr,0);
  uctx.mc_rsp=orig_rsp;
  uctx.mc_ss=s.ss_idx;
  uctx.mc_len=sizeof(GuestExceptionUcontext)-offsetof(GuestExceptionUcontext,mc_onstack);
  uctx.mc_fsbase=s.fs_cached;
  uctx.mc_gsbase=s.gs_cached;
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
  saved_wait_handles=g->wait_handles;
  uint64_t frame_host=0,uctx_host=0;
  const char* code_branch=nullptr;
  if(!MemoryInterval(nested_low,frame_span,true,&frame_host,Common::GuestMemory::FexDomain()) ||
     ActiveCodeGuest(nested_low,frame_span,&code_branch) ||
     !M::CpuDestination(nested_low,frame_host,frame_span) ||
     !MemoryInterval(uctx_guest,sizeof(uctx),true,&uctx_host,Common::GuestMemory::FexDomain()) ||
     GuestMachWrite(uctx_host,reinterpret_cast<vm_offset_t>(&uctx),sizeof(uctx))!=KERN_SUCCESS) {
   return "KERNEL_RAISE_EXCEPTION_UCONTEXT_STACK";
  }
 }
 struct DeliveryGuard {
  State* state;
  FEXCore::Core::CPUState& cpu;
  uint64_t orig_rsp;
  uint64_t saved_hle;
  const char* saved_name;
  ~DeliveryGuard() {
   cpu.gregs[FEXCore::X86State::REG_RSP]=orig_rsp;
   state->delivering_exception=false;
   call_hle_guest=saved_hle;
   call_name=saved_name;
  }
 } guard{g,s,orig_rsp,call_hle_guest,call_name};
 g->delivering_exception=true;
 s.gregs[REG_RSP]=uctx_guest;
 Trace("GUEST_EXCEPTION_DELIVER tid=%llx signum=%d handler=%s uctx=%llx mc_rip=%llx mc_rsp=%llx",
       (unsigned long long)PthreadCurrentToken(),signum,Where(handler).c_str(),
       (unsigned long long)uctx_guest,(unsigned long long)interrupted_rip,(unsigned long long)orig_rsp);
 uint64_t gp[6]={static_cast<uint64_t>(signum),uctx_guest,0,0,0,0};
 uint64_t xmm[8][2]{};
 const auto result=Run(handler,gp,xmm,0,"guest exception handler","KERNEL_RAISE_EXCEPTION_RETURN_STACK");
 if(g->wait_handles!=saved_wait_handles) {
  EpochSection section("exception_restore_wait",PthreadCurrentToken(),0);
  struct ParkOnExit { ~ParkOnExit() { RendezvousPhaseSet(RendezvousPhase::Parked); } } park;
  std::lock_guard registry(child_registry_mutex);
  g->wait_handles=saved_wait_handles;
 }
 if(result.thread_exit) { g->exit_requested=false; return "KERNEL_RAISE_EXCEPTION_HANDLER_EXIT"; }
 if(!result.returned) return !result.reason.empty() ? result.reason : "KERNEL_RAISE_EXCEPTION_HANDLER_FAILED";
 return {};
}

bool DeliverPendingExceptionAtHleExit(FEXCore::Core::CPUState& s,uint64_t return_rip,bool defer_umtx_eintr) {
 auto* p=rendezvous_current;
 if(!p || (p->pending_exception_mask.load(std::memory_order_acquire) & kGuestSigUsr1Bit)==0) return false;
 if(return_rip==0 || return_rip!=s.rip) return false;
 if(!g || !g->initialized || !g->running || g->call_depth!=1 || g->delivering_exception || GuestExceptionStopping()) return false;
 if(g_current_import.load(std::memory_order_relaxed)!=nullptr) return false;
 if(g_in_fault || watch_store.armed) return false;
 if(epoch_depth_guest || epoch_exclusive_guest || epoch_released_guest) return false;
#if defined(KYTY_FEX_TEST_HOOKS)
 if(lock_ranks || memory_depth) return false;
#endif
 if(g->active_fiber_guest || Libs::Fiber::HasActiveContext() || boot_callback_frame) return false;
#if defined(KYTY_FEX_GUEST)
 if(av_player_probe && av_player_probe->callback) return false;
#endif
 do {
  auto load_handler=[] { return principal_guest ? principal_guest->guest_exception_handlers[kGuestSigUsr1].load(std::memory_order_acquire) : uint64_t(0); };
  // shortcut: Refuse before acknowledging an interrupted WAIT with no handler, until guest dispositions are tracked.
  if(defer_umtx_eintr && load_handler()==0) {
   Stop(s,"UMTX_INTERRUPT_HANDLER_MISSING");
   break;
  }
  // Only the receiving thread clears this bit; other threads can only arm it.
  p->pending_exception_mask.fetch_and(~(kGuestSigUsr1Bit|kGuestSigUsr1SeenBit),std::memory_order_acq_rel);
  // Read the handler after acknowledging: a handler installed before a concurrent raise is then always seen.
  const uint64_t handler=load_handler();
  // shortcut: an empty slot does not prove SIGUSR1 is ignored (FreeBSD default terminates); refuse until dispositions are tracked.
  if(handler==0) {
   Stop(s,defer_umtx_eintr ? "UMTX_INTERRUPT_HANDLER_MISSING" : "GUEST_SIGNAL_HANDLER_MISSING");
   break;
  }
  {
   const std::string err=InvokeGuestExceptionHandler(kGuestSigUsr1,handler,return_rip);
   if(!err.empty()) {
    {
     EpochSection abandon_epoch("exception_abandon_wait",PthreadCurrentToken(),0);
     struct ParkOnExit { ~ParkOnExit() { RendezvousPhaseSet(RendezvousPhase::Parked); } } park;
     ClearSuspendedGuestWaitState();
    }
    Stop(s,err);
    break;
   }
  }
 } while((p->pending_exception_mask.load(std::memory_order_acquire) & kGuestSigUsr1Bit)!=0);
 EpochDispatch resume_epoch(false,g->hle_calls);
 if(defer_umtx_eintr && s.rip==return_rip) {
  if(GuestExceptionStopping()) return false;
  if(const char* error=StoreUmtxErrno(Libs::LibKernel::KERNEL_ERROR_EINTR)) Stop(s,error);
 }
 return true;
}

const char* GuestExceptionPhaseName(uint64_t phase) {
 switch(phase) {
  case uint64_t(RendezvousPhase::Parked): return "Parked";
  case uint64_t(RendezvousPhase::Native): return "Native";
  case uint64_t(RendezvousPhase::Guest): return "Guest";
  case uint64_t(RendezvousPhase::Finished): return "Finished";
  default: return "Unknown";
 }
}

const char* RaiseGuestExceptionCall(SysvCall& call,uint64_t rsp,int* result) {
 (void)rsp;
 const auto raise_t0=std::chrono::steady_clock::now();
 const uint64_t target_token=call.gp[0];
 const int32_t signum=int32_t(call.gp[1]);
 if(signum!=kGuestSigUsr1 || target_token==0) { *result=Libs::LibKernel::KERNEL_ERROR_EINVAL; return nullptr; }
 if(!principal_guest || size_t(signum)>=principal_guest->guest_exception_handlers.size()) return "KERNEL_EXCEPTION_HANDLER_STATE";
 const uint64_t handler=principal_guest->guest_exception_handlers[signum].load(std::memory_order_acquire);
 if(handler==0) { *result=OK; return nullptr; }
 if(g->active_fiber_guest || Libs::Fiber::HasActiveContext()) return "KERNEL_RAISE_EXCEPTION_FIBER";
 if(epoch_depth_guest!=1 || epoch_released_guest || epoch_exclusive_guest) return "KERNEL_RAISE_EXCEPTION_EPOCH";
#if defined(KYTY_FEX_TEST_HOOKS)
 if((lock_ranks & ~1u) || memory_depth) return "KERNEL_RAISE_EXCEPTION_LOCK";
#endif
 if(!ValidateGuestExceptionHandlerLocked(handler)) return "KERNEL_RAISE_EXCEPTION_HANDLER_CODE";

 const uint64_t self_token=PthreadCurrentToken();
 if(target_token==self_token) {
  if(!rendezvous_current) return "KERNEL_RAISE_EXCEPTION_CONTEXT";
  // Deliver at this HLE's exit with s.rip on the thunk's `ret`, RAX=OK and RSP unchanged (or queue if nested in a handler).
  rendezvous_current->pending_exception_mask.fetch_or(kGuestSigUsr1Bit,std::memory_order_acq_rel);
  *result=OK;
  return nullptr;
 }

 const auto snapshot_target_locked=[&](std::shared_ptr<RendezvousParticipant>& out_target,uint64_t& out_phase,std::string& out_hle,uint64_t& out_seq) -> bool {
  out_target.reset();
  out_phase=uint64_t(RendezvousPhase::Finished);
  out_hle="<exited>";
  out_seq=0;
  if(target_token==first_principal_token) {
   if(principal_guest && principal_guest->rendezvous_guest &&
      principal_guest->rendezvous_guest->available.load(std::memory_order_acquire)!=0 &&
      principal_guest->rendezvous_guest->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Finished)) {
    out_target=principal_guest->rendezvous_guest;
   }
  } else if(const auto it=children.find(target_token); it!=children.end()) {
   const auto& child=it->second;
   if(child && !child->finished && !child->exiting_guest && child->state && child->state->rendezvous_guest &&
      child->state->rendezvous_guest->available.load(std::memory_order_acquire)!=0 &&
      child->state->rendezvous_guest->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Finished)) {
    out_target=child->state->rendezvous_guest;
   }
  }
  if(!out_target) return false;
  out_phase=out_target->phase.load(std::memory_order_acquire);
  const char* hle_name=out_target->active_hle_name.load(std::memory_order_acquire);
  out_seq=out_target->active_hle_seq.load(std::memory_order_relaxed);
  out_hle=hle_name ? std::string(hle_name) : (out_phase==uint64_t(RendezvousPhase::Guest) ? "<jit>" : "<none>");
  return true;
 };

 // Target is another guest thread: verify liveness, snapshot its diagnostic state, and arm pending_exception_mask
 // under child_registry_mutex so a detached child's native pthread_t and State::imports remain live.
 std::shared_ptr<RendezvousParticipant> target;
 uint64_t initial_phase=0,initial_hle_seq=0;
 std::string initial_hle;
 {
  std::lock_guard registry(child_registry_mutex);
  if(!snapshot_target_locked(target,initial_phase,initial_hle,initial_hle_seq)) {
   *result=Libs::LibKernel::KERNEL_ERROR_EINVAL;
   return nullptr;
  }
  const int kill_err=pthread_kill(target->native,0);
  if(kill_err==ESRCH) { *result=Libs::LibKernel::KERNEL_ERROR_EINVAL; return nullptr; }
  if(kill_err!=0) return "KERNEL_RAISE_EXCEPTION_SIGNAL_SEND";
  target->pending_exception_mask.fetch_or(kGuestSigUsr1Bit,std::memory_order_acq_rel);
 }

 uint64_t wait_guest=0,seen_ns=0; // diagnostic: interrupted UMTX word, and delay until the raiser saw the Seen bit (0: not observed while polling)
 {
  EpochBlockGuest epoch;
  epoch.Release();
  if(!epoch.Released()) return "KERNEL_RAISE_EXCEPTION_EPOCH";
  const auto late=std::chrono::steady_clock::now()+std::chrono::milliseconds(500),deadline=late+kDiag;
  // A target whose wait saw the bit names its own stall at kDiag when it cannot reacquire E: leave it time to report first.
  const auto seen_deadline=deadline+std::chrono::milliseconds(500);
  // Pairs with the fence after the waiter publishes its word: the bit armed above or this word is seen.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  wait_guest=target->umtx_wait_guest.load(std::memory_order_relaxed);
  if(wait_guest) Libs::LibKernel::SyncOnAddress::InterruptGuestWaiters(wait_guest);
  bool late_traced=false;
  for(uint64_t mask=0;((mask=target->pending_exception_mask.load(std::memory_order_acquire)) & kGuestSigUsr1Bit)!=0;) {
   if(GuestExceptionStopping()) break;
   const auto phase=target->phase.load(std::memory_order_acquire);
   if(phase==uint64_t(RendezvousPhase::Finished) || target->available.load(std::memory_order_acquire)==0) break;
   const auto now=std::chrono::steady_clock::now();
   const bool seen=(mask & kGuestSigUsr1SeenBit)!=0;
   if(seen && !seen_ns) seen_ns=std::max<uint64_t>(1,uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now-raise_t0).count()));
   if(now>=late && !late_traced) {
    late_traced=true; // E is released here: the holders are those the target may be waiting for.
    Trace("GUEST_EXCEPTION_RAISE_LATE target=%llx seen=%d phase=%s wait_release_hle=%llu holders=%s",(unsigned long long)target_token,seen ? 1 : 0,
          GuestExceptionPhaseName(phase),(unsigned long long)target->wait_release_hle.load(std::memory_order_acquire),EpochHolders().c_str());
   }
   if(now>=(seen ? seen_deadline : deadline)) break;
   std::this_thread::sleep_for(std::chrono::microseconds(250));
  }
  epoch.Reacquire();
 }

 bool delivered=false,seen=false;
 uint64_t final_phase=uint64_t(RendezvousPhase::Finished);
 uint64_t final_hle_seq=0;
 std::string final_hle="<exited>";
 bool target_alive=false;
 {
  std::lock_guard registry(child_registry_mutex);
  std::shared_ptr<RendezvousParticipant> live_check;
  target_alive=snapshot_target_locked(live_check,final_phase,final_hle,final_hle_seq) && live_check==target;
  const uint64_t mask=target->pending_exception_mask.load(std::memory_order_acquire);
  delivered=(mask & kGuestSigUsr1Bit)==0;
  seen=(mask & kGuestSigUsr1SeenBit)!=0;
  if(!target_alive) final_phase=target->phase.load(std::memory_order_acquire);
 }
 const auto raise_ns=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-raise_t0).count());
 Trace("GUEST_EXCEPTION_RAISE target=%llx signum=%d delivered=%d raise_ns=%llu raise_ns_total=%llu phase=%s(%llu) initial_phase=%s(%llu) hle=%s hle_seq=%llu initial_hle=%s initial_hle_seq=%llu wait_guest=%llx seen_ns=%llu",
       (unsigned long long)target_token,signum,delivered ? 1 : 0,(unsigned long long)raise_ns,(unsigned long long)(g_raise_ns.fetch_add(raise_ns,std::memory_order_relaxed)+raise_ns),
       GuestExceptionPhaseName(final_phase),(unsigned long long)final_phase,
       GuestExceptionPhaseName(initial_phase),(unsigned long long)initial_phase,
       final_hle.c_str(),(unsigned long long)final_hle_seq,
       initial_hle.c_str(),(unsigned long long)initial_hle_seq,(unsigned long long)wait_guest,(unsigned long long)seen_ns);
 if(!g->stop_reason.empty() || (!delivered && GuestExceptionStopping())) return "KERNEL_RAISE_EXCEPTION_STOPPED";
 if(!delivered) {
  if(!target_alive) { *result=Libs::LibKernel::KERNEL_ERROR_EINVAL; return nullptr; }
  if(final_phase==uint64_t(RendezvousPhase::Guest)) return "KERNEL_RAISE_EXCEPTION_TARGET_IN_JIT";
  // Seen but never consumed: the wait ended yet no HLE exit delivered it (refused delivery, restart loop).
  if(seen) return "KERNEL_RAISE_EXCEPTION_TARGET_LATE";
  return "KERNEL_RAISE_EXCEPTION_TARGET_UNREACHED";
 }
 *result=OK;
 return nullptr;
}
} // namespace
#else
#if defined(KYTY_FEX_GUEST)
namespace {
bool DeliverPendingExceptionAtHleExit(FEXCore::Core::CPUState&,uint64_t,bool) { return false; }
} // namespace
#endif
#endif

namespace {
struct SuspendedGuestWaitDeadlineState {
 bool active=false;
 uint64_t rip=0;
 uint64_t rsp=0;
 std::chrono::steady_clock::time_point deadline{};
};
thread_local bool g_wait_interrupted_for_signal=false;
thread_local SuspendedGuestWaitDeadlineState g_suspended_wait_deadline{};
} // namespace

bool GuestExceptionWaitInterruptPending() {
#if defined(KYTY_FEX_GUEST)
 auto* p=rendezvous_current;
 if(!p || (p->pending_exception_mask.load(std::memory_order_acquire) & kGuestSigUsr1Bit)==0) return false;
 if(!g || !g->initialized || !g->running || g->call_depth!=1 || g->delivering_exception || GuestExceptionStopping()) return false;
 if(g_in_fault || watch_store.armed) return false;
 if(epoch_depth_guest!=1 || epoch_exclusive_guest || !epoch_released_guest) return false;
 if(g->active_fiber_guest || Libs::Fiber::HasActiveContext() || boot_callback_frame) return false;
#if defined(KYTY_FEX_GUEST)
 if(av_player_probe && av_player_probe->callback) return false;
#endif
 // Every caller ends its wait on true: tell the raiser the target is committed and only needs E.
 p->pending_exception_mask.fetch_or(kGuestSigUsr1SeenBit,std::memory_order_acq_rel);
 return true;
#else
 return false;
#endif
}

void MarkGuestWaitInterruptedForSignal() {
 g_wait_interrupted_for_signal=true;
}

bool GuestWaitInterruptedForSignal() {
 return g_wait_interrupted_for_signal;
}

bool ConsumeGuestWaitInterruptedForSignal() {
 const bool interrupted=g_wait_interrupted_for_signal;
 g_wait_interrupted_for_signal=false;
 return interrupted;
}

const char* HlePointerRefusal() { return hle_pointer_refusal ? hle_pointer_refusal : "none"; }
const char* ServeIdentityGpuPage(uint64_t address,bool write) {
 if(g_gpu_fault_serving) return "gpu_fault_reentry";
 if(const char* thread=IdentityServeRefusal()) return thread;
 return IdentityGpuServe(address,write) ? nullptr : "unserved";
}

bool PthreadGuestThreadLive(uint64_t token) {
 if(token==PthreadCurrentToken()) return true;
 std::lock_guard registry(child_registry_mutex);
 return GuestSchedThreadLive(token);
}
bool GuestWaitCurrentIdentity(uint64_t* rip,uint64_t* rsp) {
 if(!g || !g->initialized || !g->running || g->call_depth!=1 || !g->thread || !g->thread->CurrentFrame) return false;
 const auto& s=g->thread->CurrentFrame->State;
 if(rip) *rip=s.rip;
 if(rsp) *rsp=s.gregs[FEXCore::X86State::REG_RSP];
 return true;
}

bool HasSuspendedGuestWaitDeadline() {
 uint64_t cur_rip=0,cur_rsp=0;
 if(!g_suspended_wait_deadline.active || !GuestWaitCurrentIdentity(&cur_rip,&cur_rsp)) return false;
 return g_suspended_wait_deadline.rip==cur_rip && g_suspended_wait_deadline.rsp==cur_rsp;
}

bool TakeSuspendedGuestWaitDeadline(std::chrono::steady_clock::time_point* deadline) {
 uint64_t cur_rip=0,cur_rsp=0;
 if(!g_suspended_wait_deadline.active || !GuestWaitCurrentIdentity(&cur_rip,&cur_rsp)) return false;
 if(g_suspended_wait_deadline.rip!=cur_rip || g_suspended_wait_deadline.rsp!=cur_rsp) return false;
 if(deadline) *deadline=g_suspended_wait_deadline.deadline;
 g_suspended_wait_deadline={};
 return true;
}

void SaveSuspendedGuestWaitDeadline(std::chrono::steady_clock::time_point deadline) {
 uint64_t cur_rip=0,cur_rsp=0;
 if(!GuestWaitCurrentIdentity(&cur_rip,&cur_rsp)) return;
 g_suspended_wait_deadline={true,cur_rip,cur_rsp,deadline};
}

void ClearSuspendedGuestWaitState() {
 // Unregister this thread from any suspended wait queues before releasing pinned handle refs.
#if defined(KYTY_FEX_GUEST)
 Libs::LibKernel::AbandonSuspendedCondWaitForCurrentThread();
#endif
#if defined(KYTY_FEX_GUEST)
 AbandonSuspendedSemaWait();
 AbandonSuspendedEventFlagWait();
#endif
#if defined(KYTY_FEX_GUEST)
 AbandonSuspendedSemWait();
#endif
#if defined(KYTY_FEX_GUEST)
 AbandonSuspendedJoin();
#endif
#if defined(KYTY_FEX_GUEST)
 if(g!=nullptr) { WaitSection section; section.ClearSuspended(); }
#endif
#if defined(KYTY_FEX_GUEST)
 ReleaseSuspendedPthreadPins();
#endif
 g_wait_interrupted_for_signal=false;
 g_suspended_wait_deadline={};
}

#if defined(KYTY_IME_KEYBOARD_BRIDGE) && defined(KYTY_FEX_TEST_HOOKS)
bool ImeRegistryOwnerDiagnosticForTest() {
 struct Control {
  std::mutex mutex;
  std::condition_variable changed;
  std::atomic<bool> released{false};
  bool held=false,exited=false,timed_out=false,failed=false;
  uint64_t token=0;
 } control;
 const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
 constexpr uint64_t owner_incarnation=0xb47,owner_hle=0xa47;
 const uint64_t requester=PthreadCurrentToken();
 std::thread worker;
 bool ok=true;
 const auto terminal=[]() noexcept { SafeLine().Str("FAIL IME owner worker exit not established; supervisor remains terminal bound").Emit(2); std::_Exit(12); };
 const auto cleanup=[&]() noexcept {
  control.released.store(true,std::memory_order_release); control.changed.notify_all();
  if(!worker.joinable()) return;
  try {
   const auto exit_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
   std::unique_lock lock(control.mutex);
   control.changed.notify_all();
   if(!control.changed.wait_until(lock,exit_deadline,[&] { return control.exited; }) || std::chrono::steady_clock::now()>=exit_deadline) terminal();
   lock.unlock();
   // The body has finished R/TLS cleanup; std::thread has no timed join. OS epilogue scheduling remains supervisor-bounded.
   worker.join();
  } catch(...) { terminal(); }
 };
 try {
  worker=std::thread([&] {
   try {
    const uint64_t token=reinterpret_cast<uint64_t>(pthread_self());
    PthreadSelectGuestThread(token); // Inject a known TLS token without registering a guest thread or borrowing State.
    RendezvousParticipant participant; participant.incarnation=owner_incarnation; participant.phase.store(uint64_t(RendezvousPhase::Native));
    struct Restore {
     RendezvousParticipant* participant=rendezvous_current;
     uint64_t hle=call_hle_guest;
     ~Restore() { rendezvous_current=participant; call_hle_guest=hle; }
    } restore;
    rendezvous_current=&participant; call_hle_guest=owner_hle;
    std::unique_lock registry(child_registry_mutex,std::try_to_lock);
    if(registry.owns_lock()) {
     std::unique_lock lock(control.mutex); control.token=token; control.held=true; control.changed.notify_all();
     if(!control.changed.wait_until(lock,deadline,[&] { return control.released.load(std::memory_order_acquire); }) || std::chrono::steady_clock::now()>=deadline) control.timed_out=true;
    } else { std::lock_guard lock(control.mutex); control.failed=true; }
   } catch(...) { std::lock_guard lock(control.mutex); control.failed=true; }
   // The observer can reacquire this mutex only at thread exit, after R/TLS cleanup and thread-local destruction.
   std::unique_lock lock(control.mutex); control.exited=true; std::notify_all_at_thread_exit(control.changed,std::move(lock));
  });
  { std::unique_lock lock(control.mutex); ok=control.changed.wait_until(lock,deadline,[&] { return control.held || control.exited; }) && control.held && !control.exited && std::chrono::steady_clock::now()<deadline; }
  // Both phases and bridge flags below are injected CPU values, never actual GPU Prepare/readback evidence.
  for(uint64_t phase=1;ok && phase<=2;++phase) {
   struct Pipe { int fd[2]{-1,-1}; ~Pipe() { for(int value:fd) if(value>=0) close(value); } } output;
   if(pipe(output.fd)!=0) { ok=false; break; }
   ImeRegistrySample sample{};
   errno=EDOM; EmitImeRegistryOwner(sample,requester,0xc47,0xd47,true,true,output.fd[1]); ok=errno==EDOM;
   const char* error=nullptr;
   { std::unique_lock registry(child_registry_mutex,std::try_to_lock); if(!registry.owns_lock()) error=ImeRegistryBusy(sample,phase); }
   ok=ok && error && std::strcmp(error,"IME_UPDATE_REGISTRY_BUSY")==0 && sample.sampled && sample.phase==phase && sample.owner.stable && sample.owner.sequence && !(sample.owner.sequence&1) && sample.owner.tid==control.token && control.token && control.token!=requester && sample.owner.incarnation==owner_incarnation && sample.owner.hle==owner_hle && sample.owner.state==3;
   errno=EDOM; EmitImeRegistryOwner(sample,requester,0xc47,0xd47,phase==2,false,output.fd[1]); ok=ok && errno==EDOM;
   close(output.fd[1]); output.fd[1]=-1;
   char actual[768]{},expected[768]{};
   const int size=snprintf(expected,sizeof(expected),"IME_UPDATE_REGISTRY_OWNER tid=0x%016llx incarnation=0x%016llx hle=0x%016llx phase=0x%016llx prepared=0x%016llx copied=0x%016llx sequence=0x%016llx stable=0x%016llx owner_tid=0x%016llx owner_hle=0x%016llx owner_incarnation=0x%016llx owner_state=0x%016llx\n",(unsigned long long)requester,0xc47ull,0xd47ull,(unsigned long long)phase,(unsigned long long)(phase==2),0ull,(unsigned long long)sample.owner.sequence,1ull,(unsigned long long)control.token,(unsigned long long)owner_hle,(unsigned long long)owner_incarnation,3ull);
   const auto got=read(output.fd[0],actual,sizeof(actual)); char extra=0;
   ok=ok && size>0 && size<768 && got==size && std::memcmp(actual,expected,size)==0 && read(output.fd[0],&extra,1)==0;
  }
  if(ok) {
   unsigned attempts=0,effects=0;
   ImeRegistrySample retry_sample{};
   const char* error=ContinueImeProjection([&]() -> const char* {
    ++attempts;
    std::unique_lock registry(child_registry_mutex,std::try_to_lock);
    if(!registry.owns_lock()) {
     const char* busy=ImeRegistryBusy(retry_sample,2);
     control.released.store(true,std::memory_order_release); control.changed.notify_all();
     return busy;
    }
    ++effects;
    return nullptr;
   },[] { return true; },deadline);
   ok=!error && attempts>=2 && effects==1 && retry_sample.sampled && retry_sample.owner.tid==control.token;
  }
 } catch(...) { ok=false; }
 cleanup();
 unsigned memory_attempts=0,memory_effects=0,expired_effects=0,cancelled_effects=0;
 const char* recovered=ContinueImeProjection([&]() -> const char* {
  if(++memory_attempts<=5) return ime_memory_busy;
  ++memory_effects;
  return nullptr;
 },[] { return true; },std::chrono::steady_clock::now()+std::chrono::seconds(2));
 const auto terminal_deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(50);
 const char* terminal_error=ContinueImeProjection([] { return ime_memory_busy; },[] { return true; },terminal_deadline);
 const bool waited_to_deadline=std::chrono::steady_clock::now()>=terminal_deadline;
 const char* expired=ContinueImeProjection([&]() -> const char* { ++expired_effects; return nullptr; },[] { return true; },std::chrono::steady_clock::now());
 const char* cancelled=ContinueImeProjection([&]() -> const char* { ++cancelled_effects; return nullptr; },[] { return false; },std::chrono::steady_clock::now()+std::chrono::seconds(2));
 std::unique_lock registry(child_registry_mutex,std::try_to_lock);
 return ok && !control.timed_out && !control.failed && control.exited && registry.owns_lock() &&
        !recovered && memory_attempts==6 && memory_effects==1 && terminal_error==ime_memory_busy && waited_to_deadline &&
        expired==ime_registry_busy && expired_effects==0 && cancelled && std::strcmp(cancelled,"IME_UPDATE_OWNER_CHANGED")==0 && cancelled_effects==0;
}
#endif

const char* ImeKeyboardCallback(uint64_t handler,uint64_t arg,const Libs::Ime::Event* event) {
#if defined(KYTY_IME_KEYBOARD_BRIDGE)
 namespace M=Libs::LibKernel::Memory;
 if(!g || !g->ime_dispatch) return "IME_UPDATE_DISPATCH_ABSENT";
 const auto registration=g->ime_dispatch->registration;
 if(!KeyboardOwner(registration) || !registration || registration->handler!=handler || registration->arg!=arg || !ValidateLoaderDeferredTicket(handler,registration->retention,true)) return "IME_UPDATE_CONTEXT_REFUSED";
 if(event && event->id!=256) return "IME_UPDATE_EVENT_REFUSED";
 auto* const state=g; auto* const thread=state->thread; auto* const frame=thread->CurrentFrame; auto* const context=state->ctx.get();
 auto* const dispatch=state->ime_dispatch;
 const auto participant=state->rendezvous_guest;
 const uint64_t token=registration->token,incarnation=registration->incarnation,fs=registration->fs,rsp=frame->State.gregs[REG_RSP],sequence=state->hle_calls,domain=Common::GuestMemory::DomainToken();
 const unsigned depth=state->call_depth;
 if(rsp<0x1100 || depth>=32) return "IME_UPDATE_STACK_REFUSED";
 const uint64_t begin=rsp-0x1100,end=rsp-128,at=(end-sizeof(Libs::Ime::Event)) & ~uint64_t(15);
 uint64_t own=0,size=0;
 if(!PthreadGuestStack(&own,&size) || !Common::GuestMemory::Valid(own,size) || begin<own || end<begin || end-own>size) return "IME_UPDATE_STACK_REFUSED";
 {
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
  principal_stack_guest=own; principal_stack_size=size;
  uint64_t code_host=0,stack_host=0;
  const auto* range=FindRange(handler);
  if(!handler || !range || !range->live || !HlePointer(handler,1,false,&code_host)) return "IME_UPDATE_CALLBACK_CODE_REFUSED";
  const char* branch=nullptr;
  if(ActiveCodeGuest(begin,end-begin,&branch)) return "IME_UPDATE_STACK_CODE_REFUSED";
  const InventoryEntry* hit=nullptr;
  if(const char* error=InventoryOutput(OpImeKeyboardCallback,begin,end-begin,{},&hit)) { if(hit) InventoryRefusal(OpImeKeyboardCallback,begin,end-begin,*hit); return error; }
  if(!HlePointer(begin,end-begin,true,&stack_host)) return "IME_UPDATE_STACK_MEMORY_REFUSED";
 }
 if(!event) return nullptr;
 std::array<uint8_t,sizeof(Libs::Ime::Event)> image{};
 std::memcpy(image.data(),&event->id,sizeof(event->id));
 std::memcpy(image.data()+offsetof(Libs::Ime::Event,param),&event->param.resource_id_array,sizeof(event->param.resource_id_array));
 bool prepared=false,copied=false;
 ImeRegistrySample registry_sample{};
 std::vector<M::AgcSetFlipView> views;
 // CP receives immutable owner captures and no guest-thread API, FEX call or epoch acquisition.
 const auto projection=[state,thread,frame,context,dispatch,participant,registration,token,incarnation,fs,rsp,sequence,domain,depth,own,size,at,&image,&prepared,&copied,&registry_sample,&views]() noexcept -> const char* {
  try {
   const auto authority=[&](uint64_t phase,const std::function<const char*()>& effect) -> const char* {
    std::unique_lock registry(child_registry_mutex,std::try_to_lock);
    if(!registry.owns_lock()) return ImeRegistryBusy(registry_sample,phase);
    M::FiberMemoryGuard memory(std::try_to_lock);
    if(!memory.owns_lock()) return ime_memory_busy;
    if(principal_guest!=state || state->child || !state->running || state->exit_requested || !state->stop_reason.empty() || first_stop_state.load(std::memory_order_acquire) || state->exec_query_refused.load(std::memory_order_acquire) || fiber_poisoned.load(std::memory_order_acquire) || pending_child || !create_cells_guest.empty() || state->ctx.get()!=context || state->thread!=thread || thread->CTX!=context || thread->CurrentFrame!=frame || frame->Thread!=thread || state->rendezvous_guest!=participant || participant->token!=token || participant->incarnation!=incarnation || !participant->available.load(std::memory_order_acquire) || participant->context!=context || participant->thread!=thread || !pthread_equal(participant->native,state->guest_thread) || participant->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Native) || state->hle_calls!=sequence || state->call_depth!=depth || state->active_fiber_guest || state->ime_keyboard!=registration || state->ime_dispatch!=dispatch || dispatch->registration!=registration || frame->State.fs_cached!=fs || frame->State.gregs[REG_RSP]!=rsp || principal_stack_guest!=own || principal_stack_size!=size || Common::GuestMemory::DomainToken()!=domain) return "IME_UPDATE_OWNER_CHANGED";
    return effect();
   };
   const auto collect=[&](std::vector<M::AgcSetFlipView>& views) -> const char* {
    if(const char* error=M::AgcSetFlipViews(at,image.size(),true,views)) return error;
    for(const auto& v:views) {
     if(v.address<own || v.size>size || v.address-own>size-v.size) return "IME_UPDATE_TRACKER_STACK_BOUNDS";
     if(InitCode(v.address,v.size) || M::DirectAliasesCode(v.address,v.size,InitCode)) return "IME_UPDATE_TRACKER_CODE";
     if(const char* error=InventorySetFlip(v.address,v.size,token,0)) return error;
    }
    return nullptr;
   };
   if(!prepared) {
    if(const char* error=authority(1,[&] { return collect(views); })) return error;
    if(const char* error=M::PrepareSetFlipMemory(views)) return error;
    prepared=true;
   }
   return authority(2,[&]() -> const char* {
    std::vector<M::AgcSetFlipView> now;
    if(const char* error=collect(now)) return error;
    if(now!=views) return "IME_UPDATE_VIEWS_CHANGED";
    uint64_t host=0;
    // MemoryInterval may lock GuestAddressSpace: validate before taking its publication mutex.
    if(!MemoryInterval(at,image.size(),true,&host,true)) return "IME_UPDATE_EVENT_RIGHTS";
    return M::WithSetFlipCpuWrite(now,[&] { return M::AgcSetFlipPublication([&]() -> const char* {
     for(uint64_t current=host;current<host+image.size();) {
      mach_vm_address_t region=current; mach_vm_size_t length=0;
      vm_region_basic_info_data_64_t info{}; mach_msg_type_number_t count=VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object=MACH_PORT_NULL;
      const auto result=mach_vm_region(mach_task_self(),&region,&length,VM_REGION_BASIC_INFO_64,reinterpret_cast<vm_region_info_t>(&info),&count,&object);
      if(object!=MACH_PORT_NULL) mach_port_deallocate(mach_task_self(),object);
      if(result!=KERN_SUCCESS || region>current || !length || length>UINT64_MAX-region || current-region>=length || (info.protection&(VM_PROT_READ|VM_PROT_WRITE))!=(VM_PROT_READ|VM_PROT_WRITE)) return "IME_UPDATE_EVENT_HOST_RIGHTS";
      current=std::min<uint64_t>(host+image.size(),region+length);
     }
     std::array<uint8_t,sizeof(Libs::Ime::Event)> readback{}; mach_vm_size_t got=0;
     if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(image.data()),image.size())!=KERN_SUCCESS) return "IME_UPDATE_EVENT_COPY_REFUSED";
     if(GuestMachRead(host,image.size(),reinterpret_cast<mach_vm_address_t>(readback.data()),&got)!=KERN_SUCCESS || got!=image.size() || readback!=image) return "IME_UPDATE_EVENT_READBACK";
     copied=true;
     return nullptr;
    }); });
   });
  } catch(...) { KeyboardFatal("IME_UPDATE_PROJECTION_EXCEPTION"); }
 };
 // Return CP between retries; keep the prepared views and never replay the native notification.
 const char* error=ContinueImeProjection([&] {
  registry_sample={};
  return M::SetFlipMemoryEffectGuest(projection,M::CommandOriginGuest::SetFlipImeProjection);
 },[&] { return KeyboardOwner(registration) && !first_stop_state.load(std::memory_order_acquire); },std::chrono::steady_clock::now()+kDiag);
 EmitImeRegistryOwner(registry_sample,token,incarnation,sequence,prepared,copied,2);
 if(error) return error;
 if(!copied || !KeyboardOwner(registration) || !ValidateLoaderDeferredTicket(handler,registration->retention,true)) return "IME_UPDATE_POST_PROJECTION_OWNER";
 try {
  const auto result=Call(handler,{arg,at},0,"ImeUpdate keyboard callback");
  if(!result.returned || result.thread_exit) return "IME_UPDATE_CALLBACK_STOP";
 } catch(...) { KeyboardFatal("IME_UPDATE_RUN_EXCEPTION"); }
 return nullptr;
#else
 return "IME_KEYBOARD_PREREQUISITES_DISABLED";
#endif
}

#if defined(KYTY_FEX_GUEST)
const char* LookupLoaderImport(const SymbolRecord& symbol,const LoaderAuthority* authority,uint64_t& slot,uint64_t& available) {
 slot=0; available=0;
 if(authority ? !LoaderReadHeldGuest(*authority) : !prechild_load_active) return "CANDIDATE_IMPORT_AUTHORITY";
 if(!g || !symbol.vaddr || !symbol.hle_adapter || !symbol.hle_signature || !HleContractMatches(symbol.dbg_name,symbol.hle_signature) || !HleSimpleBindingMatches(symbol.dbg_name,symbol.hle_signature) || symbol.hle_signature->adapter!=reinterpret_cast<HleAdapterFn>(symbol.hle_adapter)) return "CANDIDATE_IMPORT_CONTRACT";
 if(g->imports.size()+1>ImportSlotBytes()/ThunkSlot || !Common::GuestMemory::Valid(g->thunk_page,ThunkPageSize)) return "CANDIDATE_IMPORT_PAGE";
 available=ImportSlotBytes()/ThunkSlot-g->imports.size()-1;
 const auto found=g->import_index.find(symbol.versioned_name);
 if(found==g->import_index.end()) return authority ? "CANDIDATE_IMPORT_MISSING" : nullptr;
 const auto index=found->second;
 const auto check=[&](const State& state,const TableReadView* expected) {
  if(state.thunk_page!=g->thunk_page || index>=state.imports.size()) return false;
  const auto entry=state.import_index.find(symbol.versioned_name);
  if(entry==state.import_index.end() || entry->second!=index) return false;
  const auto& item=state.imports[index];
  if(item.kind!=ImportKind::Hle || item.name!=symbol.versioned_name || item.dbg_name!=symbol.dbg_name || item.host_function!=symbol.vaddr || item.adapter!=symbol.hle_adapter || item.signature!=symbol.hle_signature) return false;
  if(authority) {
   const auto* view=state.table_view.load(std::memory_order_acquire);
   if(state.tables_dirty || !view || view!=expected || view->owner!=&state || view->imports.size()!=state.imports.size() || index>=view->imports.size() || view->imports[index]!=&item) return false;
  }
  return true;
 };
 if(!check(*g,authority ? reinterpret_cast<const TableReadView*>(authority->principal.view) : nullptr)) return "CANDIDATE_IMPORT_CONFLICT";
 if(authority) for(const auto& row:authority->children) {
  // The qualified authority retains each State owner; E excludes retirement and import mutation.
  const auto* state=reinterpret_cast<const State*>(row.state);
  if(!state || !check(*state,reinterpret_cast<const TableReadView*>(row.view))) return "CANDIDATE_IMPORT_CHILD_VIEW";
 }
 slot=g->thunk_page+ThunkSlot*(index+1);
 if(index+2>ThunkPageSize/ThunkSlot || !Common::GuestMemory::Valid(slot,sizeof(kImportThunkBytes)) || std::memcmp(Common::GuestMemory::Pointer<void>(slot,sizeof(kImportThunkBytes)),kImportThunkBytes,sizeof(kImportThunkBytes))) { slot=0; return "CANDIDATE_IMPORT_BYTES"; }
 slot=ImportEntry(g->thunk_page,slot);
 return nullptr;
}
#endif

const char* PreChildModuleLoad::Validate(uint64_t base, uint64_t size, const SymbolDatabase& exports) {
 if(!prechild_load_active || !g || !size || base>UINT64_MAX-size) return "PRECHILD_RANGE_AUTHORITY";
 // The owner cannot run or compile here, and historical child/context users were excluded under E/R.
 if(base<g->thunk_page+ThunkPageSize && g->thunk_page<base+size) return "PRECHILD_THUNK_OVERLAP";
 for(const auto& range:g->ranges) if(range.size && base<range.base+range.size && range.base<base+size) return "PRECHILD_CODE_OVERLAP";
 for(const auto& import:g->imports) if(import.kind==ImportKind::Unresolved) {
  const auto nid=import.name.substr(0,import.name.find('['));
  for(const auto type:{SymbolType::Func,SymbolType::Object,SymbolType::NoType}) if(exports.FindByNid(nid,type)) return "PRECHILD_UNRESOLVED_CONFLICT";
 }
 return nullptr;
}

const char* PreChildModuleLoad::With(const std::function<const char*()>& body) {
#if defined(KYTY_FEX_GUEST)
 if(prechild_load_active) return "PRECHILD_REENTRY";
 if(!g || g!=principal_guest || g->child || !g->initialized || !pthread_equal(pthread_self(),g->guest_thread) || !g->ctx || !g->thread || g->thread->CTX!=g->ctx.get() || !g->thread->CurrentFrame || g->thread->CurrentFrame->Thread!=g->thread) return "PRECHILD_OWNER";
 if(g->running || g->call_depth || g->active_fiber_guest || Libs::Fiber::HasActiveContext() || g->exit_requested || !g->stop_reason.empty() || epoch_depth_guest || epoch_released_guest || epoch_exclusive_guest) return "PRECHILD_QUIESCENCE";
 if(prechild_history.load(std::memory_order_acquire) || g->exec_query_refused.load(std::memory_order_acquire) || g->translations || g->hle_calls) return "PRECHILD_HISTORY";
#if defined(KYTY_FEX_TEST_HOOKS)
 LockOrderCheck(0,"prechild_load");
#endif
 std::unique_lock epoch(vm_epoch,std::try_to_lock);
 if(!epoch.owns_lock()) return "PRECHILD_EPOCH_BUSY";
#if defined(KYTY_FEX_TEST_HOOKS)
 lock_ranks|=1u;
 struct RankEnd { ~RankEnd() { lock_ranks&=~1u; } } rank_end;
#endif
 {
  std::lock_guard registry(child_registry_mutex);
  if(!children.empty() || pending_child || live_children.load() || live_contexts.load() || usable_contexts.load() || retiring_contexts.load() || created_children.load() || creation_generation || !create_cells_guest.empty() || !retained_outputs_guest.empty() || !fibers_guest.empty() || prechild_history.load(std::memory_order_acquire)) return "PRECHILD_MEMBERS";
 }
 // R is released: AddGuestCode takes it. E remains physical only, without changing dispatch TLS or rendezvous phase.
 prechild_load_active=true;
 struct End { ~End() { prechild_load_active=false; } } end;
 return body();
#else
 (void)body;
 return "PRECHILD_UNSUPPORTED";
#endif
}


#if defined(KYTY_FEX_GUEST)
namespace { bool HeapTraceThreadsClosed() { return children.empty() && !pending_child; } }
#endif

#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_TEST_HOOKS)
namespace { void (*guest_cx_read_hook)(unsigned,uint64_t,uint64_t)=nullptr; }
void GuestCxReadHookForTest(void (*hook)(unsigned,uint64_t,uint64_t)) { guest_cx_read_hook=hook; }
#endif
struct GpuCodeAuthority::Impl {
 static constexpr size_t kTlsLimit=64,kCodeRangeLimit=128,kOutputLimit=512,kFiberLimit=512,kAprLimit=256;
 // Count the principal and pending candidate in addition to the published child contexts.
 static constexpr size_t kContexts=kChildPlaces+2;
 static constexpr size_t kInventoryLimit=kContexts*(kTlsLimit+12)+2*kOutputLimit+4*kFiberLimit;
 static constexpr size_t kProtectedLimit=kInventoryLimit+kContexts*(kCodeRangeLimit+1)+kAprLimit;

 RendezvousExclusive rendezvous;
 std::unique_lock<RegistryMutex> registry {child_registry_mutex,std::defer_lock};
 std::optional<Libs::LibKernel::Memory::FiberMemoryGuard> memory;
 std::vector<Libs::LibKernel::Memory::DirectCpuAlias> protected_ranges;
 std::vector<InventoryEntry> inventory;
 std::vector<std::pair<uint64_t,uint64_t>> operations;
 std::vector<std::shared_ptr<const void>> operation_owners;
 Impl() {
  rendezvous.members.reserve(kChildPlaces+1);
  protected_ranges.reserve(kProtectedLimit);
  inventory.reserve(kInventoryLimit);
  operations.reserve(kAprLimit);
  operation_owners.reserve(kAprLimit);
 }
 bool held=false;
 // Thread model bit 8: E is held shared by this host thread instead of exclusive with a rendezvous.
 bool e_shared=false;
 int64_t reader_since=0;
};
GpuCodeAuthority::GpuCodeAuthority():m_impl(std::make_unique<Impl>()) {}
void GpuCodeAuthority::Release() {
 m_impl->held=false;
 m_impl->memory.reset();
 if(m_impl->registry.owns_lock()) m_impl->registry.unlock();
 if(m_impl->e_shared) {
  // The CP stores of this hold precede any later one (the rendezvous release used to fence them).
  std::atomic_thread_fence(std::memory_order_seq_cst);
  m_impl->e_shared=false;cp_reader_held=false;
  vm_epoch.unlock_shared();
  epoch_writer_census.Released(CensusWriterCpReader,m_impl->reader_since);m_impl->reader_since=0;
 }
 m_impl->rendezvous.Release();
 m_impl->protected_ranges.clear();m_impl->inventory.clear();m_impl->operations.clear();m_impl->operation_owners.clear();
}
GpuCodeAuthority::~GpuCodeAuthority() { Release(); }
bool GpuCodeAuthority::Held() const { return m_impl->held; }
Libs::LibKernel::Memory::DirectCpuStatus GpuCodeAuthority::AcquireUntil(std::chrono::steady_clock::time_point deadline) {
 for(;;) {
  const auto status=TryAcquire(deadline);
  if(status!=Libs::LibKernel::Memory::DirectCpuStatus::RetryAuthority || std::chrono::steady_clock::now()>=deadline) return status;
  std::this_thread::yield();
 }
}
Libs::LibKernel::Memory::DirectCpuStatus GpuCodeAuthority::TryAcquire(std::chrono::steady_clock::time_point deadline) {
 using namespace Libs::LibKernel::Memory;
 if(m_impl->held) return GpuCodeRefuse("authority.already_held","held",{1});
 Release();
 struct FailedAdmission { GpuCodeAuthority* authority; bool committed=false; ~FailedAdmission() { if(!committed) authority->Release(); } } failure{this};
 if(std::chrono::steady_clock::now()>=deadline) return GpuCodeRefuse("authority.retry.deadline_entry","deadline_expired,none,none,none,none,none,none,none,none,none",{1},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 // Thread model bit 8: on the CP, E shared by try instead of E exclusive and a rendezvous (threadModel.inc.h).
 const auto reader_acquire=[&]() -> const char* {
  const auto start=epoch_writer_census.Now();
  const auto refuse=[&](const char* cause,const char* error) { ThreadModelCpReaderRefused(cause); epoch_writer_census.Attempted(CensusWriterCpReader,start,false); return error; };
  if(cp_reader_held || epoch_depth_guest || epoch_exclusive_guest || m_impl->rendezvous.held) return refuse("nested","RENDEZVOUS_NESTED_EPOCH");
  if(runtime_module_epoch.load(std::memory_order_acquire)&1) return refuse("loader","EPOCH_BUSY");
  if(!RetainedInitNeutralFree()) return refuse("retained","EPOCH_BUSY");
  if(!vm_epoch.try_lock_shared()) return refuse("busy","EPOCH_BUSY");
  // A publication or an init reservation that began before the take holds or held E exclusive: both are visible now.
  if((runtime_module_epoch.load(std::memory_order_acquire)&1) || !RetainedInitNeutralFree()) { vm_epoch.unlock_shared(); return refuse("retained","EPOCH_BUSY"); }
  m_impl->e_shared=true;cp_reader_held=true;
  std::atomic_thread_fence(std::memory_order_seq_cst); // the guest stores before this take precede the CP loads below
  m_impl->reader_since=epoch_writer_census.Attempted(CensusWriterCpReader,start,true);
  return nullptr;
 };
 const char* error=nullptr;
 if(ThreadModelCpReader()) error=reader_acquire();
 else { authority_attempt=true; error=m_impl->rendezvous.Acquire(true,deadline); authority_attempt=false; }
 if(error) {
  const bool busy=std::string_view(error)=="EPOCH_BUSY" || std::string_view(error)=="REGISTRY_BUSY" || std::string_view(error)=="PRIOR_RELEASE_BUSY" || std::string_view(error)=="RENDEZVOUS_ACK_TIMEOUT";
  // Every CP loop retrying here, in place or at a packet boundary, lets a yielding E holder take back its queued command.
  if(std::string_view(error)=="EPOCH_BUSY") NoteCpEpochBusy();
  return busy ? GpuCodeRefuse("authority.retry.rendezvous_return","guard_failed,none,none,none,none,none,none,none,none,none",{1},error,nullptr,DirectCpuStatus::RetryAuthority) : GpuCodeRefuse("authority.rendezvous","none",{},error);
 }
 if(!m_impl->registry.try_lock()) return GpuCodeRefuse("authority.retry.registry_try","guard_failed,none,none,none,none,none,none,none,none,none",{1},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 m_impl->memory.emplace(std::try_to_lock);
 if(!m_impl->memory->owns_lock()) return GpuCodeRefuse("authority.retry.memory_try","guard_failed,none,none,none,none,none,none,none,none,none",{1},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 const auto child_count=children.size();
 if(child_count>kChildPlaces) return GpuCodeRefuse("authority.children_cap","count,limit",{child_count,kChildPlaces});
 const auto output_count=retained_outputs_guest.size();
 if(output_count>Impl::kOutputLimit) return GpuCodeRefuse("authority.outputs_cap","count,limit",{output_count,Impl::kOutputLimit});
 const auto cell_count=create_cells_guest.size();
 if(cell_count>Impl::kOutputLimit) return GpuCodeRefuse("authority.cells_cap","count,limit",{cell_count,Impl::kOutputLimit});
 if(!principal_guest) return GpuCodeRefuse("authority.principal_absent");
 const auto principal_tls=principal_guest->tls_ranges.size();
 if(principal_tls>Impl::kTlsLimit) return GpuCodeRefuse("authority.principal_tls_cap","count,limit",{principal_tls,Impl::kTlsLimit});
 const auto fiber_count=fibers_guest.size();
 if(fiber_count>Impl::kFiberLimit) return GpuCodeRefuse("authority.fibers_cap","count,limit",{fiber_count,Impl::kFiberLimit});
 for(const auto& [id,child]:children) if(child->state) {
  const auto count=child->state->tls_ranges.size();
  if(count>Impl::kTlsLimit) return GpuCodeRefuse("authority.child_tls_cap","count,limit",{count,Impl::kTlsLimit});
 }
 if(pending_child && pending_child->state) {
  const auto count=pending_child->state->tls_ranges.size();
  if(count>Impl::kTlsLimit) return GpuCodeRefuse("authority.pending_tls_cap","count,limit",{count,Impl::kTlsLimit});
 }
 auto& inventory=m_impl->inventory;inventory.clear();
 if(const char* error=Inventory(&inventory)) return GpuCodeRefuse("authority.inventory","none",{},error,unproven_branch);
 const auto add=[&](uint64_t a,uint64_t n) {
  if(!a) { GpuCodeRefuse("authority.add_address","address,size",{a,n}); return false; }
  if(!n) { GpuCodeRefuse("authority.add_size","address,size",{a,n}); return false; }
  if(!Common::GuestMemory::Valid(a,n)) { GpuCodeRefuse("authority.add_bounds","address,size,valid",{a,n,0}); return false; }
  const auto count=m_impl->protected_ranges.size(),capacity=m_impl->protected_ranges.capacity();
  if(count==capacity) { GpuCodeRefuse("authority.add_capacity","address,size,count,capacity",{a,n,count,capacity}); return false; }
  m_impl->protected_ranges.push_back({a,n});return true;
 };
 for(const auto& item:inventory) {
  if(!item.resource) return GpuCodeRefuse("authority.inventory_resource","address,size",{item.address,item.size});
  if(!add(item.address,item.size)) return DirectCpuStatus::UnsupportedDomain;
 }
 const auto code=[&](const State& state) {
  const auto count=state.ranges.size();
  if(count>Impl::kCodeRangeLimit) { GpuCodeRefuse("authority.code_ranges_cap","count,limit",{count,Impl::kCodeRangeLimit}); return false; }
  if(!add(state.thunk_page,ThunkPageSize)) return false;
  for(const auto& range:state.ranges) if(!add(range.base,range.size)) return false;
  return true;
 };
 if(!principal_guest) return GpuCodeRefuse("authority.code_principal_absent");
 if(!code(*principal_guest)) return DirectCpuStatus::UnsupportedDomain;
 for(const auto& [id,child]:children) if(child->state && !code(*child->state)) return DirectCpuStatus::UnsupportedDomain;
 if(pending_child && pending_child->state && !code(*pending_child->state)) return DirectCpuStatus::UnsupportedDomain;
 auto& operations=m_impl->operations;operations.clear();
 if(!Libs::LibAmpr::Ampr::AprGuestWritesForCapture(operations,m_impl->operation_owners,true)) return GpuCodeRefuse("authority.retry.apr_return","callee_result,mapped_status,none,none,none,none,none,none,none,none",{0,uint64_t(DirectCpuStatus::RetryAuthority)},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 for(const auto& [a,n]:operations) if(!add(a,n)) return DirectCpuStatus::UnsupportedDomain;
 if(std::chrono::steady_clock::now()>=deadline) return GpuCodeRefuse("authority.retry.deadline_exit","deadline_expired,none,none,none,none,none,none,none,none,none",{1},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 m_impl->held=true;failure.committed=true;return DirectCpuStatus::Ready;
}
bool GpuCodeAuthority::Allows(std::span<const Libs::LibKernel::Memory::DirectCpuAlias> aliases) const {
 using namespace Libs::LibKernel::Memory;
 if(!Held()) { GpuCodeRefuse("allows.authority_not_held","held",{0}); return false; }
 uint64_t alias_index=0;
 for(const auto& alias:aliases) {
  if(!alias.address) { GpuCodeRefuse("allows.alias_address","address,size,index",{alias.address,alias.size,alias_index}); return false; }
  if(!alias.size) { GpuCodeRefuse("allows.alias_size","address,size,index",{alias.address,alias.size,alias_index}); return false; }
  if(!Common::GuestMemory::Valid(alias.address,alias.size)) { GpuCodeRefuse("allows.alias_bounds","address,size,valid,index",{alias.address,alias.size,0,alias_index}); return false; }
  for(const auto& range:m_impl->protected_ranges) if(alias.address<range.address+range.size && range.address<alias.address+alias.size) {
   GpuCodeRefuse("allows.overlap","alias_address,alias_size,protected_address,protected_size,index",{alias.address,alias.size,range.address,range.size,alias_index}); return false;
  }
  ++alias_index;
 }
 return true;
}

static Libs::LibKernel::Memory::DirectCpuStatus SnapshotGuestCxTableCurrent(uint64_t address,uint32_t count,std::vector<uint32_t>& out,const char*& stage,bool allow_private_table) {
 using namespace Libs::LibKernel::Memory;
 stage="bounds";
 const uint64_t bytes=uint64_t(count)*2u*sizeof(uint32_t);
 if(count==0 || count>0x3fffu || address==0 || (address & 3u)!=0 || !Common::GuestMemory::Valid(address,bytes)) return DirectCpuStatus::InvalidRange;
 // Leave busy authority to the scheduler so CP commands can serve the waiting holder before a fresh attempt.
 // Thread model bit 8: under a reader authority of this thread, E and the registry are already held (busy, as before).
 stage="epoch_busy";if(cp_reader_held) return DirectCpuStatus::RetryAuthority;
 std::shared_lock epoch(vm_epoch,std::try_to_lock);
 if(!epoch.owns_lock()) return DirectCpuStatus::RetryAuthority;
 stage="inventory_busy";std::unique_lock registry(child_registry_mutex,std::try_to_lock);
 if(!registry.owns_lock()) return DirectCpuStatus::RetryAuthority;
 stage="inventory";
 std::vector<InventoryEntry> inventory;
 if(Inventory(&inventory)!=nullptr) return DirectCpuStatus::UnsupportedDomain;
 for(const auto& e:inventory) if(e.resource==nullptr || e.address==0 || e.size==0 || !Common::GuestMemory::Valid(e.address,e.size)) return DirectCpuStatus::UnsupportedDomain;
 // Base/size and thunk identities are immutable or published under this registry. Never read a FEX engine or translation counter.
 const auto code_overlap=[](const State& state,uint64_t a,uint64_t n) {
  if(state.thunk_page==0 || !Common::GuestMemory::Valid(state.thunk_page,ThunkPageSize)) return true;
  if(state.thunk_page && a<state.thunk_page+ThunkPageSize && state.thunk_page<a+n) return true;
  for(const uint64_t at:{state.done,state.error_trap}) if(at && at>=a && at-a<n) return true;
  for(const auto& range:state.ranges) if(!Common::GuestMemory::Valid(range.base,range.size) || (a<range.base+range.size && range.base<a+n)) return true;
  return false;
 };
 const auto protected_span=[&](uint64_t a,uint64_t n) -> const char* {
  if(a==0 || n==0 || !Common::GuestMemory::Valid(a,n)) return "alias_bounds";
  for(const auto& e:inventory) if(a<e.address+e.size && e.address<a+n) return "inventory_overlap";
  if(code_overlap(*principal_guest,a,n)) return "code_active_or_retired";
  // Include published child identities after logical retirement too; no FEX pointer is consulted.
  for(const auto& [token,child]:children) if(child->state && code_overlap(*child->state,a,n)) return "code_active_or_retired";
  if(pending_child && pending_child->state && code_overlap(*pending_child->state,a,n)) return "code_active_or_retired";
  return nullptr;
 };
 if(const char* reason=protected_span(address,bytes)) { stage=reason;return DirectCpuStatus::UnsupportedDomain; }
 stage="direct_lease";DirectCpuLease lease;
 auto status=AcquireDirectCpuPm4ReadSpan(address,bytes,lease);
 if(status==DirectCpuStatus::UnsupportedDomain && allow_private_table) {
  const uint64_t page=Libs::Graphics::TRACKER_PAGE_SIZE,start=address-address%page,end=address+bytes,tail=(page-end%page)%page;
  if(tail>UINT64_MAX-end || !Common::GuestMemory::Valid(start,end+tail-start)) { stage="private_bounds";return DirectCpuStatus::InvalidRange; }
  if(const char* reason=protected_span(start,end+tail-start)) { stage=reason;return DirectCpuStatus::UnsupportedDomain; }
  // Private source has no Direct backing/aliases: VM and host mapping authority span both exact copies.
  stage="private_copy";std::vector<uint32_t> owned(size_t(count)*2u);
  status=CopyPrivatePm4Table(address,owned);
  if(status!=DirectCpuStatus::Ready) return status;
  out=std::move(owned);stage="private_copied";return DirectCpuStatus::Ready;
 }
 if(status!=DirectCpuStatus::Ready) return status;
 // Freeze physical storage and EVERY tracker-enclosing alias against VM mutation until both exact copies finish.
 for(const auto& alias:lease.Aliases()) if(const char* reason=protected_span(alias.address,alias.size)) { stage=reason;return DirectCpuStatus::UnsupportedDomain; }
 stage="renderer_clean";status=PrepareDirectCpu(lease);
 if(status!=DirectCpuStatus::Ready) return status;
 std::vector<uint32_t> owned(size_t(count)*2u),again(owned.size());
#if defined(KYTY_FEX_TEST_HOOKS)
 if(guest_cx_read_hook) guest_cx_read_hook(0,address,bytes);
#endif
 stage="copy";status=lease.CopyReadSpan(owned);
 if(status!=DirectCpuStatus::Ready) return status;
#if defined(KYTY_FEX_TEST_HOOKS)
 if(guest_cx_read_hook) guest_cx_read_hook(1,address,bytes);
#endif
 stage="revalidate";status=lease.CopyReadSpan(again);
 if(status!=DirectCpuStatus::Ready) return status;
 if(owned!=again) return DirectCpuStatus::CoherenceUnavailable;
 // Equality only detects a change; the producer still owes stable unconsumed published bytes, just as for the root.
 out=std::move(owned);stage="copied";return DirectCpuStatus::Ready;
}
Libs::LibKernel::Memory::DirectCpuStatus SnapshotGuestCxTable(uint64_t address,uint32_t count,std::vector<uint32_t>& out,const char*& stage,bool allow_private_table) {
 using namespace Libs::LibKernel::Memory;
 namespace P=Libs::Graphics::PerfStats;
 const uint64_t bytes=uint64_t(count)*2u*sizeof(uint32_t);
 // DirectGuestBits bit 1, under the current path's bounds; never on a thread holding the memory guard.
 if(!Common::GuestMemory::DirectGuestCx()) return SnapshotGuestCxTableCurrent(address,count,out,stage,allow_private_table);
 if(memory_depth || Common::GuestMemory::base!=Common::GuestMemory::Bias ||
    count==0 || count>0x3fffu || address==0 || (address & 3u)!=0 || !Common::GuestMemory::Valid(address,bytes)) {
  return SnapshotGuestCxTableCurrent(address,count,out,stage,allow_private_table);
 }
 // Direct first: the current path publishes GPU-only bytes (PrepareDirectCpu), which would hide a stale direct read after it.
 // No E, registry, inventory or lease: a fault (unpublished, unmapped or protected page) or a torn copy takes the current path.
 std::vector<uint32_t> owned(size_t(count)*2u),again(owned.size());
 const bool fault=!GuestCopyFixup(owned,address) || !GuestCopyFixup(again,address);
 if(fault || owned!=again) {
  P::Add(fault ? P::Counter::DirectCxFault : P::Counter::DirectCxTorn,1);
  return SnapshotGuestCxTableCurrent(address,count,out,stage,allow_private_table);
 }
 P::Add(P::Counter::DirectCxServed,1);
 out=std::move(owned);stage="direct_copied";return DirectCpuStatus::Ready;
}
DirectGuestRead ReadGuestDirect(unsigned bit,uint64_t address,std::span<uint32_t> out) {
 if((Common::GuestMemory::DirectGuestBits() & bit)==0 || memory_depth || Common::GuestMemory::base!=Common::GuestMemory::Bias ||
    out.empty() || address==0 || (address & 3u)!=0 || !Common::GuestMemory::Valid(address,out.size_bytes())) return DirectGuestRead::Off;
 thread_local std::vector<uint32_t> again;
 again.resize(out.size());
 if(!GuestCopyFixup(out,address) || !GuestCopyFixup(again,address)) return DirectGuestRead::Fault;
 return std::equal(out.begin(),out.end(),again.begin()) ? DirectGuestRead::Served : DirectGuestRead::Torn;
}
DirectGuestWrite WriteGuestDirect(uint64_t address,uint64_t value,uint32_t width) {
 if((Common::GuestMemory::DirectGuestBits() & 8u)==0 || (width!=4 && width!=8) || address==0 || (address & (width-1))!=0 ||
    Common::GuestMemory::base!=Common::GuestMemory::Bias || !Common::GuestMemory::Valid(address,width)) return DirectGuestWrite::Off;
 // A try of E shared by a thread that holds E, a guest lock or the memory guard would be undefined or invert the order.
 // The holder registry is itself only tried: a busy one counts as busy E.
 if(epoch_depth_guest || epoch_exclusive_guest || lock_ranks || memory_depth) return DirectGuestWrite::Off;
 const auto held=EpochHeldBySelf(std::chrono::steady_clock::now());
 if(!held) return DirectGuestWrite::Busy;
 if(*held) return DirectGuestWrite::Off;
 std::shared_lock epoch(vm_epoch,std::try_to_lock);
 if(!epoch.owns_lock()) return DirectGuestWrite::Busy;
 return kyty_guest_store_fixup(reinterpret_cast<void*>(Common::GuestMemory::HostAddress(address,width)),value,width) ? DirectGuestWrite::Served : DirectGuestWrite::Fault;
}
#endif


#if defined(KYTY_FEX_GUEST)
namespace {
constexpr char init_vm_busy[]="INIT_VM_BUSY";
const char* InitContextGuest() {
 namespace M=Libs::LibKernel::Memory;
 if(!g || g->child || g!=principal_guest || (init_teardown ? (g->running || g->call_depth!=0 || live_children.load()!=0) : g->call_depth!=1) || g->active_fiber_guest || Libs::Fiber::HasActiveContext() || !epoch_exclusive_guest || epoch_depth_guest || !init_rendezvous || !init_rendezvous->held) return "INIT_AUTHORITY_REFUSED";
 uint64_t stack_base=0,stack_size=0;
 if(!PthreadGuestStack(&stack_base,&stack_size) || !Common::GuestMemory::Valid(stack_base,stack_size)) return "INIT_STACK_UNPROVEN";
 if(!init_teardown) { const uint64_t rsp=g->thread->CurrentFrame->State.gregs[REG_RSP]; if(rsp<stack_base || rsp-stack_base>=stack_size) return "INIT_STACK_REFUSED"; }
 return M::RetryVmContention(init_vm_busy,[&]() -> const char* {
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory(std::try_to_lock);
  if(!memory.owns_lock()) return init_vm_busy;
  if(principal_stack_guest && (principal_stack_guest!=stack_base || principal_stack_size!=stack_size)) return "INIT_STACK_CHANGED";
  principal_stack_guest=stack_base; principal_stack_size=stack_size;
  const char* branch=nullptr; uint64_t token=0;
  if(pending_child || !create_cells_guest.empty() || !fibers_guest.empty()) return "INIT_MEMBERS_REFUSED";
  if(const auto error=MembersStable(&branch,&token)) return error;
  if(const auto error=MembersEngine(g)) return error;
  std::vector<InventoryEntry> inventory;
  return Inventory(&inventory);
 },init_rendezvous->deadline);
}
bool InitCode(uint64_t address,uint64_t size) {
 if(!size || !Common::GuestMemory::Valid(address,size) || !principal_guest) return true;
 const auto overlaps=[&](const State& state) {
  if(!state.thunk_page || !Common::GuestMemory::Valid(state.thunk_page,ThunkPageSize)) return true;
  if(address<state.thunk_page+ThunkPageSize && state.thunk_page<address+size) return true;
  for(const auto at:{state.done,state.error_trap}) if(at && at>=address && at-address<size) return true;
  for(const auto& r:state.ranges) if(!Common::GuestMemory::Valid(r.base,r.size) || (address<r.base+r.size && r.base<address+size)) return true;
  return false;
 };
 if(overlaps(*principal_guest)) return true;
 for(const auto& [token,c]:children) if(c->state && overlaps(*c->state)) return true;
 return pending_child && pending_child->state && overlaps(*pending_child->state);
}
#if defined(KYTY_FEX_GUEST)
const char* MapNamedFlexibleCall(const RendezvousExclusive& rendezvous,uint64_t rsp,SysvCall& call,bool anonymous) {
 namespace M=Libs::LibKernel::Memory;
 struct RestoreErrno { int saved=errno; ~RestoreErrno() { errno=saved; } } restore_errno;
 if(!g || g!=principal_guest || g->child || g->call_depth!=1 || !g->thread || !g->thread->CurrentFrame || !epoch_exclusive_guest || epoch_depth_guest || !rendezvous.held || rendezvous.retained_init || g->active_fiber_guest || Libs::Fiber::HasActiveContext() || !RetainedInitNeutralFree()) return "MAP_NAMED_FLEXIBLE_AUTHORITY";
 uint64_t stack=0,size=0;
 if(!PthreadGuestStack(&stack,&size) || !Common::GuestMemory::Valid(stack,size) || rsp<stack || rsp-stack>=size) return "MAP_NAMED_FLEXIBLE_STACK";
 auto* const state=g; auto* const principal=principal_guest; auto* const frame=g->thread->CurrentFrame;
 const auto participant=g->rendezvous_guest;
 const uint64_t token=PthreadCurrentToken(),incarnation=participant ? participant->incarnation : 0,sequence=g->hle_calls,domain=Common::GuestMemory::DomainToken(),tcb=frame->State.fs_cached,generation=rendezvous.generation;
 auto* const context=g->ctx.get(); auto* const thread=g->thread;
 const uint64_t cell=call.gp[0],len=call.gp[1],name_address=anonymous ? 0 : call.gp[4];
 const int prot=int32_t(uint32_t(call.gp[2]));
 if(!participant || participant.get()!=rendezvous_current || !token || token!=first_principal_token || !incarnation || !generation || !cell || cell%8 || !Common::GuestMemory::Valid(cell,8) || (!anonymous && !name_address) || !len || len%0x4000 || len>Common::GuestMemory::Domain || (prot!=2 && !(anonymous && prot==3)) || int32_t(uint32_t(call.gp[3]))!=0) return "MAP_NAMED_FLEXIBLE_SHAPE";
 const auto acknowledged=[&]() {
  if(!rendezvous.held || rendezvous.generation!=generation || rendezvous.retained_init || participant->token!=token || participant->incarnation!=incarnation || !participant->available.load(std::memory_order_acquire)) return false;
  for(const auto& m:rendezvous.members) {
   if(!m.participant) return false;
   const auto& p=*m.participant;
   if(p.token!=m.token || p.incarnation!=m.incarnation || p.request.load(std::memory_order_acquire)!=(generation|kRendezvousClaim) || p.request_incarnation.load(std::memory_order_acquire)!=m.incarnation || p.ack.load(std::memory_order_acquire)!=generation || p.release.load(std::memory_order_acquire)==generation) return false;
   const auto phase=p.phase.load(std::memory_order_acquire);
   if(phase!=uint64_t(RendezvousPhase::Guest) && phase!=uint64_t(RendezvousPhase::Parked) && phase!=uint64_t(RendezvousPhase::Finished)) return false;
  }
  return true;
 };
 struct MemberIdentity {
  std::shared_ptr<Child> owner;
  std::shared_ptr<RendezvousParticipant> participant;
  State* state;
  uint64_t token,incarnation,context,thread,frame,hle,active_fiber,stack,size,fs,gs;
  bool retired;
 };
 std::vector<MemberIdentity> identities; bool captured=false;
 const auto with_authority=[&](const std::function<const char*()>& effect) -> const char* {
  // Native threads take these guards briefly; both are dropped between tries, so neither orders against the other.
  std::unique_lock registry(child_registry_mutex,std::defer_lock);
  std::optional<M::FiberMemoryGuard> memory;
  for(const auto until=std::chrono::steady_clock::now()+Libs::LibKernel::Memory::GuestStallLimit;;std::this_thread::yield()) {
   const bool entered=registry.try_lock();
   if(entered) {
    memory.emplace(std::try_to_lock);
    if(memory->owns_lock()) break;
    memory.reset();
    registry.unlock();
   }
   if(std::chrono::steady_clock::now()>=until) return entered ? "MAP_NAMED_FLEXIBLE_MEMORY_BUSY" : "MAP_NAMED_FLEXIBLE_REGISTRY_BUSY";
  }
  if(!acknowledged()) return "MAP_NAMED_FLEXIBLE_ACK";
  if(principal_guest!=principal || principal!=state || pending_child || !create_cells_guest.empty() || state->child || state->call_depth!=1 || state->hle_calls!=sequence || state->active_fiber_guest || !state->running || state->exit_requested || !state->stop_reason.empty() || first_stop_state.load(std::memory_order_acquire) || fiber_poisoned.load(std::memory_order_acquire) || state->exec_query_refused.load(std::memory_order_acquire) || Common::GuestMemory::DomainToken()!=domain || state->ctx.get()!=context || state->thread!=thread || thread->CurrentFrame!=frame || frame->State.fs_cached!=tcb || participant->context!=context || participant->thread!=thread || state->rendezvous_guest!=participant || !RetainedInitNeutralFree()) return "MAP_NAMED_FLEXIBLE_CALLER_CHANGED";
  if(principal_stack_guest && (principal_stack_guest!=stack || principal_stack_size!=size)) return "MAP_NAMED_FLEXIBLE_STACK_CHANGED";
  principal_stack_guest=stack; principal_stack_size=size;
  if(!domain || !tcb || !Common::GuestMemory::Valid(tcb,1) || frame->State.gregs[REG_RSP]!=rsp || thread->CTX!=context || frame->Thread!=thread || participant->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Native) || !pthread_equal(participant->native,state->guest_thread)) return "MAP_NAMED_FLEXIBLE_PRINCIPAL_IDENTITY";
  if(rendezvous.members.size()!=children.size() || (captured && identities.size()!=children.size())) return "MAP_NAMED_FLEXIBLE_MEMBER_COUNT";
  for(const auto& [id,c]:children) {
   if(!c->state || !c->state->rendezvous_guest) return "MAP_NAMED_FLEXIBLE_MEMBER_IDENTITY";
   const auto p=c->state->rendezvous_guest;
   if(std::count_if(rendezvous.members.begin(),rendezvous.members.end(),[&](const auto& m) { return m.token==id && m.token==p->token && m.incarnation==p->incarnation && m.participant==p; })!=1) return "MAP_NAMED_FLEXIBLE_MEMBER_IDENTITY";
   const auto phase=p->phase.load(std::memory_order_acquire);
   const auto found=std::find_if(identities.begin(),identities.end(),[&](const auto& i) { return i.token==id; });
   if(captured && (found==identities.end() || found->owner!=c || found->participant!=p || found->state!=c->state.get() || found->incarnation!=p->incarnation || found->retired!=c->retired_guest || found->stack!=c->stack || found->size!=c->stack_size)) return "MAP_NAMED_FLEXIBLE_MEMBER_CHANGED";
   if(c->retired_guest) {
    if(phase!=uint64_t(RendezvousPhase::Finished)) return "MAP_NAMED_FLEXIBLE_RETIRED_PHASE";
    if(!captured) identities.push_back({c,p,c->state.get(),id,p->incarnation,0,0,0,0,0,c->stack,c->stack_size,0,0,true});
    continue;
   }
   auto* const member=c->state.get();
   if(!member->ctx || !member->thread || !member->thread->CurrentFrame || p->context!=member->ctx.get() || p->thread!=member->thread || member->thread->CTX!=member->ctx.get() || member->thread->CurrentFrame->Thread!=member->thread || !pthread_equal(p->native,c->native) || !pthread_equal(p->native,member->guest_thread)) return "MAP_NAMED_FLEXIBLE_MEMBER_ENGINE";
   if(captured && (found->context!=reinterpret_cast<uint64_t>(member->ctx.get()) || found->thread!=reinterpret_cast<uint64_t>(member->thread) || found->frame!=reinterpret_cast<uint64_t>(member->thread->CurrentFrame) || found->hle!=member->hle_calls || found->active_fiber!=member->active_fiber_guest || found->fs!=c->fs_guest || found->gs!=c->gs_guest)) return "MAP_NAMED_FLEXIBLE_MEMBER_ENGINE_CHANGED";
   if(!captured) identities.push_back({c,p,member,id,p->incarnation,reinterpret_cast<uint64_t>(member->ctx.get()),reinterpret_cast<uint64_t>(member->thread),reinterpret_cast<uint64_t>(member->thread->CurrentFrame),member->hle_calls,member->active_fiber_guest,c->stack,c->stack_size,c->fs_guest,c->gs_guest,false});
   if(phase==uint64_t(RendezvousPhase::Finished)) return "MAP_NAMED_FLEXIBLE_MEMBER_PHASE";
   const auto wait=p->wait_release_hle.load(std::memory_order_acquire),sema=p->sema_release_hle.load(std::memory_order_acquire);
   if((wait && sema) || (sema ? (!p->sema_release_token || !p->sema_release_ticket) : (p->sema_release_token || p->sema_release_ticket)) || ((wait || sema) && (phase!=uint64_t(RendezvousPhase::Parked) || (wait ? wait : sema)!=c->state->hle_calls))) return "MAP_NAMED_FLEXIBLE_WAIT_ORIGIN";
   // Other Parked lifecycle/blocking paths must cross E again before touching guest state.
   if(c->state->vm_generation_guest!=M::VmGeneration()) return "MAP_NAMED_FLEXIBLE_MEMBER_GENERATION";
  }
  const char* branch=nullptr; uint64_t member=0;
  if(const char* error=MembersStable(&branch,&member)) return error;
  if(const char* error=MembersEngine(principal)) return error;
  captured=true;
  return effect();
 };
 const auto code=[&](uint64_t address,uint64_t bytes) {
  if(!Common::GuestMemory::Valid(address,bytes) || !Common::GuestMemory::Valid(principal->thunk_page,ThunkPageSize)) return true;
  if(address<principal->thunk_page+ThunkPageSize && principal->thunk_page<address+bytes) return true;
  for(const auto at:{principal->done,principal->error_trap}) if(at>=address && at-address<bytes) return true;
  for(const auto& r:principal->ranges) if(!Common::GuestMemory::Valid(r.base,r.size) || (address<r.base+r.size && r.base<address+bytes)) return true;
  return false;
 };
 const auto protect=[&](uint64_t address,uint64_t bytes) -> const char* {
  if(!Common::GuestMemory::Valid(address,bytes) || code(address,bytes)) return "MAP_NAMED_FLEXIBLE_CODE";
  // Explicit principal engine tables also cover every usable member; retired engine pointers are never read.
  for(uint64_t at=address;at<address+bytes;) {
   void* first=nullptr; void* last=nullptr; int prot=0;
   if(M::KernelQueryMemoryProtection(reinterpret_cast<void*>(at),&first,&last,&prot)!=0 || (prot&4)) return "MAP_NAMED_FLEXIBLE_INPUT_EXEC";
   const auto end=reinterpret_cast<uint64_t>(last);
   if(end<=at) return "MAP_NAMED_FLEXIBLE_INPUT_RIGHTS";
   at=std::min(address+bytes,end);
  }
  if(address<rsp+8 && rsp<address+bytes) return "MAP_NAMED_FLEXIBLE_RETURN_ALIAS";
  if(const char* error=InventorySetFlip(address,bytes,token,0)) return error;
  const M::FiberProtectedRange ret{rsp,8,"map_named_flexible_return"};
  const auto alias=M::DirectAliasEntry(address,bytes,&ret,1);
  if(alias==-2 || alias>=0) return "MAP_NAMED_FLEXIBLE_RETURN_ALIAS";
  // Retain every Direct view and apply exclusions to its virtual address too.
  std::vector<M::AgcSetFlipView> views;
  if(const char* error=M::AgcSetFlipViews(address,bytes,false,views)) return error;
  for(const auto& v:views) {
   if(code(v.address,v.size)) return "MAP_NAMED_FLEXIBLE_INPUT_ALIAS";
   if(const char* error=InventorySetFlip(v.address,v.size,token,0)) return error;
  }
  return nullptr;
 };
 const auto read=[&](uint64_t address,void* out,uint64_t bytes,bool writable,uint64_t* saved_host=nullptr) {
  uint64_t host=0; mach_vm_size_t copied=0;
  if(!MemoryInterval(address,bytes,writable,&host,true) || GuestMachRead(host,bytes,reinterpret_cast<mach_vm_address_t>(out),&copied)!=KERN_SUCCESS || copied!=bytes) return false;
  if(saved_host) *saved_host=host;
  return true;
 };
 std::array<char,32> name{}; size_t name_size=0;
 uint64_t hint=0,cell_host=0,vm_before=0;
 if(const char* error=with_authority([&]() -> const char* {
  if(const char* e=protect(cell,8)) return e;
  if(!HlePointer(cell,8,true,&cell_host) || !read(cell,&hint,8,true) || hint) return "MAP_NAMED_FLEXIBLE_HINT";
  for(size_t i=0;!anonymous && i<name.size();++i) {
   if(!Common::GuestMemory::Valid(name_address,i+1)) return "MAP_NAMED_FLEXIBLE_NAME_BOUNDS";
   if(const char* e=protect(name_address+i,1)) return e;
   uint64_t host=0;
   if(!HlePointer(name_address+i,1,false,&host) || !read(name_address+i,&name[i],1,false)) return "MAP_NAMED_FLEXIBLE_NAME_READ";
   if(!name[i]) { name_size=i+1; break; }
  }
  if(!anonymous && !name_size) return "MAP_NAMED_FLEXIBLE_NAME_UNTERMINATED";
  if(!anonymous && cell<name_address+name_size && name_address<cell+8) return "MAP_NAMED_FLEXIBLE_INPUT_OVERLAP";
  vm_before=M::VmGeneration();
  // Early direct maps advance the catalogue before a child publication establishes a shared generation.
  const bool sole_boot_principal=children.empty() && !creation_generation && !retiring_contexts.load(std::memory_order_acquire);
  if(!vm_before || vm_before==UINT64_MAX || (state->vm_generation_guest!=vm_before && !sole_boot_principal)) return "MAP_NAMED_FLEXIBLE_VM_GENERATION";
  return M::MapNamedFlexibleReady(len,vm_before);
 })) return error;
 bool effect_started=false,renderer_route=false; uint64_t address=0,published=0;
 const auto fatal=[&](const char* reason) noexcept {
  std::fprintf(stderr,"STOP MAP_NAMED_FLEXIBLE_FATAL reason=%s effect_started=%u address=%llx resume=0\n",reason,unsigned(effect_started),(unsigned long long)address); std::fflush(stderr); std::_Exit(77);
 };
 const auto closure=[&](bool renderer) noexcept -> const char* {
  try {
   renderer_route=renderer;
   std::vector<M::AgcSetFlipView> views,outputs;
   const auto collect=[&](std::vector<M::AgcSetFlipView>& all,std::vector<M::AgcSetFlipView>& output) -> const char* {
    if(const char* e=protect(cell,8)) return e;
    if(!anonymous) if(const char* e=protect(name_address,name_size)) return e;
    if(const char* e=M::AgcSetFlipViews(cell,8,true,output)) return e;
    all=output;
    if(!anonymous) if(const char* e=M::AgcSetFlipViews(name_address,name_size,false,all)) return e;
    for(const auto& v:all) if(const char* e=InventorySetFlip(v.address,v.size,token,0)) return e;
    return nullptr;
   };
   if(const char* e=with_authority([&]() -> const char* {
    if(M::VmGeneration()!=vm_before) return "MAP_NAMED_FLEXIBLE_VM_CHANGED";
    return collect(views,outputs);
   })) { if(effect_started) fatal(e); return e; }
   // Preparation can invalidate/read back bytes; every later failure is terminal on CP.
   effect_started=true;
   if(const char* e=M::PrepareSetFlipMemory(views)) fatal(e);
   const char* error=with_authority([&]() -> const char* {
    std::vector<M::AgcSetFlipView> now,out;
    if(const char* e=collect(now,out)) return e;
    if(now!=views || out!=outputs || M::VmGeneration()!=vm_before) return "MAP_NAMED_FLEXIBLE_VIEWS_CHANGED";
    std::array<char,32> current{}; uint64_t host=0;
    if(!read(cell,&hint,8,true,&host) || host!=cell_host || hint || (!anonymous && (!read(name_address,current.data(),name_size,false) || current!=name))) return "MAP_NAMED_FLEXIBLE_PREIMAGE_CHANGED";
    const auto admit=[&](uint64_t start,uint64_t bytes) -> const char* {
     if(code(start,bytes)) return "MAP_NAMED_FLEXIBLE_NEW_CODE";
     std::vector<InventoryEntry> inventory;
     if(const char* e=Inventory(&inventory)) return e;
     for(const auto& r:inventory) if(!Common::GuestMemory::Valid(r.address,r.size) || (start<r.address+r.size && r.address<start+bytes)) return "MAP_NAMED_FLEXIBLE_NEW_RESOURCE";
     return nullptr;
    };
    if(const char* e=M::MapNamedFlexibleGuest(len,prot,name.data(),vm_before,admit,address,effect_started)) return e;
    // The mapper has returned; only the eight-byte cell is enclosed by publication locks.
    std::vector<M::AgcSetFlipView> final_views;
    if(const char* e=M::AgcSetFlipViews(cell,8,true,final_views)) return e;
    if(final_views!=outputs || !read(cell,&hint,8,true,&host) || host!=cell_host || hint) return "MAP_NAMED_FLEXIBLE_OUTPUT_CHANGED";
    const auto store=[&]() -> const char* {
     // No Memory/GuestAddressSpace query under its publication mutex: host Mach checks only.
     mach_vm_size_t got=0;
     for(uint64_t cursor=cell_host;cursor<cell_host+8;) {
      mach_vm_address_t at=cursor; mach_vm_size_t extent=0; vm_region_basic_info_data_64_t info{}; mach_msg_type_number_t count=VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object=MACH_PORT_NULL;
      const auto rc=mach_vm_region(mach_task_self(),&at,&extent,VM_REGION_BASIC_INFO_64,reinterpret_cast<vm_region_info_t>(&info),&count,&object);
      if(object!=MACH_PORT_NULL) mach_port_deallocate(mach_task_self(),object);
      if(rc!=KERN_SUCCESS || at>cursor || !extent || extent>UINT64_MAX-at || at+extent<=cursor || info.protection!=(VM_PROT_READ|VM_PROT_WRITE)) return "MAP_NAMED_FLEXIBLE_STORE_HOST";
      cursor=std::min(cell_host+8,at+extent);
     }
     if(GuestMachRead(cell_host,8,reinterpret_cast<mach_vm_address_t>(&hint),&got)!=KERN_SUCCESS || got!=8 || hint) return "MAP_NAMED_FLEXIBLE_STORE_PREIMAGE";
     if(GuestMachWrite(cell_host,reinterpret_cast<vm_offset_t>(&address),8)!=KERN_SUCCESS) return "MAP_NAMED_FLEXIBLE_STORE";
     got=0;
     if(GuestMachRead(cell_host,8,reinterpret_cast<mach_vm_address_t>(&hint),&got)!=KERN_SUCCESS || got!=8 || hint!=address) return "MAP_NAMED_FLEXIBLE_READBACK";
     return nullptr;
    };
    if(const char* e=M::WithSetFlipCpuWrite(outputs,[&] { return M::AgcSetFlipPublication(store); })) return e;
    principal->vm_generation_guest=vm_before+1; published=1;
    for(const auto& [id,c]:children) if(!c->retired_guest) { c->state->vm_generation_guest=vm_before+1; ++published; }
    return nullptr;
   });
   if(error) fatal(error);
   return nullptr;
  } catch(...) { fatal("CP_EXCEPTION"); }
  return "MAP_NAMED_FLEXIBLE_UNREACHABLE";
 };
 try {
  if(const char* error=M::MapNamedFlexibleEffect(closure,effect_started)) { if(effect_started) fatal(error); return error; }
 } catch(...) { if(effect_started) fatal("DISPATCH_EXCEPTION"); return "MAP_NAMED_FLEXIBLE_DISPATCH_EXCEPTION"; }
 if(!address || !published || !effect_started || !acknowledged()) fatal("COMPLETION_INTEGRITY");
 try {
 SetSysvResult(&call,int32_t(0));
 } catch(...) { fatal("RESULT_EXCEPTION"); }
 return nullptr;
}
const char* SetFlipGuest(const RendezvousExclusive* caller_epoch,uint64_t rsp,uint64_t return_address,const SysvCall& call,uint64_t* result,SetFlipCallerCheck& caller_check) {
 namespace M=Libs::LibKernel::Memory;
 namespace P=Libs::Graphics::PerfStats;
 using C=P::Counter;
 const bool cp_epoch=caller_epoch==nullptr;
 constexpr std::string_view retry_authority="AGC_SET_FLIP_RETRY_AUTHORITY";
 const auto deadline=std::chrono::steady_clock::now()+kDiag;
 unsigned prepared_lock_retries=0;
 unsigned prepared_registry_restarts=0;
 unsigned prepared_memory_restarts=0;
 unsigned prepared_vm_restarts=0;
 unsigned header_busy_restarts=0,header_pm4_restarts=0;
 // Diagnostic: the stage that returned the last error, for a CPU_DESTINATION stop or the end of the retries.
 const char* flip_stage="none"; uint64_t flip_packet=0; bool flip_pm4=false;
 uint64_t attempt_vm=0;
 bool scanned_members=false;
 struct Caller {
  State* state;
  const std::shared_ptr<RendezvousParticipant> participant;
  FEXCore::Core::CpuStateFrame* frame;
  uint64_t token,incarnation,sequence,active_fiber,rsp,stack,size;
  bool child;
 };
 uint64_t stack=0,size=0;
 if(!g || (cp_epoch ? epoch_exclusive_guest || epoch_depth_guest!=1 : !epoch_exclusive_guest || epoch_depth_guest) || g->call_depth!=1 || !g->thread || !g->thread->CurrentFrame || !g->rendezvous_guest || g->rendezvous_guest.get()!=rendezvous_current) return "AGC_SET_FLIP_AUTHORITY_REFUSED";
 if(!g->child && (!PthreadGuestStack(&stack,&size) || !Common::GuestMemory::Valid(stack,size))) return "AGC_SET_FLIP_STACK_UNPROVEN";
 const Caller caller{g,g->rendezvous_guest,g->thread->CurrentFrame,PthreadCurrentToken(),g->rendezvous_guest->incarnation,g->hle_calls,g->active_fiber_guest,rsp,stack,size,g->child};
 const auto acknowledged=[&](const RendezvousExclusive& rendezvous) {
  if(!caller.token || !caller.incarnation || !rendezvous.generation || !rendezvous.held || caller.participant->token!=caller.token || caller.participant->incarnation!=caller.incarnation || !caller.participant->available.load(std::memory_order_acquire)) return false;
  for(const auto& m:rendezvous.members) {
   const auto& p=*m.participant;
   if(p.token!=m.token || p.incarnation!=m.incarnation || p.request_incarnation.load(std::memory_order_acquire)!=m.incarnation || p.ack.load(std::memory_order_acquire)!=rendezvous.generation || p.release.load(std::memory_order_acquire)==rendezvous.generation) return false;
  }
  return true;
 };
 const auto with_authority=[&](const RendezvousExclusive& rendezvous,bool prepared,C scan_ns,C scan_count,const std::function<const char*()>& effect) -> const char* {
  if(!acknowledged(rendezvous)) return "AGC_SET_FLIP_ACK_REFUSED";
  const auto guard_deadline=std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(2));
  std::unique_lock registry(child_registry_mutex,std::defer_lock);
  std::optional<M::FiberMemoryGuard> memory;
  constexpr const char* registry_busy="AGC_SET_FLIP_PREPARED_REGISTRY_BUSY";
  constexpr const char* memory_busy="AGC_SET_FLIP_PREPARED_MEMORY_BUSY";
  const auto guard_timeout=[&](const char* busy) {
   if(cp_epoch && (busy==registry_busy || busy==memory_busy) && std::chrono::steady_clock::now()<deadline) {
    // Only GPU preparation ran. Releasing the epoch lets the registry or memory owner finish.
    ++(busy==registry_busy ? prepared_registry_restarts : prepared_memory_restarts);
    return retry_authority.data();
   }
   return busy;
  };
  const char* previous_busy=nullptr;
  for(;;) {
   const char* busy=registry_busy;
   if(registry.try_lock()) {
    memory.emplace(std::try_to_lock);
    if(memory->owns_lock()) {
     if(previous_busy && std::chrono::steady_clock::now()>=guard_deadline) return guard_timeout(previous_busy);
     break;
    }
    busy=memory_busy;
    memory.reset();
    registry.unlock();
   }
   if(!prepared) return retry_authority.data();
   if(!cp_epoch || std::chrono::steady_clock::now()>=guard_deadline) return guard_timeout(busy);
   // Keep the retired data and reservation. Only retry taking the guards.
   previous_busy=busy;
   ++prepared_lock_retries;
   std::this_thread::yield();
   if(std::chrono::steady_clock::now()>=guard_deadline) return guard_timeout(busy);
  }
  if(cp_epoch && pending_child) return prepared ? "AGC_SET_FLIP_PREPARED_CALLER_CHANGED" : retry_authority.data();
  if(!principal_guest || pending_child || caller.state->child!=caller.child || caller.state->call_depth!=1 || caller.state->hle_calls!=caller.sequence || caller.state->active_fiber_guest!=caller.active_fiber || caller.state->exit_requested || !caller.state->stop_reason.empty() || caller.state->rendezvous_guest!=caller.participant) return "AGC_SET_FLIP_CALLER_REFUSED";
  const auto member=[&](const std::shared_ptr<RendezvousParticipant>& p) {
   return p && ((!cp_epoch && p==caller.participant) || std::any_of(rendezvous.members.begin(),rendezvous.members.end(),[&](const auto& m) { return m.participant==p && m.token==p->token && m.incarnation==p->incarnation; }));
  };
  if(!member(principal_guest->rendezvous_guest) || rendezvous.members.size()!=children.size()+size_t(cp_epoch)) return "AGC_SET_FLIP_CALLER_REFUSED";
  for(const auto& [token,child]:children) if(!child->state || !member(child->state->rendezvous_guest)) return "AGC_SET_FLIP_CALLER_REFUSED";
  if(caller.child) {
   const auto it=children.find(caller.token);
   if(it==children.end() || it->second->retired_guest || it->second->exiting_guest || it->second->claimed || !it->second->usable_guest || it->second->state.get()!=caller.state || caller.active_fiber || caller.rsp<it->second->stack || caller.rsp-it->second->stack>=it->second->stack_size) return "AGC_SET_FLIP_CALLER_REFUSED";
  } else {
   if(caller.state!=principal_guest || caller.token!=first_principal_token) return "AGC_SET_FLIP_CALLER_REFUSED";
   principal_stack_guest=caller.stack; principal_stack_size=caller.size;
   if(caller.active_fiber) {
    const auto it=fibers_guest.find(caller.active_fiber);
    if(it==fibers_guest.end() || it->second.runner!=caller.token || it->second.suspended || caller.rsp<it->second.stack || caller.rsp-it->second.stack>=it->second.size) return "AGC_SET_FLIP_FIBER_REFUSED";
   }
  }
  if(caller.participant->context!=caller.state->ctx.get() || caller.participant->thread!=caller.state->thread) return "AGC_SET_FLIP_CALLER_REFUSED";
  if(cp_epoch) {
   if(caller.participant->phase.load(std::memory_order_acquire)!=uint64_t(RendezvousPhase::Parked)) {
    std::snprintf(caller_check.data(),caller_check.size(),"parked");
    return "AGC_SET_FLIP_CALLER_CHANGED";
   }
   // Nothing is published before the last stage: a map or a thread creation by another thread restarts the attempt, which
   // reads the header, the views and the return cell again.
   const uint64_t current_vm=caller.state->vm_generation_guest;
   if(!prepared) attempt_vm=current_vm;
   else if(current_vm!=attempt_vm) { ++prepared_vm_restarts; return retry_authority.data(); }
   if(caller.state->thread->CurrentFrame!=caller.frame) {
    std::snprintf(caller_check.data(),caller_check.size(),"frame");
    return "AGC_SET_FLIP_CALLER_CHANGED";
   }
   if(caller.frame->State.gregs[REG_RSP]!=caller.rsp) {
    std::snprintf(caller_check.data(),caller_check.size(),"rsp");
    return "AGC_SET_FLIP_CALLER_CHANGED";
   }
   uint64_t host=0,actual=0; mach_vm_size_t got=0;
   if(!HlePointer(caller.rsp,sizeof(actual),false,&host) || GuestMachRead(host,sizeof(actual),reinterpret_cast<mach_vm_address_t>(&actual),&got)!=KERN_SUCCESS || got!=sizeof(actual) || actual!=return_address) return "AGC_SET_FLIP_RETURN_CELL_REFUSED";
  }
  const char* branch=nullptr; uint64_t token=0;
  if(const char* error=MembersStable(&branch,&token)) return error;
  {
   if(scanned_members) P::Add(C::FlipMembersRevalidations,1);
   P::ScopedTimer timer(scan_ns,scan_count);
   // x86_model bit 32: the same verdict, the import comparison of an unchanged member memoized (default: MembersEngine).
   if(const char* error=MembersEngineFlip(principal_guest)) return error;
   scanned_members=true;
  }
  return effect();
 };
 const auto output=[&](uint64_t address,uint64_t bytes) -> const char* {
  if(!Common::GuestMemory::Valid(address,bytes)) return "AGC_SET_FLIP_OUTPUT_BOUNDS";
  if(InitCode(address,bytes) || M::DirectAliasesCode(address,bytes,InitCode)) return "AGC_SET_FLIP_OUTPUT_CODE";
  return InventorySetFlip(address,bytes,caller.token,caller.active_fiber);
 };
 const auto protect_views=[&](const std::vector<M::AgcSetFlipView>& views) -> const char* {
  for(const auto& v:views) if(const char* error=output(v.address,v.size)) return error;
  return nullptr;
 };
 const auto output_cell=[&](uint64_t address,uint64_t bytes) -> const char* {
  if(const char* error=output(address,bytes)) return error;
  if(!cp_epoch) return nullptr;
  if(address<rsp+8 && rsp<address+bytes) return "AGC_SET_FLIP_RETURN_CELL_REFUSED";
  const M::FiberProtectedRange cell{rsp,8,"agc_set_flip_return_cell"};
  const long alias=M::DirectAliasEntry(address,bytes,&cell,1);
  if(alias==-2) return "INVENTORY_UNPROVEN";
  return alias>=0 ? "AGC_SET_FLIP_RETURN_CELL_REFUSED" : nullptr;
 };
 const uint64_t header=call.gp[0];
 if(header%8 || !Common::GuestMemory::Valid(header,56)) return "AGC_SET_FLIP_HEADER";
 const auto attempt=[&](const RendezvousExclusive& rendezvous) -> const char* {
  std::vector<M::AgcSetFlipView> header_views,views;
  std::array<uint8_t,56> snapshot{};
  uint64_t packet=0;
  if(const char* error=with_authority(rendezvous,false,C::FlipMembersHeaderViewsNs,C::FlipMembersHeaderViews,[&]() -> const char* {
   if(const char* error=AgcGrowthClaim::Check(header,56)) return error;
   if(const char* error=output_cell(header+16,8)) return error;
   // A page held by another thread (a GPU watch lease served without the guard) is busy: nothing is prepared yet, so retry as
   // a busy guard does, the CP epoch released between attempts. Any other refusal keeps its own name.
   // A live PM4 root on the header page (a DCB submitted just before, still queued behind this command) is busy too.
   bool pm4_busy=false; flip_stage="header_views"; flip_pm4=false;
   if(const char* error=M::AgcSetFlipViews(header,56,false,header_views,&pm4_busy)) { flip_pm4=pm4_busy; if(cp_epoch && (pm4_busy || std::string_view(error)=="AGC_SET_FLIP_OUTPUT_BUSY")) { ++(pm4_busy ? header_pm4_restarts : header_busy_restarts); return retry_authority.data(); } return error; }
   return protect_views(header_views);
  })) return error;
  // These calls can drain/read back GPU work; no R/G is held here.
  flip_stage="header_prepare";
  if(const char* error=M::PrepareSetFlipMemory(header_views)) return error;
  flip_stage="header_publication";
  if(const char* error=with_authority(rendezvous,true,C::FlipMembersHeaderPublicationNs,C::FlipMembersHeaderPublication,[&] {
   if(const char* error=AgcGrowthClaim::Check(header,56)) return error;
   return M::AgcSetFlipHeader(header,[&] { return M::WithSetFlipCpuWrite(header_views,[&] { return M::AgcSetFlipPublication([&]() -> const char* {
    uint64_t host=0;
    if(!HlePointer(header,56,false,&host)) return "AGC_SET_FLIP_HEADER_MAP";
    std::memcpy(snapshot.data(),reinterpret_cast<const void*>(host),snapshot.size());
    return Libs::Graphics::Agc::AgcDcbSetFlipCursorGuest(snapshot,&packet);
   }); }); });
  })) return error;
  flip_packet=packet; flip_stage="output_views";
  const auto outputs=[&]() -> const char* {
   if(const char* error=AgcGrowthClaim::Check(header,56)) return error;
   if(const char* error=AgcGrowthClaim::Check(packet,24)) return error;
   for(const auto& [address,bytes]:{std::pair{header+16,uint64_t(8)},std::pair{packet,uint64_t(24)}}) if(const char* error=output_cell(address,bytes)) return error;
   if(packet<header+56 && header<packet+24) return "AGC_SET_FLIP_HEADER_ALIAS";
   const M::FiberProtectedRange source{header,56,"agc_set_flip_header"};
   const long alias=M::DirectAliasEntry(packet,24,&source,1);
   if(alias==-2) return "INVENTORY_UNPROVEN";
   if(alias>=0) return "AGC_SET_FLIP_HEADER_ALIAS";
   return nullptr;
  };
  if(const char* error=with_authority(rendezvous,true,C::FlipMembersOutputViewsNs,C::FlipMembersOutputViews,[&] {
   return M::AgcSetFlipWrite(header+16,packet,[&]() -> const char* {
    if(const char* error=outputs()) return error;
    if(const char* error=M::AgcSetFlipViews(header,56,false,views,&flip_pm4)) return error;
    if(const char* error=M::AgcSetFlipViews(header+16,8,true,views,&flip_pm4)) return error;
    if(const char* error=M::AgcSetFlipViews(packet,24,true,views,&flip_pm4)) return error;
    return protect_views(views);
   });
  })) return error;
  flip_stage="output_prepare";
  if(const char* error=M::PrepareSetFlipMemory(views)) return error;
  flip_stage="final";
  return with_authority(rendezvous,true,C::FlipMembersFinalNs,C::FlipMembersFinal,[&] {
   return M::AgcSetFlipWrite(header+16,packet,[&]() -> const char* {
    if(const char* error=outputs()) return error;
    std::vector<M::AgcSetFlipView> now;
    if(const char* error=M::AgcSetFlipViews(header,56,false,now,&flip_pm4)) return error;
    if(const char* error=M::AgcSetFlipViews(header+16,8,true,now,&flip_pm4)) return error;
    if(const char* error=M::AgcSetFlipViews(packet,24,true,now,&flip_pm4)) return error;
    if(now!=views) return "AGC_SET_FLIP_CPU_DESTINATION";
    if(const char* error=protect_views(now)) return error;
    return M::WithSetFlipCpuWrite(now,[&] { return M::AgcSetFlipPublication([&]() -> const char* {
     uint64_t host=0;
     if(!HlePointer(header,56,false,&host)) return "AGC_SET_FLIP_HEADER_MAP";
     if(std::memcmp(snapshot.data(),reinterpret_cast<const void*>(host),snapshot.size())!=0) return "AGC_SET_FLIP_HEADER_CHANGED";
     return Libs::Graphics::Agc::AgcDcbSetFlipGuest(header,uint32_t(call.gp[1]),int32_t(uint32_t(call.gp[2])),uint32_t(call.gp[3]),int64_t(call.gp[4]),HlePointer,result);
    }); });
   });
  });
 };
 EpochBlockGuest wait_epoch;
 if(cp_epoch) {
  wait_epoch.Release();
  if(!wait_epoch.Released()) return "AGC_SET_FLIP_EPOCH_RELEASE_REFUSED";
 }
 std::function<const char*(const std::function<const char*()>&)> with_epoch;
 const RendezvousExclusive* active_epoch=caller_epoch;
 if(cp_epoch) with_epoch=[&](const std::function<const char*()>& operation) -> const char* {
  if(std::chrono::steady_clock::now()>=deadline) return "AGC_SET_FLIP_AUTHORITY_BUSY";
  RendezvousExclusive rendezvous;
  rendezvous.members.reserve(kChildPlaces+1);
  if(const char* error=rendezvous.Acquire(true,deadline)) {
   const std::string_view reason=error;
   return reason=="EPOCH_BUSY" || reason=="REGISTRY_BUSY" || reason=="PRIOR_RELEASE_BUSY" || reason=="RENDEZVOUS_ACK_TIMEOUT" ? retry_authority.data() : error;
  }
  if(std::chrono::steady_clock::now()>=deadline) return "AGC_SET_FLIP_AUTHORITY_BUSY";
  active_epoch=&rendezvous;
  const char* error=operation();
  active_epoch=nullptr;
  return error;
 };
 for(;;) {
#if defined(KYTY_FEX_TEST_HOOKS)
  LockOrderCheck(4,"set_flip_neutral_cp");
#endif
  flip_pm4=false;
  const char* error=M::SetFlipMemoryEffectGuest([&] { return attempt(*active_epoch); },M::CommandOriginGuest::SetFlipAgcDcb,with_epoch);
  if(!error || std::string_view(error)!=retry_authority) {
   if(prepared_lock_retries || prepared_registry_restarts || prepared_memory_restarts || prepared_vm_restarts || header_busy_restarts || header_pm4_restarts)
    Trace("AGC_SET_FLIP_PREPARED_LOCK hle=%llu retries=%u result=%s registry_restarts=%u memory_restarts=%u vm_restarts=%u header_busy_restarts=%u header_pm4_restarts=%u",(unsigned long long)caller.sequence,prepared_lock_retries,error ? error : "ready",prepared_registry_restarts,prepared_memory_restarts,prepared_vm_restarts,header_busy_restarts,header_pm4_restarts);
   return error;
  }
  if((caller_epoch && !acknowledged(*caller_epoch)) || g->exit_requested || !g->stop_reason.empty() || std::chrono::steady_clock::now()>=deadline) {
   Trace("AGC_SET_FLIP_AUTHORITY_END hle=%llu stage=%s header_busy_restarts=%u header_pm4_restarts=%u vm_restarts=%u memory_restarts=%u registry_restarts=%u",(unsigned long long)caller.sequence,flip_stage,header_busy_restarts,header_pm4_restarts,prepared_vm_restarts,prepared_memory_restarts,prepared_registry_restarts);
   return "AGC_SET_FLIP_AUTHORITY_BUSY";
  }
  // A PM4 root retires only once the CP has run its submission, and the CP serves this command first at every packet and
  // each served SetFlip cancels a GPU code preparation: leave it 1 ms of work between two attempts.
  if(flip_pm4) std::this_thread::sleep_for(std::chrono::milliseconds(1)); else std::this_thread::yield();
 }
}
// Local publication envelope shared only by SystemEvent8196, HttpEpoll8 and the AvPlayer extended outputs.
const char* OwnedOutputCall(const RendezvousExclusive* authority,uint64_t rsp,uint64_t body,uint64_t output,uint64_t bytes,bool& entered,const std::function<const char*(uint64_t)>& terminal,const std::function<const char*(const char*)>& completed,Libs::LibKernel::Memory::CommandOriginGuest origin,bool yield_epoch) {
 namespace M=Libs::LibKernel::Memory;
 if(!authority) return "SYSTEM_EVENT_AUTHORITY_REFUSED";
 const auto& rendezvous=*authority;
 struct Caller {
  State* state;
  const std::shared_ptr<RendezvousParticipant> participant;
  uint64_t token,incarnation,generation,sequence,active_fiber,rsp,stack,size;
  bool child;
 };
 uint64_t stack=0,size=0;
 if(!g || !epoch_exclusive_guest || epoch_depth_guest || g->call_depth!=1 || !g->rendezvous_guest || g->rendezvous_guest.get()!=rendezvous_current) return "SYSTEM_EVENT_AUTHORITY_REFUSED";
 if(!g->child && (!PthreadGuestStack(&stack,&size) || !Common::GuestMemory::Valid(stack,size))) return "SYSTEM_EVENT_STACK_UNPROVEN";
 const Caller caller{g,g->rendezvous_guest,PthreadCurrentToken(),g->rendezvous_guest->incarnation,rendezvous.generation,g->hle_calls,g->active_fiber_guest,rsp,stack,size,g->child};
 const auto acknowledged=[&] {
  if(!caller.token || !caller.incarnation || !caller.generation || !rendezvous.held || rendezvous.generation!=caller.generation || caller.participant->token!=caller.token || caller.participant->incarnation!=caller.incarnation || !caller.participant->available.load(std::memory_order_acquire)) return false;
  for(const auto& m:rendezvous.members) {
   const auto& p=*m.participant;
   if(p.token!=m.token || p.incarnation!=m.incarnation || p.request_incarnation.load(std::memory_order_acquire)!=m.incarnation || p.ack.load(std::memory_order_acquire)!=caller.generation || p.release.load(std::memory_order_acquire)==caller.generation) return false;
  }
  return true;
 };
 const auto with_authority=[&](const std::function<const char*()>& effect) -> const char* {
  if(!acknowledged()) return "SYSTEM_EVENT_ACK_REFUSED";
  std::unique_lock registry(child_registry_mutex,std::try_to_lock);
  if(!registry.owns_lock()) return "AGC_SET_FLIP_RETRY_AUTHORITY";
  M::FiberMemoryGuard memory(std::try_to_lock);
  if(!memory.owns_lock()) return "AGC_SET_FLIP_RETRY_AUTHORITY";
  if(!principal_guest || pending_child || caller.state->child!=caller.child || caller.state->call_depth!=1 || caller.state->hle_calls!=caller.sequence || caller.state->active_fiber_guest!=caller.active_fiber || caller.state->exit_requested || !caller.state->stop_reason.empty() || caller.state->rendezvous_guest!=caller.participant) return "SYSTEM_EVENT_CALLER_REFUSED";
  const auto member=[&](const std::shared_ptr<RendezvousParticipant>& p) {
   return p && (p==caller.participant || std::any_of(rendezvous.members.begin(),rendezvous.members.end(),[&](const auto& m) { return m.participant==p && m.token==p->token && m.incarnation==p->incarnation; }));
  };
  if(!member(principal_guest->rendezvous_guest) || rendezvous.members.size()!=children.size()) return "SYSTEM_EVENT_CALLER_REFUSED";
  for(const auto& [token,child]:children) if(!child->state || !member(child->state->rendezvous_guest)) return "SYSTEM_EVENT_CALLER_REFUSED";
  if(caller.child) {
   const auto it=children.find(caller.token);
   if(it==children.end() || it->second->retired_guest || it->second->exiting_guest || !it->second->usable_guest || it->second->state.get()!=caller.state || caller.active_fiber || caller.rsp<it->second->stack || caller.rsp-it->second->stack>=it->second->stack_size) return "SYSTEM_EVENT_CALLER_REFUSED";
  } else {
   if(caller.state!=principal_guest || caller.token!=first_principal_token) return "SYSTEM_EVENT_CALLER_REFUSED";
   principal_stack_guest=caller.stack; principal_stack_size=caller.size;
  }
  if(caller.participant->context!=caller.state->ctx.get() || caller.participant->thread!=caller.state->thread) return "SYSTEM_EVENT_CALLER_REFUSED";
  const char* branch=nullptr; uint64_t token=0;
  // A join claim retains this live child; it may finish its event call before join retires it.
  if(const char* error=MembersStable(&branch,&token,true)) return error;
  if(const char* error=MembersEngine(principal_guest)) return error;
  return effect();
 };
 if(!Common::GuestMemory::Valid(output,bytes)) return "SYSTEM_EVENT_BOUNDS";
 const auto body_valid=[&] {
  if(body==caller.state->done) return true;
  if(body==caller.state->error_trap || (body>=caller.state->thunk_page && body-caller.state->thunk_page<ThunkPageSize)) return false;
  for(const auto& r:caller.state->ranges) if(r.live && body>=r.base && body-r.base<r.size) return true;
  return false;
 };
 const auto protected_output=[&](uint64_t address,uint64_t bytes) -> const char* {
  if(!Common::GuestMemory::Valid(address,bytes)) return "SYSTEM_EVENT_BOUNDS";
  if(InitCode(address,bytes) || M::DirectAliasesCode(address,bytes,InitCode)) return "SYSTEM_EVENT_CODE_REFUSED";
  // This neutral inventory has the same OpSystemEvent whole-usable-stack exemption, with explicit caller identity.
  return InventorySetFlip(address,bytes,caller.token,caller.active_fiber);
 };
 const auto output_refused=[&](const char* reason,unsigned pass,uint64_t cursor,int status,const M::VirtualQueryInfo& info) {
  Trace("SYSTEM_EVENT_OUTPUT_REFUSED reason=%s pass=%u origin=%u output=%llx bytes=%llx cursor=%llx query=%d start=%llx end=%llx protection=%x committed=%u direct=%u flexible=%u",reason,pass,unsigned(origin),(unsigned long long)output,(unsigned long long)bytes,(unsigned long long)cursor,status,(unsigned long long)info.start,(unsigned long long)info.end,unsigned(info.protection),unsigned(info.is_committed),unsigned(info.is_direct),unsigned(info.is_flexible));
  return reason;
 };
 const auto validate_output=[&](unsigned pass) -> const char* {
  if(const char* error=protected_output(output,bytes)) return error;
  for(uint64_t current=output;current<output+bytes;) {
   M::VirtualQueryInfo info{};
   const int status=M::KernelVirtualQuery(reinterpret_cast<const void*>(current),0,&info,sizeof(info));
   // CPU_RW is the single bit 0x02 (write implies read, as DecodeMemoryProtection maps it); CheckGuestWrite proves the same bit.
   if(status!=OK || info.start>current || info.end<=current || !info.is_committed || !(info.protection&2) || (info.protection&4)) return output_refused("SYSTEM_EVENT_OUTPUT_QUERY",pass,current,status,info);
   const auto next=std::min(output+bytes,uint64_t(info.end));
   // Private (non-Direct) bytes keep CPU-only rights: 0x02 or 0x03, never GPU or exec bits.
   if(!info.is_direct && ((info.protection&~3) || (!info.is_flexible && !M::PrivateCpuSpan(current,next-current)))) return output_refused("SYSTEM_EVENT_PRIVATE_OUTPUT",pass,current,status,info);
   current=next;
  }
  if(!Common::GuestMemory::Valid(caller.rsp,8) || !body_valid() || (output<caller.rsp+8 && caller.rsp<output+bytes)) return "SYSTEM_EVENT_RETURN_CELL_REFUSED";
  const M::FiberProtectedRange cell{caller.rsp,8,"system_event_return_cell"};
  const long alias=M::DirectAliasEntry(output,bytes,&cell,1);
  if(alias==-2) return "INVENTORY_UNPROVEN";
  return alias>=0 ? "SYSTEM_EVENT_RETURN_CELL_REFUSED" : nullptr;
 };
 const auto attempt=[&]() -> const char* {
  std::vector<M::AgcSetFlipView> views;
  if(const char* error=with_authority([&]() -> const char* {
   if(const char* error=validate_output(1)) return error;
   if(const char* error=M::AgcSetFlipViews(output,bytes,true,views)) return error;
   for(const auto& view:views) if(const char* error=protected_output(view.address,view.size)) return error;
   return nullptr;
  })) return error;
  // CP alone drains/readbacks/invalidates; requester holds only the acknowledged exclusive epoch.
  if(const char* error=M::PrepareSetFlipMemory(views)) return error;
  return with_authority([&]() -> const char* {
   if(const char* error=validate_output(2)) return error;
   std::vector<M::AgcSetFlipView> now;
   if(const char* error=M::AgcSetFlipViews(output,bytes,true,now)) return error;
   if(now!=views) return "SYSTEM_EVENT_OUTPUT_CHANGED";
   for(const auto& view:now) if(const char* error=protected_output(view.address,view.size)) return error;
   uint64_t host=0;
   if(!MemoryInterval(output,bytes,true,&host,true)) return output_refused("SYSTEM_EVENT_OUTPUT_INTERVAL",2,output,OK,M::VirtualQueryInfo{});
   if(!M::CpuDestination(output,host,bytes)) return output_refused("SYSTEM_EVENT_OUTPUT_CPU_DESTINATION",2,output,OK,M::VirtualQueryInfo{});
   return M::WithSetFlipCpuWrite(now,[&] { return M::AgcSetFlipPublication([&]() -> const char* {
    uint64_t return_host=0,actual_body=0; mach_vm_size_t got=0;
    if(!MemoryInterval(caller.rsp,8,true,&return_host,true) || GuestMachRead(return_host,8,reinterpret_cast<mach_vm_address_t>(&actual_body),&got)!=KERN_SUCCESS || got!=8 || actual_body!=body || !body_valid()) return "SYSTEM_EVENT_RETURN_CELL_REFUSED";
    if(!MemoryInterval(output,bytes,true,&host,true)) return "SYSTEM_EVENT_OUTPUT_CHANGED";
    return terminal(host);
   }); });
  });
 };
 const auto deadline=std::chrono::steady_clock::now()+kDiag;
 for(;;) {
#if defined(KYTY_FEX_TEST_HOOKS)
  LockOrderCheck(4,"system_event_neutral_cp");
#endif
  const char* error=M::SetFlipMemoryEffectGuest(attempt,origin,{},yield_epoch);
  const char* completed_error=completed(error);
  if(entered) return completed_error;
  // yield_epoch: a neutral caller never waits under its E; it drops E and retries the whole envelope itself.
  if(!error || std::string_view(error)!="AGC_SET_FLIP_RETRY_AUTHORITY" || yield_epoch) return error ? error : "SYSTEM_EVENT_NATIVE_NOT_ENTERED";
  if(!acknowledged() || g->exit_requested || !g->stop_reason.empty() || std::chrono::steady_clock::now()>=deadline) return "SYSTEM_EVENT_AUTHORITY_BUSY";
  std::this_thread::yield();
 }
}

const char* SystemEventCall(const Import& import,SysvCall& call,const RendezvousExclusive* authority,uint64_t rsp,uint64_t body) {
 namespace M=Libs::LibKernel::Memory;
 Libs::SystemService::SystemServiceEvent local{};
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.rax=0; native.unsupported=nullptr; native.gp[0]=call.gp[0] ? reinterpret_cast<uint64_t>(&local) : 0;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
 };
 if(call.gp[0]==0) { invoke(); call.rax=native.rax; call.unsupported=native.unsupported; return nullptr; }
 bool entered=false,copied=false;
 const char* result=OwnedOutputCall(authority,rsp,body,call.gp[0],sizeof(local),entered,[&](uint64_t host) -> const char* {
    entered=true; invoke();
    if(native.unsupported) return native.unsupported;
    if(int32_t(native.rax)!=OK && int32_t(native.rax)!=Libs::SystemService::SYSTEM_SERVICE_ERROR_NO_EVENT) return "SYSTEM_EVENT_NATIVE_RESULT";
    // Owned copy follows the single native call; a failure stops without retry or invented rollback.
    if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&local),sizeof(local))!=KERN_SUCCESS) return "SYSTEM_EVENT_COPY";
    copied=true; return nullptr;
 },[&](const char* error) -> const char* {
  call.rax=native.rax; call.unsupported=native.unsupported;
  if(!entered) return error;
  return error ? error : copied ? nullptr : "SYSTEM_EVENT_COPY";
 },M::CommandOriginGuest::SetFlipSystemEvent);
 return result;
}

const char* HttpEpollCall(const Import& import,SysvCall& call,const RendezvousExclusive* authority,uint64_t rsp,uint64_t body) {
 namespace H=Libs::Network::Http;
 if(!call.gp[1]) return "HTTP_EPOLL_OUTPUT_NULL";
 if(call.gp[1]%alignof(uint64_t)) return "HTTP_EPOLL_OUTPUT_ALIGNMENT";
 bool entered=false;
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.rax=0; native.unsupported=nullptr;
 const auto fatal=[](const char* reason) -> void { std::fprintf(stderr,"STOP HTTP_EPOLL_FATAL reason=%s resume=0\n",reason); std::fflush(stderr); std::_Exit(77); };
 return OwnedOutputCall(authority,rsp,body,call.gp[1],8,entered,[&](uint64_t host) -> const char* {
  return H::WithHttpEpollContext(int32_t(call.gp[0]),[&]() -> const char* {
   std::lock_guard lock(http_epoll_mutex);
   if(next_http_epoll>=0x90000000ffffffffull) return "HTTP_EPOLL_TOKEN_EXHAUSTED";
   uint64_t token=++next_http_epoll; // Burn even failed tokens; no ABA/reuse.
   H::HttpEpollHandle local=nullptr;
   native.gp[1]=reinterpret_cast<uint64_t>(&local);
   entered=true;
#if defined(KYTY_FEX_TEST_HOOKS)
   NativeEntry(import.dbg_name);
#endif
   HleAdapterCall(import,&native);
   HttpEpollOwner owned(local);
   if(native.unsupported || int32_t(native.rax)!=OK || !owned) fatal("HTTP_EPOLL_NATIVE_RESULT");
#if defined(KYTY_FEX_TEST_HOOKS)
   if(http_epoll_rollback_for_test) { owned.reset(); return "HTTP_EPOLL_TEST_ROLLBACK"; }
#endif
   const bool inserted=http_epolls.emplace(token,HttpEpollEntry{int32_t(call.gp[0]),std::move(owned)}).second;
   if(!inserted) fatal("HTTP_EPOLL_TOKEN_COLLISION");
   if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&token),8)!=KERN_SUCCESS) fatal("HTTP_EPOLL_COPY");
   uint64_t actual=0; mach_vm_size_t got=0;
   if(GuestMachRead(host,8,reinterpret_cast<mach_vm_address_t>(&actual),&got)!=KERN_SUCCESS || got!=8 || actual!=token) fatal("HTTP_EPOLL_READBACK");
   return nullptr;
  });
 },[&](const char* error) -> const char* {
  if(!entered) return error;
  call.rax=native.rax; call.unsupported=native.unsupported;
#if defined(KYTY_FEX_TEST_HOOKS)
  if(error && std::string_view(error)=="HTTP_EPOLL_TEST_ROLLBACK") return error;
#endif
  if(error) fatal(error);
  return nullptr;
 },Libs::LibKernel::Memory::CommandOriginGuest::SetFlipHttpEpoll);
}

const char* AgcFuseHalvesCall(const Import& import,SysvCall& call,const RendezvousExclusive* authority,uint64_t rsp,uint64_t body) {
 namespace M=Libs::LibKernel::Memory;
 using Libs::Graphics::Shader; using Libs::Graphics::ShaderRegister; using Libs::Graphics::ShaderSpecialRegs;
 static_assert(sizeof(Shader)==96 && alignof(Shader)==8 && offsetof(Shader,type)==90 && offsetof(Shader,num_sh_registers)==92 && offsetof(Shader,sh_registers)==32 && offsetof(Shader,specials)==40 && sizeof(ShaderRegister)==8 && alignof(ShaderRegister)==4 && offsetof(ShaderSpecialRegs,vgt_shader_stages_en)==8);
 if(!call.gp[0]) return "AGC_FUSE_DST_NULL";
 if(!call.gp[1]) return "AGC_FUSE_FRONT_NULL";
 if(!call.gp[2]) return "AGC_FUSE_BACK_NULL";
 if(!authority) return "AGC_FUSE_AUTHORITY_REFUSED";
 const auto& rendezvous=*authority;
 struct Caller {
  State* state;
  const std::shared_ptr<RendezvousParticipant> participant;
  uint64_t token,incarnation,generation,sequence,active_fiber,rsp,stack,size;
  bool child;
 };
 uint64_t stack=0,size=0;
 if(!g || !epoch_exclusive_guest || epoch_depth_guest || g->call_depth!=1 || !g->rendezvous_guest || g->rendezvous_guest.get()!=rendezvous_current) return "AGC_FUSE_AUTHORITY_REFUSED";
 if(!g->child && (!PthreadGuestStack(&stack,&size) || !Common::GuestMemory::Valid(stack,size))) return "AGC_FUSE_STACK_UNPROVEN";
 const Caller caller{g,g->rendezvous_guest,PthreadCurrentToken(),g->rendezvous_guest->incarnation,rendezvous.generation,g->hle_calls,g->active_fiber_guest,rsp,stack,size,g->child};
 const auto acknowledged=[&] {
  if(!caller.token || !caller.incarnation || !caller.generation || !rendezvous.held || rendezvous.generation!=caller.generation || caller.participant->token!=caller.token || caller.participant->incarnation!=caller.incarnation || !caller.participant->available.load(std::memory_order_acquire)) return false;
  for(const auto& m:rendezvous.members) {
   const auto& p=*m.participant;
   if(p.token!=m.token || p.incarnation!=m.incarnation || p.request_incarnation.load(std::memory_order_acquire)!=m.incarnation || p.ack.load(std::memory_order_acquire)!=caller.generation || p.release.load(std::memory_order_acquire)==caller.generation) return false;
  }
  return true;
 };
 const auto with_authority=[&](const std::function<const char*()>& effect) -> const char* {
  if(!acknowledged()) return "AGC_FUSE_ACK_REFUSED";
  std::unique_lock registry(child_registry_mutex,std::try_to_lock);
  if(!registry.owns_lock()) return "AGC_SET_FLIP_RETRY_AUTHORITY";
  M::FiberMemoryGuard memory(std::try_to_lock);
  if(!memory.owns_lock()) return "AGC_SET_FLIP_RETRY_AUTHORITY";
  if(!principal_guest || pending_child || caller.state->child!=caller.child || caller.state->call_depth!=1 || caller.state->hle_calls!=caller.sequence || caller.state->active_fiber_guest!=caller.active_fiber || caller.state->exit_requested || !caller.state->stop_reason.empty() || caller.state->rendezvous_guest!=caller.participant) return "AGC_FUSE_CALLER_REFUSED";
  const auto member=[&](const std::shared_ptr<RendezvousParticipant>& p) {
   return p && (p==caller.participant || std::any_of(rendezvous.members.begin(),rendezvous.members.end(),[&](const auto& m) { return m.participant==p && m.token==p->token && m.incarnation==p->incarnation; }));
  };
  if(!member(principal_guest->rendezvous_guest) || rendezvous.members.size()!=children.size()) return "AGC_FUSE_CALLER_REFUSED";
  for(const auto& [token,child]:children) if(!child->state || !member(child->state->rendezvous_guest)) return "AGC_FUSE_CALLER_REFUSED";
  if(caller.child) {
   const auto it=children.find(caller.token);
   if(it==children.end() || it->second->retired_guest || it->second->exiting_guest || !it->second->usable_guest || it->second->state.get()!=caller.state || caller.active_fiber || caller.rsp<it->second->stack || caller.rsp-it->second->stack>=it->second->stack_size) return "AGC_FUSE_CALLER_REFUSED";
  } else {
   if(caller.state!=principal_guest || caller.token!=first_principal_token) return "AGC_FUSE_CALLER_REFUSED";
   principal_stack_guest=caller.stack; principal_stack_size=caller.size;
  }
  if(caller.participant->context!=caller.state->ctx.get() || caller.participant->thread!=caller.state->thread) return "AGC_FUSE_CALLER_REFUSED";
  const char* branch=nullptr; uint64_t token=0;
  // A join claim retains this live child; it may finish its query before join retires it.
  if(const char* error=MembersStable(&branch,&token,true)) return error;
  if(const char* error=MembersEngine(principal_guest)) return error;
  return effect();
 };
 const auto body_valid=[&] {
  if(body==caller.state->done) return true;
  if(body==caller.state->error_trap || (body>=caller.state->thunk_page && body-caller.state->thunk_page<ThunkPageSize)) return false;
  for(const auto& r:caller.state->ranges) if(r.live && body>=r.base && body-r.base<r.size) return true;
  return false;
 };
 // Only copy bytes whose exact logical span and tracker aliases are already retained; no query/TLS/cache access here.
 const auto read=[](uint64_t address,void* destination,uint64_t bytes) {
  mach_vm_size_t got=0;
  return GuestMachRead(Common::GuestMemory::HostAddress(address,bytes),bytes,reinterpret_cast<mach_vm_address_t>(destination),&got)==KERN_SUCCESS && got==bytes;
 };
 bool entered=false,header_copied=false,registers_copied=false; uint64_t register_bytes=0; int result=0;
 const auto attempt=[&]() -> const char* {
  Shader front{},back{},value{}; ShaderSpecialRegs front_special{},back_special{};
  std::array<ShaderRegister,255> front_regs{},back_regs{},merged{};
  std::array<uint8_t,2040> comparison{};
  struct Read { uint64_t address,size; void* snapshot; };
  struct Output { uint64_t address,size,host=0; };
  std::vector<Read> reads;
  const auto collect=[&](const auto& ranges,std::vector<M::AgcSetFlipView>& views) -> const char* {
   for(const auto& r:ranges) if(const char* error=M::AgcSetFlipViews(r.address,r.size,false,views)) return error;
   return nullptr;
  };
  const auto capture=[&](std::initializer_list<Read> phase) -> const char* {
   std::vector<M::AgcSetFlipView> views;
   if(const char* error=with_authority([&] { return collect(phase,views); })) return error;
   if(const char* error=M::PrepareSetFlipMemory(views)) return error;
   if(const char* error=with_authority([&]() -> const char* {
    std::vector<M::AgcSetFlipView> now;
    if(const char* error=collect(phase,now)) return error;
    if(now!=views) return "AGC_FUSE_INPUT_CHANGED";
    return M::WithSetFlipCpuWrite(now,[&] { return M::AgcSetFlipPublication([&]() -> const char* {
     for(const auto& r:phase) if(!read(r.address,r.snapshot,r.size)) return "AGC_FUSE_INPUT";
     return nullptr;
    }); });
   })) return error;
   reads.insert(reads.end(),phase.begin(),phase.end()); return nullptr;
  };
  const auto type_address=[](uint64_t base,uint64_t* address) { if(base>UINT64_MAX-90 || !Common::GuestMemory::Valid(base+90,1)) return false; *address=base+90; return true; };
  uint64_t front_type_at=0,back_type_at=0; uint8_t front_type=0,back_type=0;
  if(!type_address(call.gp[1],&front_type_at)) return "AGC_FUSE_INPUT_BOUNDS";
  if(const char* error=capture({{front_type_at,1,&front_type}})) return error;
  if(front_type==4 || front_type==5) {
   if(!type_address(call.gp[2],&back_type_at)) return "AGC_FUSE_INPUT_BOUNDS";
   if(const char* error=capture({{back_type_at,1,&back_type}})) return error;
  }
  const bool pair=(front_type==4 && back_type==6) || (front_type==5 && back_type==7);
  front.type=front_type; back.type=back_type;
  bool stages=false; uint64_t a_specials=0,b_specials=0,a_regs=0,b_regs=0,a_bytes=0,b_bytes=0,destination=0;
  if(pair) {
   if(const char* error=capture({{call.gp[1],sizeof(front),&front},{call.gp[2],sizeof(back),&back}})) return error;
   if(front.type!=front_type || back.type!=back_type) return "AGC_FUSE_INPUT_CHANGED";
   a_specials=reinterpret_cast<uint64_t>(front.specials); b_specials=reinterpret_cast<uint64_t>(back.specials);
   if(const char* error=capture({{a_specials,16,&front_special},{b_specials,16,&back_special}})) return error;
   stages=((front_special.vgt_shader_stages_en.value^back_special.vgt_shader_stages_en.value)&(front_type==4 ? 1u<<22 : 1u<<21))==0;
   if(stages) {
    a_regs=reinterpret_cast<uint64_t>(front.sh_registers); b_regs=reinterpret_cast<uint64_t>(back.sh_registers);
    a_bytes=uint64_t(front.num_sh_registers)*sizeof(ShaderRegister); b_bytes=uint64_t(back.num_sh_registers)*sizeof(ShaderRegister);
    if(!a_bytes || !b_bytes) return "AGC_FUSE_SHADER_REGISTERS";
    if(const char* error=capture({{a_regs,a_bytes,front_regs.data()},{b_regs,b_bytes,back_regs.data()}})) return error;
    destination=call.gp[3] ? call.gp[3] : b_regs; merged=back_regs;
   }
  }
  std::vector<Output> outputs;
  if(pair) outputs.push_back({call.gp[0],sizeof(value)});
  if(stages) outputs.push_back({destination,b_bytes});
  const auto overlaps=[](uint64_t a,uint64_t n,uint64_t b,uint64_t m) { return a<b+m && b<a+n; };
  const auto protected_output=[&](uint64_t address,uint64_t bytes) -> const char* {
   if(!Common::GuestMemory::Valid(address,bytes)) return "AGC_FUSE_OUTPUT_BOUNDS";
   if(InitCode(address,bytes) || M::DirectAliasesCode(address,bytes,InitCode)) return "AGC_FUSE_CODE_REFUSED";
   return InventorySetFlip(address,bytes,caller.token,caller.active_fiber);
  };
  const auto validate_outputs=[&]() -> const char* {
   for(size_t i=0;i<outputs.size();++i) {
    const auto& out=outputs[i];
    if(const char* error=protected_output(out.address,out.size)) return error;
    if(!M::CheckGuestWrite(out.address,out.size)) return "AGC_FUSE_OUTPUT";
    std::vector<M::FiberProtectedRange> forbidden{{caller.rsp,8,"agc_fuse_return_cell"}};
    // Only exact back-table in-place mutation is represented. Other logical/physical aliases fail before the helper.
    for(const auto& r:reads) if(!(i==1 && !call.gp[3] && r.address==b_regs && r.size==b_bytes)) forbidden.push_back({r.address,r.size,"agc_fuse_input"});
    for(size_t j=0;j<outputs.size();++j) if(i!=j) forbidden.push_back({outputs[j].address,outputs[j].size,"agc_fuse_other_output"});
    for(const auto& r:forbidden) if(overlaps(out.address,out.size,r.address,r.size)) return "AGC_FUSE_ALIAS";
    const long alias=M::DirectAliasEntry(out.address,out.size,forbidden.data(),forbidden.size());
    if(alias==-2) return "INVENTORY_UNPROVEN";
    if(alias>=0) return "AGC_FUSE_ALIAS";
   }
   return nullptr;
  };
  const auto all_views=[&](std::vector<M::AgcSetFlipView>& all,std::vector<M::AgcSetFlipView>& out) -> const char* {
   if(const char* error=collect(reads,all)) return error;
   for(const auto& r:outputs) {
    if(const char* error=M::AgcSetFlipViews(r.address,r.size,true,all)) return error;
    if(const char* error=M::AgcSetFlipViews(r.address,r.size,true,out)) return error;
   }
   return nullptr;
  };
  std::vector<M::AgcSetFlipView> views,output_views;
  if(const char* error=with_authority([&]() -> const char* {
   if(const char* error=validate_outputs()) return error;
   if(const char* error=all_views(views,output_views)) return error;
   for(const auto& v:output_views) if(const char* error=protected_output(v.address,v.size)) return error;
   return nullptr;
  })) return error;
  if(const char* error=M::PrepareSetFlipMemory(views)) return error;
  // This mapper exposes only owned local images with exact modes; even the unused mismatch output is local.
  const std::function<bool(uint64_t,uint64_t,bool,uint64_t*)> map=[&](uint64_t address,uint64_t bytes,bool write,uint64_t* host) {
   const auto match=[&](uint64_t at,uint64_t size,bool mode,void* local) { if(address!=at || bytes!=size || write!=mode) return false; *host=reinterpret_cast<uint64_t>(local); return true; };
   if(match(call.gp[0],sizeof(value),true,&value) || match(call.gp[1],sizeof(front),false,&front) || match(call.gp[2],sizeof(back),false,&back)) return true;
   if(!pair) return false;
   if(match(a_specials,16,false,&front_special) || match(b_specials,16,false,&back_special)) return true;
   if(!stages) return false;
   return match(a_regs,a_bytes,false,front_regs.data()) || match(b_regs,b_bytes,!call.gp[3],call.gp[3] ? back_regs.data() : merged.data()) || (call.gp[3] && match(call.gp[3],b_bytes,true,merged.data()));
  };
  return with_authority([&]() -> const char* {
   if(const char* error=validate_outputs()) return error;
   std::vector<M::AgcSetFlipView> now,out;
   if(const char* error=all_views(now,out)) return error;
   if(now!=views || out!=output_views) return "AGC_FUSE_INPUT_CHANGED";
   for(const auto& v:out) if(const char* error=protected_output(v.address,v.size)) return error;
   for(auto& r:outputs) if(!MemoryInterval(r.address,r.size,true,&r.host,true) || !M::CpuDestination(r.address,r.host,r.size)) return "AGC_FUSE_OUTPUT";
   uint64_t return_host=0;
   if(!body_valid() || !MemoryInterval(caller.rsp,8,true,&return_host,true)) return "AGC_FUSE_RETURN_CELL_REFUSED";
   return M::WithSetFlipCpuWrite(now,[&] { return M::AgcSetFlipPublication([&]() -> const char* {
    for(const auto& r:reads) if(!read(r.address,comparison.data(),r.size) || std::memcmp(comparison.data(),r.snapshot,r.size)!=0) return "AGC_FUSE_INPUT_CHANGED";
    uint64_t actual_body=0; mach_vm_size_t got=0;
    if(GuestMachRead(return_host,8,reinterpret_cast<mach_vm_address_t>(&actual_body),&got)!=KERN_SUCCESS || got!=8 || actual_body!=body) return "AGC_FUSE_RETURN_CELL_REFUSED";
    entered=true;
#if defined(KYTY_FEX_TEST_HOOKS)
    NativeEntry("AgcUnknownFuseShaderHalvesGuest"); // Counts helper entry, not the wrapper or the conditional native core.
#endif
    if(const char* error=Libs::Graphics::Agc::AgcUnknownFuseShaderHalvesGuest(call.gp[0],call.gp[1],call.gp[2],call.gp[3],map,&result)) return error;
    if(result!=(pair && stages ? OK : int32_t(0x8a6c0008u))) return "AGC_FUSE_HELPER_RESULT";
    if(!pair) return nullptr;
    if(value.specials!=back.specials || value.sh_registers!=(stages ? reinterpret_cast<ShaderRegister*>(destination) : back.sh_registers) || value.code!=back.code || value.user_data!=(stages ? nullptr : back.user_data)) return "AGC_FUSE_GUEST_POINTER_RESULT";
    if(stages) {
     if(GuestMachWrite(outputs[1].host,reinterpret_cast<vm_offset_t>(merged.data()),b_bytes)!=KERN_SUCCESS) return "AGC_FUSE_REGISTER_COPY";
     registers_copied=true; register_bytes=b_bytes;
    }
    if(GuestMachWrite(outputs[0].host,reinterpret_cast<vm_offset_t>(&value),sizeof(value))!=KERN_SUCCESS) return "AGC_FUSE_HEADER_COPY";
    header_copied=true; return nullptr;
   }); });
  });
 };
 const auto deadline=std::chrono::steady_clock::now()+kDiag;
 for(;;) {
#if defined(KYTY_FEX_TEST_HOOKS)
  LockOrderCheck(4,"agc_fuse_halves_neutral_cp");
#endif
  const char* error=M::SetFlipMemoryEffectGuest(attempt,M::CommandOriginGuest::SetFlipAgcFuseHalves);
  if(entered) {
   SetSysvResult(&call,result); call.unsupported=nullptr;
   return error;
  }
  if(!error || std::string_view(error)!="AGC_SET_FLIP_RETRY_AUTHORITY") return error ? error : "AGC_FUSE_HELPER_NOT_ENTERED";
  if(!acknowledged() || g->exit_requested || !g->stop_reason.empty() || std::chrono::steady_clock::now()>=deadline) return "AGC_FUSE_AUTHORITY_BUSY";
  std::this_thread::yield();
 }
}

const char* AgcFusedSizeCall(const Import& import,SysvCall& call,const RendezvousExclusive* authority,uint64_t rsp,uint64_t body) {
 namespace M=Libs::LibKernel::Memory;
 using Libs::Graphics::Shader; using Libs::Graphics::ShaderRegister; using Libs::Graphics::SizeAlign;
 static_assert(sizeof(Shader)==96 && alignof(Shader)==8 && offsetof(Shader,type)==90 && offsetof(Shader,num_sh_registers)==92 && sizeof(ShaderRegister)==8 && alignof(ShaderRegister)==4 && sizeof(SizeAlign)==16 && alignof(SizeAlign)==8 && offsetof(SizeAlign,m_size)==0 && offsetof(SizeAlign,m_align)==8);
 if(!call.gp[0]) return "AGC_FUSED_SIZE_DST_NULL";
 if(!call.gp[1]) return "AGC_FUSED_SIZE_FRONT_NULL";
 if(!call.gp[2]) return "AGC_FUSED_SIZE_BACK_NULL";
 if(!authority) return "AGC_FUSED_SIZE_AUTHORITY_REFUSED";
 const auto& rendezvous=*authority;
 Shader front{},back{}; SizeAlign value{};
 SysvCall native=call; native.memory_base=0; native.guest_args=false; native.rax=0; native.unsupported=nullptr; native.gp[0]=reinterpret_cast<uint64_t>(&value); native.gp[1]=reinterpret_cast<uint64_t>(&front); native.gp[2]=reinterpret_cast<uint64_t>(&back);
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  HleAdapterCall(import,&native);
 };
 struct Caller {
  State* state;
  const std::shared_ptr<RendezvousParticipant> participant;
  uint64_t token,incarnation,generation,sequence,active_fiber,rsp,stack,size;
  bool child;
 };
 uint64_t stack=0,size=0;
 if(!g || !epoch_exclusive_guest || epoch_depth_guest || g->call_depth!=1 || !g->rendezvous_guest || g->rendezvous_guest.get()!=rendezvous_current) return "AGC_FUSED_SIZE_AUTHORITY_REFUSED";
 if(!g->child && (!PthreadGuestStack(&stack,&size) || !Common::GuestMemory::Valid(stack,size))) return "AGC_FUSED_SIZE_STACK_UNPROVEN";
 const Caller caller{g,g->rendezvous_guest,PthreadCurrentToken(),g->rendezvous_guest->incarnation,rendezvous.generation,g->hle_calls,g->active_fiber_guest,rsp,stack,size,g->child};
 const auto acknowledged=[&] {
  if(!caller.token || !caller.incarnation || !caller.generation || !rendezvous.held || rendezvous.generation!=caller.generation || caller.participant->token!=caller.token || caller.participant->incarnation!=caller.incarnation || !caller.participant->available.load(std::memory_order_acquire)) return false;
  for(const auto& m:rendezvous.members) {
   const auto& p=*m.participant;
   if(p.token!=m.token || p.incarnation!=m.incarnation || p.request_incarnation.load(std::memory_order_acquire)!=m.incarnation || p.ack.load(std::memory_order_acquire)!=caller.generation || p.release.load(std::memory_order_acquire)==caller.generation) return false;
  }
  return true;
 };
 const auto with_authority=[&](const std::function<const char*()>& effect) -> const char* {
  if(!acknowledged()) return "AGC_FUSED_SIZE_ACK_REFUSED";
  std::unique_lock registry(child_registry_mutex,std::try_to_lock);
  if(!registry.owns_lock()) return "AGC_SET_FLIP_RETRY_AUTHORITY";
  M::FiberMemoryGuard memory(std::try_to_lock);
  if(!memory.owns_lock()) return "AGC_SET_FLIP_RETRY_AUTHORITY";
  if(!principal_guest || pending_child || caller.state->child!=caller.child || caller.state->call_depth!=1 || caller.state->hle_calls!=caller.sequence || caller.state->active_fiber_guest!=caller.active_fiber || caller.state->exit_requested || !caller.state->stop_reason.empty() || caller.state->rendezvous_guest!=caller.participant) return "AGC_FUSED_SIZE_CALLER_REFUSED";
  const auto member=[&](const std::shared_ptr<RendezvousParticipant>& p) {
   return p && (p==caller.participant || std::any_of(rendezvous.members.begin(),rendezvous.members.end(),[&](const auto& m) { return m.participant==p && m.token==p->token && m.incarnation==p->incarnation; }));
  };
  if(!member(principal_guest->rendezvous_guest) || rendezvous.members.size()!=children.size()) return "AGC_FUSED_SIZE_CALLER_REFUSED";
  for(const auto& [token,child]:children) if(!child->state || !member(child->state->rendezvous_guest)) return "AGC_FUSED_SIZE_CALLER_REFUSED";
  if(caller.child) {
   const auto it=children.find(caller.token);
   if(it==children.end() || it->second->retired_guest || it->second->exiting_guest || !it->second->usable_guest || it->second->state.get()!=caller.state || caller.active_fiber || caller.rsp<it->second->stack || caller.rsp-it->second->stack>=it->second->stack_size) return "AGC_FUSED_SIZE_CALLER_REFUSED";
  } else {
   if(caller.state!=principal_guest || caller.token!=first_principal_token) return "AGC_FUSED_SIZE_CALLER_REFUSED";
   principal_stack_guest=caller.stack; principal_stack_size=caller.size;
  }
  if(caller.participant->context!=caller.state->ctx.get() || caller.participant->thread!=caller.state->thread) return "AGC_FUSED_SIZE_CALLER_REFUSED";
  const char* branch=nullptr; uint64_t token=0;
  // A join claim retains this live child; it may finish its query before join retires it.
  if(const char* error=MembersStable(&branch,&token,true)) return error;
  if(const char* error=MembersEngine(principal_guest)) return error;
  return effect();
 };
 const auto field_address=[](uint64_t base,size_t offset,uint64_t* address) { if(base>UINT64_MAX-offset || !Common::GuestMemory::Valid(base+offset,1)) return false; *address=base+offset; return true; };
 uint64_t front_type=0,back_type=0;
 if(!field_address(call.gp[1],offsetof(Shader,type),&front_type) || !field_address(call.gp[2],offsetof(Shader,type),&back_type)) return "AGC_FUSED_SIZE_INPUT_BOUNDS";
 const auto body_valid=[&] {
  if(body==caller.state->done) return true;
  if(body==caller.state->error_trap || (body>=caller.state->thunk_page && body-caller.state->thunk_page<ThunkPageSize)) return false;
  for(const auto& r:caller.state->ranges) if(r.live && body>=r.base && body-r.base<r.size) return true;
  return false;
 };
 const auto read=[](uint64_t address,uint8_t* byte) {
  uint64_t host=0; mach_vm_size_t got=0;
  return MemoryInterval(address,1,false,&host,true) && GuestMachRead(host,1,reinterpret_cast<mach_vm_address_t>(byte),&got)==KERN_SUCCESS && got==1;
 };
 const auto protected_output=[&](uint64_t address,uint64_t bytes) -> const char* {
  if(!Common::GuestMemory::Valid(address,bytes)) return "AGC_FUSED_SIZE_OUTPUT_BOUNDS";
  if(InitCode(address,bytes) || M::DirectAliasesCode(address,bytes,InitCode)) return "AGC_FUSED_SIZE_CODE_REFUSED";
  return InventorySetFlip(address,bytes,caller.token,caller.active_fiber);
 };
 const auto validate_output=[&]() -> const char* {
  if(const char* error=protected_output(call.gp[0],sizeof(value))) return error;
  if(!M::CheckGuestWrite(call.gp[0],sizeof(value))) return "AGC_FUSED_SIZE_OUTPUT";
  if(!Common::GuestMemory::Valid(caller.rsp,8) || (call.gp[0]<caller.rsp+8 && caller.rsp<call.gp[0]+sizeof(value))) return "AGC_FUSED_SIZE_RETURN_CELL_REFUSED";
  const M::FiberProtectedRange cell{caller.rsp,8,"agc_fused_size_return_cell"};
  const long alias=M::DirectAliasEntry(call.gp[0],sizeof(value),&cell,1);
  return alias==-2 ? "INVENTORY_UNPROVEN" : alias>=0 ? "AGC_FUSED_SIZE_RETURN_CELL_REFUSED" : nullptr;
 };
 bool entered=false,copied=false,matched=false;
 const auto complete=[&](uint64_t output_host) -> const char* {
  uint64_t return_host=0,actual_body=0; mach_vm_size_t got=0;
  if(!body_valid() || !MemoryInterval(caller.rsp,8,true,&return_host,true) || GuestMachRead(return_host,8,reinterpret_cast<mach_vm_address_t>(&actual_body),&got)!=KERN_SUCCESS || got!=8 || actual_body!=body) return "AGC_FUSED_SIZE_RETURN_CELL_REFUSED";
  entered=true; invoke();
  if(native.unsupported) return native.unsupported;
  if(!matched) return int32_t(native.rax)==int32_t(0x8a6c0008u) ? nullptr : "AGC_FUSED_SIZE_NATIVE_RESULT";
  if(int32_t(native.rax)!=OK) return "AGC_FUSED_SIZE_NATIVE_RESULT";
  if(GuestMachWrite(output_host,reinterpret_cast<vm_offset_t>(&value),sizeof(value))!=KERN_SUCCESS) return "AGC_FUSED_SIZE_COPY";
  copied=true; return nullptr;
 };
 const auto attempt=[&]() -> const char* {
  front={}; back={}; value={}; matched=false;
  std::vector<M::AgcSetFlipView> types;
  const auto type_views=[&](std::vector<M::AgcSetFlipView>& views) -> const char* {
   if(const char* error=M::AgcSetFlipViews(front_type,1,false,views)) return error;
   return M::AgcSetFlipViews(back_type,1,false,views);
  };
  if(const char* error=with_authority([&] { return type_views(types); })) return error;
  if(const char* error=M::PrepareSetFlipMemory(types)) return error;
  if(const char* error=with_authority([&]() -> const char* {
   std::vector<M::AgcSetFlipView> now;
   if(const char* error=type_views(now)) return error;
   if(now!=types) return "AGC_FUSED_SIZE_INPUT_CHANGED";
   return M::WithSetFlipCpuWrite(now,[&] { return M::AgcSetFlipPublication([&]() -> const char* {
    if(!read(front_type,&front.type) || !read(back_type,&back.type)) return "AGC_FUSED_SIZE_INPUT";
    matched=(front.type==4 && back.type==6) || (front.type==5 && back.type==7);
    // Native mismatch consumes no count or output, including a nonNULL inaccessible output.
    return matched ? nullptr : complete(0);
   }); });
  })) return error;
  if(entered) return nullptr;
  uint64_t count_address=0;
  if(!field_address(call.gp[2],offsetof(Shader,num_sh_registers),&count_address)) return "AGC_FUSED_SIZE_INPUT_BOUNDS";
  std::vector<M::AgcSetFlipView> views,outputs;
  const auto all_views=[&](std::vector<M::AgcSetFlipView>& all,std::vector<M::AgcSetFlipView>& out) -> const char* {
   if(const char* error=type_views(all)) return error;
   if(const char* error=M::AgcSetFlipViews(count_address,1,false,all)) return error;
   if(const char* error=M::AgcSetFlipViews(call.gp[0],sizeof(value),true,all)) return error;
   return M::AgcSetFlipViews(call.gp[0],sizeof(value),true,out);
  };
  if(const char* error=with_authority([&]() -> const char* {
   if(const char* error=validate_output()) return error;
   if(const char* error=all_views(views,outputs)) return error;
   for(const auto& view:outputs) if(const char* error=protected_output(view.address,view.size)) return error;
   return nullptr;
  })) return error;
  if(const char* error=M::PrepareSetFlipMemory(views)) return error;
  return with_authority([&]() -> const char* {
   if(const char* error=validate_output()) return error;
   std::vector<M::AgcSetFlipView> now,out;
   if(const char* error=all_views(now,out)) return error;
   if(now!=views || out!=outputs) return "AGC_FUSED_SIZE_INPUT_CHANGED";
   for(const auto& view:out) if(const char* error=protected_output(view.address,view.size)) return error;
   uint64_t output_host=0;
   if(!MemoryInterval(call.gp[0],sizeof(value),true,&output_host,true) || !M::CpuDestination(call.gp[0],output_host,sizeof(value))) return "AGC_FUSED_SIZE_OUTPUT";
   return M::WithSetFlipCpuWrite(now,[&] { return M::AgcSetFlipPublication([&]() -> const char* {
    uint8_t a=0,b=0;
    if(!read(front_type,&a) || !read(back_type,&b) || a!=front.type || b!=back.type) return "AGC_FUSED_SIZE_INPUT_CHANGED";
    if(!read(count_address,&back.num_sh_registers)) return "AGC_FUSED_SIZE_INPUT";
    if(!MemoryInterval(call.gp[0],sizeof(value),true,&output_host,true)) return "AGC_FUSED_SIZE_OUTPUT";
    return complete(output_host);
   }); });
  });
 };
 const auto deadline=std::chrono::steady_clock::now()+kDiag;
 for(;;) {
#if defined(KYTY_FEX_TEST_HOOKS)
  LockOrderCheck(4,"agc_fused_size_neutral_cp");
#endif
  const char* error=M::SetFlipMemoryEffectGuest(attempt,M::CommandOriginGuest::SetFlipAgcFusedSize);
  call.rax=native.rax; call.unsupported=native.unsupported;
  if(entered) { return error ? error : matched && !copied ? "AGC_FUSED_SIZE_COPY" : nullptr; }
  if(!error || std::string_view(error)!="AGC_SET_FLIP_RETRY_AUTHORITY") return error ? error : "AGC_FUSED_SIZE_NATIVE_NOT_ENTERED";
  if(!acknowledged() || g->exit_requested || !g->stop_reason.empty() || std::chrono::steady_clock::now()>=deadline) return "AGC_FUSED_SIZE_AUTHORITY_BUSY";
  std::this_thread::yield();
 }
}

#endif
const char* InitMemoryEffect(uint64_t address,uint64_t size,bool elf,uint64_t own_page,bool output,const std::function<const char*()>& effect) {
 namespace M=Libs::LibKernel::Memory;
 try {
 if(const auto error=InitContextGuest()) return error;
 if(!size || !Common::GuestMemory::Valid(address,size)) return "INIT_SPAN";
 State* const owner=g;
 const auto* const authority=init_rendezvous;
 const uint64_t self=first_principal_token,generation=authority->generation;
 const auto acknowledged=[&] {
  if(!generation || !authority->held || authority->generation!=generation) return false;
  for(const auto& m:authority->members) {
   const auto& q=*m.participant;
   if(q.token!=m.token || q.incarnation!=m.incarnation || q.request_incarnation.load(std::memory_order_acquire)!=m.incarnation || q.ack.load(std::memory_order_acquire)!=generation || q.release.load(std::memory_order_acquire)==generation) return false;
  }
  return true;
 };
 const auto checked=[&](bool mutate) -> const char* {
  if(!acknowledged()) return "INIT_ACK_REFUSED";
  std::unique_lock registry(child_registry_mutex,std::try_to_lock);
  if(!registry.owns_lock()) return "INIT_REGISTRY_BUSY";
  M::FiberMemoryGuard memory(std::try_to_lock);
  if(!memory.owns_lock()) return init_vm_busy;
  if(principal_guest!=owner || owner->child || !self || pending_child || !create_cells_guest.empty() || !fibers_guest.empty()) return "INIT_MEMBERS_REFUSED";
  const char* branch=nullptr; uint64_t token=0;
  if(const auto error=MembersStable(&branch,&token)) return error;
  if(const auto error=MembersEngine(owner)) return error;
  if(InitCode(address,size) || M::DirectAliasesCode(address,size,InitCode)) return "ACTIVE_CODE_REFUSED";
  std::vector<InventoryEntry> inventory;
  if(const auto error=Inventory(&inventory)) return error;
  std::vector<M::FiberProtectedRange> virtual_ranges,physical_ranges;
  for(const auto& e:inventory) {
   if(!e.resource || !Common::GuestMemory::Valid(e.address,e.size)) return "INVENTORY_UNPROVEN";
   const bool own=own_page && e.cls==3 && e.owner==self && e.address==own_page && e.size==0x4000 && (std::string_view(e.resource)=="main_agc_public_defaults" || std::string_view(e.resource)=="main_agc_internal_defaults" || std::string_view(e.resource)=="main_heap_trace");
   if(own) continue;
   physical_ranges.push_back({e.address,e.size,e.resource});
   const bool stack=output && e.owner==self && (e.cls==1 || (e.cls==4 && std::string_view(e.resource)=="stack_mapping")) && address>=principal_stack_guest && size<=principal_stack_size && address-principal_stack_guest<=principal_stack_size-size;
   if(!stack) virtual_ranges.push_back({e.address,e.size,e.resource});
  }
  if(const auto error=M::CheckInitRanges(address,size,virtual_ranges.data(),virtual_ranges.size())) return error;
  const long alias=M::DirectAliasEntry(address,size,physical_ranges.data(),physical_ranges.size());
  if(alias==-2) return "INVENTORY_UNPROVEN";
  if(alias>=0) return "RESOURCE_OVERLAP_REFUSED";
  if(!M::PrivateCpuSpan(address,size)) return "PRIVATE_OWNERSHIP";
  return mutate ? effect() : nullptr;
 };
  // Only the requester owns E. Each CP attempt releases its locks before the requester can retry.
  const uint64_t first=address & ~uint64_t(0x3fff),extent=((address+size+0x3fff)&~uint64_t(0x3fff))-first;
  return M::RetryVmContention(init_vm_busy,[&]() -> const char* {
   if(const auto error=checked(false)) return error;
   return M::PrivateMemoryEffectGuest(first,extent,[&]() -> const char* {
    if(elf) return Common::Singleton<RuntimeLinker>::Instance()->VisitDataSpan(address,size,[&] { return checked(true); });
    return checked(true);
   });
  },authority->deadline);
 } catch(const std::bad_alloc&) { return "INIT_ALLOCATION_REFUSED"; }
 catch(...) { Trace("STOP INIT_EFFECT_EXCEPTION resume=0"); std::fflush(nullptr); _exit(10); }
}
}
#endif
} // namespace Loader::FexGuest
