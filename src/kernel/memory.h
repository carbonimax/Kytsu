#ifndef EMULATOR_INCLUDE_EMULATOR_KERNEL_MEMORY_H_
#define EMULATOR_INCLUDE_EMULATOR_KERNEL_MEMORY_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/guestMemory.h"
#include "common/virtualMemory.h"
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace Loader { class RuntimeLinker; }
namespace Loader::FexGuest { class GpuCodeAuthority; struct LoaderAuthority; }

namespace Libs::Graphics {
class RenderContext;
class Pm4Execution;
enum class PageFaultAccess;
struct GuestGpuScopeRetry;
} // namespace Libs::Graphics

namespace Libs::LibKernel::Memory {

struct LoaderStagingSpan { uint64_t offset=0,size=0; const uint8_t* bytes=nullptr; };
struct LoaderRelocationCell { uint64_t offset=0,value=0; };
struct LoaderStagingReceipt {
 uint64_t base=0,size=0,generation_before=0,generation=0,segments=0,copied=0,verified=0;
 bool effect_started=false,retained=false,complete=false;
 uint64_t relocation_stores=0,relocation_verified=0;
 bool relocations_complete=false;
 const char* stage="NOT_STARTED";
};
// VM stays retained until explicit transfer or process termination; destruction only discards this capability.
struct LoaderPrivateStaging final:LoaderStagingReceipt {
 LoaderPrivateStaging()=default;
 LoaderPrivateStaging(const LoaderPrivateStaging&)=delete;
 LoaderPrivateStaging& operator=(const LoaderPrivateStaging&)=delete;
};

// The factory owns only Direct command storage. HLE inventory and resource/coherence admission are separate.
class DirectPm4ReadLease final {
public:
 [[nodiscard]] uint64_t GuestAddress() const noexcept { return m_guest_address; }
 [[nodiscard]] std::span<const uint32_t> Commands() const noexcept { return m_commands; }
 ~DirectPm4ReadLease()=default;
 DirectPm4ReadLease(const DirectPm4ReadLease&)=delete;
 DirectPm4ReadLease& operator=(const DirectPm4ReadLease&)=delete;
private:
 friend std::shared_ptr<const DirectPm4ReadLease> RetainDirectPm4Root(uint64_t,uint32_t,bool*);
 DirectPm4ReadLease(std::shared_ptr<void> backing,uint64_t address,std::span<const uint32_t> commands):m_backing(std::move(backing)),m_guest_address(address),m_commands(commands) {}
 std::shared_ptr<void> m_backing;
 uint64_t m_guest_address;
 std::span<const uint32_t> m_commands;
};
// busy: when given, a refusal for a live DirectCpu access or a pending, unpoisoned mutation over the root's bytes (both end on their own)
// sets it and prints nothing, so the caller may retry; every other refusal prints and leaves it false.
[[nodiscard]] std::shared_ptr<const DirectPm4ReadLease> RetainDirectPm4Root(uint64_t address,uint32_t dwords,bool* busy=nullptr);
[[nodiscard]] bool ArmPm4MemoryWake() noexcept;
void DisarmPm4MemoryWake() noexcept;
// Wait tickets are unique. A zero ticket means the readiness probe already succeeded.
[[nodiscard]] uint64_t ArmPm4ReleaseWake(bool exclusive, bool shared, bool probe) noexcept;
[[nodiscard]] bool Pm4ReleasePending() noexcept;
[[nodiscard]] std::chrono::steady_clock::time_point DisarmPm4ReleaseWake() noexcept;
// PERF g_holder: the CP refusals on G (memory operation mutex), by site and by guard holder.
enum class CpGSite : uint8_t { None,Lease,SrtShared,Prefix,GenerationShared,GenerationExclusive,Other,Count };
// GPU thread: the site of the last refusal on G of the current CP slice (cleared by CommandProcessor::Process).
inline thread_local CpGSite t_cp_g_site=CpGSite::None;
void NoteCpGRefusal(CpGSite site) noexcept;
void NoteCpGSleep(CpGSite site,uint64_t ns,bool new_episode) noexcept;
void ReportGHandoff(double seconds);
// Set by the FEX dispatcher: the HLE import the calling thread runs, nullptr outside one (PERF g_holder labels the guard holder).
inline const char* (*g_hle_import_name)() noexcept=nullptr;
#if defined(KYTY_FEX_TEST_HOOKS)
uint64_t DirectPm4MutationCallsForTest();
#endif

enum class DirectCpuAccess { Read64,Write64,Write32,ReadSpan,SrtReadSpan,Pm4ReadSpan,GpuWriteSpan,Read32,GpuDrawWriteSpan,GpuSrtReadSpan,GpuResourceSpan };
struct DirectGuardOwner {
 uint64_t token=0,incarnation=0;
 bool operator==(const DirectGuardOwner&) const=default;
 explicit operator bool() const noexcept { return token && incarnation; }
};
inline constexpr uint64_t DirectCpuReadSpanLimit=256u*1024u;
inline constexpr uint64_t DirectGpuWriteSpanLimit=8u*1024u*1024u; // Bounded temporary fill output; code, PM4 and CPU read budgets stay separate.
inline constexpr uint64_t DirectPm4DmaCopyAlignment=0x1000;
inline constexpr uint64_t DirectPm4DmaCopyLimit=0x10000;
inline constexpr uint32_t DirectPm4ComputeDmaCopySize=0x00bdd800;
inline constexpr bool DirectPm4MemoryDmaSupported(std::span<const uint32_t> words,uint64_t src,uint64_t dst,uint64_t size,bool graphics) noexcept {
 if(words.size()!=7 || words[0]!=0xc0055000u || !src || !dst || !size ||
    src!=(uint64_t(words[2])|(uint64_t(words[3])<<32)) || dst!=(uint64_t(words[4])|(uint64_t(words[5])<<32)) ||
    (src<dst ? dst-src : src-dst)<size) return false;
 // The copy retires earlier GPU work itself, so RAW_WAIT (bit 30) adds nothing.
 if(graphics) return words[1]==0xe6304000u && size<=DirectPm4DmaCopyLimit &&
    (words[6]&~0x40000000u)==size && (src|dst)%sizeof(uint32_t)==0 && size%DirectPm4DmaCopyAlignment==0;
 return words[1]==0x66304000u && size==DirectPm4ComputeDmaCopySize && words[6]==size && src%0x400u==0 && dst%0x100u==0;
}
inline constexpr uint32_t DirectPm4BlockWriteDwords=64;
inline constexpr uint32_t DirectPm4WriteDataSize(std::span<const uint32_t> words) noexcept {
 if(words.size()<5 || words.size()>4+DirectPm4BlockWriteDwords ||
    words[0]!=(0xc0003700u|(uint32_t(words.size()-2)<<16))) return 0;
 const auto control=words[1];
 if(control&0x00010000u) {
  // Existing graphics occlusion-report write: only the last dword survives.
  return words.size()==4+DirectPm4BlockWriteDwords && (control&~0x00100000u)==0x40010200u ? sizeof(uint32_t) : 0;
 }
 // Native WriteData uses the same consecutive memory path for selectors 0, 2, 4 and 5.
 // AGC encodes the cache policy and write-confirm hints in bits 25–26 and 20.
 const auto destination=control&~0x06100000u;
 if(destination!=0 && destination!=0x100u && destination!=0x200u && destination!=0x40000200u) return 0;
 return uint32_t(words.size()-4)*sizeof(uint32_t);
}
inline constexpr uint64_t DirectPm4OcclusionLanes=16;
inline constexpr uint64_t DirectPm4OcclusionSpan=(DirectPm4OcclusionLanes*2-1)*sizeof(uint64_t);
inline constexpr uint64_t DirectGpuDrawSpanLimit=32u*1024u*1024u; // One buffer-like resource, DMA footprint or depth/stencil/HTile plane.
// Backing for large image descriptors and color targets (3840x2176 at 64 bpp), and the aggregate of one depth target's
// staged planes: a 3840x2176 D32 Z plane, its S8 plane and HTile total 0x28f0000.
inline constexpr uint64_t DirectGpuResourceSpanLimit=64u*1024u*1024u;
inline constexpr uint64_t DirectGpuDepthArrayReadSize=1536ull*1536*4*16;
enum class DirectCpuStatus { Ready,RetryMutation,InvalidRange,AccessDenied,UnsupportedDomain,CoherenceUnavailable,RetryAuthority };
[[nodiscard]] DirectCpuStatus FindRetainedDirectPm4Root(uint64_t address,std::shared_ptr<const DirectPm4ReadLease>& out);
// Identity view without a guest root:
// the commands the CP reads in place, a queued or running submission and each IB/CALL/chain buffer the CP decoded, stay
// registered while the returned owner lives. An unmap over a registered span refuses (DirectPm4UnmapBusy, DirectCpuMutation::
// Begin), as for a biased root lease, and so does a protection change that removes the host read rights. Empty owner: guard
// off. `entered` (before the first read or validation of the span): RetryMutation while a VM mutation over the span is
// pending, RetryAuthority while the pending-mutation lock stays busy (a few tries), CoherenceUnavailable over a poisoned
// pending range (never ends: stop by name); the owner is then empty and nothing may read the span.
[[nodiscard]] bool IdentityPm4Guard() noexcept;
[[nodiscard]] std::shared_ptr<const void> RetainIdentityPm4(uint64_t address,uint64_t bytes,DirectCpuStatus* entered=nullptr);
// A guest submitting thread: RetainIdentityPm4 with `entered`; Ready with an empty owner when the guard is off. The owner of the
// same span this thread registered last is shared while it lives. `wait`: a pending mutation is waited out (GuestStallLimit at
// most, 1 ms sleeps); the caller must hold no lock the mutation needs (a guest thread drops E first).
[[nodiscard]] DirectCpuStatus HoldIdentityPm4(uint64_t address,uint64_t bytes,std::shared_ptr<const void>& out,bool wait);
// A registered span shares a host page with this range (false with the guard off). Authoritative under the unmap's locks only;
// elsewhere a hint (a retry loop may skip its costly work while it holds; `quiet`: no IDENTITY_PM4_LIVE line).
[[nodiscard]] bool IdentityPm4Busy(uint64_t address,uint64_t size,bool quiet=false);
inline constexpr uint64_t DirectPm4ContextUsable=1ull<<0;
inline constexpr uint64_t DirectPm4OwnPage=1ull<<1;
inline constexpr uint64_t DirectPm4OwnExact=1ull<<2;
inline constexpr uint64_t DirectPm4ForeignPage=1ull<<3;
inline constexpr uint64_t DirectPm4ForeignExact=1ull<<4;
inline constexpr uint64_t DirectPm4FirstIsOwn=1ull<<5;
// Synchronous compute refusal only; absent detail slots are named by fields, never inferred from zero.
struct GpuCodeRefusal {
 enum class Metadata { NotExercised, Absent, FoundInvalid, Selected };
 const char* site;
 const char* fields;
 const char* literal;
 const char* inventory_branch;
 uint64_t cs,index,count,bytes,type,domain,selected_generation,current_generation;
 std::array<uint64_t,10> details;
 Metadata metadata;
 DirectCpuStatus status;
 bool claimed,resumed,domain_present,selected_generation_present,current_generation_present;
};
static_assert(std::is_trivial_v<GpuCodeRefusal> && sizeof(GpuCodeRefusal)<=256);
inline thread_local GpuCodeRefusal* g_gpu_code_refusal=nullptr;
// Set only around a CP scalar read (WAIT_REG_MEM, COND_EXEC) that names its refusal: a Read32/Read64 refusal then records a site.
inline thread_local bool t_scalar_read_diagnose=false;
class GpuCodeRefusalScope final {
public:
 explicit GpuCodeRefusalScope(GpuCodeRefusal& record) noexcept:previous(g_gpu_code_refusal) { g_gpu_code_refusal=&record; }
 ~GpuCodeRefusalScope() { g_gpu_code_refusal=previous; }
 GpuCodeRefusalScope(const GpuCodeRefusalScope&)=delete;
 GpuCodeRefusalScope& operator=(const GpuCodeRefusalScope&)=delete;
private:
 GpuCodeRefusal* previous;
};
// An unbound recursive/shared entry cannot consume its caller's compute record.
class GpuCodeRefusalInvocation final {
public:
 GpuCodeRefusalInvocation() noexcept:previous(g_gpu_code_refusal),claimed(previous && !previous->claimed) { if(claimed) previous->claimed=true; else g_gpu_code_refusal=nullptr; }
 ~GpuCodeRefusalInvocation() { if(claimed) previous->claimed=false; g_gpu_code_refusal=previous; }
 GpuCodeRefusalInvocation(const GpuCodeRefusalInvocation&)=delete;
 GpuCodeRefusalInvocation& operator=(const GpuCodeRefusalInvocation&)=delete;
private:
 GpuCodeRefusal* previous;
 bool claimed;
};
inline DirectCpuStatus GpuCodeRefuse(const char* site,const char* fields="none",std::array<uint64_t,10> details={},const char* literal=nullptr,const char* inventory_branch=nullptr,DirectCpuStatus status=DirectCpuStatus::UnsupportedDomain) noexcept {
 if(auto* record=g_gpu_code_refusal; record && !record->site) { record->site=site;record->fields=fields;record->details=details;record->literal=literal;record->inventory_branch=inventory_branch;record->status=status; }
 return status;
}
struct DirectCpuAlias { uint64_t address,size; };
struct AgcSetFlipView { uint64_t address,size,physical; bool operator==(const AgcSetFlipView&) const=default; };
struct DirectCpuReadProof { uint64_t physical; std::span<const uint32_t> words; std::span<const DirectCpuAlias> aliases; };
enum class GpuCodeRoute:uint8_t { DirectOnly, Compute, RetainedDraw };
struct GpuCodeIdentity {
 uint64_t domain=0,vm_generation=0,storage_address=0,storage_size=0;
 struct DirectIdentity {
  uint64_t physical=0,storage_physical=0;
  std::shared_ptr<void> backing;
  struct Mapping { uint64_t address,size,physical;int protection;bool operator==(const Mapping&) const=default; };
  std::vector<Mapping> mappings;
  std::vector<std::pair<uint64_t,uint64_t>> allocations;
 };
 std::optional<DirectIdentity> direct;
 void Swap(GpuCodeIdentity& other) noexcept {
  using std::swap;
  swap(domain,other.domain);swap(vm_generation,other.vm_generation);swap(storage_address,other.storage_address);swap(storage_size,other.storage_size);direct.swap(other.direct);
 }
};
static_assert(std::is_nothrow_move_constructible_v<GpuCodeIdentity::DirectIdentity> && std::is_nothrow_swappable_v<GpuCodeIdentity::DirectIdentity>);
inline constexpr size_t GpuCodeAliasLimit=128,GpuCodeTableLimit=4096;
class GpuCodeScratch final {
public:
 GpuCodeScratch();
 ~GpuCodeScratch();
 [[nodiscard]] DirectCpuStatus Prepare(); // Allocation and pending-vector reserve, only before E/R/G.
 struct Impl;
 Impl& Data() { return *m_impl; }
private:
 std::unique_ptr<Impl> m_impl;
};
[[nodiscard]] DirectCpuStatus TryGpuCodeVmGeneration(uint64_t& out);
// The exclusive SetFlip caller owns this witness until the synchronous command returns.
inline std::atomic<const char*> g_set_flip_cp_phase{"idle"};
enum class CommandOriginGuest:uint8_t { Unknown=0, ReadMemory=1, FaultWindowAsync=2, FaultWindowSync=3, UnmapMemory=4, PrivateMemoryEffect=5, SetFlipMemoryEffect=6, PrivateRuntimeAllocation=7, EopLabelRepair=8, SetFlipImeProjection=9, SetFlipAgcDcb=10, SetFlipSystemEvent=11, SetFlipHttpEpoll=12, SetFlipAgcFuseHalves=13, SetFlipAgcFusedSize=14, SetFlipMapNamedFlexible=15, FreshRuntimeUnmap=16, RuntimeReleaseUnmap=17, AvPlayerFrame=18, DirectGuardRestore=19, RetainedImageFault=20 };
[[nodiscard]] constexpr bool IsRuntimeUnmap(CommandOriginGuest origin) noexcept {
 return origin==CommandOriginGuest::FreshRuntimeUnmap || origin==CommandOriginGuest::RuntimeReleaseUnmap;
}
// How long one phase of a guest wait may last before the process stops with a named reason. A loaded host can leave the
// holder unscheduled for seconds, so a shorter limit would stop a healthy guest.
inline constexpr auto GuestStallLimit=std::chrono::seconds(30);
// One consumer owns the deadline and admission across CP returns; cancellation never waits for a mutex.
struct GpuCodePreparation {
 enum class Phase { Selecting, Submit, Retiring, Ready, Closed };
 enum class CancelReason:uint8_t { Unknown=1, PreparationDestructor=2, CheckClose=3, RetiredPhase=4, SelectionDestructor=5, SelectionFail=6, SnapshotComplete=7, ProcessCommandsCommand=8, ThreadRunCommand=9, ThreadRunStop=10, SchedulerShutdown=11, FenceMode=12, PreSubmit=13, SubmittedFenceCap=14, FreeFenceCap=15, FenceAbsent=16, FenceIncompatible=17, ProcessCommandsReadMemory=18, ThreadRunReadMemory=19, ProcessCommandsFaultWindowAsync=20, ThreadRunFaultWindowAsync=21, ProcessCommandsFaultWindowSync=22, ThreadRunFaultWindowSync=23, ProcessCommandsUnmapMemory=24, ThreadRunUnmapMemory=25, ProcessCommandsPrivateMemoryEffect=26, ThreadRunPrivateMemoryEffect=27, ProcessCommandsSetFlipMemoryEffect=28, ThreadRunSetFlipMemoryEffect=29, ProcessCommandsPrivateRuntimeAllocation=30, ThreadRunPrivateRuntimeAllocation=31, ProcessCommandsEopLabelRepair=32, ThreadRunEopLabelRepair=33, ProcessCommandsSetFlipImeProjection=34, ThreadRunSetFlipImeProjection=35, ProcessCommandsSetFlipAgcDcb=36, ThreadRunSetFlipAgcDcb=37, ProcessCommandsSetFlipSystemEvent=38, ThreadRunSetFlipSystemEvent=39, ProcessCommandsSetFlipHttpEpoll=40, ThreadRunSetFlipHttpEpoll=41, ProcessCommandsSetFlipAgcFuseHalves=42, ThreadRunSetFlipAgcFuseHalves=43, ProcessCommandsSetFlipAgcFusedSize=44, ThreadRunSetFlipAgcFusedSize=45, ProcessCommandsSetFlipMapNamedFlexible=46, ThreadRunSetFlipMapNamedFlexible=47, ProcessCommandsAvPlayerFrame=51, ThreadRunAvPlayerFrame=52, ProcessCommandsDirectGuardRestore=56, ThreadRunDirectGuardRestore=57 };
 enum class CheckPoint:uint8_t { Unknown=0, SelectionLive=1, SelectionRetry=2, SelectionEntry=3, SelectionPostCopy=4, SchedulerEntry=5, SchedulerCallbacks=6, SchedulerRetirement=7, BeginCopy=8, Retired=9 };
 static_assert(std::atomic<uint8_t>::is_always_lock_free);
 static_assert(sizeof(std::atomic<uint8_t>)==sizeof(std::atomic<bool>) && alignof(std::atomic<uint8_t>)==alignof(std::atomic<bool>));
private:
 static constexpr uint8_t InterruptedAgcDcb=48,InterruptedUnmap=49,InterruptedPacketBoundaryUnmap=50,
                          InterruptedAvPlayerFrame=53,InterruptedPacketBoundaryAvPlayerFrame=54,
                          InterruptedDrawAgcDcb=55,InterruptedDirectGuardRestore=58,InterruptedPacketBoundaryDirectGuardRestore=59,InterruptedPacketBoundaryDrawAgcDcb=60,
                          InterruptedReadMemory=61,InterruptedPacketBoundaryReadMemory=62;
 static_assert(InterruptedAgcDcb>uint8_t(CancelReason::ThreadRunSetFlipMapNamedFlexible));
 static_assert(InterruptedAvPlayerFrame>uint8_t(CancelReason::ThreadRunAvPlayerFrame));
 static_assert(InterruptedDrawAgcDcb<uint8_t(CancelReason::ProcessCommandsDirectGuardRestore) && InterruptedDirectGuardRestore>uint8_t(CancelReason::ThreadRunDirectGuardRestore));
 static_assert(InterruptedReadMemory>uint8_t(CancelReason::ThreadRunDirectGuardRestore));
 // InterruptedCommand|reason: a served command recaptures without retaining the consumer, whose bodies (WithFreshProgramRange) refuse one.
 static constexpr uint8_t InterruptedCommand=0x40;
 static_assert(InterruptedPacketBoundaryReadMemory<InterruptedCommand && uint8_t(CancelReason::ThreadRunDirectGuardRestore)<InterruptedCommand);
 static bool IsCommandRecapture(uint8_t state) noexcept { return (state&0xc0)==InterruptedCommand; }
 static bool IsRecapture(uint8_t state) noexcept {
  return IsCommandRecapture(state) || state==InterruptedUnmap || state==InterruptedPacketBoundaryUnmap ||
         state==InterruptedAvPlayerFrame || state==InterruptedPacketBoundaryAvPlayerFrame ||
         state==InterruptedDrawAgcDcb || state==InterruptedPacketBoundaryDrawAgcDcb || state==InterruptedDirectGuardRestore || state==InterruptedPacketBoundaryDirectGuardRestore ||
         state==InterruptedReadMemory || state==InterruptedPacketBoundaryReadMemory;
 }
 std::atomic<uint8_t> encoded_state {0};
 // Written only on the GPU thread. A video recapture can keep AGC pending until the selection is abandoned.
 bool video_with_agc_dcb=false;
public:
 bool compute_retry_eligible=false;
 bool draw_retry_eligible=false;
 std::atomic<bool> copying {false};
 Phase phase=Phase::Selecting;
 uint64_t tick=0;
 const void* consumer=nullptr;
 std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::now()+GuestStallLimit;
 ~GpuCodePreparation() { Cancel(CancelReason::PreparationDestructor); }
 void Cancel(CancelReason reason=CancelReason::Unknown) noexcept {
  const auto raw=uint8_t(reason);
  const bool named=(raw>=uint8_t(CancelReason::Unknown) && raw<=uint8_t(CancelReason::ThreadRunSetFlipMapNamedFlexible)) ||
                   reason==CancelReason::ProcessCommandsAvPlayerFrame || reason==CancelReason::ThreadRunAvPlayerFrame ||
                   reason==CancelReason::ProcessCommandsDirectGuardRestore || reason==CancelReason::ThreadRunDirectGuardRestore;
  const auto stored=named ? raw : uint8_t(CancelReason::Unknown);
  encoded_state.store(stored,std::memory_order_release);
 }
 // Always returns false: no call reports a read recapture.
 bool CancelForCommand(CancelReason reason,bool packet_boundary=false) noexcept;
 [[nodiscard]] uint8_t CancellationState() const noexcept { return encoded_state.load(std::memory_order_acquire); }
 [[nodiscard]] bool Interrupted() const noexcept { return encoded_state.load(std::memory_order_acquire)==InterruptedAgcDcb; }
 [[nodiscard]] bool InterruptedForRecapture() const noexcept { return IsRecapture(encoded_state.load(std::memory_order_acquire)); }
 [[nodiscard]] bool ReadmitAgcDcb(std::chrono::steady_clock::time_point now) noexcept;
 [[nodiscard]] DirectCpuStatus CheckRequestBudget(std::chrono::steady_clock::time_point now) noexcept {
  if((Interrupted() || InterruptedForRecapture()) && now<deadline) return DirectCpuStatus::Ready;
  return Check(now,false,CheckPoint::SelectionRetry);
 }
 static void ReplaceSlot(std::shared_ptr<GpuCodePreparation>& slot,const std::shared_ptr<GpuCodePreparation>& next) noexcept {
  // Losing the scheduler slot fails the old selection, including any unconsumed permission. A command recapture, which retains
  // no consumer, already restarts its selection from scratch: it keeps that state.
  if(slot && slot!=next && !IsCommandRecapture(slot->CancellationState())) slot->Cancel(CancelReason::SelectionFail);
  slot=next;
 }
 [[nodiscard]] bool Reserved() const noexcept { return (encoded_state.load(std::memory_order_acquire)==0) || copying.load(std::memory_order_acquire); }
 // An interrupted capture releases the renderer reservation while its PM4 packet still owns the retry.
 [[nodiscard]] bool RetainsConsumer() const noexcept { return Reserved() || Interrupted() || (InterruptedForRecapture() && !IsCommandRecapture(encoded_state.load(std::memory_order_acquire))); }
 [[nodiscard]] DirectCpuStatus BeginCopy(std::chrono::steady_clock::time_point now) noexcept {
  copying.store(true,std::memory_order_release);
  const auto status=Check(now,false,CheckPoint::BeginCopy);
  if(status!=DirectCpuStatus::Ready) { EndCopy();return DirectCpuStatus::CoherenceUnavailable; }
  if(phase!=Phase::Ready) { GpuCodeRefuse("preparation.begin_copy_phase","phase,tick",{uint64_t(phase),tick},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);EndCopy();return DirectCpuStatus::CoherenceUnavailable; }
  return DirectCpuStatus::Ready;
 }
 void EndCopy() noexcept { copying.store(false,std::memory_order_release);copying.notify_all(); }
 [[nodiscard]] DirectCpuStatus Check(std::chrono::steady_clock::time_point now,bool callbacks=false,CheckPoint check_point=CheckPoint::Unknown) noexcept {
  const char* site=nullptr;
  const auto state=encoded_state.load(std::memory_order_acquire);
  auto cancel_reason=state;
  if(state==InterruptedAgcDcb || state==InterruptedDrawAgcDcb) cancel_reason=uint8_t(CancelReason::ThreadRunSetFlipAgcDcb);
  if(state==InterruptedUnmap) cancel_reason=uint8_t(CancelReason::ThreadRunUnmapMemory);
  if(state==InterruptedPacketBoundaryUnmap) cancel_reason=uint8_t(CancelReason::ProcessCommandsUnmapMemory);
  if(state==InterruptedAvPlayerFrame) cancel_reason=uint8_t(CancelReason::ThreadRunAvPlayerFrame);
  if(state==InterruptedPacketBoundaryAvPlayerFrame) cancel_reason=uint8_t(CancelReason::ProcessCommandsAvPlayerFrame);
  if(state==InterruptedDirectGuardRestore) cancel_reason=uint8_t(CancelReason::ThreadRunDirectGuardRestore);
  if(state==InterruptedPacketBoundaryDirectGuardRestore) cancel_reason=uint8_t(CancelReason::ProcessCommandsDirectGuardRestore);
  if(state==InterruptedPacketBoundaryDrawAgcDcb) cancel_reason=uint8_t(CancelReason::ProcessCommandsSetFlipAgcDcb);
  if(state==InterruptedReadMemory) cancel_reason=uint8_t(CancelReason::ThreadRunReadMemory);
  if(state==InterruptedPacketBoundaryReadMemory) cancel_reason=uint8_t(CancelReason::ProcessCommandsReadMemory);
  if(IsCommandRecapture(state)) cancel_reason=state&0x3f;
  if(cancel_reason!=0) site="preparation.cancelled";
  else if(now>=deadline) site="preparation.deadline";
  else if(callbacks) site="preparation.callbacks";
  if(site) { GpuCodeRefuse(site,"phase,tick,now,deadline,cancel_reason,check_point",{uint64_t(phase),tick,uint64_t(now.time_since_epoch().count()),uint64_t(deadline.time_since_epoch().count()),cancel_reason,uint64_t(check_point)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);Cancel(CancelReason::CheckClose);phase=Phase::Closed;return DirectCpuStatus::CoherenceUnavailable; }
  return DirectCpuStatus::Ready;
 }
 [[nodiscard]] DirectCpuStatus Retired(std::chrono::steady_clock::time_point now,bool retired) noexcept {
  const auto status=Check(now,false,CheckPoint::Retired);if(status!=DirectCpuStatus::Ready) return status;
  if(phase!=Phase::Retiring && phase!=Phase::Ready) { GpuCodeRefuse("preparation.retired_phase","phase,tick",{uint64_t(phase),tick},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);Cancel(CancelReason::RetiredPhase);phase=Phase::Closed;return DirectCpuStatus::CoherenceUnavailable; }
  if(!retired) return DirectCpuStatus::RetryAuthority;
  phase=Phase::Ready;return DirectCpuStatus::Ready;
 }
};
[[nodiscard]] constexpr GpuCodePreparation::CancelReason GpuCodeCommandCancelReason(GpuCodePreparation::CancelReason edge,CommandOriginGuest origin) noexcept {
 using Reason=GpuCodePreparation::CancelReason;
 if(edge!=Reason::ProcessCommandsCommand && edge!=Reason::ThreadRunCommand) return uint8_t(edge)==0 ? Reason::Unknown : edge;
 const bool process=edge==Reason::ProcessCommandsCommand;
 switch(origin) {
  case CommandOriginGuest::RetainedImageFault:
  case CommandOriginGuest::ReadMemory: return process ? Reason::ProcessCommandsReadMemory : Reason::ThreadRunReadMemory;
  case CommandOriginGuest::FaultWindowAsync: return process ? Reason::ProcessCommandsFaultWindowAsync : Reason::ThreadRunFaultWindowAsync;
  case CommandOriginGuest::FaultWindowSync: return process ? Reason::ProcessCommandsFaultWindowSync : Reason::ThreadRunFaultWindowSync;
  case CommandOriginGuest::FreshRuntimeUnmap:
  case CommandOriginGuest::RuntimeReleaseUnmap:
  case CommandOriginGuest::UnmapMemory: return process ? Reason::ProcessCommandsUnmapMemory : Reason::ThreadRunUnmapMemory;
  case CommandOriginGuest::PrivateMemoryEffect: return process ? Reason::ProcessCommandsPrivateMemoryEffect : Reason::ThreadRunPrivateMemoryEffect;
  case CommandOriginGuest::DirectGuardRestore: return process ? Reason::ProcessCommandsDirectGuardRestore : Reason::ThreadRunDirectGuardRestore;
  case CommandOriginGuest::SetFlipMemoryEffect: return process ? Reason::ProcessCommandsSetFlipMemoryEffect : Reason::ThreadRunSetFlipMemoryEffect;
  case CommandOriginGuest::AvPlayerFrame: return process ? Reason::ProcessCommandsAvPlayerFrame : Reason::ThreadRunAvPlayerFrame;
  case CommandOriginGuest::PrivateRuntimeAllocation: return process ? Reason::ProcessCommandsPrivateRuntimeAllocation : Reason::ThreadRunPrivateRuntimeAllocation;
  case CommandOriginGuest::EopLabelRepair: return process ? Reason::ProcessCommandsEopLabelRepair : Reason::ThreadRunEopLabelRepair;
  case CommandOriginGuest::SetFlipImeProjection: return process ? Reason::ProcessCommandsSetFlipImeProjection : Reason::ThreadRunSetFlipImeProjection;
  case CommandOriginGuest::SetFlipAgcDcb: return process ? Reason::ProcessCommandsSetFlipAgcDcb : Reason::ThreadRunSetFlipAgcDcb;
  case CommandOriginGuest::SetFlipSystemEvent: return process ? Reason::ProcessCommandsSetFlipSystemEvent : Reason::ThreadRunSetFlipSystemEvent;
  case CommandOriginGuest::SetFlipHttpEpoll: return process ? Reason::ProcessCommandsSetFlipHttpEpoll : Reason::ThreadRunSetFlipHttpEpoll;
  case CommandOriginGuest::SetFlipAgcFuseHalves: return process ? Reason::ProcessCommandsSetFlipAgcFuseHalves : Reason::ThreadRunSetFlipAgcFuseHalves;
  case CommandOriginGuest::SetFlipAgcFusedSize: return process ? Reason::ProcessCommandsSetFlipAgcFusedSize : Reason::ThreadRunSetFlipAgcFusedSize;
  case CommandOriginGuest::SetFlipMapNamedFlexible: return process ? Reason::ProcessCommandsSetFlipMapNamedFlexible : Reason::ThreadRunSetFlipMapNamedFlexible;
  default: return edge;
 }
}
[[nodiscard]] DirectCpuStatus TryGpuCodeAdmission(const std::shared_ptr<GpuCodePreparation>& preparation);
#if defined(KYTY_FEX_GUEST)
// Ready, RetryMutation (VM busy: transient, `stage` names the cause) or a refusal.
[[nodiscard]] DirectCpuStatus CheckVideoOutGpuReadMapping(uint64_t data_address,uint64_t data_size,uint64_t metadata_address,uint64_t metadata_size,const char*& stage);
#endif
struct DirectCpuRecord;
struct DirectCpuRetainedSet;
[[nodiscard]] const char* ReadbackCpuAccess(const DirectCpuRecord* record) noexcept;
// The caller retains the writer through retirement of the GPU work that produced source.
[[nodiscard]] bool PublishRetiredDirectGpuBacking(const DirectCpuRecord& writer,uint64_t address,std::span<const uint8_t> source) noexcept;
#if defined(KYTY_FEX_GUEST)
// DirectGuestBits bit 4. The VM generation read under a shared hold of the memory operation mutex and the VirtualRanges
// mutex, both in try: they exclude its writers (pending under the exclusive hold, generation under the VirtualRanges mutex),
// not the shared readers nor the unescalated guard holders, which write neither.
[[nodiscard]] DirectCpuStatus TryGpuCodeVmGenerationGuard(uint64_t& out,bool cp_retry=false);
// DirectGuestBits bit 4: TryGpuCodeClean (a predicate, try-locks only) on the tracker pages of the code's own logical
// range, not on the other views of its physical bytes; inside the capture window.
// `direct_draw`: the direct draw route, with no capture window (RenderContext::TryGpuCodeClean).
[[nodiscard]] DirectCpuStatus TryGpuCodeCleanDirect(uint64_t address,uint64_t size,bool direct_draw=false);
// DirectGuestBits bit 4: the DirectCpu table mutex in try. Held across the direct copies, no access, pending mutation or
// capture reservation registers meanwhile. Released before the current path, which takes it again.
[[nodiscard]] std::unique_lock<std::mutex> TryGpuCodeDirectTables();
// Under it, what the current path's reservation and clean of every alias give it (BeginGpuCode, CaptureDirectGpuCode):
// refused while any DirectCpu access is live, a pending mutation meets the code's tracker pages, or another CPU view maps
// their physical bytes. VirtualRanges then PhysicalMemory mutexes in try, the capture's order.
[[nodiscard]] DirectCpuStatus GpuCodeSoleView(const std::unique_lock<std::mutex>& tables,uint64_t address,uint64_t size);
// Direct draw route: the same verdict, its VM part (storage shape, other views) remembered per tracker page span
// until the next VirtualRanges or PhysicalMemory mapping edit starts; `remembered` tells whether it was. The live accesses and
// pending mutations are checked each time. GPU thread. `physical`: the span's physical start of a Direct verdict, none for code.
[[nodiscard]] DirectCpuStatus GpuCodeSoleViewDirect(const std::unique_lock<std::mutex>& tables,uint64_t address,uint64_t size,bool* remembered=nullptr,std::optional<uint64_t>* physical=nullptr);
// Direct draw route: TryGpuCodeVmGenerationGuard tried again for a bounded time while one of its locks is held
// (RetryAuthority), not on a pending VM transaction. Call it holding no lock. `waited_ns`: the time past the first try.
[[nodiscard]] DirectCpuStatus ReadGpuCodeVmGenerationDirect(uint64_t& out,uint64_t* waited_ns=nullptr);
// With stale_selection, report generation-only failures to the caller that can restart selection.
[[nodiscard]] DirectCpuStatus CaptureDirectGpuCode(const Loader::FexGuest::GpuCodeAuthority& authority,uint64_t address,std::span<uint32_t> destination,uint64_t expected_generation,GpuCodeIdentity& out,GpuCodeScratch& scratch,GpuCodeRoute route=GpuCodeRoute::DirectOnly,std::span<const std::shared_ptr<const DirectCpuRecord>> retained_writers={},bool* stale_selection=nullptr);
#endif
class DirectCpuLease;
enum class DirectGpuResourceAccess:uint8_t { Read=1,Write=2,ReadWrite=3 };
inline constexpr uint64_t DirectGpuDrawPm4BufferSize=0x100;
struct DirectGpuResourceRequest {
 uint64_t address=0,size=0;
 DirectGpuResourceAccess access=DirectGpuResourceAccess::Read;
 // An exact sampled DCC read may share a page with this draw's DCC writer, retained for the active draw.
 const DirectCpuLease* shared_draw_dcc_keys=nullptr;
 bool sampled_draw_dcc=false;
 // This read is uploaded privately. The PM4 overlap check uses exact bytes, while page ownership is retained.
 std::shared_ptr<const DirectPm4ReadLease> staged_before_draw_root;
 // Qualified read-only D32F view of the full 16-layer backing.
 bool depth_array_read=false;
 // Exact CP store inside the widened cache footprint.
 DirectCpuAlias pm4_write{};
 // Set on the logical request to permit a private copy, and on the admitted request only when used.
 bool pm4_exact_read=false;
 [[nodiscard]] bool ExactFootprint() const noexcept { return sampled_draw_dcc || bool(staged_before_draw_root) || pm4_exact_read; }
};
class DirectGpuResourceBatch;
class DirectPm4Write;
struct DirectGpuDrawAttachment {
 const DirectCpuLease* lease;
 std::span<uint8_t> before;
 std::span<const uint8_t> after;
 bool completion_word_last=false;
};
class DirectCpuLease final {
public:
 DirectCpuLease()=default;
 ~DirectCpuLease()=default;
 DirectCpuLease(const DirectCpuLease&)=delete;
 DirectCpuLease& operator=(const DirectCpuLease&)=delete;
 DirectCpuLease(DirectCpuLease&&) noexcept=default;
 DirectCpuLease& operator=(DirectCpuLease&&) noexcept=default;
 [[nodiscard]] uint64_t GuestAddress() const noexcept;
 [[nodiscard]] uint64_t StorageAddress() const noexcept;
 [[nodiscard]] uint64_t StorageSize() const noexcept;
 [[nodiscard]] DirectCpuAccess Access() const noexcept;
 [[nodiscard]] uint64_t Width() const noexcept;
 [[nodiscard]] std::span<const DirectCpuAlias> Aliases() const noexcept;
 [[nodiscard]] std::span<const DirectCpuAlias> ExactReadAliases() const noexcept;
 [[nodiscard]] bool SharesPm4Page() const noexcept;
 [[nodiscard]] const char* ReadbackCpuAccess() const noexcept;
 [[nodiscard]] uint64_t Load64() const noexcept;
 [[nodiscard]] uint32_t Load32() const noexcept;
 void Store64(uint64_t value) const noexcept;
 void Store32(uint32_t value) const noexcept;
 [[nodiscard]] DirectCpuStatus CopyReadSpan(std::span<uint32_t> destination) const noexcept;
 [[nodiscard]] DirectCpuStatus CopyPm4ReadPrefix(std::span<uint32_t> destination) const noexcept;
 [[nodiscard]] DirectCpuStatus CopyGpuWriteBacking(std::span<uint8_t> destination) const noexcept;
 [[nodiscard]] DirectCpuStatus PublishGpuWriteSpan(std::span<const uint8_t> source) const noexcept;
private:
 friend DirectCpuStatus AcquireDirectCpu(uint64_t,DirectCpuAccess,DirectCpuLease&,const std::shared_ptr<const DirectPm4ReadLease>*,bool);
 friend DirectCpuStatus AcquireDirectCpuReadSpan(uint64_t,uint64_t,DirectCpuLease&);
 friend DirectCpuStatus AcquireDirectCpuPm4ReadSpan(uint64_t,uint64_t,DirectCpuLease&,bool);
 friend DirectCpuStatus AcquireDirectGpuWriteSpan(uint64_t,uint64_t,DirectCpuLease&);
 friend DirectCpuStatus AcquireDirectGpuCmaskSpan(uint64_t,uint64_t,const DirectCpuLease&,DirectCpuLease&);
 friend DirectCpuStatus AcquireDirectGpuDrawWriteSpan(uint64_t,uint64_t,DirectCpuLease&,bool);
 friend DirectCpuStatus QueryDirectGpuDrawLeaseRead(const DirectCpuLease&);
 friend DirectCpuStatus CaptureDirectGpuDrawAttachments(std::span<const DirectGpuDrawAttachment>);
 friend DirectCpuStatus CommitDirectGpuDrawAttachments(std::span<const DirectGpuDrawAttachment>);
 static DirectCpuStatus TransferGpuDrawAttachments(std::span<const DirectGpuDrawAttachment>,bool commit);
 friend class DirectCpuSrtReadSet;
 friend class DirectGpuResourceBatch;
 friend DirectCpuStatus AcquireDirectGpuResourceBatch(std::span<const DirectGpuResourceRequest>,DirectGpuResourceBatch&,std::span<const DirectGpuResourceRequest>,const DirectCpuLease*,std::span<const std::shared_ptr<const DirectCpuRecord>>,const DirectCpuLease*);
 friend class DirectPm4Write;
 friend bool PrepareCpuGpuWatch(uint64_t,bool,struct CpuGpuWatch&,bool*);
 static DirectCpuStatus Qualify(uint64_t,uint64_t,DirectCpuAccess,DirectCpuRecord&,const std::shared_ptr<const DirectPm4ReadLease>*,DirectPm4Write*,DirectCpuRetainedSet* retained=nullptr,const DirectCpuLease* shared_dcc_keys=nullptr,const DirectGpuResourceBatch* pm4_label_owner=nullptr,const DirectCpuLease* deferred_label=nullptr,const DirectGpuResourceRequest* logical_resource=nullptr,const DirectCpuLease* pm4_packet=nullptr,bool pm4_exact_read=false);
 static DirectCpuStatus Acquire(uint64_t,uint64_t,DirectCpuAccess,DirectCpuLease&,const std::shared_ptr<const DirectPm4ReadLease>* context=nullptr,DirectCpuRetainedSet* retained=nullptr,const DirectCpuLease* shared_dcc_keys=nullptr,const DirectGpuResourceBatch* pm4_label_owner=nullptr,bool cp_retry=false);
 friend DirectCpuStatus PrepareDirectCpu(DirectCpuLease&,bool);
 friend DirectCpuStatus WaitDirectCpuWriteCompletion(const DirectCpuLease&,const char*,std::chrono::steady_clock::time_point);
 friend DirectCpuStatus WaitDirectCpuDrawBatchCompletion(std::span<const DirectCpuLease* const>,const char*);
 std::shared_ptr<const DirectCpuRecord> m_record;
 bool m_pm4_write=false;
 bool m_prepared=false;
 mutable bool m_gpu_write_completed=false;
};
struct DirectGpuAliasFailure {
 uint64_t physical_begin=0,physical_size=0;
 // A populated slot names the physical start of a lease in the same backing component.
 std::array<std::optional<uint64_t>,GpuCodeAliasLimit> members{};
};
// One synchronous renderer scope retains every mapping through checked GPU retirement/publication.
class DirectGpuResourceBatch final {
public:
 DirectGpuResourceBatch()=default;
 DirectGpuResourceBatch(const DirectGpuResourceBatch&)=delete;
 DirectGpuResourceBatch& operator=(const DirectGpuResourceBatch&)=delete;
 DirectGpuResourceBatch(DirectGpuResourceBatch&& other) noexcept;
 DirectGpuResourceBatch& operator=(DirectGpuResourceBatch&& other) noexcept;
 [[nodiscard]] std::span<const DirectGpuResourceRequest> Requests() const noexcept { return m_requests; }
 [[nodiscard]] std::span<const DirectCpuLease> Leases() const noexcept { return m_leases; }
 [[nodiscard]] bool StorageOverlaps(size_t left,size_t right) const noexcept;
 [[nodiscard]] std::optional<uint64_t> PhysicalAddress(uint64_t address,uint64_t size) const noexcept;
 [[nodiscard]] bool ContainsBacking(uint64_t address,uint64_t size,bool write=false) const noexcept;
 [[nodiscard]] const char* ReadbackCpuAccess(uint64_t address,uint64_t size) const noexcept;
 [[nodiscard]] bool ContainsReadOnlyBacking(uint64_t address,uint64_t size) const noexcept;
 [[nodiscard]] std::shared_ptr<const DirectCpuRecord> RetainWriter(uint64_t address,uint64_t size,bool exact_view=false) const noexcept;
 [[nodiscard]] uint64_t ReadOnlyHostBacking(uint64_t address,uint64_t size) const noexcept;
 [[nodiscard]] bool StagesPm4Read(uint64_t address,uint64_t size) const noexcept;
 [[nodiscard]] bool StagesDrawPm4Buffer(uint64_t address,uint64_t size) const noexcept;
 [[nodiscard]] DirectCpuStatus AcquireDisjointPm4Label64(uint64_t address,DirectCpuAccess access,DirectCpuLease& out) const;
 void TraceComputeFlow(char event,uint64_t address,uint64_t size,unsigned detail,uint64_t context=0,std::span<const uint32_t> words={}) const noexcept;
 void SetLogicalRequests(std::vector<DirectGpuResourceRequest>&& logical) noexcept { m_logical=std::move(logical); }
 [[nodiscard]] uint64_t CanonicalAddress(uint64_t address,uint64_t size,DirectGpuAliasFailure* failure=nullptr) const noexcept;
 // Backend preservation may read a write-only footprint; it never grants shader read rights.
 [[nodiscard]] DirectCpuStatus CopyBacking(uint64_t address,std::span<uint8_t> destination) const noexcept;
 [[nodiscard]] bool MatchesBacking(uint64_t address,std::span<const uint8_t> expected) const noexcept;
 // The caller must retire the GPU work that produced source before publishing it.
 [[nodiscard]] DirectCpuStatus PublishRetiredBacking(uint64_t address,std::span<const uint8_t> source) const noexcept;
 [[nodiscard]] DirectCpuStatus WaitGpuRetired(std::chrono::steady_clock::time_point deadline={}) const noexcept;
 [[nodiscard]] DirectCpuStatus CommitPm4DirectWrite(uint64_t src,uint64_t dst,uint64_t size,uint64_t occlusion_value,const DirectCpuLease& packet,std::span<const uint32_t> words,std::chrono::steady_clock::time_point deadline,uint32_t* gds_word) const;
private:
 friend class Graphics::RenderContext;
 friend class DirectCpuLease;
 friend bool PrepareCpuGpuWatch(uint64_t,bool,struct CpuGpuWatch&,bool*);
 friend DirectCpuStatus AcquireDirectGpuResourceBatch(std::span<const DirectGpuResourceRequest>,DirectGpuResourceBatch&,std::span<const DirectGpuResourceRequest>,const DirectCpuLease*,std::span<const std::shared_ptr<const DirectCpuRecord>>,const DirectCpuLease*);
 [[nodiscard]] const DirectCpuRecord* FindBacking(uint64_t address,uint64_t size,int rights) const noexcept;
 [[nodiscard]] bool RendererScopeActive() const noexcept;
 [[nodiscard]] std::optional<Common::VirtualMemory::Mode> CpuProtection(uint64_t address,uint64_t size) const noexcept;
 std::vector<DirectGpuResourceRequest> m_requests, m_logical;
 std::vector<DirectCpuLease> m_leases;
 bool m_prepared=false;
 mutable bool m_retired=false;
};
// Caller supplies complete widened cache footprints; admission publishes all members or none.
// A prepared deferred label can share a storage page with byte-disjoint logical GPU reads.
[[nodiscard]] DirectCpuStatus AcquireDirectGpuResourceBatch(std::span<const DirectGpuResourceRequest> requests,DirectGpuResourceBatch& out,std::span<const DirectGpuResourceRequest> logical={},const DirectCpuLease* deferred_label=nullptr,std::span<const std::shared_ptr<const DirectCpuRecord>> retained_writers={},const DirectCpuLease* pm4_packet=nullptr);
// Private synchronous CP transaction; no prepared Store API escapes retirement/revalidation.
class DirectPm4Write final {
 friend class Graphics::Pm4Execution;
 friend class DirectCpuLease;
 DirectPm4Write();
 DirectPm4Write(const DirectPm4Write&)=delete;
 DirectPm4Write& operator=(const DirectPm4Write&)=delete;
 [[nodiscard]] DirectCpuStatus Acquire(const std::shared_ptr<const DirectPm4ReadLease>& root,uint64_t submit,uint32_t offset,std::span<const uint32_t> packet,uint64_t address,DirectCpuAccess access,uint64_t& generation,bool& generation_bound);
 // Drains the CP pipeline and prepares the destination when the GPU resources exist, then waits for its write completion.
 [[nodiscard]] DirectCpuStatus Wait(std::chrono::steady_clock::time_point deadline,bool& started);
 [[nodiscard]] DirectCpuStatus Commit(const Loader::FexGuest::GpuCodeAuthority& authority,std::chrono::steady_clock::time_point deadline,const std::function<uint64_t()>& value);
 [[nodiscard]] DirectCpuStatus Qualify(bool committing);
 std::shared_ptr<const DirectPm4ReadLease> m_root;
 std::array<uint32_t,4+DirectPm4BlockWriteDwords> m_words{}; // a scalar packet, or a WRITE_DATA block (never committed)
 uint32_t m_offset=0,m_word_count=0;
 bool m_disjoint_write_data=false,m_select_shared_write_data=false,m_retired=false,m_committing=false;
 uint64_t m_generation=0,m_submit=0,m_destination_physical=0;
 DirectCpuLease m_destination;
 std::shared_ptr<DirectCpuRecord> m_packet,m_revalidated;
 std::vector<std::shared_ptr<const DirectPm4ReadLease>> m_roots;
 std::vector<std::shared_ptr<const DirectCpuRecord>> m_accesses;
};
// Optional root identity is borrowed synchronously and never retained.
[[nodiscard]] DirectCpuStatus AcquireDirectCpu(uint64_t address,DirectCpuAccess access,DirectCpuLease& out,const std::shared_ptr<const DirectPm4ReadLease>* context=nullptr,bool cp_retry=false);
[[nodiscard]] DirectCpuStatus AcquireDirectCpuReadSpan(uint64_t address,uint64_t size,DirectCpuLease& out);
// Private ELF Code only: complete owned copy under VM authority and host RO proof; no Direct backing is invented.
[[nodiscard]] DirectCpuStatus CopyPrivateComputeCode(uint64_t address,std::span<uint32_t> destination);
// Published private ELF register tables only: exact owned double-copy, non-exec CPU-readable/writeable logical range; no GPU resource readback.
[[nodiscard]] DirectCpuStatus CopyPrivatePm4Table(uint64_t address,std::span<uint32_t> destination);
// Published borrowed commands may remain RW; code/SRT keep their separate immutable snapshots.
// cp_retry: unused.
[[nodiscard]] DirectCpuStatus AcquireDirectCpuPm4ReadSpan(uint64_t address,uint64_t size,DirectCpuLease& out,bool cp_retry=false);
// Another Direct view of the bytes at address, outside every range of the unmap in progress (a direct
// memory release unmaps all its views), as its address in alias, a CPU-writable one first (writable); false: none survives.
[[nodiscard]] bool DirectSurvivingAlias(uint64_t address,uint64_t size,uint64_t unmap_start,uint64_t unmap_size,uint64_t& alias,bool& writable);
[[nodiscard]] DirectCpuStatus AcquireDirectGpuWriteSpan(uint64_t address,uint64_t size,DirectCpuLease& out);
[[nodiscard]] DirectCpuStatus AcquireDirectGpuCmaskSpan(uint64_t address,uint64_t size,const DirectCpuLease& dcc,DirectCpuLease& out);
[[nodiscard]] DirectCpuStatus AcquireDirectGpuDrawWriteSpan(uint64_t address,uint64_t size,DirectCpuLease& out,bool color_image=false);
// GPU_READ over a held draw-write lease's exact range, same backing; nothing is acquired or published. A live lease refuses VM mutation of its range.
[[nodiscard]] DirectCpuStatus QueryDirectGpuDrawLeaseRead(const DirectCpuLease& lease);
// Renderer-owned full-width buffers. Capture fills before; commit compares all members before
// publishing nonempty after spans in caller order. The caller holds each lease across both calls.
[[nodiscard]] DirectCpuStatus CaptureDirectGpuDrawAttachments(std::span<const DirectGpuDrawAttachment> attachments);
[[nodiscard]] DirectCpuStatus CommitDirectGpuDrawAttachments(std::span<const DirectGpuDrawAttachment> attachments);
[[nodiscard]] DirectCpuStatus PrepareDirectCpu(DirectCpuLease& lease,bool color_target=false);
// RELEASE64 or GPU span: no CPU-only completion; caller retains the lease through publication.
// bounded_scope: a guest draw scope name; its retirement then stops after the scope deadline.
[[nodiscard]] DirectCpuStatus WaitDirectCpuWriteCompletion(const DirectCpuLease& lease,const char* bounded_scope=nullptr,std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max());
[[nodiscard]] DirectCpuStatus WaitDirectCpuDrawBatchCompletion(std::span<const DirectCpuLease* const> leases,const char* bounded_scope);
// cp_retry: unused.
[[nodiscard]] DirectCpuStatus ReadDirectCpu64(uint64_t address,uint64_t& value,bool cp_retry=false);
[[nodiscard]] DirectCpuStatus ReadDirectCpu32(uint64_t address,uint32_t& value,bool cp_retry=false);
[[nodiscard]] bool IsGuestSrtNullPageWord(uint64_t address) noexcept;
#if defined(KYTY_FEX_TEST_HOOKS)
void DirectCpuMutationHookForTest(void (*hook)(uint64_t address,uint64_t size));
#endif

// Operation-local observations; GPU fallback requires owned exclusion and retired scheduler admission.
class DirectCpuSrtReadSet final {
public:
 DirectCpuSrtReadSet();
 ~DirectCpuSrtReadSet();
 DirectCpuSrtReadSet(const DirectCpuSrtReadSet&)=delete;
 DirectCpuSrtReadSet& operator=(const DirectCpuSrtReadSet&)=delete;
 // A speculative registry read falls back to the ordinary admission in its caller.
 [[nodiscard]] DirectCpuStatus BeginGpuRead(std::chrono::steady_clock::time_point deadline,bool retry_at_packet_boundary=false);
#if defined(KYTY_FEX_TEST_HOOKS)
 // CPU fixture only: real writer exclusion and copy/Seal, never scheduler or renderer qualification.
 [[nodiscard]] DirectCpuStatus BeginGpuReadForTest(std::chrono::steady_clock::time_point deadline,bool retry_at_packet_boundary=false);
#endif
 [[nodiscard]] DirectCpuStatus Status() const noexcept { return m_status; }
 bool Read(uint64_t address,std::span<uint32_t> destination);
 [[nodiscard]] DirectCpuStatus Seal();
private:
 struct ReadSpan { DirectCpuLease lease; std::vector<uint32_t> words; };
 std::vector<ReadSpan> m_reads;
 struct GpuState;
 std::unique_ptr<GpuState> m_gpu;
 uint64_t m_retained=0,m_words=0;
 DirectCpuStatus m_status=DirectCpuStatus::Ready;
 bool m_sealed=false;
};

void Initialize();
void Shutdown();

// Guest memory usage for the performance panel. Takes only bookkeeping locks, so it never
// waits on the GPU; call it only while the memory subsystem is initialized.
struct DebugStats {
	uint64_t direct_total        = 0;
	uint64_t direct_allocated    = 0; // sceKernelAllocateDirectMemory.
	uint64_t pooled_allocated    = 0; // Memory pool expansions.
	uint64_t automatic_allocated = 0; // Extended memory.
	uint64_t direct_mapped       = 0;
	uint64_t flexible_total      = 0;
	uint64_t flexible_used       = 0;
	uint64_t pool_committed      = 0;
	uint64_t cpu_page_entries       = 0; // 2 MiB page-table entries in use.
	uint64_t gpu_page_entries       = 0;
	uint64_t cpu_page_entries_total = 0;
	uint64_t gpu_page_entries_total = 0;
};
[[nodiscard]] DebugStats GetDebugStats();

struct Lifecycle {
	static constexpr const char* name       = "Memory";
	static constexpr auto        initialize = Libs::LibKernel::Memory::Initialize;
	static constexpr auto        shutdown   = Libs::LibKernel::Memory::Shutdown;
};

using callback_func_t = void (*)(uintptr_t addr, size_t size);

constexpr uint32_t KERNEL_MAXIMUM_NAME_LENGTH = 32;
constexpr uint64_t kExtendedMemoryBase       = 0x080000000000ull;
constexpr uint64_t kExtendedMemorySize       = 512ull * 1024 * 1024 * 1024;
constexpr int      AMM_ERROR_OUT_OF_PA_PAGES = static_cast<int>(0x8191200a);
constexpr int      AMM_ERROR_REGION_NOT_FULLY_MAPPED = static_cast<int>(0x81912011);

struct VirtualQueryInfo {
	uintptr_t start;
	uintptr_t end;
	uint64_t  offset;
	int32_t   protection;
	int32_t   memory_type;
	uint32_t  is_flexible  : 1;
	uint32_t  is_direct    : 1;
	uint32_t  is_stack     : 1;
	uint32_t  is_pooled    : 1;
	uint32_t  is_committed : 1;
	uint32_t  is_gpu_prt   : 1;
	uint32_t  amm_usage    : 1;
	uint32_t  reserved     : 1;
	char      name[KERNEL_MAXIMUM_NAME_LENGTH];
	uint8_t   gpu_mask_id;
	uint8_t   reserved2;
};

static_assert(sizeof(VirtualQueryInfo) == 72, "VirtualQueryInfo struct size is incorrect");

struct KernelBatchMapEntry {
	void*         start;
	uint64_t      offset;
	uint64_t      length;
	unsigned char protection;
	unsigned char type;
	int16_t       reserved;
	int32_t       operation;
};

static_assert(sizeof(KernelBatchMapEntry) == 32, "KernelBatchMapEntry struct size is incorrect");

struct KernelMemoryPoolBatchEntry {
	uint32_t op;
	uint32_t flags;
	union {
		struct {
			void*    addr;
			uint64_t len;
			uint8_t  prot;
			uint8_t  type;
		} commit;
		struct {
			void*    addr;
			uint64_t len;
		} decommit;
		struct {
			void*    addr;
			uint64_t len;
			uint8_t  prot;
		} protect;
		struct {
			void*    addr;
			uint64_t len;
			uint8_t  prot;
			uint8_t  type;
		} type_protect;
		struct {
			void*    dst;
			void*    src;
			uint64_t len;
		} move;
		uintptr_t padding[3];
	};
};

static_assert(sizeof(KernelMemoryPoolBatchEntry) == 32,
              "KernelMemoryPoolBatchEntry struct size is incorrect");

struct KernelMemoryPoolBlockStats {
	int32_t available_flushed_blocks;
	int32_t available_cached_blocks;
	int32_t allocated_flushed_blocks;
	int32_t allocated_cached_blocks;
};

static_assert(sizeof(KernelMemoryPoolBlockStats) == 16,
              "KernelMemoryPoolBlockStats struct size is incorrect");

void                   RegisterCallbacks(callback_func_t alloc_func, callback_func_t free_func);
int AllocateDirectMemory(int64_t search_start, int64_t search_end, size_t size, size_t alignment,
                         int memory_type, int64_t* phys_addr_out, bool automatic = false);
bool IsAmmMemoryRange(uint64_t vaddr, size_t size);
int MapAutomaticMemory(uint64_t vaddr, size_t size, int type, int prot, bool require_prt = false);
int MapPrtMemory(uint64_t vaddr, size_t size);
int RemapIntoPrtMemory(uint64_t prt_vaddr, uint64_t old_vaddr, size_t size, int prot);
int UnmapAmmMemory(uint64_t vaddr, size_t size);
bool                   TryWriteBacking(uint64_t vaddr, const void* data, uint64_t size);
bool                   TryReadBacking(uint64_t vaddr, void* data, uint64_t size);
// Every byte of [vaddr, vaddr + size) is mapped from the backing (TryReadBacking would succeed).
[[nodiscard]] bool     IsBacked(uint64_t vaddr, uint64_t size);
// The guest itself could load (store) every byte of [vaddr, vaddr + size): committed with a CPU protection
// that allows it. The host pages may still be closed for the GPU; an ordinary load or store opens those.
[[nodiscard]] bool     IsCpuReadable(uint64_t vaddr, uint64_t size);
[[nodiscard]] bool     IsCpuWritable(uint64_t vaddr, uint64_t size);
// Copy a fully backed range under the backing store's shared lock in try. The caller qualifies GPU and VM access.
bool                   TryReadBackingNoWait(uint64_t vaddr, void* data, uint64_t size);
// KYTY_SPARSE_COPY_CACHE totals since start. checked (lock-free copies) and locked (misses, of
// which stale_bytes/stale_maps hit a slot flushed by a byte write / a mapping change) count in
// mode 2 only; map_bumps and byte_bumps (generation bumps by kind) count in modes 1 and 2.
struct SparseCopyStats {
	int      mode;
	uint64_t checked, locked, stale_bytes, stale_maps, map_bumps, byte_bumps;
};
SparseCopyStats GetSparseCopyStats();
void            ReportSparseCopyCache(); // one PERF line (KYTY_PERF_STATS), none with the cache off
void            ReportViewIndex();       // one PERF line (KYTY_PERF_STATS)
// KYTY_MEM_IMPORT: host address of the writable backing alias of [vaddr, vaddr + size) when the whole
// range is mapped from one contiguous run of direct memory (never protected: importable by the GPU);
// 0 otherwise. BackingAliasBase/Size: the whole alias (0 when there is no backing).
[[nodiscard]] uint64_t BackingHostAddress(uint64_t vaddr, uint64_t size);
[[nodiscard]] uint64_t BackingAliasBase();
[[nodiscard]] uint64_t BackingAliasSize();
bool                   TryReadBufferBacking(uint64_t vaddr, void* data, uint64_t size);
// Before a raw copy of guest memory: under KYTY_FEX_FIXTURE_ALIAS_READ any nonzero size exits (raw_read_gpu_dirty, counted),
// whatever the range. Otherwise does nothing: it checks neither GPU-only bytes nor cache state.
void                   GuardNativeRawRead(const char* site, uint64_t vaddr, uint64_t size);
// GPU thread: the tracker page of vaddr may hold GPU-written bytes (the tracker protects such pages
// against guest reads). False on other threads and outside GPU-tracked memory.
bool                   MaybeGpuModifiedPage(uint64_t vaddr);
// TryReadBufferBacking without synchronizing GPU writes: fails when any byte is GPU-dirty.
bool                   TryReadCleanBufferBacking(uint64_t vaddr, void* data, uint64_t size);
// GPU thread: true when a byte of the range holds GPU-written data not yet in the backing.
bool                   IsGpuDirtyBufferRange(uint64_t vaddr, uint64_t size);
// The GPU thread reads through the buffer backing when no image write-back is pending; otherwise,
// and off the GPU thread, a direct read (it faults and waits for the write-back). A buffer
// readback is needed only for GPU-written bytes in the requested range.
void                   ReadGuestMemory(uint64_t vaddr, void* data, uint64_t size);
bool                   TryReadSparseBacking(uint64_t vaddr, void* data, uint64_t size);
// refused (guest_identity): set when the copy failed on a watched page it could not serve, not on a range outside
// the guest address space.
bool                   CopySparseMemory(uint64_t vaddr, void* data, uint64_t size, bool* refused = nullptr);
// Admission of a copy through the backing alias: the envelope of whole `page`-sized pages around [vaddr, +size), bounds
// and rounding checked, classified under the address-space lock. Holes are readable (zeros). Mixed: Private with Backing
// or holes, outside the owned ranges, or invalid bounds. No effect.
enum class AliasRead : uint8_t { Readable, Private, Mixed };
[[nodiscard]] AliasRead AliasReadable(uint64_t vaddr, uint64_t size, uint64_t page);
// KYTY_FEX_FIXTURE_ALIAS_READ refusals, each terminal: counted, reported (PERF arm_native refuse= and ALIAS_READ_COUNTERS), then EXIT.
// SeedGpuDirty: any image download (no image producer is qualified). ReplayStuck: no fault service, stays 0. PublishLost:
// GPU bytes of a buffer download not written to the guest backing.
enum class AliasReadRefusal : uint8_t { Private, Mixed, Lost, SeedGpuDirty, RawReadGpuDirty, ReplayStuck, PublishLost };
[[noreturn]] void AliasReadRefuseTerminal(AliasReadRefusal cause, const char* site, uint64_t vaddr, uint64_t size);
// Prints `ALIAS_READ_COUNTERS alias_refuse=private:N,mixed:N,lost:N seed_gpu_dirty=N raw_read_gpu_dirty=N replay_stuck=N
// publish_lost=N`.
void PrintAliasReadCounters();
// One counter, by a lock-free atomic load: async-signal-safe.
[[nodiscard]] uint64_t AliasReadRefusalCount(AliasReadRefusal cause) noexcept;
// Refuses (terminal) unless AliasReadable admits the page envelope: before any tracker effect of an upload.
void AdmitAliasPages(const char* site, uint64_t vaddr, uint64_t size, uint64_t page);
// The copy of an admitted range: TryReadSparseBacking, no view, no resolver. A failure is the terminal `lost`.
void ReadThroughAlias(const char* site, uint64_t vaddr, void* data, uint64_t size);
// A copy with no tracker effect: admission of the exact range, then ReadThroughAlias.
void CopyThroughAlias(const char* site, uint64_t vaddr, void* data, uint64_t size);
// Stops at the first hole, or with span_holes at the end of the last committed range.
[[nodiscard]] uint64_t ClampRangeSize(uint64_t vaddr, uint64_t size, bool span_holes = false);
// Like ClampRangeSize, but returns 0 instead of exiting when vaddr is not mapped.
[[nodiscard]] uint64_t TryClampRangeSize(uint64_t vaddr, uint64_t size, bool span_holes = false);
// True when vaddr lies in a guest virtual range, committed or only reserved (sparse PRT hole).
[[nodiscard]] bool IsVirtualAddressKnown(uint64_t vaddr);
// Advances on every edit of the guest virtual ranges: answers of IsVirtualAddressKnown and
// TryClampRangeSize seen under an unchanged value still hold (read it before the query).
[[nodiscard]] uint64_t VirtualRangesGeneration();
// Advances on every edit of the physical memory mappings or of the backing views (read it before the read it covers).
[[nodiscard]] uint64_t PhysicalMappingEdits();
// g_hle_bridge_fast (on in the FEX build): range proofs of the HLE bridge (not code, multi-child
// inventory, guest writability) reuse this thread's last passing answers. A pass over [lo,hi) holds while no guest range
// edit (VirtualRangesGeneration, advanced under the range lock before every edit) and no host protection or mapping change
// (HostChange) started since a computation that none overlapped, and while the caller's own inputs are unchanged (the
// caller clears the windows). Every proof kept is monotone: a pass over a window is a pass over any target inside it.
inline constexpr bool g_hle_bridge_fast=Common::GuestMemory::FexBuild;
struct ProofStamp {
	uint64_t ranges=0,host=0;
	bool valid=false;
	static ProofStamp Now() {
		ProofStamp s;
		if (Common::VirtualMemory::host_change_running.load(std::memory_order_seq_cst)!=0) return s;
		s.host=Common::VirtualMemory::host_change_finished.load(std::memory_order_seq_cst);
		s.ranges=VirtualRangesGeneration();
		s.valid=Common::VirtualMemory::host_change_running.load(std::memory_order_seq_cst)==0;
		return s;
	}
};
struct ProofWindows {
	struct Window { uint64_t lo=0,hi=0,ranges=0,host=0; };
	Window w[4];
	unsigned next=0;
	bool Hit(uint64_t address,uint64_t size,const ProofStamp& now) const {
		if (!now.valid || size==0) return false;
		for (const auto& x: w) if (x.hi>x.lo && x.ranges==now.ranges && x.host==now.host && address>=x.lo && address<x.hi && size<=x.hi-address) return true;
		return false;
	}
	// before: the stamp read before the proof; kept only if nothing changed while it ran.
	void Fill(uint64_t lo,uint64_t hi,const ProofStamp& before) {
		const auto after=ProofStamp::Now();
		if (!before.valid || !after.valid || before.ranges!=after.ranges || before.host!=after.host || hi<=lo) return;
		w[next++%4]={lo,hi,before.ranges,before.host};
	}
	void Clear() { for (auto& x: w) x={}; }
	// The 16 KiB guest pages around a target: false on an empty or wrapping target.
	static bool Page(uint64_t address,uint64_t size,uint64_t* lo,uint64_t* hi) {
		if (size==0 || size>UINT64_MAX-address || address+size>UINT64_MAX-0x3fff) return false;
		*lo=address&~uint64_t(0x3fff); *hi=(address+size+0x3fff)&~uint64_t(0x3fff);
		// The alias check treats address 0 and out-of-domain addresses as alias-free: keep wide windows inside the domain.
		return *lo!=0 && *hi<=Common::GuestMemory::Domain;
	}
};
void DescribeGpuRange(uint64_t vaddr,uint64_t size,bool* registered,bool* gpu_modified);
#if defined(KYTY_FEX_GUEST)
bool CpuOnly();
bool CpuDestination(uint64_t guest,uint64_t host,uint64_t size);
#if defined(KYTY_FEX_GUEST)
// The caller holds the operation guard until the copy, without holding the range catalogue across GPU work.
const char* CpuDestinationUntil(uint64_t guest,uint64_t host,uint64_t size,std::chrono::steady_clock::time_point deadline);
#endif
bool AgcReferenceClockDirectDestination(uint64_t address);
// 1 when [address, address+width) is a Direct view without PROT_CPU_WRITE and the only view of its physical
// bytes: no guest CPU store reaches them (the console faults it), nor an HLE write (CheckGuestWrite needs it), and every
// emulator store to them is noted at this address.
// 0 otherwise. -1 when the memory operation mutex is busy (never waits). Exact while VirtualRangesGeneration and
// PhysicalMappingEdits, read before the call, stay unchanged.
[[nodiscard]] int KeysSealed(uint64_t address,uint64_t width);
// Acquire snapshots of virtual ranges, physical mappings, backing mappings and GPU unmaps.
[[nodiscard]] std::array<uint64_t,4> SingleViewCounts();
// Page state probe only: the mappings of the physical bytes of the Direct view at `address` that have PROT_CPU_WRITE.
// 1 one, and it is the only mapping; 2 one or more with other mappings, a CPU_WRITE view that is not Direct, or a range over more
// than one view; 0 none; -1 busy (never waits).
[[nodiscard]] int KeysWriteViews(uint64_t address,uint64_t width);
#if defined(KYTY_FEX_GUEST)
// FEX watched-store bridge, outside the signal handler (no lock held, guest thread): makes the guest store to `address`
// possible when its page is one Direct CPU read/write, GPU read-only view (no GPU-writable or executable alias) that
// only the BufferCache write-watches, through RenderContext::TryCpuWriteFault. Never waits; false refuses.
[[nodiscard]] bool ServeCpuWriteWatch(uint64_t address);
// Under E, retain the existing writer's lease when a GPU scope covers this Direct page, or acquire Read64.
// The sole Direct view and its backing stay mapped while the fault service runs outside E.
struct CpuGpuWatch { std::shared_ptr<const DirectCpuRecord> lease; uint64_t page=0,start=0,offset=0,canonical=0; int protection=0; bool write=false; };
// busy: the refusal is transient (a memory operation or a live DirectCpu access); the caller may retry.
[[nodiscard]] bool PrepareCpuGpuWatch(uint64_t address,bool write,CpuGpuWatch& out,bool* busy);
[[nodiscard]] bool ServeCpuGpuWatch(const CpuGpuWatch& watch);
// busy: only the memory operation lock was taken; the view and lease were not checked.
[[nodiscard]] bool RevalidateCpuGpuWatch(const CpuGpuWatch& watch,bool* busy=nullptr);
// Checks for a single physical view on every tracker page. On FEX, a failed shared try on the memory operation mutex sets
// busy if supplied and returns false. The view and backing checks may then block on their own locks. With remember (unused),
// a matching positive memo bypasses these locks.
[[nodiscard]] bool SingleCpuGpuView(uint64_t address,uint64_t size,bool* busy=nullptr,bool remember=false);
#endif
#endif
#if !defined(KYTY_FEX_GUEST)
// Builds without the FEX views (x86): no single CPU/GPU view is proven, so the ARM resident paths that ask take their refusal.
[[nodiscard]] inline bool SingleCpuGpuView(uint64_t,uint64_t,bool* busy=nullptr,bool=false) { if (busy) *busy=false; return false; }
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
[[nodiscard]] Graphics::RenderContext* GpuResourcesForTest() noexcept;
#endif
void                   WriteBacking(uint64_t vaddr, const void* data, uint64_t size) noexcept;
void                   InvalidateMemory(uint64_t vaddr, uint64_t size);
// A guest thread stack or fiber context about to be used (Graphics::GuestStacks): registers it for
// page-protection forensics and, for memory supplied by the guest (`supplied`), hands it to the GPU
// tracking as written by the CPU (KYTY_STACK_INVALIDATE, default 1). ReleaseGuestStack: thread exit
// or fiber finalize; a range whose pages kept their access against a watch is handed over as written.
void                   PrepareGuestStack(uint64_t vaddr, uint64_t size, const char* owner, bool supplied);
void                   ReleaseGuestStack(uint64_t vaddr);
void                   InstallGpuResources(Graphics::RenderContext* renderer) noexcept;
// True when `vaddr` lies in a range the emulator was briefly remapping (the survivors of a partial
// unmap, a MAP_FIXED over a mapping): the caller waited for it to be mapped again and can retry the
// faulting access. False once the same page keeps faulting after that. recent: also a range mapped
// again in the last second (a fault handled late); check it only after the GPU tracker declined.
[[nodiscard]] bool WaitBackingRemap(uint64_t vaddr, bool recent = false) noexcept;
// True when `vaddr` lies in the guest address space's own reservation. Lock-free (that list is written only by the constructor):
// a fault handler may call it on any thread.
[[nodiscard]] bool GuestAddressOwnedNoLock(uint64_t vaddr) noexcept;
// Platform-neutral entry point for host access faults that may come from GPU memory tracking
// (pages write- or read-protected by the buffer/texture caches). Shared by every host fault handler.
// - guest_vaddr: the faulting byte, in guest address space (a handler with a biased host mapping
//   un-biases the host address before calling).
// - access: only Read and Write are resolved; Execute and Unknown return false.
// - guest_pc: the faulting instruction's guest address when known, else 0 (informational; no host
//   CPU context crosses this interface).
// Returns true when the tracking fault is resolved and the faulting instruction can be retried;
// false when the fault is not a GPU tracking fault and platform handling must continue.
// Not async-signal-safe: the resolver takes locks (shared mutexes, mutexes, spinlocks) and a read may
// wait for the GPU (readback of GPU-written bytes). Call it only from a handler context where
// blocking on those is allowed (Windows vectored handler, or a signal handler that defers to such).
[[nodiscard]] bool HandleGpuFault(Graphics::PageFaultAccess access, uint64_t guest_vaddr,
                                  uint64_t guest_pc = 0) noexcept;
[[nodiscard]] bool DescribeNearestGpuMapping(uint64_t fault_vaddr, uint64_t* begin,
                                              uint64_t* end) noexcept;
// The FEX frontend keeps the renderer alive while its guest threads can execute.
[[nodiscard]] Graphics::GuestGpuScopeRetry GpuScopeFault(uint64_t guest_vaddr, Graphics::PageFaultAccess access) noexcept;

int KYTY_SYSV_ABI KernelMapNamedFlexibleMemory(void** addr_in_out, size_t len, int prot, int flags,
                                               const char* name);
int KYTY_SYSV_ABI KernelMapFlexibleMemory(void** addr_in_out, size_t len, int prot, int flags);
int KYTY_SYSV_ABI KernelSetVirtualRangeName(const void* addr, uint64_t len, const char* name);
int KYTY_SYSV_ABI KernelClearVirtualRangeName(const void* addr, uint64_t len);
#if defined(KYTY_FEX_GUEST)
const char* ReleaseUnmappedDirectGuest(int64_t start, size_t len, bool checked, int* result);
const char* UnmapReservedGuest(uint64_t address, size_t len, int* result, bool* live);
const char* UnmapLiveGuestViews(uint64_t address, size_t len, std::vector<AgcSetFlipView>& views);
const char* UnmapLiveGuest(uint64_t address, size_t len, int* result);
#endif
int KYTY_SYSV_ABI KernelMunmap(uint64_t vaddr, size_t len);
size_t KYTY_SYSV_ABI KernelGetDirectMemorySize();
int KYTY_SYSV_ABI    KernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end,
                                                     size_t alignment, int64_t* phys_addr_out,
                                                     size_t* size_out);
int KYTY_SYSV_ABI    KernelGetPageTableStats(int* cpu_total, int* cpu_available, int* gpu_total,
                                             int* gpu_available);
int KYTY_SYSV_ABI KernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t len,
                                             size_t alignment, int memory_type,
                                             int64_t* phys_addr_out);
