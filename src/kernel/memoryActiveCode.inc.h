// SPDX-License-Identifier: GPL-2.0-only
// Multi-child closed domain: a Direct view of the target that shares a physical page with code is active code.
// Fails closed: a span that cannot be proven counts as code, so the caller refuses before any mutation.
#if defined(KYTY_FEX_GUEST)
bool DirectAliasesCode(uint64_t address,uint64_t size,bool (*is_code)(uint64_t,uint64_t)) {
 // Read only: shared, so inside a guard hold it neither takes anything nor escalates (no wait for the readers).
 OperationReadLock lock(g_memory_operation_mutex);
 if(!g_virtual_ranges || !g_physical_memory) return true;
 std::vector<VirtualRanges::Range> span;
 if(!g_virtual_ranges->QuerySpan(address,size,&span)) return true;
 for(const auto& r:span) {
  if(r.type!=VirtualRangeType::Direct) continue;
  if(r.offset>UINT64_MAX-r.size) return true;
  for(const auto& alias:g_physical_memory->FindMappings(r.offset,r.size)) {
   if(alias.offset>UINT64_MAX-alias.size) return true;
   const uint64_t begin=std::max(r.offset,alias.offset),end=std::min(r.offset+r.size,alias.offset+alias.size);
   if(begin<end && is_code(alias.start+begin-alias.offset,end-begin)) return true;
  }
 }
 return false;
}
// Retain the physical offsets of a mark even if its virtual view is replaced.
bool DirectSpans(uint64_t address,uint64_t size,std::vector<DirectSpan>& spans) {
 std::lock_guard lock(g_memory_operation_mutex);
 if(!g_virtual_ranges || !g_physical_memory || !Common::GuestMemory::Valid(address,size)) return false;
 std::vector<VirtualRanges::Range> ranges;
 g_virtual_ranges->QueryFragments(address,size,&ranges);
 for(const auto& range:ranges) {
  if(range.type!=VirtualRangeType::Direct) continue;
  if(range.offset>UINT64_MAX-range.size) return false;
  spans.push_back({range.offset,range.size});
 }
 return true;
}
// Same comparison as CheckFiberRanges, for the multi-child inventory. Direct views live only in ranges the
// guest address space owns: an entry outside them (a module image, say) is skipped unless part of it is Direct, which
// fails closed (-2); an owned span that cannot be queried fails closed too. A target with no Direct view aliases nothing.
long DirectAliasEntry(uint64_t address,uint64_t size,const FiberProtectedRange* entries,size_t count) {
 // Read only: shared, so inside a guard hold it neither takes anything nor escalates (no wait for the readers).
 OperationReadLock lock(g_memory_operation_mutex);
 if(count==0 || address==0 || size==0 || address>=Common::GuestMemory::Domain || size>Common::GuestMemory::Domain-address) return -1;
 if(!g_virtual_ranges || !g_guest_address_space || !g_physical_memory) return -2;
 const auto direct=[](const std::vector<VirtualRanges::Range>& v) { return std::any_of(v.begin(),v.end(),[](const auto& x) { return x.type==VirtualRangeType::Direct; }); };
 // A span with a hole (QuerySpan fails as a whole): any Direct piece of it is unproven.
 const auto direct_piece=[](uint64_t a,uint64_t n) {
  std::vector<VirtualRanges::Range> piece;
  for(uint64_t at=a;at<a+n;at=(at|0x3fff)+1) { if(g_virtual_ranges->QuerySpan(at,std::min(a+n,(at|0x3fff)+1)-at,&piece) && std::any_of(piece.begin(),piece.end(),[](const auto& x) { return x.type==VirtualRangeType::Direct; })) return true; }
  return false;
 };
 std::vector<VirtualRanges::Range> target;
 if(!g_virtual_ranges->QuerySpan(address,size,&target)) return g_guest_address_space->OwnsUnlocked(address,size) || direct_piece(address,size) ? -2 : -1;
 if(!direct(target)) return -1;
 struct NonDirectSpan { uint64_t address=0,size=0,generation=0; };
 static thread_local std::array<NonDirectSpan,256> non_direct_sources;
 // The memory operation lock serializes Direct mapping edits.
 const auto generation=VirtualRangesGeneration();
 std::vector<VirtualRanges::Range> source;
 for(size_t i=0;i<count;++i) {
  const auto& p=entries[i];
  if(p.address==0 || p.size==0 || p.address>=Common::GuestMemory::Domain || p.size>Common::GuestMemory::Domain-p.address) return -2;
  auto& slot=non_direct_sources[((p.address>>14)^(p.address>>22)^(p.size>>3))%non_direct_sources.size()];
  if(slot.address==p.address && slot.size==p.size && slot.generation==generation) continue;
  if(!g_virtual_ranges->QuerySpan(p.address,p.size,&source)) { if(g_guest_address_space->OwnsUnlocked(p.address,p.size) || direct_piece(p.address,p.size)) { std::fprintf(stderr,"ALIAS_UNPROVEN_ENTRY index=%zu address=%llx size=%llx count=%zu\n",i,(unsigned long long)p.address,(unsigned long long)p.size,count); return -2; } continue; }
  if(!direct(source)) { slot={p.address,p.size,generation};continue; }
  for(const auto& x:target) for(const auto& y:source) if(x.type==VirtualRangeType::Direct && y.type==VirtualRangeType::Direct && x.offset<y.offset+y.size && y.offset<x.offset+x.size) return long(i);
 }
 return -1;
}
#endif
