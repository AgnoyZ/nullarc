/* SPDX-License-Identifier: MIT */
/*
 * test_ctx_recovery.c — Offline ASan + UBSan unit & fault-injection test suite
 * for NullArc per-context GPU hang isolation & self-healing recovery
 * (src/common/phx_ctx_recovery.{h,c}).
 *
 * Strictly offline: zero IOKit calls, zero GPU submissions, zero live system
 * mutations. Exercises every state transition, escalation stage, attribution
 * path, cooldown/PID hygiene case, soft-reset storm valve, and boundary safety.
 */

#include "phx_ctx_recovery.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do {                                                        \
    g_checks++;                                                                 \
    if (!(cond)) {                                                              \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
        g_failures++;                                                           \
    }                                                                           \
} while (0)

#define CHECK_EQ_U32(a, b) do {                                                 \
    uint32_t _a = (uint32_t)(a);                                                \
    uint32_t _b = (uint32_t)(b);                                                \
    g_checks++;                                                                 \
    if (_a != _b) {                                                             \
        fprintf(stderr, "FAIL %s:%d: %s (%" PRIu32 ") != %s (%" PRIu32 ")\n",   \
                __FILE__, __LINE__, #a, _a, #b, _b);                            \
        g_failures++;                                                           \
    }                                                                           \
} while (0)

#define CHECK_EQ_U64(a, b) do {                                                 \
    uint64_t _a = (uint64_t)(a);                                                \
    uint64_t _b = (uint64_t)(b);                                                \
    g_checks++;                                                                 \
    if (_a != _b) {                                                             \
        fprintf(stderr, "FAIL %s:%d: %s (%" PRIu64 ") != %s (%" PRIu64 ")\n",   \
                __FILE__, __LINE__, #a, _a, #b, _b);                            \
        g_failures++;                                                           \
    }                                                                           \
} while (0)

#define CHECK_EQ_I32(a, b) do {                                                 \
    int32_t _a = (int32_t)(a);                                                  \
    int32_t _b = (int32_t)(b);                                                  \
    g_checks++;                                                                 \
    if (_a != _b) {                                                             \
        fprintf(stderr, "FAIL %s:%d: %s (%" PRId32 ") != %s (%" PRId32 ")\n",   \
                __FILE__, __LINE__, #a, _a, #b, _b);                            \
        g_failures++;                                                           \
    }                                                                           \
} while (0)

/* ---- 1. Process role classification & enum string sanity ------------------------------------ */

static void test_role_classification_and_names(void)
{
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc("WindowServer"), PHX_CTX_ROLE_COMPOSITOR);
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc("/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer"),
                 PHX_CTX_ROLE_COMPOSITOR);
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc("loginwindow"), PHX_CTX_ROLE_SYSTEM);
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc("CoreDisplay"), PHX_CTX_ROLE_SYSTEM);
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc("Dock"), PHX_CTX_ROLE_SYSTEM);
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc("VTDecoderXPCService"), PHX_CTX_ROLE_COMPUTE_MEDIA);
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc("python3"), PHX_CTX_ROLE_COMPUTE_MEDIA);
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc("llama-cli"), PHX_CTX_ROLE_COMPUTE_MEDIA);
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc("com.apple.WebKit.GPU"), PHX_CTX_ROLE_COMPUTE_MEDIA);
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc("Blender"), PHX_CTX_ROLE_APP);
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc(""), PHX_CTX_ROLE_APP);
    CHECK_EQ_U32(phx_ctx_recovery_classify_proc(NULL), PHX_CTX_ROLE_APP);

    CHECK(strcmp(phx_ctx_role_name(PHX_CTX_ROLE_COMPOSITOR), "compositor") == 0);
    CHECK(strcmp(phx_ctx_role_name(PHX_CTX_ROLE_SYSTEM), "system") == 0);
    CHECK(strcmp(phx_ctx_role_name(PHX_CTX_ROLE_COMPUTE_MEDIA), "compute_media") == 0);
    CHECK(strcmp(phx_ctx_role_name(PHX_CTX_ROLE_APP), "app") == 0);

    CHECK(strcmp(phx_recovery_action_name(PHX_RECOVERY_QUEUE_RESET), "queue_reset") == 0);
    CHECK(strcmp(phx_recovery_action_name(PHX_RECOVERY_SOFT_RESET), "soft_reset") == 0);
    CHECK(strcmp(phx_recovery_action_name(PHX_RECOVERY_CTX_BAN), "ctx_ban") == 0);
    CHECK(strcmp(phx_recovery_action_name(PHX_RECOVERY_FAIL_CLOSED), "fail_closed") == 0);

    CHECK(strcmp(phx_submit_verdict_name(PHX_SUBMIT_ALLOW), "allow") == 0);
    CHECK(strcmp(phx_submit_verdict_name(PHX_SUBMIT_REJECT_BANNED), "reject_banned") == 0);
    CHECK(strcmp(phx_submit_verdict_name(PHX_SUBMIT_REJECT_FAIL_CLOSED), "reject_fail_closed") == 0);
    CHECK(strcmp(phx_submit_verdict_name(PHX_SUBMIT_ALLOW_DEGRADED), "allow_degraded") == 0);

    CHECK(strcmp(phx_ctx_state_name(PHX_CTX_STATE_HEALTHY), "healthy") == 0);
    CHECK(strcmp(phx_ctx_state_name(PHX_CTX_STATE_WARNED), "warned") == 0);
    CHECK(strcmp(phx_ctx_state_name(PHX_CTX_STATE_BANNED), "banned") == 0);
}