int KYTY_SYSV_ABI KernelAllocateMainDirectMemory(size_t len, size_t alignment, int memory_type,
                                                 int64_t* phys_addr_out);
int KYTY_SYSV_ABI KernelCheckedReleaseDirectMemory(int64_t start, size_t len);
int KYTY_SYSV_ABI KernelReleaseDirectMemory(int64_t start, size_t len);
int KYTY_SYSV_ABI KernelMapDirectMemory(void** addr, size_t len, int prot, int flags,
                                        int64_t direct_memory_start, size_t alignment);
int KYTY_SYSV_ABI KernelMapDirectMemory2(void** addr, size_t len, int type, int prot, int flags,
                                         int64_t direct_memory_start, size_t alignment);
int KYTY_SYSV_ABI KernelMapNamedDirectMemory(void** addr, size_t len, int prot, int flags,
                                             int64_t direct_memory_start, size_t alignment,
                                             const char* name);
int KYTY_SYSV_ABI KernelSetPrtAperture(int index, void* addr, size_t len);
int KYTY_SYSV_ABI KernelGetPrtAperture(int index, void** addr, size_t* len);
int KYTY_SYSV_ABI KernelIsAddressSanitizerEnabled();
int KYTY_SYSV_ABI KernelQueryMemoryProtection(void* addr, void** start, void** end, int* prot);
int KYTY_SYSV_ABI KernelDirectMemoryQuery(int64_t offset, int flags, void* info, size_t info_size);
int KYTY_SYSV_ABI KernelVirtualQuery(const void* addr, int flags, VirtualQueryInfo* info,
                                     uint64_t info_size);
