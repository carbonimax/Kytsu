#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "common/timer.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace {

namespace LibKernel = Libs::LibKernel;

TEST(KernelThread, SleepEndsAtItsDeadline) {
	const auto start = Common::SteadyNs();
	EXPECT_EQ(Libs::LibKernel::KernelUsleep(1000000), 0);
	const auto elapsed = Common::SteadyNs() - start;
	EXPECT_GE(elapsed, 1000000000u);
	EXPECT_LT(elapsed, 1004000000u);
}

TEST(KernelThread, PosixSoloschedAttributeRoundTrips) {
	Libs::LibKernel::PthreadAttr attr = nullptr;
	ASSERT_EQ(Libs::LibKernel::PthreadAttrInit(&attr), 0);
	int solosched = 0;
	EXPECT_EQ(Libs::Posix::pthread_attr_setsolosched_np(&attr, 1), 0);
	EXPECT_EQ(Libs::LibKernel::PthreadAttrGetsolosched(&attr, &solosched), 0);
	EXPECT_EQ(solosched, 1);
	EXPECT_EQ(Libs::LibKernel::PthreadAttrDestroy(&attr), 0);
}

TEST(KernelThread, PosixCancelTypeRoundTrips) {
	int old_type = 0;
	ASSERT_EQ(Libs::Posix::pthread_setcanceltype(2, &old_type), 0);
	EXPECT_EQ(old_type, 0);
	ASSERT_EQ(Libs::Posix::pthread_setcanceltype(0, &old_type), 0);
	EXPECT_EQ(old_type, 2);
}

TEST(KernelThread, PosixCancelTypeRejectsUnknownValues) {
	int old_type = 7;
	EXPECT_EQ(Libs::Posix::pthread_setcanceltype(1, &old_type), Libs::Posix::POSIX_EINVAL);
	EXPECT_EQ(old_type, 7);
}

struct Broadcast {
	LibKernel::PthreadMutex mutex   = nullptr;
	LibKernel::PthreadCond  cond    = nullptr;
	int                     waiting = 0;
	std::atomic_int         woken   = 0;
};

void* KYTY_SYSV_ABI WaitForBroadcast(void* arg) {
	auto* broadcast = static_cast<Broadcast*>(arg);
	LibKernel::PthreadMutexLock(&broadcast->mutex);
	broadcast->waiting++;
	LibKernel::PthreadCondWait(&broadcast->cond, &broadcast->mutex);
	LibKernel::PthreadMutexUnlock(&broadcast->mutex);
	broadcast->woken++;
	return nullptr;
}

std::vector<std::unique_ptr<uint8_t[]>> OverwriteFreedMemory() {
	std::vector<std::unique_ptr<uint8_t[]>> blocks;
	for (size_t size = 320; size <= 448; size += 16) {
		for (int i = 0; i < 128; i++) {
			blocks.push_back(std::make_unique<uint8_t[]>(size));
			std::memset(blocks.back().get(), 0xff, size);
		}
	}
	return blocks;
}

TEST(KernelThread, AConditionCanBeDestroyedRightAfterABroadcast) {
	constexpr int THREADS   = 32;
	auto*         broadcast = new Broadcast;
	ASSERT_EQ(LibKernel::PthreadMutexInit(&broadcast->mutex, nullptr, nullptr), 0);
	ASSERT_EQ(LibKernel::PthreadCondInit(&broadcast->cond, nullptr, nullptr), 0);

	std::array<LibKernel::Pthread, THREADS> threads {};
	for (auto& thread: threads) {
		ASSERT_EQ(LibKernel::PthreadCreate(&thread, nullptr, WaitForBroadcast, broadcast, "Waiter"), 0);
	}
	LibKernel::PthreadMutexLock(&broadcast->mutex);
	while (broadcast->waiting != THREADS) {
		LibKernel::PthreadMutexUnlock(&broadcast->mutex);
		std::this_thread::yield();
		LibKernel::PthreadMutexLock(&broadcast->mutex);
	}
	EXPECT_EQ(LibKernel::PthreadCondBroadcast(&broadcast->cond), 0);
	EXPECT_EQ(LibKernel::PthreadCondDestroy(&broadcast->cond), 0);
	const auto blocks = OverwriteFreedMemory();
	LibKernel::PthreadMutexUnlock(&broadcast->mutex);

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (broadcast->woken != THREADS && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::yield();
	}
	ASSERT_EQ(broadcast->woken, THREADS);

	for (auto* thread: threads) {
		EXPECT_EQ(LibKernel::PthreadJoin(thread, nullptr), 0);
	}
	EXPECT_EQ(LibKernel::PthreadMutexDestroy(&broadcast->mutex), 0);
	delete broadcast;
}

} // namespace

int main(int argc, char** argv) {
	Common::InitializeThreads();
	Common::Subsystems subsystems;
	subsystems.Initialize<Config::Lifecycle>();
	subsystems.Initialize<Log::Lifecycle>();
	// Guest threads allocate their TLS in guest memory.
	subsystems.Initialize<LibKernel::Memory::Lifecycle>();
	LibKernel::Initialize();
	LibKernel::PthreadInitSelfForMainThread();
	testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
