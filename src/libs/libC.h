#pragma once
#include <optional>
#include <string>

namespace Libs::LibC {
std::optional<std::string> SnapshotGuestEnvironmentVariable(const char* name);
}
#if defined(KYTY_FEX_GUEST)
#include "fex/fexGuest.h"
namespace Libs::LibC {
struct LoaderCxaEntry {
 uint64_t callback=0,object=0,module=0,order=0;
 Loader::FexGuest::DeferredContext context{};
 bool guest=false;
 bool operator==(const LoaderCxaEntry&) const=default;
};
struct LoaderCxaSnapshot {
 uint64_t order=0;
 std::vector<LoaderCxaEntry> entries;
 Loader::FexGuest::DeferredCounts counts;
};
bool LoaderCxaBinding(const Loader::SymbolRecord& symbol);
const char* BeginLoaderCxa(const Loader::FexGuest::LoaderAuthority& authority,LoaderCxaSnapshot& before,uint64_t& registration_limit);
const char* VerifyLoaderCxa(const Loader::FexGuest::LoaderAuthority& authority,const LoaderCxaSnapshot& before,uint64_t module_base,uint64_t module_size,uint64_t registration_count);
}
#endif
