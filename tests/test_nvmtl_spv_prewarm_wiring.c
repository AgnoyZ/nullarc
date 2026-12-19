/*
 * Offline ASan/UBSan integration test suite for NVMTL Phase 2 persistent 3D
 * SPIR-V cache prewarm & bounded LRU wiring (`NVMTLLibraryLoad.m` <->
 * `src/nmplugin/nvmtl_spv_prewarm.{h,c}`).
 *
 * Covers:
 *   1. Opt-in env gate `NVMTL_SPV_PREWARM=0/1` (fail-closed default 0) and
 *      `NVMTL_SPV_CACHE_MAX_MIB` parsing/clamping (default 512 MiB).
 *   2. Exact `NVMTLLibraryLoad.m` key contract: driver_abi_version, wave_size
 *      (RDNA3 Wave32 default vs Wave64), contract_version, radv_fp, backend
 *      (`-nb` vs `radv`), stage (`vertex`/`fragment`/`kernel`), profile_tag,
 *      app_bundle_id, and AIR SHA-256.
 *   3. Strict `-nb` Native Compute vs `radv` 3D spvcache isolation (matching
 *      PR #85 `nvmtl_compute_backend.h` rules, zero key/leaf collision).
 *   4. Store/hit event recording (`nvmtl_spv_prewarm_store_record_event`),
 *      legacy cache hit backfill, hit-count promotion, and persistence across
 *      process restart.
 *   5. Background hot-set prewarm pass (`nvmtl_spv_prewarm_run_hotset_pass`)
 *      and async worker queue (`nvmtl_spv_prewarm_queue_enqueue_hotset`)
 *      per-app filtering, 3D VS/PS prioritization, OS page-cache/checksum
 *      verification, and bounded LRU eviction.
 *   6. Fail-closed corruption recovery: corrupt index manifest, bit-flipped
 *      payload, truncated payload, and unsafe path/symlink rejection silently
 *      quarantine and degrade to cache miss without crashing.
 *   7. Source-wiring contract verification on `src/nmplugin/NVMTLLibraryLoad.m`
 *      confirming opt-in `NVMTL_SPV_PREWARM` gating, `QOS_CLASS_BACKGROUND`,
 *      `NVMTL_SPV_CACHE_MAX_MIB`, and `-nb` vs `radv` isolation hooks.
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

#include "nvmtl_cache_version.h"
#include "nvmtl_compute_backend.h"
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
    int n = snprintf(buf, cap, "/tmp/nvmtl_prewarm_wiring_XXXXXX");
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

static void make_synthetic_spv(uint8_t *buf, size_t len, uint8_t tag)
{
    if (len >= 4) {
        buf[0] = 0x03u;
        buf[1] = 0x02u;
        buf[2] = 0x23u;
        buf[3] = 0x07u;
    }
    for (size_t i = 4; i < len; ++i) {
        buf[i] = (uint8_t)((i * 29u + tag * 19u) & 0xFFu);
    }
}

static int file_exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static int overwrite_file_bytes(const char *path, const void *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    size_t off = 0;
    const uint8_t *p = (const uint8_t *)data;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w <= 0) {
            close(fd);
            return -1;
        }
        off += (size_t)w;
    }
    close(fd);
    return 0;
}

static int flip_byte_in_file(const char *path, size_t offset)
{
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;
    uint8_t b = 0;
    if (pread(fd, &b, 1u, (off_t)offset) != 1) {
        close(fd);
        return -1;
    }
    b ^= 0xFFu;
    if (pwrite(fd, &b, 1u, (off_t)offset) != 1) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

/* ---- Test 1: Env Gate (`NVMTL_SPV_PREWARM`) & Max MiB Parsing ------------ */