int KYTY_SYSV_ABI KernelIsStack(void* addr, void** start, void** end);
bool FixedReserveReplacesGuest(uint64_t address,uint64_t size,int flags,uint64_t alignment);
const char* ReplaceFixedRangeWithReservedGuest(uint64_t address,uint64_t size,int* result);
const char* ReserveFreeVirtualRange(uint64_t hint,uint64_t size,int flags,uint64_t alignment,bool (*publish)(uint64_t,void*),void* context,int* result);
const char* MapReservedDirectMemory(uint64_t target,size_t len,int prot,int flags,int64_t physical,size_t alignment,const char* (*prepare)(char*,void*),bool (*publish)(uint64_t,void*),void* context,int* result);
int KYTY_SYSV_ABI KernelReserveVirtualRange(void** addr, size_t len, int flags, size_t alignment);
int KYTY_SYSV_ABI KernelAvailableFlexibleMemorySize(size_t* size);
int KYTY_SYSV_ABI KernelConfiguredFlexibleMemorySize(size_t* size);
int KYTY_SYSV_ABI KernelMprotect(const void* addr, size_t len, int prot);
#if defined(KYTY_FEX_GUEST)
struct FiberProtectedRange { uint64_t address,size; const char* resource; };
// Lock-rank tracking of the FEX guest threads: called before the guard is taken (true) and after it is left (false).
void SetMemoryGuardHook(void (*hook)(bool enter));
class FiberMemoryGuard {
public:
 FiberMemoryGuard();
 explicit FiberMemoryGuard(std::try_to_lock_t);
 explicit FiberMemoryGuard(std::chrono::steady_clock::time_point until,bool lock_ranges=false);
 bool owns_lock() const { return m_held; }
 ~FiberMemoryGuard();
 FiberMemoryGuard(const FiberMemoryGuard&)=delete;
 FiberMemoryGuard& operator=(const FiberMemoryGuard&)=delete;
private:
 bool m_held=true,m_timed=false,m_ranges_held=false;
};
// Retry on the requester. The attempt returns vm_busy before its guest-memory effect and releases its per-attempt locks.
const char* RetryVmContention(const char* vm_busy,const std::function<const char*()>& attempt,std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max());
#if defined(KYTY_FEX_GUEST)
enum class LoaderMemoryStatus { PrivateCpuReadWrite, InvalidRange, Unowned, UnsupportedMapping, ProtectionRefused, PrivateBackingUnproven, HostProtectionUnproven, HostAliasUnproven, GpuDomainUnproven, QueryFailed };
enum class LoaderMemoryMapping { Unknown, Code, Other };
struct LoaderMemoryQuery { LoaderMemoryStatus status=LoaderMemoryStatus::InvalidRange; LoaderMemoryMapping mapping=LoaderMemoryMapping::Unknown; uint64_t address=0,size=0; int protection=0; bool private_backing=false; };
// Private provenance is Memory inventory plus an unshared host region, not proof against untracked native remaps/accesses.
// Mapping observation only: no bytes, semantic DATA proof, native-access exclusion or authority survives the local guard.
// Retaining an outer FiberMemoryGuard stabilizes Memory mappings only; revalidate before any future authorized read/store.
[[nodiscard]] LoaderMemoryQuery QueryLoaderMemory8(uint64_t address) noexcept;
#if defined(KYTY_FEX_GUEST)
const char* StageLoaderPrivate(const Loader::FexGuest::LoaderAuthority& authority,uint64_t search,uint64_t size,const char* name,std::span<const LoaderStagingSpan> spans,std::chrono::steady_clock::time_point deadline,LoaderPrivateStaging& result) noexcept;
const char* RelocateLoaderPrivate(const Loader::FexGuest::LoaderAuthority& authority,std::span<const LoaderRelocationCell> cells,std::chrono::steady_clock::time_point deadline,LoaderPrivateStaging& staging) noexcept;
bool LoaderObjectMirrorPrivate(uint64_t address) noexcept;
struct LoaderProtectionSpan { uint64_t address,size; Common::VirtualMemory::Mode mode; };
const char* ProtectLoaderProgram(const Loader::FexGuest::LoaderAuthority& authority,uint64_t base,uint64_t size,uint64_t generation,std::span<const LoaderProtectionSpan> spans,std::chrono::steady_clock::time_point deadline);
struct LoaderInitVm;
const char* BeginLoaderInitVm(const Loader::FexGuest::LoaderAuthority& authority,std::shared_ptr<const LoaderInitVm>& snapshot,std::chrono::steady_clock::time_point deadline);
const char* VerifyLoaderInitVm(const Loader::FexGuest::LoaderAuthority& authority,const std::shared_ptr<const LoaderInitVm>& snapshot,std::vector<uint64_t>& pages,uint64_t& generation,std::chrono::steady_clock::time_point deadline);
const char* WriteLoaderMemory8(const Loader::FexGuest::LoaderAuthority& authority,uint64_t address,uint64_t expected,uint64_t value,uint64_t generation,std::chrono::steady_clock::time_point deadline) noexcept;
const char* ReadLoaderMemory8(const Loader::FexGuest::LoaderAuthority& authority,uint64_t address,uint64_t& value,bool& renderer) noexcept;
#endif
const char* PrivateMemoryEffectGuest(uint64_t address,uint64_t size,const std::function<const char*()>& effect);
bool PrivateRuntimePage(uint64_t address);
bool FreshRuntimePage(uint64_t address);
bool PrivateCpuSpan(uint64_t address,uint64_t size);
const char* CheckInitRanges(uint64_t address,uint64_t size,const FiberProtectedRange* ranges,size_t count);
const char* MprotectElf(uint64_t address,uint64_t size,int prot,bool (*is_code)(uint64_t,uint64_t),int* result,const FiberProtectedRange* ranges,size_t count);
#endif
// Internal cause of a ZERO_CHILD_CHILD_STATE_REFUSED, set at the failing check (diagnostic only, no effect on the decision).
struct FiberRangesCause { const char* why=nullptr; size_t index=0; FiberProtectedRange resource {}; };
const char* CheckFiberRanges(uint64_t address,uint64_t size,const FiberProtectedRange* protected_ranges,size_t count,FiberRangesCause* cause=nullptr);
const char* CheckFiberData(uint64_t address,uint64_t size,bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* ranges,size_t count);
bool CheckFiberEntry(uint64_t entry);
bool CheckGuestWrite(uint64_t address,uint64_t size);
bool CheckImmutableCodeRange(uint64_t address,uint64_t size,std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max());
const char* AgcSetFlipWrite(uint64_t cursor,uint64_t packet,const std::function<const char*()>& effect);
const char* AgcSetFlipHeader(uint64_t header,const std::function<const char*()>& effect);
// pm4_busy: set when the refusal is a live PM4 root lease on one of the pages (transient: the root retires).
const char* AgcSetFlipViews(uint64_t address,uint64_t size,bool write,std::vector<AgcSetFlipView>& views,bool* pm4_busy=nullptr);
const char* AgcSetFlipPublication(const std::function<const char*()>& effect);
// The calling thread runs an AgcSetFlipPublication effect (GuestAddressSpace mutex held exclusively): the GPU tracker's
// service, which takes that mutex shared, must not run on it.
bool AddressSpaceExclusiveHeld() noexcept;
// The calling thread holds the texture cache lock: the GPU tracker's service waits for priority operations, which deliver
// labels through that lock (TextureCache::InvalidateMemory), so it must not run on it.
bool TextureCacheLockHeld() noexcept;
bool SetFlipHasRenderer() noexcept;
// yield_epoch: the caller holds E; the command is withdrawn unstarted (AGC_SET_FLIP_CP_EPOCH_YIELD) once the CP is refused E.
const char* SetFlipMemoryEffectGuest(const std::function<const char*()>& effect,CommandOriginGuest origin=CommandOriginGuest::SetFlipMemoryEffect,const std::function<const char*(const std::function<const char*()>&)>& with_epoch={},bool yield_epoch=false);
// On the CP thread: it was refused E. A yielding sender holding E withdraws its queued command (no-op elsewhere).
void NoteCpEpochBusy() noexcept;
void OperationWitness(uint32_t& holder,uint8_t& escalating) noexcept;
#if defined(KYTY_FEX_GUEST)
const char* MapNamedFlexibleReady(uint64_t len,uint64_t generation);
const char* MapNamedFlexibleEffect(const std::function<const char*(bool)>& effect,bool& effect_started);
const char* MapNamedFlexibleGuest(uint64_t len,int prot,const char* name,uint64_t generation,const std::function<const char*(uint64_t,uint64_t)>& admit,uint64_t& address,bool& effect_started);
#endif
const char* PrepareSetFlipMemory(std::span<const AgcSetFlipView> views);
const char* PrepareUnmapGuestViews(uint64_t address,uint64_t size,std::span<const AgcSetFlipView> views);
const char* WithSetFlipCpuWrite(std::span<const AgcSetFlipView> views,const std::function<const char*()>& effect);
const char* CheckFiberBacking(uint64_t offset,uint64_t size,const FiberProtectedRange* ranges,size_t count);
bool DecodeFiberFrame(uint64_t rsp,uint64_t* caller,uint64_t* opt=nullptr,uint32_t* version=nullptr);
const char* FinalizeFiber(uint64_t fiber,bool (*is_code)(uint64_t,uint64_t),int32_t* result,const FiberProtectedRange* protected_ranges=nullptr,size_t count=0);
const char* InitializeFiber(const uint64_t* args,uint64_t stack_args,uint64_t rsp,bool (*is_code)(uint64_t,uint64_t),bool (*is_entry)(uint64_t),int32_t* result,const FiberProtectedRange* protected_ranges=nullptr,size_t count=0);
#if defined(KYTY_FEX_GUEST)
struct KernelSemaObject { uint64_t token=0; int32_t initial=0,current=0,maximum=0; bool fifo=false; std::array<char,256> name {}; size_t name_limit=256; };
const char* CreateKernelSema(const uint64_t* args,uint64_t rsp,KernelSemaObject* object,bool (*is_code)(uint64_t,uint64_t),int32_t* result,const FiberProtectedRange* ranges,size_t count);
#if defined(KYTY_FEX_GUEST)
const char* CopyKernelSemaU32(uint64_t address,uint32_t* value,bool write,bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* protected_ranges,size_t count);
const char* CopyKernelSemaU64(uint64_t address,uint64_t* value,bool write,bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* protected_ranges,size_t count);
#endif
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
void FailFiberCommit(unsigned fault);
void FiberCommitHook(void (*hook)());
#endif
#endif
#if defined(KYTY_FEX_GUEST)
const char* SetVirtualRangeNameGuest(uint64_t address,uint64_t size,uint64_t name,bool (*read_byte)(uint64_t,char*),bool (*is_code)(uint64_t,uint64_t),bool allow_whole_direct_gpu);
#endif
#if defined(KYTY_FEX_GUEST)
const char* MprotectGuest(uint64_t address, uint64_t size, int prot, bool (*is_code)(uint64_t,uint64_t), int* result);
#if defined(KYTY_FEX_GUEST)
const char* MprotectFex(uint64_t address,uint64_t size,int prot,bool (*is_code)(uint64_t,uint64_t),int* result,const FiberProtectedRange* ranges,size_t count,bool child,bool inventoried=false,const char* (*invalidate)(uint64_t,uint64_t)=nullptr,FiberRangesCause* cause=nullptr,DirectGuardOwner guard={});
#if defined(KYTY_FEX_GUEST)
[[nodiscard]] bool DirectGuardNeedsCp();
const char* DirectGuardEffect(uint64_t address,std::chrono::steady_clock::time_point deadline,std::function<const char*()> effect);
const char* RestoreDirectGuard(uint64_t address,DirectGuardOwner owner,std::span<const FiberProtectedRange> inventory,
                                   std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max());
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
bool FixturePrivateAllocation(uint64_t address,uint64_t size);
void ClearFixturePrivateAllocations();
void FailMprotectRollback();
void MprotectCommitHook(void (*hook)());
#endif
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
void FailMprotectAfter(unsigned successful_segments);
bool MetadataConsistent(uint64_t address,uint64_t size);
#endif
#endif
int KYTY_SYSV_ABI KernelMtypeprotect(const void* addr, size_t len, int type, int prot);
int KYTY_SYSV_ABI KernelWriteRemapIntoPrtCommand(uint32_t* record, uint64_t prt_vaddr,
                                                 uint64_t old_vaddr, uint64_t size, int prot,
                                                 int prot_mask, uint64_t* record_size);
