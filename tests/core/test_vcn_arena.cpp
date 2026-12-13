// SPDX-License-Identifier: MIT
// test_vcn_arena.cpp — the coherent all-MC arena pool geometry and the Stage 6H regression.
//
// Stage 6H (PhxBringup 1E4488BB) requested PHXN_VCN_F_COHERENT_MC for a 320x240 AVC1 context and the kernel refused
// the create, so the transport silently fell back to GPUVM (vmid 8, arena_bytes 0). The cause was geometry, not the
// ABI: the shell reserved 2 x PHXN_VCN_MAX_MC_ARENA (2 x 128 MiB) above VCN windows ending near 197 MiB in a 256 MiB
// BAR0 aperture, which can never fit. This test pins the live geometry, reproduces the refusal through a backend
// that enforces the old rule, and then proves the fixed planner lets the whole coherent lifecycle run:
//   CREATE -> ARENA_IO(write/read) -> SUBMIT(programmed VMID 8..15, MC address) -> WAIT -> DESTROY
// with no GPUVM Space (the kernel identity table maps VA == MC; no VM-flush prefix).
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
//   phx-fb-aper-len = 0x10000000 (256 MiB), phx-fb-size = 0x100000000 (4 GiB), phx-fb-mc-base = 0x8000000000.
constexpr uint64_t kLiveAperLen = 0x10000000ull;        // 256 MiB BAR0
constexpr uint64_t kLiveFbSize = 0x100000000ull;        // 4 GiB carve-out
constexpr uint64_t kLiveFbMcBase = 0x8000000000ull;     // 512 GiB
// windows(): 0x0C400000 + stack 0x20000 + context 0x80000 + fw_shared 0x1000 + ring 1024*4 + fence 0x1000.
constexpr uint64_t kWindowsEnd = 0x0C4A3000ull;
constexpr uint64_t kExpectedOff = 0x0C600000ull;        // first 2 MiB boundary at/after kWindowsEnd
constexpr uint64_t kExpectedPool = kLiveAperLen - kExpectedOff;   // 58 MiB

// A backend that mirrors the shell's arena allocator: plan the pool from the live geometry, then first-fit inside it.
// `legacyFixedPool` reproduces the Stage 6H rule (pool = 2 x cap regardless of the aperture) so the regression is
// exercised by the same code path the Device uses.
struct GeometryBackend final : public vcn::Backend {
    uint32_t ring[1024] = {};
    std::atomic<uint32_t> fence{0};
    uint64_t ringMc = kLiveFbMcBase + 0x0C4A1000ull;
    uint64_t fenceMc = kLiveFbMcBase + 0x0C4A2000ull;

    bool legacyFixedPool = false;
    bool regionOk = false;
    uint64_t regionOff = 0, regionBytes = 0;

    struct Arena { bool used = false; uint32_t id = 0; uint64_t off = 0, bytes = 0; };
    Arena arenas[4] = {};
    uint32_t nextId = 1;
    std::vector<uint8_t> shadow;   // one allocation at a time is enough for this test

