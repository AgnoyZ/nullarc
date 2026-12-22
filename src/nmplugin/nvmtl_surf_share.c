//
//  nvmtl_surf_share.c — the plugin's selector-23 glue (see nvmtl_surf_share.h).
//
// This file does two things and nothing else:
//   1. EXPORT a plane once, so the kernel's registry has the canonical backing the display path will reference.
//   2. ARM a produced version with the ticket this process's RADV submit really returned.
// It never writes pixels, never chooses a layout, and never retries a refusal. The shared Bo handle is owned here
// and released here (RELEASE, not BOFREE) or by the kernel at connection close.
//
// CONNECTION: selector 23 binds a ticket to the connection that submitted it, and an ARM naming another
// connection's ticket is refused. RADV is the submitting side, so the winsys owns the one shared connection and
// registers it (phx_ss_adopt_process_client). This plugin BORROWS it and never opens a second one: a ticket
// minted by the winsys would be refused on a different connection. Before the winsys registers it, bind reports
// "not available" and the old path stays in use.
//
#include "nvmtl_surf_share.h"
#include "nvmtl_vk.h"
#include "../uapi/phx_surf_share_c.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <dlfcn.h>
#if defined(__APPLE__)
#include <os/log.h>
#endif

#define NVMTL_SS_MAX_SURFACES 64

struct nvmtl_ss_binding {
    uint32_t surfaceID;
    uint32_t bo;
    uint64_t length;
    uint64_t cookie;
    /* Wave 14 W14-NM2: geometry/format identity of this export. A CAMetalLayer
     * resize or IOSurface reallocation can reuse a surface id with different
     * geometry; nvmtl_surf_share_bind() compares these fields and re-exports
     * instead of returning a stale binding. */
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t format;
    /* A binding is an export on ONE registration. Including its connection and epoch in the identity keeps a
     * re-adopted connection from silently reusing an export made on the closed one, exactly as for a receipt. */
    uint64_t connection;
    uint64_t epoch;
    /* Live imports that actually wrapped this grant. A slot with refs > 1 is shared by more than one NVMTLTexture
     * wrapper (device-cache eviction or a racing wrapper creation); the first destructor only drops its own
     * reference and leaves the binding for the survivor. refs is incremented only by a claim that handed ownership
     * to a real import and decremented by that import's exactly-once retire, so it always equals the number of
     * live hb.sharedGrant holders. */
    unsigned refs;
};

static pthread_mutex_t g_ss_lock = PTHREAD_MUTEX_INITIALIZER;
static phx_ss_client *g_ss;            /* BORROWED from the process registry; never closed here */
static int g_ss_state = -1;            /* -1 not decided (retry), 0 unavailable (old path), 1 usable */
static struct nvmtl_ss_binding g_ss_bindings[NVMTL_SS_MAX_SURFACES];
static _Atomic unsigned g_ss_live_count;
static _Atomic unsigned g_ss_peak_live;
static _Atomic uint64_t g_ss_exports_total;
static _Atomic uint64_t g_ss_releases_total;
static _Atomic int g_ss_from_conf;
static unsigned g_ss_log;

/* Capability renegotiation. RADV performs Hello once, when it opens the N48N connection. If the runtime gate was
 * still 0 then, that connection has no SURFSHARE grant for its whole lifetime and no new connection is opened
 * afterwards. The kernel's Hello is idempotent (it re-reads the live gate and touches nothing else), so the SAME
 * retained connection can be asked again on demand. Retries are rate-limited and never open or close a connection.
 * g_ss_retrying makes a concurrent caller wait for the in-flight Hello instead of sending a second one. A provider
 * clear (RADV is about to IOServiceClose) waits for the ONE in-flight Hello before letting the owner close, so the
 * call is never made against a connection that the owner has already torn down and whose numeric port name a new
 * context could have reused. */
static uint64_t g_ss_retry_after_ns;       /* monotonic deadline for the next attempt */
static uint64_t g_ss_retry_interval_ns = 1000000000ull;
static int g_ss_retrying;
static pthread_t g_ss_retry_thread;
/* The numeric connection the in-flight Hello is using. A close of that connection must wait even if a replacement
 * lifetime was adopted meanwhile (then g_ss_connection no longer names it, but the call in flight still targets the
 * port the owner is about to close). The reply is still discarded by the post-check's full identity comparison. */
static uint64_t g_ss_retry_connection;
static pthread_cond_t g_ss_retry_cv = PTHREAD_COND_INITIALIZER;

#ifdef NVMTL_SS_TEST
/* Offline drill only: lets a fixture advance the same monotonic clock the throttle reads. Production has no such
 * symbol and always reads CLOCK_MONOTONIC. */
