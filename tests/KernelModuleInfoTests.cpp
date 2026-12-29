#include "common/abi.h"
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"
#include "loader/elf.h"
#include "loader/runtimeLinker.h"
#include "loader/symbolDatabase.h"

#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <thread>

namespace Libs {
void InitLibKernel_1(Loader::SymbolDatabase* symbols);
} // namespace Libs

namespace {

using namespace Loader;

struct SegmentInfo {
	uint64_t address;
	uint32_t size;
	int32_t  prot;
};

struct ModuleInfo2 {
	uint64_t    st_size;
	char        name[256];
	SegmentInfo segments[4];
	uint32_t    segment_count;
	uint8_t     fingerprint[20];
};
static_assert(sizeof(ModuleInfo2) == 0x160);

struct Image {
	Elf64_Ehdr                ehdr;
	std::array<Elf64_Phdr, 8> phdrs;
	std::array<Elf64_Dyn, 4>  dyn;
	char                      strings[16];
};

constexpr Elf64_Ehdr MODULE_EHDR {
    .e_ident     = {0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB, EV_CURRENT, ELFOSABI_FREEBSD, 2},
    .e_type      = ET_DYNAMIC,
    .e_machine   = EM_X86_64,
    .e_version   = EV_CURRENT,
    .e_phoff     = offsetof(Image, phdrs),
    .e_phentsize = sizeof(Elf64_Phdr),
    .e_phnum     = sizeof(Image::phdrs) / sizeof(Elf64_Phdr),
};

// Five mapped segments (X, RELRO R, RW, R, RW) and a SONAME that differs from the file name.
constexpr Image MODULE_IMAGE {
    .ehdr    = MODULE_EHDR,
    .phdrs   = {{
        {PT_LOAD, PF_X, 0, 0x0000, 0x0000, 0, 0x1ac, 0x4000},
        {PT_LOAD, PF_R, 0, 0x4000, 0x4000, 0, 0, 0x4000},
        {PT_OS_RELRO, PF_R, 0, 0x4000, 0x4000, 0, 0x83, 0x4000},
        {PT_DYNAMIC, PF_R, offsetof(Image, dyn), 0, 0, sizeof(Image::dyn), sizeof(Image::dyn), 8},
        {PT_OS_DYNLIBDATA, PF_R, offsetof(Image, strings), 0, 0, sizeof(Image::strings), 0, 8},
        {PT_LOAD, PF_R | PF_W, 0, 0x8000, 0x8000, 0, 0x338, 0x4000},
        {PT_LOAD, PF_R, 0, 0xc000, 0xc000, 0, 0x21, 0x4000},
        {PT_LOAD, PF_R | PF_W, 0, 0x10000, 0x10000, 0, 0x550, 0x4000},
    }},
    .dyn     = {{{DT_PLTREL, {DT_RELA}}, {DT_OS_STRTAB, {0}}, {DT_SONAME, {1}}, {DT_NULL, {0}}}},
    .strings = "\0libsoname.prx",
};

template <class T = Image>
Program* LoadModule(const char* name, const T& image = MODULE_IMAGE) {
	const auto path = std::filesystem::temp_directory_path() / name;
	std::ofstream(path, std::ios::binary)
	    .write(reinterpret_cast<const char*>(&image), sizeof(image));
	return Common::Singleton<RuntimeLinker>::Instance()->LoadProgram(path);
}

struct LinkImage {
	Elf64_Ehdr                ehdr;
	std::array<Elf64_Phdr, 3> phdrs;
	std::array<Elf64_Dyn, 10> dyn;
	Elf64_Sym                 sym;
	char                      strings[40];
};

constexpr uint64_t LINK_STRTAB = offsetof(LinkImage, strings) - offsetof(LinkImage, sym);

constexpr Elf64_Ehdr LINK_EHDR = [] {
	auto ehdr    = MODULE_EHDR;
	ehdr.e_phnum = sizeof(LinkImage::phdrs) / sizeof(Elf64_Phdr);
	return ehdr;
}();

constexpr std::array<Elf64_Phdr, 3> LINK_PHDRS {{
    {PT_LOAD, PF_X, 0, 0, 0, 0, 0x100, 0x4000},
    {PT_DYNAMIC, PF_R, offsetof(LinkImage, dyn), 0, 0, sizeof(LinkImage::dyn),
     sizeof(LinkImage::dyn), 8},
    {PT_OS_DYNLIBDATA, PF_R, offsetof(LinkImage, sym), 0, 0,
     sizeof(Elf64_Sym) + sizeof(LinkImage::strings), 0, 8},
}};

// Library and module entries: id in bits 48-63, name offset in bits 0-31.
constexpr uint64_t DynId(uint64_t id, uint64_t name) {
	return (id << 48u) | name;
}

// Exports kyty_libc_only (NID utWixLDEbrw) from library and module libc (id A) at offset 0x10.
constexpr LinkImage EXPORTER_IMAGE {
    .ehdr    = LINK_EHDR,
    .phdrs   = LINK_PHDRS,
    .dyn     = {{{DT_PLTREL, {DT_RELA}},
                 {DT_OS_STRTAB, {LINK_STRTAB}},
                 {DT_OS_SYMTAB, {0}},
                 {DT_OS_SYMTABSZ, {sizeof(Elf64_Sym)}},
                 {DT_OS_SYMENT, {sizeof(Elf64_Sym)}},
                 {DT_OS_MODULE_INFO, {DynId(0, 1)}},
                 {DT_OS_EXPORT_LIB, {DynId(0, 1)}},
                 {DT_NULL, {0}}}},
    .sym     = {.st_name = 6, .st_info = (STB_GLOBAL << 4u) | STT_FUNC, .st_value = 0x10},
    .strings = "\0libc\0utWixLDEbrw#A#A",
};

// Imports from library and module libSceLibcInternal (id B), libc (id C) and libSceRtc (id D).
constexpr LinkImage IMPORTER_IMAGE {
    .ehdr    = LINK_EHDR,
    .phdrs   = LINK_PHDRS,
    .dyn     = {{{DT_PLTREL, {DT_RELA}},
                 {DT_OS_STRTAB, {LINK_STRTAB}},
                 {DT_OS_NEEDED_MODULE, {DynId(1, 1)}},
                 {DT_OS_IMPORT_LIB, {DynId(1, 1)}},
                 {DT_OS_NEEDED_MODULE, {DynId(2, 20)}},
                 {DT_OS_IMPORT_LIB, {DynId(2, 20)}},
                 {DT_OS_NEEDED_MODULE, {DynId(3, 25)}},
                 {DT_OS_IMPORT_LIB, {DynId(3, 25)}},
                 {DT_NULL, {0}}}},
    .strings = "\0libSceLibcInternal\0libc\0libSceRtc",
};

TEST(KernelModuleInfo, ListsLoadedModulesInLoadOrderAndDescribesTheirMappedSegments) {
	SymbolDatabase symbols;
	Libs::InitLibKernel_1(&symbols);
	const auto* list_symbol = symbols.FindByNid("ZzzC3ZGVAkc", SymbolType::Func);
	const auto* info_symbol = symbols.FindByNid("QgsKEUfkqMA", SymbolType::Func);
	ASSERT_NE(list_symbol, nullptr);
	ASSERT_NE(info_symbol, nullptr);
	const auto get_module_list2 =
	    reinterpret_cast<int(KYTY_SYSV_ABI*)(int32_t*, uint64_t, uint64_t*)>(list_symbol->vaddr);
	const auto get_module_info2 =
	    reinterpret_cast<int(KYTY_SYSV_ABI*)(int32_t, ModuleInfo2*)>(info_symbol->vaddr);
	const auto* first  = LoadModule("kyty_module_info_first.prx");
	const auto* second = LoadModule("kyty_module_info_second.prx");

	std::array<int32_t, 3> handles {-1, -1, -1};
	uint64_t               count = 99;
	EXPECT_EQ(get_module_list2(handles.data(), 1, &count), Libs::LibKernel::KERNEL_ERROR_ENOMEM);
	EXPECT_EQ(handles[0], -1);
	EXPECT_EQ(count, 99u);
	EXPECT_EQ(get_module_list2(nullptr, 3, &count), Libs::LibKernel::KERNEL_ERROR_EFAULT);
	EXPECT_EQ(get_module_list2(handles.data(), 3, nullptr), Libs::LibKernel::KERNEL_ERROR_EFAULT);
	ASSERT_EQ(get_module_list2(handles.data(), 2, &count), 0);
	EXPECT_EQ(count, 2u);
	EXPECT_EQ(handles[0], first->unique_id);
	EXPECT_EQ(handles[1], second->unique_id);
	EXPECT_EQ(handles[2], -1);

	ModuleInfo2 info {};
	EXPECT_EQ(get_module_info2(second->unique_id, nullptr), Libs::LibKernel::KERNEL_ERROR_EFAULT);
	info.st_size = sizeof(info) - 1;
	EXPECT_EQ(get_module_info2(second->unique_id, &info), Libs::LibKernel::KERNEL_ERROR_EINVAL);
	info.st_size = sizeof(info) + 1;
	EXPECT_EQ(get_module_info2(second->unique_id, &info), Libs::LibKernel::KERNEL_ERROR_EINVAL);
	info.st_size = sizeof(info);
	EXPECT_EQ(get_module_info2(second->unique_id + 1, &info), Libs::LibKernel::KERNEL_ERROR_ESRCH);

	info.segment_count  = 77;
	info.fingerprint[0] = 0xcd;
	ASSERT_EQ(get_module_info2(second->unique_id, &info), 0);
	EXPECT_EQ(info.st_size, sizeof(info));
	EXPECT_STREQ(second->dynamic_info->so_name, "libsoname.prx");
	EXPECT_STREQ(info.name, "kyty_module_info_second.prx");
	ASSERT_EQ(info.segment_count, 4u);
	const std::array<SegmentInfo, 4> expected {{
	    {second->base_vaddr + 0x0000, 0x1ac, 4},
	    {second->base_vaddr + 0x4000, 0x83, 1},
	    {second->base_vaddr + 0x8000, 0x338, 3},
	    {second->base_vaddr + 0xc000, 0x21, 1},
	}};
	for (size_t i = 0; i < expected.size(); i++) {
		EXPECT_EQ(info.segments[i].address, expected[i].address) << i;
		EXPECT_EQ(info.segments[i].size, expected[i].size) << i;
		EXPECT_EQ(info.segments[i].prot, expected[i].prot) << i;
	}
	EXPECT_EQ(info.fingerprint[0], 0);
}

TEST(RuntimeLinker, BindsImportsByNidLibraryAndModuleName) {
	auto* rt = Common::Singleton<RuntimeLinker>::Instance();
	rt->Symbols()->Add({"TstHleLibc", "libc", "libc", SymbolType::Func}, 0x1000);
	rt->Symbols()->Add({"TstHleIntern", "LibcInternal", "LibcInternal", SymbolType::Func}, 0x2000);
	rt->Symbols()->Add({"TstHleIntern", "libc", "libc", SymbolType::Func}, 0x3000);
	const auto* exporter = LoadModule("kyty_resolve_exporter.prx", EXPORTER_IMAGE);
	auto*       importer = LoadModule("kyty_resolve_importer.prx", IMPORTER_IMAGE);
	const auto  resolve  = [&](const char* name) {
		SymbolRecord record {};
		bool         bind_self = true;
		rt->Resolve(name, SymbolType::Func, importer, &record, &bind_self);
		EXPECT_FALSE(bind_self) << name;
		return record;
	};

	EXPECT_EQ(resolve("TstHleIntern#B#B").vaddr, 0x2000u);
	EXPECT_EQ(resolve("TstHleLibc#C#C").vaddr, 0x1000u);
	EXPECT_EQ(resolve("utWixLDEbrw#C#C").vaddr, exporter->base_vaddr + 0x10);

	// A LibcInternal import without a LibcInternal provider binds to libc's.
	EXPECT_EQ(resolve("TstHleLibc#B#B").vaddr, 0x1000u);

	// A strict match wins over the NID-only fallback, which would take LibcInternal's (added first).
	EXPECT_EQ(resolve("TstHleIntern#C#C").vaddr, 0x3000u);

	// With no strict match, the same NID from another library binds: HLE first, then modules.
	const auto hle = resolve("TstHleLibc#D#D");
	EXPECT_EQ(hle.vaddr, 0x1000u);
	EXPECT_EQ(hle.name, "TstHleLibc[libc][libc][Func]");
	EXPECT_EQ(resolve("utWixLDEbrw#D#D").vaddr, exporter->base_vaddr + 0x10);

	// A NID nobody exports stays a stub named after its own library.
	const auto stub = resolve("TstNoExport#D#D");
	EXPECT_EQ(stub.vaddr, 0u);
	EXPECT_EQ(stub.name, "TstNoExport[Rtc][Rtc][Func]");

	// dlsym looks a module's exports up by the NID of the symbol name.
	SymbolDatabase kernel;
	Libs::InitLibKernel_1(&kernel);
	const auto* dlsym_symbol = kernel.FindByNid("LwG8g3niqwA", SymbolType::Func);
	ASSERT_NE(dlsym_symbol, nullptr);
	const auto dlsym =
	    reinterpret_cast<int(KYTY_SYSV_ABI*)(int32_t, const char*, void**)>(dlsym_symbol->vaddr);
	void* address = nullptr;
	EXPECT_EQ(dlsym(exporter->unique_id, "kyty_libc_only", &address), 0);
	EXPECT_EQ(address, reinterpret_cast<void*>(exporter->base_vaddr + 0x10));
	EXPECT_NE(dlsym(exporter->unique_id, "utWixLDEbrw", &address), 0);
	EXPECT_EQ(address, nullptr);
}

TEST(RuntimeLinker, UnloadsAModuleThatDestroyedItsLocks) {
	using namespace Libs::LibKernel;
	auto* program = LoadModule("locks.prx");
	struct Locks {
		PthreadMutex  mutex;
		PthreadMutex  held_mutex;
		PthreadCond   cond;
		PthreadRwlock rwlock;
	};
	auto* locks = reinterpret_cast<Locks*>(program->base_vaddr + 0x8000);
	for (auto* mutex: {&locks->mutex, &locks->held_mutex}) {
		ASSERT_EQ(PthreadMutexLock(mutex), OK);
	}
	EXPECT_EQ(PthreadMutexUnlock(&locks->mutex), OK);
	EXPECT_EQ(PthreadMutexDestroy(&locks->mutex), OK);
	EXPECT_EQ(PthreadCondSignal(&locks->cond), OK);
	EXPECT_EQ(PthreadCondDestroy(&locks->cond), OK);
	EXPECT_EQ(PthreadRwlockWrlock(&locks->rwlock), OK);
	PthreadDeleteStaticObjects(program);
	EXPECT_EQ(reinterpret_cast<uintptr_t>(locks->mutex), 2u);
	EXPECT_EQ(reinterpret_cast<uintptr_t>(locks->cond), 1u);
	EXPECT_EQ(reinterpret_cast<uintptr_t>(locks->rwlock), 1u);
}

#if defined(__x86_64__) || defined(_M_X64)
struct SpinTarget {
	std::atomic<uint64_t>        progress {0}; // the module code uses the first two fields
	std::atomic<uint32_t>        stop {0};
	std::atomic<std::thread::id> id {};
	uint64_t                     code = 0;
};
static_assert(offsetof(SpinTarget, stop) == 8);

std::atomic<std::thread::id> g_signal_thread {};
std::atomic<int>             g_signal_count {0};

void KYTY_SYSV_ABI NoteSignalThread(int /*signum*/, void* /*context*/) {
	g_signal_thread = std::this_thread::get_id();
	g_signal_count++;
}

void* KYTY_SYSV_ABI RunSpinTarget(void* arg) {
	auto& target = *static_cast<SpinTarget*>(arg);
	target.id    = std::this_thread::get_id();
	reinterpret_cast<void(KYTY_SYSV_ABI*)(SpinTarget*)>(target.code)(&target);
	return nullptr;
}

template <typename Predicate>
bool WaitWithDeadline(Predicate ready) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!ready()) {
		if (std::chrono::steady_clock::now() >= deadline) {
			return false;
		}
		std::this_thread::yield();
	}
	return true;
}

