// SPDX-License-Identifier: GPL-2.0-only
#if defined(KYTY_FEX_GUEST)
const char* CreateSecond(SysvCall& call,CreateAttrSnapshot& snapshot,std::unique_lock<RegistryMutex>& registry,std::optional<Libs::LibKernel::Memory::FiberMemoryGuard>& memory,uint64_t existing,uint64_t main_stack,uint64_t main_size,uint64_t previous,uint32_t length,uint64_t fingerprint,uint64_t stack_digest,uint64_t output_digest) {
 namespace M=Libs::LibKernel::Memory;
 auto first=children.at(existing);
 auto child=std::make_shared<Child>();
 child->second_guest=true; child->entry=call.gp[2]; child->arg=call.gp[3]; child->attr=snapshot.attr;
 void* address=nullptr; Libs::LibKernel::PthreadAttrGetstack(&child->attr,&address,&child->stack_size); child->stack=reinterpret_cast<uint64_t>(address);
#if defined(KYTY_FEX_TEST_HOOKS)
 child->fault_guest=second_fault;
#endif
 if(pending_child || !M::BeginCreateVm()) { child->attr=nullptr; return "PENDING_CREATE_REFUSED"; }
 child->creation_generation=++creation_generation;
 child->state=std::make_unique<State>(); auto& state=*child->state;
 state.options=g->options; state.thread_dtors=g->thread_dtors; state.child=true; state.thunk_page=g->thunk_page; state.done=g->done; state.error_trap=g->error_trap;
 state.imports=g->imports; state.import_index=g->import_index; state.ranges=g->ranges; state.policy=g->policy; state.result_policy=g->result_policy;
 state.creation_generation=child->creation_generation;
 for(auto& i:state.imports) i.calls=0;
 for(auto& r:state.ranges) { r.translations=0; r.first_block=0; }
 snapshot.attr=nullptr; snapshot.live=false;
#if defined(KYTY_FEX_TEST_HOOKS)
 --create_snapshots;
#endif
 pending_child=child; pending_child_set.store(bool(pending_child),std::memory_order_release);
 const auto vm_before=M::VmGeneration();
 memory.reset(); registry.unlock();
 // Registration, native startup, TLS callbacks and waits never retain registry or memory exclusion.
 bool counted=false,native=false;
 const auto rollback=[&](const char* reason) {
  M::EndCreateVm();
  if(native) {
   { std::lock_guard lock(child->mutex); child->abandon=true; child->start=true; child->cv.notify_all(); }
   { std::unique_lock lock(child->mutex); if(!child->cv.wait_for(lock,kDiag,[&] { return child->finished; })) { Trace("ROLLBACK_TIMEOUT reason=%s",reason); _exit(10); } }
   if(pthread_join(child->native,nullptr)!=0) { Trace("ROLLBACK_JOIN_FAILED reason=%s",reason); _exit(10); }
   ++joined_children;
  }
  if(counted) FreeChild(*child); else if(child->attr) Libs::LibKernel::PthreadAttrDestroy(&child->attr);
  { std::lock_guard lock(child_registry_mutex); pending_child.reset(); pending_child_set.store(bool(pending_child),std::memory_order_release); pending_cv.notify_all(); }
  uint64_t checked_host=0,checked_value=0; bool preserved=false;
  { M::FiberMemoryGuard check_memory; if(HlePointer(call.gp[0],8,true,&checked_host)) { std::memcpy(&checked_value,reinterpret_cast<const void*>(checked_host),8); preserved=checked_value==previous; } }
  Trace("ROLLBACK reason=%s creation=%llu output_preserved=%d child_contexts=%llu children=%llu pending=0",reason,(unsigned long long)child->creation_generation,preserved,(unsigned long long)live_contexts.load(),(unsigned long long)live_children.load());
  return preserved ? reason : "OUTPUT_INTEGRITY_FAILED";
 };
#if defined(KYTY_FEX_TEST_HOOKS)
 if(second_hook) second_hook(1);
#endif
 if(child->fault_guest==1) return rollback("TOKEN_REFUSED");
 child->token=PthreadRegisterGuestThread(child->attr); ++live_children; counted=true;
 pthread_sigmask(SIG_SETMASK,nullptr,&child->caller_mask);
 if(child->fault_guest==2 || CreateJitThread(&child->native,GuestChildMain,child.get())!=0) return rollback("NATIVE_REFUSED");
 native=true; ++created_children;
 { std::unique_lock lock(child->mutex); if(!child->cv.wait_for(lock,std::chrono::milliseconds(child->fault_guest==5 ? 100 : 2000),[&] { return child->ready; })) { lock.unlock(); return rollback("READY_TIMEOUT"); } }
 if(!child->initialized) return rollback(child->fault_guest==3 ? "TLS_REFUSED" : "CONTEXT_REFUSED");
#if defined(KYTY_FEX_TEST_HOOKS)
 if(second_hook) second_hook(2);
#endif
 registry.lock(); memory.emplace();
 const auto cancel=[&](const char* reason) { memory.reset(); registry.unlock(); return rollback(reason); };
 if(pending_child!=child || children.size()!=1 || !children.contains(existing) || children.at(existing)!=first || first->claimed || first->exiting_guest || !first->initialized || !first->quiescent_guest || live_children.load()!=2 || live_contexts.load()!=2) return cancel("REVALIDATION_REFUSED");
 // Existing and candidate tables are immutable while children live; compare identities before publication.
 if(state.thunk_page!=g->thunk_page || state.ranges.size()!=g->ranges.size() || state.imports.size()!=g->imports.size() || state.thread==nullptr || state.ctx.get()==g->ctx.get() || state.ctx.get()==first->state->ctx.get()) return cancel("CONTEXT_REFUSED");
 std::vector<M::FiberProtectedRange> protected_output=g->tls_ranges;
 protected_output.push_back({call.gp[1],8,"attr_cell"});
 for(auto owner:{first,child}) {
  const auto& s=*owner->state;
  protected_output.insert(protected_output.end(),s.tls_ranges.begin(),s.tls_ranges.end());
  protected_output.push_back({owner->stack,owner->stack_size,"stack"});
  if(owner->owns_stack) protected_output.push_back({owner->mapping,owner->mapping_size,"stack"});
#if defined(KYTY_FEX_GUEST)
  if(s.errno_mapping) protected_output.push_back({s.errno_mapping,0x4000,"errno"});
#endif
#if defined(KYTY_FEX_GUEST)
  if(s.localtime_mapping) protected_output.push_back({s.localtime_mapping,0x4000,"localtime"});
#endif
  for(unsigned i=0;i<4;++i) if(s.wait_handles[i]) protected_output.push_back({s.wait_handles[i],i<2 ? 8u : 256u,"wait"});
  for(unsigned i=0;i<4;++i) if(s.suspended_wait_handles[i]) protected_output.push_back({s.suspended_wait_handles[i],i<2 ? 8u : 256u,"suspended_wait"});
 }
 const auto fs=g->thread->CurrentFrame->State.fs_cached;
 if(fs) protected_output.push_back({fs & ~uint64_t(0x3fff),0x4000,"main_tcb"});
#if defined(KYTY_FEX_GUEST)
 if(g->errno_mapping) protected_output.push_back({g->errno_mapping,0x4000,"main_errno"});
 if(g->boot_env_mapping) protected_output.push_back({g->boot_env_mapping,0x4000,"main_boot_env"});
#endif
#if defined(KYTY_FEX_GUEST)
 if(g->localtime_mapping) protected_output.push_back({g->localtime_mapping,0x4000,"main_localtime"});
#endif
 M::CreateRefusal detail; uint64_t host=0,current=0;
 if(!HlePointer(call.gp[0],8,true,&host) || M::CheckCreateOutput(call.gp[0],protected_output.data(),protected_output.size(),&detail)) return cancel("OUTPUT_REVALIDATION_REFUSED");
#if defined(KYTY_FEX_GUEST)
 if(detail.direct_output && !M::CpuDestination(call.gp[0],host,8)) return cancel("OUTPUT_REVALIDATION_REFUSED");
#endif
 std::memcpy(&current,reinterpret_cast<void*>(host),8);
 if(current!=previous || M::CatalogueDigest(call.gp[0],8)!=output_digest || M::CatalogueDigest(child->stack,child->stack_size)!=stack_digest) return cancel("GENERATION_REFUSED");
 // The candidate stack is excluded from its own protected vector, but all newly allocated TLS stays included.
 std::erase_if(protected_output,[&](const auto& r) { return r.resource==std::string_view("stack") && r.address==child->stack; });
 protected_output.push_back({main_stack,main_size,"main_stack"});
 if(M::CheckCreateStack(child->stack,child->stack_size,IsGuestCodeOrThunk,protected_output.data(),protected_output.size(),&detail)) return cancel("RESOURCE_REVALIDATION_REFUSED");
 uint64_t added=0,generation=0;
 if(child->fault_guest==7 || !M::CheckCreateVm(IsGuestCodeOrThunk,&added,&generation)) return cancel("GENERATION_REFUSED");
 if(child->fs_guest==0 || child->gs_guest!=child->fs_guest || state.tls_ranges.empty() || std::none_of(state.tls_ranges.begin(),state.tls_ranges.end(),[&](const auto& r) { return child->fs_guest>=r.address && child->fs_guest-r.address<r.size; })) return cancel("TLS_REFUSED");
 if(child->fault_guest==6) return cancel("PUBLICATION_REFUSED");
 first_principal_token=PthreadCurrentToken();
 g->vm_generation_guest=generation; first->state->vm_generation_guest=generation; state.vm_generation_guest=generation;
 children.emplace(child->token,child);
 std::memcpy(reinterpret_cast<void*>(host),&child->token,8); std::memcpy(&current,reinterpret_cast<void*>(host),8);
 if(current!=child->token) { Trace("PUBLICATION_INTEGRITY_FAILED"); _exit(10); }
 M::EndCreateVm();
 // The start gate is release/acquire via the child's mutex; the commit witness precedes its release.
 { std::lock_guard lock(child->mutex); child->start=true; child->cv.notify_all(); }
 pending_child.reset(); pending_child_set.store(bool(pending_child),std::memory_order_release); pending_cv.notify_all();
 memory.reset(); registry.unlock(); call.rax=0;
 return nullptr;
}
#endif
