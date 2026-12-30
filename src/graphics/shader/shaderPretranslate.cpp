#include "graphics/shader/shaderPretranslate.h"

#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/pipeline/asyncPipelinePolicy.h"
#include "graphics/shader/recompiler/frontend/decode/ShaderDecoder.h"
#include "graphics/shader/recompiler/ir/ProgramPack.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/shaderCompiler.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <xxhash.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef min
#undef max
#elif defined(__APPLE__)
#include <pthread/qos.h>
#endif

namespace Libs::Graphics::ShaderPretranslate {

namespace {

uint32_t EnvU32(const char* name, uint32_t fallback) {
	const char* value = std::getenv(name);
	return value != nullptr && value[0] != '\0' ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10))
	                                             : fallback;
}

// A fatal check during a speculative translation retires its worker (Common::SetFatalRetiresThread);
// after this many, pretranslation stops.
constexpr uint32_t MaxRetiredWorkers = 8;

uint32_t PixelWorkerCount() {
	static const uint32_t count = std::min(EnvU32("KYTY_SHADER_PRETRANSLATE", 4), 16u);
	return count;
}

uint32_t WorkerCount() {
	static const uint32_t count =
	    PixelWorkerCount() != 0 || EnvU32("KYTY_TESS_PRETRANSLATE", 1) == 0 ? PixelWorkerCount() : 2u;
	return count;
}

enum class State { Queued, Running, Ready, Dropped };

struct Job {
	uint64_t              hash  = 0;
	uint64_t              id    = 0; // XXH3 of the key words, seeded by the code hash
	uint64_t              order = 0; // registration order (eviction: oldest first)
	std::vector<uint32_t> key;
	std::vector<uint32_t> code;
	ShaderPixelInputInfo  info {};
	uint32_t              user_data_count = 0;
	State                 state           = State::Queued;
	size_t                bytes           = 0;
	uint32_t              refills         = 0; // background translations of this key after a use
	ShaderRecompiler::TranslateResult result; // result.program is empty when packed
	ShaderRecompiler::IR::PackedProgram packed;
	// KYTY_PS_PREP_ASYNC: the plan of a key's first translation (its program entry is new), and whether the
	// program writes memory.
	std::optional<ShaderRecompiler::IR::ResourcePlan> plan;
	size_t                                            plan_bytes = 0; // what `plan` counts in `bytes`
	bool                                              writes = true;
	// KYTY_TESS_PRETRANSLATE jobs (LS, HS or DS) and KYTY_VS_PRETRANSLATE ones (VS): the draw thread's inputs, copied.
	struct Tess {
		ShaderVertexInputInfo            vertex;
		ShaderRecompiler::CompileOptions options;
		std::vector<uint32_t>            user_data;
		uint64_t                         frame = 0; // guest frame it was queued in (skip cap)
	};
	std::unique_ptr<Tess> tess;
	// RunFirst jobs: not translations, never in Pool::jobs.
	std::function<void()> run;
	std::function<void()> run_failed;
};

struct Stats {
	std::atomic<uint64_t> registered {0}, unpredicted {0}, duplicates {0}, translated {0}, calls {0}, abandoned {0},
	    taken {0}, waited {0}, wait_us {0}, absent {0}, absent_registered {0}, absent_dropped {0}, key_mismatch {0},
	    queued_at_use {0}, remembered {0},
	    code_changed {0}, evicted {0}, refills {0}, worker_us {0}, verified {0}, verify_diffs {0}, packed {0},
	    unpacked_bytes {0}, packed_bytes {0}, pack_us {0}, unpack_us {0};
	// KYTY_PS_PREP_ASYNC: plans extracted by workers, taken with the program, takes left packed, verify.
	std::atomic<uint64_t> plans {0}, plan_us {0}, plans_taken {0}, lazy_taken {0}, plan_verified {0}, plan_diffs {0},
	    plans_dropped {0}, plans_skipped {0};
	// KYTY_TESS_PRETRANSLATE: TakeTess outcomes; `tess_writes`: taken stages that write memory.
	std::atomic<uint64_t> tess_queued {0}, tess_pending {0}, tess_taken {0}, tess_inline {0}, tess_writes {0},
	    tess_waited {0}, tess_wait_us {0};
	// KYTY_VS_PRETRANSLATE: the same for vertex programs, the draws the skip rules kept, by reason
	// (VsBlock), and the programs that write memory although their scan said not.
	std::atomic<uint64_t> vs_queued {0}, vs_pending {0}, vs_taken {0}, vs_inline {0}, vs_waited {0}, vs_wait_us {0},
	    vs_block_rules {0}, vs_block_writes {0}, vs_block_targets {0}, vs_scan_missed {0};
};

