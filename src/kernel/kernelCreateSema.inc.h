// SPDX-License-Identifier: GPL-2.0-only
// Validation and the eight-byte commit retain the existing recursive memory mutex.
#if defined(KYTY_FEX_GUEST)
// Guest-domain, ownership and host-rights checks shared by the eight-byte Create commit and the four-byte copies.
static bool SemaDomain(uint64_t p,uint64_t n) { return p!=0 && p<Common::GuestMemory::Domain && n!=0 && n<=Common::GuestMemory::Domain-p; }
static bool SemaOwned(uint64_t p,uint64_t n,std::vector<VirtualRanges::Range>* ranges) { return SemaDomain(p,n) && g_guest_address_space && g_virtual_ranges && g_guest_address_space->Owns(p,n) && g_virtual_ranges->QuerySpan(p,n,ranges) && std::all_of(ranges->begin(),ranges->end(),[](const auto& r) { return IsCommittedRangeType(r.type); }); }
static bool SemaHostRights(uint64_t host,uint64_t n,int rights) {
 const uint64_t end=host+n;
 for(uint64_t cursor=host;cursor<end;) {
  mach_vm_address_t a=cursor; mach_vm_size_t extent=0; vm_region_basic_info_data_64_t info {}; mach_msg_type_number_t entries=VM_REGION_BASIC_INFO_COUNT_64; mach_port_t port=MACH_PORT_NULL;
  const auto rc=mach_vm_region(mach_task_self(),&a,&extent,VM_REGION_BASIC_INFO_64,reinterpret_cast<vm_region_info_t>(&info),&entries,&port);
  if(port!=MACH_PORT_NULL) mach_port_deallocate(mach_task_self(),port);
  if(rc!=KERN_SUCCESS || a>cursor || extent==0 || extent>UINT64_MAX-a || a+extent<=cursor || (info.protection & rights)!=rights) return false;
  cursor=std::min(end,a+extent);
 }
 return true;
}
static bool SemaRead(uint64_t host,void* bytes,uint64_t n) { mach_vm_size_t got=0; return SemaHostRights(host,n,VM_PROT_READ) && mach_vm_read_overwrite(mach_task_self(),host,n,reinterpret_cast<mach_vm_address_t>(bytes),&got)==KERN_SUCCESS && got==n; }
const char* CreateKernelSema(const uint64_t* args,uint64_t rsp,KernelSemaObject* object,bool (*is_code)(uint64_t,uint64_t),int32_t* result,const FiberProtectedRange* protected_ranges,size_t count) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 struct ErrnoRestore { int saved=errno; ~ErrnoRestore() { errno=saved; } } restore_errno;
 using Ranges=std::vector<VirtualRanges::Range>;
 const uint64_t out=args[0],name=args[1];
 const auto domain=SemaDomain;
 const auto owned=SemaOwned;
 const auto host_rights=SemaHostRights;
 const auto read=SemaRead;
 const auto write=[&](uint64_t host,const void* bytes) { return host_rights(host,8,VM_PROT_READ | VM_PROT_WRITE) && mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(bytes),8)==KERN_SUCCESS; };
 if(!domain(out,8)) return "OUTPUT_DOMAIN";
 if((out & 7)!=0) return "OUTPUT_ALIGNMENT";
 Ranges destination,execution;
 VirtualRanges::Range stack;
 if(!g_virtual_ranges || !g_virtual_ranges->Query(rsp,0,&stack) || !owned(stack.start,stack.size,&execution)) return "CHILD_STATE_REFUSED";
 const auto overlap=[](const Ranges& a,const Ranges& b) {
  for(const auto& x:a) for(const auto& y:b) {
   if(x.start<y.start+y.size && y.start<x.start+x.size) return true;
   if(x.type==VirtualRangeType::Direct && y.type==VirtualRangeType::Direct && x.offset<y.offset+y.size && y.offset<x.offset+x.size) return true;
  }
  return false;
 };
 const size_t source_count=count!=0 && std::string_view(protected_ranges[count-1].resource)=="main_stack" ? count-1 : count;
 // A caller on its own stack may name a live local there: above its return address, so no frame below is touched.
 bool own_local=false;
 if(source_count!=count) { const auto& s=protected_ranges[source_count]; own_local=rsp>=s.address && rsp-s.address<s.size && out>=rsp+8 && out-s.address<=s.size-8; }
 const auto validate=[&]()->const char* {
  if(const char* error=CheckFiberRanges(out,8,protected_ranges,own_local ? source_count : count)) return std::string_view(error)=="CHILD_RANGE_REFUSED" ? "CHILD_RANGE_REFUSED" : "CHILD_STATE_REFUSED";
  if(!owned(out,8,&destination)) return "OUTPUT_OWNERSHIP";
  // Only a plain stack mapping: any other type there could alias bytes that the address order does not separate.
  if(own_local ? !std::all_of(destination.begin(),destination.end(),[](const auto& r) { return r.type==VirtualRangeType::Stack; }) : overlap(destination,execution)) return "CHILD_RANGE_REFUSED";
  for(const auto& r:destination) {
   if((r.protection & PROT_CPU_EXEC)!=0 || is_code(r.start,r.size)) return "CODE_ALIAS_REFUSED";
   if((r.protection & PROT_CPU_WRITE)==0) return "OUTPUT_PROTECTION";
   if(r.type==VirtualRangeType::Direct) for(const auto& alias:g_physical_memory->FindMappings(r.offset,r.size)) if((alias.protection & PROT_CPU_EXEC)!=0 || is_code(alias.start,alias.size)) return "CODE_ALIAS_REFUSED";
  }
  return nullptr;
 };
 if(const char* error=validate()) return error;
 bool terminated=false;
 for(uint64_t i=0;i<object->name_limit;++i) {
  if(name>UINT64_MAX-i || !domain(name+i,1)) return "NAME_UNREADABLE";
  if(const char* error=CheckFiberRanges(name+i,1,protected_ranges,source_count)) return std::string_view(error)=="CHILD_RANGE_REFUSED" ? "CHILD_RANGE_REFUSED" : "CHILD_STATE_REFUSED";
  Ranges source;
  if(!owned(name+i,1,&source) || !std::all_of(source.begin(),source.end(),[](const auto& r) { return (r.protection & PROT_CPU_READ)!=0; })) return "NAME_UNREADABLE";
  if(g_gpu_resources!=nullptr) (void)g_gpu_resources->InvalidateMemory(name+i,1);
  if(!read(Common::GuestMemory::HostAddress(name+i,1),&object->name[i],1)) return "NAME_UNREADABLE";
  if(object->name[i]==0) { terminated=true; break; }
 }
 if(!terminated && object->name_limit!=object->name.size()) { *result=KERNEL_ERROR_ENAMETOOLONG; return nullptr; }
 if(!terminated) return "NAME_LIMIT";
 const auto out_host=Common::GuestMemory::HostAddress(out,8);
 if(g_gpu_resources!=nullptr) (void)g_gpu_resources->InvalidateMemory(out,8);
 if(!host_rights(out_host,8,VM_PROT_READ | VM_PROT_WRITE)) return "OUTPUT_PROTECTION";
 object->initial=object->current=int32_t(args[3]); object->maximum=int32_t(args[4]); object->fifo=uint32_t(args[2])==1;
 uint64_t before=0;
 if(!read(out_host,&before,8)) return "COMMIT_FAILED";
 if(const char* error=validate()) return error;
 unsigned fault=0;
 const bool written=write(out_host,&object->token);
 uint64_t verify=0;
 if(!written || fault!=0 || !read(out_host,&verify,8) || verify!=object->token) {
  const bool restored=fault!=2 && write(out_host,&before) && read(out_host,&verify,8) && verify==before;
  return restored ? "COMMIT_FAILED" : "ROLLBACK_FAILED";
 }
 *result=0;
 return nullptr;
}
#if defined(KYTY_FEX_GUEST)
// Four-byte timeout/number and eight-byte event-flag result copies with the guarantees of the Create output:
// aligned, owned and committed guest data, writable, never code nor a Direct alias of code, outside the resources of
// the other contexts. Validation and copy run in one short memory transaction, so no remap or protection change can
// fall between them; never held during a Wait.
static const char* CopyKernelSemaBytes(uint64_t address,void* value,uint64_t size,bool write,bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* protected_ranges,size_t count) {
 std::lock_guard<OperationMutex> lock(g_memory_operation_mutex);
 if(address%size!=0) return "OUTPUT_ALIGNMENT";
 if(is_code(address,size)) return "OUTPUT_CODE_REFUSED";
 std::vector<VirtualRanges::Range> target;
 if(!SemaOwned(address,size,&target)) return "OUTPUT_MEMORY";
 // Inside another context's resource, or an inventory that cannot be proven: refused either way.
 if(count!=0 && CheckFiberRanges(address,size,protected_ranges,count)!=nullptr) return "OUTPUT_CONTEXT_REFUSED";
 for(const auto& r:target) {
  if((r.protection & PROT_CPU_EXEC)!=0 || is_code(r.start,r.size)) return "OUTPUT_CODE_REFUSED";
  if((r.protection & PROT_CPU_READ)==0 || (r.protection & PROT_CPU_WRITE)==0) return "OUTPUT_MEMORY";
  if(r.type==VirtualRangeType::Direct) for(const auto& alias:g_physical_memory->FindMappings(r.offset,r.size)) if((alias.protection & PROT_CPU_EXEC)!=0 || is_code(alias.start,alias.size)) return "OUTPUT_ALIAS_REFUSED";
 }
 const auto host=Common::GuestMemory::HostAddress(address,size);
 if(g_gpu_resources!=nullptr) (void)g_gpu_resources->InvalidateMemory(address,size);
 if(!SemaHostRights(host,size,VM_PROT_READ | VM_PROT_WRITE)) return "OUTPUT_MEMORY";
 if(!write) return SemaRead(host,value,size) ? nullptr : "OUTPUT_MEMORY";
 return mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(value),mach_msg_type_number_t(size))==KERN_SUCCESS ? nullptr : "OUTPUT_MEMORY";
}
const char* CopyKernelSemaU32(uint64_t address,uint32_t* value,bool write,bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* protected_ranges,size_t count) {
 return CopyKernelSemaBytes(address,value,4,write,is_code,protected_ranges,count);
}
const char* CopyKernelSemaU64(uint64_t address,uint64_t* value,bool write,bool (*is_code)(uint64_t,uint64_t),const FiberProtectedRange* protected_ranges,size_t count) {
 return CopyKernelSemaBytes(address,value,8,write,is_code,protected_ranges,count);
}
#endif
#endif
