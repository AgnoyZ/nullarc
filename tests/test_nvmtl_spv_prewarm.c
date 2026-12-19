/*
 * Offline ASan/UBSan test suite for NVMTL cross-version persistent 3D pipeline
 * / SPIR-V disk cache index, integrity verifier, bounded LRU evictor, and
 * async background prewarm queue (`src/nmplugin/nvmtl_spv_prewarm.{h,c}`).
 *
 * 100% CPU-only / temp-directory offline test suite: zero GPU submissions,
 * zero live system mutations.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#if !defined(_POSIX_C_SOURCE) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "nvmtl_spv_prewarm.h"

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

/* ---- Helpers ------------------------------------------------------------- */

static int make_temp_dir(char *buf, size_t cap)
{
    int n = snprintf(buf, cap, "/tmp/nvmtl_prewarm_test_XXXXXX");
    if (n <= 0 || (size_t)n >= cap) return -1;
    return mkdtemp(buf) != NULL ? 0 : -1;
}

static void rm_rf(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        (void)unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child[4096];
        int n = snprintf(child, sizeof child, "%s/%s", path, de->d_name);
        if (n > 0 && (size_t)n < sizeof child) {
            rm_rf(child);
        }
    }
    closedir(d);
    (void)rmdir(path);
}

typedef struct {
    _Atomic uint64_t now_ns;
} fake_clock_t;

static uint64_t fake_clock_read(void *ctx)
{
    fake_clock_t *fc = (fake_clock_t *)ctx;
    return atomic_load(&fc->now_ns);
}

static void fake_clock_set(fake_clock_t *fc, uint64_t ns)
{
    atomic_store(&fc->now_ns, ns);
}

static void make_key(nvmtl_spv_prewarm_key_t *k,
                     uint32_t abi,
                     uint32_t wave,
                     nvmtl_prewarm_backend_t backend,
                     nvmtl_prewarm_stage_t stage,
                     const char *radv_fp,
                     const char *app_id,
                     const char *air_seed)
{
    nvmtl_spv_prewarm_key_init(k);
    k->driver_abi_version = abi;
    k->wave_size = wave;
    k->backend = backend;
    k->stage = stage;
    snprintf(k->mesa_radv_fingerprint, sizeof k->mesa_radv_fingerprint, "%s", radv_fp);
    snprintf(k->app_bundle_id, sizeof k->app_bundle_id, "%s", app_id);
    nvmtl_spv_prewarm_sha256(air_seed, strlen(air_seed), k->air_sha256);
}

static void make_synthetic_spv(uint8_t *buf, size_t len, uint8_t tag)
{
    /* Put a SPIR-V-like magic header + deterministic body. */
    if (len >= 4) {
        buf[0] = 0x03u;
        buf[1] = 0x02u;
        buf[2] = 0x23u;
        buf[3] = 0x07u;
    }
    for (size_t i = 4; i < len; ++i) {
        buf[i] = (uint8_t)((i * 31u + tag * 17u) & 0xFFu);
    }
}

static int file_exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

/* ---- Test 1: Crypto & Hash Test Vectors ---------------------------------- */

static void test_hashes(void)
{
    /* RFC 3720 / Castagnoli CRC32C("123456789") == 0xE3069283. */
    uint32_t crc = nvmtl_spv_prewarm_crc32c("123456789", 9u);
    CHECK(crc == 0xE3069283u);

    /* FNV-1a 64-bit("foobar") == 0x85944171f73967e8ULL. */
    uint64_t fnv = nvmtl_spv_prewarm_fnv1a64("foobar", 6u);
    CHECK(fnv == 0x85944171f73967e8ULL);

    /* FIPS 180-4 SHA-256("abc"). */
    static const uint8_t expect_abc[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
        0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
        0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c,
        0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad
    };
    uint8_t digest[32];
    nvmtl_spv_prewarm_sha256("abc", 3u, digest);
    CHECK(memcmp(digest, expect_abc, 32u) == 0);

    /* Empty string SHA-256. */
    static const uint8_t expect_empty[32] = {
        0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14,
        0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
        0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c,
        0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55
    };
    nvmtl_spv_prewarm_sha256("", 0u, digest);
    CHECK(memcmp(digest, expect_empty, 32u) == 0);
}

/* ---- Test 2: Save / Load Round-Trip & Persistence Across Reopen ---------- */

