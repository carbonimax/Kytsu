#include "loader/runtimeLinker.h"
#include <type_traits>
#include <tuple>
#include <cerrno>
#if defined(KYTY_FEX_GUEST)
#include "fex/fexGuest.h"
#include "fex/hleCatalogue.h"
#endif
#include <map>
#include <atomic>
#include <limits>
#include <new>
#include <unordered_set>

#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/guestMemory.h"
#include "common/hostException.h"
#include "common/logging/log.h"
#include "common/platform/sysDbg.h"
#include "common/profiler.h"
#include "common/singleton.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "common/virtualMemory.h"
#include "graphics/host_gpu/guestStacks.h"
#include "graphics/host_gpu/memTrackProf.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/renderer/cmdRecord.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "kernel/fileSystem.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/libcStdio.h"
#include "libs/libs.h"
#include "libs/libC.h"
#include "loader/elf.h"
#include "loader/gamePatch.h"
#include "loader/guestInstructionPatcher.h"
#include "loader/symbolDatabase.h"
#include "loader/x64InstructionEmulator.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <iterator>
#include <magic_enum.hpp>
#include <memory>
#include <thread>
#include <vector>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h>
#else
#if defined(__APPLE__)
#include <unistd.h>
#include <mach/mach.h>
#if defined(KYTY_FEX_GUEST)
#include <CommonCrypto/CommonDigest.h>
#endif
#include <mach/mach_vm.h>
#include <pthread.h>
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
#if defined(__x86_64__)
#include <asm/prctl.h>
#endif
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
#endif

namespace Libs::LibKernel {
void SetProgName(const std::string& name);
} // namespace Libs::LibKernel

namespace Libs::Graphics {
void DescribeImportFault(const uint64_t* values, size_t count); // bufferCache.h
} // namespace Libs::Graphics

namespace Loader {

Program::Program() = default;

Program::~Program() = default;

static uint64_t AlignUp(uint64_t value, uint64_t alignment) {
	return alignment != 0 ? (value + alignment - 1) & ~(alignment - 1) : value;
}

using atexit_func_t = KYTY_SYSV_ABI void (*)();
using entry_func_t  = KYTY_SYSV_ABI void (*)(EntryParams* params, atexit_func_t atexit_func);
using module_ini_fini_func_t = KYTY_SYSV_ABI int (*)(size_t args, const void* argp,
                                                     module_func_t func);

enum class BindType { Unknown, Local, Global, Weak };

struct RelocationInfo {
	bool        resolved   = false;
	BindType    bind       = BindType::Unknown;
	SymbolType  type       = SymbolType::Unknown;
	uint64_t    value      = 0;
	uint64_t    vaddr      = 0;
	uint64_t    base_vaddr = 0;
	std::string name;
	std::string versioned_name; // FEX import identity, see SymbolRecord::versioned_name
	std::string dbg_name;
	bool        bind_self = false;
 bool host = false;
 uint64_t hle_adapter = 0;
 const HleSignature* hle_signature = nullptr;
 const HleType* hle_object_type = nullptr;
 ResolvePreviewResult provider; // filled only when asked: the module the resolver picked
};

struct StubbedImportRecord {
	uint32_t    index       = 0;
	uint64_t    patch_vaddr = 0;
	uint64_t    thunk_vaddr = 0;
	std::string name;
	SymbolType  type = SymbolType::Unknown;
	BindType    bind = BindType::Unknown;
	std::string program;
	std::unique_ptr<std::atomic_uint32_t> call_count = std::make_unique<std::atomic_uint32_t>(0);
};

constexpr uint32_t UNRESOLVED_STUB_LOGS_PER_SYMBOL = 8;

// A deque: a module loaded later appends records while guest threads call earlier stubs, and
// push_back must not move the records those calls read.
static std::deque<StubbedImportRecord>  g_stubbed_imports;
static std::atomic_uint32_t             g_unresolved_stub_call_log_count {0};
static std::vector<uint64_t>            g_unresolved_stub_thunk_pages;
static uint64_t                         g_unresolved_stub_thunk_offset = 0;
static constexpr uint64_t               UNRESOLVED_STUB_PAGE_SIZE      = 4096;

static KYTY_SYSV_ABI uint64_t UnresolvedImportStub(uint64_t record_id);
// Mirrors own guest VM storage, released only by the loader's admitted Clear path.
struct HostObjectMirror { uint64_t base=0,logical_size=0,allocation_size=0; std::string name; const HleType* type=nullptr; };
static std::map<uint64_t,HostObjectMirror> g_hle_object_mirrors;
#if defined(KYTY_FEX_GUEST)
static const char* HostObjectShape(const SymbolRecord& symbol,int64_t addend,uint64_t& size) {
 size=0;
 if(symbol.dbg_name=="&LibC::g_need_flag" || symbol.dbg_name=="&LibcInternal::g_need_flag") size=4;
 else if(symbol.dbg_name=="&LibKernel::g_stack_chk_guard" || symbol.dbg_name=="&LibKernel::g_progname") size=8;
 else return "HLE_OBJECT_UNCATALOGUED";
 if(!HleObjectMatches(symbol.dbg_name,symbol.hle_object_type)) return "HLE_OBJECT_SIGNATURE_MISMATCH";
 if(!symbol.vaddr || addend<0 || static_cast<uint64_t>(addend)>=size) return "HLE_OBJECT_ADDEND_REFUSED";
 return nullptr;
}
static const char* LookupHostObject(const SymbolRecord& symbol,int64_t addend,uint64_t& guest,bool require_private) {
 guest=0; uint64_t size=0;
 if(const auto* error=HostObjectShape(symbol,addend,size)) return error;
 const auto found=g_hle_object_mirrors.find(symbol.vaddr);
 if(found==g_hle_object_mirrors.end()) return nullptr;
 const auto& mirror=found->second;
 if(mirror.name!=symbol.dbg_name || mirror.type!=symbol.hle_object_type || mirror.logical_size!=size || !mirror.base || mirror.allocation_size<size) return "HLE_OBJECT_IDENTITY_CONFLICT";
 if(!Common::GuestMemory::Valid(mirror.base,mirror.allocation_size)) return "HLE_OBJECT_DOMAIN";
#if defined(KYTY_FEX_GUEST)
 if(require_private && !Libs::LibKernel::Memory::LoaderObjectMirrorPrivate(mirror.base)) return "HLE_OBJECT_PRIVATE_PROVENANCE";
#else
 if(require_private) return "HLE_OBJECT_PRIVATE_UNSUPPORTED";
#endif
 guest=mirror.base+static_cast<uint64_t>(addend);
 return nullptr;
}
#endif
#if defined(KYTY_FEX_GUEST)
uint64_t RuntimeLinker::ProjectHostObject(const SymbolRecord& symbol, int64_t addend, const char** error,bool bootstrap) {
 if (error==nullptr) return 0;
 *error=nullptr;
#if defined(KYTY_FEX_GUEST)
 const bool string_cell=symbol.dbg_name=="&LibKernel::g_progname";
 uint64_t size=0,existing=0;
 if((*error=HostObjectShape(symbol,addend,size)) || (*error=LookupHostObject(symbol,addend,existing,bootstrap))) return 0;
 if(existing) return existing;
 if(bootstrap && string_cell) { *error="HLE_OBJECT_BOOTSTRAP_CATALOGUE"; return 0; }
 std::array<uint8_t,8> bootstrap_bytes{};
 if(bootstrap) std::memcpy(bootstrap_bytes.data(),reinterpret_cast<const void*>(symbol.vaddr),size);
 const char* name=nullptr; uint64_t length=0;
 if (string_cell) {
  std::memcpy(&name,reinterpret_cast<const void*>(symbol.vaddr),sizeof(name));
  if (name==nullptr || (length=strnlen(name,512))==512) { *error="HLE_OBJECT_STRING_REFUSED"; return 0; }
  ++length;
 }
 const auto requested_size=bootstrap ? uint64_t{0x4000} : size+length;
 const auto allocation_size=AlignUp(requested_size,uint64_t{0x4000});
#if defined(KYTY_FEX_GUEST)
 namespace M=Libs::LibKernel::Memory;
 if(bootstrap && !M::BeginCreateVm()) { *error="HLE_OBJECT_VM_BUSY"; return 0; }
 struct TransactionEnd { bool active; ~TransactionEnd() { if(active) { M::RuntimeAllocation(false); M::EndCreateVm(); } } } end{bootstrap};
 if(bootstrap) M::RuntimeAllocation(true,true);
#endif
 const auto guest=Libs::LibKernel::Memory::AllocateRuntimeMemory(0,requested_size,Common::VirtualMemory::Mode::ReadWrite,"hle_object");
 if (guest==0) { *error="HLE_OBJECT_ALLOCATION_FAILED"; return 0; }
#if defined(KYTY_FEX_GUEST)
 if(bootstrap && !M::FreshRuntimePage(guest)) { std::fputs("CANDIDATE_BOOTSTRAP_POST_EFFECT_FATAL reason=object_provenance guest_entered=0\n",stderr); std::_Exit(77); }
#endif
 if (string_cell) {
  const auto guest_name=guest+size;
  std::memcpy(Common::GuestMemory::Pointer<void>(guest_name,length),name,length);
  std::memcpy(Common::GuestMemory::Pointer<void>(guest,size),&guest_name,size);
 } else std::memcpy(Common::GuestMemory::Pointer<void>(guest,size),bootstrap ? bootstrap_bytes.data() : reinterpret_cast<const void*>(symbol.vaddr),size);
 try {
  HostObjectMirror mirror{guest,size,allocation_size,symbol.dbg_name,symbol.hle_object_type};
  if(bootstrap) { Common::LockGuard lock(Common::Singleton<RuntimeLinker>::Instance()->m_mutex); g_hle_object_mirrors.emplace(symbol.vaddr,std::move(mirror)); }
  else g_hle_object_mirrors.emplace(symbol.vaddr,std::move(mirror));
 }
 catch (const std::bad_alloc&) {
  if(bootstrap) { std::fputs("CANDIDATE_BOOTSTRAP_POST_EFFECT_FATAL reason=object_registry guest_entered=0\n",stderr); std::_Exit(77); }
  EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(guest,allocation_size));
  *error="HLE_OBJECT_REGISTRY_ALLOCATION_FAILED";return 0;
 }
 return guest+static_cast<uint64_t>(addend);
#else
 (void)symbol; (void)addend; (void)bootstrap; *error="HLE_OBJECT_FEX_REQUIRED"; return 0;
#endif
}
#endif

static bool PatchGuestMemory64(uint64_t vaddr, uint64_t value) {
	auto* ptr     = Common::GuestMemory::Pointer<uint64_t>(vaddr, sizeof(uint64_t));
	bool  changed = (*ptr != value);
	std::memcpy(ptr, &value, sizeof(value));
	return changed;
}

static uint64_t AllocateUnresolvedImportThunk(uint64_t record_id) {
	constexpr uint64_t thunk_size = 34;

	if (g_unresolved_stub_thunk_pages.empty() ||
	    g_unresolved_stub_thunk_offset + thunk_size > UNRESOLVED_STUB_PAGE_SIZE) {
		auto page = Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    0, UNRESOLVED_STUB_PAGE_SIZE, Common::VirtualMemory::Mode::ExecuteReadWrite,
		    "unresolved_import_thunk");
		EXIT_NOT_IMPLEMENTED(page == 0);
		g_unresolved_stub_thunk_pages.push_back(page);
		g_unresolved_stub_thunk_offset = 0;
	}

	auto* code = reinterpret_cast<uint8_t*>(g_unresolved_stub_thunk_pages.back() +
	                                        g_unresolved_stub_thunk_offset);
	g_unresolved_stub_thunk_offset += thunk_size;

	uint8_t bytes[thunk_size] = {
	    0x48, 0x83, 0xec, 0x08,               // sub rsp, 8
	    0x48, 0xbf, 0, 0, 0, 0, 0, 0, 0, 0, // mov rdi, record_id
	    0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov rax, UnresolvedImportStub
	    0xff, 0xd0,                           // call rax
	    0x48, 0x83, 0xc4, 0x08,               // add rsp, 8
	    0x0f, 0x57, 0xc0,                     // xorps xmm0, xmm0
	    0xc3,                                 // ret
	};
	const auto target = reinterpret_cast<uint64_t>(UnresolvedImportStub);
	std::memcpy(bytes + 6, &record_id, sizeof(record_id));
	std::memcpy(bytes + 16, &target, sizeof(target));
	std::memcpy(code, bytes, sizeof(bytes));
	Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(code), thunk_size);
	return reinterpret_cast<uint64_t>(code);
}

static uint64_t RegisterStubbedImport(uint32_t index, const Program* program,
                                      const RelocationInfo& ri, bool runtime=false) {
#if defined(KYTY_FEX_GUEST)
 EXIT_IF(!FexGuest::IsInitialized());
#else
 // Native emission is forbidden before lookup, allocation or registry mutation under bias.
 EXIT_NOT_IMPLEMENTED(Common::GuestMemory::base != 0);
#endif
	const auto program_name = program != nullptr ? Common::PathToString(program->file_name) : "";
#if defined(KYTY_FEX_GUEST)
	const auto& stub_name = ri.versioned_name;
#else
	const auto& stub_name = ri.name;
#endif

	for (auto& record: g_stubbed_imports) {
		if (record.patch_vaddr == ri.vaddr) {
			record.index   = index;
			record.name    = stub_name;
			record.type    = ri.type;
			record.bind    = ri.bind;
			record.program = program_name;
			return record.thunk_vaddr;
		}
	}

	StubbedImportRecord record {};
	record.index       = index;
	record.patch_vaddr = ri.vaddr;
	record.name        = stub_name;
	record.type        = ri.type;
	record.bind        = ri.bind;
	record.program     = program_name;
	g_stubbed_imports.push_back(std::move(record));
	const auto record_id                     = g_stubbed_imports.size() - 1;
#if defined(KYTY_FEX_GUEST)
 const auto thunk = FexGuest::AddUnresolvedThunk(stub_name);
 if(runtime && !thunk) return 0;
 EXIT_IF(thunk == 0);
#else
 (void)runtime;
	const auto thunk = AllocateUnresolvedImportThunk(record_id);
#endif
	g_stubbed_imports[record_id].thunk_vaddr = thunk;
	return thunk;
}

static KYTY_SYSV_ABI uint64_t UnresolvedImportStub(uint64_t record_id) {
	Common::DebugCounters::Add(Common::DebugCounters::Counter::UnresolvedImportCalls);
	const auto log_index = g_unresolved_stub_call_log_count.fetch_add(1);
	if (record_id < g_stubbed_imports.size()) {
		const auto& record = g_stubbed_imports[record_id];
		if (record.call_count->fetch_add(1) < UNRESOLVED_STUB_LOGS_PER_SYMBOL) {
			printf("Unresolved import stub called: %s\n", record.name.c_str());
			LOGF("Unresolved import stub called [%u]: patch_vaddr=0x%016" PRIx64
			     " jmprela_index=%" PRIu32 " symbol=%s type=%s bind=%s program=%s\n",
			     log_index, record.patch_vaddr, record.index, record.name.c_str(),
			     magic_enum::enum_name(record.type), magic_enum::enum_name(record.bind),
			     record.program.c_str());
		}
	} else if (log_index < UNRESOLVED_STUB_LOGS_PER_SYMBOL) {
		printf("Unresolved import stub called: <bad-record>\n");
		LOGF("Unresolved import stub called [%u]: record_id=%" PRIu64 " symbol=<bad-record>\n",
		     log_index, record_id);
	}
	return 0;
}

constexpr uint64_t SYSTEM_RESERVED  = 0x800000000u;
constexpr uint64_t CODE_BASE_INCR   = 0x010000000u;
constexpr uint64_t INVALID_OFFSET   = 0x040000000u;
constexpr uint64_t CODE_BASE_OFFSET = 0x100000000u;
// guest_identity: code and invalid_memory move above the arm64 dyld shared region. Read only after the frontend set the
// flag (RuntimeLinker() and later), never during static initialization.
static uint64_t SystemReserved() { return Common::GuestMemory::guest_identity ? Common::GuestMemory::IdentitySystemReserved : SYSTEM_RESERVED; }

static uint64_t g_desired_base_addr = SYSTEM_RESERVED + CODE_BASE_OFFSET; // RuntimeLinker() sets it again from SystemReserved()
static uint64_t g_invalid_memory    = 0;

static std::atomic<uint64_t> g_code_end {0}; // Highest end of a loaded module.
static_assert(std::atomic<uint64_t>::is_always_lock_free);

static void PublishCodeEnd(const Program& program) {
	const auto end = program.base_vaddr + program.mapped_size;
	if (end > g_code_end.load(std::memory_order_relaxed)) { // Loads hold the linker's lock.
		g_code_end.store(end, std::memory_order_release);
	}
}

bool RuntimeLinker::IsGuestCodeAddress(uint64_t address) {
	return address >= SystemReserved() + CODE_BASE_OFFSET &&
	       address < g_code_end.load(std::memory_order_acquire);
}

static Program* g_tls_main_program = nullptr;
#if defined(KYTY_FEX_GUEST)
static uint64_t g_guest_stack_top = 0;
static uint64_t GuestCall(uint64_t rip, std::initializer_list<uint64_t> args, uint64_t stack_top, const char* label, bool allow_nested_init) {
 const auto expected_tcb=g_tls_main_program ? reinterpret_cast<uint64_t>(RuntimeLinker::GetThreadTcb()) : 0;
 const auto context=FexGuest::ClassifyGuestCall(expected_tcb);
 EXIT_IF(context==FexGuest::GuestCallContext::Refused);
 if(context==FexGuest::GuestCallContext::Boot) {
  EXIT_IF(stack_top==0);
  if(g_tls_main_program!=nullptr) FexGuest::SetFsBase(RuntimeLinker::FexThreadTls());
 } else {
  EXIT_IF(!allow_nested_init);
 }
 const auto result = FexGuest::Call(rip,args,stack_top,label);
#if defined(KYTY_FEX_GUEST)
 if (result.thread_exit) { if(allow_nested_init) FexGuest::Finish(result); return result.rax; }
#endif
 if (!result.returned) FexGuest::Finish(result);
 return result.rax;
}
#endif

static KYTY_SYSV_ABI void RunEntry(uint64_t addr, EntryParams* params, atexit_func_t atexit_func,
                                   void* stack_top) {
#if defined(__x86_64__) || defined(_M_X64)
	auto* func = reinterpret_cast<entry_func_t>(addr);

	if (stack_top != nullptr) {
		const auto aligned_stack_top =
		    reinterpret_cast<uintptr_t>(stack_top) & ~static_cast<uintptr_t>(0x0f);
		const auto guest_rsp = aligned_stack_top - 2u * sizeof(uintptr_t);
		const auto guest_rbp = guest_rsp;

		auto* guest_root_frame = reinterpret_cast<uintptr_t*>(guest_rbp);
		guest_root_frame[0]    = 0;
		guest_root_frame[1]    = 0;

#if defined(__APPLE__)
		// Clang on macOS can allocate plain "r" inputs to r12/r13, which the template
		// clobbers before consuming them. Pin the inputs to registers the SysV guest
		// preserves without changing register allocation on Windows or Linux.
		register entry_func_t func_reg asm("rbx")      = func;
		register uintptr_t    guest_rsp_reg asm("r14") = guest_rsp;
		register uintptr_t    guest_rbp_reg asm("r15") = guest_rbp;
#endif

#if defined(__APPLE__)
		asm volatile(
		    "pushq %%r12\n\t"
		    "pushq %%r13\n\t"
		    "movq %%rsp, %%r12\n\t"
		    "movq %%rbp, %%r13\n\t"
		    "movq %[guest_rsp], %%rsp\n\t"
		    "movq %[guest_rbp], %%rbp\n\t"
		    "callq *%[func]\n\t"
		    "movq %%r13, %%rbp\n\t"
		    "movq %%r12, %%rsp\n\t"
		    "popq %%r13\n\t"
		    "popq %%r12\n\t"
		    :
		    : [func] "r"(func_reg), "D"(params),
		      "S"(atexit_func), [guest_rsp] "r"(guest_rsp_reg), [guest_rbp] "r"(guest_rbp_reg)
		    : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2",
		      "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12",
		      "xmm13", "xmm14", "xmm15");
#elif KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		// Windows stack probes use the TEB stack limits during the guest stack switch.
		// bounds, which describe the host stack and are invalid while RSP is in guest memory.
		register entry_func_t func_reg asm("rbx")     = func;
		register uintptr_t    guest_rsp_reg asm("r8") = guest_rsp;
		register uintptr_t    guest_rbp_reg asm("r9") = guest_rbp;
		asm volatile("pushq %%r12\n\t"
		             "pushq %%r13\n\t"
		             "pushq %%r14\n\t"
		             "pushq %%r15\n\t"
		             "movq %%gs:0x08, %%r14\n\t"
		             "movq %%gs:0x10, %%r15\n\t"
		             "xorq %%rcx, %%rcx\n\t"
		             "movq %%rcx, %%gs:0x08\n\t"
		             "movq %%rcx, %%gs:0x10\n\t"
		             "movq %%rsp, %%r12\n\t"
		             "movq %%rbp, %%r13\n\t"
		             "movq %[guest_rsp], %%rsp\n\t"
		             "movq %[guest_rbp], %%rbp\n\t"
		             "callq *%[func]\n\t"
		             "movq %%r13, %%rbp\n\t"
		             "movq %%r12, %%rsp\n\t"
		             "movq %%r14, %%gs:0x08\n\t"
		             "movq %%r15, %%gs:0x10\n\t"
		             "popq %%r15\n\t"
		             "popq %%r14\n\t"
		             "popq %%r13\n\t"
		             "popq %%r12\n\t"
		             : [guest_rsp] "+r"(guest_rsp_reg), [guest_rbp] "+r"(guest_rbp_reg)
		             : [func] "r"(func_reg), "D"(params), "S"(atexit_func)
		             : "cc", "memory", "rax", "rcx", "rdx", "r10", "r11", "xmm0", "xmm1", "xmm2",
		               "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
		               "xmm12", "xmm13", "xmm14", "xmm15");
#else
		// Clobbers prevent inputs from being allocated to r12/r13.
		asm volatile("movq %%rsp, %%r12\n\t"
		             "movq %%rbp, %%r13\n\t"
		             "movq %[guest_rsp], %%rsp\n\t"
		             "movq %[guest_rbp], %%rbp\n\t"
		             "callq *%[func]\n\t"
		             "movq %%r13, %%rbp\n\t"
		             "movq %%r12, %%rsp\n\t"
		             :
		             : [func] "r"(func), "D"(params),
		               "S"(atexit_func), [guest_rsp] "r"(guest_rsp), [guest_rbp] "r"(guest_rbp)
		             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "r13",
		               "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
		               "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#endif
		return;
	}

	uintptr_t guest_root_frame[2] = {};

#if defined(__APPLE__)
	register entry_func_t func_reg asm("rbx")      = func;
	register uintptr_t    guest_rbp_reg asm("r14") = reinterpret_cast<uintptr_t>(guest_root_frame);
#endif

#if defined(__APPLE__) || KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	asm volatile("pushq %%r12\n\t"
	             "pushq %%r13\n\t"
	             "movq %%rbp, %%r12\n\t"
	             "movq %[guest_rbp], %%rbp\n\t"
	             "callq *%[func]\n\t"
	             "movq %%r12, %%rbp\n\t"
	             "popq %%r13\n\t"
	             "popq %%r12\n\t"
	             :
#if defined(__APPLE__)
	             : [func] "r"(func_reg), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_rbp_reg)
#else
	             : [func] "r"(func), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_root_frame)
#endif
	             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1",
	               "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
	               "xmm12", "xmm13", "xmm14", "xmm15");
#else
	// Keep inputs out of r12.
	asm volatile("movq %%rbp, %%r12\n\t"
	             "movq %[guest_rbp], %%rbp\n\t"
	             "callq *%[func]\n\t"
	             "movq %%r12, %%rbp\n\t"
	             :
	             : [func] "r"(func), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_root_frame)
	             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "xmm0",
	               "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10",
	               "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#endif
#elif defined(KYTY_FEX_GUEST)
 const auto exit_thunk = FexGuest::AddImportThunk(reinterpret_cast<uint64_t>(atexit_func), reinterpret_cast<uint64_t>(HleAdapterFor(atexit_func)), "kyty#ProgramExitHandler", "ProgramExitHandler", HleSignatureFor(atexit_func));
 EXIT_IF(exit_thunk == 0);
 GuestCall(addr,{reinterpret_cast<uint64_t>(params),exit_thunk},reinterpret_cast<uint64_t>(stack_top),"main entry",false);
#else
	(void)stack_top;
	reinterpret_cast<entry_func_t>(addr)(params, atexit_func);
#endif
}

#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
struct MainEntryStackTestState {
	bool      called = false;
	uintptr_t rsp    = 0;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t teb_stack_base  = UINTPTR_MAX;
	uintptr_t teb_stack_limit = UINTPTR_MAX;
#endif
};

static KYTY_SYSV_ABI void TestMainEntryStackCallback(EntryParams* params,
                                                     atexit_func_t /*atexit_func*/) {
#if defined(__x86_64__) || defined(_M_X64)
	auto* state = reinterpret_cast<MainEntryStackTestState*>(const_cast<char*>(params->argv[0]));
	asm volatile("pushq %%r15\n\t"
	             "pushq %%r14\n\t"
	             "popq %%r14\n\t"
	             "popq %%r15\n\t"
	             :
	             :
	             : "memory");
	asm volatile("movq %%rsp, %0" : "=r"(state->rsp) : : "memory");
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(state->teb_stack_base), "=r"(state->teb_stack_limit)
	             :
	             : "memory");
#endif
	state->called = true;
#else
	(void)params;
	EXIT("x86 host-stack test callback is unavailable on this architecture\n");
#endif
}

bool TestMainEntryUsesGuestStack() {
	constexpr uint64_t stack_size = 0x10000;
	const auto         stack_base = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    0, stack_size, Common::VirtualMemory::Mode::ReadWrite, "main_entry_stack_test");
	if (stack_base == 0) {
		return false;
	}

	MainEntryStackTestState state {};
	EntryParams             params {};
	params.argv[0] = reinterpret_cast<const char*>(&state);
	std::memset(reinterpret_cast<void*>(stack_base), 0xcd, stack_size);
	auto* root_frame = reinterpret_cast<const uintptr_t*>(stack_base + stack_size) - 2;

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t original_teb_stack_base  = 0;
	uintptr_t original_teb_stack_limit = 0;
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(original_teb_stack_base), "=r"(original_teb_stack_limit)
	             :
	             : "memory");
#endif

	RunEntry(reinterpret_cast<uint64_t>(TestMainEntryStackCallback), &params, nullptr,
	         reinterpret_cast<void*>(stack_base + stack_size));

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t restored_teb_stack_base  = 0;
	uintptr_t restored_teb_stack_limit = 0;
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(restored_teb_stack_base), "=r"(restored_teb_stack_limit)
	             :
	             : "memory");
	const bool teb_ok = state.teb_stack_base == 0 && state.teb_stack_limit == 0 &&
	                    restored_teb_stack_base == original_teb_stack_base &&
	                    restored_teb_stack_limit == original_teb_stack_limit;
#else
	constexpr bool teb_ok = true;
#endif

	const bool rsp_ok  = state.rsp >= stack_base && state.rsp < stack_base + stack_size;
	const bool root_ok = root_frame[0] == 0 && root_frame[1] == 0;
	const bool freed   = Libs::LibKernel::Memory::FreeGuestMemory(stack_base, stack_size);
	return state.called && rsp_ok && root_ok && teb_ok && freed;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
static KYTY_SYSV_ABI void TestDebugPrintCallback(EntryParams* params,
                                                 atexit_func_t /*atexit_func*/) {
	auto* returned = reinterpret_cast<bool*>(const_cast<char*>(params->argv[0]));
	// Host libraries (SDL, loaders, drivers) call these from HLE code that runs on
	// guest stacks; both raise informational exceptions internally.
	OutputDebugStringW(L"kyty guest-stack debug print (wide)\n");
	OutputDebugStringA("kyty guest-stack debug print (ansi)\n");
	*returned = true;
}

bool TestDebugPrintOnGuestStack() {
	constexpr uint64_t stack_size = 0x10000;
	const auto         stack_base = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    0, stack_size, Common::VirtualMemory::Mode::ReadWrite, "debug_print_stack_test");
	if (stack_base == 0) {
		return false;
	}
	bool        returned = false;
	EntryParams params {};
	params.argv[0] = reinterpret_cast<const char*>(&returned);
	RunEntry(reinterpret_cast<uint64_t>(TestDebugPrintCallback), &params, nullptr,
	         reinterpret_cast<void*>(stack_base + stack_size));
	const bool freed = Libs::LibKernel::Memory::FreeGuestMemory(stack_base, stack_size);
	return returned && freed;
}
#endif

bool TestModuleRelocationUsesWritableHostMapping() {
	constexpr uint64_t page_size = 0x4000;
	constexpr uint64_t value     = 0x4b59545950415443;
	const auto         base      = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0, page_size, Common::VirtualMemory::Mode::ReadWrite, "host_only_patch_test");
	if (base == 0) {
		return false;
	}
	Libs::LibKernel::Memory::SetProgramMemoryProtection(base, page_size,
	                                                    Common::VirtualMemory::Mode::Read);

	Libs::LibKernel::Memory::VirtualQueryInfo before {};
	Libs::LibKernel::Memory::VirtualQueryInfo after {};
	const bool                                before_ok =
	    Libs::LibKernel::Memory::KernelVirtualQuery(reinterpret_cast<const void*>(base), 0, &before,
	                                                sizeof(before)) == 0;
	const bool changed  = PatchGuestMemory64(base, value);
	const bool after_ok = Libs::LibKernel::Memory::KernelVirtualQuery(
	                          reinterpret_cast<const void*>(base), 0, &after, sizeof(after)) == 0;
	const bool value_ok = *Common::GuestMemory::Pointer<const uint64_t>(base, sizeof(uint64_t)) == value;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	MEMORY_BASIC_INFORMATION mbi {};
	const bool               host_mode_ok =
	    VirtualQuery(reinterpret_cast<const void*>(base), &mbi, sizeof(mbi)) != 0 &&
	    mbi.Protect == PAGE_READWRITE;
#else
	constexpr bool host_mode_ok = true;
#endif
	const bool freed = Libs::LibKernel::Memory::FreeGuestMemory(base, page_size);

	return before_ok && after_ok && changed && value_ok && host_mode_ok && freed &&
	       before.protection == after.protection;
}
#endif

static uint64_t GetAlignedSize(const Elf64_Phdr* p) {
	return (p->p_align != 0 ? (p->p_memsz + (p->p_align - 1)) & ~(p->p_align - 1) : p->p_memsz);
}

