#include "FileTimeTestUtil.h"
#include "common/assert.h"
#include "common/config.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/hostException.h"
#include "common/logging/log.h"
#include "common/platform/sysDbg.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "common/virtualMemory.h"

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <thread>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

namespace VirtualMemory = Common::VirtualMemory;

constexpr uint64_t PAGE = 0x10000;
constexpr uint64_t BASE = 0x0000'0600'0000'0000ull;

TEST(VirtualMemory, AllocFixedRefusesMappedPagesAndFreeReleasesOnlyItsRange) {
	ASSERT_TRUE(VirtualMemory::AllocFixed(BASE, PAGE, VirtualMemory::Mode::ReadWrite));
	ASSERT_TRUE(VirtualMemory::AllocFixed(BASE + PAGE, PAGE, VirtualMemory::Mode::ReadWrite));

	EXPECT_FALSE(VirtualMemory::AllocFixed(BASE, PAGE, VirtualMemory::Mode::ReadWrite));
	EXPECT_FALSE(VirtualMemory::AllocFixed(BASE - PAGE, 2 * PAGE, VirtualMemory::Mode::ReadWrite));

	ASSERT_TRUE(VirtualMemory::Free(BASE, PAGE));
	EXPECT_FALSE(VirtualMemory::AllocFixed(BASE + PAGE, PAGE, VirtualMemory::Mode::ReadWrite));
	ASSERT_TRUE(VirtualMemory::AllocFixed(BASE, PAGE, VirtualMemory::Mode::ReadWrite));

	EXPECT_TRUE(VirtualMemory::Free(BASE, PAGE));
	EXPECT_TRUE(VirtualMemory::Free(BASE + PAGE, PAGE));
}

volatile uint64_t g_fault_rsp = 0;

// Resolves the write fault on BASE by making the page writable.
bool MakeBaseWritable(const Common::HostException::ExceptionInfo& info) {
#if defined(__APPLE__) && defined(__aarch64__)
	g_fault_rsp = info.sp;
#else
	g_fault_rsp = info.rsp;
#endif
	return info.type == Common::HostException::ExceptionType::AccessViolation &&
	       info.access_violation_type == Common::HostException::AccessViolationType::Write &&
	       info.access_violation_vaddr == BASE &&
	       VirtualMemory::Protect(BASE, PAGE, VirtualMemory::Mode::ReadWrite);
}

bool RefuseFault(const Common::HostException::ExceptionInfo& /*info*/) {
	return false;
}

