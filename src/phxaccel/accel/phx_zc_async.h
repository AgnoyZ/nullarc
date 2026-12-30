/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Layer 3: the PhxAMDFB asynchronous zero-copy flip state machine.
 *
 * The display pipe's performTransaction runs on WindowServer's thread. A PhxAMDFB zero-copy flip
 * must not make that thread wait for the compositor's GPU work (nvSurfWaitReady), resolve the
 * transaction's present version, or wait for the previous HUBP latch inside zcFlip. This engine
 * moves those three steps to a thread_call, exactly as the NVIDIA path already does, and reports
 * completion through IOAccelDisplayPipe::signalTransactionInterrupt + isTransactionComplete.
 *
 * This header is deliberately free of IOKit, libc and libkern so the SAME state machine is
 * compiled into the kext and into the host ASan/UBSan/TSan tests. All kernel mechanism (locks,
 * thread_call, IOSurface retain/release, the zcFlip call, HOME, VBL clock) is supplied through
 * the Host callback table. There is no allocation, no recursion and no unbounded wait.
 *
 * Invariants the engine enforces (see OFFLINE-DELIVERY.md):
 *  - The four-gate AND (phxfb_zc_async && nvaccel_iop_async && nvaccel_iop_flip &&
 *    phxfb_zerocopy) is evaluated before every submit and again inside the worker before the
 *    flip is programmed. Any gate off => the proven synchronous path, unchanged.
 *  - A surface is retained before it is handed to the worker and released on every exit path;
 *    a queued "next" surface is retained and the overwritten one released.
 *  - The worker never holds the queue lock across nvSurfWaitReady, the present resolve, the
 *    zcFlip call or signalTransactionInterrupt.
 *  - Quiesce state is refcounted: hold_all()/resume_all() pair a hold_depth, drain() owns a
 *    drain_depth that only a clean idle exit decrements, and a drain timeout raises
 *    fault_latched. A worker that has not programmed yet aborts while any of them is set; a
 *    nested or duplicate resume can never release another caller's hold or a fail-closed latch.
 *    Only clear_fault_latch() (the explicit debug.phxfb_zc_async=1 path) clears the latch.
 *  - Completion keys on the VBL sequence captured AFTER the flip was programmed, never on the
 *    submit-time sequence, so a late worker cannot complete a frame before its DCN latch and
 *    a normal frame is not forced to wait an extra refresh.
 */
#pragma once

#include "../nvrm_vram_abi.h"   // PhxZeroCopyFlipRequest, PHX_FB_ABI_ZEROCOPY_VERSION

