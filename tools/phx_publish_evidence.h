// Shared publish-evidence adjudicator for the Phx surf-share production ticket.
//
// ONE implementation, compiled into both the two-phase producer (`tools/phx_surface_accept.mm`) and the
// WindowServer runbook's CLI (`tools/phx_publish_verdict.cpp`).  The old producer accepted any
// `op=arm result=0` and the old runbook grepped `pid+adopt` / `pid+export` (which also matched
// `op=export-refused`); both could report a complete publish from an ARM-only or refused-only trace.
//
// This parser reads the production plugin's real line format by exact `op` token and numeric field:
//
//   phx surf-evidence: pid=%d op=adopt conn=%llu reg=%llu epoch=%llu capable=%d
//   phx surf-evidence: pid=%d op=export surface=%u plane=%u fmt=%u %ux%u pitch=%u len=%llu bo=%u conn=%llu epoch=%llu
//   phx surf-evidence: pid=%d op=export-refused surface=%u plane=%u result=%d status=%u reason=%u used=%u live=%u cap=%u conn=%llu epoch=%llu
//     (live is present on lines from this build; used-live is the revoked-but-unreleased backlog. An older line
//      without live still parses; parsers must not require it.)
//   phx surf-evidence: pid=%d op=arm surface=%u plane=%u seq=%llu result=%d state=%u status=%u ack=%llu conn=%llu epoch=%llu ...
//   phx surf-evidence: pid=%d op=ready surface=%u plane=%u seq=%llu result=%d state=%u status=%u conn=%llu epoch=%llu
//   phx surf-evidence: pid=%d op=composite surface=%u plane=%u seq=%llu result=%d state=%u status=%u conn=%llu epoch=%llu
//   phx surf-evidence: pid=%d op=nominate|map ...
//
// A publish is proven only when, under one PID, one registration lifetime (conn+reg, epoch may advance on
// renegotiation) and one surface/plane, the log contains a real successful EXPORT and, for each generation,
// a nonzero-seq ARM (result=0, status=0, ack==seq), READY (result=0, status=0, state=2) and COMPOSITE
// (result=0, status=0, state=3).  The producer additionally needs two DISTINCT generations; a seq is counted
// once no matter how many lines repeat it.  A reopen that reuses the numeric connection emits a new adopt with
// a different registration ordinal; events after it are attributed to that new registration and can never
// impersonate the gate-off one.  A line without a registration attribution is "insufficient evidence", not a pass.
//
// Header-only so the probe and the CLI cannot drift.  No I/O beyond reading the capture files.
#ifndef PHX_PUBLISH_EVIDENCE_H
#define PHX_PUBLISH_EVIDENCE_H

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace phxev {

// ---------------------------------------------------------------------------------------------------------------
// small strict parsers
// ---------------------------------------------------------------------------------------------------------------
inline const char *find_kv(const char *line, const char *key) {
    const size_t n = strlen(key);
    for (const char *q = line; (q = strstr(q, key)) != nullptr; q += n) {
        const bool left = (q == line) || q[-1] == ' ';
        if (left && q[n] == '=') return q + n + 1;
    }
    return nullptr;
}

inline bool parse_u64(const char *p, uint64_t *out) {
    if (!p || !isdigit((unsigned char)*p)) return false;
    errno = 0;
    char *end = nullptr;
    const unsigned long long v = strtoull(p, &end, 10);
    if (end == p || errno != 0) return false;
    if (*end && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r' && *end != ',') return false;
    if (out) *out = (uint64_t)v;
    return true;
}

inline bool parse_i64(const char *p, long long *out) {
    if (!p) return false;
    const char *q = p;
    if (*q == '-' || *q == '+') q++;
    if (!isdigit((unsigned char)*q)) return false;
    errno = 0;
    char *end = nullptr;
    const long long v = strtoll(p, &end, 10);
    if (end == p || errno != 0) return false;
    if (*end && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r' && *end != ',') return false;
    if (out) *out = v;
    return true;
}

inline bool kv_u64(const char *line, const char *key, uint64_t *out) {
    return parse_u64(find_kv(line, key), out);
}
inline bool kv_i64(const char *line, const char *key, long long *out) {
    return parse_i64(find_kv(line, key), out);
}

// Days since 1970-01-01 for a proleptic Gregorian civil date (Howard Hinnant's algorithm).  Avoids local-time
// ambiguity for timestamps that carry an explicit offset; timestamps without an offset use mktime below.
inline long long days_from_civil(long long y, unsigned m, unsigned d) {
    y -= m <= 2;
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

// Parse a leading `YYYY-MM-DD[ T]HH:MM:SS[.frac][Z|+HHMM|-HHMM]` timestamp.  Returns true and the epoch seconds
// when the line starts with one.  No timestamp means the capture is an ordered stderr log (producer file).
inline bool parse_timestamp(const char *s, double *out) {
    while (*s == ' ' || *s == '\t') s++;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0, frac = 0;
    int n = 0;
    if (sscanf(s, "%4d-%2d-%2d%*1[ T]%2d:%2d:%2d%n", &y, &mo, &d, &h, &mi, &se, &n) < 6) return false;
    const char *p = s + n;
    double f = 0.0;
    if (*p == '.') {
        ++p;
        int digits = 0;
        while (isdigit((unsigned char)*p) && digits < 9) {
            frac = frac * 10 + (*p - '0');
            ++p;
            ++digits;
        }
        while (isdigit((unsigned char)*p)) ++p;
        double scale = 1.0;
        for (int i = 0; i < digits; ++i) scale *= 10.0;
        f = digits ? (double)frac / scale : 0.0;
    }
    long offset = 0;
    bool haveOffset = false;
    if (*p == 'Z' || *p == 'z') {
        haveOffset = true;
        ++p;
    } else if (*p == '+' || *p == '-') {
        const int sign = (*p == '-') ? -1 : 1;
        ++p;
        int oh = 0, om = 0;
        if (sscanf(p, "%2d%2d", &oh, &om) == 2) {
            offset = sign * (oh * 3600 + om * 60);
            haveOffset = true;
            p += 4;
        }
    }
    (void)p;
    const long long days = days_from_civil(y, (unsigned)mo, (unsigned)d);
    long long epoch = days * 86400 + h * 3600 + mi * 60 + se;
    if (haveOffset) {
        epoch -= offset;
    } else {
        struct tm tmv;
        memset(&tmv, 0, sizeof tmv);
        tmv.tm_year = y - 1900;
        tmv.tm_mon = mo - 1;
        tmv.tm_mday = d;
        tmv.tm_hour = h;
        tmv.tm_min = mi;
        tmv.tm_sec = se;
        tmv.tm_isdst = -1;
        const time_t lt = mktime(&tmv);
        if (lt != (time_t)-1) epoch = (long long)lt;
    }
    if (out) *out = (double)epoch + f;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// evidence model
// ---------------------------------------------------------------------------------------------------------------
enum class Kind { Other, Adopt, Export, ExportRefused, Arm, Ready, Composite, Nominate, Map };

inline const char *kind_name(Kind k) {
    switch (k) {
        case Kind::Adopt: return "adopt";
        case Kind::Export: return "export";
        case Kind::ExportRefused: return "export-refused";
        case Kind::Arm: return "arm";
        case Kind::Ready: return "ready";
        case Kind::Composite: return "composite";
        case Kind::Nominate: return "nominate";
        case Kind::Map: return "map";
        default: return "other";
    }
}

struct Line {
    Kind kind = Kind::Other;
    size_t order = 0;
    long pid = -1;
    bool has_ts = false;
    double ts = 0.0;
    bool malformed = false;
    std::string op;
    std::string raw;

    bool has_conn = false, has_reg = false, has_epoch = false, has_surface = false, has_plane = false;
    bool has_seq = false, has_ack = false, has_result = false, has_state = false, has_status = false;
    bool has_capable = false;
    uint64_t conn = 0, reg = 0, epoch = 0, seq = 0, ack = 0;
    uint32_t surface = 0, plane = 0, state = 0, status = 0;
    long long result = 0;
    int capable = 0;
    bool ack_mismatch = false;
};

// A required field set per op.  Anything missing makes the line malformed (and therefore unusable evidence),
// never silently zero.
inline bool parse_evidence_line(const char *line, size_t order, Line *out, std::string *err) {
    Line L;
    L.order = order;
    L.raw = line;
    L.has_ts = parse_timestamp(line, &L.ts);
    const char *ev = strstr(line, "phx surf-evidence:");
    if (!ev) {
        *out = L;
        return true;   // not an evidence line (marker/other output), not a parse error
    }
    const char *op = find_kv(ev, "op");
    if (!op) {
        L.malformed = true;
        if (err) *err = "evidence line without op=";
        *out = L;
        return true;
    }
    const char *q = op;
    while (*q && *q != ' ' && *q != '\t' && *q != '\n' && *q != '\r') ++q;
    L.op.assign(op, (size_t)(q - op));

    uint64_t u = 0;
    long long i = 0;
    L.has_conn = kv_u64(ev, "conn", &u); if (L.has_conn) L.conn = u;
    L.has_epoch = kv_u64(ev, "epoch", &u); if (L.has_epoch) L.epoch = u;
    L.has_reg = kv_u64(ev, "reg", &u); if (L.has_reg) L.reg = u;
    L.has_surface = kv_u64(ev, "surface", &u); if (L.has_surface) L.surface = (uint32_t)u;
    L.has_plane = kv_u64(ev, "plane", &u); if (L.has_plane) L.plane = (uint32_t)u;
    L.has_seq = kv_u64(ev, "seq", &u); if (L.has_seq) L.seq = u;
    L.has_ack = kv_u64(ev, "ack", &u); if (L.has_ack) L.ack = u;
    L.has_state = kv_u64(ev, "state", &u); if (L.has_state) L.state = (uint32_t)u;
    L.has_status = kv_u64(ev, "status", &u); if (L.has_status) L.status = (uint32_t)u;
    L.has_capable = kv_u64(ev, "capable", &u); if (L.has_capable) L.capable = (int)u;
    if (kv_i64(ev, "result", &i)) {
        L.has_result = true;
        L.result = i;
    } else {
        const char *r = find_kv(ev, "result");
        if (r && strncmp(r, "ack-mismatch", 12) == 0) {
            L.has_result = true;
            L.ack_mismatch = true;
        }
    }

    // pid is mandatory on every evidence line; without it the line cannot be attributed to a process.
    if (!kv_u64(ev, "pid", &u)) {
        L.malformed = true;
        if (err) *err = "evidence line without a numeric pid";
        *out = L;
        return true;
    }
    L.pid = (long)u;

    if (L.op == "adopt") {
        if (!L.has_conn || !L.has_reg || !L.has_epoch || !L.has_capable) {
            L.malformed = true;
            if (err) *err = "adopt missing conn/reg/epoch/capable";
        } else {
            L.kind = Kind::Adopt;
        }
    } else if (L.op == "export") {
        if (!L.has_surface || !L.has_plane || !L.has_conn || !L.has_epoch) {
            L.malformed = true;
            if (err) *err = "export missing surface/plane/conn/epoch";
        } else {
            L.kind = Kind::Export;
        }
    } else if (L.op == "export-refused") {
        if (!L.has_surface || !L.has_plane || !L.has_result || !L.has_status || !L.has_conn || !L.has_epoch) {
            L.malformed = true;
            if (err) *err = "export-refused missing surface/plane/result/status/conn/epoch";
        } else {
            L.kind = Kind::ExportRefused;
        }
    } else if (L.op == "arm") {
        if (!L.has_surface || !L.has_plane || !L.has_seq || !L.has_result || !L.has_state ||
            !L.has_status || !L.has_ack || !L.has_conn || !L.has_epoch) {
            L.malformed = true;
            if (err) *err = "arm missing surface/plane/seq/result/state/status/ack/conn/epoch";
        } else {
            L.kind = Kind::Arm;
        }
    } else if (L.op == "ready" || L.op == "composite") {
        if (!L.has_surface || !L.has_plane || !L.has_seq || !L.has_result || !L.has_state ||
            !L.has_status || !L.has_conn || !L.has_epoch) {
            L.malformed = true;
            if (err) *err = std::string(L.op) + " missing surface/plane/seq/result/state/status/conn/epoch";
        } else {
            L.kind = (L.op == "ready") ? Kind::Ready : Kind::Composite;
        }
    } else if (L.op == "nominate" || L.op == "map") {
        if (!L.has_surface || !L.has_conn || !L.has_epoch) {
            L.malformed = true;
            if (err) *err = L.op + " missing surface/conn/epoch";
        } else {
            L.kind = (L.op == "nominate") ? Kind::Nominate : Kind::Map;
        }
    } else {
        // An op this adjudicator does not know is not evidence and not malformed; future lines stay harmless.
        L.kind = Kind::Other;
    }
    *out = L;
    return true;
}

inline bool parse_file(const char *path, std::vector<Line> *out, std::string *err, size_t *malformed) {
    FILE *f = path ? fopen(path, "r") : nullptr;
    if (!f) {
        if (err) *err = std::string("cannot open ") + (path ? path : "(null)");
        return false;
    }
    char buf[8192];
    size_t order = 0, bad = 0;
    bool first = true;
    while (fgets(buf, sizeof buf, f)) {
        Line L;
        std::string why;
        parse_evidence_line(buf, order++, &L, &why);
        if (first && L.has_ts) first = false;
        if (L.malformed) ++bad;
        out->push_back(L);
    }
    fclose(f);
    if (malformed) *malformed = bad;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// adjudication
// ---------------------------------------------------------------------------------------------------------------
struct Request {
    enum Mode { Producer, WindowServer } mode = Producer;
    long pid = -1;
    bool surface_any = false;       // WindowServer does not know the surface ahead of time
    uint32_t surface = 0, plane = 0;
    unsigned min_generations = 2;
    bool require_marker = true;
    bool require_gate_off_adopt = true;
    bool registration_given = false;
    uint64_t reg_conn = 0, reg_reg = 0, reg_epoch = 0;
    bool have_window = false;
    double since = 0.0, until = 0.0;
    bool allow_untimestamped = true;      // producer stderr capture has no timestamps
    bool registration_outside_window = false;  // WindowServer's adopt may predate the bounded capture
    bool require_export = true, require_ready = true, require_composite = true;
    bool require_boundaries = false;      // force PHX-SUBMIT-BEGIN/ACK generation boundaries
    bool export_outside_window = false;   // WS: the matching EXPORT may predate the measured publish window
    double registration_since = 0.0;      // WS: drop adopts before this epoch (boot / WindowServer start)
    bool registration_latest_only = false; // WS: only the latest surviving adopt may own the chain
};

struct Gen {
    uint32_t surface = 0, plane = 0;
    uint64_t seq = 0, epoch = 0;
    size_t arm_order = 0, export_order = 0, ready_order = 0, composite_order = 0;
    bool export_ok = false, arm_ok = false, ready_ok = false, composite_ok = false;
    bool export_before_arm = false;
    // Per-ticket identity: ARM, READY and COMPOSITE of one generation must carry the same pid (filtered),
    // connection (filtered), registration lifetime (attribution), surface/plane, epoch and seq.
    bool epoch_conflict = false, identity_conflict = false;
    size_t boundary_begin = 0, boundary_ack = 0;
    bool bounded = false;
    size_t last_order() const { return std::max(std::max(arm_order, ready_order), composite_order); }
    bool complete() const {
        return export_ok && arm_ok && ready_ok && composite_ok && !epoch_conflict && !identity_conflict;
    }
};

struct Verdict {
    bool proven = false;
    std::string reason;
    std::vector<std::string> missing;
    bool marker = false;
    bool adopt_off = false, adopt_late = false, adopt_on_before = false;
    bool attributed = false;
    bool registration_seen = false;
    uint64_t conn = 0, reg = 0, adopt_epoch = 0, first_arm_epoch = 0, last_epoch = 0;
    uint32_t surface = 0, plane = 0;
    std::vector<Gen> gens;
    size_t complete_generations = 0;
    size_t evidence = 0, malformed = 0, other_pid = 0, unattributed = 0, foreign_reg = 0;
    size_t stale_epoch = 0, exports_refused = 0, arms_refused = 0, ack_mismatches = 0;
    size_t epoch_conflicts = 0, identity_conflicts = 0, bounded_generations = 0;
    size_t boundary_errors = 0, boundary_failed = 0, time_conflicts = 0;
    size_t export_epoch_mismatches = 0;   // an EXPORT exists for the surface/plane but from another epoch
    bool boundaries_present = false;
};

inline bool in_window(const Line &L, const Request &r) {
    if (!r.have_window) return true;
    if (!L.has_ts) return r.allow_untimestamped;
    return L.ts >= r.since && L.ts <= r.until;
}

struct AdoptRec {
    size_t order = 0;
    uint64_t conn = 0, reg = 0, epoch = 0;
    int capable = 0;
    bool has_ts = false;
    double ts = 0.0;
};

inline bool adopt_for_event(const std::vector<AdoptRec> &adopts, uint64_t conn, size_t order, AdoptRec *out) {
    bool found = false;
    AdoptRec best;
    for (const AdoptRec &a : adopts) {
        if (a.conn != conn || a.order >= order) continue;
        if (!found || a.order >= best.order) { best = a; found = true; }
    }
    if (found && out) *out = best;
    return found;
}

// Evaluate one (registration, surface/plane) combination.  Returns a verdict even when incomplete; `proven` is
// set only when every requirement holds.
inline Verdict evaluate(const std::vector<Line> &lines, const Request &req, const std::vector<AdoptRec> &allAdopts,
                        const AdoptRec &R, uint32_t surface, uint32_t plane, size_t markerOrder, bool marker) {
    Verdict v;
    v.marker = marker;
    v.conn = R.conn;
    v.reg = R.reg;
    v.adopt_epoch = R.epoch;
    v.surface = surface;
    v.plane = plane;

    // Producer-side generation boundaries.  The producer writes these to the SAME ordered stderr as the
    // plugin evidence, one begin/ack pair per submitted GPU generation:
    //
    //   PHX-SUBMIT-BEGIN gen=N
    //   PHX-SUBMIT-ACK gen=N result=R
    //
    // The WHOLE line is parsed (not a substring) and a sequential state machine reads it: BEGIN opens exactly
    // one interval, ACK must close the OPEN generation with the same gen and result=1, and no second BEGIN,
    // duplicate gen, wrong-gen ACK, ACK without BEGIN or trailing BEGIN-without-ACK is accepted.  A valid
    // interval locks exactly ONE complete ticket (one seq whose ARM/READY/COMPOSITE all lie inside it); an
    // interval holding two seqs is ambiguous and locks nothing.  A capture without these markers (the
    // coordinator's complete/mixed-epoch fixtures) falls back to distinct seqs unless the caller forces
    // boundaries.
    struct Boundary {
        size_t begin = 0, ack = 0;
        uint64_t gen = 0;
        bool ok = false;
    };
    std::vector<Boundary> bounds;
    bool markers_seen = false;
    {
        bool open = false;
        size_t open_begin = 0;
        uint64_t open_gen = 0;
        bool any_gen = false;
        uint64_t last_gen = 0;
        std::set<uint64_t> seen_gens;
        auto trim = [](const std::string &s) {
            size_t b = s.find_first_not_of(" \t");
            size_t e = s.find_last_not_of(" \t\r\n");
            return (b == std::string::npos) ? std::string() : s.substr(b, e - b + 1);
        };
        for (const Line &L : lines) {
            if (L.kind != Kind::Other) continue;
            if (L.raw.find("phx surf-evidence:") != std::string::npos) continue;
            const std::string s = trim(L.raw);
            const bool beginTag = s.compare(0, 16, "PHX-SUBMIT-BEGIN") == 0;
            const bool ackTag = s.compare(0, 14, "PHX-SUBMIT-ACK") == 0;
            if (!beginTag && !ackTag) continue;
            markers_seen = true;
            unsigned long long gen = 0;
            int result = 0, n = 0;
            if (beginTag &&
                sscanf(s.c_str(), "PHX-SUBMIT-BEGIN gen=%llu%n", &gen, &n) == 1 &&
                n == (int)s.size()) {
                if (open) {
                    // Nested BEGIN: the outer interval can never be a coherent generation.
                    ++v.boundary_errors;
                }
                if (seen_gens.count((uint64_t)gen)) {
                    ++v.boundary_errors;                                       // duplicate generation number
                } else {
                    seen_gens.insert((uint64_t)gen);
                    if (any_gen && (uint64_t)gen <= last_gen) ++v.boundary_errors;  // wrong order / reused number
                }
                any_gen = true;
                last_gen = (uint64_t)gen;
                open = true;
                open_begin = L.order;
                open_gen = (uint64_t)gen;
            } else if (ackTag &&
                       sscanf(s.c_str(), "PHX-SUBMIT-ACK gen=%llu result=%d%n", &gen, &result, &n) == 2 &&
                       n == (int)s.size()) {
                if (!open) {
                    ++v.boundary_errors;                                  // ACK without an open BEGIN
                    continue;
                }
                if ((uint64_t)gen != open_gen) {
                    ++v.boundary_errors;                                  // ACK for a different generation
                    open = false;
                    continue;
                }
                Boundary b;
                b.begin = open_begin;
                b.ack = L.order;
                b.gen = (uint64_t)gen;
                b.ok = (result == 1);
                if (!b.ok) ++v.boundary_failed;
                bounds.push_back(b);
                open = false;
            } else {
                ++v.boundary_errors;                                      // marker text in a non-protocol shape
            }
        }
        if (open) ++v.boundary_errors;                                    // missing ACK
    }
    v.boundaries_present = markers_seen && !bounds.empty();
    if (markers_seen && bounds.empty()) v.boundary_errors += (v.boundary_errors == 0);

    std::map<std::pair<uint32_t, uint32_t>, std::vector<Line>> exports;
    std::map<uint64_t, Gen> gens;

    for (const Line &L : lines) {
        if (L.kind == Kind::Other) {
            if (L.malformed && (L.pid == req.pid || L.pid < 0)) ++v.malformed;
            continue;
        }
        if (L.pid != req.pid) { ++v.other_pid; continue; }
        if (req.mode == Request::Producer) {
            if (marker && L.order <= markerOrder && L.kind != Kind::Adopt) continue;
        }
        if (L.kind == Kind::Adopt) continue;   // adopts were collected separately
        // The publish itself must fall inside the measured window.  The one exception is the matching EXPORT:
        // it belongs to the same live WindowServer segment before the window, while ARM/READY/COMPOSITE must
        // still be measured.  It is never exempt from the attribution and ordering checks below.
        if (!in_window(L, req) && !(req.export_outside_window && L.kind == Kind::Export)) continue;
        if (L.kind == Kind::Nominate || L.kind == Kind::Map) continue;
        if (surface != 0 && (L.surface != surface || L.plane != plane)) continue;
        if (L.conn != R.conn) continue;
        AdoptRec a;
        if (!adopt_for_event(allAdopts, L.conn, L.order, &a)) { ++v.unattributed; continue; }
        if (a.reg != R.reg) { ++v.foreign_reg; continue; }
        // An EXPORT cannot precede the registration adopt it is attributed to in real time (merged registration
        // captures are ordered before the publish lines, so order alone cannot tell this).
        if (a.has_ts && L.has_ts && a.ts > L.ts + 0.001) { ++v.time_conflicts; continue; }
        if (L.epoch < a.epoch) { ++v.stale_epoch; continue; }
        ++v.evidence;
        v.last_epoch = std::max(v.last_epoch, L.epoch);
        switch (L.kind) {
            case Kind::Export:
                exports[{L.surface, L.plane}].push_back(L);
                break;
            case Kind::ExportRefused:
                ++v.exports_refused;
                break;
            case Kind::Arm: {
                if (L.result != 0 || L.status != 0 || L.ack_mismatch || !L.has_ack || L.ack != L.seq || L.seq == 0) {
                    if (L.ack_mismatch || (L.has_ack && L.ack != L.seq && L.result == 0)) ++v.ack_mismatches;
                    else ++v.arms_refused;
                    break;
                }
                Gen &g = gens[L.seq];
                if (!g.arm_ok) {
                    g.surface = L.surface;
                    g.plane = L.plane;
                    g.seq = L.seq;
                    g.epoch = L.epoch;
                    g.arm_order = L.order;
                    g.arm_ok = true;
                    if (v.first_arm_epoch == 0) v.first_arm_epoch = L.epoch;
                } else if (L.order < g.arm_order) {
                    g.arm_order = L.order;
                    g.epoch = L.epoch;
                } else if (L.surface != g.surface || L.plane != g.plane) {
                    if (!g.identity_conflict) { g.identity_conflict = true; ++v.identity_conflicts; }
                } else if (L.epoch != g.epoch) {
                    if (!g.epoch_conflict) { g.epoch_conflict = true; ++v.epoch_conflicts; }
                }
                break;
            }
            case Kind::Ready: {
                auto it = gens.find(L.seq);
                if (it == gens.end()) break;   // READY before its ARM is not a generation
                Gen &g = it->second;
                if (L.surface != g.surface || L.plane != g.plane) {
                    if (!g.identity_conflict) { g.identity_conflict = true; ++v.identity_conflicts; }
                    break;
                }
                if (L.epoch != g.epoch) {
                    if (!g.epoch_conflict) { g.epoch_conflict = true; ++v.epoch_conflicts; }
                    break;
                }
                if (L.result == 0 && L.status == 0 && L.state == 2 && !g.ready_ok) {
                    g.ready_ok = true;
                    g.ready_order = L.order;
                }
                break;
            }
            case Kind::Composite: {
                auto it = gens.find(L.seq);
                if (it == gens.end()) break;
                Gen &g = it->second;
                if (L.surface != g.surface || L.plane != g.plane) {
                    if (!g.identity_conflict) { g.identity_conflict = true; ++v.identity_conflicts; }
                    break;
                }
                if (L.epoch != g.epoch) {
                    if (!g.epoch_conflict) { g.epoch_conflict = true; ++v.epoch_conflicts; }
                    break;
                }
                if (L.result == 0 && L.status == 0 && L.state == 3 && !g.composite_ok) {
                    g.composite_ok = true;
                    g.composite_order = L.order;
                }
                break;
            }
            default:
                break;
        }
    }

    // Attach the surface's EXPORT.  The plugin exports once before it arms generations of that surface; an export
    // that only appears later cannot retrofit the generation.  The export must belong to the SAME epoch as the
    // generation: invalidate() moves the cookie epoch and every previously issued cookie is stale for NEW
    // operations, so an export from an earlier epoch cannot authorize a later one.  One export may be reused by
    // several generations only inside that one (registration, epoch, surface, plane, backing) scope.
    for (auto &kv : gens) {
        Gen &g = kv.second;
        auto it = exports.find({g.surface, g.plane});
        if (it != exports.end()) {
            bool prior = false, epoch_mismatch = false;
            for (const Line &e : it->second) {
                if (e.order >= g.arm_order) continue;
                prior = true;
                if (e.epoch != g.epoch) {
                    epoch_mismatch = true;
                    continue;
                }
                g.export_ok = true;
                g.export_before_arm = true;
                g.export_order = e.order;
                break;
            }
            if (!g.export_ok) {
                if (prior && epoch_mismatch) ++v.export_epoch_mismatches;
                if (!it->second.empty()) g.export_order = it->second.front().order;
            }
        }
    }

    std::vector<Gen> ordered;
    for (auto &kv : gens) ordered.push_back(kv.second);
    std::sort(ordered.begin(), ordered.end(), [](const Gen &a, const Gen &b) {
        if (a.arm_order != b.arm_order) return a.arm_order < b.arm_order;
        return a.seq < b.seq;
    });
    v.gens = ordered;
    // Lock at most one complete ticket into each valid generation interval.  A gen whose chain straddles an
    // interval (or sits entirely outside every interval) is not bounded; an interval with two different seqs
    // is ambiguous and locks nothing.
    for (Boundary &b : bounds) {
        if (!b.ok) continue;
        std::set<uint64_t> inside;
        auto in = [&b](size_t o) { return o != 0 && o > b.begin && o < b.ack; };
        for (const Gen &g : v.gens)
            if (in(g.arm_order) || in(g.ready_order) || in(g.composite_order)) inside.insert(g.seq);
        if (inside.size() > 1) {
            b.ok = false;
            ++v.boundary_errors;
            continue;
        }
        if (inside.empty()) continue;
        const uint64_t seq = *inside.begin();
        for (Gen &g : v.gens) {
            if (g.seq != seq) continue;
            if (g.arm_order > b.begin && g.last_order() < b.ack) {
                g.bounded = true;
                g.boundary_begin = b.begin;
                g.boundary_ack = b.ack;
            }
        }
    }
    std::set<size_t> counted_boundaries;
    for (const Gen &g : v.gens) {
        if (!g.complete()) continue;
        if (v.boundaries_present || req.require_boundaries) {
            if (!g.bounded) continue;                 // complete-looking rows outside a submit..ACK interval
            counted_boundaries.insert(g.boundary_begin);
            ++v.bounded_generations;
        } else {
            ++v.complete_generations;
        }
    }
    if (v.boundaries_present || req.require_boundaries)
        v.complete_generations = counted_boundaries.size();

    // Reasons, in the order a reader needs them.  `missing` never hides a requirement: the receipt names every
    // absent piece, so "arm only" can never print log-proven.
    auto add = [&v](const std::string &m) {
        if (std::find(v.missing.begin(), v.missing.end(), m) == v.missing.end()) v.missing.push_back(m);
    };
    v.adopt_off = (R.capable == 0);
    if (req.require_marker && !marker) add("marker");
    if (req.require_gate_off_adopt && !v.adopt_off) add("gate-off-adopt");
    if (v.epoch_conflicts) add("epoch");
    if (v.identity_conflicts) add("identity");
    if (v.boundary_errors) add("boundary");
    if (req.require_boundaries && !v.boundaries_present) add("boundary");
    size_t first_unbounded = 0;
    if ((v.boundaries_present || req.require_boundaries) &&
        v.complete_generations < req.min_generations) {
        // "boundary" means the ordered BEGIN/ACK structure itself is missing or invalid, and is added above. A
        // COMPLETE chain that lies outside every valid interval is a different fact: it gets its own token AND a
        // per-generation token, so a short count is never mistaken for the later generation's missing EXPORT.
        for (size_t i = 0; i < v.gens.size(); ++i) {
            const Gen &g = v.gens[i];
            if (!g.complete() || g.bounded) continue;
            add("unbounded-generation");
            add("unbounded-generation" + std::to_string(i + 1));
            if (!first_unbounded) first_unbounded = i + 1;
        }
    }
    if (!v.gens.empty()) {
        for (const Gen &g : v.gens) {
            if (g.complete()) continue;
            if (req.require_export && !g.export_ok) add("export");
            if (!g.arm_ok) add("arm");
            if (req.require_ready && !g.ready_ok) add("ready");
            if (req.require_composite && !g.composite_ok) add("composite");
        }
    } else {
        if (req.require_export) add("export");
        add("arm");
        if (req.require_ready) add("ready");
        if (req.require_composite) add("composite");
    }
    if (v.complete_generations >= 1 && v.complete_generations < req.min_generations) add("generation2");
    if (v.export_epoch_mismatches) add("export-epoch");
    if (!v.evidence && v.unattributed) add("attribution");

    if (req.mode == Request::Producer && req.require_marker && !marker) {
        v.reason = "the ordered gate-open marker is missing from the capture";
    } else if (req.require_gate_off_adopt && !v.adopt_off) {
        v.reason = "no gate-off adopt (capable=0) for this PID on the publishing connection";
    } else if (v.epoch_conflicts) {
        v.reason = "a generation's ARM/READY/COMPOSITE disagree on epoch (the ticket identity is not coherent)";
    } else if (v.identity_conflicts) {
        v.reason = "a generation's ARM/READY/COMPOSITE disagree on surface/plane (the ticket identity is not coherent)";
    } else if (v.boundary_errors) {
        v.reason = "the PHX-SUBMIT-BEGIN/ACK markers are not a coherent sequential protocol "
                   "(nested/duplicate/wrong-gen/missing ACK, or one interval holding two seqs)";
    } else if (req.require_boundaries && !v.boundaries_present) {
        v.reason = "generation boundaries are required but no ordered PHX-SUBMIT-BEGIN/ACK pair was captured";
    } else if (v.gens.empty() && v.arms_refused) {
        v.reason = "ARM was refused (result/status nonzero); a refused ARM is not a publish";
    } else if (v.gens.empty() && v.ack_mismatches) {
        v.reason = "ARM result=0 but ack != seq; the kernel did not acknowledge the ticket";
    } else if (v.gens.empty() && v.unattributed) {
        v.reason = "evidence lines lack a preceding adopt for their connection (insufficient attribution)";
    } else if (v.gens.empty()) {
        v.reason = "no successful ARM/READY/COMPOSITE chain for this registration and surface";
    } else if (v.export_epoch_mismatches && v.complete_generations < req.min_generations) {
        v.reason = "the only prior EXPORT for this surface/plane belongs to a different registration epoch; "
                   "an epoch bump invalidates every previously issued cookie, so it cannot be reused";
    } else if (v.complete_generations < req.min_generations && first_unbounded) {
        v.reason = "generation " + std::to_string(first_unbounded) +
                   " is complete but outside every PHX-SUBMIT-BEGIN/ACK interval";
        if (v.boundary_failed)
            v.reason += " (a submit..ACK pair closed with result=0: a failed submission is not a publish)";
        else
            v.reason += " (the marker was emitted after its publish instead of before the submission); "
                        "the count shortfall is not a missing EXPORT";
    } else if (v.complete_generations < req.min_generations) {
        std::string miss;
        for (const auto &m : v.missing) miss += (miss.empty() ? "" : ",") + m;
        v.reason = "incomplete publish: missing " + miss + " (a real EXPORT plus per-generation ARM ack==seq, "
                   "READY state=2 and COMPOSITE state=3 are all required)";
    }

    v.proven = (v.complete_generations >= req.min_generations) &&
               (!req.require_marker || marker || req.mode != Request::Producer) &&
               (!req.require_gate_off_adopt || v.adopt_off) &&
               v.epoch_conflicts == 0 && v.identity_conflicts == 0 && v.boundary_errors == 0;
    if (v.proven) {
        v.missing.clear();
        v.reason = "complete publish chain";
    }
    return v;
}

// The public entry point.  Chooses the registration lifetime and (for WindowServer) the surface/plane with the
// strongest complete chain, but never mixes evidence across registrations or surfaces to manufacture a pass.
inline Verdict adjudicate(const std::vector<Line> &lines, const Request &req) {
    std::vector<AdoptRec> adopts;
    size_t markerOrder = 0;
    bool marker = false;
    const std::string markerText = "PHX-GATE-OPEN-MARKER";
    size_t malformed = 0;
    for (const Line &L : lines) {
        if (L.malformed) ++malformed;
        if (L.kind == Kind::Adopt && L.pid == req.pid) {
            // A WindowServer adopt may predate the bounded publish capture; when that is not allowed it must
            // fall inside the same window as the events.  A producer capture is ordered and has no timestamps.
            bool windowOk = (req.mode == Request::WindowServer && req.registration_outside_window)
                                      ? true
                                      : in_window(L, req);
            // Only registrations from this boot / this WindowServer lifetime may be selected.  An adopt whose
            // timestamp cannot be read is not evidence for a live WindowServer segment.
            if (windowOk && req.registration_since > 0.0)
                windowOk = L.has_ts && L.ts >= req.registration_since;
            if (windowOk) adopts.push_back({L.order, L.conn, L.reg, L.epoch, L.capable, L.has_ts, L.ts});
        }
        if (!marker && L.raw.find(markerText) != std::string::npos &&
            L.raw.find("phx surf-evidence:") == std::string::npos) {
            marker = true;
            markerOrder = L.order;
        }
    }
    std::sort(adopts.begin(), adopts.end(), [](const AdoptRec &a, const AdoptRec &b) { return a.order < b.order; });
    // A live WindowServer has exactly one current registration.  Older adopts inside the same boot/WS lifetime
    // belong to previous connections; they may not be the lifetime that owns a chain published now.
    if (req.registration_latest_only && !adopts.empty()) adopts.assign(1, adopts.back());

    size_t otherPid = 0;
    for (const Line &L : lines)
        if (L.kind != Kind::Other && L.pid != req.pid) ++otherPid;
    bool lateGateOff = false, onBeforeMarker = false;
    if (req.mode == Request::Producer && req.require_marker && marker) {
        for (const AdoptRec &a : adopts) {
            if (a.order > markerOrder && a.capable == 0) lateGateOff = true;
            if (a.order < markerOrder && a.capable == 1) onBeforeMarker = true;
        }
    }

    std::vector<AdoptRec> candidates;
    if (req.registration_given) {
        AdoptRec R{0, req.reg_conn, req.reg_reg, req.reg_epoch, 1};
        bool seen = false;
        for (const AdoptRec &a : adopts) {
            if (a.conn == R.conn && a.reg == R.reg) {
                seen = true;
                if (a.epoch >= R.epoch) R.epoch = a.epoch;
                if (a.capable == 0) R.capable = 0;
            }
        }
        if (!seen) {
            Verdict v;
            v.reason = "the supplied registration (conn/reg) has no adopt line in the available evidence";
            v.malformed = malformed;
            v.other_pid = otherPid;
            v.marker = marker;
            v.missing.push_back("registration");
            return v;
        }
        candidates.push_back(R);
    } else {
        for (const AdoptRec &a : adopts) {
            if (req.mode == Request::Producer && req.require_marker && marker && a.order > markerOrder) continue;
            if (req.require_gate_off_adopt && a.capable != 0) continue;
            AdoptRec R = a;
            for (const AdoptRec &b : adopts)
                if (b.conn == a.conn && b.reg == a.reg && b.capable == 0) R.capable = 0;
            candidates.push_back(R);
        }
        // A duplicate adopt of the same registration is not a second lifetime; keep the latest epoch for it.
        std::map<std::pair<uint64_t, uint64_t>, size_t> best;
        std::vector<AdoptRec> uniq;
        for (const AdoptRec &a : candidates) {
            auto key = std::make_pair(a.conn, a.reg);
            auto it = best.find(key);
            if (it == best.end()) {
                best[key] = uniq.size();
                uniq.push_back(a);
            } else if (a.epoch >= uniq[it->second].epoch) {
                uniq[it->second] = a;
            }
        }
        candidates.swap(uniq);
    }

    Verdict best;
    bool haveBest = false;
    auto score = [](const Verdict &v) {
        return std::make_tuple(v.proven, v.complete_generations, v.gens.size(), v.evidence, v.adopt_off);
    };

    std::set<std::pair<uint32_t, uint32_t>> groups;
    if (!req.surface_any) {
        groups.insert({req.surface, req.plane});
    } else {
        for (const Line &L : lines) {
            if (L.pid != req.pid) continue;
            if (L.kind == Kind::Export || L.kind == Kind::Arm || L.kind == Kind::Ready ||
                L.kind == Kind::Composite)
                groups.insert({L.surface, L.plane});
        }
        if (groups.empty()) groups.insert({0, 0});
    }

    // Producer captures have exactly one live registration: the LAST gate-off adopt before the marker (earlier
    // ones were closed by the owner).  Scan it first, so a capture with no usable evidence names the live lifetime
    // instead of the first, already-cleared one.  This never weakens a positive: evaluate() attributes lines by
    // (conn, reg, epoch), a proven chain is returned immediately, and the score still prefers any candidate with
    // evidence.  It only changes which unproven candidate supplies the failure attribution.
    const bool latest_first = (req.mode == Request::Producer && !req.registration_given);
    for (size_t ci = 0; ci < candidates.size(); ++ci) {
        const AdoptRec &R = candidates[latest_first ? candidates.size() - 1 - ci : ci];
        for (const auto &sp : groups) {
            Verdict v = evaluate(lines, req, adopts, R, sp.first, sp.second, markerOrder, marker);
            v.registration_seen = true;
            v.attributed = v.evidence > 0;
            if (req.mode == Request::Producer && req.require_marker) {
                for (const AdoptRec &a : adopts) {
                    if (a.order > markerOrder && a.capable == 0 && a.conn == R.conn) v.adopt_late = true;
                    if (a.order < markerOrder && a.capable == 1 && a.conn == R.conn) v.adopt_on_before = true;
                }
            }
            if (!haveBest || score(v) > score(best)) {
                best = v;
                haveBest = true;
            }
            if (v.proven) return v;   // a proven chain is decisive; do not keep searching for a prettier one
        }
    }
    if (!haveBest) {
        Verdict v;
        v.malformed = malformed;
        v.other_pid = otherPid;
        v.marker = marker;
        v.adopt_late = lateGateOff;
        v.adopt_on_before = onBeforeMarker;
        if (req.registration_given) {
            v.reason = "the supplied registration has no usable evidence";
            v.missing.push_back("registration");
        } else if (lateGateOff) {
            v.reason = "the gate-off adopt arrived after the marker (late log); it cannot prove the gate was off";
            v.missing.push_back("gate-off-adopt");
        } else if (onBeforeMarker) {
            v.reason = "a capable=1 adopt was logged BEFORE the marker: the gate was already open";
            v.missing.push_back("gate-off-adopt");
        } else {
            v.reason = "no gate-off adopt (capable=0) for this PID in the capture";
            v.missing.push_back("gate-off-adopt");
        }
        return v;
    }
    // Surface the specific gate-off ordering failures even when no candidate exists.
    if (!best.adopt_off && req.require_gate_off_adopt) {
        bool late = false, onBefore = false;
        for (const Line &L : lines) {
            if (L.kind != Kind::Adopt || L.pid != req.pid) continue;
            if (req.mode == Request::Producer && marker) {
                if (L.order > markerOrder && L.capable == 0) late = true;
                if (L.order < markerOrder && L.capable == 1) onBefore = true;
            }
        }
        if (late || lateGateOff) {
            best.adopt_late = true;
            best.reason = "the gate-off adopt arrived after the marker (late log); it cannot prove the gate was off";
        } else if (onBefore || onBeforeMarker) {
            best.adopt_on_before = true;
            best.reason = "a capable=1 adopt was logged BEFORE the marker: the gate was already open";
        }
    }
    if (!best.proven && best.evidence == 0 && best.foreign_reg > 0 && req.require_gate_off_adopt) {
        best.reason = "all evidence belongs to a different registration on the same connection (reopen); "
                      "it cannot impersonate the gate-off registration";
        if (std::find(best.missing.begin(), best.missing.end(), "registration") == best.missing.end())
            best.missing.push_back("registration");
    }
    return best;
}

inline std::string verdict_line(const Verdict &v) {
    char buf[1280];
    std::string missing;
    for (const auto &m : v.missing) missing += (missing.empty() ? "" : ",") + m;
    std::string seqs, arms;
    for (const Gen &g : v.gens) {
        if (g.complete()) {
            seqs += (seqs.empty() ? "" : ",") + std::to_string(g.seq);
            arms += (arms.empty() ? "" : ",") + std::to_string(g.epoch);
        }
    }
    snprintf(buf, sizeof buf,
             "proven=%d surface=%u plane=%u conn=%llu reg=%llu adopt_epoch=%llu gens=%zu seqs=%s arm_epochs=%s "
             "export=%d arm=%d ready=%d composite=%d evidence=%zu malformed=%zu other_pid=%zu unattributed=%zu "
             "foreign_reg=%zu stale_epoch=%zu export_refused=%zu arm_refused=%zu ack_mismatch=%zu "
             "epoch_conflicts=%zu identity_conflicts=%zu boundaries=%s bounded_gens=%zu "
             "boundary_errors=%zu boundary_failed=%zu time_conflicts=%zu missing=%s reason=\"%s\"",
             v.proven ? 1 : 0, v.surface, v.plane, (unsigned long long)v.conn,
             (unsigned long long)v.reg, (unsigned long long)v.adopt_epoch, v.complete_generations,
             seqs.empty() ? "-" : seqs.c_str(), arms.empty() ? "-" : arms.c_str(),
             (!v.gens.empty() && v.gens.front().export_ok) ? 1 : 0,
             (!v.gens.empty() && v.gens.front().arm_ok) ? 1 : 0,
             (!v.gens.empty() && v.gens.front().ready_ok) ? 1 : 0,
             (!v.gens.empty() && v.gens.front().composite_ok) ? 1 : 0,
             v.evidence, v.malformed, v.other_pid, v.unattributed, v.foreign_reg, v.stale_epoch,
             v.exports_refused, v.arms_refused, v.ack_mismatches, v.epoch_conflicts, v.identity_conflicts,
             v.boundary_errors ? "invalid" : (v.boundaries_present ? "present" : "absent"),
             v.bounded_generations, v.boundary_errors, v.boundary_failed, v.time_conflicts,
             missing.empty() ? "-" : missing.c_str(), v.reason.c_str());
    return std::string(buf);
}

} // namespace phxev

#endif