static void test_save_load_roundtrip(void)
{
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);

    fake_clock_t clk;
    fake_clock_set(&clk, 1000000000ULL);

    nvmtl_spv_prewarm_config_t cfg;
    nvmtl_spv_prewarm_config_default(&cfg);
    cfg.clock_fn = fake_clock_read;
    cfg.clock_ctx = &clk;

    nvmtl_spv_prewarm_store_t *store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &store) == NVMTL_PREWARM_OK);
    CHECK(store != NULL);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 0u);

    nvmtl_spv_prewarm_key_t k_vs, k_ps, k_cs;
    make_key(&k_vs, 1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_VS,
             "mesa-radv-gfx1103-v25", "org.blenderfoundation.blender", "shader_vs_0");
    make_key(&k_ps, 1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_PS,
             "mesa-radv-gfx1103-v25", "org.blenderfoundation.blender", "shader_ps_0");
    make_key(&k_cs, 1u, 32u, NVMTL_PREWARM_BACKEND_NATIVE_NB, NVMTL_PREWARM_STAGE_CS,
             "mesa-radv-gfx1103-v25", "org.blenderfoundation.blender", "shader_cs_0");

    uint8_t p_vs[1024], p_ps[2048], p_cs[512];
    make_synthetic_spv(p_vs, sizeof p_vs, 1u);
    make_synthetic_spv(p_ps, sizeof p_ps, 2u);
    make_synthetic_spv(p_cs, sizeof p_cs, 3u);

    CHECK(nvmtl_spv_prewarm_store_put(store, &k_vs, p_vs, sizeof p_vs) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_put(store, &k_ps, p_ps, sizeof p_ps) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_put(store, &k_cs, p_cs, sizeof p_cs) == NVMTL_PREWARM_OK);

    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 3u);
    CHECK(nvmtl_spv_prewarm_store_total_bytes(store) == (sizeof p_vs + sizeof p_ps + sizeof p_cs));

    /* Verify on-disk manifest exists. */
    char idx_path[512];
    snprintf(idx_path, sizeof idx_path, "%s/%s", dir, NVMTL_PREWARM_INDEX_FILENAME);
    CHECK(file_exists(idx_path));

    nvmtl_spv_prewarm_store_close(store);
    store = NULL;

    /* Reopen fresh store from disk and verify exact payload round-trip. */
    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &store) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 3u);

    uint8_t *got = NULL;
    size_t got_len = 0;
    CHECK(nvmtl_spv_prewarm_store_load(store, &k_vs, &got, &got_len) == NVMTL_PREWARM_OK);
    CHECK(got_len == sizeof p_vs && memcmp(got, p_vs, sizeof p_vs) == 0);
    free(got);

    CHECK(nvmtl_spv_prewarm_store_load(store, &k_ps, &got, &got_len) == NVMTL_PREWARM_OK);
    CHECK(got_len == sizeof p_ps && memcmp(got, p_ps, sizeof p_ps) == 0);
    free(got);

    CHECK(nvmtl_spv_prewarm_store_load(store, &k_cs, &got, &got_len) == NVMTL_PREWARM_OK);
    CHECK(got_len == sizeof p_cs && memcmp(got, p_cs, sizeof p_cs) == 0);
    free(got);

    /* Remove one key and verify miss. */
    CHECK(nvmtl_spv_prewarm_store_remove(store, &k_cs) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_load(store, &k_cs, &got, &got_len) == NVMTL_PREWARM_ERR_MISS);
    CHECK(got == NULL && got_len == 0);

    nvmtl_spv_prewarm_telemetry_t tel;
    nvmtl_spv_prewarm_store_get_telemetry(store, &tel);
    CHECK(tel.hits == 3u);
    CHECK(tel.misses == 1u);
    CHECK(tel.index_loads == 1u);

    nvmtl_spv_prewarm_store_close(store);
    rm_rf(dir);
}

/* ---- Test 3: Cross-Version, Wave32/64 & `-nb` vs RADV vs AIR-NIR Isolation */

static void test_namespace_isolation(void)
{
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);

    nvmtl_spv_prewarm_store_t *store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);

    /* Same AIR SHA-256 across 6 distinct isolation dimensions. */
    nvmtl_spv_prewarm_key_t k_radv, k_nb, k_airnir, k_abi2, k_mesa2, k_wave64, k_stage_ps;
    make_key(&k_radv,    1u, 32u, NVMTL_PREWARM_BACKEND_RADV,      NVMTL_PREWARM_STAGE_CS, "mesa-v25a", "app.demo", "identical_air_ir");
    make_key(&k_nb,      1u, 32u, NVMTL_PREWARM_BACKEND_NATIVE_NB, NVMTL_PREWARM_STAGE_CS, "mesa-v25a", "app.demo", "identical_air_ir");
    make_key(&k_airnir,  1u, 32u, NVMTL_PREWARM_BACKEND_AIR_NIR,   NVMTL_PREWARM_STAGE_CS, "mesa-v25a", "app.demo", "identical_air_ir");
    make_key(&k_abi2,    2u, 32u, NVMTL_PREWARM_BACKEND_RADV,      NVMTL_PREWARM_STAGE_CS, "mesa-v25a", "app.demo", "identical_air_ir");
    make_key(&k_mesa2,   1u, 32u, NVMTL_PREWARM_BACKEND_RADV,      NVMTL_PREWARM_STAGE_CS, "mesa-v26b", "app.demo", "identical_air_ir");
    make_key(&k_wave64,  1u, 64u, NVMTL_PREWARM_BACKEND_RADV,      NVMTL_PREWARM_STAGE_CS, "mesa-v25a", "app.demo", "identical_air_ir");
    make_key(&k_stage_ps,1u, 32u, NVMTL_PREWARM_BACKEND_RADV,      NVMTL_PREWARM_STAGE_PS, "mesa-v25a", "app.demo", "identical_air_ir");

    /* Check `-nb` xlate suffix alignment with PR #85 contract. */
    CHECK(strcmp(nvmtl_spv_prewarm_xlate_suffix(NVMTL_PREWARM_BACKEND_RADV), "") == 0);
    CHECK(strcmp(nvmtl_spv_prewarm_xlate_suffix(NVMTL_PREWARM_BACKEND_NATIVE_NB), "-nb") == 0);
    CHECK(strcmp(nvmtl_spv_prewarm_backend_tag(NVMTL_PREWARM_BACKEND_RADV), "radv") == 0);
    CHECK(strcmp(nvmtl_spv_prewarm_backend_tag(NVMTL_PREWARM_BACKEND_NATIVE_NB), "native-nb") == 0);
    CHECK(strcmp(nvmtl_spv_prewarm_backend_tag(NVMTL_PREWARM_BACKEND_AIR_NIR), "air-nir") == 0);

    nvmtl_spv_prewarm_key_t *keys[7] = {
        &k_radv, &k_nb, &k_airnir, &k_abi2, &k_mesa2, &k_wave64, &k_stage_ps
    };
    uint8_t ids[7][NVMTL_PREWARM_SHA256_BYTES];
    for (int i = 0; i < 7; ++i) {
        CHECK(nvmtl_spv_prewarm_derive_key_id(keys[i], ids[i]) == NVMTL_PREWARM_OK);
        for (int j = 0; j < i; ++j) {
            CHECK(memcmp(ids[i], ids[j], NVMTL_PREWARM_SHA256_BYTES) != 0);
        }
        uint8_t blob[128];
        make_synthetic_spv(blob, sizeof blob, (uint8_t)(10 + i));
        CHECK(nvmtl_spv_prewarm_store_put(store, keys[i], blob, sizeof blob) == NVMTL_PREWARM_OK);
    }

    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 7u);

    /* Verify every single namespace reads back its exact isolated payload. */
    for (int i = 0; i < 7; ++i) {
        uint8_t expect[128];
        make_synthetic_spv(expect, sizeof expect, (uint8_t)(10 + i));
        uint8_t *got = NULL;
        size_t got_len = 0;
        CHECK(nvmtl_spv_prewarm_store_load(store, keys[i], &got, &got_len) == NVMTL_PREWARM_OK);
        CHECK(got_len == sizeof expect && memcmp(got, expect, sizeof expect) == 0);
        free(got);
    }

    /* Check leaf names carry backend & wave tag clearly. */
    char leaf_radv[NVMTL_PREWARM_LEAF_MAX];
    char leaf_nb[NVMTL_PREWARM_LEAF_MAX];
    CHECK(nvmtl_spv_prewarm_format_leaf(&k_radv, leaf_radv, sizeof leaf_radv) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_format_leaf(&k_nb, leaf_nb, sizeof leaf_nb) == NVMTL_PREWARM_OK);
    CHECK(strstr(leaf_radv, ".radv.cs.w32.") != NULL);
    CHECK(strstr(leaf_nb, ".native-nb.cs.w32.") != NULL);
    CHECK(strcmp(leaf_radv, leaf_nb) != 0);

    nvmtl_spv_prewarm_store_close(store);
    rm_rf(dir);
}