namespace phx {
namespace zcasync {

typedef unsigned int       u32;
typedef int                s32;
typedef unsigned long long u64;
typedef long long          s64;

// IOReturn values used by the flip ABI. The kernel adapter static_asserts these against IOReturn.
enum : s32 {
    kRCSuccess      = 0,
    kRCError        = (s32)0xe00002bc,
    kRCBadArgument  = (s32)0xe00002c2,
    kRCUnsupported  = (s32)0xe00002c7,
    kRCBusy         = (s32)0xe00002d5,
    kRCNotReady     = (s32)0xe00002d7,
    kRCNotOpen      = (s32)0xe00002d8,
};

// phx::dcnzc::Status values that change the outcome classification (phx_dcn_zerocopy.h).
enum : s32 {
    kStatusOk                = 0,
    kStatusDisabled          = 1,
    kStatusScaledWakeDeferred = 15,
};

// The only scaled backing the DCN transaction has a generated plan for (phx_dcn_handoff.h).
enum : u32 {
    kHidpiBackingW = 2880u,
    kHidpiBackingH = 1800u,
    kHidpiPitchBytes = 2880u * 4u,
    kPixelFormatBgra = 0x42475241u,
    kPixelFormatL10r = 0x6c313072u,
};

inline bool isScaledHidpiBacking(u32 width, u32 height, u32 pitch, u32 format) {
    return (format == kPixelFormatBgra || format == kPixelFormatL10r) && width == kHidpiBackingW &&
           height == kHidpiBackingH && pitch == kHidpiPitchBytes;
}

// A scaled frame declined because the panel is asleep is a deliberate no-op, never a copy fallback.
inline bool scaledAsleepNoOp(s32 status, u32 width, u32 height, u32 pitch, u32 format) {
    return status == kStatusDisabled && isScaledHidpiBacking(width, height, pitch, format);
}

// The four independent, default-OFF gates. ALL must be 1 for the asynchronous path.
struct Gates {
    int phxfb_zc_async;
    int nvaccel_iop_async;
    int nvaccel_iop_flip;
    int phxfb_zerocopy;
};

inline bool enabled(const Gates &g) {
    return g.phxfb_zc_async == 1 && g.nvaccel_iop_async == 1 && g.nvaccel_iop_flip == 1 &&
           g.phxfb_zerocopy == 1;
}

enum Outcome {
    kShown = 0,     // the flip was programmed; it latches at the next VBL
    kKept = 1,      // the framebuffer answered busy; the previous frame stays on the panel
    kRefused = 2,   // a hard refusal; the frame is not on the panel
    kDeferred = 3,  // a scaled wake frame intentionally deferred (not a refusal)
    kDropped = 4,   // a deliberate no-op (e.g. a scaled backing with the panel asleep)
};

inline Outcome classify(s32 rc, s32 status, const PhxZeroCopyFlipRequest &r) {
    if (rc == kRCSuccess) return kShown;
    if (rc == kRCBusy) return kKept;
    if (rc == kRCNotReady && status == kStatusScaledWakeDeferred) return kDeferred;
    if (scaledAsleepNoOp(status, r.width, r.height, r.pitch, r.pixelFormat)) return kDropped;
    return kRefused;
}

// Counter identities; the adapter maps each to a sysctl-backed SInt64.
enum Counter {
    kCntFlip = 0,      // debug.nvaccel_iop_flips
    kCntAsyncFlip,     // debug.nvaccel_iop_async_flips
    kCntRefused,       // debug.nvaccel_iop_async_refused
    kCntDrop,          // debug.nvaccel_iop_async_drop
    kCntLate,          // debug.nvaccel_iop_late
    kCntDrain,         // debug.phxfb_zc_async_drains
    kCntDemote,        // debug.phxfb_zc_async_demotes
    kCntDeferred,      // debug.phxfb_zc_async_deferred
    kCntWait,          // swaps that waited on the previous flip
    kCntWaitUsMax,     // longest such wait, microseconds
    kCntVsyncWait,     // debug.nvaccel_iop_vsync_waits
    kCntVsyncLate,     // debug.nvaccel_iop_vsync_late
    kCounterCount
};

// Kernel mechanism, supplied by the adapter (kext) or the mocks (host tests).
struct Host {
    void *ctx;

