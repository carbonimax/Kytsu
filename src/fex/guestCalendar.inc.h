// SPDX-License-Identifier: GPL-2.0-only
// Copied calendar structures. Included after CheckHleOutputResources.
#if defined(KYTY_FEX_GUEST)
namespace {
std::tm HostTmFromGuest(const Libs::LibC::GuestTm& time) {
 std::tm host {};
 host.tm_sec=time.tm_sec; host.tm_min=time.tm_min; host.tm_hour=time.tm_hour;
 host.tm_mday=time.tm_mday; host.tm_mon=time.tm_mon; host.tm_year=time.tm_year;
 host.tm_wday=time.tm_wday; host.tm_yday=time.tm_yday; host.tm_isdst=time.tm_isdst;
 return host;
}
Libs::LibC::GuestTm GuestTmFromHost(const std::tm& time) {
 return {time.tm_sec,time.tm_min,time.tm_hour,time.tm_mday,time.tm_mon,time.tm_year,time.tm_wday,time.tm_yday,time.tm_isdst};
}
}
const char* MktimeCall(SysvCall& call,uint64_t rsp) try {
 using Tm=Libs::LibC::GuestTm;
 static_assert(sizeof(Tm)==36 && alignof(Tm)==4);
 const auto guest=call.gp[0];
 if(!guest) { call.rax=uint64_t(-1); return nullptr; }
 namespace M=Libs::LibKernel::Memory;
 std::lock_guard registry(child_registry_mutex);
 M::FiberMemoryGuard memory;
 Tm cell {};
 if(!ReadHleSnapshot(guest,&cell,sizeof(cell),alignof(Tm))) return "LIBC_MKTIME_INPUT";
 uint64_t host=0;
 const char* branch=nullptr;
 if(!HlePointerForOutput(guest,sizeof(cell),true,&host,RetainedOutput::Foreign,false) || ActiveCodeGuest(guest,sizeof(cell),&branch)) return "LIBC_MKTIME_OUTPUT";
 if(const char* error=CheckHleOutputResources(guest,sizeof(cell),rsp,"LIBC_MKTIME_FIBER")) return error;
 auto host_tm=HostTmFromGuest(cell);
 const auto result=static_cast<int64_t>(std::mktime(&host_tm));
 const auto out=GuestTmFromHost(host_tm);
 if(!M::CpuDestination(guest,host,sizeof(out))) return "LIBC_MKTIME_CPU_DESTINATION";
 if(mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(&out),sizeof(out))!=KERN_SUCCESS) return "LIBC_MKTIME_COPY";
 call.rax=static_cast<uint64_t>(result);
 return nullptr;
} catch(const std::bad_alloc&) {
 return "LIBC_MKTIME_ALLOCATION";
}
const char* StrftimeCall(SysvCall& call,uint64_t rsp) try {
 using Tm=Libs::LibC::GuestTm;
 static_assert(sizeof(Tm)==36 && alignof(Tm)==4);
 const auto out=call.gp[0],count=call.gp[1],format=call.gp[2],time_guest=call.gp[3];
 if(!out || !format || !time_guest) { call.rax=0; return nullptr; }
 if(count>65536) return "LIBC_STRFTIME_LIMIT";
 namespace M=Libs::LibKernel::Memory;
 std::lock_guard registry(child_registry_mutex);
 M::FiberMemoryGuard memory;
 std::string text;
 for(uint64_t i=0;;++i) {
  char byte=0;
  if(i==4096 || format>UINT64_MAX-i || !ReadHleSnapshot(format+i,&byte,1,1)) return "LIBC_STRFTIME_FORMAT";
  if(!byte) break;
  text.push_back(byte);
 }
 Tm cell {};
 if(!ReadHleSnapshot(time_guest,&cell,sizeof(cell),alignof(Tm))) return "LIBC_STRFTIME_TIME";
 if(count==0) { call.rax=0; return nullptr; }
 uint64_t host=0;
 const char* branch=nullptr;
 if(out>UINT64_MAX-count || !HlePointerForOutput(out,count,true,&host,RetainedOutput::Foreign,false) || ActiveCodeGuest(out,count,&branch)) return "LIBC_STRFTIME_OUTPUT";
 if(const char* error=CheckHleOutputResources(out,count,rsp,"LIBC_STRFTIME_FIBER")) return error;
 const M::FiberProtectedRange inputs[]={{format,text.size()+1,"strftime_format"},{time_guest,sizeof(cell),"strftime_time"}};
 if(M::CheckFiberRanges(out,count,inputs,2)) return "LIBC_STRFTIME_ALIAS";
 // A trailing sentinel tells an empty result from a result that does not fit: both return 0, only the first writes its NUL.
 std::vector<char> buffer(static_cast<size_t>(count)+1);
 const auto host_tm=HostTmFromGuest(cell);
 const auto produced=std::strftime(buffer.data(),buffer.size(),(text+" ").c_str(),&host_tm);
 if(produced==0) { call.rax=0; return nullptr; }
 const auto bytes=produced;
 buffer[produced-1]=0;
 if(!M::CpuDestination(out,host,bytes)) return "LIBC_STRFTIME_CPU_DESTINATION";
 if(mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(buffer.data()),mach_msg_type_number_t(bytes))!=KERN_SUCCESS) return "LIBC_STRFTIME_COPY";
 call.rax=produced-1;
 return nullptr;
} catch(const std::bad_alloc&) {
 return "LIBC_STRFTIME_ALLOCATION";
}
#endif