/* ---- 2. Single app hang -> queue reset succeeds -> not banned on 1st strike, WS unaffected -- */

static void test_single_hang_queue_reset_ok_ws_unaffected(void)
{
    phx_ctx_recovery_t rec;
    CHECK_EQ_U32(phx_ctx_recovery_init(&rec, NULL), PHX_CTX_REC_OK);

    const uint64_t t0 = 1000ull * PHX_CTX_NS_PER_SEC;
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 1u, 100, PHX_CTX_ROLE_COMPOSITOR, t0), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 2u, 2001, PHX_CTX_ROLE_APP, t0), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_bind_vmid(&rec, 1u, 8u), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_bind_vmid(&rec, 2u, 9u), PHX_CTX_REC_OK);

    phx_recovery_decision_t dec;
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 2u, 9u, PHX_HANG_EVENT_TIMEOUT, t0 + PHX_CTX_NS_PER_SEC, &dec),
                 PHX_CTX_REC_OK);
    CHECK_EQ_U32(dec.action, PHX_RECOVERY_QUEUE_RESET);
    CHECK_EQ_U32(dec.ctx_state_after, PHX_CTX_STATE_WARNED);
    CHECK(!dec.context_banned);
    CHECK_EQ_U32(dec.guilty_ctx_id, 2u);
    CHECK_EQ_I32(dec.guilty_pid, 2001);
    CHECK_EQ_U32(dec.guilty_vmid, 9u);
    CHECK_EQ_U32(dec.window_hangs, 1u);

    /* Stage 1 queue reset succeeds; app stays WARNED (not banned), WindowServer stays HEALTHY. */
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 2u, 9u, PHX_HANG_EVENT_QUEUE_RESET_OK,
                                           t0 + 2ull * PHX_CTX_NS_PER_SEC, &dec),
                 PHX_CTX_REC_OK);
    CHECK_EQ_U32(dec.action, PHX_RECOVERY_NONE);
    CHECK(!dec.context_banned);
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 2u, t0 + 3ull * PHX_CTX_NS_PER_SEC), PHX_SUBMIT_ALLOW);
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 1u, t0 + 3ull * PHX_CTX_NS_PER_SEC), PHX_SUBMIT_ALLOW);

    /* Subsequent healthy completion clears consecutive_hangs on app; WS never touched. */
    CHECK_EQ_U32(phx_ctx_recovery_note_healthy(&rec, 2u, t0 + 4ull * PHX_CTX_NS_PER_SEC), PHX_CTX_REC_OK);
    phx_ctx_entry_t app_e, ws_e;
    CHECK_EQ_U32(phx_ctx_recovery_get_entry(&rec, 2u, &app_e), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_get_entry(&rec, 1u, &ws_e), PHX_CTX_REC_OK);
    CHECK_EQ_U32(app_e.hang_count, 1u);
    CHECK_EQ_U32(app_e.consecutive_hangs, 0u);
    CHECK_EQ_U32(app_e.state, PHX_CTX_STATE_WARNED);
    CHECK_EQ_U32(ws_e.hang_count, 0u);
    CHECK_EQ_U32(ws_e.state, PHX_CTX_STATE_HEALTHY);

    /* After window expires (60s), tick heals WARNED -> HEALTHY. */
    (void)phx_ctx_recovery_tick(&rec, t0 + 70ull * PHX_CTX_NS_PER_SEC);
    CHECK_EQ_U32(phx_ctx_recovery_get_entry(&rec, 2u, &app_e), PHX_CTX_REC_OK);
    CHECK_EQ_U32(app_e.state, PHX_CTX_STATE_HEALTHY);
}

/* ---- 3. Repeat offending app (3 hangs in window) -> banned, fast-rejected, WS unaffected ---- */