    uint32_t powerUps = 0, powerDowns = 0, programs = 0, arenaAllocs = 0, arenaFrees = 0;
    uint32_t kicks = 0;
    uint32_t rptr = 0;
    uint64_t ptRoot = 0x400000ull;   // the fake kernel identity-table root (4 KiB aligned)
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
        if (legacyFixedPool) {
            // The Stage 6H rule: fixed 2 x cap above the windows; accepted only if it happens to fit.
            const uint64_t base = (kWindowsEnd + vcn::kArenaAlign - 1ull) & ~(vcn::kArenaAlign - 1ull);
            const uint64_t pool = 2ull * PHXN_VCN_MAX_MC_ARENA;
            regionOk = base < kLiveAperLen && pool <= kLiveAperLen - base;
            regionOff = base;
            regionBytes = regionOk ? pool : 0;
            return;
        }
        const vcn::ArenaRegion r =
            vcn::planArenaRegion(kWindowsEnd, kLiveAperLen, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA);
        regionOk = r.ok;
        regionOff = r.off;
        regionBytes = r.bytes;
    }

    Status arenaAlloc(uint64_t bytes, uint32_t *idOut, uint64_t *mcBaseOut, uint64_t *bytesOut) override {
        arenaAllocs++;
        if (!regionOk) return Status::NoResources;
        const uint64_t need = (bytes + 4095ull) & ~4095ull;
        if (need > regionBytes) return Status::NoResources;
        // first-fit
        uint64_t cursor = regionOff;
        const uint64_t end = regionOff + regionBytes;
        for (;;) {
            bool moved = false;
            for (uint32_t i = 0; i < 4; i++) {
                if (!arenas[i].used) continue;
                const uint64_t aend = arenas[i].off + arenas[i].bytes;
                if (cursor < aend && cursor + need > arenas[i].off) { cursor = aend; moved = true; }
            }
            if (!moved) break;
        }
        if (cursor > end || need > end - cursor) return Status::NoResources;
        uint32_t slot = 4;
        for (uint32_t i = 0; i < 4; i++) if (!arenas[i].used) { slot = i; break; }
        if (slot == 4) return Status::NoResources;
        const uint32_t id = nextId++;
        if (nextId == 0) nextId = 1;
        arenas[slot] = Arena{true, id, cursor, need};
        shadow.assign(static_cast<size_t>(need), 0);
        *idOut = id;
        *mcBaseOut = kLiveFbMcBase + cursor;
        *bytesOut = need;
        return Status::Ok;
    }
    Status arenaFree(uint32_t id) override {
        for (uint32_t i = 0; i < 4; i++) if (arenas[i].used && arenas[i].id == id) arenas[i] = Arena{};
        arenaFrees++;
        return Status::Ok;
    }
    Status arenaCopy(uint32_t id, uint64_t off, void *buf, uint32_t bytes, bool toArena) override {
        const Arena *a = nullptr;
        for (uint32_t i = 0; i < 4; i++) if (arenas[i].used && arenas[i].id == id) a = &arenas[i];
        if (!a || off > a->bytes || bytes > a->bytes - off) return Status::BadArgument;
        const uint64_t abs = a->off + off;
        if (abs < regionOff || abs + bytes > regionOff + regionBytes) return Status::BadArgument;   // BAR0 bound
        if (toArena) std::memcpy(shadow.data() + (a->off - regionOff) + off, buf, bytes);
        else std::memcpy(buf, shadow.data() + (a->off - regionOff) + off, bytes);
        return Status::Ok;
    }
    // Selector 127: the real backend moves the whole range and drains the HDP exactly once. The model counts the
    // drains so a test can assert "1 per bulk call", which is the defect this op removes from selector 126.
    uint32_t bulkCopies = 0, bulkDrains = 0;
    Status arenaCopyBulk(uint32_t id, uint64_t off, void *buf, uint32_t bytes, bool toArena) override {
        bulkCopies++;
        const Status s = arenaCopy(id, off, buf, bytes, toArena);
        if (s == Status::Ok) bulkDrains++;
        return s;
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

// ---- 1. the planner on the exact live Stage 6H geometry --------------------------------------------------------
void testPlanStage6hGeometry() {
    const vcn::ArenaRegion r =
        vcn::planArenaRegion(kWindowsEnd, kLiveAperLen, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA);
    CHECK(r.ok);
    CHECK_EQ(r.off, kExpectedOff);
    CHECK_EQ(r.bytes, kExpectedPool);
    CHECK_EQ(r.bytes, 58ull << 20);   // 58 MiB left in a 256 MiB aperture

    // The old rule could never fit: this is the exact Stage 6H refusal.
    const uint64_t legacyPool = 2ull * PHXN_VCN_MAX_MC_ARENA;
    CHECK(kExpectedOff + legacyPool > kLiveAperLen);
    CHECK(legacyPool > kLiveAperLen - kExpectedOff);

    // The pool must hold the acceptance context (320x240, 16 DPB, 1024-dword ring) and a 1080p/16 context.
    const phxn_vcn_ctx_in small = mkCoherent(320, 240, 16);
    const uint64_t smallArena = vcn::Device::ctxArenaBytes(small, PHXN_VCN_DEFAULT_RING_DW);
    CHECK(smallArena > 0 && smallArena <= r.bytes);
    const phxn_vcn_ctx_in hd = mkCoherent(1920, 1080, 16);
    const uint64_t hdArena = vcn::Device::ctxArenaBytes(hd, PHXN_VCN_DEFAULT_RING_DW);
    CHECK(hdArena <= r.bytes);

    // Documented hardware limit: a 4K/9-DPB arena (~119 MiB) fits the 128 MiB per-context cap but not this 58 MiB
    // aperture pool, so it is refused cleanly (NoResources) rather than placed outside the CPU-visible window.
    const phxn_vcn_ctx_in uhd = mkCoherent(3840, 2160, 9);
    const uint64_t uhdArena = vcn::Device::ctxArenaBytes(uhd, PHXN_VCN_DEFAULT_RING_DW);
    CHECK(uhdArena <= PHXN_VCN_MAX_MC_ARENA);
    CHECK(uhdArena > r.bytes);

    // Alignment: a windows end just below the 2 MiB boundary rounds up; one exactly on it stays.
    CHECK_EQ(vcn::planArenaRegion(0x0C400001ull, kLiveAperLen, 0, PHXN_VCN_MAX_MC_ARENA).off, 0x0C600000ull);
    CHECK_EQ(vcn::planArenaRegion(0x0C600000ull, kLiveAperLen, 0, PHXN_VCN_MAX_MC_ARENA).off, 0x0C600000ull);

    // Fail closed: no windows, aperture at/below the base, a smaller framebuffer carve-out, zero cap, and overflow.
    CHECK(!vcn::planArenaRegion(0, kLiveAperLen, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planArenaRegion(kLiveAperLen, kLiveAperLen, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planArenaRegion(kLiveAperLen + 1, kLiveAperLen, kLiveFbSize, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planArenaRegion(kWindowsEnd, kLiveAperLen, kExpectedOff, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planArenaRegion(kWindowsEnd, kLiveAperLen, kLiveFbSize, 0).ok);
    CHECK(!vcn::planArenaRegion(~0ull - 4ull, kLiveAperLen, 0, PHXN_VCN_MAX_MC_ARENA).ok);
    CHECK(!vcn::planArenaRegion(kWindowsEnd, kLiveAperLen, 0, ~0ull).ok);

    // The framebuffer carve-out, when smaller than the aperture, bounds the pool too.
    const vcn::ArenaRegion fbBound =
        vcn::planArenaRegion(kWindowsEnd, kLiveAperLen, kExpectedOff + (8ull << 20), PHXN_VCN_MAX_MC_ARENA);
    CHECK(fbBound.ok);
    CHECK_EQ(fbBound.bytes, 8ull << 20);

    // A pool below kArenaMinPool is not usable and must fail closed.
    CHECK(!vcn::planArenaRegion(kLiveAperLen - (vcn::kArenaAlign / 2),
                                kLiveAperLen, 0, PHXN_VCN_MAX_MC_ARENA).ok);
}

// ---- 2. Stage 6H regression and the fixed end-to-end coherent lifecycle -----------------------------------------
void testCoherentCreateAndLifecycle() {
    Sim sim;
    GeometryBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x80000000ull, 403600);

    const phxn_vcn_ctx_in small = mkCoherent(320, 240, 16);
    const vcn::CtxInfo none{};   // coherent mode names no GPUVM page table
    phxn_vcn_ctx_out out{};
    uint32_t handle = 0, active = 0;

    // (a) Stage 6H: the legacy fixed-pool rule cannot fit the aperture, the coherent create fails closed, and the
    //     transport is left to fall back to GPUVM. No hardware is touched (no power-up, no context).
    be.legacyFixedPool = true;
    be.plan();
    CHECK(!be.regionOk);
    CHECK(dev.create(1, small, none, false, false, &handle, &out) == Status::NoResources);
    CHECK_EQ(be.arenaAllocs, 1u);   // the Device did ask; the backend refused
    CHECK_EQ(be.powerUps, 0u);
    CHECK_EQ(dev.ctxActive(), 0u);
    CHECK_EQ(out.status, static_cast<uint32_t>(Status::NoResources));

    // (b) Fixed planner: the same create now succeeds in coherent mode, with a real MC arena.
    be.legacyFixedPool = false;
    be.plan();
    CHECK(be.regionOk);
    CHECK_EQ(be.regionOff, kExpectedOff);
    CHECK_EQ(be.regionBytes, kExpectedPool);
    CHECK(dev.create(1, small, none, false, false, &handle, &out) == Status::Ok);
    CHECK_EQ(out.status, static_cast<uint32_t>(Status::Ok));
    CHECK_EQ(out.vmid, 0u);
    CHECK_EQ(out.reserved, uint32_t(PHXN_VCN_CTX_F_MC_ARENA));
    CHECK_EQ(out.arena_va, kLiveFbMcBase + kExpectedOff);
    CHECK(out.arena_bytes >= vcn::Device::ctxArenaBytes(small, PHXN_VCN_DEFAULT_RING_DW));
    CHECK(out.arena_bytes <= be.regionBytes);
    // Stage 8B: coherent mode now runs under a programmed VMID 8..15 pointed at the kernel identity table.
    CHECK_EQ(out.vmid, 0u);            // the ABI field stays 0 (PHXN_VCN_CTX_F_MC_ARENA)
    CHECK_EQ(be.programs, 1u);
    CHECK_EQ(be.lastVmid, 8u);         // device slot 0 -> MMHUB VMID 8
    CHECK_EQ(be.lastPt, be.ptRoot);
    CHECK_EQ(be.powerUps, 1u);
    active = dev.ctxActive();
    CHECK_EQ(active, 1u);

    // ARENA_IO: write an IB into the arena and read it back through selector 126's kernel path.
    uint32_t ib[8] = {phx_vcn::kUnifiedEnd, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    CHECK(dev.arenaIo(1, handle, 0, ib, sizeof(ib), true, nullptr) == Status::Ok);
    uint32_t back[8] = {};
    CHECK(dev.arenaIo(1, handle, 0, back, sizeof(back), false, nullptr) == Status::Ok);
    CHECK(std::memcmp(ib, back, sizeof(ib)) == 0);
    uint32_t done = 0;
    CHECK(dev.arenaIo(1, handle, 0, ib, sizeof(ib), true, &done) == Status::Ok);
    CHECK_EQ(done, uint32_t(sizeof(ib)));

    // Selector 127 (Stage 9A): a multi-page upload and readback at a non-zero arena offset, each with exactly ONE
    // backend copy and ONE cache drain. The selector-126 loop this replaces drained once per <=1024 bytes, so a
    // 1080p NV12 readback (3,110,400 B) cost ~3,038 drains and ~1.5 s of serialized IOKit round trips.
    std::vector<uint8_t> up(16u * 1024u), down(16u * 1024u, 0);
    for (size_t i = 0; i < up.size(); i++) up[i] = static_cast<uint8_t>((i * 7u + 3u) & 0xffu);
    const uint64_t bulkOff = 4096;
    uint32_t copied = 7;
    CHECK(dev.arenaBulk(1, handle, bulkOff, up.data(), static_cast<uint32_t>(up.size()), true, &copied) ==
          Status::Ok);
    CHECK_EQ(copied, static_cast<uint32_t>(up.size()));
    CHECK_EQ(be.bulkCopies, 1u);
    CHECK_EQ(be.bulkDrains, 1u);   // ONE drain for the whole 16 KiB
    copied = 0;
    CHECK(dev.arenaBulk(1, handle, bulkOff, down.data(), static_cast<uint32_t>(down.size()), false, &copied) ==
          Status::Ok);
    CHECK_EQ(copied, static_cast<uint32_t>(down.size()));
    CHECK_EQ(be.bulkCopies, 2u);
    CHECK_EQ(be.bulkDrains, 2u);
    CHECK(std::memcmp(up.data(), down.data(), up.size()) == 0);

    // Refusals change nothing and copy nothing: end-of-arena, one byte past it, a misaligned offset, zero bytes and
    // the 32 MiB cap. (A non-coherent or released context answers Unsupported, checked after release below.)
    CHECK(dev.arenaBulk(1, handle, out.arena_bytes, up.data(), 4096, true, &copied) == Status::BadArgument);
    CHECK(dev.arenaBulk(1, handle, out.arena_bytes - 4095u, up.data(), 4096, true, &copied) == Status::BadArgument);
    CHECK(dev.arenaBulk(1, handle, bulkOff + 1u, up.data(), 4096, true, &copied) == Status::BadArgument);
    CHECK(dev.arenaBulk(1, handle, bulkOff, up.data(), 0, true, &copied) == Status::BadArgument);
    CHECK(dev.arenaBulk(1, handle, bulkOff, up.data(), PHXN_VCN_BULK_IO_MAX + 1u, true, &copied) ==
          Status::BadArgument);
    CHECK_EQ(copied, 0u);
    CHECK_EQ(be.bulkCopies, 2u);   // no backend copy for any refusal
    CHECK_EQ(be.bulkDrains, 2u);

    // SUBMIT: the IB is named by its arena MC address under the programmed VMID 8, no VM-flush prefix.
    phxn_vcn_submit_out so{};
    CHECK(dev.submit(1, mkSubmit(handle, 8, out.arena_va), false, true, &so) == Status::Ok);
    CHECK_EQ(be.ring[0], phx_vcn::kUnifiedIndirectBuffer);
    CHECK_EQ(be.ring[1], 8u);                                    // the programmed VMID, never 0
    CHECK_EQ(be.ring[2], static_cast<uint32_t>(out.arena_va));
    CHECK_EQ(be.ring[3], static_cast<uint32_t>(out.arena_va >> 32));
    CHECK_EQ(be.ring[4], 8u);
    CHECK_EQ(be.ring[5], phx_vcn::kUnifiedFence);
    for (uint32_t i = 0; i < 11u; i++)   // no register traffic in the coherent placement
        CHECK(be.ring[i] != phx_vcn::kUnifiedRegWrite && be.ring[i] != phx_vcn::kUnifiedRegWait);
    CHECK_EQ(be.kicks, 1u);
    CHECK(so.fence_seq != 0u);

    // WAIT: the engine retires the submitted sequence (the identity table makes the MC fetch translatable).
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

    // DESTROY: release returns the arena and drops the power reference. A bulk copy against the released (or a
    // non-coherent) handle is Unsupported and moves nothing.
    CHECK(dev.release(1, handle) == Status::Ok);
    CHECK(dev.arenaBulk(1, handle, 0, up.data(), 4096, true, &copied) == Status::Unsupported);
    CHECK_EQ(copied, 0u);
    CHECK_EQ(be.arenaFrees, 1u);
    CHECK_EQ(be.powerDowns, 1u);
    CHECK_EQ(dev.ctxActive(), 0u);
    dev.destroy();
}

// ---- 3. Stage 9A: a coherent stream crosses the ring's first wrap (a 16-frame VT run does) ----------------------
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

    // One 64-dword packet per submission (11 + NOOP padding) on the 1024-dword ring, boot cursor 0. Submission 17
    // begins at absolute dword 1024 -- ring slot 0 -- while the engine's wrapped RPTR is 0. The pre-Stage-9A check
    // compared 1024 + 64 - 0 against ringDwords-1 and refused it; the Device's own masked occupancy said "empty".
    // The 16-frame acceptance stream reaches exactly this state (CREATE + 16 decodes = 17 submissions).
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

// ---- 4. two contexts share the aperture pool; the third is refused by pool exhaustion ---------------------------
void testAperturePoolExhaustion() {
    Sim sim;
    GeometryBackend be;
    vcn::Device dev;
    CHECK(dev.init(sim.os, &be) == Status::Ok);
    dev.setGate(true);
    dev.noteFirmwareLoaded(0x80000000ull, 403600);

    const vcn::CtxInfo none{};
    be.plan();   // the shell plans the pool lazily inside arenaAlloc; do it up front so the assertions below can read it
    // ~51 MiB each: one fits the 58 MiB pool, a second does not, so the create fails closed instead of overrunning
    // the BAR0 aperture. (The device pool is the aperture, not the ABI's 2 x cap.)
    const phxn_vcn_ctx_in hd = mkCoherent(1920, 1080, 16);
    phxn_vcn_ctx_out out{};
    uint32_t h1 = 0, h2 = 0;
    CHECK(be.regionBytes == (58ull << 20));
    CHECK(dev.create(1, hd, none, false, false, &h1, &out) == Status::Ok);
    CHECK(dev.create(2, hd, none, false, false, &h2, &out) == Status::NoResources);   // pool full
    CHECK_EQ(dev.ctxActive(), 1u);
    CHECK(dev.release(1, h1) == Status::Ok);
    CHECK(dev.create(2, hd, none, false, false, &h2, &out) == Status::Ok);   // space reclaimed
    CHECK(dev.release(2, h2) == Status::Ok);
    CHECK_EQ(dev.ctxActive(), 0u);
    dev.destroy();
}

} // namespace

int main() {
    testPlanStage6hGeometry();
    testCoherentCreateAndLifecycle();
    testCoherentRingWrap();
    testAperturePoolExhaustion();
    printf("test_vcn_arena: OK\n");
    return 0;
}
