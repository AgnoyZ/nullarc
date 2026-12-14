// SPDX-License-Identifier: MIT
// ip/dcn314.cpp — the DCN 3.1.4 display block: a LIFE-CYCLE WRAPPER ONLY.
//
// It exists so that display is brought up after the SMU (clocks) and taken down before it, in the same order as
// every other block -- and so that a suspend / resume walks it in its place. display/dc, DML, DRM, TTM and
// linuxkpi are NOT ported: the scanout itself is PhxAccel's (src/phxaccel, the NullMoth accelerator).
#include "phx_ip.h"

namespace phx {
namespace ip {

struct Dcn {
    bool on;
};
static Dcn g;

static Status earlyInit(void *) { return Status::Ok; }
static Status hwInit(void *ctx) { static_cast<Dcn *>(ctx)->on = true; return Status::Ok; }
static Status suspend(void *ctx) { static_cast<Dcn *>(ctx)->on = false; return Status::Ok; }
static Status resume(void *ctx)  { static_cast<Dcn *>(ctx)->on = true;  return Status::Ok; }
static bool   isIdle(void *ctx) { return !static_cast<Dcn *>(ctx)->on; }
static Status hwFini(void *ctx) { static_cast<Dcn *>(ctx)->on = false; return Status::Ok; }

// The block's state is installed by the shell (the accelerator's device): blocks[].ctx
void dcn314Bind(void **ctxOut) {
    g = Dcn{};
    if (ctxOut) *ctxOut = &g;
}

Ops dcn314Ops() {
    Ops o{};
    o.early_init = earlyInit; o.hw_init = hwInit; o.suspend = suspend; o.resume = resume;
    o.is_idle = isIdle; o.hw_fini = hwFini;
    return o;
}

} // namespace phx::ip
} // namespace phx