static void test_repeat_offender_banned_and_fast_rejected(void)
{
    phx_ctx_recovery_t rec;
    CHECK_EQ_U32(phx_ctx_recovery_init(&rec, NULL), PHX_CTX_REC_OK);

    const uint64_t t0 = 5000ull * PHX_CTX_NS_PER_SEC;
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 1u, 100, PHX_CTX_ROLE_COMPOSITOR, t0), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 10u, 4242, PHX_CTX_ROLE_APP, t0), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 11u, 5555, PHX_CTX_ROLE_COMPUTE_MEDIA, t0), PHX_CTX_REC_OK);

    phx_recovery_decision_t dec;
    /* Strike 1 */
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 10u, 10u, PHX_HANG_EVENT_TIMEOUT, t0 + 1ull * PHX_CTX_NS_PER_SEC, &dec),
                 PHX_CTX_REC_OK);
    CHECK_EQ_U32(dec.action, PHX_RECOVERY_QUEUE_RESET);
    CHECK(!dec.context_banned);
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 10u, 10u, PHX_HANG_EVENT_QUEUE_RESET_OK, t0 + 2ull * PHX_CTX_NS_PER_SEC, &dec),
                 PHX_CTX_REC_OK);
    CHECK_EQ_U32(dec.action, PHX_RECOVERY_NONE);

    /* Strike 2 */
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 10u, 10u, PHX_HANG_EVENT_TIMEOUT, t0 + 10ull * PHX_CTX_NS_PER_SEC, &dec),
                 PHX_CTX_REC_OK);
    CHECK_EQ_U32(dec.action, PHX_RECOVERY_QUEUE_RESET);
    CHECK(!dec.context_banned);
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 10u, 10u, PHX_HANG_EVENT_QUEUE_RESET_OK, t0 + 11ull * PHX_CTX_NS_PER_SEC, &dec),
                 PHX_CTX_REC_OK);

    /* Strike 3 within 60s window -> immediate CTX_BAN */
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 10u, 10u, PHX_HANG_EVENT_TIMEOUT, t0 + 20ull * PHX_CTX_NS_PER_SEC, &dec),
                 PHX_CTX_REC_OK);
    CHECK_EQ_U32(dec.action, PHX_RECOVERY_CTX_BAN);
    CHECK(dec.context_banned);
    CHECK_EQ_U32(dec.ctx_state_after, PHX_CTX_STATE_BANNED);
    CHECK_EQ_U32(dec.window_hangs, 3u);
    CHECK_EQ_U64(dec.cooldown_until_ns, t0 + 50ull * PHX_CTX_NS_PER_SEC);

    /* Subsequent submits from guilty app are fast-rejected without touching GPU rings. */
    for (int i = 0; i < 5; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 10u, t0 + (21ull + (uint64_t)i) * PHX_CTX_NS_PER_SEC),
                     PHX_SUBMIT_REJECT_BANNED);
    }

    /* Innocent WindowServer and peer compute app remain completely unaffected. */
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 1u, t0 + 25ull * PHX_CTX_NS_PER_SEC), PHX_SUBMIT_ALLOW);
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 11u, t0 + 25ull * PHX_CTX_NS_PER_SEC), PHX_SUBMIT_ALLOW);

    phx_ctx_recovery_stats_t st;
    CHECK_EQ_U32(phx_ctx_recovery_get_stats(&rec, &st), PHX_CTX_REC_OK);
    CHECK_EQ_U32(st.banned_contexts, 1u);
    CHECK_EQ_U32(st.ctx_bans, 1u);
    CHECK_EQ_U32(st.fast_rejected_submits, 5u);
    CHECK_EQ_U32(st.last_guilty_ctx_id, 10u);
    CHECK_EQ_I32(st.last_guilty_pid, 4242);
}

/* ---- 4. Compositor immunity (WindowServer is NEVER hard-banned) & system higher threshold --- */

static void test_compositor_immunity_and_system_threshold(void)
{
    phx_ctx_recovery_t rec;
    CHECK_EQ_U32(phx_ctx_recovery_init(&rec, NULL), PHX_CTX_REC_OK);

    const uint64_t t0 = 100ull * PHX_CTX_NS_PER_SEC;
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 1u, 100, PHX_CTX_ROLE_COMPOSITOR, t0), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 2u, 200, PHX_CTX_ROLE_SYSTEM, t0), PHX_CTX_REC_OK);

    phx_recovery_decision_t dec;
    /* Even 10 hangs on WindowServer must NEVER ban it. */
    for (uint32_t i = 0; i < 10u; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 1u, 8u, PHX_HANG_EVENT_TIMEOUT,
                                               t0 + (i + 1u) * PHX_CTX_NS_PER_SEC, &dec),
                     PHX_CTX_REC_OK);
        CHECK(!dec.context_banned);
        CHECK_EQ_U32(dec.action, PHX_RECOVERY_QUEUE_RESET);
        if (i + 1u >= PHX_CTX_DEFAULT_BAN_THRESHOLD) {
            CHECK(dec.compositor_protected);
        }
        CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 1u, t0 + (i + 1u) * PHX_CTX_NS_PER_SEC),
                     PHX_SUBMIT_ALLOW);
    }

    /* Even 10 page faults on WindowServer must NEVER ban it. */
    for (uint32_t i = 0; i < 10u; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 1u, 8u, PHX_HANG_EVENT_PAGE_FAULT,
                                               t0 + (20u + i) * PHX_CTX_NS_PER_SEC, &dec),
                     PHX_CTX_REC_OK);
        CHECK(!dec.context_banned);
        CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 1u, t0 + (20u + i) * PHX_CTX_NS_PER_SEC),
                     PHX_SUBMIT_ALLOW);
    }

    phx_ctx_entry_t ws_e;
    CHECK_EQ_U32(phx_ctx_recovery_get_entry(&rec, 1u, &ws_e), PHX_CTX_REC_OK);
    CHECK(ws_e.state != PHX_CTX_STATE_BANNED);
    CHECK(ws_e.compositor_graces > 0u);

    /* PHX_CTX_ROLE_SYSTEM has 2x threshold (3 * 2 = 6 hangs). 5 hangs -> still allowed; 6th -> banned. */
    for (uint32_t i = 0; i < 5u; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 2u, 9u, PHX_HANG_EVENT_TIMEOUT,
                                               t0 + (i + 1u) * PHX_CTX_NS_PER_SEC, &dec),
                     PHX_CTX_REC_OK);
        CHECK(!dec.context_banned);
        CHECK_EQ_U32(dec.action, PHX_RECOVERY_QUEUE_RESET);
    }
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 2u, 9u, PHX_HANG_EVENT_TIMEOUT,
                                           t0 + 6ull * PHX_CTX_NS_PER_SEC, &dec),
                 PHX_CTX_REC_OK);
    CHECK(dec.context_banned);
    CHECK_EQ_U32(dec.action, PHX_RECOVERY_CTX_BAN);
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 2u, t0 + 7ull * PHX_CTX_NS_PER_SEC),
                 PHX_SUBMIT_REJECT_BANNED);
}

