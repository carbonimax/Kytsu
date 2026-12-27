#ifndef GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_COMMAND_PROCESSOR_H
#define GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_COMMAND_PROCESSOR_H

#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pssr.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/shader/shaderCompiler.h"
#include "kernel/memory.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <source_location>
#include <span>
#include <vector>

namespace Libs::Graphics {

class Buffer;
struct RefClockWrite;

bool TestWaitRegMemValue(uint64_t value, uint64_t ref, uint64_t mask, uint32_t func);
[[nodiscard]] const char* PrepareGuestIndexIndirectDraw(std::span<const uint32_t,5> words, uint64_t index_base, uint32_t index_capacity, uint32_t index_type, DrawIndexArgs& out);

enum class Pm4ProcessResult { Complete, Blocked };

enum class ContextStateOperation : uint32_t {
	Clear     = 0,
	Push      = 1,
	Pop       = 2,
	PushClear = 3,
};

struct IndirectDrawRegisters {
	uint32_t vertex_offset;
	uint32_t instance_offset;
	uint32_t index_offset;
	uint32_t draw_index;
};

class Pm4Execution {
public:
 Pm4Execution()=default;
 explicit Pm4Execution(std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> root):m_root_owner(std::move(root)) {}
 Pm4Execution(const Pm4Execution&)=delete;
 Pm4Execution& operator=(const Pm4Execution&)=delete;
 Pm4Execution(Pm4Execution&& other) noexcept { *this=std::move(other); }
 Pm4Execution& operator=(Pm4Execution&& other) noexcept;
 void ReleaseGuestRoot() noexcept { m_compute_continuation_probe.reset();m_indirect_compute_group.reset();m_gpu_code_pending.reset();m_scalar_pending.reset();m_indirect_draw_pending.reset();m_direct_write_pending.reset();m_root_owner.reset(); }
 void RetainGuestRoot(std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> root) { m_compute_continuation_probe.reset();m_indirect_compute_group.reset();m_gpu_code_pending.reset();m_scalar_pending.reset();m_indirect_draw_pending.reset();m_direct_write_pending.reset();m_root_owner=std::move(root); }
 [[nodiscard]] bool HasGuestRoot() const noexcept { return bool(m_root_owner); }
 [[nodiscard]] const std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease>& GuestRootOwner() const noexcept { return m_root_owner; }
 [[nodiscard]] uint64_t GuestRootAddress() const noexcept { return m_root_owner ? m_root_owner->GuestAddress() : 0; }
 [[nodiscard]] std::span<const uint32_t> GuestRootCommands() const noexcept { return m_root_owner ? m_root_owner->Commands() : std::span<const uint32_t>{}; }
 [[nodiscard]] static std::optional<uint32_t> ReadPacketHeader(std::span<const uint32_t> packet) noexcept;
 [[nodiscard]] static bool GuestPacketSupported(std::span<const uint32_t> packet,bool graphics,bool context_state_pushed=false) noexcept;
 struct GuestComputeContinuation {
  static constexpr uint32_t ConsumerOffset=104;
  static constexpr uint32_t GlobalWritebackConsumerOffset=73;
  static constexpr uint32_t GlobalSecondReleaseConsumerOffset=87;
  static constexpr uint32_t DwordCount=ConsumerOffset+5;
  uint64_t label64,label32,writeback_address;
  std::array<uint32_t,14> user_data;
  std::array<uint32_t,3> groups;
  uint32_t mode;
  std::array<uint32_t,DwordCount> words;
  uint32_t consumer_offset=ConsumerOffset;
  [[nodiscard]] bool GlobalSecondRelease() const noexcept { return consumer_offset==GlobalSecondReleaseConsumerOffset; }
  [[nodiscard]] bool CanDeferGlobalLabel() const noexcept { return consumer_offset==GlobalWritebackConsumerOffset; }
  [[nodiscard]] bool GlobalWriteback() const noexcept { return CanDeferGlobalLabel() || GlobalSecondRelease(); }
  [[nodiscard]] bool MatchesPacket(uint32_t offset,std::span<const uint32_t> packet) const noexcept;
  [[nodiscard]] HW::ComputeShaderInfo ConsumerRegisters(HW::ComputeShaderInfo producer) const noexcept;
 };
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus SnapshotGuestPacket(uint32_t offset_dw,std::vector<uint32_t>& out) const;
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus SnapshotGuestPacketCurrent(uint32_t offset_dw,std::vector<uint32_t>& out) const;
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus SnapshotGuestPacketDirect(uint32_t offset_dw,std::vector<uint32_t>& out) const;
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus CheckGpuCodeRequest(uint64_t submit,std::span<const uint32_t> packet,std::chrono::steady_clock::time_point now);
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus PrepareGpuCodeRequest(uint64_t submit,std::span<const uint32_t> packet,std::chrono::steady_clock::time_point now,GpuCodeRequest& request,std::chrono::steady_clock::time_point& deadline,bool draw=false);
 [[nodiscard]] bool SuspendIndirectComputeGroupForRetry(LibKernel::Memory::DirectCpuStatus status,const char* site,std::chrono::steady_clock::time_point now) noexcept;
 void FinishDrawCodeCapture(uint64_t submit) noexcept;
 [[nodiscard]] std::chrono::steady_clock::time_point BeginGpuCodePreparation(uint64_t submit,std::chrono::steady_clock::time_point now,bool draw=false) noexcept;
 void RecordGpuCodeSuspension(const char* stage,std::optional<LibKernel::Memory::DirectCpuStatus> status={},const char* site=nullptr,std::chrono::steady_clock::time_point now=std::chrono::steady_clock::now()) noexcept;
 void RecordDrawSrtRetry(const LibKernel::Memory::GpuCodeRefusal& refusal,LibKernel::Memory::DirectCpuStatus status,uint64_t hash,std::chrono::steady_clock::time_point now) noexcept;
 void FinishGpuCodeRequest() noexcept { m_gpu_code_pending.reset(); }
 [[nodiscard]] bool GpuCodeRequestPending() const noexcept { return m_gpu_code_pending.has_value(); }
 [[nodiscard]] bool NoteGpuCodeRecapture(unsigned limit) noexcept {
  if(!m_gpu_code_pending) return true;
  const auto count=++m_gpu_code_pending->recaptures;
  PerfStats::Add(PerfStats::Counter::ResidentRecaptures,1);PerfStats::Max(PerfStats::Counter::ResidentRecaptureMax,count);
  return count<=limit;
 }
 // KYTY_BIND_PROF: records the cause of the recapture just counted and prints GPU_CODE_RECAPTURE (bounded, always on a refusal).
 void TraceGpuCodeRecapture(uint8_t state,bool stale,bool refused) noexcept;
 void NoteGpuCodeDeferredYield(uint64_t address,uint64_t size,bool published,const char* cause) noexcept;
 // Counts one resident suspension of the request; false once it has passed both its count and its window,
 // measured from its first suspension. Nothing resets them before the request ends.
 [[nodiscard]] bool NoteResidentSuspension(unsigned limit,std::chrono::steady_clock::duration window,std::chrono::steady_clock::time_point now) noexcept {
  if(!m_gpu_code_pending) return true;
  auto& pending=*m_gpu_code_pending;
  if(pending.resident_suspensions++==0) pending.resident_suspended_since=now;
  PerfStats::Max(PerfStats::Counter::ResidentSuspensionMax,pending.resident_suspensions);
  return pending.resident_suspensions<=limit || now-pending.resident_suspended_since<=window;
 }
#if defined(KYTY_FEX_TEST_HOOKS)
 [[nodiscard]] std::optional<GuestComputeContinuation> ComputeContinuationForTest(uint32_t offset) const { return SnapshotComputeContinuation(offset); }
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus ConsumePrefixNopForTest();
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus ProbePm4PrefixForTest(uint64_t submit,bool retire,bool& acquired);
 [[nodiscard]] bool HasScalarPendingForTest() const { return m_scalar_pending.has_value(); }
 [[nodiscard]] std::chrono::steady_clock::time_point ScalarPendingDeadlineForTest() const { return m_scalar_pending ? m_scalar_pending->deadline : std::chrono::steady_clock::time_point{}; }
 struct RetryStateForTest { uint64_t root; size_t depth; uint32_t offset; bool suspended,progress; };
 void InitRetryForTest(uint32_t offset,bool progress) { m_buffer_stack={{GuestRootCommands(),offset}}; m_suspended=false; m_made_progress=progress; }
 [[nodiscard]] RetryStateForTest RetryState() const { return {GuestRootAddress(),m_buffer_stack.size(),m_buffer_stack.empty() ? 0 : m_buffer_stack.back().offset_dw,m_suspended,m_made_progress}; }
 bool SuspendForRetryForTest(LibKernel::Memory::DirectCpuStatus status) { return SuspendForRetry(status); }
#endif
	[[nodiscard]] bool MadeProgress() const noexcept { return m_made_progress; }
	// Stopped at a packet boundary to let queued compute work run first.
	[[nodiscard]] bool Yielded() const noexcept { return m_yielded; }
	// The unprocessed rest of each buffer (indirect buffers pushed), innermost first.
	[[nodiscard]] std::vector<std::span<const uint32_t>> RemainingBuffers() const {
		std::vector<std::span<const uint32_t>> rest;
		for (auto it = m_buffer_stack.rbegin(); it != m_buffer_stack.rend(); ++it) {
			rest.push_back(it->commands.subspan(it->offset_dw));
		}
		return rest;
	}

private:
	friend class CommandProcessor;
	friend class GuestGpu;
#if defined(KYTY_FEX_TEST_HOOKS)
 friend void ::GuestFixtures::WatchLoadTextureRendererContracts();
#endif
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus CopyGuestPm4Words(uint32_t offset,std::span<uint32_t> out) const;
 void LogGuestRefusalInventory(std::span<const uint32_t> refused,bool graphics,bool pushed) const noexcept;
 [[nodiscard]] std::optional<GuestComputeContinuation> SnapshotComputeContinuation(uint32_t dispatch_offset, const char** global_refusal = nullptr) const;
 [[nodiscard]] bool SuspendForRetry(LibKernel::Memory::DirectCpuStatus status) noexcept;
 struct ComputeContinuationProbe {
  GuestComputeContinuation packets;
  uint32_t producer_offset, next_offset;
  HW::ComputeShaderInfo registers;
  std::shared_ptr<const ComputeCpuSnapshot> consumer;
  std::shared_ptr<ComputeContinuationProbe> successor;
  bool overwrite_borrowed=false;
  std::shared_ptr<const ComputeCodeSnapshot> code_for_projection;
 };
 std::optional<ComputeContinuationProbe> m_compute_continuation_probe;
 struct IndirectComputeStage {
  uint64_t table,args;
 };
 struct IndirectComputeGroup {
  static constexpr uint32_t Stride=32;
  static constexpr uint32_t RegisterOffset=3, RegisterWords=5;
  uint32_t offset;
  std::array<uint32_t,2*Stride+4> words;
  std::array<IndirectComputeStage,2> tail;
  std::optional<LibKernel::Memory::DirectCpuLease> register_packet;
  [[nodiscard]] bool MatchesPacket(uint32_t cursor,std::span<const uint32_t> packet) const noexcept;
 };
 [[nodiscard]] bool SnapshotIndirectComputeGroup(uint32_t offset,IndirectComputeGroup& group,LibKernel::Memory::DirectCpuStatus* copied=nullptr) const;
 void RetainIndirectComputeRegisterPacket(IndirectComputeGroup& group) const;
 [[nodiscard]] bool ReadRetainedIndirectComputeRegisterPacket(uint32_t offset,std::vector<uint32_t>& out);
 void AbandonIndirectComputeGroup(const char* phase,LibKernel::Memory::DirectCpuStatus status={},const char* site=nullptr) noexcept;
 std::optional<IndirectComputeGroup> m_indirect_compute_group;
 struct ScalarPending {
  uint64_t domain=0,submit=0,root=0,address=0,generation=0;
  const LibKernel::Memory::DirectPm4ReadLease* owner=nullptr;
  const uint32_t* canonical=nullptr;
  uint32_t root_words=0,offset=0,count=0,width=0;
  std::array<uint32_t,4+LibKernel::Memory::DirectPm4BlockWriteDwords> packet{}; // a scalar packet, or a WRITE_DATA block
  std::chrono::steady_clock::time_point deadline;
  bool generation_bound=false;
 };
 std::optional<ScalarPending> m_scalar_pending;
 struct DrawSuspension {
  const char* stage=nullptr;
  std::optional<LibKernel::Memory::DirectCpuStatus> status;
  const char* site=nullptr;
  std::optional<int64_t> remaining_us;
 };
 struct GpuCodePending {
  uint64_t domain;
  const LibKernel::Memory::DirectPm4ReadLease* owner;
  const uint32_t* canonical;
  GpuCodeRequest request;
  std::chrono::steady_clock::time_point deadline;
  bool preparing=false;
  bool indirect_group_retried=false;
  unsigned successful_captures=0;
  unsigned recaptures=0;
  // KYTY_BIND_PROF: this request's recapture causes (TraceGpuCodeRecapture): restarts by cancellation state, stale restarts,
  // suspensions on a deferred or locked native yield, deferred spans the admission published or refused, the last one.
  std::array<uint16_t,128> recapture_states{};
  unsigned recapture_stale=0,yield_deferred=0,yield_locked=0,deferred_published=0,deferred_refused=0;
  uint64_t deferred_address=0,deferred_size=0;
  const char* deferred_cause=nullptr;
  std::chrono::steady_clock::time_point first_recapture{};
  std::chrono::steady_clock::time_point resident_suspended_since{};
  unsigned resident_suspensions=0;
  DrawSuspension last_suspension{};
  LibKernel::Memory::GpuCodeRefusal first_srt_epoch{},last_srt_epoch{};
  std::chrono::steady_clock::time_point last_srt_yield{};
  LibKernel::Memory::DirectCpuStatus last_srt_status{};
  const char* last_srt_site=nullptr;
  uint64_t last_srt_hash=0;
  unsigned srt_yields=0;
  // Since the last packet_copy suspension: slices refused by either slice filter, whose holder is by construction another
  // queue (GpuCodeSliceAllowed), and the slot holder at that suspension (1 this queue, 0 another, -1 none, -2 none seen).
  unsigned slice_refusals=0;
  int packet_copy_holder=-2;
 };
 std::optional<GpuCodePending> m_gpu_code_pending;
 PerfStats::CpWaitReason m_wait_reason;
 bool m_waiting_for_memory_operation = false;
 // The last suspension was refused on the memory operation mutex (G) or the VirtualRanges code
 // mutex; arms the CP wake only, unlike m_waiting_for_memory_operation, which also drives compute parking.
 bool m_memory_wake = false;
 // First CoherenceUnavailable of this WAIT_REG_MEM read in a row (epoch: none): the wait suspends for 10 s at most.
 std::chrono::steady_clock::time_point m_scalar_read_refused_since{};
 struct IndirectDrawPending {
  uint64_t submit;
  uint32_t offset;
  std::array<uint32_t,5> packet;
  std::chrono::steady_clock::time_point deadline;
  std::optional<DrawIndexArgs> draw;
  std::optional<DrawAutoArgs> auto_draw;
  LibKernel::Memory::GpuCodeRefusal first_epoch_busy{},last_epoch_busy{};
  unsigned read_attempts=0;
 };
 std::optional<IndirectDrawPending> m_indirect_draw_pending;
 struct DirectWritePending {
  uint64_t submit,root,domain;
  uint32_t offset,size;
  std::vector<uint32_t> packet;
  std::chrono::steady_clock::time_point deadline;
  // First qualified destination: a resumed packet never publishes to another physical page.
  std::optional<uint64_t> physical{};
  LibKernel::Memory::GpuCodeRefusal last_retry{};
 };
 std::optional<DirectWritePending> m_direct_write_pending;
 [[nodiscard]] bool DirectWriteIdentity(uint64_t submit,std::span<const uint32_t> packet,bool copied) const;
 [[nodiscard]] bool ScalarIdentity(uint64_t submit,std::span<const uint32_t> packet={}) const;
 // block (passed by no caller): a WRITE_DATA of several dwords is admitted too.
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus AcquirePm4Prefix(uint64_t submit,std::span<const uint32_t> packet,LibKernel::Memory::DirectPm4Write& transaction,bool block=false);
 // DirectGuestBits bit 128: called once the prefix transaction is acquired, which stays alive as the lease of the bytes,
 // with its destination and whether those bytes cover a word of this root the CP can still read (the current packet or after
 // it) or an already consumed one; true: the scalar was stored, nothing else is done.
 using PrefixDirect=std::function<bool(const LibKernel::Memory::DirectCpuLease& destination,bool live_words,bool consumed_words)>;
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus WritePm4Prefix(uint64_t submit,std::span<const uint32_t> packet,bool* acquired=nullptr,const Buffer* gds=nullptr,std::optional<uint64_t>* shared_write_data=nullptr,const PrefixDirect* direct=nullptr,RefClockWrite* clock=nullptr);
 [[nodiscard]] bool ConsumeGuestZeroNop(std::span<const uint32_t> packet);
 std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> m_root_owner;