int KYTY_SYSV_ABI KernelWriteUnmapToPrtCommand(uint32_t* record, uint64_t vaddr, uint64_t size,
                                               uint64_t* record_size);
int KYTY_SYSV_ABI KernelBatchMap(KernelBatchMapEntry* entries, int num_entries,
                                 int* num_entries_out);
int KYTY_SYSV_ABI KernelBatchMap2(KernelBatchMapEntry* entries, int num_entries,
                                  int* num_entries_out, int flags);
int KYTY_SYSV_ABI KernelMemoryPoolExpand(int64_t search_start, int64_t search_end, size_t len,
                                         size_t alignment, int64_t* phys_addr_out);
int KYTY_SYSV_ABI KernelMemoryPoolReserve(void* addr_in, size_t len, size_t alignment, int flags,
                                          void** addr_out);
int KYTY_SYSV_ABI KernelMemoryPoolCommit(void* addr, size_t len, int type, int prot, int flags);
int KYTY_SYSV_ABI KernelMemoryPoolDecommit(void* addr, size_t len, int flags);
int KYTY_SYSV_ABI KernelMemoryPoolBatch(const KernelMemoryPoolBatchEntry* entries, int num_entries,
                                        int* num_entries_out, int flags);
int KYTY_SYSV_ABI KernelMemoryPoolGetBlockStats(KernelMemoryPoolBlockStats* output,
                                                size_t                      output_size);