/* ---- 5. Guilty vs innocent batch attribution (WindowServer queued behind wedged app) -------- */

static void test_guilty_vs_innocent_batch_attribution(void)
{
    phx_ctx_recovery_t rec;
    CHECK_EQ_U32(phx_ctx_recovery_init(&rec, NULL), PHX_CTX_REC_OK);

    const uint64_t t0 = 10ull * PHX_CTX_NS_PER_SEC;
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 1u, 100, PHX_CTX_ROLE_COMPOSITOR, t0), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 2u, 3001, PHX_CTX_ROLE_APP, t0), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 3u, 3002, PHX_CTX_ROLE_COMPUTE_MEDIA, t0), PHX_CTX_REC_OK);

    /*
     * Queue snapshot at hw_fence = 41:
     *   seq 40 (WS)       -> COMPLETED
     *   seq 41 (App2)     -> COMPLETED
     *   seq 42 (App2)     -> GUILTY (oldest unfinished, wedged shader)
     *   seq 43 (WS)       -> INNOCENT (compositor frame queued behind App2)
     *   seq 44 (App2)     -> GUILTY (same guilty context queued a second IB)
     *   seq 45 (Media3)   -> INNOCENT (peer compute/media job)
     *   seq 46 (WS)       -> INNOCENT (next compositor frame)
     */
    const phx_batch_submission_t subs[7] = {
        { 40u, 1u, 100,  8u },
        { 41u, 2u, 3001, 9u },
        { 42u, 2u, 3001, 9u },
        { 43u, 1u, 100,  8u },
        { 44u, 2u, 3001, 9u },
        { 45u, 3u, 3002, 10u },
        { 46u, 1u, 100,  8u },
    };

    phx_batch_classification_t cls;
    CHECK_EQ_U32(phx_ctx_recovery_classify_batch(&rec, subs, 7u, 41u, true, &cls), PHX_CTX_REC_OK);
    CHECK(cls.found_guilty);
    CHECK_EQ_U64(cls.guilty_seq, 42u);
    CHECK_EQ_U32(cls.guilty_ctx_id, 2u);
    CHECK_EQ_I32(cls.guilty_pid, 3001);
    CHECK_EQ_U32(cls.guilty_vmid, 9u);
    CHECK_EQ_U32(cls.completed_count, 2u);
    CHECK_EQ_U32(cls.guilty_count, 2u);
    CHECK_EQ_U32(cls.innocent_count, 3u);
    CHECK_EQ_U32(cls.compositor_innocent_count, 2u);

    CHECK_EQ_U32(cls.blame[0], PHX_BLAME_COMPLETED);
    CHECK_EQ_U32(cls.blame[1], PHX_BLAME_COMPLETED);
    CHECK_EQ_U32(cls.blame[2], PHX_BLAME_GUILTY);
    CHECK_EQ_U32(cls.blame[3], PHX_BLAME_INNOCENT);
    CHECK_EQ_U32(cls.blame[4], PHX_BLAME_GUILTY);
    CHECK_EQ_U32(cls.blame[5], PHX_BLAME_INNOCENT);
    CHECK_EQ_U32(cls.blame[6], PHX_BLAME_INNOCENT);

    /* WindowServer has 2 innocent_drops recorded, 0 hangs, still HEALTHY. */
    phx_ctx_entry_t ws_e, app_e, media_e;
    CHECK_EQ_U32(phx_ctx_recovery_get_entry(&rec, 1u, &ws_e), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_get_entry(&rec, 2u, &app_e), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_get_entry(&rec, 3u, &media_e), PHX_CTX_REC_OK);
    CHECK_EQ_U32(ws_e.innocent_drops, 2u);
    CHECK_EQ_U32(ws_e.hang_count, 0u);
    CHECK_EQ_U32(ws_e.state, PHX_CTX_STATE_HEALTHY);
    CHECK_EQ_U32(media_e.innocent_drops, 1u);
    CHECK_EQ_U32(app_e.innocent_drops, 0u);

    /* All completed batch -> found_guilty == false. */
    CHECK_EQ_U32(phx_ctx_recovery_classify_batch(&rec, subs, 7u, 50u, false, &cls), PHX_CTX_REC_OK);
    CHECK(!cls.found_guilty);
    CHECK_EQ_U32(cls.completed_count, 7u);
    CHECK_EQ_U32(cls.guilty_count, 0u);
    CHECK_EQ_U32(cls.innocent_count, 0u);

    /* Unsorted input order still picks the minimum seq > hw_fence as guilty. */
    const phx_batch_submission_t unsorted[3] = {
        { 105u, 1u, 100, 8u },
        { 102u, 2u, 3001, 9u },
        { 103u, 3u, 3002, 10u },
    };
    CHECK_EQ_U32(phx_ctx_recovery_classify_batch(&rec, unsorted, 3u, 100u, false, &cls), PHX_CTX_REC_OK);
    CHECK(cls.found_guilty);
    CHECK_EQ_U64(cls.guilty_seq, 102u);
    CHECK_EQ_U32(cls.guilty_ctx_id, 2u);
    CHECK_EQ_U32(cls.blame[0], PHX_BLAME_INNOCENT);
    CHECK_EQ_U32(cls.blame[1], PHX_BLAME_GUILTY);
    CHECK_EQ_U32(cls.blame[2], PHX_BLAME_INNOCENT);
}

