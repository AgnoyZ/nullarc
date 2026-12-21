/*
 * test_nmplugin_res2_guard.c -- offline ASan/UBSan unit tests for the pure
 * Item 210 residency guard policy (src/nmplugin/nvmtl_res2_guard.c).
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * No device, no Vulkan instance, no Metal, no sysctl, no file writes.
 */
#include "nvmtl_res2_guard.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned g_fail;
static unsigned g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } \
} while (0)

static const uint64_t MB = 1ull << 20;

/* 1. Accounting: the exact "budget 512 MB used 0 MB (measured)" distortion. */
static void test_accounting_zero_used(void)
{
    nvmtl_res2_accounting_in in = {
        .card_bytes = 512 * MB,
        .budget_bytes = 512 * MB,
        .used_bytes = 0,
        .our_vram_bytes = 135 * MB,
        .pending_delta_bytes = 0,
        .fallback_budget_bytes = 358 * MB,
        .fallback_used_bytes = 135 * MB,
        .measured = 1,
    };
    nvmtl_res2_accounting_out out;
    nvmtl_res2_guard_account(&in, 1024 * MB, &out);
    CHECK(out.used_bytes >= 135 * MB, "used collapsed below our own images: %llu", (unsigned long long)out.used_bytes);
    CHECK(out.measured == 0, "impossible zero usage must be reported unmeasured");
    CHECK(out.distorted == 1, "distortion must be flagged");
    CHECK(out.headroom_bytes <= 512 * MB / 4, "headroom not clamped to card/4: %llu", (unsigned long long)out.headroom_bytes);
    CHECK(out.ceiling_bytes <= 512 * MB, "ceiling above card: %llu", (unsigned long long)out.ceiling_bytes);

    /* used lifted to our images, measured retained. */
    in.used_bytes = 20 * MB;
    nvmtl_res2_guard_account(&in, 128 * MB, &out);
    CHECK(out.used_bytes == 135 * MB && out.measured == 1, "used should lift to our images and stay measured");
    CHECK(out.distorted == 1, "lift must be flagged distorted");
}

static void test_accounting_fallback_and_overflow(void)
{
    nvmtl_res2_accounting_in in = {
        .card_bytes = 512 * MB,
        .budget_bytes = 0,
        .used_bytes = 0,
        .our_vram_bytes = 300 * MB,
        .pending_delta_bytes = 10 * MB,
        .fallback_budget_bytes = 358 * MB,
        .fallback_used_bytes = 300 * MB,
        .measured = 0,
    };
    nvmtl_res2_accounting_out out;
    nvmtl_res2_guard_account(&in, 1024 * MB, &out);
    CHECK(out.measured == 0, "fallback must be unmeasured");
    CHECK(out.used_bytes >= 310 * MB, "fallback used missing our images/pending");
    const uint64_t expect_ceiling = (358 * MB) * 10ull / 9ull;
    CHECK(out.ceiling_bytes == expect_ceiling, "fallback ceiling mismatch %llu vs %llu",
          (unsigned long long)out.ceiling_bytes, (unsigned long long)expect_ceiling);
    CHECK(out.free_bytes == expect_ceiling - 310 * MB, "free mismatch %llu", (unsigned long long)out.free_bytes);

    /* Zero budget and zero fallback still yields a card-based estimate. */
    memset(&in, 0, sizeof in);
    in.card_bytes = 2ull << 30;
    in.our_vram_bytes = 100 * MB;
    nvmtl_res2_guard_account(&in, 0, &out);
    CHECK(out.budget_bytes == (2ull << 30) / 10 * 7, "zero budget should fall back to card*7/10");
    CHECK(out.used_bytes == 100 * MB, "zero fallback used should be our images");

    CHECK(nvmtl_res2_guard_sat_add(UINT64_MAX - 5, 100) == UINT64_MAX, "sat_add overflow");
    CHECK(nvmtl_res2_guard_sat_mul(UINT64_MAX / 2, 4) == UINT64_MAX, "sat_mul overflow");
}

static void test_gate_and_target(void)
{
    nvmtl_res2_accounting_in in = {
        .card_bytes = 512 * MB,
        .budget_bytes = 512 * MB,
        .used_bytes = 135 * MB,
        .our_vram_bytes = 135 * MB,
        .measured = 1,
    };
    nvmtl_res2_accounting_out out;
    nvmtl_res2_guard_account(&in, 1024 * MB, &out);
    CHECK(!nvmtl_res2_guard_gate(&out, 1 * MB), "small allocation should fit");
    CHECK(nvmtl_res2_guard_gate(&out, 400 * MB), "oversized allocation should gate");

    const uint64_t target = nvmtl_res2_guard_pressure_target(&out, 256 * MB, 32 * MB);
    CHECK(target <= out.ceiling_bytes, "pressure target %llu above ceiling %llu",
          (unsigned long long)target, (unsigned long long)out.ceiling_bytes);
    /* The old raw formula was headroom(1024) + margin(256) + want(32) = 1292 MB. */
    CHECK(target < 1292 * MB, "pressure target not clamped away from the old 1292 MB");

    /* On a 16 GB card a 1 GB headroom is legitimate and stays. */
    nvmtl_res2_accounting_in big = {
        .card_bytes = 16ull << 30, .budget_bytes = 16ull << 30, .used_bytes = 1ull << 30,
        .our_vram_bytes = 1ull << 30, .measured = 1,
    };
    nvmtl_res2_guard_account(&big, 1024 * MB, &out);
    CHECK(out.headroom_bytes == 1024 * MB, "large-card headroom should remain 1 GB");
}

