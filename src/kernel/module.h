#ifndef EMULATOR_SRC_KERNEL_MODULE_H_
#define EMULATOR_SRC_KERNEL_MODULE_H_

#include "common/abi.h"

#include <cstddef>
#include <cstdint>

#if defined(KYTY_FEX_GUEST)
namespace Loader { struct Program; }
#endif

namespace Libs::LibKernel {

using KernelModule = int32_t;
struct KernelLoadModuleOpt;
struct KernelUnloadModuleOpt;

#pragma pack(push, 1)
struct ModuleInfo {
 uint64_t size;
 uint64_t info[32];
 KernelModule handle;
 uint8_t pad[156];
};

struct ModuleInfoForUnwind {
 uint64_t st_size;
 char name[256];
 uint64_t eh_frame_hdr_addr;
 uint64_t eh_frame_addr;
 uint64_t eh_frame_size;
 uint64_t seg0_addr;
 uint64_t seg0_size;
};
#pragma pack(pop)

static_assert(sizeof(ModuleInfoForUnwind) == 304 && offsetof(ModuleInfo, handle) == 264);

#if defined(KYTY_FEX_GUEST)
[[nodiscard]] int ResolveMainGuestDlsym(const Loader::Program& program, const char* symbol, uint64_t* address);
using UnwindGuestRead = bool (*)(uint64_t address, void* data, size_t size);
// vm_generation is the guest VM generation read before the call; it keys the per-thread memo of successful snapshots.
[[nodiscard]] const char* SnapshotGuestModuleInfoForUnwind(uint64_t addr, int flags, ModuleInfoForUnwind* info, UnwindGuestRead read_guest, uint64_t vm_generation, int* status);
#endif

KernelModule KYTY_SYSV_ABI KernelLoadStartModule(const char* module_file_name, size_t args,
                                                 const void* argp, uint32_t flags,
                                                 const KernelLoadModuleOpt* opt, int* res);
int KYTY_SYSV_ABI KernelStopUnloadModule(KernelModule handle, size_t args, const void* argp,
                                        uint32_t flags, const KernelUnloadModuleOpt* opt,
                                        int* res);

} // namespace Libs::LibKernel

#endif // EMULATOR_SRC_KERNEL_MODULE_H_
