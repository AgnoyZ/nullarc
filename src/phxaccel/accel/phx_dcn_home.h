#pragma once

// Read-only HOME evidence for the DCN zero-copy path.
//
// zcHomeLocked() is the only place that can prove the display pipe left every
// slot frame and returned to its boot HOME address.  This header is the pure,
// host-testable classifier and the per-attempt epoch tracker.  It deliberately
// carries no physical addresses in the published snapshot: the operator sees
// the HUBP VMID and a boolean stating that the programmed address and
// EARLIEST_INUSE both equalled the expected HOME address, never the address
// itself.
//
// Terminal success is `kHomeDisableComplete`: the gate is off, HOME was read
// back as steady during THIS attempt, and context/aperture teardown completed.
// A proven latch with unfinished teardown is a distinct outcome, so an
// operator can never mistake an interrupted teardown for copy-present safety.

#include <stdint.h>

#include "phx_dcn_zerocopy.h"

namespace phx::dcnzc {

enum HomeReason : uint32_t {
    kHomeReasonDisable = 0,    // debug.phxfb_zerocopy=0 / zcDisableImmediate
    kHomeReasonSleep = 1,      // display sleep or system sleep
    kHomeReasonFault = 2,      // VM fault / tripped frame path
    kHomeReasonRefusal = 3,    // a frame was refused and the pipe returned HOME
    kHomeReasonStop = 4,       // driver stop/teardown
    kHomeReasonPlatform = 5,   // an explicit platform HOME call
};

enum HomeOutcome : uint32_t {
    kHomeNone = 0,                   // an attempt is in progress; no observation yet
    kHomeUnarmed = 1,                // zero-copy never armed: no HOME transition exists
    kHomeAlreadyHome = 2,            // armed, expected HOME read back on entry (no flip issued)
    kHomeLatched = 3,                // flip issued, HOME latch confirmed; teardown not requested
    kHomeTeardownComplete = 4,       // latch + teardown done, but the gate is still on
    kHomeTeardownIncomplete = 5,     // latch confirmed, context/aperture teardown failed
    kHomeDisableComplete = 6,        // gate off + HOME latch + teardown: terminal/copy-safe
    kHomeTimeout = 7,                // valid readback, but HOME did not become steady
    kHomeInvalid = 8,                // register readback invalid (MMIO gone/reset)
};

enum HomeFlag : uint32_t {
    kHomeFlagArmedOnEntry        = 1u << 0,
    kHomeFlagExpectedAddress     = 1u << 1,   // the attempt had a nonzero expected HOME address
    kHomeFlagAddressMatched      = 1u << 2,   // programmed == expected HOME address
    kHomeFlagEarliestMatched     = 1u << 3,   // EARLIEST_INUSE == expected HOME address
    kHomeFlagPendingClear        = 1u << 4,   // HUBP_FLIP_CONTROL.PENDING is clear
    kHomeFlagUpdateUnlocked      = 1u << 5,   // HUBP_FLIP_CONTROL.UPDATE_LOCKED is clear
    kHomeFlagVmidZero            = 1u << 6,   // HUBP_VMID0 low nibble is 0
    kHomeFlagFormatMatched       = 1u << 7,   // live surface format equals the boot HOME format
    kHomeFlagFlipIssued          = 1u << 8,   // this attempt programmed the HOME flip
    kHomeFlagTeardownRequested   = 1u << 9,
    kHomeFlagContextsCleared     = 1u << 10,
    kHomeFlagApertureRestored    = 1u << 11,
    kHomeFlagGateOff             = 1u << 12,  // debug.phxfb_zerocopy was 0 at observation
    kHomeFlagHomeObserved        = 1u << 13,  // the expected HOME state was actually read back
    kHomeFlagPinsReleased        = 1u << 14,  // zcReleasePinsAfterHomeLocked ran after the proof
    kHomeFlagNeverArmed          = 1u << 15,  // fZcArmed was false on entry
    kHomeFlagReadbackValid       = 1u << 16,  // the MMIO readback was usable
    kHomeFlagRetainedHome        = 1u << 17,  // unarmed request verified against the retained HOME address
    kHomeFlagTeardownAlready     = 1u << 18,  // teardown was completed earlier in this gate-off generation
};

struct HomeReadback {
    uint32_t flip;            // HUBP_FLIP_CONTROL
    uint32_t vmid;            // HUBP_VMID0
    uint64_t programmed;      // HUBP_PRIMARY address (internal only)
    uint64_t earliest;        // HUBP_EARLIEST_INUSE (internal only)
    uint32_t surfaceConfig;   // HUBP_SURFACE_CONFIG
    uint64_t expectedAddress; // fZcHomeAddr captured at arm time (internal only)
    uint32_t expectedFormat;  // fZcOrigSurfCfg format field
};

struct HomeInputs {
    int64_t epoch;            // the attempt this observation belongs to
    uint32_t reason;
    bool armedOnEntry;
    bool teardownRequested;
    bool flipIssued;
    bool pinsReleased;
    bool gateOff;
    HomeReadback readback;
    bool contextsCleared;
    bool apertureRestored;
    // A repeated explicit disable can verify the retained HOME address without
    // arming again: the context/aperture teardown already completed earlier in
    // this same gate-off generation and no re-enable has happened since.
    bool teardownAlreadyComplete;
};

struct HomeSnapshot {
    int64_t epoch;
    uint32_t reason;
    uint32_t outcome;
    uint32_t flags;
    uint32_t vmid;          // HUBP_VMID0 when the readback was valid; 0xffffffff otherwise
    uint32_t teardown;      // bit0 contexts cleared, bit1 aperture restored
    uint32_t homeObserved;  // 1 only when programmed+earliest+vmid+status+format all agreed
    uint32_t provenLatch;   // 1 when HOME was observed, even if teardown is unfinished
    uint32_t terminal;      // 1 only for DisableComplete, or a repeated explicit disable
                            // re-verifying the retained HOME with completed teardown
    uint32_t reserved;
};
static_assert(sizeof(HomeSnapshot) == 48, "PhxHomeSnapshot is a 48-byte read-only sysctl payload");

inline bool homeReadbackValid(const HomeReadback &r) {
    return r.flip != UINT32_MAX && r.vmid != UINT32_MAX && r.programmed != UINT64_MAX &&
           r.earliest != UINT64_MAX && r.surfaceConfig != UINT32_MAX;
}

inline bool homeReadbackSteady(const HomeReadback &r) {
    if (!homeReadbackValid(r)) return false;
    if (r.expectedAddress == 0) return false;
    if (r.programmed != r.expectedAddress || r.earliest != r.expectedAddress) return false;
    if ((r.vmid & 0xfu) != 0) return false;
    if (r.flip & (kFlipPending | kFlipUpdateLocked)) return false;
    if ((r.surfaceConfig & kFormatMask) != (r.expectedFormat & kFormatMask)) return false;
    return true;
}

inline HomeSnapshot evaluateHome(const HomeInputs &in) {
    const HomeReadback &r = in.readback;
    const bool valid = homeReadbackValid(r);
    const bool steady = homeReadbackSteady(r);

    HomeSnapshot s{};
    s.epoch = in.epoch;
    s.reason = in.reason;
    s.vmid = valid ? r.vmid : UINT32_MAX;

    uint32_t flags = 0;
    if (in.armedOnEntry) flags |= kHomeFlagArmedOnEntry;
    else flags |= kHomeFlagNeverArmed;
    if (r.expectedAddress != 0) flags |= kHomeFlagExpectedAddress;
    if (valid) flags |= kHomeFlagReadbackValid;
    if (valid) {
        if (r.expectedAddress != 0 && r.programmed == r.expectedAddress) flags |= kHomeFlagAddressMatched;
        if (r.expectedAddress != 0 && r.earliest == r.expectedAddress) flags |= kHomeFlagEarliestMatched;
        if (!(r.flip & kFlipPending)) flags |= kHomeFlagPendingClear;
        if (!(r.flip & kFlipUpdateLocked)) flags |= kHomeFlagUpdateUnlocked;
        if ((r.vmid & 0xfu) == 0) flags |= kHomeFlagVmidZero;
        if ((r.surfaceConfig & kFormatMask) == (r.expectedFormat & kFormatMask))
            flags |= kHomeFlagFormatMatched;
    }
    if (!in.armedOnEntry && r.expectedAddress != 0) flags |= kHomeFlagRetainedHome;
    if (in.flipIssued) flags |= kHomeFlagFlipIssued;
    if (in.teardownRequested) flags |= kHomeFlagTeardownRequested;
    if (in.contextsCleared) flags |= kHomeFlagContextsCleared;
    if (in.apertureRestored) flags |= kHomeFlagApertureRestored;
    if (in.teardownAlreadyComplete) flags |= kHomeFlagTeardownAlready;
    if (in.gateOff) flags |= kHomeFlagGateOff;
    if (steady) flags |= kHomeFlagHomeObserved;
    if (in.pinsReleased) flags |= kHomeFlagPinsReleased;

    s.flags = flags;
    s.teardown = (in.contextsCleared ? 1u : 0u) | (in.apertureRestored ? 2u : 0u);
    s.homeObserved = steady ? 1u : 0u;
    s.provenLatch = steady ? 1u : 0u;

    // Unarmed is not automatically a success: shared-only (never armed, no
    // retained HOME) is reported as such, a reset/unusable readback is
    // invalid, and a repeated disable may only be terminal when the retained
    // HOME address was actually read back steady and the earlier teardown in
    // this generation is credited explicitly.
    if (!in.armedOnEntry) {
        if (!valid) {
            s.outcome = kHomeInvalid;
            return s;
        }
        if (r.expectedAddress == 0) {
            s.outcome = kHomeUnarmed;
            return s;
        }
        if (!steady) {
            s.outcome = kHomeTimeout;
            return s;
        }
        s.outcome = kHomeAlreadyHome;
        if (in.teardownRequested && in.teardownAlreadyComplete && in.gateOff) {
            s.terminal = 1u;
            s.teardown = 3u;
        }
        return s;
    }
    if (!valid) {
        s.outcome = kHomeInvalid;
        return s;
    }
    if (!steady) {
        s.outcome = kHomeTimeout;
        return s;
    }
    if (in.teardownRequested) {
        if (in.contextsCleared && in.apertureRestored) {
            if (in.gateOff) {
                s.outcome = kHomeDisableComplete;
                s.terminal = 1u;
            } else {
                s.outcome = kHomeTeardownComplete;
            }
        } else {
            s.outcome = kHomeTeardownIncomplete;
        }
        return s;
    }
    s.outcome = in.flipIssued ? kHomeLatched : kHomeAlreadyHome;
    return s;
}

inline const char *homeOutcomeName(uint32_t outcome) {
    switch (outcome) {
        case kHomeNone: return "none";
        case kHomeUnarmed: return "unarmed";
        case kHomeAlreadyHome: return "already-home";
        case kHomeLatched: return "latched";
        case kHomeTeardownComplete: return "teardown-complete";
        case kHomeTeardownIncomplete: return "teardown-incomplete";
        case kHomeDisableComplete: return "disable-complete";
        case kHomeTimeout: return "timeout";
        case kHomeInvalid: return "invalid";
        default: return "unknown";
    }
}

// One tracker per framebuffer, updated under the existing fZcLock.  `begin`
// starts a fresh epoch and clears the published observation, so a previous
// presentation, sleep HOME or completed disable can never satisfy a new
// attempt.  `publish` refuses an observation carrying another epoch and
// accepts at most one observation per attempt.
class HomeAttemptTracker {
public:
    HomeSnapshot begin(uint32_t reason) {
        ++epoch_;
        snapshot_ = HomeSnapshot{};
        snapshot_.epoch = epoch_;
        snapshot_.reason = reason;
        snapshot_.outcome = kHomeNone;
        snapshot_.vmid = UINT32_MAX;
        return snapshot_;
    }

