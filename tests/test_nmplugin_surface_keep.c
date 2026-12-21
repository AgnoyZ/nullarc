/*
 * Offline regression: Wave 8B RC2 (Item 221) + Wave 8C (Item 229) surface-keep cap parsing, process-scoped
 * defaults, per-root byte accounting, LRU eviction policy and opt-in telemetry formatting. CPU only; no
 * IOSurface, IOKit, Metal or GPU.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#define _DARWIN_C_SOURCE 1

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_surface_keep.h"
#include "nvmtl_ws_hotpath.h"

static int g_failures;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define MIB (1024ull * 1024ull)

static void test_cap_parsing_and_clamping(void)
{
    /* WindowServer defaults (legacy names keep the WindowServer policy). */
    CHECK(nvmtl_surface_keep_max_entries(NULL) == 128u);
    CHECK(nvmtl_surface_keep_max_entries("") == 128u);
    CHECK(nvmtl_surface_keep_max_entries("128") == 128u);
    CHECK(nvmtl_surface_keep_max_entries("64") == 64u);
    CHECK(nvmtl_surface_keep_max_entries("16") == 16u);
    CHECK(nvmtl_surface_keep_max_entries("0") == 16u);       /* 0-cap bug: clamp to MIN */
    CHECK(nvmtl_surface_keep_max_entries("1") == 16u);
    CHECK(nvmtl_surface_keep_max_entries("1024") == 1024u);
    CHECK(nvmtl_surface_keep_max_entries("1025") == 1024u);  /* OOM guard */
    CHECK(nvmtl_surface_keep_max_entries("999999999") == 1024u);
    CHECK(nvmtl_surface_keep_max_entries("abc") == 128u);
    CHECK(nvmtl_surface_keep_max_entries("12x") == 128u);
    CHECK(nvmtl_surface_keep_max_entries("-5") == 128u);

    CHECK(nvmtl_surface_keep_max_bytes(NULL) == 512ull * MIB);
    CHECK(nvmtl_surface_keep_max_bytes("536870912") == 512ull * MIB);
    CHECK(nvmtl_surface_keep_max_bytes("268435456") == 256ull * MIB);
    CHECK(nvmtl_surface_keep_max_bytes("67108864") == 64ull * MIB);
    CHECK(nvmtl_surface_keep_max_bytes("0") == 64ull * MIB);       /* 0-cap bug: clamp to MIN */
    CHECK(nvmtl_surface_keep_max_bytes("1") == 64ull * MIB);
    CHECK(nvmtl_surface_keep_max_bytes("1073741824") == 1024ull * MIB);
    CHECK(nvmtl_surface_keep_max_bytes("4294967297") == 4096ull * MIB);   /* clamps to 4 GiB */
    CHECK(nvmtl_surface_keep_max_bytes("abc") == 512ull * MIB);

    /* Non-WindowServer processes keep the historical 64 / 256 MiB default (Item 229). */
    CHECK(nvmtl_surface_keep_max_entries_proc(NULL, 0) == 64u);
    CHECK(nvmtl_surface_keep_max_entries_proc("", 0) == 64u);
    CHECK(nvmtl_surface_keep_max_entries_proc("abc", 0) == 64u);
    CHECK(nvmtl_surface_keep_max_entries_proc("128", 0) == 128u);   /* explicit env override still wins */
    CHECK(nvmtl_surface_keep_max_entries_proc("0", 0) == 16u);
    CHECK(nvmtl_surface_keep_max_entries_proc("999999999", 0) == 1024u);
    CHECK(nvmtl_surface_keep_max_entries_proc(NULL, 1) == 128u);

    CHECK(nvmtl_surface_keep_max_bytes_proc(NULL, 0) == 256ull * MIB);
    CHECK(nvmtl_surface_keep_max_bytes_proc("", 0) == 256ull * MIB);
    CHECK(nvmtl_surface_keep_max_bytes_proc("abc", 0) == 256ull * MIB);
    CHECK(nvmtl_surface_keep_max_bytes_proc("536870912", 0) == 512ull * MIB);  /* explicit env override */
    CHECK(nvmtl_surface_keep_max_bytes_proc("0", 0) == 64ull * MIB);
    CHECK(nvmtl_surface_keep_max_bytes_proc("4294967297", 0) == 4096ull * MIB);
    CHECK(nvmtl_surface_keep_max_bytes_proc(NULL, 1) == 512ull * MIB);

    CHECK(nvmtl_surface_keep_grace_ms("0") == 0u);
    CHECK(nvmtl_surface_keep_grace_ms("5001") == 5000u);
}

