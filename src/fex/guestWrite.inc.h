// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
std::timed_mutex write_mutex;
uint64_t write_accepted=0;
std::atomic<bool> write_poisoned{false};
struct WriteDelivery {
 std::string bytes;
 std::mutex mutex;
 std::condition_variable cv;
 bool done=false;
 Log::GuestDelivery result=Log::GuestDelivery::Unavailable;
};
const char* WriteCall(const Import& import,SysvCall& call) {
 if(import.dbg_name!="LibKernel::write" || !import.name.starts_with("FxVZqBAA7ks[")) return "WRITE_NID";
 uint64_t error_host=0; if(const char* error=ErrnoStorage(&error_host)) return error;
 const auto fd=int32_t(call.gp[0]); const auto count=call.gp[2];
 auto fail=[&](int32_t value)->const char* { if(const char* error=ErrnoStorage(&error_host)) return error; if(GuestMachWrite(error_host,reinterpret_cast<vm_offset_t>(&value),4,RetainedOutput::Errno)!=KERN_SUCCESS) return "WRITE_ERRNO_COPY"; SetSysvResult(&call,int64_t(-1)); return nullptr; };
 if(fd!=1 && fd!=2) return fail(9);
 if(count>0x10000) return "WRITE_COUNT_LIMIT";
 if(write_poisoned.load()) return "SINK_POISONED";
 if(count==0) { SetSysvResult(&call,int64_t(0)); return nullptr; }
 uint64_t host=0; if(!HlePointer(call.gp[1],uint64_t(count),false,&host)) return "WRITE_MEMORY";
 auto delivery=std::make_shared<WriteDelivery>(); delivery->bytes.resize(size_t(count)); mach_vm_size_t got=0;
 if(GuestMachRead(host,uint64_t(count),reinterpret_cast<mach_vm_address_t>(delivery->bytes.data()),&got)!=KERN_SUCCESS || got!=uint64_t(count)) return "WRITE_COPY_CHANGED";
 // The bytes are copied: E is not needed until the result. A nested call cannot drop it, so it only waits briefly.
 EpochBlockGuest epoch; epoch.ReleaseNativeWait();
 const std::chrono::milliseconds limit=epoch.Released() ? Libs::LibKernel::Memory::GuestStallLimit : std::chrono::milliseconds(100);
 std::unique_lock<std::timed_mutex> serial(write_mutex,std::defer_lock);
 const auto unavailable=[&] { serial.unlock(); epoch.Reacquire(); return fail(5); };
 if(!serial.try_lock_for(limit)) return "SINK_LOCK_BUDGET";
 if(write_poisoned.load()) return "SINK_POISONED";
 if(uint64_t(count)>0x100000-write_accepted) return "WRITE_QUOTA";
 std::thread worker;
 try {
  worker=std::thread([delivery] {
   const auto result=Log::WriteGuestOutput(delivery->bytes);
   { std::lock_guard lock(delivery->mutex); delivery->result=result; delivery->done=true; }
   delivery->cv.notify_one();
  });
  worker.detach();
 } catch(const std::system_error&) { return unavailable(); }
 std::unique_lock lock(delivery->mutex);
 if(!delivery->cv.wait_for(lock,limit,[&] { return delivery->done; })) {
  // shortcut: an in-flight sink cannot be cancelled safely; poison, never retry, and exit without a second flush.
  write_poisoned.store(true); return "SINK_DELIVERY_BUDGET";
 }
 const auto result=delivery->result; lock.unlock();
 if(result==Log::GuestDelivery::Unavailable) return unavailable();
 if(result!=Log::GuestDelivery::Accepted) { write_poisoned.store(true); return "SINK_DELIVERY_UNKNOWN"; }
 write_accepted+=uint64_t(count); SetSysvResult(&call,count);
 return nullptr;
}
#endif