struct Pool {
	std::mutex                                     mutex;
	std::condition_variable                        work;
	std::condition_variable                        done;
	std::unordered_map<uint64_t, std::shared_ptr<Job>> jobs;
	std::deque<std::shared_ptr<Job>>               queue;
	std::map<uint64_t, std::shared_ptr<Job>>       ready; // by order
	std::unordered_set<uint64_t>                   hashes; // predicted registrations
	std::unordered_set<uint64_t>                   ids;    // every job id ever queued
	size_t                                         ready_bytes = 0;
	uint64_t                                       next_order  = 0;
	uint32_t                                       live_workers = 0;
	uint32_t                                       retired      = 0;
	bool                                           stopped      = false; // too many retired workers
	size_t                                         ready_peak  = 0;
	size_t                                         plan_bytes  = 0; // what the ready jobs' plans count
	std::atomic<bool>                              full {false};    // the last insertion went over budget
	const size_t   budget = static_cast<size_t>(EnvU32("KYTY_SHADER_PRETRANSLATE_MB", 1024)) << 20u;
	const uint32_t refill = EnvU32("KYTY_SHADER_PRETRANSLATE_REFILL", 1);
	const bool     pack   = EnvU32("KYTY_SHADER_PRETRANSLATE_PACK", 1) != 0;
	const bool     prep   = EnvU32("KYTY_PS_PREP_ASYNC", 1) != 0;
	Stats        stats;
};

Pool& GetPool() {
	static auto* pool = new Pool; // never destroyed: workers may still run at exit
	return *pool;
}

void LowerThreadPriority() {
#if defined(_WIN32)
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#elif defined(__APPLE__)
	pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
}

// For a job whose draw is skipped meanwhile.
void RaiseThreadPriority() {
#if defined(_WIN32)
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
#elif defined(__APPLE__)
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
}

size_t EstimateBytes(const ShaderRecompiler::TranslateResult& result) {
	const auto& program = result.program;
	size_t      insts   = program.value_storage.size();
	for (const auto* block: program.blocks) {
		insts += block->Instructions().size();
	}
	return program.blocks.size() * sizeof(ShaderRecompiler::IR::Block) +
	       insts * (sizeof(ShaderRecompiler::IR::Inst) + 64u) + result.decoded_dump.size() +
	       result.cfg_dump.size() + 4096u;
}

// Same options as the GPU thread for a pixel program without calls (ProgramCache::Get): only the
// translation inputs matter here, the emission options are the GPU thread's. False: the program has
// calls, linked per draw.
bool TranslateJob(const Job& job, ShaderRecompiler::TranslateResult* out) {
	if (job.tess != nullptr) {
		// What ProgramCache::Get does for a new LS, HS, DS or VS program without calls.
		auto options              = job.tess->options;
		options.input_info.vertex = &job.tess->vertex;
		options.user_data         = job.tess->user_data;
		auto source               = ShaderRecompiler::PrepareShaderSource(job.code, options);
		if (source.decoded.has_swap_pc) {
			return false;
		}
		*out = ShaderRecompiler::TranslateProgram(source.decoded, options);
		return true;
	}
	std::array<uint32_t, HW::UserSgprInfo::SGPRS_MAX> user_data {};
	ShaderRecompiler::CompileOptions options {.wave_size = job.info.wave_size};
	options.stage             = ShaderType::Pixel;
	options.user_data_base    = 0;
	options.shader_hash       = job.hash;
	options.user_data         = std::span<const uint32_t>(user_data).first(job.user_data_count);
	options.input_info.pixel  = &job.info;
	options.dump_ir           = Config::GetShaderLogDirection() != Config::LogDirection::Silent;
	options.early_dump        = options.dump_ir;
	options.emit_debug_info   = Config::GraphicsDebugDumpEnabled();
	options.dump_label        = "ShaderPretranslate PS";
	// What PrepareShaderSource does for a pixel shader without calls. Calls are linked per draw
	// (ShaderSource refresh) and only supported in compute shaders: leave them to the GPU thread.
	ShaderRecompiler::Decoder::Program decoded;
	ShaderRecompiler::Decoder::DecodeProgram(job.code, decoded, true);
	if (decoded.has_swap_pc) {
		return false;
	}
	*out = ShaderRecompiler::TranslateProgram(decoded, options);
	return true;
}

