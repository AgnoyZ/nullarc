/*
 * nvmtl_res2_guard.c -- implementation of the offline-testable residency
 * budget/eviction/timeout guard policy.  See nvmtl_res2_guard.h.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include "nvmtl_res2_guard.h"

#include <string.h>

/* ------------------------------------------------------ saturating helpers */

uint64_t nvmtl_res2_guard_sat_add(uint64_t a, uint64_t b)
{
    return (a > UINT64_MAX - b) ? UINT64_MAX : a + b;
}

uint64_t nvmtl_res2_guard_sat_mul(uint64_t a, uint64_t b)
{
    if (a == 0 || b == 0) return 0;
    return (a > UINT64_MAX / b) ? UINT64_MAX : a * b;
}

static long sat_mul_long(long a, long b)
{
    if (a <= 0 || b <= 0) return 0;
    if (a > 3600000000L / b) return 3600000000L;
    return a * b;
}

/* Parse an unsigned decimal with no sign, no whitespace and no trailing junk.
 * Returns 0 on any malformed input. */
static int parse_u64(const char *s, uint64_t *out)
{
    if (!s || !*s || !out) return 0;
    uint64_t v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        const uint64_t d = (uint64_t)(*p - '0');
        if (v > (UINT64_MAX - d) / 10) return 0;
        v = v * 10 + d;
    }
    *out = v;
    return 1;
}

/* ------------------------------------------------------ VRAM accounting */

uint64_t nvmtl_res2_guard_headroom(uint64_t requested, uint64_t card_bytes)
{
    uint64_t cap = card_bytes / 4u;
    if (cap == 0) return requested;
    if (requested > cap) return cap;
    return requested;
}

void nvmtl_res2_guard_account(const nvmtl_res2_accounting_in *in,
                              uint64_t requested_headroom,
                              nvmtl_res2_accounting_out *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!in) return;

    const uint64_t card = in->card_bytes;
    const uint64_t our = in->our_vram_bytes;
    uint64_t budget = in->budget_bytes;
    uint64_t used = in->used_bytes;
    int measured = in->measured ? 1 : 0;
    int distorted = 0;

    if (measured) {
        /* A measured budget of zero is not a budget.  A measured usage of zero
         * (or below our own tracked images) is impossible while we hold
         * images: it is the "budget 512 MB used 0 MB (measured)" distortion. */
        if (budget == 0) { measured = 0; distorted = 1; }
        else if (used == 0 && our > 0) { measured = 0; distorted = 1; }
        else if (used < our) { used = our; distorted = 1; }
    }

    if (!measured) {
        uint64_t fb = in->fallback_budget_bytes ? in->fallback_budget_bytes : budget;
        if (fb == 0 && card) { fb = card / 10u * 7u; distorted = 1; }
        budget = fb;
        used = in->fallback_used_bytes ? in->fallback_used_bytes : our;
        if (used < our) used = our;
    }

    if (in->pending_delta_bytes)
        used = nvmtl_res2_guard_sat_add(used, in->pending_delta_bytes);

    if (card) {
        if (budget > card) { budget = card; distorted = 1; }
        if (used > card) { used = card; distorted = 1; }
    }

    /* Original policy allowed 10/9 of the budget (overcommit), but a ceiling
     * above the physical card disabled the gate entirely on a 512 MB card:
     * min(512*10/9, 512) keeps the gate meaningful. */
    uint64_t ceiling = nvmtl_res2_guard_sat_mul(budget, 10) / 9u;
    if (card && ceiling > card) ceiling = card;

    out->budget_bytes = budget;
    out->used_bytes = used;
    out->ceiling_bytes = ceiling;
    out->free_bytes = ceiling > used ? ceiling - used : 0;
    out->headroom_bytes = nvmtl_res2_guard_headroom(requested_headroom, card);
    out->measured = measured;
    out->distorted = distorted;
}

int nvmtl_res2_guard_gate(const nvmtl_res2_accounting_out *acct, uint64_t want)
{
    if (!acct) return 1;
    const uint64_t need = nvmtl_res2_guard_sat_add(want, acct->headroom_bytes);
    return need > acct->free_bytes;
}

uint64_t nvmtl_res2_guard_pressure_target(const nvmtl_res2_accounting_out *acct,
                                          uint64_t margin_bytes, uint64_t want)
{
    if (!acct) return 0;
    uint64_t target = nvmtl_res2_guard_sat_add(acct->headroom_bytes, margin_bytes);
    target = nvmtl_res2_guard_sat_add(target, want);
    const uint64_t cap = acct->ceiling_bytes ? acct->ceiling_bytes : acct->budget_bytes;
    if (cap && target > cap) target = cap;
    return target;
}

/* ------------------------------------------------- eviction batch policy */

void nvmtl_res2_batch_policy_defaults(nvmtl_res2_batch_policy *p)
{
    if (!p) return;
    p->max_textures = NVMTL_RES2_BATCH_MAX_TEX_DEFAULT;
    p->max_bytes = NVMTL_RES2_BATCH_MAX_BYTES_DEFAULT;
}

void nvmtl_res2_batch_policy_from_env(nvmtl_res2_batch_policy *p,
                                      const char *env_max_tex,
                                      const char *env_max_mb)
{
    if (!p) return;
    uint64_t v = 0;
    if (parse_u64(env_max_tex, &v) && v >= 1) {
        if (v > NVMTL_RES2_BATCH_MAX_TEX_CEILING) v = NVMTL_RES2_BATCH_MAX_TEX_CEILING;
        p->max_textures = (unsigned)v;
    }
    v = 0;
    if (parse_u64(env_max_mb, &v) && v >= 1) {
        const uint64_t bytes = nvmtl_res2_guard_sat_mul(v, 1ull << 20);
        p->max_bytes = bytes > NVMTL_RES2_BATCH_MAX_BYTES_CEILING
                     ? NVMTL_RES2_BATCH_MAX_BYTES_CEILING : bytes;
    }
}

