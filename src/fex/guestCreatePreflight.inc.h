// SPDX-License-Identifier: GPL-2.0-only
// Real preflight of a second PthreadCreate while exactly one child is parked at CondWait, then a named refusal
// before any registration, counter, native thread, JIT context, output write or start signal. No guest mutation.
#if defined(KYTY_FEX_GUEST)
namespace {
#if defined(KYTY_FEX_TEST_HOOKS)
void (*create_preflight_hook)()=nullptr;
std::atomic<int> create_snapshots{0};
#endif
struct CreateAttrSnapshot {
 Libs::LibKernel::PthreadAttr attr=nullptr;
 bool live=false;
 void Reset() {
  if(!live) return;
  Libs::LibKernel::PthreadAttrDestroy(&attr); live=false;
#if defined(KYTY_FEX_TEST_HOOKS)
  --create_snapshots;
#endif
 }
 ~CreateAttrSnapshot() { Reset(); }
};
#if defined(KYTY_FEX_GUEST)
int PosixCreateError(int result) {
 using namespace Libs::Posix;
 if(result<0) return Libs::LibKernel::KernelToPosix(result);
 switch(result) {
  case ENOMEM: return POSIX_ENOMEM;
  case EAGAIN: return POSIX_EAGAIN;
  case EDEADLK: return POSIX_EDEADLK;
  case EPERM: return POSIX_EPERM;
  default: return POSIX_EINVAL;
 }
}
#endif
#include "fex/guestCreateSecond.inc.h"
#include "fex/guestCreateMulti.inc.h"
const char* CreatePreflight(const Import& import,SysvCall& call,uint64_t rsp) {
 namespace M=Libs::LibKernel::Memory;
 struct ErrnoRestore { int saved=errno; ~ErrnoRestore() { errno=saved; } } restore_errno;
 const bool posix=import.dbg_name=="Posix::pthread_create";
 const bool kernel=import.dbg_name=="LibKernel::PthreadCreate";
 if(!(posix && import.name==kPosixPthreadCreateNid) &&
    !(kernel && import.name=="6UgtwV+0zb4[libkernel_v1][libkernel_v1.1][Func]")) return "BINDING_REFUSED";
#if !defined(KYTY_FEX_GUEST)
 if(posix) return "POSIX_CREATE_REQUIRES_MULTI_CHILD";
#endif
#if defined(KYTY_FEX_GUEST)
 if(g->child) {
#if defined(KYTY_FEX_TEST_HOOKS)
  if(preflight_only) return "CHILD_STATE_REFUSED";
#endif
#if !defined(KYTY_FEX_GUEST)
  return "CHILD_CREATE_REFUSED";
#endif
  // A published member creates through the same epoch transaction as the principal (CreateMulti), which
  // proves the caller is a usable member and takes the principal's resources from principal_guest, never from g.
 }
#if defined(KYTY_FEX_GUEST)
 // Multi-child: every creation with a member is the epoch transaction (capacity K, inventory, member set M).
 return CreateMulti(call,rsp,posix);
#else
 { std::lock_guard lock(child_registry_mutex); if(pending_child) return "PENDING_CREATE_REFUSED"; if(children.size()>=2 || live_children.load()>=2) return "CAPACITY_REFUSED"; }
#endif
#else
 if(g->child) return "CHILD_STATE_REFUSED";
#endif
 if(Libs::Fiber::HasActiveContext()) return "ACTIVE_FIBER_REFUSED";
 uint64_t main_stack=0,main_size=0;
 if(!PthreadGuestStack(&main_stack,&main_size) || rsp<main_stack || rsp-main_stack>=main_size) return "MAIN_STACK_UNPROVEN";
 const uint64_t output=call.gp[0],attr_cell=call.gp[1],entry=call.gp[2],name=call.gp[4];
 uint64_t output_host=0;
 if(output==0 || output%8!=0 || !HlePointer(output,8,true,&output_host)) return "OUTPUT_REFUSED";
 // Deep host copy under the handle registry, which is released before the child registry is taken (PthreadGuestStack order).
 CreateAttrSnapshot snapshot;
 if(attr_cell==0 || !PthreadSnapshotGuestAttr(attr_cell,&snapshot.attr,HlePointer)) return "ATTR_REFUSED";
 snapshot.live=true;
#if defined(KYTY_FEX_TEST_HOOKS)
 ++create_snapshots;
#endif
 int detached=-1; void* stack_address=nullptr; size_t stack_size=0;
 if(Libs::LibKernel::PthreadAttrGetdetachstate(&snapshot.attr,&detached)!=0 || detached!=0) return "ATTR_REFUSED";
 if(Libs::LibKernel::PthreadAttrGetstack(&snapshot.attr,&stack_address,&stack_size)!=0) return "ATTR_REFUSED";
 const auto stack=reinterpret_cast<uint64_t>(stack_address);
 // Explicit caller-owned stack only: this path never allocates a guest stack.
 if(stack==0 || stack_size<0x4000 || stack_size>64*1024*1024 || stack>=Common::GuestMemory::Domain || stack_size>Common::GuestMemory::Domain-stack) return "STACK_REFUSED";
 std::unique_lock registry(child_registry_mutex,std::try_to_lock);
 if(!registry.owns_lock()) return "CHILD_NOT_QUIESCENT";
 std::vector<M::FiberProtectedRange> resources; uint64_t token=0;
 if(const char* error=AdmitMprotectChild(&resources,&token)) return std::string_view(error)=="CHILD_NOT_QUIESCENT" ? "CHILD_NOT_QUIESCENT" : "CHILD_STATE_REFUSED";
 if(token==0 || live_children.load()!=1 || live_contexts.load()!=1 || children.size()!=1 || MprotectChildState(token)==nullptr || CheckMprotectState(token)) return "CHILD_STATE_REFUSED";
#if defined(KYTY_FEX_GUEST)
 if(g->errno_mapping) resources.push_back({g->errno_mapping,0x4000,"main_errno"});
 if(g->boot_env_mapping) resources.push_back({g->boot_env_mapping,0x4000,"main_boot_env"});
#endif
#if defined(KYTY_FEX_GUEST)
 if(g->localtime_mapping) resources.push_back({g->localtime_mapping,0x4000,"main_localtime"});
#endif
 resources.insert(resources.end(),g->tls_ranges.begin(),g->tls_ranges.end());
 const auto main_fs=g->thread->CurrentFrame->State.fs_cached;
 // The fixture fallback TCB is an owned page; real runtime TLS retains its full allocation above.
 if(main_fs && std::none_of(g->tls_ranges.begin(),g->tls_ranges.end(),[&](const auto& r) { return main_fs>=r.address && main_fs-r.address<r.size; })) resources.push_back({main_fs & ~uint64_t(0x3fff),0x4000,"main_tcb"});
 resources.push_back({attr_cell,8,"attr_cell"});
 const auto side_resources=resources.size();
 resources.push_back({main_stack,main_size,"main_stack"});
 std::optional<M::FiberMemoryGuard> memory; memory.emplace();
 struct GuardedSnapshotReset { CreateAttrSnapshot& snapshot; ~GuardedSnapshotReset() { snapshot.Reset(); } } guarded_snapshot{snapshot};
 M::CreateRefusal detail; uint64_t previous=0; bool previous_measured=false;
 const auto refused=[&](const char* reason) {
  Trace("REFUSAL_DETAIL reason=%s output=%llx previous=%llx previous_measured=%d alias=%llx mapping_type=%d inventory=%d stack=%llx size=%llx",reason,(unsigned long long)output,(unsigned long long)previous,previous_measured,(unsigned long long)detail.alias,detail.mapping_type,detail.inventory,(unsigned long long)stack,(unsigned long long)stack_size);
  return reason;
 };
 // Reacquire Mach rights and read the output only while memory exclusion is held.
 if(!HlePointer(output,8,true,&output_host)) return refused("OUTPUT_REFUSED");
 mach_vm_size_t got=0;
 if(GuestMachRead(output_host,8,reinterpret_cast<mach_vm_address_t>(&previous),&got)!=KERN_SUCCESS || got!=8) return refused("OUTPUT_REFUSED");
 previous_measured=true;
 if(const char* error=M::CheckCreateOutput(output,resources.data(),side_resources,&detail)) return refused(error);
 if(children.contains(previous)) return refused("OUTPUT_REFUSED");
 detail={};
 if(const char* error=M::CheckCreateStack(stack,stack_size,IsGuestCodeOrThunk,resources.data(),resources.size(),&detail)) return refused(error);
 uint64_t stack_host=0;
 if(!HlePointer(stack,stack_size,true,&stack_host)) return refused("STACK_REFUSED");
 const auto* range=FindRange(entry); uint64_t entry_host=0;
 if(range==nullptr || !range->live || (entry>=g->thunk_page && entry-g->thunk_page<ThunkPageSize) || !HlePointer(entry,1,false,&entry_host) || (!g->options.tso && !g->options.allow_no_tso)) return "ENTRY_REFUSED";
 const auto read_byte=[](uint64_t address,char* out) { uint64_t host=0; mach_vm_size_t got=0; return HlePointer(address,1,false,&host) && GuestMachRead(host,1,reinterpret_cast<mach_vm_address_t>(out),&got)==KERN_SUCCESS && got==1; };
 uint32_t length=0; uint64_t fingerprint=0;
 if(const char* error=M::CopyCreateName(name,read_byte,&length,&fingerprint)) return error;
 // Witnesses are measured around the held window: catalogue digests, output cell and thread counters.
 const auto stack_digest=M::CatalogueDigest(stack,stack_size),output_digest=M::CatalogueDigest(output,8);
 const auto before=GuestThreadResources();
#if defined(KYTY_FEX_TEST_HOOKS)
 if(create_preflight_hook) create_preflight_hook();
#endif
 uint64_t current=0; std::memcpy(&current,reinterpret_cast<const void*>(output_host),8);
 const auto after=GuestThreadResources();
 const bool vm_changed=stack_digest==0 || output_digest==0 || M::CatalogueDigest(stack,stack_size)!=stack_digest || M::CatalogueDigest(output,8)!=output_digest;
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_TEST_HOOKS)
 if(!preflight_only)
#endif
  return CreateSecond(call,snapshot,registry,memory,token,main_stack,main_size,previous,length,fingerprint,stack_digest,output_digest);
#endif
 // Terminal barrier: the candidate is destroyed while the exclusion is still held, then the named refusal.
 snapshot.Reset();
 return "SECOND_CONTEXT_CREATION_CLOSED";
}
}
#if defined(KYTY_FEX_TEST_HOOKS)
void CreatePreflightHook(void (*hook)()) { create_preflight_hook=hook; }
int CreateSnapshotsForTest() { return create_snapshots.load(); }
#endif
#endif
