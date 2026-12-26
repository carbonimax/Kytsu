// SPDX-License-Identifier: GPL-2.0-only
// Retention tickets, process code authority and child cxa_atexit.
// Included in the private FEX namespace of fexGuest.cpp.
// Lock order: L1 (libC CContext::cxa_mutex) before L2 (deferred_mutex). Nothing below traces, stops or enters FEX
// while L2 is held; reasons are returned and turned into a trace or a STOP by the caller once every lock is released.
#if defined(KYTY_FEX_GUEST)
namespace {
struct AuthorityGuest { uint64_t base = 0, size = 0, gen = 0, pins = 0; std::string module; bool live = true; };
struct Ticket { DeferredClass cls = DeferredClass::Principal; DeferredKind kind = DeferredKind::Module; uint64_t code_id = 0; };
std::mutex deferred_mutex; // L2
std::vector<AuthorityGuest> authority_guest;                 // append-only: id = index + 1, never reused
std::unordered_map<uint64_t, Ticket> tickets_guest;      // live tickets only
uint64_t next_ticket = 0, next_gen = 0, principal_fex = 0, child_guest = 0;
thread_local const char* deferred_outcome = "none";
// Under L2: the live authority entry holding `address`, as id (0: none).
uint64_t AuthorityLookup(uint64_t address) {
 for (size_t i = authority_guest.size(); i-- > 0;) {
  const auto& a = authority_guest[i];
  if (a.live && address >= a.base && address - a.base < a.size) return i + 1;
 }
 return 0;
}
#if defined(KYTY_FEX_GUEST)
// AvPlayer holds code only: its callbacks have no CXA finalizer or TLS owner.
uint64_t PinAvPlayerCode(uint64_t address) {
 std::lock_guard lock(deferred_mutex);
 const auto id=AuthorityLookup(address);
 if(id) ++authority_guest[id-1].pins;
 return id;
}
void UnpinAvPlayerCode(uint64_t id) {
 std::lock_guard lock(deferred_mutex);
 auto& code=authority_guest[id-1];
 EXIT_IF(code.pins==0);
 --code.pins;
}
#endif
void PublishCounts() { process_deferred_pending.store(principal_fex + child_guest); } // under L2
void AddAuthorityGuest(uint64_t base, uint64_t size, const std::string& module) {
 std::lock_guard lock(deferred_mutex);
 authority_guest.push_back({base, size, ++next_gen, 0, module, true});
}
bool AddAuthorityUntil(uint64_t base, uint64_t size, const std::string& module, std::chrono::steady_clock::time_point until) {
 std::unique_lock lock(deferred_mutex, std::defer_lock);
 if (until == std::chrono::steady_clock::time_point::max()) {
  lock.lock();
 } else {
  while (!lock.try_lock()) {
   if (std::chrono::steady_clock::now() >= until) return false;
   std::this_thread::yield();
  }
  if (std::chrono::steady_clock::now() >= until) return false;
 }
 authority_guest.push_back({base, size, ++next_gen, 0, module, true});
 return true;
}
// Under L2: issue a ticket of `cls` for `context` (kind and identity already set).
// A failed ticket allocation returns CXA_RETENTION_ALLOC_REFUSED before any change.
const char* IssueTicket(DeferredContext* context) {
 try {
  tickets_guest.emplace(next_ticket + 1, Ticket {context->cls, context->kind, context->code_id});
 } catch (const std::bad_alloc&) { return "CXA_RETENTION_ALLOC_REFUSED"; }
 context->ticket = ++next_ticket;
 if (context->kind == DeferredKind::Module) ++authority_guest[context->code_id - 1].pins;
 if (context->cls == DeferredClass::Principal) ++principal_fex; else ++child_guest; // process counts, never the caller's g
 PublishCounts();
 return nullptr;
}
// atexit internal ticket: the exact ProgramExitHandler thunk slot, validated by AtexitCall before this call.
const char* AcquireDeferredInternal(uint64_t slot, DeferredContext* context) {
 if (!g->running || !pthread_equal(pthread_self(), g->guest_thread) || g->child) return "CXA_GUEST_CONTEXT_REFUSED";
 *context = {};
 context->fs = g->thread->CurrentFrame->State.fs_cached;
 context->kind = DeferredKind::InternalGuest;
 context->cls = DeferredClass::Principal;
 context->thunk_slot = slot;
 std::lock_guard lock(deferred_mutex);
 return IssueTicket(context);
}
// Under L2: "principal= child= global= pins=<id>:<n>,...|-" (may throw bad_alloc; callers catch).
std::string SnapshotText() {
 std::string pins;
 for (size_t i = 0; i < authority_guest.size(); ++i) if (authority_guest[i].pins != 0) pins += (pins.empty() ? "" : ",") + std::to_string(i + 1) + ":" + std::to_string(authority_guest[i].pins);
 return "principal=" + std::to_string(principal_fex) + " child=" + std::to_string(child_guest) + " global=" + std::to_string(principal_fex + child_guest) + " pins=" + (pins.empty() ? "-" : pins);
}
// CXA_SUMMARY: pending= and the suffix come from one L2 snapshot; pending is the process principal count.
std::string DeferredSummary(uint64_t* pending) try {
 std::lock_guard lock(deferred_mutex);
 *pending = principal_fex;
 return SnapshotText();
} catch (const std::bad_alloc&) { return "witness=lost"; }
} // namespace

