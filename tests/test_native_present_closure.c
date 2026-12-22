/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_native_present_closure.c - Wave 8A / W8-N2 (Item 218) offline
 * ASan/UBSan suite for the opt-in NVMTL_RENDER_PRESENT=1 drawable-present
 * closure: environment gate, native fence-sync handoff, telemetry counters and
 * every fail-closed guard.
 *
 * Strictly offline: zero Metal/IOKit calls, zero GPU submissions.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_present_iosurface.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define T_FENCE_VA 0x000100A00000ull
#define T_DRAW_VA  0x0000000110000000ull

static nvmtl_present_desc present_desc(void)
{
    nvmtl_present_desc d;
    memset(&d, 0, sizeof d);
    d.surface_id = 0x33u;
    d.plane = 0u;
    d.share_cookie = 0xA1B2C3D4E5F60718ull;
    d.gpu_va = T_DRAW_VA;
    d.width = 64u;
    d.height = 64u;
    d.bytes_per_row = 256u;
    d.length = 256ull * 64ull;
    d.format = NVMTL_PRESENT_FMT_BGRA8_UNORM;
    d.tiling = (uint32_t)NVMTL_PRESENT_TILING_LINEAR;
    d.fourcc = 0u;
    d.share_format = 0u;
    return d;
}

typedef struct {
    int wait_calls;
    int present_calls;
    int fail_wait;
    int order[16];
    int n_order;
} mock_present_ops;

static int mock_wait(void *ctx, uint64_t fence_seq)
{
    mock_present_ops *m = (mock_present_ops *)ctx;
    (void)fence_seq;
    m->wait_calls++;
    if (m->n_order < 16) m->order[m->n_order++] = 1;
    return m->fail_wait ? -1 : 0;
}

static void mock_present(void *ctx)
{
    mock_present_ops *m = (mock_present_ops *)ctx;
    m->present_calls++;
    if (m->n_order < 16) m->order[m->n_order++] = 2;
}

static void mock_ops_init(nvmtl_present_native_ops *ops, mock_present_ops *m)
{
    memset(m, 0, sizeof *m);
    memset(ops, 0, sizeof *ops);
    ops->wait_native_fence = mock_wait;
    ops->present_drawable = mock_present;
    ops->ctx = m;
}

static void restore_env(void)
{
    unsetenv(NVMTL_PRESENT_ENV_RENDER_PRESENT);
    nvmtl_present_gate_reset_cache();
    nvmtl_present_native_stats_reset();
}

static void test_env_gate_default_off(void)
{
    restore_env();
    nvmtl_present_desc d = present_desc();
    nvmtl_present_native_ops ops;
    mock_present_ops mo;
    mock_ops_init(&ops, &mo);
    nvmtl_present_native_result res;
    nvmtl_present_native_stats st;
    char buf[320];

    CHECK(nvmtl_present_gate_parse_env(NULL) == 0);
    CHECK(nvmtl_present_gate_parse_env("") == 0);
    CHECK(nvmtl_present_gate_parse_env("0") == 0);
    CHECK(nvmtl_present_gate_parse_env("yes") == 0);
    CHECK(nvmtl_present_gate_parse_env(" 1") == 0);
    CHECK(nvmtl_present_gate_parse_env("1 ") == 0);
    CHECK(nvmtl_present_gate_parse_env("1") == 1);

    /* Default unset env stays OFF: zero native wait/present work, RADV fallback telemetry. */
    CHECK(nvmtl_present_gate_init_from_env() == 0);
    CHECK(nvmtl_present_native_gate_enabled() == 0);
    uint32_t rej = NVMTL_PRESENT_REJECT_NONE;
    CHECK(nvmtl_present_native_prepare(&d, &rej) == 0);
    CHECK(rej == NVMTL_PRESENT_REJECT_NATIVE_GATE_OFF);
    CHECK(nvmtl_present_native_execute(NULL, &d, T_FENCE_VA, 1ull, 0, &ops, &res) == NVMTL_PRESENT_OK);
    CHECK(res.native_used == 0 && res.reject_mask == NVMTL_PRESENT_REJECT_NATIVE_GATE_OFF);
    CHECK(mo.wait_calls == 0 && mo.present_calls == 0);

    nvmtl_present_native_stats_get(&st);
    CHECK(st.attempts == 1ull && st.native_presents == 0ull && st.radv_fallbacks == 2ull);
    CHECK(st.gate_off == 2ull && st.invalid_desc == 0ull && st.non_linear == 0ull);
    CHECK(st.bad_fence == 0ull && st.fence_wait_failed == 0ull && st.state_errors == 0ull);
    const size_t n = nvmtl_present_native_format_stats(&st, buf, sizeof buf);
    CHECK(n > 0u && n < sizeof buf);
    CHECK(strstr(buf, "present_native_attempts=1") != NULL);
    CHECK(strstr(buf, "present_native_ok=0") != NULL);
    CHECK(strstr(buf, "present_radv_fallbacks=2") != NULL);
    CHECK(strstr(buf, "present_gate_off=2") != NULL);

    /* Env exact "1" opts in; any other value keeps the untouched RADV path. */
    setenv(NVMTL_PRESENT_ENV_RENDER_PRESENT, "yes", 1);
    nvmtl_present_gate_reset_cache();
    CHECK(nvmtl_present_native_gate_enabled() == 0);
    setenv(NVMTL_PRESENT_ENV_RENDER_PRESENT, "1", 1);
    nvmtl_present_gate_reset_cache();
    CHECK(nvmtl_present_native_gate_enabled() == 1);
    restore_env();
}

