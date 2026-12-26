#include "graphics/host_gpu/renderer/renderContext.h"
#include <map>
#include <set>

#include "common/assert.h"
#include "common/guestMemory.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "common/logging/log.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/renderer/cmdRecord.h"
#include "graphics/host_gpu/renderer/cache/refreshProf.h"
#include "graphics/host_gpu/renderer/cache/recorderHostCopy.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/unmapWaitPolicy.h"
#include "graphics/presentation/videoOut.h"
#include "kernel/memory.h"
#include "libs/errno.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <thread>
#include <vector>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

namespace Libs::Graphics {

RenderContext::RenderContext(GraphicContext& graphics)
    : m_graphics(graphics), m_render_executor(*this), m_command_scheduler(*this, graphics),
      m_descriptor_heap(graphics, m_command_scheduler.GetMasterSemaphore()), m_sampler_cache(graphics),
      m_buffer_cache(graphics, m_command_scheduler, m_page_manager, m_texture_cache),
      m_texture_cache(graphics, m_command_scheduler, m_page_manager, m_buffer_cache),
      m_image_heap(*this, m_page_manager), m_pipeline_cache(graphics, &m_image_heap),
      m_occlusion_queries(graphics, m_command_scheduler), m_host_gpu_clock(graphics) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	m_command_scheduler.MarkMainRecorder();
	if (graphics.ray_query_enabled) {
		m_ray_tracing = std::make_unique<RayTracing>(*this);
	}
}

RenderContext::~RenderContext() {
	ShutdownGpu();
	m_command_scheduler.Shutdown();
}

void RenderContext::InitializeGpu(VideoOut::VideoOutDriver* video_out) {
	std::lock_guard guard(m_guard_cp_mutex);
	EXIT_IF(m_gpu != nullptr);
	m_video_out = video_out;
	m_gpu       = std::make_unique<GuestGpu>(*this);
	m_guard_cp_open=true;
}

void RenderContext::ShutdownGpu() {
	{
		std::lock_guard guard(m_guard_cp_mutex);
		m_guard_cp_open=false;
	}
	if (m_gpu != nullptr) {
		m_gpu->Shutdown();
		// KYTY_EOP_AT_GPU: label deliveries may still queue fix-ups on the guest GPU (refused once
		// it stops); they finish before it is destroyed. The GPU thread submitted everything.
		if (EopAtGpu::Enabled() && m_command_scheduler.Active()) {
			m_command_scheduler.DrainPriorityOperations();
		}
		{
			std::lock_guard guard(m_guard_cp_mutex);
			m_gpu.reset();
		}
	}
	if (m_video_out != nullptr) {
		if (m_command_scheduler.Active()) {
			m_command_scheduler.Finish();
		}
		m_command_scheduler.DrainPriorityOperations();
		m_video_out = nullptr;
	}
}

GuestGpu& RenderContext::GetGpu() const {
	EXIT_IF(m_gpu == nullptr);
	return *m_gpu;
}

VideoOut::VideoOutDriver& RenderContext::GetVideoOut() const {
	EXIT_IF(m_video_out == nullptr);
	return *m_video_out;
}

