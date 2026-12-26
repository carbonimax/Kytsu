static const char* AgcDefaultsImage(bool internal,const void* source,uint64_t guest,std::array<uint8_t,0x4000>* image) {
	const auto* canonical=internal ? get_internal_register_defaults(13) : get_public_register_defaults(13);
	if (!source || source!=canonical) return internal ? "AGC_INTERNAL_DEFAULTS_SOURCE" : "AGC_DEFAULTS_SOURCE";
	std::lock_guard lock(g_register_defaults_mutex);
	const auto& compact=internal ? *g_agc_internal_reg_defaults_by_version[13] : *g_agc_public_reg_defaults_by_version[13];
	const ShaderRegister* regs[]={compact.tbl0_regs,compact.tbl1_regs,compact.tbl2_regs,compact.tbl3_regs};
	const uint16_t* offsets[]={compact.tbl0_pointer_offsets,compact.tbl1_pointer_offsets,compact.tbl2_pointer_offsets,compact.tbl3_pointer_offsets};
	ShaderRegister** tables[]={canonical->tbl0,canonical->tbl1,canonical->tbl2,canonical->tbl3};
	const uint32_t counts[]={compact.tbl0_register_count,compact.tbl1_register_count,compact.tbl2_register_count,compact.tbl3_register_count};
	const uint32_t pointers[]={compact.tbl0_pointer_count,compact.tbl1_pointer_count,compact.tbl2_pointer_count,compact.tbl3_pointer_count};
	const uint32_t canonical_counts[]={canonical->tbl0_register_count,canonical->tbl1_register_count,canonical->tbl2_register_count,canonical->tbl3_register_count};
	std::array<uint64_t,4> table_at{},regs_at{};
	uint64_t bytes=0x40;
	for (size_t i=0;i<4;++i) {
		if (counts[i]!=canonical_counts[i] || (counts[i] && !regs[i]) || (pointers[i] && (!offsets[i] || !tables[i]))) return "AGC_DEFAULTS_SOURCE_LAYOUT";
		table_at[i]=bytes; bytes+=uint64_t(pointers[i])*8;
		for (uint32_t j=0;j<pointers[i];++j) if (offsets[i][j]>=counts[i] || tables[i][j]!=regs[i]+offsets[i][j]) return "AGC_DEFAULTS_SOURCE_LAYOUT";
	}
	for (size_t i=0;i<4;++i) { regs_at[i]=bytes; bytes+=uint64_t(counts[i])*sizeof(ShaderRegister); }
	const auto types_at=bytes;
	bytes+=uint64_t(compact.count)*12;
	if (bytes>0x4000 || !compact.types || canonical->types!=compact.types || canonical->count!=compact.count) return "AGC_DEFAULTS_SOURCE_LAYOUT";
	if (!image) return nullptr;
	if (!guest || guest%0x4000 || !Common::GuestMemory::Valid(guest,image->size())) return "AGC_DEFAULTS_STORAGE";
	image->fill(0);
	const auto put=[&](size_t at,const auto& value) { std::memcpy(image->data()+at,&value,sizeof(value)); };
	for (size_t i=0;i<4;++i) {
		if (pointers[i]) put(i*8,guest+table_at[i]);
		put(0x20+i*4,counts[i]);
		for (uint32_t j=0;j<pointers[i];++j) put(table_at[i]+j*8,guest+regs_at[i]+uint64_t(offsets[i][j])*sizeof(ShaderRegister));
		if (counts[i]) std::memcpy(image->data()+regs_at[i],regs[i],uint64_t(counts[i])*sizeof(ShaderRegister));
	}
	put(0x30,guest+types_at); put(0x38,compact.count);
	std::memcpy(image->data()+types_at,compact.types,uint64_t(compact.count)*12);
	return nullptr;
}
const char* AgcRegisterDefaultsPublic13Image(const void* source,uint64_t guest,std::array<uint8_t,0x4000>* image) { return AgcDefaultsImage(false,source,guest,image); }
const char* AgcRegisterDefaultsInternal13Image(const void* source,uint64_t guest,std::array<uint8_t,0x4000>* image) { return AgcDefaultsImage(true,source,guest,image); }
const char* AgcCreateShaderGuest(uint64_t dst,uint64_t header,uint64_t code,GuestRangeFn map,int* result) {
	if (!Common::GuestMemory::FexDomain()) return "AGC_CREATE_SHADER_UNBIASED";
	if (!dst || !header || !code) return "AGC_CREATE_SHADER_NULL";
	uint64_t dst_host=0,header_host=0;
	if (!map(dst,sizeof(uint64_t),true,&dst_host) || !map(header,sizeof(Shader),true,&header_host)) return "AGC_CREATE_SHADER_MEMORY";
	Shader image{};
	std::memcpy(&image,reinterpret_cast<const void*>(header_host),sizeof(image));
	if (image.file_header!=0x34333231 || image.version!=0x18) return "AGC_CREATE_SHADER_HEADER";
	// Registration owns metadata only; GPU_READ code is read later under capture authority.
	if ((code&0xffff0000000000ffull) || !image.shader_size || image.shader_size%4 || !Common::GuestMemory::Valid(code,image.shader_size)) return "AGC_CREATE_SHADER_CODE";
	const auto relative=[&](const volatile void* value,size_t offset) { return value ? reinterpret_cast<uint64_t>(value)+header+offset : 0; };
	const auto cx=relative(image.cx_registers,offsetof(Shader,cx_registers)),sh=relative(image.sh_registers,offsetof(Shader,sh_registers));
	const auto users=relative(image.user_data,offsetof(Shader,user_data)),inputs=relative(image.input_semantics,offsetof(Shader,input_semantics));
	const auto outputs=relative(image.output_semantics,offsetof(Shader,output_semantics)),specials=relative(image.specials,offsetof(Shader,specials));
	uint64_t sh_host=0,cx_host=0,inputs_host=0,users_host=0;
	if (sh && image.num_sh_registers && !map(sh,uint64_t(image.num_sh_registers)*sizeof(ShaderRegister),true,&sh_host)) return "AGC_CREATE_SHADER_REGISTERS";
	if (cx && image.num_cx_registers && !map(cx,uint64_t(image.num_cx_registers)*sizeof(ShaderRegister),false,&cx_host)) return "AGC_CREATE_SHADER_REGISTERS";
	if (image.num_input_semantics && !map(inputs,uint64_t(image.num_input_semantics)*sizeof(ShaderSemantic),false,&inputs_host)) return "AGC_CREATE_SHADER_SEMANTICS";
	ShaderUserData view{};
	std::array<uint64_t,5> nested{};
	if (users) {
		if (!map(users,sizeof(view),true,&users_host)) return "AGC_CREATE_SHADER_USER_DATA";
		std::memcpy(&view,reinterpret_cast<const void*>(users_host),sizeof(view));
		const auto relocate=[&](const void* value,size_t offset) { return value ? reinterpret_cast<uint64_t>(value)+users+offset : 0; };
		nested[0]=relocate(view.direct_resource_offset,offsetof(ShaderUserData,direct_resource_offset));
		uint64_t host=0;
		if (view.direct_resource_count && !map(nested[0],uint64_t(view.direct_resource_count)*sizeof(uint16_t),false,&host)) return "AGC_CREATE_SHADER_DIRECT_RESOURCES";
		view.direct_resource_offset=reinterpret_cast<uint16_t*>(host);
		for (size_t i=0;i<4;++i) {
			nested[i+1]=relocate(view.sharp_resource_offset[i],offsetof(ShaderUserData,sharp_resource_offset)+i*sizeof(void*));
			host=0;
			if (view.sharp_resource_count[i] && !map(nested[i+1],uint64_t(view.sharp_resource_count[i])*sizeof(ShaderSharp),false,&host)) return "AGC_CREATE_SHADER_SHARP_RESOURCES";
			view.sharp_resource_offset[i]=reinterpret_cast<ShaderSharp*>(host);
		}
	}
	std::vector<ShaderRegister> patched(image.num_sh_registers);
	if (sh_host) std::memcpy(patched.data(),reinterpret_cast<const void*>(sh_host),patched.size()*sizeof(ShaderRegister));
	*result=patch_program_address_register(sh_host ? patched.data() : nullptr,image.num_sh_registers,image.type,code);
	if (*result!=OK) return nullptr;
	ShaderMappedData metadata{};
	metadata.type=static_cast<Prospero::ShaderBinaryType>(image.type); metadata.user_data=users ? &view : nullptr;
	metadata.input_semantics=reinterpret_cast<ShaderSemantic*>(inputs_host); metadata.num_input_semantics=image.num_input_semantics;
	metadata.code_size_bytes=image.shader_size; metadata.scratch_size_dwords=image.scratch_size_dw_per_thread;
	metadata.cx_registers=reinterpret_cast<ShaderRegister*>(cx_host); metadata.num_cx_registers=cx_host ? image.num_cx_registers : 0;
	metadata.sh_registers=patched.data(); metadata.num_sh_registers=image.num_sh_registers;
	ShaderMapUserData(code,metadata);
	image.cx_registers=reinterpret_cast<ShaderRegister*>(cx); image.sh_registers=reinterpret_cast<ShaderRegister*>(sh);
	image.user_data=reinterpret_cast<ShaderUserData*>(users); image.specials=reinterpret_cast<ShaderSpecialRegs*>(specials);
	image.input_semantics=reinterpret_cast<ShaderSemantic*>(inputs); image.output_semantics=reinterpret_cast<ShaderSemantic*>(outputs);
	image.code=reinterpret_cast<const volatile void*>(code);
	if (users) {
		view.direct_resource_offset=reinterpret_cast<uint16_t*>(nested[0]);
		for (size_t i=0;i<4;++i) view.sharp_resource_offset[i]=reinterpret_cast<ShaderSharp*>(nested[i+1]);
		std::memcpy(reinterpret_cast<void*>(users_host),&view,sizeof(view));
	}
	std::memcpy(reinterpret_cast<void*>(sh_host),patched.data(),patched.size()*sizeof(ShaderRegister));
	std::memcpy(reinterpret_cast<void*>(header_host),&image,sizeof(image));
	std::memcpy(reinterpret_cast<void*>(dst_host),&header,sizeof(header));
	return nullptr;
}
bool GuestCommandBufferMap::OverlapsGrowthReturnCell(uint64_t address,uint64_t size) const {
#if defined(KYTY_FEX_GUEST)
	if (growth && growth->return_cell) {
		const auto cell=growth->return_cell;
		if (address<cell+8 && cell<address+size) return true;
		const LibKernel::Memory::FiberProtectedRange range{cell,8,"agc_grow_return_cell"};
		return LibKernel::Memory::DirectAliasEntry(address,size,&range,1)!=-1;
	}
#else
	(void)address;
	(void)size;
#endif
	return false;
}
bool GuestCommandBufferMap::operator()(uint64_t address,uint64_t size,bool write,uint64_t* host) const {
	return !(write && OverlapsGrowthReturnCell(address,size)) && range(address,size,write,host);
}

