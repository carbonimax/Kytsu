// SPDX-License-Identifier: GPL-2.0-only
#ifndef KYTY_COMMON_GUESTMEMORY_H_
#define KYTY_COMMON_GUESTMEMORY_H_

#include "common/assert.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace Common::GuestMemory {
inline constexpr uint64_t Bias = 1ull << 42;
inline constexpr uint64_t Domain = 1ull << 40;
inline constexpr uint64_t Guard = 16ull << 20;
inline uint64_t base = 0;

// The ARM64 FEX build runs the configuration validated on the games; every other build keeps main's defaults.
#if defined(KYTY_FEX_GUEST)
inline constexpr bool FexBuild = true;
#else
inline constexpr bool FexBuild = false;
#endif
// Configure once, before the memory lifecycle and before constructing FEX.
// The FEX frontend of a hardware TSO guest keeps base == 0 (guest address == host address) and sets this once, before the
// Memory cycle and any guest or host thread. The guest map lives in the host holes of the identity window, reserved at the
// start of the Memory cycle. Never set outside the FEX frontend: an x86 build keeps base == 0 with this false.
inline bool guest_identity = false;
// Direct guest reads, on under the identity view only: one bit per step reading guest memory directly on a host thread, with a fault
// turned into a failure (GuestCopyFixup) and the current path taken then. 1: CP register tables (SnapshotGuestCxTable).
// 2: CP PM4 packets (Pm4Execution::SnapshotGuestPacket). 4: draw code captures (SnapshotGpuCodeSet, without the authority).
// 8: the CP's scalar guest memory as on x86: a RELEASE label on no PM4 page stored when the CP reads it, through the guest
// view (a protected page faults and takes the current path), WAIT_REG_MEM and COND_EXEC values read in place.
// 128 (with 8): the rest of the CP's scalar guest memory as on x86, under the same conditions as bit 8. A RELEASE label or
// a one-dword WRITE_DATA on a PM4 page is stored when the CP reads it, without retirement or exclusive authority, only if
// its bytes cover no word of a live PM4 root and have one CPU view; the PM4 transaction is held as the lease meanwhile.
// A one-dword WRITE_DATA on no PM4 page is stored the same way. A guest ACQUIRE_MEM retires no GPU work (no Finish), as x86,
// unless it invalidates the instruction cache or a bit 8 order, scope or import condition fails.
// Identity selects mask 1487. The CX, packet, code and scalar fast copies and stores also require Bias, so none serves
// either frontend view. Bit 64 is referenced only by the inactive direct read set.
inline constexpr unsigned IdentityDirectGuestBits = 1487u;
[[nodiscard]] inline unsigned DirectGuestBits() noexcept { return guest_identity ? IdentityDirectGuestBits : 0u; }
[[nodiscard]] inline bool DirectGuestCx() noexcept { return (DirectGuestBits() & 1u) != 0; }
[[nodiscard]] inline bool DirectGuestPm4() noexcept { return (DirectGuestBits() & 2u) != 0; }
[[nodiscard]] inline bool DirectGuestCode() noexcept { return (DirectGuestBits() & 4u) != 0; }
[[nodiscard]] inline bool DirectGuestScalar() noexcept { return (DirectGuestBits() & 8u) != 0; }
[[nodiscard]] inline bool DirectGuestPrefix() noexcept { return (DirectGuestBits() & 128u) != 0 && (DirectGuestBits() & 8u) != 0; }
// ARM steps toward the x86 model under hardware TSO, one bit per step, all on in the FEX build and off elsewhere.
// Bits 32 (the SetFlip member validation memoizes the import comparison of an unchanged member, same verdict, fexGuest
// MembersEngineFlip), 8192 (CP read leases under a shared memory operation mutex: X86ModelCpRead below), 32768 (VM readers
// that edit no range under a shared memory operation mutex: X86ModelVmRead below), 262144 (per-thread reader slots of that
// mutex: Memory::GEpochModeGet) and 524288 (physical-to-virtual view answers held by VM generation: X86ModelFindMemo below).
inline constexpr unsigned x86_model = FexBuild ? (32u | 8192u | 32768u | 262144u | 524288u) : 0u;
// Wake the CP when the operation mutex releases the mode it needs for a PM4 read, prefix write or shared generation read.
inline constexpr bool cp_wake_release = FexBuild;
// KYTY_FEX_FIXTURE_ALIAS_READ=1 (heap trace fixture only, refused by the frontend elsewhere): renderer reads of guest memory go
// through the backing alias after an admission, no Private byte is read through a view, and the CP pipeline runs in mode 2. Read
// once at load, before any CpPipeline::Mode(); the fault handler reads it too. Without the test hooks it does not exist.
#if defined(KYTY_FEX_TEST_HOOKS)
inline const bool alias_read_fixture = [] { const char* value = std::getenv("KYTY_FEX_FIXTURE_ALIAS_READ"); return value != nullptr && std::strcmp(value, "1") == 0; }();
[[nodiscard]] inline bool AliasReadFixture() noexcept { return alias_read_fixture; }
#else
[[nodiscard]] constexpr bool AliasReadFixture() noexcept { return false; }
#endif
// KYTY_MEM_IMPORT effective (read at the first call, after the per-title default is applied at startup).
[[nodiscard]] inline bool MemImportOn() noexcept {
	static const bool on = [] { const char* value = std::getenv("KYTY_MEM_IMPORT"); return value != nullptr && std::strtol(value, nullptr, 10) != 0; }();
	return on;
}
// x86 model bit 8192: the GPU thread's read leases (DirectCpuLease::Acquire: Read32 and Read64 for WAIT_REG_MEM and
// COND_EXEC, Pm4ReadSpan) and the VM generation read of a capture with no retained writer hold the memory operation mutex
// shared, in try. Shared holds coexist with other shared readers and unescalated guards. An exclusive holder or an
// escalating or escalated guard can exclude them, even without a VM edit. Qualify, Prepare and every fallback are unchanged.
// Inert outside a KYTY_FEX_GUEST build.
[[nodiscard]] inline bool X86ModelCpRead() noexcept { return (x86_model & 8192u) != 0; }
// x86 model bit 32768: the memory operation mutex holds of VM readers that edit no range take it shared,
// like CheckGuestWriteCore: the guest wait-word list (GuestWaitWord, every portable umtx wait, the list itself under its
// own leaf mutex) and the fiber range, entry and frame checks (CheckFiberRanges, CheckFiberEntry, DecodeFiberFrame).
// Shared holds coexist with other shared readers and unescalated guards. An exclusive holder or an escalating or escalated
// guard can exclude them, even without a VM edit. Inside the caller's own guard they neither take anything nor escalate it.
// Inert outside a KYTY_FEX_GUEST build.
[[nodiscard]] inline bool X86ModelVmRead() noexcept { return (x86_model & 32768u) != 0; }
// x86 model bit 524288 (CP hot path): PhysicalMemory::FindMappings, the physical-to-virtual view walk every
// DirectCpu lease qualification and single-CPU-view verdict runs (a scan of every direct mapping, then a VirtualRanges query per
// overlap), answers from a per-thread memo keyed on (physical address, length) while the two counts the walk reads stand still:
// the VirtualRanges generation (every range edit, protection and name included, advances it under the range lock first) and the
// PhysicalMemory mapping edits (Map, Unmap and their splits advance it under the PhysicalMemory lock first). Only a complete answer
// (every overlap published) computed with both counts unchanged across the walk is kept; an unpublished view still walks, refuses
// or exits as before. Any build. Under KYTY_PERF_STATS=1 the walks are counted and timed by caller class; no report prints them.
[[nodiscard]] inline bool X86ModelFindMemo() noexcept { return (x86_model & 524288u) != 0; }
// x86 model bit 262144 (with bit 32768): the readers' side of the memory operation mutex as one slot per
// thread (Memory::GEpochModeGet, memory.cpp, 128 slots) instead of a std::shared_mutex, same exclusion and writer preference;
// a thread's nested shared hold only counts.
// Inert without bit 32768 or outside a KYTY_FEX_GUEST build.
// The identity window: above the arm64 dyld shared region (6..63 GiB) up to the top of the PS5 user range. Its first 385 GiB,
// [0xF_C000_0000, 0x70_0000_0000), are kernel reservations in every arm64 process (GUEST_IDENTITY occupied[0..1]), skipped by
// ReserveIdentityWindow: SceAgcDriver (0xF_E000_0000) cannot be placed, and its table stays off, as under Rosetta.
inline constexpr uint64_t IdentityWindowBegin = 0x0fc0000000ull;
inline constexpr uint64_t IdentityWindowEnd   = 0xfc00000000ull;
// Under the identity view, the PS5 system-reserved base (code, invalid_memory) moves from 0x8_0000_0000 to here.
inline constexpr uint64_t IdentitySystemReserved = 0x8000000000ull;
// The guest memory is the FEX one (biased or identity): FEX invariants (boot, loader, contracts, VM snapshots) test this, the
// ARM GPU model keeps testing base.
[[nodiscard]] inline bool FexDomain() noexcept { return base != 0 || guest_identity; }
// The domain recorded and compared by the FEX VM snapshots: the bias, or 1 under the identity view (never a bias).
[[nodiscard]] inline uint64_t DomainToken() noexcept { return base != 0 ? base : guest_identity ? 1 : 0; }
inline void EnableIdentity() { if (base != 0 || guest_identity) EXIT("guest identity configuration is immutable"); guest_identity = true; }
// The x86 model rebuild under the identity view, after the Metaspero fork by Shafil Alam. The GPU runs its full x86 path: the AGC
// DCB and ACB submissions call the upstream driver functions (the CP reads the commands in place: no guest root, lease or
// inventory), and an HLE access to a page the x86 tracker watches is served by that tracker, as a native access is by the identity
// fault handler. Labels and IRQs follow the x86 ReleaseMem. Without the identity view (an x86 build, or the biased FEX view) it is
// inert. AgcDcbSetFlip writes its 6-dword R_FLIP packet and the cursor in place, as the other encoders (no rendezvous, CP
// command or GPU drain); the CP runs the packet in its turn (CpOpLegacyFlip, then Flip).
[[nodiscard]] inline bool X86Path() noexcept { return guest_identity; }
[[nodiscard]] inline bool X86PathFlip() noexcept { return X86Path(); }
inline void EnableBias() { if (base != 0 || guest_identity) EXIT("guest bias configuration is immutable"); base = Bias; }
inline bool Valid(uint64_t address, uint64_t size) { return size != 0 && address < Domain && size <= Domain - address; }
// Internal loader/VM address: zero denotes the arena origin, not a nullable HLE pointer.
inline uint64_t HostAddress(uint64_t address, uint64_t size = 1) {
	if (base != 0 && !Valid(address, size)) EXIT("guest interval outside the 40-bit domain: 0x%016" PRIx64 "+0x%016" PRIx64 "\n", address, size);
	return address + base;
}
// HLE cells/buffers preserve null; their service contract supplies the extent and access rights.
template <typename T>
inline T* Pointer(uint64_t address, uint64_t size = 1) { return address == 0 ? nullptr : reinterpret_cast<T*>(HostAddress(address, size)); }
} // namespace Common::GuestMemory

#endif
