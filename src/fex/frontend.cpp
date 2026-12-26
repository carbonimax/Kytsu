#include "common/file.h"
// SPDX-License-Identifier: GPL-2.0-only
#include "common/emulatorConfig.h"
#include "common/guestMemory.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/singleton.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "common/virtualMemory.h"
#include "fex/fexGuest.h"
#include "graphics/presentation/window.h"
#include "kernel/fileSystem.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/agc.h"
#include "libs/audio.h"
#include "libs/controller.h"
#include "libs/libs.h"
#include "libs/network.h"
#include "loader/elf.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <functional>
#include <future>
#include <map>
#include <string>
#include <sys/sysctl.h>
#include <thread>
#include <unistd.h>
#if defined(KYTY_FEX_CAPTURE_FIXTURE)
#include "guestFixtures.h"
#endif

namespace {
uint64_t AllocGuest(uint64_t size) {
	return Libs::LibKernel::Memory::AllocateRuntimeMemory(0,size,Common::VirtualMemory::Mode::ReadWrite,"fex_hle_thunks");
}
const char* StopBeforeGraphics(const std::string& name,const std::string&) {
	for (const char* prefix:{"[Graphics5","[Agc","[Gnm","[VideoOut"}) if (name.find(prefix)!=std::string::npos) return "GPU needed";
	return nullptr;
}
void Preflight(const Loader::Program& program) {
	std::map<uint32_t,uint64_t> counts;
	const auto& info=*program.dynamic_info;
	for (uint64_t i=0;i<info.rela_table_total_size/sizeof(Loader::Elf64_Rela);++i) ++counts[info.rela_table[i].GetType()];
	for (uint64_t i=0;i<info.jmprela_table_size/sizeof(Loader::Elf64_Rela);++i) ++counts[info.jmprela_table[i].GetType()];
	for (const auto& [type,count]:counts) {
		const bool known=type==Loader::R_X86_64_64 || type==Loader::R_X86_64_GLOB_DAT || type==Loader::R_X86_64_JUMP_SLOT || type==Loader::R_X86_64_RELATIVE || type==Loader::R_X86_64_DTPMOD64;
		std::printf("PREFLIGHT reloc type=%u count=%llu handled=%u\n",type,static_cast<unsigned long long>(count),unsigned(known));
		if (!known) std::_Exit(11);
	}
}
}
int main(int argc,char** argv) {
	std::setvbuf(stdout,nullptr,_IOLBF,0);
	Common::InitializeThreads();
	if (argc<3) {
		std::fprintf(stderr,"usage: kyty_emulator_fex <app0> <trace> [--graphics] [--compact-hle-trace] [--budget N] [--keymap Control=Input (repeatable)] [--tso-hw]\n");
		return 2;
	}
	int translated=0;
	size_t translated_size=sizeof(translated);
	if (sysctlbyname("sysctl.proc_translated",&translated,&translated_size,nullptr,0)!=0 || translated) {
		std::fprintf(stderr,"FEX_FRONTEND_ERROR: not a native arm64 process\n");
		return 2;
	}
	Loader::FexGuest::Options options;
	options.tso=options.hardware_tso=true;
	bool graphics=false,no_tso=false;
	std::string fixture;
	Config::Keymap keymap;
	for (int i=3;i<argc;++i) {
		if (!std::strcmp(argv[i],"--graphics")) graphics=true;
		else if (!std::strcmp(argv[i],"--compact-hle-trace")) options.compact_hle_trace=true;
		else if (!std::strcmp(argv[i],"--tso-hw")) options.tso=options.hardware_tso=true;
#if defined(KYTY_FEX_CAPTURE_FIXTURE)
		// The biased view (software or no TSO) serves the capture fixtures only.
		else if (!std::strcmp(argv[i],"--no-tso")) no_tso=true;
		else if (!std::strcmp(argv[i],"--tso")) { options.tso=true; options.hardware_tso=false; }
#endif
		else if (!std::strcmp(argv[i],"--budget") && i+1<argc) {
			char* end=nullptr;
			options.translation_budget=std::strtoull(argv[++i],&end,0);
			if (!end || *end) return 2;
		} else if (!std::strcmp(argv[i],"--keymap") && i+1<argc) {
			const std::string value=argv[++i];
			const auto split=value.find('=');
			if (split==std::string::npos || split==0 || split+1==value.size()) {
				std::fprintf(stderr,"FEX_FRONTEND_ERROR: invalid keymap: %s\n",value.c_str());
				return 2;
			}
			keymap.push_back(value);
		}
#if defined(KYTY_FEX_CAPTURE_FIXTURE)
		else if (!std::strcmp(argv[i],"--pthread-fixture") && i+1<argc) fixture=argv[++i];
#endif
		else { std::fprintf(stderr,"FEX_FRONTEND_ERROR: unsupported frontend option\n"); return 2; }
	}
	if (no_tso) { options.tso=options.hardware_tso=false; options.allow_no_tso=true; }
	Loader::FexGuest::SetHostThreadHardwareTso(options.hardware_tso); // before the CP threads start
#if defined(KYTY_FEX_CAPTURE_FIXTURE)
	if (!fixture.empty() && ((fixture!="fixture-agc-submit-observe" && fixture!="fixture-heap-trace" && fixture!="fixture-system-service-event" && fixture!="fixture-agc-fused-size" && fixture!="fixture-fiber-switch" && fixture!="fixture-mwaitx" && fixture!="fixture-rep-movsq" && fixture!="fixture-gather" && fixture!="fixture-masked-dword") || (graphics && fixture!="fixture-heap-trace"))) return 2;
	// The GPU fault slice is a fixture selection: outside it, guest stores still need the lease service. Refused before any setup.
	if (const char* slice=std::getenv("KYTY_FEX_FIXTURE_GPU_FAULT_SLICE"); slice && !std::strcmp(slice,"1") && (fixture!="fixture-heap-trace" || !graphics)) {
		std::fprintf(stderr,"FEX_FRONTEND_ERROR: KYTY_FEX_FIXTURE_GPU_FAULT_SLICE=1 needs --graphics --pthread-fixture fixture-heap-trace\n");
		return 2;
	}
	// The alias read selection is a fixture selection too, alone: no fault slice or GPU capture.
	if (const char* alias_read=std::getenv("KYTY_FEX_FIXTURE_ALIAS_READ"); alias_read && !std::strcmp(alias_read,"1")) {
		const char* slice=std::getenv("KYTY_FEX_FIXTURE_GPU_FAULT_SLICE");
		if (fixture!="fixture-heap-trace" || !graphics || (slice && !std::strcmp(slice,"1")) || std::getenv("KYTY_GPU_CAPTURE")) {
			std::fprintf(stderr,"FEX_FRONTEND_ERROR: KYTY_FEX_FIXTURE_ALIAS_READ=1 needs --graphics --pthread-fixture fixture-heap-trace, without KYTY_FEX_FIXTURE_GPU_FAULT_SLICE=1 or KYTY_GPU_CAPTURE\n");
			return 2;
		}
	}
#endif
	options.trace_fd=open(argv[2],O_WRONLY|O_CREAT|O_TRUNC|O_APPEND,0644);
	if (options.trace_fd<0) return 2;
	options.alloc_guest=AllocGuest;
	options.free_guest=Libs::LibKernel::Memory::FreeGuestMemory;
	options.thread_tls=Loader::RuntimeLinker::FexThreadTls;
	options.free_thread_tls=[] { Common::Singleton<Loader::RuntimeLinker>::Instance()->DeleteTlss(Common::Thread::GetThreadIdUnique()); };
	options.on_finish=Log::Flush;
	// A hardware TSO guest (--tso-hw) runs the identity view: base stays 0 (the FEX default, guest address == host address); the
	// Memory cycle reserves the identity window and the guest map lives there, and the GPU takes its full x86 path. The identity
	// view and its x86 paths were validated with a hardware TSO guest only: HLE natives on guest threads and host threads store
	// with plain accesses. Without it (capture fixtures only) the guest is biased. Set before any subsystem, singleton or thread.
	if (options.hardware_tso) {
		Common::GuestMemory::EnableIdentity();
		Loader::FexGuest::SetHostThreadHardwareTso(true); // before the CP threads start, whatever the guest TSO option
		std::fprintf(stderr,"GUEST_IDENTITY_TSO guest_tso=%u guest_hw_tso=%u host_threads_hw_tso=1 cp=thread_start cp_back=first_pipelined_draw apr=thread_start\n",unsigned(options.tso),unsigned(options.hardware_tso));
	} else {
		Common::GuestMemory::EnableBias();
	}
	const std::filesystem::path app0=argv[1];
	std::printf("HOST arm64 proc_translated=0 page_size=%d budget=%llu tso=%u tso_hw=%u\n",getpagesize(),static_cast<unsigned long long>(options.translation_budget),unsigned(options.tso),unsigned(options.hardware_tso));
	Common::Subsystems subsystems(true);
	Config::ConfigOptions config;
	config.keymap=keymap;
	config.printf_direction=Config::LogDirection::File;
	config.printf_output_file="kyty-log.txt";
	subsystems.Initialize<Config::Lifecycle>(); Config::Load(config);
	subsystems.Initialize<Log::Lifecycle>();
	if (const auto param=app0/"sce_sys/param.json";std::filesystem::exists(param)) {
		Loader::SystemContentLoadParamSfo(param);
	}
	subsystems.Initialize<Libs::LibKernel::PthreadLifecycle>();
	subsystems.Initialize<Profiler::Lifecycle>();
	subsystems.Initialize<Libs::Network::Lifecycle>();
	subsystems.Initialize<Libs::LibKernel::Memory::Lifecycle>();
	subsystems.Initialize<Libs::LibKernel::FileSystem::Lifecycle>();
 const bool deferred_graphics=graphics && fixture=="fixture-heap-trace";
 std::promise<void> renderer_requested,renderer_installed;
 auto requested=renderer_requested.get_future(),installed=renderer_installed.get_future();
 const auto initialize_graphics=[&] {
		subsystems.Initialize<Libs::Controller::Lifecycle>();
		subsystems.Initialize<Libs::Audio::Lifecycle>();
		subsystems.Initialize<Libs::Graphics::Lifecycle>();
 };
 if(graphics && !deferred_graphics) initialize_graphics();
	auto* runtime_linker=Common::Singleton<Loader::RuntimeLinker>::Instance();
	std::function<int()> run_guest=[&] {
		if (!Loader::FexGuest::Initialize(options,*runtime_linker)) return 2;
		Loader::FexGuest::SetStopPolicy(graphics ? nullptr : StopBeforeGraphics);
		Libs::LibKernel::FileSystem::Mount(app0,"/app0");
		Libs::LibKernel::FileSystem::Mount(app0,"/hostapp");
		for (const auto& [dir,mount]:{std::pair{"_DownloadData","/download0"},std::pair{"_TempData","/temp0"},std::pair{"_TempData","/temp"}}) {
			std::filesystem::create_directories(dir);
			Libs::LibKernel::FileSystem::Mount(dir,mount);
		}
		auto* linker=Common::Singleton<Loader::RuntimeLinker>::Instance();
		Libs::InitAll(linker->Symbols());
#if defined(KYTY_FEX_CAPTURE_FIXTURE)
		if (!fixture.empty()) { GuestFixtures::Run(linker,app0,fixture,deferred_graphics ? std::function<void()>([&] { renderer_requested.set_value(); installed.get(); }) : std::function<void()>{}); return 12; }
#endif
		auto* program=linker->LoadProgram(Libs::LibKernel::FileSystem::GetRealFilename("/app0/eboot.bin"));
		if (!program) return 11;
		Preflight(*program);
		linker->Execute({});
		Loader::FexGuest::PrintSummary("entry returned");
		Log::Flush();
		return 0;
	};
	if (graphics) {
		std::thread guest_thread([&run_guest] { std::_Exit(run_guest()); });
		if(deferred_graphics) { requested.get(); initialize_graphics(); renderer_installed.set_value(); }
		Libs::Graphics::WindowRun();
		std::quick_exit(0);
	}
	return run_guest();
}
