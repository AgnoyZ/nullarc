// SPDX-License-Identifier: MIT
// test_gpuvm.cpp — gate G2 for core/vm. The page tables are checked against a reference model (a std::map of
// va -> leaf value) under a random-op driver, plus the cases the live kext gets wrong or leaves silent: a TLB
// flush that is not acked, a map that fails half-way, and a fail-closed revoke. Userspace-only (libc++ allowed):
// core/ may not use std::, the test may.
#include <map>
#include <string.h>
#include <vector>

#include "harness.h"
#include "phx_vm.h"

using namespace phx;
using namespace phx::vm;

static constexpr uint64_t kLiveSys  = 0x77ull | (4ull << 48);   // the live kPteSysFlags
static constexpr uint64_t kLiveRw   = 0x71ull | (4ull << 48);   // the live kPteLocalRwFlags
static constexpr uint64_t kLiveRead = 0x31ull | (4ull << 48);   // the live kPteLocalReadFlags

// ---- the device: a sim context and a TLB engine that acks, or refuses to ----------------------------------------------
struct VmDev {
    phx_os_ctx *os = nullptr;
    bool ackAlways = true;
    uint32_t tlbWrites = 0, tlbReq = 0;
    VmDev() {
        struct phx_os_pci_info info{};
        info.bar5_len = 256ull << 20;
        os = phx_os_ctx_create(&info);
        CHECK(os);
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1; cfg.log_to_stderr = 0; cfg.mmio_dwords = 1u << 16;
        phx_os_sim_configure(os, &cfg);
        phx_os_sim_mmio_hook(os, kRegInvEng17Ack, [](void *u) -> uint32_t { return static_cast<VmDev *>(u)->ackAlways ? 0xFFFFu : 0u; },
                             nullptr, this);
        phx_os_sim_mmio_hook(os, kRegInvEng17Req, nullptr,
                             [](void *u, uint32_t v) { VmDev *d = static_cast<VmDev *>(u); d->tlbReq = v; d->tlbWrites++; }, this);
    }
    ~VmDev() { phx_os_ctx_destroy(os); }
};

struct FixedRetire : VmidLender::Retire {
    uint64_t r = ~0ull;
    uint64_t gpuRetired() const override { return r; }
};

// The reference model: what the tables should say. An entry that is absent is a leaf of 0.
struct Model { std::map<uint64_t, uint64_t> leaf; };

// Every modelled leaf is in the table, and no leaf in [kLo, kHi) exists that the model does not know.
static void checkTables(const Space &sp, const Model &m, uint64_t lo, uint64_t hi) {
    for (const auto &kv : m.leaf) CHECK_EQ(sp.readPte(kv.first), kv.second);
    uint64_t extra = 0;
    for (uint64_t va = lo; va < hi; va += kPageBytes)
        if (sp.readPte(va) && !m.leaf.count(va)) extra++;
    CHECK_EQ(extra, 0ull);
}

// A deadline 1 ms out: for the binds that should give up almost at once.
static uint64_t t1Ns(phx_os_ctx *os) { return phx_os_time_ns(os) + 1000000ull; }

// The expected leaf for a system page: the policy's own encoder, so the test never re-types its bits.
static uint64_t sysPte(uint64_t pagePhys) { return encode(pagePhys, kSysPage); }

static uint64_t pageOf(const phx_os_mem *mem, phx_os_ctx *os, uint64_t off) {
    struct phx_os_mem_info info;
    CHECK_EQ(phx_os_mem_info(os, mem, off, &info), 0);
    return info.phys;
}