/* ---- Test 4: Corruption, Tampering, Truncation & Version Fail-Closed ----- */

static void test_corruption_fail_closed(void)
{
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);

    nvmtl_spv_prewarm_store_t *store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);

    nvmtl_spv_prewarm_key_t k1, k2, k3;
    make_key(&k1, 1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_VS, "mesa-v25", "app.x", "corrupt_1");
    make_key(&k2, 1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_PS, "mesa-v25", "app.x", "corrupt_2");
    make_key(&k3, 1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_CS, "mesa-v25", "app.x", "corrupt_3");

    uint8_t blob[512];
    make_synthetic_spv(blob, sizeof blob, 42u);
    CHECK(nvmtl_spv_prewarm_store_put(store, &k1, blob, sizeof blob) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_put(store, &k2, blob, sizeof blob) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_put(store, &k3, blob, sizeof blob) == NVMTL_PREWARM_OK);

    char leaf1[NVMTL_PREWARM_LEAF_MAX], leaf2[NVMTL_PREWARM_LEAF_MAX], leaf3[NVMTL_PREWARM_LEAF_MAX];
    CHECK(nvmtl_spv_prewarm_format_leaf(&k1, leaf1, sizeof leaf1) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_format_leaf(&k2, leaf2, sizeof leaf2) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_format_leaf(&k3, leaf3, sizeof leaf3) == NVMTL_PREWARM_OK);

    char path1[512], path2[512], path3[512], idx_path[512];
    snprintf(path1, sizeof path1, "%s/%s", dir, leaf1);
    snprintf(path2, sizeof path2, "%s/%s", dir, leaf2);
    snprintf(path3, sizeof path3, "%s/%s", dir, leaf3);
    snprintf(idx_path, sizeof idx_path, "%s/%s", dir, NVMTL_PREWARM_INDEX_FILENAME);

    /* 4a: Bit-flip payload byte in k1 -> CRC32C / FNV / SHA256 mismatch -> quarantined & removed. */
    {
        int fd = open(path1, O_RDWR);
        CHECK(fd >= 0);
        uint8_t b = 0;
        CHECK(pread(fd, &b, 1u, NVMTL_PREWARM_PAYLOAD_HEADER_BYTES + 16) == 1);
        b ^= 0xFFu;
        CHECK(pwrite(fd, &b, 1u, NVMTL_PREWARM_PAYLOAD_HEADER_BYTES + 16) == 1);
        close(fd);
    }
    uint8_t *got = NULL;
    size_t got_len = 0;
    CHECK(nvmtl_spv_prewarm_store_load(store, &k1, &got, &got_len) == NVMTL_PREWARM_ERR_CORRUPT);
    CHECK(got == NULL);
    CHECK(!file_exists(path1)); /* quarantined out of live cache dir */

    /* 4b: Truncate k2 payload file -> fail closed. */
    CHECK(truncate(path2, NVMTL_PREWARM_PAYLOAD_HEADER_BYTES + 10) == 0);
    CHECK(nvmtl_spv_prewarm_store_load(store, &k2, &got, &got_len) == NVMTL_PREWARM_ERR_CORRUPT);
    CHECK(got == NULL);
    CHECK(!file_exists(path2));

    /* 4c: Bump k3 payload version to unknown version 99 -> ERR_VERSION fail closed. */
    {
        int fd = open(path3, O_RDWR);
        CHECK(fd >= 0);
        uint8_t ver[2] = { 99u, 0u };
        CHECK(pwrite(fd, ver, 2u, 4) == 2);
        close(fd);
    }
    CHECK(nvmtl_spv_prewarm_store_load(store, &k3, &got, &got_len) == NVMTL_PREWARM_ERR_VERSION);
    CHECK(got == NULL);

    nvmtl_spv_prewarm_telemetry_t tel;
    nvmtl_spv_prewarm_store_get_telemetry(store, &tel);
    CHECK(tel.corrupt_rejections == 3u);
    CHECK(tel.misses == 3u);

    nvmtl_spv_prewarm_store_close(store);
    store = NULL;

    /* 4d: Corrupt index magic -> reopen recovers cleanly (empty store, quarantined). */
    {
        int fd = open(idx_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0);
        const char bad[] = "BAD!garbage_manifest_data_that_must_fail_closed";
        CHECK(write(fd, bad, sizeof bad) == (ssize_t)sizeof bad);
        close(fd);
    }
    CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 0u);
    nvmtl_spv_prewarm_store_get_telemetry(store, &tel);
    CHECK(tel.index_corrupt_recoveries == 1u);
    CHECK(tel.corrupt_rejections == 1u);
    nvmtl_spv_prewarm_store_close(store);

    /* 4e: Unknown manifest version -> reopen recovers cleanly fail-closed. */
    {
        CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);
        CHECK(nvmtl_spv_prewarm_store_put(store, &k1, blob, sizeof blob) == NVMTL_PREWARM_OK);
        nvmtl_spv_prewarm_store_close(store);

        int fd = open(idx_path, O_RDWR);
        CHECK(fd >= 0);
        uint8_t ver[2] = { 0x7Fu, 0x00u };
        CHECK(pwrite(fd, ver, 2u, 4) == 2);
        close(fd);

        CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);
        CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 0u);
        nvmtl_spv_prewarm_store_get_telemetry(store, &tel);
        CHECK(tel.index_corrupt_recoveries == 1u);
        nvmtl_spv_prewarm_store_close(store);
    }

    /* 4f: Truncated manifest -> reopen recovers cleanly fail-closed. */
    {
        CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);
        CHECK(nvmtl_spv_prewarm_store_put(store, &k1, blob, sizeof blob) == NVMTL_PREWARM_OK);
        nvmtl_spv_prewarm_store_close(store);

        CHECK(truncate(idx_path, 40) == 0);
        CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);
        CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 0u);
        nvmtl_spv_prewarm_store_close(store);
    }

    rm_rf(dir);
}

