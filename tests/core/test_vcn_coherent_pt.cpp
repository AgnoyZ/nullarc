// SPDX-License-Identifier: MIT
// test_vcn_coherent_pt.cpp — gate for the coherent all-MC page table (Stage 10A: host-RAM backing).
//
// Stage 10A moved the coherent arena backing off the uncached PCIe BAR0 aperture and into cacheable host system RAM
// (PHX_OS_MEM_SYS_PAGES). This test pins the two span kinds the shell now builds:
//   * scatter-gather host-RAM spans (`mem != nullptr`): every 4 KiB leaf carries the page's own host physical address
//     (non-contiguous under the sim's sys_page_scatter model) and the kSysPage policy
//     (VALID|SYSTEM|SNOOPED|EXEC|READ|WRITE, MTYPE=4);
//   * the contiguous VRAM fence span (`mem == nullptr`): the leaf carries fbPhys + fenceOff with kLocalRw.
// It checks the live 8 x 16 MiB (128 MiB) geometry the shell builds, decoding every chunk-boundary page, and proves
// the VA is never mistaken for the PA. It also exercises rollback/zero-leak on allocation failure and bad spans.
#include <cstdio>
#include <vector>

#include "os_sim_harness.h"

#include "phx_vm.h"
#include "vcn/vcn_coherent_pt.h"

using namespace phx;

namespace {
constexpr uint64_t kFbMcBase = 0x8000000000ull;   // phx-fb-mc-base (512 GiB): the MC VA the VCN names
constexpr uint64_t kFbPhys   = 0x7800000000ull;   // phx-fb-phys  (30 GiB): the real frame-buffer PA
constexpr uint64_t kArenaOff = 0x0C600000ull;
constexpr uint64_t kFenceOff = 0x0C4A2000ull;
constexpr uint64_t kChunk    = 16ull << 20;       // kArenaChunkBytes
constexpr uint32_t kChunks   = 8;                 // 128 MiB / 16 MiB
constexpr uint64_t kArenaVa  = kFbMcBase + kArenaOff;
constexpr uint64_t kFenceVa  = kFbMcBase + kFenceOff;
constexpr uint64_t kFencePa  = kFbPhys + kFenceOff;
} // namespace

static phx_os_ctx *makeOs() {
    struct phx_os_pci_info info{};
    info.bar5_len = 1ull << 20;
    phx_os_ctx *os = phx_os_ctx_create(&info);
    CHECK(os);
    struct phx_os_sim_config cfg{};
    cfg.strict_lock_order = 1;
    cfg.log_to_stderr = 0;
    cfg.mmio_dwords = 4096;
    cfg.sys_page_scatter = 1;   // system pages are NOT contiguous: each leaf must resolve through mem_info
    phx_os_sim_configure(os, &cfg);
    return os;
}

static void checkPde(uint64_t e) {
    CHECK(e != 0);
    CHECK_EQ(e & 7u, uint64_t(vm::kPdeFlags));      // VALID | SYSTEM | SNOOPED, exactly as gpuvm writes a PDE
    CHECK((e & vm::kPtAddrMask) != 0);
    CHECK_EQ((e & vm::kPtAddrMask) & 0xfffull, 0ull);   // points at a 4 KiB page
}

// The leaf must carry the resolved physical page (pa), never the walked MC VA (va), with the right policy.
static void checkLeaf(uint64_t leaf, uint64_t va, uint64_t pa, bool sysPage) {
    const vm::PteInfo info = vm::decode(leaf);
    CHECK_EQ(leaf, vm::encode(pa, sysPage ? vm::kSysPage : vm::kLocalRw));
    CHECK_EQ(info.phys, pa);
    CHECK(info.flags.valid && info.flags.exec && info.flags.read && info.flags.write);
    if (sysPage) {
        CHECK(info.flags.sys && info.flags.snooped);   // a host system page is SYSTEM + snooped
    } else {
        CHECK(!info.flags.sys && !info.flags.snooped); // the VRAM fence page is local, not snooped
    }
    CHECK(info.flags.mtype == vm::Mtype::M4);
    CHECK(info.phys != (va & vm::kPtAddrMask));        // the bug this gate exists for: VA is not PA
}