static void test_over_cap_explicit(void)
{
    const uint64_t me = 128, mb = 512ull * MIB;
    CHECK(!nvmtl_surface_keep_over_cap(128, 0, me, mb));
    CHECK(nvmtl_surface_keep_over_cap(129, 0, me, mb));
    CHECK(!nvmtl_surface_keep_over_cap(0, mb, me, mb));
    CHECK(nvmtl_surface_keep_over_cap(0, mb + 1, me, mb));
    CHECK(!nvmtl_surface_keep_over_cap_default(128, 512ull * MIB));
    CHECK(nvmtl_surface_keep_over_cap_default(129, 0));
    /* App defaults. */
    const uint64_t app_me = nvmtl_surface_keep_max_entries_proc(NULL, 0);
    const uint64_t app_mb = nvmtl_surface_keep_max_bytes_proc(NULL, 0);
    CHECK(!nvmtl_surface_keep_over_cap(64, 256ull * MIB, app_me, app_mb));
    CHECK(nvmtl_surface_keep_over_cap(65, 256ull * MIB, app_me, app_mb));
    CHECK(nvmtl_surface_keep_over_cap(64, 256ull * MIB + 1, app_me, app_mb));
}

static void test_root_byte_accounting(void)
{
    /* Each keep entry is a root backing with its own Host Bo / image: the budget sums every entry, even when
     * several entries are descriptor variants of the same IOSurfaceID (Item 229 regression). */
    const uint64_t roots[4] = {16 * MIB, 16 * MIB, 16 * MIB, 16 * MIB};
    CHECK(nvmtl_surface_keep_sum_bytes(roots, 4) == 64 * MIB);
    CHECK(nvmtl_surface_keep_sum_bytes(roots, 0) == 0);
    CHECK(nvmtl_surface_keep_sum_bytes(NULL, 4) == 0);

    const uint64_t mixed[3] = {16 * MIB, 4 * MIB, 8 * MIB};
    CHECK(nvmtl_surface_keep_sum_bytes(mixed, 3) == 28 * MIB);

    CHECK(nvmtl_surface_keep_sub_bytes(64 * MIB, 16 * MIB) == 48 * MIB);
    CHECK(nvmtl_surface_keep_sub_bytes(16 * MIB, 16 * MIB) == 0);
    CHECK(nvmtl_surface_keep_sub_bytes(4 * MIB, 16 * MIB) == 0);   /* saturating: no wrap */
}

static void test_lru_pick(void)
{
    uint64_t used[4] = {5, 3, 3, 9};
    CHECK(nvmtl_surface_keep_lru_pick(used, 4) == 1u);   /* first minimum */
    uint64_t one[1] = {42};
    CHECK(nvmtl_surface_keep_lru_pick(one, 1) == 0u);
    CHECK(nvmtl_surface_keep_lru_pick(used, 0) == 0u);   /* empty: n */
    uint64_t tie[2] = {7, 7};
    CHECK(nvmtl_surface_keep_lru_pick(tie, 2) == 0u);
}

/* Model production's cap loop: entry/byte caps over per-root byte accounting, evicting LRU first. */
static void test_simulated_lru_eviction(void)
{
    enum { N = 10 };
    uint64_t used[N], bytes[N];
    int present[N];
    for (int i = 0; i < N; i++) { present[i] = 1; used[i] = (uint64_t)i; bytes[i] = 16 * MIB; }

    uint64_t uniq = nvmtl_surface_keep_sum_bytes(bytes, N);
    const uint64_t max_bytes = 100 * MIB;   /* holds 6 surfaces; 10 present */
    uint32_t count = N, evicted = 0;
    while (count && nvmtl_surface_keep_over_cap(count, uniq, 128, max_bytes)) {
        uint64_t u[N];
        for (int i = 0; i < N; i++) u[i] = present[i] ? used[i] : UINT64_MAX;
        uint32_t pick = nvmtl_surface_keep_lru_pick(u, N);
        if (pick >= N) break;
        uniq = nvmtl_surface_keep_sub_bytes(uniq, bytes[pick]);
        used[pick] = UINT64_MAX;
        present[pick] = 0; count--; evicted++;
    }
    CHECK(evicted == 4u);                       /* 10 - 6 */
    CHECK(uniq == 96 * MIB);                    /* 6 * 16 MiB */
    for (int i = 0; i < 4; i++) CHECK(present[i] == 0);   /* oldest four evicted */
    for (int i = 4; i < N; i++) CHECK(present[i] == 1);
}

/* Item 229 live-failure model: WindowServer holds 128 descriptor-variant roots (same IOSurfaceID, 16 MiB
 * each). The old unique-(IOSurfaceID, plane) budget reported 16 MiB and pinned all 128 roots (2 GiB); the
 * per-root budget reports 2 GiB and evicts LRU down to the 512 MiB WindowServer cap (32 roots). */
