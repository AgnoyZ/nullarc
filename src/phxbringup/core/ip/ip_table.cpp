// SPDX-License-Identifier: MIT
// ip/ip_table.cpp — the Device: the 780M's seven blocks, their dependency order, and the iterative traversals.
//
// The order is not a list anyone writes down: it follows from each block's dependsOnMask. The sort is Kahn's
// algorithm over a bitmask (a byte holds the set: at most 8 blocks), so the traversal is a work list, not
// recursion. A cycle is refused.
#include "phx_ip.h"

namespace phx {
namespace ip {

// ---- the 780M's DAG, as table indexes (the order the blocks are registered in) --------------------------------
//   0 Gfx11 -> Smu13(5), Psp13(6), Mes11(1)     1 Mes11 -> Psp13(6)
//   2 Sdma6 -> Mes11(1), Psp13(6)               3 Dcn314 -> Smu13(5)
//   4 Vcn4  -> Smu13(5), Psp13(6)               5 Smu13, 6 Psp13 -> nothing
enum : uint32_t { Bgfx = 0, Bmes = 1, Bsdma = 2, Bdcn = 3, Bvcn = 4, Bsmu = 5, Bpsp = 6 };
static const Mask kBit[kMaxBlocks - 1] = {1u << 0, 1u << 1, 1u << 2, 1u << 3, 1u << 4, 1u << 5, 1u << 6};
static const Mask kDeps[kMaxBlocks - 1] = {
    static_cast<Mask>(kBit[Bsmu] | kBit[Bpsp] | kBit[Bmes]),   // Gfx11
    kBit[Bpsp],                                                 // Mes11
    static_cast<Mask>(kBit[Bmes] | kBit[Bpsp]),                 // Sdma6
    kBit[Bsmu],                                                 // Dcn314
    static_cast<Mask>(kBit[Bsmu] | kBit[Bpsp]),                 // Vcn4
    0,                                                          // Smu13
    0,                                                          // Psp13
};
static const uint32_t kId[kMaxBlocks - 1] = {IdGfx, IdMes, IdSdma, IdDcn, IdVcn, IdSmu, IdPsp};
static const char *const kName[kMaxBlocks - 1] = {"gfx11", "mes11", "sdma6", "dcn314", "vcn4", "smu13", "psp13"};

typedef Ops (*OpsFn)();
static const OpsFn kTable[kMaxBlocks - 1] = {gfx11Ops, mes11Ops, sdma6Ops, dcn314Ops, vcn4Ops, smu13Ops, psp13Ops};

// ---- init / destroy -----------------------------------------------------------------------------------------------
Status Device::init(phx_os_ctx *ctx, void *mailboxCtx, SmuMessage message, Bind bind, void *bindCtx) {
    if (!ctx || !message || !bind) return Status::BadArgument;
    destroy();
    os = ctx; smuCtx = mailboxCtx; smuMessage = message;
    count = kMaxBlocks - 1;
    for (uint32_t i = 0; i < count; i++) {
        blocks[i] = Block{};
        blocks[i].name = kName[i];
        blocks[i].id = kId[i];
        blocks[i].dependsOnMask = kDeps[i];
        blocks[i].ops = kTable[i]();
        blocks[i].state = State::Off;
    }
    smuLock = phx_os_mutex_alloc(ctx, "smu", PHX_OS_RANK_SMU);
    rlcLock = phx_os_mutex_alloc(ctx, "rlc", PHX_OS_RANK_RLC);
    uint32_t order[kMaxBlocks];
    if (!smuLock || !rlcLock || !topoSort(order, true)) { destroy(); return Status::NoMemory; }
    // the shell binds the blocks' state now that the locks exist
    const Status b = bind(this, bindCtx);
    if (b != Status::Ok) { destroy(); return b; }
    for (uint32_t i = 0; i < count; i++) {
        if (!blocks[i].ctx) {
            phx_os_log(ctx, PHX_OS_LOG_ERROR, "ip: block %s has no state", blocks[i].name);
            destroy();
            return Status::NoResources;
        }
    }
    deviceState = State::Off;
    return Status::Ok;
}

void Device::destroy() {
    if (smuLock) phx_os_mutex_free(smuLock);
    if (rlcLock) phx_os_mutex_free(rlcLock);
    smuLock = nullptr; rlcLock = nullptr;
    for (uint32_t i = 0; i < kMaxBlocks; i++) blocks[i].state = State::Off;
    count = 0;
    deviceState = State::Off;
}

Block *Device::find(uint32_t id) {
    for (uint32_t i = 0; i < count; i++) if (blocks[i].id == id) return &blocks[i];
    return nullptr;
}
const Block *Device::find(uint32_t id) const {
    for (uint32_t i = 0; i < count; i++) if (blocks[i].id == id) return &blocks[i];
    return nullptr;
}

// ---- the order -----------------------------------------------------------------------------------------------------
// Kahn's algorithm. `pending` is the set of blocks not yet placed; a block is ready when every block it depends
// on is placed. Among the ready ones the lowest index goes first, so the order is a function of the table alone.
bool Device::topoSort(uint32_t *order, bool forward) const {
    Mask pending = 0;
    for (uint32_t i = 0; i < count; i++) pending = static_cast<Mask>(pending | kBit[i]);
    const Mask all = pending;
    uint32_t n = 0;
    while (pending) {
        int pick = -1;
        for (uint32_t i = 0; i < count; i++) {
            if (!(pending & kBit[i])) continue;
            const Mask deps = blocks[i].dependsOnMask;
            if (deps & static_cast<Mask>(~all)) return false;          // a dependency on a block that is not there
            if ((deps & pending) == 0) { pick = static_cast<int>(i); break; }
        }
        if (pick < 0) return false;                                    // a cycle
        order[n++] = static_cast<uint32_t>(pick);
        pending = static_cast<Mask>(pending & static_cast<Mask>(~kBit[pick]));
    }
    if (!forward) {
        for (uint32_t i = 0; i < n / 2; i++) { const uint32_t t = order[i]; order[i] = order[n - 1 - i]; order[n - 1 - i] = t; }
    }
    return true;
}

// ---- the traversals ------------------------------------------------------------------------------------------------
// One Ops member over the blocks in `order`, moving each from `from` to `to`. If a block fails, what this
// traversal already moved is taken back with `undo` (in reverse), so no half-initialised device is left behind.
Status Device::run(Member fn, const uint32_t *order, uint32_t n, State from, State to, Member undo) {
    for (uint32_t k = 0; k < n; k++) {
        Block &b = blocks[order[k]];
        if (!(b.ops.*fn) || b.state != from) continue;
        const Status r = (b.ops.*fn)(b.ctx);
        if (r == Status::Ok) { b.state = to; continue; }
        // the failure is reported after the undo, and the undo's own failures are not hidden by it
        Status back = Status::Ok;
        for (uint32_t j = k; j-- > 0;) {
            Block &u = blocks[order[j]];
            if (u.state != to) continue;
            if (u.ops.*undo) { const Status t = (u.ops.*undo)(u.ctx); if (t != Status::Ok && back == Status::Ok) back = t; }
            u.state = from;
        }
        return back != Status::Ok ? back : r;
    }
    return Status::Ok;
}

Status Device::earlyInitAll() {
    uint32_t order[kMaxBlocks];
    if (!count || !topoSort(order, true)) return Status::BadArgument;
    const Status r = run(&Ops::early_init, order, count, State::Off, State::Early, &Ops::hw_fini);
    if (r == Status::Ok) deviceState = State::Early;
    return r;
}

Status Device::hwInitAll() {
    uint32_t order[kMaxBlocks];
    if (!count || !topoSort(order, true)) return Status::BadArgument;
    const Status r = run(&Ops::hw_init, order, count, State::Early, State::Ready, &Ops::hw_fini);
    if (r == Status::Ok) deviceState = State::Ready;
    return r;
}

Status Device::suspendAll() {
    uint32_t order[kMaxBlocks];
    if (!count || !topoSort(order, false)) return Status::BadArgument;
    const Status r = run(&Ops::suspend, order, count, State::Ready, State::Suspended, &Ops::resume);
    if (r == Status::Ok) deviceState = State::Suspended;
    return r;
}

Status Device::resumeAll() {
    uint32_t order[kMaxBlocks];
    if (!count || !topoSort(order, true)) return Status::BadArgument;
    const Status r = run(&Ops::resume, order, count, State::Suspended, State::Ready, &Ops::suspend);
    if (r == Status::Ok) deviceState = State::Ready;
    return r;
}

Status Device::softReset() {
    uint32_t order[kMaxBlocks];
    if (!count || !topoSort(order, true)) return Status::BadArgument;
    for (uint32_t k = 0; k < count; k++) {
        Block &b = blocks[order[k]];
        if (!b.ops.soft_reset || b.state != State::Ready) continue;
        const Status r = b.ops.soft_reset(b.ctx);
        if (r != Status::Ok) return r;
    }
    return Status::Ok;
}

// Reverse order, to Off. A block whose fini fails stays as it is and its failure is the answer; the blocks
// after it (which depend on it) are not taken down under it.
Status Device::hwFiniAll() {
    uint32_t order[kMaxBlocks];
    if (!count || !topoSort(order, false)) return Status::BadArgument;
    Status r = Status::Ok;
    for (uint32_t k = 0; k < count; k++) {
        Block &b = blocks[order[k]];
        if (b.state == State::Off) continue;
        if (b.ops.hw_fini) {
            const Status t = b.ops.hw_fini(b.ctx);
            if (t != Status::Ok) { r = t; break; }
        }
        b.state = State::Off;
    }
    if (r == Status::Ok) deviceState = State::Off;
    return r;
}

// The ONE production binding of the seven 780M blocks. Order is the table's order; every block is bound, so a
// caller cannot omit one (the v2 shell's local copy missed SDMA, which made Device::init refuse the whole device).
Status bind780m(Device *dev, const BindParams &p) {
    if (!dev || !p.os || !p.aperture) return Status::BadArgument;
    void *c = nullptr;
    if (Block *b = dev->find(IdGfx))  {
        gfx11Bind(p.os, p.rlcLock, &c);
        if (p.bootIo) gfx11BindReset(p.bootIo, gfx11DefaultResetInputs(p.mcBase));
        b->ctx = c;
    }
    if (Block *b = dev->find(IdMes))  { mes11Bind(nullptr, nullptr, &c); b->ctx = c; }
    if (Block *b = dev->find(IdSdma)) { sdma6Bind(p.os, &c); b->ctx = c; }
    if (Block *b = dev->find(IdDcn))  { dcn314Bind(&c); b->ctx = c; }
    if (Block *b = dev->find(IdVcn))  { vcn4Bind(dev, 0, &c); b->ctx = c; }
    if (Block *b = dev->find(IdSmu))  { smu13Bind(dev, p.os, p.aperture, p.mcBase, p.pm, &c); b->ctx = c; }
    if (Block *b = dev->find(IdPsp))  { psp13Bind(p.os, &c); b->ctx = c; }
    return Status::Ok;
}

} // namespace phx::ip
} // namespace phx
