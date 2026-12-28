#ifndef EMULATOR_INCLUDE_EMULATOR_LOADER_RUNTIMELINKER_H_
#define EMULATOR_INCLUDE_EMULATOR_LOADER_RUNTIMELINKER_H_

#include <array>
#include <atomic>
#include <chrono>
#include "common/abi.h"
#include "common/common.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "loader/symbolDatabase.h"
#include "loader/elf.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace Libs::LibKernel::Memory { class ProgramMemoryPlan; struct LoaderPrivateStaging; }
namespace Loader::FexGuest { struct LoaderAuthority; }
namespace Common::HostException {
struct ExceptionInfo;
} // namespace Common::HostException

namespace Loader {

struct EntryParams {
	int         argc;
	uint32_t    pad;
	const char* argv[1];
};

class Elf64;
struct Elf64_Phdr;
struct Elf64_Sym;
struct Elf64_Rela;
class RuntimeLinker;

using module_func_t                          = KYTY_SYSV_ABI int (*)(size_t args, const void* argp);
using application_heap_free_func_t           = KYTY_SYSV_ABI void (*)(void*);
using application_heap_malloc_func_t         = KYTY_SYSV_ABI void* (*)(uint64_t);
using application_heap_posix_memalign_func_t = KYTY_SYSV_ABI int (*)(void**, uint64_t, uint64_t);

// Versions are metadata for the FEX import identities (SymbolDatabase::GenerateVersionedName); binding
// ignores them.
struct ModuleId {
	std::string id;
	int         version_major = 0;
	int         version_minor = 0;
	std::string name;
};

struct LibraryId {
	std::string id;
	int         version = 0;
	std::string name;
};

struct ThreadLocalStorage {
	uint64_t image_vaddr = 0;
	uint64_t init_size   = 0;
	uint64_t image_size  = 0;
	uint32_t index       = 0; // DTV slot; 0 is the main program's static TLS
};

struct DynamicInfo {
 DynamicInfo()=default;
 KYTY_CLASS_NO_COPY(DynamicInfo);
private:
 friend class RuntimeLinker;
 std::vector<char> owned_strings;
 std::vector<Elf64_Sym> owned_symbols;
 std::vector<Elf64_Rela> owned_rela,owned_jmprela;
public:
#if defined(KYTY_FEX_GUEST)
 [[nodiscard]] bool HasOwnedStringTable() const { return str_table == owned_strings.data() && str_table_size == owned_strings.size(); }
#endif
	const void* hash_table      = nullptr;
	uint64_t hash_table_size = 0;

	const char* str_table      = nullptr;
	uint64_t str_table_size = 0;

	const Elf64_Sym* symbol_table            = nullptr;
	uint64_t   symbol_table_total_size = 0;
	uint64_t   symbol_table_entry_size = 0;

	uint64_t init_vaddr          = 0;
	uint64_t fini_vaddr          = 0;
	uint64_t init_array_vaddr    = 0;
	uint64_t fini_array_vaddr    = 0;
	uint64_t preinit_array_vaddr = 0;
	uint64_t init_array_size     = 0;
	uint64_t fini_array_size     = 0;
	uint64_t preinit_array_size  = 0;

	const Elf64_Rela* jmprela_table      = nullptr;
	uint64_t    jmprela_table_size = 0;

	const Elf64_Rela* rela_table            = nullptr;
	uint64_t    rela_table_total_size = 0;
	uint64_t    rela_table_entry_size = 0;

	uint64_t relative_count = 0;

	uint64_t debug   = 0;
	uint64_t textrel = 0;
	uint64_t flags   = 0;

	const char* so_name = nullptr;