/* 2. Batch chunking: 71+ mixed-size textures obey both caps, conserve bytes. */
static void test_batch_chunking(void)
{
    const unsigned N = 71;
    uint64_t sizes[N];
    uint64_t total = 0;
    for (unsigned i = 0; i < N; i++) {
        sizes[i] = (uint64_t)(1 + (i * 37) % 12) * MB / 2; /* 0.5 .. 6 MB mixed */
        total += sizes[i];
    }

    nvmtl_res2_batch_policy p;
    nvmtl_res2_batch_policy_defaults(&p);
    CHECK(p.max_textures == 16 && p.max_bytes == 32 * MB, "unexpected defaults");

    unsigned count = 0, batches = 0, processed = 0;
    uint64_t bytes = 0, moved = 0;
    unsigned max_seen = 0;
    uint64_t max_bytes_seen = 0;
    for (unsigned i = 0; i < N; i++) {
        if (nvmtl_res2_batch_should_flush(&p, count, bytes, sizes[i])) {
            CHECK(count > 0 && count <= p.max_textures, "batch count %u over cap", count);
            CHECK(bytes <= p.max_bytes, "batch bytes %llu over cap", (unsigned long long)bytes);
            if (count > max_seen) max_seen = count;
            if (bytes > max_bytes_seen) max_bytes_seen = bytes;
            batches++; moved += bytes; processed += count;
            count = 0; bytes = 0;
        }
        count++; bytes += sizes[i];
    }
    if (count) {
        CHECK(count <= p.max_textures, "final batch count %u over cap", count);
        CHECK(bytes <= p.max_bytes, "final batch bytes over cap");
        if (count > max_seen) max_seen = count;
        if (bytes > max_bytes_seen) max_bytes_seen = bytes;
        batches++; moved += bytes; processed += count;
    }
    CHECK(processed == N, "dropped textures: processed %u of %u", processed, N);
    CHECK(moved == total, "byte conservation broken: %llu vs %llu",
          (unsigned long long)moved, (unsigned long long)total);
    CHECK(max_seen <= 16, "largest batch held %u textures", max_seen);
    CHECK(max_bytes_seen <= 32 * MB, "largest batch held %llu bytes", (unsigned long long)max_bytes_seen);
    CHECK(batches >= (N + 15) / 16, "too few batches %u for %u textures", batches, N);
    printf("  batch chunking: %u textures, %u batches, max %u tex / %llu MB, %llu MB conserved\n",
           N, batches, max_seen, (unsigned long long)(max_bytes_seen >> 20), (unsigned long long)(moved >> 20));

    /* An oversized single texture gets a batch of its own, never dropped. */
    count = 0; bytes = 0;
    CHECK(!nvmtl_res2_batch_should_flush(&p, 0, 0, 64 * MB), "first oversized texture must be admitted");
    count = 1; bytes = 64 * MB;
    CHECK(nvmtl_res2_batch_should_flush(&p, count, bytes, 1 * MB), "next texture must flush the oversized batch");
    CHECK(nvmtl_res2_batch_should_flush(&p, 16, 1 * MB, 1 * MB), "count cap must flush");
}

static void test_batch_env_clamps(void)
{
    nvmtl_res2_batch_policy p;
    nvmtl_res2_batch_policy_defaults(&p);
    nvmtl_res2_batch_policy_from_env(&p, "9999", "99999");
    CHECK(p.max_textures == NVMTL_RES2_BATCH_MAX_TEX_CEILING, "env texture ceiling not applied");
    CHECK(p.max_bytes == NVMTL_RES2_BATCH_MAX_BYTES_CEILING, "env byte ceiling not applied");

    nvmtl_res2_batch_policy_defaults(&p);
    nvmtl_res2_batch_policy_from_env(&p, "0", "junk");
    CHECK(p.max_textures == 16 && p.max_bytes == 32 * MB, "invalid env must keep defaults");

    nvmtl_res2_batch_policy_from_env(&p, "8", "48");
    CHECK(p.max_textures == 8 && p.max_bytes == 48 * MB, "valid env not applied");
}

