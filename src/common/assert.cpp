#include "common/assert.h"

#include "common/logging/log.h"
#include "common/subsystems.h"
#include "kytyGitVersion.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fmt/format.h>
#include <string>
#include <thread>
#include <utility>

namespace Common {

// An emergency hook can wait on a thread that waits on the failing one; exit regardless.
static void ArmExitWatchdog(int status) {
	static std::atomic_flag armed;
	if (armed.test_and_set()) {
		return;
	}
	std::thread([status] {
		std::this_thread::sleep_for(std::chrono::seconds(10));
		std::_Exit(status);
	}).detach();
}

static std::string BuildFatalReport(const char* title, std::string_view text, const char* file,
                                    int line) {
	return fmt::format("--- Build ---\n{}\n{}\n{} in {}:{}\n", KYTY_BUILD_LABEL, title, text, file,
	                   line);
}

static thread_local RetireHandler t_retire_handler = nullptr;

void SetFatalRetiresThread(RetireHandler on_retire) noexcept {
	t_retire_handler = on_retire;
}

// A fatal check on a speculative worker (shader pretranslation) retires that thread instead of
// ending the process: the handler records the report, then the thread parks forever.
static void RetireThreadIfSpeculative(const char* title, std::string_view text, const char* file,
                                      int line) {
	auto* on_retire = t_retire_handler;
	if (on_retire == nullptr) {
		return;
	}
	t_retire_handler = nullptr;
	on_retire(BuildFatalReport(title, text, file, line));
	for (;;) {
		std::this_thread::sleep_for(std::chrono::hours(24));
	}
}

static thread_local DbgReportContextWriter t_context_writer = nullptr;
static thread_local const void*            t_context        = nullptr;
static thread_local const std::string*     t_pending_report = nullptr;

DbgReportContext::DbgReportContext(DbgReportContextWriter writer, const void* context) noexcept
    : m_previous_writer(std::exchange(t_context_writer, writer)),
      m_previous_context(std::exchange(t_context, context)) {}

DbgReportContext::~DbgReportContext() {
	t_context_writer = m_previous_writer;
	t_context        = m_previous_context;
}

[[noreturn]] static void DbgReport(const char* title, std::string_view text, const char* file,
                                   int line) {
	RetireThreadIfSpeculative(title, text, file, line);
	ArmExitWatchdog(321);
	const auto report = BuildFatalReport(title, text, file, line);
	if (t_pending_report != nullptr) {
		// The context writer stopped: the first error is written before its own.
		if (*t_pending_report != report) {
			Log::WriteToConsoleAndLog(*t_pending_report);
		}
	} else if (const auto writer = std::exchange(t_context_writer, nullptr); writer != nullptr) {
		t_pending_report = &report;
		writer(t_context);
		t_pending_report = nullptr;
	}
	Log::WriteToConsoleAndLog(report);
	Subsystems::EmergencyShutdownActive();
	std::fflush(nullptr);
	std::_Exit(321);
}

void DbgExitIfHandler(const char* expr, const char* file, int line) {
	DbgReport("--- Fatal Error ---", fmt::format("Error: condition ({}) is true", expr), file,
	          line);
}

void DbgNotImplementedHandler(const char* expr, const char* file, int line) {
	DbgReport("--- Fatal Error ---", fmt::format("Not implemented ({})", expr), file, line);
}

void DbgExitHandler(const char* file, int line, std::string_view text) {
	DbgReport("--- Error ---", text, file, line);
}

} // namespace Common
