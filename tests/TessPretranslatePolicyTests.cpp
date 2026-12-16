#include "graphics/shader/tessPretranslatePolicy.h"

#include <cstdio>

namespace {

using Libs::Graphics::TessPretranslateDecide;
using Libs::Graphics::TessPretranslateTake;
using T = TessPretranslateTake;

// Evaluated by the compiler (clang-cl /Zs too). Arguments: held, ready, same_code, seen, stopped.
// A new key is queued, and its draw skipped while a worker has it.
static_assert(TessPretranslateDecide(false, false, false, false, false) == T::Queue);
static_assert(TessPretranslateDecide(true, false, true, true, false) == T::Pending);
static_assert(TessPretranslateDecide(true, true, true, true, false) == T::Ready);
// The code changed since the job was queued: translated inline.
static_assert(TessPretranslateDecide(true, true, false, true, false) == T::Inline);
// A key out of the pool after it was queued (taken, failed, evicted, retired worker) is never
// queued again: a draw cannot stay skipped.
static_assert(TessPretranslateDecide(false, false, false, true, false) == T::Inline);
// Pretranslation stopped (too many retired workers): everything inline.
static_assert(TessPretranslateDecide(false, false, false, false, true) == T::Inline);
// A job still held keeps its draw pending even once stopped (its worker finishes it).
static_assert(TessPretranslateDecide(true, false, true, true, true) == T::Pending);
// At the skip cap a job not ready yet makes its draw wait; a ready one is taken, a new key still queued.
static_assert(TessPretranslateDecide(true, false, true, true, false, true) == T::Wait);
static_assert(TessPretranslateDecide(true, true, true, true, false, true) == T::Ready);
static_assert(TessPretranslateDecide(false, false, false, false, false, true) == T::Queue);
// After a deferred stage of the same draw: a new key is still queued, nothing is taken or inline.
using Libs::Graphics::TessPretranslatePeek;
static_assert(TessPretranslatePeek(T::Queue) == T::Queue);
static_assert(TessPretranslatePeek(T::Ready) == T::Pending);
static_assert(TessPretranslatePeek(T::Pending) == T::Pending);
static_assert(TessPretranslatePeek(T::Inline) == T::Pending);
// A later stage of an already skipped draw never waits.
static_assert(TessPretranslatePeek(T::Wait) == T::Pending);
// KYTY_VS_PRETRANSLATE: a draw the skip rules keep (may_skip false) is never skipped: a new key is translated
// inline, a held job waited for (not translated twice), a ready one taken.
static_assert(TessPretranslateDecide(false, false, false, false, false, false, false) == T::Inline);
static_assert(TessPretranslateDecide(true, false, true, true, false, false, false) == T::Wait);
static_assert(TessPretranslateDecide(true, true, true, true, false, false, false) == T::Ready);
static_assert(TessPretranslateDecide(true, true, false, true, false, false, false) == T::Inline);
// Its peek (the vertex program of a draw skipped for its pixel emission) still never waits.
static_assert(TessPretranslatePeek(TessPretranslateDecide(true, false, true, true, false, false, false)) == T::Pending);

// KYTY_VS_PRETRANSLATE: a vertex code that writes, or may write, memory never lets its draw be skipped.
// Arguments: known, known_writes, scan_allowed, scan result.
using Libs::Graphics::VertexCodeMayWrite;
constexpr auto clean  = [] { return false; };
constexpr auto writes = [] { return true; };
static_assert(VertexCodeMayWrite(true, true, true, clean));    // known to write: the scan is not asked
static_assert(VertexCodeMayWrite(true, true, false, clean));
static_assert(!VertexCodeMayWrite(true, false, false, writes)); // known not to write (the pixel emission rule)
static_assert(VertexCodeMayWrite(false, false, true, writes));  // new, its scan finds a possible write
static_assert(VertexCodeMayWrite(false, false, false, clean));  // new, not scanned (mesh, tessellation, option off)
static_assert(!VertexCodeMayWrite(false, false, true, clean));  // new and scanned clean: the only new code skipped

} // namespace

int main() {
	std::printf("TessPretranslatePolicyTests: ok\n");
	return 0;
}
