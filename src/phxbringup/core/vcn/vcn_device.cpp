// SPDX-License-Identifier: MIT
// vcn_device.cpp — the VCN decode state machine. See vcn_device.h for the contract.
#include "vcn_device.h"

#include "vcn_ring.h"

namespace phx {
namespace vcn {

namespace {

constexpr uint32_t kCodecAvc1 = 0x61766331u;   // 'avc1'
constexpr uint32_t kCodecHvc1 = 0x68766331u;   // 'hvc1'
constexpr uint32_t kStackBytes = 128u * 1024u;
constexpr uint32_t kContextBytes = 512u * 1024u;
constexpr uint32_t kFwSharedBytes = 4096u;
constexpr uint32_t kFencePageBytes = 4096u;

bool vaCanonical(uint64_t va) {
    const uint64_t top = va >> 47;
    return top == 0 || top == 0x1FFFFull;
}

bool isPow2(uint32_t v) { return v != 0 && (v & (v - 1u)) == 0; }

} // namespace

uint64_t Device::ctxArenaBytes(const phxn_vcn_ctx_in &in, uint32_t ringDwords) {
    const uint64_t w = in.coded_width, h = in.coded_height;
    uint64_t frame = (w * h * 3u) / 2u;               // NV12
    if (in.bit_depth == 10) frame = w * h * 3u;       // P010
    frame = (frame + 4095u) & ~4095ull;
    const uint64_t dpb = static_cast<uint64_t>(in.dpb_slots ? in.dpb_slots : 1u) * frame;
    return static_cast<uint64_t>(kStackBytes) + kContextBytes + kFwSharedBytes + kFencePageBytes +
           static_cast<uint64_t>(ringDwords) * 4u + dpb + frame;
}

Status Device::validateCtxIn(const phxn_vcn_ctx_in &in, bool privileged, bool debugAllowed) {
    if (in.abi != PHXN_VCN_ABI) return Status::Unsupported;
    for (uint32_t i = 0; i < 6; i++)
        if (in.reserved[i] != 0) return Status::BadArgument;
    if (in.op != PHXN_VCN_OP_CREATE && in.op != PHXN_VCN_OP_RELEASE) return Status::BadArgument;
    if (in.op == PHXN_VCN_OP_RELEASE) {
        if (in.handle < 1 || in.handle > PHXN_VCN_MAX_TOTAL_CTX) return Status::BadArgument;
        return Status::Ok;
    }
    if (in.handle != 0) return Status::BadArgument;
    if (in.codec != kCodecAvc1 && in.codec != kCodecHvc1) return Status::BadArgument;
    if (in.coded_width < 16 || in.coded_width > PHXN_VCN_MAX_DIM || (in.coded_width & 1u)) return Status::BadArgument;
    if (in.coded_height < 16 || in.coded_height > PHXN_VCN_MAX_DIM || (in.coded_height & 1u)) return Status::BadArgument;
    if (in.bit_depth != 8 && in.bit_depth != 10) return Status::BadArgument;
    if (in.bit_depth == 10 && in.codec != kCodecHvc1) return Status::BadArgument;
    if (in.dpb_slots < 1 || in.dpb_slots > PHXN_VCN_MAX_DPB) return Status::BadArgument;
    if (in.ring_dwords != 0 && (in.ring_dwords < PHXN_VCN_MIN_RING_DW || in.ring_dwords > PHXN_VCN_MAX_RING_DW ||
                                !isPow2(in.ring_dwords)))
        return Status::BadArgument;
    const uint32_t allowed = PHXN_VCN_F_GPUVM | PHXN_VCN_F_MC;
    if (in.flags & ~allowed) return Status::BadArgument;
    if (!privileged) {
        // An unprivileged caller must use the isolated GPUVM mode; the linear-MC mode is root+phxdebug only.
        if (in.flags & PHXN_VCN_F_MC) return Status::Unsupported;
        if (!(in.flags & PHXN_VCN_F_GPUVM)) return Status::BadArgument;
    } else {
        if ((in.flags & PHXN_VCN_F_MC) && !debugAllowed) return Status::Unsupported;
        if (!(in.flags & (PHXN_VCN_F_GPUVM | PHXN_VCN_F_MC))) return Status::BadArgument;
    }
    return Status::Ok;
}

Status Device::validateSubmitIn(const phxn_vcn_submit_in &in) {
    if (in.handle < 1 || in.handle > PHXN_VCN_MAX_TOTAL_CTX) return Status::BadArgument;
    if (in.ib_dwords < 1 || in.ib_dwords > PHXN_VCN_MAX_IB_DW) return Status::BadArgument;
    if (in.timeout_ms < 1 || in.timeout_ms > PHXN_VCN_MAX_WAIT_MS) return Status::BadArgument;
    if (in.flags != 0 || in.reserved != 0) return Status::BadArgument;
    if (!vaCanonical(in.ib_va) || (in.ib_va & 3ull)) return Status::BadArgument;
    if (static_cast<uint64_t>(in.ib_dwords) > (UINT64_MAX - in.ib_va) / 4u) return Status::BadArgument;
    return Status::Ok;
}

Status Device::validateWaitIn(const phxn_vcn_wait_in &in) {
    if (in.handle < 1 || in.handle > PHXN_VCN_MAX_TOTAL_CTX) return Status::BadArgument;
    if (in.timeout_ms > PHXN_VCN_MAX_WAIT_MS) return Status::BadArgument;
    if (in.fence_seq == 0) return Status::BadArgument;
    return Status::Ok;
}

Status Device::init(phx_os_ctx *os, Backend *backend) {
    if (!os || !backend) return Status::BadArgument;
    os_ = os;
    backend_ = backend;
    lock_ = phx_os_mutex_alloc(os, "vcn-device", PHX_OS_RANK_NONE);
    if (!lock_) return Status::NoMemory;
    ringReady_ = false;
    ringIniting_ = false;
    ringKva_ = nullptr;
    ringWptr_ = 0;
    nextSeq_ = 1;
    for (uint32_t i = 0; i < kMaxCtx; i++) ctx_[i] = Ctx{};
    for (uint32_t i = 0; i < kClientVmidLast - kClientVmidFirst + 1; i++) mmhubRoot_[i] = 0;
    return Status::Ok;
}

void Device::destroy() {
    bool wasPowered = false;
    if (lock_) {
        phx_os_mutex_lock(lock_);
        for (uint32_t i = 0; i < kMaxCtx; i++) ctx_[i] = Ctx{};
        for (uint32_t i = 0; i < kClientVmidLast - kClientVmidFirst + 1; i++) mmhubRoot_[i] = 0;
        __atomic_store_n(&ctxActive_, 0, __ATOMIC_RELEASE);
        wasPowered = __atomic_load_n(&powered_, __ATOMIC_ACQUIRE) != 0;
        __atomic_store_n(&powered_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&powerRef_, 0, __ATOMIC_RELEASE);
        phx_os_mutex_unlock(lock_);
    }
    if (wasPowered && backend_) (void)backend_->powerDown();
    if (lock_) { phx_os_mutex_free(lock_); lock_ = nullptr; }
    backend_ = nullptr;
    os_ = nullptr;
}

void Device::setGate(bool on) { __atomic_store_n(&gate_, on ? 1 : 0, __ATOMIC_RELEASE); }

void Device::noteFirmwareLoaded(uint64_t fwMc, uint32_t fwBytes) {
    if (!lock_) { fwMc_ = fwMc; fwBytes_ = fwBytes; __atomic_store_n(&fwLoaded_, 1, __ATOMIC_RELEASE); return; }
    phx_os_mutex_lock(lock_);
    fwMc_ = fwMc;
    fwBytes_ = fwBytes;
    __atomic_store_n(&fwLoaded_, 1, __ATOMIC_RELEASE);
    phx_os_mutex_unlock(lock_);
}

Device::Ctx *Device::find(uint32_t connId, uint32_t handle) {
    for (uint32_t i = 0; i < kMaxCtx; i++)
        if (ctx_[i].used && ctx_[i].connId == connId && ctx_[i].handle == handle) return &ctx_[i];
    return nullptr;
}

Device::Ctx *Device::findAny(uint32_t handle) {
    for (uint32_t i = 0; i < kMaxCtx; i++)
        if (ctx_[i].used && ctx_[i].handle == handle) return &ctx_[i];
    return nullptr;
}

uint32_t Device::freeSlot() {
    for (uint32_t i = 0; i < kMaxCtx; i++)
        if (!ctx_[i].used) return i;
    return kMaxCtx;
}

uint32_t Device::liveForConn(uint32_t connId) const {
    uint32_t n = 0;
    for (uint32_t i = 0; i < kMaxCtx; i++)
        if (ctx_[i].used && ctx_[i].connId == connId) n++;
    return n;
}

void Device::refreshRetired(Ctx &c, uint32_t fence) {
    // The Device has one dense sequence space. A context retires exactly the sequences it issued that the engine's
    // fence has now passed; anything else (including every sequence another context issued) is none of its business.
    uint32_t kept = 0;
    for (uint32_t i = 0; i < c.inflightCount; i++) {
        const uint32_t s = c.inflightSeqs[i];
        if (s <= fence) {
            if (s > c.retiredSeq) c.retiredSeq = s;
        } else {
            c.inflightSeqs[kept++] = s;
        }
    }
    c.inflightCount = kept;
}

void Device::failAllLocked() {
    for (uint32_t i = 0; i < kMaxCtx; i++)
        if (ctx_[i].used) ctx_[i].faulted = true;
}

void Device::markUnprogrammedLocked() {
    // Every MMHUB context view is gone after a power cycle: forget the cached bases so the next create/submit
    // programs its VMID again.
    for (uint32_t i = 0; i < kClientVmidLast - kClientVmidFirst + 1; i++) mmhubRoot_[i] = 0;
}

bool Device::mmhubStaleLocked(uint32_t vmid, uint64_t pageTableBase) const {
    if (vmid < kClientVmidFirst || vmid > kClientVmidLast) return true;
    return mmhubRoot_[vmid - kClientVmidFirst] != pageTableBase;
}

void Device::reprogramLive() {
    if (!lock_ || !backend_) return;
    struct Vmid { uint32_t vmid; uint64_t pt; };
    Vmid list[kClientVmidLast - kClientVmidFirst + 1];
    uint32_t n = 0;
    phx_os_mutex_lock(lock_);
    for (uint32_t i = 0; i < kMaxCtx && n < sizeof(list) / sizeof(list[0]); i++) {
        if (!ctx_[i].used) continue;
        bool dup = false;
        for (uint32_t j = 0; j < n; j++)
            if (list[j].vmid == ctx_[i].vmid) dup = true;
        if (dup) continue;
        list[n].vmid = ctx_[i].vmid;
        list[n].pt = ctx_[i].pageTableBase;
        n++;
    }
    phx_os_mutex_unlock(lock_);

    bool ok[sizeof(list) / sizeof(list[0])] = {};
    for (uint32_t i = 0; i < n; i++) ok[i] = backend_->programVmid(list[i].vmid, list[i].pt) == Status::Ok;

    // Only the VMIDs whose programming actually succeeded are recorded; a failed one is retried by the first
    // create/submit that names its context.
    phx_os_mutex_lock(lock_);
    for (uint32_t i = 0; i < n; i++)
        if (ok[i] && list[i].vmid >= kClientVmidFirst && list[i].vmid <= kClientVmidLast)
            mmhubRoot_[list[i].vmid - kClientVmidFirst] = list[i].pt;
    phx_os_mutex_unlock(lock_);
}

Status Device::ensureRing() {
    if (!lock_) return Status::NotReady;
    phx_os_mutex_lock(lock_);
    for (;;) {
        if (ringReady_) { phx_os_mutex_unlock(lock_); return Status::Ok; }
        if (!ringIniting_) break;
        (void)phx_os_mutex_sleep(lock_, reinterpret_cast<void *>(kEvent), 0);
    }
    ringIniting_ = true;
    phx_os_mutex_unlock(lock_);

    uint32_t *rk = nullptr;
    uint32_t rd = 0;
    uint64_t rm = 0, fv = 0;
    uint32_t fd = 0;
    Status r = backend_ ? backend_->kernelRing(&rk, &rd, &rm, &fv, &fd) : Status::NotReady;
    if (r == Status::Ok && (!rk || rd < 256u || !isPow2(rd))) r = Status::NotReady;

    phx_os_mutex_lock(lock_);
    if (r == Status::Ok) {
        ringKva_ = rk;
        ringDwords_ = rd;
        ringMc_ = rm;
        fenceGpuVa_ = fv;
        fenceDwords_ = fd;
        ringReady_ = true;
    }
    ringIniting_ = false;
    (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
    phx_os_mutex_unlock(lock_);
    return r;
}

Status Device::ensurePowered() {
    if (!lock_) return Status::NotReady;
    phx_os_mutex_lock(lock_);
    for (;;) {
        // A create must not attach to a block that is being powered down for sleep, and a latched device fault is
        // terminal. Both are decided under the lock that suspect/recover also take, so there is no window where a
        // fresh reference is handed out behind a power-down in flight.
        if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&deviceFaulted_, __ATOMIC_ACQUIRE)) {
            phx_os_mutex_unlock(lock_);
            return Status::NotReady;
        }
        if (!transition_) {
            if (__atomic_load_n(&powered_, __ATOMIC_ACQUIRE)) {
                __atomic_add_fetch(&powerRef_, 1, __ATOMIC_RELAXED);
                phx_os_mutex_unlock(lock_);
                return Status::Ok;
            }
            break;
        }
        (void)phx_os_mutex_sleep(lock_, reinterpret_cast<void *>(kEvent), 0);
    }
    transition_ = 1;
    // Reserve our reference; undone if the backend refuses.
    __atomic_add_fetch(&powerRef_, 1, __ATOMIC_RELAXED);
    phx_os_mutex_unlock(lock_);