	std::vector<ModuleId>  export_modules;
	std::vector<ModuleId>  import_modules;
	std::vector<LibraryId> export_libs;
	std::vector<LibraryId> import_libs;
};

struct CandidateBindings;
class PreparedModule final {
public:
 ~PreparedModule();
 const SymbolDatabase& Exports() const { return *exports; }
 PreparedModule(const PreparedModule&)=delete;
 PreparedModule& operator=(const PreparedModule&)=delete;
private:
 friend class RuntimeLinker;
 PreparedModule()=default;
 std::filesystem::path path;
 std::unique_ptr<Elf64> elf;
 std::unique_ptr<DynamicInfo> info;
 std::unique_ptr<SymbolDatabase> exports;
 uint64_t size=0;
 std::unique_ptr<CandidateBindings> bindings;
#if defined(KYTY_FEX_GUEST)
 std::unique_ptr<Libs::LibKernel::Memory::LoaderPrivateStaging> staging;
 std::unique_ptr<CandidateBindings> relocated_bindings; // Private per-record proof, sealed only after all stores/readbacks.
#endif
};
#if defined(KYTY_FEX_TEST_HOOKS)
struct FrozenLoadEffectsForTest { uint64_t programs,ids,allocations,registrations,copies,code_ranges,protections,flexible_charges,refcounts,reads,read_bytes; bool operator==(const FrozenLoadEffectsForTest&) const=default; };
#endif

struct Program {
	Program();
	~Program();

	int32_t                      unique_id = -1;
	RuntimeLinker*               rt        = nullptr;
#if defined(KYTY_FEX_GUEST)
	std::atomic<uint32_t>        load_count{0}; // A duplicate load and dlsym can both hold E shared.
#else
	uint32_t                     load_count = 0; // Successful sceKernelLoadStartModule calls.
#endif
 bool loader_managed=false,initializing=false,initialized=false;
 bool boot_runtime_module=false;
	std::filesystem::path        file_name;
	std::unique_ptr<Elf64>       elf;
	std::unique_ptr<DynamicInfo> dynamic_info;
	uint64_t                     base_vaddr        = 0;
	uint64_t                     base_size         = 0;
	uint64_t                     base_size_aligned = 0;
	uint64_t                     mapped_size       = 0;
	uint64_t                     flexible_size     = 0;
	uint64_t instruction_trampoline_size = 0;
	std::unique_ptr<SymbolDatabase> export_symbols;
	std::unique_ptr<SymbolDatabase> import_symbols;
	ThreadLocalStorage              tls;
	bool                            fail_if_global_not_resolved = true;
	bool                            dbg_print_reloc             = false;
	std::vector<uint8_t>            rela_bits;
	uint64_t                        proc_param_vaddr            = 0;
};

enum class ResolveProvider { Unresolved, Hle, Program, Candidate };
struct ResolvePreviewResult {
 ResolveProvider provider=ResolveProvider::Unresolved;
 int32_t program_id=-1;
 bool bind_self=false,host=false;
 std::string name; // Versioned identity for FEX relocation proofs.
 uint64_t address=0;
 uint64_t candidate_relative=0; // No candidate base has been selected.
};
struct ResolvePreview { ResolvePreviewResult current,with_candidate; };

enum class CandidateBindingNeed { GuestStore,HleThunk,ObjectMirror,UnresolvedStub,UnresolvedSentinel };
// Resolution is before addend; the owned record supplies it (RELATIVE starts at candidate-relative zero).
struct CandidateBindingDecision { uint64_t index=0,offset=0,value=0,provider_base=0; const Program* provider=nullptr; bool jmprela=false; CandidateBindingNeed need=CandidateBindingNeed::GuestStore; ResolvePreviewResult resolution; SymbolRecord symbol{}; };
// Decisions borrow only the prepared owner; valid within this acknowledged authority, never install permission.
struct CandidateBindings { const PreparedModule* owner=nullptr; uint64_t total=0,processed=0,first_index=0,distinct_hle=0,distinct_objects=0; bool first_jmprela=false,complete=false,plan_complete=false; std::array<uint64_t,5> counts{}; std::vector<CandidateBindingDecision> decisions; };

#if defined(KYTY_FEX_GUEST)
struct LoaderOldDataRecord {
 int32_t program_id=-1;
 uint64_t program_base=0,index=0,global_bit=0,destination=0,preimage=0;
 bool jmprela=false,bit=false,copied=false,stub=false;
 Elf64_Rela record{};
 Elf64_Sym symbol{};
 std::string name;
 ResolvePreview resolution;
 const char* refusal=nullptr;
};
struct LoaderOldDataObservation { std::vector<LoaderOldDataRecord> records; uint64_t copies=0; bool renderer=false; };
// Opaque, one-shot receipt; owns metadata snapshots and never borrows PreparedModule.
class LoaderOldDataPlan final {
 friend class RuntimeLinker;
 struct Owner {
  Program* program=nullptr;
  const Elf64* elf=nullptr;
  const DynamicInfo* info=nullptr;
  const SymbolDatabase* exports=nullptr;
  int32_t id=-1;
  uint64_t base=0,size=0;
  std::filesystem::path path;
  std::vector<Elf64_Rela> rela,jmprela;
  std::vector<Elf64_Sym> symbols;
  std::vector<char> strings;
  std::vector<uint8_t> bits;
 };
 const RuntimeLinker* linker=nullptr;
 const FexGuest::LoaderAuthority* authority_owner=nullptr;
 const Elf64* candidate_elf=nullptr;
 const DynamicInfo* candidate_info=nullptr;
 uint64_t candidate_base=0,candidate_size=0;
 std::filesystem::path candidate_path;
 std::vector<Owner> owners;
 std::vector<LoaderOldDataRecord> inventory,stores;
 std::vector<uint64_t> values;
 bool ready=false,consumed=false;
public:
 LoaderOldDataPlan()=default;
 LoaderOldDataPlan(const LoaderOldDataPlan&)=delete;
 LoaderOldDataPlan& operator=(const LoaderOldDataPlan&)=delete;
 size_t InventoryCount() const { return inventory.size(); }
 size_t StoreCount() const { return stores.size(); }
};
#endif
class RuntimeLinker {
public:
	RuntimeLinker();
	virtual ~RuntimeLinker();
	void Clear();