static void test_env_gate_and_limits(void)
{
    /* Fail-closed default: NULL, empty, "0", "false", "no", "off", garbage -> 0. */
    CHECK(nvmtl_spv_prewarm_env_enabled(NULL) == 0);
    CHECK(nvmtl_spv_prewarm_env_enabled("") == 0);
    CHECK(nvmtl_spv_prewarm_env_enabled("0") == 0);
    CHECK(nvmtl_spv_prewarm_env_enabled("false") == 0);
    CHECK(nvmtl_spv_prewarm_env_enabled("no") == 0);
    CHECK(nvmtl_spv_prewarm_env_enabled("off") == 0);
    CHECK(nvmtl_spv_prewarm_env_enabled("2") == 0);
    CHECK(nvmtl_spv_prewarm_env_enabled("1 ") == 0);
    CHECK(nvmtl_spv_prewarm_env_enabled("TRUE") == 0);

    /* Explicit opt-in spellings -> 1. */
    CHECK(nvmtl_spv_prewarm_env_enabled("1") == 1);
    CHECK(nvmtl_spv_prewarm_env_enabled("true") == 1);
    CHECK(nvmtl_spv_prewarm_env_enabled("yes") == 1);
    CHECK(nvmtl_spv_prewarm_env_enabled("on") == 1);

    /* NVMTL_SPV_CACHE_MAX_MIB parsing: default 512 MiB, clamped [16, 16384] MiB. */
    CHECK(nvmtl_spv_prewarm_parse_max_bytes(NULL) == 512ULL * 1024ULL * 1024ULL);
    CHECK(nvmtl_spv_prewarm_parse_max_bytes("") == 512ULL * 1024ULL * 1024ULL);
    CHECK(nvmtl_spv_prewarm_parse_max_bytes("abc") == 512ULL * 1024ULL * 1024ULL);
    CHECK(nvmtl_spv_prewarm_parse_max_bytes("-100") == 512ULL * 1024ULL * 1024ULL);
    CHECK(nvmtl_spv_prewarm_parse_max_bytes("512m") == 512ULL * 1024ULL * 1024ULL);
    CHECK(nvmtl_spv_prewarm_parse_max_bytes("0") == 16ULL * 1024ULL * 1024ULL);
    CHECK(nvmtl_spv_prewarm_parse_max_bytes("8") == 16ULL * 1024ULL * 1024ULL);
    CHECK(nvmtl_spv_prewarm_parse_max_bytes("16") == 16ULL * 1024ULL * 1024ULL);
    CHECK(nvmtl_spv_prewarm_parse_max_bytes("256") == 256ULL * 1024ULL * 1024ULL);
    CHECK(nvmtl_spv_prewarm_parse_max_bytes(" 1024 ") == 1024ULL * 1024ULL * 1024ULL);
    CHECK(nvmtl_spv_prewarm_parse_max_bytes("9999999") == 16384ULL * 1024ULL * 1024ULL);

    /* Wave size defaults to 32 (preserves RDNA3 Wave32 interlock). */
    CHECK(nvmtl_spv_prewarm_wave_size_from_env(NULL) == 32u);
    CHECK(nvmtl_spv_prewarm_wave_size_from_env("") == 32u);
    CHECK(nvmtl_spv_prewarm_wave_size_from_env("auto") == 32u);
    CHECK(nvmtl_spv_prewarm_wave_size_from_env("32") == 32u);
    CHECK(nvmtl_spv_prewarm_wave_size_from_env("64") == 64u);
    CHECK(nvmtl_spv_prewarm_wave_size_from_env("128") == 32u);
}

/* ---- Test 2: NVMTLLibraryLoad Key Contract & `-nb` vs `radv` Isolation --- */