    Status r = backend_ ? backend_->powerUp() : Status::NotReady;
    // A fresh power-up invalidates every MMHUB context view; program the live VMIDs again before anyone submits.
    if (r == Status::Ok) reprogramLive();

    phx_os_mutex_lock(lock_);
    if (r == Status::Ok) {
        __atomic_store_n(&powered_, 1, __ATOMIC_RELEASE);
        // The backend's boot ringtest left the engine's RPTR/WPTR at initialWptr(), so the ring stays in sync.
        ringWptr_ = backend_->initialWptr();
    } else {
        if (__atomic_load_n(&powerRef_, __ATOMIC_RELAXED)) __atomic_sub_fetch(&powerRef_, 1, __ATOMIC_RELAXED);
    }
    transition_ = 0;
    (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
    phx_os_mutex_unlock(lock_);
    return r;
}

void Device::dropPower() {
    bool doDown = false;
    if (!lock_) return;
    phx_os_mutex_lock(lock_);
    if (__atomic_load_n(&powerRef_, __ATOMIC_RELAXED)) __atomic_sub_fetch(&powerRef_, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&powerRef_, __ATOMIC_RELAXED) == 0 &&
        __atomic_load_n(&powered_, __ATOMIC_ACQUIRE)) {
        for (;;) {
            if (!transition_) { transition_ = 1; doDown = true; break; }
            (void)phx_os_mutex_sleep(lock_, reinterpret_cast<void *>(kEvent), 0);
            if (__atomic_load_n(&powerRef_, __ATOMIC_RELAXED) != 0 ||
                !__atomic_load_n(&powered_, __ATOMIC_ACQUIRE))
                break;
        }
    }
    phx_os_mutex_unlock(lock_);
    if (doDown) {
        (void)(backend_ ? backend_->powerDown() : Status::NotReady);
        phx_os_mutex_lock(lock_);
        __atomic_store_n(&powered_, 0, __ATOMIC_RELEASE);
        // The block is off, so no MMHUB context view survives: the next submit reprograms its VMID.
        markUnprogrammedLocked();
        transition_ = 0;
        (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
        phx_os_mutex_unlock(lock_);
    }
}

void Device::dropPowerBy(uint32_t n) {
    for (uint32_t i = 0; i < n; i++) dropPower();
}

void Device::recover() {
    bool doIt = false;
    if (!lock_) return;
    phx_os_mutex_lock(lock_);
    if (!__atomic_load_n(&deviceFaulted_, __ATOMIC_ACQUIRE)) {
        for (;;) {
            if (!transition_) {
                transition_ = 1;
                doIt = true;
                // The power cycle below drops every MMHUB context view.
                markUnprogrammedLocked();
                break;
            }
            (void)phx_os_mutex_sleep(lock_, reinterpret_cast<void *>(kEvent), 0);
        }
    }
    phx_os_mutex_unlock(lock_);
    if (!doIt) return;

    Status d = backend_ ? backend_->powerDown() : Status::NotReady;
    Status u = backend_ ? backend_->powerUp() : Status::NotReady;
    if (u == Status::Ok) reprogramLive();

    phx_os_mutex_lock(lock_);
    __atomic_add_fetch(&resets_, 1, __ATOMIC_RELAXED);
    if (d != Status::Ok || u != Status::Ok) {
        __atomic_store_n(&deviceFaulted_, 1, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&powered_, 1, __ATOMIC_RELEASE);
        ringWptr_ = backend_->initialWptr();
    }
    failAllLocked();
    transition_ = 0;
    (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
    phx_os_mutex_unlock(lock_);
}

Status Device::create(uint32_t connId, const phxn_vcn_ctx_in &in, const CtxInfo &info, bool privileged,
                      bool debugAllowed, uint32_t *handleOut, phxn_vcn_ctx_out *out) {
    if (out) {
        phxn_vcn_ctx_out zero{};
        *out = zero;
        out->status = static_cast<uint32_t>(Status::Ok);
    }
    if (!gateOn()) { if (out) out->status = static_cast<uint32_t>(Status::Unsupported); return Status::Unsupported; }
    if (!backend_ || !lock_) return Status::NotReady;
    Status v = validateCtxIn(in, privileged, debugAllowed);
    if (v != Status::Ok) { if (out) out->status = static_cast<uint32_t>(v); return v; }
    if (in.op == PHXN_VCN_OP_RELEASE) {
        Status rel = release(connId, in.handle);
        if (out) out->status = static_cast<uint32_t>(rel);
        return rel;
    }

    if (!firmwareLoaded()) { if (out) out->status = static_cast<uint32_t>(Status::NotReady); return Status::NotReady; }
    if (faulted() || __atomic_load_n(&suspended_, __ATOMIC_ACQUIRE)) {
        if (out) out->status = static_cast<uint32_t>(Status::NotReady);
        return Status::NotReady;
    }
    if (in.flags & PHXN_VCN_F_MC) {
        // The linear-MC mode cannot be isolated and is never offered to a client; the ring is still kernel-owned.
        if (!privileged || !debugAllowed) { if (out) out->status = static_cast<uint32_t>(Status::Unsupported); return Status::Unsupported; }
    }
    // vmid 0 means "assign one": the shell no longer has a GCVM VmidLender identity for a VCN-only client, so
    // the Device hands the context a dedicated MMHUB VMID. An explicit 8..15 stays accepted for tests/root.
    if ((info.vmid != 0 && (info.vmid < kClientVmidFirst || info.vmid > kClientVmidLast)) ||
        !info.pageTableBase || (info.pageTableBase & 4095ull)) {
        if (out) out->status = static_cast<uint32_t>(Status::BadArgument);
        return Status::BadArgument;
    }
    Status rr = ensureRing();
    if (rr != Status::Ok) { if (out) out->status = static_cast<uint32_t>(Status::NotReady); return Status::NotReady; }

    const uint32_t ringDwords = in.ring_dwords ? in.ring_dwords : ringDwords_;
    const uint64_t arena = ctxArenaBytes(in, ringDwords);
    if (arena > PHXN_VCN_MAX_ARENA) { if (out) out->status = static_cast<uint32_t>(Status::NoResources); return Status::NoResources; }

    // Reserve a slot and enforce the per-connection and connection-total quotas before powering anything up.
    uint32_t slot = kMaxCtx;
    uint32_t handle = 0;
    phx_os_mutex_lock(lock_);
    if (liveForConn(connId) >= PHXN_VCN_MAX_CTX) {
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::NoResources);
        return Status::NoResources;
    }
    uint64_t connArena = 0;
    for (uint32_t i = 0; i < kMaxCtx; i++)
        if (ctx_[i].used && ctx_[i].connId == connId) connArena += ctx_[i].arenaBytes;
    if (connArena + arena > 2ull * PHXN_VCN_MAX_ARENA) {
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::NoResources);
        return Status::NoResources;
    }
    slot = freeSlot();
    if (slot >= kMaxCtx) {
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::NoResources);
        return Status::NoResources;
    }
    handle = slot + 1u;
    // Deterministic MMHUB VMID assignment: device slots 0..63 map onto VMIDs 8..15 (slot & 7). Two contexts can
    // therefore share a VMID, which is safe because every submission re-emits the VM-flush prefix (base |3 +
    // ENG0 invalidation) immediately before its IB, and the Device reprograms the out-of-band context whenever
    // the cached base differs (below and in submit).
    const uint32_t vmid = info.vmid ? info.vmid : kClientVmidFirst + (slot & 7u);
    Ctx &c = ctx_[slot];
    c = Ctx{};
    c.used = true;
    c.handle = handle;
    c.connId = connId;
    c.pid = info.pid;
    c.vmid = vmid;
    c.pageTableBase = info.pageTableBase;
    c.codec = in.codec;
    c.width = in.coded_width;
    c.height = in.coded_height;
    c.bitDepth = in.bit_depth;
    c.dpbSlots = in.dpb_slots;
    c.flags = in.flags;
    c.arenaBytes = arena;
    phx_os_mutex_unlock(lock_);

