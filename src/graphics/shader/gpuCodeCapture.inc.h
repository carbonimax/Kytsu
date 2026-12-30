// Included inside Libs::Graphics, beside the current main shader map.
bool ComputeCodeSnapshotCurrent(const ComputeCodeSnapshot& snapshot) {
	if (snapshot.guest_domain!=Common::GuestMemory::base || !snapshot.guest_address || snapshot.code.empty() || !snapshot.metadata_owner || snapshot.metadata.code_size_bytes!=snapshot.code.size()*sizeof(uint32_t) || snapshot.hash!=XXH3_64bits(snapshot.code.data(),snapshot.code.size()*sizeof(uint32_t))) return false;
	std::scoped_lock lock(g_shader_map_mutex);
	if (!g_shader_map) return false;
	const auto found=g_shader_map->find(snapshot.guest_address);
	return found!=g_shader_map->end() && found->second.data.owned==snapshot.metadata_owner;
}
static bool GraphicsMetadataResourceFree(const ShaderMappedData& data) {
	if (!data.user_data || data.scratch_size_dwords) return false;
	const auto& users=*data.user_data;
	if (users.eud_size_dw || users.srt_size_dw || users.direct_resource_count>uint32_t(DirectResourceType::Last)+1u || (users.direct_resource_count && !users.direct_resource_offset)) return false;
	for (uint32_t i=0;i<users.direct_resource_count;++i) if (users.direct_resource_offset[i]!=ILLEGAL_DIRECT_OFFSET) return false;
	return std::all_of(std::begin(users.sharp_resource_count),std::end(users.sharp_resource_count),[](auto count) { return count==0; });
}
// Biased draws may also use VS vertex tables and the observed bounded EUD tables.
const char* GraphicsCodeMetadataReason(const ShaderMappedData& data,Prospero::ShaderBinaryType expected) noexcept {
	if (data.type!=expected) return "stage_type";
	if (!data.user_data) return "user_data";
	if (data.scratch_size_dwords) return "scratch";
	const auto& users=*data.user_data;
	const bool vertex=expected==Prospero::ShaderBinaryType::kGs || expected==Prospero::ShaderBinaryType::kGsFront;
	const bool eud=users.eud_size_dw!=0;
	if (eud) {
		// The portable walker bounds PS reads by the declared EUD length.
		const bool pixel_eud=expected==Prospero::ShaderBinaryType::kPs &&
		    ((users.eud_size_dw>=GuestPixelEudDwords && users.eud_size_dw<=348 && users.sharp_resource_count[1]==0) ||
		     (users.eud_size_dw==8 && std::ranges::equal(users.sharp_resource_count,std::array{2u,0u,2u,3u})));
		const bool vertex_eud=expected==Prospero::ShaderBinaryType::kGs &&
		    ((users.eud_size_dw==8 && std::ranges::equal(users.sharp_resource_count,std::array{128u,0u,0u,8u})) ||
		     ((users.eud_size_dw==8 || users.eud_size_dw==12) && std::ranges::equal(users.sharp_resource_count,std::array{35u,0u,5u,3u})));
		const bool back_eud=expected==Prospero::ShaderBinaryType::kGsBack && users.eud_size_dw==8 &&
		    std::ranges::equal(users.sharp_resource_count,std::array{35u,0u,5u,3u});
		if (!pixel_eud && !vertex_eud && !back_eud) return "eud";
	}
	if (users.srt_size_dw) return "srt";
	if (users.direct_resource_count>uint32_t(DirectResourceType::Last)+1u || (users.direct_resource_count && !users.direct_resource_offset)) return "direct_table";
	constexpr auto eud_slot=uint32_t(DirectResourceType::PtrExtendedUserData);
	if (eud && (users.direct_resource_count<=eud_slot ||
	            users.direct_resource_offset[eud_slot]>=HW::UserSgprInfo::SGPRS_MAX-1 ||
	            (expected==Prospero::ShaderBinaryType::kGsBack && users.direct_resource_offset[eud_slot]!=28))) return "eud_sgpr_pair";
	constexpr uint32_t vertex_tables=(1u<<uint32_t(DirectResourceType::PtrVertexBufferTable))|(1u<<uint32_t(DirectResourceType::PtrVertexAttribDescTable));
	// The translated plan admits only the qualified pixel GDS append path.
	const bool pixel_counter_range=expected==Prospero::ShaderBinaryType::kPs && !eud &&
	    std::ranges::equal(users.sharp_resource_count,std::array{1u,8u,0u,0u});
	constexpr uint32_t gds_counter_range=1u<<uint32_t(DirectResourceType::GdsCounterRange);
	const uint32_t allowed=(vertex ? vertex_tables : 0u)|(eud ? 1u<<eud_slot : 0u)|(pixel_counter_range ? gds_counter_range : 0u);
	for (uint32_t i=0;i<users.direct_resource_count;++i) if (users.direct_resource_offset[i]!=ILLEGAL_DIRECT_OFFSET && !((allowed>>i)&1u)) return "direct_resource";
	// Inline sharps are user-data registers the recompiled plan tracks: check_guest_plan requires complete tracking without
	// source reads, DMA or heap. The draw batch leases the buffers and images, and checks pixel GDS separately.
	return nullptr;
}
bool GraphicsCodeMetadataAllowed(const ComputeCodeSnapshot& snapshot,bool pixel) { return GraphicsMetadataResourceFree(snapshot.metadata) && snapshot.metadata.type==(pixel ? Prospero::ShaderBinaryType::kPs : Prospero::ShaderBinaryType::kGs); }
#if defined(KYTY_FEX_TEST_HOOKS)
static void (*g_compute_code_snapshot_hook)(uint64_t)=nullptr;
void ComputeCodeSnapshotHookForTest(void (*hook)(uint64_t)) { g_compute_code_snapshot_hook=hook; }
void ShaderResetForTest() { std::scoped_lock lock(g_shader_map_mutex); g_shader_map.reset(); g_shader_map_edits.fetch_add(1,std::memory_order_release); }
void ShaderUnmapForTest(uint64_t address) { std::scoped_lock lock(g_shader_map_mutex); g_shader_map->erase(address); g_shader_map_edits.fetch_add(1,std::memory_order_release); }
bool GraphicsMetadataResourceFreeForTest(const ShaderMappedData& data) { return GraphicsMetadataResourceFree(data); }
#endif
static constexpr size_t GpuCodeSetStageLimit=3; // ES, PS and GS back half of a merged draw.
LibKernel::Memory::DirectCpuStatus CommitGpuCodeSet(std::span<std::shared_ptr<const ComputeCodeSnapshot>> values,std::span<std::shared_ptr<const ComputeCodeSnapshot>> out,std::chrono::steady_clock::time_point now,std::chrono::steady_clock::time_point deadline) {
	using S=LibKernel::Memory::DirectCpuStatus;
	if (values.empty() || values.size()>GpuCodeSetStageLimit || values.size()!=out.size() || std::any_of(values.begin(),values.end(),[](const auto& value) { return !value; })) return S::InvalidRange;
	if (now>=deadline) return LibKernel::Memory::GpuCodeRefuse("selection.commit_deadline","now,deadline",{uint64_t(now.time_since_epoch().count()),uint64_t(deadline.time_since_epoch().count())},nullptr,nullptr,S::CoherenceUnavailable);
	std::array<std::shared_ptr<const ComputeCodeSnapshot>,GpuCodeSetStageLimit> prior;
	for (size_t i=0;i<out.size();++i) prior[i]=out[i];
	for (size_t i=0;i<out.size();++i) out[i]=std::move(values[i]);
	return S::Ready;
}
struct GpuCodeSelection {
	uint64_t domain=Common::GuestMemory::base,generation=0;
	std::vector<uint64_t> addresses;
	std::vector<ShaderMapEntry> entries;
	std::shared_ptr<LibKernel::Memory::GpuCodePreparation> preparation=std::make_shared<LibKernel::Memory::GpuCodePreparation>();
	LibKernel::Memory::GpuCodeRoute route=LibKernel::Memory::GpuCodeRoute::DirectOnly;
	GpuCodeRequest request;
	bool selected=false;
	// Unused.
	bool direct_kept=false;
	std::array<std::vector<uint32_t>,GpuCodeSetStageLimit> direct_first;
	~GpuCodeSelection() { preparation->Cancel(LibKernel::Memory::GpuCodePreparation::CancelReason::SelectionDestructor); }
};
const LibKernel::Memory::GpuCodePreparation* GpuCodeSelectionPreparation(const GpuCodeSelection* selection) noexcept {
 return selection ? selection->preparation.get() : nullptr;
}
#if defined(KYTY_FEX_GUEST)
static void BindGpuCodeRequest(GpuCodeSelection& selection) {
 const bool bound=selection.selected && selection.request.Valid() && selection.preparation->consumer==&selection;
 selection.preparation->compute_retry_eligible=bound && !selection.request.IsDraw() && selection.route==LibKernel::Memory::GpuCodeRoute::Compute && selection.addresses.size()==1 && selection.entries.size()==1 && selection.entries[0].data.type==Prospero::ShaderBinaryType::kCs && selection.entries[0].data.owned;
 selection.preparation->draw_retry_eligible=bound && selection.request.IsDraw() && selection.route==LibKernel::Memory::GpuCodeRoute::DirectOnly;
}
#endif
LibKernel::Memory::DirectCpuStatus GuardGpuCodeRequest(const std::shared_ptr<GpuCodeSelection>& pending,const GpuCodeRequest& request,std::chrono::steady_clock::time_point now,bool copied) {
 using namespace LibKernel::Memory;
 if(!pending) return DirectCpuStatus::Ready;
 const auto fail=[&](const char* reason,const char* fields,std::array<uint64_t,10> values) {
  pending->preparation->Cancel(GpuCodePreparation::CancelReason::SelectionFail);
  return GpuCodeRefuse("selection.pm4_request",fields,values,reason,nullptr,DirectCpuStatus::CoherenceUnavailable);
 };
 if(!GuestGpu::IsGpuThread()) return fail("thread","none",{});
 const auto& expected=pending->request;
 if(!expected.Valid()) return DirectCpuStatus::Ready;
 if(!request.PositionValid() || !expected.SamePosition(request)) return fail("position","submit,root,root_dwords,offset,expected_submit,expected_root,expected_root_dwords,expected_offset",{request.submit,request.root,request.root_dwords,request.offset,expected.submit,expected.root,expected.root_dwords,expected.offset});
 if(copied && (!request.Valid() || request!=expected)) {
  if(request.packet[5]!=expected.packet[5]) return fail("packet","word5,expected_word5",{request.packet[5],expected.packet[5]});
  return fail("packet","word0,word1,word2,word3,word4,expected_word0,expected_word1,expected_word2,expected_word3,expected_word4",{request.packet[0],request.packet[1],request.packet[2],request.packet[3],request.packet[4],expected.packet[0],expected.packet[1],expected.packet[2],expected.packet[3],expected.packet[4]});
 }
 return pending->preparation->CheckRequestBudget(now);
}
LibKernel::Memory::DirectCpuStatus ReadmitGpuCodeSelection(const std::shared_ptr<GpuCodeSelection>& pending,std::span<const uint64_t> addresses,LibKernel::Memory::GpuCodeRoute route,const GpuCodeRequest& request,std::chrono::steady_clock::time_point now) {
 using namespace LibKernel::Memory;
 if(!pending) return DirectCpuStatus::Ready;
 const auto preparation=pending->preparation;
 const auto fail=[&] { preparation->Cancel(GpuCodePreparation::CancelReason::SelectionFail);return GpuCodeRefuse("selection.readmission", "none",{},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable); };
 if(!GuestGpu::IsGpuThread()) return fail();
 if(!preparation->Interrupted()) return preparation->Check(now,false,GpuCodePreparation::CheckPoint::SelectionEntry);
 if(route!=GpuCodeRoute::Compute || pending->route!=route || pending->domain!=Common::GuestMemory::base || !pending->selected || pending->entries.size()!=1 || !pending->entries[0].data.owned || pending->entries[0].data.type!=Prospero::ShaderBinaryType::kCs || preparation->consumer!=pending.get() || !request.Valid() || pending->request!=request || !std::equal(addresses.begin(),addresses.end(),pending->addresses.begin(),pending->addresses.end())) return fail();
 if(!preparation->ReadmitAgcDcb(now)) return fail();
 return DirectCpuStatus::RetryAuthority;
}
#if defined(KYTY_FEX_TEST_HOOKS)
std::shared_ptr<GpuCodeSelection> SelectGpuCodeForTest(uint64_t address,uint64_t generation,const GpuCodeRequest& request,LibKernel::Memory::GpuCodeRoute route) {
 std::scoped_lock lock(g_shader_map_mutex);
 if(!g_shader_map) return {};
 const auto found=g_shader_map->find(address);
 if(found==g_shader_map->end() || !found->second.data.owned) return {};
 auto selection=std::make_shared<GpuCodeSelection>();
 selection->addresses={address};selection->entries={found->second};selection->generation=generation;selection->selected=true;selection->route=route;selection->request=request;selection->preparation->consumer=selection.get();
 BindGpuCodeRequest(*selection);
 return selection;
}
GpuCodeSelectionStateForTestGuest GpuCodeSelectionStateForTest(const std::shared_ptr<GpuCodeSelection>& selection) {
 if(!selection) return {};
 return {selection->preparation,selection->entries.empty() ? std::shared_ptr<const void>{} : selection->entries[0].data.owned,selection->domain,selection->addresses.empty() ? 0 : selection->addresses[0],selection->generation,selection->selected,selection->request};
}
#endif
bool GpuCodeSelectionLive(const std::shared_ptr<GpuCodeSelection>& selection) {
	return !selection || selection->preparation->Check(std::chrono::steady_clock::now(),false,LibKernel::Memory::GpuCodePreparation::CheckPoint::SelectionLive)==LibKernel::Memory::DirectCpuStatus::Ready;
}
LibKernel::Memory::DirectCpuStatus SnapshotGpuCodeSet(std::span<const uint64_t> addresses,std::span<std::shared_ptr<const ComputeCodeSnapshot>> out,std::shared_ptr<GpuCodeSelection>& pending,LibKernel::Memory::GpuCodeRoute route,const GpuCodeRequest& request,std::chrono::steady_clock::time_point deadline,std::span<const std::shared_ptr<const LibKernel::Memory::DirectCpuRecord>> retained_writers,bool keeps_selection) {
	using namespace LibKernel::Memory;
	GpuCodeRefusalInvocation diagnostic_invocation;
	if (auto* record=g_gpu_code_refusal; record && !record->site) record->metadata=GpuCodeRefusal::Metadata::Absent;
#if defined(KYTY_FEX_GUEST)
	std::shared_ptr<GpuCodeSelection> abandoned;
	const auto fail=[&](DirectCpuStatus status) { if (pending) pending->preparation->Cancel(GpuCodePreparation::CancelReason::SelectionFail); abandoned=std::move(pending); return status; };
	if ((route!=GpuCodeRoute::DirectOnly && route!=GpuCodeRoute::Compute) || (route==GpuCodeRoute::Compute && addresses.size()!=1)) return fail(GpuCodeRefuse("selection.route"));
	if (request.Valid() && request.IsDraw()!=(route==GpuCodeRoute::DirectOnly)) return fail(GpuCodeRefuse("selection.request_route"));
	if (!retained_writers.empty() && (route!=GpuCodeRoute::Compute || !request.Valid())) return fail(GpuCodeRefuse("selection.retained_writer_request"));
	if (pending && pending->route!=route) return fail(GpuCodeRefuse("selection.route_changed","none",{},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable));
	if (!Common::GuestMemory::base) return GpuCodeRefuse("selection.base_absent");
	if (addresses.empty()) return GpuCodeRefuse("selection.empty","count",{0});
	const auto requested_count=addresses.size();
	if (requested_count>GpuCodeSetStageLimit) return GpuCodeRefuse("selection.count_cap","count,limit",{requested_count,GpuCodeSetStageLimit});
	const auto output_count=out.size();
	if (requested_count!=output_count) return GpuCodeRefuse("selection.output_count","count,out_count",{requested_count,output_count});
	const auto select_fresh=[&](std::chrono::steady_clock::time_point limit) {
		pending=std::make_shared<GpuCodeSelection>();
		pending->addresses.assign(addresses.begin(),addresses.end());
		pending->route=route;
		pending->request=request;
		pending->preparation->consumer=pending.get();
		pending->preparation->deadline=std::min(pending->preparation->deadline,limit);
	};
	if (!pending) select_fresh(deadline);
	const auto preparation=pending->preparation;
	preparation->deadline=std::min(preparation->deadline,deadline);
	// A RetryAuthority still without a site is named after the last gate passed: no capture wait stays unnamed.
	const char* gate="selection.readmit";
	const auto retry=[&](DirectCpuStatus status) {
		const bool draw_mutation=status==DirectCpuStatus::RetryMutation && request.Valid() && request.IsDraw() && preparation->deadline!=std::chrono::steady_clock::time_point::max();
		if (status!=DirectCpuStatus::RetryAuthority && !draw_mutation) return fail(status);
		if (preparation->Check(std::chrono::steady_clock::now(),false,GpuCodePreparation::CheckPoint::SelectionRetry)!=DirectCpuStatus::Ready) return fail(DirectCpuStatus::CoherenceUnavailable);
		return status==DirectCpuStatus::RetryAuthority ? GpuCodeRefuse(gate,"none",{},nullptr,nullptr,status) : status;
	};
 if(pending->request.Valid() && GuardGpuCodeRequest(pending,request,std::chrono::steady_clock::now(),true)!=DirectCpuStatus::Ready) return fail(DirectCpuStatus::CoherenceUnavailable);
 if(preparation->Interrupted()) return retry(ReadmitGpuCodeSelection(pending,addresses,route,request,std::chrono::steady_clock::now()));
 const bool interrupted_capture=preparation->InterruptedForRecapture();
	if (!interrupted_capture && preparation->Check(std::chrono::steady_clock::now(),false,GpuCodePreparation::CheckPoint::SelectionEntry)!=DirectCpuStatus::Ready) return fail(DirectCpuStatus::CoherenceUnavailable);
	if (pending->domain!=Common::GuestMemory::base) return fail(GpuCodeRefuse("selection.domain_changed","selected_domain",{pending->domain},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable));
	if (!std::equal(addresses.begin(),addresses.end(),pending->addresses.begin(),pending->addresses.end())) return fail(GpuCodeRefuse("selection.addresses_changed","none",{},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable));
 const auto restart_capture=[&](bool stale_generation) {
  // Read before Check or fail overwrite it: the interruption that caused this recapture.
  const auto state=preparation->CancellationState();
  if(stale_generation && preparation->Check(std::chrono::steady_clock::now(),false,GpuCodePreparation::CheckPoint::SelectionRetry)!=DirectCpuStatus::Ready) return fail(DirectCpuStatus::CoherenceUnavailable);
  if(stale_generation && !NoteGpuCodeRecaptureGuest(state,stale_generation))
   return fail(GpuCodeRefuse("selection.recapture_budget","limit,submit,root,offset",{GpuCodeRecaptureLimit,request.submit,request.root,request.offset},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable));
  if(!stale_generation) GpuCodeRefuse("selection.interrupted_recapture","state",{state},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
  const auto status=fail(DirectCpuStatus::RetryAuthority);
  // Keep the original deadline even with no PM4 deadline supplied by the caller.
  if(stale_generation) select_fresh(preparation->deadline);
  return status;
 };
 if(interrupted_capture) return restart_capture(false);
	if (auto* record=g_gpu_code_refusal; record && !record->site) record->resumed=pending->selected;
	if (!pending->selected) {
		uint64_t before=0,after=0;
		// With no retained writer, DirectGuestCode on DirectOnly or X86ModelCpRead on the GPU thread selects a shared try on the
		// memory operation mutex, then a separate try on VirtualRanges. Either try may fail.
		const bool direct_generation=route==GpuCodeRoute::DirectOnly && retained_writers.empty() && Common::GuestMemory::DirectGuestCode();
		// X86ModelCpRead: any route of the GPU thread. A retained writer keeps the exclusive read.
		const bool x86_eligible=!direct_generation && retained_writers.empty() && Common::GuestMemory::X86ModelCpRead() && GuestGpu::IsGpuThread();
		const bool x86_generation=x86_eligible;
		const bool guard_generation=direct_generation || x86_generation;
		const auto x86_count=[&](DirectCpuStatus read) {
			// Eligible reads, and refusals of the shared read.
			if (!x86_eligible) return;
			PerfStats::Add(PerfStats::Counter::X86CpGenTried,1);
			if (x86_generation && read==DirectCpuStatus::RetryAuthority) PerfStats::Add(PerfStats::Counter::X86CpGenMiss,1);
		};
		gate="selection.generation_before";
		auto status=guard_generation ? TryGpuCodeVmGenerationGuard(before,true) : TryGpuCodeVmGeneration(before);
		x86_count(status);
		if (status!=DirectCpuStatus::Ready) return retry(status);
		std::vector<ShaderMapEntry> entries;
		{
			std::unique_lock lock(g_shader_map_mutex,std::try_to_lock);
			if (!lock.owns_lock()) return retry(GpuCodeRefuse("selection.shader_map_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority));
			if (!g_shader_map) return fail(GpuCodeRefuse("selection.map_absent","none",{},nullptr,nullptr,DirectCpuStatus::InvalidRange));
			for (auto address:addresses) {
				// A single NGG program leaves the separately compiled GS back register unused.
				if (requested_count==GpuCodeSetStageLimit && entries.size()==2 && entries.front().data.type==Prospero::ShaderBinaryType::kGs) break;
				const auto it=g_shader_map->find(address);
				if (it==g_shader_map->end() || !it->second.data.owned) return fail(GpuCodeRefuse("selection.metadata_unavailable","address,found",{address,it!=g_shader_map->end()},nullptr,nullptr,DirectCpuStatus::InvalidRange));
				if (route==GpuCodeRoute::Compute && it->second.data.type!=Prospero::ShaderBinaryType::kCs) return fail(GpuCodeRefuse("selection.compute_metadata_type"));
				const auto bytes=it->second.data.code_size_bytes;
				if (auto* record=g_gpu_code_refusal; record && !record->site) { record->bytes=bytes;record->type=uint64_t(it->second.data.type);record->metadata=GpuCodeRefusal::Metadata::FoundInvalid; }
				if (!bytes) return fail(GpuCodeRefuse("selection.metadata_size_zero","bytes",{bytes}));
				if (bytes%4) return fail(GpuCodeRefuse("selection.metadata_size_dword","bytes,alignment",{bytes,4}));
				if (bytes>DirectCpuReadSpanLimit) return fail(GpuCodeRefuse("selection.metadata_size_cap","bytes,limit",{bytes,DirectCpuReadSpanLimit}));
				entries.push_back(it->second);
			}
		}
		gate="selection.generation_after";
		status=guard_generation ? TryGpuCodeVmGenerationGuard(after,true) : TryGpuCodeVmGeneration(after);
		x86_count(status);
		if (status!=DirectCpuStatus::Ready) return retry(status);
		if (before!=after) {
			status=restart_capture(true);
			return status==DirectCpuStatus::RetryAuthority ? GpuCodeRefuse("selection.generation_changed","before,after",{before,after},nullptr,nullptr,status) : status;
		}
		pending->generation=before;
		pending->entries=std::move(entries);
		pending->selected=true;
	}
	BindGpuCodeRequest(*pending);
	const auto count=pending->entries.size();
	std::array<std::shared_ptr<ComputeCodeSnapshot>,GpuCodeSetStageLimit> values;
	std::array<std::unique_ptr<GpuCodeScratch>,GpuCodeSetStageLimit> scratch;
	gate="scratch.prepare";
	for (size_t i=0;i<count;++i) {
		values[i]=std::make_shared<ComputeCodeSnapshot>();
		values[i]->guest_address=addresses[i]; values[i]->guest_domain=pending->domain;
		values[i]->metadata=pending->entries[i].data; values[i]->metadata_owner=pending->entries[i].data.owned;
		if (auto* record=g_gpu_code_refusal; record && !record->site) { record->index=i;record->count=count;record->bytes=values[i]->metadata.code_size_bytes;record->type=uint64_t(values[i]->metadata.type);record->metadata=GpuCodeRefusal::Metadata::Selected;record->domain=values[i]->guest_domain;record->domain_present=true;record->selected_generation=pending->generation;record->selected_generation_present=true; }
		values[i]->code.resize(values[i]->metadata.code_size_bytes/4);
		scratch[i]=std::make_unique<GpuCodeScratch>();
		const auto status=scratch[i]->Prepare();
		if (status!=DirectCpuStatus::Ready) return retry(status);
	}
	const bool direct=route==GpuCodeRoute::DirectOnly && retained_writers.empty() && Common::GuestMemory::DirectGuestCode();
	gate="admission";
	const auto admit=[&] {
		return TryGpuCodeAdmission(preparation);
	};
	auto status=admit();
	if (status!=DirectCpuStatus::Ready) return retry(status);
	if (preparation->BeginCopy(std::chrono::steady_clock::now())!=DirectCpuStatus::Ready) return fail(DirectCpuStatus::CoherenceUnavailable);
	bool stale_selection=false;
	bool served=false;
	// DirectGuestBits bit 4, draws only: each stage copied twice by GuestCopyFixup, without E, registry, inventory,
	// reservation or VM tables. Served only with no fault or torn copy, the selection's VM generation still current after the
	// copies, no GPU-only bytes on the code's own range, and every metadata owner unchanged; otherwise the current path, which
	// judges every refusal. The admission above (publication, capture window, retirement unless skipped) is kept.
	// ReadGuestDirect copies nothing in this build, so the current path always runs.
#if defined(KYTY_FEX_GUEST)
	if (direct) {
		using Loader::FexGuest::DirectGuestRead;
		// The direct path's refusals are not the capture's: kept out of its record, whose first site names the next wait.
		GpuCodeRefusal direct_refusal{};
		GpuCodeRefusalScope direct_scope(direct_refusal);
		// What the current path's reservation and clean of every alias give it, a skipped retirement included: the DirectCpu
		// table mutex is held across the copies, so no access registers meanwhile; no access is live, no other CPU view maps
		// the code's physical bytes, and its pages are clean before the copies (only this thread records GPU writes).
		auto tables=TryGpuCodeDirectTables();
		bool sole=tables.owns_lock();
		for (size_t i=0;i<count && sole;++i) {
			const auto bytes=values[i]->code.size()*sizeof(uint32_t);
			sole=GpuCodeSoleView(tables,addresses[i],bytes)==DirectCpuStatus::Ready && TryGpuCodeCleanDirect(addresses[i],bytes)==DirectCpuStatus::Ready;
		}
		if (!sole) {
			PerfStats::Add(PerfStats::Counter::DirectCodeSoleRefused,1);
			if (static std::atomic<uint32_t> printed{0};printed.fetch_add(1,std::memory_order_relaxed)<16)
				std::fprintf(stderr,"DIRECT_CODE_SOLE_REFUSED address=%llx count=%zu site=%s\n",(unsigned long long)addresses[0],count,direct_refusal.site ? direct_refusal.site : tables.owns_lock() ? "absent" : "tables_try");
		}
		auto read=sole ? DirectGuestRead::Served : DirectGuestRead::Off;
		for (size_t i=0;i<count && read==DirectGuestRead::Served;++i) {
			auto& words=values[i]->code;
			words.resize(values[i]->code.size());
			read=Loader::FexGuest::ReadGuestDirect(4u,addresses[i],words);
		}
		if (read==DirectGuestRead::Fault) PerfStats::Add(PerfStats::Counter::DirectCodeFault,1);
		if (read==DirectGuestRead::Torn) PerfStats::Add(PerfStats::Counter::DirectCodeTorn,1);
		uint64_t generation=0;
		served=read==DirectGuestRead::Served && TryGpuCodeVmGenerationGuard(generation)==DirectCpuStatus::Ready && generation==pending->generation;
		for (size_t i=0;i<count && served;++i) served=TryGpuCodeCleanDirect(addresses[i],values[i]->code.size()*sizeof(uint32_t))==DirectCpuStatus::Ready;
		tables=std::unique_lock<std::mutex>{};
		if (served) {
			std::unique_lock map(g_shader_map_mutex,std::try_to_lock);
			served=map.owns_lock() && g_shader_map;
			for (size_t i=0;i<count && served;++i) {
				const auto it=g_shader_map->find(addresses[i]);
				served=it!=g_shader_map->end() && it->second.data.owned==values[i]->metadata_owner;
			}
		}
		if (served) {
			preparation->EndCopy(); PerfStats::Add(PerfStats::Counter::DirectCodeServed,1);
		}
	}
#endif
	if (!served) {
		Loader::FexGuest::GpuCodeAuthority authority;
		const auto release=[&](void*) { authority.Release(); preparation->EndCopy(); };
		std::unique_ptr<void,decltype(release)> scope(preparation.get(),release);
		gate="authority";
		status=authority.TryAcquire(preparation->deadline);
		if (status!=DirectCpuStatus::Ready) return retry(status);
		std::unique_lock map(g_shader_map_mutex,std::try_to_lock);
		if (!map.owns_lock()) return retry(GpuCodeRefuse("copy.shader_map_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority));
		if (!g_shader_map) return fail(DirectCpuStatus::InvalidRange);
		for (size_t i=0;i<count;++i) {
			const auto it=g_shader_map->find(addresses[i]);
			if (it==g_shader_map->end()) return fail(GpuCodeRefuse("selection.metadata_absent","address,index",{addresses[i],i},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable));
			if (it->second.data.owned!=values[i]->metadata_owner) return fail(GpuCodeRefuse("selection.metadata_owner_changed","address,index",{addresses[i],i},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable));
		}
		gate="capture";
		const auto capture_route=preparation->draw_retry_eligible ? GpuCodeRoute::RetainedDraw : route;
		for (size_t i=0;i<count;++i) {
			status=CaptureDirectGpuCode(authority,addresses[i],values[i]->code,pending->generation,values[i]->gpu_identity,*scratch[i],capture_route,retained_writers,&stale_selection);
			if (stale_selection) break;
			if (status!=DirectCpuStatus::Ready) return retry(status);
		}
	}
	if (stale_selection) {
		status=restart_capture(true);
		return status==DirectCpuStatus::RetryAuthority ? GpuCodeRefuse("capture.stale_generation","none",{},nullptr,nullptr,status) : status;
	}
	if (preparation->Check(std::chrono::steady_clock::now(),false,GpuCodePreparation::CheckPoint::SelectionPostCopy)!=DirectCpuStatus::Ready) return fail(DirectCpuStatus::CoherenceUnavailable);
	preparation->Cancel(GpuCodePreparation::CancelReason::SnapshotComplete);
	std::array<std::shared_ptr<const ComputeCodeSnapshot>,GpuCodeSetStageLimit> immutable;
	for (size_t i=0;i<count;++i) {
		values[i]->hash=XXH3_64bits(values[i]->code.data(),values[i]->code.size()*sizeof(uint32_t));
		immutable[i]=values[i];
	}
	status=CommitGpuCodeSet(std::span(immutable).first(count),out.first(count),std::chrono::steady_clock::now(),preparation->deadline);
	if (status==DirectCpuStatus::Ready && count<requested_count) out.back().reset();
	pending.reset();
	return status;
#else
	return GpuCodeRefuse("selection.compile_domain");
#endif
}
// SnapshotGpuCodeDirect clears the thread-local generation on entry and records it on success. Neither that routine nor
// ResetDirectGuestGeneration has a caller in this build.
thread_local uint64_t t_direct_guest_generation=0;
void ResetDirectGuestGeneration() noexcept { t_direct_guest_generation=0; }
// Bit 64 Serve: the in-place spans sealed under the context lock whose generation read is deferred past the body.
thread_local std::vector<std::pair<uint64_t,std::vector<uint32_t>>> t_deferred_body_spans;
thread_local unsigned t_deferred_late_status=0;
thread_local const char* t_deferred_late_site=nullptr;
void ResetDeferredBodyGeneration() noexcept { t_deferred_body_spans.clear(); t_deferred_late_status=0; t_deferred_late_site=nullptr; }
#if defined(KYTY_FEX_GUEST)
// The bounded generation read and the remembered sole verdict of the direct reads.
static LibKernel::Memory::DirectCpuStatus DirectGuestGeneration(uint64_t& out) {
	uint64_t waited=0;
	const auto status=LibKernel::Memory::ReadGpuCodeVmGenerationDirect(out,&waited);
	if (waited) { PerfStats::Add(PerfStats::Counter::DirectGenWaited,1); PerfStats::Add(PerfStats::Counter::DirectGenWaitNs,waited); }
	return status;
}
static LibKernel::Memory::DirectCpuStatus DirectGuestSoleView(const std::unique_lock<std::mutex>& tables,uint64_t address,uint64_t size,std::optional<uint64_t>* physical=nullptr) {
	bool remembered=false;
	const auto status=LibKernel::Memory::GpuCodeSoleViewDirect(tables,address,size,&remembered,physical);
	if (status==LibKernel::Memory::DirectCpuStatus::Ready) PerfStats::Add(remembered ? PerfStats::Counter::DirectSoleRemembered : PerfStats::Counter::DirectSoleComputed,1);
	return status;
}
#endif
// No caller in this build. The direct path checks metadata, generation and cache state. It holds the DirectCpu tables across
// the copy attempts and rejects overlapping live accesses. Disjoint accesses may remain. Generation reads can retry within a
// 64 us budget.
bool SnapshotGpuCodeDirect(std::span<const uint64_t> addresses,std::span<std::shared_ptr<const ComputeCodeSnapshot>> out) {
#if defined(KYTY_FEX_GUEST)
	using namespace LibKernel::Memory;
	using Loader::FexGuest::DirectGuestRead;
	using R=PerfStats::DirectRefuse;
	const auto requested=addresses.size();
	if (!requested || requested>GpuCodeSetStageLimit || requested!=out.size()) return false;
	// The direct path's refusals are not the capture's: kept out of the caller's record.
	GpuCodeRefusal direct_refusal{};
	GpuCodeRefusalScope direct_scope(direct_refusal);
	const auto refuse=[&](R reason,const char* site) { PerfStats::NoteDirectRefusal(PerfStats::DirectReadKind::Code,reason,direct_refusal.site ? direct_refusal.site : site,addresses[0]); return false; };
	t_direct_guest_generation=0;
	uint64_t before=0,after=0;
	if (DirectGuestGeneration(before)!=DirectCpuStatus::Ready) return refuse(R::Generation,"generation.pending");
	std::array<std::shared_ptr<ComputeCodeSnapshot>,GpuCodeSetStageLimit> values;
	size_t count=0;
	{
		std::unique_lock map(g_shader_map_mutex,std::try_to_lock);
		if (!map.owns_lock() || !g_shader_map) return refuse(R::Map,"map.try");
		for (const auto address:addresses) {
			// As the selection: a single NGG program leaves the separately compiled GS back register unused.
			if (requested==GpuCodeSetStageLimit && count==2 && values[0]->metadata.type==Prospero::ShaderBinaryType::kGs) break;
			const auto it=g_shader_map->find(address);
			if (it==g_shader_map->end() || !it->second.data.owned) return refuse(R::Map,"map.entry");
			const auto bytes=it->second.data.code_size_bytes;
			if (!bytes || bytes%4 || bytes>DirectCpuReadSpanLimit) return refuse(R::Map,"map.size");
			auto& value=values[count++]=std::make_shared<ComputeCodeSnapshot>();
			value->guest_address=address; value->guest_domain=Common::GuestMemory::base;
			value->metadata=it->second.data; value->metadata_owner=it->second.data.owned;
			value->code.resize(bytes/4);
		}
	}
	const auto clean=[&] {
		for (size_t i=0;i<count;++i) if (TryGpuCodeCleanDirect(addresses[i],values[i]->code.size()*sizeof(uint32_t),true)!=DirectCpuStatus::Ready) return false;
		return true;
	};
	{
		auto tables=TryGpuCodeDirectTables();
		if (!tables.owns_lock()) return refuse(R::Tables,"tables.try");
		for (size_t i=0;i<count;++i) if (DirectGuestSoleView(tables,addresses[i],values[i]->code.size()*sizeof(uint32_t))!=DirectCpuStatus::Ready) return refuse(R::Sole,"sole");
		if (!clean()) return refuse(R::Clean,"clean.before");
		for (size_t i=0;i<count;++i) {
			const auto read=Loader::FexGuest::ReadGuestDirect(4u,addresses[i],values[i]->code);
			if (read==DirectGuestRead::Fault) PerfStats::Add(PerfStats::Counter::DirectCodeFault,1);
			if (read==DirectGuestRead::Torn) PerfStats::Add(PerfStats::Counter::DirectCodeTorn,1);
			if (read!=DirectGuestRead::Served) return refuse(read==DirectGuestRead::Fault ? R::Fault : read==DirectGuestRead::Torn ? R::Torn : R::Other,"read");
		}
		if (!clean()) return refuse(R::Clean,"clean.after");
	}
	// Past the tables, so that the bounded read holds no DirectCpu lock; later than the copies, so no weaker.
	if (DirectGuestGeneration(after)!=DirectCpuStatus::Ready) return refuse(R::Generation,"generation.after_pending");
	if (after!=before) return refuse(R::Changed,"generation.changed");
	{
		std::unique_lock map(g_shader_map_mutex,std::try_to_lock);
		if (!map.owns_lock() || !g_shader_map) return refuse(R::Map,"map.after_try");
		for (size_t i=0;i<count;++i) if (const auto it=g_shader_map->find(addresses[i]);it==g_shader_map->end() || it->second.data.owned!=values[i]->metadata_owner) return refuse(R::Changed,"map.owner_changed");
	}
	for (size_t i=0;i<requested;++i) {
		if (i<count) values[i]->hash=XXH3_64bits(values[i]->code.data(),values[i]->code.size()*sizeof(uint32_t));
		out[i]=std::move(values[i]);
	}
	t_direct_guest_generation=before;
	return true;
#else
	return false;
#endif
}
bool DirectGuestReadSet::Refuse(PerfStats::DirectRefuse reason,const char* site,uint64_t address) {
	m_refused=true;
	PerfStats::NoteDirectRefusal(m_kind,reason,site,address);
	return false;
}
bool DirectGuestReadSet::Read(uint64_t address,std::span<uint32_t> out) {
	if (m_refused) return false;
	if (ReadSpan(address,out)) return true;
	m_refused=true;
	return false;
}
bool DirectGuestReadSet::TryRead(uint64_t address,std::span<uint32_t> out) { return !m_refused && ReadSpan(address,out); }
bool DirectGuestReadSet::ReadSpan(uint64_t address,std::span<uint32_t> out) {
#if defined(KYTY_FEX_GUEST)
	using namespace LibKernel::Memory;
	using Loader::FexGuest::DirectGuestRead;
	using R=PerfStats::DirectRefuse;
	const auto refuse=[&](R reason,const char* site) { PerfStats::NoteDirectRefusal(m_kind,reason,site,address); return false; };
	// The budget of DirectCpuSrtReadSet::Read.
	if (out.empty() || m_spans.size()>=8192u || out.size()>65536u-m_words) return refuse(R::Other,"read_budget");
	GpuCodeRefusal own{};
	GpuCodeRefusalScope scope(own);
	if (m_spans.empty()) {
		// Inside a draw, its generation read before the code copy; else one read of the set's own (bounded, or one try locked).
		if (t_direct_guest_generation) m_generation=t_direct_guest_generation;
		else if ((m_locked ? TryGpuCodeVmGenerationGuard(m_generation) : DirectGuestGeneration(m_generation))!=DirectCpuStatus::Ready) return refuse(R::Generation,own.site ? own.site : "generation.pending");
	}
	const auto bytes=out.size_bytes();
	{
		auto tables=TryGpuCodeDirectTables();
		if (!tables.owns_lock()) return refuse(R::Tables,"tables.try");
		if (DirectGuestSoleView(tables,address,bytes)!=DirectCpuStatus::Ready) return refuse(R::Sole,own.site ? own.site : "sole");
		if (TryGpuCodeCleanDirect(address,bytes,true)!=DirectCpuStatus::Ready) return refuse(R::Clean,own.site ? own.site : "clean");
		const auto read=Loader::FexGuest::ReadGuestDirect(64u,address,out);
		if (read!=DirectGuestRead::Served) return refuse(read==DirectGuestRead::Fault ? R::Fault : read==DirectGuestRead::Torn ? R::Torn : R::Other,"read");
	}
	m_spans.emplace_back(address,std::vector<uint32_t>(out.begin(),out.end()));
	m_words+=out.size();
	return true;
#else
	(void)address; (void)out;
	PerfStats::NoteDirectRefusal(m_kind,PerfStats::DirectRefuse::Other,"compile_domain",0);
	return false;
#endif
}
bool DirectGuestReadSet::Seal() {
#if defined(KYTY_FEX_GUEST)
	using namespace LibKernel::Memory;
	using Loader::FexGuest::DirectGuestRead;
	using R=PerfStats::DirectRefuse;
	if (m_refused) return false;
	if (m_spans.empty()) return true;
	GpuCodeRefusal own{};
	GpuCodeRefusalScope scope(own);
	const auto first=m_spans.front().first;
	{
		// As the code copy: the tables held across the clean pages and the copies.
		auto tables=TryGpuCodeDirectTables();
		if (!tables.owns_lock()) return Refuse(R::Tables,"seal.tables_try",first);
		thread_local std::vector<uint32_t> again;
		for (const auto& [address,words]:m_spans) {
			const auto bytes=words.size()*sizeof(uint32_t);
			if (DirectGuestSoleView(tables,address,bytes)!=DirectCpuStatus::Ready) return Refuse(R::Sole,own.site ? own.site : "seal.sole",address);
			if (TryGpuCodeCleanDirect(address,bytes,true)!=DirectCpuStatus::Ready) return Refuse(R::Clean,own.site ? own.site : "seal.clean",address);
			again.resize(words.size());
			const auto read=Loader::FexGuest::ReadGuestDirect(64u,address,again);
			if (read!=DirectGuestRead::Served) return Refuse(read==DirectGuestRead::Fault ? R::Fault : read==DirectGuestRead::Torn ? R::Torn : R::Other,"seal.read",address);
			if (again!=words) return Refuse(R::Changed,"seal.bytes",address);
		}
	}
	// Past the tables, as the code copy's second read; one try under the context lock, which the bounded wait must not hold.
	uint64_t after=0;
	const auto generation=m_locked ? TryGpuCodeVmGenerationGuard(after) : DirectGuestGeneration(after);
	// A missed lock only (no pending VM transaction, no change seen): proven past the body, before the draw is kept.
	if (generation==DirectCpuStatus::RetryAuthority && m_locked && m_defer_generation && t_direct_guest_generation && m_generation==t_direct_guest_generation) {
		for (auto& span:m_spans) t_deferred_body_spans.push_back(std::move(span));
		m_spans.clear();
		PerfStats::Add(PerfStats::Counter::SrtBodyGenDeferred,1);
		return true;
	}
	if (generation!=DirectCpuStatus::Ready) return Refuse(R::Generation,own.site ? own.site : "seal.generation_pending",first);
	if (after!=m_generation) return Refuse(R::Changed,"seal.generation",first);
	return true;
#else
	return Refuse(PerfStats::DirectRefuse::Other,"compile_domain",0);
#endif
}
bool ProveDeferredBodyGenerationLocked() {
	if (t_deferred_body_spans.empty()) return true;
#if defined(KYTY_FEX_GUEST)
	using namespace LibKernel::Memory;
	// The first test of VerifyDeferredBodyGeneration, as a single try: the seal's own try, later, under the same lock. Its
	// refusal stays out of the caller's record.
	GpuCodeRefusal own{};
	GpuCodeRefusalScope scope(own);
	uint64_t after=0;
	if (TryGpuCodeVmGenerationGuard(after)!=DirectCpuStatus::Ready || after!=t_direct_guest_generation) {
		PerfStats::Add(PerfStats::Counter::SrtBodyGenEarlyRefused,1);
		return false;
	}
	PerfStats::Add(PerfStats::Counter::SrtBodyGenEarlyOk,1);
	t_deferred_body_spans.clear();
	return true;
#else
	return false;
#endif
}
// The last refused try of VerifyDeferredBodyGeneration, named by its late stop.
const char* DeferredBodyGenerationLate(unsigned* status) noexcept { if (status) *status=t_deferred_late_status; return t_deferred_late_site ? t_deferred_late_site : "none"; }
bool VerifyDeferredBodyGeneration() {
	if (t_deferred_body_spans.empty()) return true;
#if defined(KYTY_FEX_GUEST)
	using namespace LibKernel::Memory;
	// shortcut: a fixed 5 ms deadline, about 80 bounded reads; revisit if late refusals appear (GUEST_DRAW_REFUSED srt_body_generation_late).
	const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(5);
	const auto draw_generation=t_direct_guest_generation;
	for (;;) {
		// Unchanged since the code copy, and no VM edit in progress (the shared hold): no edit met the spans' reads under the lock.
		uint64_t after=0;
		GpuCodeRefusal attempt{};
		DirectCpuStatus status;
		{ GpuCodeRefusalScope scope(attempt); status=DirectGuestGeneration(after); }
		t_deferred_late_status=unsigned(status);
		t_deferred_late_site=status==DirectCpuStatus::Ready ? (after==draw_generation ? "generation.same" : "generation.changed") : attempt.site;
		if (status==DirectCpuStatus::Ready && after==draw_generation) {
			PerfStats::Add(PerfStats::Counter::SrtBodyGenLateOk,1);
			t_deferred_body_spans.clear();
			return true;
		}
		// Changed (an edit, possibly elsewhere): the words the draw recorded are proven if they are the current ones, read again
		// with their own generation, outside any draw's, and sealed.
		if (status==DirectCpuStatus::Ready) {
			t_direct_guest_generation=0;
			DirectGuestReadSet again(PerfStats::DirectReadKind::Body);
			thread_local std::vector<uint32_t> words;
			GpuCodeRefusal reread{};
			bool equal=false,sealed=false;
			{
				GpuCodeRefusalScope scope(reread);
				equal=std::ranges::all_of(t_deferred_body_spans,[&](const auto& span) {
					words.resize(span.second.size());
					return again.Read(span.first,words) && words==span.second;
				});
				sealed=equal && again.Seal();
			}
			if (!sealed) t_deferred_late_site=reread.site ? reread.site : equal ? "reread.seal" : "reread.differs";
			t_direct_guest_generation=draw_generation;
			if (sealed) {
				PerfStats::Add(PerfStats::Counter::SrtBodyGenLateReread,1);
				t_deferred_body_spans.clear();
				return true;
			}
		}
		if (std::chrono::steady_clock::now()>=deadline) return false;
		std::this_thread::yield();
	}
#else
	return false;
#endif
}
LibKernel::Memory::DirectCpuStatus SnapshotComputeCode(uint64_t address,std::shared_ptr<const ComputeCodeSnapshot>& out) {
	using namespace LibKernel::Memory;
	if (!Common::GuestMemory::base) return DirectCpuStatus::UnsupportedDomain;
	auto value=std::make_shared<ComputeCodeSnapshot>();
	value->guest_address=address; value->guest_domain=Common::GuestMemory::base;
	value->metadata=ShaderGetMappedMetadata(address,&value->metadata_owner);
	if (!value->metadata_owner || !value->metadata.code_size_bytes || value->metadata.code_size_bytes%4 || value->metadata.code_size_bytes>DirectCpuReadSpanLimit) return DirectCpuStatus::InvalidRange;
	value->code.resize(value->metadata.code_size_bytes/4);
	DirectCpuLease lease;
	auto status=AcquireDirectCpuReadSpan(address,value->metadata.code_size_bytes,lease);
	if (status==DirectCpuStatus::UnsupportedDomain) status=CopyPrivateComputeCode(address,value->code);
	else if (status==DirectCpuStatus::Ready) {
		status=PrepareDirectCpu(lease);
		if (status==DirectCpuStatus::Ready) status=lease.CopyReadSpan(value->code);
	}
	if (status!=DirectCpuStatus::Ready) return status;
	lease=DirectCpuLease{};
	value->hash=XXH3_64bits(value->code.data(),value->code.size()*sizeof(uint32_t));
#if defined(KYTY_FEX_TEST_HOOKS)
	if (g_compute_code_snapshot_hook) g_compute_code_snapshot_hook(address);
#endif
	if (!ComputeCodeSnapshotCurrent(*value)) return DirectCpuStatus::RetryMutation;
	out=std::move(value);
	return DirectCpuStatus::Ready;
}
