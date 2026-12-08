//
//  phx_warmup.h — decide whether the plugin's gate-off capability attempt has finished its rate-limit window.
//
//  e779's two-phase producer created the gate-0 old texture (the plugin's first bind, which spends one Hello and
//  answers "gate off"), the controller opened debug.phx_surfshare=1 at ~469 ms, and the producer created the gate-1
//  new texture at ~479 ms -- inside the plugin's one-second retry deadline.  `nvmtl_surf_share_on()` returned 0
//  silently (by design: the frame path must not turn into a Hello storm), the new surface stayed an ordinary Host
//  BO, and no export/arm/ready/composite evidence existed.  The capture alone could not name that branch because
//  the early return precedes every evidence site.
//
//  The plugin emits one bounded, default-off evidence line per capability ATTEMPT:
//
//    phx surf-evidence: pid=%d op=on-deferred reason=no-client [retry_after_ns=0 conn=0 epoch=N]
//    phx surf-evidence: pid=%d op=on-deferred reason=rate-limit retry_after_ns=N conn=N reg=N epoch=N
//    phx surf-evidence: pid=%d op=on-attempt  result=0 reason=gate-off|not-live|registration-changed ...
//    phx surf-evidence: pid=%d op=on-capable  result=1 conn=N reg=N epoch=N retry_after_ns=N
//
//  `retry_after_ns` is an absolute CLOCK_MONOTONIC deadline (the same clock the throttle compares against).  The
//  readiness decision is strict, because a false READY opens the live gate into a throttled bind:
//
//    * only an event AFTER the selected adopt, for the SAME pid, conn, reg and epoch, can decide;
//    * only a gate-off failed handshake, or a rate-limit deferred by the SAME locked identity, is eligible;
//    * the eligible line must carry a present, non-zero monotonic deadline (an absent/zero deadline is not
//      "no deadline pending", it is an unobserved deadline and cannot pass);
//    * no-client, not-live, registration-changed, a foreign conn/reg/epoch, a pre-adopt or late old-lifetime
//      sample, or a missing identity field never produces READY.
//
//  This file is header-only and side-effect free so the offline fixtures in tools/phx_evidence_test.cpp and the
//  probe self-check exercise exactly the decision the live entry makes.
//
#ifndef PHX_WARMUP_H
#define PHX_WARMUP_H

#include "phx_publish_evidence.h"

#include <cstdint>
#include <string>
#include <vector>