static void DbgDumpSymbols(const std::string& folder, const Elf64_Sym* symbols, uint64_t size,
                           const char* names) {
	auto folder_str = Common::FixDirectorySlash(folder);

	Common::File::CreateDirectories(folder_str);

	Common::File f;
	f.Create(folder_str + "symbols.txt");

	for (auto* sym = symbols;
	     reinterpret_cast<const uint8_t*>(sym) < reinterpret_cast<const uint8_t*>(symbols) + size; sym++) {
		f.Printf("----\n");
		f.Printf("st_name = %" PRIu32 ", %s\n", sym->st_name, names + sym->st_name);
		f.Printf("st_info = 0x%02" PRIx8 "\n", sym->st_info);
		f.Printf("st_other = 0x%02" PRIx8 "\n", sym->st_other);
		f.Printf("st_shndx = 0x%04" PRIx16 "\n", sym->st_shndx);
		f.Printf("st_value = 0x%016" PRIx64 "\n", sym->st_value);
		f.Printf("st_size = %" PRIu64 "\n", sym->st_size);
	}

	f.Close();
}

static void DbgDumpRela(const std::string& folder, const Elf64_Rela* records, uint64_t size,
                        const char* /*names*/, const char* file_name) {
	auto folder_str = Common::FixDirectorySlash(folder);

	Common::File::CreateDirectories(folder_str);

	Common::File f;
	f.Create(folder_str + file_name);

	for (auto* r = records;
	     reinterpret_cast<const uint8_t*>(r) < reinterpret_cast<const uint8_t*>(records) + size; r++) {
		f.Printf("----\n"
		         "r_offset = 0x%016" PRIx64 "\n"
		         "r_info = 0x%016" PRIx64 "\n"
		         "r_addend = %" PRId64 "\n",
		         r->r_offset, r->r_info, r->r_addend);
	}

	f.Close();
}

static Common::VirtualMemory::Mode GetMode(Elf64_Word flags) {
	switch (flags) {
		case PF_R: return Common::VirtualMemory::Mode::Read;
		case PF_W: return Common::VirtualMemory::Mode::Write;
		case PF_R | PF_W: return Common::VirtualMemory::Mode::ReadWrite;
		case PF_X: return Common::VirtualMemory::Mode::Execute;
		case PF_X | PF_R: return Common::VirtualMemory::Mode::ExecuteRead;
		case PF_X | PF_W: return Common::VirtualMemory::Mode::ExecuteWrite;
		case PF_X | PF_W | PF_R: return Common::VirtualMemory::Mode::ExecuteReadWrite;

		default: return Common::VirtualMemory::Mode::NoAccess;
	}
}

struct GuestStackFrame {
	GuestStackFrame* next;
	uintptr_t        return_address;
};

static bool IsReadableRange(uint64_t addr, uint64_t size);

static int WalkGuestStack(uint64_t rbp, uint64_t rsp, void** stack, int capacity) {
	constexpr uintptr_t STACK_SIZE = 1024u * 1024u;
	const uintptr_t     stack_end  = rsp + STACK_SIZE;
	if (stack == nullptr || capacity <= 0 || rsp == 0 || rbp < rsp || stack_end < rsp) {
		return 0;
	}

	auto* frame = reinterpret_cast<GuestStackFrame*>(rbp);

	int depth = 0;
	while (depth < capacity) {
		const auto frame_addr = reinterpret_cast<uintptr_t>(frame);
		if (frame_addr < rsp || frame_addr > stack_end - sizeof(GuestStackFrame) ||
		    !IsReadableRange(frame_addr, sizeof(GuestStackFrame)) ||
		    !RuntimeLinker::IsGuestCodeAddress(frame->return_address)) {
			break;
		}
		stack[depth++] = reinterpret_cast<void*>(frame->return_address);
		if (reinterpret_cast<uintptr_t>(frame->next) <= frame_addr) {
			break;
		}
		frame = frame->next;
	}
	return depth;
}

// Probe diagnostic ranges without raising another fault.
static bool IsReadableRange(uint64_t addr, uint64_t size) {
	if (addr == 0 || size == 0) {
		return false;
	}

	const uint64_t end = addr + size;
	if (end < addr) {
		return false;
	}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uint64_t current = addr;
	while (current < end) {
		MEMORY_BASIC_INFORMATION mbi {};
		if (VirtualQuery(reinterpret_cast<const void*>(current), &mbi, sizeof(mbi)) == 0 ||
		    mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
			return false;
		}
		const auto region_end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
		if (region_end <= current) {
			return false;
		}
		current = std::min(region_end, end);
	}
#elif defined(__APPLE__)
	// Walk the Mach regions covering the range and require read permission. The fatal
	// report dumps memory behind raw register values, and a fault inside the reporter
	// re-enters the signal handler and wedges the reporting thread.
	uint64_t current = addr;
	while (current < end) {
		mach_vm_address_t              region_addr = current;
		mach_vm_size_t                 region_size = 0;
		vm_region_basic_info_data_64_t info {};
		mach_msg_type_number_t         count       = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t                    object_name = MACH_PORT_NULL;
		if (mach_vm_region(mach_task_self(), &region_addr, &region_size, VM_REGION_BASIC_INFO_64,
		                   reinterpret_cast<vm_region_info_t>(&info), &count,
		                   &object_name) != KERN_SUCCESS ||
		    region_addr > current || (info.protection & VM_PROT_READ) == 0) {
			return false;
		}
		current = region_addr + region_size;
	}
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
	const auto page_size = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
	if (page_size == 0) {
		return false;
	}

	for (uint64_t current = addr; current < end;) {
		uint8_t probe = 0;

		iovec local {&probe, sizeof(probe)};
		iovec remote {reinterpret_cast<void*>(current), sizeof(probe)};

		if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) !=
		    static_cast<ssize_t>(sizeof(probe))) {
			return false;
		}

		const uint64_t next = (current & ~(page_size - 1)) + page_size;
		if (next <= current) { // wrapped at the top of the address space
			break;
		}
		current = next;
	}
#else
	(void)end;
#endif
	return true;
}

// SRT walker loads from pages listed after a fault (SrtWalker.h, KYTY_SRT_PROTECTED_LOADS): the
// same backing read the fault path below does, while the page may hold GPU-written bytes (the
// pages the tracker protects against reads); other pages leave the list and are loaded directly.
static uint32_t ReadWalkerBacking(uint64_t address, uint32_t* value) {
	using namespace Libs::Graphics::ShaderRecompiler::IR;
	if (!Libs::LibKernel::Memory::MaybeGpuModifiedPage(address)) {
		return 0;
	}
	const uint32_t synced =
	    WalkStatsEnabled() && Libs::LibKernel::Memory::IsGpuDirtyBufferRange(address, sizeof(*value))
	        ? ProtectedLoadSynced
	        : 0u;
	return (Libs::LibKernel::Memory::TryReadBufferBacking(address, value, sizeof(*value))
	            ? ProtectedLoadValue | ProtectedLoadKeep
	            : ProtectedLoadKeep) |
	       synced;
}

static bool SrtBackingReadsEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_SRT_BACKING_READS");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

// KYTY_FAULT_MINIDUMP (default 1; written on Windows only, see Common::HostException::WriteMinidump):
// an unhandled guest fault also writes kyty-fault-<pid>.dmp in the working directory. The process
// then exits through EXIT, so Windows Error Reporting never sees these faults. Faults the kernel
// cannot deliver (see graphics/host_gpu/guestStacks.h) never reach this handler: only a WER
// LocalDumps dump records them.
static void WriteFaultMinidump(const Common::HostException::ExceptionInfo* info) {
	const char* enabled = std::getenv("KYTY_FAULT_MINIDUMP");
	if (enabled != nullptr && std::atoi(enabled) == 0) {
		return;
	}
	(void)Common::HostException::WriteMinidump(*info);
}

// KYTY_MEMTRACK_PROF: names the profile slot of a guest thread from its pthread name.
static bool MemTrackThreadName(char* name, size_t size) {
	auto self = Libs::LibKernel::PthreadSelfOrNull();
	if (self == nullptr) {
		return false;
	}
	char thread_name[64] = {};
	if (Libs::LibKernel::PthreadGetname(self, thread_name) != 0) {
		std::snprintf(thread_name, sizeof(thread_name), "guest");
	}
	std::snprintf(name, size, "%s", thread_name);
	return true;
}

static bool KytyExceptionHandler(const Common::HostException::ExceptionInfo& exception_info) {
	const auto* info = &exception_info;

	if (info->type == Common::HostException::ExceptionType::IllegalInstruction &&
	    Loader::X64InstructionEmulator::TryEmulate(info->native_context)) {
		Common::DebugCounters::Add(Common::DebugCounters::Counter::EmulatedInstructions);
		return true;
	}

	if (info->type == Common::HostException::ExceptionType::AccessViolation) {
		using CoreAccess = Common::HostException::AccessViolationType;
		using GpuAccess  = Libs::Graphics::PageFaultAccess;
		GpuAccess access;
		switch (info->access_violation_type) {
			case CoreAccess::Read: access = GpuAccess::Read; break;
			case CoreAccess::Write: access = GpuAccess::Write; break;
			case CoreAccess::Execute: access = GpuAccess::Execute; break;
			case CoreAccess::Unknown: return false;
		}
		// KYTY_MEMTRACK_PROF: time spent here per resolved fault, by path.
		namespace Prof        = Libs::Graphics::MemTrackProf;
		const auto prof_start = Prof::Enabled() ? Prof::NowNs() : 0;
		const auto prof_note  = [&](Prof::Fault path) {
			if (prof_start != 0) {
				Prof::NoteFault(path, info->access_violation_vaddr, Prof::NowNs() - prof_start);
			}
		};
		if (prof_start != 0) {
			Prof::BeginFault();
		}
		if (access != GpuAccess::Execute &&
		    Libs::LibKernel::Memory::WaitBackingRemap(info->access_violation_vaddr)) {
			prof_note(Prof::Fault::Remap);
			return true;
		}
		// A guest load of the SRT walker on the GPU thread that hits a tracker-protected page reads
		// the backing (synchronizing only GPU-written bytes it covers) instead of publishing the
		// page, which would wait for the GPU. KYTY_SRT_BACKING_READS=0 disables.
		if (access == GpuAccess::Read && SrtBackingReadsEnabled()) {
			if (const auto length = Libs::Graphics::ShaderRecompiler::IR::SrtWalkerLoadLength(
			        info->exception_address)) {
				uint32_t value = 0;
				if (Libs::LibKernel::Memory::TryReadBufferBacking(
				        Loader::X64InstructionEmulator::LoadBaseR10(info->native_context), &value,
				        sizeof(value))) {
					Loader::X64InstructionEmulator::CompleteLoad(info->native_context, length, value);
					Libs::Graphics::ShaderRecompiler::IR::NoteWalkerFaultRead(true);
					Libs::Graphics::ShaderRecompiler::IR::SetProtectedLoadReader(&ReadWalkerBacking);
					Libs::Graphics::ShaderRecompiler::IR::NoteProtectedLoad(
					    Loader::X64InstructionEmulator::LoadBaseR10(info->native_context));
					prof_note(Prof::Fault::WalkerRead);
					return true;
				}
			}
		}
		if (Libs::LibKernel::Memory::HandleGpuFault(access, info->access_violation_vaddr,
		                                            info->exception_address)) {
			Common::DebugCounters::Add(Common::DebugCounters::Counter::GpuFaults);
			if (Libs::Graphics::ShaderRecompiler::IR::SrtWalkerLoadLength(info->exception_address) != 0) {
				Libs::Graphics::ShaderRecompiler::IR::NoteWalkerFaultRead(false);
			}
			prof_note(access == GpuAccess::Write ? Prof::Fault::Write : Prof::Fault::Read);
			return true;
		}
		// A fault raised while its range was being remapped but handled after: retry it.
		if (access != GpuAccess::Execute &&
		    Libs::LibKernel::Memory::WaitBackingRemap(info->access_violation_vaddr, true)) {
			prof_note(Prof::Fault::Remap);
			return true;
		}
		if (const auto length =
		        Libs::Graphics::ShaderRecompiler::IR::SrtWalkerLoadLength(info->exception_address)) {
			Loader::X64InstructionEmulator::SkipLoad(info->native_context, length);
			prof_note(Prof::Fault::Skip);
			return true;
		}
	}
	ReportUnhandledHostException(exception_info);
}

[[noreturn]] void
ReportUnhandledHostException(const Common::HostException::ExceptionInfo& exception_info) {
	// Report whatever guest context can be read safely before terminating: which guest thread
	// faulted, the register file, the faulting code bytes and the top of its stack.
	const auto* info = &exception_info;
	char thread_name[64] = "(host thread)";
	if (auto self = Libs::LibKernel::PthreadSelfOrNull(); self != nullptr) {
		if (Libs::LibKernel::PthreadGetname(self, thread_name) != 0) {
			std::snprintf(thread_name, sizeof(thread_name), "(unnamed guest thread)");
		}
	}
	// Written with WriteToConsoleAndLog: with file logging std::printf reaches only the console.
	fmt::basic_memory_buffer<char, 2048> report;
	const auto                           out   = std::back_inserter(report);
	const auto                           flush = [&report] {
		Log::WriteToConsoleAndLog(std::string_view(report.data(), report.size()));
		report.clear();
	};
	fmt::format_to(out, "--- Guest fault context ---\nthread: {}, pc 0x{:016x}, access {} at 0x{:016x}\n",
	               thread_name, info->exception_address, static_cast<unsigned>(info->access_violation_type),
	               info->access_violation_vaddr);
	fmt::format_to(out,
	               "rax={:016x} rbx={:016x} rcx={:016x} rdx={:016x}\n"
	               "rsi={:016x} rdi={:016x} rbp={:016x} rsp={:016x}\n"
	               "r8 ={:016x} r9 ={:016x} r10={:016x} r11={:016x}\n"
	               "r12={:016x} r13={:016x} r14={:016x} r15={:016x}\n",
	               info->rax, info->rbx, info->rcx, info->rdx, info->rsi, info->rdi, info->rbp,
	               info->rsp, info->r8, info->r9, info->r10, info->r11, info->r12, info->r13,
	               info->r14, info->r15);
	flush();
	if (IsReadableRange(info->exception_address - 48, 96)) {
		const auto* code = reinterpret_cast<const uint8_t*>(info->exception_address - 48);
		fmt::format_to(out, "code (pc-48 .. pc+48, fault at byte 48):");
		for (int i = 0; i < 96; i++) {
			fmt::format_to(out, "{}{:02x}", (i % 16 == 0) ? "\n " : " ", code[i]);
		}
		report.push_back('\n');
	}
	if (IsReadableRange(info->rsp, 32 * sizeof(uint64_t))) {
		const auto* stack = reinterpret_cast<const uint64_t*>(info->rsp);
		fmt::format_to(out, "stack:");
		for (int i = 0; i < 32; i++) {
			fmt::format_to(out, "{} {:016x}", (i % 4 == 0) ? "\n " : "", stack[i]);
		}
		report.push_back('\n');
	}
	flush();
	const auto dump = [&](const char* title, uint64_t start, uint64_t size) {
		const auto* bytes = reinterpret_cast<const uint8_t*>(start);
		fmt::format_to(out, "{}", title);
		for (uint64_t i = 0; i < size; i++) {
			fmt::format_to(out, "{}{:02x}", (i % 16 == 0) ? "\n " : " ", bytes[i]);
		}
		report.push_back('\n');
	};
	// The faulting instruction is usually deep in its function: the bytes before it hold the
	// prologue, which shows how the loop's base and count registers were loaded.
	constexpr uint64_t PrologueBytes = 0x300;
	if (IsReadableRange(info->exception_address - PrologueBytes, PrologueBytes + 64)) {
		dump("prologue (pc-0x300 .. pc+0x40):", info->exception_address - PrologueBytes,
		     PrologueBytes + 64);
	}
	flush();
	// The guest keeps frame pointers, so the chain names callers beyond the stack window. The
	// bytes just before a return address hold the call, which names the caller without the binary.
	uint64_t callers[16 + 32];
	size_t   caller_count = 0;
	for (uint64_t frame = info->rbp, depth = 0; depth < 16; depth++) {
		if (frame == 0 || (frame & 7) != 0 || !IsReadableRange(frame, 16)) {
			break;
		}
		const auto* words = reinterpret_cast<const uint64_t*>(frame);
		fmt::format_to(out, "{}{:016x} (frame {:016x})",
		               depth == 0 ? "frames:\n " : (depth % 2 == 0 ? "\n " : " "), words[1], frame);
		callers[caller_count++] = words[1];
		if (words[0] <= frame) {
			break;
		}
		frame = words[0];
	}
	if (caller_count != 0) {
		report.push_back('\n');
	}
	if (IsReadableRange(info->rsp, 32 * sizeof(uint64_t))) {
		const auto* stack = reinterpret_cast<const uint64_t*>(info->rsp);
		for (int i = 0; i < 32; i++) {
			callers[caller_count++] = stack[i];
		}
	}
	constexpr uint64_t CallerBytes = 64;
	constexpr uint64_t CallerReach = 0x100000;
	uint64_t           caller_starts[8];
	size_t             caller_windows = 0;
	for (size_t c = 0; c < caller_count && caller_windows < std::size(caller_starts); c++) {
		const uint64_t value = callers[c];
		if (value < CallerBytes || value + CallerReach < info->exception_address ||
		    value >= info->exception_address + CallerReach) {
			continue;
		}
		const uint64_t start   = value - CallerBytes;
		bool           covered = false;
		for (size_t w = 0; w < caller_windows; w++) {
			covered |= start < caller_starts[w] + CallerBytes && value > caller_starts[w];
		}
		if (covered || !IsReadableRange(start, CallerBytes)) {
			continue;
		}
		caller_starts[caller_windows++] = start;
		dump(fmt::format("caller (return {:016x}, code {:016x}):", value, start).c_str(), start,
		     CallerBytes);
	}
	flush();
	// The faulting pointer often lands in a hole, but the container, its counts and the base of
	// the array it walks are usually reachable through the other registers (rsp is the stack).
	{
		const uint64_t     values[] = {info->rax, info->rbx, info->rcx, info->rdx, info->rsi,
		                               info->rdi, info->rbp, info->r8,  info->r9,  info->r10,
		                               info->r11, info->r12, info->r13, info->r14, info->r15};
		const char* const  names[]  = {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "r8",
		                               "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
		constexpr uint64_t RegisterWindow = 0x100;
		uint64_t           dumped[std::size(values)];
		size_t             dumped_count = 0;
		for (size_t r = 0; r < std::size(values); r++) {
			const uint64_t start = values[r] & ~uint64_t {0xf};
			if (values[r] < 0x10000 || std::find(dumped, dumped + dumped_count, start) != dumped + dumped_count ||
			    !IsReadableRange(start, RegisterWindow)) {
				continue;
			}
			dumped[dumped_count++] = start;
			dump(fmt::format("mem {} ({:016x}):", names[r], start).c_str(), start, RegisterWindow);
			flush();
		}
	}
	Libs::Graphics::GuestStacks::Describe(info->rsp);
	Libs::Graphics::CmdRecord::Describe();
	{
		const uint64_t values[] = {info->access_violation_vaddr, info->rax, info->rbx, info->rcx, info->rdx,
		                           info->rsi, info->rdi, info->rbp, info->r8, info->r9, info->r10,
		                           info->r11, info->r12, info->r13, info->r14, info->r15};
		Libs::Graphics::DescribeImportFault(values, sizeof(values) / sizeof(values[0]));
	}
	if (info->type == Common::HostException::ExceptionType::AccessViolation) {
		uint64_t nearest_begin = 0;
		uint64_t nearest_end   = 0;
		if (Libs::LibKernel::Memory::DescribeNearestGpuMapping(info->access_violation_vaddr,
		                                                     &nearest_begin, &nearest_end)) {
			fmt::format_to(out, "nearest guest mapping: [0x{:016x} .. 0x{:016x})\n", nearest_begin,
			               nearest_end);
		} else {
			fmt::format_to(out, "nearest guest mapping: (none known)\n");
		}
		flush();
	}
	std::fflush(stdout);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	// Host call stack from the faulting context (unwind data only, no symbols): identifies
	// the emulator code that called into a driver or system DLL that faulted.
	if (info->native_context != nullptr) {
		CONTEXT context = *static_cast<const CONTEXT*>(info->native_context);
		fmt::format_to(out, "host backtrace:\n");
		for (int frame = 0; frame < 48 && context.Rip != 0; frame++) {
			HMODULE module = nullptr;
			char    path[MAX_PATH] = "?";
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
			                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			                       reinterpret_cast<LPCSTR>(context.Rip), &module) &&
			    GetModuleFileNameA(module, path, MAX_PATH) != 0) {
				const char* name = std::strrchr(path, '\\');
				fmt::format_to(out, "  #{:02} {}+0x{:x}\n", frame, name != nullptr ? name + 1 : path,
				               static_cast<uint64_t>(context.Rip - reinterpret_cast<uint64_t>(module)));
			} else {
				fmt::format_to(out, "  #{:02} 0x{:016x}\n", frame, static_cast<uint64_t>(context.Rip));
			}
			DWORD64 image_base = 0;
			auto*   entry      = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
			if (entry == nullptr) {
				// Leaf function: the return address is on top of the stack.
				if (!IsReadableRange(context.Rsp, sizeof(uint64_t))) break;
				context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
				context.Rsp += sizeof(uint64_t);
				continue;
			}
			void*   handler_data = nullptr;
			DWORD64 frame_base   = 0;
			RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, entry, &context,
			                 &handler_data, &frame_base, nullptr);
		}
		flush();
	}
#endif
	WriteFaultMinidump(info);
	EXIT("Unhandled host exception: type=%u code=%u pc=0x%016" PRIx64
	     " access=%u address=0x%016" PRIx64 "\n",
	     static_cast<unsigned>(info->type), info->native_code, info->exception_address,
	     static_cast<unsigned>(info->access_violation_type), info->access_violation_vaddr);
}

static void EncodeId64(uint16_t in_id, std::string* out_id) {
	static const char* str = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
	if (in_id < 0x40u) {
		*out_id += str[in_id];
	} else {
		if (in_id < 0x1000u) {
			*out_id += str[static_cast<uint16_t>(in_id >> 6u) & 0x3fu];
			*out_id += str[in_id & 0x3fu];
		} else {
			*out_id += str[static_cast<uint16_t>(in_id >> 12u) & 0x3fu];
			*out_id += str[static_cast<uint16_t>(in_id >> 6u) & 0x3fu];
			*out_id += str[in_id & 0x3fu];
		}
	}
}

template <class T>
static void GetDynValue(Elf64* elf, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = dyn->d_un.d_val;
	}
}

template <class T>
static void GetDynValues(Elf64* elf, T* out, Elf64_Sxword tag) {
	for (const auto* dyn: elf->GetDynList(tag)) {
		out->push_back(dyn->d_un.d_val);
	}
}

template <class T>
static void GetDynPtr(Elf64* elf, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = dyn->d_un.d_ptr;
	}
}

static void KYTY_SYSV_ABI ProgramExitHandler() {
	Common::Singleton<RuntimeLinker>::Instance()->StopAllModules();

	LOGF("exit!!!\n");
}

template <class T>
static void GetDynModules(Elf64* elf, T* out, const char* names, Elf64_Sxword tag) {
	std::vector<uint64_t> needed_modules;
	GetDynValues(elf, &needed_modules, tag);
	for (auto need: needed_modules) {
		ModuleId id {};
		EncodeId64(static_cast<uint16_t>((need >> 48u) & 0xffffu), &id.id);
		id.version_major = static_cast<int>((need >> 40u) & 0xffu);
		id.version_minor = static_cast<int>((need >> 32u) & 0xffu);
		id.name = names + (need & 0xffffffff);
		out->push_back(id);
	}
}

template <class T>
static void GetDynLibs(Elf64* elf, T* out, const char* names, Elf64_Sxword tag) {
	std::vector<uint64_t> needed_modules;
	GetDynValues(elf, &needed_modules, tag);
	for (auto need: needed_modules) {
		LibraryId id {};
		EncodeId64(static_cast<uint16_t>((need >> 48u) & 0xffffu), &id.id);
		id.version = static_cast<int>((need >> 32u) & 0xffffu);
		id.name = names + (need & 0xffffffff);
		out->push_back(id);
	}
}

static RelocationInfo GetRelocationInfo(const Elf64_Rela* r, Program* program, bool want_provider=false) {
	KYTY_PROFILER_FUNCTION();

	RelocationInfo ret;
	// SymbolRecord   sr {};

	auto         type    = r->GetType();
	auto         symbol  = r->GetSymbol();
	Elf64_Sxword addend  = r->r_addend;
	auto*        symbols = program->dynamic_info->symbol_table;
	auto*        names   = program->dynamic_info->str_table;
	ret.base_vaddr       = program->base_vaddr;
	ret.vaddr            = ret.base_vaddr + r->r_offset;
	ret.bind_self        = false;

	switch (type) {
		case R_X86_64_GLOB_DAT:
		case R_X86_64_JUMP_SLOT: addend = 0; [[fallthrough]];
		case R_X86_64_64: {
			auto         sym          = symbols[symbol];
			auto         bind         = sym.GetBind();
			auto         sym_type     = sym.GetType();
			uint64_t     symbol_vaddr = 0;
			SymbolRecord sr {};
			switch (sym_type) {
				case STT_NOTYPE: ret.type = SymbolType::NoType; break;
				case STT_FUNC: ret.type = SymbolType::Func; break;
				case STT_OBJECT: ret.type = SymbolType::Object; break;
				default: EXIT("unknown symbol type: %d\n", (int)sym_type);
			}
			switch (bind) {
				case STB_LOCAL:
					symbol_vaddr = ret.base_vaddr + sym.st_value;
					ret.bind     = BindType::Local;
					break;
				case STB_GLOBAL: ret.bind = BindType::Global; [[fallthrough]];
				case STB_WEAK: {
					ret.bind = (ret.bind == BindType::Unknown ? BindType::Weak : ret.bind);
					ret.name = names + sym.st_name;
					program->rt->Resolve(ret.name, ret.type, program, &sr, &ret.bind_self, want_provider ? &ret.provider : nullptr);
					symbol_vaddr = sr.vaddr;
				} break;
				default: EXIT("unknown bind: %d\n", (int)bind);
			}
			ret.resolved = (symbol_vaddr != 0);
			ret.value    = (ret.resolved ? symbol_vaddr + addend : 0);
			ret.name     = sr.name;
			ret.versioned_name = sr.versioned_name;
			ret.dbg_name = sr.dbg_name;
 ret.host = bind != STB_LOCAL && sr.host;
 ret.hle_adapter = sr.hle_adapter;
 ret.hle_signature = sr.hle_signature;
 ret.hle_object_type = sr.hle_object_type;
#if defined(KYTY_FEX_GUEST)
 EXIT_IF(ret.resolved && ret.host && ret.type != SymbolType::Object && addend != 0);
#endif
		} break;
		case R_X86_64_RELATIVE:
			ret.value    = ret.base_vaddr + addend;
			ret.resolved = true;
			break;
		case R_X86_64_DTPMOD64:
			#if defined(KYTY_FEX_GUEST)
 ret.value=static_cast<uint64_t>(program->unique_id);
#else
 ret.value=Common::GuestMemory::base!=0 ? static_cast<uint64_t>(program->unique_id) : reinterpret_cast<uint64_t>(program);
#endif
			ret.resolved = true;
			ret.type     = SymbolType::TlsModule;
			ret.bind     = BindType::Local;
			ret.dbg_name = Common::PathToString(program->file_name);
			break;
		default: EXIT("unknown type: %d\n", (int)type);
	}

	return ret;
}

// The 8-byte relocation target lies inside the module image.
static bool RelocationTargetInImage(const Program* program, uint64_t vaddr) {
	return program->base_size >= sizeof(uint64_t) && vaddr >= program->base_vaddr &&
	       vaddr - program->base_vaddr <= program->base_size - sizeof(uint64_t);
}

static bool RelocateRecord(uint32_t index, const Elf64_Rela* r, Program* program, bool jmprela_table, const char** runtime_error=nullptr) {
	KYTY_PROFILER_FUNCTION();

	// A no-op; report it as done so it is not stubbed and patched at base_vaddr + r_offset.
	if (r->GetType() == R_X86_64_NONE) {
		return true;
	}

	const auto ri      = GetRelocationInfo(r, program, runtime_error != nullptr);
	auto       value   = ri.value;
	bool       stubbed = false;
	if (!ri.resolved) {
		const bool weak = ri.bind == BindType::Weak || !program->fail_if_global_not_resolved;
		if (!weak) {
			LOGF("Stubbed: %s\n",
			     fmt::format("[{:016x}] <- {:016x}, {}, {}, {}, {}", ri.vaddr, ri.value, ri.name,
			                 magic_enum::enum_name(ri.type), magic_enum::enum_name(ri.bind),
			                 ri.dbg_name).c_str());
		}
		if (ri.type == SymbolType::Object) {
			value = g_invalid_memory;
		} else {
			value   = RegisterStubbedImport(index, program, ri,runtime_error!=nullptr);
			stubbed = true;
		}
	}

#if defined(KYTY_FEX_GUEST)
 if (ri.resolved && ri.host && ri.type==SymbolType::Object) {
  SymbolRecord object {};
  object.dbg_name=ri.dbg_name; object.hle_object_type=ri.hle_object_type;
  const int64_t addend=r->GetType()==R_X86_64_64 ? r->r_addend : 0;
  object.vaddr=ri.value-static_cast<uint64_t>(addend);
  const char* error=nullptr;
  value=RuntimeLinker::ProjectHostObject(object,addend,&error);
  if(error && runtime_error) { *runtime_error=error; return false; }
  if (error != nullptr) EXIT("HLE object refused: %s (%s)\n",error,ri.dbg_name.c_str());
 } else if (ri.resolved && ri.host && ri.type != SymbolType::Object) {
  value=FexGuest::AddImportThunk(ri.value,ri.hle_adapter,ri.versioned_name,ri.dbg_name,ri.hle_signature);
  if(!value && runtime_error) { *runtime_error="BOOT_MODULE_HLE_BINDING"; return false; }
  EXIT_IF(value==0);
 }
#endif
 // The boot preflight cannot see S: S+A of an external absolute relocation must stay inside the module that exports S.
 if(runtime_error && ri.resolved && !ri.host && r->GetType()==R_X86_64_64 && r->r_addend && ri.bind!=BindType::Local) {
  const auto* provider=ri.provider.provider==ResolveProvider::Program ? program->rt->FindProgramById(ri.provider.program_id) : nullptr;
  const auto inside=[&](uint64_t a) { return provider && a>=provider->base_vaddr && a-provider->base_vaddr<provider->mapped_size; };
  if(!inside(ri.value-static_cast<uint64_t>(r->r_addend)) || !inside(value)) { *runtime_error="BOOT_MODULE_RELOCATION_ADDEND"; return false; }
 }
 if(runtime_error && (!value || !Common::GuestMemory::Valid(value,1) || !Common::GuestMemory::Valid(ri.vaddr,8))) {
  *runtime_error="BOOT_MODULE_RELOCATION_ADDRESS";
  return false;
 }
	// The target comes from the file: never write outside the module image.
	if (!RelocationTargetInImage(program, ri.vaddr)) {
		EXIT("relocation target 0x%016" PRIx64 " outside module image [0x%016" PRIx64 ", +0x%" PRIx64
		     "): %s\n",
		     ri.vaddr, program->base_vaddr, program->base_size,
		     Common::PathToString(program->file_name).c_str());
	}
	const bool patched = PatchGuestMemory64(ri.vaddr, value);
	if (patched && !ri.resolved) {
		// Unresolved objects point at no-access memory, so the first read faults far from here.
		// This line names the missing data export.
		LOGF("Relocate: unresolved %s import patched to %s [%u] [%016" PRIx64 "] <- %016" PRIx64
		     ", %s, %s, %s, %s\n",
		     jmprela_table ? "PLT" : "non-PLT", stubbed ? "stub" : "invalid memory", index,
		     ri.vaddr, value, ri.name.c_str(), magic_enum::enum_name(ri.type),
		     magic_enum::enum_name(ri.bind), Common::PathToString(program->file_name).c_str());
	}
	if (patched && !stubbed && (ri.bind == BindType::Global || ri.bind == BindType::Weak)) {
		// A module loaded later can export what an earlier relocation pass stubbed.
		for (const auto& record: g_stubbed_imports) {
			if (record.patch_vaddr == ri.vaddr) {
				LOGF("Relocate: stubbed import re-bound [%016" PRIx64 "] <- %016" PRIx64 ", %s, %s\n",
				     ri.vaddr, value, record.name.c_str(), ri.dbg_name.c_str());
				break;
			}
		}
	}

	if (program->dbg_print_reloc && patched && !ri.bind_self &&
	    (ri.bind == BindType::Global || ri.bind == BindType::Weak ||
	     ri.type == SymbolType::TlsModule)) {
		LOGF("Relocate: %s\n",
		     fmt::format("[{:016x}] <- {:016x}, {}, {}, {}, {}", ri.vaddr, ri.value, ri.name,
		                 magic_enum::enum_name(ri.type), magic_enum::enum_name(ri.bind),
		                 ri.dbg_name).c_str());
	}
	return ri.resolved;
}