std::span<const uint8_t> RenderContext::GuestDrawAttachmentSnapshot(uint64_t address,uint64_t size) const noexcept {
 if (!Common::GuestMemory::base || !GuestGpu::IsGpuThread()) return {};
 for (const auto& attachment:m_guest_draw_attachments) {
  const auto base=attachment.lease->GuestAddress();
  const auto width=attachment.before.size();
  if (address>=base && size<=width && address-base<=width-size) return attachment.before.subspan(address-base,size);
 }
 return {};
}
bool RenderContext::CopyGuestComputeBacking(uint64_t address,void* data,uint64_t size,bool copy_private) {
 if (const auto snapshot=GuestDrawAttachmentSnapshot(address,size);!snapshot.empty()) {
  std::memcpy(data,snapshot.data(),size);
  return true;
 }
 // Only the image download may seed padding from an unpublished image's backing.
 const auto retained=std::atomic_load(&m_retained_guest_images);
 if(retained && size && std::ranges::any_of(retained->Views(),[&](const auto& image) {
     return address<image.range.End() && (address>=image.range.address || size>image.range.address-address);
 })) return false;
 const auto owner=GuestComputeOwner();
 if(!owner) return copy_private ? LibKernel::Memory::CopySparseMemory(address,data,size) : LibKernel::Memory::TryReadSparseBacking(address,data,size);
 if(owner->CopyBacking(address,{static_cast<uint8_t*>(data),size})==LibKernel::Memory::DirectCpuStatus::Ready) return true;
 if(m_guest_draw_targets) for(const auto& lease:*m_guest_draw_targets) {
  const auto base=lease.GuestAddress(),width=lease.Width();
  if(address<base || size>width || address-base>width-size) continue;
  std::vector<uint8_t> bytes(width);
  if(lease.CopyGpuWriteBacking(bytes)!=LibKernel::Memory::DirectCpuStatus::Ready) return false;
  std::memcpy(data,bytes.data()+(address-base),size);return true;
 }
 return false;
}
void RenderContext::WaitGuestScopeTick(uint64_t tick,const char* scope,std::chrono::steady_clock::time_point deadline) {
 // shortcut: a fixed 10 s bound for one draw/dispatch scope; make it configurable if a real workload needs more.
 if (deadline==std::chrono::steady_clock::time_point{}) deadline=std::chrono::steady_clock::now()+std::chrono::seconds(GuestGpuScopeRetireWaitSeconds);
 const bool profile=PerfStats::t_profile_guest_dispatch_scope && std::strncmp(scope,"compute_",8)==0;
 if(tick==m_command_scheduler.CurrentTick()) {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopeFlushNs,profile);
  m_command_scheduler.Flush();
  if(PerfStats::BindProfEnabled()) {
   auto counter=PerfStats::Counter::GuestOtherScopeSubmits;
   if(profile) counter=PerfStats::Counter::GuestDispatchScopeSubmits;
   else if(std::strncmp(scope,"draw",4)==0) counter=PerfStats::Counter::GuestDrawScopeSubmits;
   PerfStats::Add(counter,1);
  }
 }
 auto& master=m_command_scheduler.GetMasterSemaphore();
 {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopeTimelineNs,profile);
  // Expiry stops here: nothing is published and no scope resource is released while the GPU may use it.
  if(!master.WaitUntil(tick,deadline)) EXIT("GUEST_SCOPE_REFUSED phase=gpu_retire_timeout scope=%s tick=%llu known=%llu\n",scope,static_cast<unsigned long long>(tick),static_cast<unsigned long long>(master.KnownGpuTick()));
 }
 // The submission fence signals separately from the timeline value; WaitRetired then finds it signaled.
 {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopeFenceNs,profile);
  if(!m_command_scheduler.WaitFencesUntil(tick,deadline)) EXIT("GUEST_SCOPE_REFUSED phase=fence_timeout scope=%s tick=%llu\n",scope,static_cast<unsigned long long>(tick));
 }
 {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopePriorityNs,profile);
  if(!m_command_scheduler.WaitPriorityOperationsUntil(tick,deadline)) EXIT("GUEST_SCOPE_REFUSED phase=priority_operations_timeout scope=%s tick=%llu\n",scope,static_cast<unsigned long long>(tick));
 }
}
LibKernel::Memory::DirectCpuStatus RenderContext::WaitGuestComputeRetired(const LibKernel::Memory::DirectGpuResourceBatch& owner,std::chrono::steady_clock::time_point deadline) {
 using namespace LibKernel::Memory;
 if(GuestComputeOwner().get()!=&owner || !GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || !m_command_scheduler.Active() || !m_graphics.release_waits_for_submission_fence) return DirectCpuStatus::CoherenceUnavailable;
 {
  const auto tick=m_command_scheduler.CurrentTick();WaitGuestScopeTick(tick,m_guest_draw_targets ? "draw_retire" : "compute_retire",deadline);
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopeDrainNs,PerfStats::t_profile_guest_dispatch_scope && !m_guest_draw_targets);
  m_command_scheduler.Wait(tick);m_command_scheduler.WaitRetired(tick);m_command_scheduler.WaitPriorityOperations(tick);m_command_scheduler.PopPendingOperations();
 }
 return DirectCpuStatus::Ready;
}
bool RenderContext::ReuseGuestDrawScopeRetirement() {
 constexpr bool enabled = Common::GuestMemory::FexBuild; // frozen at its validated value
 return enabled;
}
LibKernel::Memory::DirectCpuStatus RenderContext::BeginGuestComputeResources(std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch> owner,bool retry_texture_lock,std::chrono::steady_clock::time_point deadline,GuestRange borrowed,bool overwrite_borrowed,uint64_t draw_upload_tick,bool cpu_only) {
 using namespace LibKernel::Memory;
 const RefreshProf::ThreadMark drop_site(RefreshProf::t_drop_site,RefreshProf::DropScopeBegin);
 const auto refuse=[](const char* why,const char* fields="none",std::array<uint64_t,10> details={}) { return GpuCodeRefuse(why,fields,details,nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable); };
 if(!owner || GuestComputeOwner() || !GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || !m_command_scheduler.Active() || !m_graphics.release_waits_for_submission_fence) return refuse("compute.scope.entry_or_fence_mode");
 const bool exact_pm4=std::ranges::any_of(owner->Requests(),&DirectGpuResourceRequest::pm4_exact_read);
 const bool pm4_write=owner->Requests().size()==1 && owner->Requests().front().pm4_write.size;
 // Heap descriptors may retain an image or describe memory reached through another Direct view.
 if(pm4_write && m_graphics.null_descriptor_enabled) return refuse("write_data.scope.image_heap");
 if(!borrowed.Empty()) {
  if(borrowed!=RetainedGuestImageRange() || m_guest_draw_targets) return refuse("compute.scope.borrowed_image");
 }
 const auto retained=std::atomic_load(&m_retained_guest_images);
 const bool reattach=retained && retained->count==2;
 if(reattach && (!borrowed.Empty() || m_guest_draw_targets ||
    std::ranges::any_of(retained->Views(),[&](const auto& image) {
     return owner->RetainWriter(image.range.address,image.range.size,/*exact_view=*/true)!=image.writer;
    }))) return refuse("compute.scope.retained_writers");
 const auto already_watched=[&](const DirectCpuAlias& alias) {
  return reattach && std::ranges::any_of(retained->Views(),[&](const auto& image) {
   return image.range==GuestRange{alias.address,alias.size};
  });
 };
 // For a PM4 write without borrowing or reattachment, check registered images on aliases outside PM4 pages for auxiliary
 // state. The subsequent clean checks can refuse GPU-only data before unmapping.
 if(pm4_write && borrowed.Empty() && !reattach) for(const auto& lease:owner->Leases()) if(!lease.SharesPm4Page()) for(const auto& alias:lease.Aliases())
  if(m_texture_cache.IsRegionRegistered(alias.address,alias.size) && !m_texture_cache.NativeYieldContained(alias.address,alias.size)) {
   PerfStats::Add(PerfStats::Counter::NativeRefuseScope,1);
   return refuse("compute.scope.native_uncontained","address,size",{alias.address,alias.size});
  }
 std::set<uint64_t> regions;
 std::map<uint64_t,GuestComputePageWatch> pages;
 {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopePreflightNs,PerfStats::t_profile_guest_dispatch_scope && !m_guest_draw_targets);
  for(const auto& lease:owner->Leases()) for(const auto& alias:lease.Aliases()) for(auto at=alias.address-alias.address%TRACKER_REGION_SIZE;at<alias.address+alias.size;at+=TRACKER_REGION_SIZE) {regions.insert(at);if(regions.size()>GpuCodeTableLimit) return refuse("compute.scope.region_limit");}
  for(size_t i=0;i<owner->Leases().size();++i) {
   const auto& request=owner->Requests()[i];
   const bool gpu_may_write=(unsigned(request.access)&unsigned(DirectGpuResourceAccess::Write)) || request.shared_draw_dcc_keys;
   for(const auto& alias:owner->Leases()[i].Aliases()) {
    if(already_watched(alias)) continue;
    for(auto at=alias.address;at<alias.address+alias.size;at+=TRACKER_PAGE_SIZE) {
     const auto mode=owner->CpuProtection(at,TRACKER_PAGE_SIZE);
     if(!mode) return refuse("compute.scope.alias_rights","page,size",{at,TRACKER_PAGE_SIZE});
     if(!m_page_manager.CanGuestComputeScope(at,TRACKER_PAGE_SIZE)) return refuse("compute.scope.alias_watch","page,size,cpu,gpu_may_write",{at,TRACKER_PAGE_SIZE,unsigned(*mode),gpu_may_write});
     auto& page=pages.try_emplace(at,GuestComputePageWatch{*mode,false}).first->second;
     page.gpu_may_write|=gpu_may_write;
    }
   }
  }
 }
 // Nothing has changed in the caches yet; every range was admitted and globally preflighted.
 const bool can_check_retirement=(!m_guest_draw_targets || ReuseGuestDrawScopeRetirement()) && CpPipeline::BackIdle();
 if(can_check_retirement) CpPipeline::Drain();
 const bool deadline_live=deadline==std::chrono::steady_clock::time_point{} || std::chrono::steady_clock::now()<deadline;
 const bool keep_target_upload=can_check_retirement && deadline_live && draw_upload_tick && m_guest_draw_targets &&
                               m_command_scheduler.TryReuseRetiredSharedQueue({},draw_upload_tick);
 const auto entry_wait=[&] {
  const auto previous_tick=m_command_scheduler.CurrentTick();WaitGuestScopeTick(previous_tick,m_guest_draw_targets ? "draw_entry" : "compute_entry",deadline);
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopeDrainNs,PerfStats::t_profile_guest_dispatch_scope && !m_guest_draw_targets);
  m_command_scheduler.Wait(previous_tick);m_command_scheduler.WaitRetired(previous_tick);m_command_scheduler.WaitPriorityOperations(previous_tick);m_command_scheduler.PopPendingOperations();
 };
 if(keep_target_upload || (can_check_retirement && deadline_live && m_command_scheduler.TryReuseRetiredSharedQueue())) {
  if(PerfStats::BindProfEnabled()) PerfStats::Add(m_guest_draw_targets ? PerfStats::Counter::GuestDrawScopeRetirementReuses : PerfStats::Counter::GuestScopeEntryRetirementReuses,1);
 } else {
  entry_wait();
 }
 const auto checks=[&]() -> DirectCpuStatus {
 if(exact_pm4 && !m_command_scheduler.NoPrivateCallbacksGuest())
  return GpuCodeRefuse("gpu_resource.pm4_pending_callbacks","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 for(const auto& lease:owner->Leases()) if(lease.SharesPm4Page()) {
  const auto exact=lease.ExactReadAliases();
  if(exact.empty()) return refuse("gpu_resource.pm4_exact_aliases");
  for(const auto& alias:exact) {
   if(m_texture_cache.WriteBackTick(alias.address,alias.size)) return refuse("gpu_resource.pm4_texture_writeback","address,size",{alias.address,alias.size});
   // Formatted buffers may normally take their bytes from an image. An overlapping image must refuse this backing-only path.
   auto status=m_texture_cache.TryGpuCodeClean(alias.address,alias.size);
   if(status==DirectCpuStatus::Ready) status=m_buffer_cache.TryGpuCodeClean(alias.address,alias.size,/*clean_registered=*/true);
   if(status!=DirectCpuStatus::Ready) return status;
  }
 }
 for(const auto& lease:owner->Leases()) if(!lease.SharesPm4Page()) for(const auto& alias:lease.Aliases()) {
  if(pm4_write && m_texture_cache.WriteBackTick(alias.address,alias.size)) return refuse("write_data.scope.texture_writeback","address,size",{alias.address,alias.size});
  if(!m_buffer_cache.GuestComputeClean(alias.address,alias.size,*owner)) return refuse("compute.scope.changed_before_effects");
  if(already_watched(alias)) continue;
  const auto texture=m_texture_cache.GuestComputeClean(alias.address,alias.size,retry_texture_lock);
  if(texture!=DirectCpuStatus::Ready) return texture;
 }
 return DirectCpuStatus::Ready;
 };
 auto status=checks();
 if(status!=DirectCpuStatus::Ready) return status;
 m_guest_compute_watches.assign(pages.begin(),pages.end());m_guest_compute_watched=0;
 m_borrowed_guest_image=borrowed;
 m_overwrite_borrowed_guest_image=overwrite_borrowed;
 std::atomic_store(&m_guest_compute_owner,owner);
 {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopeInvalidateNs,PerfStats::t_profile_guest_dispatch_scope && !m_guest_draw_targets);
  for(const auto& lease:owner->Leases()) if(!lease.SharesPm4Page()) for(const auto& alias:lease.Aliases()) {
   if(!already_watched(alias)) m_texture_cache.UnmapMemory(alias.address,alias.size);
   m_buffer_cache.RetireGuestDrawBacking(alias.address,alias.size);
  }
 }
 {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopeProtectNs,PerfStats::t_profile_guest_dispatch_scope && !m_guest_draw_targets);
  SetGuestComputeWatches(true);
 }
 owner->m_prepared=true;
 if(keep_target_upload && PerfStats::GuestComputeFlowEnabled()) std::fputs("GUEST_DRAW_TARGET_UPLOAD_REUSED\n",stderr);
 if(PerfStats::GuestComputeFlowEnabled() && !owner->m_logical.empty()) {
  PerfStats::GuestComputeFlow('S',0,0,0);
  for(const auto& request:owner->m_logical)
   owner->TraceComputeFlow(m_guest_draw_targets ? 'D' : 'C',request.address,request.size,unsigned(request.access));
 }
 return DirectCpuStatus::Ready;
}
void RenderContext::SetGuestComputeWatches(bool enabled) {
 const auto count=enabled ? m_guest_compute_watches.size() : m_guest_compute_watched;
 for(size_t first=0;first<count;) {
  const auto& [address,page]=m_guest_compute_watches[first];
  const auto region_end=address-address%TRACKER_REGION_SIZE+TRACKER_REGION_SIZE;
  auto last=first+1;
  while(last<count) {
   const auto& [next_address,next_page]=m_guest_compute_watches[last];
   if(next_address>=region_end || next_address!=address+(last-first)*TRACKER_PAGE_SIZE || next_page.cpu!=page.cpu || next_page.gpu_may_write!=page.gpu_may_write) break;
   ++last;
  }
  const auto size=(last-first)*TRACKER_PAGE_SIZE;
  m_page_manager.SetGuestComputeScope(address,size,enabled,page.cpu,page.gpu_may_write);
  if(enabled) m_guest_compute_watched=last;
  first=last;
 }
}
void RenderContext::EndGuestComputeResources() {
 RenderContextLock render_lock(m_mutex);
 const RefreshProf::ThreadMark drop_site(RefreshProf::t_drop_site,RefreshProf::DropScopeEnd);
 const auto owner=GuestComputeOwner();if(!owner) return;
 const bool can_reuse=!m_guest_draw_targets || ReuseGuestDrawScopeRetirement();
 if(owner->m_prepared) {
  // The drain after invalidation still retires all cache releases before the watches are removed.
  if(can_reuse && m_command_scheduler.HasRetiredEmptyLocalBuffer()) {
   if(PerfStats::BindProfEnabled()) PerfStats::Add(m_guest_draw_targets ? PerfStats::Counter::GuestDrawScopeRetirementReuses : PerfStats::Counter::GuestScopeCleanupRetirementSkips,1);
  } else if(owner->WaitGpuRetired()!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_COMPUTE_REFUSED phase=scope_fence\n");
  m_texture_cache.ParkGuestSampledImages();
 }
 constexpr bool release_retired = Common::GuestMemory::FexBuild; // frozen at its validated value
 const bool retired=release_retired && owner->m_prepared && can_reuse &&
                    m_command_scheduler.TryReuseRetiredSharedQueue();
 const auto retained=std::atomic_load(&m_retained_guest_images);
 {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopeInvalidateNs,PerfStats::t_profile_guest_dispatch_scope && !m_guest_draw_targets);
  for(const auto& lease:owner->Leases()) if(!lease.SharesPm4Page()) for(const auto& alias:lease.Aliases()) {
   if(!retained || std::ranges::none_of(retained->Views(),[&](const auto& image) { return image.range==GuestRange{alias.address,alias.size}; }))
    m_texture_cache.UnmapMemory(alias.address,alias.size,retired);
   m_buffer_cache.RetireGuestDrawBacking(alias.address,alias.size,retired);
  }
 }
 // Invalidation can enqueue cache releases even after the scope's GPU work retired.
 if(owner->m_prepared && can_reuse && m_command_scheduler.TryReuseRetiredSharedQueue()) {
  if(PerfStats::BindProfEnabled()) PerfStats::Add(m_guest_draw_targets ? PerfStats::Counter::GuestDrawScopeRetirementReuses : PerfStats::Counter::GuestScopeExitRetirementReuses,1);
 } else {
  // Today's exit leaves no callback queued (the purge's releases included): the next batch refuses on one (compute.resources.callbacks_or_fence).
  const auto tick=m_command_scheduler.CurrentTick();WaitGuestScopeTick(tick,m_guest_draw_targets ? "draw_exit" : "compute_exit");
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopeDrainNs,PerfStats::t_profile_guest_dispatch_scope && !m_guest_draw_targets);
  m_command_scheduler.Wait(tick);m_command_scheduler.WaitRetired(tick);m_command_scheduler.WaitPriorityOperations(tick);m_command_scheduler.PopPendingOperations();
 }
 m_buffer_cache.ReleaseGuestComputeReads();
 {
  PerfStats::ScopedTimer timer(PerfStats::Counter::GuestScopeProtectNs,PerfStats::t_profile_guest_dispatch_scope && !m_guest_draw_targets);
  SetGuestComputeWatches(false);
 }
 m_borrowed_guest_image={};
 m_overwrite_borrowed_guest_image=false;
 owner->m_prepared=false;owner->m_retired=false;m_guest_compute_watches.clear();m_guest_compute_watched=0;std::atomic_store(&m_guest_compute_owner,std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch>{});
}

