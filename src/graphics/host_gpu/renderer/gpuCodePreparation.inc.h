void CommandScheduler::RetainGuestRootGuest(std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> root) {
 if (!root || !GuestGpu::IsGpuThread() || GpuCodePreparing() || m_guest_roots.size()>=4096) EXIT("GUEST_PM4_ROOT_RETENTION_REFUSED\n");
 m_guest_roots.emplace_back(CurrentTick(),std::move(root));
}
void CommandScheduler::ReapGuestRoots() {
 const auto retired=m_release_waits_for_fence ? m_retired_tick : m_master.KnownGpuTick();
 std::erase_if(m_guest_roots,[retired](const auto& owner) { return owner.first<=retired; });
}
CommandScheduler::GuestRootsState CommandScheduler::PollGuestRoots() {
 GuestRootsState state{m_guest_roots.size()};
 if (state.count==0) return state;
 m_master.Refresh();
 const auto retired=m_release_waits_for_fence ? RetireFences(0) : m_master.KnownGpuTick(); // RetireFences(0): status reads only
 state.retired=size_t(std::ranges::count_if(m_guest_roots,[retired](const auto& owner) { return owner.first<=retired; }));
 state.open=m_guest_roots.back().first>=CurrentTick(); // emplaced in tick order
 return state;
}
bool CommandScheduler::RetireGuestRoots() {
 if (m_guest_roots.empty()) return true;
 const auto newest=m_guest_roots.back().first;
 if (newest>=CurrentTick() || GpuCodePreparing()) return false; // an open capture defers every reap (PopPendingOperations)
 WaitRetired(newest);
 ReapGuestRoots();
 return m_guest_roots.empty();
}
bool CommandScheduler::SubmitHooksPending() const noexcept {
 return m_external_wait_value>m_external_waited || m_pre_submit || m_late_pre_submit || m_command.m_upload_post_pending;
}
bool CommandScheduler::GpuCodePreparing() const noexcept {
	return m_gpu_code_preparation && m_gpu_code_preparation->Reserved();
}
bool CommandScheduler::CancelGpuCodePreparation(LibKernel::Memory::GpuCodePreparation::CancelReason reason,const void* packet_consumer) noexcept {
	return m_gpu_code_preparation && m_gpu_code_preparation->CancelForCommand(reason,packet_consumer && packet_consumer==m_gpu_code_preparation->consumer);
}
bool CommandScheduler::OwnsGpuCodeCapture() {
	return GuestGpu::IsGpuThread() && GpuCodePreparing() && m_gpu_code_preparation->phase==LibKernel::Memory::GpuCodePreparation::Phase::Ready;
}
bool CommandScheduler::NoPrivateCallbacksGuest(bool try_only) {
	std::unique_lock lock(m_operation_mutex,std::defer_lock);
	if (try_only) {
		if (!lock.try_lock()) return false;
	} else {
		lock.lock();
	}
	return m_pending_operations.empty() && m_pending_releases.empty() && m_priority_operations.empty() && m_priority_active_tick==0;
}
std::array<uint64_t,4> CommandScheduler::PendingCallbacks() {
	std::lock_guard lock(m_operation_mutex);
	return {m_pending_operations.size(),m_pending_releases.size(),m_priority_operations.size(),m_priority_active_tick};
}
LibKernel::Memory::DirectCpuStatus CommandScheduler::PrepareGpuCodeCapture(const std::shared_ptr<LibKernel::Memory::GpuCodePreparation>& preparation) {
	using namespace LibKernel::Memory;
	using Phase=GpuCodePreparation::Phase;
	if (!preparation) return GpuCodeRefuse("preparation.absent");
	if (!GuestGpu::IsGpuThread()) return GpuCodeRefuse("preparation.gpu_thread","is_gpu_thread",{0});
	if (InDeferredOperation()) return GpuCodeRefuse("preparation.deferred","deferred",{1});
	if (!Active()) return GpuCodeRefuse("preparation.inactive","active",{0});
	if (preparation->Check(std::chrono::steady_clock::now(),false,GpuCodePreparation::CheckPoint::SchedulerEntry)!=DirectCpuStatus::Ready) return DirectCpuStatus::CoherenceUnavailable;
	if (!CpPipeline::BackIdle() || !CmdRecord::Idle()) return GpuCodeRefuse("preparation.recorder_busy","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
	{
		std::unique_lock lock(m_operation_mutex,std::try_to_lock);
		if (!lock.owns_lock()) return GpuCodeRefuse("preparation.operation_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
		if (m_operation_state!=OperationState::Open) return GpuCodeRefuse("preparation.operation_state","state,phase,tick",{uint64_t(m_operation_state),uint64_t(preparation->phase),preparation->tick},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
		if (m_gpu_code_preparation!=preparation && (GpuCodePreparing() || GpuCodeConsumer())) return GpuCodeRefuse("preparation.other_capture","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
		const bool callbacks=!m_pending_operations.empty() || !m_pending_releases.empty() || !m_priority_operations.empty() || m_priority_active_tick!=0;
		if (preparation->Check(std::chrono::steady_clock::now(),callbacks,GpuCodePreparation::CheckPoint::SchedulerCallbacks)!=DirectCpuStatus::Ready) return DirectCpuStatus::CoherenceUnavailable;
		if (preparation->phase==Phase::Selecting) {
			GpuCodePreparation::ReplaceSlot(m_gpu_code_preparation,preparation);
			preparation->phase=Phase::Submit;
		} else if (m_gpu_code_preparation!=preparation) return GpuCodeRefuse("preparation.replaced","phase,tick",{uint64_t(preparation->phase),preparation->tick},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
	}
	if (preparation->phase==Phase::Submit) {
		// Reuse retirement only if the last submission on the shared queue was ours and is complete.
		if (!m_release_waits_for_fence) { GpuCodeRefuse("preparation.fence_mode","phase,tick,waits_for_fence",{uint64_t(preparation->phase),preparation->tick,0}); preparation->Cancel(GpuCodePreparation::CancelReason::FenceMode); return DirectCpuStatus::UnsupportedDomain; }
		if (m_pre_submit) { GpuCodeRefuse("preparation.pre_submit","phase,tick",{uint64_t(preparation->phase),preparation->tick},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable); preparation->Cancel(GpuCodePreparation::CancelReason::PreSubmit); return DirectCpuStatus::CoherenceUnavailable; }
		if (!m_graphics.queue_mutex.TryLock()) return GpuCodeRefuse("preparation.queue_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
		const auto unlock_queue=[this](void*) { m_graphics.queue_mutex.Unlock(); };
		std::unique_ptr<void,decltype(unlock_queue)> queue_scope(this,unlock_queue);
		const bool reuse = CheckRetiredSharedQueueLocked(preparation.get());
		std::unique_lock fences(m_fence_mutex,std::try_to_lock);
		if (!fences.owns_lock()) return GpuCodeRefuse("preparation.fence_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
		const auto submitted_count=m_submitted_fences.size();
		if (submitted_count>4096) { GpuCodeRefuse("preparation.submitted_fence_cap","count,limit,phase,tick",{submitted_count,4096,uint64_t(preparation->phase),preparation->tick}); preparation->Cancel(GpuCodePreparation::CancelReason::SubmittedFenceCap); return DirectCpuStatus::UnsupportedDomain; }
		const auto free_count=m_free_fences.size();
		if (free_count>4096) { GpuCodeRefuse("preparation.free_fence_cap","count,limit,phase,tick",{free_count,4096,uint64_t(preparation->phase),preparation->tick}); preparation->Cancel(GpuCodePreparation::CancelReason::FreeFenceCap); return DirectCpuStatus::UnsupportedDomain; }
		if (reuse || m_command.IsInvalid()) {
			preparation->tick=CurrentTick()-1;
			preparation->phase=Phase::Retiring;
			if (reuse && PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::GuestCodeCaptureRetirementReuses,1);
		} else {
		m_free_fences.reserve(m_free_fences.size()+m_submitted_fences.size()+1);
		if (!m_free_fences.empty()) { m_gpu_code_fence=m_free_fences.back(); m_free_fences.pop_back(); }
		else { vk::FenceCreateInfo create{}; EXIT_NOT_IMPLEMENTED(m_graphics.device.createFence(&create,nullptr,&m_gpu_code_fence)!=vk::Result::eSuccess); }
		// Recording is already idle: end this buffer directly, with no recorder drain or callback.
		CmdRecord::SetTarget(nullptr); m_capturing=false;
		m_gpu_code_flush=true;
		const auto reset=[this](void*) { m_gpu_code_flush=false; m_gpu_code_fence=nullptr; };
		std::unique_ptr<void,decltype(reset)> scope(this,reset);
		preparation->tick=m_command.IsInvalid() ? CurrentTick()-1 : Submit();
		fences.unlock(); queue_scope.reset();
		if (m_command.IsInvalid()) BeginNext();
		preparation->phase=Phase::Retiring;
        }
	}
	if (preparation->Check(std::chrono::steady_clock::now(),false,GpuCodePreparation::CheckPoint::SchedulerRetirement)!=DirectCpuStatus::Ready) return DirectCpuStatus::CoherenceUnavailable;
	const auto pending_retirement=[&](const char* site,uint64_t observed_tick) {
		const auto status=preparation->Retired(std::chrono::steady_clock::now(),false);
		return GpuCodeRefuse(site,"tick,observed_tick",{preparation->tick,observed_tick},nullptr,nullptr,status);
	};
	m_master.Refresh();
	if (!m_master.IsFree(preparation->tick)) return pending_retirement("preparation.timeline_pending",m_master.KnownGpuTick());
	if (!preparation->tick) return preparation->Retired(std::chrono::steady_clock::now(),true);
	std::unique_lock lock(m_fence_mutex,std::try_to_lock);
	if (!lock.owns_lock()) return GpuCodeRefuse("preparation.retirement_fence_lock","tick",{preparation->tick},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
	if (m_retired_tick<preparation->tick) {
		if (m_submitted_fences.empty()) { GpuCodeRefuse("preparation.fence_absent","phase,tick,retired_tick",{uint64_t(preparation->phase),preparation->tick,m_retired_tick},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable); preparation->Cancel(GpuCodePreparation::CancelReason::FenceAbsent); return DirectCpuStatus::CoherenceUnavailable; }
		const auto front_tick=m_submitted_fences.front().tick;
		if (front_tick>preparation->tick) { GpuCodeRefuse("preparation.fence_incompatible","phase,tick,retired_tick,front_tick",{uint64_t(preparation->phase),preparation->tick,m_retired_tick,front_tick},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable); preparation->Cancel(GpuCodePreparation::CancelReason::FenceIncompatible); return DirectCpuStatus::CoherenceUnavailable; }
		const auto front=m_submitted_fences.front();
		const auto result=m_graphics.device.getFenceStatus(front.fence);
		if (result==vk::Result::eNotReady) return pending_retirement("preparation.fence_pending",front.tick);
		EXIT_NOT_IMPLEMENTED(result!=vk::Result::eSuccess);
		EXIT_NOT_IMPLEMENTED(m_graphics.device.resetFences(1,&front.fence)!=vk::Result::eSuccess);
		m_retired_tick=front.tick; m_free_fences.push_back(front.fence); m_submitted_fences.pop_front();
	}
    const bool retired=m_retired_tick>=preparation->tick;
    const auto retired_tick=m_retired_tick;
    lock.unlock();
    if (!retired) return pending_retirement("preparation.older_fence_reaped",retired_tick);
    ReapGuestRoots();
    return preparation->Retired(std::chrono::steady_clock::now(),true);
}