    bool publish(const HomeInputs &inputs) {
        if (inputs.epoch != epoch_) return false;
        if (snapshot_.outcome != kHomeNone) return false;
        snapshot_ = evaluateHome(inputs);
        return true;
    }

    const HomeSnapshot &snapshot() const { return snapshot_; }
    int64_t epoch() const { return epoch_; }

private:
    int64_t epoch_ = 0;
    HomeSnapshot snapshot_{};
};

// The authoritative result of an explicit disable request.  It is deliberately
// separate from HomeAttemptTracker: ordinary copy-path HOMEs (platform, sleep,
// refusal) and repeated retries still advance the attempt tracker, but they
// can never overwrite the evidence of the request that actually closed the
// gate.  `request` is monotonic and returned to the caller, so a reader can
// prove the snapshot belongs to the write it just made; `generation` changes
// only when a new gate-off period begins (or on invalidation), so a repeated
// disable can be re-verified without borrowing an earlier generation.
enum HomeRequestState : uint32_t {
    kHomeRequestNone = 0,      // no explicit disable request has run
    kHomeRequestPending = 1,   // the write started but no valid observation exists yet
    kHomeRequestComplete = 2,  // terminal: latch + teardown proven for this request
    kHomeRequestFailed = 3,    // an attempt ran, but latch/teardown proof is absent
    kHomeRequestUnarmed = 4,   // no proof: shared-only, or an unarmed pipe with no retained HOME
};

enum HomeProofSource : uint32_t {
    kHomeProofNone = 0,
    kHomeProofDirect = 1,       // this request's own armed HOME attempt
    kHomeProofReverified = 2,   // repeated request: fresh readback of the retained HOME
};

struct HomeRequestSnapshot {
    int64_t request;
    int64_t generation;
    uint32_t state;
    uint32_t source;
    uint32_t reserved;
    uint32_t reserved2;
    HomeSnapshot snapshot;
};
static_assert(sizeof(HomeRequestSnapshot) == 80,
              "PhxHomeRequestSnapshot is an 80-byte read-only sysctl payload");

class HomeCoordinator {
public:
    // Open an explicit disable request.  Called before the gate is stored to
    // 0, so any ordinary gate-off retry that follows belongs to this request's
    // generation and cannot be mistaken for an unrelated earlier HOME.
    int64_t beginDisableRequest(bool gateWasOff) {
        if (!gateWasOff) ++generation_;
        ++request_;
        requestSnapshot_ = HomeRequestSnapshot{};
        requestSnapshot_.request = request_;
        requestSnapshot_.generation = generation_;
        requestSnapshot_.state = kHomeRequestPending;
        requestSnapshot_.source = kHomeProofNone;
        requestSnapshot_.snapshot.epoch = attempts_.epoch();
        requestSnapshot_.snapshot.reason = kHomeReasonDisable;
        requestSnapshot_.snapshot.outcome = kHomeNone;
        requestSnapshot_.snapshot.vmid = UINT32_MAX;
        return request_;
    }