#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
bool TestRelocationSkipsNoneEntries() {
	constexpr uint64_t sentinel = 0x4b59545950415443;
	uint64_t           words[2] = {sentinel, sentinel};

	Program program;
	program.base_vaddr   = reinterpret_cast<uint64_t>(words);
	program.base_size    = sizeof(words);
	program.dynamic_info = std::make_unique<DynamicInfo>();
	Elf64_Rela none {};
	Elf64_Rela relative {.r_offset = 8, .r_info = R_X86_64_RELATIVE, .r_addend = 0x40};

	const bool none_done     = RelocateRecord(0, &none, &program, false);
	const bool relative_done = RelocateRecord(1, &relative, &program, false);
	return none_done && relative_done && words[0] == sentinel &&
	       words[1] == program.base_vaddr + 0x40;
}

bool TestRelocationTargetBounds() {
	Program program;
	program.base_vaddr = 0x10000;
	program.base_size  = 0x20;
	const bool inside  = RelocationTargetInImage(&program, 0x10000) &&
	                    RelocationTargetInImage(&program, 0x10018);
	const bool outside = !RelocationTargetInImage(&program, 0xfff8) &&
	                     !RelocationTargetInImage(&program, 0x10019) &&
	                     !RelocationTargetInImage(&program, 0x10020) &&
	                     !RelocationTargetInImage(&program, UINT64_MAX);
	program.base_size  = 4;
	return inside && outside && !RelocationTargetInImage(&program, 0x10000);
}
#endif

static void ForEachRelocation(Program* program, auto&& func) {
	const auto& info = *program->dynamic_info;
	for (uint32_t i = 0; i < info.rela_table_total_size / sizeof(Elf64_Rela); ++i) {
		func(info.rela_table + i, i, false);
	}
	for (uint32_t i = 0; i < info.jmprela_table_size / sizeof(Elf64_Rela); ++i) {
		func(info.jmprela_table + i, i, true);
	}
}

// Guest code reads its TCB from fs:[0], which the host owns, so PatchGuestCode rewrites those reads
// to gs:[TcbGsOffset()]. On Linux the gs base is the TCB, whose first qword points to itself;
// Windows (TEB TLS slots) and macOS (TSD slots) hold the TCB in a host slot at that offset.
// x86-64 hosts only: elsewhere guest code runs through FEX, which keeps the guest's fs:[0] reads
// and points each guest thread's FS at its own TCB, so the host just remembers that TCB.
struct TlsBlock {
	uint8_t* ptr  = nullptr;
	uint64_t size = 0;
};

struct Tcb {
	Tcb*                   self;
	std::vector<TlsBlock>* dtv; // indexed by ThreadLocalStorage::index
};

#if defined(__x86_64__) || defined(_M_X64)
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
// Allocated before main: host libraries loaded later can use up the slots at a fixed TEB offset.
static const DWORD g_tcb_slot = TlsAlloc();

static uint32_t TcbGsOffset() {
	return 0x1480 + 8 * g_tcb_slot;
}

void RuntimeLinker::SetThreadTcb(void* tcb) {
	EXIT_IF(g_tcb_slot >= 64); // later slots are not at a fixed TEB offset
	EXIT_IF(TlsSetValue(g_tcb_slot, tcb) == 0);
}
#elif defined(__APPLE__)
static pthread_key_t TcbKey() {
	static const pthread_key_t key = [] {
		pthread_key_t k {};
		EXIT_IF(pthread_key_create(&k, nullptr) != 0);
		return k;
	}();
	return key;
}

static uint32_t TcbGsOffset() {
	return 8 * TcbKey();
}

void RuntimeLinker::SetThreadTcb(void* tcb) {
	EXIT_IF(pthread_setspecific(TcbKey(), tcb) != 0);
}
#else
static uint32_t TcbGsOffset() {
	return 0;
}

void RuntimeLinker::SetThreadTcb(void* tcb) {
	EXIT_IF(syscall(SYS_arch_prctl, ARCH_SET_GS, tcb) != 0);
}
#endif

void* RuntimeLinker::GetThreadTcb() {
	void* tcb = nullptr;
	asm volatile("movq %%gs:(%1), %0" : "=r"(tcb) : "r"(static_cast<uint64_t>(TcbGsOffset())));
	return tcb;
}
#else
static thread_local void* g_thread_tcb = nullptr;

void RuntimeLinker::SetThreadTcb(void* tcb) {
	g_thread_tcb = tcb;
}

void* RuntimeLinker::GetThreadTcb() {
	return g_thread_tcb;
}
#endif

// Blocks and the TCB are guest addresses; under the FEX bias the host writes them through HostAddress.
static TlsBlock AllocateTlsBlock(const ThreadLocalStorage& tls, uint64_t size, [[maybe_unused]] bool includes_tcb = false) {
	auto* ptr = reinterpret_cast<uint8_t*>(Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    0, size, Common::VirtualMemory::Mode::ReadWrite, "thread_local_storage"));
	EXIT_IF(ptr == nullptr);
#if defined(KYTY_FEX_GUEST)
	FexGuest::RetainThreadTls(reinterpret_cast<uint64_t>(ptr), size, includes_tcb);
#endif
	auto* host = Common::GuestMemory::Pointer<uint8_t>(reinterpret_cast<uint64_t>(ptr), size);
	if (tls.init_size != 0) {
		std::memcpy(host, Common::GuestMemory::Pointer<const uint8_t>(tls.image_vaddr, tls.init_size), tls.init_size);
	}
	std::memset(host + tls.init_size, 0, size - tls.init_size);
	return {ptr, size};
}

static Tcb* HostTcb(void* tcb) {
	return Common::GuestMemory::Pointer<Tcb>(reinterpret_cast<uint64_t>(tcb), sizeof(Tcb));
}

#if defined(KYTY_FEX_GUEST)
// The guest may write its TCB. Keep the host allocation table outside guest memory.
static thread_local std::vector<TlsBlock> g_fex_dtv;
#endif

static std::vector<TlsBlock>& ThreadDtv() {
#if defined(KYTY_FEX_GUEST)
	return g_fex_dtv;
#else
	return *HostTcb(RuntimeLinker::GetThreadTcb())->dtv;
#endif
}

void RuntimeLinker::CreateThreadTls() {
	constexpr uint64_t TCB_SIZE = 0x40;
#if defined(KYTY_FEX_GUEST)
	if (GetThreadTcb() != nullptr) {
		return; // FexThreadTls already created this thread's TCB
	}
#endif

	const auto tls =
	    g_tls_main_program != nullptr ? g_tls_main_program->tls : ThreadLocalStorage {};
	const auto block = AllocateTlsBlock(tls, tls.image_size + TCB_SIZE, true);
	auto*      tcb   = reinterpret_cast<Tcb*>(block.ptr + tls.image_size);
	HostTcb(tcb)->self = tcb;
#if defined(KYTY_FEX_GUEST)
	EXIT_IF(!g_fex_dtv.empty());
	g_fex_dtv.push_back(block);
#else
	HostTcb(tcb)->dtv = new std::vector<TlsBlock> {block};
#endif
	SetThreadTcb(tcb);
}

void RuntimeLinker::DeleteThreadTls() {
#if defined(KYTY_FEX_GUEST)
	if (GetThreadTcb() == nullptr) {
		return;
	}
#if defined(KYTY_FEX_GUEST)
	// A stop request is diagnostic, not a free barrier; the unconditional return protects TLS.
	if (FexGuest::DeferredTlsPinned(Common::Thread::GetThreadIdUnique())) {
		FexGuest::RequestStop("CXA_TLS_LIFETIME_PINNED");
		return;
	}
#endif
#endif
	auto& dtv = ThreadDtv();
	for (const auto& block: dtv) {
		if (block.ptr == nullptr) {
			continue;
		}
		const auto address = reinterpret_cast<uint64_t>(block.ptr);
#if defined(KYTY_FEX_GUEST)
		EXIT_IF(!FexGuest::ReleaseThreadTls(address, block.size, Libs::LibKernel::Memory::FreeGuestMemory));
#else
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(address, block.size));
#endif
	}
#if defined(KYTY_FEX_GUEST)
	dtv.clear();
	SetThreadTcb(nullptr);
#else
	delete &dtv;
#endif
}

#if defined(KYTY_FEX_GUEST)
// FS base of a new FEX guest thread: its TCB, created on first use.
uint64_t RuntimeLinker::FexThreadTls() {
	if (g_tls_main_program == nullptr) {
		return 0;
	}
	if (GetThreadTcb() == nullptr) {
		CreateThreadTls();
	}
	return reinterpret_cast<uint64_t>(GetThreadTcb());
}

void RuntimeLinker::DeleteTlss(int thread_id) {
	// A stop request is diagnostic, not a free barrier; the unconditional return protects TLS.
	if (thread_id != Common::Thread::GetThreadIdUnique()) {
		FexGuest::RequestStop("GUEST_TLS_REMOTE_DELETE_UNQUALIFIED");
		return;
	}
	DeleteThreadTls();
}
#endif

uint8_t* RuntimeLinker::TlsGetAddr(Program* program) {
	auto&      dtv   = ThreadDtv();
	const auto index = program->tls.index;
	if (index >= dtv.size()) {
		dtv.resize(index + 1);
	}
	if (dtv[index].ptr == nullptr) {
		dtv[index] = AllocateTlsBlock(program->tls, program->tls.image_size);
	}
	return dtv[index].ptr;
}

static bool PatchStackGuardAccess(uint8_t* ptr) {
	constexpr uint8_t STACK_GUARD_OPERAND[] = {0x25, 0x28, 0x00, 0x00, 0x00};
	if (ptr[0] != 0x64 || (ptr[1] & 0xfbu) != 0x48 || (ptr[3] & 0xc7u) != 0x04 ||
	    memcmp(ptr + 4, STACK_GUARD_OPERAND, sizeof(STACK_GUARD_OPERAND)) != 0) {
		return false;
	}
	constexpr uint8_t MOV_LOAD = 0x8b;
	constexpr uint8_t SUB_LOAD = 0x2b;
	constexpr uint8_t XOR_LOAD = 0x33;
	constexpr uint8_t CMP_LOAD = 0x3b;
	const uint8_t     opcode   = ptr[2];
	if (opcode != MOV_LOAD && opcode != SUB_LOAD && opcode != XOR_LOAD && opcode != CMP_LOAD) {
		return false;
	}
	const uint8_t rex           = 0x48u | ((ptr[1] >> 2u) & 1u);
	const uint8_t reg           = (ptr[3] >> 3u) & 7u;
	const uint8_t immediate     = opcode == MOV_LOAD ? 0xc7u : 0x81u;
	const uint8_t extension     = opcode == MOV_LOAD ? 0u : opcode & 0x38u;
	const uint8_t modrm         = 0xc0u | extension | reg;
	const uint8_t zero_access[] = {rex, immediate, modrm, 0, 0, 0, 0, 0x66, 0x90};
	std::memcpy(ptr, zero_access, sizeof(zero_access));
	return true;
}

void RuntimeLinker::PatchGuestCode(uint64_t address, uint64_t size) {
	if (size >= 12) {
		// Replace guest stack-canary/errno stores through fs:[0x28] with nops.
		// Windows x64 cannot host guest FS directly, and an unpatched shared-library access faults
		// at address 0x28.
		const uint8_t fs_store_pattern[8] = {0x64, 0xc7, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00};
		auto*         start_ptr           = reinterpret_cast<uint8_t*>(address);
		auto*         end_ptr             = start_ptr + size - 12;

		for (auto* ptr = start_ptr; ptr <= end_ptr; ptr++) {
			if (memcmp(ptr, fs_store_pattern, sizeof(fs_store_pattern)) == 0) {
				LOGF("Patch fs:[0x28] store at addr: [%016" PRIx64 "]\n",
				     reinterpret_cast<uint64_t>(ptr));
				if (ptr + 16 < start_ptr + size && ptr[12] == 0xcd && ptr[13] == 0x45 &&
				    ptr[14] == 0x90 && ptr[15] == 0x0f && ptr[16] == 0x0b) {
					ptr[0] = 0x5d; // pop rbp
					ptr[1] = 0xc3; // ret
					std::memset(ptr + 2, 0x90, 15);
				} else {
					std::memset(ptr, 0x90, 12);
				}
			}
		}
	}

#if defined(__x86_64__) || defined(_M_X64)
	// mov r64, qword ptr fs:[0] -> mov r64, qword ptr gs:[TcbGsOffset()]
	const uint32_t offset  = TcbGsOffset();
	auto*          end_ptr = reinterpret_cast<uint8_t*>(address + size);
	for (auto* ptr = reinterpret_cast<uint8_t*>(address); ptr + 9 <= end_ptr; ptr++) {
		if (ptr[0] == 0x64 && (ptr[1] & 0xfbu) == 0x48 && ptr[2] == 0x8b &&
		    (ptr[3] & 0xc7u) == 0x04 && ptr[4] == 0x25 &&
		    (ptr[5] | ptr[6] | ptr[7] | ptr[8]) == 0) {
			ptr[0] = 0x65;
			std::memcpy(ptr + 5, &offset, sizeof(offset));
			ptr += 8;
		} else if (PatchStackGuardAccess(ptr)) {
			ptr += 8;
		}
	}
#endif
}

uint64_t RuntimeLinker::GetEntry() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		if (p->elf != nullptr && !p->elf->IsShared()) {
			return p->elf->GetEntry() + p->base_vaddr;
		}
	}
	return 0;
}

uint64_t RuntimeLinker::GetProcParam() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		if (p->elf != nullptr && !p->elf->IsShared()) {
			return p->proc_param_vaddr;
		}
	}
	return 0;
}

void RuntimeLinker::DbgDump(const std::string& folder) {
	KYTY_PROFILER_FUNCTION();

	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		auto folder_str = Common::FixDirectorySlash(folder);
		folder_str += Common::FilenameWithoutDirectory(Common::PathToGenericString(p->file_name));

		EXIT_IF(p->elf == nullptr);

		p->elf->DbgDump(folder_str);

		if (p->dynamic_info != nullptr) {
			EXIT_NOT_IMPLEMENTED(p->dynamic_info->symbol_table_entry_size != 0 &&
			                     p->dynamic_info->symbol_table_entry_size != sizeof(Elf64_Sym));
			EXIT_NOT_IMPLEMENTED(p->dynamic_info->rela_table_entry_size != 0 &&
			                     p->dynamic_info->rela_table_entry_size != sizeof(Elf64_Rela));
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->jmprela_table == nullptr);
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->rela_table == nullptr);
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->symbol_table == nullptr);

			if (p->dynamic_info->symbol_table != nullptr) {
				DbgDumpSymbols(folder_str, p->dynamic_info->symbol_table,
				               p->dynamic_info->symbol_table_total_size,
				               p->dynamic_info->str_table);
			}
			if (p->dynamic_info->jmprela_table != nullptr) {
				DbgDumpRela(folder_str, p->dynamic_info->jmprela_table,
				            p->dynamic_info->jmprela_table_size, p->dynamic_info->str_table,
				            "jmprela_table.txt");
			}
			if (p->dynamic_info->rela_table != nullptr) {
				DbgDumpRela(folder_str, p->dynamic_info->rela_table,
				            p->dynamic_info->rela_table_total_size, p->dynamic_info->str_table,
				            "rela_table.txt");
			}
		}

		if (p->export_symbols != nullptr) {
			p->export_symbols->DbgDump(folder_str, "export_symbols.txt");
		}
		if (p->import_symbols != nullptr) {
			p->import_symbols->DbgDump(folder_str, "import_symbols.txt");
		}
	}
}

void RuntimeLinker::RelocateAll() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		Relocate(p);
	}
}

void RuntimeLinker::RelocateProgram(Program* program) {
	Common::LockGuard lock(m_mutex);

	EXIT_IF(program == nullptr);
	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	RelocateAll();
	if (!GamePatch::ApplyPending(program)) {
		EXIT("Failed to apply pending game cheat\n");
	}
}

void RuntimeLinker::UnloadProgram(Program* program) {
#if defined(KYTY_FEX_GUEST)
 bool runtime_owned=false;
#endif
 {
 Common::LockGuard lock(m_mutex);
#if defined(KYTY_FEX_GUEST)
 runtime_owned=HasProcessRuntime();
 if(!runtime_owned) {
#endif

	auto it = std::find(m_programs.begin(), m_programs.end(), program);
	EXIT_IF(it == m_programs.end());
	m_programs.erase(it);
	m_programs_generation.fetch_add(1, std::memory_order_acq_rel);
	// The stdio slots and fflush point into the module that is about to be unmapped.
	Libs::LibcStdio::ResetGuestLibc(program);

	for (auto* importer: m_programs) {
		const auto& info = *importer->dynamic_info;
		const auto rela_count =
		    static_cast<uint32_t>(info.rela_table_total_size / sizeof(Elf64_Rela));
		ForEachRelocation(importer, [&](const Elf64_Rela* r, uint32_t index, bool jmprela) {
			const auto bit_index = (jmprela ? rela_count : 0) + index;
			auto&      bits      = importer->rela_bits[bit_index >> 3u];
			const auto mask      = 1u << (bit_index & 7u);
			const auto type      = r->GetType();
			if ((bits & mask) == 0 || (type != R_X86_64_64 && type != R_X86_64_GLOB_DAT &&
			                           type != R_X86_64_JUMP_SLOT)) {
				return;
			}
			const auto& symbol = info.symbol_table[r->GetSymbol()];
			if (symbol.GetBind() != STB_GLOBAL && symbol.GetBind() != STB_WEAK) {
				return;
			}
			const auto value =
			    *Common::GuestMemory::Pointer<const uint64_t>(importer->base_vaddr + r->r_offset, sizeof(uint64_t));
			const auto address = value - (type == R_X86_64_64 ? r->r_addend : 0);
			if (address < program->base_vaddr ||
			    address >= program->base_vaddr + program->mapped_size) {
				return;
			}
			SymbolType symbol_type;
			switch (symbol.GetType()) {
				case STT_NOTYPE: symbol_type = SymbolType::NoType; break;
				case STT_FUNC: symbol_type = SymbolType::Func; break;
				case STT_OBJECT: symbol_type = SymbolType::Object; break;
				default: return;
			}
			const std::string name = info.str_table + symbol.st_name;
			if (program->export_symbols->FindByNid(name.substr(0, name.find('#')), symbol_type,
			                                       address) != nullptr) {
				bits &= ~mask;
				if (RelocateRecord(index, r, importer, jmprela)) {
					bits |= mask;
				}
			}
		});
	}
	DeleteProgram(program);
#if defined(KYTY_FEX_GUEST)
 }
#endif
 }
#if defined(KYTY_FEX_GUEST)
 if(runtime_owned) FexGuest::RequestStop("GUEST_MODULE_UNLOAD_UNQUALIFIED");
#endif
}

#if defined(KYTY_FEX_GUEST)
namespace { std::atomic<bool> process_runtime_owned{false}; }
bool RuntimeLinker::ClaimProcessRuntime() {
 // Use the same pre-existing loader as destruction; another instance cannot publish the process claim.
 if(this!=Common::Singleton<RuntimeLinker>::Instance()) return false;
 Common::LockGuard lock(m_mutex);
 if(!m_symbols) return false;
 bool expected=false;
 return process_runtime_owned.compare_exchange_strong(expected,true,std::memory_order_acq_rel);
}
bool RuntimeLinker::HasProcessRuntime() { return process_runtime_owned.load(std::memory_order_acquire); }
#if defined(KYTY_FEX_TEST_HOOKS)
uint64_t RuntimeLinker::GuestCallForTest(uint64_t rip,uint64_t stack_top) { return GuestCall(rip,{},stack_top,"fixture nested init",true); }
#endif
#endif

RuntimeLinker::RuntimeLinker(): m_symbols(std::make_unique<SymbolDatabase>()) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	g_desired_base_addr = SystemReserved() + CODE_BASE_OFFSET;
}

RuntimeLinker::~RuntimeLinker() {
	Clear();
}

static int32_t g_program_id_seq=0;
#if defined(KYTY_FEX_TEST_HOOKS)
static thread_local FrozenLoadEffectsForTest frozen_effects{};
FrozenLoadEffectsForTest RuntimeLinker::FrozenEffectsForTest() {
 Common::LockGuard lock(m_mutex);
 auto result=frozen_effects;
 result.refcounts=0;
 for(const auto* p:m_programs) result.refcounts+=p->load_count;
 return result;
}
#endif

Program* RuntimeLinker::LoadProgram(const std::filesystem::path& elf_name) {
 Common::LockGuard lock(m_mutex);
 return LoadProgramLocked(elf_name,nullptr,nullptr);
}

PreparedModule::~PreparedModule()=default;

Program* RuntimeLinker::LoadProgramLocked(const std::filesystem::path& elf_name, std::unique_ptr<PreparedModule> prepared, Libs::LibKernel::Memory::ProgramMemoryPlan* plan) {
	KYTY_PROFILER_FUNCTION();
	LOGF("Loading: %s\n", Common::PathToString(elf_name).c_str());

	auto  program_owner = std::make_unique<Program>();
#if defined(KYTY_FEX_TEST_HOOKS)
 ++frozen_effects.programs;
#endif
	auto* program       = program_owner.get();

	program->rt        = this;
	program->file_name = elf_name;
	EXIT_IF(g_program_id_seq==INT32_MAX);
	program->unique_id = ++g_program_id_seq;
#if defined(KYTY_FEX_TEST_HOOKS)
 ++frozen_effects.ids;
#endif

 if(prepared) { program->elf=std::move(prepared->elf); program->dynamic_info=std::move(prepared->info); }
 else { program->elf=std::make_unique<Elf64>(); program->elf->Open(elf_name); }

	if (program->elf->IsValid()) {
		LoadProgramToMemory(program,plan);
  if(!program->dynamic_info) ParseProgramDynamicInfo(program);
  else { const auto& info=*program->dynamic_info; program->rela_bits.resize((info.rela_table_total_size/sizeof(Elf64_Rela)+info.jmprela_table_size/sizeof(Elf64_Rela)+7u)/8u); }
		CreateSymbolDatabase(program);
	} else {
		EXIT("elf is not valid: %s\n", Common::PathToString(elf_name).c_str());
	}

	m_programs.push_back(program_owner.release());
	m_programs_generation.fetch_add(1, std::memory_order_acq_rel);
#if defined(KYTY_FEX_TEST_HOOKS)
 ++frozen_effects.registrations;
#endif

	if (!program->elf->IsShared()) {
		program->fail_if_global_not_resolved = false;
		Libs::LibKernel::SetProgName(elf_name.filename().string());
	}

	if (Common::ToLower(Common::DirectoryWithoutFilename(Common::PathToGenericString(elf_name)))
	        .ends_with("_module/")) {
		program->fail_if_global_not_resolved = false;
	}

	return program;
}

std::unique_ptr<PreparedModule> RuntimeLinker::PrepareModule(const std::filesystem::path& path, const char** error, std::vector<uint8_t>* image) {
 *error=nullptr;
 try {
  auto p=std::unique_ptr<PreparedModule>(new PreparedModule);
  p->path=path; p->elf=std::make_unique<Elf64>();
  if(!(image ? p->elf->OpenFrozen(std::move(*image),error) : p->elf->OpenFrozen(path,error))) return nullptr;
#if defined(KYTY_FEX_TEST_HOOKS)
  ++frozen_effects.reads; frozen_effects.read_bytes+=p->elf->CapturedSize();
#endif
  const auto& h=*p->elf->GetEhdr(); const auto* ph=p->elf->GetPhdr();
  const auto fail=[&](const char* why) -> std::unique_ptr<PreparedModule> { *error=why; return nullptr; };
  if(!p->elf->IsShared() || h.e_ehsize!=sizeof(Elf64_Ehdr) || !h.e_phnum || !p->elf->GetDynamic()) return fail("FROZEN_MODULE_DOMAIN");
  bool noaccess_suffix_seen=false, tls_seen=false, tls_header_seen=false;
  for(uint16_t i=0;i<h.e_phnum;++i) {
   const auto& segment=ph[i];
   if(segment.p_type==PT_OS_PROCPARAM) return fail("FROZEN_TLS_PROCPARAM");
   if(segment.p_type==PT_TLS && image) {
    if(tls_header_seen || segment.p_filesz>segment.p_memsz || segment.p_memsz>64*1024*1024 || segment.p_align>0x4000) return fail("BOOT_MODULE_TLS_SHAPE");
    tls_header_seen=true; tls_seen=segment.p_memsz!=0; // an empty template is mapped by the native loader as no TLS (size 0)
   } else if(segment.p_type==PT_TLS && (segment.p_offset || segment.p_vaddr || segment.p_paddr || segment.p_filesz || segment.p_memsz || segment.p_align)) return fail("FROZEN_TLS_PROCPARAM");
   if(segment.p_align && (segment.p_align&(segment.p_align-1))) return fail("FROZEN_SEGMENT_ALIGNMENT");
   if(((segment.p_type==PT_LOAD || segment.p_type==PT_OS_RELRO) && segment.p_filesz>segment.p_memsz) || segment.p_filesz>UINT32_MAX || segment.p_vaddr>=Common::GuestMemory::Domain || segment.p_memsz>Common::GuestMemory::Domain-segment.p_vaddr || (segment.p_flags&~uint32_t(PF_R|PF_W|PF_X)) || (segment.p_align && segment.p_memsz>UINT64_MAX-(segment.p_align-1))) return fail("FROZEN_SEGMENT_RANGE");
   if(segment.p_align && segment.p_offset%segment.p_align!=segment.p_vaddr%segment.p_align) return fail("FROZEN_SEGMENT_ALIGNMENT");
   if(segment.p_type!=PT_LOAD && segment.p_type!=PT_OS_RELRO) continue;
   const auto bytes=GetAlignedSize(&segment);
   if(!bytes) continue;
   const bool noaccess_suffix=segment.p_type==PT_LOAD && !segment.p_flags && p->elf->IsNextGen() && ((segment.p_vaddr&0x3fff) || (bytes&0x3fff));
   if(bytes>Common::GuestMemory::Domain-segment.p_vaddr || (!noaccess_suffix && ((segment.p_vaddr&0x3fff) || (bytes&0x3fff)))) return fail("FROZEN_SEGMENT_PAGES");
   if(noaccess_suffix) {
    if(noaccess_suffix_seen || !(segment.p_vaddr&0x3fff)) return fail("FROZEN_NOACCESS_SUFFIX");
    noaccess_suffix_seen=true;
    for(uint16_t j=i+1;j<h.e_phnum;++j) if((ph[j].p_type==PT_LOAD || ph[j].p_type==PT_OS_RELRO) && ph[j].p_memsz) return fail("FROZEN_NOACCESS_SUFFIX");
   }
   if(segment.p_filesz && !p->elf->FrozenTable(segment.p_vaddr,segment.p_filesz,false)) return fail("FROZEN_LOAD_BACKING");
   bool rw_predecessor_seen=false;
   for(uint16_t j=0;j<i;++j) {
    const auto& previous=ph[j];
    if((previous.p_type!=PT_LOAD && previous.p_type!=PT_OS_RELRO) || !previous.p_memsz) continue;
    if(noaccess_suffix && previous.p_type==PT_LOAD && !previous.p_flags) return fail("FROZEN_NOACCESS_SUFFIX");
    if(noaccess_suffix && segment.p_vaddr<previous.p_vaddr+previous.p_memsz && previous.p_vaddr<segment.p_vaddr+segment.p_memsz) return fail("FROZEN_LOAD_OVERLAP");
    if(segment.p_vaddr<previous.p_vaddr+GetAlignedSize(&previous) && previous.p_vaddr<segment.p_vaddr+bytes) {
     if(!noaccess_suffix || rw_predecessor_seen || previous.p_type!=PT_LOAD || previous.p_flags!=(PF_R|PF_W)) return fail("FROZEN_LOAD_OVERLAP");
     const auto rw_end=previous.p_vaddr+previous.p_memsz;
     bool follows_rw=rw_end==segment.p_vaddr;
#if defined(KYTY_FEX_GUEST)
     // Admit an eight-byte pad to a 16-byte boundary. As with exact contiguity, the suffix copy may run past the last
     // RW page into unowned pages of the module range, which keep the commit mode like the x86_64 skip_protect path.
     follows_rw=follows_rw || (image && previous.p_align==0x4000 && segment.p_align==0x4000 &&
        previous.p_filesz!=0 && previous.p_filesz<previous.p_memsz && segment.p_vaddr==rw_end+8 && !(segment.p_vaddr&0xf) &&
        segment.p_filesz==segment.p_memsz);
#endif
     if(!follows_rw) return fail("FROZEN_LOAD_OVERLAP");
     rw_predecessor_seen=true;
    }
    if(noaccess_suffix && previous.p_vaddr>=segment.p_vaddr) return fail("FROZEN_NOACCESS_SUFFIX");
   }
   if(noaccess_suffix && !rw_predecessor_seen) return fail("FROZEN_NOACCESS_SUFFIX");
   p->size=std::max(p->size,segment.p_vaddr+bytes);
  }
  if(!p->size) return fail("FROZEN_EMPTY_LOAD");
  p->info=std::make_unique<DynamicInfo>();
  if(const auto* why=DecodeDynamicInfo(p->elf.get(),*p->info,0)) return fail(why);
  const auto in_load=[&](uint64_t address,uint64_t bytes,uint32_t flags) {
   for(uint16_t i=0;i<h.e_phnum;++i) if(ph[i].p_type==PT_LOAD && (ph[i].p_flags&flags)==flags && address>=ph[i].p_vaddr && address-ph[i].p_vaddr<ph[i].p_memsz && bytes<=ph[i].p_memsz-(address-ph[i].p_vaddr)) return true;
   return false;
  };
  if(image) for(uint16_t i=0;i<h.e_phnum;++i) {
   const auto& seg=ph[i];
   if(seg.p_type==PT_TLS && (seg.p_memsz ? !in_load(seg.p_vaddr,seg.p_memsz,PF_R) || (seg.p_filesz && !p->elf->FrozenTable(seg.p_vaddr,seg.p_filesz,false))
      : seg.p_vaddr>=p->size)) return fail("BOOT_MODULE_TLS_RANGE"); // the mapping exits on p_vaddr>=base_size, base_size==p->size
   if((seg.p_type==PT_LOAD || seg.p_type==PT_OS_RELRO) && seg.p_memsz && (seg.p_flags&(PF_W|PF_X))==(PF_W|PF_X)) return fail("BOOT_MODULE_WX");
  }
  const auto& info=*p->info;
  if(const auto* got=p->elf->GetDynValue(DT_PLTGOT); got && got->d_un.d_ptr && !in_load(got->d_un.d_ptr,8,PF_W)) return fail("FROZEN_PLTGOT_RANGE");
  if((info.init_vaddr && !in_load(info.init_vaddr,1,PF_X)) || (info.fini_vaddr && !in_load(info.fini_vaddr,1,PF_X))) return fail("FROZEN_INIT_RANGE");
  if(image) {
   if(info.preinit_array_size || info.init_array_size%8 || info.init_array_size/8>4096 ||
      (info.init_array_size && (info.init_array_vaddr%8 || !in_load(info.init_array_vaddr,info.init_array_size,PF_R)))) return fail("BOOT_MODULE_INIT_ARRAY");
  } else {
   // An empty array is only a linker boundary: no path runs it, the host calls DT_INIT/DT_FINI alone.
   for(const auto [address,size]:{std::pair{info.preinit_array_vaddr,info.preinit_array_size},std::pair{info.init_array_vaddr,info.init_array_size},std::pair{info.fini_array_vaddr,info.fini_array_size}}) {
    if(size) return fail("FROZEN_INIT_ARRAY_UNSUPPORTED");
    if(address && !in_load(address,0,PF_R)) return fail("FROZEN_INIT_RANGE");
   }
  }
  const auto rela_count=info.rela_table_total_size/sizeof(Elf64_Rela);
  if(info.relative_count>rela_count) return fail("FROZEN_RELATIVE_COUNT");
  const auto validate_relocations=[&](const Elf64_Rela* records,uint64_t count,bool plt) -> const char* {
   for(uint64_t i=0;i<count;++i) {
    const auto& r=records[i]; const auto type=r.GetType(); const auto symbol=r.GetSymbol();
    if(!plt && i<info.relative_count && type!=R_X86_64_RELATIVE) return "FROZEN_RELATIVE_COUNT";
    if(image && !plt && type==R_X86_64_DTPMOD64) {
     if(!tls_seen || symbol || r.r_addend || !in_load(r.r_offset,8,PF_W)) return "BOOT_MODULE_TLS_RELOCATION";
     continue;
    }

    if((plt && type!=R_X86_64_JUMP_SLOT) || (!plt && type!=R_X86_64_RELATIVE && type!=R_X86_64_64 && type!=R_X86_64_GLOB_DAT)) return "FROZEN_RELOCATION_TYPE";
    if(!in_load(r.r_offset,8,PF_W)) return "FROZEN_RELOCATION_TARGET";
    if(type==R_X86_64_RELATIVE) {
     if(symbol || r.r_addend<0 || uint64_t(r.r_addend)>=p->size) return "FROZEN_RELATIVE_VALUE";
     continue;
    }
    if(symbol>=info.symbol_table_total_size/sizeof(Elf64_Sym)) return "FROZEN_RELOCATION_SYMBOL";
    const auto& sym=info.symbol_table[symbol]; const auto bind=sym.GetBind(); const auto kind=sym.GetType();
    if((bind!=STB_LOCAL && bind!=STB_GLOBAL && bind!=STB_WEAK) || (kind!=STT_NOTYPE && kind!=STT_FUNC && kind!=STT_OBJECT)) return "FROZEN_RELOCATION_BIND_TYPE";
    if(bind!=STB_LOCAL) {
     const auto ids=Common::Split(std::string(info.str_table+sym.st_name),'#');
     if(ids.size()!=3 || ids[0].empty() || !FindLibrary(info,ids[1]) || !FindModule(info,ids[2])) return "FROZEN_RELOCATION_NAME";
    }
    // External addresses are unknown in a preview; qualify only zero external addends.
    // A runtime module keeps them: GLOB_DAT/JUMP_SLOT drop A like the native linker; RelocateRecord bounds S and S+A of R_X86_64_64 to the resolver's provider.
    if(type!=R_X86_64_64 || bind!=STB_LOCAL) {
     if(r.r_addend && !image) return "FROZEN_RELOCATION_ADDEND";
    } else if(r.r_addend>=0 ? uint64_t(r.r_addend)>=Common::GuestMemory::Domain || sym.st_value>=Common::GuestMemory::Domain-uint64_t(r.r_addend) : uint64_t(-(r.r_addend+1))+1>sym.st_value) return "FROZEN_RELOCATION_ADDEND";
   }
   return nullptr;
  };
  if(const auto* why=validate_relocations(info.rela_table,rela_count,false)) return fail(why);
  if(const auto* why=validate_relocations(info.jmprela_table,info.jmprela_table_size/sizeof(Elf64_Rela),true)) return fail(why);
  for(uint64_t i=0;i<p->info->symbol_table_total_size/sizeof(Elf64_Sym);++i) {
   const auto& sym=p->info->symbol_table[i];
   if(sym.st_value && (sym.st_value>=p->size || sym.st_size>p->size-sym.st_value)) return fail("FROZEN_SYMBOL_VALUE");
  }
  p->exports=std::make_unique<SymbolDatabase>(); PopulateSymbols(*p->info,0,true,p->exports.get());
  return p;
 } catch(const std::bad_alloc&) { *error="FROZEN_HOST_ALLOCATION"; return nullptr; }
}