const char* AcquireDeferredModule(uint64_t callback, DeferredContext* context) {
 uint64_t host = 0;
 if (!g->running || !pthread_equal(pthread_self(), g->guest_thread)) return "CXA_GUEST_CONTEXT_REFUSED";
 if (callback == 0 || !HlePointer(callback, 1, false, &host)) return "CXA_CALLBACK_CODE_REFUSED";
 *context = {};
 context->fs = g->thread->CurrentFrame->State.fs_cached;
 context->kind = DeferredKind::Module;
 context->cls = g->child ? DeferredClass::Child : DeferredClass::Principal;
 const bool local_only = false;
 std::lock_guard lock(deferred_mutex);
 uint64_t id = AuthorityLookup(callback);
 if (local_only && id == 0) for (size_t i = authority_guest.size(); i-- > 0;) if (callback >= authority_guest[i].base && callback - authority_guest[i].base < authority_guest[i].size) { id = i + 1; break; }
 if (id == 0) return "CXA_CALLBACK_CODE_REFUSED";
 context->code_id = id;
 context->code_gen = authority_guest[id - 1].gen;
 return IssueTicket(context);
}

bool ValidateLoaderDeferredTicket(uint64_t callback,const DeferredContext& context,bool principal_owner) {
 if(context.kind!=DeferredKind::Module || !context.ticket || !context.code_id || !context.code_gen || !context.fs) return false;
 if(principal_owner && (context.cls!=DeferredClass::Principal || !g || g->child || !g->running || !g->thread || !g->thread->CurrentFrame || !pthread_equal(pthread_self(),g->guest_thread) || context.fs!=g->thread->CurrentFrame->State.fs_cached)) return false;
 std::lock_guard lock(deferred_mutex);
 const auto ticket=tickets_guest.find(context.ticket);
 if(ticket==tickets_guest.end() || ticket->second.kind!=context.kind || ticket->second.cls!=context.cls || ticket->second.code_id!=context.code_id || context.code_id>authority_guest.size()) return false;
 const auto& code=authority_guest[context.code_id-1];
 return code.live && code.gen==context.code_gen && code.pins && callback>=code.base && callback-code.base<code.size;
}

void CommitDeferredCallback(const DeferredContext& context) {
 std::lock_guard lock(deferred_mutex);
 if (context.cls == DeferredClass::Principal) deferred_tls_owner.store(Common::Thread::GetThreadIdUnique());
}

// Every precondition is checked before the first change: an underflow leaves the ticket, its pin and the counts intact.
const char* ReleaseDeferredCallback(const DeferredContext& context) {
 std::lock_guard lock(deferred_mutex);
 const auto it = tickets_guest.find(context.ticket);
 if (it == tickets_guest.end()) return "CXA_RETENTION_UNDERFLOW: unknown or released ticket";
 auto cls = it->second.cls;
 auto& count = cls == DeferredClass::Principal ? principal_fex : child_guest;
 if (count == 0) return "CXA_RETENTION_UNDERFLOW: class count";
 AuthorityGuest* a = nullptr; // the authentic ticket identity, never the presented context
 if (it->second.kind == DeferredKind::Module) {
  if (it->second.code_id == 0 || it->second.code_id > authority_guest.size()) return "CXA_RETENTION_UNDERFLOW: code identity";
  a = &authority_guest[it->second.code_id - 1];
  if (a->pins == 0) return "CXA_RETENTION_UNDERFLOW: code pin";
 }
 if (a != nullptr) --a->pins;
 --count;
 tickets_guest.erase(it);
 PublishCounts();
 return nullptr;
}

