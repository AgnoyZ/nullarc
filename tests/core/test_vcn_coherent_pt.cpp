// SPDX-License-Identifier: MIT
// test_vcn_coherent_pt.cpp — gate for the coherent all-MC page table (Stage 8B Option A, VA->PA fix). It checks the
// exact live geometry the shell builds: the 58 MiB arena pool at MC VA 0x800C600000 mapped to FB PA 0x780C600000 and
// the fence page at VA 0x800C4A2000 -> PA 0x780C4A2000, through all four levels with the live VRAM PTE policy, and
// nothing else. The VA and PA are deliberately distinct (512 GiB MC vs 30 GiB FB), so a leaf that mistakenly carried
// the walked VA instead of the frame-buffer PA fails here.
#include <cstdio>
#include <vector>

#include "os_sim_harness.h"

#include "phx_vm.h"
#include "vcn/vcn_coherent_pt.h"

using namespace phx;

namespace {
constexpr uint64_t kFbMcBase   = 0x8000000000ull;   // phx-fb-mc-base (512 GiB): the MC VA the VCN names
constexpr uint64_t kFbPhys     = 0x7800000000ull;   // phx-fb-phys  (30 GiB): the real frame-buffer PA
constexpr uint64_t kArenaOff   = 0x0C600000ull;
constexpr uint64_t kFenceOff   = 0x0C4A2000ull;
constexpr uint64_t kArenaVa    = kFbMcBase + kArenaOff;
constexpr uint64_t kArenaPa    = kFbPhys + kArenaOff;
constexpr uint64_t kArenaBytes = 0x03A00000ull;     // 58 MiB, the live Stage 7A pool
constexpr uint64_t kArenaEndVa = kArenaVa + kArenaBytes;
constexpr uint64_t kArenaEndPa = kArenaPa + kArenaBytes;
constexpr uint64_t kFenceVa    = kFbMcBase + kFenceOff;
constexpr uint64_t kFencePa    = kFbPhys + kFenceOff;
constexpr uint64_t kLiveVramPte = 0x71ull | (4ull << 48); // VALID|EXEC|READ|WRITE, no SYSTEM/SNOOPED, MTYPE 4
} // namespace

static phx_os_ctx *makeOs() {
    struct phx_os_pci_info info{};
    info.bar5_len = 1ull << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1; cfg.log_to_stderr = 0; cfg.mmio_dwords = 4096;
    phx_os_sim_configure(os, &cfg);
    return os;
}

static void checkPde(uint64_t e) {
    CHECK(e != 0);
    CHECK_EQ(e & 7u, uint64_t(vm::kPdeFlags));      // VALID | SYSTEM | SNOOPED, exactly as gpuvm writes a PDE
    CHECK((e & vm::kPtAddrMask) != 0);
    CHECK_EQ((e & vm::kPtAddrMask) & 0xfffull, 0ull);   // points at a 4 KiB page
}

// The leaf must carry the frame-buffer physical page (pa), never the walked MC VA (va).
static void checkLeaf(uint64_t leaf, uint64_t va, uint64_t pa) {
    CHECK_EQ(leaf, (pa & vm::kPtAddrMask) | kLiveVramPte);
    CHECK_EQ(leaf, vm::encode(pa, vm::kLocalRw));
    const vm::PteInfo info = vm::decode(leaf);
    CHECK(info.flags.valid && info.flags.exec && info.flags.read && info.flags.write);
    CHECK(!info.flags.sys && !info.flags.snooped);
    CHECK(info.flags.mtype == vm::Mtype::M4);
    CHECK_EQ(info.phys, pa);
    CHECK(info.phys != (va & vm::kPtAddrMask));     // the bug this gate exists for: VA is not PA
}

