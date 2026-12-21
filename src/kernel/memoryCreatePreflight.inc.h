// SPDX-License-Identifier: GPL-2.0-only
// Preflight, read-only: caller retains the child registry; memory operation mutex then catalogue mutexes.
// No guest mapping, protection, name or byte writes. A proven stack is handed back from GPU tracking before success.
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_TEST_HOOKS)
static bool g_fail_create_inventory=false;
void FailCreateInventory(bool fail) { g_fail_create_inventory=fail; }
#endif
// Report the first overlapping candidate byte, including a Direct backing alias at another VA.
static void CreateAliasDetail(uint64_t address,uint64_t size,const FiberProtectedRange* resources,size_t count,CreateRefusal* detail) {
 std::vector<VirtualRanges::Range> target,source;
 if(!g_virtual_ranges || !g_virtual_ranges->QuerySpan(address,size,&target)) return;
 for(const auto& x:target) for(size_t i=0;i<count;++i) {
  source.clear(); const auto& p=resources[i];
  if(!g_virtual_ranges->QuerySpan(p.address,p.size,&source)) continue;
  for(const auto& y:source) {
   uint64_t alias=0;
   if(x.start<y.start+y.size && y.start<x.start+x.size) alias=std::max(x.start,y.start);
   else if(x.type==VirtualRangeType::Direct && y.type==VirtualRangeType::Direct && x.offset<y.offset+y.size && y.offset<x.offset+x.size) alias=x.start+std::max(x.offset,y.offset)-x.offset;
   if(alias && (!detail->alias || alias<detail->alias)) { detail->alias=alias; detail->mapping_type=int(x.type); }
  }
 }
}
const char* CheckCreateOutput(uint64_t output,const FiberProtectedRange* resources,size_t count,CreateRefusal* detail) {
 std::lock_guard<OperationMutex> operation(g_memory_operation_mutex);
 std::vector<VirtualRanges::Range> span;
 if(output==0 || output%8 || output>=Common::GuestMemory::Domain || 8>Common::GuestMemory::Domain-output || !g_guest_address_space || !g_virtual_ranges || !g_guest_address_space->Owns(output,8) || !g_virtual_ranges->QuerySpan(output,8,&span)) return "OUTPUT_REFUSED";
 detail->direct_output=false;
 for(const auto& r:span) {
  // CPU-write Direct views are host-readable; HlePointer still proves host RW before either access.
  const bool direct=r.type==VirtualRangeType::Direct;
  const int rights=direct ? PROT_CPU_WRITE : (PROT_CPU_READ|PROT_CPU_WRITE);
  if(!IsCommittedRangeType(r.type) || (r.protection & rights)!=rights) return "OUTPUT_REFUSED";
  detail->direct_output|=direct;
 }
 detail->inventory=true; detail->mapping_type=int(span.front().type);
 if(const char* error=CheckFiberRanges(output,8,resources,count)) {
  CreateAliasDetail(output,8,resources,count,detail);
  return std::string_view(error)=="CHILD_RANGE_REFUSED" ? "OUTPUT_REFUSED" : "CHILD_STATE_REFUSED";
 }
 return nullptr;
}
const char* CheckCreateStack(uint64_t stack,uint64_t size,bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* resources,size_t count,CreateRefusal* detail) {
 std::lock_guard<OperationMutex> operation(g_memory_operation_mutex);
 struct ErrnoRestore { int saved=errno; ~ErrnoRestore() { errno=saved; } } restore_errno;
 if(stack==0 || size==0 || stack>=Common::GuestMemory::Domain || size>Common::GuestMemory::Domain-stack) return "STACK_REFUSED";
 if(!g_virtual_ranges || !g_physical_memory || !g_guest_address_space) return "STACK_REFUSED";
 std::vector<VirtualRanges::Range> span;
 if(!g_virtual_ranges->QuerySpan(stack,size,&span)) return "STACK_REFUSED";
 detail->mapping_type=int(span.front().type);
 for(const auto& r:span) {
#if defined(KYTY_FEX_GUEST)
  // A Stack range is private committed memory, not backing.
  if(r.type==VirtualRangeType::Stack ? !g_guest_address_space->InventoryPrivate(r.start,r.size) : !g_guest_address_space->InventoryMapping(r.start,r.size)) return "STACK_REFUSED";
#else
  if(!g_guest_address_space->InventoryMapping(r.start,r.size)) return "STACK_REFUSED";
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
  if(g_fail_create_inventory) return "STACK_REFUSED";
#endif
 }
 detail->inventory=true;
 std::vector<FiberProtectedRange> all(resources,resources+count);
 for(size_t i=0;i<count;++i) {
  const auto& resource=resources[i];
  if((std::string_view(resource.resource)=="stack" || std::string_view(resource.resource)=="main_stack") && resource.address>=0x4000) {
   const uint64_t guard=(resource.address & ~uint64_t(0x3fff))-0x4000;
   std::vector<VirtualRanges::Range> preceding;
   if(g_guest_address_space->Owns(guard,0x4000) && g_virtual_ranges->QuerySpan(guard,0x4000,&preceding) && std::all_of(preceding.begin(),preceding.end(),[](const auto& r) { return IsCommittedRangeType(r.type) && (r.protection & 7)==0; })) all.push_back({guard,0x4000,"stack_guard"});
  }
 }
 if(const char* error=CheckFiberRanges(stack,size,all.data(),all.size())) {
  CreateAliasDetail(stack,size,all.data(),all.size(),detail);
  return std::string_view(error)=="CHILD_RANGE_REFUSED" ? "RESOURCE_ALIAS_REFUSED" : "CHILD_STATE_REFUSED";
 }
 for(const auto& r:span) {
  // A CPU-write Direct view is host-readable (write implies read, as in DecodeMemoryProtection and CheckCreateOutput):
  // a guard page restored to 0xf2 (RestoreDirectGuard) is a valid stack page, as on x86.
  const int rights=r.type==VirtualRangeType::Direct ? PROT_CPU_WRITE : (PROT_CPU_READ|PROT_CPU_WRITE);
  if((r.type!=VirtualRangeType::Direct && r.type!=VirtualRangeType::Flexible && r.type!=VirtualRangeType::Stack) || (r.protection & rights)!=rights) return "STACK_REFUSED";
  if(r.type!=VirtualRangeType::Direct) continue;
  uint64_t covered=0;
  for(const auto& alias:g_physical_memory->FindMappings(r.offset,r.size)) {
   if(alias.type!=VirtualRangeType::Direct) return "STACK_REFUSED";
   if(alias.offset>UINT64_MAX-alias.size || r.offset>UINT64_MAX-r.size) return "STACK_REFUSED";
   const uint64_t begin=std::max(r.offset,alias.offset),end=std::min(r.offset+r.size,alias.offset+alias.size);
   if(begin>=end) continue;
   if(alias.start>UINT64_MAX-(begin-alias.offset)) return "STACK_REFUSED";
   const uint64_t alias_va=alias.start+begin-alias.offset;
   if(alias_va!=r.start+begin-r.offset && (!detail->alias || alias_va<detail->alias)) { detail->alias=alias_va; detail->mapping_type=int(r.type); }
   covered+=end-begin;
  }
  if(detail->alias || covered!=r.size) return "STACK_REFUSED";
 }
 if(is_code(stack,size)) return "STACK_REFUSED";
 if(g_gpu_resources!=nullptr) (void)g_gpu_resources->InvalidateMemory(stack,size);
 return nullptr;
}
const char* CopyCreateName(uint64_t name,bool (*read_byte)(uint64_t,char*),uint32_t* length,uint64_t* fingerprint) {
 std::lock_guard<OperationMutex> operation(g_memory_operation_mutex);
 struct ErrnoRestore { int saved=errno; ~ErrnoRestore() { errno=saved; } } restore_errno;
 uint64_t digest=14695981039346656037ull; *length=0;
 if(name!=0) {
  // Contract: NUL within 256 bytes; each byte owned, committed, CPU-readable and read through Mach before the next.
 // A CPU-write Direct view is readable, as on x86 where write implies read (same rule as the create output).
  if(!g_virtual_ranges || !g_guest_address_space) return "NAME_REFUSED";
  char copy[256] {}; bool terminated=false;
  for(uint64_t i=0;i<sizeof(copy);++i) {
   std::vector<VirtualRanges::Range> source;
   if(name>=Common::GuestMemory::Domain || i>=Common::GuestMemory::Domain-name || !g_guest_address_space->Owns(name+i,1) || !g_virtual_ranges->QuerySpan(name+i,1,&source) || !IsCommittedRangeType(source.front().type) || (source.front().protection & (source.front().type==VirtualRangeType::Direct ? (PROT_CPU_READ|PROT_CPU_WRITE) : PROT_CPU_READ))==0 || !read_byte(name+i,&copy[i])) return "NAME_REFUSED";
   if(copy[i]=='\0') { *length=uint32_t(i); terminated=true; break; }
  }
  if(!terminated) return "NAME_REFUSED";
  for(uint32_t i=0;i<*length;++i) { digest^=uint8_t(copy[i]); digest*=1099511628211ull; }
 }
 *fingerprint=digest;
 return nullptr;
}
uint64_t CatalogueDigest(uint64_t address,uint64_t size) {
 std::lock_guard<OperationMutex> operation(g_memory_operation_mutex);
 std::vector<VirtualRanges::Range> span;
 if(!g_virtual_ranges || !g_virtual_ranges->QuerySpan(address,size,&span)) return 0;
 uint64_t digest=14695981039346656037ull;
 const auto mix=[&](uint64_t value) { for(unsigned i=0;i<8;++i) { digest^=uint8_t(value>>(8*i)); digest*=1099511628211ull; } };
 for(const auto& r:span) { mix(r.start); mix(r.size); mix(r.offset); mix(uint64_t(uint32_t(r.protection))); mix(uint64_t(r.type)); }
 return digest;
}
#endif