	KYTY_CLASS_NO_COPY(RuntimeLinker);

	void DbgDump(const std::string& folder);

	Program* LoadProgram(const std::filesystem::path& elf_name);
 std::unique_ptr<PreparedModule> PrepareModule(const std::filesystem::path& path, const char** error, std::vector<uint8_t>* image=nullptr);
 Program* LoadProgram(std::unique_ptr<PreparedModule> prepared, const char** error);
 Program* LoadBootRuntimeModule(std::unique_ptr<PreparedModule>& prepared,const char** error);
#if defined(KYTY_FEX_GUEST)
 const char* BindBootMainPlt(Program* provider,const std::function<bool(uint64_t,uint64_t,uint64_t,bool)>& patch);
 uint64_t InstallGuestCodeStub(std::span<const uint8_t> code,const char* name,std::chrono::steady_clock::time_point deadline,uint64_t* vm_before,bool* mutated,const char** error);
#endif
#if defined(KYTY_FEX_TEST_HOOKS)
 FrozenLoadEffectsForTest FrozenEffectsForTest();
#endif
	void     SaveMainProgram(const std::filesystem::path& elf_name);
	void     SaveProgram(Program* program, const std::filesystem::path& elf_name);
	void     UnloadProgram(Program* program);

	/// Whether an address lies between the first and the last byte of the modules loaded so far.
	/// Takes no lock: signal handlers and APCs call it.
	[[nodiscard]] static bool IsGuestCodeAddress(uint64_t address);

	[[nodiscard]] uint64_t GetEntry();
	[[nodiscard]] uint64_t GetProcParam();

	void RelocateAll();
	void RelocateProgram(Program* program);

	/// Binds the HLE stdio slots and fflush to the given libc.prx, or to nothing for nullptr.
	void BindGuestLibc(Program* libc);
	/// Re-reads the libc.prx stdio slot variables after its initializers have run.
	void RefreshGuestLibc(Program* libc);
	void  Execute(const std::filesystem::path& game_patch = {});
	int   StartModule(Program* program, size_t args, const void* argp, module_func_t func);
	int   StopModule(Program* program, size_t args, const void* argp, module_func_t func);
	void  StopAllModules();
	void     SetApplicationHeapApi(void* const api[10]);
	uint64_t ApplicationHeapPosixMemalignGuest();
	bool     TryApplicationHeapPosixMemalignGuestUntil(std::chrono::steady_clock::time_point deadline, uint64_t* out);
	void*    ApplicationHeapMalloc(uint64_t size);
	void*    ApplicationHeapMemalign(uint64_t alignment, uint64_t size);

