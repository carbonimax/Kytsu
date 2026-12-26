// Native ARM64 interprets the plan with the x86 walker's rules and shares its analysis of what the host cannot evaluate.
static void PreparePortableSrt(ResourcePlan& plan) {
	uint32_t index=0;
	for (const auto& inst:plan.value_storage) inst.SetWalkOutput(index++);
	plan.srt_user_data=0;
	plan.srt_captures=OutputOffset(plan)+index*8;
	plan.srt_scratch.assign((plan.srt_captures+7)/8,0);
	plan.srt_memo_loads=UINT32_MAX;
}
// One walker load of a word: a captured (frozen) copy first, an unmapped hole as zero (never for an EUD read), else the reader.
static bool LoadPortableSrtWord(const ResourcePlan& plan,const SrtRuntime& runtime,uint64_t address,bool eud_read,uint32_t& value) {
	std::array<uint32_t,1> word{};
	if (const auto captured=runtime.require_reader_backing ? nullptr : g_captured_load_reader.load(std::memory_order_acquire); captured && captured(&plan,runtime.shader_base,runtime.user_data,address,word)) {
		value=word[0]; return true;
	}
	// Native parity: a walker load faulting on unmapped guest memory completes as zero (SkipLoad).
	// Only walker loads get it; tables and other readers keep the strict read set.
	if (const auto unmapped=runtime.require_reader_backing ? runtime.immutable_unmapped_word : g_unmapped_load_probe.load(std::memory_order_acquire); !eud_read && unmapped && unmapped(address)) {
		static std::atomic_flag noted=ATOMIC_FLAG_INIT;
		if (!noted.test_and_set(std::memory_order_relaxed)) std::fprintf(stderr,"GUEST_SRT_UNMAPPED_ZERO address=%llx\n",(unsigned long long)address);
		value=0; return true;
	}
	if (!runtime.read_specialization_memory(runtime.userdata,address,word)) return false;
	value=word[0]; return true;
}
static bool WalkPortableSrt(const ResourcePlan& plan,const SrtRuntime& runtime,std::vector<uint32_t>& flat,std::vector<std::pair<uint64_t,uint64_t>>* reads) {
	const Inst* failed_inst=nullptr;
	uint64_t refused_address=0,refused_loads=0;
	const auto refuse=[&](const char* phase,size_t index=0,uint32_t word=0) {
		// Trace: names the refused step once per shader, stage and phase (32 lines at most).
		static std::array<std::atomic<uint64_t>,32> traced{};
		const uint64_t key=(plan.shader_hash^(uint64_t(plan.stage)<<56)^(reinterpret_cast<uintptr_t>(phase)*0x9e3779b97f4a7c15ull))|1u;
		for (auto& slot:traced) {
			uint64_t seen=slot.load(std::memory_order_relaxed);
			if (!seen && slot.compare_exchange_strong(seen,key,std::memory_order_relaxed)) {
				const auto opcode=failed_inst ? ValueOpcodeName(failed_inst->GetOpcode()) : std::string_view{"none"};
				std::fprintf(stderr,"GUEST_SRT_WALK_REFUSED hash=%016llx stage=%u shader=%llx phase=%s index=%zu word=%u opcode=%.*s reader_refused=%llu address=%llx eud=%u user_data=%zu\n",
				             static_cast<unsigned long long>(plan.shader_hash),unsigned(plan.stage),static_cast<unsigned long long>(runtime.shader_base),phase,index,word,
				             int(opcode.size()),opcode.data(),static_cast<unsigned long long>(refused_loads),static_cast<unsigned long long>(refused_address),
				             unsigned(runtime.eud_pointer_address!=0),runtime.user_data.size());
				break;
			}
			if (seen==key) break;
		}
		if (runtime.eud_pointer_address) {
			const auto opcode=failed_inst ? ValueOpcodeName(failed_inst->GetOpcode()) : std::string_view{"none"};
			const auto reg=failed_inst && failed_inst->GetOpcode()==ValueOpcode::GetUserData
			    ? int(RegIndex(failed_inst->Arg(0).ScalarRegister())) : -1;
			std::fprintf(stderr,"GUEST_DRAW_INDIRECT_EUD_WALK shader=%llx phase=%s index=%zu word=%u opcode=%.*s sgpr=%d user_base=%u user_count=%u user_size=%zu\n",
			             static_cast<unsigned long long>(runtime.shader_base),phase,index,word,int(opcode.size()),opcode.data(),reg,
			             unsigned(plan.user_data_base),unsigned(plan.user_data_count),runtime.user_data.size());
		}
		return false;
	};
	if (!plan.srt_plan_complete || plan.value_storage.size()>65536 || plan.descriptor_sources.size()>4096 || plan.control_flow.size()>8192 || plan.info.images.size()>4096) return refuse("plan_shape");
	const auto count=plan.value_storage.size();
	for (const auto& inst:plan.value_storage) if (inst.WalkOutput()>=count) return refuse("walk_offset",inst.WalkOutput());
	std::vector<uint64_t> scratch((OutputOffset(plan)+count*8+7)/8,0),values(count,UINT64_MAX);
	std::vector<uint8_t> state(count,0), eud_origin(runtime.eud_bytes ? count : 0,0);
	std::vector<std::pair<uint64_t,uint64_t>> observed_reads;
	auto eud_address=runtime.eud_address;
	std::array<uint32_t,2> eud_pointer{};
	if (const auto slot=runtime.eud_pointer_address) {
		if (!runtime.eud_bytes || (slot&3) || !Common::GuestMemory::Valid(slot,sizeof(eud_pointer)) ||
		    !runtime.read_specialization_memory) return refuse("pointer_slot");
		const auto captured=runtime.require_reader_backing ? nullptr : g_captured_load_reader.load(std::memory_order_acquire);
		if (!(captured && captured(&plan,runtime.shader_base,runtime.user_data,slot,eud_pointer)) &&
		    !runtime.read_specialization_memory(runtime.userdata,slot,eud_pointer)) return refuse("pointer_read");
		// The scalar address resource uses only the low 48 bits of the SGPR pair.
		eud_address=uint64_t(eud_pointer[0])|(uint64_t(eud_pointer[1]&0xffffu)<<32);
		if (!eud_address || (eud_address&3) || !Common::GuestMemory::Valid(eud_address,runtime.eud_bytes)) {
			std::fprintf(stderr,"GUEST_DRAW_INDIRECT_EUD_PAIR slot=%llx lo=%08x hi=%08x bytes=%u\n",
			             static_cast<unsigned long long>(slot),eud_pointer[0],eud_pointer[1],runtime.eud_bytes);
			return refuse("table_range");
		}
		observed_reads.emplace_back(slot,sizeof(eud_pointer));
	}
	uint64_t budget=1000000;
	bool invalid_eud_read=false;
	// As the x86 walker, a lane read is evaluated under its mask, which is true on the lane it reads. Results are kept per mask;
	// masked marks those that depend on it, the others also hold outside the lane read.
	struct Kept { uint8_t state=0; bool masked=false; uint64_t value=0; };
	struct LaneRead { Value mask; std::unordered_map<uint32_t,Kept> values; };
	std::vector<LaneRead> lane_reads;
	std::optional<WalkerAnalysis> analysis;
	size_t lane=SIZE_MAX;
	bool masked=false;
	const auto from_eud=[&](Value value) {
		const auto* inst=value.Resolve().TryInstruction();
		return inst && inst->WalkOutput()<eud_origin.size() && eud_origin[inst->WalkOutput()];
	};
	const auto evaluate=[&](auto&& self,Value value,uint64_t& out,unsigned depth)->bool {
		if (!budget || depth>512) return false;
		--budget;
		value=value.Resolve();
		if (value.IsImmediate()) return ImmediateBits(value,out);
		const auto context=lane;
		if (context!=SIZE_MAX && value==lane_reads[context].mask) { out=1; masked=true; return true; }
		const auto* inst=value.TryInstruction();
		if (!inst || inst->WalkOutput()>=count) return false;
		const auto index=inst->WalkOutput();
		const auto kept=context==SIZE_MAX ? Kept{state[index],false,values[index]} : lane_reads[context].values[index];
		masked|=kept.masked;
		if (kept.state==2) { out=kept.value; return true; }
		if (kept.state) {
			if (!failed_inst) failed_inst=inst;
			return false;
		}
		if (context==SIZE_MAX) state[index]=1; else lane_reads[context].values[index].state=1;
		const bool outer_masked=std::exchange(masked,false);
		const auto* first_failed=failed_inst;
		bool derived_from_eud=false;
		const auto read=[&](Value source,uint64_t& result,bool track=true) {
			if (!self(self,source,result,depth+1)) return false;
			if (track && !eud_origin.empty()) derived_from_eud|=from_eud(source);
			return true;
		};
		const auto arg=[&](size_t i,uint64_t& result,bool track=true) { return i<inst->NumArgs() && read(inst->Arg(i),result,track); };
		// Evaluates source as a lane read under mask does; the result does not depend on the mask of this context.
		const auto under=[&](Value mask,Value source,uint64_t& result) {
			mask=mask.Resolve();
			const bool outer=masked;
			lane=SIZE_MAX;
			if (!mask.IsImmediate()) {
				const auto found=std::ranges::find(lane_reads,mask,&LaneRead::mask);
				lane=size_t(found-lane_reads.begin());
				if (found==lane_reads.end()) lane_reads.push_back({mask,{}});
			}
			const bool ok=read(source,result);
			lane=context;
			masked=outer;
			return ok;
		};
		// Only a factor of the mask that the host never evaluates is true by itself: one that fails at run time stays unknown.
		const auto guard=[&](Value condition,uint64_t& result) {
			if (context!=SIZE_MAX && IsMaskFactor(condition,lane_reads[context].mask)) {
				if (!analysis) analysis.emplace(plan);
				if (analysis->Unknown(condition,lane_reads[context].mask)) { result=1; masked=true; return true; }
			}
			return read(condition,result,false);
		};
		uint64_t a=0,b=0,c=0;
		// A deciding operand, nonzero for Or and zero for And, fixes the result whatever the other one is.
		const auto logical=[&](bool conjunction) {
			const bool left=arg(0,a);
			if (left && (a!=0)!=conjunction) { out=!conjunction; return true; }
			const bool right=arg(1,b);
			if (right && (b!=0)!=conjunction) { out=!conjunction; return true; }
			if (left) { out=conjunction; return right; }
			// Only lanes satisfying the unknown left factor can make a conjunction true.
			out=0;
			return conjunction && under(inst->Arg(0),inst->Arg(1),b) && b==0;
		};
		bool known=false;
		switch (inst->GetOpcode()) {
			case ValueOpcode::GetUserData: {
				const auto reg=RegIndex(inst->Arg(0).ScalarRegister());
				known=reg>=plan.user_data_base && reg-plan.user_data_base<runtime.user_data.size() && reg-plan.user_data_base<plan.user_data_count;
				if (known) {
					out=runtime.user_data[reg-plan.user_data_base];
					derived_from_eud=reg-plan.user_data_base==runtime.eud_sgpr;
				}
				break;
			}
			case ValueOpcode::GetShaderBase: out=runtime.shader_base; known=true; break;
			case ValueOpcode::Identity:
			case ValueOpcode::ConditionRef:
			case ValueOpcode::BitCastU32F32:
			case ValueOpcode::BitCastF32U32: known=arg(0,out); break;
			case ValueOpcode::ReadFirstLane: known=inst->NumArgs()==2 && under(inst->Arg(1),inst->Arg(0),out); break;
            case ValueOpcode::CompositeConstructU64: known=arg(0,a)&&arg(1,b); out=uint64_t(uint32_t(a))|(uint64_t(uint32_t(b))<<32); break;
            case ValueOpcode::CompositeExtractU64: known=arg(0,a)&&arg(1,b)&&b<2; if (known) out=uint32_t(a>>(b*32)); break;
            case ValueOpcode::LoadAddressU32:
            case ValueOpcode::ReadConstBuffer:
            case ValueOpcode::LoadBufferU32: {
                if (!IsRawRead(plan,*inst) || !runtime.read_specialization_memory) break;
                const auto* handle=inst->Arg(0).ResolveInstruction();
                const bool buffer=inst->GetOpcode()!=ValueOpcode::LoadAddressU32;
                const bool vector=inst->GetOpcode()==ValueOpcode::LoadBufferU32;
                if (!handle || handle->GetOpcode()!=(buffer ? ValueOpcode::GetBufferResource : ValueOpcode::GetAddressResource) || handle->NumArgs()!=(buffer ? 4u : 2u)) break;
                if (vector) { if (!guard(inst->Arg(4),a)) break; if (!a) { out=0; known=true; break; } }
                std::array<uint64_t,4> descriptor{}; bool complete=true;
                for (size_t word=0;word<handle->NumArgs();++word) complete=complete&&self(self,handle->Arg(word),descriptor[word],depth+1);
                if (!complete || !arg(1,a,false)) break;
                const auto immediate=int64_t(int32_t(plan.memory_info[inst->Flags<MemoryFlags>().index].offset))&~int64_t(3);
                if (buffer && immediate<0) break;
                const uint64_t base=(uint64_t(uint32_t(descriptor[1])&0xffffu)<<32)|(uint32_t(descriptor[0])&~3u);
                const uint64_t offset=uint32_t(a)&~3u;
                if (buffer) {
                    const auto stride=(uint32_t(descriptor[1])>>16)&0x3fff;
                    if (vector && ((uint32_t(descriptor[1])&0x80000000u) || (uint32_t(descriptor[3])&((1u<<23)|0xf0000000u)))) break;
                    if (vector && (stride<=uint64_t(immediate) || !(uint32_t(descriptor[3])&(0x7fu<<12)) || !uint32_t(descriptor[2]))) { known=true; out=0; break; }
                    const uint64_t limit=uint64_t(uint32_t(descriptor[2]))*(stride ? stride : 1u);
                    if (offset+uint64_t(immediate)+4>limit) { known=true; out=0; break; }
                }
                if (immediate<0 && uint64_t(-immediate)>base+offset) break;
                const uint64_t address=base+offset+uint64_t(immediate);
                // A load that does not depend on the mask is the one outside the lane read: one read, one result.
                if (context!=SIZE_MAX && !masked && state[index]>1) { known=state[index]==2; out=values[index]; break; }
                // The low EUD word identifies the table, in the base or in the displacement, for address and buffer views alike;
                // other pointers may share its high word. Checked after a view's own limit, which yields zero without a read,
                // and before any effective read, so no view reads past the table.
                const bool eud_read=runtime.eud_bytes &&
                    (base==eud_address || from_eud(handle->Arg(0)) || from_eud(handle->Arg(1)) || from_eud(inst->Arg(1)));
                if (eud_read && (runtime.eud_bytes<4 || address<eud_address ||
                                 address-eud_address>runtime.eud_bytes-4)) {
                    if (!invalid_eud_read) std::fprintf(stderr,"GUEST_DRAW_EUD_RANGE address=%llx base=%llx bytes=%u\n",static_cast<unsigned long long>(address),static_cast<unsigned long long>(eud_address),runtime.eud_bytes);
                    invalid_eud_read=true;
                    break;
                }
                if (address>=uint64_t{1}<<48 || (address&3)) break;
                // The fused GS prologue reads these words from the same owned snapshot.
                if (const auto slot=runtime.eud_pointer_address; slot && !buffer && (address==slot || address==slot+4)) {
                    out=eud_pointer[(address-slot)/4];
                    derived_from_eud=address==slot;
                    known=true;
                    break;
                }
                uint32_t word=0;
                known=LoadPortableSrtWord(plan,runtime,address,eud_read,word);
                if (known) {
                    out=word; observed_reads.emplace_back(address,4);
                }
                else {
                    if (!refused_loads++) refused_address=address;
                    if (eud_read) invalid_eud_read=true;
                }
                break;
            }
			case ValueOpcode::Phi: {
				const auto invariant=ResolveInvariantPhi(plan,value);
				known=!invariant.IsEmpty() && invariant.Resolve()!=value && read(invariant,out);
				break;
			}
			case ValueOpcode::SelectU1:
			case ValueOpcode::SelectU32:
			case ValueOpcode::SelectF32: known=guard(inst->Arg(0),a)&&arg(a ? 1 : 2,out); break;
			case ValueOpcode::CompositeExtractU32x2:
			case ValueOpcode::CompositeExtractU32x3:
			case ValueOpcode::CompositeExtractU32x4: {
				const auto* source=inst->Arg(0).ResolveInstruction();
				known=source && arg(1,a,false) && a<source->NumArgs() && (source->GetOpcode()==ValueOpcode::CompositeConstructU32x2 || source->GetOpcode()==ValueOpcode::CompositeConstructU32x3 || source->GetOpcode()==ValueOpcode::CompositeConstructU32x4) && read(source->Arg(a),out);
				break;
			}
			case ValueOpcode::IAdd32: known=arg(0,a)&&arg(1,b); out=uint32_t(a+b); break;
			case ValueOpcode::IAdd64: known=arg(0,a)&&arg(1,b); out=a+b; break;
			case ValueOpcode::ISub32: known=arg(0,a)&&arg(1,b); out=uint32_t(a-b); break;
			case ValueOpcode::ISub64: known=arg(0,a)&&arg(1,b); out=a-b; break;
			case ValueOpcode::IMul32: known=arg(0,a)&&arg(1,b); out=uint32_t(a*b); break;
			case ValueOpcode::UDiv32: known=arg(0,a)&&arg(1,b)&&uint32_t(b); if(known) out=uint32_t(a)/uint32_t(b); break;
			case ValueOpcode::ShiftLeftLogical32: known=arg(0,a)&&arg(1,b); out=uint32_t(a)<<(b&31); break;
			case ValueOpcode::ShiftRightLogical32: known=arg(0,a)&&arg(1,b); out=uint32_t(a)>>(b&31); break;
			case ValueOpcode::ShiftRightArithmetic32: known=arg(0,a)&&arg(1,b); out=uint32_t(int32_t(a)>>(b&31)); break;
			case ValueOpcode::ShiftLeftLogical64: known=arg(0,a)&&arg(1,b); out=a<<(b&63); break;
			case ValueOpcode::ShiftRightLogical64: known=arg(0,a)&&arg(1,b); out=a>>(b&63); break;
			case ValueOpcode::BitwiseAnd32: known=arg(0,a)&&arg(1,b); out=uint32_t(a&b); break;
			case ValueOpcode::BitwiseAnd64: known=arg(0,a)&&arg(1,b); out=a&b; break;
			case ValueOpcode::BitwiseOr32: known=arg(0,a)&&arg(1,b); out=uint32_t(a|b); break;
			case ValueOpcode::BitwiseXor32: known=arg(0,a)&&arg(1,b); out=uint32_t(a^b); break;
			case ValueOpcode::BitwiseNot32: known=arg(0,a); out=~uint32_t(a); break;
			case ValueOpcode::LogicalNot: known=arg(0,a); out=!a; break;
			case ValueOpcode::LogicalAnd: known=logical(true); break;
			case ValueOpcode::LogicalOr: known=logical(false); break;
			case ValueOpcode::LogicalXor: known=arg(0,a)&&arg(1,b); out=bool(a)!=bool(b); break;
			case ValueOpcode::IEqual32: known=arg(0,a)&&arg(1,b); out=uint32_t(a)==uint32_t(b); break;
			case ValueOpcode::INotEqual32: known=arg(0,a)&&arg(1,b); out=uint32_t(a)!=uint32_t(b); break;
			// No U32 is below zero and every U32 is at least zero: a zero bound needs no other operand.
			case ValueOpcode::ULessThan32: known=arg(1,b)&&(!uint32_t(b)||arg(0,a)); out=uint32_t(a)<uint32_t(b); break;
			case ValueOpcode::ULessThanEqual32: known=arg(0,a)&&(!uint32_t(a)||arg(1,b)); out=uint32_t(a)<=uint32_t(b); break;
			case ValueOpcode::UGreaterThan32: known=arg(0,a)&&arg(1,b); out=uint32_t(a)>uint32_t(b); break;
			case ValueOpcode::UGreaterThanEqual32: known=arg(0,a)&&arg(1,b); out=uint32_t(a)>=uint32_t(b); break;
			case ValueOpcode::UMin32: known=arg(0,a)&&arg(1,b); out=std::min(uint32_t(a),uint32_t(b)); break;
			case ValueOpcode::UMax32: known=arg(0,a)&&arg(1,b); out=std::max(uint32_t(a),uint32_t(b)); break;
			case ValueOpcode::BitFieldUExtract: known=arg(0,a)&&arg(1,b)&&arg(2,c)&&b+c<=32; if(known) out=c ? uint32_t(a>>b)&(UINT32_MAX>>(32-c)) : 0; break;
			// The remaining uniform operations of the x86 walker (WalkerCompiler::EmitStrict), with the same results.
			case ValueOpcode::BitFieldSExtract: known=arg(0,a)&&arg(1,b)&&arg(2,c)&&b+c<=32; if(known) out=c ? uint32_t(int32_t(uint32_t(a)<<(32-b-c))>>(32-c)) : 0; break;
			case ValueOpcode::BitFieldInsert: {
				uint64_t width=0;
				known=arg(0,a)&&arg(1,b)&&arg(2,c)&&arg(3,width)&&c+width<=32;
				if (known) { const uint64_t mask=((uint64_t{1}<<width)-1)<<c; out=uint32_t((a&~mask)|((b<<c)&mask)); }
				break;
			}
			case ValueOpcode::UMulHi: known=arg(0,a)&&arg(1,b); out=(uint64_t(uint32_t(a))*uint32_t(b))>>32; break;
			case ValueOpcode::SMin32: known=arg(0,a)&&arg(1,b); out=uint32_t(std::min(int32_t(a),int32_t(b))); break;
			case ValueOpcode::SMax32: known=arg(0,a)&&arg(1,b); out=uint32_t(std::max(int32_t(a),int32_t(b))); break;
			case ValueOpcode::ShiftRightArithmetic64: known=arg(0,a)&&arg(1,b); out=uint64_t(int64_t(a)>>(b&63)); break;
			case ValueOpcode::IEqual64: known=arg(0,a)&&arg(1,b); out=a==b; break;
			case ValueOpcode::INotEqual64: known=arg(0,a)&&arg(1,b); out=a!=b; break;
			case ValueOpcode::SLessThan32: known=arg(0,a)&&arg(1,b); out=int32_t(a)<int32_t(b); break;
			case ValueOpcode::SGreaterThanEqual32: known=arg(0,a)&&arg(1,b); out=int32_t(a)>=int32_t(b); break;
			case ValueOpcode::ConvertF32U32: known=arg(0,a); out=std::bit_cast<uint32_t>(float(uint32_t(a))); break;
			// Conversions to integers saturate and map NaN to zero.
			case ValueOpcode::ConvertU32F32: {
				known=arg(0,a);
				const auto x=std::bit_cast<float>(uint32_t(a));
				out=!(x>0.0f) ? 0u : x>=4294967296.0f ? UINT32_MAX : uint32_t(x);
				break;
			}
			case ValueOpcode::ConvertS32F32: {
				known=arg(0,a);
				const auto x=std::bit_cast<float>(uint32_t(a));
				out=uint32_t(x!=x ? 0 : x>=2147483648.0f ? INT32_MAX : x<-2147483648.0f ? INT32_MIN : int32_t(x));
				break;
			}
			case ValueOpcode::FPMul32: known=arg(0,a)&&arg(1,b); out=std::bit_cast<uint32_t>(std::bit_cast<float>(uint32_t(a))*std::bit_cast<float>(uint32_t(b))); break;
			case ValueOpcode::FPTrunc32: known=arg(0,a); out=std::bit_cast<uint32_t>(std::trunc(std::bit_cast<float>(uint32_t(a)))); break;
			// Normal positive powers of two have exact normal reciprocals in every FP mode.
			case ValueOpcode::FPRecipIFlag32: known=arg(0,a)&&!(a&0x807fffffu)&&(a>>23) && (a>>23)<254; if(known) out=(254-(a>>23))<<23; break;
			case ValueOpcode::FPIsNan32: known=arg(0,a); out=(a&0x7fffffffu)>0x7f800000u; break;
			case ValueOpcode::FPOrdLessThanEqual32:
			case ValueOpcode::FPOrdGreaterThanEqual32: {
				known=arg(0,a)&&arg(1,b);
				if (inst->Flags<FPCompareFlags>().flush_input_denorms) {
					for (auto* bits:{&a,&b}) if ((*bits&0x7fffffffu)<0x00800000u) *bits&=0x80000000u;
				}
				const auto x=std::bit_cast<float>(uint32_t(a)),y=std::bit_cast<float>(uint32_t(b));
				out=inst->GetOpcode()==ValueOpcode::FPOrdLessThanEqual32 ? x<=y : x>=y;
				break;
			}
			default: break;
		}
		if (context!=SIZE_MAX) lane_reads[context].values[index]={uint8_t(known ? 2 : 3),masked,out};
		if (context==SIZE_MAX || (known && !masked)) { state[index]=known ? 2 : 3; values[index]=out; }
		if (known) failed_inst=first_failed;
		else if (!failed_inst) failed_inst=inst;
		if (known) {
			if (!eud_origin.empty()) eud_origin[index]|=derived_from_eud;
		}
		masked|=outer_masked;
		return known;
	};
	std::vector<uint8_t> reachable(plan.control_flow.size(),0);
	std::vector<uint32_t> queue;
	if (!reachable.empty()) { reachable[0]=1; queue.push_back(0); }
	for (size_t i=0;i<queue.size();++i) {
		const auto& block=plan.control_flow[queue[i]];
		uint64_t condition=0;
		const bool decided=!block.condition.IsEmpty() && evaluate(evaluate,block.condition,condition,0);
		for (size_t edge=0;edge<block.successors.size();++edge) {
			if (decided && block.successors.size()==2 && edge!=(condition ? 0u : 1u)) continue;
			const auto successor=block.successors[edge];
			if (successor>=reachable.size()) {
				failed_inst=nullptr;
				return refuse("successor",successor);
			}
			if (!reachable[successor]) { reachable[successor]=1; queue.push_back(successor); }
		}
	}
	const auto active=[&](uint32_t index,bool image) {
		bool listed=false,live=false;
		for (size_t i=0;i<plan.control_flow.size();++i) {
			const auto& members=image ? plan.control_flow[i].images : plan.control_flow[i].sources;
			if (std::find(members.begin(),members.end(),index)!=members.end()) { listed=true; live|=reachable[i]; }
		}
		return !listed || live;
	};
	auto* bytes=reinterpret_cast<uint8_t*>(scratch.data());
	for (uint32_t source=0;source<plan.descriptor_sources.size();++source) {
		bytes[ActiveOffset(plan)+source]=active(source,false);
		if (!bytes[ActiveOffset(plan)+source]) continue;
		const auto& descriptor=plan.descriptor_sources[source];
		failed_inst=nullptr;
		if (descriptor.dword_count>8) return refuse("descriptor_size",source);
		if (descriptor.indirect_descriptor) return refuse("descriptor_indirect",source);
		for (uint32_t word=0;word<descriptor.dword_count;++word) {
			uint64_t value=0;
			failed_inst=nullptr;
			if (!evaluate(evaluate,descriptor.dwords[word],value,0) || value>UINT32_MAX)
				return refuse("descriptor_word",source,word);
			const auto result=uint32_t(value);
			std::memcpy(bytes+source*DescriptorStride+word*4,&result,4);
		}
		// The known DWORD is 1 + the DWORD count (WalkedDescriptor), as the x86 walker writes it.
		const uint32_t known=1u+descriptor.dword_count;
		std::memcpy(bytes+source*DescriptorStride+32,&known,4);
	}
	for (uint32_t image=0;image<plan.info.images.size();++image) bytes[ActiveOffset(plan)+plan.descriptor_sources.size()+image]=active(image,true);
	std::vector<uint32_t> result;
	for (const auto& read:plan.srt_reads) {
		failed_inst=nullptr;
		if (read.flat_offset>=65536) return refuse("flat_offset",read.flat_offset);
		uint64_t value=0;
		if (!evaluate(evaluate,read.value,value,0) || value>UINT32_MAX)
			return refuse("flat_read",read.flat_offset);
		if (result.size()<=read.flat_offset) result.resize(read.flat_offset+1);
		result[read.flat_offset]=uint32_t(value);
	}
	for (const auto& inst:plan.value_storage) {
		uint64_t value=UINT64_MAX;
		if (!evaluate(evaluate,Value(const_cast<Inst*>(&inst)),value,0)) value=UINT64_MAX;
		std::memcpy(bytes+OutputOffset(plan)+inst.WalkOutput()*8,&value,8);
	}
	if (!budget || invalid_eud_read) {
		failed_inst=nullptr;
		return refuse(!budget ? "budget" : "eud_read");
	}
	plan.srt_scratch=std::move(scratch);
	flat=std::move(result);
	if (reads) reads->insert(reads->end(),observed_reads.begin(),observed_reads.end());
	return true;
}