static void test_drawable_present_execute_telemetry(void)
{
    restore_env();
    setenv(NVMTL_PRESENT_ENV_RENDER_PRESENT, "1", 1);
    nvmtl_present_gate_reset_cache();
    nvmtl_present_native_stats_reset();
    CHECK(nvmtl_present_native_gate_enabled() == 1);

    nvmtl_present_desc d = present_desc();
    nvmtl_present_native_ops ops;
    mock_present_ops mo;
    mock_ops_init(&ops, &mo);
    nvmtl_present_native_result res;
    nvmtl_present_tracker trk;
    nvmtl_present_tracker_init(&trk);

    /* First drawable present: fence wait strictly precedes present; counters advance. */
    CHECK(nvmtl_present_native_execute(&trk, &d, T_FENCE_VA, 41ull, 0, &ops, &res) == NVMTL_PRESENT_OK);
    CHECK(res.native_used == 1 && res.reject_mask == NVMTL_PRESENT_REJECT_NONE);
    CHECK(res.fence_va == T_FENCE_VA && res.fence_seq == 41ull);
    CHECK(res.epilogue_dw == NVMTL_PRESENT_EPILOGUE_DW_COLOR_ONLY);
    CHECK(res.epilogue.saw_pws_release && res.epilogue.saw_pws_acquire && res.epilogue.saw_eop_fence);
    CHECK(mo.wait_calls == 1 && mo.present_calls == 1);
    CHECK(mo.n_order == 2 && mo.order[0] == 1 && mo.order[1] == 2);
    CHECK(trk.state == NVMTL_PRESENT_STATE_RETIRED && trk.present_count == 1ull);

    /* Reusing the retired tracker for the next drawable frame succeeds (depth-active epilogue). */
    CHECK(nvmtl_present_native_execute(&trk, &d, T_FENCE_VA, 42ull, 1, &ops, &res) == NVMTL_PRESENT_OK);
    CHECK(res.native_used == 1 && res.fence_seq == 42ull);
    CHECK(res.epilogue_dw == NVMTL_PRESENT_EPILOGUE_DW_DEPTH_ACTIVE);
    CHECK(mo.wait_calls == 2 && mo.present_calls == 2);
    CHECK(mo.n_order == 4 && mo.order[2] == 1 && mo.order[3] == 2);
    CHECK(trk.state == NVMTL_PRESENT_STATE_RETIRED && trk.present_count == 2ull);

    nvmtl_present_native_stats st;
    nvmtl_present_native_stats_get(&st);
    CHECK(st.attempts == 2ull && st.native_presents == 2ull && st.radv_fallbacks == 0ull);
    CHECK(st.gate_off == 0ull && st.invalid_desc == 0ull && st.non_linear == 0ull);
    CHECK(st.bad_fence == 0ull && st.fence_wait_failed == 0ull && st.state_errors == 0ull);
    char buf[320];
    const size_t n = nvmtl_present_native_format_stats(&st, buf, sizeof buf);
    CHECK(n > 0u && n < sizeof buf);
    CHECK(strstr(buf, "present_native_attempts=2") != NULL);
    CHECK(strstr(buf, "present_native_ok=2") != NULL);
    CHECK(strstr(buf, "present_radv_fallbacks=0") != NULL);
    CHECK(strstr(buf, "present_fence_wait_failed=0") != NULL);
    char tiny[8];
    const size_t tn = nvmtl_present_native_format_stats(&st, tiny, sizeof tiny);
    CHECK(tn == sizeof tiny - 1u && tiny[sizeof tiny - 1u] == '\0');
    CHECK(nvmtl_present_native_format_stats(NULL, buf, sizeof buf) == 0u);

    /* Explicit gate configure resets telemetry and switches OFF again. */
    nvmtl_present_gate_configure("0", 1);
    nvmtl_present_native_stats_get(&st);
    CHECK(nvmtl_present_native_gate_enabled() == 0 && st.attempts == 0ull && st.native_presents == 0ull);
    restore_env();
}