// KYTY_REFRESH_PROF: the memory operation mutex counts, per acquiring site (return address), its outermost acquisitions and
// hold time, and per (waiting site, holding site) pair its blocked locks and refused try_locks. Off, one branch more.
// Exclusive holds stay recursive. A shared hold excludes every exclusive holder but not the other shared holders. It is for
// read-only leaves that never take this mutex again (no promotion, no nested shared hold); inside an exclusive hold of the
// same thread it is a no-op.
class OperationTryReadLock;
class OperationMutex final {
public:
 [[gnu::noinline]] void lock();
 [[gnu::noinline]] bool try_lock();
 void unlock();
 // False when the calling thread already holds the mutex exclusively: nothing to release then.
 [[gnu::noinline]] bool lock_shared();
 void unlock_shared();
 // Never waits. False while an exclusive or escalated holder excludes the readers, or one waits for them. On the owner
 // thread of an exclusive or guard hold, succeeds without taking anything, as lock_shared.
 [[gnu::noinline]] bool try_lock_shared(OperationTryReadLock& hold);
 void unlock_shared(const OperationTryReadLock& hold);
 // Guard mode (FiberMemoryGuard): excludes every exclusive and guard holder, not the shared readers. The owner's first
 // nested lock() or try_lock() escalates (waits for the readers, then excludes them) until the outermost unlock. Never
 // escalate while holding the VirtualRanges, GuestAddressSpace, its backing or PhysicalMemory mutex: a reader may wait
 // for it under its shared hold.
 [[gnu::noinline]] void lock_upgrade();
 [[gnu::noinline]] bool try_lock_upgrade();
 // True on the owner thread of an unescalated guard hold.
 bool UnescalatedOwner() const noexcept { return m_owner.load(std::memory_order_relaxed)==std::this_thread::get_id() && !m_escalated; }
 // Escalates this thread's guard hold, if any, before it takes a lock a shared reader may wait for.
 [[gnu::noinline]] void EscalateOwned();
 // Trace witness of the exclusive holder and its wait for the shared readers.
 void WitnessGuest(uint32_t& holder,uint8_t& escalating) const noexcept { holder=m_holder.load(std::memory_order_relaxed); escalating=m_escalating.load(std::memory_order_relaxed); }
private:
 void Acquired(const void* site,const void* via) noexcept;
 void Exclude(bool prof,const void* site=nullptr,const void* via=nullptr);
 void Escalate(bool prof,const void* site,const void* via);
 std::recursive_mutex m_mutex;
 // Exclusive by the outermost exclusive hold or an escalated guard hold, shared by the read-only leaves. Unused under
 // x86_model bit 262144 (per-thread slots, memory.cpp GEpochModeGet), the same protocol.
 std::shared_mutex m_readers;
 // Guarded by m_mutex, written only by the owner: m_readers is held exclusively.
 bool m_escalated=false;
 // The exclusive owner, read by lock_shared to recognise its own thread.
 std::atomic<std::thread::id> m_owner{};
 std::atomic<uint32_t> m_holder{0};
 // 0 not waiting for the readers, 1 outermost exclusive hold, 2 escalation of a guard hold.
 std::atomic<uint8_t> m_escalating{0};
 // Guarded by m_mutex: written only by the owner.
 uint32_t m_depth=0,m_exclusive=0;
 uint64_t m_since=0;
};
class OperationReadLock final {
public:
 explicit OperationReadLock(OperationMutex& mutex): m_mutex(mutex),m_held(mutex.lock_shared()) {}
 ~OperationReadLock() { if(m_held) m_mutex.unlock_shared(); }
 OperationReadLock(const OperationReadLock&)=delete;
 OperationReadLock& operator=(const OperationReadLock&)=delete;
private:
 OperationMutex& m_mutex;
 const bool m_held;
};
// try_lock_shared for a long read-only leaf (SingleCpuGpuView). Under profiling its hold time is added to its site, the
// only shared site with a hold time in MEMOP.
class OperationTryReadLock final {
public:
 explicit OperationTryReadLock(OperationMutex& mutex): m_mutex(mutex),m_owns(mutex.try_lock_shared(*this)) {}
 ~OperationTryReadLock() { if(m_held) m_mutex.unlock_shared(*this); }
 OperationTryReadLock(const OperationTryReadLock&)=delete;
 OperationTryReadLock& operator=(const OperationTryReadLock&)=delete;
 [[nodiscard]] bool owns_lock() const noexcept { return m_owns; }
private:
 friend class OperationMutex;
 OperationMutex& m_mutex;
 // Written by try_lock_shared before m_owns: m_held is false on the owner thread (nothing to release).
 bool m_held=false;
 uint32_t m_site=0;
 uint64_t m_since=0;
 const bool m_owns;
};
// Prints the MEMOP lines and resets their counters (KYTY_REFRESH_PROF, with the REFRESH block).
void ReportOperationMutex(double seconds);

