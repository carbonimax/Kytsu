#ifndef EMULATOR_INCLUDE_EMULATOR_LOADER_SYMBOLDATABASE_H_
#define EMULATOR_INCLUDE_EMULATOR_LOADER_SYMBOLDATABASE_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/stringUtils.h"

#include <unordered_map>
#include <vector>

namespace Loader {

struct HleSignature;
struct HleType;

enum class SymbolType {
	Unknown,
	Func,
	Object,
	TlsModule,
	NoType,
};

struct SymbolRecord {
	std::string name;
	std::string dbg_name;
	uint64_t    vaddr;
	std::string versioned_name; // GenerateVersionedName() of the registration, the FEX import identity
	std::string nid, library, module;
	int library_version = 0, module_version_major = 0, module_version_minor = 0;
	// Host HLE registration (not a guest module export); on Darwin arm64 a guest thunk replaces vaddr in the GOT.
	bool     host        = false;
	const HleSignature* hle_signature = nullptr;
	const HleType* hle_object_type = nullptr;
	uint64_t hle_adapter = 0; // Loader::HleAdapterFn of a host function, 0 when unknown
};

struct SymbolResolve {
	std::string name;
	std::string library;
	std::string module;
	SymbolType  type;
	// Metadata only: binding ignores versions; the FEX contracts identify imports by the versioned name.
	int library_version = 0, module_version_major = 0, module_version_minor = 0;
};

class SymbolDatabase {
public:
	SymbolDatabase()          = default;
	virtual ~SymbolDatabase() = default;

	void Add(const SymbolResolve& s, uint64_t vaddr);
	void Add(const SymbolResolve& s, uint64_t vaddr, const std::string& dbg_name);
	void Add(const SymbolResolve& s, uint64_t vaddr, const std::string& dbg_name, uint64_t hle_adapter, const HleSignature* signature = nullptr, const HleType* object_type = nullptr);

	[[nodiscard]] const SymbolRecord* Find(const SymbolResolve& s) const;
	[[nodiscard]] const SymbolRecord* FindByNid(const std::string& nid, SymbolType type,
	                                              uint64_t vaddr = 0) const;

	const std::vector<SymbolRecord>& Records() const { return m_symbols; }
	bool IsActive(const SymbolRecord& symbol) const { const auto found = m_map.find(symbol.name); return found != m_map.end() && &m_symbols[found->second] == &symbol; }
	void DbgDump(const std::string& folder, const std::string& file_name);

	KYTY_CLASS_NO_COPY(SymbolDatabase);

	static std::string GenerateName(const SymbolResolve& s);
	static std::string GenerateVersionedName(const SymbolResolve& s);

private:
	std::vector<SymbolRecord>               m_symbols;
	std::unordered_map<std::string, size_t> m_map;
};

} // namespace Loader

#endif /* EMULATOR_INCLUDE_EMULATOR_LOADER_SYMBOLDATABASE_H_ */
