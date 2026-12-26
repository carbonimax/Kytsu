// SPDX-License-Identifier: GPL-2.0-only
// Included in FexGuest's private namespace; only owned host data reaches VaArg_ptr.
#if defined(KYTY_FEX_GUEST)
bool PrintfRead(uint64_t address,void* destination,size_t size) {
 uint64_t host=0;
 if(!Common::GuestMemory::Valid(address,size) || !HlePointer(address,size,false,&host)) return false;
 mach_vm_size_t copied=0;
 return GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(destination),&copied)==KERN_SUCCESS && copied==size;
}
const char* PrintfString(uint64_t address,std::string& copy,size_t limit,bool precision) {
 if(address==0) return "PRINTF_STRING_NULL";
 for(size_t i=0;i<limit;++i) {
  char byte=0;
  if(!Common::GuestMemory::Valid(address,i+1) || !PrintfRead(address+i,&byte,1)) return "PRINTF_STRING_MEMORY";
  if(byte==0) return nullptr;
  copy.push_back(byte);
 }
 return precision ? nullptr : "PRINTF_STRING_LIMIT";
}
const char* PrintfCall(SysvCall& call) {
 constexpr size_t MaxArguments=64,MaxField=4096,MaxOutput=16384;
 if(call.incoming_al>8) return "PRINTF_AL_RANGE";
 std::string format;
 if(const char* error=PrintfString(call.gp[0],format,4096,false)) return error;
 alignas(16) Libs::VaContext context {};
 std::memcpy(context.reg_save_area.gp,call.gp,sizeof(call.gp));
 std::memcpy(context.reg_save_area.fp,call.xmm,sizeof(call.xmm));
 std::array<uint64_t,MaxArguments> overflow {};
 std::array<std::string,MaxArguments> strings;
 size_t count=0,gp=1,fp=0,stack=0,volume=0;
 const char* error=nullptr;
 auto argument=[&]() -> uint64_t* {
  if(count++==MaxArguments) { error="PRINTF_ARGUMENT_LIMIT"; return nullptr; }
  if(gp<6) return &context.reg_save_area.gp[gp++];
  if(!Common::GuestMemory::Valid(call.stack_args,(stack+1)*8) || !PrintfRead(call.stack_args+stack*8,&overflow[stack],8)) { error="PRINTF_STACK_MEMORY"; return nullptr; }
  return &overflow[stack++];
 };
 auto digit=[](char c) { return c>='0' && c<='9'; };
 for(size_t pos=0;pos<format.size();) {
  if(format[pos++]!='%') { if(++volume>MaxOutput) return "PRINTF_OUTPUT_LIMIT"; continue; }
  if(pos<format.size() && format[pos]=='%') { ++pos; if(++volume>MaxOutput) return "PRINTF_OUTPUT_LIMIT"; continue; }
  if(format.compare(pos,2,"lf")==0) {
   if(count++==MaxArguments) return "PRINTF_ARGUMENT_LIMIT";
   if(fp>=call.incoming_al) return "PRINTF_FP_REGISTER";
   double value=0;
   std::memcpy(&value,&context.reg_save_area.fp[fp++],sizeof(value));
   // Stay in the formatter's fixed-decimal path (sign, ten digits, point, six decimals).
   if(!(value>=-1e9 && value<=1e9)) return "PRINTF_FP_RANGE";
   pos+=2;
   volume+=18;
   if(volume>MaxOutput) return "PRINTF_OUTPUT_LIMIT";
   continue;
  }
  bool other_flags=false,zero_pad=false,left=false;
  while(pos<format.size() && std::string_view("-+ #0").find(format[pos])!=std::string_view::npos) { if(format[pos]=='#') return "PRINTF_ALTERNATE_FORM_CLOSED"; other_flags|=format[pos]!='-'; zero_pad|=format[pos]=='0'; left|=format[pos]=='-'; ++pos; }
  size_t width=0,precision=0;
  auto number=[&](size_t& value) {
   while(pos<format.size() && digit(format[pos])) { value=value*10+size_t(format[pos++]-'0'); if(value>MaxField) return false; }
   return true;
  };
  if(pos<format.size() && format[pos]=='*') {
   ++pos; auto* value=argument(); if(value==nullptr) return error;
   const int64_t signed_width=int32_t(*value);
   left|=signed_width<0; width=size_t(signed_width<0 ? -signed_width : signed_width);
   if(width>MaxField) return "PRINTF_WIDTH_LIMIT";
  } else if(!number(width)) return "PRINTF_WIDTH_LIMIT";
  bool has_precision=false;
  if(pos<format.size() && format[pos]=='.') {
   has_precision=true; ++pos;
   if(pos<format.size() && format[pos]=='*') {
    ++pos; auto* value=argument(); if(value==nullptr) return error;
    const int32_t signed_precision=int32_t(*value);
    has_precision=signed_precision>=0; precision=has_precision ? size_t(signed_precision) : 0;
    if(precision>MaxField) return "PRINTF_PRECISION_LIMIT";
   } else if(!number(precision)) return "PRINTF_PRECISION_LIMIT";
  }
  std::string length;
  if(pos<format.size() && std::string_view("hljzt").find(format[pos])!=std::string_view::npos) {
   length+=format[pos++];
   if(pos<format.size() && (length=="h" || length=="l") && format[pos]==length[0]) length+=format[pos++];
  }
  if(pos==format.size()) return "PRINTF_FORMAT_INCOMPLETE";
  const char conversion=format[pos++];
  if(std::string_view("diuoxXcs").find(conversion)==std::string_view::npos) return "PRINTF_CONVERSION_CLOSED";
  const bool integer=conversion!='c' && conversion!='s';
  if(!integer && (!length.empty() || other_flags || (conversion=='c' && has_precision))) return "PRINTF_FORMAT_FLAGS";
  if(integer && has_precision && precision>29) return "PRINTF_PRECISION_LIMIT";
  // The existing integer formatter has a 32-byte reverse buffer; reserve sign/hash space.
  if(integer && ((zero_pad && width>29) || (left && has_precision))) return "PRINTF_INTEGER_FIELD_LIMIT";
  auto* value=argument(); if(value==nullptr) return error;
  size_t bound=integer ? 67 : 1;
  if(conversion=='c' && uint8_t(*value)==0) return "PRINTF_CHAR_NUL";
  if(conversion=='s') {
   auto& copy=strings[count-1];
   if(const char* string_error=PrintfString(*value,copy,has_precision ? precision : 4096,has_precision)) return string_error;
   bound=copy.size(); *value=reinterpret_cast<uint64_t>(copy.c_str());
  }
  volume+=std::max(width,bound);
  if(volume>MaxOutput) return "PRINTF_OUTPUT_LIMIT";
 }
 context.va_list.reg_save_area=&context.reg_save_area;
 context.va_list.gp_offset=8;
 context.va_list.fp_offset=48;
 context.va_list.overflow_arg_area=overflow.data();
 SetSysvResult(&call,Libs::GetGuestVprintfFunc()(format.c_str(),&context.va_list));
 return nullptr;
}
#endif

