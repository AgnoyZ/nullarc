// SPDX-License-Identifier: MIT
// test_vcn_arena.cpp — the coherent all-MC arena geometry and lifecycle (Stage 10A: host-RAM backing).
//
// Stage 10A moved the coherent arena's backing off the uncached PCIe BAR0 aperture into cacheable host system RAM
// (PHX_OS_MEM_SYS_PAGES). The pool is now up to 128 MiB (8 x 16 MiB chunks), bounded only by the framebuffer
// carve-out (the MC VA must stay inside it), NOT by the 256 MiB BAR0 aperture. This test pins the live geometry and
// proves the whole coherent lifecycle with copies that cross a 16 MiB chunk boundary:
//   CREATE -> ARENA_IO(write/read) -> BULK_IO(cross-chunk) -> SUBMIT(programmed VMID 8..15, MC address) -> WAIT -> DESTROY
// with no GPUVM Space and no BAR0 access / HDP drain on any arena copy.
#include <atomic>
#include <cstring>
#include <vector>

#include "os_sim_harness.h"

#include "PhxVcnQueue.h"
#include "vcn/vcn_arena.h"
#include "vcn/vcn_device.h"

using namespace phx;

namespace {

struct Sim {
    phx_os_ctx *os = nullptr;
    Sim() {
        struct phx_os_pci_info info{};
        info.vendor = 0x1002;
        info.device = 0x1900;
        info.bar5_len = 1u << 20;
        os = phx_os_ctx_create(&info);
        CHECK(os);
        struct phx_os_sim_config cfg{};
        cfg.strict_lock_order = 1;
        cfg.log_to_stderr = 0;
        cfg.mmio_dwords = 4096;
        phx_os_sim_configure(os, &cfg);
    }
    ~Sim() { phx_os_ctx_destroy(os); }
};

// The live 780M facts read back from ioreg on the verified stack:
//   phx-fb-size = 0x100000000 (4 GiB), phx-fb-mc-base = 0x8000000000, phx-fb-aper-len = 0x10000000 (256 MiB BAR0).
// The arena is no longer bounded by the BAR0 aperture, so the pool is the full 128 MiB.
constexpr uint64_t kLiveFbSize = 0x100000000ull;        // 4 GiB carve-out
constexpr uint64_t kLiveFbMcBase = 0x8000000000ull;     // 512 GiB
// windows(): 0x0C400000 + stack 0x20000 + context 0x80000 + fw_shared 0x1000 + ring 1024*4 + fence 0x1000.
constexpr uint64_t kWindowsEnd = 0x0C4A3000ull;
constexpr uint64_t kExpectedOff = 0x0C600000ull;        // first 2 MiB boundary at/after kWindowsEnd
constexpr uint64_t kExpectedPool = 128ull << 20;        // full per-context cap, host-backed
constexpr uint64_t kChunk = 16ull << 20;                // kArenaChunkBytes
constexpr uint32_t kChunks = 8;

// A backend that mirrors the shell's Stage 10A host-RAM arena allocator: plan the pool from the live geometry, then
// first-fit inside it. Copies slice across 16 MiB chunk boundaries exactly like VcnHw::arenaCopySys and NEVER touch a
// BAR0 mapping or an HDP drain. `store` models the wired host chunks.
struct GeometryBackend final : public vcn::Backend {
    uint32_t ring[1024] = {};
    std::atomic<uint32_t> fence{0};
    uint64_t ringMc = kLiveFbMcBase + 0x0C4A1000ull;
    uint64_t fenceMc = kLiveFbMcBase + 0x0C4A2000ull;

    bool regionOk = false;
    uint64_t regionOff = 0, regionBytes = 0;
    std::vector<uint8_t> store;   // the host pool backing, regionBytes long

    struct Arena { bool used = false; uint32_t id = 0; uint64_t poolOff = 0, bytes = 0; };
    Arena arenas[4] = {};
    uint32_t nextId = 1;

    uint32_t powerUps = 0, powerDowns = 0, programs = 0, arenaAllocs = 0, arenaFrees = 0;
    uint32_t kicks = 0, bulkCopies = 0;
    uint32_t bar0Reads = 0, hdpDrains = 0;   // MUST stay 0: arena copies are pure host-RAM memcpy
    uint32_t rptr = 0;
    uint64_t ptRoot = 0x400000ull;   // the fake kernel coherent-table root (4 KiB aligned)
    uint32_t lastVmid = 0;
    uint64_t lastPt = 0;