static uint64_t pagePhys(phx_os_ctx *os, const phx_os_mem *mem, uint64_t off) {
    struct phx_os_mem_info info{};
    CHECK_EQ(phx_os_mem_info(os, mem, off, &info), 0);
    CHECK(info.phys != 0 && (info.phys & 4095ull) == 0);
    return info.phys;
}

// ---- 1. the live 8 x 16 MiB sys-page pool + fence page ---------------------------------------------------------
static void testLiveGeometry(phx_os_ctx *os) {
    phx_os_mem *chunk[kChunks] = {};
    for (uint32_t i = 0; i < kChunks; i++)
        CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, kChunk, 4096, &chunk[i]), 0);

    vcn::CoherentPageTable::Span spans[kChunks + 1];
    for (uint32_t i = 0; i < kChunks; i++) {
        spans[i].va = kArenaVa + static_cast<uint64_t>(i) * kChunk;
        spans[i].bytes = kChunk;
        spans[i].mem = chunk[i];
        spans[i].phys = 0;
    }
    spans[kChunks].va = kFenceVa;
    spans[kChunks].bytes = 4096;
    spans[kChunks].mem = nullptr;
    spans[kChunks].phys = kFencePa;

    vcn::CoherentPageTable pt;
    CHECK(!pt.ready());
    CHECK(pt.build(os, spans, kChunks + 1) == Status::Ok);
    CHECK(pt.ready());
    CHECK_EQ(pt.rootPhys() & 0xfffull, 0ull);
    CHECK(pt.rootPhys() != 0);
    // 64 arena leaf windows + the fence window + root + PDB1 + PDB0 = 68 tables.
    CHECK_EQ(pt.tableCount(), 68u);

    // ---- decode every chunk boundary: first page, a middle page, and the last page of each 16 MiB chunk --------
    for (uint32_t i = 0; i < kChunks; i++) {
        const uint64_t chunkVa = kArenaVa + static_cast<uint64_t>(i) * kChunk;
        const uint64_t probes[3] = {0ull, kChunk / 2, kChunk - 4096ull};
        for (uint32_t k = 0; k < 3; k++) {
            const uint64_t off = probes[k];
            const uint64_t va = chunkVa + off;
            const uint64_t pa = pagePhys(os, chunk[i], off);
            const uint64_t pd2 = pt.readEntry(va, 0);
            const uint64_t pd1 = pt.readEntry(va, 1);
            const uint64_t pd0 = pt.readEntry(va, 2);
            checkPde(pd2); checkPde(pd1); checkPde(pd0);
            checkLeaf(pt.readEntry(va, 3), va, pa, true);
        }
    }
    // Consecutive host pages within a chunk are non-contiguous under the scatter model, and every leaf tracks its
    // own resolved physical page rather than a base+offset guess.
    const uint64_t p0 = pagePhys(os, chunk[0], 0);
    const uint64_t p1 = pagePhys(os, chunk[0], 4096);
    CHECK_EQ(p1 - p0, 8192ull);   // one extra page of stride: scattered, not 4096 apart
    CHECK_EQ(vm::decode(pt.readEntry(kArenaVa, 3)).phys, p0);
    CHECK_EQ(vm::decode(pt.readEntry(kArenaVa + 4096ull, 3)).phys, p1);
    // The last arena page (end of chunk 7) resolves through its own chunk allocation.
    const uint64_t lastVa = kArenaVa + static_cast<uint64_t>(kChunks) * kChunk - 4096ull;
    checkLeaf(pt.readEntry(lastVa, 3), lastVa, pagePhys(os, chunk[kChunks - 1], kChunk - 4096ull), true);
    // The fence page is the contiguous VRAM span.
    checkLeaf(pt.readEntry(kFenceVa, 3), kFenceVa, kFencePa, false);

    // ---- nothing outside the spans is mapped ------------------------------------------------------------------
    const uint64_t outside[] = {
        kFbMcBase,                                   // FB base, a different PDB2/PDB1 region
        kFbMcBase + 0x0C400000ull,                   // VCN stack window
        kFbMcBase + 0x0C4A1000ull,                   // the unified ring page (fetched via RB_BASE)
        kFbMcBase + 0x0C500000ull,                   // gap between the windows and the arena
        kArenaVa + static_cast<uint64_t>(kChunks) * kChunk,   // one byte past the pool
        kFbPhys, kFencePa,                           // physical addresses are not VAs here
    };
    for (uint64_t va : outside) CHECK_EQ(pt.readEntry(va, 3), 0ull);
    // Inside the fence's 2 MiB window only the fence page is mapped.
    CHECK_EQ(pt.readEntry(kFbMcBase + 0x0C4A0000ull, 3), 0ull);
    CHECK_EQ(pt.readEntry(kFbMcBase + 0x0C4A3000ull, 3), 0ull);

    // ---- teardown frees every table chunk (the sim counts live objects) and is idempotent ---------------------
    pt.destroy();
    CHECK(!pt.ready());
    CHECK_EQ(pt.rootPhys(), 0ull);
    CHECK_EQ(pt.tableCount(), 0u);
    pt.destroy();   // safe twice

    for (uint32_t i = 0; i < kChunks; i++) phx_os_mem_free(os, chunk[i]);
}

