/*
 * nvmtl_res2_guard.h -- pure, offline-testable budget/eviction/timeout guard
 * policy for the nmplugin residency pager (res1/res2).
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Issue #63 (upstream luuumi-dev/nullarc) reported a VRAM eviction storm whose
 * visible symptoms were accounting distortion ("budget 512 MB used 0 MB
 * (measured)", "pressure pass ... vs target 1292 MB while free 512 MB"), a
 * 71-texture single-submission eviction batch, an eviction drain that claimed
 * "0 MB" had drained, and a fence/watchdog deadlock between nvmtl.execution and
 * ws_main_thread.  This module holds the deterministic policy that the driver
 * hooks use, so every clamp, cap and timeout is unit-testable with no device.
 *
 * Nothing here allocates, logs, opens a device or touches the filesystem.
 */
#ifndef NVMTL_RES2_GUARD_H
#define NVMTL_RES2_GUARD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- defaults */

#define NVMTL_RES2_BATCH_MAX_TEX_DEFAULT      16u
#define NVMTL_RES2_BATCH_MAX_TEX_CEILING      64u
#define NVMTL_RES2_BATCH_MAX_BYTES_DEFAULT    (32ull << 20)   /* 32 MiB */
#define NVMTL_RES2_BATCH_MAX_BYTES_CEILING    (256ull << 20)  /* 256 MiB env ceiling */

#define NVMTL_RES2_DRAIN_TIMEOUT_US_DEFAULT   16000ull
#define NVMTL_RES2_DRAIN_TIMEOUT_US_CEILING   500000ull
#define NVMTL_RES2_DRAIN_BACKOFF_INITIAL_US   200ull
#define NVMTL_RES2_DRAIN_BACKOFF_MAX_US       4000ull

/* The macOS userspace watchdog kills WindowServer ~40 s after it stops
 * retiring work.  A fence give-up must therefore happen well before that so
 * waitUntilScheduled/waitUntilCompleted waiters are released with an error. */
#define NVMTL_RES2_WS_WATCHDOG_MS             40000L
#define NVMTL_RES2_WS_GIVE_UP_CAP_MS          25000L
#define NVMTL_RES2_WAIT_SLICE_CAP_MS          2000L

/* ------------------------------------------------------ saturating helpers */

uint64_t nvmtl_res2_guard_sat_add(uint64_t a, uint64_t b);
uint64_t nvmtl_res2_guard_sat_mul(uint64_t a, uint64_t b);

/* ------------------------------------------------------ VRAM accounting */

typedef struct {
    uint64_t card_bytes;             /* largest device-local heap (g_memp) */
    uint64_t budget_bytes;           /* reported heap budget (0 if unknown) */
    uint64_t used_bytes;             /* reported heap usage */
    uint64_t our_vram_bytes;         /* our tracked VRAM image bytes (g_vram_bytes) */
    uint64_t pending_delta_bytes;    /* allocations not yet visible to the driver */
    uint64_t fallback_budget_bytes;  /* best*7/10 estimate */
    uint64_t fallback_used_bytes;    /* g_vram_bytes estimate */
    int      measured;               /* driver reported a real budget */
} nvmtl_res2_accounting_in;

typedef struct {
    uint64_t budget_bytes;   /* effective budget, clamped to card */
    uint64_t used_bytes;     /* effective usage, never below our own images */
    uint64_t ceiling_bytes;  /* min(budget*10/9, card) overcommit ceiling */
    uint64_t free_bytes;     /* ceiling - used, clamped at zero */
    uint64_t headroom_bytes; /* requested headroom clamped to card/4 */
    int      measured;       /* effective measured flag */
    int      distorted;      /* implausible driver numbers were corrected */
} nvmtl_res2_accounting_out;

/* Sanitise the census.  A measured (budget,used) of (512 MB, 0 MB) while our
 * own images hold 135 MB is impossible: used is lifted to our_vram_bytes (and
 * the result is marked distorted) so the census cannot report "used 0 MB".
 * An unknown/zero budget falls back to the driver's own estimate and is
 * reported as unmeasured.  budget and used are clamped to card. */
void nvmtl_res2_guard_account(const nvmtl_res2_accounting_in *in,
                              uint64_t requested_headroom,
                              nvmtl_res2_accounting_out *out);

/* True when a `want`-byte allocation may still fit after headroom. */
int nvmtl_res2_guard_gate(const nvmtl_res2_accounting_out *acct, uint64_t want);