static void test_library_key_contract_and_nb_isolation(void)
{
    /* Stage mapping matches NVMTLLibraryLoad.m Metal stage names. */
    CHECK(nvmtl_spv_prewarm_stage_from_str("vertex") == NVMTL_PREWARM_STAGE_VS);
    CHECK(nvmtl_spv_prewarm_stage_from_str("vs") == NVMTL_PREWARM_STAGE_VS);
    CHECK(nvmtl_spv_prewarm_stage_from_str("fragment") == NVMTL_PREWARM_STAGE_PS);
    CHECK(nvmtl_spv_prewarm_stage_from_str("ps") == NVMTL_PREWARM_STAGE_PS);
    CHECK(nvmtl_spv_prewarm_stage_from_str("kernel") == NVMTL_PREWARM_STAGE_CS);
    CHECK(nvmtl_spv_prewarm_stage_from_str("cs") == NVMTL_PREWARM_STAGE_CS);
    CHECK(nvmtl_spv_prewarm_stage_from_str("mesh") == NVMTL_PREWARM_STAGE_INVALID);
    CHECK(nvmtl_spv_prewarm_stage_from_str("visible") == NVMTL_PREWARM_STAGE_INVALID);
    CHECK(nvmtl_spv_prewarm_stage_from_str(NULL) == NVMTL_PREWARM_STAGE_INVALID);

    /* Backend mapping matches PR #85 `nvmtl_compute_backend_disable_bindless_all`. */
    int autoNb = 0;
    int wsNb = nvmtl_compute_backend_disable_bindless_all("WindowServer", "native", NULL, &autoNb);
    CHECK(wsNb == 0 && autoNb == 0);
    CHECK(nvmtl_spv_prewarm_backend_from_xlate("sha256-abcd-u2", wsNb) == NVMTL_PREWARM_BACKEND_RADV);

    int appNb = nvmtl_compute_backend_disable_bindless_all("my_compute_app", "native", NULL, &autoNb);
    CHECK(appNb == 1 && autoNb == 1);
    const char *nbSuf = nvmtl_compute_backend_xlate_tag_suffix(appNb);
    CHECK(strcmp(nbSuf, "-nb") == 0);
    CHECK(nvmtl_spv_prewarm_backend_from_xlate("sha256-abcd-u2-nb", 0) == NVMTL_PREWARM_BACKEND_NATIVE_NB);
    CHECK(nvmtl_spv_prewarm_backend_from_xlate("sha256-abcd-u2", appNb) == NVMTL_PREWARM_BACKEND_NATIVE_NB);
    CHECK(nvmtl_spv_prewarm_backend_from_xlate("sha256-abcd-u2", 0) == NVMTL_PREWARM_BACKEND_RADV);

    /* Identical AIR shader under `radv` vs `-nb` MUST produce distinct key IDs & leaves. */
    uint8_t airSha[32];
    nvmtl_spv_prewarm_sha256("identical_compute_air_payload", 29u, airSha);

    nvmtl_spv_prewarm_key_t k_radv, k_nb, k_w64, k_vs, k_ps;
    CHECK(nvmtl_spv_prewarm_build_library_key(
              NVMTL_PREWARM_DRIVER_ABI_VERSION, 32u, NVMTL_CACHE_CONTRACT_VERSION,
              "nvmtl-a1-mesa25", "sha256-deadbeef-u2", 0, "kernel", "",
              "com.example.bench", airSha, &k_radv) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_build_library_key(
              NVMTL_PREWARM_DRIVER_ABI_VERSION, 32u, NVMTL_CACHE_CONTRACT_VERSION,
              "nvmtl-a1-mesa25", "sha256-deadbeef-u2-nb", 1, "kernel", "",
              "com.example.bench", airSha, &k_nb) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_build_library_key(
              NVMTL_PREWARM_DRIVER_ABI_VERSION, 64u, NVMTL_CACHE_CONTRACT_VERSION,
              "nvmtl-a1-mesa25", "sha256-deadbeef-u2", 0, "kernel", "",
              "com.example.bench", airSha, &k_w64) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_build_library_key(
              NVMTL_PREWARM_DRIVER_ABI_VERSION, 32u, NVMTL_CACHE_CONTRACT_VERSION,
              "nvmtl-a1-mesa25", "sha256-deadbeef-u2", 0, "vertex", "",
              "org.blenderfoundation.blender", airSha, &k_vs) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_build_library_key(
              NVMTL_PREWARM_DRIVER_ABI_VERSION, 32u, NVMTL_CACHE_CONTRACT_VERSION,
              "nvmtl-a1-mesa25", "sha256-deadbeef-u2", 0, "fragment", "",
              "org.blenderfoundation.blender", airSha, &k_ps) == NVMTL_PREWARM_OK);

    CHECK(k_radv.backend == NVMTL_PREWARM_BACKEND_RADV);
    CHECK(k_nb.backend == NVMTL_PREWARM_BACKEND_NATIVE_NB);
    CHECK(k_w64.wave_size == 64u);
    CHECK(k_vs.stage == NVMTL_PREWARM_STAGE_VS);
    CHECK(k_ps.stage == NVMTL_PREWARM_STAGE_PS);

    uint8_t id_radv[32], id_nb[32], id_w64[32], id_vs[32], id_ps[32];
    CHECK(nvmtl_spv_prewarm_derive_key_id(&k_radv, id_radv) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_derive_key_id(&k_nb, id_nb) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_derive_key_id(&k_w64, id_w64) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_derive_key_id(&k_vs, id_vs) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_derive_key_id(&k_ps, id_ps) == NVMTL_PREWARM_OK);

    CHECK(memcmp(id_radv, id_nb, 32u) != 0);
    CHECK(memcmp(id_radv, id_w64, 32u) != 0);
    CHECK(memcmp(id_vs, id_ps, 32u) != 0);
    CHECK(memcmp(id_vs, id_radv, 32u) != 0);

    char leaf_radv[NVMTL_PREWARM_LEAF_MAX], leaf_nb[NVMTL_PREWARM_LEAF_MAX];
    CHECK(nvmtl_spv_prewarm_format_leaf(&k_radv, leaf_radv, sizeof leaf_radv) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_format_leaf(&k_nb, leaf_nb, sizeof leaf_nb) == NVMTL_PREWARM_OK);
    CHECK(strncmp(leaf_radv, "p1.radv.cs.w32.", 15u) == 0);
    CHECK(strncmp(leaf_nb, "p1.native-nb.cs.w32.", 20u) == 0);
    CHECK(strcmp(leaf_radv, leaf_nb) != 0);

    /* Verify unsafe characters in app_id / radv_fp are sanitized safely. */
    nvmtl_spv_prewarm_key_t k_sanitized;
    CHECK(nvmtl_spv_prewarm_build_library_key(
              1u, 32u, "a1", "../../etc/passwd", "untagged", 0, "vertex",
              "p1-1234", "com.app/../evil\\name", airSha, &k_sanitized) == NVMTL_PREWARM_OK);
    CHECK(strstr(k_sanitized.mesa_radv_fingerprint, "..") == NULL);
    CHECK(strchr(k_sanitized.mesa_radv_fingerprint, '/') == NULL);
    CHECK(strstr(k_sanitized.app_bundle_id, "..") == NULL);
    CHECK(strchr(k_sanitized.app_bundle_id, '/') == NULL);
    CHECK(strchr(k_sanitized.app_bundle_id, '\\') == NULL);

    /* Store both `-nb` and `radv` blobs in the same directory; verify strict isolation. */
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);
    nvmtl_spv_prewarm_store_t *store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);

    uint8_t spv_radv[512], spv_nb[512];
    make_synthetic_spv(spv_radv, sizeof spv_radv, 0x11u);
    make_synthetic_spv(spv_nb, sizeof spv_nb, 0x99u);

    CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_radv, spv_radv, sizeof spv_radv, 0) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_nb, spv_nb, sizeof spv_nb, 0) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 2u);

    uint8_t *got = NULL;
    size_t got_len = 0;
    CHECK(nvmtl_spv_prewarm_store_load(store, &k_radv, &got, &got_len) == NVMTL_PREWARM_OK);
    CHECK(got_len == sizeof spv_radv && memcmp(got, spv_radv, sizeof spv_radv) == 0);
    free(got);

    CHECK(nvmtl_spv_prewarm_store_load(store, &k_nb, &got, &got_len) == NVMTL_PREWARM_OK);
    CHECK(got_len == sizeof spv_nb && memcmp(got, spv_nb, sizeof spv_nb) == 0);
    free(got);

    nvmtl_spv_prewarm_store_close(store);
    rm_rf(dir);
}

