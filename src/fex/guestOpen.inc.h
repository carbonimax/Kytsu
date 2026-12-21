// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
constexpr uint64_t NetErrnoOffset=20;
const char* ErrnoStorage(uint64_t* host,uint64_t offset=16) {
 if(g->errno_mapping==0) {
  if(g->options.alloc_guest==nullptr || g->options.free_guest==nullptr) return "ERRNO_LIFECYCLE";
#if defined(KYTY_FEX_GUEST)
  // Allocated and published in one memory transaction, which a concurrent semaphore inventory also holds.
  // Test points: 4 before taking the transaction, 5 once the page is published inside it.
  SemaPoint(4,0,0);
#if defined(KYTY_FEX_GUEST)
   std::lock_guard registry(child_registry_mutex); // Keep the current inventory authoritative during a CP read without G.
#endif
  Libs::LibKernel::Memory::FiberMemoryGuard publication;
#if defined(KYTY_FEX_GUEST)
  const auto vm_before=Libs::LibKernel::Memory::VmGeneration();
#endif
#endif
  g->errno_mapping=g->options.alloc_guest(0x4000);
#if defined(KYTY_FEX_GUEST)
  PublishMappingGeneration(vm_before);
#endif
  if(g->errno_mapping==0) return "ERRNO_ALLOCATION";
#if defined(KYTY_FEX_GUEST)
  SemaPoint(5,0,0);
#endif
 }
 return HlePointerForOutput(g->errno_mapping+offset,4,true,host,RetainedOutput::Errno) ? nullptr : "ERRNO_MEMORY";
}
const char* OpenCall(const Import& import, SysvCall& call) {
 if(import.dbg_name=="LibKernel::get_error_addr") {
  if(!import.name.starts_with("9BcDykPmo1I[")) return "ERRNO_NID";
  uint64_t host=0; if(const char* error=ErrnoStorage(&host)) return error;
  call.rax=g->errno_mapping+16; return nullptr;
 }
 if(!import.name.starts_with("6c3rCVE-fTU[")) return "OPEN_NID";
 std::array<char,4096> copy {};
 for(size_t i=0;i<copy.size();++i) {
  uint64_t host=0; mach_vm_size_t read=0;
  if(!Common::GuestMemory::Valid(call.gp[0],i+1) || !HlePointer(call.gp[0]+i,1,false,&host) || GuestMachRead(host,1,reinterpret_cast<mach_vm_address_t>(&copy[i]),&read)!=KERN_SUCCESS || read!=1) { Trace("OPEN_REFUSED reason=OPEN_MEMORY guest=%llx prefix=%.*s complete=0",(unsigned long long)call.gp[0],int(i),copy.data()); return "OPEN_MEMORY"; }
  if(copy[i]!=0) continue;
  const int32_t flags=int32_t(call.gp[1]);
#if defined(KYTY_FEX_GUEST)
  const bool fiber_active=g->active_fiber_guest || Libs::Fiber::HasActiveContext();
#elif defined(KYTY_FEX_GUEST)
  const bool fiber_active=Libs::Fiber::HasActiveContext();
#else
  constexpr bool fiber_active=false;
#endif
  // Validate errno storage before opening; a mapping race later is a named stop.
  uint64_t error_host=0; if(const char* error=ErrnoStorage(&error_host)) return error;
  const auto result=Libs::LibKernel::FileSystem::OpenReadOnly(copy.data(),flags,fiber_active,true);
  if(result.refusal!=nullptr) return result.refusal;
  if(result.descriptor<0 && GuestMachWrite(error_host,reinterpret_cast<vm_offset_t>(&result.error),4,RetainedOutput::Errno)!=KERN_SUCCESS) return "ERRNO_COPY";
  SetSysvResult(&call,result.descriptor);
  return nullptr;
 }
 Trace("OPEN_REFUSED reason=OPEN_UNTERMINATED_LIMIT guest=%llx prefix=%.*s complete=0",(unsigned long long)call.gp[0],int(copy.size()),copy.data());
 return "OPEN_UNTERMINATED_LIMIT";
}
#if defined(KYTY_FEX_GUEST)
// interval_known: passed to HlePointerForOutput (the mapping walk only is skipped).
const char* ValidateDirectoryOutput(uint64_t out,uint64_t rsp,uint64_t size,uint64_t alignment,uint64_t* host,bool allow_gpu_watch=true,bool interval_known=false) {
 namespace M=Libs::LibKernel::Memory;
 if(g->active_fiber_guest || Libs::Fiber::HasActiveContext()) return "KERNEL_DIRECTORY_FIBER";
 if(out%alignment!=0 || !HlePointerForOutput(out,size,true,host,RetainedOutput::Foreign,allow_gpu_watch,interval_known)) return "KERNEL_DIRECTORY_OUTPUT";
 const M::FiberProtectedRange cell{rsp,8,"hle_return_cell"};
 if(const char* error=M::CheckFiberRanges(out,size,&cell,1)) return error;
 return InventorySetFlip(out,size,PthreadCurrentToken(),0);
}
const char* CopyDirectoryOutput(uint64_t out,uint64_t rsp,const void* data,uint64_t size,uint64_t alignment,const Libs::LibKernel::FileSystem::KernelResult* save=nullptr,uint64_t generation=0) {
 namespace M=Libs::LibKernel::Memory;
 const char* vm=nullptr;
 return RetryVmPending(vm,[&]() -> const char* {
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
  if(save && !M::VmRangeUnchanged(generation,out,size,&vm)) return "KERNEL_SAVE_OUTPUT_CHANGED";
  uint64_t host=0;
  if(const char* error=ValidateDirectoryOutput(out,rsp,size,alignment,&host)) return error;
  if(!M::CpuDestination(out,host,size)) return "KERNEL_DIRECTORY_OUTPUT_COPY";
  if(save && !save->SaveRootCurrent()) return "KERNEL_SAVE_ROOT_RETIRED";
  if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(data),mach_msg_type_number_t(size))!=KERN_SUCCESS) return "KERNEL_DIRECTORY_OUTPUT_COPY";
  return nullptr;
 });
}
#endif
#endif
