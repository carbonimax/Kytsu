// SPDX-License-Identifier: GPL-2.0-only
// Registry retained by caller; memory operation mutex then catalogues, all before writes.
#if defined(KYTY_FEX_GUEST)
static bool HostNone(uint64_t address,uint64_t size) {
 const auto host=Common::GuestMemory::HostAddress(address,size);
 for(uint64_t offset=0;offset<size;) {
  mach_vm_address_t region=host+offset; mach_vm_size_t length=0;
  vm_region_basic_info_data_64_t info {}; mach_msg_type_number_t count=VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object=0;
  const auto status=mach_vm_region(mach_task_self(),&region,&length,VM_REGION_BASIC_INFO_64,reinterpret_cast<vm_region_info_t>(&info),&count,&object);
  if(object) mach_port_deallocate(mach_task_self(),object);
  if(status!=KERN_SUCCESS || region>host+offset || length==0 || host+offset-region>=length || info.protection!=VM_PROT_NONE) return false;
  offset+=std::min<uint64_t>(size-offset,length-(host+offset-region));
 }
 return true;
}
const char* SetVirtualRangeNameFex(uint64_t address,uint64_t size,uint64_t name,bool (*read_byte)(uint64_t,char*),bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* protected_ranges,size_t count,uint32_t* length,uint64_t* fingerprint,bool clear,DirectGuardOwner clear_owner) {
 std::lock_guard<OperationMutex> operation(g_memory_operation_mutex);
 struct ErrnoRestore { int saved=errno; ~ErrnoRestore() { errno=saved; } } restore_errno;
 if(address==0 || address>=Common::GuestMemory::Domain || (address & 0x3fff)!=0 || size!=0x4000 || size>Common::GuestMemory::Domain-address) return "RANGE_FORMAT";
 if(!g_virtual_ranges || !g_physical_memory || !g_flexible_memory || !g_guest_address_space) return "INVENTORY_UNPROVEN";
 std::vector<VirtualRanges::Range> target;
 if(!g_guest_address_space->Owns(address,size) || !g_virtual_ranges->QuerySpan(address,size,&target)) return "RANGE_UNOWNED";
 if(target.size()!=1 || (target[0].type!=VirtualRangeType::Direct && target[0].type!=VirtualRangeType::Flexible)) return "RESOURCE_TYPE_REFUSED";
 const auto range=target[0];
 if(is_code(address,size)) return "CODE_RANGE_REFUSED";
 if(range.protection!=0 || !HostNone(address,size)) return "NOT_NONE";
 if(!g_guest_address_space->InventoryMapping(address,size)) return "HOST_OWNERSHIP_UNPROVEN";
 if(range.type==VirtualRangeType::Direct) {
  uint64_t covered=0;
  for(const auto& alias:g_physical_memory->FindMappings(range.offset,size)) {
   if(alias.type!=VirtualRangeType::Direct) return "POOLED_REFUSED";
   if(alias.offset>UINT64_MAX-alias.size || range.offset>UINT64_MAX-size) return "ALIAS_STATE_UNPROVEN";
   const uint64_t begin=std::max(range.offset,alias.offset),end=std::min(range.offset+size,alias.offset+alias.size);
   if(begin>=end) continue;
   if(alias.start>UINT64_MAX-(begin-alias.offset)) return "ALIAS_STATE_UNPROVEN";
   if(alias.start+begin-alias.offset!=address+begin-range.offset) return "PHYSICAL_ALIAS_REFUSED";
   covered+=end-begin;
  }
  if(covered!=size) return "ALIAS_STATE_UNPROVEN";
 }
 std::vector<FiberProtectedRange> resources(protected_ranges,protected_ranges+count);
 for(size_t i=0;i<count;++i) {
  const auto& resource=protected_ranges[i];
  if((std::string_view(resource.resource)=="stack" || std::string_view(resource.resource)=="main_stack") && resource.address>=0x4000) {
   const uint64_t guard=(resource.address & ~uint64_t(0x3fff))-0x4000;
   std::vector<VirtualRanges::Range> preceding;
   if(g_guest_address_space->Owns(guard,0x4000) && g_virtual_ranges->QuerySpan(guard,0x4000,&preceding) && std::all_of(preceding.begin(),preceding.end(),[](const auto& r) { return IsCommittedRangeType(r.type) && (r.protection & 7)==0; })) resources.push_back({guard,0x4000,"stack_guard"});
  }
 }
 if(const char* error=CheckFiberRanges(address,size,resources.data(),resources.size())) return std::string_view(error)=="CHILD_RANGE_REFUSED" ? "CHILD_RANGE_REFUSED" : "INVENTORY_UNPROVEN";
 char copy[KERNEL_MAXIMUM_NAME_LENGTH] {};
 *length=0;
 if(!clear) {
  if(name==0) return "NAME_NULL";
  bool terminated=false;
  for(uint64_t i=0;i<sizeof(copy);++i) {
   if(name>=Common::GuestMemory::Domain || i>=Common::GuestMemory::Domain-name) return "NAME_DOMAIN";
   std::vector<VirtualRanges::Range> source;
   if(!g_guest_address_space->Owns(name+i,1) || !g_virtual_ranges->QuerySpan(name+i,1,&source) || !IsCommittedRangeType(source.front().type)) return "NAME_UNOWNED";
   if((source.front().protection & PROT_CPU_READ)==0 || !read_byte(name+i,&copy[i])) return "NAME_UNREADABLE";
   if(copy[i]=='\0') { *length=uint32_t(i); terminated=true; break; }
  }
  if(!terminated) return "NAME_UNTERMINATED";
 }
 uint64_t digest=14695981039346656037ull;
 for(uint32_t i=0;i<*length;++i) { digest^=uint8_t(copy[i]); digest*=1099511628211ull; }
 *fingerprint=digest;
 // All allocations above. All lock acquisitions below precede the first name write.
 Common::LockGuard physical(g_physical_memory->GetMutex());
 Common::LockGuard flexible(g_flexible_memory->GetMutex());
 Common::LockGuard virtual_ranges(g_virtual_ranges->GetMutexGuest());
 size_t index=0;
 if(!g_virtual_ranges->ExactIndex(address,size,&index)) return "RANGE_NOT_EXACT";
 if(clear) {
  // Backing views keyed by address. A view only partly inside the span is refused, as before.
  const auto contained=[&](const auto& record) {
   const uint64_t view=record.first,view_size=record.second.size;
   return !VirtualRangesOverlap(address,size,view,view_size) ||
          (view>=address && view_size<=address+size-view);
  };
  if(!std::ranges::all_of(g_physical_memory->GetMappings(),contained) ||
     !std::ranges::all_of(g_flexible_memory->GetMappings(),contained)) return "CATALOG_RANGE_NOT_EXACT";
 }
 // Commit: fixed memcpy, scalar merges and trivial vector erase only. No relocking,
 // callbacks, allocations, syscalls, invalidation, or recoverable failure after this point.
 g_physical_memory->RenameUnlocked(address,size,copy,clear ? clear_owner : DirectGuardOwner{});
 g_virtual_ranges->RenameExactUnlocked(index,copy);
 return nullptr;
}
#if defined(KYTY_FEX_GUEST)
bool DirectGuardNeedsCp() { return g_gpu_resources!=nullptr; }
const char* DirectGuardEffect(uint64_t address,std::chrono::steady_clock::time_point deadline,std::function<const char*()> effect) {
 std::unique_lock domain(g_program_gpu_domain,std::try_to_lock);
 if(!domain.owns_lock()) return "GUARD_RETRY_AUTHORITY";
 return g_gpu_resources ? g_gpu_resources->DirectGuardEffect(address,deadline,std::move(effect)) : "GUARD_CP_ABSENT";
}
const char* RestoreDirectGuard(uint64_t address,DirectGuardOwner owner,std::span<const FiberProtectedRange> inventory,std::chrono::steady_clock::time_point deadline) {
 std::lock_guard operation(g_memory_operation_mutex);
 constexpr uint64_t size=0x4000;
 constexpr int prot=0xf2;
 if(!owner || !address || (address%size) || !Common::GuestMemory::Valid(address,size) ||
    !g_guest_address_space || !g_virtual_ranges || !g_physical_memory) return "GUARD_RESTORE_ARGUMENTS";
 if(const auto* error=CheckInitRanges(address,size,inventory.data(),inventory.size())) return error;
 if(g_gpu_resources && !g_gpu_resources->DirectGuardReady(address)) return "GUARD_RENDERER_BUSY";
 VirtualRanges::Range range{};
 if(!g_virtual_ranges->Query(address,0,&range) || range.start!=address || range.size!=size ||
    range.type!=VirtualRangeType::Direct || range.memory_type!=12 || range.protection!=0 || range.name[0] ||
    !g_guest_address_space->InventoryMapping(address,size) || !g_guest_address_space->BackingMatches(address,size,range.offset) ||
    !HostNone(address,size)) return "GUARD_RESTORE_MAPPING";
 if(!g_physical_memory->OwnsDirectGuardBacking(range.offset,size)) return "GUARD_RESTORE_PROVENANCE";
 DirectCpuMutation mutation;
 if(DirectPm4ProtectionBusy(address,size,prot) || !mutation.Begin(address,size,0,0,false)) return "GUARD_RESTORE_BUSY";
 Common::LockGuard physical(g_physical_memory->GetMutex());
 Common::LockGuard virtual_ranges(g_virtual_ranges->GetMutexGuest());
 size_t index=0;
 auto* mapping=g_physical_memory->GuardRecordUnlocked(address,size,range.offset,owner);
 // The empty name, protection 0, kind and memory type were proven above from VirtualRanges and m_physical.
 if(!mapping || !g_virtual_ranges->ExactIndex(address,size,&index)) return "GUARD_RESTORE_PROVENANCE";
 if(const auto* error=g_guest_address_space->RestoreGuardProtection(address,size,deadline)) {
  if(!HostNone(address,size)) EXIT("GUARD_RESTORE_HOST_STATE_UNKNOWN\n");
  return error;
 }
 mapping->guard_owner={};
 mapping->guard_cleared=false;
 mapping->guard_restored=true;
 g_virtual_ranges->ProtectExactDirectGuardUnlocked(index,prot);
 return nullptr;
}
#endif
#endif