/* ---- 6. Cooldown expiry, clean unban, sticky-ban mode & PID reuse hygiene ------------------- */

static void test_cooldown_unban_and_pid_reuse_hygiene(void)
{
    phx_ctx_recovery_t rec;
    CHECK_EQ_U32(phx_ctx_recovery_init(&rec, NULL), PHX_CTX_REC_OK);

    const uint64_t t0 = 200ull * PHX_CTX_NS_PER_SEC;
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 5u, 8080, PHX_CTX_ROLE_APP, t0), PHX_CTX_REC_OK);

    phx_recovery_decision_t dec;
    for (uint32_t i = 0; i < 3u; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 5u, 9u, PHX_HANG_EVENT_TIMEOUT,
                                               t0 + (i + 1u) * PHX_CTX_NS_PER_SEC, &dec),
                     PHX_CTX_REC_OK);
    }
    CHECK(dec.context_banned);
    const uint64_t expire_ns = dec.cooldown_until_ns;
    CHECK_EQ_U64(expire_ns, t0 + 3ull * PHX_CTX_NS_PER_SEC + PHX_CTX_DEFAULT_COOLDOWN_NS);

    /* Just before cooldown expiry: still rejected. */
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 5u, expire_ns - 1ull), PHX_SUBMIT_REJECT_BANNED);
    CHECK_EQ_U32(phx_ctx_recovery_tick(&rec, expire_ns - 1ull), 0u);

    /* At exact cooldown expiry: tick unbans cleanly and clears sliding window. */
    CHECK_EQ_U32(phx_ctx_recovery_tick(&rec, expire_ns), 1u);
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 5u, expire_ns), PHX_SUBMIT_ALLOW);

    phx_ctx_entry_t e;
    CHECK_EQ_U32(phx_ctx_recovery_get_entry(&rec, 5u, &e), PHX_CTX_REC_OK);
    CHECK_EQ_U32(e.state, PHX_CTX_STATE_HEALTHY);
    CHECK_EQ_U32(e.window_hangs, 0u);
    CHECK_EQ_U32(e.hang_count, 3u); /* lifetime preserved */
    CHECK_EQ_U32(e.ban_count, 1u);

    /* PID reuse hygiene: ban ctx 5 + ctx 6 under PID 8080, then purge PID 8080 on exit. */
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 6u, 8080, PHX_CTX_ROLE_APP, expire_ns + 1ull), PHX_CTX_REC_OK);
    for (uint32_t i = 0; i < 3u; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 5u, 9u, PHX_HANG_EVENT_TIMEOUT,
                                               expire_ns + 10ull + i, &dec),
                     PHX_CTX_REC_OK);
    }
    CHECK(dec.context_banned);
    phx_ctx_entry_t old_e;
    CHECK_EQ_U32(phx_ctx_recovery_get_entry(&rec, 5u, &old_e), PHX_CTX_REC_OK);
    const uint32_t old_gen = old_e.pid_gen;

    CHECK_EQ_U32(phx_ctx_recovery_purge_pid(&rec, 8080), 2u);

    phx_ctx_recovery_stats_t st;
    CHECK_EQ_U32(phx_ctx_recovery_get_stats(&rec, &st), PHX_CTX_REC_OK);
    CHECK_EQ_U32(st.active_contexts, 0u);
    CHECK_EQ_U32(st.banned_contexts, 0u);

    /* A brand new process reuses PID 8080 and ctx_id 5: must start completely clean with new pid_gen. */
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 5u, 8080, PHX_CTX_ROLE_APP, expire_ns + 100ull), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 5u, expire_ns + 101ull), PHX_SUBMIT_ALLOW);
    CHECK_EQ_U32(phx_ctx_recovery_get_entry(&rec, 5u, &e), PHX_CTX_REC_OK);
    CHECK(e.pid_gen > old_gen);
    CHECK_EQ_U32(e.hang_count, 0u);
    CHECK_EQ_U32(e.state, PHX_CTX_STATE_HEALTHY);

    /* Sticky ban mode (allow_cooldown_unban = false): never unbans until unregister/restart. */
    phx_ctx_recovery_config_t sticky_cfg;
    phx_ctx_recovery_default_config(&sticky_cfg);
    sticky_cfg.allow_cooldown_unban = false;
    CHECK_EQ_U32(phx_ctx_recovery_init(&rec, &sticky_cfg), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 7u, 9090, PHX_CTX_ROLE_APP, t0), PHX_CTX_REC_OK);
    for (uint32_t i = 0; i < 3u; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 7u, 9u, PHX_HANG_EVENT_TIMEOUT, t0 + i + 1ull, &dec),
                     PHX_CTX_REC_OK);
    }
    CHECK(dec.context_banned);
    CHECK_EQ_U64(dec.cooldown_until_ns, 0ull);
    CHECK_EQ_U32(phx_ctx_recovery_tick(&rec, t0 + 10000ull * PHX_CTX_NS_PER_SEC), 0u);
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 7u, t0 + 10000ull * PHX_CTX_NS_PER_SEC),
                 PHX_SUBMIT_REJECT_BANNED);
}