// Pool lock held.
void DropReady(Pool& pool, const std::shared_ptr<Job>& job) {
	pool.ready.erase(job->order);
	pool.ready_bytes -= job->bytes;
	pool.plan_bytes -= job->plan_bytes;
	job->plan_bytes = 0;
	job->state = State::Dropped;
	if (auto it = pool.jobs.find(job->id); it != pool.jobs.end() && it->second == job) {
		pool.jobs.erase(it);
	}
}

void WorkerMain();

// Pool lock held.
void StartWorker(Pool& pool) {
	pool.live_workers++;
	std::thread(WorkerMain).detach();
}

// The job the calling worker translates.
thread_local Job* t_job = nullptr;

// A fatal check fired while this worker translated `t_job` speculatively: drop the shader and
// replace the worker, which blocks forever when this returns (nothing it holds is touched again).
void OnWorkerRetired(std::string_view report) {
	auto&       pool = GetPool();
	auto*       job  = t_job;
	std::string line(report);
	std::ranges::replace(line, '\n', ' ');
	bool stopped = false;
	std::vector<std::function<void()>> failed;
	{
		std::scoped_lock lock(pool.mutex);
		pool.stats.abandoned++;
		job->state = State::Dropped;
		if (job->run_failed) {
			failed.push_back(std::move(job->run_failed));
		} else if (auto it = pool.jobs.find(job->id); it != pool.jobs.end() && it->second.get() == job) {
			pool.jobs.erase(it);
		}
		pool.live_workers--;
		if (++pool.retired >= MaxRetiredWorkers) {
			pool.stopped = true;
			for (auto& queued: pool.queue) {
				queued->state = State::Dropped;
				if (queued->run_failed) failed.push_back(std::move(queued->run_failed));
			}
		} else if (!pool.queue.empty()) {
			StartWorker(pool);
		}
		stopped = pool.stopped;
	}
	pool.done.notify_all();
	for (auto& fail: failed) {
		fail();
	}
	std::printf("PERF pretranslate: PS %016" PRIx64 " dropped, its worker is retired (%s): %s\n",
	            job->hash, stopped ? "pretranslation stopped" : "replaced", line.c_str());
}