/* ---- Test 5: Path-Traversal & Symlink-Escape Rejection ------------------- */

static void test_path_traversal_rejection(void)
{
    char dir[256];
    char outside[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);
    CHECK(make_temp_dir(outside, sizeof outside) == 0);

    /* Create a sensitive victim file outside the cache dir. */
    char victim_file[512];
    snprintf(victim_file, sizeof victim_file, "%s/victim.txt", outside);
    {
        int fd = open(victim_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0);
        CHECK(write(fd, "DO_NOT_TOUCH", 12u) == 12);
        close(fd);
    }

    /* Safe vs unsafe leaf names. */
    CHECK(nvmtl_spv_prewarm_is_safe_leaf("p1.radv.ps.w32.abcd.nvpp") == 1);
    CHECK(nvmtl_spv_prewarm_is_safe_leaf("../victim.txt") == 0);
    CHECK(nvmtl_spv_prewarm_is_safe_leaf("..\\victim.txt") == 0);
    CHECK(nvmtl_spv_prewarm_is_safe_leaf("sub/file.nvpp") == 0);
    CHECK(nvmtl_spv_prewarm_is_safe_leaf("/etc/passwd") == 0);
    CHECK(nvmtl_spv_prewarm_is_safe_leaf("a..b.nvpp") == 0);
    CHECK(nvmtl_spv_prewarm_is_safe_leaf(".hidden") == 0);
    CHECK(nvmtl_spv_prewarm_is_safe_leaf("-flag") == 0);
    CHECK(nvmtl_spv_prewarm_is_safe_leaf("") == 0);
    CHECK(nvmtl_spv_prewarm_is_safe_leaf(NULL) == 0);

    /* Path resolution must reject traversal and symlinks pointing outside. */
    char resolved[512];
    CHECK(nvmtl_spv_prewarm_resolve_safe_path(dir, "../victim.txt", resolved, sizeof resolved) == NVMTL_PREWARM_ERR_PATH);
    CHECK(nvmtl_spv_prewarm_resolve_safe_path(dir, "nested/evil.nvpp", resolved, sizeof resolved) == NVMTL_PREWARM_ERR_PATH);

    char symlink_path[512];
    snprintf(symlink_path, sizeof symlink_path, "%s/escape.nvpp", dir);
    CHECK(symlink(victim_file, symlink_path) == 0);
    CHECK(nvmtl_spv_prewarm_resolve_safe_path(dir, "escape.nvpp", resolved, sizeof resolved) == NVMTL_PREWARM_ERR_PATH);

    /* Unsafe tokens in key fields must be rejected before touching disk. */
    nvmtl_spv_prewarm_key_t bad_key;
    make_key(&bad_key, 1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_VS,
             "../evil", "app.x", "seed");
    uint8_t kid[32];
    CHECK(nvmtl_spv_prewarm_derive_key_id(&bad_key, kid) == NVMTL_PREWARM_ERR_ARG);

    /* Ensure victim file outside cache root was never modified or deleted. */
    CHECK(file_exists(victim_file));

    rm_rf(dir);
    rm_rf(outside);
}

/* ---- Test 6: Bounded LRU Eviction Ordering ------------------------------- */