    bool     (*enabled)(void *ctx);                     // the four-gate AND, read atomically
    bool     (*zero_copy_on)(void *ctx);                // gPhxZeroCopy, for fault-triggered demote
    void     (*lock)(void *ctx);                        // the queue lock (gIopAsLock)
    void     (*unlock)(void *ctx);
    void     (*wake)(void *ctx, const void *event);     // wake sleepers on an event
    u64      (*now_us)(void *ctx);
    void     (*sleep_us)(void *ctx, const void *event, u64 us);   // sleep under lock, may wake early
    void    *(*alloc_call)(void *ctx, void (*fn)(void *, void *), void *arg);
    void     (*enter_call)(void *ctx, void *call);
    void     (*retain_surface)(void *ctx, void *surface);
    void     (*release_surface)(void *ctx, void *surface);
    u32      (*surface_id)(void *ctx, void *surface);
    bool     (*wait_ready)(void *ctx, u32 surface_id);  // nvSurfWaitReady
    void     (*resolve_present)(void *ctx, void *surface, PhxZeroCopyFlipRequest *req);
    s32      (*flip)(void *ctx, void *fb, PhxZeroCopyFlipRequest *req);
    s32      (*home)(void *ctx, void *fb, u32 head);
    bool     (*front)(void *ctx, u32 head);             // hadZeroCopyFront (gIopFlipped[head])
    void     (*programmed)(void *ctx, u32 head, u64 vbl_seq, u64 now_us);
    void     (*signal)(void *ctx, void *pipe);          // signalTransactionInterrupt
    void     (*demote)(void *ctx);                      // debug.phxfb_zc_async = 0
    void     (*count)(void *ctx, s32 counter, s64 delta);
    u64      (*vbl_seq)(void *ctx);
};

class Engine;

struct Entry {
    void *volatile pipe;
    void *volatile fb;
    void *surface;
    PhxZeroCopyFlipRequest req;
    void *next_surface;
    PhxZeroCopyFlipRequest next_req;
    volatile s32 busy;
    // Quiesce state, refcounted so nested callers cannot release each other's hold:
    //   hold_depth   - hold_all()/resume_all() pairs (display power, mode switch, teardown)
    //   drain_depth  - drain() on entry, decremented only on a clean idle exit
    //   fault_latched- set by a fail-closed drain timeout; cleared only by the explicit
    //                  debug.phxfb_zc_async=1 path (clear_fault_latch)
    volatile s32 hold_depth;
    volatile s32 drain_depth;
    volatile s32 fault_latched;
    void *call;   // allocated once in init(), outside every lock; never on the hot path
    volatile u64 program_vbl_seq;
    volatile u64 program_abs_us;
    s32 refuse_run;
    Engine *owner;
    u32 head;
};

// One frame's worth of bounded waiting for the previous flip.
static const u64 kPollSliceUs = 250;
// A drain may not return while a worker is still able to program a flip. 250 ms covers the
// 100 ms composite wait plus a 50 ms HUBP latch wait with a wide margin; past it the drain
// leaves the entry draining (fail-closed) and demotes the asynchronous path.
static const u64 kDrainMaxUs = 250000;
// Three hard refusals in a row turn the asynchronous path off.
static const s32 kRefuseLimit = 3;

class Engine {
public:
    enum SubmitResult {
        kSync = 0,      // the caller must use the proven synchronous path
        kStarted,       // the worker owns the frame
        kQueued,        // the worker was busy; the frame replaced the one-slot next
        kDroppedBusy,   // the worker was busy and the frame could not be queued
    };

    enum Completion { kComplete = 0, kWaitTick };

    void init(const Host &host, u32 heads) {
        fHost = host;
        fN = heads > kMaxHeads ? kMaxHeads : heads;
        for (u32 i = 0; i < kMaxHeads; i++) {
            Entry &e = fE[i];
            e.pipe = nullptr; e.fb = nullptr; e.surface = nullptr;
            e.next_surface = nullptr;
            e.busy = 0; e.hold_depth = 0; e.drain_depth = 0; e.fault_latched = 0;
            e.call = nullptr;
            e.program_vbl_seq = 0; e.program_abs_us = 0; e.refuse_run = 0;
            e.owner = this; e.head = i;
            zero(e.req); zero(e.next_req);
        }
        // thread_call_allocate() allocates kernel memory and may sleep, so it must never run
        // under the queue lock. Allocate every head's call here, before the engine is published:
        // the hot path performs no allocation at all. A failed allocation leaves that head on
        // the proven synchronous path.
        for (u32 i = 0; i < fN; i++) fE[i].call = fHost.alloc_call(fHost.ctx, &Engine::trampoline, &fE[i]);
        fReady = true;
    }

    bool ready() const { return fReady; }
    u32 heads() const { return fN; }