TEST(HostException, TheFirstHandlerStaysInstalledAndResolvesFaults) {
	EXPECT_EXIT(
	    {
		    namespace HostException = Common::HostException;
		    const bool installs     = HostException::InstallHandler(MakeBaseWritable) &&
			                          HostException::InstallHandler(MakeBaseWritable) &&
			                          !HostException::InstallHandler(RefuseFault);
		    const bool mapped = VirtualMemory::AllocFixed(BASE, PAGE, VirtualMemory::Mode::Read);
		    auto*      value  = reinterpret_cast<volatile uint32_t*>(BASE);
		    *value            = 7;
		    // The faulting frame's stack pointer lies just below this local.
		    const auto local  = reinterpret_cast<uint64_t>(&value);
		    const bool rsp_ok = g_fault_rsp <= local && local - g_fault_rsp < 0x10000;
		    std::_Exit(installs && mapped && *value == 7 && rsp_ok ? 0 : 1);
	    },
	    testing::ExitedWithCode(0), "");
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
constexpr uint8_t LOAD_EAX_FROM_RCX[] = {0x8b, 0x01};
constexpr uint8_t RETURN[]            = {0xc3};

bool CompleteLoadWithZero(const Common::HostException::ExceptionInfo& info) {
	if (info.type != Common::HostException::ExceptionType::AccessViolation ||
	    info.access_violation_type != Common::HostException::AccessViolationType::Read ||
	    info.access_violation_vaddr != BASE) {
		return false;
	}
	auto* context = static_cast<CONTEXT*>(info.native_context);
	context->Rip += sizeof(LOAD_EAX_FROM_RCX);
	context->Rax = 0;
	return true;
}

TEST(HostException, LoadFromAGuardPageIsResolvedAndKeepsTheGuard) {
	EXPECT_EXIT(
	    {
		    auto*      data = reinterpret_cast<uint32_t*>(BASE);
		    auto*      code = reinterpret_cast<uint8_t*>(BASE + PAGE);
		    const bool ready =
		        Common::HostException::InstallHandler(CompleteLoadWithZero) &&
		        VirtualMemory::AllocFixed(BASE, PAGE, VirtualMemory::Mode::ReadWrite) &&
		        VirtualMemory::AllocFixed(BASE + PAGE, PAGE, VirtualMemory::Mode::ExecuteReadWrite);
		    *data = 7;
		    std::memcpy(code, LOAD_EAX_FROM_RCX, sizeof(LOAD_EAX_FROM_RCX));
		    std::memcpy(code + sizeof(LOAD_EAX_FROM_RCX), RETURN, sizeof(RETURN));
		    const auto load     = reinterpret_cast<uint32_t (*)(const uint32_t*)>(code);
		    const bool plain    = load(data) == 7;
		    DWORD      previous = 0;
		    const bool guarded = VirtualProtect(data, 1, PAGE_READWRITE | PAGE_GUARD, &previous) != 0;
		    const bool zero    = load(data) == 0 && load(data) == 0;
		    std::_Exit(ready && plain && guarded && zero ? 0 : 1);
	    },
	    testing::ExitedWithCode(0), "");
}

bool DumpThenMakeBaseWritable(const Common::HostException::ExceptionInfo& info) {
	return Common::HostException::WriteMinidump(info) && MakeBaseWritable(info);
}

TEST(HostException, AFaultWritesAMinidump) {
	EXPECT_EXIT(
	    {
		    const auto path = "kyty-fault-" + std::to_string(GetCurrentProcessId()) + ".dmp";
		    const bool ready =
		        Common::HostException::InstallHandler(DumpThenMakeBaseWritable) &&
		        VirtualMemory::AllocFixed(BASE, PAGE, VirtualMemory::Mode::Read);
		    if (ready) {
			    *reinterpret_cast<volatile uint32_t*>(BASE) = 7;
		    }
		    std::error_code error;
		    const auto      size = std::filesystem::file_size(path, error);
		    const bool      full = !error && size > 0;
		    std::filesystem::remove(path, error);
		    std::_Exit(ready && full ? 0 : 1);
	    },
	    testing::ExitedWithCode(0), "");
}
#endif

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX
volatile sig_atomic_t g_dispatched = 0;

// Refuses the fault if the guest signal it raises was delivered before the handler returned.
bool RaiseDispatchDuringFault(const Common::HostException::ExceptionInfo& info) {
	std::raise(Common::HostException::GuestSignalDispatchSignal());
	return g_dispatched == 0 && info.access_violation_vaddr == BASE &&
	       VirtualMemory::Protect(BASE, PAGE, VirtualMemory::Mode::ReadWrite);
}

TEST(HostException, GuestSignalWaitsUntilTheFaultHandlerReturns) {
	EXPECT_EXIT(
	    {
		    std::signal(Common::HostException::GuestSignalDispatchSignal(),
			            [](int) { g_dispatched = 1; });
		    const bool installs = Common::HostException::InstallHandler(RaiseDispatchDuringFault);
		    const bool mapped   = VirtualMemory::AllocFixed(BASE, PAGE, VirtualMemory::Mode::Read);
		    *reinterpret_cast<volatile uint32_t*>(BASE) = 1;
		    std::_Exit(installs && mapped && g_dispatched == 1 ? 0 : 1);
	    },
	    testing::ExitedWithCode(0), "");
}
#endif

TEST(SysDbg, StackUsageReportsTheCallingThreadStackBase) {
	std::thread([] {
		const auto s = SysStackUsage();
		EXPECT_NE(s.reserved_addr, 0u);
		EXPECT_LT(s.reserved_addr, reinterpret_cast<uintptr_t>(&s));
	}).join();
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
constexpr int FATAL_EXIT_STATUS = 321;
#else
// POSIX keeps the low 8 bits of the exit status.
constexpr int FATAL_EXIT_STATUS = 321 & 0xff;
#endif

TEST(Assert, ExitMacrosEvaluateOnceAndExitWithTheFatalStatus) {
	int evaluations = 0;
	EXIT_IF(++evaluations == 0);
	EXIT_NOT_IMPLEMENTED(++evaluations == 0);
	EXPECT_EQ(evaluations, 2);

	EXPECT_EXIT(EXIT_IF(evaluations == 2), testing::ExitedWithCode(FATAL_EXIT_STATUS), "");
	EXPECT_EXIT(EXIT_NOT_IMPLEMENTED(true), testing::ExitedWithCode(FATAL_EXIT_STATUS), "");
	EXPECT_EXIT(EXIT("%d\n", evaluations), testing::ExitedWithCode(FATAL_EXIT_STATUS), "");
}

TEST(File, MissingFileStaysInvalidAndCreatedFileRoundTrips) {
	const auto path = std::filesystem::temp_directory_path() / "kyty_common_file_test.bin";
	std::filesystem::remove(path);

	Common::File missing;
	EXPECT_FALSE(missing.Open(path, Common::File::Mode::Read));
	EXPECT_TRUE(missing.IsInvalid());

	const uint32_t value = 0x12345678u;
	{
		Common::File out;
		ASSERT_TRUE(out.Create(path));
		out.Write(&value, sizeof(value));
		EXPECT_EQ(out.Size(), sizeof(value));
	}

	Common::File in;
	ASSERT_TRUE(in.Open(path, Common::File::Mode::Read));
	uint32_t read_value = 0;
	in.Read(&read_value, sizeof(read_value));
	EXPECT_EQ(read_value, value);
	EXPECT_TRUE(in.Seek(2));
	EXPECT_EQ(in.Tell(), 2u);
	in.Close();
	std::filesystem::remove(path);
}

TEST(File, NativeExistenceQueriesFollowTheEntryType) {
	const auto dir  = std::filesystem::temp_directory_path();
	const auto file = dir / "kyty_common_exists_test.bin";
	{
		Common::File out;
		ASSERT_TRUE(out.Create(file));
		const uint8_t byte = 1;
		out.Write(&byte, sizeof(byte));
	}

	EXPECT_TRUE(Common::File::IsDirectoryExisting(dir));
	EXPECT_TRUE(Common::File::IsDirectoryExisting(dir / ""));
	EXPECT_FALSE(Common::File::IsFileExisting(dir));
	EXPECT_EQ(Common::File::Size(dir), 0u);

	EXPECT_TRUE(Common::File::IsFileExisting(file));
	EXPECT_FALSE(Common::File::IsFileExisting(file / ""));
	EXPECT_FALSE(Common::File::IsDirectoryExisting(file));
	EXPECT_EQ(Common::File::Size(file), 1u);

	std::filesystem::remove(file);
	EXPECT_FALSE(Common::File::IsFileExisting(file));
}

TEST(File, GetTimesReportsExactNanoseconds) {
	const auto path = std::filesystem::temp_directory_path() / "kyty_common_time_test.bin";
	ASSERT_TRUE(Common::File().Create(path));
	// A multiple of 100 ns, the Windows file time unit.
	constexpr int64_t WRITE_NS = 1700000000123456700;
	SetUnixWriteTime(path, WRITE_NS);

	const auto times = Common::File::GetTimes(path);
	ASSERT_TRUE(times.has_value());
	EXPECT_EQ(times->write_ns, WRITE_NS);
	EXPECT_GT(times->access_ns, WRITE_NS);

	Common::File in(path, Common::File::Mode::Read);
	const auto   open_times = in.GetTimes();
	ASSERT_TRUE(open_times.has_value());
	EXPECT_EQ(open_times->write_ns, WRITE_NS);
	in.Close();
	std::filesystem::remove(path);
}

std::string ReadAll(const std::filesystem::path& path) {
	std::ifstream file(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(file), {}};
}

TEST(Log, FileGetsPlainTextAndTheConsoleGetsEachLineOnce) {
	EXPECT_EXIT(
	    {
		    const auto dir =
		        std::filesystem::temp_directory_path() /
		        ("kyty_log_test_" +
				 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		    std::filesystem::create_directories(dir);
		    const auto console_file = dir / "console.txt";
		    std::freopen(console_file.string().c_str(), "wb", stdout);
		    Log::Write({}, "p");
		    const auto log_file = dir / "log.txt";
		    std::ofstream(log_file) << "previous run";
		    Config::Initialize();
		    Config::ConfigOptions options;
		    options.printf_direction   = Config::LogDirection::File;
		    options.printf_output_file = log_file;
		    Config::Load(options);
		    Log::Initialize();
		    Log::Write(Log::Color::Red, "a");
		    Log::WriteToConsoleAndLog("b");
		    Log::Flush();
		    const bool file_ok = ReadAll(log_file) == "ab";

		    options.printf_direction = Config::LogDirection::Console;
		    Config::Load(options);
		    Log::Initialize();
		    Log::Write(Log::Color::Red, "c");
		    Log::WriteToConsoleAndLog("d");
		    const bool console_ok = ReadAll(console_file) == "pb\x1b[31mc\x1b[0md";

		    options.printf_direction = Config::LogDirection::Silent;
		    Config::Load(options);
		    Log::Initialize();
		    const bool      silent_ok = Log::IsSilent();
		    std::error_code ec;
		    std::filesystem::remove_all(dir, ec);
		    std::_Exit(file_ok && console_ok && silent_ok ? 0 : 1);
	    },
	    testing::ExitedWithCode(0), "");
}

void LogFatalReportToFile(const std::filesystem::path& dir) {
	std::filesystem::create_directories(dir);
	std::freopen((dir / "console.txt").string().c_str(), "wb", stdout);
	Config::Initialize();
	Config::ConfigOptions options;
	options.printf_direction   = Config::LogDirection::File;
	options.printf_output_file = dir / "log.txt";
	Config::Load(options);
	Log::Initialize();
}

void WriteContext(const void* context) {
	Log::WriteToConsoleAndLog(*static_cast<const std::string*>(context));
}

void FailToWriteContext(const void*) {
	Log::WriteToConsoleAndLog("context written before its failure\n");
	EXIT("context failed\n");
}

TEST(Assert, FatalReportWritesTheCurrentContextBeforeTheError) {
	const auto dir = std::filesystem::temp_directory_path() / "kyty_fatal_report_context_test";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	EXPECT_EXIT(
	    {
		    LogFatalReportToFile(dir);
		    const std::string              outer_text = "outer context\n";
		    const std::string              inner_text = "inner context\n";
		    const Common::DbgReportContext outer(WriteContext, &outer_text);
		    {
			    const Common::DbgReportContext inner(WriteContext, &inner_text);
		    }
		    EXIT("stop\n");
	    },
	    testing::ExitedWithCode(FATAL_EXIT_STATUS), "");
	const auto log = ReadAll(dir / "log.txt");
	EXPECT_TRUE(log.starts_with("outer context\n--- Build ---\n")) << log;
	EXPECT_NE(log.find("--- Error ---\nstop\n in "), std::string::npos) << log;
	EXPECT_EQ(log.find("inner context"), std::string::npos) << log;
	EXPECT_EQ(ReadAll(dir / "console.txt"), log);
	std::filesystem::remove_all(dir, ec);
}

TEST(Assert, FatalReportKeepsTheErrorWhenItsContextFails) {
	const auto dir = std::filesystem::temp_directory_path() / "kyty_fatal_report_failed_context_test";
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	EXPECT_EXIT(
	    {
		    LogFatalReportToFile(dir);
		    const Common::DbgReportContext context(FailToWriteContext, nullptr);
		    EXIT("stop\n");
	    },
	    testing::ExitedWithCode(FATAL_EXIT_STATUS), "");
	const auto log    = ReadAll(dir / "log.txt");
	const auto stop   = log.find("--- Error ---\nstop\n in ");
	const auto failed = log.find("--- Error ---\ncontext failed\n in ");
	EXPECT_TRUE(log.starts_with("context written before its failure\n--- Build ---\n")) << log;
	EXPECT_NE(stop, std::string::npos) << log;
	EXPECT_NE(failed, std::string::npos) << log;
	EXPECT_LT(stop, failed) << log;
	EXPECT_EQ(ReadAll(dir / "console.txt"), log);
	std::filesystem::remove_all(dir, ec);
}

TEST(StringUtils, JoinArgumentsQuotesEmptyArgumentsAndArgumentsWithSpaces) {
	EXPECT_EQ(Common::JoinArguments({}, {"--user-name"}), "");
	EXPECT_EQ(Common::JoinArguments({"--playgo-hack", "", "a\tb", "--present-mode", "Mailbox"},
	                                {"--user-name"}),
	          "--playgo-hack \"\" \"a\tb\" --present-mode Mailbox");
}

TEST(StringUtils, JoinArgumentsHidesTheValuesAfterHiddenOptionsAndPaths) {
	EXPECT_EQ(Common::JoinArguments({"--user-name", "Player One", "--redzone"}, {"--user-name"}),
	          "--user-name <hidden> --redzone");
	EXPECT_EQ(Common::JoinArguments({"--redzone", "--user-name"}, {"--user-name"}),
	          "--redzone --user-name");
	EXPECT_EQ(Common::JoinArguments({"Player One"}, {"--user-name"}), "\"Player One\"");
	EXPECT_EQ(Common::JoinArguments({"--game", "ABCD12345", "--gpu", "0"}, {"--user-name", "--game"}),
	          "--game <hidden> --gpu 0");
	EXPECT_EQ(Common::JoinArguments({"--printf-output-file", "logs\\run.txt", "--x", "D:/My Games/t"},
	                                {}),
	          "--printf-output-file <hidden> --x <hidden>");
	EXPECT_EQ(Common::JoinArguments({"--mic", "My Headset", "--guest-exec", "a.elf", "Player", "-v"},
	                                {"--mic", "--guest-exec"}, "--guest-exec"),
	          "--mic <hidden> --guest-exec <hidden> <hidden> <hidden>");}

TEST(StringUtils, PathRoundTripsUtf8) {
	constexpr std::string_view Utf8 = "dir/\xc3\xa9-\xe6\x97\xa5.bin";
	EXPECT_EQ(Common::PathToString(Common::PathFromUtf8(Utf8)), Utf8);
	EXPECT_EQ(Common::PathToGenericString(Common::PathFromUtf8(Utf8)), Utf8);
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
TEST(Thread, DisablePowerThrottlingOptsTheProcessOut) {
	ASSERT_TRUE(Common::DisablePowerThrottling());
	PROCESS_POWER_THROTTLING_STATE state {};
	state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
	ASSERT_TRUE(GetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state,
	                                  sizeof(state)));
	EXPECT_NE(state.ControlMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED, 0u);
	EXPECT_EQ(state.StateMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED, 0u);
}
#endif

TEST(Thread, MutexIsRecursiveAndCondVarTimesOutOrWakes) {
	Common::Mutex   mutex;
	Common::CondVar cond_var;
	mutex.Lock();
	mutex.Lock();
	mutex.Unlock();
	EXPECT_FALSE(cond_var.WaitFor(&mutex, 1000));

	static int polls = 0;
	polls            = 0;
	Common::CondVar::SetWaitPollCallback([] { polls++; });
	cond_var.Wait(&mutex);
	Common::CondVar::SetWaitPollCallback(nullptr);
	EXPECT_EQ(polls, 1);

	bool        ready = false;
	std::thread signaller([&] {
		Common::LockGuard lock(mutex);
		ready = true;
		cond_var.Signal();
	});
	while (!ready) {
		cond_var.Wait(&mutex);
	}
	mutex.Unlock();
	signaller.join();
}

TEST(Thread, SleepsAtLeastTheRequestedTimeAndIdsAreUniquePerThread) {
	Common::InitializeThreads();
	EXPECT_TRUE(Common::Thread::IsMainThread());

	const auto start = std::chrono::steady_clock::now();
	Common::Thread::SleepMicro(2000);
	EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::microseconds(2000));

	const int id = Common::Thread::GetThreadIdUnique();
	EXPECT_EQ(Common::Thread::GetThreadIdUnique(), id);
	int  other_id   = id;
	bool other_main = true;
	std::thread([&] {
		other_id   = Common::Thread::GetThreadIdUnique();
		other_main = Common::Thread::IsMainThread();
	}).join();
	EXPECT_NE(other_id, id);
	EXPECT_FALSE(other_main);
}

} // namespace

int main(int argc, char** argv) {
	testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
