// SPDX-License-Identifier: MIT
// ip/psp13.cpp — the PSP 13 firmware block (the security processor: it loads every other firmware).
//
// The PSP is a root of the DAG: Smu13 and Psp13 depend on nothing, everything else depends on Psp13 (through
// Mes11 or directly). The live kext's PSP work (pspWaitTos, the TOS boot, the indirect DPG SRAM boot that
// vcnboot uses) is the firmware's own sequence and stays where it is; this block is its place in the order.
#include "phx_ip.h"

namespace phx {
namespace ip {

// psp_wait_for(C2PMSG_64, MBOX_TOS_RESP_FLAG, MBOX_TOS_RESP_MASK): response flag set and status 0. The live
// constants: PHX_PSP_C2PMSG_64 (dword), PHX_MBOX_TOS_READY / PHX_MBOX_TOS_MASK.
static constexpr uint32_t kRegC2Pmsg64  = 0x16080;
static constexpr uint32_t kTosReady     = 0x80000000u;
static constexpr uint32_t kTosMask      = 0x8000FFFFu;

struct Psp {
    phx_os_ctx *os;
    bool tosUp;
};
static Psp g;

static Status earlyInit(void *) { return Status::Ok; }
static Status hwInit(void *ctx) {
    // The TOS is up when the response flag reads back set with status 0 (pspWaitTos, bounded). This is TELEMETRY
    // only: after mesboot has already loaded the PSP firmware the flag can legitimately read down, and refusing
    // bring-up here would unwind the whole device and brick adoptQueue. The block records what it saw and is Ready.
    Psp *s = static_cast<Psp *>(ctx);
    s->tosUp = (phx_os_mmio_read(s->os, kRegC2Pmsg64) & kTosMask) == kTosReady;
    return Status::Ok;
}
static Status suspend(void *ctx) { static_cast<Psp *>(ctx)->tosUp = false; return Status::Ok; }
static Status resume(void *ctx)  { return hwInit(ctx); }
static bool   isIdle(void *)     { return true; }   // the PSP is never "busy" from the driver's point of view
static Status hwFini(void *ctx) { static_cast<Psp *>(ctx)->tosUp = false; return Status::Ok; }

void psp13Bind(phx_os_ctx *os, void **ctxOut) {
    g = Psp{os, false};
    if (ctxOut) *ctxOut = &g;
}

bool psp13TosUp() { return g.tosUp; }

Ops psp13Ops() {
    Ops o{};
    o.early_init = earlyInit; o.hw_init = hwInit; o.suspend = suspend; o.resume = resume;
    o.is_idle = isIdle; o.hw_fini = hwFini;      // no soft_reset: a reset here reloads the firmware
    return o;
}

} // namespace phx::ip
} // namespace phx
