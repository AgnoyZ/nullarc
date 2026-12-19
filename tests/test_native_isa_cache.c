/*
 * Offline unit/integration tests for the standalone Native Metal GFX11 ISA
 * disk persistence cache and atomic prewarm engine (Item 183 / P7-1).
 *
 * CPU only: no Metal, no Vulkan, no IOKit, no device, no GPU submission.
 * All disk activity is confined to fresh mkdtemp directories that are removed
 * before the test exits. Every fixture is freshly authored synthetic data
 * (synthetic GFX11 dwords + synthetic metadata, no real shader binaries).
 *
 * Coverage:
 *   1. Deterministic SHA-256 key (known FIPS vector + sensitivity to every
 *      preimage field: ABI, stage, gfx_ip, wave_size, flags, IR hash, entry
 *      name, spec constants and compiler fingerprint).
 *   2. Compute (CS) + Graphics (VS/PS) round-trip store/load of exact ISA
 *      bytes, resource table, rsrc1..4, LDS/scratch, SPI_PS_INPUT_* and
 *      SGPR/VGPR metadata; independent CRC-32 verification of the on-disk
 *      NMIS entry.
 *   3. Bit-flip corruption in header and payload, truncation, trailing bytes,
 *      bad magic, format-version mismatch, ABI/GFX-IP/fingerprint mismatch,
 *      oversize ISA, and invalid GFX11 invariants (Wave64 while Wave32 is
 *      pinned, zero SPI_PS_INPUT_ENA for PS): all rejected via CRC-32 /
 *      validation, automatically unlinked, and counted in telemetry.
 *   4. Symlink attack rejected via O_NOFOLLOW (entry path, cache dir itself,
 *      and a pre-seeded temp-file symlink collision).
 *   5. Quota enforcement by bytes and by entry count with deterministic LRU
 *      eviction, plus oversize-entry refusal without leftovers.
 *   6. Stale .tmp.<pid>.<seq>.nmisa cleanup on startup and zero temp-file
 *      leftovers on every write/failure path.
 *   7. Atomic prewarm index round-trip (nmisa_prewarm_index.bin), top-N
 *      ordering, corrupt index recovery, missing-key pruning, corrupt-entry
 *      quarantine during prewarm, and prewarm_max_keys capping.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#if !defined(_POSIX_C_SOURCE) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#endif
#define _DARWIN_C_SOURCE 1

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nvmtl_native_isa_cache.h"

static int g_checks;
static int g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

/* ---- Independent Reference Helpers (bitwise CRC-32, LE pack) -------------- */

static void t_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t t_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint32_t t_ref_crc32(uint32_t crc, const uint8_t *data, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (unsigned b = 0; b < 8u; ++b) {
            if (crc & 1u) crc = (crc >> 1) ^ 0xEDB88320u;
            else crc >>= 1;
        }
    }
    return ~crc;
}

static void t_fill_bytes(uint8_t *buf, size_t len, uint8_t seed)
{
    for (size_t i = 0; i < len; ++i)
        buf[i] = (uint8_t)(seed + (uint8_t)(i * 13u));
}

static void t_make_isa(uint8_t *code, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; ++i)
        code[i] = (uint8_t)((seed >> ((i % 4u) * 8u)) ^ (uint8_t)(i * 5u + 3u));
    if (len >= 4u) {
        /* Synthetic s_endpgm terminator (0xBF810000 little-endian). */
        code[len - 4u] = 0x00u;
        code[len - 3u] = 0x00u;
        code[len - 2u] = 0x81u;
        code[len - 1u] = 0xBFu;
    }
}

static int t_make_temp_dir(char *out, size_t cap)
{
    const char *base = getenv("TMPDIR");
    if (!base || !base[0]) base = "/tmp";
    size_t bl = strlen(base);
    while (bl > 1u && base[bl - 1u] == '/') --bl;
    char tmpl[512];
    const int n = snprintf(tmpl, sizeof tmpl, "%.*s/nmisa_XXXXXX",
                           (int)bl, base);
    if (n <= 0 || (size_t)n >= sizeof tmpl) return -1;
    if (!mkdtemp(tmpl)) return -1;
    if (strlen(tmpl) + 1u > cap) {
        (void)rmdir(tmpl);
        return -1;
    }
    memcpy(out, tmpl, strlen(tmpl) + 1u);
    return 0;
}

static void t_remove_tree(const char *dir)
{
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                continue;
            char path[1024];
            const int n = snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
            if (n <= 0 || (size_t)n >= sizeof path) continue;
            struct stat st;
            if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) (void)rmdir(path);
            else (void)unlink(path);
        }
        closedir(d);
    }
    (void)rmdir(dir);
}

static int t_write_file(const char *path, const uint8_t *data, size_t len)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    size_t off = 0;
    int ok = 1;
    while (off < len) {
        const ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = 0;
            break;
        }
        if (n == 0) { ok = 0; break; }
        off += (size_t)n;
    }
    if (close(fd) != 0) ok = 0;
    return ok ? 0 : -1;
}

static uint8_t *t_read_file_alloc(const char *path, size_t *out_len)
{
    *out_len = 0;
    const int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return NULL;
    }
    const size_t sz = (size_t)st.st_size;
    uint8_t *buf = malloc(sz > 0 ? sz : 1u);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t off = 0;
    while (off < sz) {
        const ssize_t n = read(fd, buf + off, sz - off);
        if (n <= 0) {
            free(buf);
            close(fd);
            return NULL;
        }
        off += (size_t)n;
    }
    close(fd);
    *out_len = sz;
    return buf;
}

static int t_path_exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static int t_build_entry_path(const char *dir,
                              const nvmtl_isa_cache_key_t *key,
                              char *out, size_t cap)
{
    char hex[NVMTL_ISA_ENTRY_HEX_LEN + 1u];
    nvmtl_isa_cache_key_to_hex(key, hex);
    const int n = snprintf(out, cap, "%s/%s%s", dir, hex, NVMTL_ISA_ENTRY_EXT);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

static int t_build_index_path(const char *dir, char *out, size_t cap)
{
    const int n = snprintf(out, cap, "%s/%s", dir,
                           NVMTL_ISA_PREWARM_INDEX_FILENAME);
    return n > 0 && (size_t)n < cap ? 0 : -1;
}

static int t_count_matching(const char *dir, const char *prefix,
                            const char *suffix, uint64_t *out_bytes)
{
    DIR *d = opendir(dir);
    if (!d) return -1;
    int count = 0;
    uint64_t bytes = 0;
    const size_t pl = strlen(prefix);
    const size_t sl = strlen(suffix);
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        const size_t nl = strlen(name);
        if (nl < pl + sl) continue;
        if (strncmp(name, prefix, pl) != 0) continue;
        if (strcmp(name + nl - sl, suffix) != 0) continue;
        char path[1024];
        const int n = snprintf(path, sizeof path, "%s/%s", dir, name);
        if (n <= 0 || (size_t)n >= sizeof path) continue;
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (!S_ISREG(st.st_mode)) continue;
        count++;
        if (st.st_size > 0) bytes += (uint64_t)st.st_size;
    }
    closedir(d);
    if (out_bytes) *out_bytes = bytes;
    return count;
}

/* ---- Synthetic Metadata Fixtures ----------------------------------------- */

static nvmtl_isa_entry_meta_t t_make_compute_meta(const char *name)
{
    nvmtl_isa_entry_meta_t m;
    memset(&m, 0, sizeof m);
    m.air_nir_abi_version = NVMTL_ISA_ABI_COMPUTE_V1;
    m.stage = NVMTL_ISA_STAGE_CS;
    m.gfx_ip = NVMTL_ISA_GFX_IP_GFX1103;
    m.wave_size = 32u;
    m.flags = 0u;
    (void)snprintf(m.entry_name, sizeof m.entry_name, "%s", name);
    memset(m.input_ir_sha256, 0x11, sizeof m.input_ir_sha256);
    memset(m.spec_constants_sha256, 0x22, sizeof m.spec_constants_sha256);
    memset(m.compiler_build_fingerprint, 0x33, sizeof m.compiler_build_fingerprint);
    m.rsrc1 = 0x00C002C4u;
    m.rsrc2 = 0x00000090u;
    m.rsrc3 = 0x00000000u;
    m.rsrc4 = 0x00000000u;
    m.lds_bytes = 1024u;
    m.scratch_bytes = 0u;
    m.spi_ps_input_ena = 0u;
    m.spi_ps_input_addr = 0u;
    m.num_sgprs = 14u;
    m.num_vgprs = 8u;
    return m;
}

static nvmtl_isa_entry_meta_t t_make_vs_meta(const char *name)
{
    nvmtl_isa_entry_meta_t m = t_make_compute_meta(name);
    m.air_nir_abi_version = NVMTL_ISA_ABI_GRAPHICS_V2;
    m.stage = NVMTL_ISA_STAGE_VS;
    m.flags = 4u;
    memset(m.input_ir_sha256, 0x44, sizeof m.input_ir_sha256);
    memset(m.spec_constants_sha256, 0x55, sizeof m.spec_constants_sha256);
    memset(m.compiler_build_fingerprint, 0x66, sizeof m.compiler_build_fingerprint);
    m.rsrc1 = 0x000300C4u;
    m.rsrc2 = 0x00000000u;
    m.rsrc3 = 0x00000000u;
    m.rsrc4 = 0x00000001u;
    m.lds_bytes = 0u;
    m.scratch_bytes = 256u;
    m.spi_ps_input_ena = 0u;
    m.spi_ps_input_addr = 0u;
    m.num_sgprs = 8u;
    m.num_vgprs = 5u;
    return m;
}

