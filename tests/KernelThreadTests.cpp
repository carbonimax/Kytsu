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

void* KYTY_SYSV_ABI ReturnNull(void*) {
	return nullptr;
}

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

template <class T>
uintptr_t HandleValue(T handle) {
	return reinterpret_cast<uintptr_t>(handle);
}

TEST(KernelThread, DestroyedMutexesStayDestroyed) {
	using namespace Libs::LibKernel;
	for (const uintptr_t initializer: {0, 1}) {
		auto mutex = reinterpret_cast<PthreadMutex>(initializer);
		EXPECT_EQ(PthreadMutexDestroy(&mutex), OK);
		EXPECT_EQ(HandleValue(mutex), initializer);
		EXPECT_EQ(PthreadMutexLock(&mutex), OK);
		EXPECT_EQ(PthreadMutexDestroy(&mutex), KERNEL_ERROR_EBUSY);
		EXPECT_EQ(PthreadMutexUnlock(&mutex), OK);
		EXPECT_EQ(PthreadMutexDestroy(&mutex), OK);
		EXPECT_EQ(HandleValue(mutex), 2u);
		EXPECT_EQ(PthreadMutexLock(&mutex), KERNEL_ERROR_EINVAL);
		EXPECT_EQ(PthreadMutexTrylock(&mutex), KERNEL_ERROR_EINVAL);
		EXPECT_EQ(PthreadMutexUnlock(&mutex), KERNEL_ERROR_EINVAL);
		EXPECT_EQ(PthreadMutexDestroy(&mutex), KERNEL_ERROR_EINVAL);
		EXPECT_EQ(PthreadMutexInit(&mutex, nullptr, nullptr), OK);
		EXPECT_EQ(PthreadMutexTrylock(&mutex), OK);
		EXPECT_EQ(PthreadMutexUnlock(&mutex), OK);
		EXPECT_EQ(PthreadMutexDestroy(&mutex), OK);
	}
}

