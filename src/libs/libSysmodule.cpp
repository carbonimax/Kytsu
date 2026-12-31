#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/interruptibleWait.h"
#include "common/logging/log.h"
#include "common/stringUtils.h"
#include "kernel/module.h"
#include "libs/libs.h"
#include "loader/symbolDatabase.h"
#include "loader/runtimeLinker.h"
#include <cstdlib>

#include <mutex>
#include <unordered_map>

namespace Libs {

LIB_NAME("Sysmodule", "Sysmodule");

namespace LibKernel {
struct ModuleInfoForUnwind;
int KYTY_SYSV_ABI KernelGetModuleInfoForUnwind(uint64_t addr, int flags, ModuleInfoForUnwind* info);
} // namespace LibKernel

namespace Sysmodule {

constexpr int      SYSMODULE_ERROR_UNLOADED = static_cast<int>(0x805a1001u);
constexpr int      SYSMODULE_ERROR_FATAL    = static_cast<int>(0x805a10ffu);

static constexpr struct NativeModule {
	uint16_t    id;
	const char* path;
} g_native_modules[] = {{0x0115, "/app0/sce_module/libSceNpCppWebApi.prx"}};

#if defined(KYTY_FEX_GUEST)
const char* NativeModulePath(uint16_t id) noexcept {
 for(const auto& module:g_native_modules) if(module.id==id) return module.path;
 return nullptr;
}
#endif

struct Module {
	uint32_t                references = 0;
	LibKernel::KernelModule handle     = -1;
 bool initializing=false;
 Loader::Program* program=nullptr;
};

// Held while the start and stop functions of game modules run.
static Common::PolledMutex<std::mutex>     g_module_mutex;
static std::unordered_map<uint16_t, Module> g_modules;

#if defined(KYTY_FEX_GUEST)
static bool LoaderModuleReady(const Module& m) {
 return !m.initializing && m.references && m.program && m.program->loader_managed && m.program->initialized && !m.program->initializing && m.handle==m.program->unique_id && m.program->load_count==1;
}
bool LoaderModuleInitialized() {
 std::lock_guard lock(g_module_mutex);
 const auto it=g_modules.find(0x115);
 // Pre-dispatch lookup reads service state only; Retain rechecks Program under shared E.
 return it!=g_modules.end() && !it->second.initializing && it->second.references && it->second.program && it->second.handle>=0;
}
bool RetainLoaderModule() {
 std::lock_guard lock(g_module_mutex);
 const auto it=g_modules.find(0x115);
 if(it==g_modules.end() || !LoaderModuleReady(it->second) || it->second.references==UINT32_MAX) return false;
 ++it->second.references;
 return true;
}
int BeginLoaderModule() {
 std::lock_guard lock(g_module_mutex);
 const auto it=g_modules.find(0x115);
 if(it!=g_modules.end()) {
  auto& m=it->second;
  if(!LoaderModuleReady(m) || m.references==UINT32_MAX) return -1;
  ++m.references; return 1;
 }
 g_modules.emplace(0x115,Module{0,-1,true,nullptr}); return 0;
}
void CompleteLoaderModule(Loader::Program* program) {
 std::lock_guard lock(g_module_mutex);
 const auto it=g_modules.find(0x115);
 if(it==g_modules.end() || !it->second.initializing || it->second.references || !program || !program->loader_managed || !program->initializing || program->initialized || program->load_count) std::_Exit(77);
 program->initialized=true; program->initializing=false; program->load_count=1;
 it->second={1,program->unique_id,false,program};
}
#endif
static int LoadModule(uint16_t id) {
	std::scoped_lock lock(g_module_mutex);
	if (const auto module = g_modules.find(id); module != g_modules.end()) {
		if(module->second.initializing || !module->second.references || module->second.references==UINT32_MAX) return SYSMODULE_ERROR_FATAL;
		++module->second.references;
		return 0;
	}

	LibKernel::KernelModule handle = -1;
	for (const auto& module: g_native_modules) {
		if (module.id != id) continue;
		handle = LibKernel::KernelLoadStartModule(module.path, 0, nullptr, 0, nullptr, nullptr);
		if (handle < 0) {
			return handle;
		}
		break;
	}
	g_modules.emplace(id, Module {1, handle});
	return 0;
}

static KYTY_SYSV_ABI int SysmoduleGetModuleInfoForUnwind(uint64_t addr, int flags,
                                                         LibKernel::ModuleInfoForUnwind* info) {
	return LibKernel::KernelGetModuleInfoForUnwind(addr, flags, info);
}

static KYTY_SYSV_ABI int SysmoduleLoadModule(uint16_t id) {
	PRINT_NAME();

	LOGF("\t id = %d\n", static_cast<int>(id));

	return LoadModule(id);
}

static KYTY_SYSV_ABI int SysmoduleUnloadModule(uint16_t id) {
	PRINT_NAME();

	LOGF("\t id = %d\n", static_cast<int>(id));

	std::scoped_lock lock(g_module_mutex);
	const auto       module = g_modules.find(id);
	if (module == g_modules.end()) {
		return SYSMODULE_ERROR_UNLOADED;
	}
	if (module->second.references == 1) {
		if (module->second.handle >= 0 &&
		    LibKernel::KernelStopUnloadModule(module->second.handle, 0, nullptr, 0, nullptr,
		                                     nullptr) < 0) {
			return SYSMODULE_ERROR_FATAL;
		}
		g_modules.erase(id);
	} else {
		--module->second.references;
	}
	return 0;
}

static KYTY_SYSV_ABI int SysmoduleLoadModuleInternalWithArg(uint16_t id, int arg1, int arg2,
                                                            int arg3, int* ret) {
	PRINT_NAME();

	LOGF("\t id = %d\n", static_cast<int>(id));

	EXIT_IF(arg1 != 0);
	EXIT_IF(arg2 != 0);
	EXIT_IF(arg3 != 0);
	EXIT_IF(ret == nullptr);

	*ret = LoadModule(id);
	return *ret;
}

static KYTY_SYSV_ABI int SysmoduleIsLoaded(uint16_t id) {
	PRINT_NAME();

	LOGF("\t id = %d\n", static_cast<int>(id));

	std::scoped_lock lock(g_module_mutex);
	const auto it=g_modules.find(id);
 return it!=g_modules.end() && !it->second.initializing && it->second.references ? 0 : SYSMODULE_ERROR_UNLOADED;
}

} // namespace Sysmodule

LIB_DEFINE(InitSysmodule_1) {
	LIB_FUNC("4fU5yvOkVG4", Sysmodule::SysmoduleGetModuleInfoForUnwind);
	LIB_FUNC("eR2bZFAAU0Q", Sysmodule::SysmoduleUnloadModule);
	LIB_FUNC("hHrGoGoNf+s", Sysmodule::SysmoduleLoadModuleInternalWithArg);
	LIB_FUNC("g8cM39EUZ6o", Sysmodule::SysmoduleLoadModule);
	LIB_FUNC("fMP5NHUOaMk", Sysmodule::SysmoduleIsLoaded);
}

} // namespace Libs