static nvmtl_isa_entry_meta_t t_make_ps_meta(const char *name)
{
    nvmtl_isa_entry_meta_t m = t_make_compute_meta(name);
    m.air_nir_abi_version = NVMTL_ISA_ABI_GRAPHICS_V2;
    m.stage = NVMTL_ISA_STAGE_PS;
    m.flags = 8u;
    memset(m.input_ir_sha256, 0x77, sizeof m.input_ir_sha256);
    memset(m.spec_constants_sha256, 0x88, sizeof m.spec_constants_sha256);
    memset(m.compiler_build_fingerprint, 0x99, sizeof m.compiler_build_fingerprint);
    m.rsrc1 = 0x000001C4u;
    m.rsrc2 = 0x0000000Au;
    m.rsrc3 = 0x00000000u;
    m.rsrc4 = 0x00000002u;
    m.lds_bytes = 0u;
    m.scratch_bytes = 0u;
    m.spi_ps_input_ena = 0x00000003u;
    m.spi_ps_input_addr = 0x00000003u;
    m.num_sgprs = 4u;
    m.num_vgprs = 6u;
    return m;
}

/* Clear program fields so only key-preimage fields remain (realistic lookup). */
static nvmtl_isa_entry_meta_t t_key_only(const nvmtl_isa_entry_meta_t *m)
{
    nvmtl_isa_entry_meta_t e = *m;
    e.rsrc1 = 0u;
    e.rsrc2 = 0u;
    e.rsrc3 = 0u;
    e.rsrc4 = 0u;
    e.lds_bytes = 0u;
    e.scratch_bytes = 0u;
    e.spi_ps_input_ena = 0u;
    e.spi_ps_input_addr = 0u;
    e.num_sgprs = 0u;
    e.num_vgprs = 0u;
    e.code_size = 0u;
    e.resource_table_size = 0u;
    return e;
}

static void t_recompute_header_crc(uint8_t *buf)
{
    memset(buf + 304u, 0, 4u);
    const uint32_t hcrc = t_ref_crc32(0, buf, NVMTL_ISA_ENTRY_HEADER_BYTES);
    t_put_le32(buf + 304u, hcrc);
}

/* ---- Test 1: Key Determinism & Sensitivity ------------------------------- */

static void test_key_determinism_and_sensitivity(void)
{
    CHECK(t_ref_crc32(0, (const uint8_t *)"123456789", 9) == 0xCBF43926u);

    nvmtl_isa_entry_meta_t base = t_make_compute_meta("synthetic_vecadd_main");
    nvmtl_isa_cache_key_t k1;
    nvmtl_isa_cache_key_t k2;
    memset(&k1, 0, sizeof k1);
    memset(&k2, 0, sizeof k2);
    CHECK(nvmtl_isa_cache_compute_key(&base, &k1) == NVMTL_ISA_OK);
    CHECK(nvmtl_isa_cache_compute_key(&base, &k2) == NVMTL_ISA_OK);
    CHECK(memcmp(k1.bytes, k2.bytes, 32) == 0);

    char hex[NVMTL_ISA_ENTRY_HEX_LEN + 1u];
    nvmtl_isa_cache_key_to_hex(&k1, hex);
    CHECK(strlen(hex) == 64u);
    /* FIPS 180-4 SHA-256 vector over "NMIS-KEY-V1\0" + baseline preimage. */
    CHECK(strcmp(hex, "001b2ca0c5af672f9a9cfa877c81b787e44f7be6dcb87a311aec16f51fcbae72") == 0);

    /* Every preimage field must change the key. */
    nvmtl_isa_entry_meta_t v;
    nvmtl_isa_cache_key_t kv;

    v = base; v.air_nir_abi_version = NVMTL_ISA_ABI_GRAPHICS_V2;
    CHECK(nvmtl_isa_cache_compute_key(&v, &kv) == NVMTL_ISA_OK);
    CHECK(memcmp(kv.bytes, k1.bytes, 32) != 0);

    v = base; v.stage = NVMTL_ISA_STAGE_VS;
    CHECK(nvmtl_isa_cache_compute_key(&v, &kv) == NVMTL_ISA_OK);
    CHECK(memcmp(kv.bytes, k1.bytes, 32) != 0);

    v = base; v.gfx_ip = 0x00110002u;
    CHECK(nvmtl_isa_cache_compute_key(&v, &kv) == NVMTL_ISA_OK);
    CHECK(memcmp(kv.bytes, k1.bytes, 32) != 0);

    v = base; v.wave_size = 64u;
    CHECK(nvmtl_isa_cache_compute_key(&v, &kv) == NVMTL_ISA_OK);
    CHECK(memcmp(kv.bytes, k1.bytes, 32) != 0);

    v = base; v.flags = 1u;
    CHECK(nvmtl_isa_cache_compute_key(&v, &kv) == NVMTL_ISA_OK);
    CHECK(memcmp(kv.bytes, k1.bytes, 32) != 0);

    v = base; v.input_ir_sha256[0] ^= 0x01u;
    CHECK(nvmtl_isa_cache_compute_key(&v, &kv) == NVMTL_ISA_OK);
    CHECK(memcmp(kv.bytes, k1.bytes, 32) != 0);

    v = base; v.spec_constants_sha256[31] ^= 0x80u;
    CHECK(nvmtl_isa_cache_compute_key(&v, &kv) == NVMTL_ISA_OK);
    CHECK(memcmp(kv.bytes, k1.bytes, 32) != 0);

    v = base; v.compiler_build_fingerprint[0] ^= 0x01u;
    CHECK(nvmtl_isa_cache_compute_key(&v, &kv) == NVMTL_ISA_OK);
    CHECK(memcmp(kv.bytes, k1.bytes, 32) != 0);

    v = base;
    (void)snprintf(v.entry_name, sizeof v.entry_name, "synthetic_vecadd_other");
    CHECK(nvmtl_isa_cache_compute_key(&v, &kv) == NVMTL_ISA_OK);
    CHECK(memcmp(kv.bytes, k1.bytes, 32) != 0);

    /* Graphics VS and PS keys are distinct from each other and from compute. */
    nvmtl_isa_entry_meta_t mvs = t_make_vs_meta("synthetic_ngg_vs");
    nvmtl_isa_entry_meta_t mps = t_make_ps_meta("synthetic_ps_mrt0");
    nvmtl_isa_cache_key_t kvs, kps;
    CHECK(nvmtl_isa_cache_compute_key(&mvs, &kvs) == NVMTL_ISA_OK);
    CHECK(nvmtl_isa_cache_compute_key(&mps, &kps) == NVMTL_ISA_OK);
    CHECK(memcmp(kvs.bytes, k1.bytes, 32) != 0);
    CHECK(memcmp(kps.bytes, k1.bytes, 32) != 0);
    CHECK(memcmp(kvs.bytes, kps.bytes, 32) != 0);

    /* Invalid args: NULL pointers and unterminated entry name. */
    CHECK(nvmtl_isa_cache_compute_key(NULL, &kv) == NVMTL_ISA_ERR_ARG);
    CHECK(nvmtl_isa_cache_compute_key(&base, NULL) == NVMTL_ISA_ERR_ARG);
    v = base;
    memset(v.entry_name, 'A', sizeof v.entry_name);
    CHECK(nvmtl_isa_cache_compute_key(&v, &kv) == NVMTL_ISA_ERR_ARG);

    CHECK(strcmp(nvmtl_isa_status_name(NVMTL_ISA_OK), "ok") == 0);
    CHECK(strcmp(nvmtl_isa_status_name(NVMTL_ISA_ERR_CORRUPT), "corrupt entry") == 0);
    CHECK(nvmtl_isa_status_name(NVMTL_ISA_ERR_MISS) != NULL);
}

/* ---- Test 2: Compute + Graphics (VS/PS) Round-Trip ----------------------- */

