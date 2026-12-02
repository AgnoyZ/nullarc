// SPDX-License-Identifier: MIT
// ip/vcn4.cpp — the VCN 4.0.2 video block.
//
// VCN is power-gated by default (smu_v13_0_4_ppsmc.h: "PowerUpVcn 0x07: Power up VCN; VCN is power gated by
// default"). The live 4A5DC6E3 leaves it gated until tools/phxctl/vcnboot explicitly sends PowerUpVcn through the
// debug SMU selector; hw_init must NOT power it up on every boot (that would burn idle VCN power). So this block
// is VCN's place in the power ORDER only: hw_init marks it ready, powered stays false, and suspend/hw_fini are
// no-ops until something explicitly powers it. smuPowerVcn() remains the one explicit path (debug selector 100).
//
// The decode pipeline itself (tools/phxctl/vcnboot, vcndecode: PSP load, the DPG SRAM boot, the ring test) is
// the userspace bring-up's and stays there; this block is VCN's place in the power order.
#include "phx_ip.h"

namespace phx {
namespace ip {

struct Vcn {
    Device *dev;
    bool   powered;
    uint32_t instance;   // VCN instance 0 on the 780M
    uint32_t powerUps, powerDowns;
};
static Vcn g;

static Status earlyInit(void *) { return Status::Ok; }

static Status hwInit(void *ctx) {
    Vcn &v = *static_cast<Vcn *>(ctx);
    // The dependency is still part of the DAG (Vcn4 -> Smu13, Psp13): the block is only Ready after they are.
    // But nothing is sent: VCN stays power-gated until an explicit power-on path (the debug selector / vcnboot)
    // asks the SMU for PowerUpVcn 0x07. This is the live kext's cold-boot behaviour.
    v.powered = false;
    return Status::Ok;
}

static Status suspend(void *ctx) {
    Vcn &v = *static_cast<Vcn *>(ctx);
    if (!v.powered) return Status::Ok;
    const Block *smu = v.dev ? v.dev->find(IdSmu) : nullptr;
    if (!smu || !smu->ctx) return Status::NotReady;
    // PowerDownVcn: msg 0x06, arg = inst << 16. Suspend runs in REVERSE order, so this is before the SMU's own.
    const Status r = smuPowerVcn(smu->ctx, false, v.instance);
    if (r != Status::Ok) return r;
    v.powered = false;
    v.powerDowns++;
    return Status::Ok;
}

static Status resume(void *ctx) { return hwInit(ctx); }   // still gated: resume does not power VCN on
static bool   isIdle(void *ctx) { return !static_cast<Vcn *>(ctx)->powered; }
static Status hwFini(void *ctx) {
    Vcn &v = *static_cast<Vcn *>(ctx);
    if (!v.powered) return Status::Ok;
    const Block *smu = v.dev ? v.dev->find(IdSmu) : nullptr;
    if (smu && smu->ctx && smu->state != State::Off) smuPowerVcn(smu->ctx, false, v.instance);
    v.powered = false;
    return Status::Ok;   // never fails the teardown: the SMU may already be gone
}

void vcn4Bind(Device *dev, uint32_t instance, void **ctxOut) {
    g = Vcn{dev, false, instance, 0, 0};
    if (ctxOut) *ctxOut = &g;
}

Ops vcn4Ops() {
    Ops o{};
    o.early_init = earlyInit; o.hw_init = hwInit; o.suspend = suspend; o.resume = resume;
    o.is_idle = isIdle; o.hw_fini = hwFini;      // no soft_reset: a reset here is the PSP's DPG boot again
    return o;
}

} // namespace phx::ip
} // namespace phx
