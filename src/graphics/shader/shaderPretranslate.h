#ifndef EMULATOR_SRC_GRAPHICS_SHADER_SHADERPRETRANSLATE_H_
#define EMULATOR_SRC_GRAPHICS_SHADER_SHADERPRETRANSLATE_H_

#include "graphics/shader/recompiler/ShaderRecompiler.h"
#include "graphics/shader/recompiler/ir/ProgramPack.h"
#include "graphics/shader/shader.h"
#include "graphics/shader/tessPretranslatePolicy.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>

// Shader translation when the game registers a shader, instead of at its first draw.
//
// KYTY_SHADER_PRETRANSLATE=N (default 4, 0 = off): N low-priority host workers translate each registered
// pixel shader (GCN -> IR: decoding, CFG, SSA, simplification and resource tracking, the costly and
// state-independent part of a shader miss) with the translation inputs predicted from the register
// defaults of its binary (ShaderPredictPixelProgram). On a program-cache miss the GPU thread takes the
// translated program when its own translation key (code hash, BuildStageTranslationKey and the program
// inputs) is equal and the code words are unchanged, and only does the per-draw specialization (SPIR-V
// emission for the draw's static state and resources). Otherwise it translates as before.
//   KYTY_SHADER_PRETRANSLATE_MB (default 1024): memory budget of translated programs not yet used;
//     the oldest are dropped first.
//   KYTY_SHADER_PRETRANSLATE_REFILL (default 1): how many times a used program (taken, or translated by
//     the GPU thread) is translated again in the background, for the next static state or resource
//     permutation of the shader. About half of the used pixel programs need a second one, very few a third.
//   KYTY_SHADER_PRETRANSLATE_PACK (default 1): keep the programs packed (IR::PackedProgram, about a
//     tenth of the memory), unpacked by the GPU thread when taken.
//   KYTY_SHADER_PRETRANSLATE_VERIFY=1: the GPU thread also translates and compares the emitted SPIR-V.
// Workers are host-only threads: no guest state, no guest memory access (the code is copied at
// registration). A fatal check during a speculative translation drops that shader: its worker is
// retired without unwinding (Common::SetFatalRetiresThread) and replaced; after 8 retired workers,
// pretranslation stops for the session.
//
// KYTY_TESS_PRETRANSLATE (default on, "0" = off; acts with KYTY_ASYNC_TESS, on by default): a tessellation
// draw whose LS, HS or DS program has never been translated is skipped while these workers translate
// the missing stages with the draw's own inputs (the tessellation layout needs the LS/HS pair and the
// VGT registers, so they are not predicted at registration like pixel programs). The next draw takes
// the translations and only emits SPIR-V on the draw thread. As for skipped pixel emissions, only a
// draw whose targets all hold a render from an earlier frame is skipped, and for at most
// TESS_PRETRANSLATE_SKIP_FRAMES guest frames: then it waits. Tessellation jobs go before the pixel
// ones and run at normal priority; with KYTY_SHADER_PRETRANSLATE=0 the pool runs 2 workers for them.
//
// KYTY_VS_PRETRANSLATE (default on, "0" = off; acts with KYTY_SHADER_PRETRANSLATE): a draw whose vertex program
// was never translated is skipped while a worker translates it with the draw's inputs, as tessellation stages
// are, and the next draw only emits it. Only when the vertex code cannot write memory: known code by its
// programs, new code by a scan of its decoded instructions (no store, atomic, LDS or GDS write, call or unknown
// instruction). The pixel emission skip (KYTY_PS_EMIT_ASYNC) then admits such a new vertex code too, and its
// skipped draw queues the vertex translation at once: a draw with a new vertex + pixel pair is skipped while
// both are prepared. Same target rules and cap as the pixel emission skip; jobs at normal priority.
//
// KYTY_PS_PREP_ASYNC (default on, "0" = off; acts with KYTY_PS_EMIT_ASYNC): the workers also extract the
// resource plan of a pixel program's first translation (it depends on the code and options only) and note
// whether the program writes memory; Take leaves the program packed. The draw thread then unpacks it only
// when it emits it itself: a permutation a worker emits is unpacked, emitted and its IR released there.
// Same plan, same SPIR-V. Hot-switchable for the draw thread (KYTY_AB_FLAG=ps_prep_async).
namespace Libs::Graphics::ShaderPretranslate {

[[nodiscard]] bool Enabled() noexcept;
[[nodiscard]] bool TessEnabled() noexcept;
// KYTY_VS_PRETRANSLATE (default on, "0" = off; acts with KYTY_SHADER_PRETRANSLATE).
[[nodiscard]] bool VsEnabled() noexcept;
// KYTY_SHADER_PRETRANSLATE_VERIFY=1, with either kind of pretranslation.
[[nodiscard]] bool VerifyEnabled() noexcept;

// Guest thread registering the shader (ShaderMapUserData); `data` register pointers are valid.
void OnShaderRegistered(uint64_t address, uint64_t hash, const ShaderMappedData& data);

// GPU thread, on a pixel program miss. `key`: BuildStageTranslationKey + AppendProgramTranslationKey.
// True: `out` is the translation of `code` for that key.
// KYTY_PS_PREP_ASYNC: what Take hands over besides `out` when given `lazy`.
struct TakenPixel {
	ShaderRecompiler::IR::PackedProgram                 packed; // Packed(): out.program, not unpacked yet
	std::optional<ShaderRecompiler::IR::ResourcePlan>   plan;   // the worker's ExtractResourcePlan
	bool                                                writes = true; // ProgramWritesAnything
};
[[nodiscard]] bool Take(uint64_t hash, std::span<const uint32_t> key, std::span<const uint32_t> code,
                        ShaderRecompiler::TranslateResult& out, TakenPixel* lazy = nullptr);

[[nodiscard]] bool PrepEnabled() noexcept;
// Any thread: unpacks `packed` into out.program when it holds the program.
void Unpack(ShaderRecompiler::TranslateResult& out, ShaderRecompiler::IR::PackedProgram& packed);
// The translated program writes memory (before emission, whose dead-code passes only remove writes).
[[nodiscard]] bool ProgramWritesAnything(const ShaderRecompiler::IR::Program& program);
// KYTY_SHADER_PRETRANSLATE_VERIFY with KYTY_PS_PREP_ASYNC: a worker's plan saved equal to the draw thread's.
void NotePlanVerify(bool equal) noexcept;

// GPU thread, after translating a pixel program itself: translate it again in the background for its
// next static state or resource permutation (KYTY_SHADER_PRETRANSLATE_REFILL).
void Remember(uint64_t hash, std::span<const uint32_t> key, std::span<const uint32_t> code,
              const ShaderPixelInputInfo& info, uint32_t user_data_count);

// GPU thread, on a LS, HS or DS miss without a program entry (KYTY_TESS_PRETRANSLATE). `key`: the
// program cache key words; `options`: the draw thread's finished options for `info`. Ready: `out`
// is the translation of `code`. Pending or Queue: skip the draw. Inline: translate it there.
// `peek`: a later stage of a draw already skipped (TessPretranslatePeek): only queues a new key.
// `frame`: the guest frame (skip cap); past the cap the call waits for the worker (Ready or Inline).
// KYTY_VS_PRETRANSLATE: the same for a new vertex program (`options.stage` Vertex, counted apart). `may_skip`
// false: the draw cannot be skipped: Ready (after waiting for a held job) or Inline.
[[nodiscard]] TessPretranslateTake TakeTess(uint64_t hash, std::span<const uint32_t> key,
                                            std::span<const uint32_t> code,
                                            const ShaderRecompiler::CompileOptions& options,
                                            const ShaderVertexInputInfo&            info,
                                            ShaderRecompiler::TranslateResult& out, bool peek, uint64_t frame,
                                            bool may_skip = true);

// A taken LS, HS or DS translation writes memory: its draw was skipped meanwhile ("PERF tesspre writes").
void NoteTessWrites() noexcept;

// KYTY_VS_PRETRANSLATE ("PERF vspre"): a new vertex program translated on the draw thread because the skip
// rules kept its draw: `rules` (not a first lookup, no pixel shader or color target, counting query, writing pixel
// program, aliased passes), `writes` (the vertex code may write memory), `targets` (a target not drawn before).
enum class VsBlock { Rules, Writes, Targets };
void NoteVsBlocked(VsBlock reason) noexcept;
// A vertex program that writes memory although the scan of its code said it does not: must stay 0.
void NoteVsScanMissed() noexcept;

// KYTY_PS_EMIT_ASYNC: runs `work` on a worker of this pool ahead of every translation, at normal
// priority (a skipped draw waits for it). If a fatal check retires that worker during `work`, `failed`
// runs instead (on the retiring worker); it also runs for a job still queued when pretranslation
// stops. False when pretranslation has stopped: nothing runs.
[[nodiscard]] bool RunFirst(std::function<void()> work, std::function<void()> failed);

void NoteVerify(bool equal) noexcept;

// "PERF pretranslate" and "PERF tesspre" lines, printed with the PERF report.
void Report();

} // namespace Libs::Graphics::ShaderPretranslate

#endif // EMULATOR_SRC_GRAPHICS_SHADER_SHADERPRETRANSLATE_H_