class ProgramMemoryPlan final {
 friend class ::Loader::RuntimeLinker;
 ProgramMemoryPlan(uint64_t search, uint64_t size, const char* name, bool runtime=false);
 uint64_t Commit();
 std::unique_lock<std::mutex> m_gpu_lock;
 std::unique_lock<OperationMutex> m_lock;
 uint64_t m_address=0,m_size=0,m_committed=0;
 bool m_runtime=false;
 std::string m_name;
 const char* m_error=nullptr;
};
uint64_t AllocateProgramMemory(uint64_t search_addr, uint64_t size,
                               Common::VirtualMemory::Mode mode, const char* name);
// Loaded modules' segments use flexible memory without taking its backing.
void ChargeFlexibleMemory(uint64_t size);
void ReleaseFlexibleMemory(uint64_t size);
void SetProgramMemoryProtection(uint64_t vaddr, uint64_t size, Common::VirtualMemory::Mode mode);
uint64_t AllocateRuntimeMemory(uint64_t search_addr, uint64_t size,
                               Common::VirtualMemory::Mode mode, const char* name,
                               bool fixed = false);
uint64_t AllocateGuestStackMemory(uint64_t search_addr, uint64_t size,
                                  Common::VirtualMemory::Mode mode, const char* name);
bool     ProtectGuestMemory(uint64_t vaddr, uint64_t size, Common::VirtualMemory::Mode mode,
                            Common::VirtualMemory::Mode* old_mode = nullptr);
