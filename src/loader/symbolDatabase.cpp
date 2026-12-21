#include "loader/symbolDatabase.h"

#include "common/file.h"

#include <fmt/format.h>
#include <magic_enum.hpp>

namespace Loader {

constexpr char LIB_PREFIX[] = "libSce";

static std::string UpdateName(const std::string& str) {
	return str.starts_with(LIB_PREFIX) ? Common::RemoveFirst(str, 6) : str;
}

std::string SymbolDatabase::GenerateName(const SymbolResolve& s) {
	auto library = UpdateName(s.library);
	auto module  = UpdateName(s.module);
	return fmt::format("{}[{}][{}][{}]", s.name, library, module, magic_enum::enum_name(s.type));
}

// The FEX contracts pin the identities registered before a1526bd4 renamed Graphics5* to the ELF names Agc*.
static std::string LegacyName(std::string name) {
	return name == "Agc" ? "Graphics5" : name == "AgcDriver" ? "Graphics5Driver" : name;
}

std::string SymbolDatabase::GenerateVersionedName(const SymbolResolve& s) {
	auto library = LegacyName(UpdateName(s.library));
	auto module  = LegacyName(UpdateName(s.module));
	// Keep the FEX identities for registrations that moved to a different ELF module.
	if (library == "Json2" && module == "Json") {
		module = "Json2";
	}
	if (library == "Graphics5Driver" && module == "Graphics5Driver" && s.name == "X-Nm5KLREeg") {
		library = module = "Graphics5";
	}
	if (library == "UserServicePlatformPrivacyWs1" && module == "UserService" && s.name == "D-CzAxQL0XI") {
		library = "UserService";
	}
	if (library == "Posix" && module == "libkernel" && s.name == "QcteRwbsnV0") {
		library = "libkernel";
	}
	return fmt::format("{}[{}_v{}][{}_v{}.{}][{}]", s.name, library, s.library_version, module,
	                   s.module_version_major, s.module_version_minor, magic_enum::enum_name(s.type));
}

void SymbolDatabase::Add(const SymbolResolve& s, uint64_t vaddr) {
	SymbolRecord r {};
	r.name  = GenerateName(s);
	r.vaddr = vaddr;
	r.versioned_name = GenerateVersionedName(s);
	m_map.insert_or_assign(r.name, m_symbols.size());
	m_symbols.push_back(r);
}

void SymbolDatabase::Add(const SymbolResolve& s, uint64_t vaddr, const std::string& dbg_name) {
	SymbolRecord r {};
	r.name     = GenerateName(s);
	r.vaddr    = vaddr;
	r.dbg_name = dbg_name;
	r.versioned_name = GenerateVersionedName(s);
	m_map.insert_or_assign(r.name, m_symbols.size());
	m_symbols.push_back(r);
}

void SymbolDatabase::Add(const SymbolResolve& s, uint64_t vaddr, const std::string& dbg_name, uint64_t hle_adapter, const HleSignature* signature, const HleType* object_type) {
	Add(s, vaddr, dbg_name);
	auto& record = m_symbols.back();
	record.host = true;
	record.hle_adapter = hle_adapter;
	record.hle_signature = signature;
	record.hle_object_type = object_type;
	record.nid = s.name;
	record.library = s.library;
	record.module = s.module;
	record.library_version = s.library_version;
	record.module_version_major = s.module_version_major;
	record.module_version_minor = s.module_version_minor;
}

void SymbolDatabase::DbgDump(const std::string& folder, const std::string& file_name) {
	auto folder_str = Common::FixDirectorySlash(folder);

	Common::File::CreateDirectories(folder_str);

	Common::File f;
	f.Create(folder_str + file_name);

	for (const auto& sym: m_symbols) {
		f.Printf("%" PRIx64 " %s\n", sym.vaddr, sym.name.c_str());
	}

	f.Close();
}

const SymbolRecord* SymbolDatabase::Find(const SymbolResolve& s) const {
	auto it = m_map.find(GenerateName(s));
	if (it == m_map.end()) {
		return nullptr;
	}
	auto index = it->second;
	if (index >= m_symbols.size()) {
		return nullptr;
	}
	return &m_symbols[index];
}

const SymbolRecord* SymbolDatabase::FindByNid(const std::string& nid, SymbolType type,
                                                uint64_t vaddr) const {
	auto prefix = nid + "[";
	auto suffix = fmt::format("[{}]", magic_enum::enum_name(type));

	for (const auto& symbol: m_symbols) {
		if ((vaddr == 0 || symbol.vaddr == vaddr) && symbol.name.starts_with(prefix) &&
		    symbol.name.ends_with(suffix)) {
			return &symbol;
		}
	}

	return nullptr;
}

} // namespace Loader