    Status pr = ensurePowered();
    if (pr != Status::Ok) {
        phx_os_mutex_lock(lock_);
        ctx_[slot] = Ctx{};
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(pr);
        return pr;
    }

    // Program this client's MMHUB VM_CONTEXT<vmid> before the context can be submitted to. ensurePowered() already
    // did it when it had to power the block up; on the already-powered fast path (or when another context shares
    // this VMID with a different page table) it is still stale. The check and the program both run under lock_ so
    // two concurrent creates/submits cannot interleave a program for the same VMID.
    phx_os_mutex_lock(lock_);
    if (mmhubStaleLocked(vmid, info.pageTableBase)) {
        const Status pv = backend_->programVmid(vmid, info.pageTableBase);
        if (pv != Status::Ok) {
            ctx_[slot] = Ctx{};
            phx_os_mutex_unlock(lock_);
            dropPower();
            if (out) out->status = static_cast<uint32_t>(pv);
            return pv;
        }
        mmhubRoot_[vmid - kClientVmidFirst] = info.pageTableBase;
    }
    __atomic_add_fetch(&ctxActive_, 1, __ATOMIC_RELAXED);
    const bool showKernel = privileged && (in.flags & PHXN_VCN_F_MC);
    if (out) {
        out->handle = handle;
        out->vmid = vmid;
        out->ring_dwords = ringDwords_;
        out->wb_dwords = fenceDwords_;
        out->ring_va = showKernel ? ringMc_ : 0;
        out->wb_va = showKernel ? fenceGpuVa_ : 0;
        out->arena_bytes = 0;     // the client owns and accounts its own BOs
        out->arena_va = 0;
        out->doorbell_offset = 0;
        out->power_state = __atomic_load_n(&powered_, __ATOMIC_ACQUIRE) ? 1u : 0u;
        out->status = static_cast<uint32_t>(Status::Ok);
        out->reserved = 0;
    }
    phx_os_mutex_unlock(lock_);
    if (handleOut) *handleOut = handle;
    return Status::Ok;
}