	struct BufferCursor {
		std::span<const uint32_t> commands;
		uint32_t                  offset_dw = 0;
		std::shared_ptr<const void> identity_pm4; // LibKernel::Memory::RetainIdentityPm4, taken before the first read
	};

	std::vector<BufferCursor> m_buffer_stack;
	std::span<const uint32_t> m_next_buffer;
	std::shared_ptr<const void> m_next_identity_pm4; // m_next_buffer's registration (ProcessIndirectBuffer), moved into its cursor
	bool                      m_chain         = false;
	bool                      m_suspended     = false;
	bool                      m_made_progress = false;
	bool                      m_yielded       = false;
};

class CommandProcessor {
public:
	CommandProcessor(RenderContext& renderer, int interrupt_event_id)
	    : m_renderer(renderer), m_interrupt_event_id(interrupt_event_id) {}
	~CommandProcessor() = default;

	KYTY_CLASS_NO_COPY(CommandProcessor);

	bool GpuCodeSliceAllowed() {
		const auto* consumer=GetScheduler().GpuCodeConsumer();
		return !consumer || consumer==m_gpu_code_selection.get();
	}
	void Reset();
	void SetSubmitId(uint64_t submit_id) { m_submit_id = submit_id; }
	void SetGuestGdsOaRegister(uint32_t offset, uint32_t value);
	void ResetQueue(uint32_t op);
	void ApplyContextStateOperation(ContextStateOperation operation);