    // WindowServer's thread. Never waits for the GPU, the resolve or the latch; it may wait up
    // to wait_us for the PREVIOUS flip to leave the queue, exactly like the NVIDIA path.
    SubmitResult submit(u32 head, void *pipe, void *fb, void *surface,
                        const PhxZeroCopyFlipRequest &req, u64 wait_us) {
        if (!fReady || head >= fN || !pipe) return kSync;
        Entry &e = fE[head];
        if (!fHost.enabled(fHost.ctx)) return kSync;
        if (quiesced(e)) return kSync;   // a quiesce is in progress: use the synchronous path

        const u64 start = fHost.now_us(fHost.ctx);
        if (load32(&e.busy)) {
            const u64 deadline = start + wait_us;
            while (load32(&e.busy) && fHost.now_us(fHost.ctx) < deadline) {
                const u64 now = fHost.now_us(fHost.ctx);
                u64 slice = kPollSliceUs;
                if (now + slice > deadline) slice = deadline - now;
                if (!slice) break;
                fHost.lock(fHost.ctx);
                if (load32(&e.busy)) fHost.sleep_us(fHost.ctx, (const void *)&e.busy, slice);
                fHost.unlock(fHost.ctx);
            }
            const u64 waited = fHost.now_us(fHost.ctx) - start;
            if (waited) {
                fHost.count(fHost.ctx, kCntWait, 1);
                fHost.count(fHost.ctx, kCntWaitUsMax, (s64)waited);
            }
        }
        if (load32(&e.busy)) {
            // Still in flight past the bound: queue this frame for the worker, replacing an
            // older queued frame (that one is the dropped frame the counter names). The gate and
            // quiesce state are re-read UNDER the lock: a hold_all()/drain_all()/gate-disable
            // that landed during the wait must not be bypassed by queueing a frame after it.
            fHost.lock(fHost.ctx);
            if (!fHost.enabled(fHost.ctx) || quiesced(e)) {
                fHost.unlock(fHost.ctx);
                return kSync;
            }
            if (load32(&e.busy) && loadptr(&e.pipe) == pipe && loadptr(&e.fb) == fb) {
                void *old = e.next_surface;
                fHost.retain_surface(fHost.ctx, surface);
                e.next_surface = surface;
                e.next_req = req;
                fHost.unlock(fHost.ctx);
                if (old) { fHost.count(fHost.ctx, kCntDrop, 1); fHost.release_surface(fHost.ctx, old); }
                return kQueued;
            }
            fHost.unlock(fHost.ctx);
        }
        // Start under the lock so two producers on the same head can never both claim the worker,
        // and re-check the gate/quiesce under it for the same reason as the queue branch above.
        fHost.lock(fHost.ctx);
        if (!fHost.enabled(fHost.ctx) || quiesced(e)) {
            fHost.unlock(fHost.ctx);
            return kSync;
        }
        if (load32(&e.busy)) {
            fHost.unlock(fHost.ctx);
            fHost.count(fHost.ctx, kCntDrop, 1);
            return kDroppedBusy;
        }
        if (!e.call) { fHost.unlock(fHost.ctx); return kSync; }   // allocation failed in init()
        fHost.retain_surface(fHost.ctx, surface);
        e.owner = this; e.head = head;
        __atomic_store_n(&e.pipe, pipe, __ATOMIC_RELEASE);
        __atomic_store_n(&e.fb, fb, __ATOMIC_RELEASE);
        e.surface = surface; e.req = req;
        store32(&e.busy, 1);
        fHost.unlock(fHost.ctx);
        fHost.enter_call(fHost.ctx, e.call);
        return kStarted;
    }

    // True when the worker is done and the VBL counter has moved past program_vbl_seq.
    bool seq_advanced(u32 head, u64 vbl_seq) {
        if (!fReady || head >= fN) return false;
        Entry &e = fE[head];
        if (load32(&e.busy)) return false;
        const u64 seq = load64(&e.program_vbl_seq);
        return seq != 0 && vbl_seq != seq;
    }