ImageId RenderContext::BorrowedGuestImage(GuestRange range,bool storage) const {
 if(!GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || range.Empty()) return {};
 const auto retained=std::atomic_load(&m_retained_guest_images);
 if(!retained) return {};
 if(retained->count==1)
  return range==m_borrowed_guest_image && (!storage || m_overwrite_borrowed_guest_image) ? RetainedGuestImageId(range) : ImageId{};
 if(!GuestComputeOwner()) return {};
 for(const auto& image:retained->Views()) if(image.range==range) return image.image;
 return {};
}

GuestRange RenderContext::RetainedGuestImageRange() const {
 const auto resident=std::atomic_load(&m_retained_guest_images);
 return resident && !resident->paired ? resident->images.front().range : GuestRange{};
}

bool RenderContext::HasPartialRetainedGuestImages() const noexcept {
 const auto resident=std::atomic_load(&m_retained_guest_images);
 return resident && resident->paired && resident->count==1;
}

ImageId RenderContext::RetainedGuestImageId(GuestRange range) const {
 if(const auto resident=std::atomic_load(&m_retained_guest_images))
  for(const auto& image:resident->Views()) if(image.range==range) return image.image;
 return {};
}

std::array<std::shared_ptr<const LibKernel::Memory::DirectCpuRecord>,2> RenderContext::RetainedGuestImageWriters() const {
 const auto resident=std::atomic_load(&m_retained_guest_images);
 if(!resident || resident->count!=2 || GuestComputeOwner()) return {};
 return {resident->images[0].writer,resident->images[1].writer};
}

bool RenderContext::DeferRetainedGuestLabel(uint64_t address,uint64_t value) {
 using namespace LibKernel::Memory;
 const auto range=RetainedGuestImageRange();
 if(range.Empty() || m_retained_guest_label || GuestComputeOwner() || !GuestGpu::IsGpuThread()) return false;
 DirectCpuLease lease;
 if(AcquireDirectCpu(address,DirectCpuAccess::Write64,lease)!=DirectCpuStatus::Ready ||
    PrepareDirectCpu(lease)!=DirectCpuStatus::Ready) return false;
 m_retained_guest_label.emplace(RetainedGuestLabel{std::move(lease),value});
 return true;
}

bool RenderContext::RetainGuestComputeImages(std::span<const GuestRange> ranges) {
 using namespace LibKernel::Memory;
 const auto refuse=[&](const char* site,GuestRange range={}) {
  if(PerfStats::GuestComputeFlowEnabled())
   std::fprintf(stderr,"GUEST_COMPUTE_RETAIN_NEXT_REFUSED site=%s bytes=%llu\n",site,static_cast<unsigned long long>(range.size));
  return false;
 };
 if(!GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || ranges.empty() || ranges.size()>2 ||
    m_guest_draw_targets) return refuse("entry");
 RenderContextLock lock(m_mutex);
 if(HasRetainedGuestImages() || m_retained_guest_label) return refuse("entry");
 const auto owner=GuestComputeOwner();
 if(!owner || !owner->m_prepared) return refuse("owner");
 const bool multiple=ranges.size()==2;
 if(multiple && PublishedGuestImageWritersPinned()) return refuse("published_writer");
 auto images=std::make_shared<RetainedGuestImages>();
 images->paired=multiple;
 std::scoped_lock texture_lock(m_texture_cache.m_lock);
 for(const auto range:ranges) {
  if(!range.Valid() || (range.address|range.size)%TRACKER_PAGE_SIZE) return refuse("alignment",range);
  if(images->count && range.address<images->images.front().range.End() && images->images.front().range.address<range.End())
   return refuse("overlap",range);
  if(owner->CanonicalAddress(range.address,range.size)!=range.address) return refuse("owner",range);
  // A pair carries only the exact two writer records. A larger or multiply mapped lease
  // could block an unrelated input of the next dispatch or leave an unwatched CPU alias.
  auto writer=owner->RetainWriter(range.address,range.size,multiple);
  if(!writer) return refuse("writer",range);
  bool view_found=false;
  for(const auto& lease:owner->Leases()) for(const auto& alias:lease.Aliases()) {
   if(alias.address>=range.End() || range.address>=alias.address+alias.size) continue;
   if(GuestRange{alias.address,alias.size}!=range) return refuse("alias",range);
   view_found=true;
  }
  if(!view_found) return refuse("view",range);
  const auto ids=m_texture_cache.FindImagesInRegion(range.address,range.size);
  if(ids.size()!=1 || m_texture_cache.m_readback_storage_images) return refuse("image_count_or_readback",range);
  const auto id=ids.front();
  const auto& image=m_texture_cache.m_slot_images[id];
  const auto& info=image.info;
  if(info.data!=range || !image.IsGpuModified() || image.IsCpuDirty() || image.IsBufferModified() ||
     info.HasMetadata() || info.HasStencil() || info.IsDepth() || info.GetColorTransform()!=ColorTransform::None ||
     image.usage.video_out || image.usage.render_target || image.guest_siblings || image.heap_refs.load(std::memory_order_relaxed)!=0 ||
     !image.SafeToDownload() || !m_texture_cache.CanDownload(image)) return refuse("image_shape",range);
  images->images[images->count++]={range,id,std::move(writer)};
 }

 // Publish the complete set after arming every watch and before ending the live scope.
 m_retained_guest_producer_tick=m_command_scheduler.CurrentTick();
 for(const auto& image:images->Views()) m_page_manager.UpdatePageWatchers<true,true>(image.range.address,image.range.size);
 std::atomic_store(&m_retained_guest_images,std::shared_ptr<const RetainedGuestImages>(std::move(images)));
 return true;
}

std::shared_ptr<const LibKernel::Memory::DirectCpuRecord> RenderContext::RetainGuestImageWriter(uint64_t page) const {
 if(const auto resident=std::atomic_load(&m_retained_guest_images))
  for(const auto& image:resident->Views()) if(page>=image.range.address && page<image.range.End()) return image.writer;
 return {};
}

