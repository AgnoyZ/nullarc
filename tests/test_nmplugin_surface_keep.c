/*
 * Offline regression: Wave 8B RC2 (Item 221) surface-keep cap parsing, unique-(IOSurfaceID, plane) byte
 * accounting, LRU eviction policy and opt-in telemetry formatting. CPU only; no IOSurface, IOKit, Metal or GPU.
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
}

static void test_uid_and_acct(void)
{
    CHECK(nvmtl_surface_keep_uid(7, 0) == nvmtl_surface_keep_uid(7, 0));
    CHECK(nvmtl_surface_keep_uid(7, 0) != nvmtl_surface_keep_uid(7, 1));
    CHECK(nvmtl_surface_keep_uid(7, 0) != nvmtl_surface_keep_uid(8, 0));

    nvmtl_surface_keep_acct a;
    nvmtl_surface_keep_acct_reset(&a);
    CHECK(nvmtl_surface_keep_acct_add(&a, 7, 0, 16 * MIB));
    CHECK(nvmtl_surface_keep_acct_add(&a, 7, 0, 16 * MIB));   /* descriptor variant of the same root */
    CHECK(nvmtl_surface_keep_acct_add(&a, 7, 1, 4 * MIB));    /* same surface, other plane */
    CHECK(nvmtl_surface_keep_acct_add(&a, 9, 0, 8 * MIB));
    CHECK(nvmtl_surface_keep_acct_unique(&a) == 3u);
    CHECK(nvmtl_surface_keep_acct_unique_bytes(&a) == 28 * MIB);

    CHECK(nvmtl_surface_keep_acct_remove(&a, 7, 0) == 1u);    /* one variant gone, root still pinned */
    CHECK(nvmtl_surface_keep_acct_unique_bytes(&a) == 28 * MIB);
    CHECK(nvmtl_surface_keep_acct_remove(&a, 7, 0) == 0u);    /* last reference: bytes leave */
    CHECK(nvmtl_surface_keep_acct_unique_bytes(&a) == 12 * MIB);
    CHECK(nvmtl_surface_keep_acct_unique(&a) == 2u);
    CHECK(nvmtl_surface_keep_acct_remove(&a, 7, 0) == 0u);    /* absent: no underflow */
    CHECK(nvmtl_surface_keep_acct_unique_bytes(&a) == 12 * MIB);

    /* merge keeps the larger backing size */
    nvmtl_surface_keep_acct b;
    nvmtl_surface_keep_acct_reset(&b);
    CHECK(nvmtl_surface_keep_acct_add(&b, 1, 0, 16 * MIB));
    CHECK(nvmtl_surface_keep_acct_add(&b, 1, 0, 24 * MIB));
    CHECK(nvmtl_surface_keep_acct_unique_bytes(&b) == 24 * MIB);
    CHECK(nvmtl_surface_keep_acct_unique(&b) == 1u);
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

/* Model production's cap loop: entry/byte caps over unique (sid,plane) accounting, evicting LRU first. */
static void test_simulated_lru_eviction(void)
{
    enum { N = 10 };
    uint32_t sid[N], plane[N], present[N];
    uint64_t used[N], bytes[N];
    for (int i = 0; i < N; i++) { sid[i] = (uint32_t)(100 + i); plane[i] = 0; present[i] = 1; used[i] = (uint64_t)i; bytes[i] = 16 * MIB; }

    nvmtl_surface_keep_acct a;
    nvmtl_surface_keep_acct_reset(&a);
    for (int i = 0; i < N; i++) (void)nvmtl_surface_keep_acct_add(&a, sid[i], plane[i], bytes[i]);
    const uint64_t max_bytes = 100 * MIB;   /* holds 6 surfaces; 10 present */
    uint64_t uniq = nvmtl_surface_keep_acct_unique_bytes(&a);
    uint32_t count = N, evicted = 0;
    while (count && nvmtl_surface_keep_over_cap(count, uniq, 128, max_bytes)) {
        uint64_t u[N];
        for (int i = 0; i < N; i++) u[i] = used[i];
        uint32_t pick = nvmtl_surface_keep_lru_pick(u, N);
        if (pick >= N) break;
        /* find the first still-present entry matching the picked recency (model stores used per slot) */
        int idx = -1;
        for (int i = 0; i < N; i++) if (present[i] && used[i] == u[pick]) { idx = i; break; }
        if (idx < 0) break;
        (void)nvmtl_surface_keep_acct_remove(&a, sid[idx], plane[idx]);
        uniq = nvmtl_surface_keep_acct_unique_bytes(&a);
        used[idx] = UINT64_MAX;   /* removed from the eviction candidates */
        present[idx] = 0; count--; evicted++;
    }
    CHECK(evicted == 4u);                       /* 10 - 6 */
    CHECK(uniq == 96 * MIB);                    /* 6 * 16 MiB */
    for (int i = 0; i < 4; i++) CHECK(present[i] == 0);   /* oldest four evicted */
    for (int i = 4; i < N; i++) CHECK(present[i] == 1);
}

static void test_descriptor_variant_accounting(void)
{
    /* One surface wrapped three ways: three entries, one GPUVM span. */
    nvmtl_surface_keep_acct a;
    nvmtl_surface_keep_acct_reset(&a);
    for (int i = 0; i < 3; i++) CHECK(nvmtl_surface_keep_acct_add(&a, 55, 0, 16 * MIB));
    CHECK(nvmtl_surface_keep_acct_unique(&a) == 1u);
    CHECK(nvmtl_surface_keep_acct_unique_bytes(&a) == 16 * MIB);
    /* Entry cap still bounds descriptor variants independently of the byte budget. */
    CHECK(nvmtl_surface_keep_over_cap(3, nvmtl_surface_keep_acct_unique_bytes(&a), 2, 512 * MIB));
    CHECK(!nvmtl_surface_keep_over_cap(3, nvmtl_surface_keep_acct_unique_bytes(&a), 128, 512 * MIB));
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
    CHECK(strstr(line, "keep_unique_bytes=117440512") != NULL);
    CHECK(strstr(line, "keep_evictions=6") != NULL);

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
    test_uid_and_acct();
    test_lru_pick();
    test_simulated_lru_eviction();
    test_descriptor_variant_accounting();
    test_telemetry_format_and_interval();
    if (g_failures) { fprintf(stderr, "test_nmplugin_surface_keep: %d failure(s)\n", g_failures); return 1; }
    printf("test_nmplugin_surface_keep: OK (caps/clamps, unique (sid,plane) bytes, LRU, variants, telemetry)\n");
    return 0;
}