    // isTransactionComplete: true only once the programmed frame has had its latch tick
    // (and, when hw_pending is supplied by DCN0 HUBP0, kFlipPending has cleared in hardware).
    Completion completion(u32 head, bool vsync_on, bool frame_known, u64 frame_us,
                          u64 now_us, u64 vbl_seq, bool hw_pending = false) {
        if (!fReady || head >= fN) return kComplete;
        Entry &e = fE[head];
        if (load32(&e.busy)) return kWaitTick;
        const u64 seq = load64(&e.program_vbl_seq);
        if (!vsync_on || !frame_known || !seq) {
            store64(&e.program_vbl_seq, 0);
            return kComplete;
        }
        const u64 programmed = load64(&e.program_abs_us);
        // now_us is read from a clock that can be sampled before the worker's own reading on a
        // coarse or wrapped source; only compare when it is strictly later, so the subtraction
        // cannot underflow into a false "late" completion.
        if (programmed && now_us > programmed && (now_us - programmed) > 2 * frame_us) {
            fHost.count(fHost.ctx, kCntVsyncLate, 1);
            store64(&e.program_vbl_seq, 0);
            return kComplete;
        }
        if (vbl_seq != seq) {
            if (hw_pending) {
                // Boundary race: flip was programmed right after hardware VUPDATE and microseconds
                // before the VBL timer fired. Keep waiting for the next VBL where HUBP0 latches it.
                store64(&e.program_vbl_seq, vbl_seq);
                fHost.count(fHost.ctx, kCntVsyncWait, 1);
                return kWaitTick;
            }
            store64(&e.program_vbl_seq, 0);
            return kComplete;
        }
        fHost.count(fHost.ctx, kCntVsyncWait, 1);
        return kWaitTick;
    }

    // True while this pipe owns outstanding asynchronous work. Used to route isTransactionComplete
    // through the engine only for frames the engine actually took; a fully idle entry leaves the
    // proven synchronous completion path untouched.
    bool owns_pipe(const void *pipe, u32 *head_out) {
        if (!fReady) return false;
        for (u32 i = 0; i < fN; i++) {
            Entry &e = fE[i];
            if (!load32(&e.busy) && !load64(&e.program_vbl_seq) && !quiesced(e)) continue;
            if (loadptr(&e.pipe) == pipe) { if (head_out) *head_out = i; return true; }
        }
        return false;
    }

    bool busy(const void *pipe) {
        if (!fReady) return false;
        for (u32 i = 0; i < fN; i++)
            if (load32(&fE[i].busy) && loadptr(&fE[i].pipe) == pipe) return true;
        return false;
    }

    // True when a worker is in flight or a quiesce/latch is in force on any head. Lock-free.
    bool active() {
        if (!fReady) return false;
        for (u32 i = 0; i < fN; i++)
            if (load32(&fE[i].busy) || quiesced(fE[i])) return true;
        return false;
    }

    // Bounded, lock-safe quiesce barrier. Drops a queued next, prevents a not-yet-programmed
    // flip, and waits for an in-flight one. Returns true only when the entry is idle. The drain's
    // own refcount is independent of any hold: a drain never releases a hold it did not take.
    bool drain(u32 head, u64 max_us) {
        if (!fReady || head >= fN) return true;
        Entry &e = fE[head];
        void *queued = nullptr;
        fHost.lock(fHost.ctx);
        store32(&e.drain_depth, load32(&e.drain_depth) + 1);
        queued = e.next_surface;
        e.next_surface = nullptr;
        fHost.unlock(fHost.ctx);
        if (queued) { fHost.count(fHost.ctx, kCntDrop, 1); fHost.release_surface(fHost.ctx, queued); }

        const u64 deadline = fHost.now_us(fHost.ctx) + max_us;
        while (load32(&e.busy) && fHost.now_us(fHost.ctx) < deadline) {
            const u64 now = fHost.now_us(fHost.ctx);
            u64 slice = kPollSliceUs;
            if (now + slice > deadline) slice = deadline - now;
            if (!slice) break;
            fHost.lock(fHost.ctx);
            if (load32(&e.busy)) fHost.sleep_us(fHost.ctx, (const void *)&e.busy, slice);
            fHost.unlock(fHost.ctx);
        }
        const bool idle = !load32(&e.busy);
        fHost.lock(fHost.ctx);
        if (idle) {
            const s32 d = load32(&e.drain_depth) - 1;
            store32(&e.drain_depth, d > 0 ? d : 0);
        } else {
            // Fail-closed: the drain refcount stays raised so no later worker can program, and
            // the latch is set. Only an explicit debug.phxfb_zc_async=1 clears it.
            store32(&e.fault_latched, 1);
        }
        fHost.unlock(fHost.ctx);
        fHost.count(fHost.ctx, kCntDrain, 1);
        if (!idle) {
            fHost.demote(fHost.ctx);
            fHost.count(fHost.ctx, kCntDemote, 1);
        }
        return idle;
    }

