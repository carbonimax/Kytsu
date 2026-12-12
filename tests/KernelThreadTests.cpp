#include "common/timer.h"
#include "kernel/pthread.h"
#include "libs/errno.h"

#include <gtest/gtest.h>

namespace {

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

} // namespace

int main(int argc, char** argv) {
	testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
