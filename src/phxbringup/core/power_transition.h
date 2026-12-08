// SPDX-License-Identifier: MIT
// power_transition.h — the shell's setPowerState decisions, extracted so they can be reproduced offline.
//
// What this is for. A system power request is not "a reset": the branches below have different meanings, and
// folding them together is exactly the P0 defect this header closes:
//
//   * AcceptSleep   — the PM gate drained every in-flight API caller. The device is about to be suspended, so
//                     the async version fence fails Producing/Ready/Composited (deviceSlept) and keeps the last
//                     Presented frame. The scheduler generation is NOT moved: this is a sleep, not a soft reset.
//   * DrainTimeout  — suspend_begin() timed out with a caller still inside. This is a LOCAL decision: nothing is
//                     saved, failed or invalidated and the gate reopens. It is NOT a veto of the OS sleep —
//                     setPowerState returning IOPMAckImplied cannot cancel it. If the platform nevertheless
//                     removes power, the following DidWake is indistinguishable from a duplicate at this layer;
//                     the per-version fence timeout fails the stale non-Presented records and the recovery path
//                     is a re-init (see docs). Do not read a passing classifier as "the system sleep was
//                     cancelled": only pmset -g log on the live machine can say what the platform did.
//   * ResumeDevice  — the wake that matches an accepted sleep. It completes ONLY when the sleep quiesced
//                     (suspendAll AND save Ok) and this wake restored (restore AND resumeAll Ok). Anything less
//                     is ResumeFailed: the fence stays asleep, the gate stays closed and the last Presented
//                     frame is kept, so no first frame can be admitted against a GPU whose mappings were not
//                     proven back. A later DidWake retries; a restore that already failed closed is latched,
//                     because the pool is tripped and a second restore() would return Ok without healing it.
//   * DuplicateSleep/— a repeated will-sleep while already asleep, or a wake with no accepted sleep. Both are
//   * DuplicateWake    no-ops: no second save, no second invalidation, no restore of what was never saved.
//
// Both the classifier and the stage machine are pure functions, so tests/core drives the REAL production
// branch selection (PhxBringupService::setPowerState calls them) without IOKit.
#pragma once

#include <stdint.h>

namespace phx {
namespace mm {

enum class PowerRequest : uint8_t {
    WillSleep = 0,   // setPowerState(0)
    DidWake   = 1,   // setPowerState(1)
};

enum class PowerDisposition : uint8_t {
    AcceptSleep = 0,
    DrainTimeout = 1,   // local gate decision only; see the header comment — NOT an OS sleep veto
    ResumeDevice = 2,
    DuplicateSleep = 3,
    DuplicateWake = 4,
};

// The device stage the shell publishes. Awake is the only stage that may admit GPU work or ARM a version.
enum class PowerStage : uint8_t {
    Awake = 0,
    Asleep = 1,        // an accepted sleep: fence failed short of Presented, gate closed, mirror held
    ResumeFailed = 2,  // a wake did not prove the device back: fence still asleep, gate still closed, retryable
};

// What the accepted-sleep path actually managed to do. The sleep is still ACCEPTED when either is false (the
// platform is going to remove power regardless); the flags only decide whether a later wake may declare Awake.
struct SleepOutcome {
    bool suspendOk = false;   // ip::Device::suspendAll() returned Ok
    bool saveOk = false;      // S4SaveRestore::save() returned Ok (a failed save already failed closed)
};

struct WakeOutcome {
    bool restoreOk = false;   // S4SaveRestore::restore() returned Ok (and had not already failed closed)
    bool resumeOk = false;    // ip::Device::resumeAll() returned Ok
};

// `sleeping` is the shell's accepted-sleep latch (true between an accepted sleep and a wake that completed).
// `drained` is what the PM gate answered for THIS will-sleep; it is irrelevant to a wake (ignored).
inline PowerDisposition classifyPowerRequest(PowerRequest req, bool sleeping, bool drained) {
    if (req == PowerRequest::WillSleep) {
        if (sleeping) return PowerDisposition::DuplicateSleep;
        if (!drained) return PowerDisposition::DrainTimeout;
        return PowerDisposition::AcceptSleep;
    }
    return sleeping ? PowerDisposition::ResumeDevice : PowerDisposition::DuplicateWake;
}

inline const char *powerDispositionName(PowerDisposition d) {
    switch (d) {
    case PowerDisposition::AcceptSleep:    return "accept-sleep";
    case PowerDisposition::DrainTimeout:   return "drain-timeout";
    case PowerDisposition::ResumeDevice:   return "resume";
    case PowerDisposition::DuplicateSleep: return "duplicate-sleep";
    case PowerDisposition::DuplicateWake:  return "duplicate-wake";
    }
    return "?";
}

// The sleep is accepted no matter what suspendAll/save did: the platform is not waiting for our permission.
inline PowerStage afterAcceptedSleep(SleepOutcome o) {
    (void)o;
    return PowerStage::Asleep;
}

// A wake may declare Awake ONLY on a fully clean round trip. `prev == Awake` is a duplicate wake: it must not
// restore anything and must not move the stage.
inline PowerStage afterWake(PowerStage prev, SleepOutcome sleep, WakeOutcome wake) {
    if (prev == PowerStage::Awake) return PowerStage::Awake;
    const bool clean = sleep.suspendOk && sleep.saveOk && wake.restoreOk && wake.resumeOk;
    return clean ? PowerStage::Awake : PowerStage::ResumeFailed;
}

// Admission predicates the shell and its user client share. The fence may admit an ARM only when the device is
// Awake; Asleep and ResumeFailed both keep the fence asleep and the last Presented frame intact.
inline bool admitsFrames(PowerStage s) { return s == PowerStage::Awake; }
inline bool holdsFenceAsleep(PowerStage s) { return s != PowerStage::Awake; }
// Only a ResumeFailed stage is worth retrying restore/resumeAll from a later DidWake. An Asleep stage is waiting
// for its own wake; an Awake one has nothing to do.
inline bool retriesOnWake(PowerStage s) { return s == PowerStage::ResumeFailed; }

inline const char *powerStageName(PowerStage s) {
    switch (s) {
    case PowerStage::Awake:        return "awake";
    case PowerStage::Asleep:       return "sleep";
    case PowerStage::ResumeFailed: return "resume-failed";
    }
    return "?";
}

} // namespace mm
} // namespace phx