    bool drain_all(u64 max_us) {
        bool ok = true;
        for (u32 i = 0; i < (fReady ? fN : 0); i++) ok = drain(i, max_us) && ok;
        return ok;
    }

    // Non-blocking quiesce for callers that already hold a lock the worker needs (display power
    // under fZcLock). An in-flight zcFlip is serialised by that lock; a worker that has not
    // programmed yet aborts. Refcounted: each hold_all() needs exactly one resume_all().
    void hold_all() {
        if (!fReady) return;
        for (u32 i = 0; i < fN; i++) {
            Entry &e = fE[i];
            void *queued = nullptr;
            fHost.lock(fHost.ctx);
            store32(&e.hold_depth, load32(&e.hold_depth) + 1);
            queued = e.next_surface;
            e.next_surface = nullptr;
            fHost.unlock(fHost.ctx);
            if (queued) { fHost.count(fHost.ctx, kCntDrop, 1); fHost.release_surface(fHost.ctx, queued); }
        }
    }

    // Releases exactly one hold per call, clamped at zero. It never touches a drain's refcount or
    // the fail-closed latch: a nested or duplicate power-on cannot un-quiesce another caller.
    void resume_all() {
        if (!fReady) return;
        for (u32 i = 0; i < fN; i++) {
            fHost.lock(fHost.ctx);
            const s32 h = load32(&fE[i].hold_depth) - 1;
            store32(&fE[i].hold_depth, h > 0 ? h : 0);
            fHost.unlock(fHost.ctx);
        }
    }

    // Explicit operator override (debug.phxfb_zc_async=1). Clears a fail-closed drain latch and
    // the drain refcount it stranded; it does NOT release a live hold.
    void clear_fault_latch() {
        if (!fReady) return;
        for (u32 i = 0; i < fN; i++) {
            fHost.lock(fHost.ctx);
            if (load32(&fE[i].fault_latched)) {
                store32(&fE[i].fault_latched, 0);
                store32(&fE[i].drain_depth, 0);
            }
            fHost.unlock(fHost.ctx);
        }
    }

