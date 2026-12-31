// A signal raised by the game must stop the thread it is sent to: engines pause every thread this
// way before their garbage collector walks memory. ctest runs these with KYTY_SIGNAL_ON_TARGET=1.
#include "common/abi.h"
#include "common/emulatorConfig.h"
#include "common/interruptibleWait.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "kernel/eventFlag.h"
#include "kernel/eventQueue.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "kernel/semaphore.h"
#include "libs/errno.h"
#include "libs/network.h"
#include "loader/elf.h"
#include "loader/runtimeLinker.h"
#include "loader/symbolDatabase.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <immintrin.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <xbyak/xbyak.h>

namespace Libs {
void InitLibKernel_1(Loader::SymbolDatabase* symbols);
namespace LibUlt {
void InitUlt_1(Loader::SymbolDatabase* symbols);
} // namespace LibUlt
} // namespace Libs

namespace {

using namespace Libs::LibKernel;
using namespace std::chrono_literals;

constexpr int SIGUSR1_GUEST = 30;

// Only a stuck thread takes this long.
constexpr auto STUCK = 30s;

template <typename Predicate>
bool WaitFor(Predicate ready) {
	const auto deadline = std::chrono::steady_clock::now() + STUCK;
	while (!ready()) {
		if (std::chrono::steady_clock::now() >= deadline) {
			return false;
		}
		std::this_thread::sleep_for(100us);
	}
	return true;
}

// The address a game gets for an import.
uint64_t Import(const char* nid) {
	static Loader::SymbolDatabase symbols;
	static const bool             filled = [] {
        Libs::InitLibKernel_1(&symbols);
        Libs::LibUlt::InitUlt_1(&symbols);
        return true;
	}();
	(void)filled;
	const auto* symbol = symbols.FindByNid(nid, Loader::SymbolType::Func);
	EXPECT_NE(symbol, nullptr) << nid;
	return symbol != nullptr ? symbol->vaddr : 0;
}

int Raise(Pthread thread) {
	static const auto raise =
	    reinterpret_cast<int(KYTY_SYSV_ABI*)(Pthread, int)>(Import("il03nluKfMk"));
	return raise(thread, SIGUSR1_GUEST);
}

// One call the target makes from guest code.
struct Call {
	uint64_t function;
	uint64_t arguments[5];
};

template <typename... A>
Call MakeCall(uint64_t function, A... arguments) {
	return {function, {(uint64_t)arguments...}};
}

struct Target {
	std::atomic<uint64_t> progress {0}; // the guest code uses the fields down to calls
	std::atomic<uint64_t> stop {0};
	uint64_t              root = 0;
	std::array<Call, 6>   calls {};
	Pthread               thread = nullptr;
};
static_assert(offsetof(Target, root) == 16 && offsetof(Target, calls) == 24 && sizeof(Call) == 48);

// Several of these programs may run at once.
std::filesystem::path TemporaryFile(const char* extension) {
	return std::filesystem::temp_directory_path() /
	       ("kyty_signal_target_" + std::to_string(GetCurrentProcessId()) + extension);
}

// Memory of a loaded module.
uint8_t* ModuleMemory() {
	using namespace Loader;
	struct Image {
		Elf64_Ehdr                ehdr;
		std::array<Elf64_Phdr, 3> phdrs;
		std::array<Elf64_Dyn, 4>  dyn;
		char                      strings[16];
	};
	static uint8_t* const memory = [] {
		const Image image {
		    .ehdr    = {.e_ident     = {0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB, EV_CURRENT,
		                                ELFOSABI_FREEBSD, 2},
		                .e_type      = ET_DYNAMIC,
		                .e_machine   = EM_X86_64,
		                .e_version   = EV_CURRENT,
		                .e_phoff     = offsetof(Image, phdrs),
		                .e_phentsize = sizeof(Elf64_Phdr),
		                .e_phnum     = 3},
		    .phdrs   = {{{PT_LOAD, PF_X, 0, 0, 0, 0, 0x4000, 0x4000},
		                 {PT_DYNAMIC, PF_R, offsetof(Image, dyn), 0, 0, sizeof(Image::dyn),
		                  sizeof(Image::dyn), 8},
		                 {PT_OS_DYNLIBDATA, PF_R, offsetof(Image, strings), 0, 0,
		                  sizeof(Image::strings), 0, 8}}},
		    .dyn     = {{{DT_PLTREL, {DT_RELA}}, {DT_OS_STRTAB, {0}}, {DT_SONAME, {1}}, {DT_NULL, {0}}}},
		    .strings = "\0signal.prx",
		};
		const auto path = TemporaryFile(".prx");
		std::ofstream(path, std::ios::binary)
		    .write(reinterpret_cast<const char*>(&image), sizeof(image));
		return reinterpret_cast<uint8_t*>(
		    Common::Singleton<RuntimeLinker>::Instance()->LoadProgram(path)->base_vaddr);
	}();
	return memory;
}

// Runs target.calls again and again, with root in r12 only.
pthread_entry_func_t CallLoop() {
	static const auto entry = [] {
		Xbyak::CodeGenerator c(0x1000, ModuleMemory());
		Xbyak::Label         loop;
		Xbyak::Label         next;
		Xbyak::Label         done;
		c.push(c.rbx);
		c.push(c.r12);
		c.push(c.r13);
		c.mov(c.rbx, c.rdi);
		c.mov(c.r12, c.ptr[c.rbx + offsetof(Target, root)]);
		c.L(loop);
		c.lea(c.r13, c.ptr[c.rbx + offsetof(Target, calls)]);
		c.L(next);
		c.mov(c.rax, c.ptr[c.r13]);
		c.test(c.rax, c.rax);
		c.jz(done);
		c.mov(c.rdi, c.ptr[c.r13 + 8]);
		c.mov(c.rsi, c.ptr[c.r13 + 16]);
		c.mov(c.rdx, c.ptr[c.r13 + 24]);
		c.mov(c.rcx, c.ptr[c.r13 + 32]);
		c.mov(c.r8, c.ptr[c.r13 + 40]);
		c.call(c.rax);
		c.add(c.r13, sizeof(Call));
		c.jmp(next);
		c.L(done);
		c.inc(c.qword[c.rbx]);
		c.cmp(c.qword[c.rbx + offsetof(Target, stop)], 0);
		c.je(loop);
		c.pop(c.r13);
		c.pop(c.r12);
		c.pop(c.rbx);
		c.xor_(c.eax, c.eax);
		c.ret();
		return reinterpret_cast<pthread_entry_func_t>(ModuleMemory());
	}();
	return entry;
}

// What the handler saw. It holds its thread until the gate opens, as a suspend handler does.
struct Held {
	std::atomic<int>      entered {0};
	std::atomic<int>      left {0};
	std::atomic<int>      depth {0};
	std::atomic<int>      deepest {0};
	std::atomic<int>      off_target {0};
	std::atomic<int>      off_stack {0};
	std::atomic<int>      lost_roots {0};
	std::atomic<int>      gate {0}; // signals allowed to end
	std::atomic<Target*>  target {nullptr};
	std::atomic<uint64_t> root {0};