	void Resolve(const std::string& name, SymbolType type, Program* program, SymbolRecord* out_info,
	             bool* bind_self, ResolvePreviewResult* provider = nullptr);

 // Caller retains the immutable candidate owner, without concurrent consumption, for the whole call.
 bool PreviewResolve(const std::string& name, SymbolType type, int32_t program_id, const PreparedModule& candidate, ResolvePreview& out);

#if defined(KYTY_FEX_GUEST)
 // Plan after private relocation, before adoption; commit after adoption/rights/publication under the same retained E.
 const char* ValidateLoaderModule(const FexGuest::LoaderAuthority& authority,const PreparedModule& candidate,const CandidateBindings& bindings);
 const char* ProtectAdoptedCandidate(const FexGuest::LoaderAuthority& authority,Program* program,std::chrono::steady_clock::time_point deadline);
 const char* PlanLoaderOldData(const FexGuest::LoaderAuthority& authority,const PreparedModule& candidate,std::chrono::steady_clock::time_point deadline,LoaderOldDataPlan& out);
 const char* CommitLoaderOldData(const FexGuest::LoaderAuthority& authority,Program* installed,std::chrono::steady_clock::time_point deadline,LoaderOldDataPlan& plan);
 const char* ObserveLoaderOldData(const FexGuest::LoaderAuthority& authority,const PreparedModule& candidate,LoaderOldDataObservation& out);
 const char* StagePreparedCandidate(const FexGuest::LoaderAuthority& authority,PreparedModule& candidate,const CandidateBindings& bindings,std::chrono::steady_clock::time_point deadline);
 // Internal integration API: registers ownership only; caller must complete publication/oldDATA/init before release.
 const char* AdoptPreparedCandidate(const FexGuest::LoaderAuthority& authority,PreparedModule& candidate,std::chrono::steady_clock::time_point deadline,Program*& out);
 const Libs::LibKernel::Memory::LoaderPrivateStaging* CandidateStaging(const PreparedModule& candidate) const { return candidate.staging.get(); }
 const char* PreflightCandidateBindings(const FexGuest::LoaderAuthority& authority,const PreparedModule& candidate,std::chrono::steady_clock::time_point deadline,CandidateBindings& out);
 const char* BootstrapCandidate();
 PreparedModule* RetainedCandidate(const std::filesystem::path& path);
 CandidateBindings& CandidatePlan(PreparedModule& candidate) { if(!candidate.bindings) candidate.bindings=std::make_unique<CandidateBindings>(); return *candidate.bindings; }
 const char* RelocatePreparedCandidate(const FexGuest::LoaderAuthority& authority,PreparedModule& candidate,CandidateBindings& bindings,std::chrono::steady_clock::time_point deadline);
#endif
	SymbolDatabase* Symbols() { return m_symbols.get(); }

	static uint64_t ReadFromElf(Program* program, uint64_t vaddr);
	Program*        FindProgramByAddr(uint64_t vaddr);
#if defined(KYTY_FEX_GUEST)
 // FindProgramByAddr, plus the matched aligned segment [*start,*end) when no other program's segment overlaps it (else
 // *end=0) and the program-list generation, all read under the same lock.
 Program*        FindProgramSegmentByAddr(uint64_t vaddr, uint64_t* start, uint64_t* end, uint64_t* generation);
 uint64_t        ProgramsGeneration() const { return m_programs_generation.load(std::memory_order_acquire); }
#endif
	Program*        FindProgramById(int32_t id);
	bool            TryMainProgramUntil(std::chrono::steady_clock::time_point deadline, Program** out);
	Program*        FindProgramByFileName(const std::filesystem::path& elf_name);
	// The ids of the loaded programs in load order.
	std::vector<int32_t> GetProgramIds();