Program* RuntimeLinker::LoadProgram(std::unique_ptr<PreparedModule> prepared, const char** error) {
 *error=nullptr;
 if(!prepared) { *error="FROZEN_PREPARATION_MISSING"; return nullptr; }
 // Preview capability does not expand the qualified pre-execution consumer domain.
 for(const auto tag:{DT_INIT,DT_FINI,DT_INIT_ARRAY,DT_FINI_ARRAY,DT_PREINIT_ARRAY,DT_INIT_ARRAYSZ,DT_FINI_ARRAYSZ,DT_PREINIT_ARRAYSZ}) if(prepared->elf->HasDynValue(tag)) { *error="FROZEN_INIT_UNSUPPORTED"; return nullptr; }
 if(prepared->info->rela_table_total_size || prepared->info->jmprela_table_size || prepared->info->relative_count) { *error="FROZEN_RELOCATIONS_UNSUPPORTED"; return nullptr; }
 Program* result=nullptr;
#if defined(KYTY_FEX_GUEST)
 try { *error=FexGuest::PreChildModuleLoad::With([&]() -> const char* {
  if(!m_mutex.TryLock()) return "FROZEN_LOADER_BUSY";
  struct Unlock { Common::Mutex& mutex; ~Unlock() { mutex.Unlock(); } } unlock{m_mutex};
  return GamePatch::WithNoPatch([&]() -> const char* {
   for(const auto* old:m_programs) {
    if(old->file_name==prepared->path) return "FROZEN_DUPLICATE";
    // Conservative superset of old unresolved bindings, including the cross-library NID fallback.
    if(!old->import_symbols || !old->export_symbols) return "FROZEN_OLD_TABLES_UNKNOWN";
    for(const auto& record:old->import_symbols->Records()) for(const auto type:{SymbolType::Func,SymbolType::Object,SymbolType::NoType}) if(prepared->exports->FindByNid(record.name.substr(0,record.name.find('[')),type)) return "FROZEN_OLD_IMPORT_CONFLICT";
    for(const auto& record:old->export_symbols->Records()) for(const auto type:{SymbolType::Func,SymbolType::Object,SymbolType::NoType}) if(prepared->exports->FindByNid(record.name.substr(0,record.name.find('[')),type)) return "FROZEN_OLD_EXPORT_CONFLICT";
   }
   if(!Common::GuestMemory::FexDomain()) return "FROZEN_GUEST_MEMORY_DOMAIN";
   if(g_program_id_seq==INT32_MAX || prepared->size>UINT64_MAX-0x3fff) return "FROZEN_ID_SIZE";
   const auto size=AlignUp(prepared->size,uint64_t{0x4000});
   const auto increment=CODE_BASE_INCR*(1+size/CODE_BASE_INCR);
   if(increment>UINT64_MAX-g_desired_base_addr) return "FROZEN_BASE_OVERFLOW";
   const auto name=Common::PathToString(prepared->path.filename());
   Libs::LibKernel::Memory::ProgramMemoryPlan plan(g_desired_base_addr,size,name.c_str());
   if(plan.m_error) return plan.m_error;
   if(const auto* why=FexGuest::PreChildModuleLoad::Validate(plan.m_address,size,*prepared->exports)) return why;
   if(plan.m_address>Common::GuestMemory::Domain || size>Common::GuestMemory::Domain-plan.m_address) return "FROZEN_BASE_RANGE";
   // All relative values were bounded in the prepared image; the entire selected mapping is now validated and held.
   const auto path=prepared->path;
   try { result=LoadProgramLocked(path,std::move(prepared),&plan); }
   catch(...) { EXIT("FROZEN_LOAD_DIVERGED_AFTER_ADMISSION\n"); }
   return nullptr;
  });
 }); } catch(const std::bad_alloc&) { *error="FROZEN_HOST_ALLOCATION"; }
#else
 *error="PRECHILD_UNSUPPORTED";
#endif
 return result;
}

#if defined(KYTY_FEX_GUEST)
Program* RuntimeLinker::LoadBootRuntimeModule(std::unique_ptr<PreparedModule>& prepared,const char** error) {
 *error=nullptr;
#if defined(KYTY_FEX_GUEST)
 if(!prepared || !prepared->elf || !prepared->elf->IsFrozen() || !Common::GuestMemory::FexDomain()) { *error="BOOT_MODULE_PREPARED"; return nullptr; }
 if(prepared->size>UINT64_MAX-0x3fff) { *error="BOOT_MODULE_SIZE"; return nullptr; }
 const auto size=AlignUp(prepared->size,uint64_t{0x4000});
 const auto increment=CODE_BASE_INCR*(1+size/CODE_BASE_INCR);
 uint64_t search=0;
 const auto path=prepared->path;
 {
  Common::LockGuard lock(m_mutex);
  for(const auto* program:m_programs) if(program->file_name==path) { *error="BOOT_MODULE_DUPLICATE"; return nullptr; }
  if(g_program_id_seq==INT32_MAX || increment>UINT64_MAX-g_desired_base_addr) { *error="BOOT_MODULE_ID_SIZE"; return nullptr; }
  search=g_desired_base_addr;
 }
 const auto name=Common::PathToString(path.filename());
 Libs::LibKernel::Memory::ProgramMemoryPlan plan(search,size,name.c_str(),true);
 if(plan.m_error) { *error=plan.m_error; return nullptr; }
#if defined(KYTY_FEX_GUEST)
 const auto& header=*prepared->elf->GetEhdr();
 const auto* segments=prepared->elf->GetPhdr();
 for(uint16_t i=0;i<header.e_phnum;++i) {
  const auto& segment=segments[i];
  if(segment.p_memsz && (segment.p_type==PT_LOAD || segment.p_type==PT_OS_RELRO) && (segment.p_flags&PF_X) &&
     FexGuest::RuntimeModuleCodeOverlaps(plan.m_address+segment.p_vaddr,GetAlignedSize(&segment))) {
   *error="BOOT_MODULE_EXEC_HISTORY_ACTIVE_CHILD"; return nullptr;
  }
 }
 // Only resolve imports ahead of adoption if a parked JIT block actually touches an unused thunk's bytes.
 if(const auto first_overlap=FexGuest::RuntimeModuleFirstThunkOverlap()) {
  if(!m_mutex.TryLock()) { *error="BOOT_MODULE_THUNK_PREFLIGHT_BUSY"; return nullptr; }
  struct Unlock { Common::Mutex& mutex; ~Unlock() { mutex.Unlock(); } } unlock{m_mutex};
  try {
   const auto& info=*prepared->info;
   std::unordered_set<std::string> new_imports;
   std::unordered_set<uint64_t> stubbed;
   for(const auto& record:g_stubbed_imports) {
    if(record.patch_vaddr>=plan.m_address && record.patch_vaddr-plan.m_address<size) stubbed.insert(record.patch_vaddr);
   }
   const std::span<const Elf64_Rela> rela(info.rela_table,info.rela_table_total_size/sizeof(Elf64_Rela));
   const std::span<const Elf64_Rela> plt(info.jmprela_table,info.jmprela_table_size/sizeof(Elf64_Rela));
   for(const auto table:{rela,plt}) for(const auto& row:table) {
    const auto type=row.GetType();
    if(type==R_X86_64_RELATIVE || type==R_X86_64_DTPMOD64) continue;
    const auto& sym=info.symbol_table[row.GetSymbol()];
    if(sym.GetBind()==STB_LOCAL || sym.GetType()==STT_OBJECT) continue;
    const auto kind=sym.GetType()==STT_FUNC ? SymbolType::Func : SymbolType::NoType;
    SymbolRecord record;
    ResolvePreviewResult selected;
    ResolveMetadataLocked(info.str_table+sym.st_name,kind,info,nullptr,&record,nullptr,prepared.get(),&selected);
    // A self-export has a relative address here. The adopted program gives it the selected base.
    const bool unresolved=selected.provider!=ResolveProvider::Candidate && !record.vaddr;
    if(unresolved && !stubbed.insert(plan.m_address+row.r_offset).second) continue;
    if((unresolved || record.host) && !FexGuest::RuntimeModuleHasImport(record.versioned_name)) new_imports.insert(record.versioned_name);
    if(new_imports.size()==first_overlap) { *error="BOOT_MODULE_EXEC_HISTORY_ACTIVE_CHILD"; return nullptr; }
   }
  } catch(...) { *error="BOOT_MODULE_THUNK_PREFLIGHT_EXCEPTION"; return nullptr; }
 }
#endif
 try {
  plan.m_committed=plan.Commit();
  if(plan.m_error) { *error=plan.m_error; return nullptr; }
  Common::LockGuard lock(m_mutex);
  if(g_desired_base_addr!=search || g_program_id_seq==INT32_MAX ||
     std::any_of(m_programs.begin(),m_programs.end(),[&](const auto* old) { return old->file_name==path; })) {
   std::fputs("STOP BOOT_MODULE_LOADER_CHANGED published_handle=0\n",stderr);
   std::_Exit(10);
  }
  auto* program=LoadProgramLocked(path,std::move(prepared),&plan);
  program->loader_managed=true;
  program->initializing=true;
  ForEachRelocation(program,[&](const Elf64_Rela* row,uint32_t index,bool plt) {
   const char* relocation_error=nullptr;
   const bool resolved=RelocateRecord(index,row,program,plt,&relocation_error);
   if(relocation_error) {
    std::fprintf(stderr,"STOP BOOT_MODULE_RELOCATE table=%s index=%u reason=%s published_handle=0\n",plt ? "plt" : "rela",index,relocation_error);
    std::fflush(stderr);
    std::_Exit(10);
   }
   if(resolved) {
    const auto ordinal=uint64_t(index)+(plt ? program->dynamic_info->rela_table_total_size/sizeof(Elf64_Rela) : 0);
    program->rela_bits[ordinal>>3u]|=uint8_t(1u<<(ordinal&7u));
   }
  });
  return program;
 } catch(...) {
  std::fputs("STOP BOOT_MODULE_LOAD_OR_RELOCATE published_handle=0\n",stderr);
  std::_Exit(10);
 }
#else
 (void)prepared;
 *error="BOOT_MODULE_RUNTIME_UNAVAILABLE";
 return nullptr;
#endif
}
#endif

#if defined(KYTY_FEX_GUEST)
uint64_t RuntimeLinker::InstallGuestCodeStub(std::span<const uint8_t> code,const char* name,std::chrono::steady_clock::time_point deadline,uint64_t* vm_before,bool* mutated,const char** error) {
 if(error) *error=nullptr;
 if(mutated) *mutated=false;
 if(vm_before) *vm_before=0;
 constexpr uint64_t page_size=0x4000;
 if(code.empty() || code.size()>page_size || !name || !*name || !Common::GuestMemory::FexDomain()) {
  if(error) *error="BOOT_DLSYM_STUB_INSTALL";
  return 0;
 }
#if defined(KYTY_FEX_GUEST)
 bool (*const overlaps)(uint64_t,uint64_t)=&FexGuest::RuntimeModuleCodeOverlaps;
#else
 bool (*const overlaps)(uint64_t,uint64_t)=nullptr;
#endif
 bool local_mutated=false;
 try {
  const uint64_t address=Libs::LibKernel::Memory::PublishImmutableCodeStub(
      SystemReserved()+CODE_BASE_OFFSET,code,name,deadline,overlaps,vm_before,&local_mutated,error);
  if(mutated) *mutated=local_mutated;
  if(!address) return 0;
  const auto publish_deadline=std::chrono::steady_clock::now()+Libs::LibKernel::Memory::GuestStallLimit;
  if(!FexGuest::AddGuestCodeUntil(address,page_size,name,publish_deadline)) {
   std::fputs("STOP BOOT_DLSYM_ADD_CODE_TIMEOUT published_handle=0 resume=0\n",stderr);
   std::fflush(stderr);
   std::_Exit(77);
  }
  return address;
 } catch(...) {
  if(mutated) *mutated=local_mutated;
  if(local_mutated) {
   std::fputs("STOP BOOT_DLSYM_STUB_INSTALL_EXCEPTION published_handle=0 resume=0\n",stderr);
   std::fflush(stderr);
   std::_Exit(77);
  }
  if(error) *error="BOOT_DLSYM_STUB_INSTALL";
  return 0;
 }
}

const char* RuntimeLinker::BindBootMainPlt(Program* provider,const std::function<bool(uint64_t,uint64_t,uint64_t,bool)>& patch) {
 Common::LockGuard lock(m_mutex);
 auto* main=g_tls_main_program;
 if(!main || !provider || main==provider || !provider->initializing ||
    std::find(m_programs.begin(),m_programs.end(),provider)==m_programs.end()) return "BOOT_MODULE_PLT_OWNER";
 const auto& d=*main->dynamic_info;
 const auto path=Common::PathToString(main->file_name);
 struct Bind { uint64_t cell,thunk,target; size_t byte; uint8_t bit; };
 std::vector<Bind> binds;
 for(const auto& stub:g_stubbed_imports) {
  if(stub.program!=path || stub.type!=SymbolType::Func || !stub.thunk_vaddr ||
     stub.index>=d.jmprela_table_size/sizeof(Elf64_Rela)) continue;
  const auto& row=d.jmprela_table[stub.index];
  if(row.GetType()!=R_X86_64_JUMP_SLOT || row.r_offset>UINT64_MAX-main->base_vaddr ||
     main->base_vaddr+row.r_offset!=stub.patch_vaddr || row.GetSymbol()>=d.symbol_table_total_size/sizeof(Elf64_Sym)) continue;
  const auto& symbol=d.symbol_table[row.GetSymbol()];
  if(symbol.GetType()!=STT_FUNC || symbol.st_name>=d.str_table_size ||
     !std::memchr(d.str_table+symbol.st_name,0,d.str_table_size-symbol.st_name)) return "BOOT_MODULE_PLT_SYMBOL";
  const auto ordinal=d.rela_table_total_size/sizeof(Elf64_Rela)+stub.index;
  if(ordinal/8>=main->rela_bits.size()) return "BOOT_MODULE_PLT_BITMAP";
  const auto bit=uint8_t(1u<<(ordinal%8));
  if(main->rela_bits[ordinal/8]&bit) continue;
  SymbolRecord resolved{};
  ResolvePreviewResult proof{};
  ResolveLocked(d.str_table+symbol.st_name,SymbolType::Func,main,&resolved,nullptr,nullptr,&proof);
  const bool selected=proof.provider==ResolveProvider::Program && proof.program_id==provider->unique_id &&
                      !proof.host && resolved.versioned_name==stub.name;
  std::fprintf(stderr,"BOOT_MODULE_PLT_RESOLVE handle=%d nid=%s provider=%d matched=%d\n",
               provider->unique_id,stub.name.c_str(),proof.program_id,selected);
  if(!selected) continue;
  const auto inside=[](const Program& program,uint64_t address,uint64_t width,uint32_t required,uint32_t forbidden) {
   if(address<program.base_vaddr || !Common::GuestMemory::Valid(address,width)) return false;
   const auto offset=address-program.base_vaddr;
   const auto* header=program.elf->GetEhdr();
   const auto* segments=program.elf->GetPhdr();
   for(uint16_t i=0;i<header->e_phnum;++i) {
    const auto& seg=segments[i];
    const auto size=required&PF_X ? seg.p_filesz : seg.p_memsz;
    if(seg.p_type==PT_LOAD && (seg.p_flags&required)==required && !(seg.p_flags&forbidden) &&
       offset>=seg.p_vaddr && width<=size && offset-seg.p_vaddr<=size-width) return true;
   }
   return false;
  };
  if(!inside(*provider,resolved.vaddr,1,PF_X,PF_W) || stub.patch_vaddr%8 ||
     !inside(*main,stub.patch_vaddr,8,PF_W,PF_X)) return "BOOT_MODULE_PLT_RANGE";
  // Every cell and target is qualified before the first write: a refusal leaves the main program untouched.
  if(!patch(stub.patch_vaddr,stub.thunk_vaddr,resolved.vaddr,false)) return "BOOT_MODULE_PLT_CHECK";
  binds.push_back({stub.patch_vaddr,stub.thunk_vaddr,resolved.vaddr,ordinal/8,bit});
 }
 for(const auto& b:binds) {
  if(!patch(b.cell,b.thunk,b.target,true)) return "BOOT_MODULE_PLT_PATCH";
  main->rela_bits[b.byte]|=b.bit;
 }
 std::fprintf(stderr,"BOOT_MODULE_PLT_BOUND handle=%d count=%zu\n",provider->unique_id,binds.size());
 return nullptr;
}
#endif

void RuntimeLinker::SaveMainProgram(const std::filesystem::path& elf_name) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		EXIT_IF(p->elf == nullptr);

		if (!p->elf->IsShared()) {
			p->elf->Save(elf_name);
			break;
		}
	}
}

void RuntimeLinker::SaveProgram(Program* program, const std::filesystem::path& elf_name) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	if (auto it = std::find(m_programs.begin(), m_programs.end(), program);
	    it != m_programs.end()) {
		EXIT_IF((*it)->elf == nullptr);

		(*it)->elf->Save(elf_name);
	} else {
		EXIT("program not found");
	}
}

/// Points the HLE __stdinp, __stdoutp and __stderrp slots and fflush at the given libc.prx.
/// Passing nullptr leaves them null, which is logged.
void RuntimeLinker::BindGuestLibc(Program* libc) {
	Libs::LibcStdio::BindGuestLibc(libc != nullptr ? libc->export_symbols.get() : nullptr, libc);
}

/// Lets a libc.prx that fills its own stdio variables in its initializer override the bind.
void RuntimeLinker::RefreshGuestLibc(Program* libc) {
	Libs::LibcStdio::RefreshGuestLibc(libc != nullptr ? libc->export_symbols.get() : nullptr,
	                                  libc);
}

void RuntimeLinker::Execute(const std::filesystem::path& game_patch) {
	KYTY_PROFILER_THREAD("Thread_Main");

	Libs::LibKernel::PthreadInitSelfForMainThread();
	auto* main_stack_top = Libs::LibKernel::PthreadCreateMainGuestStack();
	Libs::LibKernel::PthreadSetGuestFpuControl();
#if defined(KYTY_FEX_GUEST)
 EXIT_IF(!FexGuest::IsInitialized());
 g_guest_stack_top=reinterpret_cast<uint64_t>(main_stack_top);
#endif

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	// Guest code has no Windows stack probes and may jump over the guard page. Module
	// initializers execute on the host stack too, so grow it before calling any guest code.
	size_t expanded_size = 0;
	while (expanded_size < static_cast<size_t>(768) * 1024) {
		const auto stack = SysStackUsage();
		*reinterpret_cast<uint32_t*>(stack.guard_addr) = 0;
		expanded_size += stack.guard_size;
	}
#endif

	// The runtime automatically loads libc; other PRXs are requested by the application.
	const auto libc_path = Libs::LibKernel::FileSystem::GetRealFilename("/app0/sce_module/libc.prx");
	auto* libc = Common::File::IsFileExisting(libc_path) ? LoadProgram(libc_path) : nullptr;
	RelocateAll();
	// Binding needs finished relocations so that variables defined by libc.prx hold real values.
	// Nothing that could read a slot runs before this point, and the game patch and the libc
	// initializers come after it.
	BindGuestLibc(libc);

	if (!game_patch.empty()) {
		if (!GamePatch::Apply(game_patch, m_programs.empty() ? nullptr : m_programs.front(),
		                      m_programs)) {
			EXIT("Failed to apply game cheat\n");
		}
	}
	CreateThreadTls();
#if defined(KYTY_FEX_GUEST)
 if(const auto* error=BootstrapCandidate()) { std::fprintf(stderr,"CANDIDATE_BOOTSTRAP_FATAL reason=%s guest_entered=0\n",error); std::_Exit(77); }
#endif
	if (libc != nullptr && libc->dynamic_info->init_vaddr != 0) {
		StartModule(libc, 0, nullptr, nullptr);
	}
	// A libc that fills its own stdio variables in its initializer is only visible now.
	RefreshGuestLibc(libc);

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Execute: %s\n---\n", "Main");

	if (auto entry = GetEntry(); entry != 0) {
		const auto& arguments = Config::GetGuestArguments();
  EXIT_IF(arguments.size()>static_cast<size_t>(std::numeric_limits<int>::max()));
  const auto params_size=offsetof(EntryParams,argv)+(arguments.size()+2)*sizeof(const char*);
  uint64_t string_bytes=0;
  for (const auto& argument:arguments) { EXIT_IF(argument.size()>=UINT64_MAX-string_bytes); string_bytes+=argument.size()+1; }
  uint64_t stack_base=0,stack_size=0;
  EXIT_IF(!Libs::LibKernel::PthreadGetGuestStack(Libs::LibKernel::PthreadSelf(),&stack_base,&stack_size));
  const auto top=reinterpret_cast<uint64_t>(main_stack_top);
  EXIT_IF(top<stack_base || top-stack_base>stack_size || params_size>top-stack_base || string_bytes>top-stack_base-params_size);
  const auto params_addr=(top-params_size-string_bytes)&~uint64_t{15};
  EXIT_IF(params_addr<stack_base || params_addr-stack_base<0x2000);
  auto* params=Common::GuestMemory::Pointer<EntryParams>(params_addr,params_size+string_bytes);
  std::memset(params,0,params_size);
  auto string_addr=params_addr+params_size;
  for (const auto& argument:arguments) {
   std::memcpy(Common::GuestMemory::Pointer<void>(string_addr,argument.size()+1),argument.c_str(),argument.size()+1);
   params->argv[params->argc++]=reinterpret_cast<const char*>(string_addr);
   string_addr+=argument.size()+1;
  }

		LOGF("stack_addr = %" PRIx64 "\n", reinterpret_cast<uint64_t>(params));

		RunEntry(entry, reinterpret_cast<EntryParams*>(params_addr), ProgramExitHandler, reinterpret_cast<void*>(params_addr-0x1000u));
	}
}

void RuntimeLinker::Clear() {
#if defined(KYTY_FEX_GUEST)
 bool runtime_owned=false;
#endif
 {
 Common::LockGuard lock(m_mutex);
#if defined(KYTY_FEX_GUEST)
 runtime_owned=HasProcessRuntime();
 if(!runtime_owned) {
#endif
	GamePatch::Clear();
	Libs::LibcStdio::ResetGuestLibc(nullptr);

	for (auto* p: m_programs) {
		DeleteProgram(p);
	}
	m_programs.clear();
	m_programs_generation.fetch_add(1, std::memory_order_acq_rel);
	for (const auto page: g_unresolved_stub_thunk_pages) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(page, UNRESOLVED_STUB_PAGE_SIZE));
	}
	g_unresolved_stub_thunk_pages.clear();
	g_unresolved_stub_thunk_offset = 0;
	g_stubbed_imports.clear();
 for (const auto& [host,allocation]:g_hle_object_mirrors) { (void)host; EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(allocation.base,allocation.allocation_size)); }
 g_hle_object_mirrors.clear();
	g_unresolved_stub_call_log_count.store(0);
	if (g_invalid_memory != 0) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(g_invalid_memory, 4096));
		g_invalid_memory = 0;
	}
	g_tls_main_program  = nullptr;
	g_desired_base_addr = SystemReserved() + CODE_BASE_OFFSET;
	g_code_end          = 0;
	m_symbols.reset();
#if defined(KYTY_FEX_GUEST)
 }
#endif
 }
#if defined(KYTY_FEX_GUEST)
 if(runtime_owned) FexGuest::RequestStop("GUEST_RUNTIME_CLEAR_UNQUALIFIED");
#endif
}

void RuntimeLinker::Resolve(const std::string& name, SymbolType type, Program* program, SymbolRecord* out_info, bool* bind_self, ResolvePreviewResult* provider) {
 KYTY_PROFILER_FUNCTION();
 Common::LockGuard lock(m_mutex);
 ResolveLocked(name,type,program,out_info,bind_self,nullptr,provider);
}