Status Device::release(uint32_t connId, uint32_t handle) {
    if (!gateOn()) return Status::Unsupported;
    if (!lock_) return Status::NotReady;
    bool found = false;
    phx_os_mutex_lock(lock_);
    Ctx *c = find(connId, handle);
    if (c && c->used) {
        found = true;
        c->quarantined = c->faulted;   // a faulted context's GPU state is only dropped at close
        c->used = false;
        c->handle = 0;
        if (__atomic_load_n(&ctxActive_, __ATOMIC_RELAXED)) __atomic_sub_fetch(&ctxActive_, 1, __ATOMIC_RELAXED);
    }
    phx_os_mutex_unlock(lock_);
    if (!found) return Status::NotFound;
    dropPower();
    return Status::Ok;
}

Status Device::submit(uint32_t connId, const phxn_vcn_submit_in &in, bool covered, bool awake, uint64_t ibMcAddr,
                      phxn_vcn_submit_out *out) {
    if (out) {
        phxn_vcn_submit_out zero{};
        *out = zero;
    }
    if (!gateOn()) { if (out) out->status = static_cast<uint32_t>(Status::Unsupported); return Status::Unsupported; }
    Status v = validateSubmitIn(in);
    if (v != Status::Ok) {
        __atomic_add_fetch(&errors_, 1, __ATOMIC_RELAXED);
        if (out) out->status = static_cast<uint32_t>(v);
        return v;
    }
    if (!lock_ || !backend_) return Status::NotReady;
    if (faulted() || __atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) || !awake) {
        if (out) out->status = static_cast<uint32_t>(Status::NotReady);
        return Status::NotReady;
    }
    if (!covered) {
        __atomic_add_fetch(&errors_, 1, __ATOMIC_RELAXED);
        if (out) out->status = static_cast<uint32_t>(Status::BadArgument);
        return Status::BadArgument;
    }
    // The resolved IB address is written verbatim into INDIRECT_BUFFER, which requires a 4-byte-aligned MC address
    // exactly like the VA contract the packet used to carry. The shell only produces one for a resolved range.
    if (ibMcAddr & 3ull) {
        __atomic_add_fetch(&errors_, 1, __ATOMIC_RELAXED);
        if (out) out->status = static_cast<uint32_t>(Status::BadArgument);
        return Status::BadArgument;
    }

    phx_os_mutex_lock(lock_);
    Ctx *c = find(connId, in.handle);
    if (!c) {
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::NotFound);
        return Status::NotFound;
    }
    if (c->faulted || !__atomic_load_n(&powered_, __ATOMIC_ACQUIRE) || transition_) {
        // `transition_` covers a power cycle in flight (suspend, a release that drops the last reference, recover):
        // the ring and every MMHUB context view may be changing, so a submit waits for the next call.
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::NotReady);
        return Status::NotReady;
    }

    // MMHUB VM_CONTEXT<vmid> must hold THIS context's page table before the packet that names it is placed. The
    // check and program run under lock_ (the ACK poll's 100 us delay is under the OS under-lock cap), so two
    // contexts that share a VMID (slot & 7) can never program it concurrently. placeDecodeSubmission() then emits
    // the same base |3 and ENG0 invalidation in the ring immediately before the IB, which is what actually makes
    // each individual submission run under the right page table.
    if (mmhubStaleLocked(c->vmid, c->pageTableBase)) {
        const Status pv = backend_->programVmid(c->vmid, c->pageTableBase);
        if (pv != Status::Ok) {
            phx_os_mutex_unlock(lock_);
            if (out) out->status = static_cast<uint32_t>(pv);
            return pv;
        }
        mmhubRoot_[c->vmid - kClientVmidFirst] = c->pageTableBase;
    }

    const uint32_t fence = backend_->fenceValue();
    refreshRetired(*c, fence);
    if (c->inflightCount >= PHXN_VCN_MAX_INFLIGHT) {
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::Busy);
        return Status::Busy;
    }

    // Ring space is checked BEFORE anything is written. A full ring is a retryable Busy: no packet bytes, no
    // error counter, no context fault, no power-cycle recovery. The bound is the worst-case packet size from any
    // start position, and 128 dwords are kept clear for the engine's own progress.
    uint32_t rptr = 0;
    if (backend_->ringRptr(&rptr) != Status::Ok) {
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::NotReady);
        return Status::NotReady;
    }
    const uint32_t mask = ringDwords_ - 1u;
    const uint32_t idx = static_cast<uint32_t>(ringWptr_) & mask;
    const uint32_t used = (idx + ringDwords_ - (rptr & mask)) & mask;
    if (used + kMaxSubmissionDwords > ringDwords_ - 128u) {
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::Busy);
        return Status::Busy;
    }

    const uint32_t seq = nextSeq_;
    RingPlacement p{};
    // INDIRECT_BUFFER carries the IB's MC/physical address (ibMcAddr), NEVER the client's GPU VA (in.ib_va): the
    // VCN VCPU fetches the IB with an MC address, while the packet's vmid translates only the job's data. The shell
    // resolved in.ib_va through the connection's mappings and failed closed (covered == false) when it could not.
    if (!placeDecodeSubmission(ringKva_, ringDwords_, ringWptr_, c->vmid, c->pageTableBase, ibMcAddr, in.ib_dwords,
                               fenceGpuVa_, seq, &p)) {
        c->errors++;
        __atomic_add_fetch(&errors_, 1, __ATOMIC_RELAXED);
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::NoResources);
        return Status::NoResources;
    }
    Status k = backend_->kick(p.nextWptrDw);
    if (k == Status::Busy) {
        // The engine's pointer moved between our check and the kick. The staged bytes are simply overwritten by
        // the next submission: the write pointer (and the sequence) never advanced, so this is not an error.
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::Busy);
        return Status::Busy;
    }
    if (k != Status::Ok) {
        // The packet is in the ring; the engine may or may not consume it. Fail closed: fault the context and run
        // the one bounded recovery (the ring position is not reused until the block is re-booted).
        c->errors++;
        __atomic_add_fetch(&errors_, 1, __ATOMIC_RELAXED);
        c->faulted = true;
        phx_os_mutex_unlock(lock_);
        recover();
        if (out) out->status = static_cast<uint32_t>(k);
        return k;
    }
    ringWptr_ = p.nextWptrDw;
    nextSeq_++;
    c->inflightSeqs[c->inflightCount++] = seq;
    c->recent[c->recentPos % kRecentSeqs] = seq;
    c->recentPos++;
    c->decodes++;
    __atomic_add_fetch(&decodes_, 1, __ATOMIC_RELAXED);
    if (out) {
        out->fence_seq = seq;
        out->status = static_cast<uint32_t>(Status::Ok);
        out->retired_seq = c->retiredSeq;
    }
    phx_os_mutex_unlock(lock_);
    return Status::Ok;
}