bool RenderContext::RecordRetainedGuestImage(GuestRange range) {
 const auto resident=std::atomic_load(&m_retained_guest_images);
 if(!resident || std::ranges::none_of(resident->Views(),[&](const auto& image) { return image.SelectedBy(range); }))
  return false;
 EXIT_IF(!GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || m_retained_guest_readback_tick ||
         (GuestComputeOwner() && (resident->paired || resident->images.front().range!=m_borrowed_guest_image)));
 std::scoped_lock texture_lock(m_texture_cache.m_lock);
 for(const auto& image:resident->Views()) {
  if(!image.SelectedBy(range)) continue;
  const auto ids=m_texture_cache.FindImagesInRegion(image.range.address,image.range.size);
  EXIT_IF(ids.size()!=1 || ids.front()!=image.image || m_texture_cache.m_slot_images[image.image].info.data!=image.range);
 }
 for(const auto& image:resident->Views()) {
  if(!image.SelectedBy(range)) continue;
  EXIT_IF(!m_texture_cache.DownloadImageMemory(image.image,nullptr,/*capture=*/false,image.writer));
 }
 m_retained_guest_readback_tick=m_command_scheduler.CurrentTick();
 return true;
}

bool RenderContext::SignalRetiredGuestLabel() {
 if(RetainedGuestImageRange().Empty() || !m_retained_guest_label || GuestComputeOwner() || m_retained_guest_readback_tick ||
    !GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation()) return false;
 const auto tick=m_retained_guest_producer_tick;
 if(!m_command_scheduler.GetMasterSemaphore().IsFree(tick) ||
    !m_command_scheduler.WaitFencesUntil(tick,std::chrono::steady_clock::now()) ||
    m_command_scheduler.PriorityOperationsPending(tick)) return false;
 StoreRetainedGuestLabel();
 return true;
}

void RenderContext::NoteRetainedGuestImageWrite() {
 EXIT_IF(!m_overwrite_borrowed_guest_image || !GuestComputeOwner() || m_retained_guest_label ||
         !GuestGpu::IsGpuThread() || m_retained_guest_readback_tick);
 m_retained_guest_producer_tick=m_command_scheduler.CurrentTick();
}

void RenderContext::StoreRetainedGuestLabel() {
 if(!m_retained_guest_label) return;
 m_retained_guest_label->lease.Store64(m_retained_guest_label->value);
 m_retained_guest_label.reset();
}

bool RenderContext::PublishedGuestImageWritersPinned() const {
 return std::ranges::any_of(m_published_guest_image_writers,[](const auto& writer) { return !writer.expired(); });
}

void RenderContext::CompleteRetainedGuestImage(GuestRange range) {
 const auto resident=std::atomic_load(&m_retained_guest_images);
 const auto tick=m_retained_guest_readback_tick;
 EXIT_IF(!resident || !tick || !m_command_scheduler.GetMasterSemaphore().IsFree(tick) ||
         m_command_scheduler.PriorityOperationsPending(tick));
 std::shared_ptr<RetainedGuestImages> remaining;
 for(const auto& image:resident->Views()) {
  if(!image.SelectedBy(range)) {
   remaining=std::make_shared<RetainedGuestImages>();
   remaining->paired=resident->paired;
   remaining->images[0]=image;
   remaining->count=1;
   continue;
  }
  m_texture_cache.UnmapMemory(image.range.address,image.range.size,/*retired=*/true);
  m_page_manager.UpdatePageWatchers<false,true>(image.range.address,image.range.size);
  if(resident->paired) {
   const auto slot=std::ranges::find_if(m_published_guest_image_writers,[](const auto& writer) { return writer.expired(); });
   EXIT_IF(slot==m_published_guest_image_writers.end());
   *slot=image.writer;
  }
 }
 m_retained_guest_readback_tick=0;
 if(!remaining) {
  StoreRetainedGuestLabel();
  m_retained_guest_producer_tick=0;
 }
 std::atomic_store(&m_retained_guest_images,std::shared_ptr<const RetainedGuestImages>(std::move(remaining)));
}

bool RenderContext::PublishRetainedGuestImage(GuestRange range) {
 if(!HasRetainedGuestImages()) return false;
 RenderContextLock lock(m_mutex);
 if(!RecordRetainedGuestImage(range)) return false;
 WaitGuestScopeTick(m_retained_guest_readback_tick,"retained_image");
 m_command_scheduler.PopPendingOperations();
 CompleteRetainedGuestImage(range);
 return true;
}

bool RenderContext::TryCpuGpuFault(uint64_t page,bool write) {
	if (!m_gpu || GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() ||
	    page % TRACKER_PAGE_SIZE || !GuestRange{page, TRACKER_PAGE_SIZE}.Valid()) return false;
	using LibKernel::Memory::CommandOriginGuest;
	const GuestRange fault{page, TRACKER_PAGE_SIZE};
	const bool targeted=[&] {
		const auto resident=std::atomic_load(&m_retained_guest_images);
		return resident && resident->paired &&
		       std::ranges::any_of(resident->Views(),[&](const auto& image) { return image.SelectedBy(fault); });
	}();
	bool published = false;
	const auto serve = [&] {
		CpPipeline::Drain();
		if (GuestComputeOwner() || !IsMapped(page, TRACKER_PAGE_SIZE)) return;
		if (targeted) {
			published = PublishRetainedGuestImage(fault);
		} else if ((RetainGuestImageWriter(page) && PublishRetainedGuestImage()) || WaitWriteBacks(page, TRACKER_PAGE_SIZE)) {
			published = true;
		} else if (m_buffer_cache.IsRegionGpuModified(page, TRACKER_PAGE_SIZE) &&
		           m_buffer_cache.CanReadMemoryExact(page, TRACKER_PAGE_SIZE)) {
			m_buffer_cache.ReadMemory(page, TRACKER_PAGE_SIZE);
			published = !m_buffer_cache.IsRegionGpuModified(page, TRACKER_PAGE_SIZE);
		}
		if (published && write) {
			published = InvalidateMemory(page, TRACKER_PAGE_SIZE);
		}
	};
	const bool completed = m_gpu->TrySendCommandSync([&] { serve(); }, targeted ? CommandOriginGuest::RetainedImageFault : CommandOriginGuest::ReadMemory, 0, 0, false);
	return completed && published;
}

bool RenderContext::PublishNativeBiased(uint64_t address, uint64_t size, PerfStats::Counter gate, bool buffers) {
	const auto fail = [&](const char* cause, GuestRange object = {}) {
		return false;
	};
	const bool ok = [&] {
		if (!GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || !GuestRange {address, size}.Valid()) return fail("prepare.native_yield.context");
		CpPipeline::Drain();
		// A scope's leases and a retained image's writer publish their own bytes; this one must not write under them.
		// The CP pipeline back thread records no publication either.
		const bool scope = bool(GuestComputeOwner()) || CpPipeline::IsBackThread();
		const auto retained = std::atomic_load(&m_retained_guest_images);
		if (retained)
			for (const auto& image: retained->Views())
				if (address < image.range.End() && image.range.address < address + size) return fail("prepare.native_yield.retained", image.range);
		bool published = false;
		if (buffers && (m_buffer_cache.HasGpuDirtyBytes(address, size) || m_buffer_cache.IsRegionGpuModified(address, size))) {
			if (scope || !m_buffer_cache.CanReadMemoryExact(address, size)) return fail("prepare.native_yield.buffer_inexact");
			m_buffer_cache.ReadMemory(address, size);
			if (m_buffer_cache.IsRegionGpuModified(address, size)) return fail("prepare.native_yield.buffer_modified");
			published = true;
		}
		if (m_texture_cache.WriteBackTick(address, size) != 0) {
			if (scope) return fail("prepare.native_yield.writeback_scope");
			published |= WaitWriteBacks(address, size);
		}
		std::shared_ptr<std::atomic<bool>> write_failed;
		const char* record_cause = "prepare.native_yield.record";
		GuestRange record_object {};
		if (!m_texture_cache.RecordNativePublication(address, size, !scope, write_failed, &record_cause, &record_object)) return fail(record_cause, record_object);
		if (write_failed) {
			// Also waits for the priority operations of the tick: the deferred backing writes ran.
			WaitGuestScopeTick(m_command_scheduler.CurrentTick(), "native_biased_publish");
			m_command_scheduler.PopPendingOperations();
			// The bytes of a failed write stay GPU-only: the images keep their GPU-modified mark.
			if (write_failed->load(std::memory_order_relaxed)) {
				PerfStats::Add(PerfStats::Counter::NativeRefuseWriteFailed, 1);
				return fail("prepare.native_yield.write_failed");
			}
			published = true;
		}
		m_texture_cache.FinishNativePublication(address, size);
		if (published) PerfStats::Add(gate, 1);
		return true;
	}();
	// Same order as the publish gates: NativeRefuseFault.. mirrors NativePublishFault..
	if (!ok) PerfStats::Add(PerfStats::Counter(uint32_t(PerfStats::Counter::NativeRefuseFault) + uint32_t(gate) - uint32_t(PerfStats::Counter::NativePublishFault)), 1);
	return ok;
}