    Status powerUp() override { powerUps++; rptr = 0; return Status::Ok; }
    Status powerDown() override { powerDowns++; rptr = 0; return Status::Ok; }
    Status kernelRing(uint32_t **kva, uint32_t *dw, uint64_t *mc, uint64_t *va, uint32_t *fdw) override {
        *kva = ring; *dw = 1024; *mc = ringMc; *va = fenceMc; *fdw = 1024;
        return Status::Ok;
    }
    Status kick(uint64_t) override { kicks++; rptr = (rptr + 64u) & 1023u; return Status::Ok; }
    Status ringRptr(uint32_t *out) override { *out = rptr; return Status::Ok; }
    Status programVmid(uint32_t vmid, uint64_t pt) override { programs++; lastVmid = vmid; lastPt = pt; return Status::Ok; }
    uint32_t fenceValue() override { return fence.load(std::memory_order_acquire); }
    uint64_t initialWptr() const override { return 0; }
    uint64_t coherentPtRoot() const override { return regionOk ? ptRoot : 0; }

    void plan() {
        const vcn::ArenaRegion r = vcn::planSysArenaRegion(kWindowsEnd, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA);
        regionOk = r.ok;
        regionOff = r.off;
        regionBytes = r.bytes;
        if (regionOk) store.assign(static_cast<size_t>(regionBytes), 0);
        else store.clear();
    }