static void test_fail_closed_guards_and_telemetry(void)
{
    restore_env();
    setenv(NVMTL_PRESENT_ENV_RENDER_PRESENT, "1", 1);
    nvmtl_present_gate_reset_cache();
    nvmtl_present_native_stats_reset();
    CHECK(nvmtl_present_native_gate_enabled() == 1);

    nvmtl_present_desc d = present_desc();
    nvmtl_present_desc bad;
    uint32_t rej = NVMTL_PRESENT_REJECT_NONE;

    /* Descriptor fail-closed classification before execute. */
    CHECK(nvmtl_present_native_prepare(NULL, &rej) == 0 && rej == NVMTL_PRESENT_REJECT_BAD_ARG);
    bad = d;
    bad.width = 0u;
    CHECK(nvmtl_present_native_prepare(&bad, &rej) == 0 && rej == NVMTL_PRESENT_REJECT_BAD_DIMENSIONS);
    bad = d;
    bad.bytes_per_row = 250u;
    CHECK(nvmtl_present_native_prepare(&bad, &rej) == 0 && rej == NVMTL_PRESENT_REJECT_MISALIGNED_PITCH);
    bad = d;
    bad.tiling = (uint32_t)NVMTL_PRESENT_TILING_COMPRESSED;
    CHECK(nvmtl_present_native_prepare(&bad, &rej) == 0 &&
          rej == NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING);
    CHECK(nvmtl_present_native_prepare(&d, &rej) == 1 && rej == NVMTL_PRESENT_REJECT_NONE);

    nvmtl_present_native_ops ops;
    mock_present_ops mo;
    mock_ops_init(&ops, &mo);
    nvmtl_present_native_result res;

    /* Execute covers every fail-closed guard and expects zero wait/present side effects. */
    bad = d;
    bad.gpu_va = 0ull;
    CHECK(nvmtl_present_native_execute(NULL, &bad, T_FENCE_VA, 1ull, 0, &ops, &res) == NVMTL_PRESENT_OK);
    CHECK(res.native_used == 0 && res.reject_mask == NVMTL_PRESENT_REJECT_ZERO_VA);

    bad = d;
    bad.tiling = (uint32_t)NVMTL_PRESENT_TILING_COMPRESSED;
    CHECK(nvmtl_present_native_execute(NULL, &bad, T_FENCE_VA, 1ull, 0, &ops, &res) == NVMTL_PRESENT_OK);
    CHECK(res.native_used == 0 && res.reject_mask == NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING);

    CHECK(nvmtl_present_native_execute(NULL, &d, 0ull, 1ull, 0, &ops, &res) == NVMTL_PRESENT_ERR_DESC);
    CHECK(res.native_used == 0 && res.reject_mask == NVMTL_PRESENT_REJECT_MISSING_FENCE);
    CHECK(nvmtl_present_native_execute(NULL, &d, T_FENCE_VA + 4ull, 1ull, 0, &ops, &res) ==
          NVMTL_PRESENT_ERR_DESC);
    CHECK(res.native_used == 0 && res.reject_mask == NVMTL_PRESENT_REJECT_MISSING_FENCE);

    CHECK(nvmtl_present_native_execute(NULL, &d, T_FENCE_VA, 1ull, 2, &ops, &res) == NVMTL_PRESENT_ERR_ARG);
    CHECK(res.native_used == 0 && res.reject_mask == NVMTL_PRESENT_REJECT_BAD_ARG);

    mo.fail_wait = 1;
    CHECK(nvmtl_present_native_execute(NULL, &d, T_FENCE_VA, 7ull, 0, &ops, &res) == NVMTL_PRESENT_ERR_STATE);
    CHECK(res.native_used == 0 && res.reject_mask == NVMTL_PRESENT_REJECT_MISSING_FENCE);
    CHECK(mo.wait_calls == 1 && mo.present_calls == 0);
    mo.fail_wait = 0;

    /* Out-of-order tracker state fails closed before fence wait/present. */
    nvmtl_present_tracker trk;
    nvmtl_present_tracker_init(&trk);
    trk.state = NVMTL_PRESENT_STATE_PRESENTED;
    CHECK(nvmtl_present_native_execute(&trk, &d, T_FENCE_VA, 8ull, 0, &ops, &res) == NVMTL_PRESENT_ERR_STATE);
    CHECK(res.native_used == 0 && res.reject_mask == NVMTL_PRESENT_REJECT_INVALID_EPILOGUE);
    CHECK(mo.wait_calls == 1 && mo.present_calls == 0);

    nvmtl_present_native_stats st;
    nvmtl_present_native_stats_get(&st);
    CHECK(st.attempts == 7ull && st.native_presents == 0ull && st.radv_fallbacks == 11ull);
    CHECK(st.gate_off == 0ull && st.invalid_desc == 4ull && st.non_linear == 2ull);
    CHECK(st.bad_fence == 2ull && st.fence_wait_failed == 1ull && st.state_errors == 2ull);
    char buf[384];
    const size_t n = nvmtl_present_native_format_stats(&st, buf, sizeof buf);
    CHECK(n > 0u && n < sizeof buf);
    CHECK(strstr(buf, "present_native_attempts=7") != NULL);
    CHECK(strstr(buf, "present_native_ok=0") != NULL);
    CHECK(strstr(buf, "present_radv_fallbacks=11") != NULL);
    CHECK(strstr(buf, "present_gate_off=0") != NULL);
    CHECK(strstr(buf, "present_invalid_desc=4") != NULL);
    CHECK(strstr(buf, "present_non_linear=2") != NULL);
    CHECK(strstr(buf, "present_bad_fence=2") != NULL);
    CHECK(strstr(buf, "present_fence_wait_failed=1") != NULL);
    CHECK(strstr(buf, "present_state_errors=2") != NULL);
    restore_env();
}