bool RenderContext::YieldNativeBiased(uint64_t address, uint64_t size, PerfStats::Counter gate, bool drop) {
	// A native output partly inside a DirectCpu range is published whole. With drop, the caches then retire what the scope
	// purge would retire, earlier: the admission meets no resident object outside its aliases. The range grows to its
	// tracker pages, like the admission's image check (FindImagesInPages).
	if (!GuestRange {address, size}.Valid()) return false;
	const uint64_t end = address + size;
	address -= address % TRACKER_PAGE_SIZE;
	size = end - address + (TRACKER_PAGE_SIZE - end % TRACKER_PAGE_SIZE) % TRACKER_PAGE_SIZE;
	const auto buffers = m_buffer_cache.BufferRanges(address, size);
	// The images both publications below download whole: past these pages, they must not replace newer bytes (before any write).
	std::vector<GuestRange> selected {{address, size}};
	selected.insert(selected.end(), buffers.begin(), buffers.end());
	// Always empty: the stencil planes of a depth image are not published here.
	std::vector<GuestRange> planes;
	selected.insert(selected.end(), planes.begin(), planes.end());
	for (const auto& range: selected)
		if (NativeSelectionRefusal(range, {address, size}, gate) != nullptr) return false;
	for (const auto& buffer: buffers)
		if (!PublishNativeBiased(buffer.address, buffer.size, gate, true)) return false;
	for (const auto& plane: planes)
		if (!PublishNativeBiased(plane.address, plane.size, gate, false)) return false;
	if (!PublishNativeBiased(address, size, gate, false)) return false;
	if (drop) {
		m_buffer_cache.RetireGuestDrawBacking(address, size);
		m_texture_cache.UnmapMemory(address, size);
	}
	return true;
}

bool RenderContext::NativeYieldTransient(const char* cause) noexcept {
	if (!cause) return false;
	const std::string_view site(cause);
	// write_failed is not transient: the image has no host backing to write.
	return site == "prepare.native_yield.locked" || site == "prepare.native_yield.record_locked" || site == "prepare.native_yield.retained";
}

LibKernel::Memory::DirectCpuStatus RenderContext::NativeYieldRefusal(uint64_t address, uint64_t size, std::optional<bool> last_resort_drop, const char* cause,
                                                                         GuestRange object) {
	using LibKernel::Memory::DirectCpuStatus;
	if (!cause) {
		cause = m_native_yield_cause;
		object = m_native_yield_object;
	}
	// A transient step suspends the consumer within the request's suspension budget. Past it, or for a permanent step, the
	// single take-back point (last_resort_drop set) tries its last resort before the refusal. A failed write stays a refusal:
	// its bytes are GPU-only and no publication can bring them back.
	const bool transient = NativeYieldTransient(cause) && NoteResidentSuspensionGuest();
	if (transient) PerfStats::Add(PerfStats::Counter::ResidentYieldRetries, 1);
	if (!transient && last_resort_drop && std::string_view(cause) != "prepare.native_yield.write_failed" &&
	    NativeLastResort(address, size, *last_resort_drop, cause))
		return DirectCpuStatus::Ready;
	return LibKernel::Memory::GpuCodeRefuse(cause, "address,size,object_address,object_size", {address, size, object.address, object.size}, nullptr, nullptr,
	                                           transient ? DirectCpuStatus::RetryAuthority : DirectCpuStatus::CoherenceUnavailable);
}

bool RenderContext::RetainedGuestImagesPublishable() {
	// The conditions RecordRetainedGuestImage and CompleteRetainedGuestImage exit on, checked first: no scope, no readback in
	// flight, one image per view, a downloadable image, a free writer slot per paired view.
	const auto resident = std::atomic_load(&m_retained_guest_images);
	if (!resident || GuestComputeOwner() || m_retained_guest_readback_tick || !GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation()) return false;
	if (resident->paired &&
	    size_t(std::ranges::count_if(m_published_guest_image_writers, [](const auto& writer) { return writer.expired(); })) < resident->count)
		return false;
	std::unique_lock lock(m_texture_cache.m_lock, std::try_to_lock);
	return lock.owns_lock() && std::ranges::all_of(resident->Views(), [&](const auto& view) {
		const auto ids = m_texture_cache.FindImagesInRegion(view.range.address, view.range.size);
		if (ids.size() != 1 || ids.front() != view.image) return false;
		auto& image = m_texture_cache.m_slot_images[view.image];
		return image.info.data == view.range && !image.depth_id && m_texture_cache.CanDownload(image, false) && image.SafeToDownload() &&
		       IsMapped(view.range.address, view.range.size);
	});
}

bool RenderContext::LastResortDrain(bool patient) {
	// Outside any scope, capture window or CP back thread, and with the texture lock free (the priority
	// operations take it), the GPU drains: the current tick is submitted and retired and its priority operations run. A
	// retained writer is then published as a host command does (PublishRetainedForTakeBack), when its exits cannot fire.
	if (GuestComputeOwner() || CpPipeline::IsBackThread() || !GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() ||
	    m_command_scheduler.GpuCodePreparing())
		return false;
	{
		// Patient: 100 ms; otherwise a single try (this thread may hold the lock).
		std::unique_lock lock(m_texture_cache.m_lock, std::defer_lock);
		const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(patient ? 100 : 0);
		while (!lock.try_lock())
			if (std::chrono::steady_clock::now() >= until) return false;
	}
	// As the fault service and ProcessCommands: the CP pipeline records before the submit.
	CpPipeline::Drain();
	WaitGuestScopeTick(m_command_scheduler.CurrentTick(), "native_last_resort");
	m_command_scheduler.PopPendingOperations();
	if (HasRetainedGuestImages() && RetainedGuestImagesPublishable()) (void)GuestGpu::PublishRetainedForTakeBack();
	return true;
}

bool RenderContext::NativeLastResort(uint64_t address, uint64_t size, bool drop, const char* cause) {
	using C = PerfStats::Counter;
	// After the drain, the same take-back runs once more with patient locks (100 ms each, bounded).
	// A write-back or a retained view past the pages no longer counts as newer once drained. What still refuses (a registered
	// buffer past the pages, unordered, undownloadable, buffer_inexact...) has no safe publication: the caller refuses.
	if (!LastResortDrain(true)) {
		PerfStats::Add(C::ResidentLastResortSkipped, 1);
		return false;
	}
	bool locked = false;
	for (const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(100); !(locked = m_mutex.TryLock());)
		if (std::chrono::steady_clock::now() >= until) break;
	bool published = false;
	const char* last = "prepare.native_yield.locked";
	GuestRange object {address, size};
	if (locked) {
		TextureCache::PatientLocks(true);
		published = YieldNativeBiased(address, size, C::NativePublishSpan, drop);
		TextureCache::PatientLocks(false);
		last = m_native_yield_cause ? m_native_yield_cause : "none";
		object = m_native_yield_object;
		m_mutex.Unlock();
	}
	PerfStats::Add(!published                                       ? C::ResidentLastResortFailed
	               : std::string_view(cause) == "prepare.native_yield.overflow" ? C::ResidentLastResortOverflow
	               : NativeYieldTransient(cause)                  ? C::ResidentLastResortContention
	                                                                 : C::ResidentLastResortOther,
	               1);
	if (!published) {
		static std::atomic<uint32_t> logged {0};
		if (logged.fetch_add(1, std::memory_order_relaxed) < 16)
			std::fprintf(stderr, "NATIVE_LAST_RESORT_REFUSED first=%s last=%s range=%llx+%llx object=%llx+%llx\n", cause, last, static_cast<unsigned long long>(address),
			             static_cast<unsigned long long>(size), static_cast<unsigned long long>(object.address), static_cast<unsigned long long>(object.size));
	}
	return published;
}

bool RenderContext::RetireCleanBuffersPast(uint64_t address, uint64_t size) {
	if (!GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || CpPipeline::IsBackThread() || GuestComputeOwner() ||
	    !GuestRange {address, size}.Valid()) return false;
	CpPipeline::Drain();
	static std::atomic<uint32_t> traced {0};
	bool left = false;
	// A GPU-only image crossing these pages is later downloaded whole; past them, the buffer is the witness that the guard
	// (NativeImageAuthority) reads for newer backing bytes. Such a buffer stays: the yield then refuses over it.
	const auto images = m_texture_cache.GpuModifiedImageRanges(address, size);
	for (const auto& buffer: m_buffer_cache.BufferRanges(address, size)) {
		if (buffer.address >= address && buffer.End() <= address + size) continue;
		const bool witness = !images || std::ranges::any_of(*images, [&](const GuestRange& image) {
			const uint64_t begin = std::max(image.address, buffer.address), end = std::min(image.End(), buffer.End());
			return begin < end && (begin < address || end > address + size);
		});
		const bool clean = !witness && [&] {
			LibKernel::Memory::GpuCodeRefusal ignored {};
			const LibKernel::Memory::GpuCodeRefusalScope scope(ignored);
			return !m_buffer_cache.HasGpuDirtyBytes(buffer.address, buffer.size) && !m_buffer_cache.IsRegionGpuModified(buffer.address, buffer.size) &&
			       m_texture_cache.WriteBackTick(buffer.address, buffer.size) == 0 &&
			       m_buffer_cache.TryGpuCodeClean(buffer.address, buffer.size, /*clean_registered=*/true) == LibKernel::Memory::DirectCpuStatus::Ready;
		}();
		if (traced.fetch_add(1, std::memory_order_relaxed) < 32)
			std::fprintf(stderr, "NATIVE_FOOTPRINT_BUFFER range=%llx+%llx buffer=%llx+%llx clean=%u witness=%u\n", (unsigned long long)address, (unsigned long long)size,
			             (unsigned long long)buffer.address, (unsigned long long)buffer.size, unsigned(clean), unsigned(witness));
		if (clean) m_buffer_cache.RetireGuestDrawBacking(buffer.address, buffer.size);
		left |= !clean;
	}
	return !left;
}