static void test_roundtrip_compute_and_graphics(void)
{
    char dir[512];
    CHECK(t_make_temp_dir(dir, sizeof dir) == 0);

    nvmtl_isa_cache_config_t cfg;
    nvmtl_isa_cache_config_init(&cfg, dir);
    cfg.fsync_writes = 0u;

    nvmtl_isa_cache_t *cache = NULL;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    CHECK(cache != NULL);
    if (!cache) { t_remove_tree(dir); return; }

    uint8_t cs_code[64];
    uint8_t cs_res[32];
    t_make_isa(cs_code, sizeof cs_code, 0xA1B2C3D4u);
    t_fill_bytes(cs_res, sizeof cs_res, 0x41u);
    nvmtl_isa_entry_meta_t mcs = t_make_compute_meta("synthetic_vecadd_main");

    uint8_t vs_code[96];
    uint8_t vs_res[48];
    t_make_isa(vs_code, sizeof vs_code, 0x10203040u);
    t_fill_bytes(vs_res, sizeof vs_res, 0x52u);
    nvmtl_isa_entry_meta_t mvs = t_make_vs_meta("synthetic_ngg_vs");

    uint8_t ps_code[128];
    uint8_t ps_res[24];
    t_make_isa(ps_code, sizeof ps_code, 0x55667788u);
    t_fill_bytes(ps_res, sizeof ps_res, 0x63u);
    nvmtl_isa_entry_meta_t mps = t_make_ps_meta("synthetic_ps_mrt0");

    CHECK(nvmtl_isa_cache_store(cache, &mcs, cs_code, sizeof cs_code,
                                cs_res, sizeof cs_res) == NVMTL_ISA_OK);
    CHECK(nvmtl_isa_cache_store(cache, &mvs, vs_code, sizeof vs_code,
                                vs_res, sizeof vs_res) == NVMTL_ISA_OK);
    CHECK(nvmtl_isa_cache_store(cache, &mps, ps_code, sizeof ps_code,
                                ps_res, sizeof ps_res) == NVMTL_ISA_OK);

    /* Resource-table-free entry (NULL resource_table, 0 bytes) round-trips. */
    uint8_t cs2_code[32];
    t_make_isa(cs2_code, sizeof cs2_code, 0x0F0E0D0Cu);
    nvmtl_isa_entry_meta_t mcs2 = t_make_compute_meta("synthetic_no_rsrc");
    CHECK(nvmtl_isa_cache_store(cache, &mcs2, cs2_code, sizeof cs2_code,
                                NULL, 0u) == NVMTL_ISA_OK);

    nvmtl_isa_cache_stats_t stats;
    nvmtl_isa_cache_get_stats(cache, &stats);
    CHECK(stats.stores == 4u);

    /* Verify on-disk file bytes + independent CRC-32 for the compute entry. */
    nvmtl_isa_cache_key_t kcs;
    CHECK(nvmtl_isa_cache_compute_key(&mcs, &kcs) == NVMTL_ISA_OK);
    char cs_path[1024];
    CHECK(t_build_entry_path(dir, &kcs, cs_path, sizeof cs_path) == 0);
    size_t raw_len = 0;
    uint8_t *raw = t_read_file_alloc(cs_path, &raw_len);
    CHECK(raw != NULL);
    if (raw) {
        CHECK(raw_len == NVMTL_ISA_ENTRY_HEADER_BYTES + sizeof cs_code + sizeof cs_res);
        CHECK(memcmp(raw, "NMIS", 4) == 0);
        CHECK(t_get_le32(raw + 4u) == NVMTL_ISA_ENTRY_FORMAT_VERSION);
        CHECK(t_get_le32(raw + 8u) == NVMTL_ISA_ENTRY_HEADER_BYTES);
        CHECK(memcmp(raw + 16u, kcs.bytes, 32) == 0);
        CHECK(t_get_le32(raw + 64u) == mcs.rsrc1);
        CHECK(t_get_le32(raw + 68u) == mcs.rsrc2);
        CHECK(t_get_le32(raw + 72u) == mcs.rsrc3);
        CHECK(t_get_le32(raw + 76u) == mcs.rsrc4);
        CHECK(t_get_le32(raw + 80u) == mcs.lds_bytes);
        CHECK(t_get_le32(raw + 84u) == mcs.scratch_bytes);
        CHECK(t_get_le32(raw + 104u) == (uint32_t)sizeof cs_code);
        CHECK(t_get_le32(raw + 108u) == (uint32_t)sizeof cs_res);
        uint8_t hcopy[NVMTL_ISA_ENTRY_HEADER_BYTES];
        memcpy(hcopy, raw, sizeof hcopy);
        const uint32_t stored_hcrc = t_get_le32(hcopy + 304u);
        memset(hcopy + 304u, 0, 4u);
        CHECK(t_ref_crc32(0, hcopy, sizeof hcopy) == stored_hcrc);
        const uint32_t stored_pcrc = t_get_le32(raw + 308u);
        uint32_t calc_pcrc = t_ref_crc32(0, cs_code, sizeof cs_code);
        calc_pcrc = t_ref_crc32(calc_pcrc, cs_res, sizeof cs_res);
        CHECK(calc_pcrc == stored_pcrc);
        CHECK(memcmp(raw + NVMTL_ISA_ENTRY_HEADER_BYTES, cs_code, sizeof cs_code) == 0);
        CHECK(memcmp(raw + NVMTL_ISA_ENTRY_HEADER_BYTES + sizeof cs_code,
                     cs_res, sizeof cs_res) == 0);
        free(raw);
    }

    /* Load with key-only expected meta (program fields zeroed). */
    nvmtl_isa_entry_meta_t key_only = t_key_only(&mcs);
    nvmtl_isa_entry_meta_t out_meta;
    uint8_t *out_code = NULL;
    uint8_t *out_res = NULL;
    size_t out_code_sz = 0;
    size_t out_res_sz = 0;
    CHECK(nvmtl_isa_cache_load(cache, &key_only, &out_meta,
                               &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_OK);
    CHECK(out_code_sz == sizeof cs_code);
    CHECK(out_res_sz == sizeof cs_res);
    CHECK(out_code && memcmp(out_code, cs_code, sizeof cs_code) == 0);
    CHECK(out_res && memcmp(out_res, cs_res, sizeof cs_res) == 0);
    CHECK(out_meta.air_nir_abi_version == mcs.air_nir_abi_version);
    CHECK(out_meta.stage == mcs.stage);
    CHECK(out_meta.gfx_ip == mcs.gfx_ip);
    CHECK(out_meta.wave_size == mcs.wave_size);
    CHECK(out_meta.flags == mcs.flags);
    CHECK(strcmp(out_meta.entry_name, mcs.entry_name) == 0);
    CHECK(memcmp(out_meta.input_ir_sha256, mcs.input_ir_sha256, 32) == 0);
    CHECK(memcmp(out_meta.spec_constants_sha256, mcs.spec_constants_sha256, 32) == 0);
    CHECK(memcmp(out_meta.compiler_build_fingerprint, mcs.compiler_build_fingerprint, 32) == 0);
    CHECK(out_meta.rsrc1 == mcs.rsrc1);
    CHECK(out_meta.rsrc2 == mcs.rsrc2);
    CHECK(out_meta.rsrc3 == mcs.rsrc3);
    CHECK(out_meta.rsrc4 == mcs.rsrc4);
    CHECK(out_meta.lds_bytes == mcs.lds_bytes);
    CHECK(out_meta.scratch_bytes == mcs.scratch_bytes);
    CHECK(out_meta.spi_ps_input_ena == mcs.spi_ps_input_ena);
    CHECK(out_meta.spi_ps_input_addr == mcs.spi_ps_input_addr);
    CHECK(out_meta.num_sgprs == mcs.num_sgprs);
    CHECK(out_meta.num_vgprs == mcs.num_vgprs);
    CHECK(out_meta.code_size == sizeof cs_code);
    CHECK(out_meta.resource_table_size == sizeof cs_res);
    nvmtl_isa_cache_free_buffers(out_code, out_res);

    /* VS round-trip. */
    key_only = t_key_only(&mvs);
    memset(&out_meta, 0, sizeof out_meta);
    out_code = NULL; out_res = NULL; out_code_sz = 0; out_res_sz = 0;
    CHECK(nvmtl_isa_cache_load(cache, &key_only, &out_meta,
                               &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_OK);
    CHECK(out_code_sz == sizeof vs_code);
    CHECK(out_res_sz == sizeof vs_res);
    CHECK(out_code && memcmp(out_code, vs_code, sizeof vs_code) == 0);
    CHECK(out_res && memcmp(out_res, vs_res, sizeof vs_res) == 0);
    CHECK(out_meta.stage == NVMTL_ISA_STAGE_VS);
    CHECK(out_meta.rsrc1 == mvs.rsrc1);
    CHECK(out_meta.rsrc2 == mvs.rsrc2);
    CHECK(out_meta.rsrc3 == mvs.rsrc3);
    CHECK(out_meta.rsrc4 == mvs.rsrc4);
    CHECK(out_meta.scratch_bytes == mvs.scratch_bytes);
    CHECK(out_meta.num_sgprs == mvs.num_sgprs);
    CHECK(out_meta.num_vgprs == mvs.num_vgprs);
    nvmtl_isa_cache_free_buffers(out_code, out_res);

    /* PS round-trip, including SPI_PS_INPUT_ENA / SPI_PS_INPUT_ADDR. */
    key_only = t_key_only(&mps);
    memset(&out_meta, 0, sizeof out_meta);
    out_code = NULL; out_res = NULL; out_code_sz = 0; out_res_sz = 0;
    CHECK(nvmtl_isa_cache_load(cache, &key_only, &out_meta,
                               &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_OK);
    CHECK(out_code_sz == sizeof ps_code);
    CHECK(out_res_sz == sizeof ps_res);
    CHECK(out_code && memcmp(out_code, ps_code, sizeof ps_code) == 0);
    CHECK(out_res && memcmp(out_res, ps_res, sizeof ps_res) == 0);
    CHECK(out_meta.stage == NVMTL_ISA_STAGE_PS);
    CHECK(out_meta.rsrc1 == mps.rsrc1);
    CHECK(out_meta.rsrc2 == mps.rsrc2);
    CHECK(out_meta.rsrc3 == mps.rsrc3);
    CHECK(out_meta.rsrc4 == mps.rsrc4);
    CHECK(out_meta.spi_ps_input_ena == mps.spi_ps_input_ena);
    CHECK(out_meta.spi_ps_input_addr == mps.spi_ps_input_addr);
    CHECK(out_meta.spi_ps_input_ena != 0u);
    nvmtl_isa_cache_free_buffers(out_code, out_res);

    /* Entry with zero-byte resource table. */
    key_only = t_key_only(&mcs2);
    memset(&out_meta, 0, sizeof out_meta);
    out_code = NULL; out_res = NULL; out_code_sz = 0; out_res_sz = 0;
    CHECK(nvmtl_isa_cache_load(cache, &key_only, &out_meta,
                               &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_OK);
    CHECK(out_code_sz == sizeof cs2_code);
    CHECK(out_res_sz == 0u);
    CHECK(out_res == NULL);
    CHECK(out_code && memcmp(out_code, cs2_code, sizeof cs2_code) == 0);
    CHECK(out_meta.resource_table_size == 0u);
    nvmtl_isa_cache_free_buffers(out_code, out_res);

    /* Missing entry is a clean miss. */
    nvmtl_isa_entry_meta_t mmiss = t_make_compute_meta("synthetic_not_stored");
    memset(&out_meta, 0, sizeof out_meta);
    out_code = NULL; out_res = NULL; out_code_sz = 0; out_res_sz = 0;
    CHECK(nvmtl_isa_cache_load(cache, &mmiss, &out_meta,
                               &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_ERR_MISS);
    CHECK(out_code == NULL && out_res == NULL);

    nvmtl_isa_cache_get_stats(cache, &stats);
    CHECK(stats.lookups == 5u);
    CHECK(stats.hits == 4u);
    CHECK(stats.misses == 1u);
    CHECK(stats.corrupt_rejects == 0u);
    CHECK(stats.version_mismatches == 0u);

    nvmtl_isa_cache_close(cache);
    t_remove_tree(dir);
}

/* ---- Test 3: Corruption, Version Mismatch, Oversize & Invariants --------- */

static void test_corruption_and_validation(void)
{
    char dir[512];
    CHECK(t_make_temp_dir(dir, sizeof dir) == 0);

    nvmtl_isa_cache_config_t cfg;
    nvmtl_isa_cache_config_init(&cfg, dir);
    cfg.fsync_writes = 0u;

    nvmtl_isa_cache_t *cache = NULL;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    if (!cache) { t_remove_tree(dir); return; }

    uint8_t code[64];
    uint8_t res[32];
    t_make_isa(code, sizeof code, 0xDEADBEEFu);
    t_fill_bytes(res, sizeof res, 0x71u);
    nvmtl_isa_entry_meta_t m = t_make_compute_meta("synthetic_corrupt_cs");
    nvmtl_isa_cache_key_t key;
    CHECK(nvmtl_isa_cache_compute_key(&m, &key) == NVMTL_ISA_OK);
    char path[1024];
    CHECK(t_build_entry_path(dir, &key, path, sizeof path) == 0);

    nvmtl_isa_entry_meta_t out_meta;
    uint8_t *out_code = NULL;
    uint8_t *out_res = NULL;
    size_t out_code_sz = 0;
    size_t out_res_sz = 0;

    /* 3a. Bit-flip in header (rsrc1 byte) without CRC repair. */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    size_t rlen = 0;
    uint8_t *raw = t_read_file_alloc(path, &rlen);
    CHECK(raw != NULL && rlen == NVMTL_ISA_ENTRY_HEADER_BYTES + sizeof code + sizeof res);
    if (raw) {
        raw[64] ^= 0x01u;
        CHECK(t_write_file(path, raw, rlen) == 0);
        nvmtl_isa_cache_stats_t before, after;
        nvmtl_isa_cache_get_stats(cache, &before);
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_CORRUPT);
        nvmtl_isa_cache_get_stats(cache, &after);
        CHECK(after.corrupt_rejects == before.corrupt_rejects + 1u);
        CHECK(!t_path_exists(path));
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_MISS);
        free(raw);
    }

    /* 3b. Bit-flip in payload ISA bytes. */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    raw = t_read_file_alloc(path, &rlen);
    CHECK(raw != NULL);
    if (raw) {
        raw[NVMTL_ISA_ENTRY_HEADER_BYTES + 8u] ^= 0x80u;
        CHECK(t_write_file(path, raw, rlen) == 0);
        nvmtl_isa_cache_stats_t before, after;
        nvmtl_isa_cache_get_stats(cache, &before);
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_CORRUPT);
        nvmtl_isa_cache_get_stats(cache, &after);
        CHECK(after.corrupt_rejects == before.corrupt_rejects + 1u);
        CHECK(!t_path_exists(path));
        free(raw);
    }

    /* 3c. Bit-flip in payload resource table bytes. */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    raw = t_read_file_alloc(path, &rlen);
    CHECK(raw != NULL);
    if (raw) {
        raw[rlen - 1u] ^= 0x04u;
        CHECK(t_write_file(path, raw, rlen) == 0);
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_CORRUPT);
        CHECK(!t_path_exists(path));
        free(raw);
    }

    /* 3d. Truncated file and trailing garbage. */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    raw = t_read_file_alloc(path, &rlen);
    CHECK(raw != NULL);
    if (raw) {
        CHECK(t_write_file(path, raw, rlen - 1u) == 0);
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_CORRUPT);
        CHECK(!t_path_exists(path));
        /* Truncated below header size. */
        CHECK(t_write_file(path, raw, 100u) == 0);
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_CORRUPT);
        CHECK(!t_path_exists(path));
        /* Trailing garbage byte. */
        uint8_t *big = malloc(rlen + 1u);
        CHECK(big != NULL);
        if (big) {
            memcpy(big, raw, rlen);
            big[rlen] = 0xAAu;
            CHECK(t_write_file(path, big, rlen + 1u) == 0);
            CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                       &out_res, &out_res_sz) == NVMTL_ISA_ERR_CORRUPT);
            CHECK(!t_path_exists(path));
            free(big);
        }
        /* Bad magic with valid CRC is still rejected. */
        raw[0] = 'X';
        t_recompute_header_crc(raw);
        CHECK(t_write_file(path, raw, rlen) == 0);
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_CORRUPT);
        CHECK(!t_path_exists(path));
        free(raw);
    }

    /* 3e. Format version mismatch (valid header CRC, version 2). */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    raw = t_read_file_alloc(path, &rlen);
    CHECK(raw != NULL);
    if (raw) {
        t_put_le32(raw + 4u, 2u);
        t_recompute_header_crc(raw);
        CHECK(t_write_file(path, raw, rlen) == 0);
        nvmtl_isa_cache_stats_t before, after;
        nvmtl_isa_cache_get_stats(cache, &before);
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_VERSION);
        nvmtl_isa_cache_get_stats(cache, &after);
        CHECK(after.version_mismatches == before.version_mismatches + 1u);
        CHECK(after.corrupt_rejects == before.corrupt_rejects + 1u);
        CHECK(!t_path_exists(path));
        free(raw);
    }

    /* 3f. ABI version, GFX IP and compiler fingerprint mismatches. */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    raw = t_read_file_alloc(path, &rlen);
    CHECK(raw != NULL);
    if (raw) {
        raw[176] ^= 0xFFu; /* compiler_build_fingerprint[0] */
        nvmtl_isa_entry_meta_t forged = m;
        forged.compiler_build_fingerprint[0] ^= 0xFFu;
        nvmtl_isa_cache_key_t forged_key;
        CHECK(nvmtl_isa_cache_compute_key(&forged, &forged_key) == NVMTL_ISA_OK);
        memcpy(raw + 16u, forged_key.bytes, 32);
        t_recompute_header_crc(raw);
        CHECK(t_write_file(path, raw, rlen) == 0); /* placed at original key path */
        nvmtl_isa_cache_stats_t before, after;
        nvmtl_isa_cache_get_stats(cache, &before);
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_VERSION);
        nvmtl_isa_cache_get_stats(cache, &after);
        CHECK(after.version_mismatches == before.version_mismatches + 1u);
        CHECK(!t_path_exists(path));
        free(raw);
    }

    /* ABI version mismatch (header claims graphics ABI v2 at compute v1 path). */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    raw = t_read_file_alloc(path, &rlen);
    CHECK(raw != NULL);
    if (raw) {
        t_put_le32(raw + 48u, NVMTL_ISA_ABI_GRAPHICS_V2);
        nvmtl_isa_entry_meta_t forged = m;
        forged.air_nir_abi_version = NVMTL_ISA_ABI_GRAPHICS_V2;
        nvmtl_isa_cache_key_t forged_key;
        CHECK(nvmtl_isa_cache_compute_key(&forged, &forged_key) == NVMTL_ISA_OK);
        memcpy(raw + 16u, forged_key.bytes, 32);
        t_recompute_header_crc(raw);
        CHECK(t_write_file(path, raw, rlen) == 0);
        nvmtl_isa_cache_stats_t before, after;
        nvmtl_isa_cache_get_stats(cache, &before);
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_VERSION);
        nvmtl_isa_cache_get_stats(cache, &after);
        CHECK(after.version_mismatches == before.version_mismatches + 1u);
        CHECK(!t_path_exists(path));
        free(raw);
    }

    /* GFX IP mismatch (header claims another gfx_ip at GFX1103 path). */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    raw = t_read_file_alloc(path, &rlen);
    CHECK(raw != NULL);
    if (raw) {
        t_put_le32(raw + 56u, 0x00110002u);
        nvmtl_isa_entry_meta_t forged = m;
        forged.gfx_ip = 0x00110002u;
        nvmtl_isa_cache_key_t forged_key;
        CHECK(nvmtl_isa_cache_compute_key(&forged, &forged_key) == NVMTL_ISA_OK);
        memcpy(raw + 16u, forged_key.bytes, 32);
        t_recompute_header_crc(raw);
        CHECK(t_write_file(path, raw, rlen) == 0);
        nvmtl_isa_cache_stats_t before, after;
        nvmtl_isa_cache_get_stats(cache, &before);
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_VERSION);
        nvmtl_isa_cache_get_stats(cache, &after);
        CHECK(after.version_mismatches == before.version_mismatches + 1u);
        CHECK(!t_path_exists(path));
        free(raw);
    }

    /* 3g. Absurd ISA size (> 16 MiB) in a valid-CRC header. */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    raw = t_read_file_alloc(path, &rlen);
    CHECK(raw != NULL);
    if (raw) {
        t_put_le32(raw + 104u, NVMTL_ISA_MAX_CODE_BYTES + 4u);
        t_recompute_header_crc(raw);
        CHECK(t_write_file(path, raw, rlen) == 0);
        nvmtl_isa_cache_stats_t before, after;
        nvmtl_isa_cache_get_stats(cache, &before);
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_OVERSIZE);
        nvmtl_isa_cache_get_stats(cache, &after);
        CHECK(after.corrupt_rejects == before.corrupt_rejects + 1u);
        CHECK(!t_path_exists(path));
        free(raw);
    }

    /* 3h. Wave64 while Wave32 is pinned: rejected on read and store. */
    nvmtl_isa_entry_meta_t m64 = m;
    m64.wave_size = 64u;
    CHECK(nvmtl_isa_cache_store(cache, &m64, code, sizeof code, res, sizeof res) ==
          NVMTL_ISA_ERR_INVARIANT);
    nvmtl_isa_cache_key_t k64;
    CHECK(nvmtl_isa_cache_compute_key(&m64, &k64) == NVMTL_ISA_OK);
    char path64[1024];
    CHECK(t_build_entry_path(dir, &k64, path64, sizeof path64) == 0);
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    raw = t_read_file_alloc(path, &rlen);
    CHECK(raw != NULL);
    if (raw) {
        t_put_le32(raw + 60u, 64u);
        memcpy(raw + 16u, k64.bytes, 32);
        t_recompute_header_crc(raw);
        CHECK(t_write_file(path64, raw, rlen) == 0);
        nvmtl_isa_cache_stats_t before, after;
        nvmtl_isa_cache_get_stats(cache, &before);
        CHECK(nvmtl_isa_cache_load(cache, &m64, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_INVARIANT);
        nvmtl_isa_cache_get_stats(cache, &after);
        CHECK(after.corrupt_rejects == before.corrupt_rejects + 1u);
        CHECK(!t_path_exists(path64));
        free(raw);
    }
    /* With require_wave32 disabled, a Wave64 entry is accepted. */
    cfg.require_wave32 = 0u;
    nvmtl_isa_cache_t *cache64 = NULL;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache64) == NVMTL_ISA_OK);
    if (cache64) {
        CHECK(nvmtl_isa_cache_store(cache64, &m64, code, sizeof code, res, sizeof res) ==
              NVMTL_ISA_OK);
        memset(&out_meta, 0, sizeof out_meta);
        CHECK(nvmtl_isa_cache_load(cache64, &m64, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_OK);
        CHECK(out_meta.wave_size == 64u);
        nvmtl_isa_cache_free_buffers(out_code, out_res);
        out_code = NULL; out_res = NULL;
        nvmtl_isa_cache_close(cache64);
    }

    /* 3i. Invalid SPI_PS_INPUT_ENA (zero) for a PS entry. */
    uint8_t ps_code[64];
    t_make_isa(ps_code, sizeof ps_code, 0x1234ABCDu);
    nvmtl_isa_entry_meta_t mps = t_make_ps_meta("synthetic_ps_bad_ena");
    nvmtl_isa_entry_meta_t mps_bad = mps;
    mps_bad.spi_ps_input_ena = 0u;
    CHECK(nvmtl_isa_cache_store(cache, &mps_bad, ps_code, sizeof ps_code,
                                NULL, 0u) == NVMTL_ISA_ERR_INVARIANT);
    CHECK(nvmtl_isa_cache_store(cache, &mps, ps_code, sizeof ps_code,
                                NULL, 0u) == NVMTL_ISA_OK);
    nvmtl_isa_cache_key_t kps;
    CHECK(nvmtl_isa_cache_compute_key(&mps, &kps) == NVMTL_ISA_OK);
    char ps_path[1024];
    CHECK(t_build_entry_path(dir, &kps, ps_path, sizeof ps_path) == 0);
    raw = t_read_file_alloc(ps_path, &rlen);
    CHECK(raw != NULL);
    if (raw) {
        t_put_le32(raw + 88u, 0u); /* zero spi_ps_input_ena */
        t_recompute_header_crc(raw);
        CHECK(t_write_file(ps_path, raw, rlen) == 0);
        nvmtl_isa_cache_stats_t before, after;
        nvmtl_isa_cache_get_stats(cache, &before);
        CHECK(nvmtl_isa_cache_load(cache, &mps_bad, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_INVARIANT);
        nvmtl_isa_cache_get_stats(cache, &after);
        CHECK(after.corrupt_rejects == before.corrupt_rejects + 1u);
        CHECK(!t_path_exists(ps_path));
        free(raw);
    }

    /* 3j. Other store-side invariant rejections leave no files behind. */
    nvmtl_isa_entry_meta_t bad = m;
    bad.air_nir_abi_version = NVMTL_ISA_ABI_COMPUTE_V1;
    bad.stage = NVMTL_ISA_STAGE_PS; /* compute v1 cannot own PS */
    CHECK(nvmtl_isa_cache_store(cache, &bad, code, sizeof code, res, sizeof res) ==
          NVMTL_ISA_ERR_INVARIANT);
    bad = m;
    bad.lds_bytes = NVMTL_ISA_MAX_LDS_BYTES + 1u;
    CHECK(nvmtl_isa_cache_store(cache, &bad, code, sizeof code, res, sizeof res) ==
          NVMTL_ISA_ERR_INVARIANT);
    bad = m;
    bad.num_vgprs = NVMTL_ISA_MAX_VGPRS + 1u;
    CHECK(nvmtl_isa_cache_store(cache, &bad, code, sizeof code, res, sizeof res) ==
          NVMTL_ISA_ERR_INVARIANT);
    bad = m;
    bad.num_sgprs = NVMTL_ISA_MAX_SGPRS + 1u;
    CHECK(nvmtl_isa_cache_store(cache, &bad, code, sizeof code, res, sizeof res) ==
          NVMTL_ISA_ERR_INVARIANT);
    bad = m;
    bad.gfx_ip = 0u;
    CHECK(nvmtl_isa_cache_store(cache, &bad, code, sizeof code, res, sizeof res) ==
          NVMTL_ISA_ERR_INVARIANT);
    /* Unaligned/zero code size. */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, 63u, res, sizeof res) ==
          NVMTL_ISA_ERR_INVARIANT);
    CHECK(nvmtl_isa_cache_store(cache, &m, code, 0u, res, sizeof res) ==
          NVMTL_ISA_ERR_ARG);
    /* Absurd code size passed directly. */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, (size_t)NVMTL_ISA_MAX_CODE_BYTES + 4u,
                                res, sizeof res) == NVMTL_ISA_ERR_OVERSIZE);
    /* Invalid cache_dir symlink handling is covered in test_symlink_attack. */
    uint64_t dir_bytes = 0;
    const int nmisa_files = t_count_matching(dir, "", ".nmisa", &dir_bytes);
    /* Only the two valid entries (Wave32 baseline + Wave64 toggle entry). */
    CHECK(nmisa_files == 2);
    CHECK(t_count_matching(dir, ".tmp.", ".nmisa", NULL) == 0);

    nvmtl_isa_cache_close(cache);
    t_remove_tree(dir);
}