static void test_lru_eviction(void)
{
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);

    fake_clock_t clk;
    fake_clock_set(&clk, 1000000000ULL);

    nvmtl_spv_prewarm_config_t cfg;
    nvmtl_spv_prewarm_config_default(&cfg);
    cfg.max_bytes = 1024ULL * 1024ULL;
    cfg.flags = NVMTL_PREWARM_CFG_VERIFY_SHA256 |
                NVMTL_PREWARM_CFG_QUARANTINE_BAD |
                NVMTL_PREWARM_CFG_SYNC_INDEX; /* manual eviction first */
    cfg.clock_fn = fake_clock_read;
    cfg.clock_ctx = &clk;

    nvmtl_spv_prewarm_store_t *store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &store) == NVMTL_PREWARM_OK);

    /* Insert 5 entries of 1000 bytes each at t = 10s, 20s, 30s, 40s, 50s. */
    nvmtl_spv_prewarm_key_t keys[5];
    uint8_t blob[1000];
    for (int i = 0; i < 5; ++i) {
        char seed[32];
        snprintf(seed, sizeof seed, "lru_shader_%d", i);
        make_key(&keys[i], 1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_PS,
                 "mesa-v25", "com.crossover.wine", seed);
        make_synthetic_spv(blob, sizeof blob, (uint8_t)(i + 1));
        fake_clock_set(&clk, (uint64_t)(i + 1) * 10000000000ULL);
        CHECK(nvmtl_spv_prewarm_store_put(store, &keys[i], blob, sizeof blob) == NVMTL_PREWARM_OK);
    }

    /* Touch entry 0 at t = 60s so entry 1 becomes the oldest, then entry 2. */
    fake_clock_set(&clk, 60000000000ULL);
    uint8_t *got = NULL;
    size_t got_len = 0;
    CHECK(nvmtl_spv_prewarm_store_load(store, &keys[0], &got, &got_len) == NVMTL_PREWARM_OK);
    free(got);
    CHECK(nvmtl_spv_prewarm_store_flush(store) == NVMTL_PREWARM_OK);
    nvmtl_spv_prewarm_store_close(store);
    store = NULL;

    /* Standalone directory-level eviction to cap = 3000 bytes -> must evict keys[1] and keys[2]. */
    nvmtl_spv_prewarm_evict_report_t rep;
    CHECK(nvmtl_spv_prewarm_evict_lru(dir, 3000ULL, &rep) == NVMTL_PREWARM_OK);
    CHECK(rep.bytes_before == 5000ULL);
    CHECK(rep.bytes_after == 3000ULL);
    CHECK(rep.evicted_entries == 2ULL);
    CHECK(rep.evicted_bytes == 2000ULL);
    CHECK(rep.skipped_unsafe == 0ULL);

    /* Reopen and confirm exact survivors: 0 (touched), 3, 4 survive; 1, 2 evicted. */
    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &store) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 3u);
    CHECK(nvmtl_spv_prewarm_store_stat(store, &keys[0], NULL) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_stat(store, &keys[1], NULL) == NVMTL_PREWARM_ERR_MISS);
    CHECK(nvmtl_spv_prewarm_store_stat(store, &keys[2], NULL) == NVMTL_PREWARM_ERR_MISS);
    CHECK(nvmtl_spv_prewarm_store_stat(store, &keys[3], NULL) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_stat(store, &keys[4], NULL) == NVMTL_PREWARM_OK);

    /* Verify auto-evict on store enforces budget continuously. */
    nvmtl_spv_prewarm_store_close(store);
    cfg.max_bytes = 2500ULL;
    cfg.flags |= NVMTL_PREWARM_CFG_AUTO_EVICT;
    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &store) == NVMTL_PREWARM_OK);
    nvmtl_spv_prewarm_key_t k_new;
    make_key(&k_new, 1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_VS,
             "mesa-v25", "com.crossover.wine", "lru_shader_new");
    fake_clock_set(&clk, 70000000000ULL);
    CHECK(nvmtl_spv_prewarm_store_put(store, &k_new, blob, sizeof blob) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_total_bytes(store) <= 2500ULL);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 2u);

    nvmtl_spv_prewarm_store_close(store);
    rm_rf(dir);
}

/* ---- Test 7: Per-App Hot-Set Ranking & Async Background Prewarm Queue ---- */

typedef struct {
    _Atomic uint64_t invoked;
    _Atomic uint64_t total_bytes;
    _Atomic uint64_t vs_count;
    _Atomic uint64_t ps_count;
    _Atomic uint64_t cs_count;
} prewarm_cb_stats_t;

static int test_prewarm_cb(const nvmtl_spv_prewarm_key_t *key,
                           const uint8_t *payload,
                           size_t payload_len,
                           void *user_ctx)
{
    prewarm_cb_stats_t *st = (prewarm_cb_stats_t *)user_ctx;
    if (!key || !payload || payload_len < 4u) return -1;
    /* Verify synthetic SPIR-V magic header survived untouched. */
    if (payload[0] != 0x03u || payload[1] != 0x02u ||
        payload[2] != 0x23u || payload[3] != 0x07u) {
        return -1;
    }
    atomic_fetch_add(&st->invoked, 1ULL);
    atomic_fetch_add(&st->total_bytes, (uint64_t)payload_len);
    if (key->stage == NVMTL_PREWARM_STAGE_VS) atomic_fetch_add(&st->vs_count, 1ULL);
    else if (key->stage == NVMTL_PREWARM_STAGE_PS) atomic_fetch_add(&st->ps_count, 1ULL);
    else if (key->stage == NVMTL_PREWARM_STAGE_CS) atomic_fetch_add(&st->cs_count, 1ULL);
    return 0;
}