	void            BufferInit();
	void            BufferFlush(std::source_location origin = std::source_location::current(), bool reuse_retired_queue = false);
	void            BufferWait();
	HW::Context&    GetCtx() { return m_ctx; }
	HW::UserConfig& GetUcfg() { return m_ucfg; }
	HW::Shader&     GetShCtx() { return m_sh_ctx; }
	// GPU capture: the state later submissions inherit, as raw bytes of this build's layout;
	// RestoreState rejects another size (a capture from a build with another layout).
	[[nodiscard]] std::vector<uint8_t> SaveState() const;
	bool                               RestoreState(std::span<const uint8_t> bytes);

	void SetIndexType(uint32_t index_type_and_size);
	void SetIndexBaseAddress(uint64_t index_base_addr);
	void SetIndexBufferSize(uint32_t index_buffer_size);
	void SetDrawIndirectArgsBaseAddress(uint64_t draw_indirect_args_base_addr);
	void SetDispatchIndirectArgsBaseAddress(uint64_t dispatch_indirect_args_base_addr);
	[[nodiscard]] uint64_t GetDispatchIndirectArgsBaseAddress() const {
		return m_dispatch_indirect_args_base_addr;
	}
	void SetNumInstances(uint32_t num_instances);
	void DrawIndex(DrawIndexArgs args);
	void DrawIndexOffset(uint32_t index_offset, uint32_t index_count);
	void DrawIndexAuto(DrawAutoArgs args);
	void DrawIndirectMulti(uint32_t data_offset, uint32_t max_count_or_count,
	                       const volatile uint32_t* count_addr, uint32_t stride_in_bytes,
	                       IndirectDrawRegisters registers, uint32_t draw_initiator, bool indexed);
	void ReleaseMem(uint32_t data_sel, uint32_t interrupt_selector, void* address, uint64_t data,
	                uint32_t interrupt_context_id, bool gl2_writeback, bool guest_packet = false, bool follows_clock = false);
	void WriteBackImages();
	void Flip(int handle, int index, int flip_mode, int64_t flip_arg);
	void PrepareCpuFlip(uint64_t request_id);
	void DispatchDirect(uint32_t thread_group_x, uint32_t thread_group_y, uint32_t thread_group_z,
	                    uint32_t mode);
	void DispatchIndirect(uint64_t args_addr, uint32_t mode);
	void WaitFlipDone(const uint64_t* label);
	void WaitGuestFlipDone(uint32_t handle, uint32_t index);
	void ProcessPssr(const Pssr::Request& request);
	void TriggerEvent(uint32_t event_type, uint32_t event_index, uint64_t event_address = 0);