// ---- 2. failure modes fail closed, roll back, and leave nothing allocated --------------------------------------
static void testFailures(phx_os_ctx *os) {
    phx_os_mem *mem = nullptr;
    CHECK_EQ(phx_os_mem_alloc(os, PHX_OS_MEM_SYS_PAGES, 3 * 4096, 4096, &mem), 0);

    {
        vcn::CoherentPageTable bad;
        const vcn::CoherentPageTable::Span both[1] = {{kArenaVa, 4096, mem, kFbPhys}};   // mem AND phys
        CHECK(bad.build(os, both, 1) == Status::BadArgument);
        const vcn::CoherentPageTable::Span noBacking[1] = {{kArenaVa, 4096, nullptr, 0}};   // neither
        CHECK(bad.build(os, noBacking, 1) == Status::BadArgument);
        const vcn::CoherentPageTable::Span misVa[1] = {{kArenaVa + 0x800ull, 4096, mem, 0}};
        CHECK(bad.build(os, misVa, 1) == Status::BadArgument);
        const vcn::CoherentPageTable::Span misPa[1] = {{kArenaVa, 4096, nullptr, kFencePa + 0x800ull}};
        CHECK(bad.build(os, misPa, 1) == Status::BadArgument);
        const vcn::CoherentPageTable::Span zero[1] = {{kArenaVa, 0, mem, 0}};
        CHECK(bad.build(os, zero, 1) == Status::BadArgument);
        // A span larger than the allocation is refused (head.bytes < bytes).
        const vcn::CoherentPageTable::Span tooBig[1] = {{kArenaVa, 4 * 4096, mem, 0}};
        CHECK(bad.build(os, tooBig, 1) == Status::BadArgument);
        // A wrap past 2^48 in either the VA or the contiguous PA is refused before any table is touched.
        const vcn::CoherentPageTable::Span vaWrap[1] = {{0xFFFFFFFFFFFFF000ull, 0x2000ull, mem, 0}};
        CHECK(bad.build(os, vaWrap, 1) == Status::BadArgument);
        const vcn::CoherentPageTable::Span paWrap[1] = {{kArenaVa, 0x2000ull, nullptr, 0xFFFFFFFFFFFFF000ull}};
        CHECK(bad.build(os, paWrap, 1) == Status::BadArgument);
        CHECK(bad.build(os, nullptr, 1) == Status::BadArgument);
        CHECK(bad.build(nullptr, both, 1) == Status::BadArgument);
        CHECK(!bad.ready());
        bad.destroy();
        bad.destroy();
    }

    // Partial allocation failure: a 32 MiB span needs more than one 64 KiB table chunk (root + directories + 16 leaf
    // tables = 20 tables > 16 per chunk). Force the SECOND chunk allocation to fail and prove the build rolls back
    // the chunk it already took (the sim aborts on a leak at ctx destroy, and the counter agrees).
    uint32_t objects0 = 0;
    uint64_t bytes0 = 0;
    phx_os_sim_leaks(os, &objects0, &bytes0);
    {
        vcn::CoherentPageTable pt;
        const vcn::CoherentPageTable::Span spans[1] = {{kArenaVa, 32ull << 20, nullptr, kFbPhys}};
        phx_os_sim_fail_next_alloc(os, 2);   // first table chunk succeeds, the second fails
        CHECK(pt.build(os, spans, 1) == Status::NoMemory);
        CHECK(!pt.ready());
        CHECK_EQ(pt.rootPhys(), 0ull);
    }
    uint32_t objects1 = 0;
    uint64_t bytes1 = 0;
    phx_os_sim_leaks(os, &objects1, &bytes1);
    CHECK_EQ(objects1, objects0);   // nothing leaked
    CHECK_EQ(bytes1, bytes0);

    phx_os_mem_free(os, mem);
}