Status Device::wait(uint32_t connId, const phxn_vcn_wait_in &in, bool awake, phxn_vcn_wait_out *out) {
    if (out) {
        phxn_vcn_wait_out zero{};
        *out = zero;
    }
    if (!gateOn()) { if (out) out->status = static_cast<uint32_t>(Status::Unsupported); return Status::Unsupported; }
    Status v = validateWaitIn(in);
    if (v != Status::Ok) { if (out) out->status = static_cast<uint32_t>(v); return v; }
    if (!lock_ || !backend_) return Status::NotReady;
    if (faulted() || __atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) || !awake) {
        if (out) out->status = static_cast<uint32_t>(Status::NotReady);
        return Status::NotReady;
    }

    phx_os_mutex_lock(lock_);
    Ctx *c = find(connId, in.handle);
    if (!c) { phx_os_mutex_unlock(lock_); if (out) out->status = static_cast<uint32_t>(Status::NotFound); return Status::NotFound; }
    if (c->faulted) {
        phx_os_mutex_unlock(lock_);
        if (out) { out->state = 2; out->status = static_cast<uint32_t>(Status::NotReady); out->retired_seq = c->retiredSeq; }
        return Status::NotReady;
    }
    // The sequence must have been issued by this context (bounded history), never a made-up or foreign one.
    bool issued = false;
    const uint32_t have = c->recentPos < kRecentSeqs ? c->recentPos : kRecentSeqs;
    for (uint32_t i = 0; i < have; i++)
        if (c->recent[i] == in.fence_seq) issued = true;
    if (!issued) { phx_os_mutex_unlock(lock_); if (out) out->status = static_cast<uint32_t>(Status::BadArgument); return Status::BadArgument; }
    const uint32_t deadlineMs = in.timeout_ms;
    phx_os_mutex_unlock(lock_);

    const uint64_t start = phx_os_time_ns(os_);
    const uint64_t budgetNs = static_cast<uint64_t>(deadlineMs) * 1000000ull;
    uint32_t retired = 0;
    for (;;) {
        const uint32_t fence = backend_->fenceValue();
        if (fence >= in.fence_seq) {
            phx_os_mutex_lock(lock_);
            Ctx *cur = find(connId, in.handle);
            if (!cur) {
                phx_os_mutex_unlock(lock_);
                if (out) out->status = static_cast<uint32_t>(Status::NotFound);
                return Status::NotFound;
            }
            refreshRetired(*cur, fence);
            retired = cur->retiredSeq;
            const bool bad = cur->faulted;
            phx_os_mutex_unlock(lock_);
            if (bad) {
                if (out) { out->state = 2; out->status = static_cast<uint32_t>(Status::NotReady); out->retired_seq = retired; }
                return Status::NotReady;
            }
            if (out) { out->state = 0; out->status = static_cast<uint32_t>(Status::Ok); out->retired_seq = retired; }
            return Status::Ok;
        }
        if (deadlineMs == 0) break;
        const uint64_t now = phx_os_time_ns(os_);
        const uint64_t elapsed = now - start;
        if (elapsed >= budgetNs) break;
        const uint64_t remain = budgetNs - elapsed;
        phx_os_sleep_us(os_, remain < 1000000ull ? static_cast<uint32_t>(remain) : 1000u);
    }
    if (deadlineMs == 0) {
        phx_os_mutex_lock(lock_);
        Ctx *cur = find(connId, in.handle);
        if (cur) refreshRetired(*cur, backend_->fenceValue());
        retired = cur ? cur->retiredSeq : 0;
        const bool bad = !cur || cur->faulted;
        phx_os_mutex_unlock(lock_);
        if (bad) {
            if (out) { out->state = 2; out->status = static_cast<uint32_t>(Status::NotReady); out->retired_seq = retired; }
            return Status::NotReady;
        }
        if (out) { out->state = 1; out->status = static_cast<uint32_t>(Status::Ok); out->retired_seq = retired; }
        return Status::Ok;
    }

    // Deadline reached: count it, fault the context stickily, and run exactly one bounded recovery.
    phx_os_mutex_lock(lock_);
    Ctx *cur = find(connId, in.handle);
    if (cur) {
        cur->errors++;
        cur->faulted = true;
        retired = cur->retiredSeq;
    }
    __atomic_add_fetch(&errors_, 1, __ATOMIC_RELAXED);
    phx_os_mutex_unlock(lock_);
    // Capture the wedged engine state BEFORE recover() power-cycles the block and destroys the evidence.
    backend_->logTimeoutDiag(static_cast<uint32_t>(in.fence_seq));
    recover();
    if (out) {
        out->state = 2;
        out->status = static_cast<uint32_t>(Status::Timeout);
        out->retired_seq = retired;
    }
    return Status::Timeout;
}