static constexpr uint32_t AgcGuestGrowMinimum(uint64_t dwords,uint32_t reserved) {
	return dwords && dwords<=UINT32_MAX-reserved ? uint32_t(dwords)+reserved : 0;
}
static_assert(AgcGuestGrowMinimum(13,2)==15 && AgcGuestGrowMinimum(1,UINT32_MAX)==0);

static const char* AgcGuestGrow(GuestCommandBufferGrowth* growth,const CommandBuffer& image,uint64_t buffer,uint64_t dwords,uint64_t available,bool enough,std::span<const std::byte> slots={},std::span<const std::byte> data={}) try {
	if (!growth) return nullptr;
	const auto input_size=slots.size()+data.size();
	if (growth->return_cell) {
		if (growth->buffer!=buffer || growth->dwords!=dwords || growth->inputs.size()!=input_size ||
		    !std::equal(slots.begin(),slots.end(),growth->inputs.begin()) ||
		    !std::equal(data.begin(),data.end(),growth->inputs.begin()+slots.size())) return "AGC_GUEST_GROW_INPUT_CHANGED";
		return available<dwords ? "AGC_GUEST_GROW_INSUFFICIENT" : nullptr;
	}
	if (enough || !image.callback) return nullptr;
	const auto minimum=AgcGuestGrowMinimum(dwords,image.reserved_dw);
	if (!minimum) return nullptr;
	growth->inputs.resize(input_size);
	if (!slots.empty()) std::memcpy(growth->inputs.data(),slots.data(),slots.size());
	if (!data.empty()) std::memcpy(growth->inputs.data()+slots.size(),data.data(),data.size());
	growth->buffer=buffer;
	growth->entry=reinterpret_cast<uint64_t>(image.callback);
	growth->user_data=reinterpret_cast<uint64_t>(image.user_data);
	growth->minimum_dw=minimum;
	growth->dwords=uint32_t(dwords);
	return nullptr;
} catch (const std::bad_alloc&) {
	return "AGC_GUEST_GROW_EXCEPTION";
}

// The encoder writes a local packet after the guest capacity and output ranges are checked.
template <bool NullOnExhaustion=false,typename Outputs,typename Encode>
static const char* AgcGuestPacket(uint64_t buffer,uint64_t dwords,GuestCommandBufferMap map,Outputs outputs,uint64_t* result,Encode encode,std::span<const std::byte> slots={},std::span<const std::byte> data={}) {
	static_assert(sizeof(CommandBuffer)==56 && offsetof(CommandBuffer,cursor_up)==16);
	if (!buffer) return "AGC_GUEST_NULL_BUFFER";
	uint64_t host=0;
	if (const char* error=map.Check(buffer,sizeof(CommandBuffer))) return error;
	if (buffer%8 || !map(buffer,sizeof(CommandBuffer),false,&host)) return "AGC_GUEST_HEADER";
	CommandBuffer image{};
	std::memcpy(&image,reinterpret_cast<const void*>(host),sizeof(image));
	const auto bottom=reinterpret_cast<uint64_t>(image.bottom),top=reinterpret_cast<uint64_t>(image.top),up=reinterpret_cast<uint64_t>(image.cursor_up),down=reinterpret_cast<uint64_t>(image.cursor_down);
	if (!bottom || (bottom|top|up|down)%4 || bottom>up || up>down || down>top || top>Common::GuestMemory::Domain) return "AGC_GUEST_CURSORS";
	const auto distance=(down-up)/4;
	const auto available=distance<=image.reserved_dw ? 0 : distance-image.reserved_dw;
	if (!dwords || dwords>0x100000) return image.callback ? "AGC_GUEST_GROW_CALLBACK_UNQUALIFIED" : "AGC_GUEST_CAPACITY";
	const bool enough=dwords<=available;
	if (map.growth && (map.growth->return_cell || (!enough && image.callback))) {
		if (const char* error=AgcGuestGrow(map.growth,image,buffer,dwords,available,enough,slots,data)) return error;
	}
	if (!enough) {
		if (image.callback) return map.growth && map.growth->entry ? nullptr : "AGC_GUEST_GROW_CALLBACK_UNQUALIFIED";
		if constexpr (NullOnExhaustion) { *result=0; return nullptr; }
		return "AGC_GUEST_CAPACITY";
	}
	if constexpr (std::is_pointer_v<Outputs>) { if (!outputs) return "AGC_GUEST_OUTPUT_AUTHORITY"; }
	if (const char* error=map.Check(up,dwords*4)) return error;
	if (const auto* error=outputs(buffer,up,dwords*4)) return error;
	uint64_t packet_host=0,cursor_host=0;
	if (!map(up,dwords*4,true,&packet_host) || !map(buffer+16,8,true,&cursor_host)) return "AGC_GUEST_OUTPUT";
	std::vector<uint32_t> packet(size_t(dwords)+2,0xa5a5a5a5u);
	auto* start=packet.data()+1;
	CommandBuffer local{start,start+dwords,start,start+dwords,nullptr,nullptr,0};
	if (encode(local)!=start || local.cursor_up!=start+dwords || packet.front()!=0xa5a5a5a5u || packet.back()!=0xa5a5a5a5u) return "AGC_GUEST_NATIVE_RESULT";
	const auto next=up+dwords*4;
	std::memcpy(reinterpret_cast<void*>(packet_host),start,dwords*4);
	std::memcpy(reinterpret_cast<void*>(cursor_host),&next,8);
	*result=up;
	return nullptr;
}
const char* AgcCbNopGuest(uint64_t buffer,uint32_t count,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	if (!count) { *result=0; return nullptr; }
	// Native keeps the payload supplied by the callback and encodes a 14-bit length, so growth stays refused.
	map.growth=nullptr;
	return AgcGuestPacket(buffer,count,map,outputs,result,[&](auto& local) { std::fill_n(local.cursor_up,count,0u); return AgcCbNop(&local,count); });
}
const char* AgcCbDispatchGuest(uint64_t buffer,uint32_t x,uint32_t y,uint32_t z,uint32_t modifier,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,AgcCbDispatchGetSize()/4,map,outputs,result,[&](auto& local) { return AgcCbDispatch(&local,x,y,z,modifier); });
}
const char* AgcDcbContextStateOpGuest(uint64_t buffer,uint32_t operation,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	if (operation>3) return "AGC_CONTEXT_STATE_OP_OPERATION";
	if (operation!=uint32_t(ContextStateOperation::Clear)) map.growth=nullptr;
	return AgcGuestPacket(buffer,AgcDcbContextStateOpGetSize(operation)/4,map,outputs,result,[&](auto& local) { return AgcDcbContextStateOp(&local,operation); });
}
const char* AgcDcbDrawIndexAutoGuest(uint64_t buffer,uint32_t count,uint64_t modifier,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,AgcDcbDrawIndexAutoGetSize()/4,map,outputs,result,[&](auto& local) { return AgcDcbDrawIndexAuto(&local,count,modifier); });
}
const char* AgcDcbDrawIndexOffsetGuest(uint64_t buffer,uint32_t offset,uint32_t count,uint64_t modifier,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,AgcDcbDrawIndexOffsetGetSize()/4,map,outputs,result,[&](auto& local) { return AgcDcbDrawIndexOffset(&local,offset,count,modifier); });
}
#if defined(KYTY_FEX_GUEST)
const char* AgcDcbDrawIndexGuest(uint64_t buffer,uint32_t count,uint64_t index_address,uint64_t modifier,GuestCommandBufferMap map,const std::function<const char*(uint64_t,uint64_t,uint64_t)>& outputs,uint64_t* result) {
	static_assert(std::is_same_v<decltype(&AgcDcbDrawIndex),uint32_t* (KYTY_SYSV_ABI *)(CommandBuffer*,uint32_t,const volatile void*,uint64_t)>);
	// The CP resolves the element width and leases the range when it consumes the packet.
	if (!index_address || index_address%2 || !Common::GuestMemory::Valid(index_address,std::max(count,1u))) return "AGC_DRAW_INDEX_ADDRESS";
	if (!outputs) return "AGC_GUEST_OUTPUT_AUTHORITY";
	return AgcGuestPacket(buffer,AgcDcbDrawIndexGetSize()/4,map,std::cref(outputs),result,[&](auto& local) { return AgcDcbDrawIndex(&local,count,reinterpret_cast<const volatile void*>(index_address),modifier); });
}
#endif
const char* AgcDcbSetIndexBufferGuest(uint64_t buffer,uint64_t address,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,3,map,outputs,result,[&](auto& local) { return AgcDcbSetIndexBuffer(&local,address); });
}
const char* AgcDcbSetIndexCountGuest(uint64_t buffer,uint32_t count,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,2,map,outputs,result,[&](auto& local) { return AgcDcbSetIndexCount(&local,count); });
}
const char* AgcDcbSetNumInstancesGuest(uint64_t buffer,uint32_t count,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,AgcDcbSetNumInstancesGetSize()/4,map,outputs,result,[&](auto& local) { return AgcDcbSetNumInstances(&local,count); });
}
const char* AgcDcbSetBaseIndirectArgsGuest(uint64_t buffer,uint32_t shader_type,const volatile void* address,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,4,map,outputs,result,[&](auto& local) { return AgcDcbSetBaseIndirectArgs(&local,shader_type,address); });
}
#if defined(KYTY_FEX_GUEST)
const char* AgcDcbDrawIndirectGuest(uint64_t buffer,uint32_t offset,uint64_t modifier,GuestCommandBufferMap map,const std::function<const char*(uint64_t,uint64_t,uint64_t)>& outputs,uint64_t* result) try {
	if ((offset&3u) || decode_indirect_modifier_patch_offsets(modifier,false)!=0x0000028000000280ull) return "AGC_DRAW_INDIRECT_SHAPE";
	return AgcGuestPacket(buffer,5,map,std::cref(outputs),result,[&](auto& local) { return AgcDcbDrawIndirect(&local,offset,modifier); });
} catch(const std::bad_alloc&) {
	return "AGC_DRAW_INDIRECT_ALLOC";
}
#endif
const char* AgcDcbDrawIndexIndirectGuest(uint64_t buffer,uint32_t offset,uint64_t modifier,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,5,map,outputs,result,[&](auto& local) { return AgcDcbDrawIndexIndirect(&local,offset,modifier); });
}
const char* AgcDcbDispatchIndirectGuest(uint64_t buffer,uint32_t offset,uint32_t flags,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,AgcDcbDispatchIndirectGetSize()/4,map,outputs,result,[&](auto& local) { return AgcDcbDispatchIndirect(&local,offset,flags); });
}
const char* AgcAcbDispatchIndirectGuest(uint64_t buffer,uint64_t address,uint32_t flags,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	const auto* args=reinterpret_cast<const volatile void*>(address);
	if (!buffer) { *result=reinterpret_cast<uint64_t>(AgcAcbDispatchIndirect(nullptr,args,flags)); return nullptr; }
	return AgcGuestPacket<true>(buffer,4,map,outputs,result,[&](auto& local) { return AgcAcbDispatchIndirect(&local,args,flags); });
}
const char* AgcDcbEventWriteGuest(uint64_t buffer,uint8_t event,uint64_t address,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	if (event>0x3f || event==0x38u) return "AGC_EVENT_WRITE_ADDRESSED_UNQUALIFIED";
	const uint64_t destination=event==0x39u ? address&~uint64_t(7) : 0;
	if (event==0x39u && (!destination || !Common::GuestMemory::Valid(destination,LibKernel::Memory::DirectPm4OcclusionSpan))) return "AGC_EVENT_WRITE_OCCLUSION_RANGE";
	if (destination && map.OverlapsGrowthReturnCell(destination,LibKernel::Memory::DirectPm4OcclusionSpan)) return "AGC_GUEST_GROW_RETURN_CELL";
	return AgcGuestPacket(buffer,AgcDcbEventWriteGetSize(event)/4,map,outputs,result,[&](auto& local) { return AgcDcbEventWrite(&local,event,reinterpret_cast<const volatile void*>(destination)); });
}
const char* AgcAcbEventWriteGuest(uint64_t buffer,uint8_t event,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,2,map,outputs,result,[&](auto& local) { return AgcAcbEventWrite(&local,event,nullptr); });
}
const char* AgcAcbAcquireMemGuest(uint64_t buffer,uint32_t gcr,uint64_t base,uint64_t size,uint32_t poll,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,AgcAcbAcquireMemGetSize()/4,map,outputs,result,[&](auto& local) { return AgcAcbAcquireMem(&local,gcr,reinterpret_cast<const volatile void*>(base),size,poll); });
}
const char* AgcAcbOrDcbResetQueueGuest(bool acb,uint64_t buffer,uint32_t op,uint32_t state,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	if (op & (acb ? ~0x1c2u : ~0xfffu)) return "AGC_RESET_QUEUE_OPERATION";
	// The biased command processor accepts the two-dword reset packets. Native reserves and consumes more, so growth stays refused.
	map.growth=nullptr;
	return AgcGuestPacket(buffer,2,map,outputs,result,[&](auto& local) {
		auto* cmd=local.AllocateDW(2);
		cmd[0]=acb ? KYTY_PM4(2,Pm4::IT_NOP,Pm4::R_DISPATCH_RESET) : KYTY_PM4(2,Pm4::IT_CLEAR_STATE,0);
		cmd[1]=acb ? 0 : state&0xfu;
		return cmd;
	});
}
const char* AgcDcbWaitUntilSafeForRenderingGuest(uint64_t buffer,uint32_t handle,uint32_t index,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,7,map,outputs,result,[&](auto& local) {
		auto* cmd=local.AllocateDW(7);
		cmd[0]=KYTY_PM4(7,Pm4::IT_NOP,Pm4::R_WAIT_FLIP_DONE);
		cmd[1]=handle;
		cmd[2]=index;
		std::fill_n(cmd+3,4,0u);
		return cmd;
	});
}
const char* AgcDcbStallCommandBufferParserGuest(uint64_t buffer,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,2,map,outputs,result,[&](auto& local) { return AgcDcbStallCommandBufferParser(&local); });
}
const char* AgcUnknownKRzWekV120Guest(uint64_t buffer, uint32_t arg1, uint32_t arg2, uint32_t arg3, GuestCommandBufferMap map, GuestPacketOutputsFn outputs, uint64_t* result) {
	static_assert(sizeof(CommandBuffer) == 56 && alignof(CommandBuffer) == 8 && offsetof(CommandBuffer, bottom) == 0 && offsetof(CommandBuffer, top) == 8 && offsetof(CommandBuffer, cursor_up) == 16 && offsetof(CommandBuffer, cursor_down) == 24 && offsetof(CommandBuffer, callback) == 32 && offsetof(CommandBuffer, user_data) == 40 && offsetof(CommandBuffer, reserved_dw) == 48);
	if (buffer == 0) {
		*result = reinterpret_cast<uint64_t>(AgcDcbSetIndexSize_0600(nullptr, arg1, arg2, arg3));
		return nullptr;
	}
	uint64_t header_host = 0;
	if (const char* error=map.Check(buffer,sizeof(CommandBuffer))) return error;
	if (buffer % 8 != 0 || !map(buffer, sizeof(CommandBuffer), false, &header_host)) return "AGC_UNKNOWN_KRZ_HEADER";
	CommandBuffer guest {};
	std::memcpy(&guest, reinterpret_cast<const void*>(header_host), sizeof(guest));
	const uint64_t bottom = reinterpret_cast<uint64_t>(guest.bottom), top = reinterpret_cast<uint64_t>(guest.top), up = reinterpret_cast<uint64_t>(guest.cursor_up), down = reinterpret_cast<uint64_t>(guest.cursor_down);
	if (bottom == 0 || bottom % 4 != 0 || top % 4 != 0 || up % 4 != 0 || down % 4 != 0 || bottom > up || up > down || down > top || top > Common::GuestMemory::Domain) return "AGC_UNKNOWN_KRZ_CURSORS";
	const uint64_t distance = (down - up) / 4;
	const uint64_t available = distance <= guest.reserved_dw ? 0 : distance - guest.reserved_dw;
	const bool enough = available >= 3;
	if (const char* error=AgcGuestGrow(map.growth,guest,buffer,3,available,enough)) return error;
	if (!enough && guest.callback) return map.growth && map.growth->entry ? nullptr : "AGC_UNKNOWN_KRZ_GROW_CALLBACK_UNQUALIFIED";
	std::array<uint32_t, 3> packet {};
	// Guest capacity was checked with integers; native sees only the exact local packet allocation.
	CommandBuffer local {packet.data(), packet.data() + 3, packet.data(), packet.data() + (enough ? 3 : 0), nullptr, nullptr, 0};
	uint64_t cursor_host = 0, packet_host = 0;
	if (enough) {
		if (outputs == nullptr) return "AGC_GUEST_OUTPUT_AUTHORITY";
		if (const char* error=map.Check(up,sizeof(packet))) return error;
		if (const char* error = outputs(buffer, up, sizeof(packet))) return error;
		if (!map(buffer + offsetof(CommandBuffer, cursor_up), 8, true, &cursor_host) || !map(up, sizeof(packet), true, &packet_host)) return "AGC_UNKNOWN_KRZ_OUTPUT";
	}
	auto* native_result = AgcDcbSetIndexSize_0600(&local, arg1, arg2, arg3);
	if (!enough) {
		if (native_result != nullptr || local.cursor_up != packet.data()) return "AGC_UNKNOWN_KRZ_NATIVE_RESULT";
		*result = 0;
		return nullptr;
	}
	if (native_result != packet.data() || local.cursor_up != packet.data() + 3) return "AGC_UNKNOWN_KRZ_NATIVE_RESULT";
	const uint64_t next = up + sizeof(packet);
	std::memcpy(reinterpret_cast<void*>(packet_host), packet.data(), sizeof(packet));
	std::memcpy(reinterpret_cast<void*>(cursor_host), &next, sizeof(next));
	*result = up;
	return nullptr;
}