void WorkerMain() {
	LowerThreadPriority();
	auto& pool = GetPool();
	for (;;) {
		std::shared_ptr<Job> job;
		{
			std::unique_lock lock(pool.mutex);
			pool.work.wait(lock, [&] { return !pool.queue.empty(); });
			job = std::move(pool.queue.front());
			pool.queue.pop_front();
			if (job->state != State::Queued) {
				continue; // taken over by the GPU thread
			}
			job->state = State::Running;
		}
		if (job->run) {
			RaiseThreadPriority();
			t_job = job.get();
			Common::SetFatalRetiresThread(OnWorkerRetired);
			job->run();
			Common::SetFatalRetiresThread(nullptr);
			t_job = nullptr;
			LowerThreadPriority();
			std::scoped_lock lock(pool.mutex);
			job->state = State::Dropped;
			continue;
		}
		const auto begin  = PerfStats::SteadyUs();
		auto       result = std::make_unique<ShaderRecompiler::TranslateResult>();
		t_job             = job.get();
		if (job->tess != nullptr) {
			RaiseThreadPriority(); // its draw is skipped meanwhile
		}
		Common::SetFatalRetiresThread(OnWorkerRetired);
		const bool ok = TranslateJob(*job, result.get());
		std::optional<ShaderRecompiler::IR::ResourcePlan> plan;
		bool                                              writes = true;
		if (ok && job->tess == nullptr && pool.prep) {
			writes = ProgramWritesAnything(result->program);
			const auto plans_taken = pool.stats.plans_taken.load(); // before `plans`: never above it
			if (!PsPrepExtractPlan(job->refills == 0, pool.full.load(std::memory_order_relaxed), pool.stats.plans.load(),
			                       plans_taken, pool.stats.taken.load())) {
				pool.stats.plans_skipped += job->refills == 0 ? 1 : 0;
			} else {
				const auto plan_begin = PerfStats::SteadyUs();
				plan = ShaderRecompiler::IR::ExtractResourcePlan(result->program);
				pool.stats.plans++;
				pool.stats.plan_us += PerfStats::SteadyUs() - plan_begin;
			}
		}
		Common::SetFatalRetiresThread(nullptr);
		t_job         = nullptr;
		if (job->tess != nullptr) {
			LowerThreadPriority();
		}
		const auto us = PerfStats::SteadyUs() - begin;
		pool.stats.worker_us += us;
		size_t bytes = ok ? EstimateBytes(*result) : 0;
		size_t insts = 0, blocks = 0;
		if (ok && PerfStats::CompileLogEnabled()) {
			insts  = result->program.value_storage.size();
			blocks = result->program.blocks.size();
			for (const auto* block: result->program.blocks) {
				insts += block->Instructions().size();
			}
		}
		ShaderRecompiler::IR::PackedProgram packed;
		uint64_t                            pack_us = 0;
		if (ok && pool.pack) {
			const auto pack_begin = PerfStats::SteadyUs();
			if (packed.Pack(result->program)) {
				pool.stats.packed++;
				pool.stats.unpacked_bytes += bytes;
				bytes = packed.Bytes();
				pool.stats.packed_bytes += bytes;
			}
			pack_us = PerfStats::SteadyUs() - pack_begin;
			pool.stats.pack_us += pack_us;
		}
		if (ok && PerfStats::CompileLogEnabled()) {
			// T time hash job_id worker_us blocks insts kept_bytes pack_us packed
			PerfStats::CompileLogLine("T %" PRIu64 " %016" PRIx64 " %016" PRIx64 " %" PRIu64 " %zu %zu %zu %" PRIu64 " %d",
			                          begin, job->hash, job->id, us, blocks, insts, bytes, pack_us,
			                          packed.Packed() ? 1 : 0);
		}
		{
			std::scoped_lock lock(pool.mutex);
			if (ok) {
				job->result = std::move(*result);
				job->packed = std::move(packed);
				job->plan   = std::move(plan);
				job->writes = writes;
				// shortcut: a plan counts as its retained values only (no descriptor vectors, no walker code); once the
				// programs fill the budget no plan stays, but before that real memory exceeds the budget.
				job->plan_bytes = job->plan ? sizeof(ShaderRecompiler::IR::ResourcePlan) +
				                                  job->plan->value_storage.size() * (sizeof(ShaderRecompiler::IR::Inst) + 64u)
				                            : 0;
				job->bytes  = bytes + job->plan_bytes + job->code.size() * sizeof(uint32_t) + sizeof(Job);
				job->state  = State::Ready;
				pool.ready.emplace(job->order, job);
				pool.ready_bytes += job->bytes;
				pool.plan_bytes += job->plan_bytes;
				pool.ready_peak = std::max(pool.ready_peak, pool.ready_bytes);
				pool.stats.translated++;
				// Full: the programs alone go over budget (a ready program is evicted), not just the plans.
				pool.full.store(pool.ready_bytes - pool.plan_bytes > pool.budget, std::memory_order_relaxed);
				auto planned = pool.ready.begin(); // no job before it holds a plan
				for (auto step = PretranslateBudgetStep(pool.ready_bytes, pool.plan_bytes, pool.budget);
				     step != PretranslateOverBudget::None && !pool.ready.empty();
				     step = PretranslateBudgetStep(pool.ready_bytes, pool.plan_bytes, pool.budget)) {
					if (step == PretranslateOverBudget::DropPlan) {
						// plan_bytes != 0: a ready job at or after `planned` holds a plan.
						while (planned->second->plan_bytes == 0) {
							++planned;
						}
						auto& held = *planned->second;
						held.plan.reset();
						held.bytes -= held.plan_bytes;
						pool.ready_bytes -= held.plan_bytes;
						pool.plan_bytes -= held.plan_bytes;
						held.plan_bytes = 0;
						pool.stats.plans_dropped++;
						continue;
					}
					auto oldest = pool.ready.begin()->second;
					oldest->result = {};
					oldest->packed = {};
					oldest->plan.reset();
					DropReady(pool, oldest);
					pool.stats.evicted++;
				}
			} else {
				job->state = State::Dropped;
				if (auto it = pool.jobs.find(job->id); it != pool.jobs.end() && it->second == job) {
					pool.jobs.erase(it);
				}
				pool.stats.calls++;
			}
		}
		pool.done.notify_all();
	}
}

