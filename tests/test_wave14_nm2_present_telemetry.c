/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_wave14_nm2_present_telemetry.c - Wave 14 W14-NM2 (Item 250) offline
 * ASan/UBSan suite:
 *   1. 100-frame + multi-resize bounded drawable/SurfaceShare present pool churn
 *      (live == 0 at end, peak <= pool, no stale geometry cache hit, monotonic
 *      fence sequence).
 *   2. Per-app native opt-in allowlist/profile parsing, WindowServer protection
 *      guard and backwards-compatible app-profiles.conf parsing.
 *   3. Structured telemetry KV/JSON formatting and counter accuracy.
 *
 * Strictly offline: zero Metal/IOKit/GPU calls.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_native_optin.h"
#include "nvmtl_app_profile.h"
#include "nvmtl_native_telemetry.h"
#include "nvmtl_present_drawable_pool.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static nvmtl_present_identity make_identity(uint32_t sid, uint32_t w, uint32_t h,
                                            uint64_t va, uint64_t cookie)
{
    nvmtl_present_identity id;
    memset(&id, 0, sizeof id);
    id.surface_id = sid;
    id.plane = 0u;
    id.width = w;
    id.height = h;
    id.bytes_per_row = ((w * 4u + 255u) & ~255u);
    id.gpu_va = va;
    id.length = (uint64_t)id.bytes_per_row * (uint64_t)h;
    id.share_cookie = cookie;
    id.format = NVMTL_PRESENT_FMT_BGRA8_UNORM;
    id.tiling = (uint32_t)NVMTL_PRESENT_TILING_LINEAR;
    return id;
}

