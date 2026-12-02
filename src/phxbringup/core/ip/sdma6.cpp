// SPDX-License-Identifier: MIT
// ip/sdma6.cpp — the SDMA 6.0.1 block (the copy engine).
//
// Its life cycle is tied to MES (the queues) and the PSP (firmware): after both, before neither. The block is the
// copy engine's door in the DAG; what actually moves data is the live kext's own SDMA paths (not ported here).
#include "phx_ip.h"

namespace phx {
namespace ip {

static Status earlyInit(void *) { return Status::Ok; }
static Status hwInit(void *)    { return Status::Ok; }
static Status suspend(void *)   { return Status::Ok; }
static Status resume(void *)    { return Status::Ok; }
static bool   isIdle(void *)    { return true; }
static Status hwFini(void *)    { return Status::Ok; }

// The Device requires non-null state for every block; SDMA's ops above do not read it. A stable object of its own
// keeps the slot honest without inventing state the block does not need.
static uint32_t gSdmaState;

void sdma6Bind(void **ctxOut) {
    if (ctxOut) *ctxOut = &gSdmaState;
}

Ops sdma6Ops() {
    Ops o{};
    o.early_init = earlyInit; o.hw_init = hwInit; o.suspend = suspend; o.resume = resume;
    o.is_idle = isIdle; o.hw_fini = hwFini;
    return o;
}

} // namespace phx::ip
} // namespace phx
