// SPDX-License-Identifier: GPL-2.0-only
namespace AV=Libs::Audio::AvPlayer;
constexpr uint64_t AvPlayerScratchBytes=0x10000;
constexpr uint64_t AvPlayerMediaLimit=32*1024*1024;
constexpr uint64_t AvPlayerTextureBudget=128*1024*1024;
struct AvPlayerTexture {
 uint64_t guest=0;
 uint32_t size=0;
 std::unique_ptr<uint8_t[]> pixels;
 std::vector<Libs::LibKernel::Memory::AgcSetFlipView> views;
};
enum AvPlayerOperation : unsigned { AvPlayerExclusive=1u, AvPlayerPauseResume=2u, AvPlayerVideo=4u, AvPlayerActivity=8u };
struct AvPlayerOwner {
 Libs::Audio::AvPlayer::AvPlayerInternal* player=nullptr;
 std::array<uint64_t,9> code_pins{};
 AV::AvPlayerMemAllocator allocator;
 std::array<AvPlayerTexture,16> textures;
 AV::AvPlayerFileReplacement file;
 AV::AvPlayerEventReplacement event;
 uint64_t source_thread=0; // thread that bound the source; nonzero marks a bound source, not a caller affinity
 unsigned operations=0;
 bool playback_attempted=false;
 ~AvPlayerOwner() {
  if(player) Libs::Audio::AvPlayer::AvPlayerClose(player);
  for(const auto pin:code_pins) if(pin) UnpinAvPlayerCode(pin);
 }
};

struct AvPlayerProbe {
 AvPlayerOwner* owner;
 State* state;
 uint64_t rsp,scratch,scratch_size;
 const char* error=nullptr;
 uint64_t reads=0,bytes=0;
 bool callback=false,file_callback=false,ready=false,ready_returned=false,playback=false,warning_returned=false;
};
thread_local AvPlayerProbe* av_player_probe=nullptr;
bool AvPlayerCallback() {
 return av_player_probe && av_player_probe->callback && av_player_probe->state==g && g->call_depth==1;
}
bool AvPlayerFileCallback() {
 return av_player_probe && av_player_probe->file_callback && av_player_probe->state==g && g->call_depth==2;
}

struct AvPlayerDetachedEpoch {
 AvPlayerDetachedEpoch() {
  EXIT_IF(epoch_depth_guest!=1 || !epoch_released_guest || epoch_exclusive_guest);
  epoch_depth_guest=0;
  epoch_released_guest=false;
 }
 ~AvPlayerDetachedEpoch() {
  EXIT_IF(epoch_depth_guest || epoch_released_guest || epoch_exclusive_guest);
  epoch_depth_guest=1;
  epoch_released_guest=true;
 }
};
struct AvPlayerParkedEpoch {
 EpochSection epoch;
 explicit AvPlayerParkedEpoch(const char* phase):epoch(phase,PthreadCurrentToken(),0) {}
 ~AvPlayerParkedEpoch() { RendezvousPhaseSet(RendezvousPhase::Parked); }
};
bool AvPlayerScratchCopy(AvPlayerProbe& probe,void* bytes,size_t size,bool write) {
 namespace M=Libs::LibKernel::Memory;
 if(!size || size>probe.scratch_size) return false;
 AvPlayerParkedEpoch epoch("avplayer_scratch");
 std::lock_guard registry(child_registry_mutex);
 M::FiberMemoryGuard memory;
 uint64_t host=0;
 const char* code=nullptr;
 if(!HlePointer(probe.scratch,size,write,&host) || ActiveCodeGuest(probe.scratch,size,&code) ||
    CheckHleOutputResources(probe.scratch,size,probe.rsp,"AV_PLAYER_SCRATCH_FIBER")) return false;
 if(write) return M::CpuDestination(probe.scratch,host,size) &&
   GuestMachWrite(host,reinterpret_cast<vm_offset_t>(bytes),mach_msg_type_number_t(size))==KERN_SUCCESS;
 mach_vm_size_t copied=0;
 return GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(bytes),&copied)==KERN_SUCCESS && copied==size;
}

std::optional<uint64_t> AvPlayerGuestCallback(AvPlayerProbe& probe,uint64_t target,std::initializer_list<uint64_t> args,const char* label,bool ready=false,bool file=false) {
 if(probe.error || probe.callback || g!=probe.state || g->call_depth!=1 || epoch_depth_guest!=1 ||
    !epoch_released_guest || epoch_exclusive_guest || !pthread_equal(pthread_self(),g->guest_thread)) {
  if(!probe.error) probe.error="AV_PLAYER_CALLBACK_CONTEXT";
  return {};
 }
 if(EventFlagStopping()) { probe.error="AV_PLAYER_ABORTED"; return {}; }
 {
  AvPlayerParkedEpoch epoch("avplayer_callback_code");
  uint64_t host=0;
  const auto* code=FindRange(target);
  if(!code || !code->live || !HlePointer(target,1,false,&host)) { probe.error="AV_PLAYER_CALLBACK_CODE_CHANGED"; return {}; }
 }
 // The outer native HLE is parked with E released. Its callback needs its own HLE attribution and
 // may release its own E while waiting on the admitted mutex or APR submission.
 struct Restore {
  AvPlayerProbe& probe;
  uint64_t hle=call_hle_guest;
  const char* name=call_name;
  ~Restore() {
   call_hle_guest=hle;
   call_name=name;
   probe.callback=false;
   probe.file_callback=false;
   probe.ready=false;
  }
 } restore{probe};
 AvPlayerDetachedEpoch detached;
 probe.callback=true;
 probe.file_callback=file;
 probe.ready=ready;
 try {
  const auto result=Call(target,args,0,label);
  if(!result.returned || result.thread_exit) { probe.error="AV_PLAYER_CALLBACK_STOP"; return {}; }
  return result.rax;
 } catch(...) { probe.error="AV_PLAYER_CALLBACK_EXCEPTION"; return {}; }
}