TEST(KernelThread, DestroyedConditionVariablesStayDestroyed) {
	using namespace Libs::LibKernel;
	PthreadMutex mutex = nullptr;
	PthreadCond  cond  = nullptr;
	ASSERT_EQ(PthreadMutexLock(&mutex), OK);
	EXPECT_EQ(PthreadCondDestroy(&cond), OK);
	EXPECT_EQ(HandleValue(cond), 0u);
	EXPECT_EQ(PthreadCondSignal(&cond), OK);
	EXPECT_EQ(PthreadCondDestroy(&cond), OK);
	EXPECT_EQ(HandleValue(cond), 1u);
	EXPECT_EQ(PthreadCondSignal(&cond), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(PthreadCondBroadcast(&cond), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(PthreadCondTimedwait(&cond, &mutex, 1), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(PthreadCondDestroy(&cond), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(Libs::Posix::pthread_cond_destroy(&cond), Libs::Posix::POSIX_EINVAL);
	EXPECT_EQ(PthreadCondInit(&cond, nullptr, nullptr), OK);
	EXPECT_EQ(PthreadCondTimedwait(&cond, &mutex, 1), KERNEL_ERROR_ETIMEDOUT);
	EXPECT_EQ(PthreadMutexUnlock(&mutex), OK);
	EXPECT_EQ(PthreadMutexDestroy(&mutex), OK);
	EXPECT_EQ(PthreadCondTimedwait(&cond, &mutex, 1), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(PthreadCondDestroy(&cond), OK);
}

TEST(KernelThread, DestroyedRwlocksStayDestroyed) {
	using namespace Libs::LibKernel;
	for (const auto lock: {PthreadRwlockTrywrlock, PthreadRwlockRdlock}) {
		PthreadRwlock rwlock = nullptr;
		EXPECT_EQ(lock(&rwlock), OK);
		EXPECT_EQ(PthreadRwlockDestroy(&rwlock), OK);
		EXPECT_EQ(HandleValue(rwlock), 1u);
		EXPECT_EQ(PthreadRwlockRdlock(&rwlock), KERNEL_ERROR_EINVAL);
		EXPECT_EQ(PthreadRwlockWrlock(&rwlock), KERNEL_ERROR_EINVAL);
		EXPECT_EQ(PthreadRwlockTryrdlock(&rwlock), KERNEL_ERROR_EINVAL);
		EXPECT_EQ(PthreadRwlockTrywrlock(&rwlock), KERNEL_ERROR_EINVAL);
		EXPECT_EQ(PthreadRwlockUnlock(&rwlock), KERNEL_ERROR_EINVAL);
		EXPECT_EQ(Libs::Posix::pthread_rwlock_tryrdlock(&rwlock), Libs::Posix::POSIX_EINVAL);
		EXPECT_EQ(Libs::Posix::pthread_rwlock_trywrlock(&rwlock), Libs::Posix::POSIX_EINVAL);
		EXPECT_EQ(PthreadRwlockDestroy(&rwlock), KERNEL_ERROR_EINVAL);
		EXPECT_EQ(PthreadRwlockInit(&rwlock, nullptr, nullptr), OK);
		EXPECT_EQ(PthreadRwlockTrywrlock(&rwlock), OK);
		EXPECT_EQ(PthreadRwlockUnlock(&rwlock), OK);
		EXPECT_EQ(PthreadRwlockDestroy(&rwlock), OK);
	}
}

struct HeldRwlock {
	static constexpr int ROUNDS = 20000;

	void Meet() {
		const int both = (arrived.fetch_add(1) / 2 + 1) * 2;
		while (arrived.load() < both) {
			std::this_thread::yield();
		}
	}

	LibKernel::PthreadRwlock rwlock = nullptr;
	std::atomic<int>         arrived {0};
};

void* KYTY_SYSV_ABI UnlockWhileDestroyed(void* arg) {
	using namespace Libs::LibKernel;
	auto* test = static_cast<HeldRwlock*>(arg);
	for (int round = 0; round < HeldRwlock::ROUNDS; round++) {
		EXPECT_EQ(PthreadRwlockInit(&test->rwlock, nullptr, nullptr), OK);
		EXPECT_EQ(PthreadRwlockRdlock(&test->rwlock), OK);
		test->Meet();
		const int ret = PthreadRwlockUnlock(&test->rwlock);
		EXPECT_TRUE(ret == OK || ret == KERNEL_ERROR_EINVAL) << ret;
		test->Meet();
	}
	return nullptr;
}

TEST(KernelThread, AHeldRwlockCanBeDestroyedDuringItsUnlock) {
	using namespace Libs::LibKernel;
	HeldRwlock test;
	Pthread    thread = nullptr;
	ASSERT_EQ(PthreadCreate(&thread, nullptr, UnlockWhileDestroyed, &test, "holder"), OK);
	for (int round = 0; round < HeldRwlock::ROUNDS; round++) {
		test.Meet();
		EXPECT_EQ(PthreadRwlockDestroy(&test.rwlock), OK);
		test.Meet();
	}
	EXPECT_EQ(PthreadJoin(thread, nullptr), OK);
}

TEST(KernelThread, EmptyLockAttributesAreRejectedOrUseTheDefaults) {
	using namespace Libs::LibKernel;
	PthreadMutexattr  mutex_attr  = nullptr;
	PthreadCondattr   cond_attr   = nullptr;
	PthreadRwlockattr rwlock_attr = nullptr;
	EXPECT_EQ(PthreadMutexattrSettype(&mutex_attr, 1), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(PthreadMutexattrSetprotocol(&mutex_attr, 0), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(PthreadMutexattrDestroy(&mutex_attr), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(PthreadCondattrDestroy(&cond_attr), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(PthreadRwlockattrSettype(&rwlock_attr, 1), KERNEL_ERROR_EINVAL);
	int type = 0;
	EXPECT_EQ(PthreadRwlockattrGettype(&rwlock_attr, &type), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(PthreadRwlockattrDestroy(&rwlock_attr), KERNEL_ERROR_EINVAL);

	PthreadMutex mutex = nullptr;
	PthreadCond  cond  = nullptr;
	EXPECT_EQ(PthreadMutexInit(&mutex, &mutex_attr, nullptr), OK);
	EXPECT_EQ(PthreadCondInit(&cond, &cond_attr, nullptr), OK);
	EXPECT_EQ(PthreadMutexLock(&mutex), OK);
	EXPECT_EQ(PthreadMutexLock(&mutex), KERNEL_ERROR_EDEADLK);
	EXPECT_EQ(PthreadMutexUnlock(&mutex), OK);
	EXPECT_EQ(PthreadMutexDestroy(&mutex), OK);
	EXPECT_EQ(PthreadCondDestroy(&cond), OK);

	ASSERT_EQ(PthreadMutexattrInit(&mutex_attr), OK);
	EXPECT_EQ(PthreadMutexattrSetprotocol(&mutex_attr, 2), OK);
	EXPECT_EQ(PthreadMutexattrSetprotocol(&mutex_attr, 3), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(PthreadMutexattrDestroy(&mutex_attr), OK);
}

TEST(KernelThread, MutexattrProtocolRoundTrips) {
	using namespace Libs::LibKernel;
	PthreadMutexattr attr     = nullptr;
	int              protocol = -1;
	ASSERT_EQ(PthreadMutexattrInit(&attr), OK);
	EXPECT_EQ(PthreadMutexattrGetprotocol(&attr, &protocol), OK);
	EXPECT_EQ(protocol, 0);
	for (int value: {1, 2, 0}) {
		EXPECT_EQ(PthreadMutexattrSetprotocol(&attr, value), OK);
		EXPECT_EQ(PthreadMutexattrGetprotocol(&attr, &protocol), OK);
		EXPECT_EQ(protocol, value);
		EXPECT_EQ(Libs::Posix::pthread_mutexattr_setprotocol(&attr, value), 0);
		protocol = -1;
		EXPECT_EQ(Libs::Posix::pthread_mutexattr_getprotocol(&attr, &protocol), 0);
		EXPECT_EQ(protocol, value);
	}
	EXPECT_EQ(PthreadMutexattrGetprotocol(&attr, nullptr), KERNEL_ERROR_EINVAL);
	EXPECT_EQ(PthreadMutexattrDestroy(&attr), OK);
	EXPECT_EQ(PthreadMutexattrGetprotocol(nullptr, &protocol), KERNEL_ERROR_EINVAL);
}

struct SelfQuery {
	LibKernel::PthreadKey  key    = 0;
	LibKernel::PthreadAttr attr   = nullptr;
	int                    result = -1;
};

void KYTY_SYSV_ABI QuerySelfInDestructor(void* arg) {
	auto* query   = static_cast<SelfQuery*>(arg);
	query->result = LibKernel::PthreadAttrGet(LibKernel::PthreadSelf(), &query->attr);
}

void* KYTY_SYSV_ABI RegisterSelfQuery(void* arg) {
	LibKernel::PthreadSetspecific(static_cast<SelfQuery*>(arg)->key, arg);
	return nullptr;
}

int WaitForFinishedThread(LibKernel::Pthread thread, LibKernel::PthreadAttr* attr) {
	const auto deadline = Common::SteadyNs() + 5000000000u;
	int        result   = OK;
	while ((result = LibKernel::PthreadAttrGet(thread, attr)) == OK &&
	       Common::SteadyNs() < deadline) {
		LibKernel::KernelUsleep(1000);
	}
	return result;
}

TEST(KernelThread, FinishedThreadsHaveNoAttributes) {
	using LibKernel::KERNEL_ERROR_EINVAL;
	using LibKernel::KERNEL_ERROR_ESRCH;
	SelfQuery query;
	ASSERT_EQ(LibKernel::PthreadAttrInit(&query.attr), OK);
	ASSERT_EQ(LibKernel::PthreadKeyCreate(&query.key, QuerySelfInDestructor), OK);
	EXPECT_EQ(LibKernel::PthreadAttrGet(LibKernel::PthreadSelf(), &query.attr), OK);

	LibKernel::Pthread thread = nullptr;
	ASSERT_EQ(LibKernel::PthreadCreate(&thread, nullptr, RegisterSelfQuery, &query, "Joinable"), OK);
	LibKernel::PthreadAttr attr = nullptr;
	ASSERT_EQ(LibKernel::PthreadAttrInit(&attr), OK);
	EXPECT_EQ(WaitForFinishedThread(thread, &attr), KERNEL_ERROR_ESRCH);
	EXPECT_EQ(query.result, OK);
	EXPECT_EQ(LibKernel::PthreadJoin(thread, nullptr), OK);
	EXPECT_EQ(LibKernel::PthreadAttrGet(thread, &attr), KERNEL_ERROR_ESRCH);
	EXPECT_EQ(LibKernel::PthreadAttrGet(thread, nullptr), KERNEL_ERROR_EINVAL);

	ASSERT_EQ(LibKernel::PthreadAttrSetdetachstate(&attr, 1), OK);
	ASSERT_EQ(LibKernel::PthreadCreate(&thread, &attr, ReturnNull, nullptr, "Detached"), OK);
	EXPECT_EQ(WaitForFinishedThread(thread, &query.attr), KERNEL_ERROR_ESRCH);

	EXPECT_EQ(LibKernel::PthreadKeyDelete(query.key), OK);
	EXPECT_EQ(LibKernel::PthreadAttrDestroy(&attr), OK);
	EXPECT_EQ(LibKernel::PthreadAttrDestroy(&query.attr), OK);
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