int main() {
    VmDev d;
    // ---- 1. the one MTYPE policy: encode() IS the live constants, and decode() inverts it ------------------------
    CHECK_EQ(encode(0, kSysPage), kLiveSys);
    CHECK_EQ(encode(0, kLocalRw), kLiveRw);
    CHECK_EQ(encode(0, kLocalRead), kLiveRead);
    {
        const PteInfo i = decode(encode(0x123456789000ull, kLocalRw));
        CHECK_EQ(i.phys, 0x123456789000ull);
        CHECK(i.flags.valid && i.flags.exec && i.flags.read && i.flags.write);
        CHECK(!i.flags.sys && !i.flags.snooped);
        CHECK(i.flags.mtype == Mtype::M4);
        CHECK_EQ(decode(kLiveRead).flags.write, 0);
    }

    // ---- 2. a context is lent with tables reserved OUTSIDE the lock, and the walk never allocates -----------------
    Space sp;
    CHECK_EQ(sp.init(d.os), Status::Ok);
    phx_os_mutex *gpu = phx_os_mutex_alloc(d.os, "gpu", PHX_OS_RANK_GPU);
    // Allocating under a mutex is a contract violation. With strict mode off the sim records it instead of
    // aborting, and the allocation is REFUSED: so acquiring a context under gpuLock fails cleanly.
    {
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 0;
        phx_os_sim_configure(d.os, &cfg);
        phx_os_sim_reset_violation(d.os);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(sp.acquire(d.os, 16), Status::NoMemory);              // the chunk alloc was refused under the lock
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(sp.busy, false);                                       // ...and the context is left unlent
        CHECK_EQ(sp.chunk[0] == nullptr, true);
        const auto *v = phx_os_sim_last_violation(d.os);
        CHECK(v && v->kind == 2 && v->blocking_call && strcmp(v->blocking_call, "mem_alloc") == 0);
        cfg.strict_lock_order = 1;
        phx_os_sim_configure(d.os, &cfg);
        phx_os_sim_reset_violation(d.os);
    }
    // Outside any lock: fine, and idempotent. 1 + 4*16 = 65 tables = 5 chunks of 16.
    CHECK_EQ(sp.acquire(d.os, 16), Status::Ok);
    CHECK_EQ(sp.busy, true);
    CHECK_EQ(sp.prepare(16), Status::Ok);
    CHECK_EQ(sp.prepare(16), Status::Ok);
    const uint32_t chunksAfter16 = [&] { uint32_t n = 0; for (uint32_t k = 0; k < kPtChunks; k++) n += sp.chunk[k] != nullptr; return n; }();
    CHECK_EQ(chunksAfter16, 5u);
    CHECK_EQ(sp.reserved, 65u);
    CHECK_EQ(sp.capacityPages(), (kMaxTables - 65) / 4);
    CHECK_EQ(sp.prepare(kMaxTables), Status::NoResources);             // refused by the table budget, not by memory
    phx_os_mem *m = nullptr;
    CHECK_EQ(phx_os_mem_alloc(d.os, PHX_OS_MEM_SYS_PAGES, 32 * kPageBytes, kPageBytes, &m), 0);
    CHECK(m);
    // map 32 pages while gpuLock is held: only reads/writes of reserved tables, so the depth guard stays clean
    phx_os_mutex_lock(gpu);
    CHECK_EQ(sp.mapPages(0x100000000ull, m, 0, 32 * kPageBytes, kSysPage), Status::Ok);
    phx_os_mutex_unlock(gpu);
    CHECK(phx_os_sim_last_violation(d.os) == nullptr);
    CHECK_EQ(sp.readPte(0x100000000ull), sysPte(pageOf(m, d.os, 0)));
    // A sparse map that needs more tables than were reserved: refused mid-way, and NOTHING of it is left mapped.
    {
        // The contiguous map above spent its tables (root excluded): 2 directories, plus a leaf table for every
        // 2 MiB it touches. What is left of the reservation is what this sparse map may consume.
        const uint32_t free0 = sp.reserved - sp.used;
        CHECK(free0 >= 60 && free0 <= 62);
        uint64_t va = 0x200000000ull;
        Status st = Status::Ok;
        uint32_t done = 0;
        for (; st == Status::Ok && done < 200; done++) {
            phx_os_mutex_lock(gpu);
            st = sp.mapPages(va, m, 0, kPageBytes, kSysPage);
            phx_os_mutex_unlock(gpu);
            va += 512ull * kPageBytes;                                // the next leaf table
        }
        CHECK_EQ(st, Status::NoResources);
        // Pages 2 MiB apart under one pair of directories: the first creates those two directories AND its leaf,
        // every later one only its leaf. So one table per page exactly, and the walk stops at the reservation.
        CHECK_EQ(done, free0);
        CHECK_EQ(done, 61u);
        CHECK_EQ(sp.used, sp.reserved);
        CHECK_EQ(sp.readPte(va), 0ull);
        // growing the reservation is a prepare() (no lock held), after which the same map succeeds
        CHECK_EQ(sp.prepare(200), Status::Ok);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(sp.mapPages(va, m, 0, kPageBytes, kSysPage), Status::Ok);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(sp.readPte(va), sysPte(pageOf(m, d.os, 0)));
    }

    // Item 268: usedNow + need beyond kMaxTables is refused cleanly with NoResources instead of silently clamping
    // the reservation to kMaxTables and returning Ok (which failed late inside walk()). Nothing is reserved and
    // no table is handed out.
    {
        Space s2;
        CHECK_EQ(s2.init(d.os), Status::Ok);
        s2.used = kMaxTables - 2;
        s2.reserved = kMaxTables;
        CHECK_EQ(s2.prepareRange(0x400000000ull, 64ull << 20, s2.used), Status::NoResources);
        CHECK_EQ(s2.used, kMaxTables - 2);        // prepareRange reserves only; it hands no table out
        CHECK_EQ(s2.reserved, kMaxTables);        // unchanged: no silent clamp or growth
        // A range whose need fits under the cap is still accepted (usedNow + need <= kMaxTables).
        CHECK_EQ(s2.prepareRange(0x400000000ull, 4096, kMaxTables - 4), Status::Ok);
        s2.releaseChunks();
    }

    // ---- 3. the TLB flush says when the engine did not ack ---------------------------------------------------------
    d.ackAlways = false;
    phx_os_sim_step(d.os, 0);
    const uint64_t t0 = phx_os_time_ns(d.os);
    CHECK_EQ(tlbFlush(d.os, 8), Status::Timeout);
    CHECK_EQ(phx_os_time_ns(d.os) - t0, uint64_t(kTlbPollUs) * 1000ull);     // bounded: exactly 1000 us
    CHECK_EQ(d.tlbReq, 0x00F80000u | (1u << 8) | 1u);                         // the live request word
    d.ackAlways = true;
    CHECK_EQ(tlbFlush(d.os, 8), Status::Ok);
    CHECK_EQ(tlbFlush(d.os, 7), Status::BadArgument);                         // not a user VMID
    CHECK_EQ(tlbFlush(d.os, 16), Status::BadArgument);
    // vmBind's register sequence, verbatim
    {
        uint32_t regs[64] = {}, vals[64] = {};
        phx_os_sim_mmio_write_log(d.os, regs, vals, 64);                     // drain
        CHECK_EQ(vmidProgram(d.os, 8, 0x12345000ull), Status::Ok);
        const uint32_t n = phx_os_sim_mmio_write_log(d.os, regs, vals, 64);
        const uint32_t wantR[] = {kRegCtx0BaseLo + 16, kRegCtx0BaseLo + 17, kRegCtx0Cntl + 8, kRegCtx0StartLo + 16,
                                  kRegCtx0StartLo + 17, kRegCtx0EndLo + 16, kRegCtx0EndLo + 17, kRegInvEng17Req};
        const uint32_t wantV[] = {0x12345003u, 0, 0x01fffe07u, 0, 0, 0xffffffffu, 0xf, 0x00F80000u | (1u << 8) | 1u};
        CHECK_EQ(n, 8u);
        for (uint32_t i = 0; i < 8; i++) { CHECK_EQ(regs[i], wantR[i]); CHECK_EQ(vals[i], wantV[i]); }
    }

    // ---- 4. unmap, and a failed map rolls the WHOLE range back to zero --------------------------------------------
    phx_os_mutex_lock(gpu);
    CHECK_EQ(sp.unmap(0x100000000ull + 3 * kPageBytes, 4 * kPageBytes), Status::Ok);
    phx_os_mutex_unlock(gpu);
    CHECK_EQ(sp.readPte(0x100000000ull + 2 * kPageBytes) != 0ull, true);
    for (uint64_t p = 3; p < 7; p++) CHECK_EQ(sp.readPte(0x100000000ull + p * kPageBytes), 0ull);
    CHECK_EQ(sp.readPte(0x100000000ull + 7 * kPageBytes) != 0ull, true);
    // a map whose encoder refuses the 5th page: the first four must not survive
    {
        struct Refuse { uint64_t at; uint64_t base; } refuse{4 * kPageBytes, 0x300000000ull};
        auto enc = [](void *c, uint64_t off) -> uint64_t { Refuse *r = static_cast<Refuse *>(c); return off == r->at ? 0ull : encode(0x900000000ull + off, kSysPage); };
        phx_os_mutex_lock(gpu);
        CHECK_EQ(sp.mapEncoded(refuse.base, 0, 8 * kPageBytes, enc, &refuse), Status::Faulted);
        phx_os_mutex_unlock(gpu);
        for (uint64_t p = 0; p < 8; p++) CHECK_EQ(sp.readPte(refuse.base + p * kPageBytes), 0ull);
    }
    // (A map refused because the reserved tables run out, and the rollback it gets, is section 2's sparse map.)

    // ---- 4b. RC1: EVERY page-table write is flushed as a non-zero range, and a zero-byte flush FAILS ------------
    // On live 6CDF4F65 gpuvm.cpp called phx_os_cache_maint(..., FLUSH_LINE, p, 0) in a per-line loop: the backend's
    // `for (o = 0; o < 0; ...)` ran 0 clflush for a 64 MiB map, the GPU walked a stale root and CP stalled. These
    // assertions make that impossible to reintroduce silently: the sim counts every ranged flush and refuses 0.
    {
        Space s;
        CHECK_EQ(s.init(d.os), Status::Ok);
        phx_os_sim_cache_reset(d.os);
        CHECK_EQ(s.acquire(d.os, 16), Status::Ok);       // ensureTables: 5 chunks, each ONE 64 KiB range flush
        for (uint32_t k = 0; k < kPtChunks; k++) {
            if (!s.chunk[k]) continue;
            CHECK_EQ(phx_os_sim_cache_was_flushed(d.os, s.chunkKva[k], kPtChunkBytes), 1);
        }
        struct phx_os_sim_cache_counters st{};
        phx_os_sim_cache_stats(d.os, &st);
        CHECK_EQ(st.flush_line_calls, 5ull);
        CHECK_EQ(st.flush_line_bytes, 5ull * kPtChunkBytes);
        CHECK_EQ(st.flush_line_zero_refused, 0ull);

        phx_os_mem *big = nullptr;
        CHECK_EQ(phx_os_mem_alloc(d.os, PHX_OS_MEM_SYS_PAGES, 64ull << 20, kPageBytes, &big), 0);
        const uint64_t kPages64M = (64ull << 20) / kPageBytes;      // 16384 leaves
        phx_os_sim_cache_reset(d.os);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.mapPages(0x800000000ull, big, 0, 64ull << 20, kSysPage), Status::Ok);
        phx_os_mutex_unlock(gpu);
        struct phx_os_sim_cache_counters ms{};
        phx_os_sim_cache_stats(d.os, &ms);
        CHECK(ms.flush_line_calls >= kPages64M);                    // one 8-byte flush per leaf PTE...
        CHECK(ms.flush_line_bytes >= kPages64M * sizeof(uint64_t));
        CHECK(ms.flush_line_calls >= kPages64M + 2);                // ...plus the directory PDEs on the way
        CHECK_EQ(ms.flush_line_zero_refused, 0ull);

        phx_os_sim_cache_reset(d.os);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.unmap(0x800000000ull, 64ull << 20), Status::Ok);
        phx_os_mutex_unlock(gpu);
        phx_os_sim_cache_stats(d.os, &ms);
        CHECK(ms.flush_line_calls >= kPages64M);                    // every cleared PTE was flushed
        CHECK(ms.flush_line_bytes >= kPages64M * sizeof(uint64_t));
        CHECK_EQ(ms.flush_line_zero_refused, 0ull);

        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.mapPages(0x900000000ull, big, 0, 4 * kPageBytes, kSysPage), Status::Ok);
        phx_os_mutex_unlock(gpu);
        phx_os_sim_cache_reset(d.os);
        CHECK_EQ(s.revokePhys(0, ~0ull), 4u);                       // the four leaves just mapped
        phx_os_sim_cache_stats(d.os, &ms);
        CHECK_EQ(ms.flush_line_calls, 4ull);
        CHECK_EQ(ms.flush_line_bytes, 4ull * sizeof(uint64_t));
        CHECK_EQ(ms.flush_line_zero_refused, 0ull);

        // The primitive itself: a 0-byte ranged flush is an ERROR (it used to be a silent success and 0 clflush).
        phx_os_sim_cache_reset(d.os);
        uint64_t dummy = 0;
        CHECK_EQ(phx_os_cache_maint(d.os, PHX_OS_CACHE_FLUSH_LINE, &dummy, 0), 1);
        CHECK_EQ(phx_os_cache_maint(d.os, PHX_OS_CACHE_WB_INV, &dummy, 0), 1);
        phx_os_sim_cache_stats(d.os, &ms);
        CHECK_EQ(ms.flush_line_zero_refused, 1ull);
        CHECK_EQ(ms.wb_inv_zero_refused, 1ull);
        CHECK_EQ(ms.flush_line_calls, 0ull);
        CHECK_EQ(ms.wb_inv_calls, 0ull);
        phx_os_mem_free(d.os, big);
        s.releaseChunks();
        CHECK(phx_os_sim_last_violation(d.os) == nullptr);
    }

    // ---- 4c. A BOUND Space (hw != 0) drives the eng17 invalidation after every table mutation -------------------
    // mapSys/mapUma/unmapRange/vmidFree all run `if (s->hw) tlbFlush(os_, s->hw)` after the walk (their four call
    // sites are asserted structurally in test_v2_abi_parity). Here the core contract is exercised directly: each
    // mutation followed by that flush writes kRegInvEng17Req with the live request word, the way the shell does.
    {
        Space s;
        CHECK_EQ(s.init(d.os), Status::Ok);
        CHECK_EQ(s.acquire(d.os, 8), Status::Ok);
        phx_os_mem *m2 = nullptr;
        CHECK_EQ(phx_os_mem_alloc(d.os, PHX_OS_MEM_SYS_PAGES, 8 * kPageBytes, kPageBytes, &m2), 0);
        auto encLocalRw = [](void *, uint64_t off) -> uint64_t { return encode(0x900000000ull + off, kLocalRw); };
        s.hw = 8;
        const uint32_t want = 0x00F80000u | (1u << 8) | 1u;   // the live eng17 request word for VMID 8
        d.tlbWrites = 0; d.tlbReq = 0;
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.mapPages(0xa00000000ull, m2, 0, kPageBytes, kSysPage), Status::Ok);      // mapSys
        if (s.hw) (void)tlbFlush(d.os, s.hw);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(d.tlbWrites, 1u); CHECK_EQ(d.tlbReq, want);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.mapEncoded(0xa10000000ull, 0, kPageBytes, encLocalRw, nullptr), Status::Ok);   // mapUma
        if (s.hw) (void)tlbFlush(d.os, s.hw);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(d.tlbWrites, 2u); CHECK_EQ(d.tlbReq, want);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.unmap(0xa00000000ull, kPageBytes), Status::Ok);                          // unmapRange
        if (s.hw) (void)tlbFlush(d.os, s.hw);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(d.tlbWrites, 3u); CHECK_EQ(d.tlbReq, want);
        phx_os_mutex_lock(gpu);
        const uint32_t hw = s.hw;                                                          // vmidFree's order
        s.resetTables();
        if (hw) (void)tlbFlush(d.os, hw);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(d.tlbWrites, 4u); CHECK_EQ(d.tlbReq, want);
        CHECK_EQ(s.hw, 0u);
        phx_os_mem_free(d.os, m2);
        s.releaseChunks();
    }

    // ---- 5. revokePhys clears LEAVES into a physical range and never a directory ----------------------------------
    {
        Space s;
        CHECK_EQ(s.init(d.os), Status::Ok);
        CHECK_EQ(s.acquire(d.os, 4), Status::Ok);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.mapPages(0x600000000ull, m, 0, 4 * kPageBytes, kSysPage), Status::Ok);
        phx_os_mutex_unlock(gpu);
        const uint64_t p0 = pageOf(m, d.os, 0), p3 = pageOf(m, d.os, 3 * kPageBytes);
        // revoke the middle two pages' physical range
        CHECK_EQ(s.revokePhys(p0 + kPageBytes, p3), 2u);
        CHECK_EQ(s.readPte(0x600000000ull) != 0ull, true);
        CHECK_EQ(s.readPte(0x600000000ull + kPageBytes), 0ull);
        CHECK_EQ(s.readPte(0x600000000ull + 2 * kPageBytes), 0ull);
        CHECK_EQ(s.readPte(0x600000000ull + 3 * kPageBytes) != 0ull, true);
        // the directory above the revoked pages is intact: a fresh map there works and reaches the right leaf
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.mapPages(0x600000000ull + kPageBytes, m, 0, kPageBytes, kSysPage), Status::Ok);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(s.readPte(0x600000000ull + kPageBytes), sysPte(p0));
        // a directory's PDE (child | 7) can never be revoked: revoke the page-table pages themselves
        uint64_t n = 0;
        for (uint32_t k = 0; k < kPtChunks && s.chunk[k]; k++) n += s.revokePhys(s.chunkPhys[k], s.chunkPhys[k] + kPtChunkBytes);
        CHECK_EQ(n, 0u);
        // remap, then reset: every leaf is gone and the context is unlent
        s.revokePhys(p0 + kPageBytes, p3);
        phx_os_mutex_lock(gpu);
        s.resetTables();
        phx_os_mutex_unlock(gpu);
        CHECK(!s.busy);
        for (uint64_t p = 0; p < 4; p++) CHECK_EQ(s.readPte(0x600000000ull + p * kPageBytes), 0ull);
        // reused: empty, and a new map lands where it should
        CHECK_EQ(s.acquire(d.os, 4), Status::Ok);
        phx_os_mutex_lock(gpu);
        CHECK_EQ(s.mapPages(0x600000000ull + 3 * kPageBytes, m, kPageBytes, kPageBytes, kSysPage), Status::Ok);
        phx_os_mutex_unlock(gpu);
        CHECK_EQ(s.readPte(0x600000000ull + 3 * kPageBytes), sysPte(pageOf(m, d.os, kPageBytes)));
        CHECK_EQ(s.readPte(0x600000000ull), 0ull);
        // releaseChunks() and resetTables() are separate for a reason: the second writes tables the GPU may
        // still read, so it runs under gpuLock; the first frees memory, so it must run with NO lock held.
        phx_os_mutex_lock(gpu);
        s.resetTables();
        phx_os_mutex_unlock(gpu);
        uint32_t o0 = 0; uint64_t b0 = 0;
        phx_os_sim_leaks(d.os, &o0, &b0);
        s.releaseChunks();
        CHECK(phx_os_sim_last_violation(d.os) == nullptr);
        uint32_t o1 = 0; uint64_t b1 = 0;
        phx_os_sim_leaks(d.os, &o1, &b1);
        CHECK_EQ(o0 - o1, 2u);                   // exactly the two chunks this context owned
    }

    // ---- 6. the VMID lender (= vmBind / hwv[8]) -----------------------------------------------------------------
    // Each scenario starts from a lender reset to a known state, so no expectation depends on a trace carried
    // over from the step before. What is checked is the live vmBind's rule:
    //   a context keeps the VMID it has; a free VMID is taken first; otherwise the LEAST RECENTLY USED VMID
    //   whose last submission has retired (lastSeq <= gpuRetired) is taken; otherwise wait, bounded.
    {
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 0;                 // the bind's spin is legal under gpuLock; the delays stay short
        phx_os_sim_configure(d.os, &cfg);
        FixedRetire fr;
        Space cs[kMaxCtx];
        VmidLender lender;
        for (uint32_t i = 0; i < kMaxCtx; i++) { CHECK_EQ(cs[i].init(d.os), Status::Ok); CHECK_EQ(cs[i].acquire(d.os, 1), Status::Ok); }
        lender.init(d.os, cs, &fr);
        Status st = Status::Ok;
        auto reset = [&]() {
            for (uint32_t c = 1; c <= kMaxCtx; c++) lender.release(c);
            lender.init(d.os, cs, &fr);
            fr.r = ~0ull;
        };
        auto fillAll = [&]() {          // ctx 1..8 bound to VMID 8..15, in order
            for (uint32_t i = 1; i <= kNumHwVmids; i++) { CHECK_EQ(lender.bind(i, 0, &st), kFirstHwVmid + i - 1); CHECK_EQ(st, Status::Ok); }
        };

        // 6a. argument checks
        CHECK_EQ(lender.bind(0, 0, &st), 0u); CHECK_EQ(st, Status::BadArgument);
        CHECK_EQ(lender.bind(kMaxCtx + 1, 0, &st), 0u); CHECK_EQ(st, Status::BadArgument);
        CHECK_EQ(lender.bind(1, 0, &st), 8u);       // a fresh context gets the first free VMID
        cs[4].busy = false;                         // a context that is not lent cannot be bound
        CHECK_EQ(lender.bind(5, 0, &st), 0u); CHECK_EQ(st, Status::BadArgument);
        cs[4].busy = true;

        // 6b. a bound context keeps its VMID, and nothing is reprogrammed (vmBind's early return)
        reset(); fillAll();
        d.tlbWrites = 0;
        CHECK_EQ(lender.bind(3, 0, &st), 10u); CHECK_EQ(st, Status::Ok);
        CHECK_EQ(d.tlbWrites, 0u);
        CHECK_EQ(lender.vmidOf(3), 10u); CHECK_EQ(lender.ctxOf(10), 3u);

        // 6c. THE RULE: takeable exactly when lastSeq <= gpuRetired; the taken one is the least recently used.
        reset(); fillAll();                         // use order 8, 9, ..., 15 (8 is the oldest)
        for (uint32_t v = 8; v <= 15; v++) lender.noteSeq(v, 100 + v);   // every VMID has a submission, 108..115
        fr.r = 107;                                 // none retired
        CHECK_EQ(lender.bind(9, t1Ns(d.os), &st), 0u); CHECK_EQ(st, Status::Timeout);
        fr.r = 110;                                 // exactly 8 (108), 9 (109), 10 (110) have retired
        CHECK_EQ(lender.bind(9, 0, &st), 8u);       // the oldest-used retired one
        CHECK_EQ(st, Status::Ok);
        CHECK_EQ(lender.ctxOf(8), 9u); CHECK_EQ(lender.vmidOf(1), 0u);
        CHECK_EQ(lender.bind(3, 0, &st), 10u); CHECK_EQ(st, Status::Ok);   // ctx 3 still holds 10: unchanged
        CHECK_EQ(lender.bind(1, 0, &st), 9u);       // ctx 1 lost 8; next-oldest retired is 9 (ctx 2)
        CHECK_EQ(st, Status::Ok);
        CHECK_EQ(lender.vmidOf(3), 10u);            // 10 is retired but still ctx 3's: nobody else asked
        // 11..15 are NOT retired (seq 111..115 > 110): the only retired VMIDs are held by live contexts that
        // just used them, so... they ARE takeable by the rule. Give 8, 9, 10 work the GPU has not reached, so
        // that nothing is takeable, and the bind must time out.
        lender.noteSeq(8, 9000); lender.noteSeq(9, 9001); lender.noteSeq(10, 9002);
        const uint64_t tb = phx_os_time_ns(d.os);
        CHECK_EQ(lender.bind(2, 0, &st), 0u); CHECK_EQ(st, Status::Timeout);
        CHECK(phx_os_time_ns(d.os) - tb > 1900000000ull && phx_os_time_ns(d.os) - tb < 2100000000ull);   // the live ~2 s
        CHECK_EQ(lender.ctxOf(12), 5u); CHECK_EQ(lender.ctxOf(15), 8u);   // the running ones were never taken

        // 6d. a deadline shorter than the budget is honoured
        reset(); fillAll();
        for (uint32_t v = 8; v <= 15; v++) lender.noteSeq(v, 100 + v);
        fr.r = 0;
        const uint64_t t1 = phx_os_time_ns(d.os);
        CHECK_EQ(lender.bind(9, t1 + 1000000ull, &st), 0u); CHECK_EQ(st, Status::Timeout);
        CHECK(phx_os_time_ns(d.os) - t1 <= 1100000ull);

        // 6e. a released VMID is free and is handed out as such, before any victim is considered
        reset(); fillAll();
        for (uint32_t v = 8; v <= 15; v++) lender.noteSeq(v, 100 + v);
        fr.r = 0;
        lender.release(6);
        CHECK_EQ(lender.ctxOf(13), 0u); CHECK_EQ(lender.vmidOf(6), 0u);
        CHECK_EQ(lender.bind(9, 0, &st), 13u); CHECK_EQ(st, Status::Ok);
        CHECK_EQ(lender.ctxOf(13), 9u);

        // 6f. a TLB flush that is not acked is a FAILED bind, never a half-bind
        reset(); fillAll();
        d.ackAlways = false;
        CHECK_EQ(lender.bind(9, t1Ns(d.os), &st), 0u); CHECK_EQ(st, Status::Timeout);
        CHECK_EQ(lender.ctxOf(8), 0u);              // nothing was left bound...
        CHECK_EQ(lender.vmidOf(9), 0u);
        d.ackAlways = true;
        CHECK_EQ(lender.bind(9, 0, &st), 8u); CHECK_EQ(st, Status::Ok);
        CHECK_EQ(lender.ctxOf(8), 9u);

        // release every context: all eight VMIDs are free again
        reset();
        for (uint32_t i = 0; i < kNumHwVmids; i++) CHECK_EQ(lender.ctxOf(kFirstHwVmid + i), 0u);
        struct phx_os_sim_config strict{};
        strict.strict_lock_order = 1;
        phx_os_sim_configure(d.os, &strict);
        phx_os_sim_reset_violation(d.os);
        for (uint32_t i = 0; i < kMaxCtx; i++) cs[i].releaseChunks();
    }

    // ---- 7. model-based random ops -------------------------------------------------------------------------------
    {
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1;
        phx_os_sim_configure(d.os, &cfg);
        VmDev d2;
        Space s;
        CHECK_EQ(s.init(d2.os), Status::Ok);
        CHECK_EQ(s.acquire(d2.os, 512), Status::Ok);
        Model model;
        uint64_t rng = 0x2545F4914F6CDD1Dull;
        auto next = [&]() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
        // 64 buffers of 64 pages, scattered over the fake physical space
        phx_os_mem *bufs[64];
        for (int i = 0; i < 64; i++) CHECK_EQ(phx_os_mem_alloc(d2.os, PHX_OS_MEM_SYS_PAGES, 64 * kPageBytes, kPageBytes, &bufs[i]), 0);
        phx_os_mutex *g2 = phx_os_mutex_alloc(d2.os, "gpu", PHX_OS_RANK_GPU);
        phx_os_mutex_lock(g2);
        uint64_t maps = 0, unmaps = 0, refused = 0;
        const uint64_t kBase = 0x1000000000ull, kSpan = 2048 * kPageBytes;
        for (int i = 0; i < 20000; i++) {
            const uint64_t roll = next() % 100;
            phx_os_mem *mem = bufs[next() % 64];
            // sparse VAs: the page index within the span may jump by 511 pages so many leaf tables are touched
            const uint64_t va = kBase + (next() % kSpan / kPageBytes) * kPageBytes;
            if (roll < 55) {
                const uint32_t pages = 1u << (next() % 4);
                if ((va - kBase) + pages * kPageBytes > kSpan) { refused++; continue; }
                const uint64_t off = (next() % (64 / pages)) * pages * kPageBytes;
                const Status st = s.mapPages(va, mem, off, pages * kPageBytes, kSysPage);
                CHECK(st == Status::Ok || st == Status::NoResources);
                if (st == Status::Ok) {
                    maps++;
                    for (uint32_t p = 0; p < pages; p++) model.leaf[va + p * kPageBytes] = sysPte(pageOf(mem, d2.os, off + p * kPageBytes));
                } else {
                    refused++;
                }
            } else if (roll < 90) {
                const uint32_t pages = 1u << (next() % 4);
                if ((va - kBase) + pages * kPageBytes > kSpan) { refused++; continue; }
                CHECK_EQ(s.unmap(va, pages * kPageBytes), Status::Ok);
                unmaps++;
                for (uint32_t p = 0; p < pages; p++) model.leaf.erase(va + p * kPageBytes);
            } else {
                checkTables(s, model, kBase, kBase + kSpan);
            }
            if (i % 997 == 0) phx_os_cache_maint(d2.os, PHX_OS_CACHE_WC_DRAIN, nullptr, 0);
        }
        checkTables(s, model, kBase, kBase + kSpan);
        phx_os_mutex_unlock(g2);
        phx_os_mutex_free(g2);
        CHECK(maps > 2000 && unmaps > 1000);
        s.releaseChunks();
        for (int i = 0; i < 64; i++) phx_os_mem_free(d2.os, bufs[i]);
        uint32_t objs = 1; uint64_t bytes = 1;
        phx_os_sim_leaks(d2.os, &objs, &bytes);
        CHECK_EQ(objs, 0u); CHECK_EQ(bytes, 0ull);
        printf("  model: %llu maps, %llu unmaps, %llu refused (budget), %zu leaves live\n",
               (unsigned long long)maps, (unsigned long long)unmaps, (unsigned long long)refused, model.leaf.size());
    }

    phx_os_mem_free(d.os, m);
    phx_os_mutex_free(gpu);
    sp.releaseChunks();
    uint32_t objs = 1; uint64_t bytes = 1;
    phx_os_sim_leaks(d.os, &objs, &bytes);
    CHECK_EQ(objs, 0u); CHECK_EQ(bytes, 0ull);
    printf("test_gpuvm: OK\n");
    return 0;
}
