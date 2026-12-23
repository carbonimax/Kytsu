// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
static std::vector<VirtualRanges::Range> g_vm_before;
static uint64_t g_vm_begin=0;
uint64_t VmGeneration() { std::lock_guard<OperationMutex> operation(g_memory_operation_mutex); return g_vm_generation; }
// refusal names the branch: vm_unbound, vm_pending (a creation is open, transient), vm_views_unpublished, vm_views_overflow,
// vm_conflict (a change on the own interval or on a current view of its bytes, or a lost history).
bool VmRangeUnchanged(uint64_t generation,uint64_t address,uint64_t size,const char** refusal) {
 const auto refuse=[&](const char* branch) { if(refusal) *refusal=branch; return false; };
 std::lock_guard operation(g_memory_operation_mutex);
 if(!g_virtual_ranges || !g_physical_memory || !generation) return refuse("vm_unbound");
 if(g_vm_pending) return refuse("vm_pending");
 if(generation==g_vm_generation) return true;
 // Every VM mutator holds the operation mutex, so these views are current. A Direct change elsewhere only adds, drops or
 // protects another view: it conflicts only on a current view of these bytes (a dropped view no longer reaches them).
 // A hole (unmapped, or outside the catalogue) has no Direct view; a change that made it overlaps the own interval.
 std::vector<DirectCpuAlias> views{{address,size}};
 std::vector<VirtualRanges::Range> span;
 g_virtual_ranges->QueryFragments(address,size,&span);
 for(const auto& r:span) {
  if(r.type!=VirtualRangeType::Direct) continue;
  bool published=false;
  for(const auto& view:g_physical_memory->FindMappings(r.offset,r.size,&published)) {
   if(view.offset>UINT64_MAX-view.size || r.offset>UINT64_MAX-r.size) return refuse("vm_views_overflow");
   const uint64_t begin=std::max(r.offset,view.offset),end=std::min(r.offset+r.size,view.offset+view.size);
   if(begin<end) views.push_back({view.start+begin-view.offset,end-begin});
  }
  if(!published) return refuse("vm_views_unpublished");
 }
 Common::LockGuard catalogue(g_virtual_ranges->GetGpuCodeMutex());
 const auto change=g_virtual_ranges->GpuCodeVmConflict(generation,g_vm_generation,address,size,views,/*direct_by_alias=*/true);
 if(!change) return true;
 std::fprintf(stderr,"VM_RANGE_REFUSED branch=vm_conflict generation=%llu current=%llu address=%llx size=%llx views=%zu change_generation=%llu change_start=%llx change_size=%llx direct=%d guard=%d\n",
              (unsigned long long)generation,(unsigned long long)g_vm_generation,(unsigned long long)address,(unsigned long long)size,views.size(),
              (unsigned long long)change->generation,(unsigned long long)change->start,(unsigned long long)change->size,int(change->may_change_direct),int(change->guard_only));
 return refuse("vm_conflict");
}
#if defined(KYTY_FEX_GUEST)
GuestWaitWord* GuestWaitWord::s_waiters=nullptr;
// Bit 32768: the list edit holds the operation mutex shared (it still waits out a VM edit in progress, as before) and the
// leaf list mutex; a waiter linked after an edit's invalidation proves its range anew at its first Read (m_generation 0).
GuestWaitWord::GuestWaitWord(uint64_t guest):m_guest(guest) {
 const VmReadHold operation(Graphics::PerfStats::Counter::X86VmWaitWordCalls);
 std::unique_lock list(g_wait_words_mutex,std::defer_lock);
 if(Common::GuestMemory::X86ModelVmRead()) list.lock();
 m_next=s_waiters;
 s_waiters=this;
}
GuestWaitWord::~GuestWaitWord() {
 const VmReadHold operation(Graphics::PerfStats::Counter::X86VmWaitWordCalls);
 std::unique_lock list(g_wait_words_mutex,std::defer_lock);
 if(Common::GuestMemory::X86ModelVmRead()) list.lock();
 auto** link=&s_waiters;
 while(*link!=this) link=&(*link)->m_next;
 *link=m_next;
}
GuestWaitWord::ReadStatus GuestWaitWord::Read(uint64_t* value) const {
 const bool prof=OperationProf();
 const auto note=[prof](WaitWordNote n) { if(prof) [[unlikely]] g_wait_word[n].fetch_add(1,std::memory_order_relaxed); };
 const auto readable=[this](const VirtualRanges::Range& range) {
  return (range.protection&(PROT_CPU_READ|PROT_CPU_WRITE)) && range.start+range.size-m_guest>=sizeof(uint64_t);
 };
 // The kernel copy cannot fault (a watched, protected or unmapped page refuses it). It stands for the locked read while
 // no range edit (generation) nor replacement of this word happened since the range was proven and around the copy.
 const auto copy=[&](uint64_t generation,uint64_t* word) {
  // KYTY_ARM_UMTX_FAST=1: one 8 byte load that returns false on a fault (fexGuest.cpp), for the same answer.
  static const bool fast=[] { const char* value=std::getenv("KYTY_ARM_UMTX_FAST"); return value!=nullptr && std::strcmp(value,"1")==0; }();
  if(fast) {
   if(!kyty_guest_copy_fixup(word,Common::GuestMemory::Pointer<const void>(m_guest,sizeof(*word)),sizeof(*word))) { note(WaitWordCopy); return false; }
   std::atomic_thread_fence(std::memory_order_acquire);
   if(VirtualRangesGeneration()!=generation || m_replaced.load(std::memory_order_acquire)) { note(WaitWordChanged); return false; }
   return true;
  }
  mach_vm_size_t got=0;
  const auto rc=mach_vm_read_overwrite(mach_task_self(),Common::GuestMemory::HostAddress(m_guest,sizeof(*word)),sizeof(*word),reinterpret_cast<mach_vm_address_t>(word),&got);
  if(rc!=KERN_SUCCESS || got!=sizeof(*word)) { note(WaitWordCopy); return false; }
  if(VirtualRangesGeneration()!=generation || m_replaced.load(std::memory_order_acquire)) { note(WaitWordChanged); return false; }
  return true;
 };
 // Every miss or doubt takes the locked path below, which alone answers Invalid or HostUnreadable.
 if(!m_replaced.load(std::memory_order_acquire) && Common::GuestMemory::Valid(m_guest,sizeof(*value)) && !(m_guest%alignof(uint64_t))) {
  uint64_t word=0;
  if(const auto generation=VirtualRangesGeneration(); m_generation==generation) {
   // No lock and no range access (Shutdown frees the ranges under the exclusive hold).
   if(copy(generation,&word)) { note(WaitWordFast); *value=word; return ReadStatus::Ready; }
  } else {
   // Proof at a new generation: never waits, and while held no edit, transaction step nor Shutdown runs.
   OperationTryReadLock operation(g_memory_operation_mutex);
   VirtualRanges::Range range{};
   const auto proven=VirtualRangesGeneration();
   if(!operation.owns_lock()) note(WaitWordBusy);
   else if(!g_virtual_ranges || !g_virtual_ranges->Query(m_guest,0,&range) || !readable(range)) note(WaitWordRange);
   else if(copy(proven,&word)) { m_generation=proven; note(WaitWordReproved); *value=word; return ReadStatus::Ready; }
  }
 } else note(m_replaced.load(std::memory_order_relaxed) ? WaitWordReplaced : WaitWordRange);
 // Locked path, unchanged: shared, it excludes every exclusive holder (unmap, mprotect, m_replaced writers);
 // ReadGuestWaitWord excludes the tracker protections.
 OperationReadLock operation(g_memory_operation_mutex);
 VirtualRanges::Range range{};
 if(m_replaced.load(std::memory_order_relaxed) || !g_guest_address_space || !g_virtual_ranges || !Common::GuestMemory::Valid(m_guest,sizeof(*value)) ||
    m_guest%alignof(uint64_t) || !g_virtual_ranges->Query(m_guest,0,&range) || !readable(range)) return ReadStatus::Invalid;
 if(!g_guest_address_space->ReadGuestWaitWord(m_guest,value)) return ReadStatus::HostUnreadable;
 // No edit runs under this hold: the proof stands for the lock-free reads at this generation.
 m_generation=VirtualRangesGeneration();
 return ReadStatus::Ready;
}
#endif
void RuntimeAllocation(bool enabled,bool private_page) { g_vm_runtime=enabled; g_vm_private_page=enabled && private_page; }
bool BeginCreateVm() {
 std::lock_guard<OperationMutex> operation(g_memory_operation_mutex);
 if(g_vm_pending || !g_virtual_ranges || !g_guest_address_space) return false;
 g_vm_before=g_virtual_ranges->SnapshotGuest(); g_vm_begin=g_vm_generation; g_vm_added.clear(); g_vm_added.reserve(128); g_vm_pending=true;
 return true;
}
bool CheckCreateVm(bool (*is_code)(uint64_t,uint64_t),uint64_t* added,uint64_t* generation) {
 std::lock_guard<OperationMutex> operation(g_memory_operation_mutex);
 if(!g_vm_pending || g_vm_generation!=g_vm_begin+g_vm_added.size()) return false;
 uint64_t before_size=0,after_size=0,new_size=0;
 const auto current=g_virtual_ranges->SnapshotGuest();
 for(const auto& old:g_vm_before) {
  before_size+=old.size; std::vector<VirtualRanges::Range> span;
  if(!g_virtual_ranges->QuerySpan(old.start,old.size,&span)) return false;
  for(const auto& r:span) if(r.type!=old.type || r.protection!=old.protection || r.memory_type!=old.memory_type || r.disallow_merge!=old.disallow_merge || std::memcmp(r.name,old.name,KERNEL_MAXIMUM_NAME_LENGTH)!=0 || r.offset!=(old.type==VirtualRangeType::Direct ? old.offset+r.start-old.start : old.offset)) return false;
 }
 for(const auto& r:current) after_size+=r.size;
 for(const auto& [address,size]:g_vm_added) {
  std::vector<VirtualRanges::Range> span;
  if(is_code(address,size) || !g_guest_address_space->InventoryPrivate(address,size) || !g_virtual_ranges->QuerySpan(address,size,&span)) return false;
  for(const auto& old:g_vm_before) if(VirtualRangesOverlap(address,size,old.start,old.size)) return false;
  for(const auto& r:span) if(r.type!=VirtualRangeType::Runtime || r.protection!=(PROT_CPU_READ|PROT_CPU_WRITE)) return false;
  uint64_t cursor=Common::GuestMemory::HostAddress(address,size),end=cursor+size;
  while(cursor<end) {
   mach_vm_address_t host=cursor; mach_vm_size_t extent=0; vm_region_basic_info_data_64_t info {}; mach_msg_type_number_t count=VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object=MACH_PORT_NULL;
   const auto rc=mach_vm_region(mach_task_self(),&host,&extent,VM_REGION_BASIC_INFO_64,reinterpret_cast<vm_region_info_t>(&info),&count,&object);
   if(object!=MACH_PORT_NULL) mach_port_deallocate(mach_task_self(),object);
   if(rc!=KERN_SUCCESS || host>cursor || extent==0 || extent>UINT64_MAX-host || host+extent<=cursor || info.protection!=(VM_PROT_READ|VM_PROT_WRITE)) return false;
   cursor=std::min(end,host+extent);
  }
  new_size+=size;
 }
 if(after_size!=before_size+new_size || g_vm_added.empty()) return false;
 *added=g_vm_added.size(); *generation=g_vm_generation;
 return true;
}
#if defined(KYTY_FEX_GUEST)
bool FreshRuntimePage(uint64_t address) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 if(!g_vm_pending || g_vm_generation!=g_vm_begin+1 || g_vm_added.size()!=1 || g_vm_added[0]!=std::pair<uint64_t,uint64_t>{address,0x4000} || !PrivateRuntimePage(address)) return false;
 for(const auto& old:g_vm_before) if(VirtualRangesOverlap(address,0x4000,old.start,old.size)) return false;
 return true;
}
#endif
void EndCreateVm() { std::lock_guard<OperationMutex> operation(g_memory_operation_mutex); g_vm_pending=false; g_vm_before.clear(); g_vm_added.clear(); }
#endif