const char* RenderContext::NativeSelectionRefusal(GuestRange range, GuestRange kept, PerfStats::Counter gate) {
	// `kept` grows to its tracker pages, as the fault service and Yield already pass it.
	const uint64_t kept_end = kept.End() + (TRACKER_PAGE_SIZE - kept.End() % TRACKER_PAGE_SIZE) % TRACKER_PAGE_SIZE;
	kept.address -= kept.address % TRACKER_PAGE_SIZE;
	kept.size = kept_end - kept.address;
	const auto images = m_texture_cache.GpuModifiedImageRanges(range.address, range.size);
	const auto offending = images ? std::ranges::find_if(*images, [&](const GuestRange& image) { return !NativeImageAuthority(image, kept); }) : std::vector<GuestRange>::const_iterator {};
	const bool overflow = images && offending != images->cend();
	if (images && !overflow) return nullptr;
	if (overflow) PerfStats::Add(PerfStats::Counter::NativeRefuseOverflow, 1);
	PerfStats::Add(PerfStats::Counter(uint32_t(PerfStats::Counter::NativeRefuseFault) + uint32_t(gate) - uint32_t(PerfStats::Counter::NativePublishFault)), 1);
	return overflow ? "overflow" : "locked";
}

bool RenderContext::NativeImageAuthority(GuestRange image, GuestRange kept) {
	const auto retained = std::atomic_load(&m_retained_guest_images);
	// A retained view spans exactly its image (RetainGuestComputeImages): the image's own view holds no newer bytes.
	const auto newer    = [&](uint64_t begin, uint64_t end) {
		return begin < end && (m_buffer_cache.IsRegionRegistered(begin, end - begin) || m_texture_cache.WriteBackTick(begin, end - begin) != 0 ||
		                       (retained && std::ranges::any_of(retained->Views(), [&](const auto& view) { return view.range != image && begin < view.range.End() && view.range.address < end; })));
	};
	// An empty `kept` leaves the whole image to check.
	const uint64_t begin = std::clamp(kept.address, image.address, image.End()), end = std::clamp(kept.End(), begin, image.End());
	return !newer(image.address, begin) && !newer(end, image.End());
}

bool RenderContext::HandleFault(PageFaultAccess access, uint64_t fault_vaddr) noexcept {
	// The host reports the faulting byte, not the instruction's access width. Both caches
	// resolve its page; guessing a width can cross the end of a valid guest mapping.
	// Only reads and writes are tracking faults: an execute or unknown access is not resolved here
	// (it would otherwise publish GPU bytes as a read and report the fault handled).
	constexpr uint64_t fault_size = 1;
 if(const auto owner=GuestComputeOwner();owner && (access==PageFaultAccess::Read || access==PageFaultAccess::Write)) {
  bool held=false;for(const auto& lease:owner->Leases()) for(const auto& alias:lease.Aliases()) held|=fault_vaddr>=alias.address && fault_vaddr-alias.address<alias.size;
  if(held) { const auto page=fault_vaddr-fault_vaddr%TRACKER_PAGE_SIZE;const auto mode=owner->CpuProtection(page,TRACKER_PAGE_SIZE);if(!mode || !(static_cast<uint32_t>(*mode)&(access==PageFaultAccess::Read ? 1u : 2u)) || GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation()) return false;m_gpu->SendCommandSync([]{},LibKernel::Memory::CommandOriginGuest::ReadMemory);return true; }
 }
	// KYTY_CP_PIPELINE: a GPU-thread fault resolves through the caches the back thread uses.
	CpPipeline::NoteFrontFault(fault_vaddr);
	CpPipeline::Drain();
	if ((access != PageFaultAccess::Read && access != PageFaultAccess::Write) || !IsMapped(fault_vaddr, fault_size)) {
		return false;
	}
	// The access retries once the image write-backs over its page land.
	if (WaitWriteBacks(fault_vaddr, fault_size)) {
		return true;
	}
	if (access == PageFaultAccess::Write) {
		m_buffer_cache.InvalidateFaultMemory(fault_vaddr);
		m_texture_cache.InvalidateMemory(fault_vaddr, fault_size, RefreshProf::CpuFault);
		m_image_heap.InvalidateMemory(fault_vaddr, fault_size);
	} else {
		m_buffer_cache.ReadFaultMemory(fault_vaddr);
	}
	return true;
}

bool RenderContext::WaitWriteBacks(uint64_t vaddr, uint64_t size) {
	const auto tick = m_texture_cache.WriteBackTick(vaddr, size);
	if (tick == 0) {
		return false;
	}
	// The GPU thread can fault inside a draw, so it submits without running deferred operations.
	if (GuestGpu::IsGpuThread()) {
		m_command_scheduler.Wait(tick);
	} else if (tick == m_command_scheduler.CurrentTick()) {
		GetGpu().SendCommandSync([this, tick] { m_command_scheduler.Wait(tick); });
	}
	m_command_scheduler.WaitPriorityOperations(tick);
	return true;
}

bool RenderContext::InvalidateMemory(uint64_t vaddr, uint64_t size) {
	// Host I/O into the range, even one running past its mapping, would fail on its inaccessible
	// pages, and a later write-back would overwrite it.
	(void)WaitWriteBacks(vaddr, size);
	if (!IsMapped(vaddr, size)) {
		return false;
	}
	return InvalidateMappedMemory(vaddr,size,std::chrono::steady_clock::time_point::max());
}

bool RenderContext::InvalidateMappedMemory(uint64_t vaddr, uint64_t size, std::chrono::steady_clock::time_point deadline) {
	const auto expired=[deadline] {
		return deadline!=std::chrono::steady_clock::time_point::max() && std::chrono::steady_clock::now()>=deadline;
	};
	if (expired()) return false;
	m_buffer_cache.InvalidateMemory(vaddr, size);
	if (expired()) return false;
	m_texture_cache.InvalidateMemory(vaddr, size);
	if (expired()) return false;
	m_image_heap.InvalidateMemory(vaddr, size);
	return !expired();
}

bool RenderContext::InvalidateMemoryUntil(uint64_t vaddr, uint64_t size, std::chrono::steady_clock::time_point deadline) {
	std::unique_lock guard(m_guard_cp_mutex, std::try_to_lock);
	if (!guard.owns_lock() || !m_guard_cp_open) return false;
	// Only renderer maintenance is queued. The guest store stays on the caller after completion.
	return m_gpu->TrySendCommandSyncUntil([this,vaddr,size,deadline] {
		const auto tick = m_texture_cache.WriteBackTick(vaddr,size);
		if (std::chrono::steady_clock::now()>=deadline) return false;
		if (tick != 0) {
			if (tick == m_command_scheduler.CurrentTick()) m_command_scheduler.Flush();
			if (!m_command_scheduler.GetMasterSemaphore().WaitUntil(tick,deadline) ||
			    !m_command_scheduler.WaitPriorityOperationsUntil(tick,deadline)) return false;
		}
		return !IsMapped(vaddr,size) || InvalidateMappedMemory(vaddr,size,deadline);
	},deadline);
}

RenderContext::CompletedWrite RenderContext::WriteCompletedLabel(uint64_t vaddr, const void* data,
                                                                uint64_t size) {
	// The store comes first: a cache upload racing with it either copies the new bytes or is
	// redone, because the invalidation below marks them CPU-modified after the store.
	if (!Libs::LibKernel::Memory::TryWriteBacking(vaddr, data, size)) {
		return CompletedWrite::NotBacking;
	}
	if (!IsMapped(vaddr, size)) {
		return CompletedWrite::Done;
	}
	if (!m_buffer_cache.InvalidateCompletedWrite(vaddr, size)) {
		return CompletedWrite::GpuOwned;
	}
	m_texture_cache.InvalidateMemory(vaddr, size, RefreshProf::Label);
	m_image_heap.InvalidateMemory(vaddr, size);
	return CompletedWrite::Done;
}

void RenderContext::TrySendGpuCommand(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin) {
	if (m_gpu != nullptr && !m_gpu->IsStopping()) {
		m_gpu->SendCommand(std::move(command),origin);
	}
}

bool RenderContext::WakeGuestMemoryWait(bool try_only, uint64_t release_ticket) noexcept {
	std::unique_lock guard(m_guard_cp_mutex, std::try_to_lock);
	if (!guard.owns_lock() || !m_guard_cp_open) return false;
	if (try_only) return m_gpu->TryWake(release_ticket);
	m_gpu->Wake();
	return true;
}

bool RenderContext::IsMapped(uint64_t vaddr, uint64_t size) const noexcept {
	if (!GuestRange {vaddr, size}.Valid()) {
		return false;
	}
	std::shared_lock lock(m_mapped_ranges_mutex);
	return m_mapped_ranges.Contains(vaddr, size);
}

bool RenderContext::IsAnyMapped(uint64_t vaddr, uint64_t size) const noexcept {
	if (!GuestRange {vaddr, size}.Valid()) {
		return false;
	}
	std::shared_lock lock(m_mapped_ranges_mutex);
	return m_mapped_ranges.Intersects(vaddr, size);
}

bool RenderContext::DescribeNearestMapping(uint64_t vaddr, uint64_t* begin,
                                            uint64_t* end) const noexcept {
	std::shared_lock lock(m_mapped_ranges_mutex);
	return m_mapped_ranges.Nearest(vaddr, begin, end);
}

