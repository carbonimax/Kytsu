// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "loader/hleAdapter.h"
#include "kernel/pthread.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>
namespace Loader::FexGuest { struct LoaderAuthority; }

namespace Loader::FexGuest {
using PthreadPointer = bool (*)(uint64_t address, uint64_t size, bool write, uint64_t* host);
using PthreadCallback = bool (*)(uint64_t address, bool execute);
using PthreadAlloc = uint64_t (*)(uint64_t size);
#if defined(KYTY_FEX_GUEST)
uint64_t PthreadRegisterGuestThread(Libs::LibKernel::PthreadAttr attr);
void PthreadSelectGuestThread(uint64_t token);
void PthreadRemoveGuestThread(uint64_t token);
uint64_t PthreadGuestSelf();
uint64_t PthreadCurrentToken();
int32_t PthreadCurrentPriority();
#if defined(KYTY_FEX_GUEST)
void ReleaseSuspendedPthreadPins();
#endif
unsigned PthreadOnceWaitersForTest();
bool PthreadSnapshotGuestAttr(uint64_t cell, Libs::LibKernel::PthreadAttr* attr, PthreadPointer pointer);
void PthreadSetGuestStack(uint64_t address, uint64_t size);
#if defined(KYTY_FEX_GUEST)
// why (optional): reason of a false result, set at the failing check (retention-ticket diagnostic witness).
bool PthreadGuestStack(uint64_t* address,uint64_t* size,const char** why=nullptr);
#endif
#if defined(KYTY_FEX_GUEST)
// child-caller PthreadSetaffinity bridge: arg0 is a typed guest thread token, resolved and used under the registry lock until the
// end of the effect; the mask is stored unchanged in the guest mirror attribute. Error (nothing mutated) or nullptr, with
// the mirror mask before and after the effect.
const char* PthreadSetaffinityGuest(SysvCall& call, uint64_t* before, uint64_t* after);
// PthreadSetprio on the same registry: token 0 returns KERNEL_ERROR_ESRCH like native's null thread, nothing resolved;
// another token as above; arg1 low 32 bits stored as the mirror attribute's guest priority, never a host priority.
const char* PthreadSetprioGuest(SysvCall& call, int* before, int* after);
// Acquire the handle registry before child_registry_mutex, as pthread wait preparation does.
std::unique_lock<std::recursive_mutex> LockPthreadRegistry();
// The scheduling helpers require the handle registry lock across the caller's child liveness check.
const char* PthreadGetschedparamLocked(SysvCall& call, bool live, int* policy, Libs::LibKernel::KernelSchedParam* param);
int PthreadSetschedparamLocked(uint64_t token, int policy, const Libs::LibKernel::KernelSchedParam& param);
// PthreadRename on the same registry: token 0 returns KERNEL_ERROR_EINVAL like native's null thread; another token must be
// registered. The caller checks that a non-null name is readable to its NUL; the name is not kept: no guest call reads it
// back (PthreadGetname stays a catalogue refusal).
const char* PthreadRenameGuest(SysvCall& call);
// True until the thread finishes, and always for the calling thread. Takes child_registry_mutex: the caller may hold the handle registry.
bool PthreadGuestThreadLive(uint64_t token);
// True while the token names a registered guest thread (finished but not joined included).
bool PthreadGuestThreadKnown(uint64_t token);
#if defined(KYTY_FEX_TEST_HOOKS)
// Deterministic view of the guest thread registry (count and digest of (token, mirror mask, mirror guest priority) in token order), taken
// under the registry lock: equal before and after a refused call proves no mutation and no insertion.
struct GuestThreadsDigest { uint64_t count, digest; };
GuestThreadsDigest GuestThreadsDigestForTest();
// Mirror mask of a registered token (false when absent), under the registry lock.
bool GuestThreadMaskForTest(uint64_t token, uint64_t* mask);
#endif
#endif
#endif
#if defined(KYTY_FEX_GUEST)
// The main entry still stops on a pending destructor; child threads run them through PthreadTlsNextDestructor.
const char* PthreadTlsExitRefusal();
// From index on, clears the next live non-NULL value that has a destructor and returns both; the caller runs it outside the registry lock.
bool PthreadTlsNextDestructor(size_t& index,size_t& limit,uint64_t& destructor,uint64_t& value);
#endif
#if defined(KYTY_FEX_GUEST)
struct LoaderPthreadEntry { uint64_t host,guest; unsigned kind,users; bool live; bool operator==(const LoaderPthreadEntry&) const=default; };
struct LoaderPthreadSnapshot { std::vector<LoaderPthreadEntry> entries; };
const char* BeginLoaderPthread(const LoaderAuthority& authority,LoaderPthreadSnapshot& before);
const char* VerifyLoaderPthread(const LoaderAuthority& authority,const LoaderPthreadSnapshot& before,const std::vector<uint64_t>& pages,uint64_t mutex_prefix);
#endif
const char* PthreadContractClass(const std::string& name);
const char* PthreadContractDirection(const std::string& name);
struct PthreadCallbackLocks {
 // shortcut: bound acquisitions before native entry; increase if a callback needs more than 64 live levels.
 struct Acquisition {
  uint64_t native;
  bool rwlock;
  bool operator==(const Acquisition&) const=default;
 };
 std::array<Acquisition,64> held{};
 size_t count=0;
 PthreadCallbackLocks()=default;
 PthreadCallbackLocks(const PthreadCallbackLocks&)=delete;
 PthreadCallbackLocks& operator=(const PthreadCallbackLocks&)=delete;
 ~PthreadCallbackLocks() noexcept;
};
// Returns false only for an import outside the explicit pthread contract; error stops before resuming the guest.
bool PthreadCall(const std::string& name, uint64_t function, HleAdapterFn adapter, SysvCall& call, PthreadPointer pointer, PthreadCallback callback, PthreadAlloc alloc, const char** error, PthreadCallbackLocks* once_locks=nullptr);
// Synthetic witness only: publish unconverted native handles, never enabled by the real frontend path.
void PthreadRawHandlesForTest(bool enabled);
void PthreadPrefixMutationForTest(unsigned direction);
// Thread model (fex/threadModel.inc.h): a guest mutex served before E through the token -> native cache that
// PthreadCall fills under the handle registry. Served: the native trylock or unlock returned OK. Eligible: cached, nothing
// done (effect=false, *native set). The other results leave the call to the full path unchanged.
enum class ThreadMutexOp : uint8_t { Lock, Trylock, Unlock };
enum class DirectMutex : uint8_t { Served, Eligible, Suspended, Uncached, Busy, UnlockError };
DirectMutex PthreadMutexDirect(uint64_t token, ThreadMutexOp op, bool effect, uint64_t* native);
uint64_t PthreadMutexCached();
uint64_t PthreadMutexOverflow();
}
