// SPDX-License-Identifier: MIT
// pm_gate.h — the NullMoth Pattern B counted PM admission gate.
//
// What it is for. setPowerState(Off) must not pull the ground out from under a thread that is in the middle of a
// GPU operation, and a periodic timer must never be able to delay setPowerState(). Those are two different
// requirements, and they need two different entry points:
//
//   enter()      the user-client path (SUBMIT, GEMVA's TLB flush, WAITSEQ's reap, a client close). It BLOCKS while
//                a suspend is in progress and is counted: suspend_begin() waits for it to drain. A caller that
//                cannot wait passes a timeout and gets false back instead of a wedged process.
//   try_enter()  the watchdog and the SMU PM tick. It NEVER blocks: if the gate is suspending or suspended it
//                answers false at once and the tick skips this period. This is the whole point of the gate --
//                a 500 ms watchdog that blocked on the PM lock is exactly what turns an S4 transition into a hang,
//                and the live kext's timers sleep 1 ms at a time with no gate at all.
//
// suspend_begin(timeout) publishes the suspending flag FIRST, then waits for active() to reach 0. Because enter()
// checks the flag under the same lock it increments under, a caller either got in before the flag and is counted
// (the drain waits for it), or sees the flag and waits for resume_complete() -- there is no window in which an
// operation runs uncounted.
//
// This is not the IOKit PM policy: the shell still owns setPowerState(), the power states, and the device's own
// suspend/resume traversal. The gate is the admission count in front of them.
//
// Pure C++17 over phx_os_*: no IOKit, no XNU, no STL, no allocation after init (compile-tested by gate G1's R7).
#pragma once

#include "os_iface.h"
#include "phx_err.h"
#include "phx_atomic.h"

namespace phx {
namespace mm {

class PmGate {
public:
    // Two wait events, so a wake for "resumed" cannot also be taken for "drained" (IOLockWakeup wakes every waiter
    // on its event; a shared event would wake the wrong side and lose a wakeup).
    static constexpr uintptr_t kResumeEvent = 0x50484D52u;   // 'PHMR'
    static constexpr uintptr_t kDrainEvent  = 0x50484D44u;   // 'PHMD'

    // No destructor on purpose: a destructor on a kernel object is either dead code (static storage: never run) or
    // a __cxa_atexit reference (K3). The owner calls destroy() from stop(), as it does for every other core object.
    PmGate() = default;
    PmGate(const PmGate &) = delete;
    PmGate &operator=(const PmGate &) = delete;

    // Allocates the one lock. Idempotent: a second init on a live gate returns Ok.
    Status init(phx_os_ctx *os) {
        if (lock_) return Status::Ok;
        if (!os) return Status::BadArgument;
        os_ = os;
        lock_ = phx_os_mutex_alloc(os, "pmgate", PHX_OS_RANK_NONE);
        if (!lock_) return Status::NoMemory;
        store(&active_, 0);
        store(&suspending_, 0);
        store(&suspended_, 0);
        return Status::Ok;
    }

    void destroy() {
        if (lock_) { phx_os_mutex_free(lock_); lock_ = nullptr; }
        os_ = nullptr;
    }

    bool ready() const { return lock_ != nullptr; }

    // ---- admission ---------------------------------------------------------------------------------------------
    // Blocks while suspended/suspending. timeout_ns = 0 waits until resume_complete(). Returns false when the wait
    // timed out (nothing was counted) or the gate is not initialised.
    bool enter(uint64_t timeout_ns = 0) {
        if (!lock_) return false;
        phx_os_mutex_lock(lock_);
        if (isSuspended()) {
            if (!waitForResume(timeout_ns)) { phx_os_mutex_unlock(lock_); return false; }
        }
        add(&active_, 1);
        phx_os_mutex_unlock(lock_);
        return true;
    }

    // Non-blocking. false = the gate is suspending/suspended, the caller must skip this period.
    bool try_enter() {
        if (!lock_) return false;
        phx_os_mutex_lock(lock_);
        if (isSuspended()) { phx_os_mutex_unlock(lock_); return false; }
        add(&active_, 1);
        phx_os_mutex_unlock(lock_);
        return true;
    }

