// Offline acceptance for the shared publish-evidence adjudicator.  These are the exact rejection cases that the
// coordinator produced against the previous package (ARM-only log-proven, and export-refused greps), plus the
// registration-reopen, ACK/seq, process, generation and window cases.  Every case goes through the same
// parse_file + adjudicate code that the probe and the WindowServer CLI compile.
#include "phx_publish_evidence.h"
#include "phx_warmup.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

using namespace phxev;

static int gPass = 0, gFail = 0;

static void check(bool ok, const char *what, const std::string &detail = "") {
    if (ok) {
        ++gPass;
        printf("  [PASS] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
    } else {
        ++gFail;
        printf("  [FAIL] %s%s%s\n", what, detail.empty() ? "" : " — ", detail.c_str());
    }
}

static std::string gDir;

static std::string write_case(const char *name, const std::string &text) {
    const std::string path = gDir + "/" + name + ".txt";
    FILE *f = fopen(path.c_str(), "w");
    if (!f) {
        perror(path.c_str());
        exit(2);
    }
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
    return path;
}

static Verdict run(const std::string &path, const Request &req) {
    std::vector<Line> lines;
    std::string err;
    size_t malformed = 0;
    if (!parse_file(path.c_str(), &lines, &err, &malformed)) {
        printf("  parse failed: %s\n", err.c_str());
        exit(2);
    }
    Verdict v = adjudicate(lines, req);
    v.malformed += malformed;
    return v;
}

static bool has_missing(const Verdict &v, const char *m) {
    for (const auto &s : v.missing)
        if (s == m) return true;
    return false;
}

static std::string join_missing(const Verdict &v) {
    std::string s;
    for (const auto &m : v.missing) s += (s.empty() ? "" : ",") + m;
    return s;
}

static Request producerReq(long pid, uint32_t surface) {
    Request r;
    r.mode = Request::Producer;
    r.pid = pid;
    r.surface_any = false;
    r.surface = surface;
    r.plane = 0;
    r.min_generations = 2;
    r.require_marker = true;
    r.require_gate_off_adopt = true;
    return r;
}

static Request wsReq(long pid) {
    Request r;
    r.mode = Request::WindowServer;
    r.pid = pid;
    r.surface_any = true;
    r.min_generations = 1;
    r.require_marker = false;
    r.require_gate_off_adopt = false;
    r.registration_outside_window = true;
    r.allow_untimestamped = true;
    return r;
}

static std::string ev(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static std::string ev(const char *fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return std::string(buf) + "\n";
}

static std::string chain(long pid, uint64_t conn, uint64_t epoch, uint32_t surface, uint64_t seq,
                         int armResult = 0, long long ack = -1, uint32_t readyState = 2,
                         uint32_t compState = 3, bool withExport = true, bool withReady = true,
                         bool withComposite = true) {
    std::string s;
    if (withExport)
        s += ev("phx surf-evidence: pid=%ld op=export surface=%u plane=0 fmt=1 640x360 pitch=2560 len=921600 "
                "bo=5 conn=%llu epoch=%llu", pid, surface, (unsigned long long)conn,
                (unsigned long long)epoch);
    const long long useAck = (ack < 0) ? (long long)seq : ack;
    s += ev("phx surf-evidence: pid=%ld op=arm surface=%u plane=0 seq=%llu result=%d state=2 status=0 "
            "ack=%lld conn=%llu epoch=%llu", pid, surface, (unsigned long long)seq, armResult, useAck,
            (unsigned long long)conn, (unsigned long long)epoch);
    if (withReady)
        s += ev("phx surf-evidence: pid=%ld op=ready surface=%u plane=0 seq=%llu result=0 state=%u status=0 "
                "conn=%llu epoch=%llu", pid, surface, (unsigned long long)seq, readyState,
                (unsigned long long)conn, (unsigned long long)epoch);
    if (withComposite)
        s += ev("phx surf-evidence: pid=%ld op=composite surface=%u plane=0 seq=%llu result=0 state=%u status=0 "
                "conn=%llu epoch=%llu", pid, surface, (unsigned long long)seq, compState,
                (unsigned long long)conn, (unsigned long long)epoch);
    return s;
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    char tmpl[] = "/tmp/phx-evidence-test-XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir) {
        perror("mkdtemp");
        return 2;
    }
    gDir = dir;
    const long pid = 41;
    const uint32_t surf = 72;

    printf("phx_publish_evidence offline tests\n");

    // [1] POSITIVE CONTROL: two distinct complete generations under one gate-off registration.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" + chain(pid, 3, 2, surf, 9) + chain(pid, 3, 2, surf, 11);
        Verdict v = run(write_case("positive", t), producerReq(pid, surf));
        check(v.proven, "positive: two distinct complete generations are proven",
              "seqs=" + std::to_string(v.gens.size()) + " " + verdict_line(v));
        check(v.complete_generations == 2, "positive: exactly two generations counted");
    }

    // [2] THE COORDINATOR'S COUNTEREXAMPLE: adopt + ARM only (no READY/COMPOSITE, no EXPORT).
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=%ld op=arm surface=%u plane=0 seq=9 result=0 state=2 status=0 ack=9 "
               "conn=3 epoch=2", pid, surf);
        Verdict v = run(write_case("arm-only", t), producerReq(pid, surf));
        check(!v.proven, "arm-only: a successful ARM alone is NOT log-proven", verdict_line(v));
        check(has_missing(v, "export") && has_missing(v, "ready") && has_missing(v, "composite"),
              "arm-only: the missing EXPORT/READY/COMPOSITE are named, not hidden", join_missing(v));
        check(v.reason.find("incomplete publish") != std::string::npos,
              "arm-only: the reason says incomplete publish", v.reason);
    }

    // [3] ARM + READY, no COMPOSITE.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" + chain(pid, 3, 2, surf, 9, 0, -1, 2, 3, true, true, false) +
            chain(pid, 3, 2, surf, 11);
        Verdict v = run(write_case("no-composite", t), producerReq(pid, surf));
        check(!v.proven && has_missing(v, "composite"), "missing COMPOSITE is refused", join_missing(v));
    }

    // [4] READY state is not complete=2.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" + chain(pid, 3, 2, surf, 9, 0, -1, 1) +
            chain(pid, 3, 2, surf, 11);
        Verdict v = run(write_case("ready-state", t), producerReq(pid, surf));
        check(!v.proven && has_missing(v, "ready"), "READY state=1 is not a complete READY", join_missing(v));
    }

    // [5] COMPOSITE state is not Composited=3.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" + chain(pid, 3, 2, surf, 9, 0, -1, 2, 2) +
            chain(pid, 3, 2, surf, 11);
        Verdict v = run(write_case("composite-state", t), producerReq(pid, surf));
        check(!v.proven && has_missing(v, "composite"), "COMPOSITE state=2 is not Composited=3", join_missing(v));
    }

    // [6] The old e754 Busy refusal: result=-2 status=6, no READY/COMPOSITE.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=%ld op=arm surface=%u plane=0 seq=9 result=-2 state=5 status=6 ack=0 "
               "conn=3 epoch=2 reason=3 used=1 pending=0 slots=1", pid, surf);
        Verdict v = run(write_case("busy", t), producerReq(pid, surf));
        check(!v.proven && v.arms_refused >= 1, "Busy/refused ARM is not a publish", verdict_line(v));
        check(v.reason.find("refused") != std::string::npos, "Busy reason names the refusal", v.reason);
    }

    // [7] Wrong ACK: result=0 but ack != seq.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" + chain(pid, 3, 2, surf, 9, 0, 8) + chain(pid, 3, 2, surf, 11);
        Verdict v = run(write_case("wrong-ack", t), producerReq(pid, surf));
        check(!v.proven && v.ack_mismatches >= 1 && v.complete_generations == 1,
              "ack != seq is not a publish and that generation is not counted", verdict_line(v));
    }

    // [8] result=ack-mismatch word.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=%ld op=arm surface=%u plane=0 seq=9 result=ack-mismatch state=2 status=0 "
               "ack=8 conn=3 epoch=2", pid, surf) + chain(pid, 3, 2, surf, 11);
        Verdict v = run(write_case("ack-mismatch-word", t), producerReq(pid, surf));
        check(!v.proven && v.ack_mismatches >= 1, "the literal result=ack-mismatch is refused", verdict_line(v));
    }

    // [9] ONE TICKET counted twice across two arms of the same seq.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" + chain(pid, 3, 2, surf, 9) + chain(pid, 3, 2, surf, 9);
        Verdict v = run(write_case("one-ticket", t), producerReq(pid, surf));
        check(!v.proven && has_missing(v, "generation2"),
              "one seq repeated is one generation, not two", join_missing(v));
        check(v.complete_generations == 1, "one-ticket: exactly one generation counted",
              std::to_string(v.complete_generations));
    }

    // [10] SAME-NAMED REGISTRATION REOPEN: same numeric conn, new reg after the marker.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=8 epoch=5 capable=1", pid) +
            chain(pid, 3, 5, surf, 21) + chain(pid, 3, 5, surf, 23);
        Verdict v = run(write_case("reopen", t), producerReq(pid, surf));
        check(!v.proven, "a reopen on the same numeric conn cannot impersonate the gate-off registration",
              verdict_line(v));
        check(v.foreign_reg > 0 || has_missing(v, "gate-off-adopt"),
              "reopen: events are attributed to the new registration and excluded", join_missing(v));
    }

    // [11] WRONG PROCESS: an otherwise perfect chain under another PID.
    {
        const std::string t =
            ev("phx surf-evidence: pid=42 op=adopt conn=3 reg=7 epoch=1 capable=0") +
            "PHX-GATE-OPEN-MARKER\n" + chain(42, 3, 2, surf, 9) + chain(42, 3, 2, surf, 11);
        Verdict v = run(write_case("wrong-pid", t), producerReq(pid, surf));
        check(!v.proven, "a chain from another PID is not this producer's publish", verdict_line(v));
        check(v.other_pid >= 4, "wrong-pid: foreign lines are counted, not used", std::to_string(v.other_pid));
    }

    // [12] export-refused only: the old runbook's grep would match this prefix.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=%ld op=export-refused surface=%u plane=0 result=-1 status=6 reason=1 "
               "used=1 cap=1 conn=3 epoch=2", pid, surf) +
            chain(pid, 3, 2, surf, 9, 0, -1, 2, 3, false) + chain(pid, 3, 2, surf, 11, 0, -1, 2, 3, false);
        Verdict v = run(write_case("export-refused", t), producerReq(pid, surf));
        check(!v.proven && has_missing(v, "export"), "op=export-refused is not a successful EXPORT",
              join_missing(v));
        check(v.exports_refused >= 1, "export-refused is counted separately");
    }

    // [13] EXPORT after the ARM does not retrofit the generation.
    {
        std::string t = ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid);
        t += "PHX-GATE-OPEN-MARKER\n";
        t += ev("phx surf-evidence: pid=%ld op=arm surface=%u plane=0 seq=9 result=0 state=2 status=0 ack=9 "
                "conn=3 epoch=2", pid, surf);
        t += ev("phx surf-evidence: pid=%ld op=ready surface=%u plane=0 seq=9 result=0 state=2 status=0 conn=3 "
                "epoch=2", pid, surf);
        t += ev("phx surf-evidence: pid=%ld op=composite surface=%u plane=0 seq=9 result=0 state=3 status=0 "
                "conn=3 epoch=2", pid, surf);
        t += ev("phx surf-evidence: pid=%ld op=export surface=%u plane=0 fmt=1 640x360 pitch=2560 conn=3 epoch=2",
                pid, surf);
        t += chain(pid, 3, 2, surf, 11);
        Verdict v = run(write_case("export-late", t), producerReq(pid, surf));
        check(!v.proven && has_missing(v, "export"), "an EXPORT after the ARM cannot prove that generation",
              join_missing(v));
    }

    // [14] Late gate-off adopt (after the marker).
    {
        const std::string t =
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            chain(pid, 3, 2, surf, 9) + chain(pid, 3, 2, surf, 11);
        Verdict v = run(write_case("late-adopt", t), producerReq(pid, surf));
        check(!v.proven && v.adopt_late, "a gate-off adopt after the marker is late", verdict_line(v));
    }

    // [15] The gate was already open before the marker.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=1", pid) +
            "PHX-GATE-OPEN-MARKER\n" + chain(pid, 3, 2, surf, 9) + chain(pid, 3, 2, surf, 11);
        Verdict v = run(write_case("adopt-on-before", t), producerReq(pid, surf));
        check(!v.proven && v.adopt_on_before, "a capable=1 adopt before the marker means the gate was open",
              verdict_line(v));
    }

    // [16] WindowServer positive: one complete generation, adopt from outside the bounded window.
    {
        const std::string t =
            "2026-12-06 08:00:00.000000+0000  phx surf-evidence: pid=6931 op=adopt conn=3 reg=7 epoch=1 "
            "capable=0\n"
            "2026-12-06 09:00:10.000000+0000  phx surf-evidence: pid=6931 op=export surface=72 plane=0 fmt=1 "
            "2560x1600 pitch=10240 len=1 bo=5 conn=3 epoch=2\n"
            "2026-12-06 09:00:11.000000+0000  phx surf-evidence: pid=6931 op=arm surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 ack=31 conn=3 epoch=2\n"
            "2026-12-06 09:00:11.100000+0000  phx surf-evidence: pid=6931 op=ready surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 conn=3 epoch=2\n"
            "2026-12-06 09:00:11.200000+0000  phx surf-evidence: pid=6931 op=composite surface=72 plane=0 "
            "seq=31 result=0 state=3 status=0 conn=3 epoch=2\n";
        Request r = wsReq(6931);
        double eventTs = 0;
        check(parse_timestamp("2026-12-06 09:00:10.000000+0000", &eventTs),
              "fixture timestamp parses");
        r.have_window = true;
        r.since = eventTs - 1.0;
        r.until = eventTs + 10.0;
        r.allow_untimestamped = false;
        Verdict v = run(write_case("ws-positive", t), r);
        check(v.proven, "WindowServer: adopt outside the window, complete chain inside it",
              verdict_line(v));
    }

    // [17] WindowServer: probe publishes under another PID do not satisfy the WS pid.
    {
        const std::string t =
            ev("phx surf-evidence: pid=6931 op=adopt conn=3 reg=7 epoch=1 capable=0") +
            "2026-12-06 09:00:10.000000+0000  phx surf-evidence: pid=555 op=export surface=72 plane=0 fmt=1 "
            "640x360 pitch=2560 conn=3 epoch=2\n" +
            "2026-12-06 09:00:11.000000+0000  phx surf-evidence: pid=555 op=arm surface=72 plane=0 seq=9 "
            "result=0 state=2 status=0 ack=9 conn=3 epoch=2\n" +
            "2026-12-06 09:00:11.100000+0000  phx surf-evidence: pid=555 op=ready surface=72 plane=0 seq=9 "
            "result=0 state=2 status=0 conn=3 epoch=2\n" +
            "2026-12-06 09:00:11.200000+0000  phx surf-evidence: pid=555 op=composite surface=72 plane=0 "
            "seq=9 result=0 state=3 status=0 conn=3 epoch=2\n";
        Request r = wsReq(6931);
        r.have_window = true;
        r.since = 1700000000.0;
        r.until = 1900000000.0;
        r.allow_untimestamped = true;
        Verdict v = run(write_case("ws-probe-pid", t), r);
        check(!v.proven, "a probe PID's complete chain is not WindowServer publish evidence",
              verdict_line(v));
        check(v.other_pid >= 4, "ws-probe-pid: foreign PID lines are excluded", std::to_string(v.other_pid));
    }

    // [18] WindowServer: export-refused only.
    {
        const std::string t =
            ev("phx surf-evidence: pid=6931 op=adopt conn=3 reg=7 epoch=1 capable=0") +
            "2026-12-06 09:00:10.000000+0000  phx surf-evidence: pid=6931 op=export-refused surface=72 "
            "plane=0 result=-1 status=6 reason=1 used=1 cap=1 conn=3 epoch=2\n" +
            "2026-12-06 09:00:11.000000+0000  phx surf-evidence: pid=6931 op=arm surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 ack=31 conn=3 epoch=2\n" +
            "2026-12-06 09:00:11.100000+0000  phx surf-evidence: pid=6931 op=ready surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 conn=3 epoch=2\n" +
            "2026-12-06 09:00:11.200000+0000  phx surf-evidence: pid=6931 op=composite surface=72 plane=0 "
            "seq=31 result=0 state=3 status=0 conn=3 epoch=2\n";
        Request r = wsReq(6931);
        r.have_window = false;
        Verdict v = run(write_case("ws-export-refused", t), r);
        check(!v.proven && has_missing(v, "export"),
              "WindowServer export-refused is not a production publish", join_missing(v));
    }

    // [19] WindowServer registration supplied directly (no adopt line in the publish capture).
    {
        const std::string t =
            "2026-12-06 09:00:10.000000+0000  phx surf-evidence: pid=6931 op=export surface=72 plane=0 fmt=1 "
            "2560x1600 pitch=10240 len=1 bo=5 conn=3 epoch=2\n" +
            chain(6931, 3, 2, 72, 31);
        Request r = wsReq(6931);
        r.registration_given = true;
        r.reg_conn = 3;
        r.reg_reg = 7;
        r.reg_epoch = 1;
        r.have_window = false;
        Verdict v = run(write_case("ws-registration", t), r);
        check(!v.proven, "a supplied registration with no adopt line is insufficient attribution",
              verdict_line(v));
    }

    // [20] WindowServer: the surface with the complete chain is selected, another incomplete surface ignored.
    {
        std::string t = ev("phx surf-evidence: pid=6931 op=adopt conn=3 reg=7 epoch=1 capable=0");
        t += chain(6931, 3, 2, 72, 31);
        t += ev("phx surf-evidence: pid=6931 op=arm surface=90 plane=0 seq=41 result=0 state=2 status=0 ack=41 "
                "conn=3 epoch=2");
        Request r = wsReq(6931);
        r.min_generations = 1;
        Verdict v = run(write_case("ws-surface-select", t), r);
        check(v.proven && v.surface == 72, "the complete surface/plane is selected", verdict_line(v));
    }

    // [21] Timestamp window excludes the chain.
    {
        const std::string t =
            "2026-12-06 08:00:00.000000+0000  phx surf-evidence: pid=6931 op=adopt conn=3 reg=7 epoch=1 "
            "capable=0\n"
            "2026-12-06 08:00:10.000000+0000  phx surf-evidence: pid=6931 op=export surface=72 plane=0 fmt=1 "
            "2560x1600 pitch=10240 conn=3 epoch=2\n"
            "2026-12-06 08:00:11.000000+0000  phx surf-evidence: pid=6931 op=arm surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 ack=31 conn=3 epoch=2\n"
            "2026-12-06 08:00:11.100000+0000  phx surf-evidence: pid=6931 op=ready surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 conn=3 epoch=2\n"
            "2026-12-06 08:00:11.200000+0000  phx surf-evidence: pid=6931 op=composite surface=72 plane=0 "
            "seq=31 result=0 state=3 status=0 conn=3 epoch=2\n";
        Request r = wsReq(6931);
        double eventTs = 0;
        parse_timestamp("2026-12-06 08:00:11.000000+0000", &eventTs);
        r.have_window = true;
        r.since = eventTs + 60.0;
        r.until = eventTs + 120.0;
        r.allow_untimestamped = false;
        Verdict v = run(write_case("ws-window", t), r);
        check(!v.proven, "events outside the collection window are not this run", verdict_line(v));
    }

    // [22] Malformed arm (no ack) cannot be used.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=%ld op=export surface=%u plane=0 fmt=1 640x360 pitch=2560 conn=3 epoch=2",
               pid, surf) +
            ev("phx surf-evidence: pid=%ld op=arm surface=%u plane=0 seq=9 result=0 state=2 status=0 conn=3 "
               "epoch=2", pid, surf) +
            ev("phx surf-evidence: pid=%ld op=ready surface=%u plane=0 seq=9 result=0 state=2 status=0 conn=3 "
               "epoch=2", pid, surf) +
            ev("phx surf-evidence: pid=%ld op=composite surface=%u plane=0 seq=9 result=0 state=3 status=0 "
               "conn=3 epoch=2", pid, surf);
        Verdict v = run(write_case("malformed-arm", t), producerReq(pid, surf));
        check(!v.proven && v.malformed > 0, "an ARM without ack is malformed evidence", verdict_line(v));
    }

    // [23] Epoch older than the attributed adopt is stale evidence.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=9 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" + chain(pid, 3, 2, surf, 9) + chain(pid, 3, 2, surf, 11);
        Verdict v = run(write_case("stale-epoch", t), producerReq(pid, surf));
        check(!v.proven && v.stale_epoch > 0, "events older than the adopt epoch are not attributed",
              verdict_line(v));
    }

    // [24] A WS capture with timestamps but no window still matches the pid/surface chain.
    {
        const std::string t =
            "2026-12-06 09:00:00.000000+0000  phx surf-evidence: pid=6931 op=adopt conn=3 reg=7 epoch=1 "
            "capable=0\n"
            "2026-12-06 09:00:10.000000+0000  phx surf-evidence: pid=6931 op=export surface=72 plane=0 fmt=1 "
            "2560x1600 pitch=10240 conn=3 epoch=2\n" +
            chain(6931, 3, 2, 72, 31);
        Request r = wsReq(6931);
        Verdict v = run(write_case("ws-no-window", t), r);
        check(v.proven, "a complete WS chain is proven without a window (window is an extra constraint)",
              verdict_line(v));
    }


    // [25] A generation whose COMPOSITE carries a different epoch is not one ticket.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=%ld op=export surface=%u plane=0 fmt=1 640x360 pitch=2560 conn=3 epoch=2",
               pid, surf) +
            ev("phx surf-evidence: pid=%ld op=arm surface=%u plane=0 seq=41 result=0 state=2 status=0 ack=41 "
               "conn=3 epoch=2", pid, surf) +
            ev("phx surf-evidence: pid=%ld op=ready surface=%u plane=0 seq=41 result=0 state=2 status=0 conn=3 "
               "epoch=2", pid, surf) +
            ev("phx surf-evidence: pid=%ld op=composite surface=%u plane=0 seq=41 result=0 state=3 status=0 "
               "conn=3 epoch=3", pid, surf) +
            chain(pid, 3, 2, surf, 43);
        Verdict v = run(write_case("mixed-epoch", t), producerReq(pid, surf));
        check(!v.proven && v.epoch_conflicts == 1 && has_missing(v, "epoch"),
              "a COMPOSITE with a different epoch is rejected (per-ticket epoch)", verdict_line(v));
    }

    // [26] Two submits inside one producer boundary are one generation, whatever their seqs say.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n"
            "PHX-SUBMIT-BEGIN gen=1\n" + chain(pid, 3, 2, surf, 41) + chain(pid, 3, 2, surf, 43) +
            "PHX-SUBMIT-ACK gen=1 result=1\n";
        Request r = producerReq(pid, surf);
        r.require_boundaries = true;
        Verdict v = run(write_case("one-boundary-two-seqs", t), r);
        check(!v.proven && v.complete_generations == 0 && v.boundaries_present && v.boundary_errors == 1,
              "two publishes inside one submit..ACK boundary are ambiguous and lock nothing", verdict_line(v));
    }

    // [27] Two real boundaries, one complete chain each: proven, and the boundaries are required.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n"
            "PHX-SUBMIT-BEGIN gen=1\n" + chain(pid, 3, 2, surf, 41) + "PHX-SUBMIT-ACK gen=1 result=1\n"
            "PHX-SUBMIT-BEGIN gen=2\n" + chain(pid, 3, 2, surf, 43) + "PHX-SUBMIT-ACK gen=2 result=1\n";
        Request r = producerReq(pid, surf);
        r.require_boundaries = true;
        Verdict v = run(write_case("two-boundaries", t), r);
        check(v.proven && v.complete_generations == 2 && v.bounded_generations == 2,
              "two submit..ACK boundaries with one complete chain each are two generations", verdict_line(v));
    }

    // [28] A complete chain outside every boundary is not counted.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n"
            "PHX-SUBMIT-BEGIN gen=1\n" + chain(pid, 3, 2, surf, 41) + "PHX-SUBMIT-ACK gen=1 result=1\n" +
            chain(pid, 3, 2, surf, 43);
        Request r = producerReq(pid, surf);
        Verdict v = run(write_case("outside-boundary", t), r);
        check(!v.proven && v.complete_generations == 1,
              "a chain after the ACK is outside the generation boundary", verdict_line(v));
    }

    // [29] Boundaries cannot be waived when the caller requires them.
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n" + chain(pid, 3, 2, surf, 41) + chain(pid, 3, 2, surf, 43);
        Request r = producerReq(pid, surf);
        r.require_boundaries = true;
        Verdict v = run(write_case("no-boundaries-required", t), r);
        check(!v.proven && has_missing(v, "boundary"),
              "require_boundaries rejects a capture without submit..ACK markers", verdict_line(v));
    }

    // [30] The coordinator's exact positive fixture remains a pass without boundary markers.
    {
        const std::string t =
            "phx surf-evidence: pid=6461 op=adopt conn=14595 reg=3 epoch=4 capable=0\n"
            "PHX-GATE-OPEN-MARKER\n"
            "phx surf-evidence: pid=6461 op=export surface=28 plane=0 fmt=1 640x360 pitch=2560 len=921600 "
            "bo=2 conn=14595 epoch=5\n"
            "phx surf-evidence: pid=6461 op=arm surface=28 plane=0 seq=269094 result=0 state=2 status=0 "
            "ack=269094 conn=14595 epoch=5\n"
            "phx surf-evidence: pid=6461 op=ready surface=28 plane=0 seq=269094 result=0 state=2 status=0 "
            "conn=14595 epoch=5\n"
            "phx surf-evidence: pid=6461 op=composite surface=28 plane=0 seq=269094 result=0 state=3 status=0 "
            "conn=14595 epoch=5\n"
            "phx surf-evidence: pid=6461 op=arm surface=28 plane=0 seq=269097 result=0 state=2 status=0 "
            "ack=269097 conn=14595 epoch=5\n"
            "phx surf-evidence: pid=6461 op=ready surface=28 plane=0 seq=269097 result=0 state=2 status=0 "
            "conn=14595 epoch=5\n"
            "phx surf-evidence: pid=6461 op=composite surface=28 plane=0 seq=269097 result=0 state=3 status=0 "
            "conn=14595 epoch=5\n";
        Verdict v = run(write_case("coordinator-complete", t), producerReq(6461, 28));
        check(v.proven && v.complete_generations == 2, "the coordinator's complete fixture still passes",
              verdict_line(v));
    }

    // [31] The coordinator's mixed-epoch fixture is rejected only because of the epoch change.
    {
        std::string t =
            "phx surf-evidence: pid=6461 op=adopt conn=14595 reg=3 epoch=4 capable=0\n"
            "PHX-GATE-OPEN-MARKER\n"
            "phx surf-evidence: pid=6461 op=export surface=28 plane=0 fmt=1 640x360 pitch=2560 len=921600 "
            "bo=2 conn=14595 epoch=5\n";
        for (uint64_t seq : {269094ULL, 269097ULL}) {
            t += ev("phx surf-evidence: pid=6461 op=arm surface=28 plane=0 seq=%llu result=0 state=2 status=0 "
                    "ack=%llu conn=14595 epoch=5", (unsigned long long)seq, (unsigned long long)seq);
            t += ev("phx surf-evidence: pid=6461 op=ready surface=28 plane=0 seq=%llu result=0 state=2 status=0 "
                    "conn=14595 epoch=5", (unsigned long long)seq);
            t += ev("phx surf-evidence: pid=6461 op=composite surface=28 plane=0 seq=%llu result=0 state=3 "
                    "status=0 conn=14595 epoch=6", (unsigned long long)seq);
        }
        Verdict v = run(write_case("coordinator-mixed-epoch", t), producerReq(6461, 28));
        check(!v.proven && v.epoch_conflicts == 2,
              "the coordinator's mixed-epoch fixture is rejected", verdict_line(v));
    }

    // [32] The coordinator's failed-gen2 input: gen2's ACK is result=0, so only gen1 can be locked.
    {
        const std::string t =
            "phx surf-evidence: pid=6461 op=adopt conn=14595 reg=3 epoch=4 capable=0\n"
            "PHX-GATE-OPEN-MARKER\n"
            "phx surf-evidence: pid=6461 op=export surface=28 plane=0 fmt=1 640x360 pitch=2560 len=921600 "
            "bo=2 conn=14595 epoch=5\n"
            "PHX-SUBMIT-BEGIN gen=1\n" + chain(6461, 14595, 5, 28, 269094) + "PHX-SUBMIT-ACK gen=1 result=1\n"
            "PHX-SUBMIT-BEGIN gen=2\n" + chain(6461, 14595, 5, 28, 269097) + "PHX-SUBMIT-ACK gen=2 result=0\n";
        Request r = producerReq(6461, 28);
        r.require_boundaries = true;
        Verdict v = run(write_case("coordinator-failed-gen2", t), r);
        check(!v.proven && v.complete_generations == 1 && v.boundary_failed == 1 && v.boundary_errors == 0,
              "a failed ACK does not lock its generation (one bounded generation only)", verdict_line(v));
        check(has_missing(v, "generation2"), "failed-gen2 names the missing second generation", join_missing(v));
    }

    // [33] The coordinator's wrong-ack input: the second ACK names gen=1 while gen=2 is open.
    {
        const std::string t =
            "phx surf-evidence: pid=6461 op=adopt conn=14595 reg=3 epoch=4 capable=0\n"
            "PHX-GATE-OPEN-MARKER\n"
            "phx surf-evidence: pid=6461 op=export surface=28 plane=0 fmt=1 640x360 pitch=2560 len=921600 "
            "bo=2 conn=14595 epoch=5\n"
            "PHX-SUBMIT-BEGIN gen=1\n" + chain(6461, 14595, 5, 28, 269094) + "PHX-SUBMIT-ACK gen=1 result=1\n"
            "PHX-SUBMIT-BEGIN gen=2\n" + chain(6461, 14595, 5, 28, 269097) + "PHX-SUBMIT-ACK gen=1 result=1\n";
        Request r = producerReq(6461, 28);
        r.require_boundaries = true;
        Verdict v = run(write_case("coordinator-wrong-ack", t), r);
        check(!v.proven && v.boundary_errors == 1 && v.complete_generations == 1,
              "an ACK naming another generation breaks the sequential protocol", verdict_line(v));
        check(v.reason.find("sequential protocol") != std::string::npos,
              "wrong-ack reason names the protocol", v.reason);
    }

    // [34] Nested BEGIN, duplicate gen, missing ACK: each is a protocol error, not a generation.
    {
        const std::string base =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n";
        const std::string c41 = chain(pid, 3, 2, surf, 41), c43 = chain(pid, 3, 2, surf, 43);
        Request r = producerReq(pid, surf);
        r.require_boundaries = true;
        Verdict vn = run(write_case("nested-begin", base +
            "PHX-SUBMIT-BEGIN gen=1\nPHX-SUBMIT-BEGIN gen=2\n" + c43 +
            "PHX-SUBMIT-ACK gen=2 result=1\nPHX-SUBMIT-ACK gen=1 result=1\n"), r);
        check(!vn.proven && vn.boundary_errors == 2, "a nested BEGIN is rejected", verdict_line(vn));
        Verdict vd = run(write_case("duplicate-gen", base +
            "PHX-SUBMIT-BEGIN gen=1\n" + c41 + "PHX-SUBMIT-ACK gen=1 result=1\n"
            "PHX-SUBMIT-BEGIN gen=1\n" + c43 + "PHX-SUBMIT-ACK gen=1 result=1\n"), r);
        check(!vd.proven && vd.boundary_errors >= 1, "a duplicate generation number is rejected", verdict_line(vd));
        Verdict vm = run(write_case("missing-ack", base + "PHX-SUBMIT-BEGIN gen=1\n" + c41), r);
        check(!vm.proven && vm.boundary_errors == 1 && vm.complete_generations == 0,
              "a BEGIN with no ACK is rejected", verdict_line(vm));
    }

    // [35] WS: the EXPORT may sit before the measured window, but ARM/READY/COMPOSITE may not.
    {
        const std::string t =
            "2026-12-06 08:00:00.000000+0000  phx surf-evidence: pid=6931 op=adopt conn=3 reg=7 epoch=1 "
            "capable=0\n"
            "2026-12-06 09:00:05.000000+0000  phx surf-evidence: pid=6931 op=export surface=72 plane=0 fmt=1 "
            "2560x1600 pitch=10240 conn=3 epoch=2\n"
            "2026-12-06 09:00:11.000000+0000  phx surf-evidence: pid=6931 op=arm surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 ack=31 conn=3 epoch=2\n"
            "2026-12-06 09:00:11.100000+0000  phx surf-evidence: pid=6931 op=ready surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 conn=3 epoch=2\n"
            "2026-12-06 09:00:11.200000+0000  phx surf-evidence: pid=6931 op=composite surface=72 plane=0 "
            "seq=31 result=0 state=3 status=0 conn=3 epoch=2\n";
        Request r = wsReq(6931);
        double eventTs = 0;
        parse_timestamp("2026-12-06 09:00:11.000000+0000", &eventTs);
        r.have_window = true;
        r.since = eventTs - 0.5;
        r.until = eventTs + 1.0;
        r.allow_untimestamped = false;
        r.export_outside_window = true;
        r.registration_since = eventTs - 7200.0;
        Verdict v = run(write_case("ws-export-before-window", t), r);
        check(v.proven, "the matching EXPORT may predate the measured window; the publish ops stay inside",
              verdict_line(v));

        // A transition-only chain (all publish ops before the window) fails even with the export exemption.
        const std::string t2 =
            "2026-12-06 08:00:00.000000+0000  phx surf-evidence: pid=6931 op=adopt conn=3 reg=7 epoch=1 "
            "capable=0\n"
            "2026-12-06 08:59:50.000000+0000  phx surf-evidence: pid=6931 op=export surface=72 plane=0 fmt=1 "
            "2560x1600 pitch=10240 conn=3 epoch=2\n"
            "2026-12-06 08:59:51.000000+0000  phx surf-evidence: pid=6931 op=arm surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 ack=31 conn=3 epoch=2\n"
            "2026-12-06 08:59:51.100000+0000  phx surf-evidence: pid=6931 op=ready surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 conn=3 epoch=2\n"
            "2026-12-06 08:59:51.200000+0000  phx surf-evidence: pid=6931 op=composite surface=72 plane=0 "
            "seq=31 result=0 state=3 status=0 conn=3 epoch=2\n";
        Verdict vt = run(write_case("ws-transition-only", t2), r);
        check(!vt.proven, "a transition-only publish is outside the measured window and cannot pass",
              verdict_line(vt));

        // A stale registration from before this WindowServer lifetime is not selectable.
        Request rs = r;
        rs.registration_since = eventTs - 1.0;   // both the old adopt and the chain are before this
        Verdict vr = run(write_case("ws-stale-registration", t), rs);
        check(!vr.proven, "an adopt from before the WindowServer lifetime is filtered out", verdict_line(vr));
    }

    // [36] WS: only the latest surviving registration may own a chain.  A previous connection's adopt in the
    // same WS lifetime cannot lend attribution to a chain published now, even though it is inside the window.
    {
        const std::string t =
            "2026-12-06 08:00:00.000000+0000  phx surf-evidence: pid=6931 op=adopt conn=5 reg=2 epoch=1 "
            "capable=0\n"
            "2026-12-06 08:30:00.000000+0000  phx surf-evidence: pid=6931 op=adopt conn=3 reg=7 epoch=1 "
            "capable=0\n"
            "2026-12-06 09:00:05.000000+0000  phx surf-evidence: pid=6931 op=export surface=72 plane=0 fmt=1 "
            "2560x1600 pitch=10240 conn=5 epoch=2\n"
            "2026-12-06 09:00:11.000000+0000  phx surf-evidence: pid=6931 op=arm surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 ack=31 conn=5 epoch=2\n"
            "2026-12-06 09:00:11.100000+0000  phx surf-evidence: pid=6931 op=ready surface=72 plane=0 seq=31 "
            "result=0 state=2 status=0 conn=5 epoch=2\n"
            "2026-12-06 09:00:11.200000+0000  phx surf-evidence: pid=6931 op=composite surface=72 plane=0 "
            "seq=31 result=0 state=3 status=0 conn=5 epoch=2\n";
        Request r = wsReq(6931);
        double eventTs = 0;
        parse_timestamp("2026-12-06 09:00:11.000000+0000", &eventTs);
        r.have_window = true;
        r.since = eventTs - 0.5;
        r.until = eventTs + 1.0;
        r.allow_untimestamped = false;
        r.export_outside_window = true;
        r.registration_since = eventTs - 7200.0;
        Verdict v = run(write_case("ws-old-conn-chain", t), r);
        // Without the latest-only rule the older conn=5 adopt would attribute the chain: this is exactly the
        // leniency the live entry must not have.
        Request rl = r;
        rl.registration_latest_only = true;
        Verdict vl = run(write_case("ws-old-conn-chain-latest", t), rl);
        check(v.proven, "without the latest-only rule the older connection would own the chain (the leniency)",
              verdict_line(v));
        check(!vl.proven, "the previous connection's adopt cannot own a chain published under the current one",
              verdict_line(vl));
        check(vl.complete_generations == 0 && !vl.missing.empty(),
              "the chain under the stale connection is reported as missing evidence, not silently accepted",
              verdict_line(vl));
    }

    // [37] e779 replay: three gate-off adopts (two closed during device setup) and no publish evidence.  The
    // failure must name the LAST, still-live registration, not the first (already cleared) one, and must not print
    // `missing=boundary` while `boundaries=present` and no chain exists at all.
    {
        const std::string t =
            ev("phx surf-share: provider registered with RADV") +
            ev("phx surf-evidence: pid=%ld op=adopt conn=11275 reg=1 epoch=1 capable=0", pid) +
            ev("phx surf-share: connection registration cleared before close") +
            ev("phx surf-evidence: pid=%ld op=adopt conn=16179 reg=2 epoch=3 capable=0", pid) +
            ev("phx surf-share: connection registration cleared before close") +
            ev("phx surf-evidence: pid=%ld op=adopt conn=11779 reg=3 epoch=5 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n"
            "PHX-SUBMIT-BEGIN gen=1\nPHX-SUBMIT-ACK gen=1 result=1\n"
            "PHX-SUBMIT-BEGIN gen=2\nPHX-SUBMIT-ACK gen=2 result=1\n";
        Request r = producerReq(pid, surf);
        r.require_boundaries = true;
        Verdict v = run(write_case("e779-no-publish", t), r);
        check(!v.proven, "e779 replay: no publish chain is not proven", verdict_line(v));
        check(v.conn == 11779 && v.reg == 3 && v.adopt_epoch == 5,
              "e779 replay: the failure names the LAST live registration, not the first (e779 printed 11275/reg1)",
              verdict_line(v));
        check(v.boundaries_present && !has_missing(v, "boundary"),
              "boundaries present with no chain never prints missing=boundary", join_missing(v));
        check(has_missing(v, "export") && has_missing(v, "arm") && has_missing(v, "ready") &&
                  has_missing(v, "composite"),
              "the absent pieces are named individually", join_missing(v));
    }

    // [38] A complete chain that lies outside every BEGIN/ACK interval is `unbounded-generation`, a distinct fact
    // from a missing/invalid marker pair (which stays `boundary`).
    {
        const std::string t =
            ev("phx surf-evidence: pid=%ld op=adopt conn=3 reg=7 epoch=1 capable=0", pid) +
            "PHX-GATE-OPEN-MARKER\n"
            "PHX-SUBMIT-BEGIN gen=1\nPHX-SUBMIT-ACK gen=1 result=1\n" + chain(pid, 3, 2, surf, 41) +
            chain(pid, 3, 2, surf, 43);
        Request r = producerReq(pid, surf);
        r.require_boundaries = true;
        Verdict v = run(write_case("unbounded-generation", t), r);
        check(!v.proven && v.complete_generations == 0 && has_missing(v, "unbounded-generation") &&
                  !has_missing(v, "boundary"),
              "a complete chain outside every interval is unbounded, not a missing marker", verdict_line(v));
    }

    // [39] The readiness decision that keeps the gate closed until the plugin's own retry deadline has passed.  It
    // is the same header the live probe compiles; no sleep and no extra connection are involved.  Strictness is the
    // point: only a gate-off failed handshake or a rate-limit deferred by the SAME locked lifetime, with a present
    // non-zero deadline and an event after that adopt, may pass.
    {
        auto warm = [&](const std::string &text, uint64_t now_ns) {
            const std::string p = write_case("warm", text);
            std::vector<Line> lines;
            std::string err;
            parse_file(p.c_str(), &lines, &err, nullptr);
            const phxwarm::Adopt a = phxwarm::select_adopt(lines, pid);
            return phxwarm::decide(lines, pid, a.conn, a.reg, a.epoch, a.order, now_ns);
        };
        auto adopt_of = [&](const std::string &text) {
            const std::string p = write_case("warm-adopt", text);
            std::vector<Line> lines;
            std::string err;
            parse_file(p.c_str(), &lines, &err, nullptr);
            return phxwarm::select_adopt(lines, pid);
        };
        const std::string adopt =
            ev("phx surf-evidence: pid=%ld op=adopt conn=11779 reg=3 epoch=5 capable=0", pid);
        const std::string attempt =
            ev("phx surf-evidence: pid=%ld op=on-attempt result=0 reason=gate-off conn=11779 reg=3 epoch=5 "
               "retry_after_ns=1000000000", pid);
        check(warm(adopt, 0).action == phxwarm::Action::NoEvidence,
              "warmup: an adopt alone is not capability-attempt evidence");
        {
            auto d = warm(adopt + attempt, 469ull * 1000000ull);
            check(d.action == phxwarm::Action::Wait && d.deadline_ns == 1000000000ull,
                  "warmup: at e779's 469 ms the next bind is still throttled", phxwarm::token(d));
        }
        check(warm(adopt + attempt, 1000000000ull).action == phxwarm::Action::Ready,
              "warmup: the recorded deadline is a fresh attempt");
        check(warm(adopt + attempt, 999999999ull).action == phxwarm::Action::Wait,
              "warmup: one nanosecond before the deadline is still Wait");
        {
            const std::string deferred =
                ev("phx surf-evidence: pid=%ld op=on-deferred reason=rate-limit retry_after_ns=1000000000 "
                   "conn=11779 reg=3 epoch=5", pid);
            auto d = warm(adopt + attempt + deferred, 999999999ull);
            check(d.action == phxwarm::Action::Wait && d.reason == "rate-limit",
                  "warmup: a deferred line names rate-limit and the same deadline", phxwarm::token(d));
            check(warm(adopt + attempt + deferred, 1000000000ull).action == phxwarm::Action::Ready,
                  "warmup: the same rate-limit line is Ready exactly at the deadline");
        }
        {
            const std::string cap =
                ev("phx surf-evidence: pid=%ld op=on-capable result=1 conn=11779 reg=3 epoch=6 "
                   "retry_after_ns=2000000000", pid);
            check(warm(adopt + cap, 1000000000ull).action == phxwarm::Action::AlreadyCapable,
                  "warmup: a capable plugin while the gate reads 0 is reported, not silently accepted");
        }
        {
            const std::string other =
                ev("phx surf-evidence: pid=%ld op=on-attempt result=0 reason=gate-off conn=11275 reg=1 epoch=1 "
                   "retry_after_ns=1000000000", pid);
            auto d = warm(adopt + other, 0);
            check(d.action == phxwarm::Action::Inconsistent && d.reason == "foreign-conn",
                  "warmup: an attempt on another connection is a conflict, never used", d.reason);
        }
        {
            const std::string older =
                ev("phx surf-evidence: pid=%ld op=on-attempt result=0 reason=gate-off conn=11779 reg=3 epoch=3 "
                   "retry_after_ns=1000000000", pid);
            auto d = warm(adopt + older, 0);
            check(d.action == phxwarm::Action::Inconsistent && d.reason == "stale-epoch",
                  "warmup: an attempt from an older epoch is not evidence for this lifetime", d.reason);
        }
        {
            const std::string foreign =
                ev("phx surf-evidence: pid=%ld op=on-attempt result=0 reason=gate-off conn=11779 reg=99 epoch=5 "
                   "retry_after_ns=1", pid);
            auto d = warm(adopt + foreign, 100);
            check(d.action == phxwarm::Action::Inconsistent && d.reason == "foreign-reg",
                  "warmup: a sample naming another registration is refused", d.reason);
        }
        {
            const std::string noc =
                ev("phx surf-evidence: pid=%ld op=on-deferred reason=no-client retry_after_ns=0 conn=0 epoch=5",
                   pid);
            auto d = warm(adopt + noc, 100);
            check(d.action == phxwarm::Action::Inconsistent && d.reason == "no-client",
                  "warmup: no-client is a refusal, never an unobserved deadline", d.reason);
        }
        {
            const std::string changed =
                ev("phx surf-evidence: pid=%ld op=on-attempt result=0 reason=registration-changed conn=11779 "
                   "reg=3 epoch=5 retry_after_ns=1", pid);
            auto d = warm(adopt + changed, 100);
            check(d.action == phxwarm::Action::Inconsistent && d.reason == "registration-changed",
                  "warmup: registration-changed is a refusal, never Ready", d.reason);
        }
        {
            const std::string notlive =
                ev("phx surf-evidence: pid=%ld op=on-attempt result=0 reason=not-live conn=11779 reg=3 epoch=5 "
                   "retry_after_ns=1", pid);
            auto d = warm(adopt + notlive, 100);
            check(d.action == phxwarm::Action::Inconsistent && d.reason == "not-live",
                  "warmup: not-live is a refusal, never Ready", d.reason);
        }
        {
            const std::string nodeadline =
                ev("phx surf-evidence: pid=%ld op=on-attempt result=0 reason=gate-off conn=11779 reg=3 epoch=5",
                   pid);
            auto d = warm(adopt + nodeadline, 100);
            check(d.action == phxwarm::Action::Inconsistent && d.reason == "missing-deadline",
                  "warmup: an absent deadline is unobserved, not implicitly due", d.reason);
            const std::string zerodeadline =
                ev("phx surf-evidence: pid=%ld op=on-attempt result=0 reason=gate-off conn=11779 reg=3 epoch=5 "
                   "retry_after_ns=0", pid);
            auto z = warm(adopt + zerodeadline, 100);
            check(z.action == phxwarm::Action::Inconsistent && z.reason == "missing-deadline",
                  "warmup: a zero deadline is unobserved, not implicitly due", z.reason);
        }
        {
            // A sample that predates the adopt belongs to an earlier lifetime (or setup noise): never Ready.
            auto d = warm(attempt + adopt, 2000000000ull);
            check(d.action == phxwarm::Action::Inconsistent && d.reason == "stale-lifetime",
                  "warmup: a pre-adopt sample cannot decide for this lifetime", d.reason);
        }
        {
            // A legitimate clear between lifetimes makes the last adopt inactive; the entry must re-select or refuse.
            const std::string clear = "phx surf-share: connection registration cleared before close\n";
            check(!adopt_of(adopt + attempt + clear).active,
                  "warmup: a clear after the last adopt leaves no active registration");
            check(adopt_of(adopt + clear + adopt).active,
                  "warmup: a fresh adopt after a clear is the active registration again");
        }
        {
            // Late old sample: a delayed line from lifetime A lands AFTER lifetime B's adopt.  It cannot decide for
            // B, and it must not mask B's own valid sample either.
            const std::string adoptB =
                ev("phx surf-evidence: pid=%ld op=adopt conn=16179 reg=4 epoch=7 capable=0", pid);
            const std::string clear = "phx surf-share: connection registration cleared before close\n";
            const std::string sampleB =
                ev("phx surf-evidence: pid=%ld op=on-attempt result=0 reason=gate-off conn=16179 reg=4 epoch=7 "
                   "retry_after_ns=1", pid);
            const std::string lateA =
                ev("phx surf-evidence: pid=%ld op=on-attempt result=0 reason=gate-off conn=11779 reg=3 epoch=5 "
                   "retry_after_ns=1", pid);
            auto d = warm(adopt + attempt + clear + adoptB + lateA, 100);
            check(d.action == phxwarm::Action::Inconsistent,
                  "warmup: a late old-lifetime sample cannot pass for the new lifetime", d.reason);
            auto ok = warm(adopt + attempt + clear + adoptB + sampleB + lateA, 100);
            check(ok.action == phxwarm::Action::Ready && ok.conn == 16179 && ok.reg == 4,
                  "warmup: the new lifetime's own sample decides; the late old sample is ignored",
                  phxwarm::token(ok));
            check(adopt_of(adopt + clear + adoptB + lateA).conn == 16179,
                  "warmup: the late old sample does not change the selected adopt");
        }
    }

    // [40] e791's REAL failure trace (pid 3728, surface 48, conn 15619 reg 3): the only EXPORT is reused by
    // both generations, both chains are complete, but BEGIN gen=1 was emitted AFTER gen1's publish evidence.
    // The verdict must name the unbounded FIRST generation and must not blame a missing EXPORT on generation 2.
    {
        const std::string t =
            ev("phx surf-evidence: pid=3728 op=adopt conn=15619 reg=3 epoch=5 capable=0") +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=3728 op=export surface=48 plane=0 fmt=1 640x360 pitch=2560 len=921600 "
               "bo=13 conn=15619 epoch=6") +
            ev("phx surf-evidence: pid=3728 op=arm surface=48 plane=0 seq=22825 result=0 state=2 status=0 "
               "ack=22825 conn=15619 epoch=6") +
            ev("phx surf-evidence: pid=3728 op=ready surface=48 plane=0 seq=22825 result=0 state=2 status=0 "
               "conn=15619 epoch=6") +
            ev("phx surf-evidence: pid=3728 op=composite surface=48 plane=0 seq=22825 result=0 state=3 status=0 "
               "conn=15619 epoch=6") +
            "PHX-SUBMIT-BEGIN gen=1\nPHX-SUBMIT-ACK gen=1 result=1\nPHX-SUBMIT-BEGIN gen=2\n" +
            ev("phx surf-evidence: pid=3728 op=arm surface=48 plane=0 seq=22829 result=0 state=2 status=0 "
               "ack=22829 conn=15619 epoch=6") +
            ev("phx surf-evidence: pid=3728 op=ready surface=48 plane=0 seq=22829 result=0 state=2 status=0 "
               "conn=15619 epoch=6") +
            ev("phx surf-evidence: pid=3728 op=composite surface=48 plane=0 seq=22829 result=0 state=3 status=0 "
               "conn=15619 epoch=6") +
            "PHX-SUBMIT-ACK gen=2 result=1\n";
        Request r = producerReq(3728, 48);
        r.require_boundaries = true;
        Verdict v = run(write_case("e791-real-failure", t), r);
        check(!v.proven && v.complete_generations == 1 && v.bounded_generations == 1,
              "e791 real failure: both chains are complete, but only the bounded one counts", verdict_line(v));
        check(has_missing(v, "unbounded-generation") && has_missing(v, "unbounded-generation1"),
              "e791 real failure: the unbounded FIRST generation is named", join_missing(v));
        check(v.reason.find("generation 1 is complete but outside") != std::string::npos &&
                  v.reason.find("not a missing EXPORT") != std::string::npos,
              "e791 real failure: the reason says the marker, not generation 2's EXPORT, is the defect", v.reason);
        check(v.reason.find("incomplete publish") == std::string::npos,
              "e791 real failure: it is not reported as a generic incomplete publish", v.reason);
    }

    // [41] THE ONLY-MARKER-MOVED CONTROL: identical capture, BEGIN gen=1 relocated to before ARM 22825.  The
    // single EXPORT is reused by both same-registration/same-epoch/same-surface/plane generations.
    {
        const std::string t =
            ev("phx surf-evidence: pid=3728 op=adopt conn=15619 reg=3 epoch=5 capable=0") +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=3728 op=export surface=48 plane=0 fmt=1 640x360 pitch=2560 len=921600 "
               "bo=13 conn=15619 epoch=6") +
            "PHX-SUBMIT-BEGIN gen=1\n" +
            ev("phx surf-evidence: pid=3728 op=arm surface=48 plane=0 seq=22825 result=0 state=2 status=0 "
               "ack=22825 conn=15619 epoch=6") +
            ev("phx surf-evidence: pid=3728 op=ready surface=48 plane=0 seq=22825 result=0 state=2 status=0 "
               "conn=15619 epoch=6") +
            ev("phx surf-evidence: pid=3728 op=composite surface=48 plane=0 seq=22825 result=0 state=3 status=0 "
               "conn=15619 epoch=6") +
            "PHX-SUBMIT-ACK gen=1 result=1\nPHX-SUBMIT-BEGIN gen=2\n" +
            ev("phx surf-evidence: pid=3728 op=arm surface=48 plane=0 seq=22829 result=0 state=2 status=0 "
               "ack=22829 conn=15619 epoch=6") +
            ev("phx surf-evidence: pid=3728 op=ready surface=48 plane=0 seq=22829 result=0 state=2 status=0 "
               "conn=15619 epoch=6") +
            ev("phx surf-evidence: pid=3728 op=composite surface=48 plane=0 seq=22829 result=0 state=3 status=0 "
               "conn=15619 epoch=6") +
            "PHX-SUBMIT-ACK gen=2 result=1\n";
        Request r = producerReq(3728, 48);
        r.require_boundaries = true;
        Verdict v = run(write_case("e791-marker-moved", t), r);
        check(v.proven && v.complete_generations == 2 && v.bounded_generations == 2,
              "one EXPORT + two same-epoch generations pass once each is bracketed", verdict_line(v));
    }

    // [42] A genuinely DROPPED generation: gen1 is bounded and complete, gen2 never appears.  This is the case
    // the old diagnostic text described; it must stay distinct from the marker-placement defect above.
    {
        const std::string t =
            ev("phx surf-evidence: pid=3728 op=adopt conn=15619 reg=3 epoch=5 capable=0") +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=3728 op=export surface=48 plane=0 fmt=1 640x360 pitch=2560 len=921600 "
               "bo=13 conn=15619 epoch=6") +
            "PHX-SUBMIT-BEGIN gen=1\n" + chain(3728, 15619, 6, 48, 22825) + "PHX-SUBMIT-ACK gen=1 result=1\n";
        Request r = producerReq(3728, 48);
        r.require_boundaries = true;
        Verdict v = run(write_case("e791-dropped-gen2", t), r);
        check(!v.proven && has_missing(v, "generation2") && !has_missing(v, "unbounded-generation1"),
              "a dropped generation is named as generation2, not as an unbounded gen1", join_missing(v));
        check(v.reason.find("incomplete publish") != std::string::npos,
              "a dropped generation keeps the incomplete-publish reason", v.reason);
    }

    // [43] WRONG ACK: gen2's ACK names gen=1.  The sequential protocol must reject it as a boundary error.
    {
        const std::string t =
            ev("phx surf-evidence: pid=3728 op=adopt conn=15619 reg=3 epoch=5 capable=0") +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=3728 op=export surface=48 plane=0 fmt=1 640x360 pitch=2560 len=921600 "
               "bo=13 conn=15619 epoch=6") +
            "PHX-SUBMIT-BEGIN gen=1\n" + chain(3728, 15619, 6, 48, 22825) + "PHX-SUBMIT-ACK gen=1 result=1\n"
            "PHX-SUBMIT-BEGIN gen=2\n" + chain(3728, 15619, 6, 48, 22829) + "PHX-SUBMIT-ACK gen=1 result=1\n";
        Request r = producerReq(3728, 48);
        r.require_boundaries = true;
        Verdict v = run(write_case("e791-wrong-ack", t), r);
        check(!v.proven && v.boundary_errors >= 1 && v.complete_generations == 1,
              "a wrong generation number in the ACK breaks the protocol", verdict_line(v));
    }

    // [44] FAILED CONSUMER ACK for gen2: the interval closes with result=0.  It must not be a publish, and the
    // reason must say the submission failed rather than implying an EXPORT is missing.
    {
        const std::string t =
            ev("phx surf-evidence: pid=3728 op=adopt conn=15619 reg=3 epoch=5 capable=0") +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=3728 op=export surface=48 plane=0 fmt=1 640x360 pitch=2560 len=921600 "
               "bo=13 conn=15619 epoch=6") +
            "PHX-SUBMIT-BEGIN gen=1\n" + chain(3728, 15619, 6, 48, 22825) + "PHX-SUBMIT-ACK gen=1 result=1\n"
            "PHX-SUBMIT-BEGIN gen=2\n" + chain(3728, 15619, 6, 48, 22829) + "PHX-SUBMIT-ACK gen=2 result=0\n";
        Request r = producerReq(3728, 48);
        r.require_boundaries = true;
        Verdict v = run(write_case("e791-failed-ack2", t), r);
        check(!v.proven && v.boundary_failed == 1 && v.complete_generations == 1,
              "a result=0 ACK does not lock the generation", verdict_line(v));
        check(has_missing(v, "unbounded-generation2") &&
                  v.reason.find("failed submission is not a publish") != std::string::npos &&
                  v.reason.find("not a missing EXPORT") == std::string::npos,
              "a failed ACK names gen2 and the failed submission, not a missing EXPORT", v.reason);
    }

    // [45] CROSS-EPOCH EXPORT REUSE is refused.  An epoch bump invalidates every previously issued cookie
    // (PhxSurfaceShare::invalidate), so an EXPORT at epoch 2 cannot prove a generation at epoch 3.
    {
        const std::string t =
            ev("phx surf-evidence: pid=41 op=adopt conn=3 reg=7 epoch=1 capable=0") +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=41 op=export surface=72 plane=0 fmt=1 640x360 pitch=2560 len=921600 "
               "bo=5 conn=3 epoch=2") +
            "PHX-SUBMIT-BEGIN gen=1\n" + chain(41, 3, 2, 72, 41, 0, -1, 2, 3, false) +
            "PHX-SUBMIT-ACK gen=1 result=1\n"
            "PHX-SUBMIT-BEGIN gen=2\n" + chain(41, 3, 3, 72, 43, 0, -1, 2, 3, false) +
            "PHX-SUBMIT-ACK gen=2 result=1\n";
        Request r = producerReq(41, 72);
        r.require_boundaries = true;
        Verdict v = run(write_case("cross-epoch-export", t), r);
        check(!v.proven && v.export_epoch_mismatches == 1 && has_missing(v, "export-epoch"),
              "an EXPORT from another epoch cannot be reused (counterexample)", verdict_line(v));
        check(v.reason.find("epoch bump invalidates") != std::string::npos,
              "cross-epoch reuse names the invalidated cookie epoch", v.reason);
    }

    // [46] THE ONE-EXPORT TWO-GENERATION POSITIVE: one export is reused by two generations of the SAME epoch.
    // This is the reuse scope the marker fix depends on; no second EXPORT is required or synthesized.
    {
        const std::string t =
            ev("phx surf-evidence: pid=41 op=adopt conn=3 reg=7 epoch=1 capable=0") +
            "PHX-GATE-OPEN-MARKER\n" +
            ev("phx surf-evidence: pid=41 op=export surface=72 plane=0 fmt=1 640x360 pitch=2560 len=921600 "
               "bo=5 conn=3 epoch=2") +
            "PHX-SUBMIT-BEGIN gen=1\n" + chain(41, 3, 2, 72, 41, 0, -1, 2, 3, false) +
            "PHX-SUBMIT-ACK gen=1 result=1\n"
            "PHX-SUBMIT-BEGIN gen=2\n" + chain(41, 3, 2, 72, 43, 0, -1, 2, 3, false) +
            "PHX-SUBMIT-ACK gen=2 result=1\n";
        Request r = producerReq(41, 72);
        r.require_boundaries = true;
        Verdict v = run(write_case("one-export-two-gens", t), r);
        check(v.proven && v.complete_generations == 2 && v.bounded_generations == 2 &&
                  v.export_epoch_mismatches == 0,
              "one same-epoch EXPORT is legitimately reused by two bracketed generations", verdict_line(v));
    }

    printf("\nphx_publish_evidence: %d passed, %d failed\n", gPass, gFail);
    return gFail ? 1 : 0;
}