AvPlayerProbe* AvPlayerNativeProbe(void* owner) {
 auto* probe=av_player_probe;
 return probe && probe->owner==owner && g==probe->state && !probe->callback ? probe : nullptr;
}
int KYTY_SYSV_ABI AvPlayerGuestFileOpen(void* owner,const char* name) {
 auto* probe=AvPlayerNativeProbe(owner);
 if(!probe) return -1;
 const auto size=std::strlen(name)+1;
 if(size>256 || !AvPlayerScratchCopy(*probe,const_cast<char*>(name),size,true)) { probe->error="AV_PLAYER_PATH_SCRATCH"; return -1; }
 const auto& file=probe->owner->file;
 const auto result=AvPlayerGuestCallback(*probe,reinterpret_cast<uint64_t>(file.open),{reinterpret_cast<uint64_t>(file.object_pointer),probe->scratch},"AvPlayer file callback",false,true);
 return result ? int32_t(*result) : -1;
}
int KYTY_SYSV_ABI AvPlayerGuestFileClose(void* owner) {
 auto* probe=AvPlayerNativeProbe(owner);
 if(!probe) return -1;
 const auto& file=probe->owner->file;
 const auto result=AvPlayerGuestCallback(*probe,reinterpret_cast<uint64_t>(file.close),{reinterpret_cast<uint64_t>(file.object_pointer)},"AvPlayer file callback",false,true);
 if(result && int32_t(*result)!=0) probe->error="AV_PLAYER_FILE_CLOSE";
 return result ? int32_t(*result) : -1;
}
uint64_t KYTY_SYSV_ABI AvPlayerGuestFileSize(void* owner) {
 auto* probe=AvPlayerNativeProbe(owner);
 if(!probe) return 0;
 const auto& file=probe->owner->file;
 return AvPlayerGuestCallback(*probe,reinterpret_cast<uint64_t>(file.size),{reinterpret_cast<uint64_t>(file.object_pointer)},"AvPlayer file callback",false,true).value_or(0);
}
int KYTY_SYSV_ABI AvPlayerGuestFileRead(void* owner,uint8_t* bytes,uint64_t offset,uint32_t count) {
 auto* probe=AvPlayerNativeProbe(owner);
 if(!probe) return -1;
 const auto& file=probe->owner->file;
 uint32_t done=0;
 while(done<count) {
  if(offset>UINT64_MAX-done) { probe->error="AV_PLAYER_READ_OFFSET"; return -1; }
  const auto chunk=uint32_t(std::min<uint64_t>(count-done,probe->scratch_size));
  const auto result=AvPlayerGuestCallback(*probe,reinterpret_cast<uint64_t>(file.read_offset),
      {reinterpret_cast<uint64_t>(file.object_pointer),probe->scratch,offset+done,chunk},"AvPlayer file callback",false,true);
  if(!result) return -1;
  const int32_t got=int32_t(*result);
  if(got<=0) return done ? int(done) : got;
  if(uint32_t(got)>chunk || !AvPlayerScratchCopy(*probe,bytes+done,uint32_t(got),false)) { probe->error="AV_PLAYER_READ_SCRATCH"; return -1; }
  ++probe->reads;
  probe->bytes+=uint32_t(got);
  done+=uint32_t(got);
  if(uint32_t(got)!=chunk) break;
 }
 return int(done);
}
void KYTY_SYSV_ABI AvPlayerGuestEvent(void* owner,int32_t event,int32_t source,void* data) {
 auto* probe=AvPlayerNativeProbe(owner);
 if(!probe) return;
 const bool ready=event==2;
 uint64_t guest_data=0;
 if(ready ? (data || probe->playback) : !probe->playback) { probe->error="AV_PLAYER_UNEXPECTED_EVENT"; return; }
 if(data) {
  if(event!=0x20 || !AvPlayerScratchCopy(*probe,data,sizeof(int32_t),true)) { probe->error="AV_PLAYER_EVENT_DATA"; return; }
  guest_data=probe->scratch;
 } else if(!ready && event!=1 && event!=3 && event!=4) { probe->error="AV_PLAYER_UNEXPECTED_EVENT"; return; }
 const auto& callback=probe->owner->event;
 const auto result=AvPlayerGuestCallback(*probe,reinterpret_cast<uint64_t>(callback.event_callback),
     {reinterpret_cast<uint64_t>(callback.object_pointer),uint64_t(event),uint64_t(source),guest_data},
     ready ? "AvPlayer READY" : "AvPlayer playback event",ready);
 if(ready) probe->ready_returned=result.has_value();
 if(event==0x20 && result) probe->warning_returned=true;
}

bool AvPlayerCallerStack(uint64_t& stack,uint64_t& size) {
 const auto active=g->active_fiber_guest;
 if(!active) return !Libs::Fiber::HasActiveContext() && PthreadGuestStack(&stack,&size);
 const auto it=fibers_guest.find(active);
 const auto self=PthreadCurrentToken();
 if(!Libs::Fiber::fex_active_context || it==fibers_guest.end() || !it->second.generation ||
    it->second.runner!=self || it->second.owner!=self || it->second.suspended) return false;
 stack=it->second.stack;
 size=it->second.size;
 return true;
}