#if defined(KYTY_FEX_GUEST)
const char* RuntimeLinker::ValidateLoaderModule(const FexGuest::LoaderAuthority& authority,const PreparedModule& candidate,const CandidateBindings& bindings) {
 if(!FexGuest::LoaderReadHeldGuest(authority)) return "LOADER_INIT_CONTRACT_AUTHORITY";
 Common::LockGuard lock(m_mutex);
 if(!candidate.elf || !candidate.elf->IsFrozen() || !candidate.info || !candidate.size || bindings.owner!=&candidate || !bindings.complete || !bindings.plan_complete || candidate.elf->CapturedSize()>UINT32_MAX) return "LOADER_INIT_CONTRACT_IMAGE";
 unsigned char digest[CC_SHA256_DIGEST_LENGTH];
 CC_SHA256(candidate.elf->CapturedBytes(),CC_LONG(candidate.elf->CapturedSize()),digest);
 static constexpr unsigned char expected[]={0x39,0x04,0x41,0x78,0x98,0x9d,0x98,0xc5,0xe4,0xd1,0x0e,0x71,0x05,0x2a,0xca,0x6d,0x4b,0x27,0x75,0x5f,0xe9,0x8b,0xc1,0x63,0xe0,0xeb,0x40,0xc5,0x61,0xd0,0x97,0xbd};
 static constexpr unsigned char boot_expected[]={0x03,0x5d,0x73,0xbe,0x7d,0x39,0x43,0x1a,0x72,0x26,0x28,0xfa,0xdc,0x86,0xe8,0x98,0x10,0xd4,0x11,0x73,0x43,0xd0,0x13,0x6e,0x62,0x31,0x2c,0xf9,0xa7,0xdc,0x6a,0x98};
 static_assert(sizeof(expected)==sizeof(digest) && sizeof(boot_expected)==sizeof(digest));
 if(std::memcmp(digest,expected,sizeof(digest)) && std::memcmp(digest,boot_expected,sizeof(digest))) return "LOADER_INIT_CONTRACT_SHA256";
 DynamicInfo decoded;
 if(const auto* reason=DecodeDynamicInfo(candidate.elf.get(),decoded,0)) return reason;
 const auto& d=*candidate.info;
 const auto equal=[](const auto& a,const auto& b) { return a.size()==b.size() && (a.empty() || std::memcmp(a.data(),b.data(),a.size()*sizeof(a[0]))==0); };
 if((!d.init_vaddr || d.init_vaddr>=candidate.size) || decoded.init_vaddr!=d.init_vaddr || d.init_array_vaddr!=decoded.init_array_vaddr || d.init_array_size!=decoded.init_array_size || d.preinit_array_size || !equal(d.owned_rela,decoded.owned_rela) || !equal(d.owned_jmprela,decoded.owned_jmprela) || !equal(d.owned_symbols,decoded.owned_symbols) || !equal(d.owned_strings,decoded.owned_strings)) return "LOADER_INIT_CONTRACT_TABLES";
 {
  const auto* header=candidate.elf->GetEhdr();
  const auto* segments=candidate.elf->GetPhdr();
  bool file_backed_init=false;
  for(uint16_t i=0;i<header->e_phnum;++i) {
   const auto& seg=segments[i];
   if((seg.p_type!=PT_LOAD && seg.p_type!=PT_OS_RELRO) || !(seg.p_flags&PF_X)) continue;
   if(seg.p_flags&PF_W) return "LOADER_INIT_CONTRACT_EXECUTABLE_WRITE";
   if(seg.p_type==PT_LOAD && d.init_vaddr>=seg.p_vaddr && d.init_vaddr-seg.p_vaddr<seg.p_filesz) file_backed_init=true;
  }
  if(!file_backed_init) return "LOADER_INIT_CONTRACT_EXECUTABLE_BACKING";
 }
 static constexpr const char* names[]={"LibKernel::PthreadMutexattrInit","LibKernel::PthreadMutexattrSettype","LibKernel::PthreadMutexInit","LibKernel::PthreadMutexattrDestroy","LibC::cxa_atexit"};
 const auto rela_count=decoded.rela_table_total_size/sizeof(Elf64_Rela), jmprela_count=decoded.jmprela_table_size/sizeof(Elf64_Rela);
 const auto total=rela_count+jmprela_count;
 if(bindings.total!=total || bindings.processed!=total || bindings.decisions.size()!=total || bindings.counts[3] || bindings.counts[4] || bindings.counts[0]+bindings.counts[1]+bindings.counts[2]!=total) return "LOADER_INIT_CONTRACT_RELOCATIONS";
 static constexpr std::string_view nids[]={"F8bUHwAG284","iMp8QpE+XO4","cmo1RIYva9o","smWEktiyyG0","tsvEmnenz48"};
 std::array<uint64_t,5> indices{};
 for(size_t i=0;i<5;++i) {
  const auto matches=[&](const auto& row) {
   if(!row.jmprela || row.index>=jmprela_count) return false;
   const auto symbol=decoded.owned_jmprela[row.index].GetSymbol();
   if(symbol>=decoded.owned_symbols.size()) return false;
   const auto offset=decoded.owned_symbols[symbol].st_name;
   if(offset>=decoded.owned_strings.size()) return false;
   const std::string_view name(decoded.owned_strings.data()+offset,decoded.owned_strings.size()-offset);
   return name.size()>nids[i].size() && name.starts_with(nids[i]) && name[nids[i].size()]=='#';
  };
  const auto it=std::find_if(bindings.decisions.begin(),bindings.decisions.end(),matches);
  if(it==bindings.decisions.end() || (std::find_if(it+1,bindings.decisions.end(),matches)!=bindings.decisions.end() || it->symbol.nid!=nids[i]) || it->need!=CandidateBindingNeed::HleThunk || it->resolution.provider!=ResolveProvider::Hle || !it->symbol.host || it->symbol.dbg_name!=names[i] || !it->symbol.hle_signature || !it->symbol.hle_adapter || !HleContractMatches(names[i],it->symbol.hle_signature)) return "LOADER_INIT_CONTRACT_BINDING";
  if(i<4) {
   const uint64_t functions[]={reinterpret_cast<uint64_t>(Libs::LibKernel::PthreadMutexattrInit),reinterpret_cast<uint64_t>(Libs::LibKernel::PthreadMutexattrSettype),reinterpret_cast<uint64_t>(Libs::LibKernel::PthreadMutexInit),reinterpret_cast<uint64_t>(Libs::LibKernel::PthreadMutexattrDestroy)};
   if(it->symbol.vaddr!=functions[i]) return "LOADER_INIT_CONTRACT_NATIVE";
  } else {
#if defined(KYTY_FEX_GUEST)
   if(!Libs::LibC::LoaderCxaBinding(it->symbol)) return "LOADER_INIT_CONTRACT_NATIVE";
#else
   return "LOADER_INIT_CXA_UNAVAILABLE";
#endif
  }
  uint64_t slot=0,available=0;
  if(FexGuest::LookupLoaderImport(it->symbol,&authority,slot,available) || slot!=it->value) return "LOADER_INIT_CONTRACT_THUNK";
  indices[i]=it->index;
 }
 std::fprintf(stderr,"LOADER_INIT_CONTRACT_TABLES_OK size=%llx rela=%llu jmprela=%llu init=%llx init_plt=%llu,%llu,%llu,%llu,%llu\n",static_cast<unsigned long long>(candidate.size),static_cast<unsigned long long>(rela_count),static_cast<unsigned long long>(jmprela_count),static_cast<unsigned long long>(d.init_vaddr),static_cast<unsigned long long>(indices[0]),static_cast<unsigned long long>(indices[1]),static_cast<unsigned long long>(indices[2]),static_cast<unsigned long long>(indices[3]),static_cast<unsigned long long>(indices[4]));
 return nullptr;
}
const char* RuntimeLinker::ProtectAdoptedCandidate(const FexGuest::LoaderAuthority& authority,Program* program,std::chrono::steady_clock::time_point deadline) {
 if(!FexGuest::LoaderReadHeldGuest(authority) || !program) return "LOADER_PROTECT_OWNER";
 std::vector<Libs::LibKernel::Memory::LoaderProtectionSpan> spans;
 {
  Common::LockGuard lock(m_mutex);
  if(std::find(m_programs.begin(),m_programs.end(),program)==m_programs.end() || program->rt!=this || !program->loader_managed || !program->initializing || program->initialized || !program->elf || !program->elf->IsFrozen() || !program->base_size || program->base_size>UINT64_MAX-0x3fff || program->mapped_size!=AlignUp(program->base_size,uint64_t{0x4000})) return "LOADER_PROTECT_PROGRAM";
  const auto* h=program->elf->GetEhdr(); const auto* ph=program->elf->GetPhdr();
  for(uint16_t i=0;i<h->e_phnum;++i) if(ph[i].p_memsz && (ph[i].p_type==PT_LOAD || ph[i].p_type==PT_OS_RELRO)) {
   const auto mode=GetMode(ph[i].p_flags);
   if(ph[i].p_type==PT_LOAD && program->elf->IsNextGen() && mode==Common::VirtualMemory::Mode::NoAccess) continue;
   spans.push_back({program->base_vaddr+ph[i].p_vaddr,GetAlignedSize(ph+i),mode});
  }
 }
 return Libs::LibKernel::Memory::ProtectLoaderProgram(authority,program->base_vaddr,program->mapped_size,Libs::LibKernel::Memory::VmGeneration(),spans,deadline);
}

const char* RuntimeLinker::ObserveLoaderOldData(const FexGuest::LoaderAuthority& authority,const PreparedModule& candidate,LoaderOldDataObservation& out) {
 struct RestoreErrno { int saved=errno; ~RestoreErrno() { errno=saved; } } restore_errno;
 out={};
 if(!FexGuest::LoaderReadHeldGuest(authority)) return "LOADER_READ_AUTHORITY_REFUSED";
 Common::LockGuard lock(m_mutex);
 if(!candidate.info || !candidate.exports) return "LOADER_OLD_DATA_CANDIDATE_UNPROVEN";
 for(auto* p:m_programs) {
  if(!p || p->rt!=this || !p->elf || !p->dynamic_info || !p->mapped_size || !Common::GuestMemory::Valid(p->base_vaddr,p->mapped_size)) return "LOADER_OLD_DATA_PROGRAM_UNPROVEN";
  const auto& d=*p->dynamic_info;
  const uint64_t ns=d.symbol_table_total_size/sizeof(Elf64_Sym),nr=d.rela_table_total_size/sizeof(Elf64_Rela),nj=d.jmprela_table_size/sizeof(Elf64_Rela);
  if(d.symbol_table_entry_size!=sizeof(Elf64_Sym) || d.rela_table_entry_size!=sizeof(Elf64_Rela) || d.symbol_table_total_size%sizeof(Elf64_Sym) || d.rela_table_total_size%sizeof(Elf64_Rela) || d.jmprela_table_size%sizeof(Elf64_Rela) || ns!=d.owned_symbols.size() || ns>UINT32_MAX || nr>UINT32_MAX || nj>UINT32_MAX || nr>d.owned_rela.size() || nj>d.owned_jmprela.size() || d.symbol_table!=d.owned_symbols.data() || d.rela_table!=d.owned_rela.data() || d.jmprela_table!=d.owned_jmprela.data() || !d.str_table_size || d.str_table_size!=d.owned_strings.size() || d.str_table!=d.owned_strings.data() || (nr+nj+7)/8>p->rela_bits.size()) return "LOADER_OLD_DATA_TABLE_OWNERSHIP";
  for(const auto& symbol:d.owned_symbols) if(symbol.st_name>=d.str_table_size || !std::memchr(d.str_table+symbol.st_name,0,d.str_table_size-symbol.st_name)) return "LOADER_OLD_DATA_STRING_BOUNDS";
  const char* error=nullptr;
  ForEachRelocation(p,[&](const Elf64_Rela* r,uint32_t index,bool plt) {
   if(error) return;
   if(r->GetSymbol()>=ns) { error="LOADER_OLD_DATA_SYMBOL_INDEX"; return; }
   const auto& symbol=d.symbol_table[r->GetSymbol()]; const std::string name=d.str_table+symbol.st_name;
   const auto ids=Common::Split(name,'#');
   if(ids.empty() || ids[0]!="H7OgYdLtOB4") return;
   if(ids.size()!=3 || ids[1].empty() || ids[2].empty() || !FindLibrary(d,ids[1]) || !FindModule(d,ids[2])) { error="LOADER_OLD_DATA_METADATA_UNPROVEN"; return; }
   if((r->GetType()!=R_X86_64_JUMP_SLOT && r->GetType()!=R_X86_64_GLOB_DAT && r->GetType()!=R_X86_64_64) || (symbol.GetBind()!=STB_GLOBAL && symbol.GetBind()!=STB_WEAK) || (symbol.GetType()!=STT_FUNC && symbol.GetType()!=STT_OBJECT && symbol.GetType()!=STT_NOTYPE) || r->r_offset>UINT64_MAX-p->base_vaddr) { error="LOADER_OLD_DATA_RECORD_UNSUPPORTED"; return; }
   LoaderOldDataRecord row; row.program_id=p->unique_id; row.program_base=p->base_vaddr; row.index=index; row.jmprela=plt; row.global_bit=index+(plt ? nr : 0); row.bit=(p->rela_bits[row.global_bit/8]>>(row.global_bit%8))&1; row.record=*r; row.symbol=symbol; row.name=name; row.destination=p->base_vaddr+r->r_offset;
   out.records.push_back(std::move(row));
  });
  if(error) return error;
 }
 if(out.records.empty()) return "LOADER_OLD_DATA_NO_MATCH";
 if(const auto* why=ValidateOldDataDestinationsLocked(authority,out.records)) return why;
 // All metadata and destinations have passed before either resolver or the first target copy.
 for(auto& row:out.records) {
  Program* program=nullptr;
  for(auto* p:m_programs) if(p->unique_id==row.program_id && p->base_vaddr==row.program_base) program=p;
  const auto type=row.symbol.GetType()==STT_FUNC ? SymbolType::Func : row.symbol.GetType()==STT_OBJECT ? SymbolType::Object : SymbolType::NoType;
  SymbolRecord current{},next{};
  ResolveLocked(row.name,type,program,&current,&row.resolution.current.bind_self,nullptr,&row.resolution.current);
  ResolveLocked(row.name,type,program,&next,&row.resolution.with_candidate.bind_self,&candidate,&row.resolution.with_candidate);
  // An addend is recorded raw; reject any selected address arithmetic that cannot be represented.
  if(row.record.GetType()==R_X86_64_64) for(const auto* r:{&row.resolution.current,&row.resolution.with_candidate}) {
   if(r->provider==ResolveProvider::Unresolved) continue;
   const auto value=r->provider==ResolveProvider::Candidate ? r->candidate_relative : r->address;
   const auto addend=row.record.r_addend;
   if(addend>=0 ? uint64_t(addend)>UINT64_MAX-value : uint64_t(-(addend+1))+1>value) return "LOADER_OLD_DATA_ADDEND_OVERFLOW";
  }
 }
 for(auto& row:out.records) {
  if(const auto* error=Libs::LibKernel::Memory::ReadLoaderMemory8(authority,row.destination,row.preimage,out.renderer)) { row.refusal=error; return error; }
  row.copied=true; ++out.copies;
  unsigned matches=0;
  const auto program=std::find_if(m_programs.begin(),m_programs.end(),[&](const auto* p) { return p->unique_id==row.program_id && p->base_vaddr==row.program_base; });
  const auto path=Common::PathToString((*program)->file_name);
  for(const auto& stub:g_stubbed_imports) if(stub.patch_vaddr==row.destination && stub.thunk_vaddr==row.preimage && stub.index==row.index && stub.program==path && stub.name==row.resolution.current.name && stub.type==(row.symbol.GetType()==STT_FUNC ? SymbolType::Func : row.symbol.GetType()==STT_OBJECT ? SymbolType::Object : SymbolType::NoType) && stub.bind==(row.symbol.GetBind()==STB_GLOBAL ? BindType::Global : BindType::Weak)) ++matches;
  row.stub=matches==1 && FexGuest::LoaderReadStub(authority,row.preimage,row.resolution.current.name);
 }
 return "LOADER_OLD_DATA_OBSERVED";
}
const char* RuntimeLinker::ValidateOldDataDestinationsLocked(const FexGuest::LoaderAuthority& authority,const std::vector<LoaderOldDataRecord>& records) {
 for(const auto& row:records) {
  const uint64_t at=row.destination;
  if(!at || at%8 || !Common::GuestMemory::Valid(at,8)) return "LOADER_OLD_DATA_TARGET_BOUNDS";
  unsigned covering=0;
  for(const auto* p:m_programs) {
   const auto* h=p->elf->GetEhdr(); const auto* ph=p->elf->GetPhdr();
   if(!h || !ph || h->e_phentsize!=sizeof(Elf64_Phdr) || !h->e_phnum) return "LOADER_OLD_DATA_HEADERS_UNPROVEN";
   const auto overlaps=[&](uint64_t relative,uint64_t size) {
    if(!size) return false;
    if(relative>p->mapped_size || size>p->mapped_size-relative) return true;
    const auto base=p->base_vaddr+relative;
    return at<base+size && base<at+8;
   };
   bool mapped_overlap=false;
   const Elf64_Phdr* owner_load=nullptr;
   for(uint16_t i=0;i<h->e_phnum;++i) {
    const auto& seg=ph[i];
    if(seg.p_type!=PT_LOAD && seg.p_type!=PT_OS_RELRO) continue;
    if(seg.p_vaddr>p->mapped_size || seg.p_memsz>p->mapped_size-seg.p_vaddr || seg.p_filesz>seg.p_memsz || seg.p_filesz>UINT64_MAX-seg.p_offset) return "LOADER_OLD_DATA_SEGMENT_BOUNDS";
    const auto base=p->base_vaddr+seg.p_vaddr;
    if(!overlaps(seg.p_vaddr,seg.p_memsz)) continue;
    mapped_overlap=true;
    if(seg.p_flags&PF_X) return "LOADER_OLD_DATA_EXECUTABLE_OVERLAP";
    if(seg.p_type!=PT_LOAD || seg.p_memsz<8 || at<base || at-base>seg.p_memsz-8 || owner_load) return "LOADER_OLD_DATA_SEGMENT_AMBIGUOUS";
    if(p->unique_id!=row.program_id || p->base_vaddr!=row.program_base) return "LOADER_OLD_DATA_PROGRAM_AMBIGUOUS";
    owner_load=&seg; ++covering;
   }
   // Translate only file bytes actually mapped in a LOAD, never host parser pointers.
   const auto file_overlap=[&](uint64_t offset,uint64_t size) {
    if(size>UINT64_MAX-offset) return true;
    for(uint16_t i=0;i<h->e_phnum;++i) {
     const auto& seg=ph[i];
     if(seg.p_type!=PT_LOAD && seg.p_type!=PT_OS_RELRO) continue;
     if(seg.p_filesz>UINT64_MAX-seg.p_offset) return true;
     const auto begin=std::max(offset,seg.p_offset),end=std::min(offset+size,seg.p_offset+seg.p_filesz);
     if(begin<end && (seg.p_vaddr>UINT64_MAX-(begin-seg.p_offset) || overlaps(seg.p_vaddr+begin-seg.p_offset,end-begin))) return true;
    }
    return false;
   };
   if(h->e_phoff>UINT64_MAX-uint64_t(h->e_phnum)*sizeof(Elf64_Phdr) || h->e_shoff>UINT64_MAX-uint64_t(h->e_shnum)*h->e_shentsize || file_overlap(0,h->e_ehsize) || file_overlap(h->e_phoff,uint64_t(h->e_phnum)*h->e_phentsize) || file_overlap(h->e_shoff,uint64_t(h->e_shnum)*h->e_shentsize)) return "LOADER_OLD_DATA_HEADER_OVERLAP";
   const auto* sections=p->elf->GetShdr();
   if(mapped_overlap) {
    if(h->e_shnum && h->e_shentsize!=sizeof(Elf64_Shdr)) return "LOADER_OLD_DATA_SECTION_HEADERS";
    if(!sections && p->elf->IsSelf()) {
     const auto& d=*p->dynamic_info;
     const uint64_t nj=d.jmprela_table_size/sizeof(Elf64_Rela),index=row.index;
     const auto* got=p->elf->GetDynValue(DT_PLTGOT);
     if(!owner_load || owner_load->p_flags!=(PF_R|PF_W) || !row.jmprela || row.record.GetType()!=R_X86_64_JUMP_SLOT || row.record.r_addend || index>=nj || nj>UINT64_MAX/8-3 || index>UINT64_MAX/8-3 || !got || !got->d_un.d_ptr || got->d_un.d_ptr%8) return "LOADER_OLD_DATA_SELF_GOT_PROVENANCE";
     const uint64_t got_start=got->d_un.d_ptr,got_size=8*(nj+3),slot=8*(index+3);
     if(got_size>UINT64_MAX-got_start || slot>UINT64_MAX-got_start || row.record.r_offset!=got_start+slot || got_start<owner_load->p_vaddr || got_size>owner_load->p_memsz || got_start-owner_load->p_vaddr>owner_load->p_memsz-got_size) return "LOADER_OLD_DATA_SELF_GOT_BOUNDS";
     for(uint16_t i=0;i<h->e_phnum;++i) {
      const auto& seg=ph[i];
      if(&seg!=owner_load && (seg.p_type==PT_LOAD || seg.p_type==PT_OS_RELRO) && seg.p_memsz && got_start<seg.p_vaddr+seg.p_memsz && seg.p_vaddr<got_start+got_size) return "LOADER_OLD_DATA_SELF_GOT_AMBIGUOUS";
     }
     const auto ids=Common::Split(row.name,'#');
     if(ids.size()!=3) return "LOADER_OLD_DATA_SELF_GOT_NAME";
     const auto* library=FindLibrary(d,ids[1]); const auto* module=FindModule(d,ids[2]);
     if(!library || !module) return "LOADER_OLD_DATA_SELF_GOT_NAME";
     const auto type=row.symbol.GetType()==STT_FUNC ? SymbolType::Func : row.symbol.GetType()==STT_OBJECT ? SymbolType::Object : SymbolType::NoType;
     const auto bind=row.symbol.GetBind()==STB_GLOBAL ? BindType::Global : BindType::Weak;
     SymbolResolve sr{};
     sr.name=ids[0]; sr.library=library->name; sr.library_version=library->version; sr.module=module->name; sr.module_version_major=module->version_major; sr.module_version_minor=module->version_minor; sr.type=type;
     const auto name=SymbolDatabase::GenerateVersionedName(sr),path=Common::PathToString(p->file_name);
     unsigned witnesses=0; uint64_t thunk=0;
     for(const auto& stub:g_stubbed_imports) if(stub.patch_vaddr==at && stub.index==row.index && stub.program==path && stub.name==name && stub.type==type && stub.bind==bind && stub.thunk_vaddr) { ++witnesses; thunk=stub.thunk_vaddr; }
     if(witnesses!=1 || !FexGuest::LoaderReadStub(authority,thunk,name)) return "LOADER_OLD_DATA_SELF_GOT_WITNESS";
     LOGF("LOADER_OLD_DATA_SELF_GOT program=%d index=%llu destination=%llx got=%llx bytes=%llx witness_thunk=%llx cell_read=0\n",p->unique_id,(unsigned long long)row.index,(unsigned long long)at,(unsigned long long)got_start,(unsigned long long)got_size,(unsigned long long)thunk);
    } else if(h->e_shnum && !sections) return "LOADER_OLD_DATA_SECTION_HEADERS";
    if(sections) for(uint16_t i=0;i<h->e_shnum;++i) {
     const auto& section=sections[i];
     // PROGBITS and NOBITS carry ordinary data/code; all other mapped section types are conservatively metadata.
     if(section.sh_type!=0 && section.sh_type!=1 && section.sh_type!=SHT_NOBITS && file_overlap(section.sh_offset,section.sh_size)) return "LOADER_OLD_DATA_SECTION_METADATA";
    }
   }
   for(uint16_t i=0;i<h->e_phnum;++i) {
    const auto& seg=ph[i];
    // GNU_RELRO is a protection overlay; OS_RELRO is a mapped segment in this loader.
    if(seg.p_type==PT_LOAD || seg.p_type==PT_OS_RELRO || seg.p_type==0x6474e552) continue;
    if(file_overlap(seg.p_offset,seg.p_filesz) || overlaps(seg.p_vaddr,seg.p_memsz)) return "LOADER_OLD_DATA_METADATA_OVERLAP";
   }
   const auto& d=*p->dynamic_info;
   for(const auto [os,standard,size]:{std::tuple{DT_OS_STRTAB,DT_STRTAB,d.str_table_size},std::tuple{DT_OS_SYMTAB,DT_SYMTAB,d.symbol_table_total_size},std::tuple{DT_OS_RELA,DT_RELA,d.rela_table_total_size},std::tuple{DT_OS_JMPREL,DT_JMPREL,d.jmprela_table_size},std::tuple{DT_OS_HASH,DT_HASH,d.hash_table_size}}) {
    if(const auto* tag=p->elf->GetDynValue(os)) {
     bool translated=false;
     for(uint16_t i=0;i<h->e_phnum;++i) if(ph[i].p_type==PT_OS_DYNLIBDATA) {
      if(tag->d_un.d_ptr>ph[i].p_filesz || size>ph[i].p_filesz-tag->d_un.d_ptr || ph[i].p_offset>UINT64_MAX-tag->d_un.d_ptr || (!size && os==DT_OS_HASH)) return "LOADER_OLD_DATA_METADATA_BOUNDS";
      if(file_overlap(ph[i].p_offset+tag->d_un.d_ptr,size)) return "LOADER_OLD_DATA_TABLE_OVERLAP";
      translated=true;
     }
     if(!translated) return "LOADER_OLD_DATA_METADATA_TRANSLATION";
    } else if(const auto* tag=p->elf->GetDynValue(standard)) {
     if((!size && standard==DT_HASH) || (size && (tag->d_un.d_ptr>p->mapped_size || size>p->mapped_size-tag->d_un.d_ptr))) return "LOADER_OLD_DATA_METADATA_BOUNDS";
     if(overlaps(tag->d_un.d_ptr,size)) return "LOADER_OLD_DATA_TABLE_OVERLAP";
    }
   }
   for(const auto [address,size]:{std::pair{d.init_vaddr,uint64_t{1}},std::pair{d.fini_vaddr,uint64_t{1}},std::pair{d.init_array_vaddr,d.init_array_size},std::pair{d.fini_array_vaddr,d.fini_array_size},std::pair{d.preinit_array_vaddr,d.preinit_array_size}}) if(address && overlaps(address,size)) return "LOADER_OLD_DATA_INIT_OVERLAP";
   if(p->tls.image_size && p->tls.image_vaddr && (p->tls.image_size>UINT64_MAX-p->tls.image_vaddr || (at<p->tls.image_vaddr+p->tls.image_size && p->tls.image_vaddr<at+8))) return "LOADER_OLD_DATA_TLS_OVERLAP";
  }
  if(covering!=1) return "LOADER_OLD_DATA_DATA_COVERAGE";
  if(!FexGuest::LoaderReadAllows(authority,at,8)) return "LOADER_READ_RESOURCE_OVERLAP";
 }
 return nullptr;
}
const char* RuntimeLinker::StagePreparedCandidate(const FexGuest::LoaderAuthority& authority,PreparedModule& candidate,const CandidateBindings& bindings,std::chrono::steady_clock::time_point deadline) {
 if(!FexGuest::LoaderReadHeldGuest(authority) || bindings.owner!=&candidate || !bindings.complete || !bindings.plan_complete || bindings.processed!=bindings.total || candidate.staging) return "STAGING_OWNER_REFUSED";
 std::vector<Libs::LibKernel::Memory::LoaderStagingSpan> spans;
 uint64_t search=0,size=0;
 std::string name;
 {
  Common::LockGuard lock(m_mutex);
  if(!candidate.elf || !candidate.elf->IsFrozen() || !candidate.size || candidate.size>UINT64_MAX-0x3fff) return "STAGING_IMAGE_REFUSED";
  size=AlignUp(candidate.size,uint64_t{0x4000}); search=g_desired_base_addr; name=Common::PathToString(candidate.path.filename());
  const auto* h=candidate.elf->GetEhdr(); const auto* ph=candidate.elf->GetPhdr();
  if(!h || !ph) return "STAGING_HEADERS_REFUSED";
  spans.reserve(h->e_phnum);
  for(uint16_t i=0;i<h->e_phnum;++i) {
   const auto& seg=ph[i];
   if(seg.p_type!=PT_LOAD && seg.p_type!=PT_OS_RELRO) continue;
   if(seg.p_vaddr>size || seg.p_memsz>size-seg.p_vaddr || seg.p_filesz>seg.p_memsz) return "STAGING_SPAN_BOUNDS";
   if(!seg.p_filesz) continue;
   const auto* bytes=candidate.elf->FrozenTable(seg.p_vaddr,seg.p_filesz,false);
   if(!bytes) return "STAGING_SOURCE_REFUSED";
   for(const auto& span:spans) if(seg.p_vaddr<span.offset+span.size && span.offset<seg.p_vaddr+seg.p_filesz) return "STAGING_COPY_OVERLAP";
   spans.push_back({seg.p_vaddr,seg.p_filesz,bytes});
  }
  candidate.staging=std::make_unique<Libs::LibKernel::Memory::LoaderPrivateStaging>();
 }
 return Libs::LibKernel::Memory::StageLoaderPrivate(authority,search,size,name.c_str(),spans,deadline,*candidate.staging);
}

