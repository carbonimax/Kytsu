// SPDX-License-Identifier: GPL-2.0-only
// Included inside Memory: the existing operation mutex owns the whole transaction.
#if defined(KYTY_FEX_GUEST)
// FEX guest: guard mode. The hold excludes every exclusive and guard holder (so every unmap and mprotect), not the shared
// readers; a nested lock() escalates before any edit. The x86_64 build keeps the exclusive hold.
[[gnu::always_inline]] static inline void LockGuardGuest() {
#if defined(KYTY_FEX_GUEST)
 g_memory_operation_mutex.lock_upgrade();
#else
 g_memory_operation_mutex.lock();
#endif
}
[[gnu::always_inline]] static inline bool TryLockGuard() {
#if defined(KYTY_FEX_GUEST)
 return g_memory_operation_mutex.try_lock_upgrade();
#else
 return g_memory_operation_mutex.try_lock();
#endif
}
#if defined(KYTY_FEX_GUEST)
static void (*g_memory_guard_hook)(bool)=nullptr;
void SetMemoryGuardHook(void (*hook)(bool)) { g_memory_guard_hook=hook; }
FiberMemoryGuard::FiberMemoryGuard() { if(g_memory_guard_hook) g_memory_guard_hook(true); LockGuardGuest(); GuardTag(true); }
FiberMemoryGuard::FiberMemoryGuard(std::try_to_lock_t): m_held(TryLockGuard()) { if(m_held && g_memory_guard_hook) g_memory_guard_hook(true); if(m_held) GuardTag(true); }
#else
FiberMemoryGuard::FiberMemoryGuard() { LockGuardGuest(); GuardTag(true); }
FiberMemoryGuard::FiberMemoryGuard(std::try_to_lock_t): m_held(TryLockGuard()) { if(m_held) GuardTag(true); }
#endif
FiberMemoryGuard::FiberMemoryGuard(std::chrono::steady_clock::time_point until,bool lock_ranges): m_held(false) {
 m_timed=until!=std::chrono::steady_clock::time_point::max();
 if(!m_timed && !lock_ranges) {
#if defined(KYTY_FEX_GUEST)
  if(g_memory_guard_hook) g_memory_guard_hook(true);
#endif
  g_memory_operation_mutex.lock();
  m_held=true;
  GuardTag(true);
  return;
 }
 for(;;) {
  if(g_memory_operation_mutex.try_lock()) {
   if(std::chrono::steady_clock::now()>=until ||
      (lock_ranges && g_virtual_ranges && !g_virtual_ranges->TryLockUntil(until))) {
    g_memory_operation_mutex.unlock();
    NotifyPm4MemoryUnlock(true);
    return;
   }
   m_ranges_held=lock_ranges && g_virtual_ranges;
   m_held=true;
   GuardTag(true);
#if defined(KYTY_FEX_GUEST)
   if(g_memory_guard_hook) g_memory_guard_hook(true);
#endif
   return;
  }
  if(std::chrono::steady_clock::now()>=until) return;
  std::this_thread::yield();
 }
}
FiberMemoryGuard::~FiberMemoryGuard() {
 if(!m_held) return;
 GuardTag(false);
 if(m_ranges_held) g_virtual_ranges->m_mutex.Unlock();
 g_memory_operation_mutex.unlock();
#if defined(KYTY_FEX_GUEST)
 if(g_memory_guard_hook) g_memory_guard_hook(false);
#endif
 NotifyPm4MemoryUnlock(m_timed);
}
#if defined(KYTY_FEX_TEST_HOOKS)
static unsigned g_fiber_fault=0;
static void (*g_fiber_commit_hook)()=nullptr;
void FiberCommitHook(void (*hook)()) { g_fiber_commit_hook=hook; }
void FailFiberCommit(unsigned fault) { g_fiber_fault=fault; }
#endif
const char* CheckFiberRanges(uint64_t address,uint64_t size,const FiberProtectedRange* protected_ranges,size_t count,FiberRangesCause* cause) {
 // Read only (QuerySpan under its own mutex, the immutable owned regions): shared under bit 32768, like CheckGuestWriteCore.
 const VmReadHold lock(Graphics::PerfStats::Counter::X86VmQueryCalls);
 if(count==0) return nullptr;
 if(!g_virtual_ranges || !g_guest_address_space || !g_physical_memory) { if(cause) cause->why="tables_absent"; return "CHILD_STATE_REFUSED"; }
 std::vector<VirtualRanges::Range> target;
 if(address!=0 && size!=0 && address<Common::GuestMemory::Domain && size<=Common::GuestMemory::Domain-address) g_virtual_ranges->QuerySpan(address,size,&target);
 for(size_t i=0;i<count;++i) {
  const auto& p=protected_ranges[i];
  std::vector<VirtualRanges::Range> source;
  // Same checks, order and calls as the former single condition; only the failing one is named.
  const char* why=p.address==0 || p.size==0 ? "resource_empty" : p.address>=Common::GuestMemory::Domain || p.size>Common::GuestMemory::Domain-p.address ? "resource_domain" : !g_guest_address_space->OwnsUnlocked(p.address,p.size) ? "resource_not_owned" : !g_virtual_ranges->QuerySpan(p.address,p.size,&source) ? "resource_unqueried" : nullptr;
  if(why) { if(cause) *cause={why,i,p}; return "CHILD_STATE_REFUSED"; }
  const bool intersects=address!=0 && size!=0 && size<=UINT64_MAX-address && address<p.address+p.size && p.address<address+size;
  bool direct_alias=false;
  if(!intersects) for(const auto& x:target) for(const auto& y:source) if(x.type==VirtualRangeType::Direct && y.type==VirtualRangeType::Direct && x.offset<y.offset+y.size && y.offset<x.offset+x.size) direct_alias=true;
  if(intersects || direct_alias) {
   if(cause) *cause={intersects ? "virtual_overlap" : "direct_overlap",i,p};
   LOGF("CHILD_RANGE_REFUSED resource=%s mutated=0 native_entered=0\n",p.resource);
   return "CHILD_RANGE_REFUSED";
  }
 }
 return nullptr;
}
bool DecodeFiberFrame(uint64_t rsp,uint64_t* caller,uint64_t* opt,uint32_t* version) {
 // Read only: the kernel copy cannot fault, and no range edit runs under the shared hold of bit 32768.
 const VmReadHold lock(Graphics::PerfStats::Counter::X86VmQueryCalls);
 const int saved_errno=errno;
 bool ok=false;
 const uint64_t size=opt || version ? 20 : 8;
 if(rsp!=0 && rsp<Common::GuestMemory::Domain && size<=Common::GuestMemory::Domain-rsp && g_guest_address_space && g_virtual_ranges && g_guest_address_space->Owns(rsp,size)) {
  std::vector<VirtualRanges::Range> ranges;
  if(g_virtual_ranges->QuerySpan(rsp,size,&ranges) && std::all_of(ranges.begin(),ranges.end(),[](const auto& r) { return IsCommittedRangeType(r.type) && (r.protection & PROT_CPU_READ)!=0; })) {
   std::array<uint8_t,20> bytes {}; mach_vm_size_t got=0;
   ok=mach_vm_read_overwrite(mach_task_self(),Common::GuestMemory::HostAddress(rsp,size),size,reinterpret_cast<mach_vm_address_t>(bytes.data()),&got)==KERN_SUCCESS && got==size;
   if(ok) { std::memcpy(caller,bytes.data(),8); if(opt) std::memcpy(opt,bytes.data()+8,8); if(version) std::memcpy(version,bytes.data()+16,4); }
  }
 }
 errno=saved_errno;
 return ok;
}
static bool FiberHostRights(uint64_t p,uint64_t n,int rights) {
  if(p==0 || p>=Common::GuestMemory::Domain || n==0 || n>Common::GuestMemory::Domain-p) return false;
  const uint64_t end=Common::GuestMemory::HostAddress(p,n)+n;
  for(uint64_t cursor=Common::GuestMemory::HostAddress(p,n);cursor<end;) {
   mach_vm_address_t a=cursor; mach_vm_size_t extent=0; vm_region_basic_info_data_64_t info {}; mach_msg_type_number_t count=VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object=MACH_PORT_NULL;
   const auto rc=mach_vm_region(mach_task_self(),&a,&extent,VM_REGION_BASIC_INFO_64,reinterpret_cast<vm_region_info_t>(&info),&count,&object);
   if(object!=MACH_PORT_NULL) mach_port_deallocate(mach_task_self(),object);
   if(rc!=KERN_SUCCESS || a>cursor || extent==0 || extent>UINT64_MAX-a || a+extent<=cursor || (info.protection & rights)!=rights) return false;
   cursor=std::min(end,a+extent);
  }
  return true;
}
static const char* FiberDestination(uint64_t p,uint64_t n,bool object,int cpu_rights,std::vector<VirtualRanges::Range>* ranges,bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* protected_ranges,size_t count) {
  if(p==0 || p>=Common::GuestMemory::Domain || n==0 || n>Common::GuestMemory::Domain-p) return object ? "OBJECT_DOMAIN" : "STACK_DOMAIN";
  if(const char* error=CheckFiberRanges(p,n,protected_ranges,count)) return error;
  if(!g_guest_address_space || !g_virtual_ranges || !g_physical_memory || !g_guest_address_space->Owns(p,n) || !g_virtual_ranges->QuerySpan(p,n,ranges)) return object ? "OBJECT_OWNERSHIP" : "STACK_OWNERSHIP";
  for(const auto& r:*ranges) {
   if(!IsCommittedRangeType(r.type) || (r.type!=VirtualRangeType::Direct && r.type!=VirtualRangeType::Flexible && r.type!=VirtualRangeType::Stack)) return object ? "OBJECT_OWNERSHIP" : "STACK_OWNERSHIP";
   if((r.protection & PROT_CPU_EXEC)!=0 || is_code(r.start,r.size)) return "CODE_ALIAS_REFUSED";
   if((r.protection & cpu_rights)!=cpu_rights) return object ? "OBJECT_PROTECTION" : "STACK_PROTECTION";
   if(r.type==VirtualRangeType::Direct) for(const auto& alias:g_physical_memory->FindMappings(r.offset,r.size)) {
    if((alias.protection & PROT_CPU_EXEC)!=0 || is_code(alias.start,alias.size)) return "CODE_ALIAS_REFUSED";
   }
  }
  // The GPU thread can watch the page again between the two: 16 tries, then refuse.
  int attempt=0;
  do {
   if(g_gpu_resources!=nullptr) (void)g_gpu_resources->InvalidateMemory(p,n);
   if(FiberHostRights(p,n,VM_PROT_READ | VM_PROT_WRITE)) return nullptr;
  } while(g_gpu_resources!=nullptr && ++attempt<16);
  return object ? "OBJECT_PROTECTION" : "STACK_PROTECTION";
}
const char* CheckFiberData(uint64_t address,uint64_t size,bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* ranges,size_t count) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 std::vector<VirtualRanges::Range> queried;
 return FiberDestination(address,size,true,PROT_CPU_READ | PROT_CPU_WRITE,&queried,is_code,ranges,count);
}
const char* CheckFiberBacking(uint64_t offset,uint64_t size,const FiberProtectedRange* ranges,size_t count) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 if(size==0 || size>UINT64_MAX-offset) return "FIBER_MAPPING_BOUNDS";
 for(size_t i=0;i<count;++i) {
  std::vector<VirtualRanges::Range> source;
  if(!g_virtual_ranges || !g_virtual_ranges->QuerySpan(ranges[i].address,ranges[i].size,&source)) return "FIBER_MAPPING_UNPROVEN";
  for(const auto& r:source) if(r.type==VirtualRangeType::Direct && offset<r.offset+r.size && r.offset<offset+size) return "FIBER_MAPPING_ALIAS_REFUSED";
 }
 return nullptr;
}
static bool CheckGuestWriteCore(uint64_t address,uint64_t size);
// Owned, committed and CPU-writable over a window holds for any target inside it; inputs are the
// guest ranges and the address space reservations (host mappings), both stamped by ProofStamp.
bool CheckGuestWrite(uint64_t address,uint64_t size) {
 if(!g_hle_bridge_fast) return CheckGuestWriteCore(address,size);
 static thread_local ProofWindows memo;
 const auto now=ProofStamp::Now();
 if(memo.Hit(address,size,now)) return true;
 uint64_t lo=0,hi=0;
 if(ProofWindows::Page(address,size,&lo,&hi) && CheckGuestWriteCore(lo,hi-lo)) { memo.Fill(lo,hi,now); return true; }
 const bool writable=CheckGuestWriteCore(address,size);
 if(writable) memo.Fill(address,address+size,now);
 return writable;
}
static bool CheckGuestWriteCore(uint64_t address,uint64_t size) {
 // Read only: shared, so inside a guard hold it neither takes anything nor escalates (no wait for the readers).
 OperationReadLock lock(g_memory_operation_mutex);
 std::vector<VirtualRanges::Range> ranges;
 return address!=0 && address<Common::GuestMemory::Domain && size!=0 && size<=Common::GuestMemory::Domain-address && g_guest_address_space && g_virtual_ranges && g_guest_address_space->OwnsUnlocked(address,size) && g_virtual_ranges->QuerySpan(address,size,&ranges) && std::all_of(ranges.begin(),ranges.end(),[](const auto& r) { return IsCommittedRangeType(r.type) && (r.protection & PROT_CPU_WRITE)!=0; });
}
bool CheckFiberEntry(uint64_t entry) {
 const VmReadHold lock(Graphics::PerfStats::Counter::X86VmQueryCalls);
 std::vector<VirtualRanges::Range> ranges;
 return entry!=0 && entry<Common::GuestMemory::Domain && g_guest_address_space && g_virtual_ranges && g_guest_address_space->OwnsUnlocked(entry,1) && g_virtual_ranges->QuerySpan(entry,1,&ranges) && std::all_of(ranges.begin(),ranges.end(),[](const auto& r) { return r.type==VirtualRangeType::Code && (r.protection & PROT_CPU_EXEC)!=0; }) && FiberHostRights(entry,1,VM_PROT_READ);
}
bool CheckImmutableCodeRange(uint64_t address,uint64_t size,std::chrono::steady_clock::time_point deadline) {
 FiberMemoryGuard memory(deadline);
 if(!memory.owns_lock()) return false;
 std::vector<VirtualRanges::Range> ranges;
 bool found=false;
 if(address==0 || address>=Common::GuestMemory::Domain || size==0 || size>Common::GuestMemory::Domain-address ||
    !g_guest_address_space || !g_virtual_ranges ||
    !g_guest_address_space->InventoryImmutableRoUntil(address,size,deadline) ||
    !g_virtual_ranges->TryQuerySpanUntil(address,size,&ranges,deadline,&found) || !found || ranges.empty()) return false;
 if(!std::all_of(ranges.begin(),ranges.end(),[](const auto& r) {
  return r.type==VirtualRangeType::Code && r.protection==(PROT_CPU_READ | PROT_CPU_EXEC) && r.gpu_excluded;
 })) return false;
 return g_guest_address_space->HostReadProof(address,size,true,false);
}
const char* InitializeFiber(const uint64_t* args,uint64_t stack_args,uint64_t rsp,bool (*is_code)(uint64_t,uint64_t),bool (*is_entry)(uint64_t),int32_t* result,const FiberProtectedRange* protected_ranges,size_t count) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 struct ErrnoRestore { int saved=errno; ~ErrnoRestore() { errno=saved; } } restore_errno;
 using Object=Libs::Fiber::GuestFiberObject;
 using Ranges=std::vector<VirtualRanges::Range>;
 const auto domain=[](uint64_t p,uint64_t n) { return p!=0 && p<Common::GuestMemory::Domain && n!=0 && n<=Common::GuestMemory::Domain-p; };
 const auto owned=[&](uint64_t p,uint64_t n,Ranges* ranges) { return domain(p,n) && g_guest_address_space && g_virtual_ranges && g_guest_address_space->Owns(p,n) && g_virtual_ranges->QuerySpan(p,n,ranges); };
 const auto read=[&](uint64_t p,void* out,uint64_t n) { mach_vm_size_t got=0; return FiberHostRights(p,n,VM_PROT_READ) && mach_vm_read_overwrite(mach_task_self(),Common::GuestMemory::HostAddress(p,n),n,reinterpret_cast<mach_vm_address_t>(out),&got)==KERN_SUCCESS && got==n; };
 const auto readable=[&](uint64_t p,void* out,uint64_t n) {
  Ranges ranges;
  if(!owned(p,n,&ranges)) return false;
  for(const auto& r:ranges) if(!IsCommittedRangeType(r.type) || (r.protection & PROT_CPU_READ)==0) return false;
  if(g_gpu_resources!=nullptr) (void)g_gpu_resources->InvalidateMemory(p,n);
  return read(p,out,n);
 };
 uint64_t opt=0; uint32_t version=0;
 if(rsp>UINT64_MAX-8 || stack_args!=rsp+8 || stack_args>UINT64_MAX-8 || !readable(stack_args,&opt,8) || !readable(stack_args+8,&version,4)) return "STACK_ARGUMENTS_REFUSED";
 const uint64_t fiber=args[0],name=args[1],entry=args[2],context=args[4],size=args[5];
 const auto resources=std::span(protected_ranges,count);
 const FiberProtectedRange* caller_stack=nullptr;
 for(const auto& resource:resources) if(std::string_view(resource.resource)=="caller_stack") {
  if(caller_stack || rsp<resource.address || resource.size<20 || rsp-resource.address>resource.size-20) return "STACK_ARGUMENTS_REFUSED";
  caller_stack=&resource;
 }
 std::vector<FiberProtectedRange> caller_sources;
 if(caller_stack) for(const auto& resource:resources) {
  const std::string_view role=resource.resource;
  if(role!="caller_stack" && role!="caller_stack_mapping") caller_sources.push_back(resource);
 }
 const auto check_source=[&](uint64_t p,uint64_t n) {
  auto protected_sources=resources;
  if(caller_stack) {
   if(p>=caller_stack->address && n<=caller_stack->size && p-caller_stack->address<=caller_stack->size-n) protected_sources=caller_sources;
  } else if(!resources.empty() && std::string_view(resources.back().resource)=="main_stack") protected_sources=resources.first(count-1);
  return CheckFiberRanges(p,n,protected_sources.data(),protected_sources.size());
 };
 *result=int32_t(0x80590001u);
 if(fiber==0 || name==0 || entry==0) return nullptr;
 *result=int32_t(0x80590002u);
 if((fiber & 7)!=0 || (context & 15)!=0 || (opt!=0 && (opt & 7)!=0)) return nullptr;
 *result=int32_t(0x80590003u);
 if(size!=0 && size<512) return nullptr;
 *result=int32_t(0x80590004u);
 if((size & 15)!=0 || (context==0 && size!=0) || (context!=0 && size==0)) return nullptr;
 Ranges option_ranges;
 if(opt!=0) {
  if(const char* error=check_source(opt,4)) return error;
  uint32_t magic=0;
  if(!owned(opt,4,&option_ranges) || !readable(opt,&magic,4)) return "OPTION_UNREADABLE";
  if(magic!=0xbb40e64d) return nullptr;
 }
 Ranges object_ranges,context_ranges;
 if(const char* error=FiberDestination(fiber,sizeof(Object),true,PROT_CPU_WRITE,&object_ranges,is_code,protected_ranges,count)) return error;
 if(context!=0) if(const char* error=FiberDestination(context,size,false,PROT_CPU_WRITE,&context_ranges,is_code,protected_ranges,count)) return error;
 VirtualRanges::Range active_stack;
 const auto overlap=[&](const Ranges& a,const Ranges& b,const char* branch) {
  for(const auto& x:a) for(const auto& y:b) {
   const bool virtual_overlap=x.start<y.start+y.size && y.start<x.start+x.size;
   if(virtual_overlap || (x.type==VirtualRangeType::Direct && y.type==VirtualRangeType::Direct && x.offset<y.offset+y.size && y.offset<x.offset+x.size)) {
    std::fprintf(stderr,"INIT_OVERLAP branch=%s relation=%s rsp=%llx frame_size=20 query_start=%llx query_size=%llx query_type=%u query_offset=%llx left_start=%llx left_size=%llx left_type=%u left_offset=%llx right_start=%llx right_size=%llx right_type=%u right_offset=%llx mutated=0 native_entered=0\n",branch,virtual_overlap ? "virtual" : "direct_backing",(unsigned long long)rsp,(unsigned long long)active_stack.start,(unsigned long long)active_stack.size,unsigned(active_stack.type),(unsigned long long)active_stack.offset,(unsigned long long)x.start,(unsigned long long)x.size,unsigned(x.type),(unsigned long long)x.offset,(unsigned long long)y.start,(unsigned long long)y.size,unsigned(y.type),(unsigned long long)y.offset);
    for(size_t i=0;i<count;++i) {
     const auto& p=protected_ranges[i];
     if((std::string_view(p.resource)=="fiber_stack" || std::string_view(p.resource)=="main_stack") && rsp>=p.address && rsp-p.address<p.size) {
      Ranges control_ranges;
      const bool queried=g_virtual_ranges->QuerySpan(p.address,p.size,&control_ranges);
      std::fprintf(stderr,"INIT_EXECUTION_CONTROL resource=%s start=%llx size=%llx rsp=%llx queried=%u mutated=0 native_entered=0\n",p.resource,(unsigned long long)p.address,(unsigned long long)p.size,(unsigned long long)rsp,unsigned(queried));
      if(queried) for(const auto& r:control_ranges) std::fprintf(stderr,"INIT_CONTROL_MAPPING start=%llx size=%llx type=%u offset=%llx\n",(unsigned long long)r.start,(unsigned long long)r.size,unsigned(r.type),(unsigned long long)r.offset);
     }
    }
    std::fflush(stderr);
    return true;
   }
  }
  return false;
 };
 Ranges execution_ranges;
 if(!g_virtual_ranges->Query(rsp,0,&active_stack)) return "STACK_ARGUMENTS_REFUSED";
 const FiberProtectedRange* current_stack=caller_stack;
 // The admitted caller supplies its complete registry stack; Query may cover a shared Direct arena.
 for(size_t i=0;i<count;++i) {
  const auto& p=protected_ranges[i];
  if(std::string_view(p.resource)!="fiber_stack" || rsp<p.address || rsp-p.address>=p.size) continue;
  if(current_stack || p.size<20 || rsp-p.address<8 || rsp-p.address>p.size-20) return "STACK_ARGUMENTS_REFUSED";
  current_stack=&p;
 }
 if(!owned(current_stack ? current_stack->address : active_stack.start,current_stack ? current_stack->size : active_stack.size,&execution_ranges)) return "STACK_ARGUMENTS_REFUSED";
 if(overlap(object_ranges,context_ranges,"object_context") || overlap(object_ranges,execution_ranges,"object_execution") || overlap(context_ranges,execution_ranges,"context_execution") || overlap(object_ranges,option_ranges,"object_option") || overlap(context_ranges,option_ranges,"context_option")) return "OVERLAP_REFUSED";
 Ranges entry_ranges; uint8_t entry_byte=0;
 if(!is_entry(entry) || !owned(entry,1,&entry_ranges) || !std::all_of(entry_ranges.begin(),entry_ranges.end(),[](const auto& r) { return r.type==VirtualRangeType::Code && (r.protection & PROT_CPU_EXEC)!=0; }) || !read(entry,&entry_byte,1)) return "ENTRY_REFUSED";
 Object object {};
 for(uint64_t i=0;i<31;++i) {
  Ranges source;
  if(name<=UINT64_MAX-i) if(const char* error=check_source(name+i,1)) return error;
  if(name>UINT64_MAX-i || !owned(name+i,1,&source) || !readable(name+i,&object.name[i],1)) return "NAME_UNREADABLE";
  if(overlap(source,object_ranges,"name_object") || overlap(source,context_ranges,"name_context")) return "OVERLAP_REFUSED";
  if(object.name[i]==0) break;
 }
 object.magic_start=0xdef1649c; object.state=2; object.entry=entry; object.arg_on_initialize=args[3]; object.addr_context=context; object.size_context=size;
 object.flags=version>=0x03500000 ? 0x100 : 0; object.context_start=context; object.context_end=context==0 ? 0 : context+size; object.magic_end=0xb37592a0;
 Object before {}; uint64_t stack_before=0,marker=0x7149f2ca7149f2caull;
 if(!read(fiber,&before,sizeof(before)) || (context!=0 && !read(context,&stack_before,8))) return "COMMIT_FAILED";
 // Recheck effective rights immediately before both bounded writes, still under the same mutex.
 if(const char* error=FiberDestination(fiber,sizeof(Object),true,PROT_CPU_WRITE,&object_ranges,is_code,protected_ranges,count)) return error;
 if(context!=0) if(const char* error=FiberDestination(context,size,false,PROT_CPU_WRITE,&context_ranges,is_code,protected_ranges,count)) return error;
 const auto write=[&](uint64_t p,const void* bytes,uint32_t n) { return FiberHostRights(p,n,VM_PROT_READ | VM_PROT_WRITE) && mach_vm_write(mach_task_self(),Common::GuestMemory::HostAddress(p,n),reinterpret_cast<vm_offset_t>(bytes),n)==KERN_SUCCESS; };
 unsigned fault=0;
