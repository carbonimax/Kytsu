// Included by memory.cpp after the existing VM tables and root-storage owner.
struct DirectCpuRecord {
 std::shared_ptr<void> backing;
 uint64_t address,physical,storage_address,storage_physical,storage_size,width;
 DirectCpuAccess access;
 int resource_rights=0;
 uint8_t alias_cpu_rights=0;
 // The page lease of a FEX watch fault (PrepareCpuGpuWatch), marked before it is visible.
 bool fault_watch=false;
 void* canonical;
 std::vector<DirectCpuAlias> aliases,exact_read_aliases;
 bool shares_pm4_page=false;
 std::vector<std::pair<DirectCpuAlias,Common::VirtualMemory::Mode>> alias_cpu_protections;
};
#if defined(KYTY_FEX_GUEST)
// A store through a record's canonical bytes, noted for the stream copies (Graphics::NoteGuestStore).
static void NoteRecordStore(const DirectCpuRecord& record) noexcept {
 Graphics::NoteGuestStore(record.address,record.width);
}
#endif
struct DirectCpuFootprint { uint64_t address,size; bool physical=false; };
static std::mutex g_direct_cpu_mutex;
static std::vector<std::weak_ptr<const DirectCpuRecord>> g_direct_cpu_accesses;
static thread_local bool t_fault_watch_acquire=false;
// This thread's current run of fault-watch refusals of one span.
struct FaultWatchRun { uint64_t address=0,width=0; std::chrono::steady_clock::time_point first{},last{}; uint32_t retries=0; };
static thread_local FaultWatchRun t_fault_watch_run;
struct DirectCpuPendingRange { const void* owner; DirectCpuFootprint range; bool poisoned=false,exclusive=false; };
static std::vector<DirectCpuPendingRange> g_direct_cpu_pending;
static bool g_direct_cpu_open=true;
#if defined(KYTY_FEX_TEST_HOOKS)
static void (*g_direct_cpu_mutation_hook)(uint64_t,uint64_t)=nullptr;
void DirectCpuMutationHookForTest(void (*hook)(uint64_t,uint64_t)) { g_direct_cpu_mutation_hook=hook; }
#endif
static DirectCpuStatus DirectCpuPending(uint64_t address,uint64_t size,bool physical) {
 DirectCpuStatus status=DirectCpuStatus::Ready;
 for(const auto& entry:g_direct_cpu_pending) if(entry.range.physical==physical && VirtualRangesOverlap(address,size,entry.range.address,entry.range.size)) {
  if(entry.poisoned) return GpuCodeRefuse("pending.poisoned","address,size,physical,pending_address,pending_size",{address,size,uint64_t(physical),entry.range.address,entry.range.size},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
  status=DirectCpuStatus::RetryMutation;
 }
 return status;
}
#if defined(KYTY_FEX_GUEST)
DirectCpuStatus CheckVideoOutGpuReadMapping(uint64_t data_address,uint64_t data_size,uint64_t metadata_address,uint64_t metadata_size,const char*& stage) {
 // The CP or a port lock can be held here. No VM ownership survives the check.
 // A held VM lock, a pending VM transaction or a pending mutation is transient: RetryMutation, never a refusal.
 std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
 if(!operation.owns_lock()) { stage="operation_lock"; NoteCpGRefusal(CpGSite::Other); return DirectCpuStatus::RetryMutation; }
 if(!g_gpu_resources || !g_virtual_ranges || !g_physical_memory || !g_guest_address_space) { stage="vm_unavailable"; return DirectCpuStatus::CoherenceUnavailable; }
#if defined(KYTY_FEX_GUEST)
 if(g_vm_pending) { stage="vm_pending"; return DirectCpuStatus::RetryMutation; }
#endif
 std::unique_lock direct(g_direct_cpu_mutex,std::try_to_lock);
 if(!direct.owns_lock()) { stage="direct_lock"; return DirectCpuStatus::RetryMutation; }
 if(!g_direct_cpu_open) { stage="direct_closed"; return DirectCpuStatus::CoherenceUnavailable; }
 std::vector<VirtualRanges::Range> ranges;
 // shortcut: validate Direct backing, extend when another GPU mapping type has a backing proof.
 const auto readable=[&](uint64_t address,uint64_t size) {
  if(!address || !Common::GuestMemory::Valid(address,size)) { stage="range"; return DirectCpuStatus::InvalidRange; }
  if(const auto status=DirectCpuPending(address,size,false); status!=DirectCpuStatus::Ready) { stage="pending_virtual"; return status; }
  if(!g_gpu_resources->IsMapped(address,size) || !g_virtual_ranges->QuerySpan(address,size,&ranges,GpuCodeAliasLimit)) { stage="unmapped"; return DirectCpuStatus::AccessDenied; }
  for(const auto& range:ranges) {
   if(range.type!=VirtualRangeType::Direct || range.gpu_excluded || !(range.protection&PROT_GPU_READ)) { stage="not_gpu_readable_direct"; return DirectCpuStatus::AccessDenied; }
   if(const auto status=DirectCpuPending(range.offset,range.size,true); status!=DirectCpuStatus::Ready) { stage="pending_physical"; return status; }
   if(!g_guest_address_space->BackingMatches(range.start,range.size,range.offset,true) || !g_physical_memory->CanMapDirect(range.offset,range.size)) { stage="backing"; return DirectCpuStatus::AccessDenied; }
  }
  return DirectCpuStatus::Ready;
 };
 const auto data=readable(data_address,data_size);
 return data!=DirectCpuStatus::Ready || metadata_size==0 ? data : readable(metadata_address,metadata_size);
}

#endif
static bool DirectCpuLive(const DirectCpuFootprint& range,std::optional<DirectCpuLiveSpan>* physical_match=nullptr) {
 std::erase_if(g_direct_cpu_accesses,[](const auto& owner) { return owner.expired(); });
 for(const auto& weak:g_direct_cpu_accesses) if(const auto owner=weak.lock()) {
  if(range.physical && VirtualRangesOverlap(range.address,range.size,owner->storage_physical,owner->storage_size)) {
   if(physical_match) *physical_match=DirectCpuLiveSpan{owner->access,owner->address,owner->width,owner->physical,owner->storage_physical,owner->storage_size};
   return true;
  }
  if(!range.physical) {
   if(VirtualRangesOverlap(range.address,range.size,owner->storage_address,owner->storage_size)) return true;
   for(const auto& alias:owner->aliases) if(VirtualRangesOverlap(range.address,range.size,alias.address,alias.size)) return true;
  }
 }
 return false;
}
class DirectCpuMutation;
static thread_local DirectCpuMutation* g_direct_cpu_transaction=nullptr;
class DirectCpuMutation final {
public:
 explicit DirectCpuMutation(bool exclusive=false,std::unique_lock<std::mutex> capture_lock={}):m_parent(g_direct_cpu_transaction),m_exclusive(exclusive),m_capture_lock(std::move(capture_lock)),m_uncaught(std::uncaught_exceptions()) { g_direct_cpu_transaction=this; }
 ~DirectCpuMutation() {
  g_direct_cpu_transaction=m_parent;
  auto* owner=this;while(owner->m_parent) owner=owner->m_parent;
  const bool unwinding=std::uncaught_exceptions()>m_uncaught;
  if(m_parent && !unwinding) return;
  std::unique_lock lock(g_direct_cpu_mutex,std::defer_lock);if(!owner->m_capture_lock.owns_lock()) lock.lock();
  if(unwinding) for(auto& entry:g_direct_cpu_pending) if(entry.owner==owner) entry.poisoned=true;
  if(!m_parent) std::erase_if(g_direct_cpu_pending,[this](const auto& entry) { return entry.owner==this && !entry.poisoned; });
 }
 DirectCpuMutation(const DirectCpuMutation&)=delete;
 DirectCpuMutation& operator=(const DirectCpuMutation&)=delete;
 void Poison() {
  auto* owner=this; while(owner->m_parent) owner=owner->m_parent;
  std::lock_guard lock(g_direct_cpu_mutex);
  for(auto& entry:g_direct_cpu_pending) if(entry.owner==owner) entry.poisoned=true;
 }
 // removes_read: a protection change that leaves no host read right (mprotect to none), refused over in-place PM4 as an unmap.
 bool Begin(uint64_t address,uint64_t size,uint64_t physical=0,uint64_t physical_size=0,bool replace_views=true,bool retire_physical_aliases=false,bool removes_read=false) {
  if((size && size>UINT64_MAX-address) || (physical_size && physical_size>UINT64_MAX-physical)) return false;
  std::unique_lock lock(g_direct_cpu_mutex);
  // Identity view: a removed span the CP reads in place refuses, in the same hold as the pending ranges below (RetainIdentityPm4).
  if((replace_views || removes_read) && size && IdentityPm4Busy(address,size)) return false;
  std::vector<DirectCpuFootprint> ranges;
  const auto add_virtual=[&](uint64_t begin,uint64_t bytes,bool replace) {
   ranges.push_back({begin,bytes});
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
   if(replace) for(const auto& effect:g_guest_address_space->BackingUnmapRanges(begin,bytes)) ranges.push_back({effect.first,effect.second});
#else
   const long page_query=sysconf(_SC_PAGESIZE);
   if(page_query<=0) return false;
   const uint64_t page=static_cast<uint64_t>(page_query),aligned=begin-begin%page,end=begin+bytes,tail=(page-end%page)%page;
   if(tail>UINT64_MAX-end) return false;
   ranges.push_back({aligned,end+tail-aligned});
#endif
   return true;
  };
  if(size && !add_virtual(address,size,replace_views)) return false;
  if(physical_size) {
   ranges.push_back({physical,physical_size,true});
   for(const auto& alias:g_physical_memory->FindMappings(physical,physical_size)) if((retire_physical_aliases && IdentityPm4Busy(alias.start,alias.size)) || !add_virtual(alias.start,alias.size,retire_physical_aliases)) return false;
  }
  // Query clipped logical Direct spans, including holes between them, without inventing rights.
  const auto virtual_ranges=ranges;
  for(const auto& range:virtual_ranges) if(!range.physical && range.size) {
   uint64_t current=range.address,end=range.address+range.size;
   while(current<end) {
    VirtualRanges::Range mapping {};
    if(!g_virtual_ranges->Query(current,1,&mapping) || mapping.start>=end) break;
    const uint64_t begin=std::max(current,mapping.start),stop=std::min(end,mapping.start+mapping.size);
    if(stop<=begin) return false;
    if(mapping.type==VirtualRangeType::Direct) ranges.push_back({mapping.offset+begin-mapping.start,stop-begin,true});
    current=stop;
   }
  }
  auto* owner=this;
  while(owner->m_parent) owner=owner->m_parent;
  for(const auto& range:ranges) {
   if(DirectPm4Busy(range.address,range.size,range.physical) || DirectCpuLive(range) || DirectCpuPending(range.address,range.size,range.physical)==DirectCpuStatus::CoherenceUnavailable) return false;
   // SetFlip retains its pages while G is released for CP/GPU preparation; foreign VM mutations must refuse.
   for(const auto& entry:g_direct_cpu_pending) if(entry.owner!=owner && (owner->m_exclusive || entry.exclusive) && entry.range.physical==range.physical && VirtualRangesOverlap(entry.range.address,entry.range.size,range.address,range.size)) return false;
  }
  for(const auto& range:ranges) g_direct_cpu_pending.push_back({owner,range,false,owner->m_exclusive});
  lock.unlock();
#if defined(KYTY_FEX_TEST_HOOKS)
  if(!m_parent && g_direct_cpu_mutation_hook) g_direct_cpu_mutation_hook(address,size);
#endif
  return true;
 }
 bool BeginGpuCode(uint64_t address,uint64_t size,std::optional<uint64_t> physical,std::span<const DirectCpuAlias> aliases,std::vector<DirectCpuFootprint>& ranges,std::span<const std::shared_ptr<const DirectCpuRecord>> retained_writers) {
  if(!m_capture_lock.owns_lock() || m_parent || aliases.size()>GpuCodeAliasLimit || g_direct_cpu_accesses.size()>GpuCodeTableLimit || g_direct_cpu_pending.size()>GpuCodeTableLimit) return false;
  std::erase_if(g_direct_cpu_accesses,[](const auto& owner) { return owner.expired(); });
  // Compare ownership without locking weak records: their last owner cannot be destroyed under E/R/G.
  for(const auto& access:g_direct_cpu_accesses)
   if(std::ranges::none_of(retained_writers,[&](const auto& writer) {
    return !writer.owner_before(access) && !access.owner_before(writer);
   })) return false;
  ranges.clear();ranges.push_back({address,size});if(physical) ranges.push_back({*physical,size,true});
  if(physical) for(const auto& alias:aliases) ranges.push_back({alias.address,alias.size});
  for(const auto& writer:retained_writers) {
   if(!writer || writer->access!=DirectCpuAccess::GpuResourceSpan || !(writer->resource_rights&PROT_GPU_WRITE) ||
      writer->aliases.size()!=1 || writer->aliases.front().address!=writer->storage_address ||
      writer->aliases.front().size!=writer->storage_size ||
      std::ranges::none_of(g_direct_cpu_accesses,[&](const auto& access) {
       return !writer.owner_before(access) && !access.owner_before(writer);
      })) return false;
   for(const auto& range:ranges)
    if(VirtualRangesOverlap(range.address,range.size,range.physical ? writer->storage_physical : writer->storage_address,writer->storage_size))
     return false;
  }
  if(g_direct_cpu_pending.capacity()-g_direct_cpu_pending.size()<ranges.size()) return false;
  for(const auto& range:ranges) {
   if(DirectCpuPending(range.address,range.size,range.physical)==DirectCpuStatus::CoherenceUnavailable) return false;
   for(const auto& entry:g_direct_cpu_pending) if(entry.owner!=this && entry.range.physical==range.physical && VirtualRangesOverlap(entry.range.address,entry.range.size,range.address,range.size)) return false;
  }
  for(const auto& range:ranges) g_direct_cpu_pending.push_back({this,range,false,true});
  return true;
 }

private:
 DirectCpuMutation* m_parent;
 bool m_exclusive=false;
 std::unique_lock<std::mutex> m_capture_lock;
 int m_uncaught;
};

struct GpuCodeScratch::Impl {
 std::vector<VirtualRanges::Range> logical,storage,views;
 std::vector<PhysicalMemory::AllocatedBlock> blocks;
 std::vector<VirtualRanges::Range> mappings;
 std::vector<DirectCpuAlias> aliases;
 std::vector<DirectCpuFootprint> reservations;
 GpuCodeIdentity identity,private_identity;
 bool prepared=false;
};
GpuCodeScratch::GpuCodeScratch():m_impl(std::make_unique<Impl>()) {}
GpuCodeScratch::~GpuCodeScratch()=default;
DirectCpuStatus GpuCodeScratch::Prepare() {
 auto& s=*m_impl;
 s.logical.reserve(GpuCodeAliasLimit);s.storage.reserve(GpuCodeAliasLimit);s.views.reserve(GpuCodeAliasLimit);
 s.blocks.reserve(GpuCodeAliasLimit);s.mappings.reserve(GpuCodeAliasLimit);s.aliases.reserve(GpuCodeAliasLimit);s.reservations.reserve(GpuCodeAliasLimit+2);
 s.prepared=false;s.identity={};s.private_identity={};s.identity.direct.emplace();
 s.identity.direct->mappings.reserve(GpuCodeAliasLimit);s.identity.direct->allocations.reserve(GpuCodeAliasLimit);
 std::unique_lock lock(g_direct_cpu_mutex,std::try_to_lock);
 if(!lock.owns_lock()) return GpuCodeRefuse("scratch.direct_cpu_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 const auto pending_count=g_direct_cpu_pending.size();
 if(pending_count>GpuCodeTableLimit) return GpuCodeRefuse("scratch.pending_cap","count,limit",{pending_count,GpuCodeTableLimit});
 const auto access_count=g_direct_cpu_accesses.size();
 if(access_count>GpuCodeTableLimit) return GpuCodeRefuse("scratch.access_cap","count,limit",{access_count,GpuCodeTableLimit});
 g_direct_cpu_pending.reserve(GpuCodeTableLimit+GpuCodeAliasLimit+2);s.prepared=true;
 return DirectCpuStatus::Ready;
}

// Common::GuestMemory::X86ModelCpRead: the class of a GPU-thread read lease, 0 scalar (Read32,
// Read64), 1 PM4 span; -1 for another access, another thread or the bit unset. Logged once: the witness, or the prerequisite.
static int X86CpReadClass(DirectCpuAccess access) {
 if(!Common::GuestMemory::X86ModelCpRead() || !Graphics::GuestGpu::IsGpuThread()) return -1;
 const int kind=access==DirectCpuAccess::Read32 || access==DirectCpuAccess::Read64 ? 0 : access==DirectCpuAccess::Pm4ReadSpan ? 1 : -1;
 if(kind<0) return -1;
#if defined(KYTY_FEX_GUEST)
 [[maybe_unused]] static const bool witness=[] { std::fprintf(stderr,"X86_MODEL bit=8192 active check=%u\n",0u); return true; }();
 return kind;
#else
 [[maybe_unused]] static const bool witness=[] { std::fprintf(stderr,"X86_MODEL_PREREQ bit=8192 missing=fex_guest\n"); return true; }();
 return -1;
#endif
}
DirectCpuStatus TryGpuCodeVmGeneration(uint64_t& out) {
#if defined(KYTY_FEX_GUEST)
 std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
 if(!operation.owns_lock()) {
  NoteCpGRefusal(CpGSite::GenerationExclusive); return GpuCodeRefuse("generation.operation_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 }
 if(g_vm_pending) return DirectCpuStatus::RetryMutation;
 out=g_vm_generation;
 if(auto* record=g_gpu_code_refusal; record && !record->site) { record->current_generation=out;record->current_generation_present=true; }
 return DirectCpuStatus::Ready;
#else
 return GpuCodeRefuse("generation.compile_domain");
#endif
}
DirectCpuStatus TryGpuCodeAdmission(const std::shared_ptr<GpuCodePreparation>& preparation) {
 return g_gpu_resources ? g_gpu_resources->TryGpuCodeAdmission(preparation) : GpuCodeRefuse("admission.renderer_absent");
}
#if defined(KYTY_FEX_GUEST)
DirectCpuStatus TryGpuCodeVmGenerationGuard(uint64_t& out,bool cp_retry) {
 // A shared hold, in try: it excludes every exclusive and escalated holder, so the pending flag's writers (exclusive) and
 // every VM edit (OperationEditWitness exits on an edit under an unescalated guard). Unlike the guard, it is not refused
 // by an unescalated guard holder (the HLE bridge holds one about a fifth of the time), which writes neither. Both locks are
 // tries: no order to keep. The generation itself is written under the VirtualRanges mutex, taken below.
 std::optional<OperationTryReadLock> guard(std::in_place,g_memory_operation_mutex);
 if(!guard->owns_lock()) {
  NoteCpGRefusal(CpGSite::GenerationShared);
  return GpuCodeRefuse("generation.shared_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 }
 if(!g_virtual_ranges) return GpuCodeRefuse("generation.vm_absent");
 auto& virtual_mutex=g_virtual_ranges->GetGpuCodeMutex();
 if(!virtual_mutex.TryLock()) return GpuCodeRefuse("generation.virtual_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 const bool pending=g_vm_pending;
 out=g_vm_generation;
 virtual_mutex.Unlock();
 return pending ? DirectCpuStatus::RetryMutation : DirectCpuStatus::Ready;
}
DirectCpuStatus TryGpuCodeCleanDirect(uint64_t address,uint64_t size,bool direct_draw) {
 if(!g_gpu_resources) return GpuCodeRefuse("clean.renderer_absent");
 // Whole tracker pages, as the capture's storage span (CaptureDirectGpuCode).
 const uint64_t page=Graphics::TRACKER_PAGE_SIZE,start=address-address%page,end=address+size,tail=(page-end%page)%page;
 if(!size || tail>UINT64_MAX-end || !Common::GuestMemory::Valid(start,end+tail-start)) return GpuCodeRefuse("clean.bounds");
 const DirectCpuAlias range{start,end+tail-start};
 return g_gpu_resources->TryGpuCodeClean(std::span(&range,1),false,direct_draw);
}
std::unique_lock<std::mutex> TryGpuCodeDirectTables() { return std::unique_lock(g_direct_cpu_mutex,std::try_to_lock); }
// Direct draw route: the VM part of a sole view verdict (storage shape, other views of the physical bytes), per
// tracker page span. It reads only VirtualRanges and the PhysicalMemory mappings, whose edits count g_vma_generation (Edited())
// and g_physical_mapping_edits under their own mutex before they change anything: a verdict taken under both mutexes at
// both counts stays exact until the next edit starts, as the protection query memo (KernelQueryMemoryProtection). Direct
// mapped by span, GPU thread only. The live accesses and the pending mutations are checked at every call, under the tables.
struct GpuCodeSoleMemo { uint64_t start=0,span=0,vma=0,physical_edits=0,physical=0; bool code=false; };
thread_local std::array<GpuCodeSoleMemo,1024> t_gpu_code_sole_memo{};
// The VM part, without the live accesses: each caller checks them (GpuCodeSoleView, GpuCodeSoleViewDirect). `physical`: the
// span's physical start for a Direct verdict, none for certified code.
static DirectCpuStatus GpuCodeSoleViewImpl(const std::unique_lock<std::mutex>& tables,uint64_t address,uint64_t size,bool remember,bool* remembered,std::optional<uint64_t>* physical_out=nullptr) {
 if(remembered) *remembered=false;
 if(!tables.owns_lock() || tables.mutex()!=&g_direct_cpu_mutex) return GpuCodeRefuse("sole.tables_not_held");
 if(!g_virtual_ranges || !g_physical_memory) return GpuCodeRefuse("sole.tables_absent");
 const uint64_t page=Graphics::TRACKER_PAGE_SIZE,start=address-address%page,end=address+size,tail=(page-end%page)%page;
 if(!size || tail>UINT64_MAX-end || !Common::GuestMemory::Valid(start,end+tail-start)) return GpuCodeRefuse("sole.bounds");
 const uint64_t span=end+tail-start;
 if(DirectCpuPending(start,span,false)!=DirectCpuStatus::Ready) return GpuCodeRefuse("sole.pending_virtual");
 auto& memo=t_gpu_code_sole_memo[(start/page*0x9e3779b97f4a7c15ull^span/page)%t_gpu_code_sole_memo.size()];
 if(remember && memo.span==span && memo.start==start && memo.vma==g_vma_generation.load(std::memory_order_acquire) &&
    memo.physical_edits==g_physical_mapping_edits.load(std::memory_order_acquire)) {
  if(!memo.code && DirectCpuPending(memo.physical,span,true)!=DirectCpuStatus::Ready) return GpuCodeRefuse("sole.pending_physical");
  if(remembered) *remembered=true;
  if(physical_out && !memo.code) *physical_out=memo.physical;
  return DirectCpuStatus::Ready;
 }
 const auto release=[](Common::Mutex* mutex) { mutex->Unlock(); };
 auto& virtual_mutex=g_virtual_ranges->GetGpuCodeMutex();if(!virtual_mutex.TryLock()) return GpuCodeRefuse("sole.virtual_try");
 std::unique_ptr<Common::Mutex,decltype(release)> virtual_lock(&virtual_mutex,release);
 auto& physical_mutex=g_physical_memory->GetMutex();if(!physical_mutex.TryLock()) return GpuCodeRefuse("sole.physical_try");
 std::unique_ptr<Common::Mutex,decltype(release)> physical_lock(&physical_mutex,release);
 // Under both mutexes: no edit of either is between its count and its change.
 const auto vma=g_vma_generation.load(std::memory_order_acquire),physical_edits=g_physical_mapping_edits.load(std::memory_order_acquire);
 const auto ready=[&](bool code,uint64_t physical) {
  if(remember) memo={start,span,vma,physical_edits,physical,code};
  if(physical_out && !code) *physical_out=physical;
  return DirectCpuStatus::Ready;
 };
 thread_local std::vector<VirtualRanges::Range> storage;
 if(!g_virtual_ranges->QuerySpan(start,span,&storage,GpuCodeAliasLimit) || storage.empty()) return GpuCodeRefuse("sole.storage_query");
 // Certified program code has one view, as the capture's alias list for it.
 if(std::ranges::all_of(storage,[](const auto& range) { return range.type==VirtualRangeType::Code; })) return ready(true,0);
 const auto physical=storage.front().offset;
 for(const auto& range:storage) if(range.type!=VirtualRangeType::Direct || range.offset!=physical+range.start-start) return GpuCodeRefuse("sole.storage_shape");
 if(span>UINT64_MAX-physical || DirectCpuPending(physical,span,true)!=DirectCpuStatus::Ready) return GpuCodeRefuse("sole.pending_physical");
 if(g_physical_memory->GetMappings().size()>GpuCodeTableLimit) return GpuCodeRefuse("sole.mapping_table_cap");
 for(const auto& [view_address,mapping]:g_physical_memory->GetMappings()) {
  if(!VirtualRangesOverlap(physical,span,mapping.start_addr,mapping.size)) continue;
  const auto begin=std::max(physical,mapping.start_addr);
  if(view_address+(begin-mapping.start_addr)!=start+(begin-physical)) return GpuCodeRefuse("sole.other_view","view,physical",{view_address,begin});
 }
 return ready(false,physical);
}
DirectCpuStatus GpuCodeSoleView(const std::unique_lock<std::mutex>& tables,uint64_t address,uint64_t size) {
 // BeginGpuCode without retained writers: any live access refuses, wherever it is.
 if(tables.owns_lock() && tables.mutex()==&g_direct_cpu_mutex) {
  std::erase_if(g_direct_cpu_accesses,[](const auto& owner) { return owner.expired(); });
  if(!g_direct_cpu_accesses.empty()) return GpuCodeRefuse("sole.live_access","count",{g_direct_cpu_accesses.size()});
 }
 return GpuCodeSoleViewImpl(tables,address,size,false,nullptr);
}
DirectCpuStatus GpuCodeSoleViewDirect(const std::unique_lock<std::mutex>& tables,uint64_t address,uint64_t size,bool* remembered,std::optional<uint64_t>* physical_out) {
 std::optional<uint64_t> physical;
 if(const auto status=GpuCodeSoleViewImpl(tables,address,size,true,remembered,&physical);status!=DirectCpuStatus::Ready) return status;
 if(physical_out) *physical_out=physical;
 // Bit 64 copies only: a live access refuses when it reaches the span's bytes. Every live record is a qualified Direct lease
 // (DirectCpuLease::Qualify) whose storage and aliases cover every view of its physical bytes; the verdict above holds the span's
 // single view, so the physical overlap decides for a Direct span, the logical one for certified code (no Direct view). A live
 // access elsewhere moves no byte of the span: its writes stay in its own physical bytes, its protections on its own views.
 const uint64_t page=Graphics::TRACKER_PAGE_SIZE,start=address-address%page,end=address+size,span=end+(page-end%page)%page-start;
 std::erase_if(g_direct_cpu_accesses,[](const auto& owner) { return owner.expired(); });
 std::shared_ptr<const DirectCpuRecord> first,hit;
 for(const auto& weak:g_direct_cpu_accesses) if(const auto owner=weak.lock()) {
  if(!first) first=owner;
  if(VirtualRangesOverlap(start,span,owner->storage_address,owner->storage_size) || (physical && VirtualRangesOverlap(*physical,span,owner->storage_physical,owner->storage_size)) ||
     std::ranges::any_of(owner->aliases,[&](const DirectCpuAlias& alias) { return VirtualRangesOverlap(start,span,alias.address,alias.size); })) { hit=owner; break; }
 }
 if(!first) return DirectCpuStatus::Ready;
 Graphics::PerfStats::Add(static_cast<Graphics::PerfStats::Counter>(static_cast<uint32_t>(Graphics::PerfStats::Counter::DirectSoleAccessFirst)+static_cast<uint32_t>((hit ? hit : first)->access)),1);
 if(hit) return GpuCodeRefuse("sole.live_access","count,access,held_address,held_size",{g_direct_cpu_accesses.size(),uint64_t(hit->access),hit->storage_address,hit->storage_size});
 Graphics::PerfStats::Add(Graphics::PerfStats::Counter::DirectSoleLiveDisjoint,1);
 return DirectCpuStatus::Ready;
}
DirectCpuStatus ReadGpuCodeVmGenerationDirect(uint64_t& out,uint64_t* waited_ns) {
 // shortcut: a fixed 64 us budget, about twice the measured mean wait of a blocked shared reader (27 us); revisit if that wait grows.
 constexpr auto budget=std::chrono::microseconds(64);
 std::optional<std::chrono::steady_clock::time_point> start;
 int backoff=16;
 for(;;) {
  // Each try in its own record, so that a refusal names the last one.
  GpuCodeRefusal attempt{};
  DirectCpuStatus status;
  {
   GpuCodeRefusalScope scope(attempt);
   status=TryGpuCodeVmGenerationGuard(out);
  }
  // Ready, or a pending VM transaction (RetryMutation), which may last: no wait. RetryAuthority: a lock held meanwhile.
  if(status!=DirectCpuStatus::RetryAuthority && !start) return status;
  const auto now=std::chrono::steady_clock::now();
  if(start && waited_ns) *waited_ns=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now-*start).count());
  if(status!=DirectCpuStatus::RetryAuthority) return status;
  if(!start) start=now;
  else if(now-*start>=budget) return GpuCodeRefuse(attempt.site ? attempt.site : "generation.budget","none",{},nullptr,nullptr,status);
  // CPU backoff, not a scheduler yield: under load one yield may cost a quantum, past the budget. yield is nearly a no-op
  // on this core; isb waits for the pipeline, and the count doubles each round.
  for(int spin=0;spin<backoff;++spin) {
#if defined(__aarch64__)
   asm volatile("isb" ::: "memory");
#elif defined(__x86_64__)
   __builtin_ia32_pause();
#endif
  }
  backoff=std::min(backoff*2,1024);
 }
}
DirectCpuStatus CaptureDirectGpuCode(const Loader::FexGuest::GpuCodeAuthority& authority,uint64_t address,std::span<uint32_t> destination,uint64_t expected_generation,GpuCodeIdentity& out,GpuCodeScratch& scratch,GpuCodeRoute route,std::span<const std::shared_ptr<const DirectCpuRecord>> retained_writers,bool* stale_selection) {
 if(stale_selection) *stale_selection=false;
 const auto stale=[&](const char* site,const char* fields,std::array<uint64_t,10> values) {
  if(stale_selection) { *stale_selection=true;return DirectCpuStatus::CoherenceUnavailable; }
  return GpuCodeRefuse(site,fields,values,nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
 };
 const uint64_t width=destination.size_bytes();
 const auto invalid=[](const char* site,std::array<uint64_t,10> values,const char* fields="address,width,range,size") { return GpuCodeRefuse(site,fields,values,nullptr,nullptr,DirectCpuStatus::InvalidRange); };
 if(route!=GpuCodeRoute::DirectOnly && route!=GpuCodeRoute::Compute && route!=GpuCodeRoute::RetainedDraw) return GpuCodeRefuse("capture.route");
 if(!retained_writers.empty() && (route!=GpuCodeRoute::Compute || retained_writers.size()>2 ||
    (retained_writers.size()==2 && retained_writers.front()==retained_writers.back())))
  return GpuCodeRefuse("capture.retained_writer_shape");
 if(!authority.Held()) return GpuCodeRefuse("capture.authority_not_held","held",{0});
 if(Common::GuestMemory::base==0) return GpuCodeRefuse("capture.base_absent","base",{0});
 if(!address || address%256 || !width || width%4 || width>DirectCpuReadSpanLimit || !Common::GuestMemory::Valid(address,width)) return invalid("capture.logical_bounds",{address,width},"address,width");
 if(g_vm_pending) return GpuCodeRefuse("capture.vm_pending","none",{},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
 const auto current_generation=g_vm_generation;
 if(auto* record=g_gpu_code_refusal; record && !record->site) { record->selected_generation=expected_generation;record->selected_generation_present=true;record->current_generation=current_generation;record->current_generation_present=true; }
 const bool generation_changed=expected_generation!=current_generation;
 if(generation_changed && route==GpuCodeRoute::DirectOnly) return stale("capture.generation_changed","expected,current",{expected_generation,current_generation});
 const uint64_t page=Graphics::TRACKER_PAGE_SIZE,start=address-address%page,end=address+width,tail=(page-end%page)%page;
 if(tail>UINT64_MAX-end || !Common::GuestMemory::Valid(start,end+tail-start)) return invalid("capture.storage_bounds",{address,width,start,end,tail},"address,width,start,end,tail");
 const uint64_t size=end+tail-start;
 const auto pm4_roots=[&]() -> std::optional<DirectCpuStatus> {
  const auto lease_count=g_direct_pm4_leases.size();
  if(lease_count>GpuCodeTableLimit) return GpuCodeRefuse("capture.pm4_lease_cap","count,limit",{lease_count,GpuCodeTableLimit});
  if(DirectPm4Busy(start,size,false)) return GpuCodeRefuse("capture.pm4_virtual","start,size,busy",{start,size,1});
  return std::nullopt;
 };
 if(const auto refusal=pm4_roots()) return *refusal;
 if(g_direct_cpu_transaction) return GpuCodeRefuse("capture.cpu_transaction","active",{1});
 auto& work=scratch.Data();
 const auto logical_capacity=work.logical.capacity();
 if(logical_capacity<GpuCodeAliasLimit) return GpuCodeRefuse("capture.logical_capacity","capacity,required",{logical_capacity,GpuCodeAliasLimit});
 if(!work.prepared || !work.identity.direct) return GpuCodeRefuse("capture.scratch_unprepared");
 const auto mapping_capacity=work.identity.direct->mappings.capacity();
 if(mapping_capacity<GpuCodeAliasLimit) return GpuCodeRefuse("capture.mapping_capacity","capacity,required",{mapping_capacity,GpuCodeAliasLimit});
 const auto reservation_capacity=work.reservations.capacity();
 if(reservation_capacity<GpuCodeAliasLimit+2) return GpuCodeRefuse("capture.reservation_capacity","capacity,required",{reservation_capacity,GpuCodeAliasLimit+2});
 auto& direct=*work.identity.direct;direct.mappings.clear();direct.allocations.clear();
 bool private_code=false;
 for(auto* candidate:{&work.identity,&work.private_identity}) { candidate->domain=Common::GuestMemory::base;candidate->vm_generation=current_generation;candidate->storage_address=start;candidate->storage_size=size; }
 auto& aliases=work.aliases;aliases.clear();
 std::unique_lock capture_lock(g_direct_cpu_mutex,std::try_to_lock);
 if(!capture_lock.owns_lock()) return GpuCodeRefuse("capture.direct_cpu_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 if(!g_virtual_ranges || !g_physical_memory) return invalid("capture.tables_absent",{address,width,start,size});
 auto& virtual_mutex=g_virtual_ranges->GetGpuCodeMutex();if(!virtual_mutex.TryLock()) return GpuCodeRefuse("capture.virtual_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 const auto release_virtual=[](Common::Mutex* mutex) { mutex->Unlock(); };std::unique_ptr<Common::Mutex,decltype(release_virtual)> virtual_lock(&virtual_mutex,release_virtual);
 auto& physical_mutex=g_physical_memory->GetMutex();if(!physical_mutex.TryLock()) return GpuCodeRefuse("capture.physical_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryAuthority);
 std::unique_ptr<Common::Mutex,decltype(release_virtual)> physical_lock(&physical_mutex,release_virtual);
 const auto range_count=g_virtual_ranges->GpuCodeRangeCount();
 if(range_count>GpuCodeTableLimit) return GpuCodeRefuse("capture.vm_table_cap","count,limit",{range_count,GpuCodeTableLimit});
 const auto mapping_count=g_physical_memory->GetMappings().size();
 if(mapping_count>GpuCodeTableLimit) return GpuCodeRefuse("capture.mapping_table_cap","count,limit",{mapping_count,GpuCodeTableLimit});
 const auto block_count=g_physical_memory->GetPhysicalBlocks().size();
 if(block_count>GpuCodeTableLimit) return GpuCodeRefuse("capture.block_table_cap","count,limit",{block_count,GpuCodeTableLimit});
 DirectCpuStatus validation=DirectCpuStatus::InvalidRange;
 {
  if(!g_direct_cpu_open || !g_virtual_ranges || !g_guest_address_space || !g_physical_memory) return invalid("capture.resources_absent",{address,width,start,size});
  if(!g_guest_address_space->Owns(start,size,true,&validation)) return validation==DirectCpuStatus::InvalidRange ? invalid("capture.storage_owns",{address,width,start,size}) : validation;
  if(const auto pending=DirectCpuPending(start,size,false);pending!=DirectCpuStatus::Ready) return pending;
  auto& logical=work.logical;auto& storage=work.storage;
  if(!g_virtual_ranges->QuerySpan(address,width,&logical,GpuCodeAliasLimit)) return invalid("capture.logical_query",{address,width,start,size});
  if(!g_virtual_ranges->QuerySpan(start,size,&storage,GpuCodeAliasLimit) || storage.empty()) return invalid("capture.storage_query",{address,width,start,size});
  // Certified read-only program code (e.g. shaders embedded in the executable) serves draws as well as compute.
  private_code=storage.front().type==VirtualRangeType::Code;
  if(private_code) {
   for(const auto& range:storage) {
    if(range.type!=VirtualRangeType::Code || (range.protection & ~(PROT_CPU_READ|PROT_GPU_READ))) return GpuCodeRefuse("capture.private_storage_domain");
    if(!(range.protection & PROT_CPU_READ)) return GpuCodeRefuse("capture.private_storage_read","start,size,protection",{range.start,range.size,uint64_t(range.protection)},nullptr,nullptr,DirectCpuStatus::AccessDenied);
   }
   for(const auto& range:logical) {
    if(range.type!=VirtualRangeType::Code || (range.protection & ~(PROT_CPU_READ|PROT_GPU_READ))) return GpuCodeRefuse("capture.private_logical_domain");
    if((range.protection & (PROT_CPU_READ|PROT_GPU_READ))!=(PROT_CPU_READ|PROT_GPU_READ)) return GpuCodeRefuse("capture.private_logical_read","start,size,protection",{range.start,range.size,uint64_t(range.protection)},nullptr,nullptr,DirectCpuStatus::AccessDenied);
   }
   aliases.push_back({start,size});
   if(!authority.Allows(aliases)) return DirectCpuStatus::UnsupportedDomain;
  } else {
  for(const auto& range:logical) {
   if(range.type!=VirtualRangeType::Direct) return GpuCodeRefuse("capture.logical_type","start,size,type,protection,offset",{range.start,range.size,uint64_t(range.type),uint64_t(range.protection),range.offset});
   if(range.protection & PROT_CPU_EXEC) return GpuCodeRefuse("capture.logical_exec","start,size,type,protection,offset",{range.start,range.size,uint64_t(range.type),uint64_t(range.protection),range.offset});
   if(!(range.protection & PROT_GPU_READ)) return DirectCpuStatus::AccessDenied;
  }
  const auto physical=storage.front().offset;
  if(DirectPm4Busy(physical,size,true)) return GpuCodeRefuse("capture.pm4_physical","physical,size,busy",{physical,size,1});
  if(size>UINT64_MAX-physical) return invalid("capture.physical_bounds",{address,width,physical,size});
  for(const auto& range:storage) {
   if(range.type!=VirtualRangeType::Direct) return GpuCodeRefuse("capture.storage_type","start,size,type,protection,offset,storage,physical,storage_size",{range.start,range.size,uint64_t(range.type),uint64_t(range.protection),range.offset,start,physical,size});
   if(range.protection & PROT_CPU_EXEC) return GpuCodeRefuse("capture.storage_exec","start,size,type,protection,offset,storage,physical,storage_size",{range.start,range.size,uint64_t(range.type),uint64_t(range.protection),range.offset,start,physical,size});
   if(range.offset!=physical+range.start-start) return GpuCodeRefuse("capture.storage_offset","start,size,type,protection,offset,storage,physical,storage_size",{range.start,range.size,uint64_t(range.type),uint64_t(range.protection),range.offset,start,physical,size});
  }
  if(const auto pending=DirectCpuPending(physical,size,true);pending!=DirectCpuStatus::Ready) return pending;
  if(!g_guest_address_space->BackingMatches(start,size,physical,true,&validation)) return validation==DirectCpuStatus::InvalidRange ? invalid("capture.storage_backing",{address,width,physical,size}) : validation;
  auto& blocks=work.blocks;
  if(!g_physical_memory->GetAllocatedSpan(physical,size,&blocks,GpuCodeAliasLimit)) return invalid("capture.allocation_span",{address,width,physical,size});
  for(const auto& block:blocks) {
   if(block.kind!=PhysicalMemory::AllocationKind::Direct) return GpuCodeRefuse("capture.allocation_kind","start,size,kind",{block.start_addr,block.size,uint64_t(block.kind)});
   direct.allocations.emplace_back(block.start_addr,block.size);
  }
  uint64_t covered=0;
  auto& mappings=work.mappings;mappings.clear();
  for(const auto& [view_address,mapping]:g_physical_memory->GetMappings()) {
   if(!VirtualRangesOverlap(physical,size,mapping.start_addr,mapping.size)) continue;
   const auto begin=std::max(physical,mapping.start_addr),stop=std::min(physical+size,mapping.start_addr+mapping.size);
   // Protections live in VirtualRanges, so one view may yield several protection fragments.
   const auto fragment_address=view_address+(begin-mapping.start_addr);
   bool limit_reached=false;
   if(g_virtual_ranges->QueryFragments(fragment_address,stop-begin,&work.views,GpuCodeAliasLimit,&limit_reached)!=stop-begin) {
    if(limit_reached) return GpuCodeRefuse("capture.alias_cap","count,limit,physical,size",{GpuCodeAliasLimit,GpuCodeAliasLimit,physical,size});
    return GpuCodeRefuse("capture.alias_view","address,size,physical",{fragment_address,stop-begin,begin},nullptr,nullptr,DirectCpuStatus::RetryMutation);
   }
   for(const auto& fragment:work.views) {
    if(mappings.size()==GpuCodeAliasLimit) return GpuCodeRefuse("capture.alias_cap","count,limit,physical,size",{GpuCodeAliasLimit,GpuCodeAliasLimit,physical,size});
    if(fragment.type!=VirtualRangeType::Direct) return GpuCodeRefuse("capture.alias_view","address,size,physical",{fragment.start,fragment.size,begin});
    mappings.push_back(fragment);
   }
  }
  std::sort(mappings.begin(),mappings.end(),[](const auto& left,const auto& right) { return left.start<right.start; });
  uint64_t alias_index=0;
  for(const auto& alias:mappings) {
   if(alias.start%page) return GpuCodeRefuse("capture.alias_address_alignment","address,size,page,index",{alias.start,alias.size,page,alias_index});
   if(alias.size%page) return GpuCodeRefuse("capture.alias_size_alignment","address,size,page,index",{alias.start,alias.size,page,alias_index});
   if(const auto pending=DirectCpuPending(alias.start,alias.size,false);pending!=DirectCpuStatus::Ready) return pending;
   auto& views=work.views;
   const char* refused=nullptr; uint64_t evaluated=0; bool valid=false,owns=false,backing=false,queried=false;
   if(alias.protection & PROT_CPU_EXEC) refused="capture.alias_exec";
   else if(evaluated|=1; !(valid=Common::GuestMemory::Valid(alias.start,alias.size))) refused="capture.alias_bounds";
   else if(evaluated|=2; !(owns=g_guest_address_space->Owns(alias.start,alias.size,true,&validation))) refused="capture.alias_owns";
   else if(evaluated|=4; !(backing=g_guest_address_space->BackingMatches(alias.start,alias.size,alias.offset,true,&validation))) refused="capture.alias_backing";
   else if(evaluated|=8; !(queried=g_virtual_ranges->QuerySpan(alias.start,alias.size,&views,GpuCodeAliasLimit))) refused="capture.alias_query";
   if(refused) {
    const auto status=validation==DirectCpuStatus::RetryAuthority ? validation : DirectCpuStatus::UnsupportedDomain;
    if(status==DirectCpuStatus::UnsupportedDomain) GpuCodeRefuse(refused,"address,size,physical,protection,validation,evaluated_bits,result_bits,index",{alias.start,alias.size,alias.offset,uint64_t(alias.protection),uint64_t(validation),evaluated,uint64_t(valid)|(uint64_t(owns)<<1)|(uint64_t(backing)<<2)|(uint64_t(queried)<<3),alias_index});
    return status;
   }
   for(const auto& view:views) {
    const char* site=nullptr;
    if(view.type!=VirtualRangeType::Direct) site="capture.view_type";
    else if(view.protection!=alias.protection) site="capture.view_protection";
    else if(view.protection & PROT_CPU_EXEC) site="capture.view_exec";
    else if(view.offset!=alias.offset+view.start-alias.start) site="capture.view_offset";
    if(site) return GpuCodeRefuse(site,"start,size,type,protection,offset,alias_address,alias_size,alias_physical,alias_protection,index",{view.start,view.size,uint64_t(view.type),uint64_t(view.protection),view.offset,alias.start,alias.size,alias.offset,uint64_t(alias.protection),alias_index});
   }
   aliases.push_back({alias.start,alias.size});direct.mappings.push_back({alias.start,alias.size,alias.offset,alias.protection});
   if(alias.start==start+(alias.offset-physical)) {
    if(alias.size>size-covered) return invalid("capture.alias_span",{address,width,alias.start,alias.size});
    covered+=alias.size;
   }
   ++alias_index;
  }
  if(covered!=size) return GpuCodeRefuse("capture.coverage","covered,size",{covered,size});
  if(!authority.Allows(aliases)) return DirectCpuStatus::UnsupportedDomain;
  const auto backing=g_guest_address_space->RetainBacking();
  if(!backing) return invalid("capture.backing_absent",{address,width,physical,size});
  if(direct.backing && direct.backing!=backing) return GpuCodeRefuse("capture.scratch_owner_changed","none",{},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
  direct.backing=backing;
  direct.physical=physical+address-start;direct.storage_physical=physical;
  }
 }
 auto& identity=private_code ? work.private_identity : work.identity;
 const auto physical=private_code ? std::optional<uint64_t>{} : std::optional<uint64_t>{direct.storage_physical};
 if(generation_changed) {
  // A guard can only survive if the complete history proves every captured view is disjoint.
  const auto conflict=g_virtual_ranges->GpuCodeVmConflict(expected_generation,current_generation,start,size,aliases);
  if(conflict) return stale("capture.generation_changed","expected,current,change_generation,change_start,change_size,may_change_direct,storage,storage_size,guard_only",{expected_generation,current_generation,conflict->generation,conflict->start,conflict->size,conflict->may_change_direct,start,size,conflict->guard_only});
 }
 // The exclusive reservation covers code storage in both acquisition orders.
 DirectCpuMutation reservation(true,std::move(capture_lock));
 if(!reservation.BeginGpuCode(start,size,physical,aliases,work.reservations,retained_writers)) {
  return GpuCodeRefuse("capture.reservation",private_code ? "start,size" : "start,size,physical",{start,size,physical.value_or(0)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
 }
 if(g_gpu_resources) {
  const auto clean=g_gpu_resources->TryGpuCodeClean(aliases);
  if(clean!=DirectCpuStatus::Ready) return clean;
 }
 const char* revalidation=nullptr;
 const auto revalidated_generation=g_vm_generation;
 if(identity.domain!=Common::GuestMemory::base) revalidation="capture.revalidate_domain";
 else if(g_vm_pending) revalidation="capture.revalidate_pending";
 else if(current_generation!=revalidated_generation) return stale("capture.revalidate_generation","capture_generation,current_generation,selected_domain,start,size,physical,validation",{current_generation,revalidated_generation,identity.domain,start,size,physical.value_or(0),uint64_t(validation)});
 else if(!private_code && !g_guest_address_space->BackingMatches(start,size,direct.storage_physical,true,&validation)) revalidation="capture.revalidate_backing";
 else if(!private_code && direct.backing!=g_guest_address_space->RetainBacking()) revalidation="capture.revalidate_owner";
 if(revalidation) return validation==DirectCpuStatus::RetryAuthority ? validation : GpuCodeRefuse(revalidation,"capture_generation,current_generation,selected_domain,start,size,physical,validation",{current_generation,revalidated_generation,identity.domain,start,size,physical.value_or(0),uint64_t(validation)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
 const auto copied=private_code ? g_guest_address_space->CopyGpuCodePrivate(address,destination,start,size,identity.domain) : g_guest_address_space->CopyGpuCodeBacking(direct.physical,destination,direct.backing);
 if(copied!=DirectCpuStatus::Ready) return copied==DirectCpuStatus::InvalidRange ? invalid(private_code ? "capture.private_copy" : "capture.backing_copy",{address,width,start,size}) : copied;
 out.Swap(identity);work.prepared=false;return DirectCpuStatus::Ready;
}
#endif

uint64_t DirectCpuLease::GuestAddress() const noexcept { EXIT_IF(!m_record); return m_record->address; }
uint64_t DirectCpuLease::StorageAddress() const noexcept { EXIT_IF(!m_record); return m_record->storage_address; }
uint64_t DirectCpuLease::StorageSize() const noexcept { EXIT_IF(!m_record); return m_record->storage_size; }
DirectCpuAccess DirectCpuLease::Access() const noexcept { EXIT_IF(!m_record); return m_record->access; }
uint64_t DirectCpuLease::Width() const noexcept { EXIT_IF(!m_record); return m_record->width; }
std::span<const DirectCpuAlias> DirectCpuLease::Aliases() const noexcept { EXIT_IF(!m_record); return m_record->aliases; }
std::span<const DirectCpuAlias> DirectCpuLease::ExactReadAliases() const noexcept { EXIT_IF(!m_record); return m_record->exact_read_aliases; }
bool DirectCpuLease::SharesPm4Page() const noexcept { EXIT_IF(!m_record); return m_record->shares_pm4_page; }
uint64_t DirectCpuLease::Load64() const noexcept {
 EXIT_IF(!m_record || !m_prepared || m_record->access!=DirectCpuAccess::Read64);
 return std::atomic_ref<uint64_t>(*static_cast<uint64_t*>(m_record->canonical)).load(std::memory_order_acquire);
}
uint32_t DirectCpuLease::Load32() const noexcept {
 EXIT_IF(!m_record || !m_prepared || m_record->access!=DirectCpuAccess::Read32);
 return std::atomic_ref<uint32_t>(*static_cast<uint32_t*>(m_record->canonical)).load(std::memory_order_acquire);
}
void DirectCpuLease::Store64(uint64_t value) const noexcept {
 EXIT_IF(!m_record || m_pm4_write || !m_prepared || m_record->access!=DirectCpuAccess::Write64);
 std::atomic_ref<uint64_t>(*static_cast<uint64_t*>(m_record->canonical)).store(value,std::memory_order_release);
}
void DirectCpuLease::Store32(uint32_t value) const noexcept {
 EXIT_IF(!m_record || m_pm4_write || !m_prepared || m_record->access!=DirectCpuAccess::Write32);
 std::atomic_ref<uint32_t>(*static_cast<uint32_t*>(m_record->canonical)).store(value,std::memory_order_release);
}
DirectCpuStatus DirectCpuLease::CopyReadSpan(std::span<uint32_t> destination) const noexcept {
 if(!m_record || !m_prepared || (m_record->access!=DirectCpuAccess::ReadSpan && m_record->access!=DirectCpuAccess::SrtReadSpan && m_record->access!=DirectCpuAccess::Pm4ReadSpan) || destination.size_bytes()!=m_record->width) return DirectCpuStatus::InvalidRange;
 if(!g_guest_address_space) return DirectCpuStatus::CoherenceUnavailable;
 if(m_record->access==DirectCpuAccess::Pm4ReadSpan) return CopyPm4ReadPrefix(destination);
 if(!g_guest_address_space->CopyReadOnlyBacking(m_record->physical,destination,m_record->aliases)) return DirectCpuStatus::CoherenceUnavailable;
 return DirectCpuStatus::Ready;
}
DirectCpuStatus DirectCpuLease::CopyPm4ReadPrefix(std::span<uint32_t> destination) const noexcept {
 if(!m_record || !m_prepared || m_record->access!=DirectCpuAccess::Pm4ReadSpan || destination.empty() || destination.size_bytes()>m_record->width) return DirectCpuStatus::InvalidRange;
 if(!g_guest_address_space || !g_guest_address_space->TryReadBacking(m_record->address,destination.data(),destination.size_bytes())) return DirectCpuStatus::CoherenceUnavailable;
 return DirectCpuStatus::Ready;
}
DirectCpuStatus DirectCpuLease::CopyGpuWriteBacking(std::span<uint8_t> destination) const noexcept {
 if(!m_record || !m_prepared || (m_record->access!=DirectCpuAccess::GpuWriteSpan && m_record->access!=DirectCpuAccess::GpuDrawWriteSpan) || destination.size()!=m_record->width) return DirectCpuStatus::InvalidRange;
 if(!g_guest_address_space || !g_guest_address_space->TryReadBacking(m_record->address,destination.data(),destination.size())) return DirectCpuStatus::CoherenceUnavailable;
 return DirectCpuStatus::Ready;
}
DirectCpuStatus DirectCpuLease::PublishGpuWriteSpan(std::span<const uint8_t> source) const noexcept {
 if(!m_record || !m_prepared || !m_gpu_write_completed || (m_record->access!=DirectCpuAccess::GpuWriteSpan && m_record->access!=DirectCpuAccess::GpuDrawWriteSpan) || source.size()!=m_record->width) return DirectCpuStatus::InvalidRange;
 if(!g_guest_address_space || !g_guest_address_space->TryWriteBacking(m_record->address,source.data(),source.size())) return DirectCpuStatus::CoherenceUnavailable;
 std::atomic_thread_fence(std::memory_order_release);
 if(m_record->backing && Graphics::PerfStats::t_profile_guest_dispatch_scope && Graphics::PerfStats::GuestComputeFlowEnabled())
  Graphics::PerfStats::GuestComputeFlow('W',m_record->physical,m_record->width,0);
 return DirectCpuStatus::Ready;
}
DirectCpuStatus AcquireDirectGpuWriteSpan(uint64_t address,uint64_t size,DirectCpuLease& out) {
 out=DirectCpuLease{};
 if(address==0 || (address & 3u)!=0 || size==0 || (size & 3u)!=0 || !Common::GuestMemory::Valid(address,size)) return DirectCpuStatus::InvalidRange;
 if(size>DirectGpuWriteSpanLimit) return DirectCpuStatus::UnsupportedDomain;
 return DirectCpuLease::Acquire(address,size,DirectCpuAccess::GpuWriteSpan,out);
}
DirectCpuStatus AcquireDirectGpuCmaskSpan(uint64_t address,uint64_t size,const DirectCpuLease& dcc,DirectCpuLease& out) {
 if(&dcc==&out) return DirectCpuStatus::InvalidRange;
 out={};
 constexpr uint64_t block_size=0x1000;
 if(!size || (address|size)%block_size || !Common::GuestMemory::Valid(address,size) || !dcc.m_record || !dcc.m_prepared) return DirectCpuStatus::InvalidRange;
 if(size>DirectGpuWriteSpanLimit) return DirectCpuStatus::UnsupportedDomain;
 const auto& keys=*dcc.m_record;
 const auto page=Graphics::TRACKER_PAGE_SIZE;
 const bool shares_boundary=(address+size==keys.address && keys.address%page) ||
                            (keys.address+keys.width==address && address%page);
 return DirectCpuLease::Acquire(address,size,DirectCpuAccess::GpuWriteSpan,out,nullptr,nullptr,shares_boundary ? &dcc : nullptr);
}
DirectCpuStatus AcquireDirectGpuDrawWriteSpan(uint64_t address,uint64_t size,DirectCpuLease& out,bool color_image) {
 out=DirectCpuLease{};
 if(address==0 || (address & 3u)!=0 || size==0 || (size & 3u)!=0 || !Common::GuestMemory::Valid(address,size)) return DirectCpuStatus::InvalidRange;
 if(size>(color_image ? DirectGpuResourceSpanLimit : DirectGpuDrawSpanLimit)) return DirectCpuStatus::UnsupportedDomain;
 return DirectCpuLease::Acquire(address,size,DirectCpuAccess::GpuDrawWriteSpan,out);
}
DirectCpuStatus QueryDirectGpuDrawLeaseRead(const DirectCpuLease& lease) {
 const auto record=lease.m_record;
 const auto refuse=[&](const char* site,DirectCpuStatus status) { return GpuCodeRefuse(site,"address,width",{record ? record->address : 0,record ? record->width : 0},nullptr,nullptr,status); };
 if(!record || record->access!=DirectCpuAccess::GpuDrawWriteSpan) return refuse("draw.depth_sampled.lease",DirectCpuStatus::InvalidRange);
 std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);if(!operation.owns_lock()) { NoteCpGRefusal(CpGSite::Other); return DirectCpuStatus::RetryMutation; }
 std::unique_lock lock(g_direct_cpu_mutex,std::try_to_lock);if(!lock.owns_lock()) return DirectCpuStatus::RetryAuthority;
 if(!g_direct_cpu_open || !g_virtual_ranges || !g_guest_address_space) return refuse("draw.depth_sampled.managers",DirectCpuStatus::UnsupportedDomain);
 auto& vm=g_virtual_ranges->GetGpuCodeMutex();if(!vm.TryLock()) return DirectCpuStatus::RetryAuthority;
 const auto unlock=[](Common::Mutex* mutex) { mutex->Unlock(); };std::unique_ptr<Common::Mutex,decltype(unlock)> virtual_lock(&vm,unlock);
 if(record->backing!=g_guest_address_space->RetainBacking()) return refuse("draw.depth_sampled.backing",DirectCpuStatus::CoherenceUnavailable);
 DirectCpuStatus validation=DirectCpuStatus::InvalidRange;
 if(!g_guest_address_space->BackingMatches(record->storage_address,record->storage_size,record->storage_physical,true,&validation)) return refuse("draw.depth_sampled.storage",validation);
 std::vector<VirtualRanges::Range> logical;
 if(!g_virtual_ranges->QuerySpan(record->address,record->width,&logical,GpuCodeAliasLimit)) return refuse("draw.depth_sampled.logical",validation);
 for(const auto& range:logical) if(range.type!=VirtualRangeType::Direct || (range.protection & PROT_CPU_EXEC)!=0 || (range.protection & PROT_GPU_READ)==0) return refuse("draw.depth_sampled.gpu_read",DirectCpuStatus::AccessDenied);
 return DirectCpuStatus::Ready;
}
DirectCpuStatus CaptureDirectGpuDrawAttachments(std::span<const DirectGpuDrawAttachment> attachments) {
 return DirectCpuLease::TransferGpuDrawAttachments(attachments,false);
}
DirectCpuStatus CommitDirectGpuDrawAttachments(std::span<const DirectGpuDrawAttachment> attachments) {
 return DirectCpuLease::TransferGpuDrawAttachments(attachments,true);
}
DirectCpuStatus DirectCpuLease::TransferGpuDrawAttachments(std::span<const DirectGpuDrawAttachment> attachments,bool commit) {
#if defined(KYTY_FEX_GUEST)
 using Status=DirectCpuStatus;
 const auto refuse=[](const char* site,Status status) { return GpuCodeRefuse(site,"none",{},nullptr,nullptr,status); };
 constexpr size_t max_attachments=3;
 if(attachments.empty() || attachments.size()>max_attachments) return Status::InvalidRange;
 if(Common::GuestMemory::base!=Common::GuestMemory::Bias || !g_gpu_resources || !Graphics::GuestGpu::IsGpuThread() || Graphics::CommandScheduler::InDeferredOperation()) return Status::UnsupportedDomain;
 if(!g_gpu_resources->GetCommandScheduler().NoPrivateCallbacksGuest()) return refuse("draw_attachment.callbacks",Status::RetryAuthority);

 std::array<const DirectCpuRecord*,max_attachments> records{};
 std::array<DirectCpuAlias,max_attachments*2> host_buffers{};
 size_t host_count=0;
 uint64_t total=0;
 for(size_t i=0;i<attachments.size();++i) {
  const auto& attachment=attachments[i];
  const auto* lease=attachment.lease;
  if(!lease || !lease->m_record || !lease->m_prepared || lease->m_record->access!=DirectCpuAccess::GpuDrawWriteSpan) return Status::InvalidRange;
  const auto& record=*lease->m_record;
  if(!record.width || record.width>DirectGpuResourceSpanLimit-total || attachment.before.size()!=record.width) return Status::InvalidRange;
  if(!attachment.after.empty() && (!commit || attachment.after.size()!=record.width || !lease->m_gpu_write_completed)) return Status::InvalidRange;
  if(attachment.completion_word_last && (attachment.after.size()<sizeof(uint32_t) || reinterpret_cast<uintptr_t>(record.canonical)%std::atomic_ref<uint32_t>::required_alignment)) return Status::InvalidRange;
  if(record.aliases.empty() || record.aliases.size()>GpuCodeAliasLimit) return Status::UnsupportedDomain;
  for(size_t j=0;j<i;++j) if(VirtualRangesOverlap(record.storage_physical,record.storage_size,records[j]->storage_physical,records[j]->storage_size)) return Status::InvalidRange;
  for(const auto bytes:std::array<std::span<const uint8_t>,2>{attachment.before,attachment.after}) {
   if(bytes.empty()) continue;
   const auto start=reinterpret_cast<uint64_t>(bytes.data());
   if(!start || bytes.size()>UINT64_MAX-start || VirtualRangesOverlap(start,bytes.size(),Common::GuestMemory::base,Common::GuestMemory::Domain)) return Status::InvalidRange;
   for(size_t j=0;j<host_count;++j) if(VirtualRangesOverlap(start,bytes.size(),host_buffers[j].address,host_buffers[j].size)) return Status::InvalidRange;
   host_buffers[host_count++]={start,bytes.size()};
  }
  records[i]=&record;
  total+=record.width;
 }

 auto status=Status::Ready;
 auto deadline=std::chrono::steady_clock::time_point::min();
 const std::function<const char*()> transfer=[&]() -> const char* {
  if(commit) for(size_t i=0;i<attachments.size();++i) {
   if(std::memcmp(records[i]->canonical,attachments[i].before.data(),records[i]->width)!=0) {
    status=GpuCodeRefuse("draw_attachment.changed","plane,address,size",{i,records[i]->address,records[i]->width},nullptr,nullptr,Status::CoherenceUnavailable);
    return nullptr;
   }
  }
  if(std::chrono::steady_clock::now()>=deadline) { status=refuse("draw_attachment.compare_deadline",Status::RetryAuthority);return nullptr; }
  // All validation precedes the first copy. Keep Z, S8 and HTile in caller order.
  for(size_t i=0;i<attachments.size();++i) {
   const auto& attachment=attachments[i];
   auto* const dst=static_cast<uint8_t*>(records[i]->canonical);
   if(!commit) std::memcpy(attachment.before.data(),dst,records[i]->width);
   else if(attachment.completion_word_last) {
    uint32_t completion;
    std::memcpy(&completion,attachment.after.data(),sizeof(completion));
    std::memcpy(dst+sizeof(completion),attachment.after.data()+sizeof(completion),attachment.after.size()-sizeof(completion));
    std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(dst)).store(completion,std::memory_order_release);
   } else if(!attachment.after.empty()) std::memcpy(dst,attachment.after.data(),records[i]->width);
  }
  if(commit) std::atomic_thread_fence(std::memory_order_release);
  return nullptr;
 };
 Loader::FexGuest::GpuCodeAuthority authority;
 // E/R/G parks guest writers and rejects all inventoried worker destinations via Allows.
 // Follow with operation -> CPU -> address-space try locks. The held leases already exclude
 // overlapping VM changes and all other Direct leases; the last lock excludes TryWriteBacking.
 deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(10);
 status=authority.TryAcquire(deadline);
 if(status!=Status::Ready) return status;
 std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
 if(!operation.owns_lock() || g_vm_pending) { if(!operation.owns_lock()) NoteCpGRefusal(CpGSite::Other); return refuse("draw_attachment.vm_operation",Status::RetryMutation); }
 std::unique_lock cpu(g_direct_cpu_mutex,std::try_to_lock);
 if(!cpu.owns_lock()) return refuse("draw_attachment.direct_cpu",Status::RetryAuthority);
 if(!g_direct_cpu_open || !g_guest_address_space || !g_virtual_ranges || !g_physical_memory || g_direct_cpu_transaction) return Status::CoherenceUnavailable;
 if(g_direct_cpu_pending.size()>GpuCodeTableLimit || g_direct_pm4_leases.size()>GpuCodeTableLimit) return Status::UnsupportedDomain;
 const auto base=g_guest_address_space->GetBackingBase(),size=g_guest_address_space->GetBackingSize();
 if(!base || !size || size>UINT64_MAX-base) return Status::CoherenceUnavailable;
 for(size_t i=0;i<host_count;++i) if(VirtualRangesOverlap(host_buffers[i].address,host_buffers[i].size,base,size)) return Status::InvalidRange;
 const auto backing=g_guest_address_space->RetainBacking();
 for(size_t i=0;i<attachments.size();++i) {
  const auto& record=*records[i];
  if(record.backing!=backing || record.physical>size || record.width>size-record.physical || record.canonical!=reinterpret_cast<void*>(base+record.physical)) return Status::CoherenceUnavailable;
  if(const auto pending=DirectCpuPending(record.storage_physical,record.storage_size,true);pending!=Status::Ready) return pending;
  if(DirectPm4Busy(record.storage_physical,record.storage_size,true)) return Status::CoherenceUnavailable;
  for(const auto& alias:record.aliases) if(const auto pending=DirectCpuPending(alias.address,alias.size,false);pending!=Status::Ready) return pending;
  if(!authority.Allows(record.aliases)) return Status::UnsupportedDomain;
  auto validation=Status::CoherenceUnavailable;
  if(!g_guest_address_space->BackingMatches(record.storage_address,record.storage_size,record.storage_physical,true,&validation)) return refuse("draw_attachment.backing_match",validation);
 }
 if(std::chrono::steady_clock::now()>=deadline) return refuse("draw_attachment.qualify_deadline",Status::RetryAuthority);
 // The address-space exclusive lock covers even writers that do not hold DirectCpuLease.
 if(g_guest_address_space->AgcSetFlipPublication(transfer)) return refuse("draw_attachment.address_space",Status::RetryAuthority);
 return status;
#else
 (void)attachments;
 (void)commit;
 return DirectCpuStatus::UnsupportedDomain;
#endif
}
static_assert(std::atomic_ref<uint64_t>::is_always_lock_free && std::atomic_ref<uint64_t>::required_alignment<=alignof(uint64_t));
static_assert(std::atomic_ref<uint32_t>::is_always_lock_free && std::atomic_ref<uint32_t>::required_alignment<=alignof(uint32_t));

DirectCpuStatus AcquireDirectCpu(uint64_t address,DirectCpuAccess access,DirectCpuLease& out,const std::shared_ptr<const DirectPm4ReadLease>* context,bool cp_retry) {
 out=DirectCpuLease{};
 if(access!=DirectCpuAccess::Read64 && access!=DirectCpuAccess::Write64 && access!=DirectCpuAccess::Write32 && access!=DirectCpuAccess::Read32) return DirectCpuStatus::UnsupportedDomain;
 const uint64_t width=(access==DirectCpuAccess::Write32 || access==DirectCpuAccess::Read32) ? sizeof(uint32_t) : sizeof(uint64_t);
 if(address==0 || address%width!=0 || !Common::GuestMemory::Valid(address,width)) return DirectCpuStatus::InvalidRange;
 return DirectCpuLease::Acquire(address,width,access,out,context,nullptr,nullptr,nullptr,cp_retry);
}
DirectCpuStatus AcquireDirectCpuReadSpan(uint64_t address,uint64_t size,DirectCpuLease& out) {
 out=DirectCpuLease{};
 if(address==0 || address%256!=0 || size==0 || size%sizeof(uint32_t)!=0 || !Common::GuestMemory::Valid(address,size)) return DirectCpuStatus::InvalidRange;
 if(size>DirectCpuReadSpanLimit) return DirectCpuStatus::UnsupportedDomain;
 return DirectCpuLease::Acquire(address,size,DirectCpuAccess::ReadSpan,out);
}
DirectCpuStatus CopyPrivateComputeCode(uint64_t address,std::span<uint32_t> destination) {
 const uint64_t width=destination.size_bytes();
 if(address==0 || address%256!=0 || width==0 || width%sizeof(uint32_t)!=0 || !Common::GuestMemory::Valid(address,width)) return DirectCpuStatus::InvalidRange;
 if(width>DirectCpuReadSpanLimit) return DirectCpuStatus::UnsupportedDomain;
 std::vector<VirtualRanges::Range> ranges;
 if(!g_virtual_ranges || !g_virtual_ranges->QuerySpan(address,width,&ranges)) return DirectCpuStatus::InvalidRange;
 if(std::any_of(ranges.begin(),ranges.end(),[](const auto& range) { return range.type!=VirtualRangeType::Code; })) return DirectCpuStatus::UnsupportedDomain;
 // CP must serve an HLE holder of G before trying again; never wait on its authority here.
 std::unique_lock<OperationMutex> operation(g_memory_operation_mutex,std::try_to_lock);
 if(!operation.owns_lock()) { NoteCpGRefusal(CpGSite::Other); return DirectCpuStatus::RetryMutation; }
 const uint64_t page=Graphics::TRACKER_PAGE_SIZE,start=address-address%page,end=address+width,tail=(page-end%page)%page;
 if(tail>UINT64_MAX-end || !Common::GuestMemory::Valid(start,end+tail-start)) return DirectCpuStatus::InvalidRange;
 const uint64_t size=end+tail-start;
 {
  std::lock_guard lock(g_direct_cpu_mutex);
  if(!g_direct_cpu_open) return DirectCpuStatus::InvalidRange;
  if(const auto pending=DirectCpuPending(start,size,false);pending!=DirectCpuStatus::Ready) return pending;
 }
 ranges.clear();
 if(!g_guest_address_space || !g_guest_address_space->Owns(start,size) || !g_virtual_ranges->QuerySpan(start,size,&ranges)) return DirectCpuStatus::InvalidRange;
 for(const auto& range:ranges) {
  if(range.type!=VirtualRangeType::Code || (range.protection & ~(PROT_CPU_READ | PROT_GPU_READ))!=0) return DirectCpuStatus::UnsupportedDomain;
  if((range.protection & PROT_CPU_READ)==0) return DirectCpuStatus::AccessDenied;
 }
 if(g_gpu_resources) {
  const auto status=g_gpu_resources->PreparePrivateCodeCpuRead(start,size);
  if(status!=DirectCpuStatus::Ready) return status;
 }
 return g_guest_address_space->CopyReadOnlyPrivateCode(address,destination,start,size) ? DirectCpuStatus::Ready : DirectCpuStatus::CoherenceUnavailable;
}
DirectCpuStatus CopyPrivatePm4Table(uint64_t address,std::span<uint32_t> destination) {
 const uint64_t width=destination.size_bytes();
 if(address==0 || (address & 3u)!=0 || width==0 || (destination.size() & 1u)!=0 || !Common::GuestMemory::Valid(address,width)) return DirectCpuStatus::InvalidRange;
 if(width>uint64_t(0x3fffu)*2u*sizeof(uint32_t)) return DirectCpuStatus::UnsupportedDomain;
 std::unique_lock<OperationMutex> operation(g_memory_operation_mutex,std::try_to_lock);
 if(!operation.owns_lock()) { NoteCpGRefusal(CpGSite::Other); return DirectCpuStatus::RetryMutation; }
 const uint64_t page=Graphics::TRACKER_PAGE_SIZE,start=address-address%page,end=address+width,tail=(page-end%page)%page;
 if(tail>UINT64_MAX-end || !Common::GuestMemory::Valid(start,end+tail-start)) return DirectCpuStatus::InvalidRange;
 const uint64_t size=end+tail-start;
 {
  std::lock_guard lock(g_direct_cpu_mutex);
  if(!g_direct_cpu_open) return DirectCpuStatus::InvalidRange;
  if(const auto pending=DirectCpuPending(start,size,false);pending!=DirectCpuStatus::Ready) return pending;
 }
 std::vector<VirtualRanges::Range> ranges;
 if(!g_guest_address_space || !g_virtual_ranges || !g_guest_address_space->Owns(start,size) || !g_virtual_ranges->QuerySpan(start,size,&ranges)) return DirectCpuStatus::InvalidRange;
 for(const auto& range:ranges) {
  if(range.type!=VirtualRangeType::Code || (range.protection & ~(PROT_CPU_READ | PROT_CPU_WRITE | PROT_GPU_READ))!=0) return DirectCpuStatus::UnsupportedDomain;
  if((range.protection & (PROT_CPU_READ | PROT_CPU_WRITE))==0) return DirectCpuStatus::AccessDenied;
 }
 if(g_gpu_resources) {
  const auto status=g_gpu_resources->PreparePrivateCodeCpuRead(start,size);
  if(status!=DirectCpuStatus::Ready) return status;
 }
 return g_guest_address_space->CopyPublishedPrivatePm4Table(address,destination,start,size) ? DirectCpuStatus::Ready : DirectCpuStatus::CoherenceUnavailable;
}
bool DirectSurvivingAlias(uint64_t address,uint64_t size,uint64_t unmap_start,uint64_t unmap_size,uint64_t& alias,bool& writable) {
 std::vector<VirtualRanges::Range> logical;
 if(!g_virtual_ranges || !g_physical_memory || !g_virtual_ranges->QuerySpan(address,size,&logical) || logical.size()!=1 ||
    logical.front().type!=VirtualRangeType::Direct || logical.front().offset>UINT64_MAX-(address-logical.front().start)) return false;
 const auto physical=logical.front().offset+(address-logical.front().start);
 bool published=false,found=false;
 for(const auto& view:g_physical_memory->FindMappings(physical,size,&published)) {
  if(!published) return false;
  const auto overlaps=[&](uint64_t start,uint64_t length) { return view.start<start+length && start<view.start+view.size; };
  if(overlaps(unmap_start,unmap_size)) continue;
  if(view.type!=VirtualRangeType::Direct || view.offset>physical || physical-view.offset>view.size || size>view.size-(physical-view.offset)) continue;
  // A CPU-writable view is preferred; a read-only one still sees the GPU write, stored through its backing.
  const bool cpu_write=(view.protection & PROT_CPU_WRITE)!=0;
  if(found && (writable || !cpu_write)) continue;
  alias=view.start+(physical-view.offset);writable=cpu_write;found=true;
 }
 return published && found;
}
DirectCpuStatus AcquireDirectCpuPm4ReadSpan(uint64_t address,uint64_t size,DirectCpuLease& out,bool cp_retry) {
 out=DirectCpuLease{};
 if(address==0 || address%sizeof(uint32_t)!=0 || size==0 || size%sizeof(uint32_t)!=0 || !Common::GuestMemory::Valid(address,size)) return DirectCpuStatus::InvalidRange;
 if(size>DirectCpuReadSpanLimit) return DirectCpuStatus::UnsupportedDomain;
 return DirectCpuLease::Acquire(address,size,DirectCpuAccess::Pm4ReadSpan,out,nullptr,nullptr,nullptr,nullptr,cp_retry);
}
// Records a GPU SRT read set keeps alive, in first-seen order. The index gives constant-time membership over their addresses:
// records owns every indexed record and never shrinks, so an indexed address cannot be reused by another record.
struct DirectCpuRetainedSet {
 std::vector<std::shared_ptr<const DirectCpuRecord>> records;
 std::vector<const DirectCpuRecord*> index;
 explicit DirectCpuRetainedSet(size_t limit) { records.reserve(limit);index.assign(std::bit_ceil(2*records.capacity()),nullptr); }
 DirectCpuRetainedSet(const DirectCpuRetainedSet&)=delete;
 DirectCpuRetainedSet& operator=(const DirectCpuRetainedSet&)=delete;
 [[nodiscard]] bool Full() const noexcept { return records.size()==records.capacity(); }
 // std::find then push_back, in constant time. Callers test Full() first, so the table stays at most half full.
 void Retain(const std::shared_ptr<const DirectCpuRecord>& held) {
  const size_t mask=index.size()-1;
  for(size_t slot=size_t(uint64_t(reinterpret_cast<uintptr_t>(held.get()))*0x9E3779B97F4A7C15ull>>32)&mask;;slot=(slot+1)&mask) {
   if(index[slot]==held.get()) return;
   if(!index[slot]) { index[slot]=held.get();records.push_back(held);return; }
  }
 }
};
DirectCpuStatus DirectCpuLease::Qualify(uint64_t address,uint64_t width,DirectCpuAccess access,DirectCpuRecord& record,const std::shared_ptr<const DirectPm4ReadLease>* context,DirectPm4Write* pm4,DirectCpuRetainedSet* retained,const DirectCpuLease* shared_dcc_keys,const DirectGpuResourceBatch* pm4_label_owner,const DirectCpuLease* deferred_label,const DirectGpuResourceRequest* logical_resource,const DirectCpuLease* pm4_packet,bool pm4_exact_read) {
 const bool gpu_srt=access==DirectCpuAccess::GpuSrtReadSpan;
 const bool gpu_resource=access==DirectCpuAccess::GpuResourceSpan;
 const bool staged_draw_buffer=gpu_resource && context && *context;
 const bool exact_resource=pm4_exact_read || staged_draw_buffer;
 const auto* pm4_write=pm4_packet ? &logical_resource->pm4_write : nullptr;
 const bool scalar_write_data=pm4_packet && pm4_packet->Width()==5*sizeof(uint32_t);
 const bool bounded=pm4 || gpu_srt || gpu_resource;
 if(gpu_resource && !scalar_write_data && record.resource_rights!=PROT_GPU_READ && record.resource_rights!=PROT_GPU_WRITE && record.resource_rights!=(PROT_GPU_READ|PROT_GPU_WRITE)) return DirectCpuStatus::InvalidRange;
 const bool snapshot=access==DirectCpuAccess::ReadSpan || access==DirectCpuAccess::SrtReadSpan;
 const bool read_span=snapshot || access==DirectCpuAccess::Pm4ReadSpan || gpu_srt;
 const bool gpu_write=access==DirectCpuAccess::GpuWriteSpan || access==DirectCpuAccess::GpuDrawWriteSpan;
 const bool draw_write=access==DirectCpuAccess::GpuDrawWriteSpan;
 const bool scalar_read_diagnose=t_scalar_read_diagnose && (access==DirectCpuAccess::Read32 || access==DirectCpuAccess::Read64);
 const auto refuse=[&](const char* site,DirectCpuStatus status) { return bounded || draw_write || scalar_read_diagnose ? GpuCodeRefuse(gpu_srt ? "compute.srt.qualify" : site,"address,width,access,none,none,none,none,none,none,none",{address,width,uint64_t(access)},gpu_srt ? site : nullptr,nullptr,status) : status; };
 const auto unsupported=[&](const char* reason,uint64_t at,uint64_t span,unsigned kind,int protection,uint64_t offset) {
  if(access==DirectCpuAccess::ReadSpan || gpu_write) LOGF("DIRECT_CPU_CODE_DOMAIN_REFUSED reason=%s guest=%016" PRIx64 " bytes=%" PRIu64 " at=%016" PRIx64 " span=%" PRIu64 " kind=%u protection=%x offset=%016" PRIx64 "\n",reason,address,width,at,span,kind,unsigned(protection),offset);
  return bounded ? GpuCodeRefuse(gpu_srt ? "compute.srt.unsupported" : "pm4_prefix.tail.unsupported","address,width,access,at,span,kind,protection,offset,none,none",{address,width,uint64_t(access),at,span,kind,uint64_t(protection),offset},reason,nullptr,DirectCpuStatus::UnsupportedDomain) : DirectCpuStatus::UnsupportedDomain;
 };
 if(!g_direct_cpu_open) return refuse("pm4_prefix.tail.closed",DirectCpuStatus::InvalidRange);
 const auto page=Graphics::TRACKER_PAGE_SIZE;
 const uint64_t start=address-address%page,end=address+width,tail=(page-end%page)%page;
 if(tail>UINT64_MAX-end || !Common::GuestMemory::Valid(start,end+tail-start)) return refuse("pm4_prefix.tail.envelope",DirectCpuStatus::InvalidRange);
 const uint64_t size=end+tail-start;
 if(pm4_write && DirectPm4Busy(pm4_write->address,pm4_write->size)) return refuse("write_data.pm4_virtual",DirectCpuStatus::CoherenceUnavailable);
 if(gpu_srt && DirectPm4Busy(address,width)) return GpuCodeRefuse("compute.srt.pm4_overlap_virtual","address,width",{address,width},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
 if(!pm4_write && gpu_resource && DirectPm4Busy(exact_resource ? address : start,exact_resource ? width : size,false)) return refuse(pm4_exact_read ? "gpu_resource.pm4_overlap_virtual" : "pm4_prefix.tail.pm4_virtual",DirectCpuStatus::CoherenceUnavailable);
 if(const auto pending=DirectCpuPending(start,size,false);pending!=DirectCpuStatus::Ready) return refuse("pm4_prefix.tail.virtual_pending_return",pending);
 DirectCpuStatus validation=DirectCpuStatus::InvalidRange;
 std::vector<VirtualRanges::Range> logical,storage;
 if(!g_virtual_ranges || !g_guest_address_space || !g_physical_memory) return refuse("pm4_prefix.tail.managers",validation);
 if(!g_guest_address_space->Owns(start,size,bounded,&validation)) return refuse("pm4_prefix.tail.owns_return",validation);
 if(!g_virtual_ranges->QuerySpan(address,width,&logical,bounded ? GpuCodeAliasLimit : SIZE_MAX)) return refuse("pm4_prefix.tail.logical_return",validation);
 if(!g_virtual_ranges->QuerySpan(start,size,&storage,bounded ? GpuCodeAliasLimit : SIZE_MAX)) return refuse("pm4_prefix.tail.storage_return",validation);
 // Published CP reads retain CPU_READ-or-CPU_WRITE admission; GPU_READ alone never authorizes a CPU read.
 const auto right=gpu_resource ? record.resource_rights : gpu_srt ? PROT_GPU_READ : gpu_write ? PROT_GPU_WRITE : (access==DirectCpuAccess::Read64 || access==DirectCpuAccess::Read32 || access==DirectCpuAccess::Pm4ReadSpan) ? (PROT_CPU_READ | PROT_CPU_WRITE) : (snapshot ? PROT_CPU_READ : PROT_CPU_WRITE);
 for(const auto& range:logical) {
  if(range.type!=VirtualRangeType::Direct || (range.protection & PROT_CPU_EXEC)!=0) return unsupported("logical_type_or_exec",range.start,range.size,unsigned(range.type),range.protection,range.offset);
  if(scalar_write_data && !VirtualRangesOverlap(pm4_write->address,pm4_write->size,range.start,range.size)) continue;
  if(gpu_resource ? (range.protection & right)!=right : (range.protection & right)==0) return (access==DirectCpuAccess::SrtReadSpan || gpu_srt) ? GpuCodeRefuse(gpu_srt ? "compute.srt.logical_gpu_read" : "compute.srt.logical_cpu_read","address,width,logical_start,logical_size,protection,physical_offset,access,required_right,none,none",{address,width,range.start,range.size,uint64_t(unsigned(range.protection)),range.offset,uint64_t(access),uint64_t(right)},nullptr,nullptr,DirectCpuStatus::AccessDenied) : refuse("pm4_prefix.tail.logical_right",DirectCpuStatus::AccessDenied);
 }
 const auto physical=storage.front().offset;
 if(size>UINT64_MAX-physical) return refuse("pm4_prefix.tail.physical_overflow",DirectCpuStatus::InvalidRange);
 const auto exact_physical=physical+(address-start);
 const auto write_physical=pm4_write ? exact_physical+(pm4_write->address-address) : 0;
 if(pm4_write && DirectPm4Busy(write_physical,pm4_write->size,true)) return refuse("write_data.pm4_physical",DirectCpuStatus::CoherenceUnavailable);
 if(gpu_srt && DirectPm4Busy(exact_physical,width,true)) return GpuCodeRefuse("compute.srt.pm4_overlap_physical","address,width,physical",{address,width,exact_physical},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
 if(!pm4_write && gpu_resource && DirectPm4Busy(exact_resource ? exact_physical : physical,exact_resource ? width : size,true)) return refuse(pm4_exact_read ? "gpu_resource.pm4_overlap_physical" : "pm4_prefix.tail.pm4_physical",DirectCpuStatus::CoherenceUnavailable);
 const bool shares_pm4_page=gpu_srt && DirectPm4Busy(physical,size,true);
 const bool exact_read=pm4_exact_read || (gpu_srt && shares_pm4_page);
 if(staged_draw_buffer && std::none_of(g_direct_pm4_leases.begin(),g_direct_pm4_leases.end(),[&](const auto& entry) {
      return entry.physical==exact_physical+width && !entry.owner.owner_before(*context) && !context->owner_before(entry.owner);
     })) return refuse("draw.resource.pm4_neighbor_backing",DirectCpuStatus::CoherenceUnavailable);
 for(const auto& range:storage) {
  if(range.type!=VirtualRangeType::Direct || (range.protection & PROT_CPU_EXEC)!=0 || range.offset!=physical+range.start-start) return unsupported("storage_type_exec_or_continuity",range.start,range.size,unsigned(range.type),range.protection,range.offset);
  if(snapshot && (range.protection & (PROT_CPU_WRITE | PROT_GPU_WRITE))!=0) return unsupported("storage_write",range.start,range.size,unsigned(range.type),range.protection,range.offset);
 }
 if(const auto pending=DirectCpuPending(physical,size,true);pending!=DirectCpuStatus::Ready) return refuse("pm4_prefix.tail.physical_pending_return",pending);
 const DirectCpuRecord* shared_keys=nullptr;
 if(shared_dcc_keys) {
  constexpr uint64_t dcc_block_size=0x1000;
  shared_keys=shared_dcc_keys->m_record.get();
  const auto shared_refusal=gpu_resource ? "gpu_resource.draw_dcc_keys" : "acquire.cmask_dcc_keys";
  if((g_gpu_resources && !Graphics::GuestGpu::IsGpuThread()) || Graphics::CommandScheduler::InDeferredOperation() ||
     !shared_keys || !shared_dcc_keys->m_prepared || shared_keys->access!=DirectCpuAccess::GpuWriteSpan ||
     shared_keys->backing!=g_guest_address_space->RetainBacking()) return refuse(shared_refusal,DirectCpuStatus::CoherenceUnavailable);
  if(gpu_resource) {
   const auto common_page=std::max(start,shared_keys->storage_address);
   if(right!=PROT_GPU_READ || (address|width|shared_keys->address|shared_keys->width)%dcc_block_size ||
      physical%page || shared_keys->storage_physical%page ||
      !VirtualRangesOverlap(start,size,shared_keys->storage_address,shared_keys->storage_size) ||
      physical+(common_page-start)!=shared_keys->storage_physical+(common_page-shared_keys->storage_address) ||
      VirtualRangesOverlap(address,width,shared_keys->address,shared_keys->width) ||
      VirtualRangesOverlap(exact_physical,width,shared_keys->physical,shared_keys->width)) return refuse(shared_refusal,DirectCpuStatus::CoherenceUnavailable);
  } else {
   // Two adjacent metadata planes may share a tracker page while their logical bytes remain disjoint.
   const bool before=end==shared_keys->address && exact_physical+width==shared_keys->physical;
   const bool after=shared_keys->address+shared_keys->width==address && shared_keys->physical+shared_keys->width==exact_physical;
   if(access!=DirectCpuAccess::GpuWriteSpan || (shared_keys->address|shared_keys->width)%dcc_block_size ||
      physical%page || shared_keys->storage_physical%page || (!before && !after)) return refuse(shared_refusal,DirectCpuStatus::CoherenceUnavailable);
  }
 }
 bool shared_keys_live=false;
 const auto disjoint_label_neighbor=[&](const DirectCpuRecord& held) {
  if(gpu_resource && deferred_label && logical_resource && deferred_label->m_record.get()==&held) {
   const auto& logical=*logical_resource;
   if(record.resource_rights!=PROT_GPU_READ || logical.access!=DirectGpuResourceAccess::Read ||
      !logical.size || logical.address<address || logical.size>width || logical.address-address>width-logical.size ||
      held.backing!=g_guest_address_space->RetainBacking()) return false;
   return !VirtualRangesOverlap(exact_physical+(logical.address-address),logical.size,held.physical,held.width);
  }
  if(!pm4_label_owner || held.access!=DirectCpuAccess::GpuResourceSpan || held.resource_rights!=PROT_GPU_READ ||
     held.backing!=g_guest_address_space->RetainBacking()) return false;
  const auto& owner=*pm4_label_owner;
  if(owner.m_logical.size()!=owner.m_leases.size()) return false;
  for(size_t i=0;i<owner.m_leases.size();++i) {
   if(owner.m_leases[i].m_record.get()!=&held) continue;
   const auto& logical=owner.m_logical[i];
   if(logical.access!=DirectGpuResourceAccess::Read || !logical.size || logical.address<held.address ||
      logical.size>held.width || logical.address-held.address>held.width-logical.size) return false;
   return !VirtualRangesOverlap(exact_physical,width,held.physical+(logical.address-held.address),logical.size);
  }
  return false;
 };
 // Scalar stores bypass the backing mutex; exclude their leases in either acquisition order.
 for(const auto& weak:g_direct_cpu_accesses) {
  if(gpu_srt && (!retained || retained->Full())) return refuse("pm4_prefix.tail.retained_cap",DirectCpuStatus::UnsupportedDomain);
  const auto held=weak.lock();
  if(!held) continue;
  if(gpu_srt) retained->Retain(held);
  if(pm4) { pm4->m_accesses.push_back(held);if(held==pm4->m_destination.m_record) continue; }
  const bool held_write=held->access==DirectCpuAccess::Write64 || held->access==DirectCpuAccess::Write32;
  const bool held_draw_write=held->access==DirectCpuAccess::GpuDrawWriteSpan;
  const bool writing=access==DirectCpuAccess::Write64 || access==DirectCpuAccess::Write32;
  const bool held_snapshot=held->access==DirectCpuAccess::ReadSpan || held->access==DirectCpuAccess::SrtReadSpan || held->access==DirectCpuAccess::Pm4ReadSpan || held->access==DirectCpuAccess::GpuSrtReadSpan;
  if((gpu_resource || held->access==DirectCpuAccess::GpuResourceSpan || (pm4 && held_write) || gpu_write || held->access==DirectCpuAccess::GpuWriteSpan || held_draw_write || (read_span && held_write) || (writing && held_snapshot)) && VirtualRangesOverlap(physical,size,held->storage_physical,held->storage_size)) {
   // The CP packet reads canonical backing. Its page lease survives the store, and its words stay untouched.
   if(pm4_write && held==pm4_packet->m_record && !VirtualRangesOverlap(write_physical,pm4_write->size,held->physical,held->width)) continue;
   if(held.get()==shared_keys) {shared_keys_live=true;continue;}
   // The CP publishes this label after retirement while the batch keeps the shared page protected.
   if(disjoint_label_neighbor(*held)) continue;
   if(gpu_srt) return GpuCodeRefuse("compute.srt.live_lease","address,width,physical,storage_size,held_address,held_width,held_physical,held_size,held_access",{address,width,physical,size,held->address,held->width,held->storage_physical,held->storage_size,uint64_t(held->access)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
   if(gpu_resource) return GpuCodeRefuse("gpu_resource.live_lease","address,width,physical,size,rights,held_address,held_width,held_physical,held_size,held_access",{address,width,physical,size,uint64_t(record.resource_rights),held->address,held->width,held->storage_physical,held->storage_size,uint64_t(held->access)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
   return pm4 ? GpuCodeRefuse("pm4_prefix.tail.live_lease","physical,size,held_access,held_physical,held_size,address,width,none,none,none",{physical,size,uint64_t(held->access),held->storage_physical,held->storage_size,address,width},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : access==DirectCpuAccess::Write32 || draw_write || scalar_read_diagnose ? GpuCodeRefuse("acquire.live_lease","physical,size,held_access,held_physical,held_size,address,width,held_address,held_width",{physical,size,uint64_t(held->access),held->storage_physical,held->storage_size,address,width,held->address,held->width},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
  }
 }
 if(shared_keys && !shared_keys_live) return refuse("gpu_resource.draw_dcc_keys_not_live",DirectCpuStatus::CoherenceUnavailable);
 if(gpu_write || access==DirectCpuAccess::Write32 || access==DirectCpuAccess::Write64) {
  if(pm4) {
   if(const auto status=DirectPm4PrefixAllowed(pm4->m_root,pm4->m_offset,physical+(address-start),width,physical,size,std::span(pm4->m_words).first(pm4->m_word_count),pm4->m_select_shared_write_data,pm4->m_disjoint_write_data,pm4->m_roots,pm4->m_committing);status!=DirectCpuStatus::Ready) return refuse("pm4_prefix.tail.allowed_return",status);
  } else if(access==DirectCpuAccess::Write32 && g_gpu_code_refusal && !g_gpu_code_refusal->site) {
   GpuCodeRefusal pm4{};
   pm4.fields="physical,size,address,width,first_root_address,first_root_physical,first_root_bytes,page_overlap_count,exact_overlap_count,relation_bits";
   pm4.details={physical,size,address,width};
   // The validated physical envelope contains address-start and width, so this addition cannot wrap.
   if(DirectPm4Busy(physical,size,true,&pm4,context,physical+(address-start))) return GpuCodeRefuse("acquire.pm4_physical",pm4.fields,pm4.details,pm4.literal,nullptr,DirectCpuStatus::CoherenceUnavailable);
  } else if(DirectPm4Busy(physical,size,true)) return access==DirectCpuAccess::Write32 || draw_write ? GpuCodeRefuse("acquire.pm4_physical","physical,size,address,width",{physical,size,address,width},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable) : DirectCpuStatus::CoherenceUnavailable;
 }
 if(!g_guest_address_space->BackingMatches(start,size,physical,bounded,&validation)) return refuse("pm4_prefix.tail.backing_return",validation);
 std::vector<PhysicalMemory::AllocatedBlock> blocks;
 if(!g_physical_memory->GetAllocatedSpan(physical,size,&blocks,bounded ? GpuCodeAliasLimit : SIZE_MAX)) return refuse("pm4_prefix.tail.allocation_return",DirectCpuStatus::InvalidRange);
 for(const auto& block:blocks) if(block.kind!=PhysicalMemory::AllocationKind::Direct) return unsupported("allocation_kind",block.start_addr,block.size,unsigned(block.kind),0,0);
 std::vector<DirectCpuAlias> aliases;
 std::vector<std::pair<DirectCpuAlias,Common::VirtualMemory::Mode>> alias_cpu_protections;
 uint8_t alias_cpu_rights=0;
 uint64_t covered=0;
 // Callers without the memory operation mutex can observe a view before VirtualRanges publishes it.
 bool published=false;
 const auto mappings=[&] { FindSiteScope site(FindSite::Qualify); return g_physical_memory->FindMappings(physical,size,&published); }();
 if(!published) return refuse("pm4_prefix.tail.alias_views_unpublished",DirectCpuStatus::RetryMutation);
 for(const auto& alias:mappings) {
  if((gpu_srt || gpu_resource) && ((alias.start|alias.size)%page)) return unsupported("alias_alignment",alias.start,alias.size,0,alias.protection,alias.offset);
  if(const auto pending=DirectCpuPending(alias.start,alias.size,false);pending!=DirectCpuStatus::Ready) return refuse("pm4_prefix.tail.alias_pending_return",pending);
  if((alias.protection & PROT_CPU_EXEC)!=0 || (snapshot && (alias.protection & (PROT_CPU_WRITE | PROT_GPU_WRITE))!=0)) return unsupported("alias_exec_or_write",alias.start,alias.size,0,alias.protection,alias.offset);
  {
   std::vector<VirtualRanges::Range> views;
   if(!Common::GuestMemory::Valid(alias.start,alias.size)) return refuse("pm4_prefix.tail.alias_range",validation);
   if(!g_guest_address_space->Owns(alias.start,alias.size,bounded,&validation)) return refuse("pm4_prefix.tail.alias_owns_return",validation);
   if(!g_guest_address_space->BackingMatches(alias.start,alias.size,alias.offset,bounded,&validation)) return refuse("pm4_prefix.tail.alias_backing_return",validation);
   if(!g_virtual_ranges->QuerySpan(alias.start,alias.size,&views,bounded ? GpuCodeAliasLimit : SIZE_MAX)) return refuse("pm4_prefix.tail.alias_views_return",validation);
   for(const auto& view:views) {
    if(view.type!=VirtualRangeType::Direct || view.protection!=alias.protection || view.offset!=alias.offset+view.start-alias.start || ((view.protection & PROT_CPU_EXEC)!=0 || (snapshot && (view.protection & (PROT_CPU_WRITE | PROT_GPU_WRITE))!=0))) return unsupported("alias_view_type_exec_write_or_continuity",view.start,view.size,unsigned(view.type),view.protection,view.offset);
    if(gpu_resource) alias_cpu_protections.push_back({{view.start,view.size},static_cast<Common::VirtualMemory::Mode>(view.protection & (PROT_CPU_READ|PROT_CPU_WRITE))});
   }
  }
  if(bounded && aliases.size()==GpuCodeAliasLimit) return refuse("pm4_prefix.tail.alias_cap",DirectCpuStatus::CoherenceUnavailable);
  aliases.push_back({alias.start,alias.size});
  // Keep the full views pinned for FEX and VM exclusion; the renderer checks the bytes copied.
  if(exact_read) {
   const auto first=std::max(exact_physical,alias.offset),last=std::min(exact_physical+width,alias.offset+alias.size);
   if(first<last) record.exact_read_aliases.push_back({alias.start+(first-alias.offset),last-first});
  }
  alias_cpu_rights|=alias.protection & (PROT_CPU_READ|PROT_CPU_WRITE);
  if(alias.start==start+(alias.offset-physical)) {
   if(alias.size>size-covered) return refuse("pm4_prefix.tail.coverage_overflow",DirectCpuStatus::InvalidRange);
   covered+=alias.size;
  }
 }
 if(covered!=size) return refuse("pm4_prefix.tail.coverage",DirectCpuStatus::InvalidRange);
 record.backing=g_guest_address_space->RetainBacking();record.address=address;record.physical=physical+address-start;
 record.storage_address=start;record.storage_physical=physical;record.storage_size=size;record.width=width;record.access=access;record.shares_pm4_page=shares_pm4_page || pm4_exact_read;
 const auto base=g_guest_address_space->GetBackingBase();
 if(!record.backing || !base || record.physical>UINT64_MAX-base || width>UINT64_MAX-(base+record.physical)) return refuse("pm4_prefix.tail.canonical",DirectCpuStatus::InvalidRange);
 record.canonical=reinterpret_cast<void*>(base+record.physical);record.aliases=std::move(aliases);record.alias_cpu_protections=std::move(alias_cpu_protections);record.alias_cpu_rights=alias_cpu_rights;
 if(t_fault_watch_run.address==address && t_fault_watch_run.width==width) t_fault_watch_run={};
 return DirectCpuStatus::Ready;
}
DirectCpuStatus DirectCpuLease::Acquire(uint64_t address,uint64_t width,DirectCpuAccess access,DirectCpuLease& out,const std::shared_ptr<const DirectPm4ReadLease>* context,DirectCpuRetainedSet* retained,const DirectCpuLease* shared_dcc_keys,const DirectGpuResourceBatch* pm4_label_owner,bool cp_retry) {
 out=DirectCpuLease{};
 auto record=std::make_shared<DirectCpuRecord>();
 record->fault_watch=t_fault_watch_acquire;
 const bool gpu_srt=access==DirectCpuAccess::GpuSrtReadSpan;
 // Failed GPU candidates remain owned by the read set until after authority release.
 if(gpu_srt) out.m_record=record;
 // Every access but a shared CP read (below) takes the mutex exclusively, in try, SrtReadSpan and GpuSrtReadSpan included: a
 // guard held by another thread refuses it. The tables mutex is then tried for GpuSrtReadSpan and a shared CP read, waited for
 // by any other access.
 using X86C=Graphics::PerfStats::Counter;
 // X86ModelCpRead: the class of a GPU-thread read lease (0 scalar, 1 PM4 span), -1 otherwise. A lease that
 // retains a set, shares DCC keys or reads beside a PM4 label owner keeps the exclusive try.
 const int cp_read=retained || shared_dcc_keys || pm4_label_owner ? -1 : X86CpReadClass(access);
 if(cp_read>=0) Graphics::PerfStats::Add(X86C(uint32_t(X86C::X86CpReadTried)+uint32_t(cp_read)),1);
 const auto refused_on_g=[&] {
  NoteCpGRefusal(CpGSite::Lease);
  return access==DirectCpuAccess::Pm4ReadSpan
    ? GpuCodeRefuse("pm4_read.operation_try","none",{},nullptr,nullptr,DirectCpuStatus::RetryMutation)
    : DirectCpuStatus::RetryMutation;
 };
#if defined(KYTY_FEX_GUEST)
 std::optional<OperationTryReadLock> shared;
 // X86ModelCpRead, in effect: a CP read lease holds G shared. Qualify writes nothing G guards for Read32, Read64 and
 // Pm4ReadSpan: no retained set, no PM4 write, no DirectPm4Busy (only for writes, SRT and resources); the record goes to
 // g_direct_cpu_accesses under the tables. Shared holds coexist with other shared readers and unescalated guards. An
 // exclusive holder or an escalating or escalated guard can exclude them, even without a VM edit.
 const bool shared_cp=cp_read>=0;
 if(shared_cp && !shared.emplace(g_memory_operation_mutex).owns_lock()) {
  Graphics::PerfStats::Add(X86C(uint32_t(X86C::X86CpReadMiss)+uint32_t(cp_read)),1);
  return refused_on_g();
 }
 if(shared_cp) Graphics::PerfStats::Add(X86C(uint32_t(X86C::X86CpReadShared)+uint32_t(cp_read)),1);
#else
 constexpr bool shared_cp=false;
#endif
 std::unique_lock operation(g_memory_operation_mutex,std::defer_lock);
 if(!shared_cp && !operation.try_lock()) return refused_on_g();
 std::unique_lock lock(g_direct_cpu_mutex,std::defer_lock);
 if(gpu_srt || shared_cp) {
  // Under a shared hold, never wait for the tables: an escalating guard holder may keep them while it waits for the readers.
  if(!lock.try_lock()) { if(shared_cp) Graphics::PerfStats::Add(X86C::X86CpReadTablesMiss,1);return DirectCpuStatus::RetryAuthority; }
 } else lock.lock();
 const auto unlock=[](Common::Mutex* mutex) { mutex->Unlock(); };
 std::unique_ptr<Common::Mutex,decltype(unlock)> virtual_lock(nullptr,unlock),physical_lock(nullptr,unlock);
 if(gpu_srt) {
  if(!retained || !g_virtual_ranges || !g_physical_memory || !g_guest_address_space) return DirectCpuStatus::UnsupportedDomain;
  auto& vm=g_virtual_ranges->GetGpuCodeMutex();if(!vm.TryLock()) return DirectCpuStatus::RetryAuthority;virtual_lock.reset(&vm);
  auto& physical=g_physical_memory->GetMutex();if(!physical.TryLock()) return DirectCpuStatus::RetryAuthority;physical_lock.reset(&physical);
  if(g_direct_cpu_accesses.size()>=GpuCodeTableLimit || g_direct_cpu_pending.size()>GpuCodeTableLimit || g_direct_pm4_leases.size()>GpuCodeTableLimit || g_virtual_ranges->GpuCodeRangeCount()>GpuCodeTableLimit || g_physical_memory->GetMappings().size()>GpuCodeTableLimit || g_physical_memory->GetPhysicalBlocks().size()>GpuCodeTableLimit) return DirectCpuStatus::UnsupportedDomain;
 }
 const auto status=Qualify(address,width,access,*record,context,nullptr,retained,shared_dcc_keys,pm4_label_owner);
 if(status!=DirectCpuStatus::Ready) return status;
 std::erase_if(g_direct_cpu_accesses,[](const auto& owner) { return owner.expired(); });g_direct_cpu_accesses.push_back(record);
 out.m_record=std::move(record);
 return DirectCpuStatus::Ready;
}
DirectCpuStatus DirectGpuResourceBatch::AcquireDisjointPm4Label64(uint64_t address,DirectCpuAccess access,DirectCpuLease& out) const {
 out=DirectCpuLease{};
 if(m_leases.empty() || m_prepared || !Graphics::GuestGpu::IsGpuThread() || Graphics::CommandScheduler::InDeferredOperation() ||
    (access!=DirectCpuAccess::Read64 && access!=DirectCpuAccess::Write64)) return DirectCpuStatus::UnsupportedDomain;
 constexpr auto width=sizeof(uint64_t);
 if(!address || address%width || !Common::GuestMemory::Valid(address,width)) return DirectCpuStatus::InvalidRange;
 return DirectCpuLease::Acquire(address,width,access,out,nullptr,nullptr,nullptr,this);
}
DirectGpuResourceBatch::DirectGpuResourceBatch(DirectGpuResourceBatch&& other) noexcept { *this=std::move(other); }
DirectGpuResourceBatch& DirectGpuResourceBatch::operator=(DirectGpuResourceBatch&& other) noexcept {
 EXIT_IF(m_prepared || other.m_prepared);
 if(this!=&other) { m_requests=std::move(other.m_requests);m_leases=std::move(other.m_leases);m_logical=std::move(other.m_logical);m_retired=false;other.m_retired=false; }
 return *this;
}
const DirectCpuRecord* DirectGpuResourceBatch::FindBacking(uint64_t address,uint64_t size,int rights) const noexcept {
 if(!size || size>UINT64_MAX-address) return nullptr;
 for(const auto& lease:m_leases) {
  const auto* record=lease.m_record.get();
  if(!record || address<record->address || address-record->address>record->width || size>record->width-(address-record->address) || (record->resource_rights & rights)!=rights) continue;
  return record;
 }
 return nullptr;
}
std::optional<uint64_t> DirectGpuResourceBatch::PhysicalAddress(uint64_t address,uint64_t size) const noexcept {
 const auto* record=FindBacking(address,size,0);
 return record ? std::optional(record->physical+(address-record->address)) : std::nullopt;
}
const char* ReadbackCpuAccess(const DirectCpuRecord* record) noexcept {
 if(!record || record->aliases.empty()) return nullptr;
 if(record->aliases.size()!=1) return "_multiple_views";
 // A widened lease may include additional permissions, so only zero rights is conclusive.
 return record->alias_cpu_rights ? "_cpu_access_possible" : "_no_cpu_access";
}
const char* DirectCpuLease::ReadbackCpuAccess() const noexcept {
 return ::Libs::LibKernel::Memory::ReadbackCpuAccess(m_record.get());
}
const char* DirectGpuResourceBatch::ReadbackCpuAccess(uint64_t address,uint64_t size) const noexcept {
 return ::Libs::LibKernel::Memory::ReadbackCpuAccess(FindBacking(address,size,PROT_GPU_WRITE));
}
bool DirectGpuResourceBatch::ContainsBacking(uint64_t address,uint64_t size,bool write) const noexcept { return FindBacking(address,size,write ? PROT_GPU_WRITE : PROT_GPU_READ)!=nullptr; }
std::shared_ptr<const DirectCpuRecord> DirectGpuResourceBatch::RetainWriter(uint64_t address,uint64_t size,bool exact_view) const noexcept {
 const auto* writer=FindBacking(address,size,PROT_GPU_WRITE);
 if(!writer) return {};
 if(exact_view && (writer->address!=address || writer->width!=size || writer->aliases.size()!=1 ||
    writer->aliases.front().address!=address || writer->aliases.front().size!=size)) return {};
 for(const auto& lease:m_leases) if(lease.m_record.get()==writer) return lease.m_record;
 return {};
}
bool DirectGpuResourceBatch::ContainsReadOnlyBacking(uint64_t address,uint64_t size) const noexcept {
 const auto* source=FindBacking(address,size,PROT_GPU_READ);
 if(!source) return false;
 const auto physical=source->physical+(address-source->address);
 for(size_t i=0;i<m_leases.size();++i) {
  const auto* record=m_leases[i].m_record.get();
  if(record && record->backing==source->backing &&
     ((record->resource_rights&PROT_GPU_WRITE) || m_requests[i].shared_draw_dcc_keys) &&
     VirtualRangesOverlap(physical,size,record->storage_physical,record->storage_size)) return false;
 }
 return true;
}
uint64_t DirectGpuResourceBatch::ReadOnlyHostBacking(uint64_t address,uint64_t size) const noexcept {
 if(!RendererScopeActive() || !ContainsReadOnlyBacking(address,size) || !g_guest_address_space) return 0;
 const auto* record=FindBacking(address,size,PROT_GPU_READ);
 if(record->shares_pm4_page || record->backing!=g_guest_address_space->RetainBacking()) return 0;
 uint64_t offset=0;
 if(!g_guest_address_space->BackingOffsetOf(address,size,&offset) || offset!=record->physical+(address-record->address)) return 0;
 return g_guest_address_space->GetBackingBase()+offset;
}
void DirectGpuResourceBatch::TraceComputeFlow(char event,uint64_t address,uint64_t size,unsigned detail,uint64_t context,std::span<const uint32_t> words) const noexcept {
 const auto* record=FindBacking(address,size,0);
 if(record && record->backing) Graphics::PerfStats::GuestComputeFlow(event,record->physical+(address-record->address),size,detail,context,words);
}
bool DirectGpuResourceBatch::StagesPm4Read(uint64_t address,uint64_t size) const noexcept {
 return std::ranges::any_of(m_requests,[&](const auto& request) {
  return request.pm4_exact_read && size && address>=request.address && size<=request.size && address-request.address<=request.size-size;
 });
}
bool DirectGpuResourceBatch::StagesDrawPm4Buffer(uint64_t address,uint64_t size) const noexcept {
 return std::ranges::any_of(m_requests,[&](const auto& request) { return request.staged_before_draw_root && request.address==address && request.size==size; });
}
uint64_t DirectGpuResourceBatch::CanonicalAddress(uint64_t address,uint64_t size,DirectGpuAliasFailure* failure) const noexcept {
 const auto* source=FindBacking(address,size,0);if(!source) return 0;
 const auto physical=source->physical+(address-source->address);
 uint64_t begin=source->physical,end=begin+source->width;
 // One anchor for the complete physical component, including a covering view listed later.
 for(size_t pass=0;pass<m_leases.size();++pass) {
  bool changed=false;
  for(const auto& lease:m_leases) {
   const auto* record=lease.m_record.get();
   if(!record || record->backing!=source->backing || !VirtualRangesOverlap(begin,end-begin,record->physical,record->width)) continue;
   const auto next_begin=std::min(begin,record->physical),next_end=std::max(end,record->physical+record->width);
   changed|=begin!=next_begin || end!=next_end;begin=next_begin;end=next_end;
  }
  if(!changed) break;
 }
 for(const auto& lease:m_leases) {
  const auto* record=lease.m_record.get();
  if(!record || record->backing!=source->backing || begin<record->physical || begin-record->physical>record->width || end-begin>record->width-(begin-record->physical)) continue;
  return record->address+(physical-record->physical);
 }
 if(failure) {
  failure->physical_begin=begin;
  failure->physical_size=end-begin;
  for(size_t i=0;i<m_leases.size();++i) {
   const auto* record=m_leases[i].m_record.get();
   if(record && record->backing==source->backing && VirtualRangesOverlap(begin,end-begin,record->physical,record->width)) failure->members[i]=record->physical;
  }
 }
 return 0;
}
std::optional<Common::VirtualMemory::Mode> DirectGpuResourceBatch::CpuProtection(uint64_t address,uint64_t size) const noexcept {
 if(!size || size>UINT64_MAX-address) return std::nullopt;
 auto mode=Common::VirtualMemory::Mode::ReadWrite;
 for(auto at=address;at<address+size;) {
  const std::pair<DirectCpuAlias,Common::VirtualMemory::Mode>* covered=nullptr;
  for(const auto& lease:m_leases) {
   if(!lease.m_record) continue;
   for(const auto& entry:lease.m_record->alias_cpu_protections) if(at>=entry.first.address && at-entry.first.address<entry.first.size) { covered=&entry;break; }
   if(covered) break;
  }
  if(!covered) return std::nullopt;
  mode=static_cast<Common::VirtualMemory::Mode>(unsigned(mode)&unsigned(covered->second));
  at=std::min(address+size,covered->first.address+covered->first.size);
 }
 return mode;
}
bool DirectGpuResourceBatch::RendererScopeActive() const noexcept {
 return Graphics::GuestGpu::IsGpuThread() && !Graphics::CommandScheduler::InDeferredOperation() && m_prepared && g_gpu_resources && g_gpu_resources->GuestComputeOwner().get()==this;
}
DirectCpuStatus DirectGpuResourceBatch::CopyBacking(uint64_t address,std::span<uint8_t> destination) const noexcept {
 const auto* record=FindBacking(address,destination.size(),0);
 if(!record || !destination.data()) return DirectCpuStatus::InvalidRange;
 if(!RendererScopeActive() || !g_guest_address_space || record->backing!=g_guest_address_space->RetainBacking()) return DirectCpuStatus::CoherenceUnavailable;
 return g_guest_address_space->TryReadBacking(address,destination.data(),destination.size()) ? DirectCpuStatus::Ready : DirectCpuStatus::CoherenceUnavailable;
}
bool DirectGpuResourceBatch::MatchesBacking(uint64_t address,std::span<const uint8_t> expected) const noexcept {
 const auto* record=FindBacking(address,expected.size(),PROT_GPU_READ);
 if(!record || !expected.data() || !RendererScopeActive() || !g_guest_address_space ||
    record->backing!=g_guest_address_space->RetainBacking()) return false;
 uint64_t offset=0;
 if(!g_guest_address_space->BackingOffsetOf(address,expected.size(),&offset) ||
    offset!=record->physical+(address-record->address)) return false;
 const auto alias=g_guest_address_space->GetBackingBase()+offset;
 return alias && std::memcmp(reinterpret_cast<const void*>(alias),expected.data(),expected.size())==0;
}
bool PublishRetiredDirectGpuBacking(const DirectCpuRecord& writer,uint64_t address,std::span<const uint8_t> source) noexcept {
 if(!source.data() || source.empty() || source.size()>UINT64_MAX-address ||
    writer.access!=DirectCpuAccess::GpuResourceSpan || !(writer.resource_rights&PROT_GPU_WRITE) ||
    address<writer.address || address-writer.address>writer.width ||
    source.size()>writer.width-(address-writer.address) || !g_guest_address_space ||
    writer.backing!=g_guest_address_space->RetainBacking()) return false;
 uint64_t offset=0;
 if(!g_guest_address_space->BackingOffsetOf(address,source.size(),&offset) ||
    offset!=writer.physical+(address-writer.address)) return false;
 return TryWriteBacking(address,source.data(),source.size());
}
DirectCpuStatus DirectGpuResourceBatch::PublishRetiredBacking(uint64_t address,std::span<const uint8_t> source) const noexcept {
 if(!source.data() || !FindBacking(address,source.size(),0)) return DirectCpuStatus::InvalidRange;
 const auto* record=FindBacking(address,source.size(),PROT_GPU_WRITE);if(!record) return DirectCpuStatus::AccessDenied;
 if(!RendererScopeActive() || !m_retired || !g_guest_address_space || record->backing!=g_guest_address_space->RetainBacking()) return DirectCpuStatus::CoherenceUnavailable;
 if(!g_guest_address_space->TryWriteBacking(address,source.data(),source.size())) return DirectCpuStatus::CoherenceUnavailable;
 std::atomic_thread_fence(std::memory_order_release);
 return DirectCpuStatus::Ready;
}
DirectCpuStatus DirectGpuResourceBatch::WaitGpuRetired(std::chrono::steady_clock::time_point deadline) const noexcept {
 if(!RendererScopeActive()) return DirectCpuStatus::CoherenceUnavailable;
 m_retired=false;
 const auto status=g_gpu_resources->WaitGuestComputeRetired(*this,deadline);
 m_retired=status==DirectCpuStatus::Ready;
 return status;
}
DirectCpuStatus DirectGpuResourceBatch::CommitPm4DirectWrite(uint64_t src,uint64_t dst,uint64_t size,uint64_t occlusion_value,const DirectCpuLease& packet,std::span<const uint32_t> words,std::chrono::steady_clock::time_point deadline,uint32_t* gds_word) const {
#if defined(KYTY_FEX_GUEST)
 using Status=DirectCpuStatus;
 const auto refuse=[](const char* site,Status status=Status::CoherenceUnavailable) {
  return GpuCodeRefuse(site,"none",{},nullptr,nullptr,status);
 };
 const auto* source=src ? FindBacking(src,size,PROT_GPU_READ) : nullptr;
 const auto write_size=!src ? DirectPm4WriteDataSize(words) : 0;
 const bool scalar_write_data=write_size && words.size()==5;
 const auto* target=gds_word ? nullptr : FindBacking(dst,size,scalar_write_data ? PROT_CPU_WRITE : PROT_GPU_WRITE);
 const bool write_scope=m_requests.size()==1 && m_requests.front().pm4_write.size!=0;
 if((!gds_word && !target) || !packet.m_prepared || packet.Access()!=DirectCpuAccess::Pm4ReadSpan ||
    packet.Width()!=words.size_bytes() || (write_size && !write_scope)) return refuse("direct_write.commit_ranges",Status::InvalidRange);
 if(write_scope) {
  const auto& write=m_requests.front().pm4_write;
  if(src || gds_word || dst!=write.address || size!=write.size) return refuse("direct_write.commit_exact_range",Status::InvalidRange);
 }
 if(gds_word) {
  if(!source || size!=sizeof(*gds_word) || words.size()!=7 || words[0]!=0xc0055000u || words[1]!=0xe6104000u ||
     src!=(uint64_t(words[2])|(uint64_t(words[3])<<32)) || dst!=words[4] || words[5] || words[6]!=0x40000004u)
   return refuse("dma.to_gds.commit_ranges",Status::InvalidRange);
 } else if(src) {
  if(!source || !(DirectPm4MemoryDmaSupported(words,src,dst,size,true) || DirectPm4MemoryDmaSupported(words,src,dst,size,false)) ||
     VirtualRangesOverlap(source->storage_physical,source->storage_size,target->storage_physical,target->storage_size))
   return refuse("dma.copy.commit_ranges",Status::InvalidRange);
 } else if(write_size) {
  if(size!=write_size || dst%4 || dst!=(uint64_t(words[2])|(uint64_t(words[3])<<32)) ||
     (scalar_write_data && words[1]!=0x00100200u)) return refuse("write_data.commit_ranges",Status::InvalidRange);
 } else if(words.size()!=4 || words[0]!=0xc0024600u || words[1]!=0x139u || dst!=(uint64_t(words[2])|(uint64_t(words[3])<<32)) ||
           dst%8 || size!=DirectPm4OcclusionSpan || !(occlusion_value>>63u)) {
  return refuse("occlusion.commit_ranges",Status::InvalidRange);
 }
 if(!RendererScopeActive() || !m_retired) return refuse("dma.copy.commit_scope");
 if(!g_gpu_resources->GetCommandScheduler().NoPrivateCallbacksGuest()) return refuse("dma.copy.commit_callbacks",Status::RetryAuthority);

 // Retire and prepare the renderer before E; the final transaction only touches retained backing.
 Loader::FexGuest::GpuCodeAuthority authority;
 const auto admitted=authority.TryAcquire(std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(10)));
 if(admitted!=Status::Ready) return admitted;
 std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);
 if(!operation.owns_lock() || g_vm_pending) { if(!operation.owns_lock()) NoteCpGRefusal(CpGSite::Other); return refuse("dma.copy.commit_vm",Status::RetryMutation); }
 std::unique_lock cpu(g_direct_cpu_mutex,std::try_to_lock);
 if(!cpu.owns_lock()) return refuse("dma.copy.commit_cpu",Status::RetryAuthority);
 if(!g_direct_cpu_open || !g_guest_address_space || !g_virtual_ranges || !g_physical_memory || g_direct_cpu_transaction)
  return refuse("dma.copy.commit_memory");
 if(g_direct_cpu_pending.size()>GpuCodeTableLimit || g_direct_pm4_leases.size()>GpuCodeTableLimit)
  return refuse("dma.copy.commit_inventory",Status::UnsupportedDomain);

 const auto backing=g_guest_address_space->RetainBacking();
 for(const auto* record:{target,packet.m_record.get(),source}) {
  if(!record) continue;
  if(record->backing!=backing || !record->canonical) return refuse("dma.copy.commit_backing");
  if(const auto pending=DirectCpuPending(record->storage_physical,record->storage_size,true);pending!=Status::Ready) return pending;
  if(write_scope && record==target) {
   const auto physical=target->physical+(dst-target->address);
   if(DirectPm4Busy(dst,size) || DirectPm4Busy(physical,size,true) ||
      VirtualRangesOverlap(physical,size,packet.m_record->physical,packet.Width())) return refuse("write_data.commit_pm4_overlap");
  } else if(record==source && record->shares_pm4_page) {
   // An exact read (pm4_exact_read) only reads its own bytes; its storage pages may hold live PM4, the target's may not.
   if(DirectPm4Busy(record->physical,record->width,true)) return refuse("dma.copy.commit_pm4_exact_overlap");
  } else if(record!=packet.m_record.get() && DirectPm4Busy(record->storage_physical,record->storage_size,true))
   return refuse("dma.copy.commit_pm4_overlap");
  for(const auto& alias:record->aliases)
   if(const auto pending=DirectCpuPending(alias.address,alias.size,false);pending!=Status::Ready) return pending;
  if(!authority.Allows(record->aliases)) return Status::UnsupportedDomain;
  auto validation=Status::CoherenceUnavailable;
  if(!g_guest_address_space->BackingMatches(record->storage_address,record->storage_size,record->storage_physical,true,&validation))
   return refuse("dma.copy.commit_backing_match",validation);
 }

 auto status=Status::Ready;
 if(g_guest_address_space->AgcSetFlipPublication([&]() -> const char* {
  if(std::memcmp(packet.m_record->canonical,words.data(),words.size_bytes())!=0) {
   status=refuse("dma.copy.commit_packet_changed");
   return nullptr;
  }
  if(std::chrono::steady_clock::now()>=deadline) {
   status=refuse("dma.copy.commit_deadline");
   return nullptr;
  }
  if(gds_word) {
   std::memcpy(gds_word,static_cast<const uint8_t*>(source->canonical)+(src-source->address),sizeof(*gds_word));
   return nullptr;
  }
  auto* output=static_cast<uint8_t*>(target->canonical)+(dst-target->address);
  if(source) {
   std::memcpy(output,static_cast<const uint8_t*>(source->canonical)+(src-source->address),size);
   std::atomic_thread_fence(std::memory_order_release);
  } else if(write_size) {
   if(write_size==sizeof(uint32_t)) std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(output)).store(words.back(),std::memory_order_release);
   else {
    std::memcpy(output,words.data()+4,size);
    std::atomic_thread_fence(std::memory_order_release);
   }
  } else {
   auto* counters=reinterpret_cast<uint64_t*>(output);
   for(uint64_t lane=0;lane<DirectPm4OcclusionLanes;++lane)
    std::atomic_ref<uint64_t>(counters[lane*2]).store(occlusion_value,std::memory_order_release);
  }
  // A DMA copy or occlusion dump also stores through the target's canonical bytes.
  if(write_scope) NoteRecordStore(*target);
  return nullptr;
 })) return refuse("dma.copy.commit_address_space",Status::RetryAuthority);
 return status;
#else
 (void)src; (void)dst; (void)size; (void)occlusion_value; (void)packet; (void)words; (void)deadline; (void)gds_word;
 return DirectCpuStatus::UnsupportedDomain;
#endif
}
bool DirectGpuResourceBatch::StorageOverlaps(size_t left,size_t right) const noexcept {
 EXIT_IF(left>=m_leases.size() || right>=m_leases.size());
 const auto& a=*m_leases[left].m_record;const auto& b=*m_leases[right].m_record;
 return VirtualRangesOverlap(a.storage_physical,a.storage_size,b.storage_physical,b.storage_size);
}
DirectCpuStatus AcquireDirectGpuResourceBatch(std::span<const DirectGpuResourceRequest> requests,DirectGpuResourceBatch& out,std::span<const DirectGpuResourceRequest> logical,const DirectCpuLease* deferred_label,std::span<const std::shared_ptr<const DirectCpuRecord>> retained_writers,const DirectCpuLease* pm4_packet) {
 if(out.m_prepared) return DirectCpuStatus::CoherenceUnavailable;
 if(deferred_label && (logical.size()!=requests.size() || !deferred_label->m_record || !deferred_label->m_prepared ||
    deferred_label->Access()!=DirectCpuAccess::Write64 || deferred_label->Width()!=sizeof(uint64_t) ||
    !Graphics::GuestGpu::IsGpuThread() || Graphics::CommandScheduler::InDeferredOperation())) return DirectCpuStatus::InvalidRange;
 if(!retained_writers.empty() && (retained_writers.size()!=2 || deferred_label ||
    !Graphics::GuestGpu::IsGpuThread() || Graphics::CommandScheduler::InDeferredOperation())) return DirectCpuStatus::InvalidRange;
 if(pm4_packet && (requests.size()!=1 || !logical.empty() || deferred_label || !retained_writers.empty() ||
    !pm4_packet->m_record || pm4_packet->Access()!=DirectCpuAccess::Pm4ReadSpan || !requests.front().pm4_write.size))
  return GpuCodeRefuse("write_data.packet_lease","none",{},nullptr,nullptr,DirectCpuStatus::InvalidRange);
 const bool scalar_write_data=pm4_packet && pm4_packet->Width()==5*sizeof(uint32_t);
 if(requests.empty()) { out=DirectGpuResourceBatch{};return DirectCpuStatus::InvalidRange; }
 if(requests.size()>GpuCodeAliasLimit) { out=DirectGpuResourceBatch{};return DirectCpuStatus::UnsupportedDomain; }
 DirectGpuResourceBatch candidate;candidate.m_requests.assign(requests.begin(),requests.end());
 requests=std::span<const DirectGpuResourceRequest>(candidate.m_requests);out=DirectGpuResourceBatch{};
 for(const auto& request:requests) {
  const auto access=unsigned(request.access);
  if(request.pm4_exact_read || !request.address || (request.address|request.size)%4 || !request.size || !Common::GuestMemory::Valid(request.address,request.size) || access<1 || access>3) return DirectCpuStatus::InvalidRange;
  const auto& write=request.pm4_write;
  if(write.size && (!pm4_packet || request.access!=DirectGpuResourceAccess::Write || request.depth_array_read ||
     request.sampled_draw_dcc || request.shared_draw_dcc_keys || request.staged_before_draw_root ||
     (write.address|write.size)%sizeof(uint32_t) || write.size>DirectPm4BlockWriteDwords*sizeof(uint32_t) ||
     (scalar_write_data && write.size!=sizeof(uint32_t)) ||
     write.address<request.address || write.size>request.size || write.address-request.address>request.size-write.size))
   return GpuCodeRefuse("write_data.footprint","address,size,write_address,write_size",{request.address,request.size,write.address,write.size},nullptr,nullptr,DirectCpuStatus::InvalidRange);
  if(request.depth_array_read) {
   if(request.access!=DirectGpuResourceAccess::Read || request.size!=DirectGpuDepthArrayReadSize ||
      request.ExactFootprint() || request.shared_draw_dcc_keys) return DirectCpuStatus::UnsupportedDomain;
  } else if(request.size>DirectGpuResourceSpanLimit) return DirectCpuStatus::UnsupportedDomain;
  if(request.sampled_draw_dcc && (request.access!=DirectGpuResourceAccess::Read || (request.address|request.size)%0x1000)) return DirectCpuStatus::InvalidRange;
  if(request.staged_before_draw_root && (request.access!=DirectGpuResourceAccess::Read || request.sampled_draw_dcc || request.shared_draw_dcc_keys ||
     request.size!=DirectGpuDrawPm4BufferSize || request.address+request.size!=request.staged_before_draw_root->GuestAddress())) return DirectCpuStatus::InvalidRange;
 }
 candidate.m_leases.resize(requests.size());
 std::vector<std::shared_ptr<DirectCpuRecord>> records;records.reserve(requests.size());
 for(const auto& request:requests) { auto record=std::make_shared<DirectCpuRecord>();record->resource_rights=scalar_write_data ? PROT_CPU_WRITE : (unsigned(request.access)&1u ? PROT_GPU_READ : 0)|(unsigned(request.access)&2u ? PROT_GPU_WRITE : 0);records.push_back(std::move(record)); }
 std::unique_lock operation(g_memory_operation_mutex,std::try_to_lock);if(!operation.owns_lock()) { NoteCpGRefusal(CpGSite::Other); return DirectCpuStatus::RetryMutation; }
 std::unique_lock lock(g_direct_cpu_mutex,std::try_to_lock);if(!lock.owns_lock()) return DirectCpuStatus::RetryAuthority;
 if(!g_direct_cpu_open || !g_virtual_ranges || !g_physical_memory || !g_guest_address_space) return DirectCpuStatus::UnsupportedDomain;
 const auto unlock=[](Common::Mutex* mutex) { mutex->Unlock(); };
 std::unique_ptr<Common::Mutex,decltype(unlock)> virtual_lock(nullptr,unlock),physical_lock(nullptr,unlock);
 auto& vm=g_virtual_ranges->GetGpuCodeMutex();if(!vm.TryLock()) return DirectCpuStatus::RetryAuthority;virtual_lock.reset(&vm);
 auto& physical=g_physical_memory->GetMutex();if(!physical.TryLock()) return DirectCpuStatus::RetryAuthority;physical_lock.reset(&physical);
 std::erase_if(g_direct_cpu_accesses,[](const auto& owner) { return owner.expired(); });
 if(g_direct_cpu_accesses.size()>GpuCodeTableLimit-requests.size() || g_direct_cpu_pending.size()>GpuCodeTableLimit || g_direct_pm4_leases.size()>GpuCodeTableLimit || g_virtual_ranges->GpuCodeRangeCount()>GpuCodeTableLimit || g_physical_memory->GetMappings().size()>GpuCodeTableLimit || g_physical_memory->GetPhysicalBlocks().size()>GpuCodeTableLimit) return DirectCpuStatus::UnsupportedDomain;
 // The existing records still exclude overlapping VM mutations and alias changes.
 // Match the exact requests; every other footprint goes through ordinary qualification.
 for(const auto& writer:retained_writers) {
  if(!writer || writer->access!=DirectCpuAccess::GpuResourceSpan || !(writer->resource_rights&PROT_GPU_WRITE) ||
     writer->aliases.size()!=1 || writer->aliases.front().address!=writer->address || writer->aliases.front().size!=writer->width ||
     std::ranges::none_of(g_direct_cpu_accesses,[&](const auto& held) { return held.lock()==writer; }))
   return DirectCpuStatus::CoherenceUnavailable;
  const auto request=std::ranges::find_if(requests,[&](const auto& member) {
   return member.address==writer->address && member.size==writer->width;
  });
  if(request==requests.end() || request->staged_before_draw_root || request->shared_draw_dcc_keys ||
     !(unsigned(request->access)&unsigned(DirectGpuResourceAccess::Write))) return DirectCpuStatus::CoherenceUnavailable;
  const auto i=size_t(request-requests.begin());
  if(candidate.m_leases[i].m_record || writer->resource_rights!=records[i]->resource_rights)
   return DirectCpuStatus::CoherenceUnavailable;
  candidate.m_leases[i].m_record=writer;
 }
 for(size_t i=0;i<requests.size();++i) {
  if(candidate.m_leases[i].m_record) continue;
  const auto& request=requests[i];
  const auto qualify=[&](const DirectGpuResourceRequest& footprint,bool exact=false) {
   return DirectCpuLease::Qualify(footprint.address,footprint.size,DirectCpuAccess::GpuResourceSpan,*records[i],&footprint.staged_before_draw_root,nullptr,nullptr,footprint.shared_draw_dcc_keys,nullptr,deferred_label,pm4_packet ? &request : deferred_label ? &logical[i] : nullptr,pm4_packet,exact);
  };
  constexpr bool copy_exact=false;
  if(!copy_exact) {
   if(const auto status=qualify(request);status!=DirectCpuStatus::Ready) return status;
   continue;
  }
  const auto& read=logical[i];
  if(read.access!=DirectGpuResourceAccess::Read || request.access!=read.access || request.depth_array_read ||
     request.shared_draw_dcc_keys || read.shared_draw_dcc_keys || read.pm4_write.size ||
     !read.size || (read.address|read.size)%4 || read.size>request.size || read.address<request.address ||
     read.address-request.address>request.size-read.size) return DirectCpuStatus::InvalidRange;
  GpuCodeRefusal probe{};
  const auto status=[&] { const GpuCodeRefusalScope scope(probe);return qualify(request); }();
  const std::string_view site=probe.site ? probe.site : "";
  if(status!=DirectCpuStatus::Ready && site!="pm4_prefix.tail.pm4_virtual" && site!="pm4_prefix.tail.pm4_physical")
   return probe.site ? GpuCodeRefuse(probe.site,probe.fields,probe.details,probe.literal,probe.inventory_branch,status) : status;
  if(status==DirectCpuStatus::Ready && !request.staged_before_draw_root) continue;
  // Validate and pin the original bytes and all aliases under the same VM locks as the page probe.
  if(const auto exact=qualify(read,true);exact!=DirectCpuStatus::Ready) return exact;
  candidate.m_requests[i]=read;
 }
 // Publish the complete owner only after every member qualifies; aliases inside it share lifetime.
 g_direct_cpu_accesses.reserve(g_direct_cpu_accesses.size()+records.size());
 for(size_t i=0;i<records.size();++i) if(!candidate.m_leases[i].m_record) { candidate.m_leases[i].m_record=records[i];g_direct_cpu_accesses.push_back(records[i]); }
 out=std::move(candidate);
 return DirectCpuStatus::Ready;
}

DirectPm4Write::DirectPm4Write():m_packet(std::make_shared<DirectCpuRecord>()),m_revalidated(std::make_shared<DirectCpuRecord>()) {
 m_roots.reserve(2*GpuCodeTableLimit);m_accesses.reserve(2*GpuCodeTableLimit);
}
DirectCpuStatus DirectPm4Write::Qualify(bool committing) {
#if defined(KYTY_FEX_GUEST)
 const auto refuse=[&](const char* site,DirectCpuStatus status=DirectCpuStatus::CoherenceUnavailable) { return GpuCodeRefuse(site,"selected_generation,offset,packet_count,none,none,none,none,none,none,none",{m_generation,m_offset,m_word_count},nullptr,nullptr,status); };
 m_committing=committing;
 if(!g_direct_cpu_open) return refuse("pm4_prefix.qualify.closed");
 if(g_vm_pending) return refuse("pm4_prefix.qualify.vm_pending");
 if(!g_virtual_ranges || !g_physical_memory || !g_guest_address_space) return refuse("pm4_prefix.qualify.managers");
 const auto& destination=*m_destination.m_record;
 const auto current_generation=g_vm_generation;
 const auto root_address=m_root->GuestAddress();
 const auto root_size=m_root->Commands().size_bytes();
 // The literal names the branch: unprovable (history lost or empty record), root/destination (own interval),
 // root_mappings (views not enumerable), root_alias/destination_alias (a change on another view of the same bytes).
 const auto generation_refusal=[&](const char* branch,uint64_t conflict_start=0) {
  return GpuCodeRefuse("pm4_prefix.qualify.generation","selected_generation,current_generation,offset,packet_count,committing,root,submit,destination,opcode,conflict_start",{m_generation,current_generation,m_offset,m_word_count,uint64_t(committing),root_address,m_submit,destination.address,m_words[0],conflict_start},branch,nullptr,DirectCpuStatus::CoherenceUnavailable);
 };
 // The history ring bounds the window; a lost generation returns an empty change.
 const auto conflict=[&](uint64_t address,uint64_t size,std::span<const DirectCpuAlias> aliases={}) {
  return g_virtual_ranges->GpuCodeVmConflict(m_generation,current_generation,address,size,aliases,/*direct_by_alias=*/true);
 };
 // A guard, or a Direct map/unmap/protect outside these bytes, only adds, drops or protects another view: the alias proof decides.
 const auto by_alias=[](const auto& change,uint64_t start,uint64_t size) { return change.guard_only || (change.may_change_direct && !VirtualRangesOverlap(start,size,change.start,change.size)); };
 bool check_guard_aliases=false;
 if(current_generation!=m_generation) {
  const auto root_change=conflict(root_address,root_size);
  const auto destination_change=conflict(destination.address,destination.width);
  if((root_change && !root_change->size) || (destination_change && !destination_change->size)) return generation_refusal("unprovable");
  if(root_change && !by_alias(*root_change,root_address,root_size)) return generation_refusal("root",root_change->start);
  if(destination_change && !by_alias(*destination_change,destination.address,destination.width)) return generation_refusal("destination",destination_change->start);
  check_guard_aliases=root_change || destination_change;
 }
 if(g_direct_pm4_leases.size()>GpuCodeTableLimit || g_direct_cpu_accesses.size()>GpuCodeTableLimit || g_direct_cpu_pending.size()>GpuCodeTableLimit || g_virtual_ranges->GpuCodeRangeCount()>GpuCodeTableLimit || g_physical_memory->GetMappings().size()>GpuCodeTableLimit || g_physical_memory->GetPhysicalBlocks().size()>GpuCodeTableLimit) return refuse("pm4_prefix.qualify.table_cap");
 auto status=DirectCpuLease::Qualify(destination.address,destination.width,destination.access,*m_revalidated,nullptr,this);
 if(status!=DirectCpuStatus::Ready) return refuse("pm4_prefix.qualify.destination_return",status);
 const uint64_t address=m_root->GuestAddress()+uint64_t(m_offset)*4;
 // Internal bounded packet qualification only: no PM4 read lease is acquired or published.
 status=DirectCpuLease::Qualify(address,uint64_t(m_word_count)*4,DirectCpuAccess::Read32,*m_packet,nullptr,this);
 if(status!=DirectCpuStatus::Ready) return refuse("pm4_prefix.qualify.packet_return",status);
 if(const auto allowed=DirectPm4PrefixAllowed(m_root,m_offset,m_revalidated->physical,m_revalidated->width,m_packet->storage_physical,m_packet->storage_size,std::span(m_words).first(m_word_count),m_select_shared_write_data,m_disjoint_write_data,m_roots,committing);allowed!=DirectCpuStatus::Ready) { refuse("pm4_prefix.qualify.allowed_return",allowed);return DirectCpuStatus::CoherenceUnavailable; }
 const auto expected=reinterpret_cast<uint64_t>(m_root->Commands().data())+uint64_t(m_offset)*4;
 if(reinterpret_cast<uint64_t>(m_packet->canonical)!=expected) return refuse("pm4_prefix.qualify.packet_canonical");
 if(check_guard_aliases) {
  // The prefix check proved the backing of the entire root. Cover every view of that root,
  // including words outside the current packet, before accepting any intervening guard.
  const auto root_physical=reinterpret_cast<uint64_t>(m_root->Commands().data())-g_guest_address_space->GetBackingBase();
  bool published=false;
  const auto mappings=g_physical_memory->FindMappings(root_physical,root_size,&published);
  if(!published || mappings.empty() || mappings.size()>GpuCodeAliasLimit) return generation_refusal("root_mappings");
  std::vector<DirectCpuAlias> root_aliases;
  root_aliases.reserve(mappings.size());
  for(const auto& mapping:mappings) root_aliases.push_back({mapping.start,mapping.size});
  // An added view of these bytes is current, so it overlaps its own change; a dropped view can no longer reach them.
  if(const auto change=conflict(root_address,root_size,root_aliases)) return generation_refusal(change->size ? "root_alias" : "unprovable",change->start);
  if(const auto change=conflict(destination.address,destination.width,m_revalidated->aliases)) return generation_refusal(change->size ? "destination_alias" : "unprovable",change->start);
 }
 // Every change since the selected generation is proven disjoint: a later check only needs the delta.
 if(!committing) m_generation=current_generation;
 return DirectCpuStatus::Ready;
#else
 return GpuCodeRefuse("pm4_prefix.qualify.compile_domain","none,none,none,none,none,none,none,none,none,none",{},nullptr,nullptr,DirectCpuStatus::UnsupportedDomain);
#endif
}
DirectCpuStatus DirectPm4Write::Acquire(const std::shared_ptr<const DirectPm4ReadLease>& root,uint64_t submit,uint32_t offset,std::span<const uint32_t> packet,uint64_t address,DirectCpuAccess access,uint64_t& generation,bool& generation_bound) {
#if defined(KYTY_FEX_GUEST)
 const auto refuse=[&](const char* site,DirectCpuStatus status) { return GpuCodeRefuse(site,"address,access,offset,packet_count,none,none,none,none,none,none",{address,uint64_t(access),offset,packet.size()},nullptr,nullptr,status); };
 // No caller enables block admission. A multi-dword Write32 would fail the completion shape check in Wait before Commit.
 const uint64_t block=access==DirectCpuAccess::Write32 && packet.size()>5 && DirectPm4WriteDataSize(packet)==(packet.size()-4)*sizeof(uint32_t) ? (packet.size()-4)*sizeof(uint32_t) : 0;
 const bool scalar=(access==DirectCpuAccess::Write32 || access==DirectCpuAccess::Write64) &&
                   (packet.size()==5 || packet.size()==7 || packet.size()==8 || block);
 if(!root || offset>root->Commands().size() || packet.size()>root->Commands().size()-offset || !scalar || packet.size()>m_words.size())
  return refuse("pm4_prefix.transaction.shape",DirectCpuStatus::InvalidRange);
 const uint64_t width=block ? block : access==DirectCpuAccess::Write32 ? 4 : 8;
 if(!address || address%(block ? sizeof(uint32_t) : width) || !Common::GuestMemory::Valid(address,width) || root->GuestAddress()>UINT64_MAX-uint64_t(offset)*4) return refuse("pm4_prefix.transaction.range",DirectCpuStatus::InvalidRange);
 m_root=root;m_submit=submit;m_offset=offset;m_word_count=uint32_t(packet.size());std::copy(packet.begin(),packet.end(),m_words.begin());
 auto destination=std::make_shared<DirectCpuRecord>();destination->address=address;destination->width=width;destination->access=access;m_destination.m_record=destination;
 std::unique_lock operation(g_memory_operation_mutex,std::defer_lock);
 if(!operation.try_lock()) { NoteCpGRefusal(CpGSite::Prefix); return refuse("pm4_prefix.transaction.operation_try",DirectCpuStatus::RetryMutation); }
 if(g_vm_pending) return refuse("pm4_prefix.transaction.vm_pending",DirectCpuStatus::RetryMutation);
 std::unique_lock cpu(g_direct_cpu_mutex,std::try_to_lock);
 if(!cpu.owns_lock()) return refuse("pm4_prefix.transaction.cpu_try",DirectCpuStatus::RetryAuthority);
 if(!g_virtual_ranges || !g_physical_memory || !g_guest_address_space) return refuse("pm4_prefix.transaction.managers",DirectCpuStatus::InvalidRange);
 auto& vm=g_virtual_ranges->GetGpuCodeMutex();if(!vm.TryLock()) return refuse("pm4_prefix.transaction.vm_try",DirectCpuStatus::RetryAuthority);
 const auto unlock=[](Common::Mutex* mutex) { mutex->Unlock(); };std::unique_ptr<Common::Mutex,decltype(unlock)> vm_guard(&vm,unlock);
 auto& physical=g_physical_memory->GetMutex();if(!physical.TryLock()) return refuse("pm4_prefix.transaction.physical_try",DirectCpuStatus::RetryAuthority);
 std::unique_ptr<Common::Mutex,decltype(unlock)> physical_guard(&physical,unlock);
 m_generation=generation_bound ? generation : g_vm_generation;
 const auto status=Qualify(false);
 if(status!=DirectCpuStatus::Ready) return refuse("pm4_prefix.transaction.qualify_return",status);
 *destination=*m_revalidated;
 m_destination_physical=destination->physical;
 m_destination.m_pm4_write=true;
 std::erase_if(g_direct_cpu_accesses,[](const auto& owner) { return owner.expired(); });g_direct_cpu_accesses.push_back(destination);
 // A retry before lease publication has no mapping to carry into the next acquisition. A bound generation
 // advances to the one Qualify just proved, so a resident retry checks only the changes since this attempt.
 generation=m_generation;generation_bound=true;
 return DirectCpuStatus::Ready;
#else
 return GpuCodeRefuse("pm4_prefix.transaction.compile_domain","none,none,none,none,none,none,none,none,none,none",{},nullptr,nullptr,DirectCpuStatus::UnsupportedDomain);
#endif
}
DirectCpuStatus DirectPm4Write::Wait(std::chrono::steady_clock::time_point deadline,bool& started) {
 started=false;
 // Only lifetimes survive into Finish; none of E/R/G/CPU/renderer/cache is held here.
 m_roots.clear();m_accesses.clear();
 if(g_gpu_resources) {
  Graphics::CpPipeline::Drain();
  std::vector<AgcSetFlipView> views;
  for(const auto* record:{m_destination.m_record.get(),static_cast<const DirectCpuRecord*>(m_packet.get())}) for(const auto& alias:record->aliases) for(uint64_t at=0;at<alias.size;at+=Graphics::TRACKER_PAGE_SIZE) {
   if(views.size()==4096 || !Graphics::GuestRange{alias.address,alias.size}.Valid() || alias.address%Graphics::TRACKER_PAGE_SIZE || alias.size%Graphics::TRACKER_PAGE_SIZE) return GpuCodeRefuse("pm4_prefix.wait.views","count,address,size,at,page,none,none,none,none,none",{views.size(),alias.address,alias.size,at,Graphics::TRACKER_PAGE_SIZE},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
   views.push_back({alias.address+at,Graphics::TRACKER_PAGE_SIZE,UINT64_MAX});
  }
  const auto preparation=g_gpu_resources->PreparePm4PrefixWrite(views,m_retired);
  if(preparation!=DirectCpuStatus::Ready) return GpuCodeRefuse("pm4_prefix.wait.preparation_return","raw_status,started,none,none,none,none,none,none,none,none",{uint64_t(preparation),uint64_t(started)},nullptr,nullptr,preparation);
  const auto prepared=g_gpu_resources->WithPm4PrefixWrite(views,[] { return static_cast<const char*>(nullptr); },m_retired);
  if(prepared!=DirectCpuStatus::Ready) return GpuCodeRefuse("pm4_prefix.wait.renderer_return","raw_status,started,none,none,none,none,none,none,none,none",{uint64_t(prepared),uint64_t(started)},nullptr,nullptr,prepared);
 }
 // This flag is private; public Store32/64 reject this lease even after Wait.
 if(std::chrono::steady_clock::now()>=deadline) return GpuCodeRefuse("pm4_prefix.wait.expired","started,none,none,none,none,none,none,none,none,none",{uint64_t(started)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
 m_destination.m_prepared=true;
 started=true;
 if(m_destination.m_gpu_write_completed) return DirectCpuStatus::Ready;
 auto status=WaitDirectCpuWriteCompletion(m_destination,nullptr,deadline);
 if(status!=DirectCpuStatus::Ready) return GpuCodeRefuse("pm4_prefix.wait.completion_return","raw_status,started,none,none,none,none,none,none,none,none",{uint64_t(status),uint64_t(started)},nullptr,nullptr,status);
 auto& scheduler=g_gpu_resources->GetCommandScheduler();
 scheduler.PopPendingOperations();
 return scheduler.NoPrivateCallbacksGuest() ? DirectCpuStatus::Ready : GpuCodeRefuse("pm4_prefix.wait.callbacks","started,none,none,none,none,none,none,none,none,none",{uint64_t(started)},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
}
DirectCpuStatus DirectPm4Write::Commit(const Loader::FexGuest::GpuCodeAuthority& authority,std::chrono::steady_clock::time_point deadline,const std::function<uint64_t()>& value) {
#if defined(KYTY_FEX_GUEST)
 const auto refuse=[&](const char* site,DirectCpuStatus status=DirectCpuStatus::CoherenceUnavailable) { return GpuCodeRefuse(site,"offset,packet_count,selected_generation,none,none,none,none,none,none,none",{m_offset,m_word_count,m_generation},nullptr,nullptr,status); };
 if(!authority.Held() || !value || !m_destination.m_gpu_write_completed || !g_gpu_resources || !g_virtual_ranges || !g_physical_memory || !g_guest_address_space) return refuse("pm4_prefix.commit.entry");
 // One scalar store below. No caller enables block admission. A multi-dword Write32 would fail the completion shape check in
 // Wait before Commit.
 if(m_destination.Width()!=sizeof(uint32_t) && m_destination.Width()!=sizeof(uint64_t)) return refuse("pm4_prefix.commit.width");
 // authority already owns E-exclusive/rendezvous, registry R and G, in that order.
 std::unique_lock cpu(g_direct_cpu_mutex,std::try_to_lock);
 if(!cpu.owns_lock()) return refuse("pm4_prefix.commit.cpu_try",DirectCpuStatus::RetryAuthority);
 auto& vm=g_virtual_ranges->GetGpuCodeMutex();if(!vm.TryLock()) return refuse("pm4_prefix.commit.vm_try",DirectCpuStatus::RetryAuthority);
 const auto unlock=[](Common::Mutex* mutex) { mutex->Unlock(); };std::unique_ptr<Common::Mutex,decltype(unlock)> vm_guard(&vm,unlock);
 auto& physical=g_physical_memory->GetMutex();if(!physical.TryLock()) return refuse("pm4_prefix.commit.physical_try",DirectCpuStatus::RetryAuthority);
 std::unique_ptr<Common::Mutex,decltype(unlock)> physical_guard(&physical,unlock);
 auto status=Qualify(true);
 if(status!=DirectCpuStatus::Ready) return refuse("pm4_prefix.commit.qualify_return",status);
 const auto& prior=*m_destination.m_record;const auto& current=*m_revalidated;
 if(prior.backing!=current.backing || prior.canonical!=current.canonical || prior.physical!=current.physical || prior.storage_physical!=current.storage_physical || prior.storage_size!=current.storage_size || prior.aliases.size()!=current.aliases.size()) return refuse("pm4_prefix.commit.destination_changed");
 for(size_t i=0;i<prior.aliases.size();++i) if(prior.aliases[i].address!=current.aliases[i].address || prior.aliases[i].size!=current.aliases[i].size) return refuse("pm4_prefix.commit.alias_changed");
 if(!authority.Allows(current.aliases)) return refuse("pm4_prefix.commit.destination_authority_return",DirectCpuStatus::UnsupportedDomain);
 if(!authority.Allows(m_packet->aliases)) return refuse("pm4_prefix.commit.packet_authority_return",DirectCpuStatus::UnsupportedDomain);
 std::vector<AgcSetFlipView> views;
 for(const auto* record:{&current,static_cast<const DirectCpuRecord*>(m_packet.get())}) for(const auto& alias:record->aliases) for(uint64_t at=0;at<alias.size;at+=Graphics::TRACKER_PAGE_SIZE) {
  if(views.size()==4096 || alias.address%Graphics::TRACKER_PAGE_SIZE || alias.size%Graphics::TRACKER_PAGE_SIZE) return refuse("pm4_prefix.commit.views");
  views.push_back({alias.address+at,Graphics::TRACKER_PAGE_SIZE,UINT64_MAX});
 }
 bool stored=false;
 const auto publish=[&]() -> const char* {
  if(std::chrono::steady_clock::now()>=deadline) { GpuCodeRefuse("pm4_prefix.commit.expired","offset,packet_count,none,none,none,none,none,none,none,none",{m_offset,m_word_count},"PM4_PREFIX_EXPIRED",nullptr,DirectCpuStatus::CoherenceUnavailable);return "PM4_PREFIX_EXPIRED"; }
  if(std::memcmp(m_packet->canonical,m_words.data(),size_t(m_word_count)*4)!=0) { GpuCodeRefuse("pm4_prefix.commit.packet_changed","offset,packet_count,none,none,none,none,none,none,none,none",{m_offset,m_word_count},"PM4_PREFIX_PACKET_CHANGED",nullptr,DirectCpuStatus::CoherenceUnavailable);return "PM4_PREFIX_PACKET_CHANGED"; }
  if(current.width==sizeof(uint32_t)) std::atomic_ref<uint32_t>(*static_cast<uint32_t*>(current.canonical)).store(uint32_t(value()),std::memory_order_release);
  else std::atomic_ref<uint64_t>(*static_cast<uint64_t*>(current.canonical)).store(value(),std::memory_order_release);
  stored=true;return nullptr;
 };
 status=g_gpu_resources->WithPm4PrefixWrite(views,publish,m_retired);
 if(status!=DirectCpuStatus::Ready) { refuse("pm4_prefix.commit.renderer_return",status);return !stored && status==DirectCpuStatus::RetryAuthority ? status : DirectCpuStatus::CoherenceUnavailable; }
 return stored ? DirectCpuStatus::Ready : refuse("pm4_prefix.commit.effect_absent");
#else
 return GpuCodeRefuse("pm4_prefix.commit.compile_domain","none,none,none,none,none,none,none,none,none,none",{},nullptr,nullptr,DirectCpuStatus::UnsupportedDomain);
#endif
}
DirectCpuStatus PrepareDirectCpu(DirectCpuLease& lease,bool color_target) {
 if(!lease.m_record) return DirectCpuStatus::InvalidRange;
 if(lease.Access()==DirectCpuAccess::GpuResourceSpan) return DirectCpuStatus::UnsupportedDomain;
 if(lease.Access()==DirectCpuAccess::GpuSrtReadSpan && !g_gpu_resources) return GpuCodeRefuse("compute.srt.renderer_absent");
 const auto prepare=[&] {
  if(!g_gpu_resources) return DirectCpuStatus::Ready;
  const bool scalar_write=lease.Access()==DirectCpuAccess::Write32 || lease.Access()==DirectCpuAccess::Write64;
  // Never the scalar preparation beside live PM4.
  if(scalar_write && lease.m_record->shares_pm4_page) return GpuCodeRefuse("scalar_write.pm4_beside_entry","address,width",{lease.GuestAddress(),lease.Width()},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
  return g_gpu_resources->PrepareDirectCpuAccess(lease,color_target);
 };
 const auto status=prepare();
 lease.m_prepared=status==DirectCpuStatus::Ready;lease.m_gpu_write_completed=false;
 if(lease.m_prepared && lease.m_record->backing && Common::GuestMemory::base && Graphics::PerfStats::GuestComputeFlowEnabled()) {
  const auto access=lease.Access();
  if(access==DirectCpuAccess::GpuDrawWriteSpan || access==DirectCpuAccess::GpuWriteSpan)
   Graphics::PerfStats::GuestComputeFlow('P',lease.m_record->physical,lease.Width(),unsigned(DirectGpuResourceAccess::Write));
  else
   Graphics::PerfStats::GuestComputeFlow('A',lease.m_record->physical,lease.Width(),unsigned(access));
 }
 return status;
}
DirectCpuStatus WaitDirectCpuWriteCompletion(const DirectCpuLease& lease,const char* bounded_scope,std::chrono::steady_clock::time_point deadline) {
 const auto refuse=[&](const char* site,DirectCpuStatus status) { return lease.m_pm4_write ? GpuCodeRefuse(site,"pm4_write,prepared,none,none,none,none,none,none,none,none",{uint64_t(lease.m_pm4_write),uint64_t(lease.m_prepared)},nullptr,nullptr,status) : status; };
 if(!lease.m_record || !lease.m_prepared || (lease.Access()!=DirectCpuAccess::GpuWriteSpan && lease.Access()!=DirectCpuAccess::GpuDrawWriteSpan && (lease.Access()!=DirectCpuAccess::Write64 || lease.Width()!=sizeof(uint64_t)) && (lease.Access()!=DirectCpuAccess::Write32 || lease.Width()!=sizeof(uint32_t)))) return refuse("pm4_prefix.completion.shape",DirectCpuStatus::InvalidRange);
 if(!g_gpu_resources) return refuse("pm4_prefix.completion.renderer_absent",DirectCpuStatus::CoherenceUnavailable);
 if(!Graphics::GuestGpu::IsGpuThread()) return refuse("pm4_prefix.completion.gpu_thread",DirectCpuStatus::CoherenceUnavailable);
 if(Graphics::CommandScheduler::InDeferredOperation()) return refuse("pm4_prefix.completion.deferred",DirectCpuStatus::CoherenceUnavailable);
 auto& scheduler=g_gpu_resources->GetCommandScheduler();
 if(!scheduler.Active()) return refuse("pm4_prefix.completion.inactive",DirectCpuStatus::CoherenceUnavailable);
 const bool scalar=lease.Access()==DirectCpuAccess::Write32 || lease.Access()==DirectCpuAccess::Write64;
 if(scalar && !bounded_scope && scheduler.TryReuseRetiredSharedQueue()) {
  if(std::chrono::steady_clock::now()>=deadline) return refuse("pm4_prefix.completion.gpu_retire_timeout",DirectCpuStatus::CoherenceUnavailable);
  if(Graphics::PerfStats::BindProfEnabled()) Graphics::PerfStats::Add(Graphics::PerfStats::Counter::GuestScalarRetirementReuses,1);
  lease.m_gpu_write_completed=true;
  return DirectCpuStatus::Ready;
 }
 // shortcut: scalar RELEASE blocks its CP until retirement; asynchronous publication needs an owned completion.
 const auto tick=scheduler.CurrentTick();
 // A PM4 scalar write keeps its packet deadline: an unretired tick, fence or priority operation refuses before the store.
 if(deadline!=std::chrono::steady_clock::time_point::max()) {
  if(!scheduler.FinishUntil(deadline)) return refuse("pm4_prefix.completion.gpu_retire_timeout",DirectCpuStatus::CoherenceUnavailable);
  // An unsubmitted tick (invalid command buffer) never signals: refuse instead of waiting in WaitRetired.
  if(!scheduler.GetMasterSemaphore().IsFree(tick)) return refuse("pm4_prefix.completion.tick_unsubmitted",DirectCpuStatus::CoherenceUnavailable);
  if(!scheduler.WaitFencesUntil(tick,deadline)) return refuse("pm4_prefix.completion.fence_timeout",DirectCpuStatus::CoherenceUnavailable);
  scheduler.WaitRetired(tick); // tick and its fences are already signaled: no wait left
  if(!scheduler.WaitPriorityOperationsUntil(tick,deadline)) return refuse("pm4_prefix.completion.priority_timeout",DirectCpuStatus::CoherenceUnavailable);
  // PopReady reaches only operations of retired ticks (<= tick): their priority and fence waits are now satisfied.
  scheduler.PopPendingOperations();
  lease.m_gpu_write_completed=true;
  return DirectCpuStatus::Ready;
 }
 // A guest draw scope bounds the same retirement with its deadline; other callers keep Finish.
 if(bounded_scope) { g_gpu_resources->WaitGuestScopeTick(tick,bounded_scope);scheduler.Wait(tick);scheduler.PopPendingOperations(); }
 else scheduler.Finish();
 scheduler.WaitRetired(tick);
 scheduler.WaitPriorityOperations(tick);
 lease.m_gpu_write_completed=true;
 return DirectCpuStatus::Ready;
}
DirectCpuStatus WaitDirectCpuDrawBatchCompletion(std::span<const DirectCpuLease* const> leases,const char* bounded_scope) {
 if(leases.empty() || std::ranges::any_of(leases,[](const auto* lease) {
    return !lease || !lease->m_prepared || lease->Access()!=DirectCpuAccess::GpuDrawWriteSpan;
 })) return DirectCpuStatus::InvalidRange;
 const auto status=WaitDirectCpuWriteCompletion(*leases.front(),bounded_scope);
 if(status==DirectCpuStatus::Ready) for(const auto* lease:leases) lease->m_gpu_write_completed=true;
 return status;
}
DirectCpuStatus ReadDirectCpu64(uint64_t address,uint64_t& value,bool cp_retry) {
 DirectCpuLease lease;
 auto status=AcquireDirectCpu(address,DirectCpuAccess::Read64,lease,nullptr,cp_retry);
 if(status!=DirectCpuStatus::Ready) return status;
 status=PrepareDirectCpu(lease);
 if(status==DirectCpuStatus::Ready) value=lease.Load64();
 return status;
}

DirectCpuStatus ReadDirectCpu32(uint64_t address,uint32_t& value,bool cp_retry) {
 DirectCpuLease lease;
 auto status=AcquireDirectCpu(address,DirectCpuAccess::Read32,lease,nullptr,cp_retry);
 if(status!=DirectCpuStatus::Ready) return status;
 status=PrepareDirectCpu(lease);
 if(status==DirectCpuStatus::Ready) value=lease.Load32();
 return status;
}

struct DirectCpuSrtReadSet::GpuState {
 DirectCpuRetainedSet retained{GpuCodeTableLimit};
 std::vector<uint32_t> comparison;
 std::shared_ptr<GpuCodePreparation> preparation;
 std::chrono::steady_clock::time_point deadline;
#if defined(KYTY_FEX_GUEST)
 Loader::FexGuest::GpuCodeAuthority authority;
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
 bool cpu_fixture=false;
#endif
 explicit GpuState(std::chrono::steady_clock::time_point until):deadline(until) { comparison.resize(65536); }
 void Release() noexcept {
#if defined(KYTY_FEX_GUEST)
  authority.Release();
#endif
  if(preparation) { preparation->EndCopy();preparation->Cancel(GpuCodePreparation::CancelReason::SnapshotComplete); }
 }
 ~GpuState() { Release(); }
 DirectCpuStatus Check() {
#if defined(KYTY_FEX_GUEST)
  if(!authority.Held() || std::chrono::steady_clock::now()>=deadline) return GpuCodeRefuse("compute.srt.authority_or_deadline","none",{},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
#if defined(KYTY_FEX_TEST_HOOKS)
  if(cpu_fixture) return !g_gpu_resources ? DirectCpuStatus::Ready : DirectCpuStatus::UnsupportedDomain;
#endif
  if(!preparation || preparation->consumer!=this || preparation->phase!=GpuCodePreparation::Phase::Ready || !preparation->copying.load(std::memory_order_acquire)) return GpuCodeRefuse("compute.srt.preparation_owner");
  return preparation->Check(std::chrono::steady_clock::now());
#else
  return DirectCpuStatus::UnsupportedDomain;
#endif
 }
 DirectCpuStatus AcquireAuthority(bool retry_at_packet_boundary) {
#if defined(KYTY_FEX_GUEST)
  GpuCodeRefusal attempt{};DirectCpuStatus status;
  {
   GpuCodeRefusalScope scope(attempt);
   // A suspended compute packet lets the GPU worker service commands before retrying the same request.
   status=retry_at_packet_boundary ? authority.TryAcquire(deadline) : authority.AcquireUntil(deadline);
  }
  if(status==DirectCpuStatus::Ready) return status;
  Release();
  return attempt.site && attempt.status==status ? GpuCodeRefuse(attempt.site,attempt.fields,attempt.details,attempt.literal,attempt.inventory_branch,status) : GpuCodeRefuse("compute.srt.authority_return","status",{uint64_t(status)},nullptr,nullptr,status);
#else
  return DirectCpuStatus::UnsupportedDomain;
#endif
 }
};
DirectCpuSrtReadSet::DirectCpuSrtReadSet()=default;
DirectCpuSrtReadSet::~DirectCpuSrtReadSet() { if(m_gpu) m_gpu->Release(); }
DirectCpuStatus DirectCpuSrtReadSet::BeginGpuRead(std::chrono::steady_clock::time_point deadline,bool retry_at_packet_boundary) {
 if(m_status!=DirectCpuStatus::Ready || m_sealed || m_gpu || !m_reads.empty()) return m_status=DirectCpuStatus::UnsupportedDomain;
#if defined(KYTY_FEX_GUEST)
 const auto now=std::chrono::steady_clock::now();
 if(deadline<=now || deadline-now>GuestStallLimit || !g_gpu_resources) return m_status=GpuCodeRefuse("compute.srt.begin_domain");
 m_gpu=std::make_unique<GpuState>(deadline);
 m_gpu->preparation=std::make_shared<GpuCodePreparation>();m_gpu->preparation->deadline=deadline;m_gpu->preparation->consumer=m_gpu.get();
 for(;;) {
  GpuCodeRefusal attempt{};
  { GpuCodeRefusalScope scope(attempt);m_status=TryGpuCodeAdmission(m_gpu->preparation); }
  if(m_status==DirectCpuStatus::Ready) break;
  const bool fault_needs_cp=retry_at_packet_boundary && attempt.site && std::string_view(attempt.site)=="renderer.published_writer";
  if(m_status!=DirectCpuStatus::RetryAuthority || fault_needs_cp || std::chrono::steady_clock::now()>=deadline) {
   m_gpu->Release();
   return attempt.site && attempt.status==m_status ? GpuCodeRefuse(attempt.site,attempt.fields,attempt.details,attempt.literal,attempt.inventory_branch,m_status) : GpuCodeRefuse("compute.srt.scheduler_return","status",{uint64_t(m_status)},nullptr,nullptr,m_status);
  }
  std::this_thread::yield();
 }
 m_status=m_gpu->preparation->BeginCopy(std::chrono::steady_clock::now());
 if(m_status==DirectCpuStatus::Ready) m_status=m_gpu->AcquireAuthority(retry_at_packet_boundary);
 if(m_status!=DirectCpuStatus::Ready) m_gpu->Release();
 return m_status;
#else
 return m_status=DirectCpuStatus::UnsupportedDomain;
#endif
}
#if defined(KYTY_FEX_TEST_HOOKS)
DirectCpuStatus DirectCpuSrtReadSet::BeginGpuReadForTest(std::chrono::steady_clock::time_point deadline,bool retry_at_packet_boundary) {
 if(m_status!=DirectCpuStatus::Ready || m_sealed || m_gpu || !m_reads.empty() || g_gpu_resources) return m_status=DirectCpuStatus::UnsupportedDomain;
#if defined(KYTY_FEX_GUEST)
 if(deadline-std::chrono::steady_clock::now()>GuestStallLimit) return m_status=DirectCpuStatus::UnsupportedDomain;
 m_gpu=std::make_unique<GpuState>(deadline);m_gpu->cpu_fixture=true;
 return m_status=m_gpu->AcquireAuthority(retry_at_packet_boundary);
#else
 return m_status=DirectCpuStatus::UnsupportedDomain;
#endif
}
#endif
bool DirectCpuSrtReadSet::Read(uint64_t address,std::span<uint32_t> destination) {
 const auto invalid=[&](DirectCpuStatus status) { m_status=status;if(m_gpu) m_gpu->Release();return false; };
 if(m_status!=DirectCpuStatus::Ready) return false;
 if(m_sealed) return invalid(DirectCpuStatus::UnsupportedDomain);
 if(destination.empty() || destination.size()>DirectCpuReadSpanLimit/sizeof(uint32_t) || address==0 || address%sizeof(uint32_t)!=0 || !Common::GuestMemory::Valid(address,destination.size_bytes())) return invalid(DirectCpuStatus::InvalidRange);
 const uint64_t page=Graphics::TRACKER_PAGE_SIZE,start=address-address%page,end=address+destination.size_bytes(),tail=(page-end%page)%page;
 if(tail>UINT64_MAX-end) return invalid(DirectCpuStatus::InvalidRange);
 // Charge each retained virtual page once; every read still acquires, copies and seals its own lease.
 uint64_t retained=0;
 for(uint64_t at=start;at<end+tail;at+=page) {
  if(std::none_of(m_reads.begin(),m_reads.end(),[at](const auto& read) { const auto& held=*read.lease.m_record;return at>=held.storage_address && at-held.storage_address<held.storage_size; })) retained+=page;
 }
 if(m_reads.size()>=8192u || destination.size()>65536u-m_words || retained>DirectCpuReadSpanLimit-m_retained) {
  GpuCodeRefuse("compute.srt.read_budget","address,width,reads,words,retained,next_retained,retained_limit,word_limit,read_limit,gpu",{address,destination.size_bytes(),m_reads.size(),m_words,m_retained,retained,DirectCpuReadSpanLimit,65536u,8192u,uint64_t(bool(m_gpu))});
  return invalid(DirectCpuStatus::UnsupportedDomain);
 }
 if(m_gpu) {
#if defined(KYTY_FEX_GUEST)
  const auto failed=[&] { m_gpu->Release();GpuCodeRefuse("compute.srt.read_return","address,width,status",{address,destination.size_bytes(),uint64_t(m_status)},nullptr,nullptr,m_status);return false; };
  m_status=m_gpu->Check();if(m_status!=DirectCpuStatus::Ready) return failed();
  m_reads.emplace_back();auto& observed=m_reads.back();
  m_status=DirectCpuLease::Acquire(address,destination.size_bytes(),DirectCpuAccess::GpuSrtReadSpan,observed.lease,nullptr,&m_gpu->retained);
  if(m_status!=DirectCpuStatus::Ready) return failed();
  if(!m_gpu->authority.Allows(observed.lease.Aliases())) { m_status=DirectCpuStatus::UnsupportedDomain;return failed(); }
#if defined(KYTY_FEX_TEST_HOOKS)
  if(!m_gpu->cpu_fixture)
#endif
  m_status=PrepareDirectCpu(observed.lease);
  if(m_status!=DirectCpuStatus::Ready) return failed();
  observed.words.resize(destination.size());
  m_status=g_guest_address_space->CopyGpuCodeBacking(observed.lease.m_record->physical,observed.words,observed.lease.m_record->backing);
  if(m_status==DirectCpuStatus::Ready) m_status=m_gpu->Check();
  if(m_status!=DirectCpuStatus::Ready) return failed();
  std::copy(observed.words.begin(),observed.words.end(),destination.begin());m_retained+=retained;m_words+=destination.size();return true;
#else
  m_status=DirectCpuStatus::UnsupportedDomain;return false;
#endif
 }
 ReadSpan observed;
 m_status=DirectCpuLease::Acquire(address,destination.size_bytes(),DirectCpuAccess::SrtReadSpan,observed.lease);
 if(m_status!=DirectCpuStatus::Ready) return false;
 m_status=PrepareDirectCpu(observed.lease);
 if(m_status!=DirectCpuStatus::Ready) return false;
 observed.words.resize(destination.size());
 m_status=observed.lease.CopyReadSpan(observed.words);
 if(m_status!=DirectCpuStatus::Ready) return false;
 m_reads.push_back(std::move(observed));
 std::copy(m_reads.back().words.begin(),m_reads.back().words.end(),destination.begin());
 m_retained+=retained;m_words+=destination.size();
 return true;
}
DirectCpuStatus DirectCpuSrtReadSet::Seal() {
 if(m_status!=DirectCpuStatus::Ready || m_sealed) return m_status;
 if(m_gpu) {
#if defined(KYTY_FEX_GUEST)
  m_status=m_gpu->Check();
  for(auto& read:m_reads) {
   if(m_status!=DirectCpuStatus::Ready) break;
   if(!m_gpu->authority.Allows(read.lease.Aliases())) { m_status=DirectCpuStatus::UnsupportedDomain;break; }
#if defined(KYTY_FEX_TEST_HOOKS)
   if(!m_gpu->cpu_fixture)
#endif
   m_status=PrepareDirectCpu(read.lease);
   if(m_status!=DirectCpuStatus::Ready) break;
   auto comparison=std::span(m_gpu->comparison).first(read.words.size());
   m_status=g_guest_address_space->CopyGpuCodeBacking(read.lease.m_record->physical,comparison,read.lease.m_record->backing);
   if(m_status==DirectCpuStatus::Ready && !std::equal(comparison.begin(),comparison.end(),read.words.begin())) m_status=GpuCodeRefuse("compute.srt.seal_changed","address,width",{read.lease.GuestAddress(),read.lease.Width()},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
   if(m_status==DirectCpuStatus::Ready) m_status=m_gpu->Check();
  }
  m_gpu->Release();m_sealed=m_status==DirectCpuStatus::Ready;
  if(!m_sealed) GpuCodeRefuse("compute.srt.seal_return","status",{uint64_t(m_status)},nullptr,nullptr,m_status);
  return m_status;
#else
  return m_status=DirectCpuStatus::UnsupportedDomain;
#endif
 }
 std::vector<DirectCpuReadProof> proofs;proofs.reserve(m_reads.size());
 for(auto& read:m_reads) {
  m_status=PrepareDirectCpu(read.lease);
  if(m_status!=DirectCpuStatus::Ready) return m_status;
  proofs.push_back({read.lease.m_record->physical,read.words,read.lease.Aliases()});
 }
 if(!g_guest_address_space || !g_guest_address_space->CompareReadOnlyBacking(proofs)) m_status=DirectCpuStatus::CoherenceUnavailable;
 m_sealed=m_status==DirectCpuStatus::Ready;
 return m_status;
}