namespace {

struct UnmapStats {
	std::array<std::atomic<uint64_t>, static_cast<size_t>(UnmapWait::Reason::Count)> reasons {};
	std::atomic<uint64_t> calls {0}, full {0}, wait_ns {0};
	// Scoped waits: nothing used the range in flight, waited for a submitted tick, submitted first.
	std::atomic<uint64_t> idle {0}, waited {0}, submitted {0};
	// =2: checked unmaps, and the ones the full finish still changed (bytes, GPU-written state, a
	// later write tick still running, a priority operation on the range).
	std::atomic<uint64_t> verified {0}, miss_bytes {0}, miss_state {0}, miss_write {0}, miss_priority {0};
	// KernelBatchMap2 passes, their ranges and the entry unmaps they replaced.
	std::atomic<uint64_t> batches {0}, batch_ranges {0}, batch_skipped {0};
};
UnmapStats g_unmap_stats;

} // namespace

bool RenderContext::WaitUnmapRange(uint64_t vaddr, uint64_t size) {
	auto& st = g_unmap_stats;
	// A draw the CP pipeline's back thread is still recording may bind the range.
	CpPipeline::Drain();
	// Stream copies the recorder makes later read guest bytes without a use tick; the command loop
	// drains them before each command, but an unmap run inline on the GPU thread does not.
	RecorderHostCopy::DrainPending();
	UnmapWait::State state;
	state.texture      = m_texture_cache.IsRegionRegistered(vaddr, size);
	state.image_heap   = m_image_heap.HasMemory(vaddr, size);
	state.gpu_modified = m_buffer_cache.UnmapNeedsFinish(vaddr, size);
	state.import       = m_buffer_cache.ImportActive();
	state.priority     = m_command_scheduler.HasPendingPriorityOperations(vaddr, size);
	state.current_tick = m_command_scheduler.CurrentTick();
	state.use_tick     = std::max(m_buffer_cache.LatestUseTick(vaddr, size),
	                              m_any_range_tick.load(std::memory_order_relaxed));
	const auto decision = UnmapWait::Decide(state);
	st.reasons[static_cast<size_t>(decision.reason)].fetch_add(1, std::memory_order_relaxed);
	if (decision.reason != UnmapWait::Reason::Scoped) {
		return false;
	}
	if (decision.wait_tick == 0 || m_command_scheduler.IsFree(decision.wait_tick)) {
		st.idle.fetch_add(1, std::memory_order_relaxed);
	} else {
		(decision.wait_tick == state.current_tick ? st.submitted : st.waited).fetch_add(1, std::memory_order_relaxed);
		// The tick being recorded is submitted first.
		m_command_scheduler.Wait(decision.wait_tick);
	}
	// Publications queued by that submission (eager readbacks of its writes) land before the unmap.
	if (m_command_scheduler.HasPendingPriorityOperations(vaddr, size)) {
		m_command_scheduler.WaitPriorityOperations(m_command_scheduler.CurrentTick() - 1);
	}
	// Completed deferred operations run as after a finish (fault scans register buffers they found).
	m_command_scheduler.PopPendingOperations();
	if (UnmapWait::Mode() != 2) {
		return true;
	}
	// Verify: what the full finish still changes on the range was missed by the scoped wait.
	st.verified.fetch_add(1, std::memory_order_relaxed);
	static thread_local std::vector<uint8_t> before;
	static thread_local std::vector<uint8_t> after;
	const auto bytes = std::min<uint64_t>(size, 1u << 20);
	before.resize(bytes);
	after.resize(bytes);
	const bool read           = Libs::LibKernel::Memory::TryReadBacking(vaddr, before.data(), bytes);
	const bool gpu_modified   = m_buffer_cache.UnmapNeedsFinish(vaddr, size);
	const auto write_tick     = m_buffer_cache.UnmapVerifyWriteTick(vaddr, size);
	const bool write_running  = write_tick != 0 && write_tick != UINT64_MAX && !m_command_scheduler.IsFree(write_tick);
	const bool priority       = m_command_scheduler.HasPendingPriorityOperations(vaddr, size);
	const auto tick           = m_command_scheduler.CurrentTick();
	m_command_scheduler.Finish();
	m_command_scheduler.WaitPriorityOperations(tick);
	if (read && Libs::LibKernel::Memory::TryReadBacking(vaddr, after.data(), bytes) && before != after) {
		st.miss_bytes.fetch_add(1, std::memory_order_relaxed);
	}
	if (gpu_modified || m_buffer_cache.UnmapNeedsFinish(vaddr, size)) {
		st.miss_state.fetch_add(1, std::memory_order_relaxed);
	}
	if (write_running) {
		st.miss_write.fetch_add(1, std::memory_order_relaxed);
	}
	if (priority) {
		st.miss_priority.fetch_add(1, std::memory_order_relaxed);
	}
	return true;
}

void RenderContext::NoteUnmapBatch(uint64_t ranges, uint64_t skipped) {
	auto& st = g_unmap_stats;
	st.batches.fetch_add(1, std::memory_order_relaxed);
	st.batch_ranges.fetch_add(ranges, std::memory_order_relaxed);
	st.batch_skipped.fetch_add(skipped, std::memory_order_relaxed);
}

void RenderContext::ReportUnmapWait(double seconds, uint64_t frames) {
	auto&      st   = g_unmap_stats;
	const auto take = [](std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed); };
	const auto calls = take(st.calls);
	if (calls == 0 || seconds <= 0.0) {
		return;
	}
	std::array<uint64_t, static_cast<size_t>(UnmapWait::Reason::Count)> r {};
	for (size_t i = 0; i < r.size(); i++) {
		r[i] = take(st.reasons[i]);
	}
	using R          = UnmapWait::Reason;
	const auto at    = [&](R reason) { return r[static_cast<size_t>(reason)]; };
	const auto wait  = static_cast<double>(take(st.wait_ns)) / 1e6;
	std::printf("PERF unmapwait %.1fs: mode=%d frames=%" PRIu64 " calls=%" PRIu64 " wait=%.2fms(%.3fms/frame) full=%" PRIu64
	            " scoped=%" PRIu64 "(idle=%" PRIu64 " waited=%" PRIu64 " submitted=%" PRIu64 ") fallback texture=%" PRIu64
	            " heap=%" PRIu64 " import=%" PRIu64 " gpu=%" PRIu64 " priority=%" PRIu64 " untracked=%" PRIu64
	            " verify checked=%" PRIu64 " miss bytes=%" PRIu64 " state=%" PRIu64 " write=%" PRIu64 " priority=%" PRIu64
	            " batch passes=%" PRIu64 " ranges=%" PRIu64 " skipped=%" PRIu64 "\n",
	            seconds, UnmapWait::Mode(), frames, calls, wait, frames != 0 ? wait / static_cast<double>(frames) : 0.0,
	            take(st.full), at(R::Scoped), take(st.idle), take(st.waited), take(st.submitted), at(R::Texture),
	            at(R::ImageHeap), at(R::Import), at(R::GpuModified), at(R::Priority), at(R::Untracked), take(st.verified),
	            take(st.miss_bytes), take(st.miss_state), take(st.miss_write), take(st.miss_priority), take(st.batches),
	            take(st.batch_ranges), take(st.batch_skipped));
}

void RenderContext::MapMemory(uint64_t vaddr, uint64_t size) {
	std::lock_guard lock(m_mapped_ranges_mutex);
	m_mapped_ranges.Add(vaddr, size);
	m_buffer_cache.QueueBdaSync(vaddr, size);
}

bool RenderContext::MappedRangesDisjoint(uint64_t vaddr, uint64_t size) const noexcept {
	std::shared_lock lock(m_mapped_ranges_mutex, std::try_to_lock);
	return lock.owns_lock() && !m_mapped_ranges.Intersects(vaddr, size);
}

// Guest memory is published by its owner in the FEX build.
static constexpr bool SAVE_IMAGES_AT_UNMAP = !Common::GuestMemory::FexBuild;

void RenderContext::FinishPriorityOperations() {
	const auto tick = m_command_scheduler.CurrentTick();
	m_command_scheduler.Finish();
	m_command_scheduler.WaitPriorityOperations(tick);
}

void RenderContext::UnmapRangeOnGpuThread(uint64_t vaddr, uint64_t size) {
	// KYTY_REPROTECT_BATCH: batched protections and copies may cover this range; they read and
	// protect the old mapping, so they are applied before the range goes away. Guest commands
	// already flush first; this also covers a command run inline on a GPU thread.
	m_buffer_cache.FlushBatchedUploads();
	auto& st = g_unmap_stats;
	st.calls.fetch_add(1, std::memory_order_relaxed);
	// Check cache ownership on the GPU thread. Guest-memory callbacks can still
	// access a range with no cached data, so they must finish before it is unmapped.
	if (m_command_scheduler.Active() &&
	    (m_buffer_cache.IsRegionRegistered(vaddr, size) || m_texture_cache.IsRegionRegistered(vaddr, size) ||
	     m_command_scheduler.HasPendingPriorityOperations())) {
		const auto start = std::chrono::steady_clock::now();
		if (UnmapWait::Mode() == 0 || !WaitUnmapRange(vaddr, size)) {
			st.full.fetch_add(1, std::memory_order_relaxed);
			FinishPriorityOperations();
		}
		st.wait_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		                                               std::chrono::steady_clock::now() - start)
		                                               .count()),
		                     std::memory_order_relaxed);
	}
	m_buffer_cache.InvalidateMemory(vaddr, size);
	// KYTY_MEM_IMPORT: imported buffers name physical pages the guest may map elsewhere now.
	m_buffer_cache.DropImported(vaddr, size);
	if (m_texture_cache.UnmapMemory(vaddr, size, false, SAVE_IMAGES_AT_UNMAP)) {
		FinishPriorityOperations();
	}
	m_image_heap.UnmapMemory(vaddr, size);
	std::lock_guard lock(m_mapped_ranges_mutex);
	m_mapped_ranges.Subtract(vaddr, size);
}