// ---- 2. Stage 10F: ONE contiguous pool span with the kLocalRw policy ---------------------------------------------
// The single 128 MiB arena slice (high-UMA or BAR0 fallback) maps as one physically contiguous span: every leaf
// carries fbPhys + off with SYSTEM=0 / SNOOPED=0 / MTYPE=4, never the kSysPage policy. The VRAM fence page keeps the
// same policy, and nothing outside the two spans is mapped.
static void testSingleContiguousArena(phx_os_ctx *os) {
    constexpr uint64_t kPool = 128ull << 20;
    vcn::CoherentPageTable::Span spans[2];
    spans[0].va = kArenaVa;
    spans[0].bytes = kPool;
    spans[0].mem = nullptr;
    spans[0].phys = kFbPhys + kArenaOff;
    spans[1].va = kFenceVa;
    spans[1].bytes = 4096;
    spans[1].mem = nullptr;
    spans[1].phys = kFencePa;

    vcn::CoherentPageTable pt;
    CHECK(pt.build(os, spans, 2) == Status::Ok);
    CHECK(pt.ready());
    // 64 arena leaf tables (128 MiB / 2 MiB) + the fence's own leaf window + root + PDB1 + PDB0.
    CHECK_EQ(pt.tableCount(), 68u);

    // Every 2 MiB window boundary and the page after it: contiguous PA, kLocalRw (sys == false).
    for (uint64_t off = 0; off < kPool; off += (2ull << 20)) {
        const uint64_t va = kArenaVa + off;
        const uint64_t pa = kFbPhys + kArenaOff + off;
        checkLeaf(pt.readEntry(va, 3), va, pa, false);
        checkLeaf(pt.readEntry(va + 0x1000ull, 3), va + 0x1000ull, pa + 0x1000ull, false);
    }
    const uint64_t lastVa = kArenaVa + kPool - 4096ull;
    checkLeaf(pt.readEntry(lastVa, 3), lastVa, kFbPhys + kArenaOff + kPool - 4096ull, false);
    checkLeaf(pt.readEntry(kFenceVa, 3), kFenceVa, kFencePa, false);

    // Nothing outside the spans: the 2 MiB window just below the pool was never allocated a table, and one byte
    // past the pool is unmapped.
    CHECK_EQ(pt.readEntry(kArenaVa - 4096ull, 3), 0ull);
    CHECK_EQ(pt.readEntry(kArenaVa + kPool, 3), 0ull);
    pt.destroy();
    CHECK_EQ(pt.tableCount(), 0u);
}

int main() {
    phx_os_ctx *os = makeOs();
    testLiveGeometry(os);
    testSingleContiguousArena(os);
    testFailures(os);
    phx_os_ctx_destroy(os);   // aborts if any object leaked
    printf("test_vcn_coherent_pt: OK\n");
    return 0;
}