void* KYTY_SYSV_ABI AvPlayerGuestAllocateTexture(void* owner,uint32_t align,uint32_t size) {
 auto* probe=AvPlayerNativeProbe(owner);
 if(!probe || !probe->playback || !size || align!=0x100) return nullptr;
 auto& textures=probe->owner->textures;
 auto slot=std::ranges::find_if(textures,[](const auto& texture) { return !texture.guest; });
 uint64_t total=0;
 for(const auto& texture:textures) total+=texture.size;
 if(slot==textures.end() || size>AvPlayerTextureBudget-total) return nullptr;
 auto pixels=std::unique_ptr<uint8_t[]>(new(std::nothrow) uint8_t[size]);
 if(!pixels) return nullptr;
 const auto& allocator=probe->owner->allocator;
 const auto guest=AvPlayerGuestCallback(*probe,reinterpret_cast<uint64_t>(allocator.allocate_texture),
     {reinterpret_cast<uint64_t>(allocator.object_pointer),align,size},"AvPlayer allocate texture").value_or(0);
 if(!guest) return nullptr;
 namespace M=Libs::LibKernel::Memory;
 std::vector<M::AgcSetFlipView> views;
 {
  AvPlayerParkedEpoch epoch("avplayer_texture_allocation");
  std::lock_guard registry(child_registry_mutex);
  M::FiberMemoryGuard memory;
  const char* code=nullptr;
  uint64_t stack=0,stack_size=0;
  if(guest%align || !M::CheckGuestWrite(guest,size) || ActiveCodeGuest(guest,size,&code) ||
     !AvPlayerCallerStack(stack,stack_size) || !Common::GuestMemory::Valid(stack,stack_size) ||
     (guest<stack+stack_size && stack<guest+size) ||
     CheckHleOutputResources(guest,size,probe->rsp,"AV_PLAYER_TEXTURE_FIBER") ||
     M::AgcSetFlipViews(guest,size,true,views) || std::ranges::any_of(views,[](const auto& view){return view.physical==UINT64_MAX;})) {
   probe->error="AV_PLAYER_TEXTURE_ALLOCATION";
   return nullptr;
  }
  for(const auto& other:textures) if(other.guest) {
   const M::FiberProtectedRange range{other.guest,other.size,"avplayer_texture"};
   if(M::CheckFiberRanges(guest,size,&range,1)) {
    probe->error="AV_PLAYER_TEXTURE_OVERLAP";
    return nullptr;
   }
  }
 }
 *slot={guest,size,std::move(pixels),std::move(views)};
 return slot->pixels.get();
}

void KYTY_SYSV_ABI AvPlayerGuestFreeTexture(void* owner,void* pixels) {
 auto* probe=AvPlayerNativeProbe(owner);
 if(!probe) return;
 auto& textures=probe->owner->textures;
 const auto slot=std::ranges::find_if(textures,[&](const auto& texture) { return texture.pixels.get()==pixels; });
 if(slot==textures.end()) { if(!probe->error) probe->error="AV_PLAYER_TEXTURE_RELEASE"; return; }
 const auto& allocator=probe->owner->allocator;
 if(AvPlayerGuestCallback(*probe,reinterpret_cast<uint64_t>(allocator.deallocate_texture),
        {reinterpret_cast<uint64_t>(allocator.object_pointer),slot->guest},"AvPlayer free texture")) *slot={};
}

void* KYTY_SYSV_ABI AvPlayerGuestAllocateData(void*,uint32_t,uint32_t) { return nullptr; }
void KYTY_SYSV_ABI AvPlayerGuestFreeData(void*,void*) {}

constexpr char AvPlayerTextureAuthorityTimeout[]="AV_PLAYER_TEXTURE_AUTHORITY_TIMEOUT";

const char* AvPlayerPublishPixels(const AvPlayerTexture& texture) {
 namespace M=Libs::LibKernel::Memory;
 AvPlayerDetachedEpoch detached;
 const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
#if defined(KYTY_FEX_TEST_HOOKS)
 EpochPoint(23,texture.guest,texture.size);
#endif
 unsigned texture_services=0;
 for(;;) {
  if(std::chrono::steady_clock::now()>=deadline) return AvPlayerTextureAuthorityTimeout;
  const auto* error=M::SetFlipMemoryEffectGuest([&]() -> const char* {
   std::vector<M::AgcSetFlipView> views;
   {
    M::FiberMemoryGuard memory(std::try_to_lock);
    if(!memory.owns_lock()) return "AGC_SET_FLIP_RETRY_AUTHORITY";
    if(const auto* e=M::AgcSetFlipViews(texture.guest,texture.size,true,views)) return e;
   }
   if(views!=texture.views) return "AV_PLAYER_TEXTURE_MAPPING_CHANGED";
   if(const auto* e=M::PrepareSetFlipMemory(views)) return e;
   const AuthorityStopWorld stop_world; // texture alias: keeps the rendezvous under thread model bit 8 (runs on the CP)
   GpuCodeAuthority authority;
   switch(authority.TryAcquire(std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(10)))) {
    case M::DirectCpuStatus::Ready: break;
    case M::DirectCpuStatus::RetryAuthority: return "AGC_SET_FLIP_RETRY_AUTHORITY";
    default: return "AV_PLAYER_TEXTURE_AUTHORITY";
   }
   std::vector<M::AgcSetFlipView> current;
   if(const auto* e=M::AgcSetFlipViews(texture.guest,texture.size,true,current)) return e;
   if(views!=current) return "AV_PLAYER_TEXTURE_MAPPING_CHANGED";
   for(const auto& view:current) {
    const M::DirectCpuAlias alias{view.address,view.size};
    if(!authority.Allows(std::span(&alias,1))) return "AV_PLAYER_TEXTURE_ALIAS";
   }
   return M::WithSetFlipCpuWrite(current,[&] {
    return M::AgcSetFlipPublication([&]() -> const char* {
     if(std::chrono::steady_clock::now()>=deadline) return AvPlayerTextureAuthorityTimeout;
     const auto host=Common::GuestMemory::HostAddress(texture.guest,texture.size);
     return GuestMachWrite(host,reinterpret_cast<vm_offset_t>(texture.pixels.get()),texture.size)==KERN_SUCCESS ?
         nullptr : "AV_PLAYER_TEXTURE_COPY";
    });
   });
  },M::CommandOriginGuest::AvPlayerFrame);
  // X86Path: the copy runs under the exclusive address-space mutex, where a watched page is not served (the
  // service takes that mutex): serve the texture here, with no lock held, then publish again (4 times at most).
  if(error && Common::GuestMemory::X86Path() && std::string_view(error)=="AV_PLAYER_TEXTURE_COPY" && texture_services<4) {
   uint64_t host=0;
   if(MemoryInterval(texture.guest,texture.size,true,&host,true)) { ++texture_services; continue; }
  }
  if(!error || std::string_view(error)!="AGC_SET_FLIP_RETRY_AUTHORITY") return error;
  std::this_thread::yield();
 }
}