#if defined(KYTY_FEX_GUEST)
// Epoch definitions follow this include; borrow the dispatch hold without acquiring E under Memory.
extern thread_local bool epoch_released_guest;
bool EpochHeldBySelf();
const char* SnprintfCall(SysvCall& call) {
 bool formatter_entered=false,cpu_destination_entered=false,store_attempted=false;
 auto refuse=[&](const char* code) -> const char* {
  Trace("SNPRINTF_REFUSED code=%s al=%u formatter_entered=%u native_adapter_entered=0 cpu_destination_entered=%u store_attempted=%u guest_writes=%s returned=0",code,unsigned(call.incoming_al),unsigned(formatter_entered),unsigned(cpu_destination_entered),unsigned(store_attempted),store_attempted ? "unknown" : "0");
  return code;
 };
 if(epoch_released_guest || !EpochHeldBySelf()) return refuse("SNPRINTF_EPOCH_AUTHORITY");
 if(call.incoming_al>8) return refuse("SNPRINTF_AL_RANGE");
 Libs::LibKernel::Memory::FiberMemoryGuard memory;
 char format[3] {};
 if(!call.gp[2] || !PrintfRead(call.gp[2],format,sizeof(format))) return refuse("SNPRINTF_FORMAT_MEMORY");
 if(format[0]!='%' || format[1]!='p' || format[2]!=0) return refuse("SNPRINTF_FORMAT_CLOSED");
 const uint64_t n=call.gp[1];
 const uint64_t w=n ? std::min(n,uint64_t(17)) : 0;
 uint64_t host=0;
 if(w && (!call.gp[0] || !Common::GuestMemory::Valid(call.gp[0],w) || !HlePointer(call.gp[0],w,true,&host))) return refuse("SNPRINTF_DESTINATION");
 char scratch[17] {};
 uint64_t overflow=0;
 alignas(16) Libs::VaContext context {};
 context.va_list.reg_save_area=&context.reg_save_area;
 context.va_list.gp_offset=0;
 context.va_list.fp_offset=48;
 context.va_list.overflow_arg_area=&overflow;
 context.reg_save_area.gp[0]=reinterpret_cast<uint64_t>(scratch);
 context.reg_save_area.gp[1]=sizeof(scratch);
 context.reg_save_area.gp[2]=reinterpret_cast<uint64_t>(format);
 context.reg_save_area.gp[3]=call.gp[3];
 formatter_entered=true;
 const int result=Libs::GetGuestSnprintfCtxFunc()(&context);
 if(result!=16 || scratch[16]!=0) return refuse("SNPRINTF_FORMATTER_RESULT");
 if(w) {
  scratch[w-1]=0;
  uint64_t current_host=0;
  if(!HlePointer(call.gp[0],w,true,&current_host) || current_host!=host) return refuse("SNPRINTF_DESTINATION_CHANGED");
  cpu_destination_entered=true;
  if(!Libs::LibKernel::Memory::CpuDestination(call.gp[0],host,w)) return refuse("SNPRINTF_CPU_DESTINATION");
  if(!HlePointer(call.gp[0],w,true,&current_host) || current_host!=host) return refuse("SNPRINTF_DESTINATION_CHANGED");
  store_attempted=true;
  if(GuestMachWrite(host,reinterpret_cast<vm_offset_t>(scratch),mach_msg_type_number_t(w))!=KERN_SUCCESS) return refuse("SNPRINTF_COPY_CHANGED");
  char copied[17] {}; mach_vm_size_t got=0;
  if(GuestMachRead(host,w,reinterpret_cast<mach_vm_address_t>(copied),&got)!=KERN_SUCCESS || got!=w || std::memcmp(copied,scratch,size_t(w))!=0) return refuse("SNPRINTF_READBACK_CHANGED");
 }
 SetSysvResult(&call,result);
 return nullptr;
}
#endif
