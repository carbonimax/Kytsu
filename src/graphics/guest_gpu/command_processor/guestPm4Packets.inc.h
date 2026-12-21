// Guest packets are copied and validated before their handlers see them.
std::optional<uint32_t> Pm4Execution::ReadPacketHeader(std::span<const uint32_t> packet) noexcept {
 if (packet.empty()) return std::nullopt;
 const auto h=packet.front();
 if (h==0x80000000u || (Pm4::PacketSizeDw(h)==1u && (h>>30u)==3u && packet.size()==1u)) return h;
 if ((h>>30u)!=3u || KYTY_PM4_LEN(h)<2u || KYTY_PM4_LEN(h)>packet.size()) return std::nullopt;
 return h;
}
LibKernel::Memory::DirectCpuStatus Pm4Execution::CopyGuestPm4Words(uint32_t offset,std::span<uint32_t> words) const {
 using namespace LibKernel::Memory;
 if (!m_root_owner) return DirectCpuStatus::UnsupportedDomain;
 const auto root=m_root_owner->Commands();
 if (offset>=root.size() || words.size()>root.size()-offset) return DirectCpuStatus::InvalidRange;
 const auto address=m_root_owner->GuestAddress()+uint64_t(offset)*4;
 DirectCpuLease lease;
 auto status=AcquireDirectCpuPm4ReadSpan(address,words.size_bytes(),lease,true);
 if (status==DirectCpuStatus::Ready) status=PrepareDirectCpu(lease);
 if (status==DirectCpuStatus::Ready) status=lease.CopyReadSpan(words);
 return status;
}
LibKernel::Memory::DirectCpuStatus Pm4Execution::SnapshotGuestPacket(uint32_t offset,std::vector<uint32_t>& out) const {
#if defined(KYTY_FEX_GUEST)
 if(Common::GuestMemory::DirectGuestPm4()) return SnapshotGuestPacketDirect(offset,out);
#endif
 return SnapshotGuestPacketCurrent(offset,out);
}
#if defined(KYTY_FEX_GUEST)
// DirectGuestBits bit 2: the packet copied twice with no lease, operation mutex or PrepareDirectCpu. Only Ready comes
// from the direct copy; a fault, a torn copy or a header it cannot vouch for takes the current path, judge of every refusal.
// In this build it always does: ReadGuestDirect copies nothing (see Common::GuestMemory::DirectGuestBits).
LibKernel::Memory::DirectCpuStatus Pm4Execution::SnapshotGuestPacketDirect(uint32_t offset,std::vector<uint32_t>& out) const {
 using namespace LibKernel::Memory;
 using Loader::FexGuest::DirectGuestRead;
 namespace P=PerfStats;
 if(!m_root_owner || offset>=GuestRootCommands().size()) return SnapshotGuestPacketCurrent(offset,out);
 const size_t root_size=GuestRootCommands().size();
 const auto address=GuestRootAddress()+uint64_t(offset)*sizeof(uint32_t);
 thread_local std::vector<uint32_t> direct;
 uint32_t header=0;
 auto read=Loader::FexGuest::ReadGuestDirect(2u,address,{&header,1});
 const uint32_t count=header==0x80000000u ? 1u : Pm4::PacketSizeDw(header);
 if(read==DirectGuestRead::Served && ((header!=0x80000000u && (header>>30u)!=3u) || !count || count>root_size-offset)) read=DirectGuestRead::Off;
 if(read==DirectGuestRead::Served) {
  direct.resize(count);
  read=Loader::FexGuest::ReadGuestDirect(2u,address,direct);
  if(read==DirectGuestRead::Served && direct.front()!=header) read=DirectGuestRead::Torn;
  if(read==DirectGuestRead::Served && !ReadPacketHeader(direct)) read=DirectGuestRead::Off;
 }
 if(read!=DirectGuestRead::Served) {
  if(read!=DirectGuestRead::Off) P::Add(read==DirectGuestRead::Fault ? P::Counter::DirectPm4Fault : P::Counter::DirectPm4Torn,1);
  return SnapshotGuestPacketCurrent(offset,out);
 }
 P::Add(P::Counter::DirectPm4Served,1);
 out.assign(direct.begin(),direct.end());return DirectCpuStatus::Ready;
}
#endif
LibKernel::Memory::DirectCpuStatus Pm4Execution::SnapshotGuestPacketCurrent(uint32_t offset,std::vector<uint32_t>& out) const {
 using namespace LibKernel::Memory;
 if(!m_root_owner) return DirectCpuStatus::UnsupportedDomain;
 const auto root=GuestRootCommands();
 if(offset>=root.size()) return DirectCpuStatus::InvalidRange;
 const auto address=GuestRootAddress()+uint64_t(offset)*sizeof(uint32_t);
 const auto in_page=std::min<uint64_t>(root.size()-offset,(TRACKER_PAGE_SIZE-address%TRACKER_PAGE_SIZE)/sizeof(uint32_t));
 DirectCpuLease prefix;
 auto status=AcquireDirectCpuPm4ReadSpan(address,in_page*sizeof(uint32_t),prefix,true);
 if(status==DirectCpuStatus::Ready) status=PrepareDirectCpu(prefix);
 if(status==DirectCpuStatus::RetryMutation || status==DirectCpuStatus::RetryAuthority) return status;
 const bool reuse=status==DirectCpuStatus::Ready;
 if(!reuse) prefix={};
 std::array<uint32_t,1> header{};
 status=reuse ? prefix.CopyPm4ReadPrefix(header) : CopyGuestPm4Words(offset,header);
 if (status!=DirectCpuStatus::Ready) return status;
 const uint32_t count=header[0]==0x80000000u ? 1u : Pm4::PacketSizeDw(header[0]);
 if ((header[0]!=0x80000000u && (header[0]>>30u)!=3u) || !count || count>root.size()-offset) return DirectCpuStatus::InvalidRange;
 std::vector<uint32_t> packet(count);
 if(reuse && count<=in_page) {
  status=prefix.CopyPm4ReadPrefix(packet);
 } else {
  prefix={};
  status=CopyGuestPm4Words(offset,packet);
 }
 if (status!=DirectCpuStatus::Ready) return status;
 if (packet.front()!=header[0]) return DirectCpuStatus::CoherenceUnavailable;
 if (!ReadPacketHeader(packet)) return DirectCpuStatus::InvalidRange;
 if (reuse && count<=in_page && PerfStats::Enabled()) PerfStats::Add(PerfStats::Counter::CpPm4ReadLeaseReuses,1);
 out=std::move(packet);
 return DirectCpuStatus::Ready;
}
bool Pm4Execution::IndirectComputeGroup::MatchesPacket(uint32_t cursor,std::span<const uint32_t> packet) const noexcept {
 if(cursor<offset || cursor-offset>=words.size() || packet.empty() || packet.size()>words.size()-(cursor-offset)) return false;
 return std::ranges::equal(packet,std::span(words).subspan(cursor-offset,packet.size()));
}
bool Pm4Execution::SnapshotIndirectComputeGroup(uint32_t offset,IndirectComputeGroup& group,LibKernel::Memory::DirectCpuStatus* copied) const {
 const auto status=CopyGuestPm4Words(offset,group.words);
 if(copied) *copied=status;
 if(status!=LibKernel::Memory::DirectCpuStatus::Ready) return false;
 constexpr auto registers=IndirectComputeGroup::RegisterOffset;
 constexpr std::array offsets{0u,registers,registers+IndirectComputeGroup::RegisterWords,26u,30u,IndirectComputeGroup::Stride};
 constexpr std::array headers{0xc0011600u,0xc0036300u,0xc0107600u,0xc0021102u,0xc0004200u};
 for(size_t stage=0;stage<group.tail.size();++stage) {
  const auto words=std::span(group.words).subspan(stage*IndirectComputeGroup::Stride,IndirectComputeGroup::Stride);
  for(size_t i=0;i<headers.size();++i) {
   const auto packet=words.subspan(offsets[i],offsets[i+1]-offsets[i]);
   if(packet.front()!=headers[i] || (i!=1 && !GuestPacketSupported(packet,true))) return false;
  }
  if(words[1] || words[2]!=0x41 || words[6]!=0x80000000u || words[7]!=10 ||
     words[9]!=Pm4::COMPUTE_USER_DATA_0 || words[27]!=1 || (words[28]&7u) || (words[29]&~0xffffu) || words[31])
   return false;
  auto& next=group.tail[stage];
  next.table=uint64_t(words[4])|(uint64_t(words[5])<<32);
  next.args=uint64_t(words[28])|(uint64_t(words[29])<<32);
  if(!next.table || (next.table&3u) || !Common::GuestMemory::Valid(next.table,80) ||
     !next.args || !Common::GuestMemory::Valid(next.args,12)) return false;
 }
 const auto last=std::span(group.words).last<4>();
 if(last[0]!=headers[0] || last[1] || last[2]!=0x41 || last[3]!=0xc0064900u) return false;
 group.offset=offset;
 return true;
}
void Pm4Execution::RetainIndirectComputeRegisterPacket(IndirectComputeGroup& group) const {
 using namespace LibKernel::Memory;
 const auto address=GuestRootAddress()+(uint64_t(group.offset)+IndirectComputeGroup::RegisterOffset)*sizeof(uint32_t);
 DirectCpuLease lease;
 if(AcquireDirectCpuPm4ReadSpan(address,IndirectComputeGroup::RegisterWords*sizeof(uint32_t),lease)==DirectCpuStatus::Ready)
  group.register_packet.emplace(std::move(lease));
}
bool Pm4Execution::ReadRetainedIndirectComputeRegisterPacket(uint32_t offset,std::vector<uint32_t>& out) {
 using namespace LibKernel::Memory;
 if(!m_indirect_compute_group || !m_indirect_compute_group->register_packet) return false;
 auto& group=*m_indirect_compute_group;
 auto lease=std::move(*group.register_packet);
 group.register_packet.reset();
 if(offset!=group.offset+IndirectComputeGroup::RegisterOffset ||
    lease.GuestAddress()!=GuestRootAddress()+uint64_t(offset)*sizeof(uint32_t)) return false;
 std::array<uint32_t,IndirectComputeGroup::RegisterWords> current{};
 // The lease preserves the mapping. Check the renderer and read the live packet here.
 if(PrepareDirectCpu(lease)!=DirectCpuStatus::Ready ||
    lease.CopyPm4ReadPrefix(current)!=DirectCpuStatus::Ready || !group.MatchesPacket(offset,current)) return false;
 out.assign(current.begin(),current.end());
 if(PerfStats::BindProfEnabled()) std::fputs("GUEST_INDIRECT_COMPUTE_REGISTER_PACKET_REUSED\n",stderr);
 return true;
}
bool Pm4Execution::GuestComputeContinuation::MatchesPacket(uint32_t offset,std::span<const uint32_t> packet) const noexcept {
 if (offset>=words.size() || packet.empty() || packet.size()>words.size()-offset) return false;
 const auto header=words[offset];
 const auto count=header==0x80000000u ? 1u : Pm4::PacketSizeDw(header);
 return packet.size()==count && std::equal(packet.begin(),packet.end(),words.begin()+offset);
}
HW::ComputeShaderInfo Pm4Execution::GuestComputeContinuation::ConsumerRegisters(HW::ComputeShaderInfo producer) const noexcept {
 if (GlobalWriteback()) {
  const auto first_register=consumer_offset-38;
  for (const auto relative : {0u,4u,7u,10u,14u,17u}) {
   const auto offset=first_register+relative;
   for (uint32_t i=2;i<Pm4::PacketSizeDw(words[offset]);++i)
    SetComputeShaderRegister(producer.cs_regs,words[offset+1]+i-2,words[offset+i]);
  }
 }
 std::ranges::copy(user_data,producer.cs_user_sgpr.value);
 producer.cs_regs.wave_size=Pm4::ComputeWaveSize(mode);
 return producer;
}
std::optional<Pm4Execution::GuestComputeContinuation> Pm4Execution::SnapshotComputeContinuation(uint32_t dispatch_offset,const char** global_refusal) const {
 using LibKernel::Memory::DirectCpuStatus;
 const auto reject=[&](const char* reason) {
  if (global_refusal) *global_refusal=reason;
  return std::nullopt;
 };
 if (dispatch_offset>=GuestRootCommands().size()) return reject("offset");
 constexpr auto global_end=GuestComputeContinuation::GlobalWritebackConsumerOffset+5;
 std::array<uint32_t,GuestComputeContinuation::DwordCount> copy{};
 const auto copied=std::min(copy.size(),GuestRootCommands().size()-dispatch_offset);
 if (copied<global_end) return reject("root_length");
 const auto status=CopyGuestPm4Words(dispatch_offset,std::span(copy).first(copied));
 if (status!=DirectCpuStatus::Ready) {
  return reject(status==DirectCpuStatus::RetryAuthority ? "copy_authority" :
                status==DirectCpuStatus::RetryMutation ? "copy_mutation" : "copy_refused");
 }
 const auto pair=[](std::span<const uint32_t> p,size_t low) { return uint64_t(p[low])|(uint64_t(p[low+1])<<32); };
 const auto dispatch_supported=[](std::span<const uint32_t> packet) {
  return (packet[4]&1) && packet[1] && packet[2] && packet[3];
 };
 if (copy[5]==0xc0001030u) {
  const auto words=std::span<const uint32_t>(copy).first(copied);
  const bool second_release=copy[15]==0xc0064900u;
  const auto consumer_offset=second_release ? GuestComputeContinuation::GlobalSecondReleaseConsumerOffset : GuestComputeContinuation::GlobalWritebackConsumerOffset;
  if (copied<consumer_offset+5) return reject("root_length");
  const uint32_t event=second_release ? 23 : 15;
  const auto first_register=consumer_offset-38;
  if (second_release) {
   constexpr std::array release{0xc0064900u,0x0630e62fu,0x00010000u,0u,0u,0u,0u,0u};
   if (!std::ranges::equal(words.subspan(15,release.size()),release) || copy[33]!=0xc0001030u ||
       copy[35]!=0xc002102cu || !GuestPacketSupported(words.subspan(33,2),false) ||
       !GuestPacketSupported(words.subspan(35,4),false)) return reject("second_release");
  }
  const std::array offsets{0u,5u,7u,event,event+2,first_register-10,first_register,first_register+4,
                           first_register+7,first_register+10,first_register+14,first_register+17,first_register+22,consumer_offset};
  constexpr std::array headers{0xc0031500u,0xc0001030u,0xc0064900u,0xc0004600u,0xc0065800u,0xc008102cu,0xc0027600u,
                               0xc0017600u,0xc0017600u,0xc0027600u,0xc0017600u,0xc0037600u,0xc00e7600u,0xc0031500u};
  for (size_t i=0;i<headers.size();++i) {
   auto packet=words.subspan(offsets[i],Pm4::PacketSizeDw(headers[i]));
   if (packet.front()!=headers[i]) return reject("packet_header");
   if (!GuestPacketSupported(packet,false)) return reject("packet_admission");
  }
  const auto consumer=words.subspan(consumer_offset,5);
  const auto acquire=words.subspan(event+2,8);
  if (!dispatch_supported(copy) || !dispatch_supported(consumer) || copy[8]!=0x0630e528u || copy[9]!=0x40010000u ||
      copy[event+1]!=0x407u || acquire[1] || acquire[2] || acquire[3] || acquire[4] || acquire[5] || acquire[7]!=0x8000u ||
      copy[first_register+1]!=Pm4::COMPUTE_PGM_LO || copy[first_register+5]!=Pm4::COMPUTE_PACE_ID ||
      copy[first_register+8]!=Pm4::COMPUTE_PACE_ID || copy[first_register+11]!=Pm4::COMPUTE_PGM_RSRC1 ||
      copy[first_register+15]!=Pm4::COMPUTE_PGM_RSRC3 || copy[first_register+18]!=Pm4::COMPUTE_NUM_THREAD_X ||
      copy[first_register+23]!=Pm4::COMPUTE_USER_DATA_0) return reject("packet_fields");
  GuestComputeContinuation result{pair(copy,10),0,0,{}, {consumer[1],consumer[2],consumer[3]},consumer[4],copy,consumer_offset};
  std::copy_n(copy.begin()+first_register+24,result.user_data.size(),result.user_data.begin());
  return result;
 }
 if (global_refusal) *global_refusal="no_pop_marker";
 if (copied!=copy.size()) return std::nullopt;
 // shortcut: the two observed same-root packet sequences are admitted by exact shape.
 constexpr std::array offsets{0u,5u,17u,29u,31u,33u,45u,50u,62u,72u,80u,88u,
                              GuestComputeContinuation::ConsumerOffset,GuestComputeContinuation::DwordCount};
 constexpr std::array headers{0xc0031500u,0xc0064900u,0xc0079300u,0xc0004600u,0xc0004600u,0xc0004600u,
                              0xc0033700u,0xc0064900u,0xc0053c00u,0xc0065800u,0xc0065800u,0xc00e7600u,0xc0031500u};
 std::array<std::span<const uint32_t>,headers.size()> packets{};
 for (size_t i=0;i<headers.size();++i) {
  auto interval=std::span<const uint32_t>(copy).subspan(offsets[i],offsets[i+1]-offsets[i]);
  const auto count=Pm4::PacketSizeDw(headers[i]);
  if (interval.size()<count || interval.front()!=headers[i]) return std::nullopt;
  packets[i]=interval.first(count);
  if (!GuestPacketSupported(packets[i],true)) return std::nullopt;
  // The CP trace omits one-word NOPs, plain NOP payloads and internal-data tags.
  for (auto padding=interval.subspan(count);!padding.empty();) {
   const auto h=*padding.begin();
   const auto words=h==0x80000000u ? 1u : Pm4::PacketSizeDw(h);
   if (!words || words>padding.size() || (words!=1 && (h&0xc000ffffu)!=0xc0001000u &&
       h!=0xc0027904u && h!=0xc0017904u) || !GuestPacketSupported(padding.first(words),true)) return std::nullopt;
   padding=padding.subspan(words);
  }
 }
 const auto& [dispatch,release64,wait64,event1,event2,event3,write,release32,wait32,acquire,cache,sgpr,consumer]=packets;
 const auto label64=pair(release64,3),label32=pair(release32,3);
 if (!(dispatch[4]&1) || !dispatch[1] || !dispatch[2] || !dispatch[3] ||
     !(consumer[4]&1) || !consumer[1] || !consumer[2] || !consumer[3] ||
     release64[1]!=0x528u || release64[2]!=0x40010000u || wait64[1]!=0x04000013u ||
     pair(wait64,2)!=label64 || !TestWaitRegMemValue(pair(release64,5),pair(wait64,4),pair(wait64,6),3) ||
     event1[1]!=0x407u || event2[1]!=0x2eu || event3[1]!=0x2cu ||
     release32[1]!=0x514u || release32[2]!=0x20010000u || wait32[1]!=0x13u ||
     pair(write,2)!=label32 || pair(wait32,2)!=label32 || !TestWaitRegMemValue(release32[5],wait32[4],wait32[5],3) ||
     (label64<label32+4 && label32<label64+8) || sgpr[1]!=Pm4::COMPUTE_USER_DATA_0 ||
     acquire[1]!=0x80000000u || acquire[2]!=1 || acquire[3] || acquire[7]!=0x9000u || cache[7]!=0x380u) return std::nullopt;
 const auto wb=pair(acquire,4);
 if (wb>(Common::GuestMemory::Domain-256)/256) return std::nullopt;
 const auto writeback=wb*256;
 if (label32<writeback || label32-writeback>252) return std::nullopt;
 GuestComputeContinuation result{label64,label32,writeback,{}, {consumer[1],consumer[2],consumer[3]},consumer[4],copy};
 std::copy(sgpr.begin()+2,sgpr.end(),result.user_data.begin());
 return result;
}
bool Pm4Execution::GuestPacketSupported(std::span<const uint32_t> p,bool graphics,bool pushed) noexcept {
 const auto header=ReadPacketHeader(p);
 if (!header) return false;
 const auto h=*header;
 if (h==0x80000000u) return p.size()==1;
 if (KYTY_PM4_LEN(h)!=p.size()) return false;
 const auto address=[&](size_t low) { return uint64_t(p[low])|(uint64_t(p[low+1])<<32); };
 const auto scalar=[&](size_t low,uint64_t width) { const auto a=address(low); return a && a%width==0 && Common::GuestMemory::Valid(a,width); };
 if ((h&~1u)==0xc0031500u) return (p[4]&~(0x41u|0xa038u))==0;
 if (h==0xc0001024u || h==0xc0001030u) return p[1]==0;
 if (h==0xc0001200u) return graphics && p[1]==0;
 // PFP_SYNC_ME, R_WAIT_FLIP_DONE, R_FLIP and INDEX_BUFFER_SIZE carry no guest address; their handlers only sync, query video out or store state.
 if (h==0xc0004200u || h==0xc0051018u || h==0xc004105cu || h==0xc0001300u) return graphics;
 if (h==0xc0002a00u) return graphics && p[1]<=2;
 // INDEX_BASE only stores the address; the direct indexed draws below read the indices from the draw's lease batch.
 if (h==0xc0012600u) return graphics;
 // DRAW_INDEX_2 and DRAW_INDEX_OFFSET_2 use a DMA index source.
 if (h==0xc0042700u) return graphics && p[4]<=p[1] && !(p[5]&~0x20u);
 if (h==0xc0033500u) return graphics && p[3]<=p[1] && !(p[4]&~0x20u);
 // Single DRAW_INDEX_INDIRECT, DMA index source, with both offset destinations disabled.
 if (h==0xc0032500u) return graphics && !(p[1]&3u) && p[2]==Pm4::SH_NOP && p[3]==Pm4::SH_NOP && !p[4];
 // AgcDcbSetIndexSize form: HwUcSetIndexType keeps the size bits only; the 0x400 bit and cache policy are hints.
 if (h==0xc0017a00u && p[1]==(0x20000000u|Pm4::VGT_INDEX_TYPE)) return graphics && !(p[2]&~0x4c3u) && (p[2]&3u)<=2;
 if (h==0xc0011068u || h==0xc0031068u) {
  if (!graphics || p[1]>3 || !std::all_of(p.begin()+2,p.end(),[](auto v){return !v;})) return false;
  if (p[1]==uint32_t(ContextStateOperation::Pop)) return h==0xc0011068u && pushed;
  return h==0xc0031068u && (p[1]==0 || !pushed);
 }
 // DRAW_INDEX_AUTO: any count, auto-index source; the guest-domain DrawAuto refuses resources, depth, indirect and other stages.
 if (h==0xc0012d00u) return graphics && (p[2]&2u) && !(p[2]&~0x22u);
 // SET_BASE only stores the address.
 // DISPATCH_INDIRECT at the SET_BASE address, both queues: the DISPATCH_DIRECT initiator mask and a dword data offset.
 if (h==0xc0011600u) return !(p[1]&3u) && !(p[2]&~(0x41u|0xa038u));
 if (h==0xc0021600u) {
  const auto args=address(1);
  return args && !(args&3u) && Common::GuestMemory::Valid(args,3*sizeof(uint32_t)) && GpuCodeRequest::Initiator(p[3]);
 }
 if (h==0xc0021100u || h==0xc0021102u) return p[1]==1 && !(p[2]&7u) && !(p[3]&~0xffffu);
 // COND_EXEC is read through DirectCpu and skipped inside the root by ProcessPm4.
 if (h==0xc0032200u) return !(p[1]&3u) && !p[3] && p[4]<=0x3fffu && scalar(1,4);
 // shortcut: only an already valid REWIND passes; an invalid one would suspend without deadline or shutdown exit, admit it once that wait is bounded.
 if (h==0xc0005900u) return (p[1]&0x80000000u) && !(p[1]&~0x81000000u);
 // SET_PREDICATION op 0 clears the predicate without its address, in the handler's first layout only.
 if (h==0xc0022000u) return graphics && !(p[1]&~0x00071100u) && p[3]<=0xffffu && !((p[1]>>16)&7u);
 if (h==0xc0002f00u) return graphics;
 if (h==0xc0061050u || h==0xc0065800u) return GuestAcquireMemSupported(h,p.subspan(1),graphics);
 if (h==0xc0038e00u) {
  if (!graphics) return false;
  if (!p[1]) return !p[2] && !p[3] && !p[4];
  const auto dst=address(2);
  return p[1]==GuestLodStatsReportSize && p[4]==0x00080000u && dst && !(dst&63u) && Common::GuestMemory::Valid(dst,p[1]);
 }
 if ((h&0xc000ffffu)==0xc0003700u) return GuestWriteDataSize(p,graphics)!=0;
 // Graphics admits aligned blocking memory copies. Compute admits the full-frame ACB copy.
 // Scalar DMA_DATA on both queues: either engine, cache policies as hints, no selector extensions.
 // The observed blocking graphics immediate also uses the synchronous scalar publication.
 // Immediate (source 2) to GDS (destination 1): any dword range inside GDS. Immediate or one GDS dword (source 1)
 // to memory (destination 0 or 3): one dword, written like WRITE_DATA.
 if (h==0xc0055000u) {
  if(GuestMemoryDmaCopy(p,graphics) || (graphics && GuestMemoryDmaToGds(p))) return true;
  const auto src_sel=(p[1]>>29)&3u,dst_sel=(p[1]>>20)&3u,bytes=p[6]&0x03ffffffu;
  if ((p[1]&~0xe6306001u) || (p[6]&0x3c000000u)) return false;
  if (src_sel==2 && dst_sel==1) return !p[5] && !(p[4]&3u) && bytes && !(bytes&3u) && p[4]<=0x10000u && bytes<=0x10000u-p[4];
  const bool gds_source=src_sel==1 && !p[3] && !(p[2]&3u) && p[2]<=0x10000u-4u;
  if ((p[1]&0x80000000u) && !gds_source) return graphics && GuestBlockingImmediateDma(p) && scalar(4,4);
  return (src_sel==2 || gds_source) && (dst_sel==0 || dst_sel==3) && bytes==4 && scalar(4,4);
 }
 if (h==0xc0024600u) return graphics && GuestOcclusionEvent(p);
 if (h==0xc0004600u) {
  const auto type=p[1]&0x3fu,index=(p[1]>>8)&7u;
  return !(p[1]&~0x73fu) && (type==0x07 || type==0x0f || type==0x10 || ((type==0x16 || type==0x31 || type==0x2a || type==0x2c || type==0x2e) && (index==0 || index==7)));
 }
 if ((h&0xc000ffffu)==0xc0001000u) return true;
 if ((h&0xc000ffffu)==0xc000102cu) {
  const auto text=std::as_bytes(p.subspan(1));
  if (text.empty() || text.size()>4096) return false;
  const auto end=std::find(text.begin(),text.end(),std::byte{0});
  return end!=text.end() && (size_t(end-text.begin())+4)/4==p.size()-1 && std::all_of(end,text.end(),[](auto c){return c==std::byte{0};});
 }
 // Both queues: the DirectCpu wait handles functions 0-6 with any reference, mask and poll; it ignores the operation field, so only the engine bit is admitted.
 if (h==0xc0053c00u || h==0xc0079300u) {
  // A masked comparison that can never become true would suspend the queue and Shutdown forever.
  const bool wide=h==0xc0079300u; const uint32_t func=p[1]&7u;
  const uint64_t ref=wide ? address(4) : p[4],mask=wide ? address(6) : p[5];
  // With a zero mask the handler compares 0 to ref: LT/NE need ref>0, LE always holds, EQ/GE need ref==0, GT never holds.
  const bool zero_holds=func==2 || ((func==1 || func==4) ? ref!=0 : (func==3 || func==5) && ref==0);
  if (func && ((!mask && !zero_holds) || (func==3 && (ref&~mask)))) return false;
  return !(p[1]&~0x06000117u) && (p[1]&0x10u) && func!=7 && scalar(2,wide ? 8 : 4);
 }
 if (h==0xc0061060u || h==0xc0064900u) {
  if (((p[2]>>29)&7)==1) return GuestRelease32Supported(p.subspan(1));
  // 64-bit EOP label (cache-flush or bottom-of-pipe timestamp; ReleaseMem ignores the event), optionally with the interrupt after write confirm that ReleaseMem defers; any cache policy (bits 26:25), which ReleaseMem ignores as for the 0x528 label; any 27-bit interrupt context, as ReleaseMem passes it on.
  if (((p[1]&~0x0630e000u)==0x504 || (p[1]&~0x0630e000u)==0x514) && (p[2]==0x40010000u || p[2]==0x42010000u)) return graphics && (!(p[1]&0x100000u) || (p[1]&0x200000u)) && scalar(3,8) && !(p[7]&0xf8000000u);
  if (p[1]==0x00200528u && (p[2]==0 || p[2]==0x10000u)) return graphics && !(p[7]&0xf8000000u);
  if ((p[1]&~0x0630e000u)==0x528 && p[2]==0x40010000u) return (!(p[1]&0x100000u) || (p[1]&0x200000u)) && scalar(3,8) && !p[7];
  // Interrupt-only release (CS_DONE, bottom-of-pipe or CB-flush timestamp; ReleaseMem ignores the event) on either queue (compute raises its own event id), with the cache actions the 0x504 label accepts; any 27-bit context, as ReleaseMem passes it on.
  if (((p[1]&~0x0030e000u)==0x06000514u || (p[1]&~0x0030e000u)==0x06000528u || (p[1]&~0x0030e000u)==0x0600052du) && p[2]==0x01010000u) return (!(p[1]&0x100000u) || (p[1]&0x200000u)) && !p[3] && !p[4] && !p[5] && !p[6] && !(p[7]&0xf8000000u);
  // Graphics EOP cache flush without a destination or interrupt retires through ReleaseMem.
  if (graphics && h==0xc0064900u && p[1]==0x0030e514u && p[2]==0x00010000u) return !p[3] && !p[4] && !p[5] && !p[6] && !p[7];
  if ((p[1]&~0x06000000u)==0x0030e62fu && p[2]==0x10000u) return !p[3] && !p[4] && !p[5] && !p[6] && !p[7];
  return p[1]==0x528 && p[2]==0x60010000u && scalar(3,8) && !p[5] && !p[6] && !p[7];
 }
 if (h==0xc0027904u) return p[1]==0x342 && ((p[2]&0xffff0000u)==0xc8010000u || (p[2]&0xffff0000u)==0xc8020000u);
 if (h==0xc0017904u) return p[1]==0x342 && p[2]==0xc8000000u;
 if ((h&0xc000ffffu)!=0xc0007600u || p.size()<3) return false;
 const uint32_t first=p[1]; const size_t count=p.size()-2;
 // Graphics SET_SH_REG: user SGPR setters only store values; other registers go through the admitted store/ignore indirect setters, as CpOpSetShaderReg does.
 const auto user=[&](uint32_t base,uint32_t last) { return first>=base && first<=last && count<=last-first+1; };
 if (graphics && (user(Pm4::SPI_SHADER_USER_DATA_PS_0,Pm4::SPI_SHADER_USER_DATA_PS_0+31u) || user(Pm4::SPI_SHADER_USER_DATA_GS_0,Pm4::SPI_SHADER_USER_DATA_GS_0+31u) || user(Pm4::SPI_SHADER_USER_DATA_HS_0,Pm4::SPI_SHADER_USER_DATA_HS_0+31u))) return true;
 // Main now uses per-register callbacks for these registers. Keep the biased start restrictions.
 const bool old_dedicated_start=first==Pm4::SPI_GRAPHICS_SHADER_CONTROL_PS || first==Pm4::SPI_GRAPHICS_SHADER_CONTROL_GS || first==Pm4::SPI_GRAPHICS_SHADER_CONTROL_HS ||
     first==Pm4::SPI_SHADER_USER_DATA_ADDR_LO_PS || first==Pm4::SPI_SHADER_USER_DATA_ADDR_HI_PS || first==Pm4::SPI_SHADER_USER_DATA_ADDR_LO_GS || first==Pm4::SPI_SHADER_USER_DATA_ADDR_HI_GS ||
     first==Pm4::SPI_SHADER_USER_DATA_ADDR_LO_HS || first==Pm4::SPI_SHADER_USER_DATA_ADDR_HI_HS;
 const bool gs_user_address_pair=first==Pm4::SPI_SHADER_USER_DATA_ADDR_LO_GS && count==2;
 if (graphics && first<Pm4::SH_NUM && count<=Pm4::SH_NUM-first && ((!g_hw_sh_func[first] && !old_dedicated_start) || gs_user_address_pair)) {
  for (size_t i=0;i<count;i++) if (GuestRegisterPairReason(Pm4::IT_SET_SH_REG_INDIRECT,first+uint32_t(i),p[2+i])) return false;
  return true;
 }
 return (first==Pm4::COMPUTE_PGM_LO && count==2) || (first==Pm4::COMPUTE_PACE_ID && count==1) || (first==Pm4::COMPUTE_RESOURCE_LIMITS && count==1) || (first==Pm4::COMPUTE_PGM_RSRC1 && count==2) || (first==Pm4::COMPUTE_PGM_RSRC3 && count==1) || (first==Pm4::COMPUTE_NUM_THREAD_X && count==3) || user(Pm4::COMPUTE_USER_DATA_0,Pm4::COMPUTE_USER_DATA_0+15u);
}
bool GuestAcquireMemSupported(uint32_t h,std::span<const uint32_t> p,bool graphics) noexcept {
 if ((!graphics && h!=0xc0065800u) || (h!=0xc0061050u && h!=0xc0065800u) || p.size()!=7) return false;
 if ((p[0]&~(0x80000000u|0x00287fc3u)) || (p[2]&~0xffu) || p[4] || p[5]>0xffff) return false;
 // Native graphics GLI_ALL uses the same retirement path. Draws capture and hash shader bytes anew.
 const uint32_t gcr_mask=(graphics && h==0xc0065800u) ? 0xc3a1u : 0xc3a0u;
 return (p[0]==0x80000000u && p[6]==0x9000u) || !(p[6]&~gcr_mask);
}
bool GuestRelease32Supported(std::span<const uint32_t> p) noexcept {
 if (p.size()!=7) return false;
 const auto control=p[0],event=control&0x3f,index=(control>>8)&15,gcr=(control>>12)&0xfff;
 const bool eop=event==4 || event==0x14 || event==0x28 || event==0x2b || event==0x2d;
 const bool eos=event==0x2f || event==0x30;
 if ((control&~0x0030e73fu) || (eop ? index!=5 : (!eos || index!=6 || gcr))) return false;
 if ((gcr&0x100) && !(gcr&0x200)) return false;
 const uint64_t a=uint64_t(p[2])|(uint64_t(p[3])<<32);
 return (p[1]==0x20010000u || p[1]==0x23010000u) && !p[6] && a && !(a&3) && Common::GuestMemory::Valid(a,4);
}
