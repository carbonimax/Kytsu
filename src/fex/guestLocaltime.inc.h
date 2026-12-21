// SPDX-License-Identifier: GPL-2.0-only
// Included in FexGuest's private namespace; State owns the implicit buffer per guest thread.
#if defined(KYTY_FEX_GUEST)
const char* LocaltimeCall(SysvCall& call) {
 static_assert(sizeof(std::time_t)==8 && std::numeric_limits<std::time_t>::is_signed && sizeof(int)==4);
 call.rax=0;
 if(call.gp[0]==0) return nullptr;
 uint64_t host=0;
 if(!HlePointer(call.gp[0],8,false,&host)) return "LOCALTIME_INPUT_MEMORY";
 int64_t value=0; mach_vm_size_t copied=0;
 if(GuestMachRead(host,8,reinterpret_cast<mach_vm_address_t>(&value),&copied)!=KERN_SUCCESS || copied!=8) return "LOCALTIME_INPUT_COPY";
 // Match native x86's host timezone; SystemService ID4/ID5 remain independently fixed.
 const auto timestamp=static_cast<std::time_t>(value);
 std::tm converted {};
 if(localtime_r(&timestamp,&converted)==nullptr) return nullptr;
 const Libs::LibC::GuestTm result {converted.tm_sec,converted.tm_min,converted.tm_hour,converted.tm_mday,converted.tm_mon,converted.tm_year,converted.tm_wday,converted.tm_yday,converted.tm_isdst};
 if(g->localtime_mapping==0) {
  if(g->options.free_guest==nullptr) return "LOCALTIME_STORAGE_LIFECYCLE";
#if defined(KYTY_FEX_GUEST)
  // Allocated and published in one memory transaction, which a concurrent semaphore inventory also holds.
#if defined(KYTY_FEX_GUEST)
   std::lock_guard registry(child_registry_mutex); // Keep the current inventory authoritative during a CP read without G.
#endif
  Libs::LibKernel::Memory::FiberMemoryGuard publication;
#endif
  g->localtime_mapping=g->options.alloc_guest(0x4000);
  if(g->localtime_mapping==0) return "LOCALTIME_STORAGE_ALLOCATION";
 }
 const auto guest=g->localtime_mapping+16;
 if(!HlePointerForOutput(guest,sizeof(result),true,&host,RetainedOutput::Localtime)) return "LOCALTIME_BUFFER_MEMORY";
 // Mapping races remain a named failure; no atomicity or guest errno is promised.
 if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&result),sizeof(result),RetainedOutput::Localtime)!=KERN_SUCCESS) return "LOCALTIME_BUFFER_COPY";
 call.rax=guest;
 return nullptr;
}
// Same State page as localtime. Offset 64 keeps the 36-byte gmtime slot clear of localtime's slot at offset 16.
const char* GmtimeCall(SysvCall& call) {
 static_assert(sizeof(std::time_t)==8 && std::numeric_limits<std::time_t>::is_signed && sizeof(int)==4);
 call.rax=0;
 if(call.gp[0]==0) return nullptr;
 uint64_t host=0;
 if(!HlePointer(call.gp[0],8,false,&host)) return "LIBC_GMTIME_INPUT_MEMORY";
 int64_t value=0; mach_vm_size_t copied=0;
 if(GuestMachRead(host,8,reinterpret_cast<mach_vm_address_t>(&value),&copied)!=KERN_SUCCESS || copied!=8) return "LIBC_GMTIME_INPUT_COPY";
 const auto timestamp=static_cast<std::time_t>(value);
 std::tm converted {};
 if(gmtime_r(&timestamp,&converted)==nullptr) return nullptr;
 const Libs::LibC::GuestTm result {converted.tm_sec,converted.tm_min,converted.tm_hour,converted.tm_mday,converted.tm_mon,converted.tm_year,converted.tm_wday,converted.tm_yday,converted.tm_isdst};
 if(g->localtime_mapping==0) {
  if(g->options.free_guest==nullptr) return "LIBC_GMTIME_STORAGE_LIFECYCLE";
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_GUEST)
   std::lock_guard registry(child_registry_mutex);
#endif
  Libs::LibKernel::Memory::FiberMemoryGuard publication;
#endif
  g->localtime_mapping=g->options.alloc_guest(0x4000);
  if(g->localtime_mapping==0) return "LIBC_GMTIME_STORAGE_ALLOCATION";
 }
 constexpr uint64_t kGmtimeSlot=64;
 static_assert(kGmtimeSlot>=16+sizeof(Libs::LibC::GuestTm));
 const auto guest=g->localtime_mapping+kGmtimeSlot;
 if(!HlePointerForOutput(guest,sizeof(result),true,&host,RetainedOutput::Localtime)) return "LIBC_GMTIME_BUFFER_MEMORY";
 if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(&result),sizeof(result),RetainedOutput::Localtime)!=KERN_SUCCESS) return "LIBC_GMTIME_BUFFER_COPY";
 call.rax=guest;
 return nullptr;
}
#endif