int main() {
    phx_os_ctx *os = makeOs();
    vcn::CoherentPageTable pt;
    CHECK(!pt.ready());
    CHECK_EQ(pt.rootPhys(), 0ull);

    const vcn::CoherentPageTable::Span spans[2] = {
        {kArenaVa, kArenaPa, kArenaBytes},
        {kFenceVa, kFencePa, 4096},
    };
    CHECK(pt.build(os, spans, 2) == Status::Ok);
    CHECK(pt.ready());
    CHECK_EQ(pt.rootPhys() & 0xfffull, 0ull);
    CHECK(pt.rootPhys() != 0);
    // root + PDB1 + PDB0 + one leaf table per 2 MiB window (29 arena windows + the fence's window) = 33.
    CHECK_EQ(pt.tableCount(), 33u);

    // ---- all four levels, for the arena start, its last page, and the fence page -------------------------------
    struct Probe { uint64_t va, pa; };
    const Probe probes[] = {
        {kArenaVa, kArenaPa},
        {kArenaVa + 0x1000ull, kArenaPa + 0x1000ull},
        {kArenaVa + 0x100000ull, kArenaPa + 0x100000ull},
        {kArenaEndVa - 0x1000ull, kArenaEndPa - 0x1000ull},
        {kFenceVa, kFencePa},
    };
    for (const Probe &p : probes) {
        const uint64_t pd2 = pt.readEntry(p.va, 0);
        const uint64_t pd1 = pt.readEntry(p.va, 1);
        const uint64_t pd0 = pt.readEntry(p.va, 2);
        checkPde(pd2); checkPde(pd1); checkPde(pd0);
        checkLeaf(pt.readEntry(p.va, 3), p.va, p.pa);
    }
    // The task's explicit VA != PA assertions: arena start, arena end, and fence page carry fbPhys + off.
    CHECK_EQ(vm::decode(pt.readEntry(kArenaVa, 3)).phys, kArenaPa);
    CHECK(vm::decode(pt.readEntry(kArenaVa, 3)).phys != kArenaVa);
    CHECK_EQ(vm::decode(pt.readEntry(kArenaEndVa - 0x1000ull, 3)).phys, kArenaEndPa - 0x1000ull);
    CHECK(vm::decode(pt.readEntry(kArenaEndVa - 0x1000ull, 3)).phys != kArenaEndVa - 0x1000ull);
    CHECK_EQ(vm::decode(pt.readEntry(kFenceVa, 3)).phys, kFencePa);
    CHECK(vm::decode(pt.readEntry(kFenceVa, 3)).phys != kFenceVa);
    // The walk still indexes by the MC VA: bit 39 is set (512 GiB); PDB2 index 1 covers the whole range, PDB1
    // index 0 the whole 1 GiB under it.
    CHECK_EQ(pt.readEntry(kFenceVa, 0), pt.readEntry(kArenaVa, 0));
    CHECK_EQ(pt.readEntry(kFenceVa, 1), pt.readEntry(kArenaVa, 1));
    // The fence shares its 2 MiB window base with the kernel ring's PTB; the arena starts the next window over.
    CHECK(pt.readEntry(kFenceVa, 2) != pt.readEntry(kArenaVa, 2));

    // ---- nothing outside the arena/fence is mapped ------------------------------------------------------------
    const uint64_t outside[] = {
        kFbMcBase,                        // FB base, a different PDB2/PDB1 region
        kFbMcBase + 0x0C400000ull,        // VCN stack window
        kFbMcBase + 0x0C420000ull,        // VCPU context
        kFbMcBase + 0x0C4A1000ull,        // the unified ring page (fetched via RB_BASE, not translated)
        kFbMcBase + 0x0C500000ull,        // gap between the windows and the arena
        kArenaEndVa,                      // one byte past the pool
        kArenaEndVa + 0x100000ull,
        // The physical addresses themselves are not VAs in this table, so they must not resolve either.
        kFbPhys,
        kArenaPa,
        kFencePa,
    };
    for (uint64_t va : outside) CHECK_EQ(pt.readEntry(va, 3), 0ull);
    // Inside the fence's 2 MiB window only the fence page itself is mapped (the rest of that window is not).
    CHECK_EQ(pt.readEntry(kFbMcBase + 0x0C4A0000ull, 3), 0ull);
    CHECK_EQ(pt.readEntry(kFbMcBase + 0x0C4A3000ull, 3), 0ull);

    // ---- every page of both spans is mapped to the right PA, and only those ------------------------------------
    uint64_t mapped = 0;
    for (uint64_t off = 0; off < kArenaBytes; off += 4096) {
        const uint64_t exp = ((kArenaPa + off) & vm::kPtAddrMask) | kLiveVramPte;
        if (pt.readEntry(kArenaVa + off, 3) == exp) mapped++;
    }
    CHECK_EQ(mapped, kArenaBytes / 4096);        // 14848 leaves
    CHECK_EQ(pt.readEntry(kFenceVa, 3), (kFencePa & vm::kPtAddrMask) | kLiveVramPte);
    // The whole touched window range is 30 windows; only 29 arena windows + one fence page carry leaves.
    uint64_t leaves = 0;
    const uint64_t win0 = kFbMcBase + 0x0C400000ull;
    for (uint64_t va = win0; va < kArenaEndVa; va += 4096)
        if (pt.readEntry(va, 3)) leaves++;
    CHECK_EQ(leaves, kArenaBytes / 4096 + 1);

    // ---- failure modes fail closed and leave nothing allocated -------------------------------------------------
    {
        vcn::CoherentPageTable bad;
        const vcn::CoherentPageTable::Span misalignedVa[1] = {{kArenaVa + 0x800ull, kArenaPa, 4096}};
        CHECK(bad.build(os, misalignedVa, 1) == Status::BadArgument);
        CHECK(!bad.ready());
        const vcn::CoherentPageTable::Span misalignedPa[1] = {{kArenaVa, kArenaPa + 0x800ull, 4096}};
        CHECK(bad.build(os, misalignedPa, 1) == Status::BadArgument);
        const vcn::CoherentPageTable::Span zero[1] = {{kArenaVa, kArenaPa, 0}};
        CHECK(bad.build(os, zero, 1) == Status::BadArgument);
        // A wrap past 2^48 in either the VA or the PA is refused before any table is touched.
        const vcn::CoherentPageTable::Span vaWrap[1] = {{0xFFFFFFFFFFFFF000ull, kArenaPa, 0x2000ull}};
        CHECK(bad.build(os, vaWrap, 1) == Status::BadArgument);
        const vcn::CoherentPageTable::Span paWrap[1] = {{kArenaVa, 0xFFFFFFFFFFFFF000ull, 0x2000ull}};
        CHECK(bad.build(os, paWrap, 1) == Status::BadArgument);
        CHECK(!bad.ready());
        CHECK(bad.build(os, nullptr, 1) == Status::BadArgument);
        CHECK(bad.build(nullptr, spans, 2) == Status::BadArgument);
    }

    // ---- teardown frees every chunk (the sim counts live objects) and is idempotent --------------------------
    pt.destroy();
    CHECK(!pt.ready());
    CHECK_EQ(pt.rootPhys(), 0ull);
    CHECK_EQ(pt.tableCount(), 0u);
    pt.destroy();   // safe twice

    phx_os_ctx_destroy(os);
    printf("test_vcn_coherent_pt: OK\n");
    return 0;
}
