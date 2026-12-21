// SPDX-License-Identifier: GPL-2.0-only
// Included in the FEX runtime after the process-registry event flag path. KernelUsleep under its exact 1jfXLRVzisc and QcteRwbsnV0 libkernel_v1 NIDs:
// native int(KernelUseconds) sleeps then returns OK (pthread.cpp KernelUsleep); no guest memory, no handle, no adapter.
// The delay is the low 32 bits of rdi (upper register bits ignored), so at most 0xffffffff us (about 71.6 min). 0 returns
// 0 at once, inside the dispatch epoch. Any other delay is a blocking HLE (BlockingHle: a nested dispatch is refused
// before this point): E is released with nothing else held, the thread sleeps in slices of at most 10 ms until the
// deadline, takes E back with nothing held, then returns 0. A process stop seen between slices ends the call by name with
// no result: neither a success nor an EINTR is invented (native has no error path, and no guest signal is delivered here).
#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_TEST_HOOKS)
// Test point 1: sleeping, E released, nothing held; us is the projected delay. Runs on the sleeping thread.
void (*usleep_hook)(unsigned point,uint64_t us)=nullptr;
#endif
const char* Usleep(const Import& import,SysvCall& call) {
 if(import.name!="1jfXLRVzisc[libkernel_v1][libkernel_v1.1][Func]" && import.name!="QcteRwbsnV0[libkernel_v1][libkernel_v1.1][Func]") return "USLEEP_BINDING_REFUSED";
 const uint32_t us=uint32_t(call.gp[0]);
 if(us==0) {
  SetSysvResult(&call,int(0)); return nullptr;
 }
 const auto start=std::chrono::steady_clock::now();
 auto deadline=start+std::chrono::microseconds(us);
#if defined(KYTY_FEX_GUEST)
 {
  std::chrono::steady_clock::time_point saved_deadline{};
  if(TakeSuspendedGuestWaitDeadline(&saved_deadline)) deadline=saved_deadline;
 }
#endif
 bool stopped=false;
 {
  EpochBlockGuest epoch_guest;
  epoch_guest.ReleaseNativeWait();
#if defined(KYTY_FEX_TEST_HOOKS)
  if(usleep_hook) usleep_hook(1,us);
#endif
  for(auto now=std::chrono::steady_clock::now();now<deadline;now=std::chrono::steady_clock::now()) {
   if(EventFlagStopping()) { stopped=true; break; }
#if defined(KYTY_FEX_GUEST)
   if(GuestExceptionWaitInterruptPending()) {
    epoch_guest.Reacquire();
    SaveSuspendedGuestWaitDeadline(deadline);
    MarkGuestWaitInterruptedForSignal();
    return nullptr;
   }
#endif
   std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(std::chrono::milliseconds(10),deadline-now));
  }
  epoch_guest.Reacquire(); // nothing held: the result is decided under E, like every other HLE effect
 }
 if(stopped) return "USLEEP_ABORTED";
 SetSysvResult(&call,int(0)); return nullptr;
}
// KernelSleep under exact -ZR+hG7aDHw[libkernel_v1]. Same epoch and stop rules as KernelUsleep:
// low 32 bits are seconds, 0 returns inside the dispatch epoch, otherwise E is released with nothing else held.
const char* SleepSeconds(const Import& import,SysvCall& call) {
 if(import.name!="-ZR+hG7aDHw[libkernel_v1][libkernel_v1.1][Func]") return "KERNEL_SLEEP_BINDING_REFUSED";
 const uint32_t seconds=uint32_t(call.gp[0]);
 if(seconds==0) {
  SetSysvResult(&call,int(0)); return nullptr;
 }
 const auto start=std::chrono::steady_clock::now();
 auto deadline=start+std::chrono::seconds(seconds);
#if defined(KYTY_FEX_GUEST)
 {
  std::chrono::steady_clock::time_point saved_deadline{};
  if(TakeSuspendedGuestWaitDeadline(&saved_deadline)) deadline=saved_deadline;
 }
#endif
 bool stopped=false;
 {
  EpochBlockGuest epoch_guest;
  epoch_guest.ReleaseNativeWait();
  for(auto now=std::chrono::steady_clock::now();now<deadline;now=std::chrono::steady_clock::now()) {
   if(EventFlagStopping()) { stopped=true; break; }
#if defined(KYTY_FEX_GUEST)
   if(GuestExceptionWaitInterruptPending()) {
    epoch_guest.Reacquire();
    SaveSuspendedGuestWaitDeadline(deadline);
    MarkGuestWaitInterruptedForSignal();
    return nullptr;
   }
#endif
   std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(std::chrono::milliseconds(10),deadline-now));
  }
  epoch_guest.Reacquire();
 }
 if(stopped) return "KERNEL_SLEEP_ABORTED";
 SetSysvResult(&call,int(0)); return nullptr;
}
#endif