/* ---- Test 4: Symlink Attack Rejection (O_NOFOLLOW) ----------------------- */

static void test_symlink_attack(void)
{
    char dir[512];
    char target_dir[512];
    CHECK(t_make_temp_dir(dir, sizeof dir) == 0);
    CHECK(t_make_temp_dir(target_dir, sizeof target_dir) == 0);

    char target_path[1024];
    CHECK(snprintf(target_path, sizeof target_path, "%s/outside_target.bin",
                   target_dir) > 0);
    const uint8_t secret[32] = {
        0x53, 0x59, 0x4D, 0x4C, 0x49, 0x4E, 0x4B, 0x5F,
        0x54, 0x41, 0x52, 0x47, 0x45, 0x54, 0x5F, 0x44,
        0x41, 0x54, 0x41, 0x00, 0x11, 0x22, 0x33, 0x44,
        0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC
    };
    CHECK(t_write_file(target_path, secret, sizeof secret) == 0);

    /* Symlinked cache directory itself is refused. */
    char link_dir[1024];
    CHECK(snprintf(link_dir, sizeof link_dir, "%s/../nmisa_dirlink_%ld",
                   dir, (long)getpid()) > 0);
    (void)unlink(link_dir);
    CHECK(symlink(dir, link_dir) == 0);
    nvmtl_isa_cache_config_t bad_cfg;
    nvmtl_isa_cache_config_init(&bad_cfg, link_dir);
    nvmtl_isa_cache_t *bad_cache = NULL;
    CHECK(nvmtl_isa_cache_open(&bad_cfg, &bad_cache) == NVMTL_ISA_ERR_SYMLINK);
    CHECK(bad_cache == NULL);
    (void)unlink(link_dir);

    nvmtl_isa_cache_config_t cfg;
    nvmtl_isa_cache_config_init(&cfg, dir);
    cfg.fsync_writes = 0u;
    nvmtl_isa_cache_t *cache = NULL;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    if (!cache) {
        t_remove_tree(dir);
        t_remove_tree(target_dir);
        return;
    }

    uint8_t code[64];
    t_make_isa(code, sizeof code, 0xCAFEBABEu);
    nvmtl_isa_entry_meta_t m = t_make_compute_meta("synthetic_symlink_cs");
    nvmtl_isa_cache_key_t key;
    CHECK(nvmtl_isa_cache_compute_key(&m, &key) == NVMTL_ISA_OK);
    char entry_path[1024];
    CHECK(t_build_entry_path(dir, &key, entry_path, sizeof entry_path) == 0);

    /* Entry path is a symlink to an outside target: O_NOFOLLOW rejects it. */
    CHECK(symlink(target_path, entry_path) == 0);
    struct stat lst;
    CHECK(lstat(entry_path, &lst) == 0 && S_ISLNK(lst.st_mode));

    nvmtl_isa_entry_meta_t out_meta;
    uint8_t *out_code = NULL;
    uint8_t *out_res = NULL;
    size_t out_code_sz = 0;
    size_t out_res_sz = 0;
    nvmtl_isa_cache_stats_t before, after;
    nvmtl_isa_cache_get_stats(cache, &before);
    CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_ERR_SYMLINK);
    nvmtl_isa_cache_get_stats(cache, &after);
    CHECK(after.corrupt_rejects == before.corrupt_rejects + 1u);
    CHECK(out_code == NULL && out_res == NULL);

    /* Target outside the cache dir must be untouched. */
    size_t tlen = 0;
    uint8_t *tbuf = t_read_file_alloc(target_path, &tlen);
    CHECK(tbuf != NULL && tlen == sizeof secret &&
          memcmp(tbuf, secret, sizeof secret) == 0);
    free(tbuf);

    /* Pre-seed the first temp filename as a symlink to the target: the atomic
     * O_EXCL|O_NOFOLLOW open must refuse to follow it and retry cleanly. */
    char tmp_symlink[1024];
    CHECK(snprintf(tmp_symlink, sizeof tmp_symlink, "%s/.tmp.%ld.1.nmisa",
                   dir, (long)getpid()) > 0);
    (void)unlink(tmp_symlink);
    CHECK(symlink(target_path, tmp_symlink) == 0);

    /* Storing replaces the final-path symlink atomically without following it. */
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, NULL, 0u) == NVMTL_ISA_OK);
    CHECK(lstat(entry_path, &lst) == 0 && S_ISREG(lst.st_mode));

    /* Outside target still untouched (neither load nor temp nor rename wrote). */
    tlen = 0;
    tbuf = t_read_file_alloc(target_path, &tlen);
    CHECK(tbuf != NULL && tlen == sizeof secret &&
          memcmp(tbuf, secret, sizeof secret) == 0);
    free(tbuf);

    /* The pre-seeded symlink still exists and was not followed or deleted. */
    CHECK(lstat(tmp_symlink, &lst) == 0 && S_ISLNK(lst.st_mode));

    /* Now the regular entry loads cleanly. */
    CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_OK);
    CHECK(out_code_sz == sizeof code);
    CHECK(out_code && memcmp(out_code, code, sizeof code) == 0);
    nvmtl_isa_cache_free_buffers(out_code, out_res);

    nvmtl_isa_cache_close(cache);
    t_remove_tree(dir);
    t_remove_tree(target_dir);
}