static uint64_t (*g_ss_test_now_ns)(void);
#endif
static uint64_t nvmtl_ss_now_ns(void)
{
#ifdef NVMTL_SS_TEST
    if (g_ss_test_now_ns) return g_ss_test_now_ns();
#endif
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void nvmtl_ss_log_once(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static void nvmtl_ss_log_once(const char *fmt, ...)
{
    if (g_ss_log++ >= 8) return;
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr);
}

/* Bounded, explicit opt-in evidence for the selector-23 live run. Default off: it adds no call, no log and no
 * timing change. When NVMTL_PHX_SS_EVIDENCE=1, the production entry points below print one line per event and the
 * publish path performs one READY query between ARM and COMPOSITE on the same captured client. The numeric Shared
 * Bo handle is paired with pid, connection and registration epoch, which disambiguates a reused handle across
 * processes/lifetimes; the opt-in export summary additionally carries cookie plus live/cap occupancy so a live
 * acceptance run can verify the success path without a refusal. No raw pointer is printed. */
static int g_ss_evidence = -1;
static unsigned g_ss_evidence_lines;
/* Opt-in TIME-SAMPLED unified evidence. A sustained 30 fps producer spends the 32-line per-surface budget in ~0.35 s,
 * which is before any measured window. NVMTL_PHX_SS_SAMPLE_MS=<n> (default 0 = off) records at most one COMPLETE
 * ARM/READY/COMPOSITE group per (surface, connection, epoch) every n ms. The record is bounded in RATE and in TOTAL
 * PER ROLLING ONE-HOUR WINDOW: the window budget is exactly what the configured interval can spend in an hour
 * (3 lines x (3600 s / n) + one group of slack), so normal sampling never exhausts it, while a long-lived
 * WindowServer still carries complete groups in a window measured hours after boot. The window resets as time
 * passes; a marker is emitted only when something actually exceeds that per-window bound (clock/accounting
 * anomaly), never merely because the process has been alive for a while. Default off; never changes a selector-23
 * result. stderr evidence is not sampled (it keeps its process-wide budget). */
static int g_ss_sample_ms = -1;
static unsigned g_ss_sample_lines;    /* total sampled unified lines (observable in the fixture) */
static unsigned g_ss_sample_markers;  /* sampled-budget exhaustion markers */
static int nvmtl_ss_sample_ms(void)
{
    int state = __atomic_load_n(&g_ss_sample_ms, __ATOMIC_ACQUIRE);
    if (state < 0) {
        const char *e = getenv("NVMTL_PHX_SS_SAMPLE_MS");
        long ms = e ? strtol(e, NULL, 10) : 0;
        if (ms < 0) ms = 0;
        if (ms > 60000) ms = 60000;
        int expected = -1;
        if (__atomic_compare_exchange_n(&g_ss_sample_ms, &expected, (int)ms, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            state = (int)ms;
        else
            state = expected;
    }
    return state;
}
static int nvmtl_ss_evidence(void)
{
    /* adopt, bind and nominate can reach this without a common lock. Decide the one-time environment read with
     * a compare-exchange, then read the published value with acquire semantics; no torn/partly-initialized cache
     * and no second getenv decision from a racing caller. */
    int state = __atomic_load_n(&g_ss_evidence, __ATOMIC_ACQUIRE);
    if (state < 0) {
        const char *e = getenv("NVMTL_PHX_SS_EVIDENCE");
        const int want = e && e[0] == '1';
        int expected = -1;
        if (__atomic_compare_exchange_n(&g_ss_evidence, &expected, want, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            state = want;
        else
            state = expected;
    }
    return state;
}
/* The unified-log sink for the SAME bounded evidence lines. WindowServer's stdin/stdout/stderr are all /dev/null,
 * so the stderr channel above is invisible for the one process whose shared publish matters most. os_log writes
 * to the unified log regardless of stdio, so this mirrors the line where it can be read with
 *   log stream --level debug --predicate 'subsystem == "com.phx.PhxBringup"'
 * DEFAULT OFF: os_log DEBUG is delivered only when a reader has enabled debug for the subsystem (`log stream
 * --level debug`, which enables it for that stream's lifetime) or the subsystem level was set with
 * `log config --mode level:debug --subsystem com.phx.PhxBringup`. In the ordinary configuration
 * os_log_type_enabled(...DEBUG) is false, so this adds no record. It is activity-gated (only shared-surface entry
 * points call it) and adds no selector-23 call: the READY query is a read-only state lookup, never
 * EXPORT/ARM/COMPOSITE. Nothing here is authority and nothing can change a refusal.
 *
 * Budget: 32 lines PER (surface, connection, epoch), not one global 32. A globally shared budget could be spent by
 * the first surfaces WindowServer exports, leaving the later/interested surface with no evidence at all. Keying
 * by the registration lifetime also means a re-adopted connection starts with a fresh budget; the total is bounded
 * by NVMTL_SS_MAX_SURFACES * 32. A surface that never gets a bucket (all 64 in use by this epoch) emits nothing,
 * which is the safe direction. */
#define NVMTL_SS_UL_PER_SURFACE 32u
/* Sampled mode window: one rolling hour per (surface, connection, epoch). The line budget is what the configured
 * interval can actually spend in that window, plus one group of slack. A 1 s interval therefore gets 10,803 lines
 * (3,601 groups) per hour: bounded, and never exhausted by healthy sampling, so a WindowServer measured after many
 * hours still has complete groups. The old fixed 256-line lifetime cap is gone: it made every window after ~85 s of
 * sampling unprovable ("UNKNOWN by budget"), which is exactly what e873 A2 hit. */
#define NVMTL_SS_SAMPLE_WINDOW_NS (3600ull * 1000000000ull)
#define NVMTL_SS_SAMPLE_GROUP 3u   /* ARM + READY + COMPOSITE: one sampled generation is never partial */
struct nvmtl_ss_ul_bucket {
    uint32_t surfaceID;
    uint64_t connection;
    uint64_t epoch;
    unsigned lines;           /* legacy 32-line budget */
    uint64_t sample_last_ns;  /* last sampled generation */
    uint64_t sample_seq;      /* the exactly-one generation whose ARM/READY/COMPOSITE may be recorded */
    unsigned sample_lines;    /* lines already emitted for sample_seq (per group) */
    unsigned sample_total;    /* sampled lines emitted for this lifetime (observable) */
    uint64_t sample_window_start_ns; /* start of the current rolling window */
    unsigned sample_window_lines;    /* sampled lines emitted in the current window (budget) */
    unsigned sample_marked;   /* sampled window-cap marker emitted once per window */
    uint64_t sample_composited_seq; /* last generation this bucket saw reach Composited: never sample it twice */
};
static struct nvmtl_ss_ul_bucket g_ss_ul_buckets[NVMTL_SS_MAX_SURFACES];

/* Refusals get their own narrow channel. A per-surface bucket can be unavailable exactly when it matters most: all
 * 64 surface buckets may already belong to this registration, and the surface that is refused then is a NEW one
 * that never gets a bucket. Dropping that line hides the first refusal of a lifetime. This budget is keyed by the
 * registration lifetime alone (connection, epoch), so the first NVMTL_SS_REFUSAL_PER_LIFETIME refusals are always
 * emitted regardless of how the surface buckets are distributed. It is still bounded (at most
 * NVMTL_SS_REFUSAL_LIFETIMES * NVMTL_SS_REFUSAL_PER_LIFETIME lines), and a newer lifetime may displace a stale one. */
#define NVMTL_SS_REFUSAL_LIFETIMES 4u
#define NVMTL_SS_REFUSAL_PER_LIFETIME 8u
struct nvmtl_ss_refusal_bucket {
    uint64_t connection;
    uint64_t epoch;
    unsigned lines;
};
static struct nvmtl_ss_refusal_bucket g_ss_refusal_buckets[NVMTL_SS_REFUSAL_LIFETIMES];

static pthread_mutex_t g_ss_ul_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_ss_unified_lines;   /* total emitted across every bucket (observable in the fixture) */
static unsigned g_ss_ul_exhausted;    /* buckets that emitted their one budget-exhausted marker */
#if defined(__APPLE__)
static os_log_t nvmtl_ss_log(void)
{
    static os_log_t log;
    os_log_t made = __atomic_load_n(&log, __ATOMIC_ACQUIRE);
    if (made) return made;
    os_log_t fresh = os_log_create("com.phx.PhxBringup", "surface-share");
    os_log_t expected = NULL;
    if (!__atomic_compare_exchange_n(&log, &expected, fresh, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        /* Another thread won; os_log_t is a reference-counted object, but the loser's create() result is owned by
         * the logging system and needs no release. Return the winner. */
        return expected;
    }
    return fresh;
}
#endif
#ifdef NVMTL_SS_TEST
static int g_ss_unified_force = -1;                 /* -1: ask the OS, 0/1: fixture override */
static void (*g_ss_test_unified_sink)(const char *);
static unsigned g_ss_test_sample_budget;            /* 0: use the production window formula */
static unsigned long long g_ss_test_sample_window_ns;
#endif
static int nvmtl_ss_unified(void)
{
#ifdef NVMTL_SS_TEST
    const int forced = __atomic_load_n(&g_ss_unified_force, __ATOMIC_ACQUIRE);
    if (forced >= 0) return forced;
#endif
#if defined(__APPLE__)
    os_log_t log = nvmtl_ss_log();
    return log && os_log_type_enabled(log, OS_LOG_TYPE_DEBUG) ? 1 : 0;
#else
    return 0;
#endif
}

/* Find or create the bucket for this (surface, connection, epoch) registration lifetime. Caller holds g_ss_ul_lock.
 * A bucket for a newer registration epoch may displace an older epoch's bucket. */
static struct nvmtl_ss_ul_bucket *nvmtl_ss_ul_bucket_locked(uint32_t surfaceID, uint64_t connection, uint64_t epoch)
{
    struct nvmtl_ss_ul_bucket *freeSlot = NULL, *stale = NULL;
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++) {
        struct nvmtl_ss_ul_bucket *k = &g_ss_ul_buckets[i];
        if (k->surfaceID == surfaceID && k->connection == connection && k->epoch == epoch) return k;
        if (!k->surfaceID && !freeSlot) freeSlot = k;
        if (k->surfaceID && k->epoch != epoch && !stale) stale = k;
    }
    struct nvmtl_ss_ul_bucket *n = freeSlot ? freeSlot : stale;
    if (!n) return NULL;
    memset(n, 0, sizeof *n);
    n->surfaceID = surfaceID;
    n->connection = connection;
    n->epoch = epoch;
    return n;
}

static void nvmtl_ss_unified_write(const char *line)
{
#ifdef NVMTL_SS_TEST
    if (g_ss_test_unified_sink) { g_ss_test_unified_sink(line); return; }
#endif
#if defined(__APPLE__)
    os_log_t log = nvmtl_ss_log();
    if (log) os_log_with_type(log, OS_LOG_TYPE_DEBUG, "%{public}s", line);
#endif
}

/* Reserve one bounded line for this (surface, connection, epoch) in the default (unsampled) mode.
 *   1  = caller may emit
 *   0  = this surface's budget was already spent
 *  -1  = this call spent the LAST line: the caller must emit one bounded exhaustion marker instead of the normal
 *        line, so "logging stopped by budget" is distinguishable from "no publish happened". */
static int nvmtl_ss_unified_take(uint32_t surfaceID, uint64_t connection, uint64_t epoch)
{
    int ok = 0;
    pthread_mutex_lock(&g_ss_ul_lock);
    struct nvmtl_ss_ul_bucket *b = nvmtl_ss_ul_bucket_locked(surfaceID, connection, epoch);
    if (b && b->lines < NVMTL_SS_UL_PER_SURFACE) {
        b->lines++;
        ok = 1;
    } else if (b && b->lines == NVMTL_SS_UL_PER_SURFACE) {
        b->lines = NVMTL_SS_UL_PER_SURFACE + 1;   /* marked: marker emitted exactly once, then silent */
        ok = -1;
    }
    pthread_mutex_unlock(&g_ss_ul_lock);
    if (ok > 0) __atomic_fetch_add(&g_ss_unified_lines, 1u, __ATOMIC_RELAXED);
    if (ok < 0) __atomic_fetch_add(&g_ss_ul_exhausted, 1u, __ATOMIC_RELAXED);
    return ok;
}

/* Choose the ONE generation whose complete ARM/READY/COMPOSITE group may be recorded in the next interval. Returns 1
 * when `seq` is that generation. The decision is per (surface, connection, epoch) and made once per publication, so
 * all three lines of a sampled generation are recorded together (never an ARM without its READY/COMPOSITE). */
static void nvmtl_ss_unified_marker(uint32_t surfaceID, uint64_t connection, uint64_t epoch, unsigned limit,
                                    int sampled);
static uint64_t nvmtl_ss_sample_window_ns(void)
{
#ifdef NVMTL_SS_TEST
    unsigned long long forced = __atomic_load_n(&g_ss_test_sample_window_ns, __ATOMIC_ACQUIRE);
    if (forced) return (uint64_t)forced;
#endif
    return NVMTL_SS_SAMPLE_WINDOW_NS;
}
static unsigned nvmtl_ss_sample_budget_lines(unsigned ms)
{
#ifdef NVMTL_SS_TEST
    unsigned forced = __atomic_load_n(&g_ss_test_sample_budget, __ATOMIC_ACQUIRE);
    if (forced) return forced;
#endif
    if (ms <= 0) return NVMTL_SS_SAMPLE_GROUP;
    const uint64_t interval_ns = (uint64_t)ms * 1000000ull;
    uint64_t groups = nvmtl_ss_sample_window_ns() / interval_ns + 1u;   /* one group of slack */
    if (groups > (uint64_t)(UINT32_MAX / NVMTL_SS_SAMPLE_GROUP)) groups = UINT32_MAX / NVMTL_SS_SAMPLE_GROUP;
    return (unsigned)groups * (unsigned)NVMTL_SS_SAMPLE_GROUP;
}
static void nvmtl_ss_evidence_group(uint32_t surfaceID, uint64_t connection, uint64_t epoch, uint64_t seq)
{
    const int ms = nvmtl_ss_sample_ms();
    if (ms <= 0 || !nvmtl_ss_unified()) return;
    const uint64_t interval = (uint64_t)ms * 1000000ull;
    const uint64_t now = nvmtl_ss_now_ns();
    const uint64_t window_ns = nvmtl_ss_sample_window_ns();
    const unsigned budget = nvmtl_ss_sample_budget_lines((unsigned)ms);
    int marker = 0;
    pthread_mutex_lock(&g_ss_ul_lock);
    struct nvmtl_ss_ul_bucket *b = nvmtl_ss_ul_bucket_locked(surfaceID, connection, epoch);
    if (b) {
        /* A NEW window starts when the old one has fully elapsed (a backwards clock step also starts one rather
         * than stalling sampling forever). The budget is the configured interval's own one-hour spend, so a
         * healthy producer cannot exhaust it; the marker below is an accounting/clock anomaly, not old age. */
        if (!b->sample_window_start_ns || now < b->sample_window_start_ns ||
            now - b->sample_window_start_ns >= window_ns) {
            b->sample_window_start_ns = now ? now : 1;
            b->sample_window_lines = 0;
            b->sample_marked = 0;
        }
        if (b->sample_seq != seq && seq != b->sample_composited_seq) {
            /* now < last is a clock step; treat it as elapsed rather than stalling sampling forever. */
            if (!b->sample_last_ns || now < b->sample_last_ns || now - b->sample_last_ns >= interval) {
                /* A group is admitted only when its complete ARM/READY/COMPOSITE fits: never a partial generation. */
                if (b->sample_window_lines + NVMTL_SS_SAMPLE_GROUP > budget) {
                    if (!b->sample_marked) {
                        b->sample_marked = 1;
                        marker = 1;
                    }
                } else {
                    b->sample_last_ns = now;
                    b->sample_seq = seq;
                    b->sample_lines = 0;
                    b->sample_marked = 0;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_ss_ul_lock);
    if (marker) {
        __atomic_fetch_add(&g_ss_sample_markers, 1u, __ATOMIC_RELAXED);
        nvmtl_ss_unified_marker(surfaceID, connection, epoch, budget, 1);
    }
}

/* Reserve one line of the sampled generation, bounded by the current window budget.
 *   1 = emit, 0 = not the sampled generation / the group is already complete (duplicate event, drop it),
 *  -1 = emit the one window-cap marker (only when the budget is actually exceeded). */
static int nvmtl_ss_sampled_take(uint32_t surfaceID, uint64_t connection, uint64_t epoch, uint64_t seq)
{
    int ok = 0;
    const int ms = nvmtl_ss_sample_ms();
    const unsigned budget = nvmtl_ss_sample_budget_lines((unsigned)(ms > 0 ? ms : 0));
    pthread_mutex_lock(&g_ss_ul_lock);
    struct nvmtl_ss_ul_bucket *b = nvmtl_ss_ul_bucket_locked(surfaceID, connection, epoch);
    if (b && b->sample_seq == seq && !b->sample_marked) {
        if (b->sample_lines >= NVMTL_SS_SAMPLE_GROUP) {
            /* An extra ARM/READY/COMPOSITE line for an already-complete generation is a duplicate event (a
             * retried publish, a second composite of the same seq). It is NOT budget exhaustion: the old code
             * emitted the cap marker here and falsely reported lines=N with only three lines spent. */
            ok = 0;
        } else if (b->sample_window_lines + 1 > budget) {
            b->sample_marked = 1;
            ok = -1;
        } else {
            b->sample_lines++;
            b->sample_window_lines++;
            b->sample_total++;
            ok = 1;
        }
    }
    pthread_mutex_unlock(&g_ss_ul_lock);
    if (ok > 0) __atomic_fetch_add(&g_ss_sample_lines, 1u, __ATOMIC_RELAXED);
    if (ok < 0) __atomic_fetch_add(&g_ss_sample_markers, 1u, __ATOMIC_RELAXED);
    return ok;
}

/* Record that this exact generation reached Composited. The kernel makes a version consumable exactly once
 * (`composited()` accepts only state=Ready and moves it to Composited), so a later publish naming the same seq can
 * never composite again. Choosing such a duplicate as the next sampled generation would spend ARM+READY and then
 * end in a guaranteed NotReady COMPOSITE, i.e. a partial group with no complete same-seq chain. Skip it here so the
 * sampled interval lands on the first publish of a fresh generation. */
static void nvmtl_ss_sample_composited(uint32_t surfaceID, uint64_t connection, uint64_t epoch, uint64_t seq)
{
    if (nvmtl_ss_sample_ms() <= 0) return;
    pthread_mutex_lock(&g_ss_ul_lock);
    struct nvmtl_ss_ul_bucket *b = nvmtl_ss_ul_bucket_locked(surfaceID, connection, epoch);
    if (b) b->sample_composited_seq = seq;
    pthread_mutex_unlock(&g_ss_ul_lock);
}

/* The one bounded line that makes budget exhaustion observable on the SAME unified channel. It is not a publish:
 * it says this (surface, connection, epoch) will emit no further ARM/READY/COMPOSITE lines. A consumer must treat
 * a window with this marker as "WS evidence unavailable by budget", never as "the driver/hardware failed". */
static void nvmtl_ss_unified_marker(uint32_t surfaceID, uint64_t connection, uint64_t epoch, unsigned limit,
                                    int sampled)
{
    char line[288];
    int n = snprintf(line, sizeof line,
                     "phx surf-evidence: pid=%d op=evidence-budget state=exhausted surface=%u conn=%llu epoch=%llu "
                     "lines=%u%s", (int)getpid(), surfaceID, (unsigned long long)connection,
                     (unsigned long long)epoch, limit, sampled ? " sampled=1" : "");
    if (n <= 0 || (size_t)n >= sizeof line) return;
    nvmtl_ss_unified_write(line);
}

/* `surfaceID/connection/epoch` scope the unified-log budget only; they are not part of the line text (the format
 * spells out the same values, so the two channels stay byte-identical). */
static void nvmtl_ss_evidence_line(uint32_t surfaceID, uint64_t connection, uint64_t epoch, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void nvmtl_ss_evidence_line(uint32_t surfaceID, uint64_t connection, uint64_t epoch, const char *fmt, ...)
{
    const int to_stderr = nvmtl_ss_evidence();
    const int to_unified = nvmtl_ss_unified();
    if (!to_stderr && !to_unified) return;
    /* Format once: the stderr line and the unified-log line must be byte-identical, and neither may exceed the
     * bounded buffer. The format strings below carry no raw/IOVA/physical address or pixel data; the opt-in
     * export summary names pid, connection, registration epoch, surface/plane, geometry, bo, cookie and live/cap
     * occupancy so a live acceptance run can verify the success path without a refusal. */
    char line[256];
    va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
    if (to_stderr && __atomic_fetch_add(&g_ss_evidence_lines, 1u, __ATOMIC_RELAXED) < 32) {
        fputs(line, stderr);
        fputc('\n', stderr);
    }
    if (!to_unified) return;
    const int take = nvmtl_ss_unified_take(surfaceID, connection, epoch);
    if (take < 0) {
        /* Exactly one bounded marker replaces the line that would have exceeded the budget. */
        nvmtl_ss_unified_marker(surfaceID, connection, epoch, NVMTL_SS_UL_PER_SURFACE, 0);
        return;
    }
    if (take > 0) nvmtl_ss_unified_write(line);
}

/* Sampled-mode line: only the generation chosen by nvmtl_ss_evidence_group() may be recorded, and the group is
 * bounded by the rolling-window budget (see nvmtl_ss_sample_budget_lines). All three lines carry the same seq,
 * which is also the seq other real events name, so a recorded group is always a complete, cross-checkable
 * generation. An extra line for an already-complete generation is a duplicate event and is dropped silently. */
static void nvmtl_ss_evidence_line_seq(uint32_t surfaceID, uint64_t connection, uint64_t epoch, uint64_t seq,
                                       const char *fmt, ...) __attribute__((format(printf, 5, 6)));
static void nvmtl_ss_evidence_line_seq(uint32_t surfaceID, uint64_t connection, uint64_t epoch, uint64_t seq,
                                       const char *fmt, ...)
{
    const int to_stderr = nvmtl_ss_evidence();
    const int to_unified = nvmtl_ss_unified();
    if (!to_stderr && !to_unified) return;
    char line[256];
    va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
    if (to_stderr && __atomic_fetch_add(&g_ss_evidence_lines, 1u, __ATOMIC_RELAXED) < 32) {
        fputs(line, stderr);
        fputc('\n', stderr);
    }
    if (!to_unified) return;
    if (nvmtl_ss_sample_ms() <= 0) {
        const int take = nvmtl_ss_unified_take(surfaceID, connection, epoch);
        if (take < 0) {
            nvmtl_ss_unified_marker(surfaceID, connection, epoch, NVMTL_SS_UL_PER_SURFACE, 0);
            return;
        }
        if (take > 0) nvmtl_ss_unified_write(line);
        return;
    }
    const int take = nvmtl_ss_sampled_take(surfaceID, connection, epoch, seq);
    if (take < 0) {
        nvmtl_ss_unified_marker(surfaceID, connection, epoch,
                                nvmtl_ss_sample_budget_lines((unsigned)nvmtl_ss_sample_ms()), 1);
        return;
    }
    if (take > 0) nvmtl_ss_unified_write(line);
}

/* Reserve one bounded refusal line for this registration lifetime. Independent of the per-surface buckets above,
 * so a refusal naming a surface that never got a bucket is still emitted. Returns 1 when the caller may emit. */
static int nvmtl_ss_refusal_take(uint64_t connection, uint64_t epoch)
{
    int ok = 0;
    pthread_mutex_lock(&g_ss_ul_lock);
    struct nvmtl_ss_refusal_bucket *b = NULL, *freeSlot = NULL, *stale = NULL;
    for (unsigned i = 0; i < NVMTL_SS_REFUSAL_LIFETIMES; i++) {
        struct nvmtl_ss_refusal_bucket *k = &g_ss_refusal_buckets[i];
        if (k->connection == connection && k->epoch == epoch) { b = k; break; }
        if (!k->connection && !k->epoch && !freeSlot) freeSlot = k;
        if ((k->connection || k->epoch) && k->epoch != epoch && !stale) stale = k;
    }
    if (!b) {
        struct nvmtl_ss_refusal_bucket *n = freeSlot ? freeSlot : stale;
        if (n) {
            n->connection = connection;
            n->epoch = epoch;
            n->lines = 0;
            b = n;
        }
    }
    if (b && b->lines < NVMTL_SS_REFUSAL_PER_LIFETIME) {
        b->lines++;
        ok = 1;
    }
    pthread_mutex_unlock(&g_ss_ul_lock);
    if (ok) __atomic_fetch_add(&g_ss_unified_lines, 1u, __ATOMIC_RELAXED);
    return ok;
}

/* A refusal is the highest-value evidence when a bounded table is full: it names the surface that lost, the bound
 * and the occupancy. Emit it through the lifetime-keyed refusal channel so a full surface-bucket table cannot hide
 * the first refusal. The text and channel restrictions are identical to nvmtl_ss_evidence_line (counts/ids only,
 * never a cookie, handle, address or content). stderr keeps its process-wide 32-line budget. */
static void nvmtl_ss_evidence_refusal(uint64_t connection, uint64_t epoch, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void nvmtl_ss_evidence_refusal(uint64_t connection, uint64_t epoch, const char *fmt, ...)
{
    const int to_stderr = nvmtl_ss_evidence();
    const int to_unified = nvmtl_ss_unified();
    if (!to_stderr && !to_unified) return;
    char line[256];
    va_list ap; va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
    if (to_stderr && __atomic_fetch_add(&g_ss_evidence_lines, 1u, __ATOMIC_RELAXED) < 32) {
        fputs(line, stderr);
        fputc('\n', stderr);
    }
    if (to_unified && nvmtl_ss_refusal_take(connection, epoch)) {
#ifdef NVMTL_SS_TEST
        if (g_ss_test_unified_sink) { g_ss_test_unified_sink(line); return; }
#endif
#if defined(__APPLE__)
        os_log_t log = nvmtl_ss_log();
        if (log) os_log_with_type(log, OS_LOG_TYPE_DEBUG, "%{public}s", line);
#endif
    }
}

/* Offline fixture seam: production never calls it. Lets one test process exercise default-off and opt-in without
 * relying on the one-time getenv cache. */
#ifdef NVMTL_SS_TEST
void nvmtl_ss_test_set_evidence(int on)
{
    __atomic_store_n(&g_ss_evidence, on ? 1 : 0, __ATOMIC_RELEASE);
}
void nvmtl_ss_test_reset_evidence(void)
{
    __atomic_store_n(&g_ss_evidence, -1, __ATOMIC_RELEASE);
}
int nvmtl_ss_test_evidence_on(void)
{
    return nvmtl_ss_evidence();
}
void nvmtl_ss_test_set_unified(int on)
{
    __atomic_store_n(&g_ss_unified_force, on ? 1 : 0, __ATOMIC_RELEASE);
}
void nvmtl_ss_test_reset_unified(void)
{
    __atomic_store_n(&g_ss_unified_force, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ss_unified_lines, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ss_ul_exhausted, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ss_sample_ms, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ss_sample_lines, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ss_sample_markers, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ss_test_sample_budget, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ss_test_sample_window_ns, 0ull, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_ss_ul_lock);
    memset(g_ss_ul_buckets, 0, sizeof g_ss_ul_buckets);
    memset(g_ss_refusal_buckets, 0, sizeof g_ss_refusal_buckets);
    pthread_mutex_unlock(&g_ss_ul_lock);
}
void nvmtl_ss_test_set_sample_ms(int ms)
{
    __atomic_store_n(&g_ss_sample_ms, ms < 0 ? 0 : (ms > 60000 ? 60000 : ms), __ATOMIC_RELEASE);
}
/* Force the per-window sampled budget (0 restores the production formula) and the window length (0 restores the
 * one-hour production window). Tests that need thousands of simulated seconds use a short window and/or a small
 * budget instead of actually waiting. */
void nvmtl_ss_test_set_sample_budget(unsigned lines)
{
    __atomic_store_n(&g_ss_test_sample_budget, lines, __ATOMIC_RELEASE);
}
void nvmtl_ss_test_set_sample_window_ns(unsigned long long ns)
{
    __atomic_store_n(&g_ss_test_sample_window_ns, ns, __ATOMIC_RELEASE);
}
unsigned nvmtl_ss_test_sample_budget(int ms)
{
    return nvmtl_ss_sample_budget_lines((unsigned)(ms > 0 ? ms : 0));
}
unsigned nvmtl_ss_test_sample_lines(void)
{
    return __atomic_load_n(&g_ss_sample_lines, __ATOMIC_ACQUIRE);
}
unsigned nvmtl_ss_test_sample_markers(void)
{
    return __atomic_load_n(&g_ss_sample_markers, __ATOMIC_ACQUIRE);
}
void nvmtl_ss_test_set_unified_sink(void (*sink)(const char *))
{
    g_ss_test_unified_sink = sink;
}
unsigned nvmtl_ss_test_unified_lines(void)
{
    return __atomic_load_n(&g_ss_unified_lines, __ATOMIC_ACQUIRE);
}
unsigned nvmtl_ss_test_unified_exhausted(void)
{
    return __atomic_load_n(&g_ss_ul_exhausted, __ATOMIC_ACQUIRE);
}
#endif

/* Provider installed into the RADV Darwin winsys (mesa-patches-phoenix 0008).
 * It lets RADV hand us the exact N48N connection that receives submit tickets,
 * and calls us after every successful submit. This plugin owns the mapping from
 * a submit ticket to the IOSurface it wrote; the kernel, not this table, proves
 * that the ticket belongs to the connection and the backing generation. */
struct nvmtl_ss_provider {
    uint32_t version;
    /* Admit exactly (connection, registration). Non-NULL even when the live gate withholds SURFSHARE: that is a
     * registered lifetime that may be renegotiated later, and `*capable_out` says whether the gate grants it now. */
    void *(*adopt_connection)(uint64_t connection, uint64_t registration, int *capable_out);
    void (*clear_registration)(uint64_t connection, uint64_t registration);
    /* The ticket and its exact producer-declared surface/plane/generation. */
    void (*note_submit)(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation);
    /* Live, no-I/O reads of THIS registration. A reused io_connect_t number or a cleared registration answers 0. */
    uint64_t (*registration_epoch)(uint64_t connection, uint64_t registration);
    int (*authorized)(uint64_t connection, uint64_t registration);
};
typedef void (*nvmtl_ss_set_provider_fn)(const struct nvmtl_ss_provider *);
typedef int (*nvmtl_ss_available_fn)(void);
nvmtl_ss_declare_target_fn nvmtl_ss_declare_target;
nvmtl_ss_clear_target_fn nvmtl_ss_clear_target;
nvmtl_ss_submit_receipt_fn nvmtl_ss_submit_receipt;

/* Additive RADV exports (mesa-patches-phoenix 0010): pair one canonical Shared Bo with one host import and report
 * what that import actually wrapped. An older dylib has none of these symbols; the host path then keeps its
 * ordinary Host Bo and claims no ownership at all. */
typedef uint64_t (*nvmtl_ss_nominate_fn)(const void *ptr, uint64_t size, uint32_t handle, uint64_t connection,
                                         uint64_t epoch);
typedef void (*nvmtl_ss_clear_nominate_fn)(uint64_t token);
typedef int (*nvmtl_ss_import_result_fn)(uint64_t token, uint32_t *handle, uint64_t *connection, uint64_t *epoch,
                                         uint32_t *wrapped);

static nvmtl_ss_set_provider_fn g_ss_set_provider;
static nvmtl_ss_nominate_fn g_ss_nominate;
static nvmtl_ss_clear_nominate_fn g_ss_clear_nominate;
static nvmtl_ss_import_result_fn g_ss_import_result;
static int g_ss_nominate_available;   /* all three v2 symbols resolved at registration */
static int g_ss_nominate_resolved;    /* what registration resolved, for the offline availability hook */
static struct nvmtl_ss_provider g_ss_provider;
static int g_ss_provider_installed;
static int nvmtl_ss_ticket_hooks_installed;
static uint64_t g_ss_connection;   /* exact io_connect_t RADV adopted; 0 on the old path */
/* RADV's per-context lifetime ordinal for that connection. A numeric io_connect_t may be reused by a later context;
 * (connection, registration) is the identity every provider callback and the in-flight Hello check use, so a stale
 * reply or a renegotiation can never be applied to a replacement lifetime. */
static uint64_t g_ss_registration;
/* Registration epoch. A connection may be reopened with the same io_connect_t number, so the epoch (not the number
 * alone) identifies registration identity. A receipt captured under one registration never authorizes a later one.
 * g_ss_publishing counts publications in flight; a close/re-register waits for them before reusing the process
 * client, so validation, binding, the borrowed client and both selector calls are one lifetime.
 *
 * Wave 9A: the epoch is atomic so the per-draw nvmtl_ss_epoch() fast-path probes (surface ensure/view resync) never
 * take the global g_ss_lock. Writers still hold g_ss_lock; the release/acquire pairing makes a published epoch
 * visible before any state it names. */
static _Atomic uint64_t g_ss_epoch;
/* Binding-table identity generation (Wave 9A). Bumped on every export/release/clear that changes which grant a
 * surface has; a caller that verified its grant at generation G may re-use that verdict lock-free while G holds. */
static _Atomic uint64_t g_ss_bindings_gen = 1;
static unsigned g_ss_publishing;
static pthread_cond_t g_ss_publish_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_ss_publish_thread;
static int g_ss_publish_active;
/* A close/re-register interposed synchronously from the publishing thread (offline transport hooks, and the same
 * reentrant shape if a provider callback ever calls back) cannot block on the mutex it already holds. It records an
 * auditable deferred registration change; publish refuses to continue on it and applies the change as it leaves. */
static int g_ss_deferred_clear;
static phx_ss_client *g_ss_deferred_client;
static uint64_t g_ss_deferred_connection;
static uint64_t g_ss_deferred_registration;
static int g_ss_deferred_capable;
static int g_ss_deferred_clear_tickets;
void (*nvmtl_ss_test_after_validate)(uint64_t connection);
void (*nvmtl_ss_test_after_arm)(uint64_t connection);

#ifdef NVMTL_SS_TEST
/* Offline drill only: emit one export-refused line for a surface that has no bucket, against the live lifetime.
 * It proves the refusal channel is independent of the 64 per-surface buckets. Production has no such symbol. */
void nvmtl_ss_test_refuse_new_surface(uint32_t surfaceID, uint32_t used, uint32_t live, uint32_t cap)
{
    pthread_mutex_lock(&g_ss_lock);
    const uint64_t connection = g_ss_connection;
    const uint64_t epoch = g_ss_epoch;
    pthread_mutex_unlock(&g_ss_lock);
    nvmtl_ss_evidence_refusal(connection, epoch,
                              "phx surf-evidence: pid=%d op=export-refused surface=%u plane=0 result=-2 status=2 "
                              "reason=1 used=%u live=%u livecap=1 cap=%u conn=%llu epoch=%llu", (int)getpid(),
                              surfaceID, used, live, cap, (unsigned long long)connection, (unsigned long long)epoch);
}
#endif

static int nvmtl_ss_reentrant_publisher(void)
{
    return g_ss_publish_active && pthread_equal(pthread_self(), g_ss_publish_thread);
}

/* Offline tests cannot turn a fake transport pointer into an io_connect_t (that would dereference a user
 * pointer as a Mach port). They install a fake factory and call this seam with the fake transport's integer
 * identity; it runs the same adoption path with an already-registered C client. Production never uses it. */
static void nvmtl_ss_recount_live_locked(void)
{
    unsigned n = 0;
    if (g_ss) {
        for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++) {
            if (g_ss_bindings[i].surfaceID && g_ss_bindings[i].bo &&
                g_ss_bindings[i].connection == g_ss_connection &&
                g_ss_bindings[i].epoch == g_ss_epoch)
                n++;
        }
    }
    atomic_store_explicit(&g_ss_live_count, n, memory_order_release);
    unsigned peak = atomic_load_explicit(&g_ss_peak_live, memory_order_relaxed);
    while (n > peak &&
           !atomic_compare_exchange_weak_explicit(&g_ss_peak_live, &peak, n,
                                                  memory_order_release, memory_order_relaxed)) {
    }
}

static void nvmtl_ss_bindings_invalidate_locked(void)
{
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++) g_ss_bindings[i] = (struct nvmtl_ss_binding){0};
    atomic_store_explicit(&g_ss_live_count, 0u, memory_order_release);
    atomic_fetch_add_explicit(&g_ss_bindings_gen, 1u, memory_order_release);
}

void nvmtl_surf_share_note_conf_default(int from_conf)
{
    atomic_store_explicit(&g_ss_from_conf, from_conf ? 1 : 0, memory_order_release);
}

static int nvmtl_ss_allow_proc_matches(const char *allow, const char *progname)
{
    if (!allow || !allow[0] || !progname || !progname[0]) return 0;
    const char *p = allow;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        const size_t len = (size_t)(end - start);
        if (len == 1u && start[0] == '*') return 0; /* fail-closed wildcard */
        if (len > 0u && strlen(progname) == len && memcmp(start, progname, len) == 0)
            return 1;
    }
    return 0;
}

int nvmtl_surf_share_process_eligible(const nvmtl_ss_proc_policy_input *in)
{
    if (!in || !in->env_surfshare || !in->env_surfshare[0]) return 0;
    if (strcmp(in->env_surfshare, "all") == 0) return 1;
    if (in->env_surfshare[0] != '1') return 0;
    if (!in->from_conf_default) return 1;
    if (in->progname && strcmp(in->progname, "WindowServer") == 0) return 1;
    if (in->native_optin) return 1;
    if (in->explicit_evidence) return 1;
    return 0;
}

static int nvmtl_ss_native_optin_env(const char *progname)
{
    const char *nb = getenv("NVMTL_BACKEND");
    if (nb && strcmp(nb, "native") == 0) return 1;
    const char *g2 = getenv("NVMTL_RENDER_G2");
    if (g2 && strcmp(g2, "1") == 0) return 1;
    const char *g2e = getenv("NVMTL_RENDER_G2_ENABLE");
    if (g2e && strcmp(g2e, "1") == 0) return 1;
    const char *rp = getenv("NVMTL_RENDER_PRESENT");
    if (rp && strcmp(rp, "1") == 0) return 1;
    const char *rb = getenv("NVMTL_RENDER_BACKEND");
    const char *nr = getenv("NVMTL_NO_NATIVE_RENDER");
    if (rb && strcmp(rb, "native") == 0 && !(nr && strcmp(nr, "1") == 0)) {
        const char *allow = getenv("NVMTL_RENDER_ALLOW_PROC");
        if (nvmtl_ss_allow_proc_matches(allow, progname)) return 1;
    }
    return 0;
}

static int nvmtl_ss_process_allowed(void)
{
    const char *prog = getprogname();
    const char *ev = getenv("NVMTL_PHX_SS_EVIDENCE");
    nvmtl_ss_proc_policy_input in;
    in.env_surfshare = getenv("NVMTL_PHX_SURFSHARE");
    in.progname = prog;
    in.from_conf_default = atomic_load_explicit(&g_ss_from_conf, memory_order_acquire);
    in.native_optin = nvmtl_ss_native_optin_env(prog);
    in.explicit_evidence = (ev && ev[0] == '1') ? 1 : 0;
    return nvmtl_surf_share_process_eligible(&in);
}

unsigned nvmtl_surf_share_live_count(void)
{
    return atomic_load_explicit(&g_ss_live_count, memory_order_acquire);
}

void nvmtl_surf_share_stats_get(nvmtl_surf_share_stats *out)
{
    if (!out) return;
    out->exports = atomic_load_explicit(&g_ss_exports_total, memory_order_acquire);
    out->releases = atomic_load_explicit(&g_ss_releases_total, memory_order_acquire);
    out->live = (uint32_t)nvmtl_surf_share_live_count();
    out->peak_live = atomic_load_explicit(&g_ss_peak_live, memory_order_acquire);
    if (out->live > out->peak_live) out->peak_live = out->live;
}

void nvmtl_surf_share_stats_reset(void)
{
    atomic_store_explicit(&g_ss_exports_total, 0ull, memory_order_release);
    atomic_store_explicit(&g_ss_releases_total, 0ull, memory_order_release);
    atomic_store_explicit(&g_ss_peak_live, nvmtl_surf_share_live_count(), memory_order_release);
}

static void nvmtl_ss_apply_deferred_locked(void)
{
    if (g_ss_deferred_client || g_ss_deferred_clear) nvmtl_ss_bindings_invalidate_locked();
    if (g_ss_deferred_client) {
        g_ss = g_ss_deferred_client;
        g_ss_state = phx_ss_capable(g_ss_deferred_client) ? 1 : 0;
        g_ss_connection = g_ss_deferred_connection;
        g_ss_registration = g_ss_deferred_registration;
        g_ss_epoch++;
        g_ss_retry_after_ns = 0;
    } else if (g_ss_deferred_clear) {
        g_ss = NULL;
        g_ss_state = 0;
        g_ss_connection = 0;
        g_ss_registration = 0;
        g_ss_epoch++;
    }
    g_ss_deferred_clear = 0;
    g_ss_deferred_clear_tickets = 0;
    g_ss_deferred_client = NULL;
    g_ss_deferred_connection = 0;
    g_ss_deferred_registration = 0;
    g_ss_deferred_capable = 0;
}

void *nvmtl_ss_provider_adopt_client_for_test(phx_ss_client *c, uint64_t connection, uint64_t registration,
                                              int *capable_out)
{
    if (!c) return NULL;
    const int capable = phx_ss_capable(c) ? 1 : 0;
    if (nvmtl_ss_reentrant_publisher()) {
        g_ss_deferred_client = c;
        g_ss_deferred_connection = connection;
        g_ss_deferred_registration = registration;
        g_ss_deferred_capable = capable;
        if (capable_out) *capable_out = capable;
        return c;
    }
    pthread_mutex_lock(&g_ss_lock);
    if (nvmtl_ss_reentrant_publisher()) {
        g_ss_deferred_client = c;
        g_ss_deferred_connection = connection;
        g_ss_deferred_registration = registration;
        g_ss_deferred_capable = capable;
        pthread_mutex_unlock(&g_ss_lock);
        if (capable_out) *capable_out = capable;
        return c;
    }
    while (g_ss_publishing) pthread_cond_wait(&g_ss_publish_cv, &g_ss_lock);
    g_ss = c;
    g_ss_state = capable;
    g_ss_connection = connection;
    g_ss_registration = registration;
    g_ss_epoch++;
    g_ss_retry_after_ns = 0;
    nvmtl_ss_bindings_invalidate_locked();
    pthread_mutex_unlock(&g_ss_lock);
    if (capable_out) *capable_out = capable;
    return c;
}

void *nvmtl_ss_provider_adopt_client(phx_ss_client *c, uint64_t connection, uint64_t registration,
                                     int *capable_out)
{
    if (nvmtl_ss_reentrant_publisher())
        return nvmtl_ss_provider_adopt_client_for_test(c, connection, registration, capable_out);
    if (!c) return NULL;
    const int capable = phx_ss_capable(c) ? 1 : 0;
    pthread_mutex_lock(&g_ss_lock);
    while (g_ss_publishing) pthread_cond_wait(&g_ss_publish_cv, &g_ss_lock);
    g_ss = c;
    g_ss_state = capable;
    g_ss_connection = connection;
    g_ss_registration = registration;
    g_ss_epoch++;
    g_ss_retry_after_ns = 0;
    nvmtl_ss_bindings_invalidate_locked();
    pthread_mutex_unlock(&g_ss_lock);
    if (capable_out) *capable_out = capable;
    return c;
}

void *nvmtl_ss_provider_adopt_for_test(uint64_t connection, int *capable_out)
{
    return nvmtl_ss_provider_adopt_client(phx_ss_process_client(), connection, 0, capable_out);
}

static void *nvmtl_ss_provider_adopt(uint64_t connection, uint64_t registration, int *capable_out)
{
    phx_ss_client *c = phx_ss_adopt_n48n_connection(connection, capable_out);
    const int capable = c && phx_ss_capable(c) ? 1 : 0;
    pthread_mutex_lock(&g_ss_lock);
    if (nvmtl_ss_reentrant_publisher()) {
        g_ss_deferred_client = c;
        g_ss_deferred_connection = c ? connection : 0;
        g_ss_deferred_registration = c ? registration : 0;
        g_ss_deferred_capable = capable;
        pthread_mutex_unlock(&g_ss_lock);
        if (capable_out) *capable_out = capable;
        return c;
    }
    while (g_ss_publishing) pthread_cond_wait(&g_ss_publish_cv, &g_ss_lock);
    g_ss = c;
    /* A gate-off Hello still leaves a registered connection we may renegotiate; it is not usable until then. */
    g_ss_state = capable;
    g_ss_connection = c ? connection : 0;
    g_ss_registration = c ? registration : 0;
    g_ss_epoch++;
    g_ss_retry_after_ns = 0;
    nvmtl_ss_bindings_invalidate_locked();
    const uint64_t epoch = g_ss_epoch;
    pthread_mutex_unlock(&g_ss_lock);
    if (c) nvmtl_ss_log_once("phx surf-share: adopted the RADV N48N connection");
    if (c) nvmtl_ss_evidence_line(0, connection, epoch,
                                  "phx surf-evidence: pid=%d op=adopt conn=%llu reg=%llu epoch=%llu capable=%d",
                                  (int)getpid(), (unsigned long long)connection,
                                  (unsigned long long)registration, (unsigned long long)epoch, capable);
    return c;
}

/* Refresh the borrowed view from the process registry and record whether THIS connection is capable. Called with
 * g_ss_lock held: the non-recursive mutex makes an unlocked variant unsafe in bind/publish/release. */
static phx_ss_client *nvmtl_ss_borrowed_client_locked(void)
{
    phx_ss_client *c = phx_ss_process_client();
    if (c && g_ss != c) { g_ss = c; g_ss_state = phx_ss_capable(c) ? 1 : 0; }
    return c;
}

/* Returns 1 when (connection, registration) names THIS live registration. A zero registration from a legacy caller
 * (offline seam) matches by connection. */
static int nvmtl_ss_identity_matches_locked(uint64_t connection, uint64_t registration)
{
    if (!g_ss || !g_ss_connection) return 0;
    if (connection && connection != g_ss_connection) return 0;
    if (registration && registration != g_ss_registration) return 0;
    return 1;
}

/* Mesa passes the exact (connection, registration) being destroyed. A different lifetime's close must not clear
 * this one's provider, registration or submit tickets, even when a later context reused the numeric io_connect_t. */
static void nvmtl_ss_provider_clear_locked(uint64_t connection, uint64_t registration)
{
    if (!nvmtl_ss_identity_matches_locked(connection, registration)) {
        if (connection && g_ss_connection) return;
    }
    /* Close the admission gate first: an in-flight publication cannot be re-pointed at a replacement connection. */
    /* The hook-safe variant must defer; a normal close can clear tickets synchronously after the gate. */
    const int reentrant = nvmtl_ss_reentrant_publisher();
    g_ss_deferred_clear = reentrant;
    g_ss_deferred_clear_tickets = reentrant;
    g_ss = NULL;
    g_ss_state = 0;
    g_ss_connection = 0;
    g_ss_registration = 0;
    g_ss_epoch++;
    g_ss_retry_after_ns = 0;   /* a replacement connection may be retried immediately */
    nvmtl_ss_bindings_invalidate_locked();
    // Drop the process registration before the owner (RADV) closes this io_connect_t.
    if (!reentrant) phx_ss_adopt_process_client(NULL);
    /* No exact-receipt publication may survive the closing connection, even if an older copy/mark caller kept a
     * generation/ticket pair in the process-wide ring. */
    if (!reentrant) phx_ss_clear_submits();
    nvmtl_ss_log_once("phx surf-share: connection registration cleared before close");
}

void nvmtl_ss_provider_clear_for_test(uint64_t connection, uint64_t registration)
{
    nvmtl_ss_provider_clear_locked(connection, registration);
}

static void nvmtl_ss_provider_clear(uint64_t connection, uint64_t registration)
{
    pthread_mutex_lock(&g_ss_lock);
    if (nvmtl_ss_reentrant_publisher()) {
        /* Hook already runs under g_ss_lock; record the auditable deferred change without re-locking. */
        nvmtl_ss_provider_clear_locked(connection, registration);
        pthread_mutex_unlock(&g_ss_lock);
        return;
    }
    while (g_ss_publishing) pthread_cond_wait(&g_ss_publish_cv, &g_ss_lock);
    /* RADV calls this immediately BEFORE IOServiceClose. Wait for the ONE in-flight re-Hello on THIS numeric
     * connection: its client pointer and port belong to the connection the owner is about to close, and letting the
     * close overtake it could route the call to a reused port name. This wait happens BEFORE the identity check:
     * a replacement lifetime may already have been adopted (so g_ss_connection names it instead), but the Hello in
     * flight still targets the port being closed. The waiter releases g_ss_lock, so the Hello can finish and be
     * discarded by its own post-check; the replacement registration is never touched. The same thread never waits on
     * itself. */
    while (g_ss_retrying && g_ss_retry_connection == connection &&
           !(g_ss_publishing && pthread_equal(pthread_self(), g_ss_publish_thread)) &&
           !pthread_equal(pthread_self(), g_ss_retry_thread))
        pthread_cond_wait(&g_ss_retry_cv, &g_ss_lock);
    /* Only the exact lifetime may clear the registration; a late clear of a replaced one is a no-op here. */
    if (!nvmtl_ss_identity_matches_locked(connection, registration)) {
        pthread_mutex_unlock(&g_ss_lock);
        return;
    }
    nvmtl_ss_provider_clear_locked(connection, registration);
    pthread_mutex_unlock(&g_ss_lock);
}

uint64_t nvmtl_ss_connection(void)
{
    pthread_mutex_lock(&g_ss_lock);
    const uint64_t connection = g_ss_connection;
    pthread_mutex_unlock(&g_ss_lock);
    return connection;
}

uint64_t nvmtl_ss_epoch(void)
{
    return atomic_load_explicit(&g_ss_epoch, memory_order_acquire);
}

uint64_t nvmtl_surf_share_bindings_gen(void)
{
    return atomic_load_explicit(&g_ss_bindings_gen, memory_order_acquire);
}

uint64_t nvmtl_ss_registration(void)
{
    pthread_mutex_lock(&g_ss_lock);
    const uint64_t registration = g_ss_registration;
    pthread_mutex_unlock(&g_ss_lock);
    return registration;
}

/* Provider ABI v3 live reads. Mesa asks these at the actual import/wrap point instead of trusting the capability
 * it saw at connection creation, so a same-connection renegotiation is visible and a reused io_connect_t number or
 * a cleared registration is not. They take only g_ss_lock and never call back into Mesa. */
static uint64_t nvmtl_ss_provider_registration_epoch(uint64_t connection, uint64_t registration)
{
    pthread_mutex_lock(&g_ss_lock);
    const int match = nvmtl_ss_identity_matches_locked(connection, registration);
    const uint64_t epoch = match ? g_ss_epoch : 0;
    pthread_mutex_unlock(&g_ss_lock);
    return epoch;
}

static int nvmtl_ss_provider_authorized(uint64_t connection, uint64_t registration)
{
    pthread_mutex_lock(&g_ss_lock);
    const int match = nvmtl_ss_identity_matches_locked(connection, registration);
    const int capable = match && g_ss_state == 1 && g_ss && phx_ss_capable(g_ss);
    pthread_mutex_unlock(&g_ss_lock);
    return capable ? 1 : 0;
}

/* A submit carries exactly the surface/plane/generation its producer supplies.
 * No all-surface broadcast: interleaved frames must never borrow each other's
 * ticket, and the kernel still rejects old/cross-surface tickets on ARM. */
void nvmtl_ss_provider_note_submit_for(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation)
{
    if (seq && surfaceID && generation)
        phx_ss_note_submit_for_surface(seq, surfaceID, plane, generation);
}

int nvmtl_ss_note_submit_transaction(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation)
{
    // The transaction's target is explicit. A normal submit with no surface target, a failed/early-returned submit,
    // or an unknown generation records no ticket; no caller may fall back to the global newest sequence.
    if (!seq || !surfaceID || !generation || plane != 0) return 0;
    nvmtl_ss_provider_note_submit_for(seq, surfaceID, plane, generation);
    return 1;
}

/* Called from the plugin once libvulkan_radeon is dlopened. Missing symbol or a
 * different ABI version leaves the old path intact: no connection is borrowed. */
void nvmtl_surf_share_register_provider(void *icd_handle)
{
    if (!icd_handle || g_ss_provider_installed) return;
    if (!nvmtl_ss_process_allowed()) return;
    nvmtl_ss_available_fn available = (nvmtl_ss_available_fn)dlsym(icd_handle, "radv_darwin_surf_share_available");
    g_ss_set_provider = (nvmtl_ss_set_provider_fn)dlsym(icd_handle, "radv_darwin_surf_share_set_provider");
    nvmtl_ss_declare_target_fn declare = (nvmtl_ss_declare_target_fn)dlsym(icd_handle, "radv_darwin_surf_share_declare_target");
    nvmtl_ss_clear_target_fn clear = (nvmtl_ss_clear_target_fn)dlsym(icd_handle, "radv_darwin_surf_share_clear_target");
    nvmtl_ss_submit_receipt_fn receipt = (nvmtl_ss_submit_receipt_fn)dlsym(icd_handle, "radv_darwin_surf_share_submit_receipt");
    /* Additive: absent on an older dylib, in which case the host path imports an ordinary Host Bo. */
    g_ss_nominate = (nvmtl_ss_nominate_fn)dlsym(icd_handle, "radv_darwin_surf_share_nominate_host_bo_v2");
    g_ss_clear_nominate = (nvmtl_ss_clear_nominate_fn)dlsym(icd_handle, "radv_darwin_surf_share_clear_host_bo_v2");
    g_ss_import_result = (nvmtl_ss_import_result_fn)dlsym(icd_handle, "radv_darwin_surf_share_host_import_result");
    g_ss_nominate_available = g_ss_nominate && g_ss_clear_nominate && g_ss_import_result;
    g_ss_nominate_resolved = g_ss_nominate_available;
    /* Version 3 adds lifetime-keyed registration and the live epoch/authorization reads. An older dylib (v2 or
     * absent) keeps the old path: no connection is borrowed and the ordinary Host Bo is imported. */
    if (!available || !g_ss_set_provider || !declare || !clear || !receipt || available() != 3) {
        g_ss_set_provider = NULL;
        nvmtl_ss_log_once("phx surf-share: RADV provider ABI absent - old path");
        return;
    }
    memset(&g_ss_provider, 0, sizeof(g_ss_provider));
    g_ss_provider.version = 3;
    g_ss_provider.adopt_connection = nvmtl_ss_provider_adopt;
    g_ss_provider.clear_registration = nvmtl_ss_provider_clear;
    g_ss_provider.note_submit = nvmtl_ss_provider_note_submit_for;
    g_ss_provider.registration_epoch = nvmtl_ss_provider_registration_epoch;
    g_ss_provider.authorized = nvmtl_ss_provider_authorized;
    g_ss_set_provider(&g_ss_provider);
    g_ss_provider_installed = 1;
    if (!nvmtl_ss_ticket_hooks_installed) {
        // Only a versioned provider with the one-shot declare/receipt ABI can fence a frame. The call sequence
        // stays under nvmtl_submit_mutex; no global newest ticket is used.
        nvmtl_ss_declare_target = declare;
        nvmtl_ss_clear_target = clear;
        nvmtl_ss_submit_receipt = receipt;
        nvmtl_ss_ticket_hooks_installed = 1;
    }
    nvmtl_ss_log_once("phx surf-share: provider registered with RADV");
}

/* A cached export is valid only for the registration that made it. Caller holds g_ss_lock. */
static struct nvmtl_ss_binding *binding_locked(uint32_t surfaceID)
{
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++)
        if (g_ss_bindings[i].surfaceID == surfaceID && g_ss_bindings[i].connection == g_ss_connection &&
            g_ss_bindings[i].epoch == g_ss_epoch)
            return &g_ss_bindings[i];
    return NULL;
}

int nvmtl_surf_share_on(void)
{
    phx_ss_client *c;
    uint64_t epoch, connection, registration, now;

    pthread_mutex_lock(&g_ss_lock);
    if (g_ss_state == 1) {
        pthread_mutex_unlock(&g_ss_lock);
        return 1;
    }

    /* Opt-in: the shared service changes who owns the backing, so it is never chosen by default. */
    if (!nvmtl_ss_process_allowed()) {
        const int was = g_ss_state;
        if (g_ss_state < 0) g_ss_state = 0;
        pthread_mutex_unlock(&g_ss_lock);
        if (was < 0) {
            const char *e = getenv("NVMTL_PHX_SURFSHARE");
            if (e && e[0] == '1')
                nvmtl_ss_log_once("phx surf-share: scoped off for process '%s' (global conf default) - old path",
                                  getprogname() ? getprogname() : "?");
            else
                nvmtl_ss_log_once("phx surf-share: off (NVMTL_PHX_SURFSHARE unset) - old path");
        }
        return 0;
    }

    /* The process's registered connection, if RADV has opened one. It may be the incapable client retained from a
     * Hello that ran while the runtime gate was still 0; capability is re-read, never assumed from existence. */
    c = nvmtl_ss_borrowed_client_locked();
    if (c && phx_ss_capable(c)) {
        g_ss = c;
        g_ss_state = 1;
        pthread_mutex_unlock(&g_ss_lock);
        return 1;
    }
    if (!c) {
        /* No connection yet: stay undecided and let a later bind look again after RADV registers one. */
        const uint64_t epoch = g_ss_epoch;
        pthread_mutex_unlock(&g_ss_lock);
        /* Evidence is default-off; when a trial opts in, this names WHY the bind took the old path, so a silent
         * fallback can never be read as a share. It changes no decision and makes no selector-23 call. */
        nvmtl_ss_evidence_line(0, 0, epoch,
                               "phx surf-evidence: pid=%d op=on-deferred reason=no-client retry_after_ns=0 "
                               "conn=0 epoch=%llu", (int)getpid(), (unsigned long long)epoch);
        return 0;
    }

    /* A concurrent caller is already renegotiating: wait for its Hello instead of sending a parallel one. */
    while (g_ss_retrying) pthread_cond_wait(&g_ss_retry_cv, &g_ss_lock);
    if (g_ss_state == 1) {
        pthread_mutex_unlock(&g_ss_lock);
        return 1;
    }
    c = nvmtl_ss_borrowed_client_locked();
    if (c && phx_ss_capable(c)) {
        g_ss = c;
        g_ss_state = 1;
        pthread_mutex_unlock(&g_ss_lock);
        return 1;
    }

    /* Rate limit: a bind-heavy frame path must not turn into a Hello storm. The attempt is recorded before the
     * I/O, so parallel callers that arrive after this point also fall back instead of queueing a second attempt. */
    now = nvmtl_ss_now_ns();
    if (now < g_ss_retry_after_ns) {
        const uint64_t deadline = g_ss_retry_after_ns;
        const uint64_t connection_now = g_ss_connection;
        const uint64_t registration_now = g_ss_registration;
        const uint64_t epoch_now = g_ss_epoch;
        pthread_mutex_unlock(&g_ss_lock);
        /* The rate-limit fallback is silent by design on the frame path. For a bounded trial it is the decisive
         * early-exit reason: name it (default-off evidence) so "no export" is distinguishable from "not attempted".
         * `retry_after_ns` is the SAME CLOCK_MONOTONIC deadline the next on() will compare against. The full
         * conn/reg/epoch triple is emitted so the readiness gate can bind this window to the exact lifetime. */
        nvmtl_ss_evidence_line(0, connection_now, epoch_now,
                               "phx surf-evidence: pid=%d op=on-deferred reason=rate-limit retry_after_ns=%llu "
                               "conn=%llu reg=%llu epoch=%llu", (int)getpid(), (unsigned long long)deadline,
                               (unsigned long long)connection_now, (unsigned long long)registration_now,
                               (unsigned long long)epoch_now);
        return 0;
    }
    g_ss_retry_after_ns = now + g_ss_retry_interval_ns;
    g_ss_retrying = 1;
    g_ss_retry_thread = pthread_self();
    epoch = g_ss_epoch;
    connection = g_ss_connection;
    registration = g_ss_registration;
    g_ss_retry_connection = connection;
    pthread_mutex_unlock(&g_ss_lock);

    /* Preflight immediately before the I/O: the identity captured above must still be the live one. A close/adopt
     * that already ran cannot be discovered only from the reply; the call is not made at all. The owner's close
     * additionally waits for this retry (nvmtl_ss_provider_clear), so IOServiceClose cannot overtake the call. */
    pthread_mutex_lock(&g_ss_lock);
    const int still = g_ss == c && g_ss_state != 1 && g_ss_connection == connection &&
                      g_ss_registration == registration && g_ss_epoch == epoch && !g_ss_deferred_clear &&
                      !g_ss_deferred_client;
    pthread_mutex_unlock(&g_ss_lock);

    const int capable = still ? phx_ss_renegotiate(c) : 0;   /* Hello on the SAME connection; opens/closes nothing */

    pthread_mutex_lock(&g_ss_lock);
    g_ss_retrying = 0;
    g_ss_retry_thread = 0;
    g_ss_retry_connection = 0;
    pthread_cond_broadcast(&g_ss_retry_cv);
    /* Accept the grant only if the registration did not change while the Hello was in flight. A close/re-adopt in
     * that window means the reply belongs to a connection that is no longer registered. */
    const int accepted = capable && g_ss == c && g_ss_connection == connection &&
                         g_ss_registration == registration && g_ss_epoch == epoch && !g_ss_deferred_clear &&
                         !g_ss_deferred_client;
    if (accepted) {
        g_ss_state = 1;
        /* The gate-off lifetime's bindings (none can exist: EXPORT was refused) and submit receipts must not be
         * carried into the capable lifetime; the epoch is the registration identity both are keyed by. */
        g_ss_epoch++;
        nvmtl_ss_bindings_invalidate_locked();
        nvmtl_ss_log_once("phx surf-share: capability became available on the existing N48N connection");
    }
    const int state = g_ss_state;
    const uint64_t result_epoch = g_ss_epoch;
    const uint64_t retry_after = g_ss_retry_after_ns;
    pthread_mutex_unlock(&g_ss_lock);
    /* One bounded evidence line per ATTEMPT (not per frame): the Hello's outcome and the deadline the throttle
     * recorded. An accepted grant bumps the epoch, so the successful line names the new epoch; a refusal keeps the
     * identity the attempt targeted. Nothing here is authority and the decision above is already final. */
    if (accepted) {
        nvmtl_ss_evidence_line(0, connection, result_epoch,
                               "phx surf-evidence: pid=%d op=on-capable result=1 conn=%llu reg=%llu epoch=%llu "
                               "retry_after_ns=%llu", (int)getpid(), (unsigned long long)connection,
                               (unsigned long long)registration, (unsigned long long)result_epoch,
                               (unsigned long long)retry_after);
    } else {
        const char *reason = !still ? "not-live" : (capable ? "registration-changed" : "gate-off");
        nvmtl_ss_evidence_line(0, connection, epoch,
                               "phx surf-evidence: pid=%d op=on-attempt result=0 reason=%s conn=%llu reg=%llu "
                               "epoch=%llu retry_after_ns=%llu", (int)getpid(), reason,
                               (unsigned long long)connection, (unsigned long long)registration,
                               (unsigned long long)epoch, (unsigned long long)retry_after);
    }
    return state;
}

#ifdef NVMTL_SS_TEST
/* Offline drills only: make the throttle deterministic and observe the cached state. Production never calls these. */
void nvmtl_ss_test_set_retry_interval(uint64_t ns)
{
    pthread_mutex_lock(&g_ss_lock);
    g_ss_retry_interval_ns = ns;
    pthread_mutex_unlock(&g_ss_lock);
}
/* Drive the clock the throttle reads; NULL restores CLOCK_MONOTONIC. Set before the drill's first bind and clear
 * when it ends so a later fixture in the same process uses the real clock. */
void nvmtl_ss_test_set_now(uint64_t (*fn)(void))
{
    g_ss_test_now_ns = fn;
}
void nvmtl_ss_test_reset_retry(void)
{
    pthread_mutex_lock(&g_ss_lock);
    g_ss_retry_after_ns = 0;
    pthread_mutex_unlock(&g_ss_lock);
}
int nvmtl_ss_test_state(void)
{
    pthread_mutex_lock(&g_ss_lock);
    const int state = g_ss_state;
    pthread_mutex_unlock(&g_ss_lock);
    return state;
}
void nvmtl_ss_test_clear_registration(uint64_t connection, uint64_t registration)
{
    nvmtl_ss_provider_clear(connection, registration);
}
#endif

/* The IOSurface fourccs the kext's formatFromFourcc() accepts, in its order. A format outside this set has no
 * shared representation: binding it would be refused (BadArgument) and the caller would log a refusal per surface
 * for no reason, so it is mapped to 0 here and bind() is skipped by its caller. */
uint32_t nvmtl_surf_share_fourcc(uint32_t f)
{
    switch (f) {
    case 0x42475241u: return 1u;   /* 'BGRA' -> PHXN_SS_FMT_BGRA8 */
    case 0x52474241u: return 2u;   /* 'RGBA' -> PHXN_SS_FMT_RGBA8 */
    case 0x6C313072u: return 3u;   /* 'l10r' ARGB2101010 -> PHXN_SS_FMT_BGR10A2 */
    case 0x78663230u:              /* 'xf20' biplanar 10-bit */
    case 0x78343230u: return 4u;   /* 'x420' -> PHXN_SS_FMT_P010 */
    default:          return 0u;
    }
}

int nvmtl_surf_share_bind(uint32_t surfaceID, uint32_t plane, uint32_t format, uint32_t width, uint32_t height,
                          uint32_t pitch, uint64_t length)
{
    if (!surfaceID || plane != 0 || !format || !width || !height || !pitch || !length || !nvmtl_surf_share_on())
        return -1;   /* plane 0 only and a known format: v1 has no independent plane-1 geometry to check */

    pthread_mutex_lock(&g_ss_lock);
    struct nvmtl_ss_binding *slot = binding_locked(surfaceID);
    if (slot) {
        if (slot->width == width && slot->height == height && slot->pitch == pitch &&
            slot->length == length && slot->format == format) {
            pthread_mutex_unlock(&g_ss_lock);
            return 0;   /* already bound on THIS registration with identical geometry */
        }
        /* Same IOSurface id with a different geometry/format: a resize or
         * backing reallocation. Release the stale export first so the slot is
         * re-exported for the new backing and no stale cookie/geometry is
         * ever handed to the native present path. */
        struct nvmtl_ss_binding stale = *slot;
        *slot = (struct nvmtl_ss_binding){0};
        nvmtl_ss_recount_live_locked();
        atomic_fetch_add_explicit(&g_ss_bindings_gen, 1u, memory_order_release);
        phx_ss_client *stale_c = nvmtl_ss_borrowed_client_locked();
        pthread_mutex_unlock(&g_ss_lock);
        if (stale_c && stale.bo && phx_ss_release(stale_c, stale.bo) == PHX_SS_C_OK)
            atomic_fetch_add_explicit(&g_ss_releases_total, 1ull, memory_order_release);
        pthread_mutex_lock(&g_ss_lock);
        slot = NULL;
    }
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++)
        if (!g_ss_bindings[i].surfaceID) { slot = &g_ss_bindings[i]; break; }
    if (!slot) {
        /* No free slot: a previous registration's entries may still be present because it was closed without a
         * provider clear. Reclaim only entries that no longer match this registration. */
        for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++)
            if (g_ss_bindings[i].surfaceID &&
                (g_ss_bindings[i].connection != g_ss_connection || g_ss_bindings[i].epoch != g_ss_epoch)) {
                slot = &g_ss_bindings[i]; break;
            }
    }
    phx_ss_client *c = nvmtl_ss_borrowed_client_locked();
    const uint64_t connection = g_ss_connection;
    const uint64_t epoch = g_ss_epoch;
    pthread_mutex_unlock(&g_ss_lock);
    if (!slot || !c) return -1;

    uint64_t cookie = 0;
    uint32_t bo = 0, status = 0;
    const int r = phx_ss_export(c, surfaceID, plane, format, width, height, pitch, 0, length,
                                PHX_SS_C_PERM_READ | PHX_SS_C_PERM_WRITE, &cookie, &bo, &status);
    if (r != PHX_SS_C_OK) {
        static unsigned n;
        if (n++ < 8) nvmtl_ss_log_once("phx surf-share: surface %u export refused (%d/%u)", surfaceID, r, status);
        /* Counts only: [0] reason (1 share entry, 2 share ref, 3 BoTable BO), [1] occupancy, [2] cap, [3] live
         * entries at an entry-table refusal. This names WHICH bound refused; the status code alone (NoResources)
         * cannot distinguish them. used-live is the revoked-but-unreleased backlog. No cookie/address/content.
         * A refusal goes through the lifetime-keyed refusal channel: when every surface bucket is already taken,
         * the surface that is refused is a new one that would otherwise have no bucket at all. */
        nvmtl_ss_evidence_refusal(connection, epoch,
                                  "phx surf-evidence: pid=%d op=export-refused surface=%u plane=%u result=%d "
                                  "status=%u reason=%u used=%u live=%u livecap=%u cap=%u conn=%llu epoch=%llu",
                                  (int)getpid(), surfaceID, plane, r, status, phx_ss_last_reserved(c, 0),
                                  phx_ss_last_reserved(c, 1), phx_ss_last_reserved(c, 3),
                                  phx_ss_has_livediag(c), phx_ss_last_reserved(c, 2),
                                  (unsigned long long)connection, (unsigned long long)epoch);
        return -1;
    }
    atomic_fetch_add_explicit(&g_ss_exports_total, 1ull, memory_order_release);
    pthread_mutex_lock(&g_ss_lock);
    /* The registration can change while export is outside the lock, and a concurrent bind of a DIFFERENT surface
     * can claim this very slot. Accept only a slot that is still free or still holds a superseded registration's
     * entry; refuse to overwrite a live binding (the old guard only looked for a duplicate of THIS surface, so the
     * losing surface overwrote the winner and its grant leaked). */
    int keep = 1, alreadyBound = 0;
    const int sameRegistration =
        g_ss == c && g_ss_connection == connection && g_ss_epoch == epoch && g_ss_state == 1;
    if (!sameRegistration) {
        keep = 0;   /* the export belongs to a registration that is no longer live: never cache it */
    } else if (binding_locked(surfaceID)) {
        keep = 0;   /* a concurrent bind of this same surface won: ours is a redundant grant */
        alreadyBound = 1;
    } else if (slot->surfaceID && slot->connection == connection && slot->epoch == epoch) {
        keep = 0;   /* a concurrent bind of a different surface claimed this slot in this registration */
    }
    if (keep) {
        slot->surfaceID = surfaceID;
        slot->bo = bo;
        slot->length = length;
        slot->cookie = cookie;
        slot->width = width;
        slot->height = height;
        slot->pitch = pitch;
        slot->format = format;
        slot->connection = connection;
        slot->epoch = epoch;
        slot->refs = 0;   /* a reclaimed stale slot must not inherit the dead registration's wrapper count */
        nvmtl_ss_recount_live_locked();
        atomic_fetch_add_explicit(&g_ss_bindings_gen, 1u, memory_order_release);
    }
    pthread_mutex_unlock(&g_ss_lock);

    if (!keep) {
        /* This handle was exported by THIS connection, so only this connection may retire it. A slot that now
         * belongs to another surface's binding is left untouched. */
        if (phx_ss_release(c, bo) == PHX_SS_C_OK)
            atomic_fetch_add_explicit(&g_ss_releases_total, 1ull, memory_order_release);
        return alreadyBound ? 0 : -1;
    }
    nvmtl_ss_log_once("phx surf-share: surface %u plane %u exported (bo %u, %llu bytes, cookie=%llu, "
                      "live=%u/%u)", surfaceID, plane, bo, (unsigned long long)length,
                      (unsigned long long)cookie, nvmtl_surf_share_live_count(),
                      (unsigned)NVMTL_SS_MAX_SURFACES);
    nvmtl_ss_evidence_line(surfaceID, connection, epoch,
                           "phx surf-evidence: pid=%d op=export surface=%u plane=%u fmt=%u %ux%u pitch=%u "
                           "len=%llu bo=%u conn=%llu epoch=%llu cookie=%llu live=%u cap=%u", (int)getpid(),
                           surfaceID, plane, format, width, height, pitch, (unsigned long long)length, bo,
                           (unsigned long long)connection, (unsigned long long)epoch,
                           (unsigned long long)cookie, nvmtl_surf_share_live_count(),
                           (unsigned)NVMTL_SS_MAX_SURFACES);
    return 0;
}

/* ARM one produced version and publish the exact ticket the kernel acknowledged. This is the production bridge from
 * the GPU completion mark to the fence: without COMPOSITE the fence never reaches Composited and the display path has
 * no version it may name. ARM/COMPOSITE are two calls so the seq we publish is the one the kernel returned after
 * binding the ticket to THIS connection, the surface object and its backing generation -- not a seq guessed from
 * this process's counter. `generation` is the registry generation the caller actually wrote; 0 selects the legacy
 * newest-per-surface behaviour for old callers/tests only. */
/* One publication is one protected operation: validate the receipt/binding, keep the borrowed client alive, and
 * make ARM + COMPOSITE while the registration cannot be closed or replaced underneath it. clear/adopt wait for
 * g_ss_publishing before touching g_ss/g_ss_connection, so an in-flight publication finishes on the connection that
 * submitted its ticket instead of being re-pointed at a replacement client. */
static int nvmtl_surf_share_publish_locked(uint32_t surfaceID, uint32_t plane, uint64_t seq,
                                            const nvmtl_ss_publish_receipt_t *receipt, uint64_t *seqOut)
{
    int rc = -1;
    uint64_t acked = 0;
    uint32_t state = 0, status = 0, compState = 0;
    phx_ss_client *c = NULL;
    int clear_tickets = 0;
    phx_ss_client *deferred_client = NULL;
    g_ss_publishing++;
    g_ss_publish_active = 1;
    g_ss_publish_thread = pthread_self();
    /* Freeze the concrete borrowed client at entry, before any hook can switch registration. Never query the
     * process global again in this operation: an adopt from another thread may replace the global registration,
     * but the old receipt belongs to the client and connection captured here. */
    if (!surfaceID || !seq || g_ss_state != 1 || !g_ss) goto out;
    c = g_ss;
    if (receipt) {
        /* The numeric io_connect_t alone is not registration identity: close/reopen may reuse the number. The epoch
         * captured with the submit receipt must still be the live provider registration. */
        if (g_ss_connection != receipt->connection || g_ss_epoch != receipt->epoch ||
            g_ss_deferred_clear || g_ss_deferred_client)
            goto out;
        /* Validate the exact ticket while the registration is still ours. A second ticket for this generation is
         * not a substitute for the caller's receipt. Nothing here records a new ticket: a late completion must not
         * re-note a possibly revoked receipt into a replacement connection's ring. */
        if (!phx_ss_submit_recorded(receipt->seq, receipt->surfaceID, receipt->plane, receipt->generation)) goto out;
        seq = receipt->seq;
        surfaceID = receipt->surfaceID;
        plane = receipt->plane;
    }
    if (!binding_locked(surfaceID)) goto out;
    if (!c || g_ss != c || g_ss_state != 1) goto out;
    if (nvmtl_ss_test_after_validate) nvmtl_ss_test_after_validate(g_ss_connection);
    /* A reentrant close/re-register deferred at the boundary invalidates this operation before the first selector
     * call. It is applied on return; the caller keeps the copy/mark path. */
    if (g_ss_deferred_clear || g_ss_deferred_client || g_ss != c || g_ss_state != 1) goto out;

    const uint64_t armConnection = g_ss_connection;
    const uint64_t armEpoch = g_ss_epoch;
    const int arm = phx_ss_arm_acked(c, surfaceID, plane, seq, &state, &status, &acked);
    if (arm != PHX_SS_C_OK) {
        static unsigned n;
        if (n++ < 8) nvmtl_ss_log_once("phx surf-share: surface %u arm of seq %llu refused (%d/%u)", surfaceID,
                                       (unsigned long long)seq, arm, status);
        nvmtl_ss_evidence_line(surfaceID, armConnection, armEpoch,
                               "phx surf-evidence: pid=%d op=arm surface=%u plane=%u seq=%llu result=%d "
                               "state=%u status=%u ack=%llu conn=%llu epoch=%llu reason=%u used=%u pending=%u "
                               "slots=%u", (int)getpid(), surfaceID, plane, (unsigned long long)seq, arm, state,
                               status, (unsigned long long)acked, (unsigned long long)armConnection,
                               (unsigned long long)armEpoch, phx_ss_last_reserved(c, 0),
                               phx_ss_last_reserved(c, 1), phx_ss_last_reserved(c, 2),
                               phx_ss_last_reserved(c, 3));
        goto out;
    }
    /* Publish ONLY the exact ticket the kernel acknowledged. An empty or mismatched ACK is an ABI violation, not a
     * version: falling back to a guessed seq would publish a fence the service never bound. */
    if (!acked || acked != seq) {
        static unsigned n;
        if (n++ < 8) nvmtl_ss_log_once("phx surf-share: surface %u arm ACK mismatch (local %llu, ack %llu)",
                                       surfaceID, (unsigned long long)seq, (unsigned long long)acked);
        nvmtl_ss_evidence_line(surfaceID, armConnection, armEpoch,
                               "phx surf-evidence: pid=%d op=arm surface=%u plane=%u seq=%llu result=ack-mismatch "
                               "state=%u status=%u ack=%llu conn=%llu epoch=%llu", (int)getpid(), surfaceID,
                               plane, (unsigned long long)seq, state, status, (unsigned long long)acked,
                               (unsigned long long)armConnection, (unsigned long long)armEpoch);
        goto out;
    }
    /* Time-sampled mode chooses this generation once, so ARM/READY/COMPOSITE are recorded together or not at all.
     * The decision is a no-op when sampling is off (default) and never affects ARM/COMPOSITE themselves. */
    nvmtl_ss_evidence_group(surfaceID, armConnection, armEpoch, seq);
    nvmtl_ss_evidence_line_seq(surfaceID, armConnection, armEpoch, seq,
                           "phx surf-evidence: pid=%d op=arm surface=%u plane=%u seq=%llu result=0 "
                           "state=%u status=%u ack=%llu conn=%llu epoch=%llu", (int)getpid(), surfaceID, plane,
                           (unsigned long long)seq, state, status, (unsigned long long)acked,
                           (unsigned long long)armConnection, (unsigned long long)armEpoch);
    if (nvmtl_ss_evidence() || nvmtl_ss_unified()) {
        /* Read-only same-client query, opt-in only: proves READY names this exact version on the backing this
         * registration holds. It never changes publish success, fallback or ownership. */
        uint32_t readyState = 0, readyStatus = 0;
        const int ready = phx_ss_ready(c, surfaceID, plane, seq, &readyState, &readyStatus);
        nvmtl_ss_evidence_line_seq(surfaceID, armConnection, armEpoch, seq,
                               "phx surf-evidence: pid=%d op=ready surface=%u plane=%u seq=%llu result=%d "
                               "state=%u status=%u conn=%llu epoch=%llu", (int)getpid(), surfaceID, plane,
                               (unsigned long long)seq, ready, readyState, readyStatus,
                               (unsigned long long)armConnection, (unsigned long long)armEpoch);
    }
    if (nvmtl_ss_test_after_arm) nvmtl_ss_test_after_arm(g_ss_connection);
    /* Same rule after ARM: the deferred registration change cannot redirect COMPOSITE to a replacement client. */
    if (g_ss_deferred_clear || g_ss_deferred_client || g_ss != c || g_ss_state != 1) goto out;
    const int comp = phx_ss_composite(c, surfaceID, plane, seq, &compState, &status);
    if (comp != PHX_SS_C_OK) {
        static unsigned n;
        if (n++ < 8) nvmtl_ss_log_once("phx surf-share: surface %u composite of seq %llu refused (%d/%u)", surfaceID,
                                       (unsigned long long)seq, comp, status);
        nvmtl_ss_evidence_line(surfaceID, armConnection, armEpoch,
                               "phx surf-evidence: pid=%d op=composite surface=%u plane=%u seq=%llu result=%d "
                               "state=%u status=%u conn=%llu epoch=%llu", (int)getpid(), surfaceID, plane,
                               (unsigned long long)seq, comp, compState, status,
                               (unsigned long long)armConnection, (unsigned long long)armEpoch);
        goto out;
    }
    nvmtl_ss_sample_composited(surfaceID, armConnection, armEpoch, seq);
    nvmtl_ss_evidence_line_seq(surfaceID, armConnection, armEpoch, seq,
                           "phx surf-evidence: pid=%d op=composite surface=%u plane=%u seq=%llu result=0 "
                           "state=%u status=%u conn=%llu epoch=%llu", (int)getpid(), surfaceID, plane,
                           (unsigned long long)seq, compState, status,
                           (unsigned long long)armConnection, (unsigned long long)armEpoch);
    if (seqOut) *seqOut = seq;
    rc = 0;
out:
    /* A reentrant close/re-register was recorded rather than allowed to swap the client mid-operation. Apply it
     * only now, once the caller's ARM/COMPOSITE are no longer in flight. */
    clear_tickets = g_ss_deferred_clear_tickets;
    deferred_client = g_ss_deferred_client;
    /* Return the auditable deferred registration change to the ordinary registration path only after the gate is
     * released; no late completion may re-note the old receipt into a replacement connection's ticket ring. */
    nvmtl_ss_apply_deferred_locked();
    g_ss_publish_active = 0;
    g_ss_publishing--;
    pthread_cond_signal(&g_ss_publish_cv);
    pthread_mutex_unlock(&g_ss_lock);
    if (clear_tickets) phx_ss_clear_submits();
    if (deferred_client) phx_ss_adopt_process_client((phx_ss_client *)deferred_client);
    return rc;
}

/* Legacy publish path: retain the exact-generation lookup for old callers/offline tests. The producer path must use
 * nvmtl_ss_publish_receipt() so it also names the submitting connection and registration epoch. */
static int nvmtl_surf_share_publish_at(uint32_t surfaceID, uint32_t plane, uint32_t generation, uint64_t *seqOut)
{
    if (seqOut) *seqOut = 0;
    if (!surfaceID || plane != 0 || !nvmtl_surf_share_on()) return -1;
    const uint64_t seq = generation
        ? phx_ss_submit_for_surface_generation(surfaceID, plane, generation)
        : phx_ss_last_submit_for_surface(surfaceID, plane, NULL);
    if (!seq) return -1;
    pthread_mutex_lock(&g_ss_lock);
    return nvmtl_surf_share_publish_locked(surfaceID, plane, seq, NULL, seqOut);
}

int nvmtl_ss_publish_receipt(const nvmtl_ss_publish_receipt_t *receipt, uint64_t *seqOut)
{
    if (seqOut) *seqOut = 0;
    if (!receipt || !receipt->connection || !receipt->epoch || !receipt->seq || !receipt->surfaceID ||
        !receipt->generation || receipt->plane != 0 || !nvmtl_surf_share_on())
        return -1;
    pthread_mutex_lock(&g_ss_lock);
    return nvmtl_surf_share_publish_locked(receipt->surfaceID, receipt->plane, receipt->seq, receipt, seqOut);
}

int nvmtl_surf_share_publish(uint32_t surfaceID, uint64_t *seqOut)
{
    return nvmtl_surf_share_publish_at(surfaceID, 0, 0, seqOut);
}

int nvmtl_ss_publish_frame(uint32_t surfaceID, uint32_t plane, uint32_t generation, uint64_t *seqOut)
{
    if (!surfaceID || !generation || plane != 0) return -1;
    return nvmtl_surf_share_publish_at(surfaceID, plane, generation, seqOut);
}

int nvmtl_surf_share_arm(uint32_t surfaceID)
{
    uint64_t seq = 0;
    return nvmtl_surf_share_publish(surfaceID, &seq);
}

int nvmtl_surf_share_release(uint32_t surfaceID)
{
    pthread_mutex_lock(&g_ss_lock);
    struct nvmtl_ss_binding *slot = binding_locked(surfaceID);
    phx_ss_client *c = nvmtl_ss_borrowed_client_locked();
    if (!slot || !c || !slot->bo) { pthread_mutex_unlock(&g_ss_lock); return -1; }
    /* Pin the exact entry: a concurrent clear/re-adopt or a second surface's fresh bind can move it before the
     * unlock. RELEASE is issued on the connection that exported this BO, and only THAT entry may be retired. */
    struct nvmtl_ss_binding taken = *slot;
    *slot = (struct nvmtl_ss_binding){0};
    nvmtl_ss_recount_live_locked();
    atomic_fetch_add_explicit(&g_ss_bindings_gen, 1u, memory_order_release);
    pthread_mutex_unlock(&g_ss_lock);

    const int r = phx_ss_release(c, taken.bo);
    if (r == PHX_SS_C_OK)
        atomic_fetch_add_explicit(&g_ss_releases_total, 1ull, memory_order_release);
    return r == PHX_SS_C_OK ? 0 : -1;
}

int nvmtl_surf_share_acquire_direct_grant(uint32_t surfaceID, nvmtl_ss_grant *grantOut)
{
    if (grantOut) memset(grantOut, 0, sizeof *grantOut);
    if (!surfaceID || !grantOut) return -1;
    pthread_mutex_lock(&g_ss_lock);
    struct nvmtl_ss_binding *slot = binding_locked(surfaceID);
    if (!slot || !slot->bo) {
        pthread_mutex_unlock(&g_ss_lock);
        return -1;
    }
    slot->refs++;
    grantOut->bo = slot->bo;
    grantOut->surfaceID = slot->surfaceID;
    grantOut->connection = slot->connection;
    grantOut->epoch = slot->epoch;
    pthread_mutex_unlock(&g_ss_lock);
    return 0;
}

int nvmtl_surf_share_release_if_unowned(uint32_t surfaceID)
{
    if (!surfaceID) return -1;
    pthread_mutex_lock(&g_ss_lock);
    struct nvmtl_ss_binding *slot = binding_locked(surfaceID);
    phx_ss_client *c = nvmtl_ss_borrowed_client_locked();
    if (!slot || !c || !slot->bo || slot->refs > 0) {
        pthread_mutex_unlock(&g_ss_lock);
        return -1;
    }
    struct nvmtl_ss_binding taken = *slot;
    *slot = (struct nvmtl_ss_binding){0};
    nvmtl_ss_recount_live_locked();
    atomic_fetch_add_explicit(&g_ss_bindings_gen, 1u, memory_order_release);
    pthread_mutex_unlock(&g_ss_lock);

    const int r = phx_ss_release(c, taken.bo);
    if (r == PHX_SS_C_OK)
        atomic_fetch_add_explicit(&g_ss_releases_total, 1ull, memory_order_release);
    return r == PHX_SS_C_OK ? 0 : -1;
}

/* The live cached grant for one surface, including the registration that exported it. binding_locked() already
 * requires the CURRENT connection and epoch, so a returned grant is live by construction. */
int nvmtl_surf_share_grant(uint32_t surfaceID, nvmtl_ss_grant *out)
{
    if (out) memset(out, 0, sizeof *out);
    if (!surfaceID || !out) return -1;
    pthread_mutex_lock(&g_ss_lock);
    const struct nvmtl_ss_binding *slot = binding_locked(surfaceID);
    if (slot && slot->bo) {
        out->bo = slot->bo;
        out->surfaceID = slot->surfaceID;
        out->connection = slot->connection;
        out->epoch = slot->epoch;
    }
    pthread_mutex_unlock(&g_ss_lock);
    return out->bo ? 0 : -1;
}

int nvmtl_surf_share_cookie(uint32_t surfaceID, uint64_t *cookieOut)
{
    if (cookieOut) *cookieOut = 0ull;
    if (!surfaceID || !cookieOut) return -1;
    pthread_mutex_lock(&g_ss_lock);
    const struct nvmtl_ss_binding *slot = binding_locked(surfaceID);
    if (slot && slot->bo && slot->cookie) {
        *cookieOut = slot->cookie;
    }
    pthread_mutex_unlock(&g_ss_lock);
    return *cookieOut ? 0 : -1;
}

/* Publish the grant for exactly one upcoming host import. The Mesa side pairs (pointer, size) with the handle and
 * echoes (handle, connection, epoch) in the import's result, so ownership is decided by that result, never by the
 * mere existence of ssBo. */
int nvmtl_surf_share_nominate_grant(const nvmtl_ss_grant *grant, const void *base, uint64_t span,
                                    uint64_t *tokenOut)
{
    if (tokenOut) *tokenOut = 0;
    if (!grant || !grant->bo || !base || !span || !g_ss_nominate_available) return -1;
    /* Re-check the exact entry right before publishing: a clear/re-adopt or a rebound surface may have moved it
     * between grant() and here. */
    int live;
    pthread_mutex_lock(&g_ss_lock);
    const struct nvmtl_ss_binding *slot = binding_locked(grant->surfaceID);
    live = slot && slot->bo == grant->bo && slot->connection == grant->connection &&
           slot->epoch == grant->epoch && grant->connection == g_ss_connection && grant->epoch == g_ss_epoch;
    pthread_mutex_unlock(&g_ss_lock);
    if (!live) return -1;
    const uint64_t token = g_ss_nominate(base, span, grant->bo, grant->connection, grant->epoch);
    if (!token) return -1;
    if (tokenOut) *tokenOut = token;
    nvmtl_ss_evidence_line(grant->surfaceID, grant->connection, grant->epoch,
                           "phx surf-evidence: pid=%d op=nominate surface=%u bo=%u conn=%llu epoch=%llu "
                           "span=%llu", (int)getpid(), grant->surfaceID, grant->bo,
                           (unsigned long long)grant->connection, (unsigned long long)grant->epoch,
                           (unsigned long long)span);
    return 0;
}

/* 0 only when the import that consumed `token` actually installed a wrapper for THIS grant's handle and the grant is
 * still the live binding of the same registration+epoch. Anything else is a fallback the caller must not own. */
int nvmtl_surf_share_claim_grant(const nvmtl_ss_grant *grant, uint64_t token)
{
    if (!grant || !grant->bo || !token || !g_ss_import_result) return -1;
    uint32_t handle = 0, wrapped = 0;
    uint64_t connection = 0, epoch = 0;
    if (g_ss_import_result(token, &handle, &connection, &epoch, &wrapped) != 0) return -1;
    nvmtl_ss_evidence_line(grant->surfaceID, connection, epoch,
                           "phx surf-evidence: pid=%d op=map surface=%u bo=%u handle=%u wrapped=%u conn=%llu "
                           "epoch=%llu", (int)getpid(), grant->surfaceID, grant->bo, handle, wrapped,
                           (unsigned long long)connection, (unsigned long long)epoch);
    if (!wrapped || handle != grant->bo || connection != grant->connection || epoch != grant->epoch) return -1;
    pthread_mutex_lock(&g_ss_lock);
    struct nvmtl_ss_binding *slot = binding_locked(grant->surfaceID);
    const int owned = slot && slot->bo == grant->bo && slot->connection == grant->connection &&
                      slot->epoch == grant->epoch && grant->connection == g_ss_connection &&
                      grant->epoch == g_ss_epoch;
    /* One wrapper now owns this grant. Two NVMTLTexture wrappers can wrap the same grant in one (connection,
     * epoch) -- a device-cache eviction or a racing wrapper creation -- and each will retire exactly its own
     * destructor. Count them so the first retire cannot drop the binding the survivor still uses. */
    if (owned) slot->refs++;
    pthread_mutex_unlock(&g_ss_lock);
    return owned ? 0 : -1;
}

/* Undo the reference a successful claim added when the nominated import itself then failed. The caller is
 * falling back to owns == 0, so the grant is not held by that buffer after all. */
static void nvmtl_ss_release_claim_ref(const nvmtl_ss_grant *grant)
{
    pthread_mutex_lock(&g_ss_lock);
    struct nvmtl_ss_binding *slot = binding_locked(grant->surfaceID);
    if (slot && slot->bo == grant->bo && slot->connection == grant->connection &&
        slot->epoch == grant->epoch && slot->refs)
        slot->refs--;
    pthread_mutex_unlock(&g_ss_lock);
}

void nvmtl_surf_share_withdraw_nomination(uint64_t token)
{
    if (token && g_ss_clear_nominate) g_ss_clear_nominate(token);
}

/* Retire exactly this grant. A buffer from an earlier registration must NOT be RELEASEed on the replacement
 * connection: BO handles are per-connection, so the number can name a different grant there (a same-numbered new
 * grant is exactly what the fixture forces). With no live-registration entry for this identity, the grant belongs
 * to the dead connection, whose close frees it; this function then touches nothing. */
int nvmtl_surf_share_retire_grant(const nvmtl_ss_grant *grant)
{
    if (!grant || !grant->bo) return -1;
    pthread_mutex_lock(&g_ss_lock);
    if (grant->connection != g_ss_connection || grant->epoch != g_ss_epoch) {
        pthread_mutex_unlock(&g_ss_lock);
        return -1;   /* dead registration: never touch the live selector */
    }
    phx_ss_client *c = NULL;
    for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++) {
        struct nvmtl_ss_binding *b = &g_ss_bindings[i];
        if (!b->surfaceID || b->bo != grant->bo || b->surfaceID != grant->surfaceID ||
            b->connection != grant->connection || b->epoch != grant->epoch)
            continue;
        /* More than one live wrapper holds this grant: this destructor retires only ITS reference. Dropping the
         * slot or calling RELEASE here would break the wrapper that is still importing/submitting over it. */
        if (b->refs > 1) {
            b->refs--;
            pthread_mutex_unlock(&g_ss_lock);
            return 0;
        }
        *b = (struct nvmtl_ss_binding){0};
        nvmtl_ss_recount_live_locked();
        atomic_fetch_add_explicit(&g_ss_bindings_gen, 1u, memory_order_release);
        c = nvmtl_ss_borrowed_client_locked();
        break;
    }
    pthread_mutex_unlock(&g_ss_lock);
    const int rr = c ? phx_ss_release(c, grant->bo) : -1;
    if (rr == PHX_SS_C_OK)
        atomic_fetch_add_explicit(&g_ss_releases_total, 1ull, memory_order_release);
    return rr == PHX_SS_C_OK ? 0 : -1;
}

void nvmtl_ss_test_set_nominate_available(int available)
{
    g_ss_nominate_available = available ? g_ss_nominate_resolved : 0;
}

int nvmtl_surf_share_import_host(uint32_t surfaceID, const void *base, uint64_t span,
                                 nvmtl_ss_host_import_fn import, void *ctx,
                                 nvmtl_ss_grant *grantOut, int *ownedOut)
{
    if (grantOut) memset(grantOut, 0, sizeof *grantOut);
    if (ownedOut) *ownedOut = 0;
    if (!import) return -1;

    nvmtl_ss_grant grant;
    uint64_t token = 0;
    const int nominated = nvmtl_surf_share_grant(surfaceID, &grant) == 0 &&
                          nvmtl_surf_share_nominate_grant(&grant, base, span, &token) == 0;
    int r = import(ctx, base, span);
    int owned = 0, claimed = 0;
    if (nominated) {
        claimed = nvmtl_surf_share_claim_grant(&grant, token) == 0;
        owned = claimed;
        nvmtl_surf_share_withdraw_nomination(token);
    }
    if (r && nominated) {
        /* The nominated attempt failed: retry the ordinary host import WITHOUT a nomination. That retry creates a
         * Host Bo (or nothing), so it can never own the canonical grant. If the failed import had already
         * reported the wrap, the reference its claim took is rolled back with it: refs must count only live
         * hb.sharedGrant holders. */
        if (claimed) nvmtl_ss_release_claim_ref(&grant);
        r = import(ctx, base, span);
        owned = 0;
        claimed = 0;
    }
    if (r == 0) {
        /* grantOut names the identity this import was NOMINATED with; without a nomination it is zero, so a
         * caller can never mistake a plain Host Bo for a grant-carrying import. */
        if (grantOut) {
            if (nominated) *grantOut = grant;
            else memset(grantOut, 0, sizeof *grantOut);
        }
        if (ownedOut) *ownedOut = owned;
    }
    return r;
}

unsigned nvmtl_surf_share_release_all_for_exit(void)
{
    phx_ss_client *release_client = NULL;
    uint32_t release_bos[NVMTL_SS_MAX_SURFACES];
    unsigned n_release = 0;

    pthread_mutex_lock(&g_ss_lock);
    if (g_ss && g_ss_state == 1 && g_ss_connection) {
        release_client = g_ss;
        for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++) {
            const struct nvmtl_ss_binding *b = &g_ss_bindings[i];
            if (b->surfaceID && b->bo && b->connection == g_ss_connection && b->epoch == g_ss_epoch)
                release_bos[n_release++] = b->bo;
        }
    }
    /* Clear every cached binding under the lock before releasing so a concurrent/late wrapper destructor can
     * never find the same grant and double-release it. Stale entries from an older registration are dropped
     * without a selector call: their connection owns them and the kernel frees them at close. */
    nvmtl_ss_bindings_invalidate_locked();
    pthread_mutex_unlock(&g_ss_lock);

    unsigned released = 0;
    if (release_client) {
        for (unsigned i = 0; i < n_release; i++) {
            if (phx_ss_release(release_client, release_bos[i]) == PHX_SS_C_OK) {
                atomic_fetch_add_explicit(&g_ss_releases_total, 1ull, memory_order_release);
                released++;
            }
        }
    }
    return released;
}

void nvmtl_surf_share_close(void)
{
    /* Wait out any in-flight publication or same-connection Hello, snapshot any live bindings owned by THIS
     * registration so we release their kernel SurfaceShare slots cleanly before dropping the registration, and
     * clear every cached binding under g_ss_lock so no subsequent retire_grant can double-release. */
    phx_ss_client *release_client = NULL;
    uint32_t release_bos[NVMTL_SS_MAX_SURFACES];
    unsigned n_release = 0;

    pthread_mutex_lock(&g_ss_lock);
    const uint64_t connection = g_ss_connection;
    const uint64_t registration = g_ss_registration;
    while (g_ss_publishing) pthread_cond_wait(&g_ss_publish_cv, &g_ss_lock);
    while (g_ss_retrying && g_ss_retry_connection == connection &&
           !(g_ss_publishing && pthread_equal(pthread_self(), g_ss_publish_thread)) &&
           !pthread_equal(pthread_self(), g_ss_retry_thread))
        pthread_cond_wait(&g_ss_retry_cv, &g_ss_lock);
    const int matched = nvmtl_ss_identity_matches_locked(connection, registration);
    if (matched || (g_ss && !connection && !g_ss_connection)) {
        release_client = nvmtl_ss_borrowed_client_locked();
        if (release_client) {
            for (unsigned i = 0; i < NVMTL_SS_MAX_SURFACES; i++) {
                struct nvmtl_ss_binding *b = &g_ss_bindings[i];
                if (b->surfaceID && b->bo &&
                    b->connection == g_ss_connection && b->epoch == g_ss_epoch) {
                    release_bos[n_release++] = b->bo;
                }
            }
        }
        if (matched) nvmtl_ss_provider_clear_locked(connection, registration);
    }
    g_ss = NULL;   /* borrowed: the winsys owns and closes it, and the kernel frees any remaining Shared Bos at close */
    g_ss_state = 0;
    g_ss_connection = 0;
    g_ss_registration = 0;
    g_ss_retry_after_ns = 0;
    nvmtl_ss_bindings_invalidate_locked();
    pthread_mutex_unlock(&g_ss_lock);

    if (release_client) {
        for (unsigned i = 0; i < n_release; i++) {
            if (phx_ss_release(release_client, release_bos[i]) == PHX_SS_C_OK)
                atomic_fetch_add_explicit(&g_ss_releases_total, 1ull, memory_order_release);
        }
    }
}
