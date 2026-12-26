#include "common/logging/log.h"

#include "common/emulatorConfig.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <memory>
#include <spdlog/logger.h>
#include <spdlog/pattern_formatter.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_sinks.h>

namespace Log {

static bool g_initialized = false;
static bool g_console     = false;
// Null when silent. Only Initialize sets it, before other threads start. Never destroyed, since
// threads keep logging while exit runs static destructors.
static spdlog::logger* g_logger = nullptr;

#if defined(KYTY_FEX_GUEST) && defined(__APPLE__)
static std::FILE* g_guest_file = nullptr;
#endif

static void WriteStdout(std::string_view text, fmt::text_style style) {
	if (style == fmt::text_style {}) {
		std::fwrite(text.data(), 1, text.size(), stdout);
	} else {
		fmt::print(stdout, style, "{}", text);
	}
	std::fflush(stdout);
}

void Initialize() {
	g_initialized        = true;
	const auto direction = Config::GetPrintfDirection();
	const auto path      = Config::GetPrintfOutputFile();
	g_console            = direction == Config::LogDirection::Console;
#if defined(KYTY_FEX_GUEST) && defined(__APPLE__)
	g_guest_file = nullptr;
#endif
	delete g_logger;
	g_logger = nullptr;

	spdlog::sink_ptr sink;
	if (g_console) {
		sink = std::make_shared<spdlog::sinks::stdout_sink_mt>();
	} else if (direction == Config::LogDirection::File && !path.empty()) {
		if (path.has_parent_path()) {
			std::filesystem::create_directories(path.parent_path());
		}
		const bool truncate = std::getenv(RelaunchedVariable) == nullptr;
#if defined(KYTY_FEX_GUEST) && defined(__APPLE__)
		spdlog::file_event_handlers events;
		events.after_open = [](const spdlog::filename_t&, std::FILE* file) { g_guest_file = file; };
		sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path.native(), truncate, events);
#else
		sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path.native(), truncate);
#endif
	}
	if (sink != nullptr) {
		sink->set_formatter(std::make_unique<spdlog::pattern_formatter>(
		    "%v", spdlog::pattern_time_type::local, ""));
		g_logger = new spdlog::logger("kyty", std::move(sink));
	}
}

void Flush() {
	if (g_logger != nullptr) {
		g_logger->flush();
	}
}

bool IsSilent() {
	// Before Initialize the text goes to stdout.
	return g_initialized && g_logger == nullptr;
}

void Write(fmt::text_style style, std::string_view text) {
	if (!g_initialized) {
		WriteStdout(text, style);
		return;
	}
	if (g_logger == nullptr) {
		return;
	}
	if (g_console && style != fmt::text_style {}) {
		fmt::memory_buffer styled;
		fmt::format_to(std::back_inserter(styled), style, "{}", text);
		g_logger->log(spdlog::level::info, spdlog::string_view_t(styled.data(), styled.size()));
	} else {
		g_logger->log(spdlog::level::info, spdlog::string_view_t(text.data(), text.size()));
	}
}

void WriteToConsoleAndLog(std::string_view text) {
	if (g_initialized && !g_console) {
		WriteStdout(text, {});
	}
	Write({}, text);
	Flush();
}

#if defined(KYTY_FEX_GUEST)
GuestDelivery WriteGuestOutput(std::string_view bytes) {
#if defined(__APPLE__)
	auto* file = g_guest_file;
	if (file == nullptr) return GuestDelivery::Unavailable;
	// Initialize keeps the sink alive while guest threads run. Serialize with native sink writes.
	::flockfile(file);
	if (std::ferror(file)) { ::funlockfile(file); return GuestDelivery::Unavailable; }
	const auto written = bytes.empty() ? size_t(0) : std::fwrite(bytes.data(), 1, bytes.size(), file);
	const int flushed = std::fflush(file);
	const bool failed = std::ferror(file) != 0;
	::funlockfile(file);
	if (written == bytes.size() && flushed == 0 && !failed) return GuestDelivery::Accepted;
	return written == 0 && flushed == 0 ? GuestDelivery::Unavailable : GuestDelivery::Unknown;
#else
	return GuestDelivery::Unavailable;
#endif
}
#endif

} // namespace Log