static void test_hotset_and_async_prewarm(void)
{
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);

    fake_clock_t clk;
    fake_clock_set(&clk, 10000000000ULL);

    nvmtl_spv_prewarm_config_t cfg;
    nvmtl_spv_prewarm_config_default(&cfg);
    cfg.clock_fn = fake_clock_read;
    cfg.clock_ctx = &clk;

    nvmtl_spv_prewarm_store_t *store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &store) == NVMTL_PREWARM_OK);

    /* Populate shaders for Blender (4 shaders) and Chrome/WebGPU (2 shaders). */
    nvmtl_spv_prewarm_key_t b_ps_hot, b_vs_med, b_cs_low, b_ps_cold, c_ps_hot;
    make_key(&b_ps_hot,  1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_PS, "mesa-v25", "org.blender", "b_ps_hot");
    make_key(&b_vs_med,  1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_VS, "mesa-v25", "org.blender", "b_vs_med");
    make_key(&b_cs_low,  1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_CS, "mesa-v25", "org.blender", "b_cs_low");
    make_key(&b_ps_cold, 1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_PS, "mesa-v25", "org.blender", "b_ps_cold");
    make_key(&c_ps_hot,  1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_PS, "mesa-v25", "com.chrome",  "c_ps_hot");

    uint8_t blob[256];
    make_synthetic_spv(blob, sizeof blob, 7u);
    CHECK(nvmtl_spv_prewarm_store_put(store, &b_ps_hot,  blob, sizeof blob) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_put(store, &b_vs_med,  blob, sizeof blob) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_put(store, &b_cs_low,  blob, sizeof blob) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_put(store, &b_ps_cold, blob, sizeof blob) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_put(store, &c_ps_hot,  blob, sizeof blob) == NVMTL_PREWARM_OK);

    /* Simulate hit frequencies: b_ps_hot=10, b_vs_med=5, b_cs_low=2, b_ps_cold=0, c_ps_hot=20. */
    uint8_t *tmp = NULL;
    size_t tmp_len = 0;
    for (int i = 0; i < 10; ++i) {
        CHECK(nvmtl_spv_prewarm_store_load(store, &b_ps_hot, &tmp, &tmp_len) == NVMTL_PREWARM_OK);
        free(tmp);
    }
    for (int i = 0; i < 5; ++i) {
        CHECK(nvmtl_spv_prewarm_store_load(store, &b_vs_med, &tmp, &tmp_len) == NVMTL_PREWARM_OK);
        free(tmp);
    }
    for (int i = 0; i < 2; ++i) {
        CHECK(nvmtl_spv_prewarm_store_load(store, &b_cs_low, &tmp, &tmp_len) == NVMTL_PREWARM_OK);
        free(tmp);
    }
    for (int i = 0; i < 20; ++i) {
        CHECK(nvmtl_spv_prewarm_store_load(store, &c_ps_hot, &tmp, &tmp_len) == NVMTL_PREWARM_OK);
        free(tmp);
    }

    /* Plan top-3 for org.blender only: expect b_ps_hot, b_vs_med, b_cs_low in order. */
    nvmtl_spv_prewarm_hotset_filter_t filt;
    memset(&filt, 0, sizeof filt);
    filt.app_bundle_id = "org.blender";
    filt.driver_abi_version = 1u;
    filt.wave_size = 32u;
    filt.backend = NVMTL_PREWARM_BACKEND_RADV;

    nvmtl_spv_prewarm_hotset_item_t items[3];
    size_t n_items = 0;
    CHECK(nvmtl_spv_prewarm_plan_hotset(store, &filt, items, 3u, &n_items) == NVMTL_PREWARM_OK);
    CHECK(n_items == 3u);

    uint8_t id_hot[32], id_med[32], id_low[32];
    CHECK(nvmtl_spv_prewarm_derive_key_id(&b_ps_hot, id_hot) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_derive_key_id(&b_vs_med, id_med) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_derive_key_id(&b_cs_low, id_low) == NVMTL_PREWARM_OK);
    CHECK(memcmp(items[0].key_id, id_hot, 32u) == 0);
    CHECK(memcmp(items[1].key_id, id_med, 32u) == 0);
    CHECK(memcmp(items[2].key_id, id_low, 32u) == 0);

    /* Launch async background prewarm queue (2 workers) for Blender hot-set. */
    prewarm_cb_stats_t cb_st;
    memset(&cb_st, 0, sizeof cb_st);
    nvmtl_spv_prewarm_queue_t *q = NULL;
    CHECK(nvmtl_spv_prewarm_queue_create(store, 16u, 2u, test_prewarm_cb, &cb_st, &q) == NVMTL_PREWARM_OK);
    CHECK(q != NULL);

    size_t enqueued = 0;
    CHECK(nvmtl_spv_prewarm_queue_enqueue_hotset(q, &filt, 3u, &enqueued) == NVMTL_PREWARM_OK);
    CHECK(enqueued == 3u);
    CHECK(nvmtl_spv_prewarm_queue_drain(q) == NVMTL_PREWARM_OK);

    CHECK(atomic_load(&cb_st.invoked) == 3ULL);
    CHECK(atomic_load(&cb_st.total_bytes) == 3ULL * sizeof blob);
    CHECK(atomic_load(&cb_st.ps_count) == 1ULL);
    CHECK(atomic_load(&cb_st.vs_count) == 1ULL);
    CHECK(atomic_load(&cb_st.cs_count) == 1ULL);

    nvmtl_spv_prewarm_telemetry_t tel;
    nvmtl_spv_prewarm_store_get_telemetry(store, &tel);
    CHECK(tel.prewarmed_entries == 3ULL);
    CHECK(tel.prewarm_failures == 0ULL);

    /* Verify entry_flags marks prewarmed bit. */
    nvmtl_spv_prewarm_entry_t ent;
    CHECK(nvmtl_spv_prewarm_store_stat(store, &b_ps_hot, &ent) == NVMTL_PREWARM_OK);
    CHECK((ent.entry_flags & NVMTL_PREWARM_ENTRY_PREWARMED) != 0u);

    nvmtl_spv_prewarm_queue_destroy(q);
    nvmtl_spv_prewarm_store_close(store);
    rm_rf(dir);
}

/* ---- Test 8: Concurrent Reader / Writer Stress & Atomic Index Updates ---- */

typedef struct {
    nvmtl_spv_prewarm_store_t *store;
    int                        thread_id;
    int                        iterations;
    _Atomic int               *errors;
} stress_arg_t;

static void *writer_thread_fn(void *arg)
{
    stress_arg_t *sa = (stress_arg_t *)arg;
    uint8_t blob[384];
    for (int i = 0; i < sa->iterations; ++i) {
        char seed[48];
        snprintf(seed, sizeof seed, "concurrent_shader_%d", i % 16);
        nvmtl_spv_prewarm_key_t k;
        make_key(&k, 1u, 32u,
                 (i & 1) ? NVMTL_PREWARM_BACKEND_RADV : NVMTL_PREWARM_BACKEND_NATIVE_NB,
                 (nvmtl_prewarm_stage_t)((i % 3) + 1),
                 "mesa-v25-concurrent", "app.stress", seed);
        make_synthetic_spv(blob, sizeof blob, (uint8_t)((sa->thread_id + i) & 0xFF));
        nvmtl_prewarm_status_t st = nvmtl_spv_prewarm_store_put(sa->store, &k, blob, sizeof blob);
        if (st != NVMTL_PREWARM_OK) {
            atomic_fetch_add(sa->errors, 1);
        }
    }
    return NULL;
}