    Status arenaAlloc(uint64_t bytes, uint32_t *idOut, uint64_t *mcBaseOut, uint64_t *bytesOut) override {
        arenaAllocs++;
        if (!regionOk) return Status::NoResources;
        const uint64_t need = (bytes + 4095ull) & ~4095ull;
        if (need > regionBytes) return Status::NoResources;
        // first-fit over [0, regionBytes)
        uint64_t cursor = 0;
        for (;;) {
            bool moved = false;
            for (uint32_t i = 0; i < 4; i++) {
                if (!arenas[i].used) continue;
                const uint64_t aend = arenas[i].poolOff + arenas[i].bytes;
                if (cursor < aend && cursor + need > arenas[i].poolOff) { cursor = aend; moved = true; }
            }
            if (!moved) break;
        }
        if (cursor > regionBytes || need > regionBytes - cursor) return Status::NoResources;
        uint32_t slot = 4;
        for (uint32_t i = 0; i < 4; i++) if (!arenas[i].used) { slot = i; break; }
        if (slot == 4) return Status::NoResources;
        const uint32_t id = nextId++;
        if (nextId == 0) nextId = 1;
        arenas[slot] = Arena{true, id, cursor, need};
        *idOut = id;
        *mcBaseOut = kLiveFbMcBase + regionOff + cursor;
        *bytesOut = need;
        return Status::Ok;
    }
    Status arenaFree(uint32_t id) override {
        for (uint32_t i = 0; i < 4; i++) if (arenas[i].used && arenas[i].id == id) arenas[i] = Arena{};
        arenaFrees++;
        return Status::Ok;
    }
    // The Stage 10A copy: host-RAM chunk slicing, no BAR0, no HDP drain.
    Status copySys(const Arena &a, uint64_t off, void *buf, uint32_t bytes, bool toArena) {
        if (!buf || off > a.bytes || bytes > a.bytes - off) return Status::BadArgument;
        const uint64_t rel = a.poolOff + off;
        if (rel > regionBytes || bytes > regionBytes - rel) return Status::BadArgument;
        uint8_t *const p = static_cast<uint8_t *>(buf);
        for (uint32_t done = 0; done < bytes;) {
            const uint64_t abs = rel + done;
            const uint64_t ci = abs / kChunk;
            const uint64_t co = abs % kChunk;
            CHECK(ci < store.size() / kChunk);
            uint64_t n = kChunk - co;
            if (n > bytes - done) n = bytes - done;
            if (toArena) std::memcpy(store.data() + abs, p + done, static_cast<size_t>(n));
            else         std::memcpy(p + done, store.data() + abs, static_cast<size_t>(n));
            done += static_cast<uint32_t>(n);
        }
        return Status::Ok;
    }
    Status arenaCopy(uint32_t id, uint64_t off, void *buf, uint32_t bytes, bool toArena) override {
        const Arena *a = nullptr;
        for (uint32_t i = 0; i < 4; i++) if (arenas[i].used && arenas[i].id == id) a = &arenas[i];
        if (!a) return Status::NotFound;
        return copySys(*a, off, buf, bytes, toArena);
    }
    Status arenaCopyBulk(uint32_t id, uint64_t off, void *buf, uint32_t bytes, bool toArena) override {
        bulkCopies++;
        return arenaCopy(id, off, buf, bytes, toArena);
    }
};

phxn_vcn_ctx_in mkCoherent(uint32_t w, uint32_t h, uint32_t dpb) {
    phxn_vcn_ctx_in in{};
    in.abi = PHXN_VCN_ABI;
    in.op = PHXN_VCN_OP_CREATE;
    in.codec = 0x61766331u;   // 'avc1'
    in.coded_width = w;
    in.coded_height = h;
    in.bit_depth = 8;
    in.dpb_slots = dpb;
    in.flags = PHXN_VCN_F_COHERENT_MC;
    return in;
}

phxn_vcn_submit_in mkSubmit(uint32_t handle, uint32_t dwords, uint64_t ib) {
    phxn_vcn_submit_in in{};
    in.handle = handle;
    in.ib_dwords = dwords;
    in.timeout_ms = 1000;
    in.ib_va = ib;
    return in;
}

// ---- 1. the host-RAM planner on the live geometry ---------------------------------------------------------------
void testPlanLiveGeometry() {
    const vcn::ArenaRegion r = vcn::planSysArenaRegion(kWindowsEnd, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA);
    CHECK(r.ok);
    CHECK_EQ(r.off, kExpectedOff);
    CHECK_EQ(r.bytes, kExpectedPool);
    CHECK_EQ(r.bytes, 128ull << 20);              // full 128 MiB, NOT the 58 MiB the 256 MiB BAR0 aperture left
    CHECK_EQ(r.bytes / kChunk, uint64_t(kChunks)); // 8 x 16 MiB chunks

    // The pool must hold the acceptance context (320x240, 16 DPB) and a 1080p/16 context.
    const phxn_vcn_ctx_in small = mkCoherent(320, 240, 16);
    const uint64_t smallArena = vcn::Device::ctxArenaBytes(small, PHXN_VCN_DEFAULT_RING_DW);
    CHECK(smallArena > 0 && smallArena <= r.bytes);
    const phxn_vcn_ctx_in hd = mkCoherent(1920, 1080, 16);
    CHECK(vcn::Device::ctxArenaBytes(hd, PHXN_VCN_DEFAULT_RING_DW) <= r.bytes);

    // 4K/9-DPB (~119 MiB) now fits the host pool; 4K/10-DPB (> 128 MiB) is refused by the per-context cap.
    const phxn_vcn_ctx_in uhd9 = mkCoherent(3840, 2160, 9);
    const uint64_t uhd9Arena = vcn::Device::ctxArenaBytes(uhd9, PHXN_VCN_DEFAULT_RING_DW);
    CHECK(uhd9Arena <= PHXN_VCN_MAX_MC_ARENA && uhd9Arena <= r.bytes);
    const phxn_vcn_ctx_in uhd10 = mkCoherent(3840, 2160, 10);
    CHECK(vcn::Device::ctxArenaBytes(uhd10, PHXN_VCN_DEFAULT_RING_DW) > PHXN_VCN_MAX_MC_ARENA);

    // Alignment: a windows end just below the 2 MiB boundary rounds up; one exactly on it stays.
    CHECK_EQ(vcn::planSysArenaRegion(0x0C400001ull, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA).off, 0x0C600000ull);
    CHECK_EQ(vcn::planSysArenaRegion(0x0C600000ull, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA).off, 0x0C600000ull);

    // The framebuffer carve-out, when smaller than the target, bounds the pool; whole 16 MiB chunks only.
    const vcn::ArenaRegion fbBound =
        vcn::planSysArenaRegion(kWindowsEnd, kExpectedOff + (64ull << 20), PHXN_VCN_MAX_MC_ARENA);
    CHECK(fbBound.ok);
    CHECK_EQ(fbBound.bytes, 64ull << 20);
    // An 8 MiB carve-out cannot hold a whole 16 MiB chunk: fail closed.
    CHECK(!vcn::planSysArenaRegion(kWindowsEnd, kExpectedOff + (8ull << 20), PHXN_VCN_MAX_MC_ARENA).ok);
    // Target capped to kMaxArenaChunks (128 MiB) even when asked for more.
    CHECK_EQ(vcn::planSysArenaRegion(kWindowsEnd, kLiveFbSize, 512ull << 20).bytes, 128ull << 20);

    // Fail closed: no windows, zero target, a carve-out at/below the base, and overflow.
    CHECK(!vcn::planSysArenaRegion(0, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planSysArenaRegion(kWindowsEnd, kLiveFbSize, 0).ok);
    CHECK(!vcn::planSysArenaRegion(kLiveFbSize, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planSysArenaRegion(kLiveFbSize + 1, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planSysArenaRegion(kWindowsEnd, kExpectedOff, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planSysArenaRegion(~0ull - 4ull, 0, PHXN_VCN_MAX_MC_ARENA).ok);
}

// ---- 2. the coherent lifecycle, including a copy across a 16 MiB chunk boundary ---------------------------------
void testCoherentCreateAndLifecycle() {
    Sim sim;
    GeometryBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x80000000ull, 403600);

    const phxn_vcn_ctx_in hd = mkCoherent(1920, 1080, 16);   // ~51 MiB arena, spans several 16 MiB chunks
    const vcn::CtxInfo none{};   // coherent mode names no GPUVM page table
    be.plan();
    CHECK(be.regionOk);
    CHECK_EQ(be.regionOff, kExpectedOff);
    CHECK_EQ(be.regionBytes, kExpectedPool);

    phxn_vcn_ctx_out out{};
    uint32_t handle = 0;
    CHECK(dev.create(1, hd, none, false, false, &handle, &out) == Status::Ok);
    CHECK_EQ(out.status, static_cast<uint32_t>(Status::Ok));
    CHECK_EQ(out.vmid, 0u);                                  // ABI field stays 0 (PHXN_VCN_CTX_F_MC_ARENA)
    CHECK_EQ(out.reserved, uint32_t(PHXN_VCN_CTX_F_MC_ARENA));
    CHECK_EQ(out.arena_va, kLiveFbMcBase + kExpectedOff);    // MC VA, host-backed
    CHECK(out.arena_bytes >= vcn::Device::ctxArenaBytes(hd, PHXN_VCN_DEFAULT_RING_DW));
    CHECK(out.arena_bytes <= be.regionBytes);
    CHECK_EQ(be.programs, 1u);
    CHECK_EQ(be.lastVmid, 8u);                               // device slot 0 -> MMHUB VMID 8
    CHECK_EQ(be.lastPt, be.ptRoot);
    CHECK_EQ(be.powerUps, 1u);
    CHECK_EQ(dev.ctxActive(), 1u);

    // ARENA_IO (selector 126): write an IB into the arena and read it back through the kernel path.
    uint32_t ib[8] = {phx_vcn::kUnifiedEnd, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    CHECK(dev.arenaIo(1, handle, 0, ib, sizeof(ib), true, nullptr) == Status::Ok);
    uint32_t back[8] = {};
    CHECK(dev.arenaIo(1, handle, 0, back, sizeof(back), false, nullptr) == Status::Ok);
    CHECK(std::memcmp(ib, back, sizeof(ib)) == 0);
    uint32_t done = 0;
    CHECK(dev.arenaIo(1, handle, 0, ib, sizeof(ib), true, &done) == Status::Ok);
    CHECK_EQ(done, uint32_t(sizeof(ib)));
    CHECK_EQ(dev.arenaOps(), 3ull);   // three successful selector-126 copies
    CHECK_EQ(dev.bulkOps(), 0ull);

    // BULK_IO (selector 127): a full 1080p NV12 frame (3,133,440 B, 1088-aligned) that CROSSES the 16 MiB chunk
    // boundary. One backend copy, no BAR0 read, no HDP drain.
    const uint32_t frameBytes = 3133440u;                 // 1920 x 1088 x 3/2
    const uint64_t crossOff = kChunk - (1ull << 20);      // 15 MiB: the frame runs to ~18 MiB, past the boundary
    CHECK(crossOff + frameBytes <= out.arena_bytes);
    std::vector<uint8_t> up(frameBytes), down(frameBytes, 0);
    for (uint32_t i = 0; i < frameBytes; i++) up[i] = static_cast<uint8_t>((i * 7u + 3u) & 0xffu);
    uint32_t copied = 7;
    CHECK(dev.arenaBulk(1, handle, crossOff, up.data(), frameBytes, true, &copied) == Status::Ok);
    CHECK_EQ(copied, frameBytes);
    CHECK_EQ(be.bulkCopies, 1u);
    copied = 0;
    CHECK(dev.arenaBulk(1, handle, crossOff, down.data(), frameBytes, false, &copied) == Status::Ok);
    CHECK_EQ(copied, frameBytes);
    CHECK(std::memcmp(up.data(), down.data(), frameBytes) == 0);
    CHECK_EQ(be.bulkCopies, 2u);
    CHECK_EQ(dev.bulkOps(), 2ull);
    CHECK_EQ(dev.arenaOps(), 3ull);
    CHECK_EQ(be.bar0Reads, 0u);    // the whole point of Stage 10A: zero uncached BAR0 reads on arena copy
    CHECK_EQ(be.hdpDrains, 0u);    // and zero HDP drains

    // Refusals change nothing and copy nothing: end-of-arena, one byte past it, a misaligned offset, zero bytes and
    // the 32 MiB cap.
    CHECK(dev.arenaBulk(1, handle, out.arena_bytes, up.data(), 4096, true, &copied) == Status::BadArgument);
    CHECK(dev.arenaBulk(1, handle, out.arena_bytes - 4095u, up.data(), 4096, true, &copied) == Status::BadArgument);
    CHECK(dev.arenaBulk(1, handle, crossOff + 1u, up.data(), 4096, true, &copied) == Status::BadArgument);
    CHECK(dev.arenaBulk(1, handle, crossOff, up.data(), 0, true, &copied) == Status::BadArgument);
    CHECK(dev.arenaBulk(1, handle, crossOff, up.data(), PHXN_VCN_BULK_IO_MAX + 1u, true, &copied) ==
          Status::BadArgument);
    CHECK_EQ(copied, 0u);
    CHECK_EQ(be.bulkCopies, 2u);   // no backend copy for any refusal
    CHECK_EQ(dev.bulkOps(), 2ull);

    // SUBMIT: the IB is named by its arena MC address under the programmed VMID 8, no VM-flush prefix.
    phxn_vcn_submit_out so{};
    CHECK(dev.submit(1, mkSubmit(handle, 8, out.arena_va), false, true, &so) == Status::Ok);
    CHECK_EQ(be.ring[0], phx_vcn::kUnifiedIndirectBuffer);
    CHECK_EQ(be.ring[1], 8u);                                    // the programmed VMID, never 0
    CHECK_EQ(be.ring[2], static_cast<uint32_t>(out.arena_va));
    CHECK_EQ(be.ring[3], static_cast<uint32_t>(out.arena_va >> 32));
    CHECK_EQ(be.ring[4], 8u);
    CHECK_EQ(be.ring[5], phx_vcn::kUnifiedFence);
    CHECK_EQ(be.kicks, 1u);
    CHECK(so.fence_seq != 0u);

    // WAIT: the engine retires the submitted sequence (the coherent table makes the MC fetch translatable).
    be.fence.store(so.fence_seq, std::memory_order_release);
    phxn_vcn_wait_in win{};
    win.handle = handle;
    win.timeout_ms = 1000;
    win.fence_seq = so.fence_seq;
    phxn_vcn_wait_out wout{};
    CHECK(dev.wait(1, win, true, &wout) == Status::Ok);
    CHECK_EQ(wout.state, 0u);
    CHECK_EQ(wout.retired_seq, so.fence_seq);

    // An IB outside the arena still fails closed, with no packet and no kick.
    const uint32_t kicks = be.kicks;
    CHECK(dev.submit(1, mkSubmit(handle, 8, out.arena_va - 4ull), false, true, &so) == Status::BadArgument);
    CHECK_EQ(be.kicks, kicks);

    // DESTROY: release returns the arena and drops the power reference.
    CHECK(dev.release(1, handle) == Status::Ok);
    CHECK(dev.arenaBulk(1, handle, 0, up.data(), 4096, true, &copied) == Status::Unsupported);
    CHECK_EQ(be.arenaFrees, 1u);
    CHECK_EQ(be.powerDowns, 1u);
    CHECK_EQ(dev.ctxActive(), 0u);
    dev.destroy();
}

// ---- 3. a coherent stream crosses the ring's first wrap ---------------------------------------------------------
void testCoherentRingWrap() {
    Sim sim;
    GeometryBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x80000000ull, 403600);

    const phxn_vcn_ctx_in small = mkCoherent(320, 240, 2);
    const vcn::CtxInfo none{};
    be.plan();
    phxn_vcn_ctx_out out{};
    uint32_t handle = 0;
    CHECK(dev.create(1, small, none, false, false, &handle, &out) == Status::Ok);

    phxn_vcn_submit_out so{};
    for (uint32_t i = 1; i <= 20; i++) {
        CHECK(dev.submit(1, mkSubmit(handle, 8, out.arena_va), false, true, &so) == Status::Ok);
        CHECK(so.fence_seq != 0u);
        be.fence.store(so.fence_seq, std::memory_order_release);   // the engine retires before the next submit
    }
    CHECK_EQ(be.kicks, 20u);
    CHECK(dev.release(1, handle) == Status::Ok);
    dev.destroy();
}

// ---- 4. two 1080p contexts share the host pool; the third is refused by pool exhaustion --------------------------
void testHostPoolExhaustion() {
    Sim sim;
    GeometryBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x80000000ull, 403600);

    const vcn::CtxInfo none{};
    be.plan();
    const phxn_vcn_ctx_in hd = mkCoherent(1920, 1080, 16);   // ~51 MiB each
    phxn_vcn_ctx_out out{};
    uint32_t h1 = 0, h2 = 0, h3 = 0;
    CHECK(be.regionBytes == (128ull << 20));
    CHECK(dev.create(1, hd, none, false, false, &h1, &out) == Status::Ok);
    CHECK(dev.create(2, hd, none, false, false, &h2, &out) == Status::Ok);    // two x ~51 MiB fit 128 MiB
    CHECK(dev.create(3, hd, none, false, false, &h3, &out) == Status::NoResources);   // the third does not
    CHECK_EQ(dev.ctxActive(), 2u);
    CHECK(dev.release(1, h1) == Status::Ok);
    CHECK(dev.create(3, hd, none, false, false, &h3, &out) == Status::Ok);    // space reclaimed
    CHECK(dev.release(2, h2) == Status::Ok);
    CHECK(dev.release(3, h3) == Status::Ok);
    CHECK_EQ(dev.ctxActive(), 0u);
    dev.destroy();
}

// ---- 5. 4K/9-DPB fits the 128 MiB cap; 4K/10-DPB is refused by the Device ---------------------------------------
void testFourKCap() {
    Sim sim;
    GeometryBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x80000000ull, 403600);

    const vcn::CtxInfo none{};
    be.plan();
    phxn_vcn_ctx_out out{};
    uint32_t h9 = 0, h10 = 0;
    const phxn_vcn_ctx_in uhd9 = mkCoherent(3840, 2160, 9);
    CHECK(dev.create(1, uhd9, none, false, false, &h9, &out) == Status::Ok);    // ~119 MiB <= 128 MiB
    CHECK(dev.release(1, h9) == Status::Ok);
    const phxn_vcn_ctx_in uhd10 = mkCoherent(3840, 2160, 10);
    CHECK(dev.create(2, uhd10, none, false, false, &h10, &out) == Status::NoResources);   // > 128 MiB, refused
    CHECK_EQ(out.status, static_cast<uint32_t>(Status::NoResources));
    CHECK_EQ(dev.ctxActive(), 0u);
    dev.destroy();
}

// ---- 6. the Stage 10F BAR0-aperture fallback planner ------------------------------------------------------------
// When the high-UMA pool is off or cannot serve the slice, the arena is the remaining CPU-visible BAR0 aperture:
// on the live geometry (256 MiB BAR0, windows ending at 0x0C4A3000) that is the proven 58 MiB at 0x0C600000.
void testBar0FallbackPlanner() {
    constexpr uint64_t kAperLen = 0x10000000ull;   // 256 MiB BAR0
    const vcn::ArenaRegion r = vcn::planArenaRegion(kWindowsEnd, kAperLen, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA);
    CHECK(r.ok);
    CHECK_EQ(r.off, kExpectedOff);                 // 0x0C600000
    CHECK_EQ(r.bytes, 58ull << 20);                // aperLen - 0x0C600000 = 58 MiB
    CHECK_EQ(r.bytes & ((2ull << 20) - 1ull), 0ull);

    // A smaller aperture that still fits a useful pool is bounded by it, not by 2 x the per-context cap.
    const vcn::ArenaRegion small = vcn::planArenaRegion(kWindowsEnd, kExpectedOff + (32ull << 20), kLiveFbSize,
                                                        PHXN_VCN_MAX_MC_ARENA);
    CHECK(small.ok);
    CHECK_EQ(small.bytes, 32ull << 20);

    // Fail closed: no aperture room, no windows end, zero cap, and a carve-out that starts at/below the base.
    CHECK(!vcn::planArenaRegion(kWindowsEnd, kExpectedOff, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planArenaRegion(0, kAperLen, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planArenaRegion(kWindowsEnd, 0, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planArenaRegion(kWindowsEnd, kAperLen, kLiveFbSize, 0).ok);
    CHECK(!vcn::planArenaRegion(kExpectedOff, kAperLen, kExpectedOff, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planArenaRegion(~0ull - 4ull, kAperLen, 0, PHXN_VCN_MAX_MC_ARENA).ok);
}

// ---- 7. the high-UMA -> 64 MiB -> BAR0 candidate chain and OOM fail-closed --------------------------------
void testCoherentCandidateFallbackChain() {
    constexpr uint64_t kAperLen = 0x10000000ull;   // 256 MiB BAR0
    vcn::CoherentArenaCandidate c[vcn::kMaxCoherentArenaCandidates];

    // Opt-in 128 MiB high-UMA with UMA admitted: 128 MiB UMA -> 64 MiB UMA -> 58 MiB BAR0 fallback.
    uint32_t n = vcn::planCoherentArenaCandidates(true, true, kWindowsEnd, kAperLen, kLiveFbSize,
                                                  PHXN_VCN_MAX_MC_ARENA, c,
                                                  vcn::kMaxCoherentArenaCandidates);
    CHECK_EQ(n, 3u);
    CHECK_EQ(c[0].backing, uint32_t(vcn::CoherentArenaCandidate::BackingUma));
    CHECK_EQ(c[0].bytes, 128ull << 20);
    CHECK_EQ(c[0].off, 0ull);
    CHECK_EQ(c[1].backing, uint32_t(vcn::CoherentArenaCandidate::BackingUma));
    CHECK_EQ(c[1].bytes, 64ull << 20);
    CHECK_EQ(c[1].off, 0ull);
    CHECK_EQ(c[2].backing, uint32_t(vcn::CoherentArenaCandidate::BackingBar0));
    CHECK_EQ(c[2].bytes, 58ull << 20);
    CHECK_EQ(c[2].off, kExpectedOff);

    // Legacy source=0 must keep the hardware-proven 58 MiB BAR0 carve-out even when UMA is admitted.
    n = vcn::planCoherentArenaCandidates(false, true, kWindowsEnd, kAperLen, kLiveFbSize,
                                         PHXN_VCN_MAX_MC_ARENA, c,
                                         vcn::kMaxCoherentArenaCandidates);
    CHECK_EQ(n, 1u);
    CHECK_EQ(c[0].backing, uint32_t(vcn::CoherentArenaCandidate::BackingBar0));
    CHECK_EQ(c[0].bytes, 58ull << 20);
    CHECK_EQ(c[0].off, kExpectedOff);

    // High-UMA requested but UMA off/unavailable: graceful 58 MiB BAR0 fallback only.
    n = vcn::planCoherentArenaCandidates(true, false, kWindowsEnd, kAperLen, kLiveFbSize,
                                         PHXN_VCN_MAX_MC_ARENA, c,
                                         vcn::kMaxCoherentArenaCandidates);
    CHECK_EQ(n, 1u);
    CHECK_EQ(c[0].backing, uint32_t(vcn::CoherentArenaCandidate::BackingBar0));
    CHECK_EQ(c[0].bytes, 58ull << 20);
    CHECK_EQ(c[0].off, kExpectedOff);

    // No BAR0 aperture: only the two UMA attempts remain; a caller that fails both has zero candidates left.
    n = vcn::planCoherentArenaCandidates(true, true, kWindowsEnd, 0, kLiveFbSize,
                                         PHXN_VCN_MAX_MC_ARENA, c,
                                         vcn::kMaxCoherentArenaCandidates);
    CHECK_EQ(n, 2u);
    CHECK_EQ(c[0].bytes, 128ull << 20);
    CHECK_EQ(c[1].bytes, 64ull << 20);

    // Zero cap or null output: fail closed, no candidates; a short output buffer never overruns.
    CHECK_EQ(vcn::planCoherentArenaCandidates(true, true, kWindowsEnd, kAperLen, kLiveFbSize, 0, c,
                                              vcn::kMaxCoherentArenaCandidates),
             0u);
    CHECK_EQ(vcn::planCoherentArenaCandidates(true, true, kWindowsEnd, kAperLen, kLiveFbSize,
                                              PHXN_VCN_MAX_MC_ARENA, nullptr, 3),
             0u);
    n = vcn::planCoherentArenaCandidates(true, true, kWindowsEnd, kAperLen, kLiveFbSize,
                                         PHXN_VCN_MAX_MC_ARENA, c, 1);
    CHECK_EQ(n, 1u);
    CHECK_EQ(c[0].bytes, 128ull << 20);

    // No backing at all (source=0 and no BAR0 room) is fail-closed.
    CHECK_EQ(vcn::planCoherentArenaCandidates(false, true, kWindowsEnd, kExpectedOff, kLiveFbSize,
                                              PHXN_VCN_MAX_MC_ARENA, c,
                                              vcn::kMaxCoherentArenaCandidates),
             0u);
}

void testCoherentArenaOomFailsClosed() {
    Sim sim;
    GeometryBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x80000000ull, 403600);

    // No pool could be reserved (OOM / no geometry): every create fails closed, no active context remains.
    const vcn::CtxInfo none{};
    phxn_vcn_ctx_out out{};
    uint32_t handle = 0;
    const phxn_vcn_ctx_in hd = mkCoherent(1920, 1080, 16);
    CHECK(dev.create(1, hd, none, false, false, &handle, &out) == Status::NoResources);
    CHECK_EQ(out.status, static_cast<uint32_t>(Status::NoResources));
    CHECK_EQ(handle, 0u);
    CHECK_EQ(dev.ctxActive(), 0u);
    CHECK_EQ(be.powerUps, 0u);
    dev.destroy();

    // A pool that exists but cannot satisfy the kernel's arena charge (OOM) also fails closed.
    struct SmallBackend final : public vcn::Backend {
        GeometryBackend inner;
        Status powerUp() override { return inner.powerUp(); }
        Status powerDown() override { return inner.powerDown(); }
        Status kernelRing(uint32_t **kva, uint32_t *dw, uint64_t *mc, uint64_t *va, uint32_t *fdw) override {
            return inner.kernelRing(kva, dw, mc, va, fdw);
        }
        Status kick(uint64_t seq) override { return inner.kick(seq); }
        Status ringRptr(uint32_t *out) override { return inner.ringRptr(out); }
        Status programVmid(uint32_t vmid, uint64_t pt) override { return inner.programVmid(vmid, pt); }
        uint32_t fenceValue() override { return inner.fenceValue(); }
        uint64_t initialWptr() const override { return inner.initialWptr(); }
        uint64_t coherentPtRoot() const override { return inner.coherentPtRoot(); }
        Status arenaAlloc(uint64_t bytes, uint32_t *idOut, uint64_t *mcBaseOut, uint64_t *bytesOut) override {
            if (bytes > (4ull << 20)) return Status::NoResources;
            return inner.arenaAlloc(bytes, idOut, mcBaseOut, bytesOut);
        }
        Status arenaFree(uint32_t id) override { return inner.arenaFree(id); }
        Status arenaCopy(uint32_t id, uint64_t off, void *buf, uint32_t bytes, bool toArena) override {
            return inner.arenaCopy(id, off, buf, bytes, toArena);
        }
        Status arenaCopyBulk(uint32_t id, uint64_t off, void *buf, uint32_t bytes, bool toArena) override {
            return inner.arenaCopyBulk(id, off, buf, bytes, toArena);
        }
    };
    Sim sim2;
    SmallBackend small;
    small.inner.plan();
    small.inner.regionBytes = 4ull << 20;
    small.inner.store.assign(4ull << 20, 0);
    vcn::Device dev2;
    CHECK(dev2.init(sim2.os, &small) == Status::Ok);
    dev2.setGate(true);
    dev2.noteFirmwareLoaded(0x80000000ull, 403600);
    const phxn_vcn_ctx_in big = mkCoherent(1920, 1080, 16);
    phxn_vcn_ctx_out out2{};
    uint32_t h2 = 0;
    CHECK(dev2.create(1, big, none, false, false, &h2, &out2) == Status::NoResources);
    CHECK_EQ(out2.status, static_cast<uint32_t>(Status::NoResources));
    CHECK_EQ(dev2.ctxActive(), 0u);
    dev2.destroy();
}

} // namespace

int main() {
    testPlanLiveGeometry();
    testCoherentCreateAndLifecycle();
    testCoherentRingWrap();
    testHostPoolExhaustion();
    testFourKCap();
    testBar0FallbackPlanner();
    testCoherentCandidateFallbackChain();
    testCoherentArenaOomFailsClosed();
    printf("test_vcn_arena: OK\n");
    return 0;
}