static void test_present_pool_multiframe_and_resize(void)
{
    nvmtl_present_drawable_pool pool;
    nvmtl_present_pool_init(&pool, NVMTL_PRESENT_POOL_MAX_SLOTS);

    /* Case A: 60+ (100) continuous frames over a 3-drawable pool (256x256). */
    const uint32_t pool_ids[3] = { 100u, 101u, 102u };
    nvmtl_present_identity base[3];
    for (uint32_t i = 0u; i < 3u; i++)
        base[i] = make_identity(pool_ids[i], 256u, 256u, 0x400000010000ull + (uint64_t)i * 0x100000ull,
                                0xC000ull + i);
    uint64_t prev_fence = 0ull;
    int monotonic = 1;
    for (uint32_t f = 0u; f < 100u; f++) {
        const uint32_t i = f % 3u;
        uint64_t fseq = 0ull;
        CHECK(nvmtl_present_pool_acquire(&pool, &base[i], &fseq, NULL) == 0);
        CHECK(fseq != 0ull);
        if (fseq <= prev_fence) monotonic = 0;
        prev_fence = fseq;
    }
    CHECK(monotonic);
    nvmtl_present_pool_stats st;
    nvmtl_present_pool_get_stats(&pool, &st);
    CHECK(st.live == 3u);
    CHECK(st.exports == 3ull);
    CHECK(st.releases == 0ull);
    CHECK(st.updates == 97ull);
    CHECK(st.peak_live == 3u && st.peak_live <= st.capacity);
    CHECK(st.last_fence_seq == 100ull);

    /* Exact lookup succeeds; a stale geometry for the same surface id is never returned. */
    uint64_t lf = 0ull;
    CHECK(nvmtl_present_pool_lookup(&pool, &base[0], &lf) == 1 && lf == 100ull);
    nvmtl_present_identity stale0 = make_identity(100u, 384u, 256u, 0x400000010000ull, 0xC000ull);
    CHECK(nvmtl_present_pool_lookup(&pool, &stale0, &lf) == 0);

    /* Case B: resize 256x256 -> 384x256 reusing surface ids with new geometry (worst case).
     * Every stale slot retires before the new identity is admitted; live stays bounded. */
    for (uint32_t i = 0u; i < 3u; i++) {
        nvmtl_present_identity resized =
            make_identity(pool_ids[i], 384u, 256u, 0x400000010000ull + (uint64_t)i * 0x100000ull, 0xC100ull + i);
        uint64_t fseq = 0ull;
        CHECK(nvmtl_present_pool_acquire(&pool, &resized, &fseq, NULL) == 0 && fseq > prev_fence);
        prev_fence = fseq;
        CHECK(nvmtl_present_pool_lookup(&pool, &base[i], &lf) == 0);
        CHECK(nvmtl_present_pool_lookup(&pool, &resized, &lf) == 1);
    }
    nvmtl_present_pool_get_stats(&pool, &st);
    CHECK(st.live == 3u && st.peak_live == 3u && st.stale_rejects == 3ull);
    CHECK(st.releases == 3ull && st.exports == 6ull);

    /* Case C: resize 384x256 -> 128x128 with a reallocated drawable pool (new surface ids).
     * Retiring the old pool promptly releases its slots; peak stays <= pool capacity. */
    for (uint32_t i = 0u; i < 3u; i++) {
        nvmtl_present_identity old =
            make_identity(pool_ids[i], 384u, 256u, 0x400000010000ull + (uint64_t)i * 0x100000ull, 0xC100ull + i);
        CHECK(nvmtl_present_pool_retire_surface(&pool, old.surface_id, 0u) == 1u);
    }
    nvmtl_present_pool_get_stats(&pool, &st);
    CHECK(st.live == 0u);
    for (uint32_t i = 0u; i < 3u; i++) {
        nvmtl_present_identity small =
            make_identity(200u + i, 128u, 128u, 0x400000030000ull + (uint64_t)i * 0x100000ull, 0xC200ull + i);
        uint64_t fseq = 0ull;
        CHECK(nvmtl_present_pool_acquire(&pool, &small, &fseq, NULL) == 0 && fseq > prev_fence);
        prev_fence = fseq;
    }
    nvmtl_present_pool_get_stats(&pool, &st);
    CHECK(st.live == 3u && st.peak_live <= 4u && st.peak_live == 3u);

    /* Case D: capacity eviction (LRU) keeps live <= capacity even with 8 distinct drawables. */
    for (uint32_t i = 0u; i < 8u; i++) {
        nvmtl_present_identity extra =
            make_identity(300u + i, 64u, 64u, 0x400000050000ull + (uint64_t)i * 0x100000ull, 0xC300ull + i);
        uint64_t fseq = 0ull;
        CHECK(nvmtl_present_pool_acquire(&pool, &extra, &fseq, NULL) == 0);
    }
    nvmtl_present_pool_get_stats(&pool, &st);
    CHECK(st.live <= st.capacity && st.peak_live <= st.capacity);
    CHECK(st.evictions > 0ull);

    /* Identity from descriptor uses the exact present descriptor validator. */
    {
        nvmtl_present_desc d;
        memset(&d, 0, sizeof d);
        d.surface_id = 500u;
        d.plane = 0u;
        d.share_cookie = 0xE000ull;
        d.gpu_va = 0x400000070000ull;
        d.width = 64u;
        d.height = 64u;
        d.bytes_per_row = 256u;
        d.length = 256ull * 64ull;
        d.format = NVMTL_PRESENT_FMT_BGRA8_UNORM;
        d.tiling = (uint32_t)NVMTL_PRESENT_TILING_LINEAR;
        nvmtl_present_identity pid;
        CHECK(nvmtl_present_identity_from_desc(&d, &pid) == 1);
        CHECK(nvmtl_present_identity_valid(&pid) == 1);
        CHECK(pid.surface_id == 500u && pid.width == 64u && pid.bytes_per_row == 256u);
        d.bytes_per_row = 250u;
        CHECK(nvmtl_present_identity_from_desc(&d, &pid) == 0);
        CHECK(nvmtl_present_identity_from_desc(NULL, &pid) == 0);
    }

    /* Case E: invalid identities are refused fail-closed. */
    nvmtl_present_identity bad = make_identity(0u, 64u, 64u, 0x400000060000ull, 0xD000ull);
    CHECK(nvmtl_present_pool_acquire(&pool, &bad, NULL, NULL) == -1);
    bad = make_identity(401u, 64u, 64u, 0x400000060001ull, 0xD000ull); /* misaligned VA */
    CHECK(nvmtl_present_pool_acquire(&pool, &bad, NULL, NULL) == -1);
    bad = make_identity(401u, 64u, 64u, 0x400000060000ull, 0ull); /* zero cookie */
    CHECK(nvmtl_present_pool_acquire(&pool, &bad, NULL, NULL) == -1);
    bad = make_identity(401u, 64u, 64u, 0x400000060000ull, 0xD000ull);
    bad.tiling = (uint32_t)NVMTL_PRESENT_TILING_COMPRESSED;
    CHECK(nvmtl_present_pool_acquire(&pool, &bad, NULL, NULL) == -1);

    /* Teardown: all slots retired, live == 0, releases == exports. */
    CHECK(nvmtl_present_pool_retire_all(&pool) == st.live);
    nvmtl_present_pool_get_stats(&pool, &st);
    CHECK(st.live == 0u);
    CHECK(st.releases == st.exports);
    CHECK(st.peak_live <= st.capacity && st.peak_live <= NVMTL_PRESENT_POOL_MAX_SLOTS);
}