void Device::stats(uint32_t connId, uint32_t handle, phxn_vcn_stats_out *out) {
    if (!out) return;
    phxn_vcn_stats_out zero{};
    *out = zero;
    if (lock_) phx_os_mutex_lock(lock_);
    out->power_state = __atomic_load_n(&powered_, __ATOMIC_ACQUIRE) ? 1u : 0u;
    out->ctx_active = __atomic_load_n(&ctxActive_, __ATOMIC_RELAXED);
    out->power_ref = __atomic_load_n(&powerRef_, __ATOMIC_RELAXED);
    out->resets = __atomic_load_n(&resets_, __ATOMIC_RELAXED);
    if (handle == 0) {
        out->decodes = __atomic_load_n(&decodes_, __ATOMIC_RELAXED);
        out->errors = __atomic_load_n(&errors_, __ATOMIC_RELAXED);
        out->retired_seq = 0;
    } else {
        Ctx *c = find(connId, handle);
        if (c && backend_) refreshRetired(*c, backend_->fenceValue());
        if (c) {
            out->decodes = c->decodes;
            out->errors = c->errors;
            out->retired_seq = c->retiredSeq;
        } else {
            out->decodes = 0;
            out->errors = 0;
            out->retired_seq = 0;
        }
    }
    if (lock_) phx_os_mutex_unlock(lock_);
}