const char* AgcDcbPopMarkerGuest(uint64_t buffer,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	return AgcGuestPacket(buffer,2,map,outputs,result,[&](auto& local) { return AgcDcbPopMarker(&local); });
}
const char* AgcDcbSetFlipCursorGuest(const std::array<uint8_t,56>& snapshot,uint64_t* cursor) {
	CommandBuffer image{}; std::memcpy(&image,snapshot.data(),sizeof(image));
	const auto bottom=reinterpret_cast<uint64_t>(image.bottom),top=reinterpret_cast<uint64_t>(image.top),up=reinterpret_cast<uint64_t>(image.cursor_up),down=reinterpret_cast<uint64_t>(image.cursor_down);
	if (!bottom || (bottom|top|up|down)%4 || bottom>up || up>down || down>top || top>Common::GuestMemory::Domain) return "AGC_SET_FLIP_CURSORS";
	if ((down-up)/4<uint64_t(image.reserved_dw)+6) return image.callback ? "AGC_SET_FLIP_GROW_CALLBACK_UNQUALIFIED" : "AGC_SET_FLIP_CAPACITY";
	*cursor=up;
	return nullptr;
}
const char* AgcDcbSetFlipGuest(uint64_t buffer,uint32_t handle,int32_t index,uint32_t mode,int64_t arg,GuestRangeFn map,uint64_t* result) {
	uint64_t header_host=0,packet_host=0,cursor_host=0,up=0;
	std::array<uint8_t,56> snapshot{};
	if (!map(buffer,snapshot.size(),false,&header_host)) return "AGC_SET_FLIP_HEADER";
	std::memcpy(snapshot.data(),reinterpret_cast<const void*>(header_host),snapshot.size());
	if (const auto* error=AgcDcbSetFlipCursorGuest(snapshot,&up)) return error;
	// No overflow: up+24 <= top <= Domain, and buffer+56 is a mapped interval.
	if (up<buffer+snapshot.size() && buffer<up+24) return "AGC_SET_FLIP_HEADER_ALIAS";
	if (!map(up,24,true,&packet_host) || !map(buffer+16,8,true,&cursor_host)) return "AGC_SET_FLIP_OUTPUT";
	const std::array<uint32_t,6> packet{KYTY_PM4(6,Pm4::IT_NOP,Pm4::R_FLIP),handle,uint32_t(index),mode,
	                                    uint32_t(arg),uint32_t(uint64_t(arg)>>32)};
	const uint64_t next=up+24;
	std::memcpy(reinterpret_cast<void*>(packet_host),packet.data(),24);
	std::memcpy(reinterpret_cast<void*>(cursor_host),&next,8);
	*result=up;
	return nullptr;
}
template <size_t Count>
static const char* AgcGuestStack(uint64_t address,GuestCommandBufferMap map,std::array<uint64_t,Count>& slots) {
	uint64_t host=0;
	if (!map(address,sizeof(slots),false,&host)) return "AGC_GUEST_STACK";
	std::memcpy(slots.data(),reinterpret_cast<const void*>(host),sizeof(slots));
	return nullptr;
}
const char* AgcDcbAcquireMemGuest(const uint64_t (&gp)[6],uint64_t stack_args,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	std::array<uint64_t,1> slots{};
	if (const auto* error=AgcGuestStack(stack_args,map,slots)) return error;
	slots[0]=uint32_t(slots[0]);
	return AgcGuestPacket(gp[0],AgcDcbAcquireMemGetSize()/4,map,outputs,result,[&](auto& local) { return AgcDcbAcquireMem(&local,uint8_t(gp[1]),uint32_t(gp[2]),uint32_t(gp[3]),reinterpret_cast<const volatile void*>(gp[4]),gp[5],uint32_t(slots[0])); },std::as_bytes(std::span(slots)));
}
const char* AgcAcbDmaDataGuest(const uint64_t (&gp)[6],uint64_t stack_args,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	std::array<uint64_t,4> slots{};
	if (const auto* error=AgcGuestStack(stack_args,map,slots)) return error;
	slots[1]=uint32_t(slots[1]); slots[2]=uint8_t(slots[2]); slots[3]=uint8_t(slots[3]);
	return AgcGuestPacket(gp[0],7,map,outputs,result,[&](auto& local) { return AgcAcbDmaData(&local,uint8_t(gp[1]),uint8_t(gp[2]),gp[3],uint8_t(gp[4]),uint8_t(gp[5]),slots[0],uint32_t(slots[1]),uint8_t(slots[2]),uint8_t(slots[3])); },std::as_bytes(std::span(slots)));
}
const char* AgcDcbDmaDataGuest(const uint64_t (&gp)[6],uint64_t stack_args,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	std::array<uint64_t,6> slots{};
	if (const auto* error=AgcGuestStack(stack_args,map,slots)) return error;
	slots[0]=uint8_t(slots[0]); slots[2]=uint32_t(slots[2]); slots[3]=uint8_t(slots[3]); slots[4]=uint8_t(slots[4]); slots[5]=uint8_t(slots[5]);
	return AgcGuestPacket(gp[0],7,map,outputs,result,[&](auto& local) { return AgcDcbDmaData(&local,uint8_t(gp[1]),uint8_t(gp[2]),uint8_t(gp[3]),gp[4],uint8_t(gp[5]),uint8_t(slots[0]),slots[1],uint32_t(slots[2]),uint8_t(slots[3]),uint8_t(slots[4]),uint8_t(slots[5])); },std::as_bytes(std::span(slots)));
}
const char* AgcDcbGetLodStatsGuest(const uint64_t (&gp)[6],uint64_t stack_args,GuestCommandBufferMap map,GuestPacketOutputsFn outputs,uint64_t* result) {
	std::array<uint64_t,2> slots{};
	if (const auto* error=AgcGuestStack(stack_args,map,slots)) return error;
	slots[0]=uint8_t(slots[0]); slots[1]=uint32_t(slots[1]);
	return AgcGuestPacket(gp[0],5,map,outputs,result,[&](auto& local) { return AgcDcbGetLodStats(&local,uint8_t(gp[1]),reinterpret_cast<const volatile void*>(gp[2]),uint32_t(gp[3]),uint32_t(gp[4]),uint8_t(gp[5]),uint8_t(slots[0]),uint32_t(slots[1])); },std::as_bytes(std::span(slots)));
}
const char* AgcDcbWriteDataGuest(const uint64_t (&gp)[6],uint64_t stack_args,GuestCommandBufferMap map,GuestReadOutputsFn outputs,uint64_t* result) {
	const auto count=uint32_t(gp[5]);
	if (!gp[0] || !gp[4] || count>=0x3ffeu) { *result=0; return nullptr; }
	std::array<uint64_t,2> slots{};
	if (const auto* error=AgcGuestStack(stack_args,map,slots)) return error;
	uint64_t host=0;
	if (!map(gp[4],uint64_t(count)*4,false,&host)) return "AGC_WRITE_DATA_SOURCE";
	std::vector<uint32_t> words(count);
	if (count) std::memcpy(words.data(),reinterpret_cast<const void*>(host),uint64_t(count)*4);
	slots[0]=uint8_t(slots[0]); slots[1]=uint8_t(slots[1]);
	return AgcGuestPacket(gp[0],AgcDcbWriteDataGetSize(count)/4,map,[&](uint64_t header,uint64_t packet,uint64_t bytes) { return outputs ? outputs(header,packet,bytes,gp[4],uint64_t(count)*4) : "AGC_WRITE_DATA_AUTHORITY"; },result,[&](auto& local) { return AgcDcbWriteData(&local,uint8_t(gp[1]),uint8_t(gp[2]),gp[3],words.data(),count,uint8_t(slots[0]),uint8_t(slots[1])); },std::as_bytes(std::span(slots)),std::as_bytes(std::span(words)));
}
const char* AgcCbReleaseMemGuest(const uint64_t (&gp)[6],uint64_t stack_args,GuestCommandBufferMap map,GuestReleaseMemOutputsFn outputs,uint64_t* result) {
	static_assert(sizeof(CommandBuffer) == 56 && alignof(CommandBuffer) == 8 && offsetof(CommandBuffer, bottom) == 0 && offsetof(CommandBuffer, top) == 8 && offsetof(CommandBuffer, cursor_up) == 16 && offsetof(CommandBuffer, cursor_down) == 24 && offsetof(CommandBuffer, callback) == 32 && offsetof(CommandBuffer, user_data) == 40 && offsetof(CommandBuffer, reserved_dw) == 48);
	const uint64_t buffer = gp[0];
	const auto action = uint8_t(gp[1]), dst = uint8_t(gp[3]), cache_policy = uint8_t(gp[4]);
	const auto gcr_cntl = uint16_t(gp[2]);
	if (buffer == 0) return "AGC_RELEASE_MEM_NULL";
	if (dst > 1) return "AGC_RELEASE_MEM_DST";
	uint64_t stack_host = 0;
	std::array<uint64_t, 6> slots {};
	if (!map(stack_args, sizeof(slots), false, &stack_host)) return "AGC_RELEASE_MEM_STACK";
	std::memcpy(slots.data(), reinterpret_cast<const void*>(stack_host), sizeof(slots));
	const auto data_sel = uint8_t(slots[0]), interrupt = uint8_t(slots[4]);
	const auto gds_offset = uint16_t(slots[2]), gds_size = uint16_t(slots[3]);
	const auto interrupt_ctx_id = uint32_t(slots[5]);
	slots[0]=data_sel; slots[2]=gds_offset; slots[3]=gds_size; slots[4]=interrupt; slots[5]=interrupt_ctx_id;
	const bool replay=map.growth && map.growth->return_cell;
	if (data_sel != 0 && data_sel != 1 && data_sel != 2 && data_sel != 3 && data_sel != 5) return replay ? "AGC_GUEST_GROW_INPUT_CHANGED" : "AGC_RELEASE_MEM_DATA_SEL";
	if (interrupt > 4) return replay ? "AGC_GUEST_GROW_INPUT_CHANGED" : "AGC_RELEASE_MEM_INTERRUPT";
	uint64_t header_host = 0;
	if (const char* error=map.Check(buffer,sizeof(CommandBuffer))) return error;
	if (buffer % 8 != 0 || !map(buffer, sizeof(CommandBuffer), false, &header_host)) return "AGC_RELEASE_MEM_HEADER";
	CommandBuffer guest {};
	std::memcpy(&guest, reinterpret_cast<const void*>(header_host), sizeof(guest));
	const uint64_t bottom = reinterpret_cast<uint64_t>(guest.bottom), top = reinterpret_cast<uint64_t>(guest.top), up = reinterpret_cast<uint64_t>(guest.cursor_up), down = reinterpret_cast<uint64_t>(guest.cursor_down);
	if (bottom == 0 || bottom % 4 != 0 || top % 4 != 0 || up % 4 != 0 || down % 4 != 0 || bottom > up || up > down || down > top || top > Common::GuestMemory::Domain) return "AGC_RELEASE_MEM_CURSORS";
	const uint64_t distance = (down - up) / 4;
	const uint64_t available = distance <= guest.reserved_dw ? 0 : distance - guest.reserved_dw;
	const bool enough = available >= 8;
	if (const char* error=AgcGuestGrow(map.growth,guest,buffer,8,available,enough,std::as_bytes(std::span(slots)))) return error;
	if (!enough && guest.callback) return map.growth && map.growth->entry ? nullptr : "AGC_RELEASE_MEM_GROW_CALLBACK_UNQUALIFIED";
	std::array<uint32_t, 8> packet {};
	CommandBuffer local {packet.data(), packet.data() + 8, packet.data(), packet.data() + (enough ? 8 : 0), nullptr, nullptr, 0};
	uint64_t cursor_host = 0, packet_host = 0;
	if (enough) {
		if (!outputs) return "AGC_RELEASE_AUTHORITY";
		const uint64_t destination = gp[5] & ~uint64_t(3);
		// Literal zero is a patchable constructor placeholder; nonzero addresses keep deferred-output checks.
		const bool writes = gp[5] != 0 && data_sel != 0 && interrupt != 4 && (dst != 0 || destination != 0);
		const uint64_t destination_bytes = !writes ? 0 : data_sel == 1 ? 4 : data_sel == 5 ? std::max(uint64_t(1), uint64_t(gds_size) * 4) : 8;
		// This reference-clock packet is already admitted for deferred Direct execution by the CP.
		const bool reference_clock = writes && gp[5] == destination && destination % 8 == 0 &&
		    action == 0x28 && !gcr_cntl && dst == 1 && !cache_policy && data_sel == 3 &&
		    !slots[1] && !interrupt && !interrupt_ctx_id;
		if (destination_bytes && map.OverlapsGrowthReturnCell(destination,destination_bytes)) return "AGC_GUEST_GROW_RETURN_CELL";
		if (const char* error=map.Check(up,sizeof(packet))) return error;
		if (const char* error = outputs(buffer, up, sizeof(packet), destination, destination_bytes, reference_clock)) return error;
		if (!map(buffer + offsetof(CommandBuffer, cursor_up), 8, true, &cursor_host) || !map(up, sizeof(packet), true, &packet_host)) return "AGC_RELEASE_MEM_OUTPUT";
	}
	// Native only encodes guest address bits; publishing a translated pointer would escape into deferred PM4.
	auto* native_result = AgcCbReleaseMem(&local, action, gcr_cntl, dst, cache_policy, reinterpret_cast<const volatile Label*>(gp[5]), data_sel, slots[1], gds_offset, gds_size, interrupt, interrupt_ctx_id);
	if (!enough) {
		if (native_result != nullptr || local.cursor_up != packet.data()) return "AGC_RELEASE_MEM_NATIVE_RESULT";
		*result = 0;
		return nullptr;
	}
	if (native_result != packet.data() || local.cursor_up != packet.data() + 8) return "AGC_RELEASE_MEM_NATIVE_RESULT";
	const uint64_t next = up + sizeof(packet);
	std::memcpy(reinterpret_cast<void*>(packet_host), packet.data(), sizeof(packet));
	std::memcpy(reinterpret_cast<void*>(cursor_host), &next, sizeof(next));
	*result = up;
	return nullptr;
}
const char* AgcWaitRegMemGuest(bool acb,const uint64_t (&gp)[6],uint64_t stack_args,GuestCommandBufferMap map,GuestReadOutputsFn outputs,uint64_t* result) {
	static_assert(sizeof(CommandBuffer) == 56 && alignof(CommandBuffer) == 8 && offsetof(CommandBuffer, bottom) == 0 && offsetof(CommandBuffer, top) == 8 && offsetof(CommandBuffer, cursor_up) == 16 && offsetof(CommandBuffer, cursor_down) == 24 && offsetof(CommandBuffer, callback) == 32 && offsetof(CommandBuffer, user_data) == 40 && offsetof(CommandBuffer, reserved_dw) == 48);
	const uint64_t buffer = gp[0];
	const auto size = uint8_t(gp[1]), compare_function = uint8_t(gp[2]), op = acb ? uint8_t(0) : uint8_t(gp[3]), cache_policy = uint8_t(gp[acb ? 3 : 4]);
	const uint64_t guest_address = gp[acb ? 4 : 5];
	// The biased processor consumes R=1 wait tags on both queues.
	const auto native = [&](CommandBuffer* local, uint64_t reference, uint64_t mask, uint32_t poll) {
		return wait_reg_mem(local,size,compare_function,op,cache_policy,reinterpret_cast<const volatile void*>(guest_address),reference,mask,poll,1u);
	};
	if (buffer == 0) return "AGC_WAIT_REG_MEM_NULL";
	if (size > 1) {
		CommandBuffer local {};
		*result = reinterpret_cast<uint64_t>(native(&local, 0, 0, 0));
		return nullptr;
	}
	uint64_t stack_host = 0;
	std::array<uint64_t, 3> slots {acb ? gp[5] : 0, 0, 0};
	const size_t stack_bytes = acb ? 16 : 24;
	if (!map(stack_args, stack_bytes, false, &stack_host)) return "AGC_WAIT_REG_MEM_STACK";
	std::memcpy(slots.data() + (acb ? 1 : 0), reinterpret_cast<const void*>(stack_host), stack_bytes);
	uint64_t header_host = 0;
	if (const char* error=map.Check(buffer,sizeof(CommandBuffer))) return error;
	if (buffer % 8 != 0 || !map(buffer, sizeof(CommandBuffer), false, &header_host)) return "AGC_WAIT_REG_MEM_HEADER";
	CommandBuffer guest {};
	std::memcpy(&guest, reinterpret_cast<const void*>(header_host), sizeof(guest));
	const uint64_t bottom = reinterpret_cast<uint64_t>(guest.bottom), top = reinterpret_cast<uint64_t>(guest.top), up = reinterpret_cast<uint64_t>(guest.cursor_up), down = reinterpret_cast<uint64_t>(guest.cursor_down);
	if (bottom == 0 || bottom % 4 != 0 || top % 4 != 0 || up % 4 != 0 || down % 4 != 0 || bottom > up || up > down || down > top || top > Common::GuestMemory::Domain) return "AGC_WAIT_REG_MEM_CURSORS";
	const uint64_t distance = (down - up) / 4;
	const uint64_t available = distance <= guest.reserved_dw ? 0 : distance - guest.reserved_dw;
	const uint32_t dwords = AGC_WAIT_USER_DATA_BEGIN_DW + (size == 0 ? 7u : 9u) + AGC_INTERNAL_DATA_PACKET_SIZE_DW;
	const uint64_t bytes = uint64_t(dwords) * 4;
	const bool enough = available >= dwords;
	slots[2]=uint32_t(slots[2]);
	if (const char* error=AgcGuestGrow(map.growth,guest,buffer,dwords,available,enough,std::as_bytes(std::span(slots)))) return error;
	if (!enough && guest.callback) return map.growth && map.growth->entry ? nullptr : "AGC_WAIT_REG_MEM_GROW_CALLBACK_UNQUALIFIED";
	std::array<uint32_t, 16> packet {};
	CommandBuffer local {packet.data(), packet.data() + dwords, packet.data(), packet.data() + (enough ? dwords : 0), nullptr, nullptr, 0};
	uint64_t cursor_host = 0, packet_host = 0;
	if (enough) {
		if (!outputs) return "AGC_WAIT_REG_MEM_AUTHORITY";
		const uint64_t address_bytes = size == 0 ? 4 : 8, address = guest_address & ~(address_bytes - 1);
		uint64_t address_host = 0;
		// DCB literal zero is a patchable packet placeholder; ACB and nonzero addresses retain deferred-read guards.
		const bool placeholder = !acb && guest_address == 0;
		if (!placeholder && (!Common::GuestMemory::Valid(guest_address, 1) || address == 0 || !map(address, address_bytes, false, &address_host))) return "AGC_WAIT_REG_MEM_ADDRESS";
		if (const char* error=map.Check(up,bytes)) return error;
		if (const char* error = outputs(buffer, up, bytes, address, placeholder ? 0 : address_bytes)) return error;
		if (!map(buffer + offsetof(CommandBuffer, cursor_up), 8, true, &cursor_host) || !map(up, bytes, true, &packet_host)) return "AGC_WAIT_REG_MEM_OUTPUT";
	}
	// Encode original guest bits only; neither the translated view nor a host wait enters deferred PM4.
	auto* native_result = native(&local, slots[0], slots[1], uint32_t(slots[2]));
	if (!enough) {
		if (native_result != nullptr || local.cursor_up != packet.data()) return "AGC_WAIT_REG_MEM_NATIVE_RESULT";
		*result = 0;
		return nullptr;
	}
	if (native_result != packet.data() || local.cursor_up != packet.data() + dwords) return "AGC_WAIT_REG_MEM_NATIVE_RESULT";
	const uint64_t next = up + bytes;
	std::memcpy(reinterpret_cast<void*>(packet_host), packet.data(), bytes);
	std::memcpy(reinterpret_cast<void*>(cursor_host), &next, sizeof(next));
	*result = up;
	return nullptr;
}
const char* AgcCbSetShRegisterRangeDirectGuest(uint64_t buffer,uint32_t offset,uint64_t values,uint32_t count,GuestCommandBufferMap map,GuestReadOutputsFn outputs,uint64_t* result) {
	static_assert(sizeof(CommandBuffer) == 56 && alignof(CommandBuffer) == 8 && offsetof(CommandBuffer, bottom) == 0 && offsetof(CommandBuffer, top) == 8 && offsetof(CommandBuffer, cursor_up) == 16 && offsetof(CommandBuffer, cursor_down) == 24 && offsetof(CommandBuffer, callback) == 32 && offsetof(CommandBuffer, user_data) == 40 && offsetof(CommandBuffer, reserved_dw) == 48);
	if (buffer == 0) return "AGC_SH_RANGE_NULL";
	uint64_t header_host = 0;
	if (const char* error=map.Check(buffer,sizeof(CommandBuffer))) return error;
	if (buffer % 8 != 0 || !map(buffer, sizeof(CommandBuffer), false, &header_host)) return "AGC_SH_RANGE_HEADER";
	CommandBuffer guest {};
	std::memcpy(&guest, reinterpret_cast<const void*>(header_host), sizeof(guest));
	const uint64_t bottom = reinterpret_cast<uint64_t>(guest.bottom), top = reinterpret_cast<uint64_t>(guest.top), up = reinterpret_cast<uint64_t>(guest.cursor_up), down = reinterpret_cast<uint64_t>(guest.cursor_down);
	if (bottom == 0 || bottom % 4 != 0 || top % 4 != 0 || up % 4 != 0 || down % 4 != 0 || bottom > up || up > down || down > top || top > Common::GuestMemory::Domain) return "AGC_SH_RANGE_CURSORS";
	if (count > UINT32_MAX - 2u) return "AGC_SH_RANGE_COUNT_OVERFLOW";
	if (count > 0x3fffu) return "AGC_SH_RANGE_PACKET_SHAPE";
	const uint64_t dwords = uint64_t(count) + 2, bytes = dwords * sizeof(uint32_t);
	const uint64_t distance = (down - up) / 4;
	const uint64_t available = distance <= guest.reserved_dw ? 0 : distance - guest.reserved_dw;
	const bool enough=dwords<=available;
	const uint64_t value_bytes = values == 0 ? 0 : uint64_t(count) * sizeof(uint32_t);
	uint64_t value_host = 0;
	try {
		std::vector<uint32_t> snapshot;
		if (value_bytes != 0 && (enough || (map.growth && (guest.callback || map.growth->return_cell)))) {
			if (values % alignof(uint32_t) != 0 || !map(values,value_bytes,false,&value_host)) return "AGC_SH_RANGE_VALUES";
			snapshot.resize(count);
			std::memcpy(snapshot.data(), reinterpret_cast<const void*>(value_host), value_bytes);
		}
		if (const char* error=AgcGuestGrow(map.growth,guest,buffer,dwords,available,enough,{},std::as_bytes(std::span(snapshot)))) return error;
		if (!enough) {
			if (guest.callback) return map.growth && map.growth->entry ? nullptr : "AGC_SH_RANGE_GROW_CALLBACK_UNQUALIFIED";
			std::array<uint32_t, 2> packet {0xa5a5a5a5u, 0xa5a5a5a5u};
			CommandBuffer local {packet.data(), packet.data() + 2, packet.data(), packet.data(), nullptr, nullptr, 0};
			if (AgcCbSetShRegisterRangeDirect(&local, offset, nullptr, count) != nullptr || local.cursor_up != packet.data() || packet[0] != 0xa5a5a5a5u || packet[1] != 0xa5a5a5a5u) return "AGC_SH_RANGE_NATIVE_RESULT";
			*result = 0;
			return nullptr;
		}
		if (const char* error=map.Check(up,bytes)) return error;
		if (const char* error = outputs(buffer, up, bytes, values, value_bytes)) return error;
		uint64_t cursor_host = 0, packet_host = 0;
		if (!map(buffer + offsetof(CommandBuffer, cursor_up), 8, true, &cursor_host) || !map(up, bytes, true, &packet_host)) return "AGC_SH_RANGE_OUTPUT";
		std::vector<uint32_t> packet(size_t(dwords + 2), 0xa5a5a5a5u);
		CommandBuffer local {packet.data() + 1, packet.data() + 1 + dwords, packet.data() + 1, packet.data() + 1 + dwords, nullptr, nullptr, 0};
		auto* native_result = AgcCbSetShRegisterRangeDirect(&local, offset, snapshot.empty() ? nullptr : snapshot.data(), count);
		if (native_result != packet.data() + 1 || local.cursor_up != packet.data() + 1 + dwords || packet.front() != 0xa5a5a5a5u || packet.back() != 0xa5a5a5a5u) return "AGC_SH_RANGE_NATIVE_RESULT";
		const uint64_t next = up + bytes;
		// NULL values reserves the payload without writing it; leave those guest bytes untouched.
		std::memcpy(reinterpret_cast<void*>(packet_host), packet.data() + 1, values == 0 ? 8 : bytes);
		std::memcpy(reinterpret_cast<void*>(cursor_host), &next, sizeof(next));
		*result = up;
		return nullptr;
	} catch (const std::bad_alloc&) {
		return "AGC_SH_RANGE_ALLOCATION_FAILED";
	}
}
const char* AgcCbSetRegistersDirectGuest(decltype(&AgcCbSetShRegistersDirect) native,uint64_t buffer,uint64_t registers,uint32_t count,GuestCommandBufferMap map,const std::function<const char*(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t)>& outputs,uint64_t* result) try {
	if (!count) { *result=0; return nullptr; }
	const bool uconfig=native==AgcCbSetUcRegistersDirect;
	if (count>0x3ffdu || (uconfig && registers%alignof(ShaderRegister))) return uconfig ? "AGC_UC_DIRECT_PACKET_SHAPE" : "AGC_SH_DIRECT_PACKET_SHAPE";
	uint64_t host=0;
	if (!map(registers,uint64_t(count)*sizeof(ShaderRegister),false,&host)) return uconfig ? "AGC_UC_DIRECT_REGISTERS" : "AGC_SH_DIRECT_REGISTERS";
	std::vector<ShaderRegister> words(count);
	std::memcpy(words.data(),reinterpret_cast<const void*>(host),uint64_t(count)*sizeof(ShaderRegister));
	uint64_t dwords=count+2;
	for (size_t i=1;i<count;++i) if (words[i].offset!=words[i-1].offset+1) dwords+=2;
	// Native reserves once per run and can skip a run after partial publication.
	if (dwords!=count+2 && map.growth && !map.growth->return_cell) map.growth=nullptr;
	return AgcGuestPacket(buffer,dwords,map,[&](uint64_t header,uint64_t packet,uint64_t bytes) { return outputs ? outputs(header,packet,bytes,registers,uint64_t(count)*sizeof(ShaderRegister)) : "AGC_REG_DIRECT_AUTHORITY"; },result,[&](auto& local) { return native(&local,words.data(),count); },{},std::as_bytes(std::span(words)));
} catch (const std::bad_alloc&) {
	return "AGC_REG_DIRECT_ALLOC";
}
const char* AgcAcbOrDcbPushMarkerGuest(bool acb,uint64_t buffer,uint64_t text,uint32_t color,GuestCommandBufferMap map,GuestMarkerOutputsFn outputs,uint64_t* result) {
	if (!buffer) { *result=0; return nullptr; }
	std::array<char,4096> copy{};
	size_t length=1;
	if (text) {
		for (length=0;length<copy.size();++length) {
			uint64_t host=0;
			if (text>UINT64_MAX-length || !map(text+length,1,false,&host)) return "AGC_PUSH_MARKER_STRING";
			std::memcpy(&copy[length],reinterpret_cast<const void*>(host),1);
			if (!copy[length]) { ++length; break; }
		}
		if (length==copy.size() && copy.back()) return "AGC_PUSH_MARKER_STRING_LIMIT";
	}
	const uint64_t dwords=1+(length+3)/4;
	return AgcGuestPacket(buffer,dwords,map,[&](uint64_t header,uint64_t packet,uint64_t bytes) { return outputs ? outputs(header,packet,bytes,text,length) : "AGC_PUSH_MARKER_AUTHORITY"; },result,[&](auto& local) { return acb ? AgcAcbPushMarker(&local,text ? copy.data() : nullptr,color) : AgcDcbPushMarker(&local,text ? copy.data() : nullptr,color); },{},std::as_bytes(std::span(copy.data(),length)));
}

