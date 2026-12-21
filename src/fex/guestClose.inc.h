// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
const char* CloseCall(const Import& import,SysvCall& call) {
 if(!import.name.starts_with("NNtFaKJbPt0[")) return "CLOSE_NID";
#if defined(KYTY_FEX_GUEST)
 const bool fiber_active=g->active_fiber_guest || Libs::Fiber::HasActiveContext();
#elif defined(KYTY_FEX_GUEST)
 const bool fiber_active=Libs::Fiber::HasActiveContext();
#else
 constexpr bool fiber_active=false;
#endif
 uint64_t error_host=0; if(const char* error=ErrnoStorage(&error_host)) return error;
 const auto result=Libs::LibKernel::FileSystem::CloseGuest(int32_t(call.gp[0]),fiber_active,true);
 if(result.refusal) return result.refusal;
 if(result.value<0) {
  // A late cell race is a named stop; retirement is never rolled back.
  if(ErrnoStorage(&error_host)) return "CLOSE_ERRNO_CHANGED";
  if(GuestMachWrite(error_host,reinterpret_cast<vm_offset_t>(&result.error),4,RetainedOutput::Errno)!=KERN_SUCCESS) return "CLOSE_ERRNO_COPY";
 }
 SetSysvResult(&call,result.value);
 return nullptr;
}
#endif
