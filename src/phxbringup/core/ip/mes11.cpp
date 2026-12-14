// SPDX-License-Identifier: MIT
// ip/mes11.cpp — the MES 11 firmware block (the queue doors the scheduler's rings are submitted through).
//
// The live kext does not load MES itself: the firmware (brought up by the PSP, with the SMU's clocks up) is what
// adopts the rings' queues, and the driver's rings are handed to it. The block here is the life cycle around that
// -- after Psp13, before Gfx11 / Sdma6 -- and its idle test is the one the live kext polls (the MES ring's
// writeback: the firmware has consumed everything the driver wrote).
#include "phx_ip.h"

namespace phx {
namespace ip {

struct Mes {
    phx_os_ctx *os;
    const volatile uint32_t *wb;   // the scheduler's writeback for the firmware's ring: wptr (what the driver wrote)
    volatile uint32_t *rptr;       // and the firmware's rptr (how far it has consumed)
    bool ready;
};
static Mes g;

static Status earlyInit(void *) { return Status::Ok; }
static Status hwInit(void *ctx) {
    // the firmware is up once the PSP loaded it: nothing to do beyond recording it
    static_cast<Mes *>(ctx)->ready = true;
    return Status::Ok;
}
static Status suspend(void *ctx) { static_cast<Mes *>(ctx)->ready = false; return Status::Ok; }
static Status resume(void *ctx)  { static_cast<Mes *>(ctx)->ready = true;  return Status::Ok; }
static bool   isIdle(void *ctx) {
    // idle: the firmware has consumed everything the driver wrote. Both are single dwords the hardware updates
    // atomically; read rptr AFTER wptr so a concurrent writer can only make the queue look busier, never idler.
    Mes *s = static_cast<Mes *>(ctx);
    if (!s->wb || !s->rptr) return true;
    const uint32_t w = *s->wb;
    phx::atomic_compiler_fence();
    return *s->rptr == w;
}
static Status hwFini(void *ctx) { static_cast<Mes *>(ctx)->ready = false; return Status::Ok; }

// The block's state (the firmware ring's writeback and rptr): installed by the shell before the traversals.
void mes11Bind(const volatile uint32_t *wb, volatile uint32_t *rptr, void **ctxOut) {
    g = Mes{}; g.wb = wb; g.rptr = rptr;
    if (ctxOut) *ctxOut = &g;
}

Ops mes11Ops() {
    Ops o{};
    o.early_init = earlyInit; o.hw_init = hwInit; o.suspend = suspend; o.resume = resume;
    o.is_idle = isIdle; o.hw_fini = hwFini;      // no soft_reset: the firmware is not the ring
    return o;
}

} // namespace phx::ip
} // namespace phx