static bool AgcGuestField(uint64_t base,size_t offset,void* value,size_t bytes,GuestRangeFn map) {
	uint64_t host=0;
	if (!base || base>UINT64_MAX-offset || !map(base+offset,bytes,false,&host)) return false;
	std::memcpy(value,reinterpret_cast<const void*>(host),bytes);
	return true;
}
const char* AgcUnknownFuseShaderHalvesGuest(uint64_t fused,uint64_t front,uint64_t back,uint64_t scratch,const std::function<bool(uint64_t,uint64_t,bool,uint64_t*)>& map,int* result) {
	if (!fused || !front || !back) return "AGC_FUSE_SHADER_NULL";
	uint64_t fused_host=0,front_host=0,back_host=0;
	if (!map(fused,sizeof(Shader),true,&fused_host) || !map(front,sizeof(Shader),false,&front_host) || !map(back,sizeof(Shader),false,&back_host)) return "AGC_FUSE_SHADER_MEMORY";
	Shader a{},b{},output{};
	std::memcpy(&a,reinterpret_cast<const void*>(front_host),sizeof(a));
	std::memcpy(&b,reinterpret_cast<const void*>(back_host),sizeof(b));
	const bool gs=Prospero::ShaderBinaryType(a.type)==Prospero::ShaderBinaryType::kGsFront;
	if (!((gs && Prospero::ShaderBinaryType(b.type)==Prospero::ShaderBinaryType::kGsBack) || (Prospero::ShaderBinaryType(a.type)==Prospero::ShaderBinaryType::kHsFront && Prospero::ShaderBinaryType(b.type)==Prospero::ShaderBinaryType::kHsBack))) { *result=AGC_ERROR_INVALID_SHADER_HALVES; return nullptr; }
	const auto specials_size=offsetof(ShaderSpecialRegs,vgt_shader_stages_en)+sizeof(ShaderRegister);
	const auto a_specials=reinterpret_cast<uint64_t>(a.specials),b_specials=reinterpret_cast<uint64_t>(b.specials),a_regs=reinterpret_cast<uint64_t>(a.sh_registers),b_regs=reinterpret_cast<uint64_t>(b.sh_registers);
	uint64_t a_specials_host=0,b_specials_host=0;
	if (!map(a_specials,specials_size,false,&a_specials_host) || !map(b_specials,specials_size,false,&b_specials_host)) return "AGC_FUSE_SHADER_SPECIALS";
	a.specials=reinterpret_cast<ShaderSpecialRegs*>(a_specials_host); b.specials=reinterpret_cast<ShaderSpecialRegs*>(b_specials_host);
	const auto overlaps=[](uint64_t x,uint64_t n,uint64_t y,uint64_t m) { return x<y+m && y<x+n; };
	if (overlaps(fused,sizeof(Shader),front,sizeof(Shader)) || (fused!=back && overlaps(fused,sizeof(Shader),back,sizeof(Shader))) || overlaps(fused,sizeof(Shader),a_specials,specials_size) || overlaps(fused,sizeof(Shader),b_specials,specials_size)) return "AGC_FUSE_SHADER_ALIAS";
	const bool stages_match=((a.specials->vgt_shader_stages_en.value^b.specials->vgt_shader_stages_en.value)&(gs ? 1u<<22 : 1u<<21))==0;
	uint64_t destination=b_regs;
	if (stages_match) {
		const uint64_t a_bytes=uint64_t(a.num_sh_registers)*sizeof(ShaderRegister),b_bytes=uint64_t(b.num_sh_registers)*sizeof(ShaderRegister);
		uint64_t a_host=0,b_host=0,scratch_host=0;
		if (!a_bytes || !b_bytes || !map(a_regs,a_bytes,false,&a_host) || !map(b_regs,b_bytes,!scratch,&b_host) || (scratch && !map(scratch,b_bytes,true,&scratch_host))) return "AGC_FUSE_SHADER_REGISTERS";
		destination=scratch ? scratch : b_regs;
		if (overlaps(fused,sizeof(Shader),a_regs,a_bytes) || overlaps(fused,sizeof(Shader),b_regs,b_bytes) || overlaps(fused,sizeof(Shader),destination,b_bytes) || (scratch && (overlaps(scratch,b_bytes,a_regs,a_bytes) || (scratch!=b_regs && overlaps(scratch,b_bytes,b_regs,b_bytes))))) return "AGC_FUSE_SHADER_ALIAS";
		const auto missing=[&](uint64_t host,uint32_t count) {
			auto* regs=reinterpret_cast<ShaderRegister*>(host);
			const auto checksum=gs ? Pm4::SPI_SHADER_PGM_CHKSUM_GS : Pm4::SPI_SHADER_PGM_CHKSUM_HS;
			return !find_shader_register(regs,count,checksum,0) || !find_shader_register(regs,count,checksum,1) || !find_shader_register(regs,count,gs ? Pm4::SPI_SHADER_PGM_RSRC1_GS : Pm4::SPI_SHADER_PGM_RSRC1_HS) || !find_shader_register(regs,count,gs ? Pm4::SPI_SHADER_PGM_RSRC2_GS : Pm4::SPI_SHADER_PGM_RSRC2_HS);
		};
		if (missing(a_host,a.num_sh_registers) || missing(b_host,b.num_sh_registers)) return "AGC_FUSE_SHADER_REGISTER_MISSING";
		a.sh_registers=reinterpret_cast<ShaderRegister*>(a_host); b.sh_registers=reinterpret_cast<ShaderRegister*>(b_host);
		*result=fuse_shader_halves(&output,&a,&b,reinterpret_cast<void*>(scratch_host),true);
	} else *result=fuse_shader_halves(&output,&a,&b,nullptr,true);
	output.specials=reinterpret_cast<ShaderSpecialRegs*>(b_specials); output.sh_registers=reinterpret_cast<ShaderRegister*>(destination);
	std::memcpy(reinterpret_cast<void*>(fused_host),&output,sizeof(output));
	return nullptr;
}
const char* AgcCreateInterpolantMappingGuest(uint64_t registers,uint64_t gs,uint64_t ps,GuestRangeFn map,int* result) {
	if (!registers) return "AGC_INTERPOLANT_NULL";
	Shader a{},b{};
	if (ps && !AgcGuestField(ps,offsetof(Shader,num_input_semantics),&b.num_input_semantics,sizeof(b.num_input_semantics),map)) return "AGC_INTERPOLANT_PS_HEADER";
	const uint64_t count=b.num_input_semantics;
	if (count>32) return "AGC_INTERPOLANT_COUNT";
	uint64_t output=0;
	if (!count) {
		if (!map(registers,32*sizeof(ShaderRegister),true,&output)) return "AGC_INTERPOLANT_REGISTERS";
		*result=AgcCreateInterpolantMapping(reinterpret_cast<ShaderRegister*>(output),nullptr,nullptr);
		return nullptr;
	}
	uint64_t inputs=0,outputs=0,in_host=0,out_host=0;
	if (!AgcGuestField(ps,offsetof(Shader,input_semantics),&inputs,8,map)) return "AGC_INTERPOLANT_PS_HEADER";
	if (!inputs) return "AGC_INTERPOLANT_INPUT_SEMANTICS_NULL";
	if (!gs) return "AGC_INTERPOLANT_GS_NULL";
	if (!AgcGuestField(gs,offsetof(Shader,num_output_semantics),&a.num_output_semantics,sizeof(a.num_output_semantics),map) || !AgcGuestField(gs,offsetof(Shader,output_semantics),&outputs,8,map)) return "AGC_INTERPOLANT_GS_HEADER";
	const uint64_t in_bytes=count*sizeof(ShaderSemantic),out_bytes=uint64_t(a.num_output_semantics)*sizeof(ShaderSemantic),reg_bytes=std::max<uint64_t>(count,32)*sizeof(ShaderRegister);
	if (!map(inputs,in_bytes,false,&in_host) || (out_bytes && !map(outputs,out_bytes,false,&out_host)) || !map(registers,reg_bytes,true,&output)) return "AGC_INTERPOLANT_MEMORY";
	std::vector<ShaderSemantic> in_copy(count),out_copy(a.num_output_semantics);
	std::memcpy(in_copy.data(),reinterpret_cast<const void*>(in_host),in_bytes);
	if (out_bytes) std::memcpy(out_copy.data(),reinterpret_cast<const void*>(out_host),out_bytes);
	b.input_semantics=in_copy.data(); a.output_semantics=out_copy.data();
	std::vector<ShaderRegister> local(std::max<uint64_t>(count,32));
	*result=AgcCreateInterpolantMapping(local.data(),&a,&b);
	if (*result!=OK) return "AGC_INTERPOLANT_NATIVE_RESULT";
	std::memcpy(reinterpret_cast<void*>(output),local.data(),reg_bytes);
	return nullptr;
}
const char* AgcCreatePrimStateGuest(uint64_t cx,uint64_t uc,uint64_t hs,uint64_t gs,uint32_t primitive,GuestRangeFn map,const char* (*outputs)(uint64_t,uint64_t,const std::array<uint64_t,2>*,size_t),int* result) {
	if (!cx && !uc) { *result=AgcCreatePrimState(nullptr,nullptr,nullptr,nullptr,primitive); return nullptr; }
	if (!gs) return "AGC_CREATE_PRIM_STATE_GS_NULL";
	Shader a{},b{};
	ShaderSpecialRegs a_specials{},b_specials{};
	std::array<std::array<uint64_t,2>,12> reads{};
	size_t count=0;
	const auto field=[&](uint64_t base,size_t offset,void* value,size_t bytes) {
		if (count==reads.size() || !AgcGuestField(base,offset,value,bytes,map)) return false;
		reads[count++]={base+offset,bytes};
		return true;
	};
	if (hs && (!field(hs,offsetof(Shader,type),&a.type,sizeof(a.type)) || Prospero::ShaderBinaryType(a.type)!=Prospero::ShaderBinaryType::kHs)) return "AGC_CREATE_PRIM_STATE_HS_TYPE";
	if (!field(gs,offsetof(Shader,type),&b.type,sizeof(b.type)) || Prospero::ShaderBinaryType(b.type)!=Prospero::ShaderBinaryType::kGs) return "AGC_CREATE_PRIM_STATE_GS_TYPE";
	uint64_t a_address=0,b_address=0;
	const auto reg=[&](uint64_t base,size_t offset,ShaderRegister& value,uint32_t expected,size_t bytes=sizeof(ShaderRegister)) { return field(base,offset,&value,bytes) && value.offset==expected; };
	if (cx) {
		if (hs && (!field(hs,offsetof(Shader,specials),&a_address,8) || !reg(a_address,offsetof(ShaderSpecialRegs,vgt_shader_stages_en),a_specials.vgt_shader_stages_en,Pm4::VGT_SHADER_STAGES_EN) || !reg(a_address,offsetof(ShaderSpecialRegs,vgt_gs_out_prim_type),a_specials.vgt_gs_out_prim_type,Pm4::VGT_GS_OUT_PRIM_TYPE,4))) return "AGC_CREATE_PRIM_STATE_SPECIALS";
		if (!field(gs,offsetof(Shader,specials),&b_address,8) || !reg(b_address,offsetof(ShaderSpecialRegs,vgt_shader_stages_en),b_specials.vgt_shader_stages_en,Pm4::VGT_SHADER_STAGES_EN) || !reg(b_address,offsetof(ShaderSpecialRegs,vgt_gs_out_prim_type),b_specials.vgt_gs_out_prim_type,Pm4::VGT_GS_OUT_PRIM_TYPE,(b_specials.vgt_shader_stages_en.value&0x20) ? 8 : 4)) return "AGC_CREATE_PRIM_STATE_SPECIALS";
		if (hs && !((a_specials.vgt_shader_stages_en.value|b_specials.vgt_shader_stages_en.value)&0x20) && !field(a_address,offsetof(ShaderSpecialRegs,vgt_gs_out_prim_type)+4,&a_specials.vgt_gs_out_prim_type.value,4)) return "AGC_CREATE_PRIM_STATE_SPECIALS";
	}
	if (uc) {
		if ((!cx && !field(gs,offsetof(Shader,specials),&b_address,8)) || !reg(b_address,offsetof(ShaderSpecialRegs,ge_cntl),b_specials.ge_cntl,Pm4::GE_CNTL) || !reg(b_address,offsetof(ShaderSpecialRegs,ge_user_vgpr_en),b_specials.ge_user_vgpr_en,Pm4::GE_USER_VGPR_EN)) return "AGC_CREATE_PRIM_STATE_SPECIALS";
		if (hs && ((!cx && !field(hs,offsetof(Shader,specials),&a_address,8)) || !reg(a_address,offsetof(ShaderSpecialRegs,ge_user_vgpr_en),a_specials.ge_user_vgpr_en,Pm4::GE_USER_VGPR_EN))) return "AGC_CREATE_PRIM_STATE_SPECIALS";
	}
	if (!outputs) return "AGC_CREATE_PRIM_STATE_AUTHORITY";
	if (const auto* error=outputs(cx,uc,reads.data(),count)) return error;
	uint64_t cx_host=0,uc_host=0;
	if ((cx && (cx%alignof(ShaderRegister) || !map(cx,16,true,&cx_host))) || (uc && (uc%alignof(ShaderRegister) || !map(uc,24,true,&uc_host)))) return "AGC_CREATE_PRIM_STATE_OUTPUT";
	a.specials=&a_specials; b.specials=&b_specials;
	std::array<ShaderRegister,2> cx_local{};
	std::array<ShaderRegister,3> uc_local{};
	*result=AgcCreatePrimState(cx ? cx_local.data() : nullptr,uc ? uc_local.data() : nullptr,hs ? &a : nullptr,&b,primitive);
	if (*result!=OK) return "AGC_CREATE_PRIM_STATE_NATIVE_RESULT";
	if (cx) std::memcpy(reinterpret_cast<void*>(cx_host),cx_local.data(),16);
	if (uc) std::memcpy(reinterpret_cast<void*>(uc_host),uc_local.data(),24);
	return nullptr;
}