    // Leaves the gate. The last exit wakes a suspend_begin() that is draining.
    void exit() {
        if (!lock_) return;
        phx_os_mutex_lock(lock_);
        int32_t a = sub(&active_, 1);
        if (a <= 0) {
            store(&active_, 0);
            if (suspending()) phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kDrainEvent));
        }
        phx_os_mutex_unlock(lock_);
    }

    // ---- the transition ----------------------------------------------------------------------------------------
    // Publishes "suspending" and waits for the in-flight callers to drain. true = drained, the device may be
    // suspended. false = `timeout_ns` ran out with callers still inside: the gate STAYS closed (new callers wait),
    // so the caller can either retry or abort the transition with resume_complete().
    bool suspend_begin(uint64_t timeout_ns = 0) {
        if (!lock_) return false;
        phx_os_mutex_lock(lock_);
        store(&suspended_, 1);
        store(&suspending_, 1);
        const uint64_t start = timeout_ns ? phx_os_time_ns(os_) : 0;
        bool drained = false;
        while (load(&active_) > 0) {
            uint64_t slice = 0;
            if (timeout_ns) {
                const uint64_t now = phx_os_time_ns(os_);
                const uint64_t spent = now > start ? now - start : 0;
                if (spent >= timeout_ns) break;
                slice = timeout_ns - spent;
            }
            if (phx_os_mutex_sleep(lock_, reinterpret_cast<void *>(kDrainEvent), slice) != 0) break;
        }
        drained = load(&active_) <= 0;
        store(&suspending_, drained ? 0 : 1);
        phx_os_mutex_unlock(lock_);
        return drained;
    }

    // Ends the hold: new callers are admitted, every blocked enter() wakes. Also the abort path of a failed
    // suspend_begin() (nothing was suspended, the gate simply reopens).
    void resume_complete() {
        if (!lock_) return;
        phx_os_mutex_lock(lock_);
        store(&suspending_, 0);
        store(&suspended_, 0);
        phx_os_mutex_wake(lock_, reinterpret_cast<void *>(kResumeEvent));
        phx_os_mutex_unlock(lock_);
    }

    // ---- state (lock-free readers: the timers and the sysctl read them without taking anything) -------------------
    int32_t active() const { return load(&active_); }
    bool suspending() const { return load(&suspending_) != 0; }
    bool suspended() const { return load(&suspended_) != 0; }

private:
    static int32_t load(const volatile int32_t *p) { return phx::atomic_load_i32(p, Order::Acquire); }
    static void store(volatile int32_t *p, int32_t v) { phx::atomic_store_i32(p, v, Order::Release); }
    static int32_t add(volatile int32_t *p, int32_t v) { return phx::atomic_fetch_add_i32(p, v) + v; }
    static int32_t sub(volatile int32_t *p, int32_t v) { return phx::atomic_fetch_add_i32(p, -v) - v; }
    bool isSuspended() const { return load(&suspended_) != 0 || load(&suspending_) != 0; }

    bool waitForResume(uint64_t timeout_ns) {
        const uint64_t start = timeout_ns ? phx_os_time_ns(os_) : 0;
        while (isSuspended()) {
            uint64_t slice = 0;
            if (timeout_ns) {
                const uint64_t now = phx_os_time_ns(os_);
                const uint64_t spent = now > start ? now - start : 0;
                if (spent >= timeout_ns) return false;
                slice = timeout_ns - spent;
            }
            if (phx_os_mutex_sleep(lock_, reinterpret_cast<void *>(kResumeEvent), slice) != 0 && timeout_ns)
                return !isSuspended();
        }
        return true;
    }

    phx_os_ctx   *os_ = nullptr;
    phx_os_mutex *lock_ = nullptr;
    volatile int32_t active_ = 0;       // in-flight admitted operations
    volatile int32_t suspending_ = 0;   // suspend_begin is waiting for the drain (or timed out waiting)
    volatile int32_t suspended_ = 0;    // the hold: nothing new is admitted until resume_complete()
};

} // namespace mm
} // namespace phx
