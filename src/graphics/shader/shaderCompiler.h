#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_SHADERCOMPILER_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_SHADERCOMPILER_H_

#include "graphics/shader/shader.h"
#include "graphics/shader/recompiler/ir/ShaderIR.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Libs::Graphics {

namespace HW {
class Context;
class UserConfig;
} // namespace HW
namespace PerfStats {
enum class DirectReadKind : uint8_t;
enum class DirectRefuse : uint8_t;
} // namespace PerfStats

struct ComputeCodeSnapshot {
	uint64_t guest_address=0,guest_domain=0,hash=0;
	std::vector<uint32_t> code;
	ShaderMappedData metadata {};
	std::shared_ptr<const void> metadata_owner;
	LibKernel::Memory::GpuCodeIdentity gpu_identity;
	[[nodiscard]] bool SameSource(const ComputeCodeSnapshot& other) const { return guest_address==other.guest_address && guest_domain==other.guest_domain && hash==other.hash && metadata_owner==other.metadata_owner && code==other.code; }
};
class Pm4Execution;
struct GpuCodeRequest {
 uint64_t submit=0,root=0;
 uint32_t root_dwords=0,offset=0;
 std::array<uint32_t,6> packet{};
 [[nodiscard]] static bool DrawHeader(uint32_t word) noexcept { return word==0xc0012d00u || word==0xc0042700u || word==0xc0033500u || word==0xc0032500u; }
 [[nodiscard]] bool IsDraw() const noexcept { return DrawHeader(packet[0]); }
 // An uncopied packet is checked only against the position of an already qualified request.
 [[nodiscard]] uint32_t PacketDwords() const noexcept { return packet[0]==0xc0042700u ? 6 : packet[0]==0xc0021600u ? 4 : packet[0]==0xc0011600u || packet[0]==0xc0012d00u || !packet[0] ? 3 : 5; }
 [[nodiscard]] bool PositionValid() const noexcept { return submit && root && !(root&3) && root_dwords>=PacketDwords() && root<=UINT64_MAX-uint64_t(root_dwords)*4 && offset<=root_dwords-PacketDwords(); }
 [[nodiscard]] static bool Initiator(uint32_t mode) noexcept { return (mode&1u) && !(mode&~(0x41u|0xa038u)); }
 [[nodiscard]] bool Valid() const noexcept {
  if(!PositionValid()) return false;
  if(IsDraw() || packet[0]==0xc0021600u) return Pm4PacketSupported();
  return !packet[5] && (((packet[0]&~1u)==0xc0031500u && packet[1] && packet[2] && packet[3] && Initiator(packet[4])) || (packet[0]==0xc0011600u && !(packet[1]&3u) && Initiator(packet[2]) && !packet[3] && !packet[4]));
 }
 [[nodiscard]] bool SamePosition(const GpuCodeRequest& other) const noexcept { return submit==other.submit && root==other.root && root_dwords==other.root_dwords && offset==other.offset; }
 bool operator==(const GpuCodeRequest&) const=default;
private:
 [[nodiscard]] bool Pm4PacketSupported() const noexcept;
};
[[nodiscard]] GpuCodeRequest MakeGpuCodeRequest(uint64_t submit,const Pm4Execution& execution,size_t depth,std::span<const uint32_t> cursor,uint32_t offset,std::span<const uint32_t> packet);
[[nodiscard]] LibKernel::Memory::DirectCpuStatus PrepareGuestDrawCodeRequest(uint64_t submit,GpuCodeRequest& request,std::chrono::steady_clock::time_point& deadline);
[[nodiscard]] std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> GuestDrawPm4Root();
void FinishGuestDrawCodeCapture(uint64_t submit) noexcept;
// Direct draw route: the executing PM4 slice keeps a code request (a draw or dispatch suspended on this packet).
[[nodiscard]] bool GuestCodeRequestPending() noexcept;
[[nodiscard]] std::chrono::steady_clock::time_point BeginGuestDrawPreparation(uint64_t submit) noexcept;
void RecordGuestDrawSuspension(const char* stage,std::optional<LibKernel::Memory::DirectCpuStatus> status={},const char* site=nullptr) noexcept;
void RecordGuestComputeSuspension(const char* stage,LibKernel::Memory::DirectCpuStatus status,const char* site=nullptr) noexcept;
// Counts one recapture of the current request; false once the request exceeds its recapture budget.
inline constexpr unsigned GpuCodeRecaptureLimit=256;
// state: the preparation's cancellation state before the restart (GpuCodePreparation::CancellationState); stale: a VM generation
// or capture went stale. KYTY_BIND_PROF: both feed the request's recapture causes, printed with GPU_CODE_RECAPTURE.
[[nodiscard]] bool NoteGpuCodeRecaptureGuest(uint8_t state=0,bool stale=false) noexcept;
// KYTY_BIND_PROF: a deferred native span the code admission published or refused again (resident), for GPU_CODE_RECAPTURE.
// No caller in this build.
void NoteGpuCodeDeferredYieldGuest(uint64_t address,uint64_t size,bool published,const char* cause) noexcept;
// Counts a resident suspension of the current request; false once the request has passed both the count
// and the window (as long as a preparation) since its first one. A consumer with no pending GPU code request is not bounded here.
inline constexpr unsigned GpuCodeResidentSuspensionLimit=1024;
inline constexpr std::chrono::seconds GpuCodeResidentSuspensionWindow{2};
[[nodiscard]] bool NoteResidentSuspensionGuest() noexcept;
void RecordGuestDrawSrtRetry(const LibKernel::Memory::GpuCodeRefusal& refusal,LibKernel::Memory::DirectCpuStatus status,uint64_t hash,std::chrono::steady_clock::time_point now) noexcept;
struct GpuCodeSelection;
[[nodiscard]] const LibKernel::Memory::GpuCodePreparation* GpuCodeSelectionPreparation(const GpuCodeSelection* selection) noexcept;
[[nodiscard]] LibKernel::Memory::DirectCpuStatus GuardGpuCodeRequest(const std::shared_ptr<GpuCodeSelection>& pending,const GpuCodeRequest& request,std::chrono::steady_clock::time_point now,bool copied);
[[nodiscard]] LibKernel::Memory::DirectCpuStatus ReadmitGpuCodeSelection(const std::shared_ptr<GpuCodeSelection>& pending,std::span<const uint64_t> addresses,LibKernel::Memory::GpuCodeRoute route,const GpuCodeRequest& request,std::chrono::steady_clock::time_point now);
struct GraphicsCodeSnapshots { std::shared_ptr<const ComputeCodeSnapshot> vertex,pixel,geometry; };
struct ComputeCpuSnapshot {
	std::shared_ptr<const ComputeCodeSnapshot> code;
	std::array<uint32_t,3> local_size{},dispatch{},workgroups{};
	std::array<uint32_t,40> user_data{};
	uint32_t user_data_count=0,mode=0,scratch_dwords=0;
	bool has_address_writes=false;
	ShaderRecompiler::IR::ResourcePlan plan;
	ShaderRecompiler::IR::ResourceSnapshot resources;
	ShaderRecompiler::IR::ResourceSpecialization specialization;
	struct BackingRead {
		uint64_t address;
		std::vector<uint32_t> words;
		[[nodiscard]] std::span<const uint8_t> Bytes() const {
			return {reinterpret_cast<const uint8_t*>(words.data()), std::span(words).size_bytes()};
		}
	};
	std::vector<BackingRead> projected_reads;
	// The reader has sealed every byte. Merge only within a tracker page to keep lease admission local.
	void CoalesceProjectedReads(uint64_t page_size) {
		std::ranges::sort(projected_reads,{},&BackingRead::address);
		size_t count=0;
		for(size_t index=0;index<projected_reads.size();++index) {
			auto& read=projected_reads[index];
			const auto end=read.address+read.Bytes().size();
			if(count) {
				auto& previous=projected_reads[count-1];
				const auto previous_end=previous.address+previous.Bytes().size();
				if(read.address<=previous_end && previous.address/page_size==(end-1)/page_size) {
					if(end>previous_end) {
						const auto tail=std::span(read.words).subspan((previous_end-read.address)/sizeof(uint32_t));
						previous.words.insert(previous.words.end(),tail.begin(),tail.end());
					}
					continue;
				}
			}
			if(count!=index) projected_reads[count]=std::move(read);
			++count;
		}
		projected_reads.resize(count);
	}
	[[nodiscard]] bool ProjectedReadsMatch(const LibKernel::Memory::DirectGpuResourceBatch& owner) const {
		for (const auto& read : projected_reads) {
			if (!owner.MatchesBacking(read.address,read.Bytes())) return false;
		}
		return true;
	}
	[[nodiscard]] ShaderRecompiler::IR::ShaderInfo SpecializedResourceInfo() const {
		// Admission must use the same resource specialization as shader compilation.
		ShaderRecompiler::IR::Program program;
		program.resource_tracking_complete = plan.resource_tracking_complete;
		program.info = plan.info;
		ShaderRecompiler::IR::ApplyResourceSpecialization(program, specialization);
		return std::move(program.info);
	}
};
[[nodiscard]] std::string DescribeGuestComputeBufferFillRefusal(const ComputeCpuSnapshot& snapshot);
[[nodiscard]] bool ResolveGuestComputeBufferFill(const ComputeCpuSnapshot& snapshot,uint64_t& address,uint64_t& size,std::array<uint32_t,4>& values);
[[nodiscard]] LibKernel::Memory::DirectCpuStatus SnapshotComputeCode(uint64_t address,std::shared_ptr<const ComputeCodeSnapshot>& out);
[[nodiscard]] LibKernel::Memory::DirectCpuStatus SnapshotGpuCodeSet(std::span<const uint64_t> addresses,std::span<std::shared_ptr<const ComputeCodeSnapshot>> out,std::shared_ptr<GpuCodeSelection>& pending,LibKernel::Memory::GpuCodeRoute route=LibKernel::Memory::GpuCodeRoute::DirectOnly,const GpuCodeRequest& request={},std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max(),std::span<const std::shared_ptr<const LibKernel::Memory::DirectCpuRecord>> retained_writers={},bool keeps_selection=false);
// Direct draw route: a draw's code copied with no window (gpuCodeCapture.inc.h); false takes the current path. No draw takes
// this route in this build: nothing calls it, and only VerifyDeferredBodyGeneration would build a DirectGuestReadSet.
[[nodiscard]] bool SnapshotGpuCodeDirect(std::span<const uint64_t> addresses,std::span<std::shared_ptr<const ComputeCodeSnapshot>> out);
// SnapshotGpuCodeDirect clears the thread-local generation on entry and records it on success. Neither that routine nor
// ResetDirectGuestGeneration has a caller in this build.
void ResetDirectGuestGeneration() noexcept;
// Direct draw route, Serve: the spans whose seal deferred its generation read (DirectGuestReadSet defer_generation).
// Reset before each body; Verify, once the body recorded the draw, outside the render context lock: true when the draw's
// generation is read unchanged (bounded reads), or when every deferred span, read again with its own generation, is equal and
// sealed. False past its deadline: the recorded words are unproven.
void ResetDeferredBodyGeneration() noexcept;
[[nodiscard]] bool VerifyDeferredBodyGeneration();
// The same proof under the context lock: one try, the draw's generation unchanged. False: a missed lock again, a pending VM
// transaction or a change. No caller in this build.
[[nodiscard]] bool ProveDeferredBodyGenerationLocked();
// The last refused try of VerifyDeferredBodyGeneration: its status and site.
const char* DeferredBodyGenerationLate(unsigned* status) noexcept;
// Direct draw route: guest words read as SnapshotGpuCodeDirect reads the code, with no lease, request or GPU
// authority, on the GPU thread outside the render context lock. Read: the DirectCpu tables in try, the sole CPU view of the
// span's tracker pages (its VM part remembered, GpuCodeSoleViewDirect), clean pages, two equal GuestCopyFixup copies; the
// base VM generation is the draw's, read before its code copy, else read before the first. Seal: under the tables again, each
// span still the sole view, clean and copied again equal, then, past the tables, the generation unchanged (a bounded read).
// A host load can succeed without guest CPU_READ or GPU_READ, for example on a CPU_WRITE mapping. Check the required guest
// permissions separately. ReadGuestDirect returns Off for this route in this build.
// The first refusal is named (PerfStats::NoteDirectRefusal) and ends the set; the caller takes the current path.
// TryRead: a refused span is named but does not end the set; the spans served before and after it are still sealed, and the
// caller reads the refused one another way. `locked`: under the render context lock (a draw body), every generation read is a
// single try, never the bounded wait. `defer_generation` (locked, inside a draw): a seal whose single try misses a lock
// (RetryAuthority) holds, its spans kept for VerifyDeferredBodyGeneration past the body, outside the lock.
class DirectGuestReadSet final {
public:
	explicit DirectGuestReadSet(PerfStats::DirectReadKind kind,bool locked=false,bool defer_generation=false) noexcept: m_kind(kind),m_locked(locked),m_defer_generation(defer_generation) {}
	bool Read(uint64_t address,std::span<uint32_t> out);
	bool TryRead(uint64_t address,std::span<uint32_t> out);
	[[nodiscard]] bool Seal();
private:
	bool Refuse(PerfStats::DirectRefuse reason,const char* site,uint64_t address);
	bool ReadSpan(uint64_t address,std::span<uint32_t> out);
	PerfStats::DirectReadKind m_kind;
	// Read by the FEX path only (gpuCodeCapture.inc.h); kept on every build so the layout does not depend on KYTY_FEX_GUEST.
	[[maybe_unused]] bool m_locked=false;
	[[maybe_unused]] bool m_defer_generation=false;
	bool m_refused=false;
	[[maybe_unused]] uint64_t m_generation=0;
	[[maybe_unused]] size_t m_words=0;
	std::vector<std::pair<uint64_t,std::vector<uint32_t>>> m_spans;
};
[[nodiscard]] bool ComputeCodeSnapshotCurrent(const ComputeCodeSnapshot& snapshot);
[[nodiscard]] bool GraphicsCodeMetadataAllowed(const ComputeCodeSnapshot& snapshot,bool pixel);
inline constexpr uint16_t GuestPixelEudDwords = 12;
[[nodiscard]] const char* GraphicsCodeMetadataReason(const ShaderMappedData& data,Prospero::ShaderBinaryType expected) noexcept;
#if defined(KYTY_FEX_TEST_HOOKS)
void ComputeCodeSnapshotHookForTest(void (*hook)(uint64_t));
void ShaderResetForTest();
void ShaderUnmapForTest(uint64_t address);
bool SetGpuThreadForTest(bool value) noexcept;
Pm4Execution* ExchangeGpuCodeExecutionForTest(Pm4Execution* execution) noexcept;
struct GpuCodeSelectionStateForTestGuest {
 std::shared_ptr<LibKernel::Memory::GpuCodePreparation> preparation;
 std::shared_ptr<const void> owner;
 uint64_t domain=0,address=0,generation=0;
 bool selected=false;
 GpuCodeRequest request;
 bool operator==(const GpuCodeSelectionStateForTestGuest&) const=default;
};
[[nodiscard]] std::shared_ptr<GpuCodeSelection> SelectGpuCodeForTest(uint64_t address,uint64_t generation,const GpuCodeRequest& request,LibKernel::Memory::GpuCodeRoute route=LibKernel::Memory::GpuCodeRoute::Compute);
[[nodiscard]] GpuCodeSelectionStateForTestGuest GpuCodeSelectionStateForTest(const std::shared_ptr<GpuCodeSelection>& selection);
bool GraphicsMetadataResourceFreeForTest(const ShaderMappedData& data);
#endif
[[nodiscard]] bool GpuCodeSelectionLive(const std::shared_ptr<GpuCodeSelection>& selection);
[[nodiscard]] LibKernel::Memory::DirectCpuStatus CommitGpuCodeSet(std::span<std::shared_ptr<const ComputeCodeSnapshot>> values,std::span<std::shared_ptr<const ComputeCodeSnapshot>> out,std::chrono::steady_clock::time_point now,std::chrono::steady_clock::time_point deadline);