// Modules load 256 MiB or more apart, so the ninth one is past 0x980000000.
TEST(RuntimeLinker, SignalsRunOnTheTargetInEveryModule) {
	using namespace Libs::LibKernel;
	SymbolDatabase symbols;
	Libs::InitLibKernel_1(&symbols);
	const auto* install_symbol = symbols.FindByNid("WkwEd3N7w0Y", SymbolType::Func);
	const auto* remove_symbol  = symbols.FindByNid("Qhv5ARAoOEc", SymbolType::Func);
	const auto* raise_symbol   = symbols.FindByNid("il03nluKfMk", SymbolType::Func);
	ASSERT_TRUE(install_symbol != nullptr && remove_symbol != nullptr && raise_symbol != nullptr);
	const auto install = reinterpret_cast<int(KYTY_SYSV_ABI*)(int, void*)>(install_symbol->vaddr);
	const auto remove  = reinterpret_cast<int(KYTY_SYSV_ABI*)(int)>(remove_symbol->vaddr);
	const auto raise   = reinterpret_cast<int(KYTY_SYSV_ABI*)(Pthread, int)>(raise_symbol->vaddr);
	ASSERT_EQ(install(30, reinterpret_cast<void*>(NoteSignalThread)), OK);

	// loop: inc qword [rdi]; cmp dword [rdi+8], 0; je loop; ret
	constexpr std::array<uint8_t, 10> SPIN {0x48, 0xff, 0x07, 0x83, 0x7f, 0x08, 0x00, 0x74, 0xf7, 0xc3};
	uint64_t base = 0;
	for (int i = 0; i < 16 && base < 0x980000000; i++) {
		base = LoadModule(("kyty_signal_" + std::to_string(i) + ".prx").c_str())->base_vaddr;
		std::memcpy(reinterpret_cast<void*>(base), SPIN.data(), SPIN.size());

		SpinTarget target;
		target.code         = base;
		const int  before   = g_signal_count;
		Pthread    thread   = nullptr;
		ASSERT_EQ(PthreadCreate(&thread, nullptr, RunSpinTarget, &target, "SpinTarget"), OK);
		const bool started  = WaitWithDeadline([&] { return target.progress > 0; });
		const int  raised   = raise(thread, 30);
		const bool handled  = WaitWithDeadline([&] { return g_signal_count > before; });
		const auto progress = target.progress.load();
		const bool resumed  = WaitWithDeadline([&] { return target.progress > progress; });
		target.stop         = 1;
		EXPECT_EQ(PthreadJoin(thread, nullptr), OK);
		EXPECT_TRUE(started && raised == OK && handled && resumed) << std::hex << base;
		EXPECT_EQ(g_signal_thread.load(), target.id.load()) << std::hex << base;
	}
	EXPECT_GE(base, 0x980000000u);
	EXPECT_EQ(remove(30), OK);
}
#endif