// Transient PageManager watch state; does not change the guest mapping's semantic protection.
bool ProtectGuestHostMemory(uint64_t vaddr, uint64_t size, Common::VirtualMemory::Mode mode, const char* source = "tracker");
bool FreeGuestMemory(uint64_t vaddr, uint64_t size);
uint64_t PublishJsonProjection(std::span<const std::byte> bytes);
bool ReleaseJsonProjection(uint64_t address);
uint64_t PublishImmutableCodeStub(uint64_t search_addr, std::span<const uint8_t> code, const char* name,
                                  std::chrono::steady_clock::time_point deadline,
                                  bool (*overlaps_code)(uint64_t, uint64_t), uint64_t* vm_before,
                                  bool* mutated, const char** error);

#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
void     TestSetGpuRangeCallback(void (*callback)(bool mapped, uint64_t addr, size_t size));
void     TestBeforeNextGuestReserve(callback_func_t callback);
void     TestBeforeNextBackingMap(callback_func_t callback);
void     TestSetBackingReadCallback(callback_func_t callback);
void     TestSetSparseCopyCacheMode(int mode); // -1 = KYTY_SPARSE_COPY_CACHE
void     TestSetVmaMemoMode(int mode); // -1 = KYTY_VMA_MEMO
uint64_t TestVmaMemoHits();
bool     TestPlaceholderRangeIsFree(uint64_t vaddr, uint64_t size);
bool     TestGuestAddressRangeIsOwned(uint64_t vaddr, uint64_t size);
bool     TestGuestBackingOutsideAddressSpace();
uint64_t TestGuestBackingSize();
uint64_t TestFlexibleBackingHighWater();
uint64_t TestGuestFreeRangeVisits();
uint64_t TestDirectMappingCount();
uint64_t TestFlexibleMappingCount();
uint64_t TestBackingBytesZeroed();
bool     TestGuestFreeRangeBounds();
#endif

} // namespace Libs::LibKernel::Memory