/* ---- 7. GPUVM page-fault accumulation -> ban ------------------------------------------------ */

static void test_gpuvm_page_fault_escalation(void)
{
    phx_ctx_recovery_t rec;
    CHECK_EQ_U32(phx_ctx_recovery_init(&rec, NULL), PHX_CTX_REC_OK);

    const uint64_t t0 = 300ull * PHX_CTX_NS_PER_SEC;
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 20u, 7777, PHX_CTX_ROLE_COMPUTE_MEDIA, t0), PHX_CTX_REC_OK);

    phx_recovery_decision_t dec;
    /* Default threshold = 5 page faults in 60s. First 4 -> queue reset, 5th -> CTX_BAN. */
    for (uint32_t i = 0; i < 4u; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 20u, 11u, PHX_HANG_EVENT_PAGE_FAULT,
                                               t0 + (i + 1u) * PHX_CTX_NS_PER_SEC, &dec),
                     PHX_CTX_REC_OK);
        CHECK_EQ_U32(dec.action, PHX_RECOVERY_QUEUE_RESET);
        CHECK(!dec.context_banned);
        CHECK_EQ_U32(dec.window_page_faults, i + 1u);
    }

    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 20u, 11u, PHX_HANG_EVENT_PAGE_FAULT,
                                           t0 + 5ull * PHX_CTX_NS_PER_SEC, &dec),
                 PHX_CTX_REC_OK);
    CHECK_EQ_U32(dec.action, PHX_RECOVERY_CTX_BAN);
    CHECK(dec.context_banned);
    CHECK_EQ_U32(dec.window_page_faults, 5u);
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 20u, t0 + 6ull * PHX_CTX_NS_PER_SEC),
                 PHX_SUBMIT_REJECT_BANNED);
}

/* ---- 8. Soft-reset storm across multiple independent contexts -> FAIL_CLOSED ---------------- */

