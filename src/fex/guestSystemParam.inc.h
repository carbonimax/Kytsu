// SPDX-License-Identifier: GPL-2.0-only
// Included in FexGuest's private namespace; only the named int(int,int*) contract uses this copy.
#if defined(KYTY_FEX_GUEST)
const char* SaveMemorySetupCall(const Import& import,SysvCall& call) {
 Libs::SaveData::SaveDataMemorySetup2 setup {};
 Libs::SaveData::SaveDataParam param {};
 Libs::SaveData::SaveDataMemorySetupResult result {};
 const auto read=[](uint64_t address,void* output,size_t size) { uint64_t host=0; mach_vm_size_t copied=0; return HlePointer(address,size,false,&host) && GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(output),&copied)==KERN_SUCCESS && copied==size; };
 if(call.gp[0]!=0 && !read(call.gp[0],&setup,sizeof(setup))) return "SAVE_SETUP_MEMORY";
 if(setup.init_param && (setup.option & 1u)) {
  if(!read(reinterpret_cast<uint64_t>(setup.init_param),&param,sizeof(param))) return "SAVE_SETUP_PARAM_MEMORY";
  setup.init_param=&param;
 } else setup.init_param=nullptr;
 setup.init_icon=nullptr; // Native setup does not read or retain the icon.
 uint64_t output=0;
 if(call.gp[1]!=0 && !HlePointer(call.gp[1],sizeof(result),true,&output)) return "SAVE_SETUP_RESULT_MEMORY";
 SysvCall native=call; native.memory_base=0; native.guest_args=false;
 native.gp[0]=call.gp[0] ? reinterpret_cast<uint64_t>(&setup) : 0;
 native.gp[1]=call.gp[1] ? reinterpret_cast<uint64_t>(&result) : 0;
 reinterpret_cast<HleAdapterFn>(import.adapter)(import.host_function,&native);
 call.rax=native.rax; call.unsupported=native.unsupported;
 if(output && int32_t(native.rax)==0 && GuestMachWrite(output,reinterpret_cast<vm_offset_t>(&result),sizeof(result))!=KERN_SUCCESS) return "SAVE_SETUP_RESULT_COPY";
 return nullptr;
}
const char* SystemStatusCall(const Import& import,SysvCall& call) {
 Libs::SystemService::SystemServiceStatus value {};
 uint64_t host=0;
 if(call.gp[0]!=0 && !HlePointer(call.gp[0],sizeof(value),true,&host)) return "SYSTEM_STATUS_MEMORY";
 SysvCall native=call;
 native.memory_base=0; native.guest_args=false;
 native.gp[0]=call.gp[0]==0 ? 0 : reinterpret_cast<uint64_t>(&value);
 reinterpret_cast<HleAdapterFn>(import.adapter)(import.host_function,&native);
 call.rax=native.rax; call.unsupported=native.unsupported;
 if(call.gp[0]!=0 && int32_t(native.rax)==0 && GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&value),sizeof(value))!=KERN_SUCCESS) return "SYSTEM_STATUS_COPY";
 return nullptr;
}
const char* SystemParamCall(const Import& import,SysvCall& call) {
 static_assert(sizeof(int)==4);
 uint64_t host=0;
 if(call.gp[1]!=0 && !HlePointer(call.gp[1],4,true,&host)) return "PARAM_MEMORY";
 int value=0;
 SysvCall native=call;
 native.memory_base=0; native.guest_args=false;
 native.gp[1]=call.gp[1]==0 ? 0 : reinterpret_cast<uint64_t>(&value);
 reinterpret_cast<HleAdapterFn>(import.adapter)(import.host_function,&native);
 call.rax=native.rax;
 call.unsupported=native.unsupported;
 if(call.gp[1]!=0 && int32_t(native.rax)==0) {
  // Kernel copy handles disappearing mappings safely; a racing remap can still permit a partial write.
  if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&value),4)!=KERN_SUCCESS) return "PARAM_COPY";
 }
 return nullptr;
}
#endif