    // The thread_call body. Runs on a kernel thread, never on WindowServer's.
    void run(u32 head) {
        if (!fReady || head >= fN) return;
        Entry &e = fE[head];
        void *s = e.surface;
        e.surface = nullptr;
        const void *pipe = loadptr(&e.pipe);
        void *fb = loadptr(&e.fb);
        for (;;) {
            bool drop = false;
            if (!fHost.enabled(fHost.ctx) || quiesced(e)) {
                drop = true;
            } else if (!fHost.wait_ready(fHost.ctx, fHost.surface_id(fHost.ctx, s))) {
                // A composite that never became ready is a hung GPU, not a bad frame. Count it,
                // demote, and let the next frame take the proven synchronous path (which copies).
                fHost.count(fHost.ctx, kCntRefused, 1);
                fHost.demote(fHost.ctx);
                fHost.count(fHost.ctx, kCntDemote, 1);
                e.refuse_run = 0;
                drop = true;
            }
            if (!drop) {
                // Resolve THIS transaction's present version now, after the GPU wait, exactly in
                // the order the synchronous path used (wait, then resolve, then program).
                fHost.resolve_present(fHost.ctx, s, &e.req);
                if (!fHost.enabled(fHost.ctx) || quiesced(e)) drop = true;
            }
            if (!drop) {
                const bool had_front = fHost.front(fHost.ctx, head);
                const s32 rc = fHost.flip(fHost.ctx, fb, &e.req);
                switch (classify(rc, e.req.status, e.req)) {
                case kShown: {
                    e.refuse_run = 0;
                    // Capture the VBL sequence AFTER programming: the latch is the next tick
                    // after this one, never the tick that may have passed during the submit.
                    const u64 seq = fHost.vbl_seq(fHost.ctx);
                    const u64 now = fHost.now_us(fHost.ctx);
                    store64(&e.program_vbl_seq, seq);
                    store64(&e.program_abs_us, now);
                    fHost.programmed(fHost.ctx, head, seq, now);
                    fHost.count(fHost.ctx, kCntFlip, 1);
                    fHost.count(fHost.ctx, kCntAsyncFlip, 1);
                    break;
                }
                case kKept:
                    fHost.count(fHost.ctx, kCntLate, 1);
                    break;
                case kDeferred:
                    fHost.count(fHost.ctx, kCntDeferred, 1);
                    store64(&e.program_vbl_seq, 0);
                    break;
                case kDropped:
                    break;
                case kRefused:
                default:
                    fHost.count(fHost.ctx, kCntRefused, 1);
                    // nvAccelIopHome() owns the debug.nvaccel_iop_flip_home counter.
                    if (had_front) fHost.home(fHost.ctx, fb, head);
                    // A VM fault clears the zero-copy gate inside zcFlip; that demotes at once.
                    // Otherwise three hard refusals in a row demote.
                    if (!fHost.zero_copy_on(fHost.ctx) || rc == kRCError) {
                        fHost.demote(fHost.ctx);
                        fHost.count(fHost.ctx, kCntDemote, 1);
                        e.refuse_run = 0;
                    } else if (++e.refuse_run >= kRefuseLimit) {
                        fHost.demote(fHost.ctx);
                        fHost.count(fHost.ctx, kCntDemote, 1);
                        e.refuse_run = 0;
                    }
                    break;
                }
            }
            fHost.release_surface(fHost.ctx, s);

            // A frame queued behind this one follows it at once; otherwise the worker is free.
            void *queued = nullptr;
            fHost.lock(fHost.ctx);
            queued = e.next_surface;
            e.next_surface = nullptr;
            if (queued) {
                e.req = e.next_req;
            } else {
                store32(&e.busy, 0);
                fHost.wake(fHost.ctx, (const void *)&e.busy);
            }
            fHost.unlock(fHost.ctx);
            fHost.signal(fHost.ctx, (void *)pipe);
            if (!queued) return;
            s = queued;
        }
    }

    static void trampoline(void *p0, void *) {
        Entry *e = (Entry *)p0;
        if (e && e->owner) e->owner->run(e->head);
    }

    Entry *entry(u32 head) { return head < kMaxHeads ? &fE[head] : nullptr; }

private:
    static const u32 kMaxHeads = 5;
    Host fHost{};
    Entry fE[kMaxHeads]{};
    u32 fN = 0;
    bool fReady = false;

    static void zero(PhxZeroCopyFlipRequest &r) {
        unsigned char *p = (unsigned char *)&r;
        for (unsigned long i = 0; i < sizeof r; i++) p[i] = 0;
    }
    static s32 load32(volatile s32 *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
    static void store32(volatile s32 *p, s32 v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
    static u64 load64(volatile u64 *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
    static void store64(volatile u64 *p, u64 v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
    static void *loadptr(void *volatile *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
    // A hold, a drain in progress or a fail-closed latch all forbid a new worker from starting
    // and a not-yet-programmed worker from programming.
    static bool quiesced(Entry &e) {
        return load32(&e.hold_depth) > 0 || load32(&e.drain_depth) > 0 || load32(&e.fault_latched) != 0;
    }
};

}   // namespace zcasync
}   // namespace phx