struct ShaderParams {
	std::span<const uint32_t> code;
	std::array<uint32_t, 40>  user_data {}; // 32 user SGPRs plus the merged-stage s0:s7 prefix.
	uint32_t                  user_data_count = 0;
	uint64_t                  hash = 0;
	std::span<const uint32_t> back_code;
	uint64_t guest_address=0;
	uint64_t guest_eud_address=0;
	uint32_t guest_eud_bytes=0;
	uint32_t guest_eud_sgpr=UINT32_MAX;
	uint64_t guest_eud_pointer_address=0;
	std::shared_ptr<const ComputeCodeSnapshot> guest_snapshot,guest_back_snapshot;

	[[nodiscard]] uint64_t Base() const {
		return guest_address ? guest_address : reinterpret_cast<uint64_t>(code.data());
	}
};

// KYTY_DRAW_LOOKUP_MEMO (0 = off): 1 (default) = the draw thread keeps the answers of three small lookups repeated
// for every draw: the registered shader at an address, "this target was drawn in this frame" and the export
// mapping of a color format. 2 = verify: looks everything up anyway and compares ("PERF drawlookup"). Kept
// answers stay exact while it is off, so it may change between frames: KYTY_AB_FLAG=draw_lookup_memo.
[[nodiscard]] uint32_t DrawLookupMemoMode() noexcept;
void BuildStageStaticKey(const ShaderVertexInputInfo& input_info, std::vector<uint32_t>& key);
void BuildStageStaticKey(const ShaderPixelInputInfo& input_info, std::vector<uint32_t>& key);
void BuildStageStaticKey(const ShaderComputeInputInfo& input_info, std::vector<uint32_t>& key);
// The part of the static key that ShaderRecompiler::TranslateProgram reads (the rest is read by
// the SPIR-V emission only): programs with equal code and translation keys translate identically.
void BuildStageTranslationKey(const ShaderVertexInputInfo& input_info, std::vector<uint32_t>& key);
void BuildStageTranslationKey(const ShaderPixelInputInfo& input_info, std::vector<uint32_t>& key);
void BuildStageTranslationKey(const ShaderComputeInputInfo& input_info, std::vector<uint32_t>& key);
// Program-level inputs of the translation, appended after BuildStageTranslationKey.
void AppendProgramTranslationKey(std::vector<uint32_t>& key, ShaderType stage,
                                 uint32_t user_data_count, size_t code_words, size_t back_code_words,
                                 uint32_t wave_size, uint32_t user_data_base);