static void test_per_app_optin_and_profile(void)
{
    /* Allowlist parsing: exact match, whitespace, comma list. */
    CHECK(nvmtl_native_optin_allowlist_matches("AppA, AppB ,AppC", "AppB") == 1);
    CHECK(nvmtl_native_optin_allowlist_matches("AppA, AppB", "App") == 0);
    CHECK(nvmtl_native_optin_allowlist_matches("", "AppA") == 0);
    CHECK(nvmtl_native_optin_allowlist_matches(NULL, "AppA") == 0);

    /* Wildcards / blanket spellings fail closed for the whole list. */
    static const char *const bad_lists[] = {
        "*", "all", "1", "0", "*,AppA", "AppA,*", "all,AppA", "/Applications/AppA", "App*"
    };
    for (size_t i = 0; i < sizeof bad_lists / sizeof bad_lists[0]; i++) {
        CHECK(nvmtl_native_optin_allowlist_valid(bad_lists[i]) == 0);
        CHECK(nvmtl_native_optin_allowlist_matches(bad_lists[i], "AppA") == 0);
    }
    CHECK(nvmtl_native_optin_allowlist_valid("AppA,AppB") == 1);

    /* Default OFF when nothing opts in. */
    CHECK(nvmtl_native_optin_resolve("Safari", NULL, NVMTL_RUNTIME_INHERIT, NULL, NULL) == 0);
    CHECK(nvmtl_native_optin_resolve("Safari", "AppA,AppB", NVMTL_RUNTIME_INHERIT, NULL, NULL) == 0);
    CHECK(nvmtl_native_optin_resolve("AppA", "AppA,AppB", NVMTL_RUNTIME_INHERIT, NULL, NULL) == 1);
    CHECK(nvmtl_native_optin_resolve("Safari", NULL, 1, NULL, NULL) == 1);

    /* WindowServer / critical daemons never auto-enable, even when explicitly named. */
    CHECK(nvmtl_native_optin_critical_process("WindowServer") == 1);
    CHECK(nvmtl_native_optin_critical_process("loginwindow") == 1);
    CHECK(nvmtl_native_optin_critical_process("Dock") == 1);
    CHECK(nvmtl_native_optin_critical_process("Safari") == 0);
    CHECK(nvmtl_native_optin_resolve("WindowServer", "WindowServer", 1, NULL, NULL) == 0);
    CHECK(nvmtl_native_optin_resolve("WindowServer", "WindowServer", NVMTL_RUNTIME_INHERIT, NULL, NULL) == 0);
    CHECK(nvmtl_native_optin_resolve("WindowServer", "WindowServer", NVMTL_RUNTIME_INHERIT, "1", NULL) == 1);
    CHECK(nvmtl_native_optin_resolve("WindowServer", "WindowServer", NVMTL_RUNTIME_INHERIT, "yes", NULL) == 0);
    CHECK(nvmtl_native_optin_resolve("loginwindow", "loginwindow", 1, "1", NULL) == 1);

    /* Kill switch is unconditional. */
    CHECK(nvmtl_native_optin_resolve("AppA", "AppA", 1, "1", "1") == 0);
    CHECK(nvmtl_native_optin_resolve("AppA", "AppA", 1, "1", "0") == 1);

    /* app-profiles.conf backwards-compatible parsing with native_optin. */
    static const char cfg[] =
        "# long comment one two three four five six seven eight nine ten eleven twelve\n"
        "\n"
        "profile nativestack native_optin=1\n"
        "profile offstack native_optin=0\n"
        "profile inheritstack native_optin=inherit\n"
        "profile tuned unroll=0 native_optin=on\n"
        "app MyApp nativestack\n"
        "app OffApp offstack\n"
        "app InheritApp inheritstack\n"
        "app TunedApp tuned\n"
        "app \"Google Chrome\" nativestack\n";
    nvmtl_app_profile p;
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "MyApp", &p) == 0);
    CHECK(p.matched == 1 && p.native_optin == 1);
    CHECK(p.runtime_only == 1); /* native_optin is runtime-only: cache tag stays empty */
    char tag[NVMTL_APP_PROFILE_TAG_MAX];
    nvmtl_profile_tag(&p, tag, sizeof tag);
    CHECK(tag[0] == 0);
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "OffApp", &p) == 0 && p.native_optin == 0);
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "InheritApp", &p) == 0 &&
          p.native_optin == NVMTL_RUNTIME_INHERIT);
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "TunedApp", &p) == 0 &&
          p.native_optin == 1 && p.options.unroll == 0 && p.runtime_only == 0);
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "Google Chrome", &p) == 0 && p.native_optin == 1);
    CHECK(nvmtl_profile_parse(cfg, strlen(cfg), "OtherApp", &p) == 0 && p.matched == 0 &&
          p.native_optin == NVMTL_RUNTIME_INHERIT);

    /* Malformed native_optin values still refuse the file. */
    static const char bad_opt[] = "profile x native_optin=maybe\napp A x\n";
    CHECK(nvmtl_profile_parse(bad_opt, strlen(bad_opt), "A", &p) == -1);
    /* Existing 8-token bound is unchanged (comment still skipped before tokenizer). */
    static const char nine_tokens[] =
        "profile x native_optin=1 unroll=1 surface_commit_wait=1 schedule_after_surface_writes=1 "
        "ws_wait_internal=1 surface_commit_wait_ms=100 extra=1\n";
    CHECK(nvmtl_profile_parse(nine_tokens, strlen(nine_tokens), "A", &p) == -1);
}