// Pool lock held. Tessellation jobs (a skipped draw waits for them) go ahead of the pixel ones, in
// draw order among themselves: LS, HS, DS of a draw, older draws first.
void Enqueue(Pool& pool, std::shared_ptr<Job> job) {
	if (pool.stopped) {
		return;
	}
	job->order = pool.next_order++;
	pool.ids.insert(job->id);
	pool.jobs[job->id] = job;
	if (job->tess != nullptr) {
		const auto last_tess = std::find_if(pool.queue.rbegin(), pool.queue.rend(),
		                                    [](const auto& queued) { return queued->tess != nullptr; });
		pool.queue.insert(last_tess.base(), std::move(job));
	} else {
		pool.queue.push_back(std::move(job));
	}
	if (pool.live_workers < WorkerCount()) {
		StartWorker(pool);
	}
	pool.work.notify_one();
}

} // namespace

bool Enabled() noexcept {
	return PixelWorkerCount() != 0;
}

bool TessEnabled() noexcept {
	static const bool enabled = EnvU32("KYTY_TESS_PRETRANSLATE", 1) != 0;
	return enabled;
}

bool VsEnabled() noexcept {
	static const bool enabled = Enabled() && EnvU32("KYTY_VS_PRETRANSLATE", 1) != 0;
	return enabled;
}

bool VerifyEnabled() noexcept {
	static const bool verify =
	    (Enabled() || TessEnabled()) && EnvU32("KYTY_SHADER_PRETRANSLATE_VERIFY", 0) != 0;
	return verify;
}

void OnShaderRegistered(uint64_t address, uint64_t hash, const ShaderMappedData& data) {
	if (!Enabled() || data.type != Prospero::ShaderBinaryType::kPs) {
		return;
	}
	auto& pool = GetPool();
	auto  job  = std::make_shared<Job>();
	if (!ShaderPredictPixelProgram(data, job->info, job->user_data_count)) {
		pool.stats.unpredicted++;
		return;
	}
	const auto words = data.code_size_bytes / sizeof(uint32_t);
	job->hash = hash;
	BuildStageTranslationKey(job->info, job->key);
	AppendProgramTranslationKey(job->key, ShaderType::Pixel, job->user_data_count, words, 0,
	                            job->info.wave_size, 0);
	job->id = XXH3_64bits_withSeed(job->key.data(), job->key.size() * sizeof(uint32_t), hash);
	const auto* code = reinterpret_cast<const uint32_t*>(address);
	job->code.assign(code, code + words);
	std::scoped_lock lock(pool.mutex);
	if (pool.jobs.contains(job->id)) {
		pool.stats.duplicates++;
		return;
	}
	pool.stats.registered++;
	pool.hashes.insert(hash);
	Enqueue(pool, std::move(job));
}

bool Take(uint64_t hash, std::span<const uint32_t> key, std::span<const uint32_t> code,
          ShaderRecompiler::TranslateResult& out, TakenPixel* lazy) {
	auto&      pool = GetPool();
	const auto id   = XXH3_64bits_withSeed(key.data(), key.size_bytes(), hash);
	std::unique_lock lock(pool.mutex);
	const auto it = pool.jobs.find(id);
	if (it == pool.jobs.end()) {
		pool.stats.absent++;
		if (pool.hashes.contains(hash)) {
			pool.stats.absent_registered++; // other translation key, or taken/evicted/failed
		}
		if (pool.ids.contains(id)) {
			pool.stats.absent_dropped++; // that key was queued: taken, evicted or failed since
		}
		return false;
	}
	auto job = it->second;
	if (job->hash != hash || !std::ranges::equal(job->key, key)) {
		pool.stats.key_mismatch++;
		return false;
	}
	if (job->state == State::Queued) {
		// Not started: the GPU thread translates it now; the worker skips the queue entry.
		job->state = State::Dropped;
		pool.jobs.erase(it);
		pool.stats.queued_at_use++;
		return false;
	}
	if (job->state == State::Running) {
		const auto begin = PerfStats::SteadyUs();
		pool.done.wait(lock, [&] { return job->state != State::Running; });
		pool.stats.waited++;
		pool.stats.wait_us += PerfStats::SteadyUs() - begin;
	}
	if (job->state != State::Ready) {
		return false;
	}
	if (!std::ranges::equal(job->code, code)) {
		pool.stats.code_changed++;
		job->result = {};
		job->packed = {};
		job->plan.reset();
		DropReady(pool, job);
		return false;
	}
	out         = std::move(job->result);
	auto packed = std::move(job->packed);
	auto plan   = std::move(job->plan);
	job->plan.reset();
	DropReady(pool, job);
	pool.stats.taken++;
	if (job->refills < pool.refill) {
		// Most used pixel programs need one more static state or resource permutation, few a third.
		auto again             = std::make_shared<Job>();
		again->hash            = job->hash;
		again->id              = job->id;
		again->key             = job->key;
		again->code            = job->code;
		again->info            = job->info;
		again->user_data_count = job->user_data_count;
		again->refills         = job->refills + 1;
		pool.stats.refills++;
		Enqueue(pool, std::move(again));
	}
	lock.unlock();
	if (lazy != nullptr && pool.prep) {
		pool.stats.lazy_taken++;
		pool.stats.plans_taken += plan ? 1 : 0;
		lazy->packed = std::move(packed);
		lazy->plan   = std::move(plan);
		lazy->writes = job->writes;
		return true;
	}
	Unpack(out, packed);
	return true;
}

