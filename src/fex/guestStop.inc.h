// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
namespace {
void FirstStopGuest(const std::string& reason) {
 unsigned expected=0;
 if(first_stop_state.compare_exchange_strong(expected,1,std::memory_order_acq_rel)) {
  first_stop_tid=PthreadCurrentToken(); first_stop_hle=g ? g->hle_calls : 0; first_stop_reason=reason;
  Trace("FIRST_STOP tid=%llx hle=%llu reason=%s",(unsigned long long)first_stop_tid,(unsigned long long)first_stop_hle,first_stop_reason.c_str());
  first_stop_state.store(2,std::memory_order_release);
  Libs::LibKernel::SyncOnAddress::InterruptAllGuestWaiters(); // fast umtx waiters sleep up to 100 ms between their stop checks
 } else {
  while(first_stop_state.load(std::memory_order_acquire)!=2) std::this_thread::yield();
  Trace("SECONDARY_STOP tid=%llx hle=%llu reason=%s first_tid=%llx first_hle=%llu",(unsigned long long)PthreadCurrentToken(),(unsigned long long)(g ? g->hle_calls : 0),reason.c_str(),(unsigned long long)first_stop_tid,(unsigned long long)first_stop_hle);
 }
}
const char* PendingOperationGuest(const std::string& name) {
 // hle_fastpath_on: the dispatch holds E, and multi-child creation sets and clears the pending child under E
 // exclusive, so the mirror cannot change during this read; a set mirror takes the locked path.
#if defined(KYTY_FEX_GUEST)
 if(hle_fastpath_on && !pending_child_set.load(std::memory_order_acquire)) return nullptr;
#endif
 std::lock_guard lock(child_registry_mutex);
 if(!pending_child) return nullptr;
 if(name.ends_with("PthreadJoin") || name.ends_with("pthread_join")) return "PENDING_JOIN_REFUSED";
 if(name.ends_with("PthreadExit") || name.ends_with("pthread_exit")) return "PENDING_EXIT_REFUSED";
 if(name.ends_with("PthreadCreate") || name.ends_with("pthread_create")) return "PENDING_CREATE_REFUSED";
 if(name.starts_with("Memory::") || name.starts_with("Fiber::") || name.find("Mprotect")!=std::string::npos) return "PENDING_VM_REFUSED";
 return nullptr;
}
void ContextWitness() {
 unsigned expected=0;
 if(!context_witness.compare_exchange_strong(expected,1,std::memory_order_acq_rel)) { while(context_witness.load(std::memory_order_acquire)!=2) std::this_thread::yield(); return; }
 std::lock_guard registry(child_registry_mutex);
 std::vector<uint64_t> tokens;
 for(const auto& [token,child]:children) tokens.push_back(token);
 std::sort(tokens.begin(),tokens.end());
 for(auto token:tokens) { auto child=children.at(token); std::lock_guard lock(child->mutex); }
 context_witness.store(2,std::memory_order_release);
}
}
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
void TraceForTest(const char* text) { Trace("%s",text); }
void SecondCreateFault(unsigned fault) { second_fault=fault; }
void SecondCreateHook(void (*hook)(unsigned)) { second_hook=hook; }
void PreflightOnly(bool enabled) { preflight_only=enabled; }
const char* PendingOperationForTest(const char* operation) {
#if defined(KYTY_FEX_GUEST)
 return PendingOperationGuest(operation);
#else
 (void)operation; return nullptr;
#endif
}
void ContextWitnessForTest() {
#if defined(KYTY_FEX_GUEST)
 ContextWitness();
#endif
}
#endif