	void WaitForRewind(bool valid);

	template <typename T>
	void WaitRegMem(uint32_t func, const T* addr, T ref, T mask, uint32_t wait_op);
	void MemSemaphore(uint64_t* counter, bool signal, bool write);
	void WriteData(uint64_t dst, const uint32_t* src, uint32_t dw_num, uint32_t write_control);
	void WriteReferenceClock(uint64_t dst_address, uint32_t num_bytes);
	void GetLodStats(volatile uint32_t* dst, uint32_t size, bool reset);
	void DmaData(uint8_t dst_sel, uint64_t dst_address_or_offset, uint8_t src_sel,
	             uint64_t src_address_or_offset_or_immediate, uint32_t num_bytes);
	void SetPredication(uint32_t condition, uint32_t op, uint32_t wait_op,
	                    const volatile void* address);
	[[nodiscard]] bool ShouldSkipPredicatedPackets() const { return m_predicate_skip; }

	Pm4ProcessResult Process(Pm4Execution& execution, std::span<const uint32_t> commands);
	void             ProcessIndirectBuffer(std::span<const uint32_t> commands, bool chain);

	[[nodiscard]] bool IsAsyncComputeQueue() const { return m_interrupt_event_id >= 0x20; }
	// Waits that passed only on the label their own queue had written (see m_label_write).
	[[nodiscard]] static uint64_t OwnLabelPasses() noexcept;

#if defined(KYTY_FEX_TEST_HOOKS)
 static bool SuspendPm4ForTest(Pm4Execution& execution,LibKernel::Memory::DirectCpuStatus status);
#endif

private:
	[[nodiscard]] bool StartGuestIndirectComputeGroup(Pm4Execution& execution,const std::array<uint32_t,3>& groups,uint32_t mode,const std::shared_ptr<const ComputeCodeSnapshot>& code,std::chrono::steady_clock::time_point deadline);
	std::shared_ptr<GpuCodeSelection> m_gpu_code_selection;
	std::shared_ptr<const ComputeCodeSnapshot> m_last_direct_compute_code;
	// FlipGcPolicy: the GPU thread may age the caches at this flip.
	void NoteFlipForGc();
	void WriteEopLabel(void* dst, const void* data, uint64_t size);
	void RememberLabelWrite(uint64_t address, const void* value, uint64_t size);
	void ReleaseMemAtGpu(uint32_t data_sel, bool interrupt, void* address, uint64_t data,
	                     uint32_t interrupt_context_id, uint32_t clock_size = sizeof(uint64_t));
	void ProcessPm4(Pm4Execution& execution);
	// Deferred=true only when a tick was deferred before this slice; the other loop has no probe.
	void ProcessPm4Loop(Pm4Execution& execution);
	void DrawGuestIndirect(Pm4Execution& execution, std::span<const uint32_t,5> packet);
	void WriteGuestDirectPacket(uint64_t src,uint64_t dst,uint32_t size,uint64_t occlusion_value=0,std::optional<uint64_t> physical={});
	void FillGuestGds(uint64_t offset,uint32_t size,uint32_t value,bool blocking,std::chrono::steady_clock::time_point deadline=std::chrono::steady_clock::time_point::max());
	void SuspendPm4();
	void                CountDraw();
	static bool SuspendPm4(LibKernel::Memory::DirectCpuStatus status);
	uint32_t            NumInstances();
	const void*         IndexAddress(uint32_t first_index) const;
	CommandScheduler&   GetScheduler() const { return m_renderer.GetCommandScheduler(); }
	CommandBuffer&      CurrentBuffer() { return GetScheduler().Current(); }
	// Direct draws: with KYTY_CP_PIPELINE the back thread may be switching the command buffer.
	CommandBuffer&      DrawBuffer();