bool PrepEnabled() noexcept {
	return Enabled() && GetPool().prep;
}

void Unpack(ShaderRecompiler::TranslateResult& out, ShaderRecompiler::IR::PackedProgram& packed) {
	if (!packed.Packed()) {
		return;
	}
	const auto begin = PerfStats::SteadyUs();
	out.program      = packed.Unpack();
	packed           = {};
	GetPool().stats.unpack_us += PerfStats::SteadyUs() - begin;
}

bool ProgramWritesAnything(const ShaderRecompiler::IR::Program& program) {
	const auto written = [](const auto& resource) { return resource.written || resource.atomic; };
	return program.has_address_writes || program.info.indirect_buffer_writes ||
	       std::ranges::any_of(program.info.buffers, written) || std::ranges::any_of(program.info.images, written);
}

void NotePlanVerify(bool equal) noexcept {
	auto& stats = GetPool().stats;
	stats.plan_verified++;
	stats.plan_diffs += equal ? 0 : 1;
}

void Remember(uint64_t hash, std::span<const uint32_t> key, std::span<const uint32_t> code,
              const ShaderPixelInputInfo& info, uint32_t user_data_count) {
	auto& pool = GetPool();
	if (pool.refill == 0) {
		return;
	}
	auto job             = std::make_shared<Job>();
	job->hash            = hash;
	job->id              = XXH3_64bits_withSeed(key.data(), key.size_bytes(), hash);
	job->key.assign(key.begin(), key.end());
	job->code.assign(code.begin(), code.end());
	job->info            = info;
	job->user_data_count = user_data_count;
	job->refills         = 1; // the GPU thread used this key once already
	std::scoped_lock lock(pool.mutex);
	if (pool.jobs.contains(job->id)) {
		return;
	}
	pool.stats.remembered++;
	Enqueue(pool, std::move(job));
}