    HomeSnapshot beginAttempt(uint32_t reason) { return attempts_.begin(reason); }

    // Publish exactly one observation for an attempt.  `explicitRequest` is 0
    // for every unrelated attempt (platform HOME, sleep, refusal, fault,
    // stop); such an attempt is visible in lastAttempt() but cannot change the
    // explicit disable result.  A stale request id (a queued call from before
    // a newer write) is ignored for the same reason.
    bool publish(const HomeInputs &in, int64_t explicitRequest) {
        if (!attempts_.publish(in)) return false;
        if (explicitRequest == 0) return true;
        if (requestSnapshot_.state != kHomeRequestPending) return true;
        if (explicitRequest != requestSnapshot_.request) return true;
        const HomeSnapshot &observed = attempts_.snapshot();
        HomeSnapshot proof = observed;
        proof.reason = kHomeReasonDisable;
        requestSnapshot_.snapshot = proof;
        if (observed.terminal) {
            requestSnapshot_.state = kHomeRequestComplete;
            requestSnapshot_.source = in.teardownAlreadyComplete ? kHomeProofReverified : kHomeProofDirect;
        } else if (observed.outcome == kHomeUnarmed) {
            requestSnapshot_.state = kHomeRequestUnarmed;
        } else {
            requestSnapshot_.state = kHomeRequestFailed;
        }
        return true;
    }

    // Re-enable, instance replacement/reset, and power transitions that can
    // arm again drop every stale terminal value.  The generation advances so
    // an in-flight or queued call from the old generation cannot complete the
    // new one.
    void invalidate() {
        ++generation_;
        requestSnapshot_ = HomeRequestSnapshot{};
        requestSnapshot_.generation = generation_;
        requestSnapshot_.state = kHomeRequestNone;
        requestSnapshot_.snapshot.vmid = UINT32_MAX;
    }

    const HomeRequestSnapshot &request() const { return requestSnapshot_; }
    const HomeSnapshot &lastAttempt() const { return attempts_.snapshot(); }
    int64_t currentRequest() const { return requestSnapshot_.request; }
    int64_t generation() const { return generation_; }

private:
    HomeAttemptTracker attempts_;
    HomeRequestSnapshot requestSnapshot_{};
    int64_t request_ = 0;
    int64_t generation_ = 0;
};

}  // namespace phx::dcnzc