const char* AgcDcbSetRegistersIndirectGuest(decltype(&AgcDcbSetCxRegistersIndirect) native,uint64_t buffer,uint64_t registers,uint32_t count,GuestCommandBufferMap map,GuestReadOutputsFn outputs,uint64_t* result) {
	uint64_t host=0;
	if (count>0x3fff || (count && (!registers || !map(registers,uint64_t(count)*8,false,&host)))) return "AGC_REG_INDIRECT_TABLE";
	return AgcGuestPacket(buffer,5,map,[&](uint64_t header,uint64_t packet,uint64_t bytes) { return outputs ? outputs(header,packet,bytes,registers,uint64_t(count)*8) : "AGC_REG_INDIRECT_AUTHORITY"; },result,[&](auto& local) { return native(&local,reinterpret_cast<const volatile ShaderRegister*>(registers),count); });
}
const char* AgcSetRegIndirectPatchSetAddressGuest(decltype(&AgcSetCxRegIndirectPatchSetAddress) native,uint64_t command,uint64_t registers,GuestRangeFn map,const char* (*outputs)(uint64_t,uint64_t,uint64_t,uint64_t),int* result) {
	if (!command || !registers) return "AGC_REG_PATCH_NULL";
	const auto type=native==AgcSetShRegIndirectPatchSetAddress ? RegIndirectPacket::Sh : native==AgcSetUcRegIndirectPatchSetAddress ? RegIndirectPacket::Uc : RegIndirectPacket::Cx;
	uint64_t host=0;
	std::array<uint32_t,5> packet{};
	if (command%4 || !map(command,4,false,&host)) return "AGC_REG_PATCH_HEADER";
	std::memcpy(packet.data(),reinterpret_cast<const void*>(host),4);
	if (!is_native_reg_indirect_packet(packet.data(),type)) { *result=native(packet.data(),reinterpret_cast<const volatile ShaderRegister*>(registers)); return nullptr; }
	if (KYTY_PM4_LEN(packet[0])!=5 || !map(command,sizeof(packet),false,&host)) return "AGC_REG_PATCH_SHAPE";
	std::memcpy(packet.data(),reinterpret_cast<const void*>(host),sizeof(packet));
	const uint64_t address=registers&~uint64_t(3),bytes=uint64_t(packet[4]&0x3fff)*8;
	if (bytes && !map(address,bytes,false,&host)) return "AGC_REG_PATCH_TABLE";
	if (!outputs) return "AGC_REG_PATCH_AUTHORITY";
	if (const auto* error=outputs(command,sizeof(packet),address,bytes)) return error;
	if (!map(command,sizeof(packet),true,&host)) return "AGC_REG_PATCH_OUTPUT";
	*result=native(packet.data(),reinterpret_cast<const volatile ShaderRegister*>(registers));
	if (*result!=OK) return "AGC_REG_PATCH_NATIVE_RESULT";
	std::memcpy(reinterpret_cast<void*>(host),packet.data(),sizeof(packet));
	return nullptr;
}
const char* AgcSetRegIndirectPatchAddRegistersGuest(decltype(&AgcSetCxRegIndirectPatchAddRegisters) native,uint64_t command,uint32_t count,GuestRangeFn map,const char* (*outputs)(uint64_t,uint64_t,uint64_t,uint64_t),int* result,std::optional<std::array<uint32_t,5>>* preimage) {
	if (!command) return "AGC_REG_PATCH_NULL";
	const auto type=native==AgcSetShRegIndirectPatchAddRegisters ? RegIndirectPacket::Sh : native==AgcSetUcRegIndirectPatchAddRegisters ? RegIndirectPacket::Uc : RegIndirectPacket::Cx;
	uint64_t host=0;
	std::array<uint32_t,5> packet{};
	if (command%4 || !map(command,4,false,&host)) return "AGC_REG_PATCH_HEADER";
	std::memcpy(packet.data(),reinterpret_cast<const void*>(host),4);
	if (!is_native_reg_indirect_packet(packet.data(),type)) {
		if (preimage && preimage->has_value()) return "AGC_CX_PATCH_ADD_PREIMAGE_CHANGED";
		*result=native(packet.data(),count); return nullptr;
	}
	if (KYTY_PM4_LEN(packet[0])!=5 || !map(command,sizeof(packet),false,&host)) return "AGC_REG_PATCH_SHAPE";
	std::memcpy(packet.data(),reinterpret_cast<const void*>(host),sizeof(packet));
	if (preimage && preimage->has_value() && packet!=**preimage) return "AGC_CX_PATCH_ADD_PREIMAGE_CHANGED";
	if (!is_native_reg_indirect_packet(packet.data(),type) || KYTY_PM4_LEN(packet[0])!=5) return "AGC_REG_PATCH_SHAPE";
	const uint64_t address=(uint64_t(packet[2])<<32)|(packet[1]&0xfffffffcu),bytes=uint64_t(((packet[4]&0x3fff)+count)&0x3fff)*8;
	if (bytes && !map(address,bytes,false,&host)) return "AGC_REG_PATCH_TABLE";
	if (!outputs) return "AGC_REG_PATCH_AUTHORITY";
	if (const auto* error=outputs(command,sizeof(packet),address,bytes)) {
		if (preimage && !preimage->has_value()) *preimage=packet;
		return error;
	}
	if (!map(command,sizeof(packet),true,&host)) return "AGC_REG_PATCH_OUTPUT";
	*result=native(packet.data(),count);
	if (*result!=OK) return "AGC_REG_PATCH_NATIVE_RESULT";
	std::memcpy(reinterpret_cast<void*>(host),packet.data(),sizeof(packet));
	return nullptr;
}
const char* AgcGetDataPacketPayloadAddressGuest(uint64_t address,uint64_t command,int type,GuestRangeFn map,const char* (*outputs)(uint64_t),int* result) {
	if (!address || address%8 || !Common::GuestMemory::Valid(address,8)) return "AGC_PAYLOAD_ADDRESS_OUTPUT_BOUNDS";
	if (!command || command%4 || !Common::GuestMemory::Valid(command,4)) return "AGC_PAYLOAD_ADDRESS_COMMAND";
	uint64_t host=0;
	std::array<uint32_t,3> packet{};
	if (!type) { if (!map(command,4,false,&host)) return "AGC_PAYLOAD_ADDRESS_HEADER"; std::memcpy(packet.data(),reinterpret_cast<const void*>(host),4); }
	if (!outputs) return "AGC_PAYLOAD_ADDRESS_AUTHORITY";
	if (const auto* error=outputs(address)) return error;
	if (!map(address,8,true,&host)) return "AGC_PAYLOAD_ADDRESS_OUTPUT";
	uint32_t* payload=nullptr;
	*result=AgcGetDataPacketPayloadAddress(&payload,packet.data(),type);
	if (*result!=OK || (payload && payload!=packet.data()+1 && payload!=packet.data()+2)) return "AGC_PAYLOAD_ADDRESS_NATIVE_RESULT";
	const uint64_t offset=payload ? uint64_t(payload-packet.data())*4 : 0;
	if (payload && offset>=Common::GuestMemory::Domain-command) return "AGC_PAYLOAD_ADDRESS_RESULT_BOUNDS";
	const uint64_t guest=payload ? command+offset : 0;
	std::memcpy(reinterpret_cast<void*>(host),&guest,8);
	return nullptr;
}
const char* AgcWriteDataPatchSetAddressOrOffsetGuest(uint64_t command,uint64_t address,GuestRangeFn map,const char* (*outputs)(uint64_t,uint64_t),int* result) {
	if (!command) { *result=AgcWriteDataPatchSetAddressOrOffset(nullptr,address); return nullptr; }
	uint64_t host=0;
	std::array<uint32_t,4> packet{};
	if (command%4 || !map(command,4,false,&host)) return "AGC_WRITE_PATCH_HEADER";
	std::memcpy(packet.data(),reinterpret_cast<const void*>(host),4);
	if (((packet[0]>>8)&0xff)!=Pm4::IT_WRITE_DATA) { *result=AgcWriteDataPatchSetAddressOrOffset(packet.data(),address); return nullptr; }
	if (!map(command,sizeof(packet),false,&host)) return "AGC_WRITE_PATCH_PACKET";
	std::memcpy(packet.data(),reinterpret_cast<const void*>(host),sizeof(packet));
	if (!outputs) return "AGC_WRITE_PATCH_AUTHORITY";
	if (const auto* error=outputs(command+8,8)) return error;
	if (!map(command+8,8,true,&host)) return "AGC_WRITE_PATCH_OUTPUT";
	*result=AgcWriteDataPatchSetAddressOrOffset(packet.data(),address);
	if (*result!=OK) return "AGC_WRITE_PATCH_NATIVE_RESULT";
	std::memcpy(reinterpret_cast<void*>(host),packet.data()+2,8);
	return nullptr;
}
const char* AgcWaitRegMemPatchAddressGuest(uint64_t command,uint64_t address,GuestRangeFn map,const char* (*outputs)(uint64_t,uint64_t),int* result) {
	const auto* future=reinterpret_cast<const volatile void*>(address);
	if (!command) { *result=AgcWaitRegMemPatchAddress(nullptr,future); return nullptr; }
	uint64_t host=0;
	std::array<uint32_t,8> packet{};
	if (command%4 || !map(command,4,false,&host)) return "AGC_WAIT_PATCH_HEADER";
	std::memcpy(packet.data(),reinterpret_cast<const void*>(host),4);
	if (KYTY_PM4_LEN(packet[0])==AGC_WAIT_USER_DATA_BEGIN_DW && ((packet[0]>>8)&0xff)==Pm4::IT_SET_UCONFIG_REG && KYTY_PM4_R(packet[0])==1) {
		if (!map(command+4,4,false,&host)) return "AGC_WAIT_PATCH_REGISTER";
		std::memcpy(packet.data()+1,reinterpret_cast<const void*>(host),4);
		if (packet[1]==Pm4::SQ_THREAD_TRACE_USERDATA_2) {
			if (!map(command+8,4,false,&host)) return "AGC_WAIT_PATCH_TAG";
			std::memcpy(packet.data()+2,reinterpret_cast<const void*>(host),4);
			const auto tag=packet[2]&0xffff0000u;
			if (tag==AGC_WAIT_USER_DATA_BEGIN_32_TAG || tag==AGC_WAIT_USER_DATA_BEGIN_64_TAG) { if (!map(command+16,4,false,&host)) return "AGC_WAIT_PATCH_WAIT_HEADER"; std::memcpy(packet.data()+4,reinterpret_cast<const void*>(host),4); }
		}
	}
	if (!get_agc_wait_packet(packet.data())) { *result=AgcWaitRegMemPatchAddress(packet.data(),future); return nullptr; }
	if (!map(command+24,8,false,&host)) return "AGC_WAIT_PATCH_WAIT_ADDRESS";
	std::memcpy(packet.data()+6,reinterpret_cast<const void*>(host),8);
	if (!outputs) return "AGC_WAIT_PATCH_AUTHORITY";
	if (const auto* error=outputs(command+8,8)) return error;
	if (const auto* error=outputs(command+24,8)) return error;
	uint64_t metadata_host=0,wait_host=0;
	if (!map(command+8,8,true,&metadata_host) || !map(command+24,8,true,&wait_host)) return "AGC_WAIT_PATCH_OUTPUT";
	*result=AgcWaitRegMemPatchAddress(packet.data(),future);
	if (*result!=OK) return "AGC_WAIT_PATCH_NATIVE_RESULT";
	std::memcpy(reinterpret_cast<void*>(metadata_host),packet.data()+2,8);
	std::memcpy(reinterpret_cast<void*>(wait_host),packet.data()+6,8);
	return nullptr;
}
const char* AgcQueueEndOfPipeActionPatchAddressGuest(uint64_t command,uint64_t address,GuestRangeFn map,const char* (*outputs)(uint64_t,uint64_t),int* result) {
 if (!command) return "AGC_EOP_PATCH_COMMAND_NULL";
 uint64_t host=0;
 std::array<uint32_t,5> packet{};
 if (command%4 || !map(command,4,false,&host)) return "AGC_EOP_PATCH_HEADER";
 std::memcpy(packet.data(),reinterpret_cast<const void*>(host),4);
 const auto op=(packet[0]>>8)&0xff;
 const bool release=(op==Pm4::IT_NOP && KYTY_PM4_R(packet[0])==Pm4::R_RELEASE_MEM) || op==Pm4::IT_RELEASE_MEM;
 if (!release && op!=Pm4::IT_EVENT_WRITE_EOP) return "AGC_EOP_PATCH_UNSUPPORTED_PACKET";
 const size_t bytes=release ? 20 : 16;
 if (!map(command,bytes,false,&host)) return "AGC_EOP_PATCH_PACKET";
 std::memcpy(packet.data(),reinterpret_cast<const void*>(host),bytes);
 const uint64_t offset=release ? 12 : 8;
 if (!outputs) return "AGC_EOP_PATCH_AUTHORITY";
 if (const auto* error=outputs(command+offset,8)) return error;
 if (!map(command+offset,8,true,&host)) return "AGC_EOP_PATCH_OUTPUT";
 if (release) {
  // Translate the historical private tag locally; preserve main's send-int-context and address flags.
  packet[0]=KYTY_PM4(8,Pm4::IT_RELEASE_MEM,0);
  *result=AgcQueueEndOfPipeActionPatchAddress(packet.data(),reinterpret_cast<const volatile Label*>(address));
 } else {
  packet[2]=uint32_t(address); packet[3]=(packet[3]&0xffff0000u)|uint32_t((address>>32)&0xffffu); *result=OK;
 }
 if (*result!=OK) return "AGC_EOP_PATCH_NATIVE_RESULT";
 std::memcpy(reinterpret_cast<void*>(host),packet.data()+offset/4,8);
 return nullptr;
}