TessPretranslateTake TakeTess(uint64_t hash, std::span<const uint32_t> key, std::span<const uint32_t> code,
                              const ShaderRecompiler::CompileOptions& options, const ShaderVertexInputInfo& info,
                              ShaderRecompiler::TranslateResult& out, bool peek, uint64_t frame, bool may_skip) {
	auto&            pool = GetPool();
	const bool       vs   = options.stage == ShaderType::Vertex;
	auto&            s    = pool.stats;
	const auto       id   = XXH3_64bits_withSeed(key.data(), key.size_bytes(), hash);
	std::unique_lock lock(pool.mutex);
	const auto       it    = pool.jobs.find(id);
	// Jobs left queued when pretranslation stopped are dropped but still listed.
	const bool       found = it != pool.jobs.end() && it->second->state != State::Dropped;
	const bool       held  = found && it->second->hash == hash && std::ranges::equal(it->second->key, key);
	const auto       job   = held ? it->second : nullptr;
	auto             take  = TessPretranslateDecide(held, held && job->state == State::Ready,
	                                                held && std::ranges::equal(job->code, code),
	                                                found || pool.ids.contains(id), pool.stopped,
	                                                held && job->tess != nullptr &&
	                                                    frame - job->tess->frame >= TESS_PRETRANSLATE_SKIP_FRAMES,
	                                                may_skip);
	if (peek) {
		take = TessPretranslatePeek(take);
		if (take != TessPretranslateTake::Queue) {
			return take; // nothing taken, dropped or counted
		}
	}
	switch (take) {
		case TessPretranslateTake::Pending: (vs ? s.vs_pending : s.tess_pending)++; return take;
		case TessPretranslateTake::Inline:
			if (held) {
				pool.stats.code_changed++;
				job->result = {};
				job->packed = {};
				DropReady(pool, job);
			}
			(vs ? s.vs_inline : s.tess_inline)++;
			return take;
		case TessPretranslateTake::Queue: {
			auto queued  = std::make_shared<Job>();
			queued->hash = hash;
			queued->id   = id;
			queued->key.assign(key.begin(), key.end());
			queued->code.assign(code.begin(), code.end());
			// The draw thread's pointers and spans are replaced by the job's own copies.
			queued->tess = std::make_unique<Job::Tess>(Job::Tess {
			    .vertex    = info,
			    .options   = options,
			    .user_data = std::vector<uint32_t>(options.user_data.begin(), options.user_data.end()),
			    .frame     = frame,
			});
			queued->tess->vertex.pixel_input        = nullptr;
			queued->tess->vertex.raw_parameter_mask = 0; // emission only, unknown while a pixel emission is pending
			queued->tess->vertex.stage              = {};
			queued->tess->options.user_data         = {};
			queued->tess->options.back_code         = {};
			queued->tess->options.input_info.vertex = nullptr;
			(vs ? s.vs_queued : s.tess_queued)++;
			Enqueue(pool, std::move(queued));
			return take;
		}
		case TessPretranslateTake::Wait: {
			(vs ? s.vs_waited : s.tess_waited)++;
			if (job->state == State::Queued) {
				// Not started: the draw thread translates it now; the worker skips the queue entry.
				job->state = State::Dropped;
				pool.jobs.erase(it);
				(vs ? s.vs_inline : s.tess_inline)++;
				return TessPretranslateTake::Inline;
			}
			const auto begin = PerfStats::SteadyUs();
			pool.done.wait(lock, [&] { return job->state != State::Running; });
			(vs ? s.vs_wait_us : s.tess_wait_us) += PerfStats::SteadyUs() - begin;
			if (job->state != State::Ready || !std::ranges::equal(job->code, code)) {
				if (job->state == State::Ready) { // translated from other code words
					pool.stats.code_changed++;
					job->result = {};
					job->packed = {};
					DropReady(pool, job);
				}
				(vs ? s.vs_inline : s.tess_inline)++; // otherwise failed, or its worker retired
				return TessPretranslateTake::Inline;
			}
			break;
		}
		case TessPretranslateTake::Ready: break;
	}
	out         = std::move(job->result);
	auto packed = std::move(job->packed);
	DropReady(pool, job);
	(vs ? s.vs_taken : s.tess_taken)++;
	lock.unlock();
	if (packed.Packed()) {
		const auto begin = PerfStats::SteadyUs();
		out.program      = packed.Unpack();
		pool.stats.unpack_us += PerfStats::SteadyUs() - begin;
	}
	return TessPretranslateTake::Ready;
}

void NoteTessWrites() noexcept {
	GetPool().stats.tess_writes++;
}

void NoteVsBlocked(VsBlock reason) noexcept {
	auto& s = GetPool().stats;
	(reason == VsBlock::Rules ? s.vs_block_rules : reason == VsBlock::Writes ? s.vs_block_writes : s.vs_block_targets)++;
}

void NoteVsScanMissed() noexcept {
	GetPool().stats.vs_scan_missed++;
}

bool RunFirst(std::function<void()> work, std::function<void()> failed) {
	auto& pool      = GetPool();
	auto  job       = std::make_shared<Job>();
	job->run        = std::move(work);
	job->run_failed = std::move(failed);
	std::scoped_lock lock(pool.mutex);
	if (pool.stopped) {
		return false;
	}
	// FIFO among RunFirst jobs, all ahead of the translations.
	const auto last_run = std::find_if(pool.queue.rbegin(), pool.queue.rend(),
	                                   [](const auto& queued) { return queued->run != nullptr; });
	pool.queue.insert(last_run.base(), std::move(job));
	if (pool.live_workers < WorkerCount()) {
		StartWorker(pool);
	}
	pool.work.notify_one();
	return true;
}

void NoteVerify(bool equal) noexcept {
	auto& pool = GetPool();
	pool.stats.verified++;
	if (!equal) {
		pool.stats.verify_diffs++;
	}
}