	// CreateThreadTls runs on each guest thread before its first guest instruction.
	static void     CreateThreadTls();
	static void     DeleteThreadTls();
	static void*    GetThreadTcb();
	static void     SetThreadTcb(void* tcb);
	static uint8_t* TlsGetAddr(Program* program);
	static void     PatchGuestCode(uint64_t address, uint64_t size);
 static uint64_t ProjectHostObject(const SymbolRecord& symbol, int64_t addend, const char** error,bool bootstrap=false);
 const char* VisitDataSpan(uint64_t address, uint64_t size, const std::function<const char*()>& effect);
#if defined(KYTY_FEX_GUEST)
 static uint64_t FexThreadTls();
 // Frees the calling thread's TLS; another thread's request stops the guest instead.
 void DeleteTlss(int thread_id);
 bool ClaimProcessRuntime();
 static bool HasProcessRuntime();
#if defined(KYTY_FEX_TEST_HOOKS)
 static uint64_t GuestCallForTest(uint64_t rip,uint64_t stack_top);
#endif
#endif

	void StackTrace(uint64_t frame_ptr, uint64_t stack_ptr);

private:
#if defined(KYTY_FEX_GUEST)
 std::unique_ptr<PreparedModule> m_candidate;
 const char* ValidateOldDataPreimageLocked(const FexGuest::LoaderAuthority& authority,const LoaderOldDataRecord& row,const std::filesystem::path& program_path,uint64_t observed);
 const char* ValidateOldDataDestinationsLocked(const FexGuest::LoaderAuthority& authority,const std::vector<LoaderOldDataRecord>& records);
 const char* ClassifyCandidateBindingsLocked(const PreparedModule& candidate,std::chrono::steady_clock::time_point deadline,CandidateBindings& out);
#endif
 void ResolveMetadataLocked(const std::string& name,SymbolType type,const DynamicInfo& requester,const Program* identity,SymbolRecord* out_info,bool* bind_self,const PreparedModule* candidate,ResolvePreviewResult* preview);
 void ResolveLocked(const std::string& name, SymbolType type, Program* program, SymbolRecord* out_info, bool* bind_self, const PreparedModule* candidate, ResolvePreviewResult* preview);
	Program* LoadProgramLocked(const std::filesystem::path& path, std::unique_ptr<PreparedModule> prepared, Libs::LibKernel::Memory::ProgramMemoryPlan* plan);
 static const char* DecodeDynamicInfo(Elf64* elf, DynamicInfo& info, uint64_t base);
 static void PopulateSymbols(const DynamicInfo& info, uint64_t base, bool is_export, SymbolDatabase* symbols);
 static void LoadProgramToMemory(Program* program, Libs::LibKernel::Memory::ProgramMemoryPlan* plan=nullptr);
	static void ParseProgramDynamicInfo(Program* program);
	static void CreateSymbolDatabase(Program* program);
	static void Relocate(Program* program);
	static void DeleteProgram(Program* program);

	static const ModuleId*  FindModule(const DynamicInfo& info, const std::string& id);
	static const LibraryId* FindLibrary(const DynamicInfo& info, const std::string& id);

	std::vector<Program*>           m_programs;
 std::atomic<uint64_t>           m_programs_generation {0}; // bumped under m_mutex after each m_programs change
	std::unique_ptr<SymbolDatabase> m_symbols;
	Common::Mutex                   m_mutex;

	application_heap_malloc_func_t         m_application_heap_malloc         = nullptr;
	application_heap_free_func_t           m_application_heap_free           = nullptr;
	application_heap_posix_memalign_func_t m_application_heap_posix_memalign = nullptr;
};

uint64_t CalcFlexibleMemorySize(const Elf64_Phdr* phdr, uint16_t phnum);

[[noreturn]] void ReportUnhandledHostException(const Common::HostException::ExceptionInfo& info);

#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
bool TestMainEntryUsesGuestStack();
bool TestModuleRelocationUsesWritableHostMapping();
bool TestRelocationSkipsNoneEntries();
bool TestRelocationTargetBounds();
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
bool TestDebugPrintOnGuestStack();
#endif
#endif

} // namespace Loader

#endif /* EMULATOR_INCLUDE_EMULATOR_LOADER_RUNTIMELINKER_H_ */
