// SPDX-License-Identifier: GPL-2.0-only
// Included in the private FEX namespace. Registration only; no native callback list is used.
#if defined(KYTY_FEX_GUEST)
bool AtexitCall(const Import& import, SysvCall& call, const char** error) {
 if(import.dbg_name!="LibC::atexit") return false;
#if defined(KYTY_FEX_GUEST)
 if(g->child || live_children.load()!=0) { *error="ATEXIT_LIFECYCLE_FROZEN"; return true; }
#endif
 bool registration_depth=g->call_depth==1;
#if defined(KYTY_FEX_GUEST)
 registration_depth=registration_depth || (boot_callback_frame && g->call_depth==2);
#endif
 if(!g->running || !pthread_equal(pthread_self(),g->guest_thread) || !registration_depth) { *error="ATEXIT_LIFECYCLE_FROZEN"; return true; }
 const auto callback=call.gp[0];
 const auto* range=FindRange(callback);
 uint64_t host=0,owner=0;
 bool internal=false;
 if(const auto it=g->import_index.find("kyty#ProgramExitHandler"); it!=g->import_index.end()) {
  const auto& handler=g->imports[it->second];
  internal=callback==g->thunk_page+ThunkSlot*(it->second+1) && handler.kind==ImportKind::Hle && handler.dbg_name=="ProgramExitHandler" && handler.host_function!=0 && handler.adapter!=0;
  if(internal) owner=it->second+1;
 }
 if(!internal && (callback==0 || range==nullptr || !range->live || !HlePointer(callback,1,false,&host))) { *error="ATEXIT_CALLBACK_REFUSED"; return true; }
 if(g->atexit_count==g->atexit_callbacks.size()) { call.rax=uint64_t(-1); Trace("ATEXIT_FULL retained=%zu return=-1",g->atexit_count); return true; }
#if defined(KYTY_FEX_GUEST)
 // Typed tickets. The internal handler gets the InternalGuest ticket of its exact slot (owner), outside the
 // code authority; a module callback gets a Module ticket. Both are Principal (TLS pin) and never released (execution closed).
 DeferredContext context;
 if(internal) {
  if(!HlePointer(callback,ThunkSize,false,&host)) { *error="ATEXIT_CALLBACK_REFUSED"; return true; }
  if(AcquireDeferredInternal(owner,&context)!=nullptr) { *error="ATEXIT_CALLBACK_REFUSED"; return true; }
 } else if(AcquireDeferredModule(callback,&context)!=nullptr) { *error="ATEXIT_CALLBACK_REFUSED"; return true; }
 CommitDeferredCallback(context);
 g->atexit_callbacks[g->atexit_count++]={callback,context,internal};
 call.rax=0;
 const auto snapshot=DeferredSnapshot();
 Trace("ATEXIT_RETAIN order=%zu callback=0x%llx owner=%llu fs=0x%llx internal=%d native_entered=0 execution=closed",g->atexit_count,(unsigned long long)callback,(unsigned long long)(internal ? context.thunk_slot : context.code_id),(unsigned long long)context.fs,internal);
#else
 DeferredContext context;
 if(internal) {
  if(!HlePointer(callback,ThunkSize,false,&host)) { *error="ATEXIT_CALLBACK_REFUSED"; return true; }
  context.code=owner; context.fs=g->thread->CurrentFrame->State.fs_cached;
  ++g->deferred_pending;
#if defined(KYTY_FEX_GUEST)
  deferred_tls_owner.store(Common::Thread::GetThreadIdUnique()); ++process_deferred_pending;
#endif
 } else if(RetainDeferredCallback(callback,&context)!=nullptr) { *error="ATEXIT_CALLBACK_REFUSED"; return true; }
 g->atexit_callbacks[g->atexit_count++]={callback,context,internal};
 call.rax=0;
 Trace("ATEXIT_RETAIN order=%zu callback=0x%llx owner=%llu fs=0x%llx internal=%d native_entered=0 execution=closed",g->atexit_count,(unsigned long long)callback,(unsigned long long)context.code,(unsigned long long)context.fs,internal);
#endif
 return true;
}
#endif