	RenderContext& m_renderer;
	HW::Context    m_ctx;
	std::optional<HW::Context> m_saved_ctx;
	HW::UserConfig m_ucfg;
	HW::Shader     m_sh_ctx;
	uint32_t       m_index_type_and_size              = 0;
	uint32_t       m_index_buffer_size                = 0;
	uint64_t       m_index_base_addr                  = 0;
	uint64_t       m_draw_indirect_args_base_addr     = 0;
	uint64_t       m_dispatch_indirect_args_base_addr = 0;
	// Native indirect draws leave an address; biased indirect draws keep the captured count.
	uint32_t m_num_instances      = 1;
	uint64_t m_num_instances_addr = 0;

	uint64_t       m_submit_id = 0;
	HW::GdsOaState m_guest_gds_oa;
	const int      m_interrupt_event_id;
	const uint32_t m_flush_draws                 = Config::GetFlushDraws();
	uint32_t       m_draws                       = 0; // Since the buffer start or CountDraw's flush
	uint64_t       m_compute_seen                = 0;
	uint64_t       m_synthetic_occlusion_counter = 0;
	bool           m_predicate_skip              = false;
	// The label this queue wrote last, for a wait on it that follows: another agent may already have
	// reset the memory, which the real queue would not have seen. Kept only over packets that order
	// the queue with nobody else.
	struct LabelWrite {
		uint64_t address = 0;
		uint64_t size    = 0;
		uint64_t value   = 0;
	};
	LabelWrite m_label_write;
};

} // namespace Libs::Graphics

#endif // GRAPHICS_GUEST_GPU_COMMAND_PROCESSOR_COMMAND_PROCESSOR_H
