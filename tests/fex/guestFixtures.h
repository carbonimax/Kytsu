// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "common/emulatorConfig.h"
#include "common/guestMemory.h"
#include <xxhash.h>
#include "common/singleton.h"
#include "fex/fexGuest.h"
#include "fex/hleCatalogue.h"
#include "fex/pthreadHandles.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/guest_gpu/command_processor/pm4Dispatch.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/memoryTracker.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/colorRenderTarget.h"
#include "graphics/host_gpu/renderer/depthRenderTarget.h"
#include "graphics/host_gpu/renderer/renderDraw.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/shader/shaderCompiler.h"
#include "graphics/shader/shader.h"
#include "graphics/shader/shaderBindings.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "graphics/shader/recompiler/ir/passes/ResourceTracking.h"
#include "graphics/shader/recompiler/ir/passes/ShaderInfoCollection.h"
#include "graphics/host_gpu/renderer/cache/faultManager.h"
#include "kernel/eventQueue.h"
#include "kernel/memory.h"
#include "kernel/fileSystem.h"
#include "kernel/pthread.h"
#include "kernel/syncOnAddress.h"
#include "libs/avPlayerAbi.h"
#include "libs/agc.h"
#include "libs/audio_internal.h"
#include "libs/audio.h"
#include "libs/controller.h"
#include "libs/errno.h"
#include "libs/saveDataMemoryTypes.h"
#include "libs/systemService.h"
#include "loader/hleContracts.h"
#include "loader/runtimeLinker.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <span>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <string_view>
#include <thread>
#include <vector>
#include <signal.h>
#include <sys/ucontext.h>
namespace Loader::FexGuest { uint64_t RendezvousGenerationForTest(uint64_t,unsigned); }
namespace Loader::FexGuest { bool PauseStubForTest(uint64_t*,uint64_t*,size_t*); uint64_t WatchStoreBridgeForTest(bool (*)(uint64_t)); uint64_t WatchLoadBridgeForTest(bool (*)(uint64_t),uint64_t live_writer_address=0); bool HleIntervalForTest(uint64_t,uint64_t,bool,uint64_t*); bool MachReadForTest(uint64_t,uint64_t,void*); void GpuFaultSliceForTest(bool,uint64_t*,size_t); }
namespace Loader::FexGuest { size_t FontHandleForTest(uint64_t,const void**); size_t FontGlyphForTest(uint64_t,const void**); }
namespace Libs::Graphics { bool GuestComputeImageBackingForTest(); }
namespace Libs::AprShared {
const char* ResolvePathsToIdsAndSizesGuest(uint64_t,uint32_t,uint64_t,uint64_t,uint64_t,bool (*)(uint64_t,uint64_t,bool,uint64_t*),int*);
std::weak_ptr<const Libs::LibKernel::FileSystem::ReadOnlyFile> AprFileForTest(uint32_t);
}
namespace Libs::LibAmpr::Ampr {
const char* AprCommandBufferReadFileGuest(uint64_t,uint32_t,uint64_t,uint64_t,uint64_t,bool (*)(uint64_t,uint64_t,bool,uint64_t*),int*,std::array<uint64_t,8>* refusal_snapshot=nullptr);
const char* AprSubmitCommandBufferAndGetResultGuest(uint64_t,uint32_t,uint64_t,uint64_t,bool (*)(uint64_t,uint64_t,bool,uint64_t*),bool (*)(uint64_t,const void*,uint64_t),int*);
int AprWaitCommandBufferSlice(uint32_t);
bool AprGuestWritesForCapture(std::vector<std::pair<uint64_t,uint64_t>>&,std::vector<std::shared_ptr<const void>>&,bool annotate_authority=false);
std::shared_ptr<const void> AprRetainWritesForTest(std::vector<std::pair<uint64_t,uint64_t>>); }
namespace GuestFixtures {
using namespace Loader;
using namespace Loader::FexGuest;
using namespace Libs::Graphics;
namespace VM=Libs::LibKernel::Memory;
namespace IR=ShaderRecompiler::IR;
using Status=VM::DirectCpuStatus;
using Access=VM::DirectCpuAccess;
inline uint64_t memory=0,stack=0;
inline unsigned checks=0;
inline void Check(bool condition,const char* why) { if (!condition) { std::printf("FAIL %s checks=%u\n",why,checks); if(Common::GuestMemory::AliasReadFixture()) VM::PrintAliasReadCounters(); std::fflush(stdout); std::_Exit(12); } ++checks; }
inline void Oracle(const char* marker) { std::printf("%s scope=reconciled_cpu_contract_only gpu=NOT_RUN\n",marker); }
inline const SymbolRecord& Symbol(RuntimeLinker* linker,const std::string& name) { for (const auto& row:linker->Symbols()->Records()) if (row.dbg_name==name && linker->Symbols()->IsActive(row)) return row; Check(false,"live typed symbol"); std::abort(); }
inline uint64_t Thunk(RuntimeLinker* linker,const std::string& name) { const auto& row=Symbol(linker,name); const auto thunk=AddImportThunk(row.vaddr,row.hle_adapter,row.versioned_name,row.dbg_name,row.hle_signature); Check(thunk!=0,"typed import"); return thunk; }
inline RunResult Invoke(uint64_t thunk,std::initializer_list<uint64_t> args) { return Call(thunk,args,stack,"fixture-agc-submit-observe"); }
inline uint64_t Returned(uint64_t thunk,std::initializer_list<uint64_t> args) { const auto result=Invoke(thunk,args); Check(result.returned,"guest returned without named stop"); return result.rax; }
// Reuses the existing fixture's small x86 code producer; this header exposes only fixture.
struct Code {
 std::vector<uint8_t> bytes;
 void B(std::initializer_list<uint8_t> value) { bytes.insert(bytes.end(),value); }
 void U64(uint64_t value) { for (unsigned i=0;i<8;++i) bytes.push_back(uint8_t(value>>(i*8))); }
 void Mov(unsigned reg,uint64_t value) { B({uint8_t(reg>=8 ? 0x49 : 0x48),uint8_t(0xb8+(reg&7))}); U64(value); }
 uint64_t Load(const char* label) { const auto address=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,label); Check(address && bytes.size()<=0x4000,"owned fixture code"); std::memcpy(Common::GuestMemory::Pointer<void>(address,bytes.size()),bytes.data(),bytes.size()); AddGuestCode(address,bytes.size(),label); return address; }
 void Hle(uint64_t thunk,std::initializer_list<uint64_t> args) { B({0x48,0x83,0xec,8}); const unsigned gp[]={7,6,2,1,8,9}; unsigned i=0; for (auto arg:args) { Check(i<6,"GP count"); Mov(gp[i++],arg); } Mov(0,thunk); B({0xff,0xd0,0x48,0x83,0xc4,8}); }
};
inline uint64_t nested_init_entry=0,nested_init_fs=0,nested_init_gs=0;
inline unsigned nested_init_calls=0;
inline bool nested_init_inside=false;
inline std::string NestedInitResult(const std::string& name,const uint64_t (&)[6],uint64_t) {
 Check(name=="LibKernel::KernelGetProcessTime","nested init uses existing scalar HLE transport");
 uint64_t fs=0,gs=0;
 if(nested_init_inside) {
  Check(GuestTlsForTest(&fs,&gs) && fs==nested_init_fs && gs==nested_init_gs,"nested guest HLE observes unchanged FS and GS during init");
  ++nested_init_calls;
 } else {
  Check(GuestTlsForTest(&fs,&gs,memory+0x10000,true) && fs && gs && fs!=gs,"owner sets nonzero GS distinct from FS before nested init");
  nested_init_fs=fs; nested_init_gs=gs; nested_init_inside=true;
  RuntimeLinker::GuestCallForTest(nested_init_entry,stack);
  nested_init_inside=false;
  Check(GuestTlsForTest(&fs,&gs) && fs==nested_init_fs && gs==nested_init_gs && nested_init_calls==1,"nested return restores FS and GS with one executed init observer");
 }
 return {};
}
inline void NestedInitTlsContracts(RuntimeLinker* linker,const std::filesystem::path& app0) {
 const auto thunk=Thunk(linker,"LibKernel::KernelGetProcessTime");
 auto* frozen=linker->FindProgramByFileName(app0/"frozen-elf-r2"/"module.prx");
 Check(frozen,"reuse already loaded frozen ret for real boot GuestCall");
 RuntimeLinker::GuestCallForTest(frozen->base_vaddr+0x100,stack);
 uint64_t boot_fs=0,boot_gs=0;
 Check(GuestTlsForTest(&boot_fs,&boot_gs) && boot_fs && !boot_gs,"boot GuestCall retains main TLS setup and GS zero");
 Code init; init.Hle(thunk,{}); init.B({0xc3}); nested_init_entry=init.Load("fixture-tls-nested-init");
 Code outer; outer.Hle(thunk,{}); outer.B({0xc3}); const auto entry=outer.Load("fixture-tls-outer");
 SetResultPolicy(NestedInitResult);
 const auto result=Invoke(entry,{});
 SetResultPolicy(nullptr);
 uint64_t fs=0,gs=0;
 Check(GuestTlsForTest(&fs,&gs,boot_gs,true) && fs==boot_fs && gs==boot_gs,"restore boot segment bases for remaining existing fixture");
 Check(nested_init_fs==boot_fs && result.returned && nested_init_calls==1 && !nested_init_inside,"real GuestCall boot cache and exactly one causal nested guest observation");
 Check(LockOrderForTest().violations==0,"nested TLS retains existing lock-order invariants");
 Oracle("NESTED_INIT_FS_GS_PRESERVED");
}
#include "guestAprSafety.h"
inline bool OncePointer(uint64_t address,uint64_t size,bool,uint64_t* host) { if (address<memory || size>0x20000 || address-memory>0x20000-size) return false; *host=Common::GuestMemory::HostAddress(address,size); return *host!=0; }
inline uint64_t once_cell=0,once_owner=0,once_other=0;
inline bool once_refused=false;
inline void AudioReportRegression() {
 using namespace Libs::Audio::AudioInternal;
 OutputReport submitted; submitted.accepted=true; submitted.submitted=1; submitted.bytes=4096; const auto fnv=submitted.fnv;
 Check(!submitted.Fail("fixture-late-stop",true) && !submitted.accepted && std::string_view(submitted.status)=="partial" && submitted.submitted==1 && submitted.bytes==4096 && submitted.fnv==fnv,"late failure preserves submitted effects and normalizes accepted");
 OutputReport cleared; cleared.accepted=true; cleared.clears=1;
 Check(!cleared.Fail("fixture-clear-stop",true) && !cleared.accepted && std::string_view(cleared.status)=="partial" && cleared.clears==1,"clear before stop is partial even without submission");
 OutputReport queued; queued.accepted=true; queued.queue_incremented=true;
 Check(!queued.Fail("fixture-queue-stop",true) && !queued.accepted && std::string_view(queued.status)=="partial" && queued.queue_incremented,"queue effect before failure is partial");
 OutputControl stop; stop.stopping=+[] { return true; }; OutputReport empty;
 Check(!stop.Check(empty) && !empty.accepted && std::string_view(empty.status)=="aborted" && empty.reason && !empty.submitted && !empty.clears && !empty.bytes,"pre-effect stop has no invented audio submission");
 Oracle("AUDIO_REPORT_CPU_CASE");
}
inline void AudioBackendCase() {
 using namespace Libs::Audio::AudioInternal;
 Libs::Audio::Initialize();
 const auto handle=AudioOutOpen(0,512,48000,Format::FloatStereo);
 Check(handle>0,"real main audio port");
 {
  std::array<float,1024> pcm{},expected{}; const std::array<float,2> gains{0.5f,0.25f};
  for (size_t i=0;i<512;++i) { pcm[i*2]=0.5f; pcm[i*2+1]=-0.25f; expected[i*2]=0.25f; expected[i*2+1]=-0.0625f; }
  const std::array<OutputParam,2> batch{{{handle,pcm.data(),gains.data()},{0,pcm.data(),gains.data()}}};
  OutputControl control; OutputReport invalid;
  AudioOutOutputsControlled(batch.data(),2,false,control,invalid);
  Check(invalid.reason && std::string_view(invalid.reason)=="AUDIOOUT2_PUSH_BACKEND_HANDLE" && !invalid.accepted && !invalid.submitted && !invalid.clears && !invalid.bytes && invalid.fnv==0xcbf29ce484222325ull,"whole audio batch prevalidated before first port effect");
  OutputReport query; const bool device=AudioOutHasDeviceControlled(handle,control,query); Check(!query.reason,"actual stream query");
  OutputReport output; AudioOutOutputsControlled(batch.data(),1,false,control,output);
  if (device) {
   uint64_t fnv=0xcbf29ce484222325ull; for (auto byte:std::as_bytes(std::span(expected))) fnv=(fnv^std::to_integer<uint8_t>(byte))*0x100000001b3ull;
   Check(!output.reason && output.accepted && output.submitted==1 && output.bytes==4096 && !output.no_device && !output.clears && output.fnv==fnv,"real audio submission owns the exact prepared PCM copy");
   std::printf("AUDIO_BACKEND_CASE submitted=1 bytes=4096 sound=UNQUALIFIED SDL_internal_bound=NOT_PROVEN\n");
  } else {
   Check(!output.reason && output.accepted && output.no_device==1 && !output.submitted && !output.bytes,"no device remains distinct from submission");
   std::printf("AUDIO_BACKEND_CASE submitted=NOT_RUN reason=no_device sound=UNQUALIFIED\n");
  }
  OutputControl stopped; stopped.stopping=+[] { return true; }; OutputReport aborted;
  AudioOutOutputsControlled(batch.data(),1,false,stopped,aborted);
  Check(aborted.reason && std::string_view(aborted.reason)=="AUDIOOUT2_PUSH_STOP" && !aborted.accepted && !aborted.submitted && !aborted.clears && !aborted.bytes,"already stopped backend makes no new effect");
 }
 AudioOutClose(handle);
 const auto speaker=AudioOutOpen(4,512,48000,Format::FloatMono); // AudioOut backend controller speaker type.
 Check(speaker>0,"real mono controller speaker port");
 const std::array<float,512> mono{};
 const OutputParam pad_pcm{speaker,mono.data(),nullptr};
 OutputControl control;
 OutputReport pad_report;
 AudioOutOutputsControlled(&pad_pcm,1,false,control,pad_report);
 const bool fallback_bytes=pad_report.submitted==0 ? pad_report.bytes==0 : pad_report.bytes==sizeof(mono);
 Check(!pad_report.reason && pad_report.accepted && pad_report.submitted+pad_report.no_device==1 && fallback_bytes,"keyboard-only controller speaker uses exact mono SDL bytes or no device");
 AudioOutClose(speaker);
 const auto vibration=AudioOutOpen(10,512,48000,Format::FloatStereo); // AudioOut backend vibration type.
 Check(vibration>0,"real stereo controller vibration port");
 const std::array<float,1024> stereo{};
 const OutputParam vibration_pcm{vibration,stereo.data(),nullptr};
 OutputReport vibration_report;
 AudioOutOutputsControlled(&vibration_pcm,1,false,control,vibration_report);
 Check(!vibration_report.reason && vibration_report.accepted && vibration_report.no_device==1 && !vibration_report.submitted && !vibration_report.bytes,"vibration without a physical controller is accepted without audible PCM");
 AudioOutClose(vibration);
 Libs::Audio::Shutdown();
}
inline bool OnceCallback(uint64_t routine,bool execute) {
 if (!execute) return routine==memory+0x300;
 PthreadSelectGuestThread(once_other);
 SysvCall contender{}; contender.gp[0]=once_cell; contender.gp[1]=routine; contender.rax=0xfeedface;
 const auto waiters=PthreadOnceWaitersForTest(); const char* error=nullptr; const auto start=std::chrono::steady_clock::now();
 const bool handled=PthreadCall("Posix::pthread_once",0,nullptr,contender,OncePointer,OnceCallback,nullptr,&error);
 once_refused=handled && error && std::string_view(error)=="PTHREAD_ONCE_CONTENDED_UNQUALIFIED" && contender.rax==0xfeedface && PthreadOnceWaitersForTest()==waiters && std::chrono::steady_clock::now()-start<std::chrono::seconds(1);
 PthreadSelectGuestThread(once_owner);
 return true;
}
inline void FontGenerateNumericRegression(RuntimeLinker* linker) {
 const auto before_handles=FontHandleForTest(0,nullptr),before_glyphs=FontGlyphForTest(0,nullptr);
 const auto cell=memory+0x1600,output=memory+0x1620;
 const auto opened=Invoke(Thunk(linker,"Font::FontOpenFontSet"),{0,0,0,0,cell});
 const auto token=*Common::GuestMemory::Pointer<const uint64_t>(cell,8); const void* host=nullptr;
 Check(opened.returned && opened.rax==0 && token && FontHandleForTest(token,&host)==before_handles+1 && host,"real valid font set producer");
 const auto& scale=Symbol(linker,"Font::FontSetScalePixel");
 SysvCall native{}; native.gp[0]=reinterpret_cast<uint64_t>(host); const uint32_t infinity=0x7f800000u; const float height=16.0f;
 std::memcpy(native.xmm[0],&infinity,4); std::memcpy(native.xmm[1],&infinity,4);
 reinterpret_cast<HleAdapterFn>(scale.hle_adapter)(scale.vaddr,&native);
 Check(!native.unsupported && native.rax==0,"set actual font scale to infinity without invoking numeric conversion");
 const uint64_t canary=0xfeedface12345678ull; std::memcpy(Common::GuestMemory::Pointer<void>(output,8),&canary,8); Check(*Common::GuestMemory::Pointer<const uint64_t>(output,8)==canary,"glyph output preimage");
 NativeWatchForTest("Font::FontGenerateCharGlyph");
 const auto refused=Invoke(Thunk(linker,"Font::FontGenerateCharGlyph"),{token,uint32_t('N'),0,output}); const auto after=*Common::GuestMemory::Pointer<const uint64_t>(output,8);
 Check(!refused.returned && refused.reason=="FONT_GENERATE_GLYPH_NUMERIC" && NativeEntriesForTest()==0 && after==canary && FontGlyphForTest(0,nullptr)==before_glyphs && FontHandleForTest(token,nullptr)==before_handles+1,"Generate valid font with infinite scale refuses before native, output and glyph token publication");
 const float width=8.0f; std::memcpy(native.xmm[0],&width,4); std::memcpy(native.xmm[1],&height,4); native.rax=0; reinterpret_cast<HleAdapterFn>(scale.hle_adapter)(scale.vaddr,&native);
 Check(!native.unsupported && native.rax==0 && Returned(Thunk(linker,"Font::FontCloseFont"),{token})==0 && FontHandleForTest(0,nullptr)==before_handles && FontGlyphForTest(0,nullptr)==before_glyphs,"font scale and all font/glyph owners restored");
 Oracle("FONT_GENERATE_NUMERIC_CASE");
}
inline void IndexSizeContracts(RuntimeLinker* linker) {
 const auto& symbol=Symbol(linker,"Gen5::AgcDcbSetIndexSize_0600");
 auto wrong=*symbol.hle_signature; wrong.count=3;
 Check(DescribeHle(symbol.dbg_name,symbol.hle_signature,symbol.versioned_name).admitted && !DescribeHle(symbol.dbg_name,&wrong,symbol.versioned_name).admitted && !DescribeHle(symbol.dbg_name,Symbol(linker,"NpManager::NpCheckCallback").hle_signature,symbol.versioned_name).admitted && !DescribeHle(symbol.dbg_name,symbol.hle_signature,"-KRzWekV120[Graphics5_v1][Graphics5_v1.2][Func]").admitted && !DescribeHle(symbol.dbg_name,symbol.hle_signature,"GIIW2J37e70[Graphics5_v1][Graphics5_v1.1][Func]").admitted,"IndexSize exact identity and typed arity only");
 const auto thunk=Thunk(linker,symbol.dbg_name),header=memory+0x4000,packet=memory+0x8000;
 std::array<uint64_t,7> image{}; std::array<uint32_t,8> initial{}; initial.fill(0xa5a5a5a5u);
 const auto reset=[&](uint64_t available=3,uint64_t callback=0,uint32_t reserved=0) { image={packet,packet+24,packet,packet+available*4,callback,callback ? UINT64_MAX : 0,uint64_t(0x6b6b6b6b00000000ull)|reserved}; std::memcpy(Common::GuestMemory::Pointer<void>(header,56),image.data(),56); std::memcpy(Common::GuestMemory::Pointer<void>(packet-4,32),initial.data(),32); };
 const auto unchanged=[&] { return std::memcmp(Common::GuestMemory::Pointer<const void>(header,56),image.data(),56)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(packet-4,32),initial.data(),32)==0; };
 const auto success=[&](uint64_t a,uint64_t b,uint64_t c,uint32_t word) { auto expected=image; expected[2]=packet+12; auto output=initial; output[1]=0xc0017a00u; output[2]=0x20000243u; output[3]=word; Check(Returned(thunk,{header,a,b,c,UINT64_MAX,UINT64_MAX})==packet && std::memcmp(Common::GuestMemory::Pointer<const void>(header,56),expected.data(),56)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(packet-4,32),output.data(),32)==0,"IndexSize literal packet full header padding and canaries"); };
 reset(); success(0,0,0,0x400); reset(3,UINT64_MAX); success(1,2,1,0x4481); reset(); success(0xffffffff000000ffull,UINT64_MAX,UINT64_MAX,0x44c3);
 // Packet masks alone do not prove narrowing: audited signature and dispatcher uint32_t casts are reviewed separately.
 const auto refused=[&](const char* reason) { const auto result=Invoke(thunk,{header,0,0,0}); Check(!result.returned && result.reason==reason && unchanged(),"IndexSize exact refusal and complete nonmutation"); };
 reset(); Check(Returned(thunk,{0,0,0,0,UINT64_MAX,UINT64_MAX})==0 && unchanged(),"IndexSize NULL native result");
 const auto never_map=+[](uint64_t,uint64_t,bool,uint64_t*) { Check(false,"IndexSize NULL must not map"); return false; };
 const auto never_outputs=+[](uint64_t,uint64_t,uint64_t)->const char* { Check(false,"IndexSize must not validate outputs"); return "unreachable"; };
 uint64_t direct=0xfeedface; Check(!Agc::AgcUnknownKRzWekV120Guest(0,0,0,0,never_map,never_outputs,&direct) && direct==0,"IndexSize direct NULL precedes map and authority");
 const auto read_only_map=+[](uint64_t address,uint64_t bytes,bool write,uint64_t* host) { Check(!write,"IndexSize exhaustion must not map writable"); const auto* source=Common::GuestMemory::Pointer<const void>(address,bytes); *host=reinterpret_cast<uint64_t>(source); return source!=nullptr; };
 for(uint64_t available:{0,2}) { reset(available); direct=0xfeedface; Check(!Agc::AgcUnknownKRzWekV120Guest(header,0,0,0,read_only_map,never_outputs,&direct) && direct==0 && unchanged(),"IndexSize exhausted helper skips authority and writes"); Check(Returned(thunk,{header,0,0,0})==0 && unchanged(),"IndexSize exhausted thunk native NULL"); }
 reset(2); Check(VM::ProtectGuestMemory(header,0x4000,Common::VirtualMemory::Mode::Read) && VM::ProtectGuestMemory(packet,0x4000,Common::VirtualMemory::Mode::Read),"IndexSize exhausted header and packet RO"); Check(Returned(thunk,{header,0,0,0})==0 && unchanged(),"IndexSize exhausted readonly outputs need no writable validation"); Check(VM::ProtectGuestMemory(header,0x4000,Common::VirtualMemory::Mode::ReadWrite) && VM::ProtectGuestMemory(packet,0x4000,Common::VirtualMemory::Mode::ReadWrite),"IndexSize exhaustion protections restored");
 reset(3,0,UINT32_MAX); Check(Returned(thunk,{header,0,0,0})==0 && unchanged(),"IndexSize reserved saturation"); reset(2,1); refused("AGC_UNKNOWN_KRZ_GROW_CALLBACK_UNQUALIFIED");
 reset(); direct=0xfeedface; const char* error=Agc::AgcUnknownKRzWekV120Guest(header,0,0,0,read_only_map,nullptr,&direct); Check(error && std::string_view(error)=="AGC_GUEST_OUTPUT_AUTHORITY" && direct==0xfeedface && unchanged(),"IndexSize sufficient helper outputsNULL refuses before writable mapping");
 reset(); Check(VM::ProtectGuestMemory(packet,0x4000,Common::VirtualMemory::Mode::Read),"IndexSize packet RO"); refused("AGC_UNKNOWN_KRZ_OUTPUT"); Check(VM::ProtectGuestMemory(packet,0x4000,Common::VirtualMemory::Mode::ReadWrite),"IndexSize packet restored");
 reset(); Check(VM::ProtectGuestMemory(header,0x4000,Common::VirtualMemory::Mode::Read),"IndexSize cursor RO"); refused("AGC_UNKNOWN_KRZ_OUTPUT"); Check(VM::ProtectGuestMemory(header,0x4000,Common::VirtualMemory::Mode::ReadWrite),"IndexSize cursor restored");
 reset(); image={header+52,header+64,header+52,header+64,0,0,0}; std::memcpy(Common::GuestMemory::Pointer<void>(header,56),image.data(),56); refused("AGC_UNKNOWN_KRZ_HEADER_ALIAS");
 reset(); image={thunk,thunk+12,thunk,thunk+12,0,0,0}; std::memcpy(Common::GuestMemory::Pointer<void>(header,56),image.data(),56); refused("AGC_UNKNOWN_KRZ_OUTPUT_CODE");
 const auto boundary=VM::AllocateRuntimeMemory(0,0x8000,Common::VirtualMemory::Mode::ReadWrite,"fixture-index-size-boundary"); Check(boundary,"IndexSize boundary allocation");
 reset(); const auto edge=boundary+0x4000-8; const std::array<uint32_t,2> prefix{0x12345678,0xabcdef01}; std::memcpy(Common::GuestMemory::Pointer<void>(edge,8),prefix.data(),8); image={edge,edge+12,edge,edge+12,0,0,0}; std::memcpy(Common::GuestMemory::Pointer<void>(header,56),image.data(),56); Check(VM::ProtectGuestMemory(boundary+0x4000,0x4000,Common::VirtualMemory::Mode::NoAccess),"IndexSize last DWORD inaccessible"); refused("AGC_UNKNOWN_KRZ_OUTPUT"); Check(std::memcmp(Common::GuestMemory::Pointer<const void>(edge,8),prefix.data(),8)==0 && VM::FreeGuestMemory(boundary,0x8000),"IndexSize accessible prefix unchanged and boundary freed");
 int64_t physical=0; void* mapping=nullptr; void* alias_mapping=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x4000,0x4000,11,&physical)==0 && VM::KernelMapDirectMemory(&mapping,0x4000,0xf3,0,physical,0x4000)==0 && VM::KernelMapDirectMemory(&alias_mapping,0x4000,0xf3,0,physical,0x4000)==0,"IndexSize real Direct aliases");
 const auto base=reinterpret_cast<uint64_t>(mapping),alias=reinterpret_cast<uint64_t>(alias_mapping),direct_header=base+0x100,direct_packet=alias+0x134;
 const std::array<uint64_t,7> direct_image{direct_packet,direct_packet+12,direct_packet,direct_packet+12,0,0,0}; std::memcpy(Common::GuestMemory::Pointer<void>(direct_header,56),direct_image.data(),56); std::array<uint8_t,0x4000> saved{}; std::memcpy(saved.data(),Common::GuestMemory::Pointer<const void>(base,0x4000),0x4000); const auto alias_refused=Invoke(thunk,{direct_header,0,0,0}); Check(!alias_refused.returned && alias_refused.reason=="AGC_UNKNOWN_KRZ_HEADER_ALIAS" && std::memcmp(Common::GuestMemory::Pointer<const void>(base,0x4000),saved.data(),0x4000)==0,"IndexSize physical alias touches header suffix52 and preserves complete backing");
 Check(VM::KernelMunmap(base,0x4000)==0 && VM::KernelMunmap(alias,0x4000)==0 && VM::KernelCheckedReleaseDirectMemory(physical,0x4000)==0,"IndexSize Direct mappings and backing released");
 Oracle("AGC_INDEX_SIZE_CHECKS_PASS");
}
inline void WaitRegMemContracts(RuntimeLinker* linker) {
 const auto dcb=Thunk(linker,"Gen5::AgcDcbWaitRegMem"),acb=Thunk(linker,"Gen5::AgcAcbWaitRegMem"),header=memory+0x4000,packet=memory+0x8000,target=memory+0xc000,slots_at=memory+0x6000,snapshot_at=memory+0x6100;
 // Entry RSP is8 mod16: DCB pushes24, ACB pads8 and pushes16; both call aligned.
 const auto make_entry=[&](uint64_t thunk,unsigned count) { Code code; if(count==2) code.B({0x48,0x83,0xec,8}); code.Mov(10,slots_at); for(int i=int(count)-1;i>=0;--i) code.B({0x49,0x8b,0x42,uint8_t(i*8),0x50}); code.Mov(0,thunk); code.B({0xff,0xd0}); code.Mov(10,snapshot_at); for(unsigned i=0;i<count;++i) code.B({0x48,0x8b,0x54,0x24,uint8_t(i*8),0x49,0x89,0x52,uint8_t(i*8)}); code.B({0x48,0x83,0xc4,24,0xc3}); return code.Load(count==2 ? "fixture-wait-acb-two-slots" : "fixture-wait-dcb-three-slots"); };
 const auto dcb_entry=make_entry(dcb,3),acb_entry=make_entry(acb,2);
 std::array<uint64_t,7> image{}; std::array<uint64_t,3> slots{1,0xffffffffu,0x190}; std::array<uint32_t,20> initial{}; initial.fill(0xa5a5a5a5u);
 const auto reset=[&](uint64_t available=16,uint64_t callback=0) { image={packet,packet+72,packet,packet+available*4,callback,0,0}; std::memcpy(Common::GuestMemory::Pointer<void>(header,56),image.data(),56); std::memcpy(Common::GuestMemory::Pointer<void>(packet-4,80),initial.data(),80); std::memset(Common::GuestMemory::Pointer<void>(target,64),0x6b,64); std::memcpy(Common::GuestMemory::Pointer<void>(slots_at,24),slots.data(),24); std::memset(Common::GuestMemory::Pointer<void>(snapshot_at,24),0xa5,24); };
 const auto unchanged=[&] { return std::memcmp(Common::GuestMemory::Pointer<const void>(header,56),image.data(),56)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(packet-4,80),initial.data(),80)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(slots_at,24),slots.data(),24)==0; };
 const auto success=[&](uint64_t size,const std::vector<uint32_t>& words,uint64_t address=0) { const auto result=Returned(dcb_entry,{header,size,0x103,0x100,0x100,address}); auto expected=image; expected[2]=packet+words.size()*4; auto output=initial; std::copy(words.begin(),words.end(),output.begin()+1); Check(result==packet && std::memcmp(Common::GuestMemory::Pointer<const void>(header,56),expected.data(),56)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(packet-4,80),output.data(),80)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(snapshot_at,24),slots.data(),24)==0,"Wait exact full packet/cursor, three real ABI slots and canaries"); };
 reset(); success(0,{0xc0027904u,0x342,0xc8010000u,0,0xc0053c00u,0x13,0,0,1,0xffffffffu,0x19,0xc0017904u,0x342,0xc8000000u});
 slots={0x1122334455667788ull,0xffeeddccbbaa0099ull,0x190}; reset(); success(0x101,{0xc0027904u,0x342,0xc8020000u,0,0xc0079300u,0x13,0,0,0x55667788,0x11223344,0xbbaa0099,0xffeeddcc,0x19,0xc0017904u,0x342,0xc8000000u});
 const auto refused=[&](uint64_t entry,uint64_t size,uint64_t address,const char* reason,uint64_t compare=3) { const auto result=entry==acb_entry ? Invoke(entry,{header,size,compare,0,address,slots[0]}) : Invoke(entry,{header,size,compare,0x100,0x100,address}); Check(!result.returned && result.reason==reason && unchanged(),"Wait refusal exact reason without header packet or slot mutation"); };
 for(uint64_t address:{1,2,3}) { reset(); refused(dcb_entry,0,address,"AGC_WAIT_REG_MEM_ADDRESS"); }
 for(uint64_t address:{1,7}) { reset(); refused(dcb_entry,0x101,address,"AGC_WAIT_REG_MEM_ADDRESS"); }
 slots={0xffffffffu,0x190,0xfeedface}; reset(); { const auto result=Returned(acb_entry,{header,0x100,0x103,0x100,target,1}); auto expected=image; expected[2]=packet+56; auto output=initial; const std::array<uint32_t,14> words{0xc0027904u,0x342,0xc8010000u|uint32_t(target>>32),uint32_t(target),0xc0053c00u,0x13,uint32_t(target),uint32_t(target>>32),1,0xffffffffu,0x19,0xc0017904u,0x342,0xc8000000u}; std::copy(words.begin(),words.end(),output.begin()+1); Check(result==packet && std::memcmp(Common::GuestMemory::Pointer<const void>(header,56),expected.data(),56)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(packet-4,80),output.data(),80)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(snapshot_at,16),slots.data(),16)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(slots_at,24),slots.data(),24)==0,"ACB referenceGP5 and exactly two ABI stack slots encode fixed op0"); }
 reset(); refused(acb_entry,0,0,"AGC_WAIT_REG_MEM_ADDRESS");
 reset(); refused(dcb_entry,0,Common::GuestMemory::Domain,"AGC_WAIT_REG_MEM_ADDRESS");
 const auto boundary=VM::AllocateRuntimeMemory(0,0x8000,Common::VirtualMemory::Mode::ReadWrite,"fixture-wait-width-boundary"); Check(boundary && VM::ProtectGuestMemory(boundary+0x4000,0x4000,Common::VirtualMemory::Mode::NoAccess),"Wait protected boundary");
 slots={0x1122334455667788ull,0xffeeddccbbaa0099ull,0x190}; reset(); success(0x101,{0xc0027904u,0x342,0xc8020000u|uint32_t((target+4)>>32),uint32_t(target+4),0xc0079300u,0x13,uint32_t(target),uint32_t(target>>32),0x55667788,0x11223344,0xbbaa0099,0xffeeddcc,0x19,0xc0017904u,0x342,0xc8000000u},target+4);
 reset(); refused(dcb_entry,0x101,boundary+0x4000,"AGC_WAIT_REG_MEM_ADDRESS",0);
 reset(); refused(dcb_entry,0,boundary+0x4000,"AGC_WAIT_REG_MEM_ADDRESS",0);
 Check(VM::FreeGuestMemory(boundary,0x8000),"Wait boundary released");
 reset(13); Check(Returned(dcb_entry,{header,0,3,0,0,UINT64_MAX})==0 && unchanged(),"Wait exhaustion native NULL precedes address access");
 reset(13,1); refused(dcb_entry,0,UINT64_MAX,"AGC_WAIT_REG_MEM_GROW_CALLBACK_UNQUALIFIED");
 reset(); refused(dcb_entry,0,packet,"AGC_WAIT_REG_MEM_ADDRESS_ALIAS");
 reset(); Check(VM::ProtectGuestMemory(packet,0x4000,Common::VirtualMemory::Mode::Read),"Wait packet RO"); refused(dcb_entry,0,0,"AGC_WAIT_REG_MEM_OUTPUT"); Check(VM::ProtectGuestMemory(packet,0x4000,Common::VirtualMemory::Mode::ReadWrite),"Wait packet protection restored");
 reset(); image={dcb_entry,dcb_entry+72,dcb_entry,dcb_entry+64,0,0,0}; std::memcpy(Common::GuestMemory::Pointer<void>(header,56),image.data(),56); refused(dcb_entry,0,0,"AGC_WAIT_REG_MEM_OUTPUT_CODE");
 Oracle("AGC_WAIT_REG_MEM_CHECKS_PASS");
}
inline void ReleaseMemContracts(RuntimeLinker* linker) {
 const auto& symbol=Symbol(linker,"Gen5::AgcCbReleaseMem");
 Check(DescribeHle(symbol.dbg_name,symbol.hle_signature,symbol.versioned_name).admitted && !DescribeHle(symbol.dbg_name,symbol.hle_signature,"wrong[Graphics5_v1][Graphics5_v1.1][Func]").admitted,"ReleaseMem exact typed NID");
 const auto thunk=Thunk(linker,symbol.dbg_name),header=memory+0x4000,packet=memory+0x8000,target=memory+0xc000,slots_at=memory+0x6000,snapshot_at=memory+0x6100;
 // Entry RSP is8 mod16: pad8 plus six reversed pushes preserve SysV call alignment.
 Code code; code.B({0x48,0x83,0xec,8}); code.Mov(10,slots_at);
 for(int i=5;i>=0;--i) code.B({0x49,0x8b,0x42,uint8_t(i*8),0x50});
 code.Mov(0,thunk); code.B({0xff,0xd0}); code.Mov(10,snapshot_at);
 for(unsigned i=0;i<6;++i) code.B({0x48,0x8b,0x54,0x24,uint8_t(i*8),0x49,0x89,0x52,uint8_t(i*8)});
 code.B({0x48,0x83,0xc4,56,0xc3}); const auto entry=code.Load("fixture-release-six-stack-slots");
 std::array<uint64_t,7> image{}; std::array<uint64_t,6> slots{1,1,0,1,0,0}; std::array<uint32_t,18> initial{}; initial.fill(0xa5a5a5a5u);
 const auto reset=[&](uint64_t available=8,uint64_t callback=0) { image={packet,packet+40,packet,packet+available*4,callback,0,0}; std::memcpy(Common::GuestMemory::Pointer<void>(header,56),image.data(),56); std::memcpy(Common::GuestMemory::Pointer<void>(packet-4,72),initial.data(),72); std::memset(Common::GuestMemory::Pointer<void>(target,64),0x6b,64); std::memcpy(Common::GuestMemory::Pointer<void>(slots_at,48),slots.data(),48); std::memset(Common::GuestMemory::Pointer<void>(snapshot_at,48),0xa5,48); };
 const auto unchanged=[&] { return std::memcmp(Common::GuestMemory::Pointer<const void>(header,56),image.data(),56)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(packet-4,72),initial.data(),72)==0; };
 const auto success=[&](uint64_t address,uint64_t dst,const std::array<uint32_t,8>& words) { const auto result=Returned(entry,{header,0x2d,0,dst,0,address}); auto expected=image; expected[2]=packet+32; auto output=initial; std::copy(words.begin(),words.end(),output.begin()+1); const auto* bytes=Common::GuestMemory::Pointer<const uint8_t>(target,64); Check(result==packet && std::memcmp(Common::GuestMemory::Pointer<const void>(header,56),expected.data(),56)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(packet-4,72),output.data(),72)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(slots_at,48),slots.data(),48)==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(snapshot_at,48),slots.data(),48)==0 && std::all_of(bytes,bytes+64,[](uint8_t x) { return x==0x6b; }),"ReleaseMem exact packet/cursor only, six ABI slots and deferred target intact"); };
 const auto refused=[&](uint64_t address,const char* reason,uint64_t dst=1) { const auto result=Invoke(entry,{header,0x2d,0,dst,0,address}); Check(!result.returned && result.reason==reason && unchanged() && std::memcmp(Common::GuestMemory::Pointer<const void>(slots_at,48),slots.data(),48)==0,"ReleaseMem refusal precedes any packet/cursor/slot mutation"); };
 reset(); success(0,1,{0xc0064900u,0x52d,0x20010000u,0,0,1,0,0});
 for(uint64_t address:{1,2,3}) { reset(); refused(address,"AGC_RELEASE_MEM_DESTINATION"); }
 slots={0x103,0x1122334455667788ull,0x10000,0x10002,0x100,0}; reset(); success(target,0x101,{0xc0064900u,0x52d,0x60010000u,uint32_t(target),uint32_t(target>>32),0x55667788,0x11223344,0});
 const auto boundary=VM::AllocateRuntimeMemory(0,0x8000,Common::VirtualMemory::Mode::ReadWrite,"fixture-release-width-boundary"); Check(boundary && VM::ProtectGuestMemory(boundary+0x4000,0x4000,Common::VirtualMemory::Mode::NoAccess),"ReleaseMem protected width boundary");
 reset(); refused(boundary+0x3ffc,"AGC_RELEASE_MEM_DESTINATION",0x101);
 slots={0x105,0,0x10001,0x10002,0x100,0}; reset(); success(target,0x101,{0xc0064900u,0x52d,0xa0010000u,uint32_t(target),uint32_t(target>>32),0x20001,0,0});
 reset(); refused(boundary+0x3ffc,"AGC_RELEASE_MEM_DESTINATION",0x101);
 slots[3]=0x10000; reset(); refused(boundary+0x4000,"AGC_RELEASE_MEM_DESTINATION",0x101);
 Check(VM::FreeGuestMemory(boundary,0x8000),"ReleaseMem boundary released");
 slots={1,1,0,1,0x104,0}; reset(); success(UINT64_MAX,1,{0xc0064900u,0x52d,0x24010000u,0,0,0,0,0});
 slots={1,1,0,1,0,0}; reset(); success(1,0,{0xc0064900u,0x52d,0x20000000u,0,0,1,0,0});
 reset(7); Check(Returned(entry,{header,0x2d,0,1,0,UINT64_MAX})==0 && unchanged(),"ReleaseMem native exhaustion NULL before destination read");
 reset(7,1); refused(UINT64_MAX,"AGC_RELEASE_MEM_GROW_CALLBACK_UNQUALIFIED");
 reset(); refused(packet,"AGC_RELEASE_MEM_DESTINATION_ALIAS");
 reset(); Check(VM::ProtectGuestMemory(packet,0x4000,Common::VirtualMemory::Mode::Read),"ReleaseMem packet RO"); refused(0,"AGC_RELEASE_MEM_OUTPUT"); Check(VM::ProtectGuestMemory(packet,0x4000,Common::VirtualMemory::Mode::ReadWrite),"ReleaseMem packet protection restored");
 reset(); image={entry,entry+40,entry,entry+32,0,0,0}; std::memcpy(Common::GuestMemory::Pointer<void>(header,56),image.data(),56); refused(0,"AGC_RELEASE_MEM_OUTPUT_CODE");

 int64_t physical=0;
 void* mapped=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x4000,0x4000,12,&physical)==0 &&
       VM::KernelMapDirectMemory(&mapped,0x4000,0xf3,0,physical,0x4000)==0 && mapped,"reference clock has a Direct Onion target");
 const auto page=reinterpret_cast<uint64_t>(mapped), clock=page+0xb80;
 constexpr uint64_t sentinel=0x1122334455667788ull;
 *Common::GuestMemory::Pointer<uint64_t>(clock,8)=sentinel;
 Check(VM::ProtectGuestHostMemory(page,0x4000,Common::VirtualMemory::Mode::Read),"protect the host view of a logically writable clock");
 slots={3,0,0,1,0,0};
 reset();
 const auto other_action=Invoke(entry,{header,0x2d,0,1,0,clock});
 Check(!other_action.returned && other_action.reason=="AGC_RELEASE_MEM_DESTINATION" && unchanged(),
       "other ReleaseMem control retains live host-write admission");
 Check(Returned(entry,{header,0x28,0,1,0,clock})==packet &&
       *Common::GuestMemory::Pointer<const uint64_t>(clock,8)==sentinel &&
       *Common::GuestMemory::Pointer<const uint64_t>(header+16,8)==packet+32,
       "reference-clock constructor advances the cursor and leaves the protected Direct target untouched");
 const std::array<uint32_t,8> reference_clock{0xc0064900u,0x528,0x60010000u,uint32_t(clock),uint32_t(clock>>32),0,0,0};
 Check(std::memcmp(Common::GuestMemory::Pointer<const void>(packet,32),reference_clock.data(),32)==0,
       "reference-clock constructor publishes the exact CP packet");
 Check(VM::ProtectGuestHostMemory(page,0x4000,Common::VirtualMemory::Mode::ReadWrite) &&
       VM::KernelMprotect(mapped,0x4000,0x31)==0,"remove logical CPU write right from the clock");
 reset();
 const auto no_right=Invoke(entry,{header,0x28,0,1,0,clock});
 Check(!no_right.returned && no_right.reason=="AGC_RELEASE_MEM_DESTINATION" && unchanged(),
       "reference clock still requires logical CPU write rights");
 Check(VM::KernelMunmap(page,0x4000)==0 && VM::KernelReleaseDirectMemory(physical,0x4000)==0,"release clock fixture view and allocation");
 Oracle("AGC_RELEASE_MEM_CHECKS_PASS");
}
inline void ShRegisterRangeContracts(RuntimeLinker* linker) {
 const auto& symbol=Symbol(linker,"Gen5::AgcCbSetShRegisterRangeDirect");
 Check(DescribeHle(symbol.dbg_name,symbol.hle_signature,symbol.versioned_name).admitted && !DescribeHle(symbol.dbg_name,symbol.hle_signature,"wrong[Graphics5_v1][Graphics5_v1.1][Func]").admitted,"SH range exact typed NID");
 const auto thunk=Thunk(linker,symbol.dbg_name),header=memory+0x4000,packet=memory+0x8000,input=memory+0x6000;
 std::array<uint64_t,7> image{};
 std::array<uint32_t,18> initial{}; for(size_t i=0;i<initial.size();++i) initial[i]=0x13570000u+uint32_t(i)*0x101u;
 const auto reset=[&](uint64_t available=16,uint64_t callback=0) { image={packet,packet+72,packet,packet+available*4,callback,0,0}; std::memcpy(Common::GuestMemory::Pointer<void>(header,56),image.data(),56); std::memcpy(Common::GuestMemory::Pointer<void>(packet-4,72),initial.data(),72); };
 const auto header_is=[&](uint64_t cursor) { auto expected=image; expected[2]=cursor; return std::memcmp(Common::GuestMemory::Pointer<const void>(header,56),expected.data(),56)==0; };
 const auto packet_is=[&](std::initializer_list<uint32_t> words) { auto expected=initial; std::copy(words.begin(),words.end(),expected.begin()+1); return std::memcmp(Common::GuestMemory::Pointer<const void>(packet-4,72),expected.data(),72)==0; };
 reset(); Check(Returned(thunk,{header,0x240,0,14,UINT64_MAX,UINT64_MAX})==packet && header_is(packet+64) && packet_is({0xc00e7600u,0x240}),"NULL14 reserves64, writes8, preserves56 nonuniform payload and exterior canaries");
 const std::array<uint32_t,2> values{0x10203040u,0xabcdef01u}; std::memcpy(Common::GuestMemory::Pointer<void>(input,8),values.data(),8);
 reset(); Check(Returned(thunk,{header,0x12340240,input,2})==packet && header_is(packet+16) && packet_is({0xc0027600u,0x240,values[0],values[1]}) && std::memcmp(Common::GuestMemory::Pointer<const void>(input,8),values.data(),8)==0,"nonNULL copies exact payload and native offset low16");
 reset(); Check(Returned(thunk,{header,0x240,UINT64_MAX,0})==packet && header_is(packet+8) && packet_is({0xc0007600u,0x240}),"count0 never reads inaccessible values");
 reset(15); Check(Returned(thunk,{header,0x240,UINT64_MAX,14})==0 && header_is(packet) && packet_is({}),"insufficient capacity returns native NULL before values read and preserves output");
 const auto refused=[&](uint64_t values_address,uint64_t count,const char* reason) { const auto result=Invoke(thunk,{header,0x240,values_address,count}); Check(!result.returned && result.reason==reason && header_is(packet) && packet_is({}),"SH range refusal preserves header packet and canaries"); };
 reset(); refused(UINT64_MAX,UINT32_MAX,"AGC_SH_RANGE_COUNT_OVERFLOW");
 reset(15); Check(Returned(thunk,{header,0x240,UINT64_MAX,0x3fff})==0 && header_is(packet) && packet_is({}),"maximum PM4 count is representable and exhaustion precedes values read");
 reset(); refused(UINT64_MAX,0x4000,"AGC_SH_RANGE_PACKET_SHAPE");
 reset(); refused(packet+8,2,"AGC_SH_RANGE_VALUES_ALIAS");
 reset(); Check(VM::ProtectGuestMemory(packet,0x4000,Common::VirtualMemory::Mode::Read),"SH packet logical RO"); refused(0,14,"AGC_SH_RANGE_OUTPUT"); Check(VM::ProtectGuestMemory(packet,0x4000,Common::VirtualMemory::Mode::ReadWrite),"SH packet write protection restored");
 Oracle("AGC_SH_RANGE_CHECKS_PASS");
}
inline void FusedShaderSizeContracts(RuntimeLinker* linker,uint64_t tls) {
 const auto& symbol=Symbol(linker,"Gen5::AgcGetFusedShaderSize");
 Check(DescribeHle(symbol.dbg_name,symbol.hle_signature,symbol.versioned_name).admitted && !DescribeHle(symbol.dbg_name,symbol.hle_signature,"wrong[Graphics5_v1][Graphics5_v1.1][Func]").admitted && !DescribeHle(symbol.dbg_name,Symbol(linker,"NpManager::NpCheckCallback").hle_signature,symbol.versioned_name).admitted,"fused size exact NID and typed signature only");
 const auto thunk=Thunk(linker,symbol.dbg_name),output=memory+0x4008;
 int64_t physical=0; void* mapped=nullptr; void* alias_mapping=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x8000,0x4000,11,&physical)==0 && VM::KernelMapDirectMemory(&mapped,0x8000,0xf3,0,physical,0x4000)==0 && mapped && VM::KernelMapDirectMemory(&alias_mapping,0x8000,0xf3,0,physical,0x4000)==0 && alias_mapping,"real Garlic Direct type11/f3 metadata and alias");
 const auto base=reinterpret_cast<uint64_t>(mapped),alias=reinterpret_cast<uint64_t>(alias_mapping),front=base+0x210,back=base+0x4400;
 VM::VirtualQueryInfo metadata_info{}; Check(VM::KernelVirtualQuery(reinterpret_cast<void*>(front),0,&metadata_info,sizeof(metadata_info))==0 && metadata_info.is_direct && metadata_info.memory_type==11 && metadata_info.protection==0xf3,"metadata class matches real Garlic Direct GPU-capable inputs");
 Shader a{},b{}; std::memset(&a,0xf1,sizeof(a)); std::memset(&b,0xf1,sizeof(b));
 const auto inputs=[&](uint8_t first,uint8_t second,uint8_t count) { a.type=first; b.type=second; b.num_sh_registers=count; std::memcpy(Common::GuestMemory::Pointer<void>(front,sizeof(a)),&a,sizeof(a)); std::memcpy(Common::GuestMemory::Pointer<void>(back,sizeof(b)),&b,sizeof(b)); };
 const auto poison=[](uint64_t address) { std::memset(Common::GuestMemory::Pointer<void>(address-8,32),0xa5,32); };
 const auto result_is=[](uint64_t address,uint64_t size) { std::array<uint64_t,4> words{}; std::memcpy(words.data(),Common::GuestMemory::Pointer<const void>(address-8,32),32); return words==std::array<uint64_t,4>{0xa5a5a5a5a5a5a5a5ull,size,4,0xa5a5a5a5a5a5a5a5ull}; };
 inputs(4,6,255); poison(output); NativeWatchForTest(symbol.dbg_name.c_str());
 Check(Returned(thunk,{output,front,back,UINT64_MAX,UINT64_MAX,UINT64_MAX})==0 && NativeEntriesForTest()==1 && result_is(output,2040) && std::memcmp(Common::GuestMemory::Pointer<const void>(front,sizeof(a)),&a,sizeof(a))==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(back,sizeof(b)),&b,sizeof(b))==0,"GS255 uses only three fields, ignores poisoned embedded pointers/extras and writes exact16");
 inputs(5,7,0); poison(output); Check(Returned(thunk,{output,front,back})==0 && NativeEntriesForTest()==2 && result_is(output,0),"HS zero still stores size0 and align4 with both canaries");
 const auto refused=[&](uint64_t dst,uint64_t first,uint64_t second,const char* reason,uint64_t entry=0) {
  poison(output); NativeWatchForTest(symbol.dbg_name.c_str()); const auto result=Invoke(entry ? entry : thunk,{dst,first,second});
  const auto* bytes=Common::GuestMemory::Pointer<const uint8_t>(output-8,32);
  Check(!result.returned && result.reason.find(reason)!=std::string::npos && NativeEntriesForTest()==0 && std::all_of(bytes,bytes+32,[](uint8_t v) { return v==0xa5; }),"fused size unsafe destination/input refuses before native and preserves output");
 };
 Check(VM::KernelMprotect(mapped,0x8000,0xf2)==0 && VM::KernelMprotect(alias_mapping,0x8000,0xf2)==0,"published metadata may be CPU_WRITE without CPU_READ");
 Check(VM::KernelVirtualQuery(reinterpret_cast<void*>(front),0,&metadata_info,sizeof(metadata_info))==0 && metadata_info.is_direct && metadata_info.protection==0xf2,"write-only logical CPU protection is exact"); poison(output); NativeWatchForTest(symbol.dbg_name.c_str());
 Check(Returned(thunk,{output,front,back})==0 && NativeEntriesForTest()==1 && result_is(output,0),"published CP read accepts CPU_WRITE and copies exact16");
 Check(VM::KernelMprotect(mapped,0x8000,0xf0)==0 && VM::KernelMprotect(alias_mapping,0x8000,0xf0)==0,"GPU-only metadata has no CPU read authority"); refused(output,front,back,"AGC_SET_FLIP_OUTPUT_RIGHTS");
 Check(VM::KernelMprotect(mapped,0x8000,0xf3)==0 && VM::KernelMprotect(alias_mapping,0x8000,0xf3)==0,"restore metadata CPU_RW before remaining fixture cases");
 int64_t held_physical=0; void* held_mapping=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x4000,0x4000,11,&held_physical)==0 && VM::KernelMapDirectMemory(&held_mapping,0x4000,0xf3,0,held_physical,0x4000)==0 && held_mapping,"separate Direct output avoids retaining either metadata page");
 const auto held_output=reinterpret_cast<uint64_t>(held_mapping)+0x108; poison(held_output); auto held_owner=VM::RetainDirectPm4Root(held_output,4); Check(bool(held_owner),"real PM4 root retains all16 output bytes");
 refused(held_output,front,back,"AGC_SET_FLIP_CPU_DESTINATION"); const auto* held_bytes=Common::GuestMemory::Pointer<const uint8_t>(held_output-8,32); Check(std::all_of(held_bytes,held_bytes+32,[](uint8_t v) { return v==0xa5; }),"retained output and exterior canaries unchanged before native"); held_owner.reset();
 Check(Returned(thunk,{held_output,front,back})==0 && NativeEntriesForTest()==1 && result_is(held_output,0),"same Direct output succeeds after owner release"); Check(VM::KernelMunmap(reinterpret_cast<uint64_t>(held_mapping),0x4000)==0 && VM::KernelCheckedReleaseDirectMemory(held_physical,0x4000)==0,"retained output mapping and physical backing released");
 Code return_cell; return_cell.Mov(4,memory+0x1a008); return_cell.B({0x48,0x8d,0x7c,0x24,0xf8}); return_cell.Mov(6,front); return_cell.Mov(2,back); return_cell.Mov(0,thunk); return_cell.B({0xff,0xd0,0xc3});
 refused(0,front,back,"AGC_FUSED_SIZE_RETURN_CELL_REFUSED",return_cell.Load("fixture-fused-size-return-cell"));
 refused(0,0,0,"AGC_FUSED_SIZE_DST_NULL"); refused(output,0,UINT64_MAX,"AGC_FUSED_SIZE_FRONT_NULL"); refused(output,UINT64_MAX,0,"AGC_FUSED_SIZE_BACK_NULL");
 refused(output,UINT64_MAX,back,"AGC_FUSED_SIZE_INPUT_BOUNDS"); refused(Common::GuestMemory::Domain-8,front,back,"AGC_FUSED_SIZE_OUTPUT_BOUNDS"); refused(tls & ~uint64_t(0x3fff),front,back,"RESOURCE_OVERLAP_REFUSED");
 const auto gap=VM::AllocateRuntimeMemory(0,0x8000,Common::VirtualMemory::Mode::ReadWrite,"fixture-fused-size-boundary"),edge=gap+0x4000-92;
 Check(gap && VM::ProtectGuestMemory(gap+0x4000,0x4000,Common::VirtualMemory::Mode::NoAccess),"type byte readable while later count is NoAccess");
 uint8_t type=4; std::memcpy(Common::GuestMemory::Pointer<void>(edge+90,1),&type,1);
 NativeWatchForTest(symbol.dbg_name.c_str()); const auto mismatch=Returned(thunk,{UINT64_MAX,front,edge});
 Check(mismatch==uint64_t(int64_t(int32_t(0x8a6c0008u))) && NativeEntriesForTest()==1,"mismatch reaches real native without reading count or following invalid nonNULL output");
 type=7; std::memcpy(Common::GuestMemory::Pointer<void>(edge+90,1),&type,1); refused(output,front,edge,"RIGHTS");
 refused(output,gap+0x4000-90,back,"RIGHTS");
 Check(VM::ProtectGuestMemory(gap,0x4000,Common::VirtualMemory::Mode::Read),"read-only output test"); refused(gap,front,back,"AGC_FUSED_SIZE_OUTPUT"); Check(VM::FreeGuestMemory(gap,0x8000),"boundary mapping released");
 inputs(4,6,9); const auto overlapping=front+90; std::array<uint8_t,32> before{},after{}; std::memcpy(before.data(),Common::GuestMemory::Pointer<const void>(overlapping-8,32),32);
 NativeWatchForTest(symbol.dbg_name.c_str()); Check(Returned(thunk,{overlapping,front,back})==0 && NativeEntriesForTest()==1,"ordinary input/output alias uses captured fields before stores"); std::memcpy(after.data(),Common::GuestMemory::Pointer<const void>(overlapping-8,32),32);
 SizeAlign overlapping_result{}; std::memcpy(&overlapping_result,after.data()+8,16); Check(overlapping_result.m_size==72 && overlapping_result.m_align==4 && std::equal(before.begin(),before.begin()+8,after.begin()) && std::equal(before.begin()+24,before.end(),after.begin()+24),"aliased output changes exactly16 bytes");
 inputs(4,6,255); const auto ai=Thunk(linker,"LibKernel::PthreadAttrInit"),ad=Thunk(linker,"LibKernel::PthreadAttrDestroy"),create=Thunk(linker,"LibKernel::PthreadCreate"),join=Thunk(linker,"LibKernel::PthreadJoin"),attr=memory+0x1000,token_cell=memory+0x1100,child_output=memory+0x8008,child_result=memory+0x9000;
 Code child; child.Hle(thunk,{child_output,front,back}); child.Mov(11,child_result); child.B({0x49,0x89,0x03,0x31,0xc0,0xc3}); poison(child_output); NativeWatchForTest(symbol.dbg_name.c_str());
 Check(Returned(ai,{attr})==0 && Returned(create,{token_cell,attr,child.Load("fixture-fused-size-child"),0})==0,"real child queries Direct metadata"); const auto token=*Common::GuestMemory::Pointer<const uint64_t>(token_cell,8);
 Check(token && Returned(join,{token,0})==0 && Returned(ad,{attr})==0 && NativeEntriesForTest()==1 && *Common::GuestMemory::Pointer<const uint64_t>(child_result,8)==0 && result_is(child_output,2040),"child result and join preserve caller transport");
 AddGuestCode(alias+0x5008,1,"fixture-fused-size-code-alias"); refused(base+0x5000,front,back,"AGC_FUSED_SIZE_CODE_REFUSED");
 Check(VM::KernelMunmap(base,0x8000)==0 && VM::KernelMunmap(alias,0x8000)==0 && VM::KernelCheckedReleaseDirectMemory(physical,0x8000)==0,"all metadata aliases and backing released after publication");
 Oracle("AGC_FUSED_SHADER_SIZE_PASS");
}
inline void FusedShaderHalves0200Contracts(RuntimeLinker* linker) {
 const auto& symbol=Symbol(linker,"Gen5::AgcFuseShaderHalves_0200");
 Check(DescribeHle(symbol.dbg_name,symbol.hle_signature,symbol.versioned_name).admitted && !DescribeHle(symbol.dbg_name,symbol.hle_signature,"wrong[Graphics5_v1][Graphics5_v1.1][Func]").admitted && !DescribeHle(symbol.dbg_name,Symbol(linker,"NpManager::NpCheckCallback").hle_signature,symbol.versioned_name).admitted && !DescribeHle("Gen5::AgcFuseShaderHalves",symbol.hle_signature,"nApJjpKNBl4[Graphics5_v1][Graphics5_v1.1][Func]").admitted,"0200 exact typed NID only; default stays closed");
 const auto thunk=Thunk(linker,symbol.dbg_name); constexpr const char* helper="AgcUnknownFuseShaderHalvesGuest";
 // Size-contract code aliases stay classified until teardown; do not reuse those VAs.
 int64_t physical=0; void* mapping=reinterpret_cast<void*>(0x600000000ull); void* alias_mapping=reinterpret_cast<void*>(0x600020000ull);
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x10000,0x4000,11,&physical)==0 && VM::KernelMapDirectMemory(&mapping,0x10000,0xf3,0x90,physical,0x4000)==0 && VM::KernelMapDirectMemory(&alias_mapping,0x10000,0xf3,0x90,physical,0x4000)==0 && reinterpret_cast<uint64_t>(mapping)==0x600000000ull && reinterpret_cast<uint64_t>(alias_mapping)==0x600020000ull,"fusion Direct metadata and physical alias");
 const auto base=reinterpret_cast<uint64_t>(mapping),alias=reinterpret_cast<uint64_t>(alias_mapping),front=base+0x210,back=base+0x4400,as=base+0x900,bs=base+0x4900,ar=base+0xa00,br=base+0x4a00,output=base+0x8108,scratch=base+0xc108;
 const std::array<ShaderRegister,6> front_regs{{{Pm4::SPI_SHADER_PGM_CHKSUM_GS,0x1234},{Pm4::SPI_SHADER_PGM_CHKSUM_GS,0x5678},{Pm4::SPI_SHADER_PGM_RSRC1_GS,0x20ac0003},{Pm4::SPI_SHADER_PGM_RSRC2_GS,0xf805004a},{Pm4::SPI_SHADER_PGM_LO_ES,0},{Pm4::SPI_SHADER_PGM_LO_ES+1,0}}};
 const std::array<ShaderRegister,6> back_regs{{{Pm4::SPI_SHADER_PGM_CHKSUM_GS,0},{Pm4::SPI_SHADER_PGM_CHKSUM_GS,0},{Pm4::SPI_SHADER_PGM_RSRC1_GS,0x40ec0007},{Pm4::SPI_SHADER_PGM_RSRC2_GS,0x028b003e},{Pm4::SPI_SHADER_PGM_LO_ES,0},{Pm4::SPI_SHADER_PGM_LO_ES+1,0xabcdef00}}};
 Shader a{},b{}; ShaderSpecialRegs sa{},sb{};
 const auto reset=[&] {
  a={}; b={}; sa={}; sb={}; a.type=4; b.type=6; a.num_sh_registers=6; b.num_sh_registers=6;
  a.specials=reinterpret_cast<ShaderSpecialRegs*>(as); b.specials=reinterpret_cast<ShaderSpecialRegs*>(bs); a.sh_registers=reinterpret_cast<ShaderRegister*>(ar); b.sh_registers=reinterpret_cast<ShaderRegister*>(br);
  a.code=reinterpret_cast<const volatile void*>(0x12580e91c00ull); b.code=reinterpret_cast<const volatile void*>(0x23456789ull); b.user_data=reinterpret_cast<decltype(b.user_data)>(0xfedcba9876543210ull); b.cx_registers=reinterpret_cast<ShaderRegister*>(0xdeadbeef1234ull); b.input_semantics=reinterpret_cast<decltype(b.input_semantics)>(0xdeadbeef5678ull); b.output_semantics=reinterpret_cast<decltype(b.output_semantics)>(0xdeadbeef9abcull);
  std::memcpy(Common::GuestMemory::Pointer<void>(front,96),&a,96); std::memcpy(Common::GuestMemory::Pointer<void>(back,96),&b,96); std::memcpy(Common::GuestMemory::Pointer<void>(as,16),&sa,16); std::memcpy(Common::GuestMemory::Pointer<void>(bs,16),&sb,16);
  std::memcpy(Common::GuestMemory::Pointer<void>(ar,48),front_regs.data(),48); std::memcpy(Common::GuestMemory::Pointer<void>(br,48),back_regs.data(),48);
 };
 const auto poison=[](uint64_t address,uint64_t size) { std::memset(Common::GuestMemory::Pointer<void>(address-8,size+16),0xa5,size+16); };
 const auto all_poison=[](uint64_t address,uint64_t size) { const auto* bytes=Common::GuestMemory::Pointer<const uint8_t>(address-8,size+16); return std::all_of(bytes,bytes+size+16,[](uint8_t v) { return v==0xa5; }); };
 const auto canaries=[](uint64_t address,uint64_t size) { uint64_t before=0,after=0; std::memcpy(&before,Common::GuestMemory::Pointer<const void>(address-8,8),8); std::memcpy(&after,Common::GuestMemory::Pointer<const void>(address+size,8),8); return before==0xa5a5a5a5a5a5a5a5ull && after==before; };
 const auto header=[&] { Shader value{}; std::memcpy(&value,Common::GuestMemory::Pointer<const void>(output,96),96); return value; };
 const auto registers=[&](uint64_t address) { std::array<ShaderRegister,6> regs{}; std::memcpy(regs.data(),Common::GuestMemory::Pointer<const void>(address,48),48); return regs[0].value==0x1234 && regs[1].value==0x5678 && regs[2].value==0x40ec0007 && regs[3].value==0x1a8f000a && regs[4].value==0x2580e91c && regs[5].value==0xabcdef01; };
 reset(); Check(VM::KernelMprotect(mapping,0x8000,0xf2)==0 && VM::KernelMprotect(alias_mapping,0x8000,0xf2)==0,"fusion uses published CPU_WRITE-only Direct reads");
 poison(output,96); poison(scratch,48); NativeWatchForTest(helper);
 Check(Returned(thunk,{output,front,back,scratch,UINT64_MAX,UINT64_MAX})==0 && NativeEntriesForTest()==1 && registers(scratch) && std::memcmp(Common::GuestMemory::Pointer<const void>(br,48),back_regs.data(),48)==0 && canaries(output,96) && canaries(scratch,48),"0200 helper once: exact48+96 stores, back unchanged, RSRC2 differs from default fa8f000a");
 auto fused=header(); Check(fused.type==2 && !fused.user_data && fused.specials==b.specials && reinterpret_cast<uint64_t>(fused.sh_registers)==scratch && fused.code==b.code && fused.cx_registers==b.cx_registers && fused.input_semantics==b.input_semantics && fused.output_semantics==b.output_semantics,"all result pointers stay guest; opaque code bits encode guest LO/HI without dereference");
 reset(); poison(output,96); NativeWatchForTest(helper); Check(Returned(thunk,{output,front,back,0})==0 && NativeEntriesForTest()==1 && registers(br) && reinterpret_cast<uint64_t>(header().sh_registers)==br && canaries(output,96),"NULL scratch merges exact back table in place");
 reset(); sa.vgt_shader_stages_en.value=1u<<22; b.sh_registers=reinterpret_cast<ShaderRegister*>(UINT64_MAX); b.num_sh_registers=255; std::memcpy(Common::GuestMemory::Pointer<void>(as,16),&sa,16); std::memcpy(Common::GuestMemory::Pointer<void>(back,96),&b,96); poison(output,96); poison(scratch,48); NativeWatchForTest(helper);
 Check(Returned(thunk,{output,front,back,UINT64_MAX})==uint64_t(int64_t(int32_t(0x8a6c0008u))) && NativeEntriesForTest()==1 && canaries(output,96) && all_poison(scratch,48),"stage mismatch writes Shader only without inspecting invalid registers/scratch"); fused=header(); Check(fused.type==2 && fused.user_data==b.user_data && fused.specials==b.specials && fused.sh_registers==b.sh_registers,"stage mismatch preserves back guest userdata and table pointer");
 const auto no_access=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-fuse-unused-back"); Check(no_access && VM::ProtectGuestMemory(no_access,0x4000,Common::VirtualMemory::Mode::NoAccess),"unused back is genuinely NoAccess"); a.type=0; std::memcpy(Common::GuestMemory::Pointer<void>(front,96),&a,96); NativeWatchForTest(helper);
 Check(Returned(thunk,{UINT64_MAX,front,no_access,UINT64_MAX})==uint64_t(int64_t(int32_t(0x8a6c0008u))) && NativeEntriesForTest()==1,"front invalid short-circuits back.type and guest output; hook counts helper only, not core"); Check(VM::FreeGuestMemory(no_access,0x4000),"unused back released");
 reset(); poison(output,96); poison(scratch,48); auto owner=VM::RetainDirectPm4Root(output,24); Check(bool(owner),"real retained PM4 owner on full Shader output"); NativeWatchForTest(helper); auto refused=Invoke(thunk,{output,front,back,scratch});
 Check(!refused.returned && refused.reason.find("AGC_SET_FLIP_CPU_DESTINATION")!=std::string::npos && NativeEntriesForTest()==0 && all_poison(output,96) && all_poison(scratch,48),"retained output refuses before guest helper and preserves both destinations"); owner.reset(); NativeWatchForTest(helper); Check(Returned(thunk,{output,front,back,scratch})==0 && NativeEntriesForTest()==1 && registers(scratch),"same outputs succeed after real owner release");
 NativeWatchForTest(helper); refused=Invoke(thunk,{back,front,back,scratch}); Check(!refused.returned && refused.reason.find("AGC_FUSE_ALIAS")!=std::string::npos && NativeEntriesForTest()==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(back,96),&b,96)==0,"unsupported fused==back refuses before helper rather than flattening aliases");
 NativeWatchForTest(helper); refused=Invoke(thunk,{alias+0x4400,front,back,scratch}); Check(!refused.returned && refused.reason.find("AGC_FUSE_ALIAS")!=std::string::npos && NativeEntriesForTest()==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(back,96),&b,96)==0,"physical alias of back output also refuses before helper");
 poison(output,96); NativeWatchForTest(helper); refused=Invoke(thunk,{output,front,back,br}); Check(!refused.returned && refused.reason.find("AGC_FUSE_ALIAS")!=std::string::npos && NativeEntriesForTest()==0 && all_poison(output,96) && std::memcmp(Common::GuestMemory::Pointer<const void>(br,48),back_regs.data(),48)==0,"nonNULL scratch==back table explicitly refused; NULL in-place is distinct");
 Check(VM::KernelMunmap(base,0x10000)==0 && VM::KernelMunmap(alias,0x10000)==0 && VM::KernelCheckedReleaseDirectMemory(physical,0x10000)==0,"all fusion Direct mappings/aliases/backing released");
 Oracle("AGC_FUSE_SHADER_HALVES_0200_PASS");
}
inline void SystemEventContracts(RuntimeLinker* linker,uint64_t tls) {
 using Event=Libs::SystemService::SystemServiceEvent;
 const auto& event=Symbol(linker,"SystemService::SystemServiceReceiveEvent");
 Check(DescribeHle(event.dbg_name,event.hle_signature,event.versioned_name).admitted && !DescribeHle(event.dbg_name,event.hle_signature,"wrong[SystemService_v1][SystemService_v1.1][Func]").admitted && !DescribeHle(event.dbg_name,Symbol(linker,"NpManager::NpCheckCallback").hle_signature,event.versioned_name).admitted,"exact event NID and typed signature only");
 const auto thunk=Thunk(linker,event.dbg_name),output=memory+0x4008;
 constexpr uint8_t canary=0xa5;
 const auto poison=[&] { std::memset(Common::GuestMemory::Pointer<void>(output-8,sizeof(Event)+16),canary,sizeof(Event)+16); };
 const auto initialized=[&](uint64_t address,int32_t type) {
  Event expected{}; expected.event_type=type;
  const auto* bytes=Common::GuestMemory::Pointer<const uint8_t>(address-8,sizeof(Event)+16);
  return std::all_of(bytes,bytes+8,[](uint8_t b) { return b==canary; }) && std::memcmp(bytes+8,&expected,sizeof(expected))==0 && std::all_of(bytes+8+sizeof(Event),bytes+16+sizeof(Event),[](uint8_t b) { return b==canary; });
 };
 NativeWatchForTest(event.dbg_name.c_str()); poison();
 Check(Returned(thunk,{output})==uint64_t(int64_t(Libs::SystemService::SYSTEM_SERVICE_ERROR_NO_EVENT)) && NativeEntriesForTest()==1 && initialized(output,-1),"empty native queue copies every initialized byte on signed NO_EVENT and keeps canaries");
 Libs::SystemService::NotifyEvent(Libs::SystemService::SYSTEM_SERVICE_EVENT_ENTITLEMENT_UPDATE); poison();
 Check(Returned(thunk,{0})==uint64_t(int64_t(Libs::SystemService::SYSTEM_SERVICE_ERROR_PARAMETER)) && NativeEntriesForTest()==2,"NULL preserves native PARAMETER without consuming queued event");
 Check(Returned(thunk,{output})==0 && NativeEntriesForTest()==3 && initialized(output,0x10000003),"real Notify event copied and popped exactly once");
 poison(); Check(Returned(thunk,{output})==uint64_t(int64_t(Libs::SystemService::SYSTEM_SERVICE_ERROR_NO_EVENT)) && initialized(output,-1),"queue is empty after the single pop");
 const auto refused=[&](uint64_t address,const char* reason,uint64_t entry=0) {
  Libs::SystemService::NotifyEvent(Libs::SystemService::SYSTEM_SERVICE_EVENT_ENTITLEMENT_UPDATE); poison(); NativeWatchForTest(event.dbg_name.c_str());
  const auto result=Invoke(entry ? entry : thunk,{address});
  Check(!result.returned && result.reason==reason && NativeEntriesForTest()==0,"unsafe full event interval refuses before native queue access");
  Check(Returned(thunk,{output})==0 && NativeEntriesForTest()==1 && initialized(output,0x10000003),"refused destination leaves queued event available to real export");
  poison(); Check(Returned(thunk,{output})==uint64_t(int64_t(Libs::SystemService::SYSTEM_SERVICE_ERROR_NO_EVENT)) && initialized(output,-1),"refused call did not invent or duplicate an event");
 };
 Code return_cell; return_cell.Mov(4,memory+0x1a008); return_cell.B({0x48,0x8d,0x7c,0x24,0xf8}); return_cell.Mov(0,thunk); return_cell.B({0xff,0xd0,0xc3});
 refused(0,"SYSTEM_EVENT_RETURN_CELL_REFUSED",return_cell.Load("fixture-system-event-return-cell"));
 refused(Common::GuestMemory::Domain-sizeof(Event)+1,"SYSTEM_EVENT_BOUNDS");
 refused(memory+0x18000-4,"RESOURCE_OVERLAP_REFUSED");
 refused(tls & ~uint64_t(0x3fff),"RESOURCE_OVERLAP_REFUSED");
 const auto boundary=VM::AllocateRuntimeMemory(0,0x8000,Common::VirtualMemory::Mode::ReadWrite,"fixture-system-event-boundary"); Check(boundary && VM::ProtectGuestMemory(boundary+0x4000,0x4000,Common::VirtualMemory::Mode::NoAccess),"event full interval guard mapping");
 refused(boundary+0x4000-sizeof(Event)+4,"SYSTEM_EVENT_OUTPUT_QUERY");
 Check(VM::ProtectGuestMemory(boundary,0x4000,Common::VirtualMemory::Mode::Read),"event logical RO mapping"); refused(boundary,"SYSTEM_EVENT_OUTPUT_QUERY");
 Check(VM::FreeGuestMemory(boundary,0x8000),"event boundary mapping released");
 Code code; code.B({0x31,0xc0,0xc3}); const auto code_address=code.Load("fixture-system-event-code"); refused(code_address,"SYSTEM_EVENT_CODE_REFUSED");
 int64_t physical=0; Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x8000,0x4000,12,&physical)==0,"event actual Direct type12 allocation"); void* mapped=nullptr; void* alias_mapping=nullptr;
 Check(VM::KernelMapDirectMemory(&mapped,0x8000,0xf3,0,physical,0x4000)==0 && mapped && VM::KernelMapDirectMemory(&alias_mapping,0x8000,0xf3,0,physical,0x4000)==0 && alias_mapping,"event Direct f3 mapping and physical alias");
 const auto direct=reinterpret_cast<uint64_t>(mapped),alias=reinterpret_cast<uint64_t>(alias_mapping),direct_output=direct+0x1f18,alias_output=alias+0x1f18;
 VM::VirtualQueryInfo direct_info{}; Check(VM::KernelVirtualQuery(reinterpret_cast<void*>(direct_output),0,&direct_info,sizeof(direct_info))==0 && direct_info.is_direct && direct_info.memory_type==12 && direct_info.protection==0xf3,"fixture uses the real Direct type12/protectionf3 destination class");
 const auto direct_poison=[&] { std::memset(Common::GuestMemory::Pointer<void>(direct_output-8,sizeof(Event)+16),canary,sizeof(Event)+16); };
 direct_poison(); Libs::SystemService::NotifyEvent(Libs::SystemService::SYSTEM_SERVICE_EVENT_ENTITLEMENT_UPDATE); NativeWatchForTest(event.dbg_name.c_str());
 Check(Returned(thunk,{direct_output})==0 && NativeEntriesForTest()==1 && initialized(direct_output,0x10000003) && initialized(alias_output,0x10000003),"Direct f3 event copied once through retained aliases with exact canaries");
 direct_poison(); Check(Returned(thunk,{direct_output})==uint64_t(int64_t(Libs::SystemService::SYSTEM_SERVICE_ERROR_NO_EVENT)) && NativeEntriesForTest()==2 && initialized(direct_output,-1) && initialized(alias_output,-1),"Direct NO_EVENT still copies every initialized byte through both views");
 // CPU_RW is the single bit 0x02 (with GPU bits): the owned-output envelope accepts it like f3.
 Check(VM::KernelMprotect(mapped,0x8000,0x32)==0,"Direct CPU_RW 0x32 rights"); direct_poison(); Libs::SystemService::NotifyEvent(Libs::SystemService::SYSTEM_SERVICE_EVENT_ENTITLEMENT_UPDATE);
 Check(Returned(thunk,{direct_output})==0 && initialized(direct_output,0x10000003),"Direct CPU_RW 0x32 event copied once");
 Check(VM::KernelMprotect(mapped,0x8000,1)==0,"Direct logical RO before effect"); refused(direct_output,"SYSTEM_EVENT_OUTPUT_QUERY"); Check(VM::KernelMprotect(mapped,0x8000,0xf3)==0,"Direct logical rights restored");
 const auto ai=Thunk(linker,"LibKernel::PthreadAttrInit"),ad=Thunk(linker,"LibKernel::PthreadAttrDestroy"),create=Thunk(linker,"LibKernel::PthreadCreate"),join=Thunk(linker,"LibKernel::PthreadJoin"),attr=memory+0x1000,token_cell=memory+0x1100,child_snapshot=memory+0xa000,child_result=memory+0xc100;
 // Keep output and canaries inside the real child stack; snapshot only after the HLE returns.
 Code child;
 child.B({0x48,0x81,0xec,0x28,0x20,0,0,0x48,0x89,0xe7,0xb9,0x14,0x20,0,0,0xb0,canary,0x88,0x07,0x48,0xff,0xc7,0xff,0xc9,0x75,0xf7,0x48,0x8d,0x7c,0x24,8});
 child.Mov(0,thunk); child.B({0xff,0xd0}); child.Mov(11,child_result); child.B({0x49,0x89,0x03,0x48,0x89,0xe6}); child.Mov(7,child_snapshot);
 child.B({0xb9,0x14,0x20,0,0,0x8a,0x06,0x88,0x07,0x48,0xff,0xc6,0x48,0xff,0xc7,0xff,0xc9,0x75,0xf2,0x48,0x81,0xc4,0x28,0x20,0,0,0x31,0xc0,0xc3});
 const auto entry=child.Load("fixture-system-event-child-stack");
 Libs::SystemService::NotifyEvent(Libs::SystemService::SYSTEM_SERVICE_EVENT_ENTITLEMENT_UPDATE); NativeWatchForTest(event.dbg_name.c_str());
 Check(Returned(ai,{attr})==0 && Returned(create,{token_cell,attr,entry,0})==0,"real FEX child owns its automatically allocated flexible stack");
 const auto token=*Common::GuestMemory::Pointer<const uint64_t>(token_cell,8);
 Check(token && Returned(join,{token,0})==0 && Returned(ad,{attr})==0 && NativeEntriesForTest()==1 && *Common::GuestMemory::Pointer<const uint64_t>(child_result,8)==0 && initialized(child_snapshot+8,0x10000003),"real child copies8196 to its usable Flexible stack, preserves both canaries and joins");
 poison(); Check(Returned(thunk,{output})==uint64_t(int64_t(Libs::SystemService::SYSTEM_SERVICE_ERROR_NO_EVENT)) && initialized(output,-1),"child removed exactly one queued event");
 AddGuestCode(alias+0x2000,1,"fixture-system-event-physical-code-alias"); refused(direct_output,"SYSTEM_EVENT_CODE_REFUSED");
 Check(VM::KernelMunmap(direct,0x8000)==0 && VM::KernelMunmap(alias,0x8000)==0 && VM::KernelCheckedReleaseDirectMemory(physical,0x8000)==0,"Direct views and backing released after all event publications");
 // Epoll uses the same publication envelope, with a typed local native output and registry token8.
 namespace H=Libs::Network::Http;
 const auto& epoll=Symbol(linker,"Http::HttpCreateEpoll");
 Check(DescribeHle(epoll.dbg_name,epoll.hle_signature,epoll.versioned_name).admitted && !DescribeHle(epoll.dbg_name,epoll.hle_signature,"wrong[Http_v1][Http_v1.1][Func]").admitted,"exact typed Epoll admission");
 const auto epoll_thunk=Thunk(linker,epoll.dbg_name),epoll_output=memory+0x14008;
 const auto pool=Libs::Network::Net::NetPoolCreate("fixture-http-epoll",4096,0);
 const auto ssl=Libs::Network::Ssl::SslInit(4096);
 const auto context=H::HttpInit(pool,ssl,4096);
 Check(pool>=0 && ssl>=0 && context>=0,"real native HTTP context for Epoll fixture");
 Check(HttpEpollForTest(0,nullptr)==0,"fixture starts with no owned Epoll handles");
 const auto epoll_poison=[&] { std::memset(Common::GuestMemory::Pointer<void>(epoll_output-8,24),canary,24); };
 const auto epoll_token=[&] { return *Common::GuestMemory::Pointer<const uint64_t>(epoll_output,8); };
 const auto epoll_canaries=[&] { const auto* b=Common::GuestMemory::Pointer<const uint8_t>(epoll_output-8,24); return std::all_of(b,b+8,[](uint8_t x) { return x==canary; }) && std::all_of(b+16,b+24,[](uint8_t x) { return x==canary; }); };
 NativeWatchForTest(epoll.dbg_name.c_str()); epoll_poison();
 Check(Returned(epoll_thunk,{uint64_t(context),epoll_output})==0 && NativeEntriesForTest()==1 && epoll_canaries(),"Epoll publishes exactly8 with both canaries");
 const auto first=epoll_token(); const void* first_host=nullptr;
 Check(first && (first>>32)==0x90000000 && HttpEpollForTest(first,&first_host)==1 && first_host && first!=reinterpret_cast<uint64_t>(first_host),"guest token is distinct from owned native pointer");
 epoll_poison(); Check(Returned(epoll_thunk,{uint64_t(context),epoll_output})==0 && NativeEntriesForTest()==2 && epoll_canaries(),"second native Epoll creation");
 const auto second=epoll_token(); Check(second!=first && HttpEpollForTest(second,nullptr)==2,"two nonreused tokens own two native objects");
 const auto epoll_refused=[&](uint64_t id,uint64_t address,const char* reason) {
  NativeWatchForTest(epoll.dbg_name.c_str()); epoll_poison();
  const auto result=Invoke(epoll_thunk,{id,address});
  Check(!result.returned && result.reason==reason && NativeEntriesForTest()==0 && HttpEpollForTest(0,nullptr)==2,"Epoll refusal precedes allocation and publication");
  const auto* b=Common::GuestMemory::Pointer<const uint8_t>(epoll_output-8,24); Check(std::all_of(b,b+24,[](uint8_t x) { return x==canary; }),"refused Epoll keeps output and canaries untouched");
 };
 epoll_refused(context,0,"HTTP_EPOLL_OUTPUT_NULL");
 epoll_refused(0,epoll_output,"HTTP_EPOLL_CONTEXT_REFUSED");
 epoll_refused(context,Common::GuestMemory::Domain-7,"HTTP_EPOLL_OUTPUT_ALIGNMENT");
 epoll_refused(context,tls & ~uint64_t(0x3fff),"RESOURCE_OVERLAP_REFUSED");
 const auto epoll_ro=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::Read,"fixture-http-epoll-ro"); Check(epoll_ro,"Epoll RO fixture allocation");
 epoll_refused(context,epoll_ro,"SYSTEM_EVENT_OUTPUT_QUERY"); Check(VM::FreeGuestMemory(epoll_ro,0x4000),"Epoll RO fixture released");
 const auto deletes=H::HttpEpollDeletesForTest();
 HttpEpollRollbackForTest(true); NativeWatchForTest(epoll.dbg_name.c_str()); epoll_poison();
 const auto rollback=Invoke(epoll_thunk,{uint64_t(context),epoll_output}); HttpEpollRollbackForTest(false);
 Check(!rollback.returned && rollback.reason=="HTTP_EPOLL_TEST_ROLLBACK" && NativeEntriesForTest()==1 && H::HttpEpollDeletesForTest()==deletes+1 && HttpEpollForTest(0,nullptr)==2,"controlled prepublication rollback destroys local owner exactly once");
 const auto* rollback_bytes=Common::GuestMemory::Pointer<const uint8_t>(epoll_output-8,24); Check(std::all_of(rollback_bytes,rollback_bytes+24,[](uint8_t x) { return x==canary; }),"controlled rollback publishes no guest byte");
 // No guest child remains after the joins above; this is fixture cleanup, never production shutdown.
 ClearHttpEpollForTest(); Check(HttpEpollForTest(0,nullptr)==0 && H::HttpEpollDeletesForTest()==deletes+3,"fixture cleanup destroys both retained owners exactly once");
 Check(H::HttpTerm(context)==0 && Libs::Network::Ssl::SslTerm(ssl)==0 && Libs::Network::Net::NetPoolDestroy(pool)==0,"native fixture contexts released");
 Oracle("HTTP_EPOLL_OWNED_PUBLICATION_PASS");
 Oracle("SYSTEM_SERVICE_RECEIVE_EVENT_PASS");
}
struct HeapTraceInfo {
 uint64_t size;
 uint32_t unknown1,unknown2;
 uint64_t mask,table;
};
static_assert(sizeof(HeapTraceInfo)==32);
inline uint64_t table_probe_main=0,table_probe_thunk=0,table_probe_range=0;
inline StateTableViewTest table_probe_child{};
inline std::atomic<bool> table_probe_ready{false};
struct CondWaitProbe {
 std::atomic<uint64_t> token{0},condition{0},mutex{0},hle{0},polled{0},before{0},after{0},hooks{0},failures{0},origin_word{0};
};
inline std::span<CondWaitProbe> condwait_probes;
inline uint64_t condwait_start_main=0;
inline std::atomic<uint64_t> condwait_start_token{0},condwait_start_generation{0};
inline std::atomic<bool> condwait_start_hold{false},condwait_start_held{false},condwait_start_timed_out{false};
inline void CondWaitEpochPoint(unsigned point,uint64_t a,uint64_t b) {
 if(point==8 && PthreadCurrentToken()!=condwait_start_main && condwait_start_hold.load(std::memory_order_acquire)) {
  condwait_start_token.store(PthreadCurrentToken(),std::memory_order_release); condwait_start_held.store(true,std::memory_order_release);
  const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(2);
  while(condwait_start_hold.load(std::memory_order_acquire)) {
   if(std::chrono::steady_clock::now()>=until) { condwait_start_timed_out.store(true,std::memory_order_release); return; }
   std::this_thread::yield();
  }
 }
 if(point==11 && condwait_start_held.load(std::memory_order_acquire) && condwait_start_hold.exchange(false,std::memory_order_acq_rel)) condwait_start_generation.store(b,std::memory_order_release);
 if(point==25) {
  if(condwait_probes.size()==3) {
   auto& probe=condwait_probes.back();
   probe.hle.store(b); probe.token.store(a,std::memory_order_release);
  }
  return;
 }
 if(point==26 || point==27) {
  if(condwait_probes.size()!=3 || PthreadCurrentToken()!=condwait_probes.back().token.load(std::memory_order_acquire)) return;
  point=point==26 ? 19 : 20;
 }
 if(point!=6 && point!=18 && point!=19 && point!=20) return;
 const auto token=PthreadCurrentToken();
 for(auto& probe:condwait_probes) {
  auto owner=probe.token.load(std::memory_order_acquire);
  if(point==18 && !owner && probe.token.compare_exchange_strong(owner,token,std::memory_order_acq_rel)) owner=token;
  if(owner!=token) continue;
  probe.hooks.fetch_add(1);
  if(point==18) { probe.mutex.store(b); probe.hle.store(HleCalls()); probe.condition.store(a,std::memory_order_release); }
  if(point==6) probe.polled.store(1,std::memory_order_release);
  if(point==19 || point==20) {
   // a is the owner's host atomic address supplied by EpochBlockGuest, never a guest token.
   const auto* word=reinterpret_cast<const std::atomic<uint64_t>*>(a);
   if(!word || !b || HleCalls()!=b || word->load(std::memory_order_acquire)!=(point==19 ? b : 0) || AudioOut2HeldForTest()!=(point==19 ? 0u : 1u)) probe.failures.fetch_or(1);
   if(point==19) {
    EpochBlockGuest nested; nested.Release();
    if(nested.Released()) probe.failures.fetch_or(2);
    nested.Reacquire();
    if(word && word->load(std::memory_order_acquire)!=b) probe.failures.fetch_or(4);
    probe.origin_word.store(a,std::memory_order_release);
    probe.before.store(b,std::memory_order_release);
   } else probe.after.store(b,std::memory_order_release);
  }
  probe.hooks.fetch_sub(1,std::memory_order_release);
  return;
 }
}
inline std::function<void()> install_condwait_renderer;
inline int32_t old_data_program=-1;
inline uint64_t old_data_destination=0;
inline void CondWaitOrigins(RuntimeLinker* linker) {
 {
  namespace Sync=Libs::LibKernel::SyncOnAddress;
  using Clock=std::chrono::steady_clock;
  static constexpr auto delay=std::chrono::milliseconds(5);
  uint64_t word=0;
  Check(Sync::PauseGuestWaitWordPolls(Clock::now()+std::chrono::seconds(2)),"pause Umtx word polls");
  // The direct helper probe holds the first poll until after release and the word change.
  const auto release=+[](void* context) {
   std::this_thread::sleep_for(delay);
   Sync::ResumeGuestWaitWordPolls();
   *static_cast<uint64_t*>(context)=1;
   return true;
  };
  const auto read=+[](void* context,std::optional<uint64_t>& value) { value=*static_cast<uint64_t*>(context); };
  const auto result=Sync::WaitGuest64(reinterpret_cast<uint64_t>(&word),0,delay,release,read,&word,+[] { return false; });
  Check(result==0,"resumed Umtx observes the changed word before the expired deadline");
 }
 if(const char* fast=std::getenv("KYTY_ARM_UMTX_FAST"); fast && std::strcmp(fast,"1")==0) {
  namespace Sync=Libs::LibKernel::SyncOnAddress;
  const auto registered=+[](void*) { return true; };
  const auto read=+[](void* context,std::optional<uint64_t>& value) { value=*static_cast<uint64_t*>(context); };
  uint64_t word=0;
  static int interrupt_checks;
  interrupt_checks=0;
  // Expired at once; the exception is raised after the loop's check, before the exit decision.
  const auto timed=Sync::WaitGuest64(reinterpret_cast<uint64_t>(&word),0,std::chrono::nanoseconds(0),registered,read,&word,+[] { return ++interrupt_checks>1; });
  Check(timed==Libs::LibKernel::KERNEL_ERROR_EINTR,"fast Umtx: an interruption raised before the expiry decision wins over the timeout");
  struct Replaced { uint64_t word=0; std::atomic<bool> replaced{false}; } replaced;
  // The mapping is replaced, then a WAKE runs while the waiter still reads: the old waiter gets no grant and fails.
  const auto read_replaced=+[](void* context,std::optional<uint64_t>&) {
   auto& r=*static_cast<Replaced*>(context);
   r.replaced.store(true,std::memory_order_release);
   (void)Sync::WakeGuest(reinterpret_cast<uint64_t>(&r.word),1);
  };
  const auto stale=Sync::WaitGuest64(reinterpret_cast<uint64_t>(&replaced.word),0,std::nullopt,registered,read_replaced,&replaced,+[] { return false; },&replaced.replaced);
  Check(stale==Libs::LibKernel::KERNEL_ERROR_EFAULT,"fast Umtx: a WAKE after the word was replaced grants no waiter of the old object");
 }
 if(install_condwait_renderer) { install_condwait_renderer(); install_condwait_renderer={}; Check(AgcDriver::AgcDriverRendererPresent(),"real renderer installed through frontend lifecycle before CondWait"); }
 const auto renderer=AgcDriver::AgcDriverRendererPresent();
 const auto query=VM::QueryLoaderMemory8(old_data_destination);
 Check(query.status==(renderer ? VM::LoaderMemoryStatus::GpuDomainUnproven : VM::LoaderMemoryStatus::PrivateCpuReadWrite),"public descriptive query remains conservative with real renderer");
 const auto ai=Thunk(linker,"LibKernel::PthreadAttrInit"),ad=Thunk(linker,"LibKernel::PthreadAttrDestroy"),create=Thunk(linker,"LibKernel::PthreadCreate"),join=Thunk(linker,"LibKernel::PthreadJoin");
 const auto mi=Thunk(linker,"LibKernel::PthreadMutexInit"),md=Thunk(linker,"LibKernel::PthreadMutexDestroy"),ml=Thunk(linker,"LibKernel::PthreadMutexLock"),mu=Thunk(linker,"LibKernel::PthreadMutexUnlock");
 const auto ci=Thunk(linker,"LibKernel::PthreadCondInit"),cd=Thunk(linker,"LibKernel::PthreadCondDestroy");
 const auto& kernel=Symbol(linker,"LibKernel::PthreadCondWait"); const auto& posix=Symbol(linker,"Posix::pthread_cond_wait");
 Check(kernel.versioned_name=="WKAXJ4XBPQ4[libkernel_v1][libkernel_v1.1][Func]" && (posix.versioned_name=="Op8TBGY5KHg[Posix_v1][libkernel_v1.1][Func]" || posix.versioned_name=="Op8TBGY5KHg[libkernel_v1][libkernel_v1.1][Func]"),"two exact existing CondWait bindings");
 const std::array<uint64_t,2> waits{Thunk(linker,kernel.dbg_name),Thunk(linker,posix.dbg_name)};
 const std::array<uint64_t,3> cells{memory+0x1800,memory+0x1900,memory+0x1b00};
 const auto attr=memory+0x1a00;
 const auto load=Thunk(linker,"Sysmodule::SysmoduleLoadModule"),detach=Thunk(linker,"Posix::pthread_detach");
 const auto umtx=Thunk(linker,"Posix::UmtxOp");
 Code principal; principal.Hle(load,{0x115}); principal.B({0xc3});
 const auto principal_entry=principal.Load("fixture-condwait-loader-principal");
 std::array<uint64_t,3> entries{},tokens{}; std::array<CondWaitProbe,3> probes{};
 std::array<std::array<uint64_t,4>,3> expected_handles{};
 Check(Returned(ai,{attr})==0,"wait attribute prepared before children");
 for(size_t i=0;i<cells.size();++i) {
  std::memset(Common::GuestMemory::Pointer<void>(cells[i],0x40),0,0x40);
  *Common::GuestMemory::Pointer<uint64_t>(cells[i]+16,8)=UINT64_MAX;
  const bool cond=i<waits.size();
  Code child;
  if(cond) {
   Check(Returned(mi,{cells[i],0,0})==0 && Returned(ci,{cells[i]+8,0,0})==0,"distinct initialized mutex/condition pair");
   expected_handles[i]={cells[i]+8,cells[i],*Common::GuestMemory::Pointer<const uint64_t>(cells[i]+8,8),*Common::GuestMemory::Pointer<const uint64_t>(cells[i],8)};
   child.Hle(ml,{cells[i]}); child.Hle(waits[i],{cells[i]+8,cells[i]});
  } else child.Hle(umtx,{cells[i],2,0,0,0});
  child.Mov(11,cells[i]+16); child.B({0x49,0x89,0x03});
  if(cond) child.Hle(mu,{cells[i]});
  child.Mov(11,cells[i]+24); child.Mov(0,1); child.B({0x49,0x89,0x03,0x31,0xc0,0xc3}); entries[i]=child.Load("fixture-wait-origin-child");
 }
 const auto baseline=GuestThreadResources(); const auto multi=MultiChildStateForTest();
 struct HookScope {
  ~HookScope() { condwait_start_hold.store(false,std::memory_order_release); LoaderCondWaitHookForTest(nullptr); EpochHook(nullptr); NativeWatchForTest(""); condwait_probes={}; }
 } hooks;
 condwait_probes=probes; EpochHook(CondWaitEpochPoint);
 NativeWatchForTest("Sysmodule::SysmoduleLoadModule");
 condwait_start_main=PthreadCurrentToken(); condwait_start_token.store(0); condwait_start_generation.store(0); condwait_start_held.store(false); condwait_start_timed_out.store(false);
 for(const size_t i:{0u,2u,1u}) {
  if(i==1) condwait_start_hold.store(true,std::memory_order_release);
  Check(Returned(create,{cells[i]+32,attr,entries[i],0})==0,"real FEX wait child created");
  tokens[i]=*Common::GuestMemory::Pointer<const uint64_t>(cells[i]+32,8);
  const auto ready_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
  const auto ready=[&] {
   if(i==0) return probes[0].condition.load(std::memory_order_acquire) && probes[0].polled.load(std::memory_order_acquire);
   if(i==1) return condwait_start_held.load(std::memory_order_acquire);
   return probes[2].token.load(std::memory_order_acquire)==tokens[2];
  };
  while(!ready()) {
   if(std::chrono::steady_clock::now()>=ready_deadline) Check(false,"native wait or pre-entry hold deadline");
   std::this_thread::yield();
  }
 }
 Check(condwait_start_token.load(std::memory_order_acquire)==tokens[1] && !condwait_start_timed_out.load(std::memory_order_acquire),"second real child held before first Run state, without fabricated ACK or wait origin");
 Check(tokens[0] && tokens[1] && tokens[2] && tokens[0]!=tokens[1] && tokens[0]!=tokens[2] && tokens[1]!=tokens[2],"distinct real child tokens");
 Check(Returned(detach,{tokens[0]})==0,"first child detached while blocked in the real CondWait");
 // The hook observes production qualification only; it supplies no participant, request, ACK or origin.
 static std::array<CondWaitProbe,3>* held_probes=nullptr;
 static std::array<uint64_t,3> held_tokens{},held_cells{};
 static std::array<std::array<uint64_t,4>,3> held_handles{};
 static unsigned qualified=0;
 held_probes=&probes; held_tokens=tokens; held_cells=cells; held_handles=expected_handles; qualified=0;
 LoaderCondWaitHookForTest(+[](const LoaderCondWaitSummaryTest& summary) {
  Check(condwait_start_generation.load(std::memory_order_acquire) && summary.generation>condwait_start_generation.load(std::memory_order_acquire) && !condwait_start_hold.load(std::memory_order_acquire) && !condwait_start_timed_out.load(std::memory_order_acquire),"loader released pre-entry rendezvous before qualifying all real waits in a newer generation");
  const auto poll_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
  while(!std::all_of(held_probes->begin(),held_probes->end()-1,[](const auto& p) { return p.condition.load(std::memory_order_acquire) && p.polled.load(std::memory_order_acquire); })) {
   if(std::chrono::steady_clock::now()>=poll_deadline) Check(false,"both real native CondWait polls before mutex probe deadline");
   std::this_thread::yield();
  }
  Check(++qualified==1 && summary.generation && summary.children.size()==held_tokens.size() && summary.principal.token==PthreadCurrentToken() && summary.principal.incarnation && summary.principal.sequence==HleCalls() && summary.principal.state && summary.principal.context && summary.principal.thread && summary.principal.participant && summary.principal.view && summary.principal.phase==1 && (summary.principal.request & ~(uint64_t{1}<<63))!=summary.generation && summary.principal.ack!=summary.generation,"real active principal excluded from members without self ACK, one qualified production dispatch");
  Check(AudioOut2HeldForTest()==1 && NativeEntriesForTest()==0 && summary.inventory_classes[0]==1 && summary.inventory_classes[1] && summary.inventory_classes[3]>=2 && summary.inventory_classes[4]>=held_tokens.size() && summary.inventory_classes[5]==8,"qualified summary outside R/child with all inventory and four descriptions per CondWait child; native adapter never entered");
  std::array<const LoaderCondWaitIdentityTest*,3> snapshots{};
  std::array<CondWaitProbe*,3> owners{};
  for(size_t i=0;i<owners.size();++i) {
   for(const auto& child:summary.children) if(child.token==held_tokens[i]) snapshots[i]=&child;
   for(auto& p:*held_probes) if(p.token.load(std::memory_order_acquire)==held_tokens[i]) owners[i]=&p;
   Check(snapshots[i] && owners[i],"summary covers all real children bijectively");
   const auto& child=*snapshots[i];
   Check(child.sequence && child.sequence==owners[i]->hle.load(std::memory_order_acquire) && child.creation && child.view && child.phase==0 && (child.request & ~(uint64_t{1}<<63))==summary.generation && child.ack==summary.generation && child.release!=summary.generation && child.handles==held_handles[i] && (i==2 ? child.wait_kind==3 : child.wait_kind==1 && child.handles[2] && child.handles[3]),"exact production wait origin/request/ACK/release and CondWait addresses");
   Check(child.token!=summary.principal.token && child.incarnation!=summary.principal.incarnation && child.state!=summary.principal.state && child.context!=summary.principal.context && child.thread!=summary.principal.thread && child.participant!=summary.principal.participant,"child identities distinct from the active principal");
  }
  for(size_t i=0;i<snapshots.size();++i) for(size_t j=0;j<i;++j) {
   const auto& a=*snapshots[i]; const auto& b=*snapshots[j];
   Check(a.state!=b.state && a.context!=b.context && a.thread!=b.thread && a.participant!=b.participant && a.incarnation!=b.incarnation,"children have distinct engine identities and incarnations");
  }
  for(const auto* p:{owners[0],owners[1]}) {
   auto mutex=reinterpret_cast<Libs::LibKernel::PthreadMutex>(p->mutex.load(std::memory_order_acquire));
   Check(mutex && Libs::LibKernel::PthreadMutexTrylock(&mutex)==0 && Libs::LibKernel::PthreadMutexUnlock(&mutex)==0,"guest mutex free; host local native cell and no guest call under E");
  }
  Check(summary.observation && std::string_view(summary.observation)=="LOADER_OLD_DATA_OBSERVED" && summary.loader_old_data && summary.loader_old_data->records.size()==1 && summary.loader_old_data->copies==1 && summary.loader_old_data->renderer==AgcDriver::AgcDriverRendererPresent(),"same production loader discovers and reads the old-data record under real renderer state");
  const auto& observed_record=summary.loader_old_data->records.front();
  Check(observed_record.program_id==old_data_program && observed_record.index==0 && !observed_record.jmprela && observed_record.global_bit==0 && !observed_record.bit && observed_record.record.r_offset==0x4010 && observed_record.record.GetType()==R_X86_64_GLOB_DAT && observed_record.record.GetSymbol()==7 && observed_record.record.r_addend==0 && observed_record.symbol.GetType()==STT_FUNC && observed_record.symbol.GetBind()==STB_GLOBAL && observed_record.name=="H7OgYdLtOB4#A#A" && observed_record.destination==old_data_destination && observed_record.copied && observed_record.preimage==0x1122334455667788ull && !observed_record.stub && observed_record.resolution.current.provider==ResolveProvider::Unresolved && observed_record.resolution.with_candidate.provider==ResolveProvider::Candidate && !observed_record.resolution.with_candidate.host && !observed_record.resolution.with_candidate.bind_self && !observed_record.resolution.with_candidate.address && observed_record.resolution.with_candidate.candidate_relative==0x100,"owned actual RELA/symbol/bit/preimage and shared Resolve oracle, no selected candidate base");
  auto apr=Libs::LibAmpr::Ampr::AprRetainWritesForTest({{old_data_destination,8}}); Check(bool(apr),"negative APR owner retained before production collection");
  const auto negative_effects=Common::Singleton<RuntimeLinker>::Instance()->FrozenEffectsForTest(); const auto negative_mutations=VM::DirectPm4MutationCallsForTest();
  const char* refused=nullptr; const auto negative=LoaderOldDataAgainForTest(&refused);
  Check(refused && std::string_view(refused)=="LOADER_READ_RESOURCE_OVERLAP" && negative.copies==0 && negative.records.size()==1 && !negative.records.front().copied,"same production observer refuses retained APR overlap before target copy");
  Check(Common::Singleton<RuntimeLinker>::Instance()->FrozenEffectsForTest()==negative_effects && VM::DirectPm4MutationCallsForTest()==negative_mutations,"APR refusal changes no loader or mapping effects");
  apr.reset(); // The qualified authority still retains this operation through release.
  std::printf("LOADER_OLD_DATA_READ_OBSERVATION_PASS renderer=%u copies=1 apr_overlap_copies=0 upload_reader=NOT_RUN scope=%s\n",unsigned(summary.loader_old_data->renderer),summary.loader_old_data->renderer ? "GPU_fixture" : "CPU_only");
  for(const auto* p:{owners[0],owners[1]}) {
   auto condition=reinterpret_cast<Libs::LibKernel::PthreadCond>(p->condition.load(std::memory_order_acquire));
   Check(condition && Libs::LibKernel::PthreadCondBroadcast(&condition)==0,"real Broadcast on owner-captured users-pinned native condition; R released");
  }
  namespace Sync=Libs::LibKernel::SyncOnAddress;
  Check(Sync::WakeGuest(held_cells[2],1)==0,"single wake for the qualified Umtx waiter");
  const auto wake_deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(500);
  while(!std::all_of(owners.begin(),owners.end(),[](const auto* p) { return p->before.load(std::memory_order_acquire)!=0; })) {
   if(std::chrono::steady_clock::now()>=wake_deadline) Check(false,"native wait exit before E reacquisition deadline");
   std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  Check(RendezvousGenerationForTest(held_tokens[2],0)==snapshots[2]->request && RendezvousGenerationForTest(held_tokens[2],1)==summary.generation && RendezvousGenerationForTest(held_tokens[2],2)!=summary.generation && RendezvousGenerationForTest(held_tokens[2],4)==0,"woken Umtx remains parked with the same unreleased ACK");
  for(size_t i=0;i<owners.size();++i) {
   const auto& before=*snapshots[i];
   const auto* origin=reinterpret_cast<const std::atomic<uint64_t>*>(owners[i]->origin_word.load(std::memory_order_acquire));
   Check(origin && origin->load(std::memory_order_acquire)==before.sequence && owners[i]->before.load(std::memory_order_acquire)==before.sequence && !owners[i]->after.load(std::memory_order_acquire) && !owners[i]->failures.load() && *Common::GuestMemory::Pointer<const uint64_t>(held_cells[i]+16,8)==UINT64_MAX && *Common::GuestMemory::Pointer<const uint64_t>(held_cells[i]+24,8)==0,"point19: owner origin unchanged, nested Release no-op, no guest progress before production E release");
  }
 });
 const auto observation_effects=linker->FrozenEffectsForTest(); const auto observation_mutations=VM::DirectPm4MutationCallsForTest();
 const auto observed=Invoke(principal_entry,{});
 LoaderCondWaitHookForTest(nullptr);
 auto expected_observation=observation_effects; ++expected_observation.reads; expected_observation.read_bytes+=0x9200;
 Check(linker->FrozenEffectsForTest()==expected_observation && VM::DirectPm4MutationCallsForTest()==observation_mutations,"only candidate preparation read is counted; no load/refcount/append/store/init/mapping effects");
 Check(observed.returned && qualified==1 && NativeEntriesForTest()==0,"only qualified terminal continued, real native adapter boundary untouched, production E released before joins");
 Check(Returned(join,{tokens[1],0})==0 && Returned(join,{tokens[2],0})==0,"joinable CondWait and Umtx children joined after E release");
 const auto reap_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
 while(GuestThreadResources().children!=baseline.children) {
  Check(std::chrono::steady_clock::now()<reap_deadline,"detached CondWait child reaped after E release");
  std::this_thread::yield();
 }
 for(const auto cell:cells) Check(*Common::GuestMemory::Pointer<const uint64_t>(cell+16,8)==0 && *Common::GuestMemory::Pointer<const uint64_t>(cell+24,8)==1,"real wait returned success and guest progressed after E release");
 EpochHook(nullptr);
 for(auto& p:probes) Check(!p.hooks.load(std::memory_order_acquire) && !p.failures.load() && p.after.load(std::memory_order_acquire)==p.hle.load() && p.before.load()==p.hle.load(),"owner hooks drained; origin zero only after E shared was restored");
 condwait_probes={}; held_probes=nullptr; NativeWatchForTest("");
 for(size_t i=0;i<waits.size();++i) Check(Returned(cd,{cells[i]+8})==0 && Returned(md,{cells[i]})==0,"native condition/mutex destroyed after joins");
 Check(Returned(ad,{attr})==0,"CondWait attribute destroyed");
 const auto after=GuestThreadResources(); const auto after_multi=MultiChildStateForTest();
 Check(after.children==baseline.children && after.contexts==baseline.contexts && after.stacks==baseline.stacks && after.tls==baseline.tls && after.altstacks==baseline.altstacks && after.callrets==baseline.callrets && after.created==baseline.created+3 && after.exited==baseline.exited+3 && after.joined==baseline.joined+2 && after_multi.places==multi.places && after_multi.usable==multi.usable && after_multi.retiring==multi.retiring && after_multi.physical==multi.physical && after_multi.pending==multi.pending && after_multi.retained_outputs==multi.retained_outputs && after_multi.create_cells==multi.create_cells && after_multi.invalidations==multi.invalidations,"thread/context/stack/TLS/callret and multi-child resources return to baseline");
 std::printf("CONDWAIT_ORIGIN_BINDINGS kernel=%s posix=%s callback_revocation=NOT_RUN other_waits=NOT_RUN rendezvous=NOT_RUN umtx_wake=PASS\n",kernel.versioned_name.c_str(),posix.versioned_name.c_str());
 Oracle("CONDWAIT_ORIGIN_RESUME_PASS");
}
inline void HeapTraceContracts(RuntimeLinker* linker,bool stable_tables=false) {
 StateTableViewTest stable_before{},stable_after{}; uint64_t stable_new_thunk=0,stable_new_range=0;

 const auto& heap=Symbol(linker,"LibcInternalExt::LibcHeapGetTraceInfo");
 Check(DescribeHle(heap.dbg_name,heap.hle_signature,heap.versioned_name).admitted,"exact heap export admitted with retained-page lifetime");
 const auto thunk=Thunk(linker,heap.dbg_name),output=memory+0x1000,child_output=output+64;
 HeapTraceInfo info{32,0x12345678u,0x87654321u,0xaaaaaaaaaaaaaaaaull,0xbbbbbbbbbbbbbbbbull};
 NativeWatchForTest(heap.dbg_name.c_str());
 std::memcpy(Common::GuestMemory::Pointer<void>(output,sizeof(info)),&info,sizeof(info));
 std::memcpy(Common::GuestMemory::Pointer<void>(child_output,sizeof(info)),&info,sizeof(info));
 Check(Invoke(thunk,{output}).returned && NativeEntriesForTest()==1,"actual native heap adapter entered once after projection");
 HeapTraceInfo first{};
 std::memcpy(&first,Common::GuestMemory::Pointer<const void>(output,sizeof(first)),sizeof(first));
 Check(Common::GuestMemory::base && first.size==32 && first.unknown1==info.unknown1 && first.unknown2==info.unknown2 && first.mask && (first.mask&0x3fff)==0 && first.table==first.mask+8 && Common::GuestMemory::Valid(first.mask,520) && Common::GuestMemory::HostAddress(first.mask,520)!=first.mask && VM::PrivateRuntimePage(first.mask),"Info32 preserves unknowns and returns real guest-owned mask/table VAs without host projection");
 std::array<uint64_t,65> words{};
 Check(std::memcmp(Common::GuestMemory::Pointer<const void>(first.mask,sizeof(words)),words.data(),sizeof(words))==0,"mask and every table word initialized to zero");
 const auto protect=Thunk(linker,"Memory::KernelMprotect"),map=Thunk(linker,"Memory::KernelMapDirectMemory"),unmap=Thunk(linker,"Memory::KernelMunmap");
 const auto native_before_child=NativeEntriesForTest();
 const auto ai=Thunk(linker,"LibKernel::PthreadAttrInit"),ad=Thunk(linker,"LibKernel::PthreadAttrDestroy"),create=Thunk(linker,"LibKernel::PthreadCreate"),join=Thunk(linker,"LibKernel::PthreadJoin"),attr=memory+0x1400,token_cell=memory+0x1500;
 constexpr uint64_t mask_value=0x13579bdf2468ace0ull,table_value=0xfedcba9876543210ull;
 Code child; child.Hle(thunk,{child_output}); child.Mov(0,first.mask); child.Mov(1,mask_value); child.B({0x48,0x89,0x08}); child.Mov(0,first.table+63*8); child.Mov(1,table_value); child.B({0x48,0x89,0x08,0x31,0xc0,0xc3}); const auto entry=child.Load("fixture-heap-trace-child");
 if(stable_tables) {
  const auto kind_conflict=AddImportThunk(0,0,"fixture-stable-table-kind-conflict","<unresolved>");
  Check(kind_conflict && SealStateTablesForTest(),"seal an Hle-kind collision before unresolved reuse");
  const auto conflict_before=StateTableViewForTest(kind_conflict,0);
  Check(AddUnresolvedThunk("fixture-stable-table-kind-conflict")==0 && !StateTableViewForTest(kind_conflict,0).unresolved && StateTableViewForTest(kind_conflict,0).import_object==conflict_before.import_object && SealStateTablesForTest() && StateTableViewForTest(kind_conflict,0).view==conflict_before.view,"unresolved reuse refuses an existing Hle kind without mutation or publication");
  Code probe; probe.B({0x31,0xc0,0xc3}); table_probe_range=probe.Load("fixture-stable-table-old"); table_probe_thunk=thunk;
  Check(Call(table_probe_range,{},stack,"fixture-stable-table-primer").returned,"old code has real translation statistics before bootstrap append");
  stable_before=StateTableViewForTest(thunk,table_probe_range);
  Check(!stable_before.exec_query_refused,"nominal principal Context has never refused an executable query");
  Check(stable_before.view && stable_before.import_object && stable_before.range_object && stable_before.calls && stable_before.translations && stable_before.first_block==table_probe_range && stable_before.live,"baseline view points to live State-owned objects and nonzero existing statistics");
#if defined(KYTY_FEX_GUEST)
  const auto authority_before=CodeIdForTest(table_probe_range);
#endif
  stable_new_thunk=AddUnresolvedThunk("fixture-stable-table-unresolved"); Code suffix; suffix.B({0x31,0xc0,0xc3}); stable_new_range=suffix.Load("fixture-stable-table-new");
  Check(stable_new_thunk && StateTableViewForTest(thunk,table_probe_range).view==stable_before.view && !StateTableViewForTest(stable_new_thunk,stable_new_range).import_object && !StateTableViewForTest(stable_new_thunk,stable_new_range).range_object,"bootstrap appends remain unpublished until one coherent seal");
  Check(SealStateTablesForTest(),"quiescent owner seals finalized unresolved kind and code suffix once"); stable_after=StateTableViewForTest(thunk,table_probe_range);
  const auto added=StateTableViewForTest(stable_new_thunk,stable_new_range),retained=StateTableViewForTest(thunk,table_probe_range,stable_before.view),old_suffix=StateTableViewForTest(stable_new_thunk,stable_new_range,stable_before.view);
  Check(stable_after.view!=stable_before.view && stable_after.generation==stable_before.generation+1 && stable_after.retained==stable_before.retained+1 && stable_after.imports==stable_before.imports+1 && stable_after.ranges==stable_before.ranges+1 && stable_after.import_object==stable_before.import_object && stable_after.range_object==stable_before.range_object && stable_after.ordinal==stable_before.ordinal && stable_after.calls==stable_before.calls && stable_after.translations==stable_before.translations && stable_after.first_block==stable_before.first_block,"one view for batched suffix; old identities, ordinal and counters survive append");
  Check(added.import_object && added.range_object && added.unresolved && added.calls==0 && added.translations==0 && added.first_block==0 && retained.range_object==stable_before.range_object && retained.ordinal==stable_before.ordinal && retained.import_object==stable_before.import_object && !old_suffix.range_object && !old_suffix.import_object,"pure signal lookup of retained immutable prefix sees no new suffix; current suffix counters start at zero");
  Check(AddUnresolvedThunk("fixture-stable-table-unresolved")==stable_new_thunk && SealStateTablesForTest() && StateTableViewForTest(stable_new_thunk,stable_new_range).view==stable_after.view && StateTableViewForTest(stable_new_thunk,stable_new_range).imports==stable_after.imports && StateTableViewForTest(stable_new_thunk,stable_new_range).import_object==added.import_object && StateTableViewForTest(stable_new_thunk,stable_new_range).unresolved,"compatible unresolved reuse preserves the existing slot, object and published view");
  ReplaceImportSignatureForTest(stable_new_thunk,heap.hle_signature); Check(StateTableViewForTest(stable_new_thunk,stable_new_range).signature==reinterpret_cast<uint64_t>(heap.hle_signature),"quiescent signature hook remains visible through pointer view"); ReplaceImportSignatureForTest(stable_new_thunk,nullptr);
#if defined(KYTY_FEX_GUEST)
  Check(CodeIdForTest(table_probe_range)==authority_before && InvalidateGuestCodeForTest(stable_new_range)==nullptr,"old process authority id survives append and unused suffix is not pinned");
#else
  InvalidateGuestCodeForTest(stable_new_range);
#endif
  Check(!StateTableViewForTest(stable_new_thunk,stable_new_range).live && StateTableViewForTest(stable_new_thunk,stable_new_range).view==stable_after.view,"live hook changes the original pointee, with no stale copied live bit");
  table_probe_main=PthreadGuestSelf(); table_probe_ready.store(false,std::memory_order_relaxed);
  EpochHook(+[](unsigned point,uint64_t,uint64_t) { if(point==8 && PthreadGuestSelf()!=table_probe_main && !table_probe_ready.load(std::memory_order_relaxed)) { table_probe_child=StateTableViewForTest(table_probe_thunk,table_probe_range); table_probe_ready.store(true,std::memory_order_release); } });
 }

 Check(Returned(ai,{attr})==0 && Returned(create,{token_cell,attr,entry,0})==0,"real child calls the same heap export and writes the guest mirrors");
 const auto token=*Common::GuestMemory::Pointer<const uint64_t>(token_cell,8);
 Check(token && Invoke(thunk,{output}).returned && Returned(join,{token,0})==0 && Returned(ad,{attr})==0,"main repeat and real child joined without a retained once wait");
 if(stable_tables) { EpochHook(nullptr); Check(table_probe_ready.load(std::memory_order_acquire) && table_probe_child.owner!=stable_after.owner && table_probe_child.view!=stable_after.view && table_probe_child.import_object!=stable_after.import_object && table_probe_child.range_object!=stable_after.range_object && table_probe_child.import_object && table_probe_child.range_object && table_probe_child.ordinal==stable_after.ordinal && table_probe_child.imports==stable_after.imports && table_probe_child.ranges==stable_after.ranges && table_probe_child.calls==0 && table_probe_child.translations==0 && table_probe_child.first_block==0 && !table_probe_child.exec_query_refused,"clone seals its own object pointers and zeroed child counters before guest entry; parent view is never shared"); }

 HeapTraceInfo repeated{},from_child{};
 std::memcpy(&repeated,Common::GuestMemory::Pointer<const void>(output,sizeof(repeated)),sizeof(repeated)); std::memcpy(&from_child,Common::GuestMemory::Pointer<const void>(child_output,sizeof(from_child)),sizeof(from_child));
 words[0]=mask_value; words[64]=table_value;
 Check(std::memcmp(&first,&repeated,sizeof(first))==0 && std::memcmp(&first,&from_child,sizeof(first))==0 && NativeEntriesForTest()==native_before_child+2 && std::memcmp(Common::GuestMemory::Pointer<const void>(first.mask,sizeof(words)),words.data(),sizeof(words))==0,"main/child retain identical Info32 and every guest store survives repeat calls");
 Check(Invoke(thunk,{output}).returned && NativeEntriesForTest()==native_before_child+3 && std::memcmp(Common::GuestMemory::Pointer<const void>(first.mask,sizeof(words)),words.data(),sizeof(words))==0,"subsequent call never recopies or clears guest modifications");
 if(stable_tables) {
  CondWaitOrigins(linker);
  const auto nominal=StateTableViewForTest(thunk,table_probe_range);
  Check(!nominal.exec_query_refused,"nominal principal still clean after child join and all heap/table checks");
  const auto witness=NoExecRefusalWitnessForTest(table_probe_range);
  Check(witness.future_slot && witness.refused_host && witness.after_refused,"real one-instruction compilation of first unpublished in-domain thunk slot caches NoExec without executing it");
  Check(witness.cached_host==witness.refused_host && witness.after_cached,"second compilation hits the same refusal block and keeps the monotone witness");
  Check(witness.valid_host && witness.after_valid,"subsequent valid compilation never clears the refusal witness");
  const auto final=StateTableViewForTest(thunk,table_probe_range);
  Check(final.exec_query_refused && final.view==nominal.view && final.generation==nominal.generation && final.imports==nominal.imports && final.ranges==nominal.ranges && final.retained==nominal.retained && !StateTableViewForTest(witness.future_slot,witness.future_slot).import_object && !StateTableViewForTest(witness.future_slot,witness.future_slot).range_object,"witness only: future slot remains unpublished; no table append or live admission");
 }
 // Deliberate HLE stops follow the clean Context and NoExec proofs; snapshots include the child's stores.
 {
  HeapTraceInfo canary{}; std::memcpy(&canary,Common::GuestMemory::Pointer<const void>(output,sizeof(canary)),sizeof(canary)); canary.size=31; std::memcpy(Common::GuestMemory::Pointer<void>(output,sizeof(canary)),&canary,sizeof(canary));
  NativeWatchForTest(heap.dbg_name.c_str()); const auto invalid=Invoke(thunk,{output});
  Check(!invalid.returned && invalid.reason.find("heap trace Info.size must be 32")!=std::string::npos && NativeEntriesForTest()==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(output,sizeof(canary)),&canary,sizeof(canary))==0,"invalid heap size refuses before native and any output");
 }
 std::memcpy(Common::GuestMemory::Pointer<void>(output,sizeof(first)),&first,sizeof(first));
 {
  HeapTraceInfo canary{}; std::memcpy(&canary,Common::GuestMemory::Pointer<const void>(output,sizeof(canary)),sizeof(canary));
  NativeWatchForTest(heap.dbg_name.c_str()); const auto null_output=Invoke(thunk,{0});
  Check(!null_output.returned && null_output.reason.find("HLE guest pointer interval/protection rejected")!=std::string::npos && NativeEntriesForTest()==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(output,sizeof(canary)),&canary,sizeof(canary))==0,"invalid heap interval refuses before native and any output");
 }
 {
  std::array<uint64_t,65> canary{}; std::memcpy(canary.data(),Common::GuestMemory::Pointer<const void>(first.mask,sizeof(canary)),sizeof(canary));
  NativeWatchForTest("Memory::KernelMprotect"); const auto protected_result=Invoke(protect,{first.mask,0x4000,0});
  Check(!protected_result.returned && protected_result.reason=="CHILD_RANGE_REFUSED" && NativeEntriesForTest()==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(first.mask,sizeof(canary)),canary.data(),sizeof(canary))==0,"mono mprotect reaches retained-range guard before native");
 }
 {
  const auto cell=output+128; std::memcpy(Common::GuestMemory::Pointer<void>(cell,8),&first.mask,8);
  std::array<uint64_t,65> canary{}; std::memcpy(canary.data(),Common::GuestMemory::Pointer<const void>(first.mask,sizeof(canary)),sizeof(canary));
  NativeWatchForTest("Memory::KernelMapDirectMemory"); const auto remap=Invoke(map,{cell,0x4000,3,0x10,0,0x4000});
  Check(!remap.returned && remap.reason=="CHILD_RANGE_REFUSED" && NativeEntriesForTest()==0 && *Common::GuestMemory::Pointer<const uint64_t>(cell,8)==first.mask && std::memcmp(Common::GuestMemory::Pointer<const void>(first.mask,sizeof(canary)),canary.data(),sizeof(canary))==0,"mono MAP_FIXED reaches retained-range guard before native/cell write");
 }
 {
  std::array<uint64_t,65> canary{}; std::memcpy(canary.data(),Common::GuestMemory::Pointer<const void>(first.mask,sizeof(canary)),sizeof(canary));
  NativeWatchForTest("Memory::KernelMunmap"); const auto unmapped=Invoke(unmap,{first.mask,0x4000});
  Check(!unmapped.returned && unmapped.reason=="MUNMAP_GUEST_MAPPING_KIND" && NativeEntriesForTest()==0 && VM::PrivateRuntimePage(first.mask) && std::memcmp(Common::GuestMemory::Pointer<const void>(first.mask,sizeof(canary)),canary.data(),sizeof(canary))==0,"guest munmap of a live runtime page stops before native");
 }
 {
  std::array<uint64_t,65> canary{}; std::memcpy(canary.data(),Common::GuestMemory::Pointer<const void>(first.mask,sizeof(canary)),sizeof(canary));
  NativeWatchForTest(heap.dbg_name.c_str()); const auto overlap=Invoke(thunk,{first.mask});
  Check(!overlap.returned && overlap.reason.find("HLE guest pointer interval/protection rejected")!=std::string::npos && NativeEntriesForTest()==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(first.mask,sizeof(canary)),canary.data(),sizeof(canary))==0,"retained mirror cannot become a foreign HLE output");
 }
 Oracle("HEAP_TRACE_GUEST_MIRRORS_PASS");
 if(stable_tables) {
  Oracle("NOEXEC_REFUSAL_WITNESS_PASS");
  Oracle("STATE_TABLE_VIEW_PASS");
 }
}
// The dispatcher spills into a scratch frame. A normal ABI call keeps the host stack and FPCR
// separate from the interrupted state used by the probe.
extern "C" uint64_t KytyRunPauseStub(uint64_t spill,uint64_t frame);
asm(R"asm(
.text
.p2align 2
.globl _KytyRunPauseStub
_KytyRunPauseStub:
 stp x19, x28, [sp, #-32]!
 mrs x9, fpcr
 stp x30, x9, [sp, #16]
 adr x19, 1f
 mov x28, x1
 br x0
1:
 ldp x30, x9, [sp, #16]
 msr fpcr, x9
 ldp x19, x28, [sp], #32
 ret
)asm");
struct PauseProbe {
 std::atomic<uint64_t> pc{0},frame{0},esr{0};
 std::atomic<int> signal{0},code{0};
};
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<int>::is_always_lock_free);
inline PauseProbe pause_probe;
inline constexpr uint64_t kPauseResumed=0x50415553454f4b21ull;
inline void PauseProbeHandler(int signal,siginfo_t* info,void* context) {
 auto* mc=static_cast<ucontext_t*>(context)->uc_mcontext;
 auto& ss=mc->__ss;
 if (ss.__pc!=pause_probe.pc.load() || ss.__lr!=ss.__pc || ss.__x[28]!=pause_probe.frame.load() ||
     pause_probe.signal.exchange(signal)!=0) _exit(3);
 pause_probe.code.store(info->si_code);
 pause_probe.esr.store(mc->__es.__esr);
 ss.__x[0]=kPauseResumed;
 ss.__pc=ss.__x[19];
}
inline void PauseStubHltContracts() {
 uint64_t spill=0,pause=0; size_t frame_size=0;
 Check(PauseStubForTest(&spill,&pause,&frame_size),"FEX pause stub addresses come from this thread's dispatcher config");
 uint32_t words[2]{}; std::memcpy(words,reinterpret_cast<const void*>(pause-4),sizeof(words));
 Check(words[0]==0xd63f0040u && words[1]==0xd4400000u,"pause stub ends with blr x2 (no vixl call) then hlt #0 at PauseReturnInstruction");
 std::vector<uint8_t> scratch(frame_size+64,0); const auto frame=(reinterpret_cast<uint64_t>(scratch.data())+63)&~uint64_t(63);
 pause_probe.pc.store(pause); pause_probe.frame.store(frame); pause_probe.signal.store(0);
 struct sigaction previous[2]{};
 struct sigaction action{}; action.sa_sigaction=PauseProbeHandler; action.sa_flags=SA_SIGINFO|SA_ONSTACK; sigemptyset(&action.sa_mask);
 Check(sigaction(SIGILL,&action,&previous[0])==0 && sigaction(SIGTRAP,&action,&previous[1])==0,"probe owns SIGILL and SIGTRAP for one stub run");
 const auto resumed=KytyRunPauseStub(spill,frame);
 struct sigaction ill{},trap{};
 Check(sigaction(SIGILL,&previous[0],nullptr)==0 && sigaction(SIGTRAP,&previous[1],nullptr)==0 &&
       sigaction(SIGILL,nullptr,&ill)==0 && sigaction(SIGTRAP,nullptr,&trap)==0 &&
       ill.sa_sigaction==previous[0].sa_sigaction && trap.sa_sigaction==previous[1].sa_sigaction,"previous SIGILL and SIGTRAP owners restored");
 const auto signal=pause_probe.signal.load();
 const auto esr=pause_probe.esr.load();
 Check(signal==SIGILL || signal==SIGTRAP,"hlt #0 traps at PauseReturnInstruction with STATE intact");
 Check(resumed==kPauseResumed,"execution resumes at the mcontext PC with the mcontext x0");
 std::printf("FEX_PAUSE_HLT_RESUME_PASS signal=%s si_code=%d esr=0x%llx ec=0x%llx scope=dispatcher_stub_scratch_frame bridge=NOT_RUN\n",
             signal==SIGILL ? "SIGILL" : "SIGTRAP",pause_probe.code.load(),(unsigned long long)esr,(unsigned long long)((esr>>26)&0x3f));
}
// One real JIT `add [rax],rdx` on a page write-watched by a CPU-only PageManager watcher. The product fault handler
// takes the fault, the pause stub's SleepThread runs this service, and the HLT replays the store.
// pages: the fixture's CPU-only watcher; nullptr serves through the production relay to the real renderer.
// load: the live-scope fixture explicitly publishes the owner and ends its scope.
struct WatchStoreProbe { PageManager* pages=nullptr; uint64_t page=0,target=0; unsigned services=0; bool off_altstack=false,load=false; bool (*load_service)(uint64_t)=nullptr; };
inline WatchStoreProbe watch_store_probe;
inline bool WatchStoreService(uint64_t address) {
 auto& p=watch_store_probe;
 // The fault handler runs SA_ONSTACK on this thread's installed altstack; the service must run on the guest host stack.
 stack_t altstack{}; uint8_t here=0; const auto sp=reinterpret_cast<uint64_t>(&here);
 const bool known=sigaltstack(nullptr,&altstack)==0 && !(altstack.ss_flags&(SS_ONSTACK|SS_DISABLE)) && altstack.ss_sp;
 const auto base=reinterpret_cast<uint64_t>(altstack.ss_sp);
 p.off_altstack=known && (sp<base || sp-base>=altstack.ss_size);
 if(address!=p.target || p.services++!=0) return false;
 if(p.load) return p.load_service && p.load_service(address);
 if(!p.pages) return VM::ServeCpuWriteWatch(address);
 p.pages->UpdatePageWatchers<false>(p.page,TRACKER_PAGE_SIZE); // the CPU-only watcher drops: page read/write again
 return true;
}
inline constexpr uint64_t kWatchStoreResumed=0x5753544f52454f4bull;
inline int WatchStoreHostRights(uint64_t address) {
 const auto host=Common::GuestMemory::HostAddress(address,TRACKER_PAGE_SIZE);
 mach_vm_address_t start=host; mach_vm_size_t bytes=0; vm_region_basic_info_data_64_t info{};
 mach_msg_type_number_t count=VM_REGION_BASIC_INFO_COUNT_64; mach_port_t object=MACH_PORT_NULL;
 const auto result=mach_vm_region(mach_task_self(),&start,&bytes,VM_REGION_BASIC_INFO_64,reinterpret_cast<vm_region_info_t>(&info),&count,&object);
 if(object!=MACH_PORT_NULL) mach_port_deallocate(mach_task_self(),object);
 return result==KERN_SUCCESS && start<=host && host-start<bytes ? int(info.protection&VM_PROT_ALL) : -1;
}
// The JIT `add [rax],rdx` on watch_store_probe.target (~0 before, 1 after) under the armed bridge; `watch` installs the
// watch once the code is loaded. Checks the resume, one service off the altstack, one HLT replay, the stored value and
// the saved GPRs, xmm0-15 and add flags. Returns the flags.
inline uint64_t WatchStoreReplayOracle(const std::function<void()>& watch) {
 using Mode=Common::VirtualMemory::Mode;
 const auto target=watch_store_probe.target;
 const auto io=VM::AllocateRuntimeMemory(0,0x4000,Mode::ReadWrite,"fixture-watched-store-io");
 Check(io,"watched store register record");
 auto* table=Common::GuestMemory::Pointer<uint64_t>(io,0x400);
 for (unsigned i=0;i<32;++i) table[i]=0x58534d0000000000ull|(uint64_t(i)<<16)|(0xa5a5u^i);
 const auto out=io+0x200;
 const auto sentinel=[](unsigned r) { return 0x4750520000000000ull|(uint64_t(r)<<24)|(0x5a5a00u|r); };
 const auto disp=[](Code& c,uint32_t value) { for (unsigned i=0;i<4;++i) c.B({uint8_t(value>>(i*8))}); };
 Code c;
 c.B({0x53,0x55,0x41,0x54,0x41,0x55,0x41,0x56,0x41,0x57}); // push rbx, rbp, r12-r15
 c.Mov(6,io); c.Mov(7,out);
 for (unsigned n=0;n<16;++n) { c.B({0xf3}); if (n>=8) c.B({0x44}); c.B({0x0f,0x6f,uint8_t(0x86|((n&7)<<3))}); disp(c,16*n); } // movdqu xmmN,[rsi+16N]
 for (unsigned r:{1u,3u,5u,8u,9u,10u,11u,12u,13u,14u,15u}) c.Mov(r,sentinel(r));
 c.Mov(0,target); c.Mov(2,2);
 c.B({0x48,0x01,0x10}); // add [rax],rdx: ~0+2 stores 1 with CF and AF set
 for (unsigned r=0;r<16;++r) { if (r==4) continue; c.B({uint8_t(0x48|(r>=8 ? 4 : 0)),0x89,uint8_t(0x87|((r&7)<<3))}); disp(c,8*r); } // mov [rdi+8r],r
 for (unsigned n=0;n<16;++n) { c.B({0xf3}); if (n>=8) c.B({0x44}); c.B({0x0f,0x7f,uint8_t(0x87|((n&7)<<3))}); disp(c,0x80+16*n); } // movdqu [rdi+0x80+16N],xmmN
 c.B({0x9c,0x58,0x48,0x89,0x87}); disp(c,0x180); // pushfq; pop rax; mov [rdi+0x180],rax
 c.B({0x41,0x5f,0x41,0x5e,0x41,0x5d,0x41,0x5c,0x5d,0x5b});
 c.Mov(0,kWatchStoreResumed); c.B({0xc3});
 const auto entry=c.Load("fixture-watched-store-code");
 watch();
 const auto replays=WatchStoreBridgeForTest(WatchStoreService);
 const auto resumed=Returned(entry,{});
 const auto replayed=WatchStoreBridgeForTest(nullptr)-replays;
 const auto* saved=Common::GuestMemory::Pointer<const uint64_t>(out,0x188);
 bool gprs=saved[0]==target && saved[2]==2 && saved[6]==io && saved[7]==out;
 for (unsigned r:{1u,3u,5u,8u,9u,10u,11u,12u,13u,14u,15u}) gprs=gprs && saved[r]==sentinel(r);
 const bool simd=std::memcmp(saved+16,table,256)==0;
 const auto flags=saved[0x30];
 Check(resumed==kWatchStoreResumed,"execution resumes after the replayed store and returns through the guest code");
 Check(watch_store_probe.services==1 && replayed==1 && watch_store_probe.off_altstack,"one service off the signal altstack and one HLT replay");
 Check(*Common::GuestMemory::Pointer<const uint64_t>(target,8)==1,"the replayed store writes its result once");
 Check(gprs && simd && (flags&0x8d5)==0x11,"GPRs, xmm0-15 and the add flags survive the bridge");
 return flags&0x8d5;
}
inline void WatchStoreBridgeContracts() {
 using Mode=Common::VirtualMemory::Mode;
 const auto page=VM::AllocateRuntimeMemory(0,TRACKER_PAGE_SIZE,Mode::ReadWrite,"fixture-watched-store");
 Check(page && page%TRACKER_PAGE_SIZE==0,"watched store page");
 *Common::GuestMemory::Pointer<uint64_t>(page+8,8)=~0ull;
 PageManager pages;
 watch_store_probe={&pages,page,page+8,0,false};
 const auto flags=WatchStoreReplayOracle([&] {
  pages.UpdatePageWatchers<true>(page,TRACKER_PAGE_SIZE);
  Check(WatchStoreHostRights(page)==VM_PROT_READ,"CPU-only write watcher leaves the nominally writable page read-only on the host");
 });
 Check(WatchStoreHostRights(page)==(VM_PROT_READ|VM_PROT_WRITE),"page is host read/write after the service");
 std::printf("FEX_WATCH_STORE_REPLAY_PASS services=1 replays=1 store=0x1 flags=0x%llx scope=fixture_page_manager_watcher bridge=RUN cache=NOT_RUN reason=renderer_absent product=NOT_ARMED\n",(unsigned long long)flags);
 // Measurement only: the cost of one bridged store fault, against the same store on the unwatched page.
 if(const char* count=std::getenv("KYTY_FEX_FIXTURE_WATCH_COST_N")) {
  const unsigned n=unsigned(std::strtoul(count,nullptr,10));
  Code store; store.Mov(0,page+8); store.Mov(2,2); store.B({0x48,0x89,0x10}); store.Mov(0,kWatchStoreResumed); store.B({0xc3}); // mov [rax],rdx
  const auto entry=store.Load("fixture-watched-store-cost");
  const auto run=[&](bool watched) {
   std::chrono::steady_clock::duration total{};
   for(unsigned i=0;i<n;++i) {
    watch_store_probe.services=0;
    if(watched) pages.UpdatePageWatchers<true>(page,TRACKER_PAGE_SIZE);
    const auto start=std::chrono::steady_clock::now();
    Check(Returned(entry,{})==kWatchStoreResumed,"cost store returns");
    total+=std::chrono::steady_clock::now()-start;
   }
   return n ? std::chrono::duration_cast<std::chrono::nanoseconds>(total).count()/n : 0;
  };
  const auto before=WatchStoreBridgeForTest(WatchStoreService);
  const auto plain=run(false),watched=run(true);
  const auto replays=WatchStoreBridgeForTest(nullptr)-before;
  std::printf("FEX_WATCH_STORE_COST n=%u plain_ns=%lld watched_ns=%lld replays=%llu\n",n,(long long)plain,(long long)watched,(unsigned long long)replays);
 }
}
inline void GuestComputeReadImportContracts() {
 auto* renderer=VM::GpuResourcesForTest();
 Check(renderer && renderer->GetGraphics().guest_compute_read_import,"real host-import device enabled");
 constexpr uint64_t bytes=TRACKER_PAGE_SIZE;
 int64_t physical=0;
 void* view=nullptr;
 void* alias=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,2*bytes,bytes,11,&physical)==0 &&
       VM::KernelMapDirectMemory(&view,2*bytes,0x33,0,physical,bytes)==0 && view &&
       VM::KernelMapDirectMemory(&alias,bytes,0x33,0,physical,bytes)==0 && alias && alias!=view,"two Direct views of the import page");
 const auto page=reinterpret_cast<uint64_t>(view), second=reinterpret_cast<uint64_t>(alias);
 auto& cache=renderer->GetBufferCache();
 auto& scheduler=renderer->GetCommandScheduler();
 renderer->GetGpu().SendCommandSync([&] {
  using Clock=std::chrono::steady_clock;
  const auto device=renderer->GetGraphics().device;
  vk::SemaphoreTypeCreateInfo type{};
  type.semaphoreType=vk::SemaphoreType::eTimeline;
  vk::SemaphoreCreateInfo create{};
  create.pNext=&type;
  vk::Semaphore gate{};
  Check(device.createSemaphore(&create,nullptr,&gate)==vk::Result::eSuccess,"create Vulkan timeline gate");
  unsigned publications=0;
  std::atomic<unsigned> priority_publications{0};
  bool priority_fence_retired=false;
  auto& master=scheduler.GetMasterSemaphore();
  const auto tick=scheduler.CurrentTick();
  scheduler.DeferPriorityOperation([&] {
   priority_fence_retired=scheduler.WaitFencesUntil(tick,Clock::now());
   ++priority_publications;
  },0,UINT64_MAX,/*after_submission_fence=*/true);
  scheduler.DeferOperation([&] { ++publications; });
  Libs::Graphics::SubmitInfo submit{};
  submit.AddWait(gate);
  scheduler.Flush(submit);
  const auto start=Clock::now();
  const bool stalled=!master.WaitUntil(tick,start+std::chrono::milliseconds(20));
  const auto wall_us=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
  scheduler.PopPendingOperations();
  Check(stalled && !master.IsFree(tick) && publications==0 && priority_publications==0,"bounded wait expires without publishing the blocked submission");
  vk::SemaphoreSignalInfo signal{};
  signal.semaphore=gate;
  signal.value=1;
  Check(device.signalSemaphore(&signal)==vk::Result::eSuccess,"release the blocked Vulkan submission");
  const auto deadline=Clock::now()+std::chrono::seconds(2);
  Check(master.WaitUntil(tick,deadline) && scheduler.WaitFencesUntil(tick,deadline) &&
        scheduler.WaitPriorityOperationsUntil(tick,deadline),"the original tick retires after releasing the gate");
  scheduler.WaitRetired(tick);
  scheduler.PopPendingOperations();
  Check(publications==1 && priority_publications==1 && priority_fence_retired,"both callbacks publish exactly once after the submission fence");
  device.destroySemaphore(gate);
  std::printf("FEX_GUEST_TIMELINE_WAIT_PASS timeout=1 publications=1 wall_us=%lld\n",static_cast<long long>(wall_us));
 });
 using Access=VM::DirectGpuResourceAccess;
 using Status=VM::DirectCpuStatus;
 const std::array values{0x1122334455667788ull,0x8877665544332211ull,0xfedcba9876543210ull};
 for(size_t i=0;i<values.size();++i) {
  const auto value=values[i];
  const bool image_source=i!=0;
  const bool draw=i==2;
  const uint64_t offset=image_source ? 16 : 8;
  *Common::GuestMemory::Pointer<uint64_t>(second+offset,8)=value;
  renderer->GetGpu().SendCommandSync([&] {
   Check(!cache.ImportGuestComputeRead(page,bytes),"import requires a protected scope");
   std::vector<VM::DirectCpuLease> targets;
   if(draw) {
    targets.resize(1);
    Check(VM::AcquireDirectGpuDrawWriteSpan(page+bytes,bytes,targets.front(),true)==Status::Ready &&
          VM::PrepareDirectCpu(targets.front(),true)==Status::Ready,"hold a disjoint draw target during the imported read");
    renderer->SetGuestDrawTargets(&targets);
   }
   const std::array requests{VM::DirectGpuResourceRequest{page,bytes,Access::Read}};
   auto owner=std::make_shared<VM::DirectGpuResourceBatch>();
   Check(VM::AcquireDirectGpuResourceBatch(requests,*owner)==Status::Ready &&
         renderer->BeginGuestComputeResources(owner)==Status::Ready,"start a Direct read scope");
   Check(WatchStoreHostRights(page)==VM_PROT_READ && WatchStoreHostRights(second)==VM_PROT_READ,"both Direct views are read-only under the scope");
   scheduler.DeferPriorityOperation([] {});
   Check(!cache.ImportGuestComputeRead(page,bytes),"pending priority work refuses import");
   Check(owner->WaitGpuRetired()==Status::Ready,"retire pending work before import");
   Buffer* input=nullptr;
   uint64_t input_offset=0;
   if(image_source) {
    if(draw) {
     Check(!cache.IsRegionRegistered(page,bytes),"draw texture input has no cached buffer");
     Check(!cache.ImportGuestComputeRead(page,bytes),"the descriptor import still excludes draw scopes");
    } else {
     (void)cache.FindBuffer(page,bytes);
    }
    std::tie(input,input_offset)=cache.ObtainBufferForImage(page+offset,bytes-offset);
   } else {
    input=cache.ImportGuestComputeRead(page+offset,sizeof(value));
    if(input) input_offset=input->Offset(page+offset);
   }
   Check(input && input->IsImported() && input_offset==offset,"read scope uses imported memory at the returned offset");
   Buffer download(renderer->GetGraphics(),scheduler,MemoryUsage::Download,0,vk::BufferUsageFlagBits::eTransferDst,bytes);
   download.CopyFrom(scheduler.Current(),*input,input_offset,0,sizeof(value));
   Check(owner->WaitGpuRetired()==Status::Ready,"retire the Vulkan read");
   download.Invalidate(0,bytes);
   uint64_t observed=0;
   std::memcpy(&observed,download.Mapped().data(),sizeof(observed));
   Check(observed==value,"Vulkan sees the current bytes written through the other view");
   renderer->EndGuestComputeResources();
   if(draw) renderer->SetGuestDrawTargets(nullptr);
  });
  Check(WatchStoreHostRights(second)==(VM_PROT_READ|VM_PROT_WRITE),"scope restores CPU writes before the next dispatch");
 }
 renderer->GetGpu().SendCommandSync([&] {
  const std::array requests{VM::DirectGpuResourceRequest{page,bytes,Access::Read},
                            VM::DirectGpuResourceRequest{second,bytes,Access::Write}};
  auto owner=std::make_shared<VM::DirectGpuResourceBatch>();
  Check(VM::AcquireDirectGpuResourceBatch(requests,*owner)==Status::Ready &&
        renderer->BeginGuestComputeResources(owner)==Status::Ready,"start a scope with a physical writer alias");
  Check(!cache.ImportGuestComputeRead(page,bytes),"a writable alias refuses import");
  renderer->EndGuestComputeResources();
 });
 Check(VM::KernelMunmap(page,2*bytes)==0 && VM::KernelMunmap(second,bytes)==0 &&
       VM::KernelReleaseDirectMemory(physical,2*bytes)==0,"release the import fixture mappings");
 std::puts("FEX_SCOPE_READ_IMPORT_PASS vulkan_reads=3 image_source=imported uncached_draw_image_source=imported alias_writer=refused");
}
// The same store on the first page of a real BufferCache buffer over two Direct CPU read/write, GPU read-only pages,
// served by the production relay (ServeCpuWriteWatch). The second page keeps its watch: no read-ahead.
inline void WatchStoreRendererContracts() {
 auto* renderer=VM::GpuResourcesForTest();
 Check(renderer && AgcDriver::AgcDriverRendererPresent(),"real renderer installed for the watched store");
 constexpr uint64_t bytes=2*TRACKER_PAGE_SIZE;
 int64_t physical=0; void* view=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,bytes,TRACKER_PAGE_SIZE,11,&physical)==0 &&
       VM::KernelMapDirectMemory(&view,bytes,0x13,0,physical,TRACKER_PAGE_SIZE)==0 && view,"Direct CPU read/write, GPU read-only view");
 const auto page=reinterpret_cast<uint64_t>(view),next=page+TRACKER_PAGE_SIZE;
 *Common::GuestMemory::Pointer<uint64_t>(page+8,8)=~0ull;
 auto& buffers=renderer->GetBufferCache();
 watch_store_probe={nullptr,page,page+8,0,false};
 const auto flags=WatchStoreReplayOracle([&] {
  renderer->GetGpu().ObtainReadBufferForTest(page,bytes);
  Check(buffers.IsRegionRegistered(page,bytes) && !buffers.IsRegionCpuModified(page,bytes) && !buffers.IsRegionGpuModified(page,bytes),"one CPU-clean BufferCache buffer covers both pages");
  Check(WatchStoreHostRights(page)==VM_PROT_READ && WatchStoreHostRights(next)==VM_PROT_READ,"BufferCache write watch leaves both CPU-writable pages read-only on the host");
 });
 Check(WatchStoreHostRights(page)==(VM_PROT_READ|VM_PROT_WRITE) && buffers.IsRegionCpuModified(page,TRACKER_PAGE_SIZE) && !buffers.IsRegionGpuModified(page,TRACKER_PAGE_SIZE),"served page is host read/write and CPU-modified in the tracker");
 Check(WatchStoreHostRights(next)==VM_PROT_READ && !buffers.IsRegionCpuModified(next,TRACKER_PAGE_SIZE),"next page keeps its BufferCache watch (no read-ahead)");
 std::printf("FEX_WATCH_STORE_RENDERER_REPLAY_PASS services=1 replays=1 store=0x1 flags=0x%llx scope=real_renderer_buffer_cache_direct_cpu_write_gpu_read bridge=RUN cache=BufferCache readahead=0 product=NOT_ARMED\n",(unsigned long long)flags);
}
// One real JIT `mov rdx,[rax]` on a Direct CPU/GPU read/write page that a real vkCmdFillBuffer left GPU-dirty: the guest
// backing keeps its old bytes and the page has no host rights. The fault enters the bridge, the service runs the
// production read fault resolver (BufferCache readback) outside E, and the HLT replays the load once.
inline void WatchLoadRendererContracts() {
 auto* renderer=VM::GpuResourcesForTest();
 Check(renderer && AgcDriver::AgcDriverRendererPresent(),"real renderer installed for the GPU-dirty load");
 int64_t physical=0; void* view=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,TRACKER_PAGE_SIZE,TRACKER_PAGE_SIZE,11,&physical)==0 &&
       VM::KernelMapDirectMemory(&view,TRACKER_PAGE_SIZE,0x33,0,physical,TRACKER_PAGE_SIZE)==0 && view,"single Direct CPU/GPU read/write view");
 const auto page=reinterpret_cast<uint64_t>(view),target=page+8;
 constexpr uint64_t old_bytes=0x4f4c444259544553ull; constexpr uint32_t fill=0x4c4f4144u;
 constexpr uint64_t filled=uint64_t(fill)<<32|fill;
 *Common::GuestMemory::Pointer<uint64_t>(target,8)=old_bytes;
 Code c;
 c.Mov(0,target);
 c.B({0x48,0x8b,0x10}); // mov rdx,[rax]
 c.B({0x48,0x89,0xd0,0xc3}); // mov rax,rdx; ret
 const auto entry=c.Load("fixture-gpu-dirty-load-code");
 auto& buffers=renderer->GetBufferCache();
 renderer->GetGpu().FillGpuBufferForTest(page,TRACKER_PAGE_SIZE,fill);
 uint64_t backing=0;
 Check(VM::TryReadBacking(target,&backing,sizeof(backing)) && backing==old_bytes,"retired vkCmdFillBuffer leaves the guest backing old");
 Check(buffers.IsRegionGpuModified(page,TRACKER_PAGE_SIZE) && WatchStoreHostRights(page)==VM_PROT_NONE,"GPU-dirty page has no host rights");
 const auto replays=WatchLoadBridgeForTest(nullptr);
 const auto loaded=Returned(entry,{});
 const auto replayed=WatchLoadBridgeForTest(nullptr)-replays;
 Check(loaded==filled,"the replayed load returns the GPU-written bytes");
 Check(replayed==1,"production GPU read service permits one HLT replay");
 backing=0;
 Check(VM::TryReadBacking(target,&backing,sizeof(backing)) && backing==filled && !buffers.IsRegionGpuModified(page,TRACKER_PAGE_SIZE),"readback published the Vulkan bytes to the guest backing");
 Check(WatchStoreHostRights(page)==VM_PROT_READ && !buffers.IsRegionCpuModified(page,TRACKER_PAGE_SIZE),"published page stays write-watched (host read-only, CPU-clean)");
 Check(!renderer->TryCpuGpuFault(page,false),"a clean page supplies no further GPU read fault proof");
 std::printf("FEX_WATCH_LOAD_RENDERER_REPLAY_PASS services=1 replays=1 load=0x%llx scope=real_renderer_buffer_cache_fill_direct_cpu_gpu_rw bridge=RUN cache=BufferCache readback=TryCpuReadFault product=ARMED\n",(unsigned long long)loaded);
}
// KYTY_FEX_FIXTURE_HLE_INPUT=1, identity view: a guest write reads across two pages that a real vkCmdFillBuffer closed in the
// BufferCache tracker. OpenHleInput calls the hook with the epoch released, before it serves the first page.
struct HleInputProbe { unsigned waits=0; int rights=-1,close_fd=-1,reused_fd=-1; };
inline HleInputProbe hle_input_probe;
inline void HleInputHook(unsigned route,unsigned,uint64_t address,uint64_t) {
 auto& p=hle_input_probe;
 if(route!=21 || p.waits++!=0) return;
 p.rights=WatchStoreHostRights(address&~(TRACKER_PAGE_SIZE-1));
 if(p.close_fd<0) return;
 std::thread([&p] { // another thread closes the descriptor and gets its number for a new file
  if(Libs::LibKernel::FileSystem::CloseGuest(p.close_fd).value==0) p.reused_fd=Libs::LibKernel::FileSystem::OpenSaveData("/temp0/second",0x602).result;
 }).join();
}
inline void HleInputContracts(RuntimeLinker* linker) {
 namespace FS=Libs::LibKernel::FileSystem;
 auto* renderer=VM::GpuResourcesForTest();
 Check(renderer && AgcDriver::AgcDriverRendererPresent(),"real renderer installed for the guest input");
 const auto& symbols=linker->Symbols()->Records();
 const auto row=std::ranges::find_if(symbols,[&](const auto& symbol) { return symbol.versioned_name=="4wSze92BhLI[libkernel_v1][libkernel_v1.1][Func]" && linker->Symbols()->IsActive(symbol); });
 Check(row!=symbols.end(),"live kernel write binding");
 const auto write=AddImportThunk(row->vaddr,row->hle_adapter,row->versioned_name,row->dbg_name,row->hle_signature);
 constexpr uint64_t bytes=2*TRACKER_PAGE_SIZE,offset=TRACKER_PAGE_SIZE-8;
 auto& buffers=renderer->GetBufferCache();
 const auto map=[&](int protection) {
  int64_t physical=0; void* view=nullptr;
  Check(VM::KernelAllocateDirectMemory(0,0x200000000,bytes,TRACKER_PAGE_SIZE,11,&physical)==0 &&
        VM::KernelMapDirectMemory(&view,bytes,protection,0,physical,TRACKER_PAGE_SIZE)==0 && view,"Direct view of the write input");
  return reinterpret_cast<uint64_t>(view);
 };
 const auto fill=[&](uint64_t page,uint32_t value) {
  renderer->GetGpu().FillGpuBufferForTest(page,bytes,value);
  uint64_t backing=0;
  Check(VM::TryReadBacking(page+offset,&backing,8) && backing!=(uint64_t(value)<<32|value) && buffers.IsRegionGpuModified(page,bytes) &&
        WatchStoreHostRights(page)==VM_PROT_NONE && WatchStoreHostRights(page+TRACKER_PAGE_SIZE)==VM_PROT_NONE,"the GPU write closed both pages and is not in the guest memory yet");
 };
 const auto content=[](const char* path) { std::ifstream file(path,std::ios::binary); return std::string(std::istreambuf_iterator<char>(file),{}); };
 const auto report=[](const char* name,const RunResult& r) {
  std::printf("HLE_INPUT %s returned=%d rax=0x%llx reason=%s waits=%u rights=%d\n",name,r.returned,(unsigned long long)r.rax,r.reason.c_str(),hle_input_probe.waits,hle_input_probe.rights);
 };
 const int fd=FS::OpenSaveData("/temp0/first",0x602).result;
 Check(fd>=3,"open the private file");
 AudioOut2PhaseHookForTest(HleInputHook);
 const auto page=map(0x33);
 std::memset(Common::GuestMemory::Pointer<void>(page,bytes),0x11,bytes);

 fill(page,0x4c4f4144u);
 const auto served=Invoke(write,{uint64_t(fd),page+offset,16});
 report("closed_pages",served);
 Check(served.returned && served.rax==16 && hle_input_probe.waits==1 && hle_input_probe.rights==VM_PROT_NONE,"one wait opens the closed pages, then the write succeeds");
 Check(content("_TempData/first")=="DAOLDAOLDAOLDAOL" && !buffers.IsRegionGpuModified(page,bytes) && WatchStoreHostRights(page)==VM_PROT_READ,"the file holds the GPU-written bytes");

 fill(page,0x57414954u);
 hle_input_probe={.close_fd=fd};
 const auto reused=Invoke(write,{uint64_t(fd),page+offset,16});
 report("reused_descriptor",reused);
 std::printf("HLE_INPUT reused_descriptor fd=%d reused=%d second=%zu\n",fd,hle_input_probe.reused_fd,content("_TempData/second").size());
 Check(hle_input_probe.waits==1 && hle_input_probe.reused_fd==fd,"the descriptor number names another file during the wait");
 Check(reused.returned && int32_t(reused.rax)==Libs::LibKernel::KERNEL_ERROR_EBADF && content("_TempData/second").empty() &&
       content("_TempData/first").size()==16,"a reused descriptor is EBADF and writes nothing");

 const auto gpu_only=map(0x30);
 fill(gpu_only,0x4e4f4e45u);
 hle_input_probe={};
 const auto refused=Invoke(write,{uint64_t(fd),gpu_only+offset,16});
 report("unreadable",refused);
 Check(!refused.returned && refused.reason=="KERNEL_WRITE_INPUT" && hle_input_probe.waits==0 && buffers.IsRegionGpuModified(gpu_only,bytes) &&
       WatchStoreHostRights(gpu_only)==VM_PROT_NONE && content("_TempData/second").empty(),"memory the game may not read is refused by name and not served");
 AudioOut2PhaseHookForTest(nullptr);
 std::puts("HLE_INPUT_PASS");
}
// KYTY_FEX_FIXTURE_ALIAS_READ=1: a real vkCmdFillBuffer leaves a Direct page GPU-dirty (its upload goes through the alias admission).
// On the GPU thread the clean reader refuses and the producer reader publishes the Vulkan bytes; the alias predicate
// refuses a Private range. No JIT access to the page and no lease: under the selection a JIT fault on a watched page is
// terminal, and none is expected here.
inline void AliasReadFixtureContracts() {
 auto* renderer=VM::GpuResourcesForTest();
 Check(renderer && AgcDriver::AgcDriverRendererPresent(),"real renderer installed for the alias read");
 Check(CpPipeline::Mode()==2 && !renderer->GuestComputeOwner(),"alias read: no native routes, inline CP pipeline, no guest compute owner");
 int64_t physical=0; void* view=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,TRACKER_PAGE_SIZE,TRACKER_PAGE_SIZE,11,&physical)==0 &&
       VM::KernelMapDirectMemory(&view,TRACKER_PAGE_SIZE,0x33,0,physical,TRACKER_PAGE_SIZE)==0 && view,"single Direct CPU/GPU read/write view");
 const auto page=reinterpret_cast<uint64_t>(view),target=page+8;
 constexpr uint64_t old_bytes=0x4f4c444259544553ull,sentinel=0x53454e54494e454cull; constexpr uint32_t fill=0x4c4f4144u;
 constexpr uint64_t filled=uint64_t(fill)<<32|fill;
 *Common::GuestMemory::Pointer<uint64_t>(target,8)=old_bytes;
 auto& buffers=renderer->GetBufferCache();
 renderer->GetGpu().FillGpuBufferForTest(page,TRACKER_PAGE_SIZE,fill);
 uint64_t backing=0;
 Check(VM::TryReadBacking(target,&backing,sizeof(backing)) && backing==old_bytes,"retired vkCmdFillBuffer leaves the guest backing old");
 Check(buffers.IsRegionGpuModified(page,TRACKER_PAGE_SIZE),"the filled page is GPU-modified in the tracker");
 bool on_gpu=false,dirty=false,clean=true; uint64_t clean_out=sentinel;
 renderer->GetGpu().SendCommandSync([&] { on_gpu=GuestGpu::IsGpuThread(); dirty=buffers.HasGpuDirtyBytes(target,8); clean=VM::TryReadCleanBufferBacking(target,&clean_out,sizeof(clean_out)); });
 Check(on_gpu && dirty,"the GPU thread sees GPU-dirty bytes before publication");
 Check(!clean && clean_out==sentinel,"the clean reader refuses a GPU-dirty range and writes nothing");
 bool read_ok=false; uint64_t read=0;
 renderer->GetGpu().SendCommandSync([&] { read_ok=GuestGpu::IsGpuThread() && VM::TryReadBufferBacking(target,&read,sizeof(read)); });
 Check(read_ok && read==filled && read!=old_bytes,"the producer reader on the GPU thread returns the Vulkan bytes");
 backing=0;
 Check(VM::TryReadBacking(target,&backing,sizeof(backing)) && backing==filled && !buffers.IsRegionGpuModified(page,TRACKER_PAGE_SIZE),"publication wrote the Vulkan bytes to the guest backing");
 const auto committed=VM::AllocateRuntimeMemory(0,TRACKER_PAGE_SIZE,Common::VirtualMemory::Mode::ReadWrite,"fixture-alias-read-private");
 Check(committed,"committed Private range");
 // Queried before the predicate: IsRegionCpuModified may create a region manager (all CPU-dirty, no protection).
 const bool private_cpu=buffers.IsRegionCpuModified(committed,TRACKER_PAGE_SIZE),direct_cpu=buffers.IsRegionCpuModified(page,TRACKER_PAGE_SIZE);
 const auto private_verdict=VM::AliasReadable(committed+8,8,TRACKER_PAGE_SIZE),direct_verdict=VM::AliasReadable(target,8,TRACKER_PAGE_SIZE);
 Check(private_verdict==VM::AliasRead::Private && direct_verdict==VM::AliasRead::Readable,"alias predicate refuses the Private range and admits the Direct page");
 Check(buffers.IsRegionCpuModified(committed,TRACKER_PAGE_SIZE)==private_cpu && buffers.IsRegionCpuModified(page,TRACKER_PAGE_SIZE)==direct_cpu,"the alias predicate leaves the tracker unchanged");
 std::printf("ALIAS_READ_PASS read=0x%llx old=0x%llx clean=refused private=refused mode=2 scope=fixture_buffer_producer_only\n",(unsigned long long)read,(unsigned long long)old_bytes);
 VM::PrintAliasReadCounters();
}
inline void ReleaseClockIrqRendererContracts(RenderContext& renderer) {
 namespace EQ=Libs::LibKernel::EventQueue;
 constexpr uint64_t page_bytes=TRACKER_PAGE_SIZE, bytes=2*page_bytes;
 constexpr int event_id=0;
 constexpr uint32_t context=0xabcd;
 constexpr bool drain=Common::GuestMemory::FexBuild; // as graphicsRun.cpp
 int64_t physical=0; void* view=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,bytes,page_bytes,11,&physical)==0 &&
       VM::KernelMapDirectMemory(&view,bytes,0x33,0,physical,page_bytes)==0 && view,"Direct PM4 root and clock on distinct pages");
 const auto root_address=reinterpret_cast<uint64_t>(view), clock=root_address+page_bytes;
 const auto next_clock=clock+sizeof(uint64_t);
 const std::array<uint32_t,34> packets{
  0xc0064900,0x00000528,0x60010000,uint32_t(clock),uint32_t(clock>>32),0,0,0,
  0xc0064900,0x06000514,0x01010000,0,0,0,0,context,
  0xc0001030,0,
  0xc0064900,0x00000528,0x60010000,uint32_t(next_clock),uint32_t(next_clock>>32),0,0,0,
  0xc0064900,0x06000514,0x01010000,0,0,0,0,context+1,
 };
 const auto words=std::span<const uint32_t>(packets).first(drain ? packets.size() : 16);
 std::memcpy(Common::GuestMemory::Pointer<void>(root_address,words.size_bytes()),words.data(),words.size_bytes());
 auto root=VM::RetainDirectPm4Root(root_address,uint32_t(words.size()));
 Check(bool(root),"retain the exact clock and IRQ packets");
 struct Witness {
  CommandScheduler& scheduler;
  uint64_t* clocks;
  std::array<std::atomic<uint64_t>,2> values{},ticks{};
  std::atomic_uint calls{0};
  std::atomic_bool ordered{true};
 } witness{renderer.GetCommandScheduler(),reinterpret_cast<uint64_t*>(VM::BackingHostAddress(clock,2*sizeof(uint64_t)))};
 Check(witness.clocks!=nullptr,"clock witness reads the canonical words written by the scalar leases");
 std::atomic_ref<uint64_t>(witness.clocks[0]).store(0,std::memory_order_relaxed);
 std::atomic_ref<uint64_t>(witness.clocks[1]).store(0,std::memory_order_relaxed);
 EQ::KernelEqueue eq=EQ::KERNEL_EQUEUE_INVALID;
 Check(EQ::KernelCreateEqueue(&eq,"fixture-release-clock-irq")==0,"create the IRQ witness queue");
 EQ::KernelEqueueEvent observer{};
 observer.event.ident=event_id;
 observer.event.filter=EQ::KERNEL_EVFILT_GRAPHICS;
 observer.filter.data=&witness;
 observer.filter.trigger_func=[](EQ::KernelEqueueEvent* event,void* data) {
  auto& witness=*static_cast<Witness*>(event->filter.data);
  const auto index=witness.calls.fetch_add(1,std::memory_order_relaxed);
  if(index>=witness.values.size() || (reinterpret_cast<uintptr_t>(data)>>16)!=context+index) {
   witness.ordered=false;
  } else {
   witness.values[index].store(std::atomic_ref<uint64_t>(witness.clocks[index]).load(std::memory_order_acquire),std::memory_order_relaxed);
   witness.ticks[index]=witness.scheduler.CurrentTick();
  }
  event->event.data=reinterpret_cast<intptr_t>(data);
  event->triggered=true;
 };
 Check(EQ::KernelAddEvent(eq,observer)==0,"register the actual graphics interrupt observer");
 renderer.AddInterruptEq(eq,event_id);
 auto& gpu=renderer.GetGpu();
 gpu.SubmitGuestRootGraphics(std::move(root));
 constexpr Libs::LibKernel::KernelUseconds timeout=2'000'000;
 EQ::KernelEvent result{}; int count=0;
 Check(EQ::KernelWaitEqueue(eq,&result,1,&count,&timeout)==0 && count==1 &&
       (result.data==(intptr_t(context)<<16) || (drain && result.data==(intptr_t(context+1)<<16))),
       "receive a matching graphics IRQ from the CP");
 Check(gpu.WaitForIdle(2000),"retire the clock–IRQ PM4 slice");
 gpu.SendCommandSync([&] {
  auto& scheduler=renderer.GetCommandScheduler();
  renderer.WaitGuestScopeTick(scheduler.CurrentTick(),"clock_irq_fixture");
  scheduler.PopPendingOperations();
 });
 const auto expected=drain ? 2u : 1u;
 std::array<uint64_t,2> published{};
 Check(witness.calls==expected && witness.ordered && VM::TryReadBacking(clock,published.data(),sizeof(published)),
       "deliver exactly the expected clock IRQs in stream order");
 for(size_t i=0;i<expected;++i)
  Check(published[i] && witness.values[i]==published[i],"publish each clock before its IRQ");
 if(drain) {
  Check(witness.ticks[0] && witness.ticks[0]==witness.ticks[1],"reuse the same retired tick for the next clock and IRQ");
  std::puts("GUEST_PM4_CLOCK_IRQ_DRAIN_PASS clocks=2 submissions_between=0");
 }
 renderer.DeleteInterruptEq(eq,event_id);
 Check(EQ::KernelDeleteEqueue(eq)==0 && VM::KernelMunmap(root_address,bytes)==0 && VM::KernelReleaseDirectMemory(physical,bytes)==0,"release the IRQ witness and PM4 allocation");
 std::printf("GUEST_PM4_CLOCK_IRQ_ORDER_PASS clocks=%u irqs=%u\n",expected,expected);
}
inline void PublishPrincipalStack() {
 // The direct probe skips AGC submission, which normally publishes the principal's stack for FEX authority.
 const auto* table=Common::Singleton<RuntimeLinker>::Instance()->Symbols();
 const auto& symbols=table->Records();
 const auto sched=std::ranges::find_if(symbols,[&](const auto& symbol) { return symbol.versioned_name=="P41kTWUS3EI[libkernel_v1][libkernel_v1.1][Func]" && table->IsActive(symbol); });
 Check(sched!=symbols.end(),"live pthread_getschedparam binding");
 const auto get_sched=AddImportThunk(sched->vaddr,sched->hle_adapter,sched->versioned_name,sched->dbg_name,sched->hle_signature);
 Check(get_sched && Returned(get_sched,{PthreadGuestSelf(),memory+0x100,memory+0x104})==0,"publish the fixture principal's stack through the guest bridge");
}
inline void GpuCodeVmRecaptureContracts() {
 auto* renderer=VM::GpuResourcesForTest();
 Check(renderer,"real renderer for shader VM recapture");
 constexpr uint64_t page=TRACKER_PAGE_SIZE;
 int64_t physical=0,other_physical=0;
 void* view=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,2*page,page,11,&physical)==0 &&
       VM::KernelMapDirectMemory(&view,2*page,0x33,0,physical,page)==0 &&
       VM::KernelAllocateDirectMemory(0,0x200000000,page,page,11,&other_physical)==0,"allocate separate shader/PM4 pages and a disjoint Direct backing");
 const uint64_t base=reinterpret_cast<uint64_t>(view),root_address=base+page+0x100;
 const std::array<uint64_t,1> addresses{base+0x100};
 const std::array<uint32_t,2> words{0xbf800000u,0xbf810000u};
 const std::array<uint32_t,5> packet{0xc0033500u,1,0,1,0};
 Check(VM::TryWriteBacking(addresses[0],words.data(),sizeof(words)) &&
       VM::TryWriteBacking(root_address,packet.data(),sizeof(packet)),"seed the Direct shader and the draw packet");
 ShaderMappedData metadata{};metadata.type=Prospero::ShaderBinaryType::kGs;metadata.code_size_bytes=sizeof(words);
 ShaderMapUserData(addresses[0],metadata);
 void* other=nullptr;
 {
  auto root=VM::RetainDirectPm4Root(root_address,packet.size());
  Check(bool(root),"retain the same PM4 root throughout recapture");
  Pm4Execution execution(std::move(root));execution.InitRetryForTest(0,false);
  GpuCodeRequest request;
  std::chrono::steady_clock::time_point deadline;
  Check(execution.PrepareGpuCodeRequest(1,packet,std::chrono::steady_clock::now(),request,deadline,true)==Status::Ready,"bind the real draw request and its deadline");
  uint64_t generation=0,current=0;
  Check(VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"read the selected VM generation");
  auto pending=SelectGpuCodeForTest(addresses[0],generation,request,VM::GpuCodeRoute::DirectOnly);
  auto exhausted=SelectGpuCodeForTest(addresses[0],generation,request,VM::GpuCodeRoute::DirectOnly);
  Check(pending && exhausted,"select the same shader before the VM edit");
  const auto original=GpuCodeSelectionStateForTest(pending);
  Check(VM::KernelMapDirectMemory(&other,page,0x33,0,other_physical,page)==0 &&
        VM::TryGpuCodeVmGeneration(current)==Status::Ready && current>generation,"map a physically and virtually disjoint Direct page after selection");
  renderer->GetGpu().SendCommandSync([&] {
   const auto previous=ExchangeGpuCodeExecutionForTest(&execution);
   for(unsigned i=1;i<GpuCodeRecaptureLimit;++i) Check(NoteGpuCodeRecaptureGuest(),"leave one request recapture available");
   const auto canary=std::make_shared<const ComputeCodeSnapshot>();
   auto published=canary;
   VM::GpuCodeRefusal refusal{};
   const auto capture=[&](auto& selection,const GpuCodeSelection* until_restarted=nullptr) {
    Status status;
    do {
     refusal={};
     VM::GpuCodeRefusalScope scope(refusal);
     status=SnapshotGpuCodeSet(addresses,std::span(&published,1),selection,VM::GpuCodeRoute::DirectOnly,request,deadline);
    } while(status==Status::RetryAuthority && (!until_restarted || selection.get()==until_restarted) && std::chrono::steady_clock::now()<deadline);
    return status;
   };
   const auto* stale=pending.get();
   const auto restarted=capture(pending,stale);
   if(restarted!=Status::RetryAuthority) std::fprintf(stderr,"vm recapture status=%u site=%s inventory=%s\n",unsigned(restarted),refusal.site ? refusal.site : "none",refusal.inventory_branch ? refusal.inventory_branch : "none");
   Check(restarted==Status::RetryAuthority,"stale capture asks for a fresh selection");
   Check(pending && pending.get()!=stale && published==canary && !original.preparation->RetainsConsumer(),"stale capture releases the old reservation without publishing");
   const auto fresh=GpuCodeSelectionStateForTest(pending);
   Check(!fresh.selected && fresh.request==request && fresh.preparation->deadline==deadline,"fresh selection preserves the request and deadline");
   Check(capture(pending)==Status::Ready && !pending && published && std::ranges::equal(published->code,words) &&
         published->metadata_owner==original.owner && published->gpu_identity.vm_generation==current &&
         published->gpu_identity.direct && published->gpu_identity.direct->physical==uint64_t(physical)+0x100,"fresh capture publishes the exact shader under the new generation");
   const auto valid=published;
   Check(capture(exhausted)==Status::CoherenceUnavailable && !exhausted && published==valid &&
         refusal.site && std::string_view(refusal.site)=="selection.recapture_budget","the next stale capture exhausts the same request budget and preserves the published snapshot");
   ExchangeGpuCodeExecutionForTest(previous);
  });
 }
 ShaderUnmapForTest(addresses[0]);
 Check(VM::KernelMunmap(reinterpret_cast<uint64_t>(other),page)==0 && VM::KernelCheckedReleaseDirectMemory(other_physical,page)==0 &&
       VM::KernelMunmap(base,2*page)==0 && VM::KernelCheckedReleaseDirectMemory(physical,2*page)==0,"release both Direct allocations after recapture");
 Oracle("GPU_CODE_VM_RECAPTURE_PASS");
}
inline void ReserveFixedContracts(RuntimeLinker* linker) {
 const auto reserve=Thunk(linker,"Memory::KernelReserveVirtualRange"),release=Thunk(linker,"Memory::KernelCheckedReleaseDirectMemory");
 const auto cell=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-reserve-fixed-cell");
 int64_t physical=0; void *view=nullptr,*alias=nullptr;
 Check(cell && VM::KernelAllocateDirectMemory(0,0x200000000,0x8000,0x4000,12,&physical)==0 &&
       VM::KernelMapDirectMemory(&view,0x8000,0xf3,0,physical,0x4000)==0 && VM::KernelMapDirectMemory(&alias,0x8000,0xf3,0,physical,0x4000)==0,"two views of one Direct allocation and a reservation cell");
 const auto base=reinterpret_cast<uint64_t>(view);
 *Common::GuestMemory::Pointer<uint64_t>(cell,8)=base;
 const auto aliased=Invoke(reserve,{cell,0x8000,0x10,0});
 const auto live=Invoke(release,{uint64_t(physical),0x8000});
 Check(!aliased.returned && aliased.reason=="RESERVE_FIXED_LIVE_ALIAS" && !live.returned && live.reason=="DIRECT_RELEASE_LIVE_ALIAS","an outside view stops the fixed reservation and the release");
 VM::VirtualQueryInfo kept{};
 Check(VM::KernelVirtualQuery(view,0,&kept,sizeof(kept))==0 && kept.protection==0xf3 && VM::KernelMunmap(reinterpret_cast<uint64_t>(alias),0x8000)==0,"the refusals keep the view");
 Check(uint32_t(Returned(reserve,{cell,0x8000,0x90,0}))==0x8002000cu,"a no-overwrite reservation over the view fails like native");
 Check(Returned(reserve,{cell,0x8000,0x10,0})==0 && *Common::GuestMemory::Pointer<const uint64_t>(cell,8)==base,"a fixed reservation replaces the only view");
 Check(Returned(release,{uint64_t(physical),0x8000})==0 && VM::KernelMunmap(base,0x8000)==0 && VM::FreeGuestMemory(cell,0x4000),"the replaced allocation is released through the bridge");
 std::puts("RESERVE_FIXED_REPLACE_PASS");
}
// Run after WatchLoadRendererContracts, which has already bound the scheduler to the graphics CP.
inline void WatchLoadTextureRendererContracts() {
 auto* renderer=VM::GpuResourcesForTest();
 Check(renderer && AgcDriver::AgcDriverRendererPresent(),"real renderer installed for the image write-back load");
 constexpr uint64_t bytes=TRACKER_PAGE_SIZE;
 int64_t physical=0; void* view=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,bytes,bytes,11,&physical)==0 &&
       VM::KernelMapDirectMemory(&view,bytes,0x33,0,physical,bytes)==0 && view,"single Direct CPU/GPU read/write image view");
 const auto page=reinterpret_cast<uint64_t>(view);
 constexpr std::array<uint64_t,2> stale{0x4f4c444259544553ull,0x5354414c45544558ull};
 constexpr std::array<float,4> texel{1.0f,2.0f,3.0f,4.0f};
 constexpr auto expected=std::bit_cast<std::array<uint64_t,2>>(texel);
 std::memcpy(Common::GuestMemory::Pointer<void>(page,sizeof(stale)),stale.data(),sizeof(stale));
 Code c;
 c.Mov(0,page);
 c.B({0x48,0x8b,0x10}); // mov rdx,[rax]
 c.B({0x48,0x89,0xd0,0xc3}); // mov rax,rdx; ret
 const auto entry=c.Load("fixture-image-writeback-load-code");

 auto& textures=renderer->GetTextureCache();
 auto& scheduler=renderer->GetCommandScheduler();
 bool previous_readback=false;
 uint64_t tick=0;
 TextureCache::ImageDesc desc{};
 desc.info.data.address=page;
 desc.info.extent=vk::Extent3D{32,32,1};
 desc.view_info.format=desc.info.pixel_format=vk::Format::eR32G32B32A32Sfloat;
 desc.info.guest_format=Prospero::BufferFormat::k32_32_32_32Float;
 desc.info.UpdateSize();
 Check(desc.info.data.size==bytes,"linear RGBA32F image occupies exactly one tracker page");
 renderer->GetGpu().SendCommandSync([&] {
  const auto id=textures.FindImage(desc,true);
  Check(bool(id) && textures.GetImage(id).info.data==desc.info.data,"TextureCache retained the exact image range");
  {
   std::scoped_lock lock(textures.m_lock);
   textures.ClearImage(scheduler.Current(),id,desc.info.pixel_format,{vk::ImageAspectFlagBits::eColor,0,1,0,1},vk::ClearValue{vk::ClearColorValue{texel}});
  }
  renderer->WaitGuestScopeTick(scheduler.CurrentTick(),"image_writeback_load_fixture");
  Check(WatchStoreHostRights(page)==VM_PROT_READ,"retired Vulkan clear leaves the image write-watched");
  Check(!renderer->GetBufferCache().IsRegionGpuModified(page,bytes),"image page has no BufferCache GPU writes");

  std::scoped_lock lock(textures.m_lock);
  previous_readback=textures.m_readback_storage_images;
  textures.m_readback_storage_images=true;
  Check(textures.DownloadImageMemory(id),"TextureCache recorded a real image download and write-back");
  // Keep the write-back tick unsubmitted so the fault has to submit it.
  tick=scheduler.CurrentTick();
 });
 std::array<uint64_t,2> backing{};
 Check(VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale,"retired Vulkan clear left the guest backing stale");
 Check(textures.WriteBackTick(page,1)==tick && scheduler.PriorityOperationsPending(tick) &&
       WatchStoreHostRights(page)==VM_PROT_NONE,"pending image write-back traps CPU access");

 const auto replays=WatchLoadBridgeForTest(nullptr);
 const auto loaded=Returned(entry,{});
 const auto replayed=WatchLoadBridgeForTest(nullptr)-replays;
 Check(replayed==1,"production image fault service permits one HLT replay");
 Check(scheduler.CurrentTick()>tick && !scheduler.PriorityOperationsPending(tick) &&
       textures.WriteBackTick(page,1)==0 && WatchStoreHostRights(page)==VM_PROT_READ,"image fault submitted and drained the write-back, restoring the write watch");
 Check(loaded==expected[0] && VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==expected,"FEX replay and backing both see the Vulkan texel");

 constexpr std::array<float,4> store_texel{9.0f,10.0f,11.0f,12.0f};
 constexpr auto store_expected=std::bit_cast<std::array<uint64_t,2>>(store_texel);
 constexpr uint64_t cpu_word=0x5752495445424143ull;
 Code store;
 store.Mov(0,page);
 store.Mov(2,cpu_word);
 store.B({0x48,0x89,0x10,0x48,0x8b,0x40,0x08,0xc3}); // store the first half and return the second
 const auto store_entry=store.Load("fixture-image-writeback-store-code");
 uint64_t store_tick=0;
 renderer->GetGpu().SendCommandSync([&] {
  std::scoped_lock lock(textures.m_lock);
  const auto ids=textures.FindImagesInRegion(page,bytes);
  Check(ids.size()==1,"reuse the image with a new Vulkan write");
  const auto id=ids.front();
  textures.ClearImage(scheduler.Current(),id,desc.info.pixel_format,{vk::ImageAspectFlagBits::eColor,0,1,0,1},vk::ClearValue{vk::ClearColorValue{store_texel}});
  Check(textures.DownloadImageMemory(id),"queue an image postimage before the partial CPU store");
  store_tick=scheduler.CurrentTick();
 });
 Check(textures.WriteBackTick(page,1)==store_tick && WatchStoreHostRights(page)==VM_PROT_NONE &&
       VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==expected,
       "the pending GPU write is still absent from the CPU backing before the store");
 // KYTY_FEX_FIXTURE_GPU_FAULT_SLICE=1: HandleGpuFault serves this store in two faults, each with one entry, one return and one
 // HLT replay. The first finds the pending write-back on a no-access page and lands it, which leaves the image write watch
 // (read only); the replayed store faults on that watch and the second invalidates the image. Nothing else is served.
 const char* slice_option=std::getenv("KYTY_FEX_FIXTURE_GPU_FAULT_SLICE");
 const bool slice=slice_option && std::strcmp(slice_option,"1")==0;
 std::array<uint64_t,12> slice_stats{};
 const auto store_before=WatchStoreBridgeForTest(nullptr);
 if(slice) GpuFaultSliceForTest(true,nullptr,0);
 const auto neighbor=Returned(store_entry,{});
 if(slice) {
  GpuFaultSliceForTest(false,slice_stats.data(),slice_stats.size());
  // Printed before the checks, so that a failed check still leaves the counters.
  std::printf("FEX_WATCH_GPU_STORE_SLICE entries=%llu returns=%llu served=%llu replays=%llu writeback_resolver_us=%.1f writeback_fault_us=%.1f watch_resolver_us=%.1f watch_fault_us=%.1f\n",
              (unsigned long long)slice_stats[0],(unsigned long long)slice_stats[1],(unsigned long long)slice_stats[2],(unsigned long long)slice_stats[3],
              slice_stats[4]/1000.0,slice_stats[5]/1000.0,slice_stats[6]/1000.0,slice_stats[7]/1000.0);
  Check(slice_stats[0]==2 && slice_stats[1]==2 && slice_stats[2]==2 && slice_stats[3]==2,"GPU fault slice: two HandleGpuFault entries, two returns, two replays");
 }
 Check(WatchStoreBridgeForTest(nullptr)-store_before==(slice ? 2u : 1u) &&
       WatchStoreHostRights(page)==(VM_PROT_READ|VM_PROT_WRITE) &&
       textures.WriteBackTick(page,1)==0 && neighbor==store_expected[1] &&
       VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==std::array{cpu_word,store_expected[1]},
       slice ? "the resolver serves the store in two faults, preserving the untouched GPU-written bytes" : "the FEX store replays once, preserving the untouched GPU-written bytes");
 // The DirectCpu scope below is outside the slice.
 if(slice) { std::puts("FEX_WATCH_GPU_STORE_TEXTURE_SLICE_PASS"); return; }
 std::puts("FEX_WATCH_GPU_STORE_TEXTURE_PASS");

 auto& gpu=renderer->GetGpu();
 const auto begin_image_scope=[&](VM::DirectGpuResourceAccess access,bool sampled=false) {
  const std::array requests{VM::DirectGpuResourceRequest{page,bytes,access},
                            VM::DirectGpuResourceRequest{page,bytes,VM::DirectGpuResourceAccess::Read}};
  const auto selected=std::span(requests).first(sampled ? 2 : 1);
  auto owner=std::make_shared<VM::DirectGpuResourceBatch>();
  Check(VM::AcquireDirectGpuResourceBatch(selected,*owner)==VM::DirectCpuStatus::Ready &&
        renderer->BeginGuestComputeResources(owner)==VM::DirectCpuStatus::Ready,"acquire a real image scope");
  return owner;
 };
 ImageId published_image{};
 const bool check_scope_exit=!renderer->GetGraphics().readback_queue;
 constexpr bool reclaim=Common::GuestMemory::FexBuild; // as renderContext.cpp
 const bool draw_scope=check_scope_exit && Common::GuestMemory::FexBuild;
 const auto* idle_threshold=std::getenv("KYTY_IDLE_SUBMIT_MIN_FRAME_MS");
 const bool check_idle=check_scope_exit && idle_threshold && std::string_view(idle_threshold)=="0";
 uint64_t flip_tick=0;
 unsigned flip_releases=0;
 // Holding an idle port stops blank frames from submitting to the shared queue during the retirement check.
 const int video_port=check_scope_exit ? Libs::VideoOut::VideoOutOpen(0,0,0,nullptr) : 0;
 if(check_scope_exit) Check(video_port>0 && Libs::VideoOut::VideoOutWaitVblank(video_port)==0,"drain the idle presenter before checking the retired queue");
 gpu.SendCommandSync([&] {
  textures.m_readback_storage_images=previous_readback;
  textures.UnmapMemory(page,bytes);
  renderer->WaitGuestScopeTick(scheduler.CurrentTick(),"image_reuse_fixture");
  scheduler.PopPendingOperations();
  const std::vector<VM::DirectCpuLease> draw_targets;
  const auto entry_tick=scheduler.CurrentTick();
  if(draw_scope) renderer->SetGuestDrawTargets(&draw_targets);
  const auto owner=begin_image_scope(VM::DirectGpuResourceAccess::ReadWrite);
  if(draw_scope) Check(scheduler.CurrentTick()==entry_tick,"draw resource admission reuses the retired queue");
  auto output=desc;
  output.type=TextureCache::BindingType::Storage;
  published_image=textures.FindImage(output,true);
  Check(bool(published_image),"create a Vulkan image for the postimage");
  {
   std::scoped_lock lock(textures.m_lock);
   textures.ClearImage(scheduler.Current(),published_image,desc.info.pixel_format,{vk::ImageAspectFlagBits::eColor,0,1,0,1},vk::ClearValue{vk::ClearColorValue{texel}});
  }
  const auto flags=vk::BufferUsageFlagBits::eTransferDst|vk::BufferUsageFlagBits::eTransferSrc|vk::BufferUsageFlagBits::eStorageBuffer;
  auto snapshot=std::make_unique<Buffer>(renderer->GetGraphics(),scheduler,MemoryUsage::Download,0,flags,bytes);
  Check(textures.RecordGuestComputeDownload(page,bytes,page,*owner,*snapshot)==GuestRange{page,bytes},
        "record the full linear postimage");
  Check(owner->WaitGpuRetired()==VM::DirectCpuStatus::Ready,"retire the postimage readback");
  snapshot->Invalidate(0,bytes);
  Check(owner->PublishRetiredBacking(page,snapshot->Mapped().first(bytes))==VM::DirectCpuStatus::Ready,"publish the image postimage");
  textures.CompleteGuestComputeDownload(page,bytes);
  Check(textures.KeepGuestComputeImage(page,bytes,snapshot),"detach the published image");
  if(check_scope_exit) Check(scheduler.TryReuseRetiredSharedQueue(),"detached image leaves an empty retired queue");
  const auto tick=scheduler.CurrentTick();
  renderer->EndGuestComputeResources();
  if(check_scope_exit) {
   Check(scheduler.CurrentTick()==tick,"scope exit preserves the tick when it queued no release");
   if(draw_scope) {
    renderer->SetGuestDrawTargets(nullptr);
    std::puts("GUEST_DRAW_SCOPE_REUSE_RETIRE_PASS entry=1 exit=1");
   }
   std::atomic_uint calls{0};
   Check(scheduler.TryReuseRetiredSharedQueue([&] { ++calls; }),"queue a callback on the retired tick");
   const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
   Check(scheduler.WaitPriorityOperationsUntil(tick-1,deadline) && calls==1 && scheduler.CurrentTick()==tick,"retired callback completes without submitting the current tick");
   if(check_idle) {
    for(unsigned i=0;i<32;++i) PerfStats::NoteWork();
    Check(!scheduler.IdleSubmitDue() && scheduler.CurrentTick()==tick,
          "a stale work count cannot submit an empty retired buffer");
   }
   scheduler.DeferPriorityOperation([&] { ++calls; });
   Check(!scheduler.TryReuseRetiredSharedQueue([&] { calls+=100; }) && calls==1,"retirement reuse cannot pass a pending callback");
   if(check_idle) {
    for(unsigned i=0;i<32;++i) PerfStats::NoteWork();
    Check(scheduler.IdleSubmitDue(),"a pending priority callback still needs the idle submission");
   }
   renderer->WaitGuestScopeTick(tick,"retired_priority_fixture");
   scheduler.PopPendingOperations();
   Check(calls==2,"priority callback on the current tick executes once after submission");
   std::puts("GUEST_RETIRED_PRIORITY_CALLBACK_PASS retired=1 pending_refused=1");
   if(check_idle) {
    flip_tick=scheduler.CurrentTick();
    scheduler.DeferRelease([&] { ++flip_releases; });
   }
  }
 });
 if(check_idle) {
  const auto* error=VM::SetFlipMemoryEffectGuest([&]() -> const char* {
   if(scheduler.CurrentTick()!=flip_tick || flip_releases!=1) return "a release must run before the effect without a new tick";
   std::vector<VM::AgcSetFlipView> views;
   if(const auto* e=VM::AgcSetFlipViews(page,sizeof(uint64_t),true,views)) return e;
   if(const auto* e=VM::PrepareSetFlipMemory(views)) return e;
   return scheduler.CurrentTick()==flip_tick ? nullptr : "preparing clean output submitted an empty buffer";
  });
  if(error) std::fprintf(stderr,"retired boundary: %s\n",error);
  Check(!error && flip_releases==1,"retain the retired tick on both sides of SetFlip CPU preparation");
  std::puts("GUEST_RETIRED_BOUNDARIES_PASS");
 }
 if(check_scope_exit) Check(Libs::VideoOut::VideoOutClose(video_port)==0,"close the idle video port");
 Check(WatchStoreHostRights(page)==(VM_PROT_READ|VM_PROT_WRITE),"cached image owns no guest page watch");
 auto* byte=Common::GuestMemory::Pointer<uint8_t>(page,1);
 const uint8_t same=*byte;
 *byte=uint8_t(same^1);
 gpu.SendCommandSync([&] {
  const auto owner=begin_image_scope(VM::DirectGpuResourceAccess::Read);
  auto sampled=desc;
  const auto id=textures.FindImage(sampled,true,nullptr,true);
  Check(id && id!=published_image && textures.GetImage(id).IsCpuDirty(),"one changed byte forbids stale Vulkan image reuse");
  if(reclaim) {
   Check(GuestDmaProbe(),"retired buffer release needs the biased DMA probe");
   Check(bool(renderer->GetBufferCache().FindBuffer(page,bytes)),"create the covering Vulkan buffer");
  }
  if(check_scope_exit) Check(owner->WaitGpuRetired()==VM::DirectCpuStatus::Ready && scheduler.TryReuseRetiredSharedQueue(),"retire the replacement before scope invalidation");
  const auto tick=scheduler.CurrentTick();
  renderer->EndGuestComputeResources();
  if(check_scope_exit) Check(scheduler.CurrentTick()==tick+unsigned(!reclaim) && scheduler.NoPrivateCallbacksGuest(),
                            "scope exit retires the image and buffer, reusing the tick only when enabled");
  if(reclaim) Check(!renderer->GetBufferCache().IsRegionRegistered(page,bytes),"scope exit removes the retired buffer from the cache");
 });
 *byte=same;
 gpu.SendCommandSync([&] {
  const auto owner=begin_image_scope(VM::DirectGpuResourceAccess::ReadWrite);
  auto sampled=desc;
  const auto id=textures.FindImage(sampled,true,nullptr,true);
  Check(id && id!=published_image && textures.GetImage(id).IsCpuDirty(),"a writable backing cannot reuse the published image");
  renderer->EndGuestComputeResources();
 });
 gpu.SendCommandSync([&] {
  const auto owner=begin_image_scope(VM::DirectGpuResourceAccess::Read);
  auto sampled=desc;
  const auto id=textures.FindImage(sampled,true,nullptr,true);
  Check(id==published_image && !textures.GetImage(id).IsCpuDirty(),"matching bytes restore the original Vulkan image without an upload");
  renderer->EndGuestComputeResources();
 });
 std::puts("GUEST_COMPUTE_IMAGE_REUSE_PASS exact_postimage=1 changed_byte_miss=1 writable_backing_miss=1");
 if(check_scope_exit) std::printf("GUEST_COMPUTE_SCOPE_EXIT_RETIRE_PASS reused=1 retired_release=%u\n",unsigned(reclaim));
 std::memcpy(Common::GuestMemory::Pointer<void>(page,sizeof(stale)),stale.data(),sizeof(stale));
 constexpr uint64_t transfer_bytes=7*bytes;
 int64_t transfer_physical=0;
 void* transfer_view=nullptr;
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,transfer_bytes,bytes,11,&transfer_physical)==0 &&
       VM::KernelMapDirectMemory(&transfer_view,transfer_bytes,0x33,0,transfer_physical,bytes)==0 && transfer_view,
       "Direct consumer image, PM4 root and labels use disjoint pages");
 const auto copy_page=reinterpret_cast<uint64_t>(transfer_view);
 const auto root_page=copy_page+bytes;
 gpu.SendCommandSync([&] {
  for(const uint32_t slot:{3u,4u,5u}) {
   const auto image_page=copy_page+slot*bytes;
   const bool single_mip=slot==5;
   const uint32_t width=slot==3 ? 32u : 31u;
   const uint32_t level=single_mip ? 2u : 0u;
   const uint32_t levels=single_mip ? 4u : 1u;
   auto output=desc;
   output.type=TextureCache::BindingType::Storage;
   output.info.data={image_page,0};
   output.info.tile_mode=Prospero::TileMode::kStandard4KB;
   output.info.extent.width=width;
   output.info.resources.levels=levels;
   output.info.pitch=0;
   output.info.UpdateSize();
   const auto size=output.info.data.size;
   Check((single_mip ? size<=2*bytes : size==bytes) && output.info.ReadbackOverwritesBacking()==(width==32),
         "admit only the tiled image with every texel address backed by an active texel");
   if(single_mip)
    Check(output.info.first_tail_level==level && output.info.mip_layout[level+1].offset==output.info.mip_layout[level].offset,
          "two active mips share the selected level's tail block");
   std::vector<uint8_t> expected_image(size,0x5a);
   Check(VM::TryWriteBacking(image_page,expected_image.data(),size),"seed the backing with a padding sentinel");
   const std::array requests{VM::DirectGpuResourceRequest{image_page,size,VM::DirectGpuResourceAccess::ReadWrite}};
   auto owner=std::make_shared<VM::DirectGpuResourceBatch>();
   Check(VM::AcquireDirectGpuResourceBatch(requests,*owner)==VM::DirectCpuStatus::Ready &&
         renderer->BeginGuestComputeResources(owner)==VM::DirectCpuStatus::Ready,"own the entire tiled destination");
   const auto id=textures.FindImage(output,true);
   Check(id && textures.GetImage(id).info.extent.width==width && textures.GetImage(id).info.resources.levels==levels,
         "create a tiled storage image with the requested width and mip count");
   {
    std::scoped_lock lock(textures.m_lock);
    if(single_mip)
     textures.ClearImage(scheduler.Current(),id,output.info.pixel_format,{vk::ImageAspectFlagBits::eColor,0,levels,0,1},
                         vk::ClearValue{vk::ClearColorValue{store_texel}});
    textures.ClearImage(scheduler.Current(),id,output.info.pixel_format,{vk::ImageAspectFlagBits::eColor,level,1,0,1},
                        vk::ClearValue{vk::ClearColorValue{texel}});
   }
   const auto flags=vk::BufferUsageFlagBits::eTransferDst|vk::BufferUsageFlagBits::eTransferSrc|vk::BufferUsageFlagBits::eStorageBuffer;
   Buffer snapshot(renderer->GetGraphics(),scheduler,MemoryUsage::Download,0,flags,size);
   if(single_mip) {
    std::ranges::fill(snapshot.Mapped().first(size),0xa5);
    snapshot.Flush(0,size);
   }
   const auto& mip=output.info.mip_layout[level];
   const auto publication=textures.RecordGuestComputeDownload(image_page,size,image_page,*owner,snapshot,single_mip ? id : ImageId{},level);
   const auto offset=publication.address-image_page;
   Check(publication==(single_mip ? GuestRange{image_page+mip.offset,mip.size} : GuestRange{image_page,size}) &&
         (!single_mip || publication.size<size),"publish only the selected mip's tile span");
   Check(owner->WaitGpuRetired()==VM::DirectCpuStatus::Ready,"retire the tiled image download");
   snapshot.Invalidate(0,size);
   if(single_mip) {
    const auto still_poisoned=[](uint8_t value) { return value==0xa5; };
    Check(std::ranges::all_of(snapshot.Mapped().first(offset),still_poisoned) &&
          std::ranges::all_of(snapshot.Mapped().first(size).subspan(offset+publication.size),still_poisoned),
          "staging outside the selected mip retains the poison");
   }
   std::vector<uint8_t> backing_image(size);
   Check(owner->PublishRetiredBacking(publication.address,snapshot.Mapped().subspan(offset,publication.size))==VM::DirectCpuStatus::Ready &&
         VM::TryReadBacking(image_page,backing_image.data(),size),"publish the tiled image");
   const auto& block=output.info.tiling.block;
   const auto extent=output.info.MipExtent(level);
   const auto columns=(mip.pitch+block.block_width-1u)/block.block_width;
   for(uint32_t y=0;y<extent.height;++y) for(uint32_t x=0;x<extent.width;++x) {
    uint32_t block_offset=0;
    Check(TileGetBlockOffset(block,(x+mip.tail_x)%block.block_width,(y+mip.tail_y)%block.block_height,0,block_offset),
          "locate a guest texel in the selected mip");
    const auto at=mip.offset+block_offset+((y/block.block_height)*columns+x/block.block_width)*block.block_size;
    Check(at+sizeof(texel)<=size,"selected mip texel is within the Direct lease");
    std::memcpy(expected_image.data()+at,texel.data(),sizeof(texel));
   }
   Check(backing_image==expected_image,"write the selected texels and preserve padding and unselected mips");
   textures.CompleteGuestComputeDownload(image_page,size);
   renderer->EndGuestComputeResources();
  }
 });
 gpu.SendCommandSync([&] {
  using Status=VM::DirectCpuStatus;
  std::array<VM::DirectCpuLease,3> leases;
  std::array<VM::DirectGpuDrawAttachment,3> attachments{};
  std::array<std::vector<uint8_t>,3> before;
  std::array<std::vector<uint8_t>,2> staged;
  std::vector<uint8_t> keys(bytes,0xff);
  const std::array values{texel,store_texel};
  for(size_t i=0;i<leases.size();++i) {
   const auto address=copy_page+(3+i)*bytes;
   before[i].resize(bytes,uint8_t(0xa3+i));
   Check(VM::TryWriteBacking(address,before[i].data(),bytes) &&
         VM::AcquireDirectGpuDrawWriteSpan(address,bytes,leases[i])==Status::Ready &&
         VM::PrepareDirectCpu(leases[i])==Status::Ready,"prepare disjoint draw plane and metadata leases");
   attachments[i]={&leases[i],before[i],{}};
  }
  for(size_t i=0;i<staged.size();++i) {
   auto output=desc;
   output.type=TextureCache::BindingType::Storage;
   output.info.data={leases[i].GuestAddress(),0};
   output.info.tile_mode=Prospero::TileMode::kStandard4KB;
   output.info.pitch=0;
   output.info.UpdateSize();
   Check(output.info.data.size==bytes,"stage one tiled draw plane per lease");
   const auto id=textures.FindImage(output,true);
   Check(bool(id),"create the draw plane");
   std::scoped_lock lock(textures.m_lock);
   textures.ClearImage(scheduler.Current(),id,output.info.pixel_format,{vk::ImageAspectFlagBits::eColor,0,1,0,1},vk::ClearValue{vk::ClearColorValue{values[i]}});
   staged[i].resize(bytes);
  }
  const auto tick=scheduler.CurrentTick();
  textures.StageGuestDrawReadbacks(std::span(attachments).first<2>(),staged,leases.back());
  Check(scheduler.CurrentTick()==tick+1,"both tiled draw copies retire on one submission");
  std::vector<uint8_t> current(bytes),wanted(bytes);
  for(size_t i=0;i<attachments.size();++i) {
   Check(leases[i].CopyGpuWriteBacking(current)==Status::Ready && current==before[i],"staging keeps the guest preimages intact");
   if(i==staged.size()) continue;
   for(size_t offset=0;offset<bytes;offset+=sizeof(texel))
    std::memcpy(wanted.data()+offset,values[i].data(),sizeof(texel));
   Check(staged[i]==wanted,"batched conversions keep the two GPU results distinct");
   attachments[i].after=staged[i];
  }
  attachments.back().after=keys;
  for(const auto& attachment:attachments) {
   Check(attachment.lease->PublishGpuWriteSpan(attachment.after)==Status::Ready,"each prepared lease can publish after the shared retirement");
   Check(attachment.lease->CopyGpuWriteBacking(current)==Status::Ready && std::ranges::equal(current,attachment.after),"publish each staged plane followed by metadata");
   textures.UnmapMemory(attachment.lease->GuestAddress(),bytes);
  }
  std::puts("GUEST_DRAW_HTILE_BATCH_PASS planes=2 submissions=1");
 });
 if(draw_scope) {
  std::vector<uint8_t> pattern(bytes),poison(bytes,0xa5),download(bytes);
  for(size_t offset=0;offset<pattern.size();offset+=sizeof(texel)) {
   const std::array pixel{float(offset/sizeof(texel)%7),texel[1],texel[2],texel[3]};
   std::memcpy(pattern.data()+offset,pixel.data(),sizeof(pixel));
  }
  const std::array<uint32_t,4> indices{2,1,3,0};
  Check(VM::TryWriteBacking(copy_page,pattern.data(),bytes) && VM::TryWriteBacking(root_page,indices.data(),sizeof(indices)),"seed a draw target and disjoint indices");
  gpu.SendCommandSync([&] {
   textures.UnmapMemory(copy_page,bytes);
   renderer->WaitGuestScopeTick(scheduler.CurrentTick(),"draw_target_upload_fixture");
   scheduler.PopPendingOperations();
   std::vector<VM::DirectCpuLease> targets(1);
   Check(VM::AcquireDirectGpuDrawWriteSpan(copy_page,bytes,targets.front(),true)==VM::DirectCpuStatus::Ready &&
         VM::PrepareDirectCpu(targets.front(),true)==VM::DirectCpuStatus::Ready,"reserve the upload target under a draw lease");
   auto output=desc;
   output.type=TextureCache::BindingType::RenderTarget;
   output.view_info.usage=vk::ImageUsageFlagBits::eColorAttachment;
   output.info.data.address=copy_page;
   const auto id=textures.FindImage(output,true);
   Check(bool(id),"resolve the exact upload target");
   textures.GetImage(id).MarkCpuDirty();
   const ShaderRecompiler::IR::CompiledShaderInfo program{};
   const ShaderRecompiler::IR::ResourceSnapshot inputs{};
   DrawRenderState state{};
   state.vertex_info[0].stage={.program=&program,.resources=&inputs};
   state.color_count=1;
   state.color_info[0].desc=output;
   state.color_info[0].image_id=id;
   std::array<GuestCmaskClear,RENDER_COLOR_ATTACHMENTS_MAX> clears{};
   auto& executor=renderer->GetRenderExecutor();
   executor.m_guest_draw_resources=&targets;
   executor.m_guest_clears=&clears;
   std::vector<RenderExecutor::GuestComputeWrite> writes;
   const auto upload_tick=scheduler.CurrentTick();
   Check(scheduler.TryReuseRetiredSharedQueue(),"start with an empty retired shared queue");
   Check(executor.BeginGuestDrawResources(0,state,writes,{root_page,sizeof(indices)})==VM::DirectCpuStatus::Ready &&
         renderer->GuestComputeOwner() && writes.empty() && scheduler.CurrentTick()==upload_tick,"keep the target upload unsubmitted while beginning the real draw scope");
   std::array<uint32_t,4> copied_indices{};
   Check(renderer->GuestComputeOwner()->CopyBacking(root_page,{reinterpret_cast<uint8_t*>(copied_indices.data()),sizeof(copied_indices)})==VM::DirectCpuStatus::Ready && copied_indices==indices,"read the draw inputs under their own batch");
   Check(textures.DownloadGuestDraw(targets.front(),poison,download) && download==pattern && scheduler.CurrentTick()==upload_tick+1,
         "read back the uploaded Vulkan color image from the original tick");
   executor.FinishGuestDrawResources();
   executor.m_guest_draw_resources=nullptr;
   executor.m_guest_clears=nullptr;
   Check(!renderer->GuestComputeOwner() && !renderer->HasGuestDrawTargets(),"release the draw input and target scopes");
   std::puts("GUEST_DRAW_TARGET_UPLOAD fixture=1 tick_advance=1");
  });
 }
 if constexpr(Common::GuestMemory::FexBuild) { // as renderDraw.cpp
  Check(VM::TryWriteBacking(copy_page,stale.data(),sizeof(stale)),"seed the color attachment backing");
  gpu.SendCommandSync([&] {
   std::vector<VM::DirectCpuLease> targets(1);
   Check(VM::AcquireDirectGpuDrawWriteSpan(copy_page,bytes,targets.front(),true)==VM::DirectCpuStatus::Ready &&
         VM::PrepareDirectCpu(targets.front(),true)==VM::DirectCpuStatus::Ready,"reserve a disjoint color attachment");
   auto output=desc;
   output.type=TextureCache::BindingType::Storage;
   output.info.data.address=copy_page;
   const auto id=textures.FindImage(output,true);
   Check(bool(id),"resolve the native color image before the descriptor scope opens");
   std::array<GuestCmaskClear,RENDER_COLOR_ATTACHMENTS_MAX> clears{};
   auto& executor=renderer->GetRenderExecutor();
   executor.m_guest_draw_resources=&targets;
   executor.m_guest_clears=&clears;
   executor.m_guest_draw_emitted=true;
   renderer->SetGuestDrawTargets(&targets);
   const auto owner=begin_image_scope(VM::DirectGpuResourceAccess::Read);
   DrawRenderState state{};
   state.color_count=1;
   state.color_info[0].desc=output;
   state.color_info[0].image_id=id;
   Check(executor.KeepDrawScopeForReadback(state,{}),"admit a color attachment with disjoint read-only inputs");
   state.color_info[0].desc.info.metadata.kind=ImageMetadataKind::Cmask;
   Check(!executor.KeepDrawScopeForReadback(state,{}),"leave metadata attachments on the ordered path");
   const auto tick=scheduler.CurrentTick();
   {
    std::scoped_lock lock(textures.m_lock);
    textures.ClearImage(scheduler.Current(),id,output.info.pixel_format,{vk::ImageAspectFlagBits::eColor,0,1,0,1},
                        vk::ClearValue{vk::ClearColorValue{texel}});
   }
   Check(scheduler.CurrentTick()==tick && VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==stale,
         "retain the descriptor scope with the attachment write still unsubmitted");
   bool released=false;
   if(draw_scope) {
    scheduler.DeferRelease([&] { released=true; });
    Check(!scheduler.TryDrainRetiredReleases() && !released,"keep releases queued while the draw buffer contains work");
   }
   executor.FinishGuestDrawResources();
   executor.m_guest_draw_resources=nullptr;
   executor.m_guest_clears=nullptr;
   executor.m_guest_draw_emitted=false;
   Check(!renderer->GuestComputeOwner() && !renderer->HasGuestDrawTargets() &&
         VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==expected,
         "publish the Vulkan attachment and release its descriptor scope");
   if(draw_scope) {
    std::scoped_lock lock(textures.m_lock);
    Check(released && !textures.m_slot_images.try_get(id) && scheduler.NoPrivateCallbacksGuest() &&
          scheduler.CurrentTick()==tick+1,"retire the target on the readback fence without submitting an empty buffer");
   }
  });
  std::puts("GUEST_DRAW_READBACK_IN_SCOPE_PASS");
 }
 const auto label=root_page+bytes;
 const auto label32=label+8;
 constexpr uint32_t label_value=0xdeadbeef;
 const std::array<uint32_t,45> sync_packets{
  0xc0064900,0x528,0x40010000,uint32_t(label),uint32_t(label>>32),label_value,0,0,
  0xc0079300,0x4000013,uint32_t(label),uint32_t(label>>32),label_value,0,0xffffffff,0,0x19,
  0xc0033700,0x100200,uint32_t(label32),uint32_t(label32>>32),0,
  0xc0064900,0x514,0x20010000,uint32_t(label32),uint32_t(label32>>32),1,0,0,
  0xc0053c00,0x13,uint32_t(label32),uint32_t(label32>>32),1,0xffffffff,0x19,
  0xc0065800,0x80000000,1,0,uint32_t(label>>8),uint32_t(label>>40),0x19,0x9000,
 };
 {
  std::array<uint32_t,Pm4Execution::GuestComputeContinuation::DwordCount> pair;
  pair.fill(0x80000000u);
  const std::array<uint32_t,5> dispatch{0xc0031500,1,1,1,0x41};
  const std::array<uint32_t,6> events{0xc0004600,0x407,0xc0004600,0x2e,0xc0004600,0x2c};
  const std::array<uint32_t,8> cache{0xc0065800,0,0xfffffffe,0xff,1,0,0x19,0x380};
  std::array<uint32_t,16> sgpr{};
  sgpr[0]=0xc00e7600;sgpr[1]=Pm4::COMPUTE_USER_DATA_0;sgpr[15]=0xdeadbeef;
  const auto place=[&](size_t offset,std::span<const uint32_t> words) { std::ranges::copy(words,pair.begin()+offset); };
  const auto sync=std::span(sync_packets);
  place(0,dispatch);place(5,sync.subspan(0,8));place(17,sync.subspan(8,9));place(29,events);
  place(45,sync.subspan(17,5));place(50,sync.subspan(22,8));place(62,sync.subspan(30,7));
  place(72,sync.subspan(37));place(80,cache);place(88,sgpr);place(104,dispatch);
  Check(VM::TryWriteBacking(root_page,pair.data(),sizeof(pair)),"publish the two-dispatch PM4 prefix");
  auto root=VM::RetainDirectPm4Root(root_page,uint32_t(pair.size()));
  Check(bool(root),"retain the two-dispatch PM4 prefix");
  Pm4Execution execution(std::move(root));
  const auto snapshot=[&](uint32_t offset) {
   std::optional<Pm4Execution::GuestComputeContinuation> result;
   gpu.SendCommandSync([&] { result=execution.ComputeContinuationForTest(offset); });
   return result;
  };
  const auto next=snapshot(0);
  Check(next && next->label64==label && next->label32==label32 && next->writeback_address==label &&
        next->user_data.back()==0xdeadbeef && next->groups==std::array<uint32_t,3>{1,1,1} && next->mode==0x41,
        "bounded lookahead decodes the exact second dispatch and local label writeback");
  HW::ComputeShaderInfo producer{};
  producer.cs_regs.data_addr=0x500793000;
  producer.cs_regs.wave_size=32;
  producer.cs_user_sgpr.value[0]=1;
  producer.cs_user_sgpr.value[14]=2;
  const auto consumer=next->ConsumerRegisters(producer);
  Check(consumer.cs_regs.data_addr==producer.cs_regs.data_addr && consumer.cs_regs.wave_size==Pm4::ComputeWaveSize(next->mode) &&
        consumer.cs_user_sgpr.value[0]==0 && consumer.cs_user_sgpr.value[13]==0xdeadbeef && consumer.cs_user_sgpr.value[14]==2,
        "lookahead changes only the consumer user registers and wave mode");
  const auto producer_release=std::span(pair).subspan(5,8);
  auto changed_release=std::array<uint32_t,8>{};
  std::ranges::copy(producer_release,changed_release.begin());
  ++changed_release[5];
  Check(next->MatchesPacket(5,producer_release) && !next->MatchesPacket(5,changed_release) &&
        !next->MatchesPacket(5,producer_release.first(7)) &&
        next->MatchesPacket(Pm4Execution::GuestComputeContinuation::ConsumerOffset,dispatch) &&
        !next->MatchesPacket(Pm4Execution::GuestComputeContinuation::DwordCount,dispatch),
        "the retained continuation can revalidate complete packets including release values");
  for (const auto [index,mutant]:std::array<std::pair<uint32_t,uint32_t>,4>{{{10,0},{41,0xc0032200},{79,0x8000},{104,0xc0031501}}}) {
   Check(VM::TryWriteBacking(root_page+index*4,&mutant,4) && !snapshot(0),
         "lookahead rejects an unsatisfied wait, an unknown gap, a global writeback or predication");
   Check(VM::TryWriteBacking(root_page+index*4,&pair[index],4),"restore the two-dispatch PM4 word");
  }
  Check(!snapshot(1),"lookahead cannot read beyond the retained root");
  pair.fill(0);
  place(0,dispatch);
  const std::array<uint32_t,20> gl2{0xc0001030,0,0xc0064900,0x0630e528,0x40010000,uint32_t(label),uint32_t(label>>32),label_value,0,0,
                                 0xc0004600,0x407,0xc0065800,0,0,0,0,0,0x19,0x8000};
  place(5,gl2);
  pair[25]=0xc008102cu;
  constexpr std::string_view marker="ComputeContextInternal::Dispatch()";
  static_assert((marker.size()+4)/4==9);
  std::memcpy(pair.data()+26,marker.data(),marker.size());
  const std::array<uint32_t,22> shader{
   0xc0027600,Pm4::COMPUTE_PGM_LO,0x05007c69,0,
   0xc0017600,Pm4::COMPUTE_PACE_ID,0x280003b0,
   0xc0017600,Pm4::COMPUTE_PACE_ID,0x79c0dff1,
   0xc0027600,Pm4::COMPUTE_PGM_RSRC1,0x402c00c7,0x0002099c,
   0xc0017600,Pm4::COMPUTE_PGM_RSRC3,0,
   0xc0037600,Pm4::COMPUTE_NUM_THREAD_X,8,8,1};
  place(35,shader); place(57,sgpr); place(73,dispatch);
  Check(VM::TryWriteBacking(root_page,pair.data(),sizeof(pair)),"publish a continuation with a global writeback and a different shader");
  const auto global=snapshot(0);
  Check(global && global->GlobalWriteback() && global->label64==label && global->MatchesPacket(73,dispatch),
        "decode exact global writeback, label, and consumer position");
  producer.cs_regs.shared_vgprs=7;
  const auto next_shader=global->ConsumerRegisters(producer);
  Check(next_shader.cs_regs.data_addr==0x5007c6900 && next_shader.cs_regs.num_thread_x==8 &&
        next_shader.cs_regs.num_thread_y==8 && next_shader.cs_regs.num_thread_z==1 &&
        next_shader.cs_regs.shared_vgprs==0 && next_shader.cs_user_sgpr.value[13]==0xdeadbeef,
        "project the second shader address, dimensions, shared VGPR count and user registers");
  const uint32_t interrupt=0x42010000u;
  Check(VM::TryWriteBacking(root_page+9*4,&interrupt,4) && !snapshot(0),"global pair rejects a release that raises an interrupt");

  pair.fill(0);
  place(0,dispatch);
  place(5,std::span(gl2).first<10>());
  constexpr std::array second_release{0xc0064900u,0x0630e62fu,0x00010000u,0u,0u,0u,0u,0u};
  place(15,second_release);
  place(23,std::span(gl2).last<10>());
  pair[33]=0xc0001030u;
  pair[35]=0xc002102cu;
  std::memcpy(pair.data()+36,"FroxelCopy",sizeof("FroxelCopy"));
  pair[39]=0xc008102cu;
  std::memcpy(pair.data()+40,marker.data(),marker.size());
  place(49,shader); place(71,sgpr); place(87,dispatch);
  Check(VM::TryWriteBacking(root_page,pair.data(),sizeof(pair)),"write the continuation with a second RELEASE");
  const auto with_release=snapshot(0);
  Check(with_release && with_release->GlobalWriteback() && with_release->GlobalSecondRelease() &&
        !with_release->CanDeferGlobalLabel() && with_release->label64==label &&
        with_release->MatchesPacket(15,second_release) && with_release->MatchesPacket(87,dispatch) &&
        with_release->ConsumerRegisters(producer).cs_regs==next_shader.cs_regs &&
        with_release->user_data==global->user_data,
        "second RELEASE keeps the original label visible before reuse of the Vulkan image");
  constexpr uint32_t second_irq=0x01010000;
  Check(VM::TryWriteBacking(root_page+17*4,&second_irq,4) && !snapshot(0),
        "second RELEASE must retain its destination-free and interrupt-free form");
  std::puts("GUEST_COMPUTE_GLOBAL_CONTINUATION_PASS");
  std::puts("GUEST_COMPUTE_CONTINUATION_PASS");
 }
 {
  Pm4Execution::IndirectComputeGroup plan{};
  constexpr uint64_t args_offset=256;
  const uint64_t args=label+args_offset;
  std::array<uint32_t,68> words{};
  for(const auto offset:{0u,32u}) {
   words[offset]=0xc0011600;words[offset+2]=0x41;
   words[offset+3]=0xc0036300;words[offset+4]=uint32_t(label);words[offset+5]=uint32_t(label>>32);
   words[offset+6]=0x80000000;words[offset+7]=10;
   words[offset+8]=0xc0107600;words[offset+9]=Pm4::COMPUTE_USER_DATA_0;
   words[offset+26]=0xc0021102;words[offset+27]=1;words[offset+28]=uint32_t(args);words[offset+29]=uint32_t(args>>32);
   words[offset+30]=0xc0004200;
  }
  words[64]=0xc0011600;words[66]=0x41;words[67]=0xc0064900;
  Check(VM::TryWriteBacking(root_page,words.data(),sizeof(words)),"publish the three indirect dispatch packets");
  Pm4Execution execution(VM::RetainDirectPm4Root(root_page,uint32_t(words.size())));
  Check(execution.HasGuestRoot(),"retain the indirect group root");
  gpu.SendCommandSync([&] {
   Check(execution.SnapshotIndirectComputeGroup(0,plan) && plan.tail[0].table==label &&
         plan.tail[1].args==args && plan.MatchesPacket(64,std::span(words).subspan(64,3)),
         "admit the +32 indirect dispatch group with its exact table and base");
   execution.RetainIndirectComputeRegisterPacket(plan);
   Check(plan.register_packet.has_value(),"pin the first register packet before its producer");
   execution.m_indirect_compute_group=std::move(plan);
   std::vector<uint32_t> packet;
   Check(execution.ReadRetainedIndirectComputeRegisterPacket(3,packet) &&
         std::ranges::equal(packet,std::span(words).subspan(3,5)) &&
         !execution.ReadRetainedIndirectComputeRegisterPacket(3,packet),
         "read the exact live register packet once with the retained lease");
   execution.RetainIndirectComputeRegisterPacket(*execution.m_indirect_compute_group);
   const uint32_t changed_table=words[4]+4;
   Check(execution.m_indirect_compute_group->register_packet.has_value() &&
         VM::TryWriteBacking(root_page+4*4,&changed_table,4) &&
         !execution.ReadRetainedIndirectComputeRegisterPacket(3,packet) &&
         execution.SnapshotGuestPacket(3,packet)==VM::DirectCpuStatus::Ready && packet[1]==changed_table,
         "changed register packet returns to the current ordinary packet");
   Check(VM::TryWriteBacking(root_page+4*4,&words[4],4),"restore the register packet");
   execution.m_indirect_compute_group.reset();
   constexpr uint32_t changed=0xc0065800;
   Check(VM::TryWriteBacking(root_page+62*4,&changed,4) && !execution.SnapshotIndirectComputeGroup(0,plan) &&
         !execution.SnapshotIndirectComputeGroup(1,plan),"refuse an intervening acquire or a truncated group");
  });
  Code load_second;
  load_second.Mov(0,copy_page);
  load_second.B({0x48,0x8b,0x00,0xc3});
  const auto second_entry=load_second.Load("fixture-retained-image-pair-load");
  Check(VM::TryWriteBacking(page,stale.data(),sizeof(stale)) && VM::TryWriteBacking(copy_page,stale.data(),sizeof(stale)),
        "initialize both unpublished output backings");
  gpu.SendCommandSync([&] {
   auto& executor=renderer->GetRenderExecutor();
   auto owner=std::make_shared<VM::DirectGpuResourceBatch>();
   const std::array requests{VM::DirectGpuResourceRequest{page,bytes,VM::DirectGpuResourceAccess::ReadWrite},
      VM::DirectGpuResourceRequest{copy_page,bytes,VM::DirectGpuResourceAccess::ReadWrite},
      VM::DirectGpuResourceRequest{label,bytes,VM::DirectGpuResourceAccess::Read}};
   Check(VM::AcquireDirectGpuResourceBatch(requests,*owner)==VM::DirectCpuStatus::Ready &&
         renderer->BeginGuestComputeResources(owner)==VM::DirectCpuStatus::Ready,"protect both output pages");
   RenderExecutor::GuestIndirectComputeResources group;
   group.owner=owner;
   group.writes={{page,bytes,true},{copy_page,bytes,true}};
   group.images={GuestRange{page,bytes},GuestRange{copy_page,bytes}};
   PreparedBindings bindings;
   for(const auto& range:group.images) {
    auto output=desc;
    output.info.data=range;output.type=TextureCache::BindingType::Storage;
    output.view_info.usage=vk::ImageUsageFlagBits::eStorage;
    const auto id=textures.FindImage(output,true);
    Check(bool(id),"bind each Vulkan output");
    bindings.images.push_back({id,textures.FindTexture(id,output),output});
   }
   Check(executor.GuestIndirectComputeImagesCurrent(group,bindings),"admit both initial Vulkan IDs");
   constexpr vk::ImageSubresourceRange whole{vk::ImageAspectFlagBits::eColor,0,1,0,1};
   {
    std::scoped_lock lock(textures.m_lock);
    for(const auto& binding:bindings.images)
     textures.ClearImage(scheduler.Current(),binding.image_id,desc.info.pixel_format,whole,vk::ClearValue{vk::ClearColorValue{texel}});
   }
   group.dispatched=1;
   Check(executor.GuestIndirectComputeImagesCurrent(group,bindings),"keep both Vulkan IDs for the next operation");
   group.dispatched=2;
   Check(executor.GuestIndirectComputeImagesCurrent(group,bindings) &&
         WatchStoreHostRights(page)==VM_PROT_NONE && WatchStoreHostRights(copy_page)==VM_PROT_NONE &&
         VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale &&
         VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==stale,
         "keep both backings unpublished between GPU writes");
   const std::array invalid{group.images.front(),GuestRange{label,bytes}};
   Check(!renderer->RetainGuestComputeImages(invalid) && !renderer->HasRetainedGuestImages(),
         "refuse the whole transfer when the second image has no writer");
   Check(renderer->RetainGuestComputeImages(group.images),"retain both outputs before removing the scope watches");
   renderer->EndGuestComputeResources();
   group.owner.reset();
   owner.reset();
   Check(!renderer->GuestComputeOwner() && renderer->RetainedGuestImageId(group.images[0])==group.ids[0] &&
         renderer->RetainedGuestImageId(group.images[1])==group.ids[1],"keep both Vulkan IDs after releasing the scope");
   const std::array writers{renderer->RetainGuestImageWriter(page),renderer->RetainGuestImageWriter(copy_page)};
   const std::span<const uint8_t> pixel(reinterpret_cast<const uint8_t*>(expected.data()),sizeof(expected));
   Check(writers[0] && writers[1] && !VM::PublishRetiredDirectGpuBacking(*writers[0],copy_page,pixel) &&
         VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==stale,
         "an image publication cannot use the writer of a different image");
   auto consumer=std::make_shared<VM::DirectGpuResourceBatch>();
   Check(VM::AcquireDirectGpuResourceBatch(std::span(requests).first(1),*consumer,{},nullptr,writers)==VM::DirectCpuStatus::CoherenceUnavailable &&
         consumer->Leases().empty(),"refuse a consumer that omits the second writer");
   Check(VM::AcquireDirectGpuResourceBatch(requests,*consumer,{},nullptr,writers)==VM::DirectCpuStatus::Ready &&
         consumer->RetainWriter(page,bytes,true)==writers[0] && consumer->RetainWriter(copy_page,bytes,true)==writers[1] &&
         renderer->BeginGuestComputeResources(consumer)==VM::DirectCpuStatus::Ready,
         "attach both writers to the next scope without granting new access rights");
   for(const auto& binding:bindings.images) {
    auto output=binding.desc;
    Check(textures.FindImage(output,true)==binding.image_id && textures.FindTexture(binding.image_id,output),
          "bind the same Vulkan images in the consumer scope");
   }
   Check(WatchStoreHostRights(page)==VM_PROT_NONE && WatchStoreHostRights(copy_page)==VM_PROT_NONE,
         "reattachment preserves both watches");
   {
    std::scoped_lock lock(textures.m_lock);
    textures.ClearImage(scheduler.Current(),bindings.images.front().image_id,desc.info.pixel_format,whole,vk::ClearValue{vk::ClearColorValue{store_texel}});
   }
   renderer->EndGuestComputeResources();
  });
  {
   VM::DirectCpuLease input;
   Check(VM::AcquireDirectCpu(label,VM::DirectCpuAccess::Read64,input)==VM::DirectCpuStatus::Ready &&
         renderer->RetainGuestImageWriter(page) && renderer->RetainGuestImageWriter(copy_page),
         "release the input lease while both image writers remain live");
  }
  uint64_t forbidden_backing=0;
  Check(!renderer->CopyGuestComputeBacking(page,&forbidden_backing,sizeof(forbidden_backing)) &&
        !renderer->CopyGuestComputeBacking(copy_page,&forbidden_backing,sizeof(forbidden_backing)) &&
        WatchStoreHostRights(page)==VM_PROT_NONE && WatchStoreHostRights(copy_page)==VM_PROT_NONE &&
        VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale &&
        VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==stale,
        "keep both backings stale under continuous protection after the scope ends");
  const auto replay_before=WatchLoadBridgeForTest(nullptr);
  auto fault_writer=renderer->RetainGuestImageWriter(copy_page);
  Check(bool(fault_writer),"pin the second writer across GPU publication");
  const auto second_value=Returned(second_entry,{});
  Check(WatchLoadBridgeForTest(nullptr)==replay_before+1 && second_value==expected[0] &&
        renderer->HasPartialRetainedGuestImages() && renderer->RetainedGuestImageRange().Empty() &&
        WatchStoreHostRights(page)==VM_PROT_NONE && WatchStoreHostRights(copy_page)!=VM_PROT_NONE &&
        renderer->RetainGuestImageWriter(page) && !renderer->RetainGuestImageWriter(copy_page) &&
        VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale &&
        VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==expected,
        "a real FEX read publishes only the second image and replays once");
  auto first_writer=renderer->RetainGuestImageWriter(page);
  Check(bool(first_writer),"pin the first writer across its own publication");
  const auto first_value=Returned(entry,{});
  Check(WatchLoadBridgeForTest(nullptr)==replay_before+2 && first_value==store_expected[0] &&
        !renderer->HasRetainedGuestImages() && WatchStoreHostRights(page)!=VM_PROT_NONE &&
        VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==store_expected,
        "publish the first image's latest GPU write on its own fault");
  gpu.SendCommandSync([&] {
   {
    RenderContextLock lock(renderer->GetMutex());
    for(const auto& writer:{first_writer,fault_writer})
     Check(std::ranges::any_of(renderer->m_published_guest_image_writers,[&](const auto& pin) { return pin.lock()==writer; }),
           "both published writers remain pinned during fault revalidation");
   }
   const auto preparation=std::make_shared<VM::GpuCodePreparation>();
   VM::GpuCodeRefusal refusal{};
   const VM::GpuCodeRefusalScope scope(refusal);
   Check(renderer->TryGpuCodeAdmission(preparation)==VM::DirectCpuStatus::RetryAuthority &&
         refusal.site && std::string_view(refusal.site)=="renderer.published_writer" &&
         preparation->phase==VM::GpuCodePreparation::Phase::Selecting && !scheduler.GpuCodePreparing(),
         "code capture yields before scheduler admission while a fault still holds a published writer");
   VM::DirectCpuSrtReadSet reads;
   VM::GpuCodeRefusal srt_refusal{};
   const VM::GpuCodeRefusalScope srt_scope(srt_refusal);
   const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(500);
   Check(reads.BeginGpuRead(deadline,true)==VM::DirectCpuStatus::RetryAuthority &&
         std::chrono::steady_clock::now()<deadline && srt_refusal.site &&
         std::string_view(srt_refusal.site)=="renderer.published_writer",
         "GPU SRT admission yields to the packet boundary that can serve the fault");
  });
  first_writer.reset();
  gpu.SendCommandSync([&] {
   RenderContextLock lock(renderer->GetMutex());
   Check(renderer->PublishedGuestImageWritersPinned(),"publishing the first image preserves the second writer pin");
  });
  fault_writer.reset();
  gpu.SendCommandSync([&] {
   RenderContextLock lock(renderer->GetMutex());
   Check(!renderer->PublishedGuestImageWritersPinned(),"the published writer gate clears as soon as the last fault releases it");
  });
  Check(VM::TryWriteBacking(page,stale.data(),sizeof(stale)),"restore the initial backing for the following PM4 fixture");
  std::puts("FEX_RETAINED_GPU_IMAGE_PAIR_PASS");
  std::puts("GUEST_INDIRECT_COMPUTE_GROUP_PASS");
 }
 std::memcpy(Common::GuestMemory::Pointer<void>(copy_page,sizeof(stale)),stale.data(),sizeof(stale));
 std::memcpy(Common::GuestMemory::Pointer<void>(root_page,sizeof(sync_packets)),sync_packets.data(),sizeof(sync_packets));
 auto sync_root=VM::RetainDirectPm4Root(root_page,uint32_t(sync_packets.size()));
 Check(bool(sync_root),"retain the PM4 root for the two labels and ranged writeback");
 ImageId live_writer{};
 gpu.SendCommandSync([&] {
  const std::array requests{
   VM::DirectGpuResourceRequest{page,bytes,VM::DirectGpuResourceAccess::ReadWrite},
   VM::DirectGpuResourceRequest{copy_page,bytes,VM::DirectGpuResourceAccess::ReadWrite},
  };
  auto owner=std::make_shared<VM::DirectGpuResourceBatch>();
  Check(VM::AcquireDirectGpuResourceBatch(requests,*owner)==VM::DirectCpuStatus::Ready &&
        renderer->BeginGuestComputeResources(owner)==VM::DirectCpuStatus::Ready,"acquire a common producer and consumer image scope");
  const std::array writeback{VM::DirectGpuResourceRequest{label,256,VM::DirectGpuResourceAccess::Read}};
  const std::array overlap{VM::DirectGpuResourceRequest{page,256,VM::DirectGpuResourceAccess::Read}};
  VM::DirectGpuResourceBatch range;
  Check(VM::AcquireDirectGpuResourceBatch(overlap,range)==VM::DirectCpuStatus::CoherenceUnavailable &&
        VM::AcquireDirectGpuResourceBatch(writeback,range)==VM::DirectCpuStatus::Ready,
        "qualify the disjoint writeback footprint and refuse the image's physical backing");
  auto output=desc;
  output.type=TextureCache::BindingType::Storage;
  live_writer=textures.FindImage(output,true);
  Check(bool(live_writer),"create the leased Vulkan image");
  {
   std::scoped_lock lock(textures.m_lock);
   textures.ClearImage(scheduler.Current(),live_writer,desc.info.pixel_format,{vk::ImageAspectFlagBits::eColor,0,1,0,1},vk::ClearValue{vk::ClearColorValue{texel}});
  }
 });
 gpu.SubmitGuestRootGraphics(std::move(sync_root));
 Check(gpu.WaitForIdle(2000),"consume the label packets between the producer and consumer");
 if constexpr(Common::GuestMemory::FexBuild) { // as graphicsRun.cpp
  gpu.SendCommandSync([&] {
   const auto tick=scheduler.CurrentTick();
   scheduler.WaitRetired(tick-1);
   scheduler.PopPendingOperations();
   std::shared_ptr<const VM::DirectPm4ReadLease> root;
   Check(VM::FindRetainedDirectPm4Root(root_page,root)==VM::DirectCpuStatus::Ready && !root &&
         scheduler.CurrentTick()==tick,"the consumed PM4 root retires without submitting the next tick");
  });
  std::puts("GUEST_PM4_ROOT_SUBMIT_RETIRE_PASS");
 }
 uint64_t published_label=0; uint32_t published_label32=0;
 Check(VM::TryReadBacking(label,&published_label,sizeof(published_label)) && published_label==label_value &&
       VM::TryReadBacking(label32,&published_label32,sizeof(published_label32)) && published_label32==1,
       "both Direct labels are visible after the PM4 waits and ranged writeback");
 Check(WatchStoreHostRights(page)==VM_PROT_NONE && VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale,
       "the writer's live scope protects the stale image");
 constexpr bool check_resident=Common::GuestMemory::FexBuild; // as graphicsRun.cpp
 gpu.SendCommandSync([&] {
  const auto owner=renderer->GuestComputeOwner();
  Check(owner && owner->ContainsBacking(page,bytes) && owner->ContainsBacking(copy_page,bytes,true),
        "the GPU consumer uses the same still-protected scope");
  auto output=desc;
  output.info.data.address=copy_page;
  output.type=TextureCache::BindingType::Storage;
  const auto destination=textures.FindImage(output,true);
  Check(destination && destination!=live_writer,"bind a separate Vulkan consumer image");
  {
   std::scoped_lock lock(textures.m_lock);
   textures.CopyImage(destination,live_writer);
  }
  textures.DownloadGuestCompute(copy_page,bytes,copy_page,*owner);
  if(check_resident) {
   auto& executor=renderer->GetRenderExecutor();
   RenderExecutor::GuestComputePairResources pair;
   pair.owner=owner;
   pair.image={page,bytes,true};
   pair.consumer_image=desc.info;
   pair.producer_image=live_writer;
   Check(!executor.m_resident_compute_pair && executor.ResidentGuestComputeImageCurrent(pair,/*retain_handle=*/true),
         "install a pending GPU-written image for the resident host-command fallback");
   const auto handle=pair.producer_handle;
   pair.producer_handle=textures.GetImage(destination).backing.image;
   Check(pair.producer_handle!=handle && !executor.ResidentGuestComputeImageCurrent(pair),
         "a different Vulkan image cannot qualify through the producer's cache slot");
   pair.producer_handle=handle;
   executor.m_resident_compute_pair=std::move(pair);
  }
 });
 Check(VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==expected &&
       WatchStoreHostRights(page)==VM_PROT_NONE && VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale,
       "Vulkan consumer copied the new texel while the producer backing was still stale and protected");
 std::puts("GUEST_COMPUTE_UNPUBLISHED_GPU_READ_PASS labels=2 range_writeback=1 gpu_copy=1 producer_backing_stale=1");
 watch_store_probe={nullptr,page,page,0,false,true,[](uint64_t address) {
  auto* resources=VM::GpuResourcesForTest();
  Check(resources!=nullptr,"leased image fault has a renderer");
  resources->GetGpu().SendCommandSync([&] {
   const auto writer=resources->GuestComputeOwner();
   if constexpr(Common::GuestMemory::FexBuild) { // as graphicsRun.cpp
    Check(!writer && !resources->GetRenderExecutor().m_resident_compute_pair &&
          WatchStoreHostRights(address)==(VM_PROT_READ|VM_PROT_WRITE),
          "the queued host command runs after resident publication and scope release");
    return;
   }
   Check(writer && writer->ContainsBacking(address,TRACKER_PAGE_SIZE,true) && WatchStoreHostRights(address)==VM_PROT_NONE,
         "the fault reaches the publisher before host read access is restored");
   resources->GetTextureCache().DownloadGuestCompute(address,TRACKER_PAGE_SIZE,address,*writer);
   resources->EndGuestComputeResources();
  });
  Check(!resources->GuestComputeOwner() && VM::KernelMunmap(address,TRACKER_PAGE_SIZE)==Libs::LibKernel::KERNEL_ERROR_EBUSY,
        "the fault retains the writer's mapping after the scope ends");
  return true;
 }};
 const auto borrowed_replays=WatchLoadBridgeForTest(WatchStoreService,page);
 const auto borrowed=Returned(entry,{});
 const auto borrowed_replayed=WatchLoadBridgeForTest(nullptr)-borrowed_replays;
 Check(borrowed==expected[0] && watch_store_probe.services==1 && borrowed_replayed==1 && watch_store_probe.off_altstack &&
       VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==expected,"borrowed lease feeds the replayed FEX load");
 if(check_resident) {
  std::puts("GUEST_COMPUTE_RESIDENT_HOST_COMMAND_PASS unpublished_gpu_copy=1 publication_before_command=1 fex_replay=1");
  constexpr std::array<float,4> next_texel{5.0f,6.0f,7.0f,8.0f};
  constexpr auto next_expected=std::bit_cast<std::array<uint64_t,2>>(next_texel);
  constexpr bool test_deferred=Common::GuestMemory::FexBuild; // as renderCompute.cpp
  enum class Release { Local, Immediate, ImmediateBeforeConsumer, Deferred, DeferredBeforeConsumer };
  for(const auto release:{Release::Local,Release::Immediate,Release::ImmediateBeforeConsumer,Release::Deferred,Release::DeferredBeforeConsumer}) {
  const bool global=release!=Release::Local;
  const bool deferred=release==Release::Deferred || release==Release::DeferredBeforeConsumer;
  const bool consumed=release!=Release::ImmediateBeforeConsumer && release!=Release::DeferredBeforeConsumer;
  if(deferred && !test_deferred) continue;
  Check(VM::TryWriteBacking(page,stale.data(),sizeof(stale)) && VM::TryWriteBacking(copy_page,stale.data(),sizeof(stale)) &&
        VM::TryWriteBacking(label,&label_value,sizeof(label_value)),
        "seed both publication backings and the original release label");
  constexpr uint64_t label_neighbor=0xabcdabcdef123456ull;
  Check(VM::TryWriteBacking(label+16,&label_neighbor,sizeof(label_neighbor)),"seed the GPU read footprint beside the PM4 label");
  gpu.SendCommandSync([&] {
   const std::array logical{
    VM::DirectGpuResourceRequest{page,bytes,VM::DirectGpuResourceAccess::ReadWrite},
    VM::DirectGpuResourceRequest{copy_page,bytes,VM::DirectGpuResourceAccess::ReadWrite},
    VM::DirectGpuResourceRequest{label+16,sizeof(label_neighbor),VM::DirectGpuResourceAccess::Read},
   };
   auto requests=logical;
   requests.back()={label,bytes,VM::DirectGpuResourceAccess::Read};
   auto owner=std::make_shared<VM::DirectGpuResourceBatch>();
   Check(VM::AcquireDirectGpuResourceBatch(requests,*owner)==VM::DirectCpuStatus::Ready,"reserve the full cache footprint including the label");
   owner->SetLogicalRequests({logical.begin(),logical.end()});
   VM::DirectCpuLease read_label,write_label,refused;
   Check(VM::AcquireDirectCpu(label,VM::DirectCpuAccess::Write64,refused)==VM::DirectCpuStatus::CoherenceUnavailable &&
         owner->AcquireDisjointPm4Label64(label+16,VM::DirectCpuAccess::Write64,refused)==VM::DirectCpuStatus::CoherenceUnavailable &&
         owner->AcquireDisjointPm4Label64(page+8,VM::DirectCpuAccess::Read64,refused)==VM::DirectCpuStatus::CoherenceUnavailable &&
         owner->AcquireDisjointPm4Label64(label,VM::DirectCpuAccess::Write64,write_label)==VM::DirectCpuStatus::Ready &&
         owner->AcquireDisjointPm4Label64(label,VM::DirectCpuAccess::Read64,read_label)==VM::DirectCpuStatus::Ready &&
         renderer->BeginGuestComputeResources(owner)==VM::DirectCpuStatus::Ready,"lease both pending image publications");
   Check(VM::PrepareDirectCpu(write_label)==VM::DirectCpuStatus::Ready && VM::PrepareDirectCpu(read_label)==VM::DirectCpuStatus::Ready,
         "prepare the exact label read and write under page protection");
   auto output=desc;
   output.type=TextureCache::BindingType::Storage;
   const auto source=textures.FindImage(output,true);
   output.info.data.address=copy_page;
   const auto destination=textures.FindImage(output,true);
   Check(source && destination && source!=destination,"resolve two distinct output images");
   {
    std::scoped_lock lock(textures.m_lock);
    constexpr vk::ImageSubresourceRange whole{vk::ImageAspectFlagBits::eColor,0,1,0,1};
    textures.ClearImage(scheduler.Current(),source,desc.info.pixel_format,whole,vk::ClearValue{vk::ClearColorValue{texel}});
    if(!global) textures.ClearImage(scheduler.Current(),destination,desc.info.pixel_format,whole,vk::ClearValue{vk::ClearColorValue{next_texel}});
   }
   auto& executor=renderer->GetRenderExecutor();
   RenderExecutor::GuestComputePairResources pair;
   pair.owner=owner;
   pair.image={page,bytes,true};
   pair.consumer_write=RenderExecutor::GuestComputeWrite{copy_page,bytes,true};
   pair.consumer_image=desc.info;
   pair.producer_image=source;
   pair.publish_before_label=global;
   pair.label64_write=std::move(write_label);
   Check(executor.ResidentGuestComputeImageCurrent(pair,true),"keep the producer bound while recording the consumer write");
   executor.m_resident_compute_pair=std::move(pair);
   if(release==Release::Immediate || release==Release::ImmediateBeforeConsumer) {
    ComputeCpuSnapshot producer;
    producer.projected_reads={{label+20,{uint32_t(label_neighbor>>32)}},{label+16,{uint32_t(label_neighbor)}},
                              {label+20,{uint32_t(label_neighbor>>32)}}};
    producer.CoalesceProjectedReads(bytes);
    Check(producer.projected_reads.size()==1 && producer.projected_reads.front().Bytes().size()==sizeof(label_neighbor) &&
          owner->ContainsReadOnlyBacking(label+16,sizeof(label_neighbor)) && producer.ProjectedReadsMatch(*owner),
          "the common scope proves the producer's captured read");
    constexpr uint64_t changed_neighbor=label_neighbor^1;
    Check(VM::TryWriteBacking(label+16,&changed_neighbor,sizeof(changed_neighbor)) && !producer.ProjectedReadsMatch(*owner),
          "the producer's captured read refuses changed backing");
    Check(VM::TryWriteBacking(label+16,&label_neighbor,sizeof(label_neighbor)),"restore the producer's captured bytes");
    executor.PublishResidentGuestComputeProducer();
    Check(VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==expected &&
          VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==stale &&
          WatchStoreHostRights(page)==VM_PROT_NONE && executor.ResidentGuestComputeImageCurrent(*executor.m_resident_compute_pair),
          "release exposes the first output and retains its Vulkan image");
   }
   if(deferred) {
    const auto tick_before_release=scheduler.CurrentTick();
    Check(executor.DeferResidentGuestComputeLabel(label_value+1) &&
          scheduler.CurrentTick()==tick_before_release && read_label.Load64()==label_value &&
          VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale &&
          WatchStoreHostRights(page)==VM_PROT_NONE,"retain the old label and backing until retirement");
   } else {
    const auto& lease=executor.m_resident_compute_pair->label64_write;
    Check(VM::WaitDirectCpuWriteCompletion(lease)==VM::DirectCpuStatus::Ready,"retire the Vulkan work before the label store");
    lease.Store64(label_value+1);
   }
   uint64_t neighbor=0;
   Check(WatchStoreHostRights(label)==VM_PROT_READ &&
         VM::TryReadBacking(label+16,&neighbor,sizeof(neighbor)) && neighbor==label_neighbor,
         "keep the neighboring GPU bytes and page protection");
   if(global && consumed) {
    std::scoped_lock lock(textures.m_lock);
    textures.CopyImage(destination,source);
    textures.CommitGpuWrite(textures.m_slot_images[destination]);
   }
   if(release==Release::ImmediateBeforeConsumer) {
    auto& published=*executor.m_resident_compute_pair;
    published.producer_handle=textures.GetImage(destination).backing.image;
    Check(!executor.ResidentGuestComputeImageCurrent(published),"reject a different image after publishing the first output");
   }
   executor.PublishResidentGuestComputePair(consumed);
   Check(read_label.Load64()==label_value+1,"publish the deferred label even when the consumer falls back");
  });
  Check(!renderer->GuestComputeOwner() &&
        VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==expected &&
        VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==(!consumed ? stale : global ? expected : next_expected),
        "retired resident pair publishes only the outputs that were recorded");
  }
  if(test_deferred) std::puts("GUEST_COMPUTE_BATCH_RELEASE_PASS");
  std::puts("GUEST_COMPUTE_GLOBAL_RELEASE_PASS");
  std::puts("GUEST_COMPUTE_RESIDENT_TWO_OUTPUTS_PASS");
  std::puts("GUEST_COMPUTE_RESIDENT_DISJOINT_LABEL64_PASS");
 }
 {
  constexpr uint64_t image_bytes=0x280000, second_bytes=0xc0000;
  constexpr uint64_t total=2*image_bytes+second_bytes+3*bytes;
  constexpr uint64_t alignment=0x40000;
  int64_t physical=0;
  void* view=nullptr;
  Check(VM::KernelAllocateDirectMemory(0,0x200000000,total,alignment,11,&physical)==0 &&
        VM::KernelMapDirectMemory(&view,total,0x33,0,physical,alignment)==0 && view,"map the aligned local DCC outputs and the other sampled input");
  const auto first=reinterpret_cast<uint64_t>(view);
  const auto second=first+image_bytes;
  const auto other=second+second_bytes;
  const auto keys=other+image_bytes;
  const std::array<uint8_t,8> stale_pixel{0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,0x5a,0x5a};
  const std::vector<uint8_t> uncompressed(3*bytes,0xff);
  Check(VM::TryWriteBacking(keys,uncompressed.data(),uncompressed.size()) &&
        VM::TryWriteBacking(first,stale_pixel.data(),stale_pixel.size()) &&
        VM::TryWriteBacking(second,stale_pixel.data(),stale_pixel.size()),"seed both postimage backings and all DCC planes");
  gpu.SendCommandSync([&] {
   using namespace ShaderRecompiler;
   using Status=VM::DirectCpuStatus;
   const auto shader_address=root_page+512;
   auto code=std::make_shared<ComputeCodeSnapshot>();
   code->guest_address=shader_address;
   code->guest_domain=Common::GuestMemory::base;
   code->code={0xbf810000};
   code->hash=XXH3_64bits(code->code.data(),sizeof(uint32_t));
   ShaderMappedData metadata{};
   ShaderUserData users{};
   metadata.type=Prospero::ShaderBinaryType::kCs;
   metadata.code_size_bytes=sizeof(uint32_t);
   metadata.user_data=&users;
   Check(VM::TryWriteBacking(shader_address,code->code.data(),sizeof(uint32_t)),"seed the shared compute code");
   ShaderMapUserData(shader_address,metadata);
   code->metadata=ShaderGetMappedMetadata(shader_address,&code->metadata_owner);
   const auto image=[](uint64_t address,uint64_t dcc,uint32_t extent,bool write) {
    IR::DescriptorValue value{};
    value.dword_count=8;
    value.dwords={uint32_t(address>>8),0xc2400000u|uint32_t(address>>40),extent,0x91b003acu,0u,
                  write ? 0x700000u : 0u,0x007b0000u|uint32_t((dcc>>8)&0xffu)<<24,uint32_t(dcc>>16)};
    return value;
   };
   const auto stage=[&](std::initializer_list<std::pair<IR::DescriptorValue,bool>> images) {
    ComputeCpuSnapshot cpu;
    cpu.code=code;
    cpu.plan.resource_tracking_complete=true;
    for(const auto& [value,write]:images) {
     auto& resource=cpu.plan.info.images.emplace_back();
     resource.resource_class=write ? IR::ImageResourceClass::Storage : IR::ImageResourceClass::Sampled;
     resource.read=!write;
     resource.written=write;
     auto& shape=cpu.specialization.images.emplace_back();
     shape.numeric_class=Prospero::TextureNumericClass::Float;
     shape.dimension=Decoder::ImageDimension::Dim2D;
     cpu.resources.images.push_back(value);
    }
    return cpu;
   };
   const auto producer=stage({{image(first,keys,0x86c0ef,true),true}});
   const auto consumer=stage({{image(first,keys,0x86c0ef,false),false},
                              {image(other,keys+2*bytes,0x86c0ef,false),false},
                              {image(second,keys+bytes,0x434077,true),true}});
   auto& executor=renderer->GetRenderExecutor();
   RenderExecutor::GuestComputePairResources pair;
   const auto overlapping=stage({{consumer.resources.images[0],false},
                                 {image(other,keys,0x86c0ef,false),false},
                                 {consumer.resources.images[2],true}});
   Check(executor.PrepareGuestComputePairResources(producer,overlapping,label,label32,label,pair)==Status::UnsupportedDomain && !pair.owner,
         "refuse an auxiliary DCC texture that shares keys with the producer");
   VM::GpuCodeRefusal refusal{};
   Status status;
   {
    VM::GpuCodeRefusalScope diagnostic(refusal);
    status=executor.PrepareGuestComputePairResources(producer,consumer,label,label32,label,pair);
   }
   if(status!=Status::Ready) std::fprintf(stderr,"DCC pair admission status=%u site=%s\n",unsigned(status),refusal.site ? refusal.site : "absent");
   Check(status==Status::Ready && pair.dcc_keys[0].address==keys && pair.dcc_keys[1].address==keys+bytes &&
         renderer->BeginGuestComputeResources(pair.owner)==Status::Ready,"admit both DCC writes and the unrelated sampled DCC input through the real planner");
   Check(executor.ResidentGuestComputeKeysCurrent(pair),"both protected key planes start uncompressed");
   const uint8_t compressed=0, expanded=0xff;
   Check(VM::TryWriteBacking(keys+bytes,&compressed,1) && !executor.ResidentGuestComputeKeysCurrent(pair) &&
         VM::TryWriteBacking(keys+bytes,&expanded,1) && executor.ResidentGuestComputeKeysCurrent(pair),"reject a changed consumer key before recording any write");
   auto output=executor.ResolveTexture(producer.SpecializedResourceInfo().images[0],producer.resources.images[0]);
   pair.producer_image=output.image_id;
   constexpr vk::ImageSubresourceRange whole{vk::ImageAspectFlagBits::eColor,0,1,0,1};
   const vk::ClearValue clear{vk::ClearColorValue{std::array<float,4>{}}};
   {
    std::scoped_lock lock(textures.m_lock);
    textures.ClearImage(scheduler.Current(),output.image_id,output.desc.info.pixel_format,whole,clear);
   }
   Check(executor.ResidentGuestComputeImageCurrent(pair,true),"retain the producer's real Vulkan image");
   const auto resources=consumer.SpecializedResourceInfo();
   const auto sampled=executor.ResolveTexture(resources.images[0],consumer.resources.images[0]);
   const auto ancillary=executor.ResolveTexture(resources.images[1],consumer.resources.images[1]);
   const auto destination=executor.ResolveTexture(resources.images[2],consumer.resources.images[2]);
   std::array<uint8_t,8> seen{};
   Check(sampled.image_id==pair.producer_image && ancillary.image_id && destination.image_id &&
         VM::TryReadBacking(first,seen.data(),seen.size()) && seen==stale_pixel,"consumer binds the producer image before the first backing is published");
   {
    std::scoped_lock lock(textures.m_lock);
    textures.ClearImage(scheduler.Current(),destination.image_id,destination.desc.info.pixel_format,whole,clear);
   }
   executor.m_resident_compute_pair=std::move(pair);
   executor.PublishResidentGuestComputePair(true);
   const std::array<uint8_t,8> zero{};
   std::vector<uint8_t> keys_after(uncompressed.size());
   Check(!renderer->GuestComputeOwner() && VM::TryReadBacking(first,seen.data(),seen.size()) && seen==zero &&
         VM::TryReadBacking(second,seen.data(),seen.size()) && seen==zero &&
         VM::TryReadBacking(keys,keys_after.data(),keys_after.size()) && keys_after==uncompressed,
         "publish both recorded images and preserve the three DCC key ranges");

   auto raw=producer.resources.images[0];
   raw.dwords[6]=raw.dwords[7]=0;
   const auto read=stage({{raw,false}});
   const auto read_info=read.SpecializedResourceInfo();
   const std::array requests{VM::DirectGpuResourceRequest{first,image_bytes,VM::DirectGpuResourceAccess::Read}};
   std::vector<uint8_t> input(image_bytes);
   Check(VM::TryWriteBacking(first,input.data(),input.size()),"seed the exact tiled sampled image");
   const auto sample=[&](uint8_t value) {
    auto owner=std::make_shared<VM::DirectGpuResourceBatch>();
    Check(VM::AcquireDirectGpuResourceBatch(requests,*owner)==Status::Ready &&
          renderer->BeginGuestComputeResources(owner)==Status::Ready,"admit a tiled texture in a new read scope");
    const auto binding=executor.ResolveTexture(read_info.images[0],raw);
    Check(binding.image_id && textures.FindTexture(binding.image_id,binding.desc),"load the sampled texture through the production cache");
    auto& image=textures.GetImage(binding.image_id);
    const auto handle=image.backing.image;
    const auto serial=image.serial;
    const auto pixel_bytes=image.info.bytes_per_block;
    Buffer result(renderer->GetGraphics(),scheduler,MemoryUsage::Download,0,vk::BufferUsageFlagBits::eTransferDst,pixel_bytes);
    vk::BufferImageCopy pixel{};
    pixel.imageSubresource=vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor,0,0,1};
    pixel.imageExtent=vk::Extent3D{1,1,1};
    image.Download(std::span(&pixel,1),result.Handle(),0,pixel_bytes);
    Check(owner->WaitGpuRetired()==Status::Ready,"retire the sampled upload and the Vulkan readback");
    result.Invalidate(0,pixel_bytes);
    Check(std::ranges::all_of(result.Mapped().first(pixel_bytes),[&](uint8_t byte) { return byte==value; }),
          "Vulkan samples the current backing bytes");
    renderer->EndGuestComputeResources();
    Check(!textures.IsRegionRegistered(first,image_bytes),"park the sampled image outside the guest index");
    return std::pair{serial,handle};
   };
   const auto initial=sample(0);
   Check(sample(0)==initial,"reuse the same Vulkan image after reopening an unchanged read scope");
   const uint8_t changed=1;
   Check(VM::TryWriteBacking(first+image_bytes-1,&changed,1) && sample(0)!=initial,
         "a changed byte at the end of the backing refuses the old Vulkan image");
   std::ranges::fill(input,uint8_t{0x3f});
   Check(VM::TryWriteBacking(first,input.data(),input.size()) && sample(0x3f)!=initial,
         "a changed pixel is uploaded into the next scope");
   std::puts("GUEST_SAMPLED_SNAPSHOT_CACHE_PASS");
  });
  Check(VM::KernelMunmap(first,total)==0 && VM::KernelReleaseDirectMemory(physical,total)==0,"release the DCC fixture mappings");
  std::puts("GUEST_COMPUTE_RANGED_DCC_PAIR_PASS");
 }
 Code load_after_label;
 load_after_label.Mov(0,label);
 load_after_label.Mov(2,uint64_t(label_value)+1);
 // Return zero unless the guest has seen the release, then read the protected image.
 load_after_label.B({0x48,0x39,0x10,0x75,0x0e});
 load_after_label.Mov(0,page);
 load_after_label.B({0x48,0x8b,0x00,0xc3,0x31,0xc0,0xc3});
 const auto after_label_entry=load_after_label.Load("fixture-retired-label-first-image-load");
 enum class RetainedConsumer { Load, Store, SharedReadback, SharedGpuOnly, SharedCpuRead, Overwrite, ParkedLoad };
 for(const auto test:{RetainedConsumer::Load,RetainedConsumer::Store,RetainedConsumer::SharedReadback,
                      RetainedConsumer::SharedGpuOnly,RetainedConsumer::SharedCpuRead,RetainedConsumer::Overwrite,RetainedConsumer::ParkedLoad}) {
  const bool write=test==RetainedConsumer::Store;
  const bool overwrite=test==RetainedConsumer::Overwrite;
  const bool park_for_packet=test==RetainedConsumer::ParkedLoad;
  const bool shared=test!=RetainedConsumer::Load && !write && !overwrite && !park_for_packet;
  const int permissions=write ? 0x32 : test==RetainedConsumer::SharedGpuOnly ? 0x30 :
                        test==RetainedConsumer::SharedCpuRead ? 0x31 : 0x33;
  if(test!=RetainedConsumer::Load) {
   auto* const view=reinterpret_cast<void*>(page);
   int logical_permissions=0;
   Check(VM::KernelMprotect(view,bytes,permissions)==0 &&
         VM::KernelQueryMemoryProtection(view,nullptr,nullptr,&logical_permissions)==0 && logical_permissions==permissions,
         "set the sampled writer's guest CPU rights");
  }
  Check(VM::TryWriteBacking(page,stale.data(),sizeof(stale)),"seed the backing before retaining a new postimage");
  const uint64_t initial_label=label_value;
  if(!write) Check(VM::TryWriteBacking(label,&initial_label,sizeof(initial_label)),"seed the second release label");
  uint64_t retired_tick=0;
  ImageId retained_image{};
  gpu.SendCommandSync([&] {
   const auto owner=begin_image_scope(VM::DirectGpuResourceAccess::ReadWrite,shared);
   auto output=desc;
   output.type=TextureCache::BindingType::Storage;
   const auto id=textures.FindImage(output,true);
   Check(bool(id),"resolve the retained Vulkan output");
   retained_image=id;
   {
    std::scoped_lock lock(textures.m_lock);
    textures.ClearImage(scheduler.Current(),id,desc.info.pixel_format,{vk::ImageAspectFlagBits::eColor,0,1,0,1},vk::ClearValue{vk::ClearColorValue{store_texel}});
   }
   Check(renderer->RetainGuestComputeImageForTest({page,bytes}),"transfer the written image to the persistent access watch");
   renderer->EndGuestComputeResources();
   retired_tick=scheduler.CurrentTick();
   Check(!renderer->GuestComputeOwner() && !scheduler.PriorityOperationsPending(retired_tick) &&
         textures.WriteBackTick(page,bytes)==0 && textures.GetImage(id).IsGpuModified(),
         "retire the compute scope without recording a readback or dropping its image");
  });
  Check(WatchStoreHostRights(page)==VM_PROT_NONE && renderer->RetainGuestImageWriter(page) &&
        VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale &&
        VM::KernelMunmap(page,bytes)==Libs::LibKernel::KERNEL_ERROR_EBUSY,
        "the retired scope leaves its writer and access watch live");
  GuestGpu::Submission parked;
  if(park_for_packet) {
   gpu.SendCommandSync([&] {
    Check(renderer->DeferRetainedGuestLabel(label,label_value+1) && renderer->SignalRetiredGuestLabel(),
          "publish the retired label before parking with the texture resident");
    const std::array<uint32_t,4> commands{0xc0027600u,Pm4::COMPUTE_PGM_RSRC1,0x402c00c7u,0x0002099cu};
    const std::array<uint32_t,5> marker{0xc003102cu,0x65746e69u,0x61656c72u,0x50206576u,0x0000344du};
    const auto make_root=[&](uint64_t at,std::span<const uint32_t> words,uint32_t queue) {
     Check(VM::TryWriteBacking(at,words.data(),words.size_bytes()),"write a disjoint PM4 root for the suspension");
     GuestGpu::Submission submission;
     submission.queue_id=queue;
     submission.root=VM::RetainDirectPm4Root(at,uint32_t(words.size()));
     Check(bool(submission.root),"pin the PM4 root for the suspension");
     submission.commands=submission.root->Commands();
     submission.execution.RetainGuestRoot(submission.root);
     return submission;
    };
    auto producer=make_root(root_page+0x800,commands,1);
    Pm4Execution::GuestComputeContinuation continuation{};
    continuation.consumer_offset=Pm4Execution::GuestComputeContinuation::GlobalWritebackConsumerOffset;
    std::ranges::copy(commands,continuation.words.begin());
    producer.execution.m_compute_continuation_probe.emplace();
    producer.execution.m_compute_continuation_probe->packets=continuation;
    std::binary_semaphore entered{0}, release{0};
    std::thread holder([&] {
     VM::FiberMemoryGuard guard;
     entered.release();
     release.acquire();
    });
    entered.acquire();
    const bool complete=gpu.Process(producer);
    release.release();
    holder.join();
    Check(!complete && producer.execution.m_waiting_for_memory_operation && gpu.m_parked_guest_compute_submit,
          "the compute root parks after a real G contention during packet copy");
    parked=std::move(producer);
    Check(parked.execution.m_compute_continuation_probe && parked.execution.m_compute_continuation_probe->next_offset==0,
          "moving the parked root preserves its unconsumed packet");
    auto foreign=make_root(root_page+0x900,marker,0);
    Check(gpu.Process(foreign) && gpu.m_parked_guest_compute_submit &&
          renderer->RetainedGuestImageId({page,bytes})==retained_image && WatchStoreHostRights(page)==VM_PROT_NONE &&
          VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale,
          "the marker root executes without publishing the texture or lifting its watch");
   });
  } else if(!write) {
   gpu.SendCommandSync([&] {
    uint64_t original=0;
    Check(renderer->DeferRetainedGuestLabel(label,label_value+1) &&
          VM::TryReadBacking(label,&original,sizeof(original)) && original==label_value,
          "defer the label for the retained producer");
    if(!shared) {
     const auto tick=scheduler.CurrentTick();
     Check(renderer->SignalRetiredGuestLabel() && scheduler.CurrentTick()==tick &&
           !scheduler.PriorityOperationsPending(tick) && textures.WriteBackTick(page,bytes)==0,
           "signal a retired producer without submitting a readback");
    }
    const std::array requests{VM::DirectGpuResourceRequest{copy_page,bytes,VM::DirectGpuResourceAccess::ReadWrite},
                              VM::DirectGpuResourceRequest{label,bytes,VM::DirectGpuResourceAccess::Read}};
    const auto planned=std::span(requests).first(shared ? 2 : 1);
    auto consumer=std::make_shared<VM::DirectGpuResourceBatch>();
    auto logical=requests;
    const auto* deferred_label=shared ? &renderer->m_retained_guest_label->lease : nullptr;
    if(shared) {
     logical[1]={label,sizeof(uint64_t),VM::DirectGpuResourceAccess::Read};
     Check(VM::AcquireDirectGpuResourceBatch(planned,*consumer,logical,deferred_label)==VM::DirectCpuStatus::CoherenceUnavailable,
           "the second scope refuses to read the deferred label bytes");
     logical[1].address=label+sizeof(uint64_t);
    }
    Check(VM::AcquireDirectGpuResourceBatch(planned,*consumer,logical,deferred_label)==VM::DirectCpuStatus::Ready &&
          renderer->BeginGuestComputeResources(consumer,false,{},{page,bytes})==VM::DirectCpuStatus::Ready,
          "begin a separate scope with a sampled borrow of the retained source");
    uint64_t stale_read=0;
    Check(!renderer->CopyGuestComputeBacking(page,&stale_read,sizeof(stale_read)),"the borrowed image grants no access to stale backing");
    const auto sampled=textures.FindImage(desc,true,nullptr,true);
    auto output=desc;
    output.type=TextureCache::BindingType::Storage;
    output.info.data.address=copy_page;
    const auto destination=textures.FindImage(output,true);
    Check(sampled==retained_image && destination && destination!=sampled,"resolve the retained image for the next GPU reader");
    {
     std::scoped_lock lock(textures.m_lock);
     textures.CopyImage(destination,sampled);
     textures.CommitGpuWrite(textures.m_slot_images[destination]);
    }
    if(shared) {
     const std::array writes{RenderExecutor::GuestComputeWrite{copy_page,bytes,true}};
     renderer->GetRenderExecutor().PublishGuestComputeResources(*consumer,writes,true,/*allow_mirror=*/false,nullptr,{page,bytes});
    } else {
     textures.DownloadGuestCompute(copy_page,bytes,copy_page,*consumer);
    }
    renderer->EndGuestComputeResources();
    retired_tick=scheduler.CurrentTick();
   });
   if(shared) {
    uint64_t released=0;
    Check(!renderer->RetainGuestImageWriter(page) && WatchStoreHostRights(page)==(permissions&3) &&
          VM::TryReadBacking(label,&released,sizeof(released)) && released==label_value+1 &&
          VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==store_expected &&
          VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==store_expected,
          "the fence publishes the retained source and its label and both scopes' results");
    continue;
   }
   Check(renderer->RetainGuestImageWriter(page) && WatchStoreHostRights(page)==VM_PROT_NONE &&
         textures.WriteBackTick(page,bytes)==0 && VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale &&
         VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==store_expected,
         "the second Vulkan scope sees the new texel while the retained backing stays stale");
   if(overwrite) {
    gpu.SendCommandSync([&] {
     uint64_t label_before=0,forbidden_backing=0;
     Check(!renderer->CopyGuestComputeBacking(page,&forbidden_backing,sizeof(forbidden_backing)) &&
           renderer->DeferRetainedGuestLabel(label,label_value+2) &&
           VM::TryReadBacking(label,&label_before,sizeof(label_before)) && label_before==label_value+1,
           "keep the first postimage protected across the second label");
     Check(renderer->SignalRetiredGuestLabel(),"signal the earlier writer before recording its replacement");
     const auto producer_tick=renderer->m_retained_guest_producer_tick;
     const std::array requests{VM::DirectGpuResourceRequest{copy_page,bytes,VM::DirectGpuResourceAccess::Read}};
     auto owner=std::make_shared<VM::DirectGpuResourceBatch>();
     Check(VM::AcquireDirectGpuResourceBatch(requests,*owner)==VM::DirectCpuStatus::Ready &&
           renderer->BeginGuestComputeResources(owner,false,{},{page,bytes},true)==VM::DirectCpuStatus::Ready,
           "begin a separate scope with write access to the existing Vulkan image");
     auto output=desc;
     output.type=TextureCache::BindingType::Storage;
     const auto id=textures.FindImage(output,true);
     Check(id==retained_image && textures.WriteBackTick(page,bytes)==0 &&
           VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale,
           "resolve the same storage image while its original postimage remains unpublished");
     {
      std::scoped_lock lock(textures.m_lock);
      textures.ClearImage(scheduler.Current(),id,desc.info.pixel_format,{vk::ImageAspectFlagBits::eColor,0,1,0,1},
                          vk::ClearValue{vk::ClearColorValue{texel}});
     }
     renderer->NoteRetainedGuestImageWrite();
     Check(renderer->m_retained_guest_producer_tick>producer_tick,"the deferred writer tracks the replacement submission");
     renderer->GetRenderExecutor().PublishGuestComputeResources(*owner,{},true,false);
     renderer->EndGuestComputeResources();
     owner.reset();
     Check(renderer->RetainGuestImageWriter(page) && textures.WriteBackTick(page,bytes)==0 &&
           WatchStoreHostRights(page)==VM_PROT_NONE && VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==stale,
           "retire the overwrite while keeping the backing protected and unpublished");
     constexpr std::array<uint8_t,4> neighbor_word{0x42,0xcb,0x39,0x71};
     Check(VM::TryWriteBacking(label+16,neighbor_word.data(),neighbor_word.size()) &&
           renderer->DeferRetainedGuestLabel(label,label_value+3),"defer the replacement label beside the next descriptor");
     const std::array label_reads{VM::DirectGpuResourceRequest{label,bytes,VM::DirectGpuResourceAccess::Read}};
     {
      VM::DirectGpuResourceBatch blocked;
      Check(VM::AcquireDirectGpuResourceBatch(label_reads,blocked)==VM::DirectCpuStatus::CoherenceUnavailable,
            "the deferred label excludes a descriptor lease on the same backing page");
     }
     Check(renderer->SignalRetiredGuestLabel() && textures.WriteBackTick(page,bytes)==0 &&
           WatchStoreHostRights(page)==VM_PROT_NONE,
           "signal the replacement after retirement while keeping its image protected");
     Check(VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==store_expected,
           "preserve the preceding reader's output across the overwrite");
     auto reader=std::make_shared<VM::DirectGpuResourceBatch>();
     const std::array reader_requests{VM::DirectGpuResourceRequest{copy_page,bytes,VM::DirectGpuResourceAccess::ReadWrite},label_reads.front()};
     Check(VM::AcquireDirectGpuResourceBatch(reader_requests,*reader)==VM::DirectCpuStatus::Ready &&
           renderer->BeginGuestComputeResources(reader,false,{},{page,bytes})==VM::DirectCpuStatus::Ready &&
           reader->MatchesBacking(label+16,neighbor_word),
           "admit the descriptor next to the released label in the later sampled scope");
     auto sampled_desc=desc;
     sampled_desc.type=TextureCache::BindingType::Texture;
     const auto sampled=textures.FindImage(sampled_desc,true,nullptr,true);
     output.info.data.address=copy_page;
     const auto destination=textures.FindImage(output,true);
     Check(sampled==retained_image && destination && destination!=sampled,"reuse the replacement image in a later Vulkan scope");
     {
      std::scoped_lock lock(textures.m_lock);
      textures.CopyImage(destination,sampled);
      textures.CommitGpuWrite(textures.m_slot_images[destination]);
     }
     const std::array writes{RenderExecutor::GuestComputeWrite{copy_page,bytes,true}};
     renderer->GetRenderExecutor().PublishGuestComputeResources(*reader,writes,true,false,nullptr,{page,bytes});
     renderer->EndGuestComputeResources();
    });
    uint64_t released=0;
    Check(!renderer->RetainGuestImageWriter(page) && WatchStoreHostRights(page)==(VM_PROT_READ|VM_PROT_WRITE) &&
          VM::TryReadBacking(label,&released,sizeof(released)) && released==label_value+3 &&
          VM::TryReadBacking(page,backing.data(),sizeof(backing)) && backing==expected &&
          VM::TryReadBacking(copy_page,backing.data(),sizeof(backing)) && backing==expected,
          "publish the replacement Vulkan texel and its later sampled copy");
    std::puts("FEX_RETAINED_GPU_IMAGE_OVERWRITE_PASS");
    std::puts("FEX_RETAINED_GPU_IMAGE_OVERWRITE_CARRY_PASS");
    std::puts("FEX_RETAINED_GPU_IMAGE_LABEL_NEIGHBOR_PASS");
    continue;
   }
   std::puts("FEX_RETAINED_GPU_IMAGE_NEXT_SCOPE_PASS");
  }
  const auto before=WatchLoadBridgeForTest(nullptr);
  const auto value=Returned(write ? store_entry : after_label_entry,{});
  Check(WatchLoadBridgeForTest(nullptr)-before==1 && scheduler.CurrentTick()>retired_tick &&
        !renderer->RetainGuestImageWriter(page) && WatchStoreHostRights(page)==(VM_PROT_READ|VM_PROT_WRITE) &&
        value==store_expected[write ? 1 : 0] && VM::TryReadBacking(page,backing.data(),sizeof(backing)) &&
        backing==std::array{write ? cpu_word : store_expected[0],store_expected[1]},
        "first CPU access records and publishes the deferred image, then replays once");
  if(!write) std::puts("FEX_RETAINED_GPU_IMAGE_LABEL_DEMAND_PASS label_visible=1 readbacks_before_load=0 replays=1");
  if(park_for_packet) {
   gpu.SendCommandSync([&] {
    Check(!gpu.m_parked_guest_compute_submit && gpu.Process(parked) && !parked.execution.m_compute_continuation_probe,
          "after the CPU read, the parked root finishes without a stale continuation");
    renderer->WaitGuestScopeTick(scheduler.CurrentTick(),"pm4_park_fixture");
    scheduler.PopPendingOperations();
   });
   std::puts("FEX_RETAINED_GPU_IMAGE_PM4_PARK_PASS");
  }
 }
 std::puts("FEX_RETAINED_GPU_IMAGE_SHARED_READBACK_PASS cpu_modes=rw,none,r");
 std::puts("FEX_RETAINED_GPU_IMAGE_ACCESS_PASS load_replay=1 store_replay=1 store_guest_prot=0x32");
 Check(VM::KernelMunmap(page,bytes)==0 && VM::KernelReleaseDirectMemory(physical,bytes)==0,"release the image fixture view and allocation after replay");
 Check(VM::KernelMunmap(copy_page,transfer_bytes)==0 && VM::KernelReleaseDirectMemory(transfer_physical,transfer_bytes)==0,
       "release the consumer image and label packets after the scope");
 std::puts("FEX_WATCH_LOAD_TEXTURE_LEASE_REPLAY_PASS live_writer=1 mutation_blocked=1 services=1 replays=1");
 std::printf("FEX_WATCH_LOAD_TEXTURE_REPLAY_PASS services=1 replays=1 load=0x%llx guest_far=0x%llx tick=%llu scope=real_renderer_texture_cache_clear_direct_cpu_gpu_rw bridge=RUN cache=TextureCache readback=WaitWriteBacks product=ARMED\n",
             (unsigned long long)loaded,(unsigned long long)page,(unsigned long long)tick);
 ReleaseClockIrqRendererContracts(*renderer);
}
inline void EngineRegressions(RuntimeLinker* linker,uint64_t gpu_only) {
 HeapTraceContracts(linker);
 Libs::LibKernel::PthreadAttr attributes=nullptr; Check(Libs::LibKernel::PthreadAttrInit(&attributes)==0,"once synthetic thread attributes");
 once_owner=PthreadCurrentToken(); once_other=PthreadRegisterGuestThread(attributes); once_cell=memory+0x1100; std::array<uint8_t,16> zero{}; std::memcpy(Common::GuestMemory::Pointer<void>(once_cell,zero.size()),zero.data(),zero.size()); Check(std::memcmp(Common::GuestMemory::Pointer<const void>(once_cell,zero.size()),zero.data(),zero.size())==0,"once fresh cell");
 SysvCall outer{}; outer.gp[0]=once_cell; outer.gp[1]=memory+0x300; const char* error=nullptr;
 Check(PthreadCall("Posix::pthread_once",0,nullptr,outer,OncePointer,OnceCallback,nullptr,&error) && !error && outer.rax==0 && once_refused,"once contention refuses synchronously while uncontended outer finishes");
 PthreadRemoveGuestThread(once_other); PthreadSelectGuestThread(once_owner); PthreadSetGuestStack(memory+0x18000,0x8000); Check(Libs::LibKernel::PthreadAttrDestroy(&attributes)==0,"once synthetic thread owner released");
 const auto thunk=Thunk(linker,"LibKernel::getpid"); NativeWatchForTest("LibKernel::getpid");
 const auto hole=VM::AllocateRuntimeMemory(0,0x8000,Common::VirtualMemory::Mode::ReadWrite,"fixture-return-boundary"); Check(hole && hole<=UINT64_MAX-0x8000 && (hole&0x3fff)==0 && Common::GuestMemory::Valid(hole,0x8000) && Common::GuestMemory::Valid(gpu_only,8),"owned return boundary and GPU-only bounds");
 const std::array<uint64_t,3> pivot_rsp{hole+0x4000,hole+0x3ffc,gpu_only}; std::array<uint64_t,3> pivot_entries{};
 // Keep both boundary pages owned until every pivot has its Runtime code page.
 for (size_t i=0;i<pivot_entries.size();++i) { Code code; code.Mov(4,pivot_rsp[i]); code.Mov(0,thunk); code.B({0xff,0xe0}); pivot_entries[i]=code.Load("fixture-return-cell-pivot"); }
 for (const auto entry:pivot_entries) Check(entry && entry<=UINT64_MAX-0x4000 && (entry&0x3fff)==0 && Common::GuestMemory::Valid(entry,0x4000) && (entry+0x4000<=hole || hole+0x8000<=entry) && (entry+0x4000<=gpu_only || gpu_only+8<=entry),"return pivot full code page disjoint from boundary/GPU-only cell");
 Check(VM::KernelMunmap(hole+0x4000,0x4000)==0,"return-cell hole");
 for (size_t i=0;i<pivot_entries.size();++i) {
  void* start=nullptr; void* end=nullptr; int prot=0;
  Check(VM::KernelQueryMemoryProtection(reinterpret_cast<void*>(hole),&start,&end,&prot)==0 && reinterpret_cast<uint64_t>(start)<=hole && reinterpret_cast<uint64_t>(end)>=hole+0x4000 && (prot&3)==3,"return-cell prefix covers straddle before Invoke");
  Check(VM::KernelQueryMemoryProtection(reinterpret_cast<void*>(gpu_only),&start,&end,&prot)==0 && reinterpret_cast<uint64_t>(start)<=gpu_only && reinterpret_cast<uint64_t>(end)>=gpu_only+8 && (prot&3)==0 && (prot&0x10)!=0,"GPU-only return cell covered without CPU rights before Invoke");
  Check(VM::KernelQueryMemoryProtection(reinterpret_cast<void*>(hole+0x4000),&start,&end,&prot)==Libs::LibKernel::KERNEL_ERROR_EACCES && VM::KernelQueryMemoryProtection(reinterpret_cast<void*>(hole+0x7fff),&start,&end,&prot)==Libs::LibKernel::KERNEL_ERROR_EACCES,"return-cell suffix absent before Invoke");
  const auto r=Invoke(pivot_entries[i],{}); Check(!r.returned && r.reason=="HLE_RETURN_CELL_REFUSED" && NativeEntriesForTest()==0,"return cell refuses before dispatch");
 }
 Check(VM::KernelMunmap(hole,0x4000)==0,"return-cell prefix cleanup");
 const char format[]="%llu %llu %llu %llu %llu %llu %llu"; std::memcpy(Common::GuestMemory::Pointer<void>(memory+0x1200,sizeof(format)),format,sizeof(format)); Check(std::memcmp(Common::GuestMemory::Pointer<const void>(memory+0x1200,sizeof(format)),format,sizeof(format))==0,"printf owned format");
 const auto printf_thunk=Thunk(linker,"LibC::libc_printf");
 Code printf_code; printf_code.B({0x48,0x83,0xec,24}); printf_code.Mov(0,6); printf_code.B({0x48,0x89,0x04,0x24}); printf_code.Mov(0,7); printf_code.B({0x48,0x89,0x44,0x24,8});
 const unsigned regs[]={7,6,2,1,8,9}; for (unsigned i=0;i<6;++i) printf_code.Mov(regs[i],i ? i : memory+0x1200);
 printf_code.Mov(11,printf_thunk); printf_code.B({0x31,0xc0,0x41,0xff,0xd3,0x48,0x83,0xc4,24,0xc3}); const auto printf_entry=printf_code.Load("fixture-printf-seven-integers"); const auto printf_result=Invoke(printf_entry,{});
 Check(printf_result.returned && printf_result.rax==13,"consumes >6 integers from copied SysV overflow slots");
 // A readable return cell with an inaccessible first overflow slot must stop before the printf sink.
 const auto boundary=VM::AllocateRuntimeMemory(0,0x8000,Common::VirtualMemory::Mode::ReadWrite,"fixture-printf-boundary"); Check(boundary && boundary<=UINT64_MAX-0x8000 && (boundary&0x3fff)==0 && Common::GuestMemory::Valid(boundary,0x8000),"owned printf boundary bounds");
 const uint64_t fake_return=0; std::memcpy(Common::GuestMemory::Pointer<void>(boundary+0x3ff8,8),&fake_return,8); Check(*Common::GuestMemory::Pointer<const uint64_t>(boundary+0x3ff8,8)==fake_return,"readable HLE return cell"); Code bad_printf; bad_printf.Mov(4,boundary+0x3ff8); for (unsigned i=0;i<6;++i) bad_printf.Mov(regs[i],i ? i : memory+0x1200); bad_printf.Mov(11,printf_thunk); bad_printf.B({0x31,0xc0,0x41,0xff,0xe3}); const auto bad_printf_entry=bad_printf.Load("fixture-printf-overflow-refusal");
 for (const auto entry:{pivot_entries[0],pivot_entries[1],pivot_entries[2],printf_entry,bad_printf_entry}) Check(entry && entry<=UINT64_MAX-0x4000 && (entry&0x3fff)==0 && Common::GuestMemory::Valid(entry,0x4000) && (entry+0x4000<=boundary || boundary+0x8000<=entry),"live full code pages disjoint from printf boundary");
 Check(VM::KernelMunmap(boundary+0x4000,0x4000)==0,"printf overflow hole"); NativeWatchForTest("LibC::libc_printf");
 void* start=nullptr; void* end=nullptr; int prot=0;
 Check(VM::KernelQueryMemoryProtection(reinterpret_cast<void*>(boundary+0x3ff8),&start,&end,&prot)==0 && reinterpret_cast<uint64_t>(start)<=boundary+0x3ff8 && reinterpret_cast<uint64_t>(end)>=boundary+0x4000 && (prot&3)==3 && *Common::GuestMemory::Pointer<const uint64_t>(boundary+0x3ff8,8)==fake_return,"printf return cell covers all eight bytes before Invoke");
 Check(VM::KernelQueryMemoryProtection(reinterpret_cast<void*>(boundary+0x4000),&start,&end,&prot)==Libs::LibKernel::KERNEL_ERROR_EACCES && VM::KernelQueryMemoryProtection(reinterpret_cast<void*>(boundary+0x7fff),&start,&end,&prot)==Libs::LibKernel::KERNEL_ERROR_EACCES,"printf overflow suffix absent before Invoke");
 const auto stopped=Invoke(bad_printf_entry,{});
 Check(!stopped.returned && stopped.reason=="PRINTF_STACK_MEMORY" && NativeEntriesForTest()==0,"printf inaccessible overflow refuses before sink/native"); Check(VM::KernelMunmap(boundary,0x4000)==0,"printf prefix cleanup");
 const char mixed_format[]="Haptics loading time: %s : %lf\n", haptic_name[]="pad";
 std::memcpy(Common::GuestMemory::Pointer<void>(memory+0x1200,sizeof(mixed_format)),mixed_format,sizeof(mixed_format));
 std::memcpy(Common::GuestMemory::Pointer<void>(memory+0x1280,sizeof(haptic_name)),haptic_name,sizeof(haptic_name));
 const auto invoke_mixed=[&](uint8_t al,uint64_t bits) {
  Code mixed; mixed.Mov(7,memory+0x1200); mixed.Mov(6,memory+0x1280); mixed.Mov(0,bits);
  mixed.B({0x66,0x48,0x0f,0x6e,0xc0}); // movq xmm0, rax
  mixed.Mov(11,printf_thunk); mixed.B({0xb0,al,0x41,0xff,0xe3});
  return Invoke(mixed.Load("fixture-printf-string-double"),{});
 };
 const auto double_result=invoke_mixed(1,0x405283f7ced91687);
 Check(double_result.returned && double_result.rax==sizeof("Haptics loading time: pad : 74.062000\n")-1,"printf consumes GP string and XMM double with AL=1");
 const auto rollover=invoke_mixed(1,0x3feffffef39085f5);
 Check(rollover.returned && rollover.rax==sizeof("Haptics loading time: pad : 1.000000\n")-1,"printf carries the rounded fraction into the whole number");
 const auto missing_fp=invoke_mixed(0,0x405283f7ced91687);
 Check(!missing_fp.returned && missing_fp.reason=="PRINTF_FP_REGISTER" && NativeEntriesForTest()==0,"printf rejects FP argument with AL=0");
}
inline void ReplaceSnapshotMetadata(uint64_t address) { std::shared_ptr<const void> owner; const auto metadata=ShaderGetMappedMetadata(address,&owner); ShaderMapUserData(address,metadata); }
inline void ResourceFreePrograms() {
 int64_t physical=0; Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x8000,0x4000,3,&physical)==0,"resource-free shader allocation");
 void* view=nullptr; void* alias=nullptr; Check(VM::KernelMapDirectMemory(&view,0x8000,3,0,physical,0x4000)==0 && VM::KernelMapDirectMemory(&alias,0x8000,3,0,physical,0x4000)==0,"resource-free shader physical aliases");
 const auto base=reinterpret_cast<uint64_t>(view),alias_base=reinterpret_cast<uint64_t>(alias); const std::array<uint32_t,2> original{0xbf800000u,0xbf810000u};
 Check(VM::TryWriteBacking(base+0x100,original.data(),sizeof(original)) && VM::TryWriteBacking(base+0x4100,original.data(),sizeof(original)) && VM::KernelMprotect(view,0x8000,1)==0 && VM::KernelMprotect(alias,0x8000,1)==0,"both shader aliases actually read-only before capture");
 ShaderInit();
 {
  std::array<uint16_t,11> offsets; offsets.fill(ILLEGAL_DIRECT_OFFSET); ShaderUserData users{}; users.direct_resource_count=uint16_t(offsets.size()); users.direct_resource_offset=offsets.data();
  ShaderMappedData metadata{}; metadata.type=Prospero::ShaderBinaryType::kGs; metadata.user_data=&users; metadata.code_size_bytes=sizeof(original);
  Check(GraphicsMetadataResourceFreeForTest(metadata),"all absent direct-resource sentinels admitted"); offsets[8]=0; Check(!GraphicsMetadataResourceFreeForTest(metadata),"live vertex-table offset refuses resource-free domain"); offsets[8]=ILLEGAL_DIRECT_OFFSET; users.srt_size_dw=1; Check(!GraphicsMetadataResourceFreeForTest(metadata),"nonempty SRT refused before shader access"); users.srt_size_dw=0;
  { const auto why=[&](bool pixel) { const char* reason=GraphicsCodeMetadataReason(metadata,pixel ? Prospero::ShaderBinaryType::kPs : Prospero::ShaderBinaryType::kGs); return std::string_view(reason ? reason : "admitted"); };
   offsets[8]=0; offsets[10]=8; Check(why(false)=="admitted","VS vertex buffer and attribute tables admitted to the draw batch");
   offsets[1]=16; Check(why(false)=="direct_resource","VS SRT direct resource stays refused"); offsets[1]=ILLEGAL_DIRECT_OFFSET;
   users.sharp_resource_count[3]=2; Check(why(false)=="admitted","VS inline sharps admitted to the draw batch");
   metadata.type=Prospero::ShaderBinaryType::kPs; Check(why(true)=="direct_resource","PS direct vertex table refused"); offsets[8]=offsets[10]=ILLEGAL_DIRECT_OFFSET;
   users.sharp_resource_count[0]=users.sharp_resource_count[2]=1; Check(why(true)=="admitted","PS sharps of classes 0, 2 and 3 admitted"); users.sharp_resource_count[0]=users.sharp_resource_count[2]=users.sharp_resource_count[3]=0;
   constexpr auto counter_range=uint32_t(DirectResourceType::GdsCounterRange);
   offsets[counter_range]=2; Check(why(true)=="direct_resource","PS counter range requires the observed sharp shape");
   users.sharp_resource_count[0]=1; users.sharp_resource_count[1]=8;
   Check(why(true)=="admitted","PS counter range declaration reaches resource-plan validation");
   offsets[1]=4; Check(why(true)=="direct_resource","PS counter range does not admit another direct resource"); offsets[1]=ILLEGAL_DIRECT_OFFSET;
   offsets[counter_range]=ILLEGAL_DIRECT_OFFSET; users.sharp_resource_count[0]=users.sharp_resource_count[1]=0;
   metadata.scratch_size_dwords=4; Check(why(true)=="scratch","scratch refused"); metadata.scratch_size_dwords=0; users.eud_size_dw=1; Check(why(true)=="eud","extended user data refused"); users.eud_size_dw=0;
   Check(why(false)=="stage_type","PS binary refused as VS"); metadata.type=Prospero::ShaderBinaryType::kGs;
   const IR::DescriptorValue write_buffer{.dwords={0x5ac08000u,0x00080005u,0x100000u,0x5204u},.dword_count=4};
   const IR::DescriptorValue second_write_buffer{.dwords={0x5b408010u,0x000c0005u,0x100000u,0x5204u},.dword_count=4};
   Check(GuestPixelDrawWriteBufferSupported(1,write_buffer) && GuestPixelDrawWriteBufferSupported(2,second_write_buffer),"observed aligned 8 and 12 MiB pixel storage descriptors");
   Check(!GuestPixelDrawWriteBufferSupported(2,write_buffer) && !GuestPixelDrawWriteBufferSupported(1,second_write_buffer) &&
         !GuestPixelDrawWriteBufferSupported(3,second_write_buffer),"pixel writes refuse swapped shapes and other slots");
   auto variant=write_buffer; variant.dwords[0]|=4u;
   Check(!GuestPixelDrawWriteBufferSupported(1,variant),"pixel storage descriptor refuses a misaligned base");
   variant=write_buffer; ++variant.dwords[2];
   Check(!GuestPixelDrawWriteBufferSupported(1,variant),"pixel storage descriptor refuses a wider extent");
   variant=write_buffer; variant.dwords[1]|=0x80000000u;
   Check(!GuestPixelDrawWriteBufferSupported(1,variant),"pixel storage descriptor refuses swizzle");
   const IR::DescriptorValue write_image{.dwords={0x055c0100u,0xc1400000u,0x001fc01fu,0x91b00204u,0,0x00700000u,0,0},.dword_count=8};
   IR::ImageResource image{.descriptor_index=0,.resource_class=IR::ImageResourceClass::Storage,
       .numeric_class=Prospero::TextureNumericClass::Uint,.dimension=ShaderRecompiler::Decoder::ImageDimension::Dim2D,
       .written=true};
   Check(GuestPixelDrawWriteImageSupported(0,image,write_image),"write-only pixel storage image remains admitted");
   image.read=true;
   Check(!GuestPixelDrawWriteImageSupported(0,image,write_image),"non-atomic pixel storage read/write remains refused");
   image.atomic=true;
   Check(GuestPixelDrawWriteImageSupported(0,image,write_image) && !GuestPixelDrawWriteImageSupported(1,image,write_image),
       "only the observed R32_UINT pixel image slot and atomic shape are admitted");
   auto resource_variant=image; resource_variant.atomic64=true;
   Check(!GuestPixelDrawWriteImageSupported(0,resource_variant,write_image),"pixel storage image refuses 64-bit atomics");
   resource_variant=image; resource_variant.heap=true;
   Check(!GuestPixelDrawWriteImageSupported(0,resource_variant,write_image),"pixel storage image refuses heap atomics");
   auto image_variant=write_image; image_variant.dwords[0]|=1u;
   Check(!GuestPixelDrawWriteImageSupported(0,image,image_variant),"storage image requires a tile-aligned base");
   image_variant=write_image; image_variant.dwords[1]=0xc0500000u;
   Check(!GuestPixelDrawWriteImageSupported(0,image,image_variant),"pixel storage image refuses R8_UINT atomics");
   image_variant=write_image; image_variant.dwords[5]|=0x10u;
   Check(!GuestPixelDrawWriteImageSupported(0,image,image_variant),"storage image refuses another mip");
   image_variant=write_image; image_variant.dwords[6]|=0x200000u;
   Check(!GuestPixelDrawWriteImageSupported(0,image,image_variant),"storage image refuses DCC metadata");
   const auto classify_gds=[](bool extra_read) {
    IR::Program program;
    program.stage=ShaderType::Pixel;
    program.resource_tracking_complete=true;
    program.block_storage.push_back(std::make_unique<IR::Block>());
    auto& block=*program.block_storage.back();
    program.blocks.push_back(&block);
    program.memory_info.push_back({.kind=IR::ResourceKind::Gds});
    auto& append=block.AppendNewInst(IR::ValueOpcode::DataAppend,{IR::Value(0u),IR::Value(1u),IR::Value(0u),IR::Value(true)});
    append.SetFlags(IR::MemoryFlags{.index=0});
    if (extra_read) {
     auto& read=block.AppendNewInst(IR::ValueOpcode::LoadSharedU32,{IR::Value(0u),IR::Value(true)});
     read.SetFlags(IR::MemoryFlags{.index=0});
    }
    const ShaderPixelInputInfo ps{};
    IR::CollectShaderInfo(program,{.pixel=&ps});
    return program.info;
   };
   const auto append_gds=classify_gds(false);
   const auto mixed_gds=classify_gds(true);
   Check(append_gds.UsesOnlyGdsAppend() && mixed_gds.uses_gds && !mixed_gds.UsesOnlyGdsAppend(),"pixel GDS admits append-only IR and refuses mixed operations");
   Oracle("GRAPHICS_DRAW_CODE_ADMISSION_PASS"); }
  ShaderMapUserData(base+0x100,metadata); std::shared_ptr<const ComputeCodeSnapshot> vertex_code;
  Check(SnapshotComputeCode(base+0x100,vertex_code)==Status::Ready && vertex_code && vertex_code->metadata_owner,"VS real owned snapshot");
  HW::Context context; context.Reset(); HW::UserConfig config; HW::VertexShaderInfo vertex{}; vertex.es_regs.data_addr=base+0x100; vertex.gs_regs.rsrc2.user_sgpr=2; vertex.gs_user_sgpr.value[0]=0x76543210u; vertex.gs_user_sgpr.value[1]=0xfedcba98u;
  ShaderVertexInputInfo vi{}; const auto vp=PrepareProgram(vertex,context,config,vi,vertex_code);
  Check(vp.guest_snapshot==vertex_code && vp.code.data()==vertex_code->code.data() && vp.code.data()!=Common::GuestMemory::Pointer<const uint32_t>(base+0x100,sizeof(original)) && vertex_code->code==std::vector<uint32_t>(original.begin(),original.end()) && vp.hash==XXH3_64bits(original.data(),sizeof(original)) && vp.user_data_count==2 && vp.user_data[0]==0x76543210u && vp.user_data[1]==0xfedcba98u && vi.buffers_num==0 && vi.logical_stage==ShaderType::Vertex,"PrepareProgram VS uses owned code/hash/SGPRs without resource dereference");
  offsets[8]=0; users.srt_size_dw=1; vertex.gs_user_sgpr.value[0]=0;
  Check(vertex_code->metadata.user_data!=&users && vertex_code->metadata.user_data->direct_resource_offset!=offsets.data() && vertex_code->metadata.user_data->direct_resource_offset[8]==ILLEGAL_DIRECT_OFFSET && GraphicsMetadataResourceFreeForTest(vertex_code->metadata) && vp.user_data[0]==0x76543210u,"producer offsets, user metadata and SGPR mutation cannot alter VS owned data");
  offsets[8]=ILLEGAL_DIRECT_OFFSET; users.srt_size_dw=0; metadata.type=Prospero::ShaderBinaryType::kPs; ShaderMapUserData(base+0x4100,metadata);
  HW::PixelShaderInfo pixel{}; pixel.ps_regs.data_addr=base+0x4100; pixel.ps_regs.rsrc2.user_sgpr=1; pixel.ps_user_sgpr.value[0]=0x12345678u; ShaderPixelInputInfo pi{}; std::array<Prospero::ColorComponentMapping,8> mapping{}; std::shared_ptr<const ComputeCodeSnapshot> pixel_code;
  Check(SnapshotComputeCode(base+0x4100,pixel_code)==Status::Ready,"PS distinct address snapshot"); const auto pp=PrepareProgram(pixel,context.GetShaderRegisters(),mapping,pi,pixel_code);
  Check(pp.guest_snapshot==pixel_code && pp.code.data()==pixel_code->code.data() && pp.hash==XXH3_64bits(original.data(),sizeof(original)) && pp.user_data_count==1 && pp.user_data[0]==0x12345678u && pixel_code->guest_address!=vertex_code->guest_address && pixel_code->metadata_owner!=vertex_code->metadata_owner && ComputeCodeSnapshotCurrent(*vertex_code),"PrepareProgram PS keeps distinct stage ownership");
  {
   const std::array<uint64_t,3> addresses{vertex_code->guest_address,pixel_code->guest_address,0};
   std::array<std::shared_ptr<const ComputeCodeSnapshot>,3> out{vertex_code,pixel_code,vertex_code};
   std::shared_ptr<GpuCodeSelection> selection;
   VM::GpuCodeRefusal refusal{}; VM::GpuCodeRefusalScope scope(refusal);
   const auto status=SnapshotGpuCodeSet(addresses,out,selection);
   Check(status==Status::UnsupportedDomain && refusal.site && std::string_view(refusal.site)=="admission.renderer_absent" && !selection && out[2]==vertex_code,"single NGG code selection reaches renderer admission with no GS back mapping");
  }
  {
   VM::DirectCpuLease lease; std::array<uint32_t,4> guarded{0xfeedface,0,0,0xfeedface}; Check(VM::AcquireDirectCpuReadSpan(base+0x100,sizeof(original),lease)==Status::Ready && VM::PrepareDirectCpu(lease)==Status::Ready && lease.CopyReadSpan(std::span(guarded).subspan(1,2))==Status::Ready && guarded.front()==0xfeedface && guarded.back()==0xfeedface && guarded[1]==original[0] && guarded[2]==original[1],"real shader read lease copies exact words within exterior output canaries");
   const auto effects=VM::DirectPm4MutationCallsForTest(); Check(VM::KernelMunmap(base,0x4000)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::KernelMprotect(alias,0x4000,3)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::KernelCheckedReleaseDirectMemory(physical,0x4000)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::DirectPm4MutationCallsForTest()==effects,"shader read lease retains source and physical alias against unmap/protect/release before effects");
  }
  Check(VM::KernelMprotect(alias,0x4000,3)==0 && VM::KernelMprotect(alias,0x4000,1)==0 && vertex_code->code==std::vector<uint32_t>(original.begin(),original.end()),"shader lease release admits alias transition while snapshot stays owned");
  const auto saved=pixel_code; ComputeCodeSnapshotHookForTest(ReplaceSnapshotMetadata); const auto replaced=SnapshotComputeCode(base+0x4100,pixel_code); ComputeCodeSnapshotHookForTest(nullptr);
  Check(replaced==Status::RetryMutation && pixel_code==saved && !ComputeCodeSnapshotCurrent(*saved) && ComputeCodeSnapshotCurrent(*vertex_code) && saved->code==vertex_code->code,"metadata replacement during copy refuses without overwriting previous PS or VS");
  uint32_t changed=0xbf800001u; Check(VM::TryWriteBacking(alias_base+0x100,&changed,4) && vertex_code->code==std::vector<uint32_t>(original.begin(),original.end()) && vp.hash==XXH3_64bits(original.data(),sizeof(original)),"canonical producer mutation after capture cannot change owned code/hash");
  ShaderMapUserData(base+0x100,metadata); Check(!ComputeCodeSnapshotCurrent(*vertex_code) && vertex_code->metadata.type==Prospero::ShaderBinaryType::kGs && vertex_code->code==std::vector<uint32_t>(original.begin(),original.end()),"same-address stage replacement invalidates incarnation but preserves payload and metadata");
  struct EudTestShape {
   uint16_t dwords;
   std::array<int,4> counts;
   bool vertex=false;
  };
  constexpr std::array shapes{
      EudTestShape{GuestPixelEudDwords,{4,0,1,1}},
      EudTestShape{16,{4,0,1,8}},
      EudTestShape{20,{7,0,3,2}},
      EudTestShape{44,{35,0,13,3}},
      EudTestShape{44,{68,0,15,12}},
      EudTestShape{52,{68,0,15,12}},
      EudTestShape{64,{68,0,15,8}},
      EudTestShape{104,{19,0,2,8}},
      EudTestShape{184,{68,0,16,11}},
      EudTestShape{208,{68,0,16,11}},
      EudTestShape{348,{48,0,2,8}},
      EudTestShape{8,{2,0,2,3}},
      EudTestShape{12,{35,0,5,3},true},
      EudTestShape{8,{128,0,0,8},true},
      EudTestShape{8,{35,0,5,3},true},
  };
  for (const auto& [dwords,counts,vertex_eud]:shapes) {
   constexpr auto eud_slot=uint32_t(DirectResourceType::PtrExtendedUserData);
   std::array<ShaderSharp,128> buffers{};
   std::array<ShaderSharp,16> images{};
   std::array<ShaderSharp,12> samplers{};
   metadata.type=vertex_eud ? Prospero::ShaderBinaryType::kGs : Prospero::ShaderBinaryType::kPs;
   users.eud_size_dw=dwords;
   std::ranges::copy(counts,users.sharp_resource_count);
   users.sharp_resource_offset[0]=buffers.data(); users.sharp_resource_offset[2]=images.data(); users.sharp_resource_offset[3]=samplers.data();
   const auto check_eud=[&](std::string_view expected) { const char* reason=GraphicsCodeMetadataReason(metadata,metadata.type); return expected==(reason ? reason : "admitted"); };
   if (vertex_eud) {
    ++users.sharp_resource_count[0]; Check(check_eud("eud"),"Vertex EUD rejects a mismatched sharp table shape"); --users.sharp_resource_count[0];
   } else {
    users.sharp_resource_count[1]=1;
    Check(check_eud("eud"),"Pixel EUD rejects the unqualified sharp class");
    users.sharp_resource_count[1]=0;
    users.eud_size_dw=11;
    Check(check_eud("eud"),"Pixel EUD rejects an extent below the admitted minimum");
    users.eud_size_dw=349;
    Check(check_eud("eud"),"Pixel EUD rejects an unqualified table extent");
    users.eud_size_dw=dwords;
   }
   offsets[eud_slot]=31; Check(check_eud("eud_sgpr_pair"),"Graphics EUD rejects a pointer pair crossing the SGPR file");
   offsets[eud_slot]=2; offsets[1]=0; Check(check_eud("direct_resource"),"Graphics EUD does not admit another direct table");
   offsets[1]=ILLEGAL_DIRECT_OFFSET;
   if (vertex_eud) { offsets[8]=4; offsets[10]=6; }
   Check(check_eud("admitted"),"Graphics EUD admits the valid declaration");
   offsets[8]=offsets[10]=ILLEGAL_DIRECT_OFFSET;
   const uint64_t table=base+0x4200;
   std::vector<uint32_t> words(size_t(dwords)+1); words[dwords-1]=0x12345678u; words.back()=0xfedcba98u;
   Check(VM::TryWriteBacking(table,words.data(),words.size()*sizeof(uint32_t)),"PS EUD fixture table and adjacent word initialized");
   const auto code_address=vertex_eud ? vertex.es_regs.data_addr : pixel.ps_regs.data_addr;
   ShaderMapUserData(code_address,metadata);
   std::shared_ptr<const ComputeCodeSnapshot> snapshot;
   Check(SnapshotComputeCode(code_address,snapshot)==Status::Ready,"Graphics EUD code and metadata snapshot");
   vertex.gs_regs.rsrc2.user_sgpr=pixel.ps_regs.rsrc2.user_sgpr=4;
   auto& user_sgpr=vertex_eud ? vertex.gs_user_sgpr : pixel.ps_user_sgpr;
   user_sgpr.value[0]=uint32_t(table+dwords*sizeof(uint32_t));
   user_sgpr.value[2]=uint32_t(table); user_sgpr.value[3]=uint32_t(table>>32);
   const auto params=vertex_eud ? PrepareProgram(vertex,context,config,vi,snapshot) :
       PrepareProgram(pixel,context.GetShaderRegisters(),mapping,pi,snapshot);
   Check(params.guest_eud_sgpr==2 && params.guest_eud_address==table && params.guest_eud_bytes==dwords*sizeof(uint32_t),"Graphics EUD carries the declared SGPR pair and exact extent");
   if (vertex_eud && counts[0]==35) {
    auto mesh_regs=vertex;
    mesh_regs.gs_regs.rsrc2.lds_size=1;
    HW::Context mesh_context; mesh_context.Reset();
    mesh_context.SetMaxOutputPerSubgroup(3);
    mesh_context.SetNggSubgrpCntl(1);
    mesh_context.SetGsOutPrimType(2);
    mesh_context.SetGsMaxVertOut(3);
    if (dwords==8) mesh_context.SetShaderStages(0x20u);
    HW::UserConfig mesh_config;
    mesh_config.SetPrimitiveType(dwords==8 ? Prospero::PrimitiveType::kPointList : Prospero::PrimitiveType::kTriList);
    mesh_config.SetGeControl({1,3});
    ShaderVertexInputInfo mesh_input{};
    const auto mesh=PrepareProgram(mesh_regs,mesh_context,mesh_config,mesh_input,snapshot);
    Check(mesh_input.logical_stage==ShaderType::Mesh && mesh.user_data_count==12 && mesh.guest_eud_sgpr==10 && mesh.guest_eud_address==table && mesh.guest_eud_bytes==dwords*sizeof(uint32_t) && mesh.back_code.empty() && mesh_input.mesh.guest_auto==(dwords==8),"single NGG uses the declared EUD pair after the eight reserved registers");
   }
   const auto sgprs=std::span(params.user_data).first(params.user_data_count);
   IR::ResourcePlan plan; plan.stage=vertex_eud ? ShaderType::Vertex : ShaderType::Pixel; plan.user_data_base=vertex_eud ? 8 : 0; plan.user_data_count=params.user_data_count; plan.srt_plan_complete=plan.resource_tracking_complete=true;
   auto& lo=plan.value_storage.emplace_back(IR::ValueOpcode::GetUserData); lo.SetArg(0,IR::Value(static_cast<IR::ScalarReg>(plan.user_data_base+2)));
   auto& hi=plan.value_storage.emplace_back(IR::ValueOpcode::GetUserData); hi.SetArg(0,IR::Value(static_cast<IR::ScalarReg>(plan.user_data_base+3)));
   auto& pointer=plan.value_storage.emplace_back(IR::ValueOpcode::GetAddressResource); pointer.SetArg(0,IR::Value(&lo)); pointer.SetArg(1,IR::Value(&hi));
   const uint32_t eud_bytes=params.guest_eud_bytes;
   auto& other_lo=plan.value_storage.emplace_back(IR::ValueOpcode::GetUserData); other_lo.SetArg(0,IR::Value(static_cast<IR::ScalarReg>(plan.user_data_base)));
   auto& shifted_lo=plan.value_storage.emplace_back(IR::ValueOpcode::IAdd32); shifted_lo.SetArg(0,IR::Value(&lo)); shifted_lo.SetArg(1,IR::Value(eud_bytes));
   auto& load=plan.value_storage.emplace_back(IR::ValueOpcode::LoadAddressU32); load.SetArg(0,IR::Value(&pointer)); load.SetArg(1,IR::Value(eud_bytes-4)); load.SetFlags(IR::MemoryFlags{0u,0u});
   auto& view=plan.value_storage.emplace_back(IR::ValueOpcode::GetBufferResource); view.SetArg(0,IR::Value(&lo)); view.SetArg(1,IR::Value(&hi)); view.SetArg(2,IR::Value(eud_bytes+8)); view.SetArg(3,IR::Value(0u));
   auto& view_load=plan.value_storage.emplace_back(IR::ValueOpcode::ReadConstBuffer); view_load.SetArg(0,IR::Value(&view)); view_load.SetArg(1,IR::Value(eud_bytes-4)); view_load.SetFlags(IR::MemoryFlags{1u,0u});
   IR::MemoryInfo mem{}; mem.kind=IR::ResourceKind::ScalarAddress; plan.memory_info.push_back(mem); mem.kind=IR::ResourceKind::ScalarBuffer; plan.memory_info.push_back(mem); plan.srt_reads.push_back({IR::Value(&load),0}); IR::CompileSrtWalker(plan);
   ClearFrozenGuestSrt(); BeginFrozenGuestSrt(&plan,params.Base(),sgprs);
   { VM::DirectCpuSrtReadSet reads; std::array<uint32_t,2> copied{}; Check(ReadFrozenGuestSrt(&reads,table+eud_bytes-4,copied) && reads.Seal()==Status::Ready && copied[0]==words[dwords-1] && copied[1]==words.back(),"PS EUD fixture freezes the last allowed word and its neighbor"); }
   IR::SrtRuntime runtime{.user_data=sgprs,.shader_base=params.Base(),.read_specialization_memory=+[](void*,uint64_t,std::span<uint32_t>) { return false; },.eud_address=params.guest_eud_address,.eud_bytes=eud_bytes,.eud_sgpr=params.guest_eud_sgpr};
   std::vector<uint32_t> flat;
   Check(IR::WalkSrt(plan,runtime,flat,nullptr) && flat==std::vector<uint32_t>{words[dwords-1]},"PS EUD consumes its last legal word through the frozen SRT");
   load.SetArg(1,IR::Value(eud_bytes));
   Check(!IR::WalkSrt(plan,runtime,flat,nullptr) && flat==std::vector<uint32_t>{words[dwords-1]},"PS EUD refuses a neighboring word even if the frozen SRT contains it");
   load.SetArg(1,IR::Value(0u)); pointer.SetArg(0,IR::Value(&shifted_lo));
   Check(!IR::WalkSrt(plan,runtime,flat,nullptr),"arithmetic on the EUD low register stays subject to the same bound");
   pointer.SetArg(0,IR::Value(&other_lo));
   Check(IR::WalkSrt(plan,runtime,flat,nullptr) && flat==std::vector<uint32_t>{words.back()},"an independent pointer sharing the EUD high word reads through the ordinary authorized set");
   pointer.SetArg(0,IR::Value(0u)); load.SetArg(1,IR::Value(&shifted_lo)); shifted_lo.SetArg(1,IR::Value(eud_bytes-4));
   Check(IR::WalkSrt(plan,runtime,flat,nullptr) && flat==std::vector<uint32_t>{words[dwords-1]},"an EUD address carried by the displacement reads its last legal word");
   shifted_lo.SetArg(1,IR::Value(eud_bytes));
   Check(!IR::WalkSrt(plan,runtime,flat,nullptr),"an EUD address carried by the displacement keeps the same bound");
   // The walk evaluates every plan value, so the scalar load goes back to its last legal word before the view cases.
   pointer.SetArg(0,IR::Value(&lo)); load.SetArg(1,IR::Value(eud_bytes-4));
   plan.srt_reads[0]={IR::Value(&view_load),0};
   Check(IR::WalkSrt(plan,runtime,flat,nullptr) && flat==std::vector<uint32_t>{words[dwords-1]},"a buffer view based on the EUD pair reads its last legal word");
   view_load.SetArg(1,IR::Value(eud_bytes));
   Check(!IR::WalkSrt(plan,runtime,flat,nullptr),"a buffer view based on the EUD pair keeps the table bound inside its own wider limit");
   // A view ending with the table yields zero past its own limit, not the frozen nonzero neighbor and not a refusal.
   view.SetArg(2,IR::Value(eud_bytes));
   Check(IR::WalkSrt(plan,runtime,flat,nullptr) && flat==std::vector<uint32_t>{0u},"a buffer view ending with the EUD table yields zero past its own limit");
   view_load.SetArg(1,IR::Value(eud_bytes-4));
   Check(IR::WalkSrt(plan,runtime,flat,nullptr) && flat==std::vector<uint32_t>{words[dwords-1]},"a buffer view ending with the EUD table reads its last legal word");
   view.SetArg(2,IR::Value(eud_bytes+8)); plan.srt_reads[0]={IR::Value(&load),0};
   ClearFrozenGuestSrt();
   if (vertex_eud && counts[0]==128) {
    metadata.type=Prospero::ShaderBinaryType::kGsBack;
    constexpr std::array back_counts{35u,0u,5u,3u};
    std::ranges::copy(back_counts,users.sharp_resource_count);
    Check(check_eud("eud_sgpr_pair"),"GS back EUD refuses a different scalar pair");
    offsets[eud_slot]=28;
    Check(check_eud("admitted"),"GS back EUD admits its declared scalar pair");
    offsets[eud_slot]=2;
    const auto holder=base+0x4500;
    std::array<uint32_t,2> pair{uint32_t(table),uint32_t(table>>32)|0x02c00000u};
    Check(VM::TryWriteBacking(holder,pair.data(),sizeof(pair)),"snapshot GS back EUD pointer slot");
    std::array<uint32_t,4> indirect_sgprs{0,0,uint32_t(holder),uint32_t(holder>>32)};
    auto& root_pointer=plan.value_storage.emplace_back(IR::ValueOpcode::GetAddressResource); root_pointer.SetArg(0,IR::Value(&lo)); root_pointer.SetArg(1,IR::Value(&hi));
    auto& low_word=plan.value_storage.emplace_back(IR::ValueOpcode::LoadAddressU32); low_word.SetArg(0,IR::Value(&root_pointer)); low_word.SetArg(1,IR::Value(0u)); low_word.SetFlags(IR::MemoryFlags{0u,0u});
    auto& high_word=plan.value_storage.emplace_back(IR::ValueOpcode::LoadAddressU32); high_word.SetArg(0,IR::Value(&root_pointer)); high_word.SetArg(1,IR::Value(4u)); high_word.SetFlags(IR::MemoryFlags{0u,0u});
    auto& shifted_word=plan.value_storage.emplace_back(IR::ValueOpcode::IAdd32); shifted_word.SetArg(0,IR::Value(&low_word)); shifted_word.SetArg(1,IR::Value(eud_bytes));
    pointer.SetArg(0,IR::Value(&low_word)); pointer.SetArg(1,IR::Value(&high_word)); load.SetArg(1,IR::Value(eud_bytes-4));
    IR::CompileSrtWalker(plan);
    runtime.user_data=indirect_sgprs; runtime.eud_address=0; runtime.eud_sgpr=UINT32_MAX; runtime.eud_pointer_address=holder;
    BeginFrozenGuestSrt(&plan,params.Base(),indirect_sgprs);
    { VM::DirectCpuSrtReadSet reads; std::array<uint32_t,2> copied{}; Check(ReadFrozenGuestSrt(&reads,holder,pair) && ReadFrozenGuestSrt(&reads,table+eud_bytes-4,copied) && reads.Seal()==Status::Ready,"freeze both GS back pointer words and EUD boundary"); }
    Check(IR::WalkSrt(plan,runtime,flat,nullptr) && flat==std::vector<uint32_t>{words[dwords-1]},"GS back indirect EUD uses the frozen 48-bit scalar address");
    load.SetArg(1,IR::Value(eud_bytes));
    Check(!IR::WalkSrt(plan,runtime,flat,nullptr),"GS back indirect EUD keeps the last byte bound");
    load.SetArg(1,IR::Value(0u)); pointer.SetArg(0,IR::Value(&shifted_word));
    Check(!IR::WalkSrt(plan,runtime,flat,nullptr),"changing the loaded EUD pointer keeps its bounds");
    pointer.SetArg(0,IR::Value(&low_word));
    ClearFrozenGuestSrt();
    runtime.read_specialization_memory=+[](void*,uint64_t,std::span<uint32_t> value) {
     constexpr uint64_t start=Common::GuestMemory::Domain-sizeof(uint32_t);
     if (value.size()==2) { value[0]=uint32_t(start); value[1]=uint32_t(start>>32)|0x02c00000u; }
     else value[0]=0x12345678u;
     return true;
    };
    Check(!IR::WalkSrt(plan,runtime,flat,nullptr),"GS back rejects the full range crossing the guest domain even if the first word is readable");
   }
  }
  Oracle("GRAPHICS_PS_EUD_SRT_PASS");
 }
 ShaderResetForTest(); Check(VM::KernelMunmap(base,0x8000)==0 && VM::KernelMunmap(alias_base,0x8000)==0 && VM::KernelCheckedReleaseDirectMemory(physical,0x8000)==0,"all stage snapshot and alias owners released");
 Oracle("GRAPHICS_RESOURCE_FREE_SNAPSHOT_PASS");
}
inline void PreparationAndCapture(RuntimeLinker* linker,uint64_t target,uint64_t target_alias) {
 // LOCAL state transitions only: no scheduler tick or fence is manufactured as GPU evidence.
 using Preparation=VM::GpuCodePreparation;
 using Phase=Preparation::Phase;
 const auto before_construction=std::chrono::steady_clock::now(); Preparation preparation; const auto now=std::chrono::steady_clock::now(); const auto deadline=preparation.deadline;
 Check(before_construction+Libs::LibKernel::Memory::GuestStallLimit<=deadline && deadline<=now+Libs::LibKernel::Memory::GuestStallLimit,"one deadline starts before admission");
 preparation.phase=Phase::Retiring; preparation.tick=7;
 Check(preparation.Retired(now,false)==Status::RetryAuthority && preparation.Retired(now,false)==Status::RetryAuthority && preparation.deadline==deadline && preparation.tick==7,"only RetryAuthority preserves submitted tick/deadline");
 Check(preparation.Retired(now,true)==Status::Ready && preparation.BeginCopy(now)==Status::Ready,"LOCAL injected Retired transition precedes copy; GPU retirement NOT RUN"); preparation.Cancel(); Check(preparation.Reserved(),"cancel retains admission until authority unwind"); preparation.EndCopy(); Check(!preparation.Reserved(),"full copy release opens admission");
 {
  using CancelReason=Preparation::CancelReason;
  using CommandOrigin=VM::CommandOriginGuest;
  using CheckPoint=Preparation::CheckPoint;
  const auto fixed_now=std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(1000)),fixed_deadline=fixed_now+std::chrono::seconds(2);
  Preparation cancelled; cancelled.phase=Phase::Ready; cancelled.tick=1192; cancelled.deadline=fixed_deadline;
  Check(cancelled.BeginCopy(fixed_now)==Status::Ready,"local Ready copy before cross-thread cancellation");
  std::thread canceller([&] { cancelled.Cancel(VM::GpuCodeCommandCancelReason(CancelReason::ThreadRunCommand,CommandOrigin::EopLabelRepair)); }); canceller.join();
  Check(cancelled.Reserved(),"joined cancellation keeps active copy reserved");
  VM::GpuCodeRefusal first{}; first.cs=0x1234; first.index=1; first.count=2; first.bytes=4; first.type=5; first.domain=6; first.selected_generation=7; first.current_generation=8; first.metadata=VM::GpuCodeRefusal::Metadata::Selected; first.resumed=true; first.domain_present=true; first.selected_generation_present=true; first.current_generation_present=true;
  auto* const prior_binding=VM::g_gpu_code_refusal;
  {
   VM::GpuCodeRefusalScope first_scope(first);
   Check(cancelled.Check(fixed_now,false,CheckPoint::SelectionEntry)==Status::CoherenceUnavailable && first.status==Status::CoherenceUnavailable && first.site && std::strcmp(first.site,"preparation.cancelled")==0 && first.fields && std::strcmp(first.fields,"phase,tick,now,deadline,cancel_reason,check_point")==0,"joined cancellation records terminal status and labelled scalars");
   Check(first.details==std::array<uint64_t,10>{uint64_t(Phase::Ready),1192,uint64_t(fixed_now.time_since_epoch().count()),uint64_t(fixed_deadline.time_since_epoch().count()),33,3} && cancelled.phase==Phase::Closed && cancelled.deadline==fixed_deadline && cancelled.tick==1192 && cancelled.Reserved(),"reason and Ready scalars captured before CheckClose without deadline renewal");
   std::array<unsigned char,sizeof(first)> first_bytes{}; std::memcpy(first_bytes.data(),&first,sizeof(first));
   cancelled.EndCopy(); Check(!cancelled.Reserved(),"EndCopy releases cancelled reservation");
   Check(cancelled.BeginCopy(fixed_now)==Status::CoherenceUnavailable && !cancelled.Reserved() && !cancelled.copying.load(std::memory_order_acquire),"new copy refuses and unwinds without revival");
   cancelled.Cancel(CancelReason::ThreadRunCommand); cancelled.Cancel(CancelReason::SchedulerShutdown);
   {
    VM::GpuCodeRefusal fresh{}; VM::GpuCodeRefusalScope fresh_scope(fresh);
    Check(cancelled.Check(fixed_now,false,CheckPoint::SelectionRetry)==Status::CoherenceUnavailable && fresh.status==Status::CoherenceUnavailable && fresh.site && std::strcmp(fresh.site,"preparation.cancelled")==0 && fresh.details==std::array<uint64_t,10>{uint64_t(Phase::Closed),1192,uint64_t(fixed_now.time_since_epoch().count()),uint64_t(fixed_deadline.time_since_epoch().count()),uint64_t(CancelReason::SchedulerShutdown),uint64_t(CheckPoint::SelectionRetry)},"fresh Check observes later stored reason, not first canceller");
   }
   const auto check_reason=[&](CancelReason reason,uint64_t expected) {
    Preparation local; local.phase=Phase::Ready; local.tick=1192; local.deadline=fixed_deadline; local.Cancel(reason);
    VM::GpuCodeRefusal fresh{};
    {
     VM::GpuCodeRefusalScope fresh_scope(fresh);
     Check(local.Check(fixed_now,false,CheckPoint::SelectionEntry)==Status::CoherenceUnavailable && fresh.status==Status::CoherenceUnavailable && fresh.site && std::strcmp(fresh.site,"preparation.cancelled")==0 && fresh.fields && std::strcmp(fresh.fields,"phase,tick,now,deadline,cancel_reason,check_point")==0 && fresh.details==std::array<uint64_t,10>{uint64_t(Phase::Ready),1192,uint64_t(fixed_now.time_since_epoch().count()),uint64_t(fixed_deadline.time_since_epoch().count()),expected,3} && local.phase==Phase::Closed && local.tick==1192 && local.deadline==fixed_deadline && !local.Reserved(),"real Cancel/Check preserves mapped reason and terminal state without deadline renewal");
    }
    Check(VM::g_gpu_code_refusal==&first && std::memcmp(first_bytes.data(),&first,sizeof(first))==0,"fresh command-origin refusal restores TLS and preserves the entire first record");
   };
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason::ProcessCommandsCommand,CommandOrigin::PrivateRuntimeAllocation),30);
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason::ThreadRunCommand,CommandOrigin::SetFlipMemoryEffect),29);
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason::ProcessCommandsCommand,CommandOrigin::SetFlipImeProjection),34);
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason::ThreadRunCommand,CommandOrigin::SetFlipMapNamedFlexible),47);
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason::ProcessCommandsCommand,CommandOrigin::AvPlayerFrame),51);
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason::ThreadRunCommand,CommandOrigin::AvPlayerFrame),52);
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason::ProcessCommandsCommand,CommandOrigin::Unknown),8);
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason::ThreadRunCommand,CommandOrigin::Unknown),9);
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason::ProcessCommandsCommand,static_cast<CommandOrigin>(255)),8);
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason::ThreadRunCommand,static_cast<CommandOrigin>(255)),9);
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason::SchedulerShutdown,CommandOrigin::EopLabelRepair),11);
   check_reason(VM::GpuCodeCommandCancelReason(CancelReason{},CommandOrigin::EopLabelRepair),1);
   cancelled.Cancel(CancelReason{}); Check(!cancelled.Reserved(),"zero-valued Cancel maps to Unknown without revival");
   {
    VM::GpuCodeRefusal fresh{}; VM::GpuCodeRefusalScope fresh_scope(fresh);
    Check(cancelled.Check(fixed_now,false,CheckPoint::SelectionEntry)==Status::CoherenceUnavailable && fresh.status==Status::CoherenceUnavailable && fresh.site && std::strcmp(fresh.site,"preparation.cancelled")==0 && fresh.details[4]==uint64_t(CancelReason::Unknown) && fresh.details[5]==uint64_t(CheckPoint::SelectionEntry) && !cancelled.Reserved() && cancelled.deadline==fixed_deadline,"fresh Check sees Unknown and terminal status after zero-valued Cancel");
   }
   Check(VM::g_gpu_code_refusal==&first && std::memcmp(first_bytes.data(),&first,sizeof(first))==0,"entire first record stable after CheckClose, refused copies and later cancellations/refusals");
  }
  Check(VM::g_gpu_code_refusal==prior_binding,"cancellation diagnostic restores prior TLS binding");
 }
 {
  using Reason=Preparation::CancelReason;
  const auto fixed_now=std::chrono::steady_clock::now(),fixed_deadline=fixed_now+Libs::LibKernel::Memory::GuestStallLimit;
  const uint64_t root_address=target+0x200,code_address=target+0x300;
  const std::array<uint32_t,5> dispatch{0xc0031501u,2,3,4,1};
  std::array<uint32_t,7> saved_root{},literal{0xa5a5a5a5u,dispatch[0],dispatch[1],dispatch[2],dispatch[3],dispatch[4],0x5a5a5a5au},after{};
  std::array<bool,8> observed;observed.fill(true);bool saved=false,written=false,restored=false;
  std::shared_ptr<const VM::DirectPm4ReadLease> root;
  std::vector<std::shared_ptr<GpuCodeSelection>> selections;
  std::shared_ptr<Preparation> slot;
  auto output=std::make_shared<ComputeCodeSnapshot>();output->code={0xfeedface};std::shared_ptr<const ComputeCodeSnapshot> published=output;
  VM::GpuCodeRefusal exterior{};exterior.cs=0x1234;exterior.count=1;exterior.bytes=0x4567;
  std::array<unsigned char,sizeof(exterior)> exterior_bytes{};std::memcpy(exterior_bytes.data(),&exterior,sizeof(exterior));
  auto* const prior_record=VM::g_gpu_code_refusal;
  const bool prior_gpu=SetGpuThreadForTest(true);
  const auto verify=[&](size_t group,bool condition) { observed[group]=observed[group] && condition; };
  {
   VM::GpuCodeRefusalScope exterior_scope(exterior);
   {
   VM::GpuCodeRefusal attempt_record{};VM::GpuCodeRefusalScope attempt_scope(attempt_record);
   try {
    saved=VM::TryReadBacking(root_address-4,saved_root.data(),sizeof(saved_root));
    written=saved && VM::TryWriteBacking(root_address-4,literal.data(),sizeof(literal));
    if(!written) throw 1;
    root=VM::RetainDirectPm4Root(root_address,uint32_t(dispatch.size()));
    if(!root) throw 2;
    Pm4Execution execution(root);execution.InitRetryForTest(0,false);
    const auto request_for=[&](const Pm4Execution& current,std::span<const uint32_t> packet) {
     const auto cursor=current.RetryState();
     return MakeGpuCodeRequest(71,current,cursor.depth,current.GuestRootCommands(),cursor.offset,packet);
    };
    std::vector<uint32_t> copied_dispatch;if(execution.SnapshotGuestPacket(0,copied_dispatch)!=Status::Ready) throw 5;
    const auto request=request_for(execution,copied_dispatch);
    Pm4Execution moved(std::move(execution));
    verify(0,request.Valid() && request_for(moved,dispatch)==request);
    verify(0,!MakeGpuCodeRequest(71,moved,2,moved.GuestRootCommands(),0,dispatch).PositionValid() && !MakeGpuCodeRequest(71,moved,1,moved.GuestRootCommands().subspan(1),0,dispatch).PositionValid());
    Pm4Execution absent;verify(0,!MakeGpuCodeRequest(71,absent,1,{},0,dispatch).PositionValid());
    moved.InitRetryForTest(5,false);verify(0,!request_for(moved,dispatch).PositionValid());moved.InitRetryForTest(0,false);
    ShaderInit();ShaderMappedData metadata{};metadata.type=Prospero::ShaderBinaryType::kCs;metadata.code_size_bytes=8;ShaderMapUserData(code_address,metadata);
    uint64_t generation=0;if(VM::TryGpuCodeVmGeneration(generation)!=Status::Ready) throw 3;
    const std::array<uint64_t,1> addresses{code_address};
    const auto fresh=[&](const GpuCodeRequest& key,VM::GpuCodeRoute route=VM::GpuCodeRoute::Compute) {
     auto selection=SelectGpuCodeForTest(code_address,generation,key,route);
     if(!selection) throw 4;
     selections.push_back(selection);
     const auto state=GpuCodeSelectionStateForTest(selection);state.preparation->phase=Phase::Ready;state.preparation->tick=1194;state.preparation->deadline=fixed_deadline;
     return selection;
    };
    const auto interrupt=[&](const std::shared_ptr<GpuCodeSelection>& selection) { GpuCodeSelectionStateForTest(selection).preparation->CancelForCommand(Reason::ThreadRunSetFlipAgcDcb); };
    const auto readmit=[&](const std::shared_ptr<GpuCodeSelection>& selection,const GpuCodeRequest& key) { return ReadmitGpuCodeSelection(selection,addresses,VM::GpuCodeRoute::Compute,key,fixed_now); };
    const auto nominal=fresh(request);const auto original=GpuCodeSelectionStateForTest(nominal);auto p=original.preparation;
    verify(1,original.selected && original.owner && original.address==code_address && original.generation==generation && p->consumer==nominal.get());
    Preparation::ReplaceSlot(slot,p);interrupt(nominal);interrupt(nominal);Preparation::ReplaceSlot(slot,p);
    verify(1,p->Interrupted() && !p->Reserved() && p->RetainsConsumer() && p->phase==Phase::Ready && p->tick==1194 && p->deadline==fixed_deadline);
    verify(1,GuardGpuCodeRequest(nominal,request_for(moved,{}),fixed_now,false)==Status::Ready && GuardGpuCodeRequest(nominal,request,fixed_now,true)==Status::Ready && p->Interrupted());
    verify(1,readmit(nominal,request)==Status::RetryAuthority && p->phase==Phase::Selecting && p->tick==0 && p->Reserved() && !p->Interrupted() && p->deadline==fixed_deadline && GpuCodeSelectionStateForTest(nominal)==original);
    interrupt(nominal);
    verify(1,p->Interrupted() && !p->Reserved() && p->RetainsConsumer() && p->phase==Phase::Selecting && p->tick==0);
    verify(1,GuardGpuCodeRequest(nominal,request_for(moved,{}),fixed_now,false)==Status::Ready &&
             readmit(nominal,request)==Status::RetryAuthority && p->deadline==fixed_deadline && GpuCodeSelectionStateForTest(nominal)==original);
    // Local setup only; this does not claim a scheduler admission or GPU fence retirement.
    p->phase=Phase::Retiring;p->tick=1195;interrupt(nominal);
    verify(1,p->Interrupted() && !p->Reserved() && p->phase==Phase::Retiring && p->tick==1195 && p->deadline==fixed_deadline);
    { VM::GpuCodeRefusal attempt{};VM::GpuCodeRefusalScope scope(attempt);
     auto pending=nominal;verify(1,SnapshotGpuCodeSet(addresses,std::span(&published,1),pending,VM::GpuCodeRoute::Compute,request)==Status::RetryAuthority && pending==nominal && GpuCodeSelectionStateForTest(nominal)==original && p->phase==Phase::Selecting && p->tick==0 && p->deadline==fixed_deadline);
    }
    for(const bool same_consumer:{false,true}) {
     auto pending=fresh(request);
     const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->phase=Phase::Retiring;
     prep->CancelForCommand(Reason::ProcessCommandsSetFlipAgcDcb,same_consumer);
     verify(1,prep->Interrupted()==same_consumer && prep->RetainsConsumer()==same_consumer &&
              GuardGpuCodeRequest(pending,request_for(moved,{}),fixed_now,false)==(same_consumer ? Status::Ready : Status::CoherenceUnavailable));
     if(same_consumer) {
      verify(1,GuardGpuCodeRequest(pending,request,fixed_now,true)==Status::Ready &&
               readmit(pending,request)==Status::RetryAuthority && prep->phase==Phase::Selecting &&
               prep->tick==0 && prep->deadline==fixed_deadline && published==output);
     }
    }
    for(const auto phase:{Phase::Ready,Phase::Retiring,Phase::Submit}) {
     auto pending=fresh(request);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->phase=phase;
     if(phase==Phase::Submit) prep->tick=0;
     prep->CancelForCommand(Reason::ThreadRunUnmapMemory);
     verify(1,prep->InterruptedForRecapture() && !prep->Reserved() && prep->RetainsConsumer() && GuardGpuCodeRequest(pending,request,fixed_now,true)==Status::Ready);
     verify(1,SnapshotGpuCodeSet(addresses,std::span(&published,1),pending,VM::GpuCodeRoute::Compute,request,fixed_deadline)==Status::RetryAuthority && !pending && !prep->InterruptedForRecapture() && !prep->Reserved() && !prep->RetainsConsumer() && prep->deadline==fixed_deadline && published==output);
    }
    {
     auto pending=fresh(request);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->phase=Phase::Retiring;
     prep->CancelForCommand(Reason::ProcessCommandsUnmapMemory,true);
     prep->CancelForCommand(Reason::ThreadRunUnmapMemory);
     verify(1,prep->InterruptedForRecapture() && !prep->Reserved() && GuardGpuCodeRequest(pending,request,fixed_now,true)==Status::Ready);
     verify(1,SnapshotGpuCodeSet(addresses,std::span(&published,1),pending,VM::GpuCodeRoute::Compute,request,fixed_deadline)==Status::RetryAuthority && !pending && prep->deadline==fixed_deadline);
    }
    {
     auto pending=fresh(request);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->phase=Phase::Retiring;
     interrupt(pending);
     verify(1,prep->Interrupted() && prep->RetainsConsumer());
     prep->CancelForCommand(Reason::ThreadRunUnmapMemory);
     verify(1,prep->InterruptedForRecapture() && !prep->Reserved() && prep->RetainsConsumer() && GuardGpuCodeRequest(pending,request,fixed_now,true)==Status::Ready);
     const auto unmap_state=prep->CancellationState();
     interrupt(pending);
     verify(1,prep->CancellationState()==unmap_state && prep->RetainsConsumer() &&
              GuardGpuCodeRequest(pending,request,fixed_now,true)==Status::Ready);
     verify(1,SnapshotGpuCodeSet(addresses,std::span(&published,1),pending,VM::GpuCodeRoute::Compute,request,fixed_deadline)==Status::RetryAuthority &&
              !pending && prep->deadline==fixed_deadline && published==output);
    }
    for(const auto reason:{Reason::ThreadRunAvPlayerFrame,Reason::ProcessCommandsAvPlayerFrame}) {
     auto pending=fresh(request);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->phase=Phase::Retiring;
     // A video write requires fresh code even when a preceding AGC command preserved its selection.
     interrupt(pending);
     prep->CancelForCommand(reason,reason==Reason::ProcessCommandsAvPlayerFrame);
     verify(1,prep->InterruptedForRecapture() && !prep->Interrupted() && !prep->Reserved() && prep->RetainsConsumer() &&
              GuardGpuCodeRequest(pending,request,fixed_now,true)==Status::Ready);
     verify(1,SnapshotGpuCodeSet(addresses,std::span(&published,1),pending,VM::GpuCodeRoute::Compute,request,fixed_deadline)==Status::RetryAuthority &&
              !pending && prep->deadline==fixed_deadline && published==output);
    }
    for(const auto edge:{Reason::ThreadRunCommand,Reason::ProcessCommandsCommand}) {
     auto pending=fresh(request);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->phase=Phase::Retiring;
     const auto reason=VM::GpuCodeCommandCancelReason(edge,VM::CommandOriginGuest::DirectGuardRestore);
     const bool boundary=edge==Reason::ProcessCommandsCommand;
     verify(1,reason==(boundary ? Reason::ProcessCommandsDirectGuardRestore : Reason::ThreadRunDirectGuardRestore));
     prep->CancelForCommand(reason,boundary);
     verify(1,prep->InterruptedForRecapture() && !prep->Reserved() && prep->RetainsConsumer() &&
              GuardGpuCodeRequest(pending,request_for(moved,{}),fixed_now,false)==Status::Ready);
     verify(1,SnapshotGpuCodeSet(addresses,std::span(&published,1),pending,VM::GpuCodeRoute::Compute,request,fixed_deadline)==Status::RetryAuthority &&
              !pending && prep->deadline==fixed_deadline && published==output);
    }
    {
     auto pending=fresh(request);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->phase=Phase::Retiring;
     prep->CancelForCommand(Reason::ThreadRunAvPlayerFrame);
     prep->CancelForCommand(Reason::ThreadRunDirectGuardRestore);
     verify(1,prep->InterruptedForRecapture() && GuardGpuCodeRequest(pending,request,fixed_now,true)==Status::Ready);
     verify(1,SnapshotGpuCodeSet(addresses,std::span(&published,1),pending,VM::GpuCodeRoute::Compute,request,fixed_deadline)==Status::RetryAuthority &&
              !pending && prep->deadline==fixed_deadline && published==output);
    }
    std::array guard_video_agc{Reason::ThreadRunSetFlipAgcDcb,Reason::ThreadRunAvPlayerFrame,Reason::ThreadRunDirectGuardRestore};
    do {
     const auto pending=fresh(request);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->phase=Phase::Retiring;
     for(const auto reason:guard_video_agc) prep->CancelForCommand(reason);
     verify(2,!prep->RetainsConsumer() && GuardGpuCodeRequest(pending,request,fixed_now,true)==Status::CoherenceUnavailable);
    } while(std::next_permutation(guard_video_agc.begin(),guard_video_agc.end()));
    {
     const auto pending=fresh(request);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->phase=Phase::Retiring;
     prep->CancelForCommand(Reason::ProcessCommandsDirectGuardRestore);
     verify(2,!prep->RetainsConsumer() && GuardGpuCodeRequest(pending,request,fixed_now,true)==Status::CoherenceUnavailable);
    }
    {
     // A served private effect recaptures without retaining the consumer.
     auto pending=fresh(request);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->phase=Phase::Retiring;
     prep->CancelForCommand(Reason::ThreadRunPrivateMemoryEffect);
     verify(2,prep->InterruptedForRecapture() && !prep->RetainsConsumer() && GuardGpuCodeRequest(pending,request,fixed_now,true)==Status::Ready);
     verify(2,SnapshotGpuCodeSet(addresses,std::span(&published,1),pending,VM::GpuCodeRoute::Compute,request,fixed_deadline)==Status::RetryAuthority &&
              !pending && prep->deadline==fixed_deadline && published==output);
    }
    {
     const auto pending=fresh(request);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->CancelForCommand(Reason::ThreadRunAvPlayerFrame);
     auto changed=request; changed.packet[1]^=1u;
     verify(2,GuardGpuCodeRequest(pending,changed,fixed_now,true)==Status::CoherenceUnavailable && !prep->InterruptedForRecapture());
    }
    {
     const auto pending=fresh(request);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
     prep->copying.store(true,std::memory_order_release);
     prep->CancelForCommand(Reason::ThreadRunAvPlayerFrame);
     prep->EndCopy();
     verify(2,!prep->InterruptedForRecapture() && !prep->Reserved());
    }
    for(const auto reason:{Reason::ProcessCommandsUnmapMemory,Reason::ThreadRunUnmapMemory}) {
     const auto selection=fresh(request);const auto prep=GpuCodeSelectionStateForTest(selection).preparation;
     prep->CancelForCommand(reason);
     const auto check_time=reason==Reason::ThreadRunUnmapMemory ? fixed_deadline : fixed_now;
     verify(2,GuardGpuCodeRequest(selection,request,check_time,true)==Status::CoherenceUnavailable && !prep->InterruptedForRecapture() && !prep->Reserved());
    }
    {
     GpuCodeRequest compute;std::chrono::steady_clock::time_point deadline;
     verify(1,moved.PrepareGpuCodeRequest(71,dispatch,fixed_now,compute,deadline)==Status::Ready && compute==request && deadline==fixed_deadline);
     const auto captured=fixed_now+std::chrono::seconds(1);
     const auto preparing=moved.BeginGpuCodePreparation(71,captured);
     verify(1,preparing==captured+Libs::LibKernel::Memory::GuestStallLimit && moved.PrepareGpuCodeRequest(71,dispatch,fixed_deadline,compute,deadline)==Status::Ready && compute==request && deadline==preparing);
     verify(1,moved.BeginGpuCodePreparation(71,fixed_deadline)==preparing && moved.CheckGpuCodeRequest(71,dispatch,preparing)==Status::CoherenceUnavailable);
     moved.FinishGpuCodeRequest();
    }
    {
     const std::array<uint32_t,5> draw_packet{0xc0033500u,1,0,1,0};
     GpuCodeRequest draw;std::chrono::steady_clock::time_point deadline;
     verify(1,moved.PrepareGpuCodeRequest(71,draw_packet,fixed_now,draw,deadline,true)==Status::Ready && draw.IsDraw() && deadline==fixed_deadline);
     const bool vm_pending=VM::BeginCreateVm();
     verify(1,vm_pending);
     if (vm_pending) {
      std::shared_ptr<GpuCodeSelection> mutation;
      const auto status=SnapshotGpuCodeSet(addresses,std::span(&published,1),mutation,VM::GpuCodeRoute::DirectOnly,draw,deadline);
      const auto state=GpuCodeSelectionStateForTest(mutation);
      verify(1,status==Status::RetryMutation && mutation && !state.selected && state.request==draw &&
               state.preparation->deadline==deadline && published==output);
      verify(1,SnapshotGpuCodeSet(addresses,std::span(&published,1),mutation,VM::GpuCodeRoute::DirectOnly,draw,std::chrono::steady_clock::now())==Status::CoherenceUnavailable &&
               !mutation && published==output);
      VM::EndCreateVm();
     }
     for(const auto reason:{Reason::ThreadRunUnmapMemory,Reason::ThreadRunDirectGuardRestore,Reason::ProcessCommandsDirectGuardRestore}) {
      auto pending=fresh(draw,VM::GpuCodeRoute::DirectOnly);const auto prep=GpuCodeSelectionStateForTest(pending).preparation;
      prep->CancelForCommand(reason,reason==Reason::ProcessCommandsDirectGuardRestore);
      verify(1,prep->InterruptedForRecapture() && GuardGpuCodeRequest(pending,draw,fixed_now,false)==Status::Ready &&
               GuardGpuCodeRequest(pending,draw,fixed_now,true)==Status::Ready);
      verify(1,SnapshotGpuCodeSet(addresses,std::span(&published,1),pending,VM::GpuCodeRoute::DirectOnly,draw,deadline)==Status::RetryAuthority &&
               !pending && !prep->RetainsConsumer() && prep->deadline==fixed_deadline && published==output);
     }
     for(const auto phase:{Phase::Retiring,Phase::Submit}) {
      auto draw_agc=fresh(draw,VM::GpuCodeRoute::DirectOnly);
      const auto draw_prep=GpuCodeSelectionStateForTest(draw_agc).preparation;
      draw_prep->phase=phase;
      if(phase==Phase::Submit) draw_prep->tick=0;
      interrupt(draw_agc);
      verify(1,draw_prep->InterruptedForRecapture() && !draw_prep->Interrupted() && !draw_prep->Reserved() && draw_prep->RetainsConsumer() &&
               GuardGpuCodeRequest(draw_agc,draw,fixed_now,true)==Status::Ready);
      verify(1,SnapshotGpuCodeSet(addresses,std::span(&published,1),draw_agc,VM::GpuCodeRoute::DirectOnly,draw,deadline)==Status::RetryAuthority &&
               !draw_agc && !draw_prep->RetainsConsumer() && draw_prep->deadline==fixed_deadline && published==output);
     }
     {
      auto boundary_draw=fresh(draw,VM::GpuCodeRoute::DirectOnly);
      const auto prep=GpuCodeSelectionStateForTest(boundary_draw).preparation;
      prep->phase=Phase::Retiring;
      prep->CancelForCommand(Reason::ProcessCommandsSetFlipAgcDcb,true);
      verify(1,prep->InterruptedForRecapture() && GuardGpuCodeRequest(boundary_draw,draw,fixed_now,false)==Status::Ready &&
               GuardGpuCodeRequest(boundary_draw,draw,fixed_now,true)==Status::Ready);
      verify(1,SnapshotGpuCodeSet(addresses,std::span(&published,1),boundary_draw,VM::GpuCodeRoute::DirectOnly,draw,deadline)==Status::RetryAuthority &&
               !boundary_draw && !prep->RetainsConsumer() && prep->deadline==fixed_deadline && published==output);
      const auto other_draw=fresh(draw,VM::GpuCodeRoute::DirectOnly);
      const auto other_prep=GpuCodeSelectionStateForTest(other_draw).preparation;
      other_prep->phase=Phase::Retiring;
      other_prep->CancelForCommand(Reason::ProcessCommandsSetFlipAgcDcb);
      verify(2,!other_prep->RetainsConsumer() && GuardGpuCodeRequest(other_draw,draw,fixed_now,true)==Status::CoherenceUnavailable);
     }
     for(const auto reason:{Reason::ThreadRunSetFlipAgcDcb,Reason::ProcessCommandsSetFlipAgcDcb}) {
      const auto selection=fresh(draw,VM::GpuCodeRoute::DirectOnly);
      const auto draw_prep=GpuCodeSelectionStateForTest(selection).preparation;
      draw_prep->phase=Phase::Submit;
      const bool boundary=reason==Reason::ProcessCommandsSetFlipAgcDcb;
      draw_prep->tick=boundary ? 0 : 1;
      draw_prep->CancelForCommand(reason,boundary);
      verify(2,!draw_prep->RetainsConsumer() && GuardGpuCodeRequest(selection,draw,fixed_now,true)==Status::CoherenceUnavailable);
     }
     const auto six=GpuCodeRequest{71,root_address,6,0,{0xc0042700u,1,uint32_t(code_address),uint32_t(code_address>>32),1,0x20u}};
     auto changed=six;changed.packet[5]=0;
     const auto selection=fresh(six,VM::GpuCodeRoute::DirectOnly);const auto guard=GpuCodeSelectionStateForTest(selection).preparation;
     interrupt(selection);
     verify(1,six.Valid() && changed.Valid() && guard->InterruptedForRecapture());
     verify(2,GuardGpuCodeRequest(selection,changed,fixed_now,true)==Status::CoherenceUnavailable && !guard->RetainsConsumer());
     moved.FinishDrawCodeCapture(71);
     verify(1,moved.CheckGpuCodeRequest(71,draw_packet,fixed_deadline)==Status::Ready && moved.PrepareGpuCodeRequest(71,draw_packet,fixed_deadline,draw,deadline,true)==Status::Ready && deadline==fixed_deadline+Libs::LibKernel::Memory::GuestStallLimit);
     const auto preparing=moved.BeginGpuCodePreparation(71,fixed_deadline,true);
     moved.FinishDrawCodeCapture(71);
     verify(1,preparing==deadline && moved.BeginGpuCodePreparation(71,fixed_deadline+std::chrono::milliseconds(10),true)==preparing &&
              moved.PrepareGpuCodeRequest(71,draw_packet,fixed_deadline+std::chrono::milliseconds(10),draw,deadline,true)==Status::Ready && deadline==preparing);
     verify(1,moved.CheckGpuCodeRequest(71,draw_packet,preparing)==Status::CoherenceUnavailable);
     moved.FinishGpuCodeRequest();
    }
    p->Cancel(Reason::SchedulerShutdown);verify(2,readmit(nominal,request)==Status::CoherenceUnavailable && !p->Interrupted() && !p->Reserved() && p->phase==Phase::Closed);
    for(const auto reason:{Reason::ThreadRunSetFlipAgcDcb,static_cast<Reason>(48),static_cast<Reason>(255),Reason::SchedulerShutdown}) {
     const auto selection=fresh(request);auto prep=GpuCodeSelectionStateForTest(selection).preparation;
     prep->Cancel(reason);interrupt(selection);verify(2,!prep->Interrupted() && readmit(selection,request)==Status::CoherenceUnavailable && prep->phase==Phase::Closed && !prep->Reserved() && prep->deadline==fixed_deadline);
    }
    for(const auto reason:{Reason::SchedulerShutdown,Reason::SelectionFail}) {
     const auto selection=fresh(request);auto prep=GpuCodeSelectionStateForTest(selection).preparation;interrupt(selection);prep->Cancel(reason);
     verify(2,readmit(selection,request)==Status::CoherenceUnavailable && !prep->Interrupted() && !prep->Reserved() && prep->phase==Phase::Closed);
    }
    { const auto selection=fresh(request);auto prep=GpuCodeSelectionStateForTest(selection).preparation;interrupt(selection);
     VM::GpuCodeRefusal attempt{};VM::GpuCodeRefusalScope scope(attempt);
     verify(2,prep->Check(fixed_now,false,Preparation::CheckPoint::SelectionEntry)==Status::CoherenceUnavailable && attempt.details[4]==37 && !prep->Interrupted() && readmit(selection,request)==Status::CoherenceUnavailable && prep->phase==Phase::Closed);
    }
    { const auto selection=fresh(request);auto prep=GpuCodeSelectionStateForTest(selection).preparation;interrupt(selection);auto changed=request;++changed.packet[2];
     verify(2,readmit(selection,changed)==Status::CoherenceUnavailable && !prep->Interrupted() && !prep->Reserved() && readmit(selection,request)==Status::CoherenceUnavailable && prep->phase==Phase::Closed);
    }
    for(unsigned refusal=0;refusal<6;++refusal) {
     const auto selection=fresh(refusal==4 ? GpuCodeRequest{} : request,refusal==5 ? VM::GpuCodeRoute::DirectOnly : VM::GpuCodeRoute::Compute);auto prep=GpuCodeSelectionStateForTest(selection).preparation;
     if(refusal==0) verify(3,prep->BeginCopy(fixed_now)==Status::Ready);
     if(refusal==1) prep->phase=Phase::Selecting;
     if(refusal==2) prep->phase=Phase::Submit;
     if(refusal==3) SetGpuThreadForTest(false);
     prep->CancelForCommand(Reason::ThreadRunSetFlipAgcDcb);
     if(refusal==3) SetGpuThreadForTest(true);
     verify(3,!prep->Interrupted() && readmit(selection,request)==Status::CoherenceUnavailable);
     prep->EndCopy();verify(3,!prep->Reserved() && prep->phase==Phase::Closed && prep->deadline==fixed_deadline);
    }
    for(unsigned change=0;change<10;++change) {
     const auto selection=fresh(request);const auto initial=GpuCodeSelectionStateForTest(selection);auto prep=initial.preparation;interrupt(selection);
     if(change>=8) { verify(4,readmit(selection,request)==Status::RetryAuthority);if(change==9) prep->phase=Phase::Retiring; }
     auto changed=request;
     if(change==0 || change>=8) changed.packet[1]=0;
     if(change==1) changed.packet[0]=0xc0031000u;
     if(change==2) changed.packet[0]=0xc0037600u;
     if(change==3) changed.packet[0]^=1u;
     if(change==4) changed.packet[4]=0;
     if(change==5) ++changed.submit;
     if(change==6) changed.root+=4;
     if(change==7) changed.offset=changed.root_dwords;
     verify(4,GuardGpuCodeRequest(selection,changed,fixed_now,true)==Status::CoherenceUnavailable && !prep->Interrupted() && readmit(selection,request)==Status::CoherenceUnavailable && !prep->Reserved() && GpuCodeSelectionStateForTest(selection)==initial && prep->deadline==fixed_deadline);
    }
    { const auto selection=fresh(request);auto prep=GpuCodeSelectionStateForTest(selection).preparation;interrupt(selection);
     verify(5,GuardGpuCodeRequest(selection,request_for(moved,{}),fixed_now,false)==Status::Ready && prep->Interrupted());
     verify(5,GuardGpuCodeRequest(selection,request_for(moved,{}),fixed_deadline,false)==Status::CoherenceUnavailable && !prep->Interrupted() && readmit(selection,request)==Status::CoherenceUnavailable && prep->phase==Phase::Closed && prep->deadline==fixed_deadline);
    }
    { // An indirect pending in the last three root dwords resumes through the bare (uncopied) guards.
     const std::array<uint32_t,3> indirect{0xc0011600u,0,0x41u};moved.InitRetryForTest(2,false);
     GpuCodeRequest tail;std::chrono::steady_clock::time_point tail_deadline;
     const bool prepared=moved.PrepareGpuCodeRequest(71,indirect,fixed_now,tail,tail_deadline)==Status::Ready && tail.Valid() && tail.offset==2;
     verify(5,!moved.SuspendIndirectComputeGroupForRetry(Status::CoherenceUnavailable,nullptr,fixed_now) &&
              !moved.SuspendIndirectComputeGroupForRetry(Status::RetryMutation,nullptr,tail_deadline) && !moved.RetryState().suspended);
     verify(5,moved.SuspendIndirectComputeGroupForRetry(Status::RetryMutation,nullptr,fixed_now) && moved.RetryState().suspended &&
              moved.RetryState().offset==tail.offset);
     moved.InitRetryForTest(2,false);
     GpuCodeRequest resumed_tail;std::chrono::steady_clock::time_point resumed_deadline;
     verify(5,moved.PrepareGpuCodeRequest(71,indirect,fixed_now+std::chrono::microseconds(100),resumed_tail,resumed_deadline)==Status::Ready &&
              resumed_tail==tail && resumed_deadline==tail_deadline &&
              !moved.SuspendIndirectComputeGroupForRetry(Status::RetryMutation,nullptr,fixed_now+std::chrono::microseconds(100)) &&
              !moved.RetryState().suspended && moved.RetryState().offset==tail.offset);
     const auto selection=fresh(tail),direct=fresh(request);auto prep=GpuCodeSelectionStateForTest(selection).preparation;interrupt(selection);interrupt(direct);
     verify(5,prepared && moved.CheckGpuCodeRequest(71,{},fixed_now)==Status::Ready && moved.CheckGpuCodeRequest(71,indirect,fixed_now)==Status::Ready);
     verify(5,GuardGpuCodeRequest(selection,request_for(moved,{}),fixed_now,false)==Status::Ready && GuardGpuCodeRequest(selection,request_for(moved,indirect),fixed_now,true)==Status::Ready && prep->Interrupted());
     verify(5,GuardGpuCodeRequest(direct,request_for(moved,{}),fixed_now,false)==Status::CoherenceUnavailable);
     verify(5,GuardGpuCodeRequest(selection,request_for(moved,{}),fixed_deadline,false)==Status::CoherenceUnavailable && !prep->Interrupted() && moved.CheckGpuCodeRequest(71,{},tail_deadline)==Status::CoherenceUnavailable);
     moved.FinishGpuCodeRequest();moved.InitRetryForTest(0,false);
    }
    { const auto selection=fresh(request);auto prep=GpuCodeSelectionStateForTest(selection).preparation;interrupt(selection);
     verify(5,ReadmitGpuCodeSelection(selection,addresses,VM::GpuCodeRoute::Compute,request,fixed_deadline)==Status::CoherenceUnavailable && !prep->Interrupted() && !prep->Reserved() && prep->deadline==fixed_deadline);
    }
    { const auto selection=fresh(request);auto prep=GpuCodeSelectionStateForTest(selection).preparation;interrupt(selection);SetGpuThreadForTest(false);
     const auto refused=readmit(selection,request);SetGpuThreadForTest(true);verify(5,refused==Status::CoherenceUnavailable && !prep->Interrupted() && !prep->Reserved());
    }
    { const auto a=fresh(request),b=fresh(request);const auto original_a=GpuCodeSelectionStateForTest(a);auto pa=original_a.preparation,pb=GpuCodeSelectionStateForTest(b).preparation;
     Preparation::ReplaceSlot(slot,pa);interrupt(a);Preparation::ReplaceSlot(slot,pb);pb->Cancel(Reason::SchedulerShutdown);
     verify(6,slot==pb && !pa->Interrupted() && !pa->Reserved() && readmit(a,request)==Status::CoherenceUnavailable && pa->phase==Phase::Closed && pa->deadline==fixed_deadline && GpuCodeSelectionStateForTest(a)==original_a);
    }
    verify(7,published==output && output->code==std::vector<uint32_t>{0xfeedface} && VM::TryReadBacking(root_address-4,after.data(),sizeof(after)) && after==literal && std::memcmp(exterior_bytes.data(),&exterior,sizeof(exterior))==0);
   } catch(...) { observed.fill(false); }
   }
   verify(7,VM::g_gpu_code_refusal==&exterior && std::memcmp(exterior_bytes.data(),&exterior,sizeof(exterior))==0);
   // No recoverable Check until copies, selection/root owners, map and thread-local state are restored.
   for(auto& selection:selections) { auto prep=GpuCodeSelectionStateForTest(selection).preparation;prep->EndCopy();prep->Cancel(Reason::SelectionFail); }
   slot.reset();selections.clear();root.reset();ShaderResetForTest();
   restored=!written || VM::TryWriteBacking(root_address-4,saved_root.data(),sizeof(saved_root));
  }
  SetGpuThreadForTest(prior_gpu);
  Check(restored && VM::g_gpu_code_refusal==prior_record && SetGpuThreadForTest(prior_gpu)==prior_gpu,"cleanup restores root preimage, owners, shader map, GPU TLS and exterior refusal binding before assertions");
  Check(observed[0] && observed[1],"real retained-root key survives execution move; real CAS readmission preserves selection owners generation outputs and deadline, resets Selecting/tick and returns RetryAuthority");
  Check(observed[2] && observed[3],"raw37 forged Cancel values prior/later terminal cancellation copying nonReady nonGPU default and missing root cannot readmit; fallback Check consumes permission terminally");
  Check(observed[4] && observed[5],"production PM4 guard rejects disabled/NOP/register/predication/identity changes before effects during Ready Selecting and Retiring, with original packet-copy and readmission deadline");
  Check(observed[6] && observed[7],"real slot replacement revokes old permission permanently; same slot preserves it and code output/root canaries/exterior record remain unchanged");
 }
 Preparation expired; expired.phase=Phase::Retiring; Check(expired.Retired(expired.deadline,false)==Status::CoherenceUnavailable && !expired.Reserved(),"deadline terminal at exactly two seconds"); Preparation callback; Check(callback.Check(now,true)==Status::CoherenceUnavailable,"callback domain closed before copy");
 auto vs=std::make_shared<ComputeCodeSnapshot>(),ps=std::make_shared<ComputeCodeSnapshot>(); vs->code={1}; ps->code={2}; std::array<std::shared_ptr<const ComputeCodeSnapshot>,2> selected{vs,ps},published{ps,vs}; const auto prior=published;
 Check(CommitGpuCodeSet(selected,published,deadline,deadline)==Status::CoherenceUnavailable && published==prior && selected[0]==vs,"deadline preserves both stages"); selected[1].reset(); Check(CommitGpuCodeSet(selected,published,now,deadline)==Status::InvalidRange && published==prior,"missing PS preserves VS/PS set"); selected[1]=ps; Check(CommitGpuCodeSet(selected,published,now,deadline)==Status::Ready && published[0]==vs && published[1]==ps && !selected[0] && !selected[1],"atomic owned VS/PS publication");
 { auto gs=std::make_shared<ComputeCodeSnapshot>(); std::array<std::shared_ptr<const ComputeCodeSnapshot>,3> merged{vs,ps,{}},draw{vs,ps,vs};
   const auto before=draw;
   Check(CommitGpuCodeSet(merged,draw,now,deadline)==Status::InvalidRange && draw==before,"missing GS preserves all published stages");
   merged[2]=gs;
   Check(CommitGpuCodeSet(merged,draw,now,deadline)==Status::Ready && draw[0]==vs && draw[1]==ps && draw[2]==gs,"atomic owned ES/PS/GS publication"); }
 const auto disjoint=TextureCache::GpuCodeFootprintDisjoint; Check(disjoint({0x10000,0x4000},{0x14000,0x4000}) && !disjoint({0x10000,0x4000},{0x13fff,4}) && !disjoint({0x10000,0x4000},{UINT64_MAX-1,4}),"actual footprint proof includes overflow and adjacent extents");
 ImageInfo presented{}; presented.data={0x5093f0000,0x1fe0000}; presented.resources={1,1};
 const auto video_out_footprint=TextureCache::GuestVideoOutColorFootprint;
 Check(video_out_footprint(presented,presented.data) && !video_out_footprint(presented,{}) &&
       !video_out_footprint(presented,{presented.data.address,presented.data.size-0x4000}),"clean VideoOut reuse requires the exact color footprint");
 presented.metadata.compression=VideoOutCompression::Dcc256_256_0;
 Check(!video_out_footprint(presented,presented.data),"compressed VideoOut remains outside color target admission");
 presented.metadata.compression=VideoOutCompression::Uncompressed; presented.samples=2;
 Check(!video_out_footprint(presented,presented.data),"multisampled color targets cannot retire the presentation image");
 int64_t physical=0; Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x4000,0x4000,3,&physical)==0,"capture backing"); void* view=nullptr; void* alias=nullptr;
 Check(VM::KernelMapDirectMemory(&view,0x4000,0xf2,0,physical,0x4000)==0 && VM::KernelMapDirectMemory(&alias,0x4000,0xf2,0,physical,0x4000)==0,"GPU_READ aliases with no CPU_READ");
 const auto address=reinterpret_cast<uint64_t>(view)+0x100,writer_address=reinterpret_cast<uint64_t>(alias)+0x100;
 std::array<uint32_t,8> initial{1,2,3,4,5,6,7,8}; Check(VM::TryWriteBacking(address,initial.data(),sizeof(initial)),"canonical GPU code initialization");
 VM::DirectCpuLease lease; std::array<uint32_t,8> unchanged{}; unchanged.fill(0xfeedface); VM::DirectCpuSrtReadSet srt;
 Check(VM::AcquireDirectCpuReadSpan(address,sizeof(initial),lease)==Status::AccessDenied,"CPU_READ absence denies code snapshot acquisition");
 Check(VM::AcquireDirectCpuPm4ReadSpan(address,sizeof(initial),lease)==Status::Ready,"CPU_WRITE admits PM4 acquisition without a CPU copy"); lease=VM::DirectCpuLease{};
 VM::GpuCodeRefusal srt_diagnostic{}; auto* prior_srt_record=VM::g_gpu_code_refusal;
 {
  VM::GpuCodeRefusalScope scope(srt_diagnostic);
  Check(!srt.Read(address,unchanged) && srt.Status()==Status::AccessDenied,"CPU_READ absence denies SRT read");
  Check(srt_diagnostic.site && std::strcmp(srt_diagnostic.site,"compute.srt.logical_cpu_read")==0 && srt_diagnostic.status==Status::AccessDenied && srt_diagnostic.fields && std::strcmp(srt_diagnostic.fields,"address,width,logical_start,logical_size,protection,physical_offset,access,required_right,none,none")==0 && srt_diagnostic.details==std::array<uint64_t,10>{address,sizeof(initial),address,sizeof(initial),0xf2,uint64_t(physical)+0x100,uint64_t(VM::DirectCpuAccess::SrtReadSpan),1,0,0},"SRT denial records exact clipped logical CPU_READ guard and scalar provenance");
  const auto first=srt_diagnostic; VM::GpuCodeRefuse("later", "none",{},nullptr,nullptr,Status::InvalidRange);
  Check(!srt.Read(writer_address,unchanged) && srt.Status()==Status::AccessDenied && srt_diagnostic.site==first.site && srt_diagnostic.fields==first.fields && srt_diagnostic.details==first.details && srt_diagnostic.status==first.status,"failed read set and first diagnostic remain sticky");
 }
 Check(VM::g_gpu_code_refusal==prior_srt_record,"SRT diagnostic restores exterior TLS binding");
 Check(std::all_of(unchanged.begin(),unchanged.end(),[](auto word){return word==0xfeedface;}),"denied SRT read preserves all eight canaries");
 void* gpu_only_view=nullptr; Check(VM::KernelMapDirectMemory(&gpu_only_view,0x4000,0x10,0,physical,0x4000)==0,"local GPU-only return-cell alias"); const auto gpu_only_base=reinterpret_cast<uint64_t>(gpu_only_view);
 Check(gpu_only_base && gpu_only_base<=UINT64_MAX-0x4000 && (gpu_only_base&0x3fff)==0 && Common::GuestMemory::Valid(gpu_only_base,0x4000),"owned GPU-only alias bounds"); const auto gpu_only=gpu_only_base+0x100;
 void* gpu_start=nullptr; void* gpu_end=nullptr; int gpu_prot=0;
 Check(VM::KernelQueryMemoryProtection(reinterpret_cast<void*>(gpu_only),&gpu_start,&gpu_end,&gpu_prot)==0 && reinterpret_cast<uint64_t>(gpu_start)<=gpu_only && reinterpret_cast<uint64_t>(gpu_end)>=gpu_only+8 && (gpu_prot&3)==0 && (gpu_prot&0x10)!=0,"local GPU-only alias covers return cell without CPU rights");
 EngineRegressions(linker,gpu_only);
 Check(VM::KernelMunmap(gpu_only_base,0x4000)==0,"local GPU-only alias released before capture");
 Check(VM::KernelQueryMemoryProtection(gpu_only_view,&gpu_start,&gpu_end,&gpu_prot)==Libs::LibKernel::KERNEL_ERROR_EACCES,"local GPU-only alias absent before Font/Audio/capture");
 FontGenerateNumericRegression(linker);
 AudioReportRegression();
 AudioBackendCase();
 const auto flags=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-capture-flags"); Check(flags,"participant flags"); std::array<uint64_t,2> zero{}; std::memcpy(Common::GuestMemory::Pointer<void>(flags,sizeof(zero)),zero.data(),sizeof(zero)); Check(std::memcmp(Common::GuestMemory::Pointer<const void>(flags,sizeof(zero)),zero.data(),sizeof(zero))==0,"participant flag initialization");
 Code writer; writer.Mov(0,flags+8); writer.B({0x48,0xc7,0x00,1,0,0,0}); writer.Mov(2,writer_address); writer.Mov(1,0); const auto loop=writer.bytes.size(); writer.B({0xff,0xc1,0x89,0x0a}); writer.Mov(0,flags); writer.B({0x48,0x83,0x38,0,0x0f,0x84}); const auto patch=writer.bytes.size(); writer.bytes.resize(patch+4); const int32_t displacement=int32_t(loop)-int32_t(patch+4); std::memcpy(writer.bytes.data()+patch,&displacement,4); writer.B({0xc3});
 const auto attr=memory+0x1400,token_cell=memory+0x1500; const auto ai=Thunk(linker,"LibKernel::PthreadAttrInit"),ad=Thunk(linker,"LibKernel::PthreadAttrDestroy"),create=Thunk(linker,"LibKernel::PthreadCreate"),join=Thunk(linker,"LibKernel::PthreadJoin");
 Check(Returned(ai,{attr})==0 && Returned(create,{token_cell,attr,writer.Load("fixture-capture-real-writer"),0})==0,"real FEX writer creation"); const auto token=*Common::GuestMemory::Pointer<const uint64_t>(token_cell,8); Check(token,"real participant token"); const auto participant_incarnation=RendezvousGenerationForTest(token,6); Check(participant_incarnation!=0,"real participant incarnation selected before capture");
 const auto until=[&](auto predicate) { const auto limit=std::chrono::steady_clock::now()+std::chrono::seconds(2); while (!predicate()) { if (std::chrono::steady_clock::now()>=limit) return false; std::this_thread::yield(); } return true; };
 Check(until([&]{return std::atomic_ref<uint64_t>(*Common::GuestMemory::Pointer<uint64_t>(flags+8,8)).load(std::memory_order_acquire)==1;}),"real guest writer entered");
 // Same existing writer/aliases, with a CPU-only hook: no scheduler/renderer qualification.
 {
  const uint64_t root=reinterpret_cast<uint64_t>(view)+0x204,leaf=reinterpret_cast<uint64_t>(view)+0x308;
  const std::array<uint32_t,2> pointer{uint32_t(leaf),uint32_t(leaf>>32)},leaf_words{0xa1b2c3d4,0x50607080};
  Check(VM::TryWriteBacking(root,pointer.data(),sizeof(pointer)) && VM::TryWriteBacking(leaf,leaf_words.data(),sizeof(leaf_words)),"GPU SRT nested table initialized away from existing real writer cell");
  const uint64_t indirect=leaf+0x10;
  const std::array<uint32_t,5> indirect_words{4,2,10,0xfffffff9u,11};
  Check(VM::TryWriteBacking(indirect,indirect_words.data(),sizeof(indirect_words)),"initialize 20-byte indexed indirect record");
  IR::ResourcePlan plan;plan.srt_plan_complete=plan.resource_tracking_complete=true;IR::MemoryInfo info{};info.kind=IR::ResourceKind::ScalarAddress;plan.memory_info.push_back(info);
  const auto handle=[&](IR::Value low,IR::Value high) { auto& value=plan.value_storage.emplace_back(IR::ValueOpcode::GetAddressResource);value.SetArg(0,low);value.SetArg(1,high);return IR::Value(&value); };
  const auto load=[&](IR::Value at,uint32_t offset) { auto& value=plan.value_storage.emplace_back(IR::ValueOpcode::LoadAddressU32);value.SetArg(0,at);value.SetArg(1,IR::Value(offset));value.SetFlags(IR::MemoryFlags{0u,0u});return IR::Value(&value); };
  const auto table=handle(IR::Value(uint32_t(root)),IR::Value(uint32_t(root>>32))),nested=handle(load(table,0),load(table,4));plan.srt_reads.push_back({load(nested,0),0});plan.srt_reads.push_back({load(nested,4),1});IR::CompileSrtWalker(plan);
  bool coherent=false,changed_refused=false,indirect_ready=false;uint32_t held_word=0;std::exception_ptr failure;
  std::array<uint32_t,5> captured_indirect{};
  std::thread cp([&] {
   try {
    {
     VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);
     const auto ready=reads.BeginGpuReadForTest(std::chrono::steady_clock::now()+std::chrono::seconds(1));
     std::array<uint32_t,1> first{},second{};std::vector<uint32_t> flat;
     IR::SrtRuntime runtime{.userdata=&reads,.read_specialization_memory=+[](void* owner,uint64_t at,std::span<uint32_t> words) { return static_cast<VM::DirectCpuSrtReadSet*>(owner)->Read(at,words); }};
     coherent=ready==Status::Ready && reads.Read(address,first) && IR::WalkSrt(plan,runtime,flat,nullptr) && flat==std::vector<uint32_t>(leaf_words.begin(),leaf_words.end()) && reads.Read(address,second) && first==second;
     for(unsigned i=0;i<32 && coherent;++i) coherent=reads.Read(address,second) && first==second;
     { VM::GpuCodeRefusal scalar_record{};VM::GpuCodeRefusalScope scalar_scope(scalar_record);VM::DirectCpuLease scalar;coherent=coherent && VM::AcquireDirectCpu(writer_address,Access::Write32,scalar)==Status::CoherenceUnavailable; }
     indirect_ready=reads.Read(indirect,captured_indirect) && captured_indirect==indirect_words;
     coherent=coherent && reads.Seal()==Status::Ready && !record.site;held_word=first[0];
     std::array<uint32_t,1> after{0xfeedface};coherent=coherent && !reads.Read(address,after) && after[0]==0xfeedface;
    }
    {
     VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);std::array<uint32_t,1> word{};const auto changed=leaf_words[0]^1u;
     changed_refused=reads.BeginGpuReadForTest(std::chrono::steady_clock::now()+std::chrono::seconds(1))==Status::Ready && reads.Read(leaf,word) && VM::TryWriteBacking(leaf,&changed,4) && reads.Seal()==Status::CoherenceUnavailable && word[0]==leaf_words[0] && record.site && std::string_view(record.site)=="compute.srt.seal_changed";
    }
   } catch(...) { failure=std::current_exception(); }
  });cp.join();
  Check(!failure && coherent && changed_refused && VM::TryWriteBacking(leaf,leaf_words.data(),sizeof(leaf_words)),"GPU SRT real FEX exclusion, nested 4-byte-aligned reads, inverse scalar exclusion and controlled Seal mutation");
  DrawIndexArgs indexed{};
  Check(indirect_ready && !PrepareGuestIndexIndirectDraw(captured_indirect,leaf,14,0,indexed) &&
        reinterpret_cast<uint64_t>(indexed.index_addr)==leaf+20 && indexed.index_count==4 && indexed.instance_count==2 &&
        indexed.base_vertex==-7 && indexed.first_instance==11 && indexed.offset_source==DrawOffsetSource::IndirectArgs,
        "one protected GPU read captures all indexed arguments and uses an element offset within the buffer");
  Check(PrepareGuestIndexIndirectDraw(captured_indirect,leaf,13,0,indexed) &&
        PrepareGuestIndexIndirectDraw(captured_indirect,Common::GuestMemory::Domain-4,14,0,indexed) &&
        PrepareGuestIndexIndirectDraw(captured_indirect,leaf,0,0,indexed) &&
        reinterpret_cast<uint64_t>(indexed.index_addr)==leaf+20,
        "index buffer count, address domain and unset capacity are checked before changing the draw");
  captured_indirect[1]=0;
  Check(!PrepareGuestIndexIndirectDraw(captured_indirect,0,0,0,indexed) && !indexed.instance_count && !indexed.index_addr,
        "zero instances keep the captured zero and do not require an index buffer");
  captured_indirect[0]=0; captured_indirect[1]=2;
  Check(!PrepareGuestIndexIndirectDraw(captured_indirect,0,0,0,indexed) && indexed.instance_count==2 && !indexed.index_count && !indexed.index_addr,
        "zero indices still preserve the captured instance count");
  uint32_t resumed=held_word;Check(until([&] { return VM::TryReadBacking(address,&resumed,4) && resumed!=held_word; }),"same FEX writer resumes after GPU SRT authority and owners release");
  void* cpu_only=nullptr;Check(VM::KernelMapDirectMemory(&cpu_only,0x4000,2,0,physical,0x4000)==0,"GPU SRT negative alias CPU_WRITE without GPU_READ");
  bool denied=false,overlap=false;auto apr=Libs::LibAmpr::Ampr::AprRetainWritesForTest({{writer_address,4}});
  std::thread negative([&] {
   try {
    {
     VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);
     std::array<uint32_t,5> words{};words.fill(0xfeedface);const auto before=words;
     denied=reads.BeginGpuReadForTest(std::chrono::steady_clock::now()+std::chrono::seconds(1))==Status::Ready &&
            !reads.Read(reinterpret_cast<uint64_t>(cpu_only)+(indirect-reinterpret_cast<uint64_t>(view)),words) &&
            reads.Status()==Status::AccessDenied && words==before &&
            record.site && std::string_view(record.site)=="compute.srt.logical_gpu_read";
    }
    {
     VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);std::array<uint32_t,1> word{0xfeedface};
     overlap=reads.BeginGpuReadForTest(std::chrono::steady_clock::now()+std::chrono::seconds(1))==Status::Ready && !reads.Read(address,word) && reads.Status()==Status::UnsupportedDomain && word[0]==0xfeedface && record.site && std::string_view(record.site)=="allows.overlap";
    }
   } catch(...) { failure=std::current_exception(); }
  });negative.join();apr.reset();
  Check(!failure && denied && overlap && VM::KernelMunmap(reinterpret_cast<uint64_t>(cpu_only),0x4000)==0,"GPU SRT logical rights and APR alias overlap deny with actual final sites and untouched output");
  { VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);const auto hole=reinterpret_cast<uint64_t>(cpu_only)+0x100;
   IR::ResourcePlan walk;walk.srt_plan_complete=walk.resource_tracking_complete=true;walk.memory_info.push_back(info);
   const auto address_load=[&](IR::ResourcePlan& target,uint64_t at) { auto& resource=target.value_storage.emplace_back(IR::ValueOpcode::GetAddressResource);resource.SetArg(0,IR::Value(uint32_t(at)));resource.SetArg(1,IR::Value(uint32_t(at>>32)));auto& value=target.value_storage.emplace_back(IR::ValueOpcode::LoadAddressU32);value.SetArg(0,IR::Value(&resource));value.SetArg(1,IR::Value(0u));value.SetFlags(IR::MemoryFlags{0u,0u});return IR::Value(&value); };
   walk.srt_reads.push_back({address_load(walk,0x30),0});walk.srt_reads.push_back({address_load(walk,hole),1});IR::CompileSrtWalker(walk);
   VM::DirectCpuSrtReadSet reads,table;std::vector<uint32_t> flat;std::array<uint32_t,1> word{0xfeedface};
   IR::SrtRuntime runtime{.userdata=&reads,.read_specialization_memory=+[](void* owner,uint64_t at,std::span<uint32_t> words) { return static_cast<VM::DirectCpuSrtReadSet*>(owner)->Read(at,words); }};
   Check(IR::WalkSrt(walk,runtime,flat,nullptr) && flat==std::vector<uint32_t>{0,0} && reads.Status()==Status::Ready && reads.Seal()==Status::Ready,"unmapped SRT walker loads read zero like the native fault path, and the set still seals");
   bool gpu_strict=false;std::thread gpu([&] { VM::DirectCpuSrtReadSet set;std::array<uint32_t,1> held{0xfeedface};gpu_strict=set.BeginGpuReadForTest(std::chrono::steady_clock::now()+std::chrono::seconds(1))==Status::Ready && !set.Read(hole,held) && set.Status()==Status::InvalidRange && held[0]==0xfeedface; });gpu.join();
   Check(!table.Read(0x30,word) && table.Status()==Status::InvalidRange && word[0]==0xfeedface && gpu_strict,"a one-dword table read of the same hole stays refused, on the CPU and GPU read sets");
  // A word captured and sealed in a draw's frozen SRT copy wins over a later unmapping; the copy is thread-local.
  bool frozen_kept=false;std::thread frozen([&] {
   void* page=nullptr;if(VM::KernelMapDirectMemory(&page,0x4000,0x32,0,physical,0x4000)!=0) return;
   const uint64_t at=reinterpret_cast<uint64_t>(page)+0x308;
   IR::ResourcePlan captured;captured.srt_plan_complete=captured.resource_tracking_complete=true;captured.memory_info.push_back(info);captured.srt_reads.push_back({address_load(captured,at),0});IR::CompileSrtWalker(captured);
   ClearFrozenGuestSrt();BeginFrozenGuestSrt(&captured,0,{});std::array<uint32_t,1> copy{};bool sealed=false;
   { VM::DirectCpuSrtReadSet set;sealed=set.BeginGpuReadForTest(std::chrono::steady_clock::now()+std::chrono::seconds(1))==Status::Ready && ReadFrozenGuestSrt(&set,at,copy) && set.Seal()==Status::Ready && copy[0]==leaf_words[0]; }
   const bool unmapped=VM::KernelMunmap(reinterpret_cast<uint64_t>(page),0x4000)==0;
   VM::DirectCpuSrtReadSet resumed;std::vector<uint32_t> served,fresh;
   IR::SrtRuntime strict{.userdata=&resumed,.read_specialization_memory=+[](void* owner,uint64_t address,std::span<uint32_t> words) { return static_cast<VM::DirectCpuSrtReadSet*>(owner)->Read(address,words); }};
   const bool kept=IR::WalkSrt(captured,strict,served,nullptr) && served==std::vector<uint32_t>{leaf_words[0]};
   ClearFrozenGuestSrt();
   frozen_kept=sealed && unmapped && kept && IR::WalkSrt(captured,strict,fresh,nullptr) && fresh==std::vector<uint32_t>{0} && resumed.Status()==Status::Ready;
  });frozen.join();
  Check(frozen_kept,"a frozen SRT word captured and sealed before an unmapping is still served; only an uncaptured hole reads zero"); }
  // A GPU-only vertex table (CPU_WRITE and GPU rights, no CPU_READ): the CPU read set is denied, the GPU one reads it.
  void* gpu_only=nullptr;Check(VM::KernelMapDirectMemory(&gpu_only,0x4000,0x32,0,physical,0x4000)==0,"vertex table alias with GPU rights and CPU_WRITE but no CPU_READ");
  auto pm4_neighbor=VM::RetainDirectPm4Root(root,pointer.size());
  Check(bool(pm4_neighbor),"retain PM4 words on the GPU-only vertex table page via another view");
  bool table_cpu_denied=false,table_gpu_read=false,pm4_overlap_refused=false,srt_cpu_denied=false,srt_frozen=false;
  std::thread table_reader([&] {
   try {
    const uint64_t at=reinterpret_cast<uint64_t>(gpu_only)+0x308;
    { VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);std::array<uint32_t,2> words{0xfeedface,0xfeedface};
     table_cpu_denied=!reads.Read(at,words) && reads.Status()==Status::AccessDenied && words[0]==0xfeedface && record.site && std::string_view(record.site)=="compute.srt.logical_cpu_read"; }
    { VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);std::array<uint32_t,2> words{};
     table_gpu_read=reads.BeginGpuReadForTest(std::chrono::steady_clock::now()+std::chrono::seconds(1))==Status::Ready && reads.Read(at,words) && words==leaf_words && reads.Seal()==Status::Ready && !record.site; }
    { VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);std::array<uint32_t,2> words{0xfeedface,0xfeedface};const auto before=words;
     const uint64_t overlap=reinterpret_cast<uint64_t>(gpu_only)+(root-reinterpret_cast<uint64_t>(view));
     pm4_overlap_refused=reads.BeginGpuReadForTest(std::chrono::steady_clock::now()+std::chrono::seconds(1))==Status::Ready && !reads.Read(overlap,words) && reads.Status()==Status::CoherenceUnavailable && words==before && record.site && std::string_view(record.site)=="compute.srt.pm4_overlap_physical"; }
    // A draw's SRT replay: the CPU set keeps nothing; the GPU set freezes the words, and the copy serves only the reads it contains.
    // Each copy belongs to one stage plan and lookup context (shader base, user data) and is served only to it.
    ClearFrozenGuestSrt();
    static int vs_plan=0,ps_plan=0;const std::array<uint32_t,1> user{7},other_user{8};
    { VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);std::array<uint32_t,2> words{0xfeedface,0xfeedface};BeginFrozenGuestSrt(&vs_plan,0x100,user);
     srt_cpu_denied=!ReadFrozenGuestSrt(&reads,at,words) && reads.Status()==Status::AccessDenied && words[0]==0xfeedface && !ServeFrozenGuestSrt(&vs_plan,0x100,user,at,words); }
    { VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);std::array<uint32_t,2> words{},served{},outside{0xfeedface,0xfeedface};std::array<uint32_t,1> second{};
     BeginFrozenGuestSrt(&vs_plan,0x100,user);
     srt_frozen=reads.BeginGpuReadForTest(std::chrono::steady_clock::now()+std::chrono::seconds(1))==Status::Ready && ReadFrozenGuestSrt(&reads,at,words) && reads.Seal()==Status::Ready && !record.site
      && ServeFrozenGuestSrt(&vs_plan,0x100,user,at,served) && served==leaf_words && ServeFrozenGuestSrt(&vs_plan,0x100,user,at+4,second) && second[0]==leaf_words[1] && !ServeFrozenGuestSrt(&vs_plan,0x100,user,at+4,outside) && outside[0]==0xfeedface
      && !ServeFrozenGuestSrt(&ps_plan,0x100,user,at,outside) && !ServeFrozenGuestSrt(&vs_plan,0x200,user,at,outside) && !ServeFrozenGuestSrt(&vs_plan,0x100,other_user,at,outside) && outside[0]==0xfeedface;
     // The other stage's copy holds its own words only; reopening a plan's copy drops its earlier words.
     BeginFrozenGuestSrt(&ps_plan,0x100,user);
     srt_frozen=srt_frozen && !ServeFrozenGuestSrt(&ps_plan,0x100,user,at,outside) && ServeFrozenGuestSrt(&vs_plan,0x100,user,at,served) && served==leaf_words;
     BeginFrozenGuestSrt(&vs_plan,0x100,user);
     srt_frozen=srt_frozen && !ServeFrozenGuestSrt(&vs_plan,0x100,user,at,outside) && outside[0]==0xfeedface;
     ClearFrozenGuestSrt();srt_frozen=srt_frozen && !ServeFrozenGuestSrt(&vs_plan,0x100,user,at,served); }
   } catch(...) { failure=std::current_exception(); }
  });table_reader.join();
  Check(!failure && srt_cpu_denied && srt_frozen,"GPU-only SRT: CPU read set keeps nothing, GPU replay freezes the words, each copy serves only its own plan and context, contained reads only, and clears");
  Oracle("GPU_ONLY_SRT_FROZEN_READ_PASS");
  pm4_neighbor.reset();
  Check(!failure && table_cpu_denied && table_gpu_read && pm4_overlap_refused && VM::KernelMunmap(reinterpret_cast<uint64_t>(gpu_only),0x4000)==0,"GPU-only vertex table: sealed disjoint bytes on a retained PM4 page, denied exact physical overlap through the alias");
  Oracle("GPU_ONLY_VERTEX_TABLE_READ_PASS");
  static bool expired=false,yielded=false;expired=yielded=false;
  const bool epoch_held=TryExclusiveEpochForTest(+[] {
   std::thread contender([] {
    {
     VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);
     const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(1);
     const auto status=reads.BeginGpuReadForTest(deadline,true);std::array<uint32_t,1> word{0xfeedface};
     yielded=status==Status::RetryAuthority && std::chrono::steady_clock::now()<deadline && !reads.Read(0,word) && word[0]==0xfeedface && record.site && std::string_view(record.site)=="authority.retry.epoch_try";
    }
    VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
    const auto status=reads.BeginGpuReadForTest(deadline);std::array<uint32_t,1> word{0xfeedface};
    expired=status==Status::RetryAuthority && std::chrono::steady_clock::now()>=deadline && !reads.Read(0,word) && word[0]==0xfeedface && record.site && std::string_view(record.site)=="authority.retry.epoch_try";
   });contender.join();
  });Check(epoch_held && expired,"GPU SRT AcquireUntil uses one deadline under real held epoch, output unchanged");
  Check(yielded,"compute SRT returns RetryAuthority before its deadline without copying under a held epoch");
  bool recovered=false;std::thread recovery([&] {
   VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);std::array<uint32_t,1> word{0xfeedface};
   recovered=reads.BeginGpuReadForTest(std::chrono::steady_clock::now()+std::chrono::seconds(1))==Status::Ready && !record.site && !reads.Read(0,word) && reads.Status()==Status::InvalidRange && word[0]==0xfeedface;
  });recovery.join();Check(recovered,"GPU SRT reacquires after epoch release without a prior failed attempt diagnostic");
  std::printf("GPU_SRT_CPU_SCOPE authority_copy_nested_Seal=EXERCISED scheduler_renderer_retirement=NOT_RUN successful_retry_same_call=NOT_PROVEN\n");
 }
 uint64_t generation=0; Check(VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"selected VM generation"); VM::GpuCodeIdentity identity; std::vector<uint32_t> payload(8,0xfeedface);
 VM::GpuCodeRefusal capture_diagnostic{}; bool capture_held=false,capture_tls_restored=false;
 const auto same_identity=[](const auto& left,const auto& right) {
  if(left.domain!=right.domain || left.vm_generation!=right.vm_generation || left.storage_address!=right.storage_address || left.storage_size!=right.storage_size || left.direct.has_value()!=right.direct.has_value()) return false;
  if(!left.direct) return true;
  const auto& a=*left.direct;const auto& b=*right.direct;
  return a.physical==b.physical && a.storage_physical==b.storage_physical && a.backing==b.backing && !a.backing.owner_before(b.backing) && !b.backing.owner_before(a.backing) && a.mappings==b.mappings && a.allocations==b.allocations;
 };
 bool capture_checks_ok=true;
 const auto capture=[&](uint64_t selected_generation,bool participant=true,uint64_t source=0,VM::GpuCodeRoute route=VM::GpuCodeRoute::DirectOnly,bool with_record=true,bool defer_checks=false,std::span<const std::shared_ptr<const VM::DirectCpuRecord>> retained={}) {
  const auto verify=[&](bool passed,const char* message) { capture_checks_ok=passed && capture_checks_ok;if(!defer_checks) Check(passed,message); };
  const auto capture_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(1);
  VM::GpuCodeScratch scratch; const auto prepared=scratch.Prepare(); verify(prepared==Status::Ready,"scratch reserved before E/R/G"); if(prepared!=Status::Ready) return prepared; const auto before=payload; const auto before_identity=identity; auto result=Status::InvalidRange;
  std::atomic<bool> exited{false};
  std::thread cp([&] {
   auto* const initial_binding=VM::g_gpu_code_refusal;
   try {
   verify(!initial_binding,"CP diagnostic TLS initially unbound");
   VM::GpuCodeRefusal outer{},inner{};
   {
    VM::GpuCodeRefusalScope outer_scope(outer); VM::GpuCodeRefusalInvocation outer_invocation;
    verify(VM::g_gpu_code_refusal==&outer && outer.claimed,"outer invocation claims its binding");
    { VM::GpuCodeRefusalInvocation unbound_reentry; verify(!VM::g_gpu_code_refusal,"shared unbound reentry masks compute diagnostic"); VM::GpuCodeRefuse("fixture.masked"); }
    verify(VM::g_gpu_code_refusal==&outer && !outer.site,"unbound reentry restores untouched outer");
    {
     VM::GpuCodeRefusalScope inner_scope(inner); VM::GpuCodeRefusalInvocation inner_invocation;
     verify(VM::g_gpu_code_refusal==&inner && inner.claimed,"fresh nested binding owns its invocation");
     VM::GpuCodeRefuse("fixture.inner","value",{7}); VM::GpuCodeRefuse("fixture.later","value",{9});
     verify(inner.site && std::strcmp(inner.site,"fixture.inner")==0 && inner.details[0]==7 && !outer.site,"first refusal and details remain local to inner record");
    }
    verify(VM::g_gpu_code_refusal==&outer && outer.claimed && !inner.claimed && !outer.site,"nested scope restores outer binding and claim");
   }
   verify(VM::g_gpu_code_refusal==initial_binding && !outer.claimed,"outer scope restores initial CP binding");
   uint64_t pending_departure=0;
   for (;;) {
    const auto released=participant ? RendezvousGenerationForTest(token,2) : 0,departed=participant ? RendezvousGenerationForTest(token,3) : 0; if (released && departed<released) pending_departure=released;
    VM::GpuCodeRefusal attempt{}; bool held=false;
    {
     std::optional<VM::GpuCodeRefusalScope> diagnostic_scope; if(with_record) diagnostic_scope.emplace(attempt);
     verify((with_record ? VM::g_gpu_code_refusal==&attempt : VM::g_gpu_code_refusal==initial_binding) && !attempt.site && !attempt.claimed && attempt.metadata==VM::GpuCodeRefusal::Metadata::NotExercised,"each attempt starts with fresh Direct-only diagnostic on same CP");
     GpuCodeAuthority authority; result=authority.TryAcquire(capture_deadline); if (result==Status::Ready) {
      held=authority.Held(); verify(!participant || held,"capture uses real held authority");
      if (participant) { const auto request=RendezvousGenerationForTest(token,0),ack=RendezvousGenerationForTest(token,1);
       verify(held && ack && (request&ack)==ack && RendezvousGenerationForTest(token,5)>0 && RendezvousGenerationForTest(token,6)==participant_incarnation,"real participant request ACK delivery and selected incarnation");
       verify(!pending_departure || RendezvousGenerationForTest(token,3)>=pending_departure,"next capture cannot overtake previous participant departure"); }
      result=VM::CaptureDirectGpuCode(authority,source ? source : address,payload,selected_generation,identity,scratch,route,retained);
      if (result==Status::Ready && participant) { std::array<uint32_t,8> paused{}; verify(VM::TryReadBacking(address,paused.data(),sizeof(paused)) && std::equal(paused.begin(),paused.end(),payload.begin()),"owned code equals ACK-stopped participant backing"); }
     }
    }
    capture_tls_restored=VM::g_gpu_code_refusal==initial_binding;
    verify(capture_tls_restored && !attempt.claimed,"same CP restores binding after full authority release on every result");
    capture_diagnostic=attempt; capture_held=held;
    { VM::GpuCodeRefusal fresh{}; VM::GpuCodeRefusalScope fresh_scope(fresh); verify(!fresh.site && !fresh.literal && !fresh.inventory_branch && fresh.metadata==VM::GpuCodeRefusal::Metadata::NotExercised,"later scope on same CP contains no previous refusal"); }
    verify(VM::g_gpu_code_refusal==initial_binding,"fresh scope also restores initial CP binding");
    if (result!=Status::RetryAuthority) break;
    verify(payload==before && same_identity(identity,before_identity),"retry preserves whole previous output after full authority release");
    if (std::chrono::steady_clock::now()>=capture_deadline) break;
    std::this_thread::yield();
   }
   } catch(...) { capture_checks_ok=false;result=Status::CoherenceUnavailable; }
   capture_tls_restored=VM::g_gpu_code_refusal==initial_binding;
   verify(capture_tls_restored,"same CP restores TLS on normal and recoverable exception exits");
   { VM::GpuCodeRefusal fresh{};VM::GpuCodeRefusalScope fresh_scope(fresh);verify(!fresh.site && !fresh.claimed,"same CP fresh scope after full unwind has no prior refusal"); }
   verify(VM::g_gpu_code_refusal==initial_binding,"same CP final fresh scope restores initial TLS before exit");
   exited.store(true,std::memory_order_release);
  });
  while(!exited.load(std::memory_order_acquire) && std::chrono::steady_clock::now()<capture_deadline) std::this_thread::yield();
  if(!exited.load(std::memory_order_acquire)) { std::fprintf(stderr,"GPU_CODE_CP_EXIT_TIMEOUT cleanup=NOT_COMPLETED\n");std::_Exit(12); }
  cp.join();return result;
 };
 const auto apr_payload=payload; const auto apr_identity=identity;
 auto apr=Libs::LibAmpr::Ampr::AprRetainWritesForTest({{writer_address,sizeof(initial)}});
 Check(capture(generation)==Status::UnsupportedDomain && capture_held && capture_tls_restored && capture_diagnostic.site && std::strcmp(capture_diagnostic.site,"allows.overlap")==0 && capture_diagnostic.metadata==VM::GpuCodeRefusal::Metadata::NotExercised && payload==apr_payload && same_identity(identity,apr_identity),"synthetic APR retained range refuses under real held authority without changing payload or any identity field");
 const auto refused_diagnostic=capture_diagnostic;
 Check(refused_diagnostic.details[0]==reinterpret_cast<uint64_t>(alias) && refused_diagnostic.details[1]==Libs::Graphics::TRACKER_PAGE_SIZE && refused_diagnostic.details[2]==writer_address && refused_diagnostic.details[3]==sizeof(initial) && refused_diagnostic.details[0]<writer_address+sizeof(initial) && writer_address<refused_diagnostic.details[0]+refused_diagnostic.details[1],"Allows records traversed alias page and exact retained APR interval with actual overlap");
 apr.reset();
 Check(capture(generation)==Status::Ready && capture_held && capture_tls_restored && !capture_diagnostic.site && !capture_diagnostic.literal && !capture_diagnostic.inventory_branch && capture_diagnostic.metadata==VM::GpuCodeRefusal::Metadata::NotExercised && refused_diagnostic.site && std::strcmp(refused_diagnostic.site,"allows.overlap")==0 && identity.direct && identity.direct->backing && identity.vm_generation==generation && identity.direct->mappings.size()==2,"GPU_READ capture owns both mapping identities with fresh diagnostic; refusal remains owned evidence"); const auto owned=payload; uint32_t later=owned[0]; Check(until([&]{return VM::TryReadBacking(address,&later,4) && later!=owned[0];}) && payload==owned,"captured code stays immutable after writer resumes");
 const uint64_t stop=1; std::atomic_ref<uint64_t>(*Common::GuestMemory::Pointer<uint64_t>(flags,8)).store(stop,std::memory_order_release); Check(std::atomic_ref<uint64_t>(*Common::GuestMemory::Pointer<uint64_t>(flags,8)).load(std::memory_order_acquire)==stop && Returned(join,{token,token_cell+8})==0 && Returned(ad,{attr})==0,"real participant joined before fixture teardown");
 {
  constexpr uint64_t page=Libs::Graphics::TRACKER_PAGE_SIZE;
  const auto saved_payload=payload;
  const auto saved_identity=identity;
  int64_t outputs=0;
  void* output_view=nullptr;
  Check(VM::KernelAllocateDirectMemory(0,0x200000000,2*page,page,3,&outputs)==0 &&
        VM::KernelMapDirectMemory(&output_view,2*page,0xf2,0,outputs,page)==0,"map two exact output writer pages");
  const auto base=reinterpret_cast<uint64_t>(output_view);
  Check(VM::KernelMprotect(reinterpret_cast<void*>(base+page),page,0x30)==0,"remove the second writer page CPU rights");
  const std::array requests{VM::DirectGpuResourceRequest{base,page,VM::DirectGpuResourceAccess::Write},
                            VM::DirectGpuResourceRequest{base+page,page,VM::DirectGpuResourceAccess::Write}};
  {
   VM::DirectGpuResourceBatch owner;
   Check(VM::AcquireDirectGpuResourceBatch(requests,owner)==Status::Ready,"reserve both outputs");
   const std::array writers{owner.RetainWriter(base,page,true),owner.RetainWriter(base+page,page,true)};
   Check(owner.ReadbackCpuAccess(base,page) && std::strcmp(owner.ReadbackCpuAccess(base,page),"_cpu_access_possible")==0 &&
         owner.ReadbackCpuAccess(base+page,page) && std::strcmp(owner.ReadbackCpuAccess(base+page,page),"_no_cpu_access")==0 &&
         owner.ReadbackCpuAccess(base,2*page)==nullptr,"classify pinned CPU rights without inferring access across leases");
   Check(writers[0] && writers[1] && VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"pin both exact writers outside capture authority");
   const auto route=VM::GpuCodeRoute::Compute;
   Check(capture(generation,false,address,route)==Status::CoherenceUnavailable &&
         capture(generation,false,address,route,true,false,std::span(writers).first(1))==Status::CoherenceUnavailable &&
         capture_diagnostic.site && std::string_view(capture_diagnostic.site)=="capture.reservation" &&
         capture(generation,false,address,route,true,false,writers)==Status::Ready && !capture_diagnostic.site,
         "disjoint capture may use only explicitly pinned writer records");
   std::array<uint32_t,8> expected{};
   Check(VM::TryReadBacking(address,expected.data(),sizeof(expected)) && std::ranges::equal(payload,expected),
         "the disjoint capture returns the original shader bytes");
   const auto prior_payload=payload;
   const auto prior_identity=identity;
   Check(capture(generation,false,base+0x100,route,true,false,writers)==Status::CoherenceUnavailable &&
         capture_diagnostic.site && std::string_view(capture_diagnostic.site)=="capture.reservation" &&
         payload==prior_payload && same_identity(identity,prior_identity),
         "capture overlapping a pinned writer leaves output and identity intact");
  }
  {
   VM::DirectGpuResourceBatch owner;
   Check(VM::AcquireDirectGpuResourceBatch(std::span(requests).first(1),owner)==Status::Ready,"reserve one exact output");
   const std::array writer{owner.RetainWriter(base,page,true)};
   const auto route=VM::GpuCodeRoute::Compute;
   Check(writer.front() && capture(generation,false,address,route,true,false,writer)==Status::Ready &&
         !capture_diagnostic.site,"capture disjoint code with the sole live writer pinned");
   const auto prior_payload=payload;
   const auto prior_identity=identity;
   Check(capture(generation,false,base+0x100,route,true,false,writer)==Status::CoherenceUnavailable &&
         capture_diagnostic.site && std::string_view(capture_diagnostic.site)=="capture.reservation" &&
         payload==prior_payload && same_identity(identity,prior_identity),
         "refuse overlap with the sole live writer without changing capture output");
  }
  Check(VM::KernelMunmap(base,2*page)==0 && VM::KernelReleaseDirectMemory(outputs,2*page)==0 &&
        VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"release both writers after capture authority has exited");
  payload=saved_payload;
  identity=saved_identity;
 }
 // One Private cycle; all checks in its setup/capture path are deferred until complete cleanup.
 {
  uint64_t private_code=0,private_generation=0;std::array<bool,5> observed{};bool cleaned=false;
  VM::GpuCodeIdentity saved_identity=identity;const auto saved_payload=payload;
  std::shared_ptr<const void> metadata_owner;ShaderMappedData metadata{};
  decltype(apr) private_apr;
  capture_checks_ok=true;
  try {
   private_code=VM::AllocateProgramMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-capture-private");
   if(private_code && Common::GuestMemory::Valid(private_code,0x4000) && !(private_code&0x3fff)) {
    const uint64_t source=private_code+0x100;
    std::memcpy(Common::GuestMemory::Pointer<void>(source,sizeof(initial)),initial.data(),sizeof(initial));
    ShaderInit();metadata.type=Prospero::ShaderBinaryType::kCs;metadata.code_size_bytes=sizeof(initial);ShaderMapUserData(source,metadata);metadata=ShaderGetMappedMetadata(source,&metadata_owner);
    const auto certify=[&] { int result=-1;const auto* error=VM::MprotectElf(private_code,0x4000,0x11,GuestCodeOrThunkForTest,&result,nullptr,0);return !error && result==0; };
    if(metadata_owner && metadata.type==Prospero::ShaderBinaryType::kCs && !GuestCodeOrThunkForTest(private_code,0x4000) && certify() && VM::TryGpuCodeVmGeneration(private_generation)==Status::Ready) {
     // Start from an owned Direct identity to exercise complete cross-alternative publication.
     observed[0]=capture(private_generation,false,source,VM::GpuCodeRoute::Compute,true,true)==Status::Ready && capture_held && capture_tls_restored && !capture_diagnostic.site && payload==std::vector<uint32_t>(initial.begin(),initial.end()) && identity.domain==Common::GuestMemory::base && identity.vm_generation==private_generation && identity.storage_address==private_code && identity.storage_size==0x4000 && !identity.direct;
     const auto private_payload=payload;const auto private_identity=identity;
     private_apr=Libs::LibAmpr::Ampr::AprRetainWritesForTest({{source,sizeof(initial)}});
     observed[1]=private_apr && capture(private_generation,false,source,VM::GpuCodeRoute::Compute,true,true)==Status::UnsupportedDomain && capture_held && capture_tls_restored && capture_diagnostic.site && std::strcmp(capture_diagnostic.site,"allows.overlap")==0 && payload==private_payload && same_identity(identity,private_identity);
     private_apr.reset();
     void* begin=nullptr;void* end=nullptr;int prot=0;uint64_t after=0;
     const bool invalidated=VM::ProtectGuestHostMemory(private_code,0x4000,Common::VirtualMemory::Mode::ReadWrite);
     observed[2]=invalidated && VM::TryGpuCodeVmGeneration(after)==Status::Ready && after==private_generation && VM::KernelQueryMemoryProtection(reinterpret_cast<void*>(source),&begin,&end,&prot)==0 && prot==0x11 && reinterpret_cast<uint64_t>(begin)<=source && reinterpret_cast<uint64_t>(end)>=source+sizeof(initial) && capture(private_generation,false,source,VM::GpuCodeRoute::Compute,true,true)==Status::CoherenceUnavailable && capture_held && capture_tls_restored && payload==private_payload && same_identity(identity,private_identity);
     if(certify() && VM::TryGpuCodeVmGeneration(private_generation)==Status::Ready) {
      observed[3]=capture(private_generation,false,source,VM::GpuCodeRoute::DirectOnly,true,true)==Status::Ready && capture_held && capture_tls_restored && !capture_diagnostic.site && payload==private_payload && !identity.direct && identity.domain==Common::GuestMemory::base && identity.vm_generation==private_generation && identity.storage_address==private_code && identity.storage_size==0x4000;
      observed[4]=capture(private_generation,false,source,VM::GpuCodeRoute::Compute,false,true)==Status::Ready && capture_held && capture_tls_restored && !capture_diagnostic.site && payload==private_payload && !identity.direct && identity.domain==Common::GuestMemory::base && identity.vm_generation==private_generation && identity.storage_address==private_code && identity.storage_size==0x4000;
     }
    }
   }
  } catch(...) { capture_checks_ok=false; }
  private_apr.reset();metadata_owner.reset();metadata={};ShaderResetForTest();identity={};identity.Swap(saved_identity);payload=saved_payload;
  cleaned=!private_code || VM::FreeGuestMemory(private_code,0x4000);
  Check(cleaned && capture_checks_ok,"Private CP exited before join, TLS restored and all APR/metadata/scratch/allocation resources cleaned before checks");
  Check(observed[0],"real Code/Private MprotectElf0x11 captures exact owned words and virtual identity under Held authority");
  Check(observed[1],"Private APR exclusion refuses4 and preserves whole payload and identity");
  Check(observed[2],"host RW invalidates certificate and refuses5 despite unchanged VM rights and generation");
  Check(observed[3] && observed[4],"recertified Code admits DirectOnly (draw stages) and Compute without diagnostic TLS");
 }
 Common::Mutex mutex; { RenderContextLock self(mutex); Check(!TryGpuCodeContextEntry(mutex),"renderer self ownership rejected before E"); }
 mutex.Lock(); bool admitted=true; const auto busy_start=std::chrono::steady_clock::now(); std::thread renderer_contender([&] { admitted=TryGpuCodeContextEntry(mutex); }); renderer_contender.join(); mutex.Unlock();
 Check(!admitted && std::chrono::steady_clock::now()-busy_start<std::chrono::seconds(1) && TryGpuCodeContextEntry(mutex) && payload==owned,"other-thread real renderer mutex refuses while busy and admits after release");
 { VM::FiberMemoryGuard held; auto status=Status::Ready; std::thread contender([&] { GpuCodeAuthority authority; status=authority.TryAcquire(std::chrono::steady_clock::now()+std::chrono::seconds(1)); }); contender.join(); Check(status==Status::RetryAuthority && payload==owned,"other-thread G holder refuses capture without blocking"); }
 Check(TryExclusiveEpochForTest(+[] { auto status=Status::Ready; std::thread contender([&] { GpuCodeAuthority authority; status=authority.TryAcquire(std::chrono::steady_clock::now()+std::chrono::seconds(1)); }); contender.join(); Check(status==Status::RetryAuthority,"other-thread E holder refuses capture before rendezvous"); }),"exclusive epoch released after contention");
 // G-I-1: the real CPU-copy/commit and target-lease composition, without pretending to run the scheduler wrapper.
 {
  ShaderInit(); ShaderUserData users{}; std::array<uint16_t,2> offsets{ILLEGAL_DIRECT_OFFSET,ILLEGAL_DIRECT_OFFSET}; users.direct_resource_count=2; users.direct_resource_offset=offsets.data();
  const std::array<uint64_t,2> addresses{address,address+0x100}; const std::array<uint32_t,2> code{0xbf810000u,0xbf810000u};
  for (size_t i=0;i<2;++i) { Check(VM::TryWriteBacking(addresses[i],&code[i],4),"real VS/PS backing"); ShaderMappedData metadata{}; metadata.type=i ? Prospero::ShaderBinaryType::kPs : Prospero::ShaderBinaryType::kGs; metadata.user_data=&users; metadata.code_size_bytes=4; ShaderMapUserData(addresses[i],metadata); }
  Check(VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"VS/PS selection generation");
  std::array<std::shared_ptr<const ComputeCodeSnapshot>,2> output{};
  const auto copy_pair=[&](uint64_t second_generation,VM::GpuCodeRoute route=VM::GpuCodeRoute::DirectOnly) {
   std::array<std::shared_ptr<ComputeCodeSnapshot>,2> values; std::array<VM::GpuCodeScratch,2> scratch;
   for (size_t i=0;i<2;++i) { values[i]=std::make_shared<ComputeCodeSnapshot>(); values[i]->guest_address=addresses[i]; values[i]->guest_domain=Common::GuestMemory::base; values[i]->metadata=ShaderGetMappedMetadata(addresses[i],&values[i]->metadata_owner); values[i]->code.resize(1); Check(scratch[i].Prepare()==Status::Ready,"pair scratch before authority"); }
   auto status=Status::InvalidRange; const auto limit=std::chrono::steady_clock::now()+std::chrono::seconds(1);
   std::thread cp([&] { GpuCodeAuthority authority; status=authority.TryAcquire(limit); if (status!=Status::Ready) return; for (size_t i=0;i<2 && status==Status::Ready;++i) status=VM::CaptureDirectGpuCode(authority,addresses[i],values[i]->code,i ? second_generation : generation,values[i]->gpu_identity,scratch[i],route); }); cp.join();
   if (status!=Status::Ready) return status;
   std::array<std::shared_ptr<const ComputeCodeSnapshot>,2> selected; for (size_t i=0;i<2;++i) { values[i]->hash=XXH3_64bits(values[i]->code.data(),4); selected[i]=values[i]; }
   return CommitGpuCodeSet(selected,output,std::chrono::steady_clock::now(),limit);
  };
  Check(copy_pair(generation)==Status::Ready && output[0] && output[1] && output[0]->gpu_identity.direct && output[0]->gpu_identity.direct->backing && output[1]->gpu_identity.direct && output[1]->gpu_identity.direct->backing && output[0]->code==std::vector<uint32_t>{code[0]} && output[1]->code==std::vector<uint32_t>{code[1]} && GraphicsCodeMetadataAllowed(*output[0],false) && GraphicsCodeMetadataAllowed(*output[1],true),"real Direct resource-free VS/PS capture before targets");
  const auto before=output; const auto first_words=output[0]->code,second_words=output[1]->code;
  Check(copy_pair(generation+1)==Status::CoherenceUnavailable && output==before && output[0]->code==first_words && output[1]->code==second_words,"real late PS generation refusal preserves both published stages");
  { VM::DirectCpuLease lease; Check(VM::AcquireDirectGpuDrawWriteSpan(target,0x4000,lease)==Status::Ready && VM::PrepareDirectCpu(lease)==Status::Ready,"mode1 order: target acquired after owned VS/PS");
   const auto effects=VM::DirectPm4MutationCallsForTest(); Check(VM::KernelMprotect(reinterpret_cast<void*>(target_alias),0x4000,1)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::DirectPm4MutationCallsForTest()==effects,"draw lease retains physical target alias before effects");
   Check(copy_pair(generation)==Status::CoherenceUnavailable && output==before && output[0]->code==first_words && output[1]->code==second_words,"inverse target-lease/capture order refuses without publishing either stage");
  }
  Check(copy_pair(generation)==Status::Ready,"capture resumes after target lease release");
  const auto other=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-draw-capture-unrelated");
  Check(other && VM::FreeGuestMemory(other,0x4000),"mutate an unrelated Runtime page before resumed draw capture");
  uint64_t current=0;
  Check(VM::TryGpuCodeVmGeneration(current)==Status::Ready && current>generation && copy_pair(generation,VM::GpuCodeRoute::RetainedDraw)==Status::Ready && output[0]->gpu_identity.vm_generation==current && output[1]->gpu_identity.vm_generation==current && output[0]->code==first_words && output[1]->code==second_words,"retained draw captures both unchanged stages through disjoint VM history");
  output={}; ShaderResetForTest();
  std::printf("GPU_CODE_COMPOSITION scope=Direct_capture_then_target_lease SnapshotGpuCodeSet_scheduler=NOT_RUN GPU_fence_retirement=NOT_RUN\n");
 }
 Check(VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"generation selected before unrelated private allocation");
 const auto other=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-capture-unrelated");
 Check(other && VM::FreeGuestMemory(other,0x4000),"unrelated private allocation and release");
 uint64_t current_generation=0;
 Check(VM::TryGpuCodeVmGeneration(current_generation)==Status::Ready && current_generation>generation,"unrelated private VM activity changes the global generation");
 Check(capture(generation,false,0,VM::GpuCodeRoute::Compute)==Status::Ready && identity.vm_generation==current_generation && identity.direct && identity.direct->physical==physical+0x100 && !capture_diagnostic.site,"compute captures the original backing after unrelated private VM changes");
 {
  const auto scratch=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-capture-history");
  Check(scratch && VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"select shader before disjoint VM history churn");
  for (unsigned i=0; i<512; ++i) {
   Check(VM::KernelSetVirtualRangeName(reinterpret_cast<const void*>(scratch),0x4000,i%2 ? "fixture-history-a" : "fixture-history-b")==0,"rename a disjoint Runtime page");
  }
  Check(VM::TryGpuCodeVmGeneration(current_generation)==Status::Ready && current_generation-generation==512,"fill the retained compute history");
  Check(capture(generation,false,0,VM::GpuCodeRoute::Compute)==Status::Ready && identity.vm_generation==current_generation,"compute recaptures with a full disjoint VM history");
  const auto full_identity=identity; const auto full_payload=payload;
  Check(VM::FreeGuestMemory(scratch,0x4000) && VM::TryGpuCodeVmGeneration(current_generation)==Status::Ready && current_generation-generation>512,"retire the oldest history entry");
  Check(capture(generation,false,0,VM::GpuCodeRoute::Compute)==Status::CoherenceUnavailable && payload==full_payload && same_identity(identity,full_identity) && capture_diagnostic.details[2]==0,"expired VM history fails closed without publishing");
 }
 {
  int64_t guard_physical=0;
  void* guard=nullptr;
  Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x4000,0x4000,3,&guard_physical)==0 && VM::KernelMapDirectMemory(&guard,0x4000,3,0,guard_physical,0x4000)==0,"map physically disjoint Direct guard page");
  Check(VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"select shader before protecting the disjoint guard");
  int result=-1;
  Check(!VM::MprotectGuest(reinterpret_cast<uint64_t>(guard),0x4000,0,GuestCodeOrThunkForTest,&result) && result==0,"protect disjoint Direct guard through mprotect");
  Check(VM::TryGpuCodeVmGeneration(current_generation)==Status::Ready && current_generation==generation+1 && capture(generation,false,0,VM::GpuCodeRoute::Compute)==Status::Ready && identity.vm_generation==current_generation && identity.direct && identity.direct->physical==physical+0x100,"compute recaptures after a disjoint Direct guard");
  Check(VM::KernelMunmap(reinterpret_cast<uint64_t>(guard),0x4000)==0 && VM::KernelCheckedReleaseDirectMemory(guard_physical,0x4000)==0 && VM::TryGpuCodeVmGeneration(current_generation)==Status::Ready,"release disjoint guard before remap checks");
 }
 generation=current_generation; const auto prior_identity=identity; const auto prior_payload=payload;
 Check(VM::KernelMunmap(reinterpret_cast<uint64_t>(view),0x4000)==0 && VM::KernelMapDirectMemory(&view,0x4000,0xf2,0x10,physical,0x4000)==0 && reinterpret_cast<uint64_t>(view)+0x100==address,"replace same address through real VM API");
 Check(capture(generation,false)==Status::CoherenceUnavailable && payload==prior_payload && same_identity(identity,prior_identity),"stale generation remap preserves whole owned output and identity");
 Check(capture(generation,false,0,VM::GpuCodeRoute::Compute)==Status::CoherenceUnavailable && payload==prior_payload && same_identity(identity,prior_identity) && capture_diagnostic.details[5]==1,"compute still refuses a same-address Direct remap");
 Check(VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"generation selected before changing only the alias");
 const auto alias_start=reinterpret_cast<uint64_t>(alias);
 Check(VM::KernelMunmap(alias_start,0x4000)==0 && VM::KernelMapDirectMemory(&alias,0x4000,0xf2,0x10,physical,0x4000)==0 && reinterpret_cast<uint64_t>(alias)==alias_start,"replace only the disjoint virtual alias");
 Check(capture(generation,false,0,VM::GpuCodeRoute::Compute)==Status::CoherenceUnavailable && payload==prior_payload && same_identity(identity,prior_identity) && capture_diagnostic.details[3]==alias_start && capture_diagnostic.details[5]==1,"compute refuses the Direct remap even when only its physical alias changes");
 Check(VM::TryGpuCodeVmGeneration(generation)==Status::Ready,"select shader before protecting its Direct alias");
 int guard_result=-1;
 Check(!VM::MprotectGuest(alias_start,0x4000,0,GuestCodeOrThunkForTest,&guard_result) && guard_result==0,"protect the shader alias through the same mprotect path");
 Check(capture(generation,false,0,VM::GpuCodeRoute::Compute)==Status::CoherenceUnavailable && payload==prior_payload && same_identity(identity,prior_identity) && capture_diagnostic.details[3]==alias_start && capture_diagnostic.details[8]==1,"compute refuses a Direct guard that overlaps a physical alias");
 identity={}; published={}; selected={}; vs.reset(); ps.reset(); Check(VM::KernelMunmap(reinterpret_cast<uint64_t>(view),0x4000)==0 && VM::KernelMunmap(reinterpret_cast<uint64_t>(alias),0x4000)==0 && VM::KernelCheckedReleaseDirectMemory(physical,0x4000)==0 && VM::FreeGuestMemory(flags,0x4000),"all GPU identities/scratch/alias backing owners released before memory shutdown");
 Oracle("CODE_CAPTURE_CASE");
}
inline void NestedSrtContracts(uint64_t view,uint64_t alias) {
 const uint64_t root=view+0x10000,leaf=view+0x17ffc; const std::array<uint32_t,2> pointer{uint32_t(leaf),uint32_t(leaf>>32)},data{0x12345678u,0x87654321u};
 Check(VM::TryWriteBacking(root,pointer.data(),sizeof(pointer)) && VM::TryWriteBacking(leaf,data.data(),sizeof(data)) && VM::KernelMprotect(reinterpret_cast<void*>(root),0xc000,1)==0 && VM::KernelMprotect(reinterpret_cast<void*>(alias+0x10000),0xc000,1)==0,"nested SRT pages and both aliases immutable");
 {
  IR::ResourcePlan plan; plan.srt_plan_complete=plan.resource_tracking_complete=true; IR::MemoryInfo info{}; info.kind=IR::ResourceKind::ScalarAddress; plan.memory_info.push_back(info);
  const auto handle=[&](IR::Value low,IR::Value high) { auto& value=plan.value_storage.emplace_back(IR::ValueOpcode::GetAddressResource); value.SetArg(0,low); value.SetArg(1,high); return IR::Value(&value); };
  const auto load=[&](IR::Value address,uint32_t offset) { auto& value=plan.value_storage.emplace_back(IR::ValueOpcode::LoadAddressU32); value.SetArg(0,address); value.SetArg(1,IR::Value(offset)); value.SetFlags(IR::MemoryFlags{0u,0u}); return IR::Value(&value); };
  const auto table=handle(IR::Value(uint32_t(root)),IR::Value(uint32_t(root>>32))); const auto low=load(table,0),high=load(table,4),nested=handle(low,high); plan.srt_reads.push_back({load(nested,0),0}); plan.srt_reads.push_back({load(nested,4),1}); IR::CompileSrtWalker(plan);
  const auto reader=+[](void* owner,uint64_t address,std::span<uint32_t> words) { return static_cast<VM::DirectCpuSrtReadSet*>(owner)->Read(address,words); };
  static uint64_t immutable_root=0;static bool immutable_ok=false;immutable_root=root;immutable_ok=false;
  const bool immutable_epoch=TryExclusiveEpochForTest(+[] {
   std::thread contender([] { VM::DirectCpuSrtReadSet empty,reads;std::array<uint32_t,2> words{};immutable_ok=empty.Seal()==Status::Ready && reads.Read(immutable_root,words) && reads.Seal()==Status::Ready; });contender.join();
  });Check(immutable_epoch && immutable_ok,"default RO and zero-read SRT sets do not acquire E");

  {
   VM::DirectCpuSrtReadSet reads;std::array<uint32_t,1> word{};
   for(unsigned i=0;i<32;++i) Check(reads.Read(root+(i%2)*4,word) && word[0]==pointer[i%2],"SRT repeated same-page words exceed old sixteen-read boundary without duplicating retained pages");
   Check(reads.Seal()==Status::Ready,"same-page SRT reads retain independent copies and seal");
  }
  const uint64_t budget_base=view+0x20000,page=Libs::Graphics::TRACKER_PAGE_SIZE,count=VM::DirectCpuReadSpanLimit/page,budget_size=(count+1)*page;
  for(uint64_t i=0;i<=count;++i) Check(VM::TryWriteBacking(budget_base+i*page,pointer.data(),sizeof(pointer)),"SRT distinct-page budget fixture backing");
  Check(VM::KernelMprotect(reinterpret_cast<void*>(budget_base),budget_size,1)==0 && VM::KernelMprotect(reinterpret_cast<void*>(alias+0x20000),budget_size,1)==0,"SRT distinct-page budget aliases immutable");
  {
   VM::DirectCpuSrtReadSet reads;VM::GpuCodeRefusal record{};VM::GpuCodeRefusalScope scope(record);std::array<uint32_t,1> word{};
   for(uint64_t i=0;i<count;++i) Check(reads.Read(budget_base+i*page,word) && word[0]==pointer[0],"SRT retained budget accepts sixteen distinct pages");
   word[0]=0xfeedface;const auto refused=budget_base+count*page;
   Check(!reads.Read(refused,word) && reads.Status()==Status::UnsupportedDomain && word[0]==0xfeedface && record.site && std::string_view(record.site)=="compute.srt.read_budget" && record.details==std::array<uint64_t,10>{refused,4,count,count,VM::DirectCpuReadSpanLimit,page,VM::DirectCpuReadSpanLimit,65536,8192,0},"SRT seventeenth distinct page preserves exact retained cap, refusal and output");
   const auto first=record;Check(!reads.Read(0,word) && word[0]==0xfeedface && record.site==first.site && record.fields==first.fields && record.details==first.details && record.status==first.status,"SRT budget failure and diagnostic remain sticky without another read");
  }
  Check(VM::KernelMprotect(reinterpret_cast<void*>(budget_base),budget_size,0x23)==0 && VM::KernelMprotect(reinterpret_cast<void*>(alias+0x20000),budget_size,0x23)==0,"SRT budget owners released before protection restore");
  std::vector<uint32_t> published{0xfeedface};
  {
   VM::DirectCpuSrtReadSet reads; IR::SrtRuntime runtime{.userdata=&reads,.read_specialization_memory=reader}; std::vector<uint32_t> selected; std::vector<std::pair<uint64_t,uint64_t>> ranges;
   Check(IR::WalkSrt(plan,runtime,selected,&ranges) && selected==std::vector<uint32_t>(data.begin(),data.end()) && std::find(ranges.begin(),ranges.end(),std::pair<uint64_t,uint64_t>{root,4})!=ranges.end() && std::find(ranges.begin(),ranges.end(),std::pair<uint64_t,uint64_t>{leaf,4})!=ranges.end() && reads.Seal()==Status::Ready,"portable nested pointer table walks both sides of a page boundary through actual M reads"); published=selected;
  }
  {
   VM::DirectCpuSrtReadSet reads; std::array<uint32_t,2> crossing{}; Check(reads.Read(leaf,crossing) && crossing==data && reads.Seal()==Status::Ready,"one exact retained read spans the page boundary");
  }
  {
   VM::DirectCpuSrtReadSet reads; IR::SrtRuntime runtime{.userdata=&reads,.read_specialization_memory=reader}; std::vector<uint32_t> selected; Check(IR::WalkSrt(plan,runtime,selected,nullptr) && selected==published,"candidate SRT values before seal"); const auto prior=published; const uint32_t changed=data[0]^1u;
   Check(VM::TryWriteBacking(alias+0x17ffc,&changed,4) && reads.Seal()==Status::CoherenceUnavailable && selected==prior,"real Seal rejects canonical mutation while already owned SRT words remain unchanged"); std::array<uint32_t,2> refused{0xfeedface,0xfeedface}; Check(!reads.Read(leaf,refused) && refused==std::array<uint32_t,2>{0xfeedface,0xfeedface},"failed seal state refuses further reads without changing output"); Check(VM::TryWriteBacking(leaf,data.data(),sizeof(data)),"restore canonical SRT data after refusal");
  }
  {
   struct Boundary { VM::DirectCpuSrtReadSet reads; uint64_t denied; } denied{{},leaf+4};
   IR::SrtRuntime runtime{.userdata=&denied,.read_specialization_memory=+[](void* owner,uint64_t address,std::span<uint32_t> words) { auto& state=*static_cast<Boundary*>(owner); return address!=state.denied && state.reads.Read(address,words); }};
   const auto scratch=plan.srt_scratch; std::vector<uint32_t> output=published; const auto prior=output; std::vector<std::pair<uint64_t,uint64_t>> ranges{{0xfeedface,4}},prior_ranges=ranges;
   Check(!IR::WalkSrt(plan,runtime,output,&ranges) && output==prior && ranges==prior_ranges && plan.srt_scratch==scratch,"late nested-page read refusal preserves all prior public outputs and scratch");
  }
 }
 Check(VM::KernelMprotect(reinterpret_cast<void*>(root),0xc000,0x23)==0 && VM::KernelMprotect(reinterpret_cast<void*>(alias+0x10000),0xc000,0x23)==0,"nested SRT owners released before protection restore");
}
inline unsigned observation_mutation=0;
inline void ObservationMutation(unsigned point,uint64_t header,uint64_t payload) {
 if (point!=16 || !observation_mutation) return;
 const auto address=observation_mutation==1 ? payload : header+12; auto* byte=Common::GuestMemory::Pointer<uint8_t>(address,1); *byte^=1u;
}
inline void SubmitObservationContracts(RuntimeLinker* linker) {
 const auto& symbol=Symbol(linker,"Gen5Driver::AgcDriverSubmitAcb"); const auto thunk=Thunk(linker,symbol.dbg_name); const auto header=memory+0x4001,payload=memory+0x8000;
 const std::array<uint32_t,4> words{0x80000000u,0xc0001000u,0,0x80000000u}; std::array<uint8_t,16> wire{};
 const auto put=[&](uint64_t address,uint32_t count) { wire.fill(0); std::memcpy(wire.data(),&address,8); std::memcpy(wire.data()+8,&count,4); wire[12]=0xf3; wire[13]=0x92; wire[14]=0x81; wire[15]=0x7a; std::memcpy(Common::GuestMemory::Pointer<void>(header,wire.size()),wire.data(),wire.size()); std::memcpy(Common::GuestMemory::Pointer<void>(payload,sizeof(words)),words.data(),sizeof(words)); Check(std::memcmp(Common::GuestMemory::Pointer<const void>(header,wire.size()),wire.data(),wire.size())==0 && std::memcmp(Common::GuestMemory::Pointer<const void>(payload,sizeof(words)),words.data(),sizeof(words))==0,"actual SubmitAcb header, reserved bytes and PM4 payload"); };
 Check(AgcDriver::GuestAcbQueueSupported(0x40) && AgcDriver::GuestAcbQueueSupported(0x48) && !AgcDriver::GuestAcbQueueSupported(0x41) && AgcDriver::GuestAcbRootCountSupported(1) && !AgcDriver::GuestAcbRootCountSupported(0) && !AgcDriver::GuestAcbRootCountSupported(AgcDriver::GuestAcbRootDwordLimit+1),"actual main queue/count domain predicates; renderer enqueue NOT RUN");
 Check(AgcDriver::GuestAcbQueueSupported(0x3a) && AgcDriver::GuestAcbQueueId(0x3a)==0x1b &&
       !AgcDriver::GuestAcbQueueSupported(0x39) && !AgcDriver::GuestAcbQueueSupported(0x3b),"video ACB uses its own native compute queue while adjacent IDs stay refused");
 const auto run=[&](uint64_t at,const char* status,uint32_t queue=0x40) {
  ResetAgcSubmitObservationForTest(); const auto reset=AgcSubmitObservationForTestRead(); Check(!reset.observations && !reset.requested && !reset.copied && !reset.header_copies && !reset.payload_copies && std::string_view(reset.status)=="not_observed","Reset clears real thread-local observation"); NativeWatchForTest(symbol.dbg_name.c_str());
  const auto result=Invoke(thunk,{queue,at}); const auto observed=AgcSubmitObservationForTestRead();
  Check(!result.returned && result.reason=="AGC_SUBMIT_ACB_RENDERER_ABSENT" && NativeEntriesForTest()==0 && observed.observations==1 && std::string_view(observed.status)==status && observed.copied<=observed.requested && observed.requested<=9344 && observed.trace_bytes<=16384 && observed.max_line<512 && !AgcDriver::AgcDriverRendererPresent(),"real bounded observer never admits/enqueues/native-enters without renderer"); return observed;
 };
 put(payload,uint32_t(words.size())); const auto nominal=run(header,"equal_samples");
 Check(nominal.header_copies==3 && nominal.payload_copies==2 && nominal.payload_bytes==sizeof(words) && nominal.requested==48+2*sizeof(words) && nominal.copied==nominal.requested && nominal.header==wire && !nominal.truncated && std::memcmp(nominal.payload.data(),words.data(),sizeof(words))==0,"observed exact raw header/payload and actual copy counters after Reset");
 const auto repeated=Invoke(thunk,{0x48,UINT64_MAX}); const auto limited=AgcSubmitObservationForTestRead(); Check(!repeated.returned && repeated.reason=="AGC_SUBMIT_ACB_RENDERER_ABSENT" && limited.observations==nominal.observations && limited.requested==nominal.requested && limited.header==nominal.header && limited.payload==nominal.payload,"first-observation limiter prevents a second packet read");
 const auto other_queue=run(header,"equal_samples",0x48); Check(other_queue.header==wire && other_queue.payload_copies==2,"second supported queue still observes without renderer enqueue");
 const auto video_queue=run(header,"equal_samples",0x3a); Check(video_queue.header==wire && video_queue.payload_copies==2,"video queue uses the same bounded observation when the renderer is absent");
 const auto null=run(0,"packet_null"); Check(!null.requested && !null.copied && !null.header_copies && !null.payload_copies,"null packet observation never dereferences");
 const auto inaccessible=run(UINT64_MAX,"unknown_read_domain"); Check(!inaccessible.requested && !inaccessible.copied && !inaccessible.header_copies,"out-of-domain packet refused before header read");
 put(Common::GuestMemory::Domain-4,2); const auto extent=run(header,"unknown_declared_extent"); Check(extent.header_copies==1 && extent.requested==16 && !extent.payload_copies,"declared payload extent rejected before any payload prefix read");
 put(0,0); const auto empty=run(header,"source_empty_addr_null_count_zero"); Check(empty.header_copies==3 && empty.requested==48 && !empty.payload_copies && !empty.payload_bytes,"source-empty variant does not probe unused payload");
 EpochHook(ObservationMutation);
 put(payload,uint32_t(words.size())); observation_mutation=1; const auto changed=run(header,"changed_payload"); observation_mutation=0; Check(changed.header_copies==3 && changed.payload_copies==2 && changed.header==wire && std::memcmp(changed.payload.data(),words.data(),sizeof(words))==0,"observer detects mutation between A/B without claiming an atomic snapshot");
 put(payload,uint32_t(words.size())); observation_mutation=2; const auto replaced=run(header,"changed_header_H2"); observation_mutation=0; EpochHook(nullptr); Check(replaced.header_copies==3 && replaced.header==wire,"observer detects changed header incarnation after H1");
 put(payload,uint32_t(words.size())); std::array<uint8_t,16> header_after{}; std::array<uint32_t,4> payload_after{}; std::memcpy(header_after.data(),Common::GuestMemory::Pointer<const void>(header,sizeof(header_after)),sizeof(header_after)); std::memcpy(payload_after.data(),Common::GuestMemory::Pointer<const void>(payload,sizeof(payload_after)),sizeof(payload_after)); Check(header_after==wire && payload_after==words,"fixture observation inputs restored");
}
inline uint64_t nop_packet=0;
inline unsigned nop_output_calls=0;
inline bool NopMap(uint64_t address,uint64_t size,bool,uint64_t* host) {
 if (!host || !size || !Common::GuestMemory::Valid(address,size)) return false;
 const bool scratch=address>=memory && size<=0x20000 && address-memory<=0x20000-size;
 const bool packet=address>=nop_packet-4 && size<=48 && address-(nop_packet-4)<=48-size;
 if (!scratch && !packet) return false;
 *host=Common::GuestMemory::HostAddress(address,size); return *host!=0;
}
inline const char* NopOutputs(uint64_t header,uint64_t packet,uint64_t size) {
 ++nop_output_calls; return header==memory+0x2000 && packet==nop_packet && size==40 && !(packet<header+56 && header<packet+size) ? nullptr : "NOP_OUTPUT_BOUNDS";
}
inline std::vector<uint32_t> ProduceNop10(uint64_t at) {
 nop_packet=at; nop_output_calls=0; const uint64_t header=memory+0x2000;
 std::array<uint64_t,7> image{at,at+40,at,at+40,0,0,0}; std::array<uint32_t,12> guards; guards.fill(0xa5a5a5a5u); const auto before=guards; auto* header_words=Common::GuestMemory::Pointer<std::array<uint64_t,7>>(header,sizeof(image));
 *header_words=image; Check(*header_words==image && VM::TryWriteBacking(at-4,guards.data(),sizeof(guards)),"NOP actual guest header and external canaries");
 uint64_t result=0xfeedface; auto short_image=image; short_image[3]=at+36; *header_words=short_image; Check(*header_words==short_image,"NOP short capacity header");
 const auto* reason=Agc::AgcCbNopGuest(header,10,NopMap,NopOutputs,&result); std::array<uint64_t,7> after_header{}; std::array<uint32_t,12> after{}; after_header=*header_words;
 Check(reason && std::string_view(reason)=="AGC_GUEST_CAPACITY" && result==0xfeedface && !nop_output_calls && after_header==short_image && VM::TryReadBacking(at-4,after.data(),sizeof(after)) && after==before,"NOP capacity refusal preserves cursor, result and every packet/canary word before output authority");
 auto bad_cursor=image; bad_cursor[2]=at-4; *header_words=bad_cursor; Check(*header_words==bad_cursor,"NOP malformed cursor header"); reason=Agc::AgcCbNopGuest(header,10,NopMap,NopOutputs,&result); after_header=*header_words;
 Check(reason && std::string_view(reason)=="AGC_GUEST_CURSORS" && result==0xfeedface && !nop_output_calls && after_header==bad_cursor && VM::TryReadBacking(at-4,after.data(),sizeof(after)) && after==before,"NOP malformed cursor refuses before outputs and preserves complete guest preimage");
 *header_words=image; Check(*header_words==image,"NOP exact restored header"); reason=Agc::AgcCbNopGuest(header,10,NopMap,NopOutputs,&result); after_header=*header_words; Check(!reason && result==at && nop_output_calls==1 && after_header[2]==at+40,"real guest NOP producer commits exact cursor once");
 image[2]=at+40; Check(after_header==image && VM::TryReadBacking(at-4,after.data(),sizeof(after)) && after.front()==before.front() && after.back()==before.back() && after[1]==0xc0081000u && std::all_of(after.begin()+2,after.end()-1,[](auto word){return word==0;}),"NOP producer zeros only its ten-DWORD body and preserves external canaries/header");
 const std::vector<uint32_t> nop(after.begin()+1,after.end()-1);
 *header_words={at,at+8,at,at+8,0,0,0};
 Check(VM::TryWriteBacking(at-4,before.data(),sizeof(before)),"reset queue output and canaries");
 const auto reset_outputs=+[](uint64_t header,uint64_t packet,uint64_t size) -> const char* {
  return header==memory+0x2000 && packet==nop_packet && size==8 ? nullptr : "RESET_OUTPUT_BOUNDS";
 };
 Check(!Agc::AgcAcbOrDcbResetQueueGuest(true,header,0xc2,0,NopMap,reset_outputs,&result) && result==at && (*header_words)[2]==at+8,
       "biased ACB reset fits an exact two-dword output");
 Check(VM::TryReadBacking(at-4,after.data(),sizeof(after)) && after[0]==before[0] && after[1]==0xc0001024u && after[2]==0 &&
       std::equal(after.begin()+3,after.end(),before.begin()+3) && Pm4Execution::GuestPacketSupported(std::span(after).subspan(1,2),false),
       "biased ACB reset writes only an admitted packet");
 const auto table=memory+0x2040;
 const std::array<uint32_t,5> patch{KYTY_PM4(5,Pm4::IT_SET_CONTEXT_REG_INDIRECT,0),uint32_t(table),uint32_t(table>>32),0x80000000u,1};
 const auto native=Agc::AgcSetCxRegIndirectPatchAddRegisters;
 const auto deny=+[](uint64_t,uint64_t,uint64_t,uint64_t) -> const char* { return "PATCH_OUTPUT_BLOCKED"; };
 const auto admit=+[](uint64_t,uint64_t,uint64_t,uint64_t) -> const char* { return nullptr; };
 std::optional<std::array<uint32_t,5>> preimage;
 int patched=-1;
 Check(VM::TryWriteBacking(at,patch.data(),sizeof(patch)),"indirect context packet on Direct backing");
 reason=Agc::AgcSetRegIndirectPatchAddRegistersGuest(native,at,1,NopMap,deny,&patched,&preimage);
 Check(reason && std::string_view(reason)=="PATCH_OUTPUT_BLOCKED" && preimage==patch && patched==-1,"blocked patch remembers its decoded packet before native");
 auto changed=patch; ++changed[4];
 Check(VM::TryWriteBacking(at,changed.data(),sizeof(changed)),"mutate the blocked packet before retry");
 reason=Agc::AgcSetRegIndirectPatchAddRegistersGuest(native,at,1,NopMap,admit,&patched,&preimage);
 std::array<uint32_t,5> actual{};
 Check(reason && std::string_view(reason)=="AGC_CX_PATCH_ADD_PREIMAGE_CHANGED" && patched==-1 && VM::TryReadBacking(at,actual.data(),sizeof(actual)) && actual==changed,"retry refuses a different five-word packet before native");
 Check(VM::TryWriteBacking(at,patch.data(),sizeof(patch)) && !Agc::AgcSetRegIndirectPatchAddRegistersGuest(native,at,1,NopMap,admit,&patched,&preimage) &&
       patched==0 && VM::TryReadBacking(at,actual.data(),sizeof(actual)) && actual==changed,"retry patches the unchanged decoded packet exactly once");
 Check(VM::TryWriteBacking(at-4,after.data(),sizeof(after)),"restore reset packet and exterior canaries after patch oracle");
 nop_packet=0; return nop;
}
struct Pm4RetryBarrier {
 std::mutex mutex; std::condition_variable changed; uint64_t address=0; bool entered=false,released=false,timed_out=false;
};
inline Pm4RetryBarrier* pm4_retry_barrier=nullptr;
inline void Pm4RetryContracts(uint64_t view,uint64_t alias,uint64_t physical,const TextureCache::ImageDesc& cmask_desc) {
 {
  constexpr uint64_t page=TRACKER_PAGE_SIZE;
  const auto* error=VM::SetFlipMemoryEffectGuest([&]() -> const char* {
   std::vector<VM::AgcSetFlipView> views,verified;
   if(const auto* reason=VM::AgcSetFlipViews(view+page-4,8,true,views)) return reason;
   if(const auto* reason=VM::AgcSetFlipViews(view+page-4,8,true,verified)) return reason;
   if(views!=verified || views.size()!=4) return "Direct publication view coverage";
   for(auto base:{view,alias}) for(uint64_t offset:{uint64_t{0},page}) {
    const VM::AgcSetFlipView expected{base+offset,page,physical+offset};
    if(std::ranges::find(views,expected)==views.end()) return "Direct publication alias coverage";
   }
   VM::DirectCpuLease lease;
   if(VM::AcquireDirectCpu(alias+page,Access::Read64,lease)!=Status::RetryMutation ||
      VM::AcquireDirectCpu(view+2*page,Access::Read64,lease)!=Status::Ready) return "Direct publication reservation coverage";
   return nullptr;
  });
  VM::DirectCpuLease released;
  Check(!error && VM::AcquireDirectCpu(alias+page,Access::Read64,released)==Status::Ready,
        "publication of crossing bytes reserves both alias pages, admits a neighbor and releases before return");
 }
 // Two structural passages in the existing Direct allocation; restore before any Check/_Exit.
 const uint64_t prefix_at=view+0x800,prefix_alias=alias+0x800;
 std::array<uint32_t,40> prefix_preimage{},prefix_alias_preimage{},prefix_after{},prefix_alias_after{};
 const bool prefix_read=VM::TryReadBacking(prefix_at-4,prefix_preimage.data(),sizeof(prefix_preimage));
 const bool prefix_alias_read=VM::TryReadBacking(prefix_alias-4,prefix_alias_preimage.data(),sizeof(prefix_alias_preimage));
 std::array<uint32_t,12> historical_root{},historical_root_after{};std::array<uint32_t,6> historical_target{},historical_target_after{};std::array<uint32_t,3> historical_cell{},historical_cell_after{};
 const bool historical_root_read=VM::TryReadBacking(view+0x1fc,historical_root.data(),sizeof(historical_root));
 const bool historical_target_read=VM::TryReadBacking(view+0x3ffc,historical_target.data(),sizeof(historical_target));
 const bool historical_cell_read=VM::TryReadBacking(view+0x27c,historical_cell.data(),sizeof(historical_cell));
 bool prefix_ok=prefix_read && prefix_alias_read && prefix_preimage==prefix_alias_preimage && historical_root_read && historical_target_read && historical_cell_read;
 const auto* prefix_tls=VM::g_gpu_code_refusal;
 std::array<unsigned char,sizeof(VM::GpuCodeRefusal)> prefix_tls_bytes{};
 if(prefix_tls) std::memcpy(prefix_tls_bytes.data(),prefix_tls,sizeof(*prefix_tls));
 bool prefix_scopes=true;
 // A fresh tracker skips absent managers in TryGpuCodeClean but refuses the real SetFlip scope.
 std::array<uint32_t,12> tracker_alias_root{},tracker_alias_root_after{};std::array<uint32_t,6> tracker_alias_target{},tracker_alias_target_after{};std::array<uint32_t,3> tracker_alias_cell{},tracker_alias_cell_after{};
 const bool tracker_alias_root_read=VM::TryReadBacking(alias+0x1fc,tracker_alias_root.data(),sizeof(tracker_alias_root));
 const bool tracker_alias_target_read=VM::TryReadBacking(alias+0x3ffc,tracker_alias_target.data(),sizeof(tracker_alias_target));
 const bool tracker_alias_cell_read=VM::TryReadBacking(alias+0x27c,tracker_alias_cell.data(),sizeof(tracker_alias_cell));
 bool tracker_scope_ok=prefix_ok && tracker_alias_root_read && tracker_alias_target_read && tracker_alias_cell_read && tracker_alias_root==historical_root && tracker_alias_target==historical_target && tracker_alias_cell==historical_cell;
 if(tracker_scope_ok) {
  try {
   PageManager pages;
   MemoryTracker tracker(pages);
   const uint64_t page=prefix_at-prefix_at%TRACKER_PAGE_SIZE;
   const std::array<VM::AgcSetFlipView,2> views{{{page,TRACKER_PAGE_SIZE,UINT64_MAX},{page,TRACKER_PAGE_SIZE,UINT64_MAX}}};
   static bool authority_retry_deadline=false;
   authority_retry_deadline=false;
   const bool held_epoch=TryExclusiveEpochForTest(+[] {
    std::thread contender([] {
     VM::GpuCodeRefusal record{};
     VM::GpuCodeRefusalScope scope(record);VM::GpuCodeRefusalInvocation invocation;
     GpuCodeAuthority authority;const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
     const auto status=authority.AcquireUntil(deadline);
     authority_retry_deadline=status==Status::RetryAuthority && !authority.Held() && std::chrono::steady_clock::now()>=deadline && record.site && std::string_view(record.site)=="authority.retry.epoch_try" && record.literal && std::string_view(record.literal)=="EPOCH_BUSY" && record.status==Status::RetryAuthority && record.details[1]==1 && !record.details[2] && !record.details[5] && !record.details[6];
    });
    contender.join();
   });
   bool authority_reacquired=false;
   if(held_epoch && authority_retry_deadline) {
    std::thread contender([&] {
     GpuCodeAuthority authority;const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(1);
     const auto status=authority.AcquireUntil(deadline);
     const auto nested=status==Status::Ready ? authority.AcquireUntil(deadline) : status;
     authority_reacquired=status==Status::Ready && authority.Held() && nested==Status::UnsupportedDomain;
     authority.Release();authority_reacquired=authority_reacquired && !authority.Held();
    });
    contender.join();
   }
   tracker_scope_ok=held_epoch && authority_retry_deadline && authority_reacquired && tracker_scope_ok;
   VM::GpuCodeRefusal exterior{},record{};
   exterior.site="fixture.tracker.exterior";exterior.fields="ten_scalars";exterior.literal="EXTERIOR_LITERAL";exterior.inventory_branch="EXTERIOR_BRANCH";exterior.cs=1;exterior.index=2;exterior.count=3;exterior.bytes=4;exterior.type=5;exterior.domain=6;exterior.selected_generation=7;exterior.current_generation=8;exterior.details={1,2,3,4,5,6,7,8,9,10};exterior.metadata=VM::GpuCodeRefusal::Metadata::Selected;exterior.status=Status::RetryAuthority;exterior.resumed=true;exterior.domain_present=true;exterior.selected_generation_present=true;exterior.current_generation_present=true;
   std::array<unsigned char,sizeof(exterior)> exterior_before{};std::memcpy(exterior_before.data(),&exterior,sizeof(exterior));
   {
    VM::GpuCodeRefusalScope exterior_scope(exterior);
    {
     VM::GpuCodeRefusal retry{};
     {
      VM::GpuCodeRefusalScope scope(retry);
      {
       VM::GpuCodeRefusalInvocation invocation;
       GpuCodeAuthority authority;
       const auto status=authority.TryAcquire(std::chrono::steady_clock::time_point::min());
       const std::array<uint64_t,10> details{1};
       tracker_scope_ok=status==Status::RetryAuthority && !authority.Held() && retry.site && std::string_view(retry.site)=="authority.retry.deadline_entry" && retry.fields && std::string_view(retry.fields)=="deadline_expired,none,none,none,none,none,none,none,none,none" && retry.details==details && retry.status==Status::RetryAuthority && retry.claimed && !retry.literal && !retry.inventory_branch && retry.cs==0 && retry.index==0 && retry.count==0 && retry.bytes==0 && retry.type==0 && retry.domain==0 && retry.selected_generation==0 && retry.current_generation==0 && retry.metadata==VM::GpuCodeRefusal::Metadata::NotExercised && !retry.resumed && !retry.domain_present && !retry.selected_generation_present && !retry.current_generation_present && VM::g_gpu_code_refusal==&retry && tracker_scope_ok;
       std::array<unsigned char,sizeof(retry)> first{};std::memcpy(first.data(),&retry,sizeof(retry));
       const auto wrapper=VM::GpuCodeRefuse("pm4_prefix.write.authority_return","raw_status,none,none,none,none,none,none,none,none,none",{uint64_t(status)},nullptr,nullptr,status);
       tracker_scope_ok=wrapper==Status::RetryAuthority && std::memcmp(first.data(),&retry,sizeof(retry))==0 && tracker_scope_ok;
       { VM::GpuCodeRefusalInvocation reentry;VM::GpuCodeRefuse("fixture.authority.masked","none",{},"MASKED_LITERAL",nullptr,Status::CoherenceUnavailable);tracker_scope_ok=!VM::g_gpu_code_refusal && tracker_scope_ok; }
       const auto later=VM::GpuCodeRefuse("fixture.authority.later","none",{},"LATER_LITERAL",nullptr,Status::CoherenceUnavailable);
       tracker_scope_ok=later==Status::CoherenceUnavailable && retry.claimed && VM::g_gpu_code_refusal==&retry && std::memcmp(first.data(),&retry,sizeof(retry))==0 && tracker_scope_ok;
      }
      tracker_scope_ok=!retry.claimed && VM::g_gpu_code_refusal==&retry && tracker_scope_ok;
     }
     tracker_scope_ok=VM::g_gpu_code_refusal==&exterior && std::memcmp(&exterior,exterior_before.data(),sizeof(exterior))==0 && tracker_scope_ok;
    }
    {
     VM::GpuCodeRefusalScope scope(record);
     {
      VM::GpuCodeRefusalInvocation invocation;
      const auto clean=tracker.TryGpuCodeClean(page,TRACKER_PAGE_SIZE);
      tracker_scope_ok=clean==Status::Ready && !record.site && record.claimed && VM::g_gpu_code_refusal==&record && tracker_scope_ok;
      bool called=false;
      const auto* error=tracker.WithSetFlipCpuWrite(views,[&]() -> const char* { called=true;return nullptr; });
      VM::GpuCodeRefusal expected{};
      expected.site="scope.tracker.manager_absent";expected.fields="view_count,view_index,address,size,manager_present,gpu_present,gpu_dirty,cpu_present,cpu_dirty,none";expected.literal="AGC_SET_FLIP_CPU_DESTINATION";expected.status=Status::CoherenceUnavailable;expected.claimed=true;expected.details={2,0,page,TRACKER_PAGE_SIZE,0,0,0,0,0,0};
      tracker_scope_ok=error && std::string_view(error)==expected.literal && !called && record.site && std::string_view(record.site)==expected.site && record.fields && std::string_view(record.fields)==expected.fields && record.literal && std::string_view(record.literal)==expected.literal && record.details==expected.details && record.status==expected.status && record.claimed && !record.inventory_branch && record.cs==0 && record.index==0 && record.count==0 && record.bytes==0 && record.type==0 && record.domain==0 && record.selected_generation==0 && record.current_generation==0 && record.metadata==expected.metadata && !record.resumed && !record.domain_present && !record.selected_generation_present && !record.current_generation_present && tracker_scope_ok;
      std::array<unsigned char,sizeof(record)> first{};std::memcpy(first.data(),&record,sizeof(record));
      const auto wrapper=VM::GpuCodeRefuse("pm4_prefix.renderer.scope_return","raw_status,view_count,none,none,none,none,none,none,none,none",{uint64_t(Status::CoherenceUnavailable),views.size()},error,nullptr,Status::CoherenceUnavailable);
      tracker_scope_ok=std::memcmp(first.data(),&record,sizeof(record))==0 && wrapper==Status::CoherenceUnavailable && tracker_scope_ok;
      const auto wait=VM::GpuCodeRefuse("pm4_prefix.wait.renderer_return","raw_status,started,none,none,none,none,none,none,none,none",{uint64_t(Status::CoherenceUnavailable),0},nullptr,nullptr,Status::CoherenceUnavailable);
      tracker_scope_ok=std::memcmp(first.data(),&record,sizeof(record))==0 && wait==Status::CoherenceUnavailable && tracker_scope_ok;
      const auto commit=VM::GpuCodeRefuse("pm4_prefix.commit.renderer_return","none",{},nullptr,nullptr,Status::CoherenceUnavailable);
      tracker_scope_ok=std::memcmp(first.data(),&record,sizeof(record))==0 && commit==Status::CoherenceUnavailable && VM::g_gpu_code_refusal==&record && tracker_scope_ok;
     }
     tracker_scope_ok=!record.claimed && VM::g_gpu_code_refusal==&record && tracker_scope_ok;
    }
    std::array<unsigned char,sizeof(record)> negative_before{};std::memcpy(negative_before.data(),&record,sizeof(record));
    const uint64_t alias_page=prefix_alias-prefix_alias%TRACKER_PAGE_SIZE;
    const std::array<VM::AgcSetFlipView,2> prepared_views{{{page,TRACKER_PAGE_SIZE,UINT64_MAX},{alias_page,TRACKER_PAGE_SIZE,UINT64_MAX}}};
    VM::GpuCodeRefusal positive{};
    std::array<unsigned char,sizeof(positive)> positive_before{};std::memcpy(positive_before.data(),&positive,sizeof(positive));
    {
     VM::GpuCodeRefusalScope scope(positive);
     {
      VM::GpuCodeRefusalInvocation invocation;
      for(const auto& view:prepared_views) {
       const bool dirty=tracker.IsRegionCpuModified(view.address,view.size);
       tracker_scope_ok=dirty && tracker_scope_ok;
      }
      for(const auto& view:prepared_views) {
       const bool dirty=tracker.IsRegionCpuModified(view.address,view.size);
       tracker_scope_ok=dirty && tracker_scope_ok;
      }
      unsigned callbacks=0;
      const auto* error=tracker.WithSetFlipCpuWrite(prepared_views,[&]() -> const char* { ++callbacks;return nullptr; });
      tracker_scope_ok=!error && callbacks==1 && !positive.site && positive.claimed && VM::g_gpu_code_refusal==&positive && page!=alias_page && tracker_scope_ok;
     }
     tracker_scope_ok=!positive.claimed && VM::g_gpu_code_refusal==&positive && std::memcmp(&positive,positive_before.data(),sizeof(positive))==0 && tracker_scope_ok;
    }
    tracker_scope_ok=std::memcmp(&record,negative_before.data(),sizeof(record))==0 && tracker_scope_ok;
    tracker_scope_ok=VM::g_gpu_code_refusal==&exterior && std::memcmp(&exterior,exterior_before.data(),sizeof(exterior))==0 && !record.claimed && tracker_scope_ok;
   }
   tracker_scope_ok=VM::g_gpu_code_refusal==prefix_tls && (!prefix_tls || std::memcmp(prefix_tls,prefix_tls_bytes.data(),sizeof(*prefix_tls))==0) && tracker_scope_ok;
  } catch(...) { tracker_scope_ok=false; }
 }
 // Observe every preimage before restoration, even after a failed predicate or construction.
 const auto tracker_observe=[&] {
  bool ok=VM::TryReadBacking(prefix_at-4,prefix_after.data(),sizeof(prefix_after)) && prefix_after==prefix_preimage;
  ok=VM::TryReadBacking(prefix_alias-4,prefix_alias_after.data(),sizeof(prefix_alias_after)) && prefix_alias_after==prefix_alias_preimage && ok;
  ok=VM::TryReadBacking(view+0x1fc,historical_root_after.data(),sizeof(historical_root_after)) && historical_root_after==historical_root && ok;
  ok=VM::TryReadBacking(view+0x3ffc,historical_target_after.data(),sizeof(historical_target_after)) && historical_target_after==historical_target && ok;
  ok=VM::TryReadBacking(view+0x27c,historical_cell_after.data(),sizeof(historical_cell_after)) && historical_cell_after==historical_cell && ok;
  ok=VM::TryReadBacking(alias+0x1fc,tracker_alias_root_after.data(),sizeof(tracker_alias_root_after)) && tracker_alias_root_after==tracker_alias_root && ok;
  ok=VM::TryReadBacking(alias+0x3ffc,tracker_alias_target_after.data(),sizeof(tracker_alias_target_after)) && tracker_alias_target_after==tracker_alias_target && ok;
  ok=VM::TryReadBacking(alias+0x27c,tracker_alias_cell_after.data(),sizeof(tracker_alias_cell_after)) && tracker_alias_cell_after==tracker_alias_cell && ok;
  return ok;
 };
 const bool tracker_unchanged=tracker_observe();
 bool tracker_restored=true;
 if(prefix_read) tracker_restored=VM::TryWriteBacking(prefix_at-4,prefix_preimage.data(),sizeof(prefix_preimage)) && tracker_restored;
 if(prefix_alias_read) tracker_restored=VM::TryWriteBacking(prefix_alias-4,prefix_alias_preimage.data(),sizeof(prefix_alias_preimage)) && tracker_restored;
 if(historical_root_read) tracker_restored=VM::TryWriteBacking(view+0x1fc,historical_root.data(),sizeof(historical_root)) && tracker_restored;
 if(historical_target_read) tracker_restored=VM::TryWriteBacking(view+0x3ffc,historical_target.data(),sizeof(historical_target)) && tracker_restored;
 if(historical_cell_read) tracker_restored=VM::TryWriteBacking(view+0x27c,historical_cell.data(),sizeof(historical_cell)) && tracker_restored;
 if(tracker_alias_root_read) tracker_restored=VM::TryWriteBacking(alias+0x1fc,tracker_alias_root.data(),sizeof(tracker_alias_root)) && tracker_restored;
 if(tracker_alias_target_read) tracker_restored=VM::TryWriteBacking(alias+0x3ffc,tracker_alias_target.data(),sizeof(tracker_alias_target)) && tracker_restored;
 if(tracker_alias_cell_read) tracker_restored=VM::TryWriteBacking(alias+0x27c,tracker_alias_cell.data(),sizeof(tracker_alias_cell)) && tracker_restored;
 tracker_restored=tracker_observe() && tracker_restored;
 const bool tracker_tls_restored=VM::g_gpu_code_refusal==prefix_tls && (!prefix_tls || std::memcmp(prefix_tls,prefix_tls_bytes.data(),sizeof(*prefix_tls))==0);
 Check(tracker_scope_ok && tracker_unchanged && tracker_restored && tracker_tls_restored,"real fresh tracker clean predicate admits absent manager; strict SetFlip refuses five with two identical views and no callback; per-view lazy publication on prefix and real alias is idempotent and admits exactly one no-store callback with fresh record, complete first record and outer TLS intact; all preimages observed before restoration; real expired authority returns six with exact first refusal and restores TLS");
 const auto observed=[&](Pm4Execution& run,uint64_t submit,bool retire,bool& acquired,VM::GpuCodeRefusal& snapshot) {
  VM::GpuCodeRefusal exterior{},record{};
  exterior.site="fixture.prefix.exterior";exterior.fields="ten_scalars";exterior.literal="FIRST_EXTERIOR_LITERAL";exterior.details={1,2,3,4,5,6,7,8,9,10};exterior.status=Status::RetryAuthority;
  std::array<unsigned char,sizeof(exterior)> exterior_before{};std::memcpy(exterior_before.data(),&exterior,sizeof(exterior));Status status;
  {
   VM::GpuCodeRefusalScope exterior_scope(exterior);
   {
    VM::GpuCodeRefusalScope scope(record);
    status=run.ProbePm4PrefixForTest(submit,retire,acquired);
    prefix_scopes=!record.claimed && VM::g_gpu_code_refusal==&record && prefix_scopes;
    if(record.site) {
     VM::GpuCodeRefusalInvocation ownership;
     std::array<unsigned char,sizeof(record)> first{};std::memcpy(first.data(),&record,sizeof(record));
     { VM::GpuCodeRefusalInvocation reentry;VM::GpuCodeRefuse("fixture.prefix.masked","none",{},"MASKED_LITERAL",nullptr,Status::CoherenceUnavailable);prefix_scopes=!VM::g_gpu_code_refusal && prefix_scopes; }
     VM::GpuCodeRefuse("fixture.prefix.wrapper","none",{},"LATER_LITERAL",nullptr,Status::CoherenceUnavailable);
     prefix_scopes=record.claimed && std::memcmp(&record,first.data(),sizeof(record))==0 && prefix_scopes;
    }
   }
   prefix_scopes=VM::g_gpu_code_refusal==&exterior && std::memcmp(&exterior,exterior_before.data(),sizeof(exterior))==0 && !record.claimed && prefix_scopes;
  }
  snapshot=record;
  prefix_scopes=VM::g_gpu_code_refusal==prefix_tls && (!prefix_tls || std::memcmp(prefix_tls,prefix_tls_bytes.data(),sizeof(*prefix_tls))==0) && prefix_scopes;
  return status;
 };
 const auto site_is=[](const VM::GpuCodeRefusal& record,const char* site,Status status) { return record.site && std::string_view(record.site)==site && record.fields && record.status==status && !record.claimed; };
 const auto passage=[&](bool release_first) {
  std::array<uint32_t,40> image{};image.front()=0xa5a5a5a5u;image.back()=0x5a5a5a5au;
  const uint64_t label=prefix_at+4;
  image[1]=0xc0081000u;
  const std::array<uint32_t,5> write{0xc0033700u,0x00100200u,uint32_t(label),uint32_t(label>>32),0};
  const std::array<uint32_t,8> release32{0xc0061060u,0x528u,0x20010000u,uint32_t(label),uint32_t(label>>32),0x12345678u,0,0};
  const std::array<uint32_t,7> wait32{0xc0053c00u,0x13u,uint32_t(label),uint32_t(label>>32),0x12345678u,UINT32_MAX,25};
  size_t next=11;
  if(!release_first) { std::copy(write.begin(),write.end(),image.begin()+next);next+=write.size(); }
  std::copy(release32.begin(),release32.end(),image.begin()+next);next+=release32.size();
  std::copy(wait32.begin(),wait32.end(),image.begin()+next);next+=wait32.size();
  const uint32_t root_words=uint32_t(next-1);bool ok=prefix_ok;
  const auto unchanged_prefix=[&] { return VM::TryReadBacking(prefix_at-4,prefix_after.data(),sizeof(prefix_after)) && prefix_after==image && VM::TryReadBacking(prefix_alias-4,prefix_alias_after.data(),sizeof(prefix_alias_after)) && prefix_alias_after==image; };
  const auto begin=[&](Pm4Execution& run) {
   auto root=VM::RetainDirectPm4Root(prefix_at,root_words);const bool retained=bool(root);run.RetainGuestRoot(std::move(root));
   const auto consumed=run.ConsumePrefixNopForTest();const auto state=run.RetryState();
   return retained && consumed==Status::Ready && state.root==prefix_at && state.depth==1 && state.offset==10 && state.progress;
  };
  const auto restore=[&] { return VM::TryWriteBacking(prefix_at-4,prefix_preimage.data(),sizeof(prefix_preimage)) && VM::TryReadBacking(prefix_at-4,prefix_after.data(),sizeof(prefix_after)) && prefix_after==prefix_preimage && VM::TryReadBacking(prefix_alias-4,prefix_alias_after.data(),sizeof(prefix_alias_after)) && prefix_alias_after==prefix_alias_preimage; };
  try {
  ok=VM::TryWriteBacking(prefix_at-4,image.data(),sizeof(image)) && ok;
  {
   Pm4Execution run;ok=begin(run) && ok;bool acquired=false;
   VM::GpuCodeRefusal admitted_record{};const auto admitted=observed(run,1,false,acquired,admitted_record);
   ok=unchanged_prefix() && ok && admitted==Status::Ready && !admitted_record.site && !admitted_record.claimed && acquired && run.HasScalarPendingForTest();
   VM::GpuCodeRefusal retirement_record{};const auto retirement=observed(run,1,true,acquired,retirement_record);const auto state=run.RetryState();
   ok=unchanged_prefix() && ok && acquired && retirement==Status::CoherenceUnavailable && site_is(retirement_record,"pm4_prefix.completion.renderer_absent",Status::CoherenceUnavailable) && std::string_view(retirement_record.fields)=="pm4_write,prepared,none,none,none,none,none,none,none,none" && retirement_record.details==std::array<uint64_t,10>{1,1} && !retirement_record.literal && !run.HasScalarPendingForTest() && state.offset==10 && !state.suspended;
  }
  // Same physical safe prefix through its alias is distinct from current/future aliases.
  const size_t low=release_first ? 14 : 13;
  image[low]=uint32_t(prefix_alias+4);image[low+1]=uint32_t((prefix_alias+4)>>32);
  ok=VM::TryWriteBacking(prefix_at-4,image.data(),sizeof(image)) && ok;
  { Pm4Execution run;ok=begin(run) && ok;bool acquired=false;VM::GpuCodeRefusal status_record{};const auto status=observed(run,1,false,acquired,status_record);ok=unchanged_prefix() && ok && status==Status::Ready && !status_record.site && !status_record.claimed && acquired; }
  const auto refused_alias=[&](uint64_t destination) {
   image[low]=uint32_t(destination);image[low+1]=uint32_t(destination>>32);
   bool good=VM::TryWriteBacking(prefix_at-4,image.data(),sizeof(image));
   { Pm4Execution run;good=begin(run) && good;bool acquired=false;VM::GpuCodeRefusal status_record{};const auto status=observed(run,1,false,acquired,status_record);good=unchanged_prefix() && good && site_is(status_record,"pm4_prefix.allowed.unconsumed",Status::CoherenceUnavailable) && std::string_view(status_record.fields)=="physical,width,root_physical,root_bytes,offset,storage,storage_size,root_address,none,none" && status_record.details[0]==physical+(destination-alias) && status_record.details[1]==4 && status_record.details[2]==physical+0x800 && status_record.details[3]==uint64_t(root_words)*4 && status_record.details[4]==10 && status==Status::CoherenceUnavailable && !acquired && !run.HasScalarPendingForTest() && run.RetryState().offset==10; }
   return good;
  };
  ok=refused_alias(prefix_alias+10*4) && ok;
  ok=refused_alias(prefix_alias+root_words*4-4) && ok;
  image[low]=uint32_t(label);image[low+1]=uint32_t(label>>32);ok=VM::TryWriteBacking(prefix_at-4,image.data(),sizeof(image)) && ok;
  {
   Pm4Execution run;ok=begin(run) && ok;
   auto foreign=VM::RetainDirectPm4Root(alias+0xc00,1);ok=bool(foreign) && ok;bool acquired=false;
   VM::GpuCodeRefusal status_record{};const auto status=observed(run,1,false,acquired,status_record);ok=unchanged_prefix() && ok && site_is(status_record,"pm4_prefix.allowed.foreign_page",Status::CoherenceUnavailable) && status_record.details[5]==alias+0xc00 && status_record.details[6]==physical+0xc00 && status_record.details[7]==4 && status==Status::CoherenceUnavailable && !acquired;
  }
  {
   Pm4Execution run;ok=begin(run) && ok;bool acquired=false;VM::GpuCodeRefusal first_record{};const auto first=observed(run,1,false,acquired,first_record);
   VM::GpuCodeRefusal changed_record{};const auto changed=observed(run,2,false,acquired,changed_record);ok=unchanged_prefix() && ok && first==Status::Ready && changed==Status::CoherenceUnavailable && site_is(changed_record,"pm4_prefix.identity.submit",Status::CoherenceUnavailable) && changed_record.details[0]==1 && changed_record.details[1]==2 && !acquired && !run.HasScalarPendingForTest();
  }
  {
   int64_t guard_physical=0; void* guard=nullptr;
   const bool guard_allocated=VM::KernelAllocateDirectMemory(0,0x200000000,0x4000,0x4000,3,&guard_physical)==0;
   const bool guard_mapped=guard_allocated && VM::KernelMapDirectMemory(&guard,0x4000,3,0,guard_physical,0x4000)==0 && guard;
   Pm4Execution run;ok=begin(run) && ok;bool acquired=false;VM::GpuCodeRefusal first_record{};const auto first=observed(run,1,false,acquired,first_record);
   const auto deadline=run.ScalarPendingDeadlineForTest();
   Pm4Execution queued(std::move(run));
   const bool constructed=queued.HasScalarPendingForTest() && !run.HasScalarPendingForTest() && !run.HasGuestRoot() && queued.ScalarPendingDeadlineForTest()==deadline;
   Pm4Execution resumed;resumed=std::move(queued);
   const bool assigned=resumed.HasScalarPendingForTest() && !queued.HasScalarPendingForTest() && !queued.HasGuestRoot() && resumed.ScalarPendingDeadlineForTest()==deadline && resumed.RetryState().offset==10;
   const auto private_page=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-prefix-unrelated");
   ok=private_page && VM::FreeGuestMemory(private_page,0x4000) && ok;
   int guard_result=-1;
   ok=guard_mapped && !VM::MprotectGuest(reinterpret_cast<uint64_t>(guard),0x4000,0,GuestCodeOrThunkForTest,&guard_result) && guard_result==0 && ok;
   VM::GpuCodeRefusal disjoint_record{};const auto disjoint=observed(resumed,1,false,acquired,disjoint_record);
   ok=unchanged_prefix() && ok && disjoint==Status::Ready && acquired && !disjoint_record.site && resumed.ScalarPendingDeadlineForTest()==deadline;
   // A Direct mutation on another page of the same storage touches no view of the root or the label.
   const int unrelated=VM::KernelMprotect(reinterpret_cast<void*>(alias+0x8000),0x4000,0x23);
   VM::GpuCodeRefusal unrelated_record{};const auto unrelated_status=observed(resumed,1,false,acquired,unrelated_record);
   ok=unchanged_prefix() && ok && unrelated==0 && unrelated_status==Status::Ready && acquired && !unrelated_record.site;
   // A lost history window cannot prove the root and the label: each private allocation records at least two changes.
   // A change on a live view of the root cannot be staged here: the retained root makes that mutation EBUSY first.
   int changed=0;
   for(int i=0;i<300 && !changed;++i) { const auto page=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-prefix-history");changed=page && VM::FreeGuestMemory(page,0x4000) ? 0 : 1; }
   VM::GpuCodeRefusal stale_record{};const auto stale=observed(resumed,1,false,acquired,stale_record);
   const auto& details=stale_record.details;
   const bool identity=details[2]==10 && details[3]==uint64_t(release_first ? 8 : 5) && details[4]==0 && details[5]==prefix_at && details[6]==1 && details[7]==label && details[8]==image[11];
   ok=unchanged_prefix() && ok && first==Status::Ready && deadline!=std::chrono::steady_clock::time_point{} && constructed && assigned && changed==0 && stale==Status::CoherenceUnavailable && site_is(stale_record,"pm4_prefix.qualify.generation",Status::CoherenceUnavailable) && details[0]!=details[1] && details[1]-details[0]>512 && details[9]==0 && stale_record.literal && std::string_view(stale_record.literal)=="unprovable" && identity && !acquired && !resumed.HasScalarPendingForTest() && resumed.RetryState().offset==10;
   if(guard_mapped) ok=(VM::KernelMunmap(reinterpret_cast<uint64_t>(guard),0x4000)==0) && ok;
   if(guard_allocated) ok=(VM::KernelReleaseDirectMemory(guard_physical,0x4000)==0) && ok;
  }
  {
   Pm4Execution empty;bool acquired=false;VM::GpuCodeRefusal absent_record{};const auto absent=observed(empty,1,false,acquired,absent_record);
   Pm4Execution run;ok=begin(run) && ok;VM::GpuCodeRefusal selected_record{};const auto selected=observed(run,1,false,acquired,selected_record);const bool pending=run.HasScalarPendingForTest();run.RetainGuestRoot({});VM::GpuCodeRefusal replaced_record{};const auto replaced=observed(run,1,false,acquired,replaced_record);
   ok=unchanged_prefix() && ok && selected==Status::Ready && pending && absent==Status::CoherenceUnavailable && replaced==Status::UnsupportedDomain && !replaced_record.site && !replaced_record.claimed && !acquired && !run.HasScalarPendingForTest() && !run.HasGuestRoot() && run.RetryState().offset==10;
  }
  {
   const auto real=VM::RetainDirectPm4Root(prefix_at,root_words);
   const std::shared_ptr<const VM::DirectPm4ReadLease> empty;
   // A non-null aliasing pointer with no strong control block is not an owner.
   Pm4Execution invalid(std::shared_ptr<const VM::DirectPm4ReadLease>(empty,real.get()));
   const auto consumed=invalid.ConsumePrefixNopForTest();bool acquired=false;
   VM::GpuCodeRefusal status_record{};const auto status=observed(invalid,1,false,acquired,status_record);
   bool recursive_acquired=false;Status recursive;
   {
    VM::GpuCodeRefusalScope scope(status_record);VM::GpuCodeRefusalInvocation ownership;
    std::array<unsigned char,sizeof(status_record)> first{};std::memcpy(first.data(),&status_record,sizeof(status_record));
    recursive=invalid.ProbePm4PrefixForTest(1,false,recursive_acquired);
    prefix_scopes=VM::g_gpu_code_refusal==&status_record && status_record.claimed && std::memcmp(&status_record,first.data(),sizeof(status_record))==0 && prefix_scopes;
   }
   ok=unchanged_prefix() && ok && bool(real) && consumed==Status::Ready && status==Status::CoherenceUnavailable && site_is(status_record,"pm4_prefix.acquire.owner_control_block",Status::CoherenceUnavailable) && status_record.details[2]==1 && status_record.details[3]==1 && !acquired && recursive==Status::CoherenceUnavailable && !recursive_acquired && VM::g_gpu_code_refusal==prefix_tls;
  }
  } catch(...) { (void)restore();throw; }
  // Every new owner, lease and transaction above is gone before restoration and assertions.
  const bool restored=restore();
  return ok && restored && prefix_scopes && VM::g_gpu_code_refusal==prefix_tls && (!prefix_tls || std::memcmp(prefix_tls,prefix_tls_bytes.data(),sizeof(*prefix_tls))==0);
 };
 const bool write_prefix=prefix_ok && passage(false);
 const bool release_prefix=prefix_ok && passage(true);
 const bool history_unchanged=VM::TryReadBacking(view+0x1fc,historical_root_after.data(),sizeof(historical_root_after)) && historical_root_after==historical_root && VM::TryReadBacking(view+0x3ffc,historical_target_after.data(),sizeof(historical_target_after)) && historical_target_after==historical_target && VM::TryReadBacking(view+0x27c,historical_cell_after.data(),sizeof(historical_cell_after)) && historical_cell_after==historical_cell;
 Check(prefix_ok && write_prefix && release_prefix && history_unchanged,"consumed NOP10 admits Write5 and Release8 prefix leases; real renderer-absent Wait refuses five with no store/advance; moves retain deadline and stale-generation refusal; root reset refuses before acquisition; complete zone restored");
 {
  auto image=prefix_preimage;
  const auto dst=prefix_alias+0x50;
  std::array<uint32_t,6> words{0xc0043700u,0x00100200u,uint32_t(dst),uint32_t(dst>>32),1,0};
  const auto qualify=[&](std::span<const uint32_t> packet) {
   std::copy(packet.begin(),packet.end(),image.begin()+1);
   if(!VM::TryWriteBacking(prefix_at-4,image.data(),sizeof(image))) return false;
   const auto root=VM::RetainDirectPm4Root(prefix_at,uint32_t(packet.size()));
   VM::DirectCpuLease packet_lease;
   const auto readable=VM::AcquireDirectCpuPm4ReadSpan(prefix_at,packet.size_bytes(),packet_lease);
   VM::DirectGpuResourceRequest request{dst-dst%TRACKER_PAGE_SIZE,TRACKER_PAGE_SIZE,VM::DirectGpuResourceAccess::Write};
   request.pm4_write={dst,VM::DirectPm4WriteDataSize(packet)};
   VM::DirectGpuResourceBatch owner;
   const auto clear=VM::AcquireDirectGpuResourceBatch({&request,1},owner,{},{},{},&packet_lease);
   const bool covered=owner.CanonicalAddress(dst,request.pm4_write.size)==dst;
   const bool gpu_write=owner.ContainsBacking(dst,request.pm4_write.size,true);
   const bool qualified=root && readable==Status::Ready && clear==Status::Ready && covered && gpu_write==(packet.size()>5);
   owner={};
   request.pm4_write.address=prefix_alias+packet.size_bytes()-sizeof(uint32_t);
   VM::GpuCodeRefusal refusal{};
   VM::GpuCodeRefusalScope scope(refusal);
   const auto overlap=VM::AcquireDirectGpuResourceBatch({&request,1},owner,{},{},{},&packet_lease);
   const bool unchanged=VM::TryReadBacking(prefix_at-4,prefix_after.data(),sizeof(prefix_after)) && prefix_after==image &&
                        VM::TryReadBacking(prefix_alias-4,prefix_alias_after.data(),sizeof(prefix_alias_after)) && prefix_alias_after==image;
   return qualified && overlap==Status::CoherenceUnavailable && site_is(refusal,"write_data.pm4_physical",overlap) && owner.Leases().empty() && unchanged;
  };
  const bool block=qualify(words);
  words[0]=0xc0033700u;
  const bool scalar=qualify(std::span(words).first(5));
  const bool restored=VM::TryWriteBacking(prefix_at-4,prefix_preimage.data(),sizeof(prefix_preimage));
  Check(block && scalar && restored,
        "WRITE_DATA batch admits disjoint scalar and block stores through a Direct alias, refuses physical overlap, and leaves both views unchanged at admission");
 }
 // Cache/pending publication and actual post-retirement stores remain NOT_RUN_CPU: no renderer seam is fabricated.

 const uint64_t at=view+0x200,target=view+0x4000; const std::array<uint32_t,2> nop{0xc0001000u,0};
 const std::vector<uint32_t> release{0xc0061060u,0x00000528u,0x20010000u,uint32_t(target),uint32_t(target>>32),0x12345678u,0,0};
 Check(Pm4Execution::GuestPacketSupported(nop,true) && Pm4Execution::GuestPacketSupported(release,true),"retry NOP and existing Release32 admitted separately");
 std::array<uint32_t,12> literal{}; literal.front()=0xa5a5a5a5u; literal.back()=0x5a5a5a5au; std::copy(nop.begin(),nop.end(),literal.begin()+1); std::copy(release.begin(),release.end(),literal.begin()+3);
 const std::array<uint32_t,6> cell{0xa5a5a5a5u,0xfeedfaceu,0x11223344u,0x55667788u,0x99aabbccu,0x5a5a5a5au}; std::array<uint32_t,12> after{}; std::array<uint32_t,6> cell_after{};
 Check(VM::TryWriteBacking(at-4,literal.data(),sizeof(literal)) && VM::TryWriteBacking(target-4,cell.data(),sizeof(cell)),"retry ten-dword root and disjoint target have exterior canaries");
 const uint64_t refused_cell=at+0x80; std::array<uint32_t,3> refused_preimage{},refused_after{};
 Check(VM::TryReadBacking(refused_cell-4,refused_preimage.data(),sizeof(refused_preimage)),"WriteData refusal cell and neighbors use their untouched preimage as canaries");
 auto owner=VM::RetainDirectPm4Root(at,10); Check(bool(owner),"retry owned root"); Pm4Execution execution;
 const auto same_text=[](const char* a,const char* b) { return a==b || (a && b && std::strcmp(a,b)==0); };
 const auto same_refusal=[&](const VM::GpuCodeRefusal& a,const VM::GpuCodeRefusal& b) {
  return same_text(a.site,b.site) && same_text(a.fields,b.fields) && same_text(a.literal,b.literal) && same_text(a.inventory_branch,b.inventory_branch) && a.cs==b.cs && a.index==b.index && a.count==b.count && a.bytes==b.bytes && a.type==b.type && a.domain==b.domain && a.selected_generation==b.selected_generation && a.current_generation==b.current_generation && a.details==b.details && a.metadata==b.metadata && a.status==b.status && a.claimed==b.claimed && a.resumed==b.resumed && a.domain_present==b.domain_present && a.selected_generation_present==b.selected_generation_present && a.current_generation_present==b.current_generation_present;
 };
 VM::GpuCodeRefusal refused{},first_refusal{},nested{},outer{},neutral{},ready_record{},expected_refusal{},expected_nested{},mixed_record{},exact_record{},null_record{},empty_record{};
 outer.site="fixture.outer"; outer.fields="outer"; outer.literal="literal"; outer.inventory_branch="branch"; outer.cs=1; outer.index=2; outer.count=3; outer.bytes=4; outer.type=5; outer.domain=6; outer.selected_generation=7; outer.current_generation=8; outer.details={10,11,12,13,14,15,16,17,18,19}; outer.metadata=VM::GpuCodeRefusal::Metadata::Selected; outer.status=Status::UnsupportedDomain; outer.claimed=true; outer.resumed=true; outer.domain_present=true; outer.selected_generation_present=true; outer.current_generation_present=true;
 neutral.claimed=true; const auto outer_before=outer,neutral_before=neutral; auto* const binding_before=VM::g_gpu_code_refusal;
 expected_refusal.site="acquire.pm4_physical"; expected_refusal.fields="physical,size,address,width,first_root_address,first_root_physical,first_root_bytes,page_overlap_count,exact_overlap_count,relation_bits"; expected_refusal.details={physical,Libs::Graphics::TRACKER_PAGE_SIZE,refused_cell,sizeof(uint32_t),at,physical+0x200,10*sizeof(uint32_t),1,0,VM::DirectPm4ContextUsable|VM::DirectPm4OwnPage|VM::DirectPm4FirstIsOwn}; expected_refusal.status=Status::CoherenceUnavailable;
 expected_nested.site="fixture.write_data.first"; expected_nested.fields="ten_scalars"; expected_nested.literal="FIRST_PM4_LITERAL"; expected_nested.details={1,2,3,4,5,6,7,8,9,10}; expected_nested.status=Status::CoherenceUnavailable;
 Status refused_status=Status::InvalidRange,second_status=Status::InvalidRange,nested_status=Status::InvalidRange,nested_second_status=Status::InvalidRange,unbound_status=Status::InvalidRange;
 Status mixed_status=Status::InvalidRange,exact_status=Status::InvalidRange,null_status=Status::InvalidRange,empty_status=Status::InvalidRange;
 bool nested_restored=false,outer_restored=false,unbound_masked=false,refusal_tls_restored=false,foreign_retained=false,observation_tls_restored=true;
 {
  const auto current_owner=owner; execution.RetainGuestRoot(std::move(owner));
  const auto observe=[&](uint64_t address,const std::shared_ptr<const VM::DirectPm4ReadLease>* context,VM::GpuCodeRefusal& snapshot) {
   Status status=Status::InvalidRange; VM::GpuCodeRefusal record{};
   { VM::DirectCpuLease lease; VM::GpuCodeRefusalScope scope(record); status=VM::AcquireDirectCpu(address,Access::Write32,lease,context); }
   snapshot=record; observation_tls_restored=observation_tls_restored && VM::g_gpu_code_refusal==binding_before; return status;
  };
  {
   VM::GpuCodeRefusalScope outer_scope(outer);
   {
    VM::DirectCpuLease refused_lease; VM::GpuCodeRefusal record{}; VM::GpuCodeRefusalScope scope(record);
    refused_status=VM::AcquireDirectCpu(refused_cell,Access::Write32,refused_lease,&current_owner); first_refusal=record;
    second_status=VM::GpuCodeRefuse("fixture.write_data.second","none",{},nullptr,nullptr,Status::CoherenceUnavailable);
    { VM::GpuCodeRefusalScope nested_scope(nested);
     nested_status=VM::GpuCodeRefuse(expected_nested.site,expected_nested.fields,expected_nested.details,expected_nested.literal,nullptr,Status::CoherenceUnavailable);
     nested_second_status=VM::GpuCodeRefuse("fixture.write_data.ignored","none",{},nullptr,nullptr,Status::CoherenceUnavailable);
    }
    nested_restored=VM::g_gpu_code_refusal==&record; refused=record;
   }
   outer_restored=VM::g_gpu_code_refusal==&outer;
  }
  refusal_tls_restored=VM::g_gpu_code_refusal==binding_before;
  {
   const auto foreign_owner=VM::RetainDirectPm4Root(alias+0x280,1); foreign_retained=bool(foreign_owner);
   mixed_status=observe(refused_cell,&current_owner,mixed_record);
  }
  exact_status=observe(alias+0x200,&current_owner,exact_record);
  null_status=observe(refused_cell,nullptr,null_record);
  const std::shared_ptr<const VM::DirectPm4ReadLease> empty_owner;
  empty_status=observe(refused_cell,&empty_owner,empty_record);
 }
 { VM::GpuCodeRefusalScope neutral_scope(neutral); VM::GpuCodeRefusalInvocation unbound;
  unbound_masked=VM::g_gpu_code_refusal==nullptr; unbound_status=VM::GpuCodeRefuse("fixture.write_data.unbound","none",{},nullptr,nullptr,Status::CoherenceUnavailable);
 }
 const bool neutral_tls_restored=VM::g_gpu_code_refusal==binding_before;
 execution.InitRetryForTest(2,true); const auto refusal_before=execution.RetryState();
 const bool refusal_suspended=CommandProcessor::SuspendPm4ForTest(execution,refused_status); const auto refusal_state=execution.RetryState();
 auto expected_mixed=expected_refusal,expected_exact=expected_refusal,expected_unknown=expected_refusal;
 expected_mixed.details[7]=2; expected_mixed.details[8]=1; expected_mixed.details[9]|=VM::DirectPm4ForeignPage|VM::DirectPm4ForeignExact;
 expected_exact.details[2]=alias+0x200; expected_exact.details[8]=1; expected_exact.details[9]|=VM::DirectPm4OwnExact;
 expected_unknown.details[9]=0;
 std::array<uint32_t,12> alias_root_after{}; std::array<uint32_t,3> alias_refused_after{}; std::array<uint32_t,6> alias_target_after{};
 const bool observation_canaries=VM::TryReadBacking(at-4,after.data(),sizeof(after)) && after==literal && VM::TryReadBacking(target-4,cell_after.data(),sizeof(cell_after)) && cell_after==cell && VM::TryReadBacking(refused_cell-4,refused_after.data(),sizeof(refused_after)) && refused_after==refused_preimage && VM::TryReadBacking(alias+0x200-4,alias_root_after.data(),sizeof(alias_root_after)) && alias_root_after==literal && VM::TryReadBacking(alias+0x280-4,alias_refused_after.data(),sizeof(alias_refused_after)) && alias_refused_after==refused_preimage && VM::TryReadBacking(alias+0x4000-4,alias_target_after.data(),sizeof(alias_target_after)) && alias_target_after==cell;
 Check(foreign_retained && mixed_status==Status::CoherenceUnavailable && same_refusal(mixed_record,expected_mixed) && exact_status==Status::CoherenceUnavailable && same_refusal(exact_record,expected_exact),"real foreign exact root is counted after first own page-only root; released foreign root is absent from own exact alias refusal");
 Check(null_status==Status::CoherenceUnavailable && empty_status==Status::CoherenceUnavailable && same_refusal(null_record,expected_unknown) && same_refusal(empty_record,null_record) && observation_tls_restored && observation_canaries,"null and empty owners have identical ten scalars and all refusal metadata, zero relation bits and intact root cell target and alias canaries");
 std::vector<uint32_t> initial{0xfeedface},output{0xfeedface}; Check(execution.SnapshotGuestPacket(2,initial)==Status::Ready && initial==release,"retry owned exact Release32 at offset two before contention");
 VM::DirectCpuLease lease; Check(VM::AcquireDirectCpu(target,Access::Write32,lease)==Status::Ready,"retry output has a real preacquired scalar lease");
 const auto victim=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-pm4-disjoint-mutation"); Check(victim && (victim+0x4000<=view || victim>=view+0x810000),"retry VM mutation separate virtual storage");
 VM::VirtualQueryInfo victim_info{}; Check(VM::KernelVirtualQuery(reinterpret_cast<void*>(victim),0,&victim_info,sizeof(victim_info))==0 && !victim_info.is_direct && victim%0x4000==0,"retry Runtime allocation has no shared Direct physical backing");
 auto dcc_desc=cmask_desc; dcc_desc.info.pixel_format=vk::Format::eR16G16B16A16Sfloat; dcc_desc.info.guest_format=Prospero::BufferFormat::k16_16_16_16Float; dcc_desc.info.bytes_per_block=8; dcc_desc.info.UpdateSize(); dcc_desc.view_info.format=vk::Format::eR16G16B16A16Sfloat;
 TileSizeAlign dcc_layout{}; Check(TileGetDccSize(64,64,1,8,1,dcc_desc.info.tile_mode,dcc_layout,0) && dcc_layout.size<=0x4000 && dcc_layout.align && (cmask_desc.info.metadata.range.address-0x4000)%dcc_layout.align==0,"retry DCC layout fits separate mapped metadata page");
 dcc_desc.info.metadata.kind=ImageMetadataKind::Dcc; dcc_desc.info.metadata.range={cmask_desc.info.metadata.range.address-0x4000,dcc_layout.size};
 GuestCmaskClear pending_cmask,pending_dcc; const char* cmask_retry=nullptr; const char* dcc_retry=nullptr;
 Pm4RetryBarrier barrier; barrier.address=victim;
 bool wake_armed_while_busy=false;
 int mutation=-1; bool entered=false,transitioned=false,scalar_transitioned=false,fill_transitioned=false,draw_transitioned=false,cleaned=false; Status blocked=Status::InvalidRange,scalar_blocked=Status::InvalidRange,fill_blocked=Status::InvalidRange,draw_blocked=Status::InvalidRange; Pm4Execution::RetryStateForTest state{},scalar_state{},fill_state{},draw_state{}; VM::DirectCpuLease fill_lease,draw_lease; std::thread worker; std::exception_ptr worker_error; std::atomic<bool> exited{false};
 const auto cleanup=[&] {
  { std::unique_lock lock(barrier.mutex); barrier.released=true; barrier.changed.notify_all();
   if(worker.joinable() && !barrier.changed.wait_for(lock,std::chrono::seconds(2),[&] { return exited.load(std::memory_order_acquire); })) { std::fprintf(stderr,"PM4_RETRY_WORKER_EXIT_TIMEOUT cleanup=NOT_COMPLETED\n"); std::_Exit(12); }
  }
  if(worker.joinable()) worker.join();
  VM::DirectCpuMutationHookForTest(nullptr); pm4_retry_barrier=nullptr; cleaned=true;
 };
 const auto unchanged=[&] { return VM::TryReadBacking(at-4,after.data(),sizeof(after)) && after==literal && VM::TryReadBacking(target-4,cell_after.data(),sizeof(cell_after)) && cell_after==cell; };
 execution.InitRetryForTest(2,true);
 try {
  pm4_retry_barrier=&barrier;
  VM::DirectCpuMutationHookForTest(+[](uint64_t address,uint64_t size) {
   auto* b=pm4_retry_barrier; if(!b || address!=b->address || size!=0x4000) return;
   std::unique_lock lock(b->mutex); b->entered=true; b->changed.notify_all();
   if(!b->changed.wait_for(lock,std::chrono::seconds(2),[&] { return b->released; })) b->timed_out=true;
  });
  worker=std::thread([&] {
   try { mutation=VM::KernelMunmap(victim,0x4000); } catch(...) { worker_error=std::current_exception(); }
   { std::lock_guard lock(barrier.mutex); exited.store(true,std::memory_order_release); barrier.changed.notify_all(); }
  });
  { std::unique_lock lock(barrier.mutex); entered=barrier.changed.wait_for(lock,std::chrono::seconds(2),[&] { return barrier.entered; }); }
  // No allocations, checks, canary reads or blocking VM API while the worker holds the outer VM mutex.
  if(entered) {
   cmask_retry=TextureCache::PlanGuestCmaskClear(cmask_desc,pending_cmask);
   dcc_retry=TextureCache::PlanGuestDccZeroClear(dcc_desc,cmask_desc.info.metadata.range.address,cmask_desc.info.metadata.range.size,pending_dcc);
   draw_blocked=VM::AcquireDirectGpuDrawWriteSpan(target,16,draw_lease); draw_transitioned=CommandProcessor::SuspendPm4ForTest(execution,draw_blocked); draw_state=execution.RetryState();
   fill_blocked=VM::AcquireDirectGpuWriteSpan(target,16,fill_lease); fill_transitioned=CommandProcessor::SuspendPm4ForTest(execution,fill_blocked); fill_state=execution.RetryState();
   scalar_blocked=VM::AcquireDirectCpu(target,Access::Write32,lease); scalar_transitioned=CommandProcessor::SuspendPm4ForTest(execution,scalar_blocked); scalar_state=execution.RetryState();
   blocked=execution.SnapshotGuestPacket(2,output); transitioned=execution.SuspendForRetryForTest(blocked); state=execution.RetryState();
   wake_armed_while_busy=VM::ArmPm4MemoryWake();
   VM::DisarmPm4MemoryWake();
  }
  cleanup();
  if(worker_error) std::rethrow_exception(worker_error);
 } catch(...) { if(!cleaned) cleanup(); throw; }
 Check(entered && !barrier.timed_out && mutation==0,"retry barrier always released joined and hook restored before checks");
 Check(wake_armed_while_busy && !VM::ArmPm4MemoryWake(),"PM4 wake arms under contention and offers immediate retry after release");
 Check(cmask_retry==TextureCache::kGuestPlanRetry && dcc_retry==TextureCache::kGuestPlanRetry && !pending_cmask.ready && !pending_dcc.ready && pending_cmask.bytes.empty() && pending_dcc.bytes.empty() && pending_dcc.auxiliary_bytes.empty() && unchanged(),"real CMASK and DCC plans preserve retry identity without metadata reads or target effects under VM contention");
 Check(draw_blocked==Status::RetryMutation && draw_transitioned && draw_state.root==at && draw_state.depth==1 && draw_state.offset==2 && draw_state.suspended && draw_state.progress,"real draw target VM retry drives production suspension preserving root cursor and prior progress");
 Check(fill_blocked==Status::RetryMutation && fill_transitioned && fill_state.root==at && fill_state.depth==1 && fill_state.offset==2 && fill_state.suspended && fill_state.progress,"real fill destination VM retry drives production decision preserving root cursor and prior progress");
 Check(scalar_blocked==Status::RetryMutation && scalar_transitioned && scalar_state.root==at && scalar_state.depth==1 && scalar_state.offset==2 && scalar_state.suspended && scalar_state.progress,"real scalar VM retry drives production decision preserving root cursor and prior progress");
 Check(blocked==Status::RetryMutation && output==std::vector<uint32_t>{0xfeedface} && transitioned && state.root==at && state.depth==1 && state.offset==2 && state.suspended && state.progress,"real packet-copy VM retry preserves output owner cursor and prior progress");
 Check(unchanged(),"retry root target and all exterior canaries unchanged after worker release");
 Check(VM::KernelMprotect(reinterpret_cast<void*>(alias+0x4000),0x4000,0x23)==0 && unchanged(),"refused Acquire clears preacquired output lease without reading invalid getters");
 const auto decision=[&](Status status,bool expected,bool progress) {
  execution.InitRetryForTest(2,progress); const bool result=CommandProcessor::SuspendPm4ForTest(execution,status); const auto observed=execution.RetryState();
  Check(result==expected && observed.root==at && observed.depth==1 && observed.offset==2 && observed.suspended==expected && observed.progress==progress,"production guest decision only suspends exact retry statuses");
  execution.InitRetryForTest(2,progress); const bool shared=execution.SuspendForRetryForTest(status); const auto packet_state=execution.RetryState();
  Check(shared==expected && packet_state.root==at && packet_state.depth==1 && packet_state.offset==2 && packet_state.suspended==expected && packet_state.progress==progress,"shared packet and register retry transition only suspends exact retry statuses");
 };
 execution.InitRetryForTest(2,true);
 Check(execution.SnapshotGuestPacket(2,output)==Status::Ready && output==initial && output==release && execution.GuestRootAddress()==at,"same exact Release32 at offset two becomes Ready after disjoint VM mutation");
 {
  VM::DirectCpuLease ready; Check(VM::AcquireDirectCpu(target,Access::Write32,ready)==Status::Ready && VM::PrepareDirectCpu(ready)==Status::Ready,"same target scalar Acquire and Prepare become Ready after mutation");
  const bool suspended=CommandProcessor::SuspendPm4ForTest(execution,Status::Ready); const auto resumed=execution.RetryState();
  Check(!suspended && resumed.root==at && resumed.depth==1 && resumed.offset==2 && !resumed.suspended && resumed.progress,"Ready preserves root offset and progress without suspension or cursor advance");
  const auto effects=VM::DirectPm4MutationCallsForTest();
  Check(VM::KernelMprotect(reinterpret_cast<void*>(alias+0x4000),0x4000,0x23)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::DirectPm4MutationCallsForTest()==effects && unchanged(),"Ready scalar lease excludes physical alias mutation before effects");
  const auto retirement=VM::WaitDirectCpuWriteCompletion(ready); if(retirement==Status::Ready) ready.Store32(release[5]);
  Check(retirement==Status::CoherenceUnavailable && unchanged(),"CPU nonready retirement blocks scalar release store and preserves sentinels");
 }
 {
  VM::DirectCpuLease ready; const auto status=VM::AcquireDirectGpuWriteSpan(target,16,ready); Check(status==Status::Ready,"same fill destination span becomes Ready after VM cleanup and scalar lease destruction");
  execution.InitRetryForTest(2,true); const bool suspended=CommandProcessor::SuspendPm4ForTest(execution,status); const auto resumed=execution.RetryState();
  Check(!suspended && resumed.root==at && resumed.depth==1 && resumed.offset==2 && !resumed.suspended && resumed.progress,"Ready fill acquisition preserves same packet root offset and progress without suspension");
  const auto effects=VM::DirectPm4MutationCallsForTest();
  Check(VM::KernelMprotect(reinterpret_cast<void*>(alias+0x4000),0x4000,0x23)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::DirectPm4MutationCallsForTest()==effects && unchanged(),"Ready fill span excludes physical alias mutation before effects and preserves all six target words");
 }
 {
  VM::DirectCpuLease ready; const auto status=VM::AcquireDirectGpuDrawWriteSpan(target,16,ready); Check(status==Status::Ready && VM::PrepareDirectCpu(ready)==Status::Ready,"same draw target acquires and prepares after VM mutation");
  execution.InitRetryForTest(2,true); const bool suspended=CommandProcessor::SuspendPm4ForTest(execution,status); const auto resumed=execution.RetryState();
  Check(!suspended && resumed.root==at && resumed.depth==1 && resumed.offset==2 && !resumed.suspended && resumed.progress,"Ready draw target preserves same root cursor and progress without suspension");
  const auto effects=VM::DirectPm4MutationCallsForTest(); Check(VM::KernelMprotect(reinterpret_cast<void*>(alias+0x4000),0x4000,0x23)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::DirectPm4MutationCallsForTest()==effects && unchanged(),"Ready draw lease blocks alias mutation before effects and preserves target canaries");
 }
 Check(VM::KernelMprotect(reinterpret_cast<void*>(alias+0x4000),0x4000,0x23)==0 && unchanged(),"same physical alias mutation succeeds only after Ready lease destruction");
 decision(Status::RetryAuthority,true,false); decision(Status::Ready,false,false); decision(Status::InvalidRange,false,true); decision(Status::AccessDenied,false,true); decision(Status::UnsupportedDomain,false,true); decision(Status::CoherenceUnavailable,false,true); decision(Status::RetryMutation,true,false);
 Check(unchanged(),"retry root target and canaries unchanged until root release"); execution.ReleaseGuestRoot();
 Status released_status=Status::InvalidRange;
 { VM::DirectCpuLease released_lease; VM::GpuCodeRefusalScope scope(ready_record); released_status=VM::AcquireDirectCpu(refused_cell,Access::Write32,released_lease); }
 Check(refused_status==Status::CoherenceUnavailable && same_refusal(first_refusal,expected_refusal) && same_refusal(refused,first_refusal) && second_status==Status::CoherenceUnavailable,"real Write32 Acquire refusal records exact PM4 physical envelope and first refusal wins without changing status");
 Check(nested_status==Status::CoherenceUnavailable && nested_second_status==Status::CoherenceUnavailable && same_refusal(nested,expected_nested) && nested_restored && outer_restored && refusal_tls_restored && same_refusal(outer,outer_before),"fresh nested WriteData scope restores every outer semantic field including claimed");
 Check(unbound_masked && unbound_status==Status::CoherenceUnavailable && same_refusal(neutral,neutral_before) && neutral_tls_restored,"unbound refusal preserves status without consuming an exterior record");
 Check(!refusal_suspended && refusal_before.root==at && refusal_before.depth==1 && refusal_before.offset==2 && !refusal_before.suspended && refusal_before.progress && refusal_state.root==refusal_before.root && refusal_state.depth==refusal_before.depth && refusal_state.offset==refusal_before.offset && refusal_state.suspended==refusal_before.suspended && refusal_state.progress==refusal_before.progress,"real CoherenceUnavailable never suspends or advances the initialized PM4 execution");
 Check(released_status==Status::Ready && same_refusal(ready_record,VM::GpuCodeRefusal{}) && VM::g_gpu_code_refusal==binding_before && VM::TryReadBacking(refused_cell-4,refused_after.data(),sizeof(refused_after)) && refused_after==refused_preimage && unchanged(),"same cell acquires Ready after historical root release with all new leases destroyed and three cell words plus twelve root words untouched");
 // Drive the production PM4 request lifetime with a real owned packet and a simulated clock.
 const std::array<uint32_t,9> compute_literal{0xa5a5a5a5u,0x80000000u,0x80000000u,0xc0031500u,30,17,1,0x41,0x5a5a5a5au};
 bool compute_budget_ok=false;
 const auto restore_compute=[&] { return VM::TryWriteBacking(prefix_at-4,prefix_preimage.data(),sizeof(prefix_preimage)) && VM::TryReadBacking(prefix_at-4,prefix_after.data(),sizeof(prefix_after)) && prefix_after==prefix_preimage && VM::TryReadBacking(prefix_alias-4,prefix_alias_after.data(),sizeof(prefix_alias_after)) && prefix_alias_after==prefix_alias_preimage; };
 try {
  VM::GpuCodeRefusal compute_refusal{};VM::GpuCodeRefusalScope scope(compute_refusal);
  bool ok=VM::TryWriteBacking(prefix_at-4,compute_literal.data(),sizeof(compute_literal));
  Pm4Execution compute(VM::RetainDirectPm4Root(prefix_at,7));compute.InitRetryForTest(2,true);
  std::vector<uint32_t> packet;
  ok=ok && compute.SnapshotGuestPacket(2,packet)==Status::Ready && packet==std::vector<uint32_t>(compute_literal.begin()+3,compute_literal.end()-1);
  const auto t0=std::chrono::steady_clock::now();GpuCodeRequest request;std::chrono::steady_clock::time_point deadline;
  ok=ok && compute.PrepareGpuCodeRequest(41,packet,t0,request,deadline)==Status::Ready && request.Valid() && request.root==prefix_at && request.offset==2 && deadline==t0+Libs::LibKernel::Memory::GuestStallLimit;
  const auto selected=request;const auto fixed_deadline=deadline;
  ok=ok && CommandProcessor::SuspendPm4ForTest(compute,Status::RetryMutation);
  const auto suspended=compute.RetryState();
  ok=ok && suspended.root==prefix_at && suspended.depth==1 && suspended.offset==2 && suspended.suspended && suspended.progress;
  compute.InitRetryForTest(2,true);
  ok=ok && compute.PrepareGpuCodeRequest(41,packet,t0+std::chrono::milliseconds(10),request,deadline)==Status::Ready && request==selected && deadline==fixed_deadline;
  { VM::DirectCpuLease probe;ok=ok && VM::AcquireDirectCpu(target,Access::Read32,probe)==Status::Ready; }
  ok=ok && CommandProcessor::SuspendPm4ForTest(compute,Status::RetryAuthority);
  Pm4Execution resumed=std::move(compute);resumed.InitRetryForTest(2,true);
  GpuCodeRequest refused_request;refused_request.submit=0xbad;const auto output_canary=refused_request;std::chrono::steady_clock::time_point refused_deadline{};
  const auto late=fixed_deadline+std::chrono::milliseconds(1);
  ok=ok && resumed.PrepareGpuCodeRequest(41,packet,late,refused_request,refused_deadline)==Status::CoherenceUnavailable && refused_request==output_canary && refused_deadline==std::chrono::steady_clock::time_point{};
  const auto expired=resumed.RetryState();ok=ok && expired.root==prefix_at && expired.depth==1 && expired.offset==2 && !expired.suspended && expired.progress;
  ok=ok && resumed.PrepareGpuCodeRequest(42,packet,late,request,deadline)==Status::Ready && request.submit==42 && deadline==late+Libs::LibKernel::Memory::GuestStallLimit;
  auto changed=packet;if(changed.size()>1) ++changed[1];
  ok=ok && resumed.CheckGpuCodeRequest(42,changed,late+std::chrono::milliseconds(1))==Status::CoherenceUnavailable;
  ok=ok && resumed.PrepareGpuCodeRequest(43,packet,late+std::chrono::milliseconds(2),request,deadline)==Status::Ready && request.submit==43 && deadline==late+std::chrono::milliseconds(2)+Libs::LibKernel::Memory::GuestStallLimit;
  resumed.FinishGpuCodeRequest();
  ok=ok && resumed.PrepareGpuCodeRequest(44,packet,late+std::chrono::milliseconds(3),request,deadline)==Status::Ready && request.submit==44 && deadline==late+std::chrono::milliseconds(3)+Libs::LibKernel::Memory::GuestStallLimit;
  resumed.ReleaseGuestRoot();resumed.RetainGuestRoot(VM::RetainDirectPm4Root(prefix_at,7));resumed.InitRetryForTest(2,true);
  ok=ok && resumed.PrepareGpuCodeRequest(45,packet,late+std::chrono::milliseconds(4),request,deadline)==Status::Ready && request.submit==45 && deadline==late+std::chrono::milliseconds(4)+Libs::LibKernel::Memory::GuestStallLimit;
  std::array<uint32_t,9> words{},alias_words{};
  ok=ok && VM::TryReadBacking(prefix_at-4,words.data(),sizeof(words)) && words==compute_literal && VM::TryReadBacking(prefix_alias-4,alias_words.data(),sizeof(alias_words)) && alias_words==compute_literal && unchanged();
  compute_budget_ok=ok;
 } catch(...) { (void)restore_compute();throw; }
 const bool compute_restored=restore_compute();
 Check(compute_budget_ok && compute_restored && VM::g_gpu_code_refusal==binding_before && unchanged(),"real PM4 request retains Q and D across both retry suspensions and move; expired reentry refuses before new preparation without output/advance; mismatch Ready and abandon close lifetime; new requests get fresh budgets; root target aliases and canaries restored");
 // ReleaseMem_wrapper=NOT_RUN ProcessPm4_scheduler=NOT_RUN GPU_retirement=NOT_RUN IRQ_delivery=NOT_RUN.
 Oracle("PM4_RETRY_TRANSITION_PASS");
}
inline void DirectAndPacketContracts(RuntimeLinker* linker) {
 { int64_t physical=0;constexpr uint64_t span=0x10000;Check(VM::KernelAllocateDirectMemory(0,0x200000000,span,0x4000,3,&physical)==0,"batch direct resource allocation");
  const auto map=[&] { void* result=nullptr;Check(VM::KernelMapDirectMemory(&result,span,0x33,0,physical,span)==0,"batch resource alias map");return reinterpret_cast<uint64_t>(result); };const auto read_view=map(),write_view=map();
#if defined(KYTY_FEX_GUEST)
  {
   void* reserved=nullptr;
   Check(VM::KernelReserveVirtualRange(&reserved,span,0,span)==0,"reserve a non-Direct inventory span");
   const VM::FiberProtectedRange entry{reinterpret_cast<uint64_t>(reserved),span,"alias_memo"};
   Check(VM::DirectAliasEntry(read_view,span,&entry,1)==-1 && VM::DirectAliasEntry(read_view,span,&entry,1)==-1,"repeat a complete non-Direct inventory lookup");
   Check(VM::KernelMapDirectMemory(&reserved,span,0x33,0x10,physical,span)==0 && reinterpret_cast<uint64_t>(reserved)==entry.address,"replace the reserved inventory span with a Direct view");
   Check(VM::DirectAliasEntry(read_view,span,&entry,1)==0,"a new physical alias invalidates the non-Direct inventory proof");
   Check(VM::KernelMunmap(entry.address,span)==0,"release the replacement inventory view");
  }
#endif
  Check(VM::KernelMprotect(reinterpret_cast<void*>(read_view),span,0x13)==0 && VM::KernelMprotect(reinterpret_cast<void*>(write_view),span,0x23)==0,"separate GPU read-only and write-only rights");
  {
   using Mode=Common::VirtualMemory::Mode;
   PageManager pages;
   constexpr auto scope_size=2*TRACKER_PAGE_SIZE;
   const auto page=write_view+TRACKER_PAGE_SIZE;
   const auto second=page+TRACKER_PAGE_SIZE;
   const auto protect=[&](int prot) { return VM::KernelMprotect(reinterpret_cast<void*>(write_view),span,prot)==0; };
   const auto host_has=[&](vm_prot_t expected,uint64_t address) {
    const auto host=Common::GuestMemory::HostAddress(address,TRACKER_PAGE_SIZE);
    mach_vm_address_t start=host;
    mach_vm_size_t bytes=0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count=VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object=MACH_PORT_NULL;
    const auto result=mach_vm_region(mach_task_self(),&start,&bytes,VM_REGION_BASIC_INFO_64,reinterpret_cast<vm_region_info_t>(&info),&count,&object);
    if(object!=MACH_PORT_NULL) mach_port_deallocate(mach_task_self(),object);
    return result==KERN_SUCCESS && start<=host && bytes>=TRACKER_PAGE_SIZE && host-start<=bytes-TRACKER_PAGE_SIZE && (info.protection&VM_PROT_ALL)==expected;
   };
   Check(protect(0x32),"Direct page has CPU_WRITE and GPU read/write rights");
   const bool initially_readable=host_has(VM_PROT_READ|VM_PROT_WRITE,page) && host_has(VM_PROT_READ|VM_PROT_WRITE,second);
   pages.SetGuestComputeScope(page,scope_size,true,Mode::Write,false);
   const bool gpu_reads=host_has(VM_PROT_READ,page) && host_has(VM_PROT_READ,second) && host_has(VM_PROT_READ|VM_PROT_WRITE,page-TRACKER_PAGE_SIZE) && host_has(VM_PROT_READ|VM_PROT_WRITE,second+TRACKER_PAGE_SIZE);
   const auto pending=pages.GpuScopeFault(page+8,PageFaultAccess::Write);
   const bool unrelated_store_clear=pages.GpuScopeFault(page-1,PageFaultAccess::Write).ticket==0 && !pages.GpuScopeFault(page+8,PageFaultAccess::Read).ticket;
   const auto pending_second=pages.GpuScopeFault(second+8,PageFaultAccess::Write);
   Check(page/TRACKER_REGION_SIZE==second/TRACKER_REGION_SIZE,"scope fixture pages share a tracker region");
   pages.UpdatePageWatchers<true>(second,TRACKER_PAGE_SIZE);
   pages.SetGuestComputeScope(page,scope_size,false,Mode::Write,false);
   const bool split_exit=host_has(VM_PROT_READ|VM_PROT_WRITE,page) && host_has(VM_PROT_READ,second) && !pages.GpuScopeFault(second+8,PageFaultAccess::Write).ticket;
   pages.UpdatePageWatchers<false>(second,TRACKER_PAGE_SIZE);
   Check(pending_second.ticket && pending_second.waiting && split_exit,"scope exit preserves a write watcher and resolves only restored per-page tickets");
   const bool restored_after_read=host_has(VM_PROT_READ|VM_PROT_WRITE,page) && host_has(VM_PROT_READ|VM_PROT_WRITE,second);
   const auto restored=pages.GpuScopeFault(page+8,PageFaultAccess::Write);
   pages.SetGuestComputeScope(page,scope_size,true,Mode::Write,true);
   const bool gpu_writes=host_has(VM_PROT_NONE,page) && host_has(VM_PROT_NONE,second);
   const auto pending_load=pages.GpuScopeFault(page+8,PageFaultAccess::Read);
   const auto blocked_store=pages.GpuScopeFault(page+8,PageFaultAccess::Write);
   const bool unrelated_load_clear=!pages.GpuScopeFault(page-1,PageFaultAccess::Read).ticket && !pages.GpuScopeFault(page-1,PageFaultAccess::Write).ticket;
   pages.SetGuestComputeScope(page,scope_size,false,Mode::Write,true);
   const bool restored_after_write=host_has(VM_PROT_READ|VM_PROT_WRITE,page) && host_has(VM_PROT_READ|VM_PROT_WRITE,second);
   const auto restored_load=pages.GpuScopeFault(page+8,PageFaultAccess::Read);
   const auto restored_store=pages.GpuScopeFault(page+8,PageFaultAccess::Write);
   RegionBits watched{};
   watched.Set((page%TRACKER_REGION_SIZE)/TRACKER_PAGE_SIZE);
   const auto region=page-page%TRACKER_REGION_SIZE;
   pages.UpdatePageWatchersForRegion<true,true>(region,watched);
   const bool invalidated=host_has(VM_PROT_NONE,page) && !pages.GpuScopeFault(page+8,PageFaultAccess::Read).ticket && !pages.GpuScopeFault(page+8,PageFaultAccess::Write).ticket;
   pages.UpdatePageWatchersForRegion<false,true>(region,watched);
   Check(protect(0x31),"Direct page has CPU_READ but no CPU_WRITE");
   pages.SetGuestComputeScope(page,TRACKER_PAGE_SIZE,true,Mode::Read,true);
   const bool read_only_ticket=pages.GpuScopeFault(page+8,PageFaultAccess::Read).waiting && !pages.GpuScopeFault(page+8,PageFaultAccess::Write).ticket;
   pages.SetGuestComputeScope(page,TRACKER_PAGE_SIZE,false,Mode::Read,true);
   const bool original_rights=protect(0x23);
   Check(initially_readable && gpu_reads && restored_after_read && gpu_writes && restored_after_write && original_rights,"host Direct page is read-only during GPU reads, inaccessible during GPU writes, and read/write after both scopes");
   Check(pending.ticket && pending.waiting && unrelated_store_clear && restored.ticket==pending.ticket && !restored.waiting,"only the exact GPU-read-only page allows a store retry after protection restoration");
   Check(pending_load.ticket && pending_load.ticket!=pending.ticket && pending_load.waiting && unrelated_load_clear && restored_load.ticket==pending_load.ticket && !restored_load.waiting,"only the exact GPU-write page allows a load retry after protection restoration");
   Check(blocked_store.waiting && blocked_store.ticket==pending_load.ticket && restored_store.ticket==blocked_store.ticket && !restored_store.waiting && read_only_ticket,"GPU write scope retries stores only when CPU write access is restored");
   Check(invalidated,"an access watcher invalidates restored load and store tickets");
  }
  using Access=VM::DirectGpuResourceAccess;const std::array<VM::DirectGpuResourceRequest,6> requests{{{read_view+0x100,248,Access::Read},{read_view+0xf0,4,Access::Read},{read_view+0x4000,0x4000,Access::Read},{read_view+0x8000,0x4000,Access::Read},{read_view+0xc000,0x4000,Access::Read},{write_view+0x4000,0x4000,Access::Write}}};
  const auto effects=VM::DirectPm4MutationCallsForTest();
  Check(PageManager::GuestComputeScopeContractsForTest(),"real PageState keeps host-readable mappings readable under GPU read leases, isolates GPU writes, and restores nominal CPU rights at scope and watcher exit");
  { VM::DirectGpuResourceBatch batch;Check(VM::AcquireDirectGpuResourceBatch(requests,batch)==Status::Ready && batch.Leases().size()==6 && batch.Requests().size()==6 && batch.StorageOverlaps(0,1) && batch.StorageOverlaps(2,5) && !batch.StorageOverlaps(2,3),"one batch retains every resource and reconciles same-page buffers and physical sampled/storage alias");
   Check(VM::AcquireDirectGpuResourceBatch(batch.Requests(),batch)==Status::Ready && batch.Leases().size()==6 && batch.StorageOverlaps(2,5),"batch reacquisition copies borrowed requests before resetting its output owner");VM::DirectGpuResourceBatch moved=std::move(batch);batch=std::move(moved);Check(batch.Leases().size()==6 && batch.StorageOverlaps(2,5),"moving a batch transfers all retained aliases as one owner");
   Check(batch.ContainsReadOnlyBacking(read_view+0x100,248) && !batch.ContainsReadOnlyBacking(read_view+0x4000,4) &&
         !batch.ContainsReadOnlyBacking(write_view+0x4100,4),"physical writer aliases exclude shader streaming, including across virtual views");
   Check(batch.Leases()[2].GuestAddress()!=batch.Leases()[5].GuestAddress() && batch.Leases()[2].Access()==VM::DirectCpuAccess::GpuResourceSpan && batch.Requests()[5].access==Access::Write,"batch keeps guest virtual identities and requested rights distinct");
   Check(batch.ContainsBacking(read_view+0x100,248) && !batch.ContainsBacking(read_view+0x100,248,true) && !batch.ContainsBacking(write_view+0x4000,4) && batch.ContainsBacking(write_view+0x4000,4,true) && !batch.ContainsBacking(read_view+0x4000,4,true),"resource rights remain exact GuestVA rights despite a retained physical read/write alias");
   Check(batch.CanonicalAddress(write_view+0x4100,4)==read_view+0x4100 && batch.CanonicalAddress(read_view+0x4100,4)==read_view+0x4100 && !batch.ContainsBacking(read_view+0x100,252) && !batch.ContainsBacking(read_view+0xf4,12) && !batch.ContainsBacking(write_view+0x100,4,true) && batch.CanonicalAddress(write_view+0x100,4)==0 && !batch.ContainsBacking(UINT64_MAX-1,4) && batch.CanonicalAddress(read_view,0)==0,"canonical identity uses only admitted exact footprints without page padding gaps unowned aliases or overflow");
   std::array<uint8_t,6> guarded{0xa1,0xb2,0xc3,0xd4,0xe5,0xf6};const auto unchanged=guarded;const auto payload=std::span<const uint8_t>(guarded).subspan(1,4);
   Check(batch.CopyBacking(read_view+0x100,std::span<uint8_t>(guarded).subspan(1,4))==Status::CoherenceUnavailable && guarded==unchanged && batch.CopyBacking(read_view+0xf4,std::span<uint8_t>(guarded).subspan(1,4))==Status::InvalidRange && batch.PublishRetiredBacking(read_view+0x4100,payload)==Status::AccessDenied && batch.PublishRetiredBacking(write_view+0x4100,payload)==Status::CoherenceUnavailable && batch.WaitGpuRetired()==Status::CoherenceUnavailable,"mapping-only owner cannot copy retire or publish and write alias cannot widen the read view");
   VM::DirectCpuLease outsider;Check(VM::AcquireDirectGpuWriteSpan(write_view+0x4000,4,outsider)==Status::CoherenceUnavailable && VM::AcquireDirectCpu(read_view+0x4000,VM::DirectCpuAccess::Read32,outsider)==Status::CoherenceUnavailable,"other resource and scalar owners cannot overlap the batch");
   Check(VM::KernelMprotect(reinterpret_cast<void*>(write_view+0x4000),0x4000,3)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::KernelCheckedReleaseDirectMemory(physical+0x4000,0x4000)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::DirectPm4MutationCallsForTest()==effects,"batch blocks alias remap/release before effects");
   std::array<uint8_t,4> bytes{};std::array<uint32_t,1> word{};Check(batch.Leases()[0].CopyReadSpan(word)==Status::InvalidRange && batch.Leases()[0].CopyGpuWriteBacking(bytes)==Status::InvalidRange && batch.Leases()[0].PublishGpuWriteSpan(bytes)==Status::InvalidRange,"mapping-only batch cannot authorize copies or GPU publication");
  }
  { VM::DirectGpuResourceBatch refused;const std::array<VM::DirectGpuResourceRequest,1> wrong_read{{{write_view,4,Access::Read}}},wrong_write{{{read_view,4,Access::Write}}},unaligned{{{read_view+1,4,Access::Read}}};Check(VM::AcquireDirectGpuResourceBatch({},refused)==Status::InvalidRange && VM::AcquireDirectGpuResourceBatch(wrong_read,refused)==Status::AccessDenied && VM::AcquireDirectGpuResourceBatch(wrong_write,refused)==Status::AccessDenied && VM::AcquireDirectGpuResourceBatch(unaligned,refused)==Status::InvalidRange && refused.Leases().empty(),"empty unaligned and missing-direction GPU rights fail closed");std::array<VM::DirectGpuResourceRequest,VM::GpuCodeAliasLimit+1> excessive;excessive.fill(requests[0]);Check(VM::AcquireDirectGpuResourceBatch(excessive,refused)==Status::UnsupportedDomain && refused.Leases().empty(),"resource batch count uses the existing alias bound"); }
  { const auto neighbor=read_view+0x2400;
    const auto root=VM::RetainDirectPm4Root(neighbor+0x100,4);
    Check(bool(root),"live PM4 root directly after the shader buffer");
    VM::DirectGpuResourceBatch batch;
    const VM::DirectGpuResourceRequest widened{read_view,0x4000,Access::Read};
    Check(VM::AcquireDirectGpuResourceBatch({&widened,1},batch)==Status::CoherenceUnavailable,"widened buffer footprint still conflicts with live PM4");
    VM::DirectGpuResourceRequest staged{neighbor,0x100,Access::Read};
    const auto current=VM::RetainDirectPm4Root(read_view+0x6500,4);
    Check(current && current!=root &&
          VM::FindRetainedDirectPm4Root(neighbor+0x100,staged.staged_before_draw_root)==Status::Ready &&
          staged.staged_before_draw_root==root,"same shader buffer finds its earlier retained root during a later draw");
    std::shared_ptr<const VM::DirectPm4ReadLease> absent;
    Check(VM::FindRetainedDirectPm4Root(neighbor+0x104,absent)==Status::Ready && !absent,"lookup requires an exact retained root start");
    Check(VM::AcquireDirectGpuResourceBatch({&staged,1},batch)==Status::Ready &&
          batch.StagesDrawPm4Buffer(neighbor,0x100) && batch.ContainsBacking(neighbor,0x100) &&
          !batch.ContainsBacking(neighbor,0x100,true) && !batch.ContainsBacking(root->GuestAddress(),4) &&
          batch.Leases().front().StorageAddress()==neighbor-neighbor%TRACKER_PAGE_SIZE && batch.Leases().front().StorageSize()==TRACKER_PAGE_SIZE,
          "staged neighbor grants only the exact read but retains the full PM4 page");
    Check(VM::KernelMprotect(reinterpret_cast<void*>(write_view),0x4000,3)==Libs::LibKernel::KERNEL_ERROR_EBUSY,"staged read retains the physical page alias");
    batch={};
    auto writable=staged;writable.access=Access::ReadWrite;
    Check(VM::AcquireDirectGpuResourceBatch({&writable,1},batch)==Status::InvalidRange,"staged neighbor never grants writes");
    const auto aliased_root=VM::RetainDirectPm4Root(write_view+0x2480,4);
    Check(bool(aliased_root) && VM::AcquireDirectGpuResourceBatch({&staged,1},batch)==Status::CoherenceUnavailable &&
          batch.Leases().empty(),"foreign PM4 bytes through a physical alias still conflict with the staged read");
  }
  { const std::array<VM::DirectGpuResourceRequest,2> partial{{{read_view+0x4000,0x8000,Access::Read},{write_view+0x8000,0x8000,Access::Write}}};VM::DirectGpuResourceBatch batch;const auto before=VM::DirectPm4MutationCallsForTest();
   Check(VM::AcquireDirectGpuResourceBatch(partial,batch)==Status::Ready && batch.StorageOverlaps(0,1) && batch.ReadbackCpuAccess(write_view+0x9000,4) &&
         std::strcmp(batch.ReadbackCpuAccess(write_view+0x9000,4),"_multiple_views")==0 && batch.CanonicalAddress(read_view+0x4100,4)==0 && batch.CanonicalAddress(write_view+0x8100,4)==0 && batch.CanonicalAddress(read_view+0x9000,4)==0 && VM::DirectPm4MutationCallsForTest()==before,"partial physical aliases without one admitted covering view have no cache anchor before effects");
   VM::DirectGpuAliasFailure witness{};
   const auto backing=uint64_t(physical);
   Check(batch.CanonicalAddress(read_view+0x4100,4,&witness)==0 && witness.physical_begin==backing+0x4000 && witness.physical_size==0xc000 &&
         witness.members[0]==backing+0x4000 && witness.members[1]==backing+0x8000 && !witness.members[2],"terminal alias witness identifies the two physical leases and their uncovered union");
  }
  { const auto covering_view=map();Check(VM::KernelMprotect(reinterpret_cast<void*>(covering_view),span,0x13)==0,"covering physical alias keeps read-only logical rights");
   const std::array<VM::DirectGpuResourceRequest,3> covered{{{read_view+0x4000,0x8000,Access::Read},{write_view+0x8000,0x8000,Access::Write},{covering_view,span,Access::Read}}};VM::DirectGpuResourceBatch batch;const auto before=VM::DirectPm4MutationCallsForTest();
   Check(VM::AcquireDirectGpuResourceBatch(covered,batch)==Status::Ready && batch.CanonicalAddress(read_view+0x4100,4)==covering_view+0x4100 && batch.CanonicalAddress(write_view+0x8100,4)==covering_view+0x8100 && batch.CanonicalAddress(covering_view,span)==covering_view && !batch.ContainsBacking(covering_view+0x8100,4,true) && batch.ContainsBacking(write_view+0x8100,4,true),"a later covering view anchors every partial physical alias without borrowing its write rights");
   const std::array<VM::DirectGpuResourceRequest,3> reversed{{covered[2],covered[1],covered[0]}};
   Check(VM::AcquireDirectGpuResourceBatch(reversed,batch)==Status::Ready && batch.CanonicalAddress(read_view+0x4100,4)==covering_view+0x4100 && batch.CanonicalAddress(write_view+0x8100,4)==covering_view+0x8100 && !batch.ContainsBacking(covering_view+0x8100,4,true) && VM::DirectPm4MutationCallsForTest()==before,"physical anchor selection is independent of whether the covering view precedes or follows its partial aliases");
   batch=VM::DirectGpuResourceBatch{};Check(VM::KernelMunmap(covering_view,span)==0,"covering alias unmaps after its batch lifetime");
  }
  Check(VM::KernelMprotect(reinterpret_cast<void*>(read_view),0x4000,0x33)==0,"enable both rights on one logical view");{ VM::DirectGpuResourceBatch both;const std::array<VM::DirectGpuResourceRequest,1> request{{{read_view+0x100,4,Access::ReadWrite}}};Check(VM::AcquireDirectGpuResourceBatch(request,both)==Status::Ready && both.Requests()[0].access==Access::ReadWrite,"read-write resource admits both rights when the logical view owns both"); }Check(VM::KernelMprotect(reinterpret_cast<void*>(read_view),0x4000,0x13)==0,"restore read-only logical rights");
  { VM::DirectGpuResourceBatch refused;const std::array<VM::DirectGpuResourceRequest,2> denied{{requests[0],{read_view+0x4000,4,Access::ReadWrite}}};Check(VM::AcquireDirectGpuResourceBatch(denied,refused)==Status::AccessDenied && refused.Leases().empty() && refused.Requests().empty(),"read-write request requires both rights on its own logical mapping and failure publishes no prefix");VM::DirectCpuLease available;Check(VM::AcquireDirectGpuWriteSpan(write_view+0x100,4,available)==Status::Ready,"failed batch leaves its valid prefix available"); }
  { VM::DirectCpuLease held;Check(VM::AcquireDirectGpuWriteSpan(write_view+0x100,4,held)==Status::Ready,"external owner before batch");VM::DirectGpuResourceBatch refused;const std::array<VM::DirectGpuResourceRequest,2> conflict{{requests[3],requests[0]}};Check(VM::AcquireDirectGpuResourceBatch(conflict,refused)==Status::CoherenceUnavailable && refused.Leases().empty(),"late conflicting member refuses the whole resource batch");VM::DirectCpuLease available;Check(VM::AcquireDirectGpuWriteSpan(write_view+0x8000,4,available)==Status::Ready,"late batch refusal retained no earlier resource"); }
  {
   Check(VM::KernelMprotect(reinterpret_cast<void*>(read_view),span,0x33)==0,"DCC neighbors have both GPU rights");
   const auto target=read_view+0x1000,sampled=read_view+0x9000;
   VM::DirectCpuLease keys;
   Check(VM::AcquireDirectGpuWriteSpan(target,0x8000,keys)==Status::Ready &&
         VM::PrepareDirectCpu(keys)==Status::Ready,"target DCC ends inside the sampled metadata page");
   const std::array<VM::DirectGpuResourceRequest,1> ordinary{{{sampled,0x4000,Access::Read}}};
   const std::array<VM::DirectGpuResourceRequest,1> shared{{{sampled,0x4000,Access::Read,&keys}}};
   VM::DirectGpuResourceBatch refused;
   Check(VM::AcquireDirectGpuResourceBatch(ordinary,refused)==Status::CoherenceUnavailable &&
         refused.Leases().empty(),"untyped reads cannot join the target DCC page");
   VM::DirectGpuResourceBatch batch;
   Check(VM::AcquireDirectGpuResourceBatch(shared,batch)==Status::Ready &&
         batch.ContainsBacking(sampled,0x4000) && !batch.ContainsBacking(target,1) &&
         !batch.ContainsBacking(sampled,0x4000,true) && batch.Leases()[0].StorageSize()==0x8000,
         "multi-block sampled keys share only the page reservation and keep exact read rights");
   batch=VM::DirectGpuResourceBatch{};
   auto page_rounded=std::array<VM::DirectGpuResourceRequest,3>{{shared[0],{sampled+0x3000,0x4000,Access::Read},{sampled+0x3000,0x4000,Access::Read}}};
   Check(VM::AcquireDirectGpuResourceBatch(page_rounded,batch)==Status::Ready && batch.CanonicalAddress(sampled,0x4000)==0,
         "rounding the ordinary DCC keys fabricates an unanchored overlap with shared keys");
   batch=VM::DirectGpuResourceBatch{};
   const std::array<VM::DirectGpuResourceRequest,3> exact{{{sampled,0x4000,Access::Read,&keys,true},
       {sampled+0x4000,0x1000,Access::Read,nullptr,true},{sampled+0x6000,0x1000,Access::Read,nullptr,true}}};
   Check(VM::AcquireDirectGpuResourceBatch(exact,batch)==Status::Ready && batch.StorageOverlaps(0,1) &&
         batch.CanonicalAddress(sampled,0x4000)==sampled &&
         batch.CanonicalAddress(sampled+0x4000,0x1000)==sampled+0x4000 &&
         batch.CanonicalAddress(sampled+0x6000,0x1000)==sampled+0x6000 &&
         !batch.ContainsBacking(sampled+0x5000,1) && !batch.ContainsBacking(sampled+0x4000,0x1000,true),
         "exact DCC key reads anchor independently while retaining shared-page protection and exact rights");
   batch=VM::DirectGpuResourceBatch{};
   auto overlap=shared; overlap[0].address=sampled-0x1000;
   auto write=shared; write[0].access=Access::ReadWrite;
   Check(VM::AcquireDirectGpuResourceBatch(overlap,refused)==Status::CoherenceUnavailable &&
         VM::AcquireDirectGpuResourceBatch(write,refused)==Status::CoherenceUnavailable && refused.Leases().empty(),
         "true DCC overlap and key writes stay refused");
  }
  Check(VM::KernelMunmap(read_view,span)==0 && VM::KernelMunmap(write_view,span)==0 && VM::KernelCheckedReleaseDirectMemory(physical,span)==0,"batch lifetime releases all aliases and physical storage");
 }
 int64_t physical=0; constexpr uint64_t allocation=0x810000; Check(VM::KernelAllocateDirectMemory(0,0x200000000,allocation,0x4000,3,&physical)==0,"fixture direct allocation");
 const auto map=[&] { void* output=nullptr; Check(VM::KernelMapDirectMemory(&output,allocation,0x23,0,physical,0x4000)==0,"fixture owned aliased GPU_WRITE view"); return reinterpret_cast<uint64_t>(output); }; const uint64_t view=map(),alias=map(),target=view+0x4000,keys=view+allocation-0x4000;
 { VM::DirectCpuLease draw; const uint64_t size=VM::DirectGpuWriteSpanLimit+4;
  Check(VM::AcquireDirectGpuDrawWriteSpan(target,size,draw)==Status::Ready && VM::PrepareDirectCpu(draw)==Status::Ready,"draw span beyond compute fill limit");
  Check(VM::QueryDirectGpuDrawLeaseRead(draw)==Status::AccessDenied,"a draw-write lease over a GPU_WRITE-only view grants no GPU_READ");
  const auto effects=VM::DirectPm4MutationCallsForTest(); Check(VM::KernelMprotect(reinterpret_cast<void*>(alias+0x804000),0x4000,1)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::KernelCheckedReleaseDirectMemory(physical+0x804000,0x4000)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::DirectPm4MutationCallsForTest()==effects,"retained far-end aliases refuse mutations before effects");
  std::vector<uint8_t> unpublished(size,0x5a); Check(VM::WaitDirectCpuWriteCompletion(draw)==Status::CoherenceUnavailable && draw.PublishGpuWriteSpan(unpublished)==Status::InvalidRange,"no CPU fixture can manufacture GPU retirement/publication");
 }
 // The lease is released, so the view may gain GPU_READ; the same draw-write span then grants the sampled read.
 Check(VM::KernelMprotect(reinterpret_cast<void*>(view),allocation,0x33)==0,"released draw-write view gains GPU_READ");
 { VM::DirectCpuLease draw;
  Check(VM::AcquireDirectGpuDrawWriteSpan(target,VM::DirectGpuWriteSpanLimit+4,draw)==Status::Ready && VM::PrepareDirectCpu(draw)==Status::Ready &&
        VM::QueryDirectGpuDrawLeaseRead(draw)==Status::Ready,"a draw-write lease over a GPU_READ|GPU_WRITE view grants GPU_READ");
 }
 Check(VM::KernelMprotect(reinterpret_cast<void*>(view),allocation,0x23)==0,"view restored to GPU_WRITE only");
 { constexpr uint64_t size=0x3fc0000;
   int64_t color_physical=0;
   Check(VM::KernelAllocateDirectMemory(0,0x200000000,size,0x4000,3,&color_physical)==0,"large color target Direct allocation");
   void* color_view=nullptr; void* color_alias=nullptr;
   Check(VM::KernelMapDirectMemory(&color_view,size,0x23,0,color_physical,0x4000)==0 &&
         VM::KernelMapDirectMemory(&color_alias,size,0x23,0,color_physical,0x4000)==0,"large color target and alias mapped with GPU write");
   const auto color=reinterpret_cast<uint64_t>(color_view);
   { VM::DirectCpuLease draw;
     Check(VM::AcquireDirectGpuDrawWriteSpan(color,size,draw)==Status::UnsupportedDomain &&
           VM::AcquireDirectGpuDrawWriteSpan(color,VM::DirectGpuResourceSpanLimit+4,draw,true)==Status::UnsupportedDomain &&
           VM::AcquireDirectGpuDrawWriteSpan(color,size,draw,true)==Status::Ready && VM::PrepareDirectCpu(draw)==Status::Ready &&
           draw.Width()==size,"large color image uses the image limit and retains its complete backing");
     const auto last_alias=reinterpret_cast<uint64_t>(color_alias)+size-0x4000;
     Check(VM::KernelMprotect(reinterpret_cast<void*>(last_alias),0x4000,1)==Libs::LibKernel::KERNEL_ERROR_EBUSY,"large color lease retains the far end of the physical alias");
   }
   Check(VM::KernelMunmap(color,size)==0 && VM::KernelMunmap(reinterpret_cast<uint64_t>(color_alias),size)==0 &&
         VM::KernelCheckedReleaseDirectMemory(color_physical,size)==0,"large color lease releases both views and backing");
 }
 { constexpr auto size=VM::DirectGpuDepthArrayReadSize;
   int64_t depth_physical=0;
   Check(VM::KernelAllocateDirectMemory(0,0x200000000,size,0x4000,3,&depth_physical)==0,"array of depth layers Direct allocation");
   void* depth_view=nullptr;
   Check(VM::KernelMapDirectMemory(&depth_view,size,0x13,0,depth_physical,0x4000)==0,"map the full depth array read only for GPU");
   const auto depth=reinterpret_cast<uint64_t>(depth_view);
   using Access=VM::DirectGpuResourceAccess;
   std::array<VM::DirectGpuResourceRequest,1> request{{{depth,size,Access::Read}}};
   { VM::DirectGpuResourceBatch batch;
     Check(VM::AcquireDirectGpuResourceBatch(request,batch)==Status::UnsupportedDomain && batch.Leases().empty(),"normal resource cap still refuses the full array");
     request[0].depth_array_read=true;
     request[0].access=Access::ReadWrite;
     Check(VM::AcquireDirectGpuResourceBatch(request,batch)==Status::UnsupportedDomain && batch.Leases().empty(),"qualifying the array cannot request GPU writes");
     request[0].access=Access::Read;
     Check(VM::AcquireDirectGpuResourceBatch(request,batch)==Status::Ready && batch.Leases().size()==1 &&
           batch.Leases()[0].Width()==size && batch.ContainsBacking(depth,size) && !batch.ContainsBacking(depth,4,true),
           "qualified read owns every layer without write authority");
   }
   Check(VM::KernelMunmap(depth,size)==0 && VM::KernelCheckedReleaseDirectMemory(depth_physical,size)==0,"depth array releases its complete backing");
 } Oracle("GRAPHICS_DRAW_TARGET_LEASE_PASS");
 HW::Context context; context.Reset(); context.SetRenderTargetMask(0xf); context.SetColorBase(0,HW::ColorBase{target}); HW::ColorControl control{}; control.mode=2; control.op=0xcc; context.SetColorControl(control); DrawAutoArgs draw{}; draw.vertex_count=3; draw.instance_count=1;
 Check(!GuestEliminateFastClearReason(context,draw),"expanded FCE plan"); draw.instance_count=2; Check(std::string_view(GuestEliminateFastClearReason(context,draw))=="metadata-shape","FCE rejects instance change before target access"); draw.instance_count=1; context.SetColorCmask(0,HW::ColorCmask{keys}); Check(std::string_view(GuestEliminateFastClearReason(context,draw))=="metadata-backing-required","FCE cannot invent unowned metadata"); context.SetColorCmask(0,{}); Oracle("GRAPHICS_ELIMINATE_FAST_CLEAR_PLAN_PASS");
 { HW::Context depth_context; depth_context.Reset(); depth_context.SetRenderControl({}); HW::DepthRenderTarget z{}; z.z_info.format=Prospero::DepthFormat::kZ32F; z.z_read_base_addr=z.z_write_base_addr=target; z.size={63,63,true}; HW::DepthControl dc{}; dc.z_enable=dc.z_write_enable=true;
  const auto reason=[&](const HW::DepthRenderTarget& zz,const HW::DepthControl& d,const HW::RenderControl& rc) { depth_context.SetDepthRenderTarget(zz); depth_context.SetDepthControl(d); depth_context.SetRenderControl(rc); const char* why=GuestDepthTargetReason(depth_context); return std::string_view(why ? why : "admitted"); };
  Check(reason(z,dc,{})=="admitted","plain single-sample depth plane admitted to the draw lease");
  RenderDepthInfo sampled_depth{};
  sampled_depth.desc.info.pixel_format=sampled_depth.desc.view_info.format=vk::Format::eD32Sfloat;
  sampled_depth.desc.info.samples=1;
  sampled_depth.desc.view_info.aspect=vk::ImageAspectFlagBits::eDepth;
  sampled_depth.desc.view_info.layer_count=sampled_depth.desc.view_info.level_count=1;
  sampled_depth.depth_test_enable=true;
  Check(sampled_depth.CanSampleGuestAttachment(false),"a plain read-only D32 attachment can also be sampled");
  sampled_depth.depth_write_enable=true;
  Check(!sampled_depth.CanSampleGuestAttachment(false),"a writable depth attachment cannot use the read-only alias path");
  sampled_depth.depth_write_enable=false;
  sampled_depth.load_clear_aspects=vk::ImageAspectFlagBits::eDepth;
  Check(!sampled_depth.CanSampleGuestAttachment(false),"a load clear prevents a read-only depth alias");
  sampled_depth.load_clear_aspects={};
  sampled_depth.guest_htile_enabled=true;
  Check(!sampled_depth.CanSampleGuestAttachment(false) && sampled_depth.CanSampleGuestAttachment(true),
        "an HTile attachment still requires a captured expanded plane");
  auto htile=z; htile.z_info.htile_acceleration=true; htile.htile_data_base_addr=keys; htile.stencil_info.htile_stencil_disabled=false;
  Check(reason(htile,dc,{})=="depth_htile","HTile depth test stays refused without Z-only encoding");
  auto htile_depth=htile; htile_depth.stencil_info.htile_stencil_disabled=true; htile_depth.size={1535,1535,true};
  Check(reason(htile_depth,dc,{})=="admitted","D32F without a stencil plane reaches Z-only HTile decode");
  TileSizeAlign z_only_stencil{},z_only_htile{},z_only_depth{};
  Check(TileGetDepthSize(1536,1536,htile_depth.z_info.format,htile_depth.stencil_info.format,true,
                        z_only_stencil,z_only_htile,z_only_depth,0) &&
        z_only_depth.size==0x900000 && z_only_htile.size==0x30000 && z_only_stencil.size==0,
        "1536-square D32F HTile has only the depth and metadata planes");
  auto htile_slice=htile_depth; htile_slice.depth_view.slice_start=htile_slice.depth_view.slice_max=1;
  Check(reason(htile_slice,dc,{})=="admitted","single selected second Z slice reaches HTile decode");
  htile_slice.depth_view.slice_start=0;
  Check(reason(htile_slice,dc,{})=="depth_htile","two active HTile slices remain refused");
  std::array<uint32_t,4> layered_keys{0xfffc000fu,0xfffc000fu,0xfffffff0u,0xfffffff0u};
  const auto selected_keys=GuestHtileLastSlice(std::span<uint32_t>(layered_keys),1);
  Check(DecodeGuestHtileZ(layered_keys,1.0f)==GuestHtileZ::Refused &&
        DecodeGuestHtileZ(selected_keys,1.0f)==GuestHtileZ::Clear,
        "decoding the second slice excludes different keys from its predecessor");
  layered_keys[0]=0x12345678u;
  std::ranges::fill(selected_keys,GuestHtileZExpandedWord);
  Check(layered_keys==std::array{0x12345678u,0xfffc000fu,0xfffc000fu,0xfffc000fu},
        "materializing the second HTile slice leaves the first slice exact");
  auto unexpected_stencil=dc; unexpected_stencil.stencil_enable=true;
  Check(reason(htile_depth,unexpected_stencil,{})=="depth_htile","Z-only HTile requires inactive absent stencil");
  auto unexpected_stencil_base=htile_depth; unexpected_stencil_base.stencil_read_base_addr=view+0x400000;
  Check(reason(unexpected_stencil_base,dc,{})=="depth_htile","Z-only HTile rejects a stray stencil base");
  auto stencil=z; stencil.stencil_info.format=Prospero::StencilFormat::k8UInt; stencil.stencil_read_base_addr=stencil.stencil_write_base_addr=view+0x400000; Check(reason(stencil,dc,{})=="admitted","stencil plane admitted to its own draw lease");
  auto htile_stencil=stencil; htile_stencil.z_info.htile_acceleration=true; htile_stencil.htile_data_base_addr=keys; htile_stencil.stencil_info.htile_stencil_disabled=true; HW::DepthControl stencil_only{}; stencil_only.stencil_enable=true; HW::RenderControl depth_clear{}; depth_clear.depth_clear_enable=true;
  Check(reason(htile_stencil,stencil_only,{})=="admitted","stencil-only draw admitted over Z-only HTile");
  Check(reason(htile_stencil,dc,{})=="admitted","D32F/S8 depth test reaches Z-only HTile decode");
  const std::array<uint32_t, 2> pending{0xfffffff0u, 0xfffffff0u}, expanded{0xfffc000fu, 0xfffc000fu}, mixed{0xfffffff0u, 0xfffc000fu};
  Check(DecodeGuestHtileZ(pending,1.0f)==GuestHtileZ::Clear &&
        DecodeGuestHtileZ(expanded,0.0f)==GuestHtileZ::Expanded &&
        DecodeGuestHtileZ(mixed,1.0f)==GuestHtileZ::Refused &&
        DecodeGuestHtileZ(pending,0.0f)==GuestHtileZ::Refused,"Z-only HTile decodes the complete plane and qualifies clear depth");
  auto zero_clear = std::array{0u, 0u};
  // D32F, HTile on: raw DB_Z_INFO with SW_MODE 64KB_Z_X (0x18) and VAR_Z_X (0x1c).
  const bool z64k = decltype(z.z_info)::Decode(0x20000183u).sw_mode==GuestDepthSwizzleZ64K;
  const bool zvar = decltype(z.z_info)::Decode(0x200001c3u).sw_mode==GuestDepthSwizzleZ64K;
  const bool zero_slice_clears = DecodeGuestHtileZ(GuestHtileLastSlice(std::span<uint32_t>(zero_clear),0),0.0f,z64k)==GuestHtileZ::Clear;
  const bool other_layout_refused = DecodeGuestHtileZ(zero_clear,0.0f,zvar)==GuestHtileZ::Refused;
  const bool mismatched_register_refused = DecodeGuestHtileZ(zero_clear,1.0f,z64k)==GuestHtileZ::Refused;
  zero_clear.back() = GuestHtileZExpandedWord;
  Check(zero_slice_clears && other_layout_refused && mismatched_register_refused && DecodeGuestHtileZ(zero_clear,0.0f,z64k)==GuestHtileZ::Refused,
        "Z-only HTile clears to +0 only for a uniform zero slice, a matching clear register and the staged layout");
  std::vector<uint32_t> large_htile(0x48000/sizeof(uint32_t),GuestHtileZExpandedWord);
  Check(DecodeGuestHtileZ(large_htile,0.0f)==GuestHtileZ::Expanded,"Z-only HTile decodes a plane beyond the old local cap");
  large_htile.back()=pending.front();
  Check(DecodeGuestHtileZ(large_htile,1.0f)==GuestHtileZ::Refused,"Z-only HTile validates the tail of the larger plane");
  Check(reason(htile_stencil,stencil_only,depth_clear)=="depth_htile","depth clear refused over Z-only HTile");
  htile_stencil.stencil_info.htile_stencil_disabled=false; Check(reason(htile_stencil,stencil_only,{})=="depth_htile_stencil","HTile-compressed stencil refused");
  { VM::DirectCpuLease plane,probe; Check(VM::AcquireDirectGpuDrawWriteSpan(view+0x400000,0x10000,plane)==Status::Ready && VM::AcquireDirectGpuDrawWriteSpan(alias+0x404000,0x4000,probe)==Status::CoherenceUnavailable && VM::AcquireDirectGpuDrawWriteSpan(keys,0x4000,probe)==Status::Ready,"HTile probe refused over a physical alias of a held stencil lease, admitted when disjoint"); }
  auto msaa=z; msaa.z_info.num_samples=2; Check(reason(msaa,dc,{})=="depth_msaa","multisampled depth refused");
  HW::RenderControl copy{}; copy.copy_depth_to_color=true; Check(reason(z,dc,copy)=="depth_copy","depth-to-color copy refused");
  auto bounds=dc; bounds.depth_bounds_enable=true; Check(reason(z,bounds,{})=="depth_bounds","depth bounds refused where the pipeline ignores them");
  const auto draw_reason=[&](uint8_t mode,const HW::DepthControl& d,const HW::RenderControl& rc) { HW::ColorControl color{}; color.mode=mode; depth_context.SetColorControl(color); depth_context.SetDepthControl(d); depth_context.SetRenderControl(rc); const char* why=GuestDrawDepthReason(depth_context); return std::string_view(why ? why : "admitted"); };
  HW::RenderControl clear{}; clear.depth_clear_enable=true; HW::RenderControl stencil_copy{}; stencil_copy.copy_stencil_to_color=true;
  Check(draw_reason(1,{},clear)=="admitted" && draw_reason(2,{},clear)=="depth_domain","metadata draw refuses a depth clear without test bits"); HW::RenderControl stencil_clear{}; stencil_clear.stencil_clear_enable=true; Check(draw_reason(2,{},stencil_clear)=="depth_domain","metadata draw refuses a stencil clear alone"); Check(draw_reason(6,{},clear)=="depth_domain","DCC decompress, like FCE, refuses a depth clear");
  Check(draw_reason(1,{},stencil_copy)=="depth_copy","stencil copy refused before the inactive-target early return");
 } Oracle("GRAPHICS_DEPTH_TARGET_SHAPE_PASS");
 TextureCache::ImageDesc desc{}; desc.type=TextureCache::BindingType::RenderTarget; desc.info.data.address=target; desc.info.pixel_format=vk::Format::eR8G8B8A8Unorm; desc.info.guest_format=Prospero::BufferFormat::k8_8_8_8UNorm; desc.info.bytes_per_block=4; desc.info.type=Prospero::ImageType::kColor2D; desc.info.extent={64,64,1}; desc.info.samples=1; desc.info.tile_mode=Prospero::TileMode::kRenderTarget; desc.info.resources={1,1}; desc.info.UpdateSize(); desc.info.metadata.kind=ImageMetadataKind::Cmask; TileSizeAlign key_layout{}; Check(TileGetCmaskSize(64,64,1,1,key_layout),"native CMASK size"); desc.info.metadata.range={keys,key_layout.size}; desc.info.metadata.clear_register_valid=true; desc.info.metadata.clear_word=0xff0000ffu; desc.view_info.format=vk::Format::eR8G8B8A8Unorm; desc.view_info.type=vk::ImageViewType::e2D; desc.view_info.level_count=desc.view_info.layer_count=1;
 std::vector<uint8_t> clear_keys(key_layout.size,0); Check(VM::TryWriteBacking(keys,clear_keys.data(),clear_keys.size()),"publish clear keys");
 {
  std::array<GuestCmaskClear,2> plans;
  VM::DirectCpuLease color;
  Check(VM::AcquireDirectGpuDrawWriteSpan(desc.info.data.address,desc.info.data.size,color,true)==Status::Ready &&
        VM::PrepareDirectCpu(color)==Status::Ready && !TextureCache::PlanGuestCmaskClear(desc,plans[0]),
        "first color slot owns data and a prepared CMASK");
  HW::Context context{}; context.Reset(); context.SetRenderTargetMask(0xc3); context.SetShaderMask(0xff);
  HW::ColorControl control{}; control.mode=1; control.op=0xcc; context.SetColorControl(control);
  for (uint32_t slot=0;slot<plans.size();++slot) {
   context.SetColorBase(slot,HW::ColorBase{target});
   context.SetColorInfo(slot,{.format=Prospero::ChannelLayout::k8_8_8_8,.channel_type=Prospero::ChannelType::kUNorm});
   context.SetColorCmask(slot,HW::ColorCmask{keys});
   context.SetTargetOutputMode(slot,9);
  }
  const GraphicContext graphics{};
  Check(FindSharedGuestCmaskClear(graphics,context,1,plans,desc)==&plans[0] && !plans[1].ready &&
        TextureCache::GuestCmaskClearCurrent(plans[0]),"second disjoint color output reuses the exact prepared plan");
  context.SetTargetOutputMode(1,6);
  Check(FindSharedGuestCmaskClear(graphics,context,1,plans,desc)==&plans[0] && !plans[1].ready,
        "separate nonoverlapping color passes reuse the exact prepared plan");
  auto different=desc; different.info.metadata.clear_word^=1;
  Check(!FindSharedGuestCmaskClear(graphics,context,1,plans,different),"a different clear value cannot reuse the plan");
  different=desc; different.info.data.address=alias+(target-view);
  Check(!FindSharedGuestCmaskClear(graphics,context,1,plans,different),"a different virtual view cannot reuse the plan");
  context.SetRenderTargetMask(0x33);
  Check(!FindSharedGuestCmaskClear(graphics,context,1,plans,desc),"overlapping color components do not use this merge");
  context.SetRenderTargetMask(0xc3); control.mode=2; context.SetColorControl(control);
  Check(!FindSharedGuestCmaskClear(graphics,context,1,plans,desc),"metadata-only draws do not share this plan");
  Oracle("GRAPHICS_SHARED_CMASK_PLAN_PASS");
 }
 { GuestCmaskClear plan; Check(!TextureCache::PlanGuestCmaskClear(desc,plan) && plan.ready && TextureCache::GuestCmaskClearCurrent(plan) && plan.clear.float32[0]==1 && plan.clear.float32[1]==0 && plan.clear.float32[3]==1,"all live CMASK bytes decoded through native clear decoder"); VM::DirectCpuLease conflict; Check(VM::AcquireDirectGpuWriteSpan(alias+allocation-0x4000,key_layout.size,conflict)==Status::CoherenceUnavailable,"CMASK alias lifetime excludes another writer"); clear_keys.back()=0xff; Check(VM::TryWriteBacking(keys,clear_keys.data(),clear_keys.size()) && !TextureCache::GuestCmaskClearCurrent(plan),"CMASK mutation detected before consumption"); }
 { GuestCmaskClear plan; Check(std::string_view(TextureCache::PlanGuestCmaskClear(desc,plan))=="cmask-nonuniform" && !plan.ready,"late CMASK mismatch refuses without target mutation"); }
 {
  auto dcc=desc;
  dcc.info.pixel_format=dcc.view_info.format=vk::Format::eR16G16B16A16Sfloat;
  dcc.info.guest_format=Prospero::BufferFormat::k16_16_16_16Float;
  dcc.info.bytes_per_block=8;
  dcc.info.UpdateSize();
  TileSizeAlign layout{};
  Check(TileGetDccSize(64,64,1,8,1,dcc.info.tile_mode,layout,0),"native DCC size");
  dcc.info.metadata.kind=ImageMetadataKind::Dcc;
  dcc.info.metadata.range={keys+key_layout.size,layout.size};
  const std::vector<uint8_t> cmask(key_layout.size,0xff),dcc_keys(layout.size,0);
  const auto dcc_address=dcc.info.metadata.range.address;
  Check(VM::TryWriteBacking(keys,cmask.data(),cmask.size()) && VM::TryWriteBacking(dcc_address,dcc_keys.data(),dcc_keys.size()),"seed adjacent DCC and CMASK key planes");
  if constexpr (Libs::Graphics::TRACKER_PAGE_SIZE>0x1000) {
   VM::DirectCpuLease primary,conflict;
   Check(VM::AcquireDirectGpuWriteSpan(dcc_address,layout.size,primary)==Status::Ready &&
         VM::AcquireDirectGpuWriteSpan(keys,key_layout.size,conflict)==Status::CoherenceUnavailable,"independent writes still exclude a shared metadata page");
  }
  GuestCmaskClear plan;
  Check(!TextureCache::PlanGuestDccZeroClear(dcc,keys,key_layout.size,plan) && plan.ready &&
        plan.keys.GuestAddress()==dcc_address && plan.auxiliary.GuestAddress()==keys &&
        plan.bytes==dcc_keys && plan.auxiliary_bytes==cmask && TextureCache::GuestCmaskClearCurrent(plan),
        "adjacent DCC and CMASK retain distinct logical keys on a shared tracker page");
  VM::DirectCpuLease conflict;
  Check(VM::AcquireDirectGpuWriteSpan(alias+allocation-0x4000,key_layout.size,conflict)==Status::CoherenceUnavailable,
        "paired metadata retains exclusion against an outside alias");
  plan={};
  dcc.info.metadata.dcc_alpha_msb=true;
  std::vector<uint8_t> alpha_one(layout.size,0x40);
  Check(VM::TryWriteBacking(dcc_address,alpha_one.data(),alpha_one.size()) &&
        !TextureCache::PlanGuestDccZeroClear(dcc,0,0,plan) && plan.ready && plan.bytes==alpha_one &&
        plan.clear.float32[0]==0.0f && plan.clear.float32[1]==0.0f && plan.clear.float32[2]==0.0f && plan.clear.float32[3]==1.0f &&
        TextureCache::GuestCmaskClearCurrent(plan),"DCC-only RGBA16F uniform 0x40 keys plan black with alpha one");
  alpha_one.back()=0xff;
  Check(VM::TryWriteBacking(dcc_address,alpha_one.data(),alpha_one.size()) && !TextureCache::GuestCmaskClearCurrent(plan),"late DCC key change invalidates the prepared clear");
  const char* mixed=TextureCache::PlanGuestDccZeroClear(dcc,0,0,plan);
  Check(mixed && std::string_view(mixed)=="dcc-zero-keys" && !plan.ready,"mixed 0x40 and uncompressed DCC keys are refused");
 }
 Oracle("GRAPHICS_OWNED_CMASK_CLEAR_PLAN_PASS");
 ComputeCpuSnapshot cpu; cpu.mode=0x61; cpu.local_size={64,1,1}; cpu.dispatch={VM::DirectGpuWriteSpanLimit/16,1,1}; cpu.workgroups={cpu.dispatch[0]/64,1,1}; cpu.plan.stage=ShaderType::Compute; cpu.plan.srt_plan_complete=cpu.plan.resource_tracking_complete=true; IR::BufferResource buffer{}; buffer.written=buffer.formatted=true; cpu.plan.info.buffers.push_back(buffer); IR::MemoryInfo info{}; info.kind=IR::ResourceKind::Buffer; info.data_dwords=4; info.formatted=info.idxen=true; cpu.plan.memory_info.push_back(info); IR::DescriptorValue descriptor{}; descriptor.dword_count=4; descriptor.dwords={0x627f0000u,0x00100005u,VM::DirectGpuWriteSpanLimit/16,0x0004bfacu}; cpu.resources.buffers.push_back(descriptor); cpu.specialization.buffers.emplace_back(); cpu.plan.uniform_fill.fill={IR::UniformFillKind::Buffer,0,{64,0,0},4,0}; cpu.resources.uniform_fill=cpu.plan.uniform_fill.fill; cpu.plan.uniform_fill.value_count=1; cpu.plan.uniform_fill.values[0]=IR::Value(0u);
 uint64_t address=0,size=0; std::array<uint32_t,4> pattern{}; Check(ResolveGuestComputeBufferFill(cpu,address,size,pattern) && size==VM::DirectGpuWriteSpanLimit,"complete 8MiB fill plan"); const auto prior_address=address,prior_size=size; cpu.dispatch[0]+=64; cpu.resources.buffers[0].dwords[2]+=64; ++cpu.workgroups[0]; Check(!ResolveGuestComputeBufferFill(cpu,address,size,pattern) && address==prior_address && size==prior_size,"larger fill preserves output and CPU budgets");
 { auto diagnostic_code=std::make_shared<ComputeCodeSnapshot>(); diagnostic_code->guest_address=0xdead0000; diagnostic_code->guest_domain=7; diagnostic_code->hash=0x11223344; diagnostic_code->code={0xbf810000}; diagnostic_code->gpu_identity.vm_generation=9; cpu.code=diagnostic_code; cpu.mode=0x41; cpu.user_data_count=1; cpu.user_data[0]=0x12345678; cpu.resources.user_data.push_back(cpu.user_data[0]); cpu.plan.srt_reads.push_back({IR::Value(0u),0});
  IR::ImageResource image{}; image.read=true; image.written=true; cpu.plan.info.images.push_back(image); IR::SamplerResource sampler{}; sampler.snapshot_index=0; cpu.plan.info.samplers.push_back(sampler); IR::DescriptorValue image_words{}; image_words.dword_count=8; image_words.dwords={0xdeadbeefu,1,2,3,4,5,6,7}; cpu.resources.images.push_back(image_words); IR::DescriptorValue sampler_words{}; sampler_words.dword_count=4; sampler_words.dwords={0xbadf00du,8,9,10}; cpu.resources.samplers.push_back(sampler_words); cpu.resources.flattened_srt.push_back(0xfeedbeefu); cpu.resources.specialization_reads.emplace_back(UINT64_MAX,4); cpu.plan.info.uses_dma=cpu.plan.info.uses_lds=cpu.plan.info.uses_gds=cpu.plan.info.uses_image_heap=true;
  const auto effects=VM::DirectPm4MutationCallsForTest(); const auto description=DescribeGuestComputeBufferFillRefusal(cpu);
  Check(description.starts_with("COMPUTE_FILL_SNAPSHOT_BEGIN schema=1 reason=fill_contract") && description.find("shader=dead0000 hash=11223344 code_words=1 mode=41")!=std::string::npos && description.find("COMPUTE_FILL_CODE domain=7 identity_domain=0 vm_generation=9")!=std::string::npos && description.find("COMPUTE_FILL_USER index=0 value=12345678")!=std::string::npos && description.find("dma=1 lds=1 gds=1 image_heap=1")!=std::string::npos && description.find("COMPUTE_FILL_MEMORY index=0")!=std::string::npos && description.find("COMPUTE_FILL_BUFFER index=0")!=std::string::npos && description.find("COMPUTE_FILL_IMAGE index=0")!=std::string::npos && description.find("COMPUTE_FILL_SAMPLER index=0")!=std::string::npos && description.find("kind=image index=0 count=8 words=deadbeef,1,2,3,4,5,6,7")!=std::string::npos && description.find("kind=sampler index=0 count=4 words=badf00d,8,9,a")!=std::string::npos && description.find("COMPUTE_FILL_FLAT index=0 value=feedbeef")!=std::string::npos && description.find("COMPUTE_FILL_READ index=0 address=ffffffffffffffff bytes=4")!=std::string::npos && description.find("COMPUTE_FILL_SNAPSHOT_END complete=1 reason=none")!=std::string::npos,"owned materialized compute refusal capture covers every resource class without reading guest addresses");
  Check(cpu.resources.images[0]==image_words && cpu.resources.samplers[0]==sampler_words && cpu.user_data[0]==0x12345678 && cpu.plan.info.images[0]==image && VM::DirectPm4MutationCallsForTest()==effects,"refusal formatter preserves snapshot and mutation counter");
  cpu.resources.images[0].dword_count=9; const auto malformed=DescribeGuestComputeBufferFillRefusal(cpu); Check(malformed.find("COMPUTE_FILL_SNAPSHOT_END complete=0 reason=descriptor_count")!=std::string::npos && malformed.size()<=65536,"malformed owned descriptor count refuses complete capture without overread"); cpu.resources.images[0]=image_words;
  cpu.resources.specialization_reads.resize(2048,{UINT64_MAX,4}); const auto bounded=DescribeGuestComputeBufferFillRefusal(cpu); Check(bounded.size()<=65536 && bounded.find("COMPUTE_FILL_SNAPSHOT_END complete=0 reason=capture_limit")!=std::string::npos && bounded.find("COMPUTE_FILL_SNAPSHOT_END")==bounded.rfind("COMPUTE_FILL_SNAPSHOT_END") && VM::DirectPm4MutationCallsForTest()==effects,"oversized refusal capture has one incomplete footer within fixed byte and row bounds");
 }
 Oracle("COMPUTE_BUFFER_FILL_PLAN_PASS");
 ResourceFreePrograms();
 ShaderMappedData metadata{}; metadata.code_size_bytes=4;
 ShaderInit(); const auto private_code=VM::AllocateProgramMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-private-code"); Check(private_code!=0,"owned private code allocation nonzero"); const uint32_t end=0xbf810000; std::memcpy(Common::GuestMemory::Pointer<void>(private_code,sizeof(end)),&end,sizeof(end)); Check(*Common::GuestMemory::Pointer<const uint32_t>(private_code,sizeof(end))==end,"owned private code"); metadata.type=Prospero::ShaderBinaryType::kCs; metadata.user_data=nullptr; ShaderMapUserData(private_code,metadata); Check(VM::ProtectGuestMemory(private_code,0x4000,Common::VirtualMemory::Mode::Read),"private Code mapping becomes actual RO"); std::shared_ptr<const ComputeCodeSnapshot> snapshot; Check(SnapshotComputeCode(private_code,snapshot)==Status::Ready && snapshot && snapshot->code==std::vector<uint32_t>{end} && ComputeCodeSnapshotCurrent(*snapshot),"private snapshot owns code and metadata incarnation"); ShaderMapUserData(private_code,metadata); Check(!ComputeCodeSnapshotCurrent(*snapshot),"same-address metadata replacement invalidates snapshot"); snapshot.reset(); ShaderResetForTest(); Check(VM::FreeGuestMemory(private_code,0x4000),"private shader mapping released"); Oracle("COMPUTE_PRIVATE_CODE_SNAPSHOT_PASS");
 PreparationAndCapture(linker,target,alias+0x4000);
 Pm4RetryContracts(view,alias,uint64_t(physical),desc);
 {
  const uint64_t at=view+2*TRACKER_PAGE_SIZE-sizeof(uint32_t);
  const std::array<uint32_t,4> packets{0xc0012d00u,3,2,0x80000000u};
  std::array<uint32_t,4> before{};
  Check(VM::TryReadBacking(at,before.data(),sizeof(before)) && VM::TryWriteBacking(at,packets.data(),sizeof(packets)),"publish a PM4 packet crossing a tracker page");
  {
   Pm4Execution execution(VM::RetainDirectPm4Root(at,uint32_t(packets.size())));
   std::vector<uint32_t> words;
   Check(execution.SnapshotGuestPacket(0,words)==Status::Ready && std::ranges::equal(words,std::span(packets).first(3)),"cross-page packet keeps the exact copy");
   Check(execution.SnapshotGuestPacket(3,words)==Status::Ready && words==std::vector<uint32_t>{packets.back()},"following one-word packet stays inside the retained root");
  }
  Check(VM::TryWriteBacking(at,before.data(),sizeof(before)),"restore the crossed fixture pages");
 }
 const auto packet=[&](const char* marker,std::initializer_list<uint32_t> words,bool graphics,bool pushed=false) {
  std::vector<uint32_t> source(words); const uint64_t at=view+0x100; if (std::string_view(marker)=="PM4_NOP10_ZERO_GATE_PASS") source=ProduceNop10(at); const uint32_t guard=0xa5a5a5a5u; Check(VM::TryWriteBacking(at-4,&guard,4) && VM::TryWriteBacking(at+source.size()*4,&guard,4) && VM::TryWriteBacking(at,source.data(),source.size()*4),"published PM4 source and exterior canaries"); auto owner=VM::RetainDirectPm4Root(at,uint32_t(source.size())); Check(bool(owner),"real PM4 root owner"); Pm4Execution execution(std::move(owner)); std::vector<uint32_t> owned{0xfeedface}; Check(execution.SnapshotGuestPacket(0,owned)==Status::Ready && owned==source && Pm4Execution::GuestPacketSupported(owned,graphics,pushed),"owned exact packet admitted"); const auto saved=owned;
  const auto mutation_calls=VM::DirectPm4MutationCallsForTest();
  const auto refused=[&](size_t index,uint32_t value) { auto variant=source; variant[index]=value; Check(!Pm4Execution::GuestPacketSupported(variant,graphics,pushed) && owned==saved && VM::DirectPm4MutationCallsForTest()==mutation_calls,"format-specific payload refusal preserves owned packet before any handler effect"); };
  switch (source[0]) {
   case 0xc0012d00u: { refused(2,3); refused(2,0x20); refused(2,0x42); auto variant=source; variant[1]=4; Check(Pm4Execution::GuestPacketSupported(variant,graphics,pushed) && !Pm4Execution::GuestPacketSupported(variant,false,pushed),"DRAW_INDEX_AUTO admits any vertex count, graphics only"); break; }
   case 0xc0032500u: {
    refused(1,2); refused(2,Pm4::SPI_SHADER_USER_DATA_GS_0); refused(3,Pm4::SH_NOP|(1u<<28)); refused(4,0x20);
    auto variant=source; variant[1]=4;
    Check(Pm4Execution::GuestPacketSupported(variant,graphics,pushed) && !Pm4Execution::GuestPacketSupported(variant,false,pushed),"single indexed indirect uses a dword offset on graphics only");
    break;
   }
   case 0xc004102cu: case 0xc002102cu: case 0xc001102cu: refused(source.size()-1,0x41414141u); break;
   case 0xc0001030u: refused(1,1); break;
   case 0xc0064900u:
    refused(0,0xc0061060u); refused(1,source[1]^1u); refused(2,source[2]|0x01000000u);
    for (size_t i=3;i<8;++i) refused(i,1);
    Check(!Pm4Execution::GuestPacketSupported(source,false,pushed),"graphics EOP flush without a destination stays closed on compute");
    break;
   case 0xc0061060u:
    if (source[2]==0x01010000u) { refused(7,0x08000000u); refused(3,1); }
    else { refused(2,0xe0010000u); refused(3,source[3]|1u); refused(7,1); }
    if (source[1]==0x528u && source[2]==0x40010000u) {
     auto native=source; native[0]=0xc0064900u; native[1]=0x0630e528u; native[5]=0xdeadbeefu; native[6]=0x12345678u; std::vector<uint32_t> copied;
     Check(VM::TryWriteBacking(at,native.data(),native.size()*4) && execution.SnapshotGuestPacket(0,copied)==Status::Ready && copied==native && Pm4Execution::GuestPacketSupported(copied,false) && Pm4Execution::GuestPacketSupported(copied,true),"owned native immediate64 EOP with cache policy is admitted in compute and graphics domains");
     for (uint32_t policy=0;policy<4;++policy) { auto variant=native; variant[1]=(native[1]&~0x06000000u)|(policy<<25); Check(Pm4Execution::GuestPacketSupported(variant,false),"all two-bit cache policies retain the existing immediate64 path"); }
     { const std::vector<uint32_t> eos{0xc0064900u,0x0630e62fu,0x10000u,0,0,0,0,0}; for (uint32_t policy=0;policy<4;++policy) { auto variant=eos; variant[1]=(eos[1]&~0x06000000u)|(policy<<25); Check(Pm4Execution::GuestPacketSupported(variant,false),"compute EOS release without destination accepts every two-bit cache policy"); }
       for (uint32_t control:{0x0830e62fu,0x0631e62fu,0x0630e62eu}) { auto variant=eos; variant[1]=control; Check(!Pm4Execution::GuestPacketSupported(variant,false),"compute EOS release refuses other control bits"); } }
     auto plain=native; plain[1]=0x528u; plain[5]=0; plain[6]=UINT32_MAX; Check(Pm4Execution::GuestPacketSupported(plain,false),"plain immediate64 EOP accepts general 64-bit data on compute"); plain[0]=source[0]; Check(Pm4Execution::GuestPacketSupported(plain,false),"custom immediate64 alias shares the same compute contract");
     const auto reject=[&](size_t index,uint32_t value) { auto variant=native; variant[index]=value; Check(!Pm4Execution::GuestPacketSupported(variant,false) && copied==native && owned==saved && VM::DirectPm4MutationCallsForTest()==mutation_calls,"immediate64 refusal preserves both owned snapshots and mapping effects"); };
     for (uint32_t control:{native[1]|0x01000000u,native[1]|0x08000000u,native[1]|0x00010000u,native[1]&~0x00200000u,(native[1]&~0x3fu)|0x29u,(native[1]&~0xf00u)|0x600u}) reject(1,control);
     for (uint32_t control:{0x40000000u,0x41010000u,0x60010000u,0x20010000u}) reject(2,control);
     reject(3,native[3]|4u); reject(4,uint32_t(Common::GuestMemory::Domain>>32)); reject(7,1u); reject(0,native[0]|1u); reject(0,0xc0054900u);
     auto zero=native; zero[3]=zero[4]=0; auto short_packet=native; short_packet.pop_back(); auto suffix=native; suffix.push_back(0);
     Check(!Pm4Execution::GuestPacketSupported(zero,false) && !Pm4Execution::GuestPacketSupported(short_packet,false) && !Pm4Execution::GuestPacketSupported(suffix,false) && copied==native && owned==saved && VM::DirectPm4MutationCallsForTest()==mutation_calls,"null destination and packet boundary failures have no prefix effects");
    }
    break;
   case 0xc0004600u: refused(1,0x408); refused(1,source[1]|0x80000000u); break;
   case 0xc0081000u: { auto variant=source; variant[1]=1; Check(Pm4Execution::GuestPacketSupported(variant,graphics,pushed),"graphics R_ZERO NOP content is not read"); refused(0,source[0]|1u); break; }
   case 0xc0002f00u: { auto variant=source; variant[1]=0; Check(Pm4Execution::GuestPacketSupported(variant,true,pushed) && !Pm4Execution::GuestPacketSupported(variant,false,pushed),"NUM_INSTANCES variable count admitted only in graphics domain"); break; }
   case 0xc0031068u: refused(1,4); refused(3,1); break;
   case 0xc0033700u: { refused(1,0x00100201u); refused(2,source[2]|1u); auto variant=source; variant[4]=1; Check(Pm4Execution::GuestPacketSupported(variant,graphics,pushed),"WRITE_DATA value is not specialized"); break; }
   case 0xc0027904u: refused(1,0x343); refused(2,0xc8030001u); break;
   case 0xc0053c00u: { refused(1,0x17); refused(1,0x03); refused(2,source[2]|1u); auto variant=source; variant[1]=0x12; variant[5]=0xfffffffeu; variant[6]=26; Check(Pm4Execution::GuestPacketSupported(variant,graphics,pushed),"graphics wait accepts other functions, masks and polls"); break; }
   case 0xc0061050u: case 0xc0065800u: refused(1,source[1]|0x40000000u); refused(3,0x100); refused(5,1); refused(6,0x10000); refused(7,source[7]|2u); Check(Pm4Execution::GuestPacketSupported(source,false,pushed)==(source[0]==0xc0065800u && !(source[7]&1u)),"only native ACQUIRE_MEM without GLI_ALL shares the compute contract"); break;
   case 0xc0027600u: {
    refused(1,Pm4::COMPUTE_USER_DATA_0+15);
    const std::array<uint32_t,3> limits{0xc0017600u,Pm4::COMPUTE_RESOURCE_LIMITS,0x8000u}; std::vector<uint32_t> copied;
    Check(VM::TryWriteBacking(at,limits.data(),sizeof(limits)) && execution.SnapshotGuestPacket(0,copied)==Status::Ready && std::equal(copied.begin(),copied.end(),limits.begin(),limits.end()) && Pm4Execution::GuestPacketSupported(copied,false) && Pm4Execution::GuestPacketSupported(copied,true),"owned RESOURCE_LIMITS packet reaches existing compute-register admission in both queue domains");
    for (uint32_t value:{0u,UINT32_MAX}) { copied[2]=value; Check(Pm4Execution::GuestPacketSupported(copied,false),"RESOURCE_LIMITS payload is not specialized to the observed game value"); }
    for (uint32_t offset:{Pm4::COMPUTE_RESOURCE_LIMITS-1,Pm4::COMPUTE_RESOURCE_LIMITS+1,Pm4::COMPUTE_RESOURCE_LIMITS|0x10000u}) { copied[1]=offset; Check(!Pm4Execution::GuestPacketSupported(copied,false),"RESOURCE_LIMITS admission cannot reach neighboring or high-bit offsets"); }
    copied.assign(limits.begin(),limits.end()); copied[0]|=1u; Check(!Pm4Execution::GuestPacketSupported(copied,false),"predicated RESOURCE_LIMITS remains closed"); copied[0]=limits[0]|2u; Check(!Pm4Execution::GuestPacketSupported(copied,false),"unsupported RESOURCE_LIMITS header flags remain closed");
    copied.assign(limits.begin(),limits.end()); copied.pop_back(); Check(!Pm4Execution::GuestPacketSupported(copied,false),"truncated RESOURCE_LIMITS cannot read beyond the owned packet"); copied.assign(limits.begin(),limits.end()); copied.push_back(0); Check(!Pm4Execution::GuestPacketSupported(copied,false),"RESOURCE_LIMITS suffix is not consumed"); copied[0]=0xc0027600u; Check(!Pm4Execution::GuestPacketSupported(copied,false),"RESOURCE_LIMITS cannot admit a second register write");
    Check(owned==saved && VM::DirectPm4MutationCallsForTest()==mutation_calls,"RESOURCE_LIMITS classification preserves prior owned bytes and mapping effects"); break;
   }
   default: Check(false,"every inherited PM4 format has a payload/domain contract");
  }
  auto truncated=source; truncated.pop_back(); auto suffix=source; suffix.push_back(0xdeadbeefu); Check(!Pm4Execution::GuestPacketSupported(truncated,graphics,pushed) && !Pm4Execution::GuestPacketSupported(suffix,graphics,pushed),"packet boundary cannot silently consume suffix or truncated words");
  uint32_t left=0,right=0; Check(VM::TryReadBacking(at-4,&left,4) && VM::TryReadBacking(at+source.size()*4,&right,4) && left==guard && right==guard,"classification preserves both exterior guest canaries");
  uint32_t changed=0; Check(VM::TryWriteBacking(alias+0x100,&changed,4) && owned==saved,"source alias mutation cannot change current owned packet"); owned[0]^=0x80000000u; Check(!Pm4Execution::GuestPacketSupported(owned,graphics,pushed),"malformed packet rejected before any handler"); const auto effects=VM::DirectPm4MutationCallsForTest(); Check(VM::KernelMprotect(reinterpret_cast<void*>(view),0x4000,1)==Libs::LibKernel::KERNEL_ERROR_EBUSY && VM::DirectPm4MutationCallsForTest()==effects,"PM4 root mapping retained through failure"); execution.ReleaseGuestRoot(); Oracle(marker);
 };
 packet("PM4_DRAW_AUTO_GATE_PASS",{0xc0012d00u,3,2},true);
#if defined(KYTY_FEX_GUEST)
 Check(!Pm4Execution::GuestPacketSupported(std::array<uint32_t,5>{0xc0032400u,4,Pm4::SH_NOP,Pm4::SH_NOP,2},true),"non-indexed indirect guest packet refused");
#endif
 packet("PM4_DRAW_INDEX_INDIRECT_GATE_PASS",{0xc0032500u,0,Pm4::SH_NOP,Pm4::SH_NOP,0},true);
 packet("PM4_MARKER6_GATE_PASS",{0xc004102cu,0x64636261,0x68676665,0x6c6b6a69,0x706f6e6d,0},true);
 packet("PM4_MARKER4_GATE_PASS",{0xc002102cu,0x64636261,0x68676665,0},true);
 packet("PM4_POP_MARKER2_GATE_PASS",{0xc0001030u,0},true);
 packet("PM4_RELEASE_MEM_IRQ_GATE_PASS",{0xc0061060u,0x06000514u,0x01010000u,0,0,0,0,0xabcd},true);
 packet("PM4_RELEASE_MEM_GFX_FLUSH_GATE_PASS",{0xc0064900u,0x0030e514u,0x00010000u,0,0,0,0,0},true);
 packet("PM4_CS_PARTIAL_FLUSH_GATE_PASS",{0xc0004600u,0x407},true);
 packet("PM4_PS_PARTIAL_FLUSH_GATE_PASS",{0xc0004600u,0x2e},true);
 packet("PM4_CB_META_FLUSH_GATE_PASS",{0xc0004600u,0x2c},true);
 packet("PM4_DB_META_FLUSH_GATE_PASS",{0xc0004600u,0x410},true);
 { const auto compute=[](std::initializer_list<uint32_t> words) { return Pm4Execution::GuestPacketSupported(std::vector<uint32_t>(words),false); }; const uint32_t lo=uint32_t(target),hi=uint32_t(target>>32);
   Check(compute({0xc0004600u,0x407}) && compute({0xc0004600u,0x40f}) && compute({0xc0004600u,0x410}) && compute({0xc0004600u,0x16}) && compute({0xc0004600u,0x72c}) && compute({0xc0004600u,0x2e}) && !compute({0xc0004600u,0x408}) && !compute({0xc0004600u,0x416}) && !compute({0xc0004600u,0x80000407u}),"compute event writes follow TriggerEvent; other types and cache indices stay refused");
   Check(compute({0xc0001000u,0}) && compute({0xc0021000u,0,0x12345678u,0}) && !compute({0xc0021004u,0,0,0}),"compute R_ZERO NOP padding of any length and content");
   Check(compute({0xc0065800u,0x80000000u,1,0,0x0503c028u,0,25,0x9000}) && !compute({0xc0061050u,0x80000000u,1,0,0x0503c028u,0,25,0x9000}),"native ACQUIRE_MEM admitted on compute; the custom alias stays graphics-only");
   Check(compute({0xc0053c00u,0x112,lo,hi,7,0xff,10}) && compute({0xc0079300u,0x06000016u,lo,hi,1,2,3,4,0}) && !compute({0xc0053c00u,0x17,lo,hi,0,0,0}) && !compute({0xc0053c00u,0x03,lo,hi,0,0,0}) && !compute({0xc0053c00u,0x53,lo,hi,0,0,0}),"compute waits accept functions 0-6; function 7, register space and other operations stay refused");
   Check(!compute({0xc0053c00u,0x13,lo,hi,1,0,0}) && !compute({0xc0053c00u,0x13,lo,hi,0x100,0xff,10}) && !compute({0xc0079300u,0x06000013u,lo,hi,1,0,0,0,0}) && compute({0xc0053c00u,0x10,lo,hi,1,0,0}) && compute({0xc0053c00u,0x13,lo,hi,1,0xff,10}),"waits that can never complete stay refused");
   Check(compute({0xc0053c00u,0x13,lo,hi,0,0,0}) && compute({0xc0053c00u,0x14,lo,hi,1,0,0}) && compute({0xc0053c00u,0x11,lo,hi,1,0,0}) && compute({0xc0079300u,0x06000013u,lo,hi,0,0,0,0,0}) && !compute({0xc0053c00u,0x16,lo,hi,0,0,0}) && !compute({0xc0079300u,0x06000013u,lo,hi,0,1,0xffffffffu,0,0}),"zero-mask waits that already hold stay admitted; a reference outside the 64-bit mask stays refused");
   Check(compute({0xc0027904u,0x342,0xc8010000u|hi,lo}) && compute({0xc0027904u,0x342,0xc8020005u,lo}) && !compute({0xc0027904u,0x342,0xc9020000u|hi,lo}),"compute wait labels pass at any address; semaphore labels stay refused");
   Check(compute({0xc0061060u,0x528u,0x20010000u,lo,hi,0x12345678u,0,0}) && !compute({0xc0061060u,0x528u,0x21010000u,lo,hi,0x12345678u,0,0}),"compute 32-bit release shares the graphics contract");
   const auto gfx=[](std::initializer_list<uint32_t> words) { return Pm4Execution::GuestPacketSupported(std::vector<uint32_t>(words),true); };
   Check(gfx({0xc0004200u,0}) && gfx({0xc0001300u,6}) && gfx({0xc0002a00u,2}) && !gfx({0xc0002a00u,3}) && gfx({0xc004105cu,0,1,0,2,0}) && gfx({0xc0051018u,0,1,0,0,0,0}) && !compute({0xc004105cu,0,1,0,2,0}) && !compute({0xc0004200u,0}),"graphics PFP sync, index size and type, flip and flip wait; compute stays closed");
   Check(gfx({0xc0004600u,0x40f}) && gfx({0xc0004600u,0x716}) && !gfx({0xc0004600u,0x408}) && !gfx({0xc0024600u,0x138,lo,hi}) && gfx({0xc0021000u,1,2,3}) && gfx({0xc0053c00u,0x112,lo,hi,7,0xff,10}) && gfx({0xc0079300u,0x06000016u,lo,hi,1,2,3,4,0}) && !gfx({0xc0053c00u,0x17,lo,hi,0,0,0}),"graphics events, NOP padding and waits share the compute contract");
   Check(gfx({0xc0027904u,0x342,0xc8020005u,lo}) && !gfx({0xc0027904u,0x342,0xc9020000u|hi,lo}) && gfx({0xc0033700u,0x00100200u,lo,hi,0x12345678u}) && !gfx({0xc0033700u,0x00100201u,lo,hi,1}) && gfx({0xc0012600u,lo,hi}) && gfx({0xc0012600u,0,0}) && !compute({0xc0012600u,lo,hi}) && !gfx({0xc0042700u,0,lo,hi,3,0}) && !gfx({0xc0016900u,Pm4::CB_COLOR_CONTROL,0}),"graphics labels and written values open; index base stored only; an indexed draw above its maximum count stays refused; direct context registers bypass this filter for the ProcessPm4 interception");
   const std::initializer_list<uint32_t> write_two{0xc0043700u,0x00100200u,0x134f0600u,2,1,0};
   const uint64_t last_word=Common::GuestMemory::Domain-sizeof(uint32_t);
   Check(gfx(write_two) && compute(write_two) && compute({0xc0043700u,0x06000100u,lo,hi,1,0}) && !compute({0xc0043700u,0x06000400u,lo,hi,1,0}) &&
         !gfx({0xc0033700u,0x02000200u,lo,hi,1}) && !compute({0xc0033700u,0x00000100u,lo,hi,1}) && !compute({0xc0043700u,0x00110200u,lo,hi,1,0}) &&
         !gfx({0xc0043700u,0x00100300u,lo,hi,1,0}) && !gfx({0xc0043700u,0x00100200u,uint32_t(last_word),uint32_t(last_word>>32),1,0}),
         "consecutive WRITE_DATA shares both queues; one dword keeps its control; fixed address, GDS and destination span overflow refuse");
   Check(gfx({0xc0021100u,1,lo&~7u,hi}) && compute({0xc0021102u,1,lo&~7u,hi}) && !gfx({0xc0021100u,2,lo&~7u,hi}) && !gfx({0xc0021104u,1,lo&~7u,hi}) && !gfx({0xc0021100u,1,(lo&~7u)|1u,hi}) && gfx({0xc0032200u,lo,hi,0,8}) && compute({0xc0032200u,lo,hi,0,0x3fff}) && !gfx({0xc0032200u,lo|1u,hi,0,8}) && !gfx({0xc0032200u,lo,hi,1,8}) && !gfx({0xc0032200u,lo,hi,0,0x4000}) && !gfx({0xc0032200u,0,0,0,8}),"SET_BASE stores only the handler's encoding; COND_EXEC needs an aligned valid label and a 14-bit count");
   Check(gfx({0xc0011600u,0,0x41u}) && compute({0xc0011600u,0x10u,0x41u}) && !gfx({0xc0011600u,2,0x41u}) && !gfx({0xc0011600u,0,0x10041u}) && GpuCodeRequest{71,0x1000,8,5,{0xc0011600u,0,0x41u,0,0}}.Valid() && !GpuCodeRequest{71,0x1000,8,6,{0xc0011600u,0,0x41u,0,0}}.Valid() && GpuCodeRequest{71,0x1000,8,5,{}}.PositionValid() && !GpuCodeRequest{71,0x1000,8,6,{}}.PositionValid() && !GpuCodeRequest{71,0x1000,8,4,{0xc0031500u,1,1,1,0x41u}}.Valid() && !GpuCodeRequest{71,0x1000,8,0,{0xc0011600u,0,0x40u,0,0}}.Valid() && !GpuCodeRequest{71,0x1000,8,0,{0xc0011600u,0,0x41u,1,0}}.Valid() && !GpuCodeRequest{71,0x1000,8,0,{0xc0002a00u,2,0,0,0}}.Valid() && GpuCodeRequest{71,0x1000,8,3,{0xc0031500u,1,1,1,0x41u}}.Valid(),"DISPATCH_INDIRECT opens on both queues with a dword data offset and the direct initiator mask; its 3-dword request is valid up to the root end, as is a bare resume position, a direct request keeps 5 dwords, other packets stay invalid");
   Check(gfx({0xc0005900u,0x80000000u}) && compute({0xc0005900u,0x81000000u}) && !gfx({0xc0005900u,0}) && !compute({0xc0005900u,0x01000000u}) && !gfx({0xc0005900u,0x80000001u}) && gfx({0xc0022000u,0x1100u,lo&~15u,hi}) && !gfx({0xc0022000u,0x10000u,lo&~15u,hi}) && !gfx({0xc0022000u,0x1100u,lo&~15u,0x10000u}) && !compute({0xc0022000u,0,lo&~15u,hi}) && compute({0xc0033700u,0x00100200u,lo,hi,1}) && !compute({0xc0033700u,0x00100201u,lo,hi,1}) && !compute({0xc0012d00u,4,2}),"valid REWIND only, predication clear and one-word WRITE_DATA on compute; predication with an address stays refused");
   Check(gfx({0xc0055000u,0xc6106000u,0,0,4,0,0x40000004u}) && !gfx({0xc0055000u,0xc6106000u,0,0,0x10000u,0,0x40000004u}),"blocking GDS fills retain the GDS range and selector checks");
   Check(gfx({0xc0055000u,0xc0306001u,0,0,0x007a7ac0u,4,0x40000004u}) &&
         gfx({0xc0055000u,0xc4306001u,0,0,0x00201480u,4,0x40000004u}) &&
         gfx({0xc0055000u,0xc6306000u,0,0,0x5b408000u,5,0x40000004u}) &&
         !compute({0xc0055000u,0xc6306000u,0,0,lo,hi,0x40000004u}) &&
         !gfx({0xc0055000u,0xc6306000u,0,0,lo|1u,hi,0x40000004u}) &&
         !gfx({0xc0055000u,0xc6306000u,0,0,lo,hi,0x40000008u}) &&
         !compute({0xc0055000u,0xc4306001u,0,0,lo,hi,0x40000004u}) &&
         !gfx({0xc0055000u,0xc6306001u,0,0,lo,hi,0x40000004u}) &&
         !gfx({0xc0055000u,0xc4306001u,0,1,lo,hi,0x40000004u}) &&
         !gfx({0xc0055000u,0xc4306001u,0,0,lo,hi,0x40000008u}),
         "graphics blocking immediate DMA admits the captured one-word form");
   constexpr uint32_t lod=0xc0038e00u,bytes=0x840u,report_and_reset=0x00080000u;
   Check(gfx({lod,0,0,0,0}) && gfx({lod,bytes,0x007a7ac0u,4,report_and_reset}) &&
         gfx({lod,bytes,0x007aff00u,4,report_and_reset}) && gfx({lod,bytes,0xfffff7c0u,0xffu,report_and_reset}) &&
         !compute({lod,0,0,0,0}) &&
         !compute({lod,bytes,0x007a7ac0u,4,report_and_reset}),
         "exact no-output and observed report-and-reset packets open only on graphics");
   Check(!gfx({lod|1u,0,0,0,0}) && !gfx({lod,0,0,0}) && !gfx({lod,0,0,0,0,0}) &&
         !gfx({lod,0,lo,hi,0}) && !gfx({lod,0,0,0,report_and_reset}) &&
         !gfx({lod,bytes,0,0,report_and_reset}) && !gfx({lod,bytes,lo|4u,hi,report_and_reset}) &&
         !gfx({lod,bytes,0xfffff800u,0xffu,report_and_reset}) &&
         !gfx({lod,bytes,lo,hi,0x00040000u}) && !gfx({lod,bytes-4,lo,hi,report_and_reset}),
         "LOD stats reject wrong packet lengths, nonneutral no-output forms, invalid report spans and unsupported controls");
   Check(gfx({0xc0055000u,0xa4306000u,4,0,0x6f9e6000u,5,0x40000004u}) && !gfx({0xc0055000u,0xa4306000u,0x10000u,0,lo,hi,0x40000004u}) && !gfx({0xc0055000u,0xa4306000u,4,0,lo,hi,0x40000008u}),"blocking GDS copy is one bounded word with a valid scalar destination");
   Check(compute({0xc0055000u,0x46306000u,0x12345678u,0,lo,hi,0x40000004u}) && gfx({0xc0055000u,0x40000000u,0,0,lo,hi,0xc0000004u}) && compute({0xc0055000u,0x46306001u,0,0,lo,hi,4}) && compute({0xc0055000u,0x46106000u,0,0,0xc68u,0,0x40000004u}) && gfx({0xc0055000u,0x46106001u,0,0,0xfffcu,0,4}) && !compute({0xc0055000u,0x46106000u,0,0,0xfffcu,0,8}) && !compute({0xc0055000u,0x46106000u,0,0,0xc68u,1,4}) && !compute({0xc0055000u,0x46106000u,0,0,0xc6au,0,4}) && !compute({0xc0055000u,0x46106000u,0,0,0xc68u,0,0}) && !compute({0xc0055000u,0x46206000u,0,0,lo,hi,4}) && !compute({0xc0055000u,0x06306000u,0,0,lo,hi,4}) && !compute({0xc0055000u,0x26106000u,0,0,0xc68u,0,4}) && !compute({0xc0055000u,0xc6306000u,0,0,lo,hi,4}) && !compute({0xc0055000u,0x46306000u,0,0,lo,hi,8}) && !compute({0xc0055000u,0x46306000u,0,0,lo,hi,0x08000004u}) && !compute({0xc0055000u,0x46306000u,0,0,lo|2u,hi,4}) && compute({0xc0055000u,0x24306000u,0xc68u,0,lo,hi,0x40000004u}) && gfx({0xc0055000u,0x24306001u,0xfffcu,0,lo,hi,4}) && !compute({0xc0055000u,0x24306000u,0x10000u,0,lo,hi,4}) && !compute({0xc0055000u,0x24306000u,0xc6au,0,lo,hi,4}) && !compute({0xc0055000u,0x24306000u,0xc68u,1,lo,hi,4}) && !compute({0xc0055000u,0x24306000u,0xc68u,0,lo,hi,8}),"DMA_DATA opens on both queues and either engine as an immediate fill (one dword to memory, or any dword range inside the 64 KiB GDS) or a one-dword GDS-to-memory copy; other scalar forms, GDS overflow, misalignment, and selector extensions stay refused");
   const std::array<uint32_t,7> dma{0xc0055000u,0xe6304000u,0xec027000u,0x10,0x50a36000u,5,0x40010000u};
   Check(Pm4Execution::GuestPacketSupported(dma,true) && !Pm4Execution::GuestPacketSupported(dma,false),
         "blocking 64 KiB memory DMA is admitted only on graphics");
   const std::array<uint32_t,7> smaller_dma{dma[0],dma[1],0xec023000u,0x10,0x50a32000u,5,0x40004000u};
   Check(Pm4Execution::GuestPacketSupported(smaller_dma,true) && !Pm4Execution::GuestPacketSupported(smaller_dma,false) &&
         gfx({dma[0],dma[1],dma[2],dma[3],dma[4],dma[5],0x40001000u}) && gfx({dma[0],dma[1],0x136c3cf0u,2,0x20c1a000u,2,0x00010000u}) &&
         gfx({dma[0],dma[1],dma[2],dma[3],dma[4]+4u,dma[5],dma[6]}),
         "blocking 16 KiB memory DMA, the aligned lower bound and dword-aligned spans with or without RAW_WAIT are admitted on graphics");
   Check(!gfx({dma[0],dma[1]^0x80000000u,dma[2],dma[3],dma[4],dma[5],dma[6]}) &&
         !gfx({dma[0],dma[1],dma[2],dma[3],dma[4],dma[5],dma[6]^0x80000000u}) &&
         !gfx({dma[0],dma[1],dma[2],dma[3],dma[4],dma[5],0x40011000u}) &&
         !gfx({dma[0],dma[1],dma[2],dma[3],dma[4],dma[5],0x40001004u}) &&
         !gfx({dma[0],dma[1],dma[2],dma[3],dma[4],dma[5],0x40000000u}) &&
         !gfx({dma[0],dma[1],dma[2],dma[3],dma[2]+0x1000u,dma[3],dma[6]}) &&
         !gfx({dma[0],dma[1],dma[2]+2u,dma[3],dma[4],dma[5],dma[6]}) &&
         !gfx({dma[0],dma[1],dma[2],dma[3],dma[4]+2u,dma[5],dma[6]}) &&
         !gfx({dma[0],dma[1],0xfffff000u,0xffu,dma[4],dma[5],dma[6]}) &&
         !gfx({dma[0],dma[1],dma[2],dma[3],0,0,dma[6]}),
         "memory DMA rejects different controls, sizes, overlapping or misaligned spans, and invalid guest addresses");
   const std::array<uint32_t,7> acb_dma{0xc0055000u,0x66304000u,0x538a0000u,0x11,0x04942400u,4,0x00bdd800u};
   Check(Pm4Execution::GuestPacketSupported(acb_dma,false) && !Pm4Execution::GuestPacketSupported(acb_dma,true),
         "the full-frame ACB memory DMA is admitted on compute");
   const std::array<uint32_t,7> second_acb_dma{0xc0055000u,0x66304000u,0x5447e000u,0x11,0x03d64b00u,4,0x00bdd800u};
   Check(Pm4Execution::GuestPacketSupported(second_acb_dma,false) && !Pm4Execution::GuestPacketSupported(second_acb_dma,true),
         "the second full-frame ACB copy admits a 256-byte-aligned destination on compute");
   for(const auto& [word,value]:{std::pair{1u,0x66304001u},std::pair{4u,0x04942404u},
                                std::pair{2u,0x538a0100u},std::pair{6u,0x00bdd400u},std::pair{6u,0x40bdd800u},std::pair{6u,0x80bdd800u}}) {
    auto variant=acb_dma; variant[word]=value;
    Check(!Pm4Execution::GuestPacketSupported(variant,false),"the full-frame ACB DMA requires the observed controls, alignment and size");
   }
   auto overlapping_dma=acb_dma;
   overlapping_dma[4]=acb_dma[2]+0x400u;
   overlapping_dma[5]=acb_dma[3];
   Check(!Pm4Execution::GuestPacketSupported(overlapping_dma,false),"the full-frame ACB DMA rejects overlapping virtual spans");
   Oracle("PM4_DMA_MEMORY_COPY_ADMISSION_PASS");
   {
    const std::array<uint32_t,7> to_gds{0xc0055000u,0xe6104000u,0x6f9e6000u,5,0x24u,0,0x40000004u};
    Check(Pm4Execution::GuestPacketSupported(to_gds,true) && !Pm4Execution::GuestPacketSupported(to_gds,false),
          "memory-to-GDS dword is admitted on the graphics queue");
    auto variant=to_gds; variant[4]=0xfffcu;
    Check(Pm4Execution::GuestPacketSupported(variant,true),"last aligned GDS word is in range");
    for(const auto& [word,value]:{std::pair{1u,0x66104000u},std::pair{2u,0x6f9e6001u},std::pair{4u,0x10000u},
                                  std::pair{4u,0x26u},std::pair{5u,1u},std::pair{6u,0x40000008u}}) {
     variant=to_gds; variant[word]=value;
     Check(!Pm4Execution::GuestPacketSupported(variant,true),"memory-to-GDS refuses changed control, alignment or extent");
    }
   }
   Oracle("PM4_DMA_TO_GDS_ADMISSION_PASS");
   Check(gfx({0xc0042700u,4,lo,hi,4,0}) && gfx({0xc0033500u,4,0,4,0x20}) && !gfx({0xc0042700u,4,lo,hi,4,2}) && !compute({0xc0033500u,4,0,4,0}) && !GuestIndexRangeReason(target,4,0) && std::string_view(GuestIndexRangeReason(target+1,4,0))=="index_align" && !GuestIndexRangeReason(target+2,1,1) && !GuestIndexRangeReason(target+1,4,2),"direct indexed draws open on graphics with a DMA source; auto-index source, compute and misaligned indices stay refused");
   DrawIndexArgs mesh_point{.index_count=1,.instance_count=512,.offset_source=DrawOffsetSource::IndirectArgs};
   Check(GuestMeshSinglePointIndexSupported(mesh_point),"one index16 value serves all mesh instances");
   mesh_point.index_count=2;
   Check(!GuestMeshSinglePointIndexSupported(mesh_point),"a multi-index draw needs a bound index stream");
   mesh_point.index_count=1; mesh_point.index_type_and_size=1;
   Check(!GuestMeshSinglePointIndexSupported(mesh_point),"the mesh point path uses a leased index16");
   mesh_point.index_type_and_size=0; mesh_point.first_instance=1;
   Check(!GuestMeshSinglePointIndexSupported(mesh_point),"mesh point preserves native instance numbering");
   {
    const uint64_t header=memory+0x2000, at=view+0x100;
    constexpr uint32_t canary=0xa5a5a5a5u;
    const std::array<uint32_t,7> before{canary,canary,canary,canary,canary,canary,canary};
    const std::array<uint32_t,7> expected{canary,0xc0033500u,0x5e80,0,0x5e80,0,canary};
    std::array<uint32_t,7> observed{};
    auto* cursors=Common::GuestMemory::Pointer<std::array<uint64_t,7>>(header,56);
    const std::array<uint64_t,7> image{at,at+20,at,at+20,0,0,0};
    *cursors=image;
    Check(VM::TryWriteBacking(at-4,before.data(),sizeof(before)),"seed draw offset packet and sentinels");
    const auto draw_offset=Thunk(linker,"Gen5::AgcDcbDrawIndexOffset");
    Check(Returned(draw_offset,{header,0,0x5e80,0x40000000})==at,"DrawIndexOffset returns the guest packet address");
    auto advanced=image; advanced[2]+=20;
    Check(*cursors==advanced && VM::TryReadBacking(at-4,observed.data(),sizeof(observed)) && observed==expected &&
          Pm4Execution::GuestPacketSupported(std::span(observed).subspan(1,5),true),
          "DrawIndexOffset publishes five native words and only advances the guest write cursor");
   }
   Oracle("GRAPHICS_INDEXED_DRAW_ADMISSION_PASS");
   {
    const uint64_t header=memory+0x2000, at=view+0x100, destination=target+0x100;
    constexpr uint32_t canary=0x5a5a5a5au;
    const std::array<uint32_t,6> initial{canary,canary,canary,canary,canary,canary};
    std::array<uint32_t,6> event{};
    auto* cursors=Common::GuestMemory::Pointer<std::array<uint64_t,7>>(header,56);
    const std::array<uint64_t,7> image{at,at+16,at,at+16,0,0,0};
    *cursors=image;
    Check(VM::TryWriteBacking(at-4,initial.data(),sizeof(initial)),"seed occlusion event packet sentinels");
    const auto event_write=Thunk(linker,"Gen5::AgcDcbEventWrite");
    Check(Returned(event_write,{header,0x39,destination+3})==at,"addressed event returns the old guest cursor");
    auto advanced=image; advanced[2]+=16;
    Check(*cursors==advanced && VM::TryReadBacking(at-4,event.data(),sizeof(event)) &&
          event==std::array<uint32_t,6>{canary,0xc0024600u,0x139u,uint32_t(destination),uint32_t(destination>>32),canary},
          "addressed event emits a four-word native packet with a normalized guest address");
    const auto dump=std::span(event).subspan(1,4);
    Check(Pm4Execution::GuestPacketSupported(dump,true) && !Pm4Execution::GuestPacketSupported(dump,false) &&
          !gfx({0xc0024600u,0x139,0,0}) && !gfx({0xc0024600u,0x139,uint32_t(destination)|1u,uint32_t(destination>>32)}) &&
          !gfx({0xc0024600u,0x239,uint32_t(destination),uint32_t(destination>>32)}) &&
          !gfx({0xc0024600u,0x139,0xfffffff8u,0xff}),
          "occlusion event admission is graphics-only with the exact selector and complete counter span");

    std::array<uint32_t,VM::DirectPm4BlockWriteDwords> data{};
    data.back()=canary;
    const uint64_t source=memory+0x2100;
    std::memcpy(Common::GuestMemory::Pointer<void>(source,sizeof(data)),data.data(),sizeof(data));
    const auto write_data=Thunk(linker,"Gen5::AgcDcbWriteData");
    std::array<uint32_t,4+VM::DirectPm4BlockWriteDwords> write{};
    for(const uint8_t single_address:{0,1}) {
     *cursors={at,at+sizeof(write),at,at+sizeof(write),0,0,0};
     Code guest_write;
     guest_write.B({0x48,0x83,0xec,0x08,0x6a,0x01,0x6a,single_address});
     guest_write.Mov(7,header); guest_write.Mov(6,5); guest_write.Mov(2,0); guest_write.Mov(1,destination);
     guest_write.Mov(8,source); guest_write.Mov(9,data.size()); guest_write.Mov(0,write_data);
     guest_write.B({0xff,0xd0,0x48,0x83,0xc4,0x18,0xc3});
     Check(Returned(guest_write.Load("fixture-occlusion-write-data"),{})==at &&
           VM::TryReadBacking(at,write.data(),sizeof(write)) && Pm4Execution::GuestPacketSupported(write,true) &&
           Pm4Execution::GuestPacketSupported(write,false)==!single_address && std::equal(data.begin(),data.end(),write.begin()+4),
           "native 64-dword write preserves the inline data, fixed address remains graphics only");
     Check(VM::DirectPm4WriteDataSize(write)==(single_address ? 4u : 256u) && (*cursors)[2]==at+sizeof(write),
           "block write preserves the increment mode and advances the cursor by the whole packet");
    }
    write[1]^=0x02000000u;
    Check(!Pm4Execution::GuestPacketSupported(write,true),"fixed-address block write refuses a different cache control");
    std::vector<uint32_t> too_long(write.begin(),write.end());
    too_long.push_back(0);
    too_long[0]=0xc0433700u;
    too_long[1]=0x00100200u;
    Check(!Pm4Execution::GuestPacketSupported(too_long,true),"consecutive block write refuses 65 dwords");
   }
   Oracle("PM4_OCCLUSION_ADMISSION_PASS");
   {
    const uint64_t header=memory+0x2000, at=view+0x100, args=0x5074063c0;
    const uint32_t guard=0xa5a5a5a5u;
    const std::array<uint32_t,6> initial{guard,guard,guard,guard,guard,guard};
    const std::array<uint32_t,6> expected{guard,0xc0021600u,uint32_t(args),uint32_t(args>>32),0x41u,guard};
    std::array<uint32_t,6> observed{};
    auto* cursors=Common::GuestMemory::Pointer<std::array<uint64_t,7>>(header,56);
    const auto indirect=Thunk(linker,"Gen5::AgcAcbDispatchIndirect");
    Check(Returned(indirect,{0,UINT64_MAX,1})==0,"NULL ACB returns NULL before touching arguments");
    const std::array<uint64_t,7> exhausted{at,at+12,at,at+12,0,0,0};
    *cursors=exhausted;
    Check(VM::TryWriteBacking(at-4,initial.data(),sizeof(initial)) &&
          Returned(indirect,{header,args,1})==0 && *cursors==exhausted &&
          VM::TryReadBacking(at-4,observed.data(),sizeof(observed)) && observed==initial,
          "ACB without room for four words returns NULL and leaves both outputs untouched");
    *cursors={at,at+16,at,at+16,0,0,0};
    Check(Returned(indirect,{header,args,1})==at && (*cursors)[2]==at+16 &&
          VM::TryReadBacking(at-4,observed.data(),sizeof(observed)) && observed==expected,
          "ACB encodes the whole address and advances exactly four words between sentinels");
    auto request=GpuCodeRequest{71,at,4,0,{observed[1],observed[2],observed[3],observed[4]}};
    Check(Pm4Execution::GuestPacketSupported(std::span(observed).subspan(1,4),false) && request.Valid() && request.PacketDwords()==4,
          "absolute indirect dispatch retains the four-word compute request");
    request.packet[4]=1;
    Check(!request.Valid() && !compute({0xc0021600u,0,0,0x41u}) &&
          !compute({0xc0021600u,0xfffffffcu,0xff,0x41u}) && !compute({0xc0021600u,uint32_t(args),uint32_t(args>>32),0}),
          "absolute indirect rejects extra request words, incomplete addresses and disabled initiator");
   }
   Oracle("PM4_ABSOLUTE_DISPATCH_ADMISSION_PASS");
   Check(gfx({0xc0064900u,0x0030e504u,0x42010000u,lo&~7u,hi,1,0,0}) && gfx({0xc0064900u,0x06200504u,0x42010000u,lo&~7u,hi,1,0,1}) && !gfx({0xc0064900u,0x06200504u,0x42010000u,lo&~7u,hi,1,0,0x08000000u}) && !compute({0xc0064900u,0x0030e504u,0x42010000u,lo&~7u,hi,1,0,0}),"64-bit EOP release with interrupt after write confirm opens on graphics only, with a 27-bit interrupt context");
   Check(gfx({0xc0064900u,0x06000514u,0x01010000u,0,0,0,0,0xa}) && !gfx({0xc0064900u,0x06000514u,0x01010000u,0,0,0,0,0x08000000u}) && compute({0xc0064900u,0x0630e514u,0x01010000u,0,0,0,0,0xa}) && !compute({0xc0064900u,0x0610e514u,0x01010000u,0,0,0,0,0xa}) && !compute({0xc0064900u,0x0630e514u,0x01010000u,0,0,0,1,0xa}) && gfx({0xc0064900u,0x06000528u,0x01010000u,0,0,0,0,0xa}) && gfx({0xc0064900u,0x0600052du,0x01010000u,0,0,0,0,0xa}) && !gfx({0xc0064900u,0x06000529u,0x01010000u,0,0,0,0,0xa}),"interrupt-only release carries any 27-bit context, on either queue, with the 0x504 cache actions");
   Check(!gfx({0xc0073a00u,4,lo,hi,1,0,0,1,0}) && !gfx({0xc0032400u,0,0,0,2}) && !gfx({0xc0083800u,0,Pm4::SH_NOP,Pm4::SH_NOP,0,1,0,0,20,0}) && !compute({0xc0021600u,lo|1u,hi,1}) && !compute({0xc0023f00u,lo,hi,4}) && !compute({0xc0044000u,0x00100500u,lo,hi,lo,hi}) && !gfx({0xc0001200u,1}) && !gfx({0xc0004600u,0x0e}) && !gfx({0xc0024600u,0x138,lo,hi}),"multi-instanced indexed draws, non-indexed indirect draws, misaligned dispatch args, indirect buffer, copy, stateful clear and logged events stay refused");
   const std::array<uint32_t,2> words{0xffff1000u,0xc0001000u}; const uint64_t at=view+0x100; Check(VM::TryWriteBacking(at,words.data(),sizeof(words)),"one-word NOP root published"); Pm4Execution execution(VM::RetainDirectPm4Root(at,uint32_t(words.size()))); std::vector<uint32_t> copied; Check(execution.SnapshotGuestPacket(0,copied)==Status::Ready && copied==std::vector<uint32_t>{0xffff1000u},"one-word NOP snapshot stops at its header inside a short root"); execution.ReleaseGuestRoot(); }
 packet("PM4_NOP10_ZERO_GATE_PASS",{0xc0081000u,0,0,0,0,0,0,0,0,0},true);
 packet("PM4_NUM_INSTANCES_GATE_PASS",{0xc0002f00u,UINT32_MAX},true);
 packet("PM4_CONTEXT_STATE_GATE_PASS",{0xc0031068u,3,0,0,0},true);
 Check(!Pm4Execution::GuestPacketSupported(std::array<uint32_t,3>{0xc0011068u,2,0},true,false) && Pm4Execution::GuestPacketSupported(std::array<uint32_t,3>{0xc0011068u,2,0},true,true),"context pop requires saved state");
 packet("PM4_WRITE_DATA32_GATE_PASS",{0xc0033700u,0x00100200u,uint32_t(target),uint32_t(target>>32),0},true);
 packet("PM4_RELEASE32_GATE_PASS",{0xc0061060u,0x00000528u,0x20010000u,uint32_t(target),uint32_t(target>>32),0x12345678u,0,0},true);
 packet("PM4_RELEASE64_GATE_PASS",{0xc0061060u,0x00000528u,0x40010000u,uint32_t(target),uint32_t(target>>32),1,2,0},true);
 packet("PM4_WAIT32_PREAMBLE_GATE_PASS",{0xc0027904u,0x342,0xc8010001u,0},true);
 packet("PM4_WAIT32_GATE_PASS",{0xc0053c00u,0x13,uint32_t(target),uint32_t(target>>32),1,UINT32_MAX,25},true);
 Check(Pm4Execution::GuestPacketSupported(std::array<uint32_t,8>{0xc0061050u,0x80000000u,0,0,0,0,10,0x9000},true),"zero-size ACQUIRE_MEM alias remains admitted");
 packet("PM4_ACQUIRE_MEM_GATE_PASS",{0xc0065800u,0x80000000u,1,0,0x0503c028u,0,25,0x9000},true);
 Check(Pm4Execution::GuestPacketSupported(std::array<uint32_t,8>{0xc0061050u,0x00287fc3u,17,0,18,0,25,0xc3a0},true),"prior c3a0 ACQUIRE_MEM alias remains admitted");
 packet("PM4_ACQUIRE_MEM_GFX_GATE_PASS",{0xc0065800u,0,0xfffffffeu,0xff,1,0,25,0x380},true);
 packet("PM4_ACQUIRE_MEM_GLI_ALL_GATE_PASS",{0xc0065800u,0x7fc0u,0xfffffffeu,0xff,1,0,25,0xc3a1u},true);
 Check(!Pm4Execution::GuestPacketSupported(std::array<uint32_t,8>{0xc0061050u,0x7fc0u,0xfffffffeu,0xff,1,0,25,0xc3a1u},true),"custom ACQUIRE_MEM alias keeps GLI_ALL closed");
 packet("PM4_MARKER3_GATE_PASS",{0xc001102cu,0x64636261,0},true);
 packet("PM4_CS_USER_SGPR_GATE_PASS",{0xc0027600u,Pm4::COMPUTE_USER_DATA_0,7,9},false);
 // SH executes here, after all inherited PM4 gate oracles, as in the prototype's effective call order.
 { const auto gfx=[](std::initializer_list<uint32_t> words,bool graphics=true) { return Pm4Execution::GuestPacketSupported(std::vector<uint32_t>(words),graphics); };
  Check(gfx({0xc0047600u,Pm4::SPI_SHADER_USER_DATA_GS_0,0x042fe188u,5,0x074050f0u,5}) && gfx({0xc0017600u,Pm4::SPI_SHADER_USER_DATA_PS_0+31,1}) && !gfx({0xc0027600u,Pm4::SPI_SHADER_USER_DATA_HS_0+31,1,2}) && !gfx({0xc0047600u,Pm4::SPI_SHADER_USER_DATA_GS_0,1,2,3,4},false),"graphics user SGPR writes admitted within their 32 slots; compute stays closed");
  Check(gfx({0xc0027600u,Pm4::SPI_SHADER_USER_DATA_ADDR_LO_GS,0x02dfb0d8u,5}) && !gfx({0xc0027600u,Pm4::SPI_SHADER_USER_DATA_ADDR_LO_GS,0x02dfb0d8u,5},false),"GS user-data address writes use the graphics SH path only");
  Check(gfx({0xc0027600u,Pm4::SPI_SHADER_PGM_LO_PS,0x1234u,0}) && !gfx({0xc0017600u,Pm4::SPI_SHADER_PGM_LO_HS,1}) && !gfx({0xc0017600u,Pm4::COMPUTE_START_X,1}) && !gfx({0xc0017600u,Pm4::SH_NUM-1,0}),"graphics direct SH registers follow the indirect store/ignore admission");
  Check(gfx({0xc0017a00u,0x20000243u,0x400u}) && gfx({0xc0017a00u,0x20000243u,0x4c2u}) && !gfx({0xc0017a00u,0x20000243u,0x403u}) && !gfx({0xc0017a00u,0x20000243u,0x800u}) && !gfx({0xc0017a00u,0x00000243u,0x400u}) && !gfx({0xc0017a00u,0x20000243u,0x400u},false),"graphics index size UCONFIG_INDEX form only"); }
 const std::array<uint32_t,6> pairs{Pm4::SPI_GRAPHICS_SHADER_CONTROL_HS,1,Pm4::SPI_SHADER_PGM_LO_PS,0x123400u,Pm4::SPI_GRAPHICS_SHADER_CONTROL_PS,3};
 std::vector<GuestRegisterWrite> prepared; size_t first=0; Check(!PrepareGuestRegisterPairs(Pm4::IT_SET_SH_REG_INDIRECT,pairs,prepared,first) && prepared.size()==3 && first==3,"all SH pairs prepared before apply"); const auto prepared_before=prepared; auto late=pairs; late[4]=Pm4::SH_NUM-1; const auto* reason=PrepareGuestRegisterPairs(Pm4::IT_SET_SH_REG_INDIRECT,late,prepared,first); Check(reason && first==2 && prepared.size()==prepared_before.size() && prepared[0].offset==prepared_before[0].offset && prepared[2].setter==prepared_before[2].setter,"late SH refusal preserves whole prepared output without prefix effects");
 Check(!GuestRegisterPairReason(Pm4::IT_SET_CONTEXT_REG_INDIRECT,Pm4::PA_CL_UCP_5_W,1) && !GuestRegisterPairReason(Pm4::IT_SET_CONTEXT_REG_INDIRECT,Pm4::CB_DCC_CONTROL,1) && GuestRegisterPairReason(Pm4::IT_SET_CONTEXT_REG_INDIRECT,Pm4::SPI_TMPRING_SIZE,1) && !GuestRegisterPairReason(Pm4::IT_SET_SH_REG_INDIRECT,Pm4::COMPUTE_START_X,0) && GuestRegisterPairReason(Pm4::IT_SET_SH_REG_INDIRECT,Pm4::COMPUTE_START_X,1) && GuestRegisterPairReason(Pm4::IT_SET_SH_REG_INDIRECT,Pm4::SPI_SHADER_PGM_LO_HS,1) && !GuestRegisterPairReason(Pm4::IT_SET_UCONFIG_REG_INDIRECT,Pm4::IA_MULTI_VGT_PARAM,1),"store-or-ignore register setters admitted; scratch size, nonzero dispatch start and HS program address stay refused");
 Check(!GuestRegisterPairReason(Pm4::IT_SET_CONTEXT_REG_INDIRECT,Pm4::PA_SC_AA_MASK_X0Y0_X1Y0,UINT32_MAX) && !GuestRegisterPairReason(Pm4::IT_SET_CONTEXT_REG_INDIRECT,Pm4::PA_SC_AA_MASK_X0Y1_X1Y1,UINT32_MAX) && GuestRegisterPairReason(Pm4::IT_SET_CONTEXT_REG_INDIRECT,Pm4::PA_SC_AA_MASK_X0Y0_X1Y0,0) && GuestRegisterPairReason(Pm4::IT_SET_CONTEXT_REG_INDIRECT,Pm4::PA_SC_AA_MASK_X0Y1_X1Y1,0xfffffffeu) && !GuestRegisterPairReason(Pm4::IT_SET_CONTEXT_REG_INDIRECT,Pm4::PS_SHADER_SAMPLE_EXCLUSION_MASK,0) && GuestRegisterPairReason(Pm4::IT_SET_CONTEXT_REG_INDIRECT,Pm4::PS_SHADER_SAMPLE_EXCLUSION_MASK,1),"ignored sample masks admit only their neutral values");
 {
  // Direct CX/UC packets (agc.cpp forms) reuse the indirect admission and setters, never the direct parsers.
  const auto direct=[](std::initializer_list<uint32_t> words,std::vector<GuestRegisterWrite>& out,size_t& refusal) { return PrepareGuestDirectRegisters(std::vector<uint32_t>(words),out,refusal); };
  std::vector<GuestRegisterWrite> out; size_t refusal=0;
  Check(!direct({0xc0016900u,0x10000000u|Pm4::PA_SU_SC_MODE_CNTL,0x24},out,refusal) && out.size()==1 && out[0].offset==Pm4::PA_SU_SC_MODE_CNTL && out[0].value==0x24 && out[0].setter==g_hw_ctx_indirect_func[Pm4::PA_SU_SC_MODE_CNTL],"direct context write with selector bits goes to the indirect setter, not the parser");
  Check(!direct({0xc0026900u,Pm4::CB_BLEND_RED,0x3f800000u,0x3f000000u},out,refusal) && out.size()==2 && out[1].offset==Pm4::CB_BLEND_RED+1 && out[1].value==0x3f000000u && refusal==2,"parser-free direct context run becomes consecutive pairs, as the handler fallback");
  Check(direct({0xc0026900u,Pm4::PA_SC_SCREEN_SCISSOR_TL,0x00010002u,0x00300040u},out,refusal) && direct({0xc0026900u,Pm4::DB_COUNT_CONTROL,0,0x01000000u},out,refusal) && direct({0xc0027900u,Pm4::VGT_PRIMITIVE_TYPE,4,0},out,refusal) && !direct({0xc0016900u,Pm4::DB_COUNT_CONTROL,0},out,refusal) && out.size()==1,"runs starting at a register with a direct parser stay refused; a single value keeps the indirect setter");
  out.assign(1,{}); Check(!direct({0xc0017900u,Pm4::UC_NOP,0},out,refusal) && out.empty() && !direct({0xc0037900u,Pm4::UC_NOP,1,2,3},out,refusal) && out.empty() && !direct({0xc0027a00u,0x20000000u|Pm4::UC_NOP,1,2},out,refusal) && out.empty(),"UC_NOP packets of any length, also after _INDEX normalization, are skipped without writes");
  Check(!direct({0xc0017900u,Pm4::VGT_PRIMITIVE_TYPE,4},out,refusal) && out.size()==1 && out[0].setter==g_hw_uc_indirect_func[Pm4::VGT_PRIMITIVE_TYPE] ,"direct UC write admitted");
  Check(direct({0xc0017a00u,0x20000000u|Pm4::VGT_INDEX_TYPE,3},out,refusal) && direct({0xc0016900u,Pm4::SPI_TMPRING_SIZE,1},out,refusal) && refusal==0 && direct({0xc0027904u,0x342,0xc8020005u,0},out,refusal) && direct({0xc0017600u,Pm4::COMPUTE_PGM_RSRC3,0},out,refusal) && direct({0xc0016901u,Pm4::PA_SU_SC_MODE_CNTL,0},out,refusal) && direct({0xc0016900u,Pm4::CX_NUM,0},out,refusal),"index type 3, scratch size, labels, SH, predicated and out-of-range offsets stay refused");
 }
 // GE_STEREO extends this CPU register group; callback wiring and draw guard placement need static review.
 {
 HW::UserConfig stereo; Check(stereo.GetGeStereoControl()==0 && !stereo.HasUnsupportedStereoDrawState(),"GE_STEREO defaults to consumable zero");
 const auto setter=g_hw_uc_indirect_func[Pm4::GE_STEREO_CNTL]; Check(setter!=nullptr,"GE_STEREO has a real setter");
 const std::array<uint32_t,10> values{Pm4::GE_STEREO_CNTL,0,Pm4::GE_STEREO_CNTL,7,Pm4::GE_STEREO_CNTL,0x78,Pm4::GE_STEREO_CNTL,0x7f,Pm4::GE_STEREO_CNTL,0};
 std::vector<GuestRegisterWrite> writes; size_t refusal=0; Check(!PrepareGuestRegisterPairs(Pm4::IT_SET_UCONFIG_REG_INDIRECT,values,writes,refusal) && writes.size()==5 && refusal==5,"GE_STEREO zero and both bases admitted in duplicate order");
 for (size_t i=0;i<writes.size();++i) { Check(writes[i].offset==Pm4::GE_STEREO_CNTL && writes[i].value==values[i*2+1] && writes[i].setter==setter,"GE_STEREO prepared order and callback preserved"); stereo.SetGeStereoControl(writes[i].value); Check(stereo.GetGeStereoControl()==values[i*2+1] && stereo.HasUnsupportedStereoDrawState()==(values[i*2+1]!=0),"GE_STEREO raw bases stored and nonzero consumption closed"); }
 Check(!stereo.HasUnsupportedStereoDrawState(),"GE_STEREO last duplicate zero wins");
 stereo.SetGeStereoControl(0x7f); HW::UserConfig copied(stereo),assigned; assigned=stereo; stereo.Reset(); Check(stereo.GetGeStereoControl()==0 && !stereo.HasUnsupportedStereoDrawState() && copied.GetGeStereoControl()==0x7f && assigned.GetGeStereoControl()==0x7f && copied.HasUnsupportedStereoDrawState() && assigned.HasUnsupportedStereoDrawState(),"GE_STEREO copies retain bases and reset only clears the original");
 const auto saved=writes; const auto mutation_calls=VM::DirectPm4MutationCallsForTest();
 const auto unchanged=[&] { return writes.size()==saved.size() && std::equal(writes.begin(),writes.end(),saved.begin(),[](const auto& a,const auto& b) { return a.offset==b.offset && a.value==b.value && a.setter==b.setter; }) && stereo.GetGeStereoControl()==0 && assigned.GetGeStereoControl()==0x7f && g_hw_uc_indirect_func[Pm4::GE_STEREO_CNTL]==setter && VM::DirectPm4MutationCallsForTest()==mutation_calls; };
 for (uint32_t value:{Pm4::GE_STEREO_CNTL_EN_STEREO_MASK,0x80u,0x200u,0x80000000u}) { const std::array<uint32_t,4> invalid{Pm4::GE_STEREO_CNTL,7,Pm4::GE_STEREO_CNTL,value}; Check(PrepareGuestRegisterPairs(Pm4::IT_SET_UCONFIG_REG_INDIRECT,invalid,writes,refusal)!=nullptr && refusal==1 && unchanged(),"GE_STEREO late enable/reserved refusal preserves whole output and CPU state before callbacks"); }
 }
 Oracle("PM4_SH_CONTROL_INPUTS_PASS");
 {
  const std::array<uint32_t,6> gs_address{Pm4::SPI_SHADER_PGM_LO_GS,0x05007d1eu,Pm4::SPI_SHADER_PGM_HI_GS,5,0x0cau,0x03000002u};
  std::vector<GuestRegisterWrite> writes; size_t refusal=0;
  Check(!PrepareGuestRegisterPairs(Pm4::IT_SET_SH_REG_INDIRECT,gs_address,writes,refusal) &&
        writes.size()==3 && refusal==3 && writes[0].setter==g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_LO_GS] &&
        writes[1].setter==g_hw_sh_indirect_func[Pm4::SPI_SHADER_PGM_HI_GS] &&
        writes[2].offset==0x0cau && writes[2].value==0x03000002u && writes[2].setter==g_hw_sh_indirect_func[0x0ca],
        "GS address words and restored GS-front allocation metadata prepare their native callbacks in order");
 }
 Check(GuestComputeImageBackingForTest(),"image aliases preserve distinct views, read-only D16/R16, and disjoint sampled draw textures");
 // Admission specializes owned metadata before footprints, without touching guest addresses or a renderer.
 {
  ComputeCpuSnapshot cpu; cpu.plan.stage=ShaderType::Compute; cpu.plan.srt_plan_complete=cpu.plan.resource_tracking_complete=true;
  const std::array<uint32_t,8> words{0x05627f00u,0xc4700000u,0x00ffc0ffu,0x91b00facu,0u,0x00700000u,0u,0u};
  for (uint32_t index=0;index<2;++index) {
   IR::DescriptorSource source; source.dword_count=8; for (size_t word=0;word<words.size();++word) source.dwords[word]=IR::Value(words[word]); cpu.plan.descriptor_sources.push_back(source);
   IR::ImageResource image; image.source=index; image.dimension=ShaderRecompiler::Decoder::ImageDimension::Dim2D; image.resource_class=index ? IR::ImageResourceClass::Storage : IR::ImageResourceClass::Sampled; image.read=!index; image.written=index; cpu.plan.info.images.push_back(image);
  }
  IR::CompileSrtWalker(cpu.plan); IR::SrtRuntime runtime{};
  Check(IR::MaterializeResources(cpu.plan,runtime,cpu.resources,cpu.specialization) && cpu.resources.images.size()==2,"owned sampled and storage RGBA16Float descriptors materialize without guest reads");
  const auto before=cpu.plan.info; const auto specialized=cpu.SpecializedResourceInfo();
  Check(before.images[0].numeric_class==Prospero::TextureNumericClass::Unsupported && cpu.plan.info==before && specialized.images.size()==cpu.resources.images.size() && specialized.images[0].numeric_class==Prospero::TextureNumericClass::Float && specialized.images[1].numeric_class==Prospero::TextureNumericClass::Float && specialized.images[0].resource_class==IR::ImageResourceClass::Sampled && specialized.images[1].resource_class==IR::ImageResourceClass::Storage && specialized.images[1].written && !specialized.images[0].written,"admission derives numeric classes while retaining access intent and the original plan");
  IR::Program compiled; compiled.resource_tracking_complete=true; compiled.info=cpu.plan.info; IR::ApplyResourceSpecialization(compiled,cpu.specialization);
  Check(specialized==compiled.info,"admission metadata agrees with canonical shader specialization");
  for (auto& source:cpu.plan.descriptor_sources) source.dwords.fill(IR::Value(0u));
  IR::CompileSrtWalker(cpu.plan); runtime.null_descriptor_supported=false;
  Check(IR::MaterializeResources(cpu.plan,runtime,cpu.resources,cpu.specialization) && cpu.resources.images.size()==2,"owned null sampled and storage descriptors materialize without guest reads");
  const auto fallback=cpu.SpecializedResourceInfo();
  compiled.info=cpu.plan.info; IR::ApplyResourceSpecialization(compiled,cpu.specialization);
  Check(cpu.plan.info==before && fallback==compiled.info && fallback.images[0].null_fallback && fallback.images[1].null_fallback && fallback.images[0].resource_class==IR::ImageResourceClass::Sampled && fallback.images[1].resource_class==IR::ImageResourceClass::Storage && fallback.images[0].read && !fallback.images[0].written && !fallback.images[1].read && fallback.images[1].written,"missing host null descriptors propagate fallback consistently to admission and compiled metadata without changing access intent or the plan");
  const auto fallback_specialization=cpu.specialization; runtime.null_descriptor_supported=true;
  Check(IR::MaterializeResources(cpu.plan,runtime,cpu.resources,cpu.specialization) && cpu.specialization!=fallback_specialization,"native null descriptor support selects a distinct specialization");
  const auto native=cpu.SpecializedResourceInfo(); compiled.info=cpu.plan.info; IR::ApplyResourceSpecialization(compiled,cpu.specialization);
  Check(cpu.plan.info==before && native==compiled.info && !native.images[0].null_fallback && !native.images[1].null_fallback,"native null descriptors retain the native admission and compiled path");
 }
 // A bounded SRT uses the same main plan and memory callback on ARM64; denied reads preserve the last snapshot.
 {
  IR::Program program; program.stage=ShaderType::Compute; program.user_data_count=1; program.srt_plan_complete=program.resource_tracking_complete=true;
  auto& base=program.value_storage.emplace_back(IR::ValueOpcode::GetUserData); base.SetArg(0,IR::Value(static_cast<IR::ScalarReg>(0)));
  IR::DescriptorSource descriptor; descriptor.dword_count=4;
  descriptor.dwords[0]=IR::Value(&base);
  for(size_t i=1;i<4;++i) descriptor.dwords[i]=IR::Value(uint32_t(i+1));
  program.descriptor_sources.push_back(descriptor);
  IR::BufferResource resource{}; resource.source=0; program.info.buffers.push_back(resource);
  auto plan=IR::ExtractResourcePlan(program);
  for(const uint32_t word:{0x1000u,0x2000u}) {
   const std::array user_data{word};
   IR::ResourceSnapshot resources; IR::ResourceSpecialization specialization; IR::SrtRuntime runtime{.user_data=user_data};
   Check(IR::MaterializeResources(plan,runtime,resources,specialization) && resources.buffers.size()==1 && resources.buffers[0].dwords[0]==word,
         "the same portable compute plan materializes a fresh buffer address from each SGPR value");
  }
 }
 {
  const uint64_t at=view+0xc000; const std::array<uint32_t,2> data{0x11111111,0x22222222};
  Check(VM::TryWriteBacking(at,data.data(),sizeof(data)) && VM::KernelMprotect(reinterpret_cast<void*>(at),0x4000,1)==0 && VM::KernelMprotect(reinterpret_cast<void*>(alias+0xc000),0x4000,1)==0,"immutable SRT physical aliases");
  {
   IR::ResourcePlan plan; plan.srt_plan_complete=plan.resource_tracking_complete=true; plan.user_data_count=1;
   auto& user=plan.value_storage.emplace_back(IR::ValueOpcode::GetUserData); user.SetArg(0,IR::Value(static_cast<IR::ScalarReg>(0)));
   auto& offset=plan.value_storage.emplace_back(IR::ValueOpcode::IAdd32); offset.SetArg(0,IR::Value(&user)); offset.SetArg(1,IR::Value(4u));
   auto& handle=plan.value_storage.emplace_back(IR::ValueOpcode::GetAddressResource); handle.SetArg(0,IR::Value(uint32_t(at))); handle.SetArg(1,IR::Value(uint32_t(at>>32)));
   auto& load=plan.value_storage.emplace_back(IR::ValueOpcode::LoadAddressU32); load.SetArg(0,IR::Value(&handle)); load.SetArg(1,IR::Value(&offset)); load.SetFlags(IR::MemoryFlags{0u,0u});
   IR::MemoryInfo memory_info{}; memory_info.kind=IR::ResourceKind::ScalarAddress; plan.memory_info.push_back(memory_info); plan.srt_reads.push_back({IR::Value(&load),0}); IR::CompileSrtWalker(plan);
   VM::DirectCpuSrtReadSet reads; const std::array<uint32_t,1> users{0}; IR::SrtRuntime runtime{.user_data=users,.userdata=&reads,.read_specialization_memory=+[](void* owner,uint64_t address,std::span<uint32_t> words) { return static_cast<VM::DirectCpuSrtReadSet*>(owner)->Read(address,words); }};
   std::vector<uint32_t> flat{0xfeedface}; Check(IR::WalkSrt(plan,runtime,flat,nullptr) && flat==std::vector<uint32_t>{data[1]} && reads.Seal()==Status::Ready,"portable main SRT arithmetic and exact immutable guest load");
   const auto scratch=plan.srt_scratch; flat={0xfeedface}; runtime.read_specialization_memory=+[](void*,uint64_t,std::span<uint32_t>){return false;};
   Check(!IR::WalkSrt(plan,runtime,flat,nullptr) && flat==std::vector<uint32_t>{0xfeedface} && plan.srt_scratch==scratch,"failed SRT walk preserves complete prior outputs");
   // A biased draw's flattened SRT is the frozen copy of its own reads: served from the copy, refused once it is cleared.
   ClearFrozenGuestSrt();
   BeginFrozenGuestSrt(&plan,0,{});
   { VM::DirectCpuSrtReadSet frozen; std::array<uint32_t,1> word{}; Check(ReadFrozenGuestSrt(&frozen,at+4,word) && word[0]==data[1] && frozen.Seal()==Status::Ready,"draw SRT word frozen through a sealed read set"); }
   runtime.userdata=&plan; runtime.read_specialization_memory=+[](void* owner,uint64_t address,std::span<uint32_t> words) { return ServeFrozenGuestSrt(owner,0,{},address,words); };
   IR::ResourceSnapshot snapshot; IR::ResourceSpecialization specialization;
   Check(IR::MaterializeResources(plan,runtime,snapshot,specialization) && snapshot.flattened_srt==std::vector<uint32_t>{data[1]} && snapshot.buffers.size()==plan.info.buffers.size() && snapshot.images.size()==plan.info.images.size(),"flattened SRT materializes from the frozen copy with the planned snapshot shape");
   auto strict=runtime;
   strict.require_reader_backing=true;
   strict.read_specialization_memory=+[](void*,uint64_t,std::span<uint32_t>){return false;};
   flat={0xfeedface};
   Check(!IR::WalkSrt(plan,strict,flat,nullptr) && flat==std::vector<uint32_t>{0xfeedface},"projected SRT cannot consume frozen backing when its own read fails");
   ClearFrozenGuestSrt(); IR::ResourceSnapshot cleared;
   Check(!IR::MaterializeResources(plan,runtime,cleared,specialization) && cleared.flattened_srt.empty(),"flattened SRT is not materialized once the frozen copy is cleared");
   Oracle("FLATTENED_SRT_FROZEN_COPY_PASS");
   // Biased compute preparation: a large but complete plan is admitted, an incomplete one is refused with its site.
   IR::ResourcePlan wide; wide.srt_plan_complete=wide.resource_tracking_complete=true; wide.memory_info.resize(300); wide.descriptor_sources.resize(300);
   Check(VM::IsGuestSrtNullPageWord(0x30) && VM::IsGuestSrtNullPageWord(0x3ffc) &&
         !VM::IsGuestSrtNullPageWord(0x3ffe) && !VM::IsGuestSrtNullPageWord(0x4000),
         "only aligned whole words in the reserved biased null page can supply immutable SRT zeroes");
   const bool wide_admitted=GuestComputePlanRefusal(wide)==nullptr;
   const auto projected=[&](const IR::ResourcePlan& candidate) { return GuestComputePlanRefusal(candidate,false,/*projected_consumer=*/true); };
   Check(!projected(wide) && !GuestComputePlanRefusal(plan) && !projected(plan),"consumer lookahead admits scalar reads that it can capture during the walk");
   plan.source_reads.emplace_back(at+4,sizeof(uint32_t));
   const char* backing_site=projected(plan);
   Check(backing_site && std::string_view(backing_site)=="compute.plan.projected_source_reads","consumer lookahead refuses translation-time reads outside its capture");
   plan.source_reads.clear();
   handle.SetArg(0,IR::Value(0x2cu)); handle.SetArg(1,IR::Value(0u));
   flat={0xfeedface};
   Check(!IR::WalkSrt(plan,strict,flat,nullptr) && flat==std::vector<uint32_t>{0xfeedface},"projected SRT needs an immutable zero proof to bypass the reader");
   strict.immutable_unmapped_word=&VM::IsGuestSrtNullPageWord;
   Check(IR::WalkSrt(plan,strict,flat,nullptr) && flat==std::vector<uint32_t>{0},"projected SRT materializes the reserved null page without a read lease");
   handle.SetArg(0,IR::Value(0x3ffcu));
   flat={0xfeedface};
   Check(!IR::WalkSrt(plan,strict,flat,nullptr) && flat==std::vector<uint32_t>{0xfeedface},"projected SRT still calls the reader outside the reserved null page");
   wide.srt_plan_complete=false; const char* srt_site=GuestComputePlanRefusal(wide);
   wide.srt_plan_complete=true; wide.resource_tracking_complete=false; const char* tracking_site=GuestComputePlanRefusal(wide);
   Check(wide_admitted && srt_site && std::string_view(srt_site)=="compute.plan.srt_incomplete" && tracking_site && std::string_view(tracking_site)=="compute.plan.tracking_incomplete","compute plan over 256 memory operations and descriptors admitted; incomplete plans refused with a site");
   // DMA reads through the device-address page table cannot be leased: each source keeps its own site, BVH first.
   wide.resource_tracking_complete=true; wide.info.uses_dma=true; const char* address_site=GuestComputePlanRefusal(wide);
   wide.memory_info[7].kind=IR::ResourceKind::IndirectBuffer; const char* indirect_site=GuestComputePlanRefusal(wide);
   const bool indirect_group_refused=GuestComputePlanRefusal(wide,true,true,true)!=nullptr;
   wide.info.bvh=true; const char* bvh_site=GuestComputePlanRefusal(wide);
   Check(indirect_group_refused && GuestComputePlanRefusal(wide,true,true) && GuestComputePlanRefusal(wide,false,true,true) &&
         !GuestComputePlanRefusal(wide,true,true,true),"group projection retains the BVH probe only when it is enabled");
   wide.info.uses_dma=wide.info.bvh=false; wide.memory_info[7].kind=IR::ResourceKind::None;
   Check(address_site && std::string_view(address_site)=="compute.plan.dma_address" && indirect_site && std::string_view(indirect_site)=="compute.plan.dma_indirect" && bvh_site && std::string_view(bvh_site)=="compute.plan.dma_bvh" && GuestComputePlanRefusal(wide)==nullptr,"DMA compute plans refused with their source site");
   // A traced BvhIntersect marks the plan itself, so the refusal names BVH and not a later source.
   { IR::Program program; program.stage=ShaderType::Compute; program.user_data_count=64; auto storage=std::make_unique<IR::Block>(); auto* block=storage.get(); program.block_storage.push_back(std::move(storage)); program.blocks.push_back(block);
     auto& node=block->AppendNewInst(IR::ValueOpcode::CompositeConstructU32x4,{IR::Value(1u),IR::Value(2u),IR::Value(3u),IR::Value(4u)});
     auto& ray=block->AppendNewInst(IR::ValueOpcode::MakeImageAddress,{IR::Value(0u),IR::Value(0u),IR::Value(0u),IR::Value(0u),IR::Value(0u),IR::Value(0u),IR::Value(0u),IR::Value(0u),IR::Value(0u),IR::Value(0u),IR::Value(0u),IR::Value(0u),IR::Value(0u)});
     auto& hit=block->AppendNewInst(IR::ValueOpcode::BvhIntersect,{IR::Value(&node),IR::Value(&ray),IR::Value(true)},1u);
     auto& word=block->AppendNewInst(IR::ValueOpcode::CompositeExtractU32x4,{IR::Value(&hit),IR::Value(0u)}); block->AppendNewInst(IR::ValueOpcode::ReferenceU32,{IR::Value(&word)});
     Libs::Graphics::ShaderComputeInputInfo compute{}; IR::TrackResources(program,{},{},{.compute=&compute}); const auto traced=IR::ExtractResourcePlan(program); const char* site=GuestComputePlanRefusal(traced);
     Check(traced.info.uses_dma && traced.info.bvh && site && std::string_view(site)=="compute.plan.dma_bvh","traced BvhIntersect plan refused as compute.plan.dma_bvh");
     // DMA probe: off in this build (GuestDmaProbe); on, the read-only DMA plan is admitted (incomplete plans stay refused).
     wide.info.uses_dma=true; wide.memory_info[7].kind=IR::ResourceKind::IndirectBuffer; const bool probe_admits=GuestComputePlanRefusal(traced,true)==nullptr && GuestComputePlanRefusal(wide,true)==nullptr;
     wide.srt_plan_complete=false; const char* probe_srt=GuestComputePlanRefusal(wide,true); wide.srt_plan_complete=true; wide.info.uses_dma=false; wide.memory_info[7].kind=IR::ResourceKind::None;
     const char* full=GuestDmaProbeFaultRefusal(1023); const char* overflow=GuestDmaProbeFaultRefusal(1024);
     Check(!GuestDmaProbe() && probe_admits && probe_srt && std::string_view(probe_srt)=="compute.plan.srt_incomplete" && std::string_view(GuestDmaKind(traced))=="bvh" && !full && overflow && std::string_view(overflow)=="fault_overflow","DMA probe off by default, admits read-only DMA plans when on, and names the fault overflow"); }
   Oracle("COMPUTE_PLAN_DOMAIN_PASS");
   // Biased resources: a read DCC color image is admitted with its metadata range, and binds without metadata only when every key is uncompressed.
   ImageInfo dcc; dcc.extent={1920,1080,1}; dcc.metadata.kind=ImageMetadataKind::Dcc; dcc.metadata.range={0x510000000,0x10000};
   const bool dcc_read=TextureCache::GuestDccReadRefusal(dcc,false)==nullptr, dcc_written=TextureCache::GuestDccReadRefusal(dcc,true)==nullptr && TextureCache::GuestImageShapeRefusal(dcc,true)==nullptr;
   dcc.resources.levels=2; const bool dcc_mips=TextureCache::GuestDccReadRefusal(dcc,false)!=nullptr && TextureCache::GuestImageShapeRefusal(dcc,true)!=nullptr; dcc.resources.levels=1;
   dcc.metadata.range.address+=0x100; const char* dcc_shifted=TextureCache::GuestDccReadRefusal(dcc,false); dcc.metadata.range.address-=0x100;
   Check(dcc_shifted && std::string_view(dcc_shifted)=="compute.resources.image_dcc_range","a DCC range off the native 4 KiB alignment stays refused");
   dcc.metadata.range.size=0; const char* dcc_empty=TextureCache::GuestDccReadRefusal(dcc,false);
   std::vector<uint8_t> keys(0x100,0xff); const bool uncompressed=TextureCache::GuestDccUncompressed(keys); keys[0x80]=0x00;
   Check(dcc_read && dcc_written && dcc_mips && dcc_empty && std::string_view(dcc_empty)=="compute.resources.image_dcc_range" && uncompressed && !TextureCache::GuestDccUncompressed(keys) && !TextureCache::GuestDccUncompressed({}),"read or written DCC admitted only with a valid range and one mip; bound without metadata only when every key is 0xff");
   Oracle("DCC_READ_UNCOMPRESSED_PASS");
   { std::vector<uint8_t> clear(0x100,0x20); const bool all=TextureCache::GuestDccRegisterClear(clear); clear[0x40]=0xff; Check(all && !TextureCache::GuestDccRegisterClear(clear) && !TextureCache::GuestDccRegisterClear({}),"register-clear keys recognized only when every key is 0x20"); Oracle("DCC_REGISTER_CLEAR_PASS"); }
   // A libc++ runtime_error reaches a catch of std::exception: no hidden copy of std::exception's typeinfo in the executable.
   bool caught=false; try { throw std::runtime_error("probe"); } catch(const std::exception& exception) { caught=std::string_view(exception.what())=="probe"; } catch(...) {}
   Check(caught,"std::runtime_error is caught as std::exception");
   Oracle("STD_EXCEPTION_CATCH_PASS");
   // A biased DCC target cleared to its CB register: the observed word bc003c00,00000000 decodes to (0,0,1,-1) in RGBA16F.
   { vk::ClearColorValue clear{}; Check(DecodePackedColorClear(vk::Format::eR16G16B16A16Sfloat,0xbc003c0000000000ull,clear) && clear.float32[0]==0.0f && clear.float32[1]==0.0f && clear.float32[2]==1.0f && clear.float32[3]==-1.0f,"CB clear register word of a DCC target decodes to its RGBA16F color"); }
   Oracle("DCC_TARGET_REGISTER_CLEAR_PASS");
   // A sampled DCC image with uniform constant keys 0x00 clears to zero; mixed keys, 0x20 (CB register) and 0xff are not constant clears of a texture.
   { TextureCache::ImageDesc texture; texture.info=dcc; texture.view_info.format=vk::Format::eR8G8B8A8Unorm; vk::ClearColorValue clear{}; clear.uint32[0]=1;
     std::vector<uint8_t> zero(0x100,0x00); const bool cleared=TextureCache::GuestDccConstantClear(texture,zero,clear) && clear.uint32[0]==0 && clear.uint32[3]==0; zero[0x40]=0xff;
     Check(cleared && !TextureCache::GuestDccConstantClear(texture,zero,clear) && !TextureCache::GuestDccConstantClear(texture,std::vector<uint8_t>(0x100,0x20),clear) && !TextureCache::GuestDccConstantClear(texture,std::vector<uint8_t>(0x100,0xff),clear) && !TextureCache::GuestDccConstantClear(texture,{},clear),"texture DCC keys uniformly 0x00 clear to zero; mixed, register and uncompressed keys do not"); }
   Oracle("DCC_TEXTURE_CONSTANT_CLEAR_PASS");
   // A read-only single-sample depth image without stencil joins a biased compute batch; a written, stenciled or multisampled one does not.
   { ImageInfo depth; depth.extent={1536,1536,1}; depth.pixel_format=vk::Format::eD32Sfloat; depth.samples=1; depth.resources={1,3};
     const bool read=depth.IsDepth() && !TextureCache::GuestImageShapeRefusal(depth,false), written=TextureCache::GuestImageShapeRefusal(depth,true)!=nullptr;
     depth.samples=2; const bool msaa=TextureCache::GuestImageShapeRefusal(depth,false)!=nullptr; depth.samples=1;
     depth.stencil={0x527430000+0xd80000,0x10000}; const bool stencil=depth.HasStencil() && TextureCache::GuestImageShapeRefusal(depth,false)!=nullptr;
     Check(read && written && msaa && stencil,"compute reads a plain depth image; depth writes, MSAA and stencil stay refused"); }
   Oracle("COMPUTE_DEPTH_READ_PASS");
  }
  Check(VM::KernelMprotect(reinterpret_cast<void*>(at),0x4000,0x23)==0 && VM::KernelMprotect(reinterpret_cast<void*>(alias+0xc000),0x4000,0x23)==0,"SRT leases released before protection restore");
 }
 NestedSrtContracts(view,alias);
 Check(VM::KernelMunmap(view,allocation)==0 && VM::KernelMunmap(alias,allocation)==0 && VM::KernelCheckedReleaseDirectMemory(physical,allocation)==0,"all direct leases and aliases released before memory shutdown");
}
// Future font and audio checks remain in this same fixture selector, with no new hook defines:
// Font: empty glyph => exact zero extent; small glyph => stride*height only; >128 glyph => full main extent (axes <=4096),
// repeat on one retained projection then close; compare capacity/aliases and canaries. The main font extent projection owns this path.
// Audio: stop/deadline while the real backend lock/queue is busy => stopped/timed_out with no invented submission;
// distinguish no-device from submitted bytes/hash. Run only with the real audio.cpp backend.
#include "guestFrozenModuleData.inc.h"
inline void LoaderMemoryQueryContracts(RuntimeLinker* linker,const std::filesystem::path& app0) {
 auto* old=linker->FindProgramByFileName(app0/"frozen-elf-r2"/"module.prx"); Check(old,"memory query reuses loaded synthetic ELF");
 const auto effects=linker->FrozenEffectsForTest(); const auto mutations=VM::DirectPm4MutationCallsForTest(); const auto before=VM::GetDebugStats();
 const auto data=VM::QueryLoaderMemory8(old->base_vaddr+0x4010),text=VM::QueryLoaderMemory8(old->base_vaddr+0x100);
 Check(data.status==(AgcDriver::AgcDriverRendererPresent() ? VM::LoaderMemoryStatus::GpuDomainUnproven : VM::LoaderMemoryStatus::PrivateCpuReadWrite) && data.mapping==VM::LoaderMemoryMapping::Code && data.address==old->base_vaddr+0x4010 && data.size==8 && data.protection==3 && data.private_backing,"ELF DATA has private CPU RW nonX mapping despite logical Code type");
 Check(text.status==VM::LoaderMemoryStatus::ProtectionRefused && text.mapping==VM::LoaderMemoryMapping::Code && (text.protection&4),"adjacent ELF executable text refused without reading bytes");
 const auto after=VM::GetDebugStats();
 Check(linker->FrozenEffectsForTest()==effects && VM::DirectPm4MutationCallsForTest()==mutations && before.direct_allocated==after.direct_allocated && before.direct_mapped==after.direct_mapped && before.flexible_used==after.flexible_used && before.pool_committed==after.pool_committed && before.cpu_page_entries==after.cpu_page_entries && before.gpu_page_entries==after.gpu_page_entries,"memory query leaves loader, mutation and mapping counters unchanged");
 Oracle("LOADER_MEMORY_QUERY_PASS");
}
inline void ResolvePreviewContracts(RuntimeLinker* linker,const std::filesystem::path& app0) {
 auto* old=linker->FindProgramByFileName(app0/"frozen-elf-r2"/"module.prx"); Check(old && old->dynamic_info,"resolve preview reuses existing frozen program");
 auto image=FrozenModuleFixtureImage();
 // The old image lacks Alpha/Mod in its export filters; only the candidate admits that exact tuple.
 const Elf64_Dyn module{DT_OS_MODULE_INFO,{0x000001020000006aull}},library{DT_OS_EXPORT_LIB,{0x000000030000004eull}};
 std::memcpy(image.data()+0x8200+14*sizeof(Elf64_Dyn),&module,sizeof(module)); std::memcpy(image.data()+0x8200+17*sizeof(Elf64_Dyn),&library,sizeof(library));
 const auto path=app0/"frozen-elf-r2"/"resolve-candidate.prx"; auto* file=std::fopen(path.string().c_str(),"wbx"); Check(file,"resolve preview new synthetic candidate");
 const auto written=std::fwrite(image.data(),1,image.size(),file); const auto closed=std::fclose(file); Check(written==image.size() && closed==0,"resolve preview candidate complete write");
 const char* error=nullptr; const auto candidate=linker->PrepareModule(path,&error); Check(candidate && !error,"resolve preview owns prepared exports without loading");
 const auto effects=linker->FrozenEffectsForTest(); const auto mutations=VM::DirectPm4MutationCallsForTest();
 SymbolRecord legacy{}; bool bind_self=true; linker->Resolve("frozen-f#A#A",SymbolType::Func,old,&legacy,&bind_self);
 ResolvePreview preview{}; Check(linker->PreviewResolve("frozen-f#A#A",SymbolType::Func,old->unique_id,*candidate,preview),"resolve preview valid old ID");
 Check(legacy.vaddr==old->base_vaddr+0x100 && !bind_self && preview.current.provider==ResolveProvider::Program && preview.current.program_id==old->unique_id && preview.current.address==legacy.vaddr && preview.current.name==legacy.versioned_name && !preview.current.host && !preview.current.bind_self,"shared resolver preserves old fallback and its legacy bind_self");
 Check(preview.with_candidate.provider==ResolveProvider::Candidate && preview.with_candidate.program_id==-1 && preview.with_candidate.candidate_relative==0x120 && preview.with_candidate.address==0 && !preview.with_candidate.host && !preview.with_candidate.bind_self && preview.with_candidate.name=="frozen-f[libAlpha_v3][libMod_v1.2][Func]","candidate exact precedes old fallback with owned relative result, no selected base");
 SymbolRecord after{}; bool after_self=true; linker->Resolve("frozen-f#A#A",SymbolType::Func,old,&after,&after_self);
 Check(after.name==legacy.name && after.vaddr==legacy.vaddr && after.host==legacy.host && after_self==bind_self && linker->FrozenEffectsForTest()==effects && VM::DirectPm4MutationCallsForTest()==mutations,"preview leaves legacy resolution and every recorded loader/GPU effect unchanged");
 Oracle("LOADER_RESOLVE_PREVIEW_PASS");
}
#if defined(KYTY_FEX_GUEST)
// Fiber entries must live in a loader Code range: reuse the synthetic eboot as a shared module.
inline uint64_t FiberEntryModule(RuntimeLinker* linker,const std::filesystem::path& app0,const Code& execution) {
 std::ifstream input(app0/"eboot.bin",std::ios::binary);
 std::vector<uint8_t> image((std::istreambuf_iterator<char>(input)),std::istreambuf_iterator<char>());
 Check(image.size()>4096 && image.size()<0x4000,"bounded existing synthetic ELF");
 Elf64_Ehdr header {}; std::memcpy(&header,image.data(),sizeof(header));
 Check(std::memcmp(header.e_ident,"\177ELF\2\1\1",7)==0 && header.e_phnum==4 && header.e_phoff==64 && header.e_phentsize==56,"synthetic ELF64 header");
 Elf64_Phdr first {}; std::memcpy(&first,image.data()+64,sizeof(first));
 Check(first.p_type==PT_LOAD && first.p_offset==4096 && first.p_vaddr==0 && first.p_memsz==0x4000,"known synthetic load segment");
 Check(execution.bytes.size()<=0x1000,"fiber entries fit the ELF code page");
 image.resize(0x5000,0);
 // The loader reads the dynamic tables only from a readable load segment.
 header.e_type=ET_DYNAMIC; first.p_flags=PF_R|PF_X; first.p_filesz=0x4000;
 std::memcpy(image.data(),&header,sizeof(header)); std::memcpy(image.data()+64,&first,sizeof(first)); std::memcpy(image.data()+0x4000,execution.bytes.data(),execution.bytes.size());
 const auto file=std::filesystem::absolute("fixture-fiber-entry.elf"); std::ofstream output(file,std::ios::binary); output.write(reinterpret_cast<const char*>(image.data()),image.size()); output.close(); Check(bool(output),"synthetic ELF written before RuntimeLinker");
 auto* program=linker->LoadProgram(file); Check(program!=nullptr && program->elf->IsShared(),"RuntimeLinker loads the fiber entry module");
 // The production setter refuses non-Code ranges.
 VM::SetProgramMemoryProtection(program->base_vaddr,0x4000,Common::VirtualMemory::Mode::Execute);
 return program->base_vaddr+0x3000;
}
// Thread Run(A) -> A Switch(B) -> B ReturnToThread -> thread Run(A) resumes A inside Switch.
inline void FiberSwitchContracts(RuntimeLinker* linker,const std::filesystem::path& app0) {
 const auto flexible=[](uint64_t size) { void* p=nullptr; Check(VM::KernelMapFlexibleMemory(&p,size,3,0)==0 && p,"flexible fiber memory"); std::memset(Common::GuestMemory::Pointer<void>(reinterpret_cast<uint64_t>(p),size),0,size); return reinterpret_cast<uint64_t>(p); };
 const auto word=[](uint64_t address) -> uint64_t& { return *Common::GuestMemory::Pointer<uint64_t>(address,8); };
 const auto thread_stack=VM::AllocateGuestStackMemory(0,0x40000,Common::VirtualMemory::Mode::ReadWrite,"fixture-fiber-thread-stack"); Check(thread_stack!=0,"fiber thread stack");
 PthreadSetGuestStack(thread_stack,0x40000); stack=thread_stack+0x40000;
 const auto data=flexible(0x4000),stack_a=flexible(0x4000),stack_b=flexible(0x4000);
 const uint64_t fiber_a=data+8,fiber_b=data+0x108,name=data+0x300,cells=data+0x400,out=data+0x500;
 std::strcpy(Common::GuestMemory::Pointer<char>(name,16),"fixture-fiber");
 const uint64_t init_a=0x0a0a0a0a01010101ull,init_b=0x0b0b0b0b02020202ull,a=0x1111222233334444ull,b=0x5555666677778888ull,v=0x9999aaaabbbbccccull,x=0x1234567890abcdefull,w=0x0fedcba987654321ull;
 Check(Symbol(linker,"Fiber::FiberSwitch").name.starts_with("PFT2S-tJ7Uk") && Symbol(linker,"Fiber::FiberRun").name.starts_with("a0LLrZWac0M"),"v1 Switch and Run bindings");
 const auto init=Thunk(linker,"Fiber::FiberInitialize"),run=Thunk(linker,"Fiber::FiberRun"),sw=Thunk(linker,"Fiber::FiberSwitch"),rtt=Thunk(linker,"Fiber::FiberReturnToThread"),finalize=Thunk(linker,"Fiber::FiberFinalize");
 const auto query_memory=Thunk(linker,"LibAudioPropagation::AudioPropagationSystemQueryMemory");
 const auto create_system=Thunk(linker,"LibAudioPropagation::AudioPropagationSystemCreate");
 const auto create_room=Thunk(linker,"LibAudioPropagation::AudioPropagationRoomCreate");
 const auto register_material=Thunk(linker,"LibAudioPropagation::AudioPropagationSystemRegisterMaterial");
 const auto set_attributes=Thunk(linker,"LibAudioPropagation::AudioPropagationSystemSetAttributes");
 const auto get_rays=Thunk(linker,"LibAudioPropagation::AudioPropagationSystemGetRays");
 Check(Returned(get_rays,{UINT64_MAX,UINT64_MAX,0})==0,"propagation rays permit a null count and ignore the ray buffer");
 Check(Returned(set_attributes,{UINT64_MAX,UINT64_MAX,UINT32_MAX})==0,"propagation attributes preserve native success without reading guest memory");
 Oracle("PROPAGATION_SET_ATTRIBUTES_PASS");
 Check(Returned(register_material,{UINT64_MAX,UINT64_MAX,0})==0,"propagation material permits a null output and ignores material");
 const uint64_t memory_requirements=stack_a+0x100;
 const uint64_t system_handle=stack_a+0x150;
 const uint64_t room_handle=stack_a+0x158,material_handle=stack_a+0x168;
 word(material_handle-8)=word(material_handle+8)=0x123456789abcdef0ull;
 const auto ray_count=stack_a+0x184;
 word(ray_count-4)=word(ray_count+4)=0xa5a5a5a5a5a5a5a5ull;
 for(uint64_t offset=0;offset<48;offset+=8) word(memory_requirements+offset)=0xcafebabe98765432ull;
 const auto store=[](Code& c,unsigned reg,uint64_t destination) { c.Mov(2,destination); c.B({uint8_t(reg>=8 ? 0x4c : 0x48),0x89,uint8_t(0x02|((reg&7)<<3))}); };
 // FP control: thread rounds toward zero, A down, B up (MXCSR RC bits 13-14, FCW RC bits 10-11).
 const uint64_t fp=data+0x600,snap_a=data+0x700,snap_b=data+0x740,snap_t1=data+0x780,snap_t2=data+0x7c0;
 const double halves[2]={1.5,-1.5}; std::memcpy(Common::GuestMemory::Pointer<void>(fp,16),halves,16);
 const uint32_t controls[]={0x3f80,0x077f,0x5f80,0x0b7f,0x7f80,0x0f7f,0x1f80,0x037f};
 for(unsigned i=0;i<4;++i) { std::memcpy(Common::GuestMemory::Pointer<void>(fp+16+i*8,4),&controls[i*2],4); std::memcpy(Common::GuestMemory::Pointer<void>(fp+20+i*8,2),&controls[i*2+1],2); }
 const auto set_fp=[](Code& c,uint64_t control) { c.Mov(0,control); c.B({0x0f,0xae,0x10}); c.Mov(0,control+4); c.B({0xd9,0x28}); };
 // MXCSR, FCW, SSE cvtsd2si(1.5,-1.5), x87 fistp(1.5,-1.5): the SSE pair reads the host FPCR, not only the state copy.
 const auto snapshot=[&](Code& c,uint64_t d) {
  c.Mov(0,d); c.B({0x0f,0xae,0x18}); c.Mov(0,d+8); c.B({0xd9,0x38});
  for(unsigned i=0;i<2;++i) { c.Mov(0,fp+i*8); c.B({0xf2,0x48,0x0f,0x2d,0x08}); store(c,1,d+16+i*8); c.Mov(0,fp+i*8); c.B({0xdd,0x00}); c.Mov(0,d+32+i*8); c.B({0xdf,0x38}); }
 };
 Code entries;
 store(entries,7,cells); store(entries,6,cells+8); entries.B({0x48,0x83,0xec,0x18}); set_fp(entries,fp+16);
 entries.Mov(7,UINT64_MAX); entries.Mov(6,memory_requirements); entries.Mov(0,query_memory); entries.B({0xff,0xd0}); store(entries,0,cells+64);
 entries.Mov(7,UINT64_MAX); entries.Mov(6,UINT64_MAX); entries.Mov(2,system_handle); entries.Mov(0,create_system); entries.B({0xff,0xd0}); store(entries,0,cells+72);
 entries.Mov(0,system_handle); entries.B({0x48,0x8b,0x38}); entries.Mov(6,room_handle); entries.Mov(0,create_room); entries.B({0xff,0xd0}); store(entries,0,cells+80);
 entries.Mov(0,system_handle); entries.B({0x48,0x8b,0x38}); entries.Mov(6,UINT64_MAX); entries.Mov(2,material_handle); entries.Mov(0,register_material); entries.B({0xff,0xd0}); store(entries,0,cells+88);
 entries.Mov(0,system_handle); entries.B({0x48,0x8b,0x38}); entries.Mov(6,UINT64_MAX); entries.Mov(2,ray_count); entries.Mov(0,get_rays); entries.B({0xff,0xd0}); store(entries,0,cells+96);
 entries.Mov(7,fiber_b); entries.Mov(6,b); entries.B({0x48,0x8d,0x54,0x24,0x08}); entries.Mov(0,sw); entries.B({0xff,0xd0});
 store(entries,0,cells+16); entries.B({0x48,0x8b,0x44,0x24,0x08}); store(entries,0,cells+24); snapshot(entries,snap_a);
 entries.Mov(7,w); entries.B({0x31,0xf6}); entries.Mov(0,rtt); entries.B({0xff,0xd0}); store(entries,0,cells+32); entries.B({0x48,0x83,0xc4,0x18,0xc3});
 Check(entries.bytes.size()<=0x400,"fiber A entry size"); entries.bytes.resize(0x400,0xcc);
 store(entries,7,cells+40); store(entries,6,cells+48); entries.B({0x48,0x83,0xec,0x08}); snapshot(entries,snap_b); set_fp(entries,fp+24);
 entries.Mov(7,v); entries.B({0x31,0xf6}); entries.Mov(0,rtt); entries.B({0xff,0xd0}); store(entries,0,cells+56); entries.B({0x48,0x83,0xc4,0x08,0xc3});
#if defined(KYTY_FEX_GUEST)
 const bool probe_media=std::filesystem::is_regular_file(app0/"fixture-avplayer.mp4");
 const uint64_t probe_start_result=data+0x1238,media_fiber=data+0x1500;
 constexpr uint64_t MediaEntryOffset=0x800;
 if(probe_media) {
  const auto player_start=Thunk(linker,"AvPlayer::AvPlayerStart");
  Check(entries.bytes.size()<=MediaEntryOffset,"video fiber entry fits alongside the switch fixture");
  entries.bytes.resize(MediaEntryOffset,0xcc);
  entries.B({0x48,0x83,0xec,0x08,0x48,0x89,0xf7});
  entries.Mov(0,player_start); entries.B({0xff,0xd0}); store(entries,0,probe_start_result);
  entries.B({0x31,0xff,0x31,0xf6}); entries.Mov(0,rtt); entries.B({0xff,0xd0});
  entries.B({0x48,0x83,0xc4,0x08,0xc3});
 }
#endif
 const auto entry_a=FiberEntryModule(linker,app0,entries),entry_b=entry_a+0x400;
#if defined(KYTY_FEX_GUEST)
 namespace AV=Libs::Audio::AvPlayer;
 const auto player_init=Thunk(linker,"AvPlayer::AvPlayerInit"),player_post_init=Thunk(linker,"AvPlayer::AvPlayerPostInit"),player_close=Thunk(linker,"AvPlayer::AvPlayerClose");
 const auto player_set_sync=Thunk(linker,"AvPlayer::AvPlayerSetAvSyncMode"),player_set_loop=Thunk(linker,"AvPlayer::AvPlayerSetLooping");
 const auto player_active=Thunk(linker,"AvPlayer::AvPlayerIsActive");
 const uint64_t player_input=data+0xc08,player_config=data+0xd08,player_handle=data+0xe08,player_post_result=player_handle+8,language=data+0xe20;
 std::memcpy(Common::GuestMemory::Pointer<void>(language,4),"eng",4);
 AV::AvPlayerInitData player_data{
  .memory_replacement={reinterpret_cast<void*>(cells),reinterpret_cast<AV::AvPlayerAllocate>(entry_a),reinterpret_cast<AV::AvPlayerDeallocate>(entry_a),
    reinterpret_cast<AV::AvPlayerAllocateTexture>(entry_a),reinterpret_cast<AV::AvPlayerDeallocateTexture>(entry_a)},
  .file_replacement={reinterpret_cast<void*>(cells),reinterpret_cast<AV::AvPlayerOpenFile>(entry_a),reinterpret_cast<AV::AvPlayerCloseFile>(entry_a),
    reinterpret_cast<AV::AvPlayerReadOffsetFile>(entry_a),reinterpret_cast<AV::AvPlayerSizeFile>(entry_a)},
  .event_replacement={reinterpret_cast<void*>(cells),reinterpret_cast<AV::AvPlayerEventCallback>(entry_a)},
  .num_output_video_framebuffers=6,.default_language=reinterpret_cast<const char*>(language)
 };
 const AV::AvPlayerPostInitData config{.demux_video_buffer_size=4*1024*1024};
 std::memcpy(Common::GuestMemory::Pointer<void>(player_input,sizeof(player_data)),&player_data,sizeof(player_data));
 std::memcpy(Common::GuestMemory::Pointer<void>(player_config,sizeof(config)),&config,sizeof(config));
 word(player_input-8)=word(player_input+sizeof(player_data))=word(player_config-8)=word(player_config+sizeof(config))=UINT64_MAX;
 word(player_post_result)=UINT64_MAX;
 Check(Returned(player_init,{0})==0,"AvPlayerInit preserves native null input");
 const uint64_t probe_path=data+0x1000,probe_fd=data+0x1100,probe_stat=data+0x1120,probe_info=data+0x11a0;
 const uint64_t probe_count=data+0x1200,probe_enable=data+0x1208,probe_result=data+0x1210,probe_close=data+0x1218,probe_mutex=data+0x1220,probe_sync=data+0x1228,probe_loop=data+0x1230;
 const uint64_t probe_pause_gate=data+0x1290,probe_paused_poll=data+0x1298,probe_video_poll=data+0x12a0,probe_pause_rendezvous=data+0x12a8;
 const uint64_t media_condition=data+0xb08,pause_child_token=data+0x12b0,pause_child_result=data+0x12b8;
 const uint64_t probe_event=data+0x1240,probe_alloc=data+0x1248,probe_free=data+0x1250,probe_freed=data+0x1260,probe_frame=data+0x1400;
 constexpr uint64_t probe_texture_size=0x18000;
 int64_t probe_physical=0;
 void* probe_mapping=nullptr;
 uint64_t add_source=0,player_video=0,player_stop=0,player_pause=0,player_resume=0;
 if(probe_media) {
  add_source=Thunk(linker,"AvPlayer::AvPlayerAddSource");
  player_video=Thunk(linker,"AvPlayer::AvPlayerGetVideoDataEx");
  player_stop=Thunk(linker,"AvPlayer::AvPlayerStop");
  player_pause=Thunk(linker,"AvPlayer::AvPlayerPause");
  player_resume=Thunk(linker,"AvPlayer::AvPlayerResume");
  Check(VM::KernelAllocateDirectMemory(0,0x200000000,probe_texture_size,0x4000,11,&probe_physical)==0 &&
        VM::KernelMapDirectMemory(&probe_mapping,probe_texture_size,0x33,0,probe_physical,0x4000)==0,
        "guest video textures use mapped Direct memory");
  std::memset(Common::GuestMemory::Pointer<void>(reinterpret_cast<uint64_t>(probe_mapping),probe_texture_size),0x5a,probe_texture_size);
  const auto kernel_open=Thunk(linker,"FileSystem::KernelOpen"),kernel_fstat=Thunk(linker,"FileSystem::KernelFstat");
  const auto kernel_pread=Thunk(linker,"FileSystem::KernelPread"),kernel_close=Thunk(linker,"FileSystem::KernelClose");
  const auto stream_count=Thunk(linker,"AvPlayer::AvPlayerStreamCount"),stream_info=Thunk(linker,"AvPlayer::AvPlayerGetStreamInfo"),enable=Thunk(linker,"AvPlayer::AvPlayerEnableStream");
  const auto mi=Thunk(linker,"LibKernel::PthreadMutexInit"),ml=Thunk(linker,"LibKernel::PthreadMutexLock"),mu=Thunk(linker,"LibKernel::PthreadMutexUnlock");
  Check(Returned(mi,{probe_mutex,0,0})==0 && Returned(mi,{probe_pause_gate,0,0})==0,"AvPlayer READY and PAUSE mutexes");
  word(probe_paused_poll)=UINT64_MAX;
  word(probe_pause_rendezvous)=1;
  const auto call_rax=[](Code& c,uint64_t thunk) { c.Mov(0,thunk); c.B({0xff,0xd0}); };
  const auto set_fd=[&](Code& c) { c.Mov(0,probe_fd); c.B({0x48,0x8b,0x38}); };
  const auto player_arg=[&](Code& c) { c.Mov(0,player_handle); c.B({0x48,0x8b,0x38}); };
  const auto prologue=[](Code& c) { c.B({0x48,0x83,0xec,0x08}); };
  const auto epilogue=[](Code& c) { c.B({0x48,0x83,0xc4,0x08,0xc3}); };
  Code open; prologue(open); open.B({0x48,0x89,0xf7,0x31,0xf6,0x31,0xd2}); call_rax(open,kernel_open); store(open,0,probe_fd);
  set_fd(open); open.Mov(6,probe_stat); call_rax(open,kernel_fstat); epilogue(open);
  Code read; prologue(read); read.B({0x48,0x87,0xca}); set_fd(read); call_rax(read,kernel_pread); epilogue(read);
  Code close; prologue(close); set_fd(close); call_rax(close,kernel_close); epilogue(close);
  Code file_size; file_size.Mov(0,probe_stat+offsetof(Libs::LibKernel::FileSystem::FileStat,st_size)); file_size.B({0x48,0x8b,0x00,0xc3});
  Code allocate; allocate.Mov(2,probe_alloc); allocate.B({0x48,0x8b,0x02,0x48,0xff,0x02,0x48,0xc1,0xe0,0x0e});
  allocate.Mov(1,reinterpret_cast<uint64_t>(probe_mapping)); allocate.B({0x48,0x01,0xc8,0xc3});
  Code deallocate; deallocate.Mov(2,probe_free); deallocate.B({0x48,0x8b,0x02,0x48,0xff,0x02});
  deallocate.Mov(2,probe_freed); deallocate.B({0x48,0x89,0x34,0xc2,0xc3});
  player_data.memory_replacement.allocate_texture=reinterpret_cast<AV::AvPlayerAllocateTexture>(allocate.Load("fixture-av-allocate-texture"));
  player_data.memory_replacement.deallocate_texture=reinterpret_cast<AV::AvPlayerDeallocateTexture>(deallocate.Load("fixture-av-free-texture"));
  const auto broadcast=Thunk(linker,"LibKernel::PthreadCondBroadcast");
  Code pause; pause.Mov(0,probe_event); pause.B({0x48,0x89,0x30});
  pause.Mov(0,probe_pause_rendezvous); pause.B({0x48,0x83,0x38,0x00,0x75,0x01,0xc3});
  pause.Hle(broadcast,{media_condition});
  pause.Hle(ml,{probe_pause_gate}); pause.Hle(mu,{probe_pause_gate}); pause.B({0xc3});
  Check(pause.bytes.size()<128,"AvPlayer PAUSE branch displacement fits");
  Code ready; ready.B({0x83,0xfe,0x04,0x75,uint8_t(pause.bytes.size())});
  ready.bytes.insert(ready.bytes.end(),pause.bytes.begin(),pause.bytes.end());
  ready.B({0x83,0xfe,0x02,0x74,0x0e}); ready.Mov(0,probe_event); ready.B({0x48,0x89,0x30,0xc3});
  ready.Hle(ml,{probe_mutex}); prologue(ready);
  player_arg(ready); call_rax(ready,stream_count); store(ready,0,probe_count);
  player_arg(ready); ready.Mov(6,0); ready.Mov(2,probe_info); call_rax(ready,stream_info);
  player_arg(ready); ready.Mov(6,0); call_rax(ready,enable); store(ready,0,probe_enable);
  ready.Mov(7,probe_mutex); call_rax(ready,mu); epilogue(ready);
  player_data.file_replacement={
   nullptr,reinterpret_cast<AV::AvPlayerOpenFile>(open.Load("fixture-av-open")),reinterpret_cast<AV::AvPlayerCloseFile>(close.Load("fixture-av-close")),
   reinterpret_cast<AV::AvPlayerReadOffsetFile>(read.Load("fixture-av-read")),reinterpret_cast<AV::AvPlayerSizeFile>(file_size.Load("fixture-av-size"))
  };
  player_data.event_replacement={nullptr,reinterpret_cast<AV::AvPlayerEventCallback>(ready.Load("fixture-av-ready"))};
  std::memcpy(Common::GuestMemory::Pointer<void>(player_input,sizeof(player_data)),&player_data,sizeof(player_data));
  constexpr char path[]="/app0/fixture-avplayer.mp4";
  std::memcpy(Common::GuestMemory::Pointer<void>(probe_path,sizeof(path)),path,sizeof(path));
  word(probe_enable)=word(probe_result)=word(probe_close)=word(probe_sync)=word(probe_loop)=UINT64_MAX;
 }
#endif
 const auto emit_initialize=[&](Code& c,uint64_t fiber,uint64_t entry,uint64_t arg,uint64_t context) {
  c.B({0x48,0x83,0xec,0x08}); c.Mov(0,0x03500000); c.B({0x50}); c.Mov(0,0); c.B({0x50});
  const unsigned regs[]={7,6,2,1,8,9}; const uint64_t values[]={fiber,name,entry,arg,context,0x4000};
  for(unsigned i=0;i<6;++i) c.Mov(regs[i],values[i]); c.Mov(0,init); c.B({0xff,0xd0,0x48,0x83,0xc4,0x18});
 };
 {
  using Object=Libs::Fiber::GuestFiberObject;
  const uint64_t fiber=data+0x900,attr=data+0xa00,mutex=data+0xb00,condition=mutex+8,token=mutex+16,result=mutex+24;
  const uint64_t finalize_result=result+8,repeat_result=result+16,finalize_done=result+24;
  const auto ai=Thunk(linker,"LibKernel::PthreadAttrInit"),ad=Thunk(linker,"LibKernel::PthreadAttrDestroy"),create=Thunk(linker,"LibKernel::PthreadCreate"),join=Thunk(linker,"LibKernel::PthreadJoin");
  const auto mi=Thunk(linker,"LibKernel::PthreadMutexInit"),md=Thunk(linker,"LibKernel::PthreadMutexDestroy"),ml=Thunk(linker,"LibKernel::PthreadMutexLock"),mu=Thunk(linker,"LibKernel::PthreadMutexUnlock");
  const auto ci=Thunk(linker,"LibKernel::PthreadCondInit"),cd=Thunk(linker,"LibKernel::PthreadCondDestroy"),cb=Thunk(linker,"LibKernel::PthreadCondBroadcast"),wait=Thunk(linker,"LibKernel::PthreadCondWait");
  constexpr uint64_t canary=0xa5a5a5a5a5a5a5a5ull;
  word(fiber-8)=word(fiber+sizeof(Object))=word(stack_a+8)=canary;
  word(result)=word(finalize_result)=word(repeat_result)=UINT64_MAX;
  word(finalize_done)=0;
  Check(Returned(ai,{attr})==0 && Returned(mi,{mutex,0,0})==0 && Returned(ci,{condition,0,0})==0,"child fiber pthread resources");
#if defined(KYTY_FEX_GUEST)
  uint64_t media_stack=0,media_finish=0;
  if(probe_media) {
   media_stack=flexible(0x4000);
   word(probe_start_result)=UINT64_MAX;
   Code media_init;
   emit_initialize(media_init,media_fiber,entry_a+MediaEntryOffset,0,media_stack);
   media_init.B({0xc3});
   Check(Returned(media_init.Load("fixture-av-media-fiber"),{})==0,"initialize the playback fiber before creating the source child");
   Code media_finalize;
   media_finalize.Hle(finalize,{media_fiber}); media_finalize.B({0xc3});
   media_finish=media_finalize.Load("fixture-av-media-finalize");
  }
#endif
  Code child; emit_initialize(child,fiber,entry_a,init_a,stack_a); store(child,0,result);
#if defined(KYTY_FEX_GUEST)
  child.Hle(player_init,{player_input}); store(child,0,player_handle);
  child.B({0x48,0x89,0xc7}); child.Mov(6,player_config); child.Mov(0,player_post_init); child.B({0xff,0xd0}); store(child,0,player_post_result);
#endif
  child.Hle(ml,{mutex}); child.Hle(wait,{condition,mutex}); child.Hle(mu,{mutex});
  child.Hle(finalize,{fiber}); store(child,0,finalize_result);
  child.Hle(finalize,{fiber}); store(child,0,repeat_result);
  child.Hle(ml,{mutex}); child.Mov(0,1); store(child,0,finalize_done); child.Hle(mu,{mutex});
#if defined(KYTY_FEX_GUEST)
  if(probe_media) {
   child.B({0x48,0x83,0xec,0x08});
   child.Mov(0,player_handle); child.B({0x48,0x8b,0x38}); child.Mov(6,probe_path); child.Mov(0,add_source); child.B({0xff,0xd0}); store(child,0,probe_result);
   child.Mov(0,player_handle); child.B({0x48,0x8b,0x38}); child.Mov(6,0xa5a5a5a500000001ull); child.Mov(0,player_set_sync); child.B({0xff,0xd0}); store(child,0,probe_sync);
   child.Mov(0,player_handle); child.B({0x48,0x8b,0x38}); child.Mov(6,1); child.Mov(0,player_set_loop); child.B({0xff,0xd0}); store(child,0,probe_loop);
   child.B({0x48,0x83,0xc4,0x08});
   child.Hle(ml,{probe_pause_gate});
   child.Hle(ml,{mutex}); child.Hle(wait,{condition,mutex}); child.Hle(mu,{mutex});
   const auto poll_video=[&](uint64_t result) {
    child.B({0x48,0x83,0xec,0x08});
    child.Mov(0,player_handle); child.B({0x48,0x8b,0x38}); child.Mov(6,probe_frame);
    child.Mov(0,player_video); child.B({0xff,0xd0}); store(child,0,result);
    child.B({0x48,0x83,0xc4,0x08});
   };
   poll_video(probe_video_poll);
   child.Hle(ml,{mutex}); child.Hle(wait,{condition,mutex}); child.Hle(mu,{mutex});
   poll_video(probe_paused_poll);
   child.Hle(ml,{mutex}); child.Hle(mu,{probe_pause_gate}); child.Hle(wait,{condition,mutex}); child.Hle(mu,{mutex});
   child.B({0x48,0x83,0xec,0x08});
   child.Mov(0,player_handle); child.B({0x48,0x8b,0x38}); child.Mov(0,player_close); child.B({0xff,0xd0}); store(child,0,probe_close);
   child.B({0x48,0x83,0xc4,0x08});
  }
#endif
  child.B({0x31,0xc0,0xc3});
  std::array<CondWaitProbe,2> probes{};
  static std::atomic<bool> hold_video{false},video_held{false},hold_pause{false},pause_held{false},expire_video{false};
  struct HookScope { ~HookScope() { hold_video.store(false); hold_pause.store(false); expire_video.store(false); EpochHook(nullptr); condwait_probes={}; } } hooks;
  video_held.store(false);
  pause_held.store(false);
  condwait_probes=probes;
  EpochHook(+[](unsigned point,uint64_t a,uint64_t b) {
   if(point==23) {
    if(expire_video.exchange(false)) std::this_thread::sleep_for(std::chrono::seconds(2));
    return;
   }
   if(point!=21 && point!=22) { CondWaitEpochPoint(point,a,b); return; }
   auto& hold=point==21 ? hold_video : hold_pause;
   auto& held=point==21 ? video_held : pause_held;
   if(!hold.load(std::memory_order_acquire)) return;
   held.store(true,std::memory_order_release);
   const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(2);
   while(hold.load(std::memory_order_acquire)) {
    if(std::chrono::steady_clock::now()>=until) {
     std::fputs("FAIL AvPlayer overlap rendezvous timed out\n",stderr);
     std::_Exit(12);
    }
    std::this_thread::yield();
   }
  });
  const auto child_entry=child.Load("fixture-fiber-initialize-child");
#if defined(KYTY_FEX_GUEST)
  uint64_t pause_entry=0;
  if(probe_media) {
   Code pause_child;
   pause_child.B({0x48,0x83,0xec,0x08}); pause_child.Mov(0,player_pause); pause_child.B({0xff,0xd0});
   store(pause_child,0,pause_child_result);
   pause_child.B({0x48,0x83,0xc4,0x08,0x31,0xc0,0xc3});
   pause_entry=pause_child.Load("fixture-av-pause-child");
  }
  const auto player_pins=DeferredCountsFor().pins;
#endif
  Check(Returned(create,{token,attr,child_entry,0})==0,"create published fiber caller");
  const auto until=std::chrono::steady_clock::now()+std::chrono::seconds(2);
  while(!probes[0].condition.load(std::memory_order_acquire) || !probes[0].polled.load(std::memory_order_acquire)) {
   if(std::chrono::steady_clock::now()>=until) Check(false,"initialized child parked in CondWait");
   std::this_thread::yield();
  }
  const auto& object=*Common::GuestMemory::Pointer<const Object>(fiber,sizeof(Object));
  Check(word(result)==0 && object.magic_start==0xdef1649c && object.magic_end==0xb37592a0 && object.state==2 && object.entry==entry_a &&
        object.arg_on_initialize==init_a && object.addr_context==stack_a && object.size_context==0x4000 && object.context_start==stack_a &&
        object.context_end==stack_a+0x4000 && object.flags==0x100 && std::strcmp(object.name,"fixture-fiber")==0 &&
        word(stack_a)==0x7149f2ca7149f2caull && word(fiber-8)==canary && word(fiber+sizeof(Object))==canary && word(stack_a+8)==canary && word(cells)==0,
        "child Initialize publishes only its IDLE object and stack marker without executing the entry");
  Object finalized{};
  std::memcpy(&finalized,&object,sizeof(finalized));
  finalized.state=3;
#if defined(KYTY_FEX_GUEST)
  const auto handle=word(player_handle);
  Check(handle>0xa000000000000000ull && handle<=0xa0000000ffffffffull && word(player_post_result)==0 &&
        word(player_input-8)==UINT64_MAX && word(player_input+sizeof(player_data))==UINT64_MAX &&
        word(player_config-8)==UINT64_MAX && word(player_config+sizeof(config))==UINT64_MAX &&
        std::memcmp(Common::GuestMemory::Pointer<const void>(player_input,sizeof(player_data)),&player_data,sizeof(player_data))==0 &&
        std::memcmp(Common::GuestMemory::Pointer<const void>(player_config,sizeof(config)),&config,sizeof(config))==0 &&
        word(cells)==0,"child AvPlayer initialization and configuration preserve guest input and return a token");
  Check(Returned(player_active,{0})==0 && Returned(player_active,{handle})==1,"AvPlayer activity preserves native null and source-less results");
  Check(DeferredCountsFor().pins!=player_pins,"live player holds callback code");
  Check(uint32_t(Returned(player_set_sync,{0,1}))==0x806a0001u && uint32_t(Returned(player_set_sync,{handle,2}))==0x806a0004u,
        "AvPlayer synchronization preserves native null-handle and unsupported-mode errors");
  Check(uint32_t(Returned(player_set_loop,{0,1}))==0x806a0001u && uint32_t(Returned(player_set_loop,{handle,1}))==0x806a0001u,
        "AvPlayer looping preserves native errors for a null handle or missing source");
  if(!probe_media) Check(Returned(player_close,{handle})==0 && DeferredCountsFor().pins==player_pins,"principal closes player and releases callback code");
#endif
  const auto first_wait=probes[0].hle.load(std::memory_order_acquire);
  Check(Returned(ml,{mutex})==0 && Returned(cb,{condition})==0 && Returned(mu,{mutex})==0,"wake the published caller");
#if defined(KYTY_FEX_GUEST)
  if(probe_media) {
   const auto ready_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
   while(probes[0].hle.load(std::memory_order_acquire)==first_wait) {
    Check(std::chrono::steady_clock::now()<ready_deadline,"source owner parks after probing and READY");
    std::this_thread::yield();
   }
   Check(Returned(ml,{mutex})==0 && Returned(mu,{mutex})==0 && word(probe_result)==0,
         "the original child stays available to close the probed player");
   Check(Returned(run,{media_fiber,handle,out})==0 && word(probe_start_result)==0 &&
         word(probe_alloc)==6 && word(probe_event)==3,
         "the principal's active fiber starts native playback and receives PLAY");
   Check(Returned(media_finish,{})==0 && VM::KernelMunmap(media_stack,0x4000)==0,"release AvPlayer fixture fiber");
   Check(Returned(player_active,{handle})==1 && word(probe_event)==3,"a running decoder reports activity without emitting a new event");
   word(probe_frame-8)=word(probe_frame+AV::AvPlayerFrameInfoExBytes)=canary;
   auto* guest_frame=Common::GuestMemory::Pointer<uint8_t>(probe_frame,AV::AvPlayerFrameInfoExBytes);
   std::fill_n(guest_frame,AV::AvPlayerFrameInfoExBytes,0xa5);
   expire_video.store(true);
   const auto poll_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
   while(expire_video.load()) {
    Check(std::chrono::steady_clock::now()<poll_deadline,"decoder produces a frame for the publication deadline");
    Check(Returned(player_video,{handle,probe_frame})==0,"expired publication returns native false");
    std::this_thread::yield();
   }
   const auto* untouched=Common::GuestMemory::Pointer<const uint8_t>(reinterpret_cast<uint64_t>(probe_mapping),probe_texture_size);
   Check(std::all_of(guest_frame,guest_frame+AV::AvPlayerFrameInfoExBytes,[](uint8_t byte){return byte==0xa5;}) &&
         std::all_of(untouched,untouched+probe_texture_size,[](uint8_t byte){return byte==0x5a;}),
         "expired publication changes neither guest pixels nor frame metadata");
   const auto decode_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
   while(!Returned(player_video,{handle,probe_frame})) {
    Check(std::chrono::steady_clock::now()<decode_deadline,"native decoder produces a video frame");
    std::this_thread::yield();
   }
   Check(word(probe_frame+AV::AvPlayerFrameInfoExTimestampOffset)==0,
         "retry publishes the first decoded frame after the texture authority deadline");
   const auto texture=word(probe_frame),base=reinterpret_cast<uint64_t>(probe_mapping);
   Check(texture>=base && texture-base<probe_texture_size && (texture-base)%0x4000==0 &&
         uint32_t(word(probe_frame+24))==32 && uint32_t(word(probe_frame+24)>>32)==16 &&
         word(probe_frame-8)==canary && word(probe_frame+AV::AvPlayerFrameInfoExBytes)==canary &&
         word(texture)!=0x5a5a5a5a5a5a5a5aull && word(texture+0x1800)==0x5a5a5a5a5a5a5a5aull,
         "actual NV12 pixels and frame metadata are written within their guest allocations");
   word(probe_video_poll)=UINT64_MAX;
   const auto video_wait=probes[0].hle.load(std::memory_order_acquire);
   hold_video.store(true,std::memory_order_release);
   Check(Returned(ml,{mutex})==0 && Returned(cb,{condition})==0 && Returned(mu,{mutex})==0,
         "wake the child for a video read concurrent with the principal activity query");
   const auto activity_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
   while(!video_held.load(std::memory_order_acquire)) {
    Check(std::chrono::steady_clock::now()<activity_deadline,"video caller reached the rendezvous with its operation held");
    std::this_thread::yield();
   }
   NativeWatchForTest("AvPlayer::AvPlayerIsActive");
   Check(Returned(player_active,{handle})==1 && NativeEntriesForTest()==1 && word(probe_event)==3 && word(probe_video_poll)==UINT64_MAX,
         "principal activity reaches the native player while the child owns a video read");
   const auto* frame=Common::GuestMemory::Pointer<const uint8_t>(probe_frame,AV::AvPlayerFrameInfoExBytes);
   std::array<uint8_t,AV::AvPlayerFrameInfoExBytes> frame_before{};
   std::memcpy(frame_before.data(),frame,frame_before.size());
   word(probe_pause_rendezvous)=0;
   word(pause_child_result)=UINT64_MAX;
   hold_pause.store(true,std::memory_order_release);
   Check(Returned(create,{pause_child_token,attr,pause_entry,handle})==0,"create PAUSE caller while the video poll is held");
   while(!pause_held.load(std::memory_order_acquire)) {
    Check(std::chrono::steady_clock::now()<activity_deadline,"PAUSE holds its bit alongside the video poll");
    std::this_thread::yield();
   }
   NativeWatchForTest("AvPlayer::AvPlayerGetVideoDataEx");
   Check(Returned(player_video,{handle,probe_frame})==0 && NativeEntriesForTest()==0 &&
         std::memcmp(frame_before.data(),frame,frame_before.size())==0,
         "third video call defers before native entry while PAUSE and the original video call are held");
   NativeWatchForTest("AvPlayer::AvPlayerPause");
   hold_pause.store(false,std::memory_order_release);
   Check(Returned(join,{word(pause_child_token),0})==0 && word(pause_child_result)==0 && NativeEntriesForTest()==1 &&
         word(probe_event)==4 && word(probe_video_poll)==UINT64_MAX,"PAUSE reaches native before the original video poll is released");
   NativeWatchForTest("");
   hold_video.store(false,std::memory_order_release);
   while(probes[0].hle.load(std::memory_order_acquire)==video_wait) {
    Check(std::chrono::steady_clock::now()<activity_deadline,"video caller completes and parks for PAUSE");
    std::this_thread::yield();
   }
   Check(Returned(ml,{mutex})==0 && Returned(mu,{mutex})==0 && word(probe_video_poll)==0 &&
         std::memcmp(frame_before.data(),frame,frame_before.size())==0,
         "the held poll sees PAUSE at native entry and preserves the frame record");
   word(probe_pause_rendezvous)=1;
   Check(Returned(player_resume,{handle})==0 && word(probe_event)==3,"resume playback before the opposite PAUSE and poll ordering");
   Check(Returned(player_pause,{handle})==0 && word(probe_event)==4 && word(probe_paused_poll)==0 &&
         std::memcmp(frame_before.data(),frame,frame_before.size())==0,
         "a child polling during the PAUSE callback returns false and preserves the frame record");
   Check(Returned(player_video,{handle,probe_frame})==0 && std::memcmp(frame_before.data(),frame,frame_before.size())==0,
         "paused decoder leaves the last guest frame intact");
   Check(Returned(player_resume,{handle})==0 && word(probe_event)==3,"resume delivers PLAY");
   const auto resume_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
   while(!Returned(player_video,{handle,probe_frame})) {
    Check(std::chrono::steady_clock::now()<resume_deadline,"resumed decoder delivers a video frame");
    std::this_thread::yield();
   }
   Check(word(probe_frame+AV::AvPlayerFrameInfoExTimestampOffset)>0,
         "committed first frame advances to a later frame after resume");
   Oracle("AV_PLAYER_PAUSE_RESUME_PASS");
   Check(Returned(player_stop,{handle})==0 && word(probe_event)==1 && word(probe_free)==6,
         "Stop joins the decoder and releases the six guest textures");
   Check(Returned(player_active,{handle})==0 && word(probe_event)==1,"a stopped decoder reports no activity");
   std::array<uint64_t,6> released{};
   for(size_t i=0;i<released.size();++i) released[i]=word(probe_freed+i*8);
   std::ranges::sort(released);
   for(size_t i=0;i<released.size();++i) Check(released[i]==base+i*0x4000,"free receives the original guest texture address");
   Check(Returned(ml,{mutex})==0 && Returned(cb,{condition})==0 && Returned(mu,{mutex})==0,
         "wake the source owner after stopping playback");
   Oracle("AV_PLAYER_PLAYBACK_PASS");
  }
#endif
  const auto finalize_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
  for(;;) {
   Check(Returned(ml,{mutex})==0,"lock the fiber completion flag");
   const bool done=word(finalize_done)==1;
   Check(Returned(mu,{mutex})==0,"unlock the fiber completion flag");
   if(done) break;
   Check(std::chrono::steady_clock::now()<finalize_deadline,"child finished both Finalize calls before Join");
   std::this_thread::yield();
  }
  Check(Returned(join,{word(token),0})==0,"join the published caller");
  Check(word(finalize_result)==0 && uint32_t(word(repeat_result))==0x80590006u && std::memcmp(&object,&finalized,sizeof(Object))==0 &&
        word(fiber-8)==canary && word(fiber+sizeof(Object))==canary && word(stack_a)==0x7149f2ca7149f2caull && word(stack_a+8)==canary && word(cells)==0,
        "the original child Finalize changes only the state and a second Finalize returns STATE");
  Oracle("CHILD_FIBER_FINALIZE_PASS");
#if defined(KYTY_FEX_GUEST)
  if(probe_media) {
   const auto width_height=word(probe_info+8);
   Check(word(probe_result)==0 && word(probe_count)==1 && word(probe_info)==1 && uint32_t(width_height)==32 && uint32_t(width_height>>32)==16 &&
         word(probe_enable)==0 && word(probe_close)==0 && DeferredCountsFor().pins==player_pins,
         "real MP4 probing invokes guest file callbacks and READY, then closes on its original child");
   Check(Returned(md,{probe_mutex})==0 && Returned(md,{probe_pause_gate})==0,"release AvPlayer READY and PAUSE mutexes");
   Check(VM::KernelMunmap(reinterpret_cast<uint64_t>(probe_mapping),probe_texture_size)==0 &&
         VM::KernelCheckedReleaseDirectMemory(probe_physical,probe_texture_size)==0,"release fixture texture backing");
   Oracle("AV_PLAYER_SOURCE_PASS");
   Check(word(probe_sync)==0,"original child configures synchronization mode for the probed native source with a low 32-bit mode");
   Oracle("AV_PLAYER_SYNC_MODE_PASS");
   Check(word(probe_loop)==0,"AvPlayer sets looping on the probed native source");
   Oracle("AV_PLAYER_LOOPING_PASS");
  }
#endif
  Check(Returned(cd,{condition})==0 && Returned(md,{mutex})==0 && Returned(ad,{attr})==0,"release child fiber pthread resources");
  word(stack_a+8)=0;
  Oracle("CHILD_FIBER_INITIALIZE_PASS");
 }
 const auto initialize=[&](uint64_t fiber,uint64_t entry,uint64_t arg,uint64_t context) {
  Code c; emit_initialize(c,fiber,entry,arg,context); c.B({0xc3});
  Check(Returned(c.Load("fixture-fiber-initialize"),{})==0,"Initialize fiber");
 };
 initialize(fiber_a,entry_a,init_a,stack_a); initialize(fiber_b,entry_b,init_b,stack_b);
 Check(uint32_t(Returned(sw,{fiber_b,0,0}))==0x80590005u,"Switch outside a fiber returns PERMISSION");
 // Thread Run from guest code: set the thread control, Run, then observe what the thread got back.
 const auto thread_run=[&](uint64_t arg,uint64_t output,uint64_t snap) {
  Code c; c.B({0x48,0x83,0xec,0x08}); set_fp(c,fp+32); c.Mov(7,fiber_a); c.Mov(6,arg); c.Mov(2,output); c.Mov(0,run); c.B({0xff,0xd0});
  store(c,0,snap+48); snapshot(c,snap); c.B({0x31,0xc0,0x48,0x83,0xc4,0x08,0xc3}); // the guest keeps round-toward-zero on exit
  // Native FPCR distinct from every guest mode (round up, FZ off) must survive the guest run untouched.
  uint64_t native=0; __asm__ volatile("mrs %0, fpcr" : "=r"(native)); const uint64_t marked=(native&~(uint64_t(7)<<22))|(uint64_t(1)<<22);
  __asm__ volatile("msr fpcr, %0" :: "r"(marked)); const uint64_t returned=Returned(c.Load("fixture-fiber-thread-run"),{}); uint64_t after=0; __asm__ volatile("mrs %0, fpcr" : "=r"(after)); __asm__ volatile("msr fpcr, %0" :: "r"(native));
  Check(returned==0,"thread Run wrapper returns"); Check(after==marked,"host FPCR is unchanged by guest rounding, fiber transfers and HLE"); return uint32_t(word(snap+48));
 };
 const auto fp_is=[&](uint64_t snap,uint32_t mxcsr,uint16_t fcw,int64_t sse_pos,int64_t sse_neg) {
  return (uint32_t(word(snap))&0xffc0u)==mxcsr && uint16_t(word(snap+8))==fcw && int64_t(word(snap+16))==sse_pos && int64_t(word(snap+24))==sse_neg && int64_t(word(snap+32))==sse_pos && int64_t(word(snap+40))==sse_neg;
 };
 Check(thread_run(a,out,snap_t1)==0 && word(out)==v,"Run(A) returns OK with B's ReturnToThread value");
 Check(word(cells+64)==0 && word(memory_requirements)==0xcafebabe98765432ull && word(memory_requirements+8)==0xcafebabe98765432ull,"propagation memory query preserves the fiber-stack descriptor");
 for(uint64_t offset=16;offset<48;offset+=8) Check(word(memory_requirements+offset)==0,"propagation memory query clears each CPU/GPU field");
 Check(word(cells+72)==0 && word(system_handle)!=0,"propagation system creation writes its opaque handle");
 Check(word(cells+80)==0 && word(room_handle)!=0 && word(room_handle)!=word(system_handle),"propagation room creation writes a distinct opaque handle");
 Check(word(cells+88)==0 && word(material_handle)!=0 && word(material_handle)!=word(system_handle) && word(material_handle)!=word(room_handle) &&
       word(material_handle-8)==0x123456789abcdef0ull && word(material_handle+8)==0x123456789abcdef0ull,
       "propagation material ignores the unreadable input and writes exactly one distinct opaque handle");
 Oracle("PROPAGATION_REGISTER_MATERIAL_PASS");
 Check(word(cells+96)==0 && word(ray_count-4)==0x00000000a5a5a5a5ull && word(ray_count+4)==0xa5a5a5a5a5a5a5a5ull,
       "propagation rays ignore the unreadable ray buffer and clear only the naturally aligned count");
 Oracle("PROPAGATION_GET_RAYS_PASS");
 Check(word(cells)==init_a && word(cells+8)==a && word(cells+40)==init_b && word(cells+48)==b,"A and B entered with their initialize and run arguments");
 const auto state=[&](uint64_t fiber) { return *Common::GuestMemory::Pointer<uint32_t>(fiber+offsetof(Libs::Fiber::GuestFiberObject,state),4); };
 Check(state(fiber_a)==2 && state(fiber_b)==2 && *Common::GuestMemory::Pointer<uint8_t>(fiber_a+offsetof(Libs::Fiber::GuestFiberObject,context_valid),1)==1,"Switch leaves A suspended IDLE with a valid context");
 Check(fp_is(snap_b,0x3f80,0x077f,1,-2),"fresh B starts with its caller A's FP control (round down)");
 Check(fp_is(snap_t1,0x7f80,0x0f7f,1,-1),"ReturnToThread from B restores the thread FP control, not B's (round toward zero)");
 Check(thread_run(x,out+8,snap_t2)==0 && word(out+8)==w,"Run(A) resumes A inside Switch until its ReturnToThread");
 Check(fp_is(snap_a,0x3f80,0x077f,1,-2),"A resumed after Switch keeps its own FP control, not B's round up");
 Check(fp_is(snap_t2,0x7f80,0x0f7f,1,-1),"ReturnToThread from A restores the thread FP control");
 Check(word(cells+16)==0 && word(cells+24)==x,"A's Switch returns OK and receives the resuming Run argument on its own stack");
 // Finish refuses teardown while fiber records remain; both suspended fibers are IDLE.
 for(const auto fiber:{fiber_a,fiber_b}) { Code c; c.Hle(finalize,{fiber}); c.B({0xc3}); Check(Returned(c.Load("fixture-fiber-finalize"),{})==0 && state(fiber)==3,"Finalize suspended IDLE fiber"); }
 Oracle("FIBER_SWITCH_PASS");
#if defined(KYTY_FEX_GUEST)
 const auto before=DeferredCountsFor().pins;
 auto rejected=player_data;
 rejected.event_replacement.event_callback=reinterpret_cast<AV::AvPlayerEventCallback>(player_input);
 std::memcpy(Common::GuestMemory::Pointer<void>(player_input,sizeof(rejected)),&rejected,sizeof(rejected));
 NativeWatchForTest("AvPlayer::AvPlayerInit");
 const auto invalid=Invoke(player_init,{player_input});
 Check(!invalid.returned && invalid.reason=="AV_PLAYER_INIT_CALLBACK" && NativeEntriesForTest()==0 &&
       DeferredCountsFor().pins==before,"AvPlayer rejects non-code callback and releases earlier pins before native call");
 NativeWatchForTest("AvPlayer::AvPlayerPostInit");
 const auto stale=Invoke(player_post_init,{word(player_handle),0});
 Check(!stale.returned && stale.reason=="AV_PLAYER_HANDLE_UNKNOWN" && NativeEntriesForTest()==0,"AvPlayer rejects a closed token before native call");
 NativeWatchForTest("AvPlayer::AvPlayerIsActive");
 const auto stale_active=Invoke(player_active,{word(player_handle)});
 Check(!stale_active.returned && stale_active.reason=="AV_PLAYER_HANDLE_UNKNOWN" && NativeEntriesForTest()==0,"AvPlayer activity rejects a closed token before native call");
 NativeWatchForTest("");
 Oracle("AV_PLAYER_INITIALIZE_PASS");
#endif
}
#endif
// Guest mprotect of several pages through the multi-child admission: two real children parked in native CondWait.
inline void VmProtectContracts(RuntimeLinker* linker) {
 const auto ai=Thunk(linker,"LibKernel::PthreadAttrInit"),ad=Thunk(linker,"LibKernel::PthreadAttrDestroy"),create=Thunk(linker,"LibKernel::PthreadCreate"),join=Thunk(linker,"LibKernel::PthreadJoin");
 const auto mi=Thunk(linker,"LibKernel::PthreadMutexInit"),md=Thunk(linker,"LibKernel::PthreadMutexDestroy"),ml=Thunk(linker,"LibKernel::PthreadMutexLock"),mu=Thunk(linker,"LibKernel::PthreadMutexUnlock");
 const auto ci=Thunk(linker,"LibKernel::PthreadCondInit"),cd=Thunk(linker,"LibKernel::PthreadCondDestroy"),cb=Thunk(linker,"LibKernel::PthreadCondBroadcast"),wait=Thunk(linker,"LibKernel::PthreadCondWait"),protect=Thunk(linker,"Memory::KernelMprotect");
 const std::array<uint64_t,2> cells{memory+0x1800,memory+0x1900}; const auto attr=memory+0x1a00;
 std::array<uint64_t,2> entries{},tokens{}; std::array<CondWaitProbe,2> probes{};
 Check(Returned(ai,{attr})==0,"vm-protect attribute");
 // Keep the data outside the earlier fixture code ranges, which remain in the guest code inventory.
 int64_t physical=0; void* direct=reinterpret_cast<void*>(0x600000000ull);
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x8000,0x4000,12,&physical)==0 &&
       VM::KernelMapDirectMemory(&direct,0x8000,0xf3,0,physical,0x4000)==0 && direct,"vm-protect two Direct type12 pages with stored rights f3");
 const auto guard_base=reinterpret_cast<uint64_t>(direct);
 const auto rename=Thunk(linker,"Memory::KernelSetVirtualRangeName");
 const auto clear_name=Thunk(linker,"Memory::KernelClearVirtualRangeName");
 const char name[]="fixture-child-guard";
 const auto name_address=memory+0x1b00;
 std::memcpy(Common::GuestMemory::Pointer<void>(name_address,sizeof(name)),name,sizeof(name));
 int64_t wide_physical=0;
 void* wide_guard=reinterpret_cast<void*>(0x600020000ull);
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x8000,0x4000,12,&wide_physical)==0 &&
       VM::KernelMapNamedDirectMemory(&wide_guard,0x8000,3,0,wide_physical,0x4000,"fixture-wide-guard")==0 && wide_guard,
       "two pages share a Direct backing record");
 const auto wide_address=reinterpret_cast<uint64_t>(wide_guard);
 Check(Returned(protect,{wide_address,0x8000,0})==0,"protect both pages in the same Direct record");
 Check(Returned(rename,{wide_address,0x4000,name_address})==0,"rename one page in the virtual catalogue");
 const VM::FiberProtectedRange fixture_scratch{memory,0x20000,"fixture_scratch"};
 uint32_t clear_length=0;
 uint64_t clear_fingerprint=0;
 const auto* refused_clear=VM::SetVirtualRangeNameFex(wide_address,0x4000,0,nullptr,+[](uint64_t,uint64_t) { return false; },
     &fixture_scratch,1,&clear_length,&clear_fingerprint,true);
 VM::VirtualQueryInfo still_named{};
 if(!refused_clear || std::string_view(refused_clear)!="CATALOG_RANGE_NOT_EXACT")
  std::fprintf(stderr,"guard catalogue refusal: %s\n",refused_clear ? refused_clear : "none");
 Check(refused_clear && std::string_view(refused_clear)=="CATALOG_RANGE_NOT_EXACT","clear rejects the wider Direct catalogue entry");
 Check(VM::KernelVirtualQuery(wide_guard,0,&still_named,sizeof(still_named))==0 &&
       still_named.start==wide_address && still_named.end==wide_address+0x4000 && std::strcmp(still_named.name,name)==0,
       "refusal preserves the exact guard page's name");
 const VM::DirectGuardOwner test_owner{0x1234,1};
 const VM::FiberProtectedRange stack_after_guard{wide_address+0x4000,0x4000,"stack"};
 const auto* stack_refusal=VM::RestoreDirectGuard(wide_address,test_owner,std::span(&stack_after_guard,1));
 Check(stack_refusal && std::string_view(stack_refusal)=="CHILD_RANGE_REFUSED","stack guard exclusion precedes restoration");
 Check(VM::KernelMunmap(wide_address,0x8000)==0 && VM::KernelReleaseDirectMemory(wide_physical,0x8000)==0,"release the wider guard used for the refusal");
 const auto check_restore_refusal=[&](void* page) {
  const auto address=reinterpret_cast<uint64_t>(page);
  const auto no_code=+[](uint64_t,uint64_t) { return false; };
  int result=-1;
  Check(!VM::MprotectFex(address,0x4000,0,no_code,&result,&fixture_scratch,1,true,true,
                          +[](uint64_t,uint64_t) -> const char* { return nullptr; },nullptr,test_owner) && result==0 &&
        !VM::SetVirtualRangeNameFex(address,0x4000,0,nullptr,no_code,&fixture_scratch,1,&clear_length,&clear_fingerprint,true,test_owner),
        "guard the Direct page and clear its name");
  const auto* refusal=VM::RestoreDirectGuard(address,test_owner,std::span(&fixture_scratch,1));
  VM::VirtualQueryInfo unchanged{};
  Check(refusal && std::string_view(refusal)=="GUARD_RESTORE_PROVENANCE" &&
        VM::KernelVirtualQuery(page,0,&unchanged,sizeof(unchanged))==0 && unchanged.protection==0,
        "a guard without the original Direct allocation and rights remains inaccessible");
 };
 int64_t cpu_guard_physical=0;
 void* cpu_guard=reinterpret_cast<void*>(0x600030000ull);
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x4000,0x4000,12,&cpu_guard_physical)==0 &&
       VM::KernelMapDirectMemory(&cpu_guard,0x4000,3,0,cpu_guard_physical,0x4000)==0,"map a CPU-only Direct page for the restore refusal");
 const auto cpu_guard_address=reinterpret_cast<uint64_t>(cpu_guard);
 check_restore_refusal(cpu_guard);
 Check(VM::KernelMunmap(cpu_guard_address,0x4000)==0 && VM::KernelReleaseDirectMemory(cpu_guard_physical,0x4000)==0,"release the CPU-only guard");
 int64_t automatic_physical=0;
 void* automatic_guard=reinterpret_cast<void*>(0x600034000ull);
 Check(VM::AllocateDirectMemory(0,0x200000000,0x4000,0x4000,12,&automatic_physical,true)==0 &&
       VM::KernelMapDirectMemory(&automatic_guard,0x4000,0xf3,0,automatic_physical,0x4000)==0,"map an automatic backing with Direct view rights");
 check_restore_refusal(automatic_guard);
 Check(VM::KernelMunmap(reinterpret_cast<uint64_t>(automatic_guard),0x4000)==0,"unmap and reclaim the automatic guard");
 int64_t created_f2_physical=0;
 void* created_f2=reinterpret_cast<void*>(0x600030000ull);
 Check(VM::KernelAllocateDirectMemory(0,0x200000000,0x4000,0x4000,12,&created_f2_physical)==0 &&
       VM::KernelMapDirectMemory(&created_f2,0x4000,0xf2,0,created_f2_physical,0x4000)==0,"map a Direct type12 page created in 0xf2");
 check_restore_refusal(created_f2);
 Check(VM::KernelMunmap(reinterpret_cast<uint64_t>(created_f2),0x4000)==0 && VM::KernelReleaseDirectMemory(created_f2_physical,0x4000)==0,"release the page created in 0xf2");
 auto* guard_byte=Common::GuestMemory::Pointer<uint8_t>(guard_base+0x4000,1);
 *guard_byte=0xa5;
 for(size_t i=0;i<2;++i) {
  std::memset(Common::GuestMemory::Pointer<void>(cells[i],0x40),0,0x40);
  Check(Returned(mi,{cells[i],0,0})==0 && Returned(ci,{cells[i]+8,0,0})==0,"vm-protect mutex/condition");
  Code child;
  if(i==0) {
   *Common::GuestMemory::Pointer<uint64_t>(cells[i]+24,8)=UINT64_MAX;
   child.Hle(protect,{guard_base+0x4000,0x4000,0});
   child.Mov(1,cells[i]+24); child.B({0x48,0x89,0x01});
   *Common::GuestMemory::Pointer<uint64_t>(cells[i]+40,8)=UINT64_MAX;
   child.Hle(rename,{guard_base+0x4000,0x4000,name_address});
   child.Mov(1,cells[i]+40); child.B({0x48,0x89,0x01}); // Record both returns before parking in CondWait.
  }
  child.Hle(ml,{cells[i]}); child.Hle(wait,{cells[i]+8,cells[i]}); child.Hle(mu,{cells[i]});
  if(i==0) {
   *Common::GuestMemory::Pointer<uint64_t>(cells[i]+48,8)=UINT64_MAX;
   child.Hle(clear_name,{guard_base+0x4000,0x4000,UINT64_MAX});
   child.Mov(1,cells[i]+48); child.B({0x48,0x89,0x01});
   child.Hle(ml,{cells[i]}); child.Hle(wait,{cells[i]+8,cells[i]}); child.Hle(mu,{cells[i]});
   *Common::GuestMemory::Pointer<uint64_t>(cells[i]+56,8)=UINT64_MAX;
   child.Hle(protect,{guard_base+0x4000,0x4000,0xf2});
   child.Mov(1,cells[i]+56); child.B({0x48,0x89,0x01});
   child.Hle(ml,{cells[i]}); child.Hle(wait,{cells[i]+8,cells[i]}); child.Hle(mu,{cells[i]});
  }
  child.B({0x31,0xc0,0xc3}); entries[i]=child.Load("fixture-vm-protect-child");
 }
 struct HookScope { ~HookScope() { EpochHook(nullptr); condwait_probes={}; } } hooks;
 condwait_probes=probes; EpochHook(CondWaitEpochPoint);
 for(size_t i=0;i<2;++i) { Check(Returned(create,{cells[i]+32,attr,entries[i],0})==0,"vm-protect real child created"); tokens[i]=*Common::GuestMemory::Pointer<const uint64_t>(cells[i]+32,8); }
 const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
 while(!std::all_of(probes.begin(),probes.end(),[](const auto& p) { return p.condition.load(std::memory_order_acquire) && p.polled.load(std::memory_order_acquire); })) {
  if(std::chrono::steady_clock::now()>=deadline) Check(false,"vm-protect children parked in native CondWait deadline");
  std::this_thread::yield();
 }
 const auto multi=MultiChildStateForTest(); Check(multi.places==2 && multi.usable==2,"two usable members select the multi-child mprotect admission");
 const auto protection=[](uint64_t a) { void* first=nullptr; void* last=nullptr; int prot=0; return VM::KernelQueryMemoryProtection(reinterpret_cast<void*>(a),&first,&last,&prot)==0 ? prot : -1; };
 uint8_t probe=0; mach_vm_size_t read=0;
 const auto host=Common::GuestMemory::HostAddress(guard_base+0x4000,1);
 Check(*Common::GuestMemory::Pointer<const uint64_t>(cells[0]+24,8)==0 && protection(guard_base)==0xf3 && protection(guard_base+0x4000)==0 &&
       mach_vm_read_overwrite(mach_task_self(),host,1,reinterpret_cast<mach_vm_address_t>(&probe),&read)!=KERN_SUCCESS,
       "the real child installs a host and guest guard on exactly one owned Direct page");
 VM::VirtualQueryInfo named{},neighbor{};
 Check(*Common::GuestMemory::Pointer<const uint64_t>(cells[0]+40,8)==0 &&
       VM::KernelVirtualQuery(reinterpret_cast<void*>(guard_base+0x4000),0,&named,sizeof(named))==0 &&
       VM::KernelVirtualQuery(direct,0,&neighbor,sizeof(neighbor))==0 &&
       named.start==guard_base+0x4000 && named.end==guard_base+0x8000 && named.is_direct && named.memory_type==12 &&
       named.protection==0 && std::strcmp(named.name,name)==0 && std::strcmp(neighbor.name,name)!=0,
       "the real child names only the inaccessible guard page");
 Oracle("CHILD_GUARD_NAME_PASS");
 const auto child_wait=std::ranges::find_if(probes,[&](const auto& p) { return p.token.load()==tokens[0]; });
 Check(child_wait!=probes.end(),"the guard owner is parked");
 const auto prior_hle=child_wait->hle.load(std::memory_order_acquire);
 Check(Returned(ml,{cells[0]})==0 && Returned(cb,{cells[0]+8})==0 && Returned(mu,{cells[0]})==0,"wake the guard owner to clear its range name");
 const auto clear_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
 while(child_wait->hle.load(std::memory_order_acquire)==prior_hle) {
  Check(std::chrono::steady_clock::now()<clear_deadline,"the guard owner parks after clearing the name");
  std::this_thread::yield();
 }
 VM::VirtualQueryInfo cleared{},after_neighbor{};
 Check(Returned(ml,{cells[0]})==0 && Returned(mu,{cells[0]})==0 &&
       *Common::GuestMemory::Pointer<const uint64_t>(cells[0]+48,8)==0 &&
       VM::KernelVirtualQuery(reinterpret_cast<void*>(guard_base+0x4000),0,&cleared,sizeof(cleared))==0 &&
       VM::KernelVirtualQuery(direct,0,&after_neighbor,sizeof(after_neighbor))==0 &&
       cleared.start==named.start && cleared.end==named.end && cleared.is_direct && cleared.memory_type==named.memory_type &&
       cleared.protection==0 && cleared.name[0]=='\0' && std::strcmp(after_neighbor.name,neighbor.name)==0 &&
       mach_vm_read_overwrite(mach_task_self(),host,1,reinterpret_cast<mach_vm_address_t>(&probe),&read)!=KERN_SUCCESS,
       "the child clears only the guard's name with host access still denied");
 const auto cleared_hle=child_wait->hle.load(std::memory_order_acquire);
 Check(Returned(ml,{cells[0]})==0 && Returned(cb,{cells[0]+8})==0 && Returned(mu,{cells[0]})==0,"wake the same child to restore its guard rights");
 const auto restore_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
 while(child_wait->hle.load(std::memory_order_acquire)==cleared_hle) {
  Check(std::chrono::steady_clock::now()<restore_deadline,"the guard owner parks after restoring rights");
  std::this_thread::yield();
 }
 Check(Returned(ml,{cells[0]})==0 && Returned(mu,{cells[0]})==0 &&
       *Common::GuestMemory::Pointer<const uint64_t>(cells[0]+56,8)==0 && protection(guard_base+0x4000)==0xf2 &&
       protection(guard_base)==0xf3 && VM::MetadataConsistent(guard_base,0x8000) && *guard_byte==0xa5,
       "the original child restores its guard with exact CPU and GPU rights and the byte intact");
 {
  const auto no_code=+[](uint64_t,uint64_t) { return false; };
  int result=-1;
  Check(!VM::MprotectFex(guard_base+0x4000,0x4000,0,no_code,&result,&fixture_scratch,1,true,true,
                          +[](uint64_t,uint64_t) -> const char* { return nullptr; },nullptr,test_owner) && result==0 &&
        !VM::SetVirtualRangeNameFex(guard_base+0x4000,0x4000,0,nullptr,no_code,&fixture_scratch,1,&clear_length,&clear_fingerprint,true,test_owner) &&
        !VM::RestoreDirectGuard(guard_base+0x4000,test_owner,std::span(&fixture_scratch,1)) &&
        protection(guard_base+0x4000)==0xf2 && protection(guard_base)==0xf3 && VM::MetadataConsistent(guard_base,0x8000) && *guard_byte==0xa5,
        "a guard restored from 0xf3 is guarded and restored again on the same view, byte and neighbour intact");
 }
 Check(VM::KernelMunmap(guard_base,0x8000)==0 && VM::KernelReleaseDirectMemory(physical,0x8000)==0,"release the Direct guard fixture");
 Oracle("CHILD_GUARD_PASS");
 void* mapped=nullptr; Check(VM::KernelMapFlexibleMemory(&mapped,0xc000,3,0)==0 && mapped,"vm-protect three Flexible pages");
 const auto base=reinterpret_cast<uint64_t>(mapped); std::vector<uint8_t> pattern(0xc000); for(size_t i=0;i<pattern.size();++i) pattern[i]=uint8_t(i*7+1);
 std::memcpy(Common::GuestMemory::Pointer<void>(base,pattern.size()),pattern.data(),pattern.size());
 const auto rights=[&](uint64_t a) { const auto prot=protection(a); return prot<0 ? prot : prot&3; };
 const auto all=[&](int want) { for(uint64_t a=base;a<base+0xc000;a+=0x4000) if(rights(a)!=want) return false; return std::memcmp(Common::GuestMemory::Pointer<const void>(base,pattern.size()),pattern.data(),pattern.size())==0; };
 Check(Returned(protect,{base,0xc000,1})==0 && all(1),"multi-child mprotect: three pages RW to RO, data intact");
 Check(Returned(protect,{base,0xc000,3})==0 && all(3),"multi-child mprotect: three pages RO to RW, data intact");
 Check(uint32_t(Returned(protect,{base+0x1000,0x1000,1}))==0x80020016u && all(3),"4 KiB RO request inside an RW host page returns EINVAL with no effect");
 Check(uint32_t(Returned(protect,{base,0x5000,1}))==0x80020016u && all(3),"range ending inside a host page returns EINVAL with no effect");
 std::memset(Common::GuestMemory::Pointer<void>(base,pattern.size()),0,pattern.size());
 Check(MultiChildStateForTest().invalidations==multi.invalidations,"no JIT invalidation constructed for data pages");
 for(size_t i=0;i<2;++i) Check(Returned(cb,{cells[i]+8})==0,"vm-protect broadcast");
 for(size_t i=0;i<2;++i) Check(Returned(join,{tokens[i],0})==0,"vm-protect children joined");
 EpochHook(nullptr); condwait_probes={};
 for(const auto cell:cells) Check(Returned(cd,{cell+8})==0 && Returned(md,{cell})==0,"vm-protect condition/mutex destroyed");
 Check(Returned(ad,{attr})==0 && VM::KernelMunmap(base,0xc000)==0,"vm-protect attribute and pages released");
 Oracle("VM_PROTECT_MULTI_PASS");
}
inline void PadTriggerEffectContracts(RuntimeLinker* linker) {
 namespace Pad=Libs::Controller;
 const auto& symbol=Symbol(linker,"Controller::PadSetTriggerEffect");
 Check(DescribeHle(symbol.dbg_name,symbol.hle_signature,symbol.versioned_name).admitted &&
       !DescribeHle(symbol.dbg_name,symbol.hle_signature,"wrong-nid").admitted,"trigger effect admits the exact typed NID");
 const auto thunk=Thunk(linker,symbol.dbg_name);
 const auto base=VM::AllocateRuntimeMemory(0,0x8000,Common::VirtualMemory::Mode::ReadWrite,"fixture-pad-trigger-effect");
 Check(base && VM::ProtectGuestMemory(base+0x4000,0x4000,Common::VirtualMemory::Mode::NoAccess),"trigger effect fixture has a guarded second page");
 Pad::PadTriggerEffectParam param{};
 param.trigger_mask=2;
 param.command[1].mode=1;
 param.command[1].data[1]=1;
 const auto input=base+0x4000-sizeof(param);
 auto* guest=Common::GuestMemory::Pointer<void>(input,sizeof(param));
 std::memcpy(guest,&param,sizeof(param));
 Pad::Initialize();
 Check(Pad::PadInit()==0,"initialize isolated controller ports");
 const int handle=Pad::PadOpen(Config::GetPlayerUserId(0),0,0,nullptr);
 Check(handle>0,"open player zero's controller port");
 NativeWatchForTest(symbol.dbg_name.c_str());
 Check(Returned(thunk,{0,base+0x4000})==uint64_t(int64_t(Pad::PAD_ERROR_INVALID_HANDLE)) &&
       NativeEntriesForTest()==0,"invalid handle returns before inspecting unreadable input");
 Check(Returned(thunk,{uint64_t(handle),0})==uint64_t(int64_t(Pad::PAD_ERROR_INVALID_ARG)) &&
       NativeEntriesForTest()==1,"valid handle passes NULL to native");
 Check(Returned(thunk,{uint64_t(handle),input})==0 && NativeEntriesForTest()==2 &&
       std::memcmp(guest,&param,sizeof(param))==0,"exact 120-byte input ending at the guard succeeds without writing back");
 Pad::PadTriggerEffectStateInformation state{};
 Check(Pad::PadGetTriggerEffectState(handle,&state)==0 && state.state[0]==0 && state.state[1]==2,"only the right trigger has active feedback");
 param.command[1].mode=UINT32_MAX;
 std::memcpy(guest,&param,sizeof(param));
 Check(Returned(thunk,{uint64_t(handle),input})==uint64_t(int64_t(Pad::PAD_ERROR_INVALID_ARG)) &&
       NativeEntriesForTest()==3 && Pad::PadGetTriggerEffectState(handle,&state)==0 &&
       state.state[0]==0 && state.state[1]==2,"invalid right command preserves the published feedback");
 param.trigger_mask=4;
 std::memcpy(guest,&param,sizeof(param));
 Check(Returned(thunk,{uint64_t(handle),input})==uint64_t(int64_t(Pad::PAD_ERROR_INVALID_ARG)) &&
       NativeEntriesForTest()==4 && std::memcmp(guest,&param,sizeof(param))==0,"native rejects invalid mask without writing back");
 const auto refused=Invoke(thunk,{uint64_t(handle),input+1});
 Check(!refused.returned && refused.reason=="PAD_TRIGGER_EFFECT_INPUT" && NativeEntriesForTest()==4,"input extending into the guard is refused before native entry");
 Check(Pad::PadClose(handle)==0 && VM::FreeGuestMemory(base,0x8000),"release the isolated port and fixture mapping");
 Pad::Shutdown();
 Oracle("PAD_TRIGGER_EFFECT_PASS");
}
inline void SaveMemorySyncContracts(RuntimeLinker* linker) {
 using namespace Libs::SaveData;
 const auto& symbol=Symbol(linker,"::Libs::SaveData::SaveDataSyncSaveDataMemory");
 Check(DescribeHle(symbol.dbg_name,symbol.hle_signature,symbol.versioned_name).admitted &&
       !DescribeHle(symbol.dbg_name,symbol.hle_signature,"wrong-nid").admitted,"save memory sync requires exact NID");
 const auto thunk=Thunk(linker,symbol.dbg_name);
 const auto setup_thunk=Thunk(linker,"::Libs::SaveData::SaveDataSetupSaveDataMemory2");
 const auto base=VM::AllocateRuntimeMemory(0,0x8000,Common::VirtualMemory::Mode::ReadWrite,"fixture-save-sync");
 Check(base && VM::ProtectGuestMemory(base+0x4000,0x4000,Common::VirtualMemory::Mode::NoAccess),"save sync fixture has a guarded second page");
 Check(!std::filesystem::exists("_SaveData"),"save sync fixture requires a fresh private cwd");
 const std::filesystem::path saved="_SaveData/UNKNOWN/sce_sdmemory/4081/memory.dat";
 constexpr auto bytes=offsetof(SaveDataMemorySync,reserved);
 const auto address=base+0x4000-bytes;
 auto* guest=Common::GuestMemory::Pointer<void>(address,bytes);
 SaveDataMemorySync input{4081,0,1,{}};
 std::memcpy(guest,&input,bytes);
 NativeWatchForTest(symbol.dbg_name.c_str());
 Check(Returned(thunk,{0})==uint64_t(int64_t(SAVE_DATA_ERROR_PARAMETER)) && NativeEntriesForTest()==1,"save sync passes NULL to native");
 Check(Returned(thunk,{address})==uint64_t(int64_t(SAVE_DATA_ERROR_MEMORY_NOT_READY)) && NativeEntriesForTest()==2,"sync rejects a slot without setup");
 SaveDataMemorySetup2 setup{};
 setup.user_id=input.user_id;
 setup.memory_size=16;
 std::memcpy(Common::GuestMemory::Pointer<void>(base,sizeof(setup)),&setup,sizeof(setup));
 Check(Returned(setup_thunk,{base,0})==0 && !std::filesystem::exists(saved),"memory setup does not persist unwritten data");
 input.option=2;
 std::memcpy(guest,&input,bytes);
 Check(Returned(thunk,{address})==uint64_t(int64_t(SAVE_DATA_ERROR_PARAMETER)) &&
       NativeEntriesForTest()==3 && !std::filesystem::exists(saved),"sync rejects an unsupported option without persisting the slot");
 input.option=1;
 std::memcpy(guest,&input,bytes);
 Check(Returned(thunk,{address})==0 && NativeEntriesForTest()==4 &&
       std::memcmp(guest,&input,bytes)==0,"sync accepts exactly the used bytes and leaves its input intact");
 std::ifstream file(saved,std::ios::binary);
 std::array<uint8_t,16> persisted{};
 file.read(reinterpret_cast<char*>(persisted.data()),persisted.size());
 Check(file.gcount()==persisted.size() &&
       std::all_of(persisted.begin(),persisted.end(),[](uint8_t byte) { return byte==0; }) &&
       file.peek()==std::ifstream::traits_type::eof(),"sync creates the private slot with its exact bytes");
 const auto refused=Invoke(thunk,{address+1});
 Check(!refused.returned && refused.reason=="SAVE_SYNC_INPUT" && NativeEntriesForTest()==4,"sync rejects a used field straddling the guard before native entry");
 Check(VM::FreeGuestMemory(base,0x8000),"release the save sync fixture pages");
 Oracle("SAVE_MEMORY_SYNC_PASS");
}
inline void Run(RuntimeLinker* linker,const std::filesystem::path& app0,const std::string& family,std::function<void()> install_renderer={}) {
 install_condwait_renderer=std::move(install_renderer);
 const auto previous_policy=ExchangeAgcSubmitPolicyForTest(nullptr);
 Check(family=="fixture-agc-submit-observe" || family=="fixture-heap-trace" || family=="fixture-system-service-event" || family=="fixture-agc-fused-size" || family=="fixture-fiber-switch" || family=="fixture-mwaitx" || family=="fixture-rep-movsq" || family=="fixture-gather" || family=="fixture-masked-dword","only existing fixture fixture selectors"); memory=VM::AllocateRuntimeMemory(0,0x20000,Common::VirtualMemory::Mode::ReadWrite,"fixture-owned-scratch"); Check(memory,"fixture scratch"); stack=memory+0x20000;
 if (!Libs::LibKernel::PthreadSelfOrNull()) Libs::LibKernel::PthreadInitSelfForMainThread(); const auto old_token=PthreadGuestSelf(); uint64_t old_base=0,old_size=0; const bool old_known=PthreadGuestStack(&old_base,&old_size); PthreadSetGuestStack(memory+0x18000,0x8000);
 auto* program=linker->LoadProgram(app0/"eboot.bin"); Check(program,"existing executable metadata for TLS"); program->tls.image_size=64; program->tls.init_size=0; SetFsBase(RuntimeLinker::FexThreadTls()); const auto tls=reinterpret_cast<uint64_t>(RuntimeLinker::TlsGetAddr(program));
 if (family=="fixture-heap-trace") {
  const char* pause_probe_only=std::getenv("KYTY_FEX_FIXTURE_PAUSE_HLT_ONLY");
  // Fails closed: a GPU fault slice run must reach the image write-back store, and runs nothing after it.
  const char* slice_option=std::getenv("KYTY_FEX_FIXTURE_GPU_FAULT_SLICE");
  const bool gpu_fault_slice=slice_option && std::strcmp(slice_option,"1")==0;
  if(gpu_fault_slice) Check(pause_probe_only && std::strcmp(pause_probe_only,"1")==0,"GPU fault slice needs KYTY_FEX_FIXTURE_PAUSE_HLT_ONLY=1");
  // KYTY_FEX_FIXTURE_ALIAS_READ=1: the alias read sub-case alone, then stop. Fails closed without the renderer or with the fault slice.
  if(Common::GuestMemory::AliasReadFixture()) {
   Check(!gpu_fault_slice && bool(install_condwait_renderer),"alias read fixture needs --graphics, without the GPU fault slice");
   Code bootstrap; bootstrap.Mov(0,kPauseResumed); bootstrap.B({0xc3});
   Check(Returned(bootstrap.Load("fixture-alias-read-bootstrap"),{})==kPauseResumed,"alias read fixture has an initialized FEX dispatcher");
   install_condwait_renderer(); install_condwait_renderer={};
   AliasReadFixtureContracts();
   ExchangeAgcSubmitPolicyForTest(previous_policy);
   RunResult result{}; result.returned=true; result.reason="alias read fixture complete"; Finish(result);
  }
  if(const char* hle_input=std::getenv("KYTY_FEX_FIXTURE_HLE_INPUT"); hle_input && std::strcmp(hle_input,"1")==0) {
   Check(Common::GuestMemory::guest_identity && bool(install_condwait_renderer),"HLE input fixture needs --graphics and the identity view");
   install_condwait_renderer(); install_condwait_renderer={};
   HleInputContracts(linker);
   ExchangeAgcSubmitPolicyForTest(previous_policy);
   RunResult result{}; result.returned=true; result.reason="HLE input fixture complete"; Finish(result);
  }
  if (pause_probe_only && std::strcmp(pause_probe_only,"1")==0) {
   Code bootstrap; bootstrap.Mov(0,kPauseResumed); bootstrap.B({0xc3});
   Check(Returned(bootstrap.Load("fixture-pause-bootstrap"),{})==kPauseResumed,"pause probe has an initialized FEX dispatcher");
   PauseStubHltContracts();
   WatchStoreBridgeContracts();
   const char* texture_probe=std::getenv("KYTY_FEX_FIXTURE_WATCH_LOAD_TEXTURE");
   const bool watch_load_texture=texture_probe && std::strcmp(texture_probe,"1")==0;
   constexpr bool read_import=Common::GuestMemory::FexBuild; // as vulkanWindow.cpp
   if(watch_load_texture) Check(bool(install_condwait_renderer),"image write-back load fixture requires --graphics");
   if(read_import) Check(bool(install_condwait_renderer),"read import fixture requires --graphics");
   if(gpu_fault_slice) Check(watch_load_texture && bool(install_condwait_renderer) && !read_import,"GPU fault slice needs KYTY_FEX_FIXTURE_WATCH_LOAD_TEXTURE=1 alone, with --graphics");
   if(install_condwait_renderer) {
    install_condwait_renderer(); install_condwait_renderer={};
    WatchStoreRendererContracts(); WatchLoadRendererContracts(); PublishPrincipalStack(); GpuCodeVmRecaptureContracts(); ReserveFixedContracts(linker);
    if(watch_load_texture) WatchLoadTextureRendererContracts();
    if(read_import) GuestComputeReadImportContracts();
   }
   ExchangeAgcSubmitPolicyForTest(previous_policy);
   RunResult result{}; result.returned=true; result.reason="pause stub fixture complete"; Finish(result);
  }
 }
 if(family=="fixture-heap-trace") { FrozenModuleContracts(linker,app0); LoaderMemoryQueryContracts(linker,app0); ResolvePreviewContracts(linker,app0); LoaderOldDataObservationSetup(linker,app0); NestedInitTlsContracts(linker,app0); }
 #if defined(KYTY_FEX_GUEST)
 if(family=="fixture-fiber-switch") { FiberSwitchContracts(linker,app0); RunResult result{}; result.returned=true; result.reason="fiber switch fixture complete"; Finish(result); }
#endif
 if(family=="fixture-mwaitx") {
  // monitorx [rax]; mwaitx; then a plain store and return: both hints must translate as no-ops.
  const uint64_t marker=0x4b4f58544941574dull,cell=memory+0x100; Code code; code.Mov(0,memory); code.B({0x31,0xc9,0x31,0xd2,0x0f,0x01,0xfa,0x31,0xc0,0x0f,0x01,0xfb}); code.Mov(6,cell); code.Mov(0,marker); code.B({0x48,0x89,0x06,0xc3});
  Check(Returned(code.Load("fixture-mwaitx"),{})==marker && *Common::GuestMemory::Pointer<const uint64_t>(cell,8)==marker,"MONITORX/MWAITX run as no-ops"); Oracle("MWAITX_NOP_PASS"); ExchangeAgcSubmitPolicyForTest(previous_policy);
  RunResult result{}; result.returned=true; result.reason="mwaitx fixture complete"; Finish(result);
 }
 if(family=="fixture-rep-movsq") {
  const uint64_t data=memory+0x100, writeback=memory+0x200;
  auto* words=Common::GuestMemory::Pointer<std::array<uint64_t,5>>(data,40);
  *words={0xfeedface,0x1122334455667788ull,0x8877665544332211ull,0x0123456789abcdefull,0xdeadbeef};
  Code code; code.Mov(0,0); code.Mov(1,2);
  // std; stc; rep movsq; setc al; cld; save rsi/rdi/rcx through rdx; ret.
  code.B({0xfd,0xf9,0xf3,0x48,0xa5,0x0f,0x92,0xc0,0xfc,0x48,0x89,0x32,0x48,0x89,0x7a,8,0x48,0x89,0x4a,16,0xc3});
  // Copies [3]->[2] then [2]->[1]: the second load must see the first store, which a memmove would not.
  Check(Returned(code.Load("fixture-rep-movsq"),{data+16,data+24,writeback})==1,"REP MOVSQ preserves carry");
  Check(*words==std::array<uint64_t,5>{0xfeedface,0x0123456789abcdefull,0x0123456789abcdefull,0x0123456789abcdefull,0xdeadbeef},"REP MOVSQ copies element by element backward through overlapping qwords");
  Check(*Common::GuestMemory::Pointer<const std::array<uint64_t,3>>(writeback,24)==std::array<uint64_t,3>{data+8,data,0},"REP MOVSQ advances both pointers and exhausts RCX");
  Oracle("REP_MOVSQ_PASS"); ExchangeAgcSubmitPolicyForTest(previous_policy);
  RunResult result{}; result.returned=true; result.reason="rep movsq fixture complete"; Finish(result);
 }
 if(family=="fixture-gather") {
  const uint64_t table=memory+0x100, input=memory+0x200, writeback=memory+0x300;
  auto* values=Common::GuestMemory::Pointer<std::array<uint32_t,16>>(table,64);
  for(uint32_t i=0;i<16;++i) (*values)[i]=0x1000+i;
  // Dword indices, dword mask (lane 2 off), incoming ymm5; qword indices, dword mask (lane 1 off), incoming xmm1.
  *Common::GuestMemory::Pointer<std::array<uint32_t,24>>(input,96)={3,0,7,1,15,2,9,4, ~0u,~0u,0,~0u,~0u,~0u,~0u,~0u, 0xaaaa0000,0xaaaa0001,0xaaaa0002,0xaaaa0003,0xaaaa0004,0xaaaa0005,0xaaaa0006,0xaaaa0007};
  *Common::GuestMemory::Pointer<std::array<uint64_t,4>>(input+0x60,32)={6,11,0,13};
  *Common::GuestMemory::Pointer<std::array<uint32_t,8>>(input+0x80,32)={~0u,0,~0u,~0u, 0xbbbb0000,0xbbbb0001,0xbbbb0002,0xbbbb0003};
  Code code; code.Mov(0,1);
  // vgatherdps ymm5,[rdi+ymm3*4],ymm4 and vgatherqps xmm1,[rdi+ymm6*4],xmm7; store results and masks through rdx; ret.
  code.B({0xc5,0xfc,0x10,0x1e, 0xc5,0xfc,0x10,0x66,0x20, 0xc5,0xfc,0x10,0x6e,0x40, 0xc4,0xe2,0x5d,0x92,0x2c,0x9f, 0xc5,0xfc,0x11,0x2a, 0xc5,0xfc,0x11,0x62,0x20,
          0xc5,0xfc,0x10,0x76,0x60, 0xc5,0xf8,0x10,0xbe,0x80,0,0,0, 0xc5,0xf8,0x10,0x8e,0x90,0,0,0, 0xc4,0xe2,0x45,0x93,0x0c,0xb7, 0xc5,0xf8,0x11,0x4a,0x40, 0xc5,0xf8,0x11,0x7a,0x50,
          0xc5,0xf8,0x77, 0xc3});
  Check(Returned(code.Load("fixture-gather"),{table,input,writeback})==1,"gathers return");
  const auto out=*Common::GuestMemory::Pointer<const std::array<uint32_t,24>>(writeback,96);
  Check(std::equal(out.begin(),out.begin()+8,std::array<uint32_t,8>{0x1003,0x1000,0xaaaa0002,0x1001,0x100f,0x1002,0x1009,0x1004}.begin()),"VGATHERDPS loads active lanes through the guest bias and keeps the masked lane");
  Check(std::equal(out.begin()+16,out.begin()+20,std::array<uint32_t,4>{0x1006,0xbbbb0001,0x1000,0x100d}.begin()),"VGATHERQPS loads active lanes through the guest bias and keeps the masked lane");
  Check(std::all_of(out.begin()+8,out.begin()+16,[](uint32_t v){return v==0;}) && std::all_of(out.begin()+20,out.end(),[](uint32_t v){return v==0;}),"gathers clear their masks");
  Oracle("GATHER_PASS"); ExchangeAgcSubmitPolicyForTest(previous_policy);
  RunResult result{}; result.returned=true; result.reason="gather fixture complete"; Finish(result);
 }
 if(family=="fixture-masked-dword") {
  const uint64_t table=memory+0x100, input=memory+0x200, writeback=memory+0x300;
  auto* values=Common::GuestMemory::Pointer<std::array<uint32_t,8>>(table,32);
  for(uint32_t i=0;i<8;++i) (*values)[i]=0x2000+i;
  // Dword mask: lanes 0/1 share a qword with different signs, lane 2 is nonzero with bit 31 clear, one lane off in each half; then the store data.
  *Common::GuestMemory::Pointer<std::array<uint32_t,16>>(input,64)={~0u,0,0x7fffffff,~0u,0x80000000,~0u,0,~0u, 0x3000,0x3001,0x3002,0x3003,0x3004,0x3005,0x3006,0x3007};
  auto* out=Common::GuestMemory::Pointer<std::array<uint32_t,20>>(writeback,80);
  for(uint32_t i=0;i<20;++i) (*out)[i]=0xcccc0000+i;
  Code code; code.Mov(0,1);
  // vmaskmovps ymm2,ymm1,[rdi] and store; vmaskmovps [rdx+32],ymm1,ymm4; vpmaskmovd xmm5,xmm1,[rdi+16] and store; vzeroupper; ret.
  code.B({0xc5,0xfc,0x10,0x0e, 0xc5,0xfc,0x10,0x66,0x20, 0xc4,0xe2,0x75,0x2c,0x17, 0xc5,0xfc,0x11,0x12, 0xc4,0xe2,0x75,0x2e,0x62,0x20,
          0xc4,0xe2,0x71,0x8c,0x6f,0x10, 0xc5,0xf8,0x11,0x6a,0x40, 0xc5,0xf8,0x77, 0xc3});
  Check(Returned(code.Load("fixture-masked-dword"),{table,input,writeback})==1,"masked dword moves return");
  const auto got=*out;
  Check(std::equal(got.begin(),got.begin()+8,std::array<uint32_t,8>{0x2000,0,0,0x2003,0x2004,0x2005,0,0x2007}.begin()),"VMASKMOVPS loads active dword lanes through the guest bias and zeroes the others");
  Check(std::equal(got.begin()+8,got.begin()+16,std::array<uint32_t,8>{0x3000,0xcccc0009,0xcccc000a,0x3003,0x3004,0x3005,0xcccc000e,0x3007}.begin()),"VMASKMOVPS stores only active dword lanes through the guest bias");
  Check(std::equal(got.begin()+16,got.end(),std::array<uint32_t,4>{0x2004,0,0,0x2007}.begin()),"VPMASKMOVD loads active dword lanes through the guest bias");
  Oracle("MASKED_DWORD_PASS"); ExchangeAgcSubmitPolicyForTest(previous_policy);
  RunResult result{}; result.returned=true; result.reason="masked dword fixture complete"; Finish(result);
 }
 if(family=="fixture-agc-fused-size") {
  IndexSizeContracts(linker); WaitRegMemContracts(linker); ReleaseMemContracts(linker); ShRegisterRangeContracts(linker); FusedShaderSizeContracts(linker,tls); FusedShaderHalves0200Contracts(linker); Check(LockOrderForTest().violations==0,"fused shader fixture lock order"); ExchangeAgcSubmitPolicyForTest(previous_policy);
  RunResult result{}; result.returned=true; result.reason="fused shader size fixture complete"; Finish(result);
 }
 if(family=="fixture-system-service-event") {
  SystemEventContracts(linker,tls); VmProtectContracts(linker); SaveMemorySyncContracts(linker); Check(LockOrderForTest().violations==0,"event fixture lock order"); ExchangeAgcSubmitPolicyForTest(previous_policy);
  RunResult result{}; result.returned=true; result.reason="system service event fixture complete"; Finish(result);
 }
 if(family=="fixture-heap-trace") {
  HeapTraceContracts(linker,true); Check(LockOrderForTest().violations==0,"heap fixture lock order"); ExchangeAgcSubmitPolicyForTest(previous_policy);
  // Keep the owned main stack until Finish's existing exclusive/CP teardown frees the retained mirror and exits.
  RunResult result{}; result.returned=true; result.reason="heap trace fixture complete"; Finish(result);
 }
 PadTriggerEffectContracts(linker);
 const auto& splash=Symbol(linker,"SystemService::SystemServiceHideSplashScreen");
 Check(DescribeHle(splash.dbg_name,splash.hle_signature,splash.versioned_name).admitted && !DescribeHle(splash.dbg_name,splash.hle_signature,"wrong-nid").admitted,"only the exact typed splash hide NID is admitted");
 NativeWatchForTest(splash.dbg_name.c_str());
 Check(Returned(Thunk(linker,splash.dbg_name),{UINT64_MAX,1,2,3,4,5})==0 && NativeEntriesForTest()==1,"splash hide ignores argument registers and enters the native implementation once");
 Oracle("SYSTEM_SPLASH_HIDE_PASS");
#if defined(KYTY_FEX_GUEST)
 {
  const auto& param=Symbol(linker,"SystemService::SystemServiceParamGetString");
  const auto thunk=Thunk(linker,param.dbg_name);
  const auto base=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-system-name");
  Check(base!=0,"system name fixture owns the destination page");
  auto* bytes=Common::GuestMemory::Pointer<char>(base+0x4000-6,6);
  std::fill_n(bytes,6,'_');
  Check(DescribeHle(param.dbg_name,param.hle_signature,param.versioned_name).admitted &&
        !DescribeHle(param.dbg_name,param.hle_signature,"wrong-nid").admitted &&
        !DescribeHle(param.dbg_name,splash.hle_signature,param.versioned_name).admitted,"system name requires the exact NID and signature");
  NativeWatchForTest(param.dbg_name.c_str());
  Check(Returned(thunk,{6,base+0x4000-5,UINT64_MAX})==0 && bytes[0]=='_' &&
        std::memcmp(bytes+1,"Kyty",5)==0 && NativeEntriesForTest()==1,"system name writes exactly five bytes even with excess capacity");
  const auto parameter=uint32_t(Libs::SystemService::SYSTEM_SERVICE_ERROR_PARAMETER);
  Check(uint32_t(Returned(thunk,{6,UINT64_MAX,4}))==parameter &&
        uint32_t(Returned(thunk,{7,0,5}))==parameter && NativeEntriesForTest()==3,"short and null destinations preserve native PARAMETER");
  const auto denied=Invoke(thunk,{7,base+0x4000-5,5});
  Check(!denied.returned && denied.reason=="SYSTEM_SERVICE_STRING_PARAM_ID" &&
        NativeEntriesForTest()==3 && std::memcmp(bytes+1,"Kyty",5)==0,"unsupported string ID stops before native and preserves the destination");
  Check(VM::FreeGuestMemory(base,0x4000),"release system name fixture");
  Oracle("SYSTEM_STRING_PARAM_PASS");
 }
#endif
 {
  const auto& status=Symbol(linker,"VideoOut::VideoOutGetVblankStatus");
  Check(DescribeHle(status.dbg_name,status.hle_signature,status.versioned_name).admitted &&
        !DescribeHle(status.dbg_name,status.hle_signature,"wrong-nid").admitted &&
        !DescribeHle(status.dbg_name,splash.hle_signature,status.versioned_name).admitted,"only the exact typed vblank status NID is admitted");
  const auto thunk=Thunk(linker,status.dbg_name);
  const auto base=VM::AllocateRuntimeMemory(0,0x8000,Common::VirtualMemory::Mode::ReadWrite,"fixture-video-vblank-status");
  Check(base && VM::ProtectGuestMemory(base+0x4000,0x4000,Common::VirtualMemory::Mode::NoAccess),"vblank status fixture has a guarded second page");
  const auto output=base+8;
  auto* bytes=Common::GuestMemory::Pointer<uint8_t>(base,56);
  std::fill_n(bytes,56,0xa5);
  NativeWatchForTest(status.dbg_name.c_str());
  Check(Returned(thunk,{UINT64_MAX,0})==uint64_t(int64_t(Libs::VideoOut::VIDEO_OUT_ERROR_INVALID_ADDRESS)) &&
        Returned(thunk,{UINT64_MAX,output})==uint64_t(int64_t(Libs::VideoOut::VIDEO_OUT_ERROR_INVALID_HANDLE)) &&
        NativeEntriesForTest()==2,"native nullable vblank status and invalid handle errors preserve signed results");
  const auto refused=Invoke(thunk,{1,base+0x4000-8});
  Check(!refused.returned && refused.reason=="VIDEO_VBLANK_STATUS_OUTPUT" && NativeEntriesForTest()==2 &&
        std::all_of(bytes,bytes+56,[](uint8_t value) { return value==0xa5; }),"invalid output stops before the driver and error returns preserve output and guards");
  Check(VM::FreeGuestMemory(base,0x8000),"release the vblank status fixture output");
 }
 {
  const auto& vertical=Symbol(linker,"Font::FontGetVerticalLayout");
  const auto& horizontal=Symbol(linker,"Font::FontGetHorizontalLayout");
  Check(DescribeHle(vertical.dbg_name,vertical.hle_signature,vertical.versioned_name).admitted &&
        !DescribeHle(vertical.dbg_name,vertical.hle_signature,"wrong-nid").admitted &&
        !DescribeHle(vertical.dbg_name,horizontal.hle_signature,vertical.versioned_name).admitted,"vertical layout requires exact NID and typed output");
  const auto thunk=Thunk(linker,vertical.dbg_name);
  const auto base=VM::AllocateRuntimeMemory(0,0x8000,Common::VirtualMemory::Mode::ReadWrite,"fixture-font-vertical-layout");
  Check(base && VM::ProtectGuestMemory(base+0x4000,0x4000,Common::VirtualMemory::Mode::NoAccess),"vertical layout fixture guards its second page");
  auto* bytes=Common::GuestMemory::Pointer<uint8_t>(base,0x4000);
  std::fill_n(bytes,0x4000,0xa5);
  NativeWatchForTest(vertical.dbg_name.c_str());
  Check(Returned(thunk,{0,UINT64_MAX})==UINT64_MAX && Returned(thunk,{UINT64_MAX,0})==UINT64_MAX &&
        NativeEntriesForTest()==2,"native -1 preserves both nullable cases without validating the unused argument");
  Check(Returned(thunk,{UINT64_MAX,base+1})==0 && NativeEntriesForTest()==3,"nonzero opaque font reaches native with an unaligned guest output");
  std::array<float,3> layout{};
  std::memcpy(layout.data(),bytes+1,sizeof(layout));
  const auto guard=Invoke(thunk,{UINT64_MAX,base+0x4000-8});
  Check(layout==std::array{0.f,16.f,16.f} && bytes[0]==0xa5 && bytes[13]==0xa5 &&
        !guard.returned && guard.reason=="FONT_VERTICAL_LAYOUT_OUTPUT" && NativeEntriesForTest()==3 &&
        std::all_of(bytes+0x4000-8,bytes+0x4000,[](uint8_t byte) { return byte==0xa5; }),
        "vertical layout copies twelve native bytes and refuses the crossing destination before native entry");
  Check(VM::FreeGuestMemory(base,0x8000),"release vertical layout fixture");
  Oracle("FONT_VERTICAL_LAYOUT_PASS");
 }
 {
  const auto& parser=Symbol(linker,"LibJson2::JsonParserParse");
  Check(DescribeHle(parser.dbg_name,parser.hle_signature,parser.versioned_name).admitted &&
        !DescribeHle(parser.dbg_name,parser.hle_signature,"wrong-nid").admitted,"only the exact typed JSON parse NID is admitted");
  const auto parse=Thunk(linker,parser.dbg_name),destroy=Thunk(linker,"LibJson2::JsonValueDtor");
  const auto base=VM::AllocateRuntimeMemory(0,0x4000,Common::VirtualMemory::Mode::ReadWrite,"fixture-json-parser");
  Check(base!=0,"JSON fixture owns source and destinations");
  const auto dest=base+8,copy=base+64,src=base+128,copied_value=base+168,string=base+208;
  auto* bytes=Common::GuestMemory::Pointer<uint8_t>(base,224);
  std::fill_n(bytes,224,0xa5);
  std::fill_n(bytes+168,32,0);
  std::fill_n(bytes+8,32,0);
  constexpr std::string_view input=R"({"x":[1],"s":"hi\u0000!","r":-0.0,"":0})";
  Check(input.size()<=copied_value-src,"JSON input fits before the copy destination");
  std::memcpy(bytes+128,input.data(),input.size());
  const auto field=[&](size_t offset) { uint32_t result=0; std::memcpy(&result,bytes+offset,4); return result; };
#if defined(KYTY_FEX_GUEST)
  {
   constexpr std::string_view name="LibJson2::JsonInitParameter2Ctor";
   constexpr std::string_view nid="WSOuge5IsCg[Json2_v1][Json2_v1.1][Func]";
   const auto& records=linker->Symbols()->Records();
   const auto ctor=std::ranges::find_if(records,[&](const auto& row) { return row.dbg_name==name && row.versioned_name==nid && linker->Symbols()->IsActive(row); });
   Check(ctor!=records.end(),"live typed parameter constructor");
   Check(DescribeHle(ctor->dbg_name,ctor->hle_signature,ctor->versioned_name).admitted &&
         !DescribeHle(ctor->dbg_name,ctor->hle_signature,"GvGvswb0v34[Json2_v1][Json2_v1.1][Func]").admitted &&
         !DescribeHle(ctor->dbg_name,parser.hle_signature,ctor->versioned_name).admitted,"parameter constructor requires the observed NID and ABI");
   const auto thunk=AddImportThunk(ctor->vaddr,ctor->hle_adapter,ctor->versioned_name,ctor->dbg_name,ctor->hle_signature);
   constexpr size_t offset=304;
   auto* param=Common::GuestMemory::Pointer<uint8_t>(base+offset-1,42);
   std::fill_n(param,42,0xa5);
   Check(Returned(thunk,{base+offset})==base+offset && param[0]==0xa5 && param[41]==0xa5 &&
         std::all_of(param+1,param+41,[](uint8_t byte){return byte==0;}),"parameter constructor clears exactly 40 bytes and returns guest self");
   Check(Returned(thunk,{0})==0,"parameter constructor accepts native NULL");
   NativeWatchForTest(ctor->dbg_name.c_str());
   const auto denied=Invoke(thunk,{UINT64_MAX-7});
   Check(!denied.returned && denied.reason=="PLUGIN_HLE_MEMORY" && NativeEntriesForTest()==0,"invalid output refuses before native construction");
  }
#endif
  Check(uint32_t(Returned(parse,{0,UINT64_MAX,UINT64_MAX}))==0x80848120u &&
        uint32_t(Returned(parse,{dest,src,1}))==0x80848101u &&
        std::all_of(bytes+8,bytes+40,[](uint8_t byte){return byte==0;}),"null and malformed JSON keep native error codes and preserve the destination");
  Check(Returned(parse,{dest,src,input.size()})==0 && field(8+28)==7 &&
        field(8+20)==0x80000000u && std::all_of(bytes+8,bytes+24,[](uint8_t byte){return byte==0;}) &&
        bytes[7]==0xa5 && bytes[40]==0xa5,"object with a nested array publishes only an opaque root token within 32 bytes");
  constexpr std::array<const char*,4> readers={"LibJson2::JsonValueIndexString","LibJson2::JsonValueGetType","LibJson2::JsonValueCount","LibJson2::JsonValueIndexUInt"};
  for(const auto name:readers) {
   const auto& reader=Symbol(linker,name);
   Check(DescribeHle(reader.dbg_name,reader.hle_signature,reader.versioned_name).admitted &&
         !DescribeHle(reader.dbg_name,reader.hle_signature,"wrong-nid").admitted &&
         !DescribeHle(reader.dbg_name,parser.hle_signature,reader.versioned_name).admitted,"JSON reader requires exact NID and ABI");
  }
  const auto index=Thunk(linker,readers[0]),type=Thunk(linker,readers[1]),count=Thunk(linker,readers[2]),index_uint=Thunk(linker,readers[3]);
  const auto& assignment=Symbol(linker,"LibJson2::JsonValueAssign");
  Check(DescribeHle(assignment.dbg_name,assignment.hle_signature,assignment.versioned_name).admitted &&
        !DescribeHle(assignment.dbg_name,assignment.hle_signature,"wrong-nid").admitted &&
        !DescribeHle(assignment.dbg_name,parser.hle_signature,assignment.versioned_name).admitted,"JSON assignment requires exact NID and ABI");
  const auto assign=Thunk(linker,assignment.dbg_name);
  const auto key=base+256,missing=base+264,string_key=base+272,real_key=base+274;
  auto* keys=Common::GuestMemory::Pointer<char>(key,20);
  std::memcpy(keys,"x",2);
  std::memcpy(keys+8,"missing",8);
  std::memcpy(keys+16,"s",2);
  std::memcpy(keys+18,"r",2);
  const auto member=Returned(index,{dest,key});
  Check(member>=0x8000000000000000ull && member==Returned(index,{dest,key}) && Returned(type,{member})==6 &&
        Returned(count,{member})==1 && Returned(type,{dest})==7,"native lookup returns a stable array borrow with the real type and count");
  const auto absent=Returned(index,{dest,missing});
  Check(absent && absent!=member && absent==Returned(index,{0,UINT64_MAX}) &&
        Returned(type,{absent})==0 && Returned(count,{absent})==0,"missing member and NULL self return the same native static Null");
  const auto element=Returned(index_uint,{member,0});
  Check(element>=0x8000000000000000ull && element!=member && element!=absent && element==Returned(index_uint,{member,0}) &&
        Returned(type,{element})==3 && Returned(index_uint,{member,1})==absent && Returned(index_uint,{member,uint64_t(1)<<32})==absent &&
        Returned(index_uint,{dest,0})==absent && Returned(index_uint,{0,UINT64_MAX})==absent,
        "array member indexing returns a stable integer borrow and uses the full unsigned index");
  const auto ctor=Thunk(linker,"LibJson2::JsonStringCtor");
  const auto convert=Thunk(linker,"LibJson2::JsonValueToString");
  const auto cstr=Thunk(linker,"LibJson2::JsonStringCStr");
  const auto string_dtor=Thunk(linker,"LibJson2::JsonStringDtor");
  const auto& reference=Symbol(linker,"LibJson2::JsonValueReferValueKey");
  Check(DescribeHle(reference.dbg_name,reference.hle_signature,reference.versioned_name).admitted &&
        !DescribeHle(reference.dbg_name,reference.hle_signature,"wrong-nid").admitted &&
        !DescribeHle(reference.dbg_name,parser.hle_signature,reference.versioned_name).admitted,"key reference requires exact NID and JsonString ABI");
  const auto refer=Thunk(linker,reference.dbg_name),cstring_ctor=Thunk(linker,"LibJson2::JsonStringCStringCtor");
  const auto key_object=base+328,key_copy=base+344;
  Check(Returned(cstring_ctor,{key_object,key})==key_object && Returned(refer,{dest,key_object})==member &&
        Returned(refer,{member,UINT64_MAX})==0 && Returned(refer,{0,UINT64_MAX})==0,
        "typed key shares the live borrow and a non-object ignores the key slot");
  const auto empty_member=Returned(index,{dest,0});
  Check(empty_member!=absent && Returned(refer,{dest,0})==empty_member,"null key looks up the empty string");
  std::memcpy(Common::GuestMemory::Pointer<void>(key_copy,8),Common::GuestMemory::Pointer<const void>(key_object,8),8);
  NativeWatchForTest(reference.dbg_name.c_str());
  const auto copied_key=Invoke(refer,{dest,key_copy}),unreadable_key=Invoke(refer,{dest,UINT64_MAX});
  Check(!copied_key.returned && copied_key.reason=="JSON_VALUE_REFER_KEY_OWNER" &&
        !unreadable_key.returned && unreadable_key.reason=="JSON_VALUE_REFER_KEY_MEMORY" && NativeEntriesForTest()==0,
        "copied and unreadable keys are refused before native lookup");
  Check(Invoke(string_dtor,{key_object}).returned && Returned(refer,{dest,key_object})==empty_member &&
        Returned(cstring_ctor,{key_object,missing})==key_object && Returned(refer,{dest,key_object})==0 &&
        Invoke(string_dtor,{key_object}).returned && Returned(type,{member})==6,
        "zero slot means empty key, missing key returns NULL and key destruction keeps the member live");
  const auto string_member=Returned(index,{dest,string_key});
  Check(Returned(type,{string_member})==5 && Returned(ctor,{string})==string,
        "initialize a poisoned string slot and resolve the live string borrow");
  Check(Invoke(convert,{string_member,string}).returned,"convert the live borrow through the native JSON library");
  const auto chars=Returned(cstr,{string});
  Code read_cstr;
  read_cstr.Hle(cstr,{string});
  read_cstr.B({0x8b,0x00,0xc3}); // mov eax,[rax]; ret
  const auto read_entry=read_cstr.Load("fixture-json-cstr-load");
  VM::VirtualQueryInfo projection{};
  Check(Common::GuestMemory::Valid(chars,5) &&
        VM::KernelVirtualQuery(reinterpret_cast<void*>(chars),0,&projection,sizeof(projection))==0 &&
        projection.protection==1 && Returned(read_entry,{})==0x21006968 &&
        Common::GuestMemory::Pointer<const char>(chars,5)[4]=='\0' && Returned(cstr,{string})==chars,
        "guest instruction loads the native CStr bytes, including the embedded NUL");
  Check(VM::KernelMunmap(chars,0x4000)!=0 &&
        VM::KernelMprotect(reinterpret_cast<void*>(chars),0x4000,3)!=0 &&
        Returned(read_entry,{})==0x21006968,"guest VM calls preserve the owned read-only projection");
  const auto string_copy=base+240;
  std::memcpy(Common::GuestMemory::Pointer<void>(string_copy,8),bytes+208,8);
  const auto foreign=Invoke(string_dtor,{string_copy});
  Check(!foreign.returned && foreign.reason=="JSON_STRING_DTOR_UNKNOWN_TOKEN" &&
        Returned(cstr,{string})==chars,"a copied token cannot release the string projection");
  Check(Invoke(convert,{absent,string}).returned &&
        VM::KernelVirtualQuery(reinterpret_cast<void*>(chars),0,&projection,sizeof(projection))!=0 &&
        Returned(read_entry,{})==0x6c6c756e,"conversion invalidates the old projection and publishes native Null text");
  const auto null_chars=Returned(cstr,{string});
  Check(Invoke(string_dtor,{string}).returned &&
        VM::KernelVirtualQuery(reinterpret_cast<void*>(null_chars),0,&projection,sizeof(projection))!=0 &&
        field(208)==0 && field(212)==0 && bytes[207]==0xa5 && bytes[216]==0xa5,
        "string destruction clears only its slot and releases the current projection");
  const auto real_get=Thunk(linker,"LibJson2::JsonValueGetReal");
  const auto real_borrow=Returned(index,{dest,real_key});
  const auto real_digits=Returned(real_get,{real_borrow});
  const auto static_real=Returned(real_get,{absent});
  Code real_load;
  real_load.Hle(real_get,{real_borrow});
  real_load.B({0x48,0x8b,0x00,0xc3}); // mov rax,[rax]; ret
  const auto real_entry=real_load.Load("fixture-json-real-load");
  Check(real_digits!=static_real && Returned(real_get,{real_borrow})==real_digits &&
        Returned(real_entry,{})==0x8000000000000000ull &&
        *Common::GuestMemory::Pointer<const uint64_t>(static_real,8)==0 &&
        VM::KernelVirtualQuery(reinterpret_cast<void*>(real_digits),0,&projection,sizeof(projection))==0 &&
        projection.protection==1,"guest reads exact negative zero from a stable read-only Real projection");
  const auto inline_scalar=base+288;
  std::memset(Common::GuestMemory::Pointer<void>(inline_scalar,32),0,32);
  constexpr std::string_view number="1.5";
  std::memcpy(bytes+128,number.data(),number.size());
  Check(Returned(parse,{inline_scalar,src,number.size()})==0 &&
        Returned(real_get,{inline_scalar})==inline_scalar+16 &&
        *Common::GuestMemory::Pointer<const double>(inline_scalar+16,8)==1.5,"inline Real returns the guest cell field");
  Check(Invoke(destroy,{inline_scalar}).returned,"destroy inline Real");
  NativeWatchForTest(assignment.dbg_name.c_str());
  Check(Returned(assign,{copied_value,member})==copied_value && NativeEntriesForTest()==1 &&
        field(168+28)==6 && Returned(count,{copied_value})==1 && bytes[167]==0xa5 && bytes[200]==0xa5,
        "assignment deep copies the array borrow into exactly one guest cell and returns guest self");
  const auto copied_element=Returned(index_uint,{copied_value,0});
  Check(copied_element!=element && Returned(type,{copied_element})==3,"copied array owns its elements independently");
  const auto nonempty=Invoke(assign,{copied_value,element});
  Check(!nonempty.returned && nonempty.reason=="JSON_ASSIGN_DESTINATION" && NativeEntriesForTest()==1 &&
        Returned(index_uint,{copied_value,0})==copied_element,"assignment to an occupied destination is refused before native entry");
  // The game assigns from its own JsonValue (tmp=obj[key]; dst=tmp;): a guest root or inline scalar source resolves like a reader self.
  const auto second_copy=base+384;
  std::memset(Common::GuestMemory::Pointer<void>(inline_scalar,32),0,32);
  std::memset(Common::GuestMemory::Pointer<void>(second_copy,32),0,32);
  NativeWatchForTest(assignment.dbg_name.c_str());
  Check(Returned(assign,{inline_scalar,copied_value})==inline_scalar && NativeEntriesForTest()==1 &&
        Returned(type,{inline_scalar})==6 && Returned(count,{inline_scalar})==1 &&
        Returned(index_uint,{inline_scalar,0})!=copied_element && Invoke(destroy,{inline_scalar}).returned &&
        Returned(index_uint,{copied_value,0})==copied_element,"assignment deep copies a guest root source");
  Check(Returned(parse,{inline_scalar,src,number.size()})==0 && Returned(assign,{second_copy,inline_scalar})==second_copy &&
        NativeEntriesForTest()==2 && *Common::GuestMemory::Pointer<const uint32_t>(second_copy+28,4)==4 &&
        *Common::GuestMemory::Pointer<const double>(second_copy+16,8)==1.5 &&
        Invoke(destroy,{inline_scalar}).returned,"assignment copies an inline guest scalar source");
  Check(Returned(assign,{second_copy,absent})==second_copy && NativeEntriesForTest()==3 && Returned(type,{second_copy})==0 &&
        Invoke(destroy,{second_copy}).returned,"assignment overwrites a scalar destination, which owns nothing");
  NativeWatchForTest(Symbol(linker,readers[0]).dbg_name.c_str());
  const auto bad_key=Invoke(index,{dest,UINT64_MAX});
  Check(!bad_key.returned && bad_key.reason=="JSON_VALUE_INDEX_KEY" && NativeEntriesForTest()==0,"unreadable object key stops before native lookup");
  std::memcpy(bytes+64,bytes+8,32);
  const auto copied_root=Invoke(index,{copy,key});
  Check(!copied_root.returned && copied_root.reason=="JSON_PARSE_TOKEN_OWNER" && NativeEntriesForTest()==0,"a copied root cannot borrow native children");
  const auto rejected=Invoke(destroy,{copy});
  Check(!rejected.returned && rejected.reason=="JSON_PARSE_TOKEN_OWNER" &&
        std::memcmp(bytes+64,bytes+8,32)==0,"a copied token cannot destroy its owner's parsed tree");
  Check(Invoke(destroy,{dest}).returned && std::all_of(bytes+8,bytes+40,[](uint8_t byte){return byte==0;}) &&
        bytes[7]==0xa5 && bytes[40]==0xa5,"native destruction consumes the original token and resets the guest object");
  const auto stale_real=Invoke(real_get,{real_borrow});
  Check(!stale_real.returned && stale_real.reason=="JSON_VALUE_BORROW_UNKNOWN" &&
        VM::KernelVirtualQuery(reinterpret_cast<void*>(real_digits),0,&projection,sizeof(projection))!=0 &&
        Returned(real_get,{0})==static_real,"root destruction releases its Real projection and preserves static zero");
  const auto stale=Invoke(type,{member});
  Check(!stale.returned && stale.reason=="JSON_VALUE_BORROW_UNKNOWN" && Returned(type,{absent})==0,
        "root destruction invalidates its member borrow and preserves static Null");
  const auto stale_element=Invoke(type,{element});
  Check(!stale_element.returned && stale_element.reason=="JSON_VALUE_BORROW_UNKNOWN" && Returned(type,{copied_element})==3 &&
        Returned(index_uint,{copied_value,0})==copied_element,"root destruction invalidates only the original array element borrow");
  NativeWatchForTest(assignment.dbg_name.c_str());
  const auto stale_assignment=Invoke(assign,{dest,element});
  Check(!stale_assignment.returned && stale_assignment.reason=="JSON_VALUE_BORROW_UNKNOWN" && NativeEntriesForTest()==0 &&
        std::all_of(bytes+8,bytes+40,[](uint8_t byte){return byte==0;}),"assignment rejects a stale source without exposing a partial value");
  Check(Invoke(destroy,{copied_value}).returned && std::all_of(bytes+168,bytes+200,[](uint8_t byte){return byte==0;}) &&
        bytes[167]==0xa5 && bytes[200]==0xa5,"destroy the independent copy");
  constexpr std::string_view array_input="[true,false,-42,18446744073709551614]";
  std::memcpy(bytes+128,array_input.data(),array_input.size());
  Check(Returned(parse,{dest,src,array_input.size()})==0 && field(8+28)==6 && Returned(count,{dest})==4,
        "parse a directly indexed array root");
  const auto boolean=Returned(index_uint,{dest,0}),boolean_false=Returned(index_uint,{dest,1});
  Check(boolean>=0x8000000000000000ull && boolean!=absent && Returned(type,{boolean})==1,"array root returns its boolean element");
  const auto& getter=Symbol(linker,"LibJson2::JsonValueGetBoolean");
  Check(DescribeHle(getter.dbg_name,getter.hle_signature,getter.versioned_name).admitted &&
        !DescribeHle(getter.dbg_name,getter.hle_signature,"wrong-nid").admitted &&
        !DescribeHle(getter.dbg_name,parser.hle_signature,getter.versioned_name).admitted,"Boolean getter requires exact NID and pointer ABI");
  const auto bool_get=Thunk(linker,getter.dbg_name);
  const auto yes=Returned(bool_get,{boolean}),no=Returned(bool_get,{boolean_false}),fallback=Returned(bool_get,{0});
  Code bool_load;
  bool_load.Hle(bool_get,{boolean});
  bool_load.B({0x0f,0xb6,0x00,0xc3}); // movzx eax,byte ptr [rax]; ret
  const auto bool_entry=bool_load.Load("fixture-json-boolean-load");
  Check(yes!=no && no!=fallback && yes!=fallback && Returned(bool_get,{boolean})==yes &&
        Common::GuestMemory::Valid(no,1) && Common::GuestMemory::Valid(fallback,1) &&
        Returned(bool_entry,{})==1 && *Common::GuestMemory::Pointer<const uint8_t>(no,1)==0 &&
        *Common::GuestMemory::Pointer<const uint8_t>(fallback,1)==0 && Returned(bool_get,{absent})==fallback &&
        Returned(bool_get,{dest})==fallback &&
        VM::KernelVirtualQuery(reinterpret_cast<void*>(yes),0,&projection,sizeof(projection))==0 &&
        projection.protection==1,"guest reads the exact Boolean byte, with scoped borrows and stable native false");
  constexpr std::string_view boolean_input="true";
  std::memcpy(bytes+128,boolean_input.data(),boolean_input.size());
  Check(Returned(parse,{inline_scalar,src,boolean_input.size()})==0 &&
        Returned(bool_get,{inline_scalar})==inline_scalar+16 &&
        *Common::GuestMemory::Pointer<const uint8_t>(inline_scalar+16,1)==1 &&
        Invoke(destroy,{inline_scalar}).returned,"inline Boolean returns its guest cell field");
  const auto& integer_getter=Symbol(linker,"LibJson2::JsonValueGetInteger");
  Check(DescribeHle(integer_getter.dbg_name,integer_getter.hle_signature,integer_getter.versioned_name).admitted &&
        !DescribeHle(integer_getter.dbg_name,integer_getter.hle_signature,"wrong-nid").admitted &&
        !DescribeHle(integer_getter.dbg_name,parser.hle_signature,integer_getter.versioned_name).admitted,"Integer getter requires exact NID and pointer ABI");
  const auto int_get=Thunk(linker,integer_getter.dbg_name);
  const auto signed_borrow=Returned(index_uint,{dest,2}),unsigned_borrow=Returned(index_uint,{dest,3});
  const auto signed_bits=Returned(int_get,{signed_borrow}),unsigned_bits=Returned(int_get,{unsigned_borrow});
  const auto int_zero=Returned(int_get,{0});
  Code int_load;
  int_load.Hle(int_get,{signed_borrow});
  int_load.B({0x48,0x8b,0x00,0xc3}); // mov rax,[rax]; ret
  const auto int_entry=int_load.Load("fixture-json-integer-load");
  Check(Returned(type,{signed_borrow})==2 && Returned(type,{unsigned_borrow})==3 &&
        signed_bits!=unsigned_bits && signed_bits!=int_zero && unsigned_bits!=int_zero && int_zero!=static_real && int_zero!=fallback &&
        Returned(int_get,{signed_borrow})==signed_bits && Returned(int_entry,{})==static_cast<uint64_t>(-42) &&
        *Common::GuestMemory::Pointer<const uint64_t>(unsigned_bits,8)==UINT64_MAX-1 &&
        *Common::GuestMemory::Pointer<const int64_t>(int_zero,8)==0 && Returned(int_get,{boolean})==int_zero &&
        VM::KernelVirtualQuery(reinterpret_cast<void*>(signed_bits),0,&projection,sizeof(projection))==0 &&
        projection.protection==1,"guest reads exact signed and unsigned integer bits from scoped projections");
  constexpr std::string_view integer_input="-42";
  std::memcpy(bytes+128,integer_input.data(),integer_input.size());
  Check(Returned(parse,{inline_scalar,src,integer_input.size()})==0 &&
        Returned(int_get,{inline_scalar})==inline_scalar+16 &&
        *Common::GuestMemory::Pointer<const int64_t>(inline_scalar+16,8)==-42 &&
        Invoke(destroy,{inline_scalar}).returned,"inline Integer returns its guest cell field");
  std::memcpy(bytes+64,bytes+8,32);
  NativeWatchForTest(readers[3]);
  const auto copied_array=Invoke(index_uint,{copy,0});
  Check(!copied_array.returned && copied_array.reason=="JSON_PARSE_TOKEN_OWNER" && NativeEntriesForTest()==0,
        "a copied array root is refused before native indexing");
  Check(Invoke(destroy,{dest}).returned && bytes[7]==0xa5 && bytes[40]==0xa5,"release the original array root within its guest extent");
  NativeWatchForTest(getter.dbg_name.c_str());
  const auto stale_boolean=Invoke(bool_get,{boolean});
  Check(!stale_boolean.returned && stale_boolean.reason=="JSON_VALUE_BORROW_UNKNOWN" && NativeEntriesForTest()==0 &&
        VM::KernelVirtualQuery(reinterpret_cast<void*>(yes),0,&projection,sizeof(projection))!=0 &&
        VM::KernelVirtualQuery(reinterpret_cast<void*>(no),0,&projection,sizeof(projection))!=0 &&
        Returned(bool_get,{0})==fallback,"array destruction releases both Boolean projections and retains native false");
  NativeWatchForTest(integer_getter.dbg_name.c_str());
  const auto stale_integer=Invoke(int_get,{signed_borrow});
  Check(!stale_integer.returned && stale_integer.reason=="JSON_VALUE_BORROW_UNKNOWN" && NativeEntriesForTest()==0 &&
        VM::KernelVirtualQuery(reinterpret_cast<void*>(signed_bits),0,&projection,sizeof(projection))!=0 &&
        VM::KernelVirtualQuery(reinterpret_cast<void*>(unsigned_bits),0,&projection,sizeof(projection))!=0 &&
        Returned(int_get,{absent})==int_zero,"array destruction releases Integer projections and retains native zero");
  Check(VM::FreeGuestMemory(base,0x4000),"release JSON fixture allocations");
  Oracle("JSON_MEMBER_BORROW_PASS");
 }
 const auto& acb=Symbol(linker,"Gen5Driver::AgcDriverSubmitAcb"); Check(DescribeHle(acb.dbg_name,acb.hle_signature,acb.versioned_name).admitted,"exact typed SubmitAcb admitted to its guarded bridge"); Check(!AgcDriver::AgcDriverRendererPresent(),"CPU fixture has no renderer"); NativeWatchForTest(acb.dbg_name.c_str()); ResetAgcSubmitObservationForTest(); const auto absent=Invoke(Thunk(linker,acb.dbg_name),{0x40,UINT64_MAX}); Check(!absent.returned && absent.reason=="AGC_SUBMIT_ACB_RENDERER_ABSENT" && NativeEntriesForTest()==0,"renderer refusal precedes inaccessible Packet read/native entry");
 Check(ImeRegistryOwnerDiagnosticForTest(),"IME registry owner capture, requester recovery from registry and VM contention, one effect and bounded expiry"); Oracle("IME_REGISTRY_OWNER_DIAGNOSTIC_PASS");
 DirectAndPacketContracts(linker);
 AprRetainedFileContracts(linker);
 SubmitObservationContracts(linker);
 ResetAgcSubmitObservationForTest(); PthreadSelectGuestThread(old_token); PthreadSetGuestStack(old_known ? old_base : 0,old_known ? old_size : 0); Check(LockOrderForTest().violations==0,"no fixture lock-order violation"); Check(VM::FreeGuestMemory(memory,0x20000),"scratch released after leases"); memory=stack=0;
 ExchangeAgcSubmitPolicyForTest(previous_policy); Oracle("AGC_SUBMIT_OBSERVE_PASS"); Log::Flush(); std::fflush(stdout); std::_Exit(0);
}
} // namespace GuestFixtures
