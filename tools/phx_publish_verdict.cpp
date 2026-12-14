// CLI wrapper over tools/phx_publish_evidence.h.  The WindowServer runbook calls THIS binary; the two-phase
// producer calls the same header directly, so the two stages cannot disagree about what a publish is.
//
//   phx_publish_verdict --mode ws --pid <WindowServer pid> --log <bounded capture> \
//       [--registration-log <earlier capture with the adopt>] [--registration conn=3,reg=7,epoch=1] \
//       [--surface any|N] [--plane 0] [--min-generations 1] [--since EPOCH] [--until EPOCH] \
//       [--last-seconds N] [--require-marker]
//
// Exit 0: complete publish chain proven.  1: not proven (reason on stdout).  2: usage / unreadable capture.
#include "phx_publish_evidence.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace phxev;

static void usage(const char *argv0) {
    fprintf(stderr,
            "usage: %s --pid PID --log PATH [--mode ws|producer] [--surface any|N] [--plane N]\n"
            "          [--min-generations N] [--registration-log PATH] [--registration conn=N,reg=N,epoch=N]\n"
            "          [--since EPOCH] [--until EPOCH] [--last-seconds N] [--require-marker] [--require-boundaries]\n"
            "          [--allow-export-outside-window] [--registration-since EPOCH] [--registration-latest]\n",
            argv0);
}

int main(int argc, char **argv) {
    Request req;
    req.mode = Request::WindowServer;
    req.surface_any = true;
    req.min_generations = 1;
    req.require_marker = false;
    req.require_gate_off_adopt = false;
    req.registration_outside_window = true;
    req.allow_untimestamped = true;
    const char *logPath = nullptr;
    const char *regLog = nullptr;
    bool haveSince = false, haveUntil = false, lastSeconds = false;
    double lastSecondsValue = 0;

    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        auto next = [&](const char *what) -> const char * {
            if (i + 1 >= argc) {
                fprintf(stderr, "%s needs a value\n", what);
                exit(2);
            }
            return argv[++i];
        };
        if (!strcmp(a, "--pid")) {
            req.pid = atol(next(a));
        } else if (!strcmp(a, "--log")) {
            logPath = next(a);
        } else if (!strcmp(a, "--registration-log")) {
            regLog = next(a);
        } else if (!strcmp(a, "--mode")) {
            const char *m = next(a);
            if (!strcmp(m, "producer")) {
                req.mode = Request::Producer;
                req.surface_any = false;
                req.min_generations = 2;
                req.require_marker = true;
                req.require_gate_off_adopt = true;
                req.registration_outside_window = false;
            } else if (!strcmp(m, "ws")) {
                req.mode = Request::WindowServer;
            } else {
                fprintf(stderr, "bad --mode %s (want producer|ws)\n", m);
                return 2;
            }
        } else if (!strcmp(a, "--surface")) {
            const char *s = next(a);
            if (!strcmp(s, "any")) {
                req.surface_any = true;
            } else {
                unsigned w = 0;
                if (sscanf(s, "%u", &w) != 1) {
                    fprintf(stderr, "bad --surface %s\n", s);
                    return 2;
                }
                req.surface = w;
                req.surface_any = false;
            }
        } else if (!strcmp(a, "--plane")) {
            req.plane = (uint32_t)strtoul(next(a), nullptr, 10);
            if (!req.surface_any) req.surface_any = false;
        } else if (!strcmp(a, "--min-generations")) {
            req.min_generations = (unsigned)strtoul(next(a), nullptr, 10);
            if (req.min_generations == 0) req.min_generations = 1;
        } else if (!strcmp(a, "--since")) {
            req.since = strtod(next(a), nullptr);
            haveSince = true;
        } else if (!strcmp(a, "--until")) {
            req.until = strtod(next(a), nullptr);
            haveUntil = true;
        } else if (!strcmp(a, "--last-seconds")) {
            lastSecondsValue = strtod(next(a), nullptr);
            lastSeconds = true;
        } else if (!strcmp(a, "--require-marker")) {
            req.require_marker = true;
        } else if (!strcmp(a, "--require-boundaries")) {
            req.require_boundaries = true;
        } else if (!strcmp(a, "--require-untimestamped")) {
            req.allow_untimestamped = true;
        } else if (!strcmp(a, "--no-untimestamped")) {
            req.allow_untimestamped = false;
        } else if (!strcmp(a, "--allow-export-outside-window")) {
            req.export_outside_window = true;
        } else if (!strcmp(a, "--registration-since")) {
            req.registration_since = strtod(next(a), nullptr);
        } else if (!strcmp(a, "--registration-latest")) {
            req.registration_latest_only = true;
        } else if (!strcmp(a, "--registration")) {
            const char *s = next(a);
            unsigned long long c = 0, r = 0, e = 0;
            if (sscanf(s, "conn=%llu,reg=%llu,epoch=%llu", &c, &r, &e) != 3) {
                fprintf(stderr, "bad --registration %s (want conn=N,reg=N,epoch=N)\n", s);
                return 2;
            }
            req.registration_given = true;
            req.reg_conn = c;
            req.reg_reg = r;
            req.reg_epoch = e;
        } else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown argument %s\n", a);
            return 2;
        }
    }
    if (req.pid <= 1 || !logPath) {
        usage(argv[0]);
        return 2;
    }
    if (haveSince || haveUntil) {
        if (!haveSince || !haveUntil) {
            fprintf(stderr, "--since and --until must be given together\n");
            return 2;
        }
        req.have_window = true;
        if (req.mode == Request::WindowServer) req.allow_untimestamped = false;
    }

    std::vector<Line> lines;
    std::string err;
    size_t malformed = 0;
    if (!parse_file(logPath, &lines, &err, &malformed)) {
        printf("VERDICT proven=0 reason=\"%s\"\n", err.c_str());
        return 2;
    }
    if (regLog) {
        std::vector<Line> regLines;
        std::string regErr;
        if (!parse_file(regLog, &regLines, &regErr, nullptr)) {
            printf("VERDICT proven=0 reason=\"registration log: %s\"\n", regErr.c_str());
            return 2;
        }
        // Only adopts from the registration source are merged, and they are ordered before the publish capture.
        std::vector<Line> merged;
        for (const Line &L : regLines)
            if (L.kind == Kind::Adopt && L.pid == req.pid) merged.push_back(L);
        for (Line L : lines) {
            L.order += merged.size() + 1;
            merged.push_back(L);
        }
        lines.swap(merged);
    }
    if (lastSeconds) {
        double maxTs = 0;
        bool any = false;
        for (const Line &L : lines)
            if (L.has_ts) {
                maxTs = any ? std::max(maxTs, L.ts) : L.ts;
                any = true;
            }
        if (any) {
            req.have_window = true;
            req.until = maxTs;
            req.since = maxTs - lastSecondsValue;
            if (req.mode == Request::WindowServer) req.allow_untimestamped = false;
        }
    }

    const Verdict v = adjudicate(lines, req);
    printf("VERDICT %s\n", verdict_line(v).c_str());
    return v.proven ? 0 : 1;
}