namespace phxwarm {

// One adopt line, as selected from the capture: the last adopt for the PID, plus whether a clear line landed after
// it.  A closed lifetime's clear line does not name its connection, but the plugin writes it synchronously under
// the registration lock and before the next adopt, so a clear AFTER the last adopt means no live registration.
struct Adopt {
    bool found = false;
    bool active = false;
    int capable = 1;
    uint64_t conn = 0, reg = 0, epoch = 0;
    size_t order = 0;
};

inline Adopt select_adopt(const std::vector<phxev::Line> &lines, long pid) {
    Adopt a;
    for (const phxev::Line &L : lines) {
        if (L.kind != phxev::Kind::Adopt || L.pid != pid || L.malformed) continue;
        if (!L.has_conn || !L.has_reg || !L.has_epoch || !L.has_capable) continue;
        a.found = true;
        a.capable = L.capable;
        a.conn = L.conn;
        a.reg = L.reg;
        a.epoch = L.epoch;
        a.order = L.order;
    }
    a.active = a.found;
    if (a.found) {
        for (const phxev::Line &L : lines) {
            if (L.order > a.order &&
                L.raw.find("connection registration cleared before close") != std::string::npos)
                a.active = false;
        }
    }
    return a;
}

struct Sample {
    bool seen = false;
    bool capable = false;        // op=on-capable result=1
    bool deferred = false;       // op=on-deferred
    bool attempt_failed = false; // op=on-attempt result=0
    bool has_conn = false, has_reg = false, has_epoch = false, has_result = false, has_deadline = false;
    std::string reason;          // the line's reason= token
    uint64_t retry_after_ns = 0; // absolute CLOCK_MONOTONIC deadline the throttle recorded
    uint64_t conn = 0, reg = 0, epoch = 0;
    size_t order = 0;
};

inline bool parse_sample(const phxev::Line &L, long pid, Sample *out) {
    if (L.pid != pid) return false;
    if (L.op != "on-deferred" && L.op != "on-attempt" && L.op != "on-capable") return false;
    Sample s;
    s.seen = true;
    s.order = L.order;
    s.has_conn = L.has_conn;
    s.has_reg = L.has_reg;
    s.has_epoch = L.has_epoch;
    s.has_result = L.has_result;
    s.conn = L.has_conn ? L.conn : 0;
    s.reg = L.has_reg ? L.reg : 0;
    s.epoch = L.has_epoch ? L.epoch : 0;
    s.capable = (L.op == "on-capable") && L.has_result && L.result == 1;
    s.deferred = (L.op == "on-deferred");
    s.attempt_failed = (L.op == "on-attempt") && L.has_result && L.result == 0;
    if (const char *r = phxev::find_kv(L.raw.c_str(), "reason")) {
        const char *q = r;
        while (*q && *q != ' ' && *q != '\t' && *q != '\n' && *q != '\r') ++q;
        s.reason.assign(r, (size_t)(q - r));
    }
    s.has_deadline = phxev::kv_u64(L.raw.c_str(), "retry_after_ns", &s.retry_after_ns);
    *out = s;
    return true;
}

enum class Action {
    NoEvidence,      // no on-* line for this pid/lifetime yet
    AlreadyCapable,  // the plugin is already capable (unexpected while the gate still reads 0)
    Ready,           // the eligible attempt's deadline has passed: the next bind is a fresh attempt
    Wait,            // an eligible deadline is still pending; wait until deadline_ns
    Inconsistent,    // a line exists but cannot authorise READY (never silently used)
};

struct Decision {
    Action action = Action::NoEvidence;
    uint64_t deadline_ns = 0;
    uint64_t conn = 0, reg = 0, epoch = 0;
    std::string reason;
    std::string detail;
};

inline Decision inconsistent(const std::string &reason, const std::string &detail = std::string()) {
    Decision d;
    d.action = Action::Inconsistent;
    d.reason = reason;
    d.detail = detail;
    return d;
}

// `adopt_order` is the selected adopt's position in the same parse; only events strictly after it can decide.
// A late old-lifetime sample that carries a different conn/reg/epoch is ignored when a valid same-identity sample
// exists, and otherwise becomes the reported inconsistency (never READY).
inline Decision decide(const std::vector<phxev::Line> &lines, long pid, uint64_t live_conn, uint64_t live_reg,
                       uint64_t live_epoch, size_t adopt_order, uint64_t now_ns) {
    if (live_conn == 0 || live_reg == 0 || live_epoch == 0)
        return inconsistent("missing-live-identity",
                            "conn=" + std::to_string(live_conn) + " reg=" + std::to_string(live_reg) +
                                " epoch=" + std::to_string(live_epoch));

    Sample best_valid;     // newest sample that belongs to the locked lifetime and comes after its adopt
    Sample newest_other;   // newest sample for this pid that does not (for reporting only)
    bool have_other = false;
    for (const phxev::Line &L : lines) {
        Sample s;
        if (!parse_sample(L, pid, &s)) continue;
        if (!have_other || s.order >= newest_other.order) {
            newest_other = s;
            have_other = true;
        }
        if (s.order <= adopt_order) continue;   // before/at the adopt: a previous lifetime or setup noise
        if (!s.has_conn || !s.has_reg || !s.has_epoch) continue;   // incomplete identity: never eligible
        // A successful grant bumps the epoch by design; it is already capable and will be refused as such rather
        // than misreported as a foreign lifetime.  Every non-capable sample must match the locked epoch exactly.
        const bool epoch_ok = s.capable ? (s.epoch >= live_epoch) : (s.epoch == live_epoch);
        if (s.conn != live_conn || s.reg != live_reg || !epoch_ok) continue;
        if (!best_valid.seen || s.order >= best_valid.order) best_valid = s;
    }

    Decision d;
    if (!best_valid.seen) {
        if (!have_other) {
            d.action = Action::NoEvidence;
            d.reason = "no-warmup-evidence";
            return d;
        }
        // Report the newest same-pid line's refusal reason or the precise identity/ordering mismatch.  No READY.
        const Sample &s = newest_other;
        if (s.order <= adopt_order) {
            d = inconsistent("stale-lifetime",
                             "sample order " + std::to_string(s.order) + " <= adopt order " +
                                 std::to_string(adopt_order));
        } else if (s.reason == "no-client" || s.reason == "not-live" || s.reason == "registration-changed") {
            d = inconsistent(s.reason);
        } else if (!s.has_conn || !s.has_reg || !s.has_epoch) {
            d = inconsistent("missing-identity",
                             std::string("conn=") + (s.has_conn ? std::to_string(s.conn) : "absent") +
                                 " reg=" + (s.has_reg ? std::to_string(s.reg) : "absent") +
                                 " epoch=" + (s.has_epoch ? std::to_string(s.epoch) : "absent"));
        } else if (s.conn != live_conn) {
            d = inconsistent("foreign-conn",
                             "conn " + std::to_string(s.conn) + " != live " + std::to_string(live_conn));
        } else if (s.reg != live_reg) {
            d = inconsistent("foreign-reg",
                             "reg " + std::to_string(s.reg) + " != live " + std::to_string(live_reg));
        } else {
            d = inconsistent(s.epoch < live_epoch ? "stale-epoch" : "future-epoch",
                             "epoch " + std::to_string(s.epoch) + " != live " + std::to_string(live_epoch));
        }
        d.conn = s.conn;
        d.reg = s.reg;
        d.epoch = s.epoch;
        return d;
    }

    const Sample &s = best_valid;
    d.conn = s.conn;
    d.reg = s.reg;
    d.epoch = s.epoch;
    if (s.reason == "no-client" || s.reason == "not-live" || s.reason == "registration-changed")
        return inconsistent(s.reason);
    if (s.capable) {
        d.action = Action::AlreadyCapable;
        d.reason = "capable";
        return d;
    }
    const bool eligible = (s.deferred && s.reason == "rate-limit") ||
                          (s.attempt_failed && s.reason == "gate-off");
    if (!eligible) {
        if (s.attempt_failed || s.deferred)
            return inconsistent(s.reason.empty() ? "unknown-reason" : "refused:" + s.reason);
        return inconsistent("unknown-on-line");
    }
    if (!s.has_deadline || s.retry_after_ns == 0)
        return inconsistent("missing-deadline");
    d.reason = s.reason;
    d.deadline_ns = s.retry_after_ns;
    if (now_ns >= d.deadline_ns) {
        d.action = Action::Ready;
        return d;
    }
    d.action = Action::Wait;
    d.detail = "retry_after_ns=" + std::to_string(d.deadline_ns);
    return d;
}

inline const char *action_name(Action a) {
    switch (a) {
        case Action::NoEvidence: return "no-evidence";
        case Action::AlreadyCapable: return "already-capable";
        case Action::Ready: return "ready";
        case Action::Wait: return "wait";
        case Action::Inconsistent: return "inconsistent";
    }
    return "?";
}

// The compact token written to READY and the receipt.  No spaces: the receipt is key=value tokens.
inline std::string token(const Decision &d) {
    switch (d.action) {
        case Action::Ready: return "passed";
        case Action::Wait: return "pending";
        case Action::AlreadyCapable: return "already-capable";
        case Action::Inconsistent: return "inconsistent";
        case Action::NoEvidence: return "no-evidence";
    }
    return "unknown";
}

} // namespace phxwarm

#endif