static int64_t CandidateAddend(const Elf64_Rela& record) { return record.GetType()==R_X86_64_GLOB_DAT || record.GetType()==R_X86_64_JUMP_SLOT ? 0 : record.r_addend; }
static bool AddSigned(uint64_t base,int64_t addend,uint64_t& value) {
 if(addend>=0) { const auto delta=static_cast<uint64_t>(addend); if(delta>UINT64_MAX-base) return false; value=base+delta; }
 else { const auto delta=uint64_t(-(addend+1))+1; if(delta>base) return false; value=base-delta; }
 return true;
}
const char* RuntimeLinker::ValidateOldDataPreimageLocked(const FexGuest::LoaderAuthority& authority,const LoaderOldDataRecord& row,const std::filesystem::path& program_path,uint64_t observed) {
 if(row.symbol.GetType()==STT_OBJECT) {
  if(!g_invalid_memory || observed!=g_invalid_memory) return "OLDDATA_OBJECT_PREIMAGE";
 } else {
  unsigned matches=0;
  const auto path=Common::PathToString(program_path);
  const auto type=row.symbol.GetType()==STT_FUNC ? SymbolType::Func : SymbolType::NoType;
  for(const auto& stub:g_stubbed_imports) if(stub.patch_vaddr==row.destination && stub.thunk_vaddr==observed && stub.index==row.index && stub.program==path && stub.name==row.resolution.current.name && stub.type==type && stub.bind==(row.symbol.GetBind()==STB_GLOBAL ? BindType::Global : BindType::Weak)) ++matches;
  if(matches!=1 || !FexGuest::LoaderReadStub(authority,observed,row.resolution.current.name)) return "OLDDATA_STUB_PREIMAGE";
 }
 return nullptr;
}
const char* RuntimeLinker::PlanLoaderOldData(const FexGuest::LoaderAuthority& authority,const PreparedModule& candidate,std::chrono::steady_clock::time_point deadline,LoaderOldDataPlan& out) {
 out.ready=false;
 if(!FexGuest::LoaderReadHeldGuest(authority)) return "OLDDATA_AUTHORITY";
 try {
  Common::LockGuard lock(m_mutex);
  if(!candidate.elf || !candidate.info || !candidate.exports || !candidate.staging || !candidate.staging->relocations_complete || !candidate.staging->retained) return "OLDDATA_CANDIDATE";
  out.linker=this; out.authority_owner=&authority; out.candidate_elf=candidate.elf.get(); out.candidate_info=candidate.info.get(); out.candidate_path=candidate.path;
  out.candidate_base=candidate.staging->base; out.candidate_size=candidate.size;
  out.owners.clear(); out.inventory.clear(); out.stores.clear(); out.values.clear(); out.consumed=false;
  for(auto* p:m_programs) {
   if(!p || p->rt!=this || !p->elf || !p->dynamic_info || !p->export_symbols || !Common::GuestMemory::Valid(p->base_vaddr,p->mapped_size)) return "OLDDATA_PROGRAM";
   const auto& d=*p->dynamic_info;
   const auto nr=d.rela_table_total_size/sizeof(Elf64_Rela),nj=d.jmprela_table_size/sizeof(Elf64_Rela),ns=d.symbol_table_total_size/sizeof(Elf64_Sym);
   if(d.rela_table_entry_size!=sizeof(Elf64_Rela) || d.symbol_table_entry_size!=sizeof(Elf64_Sym) || d.rela_table_total_size%sizeof(Elf64_Rela) || d.jmprela_table_size%sizeof(Elf64_Rela) || d.symbol_table_total_size%sizeof(Elf64_Sym) || std::max<uint64_t>(1,nr)!=d.owned_rela.size() || std::max<uint64_t>(1,nj)!=d.owned_jmprela.size() || ns!=d.owned_symbols.size() || nr>UINT32_MAX || nj>UINT32_MAX || d.rela_table!=d.owned_rela.data() || d.jmprela_table!=d.owned_jmprela.data() || d.symbol_table!=d.owned_symbols.data() || d.str_table!=d.owned_strings.data() || d.str_table_size!=d.owned_strings.size() || (nr+nj+7)/8>p->rela_bits.size()) return "OLDDATA_TABLE_OWNERSHIP";
   for(const auto& sym:d.owned_symbols) if(sym.st_name>=d.str_table_size || !std::memchr(d.str_table+sym.st_name,0,d.str_table_size-sym.st_name)) return "OLDDATA_STRING";
   LoaderOldDataPlan::Owner owner;
   owner.program=p; owner.elf=p->elf.get(); owner.info=p->dynamic_info.get(); owner.exports=p->export_symbols.get(); owner.id=p->unique_id; owner.base=p->base_vaddr; owner.size=p->mapped_size; owner.path=p->file_name;
   owner.rela.assign(d.owned_rela.begin(),d.owned_rela.begin()+nr); owner.jmprela.assign(d.owned_jmprela.begin(),d.owned_jmprela.begin()+nj); owner.symbols=d.owned_symbols; owner.strings.assign(d.str_table,d.str_table+d.str_table_size); owner.bits=p->rela_bits;
   out.owners.push_back(std::move(owner));
   const char* error=nullptr;
   ForEachRelocation(p,[&](const Elf64_Rela* r,uint32_t index,bool plt) {
    if(error) return;
    if(std::chrono::steady_clock::now()>=deadline) { error="OLDDATA_DEADLINE"; return; }
    LoaderOldDataRecord row; row.program_id=p->unique_id; row.program_base=p->base_vaddr; row.index=index; row.jmprela=plt; row.global_bit=index+(plt ? nr : 0); row.bit=(p->rela_bits[row.global_bit/8]>>(row.global_bit%8))&1; row.record=*r;
    const auto type=r->GetType();
    if(type==R_X86_64_RELATIVE || type==R_X86_64_DTPMOD64) { out.inventory.push_back(std::move(row)); return; }
    if(type!=R_X86_64_64 && type!=R_X86_64_GLOB_DAT && type!=R_X86_64_JUMP_SLOT) { error="OLDDATA_RELOCATION_TYPE"; return; }
    if(r->GetSymbol()>=ns) { error="OLDDATA_SYMBOL_INDEX"; return; }
    row.symbol=d.symbol_table[r->GetSymbol()]; row.name=d.str_table+row.symbol.st_name;
    if(row.symbol.GetBind()==STB_LOCAL) { out.inventory.push_back(std::move(row)); return; }
    if((row.symbol.GetBind()!=STB_GLOBAL && row.symbol.GetBind()!=STB_WEAK) || (row.symbol.GetType()!=STT_FUNC && row.symbol.GetType()!=STT_OBJECT && row.symbol.GetType()!=STT_NOTYPE)) { error="OLDDATA_SYMBOL_TYPE"; return; }
    const auto ids=Common::Split(row.name,'#');
    if(ids.size()==3 && (!FindLibrary(d,ids[1]) || !FindModule(d,ids[2]))) { error="OLDDATA_RESOLVER_METADATA"; return; }
    const auto st=row.symbol.GetType()==STT_FUNC ? SymbolType::Func : row.symbol.GetType()==STT_OBJECT ? SymbolType::Object : SymbolType::NoType;
    SymbolRecord current{},next{};
    ResolveLocked(row.name,st,p,&current,&row.resolution.current.bind_self,nullptr,&row.resolution.current);
    ResolveLocked(row.name,st,p,&next,&row.resolution.with_candidate.bind_self,&candidate,&row.resolution.with_candidate);
    out.inventory.push_back(row);
    if(row.resolution.with_candidate.provider!=ResolveProvider::Candidate) return;
    if(row.resolution.current.provider!=ResolveProvider::Unresolved || current.vaddr || row.bit || row.resolution.with_candidate.host || row.resolution.with_candidate.bind_self) { error="OLDDATA_RESOLUTION_CHANGE_REFUSED"; return; }
    uint64_t value=0;
    const auto relative=row.resolution.with_candidate.candidate_relative;
    if(relative>=candidate.size || relative>UINT64_MAX-out.candidate_base || !AddSigned(out.candidate_base+relative,CandidateAddend(*r),value) || value<out.candidate_base || value-out.candidate_base>=candidate.size || r->r_offset>UINT64_MAX-p->base_vaddr) { error="OLDDATA_VALUE_RANGE"; return; }
    row.destination=p->base_vaddr+r->r_offset;
    out.stores.push_back(std::move(row)); out.values.push_back(value);
   });
   if(error) return error;
  }
  if(const auto* why=ValidateOldDataDestinationsLocked(authority,out.stores)) return why;
  std::vector<uint64_t> cells;
  cells.reserve(out.stores.size());
  for(size_t i=0;i<out.stores.size();++i) {
   auto& row=out.stores[i];
   const auto page_size=uint64_t(getpagesize()),page=row.destination-row.destination%page_size;
   if(!FexGuest::LoaderReadAllows(authority,page,page_size)) return "OLDDATA_PAGE_EXCLUSION";
   bool renderer=false;
   if(const auto* why=Libs::LibKernel::Memory::ReadLoaderMemory8(authority,row.destination,row.preimage,renderer)) return why;
   const auto owner=std::find_if(out.owners.begin(),out.owners.end(),[&](const auto& p) { return p.id==row.program_id && p.base==row.program_base; });
   if(owner==out.owners.end()) return "OLDDATA_OWNER";
   if(const auto* why=ValidateOldDataPreimageLocked(authority,row,owner->path,row.preimage)) return why;
   if(row.preimage==out.values[i]) return "OLDDATA_STORE_NOT_NEEDED";
   cells.push_back(row.destination);
  }
  std::sort(cells.begin(),cells.end());
  for(size_t i=1;i<cells.size();++i) if(cells[i]-cells[i-1]<8) return "OLDDATA_CELL_OVERLAP";
  // Even an unchanged relocation must not alias a selected cell.
  for(const auto& row:out.inventory) {
   if(row.record.r_offset>UINT64_MAX-row.program_base) return "OLDDATA_OFFSET_OVERFLOW";
   const auto at=row.program_base+row.record.r_offset;
   for(const auto& selected:out.stores) if(at<=UINT64_MAX-8 && at<selected.destination+8 && selected.destination<at+8 && (row.program_id!=selected.program_id || row.jmprela!=selected.jmprela || row.index!=selected.index)) return "OLDDATA_RECORD_ALIAS";
  }
  out.ready=true;
  return nullptr;
 } catch(...) { return "OLDDATA_PLAN_EXCEPTION"; }
}

const char* RuntimeLinker::CommitLoaderOldData(const FexGuest::LoaderAuthority& authority,Program* installed,std::chrono::steady_clock::time_point deadline,LoaderOldDataPlan& plan) {
 bool effect=false;
 const auto fail=[&](const char* why) -> const char* { if(effect) std::_Exit(77); return why; };
 try {
  if(!FexGuest::LoaderReadHeldGuest(authority) || !plan.ready || plan.consumed || plan.linker!=this || plan.authority_owner!=&authority) return "OLDDATA_PLAN_AUTHORITY";
  std::vector<Program*> targets;
  targets.reserve(plan.stores.size());
  const auto generation=Libs::LibKernel::Memory::VmGeneration();
  {
   Common::LockGuard lock(m_mutex);
   if(std::find(m_programs.begin(),m_programs.end(),installed)==m_programs.end() || !installed || installed->rt!=this || installed->elf.get()!=plan.candidate_elf || installed->dynamic_info.get()!=plan.candidate_info || installed->base_vaddr!=plan.candidate_base || installed->base_size!=plan.candidate_size || installed->file_name!=plan.candidate_path || m_programs.size()!=plan.owners.size()+1) return "OLDDATA_INSTALLED_IDENTITY";
   for(const auto& owner:plan.owners) {
    if(std::find(m_programs.begin(),m_programs.end(),owner.program)==m_programs.end() || owner.program==installed) return "OLDDATA_OLD_PROGRAM_SET";
    const auto* p=owner.program;
    if(p->rt!=this || p->unique_id!=owner.id || p->base_vaddr!=owner.base || p->mapped_size!=owner.size || p->elf.get()!=owner.elf || p->dynamic_info.get()!=owner.info || p->export_symbols.get()!=owner.exports || p->file_name!=owner.path || p->rela_bits!=owner.bits) return "OLDDATA_OLD_IDENTITY";
    const auto& d=*p->dynamic_info;
    if(d.rela_table_entry_size!=sizeof(Elf64_Rela) || d.symbol_table_entry_size!=sizeof(Elf64_Sym) || d.rela_table_total_size!=owner.rela.size()*sizeof(Elf64_Rela) || d.jmprela_table_size!=owner.jmprela.size()*sizeof(Elf64_Rela) || d.symbol_table_total_size!=owner.symbols.size()*sizeof(Elf64_Sym) || d.owned_strings.size()!=owner.strings.size() || d.owned_rela.size()!=std::max<size_t>(1,owner.rela.size()) || d.owned_jmprela.size()!=std::max<size_t>(1,owner.jmprela.size()) || d.owned_symbols.size()!=owner.symbols.size() || d.str_table_size!=owner.strings.size() || d.str_table!=d.owned_strings.data() || d.rela_table!=d.owned_rela.data() || d.jmprela_table!=d.owned_jmprela.data() || d.symbol_table!=d.owned_symbols.data()) return "OLDDATA_TABLE_CHANGED";
    if((!owner.rela.empty() && std::memcmp(d.rela_table,owner.rela.data(),owner.rela.size()*sizeof(Elf64_Rela))) || (!owner.jmprela.empty() && std::memcmp(d.jmprela_table,owner.jmprela.data(),owner.jmprela.size()*sizeof(Elf64_Rela))) || (!owner.symbols.empty() && std::memcmp(d.symbol_table,owner.symbols.data(),owner.symbols.size()*sizeof(Elf64_Sym))) || (!owner.strings.empty() && std::memcmp(d.str_table,owner.strings.data(),owner.strings.size()))) return "OLDDATA_RECORD_CHANGED";
   }
   // Re-resolve every old symbolic relocation, including records requiring no store.
   for(const auto& row:plan.inventory) {
    if(std::chrono::steady_clock::now()>=deadline) return "OLDDATA_DEADLINE";
    if(row.record.GetType()==R_X86_64_RELATIVE || row.record.GetType()==R_X86_64_DTPMOD64 || row.symbol.GetBind()==STB_LOCAL) continue;
    const auto owner=std::find_if(plan.owners.begin(),plan.owners.end(),[&](const auto& p) { return p.id==row.program_id && p.base==row.program_base; });
    if(owner==plan.owners.end()) return "OLDDATA_INVENTORY_OWNER";
    const auto type=row.symbol.GetType()==STT_FUNC ? SymbolType::Func : row.symbol.GetType()==STT_OBJECT ? SymbolType::Object : SymbolType::NoType;
    SymbolRecord now{}; ResolvePreviewResult proof;
    ResolveLocked(row.name,type,owner->program,&now,&proof.bind_self,nullptr,&proof);
    const auto& expected=row.resolution.with_candidate;
    const bool added=expected.provider==ResolveProvider::Candidate;
    if(proof.provider!=(added ? ResolveProvider::Program : expected.provider) || proof.program_id!=(added ? installed->unique_id : expected.program_id) || proof.host!=expected.host || proof.bind_self!=expected.bind_self || proof.name!=expected.name || proof.address!=(added ? plan.candidate_base+expected.candidate_relative : expected.address)) return "OLDDATA_INVENTORY_RESOLUTION_CHANGED";
   }
   if(const auto* why=ValidateOldDataDestinationsLocked(authority,plan.stores)) return why;
   for(size_t i=0;i<plan.stores.size();++i) {
    const auto& row=plan.stores[i];
    const auto owner=std::find_if(plan.owners.begin(),plan.owners.end(),[&](const auto& p) { return p.id==row.program_id && p.base==row.program_base; });
    if(owner==plan.owners.end()) return "OLDDATA_TARGET_OWNER";
    auto* p=owner->program;
    const auto type=row.symbol.GetType()==STT_FUNC ? SymbolType::Func : row.symbol.GetType()==STT_OBJECT ? SymbolType::Object : SymbolType::NoType;
    SymbolRecord now{}; ResolvePreviewResult proof;
    ResolveLocked(row.name,type,p,&now,&proof.bind_self,nullptr,&proof);
    uint64_t value=0;
    if(proof.provider!=ResolveProvider::Program || proof.program_id!=installed->unique_id || proof.host || proof.bind_self!=row.resolution.with_candidate.bind_self || proof.name!=row.resolution.with_candidate.name || proof.address!=plan.candidate_base+row.resolution.with_candidate.candidate_relative || !AddSigned(proof.address,CandidateAddend(row.record),value) || value!=plan.values[i]) return "OLDDATA_RESOLVER_CHANGED";
    uint64_t before=0; bool renderer=false;
    if(const auto* why=Libs::LibKernel::Memory::ReadLoaderMemory8(authority,row.destination,before,renderer)) return why;
    if(before!=row.preimage || before==value) return "OLDDATA_PREIMAGE_CHANGED";
    if(const auto* why=ValidateOldDataPreimageLocked(authority,row,owner->path,before)) return why;
    targets.push_back(p);
   }
   if(std::chrono::steady_clock::now()>=deadline || Libs::LibKernel::Memory::VmGeneration()!=generation) return "OLDDATA_COMMIT_CHANGED";
   plan.consumed=true;
  }
  const auto cell_current=[&](size_t i) {
   const auto& row=plan.stores[i]; const auto* p=targets[i];
   if(std::find(m_programs.begin(),m_programs.end(),p)==m_programs.end()) return false;
   const auto owner=std::find_if(plan.owners.begin(),plan.owners.end(),[&](const auto& o) { return o.program==p; });
   if(owner==plan.owners.end() || p->rt!=this || p->unique_id!=row.program_id || p->base_vaddr!=row.program_base || p->elf.get()!=owner->elf || p->dynamic_info.get()!=owner->info || row.global_bit/8>=p->rela_bits.size() || (p->rela_bits[row.global_bit/8]&(1u<<(row.global_bit%8)))) return false;
   const auto& d=*p->dynamic_info; const auto& records=row.jmprela ? d.owned_jmprela : d.owned_rela;
   return row.index<records.size() && !std::memcmp(&records[row.index],&row.record,sizeof(Elf64_Rela)) && row.record.GetSymbol()<d.owned_symbols.size() && !std::memcmp(&d.owned_symbols[row.record.GetSymbol()],&row.symbol,sizeof(Elf64_Sym));
  };
  // E excludes loader mutation; CP must run without the linker mutex held.
  for(size_t i=0;i<plan.stores.size();++i) {
   const auto& row=plan.stores[i];
   {
    Common::LockGuard lock(m_mutex);
    if(!cell_current(i)) return fail("OLDDATA_BIT_CHANGED");
   }
   if(const auto* why=Libs::LibKernel::Memory::WriteLoaderMemory8(authority,row.destination,row.preimage,plan.values[i],generation,deadline)) return fail(why);
   effect=true;
   {
    Common::LockGuard lock(m_mutex);
    auto* p=targets[i];
    if(!cell_current(i)) return fail("OLDDATA_BIT_POST_STORE");
    p->rela_bits[row.global_bit/8]|=1u<<(row.global_bit%8);
   }
  }
  plan.ready=false;
  return nullptr;
 } catch(...) { return fail("OLDDATA_COMMIT_EXCEPTION"); }
}
const char* RuntimeLinker::RelocatePreparedCandidate(const FexGuest::LoaderAuthority& authority,PreparedModule& candidate,CandidateBindings& bindings,std::chrono::steady_clock::time_point deadline) {
 if(!FexGuest::LoaderReadHeldGuest(authority) || bindings.owner!=&candidate || !bindings.complete || !bindings.plan_complete || bindings.processed!=bindings.total || bindings.decisions.size()!=bindings.total || !candidate.staging || !candidate.staging->complete) return "CANDIDATE_RELOCATION_OWNER";
 try {
  std::vector<Libs::LibKernel::Memory::LoaderRelocationCell> cells;
  cells.reserve(bindings.total);
  {
   Common::LockGuard lock(m_mutex);
   const auto& d=*candidate.info;
   const auto nr=d.rela_table_total_size/sizeof(Elf64_Rela),nj=d.jmprela_table_size/sizeof(Elf64_Rela);
   if(bindings.total!=nr+nj) return "CANDIDATE_RELOCATION_COUNT";
   for(size_t ordinal=0;ordinal<bindings.decisions.size();++ordinal) {
    auto& decision=bindings.decisions[ordinal];
    const bool plt=ordinal>=nr; const auto index=plt ? ordinal-nr : ordinal;
    bindings.first_index=index; bindings.first_jmprela=plt;
    if(std::chrono::steady_clock::now()>=deadline) return "CANDIDATE_RELOCATION_DEADLINE";
    if(decision.jmprela!=plt || decision.index!=index) return "CANDIDATE_RELOCATION_ORDER";
    const auto& record=plt ? d.owned_jmprela[index] : d.owned_rela[index];
    if(record.r_offset!=decision.offset || candidate.staging->size<8 || decision.offset>candidate.staging->size-8 || decision.offset>UINT64_MAX-candidate.staging->base) return "CANDIDATE_RELOCATION_CELL";
    uint64_t value=decision.value;
    if(decision.need==CandidateBindingNeed::GuestStore && decision.resolution.provider==ResolveProvider::Candidate) {
     const auto relative=decision.resolution.candidate_relative;
     if(relative>=candidate.size || relative>UINT64_MAX-candidate.staging->base || !AddSigned(candidate.staging->base+relative,CandidateAddend(record),value) || value<candidate.staging->base || value-candidate.staging->base>=candidate.size || !Common::GuestMemory::Valid(value,1)) return "CANDIDATE_RELOCATION_ARITHMETIC";
    } else if(decision.need==CandidateBindingNeed::GuestStore) {
     if(!decision.provider || std::find(m_programs.begin(),m_programs.end(),decision.provider)==m_programs.end() || decision.provider->unique_id!=decision.resolution.program_id || decision.provider->base_vaddr!=decision.provider_base) return "CANDIDATE_RELOCATION_PROVIDER_CHANGED";
    } else if(decision.need==CandidateBindingNeed::HleThunk) {
     uint64_t slot=0,available=0;
     if(const auto* why=FexGuest::LookupLoaderImport(decision.symbol,&authority,slot,available)) return why;
     if(slot!=value) return "CANDIDATE_RELOCATION_IMPORT_CHANGED";
    } else if(decision.need==CandidateBindingNeed::ObjectMirror) {
     uint64_t slot=0;
     if(const auto* why=LookupHostObject(decision.symbol,CandidateAddend(record),slot,true)) return why;
     if(!slot || slot!=value) return "CANDIDATE_RELOCATION_OBJECT_CHANGED";
    } else return "CANDIDATE_RELOCATION_UNRESOLVED";
    decision.value=value; cells.push_back({decision.offset,value});
   }
  }
  auto proof=std::make_unique<CandidateBindings>(bindings);
  if(const auto* why=Libs::LibKernel::Memory::RelocateLoaderPrivate(authority,cells,deadline,*candidate.staging)) return why;
  candidate.relocated_bindings=std::move(proof);
  return nullptr;
 } catch(...) { return "CANDIDATE_RELOCATION_POST_EFFECT_EXCEPTION"; }
}
const char* RuntimeLinker::AdoptPreparedCandidate(const FexGuest::LoaderAuthority& authority,PreparedModule& candidate,std::chrono::steady_clock::time_point deadline,Program*& out) {
 out=nullptr;
 if(!FexGuest::LoaderReadHeldGuest(authority)) return "ADOPTION_AUTHORITY";
 bool effect=false;
 try {
  CandidateBindings current;
  if(const auto* why=PreflightCandidateBindings(authority,candidate,deadline,current)) return why;
  Common::LockGuard lock(m_mutex);
  if(!candidate.staging || !candidate.relocated_bindings || !candidate.elf || !candidate.info || !candidate.elf->IsFrozen() || !candidate.elf->IsShared() || !Common::GuestMemory::FexDomain()) return "ADOPTION_OWNER";
  const auto& staging=*candidate.staging;
  const auto& proof=*candidate.relocated_bindings;
  const auto& info=*candidate.info;
  const auto nr=info.rela_table_total_size/sizeof(Elf64_Rela),nj=info.jmprela_table_size/sizeof(Elf64_Rela);
  if(!staging.effect_started || !staging.retained || !staging.complete || !staging.relocations_complete || !staging.base || !candidate.size || staging.base>Common::GuestMemory::Domain || staging.size>Common::GuestMemory::Domain-staging.base || candidate.size>UINT64_MAX-0x3fff || staging.size!=AlignUp(candidate.size,uint64_t{0x4000}) || staging.generation_before==UINT64_MAX || staging.generation!=staging.generation_before+1 || Libs::LibKernel::Memory::VmGeneration()!=staging.generation || !FexGuest::LoaderReadAllows(authority,staging.base,staging.size)) return "ADOPTION_STAGING";
  if(proof.owner!=&candidate || !proof.complete || !proof.plan_complete || proof.total!=nr+nj || proof.processed!=proof.total || proof.decisions.size()!=proof.total || current.total!=proof.total || staging.relocation_stores!=proof.total || staging.relocation_verified!=proof.total) return "ADOPTION_RELOCATION_PROOF";
  for(const auto* program:m_programs) if(program->file_name==candidate.path || (staging.base<program->base_vaddr+program->mapped_size && program->base_vaddr<staging.base+staging.size)) return "ADOPTION_DUPLICATE";
  for(size_t ordinal=0;ordinal<proof.decisions.size();++ordinal) {
   if(std::chrono::steady_clock::now()>=deadline) return "ADOPTION_DEADLINE";
   const auto& old=proof.decisions[ordinal]; const auto& now=current.decisions[ordinal];
   const bool plt=ordinal>=nr; const auto index=plt ? ordinal-nr : ordinal;
   const auto& record=plt ? info.owned_jmprela[index] : info.owned_rela[index];
   if(old.jmprela!=plt || old.index!=index || old.offset!=record.r_offset || now.jmprela!=plt || now.index!=index || now.offset!=old.offset || now.need!=old.need || now.provider!=old.provider || now.provider_base!=old.provider_base || now.resolution.provider!=old.resolution.provider || now.resolution.program_id!=old.resolution.program_id || now.resolution.bind_self!=old.resolution.bind_self || now.resolution.host!=old.resolution.host || now.resolution.candidate_relative!=old.resolution.candidate_relative || old.offset%8 || staging.size<8 || old.offset>staging.size-8) return "ADOPTION_BINDING_CHANGED";
   uint64_t expected=now.value;
   if(now.need==CandidateBindingNeed::GuestStore && now.resolution.provider==ResolveProvider::Candidate) {
    if(now.resolution.candidate_relative>UINT64_MAX-staging.base || !AddSigned(staging.base+now.resolution.candidate_relative,CandidateAddend(record),expected) || expected<staging.base || expected-staging.base>=candidate.size) return "ADOPTION_VALUE_RANGE";
   }
   if(expected!=old.value) return "ADOPTION_VALUE_CHANGED";
   uint64_t observed=0; bool renderer=false;
   if(const auto* why=Libs::LibKernel::Memory::ReadLoaderMemory8(authority,staging.base+old.offset,observed,renderer)) return why;
   if(observed!=old.value) return "ADOPTION_READBACK_CHANGED";
  }
  const auto* header=candidate.elf->GetEhdr(); const auto* segments=candidate.elf->GetPhdr();
  if(!header || !segments || g_program_id_seq==INT32_MAX || staging.base>Common::GuestMemory::Domain || staging.size>Common::GuestMemory::Domain-staging.base) return "ADOPTION_METADATA";
  for(uint16_t i=0;i<header->e_phnum;++i) {
   const auto& segment=segments[i];
   if(segment.p_type==PT_OS_PROCPARAM || (segment.p_type==PT_TLS && (segment.p_offset || segment.p_vaddr || segment.p_paddr || segment.p_filesz || segment.p_memsz || segment.p_align))) return "ADOPTION_TLS_PROCPARAM";
  }
  const auto increment=CODE_BASE_INCR*(1+staging.size/CODE_BASE_INCR);
  const auto desired=std::max(g_desired_base_addr,staging.base);
  if(increment>UINT64_MAX-desired) return "ADOPTION_BASE_OVERFLOW";
  auto owner=std::make_unique<Program>();
  owner->rt=this; owner->file_name=candidate.path;
  owner->export_symbols=std::make_unique<SymbolDatabase>(); owner->import_symbols=std::make_unique<SymbolDatabase>();
  PopulateSymbols(info,staging.base,true,owner->export_symbols.get());
  PopulateSymbols(info,0,false,owner->import_symbols.get());
  owner->rela_bits.resize((proof.total+7u)/8u);
  for(size_t ordinal=0;ordinal<proof.decisions.size();++ordinal) owner->rela_bits[ordinal>>3u]|=1u<<(ordinal&7u);
  owner->fail_if_global_not_resolved=!Common::ToLower(Common::DirectoryWithoutFilename(Common::PathToGenericString(candidate.path))).ends_with("_module/");
  const auto flexible=CalcFlexibleMemorySize(segments,header->e_phnum);
  m_programs.reserve(m_programs.size()+1);
  if(std::chrono::steady_clock::now()>=deadline || !FexGuest::LoaderReadHeldGuest(authority) || Libs::LibKernel::Memory::VmGeneration()!=staging.generation) return "ADOPTION_COMMIT_CHANGED";
  // No VM remap or protection change: DeleteProgram becomes the sole mapping/accounting owner.
  effect=true;
  Libs::LibKernel::Memory::ChargeFlexibleMemory(flexible);
  owner->flexible_size=flexible; owner->base_vaddr=staging.base; owner->base_size=candidate.size;
  owner->base_size_aligned=staging.size; owner->mapped_size=staging.size;
  PublishCodeEnd(*owner);
  owner->elf=std::move(candidate.elf); owner->dynamic_info=std::move(candidate.info);
  owner->unique_id=++g_program_id_seq;
  g_desired_base_addr=desired+increment;
  candidate.staging->retained=false;
  candidate.staging.reset(); candidate.relocated_bindings.reset(); candidate.bindings.reset(); candidate.exports.reset(); candidate.size=0;
  m_programs.push_back(owner.get());
  m_programs_generation.fetch_add(1, std::memory_order_acq_rel);
  out=owner.release();
  return nullptr;
 } catch(...) {
  if(effect) { std::fputs("ADOPTION_POST_EFFECT_FATAL\n",stderr); std::_Exit(77); }
  return "ADOPTION_PREPARATION_EXCEPTION";
 }
}
PreparedModule* RuntimeLinker::RetainedCandidate(const std::filesystem::path& path) {
 Common::LockGuard lock(m_mutex);
 return m_candidate && m_candidate->path==path && m_candidate->elf && m_candidate->elf->IsFrozen() ? m_candidate.get() : nullptr;
}
const char* RuntimeLinker::BootstrapCandidate() {
 bool effect=false;
 try {
  return FexGuest::PreChildModuleLoad::With([&]() -> const char* {
   const auto* mounted=Libs::Sysmodule::NativeModulePath(0x115);
   if(!mounted) return "CANDIDATE_BOOTSTRAP_PATH";
   const char* error=nullptr;
   auto prepared=PrepareModule(Libs::LibKernel::FileSystem::GetRealFilename(mounted),&error);
   if(!prepared) return error ? error : "CANDIDATE_BOOTSTRAP_PREPARATION";
   CandidateBindings bindings;
   {
    Common::LockGuard lock(m_mutex);
    if(m_candidate) return "CANDIDATE_BOOTSTRAP_DUPLICATE";
    if(const auto* why=ClassifyCandidateBindingsLocked(*prepared,std::chrono::steady_clock::time_point::max(),bindings)) return why;
   }
   std::map<std::string,const CandidateBindingDecision*> hle;
   std::map<uint64_t,const CandidateBindingDecision*> objects;
   uint64_t missing_hle=0,available=0,created_hle=0,created_objects=0;
   // Validate the complete host resource set before the first thunk or mirror effect.
   for(const auto& decision:bindings.decisions) {
    const auto& record=decision.jmprela ? prepared->info->owned_jmprela[decision.index] : prepared->info->owned_rela[decision.index];
    const auto addend=CandidateAddend(record);
    if(decision.need==CandidateBindingNeed::UnresolvedStub || decision.need==CandidateBindingNeed::UnresolvedSentinel) return "CANDIDATE_BOOTSTRAP_UNRESOLVED";
    if(decision.need==CandidateBindingNeed::HleThunk) {
     if(addend) return "CANDIDATE_BOOTSTRAP_HLE_ADDEND";
     uint64_t slot=0;
     if(const auto* why=FexGuest::LookupLoaderImport(decision.symbol,nullptr,slot,available)) return why;
     const auto [it,inserted]=hle.emplace(decision.symbol.versioned_name,&decision);
     if(!inserted) {
      const auto& old=it->second->symbol;
      if(old.vaddr!=decision.symbol.vaddr || old.hle_adapter!=decision.symbol.hle_adapter || old.hle_signature!=decision.symbol.hle_signature || old.dbg_name!=decision.symbol.dbg_name) return "CANDIDATE_BOOTSTRAP_HLE_CONFLICT";
     } else if(!slot) ++missing_hle;
    } else if(decision.need==CandidateBindingNeed::ObjectMirror) {
     uint64_t slot=0;
     if(const auto* why=LookupHostObject(decision.symbol,addend,slot,true)) return why;
     if(decision.symbol.dbg_name=="&LibKernel::g_progname") return "CANDIDATE_BOOTSTRAP_OBJECT_CATALOGUE";
     const auto [it,inserted]=objects.emplace(decision.symbol.vaddr,&decision);
     if(!inserted && (it->second->symbol.dbg_name!=decision.symbol.dbg_name || it->second->symbol.hle_object_type!=decision.symbol.hle_object_type)) return "CANDIDATE_BOOTSTRAP_OBJECT_CONFLICT";
    }
   }
   if(missing_hle>available) return "CANDIDATE_BOOTSTRAP_THUNK_CAPACITY";
   for(const auto& [name,decision]:hle) {
    uint64_t slot=0,capacity=0;
    if(const auto* why=FexGuest::LookupLoaderImport(decision->symbol,nullptr,slot,capacity)) { if(effect) std::_Exit(77); return why; }
    if(!slot) {
     effect=true;
     slot=FexGuest::AddImportThunk(decision->symbol.vaddr,decision->symbol.hle_adapter,name,decision->symbol.dbg_name,decision->symbol.hle_signature);
     if(!slot) std::_Exit(77);
     ++created_hle;
    }
    std::fprintf(stderr,"CANDIDATE_BOOTSTRAP_HLE name=%s slot=%llx initial_views=1\n",name.c_str(),(unsigned long long)slot);
   }
   for(const auto& [host,decision]:objects) {
    uint64_t slot=0;
    if(const auto* why=LookupHostObject(decision->symbol,0,slot,true)) { if(effect) std::_Exit(77); return why; }
    if(!slot) {
     effect=true;
     slot=ProjectHostObject(decision->symbol,0,&error,true);
     if(!slot || error) std::_Exit(77);
     ++created_objects;
    }
    std::fprintf(stderr,"CANDIDATE_BOOTSTRAP_OBJECT name=%s guest=%llx logical_size=%llu initial_views=1\n",decision->symbol.dbg_name.c_str(),(unsigned long long)slot,(unsigned long long)g_hle_object_mirrors.at(host).logical_size);
   }
   { Common::LockGuard lock(m_mutex); m_candidate=std::move(prepared); }
   std::fprintf(stderr,"CANDIDATE_BOOTSTRAP_COMPLETE distinct_hle=%zu created_hle=%llu reused_hle=%llu distinct_objects=%zu created_objects=%llu reused_objects=%llu initial_views=1 candidate_program_published=0\n",hle.size(),(unsigned long long)created_hle,(unsigned long long)(hle.size()-created_hle),objects.size(),(unsigned long long)created_objects,(unsigned long long)(objects.size()-created_objects));
   return nullptr;
  });
 } catch(...) { if(effect) { std::fputs("CANDIDATE_BOOTSTRAP_POST_EFFECT_FATAL guest_entered=0\n",stderr); std::_Exit(77); } return "CANDIDATE_BOOTSTRAP_EXCEPTION"; }
}
const char* RuntimeLinker::PreflightCandidateBindings(const FexGuest::LoaderAuthority& authority,const PreparedModule& candidate,std::chrono::steady_clock::time_point deadline,CandidateBindings& out) {
 if(!FexGuest::LoaderReadHeldGuest(authority)) return "CANDIDATE_BINDINGS_AUTHORITY";
 try {
  Common::LockGuard lock(m_mutex);
  if(const auto* why=ClassifyCandidateBindingsLocked(candidate,deadline,out)) return why;
  std::vector<uint64_t> cells,hle,objects; cells.reserve(out.total);
  const auto* header=candidate.elf->GetEhdr(); const auto* segments=candidate.elf->GetPhdr();
  if(!header || !segments || candidate.size<8) return "CANDIDATE_PLAN_HEADERS";
  for(auto& decision:out.decisions) {
   out.first_index=decision.index; out.first_jmprela=decision.jmprela;
   if(std::chrono::steady_clock::now()>=deadline) return "CANDIDATE_BINDINGS_DEADLINE";
   const auto& record=decision.jmprela ? candidate.info->owned_jmprela[decision.index] : candidate.info->owned_rela[decision.index];
   if(decision.offset%8 || decision.offset>candidate.size-8) return "CANDIDATE_CELL_BOUNDS";
   bool covered=false;
   for(uint16_t i=0;i<header->e_phnum;++i) {
    const auto& segment=segments[i];
    if((segment.p_type==PT_LOAD || segment.p_type==PT_OS_RELRO) && decision.offset>=segment.p_vaddr && segment.p_memsz>=8 && decision.offset-segment.p_vaddr<=segment.p_memsz-8) covered=true;
   }
   if(!covered) return "CANDIDATE_CELL_SEGMENT";
   cells.push_back(decision.offset);
   const auto addend=CandidateAddend(record);
   if(decision.need==CandidateBindingNeed::HleThunk) {
    if(addend) return "CANDIDATE_HLE_ADDEND";
    uint64_t available=0;
    if(const auto* why=FexGuest::LookupLoaderImport(decision.symbol,&authority,decision.value,available)) return why;
    hle.push_back(decision.value);
   } else if(decision.need==CandidateBindingNeed::ObjectMirror) {
    if(const auto* why=LookupHostObject(decision.symbol,addend,decision.value,true)) return why;
    if(!decision.value) return "CANDIDATE_OBJECT_MISSING";
    objects.push_back(decision.symbol.vaddr);
   } else if(decision.need!=CandidateBindingNeed::GuestStore) return "CANDIDATE_UNRESOLVED";
   else if(decision.resolution.provider==ResolveProvider::Program) {
    if(!decision.provider || std::find(m_programs.begin(),m_programs.end(),decision.provider)==m_programs.end() || decision.provider->unique_id!=decision.resolution.program_id || decision.provider->base_vaddr!=decision.provider_base || decision.resolution.address<decision.provider_base || decision.resolution.address-decision.provider_base>=decision.provider->mapped_size || !AddSigned(decision.resolution.address,addend,decision.value) || decision.value<decision.provider_base || decision.value-decision.provider_base>=decision.provider->mapped_size || !Common::GuestMemory::Valid(decision.value,1)) return "CANDIDATE_PROVIDER_BOUNDS";
   } else if(decision.resolution.provider!=ResolveProvider::Candidate) return "CANDIDATE_PROVIDER_REFUSED";
   else if(decision.resolution.candidate_relative>=candidate.size) return "CANDIDATE_SYMBOL_BOUNDS";
  }
  std::sort(cells.begin(),cells.end());
  for(size_t i=1;i<cells.size();++i) if(cells[i]-cells[i-1]<8) return "CANDIDATE_CELL_OVERLAP";
  std::sort(hle.begin(),hle.end()); out.distinct_hle=std::unique(hle.begin(),hle.end())-hle.begin();
  std::sort(objects.begin(),objects.end()); out.distinct_objects=std::unique(objects.begin(),objects.end())-objects.begin();
  out.plan_complete=true;
  out.first_index=0; out.first_jmprela=false;
  return nullptr;
 } catch(...) { return "CANDIDATE_PLAN_EXCEPTION"; }
}
const char* RuntimeLinker::ClassifyCandidateBindingsLocked(const PreparedModule& candidate,std::chrono::steady_clock::time_point deadline,CandidateBindings& out) {
 out={}; out.owner=&candidate;
 try {
  if(!candidate.info || !candidate.exports || !candidate.elf) return "CANDIDATE_BINDINGS_OWNER";
  const auto& d=*candidate.info;
  if(!candidate.elf->IsFrozen() || d.rela_table_total_size%sizeof(Elf64_Rela) || d.jmprela_table_size%sizeof(Elf64_Rela) || d.symbol_table_total_size%sizeof(Elf64_Sym) || std::max<uint64_t>(1,d.rela_table_total_size/sizeof(Elf64_Rela))!=d.owned_rela.size() || std::max<uint64_t>(1,d.jmprela_table_size/sizeof(Elf64_Rela))!=d.owned_jmprela.size() || d.symbol_table_total_size/sizeof(Elf64_Sym)!=d.owned_symbols.size() || d.str_table_size!=d.owned_strings.size() || d.rela_table!=d.owned_rela.data() || d.jmprela_table!=d.owned_jmprela.data() || d.symbol_table!=d.owned_symbols.data() || d.str_table!=d.owned_strings.data()) return "CANDIDATE_BINDINGS_TABLES";
  const uint64_t nr=d.rela_table_total_size/sizeof(Elf64_Rela),nj=d.jmprela_table_size/sizeof(Elf64_Rela);
  out.total=nr+nj; out.decisions.reserve(out.total);
  for(unsigned table=0;table<2;++table) for(uint64_t i=0;i<(table ? nj : nr);++i) {
   out.first_index=i; out.first_jmprela=table!=0;
   if(std::chrono::steady_clock::now()>=deadline) return "CANDIDATE_BINDINGS_DEADLINE";
   const auto& record=table ? d.owned_jmprela[i] : d.owned_rela[i];
   CandidateBindingDecision decision; decision.index=i; decision.jmprela=table!=0; decision.offset=record.r_offset;
   const auto relocation=record.GetType();
   if(relocation==R_X86_64_RELATIVE) decision.resolution.provider=ResolveProvider::Candidate;
   else {
    if(relocation!=R_X86_64_64 && relocation!=R_X86_64_GLOB_DAT && relocation!=R_X86_64_JUMP_SLOT) return "CANDIDATE_BINDINGS_TYPE";
    if(record.GetSymbol()>=d.owned_symbols.size()) return "CANDIDATE_BINDINGS_SYMBOL";
    const auto& symbol=d.owned_symbols[record.GetSymbol()];
    if(symbol.GetBind()==STB_LOCAL) {
     if(symbol.GetType()!=STT_FUNC && symbol.GetType()!=STT_OBJECT && symbol.GetType()!=STT_NOTYPE) return "CANDIDATE_BINDINGS_LOCAL_TYPE";
     decision.resolution.provider=ResolveProvider::Candidate; decision.resolution.candidate_relative=symbol.st_value;
    }
    else {
     if(symbol.GetBind()!=STB_GLOBAL && symbol.GetBind()!=STB_WEAK) return "CANDIDATE_BINDINGS_BIND";
     if(symbol.GetType()!=STT_FUNC && symbol.GetType()!=STT_OBJECT && symbol.GetType()!=STT_NOTYPE) return "CANDIDATE_BINDINGS_SYMBOL_TYPE";
     if(symbol.st_name>=d.owned_strings.size() || !std::memchr(d.owned_strings.data()+symbol.st_name,0,d.owned_strings.size()-symbol.st_name)) return "CANDIDATE_BINDINGS_STRING";
     const std::string name=d.owned_strings.data()+symbol.st_name; const auto ids=Common::Split(name,'#');
     if(ids.size()!=3 || !FindLibrary(d,ids[1]) || !FindModule(d,ids[2])) return "CANDIDATE_BINDINGS_METADATA";
     const auto type=symbol.GetType()==STT_FUNC ? SymbolType::Func : symbol.GetType()==STT_OBJECT ? SymbolType::Object : SymbolType::NoType;
     ResolveMetadataLocked(name,type,d,nullptr,&decision.symbol,&decision.resolution.bind_self,&candidate,&decision.resolution);
     if(decision.resolution.provider==ResolveProvider::Unresolved) { decision.need=type==SymbolType::Object ? CandidateBindingNeed::UnresolvedSentinel : CandidateBindingNeed::UnresolvedStub; }
     else if(decision.resolution.host) decision.need=type==SymbolType::Object ? CandidateBindingNeed::ObjectMirror : CandidateBindingNeed::HleThunk;
    }
   }
   if(decision.resolution.provider==ResolveProvider::Program) {
    for(const auto* p:m_programs) if(p && p->unique_id==decision.resolution.program_id) { decision.provider=p; decision.provider_base=p->base_vaddr; break; }
    if(!decision.provider || decision.symbol.host) return "CANDIDATE_PROVIDER_OWNER";
   }
   ++out.counts[static_cast<size_t>(decision.need)]; out.decisions.push_back(std::move(decision)); ++out.processed;
  }
  if(std::chrono::steady_clock::now()>=deadline) return "CANDIDATE_BINDINGS_DEADLINE";
  out.complete=out.processed==out.total;
  if(out.complete) { out.first_index=0; out.first_jmprela=nr==0; }
  return out.complete ? nullptr : "CANDIDATE_BINDINGS_INCOMPLETE";
 } catch(const std::bad_alloc&) { return "CANDIDATE_BINDINGS_ALLOCATION"; }
 catch(...) { return "CANDIDATE_BINDINGS_EXCEPTION"; }
}

