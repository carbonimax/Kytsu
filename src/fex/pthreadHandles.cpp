// SPDX-License-Identifier: GPL-2.0-only
#include "fex/pthreadHandles.h"
#if defined(KYTY_FEX_GUEST) && (defined(KYTY_FEX_GUEST))
#include "fex/fexGuest.h"
#endif
#include "common/guestMemory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <deque>
#include <sched.h>
#include <cctype>
#include <cstddef>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <unordered_map>
#include <vector>
#include <condition_variable>
#include <chrono>
#include <thread>

namespace Loader::FexGuest {
static_assert(offsetof(Libs::LibKernel::KernelSchedParam,sched_priority)==0 && sizeof(Libs::LibKernel::KernelSchedParam::sched_priority)==4, "guest priority is the leading four-byte field");
namespace {
enum class Kind : uint8_t { Mutexattr = 1, Mutex, Condattr, Cond, Rwlockattr, Rwlock, Threadattr };
enum class Op { Init, Use, Destroy };
struct Contract { const char* name; Kind kind; Op op; Kind attr {}; bool pair = false; unsigned buffer = 0; };
// Explicit service list. Thread handles, directed wakeups and thread creation have no contract here.
const Contract contracts[] = {
 {"PthreadAttrInit", Kind::Threadattr, Op::Init},
 {"PthreadAttrDestroy", Kind::Threadattr, Op::Destroy},
 {"PthreadAttrGetaffinity", Kind::Threadattr, Op::Use},
 {"PthreadAttrGetdetachstate", Kind::Threadattr, Op::Use},
 {"PthreadAttrGetguardsize", Kind::Threadattr, Op::Use},
 {"PthreadAttrGetinheritsched", Kind::Threadattr, Op::Use},
 {"PthreadAttrGetschedparam", Kind::Threadattr, Op::Use},
 {"PthreadAttrGetschedpolicy", Kind::Threadattr, Op::Use},
 {"PthreadAttrGetsolosched", Kind::Threadattr, Op::Use},
 {"PthreadAttrGetstack", Kind::Threadattr, Op::Use},
 {"PthreadAttrGetstackaddr", Kind::Threadattr, Op::Use},
 {"PthreadAttrGetstacksize", Kind::Threadattr, Op::Use},
 {"PthreadAttrSetaffinity", Kind::Threadattr, Op::Use},
 {"PthreadAttrSetdetachstate", Kind::Threadattr, Op::Use},
 {"PthreadAttrSetguardsize", Kind::Threadattr, Op::Use},
 {"PthreadAttrSetinheritsched", Kind::Threadattr, Op::Use},
 {"PthreadAttrSetschedparam", Kind::Threadattr, Op::Use},
 {"PthreadAttrSetschedpolicy", Kind::Threadattr, Op::Use},
 {"PthreadAttrSetsolosched", Kind::Threadattr, Op::Use},
 {"PthreadAttrSetstack", Kind::Threadattr, Op::Use},
 {"PthreadAttrSetstackaddr", Kind::Threadattr, Op::Use},
 {"PthreadAttrSetstacksize", Kind::Threadattr, Op::Use},
	{"PthreadMutexattrInit", Kind::Mutexattr, Op::Init}, {"PthreadMutexattrDestroy", Kind::Mutexattr, Op::Destroy},
	{"PthreadMutexattrSettype", Kind::Mutexattr, Op::Use}, {"PthreadMutexattrSetprotocol", Kind::Mutexattr, Op::Use}, {"PthreadMutexattrGetprotocol", Kind::Mutexattr, Op::Use, {}, false, 1},
	{"PthreadMutexInit", Kind::Mutex, Op::Init, Kind::Mutexattr}, {"PthreadMutexDestroy", Kind::Mutex, Op::Destroy},
	{"PthreadMutexLock", Kind::Mutex, Op::Use}, {"PthreadMutexTrylock", Kind::Mutex, Op::Use}, {"PthreadMutexTimedlock", Kind::Mutex, Op::Use}, {"PthreadMutexUnlock", Kind::Mutex, Op::Use},
	{"PthreadCondattrInit", Kind::Condattr, Op::Init}, {"PthreadCondattrDestroy", Kind::Condattr, Op::Destroy}, {"PthreadCondattrSetclock", Kind::Condattr, Op::Use},
	{"PthreadCondInit", Kind::Cond, Op::Init, Kind::Condattr}, {"PthreadCondDestroy", Kind::Cond, Op::Destroy},
	{"PthreadCondSignal", Kind::Cond, Op::Use}, {"PthreadCondBroadcast", Kind::Cond, Op::Use},
	{"PthreadCondWait", Kind::Cond, Op::Use, {}, true}, {"PthreadCondTimedwait", Kind::Cond, Op::Use, {}, true}, {"PthreadCondTimedwaitAbs", Kind::Cond, Op::Use, {}, true, 2},
	{"PthreadRwlockattrInit", Kind::Rwlockattr, Op::Init}, {"PthreadRwlockattrDestroy", Kind::Rwlockattr, Op::Destroy},
	{"PthreadRwlockattrSettype", Kind::Rwlockattr, Op::Use}, {"PthreadRwlockattrGettype", Kind::Rwlockattr, Op::Use, {}, false, 1},
	{"PthreadRwlockInit", Kind::Rwlock, Op::Init, Kind::Rwlockattr}, {"PthreadRwlockDestroy", Kind::Rwlock, Op::Destroy},
	{"PthreadRwlockRdlock", Kind::Rwlock, Op::Use}, {"PthreadRwlockWrlock", Kind::Rwlock, Op::Use}, {"PthreadRwlockUnlock", Kind::Rwlock, Op::Use},
	{"PthreadRwlockTryrdlock", Kind::Rwlock, Op::Use}, {"PthreadRwlockTrywrlock", Kind::Rwlock, Op::Use},
	{"PthreadRwlockTimedrdlock", Kind::Rwlock, Op::Use}, {"PthreadRwlockTimedwrlock", Kind::Rwlock, Op::Use},
	{"pthread_mutexattr_init", Kind::Mutexattr, Op::Init}, {"pthread_mutexattr_destroy", Kind::Mutexattr, Op::Destroy},
	{"pthread_mutexattr_settype", Kind::Mutexattr, Op::Use}, {"pthread_mutexattr_setprotocol", Kind::Mutexattr, Op::Use}, {"pthread_mutexattr_getprotocol", Kind::Mutexattr, Op::Use, {}, false, 1},
	{"pthread_mutex_init", Kind::Mutex, Op::Init, Kind::Mutexattr}, {"pthread_mutex_destroy", Kind::Mutex, Op::Destroy},
	{"pthread_mutex_lock", Kind::Mutex, Op::Use}, {"pthread_mutex_trylock", Kind::Mutex, Op::Use}, {"pthread_mutex_unlock", Kind::Mutex, Op::Use}, {"pthread_mutex_timedlock", Kind::Mutex, Op::Use, {}, false, 1},
	{"pthread_condattr_init", Kind::Condattr, Op::Init}, {"pthread_condattr_destroy", Kind::Condattr, Op::Destroy}, {"pthread_condattr_setclock", Kind::Condattr, Op::Use},
	{"pthread_cond_init", Kind::Cond, Op::Init, Kind::Condattr}, {"pthread_cond_destroy", Kind::Cond, Op::Destroy},
	{"pthread_cond_signal", Kind::Cond, Op::Use}, {"pthread_cond_broadcast", Kind::Cond, Op::Use},
	{"pthread_cond_wait", Kind::Cond, Op::Use, {}, true}, {"pthread_cond_timedwait", Kind::Cond, Op::Use, {}, true, 2},
	{"pthread_rwlock_init", Kind::Rwlock, Op::Init, Kind::Rwlockattr}, {"pthread_rwlock_destroy", Kind::Rwlock, Op::Destroy},
	{"pthread_rwlock_rdlock", Kind::Rwlock, Op::Use}, {"pthread_rwlock_wrlock", Kind::Rwlock, Op::Use}, {"pthread_rwlock_unlock", Kind::Rwlock, Op::Use},
	{"pthread_rwlock_tryrdlock", Kind::Rwlock, Op::Use}, {"pthread_rwlock_trywrlock", Kind::Rwlock, Op::Use}
};
std::string Service(const std::string& name) {
 auto service=name.substr(name.find("::")+2);
 if(service.starts_with("pthread_attr_")) { service.erase(0,13); if(!service.empty()) service[0]=static_cast<char>(std::toupper(static_cast<unsigned char>(service[0]))); service="PthreadAttr"+service; }
 return service;
}
// Contracts whose buffer is an int32 output, not a timespec.
bool ScalarOutput(const std::string& service) { return service=="PthreadRwlockattrGettype" || service=="PthreadMutexattrGetprotocol" || service=="pthread_mutexattr_getprotocol"; }
// The word a native destroy leaves in the cell of an object (kernel/pthread.h).
uint64_t DestroyedWord(Kind kind) { return kind==Kind::Mutex ? Libs::LibKernel::DESTROYED_MUTEX : Libs::LibKernel::DESTROYED_COND_OR_RWLOCK; }
size_t PrefixSize(Kind kind) { return kind == Kind::Mutex || kind == Kind::Cond || kind == Kind::Rwlock ? 256 : 64; }
struct Entry { Kind kind; uint64_t host; uint64_t guest; bool live = true; unsigned users = 0; };
struct NativeCell {
	Libs::LibKernel::PthreadMutexattr mutexattr = nullptr;
	Libs::LibKernel::PthreadMutex mutex = nullptr;
	Libs::LibKernel::PthreadCondattr condattr = nullptr;
	Libs::LibKernel::PthreadCond cond = nullptr;
	Libs::LibKernel::PthreadRwlockattr rwlockattr = nullptr;
	Libs::LibKernel::PthreadRwlock rwlock = nullptr;
 Libs::LibKernel::PthreadAttr threadattr = nullptr;
	void* Address(Kind kind) {
		switch (kind) {
			case Kind::Mutexattr: return &mutexattr;
			case Kind::Mutex: return &mutex;
			case Kind::Condattr: return &condattr;
			case Kind::Cond: return &cond;
			case Kind::Rwlockattr: return &rwlockattr;
			case Kind::Rwlock: return &rwlock;
   case Kind::Threadattr: return &threadattr;
		}
		return nullptr;
	}
};
// Monotone tokens retain provenance; thread-model protects publication and pins native objects during blocking calls.
std::deque<Entry> entries;
struct Key { int host; bool live = true;
#if defined(KYTY_FEX_GUEST)
 uint64_t destructor = 0;
#endif
};
std::deque<Key> keys;
#if defined(KYTY_FEX_GUEST)
// Lock before child_registry_mutex whenever both registries are needed.
std::recursive_mutex registry_mutex;
std::condition_variable_any once_cv;
unsigned once_waiters=0;
std::unordered_map<uint64_t,uint64_t> once_owners;
std::unordered_map<uint64_t, Libs::LibKernel::PthreadAttr> guest_threads;
constexpr uint64_t first_thread=0x6000000000000000ull;
uint64_t next_thread=first_thread;
thread_local uint64_t current_thread=0;
// Stack identity belongs to this host thread; reading it must not contend with guest mutex operations.
thread_local uint64_t current_stack=0,current_stack_size=0;
#endif
bool raw_handles = false;
unsigned prefix_mutant = 0;
// A plain mutex lock first takes the native mutex without waiting, with the exposure of the trylock service; only a lock
// that would wait publishes wait-cell and waits through the unchanged path.
constexpr bool mutex_tryfirst_on=true;
#if defined(KYTY_FEX_GUEST)
void LockRegistry(std::unique_lock<std::recursive_mutex>& lock) { lock.lock(); }
#endif
Entry* Resolve(uint64_t token, Kind kind) {
	for (auto& entry : entries) if (entry.kind == kind && entry.guest == token && entry.live) return &entry;
	return nullptr;
}
#if defined(KYTY_FEX_GUEST)
// Services whose native side drops E while blocked (kernel/pthread.cpp: NativeMutexLock, RwlockLockCooperative, the three
// cond waits): their cells and prefixes stay wait-cell from before the wait until the post-wait guest copy.
bool BlockingPthread(const std::string& service) {
 static constexpr const char* names[]={"PthreadMutexLock","PthreadMutexTimedlock","PthreadCondWait","PthreadCondTimedwait","PthreadCondTimedwaitAbs","PthreadRwlockRdlock","PthreadRwlockWrlock","PthreadRwlockTimedrdlock","PthreadRwlockTimedwrlock","pthread_mutex_lock","pthread_mutex_timedlock","pthread_cond_wait","pthread_cond_timedwait","pthread_rwlock_rdlock","pthread_rwlock_wrlock"};
 return std::any_of(std::begin(names),std::end(names),[&](const char* n) { return service==n; });
}
bool CondWaitPthread(const std::string& service) {
 return service=="PthreadCondWait" || service=="PthreadCondTimedwait" || service=="PthreadCondTimedwaitAbs" ||
        service=="pthread_cond_wait" || service=="pthread_cond_timedwait";
}
#if defined(KYTY_FEX_GUEST)
struct SuspendedPthreadPins {
 bool active=false;
 uint64_t rip=0;
 uint64_t rsp=0;
 std::array<Entry*,2> entries{};
 size_t count=0;
};
thread_local SuspendedPthreadPins suspended_pthread_pins{};
#endif
#endif
bool BoundedString(uint64_t address, PthreadPointer pointer, uint64_t* host) {
	for (unsigned size = 1; size <= 256; ++size) {
		if (!pointer(address, size, false, host)) return false;
		if (reinterpret_cast<const char*>(*host)[size - 1] == '\0') return true;
	}
	return false;
}
// Guest mutex token -> native object, written only under registry_mutex where PthreadCall publishes a mutex cell, read
// without lock by PthreadMutexDirect. A slot keeps its token for the run (a token is a fresh guest allocation the
// emulator never frees); a destroy clears the native, then waits for the direct users of the slot to leave, before the
// adapter frees it. Users and native pair as a seq_cst Dekker: a direct user counts itself, then reads the native.
constexpr bool thread_model_cache_on=true;
struct MutexSlot { std::atomic<uint64_t> token{0},native{0}; std::atomic<uint32_t> users{0}; };
constexpr size_t kMutexSlots=size_t(1)<<15,kMutexProbe=16;
MutexSlot mutex_slots[kMutexSlots];
std::atomic<uint64_t> mutex_cached{0},mutex_overflow{0};
size_t MutexSlotIndex(uint64_t token,size_t step) { return size_t(((token*0x9E3779B97F4A7C15ull)>>49)+step)&(kMutexSlots-1); }
void PublishMutex(uint64_t token,uint64_t native) {
 if(!thread_model_cache_on || raw_handles || token<=Libs::LibKernel::DESTROYED_MUTEX) return;
 for(size_t i=0;i<kMutexProbe;++i) {
  auto& slot=mutex_slots[MutexSlotIndex(token,i)];
  const auto held=slot.token.load(std::memory_order_relaxed);
  if(held==token) { slot.native.store(native,std::memory_order_release); return; }
  if(held==0) {
   if(native==0) return; // a retract of a token never cached
   slot.native.store(native,std::memory_order_relaxed);
   slot.token.store(token,std::memory_order_release);
   mutex_cached.fetch_add(1,std::memory_order_relaxed);
   return;
  }
 }
 if(native!=0) mutex_overflow.fetch_add(1,std::memory_order_relaxed);
}
MutexSlot* FindMutexSlot(uint64_t token) {
 if(token<=Libs::LibKernel::DESTROYED_MUTEX) return nullptr;
 for(size_t i=0;i<kMutexProbe;++i) {
  auto& slot=mutex_slots[MutexSlotIndex(token,i)];
  const auto held=slot.token.load(std::memory_order_acquire);
  if(held==token) return &slot;
  if(held==0) return nullptr;
 }
 return nullptr;
}
// Before a destroy frees the native object: no direct user still holds it, and no new one can find it.
void RetractMutex(uint64_t token) {
 auto* slot=FindMutexSlot(token);
 if(slot==nullptr) return;
 slot->native.store(0,std::memory_order_seq_cst);
 while(slot->users.load(std::memory_order_seq_cst)!=0) std::this_thread::yield();
}
}
DirectMutex PthreadMutexDirect(uint64_t token, ThreadMutexOp op, bool effect, uint64_t* native) {
#if defined(KYTY_FEX_GUEST)
 // As the trylock-first path: a wait suspended for a guest signal keeps its pins and its resume identity.
 if(suspended_pthread_pins.active) return DirectMutex::Suspended;
#endif
 *native=0;
 auto* slot=FindMutexSlot(token);
 if(slot==nullptr) return DirectMutex::Uncached;
 slot->users.fetch_add(1,std::memory_order_seq_cst);
 const auto result=[&] {
  *native=slot->native.load(std::memory_order_seq_cst);
  if(*native==0) return DirectMutex::Uncached;
  if(!effect) return DirectMutex::Eligible; // check mode: the native is no longer pinned once the slot is left
  auto mutex=reinterpret_cast<Libs::LibKernel::PthreadMutex>(*native);
  if(op==ThreadMutexOp::Unlock) return Libs::LibKernel::PthreadMutexUnlock(&mutex)==OK ? DirectMutex::Served : DirectMutex::UnlockError;
  // A lock and a trylock that succeed have the same effect, including a recursive count; a lock that would wait or fail
  // (EBUSY: held or errorcheck self; EAGAIN: recursion limit) takes the full path, which returns its own result.
  return Libs::LibKernel::PthreadMutexTrylock(&mutex)==OK ? DirectMutex::Served : DirectMutex::Busy;
 }();
 slot->users.fetch_sub(1,std::memory_order_release);
 return result;
}
uint64_t PthreadMutexCached() { return mutex_cached.load(std::memory_order_relaxed); }
uint64_t PthreadMutexOverflow() { return mutex_overflow.load(std::memory_order_relaxed); }

#if defined(KYTY_FEX_GUEST)
const char* BeginLoaderPthread(const LoaderAuthority& authority,LoaderPthreadSnapshot& before) {
 if(!LoaderReadHeldGuest(authority)) return "LOADER_INIT_PTHREAD_AUTHORITY";
 std::lock_guard lock(registry_mutex);
 before.entries.clear(); before.entries.reserve(entries.size());
 for(const auto& e:entries) before.entries.push_back({e.host,e.guest,unsigned(e.kind),e.users,e.live});
 return nullptr;
}
const char* VerifyLoaderPthread(const LoaderAuthority& authority,const LoaderPthreadSnapshot& before,const std::vector<uint64_t>& pages,uint64_t mutex_prefix) {
 if(!LoaderReadHeldGuest(authority) || pages.size()!=2) return "LOADER_INIT_PTHREAD_AUTHORITY";
 std::lock_guard lock(registry_mutex);
 if(entries.size()!=before.entries.size()+2) return "LOADER_INIT_PTHREAD_COUNT";
 for(size_t i=0;i<before.entries.size();++i) {
  const auto& e=entries[i];
  if(LoaderPthreadEntry{e.host,e.guest,unsigned(e.kind),e.users,e.live}!=before.entries[i]) return "LOADER_INIT_PTHREAD_OLD_CHANGED";
 }
 const auto& attr=entries[before.entries.size()]; const auto& mutex=entries[before.entries.size()+1];
 if(attr.kind!=Kind::Mutexattr || attr.live || attr.users || !attr.host || mutex.kind!=Kind::Mutex || mutex.guest!=mutex_prefix || !mutex.live || mutex.users || !mutex.host || attr.guest==mutex.guest || attr.guest%0x4000 || mutex.guest%0x4000 || std::count(pages.begin(),pages.end(),attr.guest)!=1 || std::count(pages.begin(),pages.end(),mutex.guest)!=1) return "LOADER_INIT_PTHREAD_PREFIXES";
 return nullptr;
}
#endif
#if defined(KYTY_FEX_GUEST)
uint64_t PthreadRegisterGuestThread(Libs::LibKernel::PthreadAttr attr) {
 std::lock_guard lock(registry_mutex);
 const auto token=++next_thread;
 guest_threads.emplace(token,attr);
 return token;
}
void PthreadSelectGuestThread(uint64_t token) {
 std::lock_guard lock(registry_mutex);
 current_thread=token; current_stack=0; current_stack_size=0;
 const auto found=guest_threads.find(token);
 void* stack=nullptr; size_t size=0;
 if(found!=guest_threads.end() && Libs::LibKernel::PthreadAttrGetstack(&found->second,&stack,&size)==0) { current_stack=reinterpret_cast<uint64_t>(stack); current_stack_size=size; }
}
void PthreadRemoveGuestThread(uint64_t token) { std::lock_guard lock(registry_mutex); guest_threads.erase(token); if(current_thread==token) { current_thread=0; current_stack=0; current_stack_size=0; } }
uint64_t PthreadCurrentToken() { return current_thread; }
int32_t PthreadCurrentPriority() {
 const uint64_t token=current_thread;
 if(token==0) return 700;
 std::lock_guard lock(registry_mutex);
 const auto thread=guest_threads.find(token);
 Libs::LibKernel::KernelSchedParam param {};
 if(thread==guest_threads.end() || Libs::LibKernel::PthreadAttrGetschedparam(&thread->second,&param)!=0) return 700;
 return param.sched_priority;
}
#if defined(KYTY_FEX_GUEST)
void ReleaseSuspendedPthreadPins() {
 if(!suspended_pthread_pins.active) return;
 std::lock_guard lock(registry_mutex);
 for(size_t i=0;i<suspended_pthread_pins.count;++i) {
  if(suspended_pthread_pins.entries[i]!=nullptr) --suspended_pthread_pins.entries[i]->users;
 }
 suspended_pthread_pins={};
}
#endif
unsigned PthreadOnceWaitersForTest() { std::lock_guard lock(registry_mutex); return once_waiters; }
uint64_t PthreadGuestSelf() {
 if(current_thread!=0) return current_thread;
 Libs::LibKernel::PthreadAttr attr=nullptr;
 if(Libs::LibKernel::PthreadAttrInit(&attr)!=0) return 0;
 if(const auto native=Libs::LibKernel::PthreadSelfOrNull(); native!=nullptr && Libs::LibKernel::PthreadAttrGet(native,&attr)!=0) { Libs::LibKernel::PthreadAttrDestroy(&attr); return 0; }
 PthreadSelectGuestThread(PthreadRegisterGuestThread(attr));
 return current_thread;
}
bool PthreadSnapshotGuestAttr(uint64_t cell, Libs::LibKernel::PthreadAttr* attr, PthreadPointer pointer) {
 std::lock_guard lock(registry_mutex);
 uint64_t host=0,token=0;
 if(cell!=0 && (cell%8!=0 || !pointer(cell,8,false,&host))) return false;
 if(cell!=0) std::memcpy(&token,reinterpret_cast<void*>(host),8);
 const auto entry=cell==0 ? nullptr : Resolve(token,Kind::Threadattr);
 if(cell!=0 && entry==nullptr) return false;
 if(Libs::LibKernel::PthreadAttrInit(attr)!=0) return false;
 if(entry!=nullptr) { auto source=reinterpret_cast<Libs::LibKernel::PthreadAttr>(entry->host); if(Libs::LibKernel::PthreadAttrCopyForFex(attr,&source)!=0) { Libs::LibKernel::PthreadAttrDestroy(attr); return false; } }
 return true;
}
#if defined(KYTY_FEX_GUEST)
const char* PthreadSetaffinityGuest(SysvCall& call, uint64_t* before, uint64_t* after) {
 std::lock_guard lock(registry_mutex);
 const auto thread=guest_threads.find(call.gp[0]);
 if(thread==guest_threads.end()) return "pthread thread identity forged or stale";
 Libs::LibKernel::KernelCpumask mask=0;
 if(Libs::LibKernel::PthreadAttrGetaffinity(&thread->second,&mask)!=0) return "pthread thread mirror attribute unreadable";
 *before=mask;
 // Only the guest mirror attribute: the native PthreadSetaffinity would dereference the token as a host Pthread.
 call.rax=static_cast<uint64_t>(static_cast<int64_t>(Libs::LibKernel::PthreadAttrSetaffinity(&thread->second,call.gp[1])));
 mask=0; Libs::LibKernel::PthreadAttrGetaffinity(&thread->second,&mask); *after=mask;
 return nullptr;
}
const char* PthreadSetprioGuest(SysvCall& call, int* before, int* after) {
 if(call.gp[0]==0) { call.rax=static_cast<uint64_t>(static_cast<int64_t>(Libs::LibKernel::KERNEL_ERROR_ESRCH)); return nullptr; }
 std::lock_guard lock(registry_mutex);
 const auto thread=guest_threads.find(call.gp[0]);
 if(thread==guest_threads.end()) return "pthread thread identity forged or stale";
 Libs::LibKernel::KernelSchedParam param {};
 if(Libs::LibKernel::PthreadAttrGetschedparam(&thread->second,&param)!=0) return "pthread thread mirror attribute unreadable";
 *before=param.sched_priority;
 // Native PthreadSetprio stores guest_priority in thread->attr outside Windows; here the guest mirror holds it, the token is never a host Pthread.
 param.sched_priority=static_cast<int32_t>(call.gp[1]);
 call.rax=static_cast<uint64_t>(static_cast<int64_t>(Libs::LibKernel::PthreadAttrSetschedparam(&thread->second,&param)));
 param={}; Libs::LibKernel::PthreadAttrGetschedparam(&thread->second,&param); *after=param.sched_priority;
 return nullptr;
}
std::unique_lock<std::recursive_mutex> LockPthreadRegistry() { return std::unique_lock(registry_mutex); }
const char* PthreadGetschedparamLocked(SysvCall& call, bool live, int* policy, Libs::LibKernel::KernelSchedParam* param) {
 if(call.gp[0]==0) { call.rax=Libs::Posix::POSIX_EINVAL; return nullptr; }
 const auto thread=guest_threads.find(call.gp[0]);
 if(thread==guest_threads.end()) return "pthread thread identity forged or stale";
 if(call.gp[1]==0 || call.gp[2]==0) { call.rax=Libs::Posix::POSIX_EINVAL; return nullptr; }
 if(!live) { call.rax=Libs::Posix::POSIX_ESRCH; return nullptr; }
 if(Libs::LibKernel::PthreadAttrGetschedpolicy(&thread->second,policy)!=0 ||
    Libs::LibKernel::PthreadAttrGetschedparam(&thread->second,param)!=0) return "PTHREAD_GETSCHEDPARAM_MIRROR_UNREADABLE";
 call.rax=0;
 return nullptr;
}
int PthreadSetschedparamLocked(uint64_t token, int policy, const Libs::LibKernel::KernelSchedParam& param) {
 const auto thread=guest_threads.find(token);
 if(thread==guest_threads.end()) return Libs::Posix::POSIX_ESRCH;
 const int result=Libs::LibKernel::PthreadAttrSetschedForFex(&thread->second,policy,param);
 return result==0 ? 0 : Libs::LibKernel::KernelToPosix(result);
}
const char* PthreadRenameGuest(SysvCall& call) {
 if(call.gp[0]==0) { call.rax=static_cast<uint64_t>(static_cast<int64_t>(Libs::LibKernel::KERNEL_ERROR_EINVAL)); return nullptr; }
 std::lock_guard lock(registry_mutex);
 if(!guest_threads.contains(call.gp[0])) return "pthread thread identity forged or stale";
 // shortcut: the name is dropped, not stored in the guest mirror; store it if a guest call ever reads it back.
 call.rax=0;
 return nullptr;
}
bool PthreadGuestThreadKnown(uint64_t token) { std::lock_guard lock(registry_mutex); return guest_threads.contains(token); }
#if defined(KYTY_FEX_TEST_HOOKS)
GuestThreadsDigest GuestThreadsDigestForTest() {
 std::lock_guard lock(registry_mutex);
 std::vector<std::array<uint64_t,3>> rows;
 for(auto& [token,attr]:guest_threads) { Libs::LibKernel::KernelCpumask mask=0; Libs::LibKernel::PthreadAttrGetaffinity(&attr,&mask); Libs::LibKernel::KernelSchedParam param {}; Libs::LibKernel::PthreadAttrGetschedparam(&attr,&param); rows.push_back({token,mask,static_cast<uint32_t>(param.sched_priority)}); }
 std::sort(rows.begin(),rows.end());
 uint64_t digest=0xcbf29ce484222325ull;
 for(const auto& row:rows) for(const uint64_t word:row) for(unsigned i=0;i<8;++i) { digest^=(word>>(8*i)) & 0xff; digest*=0x100000001b3ull; }
 return {rows.size(),digest};
}
bool GuestThreadMaskForTest(uint64_t token, uint64_t* mask) {
 std::lock_guard lock(registry_mutex);
 const auto thread=guest_threads.find(token);
 if(thread==guest_threads.end()) return false;
 Libs::LibKernel::KernelCpumask value=0; Libs::LibKernel::PthreadAttrGetaffinity(&thread->second,&value); *mask=value;
 return true;
}
#endif
#endif
void PthreadSetGuestStack(uint64_t address, uint64_t size) {
 const auto token=PthreadGuestSelf();
 std::lock_guard lock(registry_mutex);
 if(token!=0 && Libs::LibKernel::PthreadAttrSetstack(&guest_threads.at(token),reinterpret_cast<void*>(address),size)==0) { current_stack=address; current_stack_size=size; }
}
#if defined(KYTY_FEX_GUEST)
bool PthreadGuestStack(uint64_t* address,uint64_t* size,const char** why) {
 const auto refuse=[why](const char* reason) { if(why) *why=reason; return false; };
 if(current_thread==0) return refuse("thread_unknown");
 *address=current_stack; *size=current_stack_size;
 return *address!=0 && *size!=0 ? true : refuse("stack_empty");
}
#endif
#endif

#if defined(KYTY_FEX_GUEST)
const char* PthreadTlsExitRefusal() {
 std::lock_guard lock(registry_mutex);
 for(const auto& key:keys) if(key.live && key.destructor!=0 && Libs::LibKernel::PthreadGetspecific(key.host)!=nullptr) return "TLS_DESTRUCTOR_EXECUTION_CLOSED";
 return nullptr;
}
bool PthreadTlsNextDestructor(size_t& index,size_t& limit,uint64_t& destructor,uint64_t& value) {
 std::lock_guard lock(registry_mutex);
 if(limit==SIZE_MAX) limit=keys.size(); // keys created during this pass wait for the next one
 for(;index<limit && index<keys.size();++index) {
  const auto& key=keys[index];
  void* const current=key.live && key.destructor!=0 ? Libs::LibKernel::PthreadGetspecific(key.host) : nullptr;
  if(current==nullptr) continue;
  Libs::LibKernel::PthreadSetspecific(key.host,nullptr);
  destructor=key.destructor; value=reinterpret_cast<uint64_t>(current);
  return true;
 }
 return false;
}
#endif

const char* PthreadContractClass(const std::string& name) {
 const auto sep = name.find("::");
 if (sep == std::string::npos || (name.substr(0, sep) != "LibKernel" && name.substr(0, sep) != "Posix")) return nullptr;
 const auto service = Service(name);
 #if defined(KYTY_FEX_GUEST)
 if(service=="PthreadSelf" || service=="pthread_self" || service=="PthreadAttrGet" || service=="pthread_attr_get_np") return "handle";
#endif
 if (service == "pthread_once") return "callback";
 for (const char* key : {"PthreadKeyCreate", "PthreadKeyDelete", "PthreadSetspecific", "PthreadGetspecific", "pthread_key_create", "pthread_key_delete", "pthread_setspecific", "pthread_getspecific"}) if (service == key) return "handle";
 const auto found = std::find_if(std::begin(contracts), std::end(contracts), [&](const auto& value) { return service == value.name; });
 return found == std::end(contracts) ? nullptr : "handle";
}

const char* PthreadContractDirection(const std::string& name) {
 if(name.ends_with("PthreadSelf") || name.ends_with("pthread_self")) return "return_typed_guest_thread_identity";
 if(name.ends_with("PthreadAttrGet") || name.ends_with("pthread_attr_get_np")) return "input_thread_identity_inout_live_attribute";
 if (name.ends_with("pthread_once")) return "inout_cell_input_callback";
#if !defined(KYTY_FEX_GUEST)
 if (name.ends_with("Getspecific") || name.ends_with("getspecific")) return "input_key_return_guest_va";
 if (name.ends_with("Setspecific") || name.ends_with("setspecific")) return "input_key_input_guest_va_retained";
#endif
#if defined(KYTY_FEX_GUEST)
 if (name.ends_with("KeyCreate") || name.ends_with("key_create")) return "output_key_input_guest_destructor_called_at_child_exit";
 if (name.ends_with("Getspecific") || name.ends_with("getspecific")) return "input_key_return_opaque_value";
 if (name.ends_with("Setspecific") || name.ends_with("setspecific")) return "input_key_input_opaque_value";
#endif
 if (name.ends_with("KeyCreate") || name.ends_with("key_create")) return "output_key_input_null_destructor";
 if (name.ends_with("KeyDelete") || name.ends_with("key_delete")) return "input_key_invalidate";
 const auto service = Service(name);
 const auto found = std::find_if(std::begin(contracts), std::end(contracts), [&](const auto& value) { return service == value.name; });
 if (found == std::end(contracts)) return "unknown";
 if(found->kind==Kind::Threadattr) {
  if(service=="PthreadAttrSetstack" || service=="PthreadAttrSetstackaddr") return "inout_handle_input_guest_stack_retained_caller_owned";
  if(service.starts_with("PthreadAttrGet")) return "input_handle_output_scalar_or_guest_stack_and_extent";
  if(found->op==Op::Init) return "output_live_typed_handle_cell_and_64_byte_reserved_mirror";
 }
 if (found->op == Op::Init) return "output_handle_cell_input_optional_attribute_and_name";
 if (found->op == Op::Destroy) return "inout_handle_cell_invalidate";
 if (ScalarOutput(service)) return "inout_handle_output_int32";
 if (found->buffer != 0) return "inout_handle_input_timespec";
 if (found->pair) return "inout_cond_inout_mutex_input_scalar_timeout_if_present";
 return "inout_handle_input_scalars_if_present";
}

void PthreadRawHandlesForTest(bool enabled) { raw_handles = enabled; }
void PthreadPrefixMutationForTest(unsigned direction) { prefix_mutant = direction; }

PthreadCallbackLocks::~PthreadCallbackLocks() noexcept {
 while(count) {
  const auto acquisition=held[--count];
  try {
   if(acquisition.rwlock) {
    auto lock=reinterpret_cast<Libs::LibKernel::PthreadRwlock>(acquisition.native);
    if(Libs::LibKernel::PthreadRwlockUnlock(&lock)==OK) continue;
   } else {
    auto mutex=reinterpret_cast<Libs::LibKernel::PthreadMutex>(acquisition.native);
    if(Libs::LibKernel::PthreadMutexUnlock(&mutex)==OK) continue;
   }
  } catch(...) {}
  std::fprintf(stderr,"STOP BOOT_ONCE_MUTEX_CLEANUP_FAILED remaining=%zu\n",count);
 }
}

bool PthreadCall(const std::string& name, uint64_t function, HleAdapterFn adapter, SysvCall& call, PthreadPointer pointer, PthreadCallback callback, PthreadAlloc alloc, const char** error, PthreadCallbackLocks* once_locks) {
	const auto sep = name.find("::");
	if (sep == std::string::npos || (name.substr(0, sep) != "LibKernel" && name.substr(0, sep) != "Posix")) return false;
	const auto service = Service(name);
	*error = nullptr;
	const auto fail = [&](const char* text) { *error = text; return true; };
 const bool rwlock_acquire=service=="PthreadRwlockTryrdlock" || service=="PthreadRwlockTrywrlock" || service=="pthread_rwlock_tryrdlock" || service=="pthread_rwlock_trywrlock";
 const bool rwlock_release=service=="PthreadRwlockUnlock" || service=="pthread_rwlock_unlock";
 const bool once_acquire=once_locks && (service=="PthreadMutexTrylock" || service=="pthread_mutex_trylock" || rwlock_acquire);
 const bool once_release=once_locks && (service=="PthreadMutexUnlock" || service=="pthread_mutex_unlock" || rwlock_release);
 if(once_acquire && once_locks->count==once_locks->held.size()) return fail("BOOT_ONCE_MUTEX_CAPACITY");
#if defined(KYTY_FEX_GUEST)
 if(service=="PthreadSelf" || service=="pthread_self") { call.rax=PthreadGuestSelf(); return true; }
 if(service=="PthreadAttrGet" || service=="pthread_attr_get_np") {
  const auto refuse=[&](unsigned code) { call.rax=name.starts_with("Posix::") ? code : static_cast<uint64_t>(static_cast<int64_t>(int32_t(0x80020000u+code))); return true; };
  if(call.gp[0]==0 || call.gp[1]==0) return refuse(22);
  std::lock_guard lock(registry_mutex);
  const auto thread=guest_threads.find(call.gp[0]);
  // Tokens are never reused: one that was issued and is no longer registered names a thread that has gone.
  if(thread==guest_threads.end() && (call.gp[0]<=first_thread || call.gp[0]>next_thread)) return fail("pthread thread identity forged");
  uint64_t host=0,token=0,prefix=0;
  if(call.gp[1]%8!=0 || !pointer(call.gp[1],8,true,&host)) return fail("pthread attribute cell interval/protection rejected");
  std::memcpy(&token,reinterpret_cast<void*>(host),8);
  if(token==0) return refuse(22);
  const auto entry=Resolve(token,Kind::Threadattr);
  if(entry==nullptr || !pointer(token,64,true,&prefix)) return fail("pthread attribute identity forged/stale/type rejected");
  if(thread==guest_threads.end() || !PthreadGuestThreadLive(call.gp[0])) return refuse(3);
  auto attr=reinterpret_cast<Libs::LibKernel::PthreadAttr>(entry->host);
  call.rax=Libs::LibKernel::PthreadAttrCopyForFex(&attr,&thread->second);
  if(name.starts_with("Posix::") && call.rax!=0) call.rax=22;
  if(call.rax==0) std::memcpy(reinterpret_cast<void*>(prefix),attr,64);
  return true;
 }
#endif
	#if defined(KYTY_FEX_GUEST)
 std::unique_lock registry_lock(registry_mutex,std::defer_lock);
 LockRegistry(registry_lock);
#endif
 if (service == "pthread_once") {
		uint64_t host = 0;
		if (!pointer(call.gp[0], 16, true, &host)) return fail("pthread once cell interval/protection rejected");
		int state = 0;
		uint64_t mutex = 0;
		std::memcpy(&state, reinterpret_cast<void*>(host), 4);
		std::memcpy(&mutex, reinterpret_cast<void*>(host + 8), 8);
		if (mutex != 0 && Resolve(mutex, Kind::Mutex) == nullptr) return fail("pthread once embedded mutex provenance rejected");
		const auto routine = raw_handles ? Common::GuestMemory::HostAddress(call.gp[1]) : call.gp[1];
		if (callback == nullptr || !callback(routine, false)) return fail("pthread once callback outside guest executable code");
		if (state == 1) { call.rax = 0; return true; }
		#if defined(KYTY_FEX_GUEST)
  const auto owner=once_owners.find(call.gp[0]);
  if(state==2 && owner!=once_owners.end() && owner->second!=PthreadCurrentToken()) {
   return fail("PTHREAD_ONCE_CONTENDED_UNQUALIFIED");
  }
#endif
  if (state != 0) return fail("pthread once invalid or recursive in-progress state");
#if defined(KYTY_FEX_GUEST)
  once_owners[call.gp[0]]=PthreadCurrentToken();
#endif
		state = 2;
		std::memcpy(reinterpret_cast<void*>(host), &state, 4);
		#if defined(KYTY_FEX_GUEST)
  registry_lock.unlock();
#endif
  const bool completed=callback(routine,true);
#if defined(KYTY_FEX_GUEST)
  registry_lock.lock();
  once_owners.erase(call.gp[0]);
#endif
  if (!completed) {
			if (pointer(call.gp[0], 16, true, &host)) { state = 0; std::memcpy(reinterpret_cast<void*>(host), &state, 4); }
			#if defined(KYTY_FEX_GUEST)
   once_cv.notify_all();
#endif
			return fail("pthread once guest callback stopped");
		}
		  // Recheck after nested HLE: a callback may change guest page protection.
		if (!pointer(call.gp[0], 16, true, &host)) return fail("pthread once cell protection changed by callback");
		state = 1;
		std::memcpy(reinterpret_cast<void*>(host), &state, 4);
#if defined(KYTY_FEX_GUEST)
  once_cv.notify_all();
#endif
		call.rax = 0;
		return true;
	}
	const bool key_create = service == "PthreadKeyCreate" || service == "pthread_key_create";
	const bool key_delete = service == "PthreadKeyDelete" || service == "pthread_key_delete";
	const bool key_set = service == "PthreadSetspecific" || service == "pthread_setspecific";
	const bool key_get = service == "PthreadGetspecific" || service == "pthread_getspecific";
	if (key_create || key_delete || key_set || key_get) {
		uint64_t cell = 0;
		int native = -1;
		Key* key = nullptr;
#if defined(KYTY_FEX_GUEST)
  const auto output=call.gp[0],destructor=call.gp[1];
#endif
		if (key_create) {
			if (!pointer(call.gp[0], 4, true, &cell)) return fail("pthread key cell interval/protection rejected");
#if defined(KYTY_FEX_GUEST)
   if(destructor!=0 && (callback==nullptr || !callback(destructor,false))) return fail("TLS_DESTRUCTOR_CODE_IDENTITY_REJECTED");
#else
			if (call.gp[1] != 0) return fail("pthread TLS destructor requires guest-thread callback contract");
#endif
			if (keys.size() >= 0x3fffffffu) return fail("pthread key token table exhausted");
#if defined(KYTY_FEX_GUEST)
   // Reserve before acquiring the native key; publication cannot then allocate or throw.
   try { keys.push_back({-1,false,destructor}); } catch(const std::bad_alloc&) { call.rax=name.starts_with("Posix::") ? 12 : uint64_t(int64_t(int32_t(0x8002000cu))); return true; }
   call.gp[1]=0; // Guest code identity never becomes a native function pointer.
#endif
			call.gp[0] = reinterpret_cast<uint64_t>(&native);
		} else {
			#if defined(KYTY_FEX_GUEST)
   if(call.gp[0]>UINT32_MAX) return fail("pthread key forged or stale token");
#endif
			const auto token = static_cast<uint32_t>(call.gp[0]);
			const auto index = uint64_t(token) - 0x40000001u;
			if (index >= keys.size() || !keys[index].live) return fail("pthread key forged or stale token");
			key = &keys[index];
			call.gp[0] = static_cast<uint64_t>(key->host);
#if !defined(KYTY_FEX_GUEST)
			if (key_set && call.gp[1] != 0) {
				uint64_t host = 0;
				if (!pointer(call.gp[1], 1, false, &host)) return fail("pthread TLS value interval/protection rejected");
				if (!raw_handles) call.gp[1] = host;
			}
#endif
		}
		adapter(function, &call);
#if defined(KYTY_FEX_GUEST)
  if(key_create) {
   if(call.rax!=0 || call.unsupported!=nullptr || !pointer(output,4,true,&cell)) {
    if(native>=0) Libs::LibKernel::PthreadKeyDelete(native);
    keys.pop_back();
    if(call.unsupported!=nullptr) return fail(call.unsupported);
    if(call.rax==0) return fail("TLS_KEY_PUBLICATION_ROLLED_BACK");
    return true;
   }
   keys.back().host=native; keys.back().live=true;
   const uint32_t token=static_cast<uint32_t>(0x40000000u+keys.size());
   std::memcpy(reinterpret_cast<void*>(cell),&token,4);
   return true;
  }
#endif
		if (call.unsupported != nullptr) return fail(call.unsupported);
#if defined(KYTY_FEX_GUEST)
  if(key_delete && call.rax==0) { key->live=false; key->destructor=0; }
  return true;
#else
		if (key_get && call.rax != 0) {
			const auto base = Common::GuestMemory::base;
			if (call.rax < base) return fail("pthread TLS native return outside guest arena");
			const auto guest = call.rax - base;
			uint64_t host = 0;
			if (!pointer(guest, 1, false, &host) || host != call.rax) return fail("pthread TLS native return interval/protection rejected");
			call.rax = guest;
		} else if (call.rax == 0) {
			if (key_create) {
				keys.push_back({native});
				const uint32_t token = raw_handles ? static_cast<uint32_t>(native) : static_cast<uint32_t>(0x40000000u + keys.size());
				std::memcpy(reinterpret_cast<void*>(cell), &token, 4);
			} else if (key_delete) key->live = false;
		}
		return true;
#endif
	}
	const auto found = std::find_if(std::begin(contracts), std::end(contracts), [&](const auto& value) { return service == value.name; });
	if (found == std::end(contracts)) return false;
	const auto& contract = *found;
 const bool posix_attr_init=name=="Posix::pthread_attr_init";
	Libs::LibKernel::KernelSchedParam sched {};
	uint64_t sched_output = 0;
	struct Cell { uint64_t address = 0, host = 0, token = 0, native = 0, prefix = 0, fresh = 0; NativeCell storage; Entry* entry = nullptr; Kind kind {}; bool publish = false, token_read = false; const char* rejected = "unclassified"; const Entry* rejected_entry = nullptr; };
	std::array<Cell, 2> cells {};
	#if defined(KYTY_FEX_GUEST)
 // A condition may go away while its woken waiters still return: they keep the native object alive.
 if(contract.op==Op::Destroy) { uint64_t host=0,token=0; if(pointer(call.gp[0],8,false,&host)) { std::memcpy(&token,reinterpret_cast<void*>(host),8); if(auto entry=Resolve(token,contract.kind); entry!=nullptr && entry->users!=0 && contract.kind!=Kind::Cond) return fail("pthread object destruction while in use"); } }
#endif
 const bool object = contract.kind == Kind::Mutex || contract.kind == Kind::Cond || contract.kind == Kind::Rwlock;
#if defined(KYTY_FEX_GUEST)
 uint64_t resume_rip=0,resume_rsp=0;
 const bool has_resume_identity=GuestWaitCurrentIdentity(&resume_rip,&resume_rsp);
 if(!has_resume_identity && CondWaitPthread(service) && Libs::LibKernel::HasSuspendedCondWaitForCurrentThread()) {
  return fail("KERNEL_RAISE_EXCEPTION_NESTED_COND_WAIT");
 }
 const bool resuming_suspended=has_resume_identity && object && contract.op==Op::Use && BlockingPthread(service) &&
                                    suspended_pthread_pins.active &&
                                    suspended_pthread_pins.rip==resume_rip &&
                                    suspended_pthread_pins.rsp==resume_rsp;
#else
 constexpr bool resuming_suspended=false;
#endif
 const auto invalid=[&]() { call.rax=name.starts_with("Posix::") ? 22 : static_cast<uint64_t>(static_cast<int64_t>(int32_t(0x80020016u))); return true; };
 // Words that name no object get the native answer here: a destroyed object or a null attribute is EINVAL, and a static
 // initializer never used is destroyed at no cost.
 if(contract.op!=Op::Init && !resuming_suspended) for(unsigned arg=0;arg<(contract.pair ? 2u : 1u);++arg) {
  const auto kind=arg==0 ? contract.kind : Kind::Mutex;
  uint64_t host=0,token=0;
  if(!pointer(call.gp[arg],8,false,&host)) break; // prepare names the refusal
  std::memcpy(&token,reinterpret_cast<void*>(host),8);
  if(object ? token==DestroyedWord(kind) : token==0) return invalid();
  if(object && contract.op==Op::Destroy && (token==0 || (kind==Kind::Mutex && token==Libs::LibKernel::STATIC_ADAPTIVE_MUTEX))) { call.rax=0; return true; }
 }
 const bool protocol_get=service=="PthreadMutexattrGetprotocol" || service=="pthread_mutexattr_getprotocol";
 const bool protocol_set=service=="PthreadMutexattrSetprotocol" || service=="pthread_mutexattr_setprotocol";
 if((protocol_get || protocol_set) && call.gp[0]==0) return invalid();
	const auto prepare = [&](unsigned arg, Kind kind, bool init, bool optional, bool lazy, Cell& cell) {
		if (optional && call.gp[arg] == 0) return true;
		cell.address = call.gp[arg];
		if ((kind==Kind::Threadattr && cell.address%8!=0) || !pointer(cell.address, 8, !optional, &cell.host)) { cell.rejected=kind==Kind::Threadattr && cell.address%8!=0 ? "alignment" : cell.address==0 ? "null_cell" : "cell_interval_or_protection"; return false; }
		std::memcpy(&cell.token, reinterpret_cast<void*>(cell.host), 8);
		if (optional && cell.token == 0) {
			// A null attribute object means the defaults, as a null attribute pointer.
			cell.address = cell.host = call.gp[arg] = 0;
			return true;
		}
		cell.token_read = true;
		cell.kind = kind;
		cell.publish = !optional;
		cell.entry = Resolve(cell.token, kind);
#if defined(KYTY_FEX_GUEST)
		// Destroyed during its suspended wait: the native condition lives until the wait returns, its guest cell may be reused.
		if (resuming_suspended && kind == Kind::Cond && suspended_pthread_pins.count != 0 && !suspended_pthread_pins.entries[0]->live) cell.entry = suspended_pthread_pins.entries[0];
#endif
		if (init) {
   // The first live entry scanned for this token.
   const Entry* live=nullptr;
   if(live==nullptr) for (const auto& entry : entries) if (entry.live && entry.guest == cell.token) { live=&entry; break; }
			if (live != nullptr) {
    // Keep the registry-owned old attribute alive for copied guest tokens.
    if(posix_attr_init && kind==Kind::Threadattr && live->kind==Kind::Threadattr) cell.entry=nullptr;
    else { cell.rejected="live_token"; cell.rejected_entry=live; return false; }
   }
		} else if (cell.entry != nullptr) {
			cell.native = cell.entry->host;
			if (!pointer(cell.entry->guest, PrefixSize(kind), true, &cell.prefix)) { cell.rejected="prefix_interval_or_protection"; return false; }
		} else if (lazy && !once_release && cell.token <= Libs::LibKernel::DESTROYED_MUTEX && cell.token != DestroyedWord(kind)) {
#if defined(KYTY_FEX_GUEST)
   cell.fresh=alloc(16384);
   if(cell.fresh==0 || !pointer(cell.fresh,PrefixSize(kind),true,&cell.prefix)) { cell.rejected="lazy_allocation"; return false; }
   int result=0;
   if(kind==Kind::Mutex) {
    // A null attribute means the defaults; the adaptive static initializer has its own type.
    Libs::LibKernel::PthreadMutexattr attr=nullptr;
    if(cell.token==Libs::LibKernel::STATIC_ADAPTIVE_MUTEX && Libs::LibKernel::PthreadMutexattrInit(&attr)==0) result=Libs::LibKernel::PthreadMutexattrSettype(&attr,4);
    if(result==0) result=Libs::LibKernel::PthreadMutexInit(&cell.storage.mutex,&attr,"FEX-lazy");
    if(attr!=nullptr) Libs::LibKernel::PthreadMutexattrDestroy(&attr);
   }
   else if(kind==Kind::Cond) result=Libs::LibKernel::PthreadCondInit(&cell.storage.cond,nullptr,"FEX-lazy");
   else result=Libs::LibKernel::PthreadRwlockInit(&cell.storage.rwlock,nullptr,"FEX-lazy");
   if(result!=0) { cell.rejected="lazy_native_init"; return false; }
   std::memcpy(&cell.native,cell.storage.Address(kind),8);
   std::memcpy(reinterpret_cast<void*>(cell.prefix),reinterpret_cast<void*>(cell.native),PrefixSize(kind));
   entries.push_back({kind,cell.native,cell.fresh}); cell.entry=&entries.back(); cell.token=cell.fresh;
   std::memcpy(reinterpret_cast<void*>(cell.host),&cell.token,8);
#else
   cell.native=cell.token;
#endif
  }
		else { cell.rejected="unregistered_token"; return false; }

		std::memcpy(cell.storage.Address(kind), &cell.native, 8);
		call.gp[arg] = reinterpret_cast<uint64_t>(cell.storage.Address(kind));
		return true;
	};
	if (!prepare(0, contract.kind, contract.op == Op::Init, false, object && contract.op == Op::Use && !resuming_suspended, cells[0])) {
  if(once_release && cells[0].token_read && !cells[0].entry) return fail(rwlock_release ? "BOOT_MODULE_INIT_RWLOCK_UNLOCK_NOT_OWNED" : "BOOT_ONCE_MUTEX_UNLOCK_NOT_OWNED");
  if(posix_attr_init) {
   const auto& cell=cells[0]; const auto* entry=cell.rejected_entry;
   unsigned thread_aliases=0;
#if defined(KYTY_FEX_GUEST)
   if(entry!=nullptr && entry->kind==Kind::Threadattr) for(const auto& thread:guest_threads) if(reinterpret_cast<uint64_t>(thread.second)==entry->host) ++thread_aliases;
#endif
   static thread_local char diagnostic[768];
   const int saved_errno=errno;
   std::snprintf(diagnostic,sizeof(diagnostic),"pthread cell/provenance rejected (null, protections, type, forged, stale or live reinit) attr_init_diag branch=%s cell=%llx value_known=%u guest_value=%llx registry_match=%u registry_kind=%u registry_live=%u registry_users=%u native_present=%u ownership=%s thread_mirror_aliases=%u cell_origin=untracked native_entered=0 guest_writes=0",cell.rejected,(unsigned long long)cell.address,unsigned(cell.token_read),(unsigned long long)cell.token,unsigned(entry!=nullptr),entry ? unsigned(entry->kind) : 0u,entry ? unsigned(entry->live) : 0u,entry ? entry->users : 0u,unsigned(entry!=nullptr && entry->host!=0),entry ? "registry" : "unobserved",thread_aliases);
   errno=saved_errno;
   return fail(diagnostic);
  }
  // Name the refusing branch: the cell's guest interval or rights (with the HlePointer reason), a live token reinit, ...
  static thread_local char diagnostic[384];
  const int saved_errno=errno;
  const auto& cell=cells[0]; const auto* entry=cell.rejected_entry;
#if defined(KYTY_FEX_GUEST) && (defined(KYTY_FEX_GUEST))
  const char* interval=std::strcmp(cell.rejected,"cell_interval_or_protection")==0 || std::strcmp(cell.rejected,"prefix_interval_or_protection")==0 ? HlePointerRefusal() : "-";
#else
  const char* interval="-";
#endif
  std::snprintf(diagnostic,sizeof(diagnostic),"pthread cell/provenance rejected (null, protections, type, forged, stale or live reinit) branch=%s interval=%s cell=%llx value_known=%u guest_value=%llx live_kind=%d live_users=%u",cell.rejected,interval,(unsigned long long)cell.address,unsigned(cell.token_read),(unsigned long long)cell.token,entry ? int(entry->kind) : -1,entry ? unsigned(entry->users) : 0u);
  errno=saved_errno;
  return fail(diagnostic);
 }
 const PthreadCallbackLocks::Acquisition acquisition{cells[0].native,contract.kind==Kind::Rwlock};
 if(once_locks && (contract.kind==Kind::Mutex || acquisition.rwlock) && contract.op==Op::Destroy) {
  const auto end=once_locks->held.begin()+once_locks->count;
  if(std::find(once_locks->held.begin(),end,acquisition)!=end) return fail("BOOT_CALLBACK_DESTROY_HELD_LOCK");
 }

	if (contract.op == Op::Init && object) {
		if (!prepare(1, contract.attr, false, true, false, cells[1])) return fail("pthread attribute cell/provenance rejected");
		if (name.substr(0, sep) == "LibKernel" && call.gp[2] != 0) {
			uint64_t host = 0;
			if (!BoundedString(call.gp[2], pointer, &host)) return fail("pthread name bounded guest string rejected");
			call.gp[2] = host;
		}
	}
	if (contract.pair && !prepare(1, Kind::Mutex, false, false, !resuming_suspended, cells[1])) return fail("pthread paired mutex cell/provenance rejected");
#if defined(KYTY_FEX_GUEST)
 if(resuming_suspended) {
  size_t matched=0;
  for(const auto& cell:cells) {
   if(cell.entry==nullptr) continue;
   if(matched>=suspended_pthread_pins.count || suspended_pthread_pins.entries[matched]!=cell.entry) {
    return fail("SUSPENDED_WAIT_HANDLE_CHANGED");
   }
   ++matched;
  }
  if(matched!=suspended_pthread_pins.count) return fail("SUSPENDED_WAIT_HANDLE_CHANGED");
 }
#endif
	if (contract.buffer != 0) {
		if (protocol_get && call.gp[contract.buffer] == 0) return invalid();
		uint64_t host = 0;
		const bool output = ScalarOutput(service);
		if (!pointer(call.gp[contract.buffer], output ? 4 : 16, output, &host)) return fail("pthread scalar/timespec pointer rejected");
		call.gp[contract.buffer] = host;
	}
	if (protocol_set && static_cast<uint32_t>(call.gp[1]) > 2) return invalid();
 if (contract.kind==Kind::Threadattr) {
  // Stack values are retained guest VAs, never projected or installed as an arm64 pthread stack.
  const auto is=[&](const char* suffix) { return service==std::string("PthreadAttr")+suffix; };
  const auto value=static_cast<int32_t>(call.gp[1]);
  if((is("Setdetachstate") && value!=0 && value!=1) || (is("Setinheritsched") && value!=0 && value!=4) || (is("Setschedpolicy") && value!=1 && value!=2 && value!=3) || (is("Setsolosched") && value!=0 && value!=1)) return invalid();
  if(is("Setstack") || is("Setstackaddr")) {
   size_t size=call.gp[2];
   if(is("Setstackaddr") && Libs::LibKernel::PthreadAttrGetstacksize(&cells[0].storage.threadattr,&size)!=0) return invalid();
   uint64_t host=0;
   if(size<0x4000) return invalid();
   if(!pointer(call.gp[1],size,true,&host)) return fail("pthread retained guest stack interval/protection rejected");
  }
  if(is("Setstacksize")) {
   if(call.gp[1]<0x4000 || call.gp[1]>=Common::GuestMemory::Domain) return invalid();
   void* address=nullptr;
   if(Libs::LibKernel::PthreadAttrGetstackaddr(&cells[0].storage.threadattr,&address)!=0) return invalid();
   uint64_t host=0;
   if(address!=nullptr && !pointer(reinterpret_cast<uint64_t>(address),call.gp[1],true,&host)) return fail("pthread retained guest stack resized outside interval");
  }
  uint64_t first=0,first_size=0;
  const auto buffer=[&](unsigned arg,uint64_t size,bool write) {
   uint64_t host=0;
   if(call.gp[arg]%(size==4 ? 4 : 8)!=0 || !pointer(call.gp[arg],size,write,&host)) return false;
   // Output cells must not overwrite the handle identity or its reserved mirror.
   if(write && ((host<cells[0].host+8 && cells[0].host<host+size) || (host<cells[0].prefix+64 && cells[0].prefix<host+size))) return false;
   if(first_size!=0 && host<first+first_size && first<host+size) return false;
   first=host; first_size=size; call.gp[arg]=host; return true;
  };
  if(is("Setschedparam")) {
   if(!buffer(1,4,false)) return fail("pthread attr input sched_param rejected");
   std::memcpy(&sched.sched_priority,reinterpret_cast<const void*>(call.gp[1]),4);
   call.gp[1]=reinterpret_cast<uint64_t>(&sched);
  }
  if(service.starts_with("PthreadAttrGet")) {
   const uint64_t size=is("Getaffinity") || is("Getguardsize") || is("Getstack") || is("Getstackaddr") || is("Getstacksize") ? 8 : 4;
   if(!buffer(1,size,true) || (is("Getstack") && !buffer(2,8,true))) return fail("pthread attr output interval/protection/alias rejected");
   if(is("Getschedparam")) { sched_output=call.gp[1]; call.gp[1]=reinterpret_cast<uint64_t>(&sched); }
  }
 }
 try {
	for (auto& cell : cells) if (cell.publish && cell.entry == nullptr) {
		cell.fresh = alloc != nullptr ? alloc(16384) : 0;
		if (cell.fresh == 0 || !pointer(cell.fresh, PrefixSize(cell.kind), true, &cell.prefix)) return fail("pthread guest prefix allocation rejected");
	}
 bool tryfirst_hit_guest=false;
#if defined(KYTY_FEX_GUEST)
 // The steps of the trylock service (prefix copy, pin, registry released, native call under E,
 // no wait-cell); only OK is a hit. A miss (EBUSY: held or errorcheck self; EAGAIN: recursion limit) left the native state
 // unchanged: it drops its pin under the registry and runs the unchanged waiting path below.
 if(mutex_tryfirst_on && (service=="PthreadMutexLock" || service=="pthread_mutex_lock") && once_locks==nullptr && !resuming_suspended && !suspended_pthread_pins.active && cells[0].entry!=nullptr) {
  if(prefix_mutant!=1) std::memcpy(reinterpret_cast<void*>(cells[0].native),reinterpret_cast<void*>(cells[0].prefix),PrefixSize(Kind::Mutex));
  ++cells[0].entry->users; registry_lock.unlock();
  tryfirst_hit_guest=Libs::LibKernel::PthreadMutexTrylock(&cells[0].storage.mutex)==OK;
  if(!tryfirst_hit_guest) { LockRegistry(registry_lock); --cells[0].entry->users; }
 }
#endif
#if defined(KYTY_FEX_GUEST)
 // E shared does not exclude another shared holder. A blocking call revalidates its cells and prefixes and
 // publishes them as wait-cell in one section (child registry, memory guard), keeps them wait-cell through the wait, and does its
 // post-wait copy in one section with a second revalidation, retiring wait-cell there (or on any earlier exit after this point).
 const bool blocking_guest=!tryfirst_hit_guest && object && contract.op==Op::Use && BlockingPthread(service);
 const auto prefix_guest=[&](const Cell& cell) { return cell.entry!=nullptr ? cell.entry->guest : cell.fresh; };
 // Index of the first cell (or its prefix) whose host mapping changed, -1 when both are unchanged.
 const auto revalidate_guest=[&]() {
  for(int i=0;i<int(cells.size());++i) {
   const auto& cell=cells[size_t(i)];
   if(cell.address==0 || (cell.entry!=nullptr && !cell.entry->live)) continue;
   uint64_t host=0;
   if(!pointer(cell.address,8,true,&host) || host!=cell.host) return i;
   if(cell.prefix!=0 && (!pointer(prefix_guest(cell),PrefixSize(cell.kind),true,&host) || host!=cell.prefix)) return i;
  }
  return -1;
 };
 struct RetireGuest { bool armed=false; ~RetireGuest() { if(armed) { WaitSection section; section.Retire(); } } } retire_guest;
 if(blocking_guest) {
  WaitSection section;
  // Named contract stop before the native wait (native_entered=0), not a strict class a refusal: the
  // preparation may already have created a lazy object (native object, published entry, guest prefix and guest cell
  // written) or allocated a fresh prefix, counted here instead of claiming mutated=0.
  if(const int changed=section.Held() ? revalidate_guest() : -1; changed>=0) {
   static thread_local std::string refusal;
   const auto lazy=std::count_if(cells.begin(),cells.end(),[](const Cell& c) { return c.fresh!=0 && c.entry!=nullptr; }),fresh=std::count_if(cells.begin(),cells.end(),[](const Cell& c) { return c.fresh!=0 && c.entry==nullptr; });
   refusal="WAIT_CELL_CHANGED cell="+std::to_string(changed)+" lazy_objects="+std::to_string(lazy)+" fresh_prefixes="+std::to_string(fresh)+" native_entered=0";
   return fail(refusal.c_str());
  }
  section.Publish(cells[0].address,cells[1].address,cells[0].address ? prefix_guest(cells[0]) : 0,cells[1].address ? prefix_guest(cells[1]) : 0);
#if defined(KYTY_FEX_GUEST)
  {
   uint64_t cur_rip=0,cur_rsp=0;
   if(GuestWaitCurrentIdentity(&cur_rip,&cur_rsp) && suspended_pthread_pins.active &&
      suspended_pthread_pins.rip==cur_rip && suspended_pthread_pins.rsp==cur_rsp) {
    section.ClearSuspended();
   }
  }
#endif
  retire_guest.armed=true;
 }
#endif
 size_t once_release_index=0;
 if(once_release) {
  auto i=once_locks->count;
  while(i && once_locks->held[i-1]!=acquisition) --i;
  if(!i) return fail(rwlock_release ? "BOOT_MODULE_INIT_RWLOCK_UNLOCK_NOT_OWNED" : "BOOT_ONCE_MUTEX_UNLOCK_NOT_OWNED");
  once_release_index=i-1;
 }
	// A tryfirst hit already copied, pinned and released the registry.
	for (const auto& cell : cells) if (cell.entry != nullptr && prefix_mutant != 1 && !tryfirst_hit_guest) std::memcpy(reinterpret_cast<void*>(cell.native), reinterpret_cast<void*>(cell.prefix), PrefixSize(cell.kind));
#if defined(KYTY_FEX_GUEST)
 const bool release_registry=object && contract.op==Op::Use;
 // Another thread may destroy the condition once the registry is released.
 std::shared_ptr<Libs::LibKernel::PthreadCondPrivate> cond_alive;
 if(release_registry && contract.kind==Kind::Cond && cells[0].entry!=nullptr && cells[0].entry->live) cond_alive=Libs::LibKernel::PthreadCondKeepAlive(cells[0].storage.cond);
 if(release_registry && !tryfirst_hit_guest) { for(auto& cell:cells) if(cell.entry!=nullptr) ++cell.entry->users; registry_lock.unlock(); }
#endif
#if defined(KYTY_FEX_GUEST) && !defined(KYTY_FEX_GUEST)
 if(service=="PthreadCondWait" || service=="pthread_cond_wait") SetCondWaitHandles(cells[0].address,cells[1].address,cells[0].token,cells[1].token);
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS) && defined(KYTY_FEX_GUEST)
 if(blocking_guest && (service=="PthreadCondWait" || service=="pthread_cond_wait")) CondWaitNativeForTest(cells[0].native,cells[1].native);
#endif
 // Thread model: no direct lock reaches a native object the adapter is about to free (registry held: Destroy).
 if(contract.op==Op::Destroy && contract.kind==Kind::Mutex && cells[0].entry!=nullptr) RetractMutex(cells[0].token);
 if(tryfirst_hit_guest) call.rax=0; // OK in LibKernel and Posix alike
 else adapter(function, &call);
 if(call.rax==0 && !call.unsupported && (once_acquire || once_release)) {
  auto& held=once_locks->held;
  auto& count=once_locks->count;
  if(once_acquire) held[count++]=acquisition;
  else {
   for(size_t j=once_release_index+1;j<count;++j) held[j-1]=held[j];
   --count;
  }
 }
#if defined(KYTY_FEX_GUEST) && !defined(KYTY_FEX_GUEST)
 if(service=="PthreadCondWait" || service=="pthread_cond_wait") SetCondWaitHandles(0,0,0,0);
#endif
#if defined(KYTY_FEX_GUEST)
 if(release_registry) {
  LockRegistry(registry_lock);
#if defined(KYTY_FEX_GUEST)
  const bool wait_interrupted=GuestWaitInterruptedForSignal();
  uint64_t cur_rip=0,cur_rsp=0;
  const bool has_identity=GuestWaitCurrentIdentity(&cur_rip,&cur_rsp);
  const bool pin_wait=wait_interrupted && has_identity && blocking_guest;
  if(pin_wait && !(suspended_pthread_pins.active && suspended_pthread_pins.rip==cur_rip && suspended_pthread_pins.rsp==cur_rsp)) {
   suspended_pthread_pins={true,cur_rip,cur_rsp,{},0};
   for(auto& cell:cells) {
    if(cell.entry!=nullptr && suspended_pthread_pins.count<suspended_pthread_pins.entries.size()) {
     suspended_pthread_pins.entries[suspended_pthread_pins.count++]=cell.entry;
    } else if(cell.entry!=nullptr) {
     --cell.entry->users;
    }
   }
  } else {
   for(auto& cell:cells) if(cell.entry!=nullptr) --cell.entry->users;
   if(!wait_interrupted && has_identity && suspended_pthread_pins.active &&
      suspended_pthread_pins.rip==cur_rip && suspended_pthread_pins.rsp==cur_rsp) {
    for(size_t i=0;i<suspended_pthread_pins.count;++i) {
     if(suspended_pthread_pins.entries[i]!=nullptr) --suspended_pthread_pins.entries[i]->users;
    }
    suspended_pthread_pins={};
   }
  }
  if(wait_interrupted) {
   if(blocking_guest && retire_guest.armed) {
    WaitSection suspend_section;
    suspend_section.Suspend();
    retire_guest.armed=false;
   }
   return true;
  }
#else
  for(auto& cell:cells) if(cell.entry!=nullptr) --cell.entry->users;
#endif
 }
#endif
 if (call.unsupported != nullptr) return fail(call.unsupported);
	if (sched_output!=0 && call.rax==0) std::memcpy(reinterpret_cast<void*>(sched_output),&sched.sched_priority,4);
 if(contract.kind==Kind::Threadattr && contract.op==Op::Init && call.rax!=0) {
  if(cells[0].storage.threadattr!=nullptr) Libs::LibKernel::PthreadAttrDestroy(&cells[0].storage.threadattr);
  return true;
 }
#if defined(KYTY_FEX_GUEST)
 // Post-wait copy: the native effect is consumed, so a cell that changed is a post-effect stop, never an admission refusal.
 std::optional<WaitSection> copy_guest;
 if(blocking_guest) {
  copy_guest.emplace();
  if(copy_guest->Held() && revalidate_guest()>=0) return fail("WAIT_COPY_CHANGED");
  copy_guest->Retire(); retire_guest.armed=false;
 }
#endif
	for (auto& cell : cells) {
		if (!cell.publish) continue;
		// Destroyed during this wait: the guest cell and the native object no longer belong to the call.
		if (cell.entry != nullptr && !cell.entry->live) continue;
		std::memcpy(&cell.native, cell.storage.Address(cell.kind), 8);
		uint64_t output = cell.token;
		if (cell.entry != nullptr) {
			// A native destroy leaves 0 or a reserved word, which the guest cell takes as is.
			if (cell.native <= Libs::LibKernel::DESTROYED_MUTEX) { cell.entry->live = false; output = cell.native; }
			else if (cell.native != cell.entry->host) return fail("pthread native handle unexpectedly changed");
			else if (prefix_mutant != 2) std::memcpy(reinterpret_cast<void*>(cell.prefix), reinterpret_cast<void*>(cell.native), PrefixSize(cell.kind));
		} else if (cell.native > Libs::LibKernel::DESTROYED_MUTEX) {
   if(posix_attr_init) { entries.push_back({cell.kind, cell.native, cell.fresh}); }
			std::memcpy(reinterpret_cast<void*>(cell.prefix), reinterpret_cast<void*>(cell.native), PrefixSize(cell.kind));
			if(!posix_attr_init) { entries.push_back({cell.kind, cell.native, cell.fresh}); }
			output = raw_handles ? cell.native : cell.fresh;
		}
		std::memcpy(reinterpret_cast<void*>(cell.host), &output, 8);
		// Thread model: a live mutex cell the guest now holds, under the registry like entries.
		if (cell.kind == Kind::Mutex && cell.native > Libs::LibKernel::DESTROYED_MUTEX) PublishMutex(output, cell.native);
	}
	return true;
 } catch(const std::bad_alloc&) {
  if(!posix_attr_init) throw;
  if(cells[0].storage.threadattr!=nullptr) Libs::LibKernel::PthreadAttrDestroy(&cells[0].storage.threadattr);
  call.rax=12;
  return true;
 }
}
}