/* ---- Test 5: Quota & LRU Eviction ---------------------------------------- */

static void test_quota_lru_eviction(void)
{
    char dir[512];
    CHECK(t_make_temp_dir(dir, sizeof dir) == 0);

    uint8_t code[64];
    uint8_t res[32];
    t_make_isa(code, sizeof code, 0x0BADF00Du);
    t_fill_bytes(res, sizeof res, 0x21u);
    const uint64_t entry_size = NVMTL_ISA_ENTRY_HEADER_BYTES + sizeof code + sizeof res;

    nvmtl_isa_cache_config_t cfg;
    nvmtl_isa_cache_config_init(&cfg, dir);
    cfg.fsync_writes = 0u;
    cfg.max_bytes = entry_size * 3u;
    cfg.max_entries = 32u;

    nvmtl_isa_cache_t *cache = NULL;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    if (!cache) { t_remove_tree(dir); return; }

    nvmtl_isa_entry_meta_t mA = t_make_compute_meta("lru_entry_A");
    nvmtl_isa_entry_meta_t mB = t_make_compute_meta("lru_entry_B");
    nvmtl_isa_entry_meta_t mC = t_make_compute_meta("lru_entry_C");
    nvmtl_isa_entry_meta_t mD = t_make_compute_meta("lru_entry_D");

    CHECK(nvmtl_isa_cache_store(cache, &mA, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    CHECK(nvmtl_isa_cache_store(cache, &mB, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    CHECK(nvmtl_isa_cache_store(cache, &mC, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    nvmtl_isa_cache_stats_t stats;
    nvmtl_isa_cache_get_stats(cache, &stats);
    CHECK(stats.evictions == 0u);

    /* Touch A so B becomes the least recently used entry. */
    nvmtl_isa_entry_meta_t out_meta;
    uint8_t *out_code = NULL;
    uint8_t *out_res = NULL;
    size_t out_code_sz = 0;
    size_t out_res_sz = 0;
    CHECK(nvmtl_isa_cache_load(cache, &mA, &out_meta, &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_OK);
    nvmtl_isa_cache_free_buffers(out_code, out_res);
    out_code = NULL; out_res = NULL;

    /* Storing D must evict B (LRU), keeping A, C, D. */
    CHECK(nvmtl_isa_cache_store(cache, &mD, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
    nvmtl_isa_cache_get_stats(cache, &stats);
    CHECK(stats.evictions == 1u);

    uint64_t dir_bytes = 0;
    CHECK(t_count_matching(dir, "", ".nmisa", &dir_bytes) == 3);
    CHECK(dir_bytes <= cfg.max_bytes);

    CHECK(nvmtl_isa_cache_load(cache, &mB, &out_meta, &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_ERR_MISS);
    CHECK(nvmtl_isa_cache_load(cache, &mA, &out_meta, &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_OK);
    nvmtl_isa_cache_free_buffers(out_code, out_res); out_code = NULL; out_res = NULL;
    CHECK(nvmtl_isa_cache_load(cache, &mC, &out_meta, &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_OK);
    nvmtl_isa_cache_free_buffers(out_code, out_res); out_code = NULL; out_res = NULL;
    CHECK(nvmtl_isa_cache_load(cache, &mD, &out_meta, &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_OK);
    nvmtl_isa_cache_free_buffers(out_code, out_res); out_code = NULL; out_res = NULL;
    nvmtl_isa_cache_close(cache);

    /* Entry-count quota: max_entries = 2 evicts the oldest. */
    char dir2[512];
    CHECK(t_make_temp_dir(dir2, sizeof dir2) == 0);
    nvmtl_isa_cache_config_init(&cfg, dir2);
    cfg.fsync_writes = 0u;
    cfg.max_bytes = 1024u * 1024u;
    cfg.max_entries = 2u;
    cache = NULL;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    if (cache) {
        CHECK(nvmtl_isa_cache_store(cache, &mA, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
        CHECK(nvmtl_isa_cache_store(cache, &mB, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
        CHECK(nvmtl_isa_cache_store(cache, &mC, code, sizeof code, res, sizeof res) == NVMTL_ISA_OK);
        nvmtl_isa_cache_get_stats(cache, &stats);
        CHECK(stats.evictions == 1u);
        CHECK(t_count_matching(dir2, "", ".nmisa", NULL) == 2);
        CHECK(nvmtl_isa_cache_load(cache, &mA, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_ERR_MISS);
        CHECK(nvmtl_isa_cache_load(cache, &mB, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_OK);
        nvmtl_isa_cache_free_buffers(out_code, out_res); out_code = NULL; out_res = NULL;
        CHECK(nvmtl_isa_cache_load(cache, &mC, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_OK);
        nvmtl_isa_cache_free_buffers(out_code, out_res); out_code = NULL; out_res = NULL;
        nvmtl_isa_cache_close(cache);
    }
    t_remove_tree(dir2);

    /* A single entry larger than max_bytes is refused with no leftovers. */
    char dir3[512];
    CHECK(t_make_temp_dir(dir3, sizeof dir3) == 0);
    nvmtl_isa_cache_config_init(&cfg, dir3);
    cfg.fsync_writes = 0u;
    cfg.max_bytes = 200u;
    cache = NULL;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    if (cache) {
        CHECK(nvmtl_isa_cache_store(cache, &mA, code, sizeof code, res, sizeof res) ==
              NVMTL_ISA_ERR_QUOTA);
        CHECK(t_count_matching(dir3, "", ".nmisa", NULL) == 0);
        CHECK(t_count_matching(dir3, ".tmp.", ".nmisa", NULL) == 0);
        nvmtl_isa_cache_get_stats(cache, &stats);
        CHECK(stats.stores == 0u);
        nvmtl_isa_cache_close(cache);
    }
    t_remove_tree(dir3);
    t_remove_tree(dir);
}

/* ---- Test 6: Stale .tmp Cleanup & Error-Path Leftovers ------------------- */

static void test_tmp_cleanup_and_error_paths(void)
{
    char dir[512];
    CHECK(t_make_temp_dir(dir, sizeof dir) == 0);

    char tmp1[1024], tmp2[1024], tmp3[1024], keep[1024], sym_target[1024];
    CHECK(snprintf(tmp1, sizeof tmp1, "%s/.tmp.12345.1.nmisa", dir) > 0);
    CHECK(snprintf(tmp2, sizeof tmp2, "%s/.tmp.99999.42.nmisa", dir) > 0);
    CHECK(snprintf(tmp3, sizeof tmp3, "%s/.tmp.777.1.nmisa", dir) > 0);
    CHECK(snprintf(keep, sizeof keep, "%s/not_a_tmp_file.txt", dir) > 0);
    CHECK(snprintf(sym_target, sizeof sym_target, "%s/keep_target.bin", dir) > 0);

    const uint8_t junk[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    CHECK(t_write_file(tmp1, junk, sizeof junk) == 0);
    CHECK(t_write_file(tmp2, junk, sizeof junk) == 0);
    CHECK(t_write_file(keep, junk, sizeof junk) == 0);
    CHECK(t_write_file(sym_target, junk, sizeof junk) == 0);
    CHECK(symlink(sym_target, tmp3) == 0); /* stale tmp symlink must not be followed */

    nvmtl_isa_cache_config_t cfg;
    nvmtl_isa_cache_config_init(&cfg, dir);
    cfg.fsync_writes = 0u;
    nvmtl_isa_cache_t *cache = NULL;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    if (!cache) { t_remove_tree(dir); return; }

    nvmtl_isa_cache_stats_t stats;
    nvmtl_isa_cache_get_stats(cache, &stats);
    CHECK(stats.tmp_cleaned == 2u);
    CHECK(!t_path_exists(tmp1));
    CHECK(!t_path_exists(tmp2));
    CHECK(t_path_exists(keep));
    CHECK(t_path_exists(sym_target));
    struct stat st;
    CHECK(lstat(tmp3, &st) == 0 && S_ISLNK(st.st_mode));

    /* Normal store leaves zero temp files. */
    uint8_t code[64];
    t_make_isa(code, sizeof code, 0x77777777u);
    nvmtl_isa_entry_meta_t m = t_make_compute_meta("synthetic_tmp_clean");
    CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, NULL, 0u) == NVMTL_ISA_OK);
    CHECK(t_count_matching(dir, ".tmp.", ".nmisa", NULL) == 0);
    CHECK(lstat(tmp3, &st) == 0 && S_ISLNK(st.st_mode));

    /* Failure path: final path is a directory -> rename fails, temp unlinked. */
    nvmtl_isa_entry_meta_t mdir = t_make_compute_meta("synthetic_dir_collision");
    nvmtl_isa_cache_key_t kdir;
    CHECK(nvmtl_isa_cache_compute_key(&mdir, &kdir) == NVMTL_ISA_OK);
    char collided_path[1024];
    CHECK(t_build_entry_path(dir, &kdir, collided_path, sizeof collided_path) == 0);
    CHECK(mkdir(collided_path, 0700) == 0);
    CHECK(nvmtl_isa_cache_store(cache, &mdir, code, sizeof code, NULL, 0u) == NVMTL_ISA_ERR_IO);
    /* The failed write's temp was unlinked; the pre-seeded symlink still exists. */
    CHECK(t_count_matching(dir, ".tmp.", ".nmisa", NULL) == 0);
    CHECK(lstat(tmp3, &st) == 0 && S_ISLNK(st.st_mode));
    CHECK(t_path_exists(collided_path));

    nvmtl_isa_cache_close(cache);
    t_remove_tree(dir);
}

/* ---- Test 7: Atomic Prewarm Index Round-Trip & Recovery ------------------ */

typedef struct {
    int count;
    nvmtl_isa_cache_key_t keys[8];
    nvmtl_isa_entry_meta_t metas[8];
    uint8_t code[8][64];
    size_t code_size[8];
    uint8_t res[8][48];
    size_t res_size[8];
} prewarm_capture_t;

static void prewarm_capture_cb(const nvmtl_isa_cache_key_t *key,
                               const nvmtl_isa_entry_meta_t *meta,
                               const uint8_t *code, size_t code_size,
                               const uint8_t *resource_table,
                               size_t resource_table_size,
                               void *user_ctx)
{
    prewarm_capture_t *cap = (prewarm_capture_t *)user_ctx;
    if (!cap || cap->count >= 8) return;
    const int i = cap->count++;
    cap->keys[i] = *key;
    cap->metas[i] = *meta;
    cap->code_size[i] = code_size;
    cap->res_size[i] = resource_table_size;
    if (code && code_size <= sizeof cap->code[0])
        memcpy(cap->code[i], code, code_size);
    if (resource_table && resource_table_size <= sizeof cap->res[0])
        memcpy(cap->res[i], resource_table, resource_table_size);
}

static void test_prewarm_index_roundtrip_and_recovery(void)
{
    char dir[512];
    CHECK(t_make_temp_dir(dir, sizeof dir) == 0);

    uint8_t codes[3][64];
    uint8_t ress[3][48];
    for (int i = 0; i < 3; ++i) {
        t_make_isa(codes[i], sizeof codes[i], 0x1000u + (uint32_t)i * 0x111u);
        t_fill_bytes(ress[i], (size_t)(16 + i * 8), (uint8_t)(0x30 + i));
    }
    const size_t res_sizes[3] = {16u, 24u, 32u};
    nvmtl_isa_entry_meta_t ms[3];
    ms[0] = t_make_compute_meta("prewarm_kernel_0");
    ms[1] = t_make_vs_meta("prewarm_kernel_1");
    ms[2] = t_make_ps_meta("prewarm_kernel_2");
    nvmtl_isa_cache_key_t keys[3];
    for (int i = 0; i < 3; ++i)
        CHECK(nvmtl_isa_cache_compute_key(&ms[i], &keys[i]) == NVMTL_ISA_OK);

    nvmtl_isa_cache_config_t cfg;
    nvmtl_isa_cache_config_init(&cfg, dir);
    cfg.fsync_writes = 0u;
    cfg.prewarm_max_keys = 8u;

    nvmtl_isa_cache_t *cache = NULL;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    if (!cache) { t_remove_tree(dir); return; }

    for (int i = 0; i < 3; ++i) {
        CHECK(nvmtl_isa_cache_store(cache, &ms[i], codes[i], sizeof codes[i],
                                    ress[i], res_sizes[i]) == NVMTL_ISA_OK);
    }

    nvmtl_isa_entry_meta_t out_meta;
    uint8_t *out_code = NULL;
    uint8_t *out_res = NULL;
    size_t out_code_sz = 0;
    size_t out_res_sz = 0;
    /* Touch kernel 0 then kernel 2 -> recency order: 2, 0, 1. */
    CHECK(nvmtl_isa_cache_load(cache, &ms[0], &out_meta, &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_OK);
    nvmtl_isa_cache_free_buffers(out_code, out_res); out_code = NULL; out_res = NULL;
    CHECK(nvmtl_isa_cache_load(cache, &ms[2], &out_meta, &out_code, &out_code_sz,
                               &out_res, &out_res_sz) == NVMTL_ISA_OK);
    nvmtl_isa_cache_free_buffers(out_code, out_res); out_code = NULL; out_res = NULL;

    /* Cold startup simulation: close and reopen. */
    nvmtl_isa_cache_close(cache);
    cache = NULL;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    CHECK(cache != NULL);
    if (!cache) { t_remove_tree(dir); return; }

    /* Verify raw index file layout and independent CRC-32. */
    char idx_path[1024];
    CHECK(t_build_index_path(dir, idx_path, sizeof idx_path) == 0);
    size_t idx_len = 0;
    uint8_t *idx_raw = t_read_file_alloc(idx_path, &idx_len);
    CHECK(idx_raw != NULL);
    if (idx_raw) {
        CHECK(idx_len == NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES + 3u * NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES);
        CHECK(memcmp(idx_raw, "NMIX", 4) == 0);
        CHECK(t_get_le32(idx_raw + 4u) == NVMTL_ISA_PREWARM_INDEX_VERSION);
        CHECK(t_get_le32(idx_raw + 8u) == 3u);
        uint8_t hcopy[NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES];
        memcpy(hcopy, idx_raw, sizeof hcopy);
        const uint32_t stored_hcrc = t_get_le32(hcopy + 28u);
        memset(hcopy + 28u, 0, 4u);
        CHECK(t_ref_crc32(0, hcopy, sizeof hcopy) == stored_hcrc);
        const uint32_t stored_rcrc = t_get_le32(idx_raw + 24u);
        CHECK(t_ref_crc32(0, idx_raw + NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES,
                          3u * NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES) == stored_rcrc);
        /* Record order: most recent first -> 2, 0, 1. */
        const int order[3] = {2, 0, 1};
        for (int i = 0; i < 3; ++i) {
            const uint8_t *rec = idx_raw + NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES +
                                 (size_t)i * NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES;
            CHECK(memcmp(rec, keys[order[i]].bytes, 32) == 0);
        }
        free(idx_raw);
    }

    prewarm_capture_t cap;
    memset(&cap, 0, sizeof cap);
    nvmtl_isa_prewarm_report_t rep;
    memset(&rep, 0, sizeof rep);
    CHECK(nvmtl_isa_cache_prewarm(cache, 0u, prewarm_capture_cb, &cap, &rep) == NVMTL_ISA_OK);
    CHECK(rep.planned == 3u);
    CHECK(rep.loaded == 3u);
    CHECK(rep.missing == 0u);
    CHECK(rep.rejected == 0u);
    uint64_t expected_bytes = 0;
    for (int i = 0; i < 3; ++i) expected_bytes += sizeof codes[i] + res_sizes[i];
    CHECK(rep.bytes_loaded == expected_bytes);
    CHECK(cap.count == 3);

    const int order[3] = {2, 0, 1};
    for (int i = 0; i < 3 && i < cap.count; ++i) {
        const int k = order[i];
        CHECK(memcmp(cap.keys[i].bytes, keys[k].bytes, 32) == 0);
        CHECK(cap.code_size[i] == sizeof codes[k]);
        CHECK(cap.res_size[i] == res_sizes[k]);
        CHECK(memcmp(cap.code[i], codes[k], sizeof codes[k]) == 0);
        CHECK(memcmp(cap.res[i], ress[k], res_sizes[k]) == 0);
        CHECK(cap.metas[i].rsrc1 == ms[k].rsrc1);
        CHECK(cap.metas[i].rsrc2 == ms[k].rsrc2);
        CHECK(cap.metas[i].rsrc3 == ms[k].rsrc3);
        CHECK(cap.metas[i].rsrc4 == ms[k].rsrc4);
        CHECK(cap.metas[i].spi_ps_input_ena == ms[k].spi_ps_input_ena);
        CHECK(cap.metas[i].spi_ps_input_addr == ms[k].spi_ps_input_addr);
        CHECK(cap.metas[i].lds_bytes == ms[k].lds_bytes);
        CHECK(cap.metas[i].scratch_bytes == ms[k].scratch_bytes);
        CHECK(strcmp(cap.metas[i].entry_name, ms[k].entry_name) == 0);
    }
    nvmtl_isa_cache_stats_t stats;
    nvmtl_isa_cache_get_stats(cache, &stats);
    CHECK(stats.prewarm_planned == 3u);
    CHECK(stats.prewarm_loaded == 3u);

    /* Corrupt the persisted index on disk -> open recovers via slot seeding. */
    nvmtl_isa_cache_close(cache);
    cache = NULL;
    idx_len = 0;
    idx_raw = t_read_file_alloc(idx_path, &idx_len);
    CHECK(idx_raw != NULL && idx_len > NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES);
    if (idx_raw) {
        idx_raw[NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES + 4u] ^= 0x55u;
        CHECK(t_write_file(idx_path, idx_raw, idx_len) == 0);
        free(idx_raw);
    }

    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    CHECK(cache != NULL);
    if (!cache) { t_remove_tree(dir); return; }
    nvmtl_isa_cache_get_stats(cache, &stats);
    CHECK(stats.corrupt_rejects == 1u);
    CHECK(!t_path_exists(idx_path)); /* corrupt index quarantined */
    CHECK(nvmtl_isa_cache_flush_index(cache) == NVMTL_ISA_OK);
    CHECK(t_path_exists(idx_path));

    /* Delete one entry file -> prewarm reports it missing and prunes index. */
    char path1[1024];
    CHECK(t_build_entry_path(dir, &keys[1], path1, sizeof path1) == 0);
    CHECK(unlink(path1) == 0);

    memset(&cap, 0, sizeof cap);
    memset(&rep, 0, sizeof rep);
    CHECK(nvmtl_isa_cache_prewarm(cache, 0u, prewarm_capture_cb, &cap, &rep) == NVMTL_ISA_OK);
    CHECK(rep.planned == 3u);
    CHECK(rep.loaded == 2u);
    CHECK(rep.missing == 1u);
    CHECK(rep.rejected == 0u);
    CHECK(cap.count == 2);
    nvmtl_isa_cache_get_stats(cache, &stats);
    CHECK(stats.prewarm_loaded == 2u); /* fresh instance: 2 loaded, 1 missing */

    CHECK(nvmtl_isa_cache_flush_index(cache) == NVMTL_ISA_OK);
    idx_len = 0;
    idx_raw = t_read_file_alloc(idx_path, &idx_len);
    CHECK(idx_raw != NULL);
    if (idx_raw) {
        CHECK(idx_len == NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES + 2u * NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES);
        CHECK(t_get_le32(idx_raw + 8u) == 2u);
        free(idx_raw);
    }

    /* Corrupt one remaining entry -> prewarm quarantines it and prunes index. */
    char path0[1024];
    CHECK(t_build_entry_path(dir, &keys[0], path0, sizeof path0) == 0);
    size_t rlen = 0;
    uint8_t *raw0 = t_read_file_alloc(path0, &rlen);
    CHECK(raw0 != NULL);
    if (raw0) {
        raw0[NVMTL_ISA_ENTRY_HEADER_BYTES + 4u] ^= 0x40u;
        CHECK(t_write_file(path0, raw0, rlen) == 0);
        free(raw0);
    }
    memset(&cap, 0, sizeof cap);
    memset(&rep, 0, sizeof rep);
    CHECK(nvmtl_isa_cache_prewarm(cache, 0u, prewarm_capture_cb, &cap, &rep) == NVMTL_ISA_OK);
    CHECK(rep.planned == 2u);
    CHECK(rep.loaded == 1u);
    CHECK(rep.rejected == 1u);
    CHECK(rep.missing == 0u);
    CHECK(cap.count == 1);
    CHECK(!t_path_exists(path0));

    nvmtl_isa_cache_close(cache);
    cache = NULL;

    /* prewarm_max_keys caps the top-N planned prewarm set. */
    char dir2[512];
    CHECK(t_make_temp_dir(dir2, sizeof dir2) == 0);
    nvmtl_isa_cache_config_init(&cfg, dir2);
    cfg.fsync_writes = 0u;
    cfg.prewarm_max_keys = 2u;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    if (cache) {
        for (int i = 0; i < 3; ++i) {
            CHECK(nvmtl_isa_cache_store(cache, &ms[i], codes[i], sizeof codes[i],
                                        ress[i], res_sizes[i]) == NVMTL_ISA_OK);
        }
        memset(&cap, 0, sizeof cap);
        memset(&rep, 0, sizeof rep);
        CHECK(nvmtl_isa_cache_prewarm(cache, 0u, prewarm_capture_cb, &cap, &rep) == NVMTL_ISA_OK);
        CHECK(rep.planned == 2u);
        CHECK(rep.loaded == 2u);
        CHECK(cap.count == 2);
        /* Top-2 most recent stores are kernels 2 and 1. */
        CHECK(memcmp(cap.keys[0].bytes, keys[2].bytes, 32) == 0);
        CHECK(memcmp(cap.keys[1].bytes, keys[1].bytes, 32) == 0);
        nvmtl_isa_cache_close(cache);
    }
    t_remove_tree(dir2);
    t_remove_tree(dir);
}

/* ---- Test 8: fsync Path & Config Edge Cases ------------------------------ */

static void test_fsync_and_edges(void)
{
    char dir[512];
    CHECK(t_make_temp_dir(dir, sizeof dir) == 0);

    nvmtl_isa_cache_config_t cfg;
    nvmtl_isa_cache_config_init(&cfg, dir);
    CHECK(cfg.max_bytes == NVMTL_ISA_DEFAULT_MAX_BYTES);
    CHECK(cfg.max_entries == NVMTL_ISA_DEFAULT_MAX_ENTRIES);
    CHECK(cfg.require_wave32 == 1u);
    CHECK(cfg.fsync_writes == 1u);
    CHECK(cfg.prewarm_max_keys == NVMTL_ISA_DEFAULT_PREWARM_KEYS);
    cfg.fsync_writes = 1u;

    nvmtl_isa_cache_t *cache = NULL;
    CHECK(nvmtl_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    if (cache) {
        uint8_t code[32];
        t_make_isa(code, sizeof code, 0x13579BDFu);
        nvmtl_isa_entry_meta_t m = t_make_compute_meta("synthetic_fsync_cs");
        CHECK(nvmtl_isa_cache_store(cache, &m, code, sizeof code, NULL, 0u) == NVMTL_ISA_OK);
        nvmtl_isa_entry_meta_t out_meta;
        uint8_t *out_code = NULL;
        uint8_t *out_res = NULL;
        size_t out_code_sz = 0;
        size_t out_res_sz = 0;
        CHECK(nvmtl_isa_cache_load(cache, &m, &out_meta, &out_code, &out_code_sz,
                                   &out_res, &out_res_sz) == NVMTL_ISA_OK);
        CHECK(out_code_sz == sizeof code &&
              out_code && memcmp(out_code, code, sizeof code) == 0);
        nvmtl_isa_cache_free_buffers(out_code, out_res);
        CHECK(nvmtl_isa_cache_flush_index(cache) == NVMTL_ISA_OK);
        nvmtl_isa_cache_close(cache);
    }
    t_remove_tree(dir);

    /* Invalid configurations return ERR_ARG. */
    nvmtl_isa_cache_config_t bad;
    nvmtl_isa_cache_config_init(&bad, "");
    nvmtl_isa_cache_t *nc = NULL;
    CHECK(nvmtl_isa_cache_open(&bad, &nc) == NVMTL_ISA_ERR_ARG);
    nvmtl_isa_cache_config_init(&bad, "/nonexistent/nonexistent/nmisa_dir_test");
    bad.max_entries = NVMTL_ISA_MAX_ENTRIES + 1u;
    CHECK(nvmtl_isa_cache_open(&bad, &nc) == NVMTL_ISA_ERR_ARG);
    nvmtl_isa_cache_config_init(&bad, "/nonexistent/nonexistent/nmisa_dir_test");
    bad.prewarm_max_keys = NVMTL_ISA_PREWARM_MAX_KEYS + 1u;
    CHECK(nvmtl_isa_cache_open(&bad, &nc) == NVMTL_ISA_ERR_ARG);
    CHECK(nvmtl_isa_cache_open(NULL, &nc) == NVMTL_ISA_ERR_ARG);
    CHECK(nvmtl_isa_cache_load(NULL, NULL, NULL, NULL, NULL, NULL, NULL) == NVMTL_ISA_ERR_ARG);
    CHECK(nvmtl_isa_cache_store(NULL, NULL, NULL, 0, NULL, 0) == NVMTL_ISA_ERR_ARG);
    CHECK(nvmtl_isa_cache_prewarm(NULL, 0, NULL, NULL, NULL) == NVMTL_ISA_ERR_ARG);
    CHECK(nvmtl_isa_cache_flush_index(NULL) == NVMTL_ISA_ERR_ARG);
    nvmtl_isa_cache_stats_t stats;
    nvmtl_isa_cache_get_stats(NULL, &stats);
    CHECK(stats.lookups == 0u && stats.hits == 0u);
    nvmtl_isa_cache_free_buffers(NULL, NULL);
}

int main(void)
{
    test_key_determinism_and_sensitivity();
    test_roundtrip_compute_and_graphics();
    test_corruption_and_validation();
    test_symlink_attack();
    test_quota_lru_eviction();
    test_tmp_cleanup_and_error_paths();
    test_prewarm_index_roundtrip_and_recovery();
    test_fsync_and_edges();

    if (g_failures != 0) {
        fprintf(stderr, "test_native_isa_cache: FAILED (%d/%d checks failed)\n",
                g_failures, g_checks);
        return 1;
    }
    printf("test_native_isa_cache: OK (%d checks passed)\n", g_checks);
    return 0;
}