#if defined(KYTY_FEX_TEST_HOOKS)
 fault=g_fiber_fault; g_fiber_fault=0;
#endif
 const bool object_written=write(fiber,&object,sizeof(object));
#if defined(KYTY_FEX_TEST_HOOKS)
 if(object_written && g_fiber_commit_hook) g_fiber_commit_hook();
#endif
 if(!object_written || (context!=0 && (fault!=0 || !write(context,&marker,8)))) {
  bool restored=fault!=2 && write(fiber,&before,sizeof(before));
  if(context!=0) restored=write(context,&stack_before,8) && restored;
  Object verify {}; uint64_t stack_verify=0;
  restored=read(fiber,&verify,sizeof(verify)) && std::memcmp(&before,&verify,sizeof(before))==0 && restored;
  if(context!=0) restored=read(context,&stack_verify,8) && stack_verify==stack_before && restored;
  return restored ? "COMMIT_FAILED" : "ROLLBACK_FAILED";
 }
 *result=0;
 return nullptr;
}
const char* FinalizeFiber(uint64_t fiber,bool (*is_code)(uint64_t,uint64_t),int32_t* result,const FiberProtectedRange* protected_ranges,size_t count) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 struct ErrnoRestore { int saved=errno; ~ErrnoRestore() { errno=saved; } } restore_errno;
 using Object=Libs::Fiber::GuestFiberObject;
 *result=int32_t(0x80590001u);
 if(fiber==0) return nullptr;
 if((fiber & (alignof(Object)-1))!=0) return "FINALIZE_ALIGNMENT_REFUSED";
 std::vector<VirtualRanges::Range> ranges;
 if(const char* error=FiberDestination(fiber,sizeof(Object),true,PROT_CPU_READ | PROT_CPU_WRITE,&ranges,is_code,protected_ranges,count)) return error;
 uint32_t magic_start=0,magic_end=0; mach_vm_size_t got=0;
 if(mach_vm_read_overwrite(mach_task_self(),Common::GuestMemory::HostAddress(fiber,4),4,reinterpret_cast<mach_vm_address_t>(&magic_start),&got)!=KERN_SUCCESS || got!=4) return "FINALIZE_READ_REFUSED";
 if(mach_vm_read_overwrite(mach_task_self(),Common::GuestMemory::HostAddress(fiber+offsetof(Object,magic_end),4),4,reinterpret_cast<mach_vm_address_t>(&magic_end),&got)!=KERN_SUCCESS || got!=4) return "FINALIZE_READ_REFUSED";
 *result=int32_t(0x80590004u);
 if(magic_start!=0xdef1649c || magic_end!=0xb37592a0) return nullptr;
 static_assert(std::atomic_ref<uint32_t>::is_always_lock_free && std::atomic_ref<uint32_t>::required_alignment<=alignof(uint32_t) && offsetof(Object,state)==4);
 auto* state=Common::GuestMemory::Pointer<uint32_t>(fiber+offsetof(Object,state),sizeof(uint32_t));
 uint32_t expected=2;
 *result=std::atomic_ref<uint32_t>(*state).compare_exchange_strong(expected,3,std::memory_order_acq_rel,std::memory_order_acquire) ? 0 : int32_t(0x80590006u);
#if defined(KYTY_FEX_TEST_HOOKS)
 if(*result==0 && g_fiber_commit_hook) g_fiber_commit_hook();
#endif
 return nullptr;
}
#endif