void Report() {
	if (TessEnabled()) {
		const auto& s = GetPool().stats;
		std::printf("PERF tesspre queued=%" PRIu64 " pending=%" PRIu64 " taken=%" PRIu64 " inline=%" PRIu64
		            " writes=%" PRIu64 " abandoned=%" PRIu64 " evicted=%" PRIu64 " waited=%" PRIu64 "(%" PRIu64 "ms)\n",
		            s.tess_queued.load(), s.tess_pending.load(), s.tess_taken.load(), s.tess_inline.load(),
		            s.tess_writes.load(), s.abandoned.load(), s.evicted.load(), s.tess_waited.load(),
		            s.tess_wait_us.load() / 1000);
	}
	if (VsEnabled()) {
		const auto& s = GetPool().stats;
		std::printf("PERF vspre queued=%" PRIu64 " pending=%" PRIu64 " taken=%" PRIu64 " inline=%" PRIu64
		            " waited=%" PRIu64 "(%" PRIu64 "ms) kept: rules=%" PRIu64 " writes=%" PRIu64 " targets=%" PRIu64
		            " scan_missed=%" PRIu64 "\n",
		            s.vs_queued.load(), s.vs_pending.load(), s.vs_taken.load(), s.vs_inline.load(), s.vs_waited.load(),
		            s.vs_wait_us.load() / 1000, s.vs_block_rules.load(), s.vs_block_writes.load(),
		            s.vs_block_targets.load(), s.vs_scan_missed.load());
	}
	if (!Enabled()) {
		return;
	}
	auto&  pool = GetPool();
	size_t ready_bytes = 0, ready_peak = 0, ready = 0, queued = 0;
	{
		std::scoped_lock lock(pool.mutex);
		ready_bytes = pool.ready_bytes;
		ready_peak  = pool.ready_peak;
		ready       = pool.ready.size();
		queued      = pool.queue.size();
	}
	const auto& s = pool.stats;
	std::printf("PERF pretranslate registered=%" PRIu64 " unpredicted=%" PRIu64 " dup=%" PRIu64
	            " translated=%" PRIu64 " calls=%" PRIu64 " abandoned=%" PRIu64 " taken=%" PRIu64 " waited=%" PRIu64
	            "(%" PRIu64 "ms) absent=%" PRIu64 "(registered %" PRIu64 " dropped %" PRIu64 ") keymiss=%" PRIu64
	            " queued_at_use=%" PRIu64 " remembered=%" PRIu64
	            " code_changed=%" PRIu64 " evicted=%" PRIu64 " refills=%" PRIu64 " ready=%zu(%zuMB peak %zuMB)"
	            " queue=%zu worker_ms=%" PRIu64 " verify=%" PRIu64 "/%" PRIu64 " packed=%" PRIu64 "(%" PRIu64
	            "MB->%" PRIu64 "MB pack_ms=%" PRIu64 " unpack_ms=%" PRIu64 ") prep=%d plans=%" PRIu64 "(%" PRIu64
	            "ms) plans_taken=%" PRIu64 " lazy=%" PRIu64 " plan_verify=%" PRIu64 "/%" PRIu64 " plans_dropped=%" PRIu64 " plans_skipped=%" PRIu64 "\n",
	            s.registered.load(), s.unpredicted.load(), s.duplicates.load(), s.translated.load(),
	            s.calls.load(), s.abandoned.load(), s.taken.load(), s.waited.load(), s.wait_us.load() / 1000,
	            s.absent.load(), s.absent_registered.load(), s.absent_dropped.load(), s.key_mismatch.load(),
	            s.queued_at_use.load(), s.remembered.load(),
	            s.code_changed.load(), s.evicted.load(), s.refills.load(), ready, ready_bytes >> 20u, ready_peak >> 20u,
	            queued, s.worker_us.load() / 1000, s.verify_diffs.load(), s.verified.load(), s.packed.load(),
	            s.unpacked_bytes.load() >> 20u, s.packed_bytes.load() >> 20u, s.pack_us.load() / 1000,
	            s.unpack_us.load() / 1000, pool.prep ? 1 : 0, s.plans.load(), s.plan_us.load() / 1000,
	            s.plans_taken.load(), s.lazy_taken.load(), s.plan_diffs.load(), s.plan_verified.load(), s.plans_dropped.load(),
	            s.plans_skipped.load());
}

} // namespace Libs::Graphics::ShaderPretranslate
