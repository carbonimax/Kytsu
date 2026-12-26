std::string DescribeGuestComputeBufferFillRefusal(const ComputeCpuSnapshot& cpu) {
	// shortcut: bounded owned-state capture only; GPU ownership/footprints require separate admission.
	constexpr size_t limit=65536,footer_reserve=160;
	std::string out; out.reserve(limit);
	const char* incomplete=nullptr; size_t rows=0;
	const auto emit=[&](const char* format,auto... args) {
		std::array<char,2048> line{};
		const int length=std::snprintf(line.data(),line.size(),format,args...);
		if (length<0 || size_t(length)>=line.size()) { incomplete="line_limit"; return false; }
		if (rows>=1024 || size_t(length)>limit-footer_reserve-out.size()) { incomplete="capture_limit"; return false; }
		out.append(line.data(),size_t(length)); ++rows; return true;
	};
	const auto finish=[&] {
		std::array<char,footer_reserve> line{};
		const int length=std::snprintf(line.data(),line.size(),"COMPUTE_FILL_SNAPSHOT_END complete=%u reason=%s rows=%zu\n",unsigned(incomplete==nullptr),incomplete ? incomplete : "none",rows);
		if (length>0 && size_t(length)<line.size()) out.append(line.data(),size_t(length));
		return out;
	};
	const auto& p=cpu.plan; const auto& r=cpu.resources; const auto& s=cpu.specialization;
	if (!emit("COMPUTE_FILL_SNAPSHOT_BEGIN schema=1 reason=fill_contract shader=%llx hash=%llx code_words=%zu mode=%x local=%u,%u,%u dispatch=%u,%u,%u groups=%u,%u,%u scratch=%u address_writes=%u stage=%u srt_complete=%u resources_complete=%u user_data=%u plan_reads=%zu source_reads=%zu descriptors=%zu memory=%zu buffers=%zu images=%zu samplers=%zu snapshot_counts=%zu,%zu,%zu specialization_counts=%zu,%zu,%zu flattened=%zu captured_reads=%zu gpu_admission=NOT_RUN\n",(unsigned long long)(cpu.code ? cpu.code->guest_address : 0),(unsigned long long)(cpu.code ? cpu.code->hash : 0),cpu.code ? cpu.code->code.size() : 0,cpu.mode,cpu.local_size[0],cpu.local_size[1],cpu.local_size[2],cpu.dispatch[0],cpu.dispatch[1],cpu.dispatch[2],cpu.workgroups[0],cpu.workgroups[1],cpu.workgroups[2],cpu.scratch_dwords,unsigned(cpu.has_address_writes),unsigned(p.stage),unsigned(p.srt_plan_complete),unsigned(p.resource_tracking_complete),cpu.user_data_count,p.srt_reads.size(),p.source_reads.size(),p.descriptor_sources.size(),p.memory_info.size(),p.info.buffers.size(),p.info.images.size(),p.info.samplers.size(),r.buffers.size(),r.images.size(),r.samplers.size(),s.buffers.size(),s.images.size(),s.samplers.size(),r.flattened_srt.size(),r.specialization_reads.size())) return finish();
	if (cpu.code) { const auto& c=*cpu.code; const auto& identity=c.gpu_identity; if (!emit("COMPUTE_FILL_CODE domain=%llx identity_domain=%llx vm_generation=%llx storage=%llx storage_size=%llx direct=%u metadata_owner=%u metadata_type=%u metadata_code_bytes=%u metadata_scratch=%u\n",(unsigned long long)c.guest_domain,(unsigned long long)identity.domain,(unsigned long long)identity.vm_generation,(unsigned long long)identity.storage_address,(unsigned long long)identity.storage_size,unsigned(identity.direct.has_value()),unsigned(bool(c.metadata_owner)),unsigned(c.metadata.type),c.metadata.code_size_bytes,c.metadata.scratch_size_dwords)) return finish(); }
	if (!emit("COMPUTE_FILL_FEATURES dma=%u lds=%u gds=%u image_heap=%u bvh=%u coherent_buffers=%u buffer_int64_atomics=%u shared_int64_atomics=%u user_base=%u plan_user_count=%u\n",unsigned(p.info.uses_dma),unsigned(p.info.uses_lds),unsigned(p.info.uses_gds),unsigned(p.info.uses_image_heap),unsigned(p.info.bvh),unsigned(p.info.coherent_buffers),unsigned(p.info.buffer_int64_atomics),unsigned(p.info.shared_int64_atomics),p.user_data_base,p.user_data_count)) return finish();
	if (cpu.user_data_count>cpu.user_data.size()) { incomplete="user_data_count"; return finish(); }
	for (size_t i=0;i<cpu.user_data_count;++i) if (!emit("COMPUTE_FILL_USER index=%zu value=%x\n",i,cpu.user_data[i])) return finish();
	for (size_t i=0;i<r.user_data.size();++i) if (!emit("COMPUTE_FILL_MATERIALIZED_USER index=%zu value=%x\n",i,r.user_data[i])) return finish();
	for (size_t i=0;i<p.info.buffers.size();++i) {
		const auto& b=p.info.buffers[i];
		if (!emit("COMPUTE_FILL_BUFFER index=%zu source=%u descriptor_index=%u pc=%x max_extent=%u write_extent=%u packed_stride=%x format=%u swizzle=%x image_alias=%u read=%u written=%u atomic=%u formatted=%u scalar=%u live=%u indirect_root=%u mapping=%u search=%u null=%u\n",i,b.source,b.descriptor_index,b.first_use_pc,b.max_byte_extent,b.write_extent,b.packed_stride,unsigned(b.descriptor_format),b.descriptor_swizzle,b.image_alias,unsigned(b.read),unsigned(b.written),unsigned(b.atomic),unsigned(b.formatted),unsigned(b.scalar),unsigned(b.live),b.indirect_root,b.indirect_mapping_offset,b.indirect_search_iterations,unsigned(b.null_fallback))) return finish();
		for (size_t j=0;j<b.indirect_resources.size();++j) if (!emit("COMPUTE_FILL_INDIRECT kind=buffer index=%zu slot=%zu resource=%u\n",i,j,b.indirect_resources[j])) return finish();
	}
	for (size_t i=0;i<p.info.images.size();++i) {
		const auto& b=p.info.images[i];
		if (!emit("COMPUTE_FILL_IMAGE index=%zu source=%u descriptor_index=%u pc=%x class=%u numeric=%u dimension=%u mip_mode=%u mip_count=%u format=%u swizzle=%x read=%u written=%u atomic=%u atomic64=%u unfiltered=%u min_lod_exact=%u implicit=%u sample_min_lod=%u view_min_level=%u depth=%u cube=%u r128=%u heap=%u indirect_root=%u mapping=%u search=%u null=%u\n",i,b.source,b.descriptor_index,b.first_use_pc,unsigned(b.resource_class),unsigned(b.numeric_class),unsigned(b.dimension),unsigned(b.mip_mode),b.mip_count,unsigned(b.conversion_format),b.shader_swizzle,unsigned(b.read),unsigned(b.written),unsigned(b.atomic),unsigned(b.atomic64),unsigned(b.unfiltered_access_only),unsigned(b.min_lod_sampler_exact),unsigned(b.implicit_only),b.sample_min_lod,b.view_min_level,unsigned(b.depth_compare),unsigned(b.cube),unsigned(b.r128),unsigned(b.heap),b.indirect_root,b.indirect_mapping_offset,b.indirect_search_iterations,unsigned(b.null_fallback))) return finish();
		for (size_t j=0;j<b.indirect_resources.size();++j) if (!emit("COMPUTE_FILL_INDIRECT kind=image index=%zu slot=%zu resource=%u\n",i,j,b.indirect_resources[j])) return finish();
	}
	for (size_t i=0;i<p.info.samplers.size();++i) {
		const auto& b=p.info.samplers[i];
		if (!emit("COMPUTE_FILL_SAMPLER index=%zu source=%u pc=%x snapshot_index=%u indirect_root=%u mapping=%u search=%u point=%u depth=%u integer_border=%u gather_lod=%u\n",i,b.source,b.first_use_pc,b.snapshot_index,b.indirect_root,b.indirect_mapping_offset,b.indirect_search_iterations,unsigned(b.force_point_filtering),unsigned(b.depth_compare),unsigned(b.integer_border),unsigned(b.gather_lod))) return finish();
		for (size_t j=0;j<b.indirect_resources.size();++j) if (!emit("COMPUTE_FILL_INDIRECT kind=sampler index=%zu slot=%zu resource=%u\n",i,j,b.indirect_resources[j])) return finish();
	}
	for (size_t i=0;i<p.info.sampled_pairs.size();++i) { const auto& b=p.info.sampled_pairs[i]; if (!emit("COMPUTE_FILL_SAMPLED_PAIR index=%zu image=%u sampler=%u pc=%x\n",i,b.image,b.sampler,b.first_use_pc)) return finish(); }
	for (size_t i=0;i<p.memory_info.size();++i) {
		const auto& m=p.memory_info[i];
		if (!emit("COMPUTE_FILL_MEMORY index=%zu kind=%u resource=%u sampler=%u offset=%x secondary_offset=%x dmask=%x dwords=%u bits=%u component_index=%u component_count=%u data_format=%u number_format=%u image_flags=%x image_dimension=%u address_components=%u full_address=%u signed=%u typed=%u formatted=%u mip=%u r128=%u idxen=%u offen=%u coherent=%u planning_only=%u\n",i,unsigned(m.kind),m.resource,m.sampler,m.offset,m.secondary_offset,m.dmask,m.data_dwords,m.data_bits,m.component_index,m.component_count,m.data_format,m.number_format,m.image_sample_flags,unsigned(m.image_dimension),m.image_address_components,unsigned(m.address_is_full),unsigned(m.data_signed),unsigned(m.typed),unsigned(m.formatted),unsigned(m.image_has_mip),unsigned(m.image_r128),unsigned(m.idxen),unsigned(m.offen),unsigned(m.coherent),unsigned(m.planning_only))) return finish();
	}
	const auto descriptors=[&](const char* kind,const auto& values) {
		for (size_t i=0;i<values.size();++i) {
			const auto& d=values[i];
			if (!emit("COMPUTE_FILL_DESCRIPTOR kind=%s index=%zu count=%u words=%x,%x,%x,%x,%x,%x,%x,%x\n",kind,i,d.dword_count,d.dwords[0],d.dwords[1],d.dwords[2],d.dwords[3],d.dwords[4],d.dwords[5],d.dwords[6],d.dwords[7])) return false;
			if (d.dword_count>d.dwords.size()) { incomplete="descriptor_count"; return false; }
		}
		return true;
	};
	if (!descriptors("buffer",r.buffers) || !descriptors("image",r.images) || !descriptors("sampler",r.samplers)) return finish();
	for (size_t i=0;i<s.buffers.size();++i) { const auto& b=s.buffers[i]; if (!emit("COMPUTE_FILL_SPECIALIZATION_BUFFER index=%zu stride=%x format=%u swizzle=%x zero_stride_oob=%u scalar_empty=%u indirect_root=%u mapping=%u search=%u null=%u\n",i,b.packed_stride,unsigned(b.descriptor_format),b.descriptor_swizzle,unsigned(b.zero_stride_oob),unsigned(b.scalar_empty),b.indirect_root,b.indirect_mapping_offset,b.indirect_search_iterations,unsigned(b.null_fallback))) return finish(); }
	for (size_t i=0;i<s.images.size();++i) { const auto& b=s.images[i]; if (!emit("COMPUTE_FILL_SPECIALIZATION_IMAGE index=%zu numeric=%u dimension=%u mip_count=%u format=%u swizzle=%x indirect_root=%u mapping=%u search=%u cube=%u fmask=%u sample_min_lod=%u view_min_level=%u null=%u heap=%u\n",i,unsigned(b.numeric_class),unsigned(b.dimension),b.mip_count,unsigned(b.conversion_format),b.shader_swizzle,b.indirect_root,b.indirect_mapping_offset,b.indirect_search_iterations,unsigned(b.cube),unsigned(b.fmask),b.sample_min_lod,b.view_min_level,unsigned(b.null_fallback),unsigned(b.heap))) return finish(); }
	for (size_t i=0;i<s.samplers.size();++i) { const auto& b=s.samplers[i]; if (!emit("COMPUTE_FILL_SPECIALIZATION_SAMPLER index=%zu indirect_root=%u mapping=%u search=%u\n",i,b.indirect_root,b.indirect_mapping_offset,b.indirect_search_iterations)) return finish(); }
	for (size_t i=0;i<r.flattened_srt.size();++i) if (!emit("COMPUTE_FILL_FLAT index=%zu value=%x\n",i,r.flattened_srt[i])) return finish();
	for (size_t i=0;i<r.specialization_reads.size();++i) if (!emit("COMPUTE_FILL_READ index=%zu address=%llx bytes=%llx\n",i,(unsigned long long)r.specialization_reads[i].first,(unsigned long long)r.specialization_reads[i].second)) return finish();
	for (size_t i=0;i<p.source_reads.size();++i) if (!emit("COMPUTE_FILL_SOURCE_READ index=%zu address=%llx bytes=%llx\n",i,(unsigned long long)p.source_reads[i].first,(unsigned long long)p.source_reads[i].second)) return finish();
	for (size_t i=0;i<p.srt_reads.size();++i) if (!emit("COMPUTE_FILL_PLAN_READ index=%zu flat_offset=%u\n",i,p.srt_reads[i].flat_offset)) return finish();
	const auto& planned=p.uniform_fill; const auto& pf=planned.fill;
	if (!emit("COMPUTE_FILL_PLANNED_UNIFORM kind=%u resource=%u stride=%u,%u,%u words=%u value=%x bounded_elements=%u value_count=%u pattern_empty=%u element_count_empty=%u\n",unsigned(pf.kind),pf.resource,pf.group_stride[0],pf.group_stride[1],pf.group_stride[2],pf.words,pf.value,pf.bounded_elements,planned.value_count,unsigned(planned.pattern_size.IsEmpty()),unsigned(planned.element_count.IsEmpty()))) return finish();
	const auto& f=r.uniform_fill;
	if (!emit("COMPUTE_FILL_UNIFORM kind=%u resource=%u stride=%u,%u,%u words=%u value=%x bounded_elements=%u\n",unsigned(f.kind),f.resource,f.group_stride[0],f.group_stride[1],f.group_stride[2],f.words,f.value,f.bounded_elements)) return finish();
	return finish();
}