int nvmtl_res2_batch_should_flush(const nvmtl_res2_batch_policy *p,
                                  unsigned count, uint64_t bytes,
                                  uint64_t next_bytes)
{
    if (!p || count == 0) return 0;
    if (p->max_textures && count >= p->max_textures) return 1;
    if (p->max_bytes && bytes >= p->max_bytes) return 1;
    if (p->max_bytes &&
        nvmtl_res2_guard_sat_add(bytes, next_bytes) > p->max_bytes) return 1;
    return 0;
}

/* --------------------------------------------------- eviction drain policy */

void nvmtl_res2_drain_policy_defaults(nvmtl_res2_drain_policy *p)
{
    if (!p) return;
    p->timeout_us = NVMTL_RES2_DRAIN_TIMEOUT_US_DEFAULT;
    p->initial_backoff_us = NVMTL_RES2_DRAIN_BACKOFF_INITIAL_US;
    p->max_backoff_us = NVMTL_RES2_DRAIN_BACKOFF_MAX_US;
}

void nvmtl_res2_drain_policy_from_env(nvmtl_res2_drain_policy *p,
                                      const char *env_timeout_us)
{
    if (!p) return;
    uint64_t v = 0;
    if (parse_u64(env_timeout_us, &v) && v >= 1) {
        if (v > NVMTL_RES2_DRAIN_TIMEOUT_US_CEILING)
            v = NVMTL_RES2_DRAIN_TIMEOUT_US_CEILING;
        p->timeout_us = v;
    }
}

void nvmtl_res2_drain_wait_init(nvmtl_res2_drain_wait *w,
                                const nvmtl_res2_drain_policy *p,
                                uint64_t now_ns)
{
    if (!w) return;
    memset(w, 0, sizeof *w);
    if (p) w->policy = *p;
    else nvmtl_res2_drain_policy_defaults(&w->policy);
    if (w->policy.initial_backoff_us == 0) w->policy.initial_backoff_us = 1;
    if (w->policy.max_backoff_us < w->policy.initial_backoff_us)
        w->policy.max_backoff_us = w->policy.initial_backoff_us;
    w->start_ns = now_ns;
    w->deadline_ns = nvmtl_res2_guard_sat_add(
        now_ns, nvmtl_res2_guard_sat_mul(w->policy.timeout_us, 1000ull));
    w->next_backoff_us = w->policy.initial_backoff_us;
}

int nvmtl_res2_drain_wait_next(nvmtl_res2_drain_wait *w, uint64_t now_ns,
                               uint64_t *sleep_us_out)
{
    if (!w) return 0;
    if (sleep_us_out) *sleep_us_out = 0;
    if (w->timed_out) return 0;
    w->elapsed_us = now_ns >= w->start_ns ? (now_ns - w->start_ns) / 1000ull : 0;
    if (now_ns >= w->deadline_ns) { w->timed_out = 1; return 0; }

    const uint64_t remaining_ns = w->deadline_ns - now_ns;
    uint64_t sleep_us = w->next_backoff_us ? w->next_backoff_us : 1;
    const uint64_t remaining_us = (remaining_ns + 999ull) / 1000ull;
    if (sleep_us > remaining_us) sleep_us = remaining_us ? remaining_us : 1;

    w->steps++;
    if (sleep_us_out) *sleep_us_out = sleep_us;
    uint64_t next = nvmtl_res2_guard_sat_mul(w->next_backoff_us, 2ull);
    if (next > w->policy.max_backoff_us) next = w->policy.max_backoff_us;
    if (next == 0) next = 1;
    w->next_backoff_us = next;
    return 1;
}

uint64_t nvmtl_res2_guard_drained_bytes(uint64_t budget_freed_bytes,
                                        uint64_t drained_bytes)
{
    return budget_freed_bytes > drained_bytes ? budget_freed_bytes : drained_bytes;
}

/* -------------------------------------------------- fence wait policy */

void nvmtl_res2_wait_policy_resolve(long budget_ms, int is_windows_server,
                                    long env_give_up_ms,
                                    nvmtl_res2_wait_policy *out)
{
    if (!out) return;
    long clamped = 0;
    long budget = budget_ms;
    if (budget < 1) { budget = 1; clamped = 1; }
    if (budget > 3600000L) { budget = 3600000L; clamped = 1; }

    long slice = budget < 250 ? 500 : sat_mul_long(budget, 2);
    if (slice > NVMTL_RES2_WAIT_SLICE_CAP_MS) {
        slice = NVMTL_RES2_WAIT_SLICE_CAP_MS;
        clamped = 1;
    }
    if (slice < 1) slice = 1;

    long give_up;
    if (env_give_up_ms > 0) {
        give_up = env_give_up_ms;
        if (give_up > 3600000L) { give_up = 3600000L; clamped = 1; }
    } else {
        give_up = sat_mul_long(budget, 10);
        if (give_up == 0) give_up = budget;
    }

    if (is_windows_server) {
        /* The 40 s userspace watchdog must never outrun this bound. */
        if (give_up > NVMTL_RES2_WS_GIVE_UP_CAP_MS) {
            give_up = NVMTL_RES2_WS_GIVE_UP_CAP_MS;
            clamped = 1;
        }
        if (give_up < budget) { give_up = budget; clamped = 1; }
    }
    if (give_up < 1) give_up = 1;
    if (slice > give_up) { slice = give_up; clamped = 1; }

    out->budget_ms = budget;
    out->slice_ms = slice;
    out->give_up_ms = give_up;
    out->clamped = (int)clamped;
}
