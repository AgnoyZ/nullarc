// SPDX-License-Identifier: MIT
// ip/gfx11.cpp — the GC 11.0.1 graphics/compute block (the rings, the CP, the SQ).
//
// The rings themselves are the scheduler's (core/sched): what the block owns is the life cycle around them --
// brought up after the SMU (clocks), the PSP (firmware) and MES (the queue doors), taken down before them -- and
// the one recovery the live kext has for a stuck ring, gfx_v11_0_ring_soft_recovery.
//
// soft_reset is the live killWaves(): SQ_CMD kill inside RLC safe mode, under rlcLock (a leaf) and nothing
// else. The scheduler's watchdog calls it with gpuLock RELEASED, exactly as the pinned hangCheck does.
#include "phx_ip.h"

namespace phx {
namespace ip {

// gfx_v11_0_ring_soft_recovery: SQ_CMD (CMD 3 = kill) broadcast (MODE 1), limited to one VMID unless `all`,
// inside RLC safe mode. The register sequence is the live killWaves(), verbatim.
Status gfxKillWaves(phx_os_ctx *os, uint32_t vmid, bool all) {
    if (!os) return Status::NotReady;
    phx_os_mmio_write(os, kRegRlcSafeMode, 0x3);                        // CMD | MESSAGE 1: enter
    for (uint32_t i = 0; i < 1000 && (phx_os_mmio_read(os, kRegRlcSafeMode) & 1); i++) phx_os_delay_us(os, 1);
    phx_os_mmio_write(os, kRegSqCmd, 0x13u | (all ? 0u : (0x80u | (vmid & 0xfu) << 28)));
    phx_os_mmio_write(os, kRegRlcSafeMode, 0x1);                        // CMD, MESSAGE 0: exit
    return Status::Ok;
}

struct Gfx {
    phx_os_ctx *os;
    phx_os_mutex *rlcLock;     // the device's leaf lock (rank Rlc)
    uint32_t    kills;         // = debug.phx_hang_kills
};

static Gfx g;

static Status earlyInit(void *) { return Status::Ok; }
static Status hwInit(void *) { return Status::Ok; }       // the rings are adopted later (adoptQueue)
static Status suspend(void *) { return Status::Ok; }
static Status resume(void *)  { return Status::Ok; }
static bool   isIdle(void *ctx) {
    // the SQ has no wave: SQG_STATUS... the live kext polls GRBM_STATUS (0x0DE3) for the GUI active bits
    Gfx *s = static_cast<Gfx *>(ctx);
    return (phx_os_mmio_read(s->os, 0x0DE3) & 0x80000000u) == 0;
}
static Status softReset(void *ctx) {
    // every wave, under the RLC lock and nothing else (the caller holds no lock of rank above a leaf)
    Gfx *s = static_cast<Gfx *>(ctx);
    return gfxKillWavesLocked(s, 0, true);
}
static Status hwFini(void *) { return Status::Ok; }

void gfx11Bind(phx_os_ctx *os, phx_os_mutex *rlcLock, void **ctxOut) {
    g.os = os; g.rlcLock = rlcLock; g.kills = 0;
    if (ctxOut) *ctxOut = &g;
}

// What the scheduler's watchdog calls (Ops::killWaves): the same recovery, one VMID or all, under rlcLock.
Status gfxKillWavesLocked(void *ctx, uint32_t vmid, bool all) {
    Gfx *s = ctx ? static_cast<Gfx *>(ctx) : &g;
    if (!s->os || !s->rlcLock) return Status::NotReady;
    phx_os_mutex_lock(s->rlcLock);
    const Status r = gfxKillWaves(s->os, vmid, all);
    phx_os_mutex_unlock(s->rlcLock);
    if (r == Status::Ok) phx::atomic_fetch_add_i32(reinterpret_cast<volatile int32_t *>(&s->kills), 1);
    return r;
}

Ops gfx11Ops() {
    Ops o{};
    o.early_init = earlyInit; o.hw_init = hwInit; o.suspend = suspend; o.resume = resume;
    o.is_idle = isIdle; o.soft_reset = softReset; o.hw_fini = hwFini;
    return o;
}

uint32_t gfx11Kills() { return __atomic_load_n(&g.kills, __ATOMIC_ACQUIRE); }

} // namespace phx::ip
} // namespace phx
