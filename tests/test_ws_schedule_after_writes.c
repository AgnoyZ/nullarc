/*
 * Offline regression: Wave 8B RC1 (Item 221) _scheduleAfterPublish policy.
 *
 * Runs on the CPU only. Exercises nvmtl_ws_schedule_after_writes_resolve() — the pure helper the seal path uses —
 * across every combination of profile, legacy env, WindowServer vs other process, kernel completion marks and the
 * diagnostic overrides, so the compositor no longer serializes on a full GPU completion wait while the strict_sync
 * producers (camera / VideoToolbox / UURemote / screen capture) keep their deferral.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#define _DARWIN_C_SOURCE 1

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_app_profile.h"

static int g_failures;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

/* profile: -1 inherit, 0 off, 1 on; env: NVMTL_SCHEDULE_AFTER_SURFACE_WRITES==1; ws: WindowServer;
 * kw: nvmtl_ws_kernel_waits(); wc: NVMTL_WS_WAIT_COMPLETION set; force: diagnostic override. */
static int resolve(int profile, int env, int ws, int kw, int wc, int force)
{
    return nvmtl_ws_schedule_after_writes_resolve(profile, env, ws, kw, wc, force);
}

static void test_windowserver_kernel_waits_off(void)
{
    /* Legacy fallback: no kernel marks -> keep the deferral the profile/env asks for. */
    CHECK(resolve(-1, 1, 1, 0, 0, 0) == 1);
    CHECK(resolve(1, 0, 1, 0, 0, 0) == 1);
    CHECK(resolve(-1, 0, 1, 0, 0, 0) == 0);
    CHECK(resolve(0, 1, 1, 0, 0, 0) == 0);   /* explicit profile 0 wins over env 1 */
}

static void test_windowserver_kernel_waits_on(void)
{
    /* The fix: even with profile 1 AND env 1, WindowServer publishes Scheduled at submit. */
    CHECK(resolve(-1, 1, 1, 1, 0, 0) == 0);
    CHECK(resolve(1, 1, 1, 1, 0, 0) == 0);
    CHECK(resolve(0, 0, 1, 1, 0, 0) == 0);
    CHECK(resolve(NVMTL_RUNTIME_INHERIT, 1, 1, 1, 0, 0) == 0);
}

static void test_wait_completion_falls_back(void)
{
    /* NVMTL_WS_WAIT_COMPLETION restores the legacy completion/deferral path. */
    CHECK(resolve(-1, 1, 1, 1, 1, 0) == 1);
    CHECK(resolve(1, 0, 1, 1, 1, 0) == 1);
    CHECK(resolve(0, 0, 1, 1, 1, 0) == 0);
}

static void test_force_override(void)
{
    /* Diagnostic switch restores the deferral for WindowServer even with kernel marks on. */
    CHECK(resolve(-1, 1, 1, 1, 0, 1) == 1);
    CHECK(resolve(0, 0, 1, 1, 0, 1) == 1);
    CHECK(resolve(0, 0, 0, 0, 0, 1) == 1);
}

static void test_non_windowserver_strict_sync_unchanged(void)
{
    /* Camera / VideoToolbox / UURemote / screen capture must keep schedule-after-writes, always. */
    CHECK(resolve(1, 0, 0, 1, 0, 0) == 1);
    CHECK(resolve(1, 0, 0, 0, 0, 0) == 1);
    CHECK(resolve(-1, 1, 0, 1, 0, 0) == 1);
    CHECK(resolve(-1, 1, 0, 0, 0, 0) == 1);
    CHECK(resolve(-1, 1, 0, 1, 1, 0) == 1);   /* WAIT_COMPLETION does not weaken a strict_sync app */
}

static void test_non_windowserver_relaxed_unchanged(void)
{
    CHECK(resolve(0, 0, 0, 1, 0, 0) == 0);
    CHECK(resolve(0, 1, 0, 1, 0, 0) == 0);   /* explicit profile 0 wins */
    CHECK(resolve(-1, 0, 0, 1, 0, 0) == 0);
}

static void test_kernel_waits_not_baked_into_static(void)
{
    /* The helper is pure: the same inputs must yield the same answer, and a later call with the probe off must
     * use the legacy value (this is the regression the seal path must not cache before the kernel probe). */
    CHECK(resolve(-1, 1, 1, 1, 0, 0) == 0);
    CHECK(resolve(-1, 1, 1, 0, 0, 0) == 1);
    CHECK(resolve(-1, 1, 1, 1, 0, 0) == 0);
}

int main(void)
{
    test_windowserver_kernel_waits_off();
    test_windowserver_kernel_waits_on();
    test_wait_completion_falls_back();
    test_force_override();
    test_non_windowserver_strict_sync_unchanged();
    test_non_windowserver_relaxed_unchanged();
    test_kernel_waits_not_baked_into_static();
    if (g_failures) { fprintf(stderr, "test_ws_schedule_after_writes: %d failure(s)\n", g_failures); return 1; }
    printf("test_ws_schedule_after_writes: OK (RC1 policy matrix, WindowServer defers only without kernel marks)\n");
    return 0;
}
