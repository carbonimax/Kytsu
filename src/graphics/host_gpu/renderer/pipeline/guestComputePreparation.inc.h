LibKernel::Memory::DirectCpuStatus PipelineCache::PrepareGuestComputeCpu(const HW::ComputeShaderInfo& regs,uint32_t mode,uint32_t x,uint32_t y,uint32_t z,bool async_compute,const std::shared_ptr<const ComputeCodeSnapshot>& snapshot,std::chrono::steady_clock::time_point deadline,std::shared_ptr<const ComputeCpuSnapshot>& out,bool projected_consumer,bool indirect_group) {
	using namespace LibKernel::Memory;
	namespace IR=ShaderRecompiler::IR;
	if (!snapshot || snapshot->guest_address!=regs.cs_regs.data_addr || !ComputeCodeSnapshotCurrent(*snapshot) || !x || !y || !z || (mode&~0xa079u)) return GpuCodeRefuse("compute.prepare.entry","snapshot,current,x,y,z,mode",{uint64_t(bool(snapshot)),uint64_t(snapshot && ComputeCodeSnapshotCurrent(*snapshot)),x,y,z,mode});
	if(std::chrono::steady_clock::now()>=deadline) return DirectCpuStatus::CoherenceUnavailable;
	ShaderComputeInputInfo input{};
 input.async_compute=async_compute;
 input.host_subgroup_size=m_graphics.SupportsComputeWave64() ? 64u : 32u;
	input.dispatch_thread_dimensions=(mode&(1u<<5))!=0;
	const auto params=PrepareProgram(regs,input,snapshot);
 input.lds_storage=input.lds_size_dwords*4u>m_graphics.GetPhysicalDeviceProperties().limits.maxComputeSharedMemorySize;
	auto result=std::make_shared<ComputeCpuSnapshot>();
	result->code=snapshot; result->mode=mode; result->dispatch={x,y,z};
	result->user_data=params.user_data; result->user_data_count=params.user_data_count;
	std::copy(std::begin(input.threads_num),std::end(input.threads_num),result->local_size.begin());
	for (size_t axis=0;axis<3;++axis) {
		const auto local=std::max(result->local_size[axis],1u),threads=result->dispatch[axis];
		result->workgroups[axis]=input.dispatch_thread_dimensions ? threads/local+(threads%local!=0) : threads;
		input.workgroup_counts[axis]=result->workgroups[axis];
		if (input.dispatch_thread_dimensions) input.dispatch_threads_num[axis]=threads;
	}
	ShaderRecompiler::CompileOptions options;
	options.stage=ShaderType::Compute; options.shader_hash=params.hash; options.wave_size=input.wave_size;
	options.user_data=std::span(params.user_data).first(params.user_data_count); options.input_info.compute=&input;
	options.dump_ir=false; options.early_dump=false;
	options.host_features={m_graphics.shader_buffer_int64_atomics_enabled,m_graphics.shader_cull_distance_enabled,m_graphics.subgroup_size,m_graphics.vertex_subgroups_supported,m_graphics.shader_resource_min_lod_enabled,m_graphics.shader_shared_int64_atomics_enabled};
	std::vector<uint32_t> key;
	BuildStageStaticKey(input,key);
	key.push_back(input.lds_storage);
	key.push_back(input.async_compute);
	// Translation emits GetUserData from the SGPR count. The register values are read by materialization.
	const auto entry=std::ranges::find_if(m_guest_compute_plans,[&](const auto& slot) {
		const auto& cached=slot.snapshot;
		return cached && cached.use_count()==1 && slot.key==key && cached->code->SameSource(*snapshot) &&
		       cached->dispatch==result->dispatch && cached->mode==mode && cached->user_data_count==params.user_data_count;
	});
	const bool reused=entry!=m_guest_compute_plans.end();
	if(PerfStats::BindProfEnabled()) PerfStats::Add(reused ? PerfStats::Counter::GuestComputePlanHits : PerfStats::Counter::GuestComputePlanTranslations,1);
	if (reused) {
		result=entry->snapshot;
		result->code=snapshot;
		result->user_data=params.user_data;
		result->resources={}; result->specialization={};
		result->projected_reads.clear();
		std::ranges::fill(result->plan.srt_scratch,0u);
		result->plan.srt_memo_loads=UINT32_MAX;
	} else {
		auto translated=ShaderRecompiler::TranslateProgram(snapshot->code,options);
		result->scratch_dwords=translated.program.scratch_dwords; result->has_address_writes=translated.program.has_address_writes;
		result->plan=IR::ExtractResourcePlan(translated.program);
	}
	const char* why=GuestComputePlanRefusal(result->plan,GuestDmaProbe(),projected_consumer,indirect_group);
	if (why && std::string_view(why).starts_with("compute.plan.dma_")) {
		using IR::ResourceKind; const auto count=[&](auto pred) { return uint64_t(std::ranges::count_if(result->plan.memory_info,pred)); };
		return GpuCodeRefuse(why,"bvh,indirect_buffers,address_ops,address_writes,memory,code_address,hash",{uint64_t(result->plan.info.bvh),count([](const auto& m) { return m.kind==ResourceKind::IndirectBuffer; }),count([](const auto& m) { return !m.planning_only && (m.kind==ResourceKind::ScalarAddress || m.kind==ResourceKind::Flat || m.kind==ResourceKind::Global); }),uint64_t(result->has_address_writes),result->plan.memory_info.size(),snapshot->guest_address,snapshot->hash});
	}
	if (why) return GpuCodeRefuse(why,"srt_complete,tracking,values,memory,descriptors,srt_reads,address_writes,scratch",{uint64_t(result->plan.srt_plan_complete),uint64_t(result->plan.resource_tracking_complete),result->plan.value_storage.size(),result->plan.memory_info.size(),result->plan.descriptor_sources.size(),result->plan.srt_reads.size(),uint64_t(result->has_address_writes),result->scratch_dwords});
	if (!reused) {
		m_guest_compute_plans[m_next_guest_compute_plan]={std::move(key),result};
		m_next_guest_compute_plan=(m_next_guest_compute_plan+1)%m_guest_compute_plans.size();
	}
	const auto finish=[&] {
		if (!ComputeCodeSnapshotCurrent(*snapshot)) return GpuCodeRefuse("compute.prepare.snapshot_changed","none",{},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
		if (std::chrono::steady_clock::now()>=deadline) return GpuCodeRefuse("compute.prepare.deadline_after_srt","hash,reused,srt_reads",{snapshot->hash,uint64_t(reused),result->plan.srt_reads.size()},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
		out=std::move(result);
		return DirectCpuStatus::Ready;
	};
	const IR::SrtRuntime runtime{.user_data=options.user_data,.shader_base=snapshot->guest_address,.workgroup_counts=result->workgroups,.null_descriptor_supported=m_graphics.null_descriptor_enabled};
	if (projected_consumer) {
#if defined(__aarch64__)
		struct ProjectedReadSet {
			DirectCpuSrtReadSet& reads;
			std::vector<ComputeCpuSnapshot::BackingRead>& observed;
			std::chrono::steady_clock::time_point deadline;
			bool coalesce;
			DirectCpuStatus failed=DirectCpuStatus::Ready;
		};
		const auto prepare_projection=[&](DirectCpuSrtReadSet& reads,std::chrono::steady_clock::time_point limit) {
			ProjectedReadSet state{reads,result->projected_reads,limit,indirect_group};
			auto projected=runtime;
			projected.require_reader_backing=true;
			projected.immutable_unmapped_word=&IsGuestSrtNullPageWord;
			projected.userdata=&state;
			projected.read_specialization_memory=+[](void* userdata,uint64_t address,std::span<uint32_t> words) {
				auto& state=*static_cast<ProjectedReadSet*>(userdata);
				if (state.failed!=DirectCpuStatus::Ready) return false;
				if (std::chrono::steady_clock::now()>=state.deadline) state.failed=GpuCodeRefuse("compute.projected_srt.deadline","none",{},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
				if (state.failed!=DirectCpuStatus::Ready) return false;
				if(state.coalesce) {
					for(const auto& held:state.observed) {
						if(address<held.address || (address-held.address)%sizeof(uint32_t) || address-held.address>held.Bytes().size() ||
						   words.size_bytes()>held.Bytes().size()-(address-held.address)) continue;
						std::copy_n(held.words.begin()+(address-held.address)/sizeof(uint32_t),words.size(),words.begin());
						return true;
					}
				} else if (state.observed.size()>=GpuCodeAliasLimit-1) {
					state.failed=GpuCodeRefuse("compute.projected_srt.range_limit");
					return false;
				}
				if (!state.reads.Read(address,words)) state.failed=GpuCodeRefuse("compute.projected_srt.read","address,size",{address,words.size_bytes()},nullptr,nullptr,state.reads.Status());
				if (state.failed!=DirectCpuStatus::Ready) return false;
				state.observed.push_back({address,{words.begin(),words.end()}});
				return true;
			};
			const bool materialized=IR::MaterializeResources(result->plan,projected,result->resources,result->specialization,!m_graphics.image_view_min_lod_enabled);
			if (state.failed!=DirectCpuStatus::Ready) return state.failed;
			if (!materialized) return GpuCodeRefuse("compute.projected_srt.materialize");
			const auto sealed=reads.Seal();
			if (sealed!=DirectCpuStatus::Ready) return GpuCodeRefuse("compute.projected_srt.seal","none",{},nullptr,nullptr,sealed);
			if(state.coalesce) {
				result->CoalesceProjectedReads(TRACKER_PAGE_SIZE);
				if(result->projected_reads.size()>=GpuCodeAliasLimit) return GpuCodeRefuse("compute.projected_srt.range_limit");
			}
			return DirectCpuStatus::Ready;
		};
		const auto scratch=result->plan.srt_scratch;
		GpuCodeRefusal probe{};
		DirectCpuStatus status;
		bool gpu_read=false;
		{
			GpuCodeRefusalScope scope(probe);
			DirectCpuSrtReadSet reads;
			status=prepare_projection(reads,deadline);
			gpu_read=reads.Status()==DirectCpuStatus::AccessDenied || reads.Status()==DirectCpuStatus::UnsupportedDomain;
		}
		if (!gpu_read) {
			if (status==DirectCpuStatus::Ready) return finish();
			if (probe.site) return GpuCodeRefuse(probe.site,probe.fields,probe.details,probe.literal,probe.inventory_branch,status);
			return status;
		}
		// Bound speculative admission. The dispatch still has the ordinary path if capture is busy.
		const auto limit=std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(2));
		DirectCpuSrtReadSet reads;
		status=reads.BeginGpuRead(limit,/*retry_at_packet_boundary=*/true);
		if (status!=DirectCpuStatus::Ready) return status;
		result->plan.srt_scratch=scratch;
		result->plan.srt_memo_loads=UINT32_MAX;
		result->resources={};
		result->specialization={};
		result->projected_reads.clear();
		status=prepare_projection(reads,limit);
		return status==DirectCpuStatus::Ready ? finish() : status;
#else
		return DirectCpuStatus::UnsupportedDomain;
#endif
	}
	const auto materialize=[&](DirectCpuSrtReadSet& reads) {
		auto read_runtime=runtime;
		read_runtime.userdata=&reads;
		read_runtime.read_specialization_memory=+[](void* owner,uint64_t address,std::span<uint32_t> words) { return static_cast<DirectCpuSrtReadSet*>(owner)->Read(address,words); };
		return IR::MaterializeResources(result->plan,read_runtime,result->resources,result->specialization,!m_graphics.image_view_min_lod_enabled);
	};
#if defined(__aarch64__) && defined(KYTY_FEX_GUEST)
	GpuCodeRefusalInvocation invocation;
	const auto scratch=result->plan.srt_scratch;
	bool gpu_fallback=false;
	GpuCodeRefusal probe{};DirectCpuStatus status;
	{
		GpuCodeRefusalScope scope(probe);DirectCpuSrtReadSet reads;
		const bool materialized=materialize(reads);status=reads.Status();
		gpu_fallback=status==DirectCpuStatus::AccessDenied || status==DirectCpuStatus::UnsupportedDomain;
		if (status==DirectCpuStatus::Ready) status=materialized ? reads.Seal() : DirectCpuStatus::UnsupportedDomain;
	}
	if (!gpu_fallback && status!=DirectCpuStatus::Ready) {
		if (probe.site && probe.status==status) GpuCodeRefuse(probe.site,probe.fields,probe.details,probe.literal,probe.inventory_branch,status);
		else if (status==DirectCpuStatus::UnsupportedDomain) GpuCodeRefuse("compute.srt.materializer_return","path,srt_reads,user_data,values,memory,descriptors,buffers,images,samplers,status",{0u,result->plan.srt_reads.size(),options.user_data.size(),result->plan.value_storage.size(),result->plan.memory_info.size(),result->plan.descriptor_sources.size(),result->plan.info.buffers.size(),result->plan.info.images.size(),result->plan.info.samplers.size(),uint64_t(DirectCpuStatus::UnsupportedDomain)});
		return status;
	}
	if (gpu_fallback) {
		result->plan.srt_scratch=scratch;result->plan.srt_memo_loads=UINT32_MAX;result->resources={};result->specialization={};
		DirectCpuSrtReadSet reads;
		status=reads.BeginGpuRead(std::min(deadline,std::chrono::steady_clock::now()+Libs::LibKernel::Memory::GuestStallLimit),/*retry_at_packet_boundary=*/true);
		if (status!=DirectCpuStatus::Ready) return status;
		const bool materialized=materialize(reads);
		if (reads.Status()!=DirectCpuStatus::Ready) return reads.Status();
		if (!materialized) return GpuCodeRefuse("compute.srt.materializer_return","path,srt_reads,user_data,values,memory,descriptors,buffers,images,samplers,status",{1u,result->plan.srt_reads.size(),options.user_data.size(),result->plan.value_storage.size(),result->plan.memory_info.size(),result->plan.descriptor_sources.size(),result->plan.info.buffers.size(),result->plan.info.images.size(),result->plan.info.samplers.size(),uint64_t(DirectCpuStatus::UnsupportedDomain)});
		status=reads.Seal();if (status!=DirectCpuStatus::Ready) return status;
	}
#else
	{
		DirectCpuSrtReadSet reads;const bool materialized=materialize(reads);
		if (reads.Status()!=DirectCpuStatus::Ready) return reads.Status();
		if (!materialized) return DirectCpuStatus::UnsupportedDomain;
		const auto sealed=reads.Seal();if (sealed!=DirectCpuStatus::Ready) return sealed;
	}
#endif
	return finish();
}