bool ResolveGuestComputeBufferFill(const ComputeCpuSnapshot& cpu,uint64_t& address,uint64_t& size,std::array<uint32_t,4>& values) {
	namespace IR=ShaderRecompiler::IR;
	const auto& plan=cpu.plan;
	const auto& resources=cpu.resources;
	const auto& fill=plan.uniform_fill.fill;
	if (cpu.mode!=0x61 || cpu.local_size!=std::array<uint32_t,3>{64,1,1} || cpu.scratch_dwords || cpu.has_address_writes || plan.stage!=ShaderType::Compute || !plan.srt_plan_complete || !plan.resource_tracking_complete || plan.info.uses_dma || plan.info.has_bitwise_xor || plan.info.buffers.size()!=1 || !plan.info.images.empty() || !plan.info.samplers.empty() || plan.memory_info.size()!=1 || !plan.srt_reads.empty() || !plan.source_reads.empty() || resources.buffers.size()!=1 || !resources.images.empty() || !resources.samplers.empty() || !resources.flattened_srt.empty() || !resources.specialization_reads.empty() || cpu.specialization.buffers.size()!=1 || !cpu.specialization.images.empty()) return false;
	const auto& buffer=plan.info.buffers[0];
	const auto& memory=plan.memory_info[0];
	if (buffer.read || !buffer.written || buffer.atomic || !buffer.formatted || buffer.scalar || buffer.image_alias!=IR::BufferResource::NoImageAlias || buffer.indirect_root!=IR::BufferResource::NoIndirectBuffer || !buffer.indirect_resources.empty() || cpu.specialization.buffers[0].indirect_root!=IR::BufferResource::NoIndirectBuffer) return false;
	if (memory.kind!=IR::ResourceKind::Buffer || memory.resource || memory.offset || memory.secondary_offset || memory.data_dwords!=4 || memory.data_bits!=32 || memory.address_is_full || memory.typed || !memory.formatted || memory.coherent || memory.planning_only || !memory.idxen || memory.offen) return false;
	if (fill.kind!=IR::UniformFillKind::Buffer || fill.resource || fill.words!=4 || fill.group_stride!=std::array<uint32_t,3>{64,0,0} || resources.buffers[0].dword_count!=4 || (plan.uniform_fill.value_count!=1 && plan.uniform_fill.value_count!=4) || cpu.user_data_count>cpu.user_data.size() || resources.user_data.size()!=cpu.user_data_count || !std::equal(resources.user_data.begin(),resources.user_data.end(),cpu.user_data.begin())) return false;
	std::array<uint32_t,4> pattern{};
	for (size_t i=0;i<4;++i) if (!IR::WalkedValue(plan,plan.uniform_fill.values[plan.uniform_fill.value_count==1 ? 0 : i],pattern[i])) return false;
    uint32_t words=4,elements=0;
    if ((!plan.uniform_fill.pattern_size.IsEmpty() && (!IR::WalkedValue(plan,plan.uniform_fill.pattern_size,words) || words!=4)) || (!plan.uniform_fill.element_count.IsEmpty() && (!IR::WalkedValue(plan,plan.uniform_fill.element_count,elements) || !elements))) return false;
    const bool uniform=std::all_of(pattern.begin(),pattern.end(),[&](auto word){return word==pattern[0];});
    auto expected=fill; expected.value=pattern[0]; expected.bounded_elements=elements;
    if (uniform ? resources.uniform_fill!=expected : resources.uniform_fill!=IR::UniformFill{}) return false;
	const auto descriptor=DecodeNativeDescriptor<ShaderBufferResource>(resources.buffers[0]);
	const auto bytes=descriptor.GetSize();
	if (descriptor.Base48()%4 || !descriptor.Base48() || descriptor.Stride()!=16 || descriptor.Format()!=Prospero::BufferFormat::k32_32_32_32UInt || descriptor.SwizzleEnabled() || descriptor.IndexStride() || descriptor.AddTid() || descriptor.DstSelX()!=4 || descriptor.DstSelY()!=5 || descriptor.DstSelZ()!=6 || descriptor.DstSelW()!=7 || !bytes || bytes>LibKernel::Memory::DirectGpuWriteSpanLimit || !Common::GuestMemory::Valid(descriptor.Base48(),bytes)) return false;
	if ((elements && elements!=descriptor.NumRecords()) || cpu.dispatch[0]%64 || cpu.dispatch[1]!=1 || cpu.dispatch[2]!=1 || cpu.dispatch[0]!=descriptor.NumRecords() || cpu.workgroups!=std::array<uint32_t,3>{cpu.dispatch[0]/64,1,1}) return false;
	address=descriptor.Base48(); size=bytes; values=pattern;
	return true;
}
LibKernel::Memory::DirectCpuStatus RenderContext::ExecuteGuestComputeBufferFill(const ComputeCpuSnapshot& cpu) {
	using namespace LibKernel::Memory;
	uint64_t address=0,size=0;
	std::array<uint32_t,4> values{};
	if (!cpu.code || !ComputeCodeSnapshotCurrent(*cpu.code)) return DirectCpuStatus::UnsupportedDomain;
	if (!ResolveGuestComputeBufferFill(cpu,address,size,values)) {
		const auto diagnostic=DescribeGuestComputeBufferFillRefusal(cpu);
		std::fputs(diagnostic.c_str(),stderr); std::fflush(stderr);
		return DirectCpuStatus::UnsupportedDomain;
	}
	if (!m_gpu || !GuestGpu::IsGpuThread() || CommandScheduler::InDeferredOperation() || !m_command_scheduler.Active()) return DirectCpuStatus::CoherenceUnavailable;
	DirectCpuLease target;
	auto status=AcquireDirectGpuWriteSpan(address,size,target);
	if (status!=DirectCpuStatus::Ready) return status;
	status=PrepareDirectCpu(target);
	if (status!=DirectCpuStatus::Ready) return status;
	Buffer result(m_graphics,m_command_scheduler,MemoryUsage::Download,0,vk::BufferUsageFlagBits::eTransferDst|vk::BufferUsageFlagBits::eTransferSrc,size);
	if (result.Mapped().size()<size) return DirectCpuStatus::CoherenceUnavailable;
	if (std::all_of(values.begin(),values.end(),[&](auto word) { return word==values[0]; })) result.Fill(0,size,values[0]);
	else {
		for (size_t i=0;i<4;++i) result.Fill(i*4,4,values[i]);
		for (uint64_t filled=16;filled<size;) {
			const auto count=std::min(filled,size-filled);
			result.CopyFrom(m_command_scheduler.Current(),result,0,filled,count);
			filled+=count;
		}
	}
	vk::BufferMemoryBarrier host{};
	host.srcAccessMask=vk::AccessFlagBits::eTransferWrite; host.dstAccessMask=vk::AccessFlagBits::eHostRead;
	host.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED; host.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
	host.buffer=result.Handle(); host.offset=0; host.size=size;
	m_command_scheduler.Current().Handle().pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,vk::PipelineStageFlagBits::eHost,{},0,nullptr,1,&host,0,nullptr);
	status=WaitDirectCpuWriteCompletion(target);
	if (status!=DirectCpuStatus::Ready) EXIT("GUEST_FILL_RETIREMENT_REFUSED status=%u\n",unsigned(status));
	result.Invalidate(0,size);
	status=target.PublishGpuWriteSpan(result.Mapped().first(size));
	if (status!=DirectCpuStatus::Ready) EXIT("GUEST_FILL_PUBLICATION_REFUSED status=%u\n",unsigned(status));
	return DirectCpuStatus::Ready;
}