static void test_soft_reset_storm_fail_closed(void)
{
    phx_ctx_recovery_t rec;
    CHECK_EQ_U32(phx_ctx_recovery_init(&rec, NULL), PHX_CTX_REC_OK);

    const uint64_t t0 = 900ull * PHX_CTX_NS_PER_SEC;
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 1u, 100, PHX_CTX_ROLE_COMPOSITOR, t0), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 2u, 2001, PHX_CTX_ROLE_APP, t0), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 3u, 2002, PHX_CTX_ROLE_APP, t0), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 4u, 2003, PHX_CTX_ROLE_APP, t0), PHX_CTX_REC_OK);

    phx_recovery_decision_t dec;

    /* 3 soft resets from ONE context alone must NOT trip multi-context storm (distinct_ctx_min = 2). */
    for (uint32_t i = 0; i < 3u; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 2u, 9u, PHX_HANG_EVENT_QUEUE_RESET_FAIL,
                                               t0 + (i + 1u) * PHX_CTX_NS_PER_SEC, &dec),
                     PHX_CTX_REC_OK);
        CHECK_EQ_U32(dec.action, PHX_RECOVERY_SOFT_RESET);
        CHECK(!dec.disable_gfxoff);
    }

    /* Even a 4th soft reset from the SAME context 2 still has distinct_count == 1 -> SOFT_RESET only. */
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 2u, 9u, PHX_HANG_EVENT_QUEUE_RESET_FAIL,
                                           t0 + 4ull * PHX_CTX_NS_PER_SEC, &dec),
                 PHX_CTX_REC_OK);
    CHECK_EQ_U32(dec.action, PHX_RECOVERY_SOFT_RESET);
    CHECK(!dec.disable_gfxoff);

    /* Now an INDEPENDENT context (ctx 3) also triggers a soft reset inside storm_window_ns (30s):
     * 5 resets in window across 2 distinct contexts -> trips Stage 4 PHX_RECOVERY_FAIL_CLOSED! */
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 3u, 10u, PHX_HANG_EVENT_QUEUE_RESET_FAIL,
                                           t0 + 5ull * PHX_CTX_NS_PER_SEC, &dec),
                 PHX_CTX_REC_OK);
    CHECK_EQ_U32(dec.action, PHX_RECOVERY_FAIL_CLOSED);
    CHECK(dec.disable_gfxoff);
    CHECK(dec.disable_native_optin);
    CHECK(dec.preserve_display);

    /* In fail-closed mode:
     *   - Innocent non-compositor apps (ctx 4) are refused with PHX_SUBMIT_REJECT_FAIL_CLOSED,
     *   - WindowServer (ctx 1, COMPOSITOR) is allowed in degraded mode (PHX_SUBMIT_ALLOW_DEGRADED)
     *     so display composition stays alive. */
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 4u, t0 + 6ull * PHX_CTX_NS_PER_SEC),
                 PHX_SUBMIT_REJECT_FAIL_CLOSED);
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 1u, t0 + 6ull * PHX_CTX_NS_PER_SEC),
                 PHX_SUBMIT_ALLOW_DEGRADED);

    phx_ctx_recovery_stats_t st;
    CHECK_EQ_U32(phx_ctx_recovery_get_stats(&rec, &st), PHX_CTX_REC_OK);
    CHECK(st.fail_closed_active);
    CHECK(st.gfxoff_forced_off);
    CHECK(st.native_optin_forced_off);
    CHECK_EQ_U32(st.fail_closed_trips, 1u);
    CHECK_EQ_U64(st.last_fail_closed_ns, t0 + 5ull * PHX_CTX_NS_PER_SEC);

    /* Manual clear restores normal admission for healthy non-banned contexts. */
    CHECK_EQ_U32(phx_ctx_recovery_clear_fail_closed(&rec), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 4u, t0 + 7ull * PHX_CTX_NS_PER_SEC), PHX_SUBMIT_ALLOW);
    CHECK_EQ_U32(phx_ctx_recovery_check_submit(&rec, 1u, t0 + 7ull * PHX_CTX_NS_PER_SEC), PHX_SUBMIT_ALLOW);
}

/* ---- 9. Table exhaustion, boundary safety & overflow/NULL hardening ------------------------- */