static void *reader_thread_fn(void *arg)
{
    stress_arg_t *sa = (stress_arg_t *)arg;
    for (int i = 0; i < sa->iterations; ++i) {
        char seed[48];
        snprintf(seed, sizeof seed, "concurrent_shader_%d", i % 16);
        nvmtl_spv_prewarm_key_t k;
        make_key(&k, 1u, 32u,
                 (i & 1) ? NVMTL_PREWARM_BACKEND_RADV : NVMTL_PREWARM_BACKEND_NATIVE_NB,
                 (nvmtl_prewarm_stage_t)((i % 3) + 1),
                 "mesa-v25-concurrent", "app.stress", seed);
        uint8_t *got = NULL;
        size_t got_len = 0;
        nvmtl_prewarm_status_t st = nvmtl_spv_prewarm_store_load(sa->store, &k, &got, &got_len);
        if (st == NVMTL_PREWARM_OK) {
            if (got_len != 384u || got[0] != 0x03u || got[1] != 0x02u ||
                got[2] != 0x23u || got[3] != 0x07u) {
                atomic_fetch_add(sa->errors, 1);
            }
            free(got);
        } else if (st != NVMTL_PREWARM_ERR_MISS) {
            /* Under atomic replace, a reader must see EITHER old valid payload,
             * new valid payload, OR miss — NEVER corrupt / torn read! */
            atomic_fetch_add(sa->errors, 1);
        }
    }
    return NULL;
}

static void test_concurrent_readers_writers(void)
{
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);

    nvmtl_spv_prewarm_config_t cfg;
    nvmtl_spv_prewarm_config_default(&cfg);
    cfg.max_bytes = 64ULL * 1024ULL;

    nvmtl_spv_prewarm_store_t *store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &store) == NVMTL_PREWARM_OK);

    _Atomic int errors = 0;
    pthread_t threads[4];
    stress_arg_t args[4];

    for (int t = 0; t < 4; ++t) {
        args[t].store = store;
        args[t].thread_id = t;
        args[t].iterations = 40;
        args[t].errors = &errors;
        if (t < 2) {
            CHECK(pthread_create(&threads[t], NULL, writer_thread_fn, &args[t]) == 0);
        } else {
            CHECK(pthread_create(&threads[t], NULL, reader_thread_fn, &args[t]) == 0);
        }
    }

    for (int t = 0; t < 4; ++t) {
        CHECK(pthread_join(threads[t], NULL) == 0);
    }

    CHECK(atomic_load(&errors) == 0);

    /* Verify no leftover .tmp files remain after atomic swaps and index reloads cleanly. */
    nvmtl_spv_prewarm_store_close(store);
    store = NULL;

    {
        DIR *dh = opendir(dir);
        CHECK(dh != NULL);
        if (dh) {
            struct dirent *de;
            int tmp_found = 0;
            while ((de = readdir(dh)) != NULL) {
                if (strstr(de->d_name, ".tmp.") != NULL) tmp_found++;
            }
            closedir(dh);
            CHECK(tmp_found == 0);
        }
    }

    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &store) == NVMTL_PREWARM_OK);
    nvmtl_spv_prewarm_telemetry_t tel;
    nvmtl_spv_prewarm_store_get_telemetry(store, &tel);
    CHECK(tel.index_corrupt_recoveries == 0ULL);
    CHECK(tel.corrupt_rejections == 0ULL);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) > 0u);

    nvmtl_spv_prewarm_store_close(store);
    rm_rf(dir);
}

/* ---- Test 9: Oversize, Invalid Args & Multi-Process Cross-Store Reload --- */

static void test_bounds_and_cross_store_reload(void)
{
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);

    nvmtl_spv_prewarm_config_t cfg;
    nvmtl_spv_prewarm_config_default(&cfg);
    cfg.max_payload_bytes = 512ULL;

    nvmtl_spv_prewarm_store_t *s_writer = NULL;
    nvmtl_spv_prewarm_store_t *s_reader = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &s_writer) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &s_reader) == NVMTL_PREWARM_OK);

    /* Reject oversize payload before writing to disk. */
    nvmtl_spv_prewarm_key_t k_ok, k_bad_wave;
    make_key(&k_ok, 1u, 32u, NVMTL_PREWARM_BACKEND_AIR_NIR, NVMTL_PREWARM_STAGE_VS,
             "mesa-aco-gfx1103", "com.apple.WebKit.GPU", "bounds_seed");
    uint8_t too_big[1024];
    make_synthetic_spv(too_big, sizeof too_big, 99u);
    CHECK(nvmtl_spv_prewarm_store_put(s_writer, &k_ok, too_big, sizeof too_big) == NVMTL_PREWARM_ERR_OVERSIZE);
    CHECK(nvmtl_spv_prewarm_store_entry_count(s_writer) == 0u);

    /* Reject invalid wave size (only 32 or 64 allowed for RDNA3 interlock). */
    make_key(&k_bad_wave, 1u, 16u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_CS,
             "mesa-v25", "app.x", "wave_seed");
    CHECK(nvmtl_spv_prewarm_store_put(s_writer, &k_bad_wave, too_big, 128u) == NVMTL_PREWARM_ERR_ARG);

    /* Writer puts valid entry; independent reader reloads atomic index and hits. */
    uint8_t ok_blob[256];
    make_synthetic_spv(ok_blob, sizeof ok_blob, 55u);
    CHECK(nvmtl_spv_prewarm_store_put(s_writer, &k_ok, ok_blob, sizeof ok_blob) == NVMTL_PREWARM_OK);

    CHECK(nvmtl_spv_prewarm_store_reload(s_reader) == NVMTL_PREWARM_OK);
    uint8_t *got = NULL;
    size_t got_len = 0;
    CHECK(nvmtl_spv_prewarm_store_load(s_reader, &k_ok, &got, &got_len) == NVMTL_PREWARM_OK);
    CHECK(got_len == sizeof ok_blob && memcmp(got, ok_blob, sizeof ok_blob) == 0);
    free(got);

    nvmtl_spv_prewarm_store_close(s_reader);
    nvmtl_spv_prewarm_store_close(s_writer);
    rm_rf(dir);
}

/* ---- Test 10: Stale `.tmp.<pid>.<seq>` Cleanup & Multi-Process Relaunch -- */

static int count_tmp_files(const char *dir)
{
    DIR *dh = opendir(dir);
    if (!dh) return -1;
    int count = 0;
    struct dirent *de;
    while ((de = readdir(dh)) != NULL) {
        if (strstr(de->d_name, ".tmp.") != NULL) count++;
    }
    closedir(dh);
    return count;
}