static void test_telemetry_format(void)
{
    CHECK(nvmtl_native_telemetry_mode_parse(NULL) == NVMTL_TELEMETRY_MODE_OFF);
    CHECK(nvmtl_native_telemetry_mode_parse("") == NVMTL_TELEMETRY_MODE_OFF);
    CHECK(nvmtl_native_telemetry_mode_parse("0") == NVMTL_TELEMETRY_MODE_OFF);
    CHECK(nvmtl_native_telemetry_mode_parse("yes") == NVMTL_TELEMETRY_MODE_OFF);
    CHECK(nvmtl_native_telemetry_mode_parse("1") == NVMTL_TELEMETRY_MODE_KV);
    CHECK(nvmtl_native_telemetry_mode_parse("kv") == NVMTL_TELEMETRY_MODE_KV);
    CHECK(nvmtl_native_telemetry_mode_parse("json") == NVMTL_TELEMETRY_MODE_JSON);
    CHECK(nvmtl_native_telemetry_enabled("1") == 1);
    CHECK(nvmtl_native_telemetry_enabled("json") == 1);
    CHECK(nvmtl_native_telemetry_enabled(NULL) == 0);

    nvmtl_native_telemetry_counters c;
    memset(&c, 0, sizeof c);
    c.g2_native_draws = 13ull;
    c.g2_radv_fallbacks = 2ull;
    c.air_nir_compute_hits = 4ull;
    c.air_nir_graphics_hits = 7ull;
    c.bus_takeover_commits = 3ull;
    c.bus_takeover_fallbacks = 1ull;
    c.present_native_attempts = 60ull;
    c.present_native_ok = 60ull;
    c.present_headless_rejects = 2ull;
    c.present_radv_fallbacks = 2ull;
    c.surfshare_exports = 9ull;
    c.surfshare_releases = 9ull;
    c.surfshare_live_end = 0ull;
    c.surfshare_peak_live = 4ull;

    char kv[1024];
    const size_t kn = nvmtl_native_telemetry_format_kv(&c, "exit", kv, sizeof kv);
    CHECK(kn > 0u && kn < sizeof kv);
    CHECK(strchr(kv, '\n') == NULL);
    CHECK(strstr(kv, "NVMTL_TELEMETRY_SUMMARY tag=exit ") == kv);
    static const char *const fields[] = {
        "g2_native_draws=13", "g2_radv_fallbacks=2", "air_nir_compute_hits=4",
        "air_nir_graphics_hits=7", "bus_takeover_commits=3", "bus_takeover_fallbacks=1",
        "present_native_attempts=60", "present_native_ok=60", "present_headless_rejects=2",
        "present_radv_fallbacks=2", "surfshare_exports=9", "surfshare_releases=9",
        "surfshare_live_end=0", "surfshare_peak_live=4"
    };
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++)
        CHECK(strstr(kv, fields[i]) != NULL);

    char js[1024];
    const size_t jn = nvmtl_native_telemetry_format_json(&c, "live/../probe", js, sizeof js);
    CHECK(jn > 0u && jn < sizeof js);
    CHECK(strchr(js, '\n') == NULL);
    CHECK(js[0] == '{' && js[jn - 1u] == '}');
    CHECK(strstr(js, "\"event\":\"NVMTL_TELEMETRY_SUMMARY\"") != NULL);
    CHECK(strstr(js, "\"tag\":\"live____probe\"") != NULL);
    CHECK(strstr(js, "\"g2_native_draws\":13") != NULL);
    CHECK(strstr(js, "\"surfshare_peak_live\":4") != NULL);

    /* Mode dispatch: OFF writes nothing; truncation NUL-terminates. */
    char off[16];
    memset(off, 'X', sizeof off);
    CHECK(nvmtl_native_telemetry_format(NVMTL_TELEMETRY_MODE_OFF, &c, "x", off, sizeof off) == 0u);
    CHECK(off[0] == '\0');
    char tiny[8];
    const size_t tn = nvmtl_native_telemetry_format_kv(&c, "x", tiny, sizeof tiny);
    CHECK(tn == sizeof tiny - 1u && tiny[sizeof tiny - 1u] == '\0');
    CHECK(nvmtl_native_telemetry_format_kv(NULL, "x", kv, sizeof kv) == 0u);
    CHECK(nvmtl_native_telemetry_format_kv(&c, "x", kv, 0u) == 0u);
}

int main(void)
{
    test_present_pool_multiframe_and_resize();
    test_per_app_optin_and_profile();
    test_telemetry_format();
    printf("test_wave14_nm2_present_telemetry: %d passed, %d failed (assertions=%d)\n",
           g_checks - g_failures, g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