const char* AvPlayerCall(const Import& import,SysvCall& call,uint64_t rsp) {
 namespace AV=Libs::Audio::AvPlayer;
 namespace M=Libs::LibKernel::Memory;
 static std::unordered_map<uint64_t,std::unique_ptr<AvPlayerOwner>> players;
 constexpr uint64_t LastToken=0xa0000000ffffffffull;
 static uint64_t next_token=0xa000000000000000ull;
 std::unique_lock registry(child_registry_mutex);
 std::optional<M::FiberMemoryGuard> memory(std::in_place);
 const auto erase_player=[&](uint64_t token) {
  players.erase(token);
 };
 const auto read=[](uint64_t address,void* copy,size_t size) {
  uint64_t host=0;
  mach_vm_size_t got=0;
  return address%8==0 && HlePointer(address,size,false,&host) &&
    GuestMachRead(host,size,reinterpret_cast<mach_vm_address_t>(copy),&got)==KERN_SUCCESS && got==size;
 };
 const auto prepare_output=[&](uint64_t out,uint64_t bytes,uint64_t& host) -> const char* {
  const char* code=nullptr;
  if(out%8 || !HlePointerForOutput(out,bytes,true,&host,RetainedOutput::Foreign,false) ||
     !M::CheckGuestWrite(out,bytes) || ActiveCodeGuest(out,bytes,&code)) return "AV_PLAYER_EXTENDED_OUTPUT";
  if(const auto* error=CheckHleOutputResources(out,bytes,rsp,"AV_PLAYER_EXTENDED_OUTPUT_FIBER")) return error;
  // The owned-output envelope serves only a top-level caller; refuse a nested one before any native effect.
  return M::SetFlipHasRenderer() && (g->call_depth!=1 || av_player_probe) ? "AV_PLAYER_EXTENDED_OUTPUT_NESTED_GPU_UNPROVEN" : nullptr;
 };
 // A GPU cache may own the output bytes: with a renderer, the store goes through the SystemEvent8196 owned-output
 // envelope under a neutral exclusive epoch (CP drain/readback/invalidate, CPU-write marking, exact-byte inventory).
 const auto publish_output=[&](uint64_t out,uint64_t host,const void* bytes,uint64_t size,const char* copy_error) -> const char* {
  if(!M::SetFlipHasRenderer()) return mach_vm_write(mach_task_self(),host,reinterpret_cast<vm_offset_t>(bytes),mach_msg_type_number_t(size))==KERN_SUCCESS ? nullptr : copy_error;
#if defined(KYTY_FEX_GUEST)
  if(g->call_depth!=1 || av_player_probe) return "AV_PLAYER_EXTENDED_OUTPUT_NESTED_GPU_UNPROVEN";
  uint64_t body=0;
  if(!read(rsp,&body,sizeof(body))) return "AV_PLAYER_EXTENDED_OUTPUT_RETURN_CELL";
  // Lock order E > registry > memory: drop both locks, then E, before the neutral rendezvous; restore in that order.
  memory.reset();
  registry.unlock();
  const char* error=nullptr;
  {
   EpochBlockGuest epoch;
   epoch.Release();
   if(!epoch.Released()) error="AV_PLAYER_EXTENDED_OUTPUT_EPOCH";
   else {
    AvPlayerDetachedEpoch detached;
    const auto deadline=std::chrono::steady_clock::now()+kDiag;
    unsigned yields=0;
    const char* last_yield=nullptr;
    for(;;) {
     RendezvousExclusive rendezvous;
     rendezvous.members.reserve(kChildPlaces+1);
     if(const char* busy=rendezvous.Acquire(true,deadline)) {
      const std::string_view reason=busy;
      const bool retry=reason=="EPOCH_BUSY" || reason=="REGISTRY_BUSY" || reason=="PRIOR_RELEASE_BUSY" || reason=="RENDEZVOUS_ACK_TIMEOUT";
      if(retry && std::chrono::steady_clock::now()<deadline) { std::this_thread::yield(); continue; }
      error=retry ? "AV_PLAYER_EXTENDED_OUTPUT_AUTHORITY_BUSY" : busy;
      break;
     }
     bool entered=false;
     error=OwnedOutputCall(&rendezvous,rsp,body,out,size,entered,[&](uint64_t target) -> const char* {
      entered=true;
      return GuestMachWrite(target,reinterpret_cast<vm_offset_t>(bytes),mach_msg_type_number_t(size))==KERN_SUCCESS ? nullptr : copy_error;
     },[](const char* result) { return result; },M::CommandOriginGuest::AvPlayerFrame,true);
     // Not entered: the CP was refused this E, or the envelope was busy. Release E first; the CP may need it to progress.
     const std::string_view reason=error ? error : "";
     if(!entered && (reason=="AGC_SET_FLIP_CP_EPOCH_YIELD" || reason=="AGC_SET_FLIP_RETRY_AUTHORITY")) {
      rendezvous.Release();
      ++yields;last_yield=error;
      // Same 2 ms cadence as RetryVmContention: an immediate retry could take E back before the CP.
      std::this_thread::sleep_until(std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(2)));
      if(std::chrono::steady_clock::now()<deadline) continue;
      error="AV_PLAYER_EXTENDED_OUTPUT_AUTHORITY_BUSY";
     }
     break;
    }
   }
  }
  registry.lock();
  memory.emplace();
  return error;
#else
  return "AV_PLAYER_EXTENDED_OUTPUT_GPU_UNPROVEN";
#endif
 };
 SysvCall native=call;
 native.memory_base=0; native.guest_args=false;
 const auto invoke=[&] {
#if defined(KYTY_FEX_TEST_HOOKS)
  NativeEntry(import.dbg_name);
#endif
  reinterpret_cast<HleAdapterFn>(import.adapter)(import.host_function,&native);
  call.unsupported=native.unsupported;
 };
 const auto arg=call.gp[0];
 const bool init_ex=import.dbg_name=="AvPlayer::AvPlayerInitEx";
 if(init_ex || import.dbg_name=="AvPlayer::AvPlayerInit") {
  if(init_ex && EventFlagStopping()) return "AV_PLAYER_ABORTED";
  const uint64_t out=init_ex ? call.gp[1] : 0;
  if(!arg || (init_ex && !out)) {
   native.gp[0]=native.gp[1]=0;
   invoke();
   call.rax=native.rax;
   return nullptr;
  }
  AV::AvPlayerInitData init{};
  AV::AvPlayerInitDataEx extended{};
  uint64_t host=0;
  if(init_ex) {
   size_t size=0;
   if(!ReadHleSnapshot(arg,&size,sizeof(size),alignof(size_t))) return "AV_PLAYER_INIT_EX_INPUT";
   if(size!=sizeof(extended)) return "AV_PLAYER_INIT_EX_SIZE";
   if(!ReadHleSnapshot(arg,&extended,sizeof(extended),alignof(AV::AvPlayerInitDataEx))) return "AV_PLAYER_INIT_EX_INPUT";
   if(extended.this_size!=size) return "AV_PLAYER_INIT_EX_SIZE";
   if(const auto* error=prepare_output(out,sizeof(uint64_t),host)) return error;
  } else if(!read(arg,&init,sizeof(init))) return "AV_PLAYER_INIT_INPUT";
  try {
   std::string language;
   auto& language_arg=init_ex ? extended.default_language : init.default_language;
   if(language_arg && JsonGuestString(reinterpret_cast<uint64_t>(language_arg),&language,!init_ex)) return "AV_PLAYER_INIT_LANGUAGE";
   if(language_arg) language_arg=language.c_str();
   const auto& mem=init_ex ? extended.memory_replacement : init.memory_replacement;
   const auto& file=init_ex ? extended.file_replacement : init.file_replacement;
   const auto& event=init_ex ? extended.event_replacement : init.event_replacement;
   const std::array callbacks{
    reinterpret_cast<uint64_t>(mem.allocate),reinterpret_cast<uint64_t>(mem.deallocate),
    reinterpret_cast<uint64_t>(mem.allocate_texture),reinterpret_cast<uint64_t>(mem.deallocate_texture),
    reinterpret_cast<uint64_t>(file.open),reinterpret_cast<uint64_t>(file.close),
    reinterpret_cast<uint64_t>(file.read_offset),reinterpret_cast<uint64_t>(file.size),
    reinterpret_cast<uint64_t>(event.event_callback)};
   if(next_token==LastToken) return "AV_PLAYER_TOKEN_EXHAUSTED";
   auto owner=std::make_unique<AvPlayerOwner>();
   owner->allocator=mem;
   owner->file=file;
   owner->event=event;
   for(size_t i=0;i<callbacks.size();++i) {
    const auto address=callbacks[i];
    if(!address) continue;
    uint64_t host=0;
    const auto* code=FindRange(address);
    if(!code || !code->live || (address>=g->thunk_page && address-g->thunk_page<ThunkPageSize) ||
       address==g->done || address==g->error_trap || !HlePointer(address,1,false,&host)) return "AV_PLAYER_INIT_CALLBACK";
    owner->code_pins[i]=PinAvPlayerCode(address);
    if(!owner->code_pins[i]) return "AV_PLAYER_INIT_CALLBACK";
   }
   AV::AvPlayerInternal* created=nullptr;
   if(init_ex) {
    native.gp[0]=reinterpret_cast<uint64_t>(&extended);
    native.gp[1]=reinterpret_cast<uint64_t>(&created);
   } else native.gp[0]=reinterpret_cast<uint64_t>(&init);
   invoke();
   call.rax=init_ex ? native.rax : 0;
   owner->player=init_ex ? created : reinterpret_cast<AV::AvPlayerInternal*>(native.rax);
   if(native.unsupported) return nullptr;
   if(init_ex && EventFlagStopping()) return "AV_PLAYER_ABORTED";
   if(init_ex && (int32_t(native.rax)==0)!=bool(created)) return "AV_PLAYER_INIT_EX_RESULT";
   uint64_t token=0;
   if(owner->player) {
    AV::AvPlayerHoldGuestCallbacks(*owner->player);
    token=++next_token;
    players.emplace(token,std::move(owner));
   }
   if(init_ex) {
    // The token is unknown to the guest until published, so the unlocked publication window cannot reach this entry.
    if(const char* error=publish_output(out,host,&token,sizeof(token),"AV_PLAYER_INIT_EX_COPY")) {
     if(token) erase_player(token);
     return error;
    }
   } else call.rax=token;
  } catch(const std::bad_alloc&) { return "AV_PLAYER_INIT_ALLOCATION"; }
  return nullptr;
 }
 const bool info_ex=import.dbg_name=="AvPlayer::AvPlayerGetStreamInfoEx";
 uint64_t info_host=0;
 if(info_ex) {
  if(EventFlagStopping()) return "AV_PLAYER_ABORTED";
  if(arg && call.gp[2]) {
   const auto pending=players.find(arg);
   if(pending==players.end()) return "AV_PLAYER_HANDLE_UNKNOWN";
   if(pending->second->playback_attempted) return "AV_PLAYER_STREAM_INFO_EX_PLAYBACK";
   if(pending->second->operations && (!av_player_probe || !av_player_probe->ready || av_player_probe->owner!=pending->second.get())) return "AV_PLAYER_HANDLE_BUSY";
   if(const auto* error=prepare_output(call.gp[2],AV::AvPlayerStreamInfoExBytes,info_host)) return error;
  }
 }
 const auto entry=players.find(arg);
 if(arg && entry==players.end()) return "AV_PLAYER_HANDLE_UNKNOWN";
 auto* owner=arg ? entry->second.get() : nullptr;
 native.gp[0]=owner ? reinterpret_cast<uint64_t>(owner->player) : 0;
 const bool add_ex=import.dbg_name=="AvPlayer::AvPlayerAddSourceEx";
 const bool add=add_ex || import.dbg_name=="AvPlayer::AvPlayerAddSource";
 const bool close=import.dbg_name=="AvPlayer::AvPlayerClose";
 const bool start=import.dbg_name=="AvPlayer::AvPlayerStart";
 // Jump restarts the bound source: it joins the workers, frees and reallocates guest textures, then relays JUMP_COMPLETE.
 const bool jump=import.dbg_name=="AvPlayer::AvPlayerJumpToTime";
 const bool pause_resume=import.dbg_name=="AvPlayer::AvPlayerPause" || import.dbg_name=="AvPlayer::AvPlayerResume";
 const bool playback_control=pause_resume || import.dbg_name=="AvPlayer::AvPlayerStop";
 const bool active=import.dbg_name=="AvPlayer::AvPlayerIsActive";
 const bool video=import.dbg_name=="AvPlayer::AvPlayerGetVideoDataEx";
 const bool post=import.dbg_name=="AvPlayer::AvPlayerPostInit";
 const bool info=info_ex || import.dbg_name=="AvPlayer::AvPlayerGetStreamInfo";
 const bool stream=info || import.dbg_name=="AvPlayer::AvPlayerStreamCount" || import.dbg_name=="AvPlayer::AvPlayerEnableStream";
 if(owner && owner->operations) {
  if((owner->operations&AvPlayerPauseResume) && video && !av_player_probe && g->call_depth==1 && (g->child || g==principal_guest)) {
   // A poll racing a playback transition has no frame to publish.
   call.rax=0;
   if(static bool logged=false;!logged) {
    logged=true;
   }
   return nullptr;
  }
  // The source mutex serializes frame selection with activity and playback clock changes.
  // The registry protects the player and its frame slots until both HLE calls return.
  const bool video_activity=(active && owner->operations==AvPlayerVideo) || (video && owner->operations==AvPlayerActivity);
  const bool transition_during_video=pause_resume && owner->operations==AvPlayerVideo;
  // SetLooping is an atomic store on the source: like the x86 path, it overlaps a poll or a pause/resume (whose event
  // callback runs guest code), never an exclusive call that may replace or free the source.
  const bool looping=import.dbg_name=="AvPlayer::AvPlayerSetLooping" && !(owner->operations&AvPlayerExclusive);
  if(!video_activity && !transition_during_video && !looping && (!stream || !av_player_probe || !av_player_probe->ready || av_player_probe->owner!=owner)) return "AV_PLAYER_HANDLE_BUSY";
 }
 alignas(8) std::array<uint8_t,AV::AvPlayerStreamInfoExBytes> stream_info{};
 const auto info_bytes=info_ex ? AV::AvPlayerStreamInfoExBytes : AV::AvPlayerStreamInfoBytes;
 if(info_ex) {
  if(info_host && owner->playback_attempted) return "AV_PLAYER_STREAM_INFO_EX_PLAYBACK";
  native.gp[2]=info_host ? reinterpret_cast<uint64_t>(stream_info.data()) : 0;
 } else if(info && arg && call.gp[2]) {
  const uint64_t out=call.gp[2];
  const char* code=nullptr;
  if(out%8 || !HlePointer(out,info_bytes,true,&info_host) || ActiveCodeGuest(out,info_bytes,&code)) return "AV_PLAYER_STREAM_INFO_OUTPUT";
  if(const char* error=CheckHleOutputResources(out,info_bytes,rsp,"AV_PLAYER_STREAM_INFO_FIBER")) return error;
  if(!M::CpuDestination(out,info_host,info_bytes)) return "AV_PLAYER_STREAM_INFO_DESTINATION";
  native.gp[2]=reinterpret_cast<uint64_t>(stream_info.data());
 }
 // The activity query can emit a synchronous STOP when the native source drains.
 if(add || (owner && owner->source_thread && (start || jump || playback_control || video || active || close))) {
  std::string name;
  AV::AvPlayerSourceDetails details{};
  std::array<char,256> uri{};
  if(add_ex) {
   const uint64_t input=call.gp[2];
   if(!owner || uint32_t(call.gp[1])!=AV::AvPlayerUriTypeSource || !input) { native.gp[2]=0; invoke(); call.rax=native.rax; return nullptr; }
   if(!ReadHleSnapshot(input,&details,sizeof(details),alignof(AV::AvPlayerSourceDetails))) return "AV_PLAYER_SOURCE_EX_INPUT";
   native.gp[2]=reinterpret_cast<uint64_t>(&details);
   if(!details.uri.name || !details.uri.length ||
      (details.source_type!=AV::AvPlayerSourceUnknown && details.source_type!=AV::AvPlayerSourceFileMp4 &&
       details.source_type!=AV::AvPlayerSourceFileWebm && details.source_type!=AV::AvPlayerSourceHls)) {
    details.uri.name=nullptr;
    invoke();
    call.rax=native.rax;
    return nullptr;
   }
   const auto length=details.uri.length;
   if(length>uri.size() || !ReadHleSnapshot(reinterpret_cast<uint64_t>(details.uri.name),uri.data(),length,1)) return "AV_PLAYER_SOURCE_EX_NAME";
   if(std::memchr(uri.data(),0,length-1) || (length==uri.size() && uri.back()!=0)) return "AV_PLAYER_SOURCE_EX_NAME";
   details.uri.name=uri.data();
  } else if(add && (!owner || !call.gp[1])) { native.gp[1]=0; invoke(); call.rax=native.rax; return nullptr; }
  // Native callbacks run synchronously on this guest thread under its probe; any child or the principal may call.
  // Overlap with another thread's call is refused below by owner->operations (AV_PLAYER_HANDLE_BUSY).
  if(av_player_probe) return "AV_PLAYER_PROBE_REENTRY";
  if(!g->child && g!=principal_guest) return "AV_PLAYER_PROBE_CALLER";
  if(g->call_depth!=1) return "AV_PLAYER_PROBE_DEPTH";
  // Guest file callbacks (open/read/close) run only under add and close and are not qualified on a fiber stack.
  if((add || close) && (g->active_fiber_guest || Libs::Fiber::HasActiveContext())) return "AV_PLAYER_SOURCE_FIBER";
  const auto self=PthreadCurrentToken();
  if(add_ex && EventFlagStopping()) return "AV_PLAYER_ABORTED";
  if(add && !add_ex && JsonGuestString(call.gp[1],&name)) return "AV_PLAYER_SOURCE_NAME";
  alignas(8) std::array<uint8_t,AV::AvPlayerFrameInfoExBytes> frame{};
  const uint64_t frame_out=video ? call.gp[1] : 0;
  const auto valid_frame=[&](uint64_t& host) {
   const char* code=nullptr;
   return frame_out%8==0 && HlePointer(frame_out,frame.size(),true,&host) && !ActiveCodeGuest(frame_out,frame.size(),&code) &&
      !CheckHleOutputResources(frame_out,frame.size(),rsp,"AV_PLAYER_FRAME_FIBER");
  };
  if(video && frame_out) {
   uint64_t host=0;
   if(!valid_frame(host)) return "AV_PLAYER_FRAME_OUTPUT";
   native.gp[1]=reinterpret_cast<uint64_t>(frame.data());
  }
  uint64_t stack=0,size=0,host=0;
  const char* code=nullptr;
  const uint64_t scratch_size=add ? AvPlayerScratchBytes : 16;
  const uint64_t reservation=0x100+scratch_size+0x1000+16;
  if(!AvPlayerCallerStack(stack,size) || !Common::GuestMemory::Valid(stack,size) || rsp<stack ||
     rsp-stack<reservation || size<8 || rsp-stack>size-8 || !HlePointer(rsp-reservation,reservation,true,&host) ||
     ActiveCodeGuest(rsp-reservation,reservation,&code)) return "AV_PLAYER_CALLBACK_STACK";
  if(const char* error=CheckHleOutputResources(rsp-reservation,reservation,rsp,"AV_PLAYER_CALLBACK_FIBER")) return error;
  if(add) {
   const auto& f=owner->file;
   if(owner->source_thread || !f.open || !f.close || !f.read_offset || !f.size || !owner->event.event_callback) return "AV_PLAYER_PROBE_CONFIGURATION";
   const AV::AvPlayerFileReplacement shims{owner,AvPlayerGuestFileOpen,AvPlayerGuestFileClose,AvPlayerGuestFileRead,AvPlayerGuestFileSize};
   const AV::AvPlayerEventReplacement events{owner,AvPlayerGuestEvent};
   if(!AV::AvPlayerBindGuestProbe(*owner->player,shims,events,AvPlayerMediaLimit)) return "AV_PLAYER_PROBE_BIND";
   if(!add_ex) native.gp[1]=reinterpret_cast<uint64_t>(name.c_str());
  }
  const auto operation=active ? AvPlayerActivity : video ? AvPlayerVideo : pause_resume ? AvPlayerPauseResume : AvPlayerExclusive;
  owner->operations|=operation;
  if(start) owner->playback_attempted=true;
  memory.reset();
  registry.unlock();
  AvPlayerProbe probe{owner,g,rsp,rsp-0x100-scratch_size,scratch_size};
  probe.playback=!add;
  EpochBlockGuest epoch;
  epoch.Release();
  if(!epoch.Released()) {
   registry.lock();
   owner->operations&=~operation;
   return "AV_PLAYER_PROBE_EPOCH";
  }
  struct ProbeScope {
   explicit ProbeScope(AvPlayerProbe* scope) { av_player_probe=scope; }
   ~ProbeScope() { av_player_probe=nullptr; }
  };
  const AvPlayerTexture* selected=nullptr;
  {
   ProbeScope scope(&probe);
   try {
    if(start) {
     const AV::AvPlayerMemAllocator shims{owner,AvPlayerGuestAllocateData,AvPlayerGuestFreeData,
         AvPlayerGuestAllocateTexture,AvPlayerGuestFreeTexture};
     if(!AV::AvPlayerBindGuestPlayback(*owner->player,shims)) probe.error="AV_PLAYER_PLAYBACK_CONFIGURATION";
    }
    if(video) EpochPoint(21,arg,PthreadCurrentToken()); // E and registry released for the video fixture rendezvous.
#if defined(KYTY_FEX_TEST_HOOKS)
    if(pause_resume) EpochPoint(22,arg,PthreadCurrentToken());
#endif
    if(!probe.error) invoke();
    if(video && frame_out && native.rax && !native.unsupported && !probe.error) {
     void* pixels=nullptr;
     std::memcpy(&pixels,frame.data(),sizeof(pixels));
     const auto slot=std::ranges::find_if(owner->textures,[&](const auto& texture) { return texture.guest && texture.pixels.get()==pixels; });
     if(slot==owner->textures.end()) probe.error="AV_PLAYER_FRAME_BUFFER";
     else {
      {
       AvPlayerParkedEpoch epoch("avplayer_frame_output");
       std::lock_guard lock(child_registry_mutex);
       M::FiberMemoryGuard guard;
       uint64_t host=0;
       const M::FiberProtectedRange output{frame_out,frame.size(),"avplayer_frame"};
       if(!valid_frame(host) || M::CheckFiberRanges(slot->guest,slot->size,&output,1)) probe.error="AV_PLAYER_FRAME_ALIAS";
      }
      if(!probe.error) {
       const auto* error=AvPlayerPublishPixels(*slot);
       if(error==AvPlayerTextureAuthorityTimeout) {
        // No pixel write was attempted. This poll delivers no frame to the guest.
        native.rax=0;
        if(static std::atomic_flag logged=ATOMIC_FLAG_INIT;!logged.test_and_set())
         Trace("AV_PLAYER_FRAME_DEFERRED token=%llx reason=texture_authority_timeout",(unsigned long long)arg);
       } else if(error) {
        probe.error=error;
       } else {
        selected=&*slot;
        std::memcpy(frame.data(),&slot->guest,sizeof(slot->guest));
       }
      }
     }
    }
   } catch(...) { probe.error="AV_PLAYER_PROBE_NATIVE_EXCEPTION"; }
  }
  epoch.Reacquire();
  registry.lock();
  owner->operations&=~operation;
  call.rax=native.rax;
  if(selected) {
   memory.emplace();
   uint64_t host=0;
   const M::FiberProtectedRange pixels{selected->guest,selected->size,"avplayer_texture"};
   if(!valid_frame(host) || M::CheckFiberRanges(frame_out,frame.size(),&pixels,1) || !M::CpuDestination(frame_out,host,frame.size()) ||
      GuestMachWrite(host,reinterpret_cast<vm_offset_t>(frame.data()),frame.size())!=KERN_SUCCESS)
    return "AV_PLAYER_FRAME_COPY";
   if(static std::atomic_flag logged=ATOMIC_FLAG_INIT;!logged.test_and_set()) {
    uint64_t guest=0;
    std::memcpy(&guest,frame.data(),sizeof(guest));
   }
   AV::AvPlayerCommitGuestVideoFrame(*owner->player);
  }
  if(close && !native.unsupported && int32_t(native.rax)==0) {
   owner->player=nullptr;
   erase_player(arg);
  }
  if(add && !native.unsupported && int32_t(native.rax)==0) owner->source_thread=self;
  if(add_ex && !probe.error && EventFlagStopping()) probe.error="AV_PLAYER_ABORTED";
  return probe.error;
 }
 AV::AvPlayerPostInitData config{};
 if(post && call.gp[1]) {
  if(arg && !read(call.gp[1],&config,sizeof(config))) return "AV_PLAYER_POST_INIT_INPUT";
  native.gp[1]=arg ? reinterpret_cast<uint64_t>(&config) : 0;
 }
 invoke();
 call.rax=native.rax;
 // Only refusals and negative results: configuration calls would fill the bound with successes.
 if(info_ex && EventFlagStopping()) return "AV_PLAYER_ABORTED";
 // READY opens the query for its own player only: native leaves the output of a player without a source untouched.
 if(info_host && !native.unsupported && (owner->source_thread || (av_player_probe && av_player_probe->ready && av_player_probe->owner==owner))) {
  if(info_ex) {
   if(const char* error=publish_output(call.gp[2],info_host,stream_info.data(),info_bytes,"AV_PLAYER_STREAM_INFO_COPY")) return error;
  } else if(GuestMachWrite(info_host,reinterpret_cast<vm_offset_t>(stream_info.data()),info_bytes)!=KERN_SUCCESS) return "AV_PLAYER_STREAM_INFO_COPY";
 }
 if(close && owner && !native.unsupported && int32_t(native.rax)==0) {
  owner->player=nullptr;
  erase_player(arg);
 }
 return nullptr;
}