#endif

#if defined(KYTY_FEX_GUEST)
bool RuntimeLinker::PreviewResolve(const std::string& name, SymbolType type, int32_t program_id, const PreparedModule& candidate, ResolvePreview& out) {
 Common::LockGuard lock(m_mutex);
 Program* program=nullptr;
 for (auto* p:m_programs) if (p!=nullptr && p->unique_id==program_id) { program=p; break; }
 if (program==nullptr || program->dynamic_info==nullptr || candidate.info==nullptr || candidate.exports==nullptr) return false;
 ResolvePreview result{};
 SymbolRecord current{},with_candidate{};
 ResolveLocked(name,type,program,&current,&result.current.bind_self,nullptr,&result.current);
 ResolveLocked(name,type,program,&with_candidate,&result.with_candidate.bind_self,&candidate,&result.with_candidate);
 out=std::move(result);
 return true;
}
#endif

void RuntimeLinker::ResolveLocked(const std::string& name, SymbolType type, Program* program, SymbolRecord* out_info, bool* bind_self, const PreparedModule* candidate, ResolvePreviewResult* preview) {
 ResolveMetadataLocked(name,type,*program->dynamic_info,program,out_info,bind_self,candidate,preview);
}

void RuntimeLinker::ResolveMetadataLocked(const std::string& name,SymbolType type,const DynamicInfo& requester,const Program* identity,SymbolRecord* out_info,bool* bind_self,const PreparedModule* candidate,ResolvePreviewResult* preview) {
	EXIT_IF(out_info == nullptr);
 const auto selected=[&](const SymbolRecord& rec, ResolveProvider provider, int32_t id=-1) {
  if (preview != nullptr) {
   preview->provider=provider;
   preview->program_id=id;
   preview->host=rec.host;
   preview->name=rec.versioned_name;
   if (provider==ResolveProvider::Candidate) preview->candidate_relative=rec.vaddr;
   else preview->address=rec.vaddr;
  }
 };

	auto ids = Common::Split(name, '#');

	if (bind_self != nullptr) {
		*bind_self = false;
	}

	*out_info = {.name = name, .versioned_name = name};
	if (ids.size() != 3) {
		if (preview != nullptr) {
			preview->name = out_info->versioned_name;
		}
		return;
	}

	// The PS5 binds an import by NID, library name and module name.
	const LibraryId* l = FindLibrary(requester, ids.at(1));
	const ModuleId*  m = FindModule(requester, ids.at(2));
	EXIT_IF(l == nullptr || m == nullptr);

	auto find = [&](const SymbolResolve& key) {
		if (const auto* rec = m_symbols != nullptr ? m_symbols->Find(key) : nullptr; rec != nullptr) {
			*out_info = *rec;
			selected(*rec, ResolveProvider::Hle);
			return true;
		}
		for (auto* p: m_programs) {
			if (const auto* rec = p->export_symbols != nullptr ? p->export_symbols->Find(key) : nullptr;
			    rec != nullptr) {
				*out_info = *rec;
				selected(*rec, ResolveProvider::Program, p->unique_id);
				if (bind_self != nullptr) {
					*bind_self = (p == identity);
				}
				return true;
			}
		}
		if (const auto* rec = candidate != nullptr ? candidate->Exports().Find(key) : nullptr; rec != nullptr) {
			*out_info = *rec;
			selected(*rec, ResolveProvider::Candidate);
			return true;
		}
		return false;
	};

	SymbolResolve sr {ids.at(0), l->name, m->name, type};
	sr.library_version      = l->version;
	sr.module_version_major = m->version_major;
	sr.module_version_minor = m->version_minor;
	// libc exports the LibcInternal functions under the same NIDs; it serves a LibcInternal import
	// nothing else exports.
	if (find(sr) || (l->name == "libSceLibcInternal" && find({sr.name, "libc", "libc", type}))) {
		return;
	}

	// Last resort before a stub: some titles import a function under a library that does not export it
	// (an IL2CPP title imports libc's setenv under its own assembly library). A NID is the hash of the
	// symbol name: bind the first export of that name, HLE libraries first, then the loaded modules,
	// the same precedence as the strict lookup above.
	const auto find_nid = [&]() {
		if (const auto* rec = m_symbols != nullptr ? m_symbols->FindByNid(sr.name, type) : nullptr; rec != nullptr) {
			*out_info = *rec;
			selected(*rec, ResolveProvider::Hle);
			return true;
		}
		for (auto* p: m_programs) {
			if (const auto* rec = p->export_symbols != nullptr ? p->export_symbols->FindByNid(sr.name, type) : nullptr;
			    rec != nullptr) {
				*out_info = *rec;
				selected(*rec, ResolveProvider::Program, p->unique_id);
				if (bind_self != nullptr) {
					*bind_self = (p == identity);
				}
				return true;
			}
		}
		if (const auto* rec = candidate != nullptr ? candidate->Exports().FindByNid(sr.name, type) : nullptr;
		    rec != nullptr) {
			*out_info = *rec;
			selected(*rec, ResolveProvider::Candidate);
			return true;
		}
		return false;
	};
	if (find_nid()) {
		if (preview == nullptr) {
			LOGF("PS5 NID fallback: %s [%s][%s] -> %s %s\n", sr.name.c_str(), l->name.c_str(), m->name.c_str(),
			     out_info->name.c_str(), out_info->dbg_name.c_str());
		}
		return;
	}
	out_info->name           = SymbolDatabase::GenerateName(sr);
	out_info->versioned_name = SymbolDatabase::GenerateVersionedName(sr);
	if (preview != nullptr) {
		preview->name = out_info->versioned_name;
	}
}

uint64_t RuntimeLinker::ReadFromElf(Program* program, uint64_t vaddr) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->base_vaddr == 0 || program->base_size == 0);
	EXIT_IF(program->elf == nullptr);

	uint64_t ret = 0;

	const auto* ehdr = program->elf->GetEhdr();
	const auto* phdr = program->elf->GetPhdr();

	EXIT_IF(phdr == nullptr || ehdr == nullptr);

	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t segment_addr      = phdr[i].p_vaddr + program->base_vaddr;
			uint64_t segment_file_size = phdr[i].p_filesz;

			if (vaddr >= segment_addr && vaddr < segment_addr + segment_file_size) {
				program->elf->LoadSegment(reinterpret_cast<uint64_t>(&ret),
				                          phdr[i].p_offset + vaddr - segment_addr, sizeof(ret));
				break;
			}
		}
	}

	return ret;
}

Program* RuntimeLinker::FindProgramById(int32_t id) {
	Common::LockGuard lock(m_mutex);

	// Id 0 is reserved for main program
	if (id == 0 && !m_programs.empty()) {
		return m_programs.front();
	}

	for (auto* p: m_programs) {
		if (p->unique_id == id) {
			return p;
		}
	}

	return nullptr;
}

#if defined(KYTY_FEX_GUEST)
static auto LockLinkerUntil(Common::Mutex& mutex, std::chrono::steady_clock::time_point deadline) {
	const auto unlock = [](Common::Mutex* held) { held->Unlock(); };
	std::unique_ptr<Common::Mutex, decltype(unlock)> lock(nullptr, unlock);
	while (std::chrono::steady_clock::now() < deadline) {
		if (mutex.TryLock()) {
			lock.reset(&mutex);
			if (std::chrono::steady_clock::now() >= deadline) lock.reset();
			break;
		}
		std::this_thread::yield();
	}
	return lock;
}

bool RuntimeLinker::TryMainProgramUntil(std::chrono::steady_clock::time_point deadline, Program** out) {
	const auto lock = LockLinkerUntil(m_mutex, deadline);
	*out = lock && !m_programs.empty() ? m_programs.front() : nullptr;
	return bool(lock);
}
#endif

std::vector<int32_t> RuntimeLinker::GetProgramIds() {
	Common::LockGuard    lock(m_mutex);
	std::vector<int32_t> ids(m_programs.size());
	std::ranges::transform(m_programs, ids.begin(), &Program::unique_id);
	return ids;
}

Program* RuntimeLinker::FindProgramByFileName(const std::filesystem::path& elf_name) {
	Common::LockGuard lock(m_mutex);

	auto fixed_name = Common::FixFilenameSlash(Common::PathToGenericString(elf_name));
	for (auto* p: m_programs) {
		if (Common::EqualNoCase(Common::FixFilenameSlash(Common::PathToGenericString(p->file_name)),
		                        fixed_name)) {
			return p;
		}
	}

	return nullptr;
}

#if defined(KYTY_FEX_GUEST)
const char* RuntimeLinker::VisitDataSpan(uint64_t address, uint64_t size, const std::function<const char*()>& effect) {
 if (!size || !Common::GuestMemory::Valid(address,size) || !effect) return "ELF_BOUNDS";
 if (!m_mutex.TryLock()) return "ELF_LOADER_BUSY";
 struct Unlock { Common::Mutex& mutex; ~Unlock() { mutex.Unlock(); } } unlock{m_mutex};
 bool covered=false;
 for (const auto* program:m_programs) {
  if (!program || program->rt!=this || !program->elf || !program->mapped_size || !Common::GuestMemory::Valid(program->base_vaddr,program->mapped_size)) return "ELF_PROGRAM_STATE";
  const auto* eh=program->elf->GetEhdr(); const auto* ph=program->elf->GetPhdr();
  if (!eh || !ph) return "ELF_PROGRAM_STATE";
  for (Elf64_Half i=0;i<eh->e_phnum;++i) {
   const auto& segment=ph[i];
   if (!segment.p_memsz || (segment.p_type!=PT_LOAD && segment.p_type!=PT_OS_RELRO)) continue;
   if ((segment.p_align && ((segment.p_align&(segment.p_align-1)) || segment.p_memsz>UINT64_MAX-(segment.p_align-1))) || segment.p_vaddr>program->mapped_size) return "ELF_SEGMENT_BOUNDS";
   const auto bytes=GetAlignedSize(&segment),base=program->base_vaddr+segment.p_vaddr;
   if (!bytes || bytes>program->mapped_size-segment.p_vaddr || !Common::GuestMemory::Valid(base,bytes)) return "ELF_SEGMENT_BOUNDS";
   if ((segment.p_flags&PF_X) && address<base+bytes && base<address+size) return "ELF_EXECUTABLE_SEGMENT";
   if (segment.p_type==PT_LOAD && !(segment.p_flags&PF_X) && address>=base && size<=bytes && address-base<=bytes-size) {
    if (covered) return "ELF_AMBIGUOUS_SEGMENT";
    covered=true;
   }
  }
 }
 return covered ? effect() : "ELF_DATA_COVERAGE";
}
#endif
Program* RuntimeLinker::FindProgramByAddr(uint64_t vaddr) {
	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		const auto* ehdr = p->elf->GetEhdr();
		const auto* phdr = p->elf->GetPhdr();

		EXIT_IF(phdr == nullptr || ehdr == nullptr);

		for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
			if (phdr[i].p_memsz != 0 &&
			    (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
				uint64_t segment_addr = phdr[i].p_vaddr + p->base_vaddr;
				uint64_t segment_size = GetAlignedSize(phdr + i);

				if (vaddr >= segment_addr && vaddr < segment_addr + segment_size) {
					return p;
				}
			}
		}
	}

	return nullptr;
}

#if defined(KYTY_FEX_GUEST)
Program* RuntimeLinker::FindProgramSegmentByAddr(uint64_t vaddr, uint64_t* start, uint64_t* end, uint64_t* generation) {
	Common::LockGuard lock(m_mutex);
	*start = *end = 0;
	*generation = m_programs_generation.load(std::memory_order_relaxed);
	Program* found = nullptr;
	for (auto* p: m_programs) {
		const auto* ehdr = p->elf->GetEhdr();
		const auto* phdr = p->elf->GetPhdr();
		EXIT_IF(phdr == nullptr || ehdr == nullptr);
		for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
			if (phdr[i].p_memsz == 0 || (phdr[i].p_type != PT_LOAD && phdr[i].p_type != PT_OS_RELRO)) continue;
			const uint64_t segment_addr = phdr[i].p_vaddr + p->base_vaddr;
			const uint64_t segment_end  = segment_addr + GetAlignedSize(phdr + i);
			if (found == nullptr) {
				// Same predicate and order as FindProgramByAddr: the first program wins.
				if (vaddr >= segment_addr && vaddr < segment_end) { found = p; *start = segment_addr; *end = segment_end; }
			} else if (p != found && segment_addr < *end && *start < segment_end) {
				*end = 0; // another program overlaps: the segment does not identify the program alone
				return found;
			}
		}
	}
	// Programs scanned before the hit were not checked against the segment.
	for (auto* p: m_programs) {
		if (p == found || *end == 0) break;
		const auto* ehdr = p->elf->GetEhdr();
		const auto* phdr = p->elf->GetPhdr();
		for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
			if (phdr[i].p_memsz == 0 || (phdr[i].p_type != PT_LOAD && phdr[i].p_type != PT_OS_RELRO)) continue;
			const uint64_t segment_addr = phdr[i].p_vaddr + p->base_vaddr;
			if (segment_addr < *end && *start < segment_addr + GetAlignedSize(phdr + i)) { *end = 0; break; }
		}
	}
	return found;
}
#endif

void RuntimeLinker::StackTrace(uint64_t frame_ptr, uint64_t stack_ptr) {
	void* stack[20];
	int   depth = WalkGuestStack(frame_ptr, stack_ptr, stack, static_cast<int>(std::size(stack)));

	LOGF("Stack trace [thread = %d]:\n", Common::Thread::GetThreadIdUnique());

	for (int i = 0; i < depth; i++) {
		auto  vaddr = reinterpret_cast<uint64_t>(stack[i]);
		auto* p     = FindProgramByAddr(vaddr);
		LOGF("[%d] %016" PRIx64 ", off=%016" PRIx64 ", %s\n", i, vaddr,
		     (p == nullptr ? 0 : vaddr - p->base_vaddr),
		     (p == nullptr
		          ? "???"
		          : Common::FilenameWithoutDirectory(Common::PathToGenericString(p->file_name))
		                .c_str()));
	}
}

void RuntimeLinker::StopAllModules() {
#if defined(KYTY_FEX_GUEST)
 FexGuest::RequestStop("STOP_ALL_MODULES_EXECUTION_CLOSED"); return;
#endif
	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		if (p->elf->IsShared() && p->dynamic_info->fini_vaddr != 0) {
			StopModule(p, 0, nullptr, nullptr);
		}
	}
}

int RuntimeLinker::StartModule(Program* program, size_t args, const void* argp,
                               module_func_t func) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->dynamic_info == nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(!program->elf->IsShared());

	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Start module: %s\n---\n",
	           Common::PathToString(program->file_name).c_str());

#if defined(KYTY_FEX_GUEST)
 return static_cast<int>(GuestCall(program->dynamic_info->init_vaddr+program->base_vaddr,{args,reinterpret_cast<uint64_t>(argp),reinterpret_cast<uint64_t>(func)},g_guest_stack_top,"module init",true));
#else
	return reinterpret_cast<module_ini_fini_func_t>(program->dynamic_info->init_vaddr+program->base_vaddr)(args,argp,func);
#endif
}

int RuntimeLinker::StopModule(Program* program, size_t args, const void* argp, module_func_t func) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->dynamic_info == nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(!program->elf->IsShared());

	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Stop module: %s\n---\n",
	           Common::PathToString(program->file_name).c_str());

#if defined(KYTY_FEX_GUEST)
 int result=static_cast<int>(GuestCall(program->dynamic_info->fini_vaddr+program->base_vaddr,{args,reinterpret_cast<uint64_t>(argp),reinterpret_cast<uint64_t>(func)},g_guest_stack_top,"module fini",false));
#else
	int result=reinterpret_cast<module_ini_fini_func_t>(program->dynamic_info->fini_vaddr+program->base_vaddr)(args,argp,func);
#endif

	Libs::LibKernel::PthreadDeleteStaticObjects(program);

	return result;
}

constexpr uint64_t GUEST_PAGE_SIZE = 0x4000;

static uint64_t CalcBaseSize(const Elf64_Ehdr* ehdr, const Elf64_Phdr* phdr) {
	uint64_t base_size = 0;
	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t last_addr = phdr[i].p_vaddr + GetAlignedSize(phdr + i);
			if (last_addr > base_size) {
				base_size = last_addr;
			}
		}
	}
	return base_size;
}

// A module's E, R and RW LOAD segments use flexible memory in 16 KiB pages; GNU_RELRO adds none
// since it lies inside an RW LOAD.
uint64_t CalcFlexibleMemorySize(const Elf64_Phdr* phdr, Elf64_Half phnum) {
	uint64_t size = 0;
	for (Elf64_Half i = 0; i < phnum; i++) {
		const auto flags = phdr[i].p_flags;
		if (phdr[i].p_type == PT_LOAD &&
		    (flags == PF_X || flags == PF_R || flags == (PF_R | PF_W))) {
			size += AlignUp(phdr[i].p_memsz, GUEST_PAGE_SIZE);
		}
	}
	return size;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void RuntimeLinker::LoadProgramToMemory(Program* program, Libs::LibKernel::Memory::ProgramMemoryPlan* plan) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr || program->base_vaddr != 0 || program->base_size != 0 ||
	        program->elf == nullptr);

	// static uint64_t desired_base_addr = DESIRED_BASE_ADDR;

	bool is_shared   = program->elf->IsShared();
	bool is_next_gen = program->elf->IsNextGen();

	EXIT_NOT_IMPLEMENTED(!is_shared && !is_next_gen);

	const auto* ehdr = program->elf->GetEhdr();
	const auto* phdr = program->elf->GetPhdr();

	EXIT_IF(phdr == nullptr || ehdr == nullptr);

	program->base_size = CalcBaseSize(ehdr, phdr);
	EXIT_IF(program->base_size > UINT64_MAX - (GUEST_PAGE_SIZE - 1));
	program->base_size_aligned = AlignUp(program->base_size, GUEST_PAGE_SIZE);

	program->mapped_size   = program->base_size_aligned;
#if defined(KYTY_FEX_GUEST)
	const bool emulate_amd = false;
#else
	const bool emulate_amd = Config::AmdCpuEnabled();
#endif
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	const bool protect_memory_faults = Config::RedZoneProtectionEnabled();
#else
	const bool protect_memory_faults = false;
#endif
	const uint64_t tsc_multiplier =
	    Config::GuestTscEnabled() ? Libs::LibKernel::KernelGuestTscMultiplier() : 0;
	// FEX guest code (biased or identity) runs through FEX: the host never rewrites it.
	const bool patch_guest_instructions =
	    !Common::GuestMemory::FexDomain() && (protect_memory_faults || emulate_amd || tsc_multiplier != 0);

	constexpr uint64_t INSTRUCTION_TRAMPOLINE_SIZE = 8u * 1024u * 1024u;
	if (patch_guest_instructions) {
		EXIT_IF(INSTRUCTION_TRAMPOLINE_SIZE > UINT64_MAX - program->mapped_size);
		program->mapped_size += INSTRUCTION_TRAMPOLINE_SIZE;
	}

#if defined(KYTY_FEX_TEST_HOOKS)
 ++frozen_effects.allocations;
#endif
 if(plan) { if(plan->m_size!=program->mapped_size) EXIT("FROZEN_MEMORY_SIZE_DIVERGED\n"); program->base_vaddr=plan->m_committed ? plan->m_committed : plan->Commit(); }
 else program->base_vaddr=Libs::LibKernel::Memory::AllocateProgramMemory(
	    g_desired_base_addr, program->mapped_size, Common::VirtualMemory::Mode::ExecuteReadWrite,
	    Common::PathToString(program->file_name.filename()).c_str());
	EXIT_IF(program->base_vaddr == 0);
	PublishCodeEnd(*program);
	program->flexible_size = CalcFlexibleMemorySize(phdr, ehdr->e_phnum);
	Libs::LibKernel::Memory::ChargeFlexibleMemory(program->flexible_size);