void RenderContext::UnmapMemory(uint64_t vaddr,uint64_t size,LibKernel::Memory::CommandOriginGuest origin) {
	if (CommandScheduler::InDeferredOperation()) {
		EXIT("unsupported memory unmap from an asynchronous GPU completion, "
		     "addr=0x%016" PRIx64 " size=0x%016" PRIx64 "\n",
		     vaddr, size);
	}
	const auto unmap = [this, vaddr, size, origin] {
		const auto deadline=LibKernel::Memory::IsRuntimeUnmap(origin) ? GuestGpu::RuntimeUnmapDeadline() : std::chrono::steady_clock::time_point::max();
		const bool inline_runtime=deadline!=std::chrono::steady_clock::time_point::max();
		const auto retire_inline=[&] {
			const auto tick=m_command_scheduler.CurrentTick();
			if (!m_command_scheduler.Active() || std::chrono::steady_clock::now()>=deadline) EXIT("GUEST_RUNTIME_UNMAP_REFUSED phase=retirement\n");
			WaitGuestScopeTick(tick,"runtime_unmap",deadline);
			m_command_scheduler.WaitRetired(tick);
			if (!m_buffer_cache.WaitReadbacksUntil(deadline)) EXIT("GUEST_RUNTIME_UNMAP_REFUSED phase=readback\n");
			m_command_scheduler.PopPendingOperations();
			if (std::chrono::steady_clock::now()>=deadline) EXIT("GUEST_RUNTIME_UNMAP_REFUSED phase=retirement\n");
		};
		// KYTY_REPROTECT_BATCH: batched protections and copies may cover this range; they read and
		// protect the old mapping, so they are applied before the range goes away. Guest commands
		// already flush first; this also covers a command run inline on a GPU thread.
		m_buffer_cache.FlushBatchedUploads();
		auto& st = g_unmap_stats;
		st.calls.fetch_add(1, std::memory_order_relaxed);
		// Check cache ownership on the GPU thread. Guest-memory callbacks can still
		// access a range with no cached data, so they must finish before it is unmapped.
		if (m_command_scheduler.Active() &&
		    (m_buffer_cache.IsRegionRegistered(vaddr, size) ||
		     m_texture_cache.IsRegionRegistered(vaddr, size) ||
		     m_command_scheduler.HasPendingPriorityOperations())) {
			if (inline_runtime) retire_inline();
			else {
				const auto start = std::chrono::steady_clock::now();
				if (UnmapWait::Mode() == 0 || !WaitUnmapRange(vaddr, size)) {
					st.full.fetch_add(1, std::memory_order_relaxed);
					FinishPriorityOperations();
				}
				st.wait_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				                                               std::chrono::steady_clock::now() - start)
				                                               .count()),
				                     std::memory_order_relaxed);
			}
		}
		if (inline_runtime && m_buffer_cache.IsRegionGpuModified(vaddr,size)) EXIT("GUEST_RUNTIME_UNMAP_REFUSED phase=dirty\n");
		m_buffer_cache.InvalidateMemory(vaddr, size);
		// KYTY_MEM_IMPORT: imported buffers name physical pages the guest may map elsewhere now.
		m_buffer_cache.DropImported(vaddr, size);
		if (m_texture_cache.UnmapMemory(vaddr, size, false, SAVE_IMAGES_AT_UNMAP)) {
			FinishPriorityOperations();
		}
		m_image_heap.UnmapMemory(vaddr, size);
		{
			std::lock_guard lock(m_mapped_ranges_mutex);
			m_mapped_ranges.Subtract(vaddr, size);
		}
		if (inline_runtime && !m_command_scheduler.NoPrivateCallbacksGuest()) retire_inline();
		if (inline_runtime && std::chrono::steady_clock::now()>=deadline) EXIT("GUEST_RUNTIME_UNMAP_REFUSED phase=retirement\n");
	};
	// Shutdown still owns the GPU while queued rendering drains, but its command lane no
	// longer accepts external work. Use the guest GPU's state for the teardown route.
	if (m_gpu == nullptr || m_gpu->IsStopping()) {
		unmap();
		return;
	}
	m_gpu->SendCommandSync(unmap,origin);
}

void RenderContext::UnmapMemoryBatch(std::span<const std::pair<uint64_t, uint64_t>> ranges) {
	if (ranges.empty()) {
		return;
	}
	if (CommandScheduler::InDeferredOperation()) {
		EXIT("unsupported memory unmap from an asynchronous GPU completion, "
		     "addr=0x%016" PRIx64 " size=0x%016" PRIx64 " ranges=%zu\n",
		     ranges.front().first, ranges.front().second, ranges.size());
	}
	const auto unmap = [this, ranges] {
		for (const auto& [vaddr, size]: ranges) {
			UnmapRangeOnGpuThread(vaddr, size);
		}
	};
	// Shutdown still owns the GPU while queued rendering drains, but its command lane no
	// longer accepts external work. Use the guest GPU's state for the teardown route.
	if (m_gpu == nullptr || m_gpu->IsStopping()) {
		unmap();
		return;
	}
	m_gpu->SendCommandSync(unmap);
}

void RenderContext::PrepareBda() {
	// Biased DMA runs only under the probe, which uploads nothing and collects its faults at the dispatch.
	if (Common::GuestMemory::base != 0) EXIT("GUEST_DMA_PROBE_REFUSED phase=prepare_bda\n");
	BufferCache::UploadBatch upload_batch(m_buffer_cache);
	[[maybe_unused]] static const bool logged = [] {
		Log::WriteToConsoleAndLog("GPU: using buffer device address (BDA) shader memory access.\n");
		return true;
	}();
	m_fault_process_pending = true;
	// A BDA shader can reach any mapped range, with or without a pending sync.
	m_any_range_tick.store(m_command_scheduler.CurrentTick(), std::memory_order_relaxed);
	// Most draws find nothing queued: skip the mapped-ranges lock for them.
	if (!m_buffer_cache.HasPendingBdaSync()) {
		return;
	}
	std::shared_lock lock(m_mapped_ranges_mutex);
	m_buffer_cache.SynchronizeBda(m_mapped_ranges);
}

void RenderContext::RunGarbageCollector() {
	m_pipeline_cache.NextFrame();
	if (m_fault_process_pending) {
		m_fault_process_pending = false;
		m_buffer_cache.ProcessFaultBuffer();
		// The scan's completion registers buffers over the faulted ranges.
		m_any_range_tick.store(m_command_scheduler.CurrentTick(), std::memory_order_relaxed);
	}
	m_image_heap.RunGarbageCollector();
	m_texture_cache.ProcessDownloadImages();
	m_texture_cache.RunGarbageCollector();
	m_buffer_cache.RunGarbageCollector();
	if (m_ray_tracing) {
		m_ray_tracing->RunGarbageCollector();
	}
}

void RenderContext::AddInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id) {
	Common::LockGuard lock(m_interrupt_mutex);

	auto it = std::find_if(
	    m_interrupt_eqs.begin(), m_interrupt_eqs.end(),
	    [eq, event_id](const auto& entry) { return entry.eq == eq && entry.event_id == event_id; });
	if (it != m_interrupt_eqs.end()) {
		return;
	}

	m_interrupt_eqs.push_back({eq, event_id});
}

void RenderContext::DeleteInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id) {
	Common::LockGuard lock(m_interrupt_mutex);

	auto it = std::find_if(
	    m_interrupt_eqs.begin(), m_interrupt_eqs.end(),
	    [eq, event_id](const auto& entry) { return entry.eq == eq && entry.event_id == event_id; });
	if (it == m_interrupt_eqs.end()) {
		return;
	}

	m_interrupt_eqs.erase(it);
}

void RenderContext::TriggerInterrupt(int event_id, uint32_t context_id) {
	std::vector<InterruptEqRegistration> registrations;
	{
		Common::LockGuard lock(m_interrupt_mutex);
		for (const auto& registration: m_interrupt_eqs) {
			if (registration.event_id == event_id) {
				registrations.push_back(registration);
			}
		}
	}

	const auto ident = static_cast<uintptr_t>(event_id);
	auto*      data  = reinterpret_cast<void*>((static_cast<uintptr_t>(context_id) << 16u) | ident);
	for (const auto& registration: registrations) {
		const auto result = LibKernel::EventQueue::KernelTriggerEvent(
		    registration.eq, ident, LibKernel::EventQueue::KERNEL_EVFILT_GRAPHICS, data);
		if (result == LibKernel::KERNEL_ERROR_EBADF || result == LibKernel::KERNEL_ERROR_ENOENT) {
			DeleteInterruptEq(registration.eq, registration.event_id);
			continue;
		}
		EXIT_NOT_IMPLEMENTED(result != OK);
	}
}

#include "graphics/host_gpu/renderer/guestMemoryAccess.inc.h"
#include "graphics/host_gpu/renderer/guestComputeFill.inc.h"

} // namespace Libs::Graphics