	void Reset(Target* new_target) {
		for (auto* counter: {&entered, &left, &depth, &deepest, &off_target, &off_stack, &lost_roots,
		                     &gate}) {
			*counter = 0;
		}
		target = new_target;
	}
} g_held;

void KYTY_SYSV_ABI HoldThread(int /*signum*/, void* context) {
	const int depth = ++g_held.depth;
	g_held.deepest  = std::max(g_held.deepest.load(), depth);
	auto* target    = g_held.target.load();

	if (PthreadGetHostThreadId(target->thread) != GetCurrentThreadId()) {
		g_held.off_target++;
	}
	uint64_t   stack_address = 0;
	uint64_t   stack_size    = 0;
	const auto here          = reinterpret_cast<uint64_t>(&stack_address);
	PthreadGetGuestStack(target->thread, &stack_address, &stack_size);
	const uint64_t stack_end = stack_address + stack_size;
	if (here < stack_address || here >= stack_end) {
		g_held.off_stack++;
	}
	// A collector looks for objects in the registers it is given and from the given rsp up.
	if (const uint64_t root = target->root; root != 0) {
		constexpr size_t REGISTERS = 16;
		constexpr size_t RSP       = 0xf8 / sizeof(uint64_t);
		const auto*      registers = static_cast<const uint64_t*>(context);
		const auto       rsp       = registers[RSP];
		bool             found     = std::find(registers, registers + REGISTERS, root) !=
		             registers + REGISTERS;
		if (rsp >= stack_address && rsp < stack_end) {
			found = found || std::find(reinterpret_cast<const uint64_t*>(rsp),
			                           reinterpret_cast<const uint64_t*>(stack_end),
			                           root) != reinterpret_cast<const uint64_t*>(stack_end);
		}
		if (!found) {
			g_held.lost_roots++;
		}
	}

	const int number = ++g_held.entered;
	while (g_held.gate < number) {
		KernelUsleep(200); // a wait of ours inside the handler
	}
	g_held.depth--;
	g_held.left++;
}

// Called by the target. Functions, because + on a lambda drops the guest calling convention.
void KYTY_SYSV_ABI SetWord(uint32_t* word, uint32_t value) {
	*word = value;
}

struct {
	std::mutex              mutex;
	std::condition_variable changed;
	uint64_t                count = 0;
} g_host_gate;

// Like the waits for a network event set or a user-level thread.
void KYTY_SYSV_ABI WaitAtHostGate() {
	std::unique_lock lock(g_host_gate.mutex);
	Common::WaitPolled(g_host_gate.changed, lock, [] { return g_host_gate.count != 0; });
	g_host_gate.count--;
}

void KYTY_SYSV_ABI UseHeap() {
	std::vector<std::unique_ptr<uint8_t[]>> blocks;
	for (size_t size = 16; size < 4000; size += 40) {
		blocks.push_back(std::make_unique<uint8_t[]>(size));
	}
}

void KYTY_SYSV_ABI UseLog() {
	for (int i = 0; i < 3; i++) {
		LOGF("signal test line %d\n", i);
	}
}

void KYTY_SYSV_ABI UseMemoryMap() {
	void* address = nullptr;
	if (Memory::KernelMapNamedFlexibleMemory(&address, 0x4000, 3, 0, "signal") == OK) {
		Memory::KernelMunmap(reinterpret_cast<uint64_t>(address), 0x4000);
	}
}

template <typename F>
uint64_t Address(F* function) {
	return reinterpret_cast<uint64_t>(function);
}

class SignalTarget: public testing::Test {
protected:
	void SetUp() override {
		const auto install =
		    reinterpret_cast<int(KYTY_SYSV_ABI*)(int, void*)>(Import("WkwEd3N7w0Y"));
		ASSERT_EQ(install(SIGUSR1_GUEST, reinterpret_cast<void*>(HoldThread)), OK);
	}
	void TearDown() override {
		const auto remove = reinterpret_cast<int(KYTY_SYSV_ABI*)(int)>(Import("Qhv5ARAoOEc"));
		EXPECT_EQ(remove(SIGUSR1_GUEST), OK);
	}
};

Target* StartTarget(const std::vector<Call>& calls) {
	auto* target = new Target; // left behind when its thread is stuck
	std::copy(calls.begin(), calls.end(), target->calls.begin());
	target->root = 0x5ca1ab1e00000000 + static_cast<uint32_t>(reinterpret_cast<uint64_t>(target));
	EXPECT_EQ(PthreadCreate(&target->thread, nullptr, CallLoop(), target, "Target"), OK);
	return target;
}

void EndTarget(Target* target, const std::function<void()>& wake) {
	target->stop = 1;
	std::atomic<bool> ended {false};
	std::thread       waker([&] {
        while (!ended) {
            wake();
            std::this_thread::sleep_for(200us);
        }
	});
	EXPECT_EQ(PthreadJoin(target->thread, nullptr), OK);
	ended = true;
	waker.join();
	delete target;
}

// Holds the target in the handler. wake ends one wait of the target and must not lose its effect.
void HoldInWait(const std::vector<Call>& calls, const std::function<void()>& wake) {
	auto* target = StartTarget(calls);
	g_held.Reset(target);
	EXPECT_TRUE(WaitFor([&] { wake(); return target->progress > 2; })) << "the target never ran";
	for (int i = 0; i < 20 && !testing::Test::HasFailure(); i++) {
		// Let it reach the wait in most rounds; the other rounds signal it on its way there.
		std::this_thread::sleep_for(i % 4 == 0 ? 0ms : 2ms);
		ASSERT_EQ(Raise(target->thread), OK);
		ASSERT_TRUE(WaitFor([&] { return g_held.entered == i + 1; })) << "round " << i;
		const uint64_t progress = target->progress;
		wake();
		std::this_thread::sleep_for(3ms);
		EXPECT_EQ(target->progress, progress) << "the thread ran on during its handler, round " << i;
		g_held.gate++;
		ASSERT_TRUE(WaitFor([&] { return g_held.left == i + 1; }));
		EXPECT_TRUE(WaitFor([&] { return target->progress > progress; }))
		    << "the wake-up sent during the handler was lost, round " << i;
	}
	std::printf("  handler off its target: %d, off its stack: %d, lost roots: %d of %d\n",
	            g_held.off_target.load(), g_held.off_stack.load(), g_held.lost_roots.load(),
	            g_held.entered.load());
	EXPECT_EQ(g_held.off_target, 0);
	EXPECT_EQ(g_held.off_stack, 0);
	EXPECT_EQ(g_held.lost_roots, 0);
	g_held.gate = INT_MAX;
	EndTarget(target, wake);
}

TEST_F(SignalTarget, HoldsAGuestLoop) {
	HoldInWait({}, [] {});
}

TEST_F(SignalTarget, HoldsAConditionWait) {
	PthreadMutex mutex = nullptr;
	PthreadCond  cond  = nullptr;
	ASSERT_EQ(PthreadMutexInit(&mutex, nullptr, "m"), OK);
	ASSERT_EQ(PthreadCondInit(&cond, nullptr, "c"), OK);
	const auto wake = [&] { PthreadCondSignal(&cond); };
	for (const bool timed: {false, true}) {
		HoldInWait({MakeCall(Import("9UK1vLZQft4"), &mutex),
		            timed ? MakeCall(Import("BmMjYxmew1w"), &cond, &mutex, 60000000)
		                  : MakeCall(Import("WKAXJ4XBPQ4"), &cond, &mutex),
		            MakeCall(Import("tn3VlD0hG60"), &mutex)},
		           wake);
	}
}

TEST_F(SignalTarget, HoldsASemaphoreWait) {
	Semaphore::KernelSema sema = nullptr;
	ASSERT_EQ(Semaphore::KernelCreateSema(&sema, "s", 1, 0, 1000000, nullptr), OK);
	const auto wake = [&] { Semaphore::KernelSignalSema(sema, 1); };
	HoldInWait({MakeCall(Import("Zxa0VhQVTsk"), sema, 1, nullptr)}, wake);
	KernelUseconds timeout = 0;
	HoldInWait({MakeCall(Address(SetWord), &timeout, 60000000),
	            MakeCall(Import("Zxa0VhQVTsk"), sema, 1, &timeout)},
	           wake);
	EXPECT_EQ(Semaphore::KernelDeleteSema(sema), OK);
}

TEST_F(SignalTarget, HoldsAPosixSemaphoreWait) {
	alignas(16) std::array<uint8_t, 64> sem {};
	ASSERT_EQ(Semaphore::PthreadSemInit(sem.data(), 0, 0, "p"), OK);
	const auto wake = [&] { Semaphore::PthreadSemPost(sem.data()); };
	HoldInWait({MakeCall(Import("C36iRE0F5sE"), sem.data())}, wake);
	HoldInWait({MakeCall(Import("fjN6NQHhK8k"), sem.data(), 60000000)}, wake);
	EXPECT_EQ(Semaphore::PthreadSemDestroy(sem.data()), OK);
}

TEST_F(SignalTarget, HoldsAnEventFlagWait) {
	constexpr uint32_t OR_CLEAR = 0x02 | 0x20;
	EventFlag::KernelEventFlag flag = nullptr;
	ASSERT_EQ(EventFlag::KernelCreateEventFlag(&flag, "f", 0x21, 0, nullptr), OK);
	const auto wake = [&] { EventFlag::KernelSetEventFlag(flag, 1); };
	HoldInWait({MakeCall(Import("JTvBflhYazQ"), flag, 1, OR_CLEAR, nullptr, nullptr)}, wake);
	KernelUseconds timeout = 0;
	HoldInWait({MakeCall(Address(SetWord), &timeout, 60000000),
	            MakeCall(Import("JTvBflhYazQ"), flag, 1, OR_CLEAR, nullptr, &timeout)},
	           wake);
	EXPECT_EQ(EventFlag::KernelDeleteEventFlag(flag), OK);
}

TEST_F(SignalTarget, HoldsAnEventQueueWait) {
	EventQueue::KernelEqueue queue = 0;
	ASSERT_EQ(EventQueue::KernelCreateEqueue(&queue, "q"), OK);
	ASSERT_EQ(EventQueue::KernelAddUserEventEdge(queue, 7), OK);
	static EventQueue::KernelEvent event;
	static int                     count;
	static KernelUseconds          timeout = 60000000;
	const auto wake = [&] { EventQueue::KernelTriggerUserEvent(queue, 7, nullptr); };
	for (const bool timed: {false, true}) {
		HoldInWait(
		    {MakeCall(Import("fzyMKs9kim0"), queue, &event, 1, &count, timed ? &timeout : nullptr)},
		    wake);
	}
	EXPECT_EQ(EventQueue::KernelDeleteEqueue(queue), OK);
}

TEST_F(SignalTarget, HoldsAnAddressWait) {
	alignas(8) static std::atomic<uint32_t> word {0};
	const auto wake_address =
	    reinterpret_cast<int(KYTY_SYSV_ABI*)(void*, int)>(Import("q2y-wDIVWZA"));
	// A wake-up without a new value counts only for a thread that already waits.
	const auto wake = [&] {
		word = 1;
		wake_address(&word, 1);
	};
	HoldInWait({MakeCall(Import("Hc4CaR6JBL0"), &word, 0, nullptr),
	            MakeCall(Address(SetWord), &word, 0)},
	           wake);
}

TEST_F(SignalTarget, HoldsASleep) {
	HoldInWait({MakeCall(Import("1jfXLRVzisc"), 300)}, [] {});
	HoldInWait({MakeCall(Import("1jfXLRVzisc"), 40000)}, [] {});
}

TEST_F(SignalTarget, HoldsAWaitInHostCode) {
	HoldInWait({MakeCall(Address(WaitAtHostGate)), MakeCall(Import("aI+OeCz8xrQ"))}, [] {
		{
			std::scoped_lock lock(g_host_gate.mutex);
			g_host_gate.count++;
		}
		g_host_gate.changed.notify_one();
	});
}

TEST_F(SignalTarget, HoldsANetworkWait) {
	namespace Net = Libs::Network::Net;
	const int socket = Net::Socket(2, 2, 0);
	ASSERT_GE(socket, 0);
	std::array<uint8_t, 16> address {16, 2, 0, 0, 127, 0, 0, 1};
	uint32_t                size = address.size();
	ASSERT_EQ(Net::Bind(socket, address.data(), size), 0);
	ASSERT_EQ(Net::Getsockname(socket, address.data(), &size), 0);
	static char     byte;
	static uint32_t descriptors[32];
	const auto      wake    = [&] { Net::Sendto(socket, "x", 1, 0, address.data(), size); };
	const auto      receive = MakeCall(Address(Net::Recv), socket, &byte, 1, 0);
	const auto      self    = MakeCall(Import("aI+OeCz8xrQ"));
	HoldInWait({receive, self}, wake);
	HoldInWait({MakeCall(Address(SetWord), &descriptors[socket / 32], 1u << (socket % 32)),
	            MakeCall(Address(Net::Select), socket + 1, descriptors, nullptr, nullptr, nullptr),
	            receive, self},
	           wake);
	EXPECT_EQ(Net::SocketClose(socket), 0);
}

void* KYTY_SYSV_ABI WaitForFlag(void* flag) {
	while (!*static_cast<std::atomic<bool>*>(flag)) {
		KernelUsleep(1000);
	}
	return nullptr;
}

TEST_F(SignalTarget, HoldsAJoin) {
	std::atomic<bool> end {false};
	Pthread           other = nullptr;
	ASSERT_EQ(PthreadCreate(&other, nullptr, WaitForFlag, &end, "Other"), OK);
	std::atomic<uint32_t> joining {0};
	auto* target = StartTarget({MakeCall(Address(SetWord), &joining, 1),
	                            MakeCall(Address(PthreadJoin), other, nullptr)});
	g_held.Reset(target);
	ASSERT_TRUE(WaitFor([&] { return joining != 0; }));
	for (int i = 0; i < 5; i++) {
		std::this_thread::sleep_for(3ms);
		ASSERT_EQ(Raise(target->thread), OK);
		ASSERT_TRUE(WaitFor([&] { return g_held.entered == i + 1; }));
		end = i == 4;
		std::this_thread::sleep_for(3ms);
		EXPECT_EQ(target->progress, 0u);
		g_held.gate++;
		ASSERT_TRUE(WaitFor([&] { return g_held.left == i + 1; }));
	}
	EXPECT_TRUE(WaitFor([&] { return target->progress > 0; }));
	EXPECT_EQ(g_held.off_target, 0);
	EXPECT_EQ(g_held.lost_roots, 0);
	EndTarget(target, [] {});
}

// The thread that raised the signal can still take a lock its target waits for.
TEST_F(SignalTarget, LeavesTheLockItsTargetWaitsFor) {
	PthreadMutex  mutex  = nullptr;
	PthreadRwlock rwlock = nullptr;
	ASSERT_EQ(PthreadMutexInit(&mutex, nullptr, "m"), OK);
	ASSERT_EQ(PthreadRwlockInit(&rwlock, nullptr, "rw"), OK);
	Semaphore::KernelSema sema = nullptr; // used as a lock
	ASSERT_EQ(Semaphore::KernelCreateSema(&sema, "s", 1, 1, 1, nullptr), OK);
	constexpr KernelUseconds LONG_WAIT = 30000000;

	struct Lock {
		const char*                name;
		std::vector<Call>     calls;
		std::function<int()>       take;
		std::function<void()>      release;
	};
	const std::array<Lock, 3> locks {{
	    {"mutex",
	     {MakeCall(Import("9UK1vLZQft4"), &mutex), MakeCall(Import("tn3VlD0hG60"), &mutex)},
	     [&] { return PthreadMutexTimedlock(&mutex, LONG_WAIT); },
	     [&] { PthreadMutexUnlock(&mutex); }},
	    {"rwlock",
	     {MakeCall(Import("mqdNorrB+gI"), &rwlock), MakeCall(Import("+L98PIbGttk"), &rwlock)},
	     [&] { return PthreadRwlockTimedrdlock(&rwlock, LONG_WAIT); },
	     [&] { PthreadRwlockUnlock(&rwlock); }},
	    {"semaphore",
	     {MakeCall(Import("Zxa0VhQVTsk"), sema, 1, nullptr),
	      MakeCall(Import("4czppHBiriw"), sema, 1)},
	     [&] {
		     KernelUseconds left = LONG_WAIT;
		     return Semaphore::KernelWaitSema(sema, 1, &left);
	     },
	     [&] { Semaphore::KernelSignalSema(sema, 1); }},
	}};
	for (const auto& lock: locks) {
		SCOPED_TRACE(lock.name);
		ASSERT_EQ(lock.take(), OK);
		auto* target = StartTarget(lock.calls);
		g_held.Reset(target);
		for (int i = 0; i < 10 && !HasFailure(); i++) {
			std::this_thread::sleep_for(3ms);
			ASSERT_EQ(Raise(target->thread), OK);
			ASSERT_TRUE(WaitFor([&] { return g_held.entered == i + 1; }));
			const uint64_t progress = target->progress;
			lock.release();
			EXPECT_EQ(lock.take(), OK) << "the lock went to the held thread";
			EXPECT_EQ(target->progress, progress);
			g_held.gate++;
			ASSERT_TRUE(WaitFor([&] { return g_held.left == i + 1; }));
			lock.release();
			EXPECT_TRUE(WaitFor([&] { return target->progress > progress; }));
			EXPECT_EQ(lock.take(), OK);
		}
		EXPECT_EQ(g_held.off_target, 0);
		g_held.gate = INT_MAX;
		lock.release();
		EndTarget(target, [] {});
	}
	EXPECT_EQ(Semaphore::KernelDeleteSema(sema), OK);
}

// A handler that started inside one of our locks would hold it, and stop whoever needs it.
TEST_F(SignalTarget, NeverHoldsAnInternalLock) {
	const std::array<std::pair<const char*, void(KYTY_SYSV_ABI*)()>, 3> kinds {
	    {{"heap", UseHeap}, {"log", UseLog}, {"memory map", UseMemoryMap}}};
	for (const auto& [name, work]: kinds) {
		SCOPED_TRACE(name);
		// The last call stands for the return of any import.
		auto* target = StartTarget(
		    {MakeCall(Address(work)), MakeCall(Import("aI+OeCz8xrQ"))});
		g_held.Reset(target);
		ASSERT_TRUE(WaitFor([&] { return target->progress > 2; }));
		int moved = 0;
		for (int i = 0; i < 100 && !HasFailure(); i++) {
			std::this_thread::sleep_for(std::chrono::microseconds(i * 37 % 500));
			ASSERT_EQ(Raise(target->thread), OK);
			ASSERT_TRUE(WaitFor([&] { return g_held.entered == i + 1; })) << "round " << i;
			const uint64_t    progress = target->progress;
			std::atomic<bool> worked {false};
			std::thread       other([&] {
                for (const auto& kind: kinds) {
                    kind.second();
                }
                worked = true;
			});
			EXPECT_TRUE(WaitFor([&] { return worked.load(); }))
			    << "the held thread keeps an internal lock, round " << i;
			moved += target->progress != progress;
			g_held.gate++;
			other.join();
			ASSERT_TRUE(WaitFor([&] { return g_held.left == i + 1; }));
		}
		std::printf("  %s: off its target %d, ran on %d, lost roots %d of %d\n", name,
		            g_held.off_target.load(), moved, g_held.lost_roots.load(),
		            g_held.entered.load());
		EXPECT_EQ(g_held.off_target, 0);
		EXPECT_EQ(moved, 0);
		EXPECT_EQ(g_held.lost_roots, 0);
		g_held.gate = INT_MAX;
		EndTarget(target, [] {});
	}
}

std::mutex g_slow_lock;

// Like a slow file read under a lock of ours.
void KYTY_SYSV_ABI SleepUnderALock() {
	std::lock_guard lock(g_slow_lock);
	for (int i = 0; i < 30; i++) {
		Common::Thread::SleepMicro(10000);
	}
}

TEST_F(SignalTarget, WaitsForTheEndOfALongCallUnderALock) {
	auto* target = StartTarget({MakeCall(Address(SleepUnderALock)), MakeCall(Import("aI+OeCz8xrQ"))});
	g_held.Reset(target);
	for (int i = 0; i < 4 && !HasFailure(); i++) {
		ASSERT_EQ(Raise(target->thread), OK);
		ASSERT_TRUE(WaitFor([&] { return g_held.entered == i + 1; }));
		std::unique_lock lock(g_slow_lock, std::try_to_lock);
		EXPECT_TRUE(lock.owns_lock()) << "the held thread keeps an internal lock, round " << i;
		g_held.gate++;
		ASSERT_TRUE(WaitFor([&] { return g_held.left == i + 1; }));
	}
	EXPECT_EQ(g_held.off_target, 0);
	EndTarget(target, [] {});
}

struct {
	std::atomic<int>  stopped {0};
	std::atomic<int>  off_target {0};
	std::atomic<int>  left {0};
	std::atomic<bool> go {false};
} g_world;

void KYTY_SYSV_ABI StopUntilToldToGo(int /*signum*/, void* /*context*/) {
	if (PthreadGetHostThreadId(PthreadSelf()) != GetCurrentThreadId()) {
		g_world.off_target++;
	}
	g_world.stopped++;
	while (!g_world.go) {
		KernelUsleep(200);
	}
	g_world.left++;
}

// Stops all these threads at once, then lets them go on. One may wait for what another one owns.
void StopTheWorld(const std::vector<Target*>& targets) {
	const auto remove  = reinterpret_cast<int(KYTY_SYSV_ABI*)(int)>(Import("Qhv5ARAoOEc"));
	const auto install = reinterpret_cast<int(KYTY_SYSV_ABI*)(int, void*)>(Import("WkwEd3N7w0Y"));
	const int  count   = static_cast<int>(targets.size());
	ASSERT_EQ(remove(SIGUSR1_GUEST), OK);
	ASSERT_EQ(install(SIGUSR1_GUEST, reinterpret_cast<void*>(StopUntilToldToGo)), OK);
	g_world.stopped    = 0;
	g_world.off_target = 0;
	g_world.left       = 0;
	g_world.go         = false;
	for (auto* target: targets) {
		ASSERT_EQ(Raise(target->thread), OK);
	}
	EXPECT_TRUE(WaitFor([&] { return g_world.stopped == count; }))
	    << g_world.stopped << " of " << count << " threads stopped";
	g_world.go = true;
	ASSERT_FALSE(testing::Test::HasFailure());
	ASSERT_TRUE(WaitFor([&] { return g_world.left == count; }));
	EXPECT_EQ(g_world.off_target, 0);
}

// The library's mutex stays locked while its owner runs game code.
TEST_F(SignalTarget, StopsAThreadThatWaitsForALibraryMutex) {
	alignas(16) static std::array<uint8_t, 256> mutex;
	using Function    = int(KYTY_SYSV_ABI*)(void*);
	const auto create = reinterpret_cast<int(KYTY_SYSV_ABI*)(void*, const char*, void*, const void*, uint32_t)>(
	    Import("mmt8Sa6tL6c"));
	const auto lock   = Import("8hEGkR1pfr8");
	const auto unlock = Import("h0XebKiMBtk");
	ASSERT_EQ(create(mutex.data(), "m", nullptr, nullptr, 0), OK);
	ASSERT_EQ(reinterpret_cast<Function>(lock)(mutex.data()), OK);
	auto* target = StartTarget({MakeCall(lock, mutex.data()), MakeCall(unlock, mutex.data())});
	std::this_thread::sleep_for(5ms);
	for (int i = 0; i < 5; i++) {
		StopTheWorld({target});
		ASSERT_FALSE(HasFailure());
	}
	EXPECT_EQ(target->progress, 0);
	ASSERT_EQ(reinterpret_cast<Function>(unlock)(mutex.data()), OK);
	EXPECT_TRUE(WaitFor([&] { return target->progress > 0; }));
	EndTarget(target, [] {});
}

std::atomic<int>  g_callbacks {0};
std::atomic<bool> g_callback_go {false};

void KYTY_SYSV_ABI SlowCallback(int /*event*/, void* /*arg*/) {
	g_callbacks++;
	while (!g_callback_go) {
		KernelUsleep(200);
	}
}

// The emulator calls the game with its lock held: both the caller and a thread that waits for the
// lock must stop.
TEST_F(SignalTarget, StopsThreadsAroundACallbackUnderALock) {
	namespace NetCtl = Libs::Network::NetCtl;
	int id           = 0;
	ASSERT_EQ(NetCtl::NetCtlRegisterCallback(SlowCallback, nullptr, &id), OK);
	auto* caller = StartTarget({MakeCall(Address(NetCtl::NetCtlCheckCallback))});
	ASSERT_TRUE(WaitFor([] { return g_callbacks == 1; }));
	auto* waiter = StartTarget({MakeCall(Address(NetCtl::NetCtlCheckCallback))});
	std::this_thread::sleep_for(5ms);
	for (int i = 0; i < 5; i++) {
		StopTheWorld({waiter, caller});
		ASSERT_FALSE(HasFailure());
	}
	EXPECT_EQ(caller->progress + waiter->progress, 0);
	g_callback_go = true;
	EndTarget(caller, [] {});
	EndTarget(waiter, [] {});
	EXPECT_EQ(NetCtl::NetCtlUnregisterCallback(id), OK);
}

TEST_F(SignalTarget, StopsTwoReceiversOfOneSocket) {
	namespace Net = Libs::Network::Net;
	std::array<uint8_t, 16> address {16, 2, 0, 0, 127, 0, 0, 1};
	uint32_t                size     = address.size();
	const int               listener = Net::Socket(2, 1, 0);
	const int               sender   = Net::Socket(2, 1, 0);
	ASSERT_EQ(Net::Bind(listener, address.data(), size), 0);
	ASSERT_EQ(Net::Listen(listener, 1), 0);
	ASSERT_EQ(Net::Getsockname(listener, address.data(), &size), 0);
	ASSERT_EQ(Net::Connect(sender, address.data(), size), 0);
	const int receiver = Net::Accept(listener, nullptr, nullptr);
	ASSERT_GE(receiver, 0);
	static char byte;
	const auto  receive = MakeCall(Address(Net::Recv), receiver, &byte, 1, 0);
	auto*       first   = StartTarget({receive});
	auto*       second  = StartTarget({receive});
	std::this_thread::sleep_for(5ms);
	for (int i = 0; i < 5; i++) {
		StopTheWorld({first, second});
		ASSERT_FALSE(HasFailure());
	}
	const auto wake = [&] { Net::Send(sender, "xx", 2, 0); }; // one byte for each, whoever is first
	first->stop = second->stop = 1;
	EndTarget(first, wake);
	EndTarget(second, wake);
	for (const int socket: {receiver, sender, listener}) {
		EXPECT_EQ(Net::SocketClose(socket), 0);
	}
}

TEST_F(SignalTarget, HoldsASelectWithoutSockets) {
	const auto               select = Address(Libs::Network::Net::Select);
	static constexpr int64_t TIMEOUT[2] {0, 40000};
	HoldInWait({MakeCall(select, 0, nullptr, nullptr, nullptr, TIMEOUT)}, [] {});
	auto* target = StartTarget({MakeCall(select, 0, nullptr, nullptr, nullptr, nullptr)});
	StopTheWorld({target}); // left behind: nothing ends this wait
	std::this_thread::sleep_for(5ms);
	ASSERT_FALSE(HasFailure());
	StopTheWorld({target});
	EXPECT_EQ(target->progress, 0);
}

TEST_F(SignalTarget, RefusesToJoinItself) {
	EXPECT_EQ(PthreadJoin(PthreadSelf(), nullptr), KERNEL_ERROR_EDEADLK);
}

TEST_F(SignalTarget, RunsARaiseDuringTheHandlerAfterIt) {
	auto* target = StartTarget({MakeCall(Import("1jfXLRVzisc"), 100)});
	g_held.Reset(target);
	ASSERT_TRUE(WaitFor([&] { return target->progress > 2; }));
	ASSERT_EQ(Raise(target->thread), OK);
	ASSERT_TRUE(WaitFor([&] { return g_held.entered == 1; }));
	ASSERT_EQ(Raise(target->thread), OK);
	std::this_thread::sleep_for(20ms);
	EXPECT_EQ(g_held.entered, 1) << "the handler ran inside itself";
	g_held.gate = 1;
	EXPECT_TRUE(WaitFor([&] { return g_held.entered == 2; })) << "the second signal was lost";
	g_held.gate = INT_MAX;
	EndTarget(target, [] {});
	EXPECT_EQ(g_held.deepest, 1);
	EXPECT_EQ(g_held.left, 2);
}

struct TimedWait {
	std::function<int(KernelUseconds*)> wait;
	std::atomic<bool>                   started {false};
	int                                 result = OK;
	KernelUseconds                      left   = 100000;
	std::chrono::nanoseconds            elapsed {};
};

void* KYTY_SYSV_ABI RunTimedWait(void* arg) {
	auto& wait       = *static_cast<TimedWait*>(arg);
	wait.started     = true;
	const auto start = std::chrono::steady_clock::now();
	wait.result      = wait.wait(&wait.left);
	wait.elapsed     = std::chrono::steady_clock::now() - start;
	return nullptr;
}

// The timeout covers the time spent in the handler, and never ends early.
TEST_F(SignalTarget, KeepsTheDeadlineOfAWait) {
	Semaphore::KernelSema sema = nullptr;
	ASSERT_EQ(Semaphore::KernelCreateSema(&sema, "s", 1, 0, 1, nullptr), OK);
	EventFlag::KernelEventFlag flag = nullptr;
	ASSERT_EQ(EventFlag::KernelCreateEventFlag(&flag, "f", 0x21, 0, nullptr), OK);
	const std::array<std::function<int(KernelUseconds*)>, 2> waits {
	    [&](KernelUseconds* left) { return Semaphore::KernelWaitSema(sema, 1, left); },
	    [&](KernelUseconds* left) {
		    return EventFlag::KernelWaitEventFlag(flag, 1, 0x02, nullptr, left);
	    }};
	for (const auto& function: waits) {
		TimedWait wait {.wait = function};
		Target    target;
		ASSERT_EQ(PthreadCreate(&target.thread, nullptr, RunTimedWait, &wait, "Timed"), OK);
		g_held.Reset(&target);
		g_held.gate = INT_MAX;
		ASSERT_TRUE(WaitFor([&] { return wait.started.load(); }));
		std::this_thread::sleep_for(5ms);
		ASSERT_EQ(Raise(target.thread), OK);
		ASSERT_EQ(PthreadJoin(target.thread, nullptr), OK);
		EXPECT_EQ(wait.result, KERNEL_ERROR_ETIMEDOUT);
		EXPECT_EQ(wait.left, 0u);
		EXPECT_GE(wait.elapsed, 100ms);
	}
	EXPECT_EQ(Semaphore::KernelDeleteSema(sema), OK);
	EXPECT_EQ(EventFlag::KernelDeleteEventFlag(flag), OK);
}

TEST_F(SignalTarget, RefusesAThreadThatEnded) {
	g_held.gate = INT_MAX;
	for (int i = 0; i < 100 && !HasFailure(); i++) {
		auto* target = StartTarget({MakeCall(Import("aI+OeCz8xrQ"))});
		g_held.Reset(target);
		g_held.gate = INT_MAX;
		ASSERT_TRUE(WaitFor([&] { return target->progress > 0; }));
		target->stop = 1;
		EXPECT_TRUE(WaitFor([&] { return Raise(target->thread) == KERNEL_ERROR_ESRCH; }))
		    << "a thread that ended still takes signals";
		auto* thread = target->thread;
		EXPECT_EQ(PthreadJoin(thread, nullptr), OK);
		EXPECT_EQ(g_held.off_target, 0);
		EXPECT_FALSE(PthreadHasAnyPendingSignal(thread));
		delete target;
	}
}

void KYTY_SYSV_ABI EndThread(int /*signum*/, void* /*context*/) {
	PthreadExit(nullptr);
}

// The handler may end its thread.
TEST_F(SignalTarget, LetsTheHandlerEndItsThread) {
	const auto remove  = reinterpret_cast<int(KYTY_SYSV_ABI*)(int)>(Import("Qhv5ARAoOEc"));
	const auto install = reinterpret_cast<int(KYTY_SYSV_ABI*)(int, void*)>(Import("WkwEd3N7w0Y"));
	ASSERT_EQ(remove(SIGUSR1_GUEST), OK);
	ASSERT_EQ(install(SIGUSR1_GUEST, reinterpret_cast<void*>(EndThread)), OK);

	for (const auto& calls: {std::vector<Call> {}, std::vector<Call> {MakeCall(Import("1jfXLRVzisc"), 40000)},
	                         std::vector<Call> {MakeCall(Address(UseHeap)), MakeCall(Import("aI+OeCz8xrQ"))}}) {
		auto* target = StartTarget(calls);
		ASSERT_TRUE(WaitFor([&] { return target->progress != 0; }));
		ASSERT_EQ(Raise(target->thread), OK);
		ASSERT_EQ(PthreadJoin(target->thread, nullptr), OK);
		delete target;
	}
}

Semaphore::KernelSema g_stopped = nullptr;
Semaphore::KernelSema g_resume  = nullptr;

void KYTY_SYSV_ABI Suspend(int /*signum*/, void* /*context*/) {
	Semaphore::KernelSignalSema(g_stopped, 1);
	Semaphore::KernelWaitSema(g_resume, 1, nullptr);
}

// The pair a collector uses: every thread stops in its handler, says so, and waits to go on.
TEST_F(SignalTarget, StopsAndResumesEveryThread) {
	const auto remove  = reinterpret_cast<int(KYTY_SYSV_ABI*)(int)>(Import("Qhv5ARAoOEc"));
	const auto install = reinterpret_cast<int(KYTY_SYSV_ABI*)(int, void*)>(Import("WkwEd3N7w0Y"));
	ASSERT_EQ(Semaphore::KernelCreateSema(&g_stopped, "stopped", 1, 0, 1000, nullptr), OK);
	ASSERT_EQ(Semaphore::KernelCreateSema(&g_resume, "resume", 1, 0, 1000, nullptr), OK);
	ASSERT_EQ(remove(SIGUSR1_GUEST), OK);
	ASSERT_EQ(install(SIGUSR1_GUEST, reinterpret_cast<void*>(Suspend)), OK);

	PthreadMutex mutex = nullptr;
	PthreadCond  cond  = nullptr;
	ASSERT_EQ(PthreadMutexInit(&mutex, nullptr, "m"), OK);
	ASSERT_EQ(PthreadCondInit(&cond, nullptr, "c"), OK);
	const auto lock   = MakeCall(Import("9UK1vLZQft4"), &mutex);
	const auto unlock = MakeCall(Import("tn3VlD0hG60"), &mutex);
	std::vector<Target*> targets;
	for (int i = 0; i < 2; i++) {
		targets.push_back(StartTarget({}));
		targets.push_back(StartTarget({lock, unlock}));
		targets.push_back(
		    StartTarget({lock, MakeCall(Import("BmMjYxmew1w"), &cond, &mutex, 500), unlock}));
		targets.push_back(StartTarget({MakeCall(Import("1jfXLRVzisc"), 50)}));
		targets.push_back(StartTarget(
		    {MakeCall(Address(UseHeap)), MakeCall(Import("aI+OeCz8xrQ"))}));
	}
	for (auto* target: targets) {
		ASSERT_TRUE(WaitFor([&] { return target->progress > 0; }));
	}
	std::vector<double> stops;
	for (int round = 0; round < 100; round++) {
		const auto start = std::chrono::steady_clock::now();
		for (auto* target: targets) {
			ASSERT_EQ(Raise(target->thread), OK);
		}
		KernelUseconds left = 30000000;
		for (size_t i = 0; i < targets.size(); i++) {
			ASSERT_EQ(Semaphore::KernelWaitSema(g_stopped, 1, &left), OK) << "round " << round;
		}
		stops.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
		std::vector<uint64_t> before;
		for (auto* target: targets) {
			before.push_back(target->progress);
		}
		std::vector<int> allocated(1000, round); // the collector allocates while the world stands still
		if (round % 10 == 0) {
			std::this_thread::sleep_for(2ms);
		}
		for (size_t i = 0; i < targets.size(); i++) {
			EXPECT_EQ(targets[i]->progress, before[i]) << "round " << round << ", thread " << i;
		}
		ASSERT_EQ(Semaphore::KernelSignalSema(g_resume, static_cast<int>(targets.size())), OK);
		for (size_t i = 0; i < targets.size(); i++) {
			ASSERT_TRUE(WaitFor([&] { return targets[i]->progress > before[i]; })) << i;
		}
	}
	std::ranges::sort(stops);
	std::printf("  time to stop all: median %.2f ms, longest %.2f ms\n", stops[stops.size() / 2], stops.back());
	for (auto* target: targets) {
		EndTarget(target, [] {});
	}
}

std::atomic<int> g_cleared {0};

void KYTY_SYSV_ABI ClearVectors(int /*signum*/, void* /*context*/) {
	asm volatile("vzeroall" ::: "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
	             "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
	g_cleared++;
}

// Guest code interrupted by a signal finds its vector registers unchanged.
TEST_F(SignalTarget, KeepsVectorRegisters) {
	const auto remove  = reinterpret_cast<int(KYTY_SYSV_ABI*)(int)>(Import("Qhv5ARAoOEc"));
	const auto install = reinterpret_cast<int(KYTY_SYSV_ABI*)(int, void*)>(Import("WkwEd3N7w0Y"));
	ASSERT_EQ(remove(SIGUSR1_GUEST), OK);
	ASSERT_EQ(install(SIGUSR1_GUEST, reinterpret_cast<void*>(ClearVectors)), OK);

	// Keeps all bits of ymm9 set; root counts the times they were not.
	Xbyak::CodeGenerator c(0x1000, ModuleMemory() + 0x2000);
	Xbyak::Label         loop;
	Xbyak::Label         good;
	c.vpcmpeqd(c.ymm9, c.ymm9, c.ymm9);
	c.L(loop);
	c.vpmovmskb(c.eax, c.ymm9);
	c.inc(c.qword[c.rdi]);
	c.cmp(c.eax, -1);
	c.je(good);
	c.inc(c.qword[c.rdi + offsetof(Target, root)]);
	c.vpcmpeqd(c.ymm9, c.ymm9, c.ymm9);
	c.L(good);
	c.cmp(c.qword[c.rdi + offsetof(Target, stop)], 0);
	c.je(loop);
	c.vzeroupper();
	c.ret();

	Target target;
	ASSERT_EQ(PthreadCreate(&target.thread, nullptr,
	                        reinterpret_cast<pthread_entry_func_t>(ModuleMemory() + 0x2000), &target,
	                        "Vector"),
	          OK);
	ASSERT_TRUE(WaitFor([&] { return target.progress > 0; }));
	for (int i = 0; i < 200; i++) {
		const uint64_t progress = target.progress;
		ASSERT_EQ(Raise(target.thread), OK);
		ASSERT_TRUE(WaitFor([&] { return g_cleared > i && target.progress > progress; }));
	}
	target.stop = 1;
	EXPECT_EQ(PthreadJoin(target.thread, nullptr), OK);
	EXPECT_EQ(target.root, 0u) << "a signal changed a vector register";
}

} // namespace

int main(int argc, char** argv) {
	Common::InitializeThreads();
	Common::Subsystems subsystems;
	subsystems.Initialize<Config::Lifecycle>();
	Config::ConfigOptions options; // a log file, so that LOGF takes the log's lock
	options.printf_direction   = Config::LogDirection::File;
	options.printf_output_file = TemporaryFile(".log");
	Config::Load(options);
	subsystems.Initialize<Log::Lifecycle>();
	subsystems.Initialize<Memory::Lifecycle>();
	Common::Singleton<Loader::RuntimeLinker>::Instance();
	Initialize();
	PthreadInitSelfForMainThread();
	testing::InitGoogleTest(&argc, argv);
	const int result = RUN_ALL_TESTS();
	std::fflush(nullptr);
	DeleteFileW(TemporaryFile(".prx").c_str());
	std::quick_exit(result); // threads of a failed test may still run
}