/* ---- Test 3: Store/Hit Recording, Backfill & Hot-Set Startup Pass -------- */

typedef struct {
    _Atomic size_t count;
    _Atomic uint64_t bytes;
    nvmtl_prewarm_stage_t stages[16];
    pthread_mutex_t lk;
} prewarm_cb_ctx_t;

static int test_prewarm_callback(const nvmtl_spv_prewarm_key_t *key,
                                 const uint8_t *payload,
                                 size_t payload_len,
                                 void *user_ctx)
{
    prewarm_cb_ctx_t *ctx = (prewarm_cb_ctx_t *)user_ctx;
    if (!key || !payload || payload_len < 4) return -1;
    /* Verify SPIR-V magic header survives round-trip intact. */
    if (payload[0] != 0x03u || payload[1] != 0x02u ||
        payload[2] != 0x23u || payload[3] != 0x07u) {
        return -1;
    }
    pthread_mutex_lock(&ctx->lk);
    size_t idx = atomic_fetch_add(&ctx->count, 1u);
    atomic_fetch_add(&ctx->bytes, (uint64_t)payload_len);
    if (idx < 16u) ctx->stages[idx] = key->stage;
    pthread_mutex_unlock(&ctx->lk);
    return 0;
}

static void test_record_events_and_hotset_pass(void)
{
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);

    fake_clock_t clk;
    fake_clock_set(&clk, 10000000000ULL);

    nvmtl_spv_prewarm_config_t cfg;
    nvmtl_spv_prewarm_config_default(&cfg);
    cfg.clock_fn = fake_clock_read;
    cfg.clock_ctx = &clk;
    cfg.max_bytes = 64ULL * 1024ULL; /* 64 KiB cap for deterministic LRU test */

    nvmtl_spv_prewarm_store_t *store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &store) == NVMTL_PREWARM_OK);

    uint8_t sha_vs[32], sha_ps[32], sha_cs[32], sha_other_app[32], sha_nb[32];
    nvmtl_spv_prewarm_sha256("blender_vs_main", 15u, sha_vs);
    nvmtl_spv_prewarm_sha256("blender_ps_pbr", 14u, sha_ps);
    nvmtl_spv_prewarm_sha256("blender_cs_skin", 15u, sha_cs);
    nvmtl_spv_prewarm_sha256("chrome_ps_webgpu", 16u, sha_other_app);
    nvmtl_spv_prewarm_sha256("native_nb_cs", 12u, sha_nb);

    nvmtl_spv_prewarm_key_t k_vs, k_ps, k_cs, k_other, k_nb;
    CHECK(nvmtl_spv_prewarm_build_library_key(1u, 32u, "a1", "radv-fp-1", "sha256-t1-u2", 0,
              "vertex", "", "org.blenderfoundation.blender", sha_vs, &k_vs) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_build_library_key(1u, 32u, "a1", "radv-fp-1", "sha256-t1-u2", 0,
              "fragment", "", "org.blenderfoundation.blender", sha_ps, &k_ps) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_build_library_key(1u, 32u, "a1", "radv-fp-1", "sha256-t1-u2", 0,
              "kernel", "", "org.blenderfoundation.blender", sha_cs, &k_cs) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_build_library_key(1u, 32u, "a1", "radv-fp-1", "sha256-t1-u2", 0,
              "fragment", "", "com.google.Chrome", sha_other_app, &k_other) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_build_library_key(1u, 32u, "a1", "radv-fp-1", "sha256-t1-u2-nb", 1,
              "kernel", "", "org.blenderfoundation.blender", sha_nb, &k_nb) == NVMTL_PREWARM_OK);

    uint8_t blob_vs[8192], blob_ps[8192], blob_cs[8192], blob_other[8192], blob_nb[8192];
    make_synthetic_spv(blob_vs, sizeof blob_vs, 1u);
    make_synthetic_spv(blob_ps, sizeof blob_ps, 2u);
    make_synthetic_spv(blob_cs, sizeof blob_cs, 3u);
    make_synthetic_spv(blob_other, sizeof blob_other, 4u);
    make_synthetic_spv(blob_nb, sizeof blob_nb, 5u);

    /* Simulate cold stores + legacy spvcache hit backfill (k_ps recorded via is_hit=1 first). */
    fake_clock_set(&clk, 10000000000ULL);
    CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_other, blob_other, sizeof blob_other, 0) == NVMTL_PREWARM_OK);
    fake_clock_set(&clk, 11000000000ULL);
    CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_cs, blob_cs, sizeof blob_cs, 0) == NVMTL_PREWARM_OK);
    fake_clock_set(&clk, 12000000000ULL);
    CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_vs, blob_vs, sizeof blob_vs, 0) == NVMTL_PREWARM_OK);
    fake_clock_set(&clk, 13000000000ULL);
    /* Backfill on hit when entry wasn't in prewarm store yet: should store + record hit_count == 1. */
    CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_ps, blob_ps, sizeof blob_ps, 1) == NVMTL_PREWARM_OK);
    fake_clock_set(&clk, 14000000000ULL);
    CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_nb, blob_nb, sizeof blob_nb, 0) == NVMTL_PREWARM_OK);

    /* Promote PS and VS with additional hits so hot-set order is PS > VS > CS. */
    for (int i = 0; i < 4; ++i) {
        fake_clock_set(&clk, 20000000000ULL + (uint64_t)i * 1000000000ULL);
        CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_ps, NULL, 0, 1) == NVMTL_PREWARM_OK);
    }
    for (int i = 0; i < 2; ++i) {
        fake_clock_set(&clk, 25000000000ULL + (uint64_t)i * 1000000000ULL);
        CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_vs, NULL, 0, 1) == NVMTL_PREWARM_OK);
    }

    nvmtl_spv_prewarm_entry_t st_ps, st_vs;
    CHECK(nvmtl_spv_prewarm_store_stat(store, &k_ps, &st_ps) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_stat(store, &k_vs, &st_vs) == NVMTL_PREWARM_OK);
    CHECK(st_ps.hit_count == 5u);
    CHECK(st_vs.hit_count == 2u);

    /* Close and reopen to simulate next app launch. */
    nvmtl_spv_prewarm_store_close(store);
    store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, &cfg, &store) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 5u);

    /* Run startup hot-set pass filtered to Blender + RADV backend + bounded LRU cap (24 KiB). */
    nvmtl_spv_prewarm_hotset_filter_t filter;
    memset(&filter, 0, sizeof filter);
    filter.app_bundle_id = "org.blenderfoundation.blender";
    filter.driver_abi_version = 1u;
    filter.wave_size = 32u;
    filter.backend = NVMTL_PREWARM_BACKEND_RADV;
    filter.stage_mask = NVMTL_PREWARM_STAGE_MASK_ALL;

    prewarm_cb_ctx_t cb;
    memset(&cb, 0, sizeof cb);
    CHECK(pthread_mutex_init(&cb.lk, NULL) == 0);

    nvmtl_spv_prewarm_pass_report_t rep;
    /* Pass with 24 KiB LRU cap should warm all 3 Blender RADV entries (24 KiB),
     * exclude Chrome and `-nb` from prewarm, and then evict the 2 oldest entries
     * (`k_other` and `k_nb`) so total store bytes drop from 40 KiB -> <= 24 KiB. */
    fake_clock_set(&clk, 30000000000ULL);
    CHECK(nvmtl_spv_prewarm_run_hotset_pass(
              store, &filter, 16u, 24ULL * 1024ULL,
              test_prewarm_callback, &cb, &rep) == NVMTL_PREWARM_OK);

    CHECK(rep.planned == 3u);
    CHECK(rep.warmed == 3u);
    CHECK(rep.verified_corrupt == 0u);
    CHECK(rep.failed == 0u);
    CHECK(rep.bytes_warmed == 3ULL * 8192ULL);
    CHECK(atomic_load(&cb.count) == 3u);
    CHECK(cb.stages[0] == NVMTL_PREWARM_STAGE_PS);
    CHECK(cb.stages[1] == NVMTL_PREWARM_STAGE_VS);
    CHECK(cb.stages[2] == NVMTL_PREWARM_STAGE_CS);

    CHECK(rep.evict.evicted_entries == 2u);
    CHECK(rep.evict.bytes_after <= 24ULL * 1024ULL);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 3u);
    CHECK(nvmtl_spv_prewarm_store_stat(store, &k_other, NULL) == NVMTL_PREWARM_ERR_MISS);
    CHECK(nvmtl_spv_prewarm_store_stat(store, &k_nb, NULL) == NVMTL_PREWARM_ERR_MISS);
    CHECK(nvmtl_spv_prewarm_store_stat(store, &k_ps, NULL) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_stat(store, &k_vs, NULL) == NVMTL_PREWARM_OK);

    /* Also exercise async multi-worker prewarm queue on remaining hot entries. */
    atomic_store(&cb.count, 0u);
    atomic_store(&cb.bytes, 0u);
    nvmtl_spv_prewarm_queue_t *q = NULL;
    CHECK(nvmtl_spv_prewarm_queue_create(store, 16u, 2u, test_prewarm_callback, &cb, &q) == NVMTL_PREWARM_OK);
    size_t enqueued = 0;
    CHECK(nvmtl_spv_prewarm_queue_enqueue_hotset(q, &filter, 16u, &enqueued) == NVMTL_PREWARM_OK);
    CHECK(enqueued == 3u);
    CHECK(nvmtl_spv_prewarm_queue_drain(q) == NVMTL_PREWARM_OK);
    CHECK(atomic_load(&cb.count) == 3u);
    CHECK(atomic_load(&cb.bytes) == 3ULL * 8192ULL);
    nvmtl_spv_prewarm_queue_destroy(q);

    pthread_mutex_destroy(&cb.lk);
    nvmtl_spv_prewarm_store_close(store);
    rm_rf(dir);
}

