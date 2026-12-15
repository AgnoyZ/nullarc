// SPDX-License-Identifier: MIT
// ip/mes11_bootstrap.cpp — the battle-tested mesboot sequence, verbatim in its register/MQD/packet values, driven
// through the injected BootIo seam. See the header for the security contract; every user-visible input is a bounded
// flag word and the geometry the kernel itself read.
#include "mes11_bootstrap.h"
#include "csb_gfx11.h"

namespace phx {
namespace ip {

namespace {

// GC / MMHUB register segments, exactly as mesboot.c numbers them.
constexpr uint32_t SEG0(uint32_t off) { return 0x1260u + off; }
constexpr uint32_t SEG1(uint32_t off) { return 0xA000u + off; }

// full.sh's three pre-queue writes (phxctl wreg), fixed and geometry-independent.
constexpr uint32_t kRegPre0 = 0x0DE0u;
constexpr uint32_t kRegPre1 = 0xA802u;   // SEG1(0x802): CP_MEC_CNTL
constexpr uint32_t kRegPre2 = 0xA803u;
constexpr uint32_t kPreVal1 = 0x01000000u;

// mes_start()'s ucode base: the header words (0xFFFFFFFFF0005000) shifted right by two.
constexpr uint64_t kMesUcBase = 0xFFFFFFFFF0005000ull >> 2;

// B-34: the CP state Linux programs BEFORE any queue is mapped (gfx_v11_0_cp_set_doorbell_range /
// gfx_v11_0_cp_gfx_start). Writing them afterwards does not release a wedged CP.
constexpr uint32_t kMecDoorbellLower   = 0x000u;
constexpr uint32_t kMecDoorbellUpper   = 0x450u;
constexpr uint32_t kCpMaxContext       = 7u;
constexpr uint32_t kCpDeviceId         = 1u;

// SET_HW_RESOURCES flags: disable_reset | use_different_vmid_compute | disable_mes_log |
// enable_level_process_quantum_check | enable_reg_active_poll (mesboot sched_test).
constexpr uint32_t kHwRsrcFlags = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 6) | (1u << 10);

// MES API framing.
constexpr uint32_t kMesApiTypeScheduler = 1u;
constexpr uint32_t kMesApiSetHwRsrc     = 0u;
constexpr uint32_t kMesApiAddQueue      = 2u;
constexpr uint32_t kMesApiQueryStatus   = 11u;
constexpr uint32_t kMesApiFrameDwords   = 64u;
constexpr uint32_t kMesQueueGfx         = 0u;
constexpr uint32_t kMesQueueCompute     = 1u;
constexpr uint32_t kMesMapLegacyKq      = 1u << 13;

// Dword offsets inside the 64-dword API frames (pragma pack(4) layouts of mes_v11_api_def.h).
constexpr uint32_t kAddQueueApiStatusDw = 37u;   // byte 148
constexpr uint32_t kHwRsrcApiStatusDw   = 50u;   // byte 200
constexpr uint32_t kQueryApiStatusDw    = 2u;    // byte 8

constexpr uint32_t kMesFencePollCount = 400u;    // mesboot: 400 x 5 ms
constexpr uint32_t kMesFencePollUs    = 5000u;

constexpr uint32_t header(uint32_t opcode) {
    return kMesApiTypeScheduler | (opcode << 4) | (kMesApiFrameDwords << 12);
}

} // namespace

// ---- geometry -------------------------------------------------------------------------------------------------------
BootGeometry MesBootstrap::derive(const BootGeometry &live) {
    BootGeometry g = live;
    g.tablePhysical = live.fbPhys + kBootGartPtOff;
    g.defaultPhysical = live.fbPhys + kBootDefaultOff;
    g.tmrPhysical = live.fbPhys + 0x8000000ull;
    g.systemLow = static_cast<uint32_t>(live.mcBase >> 18);
    g.systemHigh = static_cast<uint32_t>((live.mcBase + live.fbBytes - 1) >> 18);
    return g;
}

bool MesBootstrap::geometryValid(const BootGeometry &g) {
    // The pinned layout contract (PhxUpstream34Layout.h phx34_plan): MC base 0x8000000000, a 16 MiB aligned
    // physical base and size, a 256 MiB aperture, and a TMR inside it. Then the offsets this module programs must
    // all fall inside that aperture -- a geometry that disagrees is refused before the first write.
    const uint64_t limit = 1ull << 48;
    if (g.mcBase != 0x8000000000ull || !g.fbPhys || !g.fbBytes) return false;
    if ((g.mcBase | g.fbPhys | g.fbBytes) & 0xffffffull) return false;
    if (g.mcBase >= limit || g.fbPhys >= limit || g.fbBytes > limit - g.mcBase ||
        g.fbBytes > limit - g.fbPhys)
        return false;
    if (g.apertureBytes != 0x10000000ull || g.apertureBytes < kBootMaxOff) return false;
    if (g.tablePhysical != g.fbPhys + kBootGartPtOff) return false;
    if (g.defaultPhysical != g.fbPhys + kBootDefaultOff) return false;
    if (g.systemLow != static_cast<uint32_t>(g.mcBase >> 18)) return false;
    if (g.systemHigh != static_cast<uint32_t>((g.mcBase + g.fbBytes - 1) >> 18)) return false;
    return true;
}

Status MesBootstrap::init(BootIo *io, const BootGeometry &g) {
    ready_ = false;
    io_ = nullptr;
    geom_ = BootGeometry{};
    latched_ = false;
    succeeded_ = false;
    sdmaVerified_ = true;
    phase_ = Phase::None;
    flags_ = 0;
    schWptr_ = 0;
    seq_ = 0;
    lastFence_ = 0;
    writes_ = vramWrites_ = doorbells_ = 0;
    if (!io || !geometryValid(g)) return Status::BadArgument;
    io_ = io;
    geom_ = g;
    ready_ = true;
    return Status::Ok;
}

BootQueue MesBootstrap::computeQueue() const {
    BootQueue q{};
    q.ringOff = kBootCmpRingOff;
    q.ringDw = 1024;
    q.wbOff = kBootCmpWbOff;
    q.dbByte = static_cast<uint64_t>(kBootDbCompute) * 4ull;
    q.wptr = 0;
    q.fenceOff = kBootCmpFenceOff;
    return q;
}

BootQueue MesBootstrap::gfxQueue() const {
    BootQueue q{};
    q.ringOff = kBootGfxRingOff;
    q.ringDw = kBootGfxRingDw;
    q.wbOff = kBootGfxWbOff;
    q.dbByte = static_cast<uint64_t>(kBootDbGfx) * 4ull;
    q.wptr = kBootCsbDwords;   // the clear-state preamble is in the ring; the next submit starts after it
    q.fenceOff = kBootGfxFenceOff;
    return q;
}

// ---- helpers --------------------------------------------------------------------------------------------------------
void MesBootstrap::grbmSelect(uint32_t me, uint32_t pipe, uint32_t queue, uint32_t vmid) {
    io_->wr(SEG1(0x900u), pipe | (me << 2) | (vmid << 4) | (queue << 8));
    writes_++;
}

void MesBootstrap::zeroVram(uint64_t off, uint32_t dwords) {
    for (uint32_t i = 0; i < dwords; i++) {
        io_->vramWr(off + static_cast<uint64_t>(i) * 4ull, 0);
        vramWrites_++;
    }
}

uint32_t MesBootstrap::ringPq() {
    uint32_t pq = 0x00308509u;
    pq = (pq & ~0xffu) | 9u;                    // QUEUE_SIZE = log2(4096/4)-1
    pq = (pq & ~(0x3fu << 8)) | (9u << 8);      // RPTR_BLOCK_SIZE
    pq |= (1u << 27) | (1u << 28) | (1u << 30) | (1u << 31);   // NO_UPDATE_RPTR, UNORD, PRIV, KMD
    pq &= ~(1u << 29);
    return pq;
}

void MesBootstrap::mqdBuild(uint64_t mqdOff, uint64_t ringOff, uint64_t wbOff, uint64_t eopOff, uint32_t dbIndex,
                            bool doorbell) {
    zeroVram(mqdOff, 512);
    const uint32_t mqd = static_cast<uint32_t>(va(mqdOff) & 0xfffffffcull);
    const uint32_t mqdHi = static_cast<uint32_t>(va(mqdOff) >> 32);
    const uint32_t db = doorbell ? ((dbIndex << 2) | (1u << 30)) : 0u;
    struct { uint32_t i, v; } m[] = {
        {0, 0xC0310800u}, {11, 1u}, {23, 0xffffffffu},
        {24, 0xffffffffu},
    };
    io_->vramWr(mqdOff + 0 * 4, m[0].v); vramWrites_++;
    io_->vramWr(mqdOff + 11 * 4, m[1].v); vramWrites_++;
    io_->vramWr(mqdOff + 23 * 4, m[2].v); vramWrites_++;
    io_->vramWr(mqdOff + 24 * 4, m[3].v); vramWrites_++;
    // 26, 27, 32, 128..143, 145, 149, 150, 162, 165..167, 182, 183 (the exact mesboot mqd_build fields)
    io_->vramWr(mqdOff + 26 * 4, 0xffffffffu); vramWrites_++;
    io_->vramWr(mqdOff + 27 * 4, 0xffffffffu); vramWrites_++;
    io_->vramWr(mqdOff + 32 * 4, 7u); vramWrites_++;
    io_->vramWr(mqdOff + 128 * 4, mqd); vramWrites_++;
    io_->vramWr(mqdOff + 129 * 4, mqdHi); vramWrites_++;
    io_->vramWr(mqdOff + 130 * 4, 1u); vramWrites_++;
    io_->vramWr(mqdOff + 131 * 4, 0u); vramWrites_++;
    io_->vramWr(mqdOff + 132 * 4, 0x0be05501u); vramWrites_++;   // persistent_state, PRELOAD_SIZE 0x55
    io_->vramWr(mqdOff + 135 * 4, 0u); vramWrites_++;
    io_->vramWr(mqdOff + 136 * 4, static_cast<uint32_t>(va(ringOff) >> 8)); vramWrites_++;
    io_->vramWr(mqdOff + 137 * 4, static_cast<uint32_t>(va(ringOff) >> 40)); vramWrites_++;
    io_->vramWr(mqdOff + 138 * 4, 0u); vramWrites_++;
    io_->vramWr(mqdOff + 139 * 4, static_cast<uint32_t>(va(wbOff) & 0xfffffffcull)); vramWrites_++;
    io_->vramWr(mqdOff + 140 * 4, static_cast<uint32_t>((va(wbOff) >> 32) & 0xffffu)); vramWrites_++;
    io_->vramWr(mqdOff + 141 * 4, static_cast<uint32_t>(va(wbOff + 16) & 0xfffffff8ull)); vramWrites_++;
    io_->vramWr(mqdOff + 142 * 4, static_cast<uint32_t>((va(wbOff + 16) >> 32) & 0xffffu)); vramWrites_++;
    io_->vramWr(mqdOff + 143 * 4, db); vramWrites_++;
    io_->vramWr(mqdOff + 145 * 4, ringPq()); vramWrites_++;
    io_->vramWr(mqdOff + 149 * 4, 0x00300000u); vramWrites_++;
    io_->vramWr(mqdOff + 150 * 4, 0u); vramWrites_++;
    io_->vramWr(mqdOff + 162 * 4, 0x00000100u); vramWrites_++;   // cp_mqd_control: VMID 0
    io_->vramWr(mqdOff + 165 * 4, static_cast<uint32_t>(va(eopOff) >> 8)); vramWrites_++;
    io_->vramWr(mqdOff + 166 * 4, static_cast<uint32_t>(va(eopOff) >> 40)); vramWrites_++;
    io_->vramWr(mqdOff + 167 * 4, 8u); vramWrites_++;            // EOP_SIZE = log2(2048/4)-1
    io_->vramWr(mqdOff + 182 * 4, 0u); vramWrites_++;
    io_->vramWr(mqdOff + 183 * 4, 0u); vramWrites_++;
}

void MesBootstrap::hqdProgram(uint32_t me, uint32_t pipe, uint64_t mqdOff, uint64_t ringOff, uint64_t wbOff,
                              uint32_t pq, uint32_t db) {
    grbmSelect(me, pipe, 0, 0);
    io_->wr(SEG0(0x1fab), 0u); writes_++;       // deactivate a previously programmed queue
    io_->wr(SEG0(0x1fb3), 0u); writes_++;
    io_->wr(SEG0(0x323f), 0u); writes_++;
    io_->wr(SEG0(0x3240), 0u); writes_++;
    io_->wr(SEG0(0x1fac), 0u); writes_++;       // HQD_VMID
    io_->wr(SEG0(0x1fb8), 0u); writes_++;       // doorbell off while programming
    io_->wr(SEG0(0x1fa9), static_cast<uint32_t>(va(mqdOff) & 0xfffffffcull)); writes_++;
    io_->wr(SEG0(0x1faa), static_cast<uint32_t>(va(mqdOff) >> 32)); writes_++;
    io_->wr(SEG0(0x1fcb), 0u); writes_++;
    io_->wr(SEG0(0x1fb1), static_cast<uint32_t>(va(ringOff) >> 8)); writes_++;
    io_->wr(SEG0(0x1fb2), static_cast<uint32_t>(va(ringOff) >> 40)); writes_++;
    io_->wr(SEG0(0x1fb4), static_cast<uint32_t>(va(wbOff) & 0xfffffffcull)); writes_++;
    io_->wr(SEG0(0x1fb5), static_cast<uint32_t>((va(wbOff) >> 32) & 0xffffu)); writes_++;
    io_->wr(SEG0(0x1fba), pq); writes_++;
    io_->wr(SEG0(0x1fb6), static_cast<uint32_t>(va(wbOff + 16) & 0xfffffff8ull)); writes_++;
    io_->wr(SEG0(0x1fb7), static_cast<uint32_t>((va(wbOff + 16) >> 32) & 0xffffu)); writes_++;
    io_->wr(SEG0(0x1fb8), db); writes_++;
    io_->wr(SEG0(0x1fad), 0x0be05501u); writes_++;   // persistent_state, PRELOAD_SIZE 0x55
    io_->wr(SEG0(0x1fab), 1u); writes_++;            // HQD_ACTIVE
    grbmSelect(0, 0, 0, 0);
}

// ---- phases ---------------------------------------------------------------------------------------------------------
Status MesBootstrap::prelude() {
    // full.sh, before mesboot: three fixed writes. 0xA802/0xA803 are CP_MEC_CNTL (unhalt ME1/ME2).
    io_->wr(kRegPre0, 1u); writes_++;
    io_->wr(kRegPre1, 0u); writes_++;
    io_->wr(kRegPre2, kPreVal1); writes_++;
    return Status::Ok;
}

Status MesBootstrap::gart() {
    // A dedicated zero page in the gap after the PTE table, before the KIQ.
    zeroVram(kBootDefaultOff, 1024);   // 4096 bytes / 4

    // Flat page table: 32768 entries mapping GART_VA..+128 MiB to the local framebuffer, VALID|EXEC|READ|WRITE.
    for (uint64_t i = 0; i < kBootGartEntries; i++) {
        const uint64_t pte = (geom_.fbPhys + i * kBootPageBytes) | 0x71ull;
        io_->vramWr(kBootGartPtOff + i * 8ull, static_cast<uint32_t>(pte));
        io_->vramWr(kBootGartPtOff + i * 8ull + 4ull, static_cast<uint32_t>(pte >> 32));
        vramWrites_ += 2;
    }

    const uint64_t gartLast = kBootGartVa + kBootGartEntries * kBootPageBytes - 1ull;
    io_->wr(SEG0(0x1713), static_cast<uint32_t>(kBootGartVa >> 12)); writes_++;
    io_->wr(SEG0(0x1714), static_cast<uint32_t>(kBootGartVa >> 44)); writes_++;
    io_->wr(SEG0(0x1733), static_cast<uint32_t>(gartLast >> 12)); writes_++;
    io_->wr(SEG0(0x1734), static_cast<uint32_t>(gartLast >> 44)); writes_++;
    // PDB base = physical (FB_PA + vram offset), as the Linux trace.
    const uint64_t pdb = geom_.fbPhys + kBootGartPtOff;
    io_->wr(SEG0(0x16f3), static_cast<uint32_t>(pdb | 1ull)); writes_++;
    io_->wr(SEG0(0x16f4), static_cast<uint32_t>(pdb >> 32)); writes_++;

    // System aperture / AGP / defaults exactly as gfxhub_v3_0_init_system_aperture_regs.
    io_->wr(SEG0(0x167c), 0u); writes_++;              // AGP_BASE
    io_->wr(SEG0(0x167b), 0x00ffffffu); writes_++;     // AGP_BOT
    io_->wr(SEG0(0x167a), 0u); writes_++;              // AGP_TOP (AGP off)
    io_->wr(SEG0(0x167d), geom_.systemLow); writes_++;
    io_->wr(SEG0(0x167e), geom_.systemHigh); writes_++;
    io_->wr(SEG0(0x15a8), static_cast<uint32_t>(geom_.defaultPhysical >> 12)); writes_++;
    io_->wr(SEG0(0x15a9), static_cast<uint32_t>(geom_.defaultPhysical >> 44)); writes_++;
    io_->wr(SEG0(0x15cb), static_cast<uint32_t>(geom_.defaultPhysical >> 12)); writes_++;
    io_->wr(SEG0(0x15cc), static_cast<uint32_t>(geom_.defaultPhysical >> 44)); writes_++;
    io_->wr(SEG0(0x15c5), 0x00060000u); writes_++;     // L2_PROTECTION_FAULT_CNTL2
    io_->wr(SEG0(0x15c4), 0x00000002u); writes_++;     // L2_PROTECTION_FAULT_CNTL (fault handling on)
    io_->wr(SEG0(0x15ce), 0xffffffffu); writes_++;      // identity aperture LOW/HIGH (disabled)
    io_->wr(SEG0(0x15cf), 0x0000000fu); writes_++;
    io_->wr(SEG0(0x15d0), 0u); writes_++;
    io_->wr(SEG0(0x167f), 0x1859u); writes_++;          // GCMC_VM_MX_L1_TLB_CNTL

    // GCVM L2 exactly as the working Linux driver programs it.
    io_->wr(SEG0(0x15bc), 0x00080e01u); writes_++;      // GCVM_L2_CNTL
    io_->wr(SEG0(0x15bd), 0x00000003u); writes_++;      // GCVM_L2_CNTL2 (invalidate all L1 TLBs + L2)
    io_->wr(SEG0(0x15be), 0x80130009u); writes_++;      // GCVM_L2_CNTL3
    io_->wr(SEG0(0x15d4), 0x00000001u); writes_++;      // GCVM_L2_CNTL4
    io_->wr(SEG0(0x15da), 0x00003fe0u); writes_++;      // GCVM_L2_CNTL5
    io_->wr(SEG0(0x1688), 0x01fffe01u); writes_++;      // GCVM_CONTEXT0_CNTL: enable, depth 0

    // gfxhub_v3_0_program_invalidation: every invalidation engine covers everything.
    for (uint32_t e = 0; e < 18u; e++) {
        io_->wr(0x292fu + 2u * e, 0xffffffffu); writes_++;
        io_->wr(0x2930u + 2u * e, 0x0000001fu); writes_++;
    }
    // Contexts 1..15 (VMIDs) as the Linux driver enables them.
    for (uint32_t c = 1; c < 16u; c++) {
        io_->wr(0x28e8u + c, 0x01fffe07u); writes_++;
        io_->wr(0x2973u + 2u * c, 0u); writes_++;
        io_->wr(0x2974u + 2u * c, 0u); writes_++;
        io_->wr(0x2993u + 2u * c, 0xffffffffu); writes_++;
        io_->wr(0x2994u + 2u * c, 0x0000000fu); writes_++;
    }
    // SH_MEM_CONFIG / SH_MEM_BASES per VMID as in gfx_v11_0_constants_init.
    for (uint32_t v = 0; v < 16u; v++) {
        grbmSelect(0, 0, 0, v);
        io_->wr(0xa9e4u, 0x0000c00cu); writes_++;
        if (v) {
            io_->wr(0xa9e3u, v < 8u ? 0x20001000u : 0x00010002u); writes_++;
        }
    }
    grbmSelect(0, 0, 0, 0);

    // CP_DEBUG.CPG_UTCL1_ERROR_HALT_DISABLE, then the engine-17 invalidation gmc flushes use.
    const uint32_t cpDebug = io_->rd(SEG0(0x1e1f));
    io_->wr(SEG0(0x1e1f), cpDebug | 0x8000u); writes_++;
    io_->wr(SEG0(0x16ab + 17u), 0x00F80001u); writes_++;
    io_->sleepUs(2000);
    return Status::Ok;
}

Status MesBootstrap::mesStart() {
    const uint32_t ucLo = static_cast<uint32_t>(kMesUcBase);
    const uint32_t ucHi = static_cast<uint32_t>(kMesUcBase >> 32);
    io_->wr(SEG1(0x2807u), (1u << 16) | (1u << 17)); writes_++;   // PIPE0/1 RESET
    for (uint32_t p = 0; p < 2u; p++) {
        grbmSelect(3, p, 0, 0);
        io_->wr(SEG1(0x2800u), ucLo); writes_++;
        io_->wr(SEG1(0x289du), ucHi); writes_++;
    }
    grbmSelect(0, 0, 0, 0);
    io_->wr(SEG1(0x2807u), (1u << 26) | (1u << 27)); writes_++;   // PIPE0/1 ACTIVE
    io_->sleepUs(2000);
    return Status::Ok;
}

Status MesBootstrap::kiqInit() {
    // RLC_CP_SCHEDULERS: KIQ = me3 pipe1 queue0.
    uint32_t t = io_->rd(SEG1(0x98a)) & 0xffffff00u;
    t |= (3u << 5) | (1u << 3);
    io_->wr(SEG1(0x98a), t); writes_++;
    io_->wr(SEG1(0x98a), t | 0x80u); writes_++;

    mqdBuild(kBootKiqMqdOff, kBootKiqRingOff, kBootKiqWbOff, kBootKiqEopOff, kBootDbKiq, true);
    zeroVram(kBootKiqRingOff, 1024);
    zeroVram(kBootKiqWbOff, 32);
    hqdProgram(3, 1, kBootKiqMqdOff, kBootKiqRingOff, kBootKiqWbOff, 0xd8308011u,
               (kBootDbKiq << 2) | (1u << 30));
    return Status::Ok;
}

Status MesBootstrap::linuxCpInit() {
    // B-34: before any queue is mapped. CP_MEC_DOORBELL_RANGE 0x0..0x450; the gfx ring's 0x458 belongs to
    // CP_RB_DOORBELL_RANGE 0x458..0x7f8 instead.
    io_->wr(SEG0(0x1dfd), kMecDoorbellUpper); writes_++;
    io_->wr(SEG0(0x1dfc), kMecDoorbellLower); writes_++;
    io_->wr(SEG0(0x1e4e), kCpMaxContext); writes_++;
    io_->wr(SEG0(0x1deb), kCpDeviceId); writes_++;
    return Status::Ok;
}

Status MesBootstrap::sdmaUnhalt() {
    // OPT-IN. Same writes, same read-back verification and same fail-closed rollback as mesboot's sdma_unhalt.
    const uint32_t f32Orig = io_->rd(SEG1(0x589a));
    const uint32_t cntlOrig = io_->rd(SEG0(0x001c));
    const uint32_t cgcgOrig = io_->rd(SEG0(0x005c));
    io_->wr(SEG1(0x589a), f32Orig & ~1u); writes_++;          // SDMA0_F32_CNTL.HALT
    io_->wr(SEG0(0x001c), cntlOrig | (1u << 28)); writes_++;  // SDMA0_CNTL
    io_->wr(SEG0(0x005c), cgcgOrig | 2u); writes_++;          // SDMA0_RLC_CGCG_CTRL.CGCG_INT_ENABLE
    const uint32_t f32 = io_->rd(SEG1(0x589a));
    const uint32_t cntl = io_->rd(SEG0(0x001c));
    const uint32_t cgcg = io_->rd(SEG0(0x005c));
    if ((f32 & 1u) || !(cntl & (1u << 28)) || !(cgcg & 2u)) {
        io_->wr(SEG1(0x589a), f32Orig | 1u); writes_++;        // fail closed: back in halt
        sdmaVerified_ = false;
        return Status::Ok;      // mesboot continues too: an unused engine's experiment must not close the boot
    }
    return Status::Ok;
}

Status MesBootstrap::schedInit() {
    mqdBuild(kBootSchMqdOff, kBootSchRingOff, kBootSchWbOff, kBootSchEopOff, kBootDbSched, true);
    zeroVram(kBootSchRingOff, 1024);
    zeroVram(kBootSchWbOff, 32);
    hqdProgram(3, 0, kBootSchMqdOff, kBootSchRingOff, kBootSchWbOff, ringPq(),
               (kBootDbSched << 2) | (1u << 30));
    schWptr_ = 0;
    seq_ = 0;
    return Status::Ok;
}

// The scheduler-ring API submit: the caller's 64-dword frame, then one QUERY frame, the wptr shadow and the
// doorbell; then a bounded wait on the QUERY's completion fence (SCH_WB + 32) and the API status word (+64).
Status MesBootstrap::mesSubmit(uint32_t *pkt, uint32_t apiStatusDw) {
    const uint64_t statusVa = va(kBootSchWbOff + 64);
    zeroVram(kBootSchWbOff + 64, 4);
    pkt[apiStatusDw] = static_cast<uint32_t>(statusVa);
    pkt[apiStatusDw + 1] = static_cast<uint32_t>(statusVa >> 32);
    pkt[apiStatusDw + 2] = 1u;
    pkt[apiStatusDw + 3] = 0u;

    const uint32_t seq = ++seq_;
    const uint64_t fenceVa = va(kBootSchWbOff + 32);
    // The API frame.
    for (uint32_t i = 0; i < kMesApiFrameDwords; i++) {
        io_->vramWr(kBootSchRingOff + (schWptr_ + i) * 4ull, pkt[i]);
        vramWrites_++;
    }
    // The QUERY frame that follows it, exactly as mes_submit builds it.
    const uint64_t qOff = kBootSchRingOff + (schWptr_ + kMesApiFrameDwords) * 4ull;
    for (uint32_t i = 0; i < kMesApiFrameDwords; i++) {
        uint32_t v = 0;
        if (i == 0) v = header(kMesApiQueryStatus);
        else if (i == kQueryApiStatusDw) v = static_cast<uint32_t>(fenceVa);
        else if (i == kQueryApiStatusDw + 1) v = static_cast<uint32_t>(fenceVa >> 32);
        else if (i == kQueryApiStatusDw + 2) v = seq;
        io_->vramWr(qOff + i * 4ull, v);
        vramWrites_++;
    }
    schWptr_ += kMesApiFrameDwords + kMesApiFrameDwords;
    io_->vramWr(kBootSchWbOff + 16, schWptr_); vramWrites_++;
    io_->vramWr(kBootSchWbOff + 20, 0u); vramWrites_++;
    io_->doorbell(static_cast<uint64_t>(kBootDbSched) * 4ull, schWptr_); doorbells_++;

    Status st = waitFence(seq, nullptr);
    if (st != Status::Ok) return st;
    const uint32_t apiStatus = io_->vramRd(kBootSchWbOff + 64);
    if (!apiStatus) return Status::Timeout;
    return Status::Ok;
}

Status MesBootstrap::waitFence(uint32_t seq, uint32_t *statusOut) {
    for (uint32_t i = 0; i < kMesFencePollCount; i++) {
        const uint32_t fence = io_->vramRd(kBootSchWbOff + 32);
        if (fence == seq) {
            lastFence_ = fence;
            if (statusOut) *statusOut = io_->vramRd(kBootSchWbOff + 64);
            return Status::Ok;
        }
        io_->sleepUs(kMesFencePollUs);
    }
    lastFence_ = io_->vramRd(kBootSchWbOff + 32);
    return Status::Timeout;
}

Status MesBootstrap::setHwResources() {
    uint32_t pkt[kMesApiFrameDwords] = {};
    pkt[0] = header(kMesApiSetHwRsrc);
    pkt[1] = 0x0000ff00u;    // vmid_mask_mmhub (Linux dmesg on this APU)
    pkt[2] = 0x0000ff00u;    // vmid_mask_gfxhub
    pkt[3] = 0u;             // gds_size
    pkt[4] = 0u;             // paging_vmid
    for (uint32_t i = 0; i < 4u; i++) pkt[5 + i] = 0xcu;   // compute_hqd_mask: two compute queues
    pkt[13] = 0x00000002u;   // gfx_hqd_mask[0]
    pkt[15] = 0x000000fcu;   // sdma_hqd_mask[0]
    const uint64_t schCtx = va(kBootSchWbOff + 128);
    const uint64_t queryFence = va(kBootSchWbOff + 136);
    pkt[22] = static_cast<uint32_t>(schCtx);
    pkt[23] = static_cast<uint32_t>(schCtx >> 32);
    pkt[24] = static_cast<uint32_t>(queryFence);
    pkt[25] = static_cast<uint32_t>(queryFence >> 32);
    // gc_base / mmhub_base / osssys_base: the physical segment bases the MES translates.
    pkt[26] = 0x1260u; pkt[27] = 0xA000u; pkt[28] = 0x2402c00u;
    pkt[34] = 0x13200u; pkt[35] = 0x1a000u; pkt[36] = 0x2408800u;
    pkt[42] = 0x10a0u; pkt[43] = 0x240a000u;
    pkt[54] = kHwRsrcFlags;
    pkt[55] = 0u;            // no oversubscription timer (Linux does not arm one on bare metal)
    return mesSubmit(pkt, kHwRsrcApiStatusDw);
}

Status MesBootstrap::addComputeQueue() {
    zeroVram(kBootCmpRingOff, 1024);
    zeroVram(kBootCmpWbOff, 32);
    mqdBuild(kBootCmpMqdOff, kBootCmpRingOff, kBootCmpWbOff, kBootCmpEopOff, kBootDbCompute, true);

    uint32_t pkt[kMesApiFrameDwords] = {};
    pkt[0] = header(kMesApiAddQueue);
    pkt[18] = kBootDbCompute;
    const uint64_t mqd = va(kBootCmpMqdOff);
    const uint64_t wptr = va(kBootCmpWbOff + 16);
    pkt[19] = static_cast<uint32_t>(mqd);
    pkt[20] = static_cast<uint32_t>(mqd >> 32);
    pkt[21] = static_cast<uint32_t>(wptr);
    pkt[22] = static_cast<uint32_t>(wptr >> 32);
    pkt[27] = kMesQueueCompute;
    pkt[36] = kMesMapLegacyKq;
    // pipe_id / queue_id stay 0 (the legacy compute KQ is me1 pipe0 queue0, which MES maps).
    return mesSubmit(pkt, kAddQueueApiStatusDw);
}

Status MesBootstrap::addGfxQueue() {
    zeroVram(kBootGfxRingOff, static_cast<uint32_t>(kBootGfxRingDw));
    zeroVram(kBootGfxWbOff, 32);
    zeroVram(kBootGfxMqdOff, 512);

    // The RLC clear-state preamble, in its own VRAM buffer and then in the ring.
    for (uint32_t i = 0; i < kBootCsbDwords; i++) {
        io_->vramWr(kBootGfxCsbOff + static_cast<uint64_t>(i) * 4ull, kBootCsbGfx11[i]);
        vramWrites_++;
    }
    const uint64_t csbMc = va(kBootGfxCsbOff);
    io_->wr(SEG1(0x988u), static_cast<uint32_t>(csbMc >> 32)); writes_++;      // RLC_CSIB_ADDR_HI
    io_->wr(SEG1(0x987u), static_cast<uint32_t>(csbMc & 0xfffffffcull)); writes_++;   // RLC_CSIB_ADDR_LO
    io_->wr(SEG1(0x989u), kBootCsbDwords); writes_++;                          // RLC_CSIB_LENGTH
    io_->wr(SEG0(0x1dfa), kBootDbGfx << 2); writes_++;                         // CP_RB_DOORBELL_RANGE_LOWER
    io_->wr(SEG0(0x1dfb), 0x7f8u); writes_++;                                  // CP_RB_DOORBELL_RANGE_UPPER

    const uint64_t ring = va(kBootGfxRingOff);
    const uint64_t rb = ring >> 8;
    const uint64_t rptr = va(kBootGfxWbOff);
    const uint64_t wpoll = va(kBootGfxWbOff + 16);
    const uint64_t mqd = va(kBootGfxMqdOff);
    struct { uint32_t off, val; } m[] = {
        {128, static_cast<uint32_t>(mqd & 0xfffffffcull)}, {129, static_cast<uint32_t>(mqd >> 32)},
        {162, 0x00000100u}, {131, 0u}, {134, 0u}, {135, 0x00000a01u},
        {136, static_cast<uint32_t>(rb)}, {137, static_cast<uint32_t>(rb >> 32)},
        {139, static_cast<uint32_t>(rptr & 0xfffffffcull)}, {140, static_cast<uint32_t>((rptr >> 32) & 0xffffu)},
        {141, static_cast<uint32_t>(wpoll & 0xfffffffcull)}, {142, static_cast<uint32_t>((wpoll >> 32) & 0xffffu)},
        {145, 0x00a00000u | 10u | (8u << 8) | (1u << 29)},   // RB_BUFSZ 2048 dw, RB_BLKSZ 8, KMD_QUEUE
        {143, (kBootDbGfx << 2) | (1u << 30)},               // cp_rb_doorbell_control
        {138, 0u}, {149, 0u}, {150, 0u}, {130, 1u},          // cp_gfx_hqd_active
    };
    for (uint32_t i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
        io_->vramWr(kBootGfxMqdOff + static_cast<uint64_t>(m[i].off) * 4ull, m[i].val);
        vramWrites_++;
    }

    uint32_t pkt[kMesApiFrameDwords] = {};
    pkt[0] = header(kMesApiAddQueue);
    pkt[18] = kBootDbGfx;
    pkt[19] = static_cast<uint32_t>(mqd);
    pkt[20] = static_cast<uint32_t>(mqd >> 32);
    pkt[21] = static_cast<uint32_t>(wpoll);
    pkt[22] = static_cast<uint32_t>(wpoll >> 32);
    pkt[27] = kMesQueueGfx;
    pkt[36] = kMesMapLegacyKq;
    const Status st = mesSubmit(pkt, kAddQueueApiStatusDw);
    if (st != Status::Ok) return st;

    // gfx_v11_0_cp_gfx_start: the clear-state preamble goes into the gfx ring and is kicked. The adopted write
    // pointer then starts right after it.
    for (uint32_t i = 0; i < kBootCsbDwords; i++) {
        io_->vramWr(kBootGfxRingOff + static_cast<uint64_t>(i) * 4ull, kBootCsbGfx11[i]);
        vramWrites_++;
    }
    io_->vramWr(kBootGfxWbOff + 16, kBootCsbDwords); vramWrites_++;
    io_->vramWr(kBootGfxWbOff + 20, 0u); vramWrites_++;
    io_->doorbell(static_cast<uint64_t>(kBootDbGfx) * 4ull, kBootCsbDwords); doorbells_++;
    return Status::Ok;
}

// ---- the one-shot entry ---------------------------------------------------------------------------------------------
Status MesBootstrap::bootstrap(uint32_t flags, bool root) {
    const BootAccess access = bootAccess(root, latched_, flags);
    switch (access) {
    case BootAccess::NotRoot:        return Status::Unsupported;
    case BootAccess::BadFlags:       return Status::BadArgument;
    case BootAccess::AlreadyLatched: return Status::Busy;
    case BootAccess::NotReady:       return Status::NotReady;
    case BootAccess::Ok:             break;
    }
    if (!ready_ || !io_) return Status::NotReady;

    // Latch BEFORE the first write: a second call can never re-program a live GPU, even if this one fails halfway.
    latched_ = true;
    flags_ = flags;

    Status st = prelude();
    if (st != Status::Ok) return fail(st, Phase::Gart);
    phase_ = Phase::Gart;
    if ((st = gart()) != Status::Ok) return fail(st, Phase::Gart);
    phase_ = Phase::Mes;
    if ((st = mesStart()) != Status::Ok) return fail(st, Phase::Mes);
    phase_ = Phase::Kiq;
    if ((st = kiqInit()) != Status::Ok) return fail(st, Phase::Kiq);
    phase_ = Phase::CpInit;
    if ((st = linuxCpInit()) != Status::Ok) return fail(st, Phase::CpInit);
    if (flags_ & kBootFlagUnhaltSdma) {
        // An opt-in experiment whose read-back did not take is reported through sdmaVerified(), never as a silently
        // "running" SDMA0, and never as a failed bring-up of the whole GPU.
        if ((st = sdmaUnhalt()) != Status::Ok) return fail(st, Phase::CpInit);
    }
    phase_ = Phase::Sched;
    if ((st = schedInit()) != Status::Ok) return fail(st, Phase::Sched);
    phase_ = Phase::HwResources;
    if ((st = setHwResources()) != Status::Ok) return fail(st, Phase::HwResources);
    phase_ = Phase::Compute;
    if ((st = addComputeQueue()) != Status::Ok) return fail(st, Phase::Compute);
    phase_ = Phase::Gfx;
    if ((st = addGfxQueue()) != Status::Ok) return fail(st, Phase::Gfx);

    phase_ = Phase::Done;
    succeeded_ = true;
    return Status::Ok;
}

} // namespace phx::ip
} // namespace phx
