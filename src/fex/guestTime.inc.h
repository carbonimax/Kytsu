// SPDX-License-Identifier: GPL-2.0-only
// Included in FexGuest's private namespace; only the named int64_t(int64_t*) contract uses this copy.
#if defined(KYTY_FEX_GUEST)
const char* TimeCall(const Import& import,SysvCall& call) {
 static_assert(sizeof(int64_t)==8);
 uint64_t host=0;
 if(call.gp[0]!=0 && !HlePointer(call.gp[0],8,true,&host)) return "TIME_MEMORY";
 int64_t value=0;
 SysvCall native=call;
 native.memory_base=0; native.guest_args=false;
 native.gp[0]=call.gp[0]==0 ? 0 : reinterpret_cast<uint64_t>(&value);
 reinterpret_cast<HleAdapterFn>(import.adapter)(import.host_function,&native);
 call.rax=native.rax;
 call.unsupported=native.unsupported;
 if(call.gp[0]!=0) {
  // time writes its single sample even for -1; a racing remap can still permit a partial kernel copy.
  if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&value),8)!=KERN_SUCCESS) return "TIME_COPY";
 }
 return nullptr;
}
#endif