static void test_table_exhaustion_and_boundary_safety(void)
{
    phx_ctx_recovery_t rec;
    CHECK_EQ_U32(phx_ctx_recovery_init(NULL, NULL), PHX_CTX_REC_ERR_INVALID);
    CHECK_EQ_U32(phx_ctx_recovery_init(&rec, NULL), PHX_CTX_REC_OK);

    /* Invalid arguments */
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 0u, 100, PHX_CTX_ROLE_APP, 1ull), PHX_CTX_REC_ERR_INVALID);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 1u, -1, PHX_CTX_ROLE_APP, 1ull), PHX_CTX_REC_ERR_INVALID);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 1u, 100, (phx_ctx_role_t)99, 1ull), PHX_CTX_REC_ERR_INVALID);
    CHECK_EQ_U32(phx_ctx_recovery_unregister(&rec, 0u), PHX_CTX_REC_ERR_INVALID);
    CHECK_EQ_U32(phx_ctx_recovery_unregister(&rec, 42u), PHX_CTX_REC_ERR_NOTFOUND);
    CHECK_EQ_U32(phx_ctx_recovery_bind_vmid(&rec, 42u, 8u), PHX_CTX_REC_ERR_NOTFOUND);
    CHECK_EQ_U32(phx_ctx_recovery_note_healthy(&rec, 42u, 1ull), PHX_CTX_REC_ERR_NOTFOUND);

    phx_recovery_decision_t dec;
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 1u, 8u, (phx_hang_event_kind_t)99, 1ull, &dec),
                 PHX_CTX_REC_ERR_INVALID);
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 1u, 8u, PHX_HANG_EVENT_TIMEOUT, 1ull, NULL),
                 PHX_CTX_REC_ERR_INVALID);

    phx_batch_classification_t cls;
    CHECK_EQ_U32(phx_ctx_recovery_classify_batch(&rec, NULL, 1u, 0u, false, &cls), PHX_CTX_REC_ERR_INVALID);
    CHECK_EQ_U32(phx_ctx_recovery_classify_batch(&rec, NULL, 0u, 0u, false, &cls), PHX_CTX_REC_OK);
    CHECK(!cls.found_guilty);
    phx_batch_submission_t dummy = { 1u, 1u, 100, 8u };
    CHECK_EQ_U32(phx_ctx_recovery_classify_batch(&rec, &dummy, PHX_CTX_RECOVERY_MAX_BATCH_ENTRIES + 1u,
                                                 0u, false, &cls),
                 PHX_CTX_REC_ERR_INVALID);

    /* Fill all 96 slots cleanly. */
    for (uint32_t i = 1u; i <= PHX_CTX_RECOVERY_MAX_CONTEXTS; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_register(&rec, i, (int32_t)(1000u + i), PHX_CTX_ROLE_APP, i),
                     PHX_CTX_REC_OK);
    }
    /* Duplicate rejected. */
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 1u, 1001, PHX_CTX_ROLE_APP, 100ull), PHX_CTX_REC_ERR_EXISTS);
    /* 97th context fails with FULL and increments table_exhaustions. */
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 97u, 1097, PHX_CTX_ROLE_APP, 100ull), PHX_CTX_REC_ERR_FULL);

    phx_ctx_recovery_stats_t st;
    CHECK_EQ_U32(phx_ctx_recovery_get_stats(&rec, &st), PHX_CTX_REC_OK);
    CHECK_EQ_U32(st.active_contexts, PHX_CTX_RECOVERY_MAX_CONTEXTS);
    CHECK_EQ_U32(st.peak_contexts, PHX_CTX_RECOVERY_MAX_CONTEXTS);
    CHECK_EQ_U32(st.table_exhaustions, 1u);

    /* Free one slot, re-register succeeds. */
    CHECK_EQ_U32(phx_ctx_recovery_unregister(&rec, 50u), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_register(&rec, 97u, 1097, PHX_CTX_ROLE_APP, 200ull), PHX_CTX_REC_OK);

    /* Timestamp overflow / near-UINT64_MAX saturation safety (zero UB). */
    const uint64_t near_max = UINT64_MAX - 10ull;
    for (uint32_t i = 0; i < 3u; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 97u, 12u, PHX_HANG_EVENT_TIMEOUT,
                                               near_max + i, &dec),
                     PHX_CTX_REC_OK);
    }
    CHECK(dec.context_banned);
    CHECK_EQ_U64(dec.cooldown_until_ns, UINT64_MAX);

    /* Backwards / non-monotonic timestamp must not underflow or crash. */
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 1u, 8u, PHX_HANG_EVENT_TIMEOUT, 1000ull, &dec), PHX_CTX_REC_OK);
    CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 1u, 8u, PHX_HANG_EVENT_TIMEOUT, 500ull, &dec), PHX_CTX_REC_OK);
    CHECK_EQ_U32(dec.window_hangs, 2u);

    /* Ring wrap stress: >32 hangs on one context never overflows ring buffer. */
    for (uint32_t i = 0; i < 40u; i++) {
        CHECK_EQ_U32(phx_ctx_recovery_on_event(&rec, 2u, 9u, PHX_HANG_EVENT_TIMEOUT,
                                               10000ull + (uint64_t)i * PHX_CTX_NS_PER_MS, &dec),
                     PHX_CTX_REC_OK);
    }
    phx_ctx_entry_t e2;
    CHECK_EQ_U32(phx_ctx_recovery_get_entry(&rec, 2u, &e2), PHX_CTX_REC_OK);
    CHECK_EQ_U32(e2.hang_count, 40u);
    CHECK_EQ_U32(e2.hang_ts_count, PHX_CTX_RECOVERY_MAX_FAULT_EVENTS);
    CHECK_EQ_U32(e2.window_hangs, PHX_CTX_RECOVERY_MAX_FAULT_EVENTS);
}

int main(void)
{
    test_role_classification_and_names();
    test_single_hang_queue_reset_ok_ws_unaffected();
    test_repeat_offender_banned_and_fast_rejected();
    test_compositor_immunity_and_system_threshold();
    test_guilty_vs_innocent_batch_attribution();
    test_cooldown_unban_and_pid_reuse_hygiene();
    test_gpuvm_page_fault_escalation();
    test_soft_reset_storm_fail_closed();
    test_table_exhaustion_and_boundary_safety();

    if (g_failures != 0) {
        fprintf(stderr, "test_ctx_recovery: FAILED (%d failures out of %d checks)\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_ctx_recovery: OK (%d checks, 0 failures, ASan+UBSan clean)\n", g_checks);
    return 0;
}
