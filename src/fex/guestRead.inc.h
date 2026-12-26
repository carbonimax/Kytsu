// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
struct GuestDestination { uint64_t guest,count,rsp=0; CC_SHA256_CTX* digest=nullptr; uint64_t base=0; };
void PrepareRead(uint64_t offset,uint64_t count,void* context) {
 auto& dest=*static_cast<GuestDestination*>(context);
 dest.guest=offset<=UINT64_MAX-dest.base ? dest.base+offset : 0;
 dest.count=count;
}
const char* ReadDestination(const GuestDestination& dest,uint64_t* host) {
#if defined(KYTY_FEX_GUEST)
 if(dest.rsp) {
#if defined(KYTY_FEX_GUEST)
  // A read can be the principal's first inventoried output.
  if(!g->child && principal_stack_guest==0) {
   uint64_t stack=0,size=0;
   if(PthreadGuestStack(&stack,&size) && Common::GuestMemory::Valid(stack,size)) {
    principal_stack_guest=stack;
    principal_stack_size=size;
   }
  }
#endif
  return ValidateDirectoryOutput(dest.guest,dest.rsp,dest.count,1,host);
 }
#endif
 return HlePointer(dest.guest,dest.count,true,host) ? nullptr : "READ_MEMORY";
}
const char* ValidateRead(void* context) {
 const auto& dest=*static_cast<GuestDestination*>(context);
#if defined(KYTY_FEX_GUEST)
 std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
 std::optional<Libs::LibKernel::Memory::FiberMemoryGuard> memory;
 if(dest.rsp) { registry.lock(); memory.emplace(); }
#endif
 uint64_t host=0;
 return ReadDestination(dest,&host);
}
const char* CopyRead(const void* bytes,uint64_t size,void* context) {
 const auto& dest=*static_cast<GuestDestination*>(context);
#if defined(KYTY_FEX_GUEST)
 std::unique_lock<RegistryMutex> registry(child_registry_mutex,std::defer_lock);
 std::optional<Libs::LibKernel::Memory::FiberMemoryGuard> memory;
 if(dest.rsp) { registry.lock(); memory.emplace(); }
#endif
 uint64_t host=0;
 if(size!=dest.count) return "READ_COPY_COUNT";
 if(const char* error=ReadDestination(dest,&host)) return error;
 if(!Libs::LibKernel::Memory::CpuDestination(dest.guest,host,size)) return "READ_GPU_CONTEXT";
 if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(bytes),mach_msg_type_number_t(size))!=KERN_SUCCESS) return "READ_COPY_CHANGED";
 return nullptr;
}
const char* ReadCall(const Import& import,SysvCall& call,uint64_t rsp) {
 using namespace Libs::LibKernel;
 const bool kernel=import.dbg_name=="FileSystem::KernelRead";
 const bool posix_alias=import.name=="AqBioC2vF3I[Posix_v1][libkernel_v1.1][Func]";
 if(!kernel && !posix_alias && !import.name.starts_with("DRuBt2pvICk[")) return "READ_NID";
 const auto fd=int32_t(call.gp[0]);
 const uint64_t count=call.gp[2];
 uint64_t error_host=0;
 if(kernel && (fd<3 || call.gp[1]==0)) { SetSysvResult(&call,int64_t(fd<3 ? KERNEL_ERROR_EPERM : KERNEL_ERROR_EFAULT)); return nullptr; }
 if(call.gp[1]==0 && posix_alias) {
  if(const char* error=ErrnoStorage(&error_host)) return error;
  // POSIX read checks the buffer before the count, as the x86 wrapper: -1 and EFAULT.
  const int efault=Libs::Posix::POSIX_EFAULT;
  if(GuestMachWrite(error_host,reinterpret_cast<vm_offset_t>(&efault),4,RetainedOutput::Errno)!=KERN_SUCCESS) return "READ_ERRNO_COPY";
  SetSysvResult(&call,int64_t(-1));
  return nullptr;
 }
 if(!kernel) if(const char* error=ErrnoStorage(&error_host)) return error;
 GuestDestination destination{call.gp[1],count,rsp,nullptr,call.gp[1]};
#if defined(KYTY_FEX_GUEST)
 const bool fiber_active=g->active_fiber_guest || Libs::Fiber::HasActiveContext();
#else
 constexpr bool fiber_active=false;
#endif
 const auto result=FileSystem::ReadFex(fd,count,ValidateRead,CopyRead,&destination,nullptr,PrepareRead,fiber_active);
 if(result.refusal) return result.refusal;
 if(!kernel && result.bytes<0) {
  if(const char* error=ErrnoStorage(&error_host)) return error;
  if(GuestMachWrite(error_host,reinterpret_cast<vm_offset_t>(&result.error),4,RetainedOutput::Errno)!=KERN_SUCCESS) return "READ_ERRNO_COPY";
 }
 SetSysvResult(&call,kernel && result.bytes<0 ? int64_t(KERNEL_ERROR_UNKNOWN+result.error) : result.bytes);
 return nullptr;
}
#endif