// The translation inputs of a registered pixel shader predicted from the register defaults of its
// binary (KYTY_SHADER_PRETRANSLATE). False when they are missing or unsupported.
bool ShaderPredictPixelProgram(const ShaderMappedData& data, ShaderPixelInputInfo& info,
                               uint32_t& user_data_count);

// Biased draws, outside the render context lock: reads the vertex fetch tables once (GPU authority
// when the CPU may not read them) for the static vertex input path of the same draw. Retry statuses
// are returned; refusals exit. ShaderClearGuestVertexTables drops the copy after the draw.
[[nodiscard]] LibKernel::Memory::DirectCpuStatus ShaderPrefetchGuestVertexTablesGuest(const HW::VertexShaderInfo& regs, const HW::Context& context, const std::shared_ptr<const ComputeCodeSnapshot>& snapshot, const GpuCodeRequest& request);
void ShaderClearGuestVertexTables() noexcept;
// Biased draws: the frozen copies of a draw's SRT reads, taken under GPU authority outside the render
// context lock, one per stage plan and lookup context. BeginFrozenGuestSrt opens the copy of a plan
// (replacing an earlier one); ReadFrozenGuestSrt is an SrtMemoryReader over a DirectCpuSrtReadSet that
// keeps each word it reads in it; ServeFrozenGuestSrt answers a read only from the copy of the same plan,
// shader base and user data, never a guest pointer.
void BeginFrozenGuestSrt(const void* plan, uint64_t shader_base, std::span<const uint32_t> user_data);
bool ReadFrozenGuestSrt(void* reads, uint64_t address, std::span<uint32_t> words);
bool ServeFrozenGuestSrt(const void* plan, uint64_t shader_base, std::span<const uint32_t> user_data, uint64_t address, std::span<uint32_t> words);
void ClearFrozenGuestSrt() noexcept;
ShaderParams PrepareProgram(const HW::VertexShaderInfo& regs, const HW::Context& context,
                            const HW::UserConfig& user_config, ShaderVertexInputInfo& input_info,const std::shared_ptr<const ComputeCodeSnapshot>& snapshot = {},const std::shared_ptr<const ComputeCodeSnapshot>& back_snapshot = {});
// Whether PrepareProgram selects the host mesh stage for these registers (merged or native NGG).
bool ShaderVertexStageIsMesh(const HW::VertexShaderInfo& regs, const HW::Context& context);
std::array<ShaderParams, 3>
PrepareTessellationPrograms(const HW::VertexShaderInfo& regs, const HW::Context& context,
                            std::array<ShaderVertexInputInfo, 3>& input_info);
ShaderParams PrepareProgram(
    const HW::PixelShaderInfo& regs, const HW::ShaderRegisters& sh,
    std::span<const Prospero::ColorComponentMapping, 8> target_export_mapping,
    ShaderPixelInputInfo&                               input_info,const std::shared_ptr<const ComputeCodeSnapshot>& snapshot = {});
ShaderParams PrepareProgram(const HW::ComputeShaderInfo& regs, ShaderComputeInputInfo& input_info,const std::shared_ptr<const ComputeCodeSnapshot>& snapshot = {});

} // namespace Libs::Graphics

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_SHADER_SHADERCOMPILER_H_ */
