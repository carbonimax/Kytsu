void RenderContext::DescribeRange(uint64_t address,uint64_t size,bool* registered,bool* gpu_modified) {
	if (registered) *registered=false;
	if (gpu_modified) *gpu_modified=false;
	if (!GuestRange{address,size}.Valid()) return;
	RenderContextLock lock(m_mutex);
	if (registered) *registered=m_buffer_cache.IsRegionRegistered(address,size) || m_texture_cache.IsRegionRegistered(address,size);
	if (gpu_modified) *gpu_modified=m_buffer_cache.HasGpuDirtyBytes(address,size) || m_buffer_cache.IsRegionGpuModified(address,size) || m_texture_cache.IsRegionRegistered(address,size);
}
bool RenderContext::WithFreshProgramRange(uint64_t address,uint64_t size,const std::function<void()>& commit) {
 using S=LibKernel::Memory::DirectCpuStatus;
 if(!GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || !CpPipeline::BackIdle() || !CmdRecord::Idle() ||
    !m_command_scheduler.NoPrivateCallbacksGuest() || m_command_scheduler.GpuCodePreparing() || m_command_scheduler.GpuCodeConsumer() ||
    !GuestRange{address,size}.Valid() || RenderContextLock::HeldBySelf() || !m_mutex.TryLock()) return false;
 const auto release=[this](void*) { m_mutex.Unlock(); };
 std::unique_ptr<void,decltype(release)> context(this,release);
 {
  std::shared_lock mapped(m_mapped_ranges_mutex,std::try_to_lock);
  if(!mapped.owns_lock() || m_mapped_ranges.Intersects(address,size)) return false;
 }
 if(m_texture_cache.TryGpuCodeClean(address,size)!=S::Ready ||
    m_buffer_cache.TryGpuCodeClean(address,size)!=S::Ready) return false;
 commit();
 return true;
}
bool TryGpuCodeContextEntry(Common::Mutex& mutex) {
	if (RenderContextLock::HeldBySelf() || !mutex.TryLock()) return false;
	mutex.Unlock();
	return true;
}
LibKernel::Memory::DirectCpuStatus RenderContext::TryGpuCodeAdmission(const std::shared_ptr<LibKernel::Memory::GpuCodePreparation>& preparation) {
	using S=LibKernel::Memory::DirectCpuStatus;
	if (!m_gpu) return LibKernel::Memory::GpuCodeRefuse("renderer.gpu_absent");
	if (!GuestGpu::IsGpuThread()) return LibKernel::Memory::GpuCodeRefuse("renderer.gpu_thread","is_gpu_thread",{0});
	if (CommandScheduler::InDeferredOperation()) return LibKernel::Memory::GpuCodeRefuse("renderer.deferred","deferred",{1});
	if (RenderContextLock::HeldBySelf() || !m_mutex.TryLock()) return LibKernel::Memory::GpuCodeRefuse("admission.context_try","none",{},nullptr,nullptr,S::RetryAuthority);
	const bool pinned=PublishedGuestImageWritersPinned();
	// A retry may already own the capture reservation. Take a deferred range only with no pinned writer, preparation or
	// consumer. No range is queued in this build.
	const bool open=!pinned && !m_command_scheduler.GpuCodePreparing() && !m_command_scheduler.GpuCodeConsumer();
	const auto deferred=open ? std::exchange(m_native_capture_yield,GuestRange{}) : GuestRange{};
	if (open) m_native_capture_published=deferred;
	// A valid range would trigger a publication attempt. Containment gates the drop. The result is ignored.
	[[maybe_unused]] const bool yielded=deferred.Valid() && YieldNativeBiased(deferred.address,deferred.size,PerfStats::Counter::NativePublishSpan,
	                                                         m_native_capture_yield_drop && m_texture_cache.NativeYieldContained(deferred.address,deferred.size));
	m_mutex.Unlock();
	// A queued FEX fault keeps its writer after publication until the guest view is revalidated.
	if (pinned) return LibKernel::Memory::GpuCodeRefuse("renderer.published_writer","none",{},nullptr,nullptr,S::RetryAuthority);
	// The admission refuses pending callbacks: retire what the publication queued (a drop defers releases) first.
	if (deferred.Valid()) { WaitGuestScopeTick(m_command_scheduler.CurrentTick(),"native_capture_yield");m_command_scheduler.PopPendingOperations(); }
	return m_command_scheduler.PrepareGpuCodeCapture(preparation);
}
LibKernel::Memory::DirectCpuStatus RenderContext::TryGpuCodeClean(std::span<const LibKernel::Memory::DirectCpuAlias> aliases,bool clean_registered,bool direct_draw) {
	using S=LibKernel::Memory::DirectCpuStatus;
	if (!GuestGpu::IsGpuThread()) return LibKernel::Memory::GpuCodeRefuse("clean.gpu_thread","none",{},nullptr,nullptr,S::CoherenceUnavailable);
	if (CommandScheduler::InDeferredOperation()) return LibKernel::Memory::GpuCodeRefuse("clean.deferred","none",{},nullptr,nullptr,S::CoherenceUnavailable);
	// direct_draw rejects a reserved capture or a retained consumer and may reuse the caller's context lock. This check alone
	// does not establish that the back thread and recorder are idle or exclude writes across a copy.
	if (direct_draw ? m_command_scheduler.GpuCodePreparing() || m_command_scheduler.GpuCodeConsumer() : !m_command_scheduler.OwnsGpuCodeCapture()) return LibKernel::Memory::GpuCodeRefuse("clean.capture_not_owned","none",{},nullptr,nullptr,S::CoherenceUnavailable);
	// Bit 64: a draw body's in-place SRT reads run under the context lock this thread holds (the only RenderContextLock mutex):
	// the same cache predicates, read under it, with no TryLock. The current path still refuses a held lock.
	const bool held=RenderContextLock::HeldBySelf();
	if (held && !direct_draw) return LibKernel::Memory::GpuCodeRefuse("clean.context_held","none",{},nullptr,nullptr,S::CoherenceUnavailable);
	if (!held && !m_mutex.TryLock()) return LibKernel::Memory::GpuCodeRefuse("clean.context_try","none",{},nullptr,nullptr,S::RetryAuthority);
	const auto release=[this](void*) { m_mutex.Unlock(); };
	std::unique_ptr<void,decltype(release)> guard(held ? nullptr : this,release);
	for (const auto& alias:aliases) {
		auto status=m_texture_cache.TryGpuCodeClean(alias.address,alias.size,nullptr,clean_registered);
		if (status==S::Ready) status=m_buffer_cache.TryGpuCodeClean(alias.address,alias.size,clean_registered);
		// Only the registration is relaxed; GPU-only bytes still refuse (nothing is published here yet).
		if (status!=S::Ready && clean_registered) PerfStats::Add(PerfStats::Counter::NativeGuardRegisteredClean,1);
		if (status!=S::Ready) return status;
	}
	return S::Ready;
}
bool RenderContext::TryCpuWriteFault(uint64_t page) {
	if (!m_gpu || GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || RenderContextLock::HeldBySelf()) return false;
	if (page%TRACKER_PAGE_SIZE || !IsMapped(page,TRACKER_PAGE_SIZE)) return false;
	if (!m_mutex.TryLock()) return false;
	const auto release=[this](void*) { m_mutex.Unlock(); };
	std::unique_ptr<void,decltype(release)> guard(this,release);
	// Texture and image heap watches add page watchers: the BufferCache tracker refuses a page it does not watch alone.
	// The texture check also covers registered image data, metadata and stencil footprints without a watch.
	// A retained guest image publishes over its pages at the next command boundary (TryCpuGpuFault s1/s2): never store under it.
	if (GuestComputeOwner() || m_guest_draw_targets || HasRetainedGuestImages() || !CpPipeline::BackIdle() || m_texture_cache.WriteBackTick(page,TRACKER_PAGE_SIZE)!=0 ||
	    m_texture_cache.TryGpuCodeClean(page,TRACKER_PAGE_SIZE)!=LibKernel::Memory::DirectCpuStatus::Ready) return false;
	return m_buffer_cache.TryCpuWriteFault(page);
}
LibKernel::Memory::DirectCpuStatus RenderContext::PreparePrivateCodeCpuRead(uint64_t storage,uint64_t size) {
	using S=LibKernel::Memory::DirectCpuStatus;
	if (!m_gpu || !GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation()) return S::CoherenceUnavailable;
	if (!GuestRange{storage,size}.Valid() || storage%TRACKER_PAGE_SIZE || size%TRACKER_PAGE_SIZE) return S::InvalidRange;
	if (m_command_scheduler.HasPendingPriorityOperations()) return S::RetryMutation;
	auto status=m_texture_cache.TryGpuCodeClean(storage,size);
	return status==S::Ready ? m_buffer_cache.TryGpuCodeClean(storage,size) : status;
}
LibKernel::Memory::DirectCpuStatus RenderContext::PreparePm4PrefixWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,bool retired) {
 using S=LibKernel::Memory::DirectCpuStatus;
 const auto refuse=[&](const char* site,S status) { return LibKernel::Memory::GpuCodeRefuse(site,"view_count,none,none,none,none,none,none,none,none,none",{views.size()},nullptr,nullptr,status); };
 if(!m_gpu) return refuse("pm4_prefix.prepare.gpu_absent",S::CoherenceUnavailable);
 if(views.empty() || views.size()>4096) return refuse("pm4_prefix.prepare.views",S::CoherenceUnavailable);
 if(!GuestGpu::IsGpuThread()) return refuse("pm4_prefix.prepare.gpu_thread",S::CoherenceUnavailable);
 if(CommandScheduler::InDeferredOperation()) return refuse("pm4_prefix.prepare.deferred",S::CoherenceUnavailable);
 if(RenderContextLock::HeldBySelf()) return refuse("pm4_prefix.prepare.self_lock",S::CoherenceUnavailable);
 for(const auto& view:views) if(!GuestRange{view.address,view.size}.Valid() || view.address%TRACKER_PAGE_SIZE || view.size!=TRACKER_PAGE_SIZE) return LibKernel::Memory::GpuCodeRefuse("pm4_prefix.prepare.view_range","address,size,page,none,none,none,none,none,none,none",{view.address,view.size,TRACKER_PAGE_SIZE},nullptr,nullptr,S::CoherenceUnavailable);
 if(!m_mutex.TryLock()) return refuse("pm4_prefix.prepare.try_lock",S::RetryAuthority);
 const auto release=[this](void*) { m_mutex.Unlock(); };std::unique_ptr<void,decltype(release)> guard(this,release);
 // Validate every alias before invalidating any page. No readback may republish bytes of a live PM4 root.
 for(const auto& view:views) {
  auto status=m_texture_cache.TryGpuCodeClean(view.address,view.size);
  if(status!=S::Ready) return LibKernel::Memory::GpuCodeRefuse("pm4_prefix.prepare.texture_return","raw_status,address,size,none,none,none,none,none,none,none",{uint64_t(status),view.address,view.size},nullptr,nullptr,status);
  status=m_buffer_cache.TryGpuCodeClean(view.address,view.size);
  if(status!=S::Ready) return LibKernel::Memory::GpuCodeRefuse("pm4_prefix.prepare.buffer_return","raw_status,address,size,none,none,none,none,none,none,none",{uint64_t(status),view.address,view.size},nullptr,nullptr,status);
 }
 // Create absent tracker regions before the final scope takes its locks.
 for(const auto& view:views) if(!m_buffer_cache.IsRegionCpuModified(view.address,view.size)) return LibKernel::Memory::GpuCodeRefuse("pm4_prefix.prepare.cpu_not_dirty","address,size,none,none,none,none,none,none,none,none",{view.address,view.size},nullptr,nullptr,S::CoherenceUnavailable);
 return S::Ready;
}
LibKernel::Memory::DirectCpuStatus RenderContext::WithPm4PrefixWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect,bool retired) {
 using S=LibKernel::Memory::DirectCpuStatus;
 const auto refuse=[&](const char* site,S status) { return LibKernel::Memory::GpuCodeRefuse(site,"view_count,none,none,none,none,none,none,none,none,none",{views.size()},nullptr,nullptr,status); };
 if(!m_gpu) return refuse("pm4_prefix.renderer.gpu_absent",S::CoherenceUnavailable);
 if(!effect) return refuse("pm4_prefix.renderer.effect_absent",S::CoherenceUnavailable);
 if(views.empty()) return refuse("pm4_prefix.renderer.views_empty",S::CoherenceUnavailable);
 if(views.size()>4096) return refuse("pm4_prefix.renderer.views_cap",S::CoherenceUnavailable);
 if(!GuestGpu::IsGpuThread()) return refuse("pm4_prefix.renderer.gpu_thread",S::CoherenceUnavailable);
 if(CommandScheduler::InDeferredOperation()) return refuse("pm4_prefix.renderer.deferred",S::CoherenceUnavailable);
 if(RenderContextLock::HeldBySelf()) return refuse("pm4_prefix.renderer.self_lock",S::CoherenceUnavailable);
 if(!m_mutex.TryLock()) return refuse("pm4_prefix.renderer.try_lock",S::RetryAuthority);
 const auto release=[this](void*) { m_mutex.Unlock(); };std::unique_ptr<void,decltype(release)> guard(this,release);
 // CP/back are drained before the final call; E excludes HLE writers. The tracker must still require reload.
 for(const auto& view:views) {
  if(view.address%TRACKER_PAGE_SIZE || view.size!=TRACKER_PAGE_SIZE) return LibKernel::Memory::GpuCodeRefuse("pm4_prefix.renderer.view_range","address,size,page,none,none,none,none,none,none,none",{view.address,view.size,TRACKER_PAGE_SIZE},nullptr,nullptr,S::InvalidRange);
  auto status=m_texture_cache.TryGpuCodeClean(view.address,view.size);
  if(status!=S::Ready) return LibKernel::Memory::GpuCodeRefuse("pm4_prefix.renderer.texture_return","raw_status,address,size,none,none,none,none,none,none,none",{uint64_t(status),view.address,view.size},nullptr,nullptr,status);
  status=m_buffer_cache.TryGpuCodeClean(view.address,view.size);
  if(status!=S::Ready) return LibKernel::Memory::GpuCodeRefuse("pm4_prefix.renderer.buffer_return","raw_status,address,size,none,none,none,none,none,none,none",{uint64_t(status),view.address,view.size},nullptr,nullptr,status);
 }
 // The clean buffer predicate above establishes HasGpuDirtyBytes' GPU-thread fast path.
 const auto* error=m_buffer_cache.WithSetFlipCpuWrite(views,[&] { return m_texture_cache.WithSetFlipCpuWrite(views,effect); });
 if(!error) return S::Ready;
 const auto status=std::string_view(error)=="AGC_SET_FLIP_RETRY_AUTHORITY" ? S::RetryAuthority : S::CoherenceUnavailable;
 return LibKernel::Memory::GpuCodeRefuse("pm4_prefix.renderer.scope_return","raw_status,view_count,none,none,none,none,none,none,none,none",{uint64_t(status),views.size()},error,nullptr,status);
}
LibKernel::Memory::DirectCpuStatus RenderContext::PrepareDirectCpuAccess(const LibKernel::Memory::DirectCpuLease& lease,bool color_target) {
	using namespace LibKernel::Memory;
	const RefreshProf::ThreadMark drop_site(RefreshProf::t_drop_site,RefreshProf::DropLease);
	const bool draw_write=lease.Access()==DirectCpuAccess::GpuDrawWriteSpan;
	const bool diagnose=draw_write || lease.Access()==DirectCpuAccess::Write32 || (t_scalar_read_diagnose && (lease.Access()==DirectCpuAccess::Read32 || lease.Access()==DirectCpuAccess::Read64));
	if (!m_gpu || !GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation()) return diagnose ? GpuCodeRefuse("prepare.entry","none",{},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
	const auto address=lease.GuestAddress(),width=lease.Width(),storage=lease.StorageAddress(),size=lease.StorageSize();
	const bool gpu=lease.Access()==DirectCpuAccess::GpuWriteSpan || draw_write;
	const uint64_t limit=draw_write ? DirectGpuResourceSpanLimit : gpu ? DirectGpuWriteSpanLimit : DirectCpuReadSpanLimit;
	if (!width || width>limit || !GuestRange{storage,size}.Valid() || storage%TRACKER_PAGE_SIZE || size%TRACKER_PAGE_SIZE || address<storage || width>size || address-storage>size-width || lease.Aliases().empty()) return diagnose ? GpuCodeRefuse("prepare.lease_shape","address,width,storage,size,limit",{address,width,storage,size,limit},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
	if (lease.Access()==DirectCpuAccess::GpuSrtReadSpan) {
		if (lease.SharesPm4Page()) {
			const auto exact=lease.ExactReadAliases();
			if (exact.empty()) return GpuCodeRefuse("compute.srt.exact_aliases","address,width",{address,width},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
			if (!m_command_scheduler.NoPrivateCallbacksGuest(/*try_only=*/true)) return GpuCodeRefuse("compute.srt.callbacks_or_lock","address,width",{address,width},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
			return TryGpuCodeClean(exact,/*clean_registered=*/true);
		}
		return TryGpuCodeClean(lease.Aliases());
	}
	if (gpu && (!m_command_scheduler.Active() || (address|width)%4)) return draw_write ? GpuCodeRefuse("prepare.scheduler_or_alignment","address,width",{address,width},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
	if (m_command_scheduler.HasPendingPriorityOperations()) return lease.Access()==DirectCpuAccess::Pm4ReadSpan ? DirectCpuStatus::RetryAuthority : diagnose ? GpuCodeRefuse("prepare.priority","address,width,storage,size",{address,width,storage,size},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
    const bool span=lease.Access()==DirectCpuAccess::ReadSpan || lease.Access()==DirectCpuAccess::SrtReadSpan || lease.Access()==DirectCpuAccess::Pm4ReadSpan;
    if (!gpu && !span) {
        if (size!=TRACKER_PAGE_SIZE || (width!=4 && width!=8)) return diagnose ? GpuCodeRefuse("prepare.scalar_shape","address,width,storage,size",{address,width,storage,size},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
        bool target_buffer=false,represented=false,multiple=false;
        for (const auto& alias:lease.Aliases()) {
            if (!GuestRange{alias.address,alias.size}.Valid() || m_texture_cache.IsRegionRegistered(alias.address,alias.size)) return diagnose ? GpuCodeRefuse("prepare.alias_texture_or_invalid","address,width,storage,size,alias_address,alias_size",{address,width,storage,size,alias.address,alias.size},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
            const bool buffer=m_buffer_cache.IsRegionRegistered(alias.address,alias.size);
            const bool dirty=m_buffer_cache.HasGpuDirtyBytes(alias.address,alias.size) || m_buffer_cache.IsRegionGpuModified(alias.address,alias.size);
            if (dirty && !buffer) return diagnose ? GpuCodeRefuse("prepare.dirty_unrepresented","address,width,storage,size,alias_address,alias_size,buffer,dirty",{address,width,storage,size,alias.address,alias.size,uint64_t(buffer),uint64_t(dirty)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
            represented|=buffer || dirty;
            if (alias.address<storage || alias.address-storage>=size || alias.size>size-(alias.address-storage)) multiple=true;
            else target_buffer|=buffer;
        }
        if (multiple && represented) return diagnose ? GpuCodeRefuse("prepare.multiple_represented","address,width,storage,size,target_buffer,represented,multiple",{address,width,storage,size,uint64_t(target_buffer),uint64_t(represented),uint64_t(multiple)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
        if (target_buffer && !m_buffer_cache.CanReadMemoryExact(storage,size)) return diagnose ? GpuCodeRefuse("prepare.buffer_not_exact","address,width,storage,size,target_buffer",{address,width,storage,size,uint64_t(target_buffer)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
        const bool dirty=m_buffer_cache.HasGpuDirtyBytes(storage,size) || m_buffer_cache.IsRegionGpuModified(storage,size);
        if (dirty && !m_command_scheduler.Active()) return diagnose ? GpuCodeRefuse("prepare.dirty_inactive","address,width,storage,size,target_buffer,dirty",{address,width,storage,size,uint64_t(target_buffer),uint64_t(dirty)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
        if (target_buffer && dirty) m_buffer_cache.ReadMemory(storage,size,false);
        if (lease.Access()!=DirectCpuAccess::Read64 && lease.Access()!=DirectCpuAccess::Read32) {
            m_buffer_cache.InvalidateMemory(address,width);
        }
        return DirectCpuStatus::Ready;
    }
    if (span && (width%4 || address%(lease.Access()==DirectCpuAccess::ReadSpan ? 256u : 4u))) return DirectCpuStatus::CoherenceUnavailable;
    const GuestRange video_out=color_target && draw_write && lease.Aliases().size()==1 && address==storage && width==size ? GuestRange{address,width} : GuestRange{};
    if (video_out.Valid() && lease.Aliases().front().address==address && lease.Aliases().front().size==width) {
        if (m_command_scheduler.GpuCodePreparing()) return DirectCpuStatus::RetryAuthority;
        // A buffer or image left over the target is published and retired as for any GPU write; its release drains below,
        // like the video-out image's.
        bool retired_video_out=false;
        auto status=m_buffer_cache.TryGpuCodeClean(address,width);
        if (status!=DirectCpuStatus::Ready) return status;
        status=m_texture_cache.TryGpuCodeClean(address,width,&retired_video_out);
        if (retired_video_out) {
            // Resource admission and packet replay both require the deferred destruction to be drained.
            const auto tick=m_command_scheduler.CurrentTick();
            WaitGuestScopeTick(tick,"draw_video_out_release");
            m_command_scheduler.WaitRetired(tick);
            m_command_scheduler.PopPendingOperations();
        }
        return status;
    }
    const auto owner=GuestComputeOwner();
    const bool pm4_write=lease.Access()==DirectCpuAccess::Pm4ReadSpan && owner && owner->Requests().size()==1 && owner->Requests().front().pm4_write.size;
    const bool pm4_owned=pm4_write;
    for (const auto& alias:lease.Aliases()) {
        if(pm4_owned && m_texture_cache.WriteBackTick(alias.address,alias.size)) return GpuCodeRefuse(pm4_write ? "write_data.packet.texture_writeback" : "pm4.packet.texture_writeback","address,size",{alias.address,alias.size},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
        const bool clean_registered=pm4_owned;
        auto status=m_texture_cache.TryGpuCodeClean(alias.address,alias.size,nullptr,clean_registered);
        if (status!=DirectCpuStatus::Ready) return status;
        status=m_buffer_cache.TryGpuCodeClean(alias.address,alias.size,clean_registered);
        if (status!=DirectCpuStatus::Ready) return status;
    }
	return DirectCpuStatus::Ready;
}
const char* RenderContext::PrivateMemoryEffectGuest(uint64_t address,uint64_t size,const std::function<const char*()>& effect) {
	if (!GuestRange{address,size}.Valid() || !effect || !m_gpu || GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation()) return "PRIVATE_GPU_ENTRY_REFUSED";
	const char* result="PRIVATE_GPU_QUEUE_CLOSED";
	const bool accepted=m_gpu->TrySendCommandSync([&] {
		if (m_command_scheduler.Active()) {
			const auto tick=m_command_scheduler.CurrentTick();
			m_command_scheduler.Finish(); m_command_scheduler.WaitRetired(tick); m_command_scheduler.WaitPriorityOperations(tick); m_command_scheduler.PopPendingOperations();
		} else if (!m_command_scheduler.PristinePrivateMemory()) { result="PRIVATE_GPU_WORK_UNPROVEN"; return; }
		if (!IsMapped(address,size) || m_buffer_cache.IsRegionRegistered(address,size) || m_texture_cache.IsRegionRegistered(address,size) || m_buffer_cache.HasGpuDirtyBytes(address,size) || m_buffer_cache.IsRegionGpuModified(address,size)) { result="PRIVATE_GPU_RESOURCE_REFUSED"; return; }
		if (!m_command_scheduler.NoPrivateCallbacksGuest()) { result="PRIVATE_GPU_CALLBACKS_UNCLOSED"; return; }
		m_private_effect_address=address; m_private_effect_size=size;
		const auto reset=[this](void*) { m_private_effect_address=0; m_private_effect_size=0; };
		std::unique_ptr<void,decltype(reset)> scope(this,reset);
		result=effect();
	},LibKernel::Memory::CommandOriginGuest::PrivateMemoryEffect);
	return accepted ? result : "PRIVATE_GPU_QUEUE_CLOSED";
}
bool RenderContext::DirectGuardReady(uint64_t address) {
 constexpr uint64_t size=0x4000;
 return GuestGpu::IsGpuThread() && !CommandScheduler::InDeferredOperation() &&
        m_command_scheduler.NoPrivateCallbacksGuest() && !GuestComputeOwner() &&
        IsMapped(address,size) && m_page_manager.UnwatchedPage(address) &&
        m_buffer_cache.TryGpuCodeClean(address,size)==LibKernel::Memory::DirectCpuStatus::Ready &&
        m_texture_cache.TryGpuCodeClean(address,size)==LibKernel::Memory::DirectCpuStatus::Ready;
}
const char* RenderContext::DirectGuardEffect(uint64_t address,std::chrono::steady_clock::time_point deadline,std::function<const char*()> effect) {
 if(!effect || GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation()) return "GUARD_CP_ENTRY";
 struct Request {
  std::atomic<bool> claimed{false};
  std::binary_semaphore done{0};
  const char* result=nullptr;
 };
 auto request=std::make_shared<Request>();
 auto command=[this,address,deadline,request,effect=std::move(effect)] {
  if(request->claimed.load(std::memory_order_acquire)) return;
  try {
   const char* error=nullptr;
   if(m_command_scheduler.Active()) {
    if(!m_command_scheduler.FinishUntil(deadline)) error="GUARD_GPU_TIMEOUT";
    else {
     const auto tick=m_command_scheduler.CurrentTick()-1;
     if(!m_command_scheduler.WaitFencesUntil(tick,deadline) || !m_command_scheduler.WaitPriorityOperationsUntil(tick,deadline))
      error="GUARD_GPU_TIMEOUT";
     else m_command_scheduler.PopPendingOperations();
    }
   } else if(!m_command_scheduler.PristinePrivateMemory()) error="GUARD_GPU_WORK";
   if(!error && !DirectGuardReady(address)) error="GUARD_RENDERER_BUSY";
   // Queue expiry revokes a pending commit. Once claimed, only the finite memory transaction remains.
   if(request->claimed.exchange(true,std::memory_order_acq_rel)) return;
   if(!error && std::chrono::steady_clock::now()>=deadline) error="GUARD_RESTORE_TIMEOUT";
   request->result=error ? error : effect();
   request->done.release();
  } catch(...) {
   std::fputs("STOP GUARD_RESTORE_EXCEPTION resume=0\n",stderr);
   std::fflush(stderr);
   std::_Exit(77);
  }
 };
 {
  std::unique_lock guard(m_guard_cp_mutex,std::try_to_lock);
  if(!guard.owns_lock()) return "GUARD_RETRY_AUTHORITY";
  if(!m_guard_cp_open || !m_gpu->TrySendCommand(std::move(command),LibKernel::Memory::CommandOriginGuest::DirectGuardRestore))
   return "GUARD_CP_QUEUE_CLOSED";
 }
 if(!request->done.try_acquire_until(deadline)) {
  if(!request->claimed.exchange(true,std::memory_order_acq_rel)) return "GUARD_RESTORE_TIMEOUT";
  request->done.acquire();
 }
 return request->result;
}
const char* RenderContext::SetFlipMemoryEffectGuest(const std::function<const char*()>& effect,LibKernel::Memory::CommandOriginGuest origin,bool yield_epoch) {
	if (!effect || !m_gpu || GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation()) return "AGC_SET_FLIP_CP_ENTRY_REFUSED";
	const char* result="AGC_SET_FLIP_CP_QUEUE_CLOSED";
	// A yielding sender holds E: its CP phase names what an E waiter waits on (MULTI_CHILD_EPOCH_STALL set_flip_cp=).
	const auto phase=[origin,yield_epoch](const char* value) {
		if (origin==LibKernel::Memory::CommandOriginGuest::SetFlipAgcDcb || yield_epoch) LibKernel::Memory::g_set_flip_cp_phase.store(value,std::memory_order_release);
	};
	phase("enqueue");
	auto operation=[&]() noexcept {
		try {
			phase("finish");
			if (m_command_scheduler.Active()) {
				if (m_command_scheduler.TryDrainRetiredReleases()) {
					if (PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::GuestFlipEffectRetirementReuses,1);
				} else {
					const auto tick=m_command_scheduler.CurrentTick();
					m_command_scheduler.Finish();
					phase("retire");
					m_command_scheduler.WaitRetired(tick);
					phase("priority");
					m_command_scheduler.WaitPriorityOperations(tick);
					phase("callbacks");
					m_command_scheduler.PopPendingOperations();
				}
			} else if (!m_command_scheduler.PristinePrivateMemory()) { result="AGC_SET_FLIP_GPU_WORK_UNPROVEN"; return; }
			phase("effect");
			result=m_command_scheduler.NoPrivateCallbacksGuest() ? effect() : "AGC_SET_FLIP_GPU_CALLBACKS_UNCLOSED";
			phase("return");
		} catch (...) {
			std::fputs("STOP AGC_SET_FLIP_CP_EXCEPTION resume=0\n",stderr);
			std::fflush(stderr);
			std::_Exit(77);
		}
	};
	bool withdrawn=false;
	// Every other effect of this route takes the memory operation lock by a try or under the CP authority, reads the mapping again
	// and is sent again on a refusal (CommandEntry::revalidates). MapNamedFlexible and the private module effect map memory themselves.
	const bool revalidates=origin!=LibKernel::Memory::CommandOriginGuest::SetFlipMapNamedFlexible && origin!=LibKernel::Memory::CommandOriginGuest::PrivateMemoryEffect;
	const bool accepted=yield_epoch ? m_gpu->TrySendCommandSyncYieldingEpoch(std::move(operation),origin,withdrawn,revalidates) : m_gpu->TrySendCommandSync(std::move(operation),origin,0,0,false,revalidates);
	phase("idle");
	if (withdrawn) return "AGC_SET_FLIP_CP_EPOCH_YIELD";
	return accepted ? result : "AGC_SET_FLIP_CP_QUEUE_CLOSED";
}
const char* RenderContext::PrepareSetFlipMemory(std::span<const LibKernel::Memory::AgcSetFlipView> views) {
 if (!GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || views.empty() || views.size()>4096 || !m_command_scheduler.NoPrivateCallbacksGuest()) return "AGC_SET_FLIP_CP_ENTRY_REFUSED";
 if (const auto* error=m_texture_cache.PrepareSetFlipMemory(views,false)) return error;
 for (const auto& view:views) {
  if (view.size!=TRACKER_PAGE_SIZE || view.address%TRACKER_PAGE_SIZE || !IsMapped(view.address,view.size)) return "AGC_SET_FLIP_CPU_DESTINATION";
  const bool dirty=m_buffer_cache.IsRegionGpuModified(view.address,view.size) || m_buffer_cache.HasGpuDirtyBytes(view.address,view.size);
  if (dirty && (!m_command_scheduler.Active() || !m_buffer_cache.CanReadMemoryExact(view.address,view.size))) return "AGC_SET_FLIP_CPU_DESTINATION";
  if (dirty && view.physical!=UINT64_MAX) for (const auto& other:views) if (other.address!=view.address && other.physical==view.physical && (m_buffer_cache.IsRegionGpuModified(other.address,other.size) || m_buffer_cache.HasGpuDirtyBytes(other.address,other.size))) return "AGC_SET_FLIP_ALIAS_GPU_DIRTY";
 }
 for (const auto& view:views) if (m_buffer_cache.IsRegionGpuModified(view.address,view.size) || m_buffer_cache.HasGpuDirtyBytes(view.address,view.size)) m_buffer_cache.ReadMemory(view.address,view.size,false);
 for (const auto& view:views) {
  m_buffer_cache.InvalidateMemory(view.address,view.size);
  if (!m_buffer_cache.IsRegionCpuModified(view.address,view.size)) return "AGC_SET_FLIP_CPU_DESTINATION";
 }
 if (const auto* error=m_texture_cache.PrepareSetFlipMemory(views,true)) return error;
 if (m_command_scheduler.Active()) {
  if (m_command_scheduler.TryDrainRetiredReleases()) {
   if (PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::GuestFlipPrepareRetirementReuses,1);
  } else {
   const auto tick=m_command_scheduler.CurrentTick();
   m_command_scheduler.Finish(); m_command_scheduler.WaitRetired(tick); m_command_scheduler.WaitPriorityOperations(tick); m_command_scheduler.PopPendingOperations();
  }
 }
 return m_command_scheduler.NoPrivateCallbacksGuest() ? nullptr : "AGC_SET_FLIP_GPU_CALLBACKS_UNCLOSED";
}
const char* RenderContext::WithLoaderCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect) {
 if (!effect || !GuestGpu::IsGpuThread() || !m_private_runtime_allocation || CommandScheduler::InDeferredOperation() || !m_command_scheduler.NoPrivateCallbacksGuest()) return "LOADER_WRITE_CP_ENTRY";
 return m_buffer_cache.WithLoaderCpuWrite(views,[&] { return m_texture_cache.WithLoaderCpuWrite(views,effect); });
}
const char* RenderContext::WithSetFlipCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect) {
 LibKernel::Memory::GpuCodeRefusal neutral{};neutral.claimed=true;
 LibKernel::Memory::GpuCodeRefusalScope scope(neutral);
 LibKernel::Memory::GpuCodeRefusalInvocation invocation;
 if (!effect || !GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || !m_command_scheduler.NoPrivateCallbacksGuest()) return "AGC_SET_FLIP_CP_ENTRY_REFUSED";
 return m_buffer_cache.WithSetFlipCpuWrite(views,[&] { return m_texture_cache.WithSetFlipCpuWrite(views,effect); });
}
uint64_t RenderContext::PrivateRuntimeAllocationGuest(const std::function<uint64_t()>& allocate) {
	if (!allocate || !m_gpu || GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation()) {
  const char* stage=!allocate ? "allocation_callback_absent" : !m_gpu ? "gpu_absent" : GuestGpu::IsGpuThread() ? "caller_is_gpu_thread" : "caller_is_deferred_callback";
  std::fprintf(stderr,"PRIVATE_RUNTIME_REFUSED stage=%s\n",stage);
  return 0;
 }
	uint64_t result=0;
	const bool accepted=m_gpu->TrySendCommandSync([&] {
  try {
		if (m_command_scheduler.Active()) {
			const auto tick=m_command_scheduler.CurrentTick();
			m_command_scheduler.Finish(); m_command_scheduler.WaitRetired(tick); m_command_scheduler.WaitPriorityOperations(tick); m_command_scheduler.PopPendingOperations();
		} else if (!m_command_scheduler.PristinePrivateMemory()) { std::fputs("PRIVATE_RUNTIME_REFUSED stage=scheduler_inactive_not_pristine\n",stderr); return; }
		if (!m_command_scheduler.NoPrivateCallbacksGuest()) { std::fputs("PRIVATE_RUNTIME_REFUSED stage=scheduler_callbacks_unclosed\n",stderr); return; }
		m_private_runtime_allocation=true;
		const auto reset=[this](void*) { m_private_runtime_allocation=false; m_private_effect_address=0; m_private_effect_size=0; };
		std::unique_ptr<void,decltype(reset)> scope(this,reset);
		result=allocate();
  if (!result) std::fputs("PRIVATE_RUNTIME_REFUSED stage=inner_allocator_returned_zero\n",stderr);
  } catch(...) { result=0; } // Always return to the synchronous queue so its completion is released.
	},LibKernel::Memory::CommandOriginGuest::PrivateRuntimeAllocation);
 if (!accepted) std::fputs("PRIVATE_RUNTIME_REFUSED stage=gpu_queue_closed\n",stderr);
	return accepted ? result : 0;
}
bool RenderContext::PreparePrivateRuntime(uint64_t address,uint64_t size) {
	if (!GuestGpu::IsGpuThread() || !m_private_runtime_allocation || m_private_effect_size || !GuestRange{address,size}.Valid() || m_buffer_cache.IsRegionRegistered(address,size) || m_texture_cache.IsRegionRegistered(address,size) || m_buffer_cache.HasGpuDirtyBytes(address,size) || m_buffer_cache.IsRegionGpuModified(address,size) || !m_command_scheduler.NoPrivateCallbacksGuest()) {
  const char* stage=!GuestGpu::IsGpuThread() ? "prepare_not_gpu_thread" : !m_private_runtime_allocation ? "prepare_authority_absent" : m_private_effect_size ? "prepare_effect_already_retained" : !GuestRange{address,size}.Valid() ? "prepare_invalid_range" : m_buffer_cache.IsRegionRegistered(address,size) ? "prepare_buffer_registered" : m_texture_cache.IsRegionRegistered(address,size) ? "prepare_texture_registered" : m_buffer_cache.HasGpuDirtyBytes(address,size) ? "prepare_gpu_dirty_bytes" : m_buffer_cache.IsRegionGpuModified(address,size) ? "prepare_gpu_modified_region" : "prepare_callbacks_unclosed";
  std::fprintf(stderr,"PRIVATE_RUNTIME_REFUSED stage=%s\n",stage);
  return false;
 }
	m_private_effect_address=address; m_private_effect_size=size;
	return true;
}