static void test_drawable_contract_headless_vs_windowed(void)
{
    restore_env();
    setenv(NVMTL_PRESENT_ENV_RENDER_PRESENT, "1", 1);
    nvmtl_present_gate_reset_cache();
    nvmtl_present_native_stats_reset();
    CHECK(nvmtl_present_native_gate_enabled() == 1);

    nvmtl_present_desc d = present_desc();
    nvmtl_present_desc headless = d;
    headless.gpu_va = 0ull;       /* headless CAMetalLayer: no imported VMID-B drawable VA */
    headless.share_cookie = 0ull; /* no SurfaceShare registration cookie */
    nvmtl_present_drawable_verdict v;

    /* Headless: never native eligible, even with an otherwise valid descriptor. */
    CHECK(nvmtl_present_drawable_contract(0, &headless, T_FENCE_VA, 1ull, 1, &v) == 0);
    CHECK(v.kind == NVMTL_PRESENT_DRAWABLE_HEADLESS && v.native_eligible == 0);
    CHECK((v.reject_mask & NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE) != 0u);
    CHECK((v.reject_mask & NVMTL_PRESENT_REJECT_ZERO_VA) != 0u);
    CHECK((v.reject_mask & NVMTL_PRESENT_REJECT_ZERO_SHARE_COOKIE) != 0u);
    CHECK(v.contract && strcmp(v.contract, "headless_radv_fallback") == 0);
    CHECK(nvmtl_present_drawable_contract(0, &d, T_FENCE_VA, 1ull, 1, &v) == 0);
    CHECK(v.native_eligible == 0 && v.reject_mask == NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE);

    /* Windowed + gate ON + valid linear descriptor + fence => native eligible. */
    CHECK(nvmtl_present_drawable_contract(1, &d, T_FENCE_VA, 1ull, 1, &v) == 1);
    CHECK(v.kind == NVMTL_PRESENT_DRAWABLE_WINDOWED && v.native_eligible == 1);
    CHECK(v.reject_mask == NVMTL_PRESENT_REJECT_NONE);
    CHECK(v.contract && strcmp(v.contract, "windowed_native") == 0);
    CHECK(nvmtl_present_drawable_contract(1, &d, T_FENCE_VA, 1ull, 0, &v) == 0);
    CHECK(v.reject_mask == NVMTL_PRESENT_REJECT_NATIVE_GATE_OFF);
    CHECK(v.contract && strcmp(v.contract, "windowed_radv_fallback") == 0);
    nvmtl_present_desc bad = d;
    bad.tiling = (uint32_t)NVMTL_PRESENT_TILING_COMPRESSED;
    CHECK(nvmtl_present_drawable_contract(1, &bad, T_FENCE_VA, 1ull, 1, &v) == 0);
    CHECK(v.reject_mask == NVMTL_PRESENT_REJECT_NON_DISPLAYABLE_TILING);
    CHECK(nvmtl_present_drawable_contract(1, &d, 0ull, 1ull, 1, &v) == 0);
    CHECK(v.reject_mask == NVMTL_PRESENT_REJECT_MISSING_FENCE);

    /* execute_ex headless: zero wait/present side effects; dedicated telemetry bucket. */
    nvmtl_present_native_ops ops;
    mock_present_ops mo;
    mock_ops_init(&ops, &mo);
    nvmtl_present_native_result res;
    nvmtl_present_tracker trk;
    nvmtl_present_tracker_init(&trk);
    nvmtl_present_native_stats_reset();
    CHECK(nvmtl_present_native_execute_ex(&trk, &headless, T_FENCE_VA, 3ull, 0, 0, &ops, &res) ==
              NVMTL_PRESENT_OK);
    CHECK(res.native_used == 0);
    CHECK((res.reject_mask & NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE) != 0u);
    CHECK(mo.wait_calls == 0 && mo.present_calls == 0 && trk.state == NVMTL_PRESENT_STATE_IDLE);
    nvmtl_present_native_stats st;
    nvmtl_present_native_stats_get(&st);
    CHECK(st.attempts == 1ull && st.headless_rejects == 1ull && st.radv_fallbacks == 1ull &&
              st.native_presents == 0ull);
    char buf[384];
    const size_t n = nvmtl_present_native_format_stats(&st, buf, sizeof buf);
    CHECK(n > 0u && strstr(buf, "present_headless_rejects=1") != NULL);

    /* W12-NM1: a headless drawable with an otherwise fully valid descriptor still fails closed
     * through execute_ex(window_attached=0): zero wait/present side effects, headless_rejects++. */
    mock_ops_init(&ops, &mo);
    nvmtl_present_tracker trk_headless_valid;
    nvmtl_present_tracker_init(&trk_headless_valid);
    nvmtl_present_native_stats_reset();
    CHECK(nvmtl_present_native_execute_ex(&trk_headless_valid, &d, T_FENCE_VA, 5ull, 0, 0, &ops, &res) ==
              NVMTL_PRESENT_OK);
    CHECK(res.native_used == 0 &&
          res.reject_mask == NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE);
    CHECK(mo.wait_calls == 0 && mo.present_calls == 0 &&
          trk_headless_valid.state == NVMTL_PRESENT_STATE_IDLE);
    nvmtl_present_native_stats_get(&st);
    CHECK(st.attempts == 1ull && st.headless_rejects == 1ull && st.radv_fallbacks == 1ull &&
          st.native_presents == 0ull && st.state_errors == 0ull);

    /* execute_ex windowed: native present with fence wait strictly before present. */
    mock_ops_init(&ops, &mo);
    nvmtl_present_tracker trk2;
    nvmtl_present_tracker_init(&trk2);
    nvmtl_present_native_stats_reset();
    CHECK(nvmtl_present_native_execute_ex(&trk2, &d, T_FENCE_VA, 4ull, 0, 1, &ops, &res) == NVMTL_PRESENT_OK);
    CHECK(res.native_used == 1);
    CHECK(mo.wait_calls == 1 && mo.present_calls == 1);
    CHECK(mo.n_order == 2 && mo.order[0] == 1 && mo.order[1] == 2);
    CHECK(trk2.state == NVMTL_PRESENT_STATE_RETIRED);
    nvmtl_present_native_stats_get(&st);
    CHECK(st.attempts == 1ull && st.native_presents == 1ull && st.headless_rejects == 0ull &&
              st.radv_fallbacks == 0ull);

    restore_env();
}

int main(void)
{
    test_env_gate_default_off();
    test_drawable_present_execute_telemetry();
    test_fail_closed_guards_and_telemetry();
    test_drawable_contract_headless_vs_windowed();
    printf("test_native_present_closure: %d passed, %d failed (assertions=%d)\n",
           g_checks - g_failures, g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