bool InvokeDeferredCallback(uint64_t callback, uint64_t object, const DeferredContext& context, uint64_t order) {
 ++g->deferred_attempted;
 deferred_outcome = "refused";
 uint64_t host = 0;
 if (!g->running || !pthread_equal(pthread_self(), g->guest_thread)) { RequestStop("CXA_GUEST_TLS_CONTEXT_REFUSED"); return false; }
 if (context.kind != DeferredKind::Module) { RequestStop("CXA_INTERNAL_TICKET_REFUSED"); return false; }
 bool skip_fs = false;
 // Principal entries keep the pthread rule; a child entry runs on the finalizing main thread with its own current FS.
 if (context.cls == DeferredClass::Principal && !skip_fs && context.fs != g->thread->CurrentFrame->State.fs_cached) { RequestStop("CXA_GUEST_TLS_CONTEXT_REFUSED"); return false; }
 if (context.cls == DeferredClass::Child && g->child) { RequestStop("CXA_CHILD_FINALIZER_REFUSED"); return false; }
 const char* identity = nullptr;
 {
  std::lock_guard lock(deferred_mutex);
  if (context.code_id == 0 || context.code_id > authority_guest.size()) identity = "CXA_CODE_IDENTITY_REFUSED";
  else {
   const auto& a = authority_guest[context.code_id - 1];
   if (a.gen != context.code_gen || !a.live || a.pins == 0 || callback < a.base || callback - a.base >= a.size) identity = "CXA_CODE_IDENTITY_REFUSED";
  }
 }
 if (identity != nullptr) { RequestStop(identity); return false; }
 const auto* range = FindRange(callback);
 if (range == nullptr || !HlePointer(callback, 1, false, &host)) { RequestStop("CXA_CALLBACK_OWNER_INVALIDATED"); return false; }
 const auto target = g->deferred_mutant == 1 ? callback + Common::GuestMemory::Bias : callback;
 if (FindRange(target) != range || !HlePointer(target, 1, false, &host)) { RequestStop("CXA_CALLBACK_TARGET_CHANGED"); return false; }
 const auto saved_order = g_deferred_order.exchange(order);
 const auto saved_address = g_deferred_address.exchange(callback);
 const auto saved_object = g_deferred_object.exchange(object);
 const auto result = Call(target, {g->deferred_mutant == 2 ? object + Common::GuestMemory::Bias : object}, 0, "cxa deferred callback");
 g_deferred_order.store(saved_order); g_deferred_address.store(saved_address); g_deferred_object.store(saved_object);
 if (result.thread_exit) { deferred_outcome = "thread_exit"; return false; }
 if (!result.returned) { deferred_outcome = "fault"; RequestStop("CXA_CALLBACK_FAULT: " + result.reason); return false; }
 ++g->deferred_completed;
 deferred_outcome = "returned";
 return true;
}
const char* LastDeferredOutcome() { return deferred_outcome; }
// Witness text: never throws. On a host allocation failure it returns "witness=lost" (small-string size), which no
// witness grammar of the oracle accepts; product results never depend on witness text.
std::string DeferredSnapshot() try {
 std::lock_guard lock(deferred_mutex);
 return SnapshotText();
} catch (const std::bad_alloc&) { return "witness=lost"; }
DeferredCounts DeferredCountsFor() {
 std::lock_guard lock(deferred_mutex);
 DeferredCounts counts {principal_fex, child_guest, {}};
 for (const auto& a : authority_guest) counts.pins.push_back(a.pins);
 return counts;
}
std::string DeferredTransition(const DeferredCounts& before, const DeferredCounts& after) try {
 const auto delta = [](uint64_t b, uint64_t a) { return std::to_string(static_cast<long long>(a - b)); };
 const auto sign = [](const std::string& d) { return d[0] == '-' ? d : "+" + d; };
 std::string pins;
 for (size_t i = 0; i < after.pins.size(); ++i) {
  const uint64_t b = i < before.pins.size() ? before.pins[i] : 0;
  if (after.pins[i] != b) pins += (pins.empty() ? "" : ",") + std::to_string(i + 1) + ":" + sign(delta(b, after.pins[i]));
 }
 return "principal_delta=" + sign(delta(before.principal, after.principal)) + " child_delta=" + sign(delta(before.child, after.child)) + " global_delta=" + sign(delta(before.principal + before.child, after.principal + after.child)) + " pin=" + (pins.empty() ? "-" : pins);
} catch (const std::bad_alloc&) { return "witness=lost"; }
void DeferredWitness(const char* format, ...) {
 char line[1800];
 va_list args;
 va_start(args, format);
 vsnprintf(line, sizeof(line), format, args);
 va_end(args);
 Trace("%s", line);
}
uint64_t HleCallNumber() { return g != nullptr ? g->hle_calls : 0; }
bool IsGuestContext() { return IsInitialized() && g->running && pthread_equal(pthread_self(), g->guest_thread); }
bool HasDeferredCallbacks() { std::lock_guard lock(deferred_mutex); return principal_fex + child_guest != 0; }
bool DeferredTlsPinned(int thread_id) { std::lock_guard lock(deferred_mutex); return principal_fex != 0 && deferred_tls_owner.load() == thread_id; }
const char* InvalidateGuestCodeForTest(uint64_t address) {
 {
  std::lock_guard lock(deferred_mutex);
  for (const auto& a : authority_guest) if (a.live && address >= a.base && address - a.base < a.size && a.pins != 0) return "CXA_CODE_PINNED";
  for (auto& a : authority_guest) if (address >= a.base && address - a.base < a.size) a.live = false;
 }
 for (auto& range : g->ranges) if (address >= range.base && address - range.base < range.size) range.live = false;
 return nullptr;
}
#if defined(KYTY_FEX_TEST_HOOKS)
uint64_t CodeIdForTest(uint64_t address) { std::lock_guard lock(deferred_mutex); return AuthorityLookup(address); }
#endif
#endif