static void test_descriptor_variants_bound_pinned_bytes(void)
{
    enum { ROOTS = 128 };
    uint64_t bytes[ROOTS], used[ROOTS];
    for (int i = 0; i < ROOTS; i++) { bytes[i] = 16 * MIB; used[i] = (uint64_t)i; }
    const uint64_t max_entries = nvmtl_surface_keep_max_entries_proc(NULL, 1);
    const uint64_t max_bytes = nvmtl_surface_keep_max_bytes_proc(NULL, 1);
    CHECK(max_entries == 128u && max_bytes == 512ull * MIB);

    uint64_t total = nvmtl_surface_keep_sum_bytes(bytes, ROOTS);
    CHECK(total == 2ull * 1024ull * MIB);   /* 128 roots x 16 MiB; the dedup budget reported 16 MiB */

    uint32_t count = ROOTS, evicted = 0;
    int present[ROOTS];
    for (int i = 0; i < ROOTS; i++) present[i] = 1;
    while (count && nvmtl_surface_keep_over_cap(count, total, max_entries, max_bytes)) {
        uint64_t u[ROOTS];
        for (int i = 0; i < ROOTS; i++) u[i] = present[i] ? used[i] : UINT64_MAX;
        uint32_t pick = nvmtl_surface_keep_lru_pick(u, ROOTS);
        if (pick >= ROOTS) break;
        total = nvmtl_surface_keep_sub_bytes(total, bytes[pick]);
        used[pick] = UINT64_MAX;
        present[pick] = 0; count--; evicted++;
    }
    CHECK(evicted == 96u);
    CHECK(count == 32u);
    CHECK(total == 512ull * MIB);
    for (int i = 0; i < 96; i++) CHECK(present[i] == 0);
    for (int i = 96; i < ROOTS; i++) CHECK(present[i] == 1);

    /* Non-WindowServer processes hold at most 256 MiB (16 full-res roots) with the same model. */
    const uint64_t app_bytes = nvmtl_surface_keep_max_bytes_proc(NULL, 0);
    CHECK(app_bytes == 256ull * MIB);
    CHECK(!nvmtl_surface_keep_over_cap(16, 16 * 16 * MIB, 64, app_bytes));
    CHECK(nvmtl_surface_keep_over_cap(17, 17 * 16 * MIB, 64, app_bytes));
}

static void test_telemetry_format_and_interval(void)
{
    CHECK(nvmtl_ws_hotpath_stats_interval_ms(NULL) == 0u);
    CHECK(nvmtl_ws_hotpath_stats_interval_ms("") == 0u);
    CHECK(nvmtl_ws_hotpath_stats_interval_ms("0") == 0u);
    CHECK(nvmtl_ws_hotpath_stats_interval_ms("-1") == 0u);
    CHECK(nvmtl_ws_hotpath_stats_interval_ms("abc") == 0u);
    CHECK(nvmtl_ws_hotpath_stats_interval_ms("12x") == 0u);
    CHECK(nvmtl_ws_hotpath_stats_interval_ms("1000") == 1000u);
    CHECK(nvmtl_ws_hotpath_stats_interval_ms("700000") == 600000u);

    nvmtl_ws_hotpath_stats st;
    memset(&st, 0, sizeof st);
    st.surf_lookups = 10; st.surf_hits = 8; st.surf_misses = 2; st.surf_evictions = 1;
    st.surf_stale_rejects = 3; st.surf_epoch_flushes = 4; st.surf_identity_aliases = 5;
    char line[512];
    CHECK(nvmtl_ws_hotpath_stats_format(&st, 7, 112 * MIB, 6, line, sizeof line) == 1);
    CHECK(strstr(line, "lookups=10") != NULL);
    CHECK(strstr(line, "misses=2") != NULL);
    CHECK(strstr(line, "keep_entries=7") != NULL);
    CHECK(strstr(line, "keep_bytes=117440512") != NULL);
    CHECK(strstr(line, "keep_evictions=6") != NULL);
    CHECK(strstr(line, "keep_unique_bytes") == NULL);

    char tiny[8];
    CHECK(nvmtl_ws_hotpath_stats_format(&st, 7, 112 * MIB, 6, tiny, sizeof tiny) == 0);
    CHECK(tiny[sizeof tiny - 1] == '\0');
    CHECK(nvmtl_ws_hotpath_stats_format(NULL, 0, 0, 0, line, sizeof line) == 1);
    CHECK(strstr(line, "lookups=0") != NULL);
}

int main(void)
{
    test_cap_parsing_and_clamping();
    test_over_cap_explicit();
    test_root_byte_accounting();
    test_lru_pick();
    test_simulated_lru_eviction();
    test_descriptor_variants_bound_pinned_bytes();
    test_telemetry_format_and_interval();
    if (g_failures) { fprintf(stderr, "test_nmplugin_surface_keep: %d failure(s)\n", g_failures); return 1; }
    printf("test_nmplugin_surface_keep: OK (caps/clamps, proc defaults, per-root bytes, LRU, variants, telemetry)\n");
    return 0;
}