void Device::clientClose(uint32_t connId) {
    if (!lock_) return;
    uint32_t released = 0;
    phx_os_mutex_lock(lock_);
    for (uint32_t i = 0; i < kMaxCtx; i++) {
        if (ctx_[i].used && ctx_[i].connId == connId) {
            ctx_[i].quarantined = ctx_[i].faulted;
            ctx_[i].used = false;
            ctx_[i].handle = 0;
            released++;
        }
    }
    if (released) {
        const uint32_t cur = __atomic_load_n(&ctxActive_, __ATOMIC_RELAXED);
        __atomic_store_n(&ctxActive_, cur >= released ? cur - released : 0, __ATOMIC_RELEASE);
    }
    phx_os_mutex_unlock(lock_);
    dropPowerBy(released);
}

void Device::suspendAll() {
    if (!lock_) return;
    bool down = false;
    phx_os_mutex_lock(lock_);
    __atomic_store_n(&suspended_, 1, __ATOMIC_RELEASE);
    failAllLocked();
    while (__atomic_load_n(&powered_, __ATOMIC_ACQUIRE)) {
        if (!transition_) { transition_ = 1; down = true; break; }
        (void)phx_os_mutex_sleep(lock_, reinterpret_cast<void *>(kEvent), 0);
    }
    phx_os_mutex_unlock(lock_);
    if (down) {
        (void)(backend_ ? backend_->powerDown() : Status::NotReady);
        phx_os_mutex_lock(lock_);
        __atomic_store_n(&powered_, 0, __ATOMIC_RELEASE);
        markUnprogrammedLocked();
        transition_ = 0;
        (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
        phx_os_mutex_unlock(lock_);
    }
}

void Device::resumeAll() {
    if (!lock_) return;
    phx_os_mutex_lock(lock_);
    __atomic_store_n(&suspended_, 0, __ATOMIC_RELEASE);
    // Contexts that existed across the sleep stay faulted: their GPU state has to be re-created, not trusted.
    phx_os_mutex_unlock(lock_);
}

} // namespace vcn
} // namespace phx
