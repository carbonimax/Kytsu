// SPDX-License-Identifier: GPL-2.0-only
// Included in FexGuest's private namespace; no guest pointer survives this call.
#if defined(KYTY_FEX_GUEST)
const char* PutsCall(SysvCall& call) {
 std::array<char,4096> copy {};
 for(size_t i=0;i<copy.size();++i) {
  uint64_t host=0;
  if(!Common::GuestMemory::Valid(call.gp[0],i+1) || !HlePointer(call.gp[0]+i,1,false,&host)) return "PUTS_MEMORY";
  mach_vm_size_t read=0;
  // Kernel copy fails safely if a validated mapping disappears before consumption.
  if(GuestMachRead(host,1,reinterpret_cast<mach_vm_address_t>(&copy[i]),&read)!=KERN_SUCCESS || read!=1) return "PUTS_MEMORY";
  if(copy[i]!=0) continue;
  Libs::VaContext context {};
  context.reg_save_area.gp[0]=reinterpret_cast<uint64_t>(copy.data());
  context.va_list.reg_save_area=&context.reg_save_area;
  context.va_list.fp_offset=offsetof(Libs::VaRegSave,fp);
  // Explicit host VaList preserves Kyty's formatter/sink without an x86 variadic ABI cast.
  SetSysvResult(&call,Libs::GetGuestVprintfFunc()("%s\n",&context.va_list));
  return nullptr;
 }
 return "PUTS_UNTERMINATED_LIMIT";
}
#endif