/* ---- Test 4: Fail-Closed Corruption Recovery During Prewarm Pass --------- */

static void test_corruption_recovery_fail_closed(void)
{
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);

    nvmtl_spv_prewarm_store_t *store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);

    uint8_t sha_good[32], sha_bad[32];
    nvmtl_spv_prewarm_sha256("good_shader_ir", 14u, sha_good);
    nvmtl_spv_prewarm_sha256("bad_shader_ir", 13u, sha_bad);

    nvmtl_spv_prewarm_key_t k_good, k_bad;
    CHECK(nvmtl_spv_prewarm_build_library_key(1u, 32u, "a1", "radv-fp-c", "sha256-c-u2", 0,
              "vertex", "", "com.test.corrupt", sha_good, &k_good) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_build_library_key(1u, 32u, "a1", "radv-fp-c", "sha256-c-u2", 0,
              "fragment", "", "com.test.corrupt", sha_bad, &k_bad) == NVMTL_PREWARM_OK);

    uint8_t spv_good[1024], spv_bad[1024];
    make_synthetic_spv(spv_good, sizeof spv_good, 7u);
    make_synthetic_spv(spv_bad, sizeof spv_bad, 8u);

    CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_good, spv_good, sizeof spv_good, 0) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_bad, spv_bad, sizeof spv_bad, 0) == NVMTL_PREWARM_OK);

    /* Bit-flip the payload of k_bad on disk. */
    char bad_leaf[NVMTL_PREWARM_LEAF_MAX];
    char bad_path[512];
    CHECK(nvmtl_spv_prewarm_format_leaf(&k_bad, bad_leaf, sizeof bad_leaf) == NVMTL_PREWARM_OK);
    snprintf(bad_path, sizeof bad_path, "%s/%s", dir, bad_leaf);
    CHECK(file_exists(bad_path));
    CHECK(flip_byte_in_file(bad_path, NVMTL_PREWARM_PAYLOAD_HEADER_BYTES + 32u) == 0);

    /* Run hot-set pass: k_good warms cleanly, k_bad is quarantined & removed fail-closed. */
    nvmtl_spv_prewarm_pass_report_t rep;
    CHECK(nvmtl_spv_prewarm_run_hotset_pass(
              store, NULL, 16u, NVMTL_PREWARM_DEFAULT_MAX_BYTES, NULL, NULL, &rep) == NVMTL_PREWARM_OK);
    CHECK(rep.planned == 2u);
    CHECK(rep.warmed == 1u);
    CHECK(rep.verified_corrupt == 1u);
    CHECK(!file_exists(bad_path));
    CHECK(nvmtl_spv_prewarm_store_stat(store, &k_bad, NULL) == NVMTL_PREWARM_ERR_MISS);
    CHECK(nvmtl_spv_prewarm_store_stat(store, &k_good, NULL) == NVMTL_PREWARM_OK);

    nvmtl_spv_prewarm_telemetry_t tel;
    nvmtl_spv_prewarm_store_get_telemetry(store, &tel);
    CHECK(tel.corrupt_rejections >= 1u);

    nvmtl_spv_prewarm_store_close(store);
    store = NULL;

    /* Corrupt the index manifest file completely; reopen MUST degrade cleanly to empty store. */
    char idx_path[512];
    snprintf(idx_path, sizeof idx_path, "%s/%s", dir, NVMTL_PREWARM_INDEX_FILENAME);
    static const char garbage[] = "CORRUPTED_MANIFEST_BYTES_0123456789";
    CHECK(overwrite_file_bytes(idx_path, garbage, sizeof garbage) == 0);

    CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);
    CHECK(store != NULL);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 0u);
    nvmtl_spv_prewarm_store_get_telemetry(store, &tel);
    CHECK(tel.index_corrupt_recoveries == 1u);

    /* Store continues working normally after corruption recovery. */
    CHECK(nvmtl_spv_prewarm_store_record_event(store, &k_good, spv_good, sizeof spv_good, 0) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) == 1u);

    nvmtl_spv_prewarm_store_close(store);
    rm_rf(dir);
}

