// SPDX-License-Identifier: MIT
// vcn_device.cpp — the VCN decode state machine. See vcn_device.h for the contract.
#include "vcn_device.h"

#include "vcn_ring.h"

namespace phx {
namespace vcn {

namespace {

constexpr uint32_t kCodecAvc1 = 0x61766331u;   // 'avc1'
constexpr uint32_t kCodecHvc1 = 0x68766331u;   // 'hvc1'
constexpr uint32_t kCodecVp9 = 0x76703039u;    // 'vp09'
constexpr uint32_t kCodecAv1 = 0x61763031u;    // 'av01'
constexpr uint32_t kStackBytes = 128u * 1024u;
constexpr uint32_t kContextBytes = 512u * 1024u;
constexpr uint32_t kFwSharedBytes = 4096u;
constexpr uint32_t kFencePageBytes = 4096u;

bool vaCanonical(uint64_t va) {
    const uint64_t top = va >> 47;
    return top == 0 || top == 0x1FFFFull;
}

bool isPow2(uint32_t v) { return v != 0 && (v & (v - 1u)) == 0; }

bool roundUpPage(uint64_t v, uint64_t *out) {
    if (v == 0 || v > UINT64_MAX - 4095ull) return false;
    *out = (v + 4095ull) & ~4095ull;
    return *out != 0;
}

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
    if (in.codec != kCodecAvc1 && in.codec != kCodecHvc1 &&
        in.codec != kCodecVp9 && in.codec != kCodecAv1) return Status::BadArgument;
    if (in.coded_width < 16 || in.coded_width > PHXN_VCN_MAX_DIM || (in.coded_width & 1u)) return Status::BadArgument;
    if (in.coded_height < 16 || in.coded_height > PHXN_VCN_MAX_DIM || (in.coded_height & 1u)) return Status::BadArgument;
    if (in.bit_depth != 8 && in.bit_depth != 10) return Status::BadArgument;
    if (in.bit_depth == 10 && in.codec == kCodecAvc1) return Status::BadArgument;
    if (in.dpb_slots < 1 || in.dpb_slots > PHXN_VCN_MAX_DPB) return Status::BadArgument;
    if (in.ring_dwords != 0 && (in.ring_dwords < PHXN_VCN_MIN_RING_DW || in.ring_dwords > PHXN_VCN_MAX_RING_DW ||
                                !isPow2(in.ring_dwords)))
        return Status::BadArgument;
    const uint32_t allowed = PHXN_VCN_F_GPUVM | PHXN_VCN_F_MC | PHXN_VCN_F_COHERENT_MC | PHXN_VCN_F_ENCODE |
                             PHXN_VCN_F_GPUVM_BO;
    if (in.flags & ~allowed) return Status::BadArgument;
    // The two linear modes are different contracts: F_MC is the debug-only root path, F_COHERENT_MC is the
    // client-visible arena path. A request that names both is ambiguous, so refuse it.
    if ((in.flags & PHXN_VCN_F_MC) && (in.flags & PHXN_VCN_F_COHERENT_MC)) return Status::BadArgument;
    // Dynamic VCN GPUVM BO mode is its own address-space contract and cannot be combined with any other mode.
    if (in.flags & PHXN_VCN_F_GPUVM_BO) {
        if (in.flags & (PHXN_VCN_F_GPUVM | PHXN_VCN_F_MC | PHXN_VCN_F_COHERENT_MC)) return Status::BadArgument;
        return Status::Ok;   // client-visible like coherent (not debug-gated)
    }
    if (!privileged) {
        // An unprivileged caller uses either the isolated GPUVM mode or the coherent all-MC arena. The debug-only
        // linear-MC mode (F_MC) is never offered to it.
        if (in.flags & PHXN_VCN_F_MC) return Status::Unsupported;
        if (!(in.flags & (PHXN_VCN_F_GPUVM | PHXN_VCN_F_COHERENT_MC))) return Status::BadArgument;
    } else {
        if ((in.flags & PHXN_VCN_F_MC) && !debugAllowed) return Status::Unsupported;
        if (!(in.flags & (PHXN_VCN_F_GPUVM | PHXN_VCN_F_MC | PHXN_VCN_F_COHERENT_MC))) return Status::BadArgument;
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
    for (uint32_t i = 0; i < kMaxBos; i++) bos_[i] = Bo{};
    nextBoId_ = 1;
    for (uint32_t i = 0; i < kClientVmidLast - kClientVmidFirst + 1; i++) mmhubRoot_[i] = 0;
    return Status::Ok;
}

void Device::destroy() {
    bool wasPowered = false;
    // DMA-live teardown: every remaining BO is quarantined, never freed/unmapped, because the GPU may still be
    // reading it. This runs with no Device lock held around the backend call.
    abandonAllBos();
    if (lock_) {
        phx_os_mutex_lock(lock_);
        for (uint32_t i = 0; i < kMaxCtx; i++) {
            freeArenaLocked(ctx_[i]);
            ctx_[i] = Ctx{};
        }
        for (uint32_t i = 0; i < kClientVmidLast - kClientVmidFirst + 1; i++) mmhubRoot_[i] = 0;
        __atomic_store_n(&ctxActive_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&boActive_, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&boBytes_, 0, __ATOMIC_RELEASE);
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
void Device::setGpuVmGate(bool on) { __atomic_store_n(&gpuVmGate_, on ? 1 : 0, __ATOMIC_RELEASE); }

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

void Device::freeArenaLocked(Ctx &c) {
    if (c.arenaId && backend_) (void)backend_->arenaFree(c.arenaId);
    c.arenaId = 0;
    c.arenaMcBase = 0;
    c.arenaMcBytes = 0;
    c.coherentMc = false;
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
        // Both modes run under a programmed VMID 8..15: a GPUVM context points at its Space root, a coherent-MC
        // context at the shared kernel coherent table (which maps its arena MC VA to the frame-buffer PA). Either
        // way the MMHUB context must be re-programmed after a power cycle.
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
    // Coherent all-MC arena mode: the job runs under a device-assigned MMHUB VMID 8..15 in a kernel-owned host-RAM
    // arena, so there is no client GPUVM page table to name. The default GPUVM mode keeps its vmid/page-table
    // contract exactly as before.
    const bool coherent = (in.flags & PHXN_VCN_F_COHERENT_MC) != 0;
    const bool gpuVmBo = (in.flags & PHXN_VCN_F_GPUVM_BO) != 0;
    if (gpuVmBo && !gpuVmGateOn()) {
        if (out) out->status = static_cast<uint32_t>(Status::Unsupported);
        return Status::Unsupported;
    }
    // vmid 0 means "assign one": the shell no longer has a GCVM VmidLender identity for a VCN-only client, so
    // the Device hands the context a dedicated MMHUB VMID. An explicit 8..15 stays accepted for tests/root.
    if (coherent || gpuVmBo) {
        if (info.vmid != 0 || info.pageTableBase != 0) {
            if (out) out->status = static_cast<uint32_t>(Status::BadArgument);
            return Status::BadArgument;
        }
    } else if ((info.vmid != 0 && (info.vmid < kClientVmidFirst || info.vmid > kClientVmidLast)) ||
               !info.pageTableBase || (info.pageTableBase & 4095ull)) {
        if (out) out->status = static_cast<uint32_t>(Status::BadArgument);
        return Status::BadArgument;
    }
    Status rr = ensureRing();
    if (rr != Status::Ok) { if (out) out->status = static_cast<uint32_t>(Status::NotReady); return Status::NotReady; }

    const uint32_t ringDwords = in.ring_dwords ? in.ring_dwords : ringDwords_;
    const uint64_t arena = ctxArenaBytes(in, ringDwords);
    // The GPUVM path only *accounts* the client's own BOs against a generous bound. The coherent-MC path really
    // allocates the arena from the bounded VRAM pool, so it has the smaller per-context cap. Dynamic VCN GPUVM
    // allocates no slab: every buffer is a selector-130 BO governed by the BO quotas.
    if (!gpuVmBo && (coherent ? (arena > PHXN_VCN_MAX_MC_ARENA) : (arena > PHXN_VCN_MAX_ARENA))) {
        if (out) out->status = static_cast<uint32_t>(Status::NoResources);
        return Status::NoResources;
    }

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
    // A coherent context may consume the whole per-connection quota (one 128 MiB arena), so a high-reference
    // 1080p or 4K stream fits without raising the connection's bound. The device-wide bound stays the 2-arena pool.
    const uint64_t connCap = coherent ? PHXN_VCN_MAX_MC_ARENA : 2ull * PHXN_VCN_MAX_ARENA;
    const uint64_t chargeArena = gpuVmBo ? 0ull : arena;
    if (!gpuVmBo && connArena + arena > connCap) {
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
    // therefore share a VMID, which is safe because a GPUVM submission re-emits the VM-flush prefix (base |3 +
    // ENG0 invalidation) immediately before its IB, and every create/submit reprograms the out-of-band context
    // whenever the cached base differs. A coherent-MC context uses the same VMIDs 8..15 but points at the shared
    // kernel coherent table, so its pageTableBase is the backend's coherent root, not a client Space.
    const uint32_t vmid = info.vmid ? info.vmid : kClientVmidFirst + (slot & 7u);
    // Allocate the coherent-MC arena while the slot is reserved. Backend::arenaAlloc is pure bookkeeping (a
    // free-list walk); it never sleeps, so holding lock_ is legal. A failure releases the slot and nothing else.
    uint32_t arenaId = 0;
    uint64_t arenaMcBase = 0, arenaMcBytes = 0;
    // The coherent page table is built before the first create (the backend's kernelRing() builds it off
    // the Device lock). Refuse the create if it is missing rather than stage an IB into an unprogrammed VMID.
    uint64_t coherentRoot = 0;
    if (coherent) {
        const Status ar = backend_->arenaAlloc(arena, &arenaId, &arenaMcBase, &arenaMcBytes);
        if (ar != Status::Ok || !arenaId || !arenaMcBase || arenaMcBytes < arena) {
            if (arenaId) (void)backend_->arenaFree(arenaId);
            ctx_[slot] = Ctx{};
            phx_os_mutex_unlock(lock_);
            if (out) out->status = static_cast<uint32_t>(Status::NoResources);
            return Status::NoResources;
        }
        coherentRoot = backend_->coherentPtRoot();
        if (!coherentRoot || (coherentRoot & 4095ull)) {
            (void)backend_->arenaFree(arenaId);
            ctx_[slot] = Ctx{};
            phx_os_mutex_unlock(lock_);
            if (out) out->status = static_cast<uint32_t>(Status::NotReady);
            return Status::NotReady;
        }
        setLastStep(5);   // create -> arenaAlloc done
    } else if (gpuVmBo) {
        coherentRoot = backend_->vcnVmRoot();
        if (!coherentRoot || (coherentRoot & 4095ull)) {
            ctx_[slot] = Ctx{};
            phx_os_mutex_unlock(lock_);
            if (out) out->status = static_cast<uint32_t>(Status::NotReady);
            return Status::NotReady;
        }
    }
    Ctx &c = ctx_[slot];
    c = Ctx{};
    c.used = true;
    c.handle = handle;
    c.connId = connId;
    c.pid = info.pid;
    c.vmid = vmid;
    c.pageTableBase = (coherent || gpuVmBo) ? coherentRoot : info.pageTableBase;
    c.codec = in.codec;
    c.width = in.coded_width;
    c.height = in.coded_height;
    c.bitDepth = in.bit_depth;
    c.dpbSlots = in.dpb_slots;
    c.flags = in.flags;
    c.arenaBytes = chargeArena;
    c.coherentMc = coherent;
    c.gpuVmBo = gpuVmBo;
    c.isEncode = (in.flags & PHXN_VCN_F_ENCODE) != 0;
    c.arenaId = arenaId;
    c.copyPins = 0;
    c.arenaMcBase = arenaMcBase;
    c.arenaMcBytes = arenaMcBytes;
    phx_os_mutex_unlock(lock_);

    Status pr = ensurePowered();
    if (pr != Status::Ok) {
        phx_os_mutex_lock(lock_);
        freeArenaLocked(ctx_[slot]);
        ctx_[slot] = Ctx{};
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(pr);
        return pr;
    }
    setLastStep(4);   // create -> powerUp done

    // Program this context's MMHUB VM_CONTEXT<vmid> before it can be submitted to. ensurePowered() already did it
    // when it had to power the block up; on the already-powered fast path (or when another context shares this
    // VMID with a different page table) it is still stale. A coherent-MC context programs the backend's identity
    // root here; a GPUVM context programs its Space root. The check and the program both run under lock_ so two
    // concurrent creates/submits cannot interleave a program for the same VMID.
    phx_os_mutex_lock(lock_);
    Ctx &cc = ctx_[slot];
    if (mmhubStaleLocked(cc.vmid, cc.pageTableBase)) {
        const Status pv = backend_->programVmid(cc.vmid, cc.pageTableBase);
        if (pv != Status::Ok) {
            freeArenaLocked(cc);
            ctx_[slot] = Ctx{};
            phx_os_mutex_unlock(lock_);
            dropPower();
            if (out) out->status = static_cast<uint32_t>(pv);
            return pv;
        }
        mmhubRoot_[cc.vmid - kClientVmidFirst] = cc.pageTableBase;
    }
    setLastStep(6);   // create -> programVmid done
    __atomic_add_fetch(&ctxActive_, 1, __ATOMIC_RELAXED);
    setLastStep(7);   // create complete
    const bool showKernel = privileged && (in.flags & PHXN_VCN_F_MC);
    if (out) {
        out->handle = handle;
        // The ABI documents vmid 0 for a coherent-MC context (PHXN_VCN_CTX_F_MC_ARENA): userspace never uses the
        // field, and keeping it 0 keeps libphxvcnvt AB9B7365 forward/backward compatible without a rebuild. The
        // programmed MMHUB VMID (8..15) is kernel-internal.
        out->vmid = (coherent || gpuVmBo) ? 0u : vmid;
        out->ring_dwords = ringDwords_;
        out->wb_dwords = fenceDwords_;
        out->ring_va = showKernel ? ringMc_ : 0;
        out->wb_va = showKernel ? fenceGpuVa_ : 0;
        out->arena_bytes = coherent ? arenaMcBytes : 0;   // GPUVM/dynamic: the client owns and accounts its own BOs
        out->arena_va = coherent ? arenaMcBase : 0;
        out->doorbell_offset = 0;
        out->power_state = __atomic_load_n(&powered_, __ATOMIC_ACQUIRE) ? 1u : 0u;
        out->status = static_cast<uint32_t>(Status::Ok);
        out->reserved = coherent ? PHXN_VCN_CTX_F_MC_ARENA : (gpuVmBo ? PHXN_VCN_CTX_F_GPUVM_BO : 0u);
    }
    phx_os_mutex_unlock(lock_);
    if (handleOut) *handleOut = handle;
    return Status::Ok;
}

Status Device::arenaIo(uint32_t connId, uint32_t handle, uint64_t offset, void *buf, uint32_t bytes, bool toArena,
                       uint32_t *doneOut) {
    if (doneOut) *doneOut = 0;
    if (!buf || bytes == 0 || bytes > PHXN_VCN_ARENA_IO_MAX || (offset & 3ull)) return Status::BadArgument;
    if (!lock_ || !backend_) return Status::NotReady;
    // Pin the context under lock_ and drop lock_ before calling backend_->arenaCopy() so the backend may map a
    // short-lived <= 4 MiB chunk window without ever holding an IOLock across a blocking OS call.
    uint32_t arenaId = 0;
    phx_os_mutex_lock(lock_);
    Ctx *c = find(connId, handle);
    if (!c || !c->coherentMc || !c->arenaId) {
        phx_os_mutex_unlock(lock_);
        return Status::Unsupported;
    }
    if (offset > c->arenaMcBytes || bytes > c->arenaMcBytes - offset) {
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    arenaId = c->arenaId;
    c->copyPins++;
    phx_os_mutex_unlock(lock_);

    setLastStep(12);   // arenaIo enter
    const Status r = backend_->arenaCopy(arenaId, offset, buf, bytes, toArena);
    setLastStep(13);   // arenaIo exit

    phx_os_mutex_lock(lock_);
    Ctx *after = find(connId, handle);
    if (after && after->copyPins) {
        after->copyPins--;
        if (after->copyPins == 0) (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
    }
    if (r == Status::Ok) {
        __atomic_add_fetch(&arenaOps_, 1, __ATOMIC_RELAXED);
        if (doneOut) *doneOut = bytes;
    }
    phx_os_mutex_unlock(lock_);
    return r;
}

Status Device::arenaBulk(uint32_t connId, uint32_t handle, uint64_t offset, void *buf, uint32_t bytes, bool toArena,
                         uint32_t *copiedOut) {
    if (copiedOut) *copiedOut = 0;
    if (!buf || bytes == 0 || bytes > PHXN_VCN_BULK_IO_MAX || (offset & 3ull)) return Status::BadArgument;
    if (!lock_ || !backend_) return Status::NotReady;
    // Pin the context under lock_ and drop lock_ before calling backend_->arenaCopyBulk() so short-lived chunk
    // mappings run lock-free without stalling stats/wait/other contexts or violating no-blocking-under-lock.
    uint32_t arenaId = 0;
    phx_os_mutex_lock(lock_);
    Ctx *c = find(connId, handle);
    if (!c || !c->coherentMc || !c->arenaId) {
        phx_os_mutex_unlock(lock_);
        return Status::Unsupported;
    }
    if (offset > c->arenaMcBytes || bytes > c->arenaMcBytes - offset) {
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    arenaId = c->arenaId;
    c->copyPins++;
    phx_os_mutex_unlock(lock_);

    setLastStep(10);   // arenaBulk enter
    const Status r = backend_->arenaCopyBulk(arenaId, offset, buf, bytes, toArena);
    setLastStep(11);   // arenaBulk exit

    phx_os_mutex_lock(lock_);
    Ctx *after = find(connId, handle);
    if (after && after->copyPins) {
        after->copyPins--;
        if (after->copyPins == 0) (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
    }
    if (r == Status::Ok) {
        __atomic_add_fetch(&bulkOps_, 1, __ATOMIC_RELAXED);
        if (copiedOut) *copiedOut = bytes;
    }
    phx_os_mutex_unlock(lock_);
    return r;
}

// ---- selectors 130/131: dynamic VCN GPUVM BOs ----------------------------------------------------------------
Status Device::validateBoIn(const phxn_vcn_bo &in) {
    if (in.abi != PHXN_VCN_ABI) return Status::Unsupported;
    if (in.op != PHXN_VCN_BO_OP_CREATE && in.op != PHXN_VCN_BO_OP_FREE && in.op != PHXN_VCN_BO_OP_QUERY)
        return Status::BadArgument;
    for (uint32_t i = 0; i < 4; i++)
        if (in.reserved[i] != 0) return Status::BadArgument;
    if (in.handle < 1 || in.handle > PHXN_VCN_MAX_TOTAL_CTX) return Status::BadArgument;
    if (in.op == PHXN_VCN_BO_OP_CREATE) {
        if (in.flags & ~(PHXN_VCN_BO_F_EXEC | PHXN_VCN_BO_F_READ | PHXN_VCN_BO_F_WRITE | PHXN_VCN_BO_F_NO_HIGH_UMA))
            return Status::BadArgument;
        uint64_t rounded = 0;
        if (in.size == 0 || in.size > PHXN_VCN_MAX_BO_BYTES || !roundUpPage(in.size, &rounded) ||
            rounded > PHXN_VCN_MAX_BO_BYTES)
            return Status::BadArgument;
        if (in.alignment != 0 &&
            (in.alignment < 4096ull || in.alignment > (2ull << 20) ||
             (in.alignment & (in.alignment - 1ull)) != 0))
            return Status::BadArgument;
        return Status::Ok;
    }
    if (in.flags != 0 || in.bo_handle == 0 || in.bo_handle > PHXN_VCN_MAX_BO_PER_CONN) return Status::BadArgument;
    return Status::Ok;
}

Device::Bo *Device::findBoLocked(uint32_t connId, uint32_t ctxHandle, uint32_t handle) {
    if (!handle) return nullptr;
    for (uint32_t i = 0; i < kMaxBos; i++) {
        Bo &b = bos_[i];
        if (b.used && !b.pending && !b.quarantined && b.connId == connId && b.ctxHandle == ctxHandle &&
            b.handle == handle)
            return &b;
    }
    return nullptr;
}

uint32_t Device::activeVmidMaskLocked() const {
    uint32_t mask = 0;
    for (uint32_t i = 0; i < kMaxCtx; i++) {
        const Ctx &c = ctx_[i];
        if (!c.used) continue;
        if (c.vmid >= kClientVmidFirst && c.vmid <= kClientVmidLast) mask |= 1u << (c.vmid - kClientVmidFirst);
    }
    return mask;
}

bool Device::ibCoveredByBoLocked(const Ctx &c, uint64_t va, uint64_t bytes) const {
    if (bytes == 0) return false;
    for (uint32_t i = 0; i < kMaxBos; i++) {
        const Bo &b = bos_[i];
        if (!b.used || b.pending || b.quarantined) continue;
        if (b.connId != c.connId || b.ctxHandle != c.handle) continue;
        if (!(b.flags & PHXN_VCN_BO_F_EXEC)) continue;
        if (va < b.va) continue;
        const uint64_t rel = va - b.va;
        if (rel > b.bytes || bytes > b.bytes - rel) continue;
        return true;
    }
    return false;
}

void Device::reapCtxBos(uint32_t connId, uint32_t ctxHandle, bool forceQuarantine) {
    if (!lock_ || !backend_) return;
    for (;;) {
        bool found = false;
        bool quarantine = forceQuarantine;
        bool skipBackend = false;
        uint32_t id = 0, vmid = 0;
        phx_os_mutex_lock(lock_);
        for (uint32_t i = 0; i < kMaxBos; i++) {
            Bo &b = bos_[i];
            if (!b.used || b.pending || b.connId != connId || b.ctxHandle != ctxHandle) continue;
            found = true;
            id = b.id;
            vmid = b.vmid;
            const bool wasQuarantined = b.quarantined;
            if (wasQuarantined) {
                quarantine = true;
                skipBackend = true;
            } else {
                if (__atomic_load_n(&boActive_, __ATOMIC_RELAXED)) __atomic_sub_fetch(&boActive_, 1, __ATOMIC_RELAXED);
                if (boBytes_ >= b.bytes) __atomic_sub_fetch(&boBytes_, b.bytes, __ATOMIC_RELAXED);
                else __atomic_store_n(&boBytes_, 0, __ATOMIC_RELEASE);
            }
            b = Bo{};
            break;
        }
        phx_os_mutex_unlock(lock_);
        if (!found) break;
        if (skipBackend) continue;
        if (!quarantine) {
            const Status u = backend_->gpuVmUnmapPt(id);
            if (u != Status::Ok) {
                (void)backend_->gpuVmFreeBacking(id, true);
                __atomic_add_fetch(&boQuarantine_, 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
                continue;
            }
            uint32_t mask = 0;
            phx_os_mutex_lock(lock_);
            mask = activeVmidMaskLocked();
            if (vmid >= kClientVmidFirst && vmid <= kClientVmidLast) mask |= 1u << (vmid - kClientVmidFirst);
            const Status inv = backend_->gpuVmInvalidate(mask);
            phx_os_mutex_unlock(lock_);
            if (inv != Status::Ok) {
                (void)backend_->gpuVmFreeBacking(id, true);
                __atomic_add_fetch(&boQuarantine_, 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
                continue;
            }
            if (backend_->gpuVmFreeBacking(id, false) != Status::Ok)
                __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
        } else {
            (void)backend_->gpuVmFreeBacking(id, true);
            __atomic_add_fetch(&boQuarantine_, 1, __ATOMIC_RELAXED);
        }
    }
}

void Device::abandonAllBos() {
    if (!lock_ || !backend_) return;
    for (;;) {
        uint32_t id = 0;
        bool found = false;
        bool already = false;
        phx_os_mutex_lock(lock_);
        for (uint32_t i = 0; i < kMaxBos; i++) {
            Bo &b = bos_[i];
            if (!b.used) continue;
            found = true;
            id = b.id;
            already = b.quarantined;
            if (!already) {
                if (!b.pending) {
                    if (__atomic_load_n(&boActive_, __ATOMIC_RELAXED)) __atomic_sub_fetch(&boActive_, 1, __ATOMIC_RELAXED);
                    if (boBytes_ >= b.bytes) __atomic_sub_fetch(&boBytes_, b.bytes, __ATOMIC_RELAXED);
                    else __atomic_store_n(&boBytes_, 0, __ATOMIC_RELEASE);
                }
            }
            b = Bo{};
            break;
        }
        phx_os_mutex_unlock(lock_);
        if (!found) break;
        if (already) continue;
        (void)backend_->gpuVmFreeBacking(id, true);
        __atomic_add_fetch(&boQuarantine_, 1, __ATOMIC_RELAXED);
    }
}

Status Device::boControl(uint32_t connId, const phxn_vcn_bo &in, phxn_vcn_bo *out) {
    if (out) {
        *out = in;
        out->va = 0;
        out->bo_handle = 0;
        out->size = 0;
        out->status = static_cast<uint32_t>(Status::Ok);
    }
    const auto fail = [&](Status s) -> Status {
        if (out) out->status = static_cast<uint32_t>(s);
        return s;
    };
    if (!gateOn() || !gpuVmGateOn()) return fail(Status::Unsupported);
    const Status v = validateBoIn(in);
    if (v != Status::Ok) return fail(v);
    if (!lock_ || !backend_) return fail(Status::NotReady);
    if (faulted() || __atomic_load_n(&suspended_, __ATOMIC_ACQUIRE)) return fail(Status::NotReady);

    if (in.op == PHXN_VCN_BO_OP_CREATE) {
        uint64_t rounded = 0;
        if (!roundUpPage(in.size, &rounded)) return fail(Status::BadArgument);
        uint32_t token = 0, handle = 0;
        uint32_t vmid = 0;
        phx_os_mutex_lock(lock_);
        Ctx *c = find(connId, in.handle);
        if (!c) {
            phx_os_mutex_unlock(lock_);
            return fail(Status::NotFound);
        }
        if (!c->gpuVmBo) {
            phx_os_mutex_unlock(lock_);
            return fail(Status::BadArgument);
        }
        if (c->closing || c->faulted) {
            phx_os_mutex_unlock(lock_);
            return fail(Status::NotReady);
        }
        uint64_t connBytes = 0, ctxBytes = 0;
        for (uint32_t i = 0; i < kMaxBos; i++) {
            const Bo &b = bos_[i];
            if (!b.used) continue;
            if (b.connId == connId) {
                connBytes += b.bytes;
                if (b.ctxHandle == in.handle) ctxBytes += b.bytes;
            }
        }
        if (connBytes + rounded > PHXN_VCN_BO_CONN_CAP || ctxBytes + rounded > PHXN_VCN_BO_CTX_CAP) {
            __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
            phx_os_mutex_unlock(lock_);
            return fail(Status::NoResources);
        }
        uint32_t slot = kMaxBos;
        for (uint32_t i = 0; i < kMaxBos; i++) {
            if (!bos_[i].used) { slot = i; break; }
        }
        if (slot >= kMaxBos) {
            __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
            phx_os_mutex_unlock(lock_);
            return fail(Status::NoResources);
        }
        // Connection-local BO handle: lowest free 1..PHXN_VCN_MAX_BO_PER_CONN (includes pending/quarantined entries).
        for (uint32_t cand = 1; cand <= PHXN_VCN_MAX_BO_PER_CONN && !handle; cand++) {
            bool taken = false;
            for (uint32_t i = 0; i < kMaxBos; i++)
                if (bos_[i].used && bos_[i].connId == connId && bos_[i].handle == cand) { taken = true; break; }
            if (!taken) handle = cand;
        }
        if (!handle) {
            __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
            phx_os_mutex_unlock(lock_);
            return fail(Status::NoResources);
        }
        token = nextBoId_++;
        if (token == 0 || nextBoId_ == 0) {
            nextBoId_ = 1;
            token = nextBoId_++;
        }
        Bo &b = bos_[slot];
        b = Bo{};
        b.used = true;
        b.pending = true;
        b.id = token;
        b.handle = handle;
        b.connId = connId;
        b.ctxHandle = in.handle;
        b.vmid = c->vmid;
        b.flags = in.flags;
        b.bytes = rounded;
        vmid = c->vmid;
        c->boPins++;
        phx_os_mutex_unlock(lock_);

        uint64_t va = 0, backendBytes = 0;
        const Status ms = backend_->gpuVmMap(token, rounded, in.alignment, in.flags, &va, &backendBytes);
        if (ms != Status::Ok || !va || (va & 4095ull) || backendBytes < rounded) {
            if (ms == Status::Ok) {
                (void)backend_->gpuVmUnmapPt(token);
                (void)backend_->gpuVmFreeBacking(token, false);
            }
            phx_os_mutex_lock(lock_);
            Ctx *cur = find(connId, in.handle);
            if (cur && cur->boPins) {
                cur->boPins--;
                if (cur->boPins == 0) (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
            }
            bos_[slot] = Bo{};
            phx_os_mutex_unlock(lock_);
            __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
            return fail(ms != Status::Ok ? ms : Status::NoMemory);
        }

        phx_os_mutex_lock(lock_);
        Ctx *cur = find(connId, in.handle);
        if (!cur || !cur->used || cur->closing) {
            if (cur && cur->boPins) {
                cur->boPins--;
                if (cur->boPins == 0) (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
            }
            bos_[slot] = Bo{};
            phx_os_mutex_unlock(lock_);
            (void)backend_->gpuVmUnmapPt(token);
            (void)backend_->gpuVmFreeBacking(token, false);
            __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
            return fail(Status::NotReady);
        }
        const uint32_t mask = activeVmidMaskLocked() |
                              ((vmid >= kClientVmidFirst && vmid <= kClientVmidLast) ? (1u << (vmid - kClientVmidFirst)) : 0u);
        const Status inv = backend_->gpuVmInvalidate(mask);
        if (inv != Status::Ok) {
            if (cur->boPins) {
                cur->boPins--;
                if (cur->boPins == 0) (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
            }
            bos_[slot] = Bo{};
            phx_os_mutex_unlock(lock_);
            (void)backend_->gpuVmUnmapPt(token);
            (void)backend_->gpuVmFreeBacking(token, false);
            __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
            return fail(inv);
        }
        Bo &pub = bos_[slot];
        pub.pending = false;
        pub.va = va;
        pub.bytes = rounded;
        if (cur->boPins) {
            cur->boPins--;
            if (cur->boPins == 0) (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
        }
        __atomic_add_fetch(&boActive_, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&boBytes_, rounded, __ATOMIC_RELAXED);
        phx_os_mutex_unlock(lock_);
        if (out) {
            out->size = rounded;
            out->va = va;
            out->bo_handle = handle;
            out->status = static_cast<uint32_t>(Status::Ok);
        }
        return Status::Ok;
    }

    // FREE / QUERY
    uint32_t id = 0, vmid = 0, handle = in.bo_handle;
    bool quarantine = false;
    phx_os_mutex_lock(lock_);
    Ctx *c = find(connId, in.handle);
    if (!c) {
        phx_os_mutex_unlock(lock_);
        return fail(Status::NotFound);
    }
    if (!c->gpuVmBo) {
        phx_os_mutex_unlock(lock_);
        return fail(Status::BadArgument);
    }
    Bo *b = findBoLocked(connId, in.handle, handle);
    if (!b) {
        // A pending BO is not a valid handle yet; distinguish Busy from NotFound when the handle exists but is pending.
        for (uint32_t i = 0; i < kMaxBos; i++) {
            const Bo &p = bos_[i];
            if (p.used && p.pending && p.connId == connId && p.ctxHandle == in.handle && p.handle == handle) {
                phx_os_mutex_unlock(lock_);
                return fail(Status::Busy);
            }
        }
        phx_os_mutex_unlock(lock_);
        return fail(Status::NotFound);
    }
    if (in.op == PHXN_VCN_BO_OP_QUERY) {
        const uint64_t va = b->va, bytes = b->bytes;
        phx_os_mutex_unlock(lock_);
        if (out) {
            out->size = bytes;
            out->va = va;
            out->bo_handle = handle;
            out->status = static_cast<uint32_t>(Status::Ok);
        }
        return Status::Ok;
    }
    // FREE: a copy-pinned context might be reading the BO; refuse as retryable Busy.
    if (c->copyPins > 0) {
        phx_os_mutex_unlock(lock_);
        return fail(Status::Busy);
    }
    const uint32_t fence = backend_->fenceValue();
    refreshRetired(*c, fence);
    quarantine = c->faulted || c->inflightCount > 0;
    id = b->id;
    vmid = b->vmid;
    if (quarantine) {
        // DMA-live: detach the user handle, keep the entry for quota/accounting, never unmap or free.
        b->quarantined = true;
        b->handle = 0;
        if (__atomic_load_n(&boActive_, __ATOMIC_RELAXED)) __atomic_sub_fetch(&boActive_, 1, __ATOMIC_RELAXED);
        if (boBytes_ >= b->bytes) __atomic_sub_fetch(&boBytes_, b->bytes, __ATOMIC_RELAXED);
        else __atomic_store_n(&boBytes_, 0, __ATOMIC_RELEASE);
        __atomic_add_fetch(&boQuarantine_, 1, __ATOMIC_RELAXED);
    } else {
        if (__atomic_load_n(&boActive_, __ATOMIC_RELAXED)) __atomic_sub_fetch(&boActive_, 1, __ATOMIC_RELAXED);
        if (boBytes_ >= b->bytes) __atomic_sub_fetch(&boBytes_, b->bytes, __ATOMIC_RELAXED);
        else __atomic_store_n(&boBytes_, 0, __ATOMIC_RELEASE);
        *b = Bo{};
    }
    phx_os_mutex_unlock(lock_);

    if (quarantine) {
        (void)backend_->gpuVmFreeBacking(id, true);
        return Status::Ok;
    }
    const Status u = backend_->gpuVmUnmapPt(id);
    if (u != Status::Ok) {
        (void)backend_->gpuVmFreeBacking(id, true);
        __atomic_add_fetch(&boQuarantine_, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
        return fail(u);
    }
    uint32_t mask = 0;
    phx_os_mutex_lock(lock_);
    mask = activeVmidMaskLocked();
    if (vmid >= kClientVmidFirst && vmid <= kClientVmidLast) mask |= 1u << (vmid - kClientVmidFirst);
    const Status inv = backend_->gpuVmInvalidate(mask);
    phx_os_mutex_unlock(lock_);
    if (inv != Status::Ok) {
        (void)backend_->gpuVmFreeBacking(id, true);
        __atomic_add_fetch(&boQuarantine_, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
        return fail(inv);
    }
    const Status fr = backend_->gpuVmFreeBacking(id, false);
    if (fr != Status::Ok) {
        __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
        return fail(fr);
    }
    return Status::Ok;
}

Status Device::boCopy(uint32_t connId, uint32_t handle, uint32_t boHandle, uint64_t offset, void *buf,
                      uint32_t bytes, bool toVm, uint32_t *copiedOut) {
    if (copiedOut) *copiedOut = 0;
    if (!buf || bytes == 0 || bytes > PHXN_VCN_BO_IO_MAX || (offset & 3ull)) return Status::BadArgument;
    if (!gateOn() || !gpuVmGateOn()) return Status::Unsupported;
    if (!lock_ || !backend_) return Status::NotReady;
    if (faulted() || __atomic_load_n(&suspended_, __ATOMIC_ACQUIRE)) return Status::NotReady;
    uint32_t id = 0;
    phx_os_mutex_lock(lock_);
    Ctx *c = find(connId, handle);
    if (!c) {
        phx_os_mutex_unlock(lock_);
        return Status::NotFound;
    }
    if (!c->gpuVmBo) {
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    if (c->closing) {
        phx_os_mutex_unlock(lock_);
        return Status::NotReady;
    }
    Bo *b = findBoLocked(connId, handle, boHandle);
    if (!b) {
        phx_os_mutex_unlock(lock_);
        return Status::NotFound;
    }
    if (offset > b->bytes || bytes > b->bytes - offset) {
        __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
        phx_os_mutex_unlock(lock_);
        return Status::BadArgument;
    }
    id = b->id;
    c->copyPins++;
    phx_os_mutex_unlock(lock_);

    const Status r = backend_->gpuVmCopy(id, offset, buf, bytes, toVm);

    phx_os_mutex_lock(lock_);
    Ctx *after = find(connId, handle);
    if (after && after->copyPins) {
        after->copyPins--;
        if (after->copyPins == 0) (void)phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kEvent));
    }
    if (r == Status::Ok) {
        __atomic_add_fetch(&boCopyOps_, 1, __ATOMIC_RELAXED);
        if (copiedOut) *copiedOut = bytes;
    } else {
        __atomic_add_fetch(&boFaults_, 1, __ATOMIC_RELAXED);
    }
    phx_os_mutex_unlock(lock_);
    return r;
}

Status Device::release(uint32_t connId, uint32_t handle) {
    if (!gateOn()) return Status::Unsupported;
    if (!lock_) return Status::NotReady;
    bool found = false;
    bool quarantine = false;
    uint32_t ctxHandle = 0;
    phx_os_mutex_lock(lock_);
    Ctx *c = find(connId, handle);
    if (c && c->used) {
        c->closing = true;
        for (;;) {
            c = find(connId, handle);
            if (!c || !c->used) break;
            if (c->copyPins > 0 || c->boPins > 0) {
                (void)phx_os_mutex_sleep(lock_, reinterpret_cast<void *>(kEvent), 0);
                continue;
            }
            const uint32_t fence = backend_ ? backend_->fenceValue() : 0;
            refreshRetired(*c, fence);
            quarantine = c->faulted || c->inflightCount > 0;
            ctxHandle = c->handle;
            found = true;
            c->quarantined = c->faulted;   // a faulted context's GPU state is only dropped at close
            freeArenaLocked(*c);
            c->used = false;
            c->handle = 0;
            c->closing = false;
            if (__atomic_load_n(&ctxActive_, __ATOMIC_RELAXED)) __atomic_sub_fetch(&ctxActive_, 1, __ATOMIC_RELAXED);
            break;
        }
    }
    phx_os_mutex_unlock(lock_);
    if (!found) return Status::NotFound;
    reapCtxBos(connId, ctxHandle, quarantine);
    dropPower();
    return Status::Ok;
}

Status Device::submit(uint32_t connId, const phxn_vcn_submit_in &in, bool covered, bool awake,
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
    setLastStep(20);   // submit enter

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

    // The IB address is the packet's INDIRECT_BUFFER operand in both modes, so it is validated here, under the lock
    // that also protects the context it belongs to.
    //   * GPUVM mode: `covered` is the shell's EXEC-map check on the client VA. Without it the VCPU would fetch an
    //     untranslated range; refuse before a packet byte is written.
    //   * Coherent-MC mode: the VA is an MC address inside this context's arena. There is no GPUVM to consult; the
    //     range is bounds-checked against [arenaMcBase, arenaMcBase + arenaMcBytes) and fails closed.
    if (c->coherentMc) {
        const uint64_t ibBytes = static_cast<uint64_t>(in.ib_dwords) * 4u;
        const uint64_t rel = in.ib_va - c->arenaMcBase;   // in.ib_va >= base is checked first
        if (!c->arenaMcBase || !c->arenaMcBytes || in.ib_va < c->arenaMcBase || rel > c->arenaMcBytes ||
            ibBytes > c->arenaMcBytes - rel) {
            __atomic_add_fetch(&errors_, 1, __ATOMIC_RELAXED);
            phx_os_mutex_unlock(lock_);
            if (out) out->status = static_cast<uint32_t>(Status::BadArgument);
            return Status::BadArgument;
        }
    } else if (c->gpuVmBo) {
        const uint64_t ibBytes = static_cast<uint64_t>(in.ib_dwords) * 4u;
        if (!ibCoveredByBoLocked(*c, in.ib_va, ibBytes)) {
            __atomic_add_fetch(&errors_, 1, __ATOMIC_RELAXED);
            phx_os_mutex_unlock(lock_);
            if (out) out->status = static_cast<uint32_t>(Status::BadArgument);
            return Status::BadArgument;
        }
    } else if (!covered) {
        __atomic_add_fetch(&errors_, 1, __ATOMIC_RELAXED);
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::BadArgument);
        return Status::BadArgument;
    }

    // MMHUB VM_CONTEXT<vmid> must hold THIS context's page table before the packet that names it is placed. The
    // check and program run under lock_ (the ACK poll's 100 us delay is under the OS under-lock cap), so two
    // contexts that share a VMID (slot & 7) can never program it concurrently. A GPUVM submission then emits the
    // same base |3 and ENG0 invalidation in the ring prefix immediately before the IB; a coherent-MC submission
    // relies on this in-lock program only, because its coherent table is device-global and never changes.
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
    const uint32_t maxPacket = (c->coherentMc || c->gpuVmBo) ? kMaxSubmissionDwordsMc : kMaxSubmissionDwords;
    if (used + maxPacket > ringDwords_ - 128u) {
        phx_os_mutex_unlock(lock_);
        if (out) out->status = static_cast<uint32_t>(Status::Busy);
        return Status::Busy;
    }

    const uint32_t seq = nextSeq_;
    RingPlacement p{};
    bool placed;
    if (c->coherentMc || c->gpuVmBo) {
        // Coherent all-MC / dynamic VCN GPUVM: INDIRECT_BUFFER(vmid 8..15, VA) + FENCE(fence VA) + TRAP + END with
        // NO VM-flush prefix. The shared kernel table maps either the arena MC VA or the BO GPU VA and the fence;
        // submit() has just ensured the VMID points at that root.
        placed = placeDecodeSubmissionMc(ringKva_, ringDwords_, ringWptr_, rptr, c->vmid, in.ib_va, in.ib_dwords,
                                         fenceGpuVa_, seq, &p);
    } else {
        // Default GPUVM mode: the client VA, the client's vmid, and the VM-flush prefix that points that vmid at
        // the Space the shell prepared. This is the non-resetting Stage 5M control shape.
        placed = placeDecodeSubmission(ringKva_, ringDwords_, ringWptr_, c->vmid, c->pageTableBase, in.ib_va,
                                       in.ib_dwords, fenceGpuVa_, seq, &p);
    }
    if (!placed) {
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
        // The packet is in the ring; the engine may or may not consume it. Fail closed: fault the context. The
        // recovery below is OPT-IN (debug.phx_vcn_auto_recover): the default is to leave the block alone and let
        // the caller see the failure, instead of power-cycling DPG/SMU on every wedge.
        c->errors++;
        __atomic_add_fetch(&errors_, 1, __ATOMIC_RELAXED);
        c->faulted = true;
        setLastStep(31);   // kick failed
        phx_os_mutex_unlock(lock_);
        backend_->logTimeoutDiag(seq);
        if (autoRecover()) recover();
        if (out) out->status = static_cast<uint32_t>(k);
        return k;
    }
    ringWptr_ = p.nextWptrDw;
    setLastStep(21);   // kick done
    nextSeq_++;
    c->inflightSeqs[c->inflightCount++] = seq;
    c->recent[c->recentPos % kRecentSeqs] = seq;
    c->recentPos++;
    c->decodes++;
    if (c->isEncode) __atomic_add_fetch(&encodes_, 1, __ATOMIC_RELAXED);
    else             __atomic_add_fetch(&decodes_, 1, __ATOMIC_RELAXED);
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

    // Deadline reached: count it and fault the context stickily. Capture the wedged engine state BEFORE any
    // recovery power-cycles the block and destroys the evidence. The power cycle itself is OPT-IN
    // (debug.phx_vcn_auto_recover, default 0): without it this returns Timeout and leaves the block powered.
    phx_os_mutex_lock(lock_);
    Ctx *cur = find(connId, in.handle);
    if (cur) {
        cur->errors++;
        cur->faulted = true;
        retired = cur->retiredSeq;
    }
    __atomic_add_fetch(&errors_, 1, __ATOMIC_RELAXED);
    phx_os_mutex_unlock(lock_);
    setLastStep(30);   // wait timeout
    backend_->logTimeoutDiag(static_cast<uint32_t>(in.fence_seq));
    if (autoRecover()) recover();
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
    for (uint32_t i = 0; i < kMaxCtx; i++) {
        bool found = false;
        bool quarantine = false;
        uint32_t ctxHandle = 0;
        phx_os_mutex_lock(lock_);
        Ctx &c = ctx_[i];
        if (c.used && c.connId == connId) {
            c.closing = true;
            for (;;) {
                if (!c.used) break;
                if (c.copyPins > 0 || c.boPins > 0) {
                    (void)phx_os_mutex_sleep(lock_, reinterpret_cast<void *>(kEvent), 0);
                    continue;
                }
                const uint32_t fence = backend_ ? backend_->fenceValue() : 0;
                refreshRetired(c, fence);
                quarantine = c.faulted || c.inflightCount > 0;
                ctxHandle = c.handle;
                found = true;
                c.quarantined = c.faulted;
                freeArenaLocked(c);
                c.used = false;
                c.handle = 0;
                c.closing = false;
                if (__atomic_load_n(&ctxActive_, __ATOMIC_RELAXED)) __atomic_sub_fetch(&ctxActive_, 1, __ATOMIC_RELAXED);
                released++;
                break;
            }
        }
        phx_os_mutex_unlock(lock_);
        if (found) reapCtxBos(connId, ctxHandle, quarantine);
    }
    if (released) dropPowerBy(released);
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