/* Pressure-pass target = headroom + margin + want, clamped to the usable
 * ceiling so a 512 MB card never asks for a 1292 MB target. */
uint64_t nvmtl_res2_guard_pressure_target(const nvmtl_res2_accounting_out *acct,
                                          uint64_t margin_bytes, uint64_t want);

/* Clamp a requested VRAM headroom to card/4 (never above card). */
uint64_t nvmtl_res2_guard_headroom(uint64_t requested, uint64_t card_bytes);

/* ------------------------------------------------- eviction batch policy */

typedef struct {
    unsigned max_textures;  /* <= NVMTL_RES2_BATCH_MAX_TEX_CEILING */
    uint64_t max_bytes;     /* <= NVMTL_RES2_BATCH_MAX_BYTES_CEILING */
} nvmtl_res2_batch_policy;

void nvmtl_res2_batch_policy_defaults(nvmtl_res2_batch_policy *p);
/* Parse NVMTL_RES2_BATCH_MAX_TEX / NVMTL_RES2_BATCH_MAX_MB.  Invalid values
 * keep the safe default; parsed values are clamped to the ceilings. */
void nvmtl_res2_batch_policy_from_env(nvmtl_res2_batch_policy *p,
                                      const char *env_max_tex,
                                      const char *env_max_mb);

/* Returns 1 when adding next_bytes to (count,bytes) would exceed either cap
 * and at least one texture is already queued.  A single oversized texture is
 * always admitted to its own batch (count == 0 -> 0), so no texture is ever
 * dropped and total bytes are conserved. */
int nvmtl_res2_batch_should_flush(const nvmtl_res2_batch_policy *p,
                                  unsigned count, uint64_t bytes,
                                  uint64_t next_bytes);

/* --------------------------------------------------- eviction drain policy */

typedef struct {
    uint64_t timeout_us;
    uint64_t initial_backoff_us;
    uint64_t max_backoff_us;
} nvmtl_res2_drain_policy;

void nvmtl_res2_drain_policy_defaults(nvmtl_res2_drain_policy *p);
void nvmtl_res2_drain_policy_from_env(nvmtl_res2_drain_policy *p,
                                      const char *env_timeout_us);

typedef struct {
    nvmtl_res2_drain_policy policy;
    uint64_t start_ns;
    uint64_t deadline_ns;
    uint64_t next_backoff_us;
    uint64_t elapsed_us;
    unsigned steps;
    int      timed_out;
} nvmtl_res2_drain_wait;

void nvmtl_res2_drain_wait_init(nvmtl_res2_drain_wait *w,
                                const nvmtl_res2_drain_policy *p,
                                uint64_t now_ns);
/* Step the bounded backoff.  Returns 1 (and *sleep_us_out) while the caller
 * should keep waiting, 0 once the deadline passed or the wait was exhausted.
 * elapse_us is updated from now_ns so tests can drive it with a fake clock. */
int nvmtl_res2_drain_wait_next(nvmtl_res2_drain_wait *w, uint64_t now_ns,
                               uint64_t *sleep_us_out);

/* Freed bytes reported to the caller: the larger of the driver's visible
 * budget delta and the bytes actually drained from the graveyard during this
 * call, so a lagging census cannot falsely report "0 MB". */
uint64_t nvmtl_res2_guard_drained_bytes(uint64_t budget_freed_bytes,
                                        uint64_t drained_bytes);

/* -------------------------------------------------- fence wait policy */

typedef struct {
    long budget_ms;   /* caller-observed budget */
    long slice_ms;    /* one pvkWaitForFences timeout */
    long give_up_ms;  /* total bound; WindowServer stays under its watchdog */
    int  clamped;     /* a value was clamped */
} nvmtl_res2_wait_policy;

/* env_give_up_ms <= 0 means "derive from budget_ms * 10".  For WindowServer
 * give_up_ms is clamped to NVMTL_RES2_WS_GIVE_UP_CAP_MS so it precedes the
 * 40 s watchdog; slice_ms is clamped to NVMTL_RES2_WAIT_SLICE_CAP_MS so a
 * single wait can never block a watchdog interval. */
void nvmtl_res2_wait_policy_resolve(long budget_ms, int is_windows_server,
                                    long env_give_up_ms,
                                    nvmtl_res2_wait_policy *out);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_RES2_GUARD_H */
