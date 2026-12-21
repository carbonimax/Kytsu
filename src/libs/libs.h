#ifndef EMULATOR_INCLUDE_EMULATOR_LIBS_LIBS_H_
#define EMULATOR_INCLUDE_EMULATOR_LIBS_LIBS_H_
namespace Loader { struct Program; }

#include "common/abi.h"
#include "common/logging/log.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "loader/timer.h" // IWYU pragma: keep

#include <fmt/format.h>

#if defined(KYTY_FEX_GUEST)
#include "loader/hleContracts.h"
#define LIB_HLE_VALIDATE(f, name) static_assert(::Loader::HleContractMatches(name, &::Loader::HleSignatureTraits<decltype(&f)>::value), "HLE_CONTRACT_SIGNATURE_MISMATCH: " name)
#define LIB_HLE_ADAPTER(f, name) , reinterpret_cast<uint64_t>(::Loader::HleRegisteredAdapter<name>(f)), ::Loader::HleRegisteredSignature<name>(f)
#define LIB_HLE_OBJECT(f) , 0, nullptr, ::Loader::HleObjectTypeFor(f)
#else
#define LIB_HLE_VALIDATE(f, name)
#define LIB_HLE_ADAPTER(f, name)
#define LIB_HLE_OBJECT(f)
#endif

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define PRINT_NAME_ENABLED g_print_name

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define PRINT_NAME_ENABLE(flag) PRINT_NAME_ENABLED = flag;

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define LIB_DEFINE(name) void name(Loader::SymbolDatabase* s)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define LIB_VERSION(l, lv, m, mv1, mv2) \
	[[maybe_unused]] static thread_local bool PRINT_NAME_ENABLED = false; \
	static constexpr char g_library[] = l; \
	static constexpr char g_module[] = m; \
	[[maybe_unused]] static constexpr int g_library_version = lv; \
	[[maybe_unused]] static constexpr int g_module_version_major = mv1; \
	[[maybe_unused]] static constexpr int g_module_version_minor = mv2;
#define LIB_NAME(l, m) LIB_VERSION(l, 1, m, 1, 1)

#if defined(KYTY_FEX_GUEST)
#define LIB_FUNC_WITH_HLE_NAME(l, n, f, name) \
	do { \
		LIB_HLE_VALIDATE(f, name); \
		s->Add({n, l, g_module, Loader::SymbolType::Func, g_library_version, g_module_version_major, g_module_version_minor}, reinterpret_cast<uint64_t>(f), name LIB_HLE_ADAPTER(f, name)); \
	} while (false)
#define LIB_OBJECT(n, f) s->Add({n, g_library, g_module, Loader::SymbolType::Object, g_library_version, g_module_version_major, g_module_version_minor}, reinterpret_cast<uint64_t>(f), "" #f LIB_HLE_OBJECT(f))
#else
#define LIB_FUNC_WITH_HLE_NAME(l, n, f, name) s->Add({n, l, g_module, Loader::SymbolType::Func}, reinterpret_cast<uint64_t>(f), "" #f)
#define LIB_OBJECT(n, f) s->Add({n, g_library, g_module, Loader::SymbolType::Object}, reinterpret_cast<uint64_t>(f), "" #f)
#endif
#define LIB_HLE_NAME_PREFIX ""
#define LIB_FUNC_IN(l, n, f) LIB_FUNC_WITH_HLE_NAME(l, n, f, LIB_HLE_NAME_PREFIX #f)
#define LIB_FUNC(n, f) LIB_FUNC_IN(g_library, n, f)

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define PRINT_NAME()                                                                               \
	if (PRINT_NAME_ENABLED) {                                                                      \
		Libs::PrintName(g_library, g_module, __func__);                                              \
	}

namespace Loader {
class SymbolDatabase;
} // namespace Loader

namespace Libs {

// Keep the formatting path from inflating fiber functions' stack frames under LTO.
[[gnu::noinline]] inline void PrintName(const char* library, const char* module, const char* function) {
	if (!Log::IsSilent()) {
		const auto elapsed_ms      = static_cast<uint64_t>(Loader::Timer::GetTimeMs());
		const auto print_name_time = fmt::format(
		    "{:02}:{:02}:{:02}.{:03}", elapsed_ms / 3600000, (elapsed_ms / 60000) % 60,
		    (elapsed_ms / 1000) % 60, elapsed_ms % 1000);
		LOGF_COLOR(Log::Color::Cyan, "[%d][%s] %s::%s::%s()\n",
		           Common::Thread::GetThreadIdUnique(), print_name_time.c_str(), library, module,
		           function);
	}
}

namespace Sysmodule { const char* NativeModulePath(uint16_t id) noexcept; bool LoaderModuleInitialized(); bool RetainLoaderModule(); int BeginLoaderModule(); void CompleteLoaderModule(Loader::Program* program); }
void InitAll(Loader::SymbolDatabase* s);

} // namespace Libs
#endif /* EMULATOR_INCLUDE_EMULATOR_LIBS_LIBS_H_ */