// FreeBSD _umtx_op: the fourth argument is the size of the timeout structure.
TEST(Umtx, TakesEveryTimeoutFormAndRefusesInvalidRequests) {
	using namespace Libs::LibKernel;
	using Clock = std::chrono::steady_clock;
	using namespace std::chrono_literals;
	struct UmtxTime {
		KernelTimespec timeout;
		uint32_t       flags;
		uint32_t       clock_id;
	};
	constexpr int      WAIT = 2, WAKE = 3, WAIT_UINT = 11, WAIT_UINT_PRIVATE = 15, WAKE_PRIVATE = 16;
	constexpr uint32_t ABSTIME = 1, MONOTONIC = 4;
	SymbolDatabase     symbols;
	Libs::InitLibKernel_1(&symbols);
	const auto* symbol = symbols.FindByNid("04AjkP0jO9U", SymbolType::Func);
	ASSERT_NE(symbol, nullptr);
	const auto umtx_op =
	    reinterpret_cast<int(KYTY_SYSV_ABI*)(void*, int, uint64_t, void*, const void*)>(symbol->vaddr);
	// 0, or the POSIX error of a call that returned -1.
	const auto call = [&](void* address, int op, uint64_t value, uint64_t size, const void* timeout) {
		const int result = umtx_op(address, op, value, reinterpret_cast<void*>(size), timeout);
		return result == -1 ? *Libs::Posix::GetErrorAddr() : result;
	};

	uint64_t       word = 5;
	KernelTimespec brief {0, 2000000};
	for (const uint64_t size: {0, 8, 16}) {
		EXPECT_EQ(call(&word, WAIT, 5, size, &brief), Libs::Posix::POSIX_ETIMEDOUT) << size;
		EXPECT_EQ(call(&word, WAIT, 6, size, &brief), 0) << size;
	}
	EXPECT_EQ(call(&word, WAIT, 6, sizeof(UmtxTime), nullptr), 0);
	EXPECT_EQ(call(&word, WAKE, 1, 16, nullptr), 0);

	UmtxTime time {{0, 20000000}, 0, MONOTONIC};
	auto     start = Clock::now();
	EXPECT_EQ(call(&word, WAIT, 5, sizeof(time), &time), Libs::Posix::POSIX_ETIMEDOUT);
	EXPECT_GE(Clock::now() - start, 15ms);

	// An absolute time taken for a duration would wait for as long as the host has been running.
	KernelTimespec now {};
	ASSERT_EQ(KernelClockGettime(MONOTONIC, &now), OK);
	const int64_t end = now.tv_sec * 1000000000 + now.tv_nsec + 20000000;
	time              = {{end / 1000000000, end % 1000000000}, ABSTIME, MONOTONIC};
	std::atomic<int> waited {-1};
	start = Clock::now();
	std::thread waiter([&] { waited = call(&word, WAIT, 5, sizeof(time), &time); });
	const auto  give_up = start + 5s;
	while (waited < 0 && Clock::now() < give_up) {
		std::this_thread::sleep_for(1ms);
	}
	const auto elapsed = Clock::now() - start;
	(void)call(&word, WAKE, INT_MAX, 0, nullptr);
	waiter.join();
	EXPECT_EQ(waited, Libs::Posix::POSIX_ETIMEDOUT);
	EXPECT_GE(elapsed, 10ms);
	EXPECT_LT(elapsed, 5s);
	EXPECT_EQ(call(&word, WAIT, 5, sizeof(time), &time), Libs::Posix::POSIX_ETIMEDOUT); // now past
	EXPECT_EQ(call(&word, WAIT, 6, sizeof(time), &time), 0);

	time.clock_id = 12345;
	EXPECT_EQ(call(&word, WAIT, 5, sizeof(time), &time), Libs::Posix::POSIX_EINVAL);
	for (const KernelTimespec bad: {KernelTimespec {-1, 0}, {0, -1}, {0, 1000000000}}) {
		EXPECT_EQ(call(&word, WAIT, 5, sizeof(bad), &bad), Libs::Posix::POSIX_EINVAL);
	}

	// The 32-bit forms leave the next word out of the comparison.
	alignas(8) std::array<uint32_t, 2> words {7, 9};
	for (const int op: {WAIT_UINT, WAIT_UINT_PRIVATE}) {
		EXPECT_EQ(call(words.data(), op, 7, 16, &brief), Libs::Posix::POSIX_ETIMEDOUT) << op;
		EXPECT_EQ(call(words.data(), op, 8, 16, &brief), 0) << op;
	}
	waited = -1;
	std::thread sleeper([&] { waited = call(words.data(), WAIT_UINT_PRIVATE, 7, 0, nullptr); });
	const auto  wake_deadline = Clock::now() + 5s;
	while (waited < 0 && Clock::now() < wake_deadline) {
		EXPECT_EQ(call(words.data(), WAKE_PRIVATE, 1, 0, nullptr), 0);
		std::this_thread::sleep_for(1ms);
	}
	EXPECT_EQ(waited, 0);
	std::atomic_ref<uint32_t> {words[0]}.store(0); // ends the wait if the wake did not
	sleeper.join();

	EXPECT_EQ(call(&word, 0, 0, 0, nullptr), Libs::Posix::POSIX_EOPNOTSUPP);
	for (const int op: {-1, 27, 1000}) {
		EXPECT_EQ(call(&word, op, 0, 0, nullptr), Libs::Posix::POSIX_EINVAL) << op;
	}
}

} // namespace

int main(int argc, char** argv) {
	Common::InitializeThreads();
	Common::Subsystems subsystems;
	subsystems.Initialize<Config::Lifecycle>();
	subsystems.Initialize<Log::Lifecycle>();
	subsystems.Initialize<Libs::LibKernel::Memory::Lifecycle>();
	Libs::LibKernel::Initialize();
	Libs::LibKernel::PthreadInitSelfForMainThread();
	testing::InitGoogleTest(&argc, argv);
	const int result = RUN_ALL_TESTS();
	subsystems.Destroy();
	return result;
}