#if defined(KYTY_FEX_GUEST)
namespace Libs::LibKernel::Memory {
const char* SetVirtualRangeNameFex(uint64_t address,uint64_t size,uint64_t name,bool (*read_byte)(uint64_t,char*),bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* ranges,size_t count,uint32_t* length,uint64_t* fingerprint,bool clear,DirectGuardOwner clear_owner={});
}
#endif

#if defined(KYTY_FEX_GUEST)
namespace Libs::LibKernel::Memory {
// No guest writes; a proven stack is invalidated in GPU tracking. Caller retains the child registry; refusals are named.
struct CreateRefusal { uint64_t alias=0; int mapping_type=-1; bool inventory=false; bool direct_output=false; };
const char* CheckCreateOutput(uint64_t output,const FiberProtectedRange* resources,size_t count,CreateRefusal* detail);
const char* CheckCreateStack(uint64_t stack,uint64_t size,bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* resources,size_t count,CreateRefusal* detail);
#if defined(KYTY_FEX_TEST_HOOKS)
void FailCreateInventory(bool fail);
#endif
const char* CopyCreateName(uint64_t name,bool (*read_byte)(uint64_t,char*),uint32_t* length,uint64_t* fingerprint);
uint64_t CatalogueDigest(uint64_t address,uint64_t size);
#if defined(KYTY_FEX_GUEST)
uint64_t VmGeneration();
bool VmRangeUnchanged(uint64_t generation,uint64_t address,uint64_t size,const char** refusal=nullptr);
#if defined(KYTY_FEX_GUEST)
// Tracks replacement of this word's mapping for the lifetime of a single portable wait.
class GuestWaitWord {
public:
 enum class ReadStatus { Ready, Invalid, HostUnreadable };
 explicit GuestWaitWord(uint64_t guest);
 ~GuestWaitWord();
 GuestWaitWord(const GuestWaitWord&)=delete;
 GuestWaitWord& operator=(const GuestWaitWord&)=delete;
 ReadStatus Read(uint64_t* value) const;
 const std::atomic<bool>& Replaced() const { return m_replaced; }

private:
 friend class VirtualRanges;
 static GuestWaitWord* s_waiters;
 GuestWaitWord* m_next=nullptr;
 const uint64_t m_guest;
 // Written under the exclusive operation hold (InvalidateWaitWords), read by the lock-free Read.
 std::atomic<bool> m_replaced{false};
 // Range generation at which Read last proved this word's range; only the waiting thread uses it.
 mutable uint64_t m_generation=0;
};
#endif
bool BeginCreateVm();
bool CheckCreateVm(bool (*is_code)(uint64_t,uint64_t),uint64_t* added,uint64_t* generation);
void EndCreateVm();
void RuntimeAllocation(bool enabled,bool private_page=false);
#endif
#if defined(KYTY_FEX_GUEST)
bool DirectAliasesCode(uint64_t address,uint64_t size,bool (*is_code)(uint64_t,uint64_t));
// Physical aliasing of an output against inventoried resources: index of the first entry whose Direct view shares a
// physical offset with a Direct view of the target, -1 if none, -2 if an entry's span cannot be established.
long DirectAliasEntry(uint64_t address,uint64_t size,const FiberProtectedRange* entries,size_t count);
struct DirectSpan { uint64_t offset,size; };
bool DirectSpans(uint64_t address,uint64_t size,std::vector<DirectSpan>& spans);
#endif
}
#endif

#endif /* EMULATOR_INCLUDE_EMULATOR_KERNEL_MEMORY_H_ */