#if defined(KYTY_FEX_TEST_HOOKS)
 ++frozen_effects.flexible_charges;
#endif

	if (patch_guest_instructions) {
		const auto trampoline_addr           = program->base_vaddr + program->base_size_aligned;
		program->instruction_trampoline_size = INSTRUCTION_TRAMPOLINE_SIZE;
		RegisterGuestInstructionPatchModule(
		    reinterpret_cast<void*>(program->base_vaddr), program->base_size_aligned,
		    reinterpret_cast<void*>(trampoline_addr), program->instruction_trampoline_size);
	}

	g_desired_base_addr += CODE_BASE_INCR * (1 + program->mapped_size / CODE_BASE_INCR);
	if (Common::GuestMemory::guest_identity) {
		std::fprintf(stderr, "GUEST_IDENTITY_MAP program=%s base=0x%" PRIx64 " size=0x%" PRIx64 "\n",
		             Common::PathToString(program->file_name.filename()).c_str(), program->base_vaddr, program->mapped_size);
	}

	EXIT_IF(program->base_size_aligned < program->base_size);
	LOGF("base_vaddr             = 0x%016" PRIx64 "\n"
	     "base_size              = 0x%016" PRIx64 "\n"
	     "base_size_aligned      = 0x%016" PRIx64 "\n"
	     "mapped_size            = 0x%016" PRIx64 "\n",
	     program->base_vaddr, program->base_size, program->base_size_aligned, program->mapped_size);

#if !defined(KYTY_FEX_GUEST)
	if (Common::GuestMemory::base == 0 && !Common::HostException::InstallHandler(KytyExceptionHandler)) {
		EXIT("Failed to install the required vectored exception handler\n");
	}
#endif
	Libs::Graphics::MemTrackProf::SetNamer(&MemTrackThreadName);

	std::vector<std::pair<uint64_t, uint64_t>> executable_segments;
	uint64_t                                   eh_frame_header_addr = 0;
	uint64_t                                   eh_frame_header_size = 0;

	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t segment_addr        = phdr[i].p_vaddr + program->base_vaddr;
			uint64_t segment_file_size   = phdr[i].p_filesz;
			uint64_t segment_memory_size = GetAlignedSize(phdr + i);
			auto     mode                = GetMode(phdr[i].p_flags);

			LOGF("[%d] addr        = 0x%016" PRIx64 "\n"
			     "[%d] file_size   = %" PRIu64 "\n"
			     "[%d] memory_size = %" PRIu64 "\n"
			     "[%d] mode        = %s\n",
			     i, segment_addr, i, segment_file_size, i, segment_memory_size, i,
			     magic_enum::enum_name(mode));

			if (segment_file_size != 0) {
				program->elf->LoadSegment(Common::GuestMemory::HostAddress(segment_addr, segment_file_size), phdr[i].p_offset, segment_file_size);
#if defined(KYTY_FEX_TEST_HOOKS)
 ++frozen_effects.copies;
#endif
			}

			bool skip_protect = (phdr[i].p_type == PT_LOAD && is_next_gen &&
			                     mode == Common::VirtualMemory::Mode::NoAccess);

			if (Common::VirtualMemory::IsExecute(mode)) {
 #if defined(KYTY_FEX_GUEST)
 FexGuest::AddGuestCode(segment_addr,segment_memory_size,Common::PathToString(program->file_name.filename()));
#if defined(KYTY_FEX_TEST_HOOKS)
 ++frozen_effects.code_ranges;
#endif
#else
				if (Common::GuestMemory::base == 0) {
					PatchGuestCode(segment_addr, segment_memory_size);
				}
#endif
				executable_segments.emplace_back(segment_addr, segment_file_size);
			}

			if (!skip_protect) {
				#if defined(KYTY_FEX_TEST_HOOKS)
 ++frozen_effects.protections;
#endif
 Libs::LibKernel::Memory::SetProgramMemoryProtection(segment_addr,
				                                                    segment_memory_size, mode);

				if (Common::VirtualMemory::IsExecute(mode)) {
					Common::VirtualMemory::FlushInstructionCache(Common::GuestMemory::HostAddress(segment_addr, segment_memory_size), segment_memory_size);
				}
			}
		}

		if (phdr[i].p_type == PT_TLS) {
			EXIT_IF(phdr[i].p_vaddr >= program->base_size);

			program->tls.image_vaddr = phdr[i].p_vaddr + program->base_vaddr;
			program->tls.init_size   = std::min(phdr[i].p_filesz, GetAlignedSize(phdr + i));
			program->tls.image_size  = GetAlignedSize(phdr + i);
			program->tls.index       = is_shared ? static_cast<uint32_t>(program->unique_id) : 0;

			LOGF("tls addr = 0x%016" PRIx64 "\n"
			     "tls init   = %" PRIu64 "\n"
			     "tls size   = %" PRIu64 "\n",
			     program->tls.image_vaddr, program->tls.init_size, program->tls.image_size);
		}

		if (phdr[i].p_type == PT_OS_PROCPARAM) {
			EXIT_IF(program->proc_param_vaddr != 0);
			EXIT_IF(phdr[i].p_vaddr >= program->base_size);

			program->proc_param_vaddr = phdr[i].p_vaddr + program->base_vaddr;
		}

		if (patch_guest_instructions && phdr[i].p_type == PT_GNU_EH_FRAME) {
			eh_frame_header_addr = phdr[i].p_vaddr + program->base_vaddr;
			eh_frame_header_size = phdr[i].p_memsz;
		}
	}

	if (patch_guest_instructions) {
		std::vector<uintptr_t> function_starts;
		const bool             have_function_starts =
		    DecodeEhFrameFunctionStarts(eh_frame_header_addr, eh_frame_header_size,
		                                &function_starts) &&
		    !function_starts.empty();
		const auto module_name = Common::PathToString(program->file_name.filename());
		if (!have_function_starts) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "Guest instruction patches: {} not applied (function boundaries unavailable)\n",
			    module_name));
		}
		GuestInstructionPatchResult totals {};
		for (const auto& [segment_addr, segment_size]: executable_segments) {
			const auto result = PatchGuestInstructions(
			    segment_addr, segment_size, function_starts, protect_memory_faults, emulate_amd,
			    GetGuestInstructionHostFeatures(), tsc_multiplier);
			totals.reciprocal_sqrt += result.reciprocal_sqrt;
			totals.extrq += result.extrq;
			totals.insertq += result.insertq;
			totals.rdpid += result.rdpid;
			totals.clwb += result.clwb;
			totals.clzero += result.clzero;
			totals.monitor_wait += result.monitor_wait;
			totals.rdtsc += result.rdtsc;
			if (protect_memory_faults) {
				LOGF("Windows guest red-zone patching: %s, functions=%" PRIu64 ", red_zone=%" PRIu64
				     ", memory=%" PRIu64 ", patched=%" PRIu64 ", short=%" PRIu64 ", stack=%" PRIu64
				     ", control=%" PRIu64 ", unrelocatable=%" PRIu64 "\n",
				     module_name.c_str(),
				     result.function_count, result.red_zone_function_count,
				     result.memory_instruction_count, result.patched_memory_instruction_count,
				     result.short_memory_instruction_count,
				     result.stack_dependent_memory_instruction_count,
				     result.control_flow_memory_instruction_count,
				     result.unrelocatable_memory_instruction_count);
			}
		}
		if (totals.rdtsc.found != 0) {
			Log::WriteToConsoleAndLog(
			    fmt::format("Guest TSC: {} (RDTSC/RDTSCP: native={}, skipped={})\n", module_name,
			                totals.rdtsc.native, totals.rdtsc.Skipped()));
		}
		if (emulate_amd && have_function_starts) {
			InstructionPatchCounts combined {};
			std::string            details;
			for (const auto& [name, counts]: {std::pair {"VRSQRTPS", totals.reciprocal_sqrt},
			                                  {"EXTRQ", totals.extrq},
			                                  {"INSERTQ", totals.insertq},
			                                  {"RDPID", totals.rdpid},
			                                  {"CLWB", totals.clwb},
			                                  {"CLZERO", totals.clzero},
			                                  {"MONITORX/MWAITX", totals.monitor_wait}}) {
				combined += counts;
				if (!details.empty()) details += "; ";
				details += fmt::format("{}: native={}, trapped={}, skipped={}", name, counts.native,
				                       counts.trapped, counts.Skipped());
			}
			const auto  found   = combined.found;
			const auto  skipped = combined.Skipped();
			const char* status  = found == 0         ? "no matching instructions"
			                      : skipped == found ? "not patched"
			                      : skipped != 0     ? "partially patched"
			                                         : "patched";
			Log::WriteToConsoleAndLog(
			    fmt::format("AMD CPU compatibility: {} {} ({})\n", module_name, status, details));
		}
	}

	if (!is_shared) {
#if defined(KYTY_FEX_GUEST)
		EXIT_IF(g_tls_main_program != nullptr);
#endif
		g_tls_main_program = program;
	}

	LOGF("entry = 0x%016" PRIx64 "\n", program->elf->GetEntry() + program->base_vaddr);
}

void RuntimeLinker::DeleteProgram(Program* p) {
	auto program = std::unique_ptr<Program>(p);
	if (g_tls_main_program == program.get()) {
		g_tls_main_program = nullptr;
	}
	for (auto& record: g_stubbed_imports) {
		if (record.patch_vaddr >= program->base_vaddr &&
		    record.patch_vaddr < program->base_vaddr + program->mapped_size) {
			record.patch_vaddr = 0;
		}
	}

	if (program->base_vaddr != 0 || program->mapped_size != 0) {
		EXIT_IF(program->base_vaddr == 0 || program->mapped_size == 0);
		if (program->instruction_trampoline_size != 0) {
			UnregisterGuestInstructionPatchModule(reinterpret_cast<void*>(program->base_vaddr));
		}
		EXIT_IF(
		    !Libs::LibKernel::Memory::FreeGuestMemory(program->base_vaddr, program->mapped_size));
		Libs::LibKernel::Memory::ReleaseFlexibleMemory(program->flexible_size);
	}
}

const char* RuntimeLinker::DecodeDynamicInfo(Elf64* elf, DynamicInfo& info, uint64_t base) {
 const bool frozen=elf->IsFrozen();
 bool owned=frozen;
#if defined(KYTY_FEX_GUEST)
 owned=true;
#endif
 const auto paired=[&](Elf64_Sxword os,Elf64_Sxword standard) { return elf->HasDynValue(os) && elf->HasDynValue(standard); };
 for(const auto pair:{std::pair{DT_OS_HASH,DT_HASH},std::pair{DT_OS_STRTAB,DT_STRTAB},std::pair{DT_OS_STRSZ,DT_STRSZ},std::pair{DT_OS_SYMTAB,DT_SYMTAB},std::pair{DT_OS_SYMENT,DT_SYMENT},std::pair{DT_OS_JMPREL,DT_JMPREL},std::pair{DT_OS_PLTRELSZ,DT_PLTRELSZ},std::pair{DT_OS_PLTREL,DT_PLTREL},std::pair{DT_OS_RELA,DT_RELA},std::pair{DT_OS_RELASZ,DT_RELASZ},std::pair{DT_OS_RELAENT,DT_RELAENT},std::pair{DT_OS_NEEDED_MODULE,DT_OS_NEEDED_MODULE_1},std::pair{DT_OS_MODULE_INFO,DT_OS_MODULE_INFO_1},std::pair{DT_OS_IMPORT_LIB,DT_OS_IMPORT_LIB_1},std::pair{DT_OS_EXPORT_LIB,DT_OS_EXPORT_LIB_1}}) if(paired(pair.first,pair.second)) return "ELF_DYNAMIC_PAIR";
 if(frozen) {
  std::vector<Elf64_Sxword> seen;
  for(uint64_t index=0;index<elf->DynamicCount();++index) {
   const auto* d=elf->GetDynamic()+index;
   if(d->d_tag==DT_NULL) break;
   const auto tag=d->d_tag;
   const bool list=tag==DT_NEEDED || tag==DT_OS_NEEDED_MODULE || tag==DT_OS_NEEDED_MODULE_1 || tag==DT_OS_MODULE_INFO || tag==DT_OS_MODULE_INFO_1 || tag==DT_OS_IMPORT_LIB || tag==DT_OS_IMPORT_LIB_1 || tag==DT_OS_EXPORT_LIB || tag==DT_OS_EXPORT_LIB_1 || tag==DT_OS_IMPORT_LIB_ATTR || tag==DT_OS_EXPORT_LIB_ATTR;
   if(!list && std::find(seen.begin(),seen.end(),tag)!=seen.end()) return "ELF_DYNAMIC_DUPLICATE";
   seen.push_back(tag);
   switch(tag) {
    case DT_STRTAB: case DT_OS_STRTAB: case DT_STRSZ: case DT_OS_STRSZ: case DT_SYMTAB: case DT_OS_SYMTAB: case DT_SYMENT: case DT_OS_SYMENT: case DT_OS_SYMTABSZ: case DT_HASH: case DT_OS_HASH: case DT_OS_HASHSZ: case DT_JMPREL: case DT_OS_JMPREL: case DT_PLTRELSZ: case DT_OS_PLTRELSZ: case DT_PLTREL: case DT_OS_PLTREL: case DT_RELA: case DT_OS_RELA: case DT_RELASZ: case DT_OS_RELASZ: case DT_RELAENT: case DT_OS_RELAENT: case DT_RELACOUNT: case DT_SONAME: case DT_NEEDED: case DT_OS_NEEDED_MODULE: case DT_OS_NEEDED_MODULE_1: case DT_OS_MODULE_INFO: case DT_OS_MODULE_INFO_1: case DT_OS_IMPORT_LIB: case DT_OS_IMPORT_LIB_1: case DT_OS_EXPORT_LIB: case DT_OS_EXPORT_LIB_1: case DT_OS_IMPORT_LIB_ATTR: case DT_OS_EXPORT_LIB_ATTR: case DT_OS_MODULE_ATTR: case DT_OS_ORIGINAL_FILENAME_1: case DT_PLTGOT: break;
    case DT_INIT: case DT_FINI: case DT_INIT_ARRAY: case DT_FINI_ARRAY: case DT_PREINIT_ARRAY: case DT_INIT_ARRAYSZ: case DT_FINI_ARRAYSZ: case DT_PREINIT_ARRAYSZ: break;
    default: return "FROZEN_DYNAMIC_UNSUPPORTED";
   }
  }
 }
 const auto value=[&](auto* out,Elf64_Sxword os,Elf64_Sxword standard) { GetDynValue(elf,out,os); GetDynValue(elf,out,standard); };
 GetDynValue(elf,&info.hash_table_size,DT_OS_HASHSZ);
 value(&info.str_table_size,DT_OS_STRSZ,DT_STRSZ);
 GetDynValue(elf,&info.symbol_table_total_size,DT_OS_SYMTABSZ);
 value(&info.symbol_table_entry_size,DT_OS_SYMENT,DT_SYMENT);
 value(&info.jmprela_table_size,DT_OS_PLTRELSZ,DT_PLTRELSZ);
 value(&info.rela_table_total_size,DT_OS_RELASZ,DT_RELASZ);
 value(&info.rela_table_entry_size,DT_OS_RELAENT,DT_RELAENT);
 Elf64_Sxword plt=0; value(&plt,DT_OS_PLTREL,DT_PLTREL);
 if(plt!=DT_RELA || info.rela_table_total_size%sizeof(Elf64_Rela) || info.jmprela_table_size%sizeof(Elf64_Rela)) return "ELF_RELA_LAYOUT";
 if(owned && (!info.str_table_size || !info.symbol_table_total_size || info.symbol_table_total_size%sizeof(Elf64_Sym) || info.symbol_table_entry_size!=sizeof(Elf64_Sym) || info.rela_table_entry_size!=sizeof(Elf64_Rela))) return "ELF_TABLE_LAYOUT";
 const auto table=[&](Elf64_Sxword os,Elf64_Sxword standard,uint64_t size) -> const void* {
  if(!owned) {
   if(const auto* d=elf->GetDynValue(os)) return elf->GetDynamicData(d->d_un.d_ptr);
   if(const auto* d=elf->GetDynValue(standard)) return reinterpret_cast<const void*>(Common::GuestMemory::HostAddress(base+d->d_un.d_ptr));
   return nullptr;
  }
  if(const auto* d=elf->GetDynValue(os)) {
   if(frozen) return elf->FrozenTable(d->d_un.d_ptr,size,true);
   const auto* h=elf->GetEhdr(); const auto* ph=elf->GetPhdr();
   for(uint16_t i=0;i<h->e_phnum;++i) if(ph[i].p_type==PT_OS_DYNLIBDATA && d->d_un.d_ptr<=ph[i].p_filesz && size<=ph[i].p_filesz-d->d_un.d_ptr) return elf->GetDynamicData(d->d_un.d_ptr,size);
   return nullptr;
  }
  if(const auto* d=elf->GetDynValue(standard)) {
   if(frozen) return elf->FrozenTable(d->d_un.d_ptr,size,false);
   const auto* h=elf->GetEhdr(); const auto* ph=elf->GetPhdr();
   for(uint16_t i=0;i<h->e_phnum;++i) if((ph[i].p_type==PT_LOAD || ph[i].p_type==PT_OS_RELRO) && ((ph[i].p_flags&PF_R) || (elf->IsNextGen() && ph[i].p_type==PT_LOAD && ph[i].p_flags==0)) && d->d_un.d_ptr>=ph[i].p_vaddr && d->d_un.d_ptr-ph[i].p_vaddr<=ph[i].p_filesz && size<=ph[i].p_filesz-(d->d_un.d_ptr-ph[i].p_vaddr) && d->d_un.d_ptr<=UINT64_MAX-base && Common::GuestMemory::Valid(base+d->d_un.d_ptr,size)) return reinterpret_cast<const void*>(Common::GuestMemory::HostAddress(base+d->d_un.d_ptr,size));
  }
  return nullptr;
 };
 info.hash_table=table(DT_OS_HASH,DT_HASH,info.hash_table_size);
 info.str_table=static_cast<const char*>(table(DT_OS_STRTAB,DT_STRTAB,info.str_table_size));
 const auto* symbols=table(DT_OS_SYMTAB,DT_SYMTAB,info.symbol_table_total_size);
 const auto* rela=table(DT_OS_RELA,DT_RELA,info.rela_table_total_size);
 const auto* jmp=table(DT_OS_JMPREL,DT_JMPREL,info.jmprela_table_size);
 if(owned) {
  if(!info.str_table || !symbols || (!rela && (frozen || info.rela_table_total_size)) || (!jmp && (frozen || info.jmprela_table_size)) || (frozen && (elf->HasDynValue(DT_OS_HASH) || elf->HasDynValue(DT_HASH)) && (!info.hash_table_size || !info.hash_table))) return "ELF_TABLE_RANGE";
  static_assert(std::is_trivially_copyable_v<Elf64_Sym> && sizeof(Elf64_Sym)==24 && std::is_trivially_copyable_v<Elf64_Rela> && sizeof(Elf64_Rela)==24);
  info.owned_strings.assign(info.str_table,info.str_table+info.str_table_size);
  info.str_table=info.owned_strings.data();
  info.owned_symbols.resize(info.symbol_table_total_size/sizeof(Elf64_Sym));
  info.owned_rela.resize(std::max<uint64_t>(1,info.rela_table_total_size/sizeof(Elf64_Rela)));
  info.owned_jmprela.resize(std::max<uint64_t>(1,info.jmprela_table_size/sizeof(Elf64_Rela)));
  std::memcpy(info.owned_symbols.data(),symbols,info.symbol_table_total_size);
  if(info.rela_table_total_size) std::memcpy(info.owned_rela.data(),rela,info.rela_table_total_size);
  if(info.jmprela_table_size) std::memcpy(info.owned_jmprela.data(),jmp,info.jmprela_table_size);
  info.symbol_table=info.owned_symbols.data(); info.rela_table=info.owned_rela.data(); info.jmprela_table=info.owned_jmprela.data();
 } else {
  info.symbol_table=static_cast<const Elf64_Sym*>(symbols); info.rela_table=static_cast<const Elf64_Rela*>(rela); info.jmprela_table=static_cast<const Elf64_Rela*>(jmp);
 }
 const auto string_ok=[&](uint64_t at) { return info.str_table && at<info.str_table_size && std::memchr(info.str_table+at,0,info.str_table_size-at); };
 if(owned) {
  for(const auto& sym:info.owned_symbols) if(!string_ok(sym.st_name)) return "FROZEN_ST_NAME_RANGE";
  if(const auto* filename=elf->GetDynValue(DT_OS_ORIGINAL_FILENAME_1); filename && !string_ok(filename->d_un.d_val)) return "FROZEN_ORIGINAL_FILENAME_RANGE";
  for(const auto tag:{DT_NEEDED,DT_OS_NEEDED_MODULE,DT_OS_NEEDED_MODULE_1,DT_OS_MODULE_INFO,DT_OS_MODULE_INFO_1,DT_OS_IMPORT_LIB,DT_OS_IMPORT_LIB_1,DT_OS_EXPORT_LIB,DT_OS_EXPORT_LIB_1}) for(const auto* d:elf->GetDynList(tag)) if(!string_ok(uint32_t(d->d_un.d_val))) return "ELF_MODULE_NAME_RANGE";
 }
 GetDynPtr(elf,&info.init_vaddr,DT_INIT); GetDynPtr(elf,&info.fini_vaddr,DT_FINI);
 GetDynPtr(elf,&info.init_array_vaddr,DT_INIT_ARRAY); GetDynPtr(elf,&info.fini_array_vaddr,DT_FINI_ARRAY); GetDynPtr(elf,&info.preinit_array_vaddr,DT_PREINIT_ARRAY);
 GetDynValue(elf,&info.init_array_size,DT_INIT_ARRAYSZ); GetDynValue(elf,&info.fini_array_size,DT_FINI_ARRAYSZ); GetDynValue(elf,&info.preinit_array_size,DT_PREINIT_ARRAYSZ);
 GetDynValue(elf,&info.relative_count,DT_RELACOUNT); GetDynValue(elf,&info.debug,DT_DEBUG); GetDynValue(elf,&info.flags,DT_FLAGS); GetDynValue(elf,&info.textrel,DT_TEXTREL);
 if(info.debug || info.textrel) return "ELF_DYNAMIC_FLAGS";
 uint64_t soname=0; GetDynValue(elf,&soname,DT_SONAME);
 if(owned && !string_ok(soname)) return "ELF_SONAME_RANGE";
 info.so_name=info.str_table+soname;
 GetDynModules(elf,&info.import_modules,info.str_table,DT_OS_NEEDED_MODULE); GetDynModules(elf,&info.import_modules,info.str_table,DT_OS_NEEDED_MODULE_1);
 GetDynModules(elf,&info.export_modules,info.str_table,DT_OS_MODULE_INFO); GetDynModules(elf,&info.export_modules,info.str_table,DT_OS_MODULE_INFO_1);
 GetDynLibs(elf,&info.import_libs,info.str_table,DT_OS_IMPORT_LIB); GetDynLibs(elf,&info.import_libs,info.str_table,DT_OS_IMPORT_LIB_1);
 GetDynLibs(elf,&info.export_libs,info.str_table,DT_OS_EXPORT_LIB); GetDynLibs(elf,&info.export_libs,info.str_table,DT_OS_EXPORT_LIB_1);
 return nullptr;
}

void RuntimeLinker::ParseProgramDynamicInfo(Program* program) {
 EXIT_IF(!program || !program->elf || program->dynamic_info);
 program->dynamic_info=std::make_unique<DynamicInfo>();
 const auto* error=DecodeDynamicInfo(program->elf.get(),*program->dynamic_info,program->base_vaddr);
 if(error) EXIT("dynamic info: %s\n",error);
 const auto& info=*program->dynamic_info;
 program->rela_bits.resize((info.rela_table_total_size/sizeof(Elf64_Rela)+info.jmprela_table_size/sizeof(Elf64_Rela)+7u)/8u);
}

void RuntimeLinker::Relocate(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr);

	if (g_invalid_memory == 0) {
		g_invalid_memory = Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    SystemReserved() + INVALID_OFFSET, 4096, Common::VirtualMemory::Mode::NoAccess, "invalid_memory", true);
		if (g_invalid_memory == 0 && Common::GuestMemory::guest_identity) {
			std::fprintf(stderr, "GUEST_IDENTITY_REFUSED reason=invalid_memory_unplaced addr=0x%" PRIx64 "\n", SystemReserved() + INVALID_OFFSET);
		}
		EXIT_NOT_IMPLEMENTED(g_invalid_memory == 0);
	}

	LOGF_COLOR(Log::Color::White, "--- Relocate program: %s ---\n",
	           Common::PathToString(program->file_name).c_str());

	EXIT_NOT_IMPLEMENTED(program->dynamic_info->symbol_table_entry_size != sizeof(Elf64_Sym));
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->rela_table_entry_size != sizeof(Elf64_Rela));
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->jmprela_table == nullptr);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->rela_table == nullptr);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->symbol_table == nullptr);

	const auto rela_count = static_cast<uint32_t>(
	    program->dynamic_info->rela_table_total_size / sizeof(Elf64_Rela));

	ForEachRelocation(program, [&](const Elf64_Rela* r, uint32_t index, bool jmprela) {
		const auto bit_index = (jmprela ? rela_count : 0) + index;
		if ((program->rela_bits[bit_index >> 3u] & (1u << (bit_index & 7u))) == 0 &&
		    RelocateRecord(index, r, program, jmprela)) {
			program->rela_bits[bit_index >> 3u] |= 1u << (bit_index & 7u);
		}
	});
}

const ModuleId* RuntimeLinker::FindModule(const DynamicInfo& info, const std::string& id) {
	const auto& import_modules = info.import_modules;

	if (auto it = std::find_if(import_modules.begin(), import_modules.end(),
	                           [&id](const auto& module) { return module.id == id; });
	    it != import_modules.end()) {
		return &(*it);
	}

	const auto& export_modules = info.export_modules;

	if (auto it = std::find_if(export_modules.begin(), export_modules.end(),
	                           [&id](const auto& module) { return module.id == id; });
	    it != export_modules.end()) {
		return &(*it);
	}

	return nullptr;
}

const LibraryId* RuntimeLinker::FindLibrary(const DynamicInfo& info, const std::string& id) {
	const auto& import_libs = info.import_libs;

	if (auto it = std::find_if(import_libs.begin(), import_libs.end(),
	                           [&id](const auto& lib) { return lib.id == id; });
	    it != import_libs.end()) {
		return &(*it);
	}

	const auto& export_libs = info.export_libs;

	if (auto it = std::find_if(export_libs.begin(), export_libs.end(),
	                           [&id](const auto& lib) { return lib.id == id; });
	    it != export_libs.end()) {
		return &(*it);
	}

	return nullptr;
}

void RuntimeLinker::PopulateSymbols(const DynamicInfo& info, uint64_t base, bool is_export, SymbolDatabase* symbols) {
		if (info.symbol_table == nullptr ||
		    info.str_table == nullptr) {
			return;
		}

  for(uint64_t i=0;i<info.symbol_table_total_size/sizeof(Elf64_Sym);++i) {
   const auto* sym=info.symbol_table+i;
			std::string id   = std::string(info.str_table + sym->st_name);
			auto        bind = sym->GetBind();
			auto        type = sym->GetType();
			auto        ids  = Common::Split(id, '#');

			if (ids.size() == 3) {
				const auto* l = FindLibrary(info, ids.at(1));
				const auto* m = FindModule(info, ids.at(2));

				if (l != nullptr && m != nullptr && (bind == STB_GLOBAL || bind == STB_WEAK) &&
				    (type == STT_FUNC || type == STT_OBJECT || type == STT_NOTYPE) &&
				    is_export == (sym->st_value != 0)) {
					SymbolResolve sr {};
					sr.name    = ids.at(0);
					sr.library = l->name;
					sr.module  = m->name;
					sr.library_version      = l->version;
					sr.module_version_major = m->version_major;
					sr.module_version_minor = m->version_minor;
					switch (type) {
						case STT_NOTYPE: sr.type = SymbolType::NoType; break;
						case STT_FUNC: sr.type = SymbolType::Func; break;
						case STT_OBJECT: sr.type = SymbolType::Object; break;
						default: sr.type = SymbolType::Unknown; break;
					}
					symbols->Add(sr, (is_export ? sym->st_value + base : 0));
				}
			}
		}
}

void RuntimeLinker::CreateSymbolDatabase(Program* program) {
 EXIT_IF(!program || program->export_symbols || program->import_symbols);
 program->export_symbols=std::make_unique<SymbolDatabase>(); program->import_symbols=std::make_unique<SymbolDatabase>();
 PopulateSymbols(*program->dynamic_info,program->base_vaddr,true,program->export_symbols.get());
 PopulateSymbols(*program->dynamic_info,0,false,program->import_symbols.get());
}

void RuntimeLinker::SetApplicationHeapApi(void* const api[10]) {
	Common::LockGuard lock(m_mutex);

	if (api == nullptr || api[0] == nullptr || api[1] == nullptr) {
		m_application_heap_malloc         = nullptr;
		m_application_heap_free           = nullptr;
		m_application_heap_posix_memalign = nullptr;
		return;
	}

	m_application_heap_malloc = reinterpret_cast<application_heap_malloc_func_t>(api[0]);
	m_application_heap_free   = reinterpret_cast<application_heap_free_func_t>(api[1]);
	m_application_heap_posix_memalign =
	    reinterpret_cast<application_heap_posix_memalign_func_t>(api[6]);
}

#if defined(KYTY_FEX_GUEST)
uint64_t RuntimeLinker::ApplicationHeapPosixMemalignGuest() {
	Common::LockGuard lock(m_mutex);
	return reinterpret_cast<uint64_t>(m_application_heap_posix_memalign);
}

bool RuntimeLinker::TryApplicationHeapPosixMemalignGuestUntil(std::chrono::steady_clock::time_point deadline, uint64_t* out) {
	const auto lock = LockLinkerUntil(m_mutex, deadline);
	*out = lock ? reinterpret_cast<uint64_t>(m_application_heap_posix_memalign) : 0;
	return bool(lock);
}
#endif

void* RuntimeLinker::ApplicationHeapMemalign(uint64_t alignment, uint64_t size) {
#if defined(KYTY_FEX_GUEST)
 EXIT("GUEST_HEAP_CALLBACK_MARSHAL_UNQUALIFIED\n");
#endif
 EXIT_NOT_IMPLEMENTED(Common::GuestMemory::base!=0);
	m_mutex.Lock();
	const auto function = m_application_heap_posix_memalign;
	m_mutex.Unlock();

	if (function != nullptr) { // game code: called without the lock
		void* ptr = nullptr;
		return function(&ptr, alignment, size) == 0 ? ptr : nullptr;
	}

	return nullptr;
}

void* RuntimeLinker::ApplicationHeapMalloc(uint64_t size) {
#if defined(KYTY_FEX_GUEST)
 EXIT("GUEST_HEAP_CALLBACK_MARSHAL_UNQUALIFIED\n");
#endif
 EXIT_NOT_IMPLEMENTED(Common::GuestMemory::base!=0);
	m_mutex.Lock();
	const auto function = m_application_heap_malloc;
	m_mutex.Unlock();

	return function != nullptr ? function(size) : nullptr;
}

} // namespace Loader