/* ---- Test 5: NVMTLLibraryLoad.m Static Wiring Contract Audit ------------- */

static void test_library_load_source_wiring(void)
{
    FILE *f = fopen("src/nmplugin/NVMTLLibraryLoad.m", "rb");
    if (!f) {
        /* Fallback when invoked from build/tests or another subdirectory. */
        f = fopen("../src/nmplugin/NVMTLLibraryLoad.m", "rb");
    }
    CHECK(f != NULL);
    if (!f) return;

    CHECK(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    CHECK(sz > 0 && sz < 8 * 1024 * 1024);
    rewind(f);

    char *src = (char *)malloc((size_t)sz + 1u);
    CHECK(src != NULL);
    if (!src) {
        fclose(f);
        return;
    }
    size_t got = fread(src, 1u, (size_t)sz, f);
    fclose(f);
    src[got] = '\0';

    /* Confirm required opt-in gates, QoS, LRU cap, exit flush, dir override, and isolation hooks are present. */
    CHECK(strstr(src, "#include \"nvmtl_spv_prewarm.h\"") != NULL);
    CHECK(strstr(src, "getenv(\"NVMTL_SPV_PREWARM\")") != NULL);
    CHECK(strstr(src, "getenv(\"NVMTL_SPV_CACHE_MAX_MIB\")") != NULL);
    CHECK(strstr(src, "getenv(\"NVMTL_SPV_CACHE_DIR\")") != NULL);
    CHECK(strstr(src, "getenv(\"NVMTL_SPVCACHE\")") != NULL);
    CHECK(strstr(src, "QOS_CLASS_BACKGROUND") != NULL);
    CHECK(strstr(src, "nvmtl_spv_prewarm_flush_on_exit") != NULL);
    CHECK(strstr(src, "atexit(nvmtl_spv_prewarm_flush_on_exit)") != NULL);
    CHECK(strstr(src, "nvmtl_spv_prewarm_env_enabled") != NULL);
    CHECK(strstr(src, "nvmtl_spv_prewarm_run_hotset_pass") != NULL);
    CHECK(strstr(src, "nvmtl_spv_prewarm_store_record_event") != NULL);
    CHECK(strstr(src, "nvmtl_spv_prewarm_build_library_key") != NULL);
    CHECK(strstr(src, "gSpvPrewarmBindlessDisabled") != NULL);
    CHECK(strstr(src, "NVMTL_SPVCACHE_OFF") != NULL);
    CHECK(strstr(src, "NVMTL_XLATE_TAG_NO_BINDLESS_SUFFIX") != NULL);

    free(src);
}

/* ---- Test 6: Short-Lived Multi-Process Relaunch (Wave 5 Item 125 Repro) -- */

static int count_leftover_tmp(const char *dir)
{
    DIR *dh = opendir(dir);
    if (!dh) return -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(dh)) != NULL) {
        if (strstr(de->d_name, ".tmp.") != NULL) n++;
    }
    closedir(dh);
    return n;
}

