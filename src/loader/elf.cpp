#include "loader/elf.h"

#include "common/assert.h"
#include "common/file.h"
#include "common/logging/log.h"

#include <cstring>
#include <memory>
#include <limits>
#include <type_traits>

namespace Loader {

static void SaveEhdr64(Common::File& f, const Elf64_Ehdr* ehdr) {
	EXIT_IF(ehdr == nullptr);

	uint32_t bytes_written = 0;

	f.Write(ehdr, sizeof(Elf64_Ehdr), &bytes_written);

	EXIT_IF(bytes_written == 0);
}

static void SavePhdr64(Common::File& f, uint64_t offset, Elf64_Half num, const Elf64_Phdr* phdr) {
	EXIT_IF(phdr == nullptr);

	uint32_t bytes_written = 0;

	f.Seek(offset);
	f.Write(phdr, sizeof(Elf64_Phdr) * num, &bytes_written);

	EXIT_IF(bytes_written == 0);
}

static void SaveShdr64(Common::File& f, uint64_t offset, Elf64_Half num, const Elf64_Shdr* shdr) {
	if (num == 0) {
		return;
	}

	EXIT_IF(shdr == nullptr);

	uint32_t bytes_written = 0;

	f.Seek(offset);
	f.Write(shdr, sizeof(Elf64_Shdr) * num, &bytes_written);

	EXIT_IF(bytes_written == 0);
}

static void DbgPrintEhdr64(Elf64_Ehdr* ehdr, Common::File& f) {
	f.Printf("ehdr->e_ident = ");
	for (auto i: ehdr->e_ident) {
		f.Printf("%02x", i);
	}
	f.Printf("\n");

	f.Printf("ehdr->e_type = 0x%04" PRIx16 "\n", ehdr->e_type);
	f.Printf("ehdr->e_machine = 0x%04" PRIx16 "\n", ehdr->e_machine);
	f.Printf("ehdr->e_version = 0x%08" PRIx32 "\n", ehdr->e_version);

	f.Printf("ehdr->e_entry = 0x%016" PRIx64 "\n", ehdr->e_entry);
	f.Printf("ehdr->e_phoff = 0x%016" PRIx64 "\n", ehdr->e_phoff);
	f.Printf("ehdr->e_shoff = 0x%016" PRIx64 "\n", ehdr->e_shoff);
	f.Printf("ehdr->e_flags = 0x%08" PRIx32 "\n", ehdr->e_flags);
	f.Printf("ehdr->e_ehsize = 0x%04" PRIx16 "\n", ehdr->e_ehsize);
	f.Printf("ehdr->e_phentsize = 0x%04" PRIx16 "\n", ehdr->e_phentsize);
	f.Printf("ehdr->e_phnum = %" PRIu16 "\n", ehdr->e_phnum);
	f.Printf("ehdr->e_shentsize = 0x%04" PRIx16 "\n", ehdr->e_shentsize);
	f.Printf("ehdr->e_shnum = %" PRIu16 "\n", ehdr->e_shnum);
	f.Printf("ehdr->e_shstrndx = %" PRIu16 "\n", ehdr->e_shstrndx);
}

static void DbgPrintPhdr64(Elf64_Phdr* phdr, Common::File& f) {
	f.Printf("phdr->p_type = 0x%08" PRIx32 "\n", phdr->p_type);
	f.Printf("phdr->p_flags = 0x%08" PRIx32 "\n", phdr->p_flags);
	f.Printf("phdr->p_offset = 0x%016" PRIx64 "\n", phdr->p_offset);
	f.Printf("phdr->p_vaddr = 0x%016" PRIx64 "\n", phdr->p_vaddr);
	f.Printf("phdr->p_paddr = 0x%016" PRIx64 "\n", phdr->p_paddr);
	f.Printf("phdr->p_filesz = 0x%016" PRIx64 "\n", phdr->p_filesz);
	f.Printf("phdr->p_memsz = 0x%016" PRIx64 "\n", phdr->p_memsz);
	f.Printf("phdr->p_align = 0x%016" PRIx64 "\n", phdr->p_align);
}

static void DbgPrintShdr64(Elf64_Shdr* shdr, Common::File& f) {
	f.Printf("shdr->sh_name = %d\n", shdr->sh_name);
	f.Printf("shdr->sh_type = 0x%08" PRIx32 "\n", shdr->sh_type);
	f.Printf("shdr->sh_flags = 0x%016" PRIx64 "\n", shdr->sh_flags);
	f.Printf("shdr->sh_addr = 0x%016" PRIx64 "\n", shdr->sh_addr);
	f.Printf("shdr->sh_offset = 0x%016" PRIx64 "\n", shdr->sh_offset);
	f.Printf("shdr->sh_size = 0x%016" PRIx64 "\n", shdr->sh_size);
	f.Printf("shdr->sh_link = %" PRId32 "\n", shdr->sh_link);
	f.Printf("shdr->sh_info = 0x%08" PRIx32 "\n", shdr->sh_info);
	f.Printf("shdr->sh_addralign = 0x%016" PRIx64 "\n", shdr->sh_addralign);
	f.Printf("shdr->sh_entsize = 0x%016" PRIx64 "\n", shdr->sh_entsize);
}

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define DBG_NAME(tag)                                                                              \
	case tag: name = #tag; break;

static void DbgPrintDynamic64(const Elf64_Dyn* dyn, Common::File& f) {
	const char* name = "Unknown";
	switch (dyn->d_tag) {
		DBG_NAME(DT_OS_HASH)
		DBG_NAME(DT_HASH)
		DBG_NAME(DT_OS_STRTAB)
		DBG_NAME(DT_OS_STRSZ)
		DBG_NAME(DT_STRTAB)
		DBG_NAME(DT_STRSZ)
		DBG_NAME(DT_OS_SYMTAB)
		DBG_NAME(DT_SYMTAB)
		DBG_NAME(DT_OS_HASHSZ)
		DBG_NAME(DT_OS_SYMTABSZ)
		DBG_NAME(DT_INIT)
		DBG_NAME(DT_FINI)
		DBG_NAME(DT_OS_PLTGOT)
		DBG_NAME(DT_PLTGOT)
		DBG_NAME(DT_OS_JMPREL)
		DBG_NAME(DT_JMPREL)
		DBG_NAME(DT_OS_PLTRELSZ)
		DBG_NAME(DT_PLTRELSZ)
		DBG_NAME(DT_OS_PLTREL)
		DBG_NAME(DT_PLTREL)
		DBG_NAME(DT_OS_RELA)
		DBG_NAME(DT_RELA)
		DBG_NAME(DT_OS_RELASZ)
		DBG_NAME(DT_RELASZ)
		DBG_NAME(DT_OS_RELAENT)
		DBG_NAME(DT_RELAENT)
		DBG_NAME(DT_INIT_ARRAY)
		DBG_NAME(DT_INIT_ARRAYSZ)
		DBG_NAME(DT_FINI_ARRAY)
		DBG_NAME(DT_FINI_ARRAYSZ)
		DBG_NAME(DT_PREINIT_ARRAY)
		DBG_NAME(DT_PREINIT_ARRAYSZ)
		DBG_NAME(DT_OS_SYMENT)
		DBG_NAME(DT_SYMENT)
		DBG_NAME(DT_DEBUG)
		DBG_NAME(DT_TEXTREL)
		DBG_NAME(DT_FLAGS)
		DBG_NAME(DT_NEEDED)
		DBG_NAME(DT_OS_NEEDED_MODULE)
		DBG_NAME(DT_OS_NEEDED_MODULE_1)
		DBG_NAME(DT_OS_IMPORT_LIB)
		DBG_NAME(DT_OS_IMPORT_LIB_1)
		DBG_NAME(DT_OS_IMPORT_LIB_ATTR)
		DBG_NAME(DT_OS_FINGERPRINT)
		DBG_NAME(DT_OS_ORIGINAL_FILENAME)
		DBG_NAME(DT_OS_ORIGINAL_FILENAME_1)
		DBG_NAME(DT_OS_MODULE_INFO)
		DBG_NAME(DT_OS_MODULE_INFO_1)
		DBG_NAME(DT_OS_MODULE_ATTR)
		DBG_NAME(DT_SONAME)
		DBG_NAME(DT_OS_EXPORT_LIB)
		DBG_NAME(DT_OS_EXPORT_LIB_1)
		DBG_NAME(DT_OS_EXPORT_LIB_ATTR)
		DBG_NAME(DT_RELACOUNT)
		DBG_NAME(DT_NULL)
	}
	f.Printf("d_tag = 0x%016" PRIx64 ", d_val = 0x%016" PRIx64 ", name = %s\n", dyn->d_tag,
	         dyn->d_un.d_val, name);
}

Elf64::~Elf64() {
	Clear();
}

bool Elf64::ReadExactAt(uint64_t offset, void* out, uint64_t size) const {
 if (offset>m_file_size || size>m_file_size-offset || size>UINT32_MAX) return false;
 if (!size) return m_f || !m_image.empty();
 if (!m_image.empty()) { std::memcpy(out, m_image.data()+offset, size); return true; }
 if (!m_f) return false;
 uint32_t got=0; int error=0;
 if (!m_f->Seek(offset)) return false;
 m_f->Read(out,static_cast<uint32_t>(size),&got,&error);
 return got==size && error==0;
}

bool Elf64::SegmentFileRange(uint64_t offset, uint64_t size, uint64_t* physical) const {
 const auto bounded=[&](uint64_t at) { return at<=m_file_size && size<=m_file_size-at; };
 if (!m_self) { if (!bounded(offset)) return false; *physical=offset; return true; }
 bool found=false; uint64_t selected=0;
 for (uint16_t i=0;i<m_self->segments_num;++i) {
  const auto& seg=m_self_segments[i];
  if (!(seg.type&0x800u)) continue;
  const auto id=(seg.type>>20u)&0xfffu;
  if (id>=m_ehdr->e_phnum) return false;
  const auto& ph=m_phdr[id];
  if (offset<ph.p_offset || offset-ph.p_offset>ph.p_filesz || size>ph.p_filesz-(offset-ph.p_offset)) continue;
  if (seg.decompressed_size!=ph.p_filesz || seg.compressed_size!=seg.decompressed_size || seg.offset>m_file_size || seg.compressed_size>m_file_size-seg.offset) return false;
  const auto at=seg.offset+(offset-ph.p_offset);
  if (!bounded(at) || (found && selected!=at)) return false;
  found=true; selected=at;
 }
 if (!found && m_self->file_size<=m_file_size && size==m_file_size-m_self->file_size) {
  if(!IsFrozen()) { *physical=m_self->file_size; return true; }
  for (uint16_t i=0;i<m_ehdr->e_phnum;++i) {
   const auto& ph=m_phdr[i];
   if ((ph.p_type==PT_DYNAMIC || ph.p_type==PT_OS_DYNLIBDATA) && offset==ph.p_offset && size==ph.p_filesz) { selected=m_self->file_size; found=true; }
  }
 }
 if (found) *physical=selected;
 return found;
}

const uint8_t* Elf64::FrozenTable(uint64_t address, uint64_t size, bool os_offset) const {
 if (!IsFrozen()) return nullptr;
 if (os_offset) return m_dynamic_data && address<=m_dynamic_data_size && size<=m_dynamic_data_size-address ? m_dynamic_data.get()+address : nullptr;
 const uint8_t* result=nullptr;
 for (uint16_t i=0;i<m_ehdr->e_phnum;++i) {
  const auto& ph=m_phdr[i];
  if ((ph.p_type!=PT_LOAD && ph.p_type!=PT_OS_RELRO) || !ph.p_memsz || address<ph.p_vaddr || address-ph.p_vaddr>ph.p_filesz || size>ph.p_filesz-(address-ph.p_vaddr)) continue;
  uint64_t physical=0;
  if (ph.p_offset>UINT64_MAX-(address-ph.p_vaddr) || !SegmentFileRange(ph.p_offset+(address-ph.p_vaddr),size,&physical)) return nullptr;
  const auto* candidate=m_image.data()+physical;
  if (result && result!=candidate) return nullptr;
  result=candidate;
 }
 return result;
}

void Elf64::LoadSegment(uint64_t vaddr, uint64_t file_offset, uint64_t size) {
 uint64_t physical=0;
 if(!SegmentFileRange(file_offset,size,&physical) || !ReadExactAt(physical,reinterpret_cast<void*>(static_cast<uintptr_t>(vaddr)),size)) EXIT("ELF segment read diverged\n");
}

const Elf64_Dyn* Elf64::GetDynValue(Elf64_Sxword tag) const {
	for (uint64_t i=0;i<m_dynamic_count && m_dynamic[i].d_tag!=DT_NULL;++i) {
  const auto* dyn=m_dynamic.get()+i;
		if (dyn->d_tag == tag) {
			return dyn;
		}
	}
	return nullptr;
}

std::vector<const Elf64_Dyn*> Elf64::GetDynList(Elf64_Sxword tag) const {
	std::vector<const Elf64_Dyn*> ret;
	for (uint64_t i=0;i<m_dynamic_count && m_dynamic[i].d_tag!=DT_NULL;++i) {
  const auto* dyn=m_dynamic.get()+i;
		if (dyn->d_tag == tag) {
			ret.push_back(dyn);
		}
	}
	return ret;
}

bool Elf64::IsShared() const {
	return (m_ehdr->e_type == ET_DYNAMIC);
}

bool Elf64::IsNextGen() const {
	return (m_ehdr->e_ident[EI_ABIVERSION] == 2);
}

const char* Elf64::GetSectionName(int index) const {
	if (m_ehdr == nullptr || m_shdr == nullptr || m_str_table == nullptr || index < 0 ||
	    index >= m_ehdr->e_shnum) {
		return nullptr;
	}

	const auto name_offset = m_shdr[index].sh_name;
	if (name_offset >= m_str_table_size) {
		return nullptr;
	}

	const auto remaining = m_str_table_size - name_offset;
	if (std::memchr(m_str_table.get() + name_offset, '\0', remaining) == nullptr) {
		return nullptr;
	}

	return m_str_table.get() + name_offset;
}

void Elf64::Clear() {
	if (m_f != nullptr) {
		m_f->Close();
	}

	m_f.reset();
 m_image.clear(); m_file_size=0; m_dynamic_count=0; m_dynamic_data_size=0;
	m_self.reset();
	m_ehdr.reset();
	m_self_segments.reset();
	m_phdr.reset();
	m_shdr.reset();
	m_str_table.reset();
	m_str_table_size = 0;
	m_dynamic.reset();
	m_dynamic_data.reset();
}

void Elf64::DbgDump(const std::string& folder) {
	auto folder_str = Common::FixDirectorySlash(folder);

	Common::File::CreateDirectories(folder_str);

	for (uint16_t i = 0; i < m_ehdr->e_phnum; i++) {
		if (m_phdr[i].p_filesz == 0u) {
			continue;
		}

		char str[512];
		int  s = snprintf(str, 512, "phdr_%03d", i);
		EXIT_NOT_IMPLEMENTED(s >= 512);

		Common::File fout;
		fout.Create(folder_str + str);

		auto buf = std::make_unique<char[]>(static_cast<uint32_t>(m_phdr[i].p_filesz));

		// m_f->Seek(m_phdr[i].p_offset);
		// m_f->Read(buf, static_cast<uint32_t>(m_phdr[i].p_filesz));

		LoadSegment(reinterpret_cast<uint64_t>(buf.get()), m_phdr[i].p_offset, m_phdr[i].p_filesz);

		fout.Write(buf.get(), static_cast<uint32_t>(m_phdr[i].p_filesz));

		fout.Close();
	}

	for (uint16_t i = 0; i < m_ehdr->e_shnum; i++) {
		if (m_shdr[i].sh_size == 0u || m_shdr[i].sh_type == SHT_NOBITS) {
			continue;
		}

		char str[512];
		int  s = snprintf(str, 512, "shdr_%03d", i);
		EXIT_NOT_IMPLEMENTED(s >= 512);

		Common::File fout;
		fout.Create(folder_str + str);

		if(m_shdr[i].sh_size>UINT32_MAX) EXIT("ELF section size unsupported\n");
  auto buf = std::make_unique<char[]>(static_cast<uint32_t>(m_shdr[i].sh_size));

		if(!ReadExactAt(m_shdr[i].sh_offset,buf.get(),m_shdr[i].sh_size)) EXIT("ELF section read diverged\n");
		fout.Write(buf.get(), static_cast<uint32_t>(m_shdr[i].sh_size));

		fout.Close();
	}

	Common::File fout;

	fout.Create(folder_str + "ehdr.txt");
	DbgPrintEhdr64(m_ehdr.get(), fout);
	fout.Close();

	fout.Create(folder_str + "phdr.txt");
	for (uint16_t i = 0; i < m_ehdr->e_phnum; i++) {
		fout.Printf("--- phdr [%d] ---\n", i);
		DbgPrintPhdr64(m_phdr.get() + i, fout);
	}
	fout.Close();

	fout.Create(folder_str + "shdr.txt");
	for (uint16_t i = 0; i < m_ehdr->e_shnum; i++) {
		const char* section_name = GetSectionName(i);
		fout.Printf("--- shdr [%d] %s ---\n", i, section_name != nullptr ? section_name : "");
		DbgPrintShdr64(m_shdr.get() + i, fout);
	}
	fout.Close();

	fout.Create(folder_str + "dynamic.txt");
	for (uint64_t i=0;i<m_dynamic_count && m_dynamic[i].d_tag!=DT_NULL;++i) {
  const auto* dyn=m_dynamic.get()+i;
		DbgPrintDynamic64(dyn, fout);
	}
	fout.Close();
}

uint64_t Elf64::GetEntry() {
	return m_ehdr->e_entry;
}

bool Elf64::IsSelf() const {
	if (m_image.empty() && (m_f == nullptr || m_f->IsInvalid())) {
		return false;
	}

	if (m_self == nullptr) {
		return false;
	}

	const bool known_magic = (m_self->ident[0] == 0x4f && m_self->ident[1] == 0x15 &&
	                          m_self->ident[2] == 0x3d && m_self->ident[3] == 0x1d) ||
	                         (m_self->ident[0] == 0x54 && m_self->ident[1] == 0x14 &&
	                          m_self->ident[2] == 0xf5 && m_self->ident[3] == 0xee);
	if (!known_magic) {
		return false;
	}

	const bool known_ident_tail =
	    (m_self->ident[4] == 0x00 && m_self->ident[5] == 0x01 && m_self->ident[6] == 0x01 &&
	     m_self->ident[7] == 0x12 && m_self->ident[8] == 0x01 && m_self->ident[9] == 0x01 &&
	     m_self->ident[10] == 0x00 && m_self->ident[11] == 0x00 && m_self->unknown == 0x22) ||
	    (m_self->ident[4] == 0x10 && m_self->ident[5] == 0x01 && m_self->ident[6] == 0x01 &&
	     m_self->ident[7] == 0x12 && m_self->ident[8] == 0x01 && m_self->ident[9] == 0x01 &&
	     m_self->ident[10] == 0x00 && m_self->ident[11] == 0x10 && m_self->unknown == 0x32);

	if (!known_ident_tail) {
		LOGF("Unknown SELF file\n");
		return false;
	}

	return true;
}

bool Elf64::IsValid() const {
	if (m_image.empty() && (m_f == nullptr || m_f->IsInvalid())) {
		return false;
	}

	if (m_ehdr == nullptr) {
		return false;
	}

	if (m_ehdr->e_ident[EI_MAG0] != '\x7f' || m_ehdr->e_ident[EI_MAG1] != 'E' ||
	    m_ehdr->e_ident[EI_MAG2] != 'L' || m_ehdr->e_ident[EI_MAG3] != 'F') {
		LOGF("Not an ELF file\n");
		return false;
	}

	if (m_ehdr->e_ident[EI_CLASS] != ELFCLASS64) {
		LOGF("ehdr->e_ident[EI_CLASS] (0x%x) != ELFCLASS64\n", m_ehdr->e_ident[EI_CLASS]);
		return false;
	}

	if (m_ehdr->e_ident[EI_DATA] != ELFDATA2LSB) {
		LOGF("ehdr->e_ident[EI_DATA] (0x%x) != ELFDATA2LSB\n", m_ehdr->e_ident[EI_DATA]);
		return false;
	}

	if (m_ehdr->e_ident[EI_VERSION] != EV_CURRENT) {
		LOGF("ehdr->e_ident[EI_VERSION] != EV_CURRENT\n");
		return false;
	}

	if (m_ehdr->e_ident[EI_OSABI] != ELFOSABI_FREEBSD) {
		LOGF("ehdr->e_ident[EI_OSABI] (0x%x) != ELFOSABI_FREEBSD\n", m_ehdr->e_ident[EI_OSABI]);
		return false;
	}

	if (m_ehdr->e_ident[EI_ABIVERSION] != 0 && m_ehdr->e_ident[EI_ABIVERSION] != 2) {
		LOGF("ehdr->e_ident[EI_ABIVERSION] (0x%x) != (0 or 2)\n", m_ehdr->e_ident[EI_ABIVERSION]);
		return false;
	}

	if (m_ehdr->e_type != ET_DYNEXEC && m_ehdr->e_type != ET_DYNAMIC) {
		LOGF("ehdr->e_type (%04x) != ET_DYNEXEC && m_ehdr->e_type != ET_DYNAMIC\n", m_ehdr->e_type);
		return false;
	}

	if (m_ehdr->e_machine != EM_X86_64) {
		LOGF("ehdr->e_machine (%04x) != EM_X86_64\n", m_ehdr->e_machine);
		return false;
	}

	if (m_ehdr->e_version != EV_CURRENT) {
		LOGF("ehdr->e_version != EV_CURRENT\n");
		return false;
	}

	if (m_ehdr->e_phentsize != sizeof(Elf64_Phdr)) {
		LOGF("ehdr->e_phentsize != sizeof(Elf64_Phdr)\n");
		return false;
	}

	if (m_ehdr->e_shentsize > 0 && m_ehdr->e_shentsize != sizeof(Elf64_Shdr)) {
		LOGF("ehdr->e_shentsize (%d) != sizeof(Elf64_Shdr)\n", m_ehdr->e_shentsize);
		return false;
	}

	return true;
}

bool Elf64::ParseImage(const char** error) {
 const auto fail=[&](const char* why) { *error=why; return false; };
 m_self=std::make_unique<SelfHeader>();
 if (!ReadExactAt(0,m_self.get(),sizeof(SelfHeader))) return fail("ELF_HEADER_RANGE");
 uint64_t ehdr_pos=0;
 if (!IsSelf()) m_self.reset();
 else {
  const uint64_t bytes=uint64_t(m_self->segments_num)*sizeof(SelfSegment);
  if (sizeof(SelfHeader)>m_file_size || bytes>m_file_size-sizeof(SelfHeader)) return fail("SELF_SEGMENTS_RANGE");
  m_self_segments=std::make_unique<SelfSegment[]>(m_self->segments_num);
  if (!ReadExactAt(sizeof(SelfHeader),m_self_segments.get(),bytes)) return fail("SELF_SEGMENTS_READ");
  ehdr_pos=sizeof(SelfHeader)+bytes;
 }
 m_ehdr=std::make_unique<Elf64_Ehdr>();
 if (!ReadExactAt(ehdr_pos,m_ehdr.get(),sizeof(Elf64_Ehdr)) || !IsValid()) return fail("ELF_HEADER_INVALID");
 const auto& h=*m_ehdr;
 if (h.e_phoff>m_file_size-ehdr_pos || uint64_t(h.e_phnum)*sizeof(Elf64_Phdr)>m_file_size-ehdr_pos-h.e_phoff) return fail("ELF_PH_RANGE");
 m_phdr=std::make_unique<Elf64_Phdr[]>(h.e_phnum);
 if (!ReadExactAt(ehdr_pos+h.e_phoff,m_phdr.get(),uint64_t(h.e_phnum)*sizeof(Elf64_Phdr))) return fail("ELF_PH_READ");
 if (!m_self && h.e_shnum) {
  if (h.e_shentsize!=sizeof(Elf64_Shdr) || h.e_shoff>m_file_size || uint64_t(h.e_shnum)*sizeof(Elf64_Shdr)>m_file_size-h.e_shoff) return fail("ELF_SH_RANGE");
  m_shdr=std::make_unique<Elf64_Shdr[]>(h.e_shnum);
  if (!ReadExactAt(h.e_shoff,m_shdr.get(),uint64_t(h.e_shnum)*sizeof(Elf64_Shdr))) return fail("ELF_SH_READ");
  for (uint16_t i=0;i<h.e_shnum;++i) if (m_shdr[i].sh_type!=SHT_NOBITS && (m_shdr[i].sh_offset>m_file_size || m_shdr[i].sh_size>m_file_size-m_shdr[i].sh_offset)) return fail("ELF_SECTION_RANGE");
  if (h.e_shstrndx<h.e_shnum) {
   const auto& sh=m_shdr[h.e_shstrndx];
   if (sh.sh_size>UINT32_MAX) return fail("ELF_SHSTR_SIZE");
   m_str_table_size=static_cast<uint32_t>(sh.sh_size); m_str_table=std::make_unique<char[]>(m_str_table_size);
   if (!ReadExactAt(sh.sh_offset,m_str_table.get(),sh.sh_size)) return fail("ELF_SHSTR_READ");
  }
 }
 bool dynamic_seen=false,data_seen=false;
 for (uint16_t i=0;i<h.e_phnum;++i) {
  const auto& ph=m_phdr[i];
  if (ph.p_type!=PT_DYNAMIC && ph.p_type!=PT_OS_DYNLIBDATA) continue;
  uint64_t physical=0;
  if(ph.p_filesz>UINT32_MAX) return fail("ELF_DYNAMIC_SIZE");
  if (!SegmentFileRange(ph.p_offset,ph.p_filesz,&physical)) return fail("ELF_DYNAMIC_RANGE");
  if (ph.p_type==PT_DYNAMIC) {
   if ((IsFrozen() && dynamic_seen) || !ph.p_filesz || ph.p_filesz%sizeof(Elf64_Dyn)) return fail("ELF_DYNAMIC_LAYOUT");
   dynamic_seen=true; m_dynamic_count=ph.p_filesz/sizeof(Elf64_Dyn); m_dynamic=std::make_unique<Elf64_Dyn[]>(m_dynamic_count);
   static_assert(std::is_trivially_copyable_v<Elf64_Dyn> && sizeof(Elf64_Dyn)==16);
   if (!ReadExactAt(physical,m_dynamic.get(),ph.p_filesz)) return fail("ELF_DYNAMIC_READ");
   bool terminated=false;
   for (uint64_t j=0;j<m_dynamic_count;++j) if (m_dynamic[j].d_tag==DT_NULL) { terminated=true; break; }
   if (!terminated) return fail("ELF_DYNAMIC_UNTERMINATED");
  } else {
   if (IsFrozen() && data_seen) return fail("ELF_DYNLIBDATA_DUPLICATE");
   data_seen=true; m_dynamic_data_size=ph.p_filesz; m_dynamic_data=std::make_unique<uint8_t[]>(ph.p_filesz);
   if (!ReadExactAt(physical,m_dynamic_data.get(),ph.p_filesz)) return fail("ELF_DYNLIBDATA_READ");
  }
 }
 return true;
}

void Elf64::Open(const std::filesystem::path& file_name) {
 Clear(); m_f=std::make_unique<Common::File>(); m_f->Open(file_name,Common::File::Mode::Read);
 if (m_f->IsInvalid()) EXIT("Can't open %s\n",Common::PathToString(file_name).c_str());
 m_file_size=m_f->Size(); const char* error=nullptr;
 if (!ParseImage(&error)) m_ehdr.reset();
}

bool Elf64::OpenFrozen(const std::filesystem::path& file_name, const char** error) {
 Clear(); *error=nullptr;
 Common::File disk; disk.Open(file_name,Common::File::Mode::Read);
 if (disk.IsInvalid()) { *error="FROZEN_OPEN"; return false; }
 const auto size=disk.Size();
 if (size<sizeof(Elf64_Ehdr) || size>UINT32_MAX || size>std::numeric_limits<size_t>::max()) { *error="FROZEN_SIZE"; return false; }
 m_image.resize(static_cast<size_t>(size)); uint32_t got=0; int io_error=0;
 if (!disk.Seek(0)) { *error="FROZEN_SEEK"; return false; }
 disk.Read(m_image.data(),static_cast<uint32_t>(size),&got,&io_error);
 const bool exact=got==size && !io_error && disk.Size()==size; disk.Close();
 if (!exact) { *error="FROZEN_READ"; return false; }
 m_file_size=size;
 return ParseImage(error);
}

bool Elf64::OpenFrozen(std::vector<uint8_t>&& image, const char** error) {
 Clear();
 *error=nullptr;
 if(image.size()<sizeof(Elf64_Ehdr) || image.size()>UINT32_MAX) { *error="FROZEN_SIZE"; return false; }
 m_file_size=image.size();
 m_image=std::move(image);
 return ParseImage(error);
}

void Elf64::Save(const std::filesystem::path& file_name) {
	EXIT_IF(!IsValid());

	if (IsValid()) {
		Common::File f;
		f.Create(file_name);

		if (f.IsInvalid()) {
			EXIT("Can't create %s\n", Common::PathToString(file_name).c_str());
		}

		SaveEhdr64(f, m_ehdr.get());

		SavePhdr64(f, m_ehdr->e_phoff, m_ehdr->e_phnum, m_phdr.get());
		SaveShdr64(f, m_ehdr->e_shoff, m_ehdr->e_shnum, m_shdr.get());

		for (uint16_t i = 0; i < m_ehdr->e_phnum; i++) {
			if (m_phdr[i].p_filesz == 0u) {
				continue;
			}

			auto buf = std::make_unique<char[]>(static_cast<uint32_t>(m_phdr[i].p_filesz));

			LoadSegment(reinterpret_cast<uint64_t>(buf.get()), m_phdr[i].p_offset,
			            m_phdr[i].p_filesz);

			uint32_t bytes_written = 0;

			f.Seek(m_phdr[i].p_offset);
			f.Write(buf.get(), static_cast<uint32_t>(m_phdr[i].p_filesz), &bytes_written);

			EXIT_IF(bytes_written == 0);
		}

		for (uint16_t i = 0; i < m_ehdr->e_shnum; i++) {
			if (m_shdr[i].sh_size == 0u || m_shdr[i].sh_type == SHT_NOBITS) {
				continue;
			}

			if(m_shdr[i].sh_size>UINT32_MAX) EXIT("ELF section size unsupported\n");
  auto buf = std::make_unique<char[]>(static_cast<uint32_t>(m_shdr[i].sh_size));

			if(!ReadExactAt(m_shdr[i].sh_offset,buf.get(),m_shdr[i].sh_size)) EXIT("ELF section read diverged\n");

			uint32_t bytes_written = 0;

			f.Seek(m_shdr[i].sh_offset);
			f.Write(buf.get(), static_cast<uint32_t>(m_shdr[i].sh_size), &bytes_written);

			EXIT_IF(bytes_written == 0);
		}

		f.Close();
	}
}

} // namespace Loader