/* 3. Drain accounting and bounded backoff/timeout. */
static void test_drain(void)
{
    nvmtl_res2_drain_policy p;
    nvmtl_res2_drain_policy_defaults(&p);
    CHECK(p.timeout_us == 16000 && p.initial_backoff_us == 200, "unexpected drain defaults");
    nvmtl_res2_drain_policy_from_env(&p, "9999999");
    CHECK(p.timeout_us == NVMTL_RES2_DRAIN_TIMEOUT_US_CEILING, "drain env ceiling not applied");
    nvmtl_res2_drain_policy_from_env(&p, "0");
    CHECK(p.timeout_us == NVMTL_RES2_DRAIN_TIMEOUT_US_CEILING, "invalid drain env changed value");

    nvmtl_res2_drain_policy d;
    nvmtl_res2_drain_policy_defaults(&d);
    d.timeout_us = 16000;

    /* Completes after 4 steps: simulates a lagging census that catches up. */
    uint64_t now = 1000000000ull;
    nvmtl_res2_drain_wait w;
    nvmtl_res2_drain_wait_init(&w, &d, now);
    unsigned steps = 0;
    uint64_t sleep_us = 0;
    while (nvmtl_res2_drain_wait_next(&w, now, &sleep_us)) {
        CHECK(sleep_us > 0 && sleep_us <= d.max_backoff_us, "backoff out of range %llu", (unsigned long long)sleep_us);
        now += sleep_us * 1000ull;
        if (++steps == 4) break;
    }
    CHECK(steps == 4, "drain wait did not step");
    CHECK(w.elapsed_us <= 16000, "elapsed exceeded timeout: %llu", (unsigned long long)w.elapsed_us);

    /* Never completes: bounded by the deadline. */
    nvmtl_res2_drain_wait_init(&w, &d, 0);
    now = 0; steps = 0;
    while (nvmtl_res2_drain_wait_next(&w, now, &sleep_us)) {
        now += sleep_us * 1000ull;
        if (++steps > 100000) { CHECK(0, "drain wait did not terminate"); break; }
    }
    CHECK(w.timed_out == 1, "timeout not flagged");
    CHECK(now >= 16000000ull && now <= 16000000ull + 8000ull, "timeout not bounded near 16 ms: %llu", (unsigned long long)now);

    /* Freed accounting must not be fooled by a lagging budget. */
    CHECK(nvmtl_res2_guard_drained_bytes(0, 7 *MB) == 7 * MB, "drained bytes lost when budget shows 0");
    CHECK(nvmtl_res2_guard_drained_bytes(9 * MB, 2 * MB) == 9 * MB, "budget delta should win when larger");
    CHECK(nvmtl_res2_guard_drained_bytes(0, 0) == 0, "no drain should be zero");
}

/* 4. Fence wait policy: WindowServer bounded below its watchdog. */
static void test_wait_policy(void)
{
    nvmtl_res2_wait_policy w;
    nvmtl_res2_wait_policy_resolve(5000, 1, -1, &w);
    CHECK(w.give_up_ms <= NVMTL_RES2_WS_GIVE_UP_CAP_MS, "WS give-up above watchdog cap: %ld", w.give_up_ms);
    CHECK(w.give_up_ms > 0 && w.give_up_ms >= w.budget_ms, "WS give-up invalid %ld", w.give_up_ms);
    CHECK(w.slice_ms <= NVMTL_RES2_WAIT_SLICE_CAP_MS, "WS slice above cap: %ld", w.slice_ms);
    CHECK(w.slice_ms > 0, "WS slice must be positive");

    nvmtl_res2_wait_policy_resolve(60000, 0, -1, &w);
    CHECK(w.give_up_ms == 600000, "non-WS give-up should be budget*10 (%ld)", w.give_up_ms);
    CHECK(w.slice_ms <= NVMTL_RES2_WAIT_SLICE_CAP_MS, "non-WS slice above cap: %ld", w.slice_ms);

    nvmtl_res2_wait_policy_resolve(5000, 1, 12000, &w);
    CHECK(w.give_up_ms == 12000, "env override not honored (%ld)", w.give_up_ms);

    nvmtl_res2_wait_policy_resolve(5000, 1, 900000, &w);
    CHECK(w.give_up_ms <= NVMTL_RES2_WS_GIVE_UP_CAP_MS, "WS env override escaped watchdog cap: %ld", w.give_up_ms);

    nvmtl_res2_wait_policy_resolve(0, 0, -1, &w);
    CHECK(w.budget_ms == 1 && w.give_up_ms >= 1 && w.slice_ms >= 1, "zero budget not sanitised");

    nvmtl_res2_wait_policy_resolve(100000000L, 0, -1, &w);
    CHECK(w.give_up_ms <= 36000000L, "huge budget overflowed give-up");
}

int main(void)
{
    test_accounting_zero_used();
    test_accounting_fallback_and_overflow();
    test_gate_and_target();
    test_batch_chunking();
    test_batch_env_clamps();
    test_drain();
    test_wait_policy();
    printf("test_nmplugin_res2_guard: %u checks, %u failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
