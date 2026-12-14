// SPDX-License-Identifier: MIT
// power_notify.h — a small, always-on record of the platform power notifications the driver actually received.
//
// Why this exists. The P0 power branch (core/power_transition.h) classifies a repeated notification as a no-op:
// a duplicate DidWake does not save, restore or move the stage a second time. That is the EFFECT. Whether the
// platform actually delivered the duplicate to THIS driver is a different question, and before this record the
// only evidence was `phx-surf-wakes` moving +1 — which proves the effect, not the delivery.
//
// The platform layer can be observed independently with IORegisterForSystemPower (a userspace client receives
// kIOMessageCanSystemSleep / kIOMessageSystemWillSleep / kIOMessageSystemWillPowerOn / kIOMessageSystemHasPoweredOn
// / kIOMessageSystemWillNotSleep). The observer proves the PLATFORM sent a sequence. This record proves what the
// DRIVER received: setPowerState is called once per notification delivered to the driver, and every call is counted
// here with its kind and the pure classifier's disposition.
//
// Deliberately narrow:
//   * counters and last-tick values only: no lease, cookie, address, VMID, task or client identity;
//   * no per-event ring: a sysctl-backed uint64 per disposition is enough to prove ">=2 DidWake callbacks, one
//     transition, one duplicate" without a dump interface; the ticks order the dispositions;
//   * `total` is published LAST inside the lock, so a concurrent read that sees `total == N` cannot see a kind
//     count for N+1 (a reader can still catch the window between two fields; the classifier refuses an impossible
//     sum instead of trusting it);
//   * mach_continuous_time advances across sleep; mach_absolute_time does not. Both are recorded, and the pair is
//     what lets a userspace observer (same timebase) bind its notifications to the driver's callbacks.
//
// The layout is shared with build/e873-p0-drill/tools/p0_snapshot.py (sysctl names) and p0_verdict.py (parser).
#pragma once

#include <stdint.h>

namespace phx::pmnotify {

static constexpr uint32_t kVersion = 1;

enum Kind : uint32_t {
    kWillSleep = 0,   // setPowerState(0)
    kDidWake   = 1,   // setPowerState(1)
};

// Mirrors mm::PowerDisposition (core/power_transition.h); the numeric values are the contract with the parser.
enum Disposition : uint32_t {
    kAcceptSleep    = 0,
    kDrainTimeout   = 1,   // a LOCAL gate decision, never an OS sleep veto
    kResumeDevice   = 2,
    kDuplicateSleep = 3,
    kDuplicateWake  = 4,
};

// All fields are updated under one spinlock; `total` is the commit marker.
struct Counters {
    uint64_t session;                   // per-start nonce; 0 = never started
    uint64_t total;                     // notifications recorded (commit marker, written last)
    uint64_t first_tickc;               // mach_continuous_time of the first notification in this session
    uint64_t first_ticka;               // mach_absolute_time of the same notification
    uint64_t willsleep;                 // kind=WillSleep calls
    uint64_t willsleep_accept;          //   disposition=AcceptSleep
    uint64_t willsleep_duplicate;       //   disposition=DuplicateSleep
    uint64_t willsleep_drain;           //   disposition=DrainTimeout
    uint64_t willsleep_accept_tickc;    // last AcceptSleep tick (continuous)
    uint64_t willsleep_accept_ticka;    // last AcceptSleep tick (absolute)
    uint64_t didwake;                   // kind=DidWake calls
    uint64_t didwake_resume;            //   disposition=ResumeDevice (attempts; a failed resume is retried)
    uint64_t didwake_resume_failed;     //   of those, attempts that ended ResumeFailed
    uint64_t didwake_duplicate;         //   disposition=DuplicateWake (a delivered duplicate, deduped)
    uint64_t didwake_resume_tickc;      // last ResumeDevice tick (continuous)
    uint64_t didwake_resume_ticka;      // last ResumeDevice tick (absolute)
    uint64_t didwake_duplicate_tickc;   // last DuplicateWake tick (continuous)
    uint64_t didwake_duplicate_ticka;   // last DuplicateWake tick (absolute)
};

class Log {
public:
    // A new service instance: new nonce, empty counters. Called from start() before registerPowerDriver().
    void reset(uint64_t session) {
        lock();
        c_ = Counters{};
        c_.session = session ? session : 1ull;
        unlock();
    }

    // `resume_failed` is true only for a ResumeDevice attempt that ended ResumeFailed (a retry, not a transition).
    void record(uint32_t kind, uint32_t disposition, uint64_t tickc, uint64_t ticka, bool resume_failed = false) {
        lock();
        if (c_.total == 0) {
            c_.first_tickc = tickc;
            c_.first_ticka = ticka;
        }
        if (kind == kWillSleep) {
            c_.willsleep++;
            if (disposition == kAcceptSleep) {
                c_.willsleep_accept++;
                c_.willsleep_accept_tickc = tickc;
                c_.willsleep_accept_ticka = ticka;
            } else if (disposition == kDuplicateSleep) {
                c_.willsleep_duplicate++;
            } else if (disposition == kDrainTimeout) {
                c_.willsleep_drain++;
            }
        } else if (kind == kDidWake) {
            c_.didwake++;
            if (disposition == kResumeDevice) {
                c_.didwake_resume++;
                if (resume_failed) c_.didwake_resume_failed++;
                c_.didwake_resume_tickc = tickc;
                c_.didwake_resume_ticka = ticka;
            } else if (disposition == kDuplicateWake) {
                c_.didwake_duplicate++;
                c_.didwake_duplicate_tickc = tickc;
                c_.didwake_duplicate_ticka = ticka;
            }
        }
        c_.total = c_.total + 1;   // commit marker: kind counters are already visible
        unlock();
    }

    const Counters &counters() const { return c_; }

private:
    bool tryLock() { return !__atomic_test_and_set(&lock_, __ATOMIC_ACQUIRE); }
    void lock() { while (!tryLock()) { } }
    void unlock() { __atomic_clear(&lock_, __ATOMIC_RELEASE); }

    mutable volatile uint8_t lock_ = 0;
    Counters c_ = {};
};

// Per-start nonce: the boot tick alone can repeat across boots, so the provider registry id and the instance
// address are mixed in; the userspace side additionally binds the record to kern.bootsessionuuid.
inline uint64_t sessionFrom(uint64_t bootTick, uint64_t registryId, uint64_t salt) {
    uint64_t x = bootTick ^ (registryId * 0x9e3779b97f4a7c15ull) ^ salt;
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27; x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x ? x : 1ull;
}

}  // namespace phx::pmnotify
