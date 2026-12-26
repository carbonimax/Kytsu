// SPDX-License-Identifier: GPL-2.0-only
// Run isolated x86-64 guest contexts through FEXCore on Darwin arm64; no guest signal delivery.
#ifndef KYTY_FEX_FEXGUEST_H_
#define KYTY_FEX_FEXGUEST_H_

#include <cstdint>
#include <functional>
#include <chrono>
#include <memory>
#include <span>
#if defined(KYTY_FEX_GUEST)
#include <atomic>
#endif
#include <initializer_list>
#include <vector>
#include <pthread.h>
#include <array>
#include <string>

namespace Libs::Ime { struct Event; }
#if defined(KYTY_FEX_GUEST)
namespace Libs::Graphics { struct ImageInfo; }
#endif
namespace Loader { class RuntimeLinker; class SymbolDatabase; struct SymbolRecord; struct HleSignature; struct SysvCall; struct LoaderOldDataObservation; }
namespace Libs::LibKernel::Memory { enum class DirectCpuStatus; struct DirectCpuAlias; }
namespace Loader::FexGuest {
struct LoaderAuthority;
#if defined(KYTY_FEX_GUEST)
// Defined only in the production dispatch translation unit; no public constructor or factory.
bool LoaderReadHeldGuest(const LoaderAuthority&) noexcept;
bool LoaderReadStub(const LoaderAuthority&,uint64_t,const std::string&) noexcept;
bool LoaderReadAllows(const LoaderAuthority&,uint64_t,uint64_t) noexcept;
const char* LookupLoaderImport(const SymbolRecord&,const LoaderAuthority*,uint64_t& slot,uint64_t& available);
#endif
// Only the real loader may enter this synchronous, pre-execution domain.
class PreChildModuleLoad final {
 friend class ::Loader::RuntimeLinker;
 static const char* With(const std::function<const char*()>& body);
 static const char* Validate(uint64_t base, uint64_t size, const SymbolDatabase& exports);
};
#if defined(KYTY_FEX_GUEST)
// A short, neutral consumer authority; opaque ownership prevents a fabricated writer-exclusion flag.
class GpuCodeAuthority final {
public:
 GpuCodeAuthority();
 ~GpuCodeAuthority();
 void Release();
 GpuCodeAuthority(const GpuCodeAuthority&)=delete;
 GpuCodeAuthority& operator=(const GpuCodeAuthority&)=delete;
 [[nodiscard]] Libs::LibKernel::Memory::DirectCpuStatus TryAcquire(std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max());
 [[nodiscard]] Libs::LibKernel::Memory::DirectCpuStatus AcquireUntil(std::chrono::steady_clock::time_point deadline);
 [[nodiscard]] bool Allows(std::span<const Libs::LibKernel::Memory::DirectCpuAlias> aliases) const;
 [[nodiscard]] bool Held() const;
private:
 struct Impl;
 std::unique_ptr<Impl> m_impl;
};
// Neutral internal CP entry: no guest TLS, FEX context, stack exemption, or G acquisition.
[[nodiscard]] Libs::LibKernel::Memory::DirectCpuStatus SnapshotGuestCxTable(uint64_t address,uint32_t count,std::vector<uint32_t>& out,const char*& stage,bool allow_private_table=false);
// DirectGuestBits step `bit`: two GuestCopyFixup copies into out, with no lock, lease or publication. Off: bit clear,
// memory guard held by this thread, no biased domain, or bad bounds. Fault or Torn: out holds no usable bytes. On any thread.
enum class DirectGuestRead : uint8_t { Off, Served, Fault, Torn };
[[nodiscard]] DirectGuestRead ReadGuestDirect(unsigned bit,uint64_t address,std::span<uint32_t> out);
// DirectGuestBits bit 8: one aligned 4- or 8-byte store-release of value through the guest view (a single stlr), under
// E shared taken by a try, a fault turned into a failure. Off: bit clear, bad width, alignment or bounds, no biased domain,
// or this thread holds E, a guest lock or the memory guard. Busy: E held exclusively. Fault: nothing was written.
enum class DirectGuestWrite : uint8_t { Off, Served, Fault, Busy };
[[nodiscard]] DirectGuestWrite WriteGuestDirect(uint64_t address,uint64_t value,uint32_t width);
#if defined(KYTY_FEX_TEST_HOOKS)
void GuestCxReadHookForTest(void (*hook)(unsigned,uint64_t,uint64_t));
#endif
#endif

struct Options {
	bool     tso                = false; // x86 TSO emulation for shared guest memory
	bool     allow_no_tso       = false; // Explicit relaxed-memory run; does not provide x86 ordering.
	// Apple per-thread hardware TSO (thread_set_x86_64_compat, cross-architecture-support entitlement) instead of the
	// software emulation; requires tso. Every guest thread must enable it before its context, or is refused: never downgraded.
	bool     hardware_tso       = false;
	uint64_t translation_budget = 0;     // guest block translations allowed, 0 = unlimited
	// Return guest VA bits for the read/write thunk page; projection uses GuestMemory::base, never host execute.
	uint64_t (*alloc_guest)(uint64_t size) = nullptr;
	#if defined(KYTY_FEX_GUEST)
 bool (*free_guest)(uint64_t address, uint64_t size)=nullptr;
 uint64_t (*thread_tls)()=nullptr;
 void (*free_thread_tls)()=nullptr;
#endif
 int  trace_fd           = 2;     // HLE/RIP trace, written with write(2)
	bool compact_hle_trace   = false;
	bool continue_unresolved = false; // Legacy option: true is refused at initialization; absent imports always stop.
	void (*on_finish)()      = nullptr; // flushes the embedder's logs before Finish() exits
};

// Decides whether an import must stop the run before it is called (nullptr = call it).
using StopPolicy = const char* (*)(const std::string& name, const std::string& dbg_name);
// Inspects a completed HLE call (SysV argument registers, rax) and returns a stop reason, or "" to continue.
using ResultPolicy = std::string (*)(const std::string& dbg_name, const uint64_t (&args)[6], uint64_t rax);

struct RunResult {
	bool        returned = false; // guest returned to the engine's hlt
#if defined(KYTY_FEX_GUEST)
 bool thread_exit=false; // terminal pthread Exit, distinct from a callback return
#endif
	uint64_t    rax      = 0;
	uint64_t    xmm0[2] {};
	uint64_t    rip      = 0;     // guest RIP at the exit
	std::string reason;           // why the run stopped when it did not return
};

// Prepares the calling thread for JIT execution and faults: W^X/signal-mask TLS, sigaltstack.
void PrepareCurrentThread();
// pthread_create for threads that run JIT code: asynchronous signals stay blocked until the new thread is prepared.
// `create` is pthread_create except in tests, which use it to let the new thread run before create() returns.
using ThreadCreateFn = int (*)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
int CreateJitThread(pthread_t* thread, void* (*entry)(void*), void* arg, ThreadCreateFn create = pthread_create);

// The frontend supplies its already constructed process-lifetime singleton before starting the guest thread.
// Creates the FEX context on the calling thread; the loader claim covers teardown, not the full initialization.
bool Initialize(const Options& options, RuntimeLinker& linker);
// The frontend records --tso-hw before graphics start their host threads (CP, CP back), ahead of Initialize.
void SetHostThreadHardwareTso(bool hardware_tso);
// Identity view with --tso-hw: Apple hardware TSO on the calling host thread, no FEX context. One stderr witness
// line "HW_TSO_THREAD <who> kr=... enabled=0|1"; a refusal stops the process.
void EnableHardwareTsoHostThread(const char* who);
// guest_identity, outside any signal and with no address-space lock held: serves a guest page the GPU tracker watches
// (backing remap wait, then the tracker), as the fault handler does. Null when served, else the refusal: inside a service
// already, a thread that never serves (IdentityServeRefusal), or not served.
const char* ServeIdentityGpuPage(uint64_t address, bool write);
bool IsInitialized();
enum class GuestCallContext { Refused, Boot, Nested };
GuestCallContext ClassifyGuestCall(uint64_t expected_tcb);
#if defined(KYTY_FEX_TEST_HOOKS)
bool GuestTlsForTest(uint64_t* fs,uint64_t* gs,uint64_t new_gs=0,bool write_gs=false);
#endif
// Retained mask/table page of the current guest process; no host pointer or lazy initialization.
uint64_t HeapTraceGuestPage();
// Neutral lifetime query: no guest TLS/context is attached to the calling host worker.
bool HasProcessRuntime();

// Guest-callable thunk (`syscall; ret`) dispatching to a host HLE function through its SysV adapter.
uint64_t AddImportThunk(uint64_t host_function, uint64_t hle_adapter, const std::string& name,
                        const std::string& dbg_name, const HleSignature* signature = nullptr);
// Thunk for an unresolved import: stops the run with `name`; continue_unresolved is refused.
uint64_t AddUnresolvedThunk(const std::string& name);
void     AddGuestCode(uint64_t base, uint64_t size, const std::string& module);
bool     AddGuestCodeUntil(uint64_t base, uint64_t size, const std::string& module, std::chrono::steady_clock::time_point until);
#if defined(KYTY_FEX_GUEST)
bool     RuntimeModuleCodeOverlaps(uint64_t guest,uint64_t size);
size_t   RuntimeModuleFirstThunkOverlap();
bool     RuntimeModuleHasImport(const std::string& name);
#endif
void     SetStopPolicy(StopPolicy policy);
void     SetResultPolicy(ResultPolicy policy);
void     SetFsBase(uint64_t fs_base);
// VideoOutRegisterBuffers2 guest path: validates the stack tail, snapshots the 80-byte attribute and the buffer array,
// keeps embedded data/metadata as guest VAs, then calls `adapter`. Returns a named refusal before any native entry.
const char* VideoOutRegisterBuffers2Guest(const SysvCall& call, uint64_t host_function, void (*adapter)(uint64_t, SysvCall*), SysvCall* result);
#if defined(KYTY_FEX_GUEST)
[[nodiscard]] Libs::LibKernel::Memory::DirectCpuStatus CheckVideoOutFootprint(const Libs::Graphics::ImageInfo& image,const char*& stage);
#endif

// Calls guest `rip` with SysV integer arguments, on the guest stack whose top is `stack_top`. Called from an HLE
// function while the guest runs, it nests below the current guest stack and restores the interrupted state.
RunResult Call(uint64_t rip, std::initializer_list<uint64_t> args, uint64_t stack_top, const char* label);
// NULL event preflights the synchronous keyboard callback without writing or consuming an event.
const char* ImeKeyboardCallback(uint64_t handler,uint64_t arg,const Libs::Ime::Event* event);

// Deferred callbacks retain guest bits and the main guest TLS/code identity; host shutdown is outside this contract.
#if defined(KYTY_FEX_GUEST)
// One retention ticket per entry. Module tickets pin a process code-authority entry (id, gen);
// the atexit internal ticket names the exact ProgramExitHandler thunk slot and pins no module. Principal tickets pin the
// main guest TLS; child tickets pin code only. Every helper below takes L2 itself (after L1 when the caller holds it),
// never traces and returns a refusal reason that the caller traces or turns into a STOP after releasing its locks.
enum class DeferredKind : uint8_t { Module = 1, InternalGuest = 2 };
enum class DeferredClass : uint8_t { Principal = 1, Child = 2 };
struct DeferredContext { uint64_t fs = 0; DeferredKind kind = DeferredKind::Module; DeferredClass cls = DeferredClass::Principal; uint64_t code_id = 0, code_gen = 0, thunk_slot = 0, ticket = 0; bool operator==(const DeferredContext&) const=default; };
const char* AcquireDeferredModule(uint64_t callback, DeferredContext* context);
void CommitDeferredCallback(const DeferredContext& context);
bool ValidateLoaderDeferredTicket(uint64_t callback,const DeferredContext& context,bool principal_owner);
const char* ReleaseDeferredCallback(const DeferredContext& context);
bool InvokeDeferredCallback(uint64_t callback, uint64_t object, const DeferredContext& context, uint64_t order);
const char* LastDeferredOutcome(); // returned|refused|fault|thread_exit of the last Invoke on this thread
std::string DeferredSnapshot();   // "principal= child= global= pins=<id>:<n>,..." read under L2
struct DeferredCounts { uint64_t principal = 0, child = 0; std::vector<uint64_t> pins; }; // pins[id-1]
DeferredCounts DeferredCountsFor(); // read under L2
// "principal_delta=<+n> child_delta= global_delta= pin=<id>:<+n>,...|-" (CXA_TX)
std::string DeferredTransition(const DeferredCounts& before, const DeferredCounts& after);
void DeferredWitness(const char* format, ...) __attribute__((format(printf, 1, 2))); // trace line, never under L1/L2
uint64_t HleCallNumber();
bool HasDeferredCallbacks();
bool IsGuestContext();
void RequestStop(const std::string& reason);
const char* InvalidateGuestCodeForTest(uint64_t address); // nullptr, or CXA_CODE_PINNED (nothing changed)
#if defined(KYTY_FEX_TEST_HOOKS)
uint64_t CodeIdForTest(uint64_t address);               // live authority id holding `address`, 0 if none
#endif
#else
struct DeferredContext { uint64_t code = 0, fs = 0; };
const char* RetainDeferredCallback(uint64_t callback, DeferredContext* context);
bool InvokeDeferredCallback(uint64_t callback, uint64_t object, const DeferredContext& context, uint64_t order);
void ReleaseDeferredCallback();
bool HasDeferredCallbacks();
bool IsGuestContext();
void RequestStop(const std::string& reason);
void InvalidateGuestCodeForTest(uint64_t address);
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
bool GuestCodeOrThunkForTest(uint64_t address,uint64_t size);
#if defined(KYTY_FEX_TEST_HOOKS)
void MprotectAdmissionMutation(unsigned mode);
uint64_t MprotectResourceForTest(size_t index);
#endif
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
void CreatePreflightHook(void (*hook)());
int CreateSnapshotsForTest();
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
void SecondCreateFault(unsigned fault);
void SecondCreateHook(void (*hook)(unsigned));
void PreflightOnly(bool enabled);
const char* PendingOperationForTest(const char* operation);
void ContextWitnessForTest();
void TraceForTest(const char* text);
#endif
void ReplaceImportSignatureForTest(uint64_t thunk, const HleSignature* signature);
void DeferredMutationForTest(unsigned mode);
unsigned DeferredMutation();

// Prints the run summary (ordered first imports, translations per module, stop reason) and exits:
// 0 when the guest returned, 10 for a controlled stop.
[[noreturn]] void Finish(const RunResult& result);
void              PrintSummary(const char* why);

uint64_t HleCalls();
uint64_t UnalignedFixups();
uint64_t Callbacks(); // HLE->guest calls made by host code jumping to a guest address (redirected by the fault handler)
uint64_t Translations();

// ARM64/FEX interruptible blocking HLE wait helpers for guest SIGUSR1 delivery at the HLE-exit boundary.
bool GuestExceptionWaitInterruptPending();
void MarkGuestWaitInterruptedForSignal();
bool GuestWaitInterruptedForSignal();
bool ConsumeGuestWaitInterruptedForSignal();
bool GuestWaitCurrentIdentity(uint64_t* rip, uint64_t* rsp);
// This thread's last HlePointer/MemoryInterval refusal reason ("none" if it never refused), for stop messages.
const char* HlePointerRefusal();
bool HasSuspendedGuestWaitDeadline();
bool TakeSuspendedGuestWaitDeadline(std::chrono::steady_clock::time_point* deadline);
void SaveSuspendedGuestWaitDeadline(std::chrono::steady_clock::time_point deadline);
void ClearSuspendedGuestWaitState();

#if defined(KYTY_FEX_GUEST)
struct ThreadResources { uint64_t children, contexts, stacks, tls, altstacks, created, exited, joined, callrets; };
ThreadResources GuestThreadResources();
bool DeferredTlsPinned(int thread_id);
void ThreadMutationForTest(unsigned mode);
// Fixture witness only: thread_set_x86_64_compat(1) returned KERN_SUCCESS on the calling host thread.
bool HardwareTsoThreadForTest();
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
struct KernelSemaState { int32_t count,maximum,initial; uint32_t attr,inside; size_t queued; bool deleted; };
bool KernelSemaStateForTest(uint64_t token,KernelSemaState* state);
size_t KernelSemaLiveForTest();
size_t KernelSemaCapacityForTest();
void KernelSemaHook(void (*hook)(unsigned point,uint64_t token,uint64_t ticket));
bool KernelSemaNotifyForTest(uint64_t token);
bool KernelSemaDropForTest(uint64_t token);
const char* KernelSemaOutputForTest(uint64_t address);
struct KernelEventFlagState { uint32_t attr; uint64_t bits; std::array<char,256> name; uint32_t waiters; };
bool KernelEventFlagStateForTest(uint64_t token,KernelEventFlagState* state);
size_t KernelEventFlagLiveForTest();
bool KernelEventFlagDropForTest(uint64_t token);
bool KernelEventFlagSetForTest(uint64_t token,uint64_t set);
void KernelEventFlagAbortForTest(bool on);
const char* KernelEventFlagCreateForTest(uint64_t out,uint64_t name,uint32_t attr,uint64_t pattern,int32_t* result);
#endif
void RetainThreadTls(uint64_t address,uint64_t size,bool includes_tcb);
bool ReleaseThreadTls(uint64_t address,uint64_t size,bool (*free_guest)(uint64_t,uint64_t));
void SetCondWaitHandles(uint64_t cond,uint64_t mutex,uint64_t cond_prefix,uint64_t mutex_prefix);
void CondWaitPoint(bool waiting);
#if defined(KYTY_FEX_GUEST)
// Blocking wait of the current top-level HLE (multi-child epoch E). Release() drops the shared epoch held by the dispatch
// of this thread (no-op outside one, or when nested). Top-level CondWait first publishes under E then R: it may block
// and requires no R/G held; its internal cond mutex may be held. Reacquire() takes E back with no product lock and no
// internal native mutex of a guest object held. The guest logical mutex is unchanged. The destructor reacquires
// if still released: declare this object before any lock of the waiting section, so every such lock is released first.
class EpochBlockGuest {
public:
 EpochBlockGuest()=default;
 ~EpochBlockGuest();
 void Release();
 void ReleaseNativeWait(); // An audited top-level wait owns its inputs and protects any delayed guest publication.
 void ReleaseSemaNull(uint64_t token,uint64_t ticket);
 void Reacquire();
 bool Released() const { return released; }
 EpochBlockGuest(const EpochBlockGuest&)=delete;
 EpochBlockGuest& operator=(const EpochBlockGuest&)=delete;
private:
 void ReleaseImpl(uint64_t token,uint64_t ticket,bool native_wait=false);
 bool released=false;
 uint64_t sema_hle=0,sema_token=0,sema_ticket=0;
 std::atomic<uint64_t>* sema_release=nullptr;
 std::atomic<uint64_t>* wait_release=nullptr;
 uint64_t wait_hle=0;
};
// wait-cell of a blocking pthread call (it drops E). For every guest thread, principal included, a section holds the child
// registry then the memory guard; inside it the caller revalidates its guest cells, then publishes wait-cell before the wait or
// does its post-wait guest copy and retires wait-cell, so each is atomic with every admission of an operation.
class WaitSection {
public:
 WaitSection();
 ~WaitSection();
 void Publish(uint64_t cond,uint64_t mutex,uint64_t cond_prefix,uint64_t mutex_prefix);
 void Suspend();
 void ClearSuspended();
 void Retire();
 bool Held() const { return held; }
 WaitSection(const WaitSection&)=delete;
 WaitSection& operator=(const WaitSection&)=delete;
private:
 bool held=false;
};
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
// Admission cause witness of the historical single-child refusal (hooks only, multi-child ON or OFF).
void AdmissionCauseHook(bool enabled);
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
struct StateTableViewTest {
 uint64_t owner=0,view=0,generation=0,imports=0,ranges=0,retained=0,import_object=0,range_object=0,ordinal=0,calls=0,translations=0,first_block=0,signature=0;
 bool unresolved=false,live=false,exec_query_refused=false;
};
bool SealStateTablesForTest(); // Quiescent owner only; no live-load admission.
StateTableViewTest StateTableViewForTest(uint64_t thunk,uint64_t address,uint64_t retained_view=0);
struct NoExecRefusalWitnessTest {
 uint64_t future_slot=0,refused_host=0,cached_host=0,valid_host=0;
 bool after_refused=false,after_cached=false,after_valid=false;
};
NoExecRefusalWitnessTest NoExecRefusalWitnessForTest(uint64_t valid_address); // Quiescent owner only; compiles but never executes the unpublished slot.
void EpochHook(void (*hook)(unsigned point,uint64_t a,uint64_t b));
#if defined(KYTY_FEX_GUEST)
// Caller holds real E exclusive (TryExclusiveEpochForTest); takes R then child.mutex, releases both on return.
// Test-only copies and retention, never loader authority or a rendezvous ACK.
struct CondWaitOriginTest {
 std::shared_ptr<const void> child,participant;
 uint64_t token=0,incarnation=0,sequence=0,hle=0,state=0,context=0,thread=0,creation=0;
 std::array<uint64_t,4> handles{};
 bool valid=false;
};
CondWaitOriginTest CondWaitOriginForTest(uint64_t token);
#if defined(KYTY_FEX_GUEST)
struct LoaderCondWaitIdentityTest {
 uint64_t token=0,incarnation=0,sequence=0,state=0,context=0,thread=0,participant=0,creation=0,view=0,native=0,request=0,ack=0,release=0,phase=0;
 std::array<uint64_t,4> handles{};
 uint64_t wait_kind=0,sema_token=0,sema_ticket=0; // 1 CondWait, 2 semaphore, 3 native wait.
};
struct LoaderCondWaitSummaryTest {
 uint64_t generation=0;
 LoaderCondWaitIdentityTest principal;
 std::vector<LoaderCondWaitIdentityTest> children;
 std::array<uint64_t,9> inventory_classes{};
 std::shared_ptr<const LoaderOldDataObservation> loader_old_data;
 const char* observation=nullptr;
};
// Const, qualified summary only; normal return continues only the reserved terminal in this fixture.
void LoaderCondWaitHookForTest(void (*hook)(const LoaderCondWaitSummaryTest&));
#if defined(KYTY_FEX_GUEST)
LoaderOldDataObservation LoaderOldDataAgainForTest(const char** error);
#endif
#endif
void CondWaitNativeForTest(uint64_t condition,uint64_t mutex); // Owner only, users pinned, handle registry released.
// TEST-only, one sequential fixture: no production reset or admission API; bytes are the H0/A samples only.
struct AgcSubmitObservationForTest {
 unsigned observations=0;
 const char* status="not_observed";
 const char* stage="none";
 unsigned header_copies=0,payload_copies=0,payload_bytes=0,trace_lines=0,trace_bytes=0,max_line=0;
 uint64_t requested=0,copied=0;
 bool truncated=false;
 std::array<uint8_t,16> header{};
 std::array<uint8_t,4648> payload{};
};
void ResetAgcSubmitObservationForTest();
AgcSubmitObservationForTest AgcSubmitObservationForTestRead();
StopPolicy ExchangeAgcSubmitPolicyForTest(StopPolicy policy);
// Epoch point16 is TEST-only: between H1 and B/H2 under E shared/R/G; hook may mutate bytes, never take product locks.
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
// One fixture owns this storage from before child creation through coordinator/controller/child joins and hook drain.
struct RegistryProbe {
 bool (*preimages)()=nullptr; // TEST-only, installed immutably before child creation; called by principal without R/G.
 std::atomic<uint64_t> token{0},before{0},armed{0},cancel{0},probe_sampled{0},raw_owned{0},raw_released{0},hooks_live{0},failures{0};
 std::atomic<uint64_t> raw_token{0},raw_incarnation{0},raw_hle{0},raw_site{0},raw_waiting{1},raw_phase{4},raw_epoch_depth{0},raw_epoch_released{0},raw_epoch_exclusive{0};
 std::atomic<uint64_t> main_token{0},main_incarnation{0},main_hle{0},main_epoch_depth{0},main_epoch_exclusive{0},main_ranks{0},generation{0},raw_owned_before_probe{0};
 std::atomic<uint64_t> acquisition_started{0},acquired{0},controller_released{0},preimages_before_release{0},wait_start_ns{0},wait_ns{0};
 std::atomic<uint64_t> snapshot_sequence{0},snapshot_stable{0},snapshot_state{1},snapshot_token{0},snapshot_incarnation{0},snapshot_hle{0};
 std::atomic<uint64_t> participant_token{0},participant_incarnation{0},participant_phase{4},request{0},request_incarnation{0},ack{0},release{0},departed{0},release_after_raw{0},raw_released_before_rendezvous_release{0};
};
static_assert(std::atomic<uint64_t>::is_always_lock_free);
// Install before creating the only child; disable only after both threads have joined and hooks_live is zero.
bool RegistryProbeForTest(RegistryProbe* control,void (*unhold)());
#endif

void StallContinueForTest(bool enabled);
struct MultiChildState { uint64_t places,usable,retiring,physical,pending,retained_outputs,create_cells,invalidations,capacity; };
MultiChildState MultiChildStateForTest();
// Evaluates the inventory decision of operation op for [address, address+size) as the calling thread, with every live
// entry, without any effect: the refusal code (historical or multi-child) and the class of the entry hit, or nullptr.
const char* InventoryDecisionForTest(unsigned op,uint64_t address,uint64_t size,unsigned* cls);
// Registers (or clears, with address 0) a test transaction cell (creation-cell) owned by a fictitious transaction.
void CreateCellForTest(uint64_t address);
// Pause of one retired child between its logical retirement and its FEX destruction.
void HoldRetiredForTest(uint64_t token);
void ReleaseRetiredForTest();
// Delay of the next candidate before it reports ready, in milliseconds; 0 disables.
void ReadyDelayForTest(unsigned milliseconds);
// One HLE name treated as non-blocking at its next dispatch: it keeps E shared while waiting.
void MisclassifyForTest(const char* dbg_name);
// Accesses to FEX pointers of retired members by a creation (retired-member sanitizer).
uint64_t RetiredFexReadsForTest();
// Lock-order witness: checked acquisitions and blocking points, violations and the first violating site.
struct LockOrder { uint64_t checks,violations; const char* site; };
LockOrder LockOrderForTest();
// AudioOut2ContextCreate test point 1 (AudioOut2PortCreate: point 2, ctx is then the guest port address), on the calling
// thread: native returned (handle 0 on a native error), E released and nothing held. The hook may change guest protections
// or raise the process stop; it must not take a product lock.
void ContextCreateHook(void (*hook)(unsigned point,uint64_t ctx,uint64_t handle));
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
// Watched HLE of the native entry counter (reset to 0); entries counted at the real adapter call point of the dispatcher.
void NativeWatchForTest(const char* name);
uint64_t NativeEntriesForTest();
size_t HttpEpollForTest(uint64_t token,const void** host);
void ClearHttpEpollForTest();
void HttpEpollRollbackForTest(bool enabled);
// Join test points: 1 BEFORE_REMOVE (E released, child finished and registered), 2 AFTER_REMOVE (after FreeChild, E shared).
// The hook runs without any product lock or child mutex held.
void JoinHook(void (*hook)(unsigned point,uint64_t token));
// KernelUsleep test point 1: sleeping with E released and nothing held (us: projected delay), on the sleeping thread.
void UsleepHook(void (*hook)(unsigned point,uint64_t us));
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
void ChildPointHook(void (*hook)(unsigned));
void CondWaitSignalPointForTest();
#endif
#endif
#endif
#if defined(KYTY_FEX_GUEST)
const char* ShutdownSemaphores(); // Only after all guest children joined, no deferred guest writes.
size_t SemaphoreCount();
#endif
#if defined(KYTY_FEX_GUEST)
uint64_t WriteAccepted();
#endif
// For the synthetic tests.
uint64_t DoneAddress();
void     SetFaultHookForTest(void (*hook)()); // runs inside the fault handler, before classification
#if defined(KYTY_FEX_TEST_HOOKS)
using AudioOut2QueueLevelFunctionForTest = int (*)(uint64_t,uint32_t*,uint32_t*);
void AudioOut2QueueLevelNativeForTest(AudioOut2QueueLevelFunctionForTest function);
#endif
#if defined(KYTY_FEX_GUEST) && defined(KYTY_FEX_TEST_HOOKS)
void AudioOut2PhaseHookForTest(void (*hook)(unsigned,unsigned,uint64_t,uint64_t));
unsigned AudioOut2HeldForTest();
// CPU fixture only: try the real E mutex exclusively, optionally run a witness while held, then release it by RAII.
bool TryExclusiveEpochForTest(void (*held)()=nullptr);
#if defined(KYTY_FEX_GUEST)
// One CPU fixture: real other-thread R contention, shared IME capture/emission; exit observed before join/checks.
bool ImeRegistryOwnerDiagnosticForTest();
#endif
#endif

} // namespace Loader::FexGuest

#endif /* KYTY_FEX_FEXGUEST_H_ */