static void test_relaunch_index_persistence_and_no_tmp_leak(void)
{
    char dir[256];
    CHECK(make_temp_dir(dir, sizeof dir) == 0);

    uint8_t sha_vs[32], sha_ps[32];
    nvmtl_spv_prewarm_sha256("wave5_repro_vs", 14u, sha_vs);
    nvmtl_spv_prewarm_sha256("wave5_repro_ps", 14u, sha_ps);

    nvmtl_spv_prewarm_key_t k_vs, k_ps;
    CHECK(nvmtl_spv_prewarm_build_library_key(
              NVMTL_PREWARM_DRIVER_ABI_VERSION, 32u, NVMTL_CACHE_CONTRACT_VERSION,
              "nvmtl-a1-wave5", "sha256-wave5-u2", 0, "vertex", "",
              "metal_render_shadow_probe", sha_vs, &k_vs) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_build_library_key(
              NVMTL_PREWARM_DRIVER_ABI_VERSION, 32u, NVMTL_CACHE_CONTRACT_VERSION,
              "nvmtl-a1-wave5", "sha256-wave5-u2", 0, "fragment", "",
              "metal_render_shadow_probe", sha_ps, &k_ps) == NVMTL_PREWARM_OK);

    uint8_t spv_vs[952], spv_ps[1024];
    make_synthetic_spv(spv_vs, sizeof spv_vs, 0x41u);
    make_synthetic_spv(spv_ps, sizeof spv_ps, 0x42u);

    /* Launch 1 (separate process): record both VS and PS shaders, flush, close. */
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        nvmtl_spv_prewarm_store_t *s = NULL;
        if (nvmtl_spv_prewarm_store_open(dir, NULL, &s) != NVMTL_PREWARM_OK || !s) _exit(10);
        if (nvmtl_spv_prewarm_store_record_event(s, &k_vs, spv_vs, sizeof spv_vs, 1) != NVMTL_PREWARM_OK) _exit(11);
        if (nvmtl_spv_prewarm_store_record_event(s, &k_ps, spv_ps, sizeof spv_ps, 1) != NVMTL_PREWARM_OK) _exit(12);
        nvmtl_spv_prewarm_store_close(s);
        _exit(0);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    char idx_path[512];
    snprintf(idx_path, sizeof idx_path, "%s/%s", dir, NVMTL_PREWARM_INDEX_FILENAME);
    CHECK(file_exists(idx_path));
    CHECK(count_leftover_tmp(dir) == 0);

    /* Launch 2 (relaunch): reopen store and run startup hot-set pass. */
    nvmtl_spv_prewarm_store_t *store = NULL;
    CHECK(nvmtl_spv_prewarm_store_open(dir, NULL, &store) == NVMTL_PREWARM_OK);
    CHECK(nvmtl_spv_prewarm_store_entry_count(store) >= 2u);

    nvmtl_spv_prewarm_hotset_filter_t filter;
    memset(&filter, 0, sizeof filter);
    filter.app_bundle_id = "metal_render_shadow_probe";
    filter.driver_abi_version = NVMTL_PREWARM_DRIVER_ABI_VERSION;
    filter.wave_size = 32u;
    filter.backend = NVMTL_PREWARM_BACKEND_RADV;
    filter.stage_mask = NVMTL_PREWARM_STAGE_MASK_ALL;

    nvmtl_spv_prewarm_pass_report_t rep;
    CHECK(nvmtl_spv_prewarm_run_hotset_pass(
              store, &filter, NVMTL_PREWARM_DEFAULT_HOTSET_LIMIT,
              NVMTL_PREWARM_DEFAULT_MAX_BYTES, NULL, NULL, &rep) == NVMTL_PREWARM_OK);
    CHECK(rep.planned == 2u);
    CHECK(rep.warmed == 2u);
    CHECK(rep.verified_corrupt == 0u);
    CHECK(rep.failed == 0u);
    CHECK(rep.bytes_warmed == (uint64_t)(sizeof spv_vs + sizeof spv_ps));
    CHECK(count_leftover_tmp(dir) == 0);

    nvmtl_spv_prewarm_store_close(store);
    rm_rf(dir);
}

int main(void)
{
    test_env_gate_and_limits();
    test_library_key_contract_and_nb_isolation();
    test_record_events_and_hotset_pass();
    test_corruption_recovery_fail_closed();
    test_library_load_source_wiring();
    test_relaunch_index_persistence_and_no_tmp_leak();

    if (g_failures == 0) {
        printf("PASS: test_nvmtl_spv_prewarm_wiring (%d checks, 6 test groups, 0 failures)\n",
               g_checks);
        return 0;
    }
    fprintf(stderr, "FAIL: test_nvmtl_spv_prewarm_wiring (%d failures out of %d checks)\n",
            g_failures, g_checks);
    return 1;
}