static void test_stale_tmp_cleanup_and_multiprocess_relaunch(void)
{
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);

    /* Create a synthetic orphaned temp manifest from a dead PID (simulating a
     * process killed before rename(2)) plus a live-PID temp file that must NOT
     * be touched by age-0/dead-PID cleanup. */
    char dead_tmp[512];
    char live_tmp[512];
    snprintf(dead_tmp, sizeof dead_tmp, "%s/%s.tmp.999999.1",
             dir, NVMTL_PREWARM_INDEX_FILENAME);
    snprintf(live_tmp, sizeof live_tmp, "%s/%s.tmp.%ld.7",
             dir, NVMTL_PREWARM_INDEX_FILENAME, (long)getpid());

    {
        int fd = open(dead_tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        CHECK(fd >= 0);
        if (fd >= 0) {
            CHECK(write(fd, "NVPI_ORPHAN_TMP", 15u) == 15);
            close(fd);
        }
        fd = open(live_tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        CHECK(fd >= 0);
        if (fd >= 0) {
            CHECK(write(fd, "NVPI_LIVE_TMP", 13u) == 13);
            close(fd);
        }
    }
    CHECK(file_exists(dead_tmp));
    CHECK(file_exists(live_tmp));

    /* Opening store must sweep dead-PID orphaned temp files while leaving
     * current live-PID temp files intact. */
    nvmtl_spv_prewarm_store_t *store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);
    CHECK(!file_exists(dead_tmp));
    CHECK(file_exists(live_tmp));
    nvmtl_spv_prewarm_store_close(store);
    store = NULL;

    /* Remove live_tmp now so we verify 0 leftover .tmp.* after relaunch. */
    CHECK(unlink(live_tmp) == 0);
    CHECK(count_tmp_files(dir) == 0);

    /* Multi-process relaunch reproduction:
     * Child process opens store, records VS + PS entries via record_event
     * (including legacy-hit backfill), flushes, and exits cleanly. */
    nvmtl_spv_prewarm_key_t k_vs, k_ps;
    make_key(&k_vs, 1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_VS,
             "nvmtl-a1-test", "metal_render_shadow_probe", "relaunch_vs_shader");
    make_key(&k_ps, 1u, 32u, NVMTL_PREWARM_BACKEND_RADV, NVMTL_PREWARM_STAGE_PS,
             "nvmtl-a1-test", "metal_render_shadow_probe", "relaunch_ps_shader");

    uint8_t spv_vs[952], spv_ps[1200];
    make_synthetic_spv(spv_vs, sizeof spv_vs, 0x31u);
    make_synthetic_spv(spv_ps, sizeof spv_ps, 0x32u);

    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        nvmtl_spv_prewarm_store_t *cs = NULL;
        if (nvmtl_spv_prewarm_store_open(dir, NULL, &cs) != NVMTL_PREWARM_OK || !cs) {
            _exit(2);
        }
        if (nvmtl_spv_prewarm_store_record_event(cs, &k_vs, spv_vs, sizeof spv_vs, 1) != NVMTL_PREWARM_OK) {
            _exit(3);
        }
        if (nvmtl_spv_prewarm_store_record_event(cs, &k_ps, spv_ps, sizeof spv_ps, 0) != NVMTL_PREWARM_OK) {
            _exit(4);
        }
        nvmtl_spv_prewarm_store_close(cs);
        _exit(0);
    }

    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Verify nvmtl_prewarm_index.bin exists and 0 leftover .tmp.* files remain. */
    char idx_path[512];
    snprintf(idx_path, sizeof idx_path, "%s/%s", dir, NVMTL_PREWARM_INDEX_FILENAME);
    CHECK(file_exists(idx_path));
    CHECK(count_tmp_files(dir) == 0);

    /* Parent simulates relaunch: open store, run hot-set pass -> entries>=2,
     * planned>=2, warmed>=2, 0 corrupt, 0 leftover .tmp.* files. */
    CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 2u);

    nvmtl_spv_prewarm_hotset_filter_t filt;
    memset(&filt, 0, sizeof filt);
    filt.app_bundle_id = "metal_render_shadow_probe";
    filt.driver_abi_version = 1u;
    filt.wave_size = 32u;
    filt.backend = NVMTL_PREWARM_BACKEND_RADV;
    filt.stage_mask = NVMTL_PREWARM_STAGE_MASK_ALL;

    nvmtl_spv_prewarm_pass_report_t rep;
    CHECK(nvmtl_spv_prewarm_run_hotset_pass(
              store, &filt, NVMTL_PREWARM_DEFAULT_HOTSET_LIMIT,
              NVMTL_PREWARM_DEFAULT_MAX_BYTES, NULL, NULL, &rep) == NVMTL_PREWARM_OK);
    CHECK(rep.planned == 2u);
    CHECK(rep.warmed == 2u);
    CHECK(rep.verified_corrupt == 0u);
    CHECK(rep.failed == 0u);
    CHECK(rep.bytes_warmed == (uint64_t)(sizeof spv_vs + sizeof spv_ps));
    CHECK(count_tmp_files(dir) == 0);

    nvmtl_spv_prewarm_store_close(store);
    rm_rf(dir);
}

/* ---- Main ---------------------------------------------------------------- */

int main(void)
{
    test_hashes();
    test_save_load_roundtrip();
    test_namespace_isolation();
    test_corruption_fail_closed();
    test_path_traversal_rejection();
    test_lru_eviction();
    test_hotset_and_async_prewarm();
    test_concurrent_readers_writers();
    test_bounds_and_cross_store_reload();
    test_stale_tmp_cleanup_and_multiprocess_relaunch();

    if (g_failures > 0) {
        fprintf(stderr, "FAILED: %d failures across %d checks\n", g_failures, g_checks);
        return 1;
    }
    printf("PASS: test_nvmtl_spv_prewarm (%d checks, 10 test groups, 0 failures)\n", g_checks);
    return 0;
}
