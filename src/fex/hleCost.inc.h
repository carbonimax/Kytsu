// SPDX-License-Identifier: GPL-2.0-only
// The HLE dispatch skips the global locks that only read state its epoch E already excludes from change (pending creation,
// retained init, E's holder witness), and the HLE pointer checks and guest reads reuse this thread's last host-rights
// answers while no host protection or mapping change ran (Common::VirtualMemory::HostChange).
constexpr bool hle_fastpath_on=true;
// The range proofs of native HLE outputs (ActiveCodeGuest, InventoryOutput for the AGC operations, CheckGuestWrite)
// reuse this thread's last passing answers (ProofWindows, memory.h); the dispatch reads the retained-init mirror instead
// of its mutex; a trace sent to /dev/null is not formatted. Every lock, its order and every guest write stay as they are.
constexpr bool hle_bridge_fast_on=true;
// Tested at each use of Common::GuestMemory::X86Path(), because the identity view is enabled after static initialization.
// At base 0 no lease, resident copy or biased alias stands behind a native HLE output, as on the upstream x86 path: the
// output-resource proofs below only ever refuse.
//  bit 1: InventoryOutput passes the per-frame and wait operations (LeanInventoryOp) and checks only the outputs other calls
//         still hold for the other operations from OpSemaOutput on (RetainedOutputs); the thread creation and guard proofs
//         O1-O4 stay. CheckHleOutputResources skips its flip inventory (InventorySetFlip). The callers' locks are unchanged.
//  bit 2: the AGC holds declared read-only (RegistryReadHold) and AgcCreateInterpolantMapping2 take no child registry R.
//         Under such a hold no inventory is read (x86_hle_lean_hold) and the principal's stack is not recorded; the
//         memory guard G and the bounds, code, alias and HLE pointer checks stay.
constexpr unsigned x86_hle_lean_bits=3;
inline bool X86HleLean(unsigned bit) { return (x86_hle_lean_bits&bit)!=0 && Common::GuestMemory::X86Path(); }
thread_local bool x86_hle_lean_hold=false; // inside a bit-2 hold: R is not held, so nothing R protects may be read
// An HLE entry whose import was admitted at load (Import::admitted_guest, set by AddImportThunk from DescribeHle after the
// contract, binding and adapter checks) skips those checks, which rerun the same pure functions on the same fields on every
// entry. A non-admitted import runs them and is refused as before.
constexpr bool hle_table_on=true;
#if defined(KYTY_FEX_GUEST)
#define KYTY_HLE_LEAF_FALLBACKS 1 // every fallback of HleLeafAdmit (threadModel.inc.h) exists in this build
#endif
// A trace descriptor that is /dev/null discards every line, so Trace neither formats nor writes it.
// One packed atomic (fd<<1 | null), recomputed when the descriptor changes; fstat and stat are async-signal-safe (Trace
// also runs in signal handlers). errno is kept, as write would not have been called.
bool HleBridge2TraceDiscarded(int fd) {
 if(!hle_bridge_fast_on || fd<0) return false;
 static std::atomic<int64_t> known{-1};
 auto seen=known.load(std::memory_order_relaxed);
 if(seen<0 || (seen>>1)!=fd) {
  const int saved_errno=errno;
  struct stat target {},null_device {};
  const bool null=fstat(fd,&target)==0 && stat("/dev/null",&null_device)==0 && S_ISCHR(target.st_mode) && target.st_rdev==null_device.st_rdev;
  errno=saved_errno;
  seen=(int64_t(fd)<<1)|int64_t(null);
  known.store(seen,std::memory_order_relaxed);
 }
 return (seen&1)!=0;
}
// Trace keeps only the lines whose format names a stop, a refusal, a failure, a fault or the summary, the FEXCore messages,
// the rare retry, rollback, stale and direct-map witnesses, plus the opaque "%s" lines; every other line is neither
// formatted nor written. The supervisor reads none of them (markers and PERF are on stdout); SafeLine writes (faults)
// bypass Trace. The answer is cached by the format's address in a racy table: a lost update only recomputes it.
constexpr bool trace_off_on=true;
bool TraceOffDropped(const char* format) {
 if(!trace_off_on) return false;
 static std::atomic<uint64_t> decided[256];
 const auto key=reinterpret_cast<uint64_t>(format);
 auto& slot=decided[(key^(key>>8))&255];
 auto seen=slot.load(std::memory_order_relaxed);
 if((seen>>1)!=key) {
  bool keep=std::strcmp(format,"%s")==0;
  for(const char* word:{"STOP","REFUS","FAIL","ASSERT","FATAL","ABORT","TERMINAL","SUMMARY","ERROR","FAULT","EXIT","MISMATCH","TIMEOUT","CONFLICT","FEX[","PREPARED_LOCK","AUTHORITY_END","STALE","DIRECT_MAP","ROLLBACK","EXCEPTION","BUSY"}) keep=keep || std::strstr(format,word)!=nullptr;
  seen=(key<<1)|uint64_t(keep);
  slot.store(seen,std::memory_order_relaxed);
 }
 return !(seen&1);
}
void HleAdapterCall(const Import& import,Loader::SysvCall* native) { reinterpret_cast<HleAdapterFn>(import.adapter)(import.host_function,native); }
// The HLE fast path: this thread's last four host-rights answers (mach_vm_region) with the finished-change count they
// were taken at. Only answers granting read are kept; every refusal, watch service or miss queries Mach as before.
struct HostRightsMemo {
 struct Slot { uint64_t finished=UINT64_MAX,start=0,end=0; int protection=0; };
 Slot slots[4];
 unsigned next=0;
};
thread_local HostRightsMemo host_rights_memo;
// running before finished: a change that both starts and finishes between the two loads still changes finished.
const HostRightsMemo::Slot* HostRightsHit(uint64_t host,uint64_t size) {
 if(Common::VirtualMemory::host_change_running.load(std::memory_order_seq_cst)!=0) return nullptr;
 const auto finished=Common::VirtualMemory::host_change_finished.load(std::memory_order_seq_cst);
 for(const auto& slot:host_rights_memo.slots) if(slot.finished==finished && host>=slot.start && host<slot.end && size<=slot.end-host) {
  return &slot;
 }
 return nullptr;
}
struct HostRightsQuery {
 const uint64_t running=Common::VirtualMemory::host_change_running.load(std::memory_order_seq_cst);
 const uint64_t finished=Common::VirtualMemory::host_change_finished.load(std::memory_order_seq_cst);
 // Kept only if no change ran at any point of the query.
 void Fill(uint64_t start,uint64_t end,int protection) const {
  if(running!=0 || (protection&VM_PROT_READ)==0 || end<=start) return;
  if(Common::VirtualMemory::host_change_finished.load(std::memory_order_seq_cst)!=finished || Common::VirtualMemory::host_change_running.load(std::memory_order_seq_cst)!=0) return;
  host_rights_memo.slots[host_rights_memo.next++%4]={finished,start,end,protection};
 }
};
