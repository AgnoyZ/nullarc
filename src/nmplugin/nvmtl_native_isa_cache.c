/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_isa_cache.c - Standalone Native Metal GFX11 ISA disk persistence
 * cache and atomic prewarm engine.
 *
 * Pure C11, zero external library dependencies. Everything in this translation
 * unit is strictly offline: it never opens a Metal/Vulkan device, never
 * submits GPU work, and never touches anything outside the caller-provided
 * cache directory.
 */

#if !defined(_POSIX_C_SOURCE) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "nvmtl_native_isa_cache.h"
#include "nvmtl_file_safety.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ISA_PATH_MAX (NVMTL_ISA_CACHE_DIR_MAX + NVMTL_ISA_ENTRY_FILENAME_LEN + 32u)
#define ISA_TMP_PREFIX ".tmp."
#define ISA_TMP_SUFFIX ".nmisa"

/* ---- Little-Endian Serialization Helpers --------------------------------- */

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline void put_le64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8u; ++i)
        p[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
}

static inline uint64_t get_le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8u; ++i)
        v |= ((uint64_t)p[i]) << (8u * i);
    return v;
}

static inline uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

static inline void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static size_t isa_strnlen(const char *s, size_t max_len)
{
    size_t i = 0;
    if (!s) return 0;
    while (i < max_len && s[i] != '\0') ++i;
    return i;
}

/* ---- IEEE 802.3 CRC-32 (nibble table) ------------------------------------ */

static const uint32_t isa_crc32_nibble[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
};

static uint32_t isa_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        crc = (crc >> 4) ^ isa_crc32_nibble[crc & 0x0Fu];
        crc = (crc >> 4) ^ isa_crc32_nibble[crc & 0x0Fu];
    }
    return ~crc;
}

/* ---- FIPS 180-4 SHA-256 (self-contained) --------------------------------- */

typedef struct {
    uint32_t state[8];
    uint64_t total_bytes;
    uint8_t  block[64];
    size_t   block_len;
} isa_sha256_ctx_t;

static const uint32_t isa_sha256_k[64] = {
    0x428A2F98u, 0x71374491u, 0xB5C0FBCFu, 0xE9B5DBA5u,
    0x3956C25Bu, 0x59F111F1u, 0x923F82A4u, 0xAB1C5ED5u,
    0xD807AA98u, 0x12835B01u, 0x243185BEu, 0x550C7DC3u,
    0x72BE5D74u, 0x80DEB1FEu, 0x9BDC06A7u, 0xC19BF174u,
    0xE49B69C1u, 0xEFBE4786u, 0x0FC19DC6u, 0x240CA1CCu,
    0x2DE92C6Fu, 0x4A7484AAu, 0x5CB0A9DCu, 0x76F988DAu,
    0x983E5152u, 0xA831C66Du, 0xB00327C8u, 0xBF597FC7u,
    0xC6E00BF3u, 0xD5A79147u, 0x06CA6351u, 0x14292967u,
    0x27B70A85u, 0x2E1B2138u, 0x4D2C6DFCu, 0x53380D13u,
    0x650A7354u, 0x766A0ABBu, 0x81C2C92Eu, 0x92722C85u,
    0xA2BFE8A1u, 0xA81A664Bu, 0xC24B8B70u, 0xC76C51A3u,
    0xD192E819u, 0xD6990624u, 0xF40E3585u, 0x106AA070u,
    0x19A4C116u, 0x1E376C08u, 0x2748774Cu, 0x34B0BCB5u,
    0x391C0CB3u, 0x4ED8AA4Au, 0x5B9CCA4Fu, 0x682E6FF3u,
    0x748F82EEu, 0x78A5636Fu, 0x84C87814u, 0x8CC70208u,
    0x90BEFFFAu, 0xA4506CEBu, 0xBEF9A3F7u, 0xC67178F2u
};

static inline uint32_t isa_rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static void isa_sha256_transform(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[64];
    for (unsigned i = 0; i < 16u; ++i)
        w[i] = get_be32(block + 4u * i);
    for (unsigned i = 16u; i < 64u; ++i) {
        const uint32_t s0 = isa_rotr32(w[i - 15u], 7u) ^
                            isa_rotr32(w[i - 15u], 18u) ^
                            (w[i - 15u] >> 3);
        const uint32_t s1 = isa_rotr32(w[i - 2u], 17u) ^
                            isa_rotr32(w[i - 2u], 19u) ^
                            (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (unsigned i = 0; i < 64u; ++i) {
        const uint32_t s1 = isa_rotr32(e, 6u) ^ isa_rotr32(e, 11u) ^ isa_rotr32(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + s1 + ch + isa_sha256_k[i] + w[i];
        const uint32_t s0 = isa_rotr32(a, 2u) ^ isa_rotr32(a, 13u) ^ isa_rotr32(a, 22u);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

static void isa_sha256_init(isa_sha256_ctx_t *ctx)
{
    ctx->state[0] = 0x6A09E667u;
    ctx->state[1] = 0xBB67AE85u;
    ctx->state[2] = 0x3C6EF372u;
    ctx->state[3] = 0xA54FF53Au;
    ctx->state[4] = 0x510E527Fu;
    ctx->state[5] = 0x9B05688Cu;
    ctx->state[6] = 0x1F83D9ABu;
    ctx->state[7] = 0x5BE0CD19u;
    ctx->total_bytes = 0;
    ctx->block_len = 0;
}

static void isa_sha256_update(isa_sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    if (!data || len == 0) return;
    ctx->total_bytes += (uint64_t)len;
    size_t off = 0;
    if (ctx->block_len > 0) {
        size_t need = 64u - ctx->block_len;
        size_t take = len < need ? len : need;
        memcpy(ctx->block + ctx->block_len, data, take);
        ctx->block_len += take;
        off += take;
        if (ctx->block_len == 64u) {
            isa_sha256_transform(ctx->state, ctx->block);
            ctx->block_len = 0;
        }
    }
    while (off + 64u <= len) {
        isa_sha256_transform(ctx->state, data + off);
        off += 64u;
    }
    if (off < len) {
        ctx->block_len = len - off;
        memcpy(ctx->block, data + off, ctx->block_len);
    }
}

static void isa_sha256_final(isa_sha256_ctx_t *ctx, uint8_t out[32])
{
    const uint64_t bit_len = ctx->total_bytes * 8ULL;
    uint8_t pad[72];
    memset(pad, 0, sizeof pad);
    pad[0] = 0x80u;
    size_t pad_len = (ctx->block_len < 56u) ? (56u - ctx->block_len)
                                            : (120u - ctx->block_len);
    if (pad_len > sizeof pad) pad_len = sizeof pad;
    isa_sha256_update(ctx, pad, pad_len);

    uint8_t len_be[8];
    len_be[0] = (uint8_t)((bit_len >> 56) & 0xFFu);
    len_be[1] = (uint8_t)((bit_len >> 48) & 0xFFu);
    len_be[2] = (uint8_t)((bit_len >> 40) & 0xFFu);
    len_be[3] = (uint8_t)((bit_len >> 32) & 0xFFu);
    len_be[4] = (uint8_t)((bit_len >> 24) & 0xFFu);
    len_be[5] = (uint8_t)((bit_len >> 16) & 0xFFu);
    len_be[6] = (uint8_t)((bit_len >> 8) & 0xFFu);
    len_be[7] = (uint8_t)(bit_len & 0xFFu);
    isa_sha256_update(ctx, len_be, sizeof len_be);

    for (unsigned i = 0; i < 8u; ++i)
        put_be32(out + 4u * i, ctx->state[i]);
}

static void isa_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    isa_sha256_ctx_t ctx;
    isa_sha256_init(&ctx);
    isa_sha256_update(&ctx, data, len);
    isa_sha256_final(&ctx, out);
}

int nvmtl_isa_sha256_bytes(const uint8_t *data, size_t len, uint8_t out_sha256[32])
{
    if (!out_sha256) return -1;
    if (len == 0) {
        isa_sha256((const uint8_t *)"", 0, out_sha256);
        return 0;
    }
    if (!data) return -1;
    isa_sha256(data, len, out_sha256);
    return 0;
}

uint32_t nvmtl_isa_crc32(const uint8_t *data, size_t len)
{
    if (!data || len == 0) return isa_crc32_update(0, (const uint8_t *)"", 0);
    return isa_crc32_update(0, data, len);
}

/* ---- Key Computation ----------------------------------------------------- */

#define ISA_KEY_DOMAIN "NMIS-KEY-V1"
#define ISA_KEY_DOMAIN_LEN 12u /* includes NUL */
#define ISA_KEY_PREIMAGE_BYTES 160u

static int isa_entry_name_valid(const char *name)
{
    return name != NULL &&
           memchr(name, '\0', NVMTL_ISA_ENTRY_NAME_MAX) != NULL;
}

static void isa_entry_name_hash(const char *name, uint8_t out[32])
{
    const size_t n = isa_strnlen(name, NVMTL_ISA_ENTRY_NAME_MAX);
    isa_sha256((const uint8_t *)name, n, out);
}

void nvmtl_isa_cache_key_to_hex(const nvmtl_isa_cache_key_t *key,
                                char out_hex[NVMTL_ISA_ENTRY_HEX_LEN + 1u])
{
    static const char hexdigits[] = "0123456789abcdef";
    if (!out_hex) return;
    if (!key) {
        out_hex[0] = '\0';
        return;
    }
    for (size_t i = 0; i < NVMTL_ISA_SHA256_BYTES; ++i) {
        out_hex[2u * i] = hexdigits[(key->bytes[i] >> 4) & 0x0Fu];
        out_hex[2u * i + 1u] = hexdigits[key->bytes[i] & 0x0Fu];
    }
    out_hex[NVMTL_ISA_ENTRY_HEX_LEN] = '\0';
}

nvmtl_isa_status_t nvmtl_isa_cache_compute_key(
    const nvmtl_isa_entry_meta_t *meta,
    nvmtl_isa_cache_key_t *out_key)
{
    if (!meta || !out_key) return NVMTL_ISA_ERR_ARG;
    if (!isa_entry_name_valid(meta->entry_name)) return NVMTL_ISA_ERR_ARG;

    uint8_t pre[ISA_KEY_PREIMAGE_BYTES];
    memset(pre, 0, sizeof pre);
    memcpy(pre, ISA_KEY_DOMAIN, ISA_KEY_DOMAIN_LEN);
    put_le32(pre + 12u, meta->air_nir_abi_version);
    put_le32(pre + 16u, meta->stage);
    put_le32(pre + 20u, meta->gfx_ip);
    put_le32(pre + 24u, meta->wave_size);
    put_le32(pre + 28u, meta->flags);
    memcpy(pre + 32u, meta->input_ir_sha256, NVMTL_ISA_SHA256_BYTES);
    isa_entry_name_hash(meta->entry_name, pre + 64u);
    memcpy(pre + 96u, meta->spec_constants_sha256, NVMTL_ISA_SHA256_BYTES);
    memcpy(pre + 128u, meta->compiler_build_fingerprint, NVMTL_ISA_SHA256_BYTES);
    isa_sha256(pre, sizeof pre, out_key->bytes);
    return NVMTL_ISA_OK;
}

/* ---- Meta Validation ----------------------------------------------------- */

static nvmtl_isa_status_t isa_validate_meta(const nvmtl_isa_entry_meta_t *m,
                                            uint32_t require_wave32)
{
    if (m->air_nir_abi_version == NVMTL_ISA_ABI_COMPUTE_V1) {
        if (m->stage != NVMTL_ISA_STAGE_CS) return NVMTL_ISA_ERR_INVARIANT;
    } else if (m->air_nir_abi_version == NVMTL_ISA_ABI_GRAPHICS_V2) {
        if (m->stage != NVMTL_ISA_STAGE_VS && m->stage != NVMTL_ISA_STAGE_PS)
            return NVMTL_ISA_ERR_INVARIANT;
    } else {
        return NVMTL_ISA_ERR_INVARIANT;
    }

    if (m->gfx_ip == 0u) return NVMTL_ISA_ERR_INVARIANT;
    if (m->wave_size != 32u && m->wave_size != 64u) return NVMTL_ISA_ERR_INVARIANT;
    if (require_wave32 && m->wave_size != 32u) return NVMTL_ISA_ERR_INVARIANT;
    if (m->stage == NVMTL_ISA_STAGE_PS && m->spi_ps_input_ena == 0u)
        return NVMTL_ISA_ERR_INVARIANT;
    if (m->lds_bytes > NVMTL_ISA_MAX_LDS_BYTES) return NVMTL_ISA_ERR_INVARIANT;
    if (m->scratch_bytes > NVMTL_ISA_MAX_SCRATCH_BYTES) return NVMTL_ISA_ERR_INVARIANT;
    if (m->num_sgprs > NVMTL_ISA_MAX_SGPRS) return NVMTL_ISA_ERR_INVARIANT;
    if (m->num_vgprs > NVMTL_ISA_MAX_VGPRS) return NVMTL_ISA_ERR_INVARIANT;
    if (m->code_size == 0u || (m->code_size % 4u) != 0u) return NVMTL_ISA_ERR_INVARIANT;
    if (m->code_size > NVMTL_ISA_MAX_CODE_BYTES) return NVMTL_ISA_ERR_OVERSIZE;
    if (m->resource_table_size > NVMTL_ISA_MAX_RESOURCE_TABLE_BYTES)
        return NVMTL_ISA_ERR_OVERSIZE;
    if (!isa_entry_name_valid(m->entry_name)) return NVMTL_ISA_ERR_INVARIANT;
    return NVMTL_ISA_OK;
}

/* ---- Cache Internals ----------------------------------------------------- */

typedef struct {
    nvmtl_isa_cache_key_t key;
    char     hex[NVMTL_ISA_ENTRY_HEX_LEN + 1u];
    uint64_t size;
    uint64_t touch_ns;
} isa_slot_t;

typedef struct {
    nvmtl_isa_cache_key_t key;
    uint64_t last_used_ns;
} isa_prewarm_slot_t;

struct nvmtl_isa_cache {
    pthread_mutex_t mutex;
    char     dir[NVMTL_ISA_CACHE_DIR_MAX];
    uint64_t max_bytes;
    uint32_t max_entries;
    uint32_t require_wave32;
    uint32_t fsync_writes;
    uint32_t prewarm_max_keys;

    isa_slot_t *slots;
    size_t      slot_count;
    size_t      slot_cap;
    uint64_t    total_bytes;

    isa_prewarm_slot_t prewarm[NVMTL_ISA_PREWARM_MAX_KEYS];
    size_t prewarm_count;

    uint64_t last_touch_ns;
    uint32_t tmp_seq;

    nvmtl_isa_cache_stats_t stats;
};

/* ---- Path, Time & Hex Helpers -------------------------------------------- */

static int isa_build_entry_path(const char *dir, const nvmtl_isa_cache_key_t *key,
                                char *out, size_t cap)
{
    char hex[NVMTL_ISA_ENTRY_HEX_LEN + 1u];
    nvmtl_isa_cache_key_to_hex(key, hex);
    const int n = snprintf(out, cap, "%s/%s%s", dir, hex, NVMTL_ISA_ENTRY_EXT);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static int isa_build_entry_path_hex(const char *dir, const char *hex,
                                    char *out, size_t cap)
{
    const int n = snprintf(out, cap, "%s/%s%s", dir, hex, NVMTL_ISA_ENTRY_EXT);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static int isa_build_prewarm_path(const char *dir, char *out, size_t cap)
{
    const int n = snprintf(out, cap, "%s/%s", dir, NVMTL_ISA_PREWARM_INDEX_FILENAME);
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

static uint64_t isa_stat_mtime_ns(const struct stat *st)
{
#if defined(__APPLE__)
    const time_t sec = st->st_mtimespec.tv_sec;
    const long nsec = st->st_mtimespec.tv_nsec;
#else
    const time_t sec = st->st_mtim.tv_sec;
    const long nsec = st->st_mtim.tv_nsec;
#endif
    if (sec < 0) return 0;
    if (nsec < 0) return (uint64_t)sec * 1000000000ULL;
    return (uint64_t)sec * 1000000000ULL + (uint64_t)nsec;
}

static void isa_ts_from_ns(uint64_t ns, struct timespec *ts)
{
    ts->tv_sec = (time_t)(ns / 1000000000ULL);
    ts->tv_nsec = (long)(ns % 1000000000ULL);
}

static uint64_t isa_next_touch_ns_locked(nvmtl_isa_cache_t *c)
{
    struct timespec ts;
    uint64_t now = 0;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0 && ts.tv_sec >= 0 && ts.tv_nsec >= 0) {
        now = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    }
    if (now <= c->last_touch_ns)
        now = c->last_touch_ns + 1u;
    c->last_touch_ns = now;
    return now;
}

static int isa_hex_nibble(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

static int isa_parse_hex_key(const char *hex, nvmtl_isa_cache_key_t *out)
{
    for (size_t i = 0; i < NVMTL_ISA_SHA256_BYTES; ++i) {
        const int hi = isa_hex_nibble(hex[2u * i]);
        const int lo = isa_hex_nibble(hex[2u * i + 1u]);
        if (hi < 0 || lo < 0) return -1;
        out->bytes[i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

/* ---- I/O Helpers --------------------------------------------------------- */

static int isa_write_all(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        const ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int isa_read_all(int fd, uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        const ssize_t n = read(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1; /* unexpected EOF / truncation */
        off += (size_t)n;
    }
    return 0;
}

/* Unlink `path` only when it is still the expected regular file owned by the
 * caller (never follows symlinks; when `expect` is set, matches dev/ino). */
static int isa_safe_unlink_path(const char *path, const struct stat *expect)
{
    struct stat lst;
    if (lstat(path, &lst) != 0) return -1;
    if (!S_ISREG(lst.st_mode)) return -1;
    if (!nvmtl_file_owner_ok(&lst)) return -1;
    if (expect != NULL &&
        (lst.st_dev != expect->st_dev || lst.st_ino != expect->st_ino))
        return -1;
    return unlink(path);
}

/* Atomic temp-file write + rename:
 *   <dir>/.tmp.<pid>.<seq>.nmisa  (O_CREAT|O_EXCL|O_NOFOLLOW, 0600)
 * On any failure the temp file is unlinked, leaving zero .tmp residue. */
static nvmtl_isa_status_t isa_write_atomic_locked(
    nvmtl_isa_cache_t *c,
    const char *final_path,
    const uint8_t *part1, size_t len1,
    const uint8_t *part2, size_t len2,
    const uint8_t *part3, size_t len3,
    uint64_t mtime_ns)
{
    char tmp_path[ISA_PATH_MAX];
    int fd = -1;
    const long pid = (long)getpid();
    for (unsigned attempt = 0; attempt < 128u; ++attempt) {
        const uint32_t seq = ++c->tmp_seq;
        const int n = snprintf(tmp_path, sizeof tmp_path, "%s/%s%ld.%u%s",
                               c->dir, ISA_TMP_PREFIX, pid, seq, ISA_TMP_SUFFIX);
        if (n <= 0 || (size_t)n >= sizeof tmp_path)
            return NVMTL_ISA_ERR_ARG;
        fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) break;
        if (errno != EEXIST) return NVMTL_ISA_ERR_IO;
    }
    if (fd < 0) return NVMTL_ISA_ERR_IO;
    if (nvmtl_fd_is_safe_regular(fd) != 0) {
        close(fd);
        (void)unlink(tmp_path);
        return NVMTL_ISA_ERR_IO;
    }

    int ok = 1;
    if (len1 > 0 && isa_write_all(fd, part1, len1) != 0) ok = 0;
    if (ok && len2 > 0 && isa_write_all(fd, part2, len2) != 0) ok = 0;
    if (ok && len3 > 0 && isa_write_all(fd, part3, len3) != 0) ok = 0;
    if (ok && mtime_ns > 0) {
        struct timespec times[2];
        isa_ts_from_ns(mtime_ns, &times[0]);
        times[1] = times[0];
        (void)futimens(fd, times);
    }
    if (ok && c->fsync_writes && fsync(fd) != 0) ok = 0;
    if (close(fd) != 0) ok = 0;
    if (!ok) {
        (void)unlink(tmp_path);
        return NVMTL_ISA_ERR_IO;
    }
    if (rename(tmp_path, final_path) != 0) {
        (void)unlink(tmp_path);
        return NVMTL_ISA_ERR_IO;
    }
    if (c->fsync_writes) {
        const int dfd = open(c->dir, O_RDONLY | O_CLOEXEC);
        if (dfd >= 0) {
            (void)fsync(dfd);
            close(dfd);
        }
    }
    return NVMTL_ISA_OK;
}

/* ---- Slot & Prewarm List Management -------------------------------------- */

static ssize_t isa_find_slot_locked(const nvmtl_isa_cache_t *c,
                                    const nvmtl_isa_cache_key_t *key)
{
    for (size_t i = 0; i < c->slot_count; ++i) {
        if (memcmp(c->slots[i].key.bytes, key->bytes, NVMTL_ISA_SHA256_BYTES) == 0)
            return (ssize_t)i;
    }
    return -1;
}

static int isa_slot_ensure_cap_locked(nvmtl_isa_cache_t *c, size_t need)
{
    if (need <= c->slot_cap) return 0;
    size_t cap = c->slot_cap ? c->slot_cap * 2u : 16u;
    while (cap < need) {
        if (cap > SIZE_MAX / 2u) return -1;
        cap *= 2u;
    }
    if (cap > SIZE_MAX / sizeof(isa_slot_t)) return -1;
    isa_slot_t *grown = realloc(c->slots, cap * sizeof(isa_slot_t));
    if (!grown) return -1;
    c->slots = grown;
    c->slot_cap = cap;
    return 0;
}

static int isa_slot_upsert_locked(nvmtl_isa_cache_t *c,
                                  const nvmtl_isa_cache_key_t *key,
                                  uint64_t size, uint64_t touch_ns)
{
    const ssize_t idx = isa_find_slot_locked(c, key);
    if (idx >= 0) {
        isa_slot_t *s = &c->slots[idx];
        if (s->size <= c->total_bytes) c->total_bytes -= s->size;
        else c->total_bytes = 0;
        s->size = size;
        s->touch_ns = touch_ns;
        c->total_bytes += size;
        return 0;
    }
    if (isa_slot_ensure_cap_locked(c, c->slot_count + 1u) != 0) return -1;
    isa_slot_t *s = &c->slots[c->slot_count++];
    memset(s, 0, sizeof *s);
    s->key = *key;
    nvmtl_isa_cache_key_to_hex(key, s->hex);
    s->size = size;
    s->touch_ns = touch_ns;
    c->total_bytes += size;
    return 0;
}

static int isa_slot_remove_key_locked(nvmtl_isa_cache_t *c,
                                      const nvmtl_isa_cache_key_t *key)
{
    const ssize_t idx = isa_find_slot_locked(c, key);
    if (idx < 0) return 0;
    const size_t i = (size_t)idx;
    if (c->slots[i].size <= c->total_bytes) c->total_bytes -= c->slots[i].size;
    else c->total_bytes = 0;
    if (i + 1u < c->slot_count) {
        memmove(&c->slots[i], &c->slots[i + 1u],
                (c->slot_count - i - 1u) * sizeof(isa_slot_t));
    }
    c->slot_count--;
    return 1;
}

static void isa_prewarm_upsert_locked(nvmtl_isa_cache_t *c,
                                      const nvmtl_isa_cache_key_t *key,
                                      uint64_t touch_ns)
{
    for (size_t i = 0; i < c->prewarm_count; ++i) {
        if (memcmp(c->prewarm[i].key.bytes, key->bytes, NVMTL_ISA_SHA256_BYTES) == 0) {
            if (touch_ns > c->prewarm[i].last_used_ns)
                c->prewarm[i].last_used_ns = touch_ns;
            return;
        }
    }
    const uint32_t cap = c->prewarm_max_keys > 0 ? c->prewarm_max_keys : 1u;
    if (c->prewarm_count < cap) {
        c->prewarm[c->prewarm_count].key = *key;
        c->prewarm[c->prewarm_count].last_used_ns = touch_ns;
        c->prewarm_count++;
        return;
    }
    size_t victim = 0;
    for (size_t i = 1; i < c->prewarm_count; ++i) {
        if (c->prewarm[i].last_used_ns < c->prewarm[victim].last_used_ns)
            victim = i;
    }
    if (touch_ns > c->prewarm[victim].last_used_ns) {
        c->prewarm[victim].key = *key;
        c->prewarm[victim].last_used_ns = touch_ns;
    }
}

static int isa_prewarm_remove_locked(nvmtl_isa_cache_t *c,
                                     const nvmtl_isa_cache_key_t *key)
{
    for (size_t i = 0; i < c->prewarm_count; ++i) {
        if (memcmp(c->prewarm[i].key.bytes, key->bytes, NVMTL_ISA_SHA256_BYTES) == 0) {
            if (i + 1u < c->prewarm_count) {
                memmove(&c->prewarm[i], &c->prewarm[i + 1u],
                        (c->prewarm_count - i - 1u) * sizeof(isa_prewarm_slot_t));
            }
            c->prewarm_count--;
            return 1;
        }
    }
    return 0;
}

static int isa_cmp_prewarm_desc(const void *a, const void *b)
{
    const isa_prewarm_slot_t *pa = (const isa_prewarm_slot_t *)a;
    const isa_prewarm_slot_t *pb = (const isa_prewarm_slot_t *)b;
    if (pa->last_used_ns < pb->last_used_ns) return 1;
    if (pa->last_used_ns > pb->last_used_ns) return -1;
    return memcmp(pa->key.bytes, pb->key.bytes, NVMTL_ISA_SHA256_BYTES);
}

static int isa_cmp_slots_asc(const void *a, const void *b)
{
    const isa_slot_t *sa = (const isa_slot_t *)a;
    const isa_slot_t *sb = (const isa_slot_t *)b;
    if (sa->touch_ns < sb->touch_ns) return -1;
    if (sa->touch_ns > sb->touch_ns) return 1;
    return strcmp(sa->hex, sb->hex);
}

/* ---- Atomic Prewarm Index Persistence ------------------------------------ */

static nvmtl_isa_status_t isa_persist_prewarm_index_locked(nvmtl_isa_cache_t *c)
{
    isa_prewarm_slot_t snap[NVMTL_ISA_PREWARM_MAX_KEYS];
    size_t count = c->prewarm_count;
    if (count > NVMTL_ISA_PREWARM_MAX_KEYS) count = NVMTL_ISA_PREWARM_MAX_KEYS;
    const uint32_t cap = c->prewarm_max_keys;
    if (count > cap) count = cap;
    if (count > 0) memcpy(snap, c->prewarm, count * sizeof(isa_prewarm_slot_t));
    if (count > 1u) qsort(snap, count, sizeof(snap[0]), isa_cmp_prewarm_desc);

    const size_t total = NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES +
                         count * NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES;
    uint8_t *buf = malloc(total);
    if (!buf) return NVMTL_ISA_ERR_OOM;
    memset(buf, 0, total);

    memcpy(buf, NVMTL_ISA_PREWARM_INDEX_MAGIC, 4);
    put_le32(buf + 4u, NVMTL_ISA_PREWARM_INDEX_VERSION);
    put_le32(buf + 8u, (uint32_t)count);
    put_le32(buf + 12u, 0u);
    put_le64(buf + 16u, c->last_touch_ns);
    for (size_t i = 0; i < count; ++i) {
        uint8_t *rec = buf + NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES +
                       i * NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES;
        memcpy(rec, snap[i].key.bytes, NVMTL_ISA_SHA256_BYTES);
        put_le64(rec + NVMTL_ISA_SHA256_BYTES, snap[i].last_used_ns);
    }
    const uint32_t rec_crc = isa_crc32_update(
        0, buf + NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES,
        count * NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES);
    put_le32(buf + 24u, rec_crc);
    const uint32_t hdr_crc = isa_crc32_update(0, buf,
                                              NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES);
    put_le32(buf + 28u, hdr_crc);

    char path[ISA_PATH_MAX];
    if (isa_build_prewarm_path(c->dir, path, sizeof path) != 0) {
        free(buf);
        return NVMTL_ISA_ERR_ARG;
    }
    const nvmtl_isa_status_t st = isa_write_atomic_locked(
        c, path, buf, total, NULL, 0, NULL, 0, c->last_touch_ns);
    free(buf);
    return st;
}

static void isa_load_prewarm_index_locked(nvmtl_isa_cache_t *c)
{
    char path[ISA_PATH_MAX];
    if (isa_build_prewarm_path(c->dir, path, sizeof path) != 0) return;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ELOOP) c->stats.corrupt_rejects++;
        return;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return;
    }
    const int safe = S_ISREG(st.st_mode) && st.st_nlink == 1 && nvmtl_file_owner_ok(&st);
    const uint64_t max_index_bytes =
        (uint64_t)NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES +
        (uint64_t)NVMTL_ISA_PREWARM_MAX_KEYS * NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES;
    if (!safe || st.st_size < (off_t)NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES ||
        (uint64_t)st.st_size > max_index_bytes) {
        close(fd);
        c->stats.corrupt_rejects++;
        if (safe) (void)isa_safe_unlink_path(path, &st);
        return;
    }

    const size_t fsz = (size_t)st.st_size;
    uint8_t *buf = malloc(fsz);
    if (!buf) {
        close(fd);
        return;
    }
    if (isa_read_all(fd, buf, fsz) != 0) {
        free(buf);
        close(fd);
        c->stats.corrupt_rejects++;
        (void)isa_safe_unlink_path(path, &st);
        return;
    }
    close(fd);

    int corrupt = 0;
    int version_bad = 0;
    if (memcmp(buf, NVMTL_ISA_PREWARM_INDEX_MAGIC, 4) != 0) {
        corrupt = 1;
    }
    uint32_t calc_hcrc = 0;
    if (!corrupt) {
        uint8_t hcopy[NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES];
        memcpy(hcopy, buf, sizeof hcopy);
        memset(hcopy + 28u, 0, 4);
        calc_hcrc = isa_crc32_update(0, hcopy, sizeof hcopy);
        if (calc_hcrc != get_le32(buf + 28u)) {
            corrupt = 1;
        } else if (get_le32(buf + 4u) != NVMTL_ISA_PREWARM_INDEX_VERSION) {
            version_bad = 1;
            corrupt = 1;
        }
    }
    uint32_t count = 0;
    if (!corrupt) {
        count = get_le32(buf + 8u);
        if (get_le32(buf + 12u) != 0u ||
            count > NVMTL_ISA_PREWARM_MAX_KEYS ||
            fsz != (size_t)NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES +
                   (size_t)count * NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES) {
            corrupt = 1;
        }
    }
    if (!corrupt) {
        const uint32_t calc_rcrc = isa_crc32_update(
            0, buf + NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES,
            (size_t)count * NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES);
        if (calc_rcrc != get_le32(buf + 24u)) corrupt = 1;
    }
    if (corrupt) {
        c->stats.corrupt_rejects++;
        if (version_bad) c->stats.version_mismatches++;
        free(buf);
        c->prewarm_count = 0;
        (void)isa_safe_unlink_path(path, &st);
        return;
    }

    const uint64_t gen = get_le64(buf + 16u);
    if (gen > c->last_touch_ns) c->last_touch_ns = gen;

    isa_prewarm_slot_t tmp[NVMTL_ISA_PREWARM_MAX_KEYS];
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *rec = buf + NVMTL_ISA_PREWARM_INDEX_HEADER_BYTES +
                             (size_t)i * NVMTL_ISA_PREWARM_INDEX_RECORD_BYTES;
        memcpy(tmp[i].key.bytes, rec, NVMTL_ISA_SHA256_BYTES);
        tmp[i].last_used_ns = get_le64(rec + NVMTL_ISA_SHA256_BYTES);
    }
    free(buf);

    if (count > 1u) qsort(tmp, count, sizeof(tmp[0]), isa_cmp_prewarm_desc);
    const uint32_t cap = c->prewarm_max_keys;
    c->prewarm_count = 0;
    for (uint32_t i = 0; i < count && c->prewarm_count < cap; ++i) {
        int dup = 0;
        for (size_t j = 0; j < c->prewarm_count; ++j) {
            if (memcmp(c->prewarm[j].key.bytes, tmp[i].key.bytes,
                       NVMTL_ISA_SHA256_BYTES) == 0) {
                dup = 1;
                break;
            }
        }
        if (dup) continue;
        c->prewarm[c->prewarm_count++] = tmp[i];
        if (tmp[i].last_used_ns > c->last_touch_ns)
            c->last_touch_ns = tmp[i].last_used_ns;
    }
}

static void isa_seed_prewarm_from_slots_locked(nvmtl_isa_cache_t *c)
{
    if (c->prewarm_count > 0 || c->slot_count == 0) return;
    const uint32_t cap = c->prewarm_max_keys;
    for (size_t i = c->slot_count; i > 0 && c->prewarm_count < cap; --i) {
        const isa_slot_t *s = &c->slots[i - 1u];
        c->prewarm[c->prewarm_count].key = s->key;
        c->prewarm[c->prewarm_count].last_used_ns = s->touch_ns;
        c->prewarm_count++;
    }
}

/* ---- Directory Cleanup & Scan -------------------------------------------- */

static void isa_cleanup_stale_tmp_locked(nvmtl_isa_cache_t *c)
{
    DIR *d = opendir(c->dir);
    if (!d) return;
    struct dirent *de;
    const size_t prefix_len = sizeof(ISA_TMP_PREFIX) - 1u;
    const size_t suffix_len = sizeof(ISA_TMP_SUFFIX) - 1u;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        const size_t nl = strlen(name);
        if (nl < prefix_len + suffix_len) continue;
        if (strncmp(name, ISA_TMP_PREFIX, prefix_len) != 0) continue;
        if (strcmp(name + nl - suffix_len, ISA_TMP_SUFFIX) != 0) continue;
        char path[ISA_PATH_MAX];
        const int n = snprintf(path, sizeof path, "%s/%s", c->dir, name);
        if (n <= 0 || (size_t)n >= sizeof path) continue;
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (!S_ISREG(st.st_mode) || !nvmtl_file_owner_ok(&st)) continue;
        if (unlink(path) == 0) c->stats.tmp_cleaned++;
    }
    closedir(d);
}

static nvmtl_isa_status_t isa_scan_entries_locked(nvmtl_isa_cache_t *c)
{
    DIR *d = opendir(c->dir);
    if (!d) return NVMTL_ISA_ERR_IO;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        const size_t nl = strlen(name);
        if (nl != NVMTL_ISA_ENTRY_FILENAME_LEN) continue;
        if (strcmp(name + NVMTL_ISA_ENTRY_HEX_LEN, NVMTL_ISA_ENTRY_EXT) != 0) continue;
        nvmtl_isa_cache_key_t key;
        if (isa_parse_hex_key(name, &key) != 0) continue;
        char path[ISA_PATH_MAX];
        const int n = snprintf(path, sizeof path, "%s/%s", c->dir, name);
        if (n <= 0 || (size_t)n >= sizeof path) continue;
        struct stat st;
        if (lstat(path, &st) != 0) continue;
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || !nvmtl_file_owner_ok(&st))
            continue;
        if (isa_slot_ensure_cap_locked(c, c->slot_count + 1u) != 0) {
            closedir(d);
            return NVMTL_ISA_ERR_OOM;
        }
        isa_slot_t *s = &c->slots[c->slot_count++];
        memset(s, 0, sizeof *s);
        s->key = key;
        memcpy(s->hex, name, NVMTL_ISA_ENTRY_HEX_LEN);
        s->hex[NVMTL_ISA_ENTRY_HEX_LEN] = '\0';
        s->size = (uint64_t)st.st_size;
        s->touch_ns = isa_stat_mtime_ns(&st);
        c->total_bytes += s->size;
    }
    closedir(d);

    if (c->slot_count > 1u)
        qsort(c->slots, c->slot_count, sizeof(isa_slot_t), isa_cmp_slots_asc);
    uint64_t prev = 0;
    for (size_t i = 0; i < c->slot_count; ++i) {
        uint64_t t = c->slots[i].touch_ns;
        if (t <= prev) t = prev + 1u;
        c->slots[i].touch_ns = t;
        prev = t;
    }
    if (prev > c->last_touch_ns) c->last_touch_ns = prev;
    return NVMTL_ISA_OK;
}

/* ---- Quota / LRU Eviction ------------------------------------------------ */

static int isa_evict_to_quota_locked(nvmtl_isa_cache_t *c,
                                     const nvmtl_isa_cache_key_t *keep_key)
{
    int evicted_any = 0;
    while (c->slot_count > 0 &&
           (c->total_bytes > c->max_bytes || c->slot_count > (size_t)c->max_entries)) {
        size_t victim = SIZE_MAX;
        uint64_t best_touch = UINT64_MAX;
        for (size_t i = 0; i < c->slot_count; ++i) {
            if (keep_key &&
                memcmp(c->slots[i].key.bytes, keep_key->bytes, NVMTL_ISA_SHA256_BYTES) == 0)
                continue;
            if (victim == SIZE_MAX || c->slots[i].touch_ns < best_touch) {
                victim = i;
                best_touch = c->slots[i].touch_ns;
            }
        }
        if (victim == SIZE_MAX) {
            for (size_t i = 0; i < c->slot_count; ++i) {
                if (victim == SIZE_MAX || c->slots[i].touch_ns < best_touch) {
                    victim = i;
                    best_touch = c->slots[i].touch_ns;
                }
            }
        }
        if (victim == SIZE_MAX) break;
        isa_slot_t vslot = c->slots[victim];
        char path[ISA_PATH_MAX];
        if (isa_build_entry_path_hex(c->dir, vslot.hex, path, sizeof path) == 0)
            (void)isa_safe_unlink_path(path, NULL);
        if (vslot.size <= c->total_bytes) c->total_bytes -= vslot.size;
        else c->total_bytes = 0;
        if (victim + 1u < c->slot_count) {
            memmove(&c->slots[victim], &c->slots[victim + 1u],
                    (c->slot_count - victim - 1u) * sizeof(isa_slot_t));
        }
        c->slot_count--;
        (void)isa_prewarm_remove_locked(c, &vslot.key);
        c->stats.evictions++;
        evicted_any = 1;
    }
    return evicted_any;
}

/* ---- Entry Header Encode / Decode ---------------------------------------- */

static void isa_encode_header(uint8_t hdr[NVMTL_ISA_ENTRY_HEADER_BYTES],
                              const nvmtl_isa_entry_meta_t *m,
                              const nvmtl_isa_cache_key_t *key,
                              uint32_t payload_crc)
{
    memset(hdr, 0, NVMTL_ISA_ENTRY_HEADER_BYTES);
    memcpy(hdr, NVMTL_ISA_ENTRY_MAGIC, 4);
    put_le32(hdr + 4u, NVMTL_ISA_ENTRY_FORMAT_VERSION);
    put_le32(hdr + 8u, NVMTL_ISA_ENTRY_HEADER_BYTES);
    put_le32(hdr + 12u, m->flags);
    memcpy(hdr + 16u, key->bytes, NVMTL_ISA_SHA256_BYTES);
    put_le32(hdr + 48u, m->air_nir_abi_version);
    put_le32(hdr + 52u, m->stage);
    put_le32(hdr + 56u, m->gfx_ip);
    put_le32(hdr + 60u, m->wave_size);
    put_le32(hdr + 64u, m->rsrc1);
    put_le32(hdr + 68u, m->rsrc2);
    put_le32(hdr + 72u, m->rsrc3);
    put_le32(hdr + 76u, m->rsrc4);
    put_le32(hdr + 80u, m->lds_bytes);
    put_le32(hdr + 84u, m->scratch_bytes);
    put_le32(hdr + 88u, m->spi_ps_input_ena);
    put_le32(hdr + 92u, m->spi_ps_input_addr);
    put_le32(hdr + 96u, m->num_sgprs);
    put_le32(hdr + 100u, m->num_vgprs);
    put_le32(hdr + 104u, m->code_size);
    put_le32(hdr + 108u, m->resource_table_size);
    memcpy(hdr + 112u, m->input_ir_sha256, NVMTL_ISA_SHA256_BYTES);
    memcpy(hdr + 144u, m->spec_constants_sha256, NVMTL_ISA_SHA256_BYTES);
    memcpy(hdr + 176u, m->compiler_build_fingerprint, NVMTL_ISA_SHA256_BYTES);
    uint8_t name_hash[NVMTL_ISA_SHA256_BYTES];
    isa_entry_name_hash(m->entry_name, name_hash);
    memcpy(hdr + 208u, name_hash, NVMTL_ISA_SHA256_BYTES);
    memcpy(hdr + 240u, m->entry_name, NVMTL_ISA_ENTRY_NAME_MAX);
    put_le32(hdr + 308u, payload_crc);
    /* header_crc32 at 304 is zero while computed over the full 320 bytes */
    const uint32_t hcrc = isa_crc32_update(0, hdr, NVMTL_ISA_ENTRY_HEADER_BYTES);
    put_le32(hdr + 304u, hcrc);
}

static nvmtl_isa_status_t isa_decode_header(
    const uint8_t hdr[NVMTL_ISA_ENTRY_HEADER_BYTES],
    nvmtl_isa_entry_meta_t *out_meta,
    nvmtl_isa_cache_key_t *out_key,
    uint32_t *out_payload_crc)
{
    if (memcmp(hdr, NVMTL_ISA_ENTRY_MAGIC, 4) != 0) return NVMTL_ISA_ERR_CORRUPT;

    uint8_t tmp[NVMTL_ISA_ENTRY_HEADER_BYTES];
    memcpy(tmp, hdr, sizeof tmp);
    memset(tmp + 304u, 0, 4);
    const uint32_t stored_hcrc = get_le32(hdr + 304u);
    if (isa_crc32_update(0, tmp, sizeof tmp) != stored_hcrc)
        return NVMTL_ISA_ERR_CORRUPT;

    if (get_le32(hdr + 4u) != NVMTL_ISA_ENTRY_FORMAT_VERSION)
        return NVMTL_ISA_ERR_VERSION;
    if (get_le32(hdr + 8u) != NVMTL_ISA_ENTRY_HEADER_BYTES)
        return NVMTL_ISA_ERR_CORRUPT;
    for (size_t i = 312u; i < NVMTL_ISA_ENTRY_HEADER_BYTES; ++i) {
        if (hdr[i] != 0u) return NVMTL_ISA_ERR_CORRUPT;
    }

    memset(out_meta, 0, sizeof *out_meta);
    out_meta->flags = get_le32(hdr + 12u);
    memcpy(out_key->bytes, hdr + 16u, NVMTL_ISA_SHA256_BYTES);
    out_meta->air_nir_abi_version = get_le32(hdr + 48u);
    out_meta->stage = get_le32(hdr + 52u);
    out_meta->gfx_ip = get_le32(hdr + 56u);
    out_meta->wave_size = get_le32(hdr + 60u);
    out_meta->rsrc1 = get_le32(hdr + 64u);
    out_meta->rsrc2 = get_le32(hdr + 68u);
    out_meta->rsrc3 = get_le32(hdr + 72u);
    out_meta->rsrc4 = get_le32(hdr + 76u);
    out_meta->lds_bytes = get_le32(hdr + 80u);
    out_meta->scratch_bytes = get_le32(hdr + 84u);
    out_meta->spi_ps_input_ena = get_le32(hdr + 88u);
    out_meta->spi_ps_input_addr = get_le32(hdr + 92u);
    out_meta->num_sgprs = get_le32(hdr + 96u);
    out_meta->num_vgprs = get_le32(hdr + 100u);
    out_meta->code_size = get_le32(hdr + 104u);
    out_meta->resource_table_size = get_le32(hdr + 108u);
    memcpy(out_meta->input_ir_sha256, hdr + 112u, NVMTL_ISA_SHA256_BYTES);
    memcpy(out_meta->spec_constants_sha256, hdr + 144u, NVMTL_ISA_SHA256_BYTES);
    memcpy(out_meta->compiler_build_fingerprint, hdr + 176u, NVMTL_ISA_SHA256_BYTES);
    memcpy(out_meta->entry_name, hdr + 240u, NVMTL_ISA_ENTRY_NAME_MAX);
    if (!isa_entry_name_valid(out_meta->entry_name)) return NVMTL_ISA_ERR_CORRUPT;

    uint8_t name_hash[NVMTL_ISA_SHA256_BYTES];
    isa_entry_name_hash(out_meta->entry_name, name_hash);
    if (memcmp(name_hash, hdr + 208u, NVMTL_ISA_SHA256_BYTES) != 0)
        return NVMTL_ISA_ERR_CORRUPT;

    nvmtl_isa_cache_key_t recomputed;
    if (nvmtl_isa_cache_compute_key(out_meta, &recomputed) != NVMTL_ISA_OK)
        return NVMTL_ISA_ERR_CORRUPT;
    if (memcmp(recomputed.bytes, out_key->bytes, NVMTL_ISA_SHA256_BYTES) != 0)
        return NVMTL_ISA_ERR_CORRUPT;

    *out_payload_crc = get_le32(hdr + 308u);
    return NVMTL_ISA_OK;
}

/* ---- Corruption Quarantine & Core Load ----------------------------------- */

static nvmtl_isa_status_t isa_reject_entry_locked(
    nvmtl_isa_cache_t *c,
    const char *path,
    const struct stat *st,
    const nvmtl_isa_cache_key_t *key,
    int is_version_mismatch,
    nvmtl_isa_status_t ret_status)
{
    c->stats.corrupt_rejects++;
    if (is_version_mismatch) c->stats.version_mismatches++;
    if (st != NULL) (void)isa_safe_unlink_path(path, st);
    const int removed_prewarm = isa_prewarm_remove_locked(c, key);
    (void)isa_slot_remove_key_locked(c, key);
    if (removed_prewarm) (void)isa_persist_prewarm_index_locked(c);
    return ret_status;
}

static nvmtl_isa_status_t isa_load_entry_core_locked(
    nvmtl_isa_cache_t *c,
    const nvmtl_isa_cache_key_t *key,
    const nvmtl_isa_entry_meta_t *expected,
    int update_recency,
    nvmtl_isa_entry_meta_t *out_meta,
    uint8_t **out_code, size_t *out_code_size,
    uint8_t **out_res, size_t *out_res_size,
    int *out_missing, uint64_t *out_touch_ns)
{
    *out_missing = 0;
    *out_code = NULL;
    *out_code_size = 0;
    *out_res = NULL;
    *out_res_size = 0;
    *out_touch_ns = 0;
    if (out_meta) memset(out_meta, 0, sizeof *out_meta);

    char path[ISA_PATH_MAX];
    if (isa_build_entry_path(c->dir, key, path, sizeof path) != 0)
        return NVMTL_ISA_ERR_ARG;

    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) {
            *out_missing = 1;
            return NVMTL_ISA_ERR_MISS;
        }
        if (errno == ELOOP) {
            return isa_reject_entry_locked(c, path, NULL, key, 0,
                                           NVMTL_ISA_ERR_SYMLINK);
        }
        return NVMTL_ISA_ERR_IO;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return NVMTL_ISA_ERR_IO;
    }
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || !nvmtl_file_owner_ok(&st)) {
        close(fd);
        return isa_reject_entry_locked(c, path, &st, key, 0,
                                       NVMTL_ISA_ERR_CORRUPT);
    }

    const uint64_t file_size = st.st_size < 0 ? 0u : (uint64_t)st.st_size;
    const uint64_t max_total =
        (uint64_t)NVMTL_ISA_ENTRY_HEADER_BYTES +
        (uint64_t)NVMTL_ISA_MAX_CODE_BYTES +
        (uint64_t)NVMTL_ISA_MAX_RESOURCE_TABLE_BYTES;
    if (file_size < NVMTL_ISA_ENTRY_HEADER_BYTES) {
        close(fd);
        return isa_reject_entry_locked(c, path, &st, key, 0,
                                       NVMTL_ISA_ERR_CORRUPT);
    }
    if (file_size > max_total) {
        close(fd);
        return isa_reject_entry_locked(c, path, &st, key, 0,
                                       NVMTL_ISA_ERR_OVERSIZE);
    }

    uint8_t hdr[NVMTL_ISA_ENTRY_HEADER_BYTES];
    if (isa_read_all(fd, hdr, sizeof hdr) != 0) {
        close(fd);
        return isa_reject_entry_locked(c, path, &st, key, 0,
                                       NVMTL_ISA_ERR_CORRUPT);
    }

    nvmtl_isa_entry_meta_t hmeta;
    nvmtl_isa_cache_key_t hkey;
    uint32_t payload_crc = 0;
    const nvmtl_isa_status_t dst = isa_decode_header(hdr, &hmeta, &hkey, &payload_crc);
    if (dst == NVMTL_ISA_ERR_VERSION) {
        close(fd);
        return isa_reject_entry_locked(c, path, &st, key, 1,
                                       NVMTL_ISA_ERR_VERSION);
    }
    if (dst != NVMTL_ISA_OK) {
        close(fd);
        return isa_reject_entry_locked(c, path, &st, key, 0,
                                       NVMTL_ISA_ERR_CORRUPT);
    }

    if (expected != NULL) {
        if (hmeta.air_nir_abi_version != expected->air_nir_abi_version ||
            hmeta.gfx_ip != expected->gfx_ip ||
            memcmp(hmeta.compiler_build_fingerprint,
                   expected->compiler_build_fingerprint,
                   NVMTL_ISA_SHA256_BYTES) != 0) {
            close(fd);
            return isa_reject_entry_locked(c, path, &st, key, 1,
                                           NVMTL_ISA_ERR_VERSION);
        }
    }
    if (memcmp(hkey.bytes, key->bytes, NVMTL_ISA_SHA256_BYTES) != 0) {
        close(fd);
        return isa_reject_entry_locked(c, path, &st, key, 0,
                                       NVMTL_ISA_ERR_CORRUPT);
    }

    const nvmtl_isa_status_t ist = isa_validate_meta(&hmeta, c->require_wave32);
    if (ist != NVMTL_ISA_OK) {
        close(fd);
        return isa_reject_entry_locked(c, path, &st, key, 0,
                                       ist == NVMTL_ISA_ERR_OVERSIZE
                                           ? NVMTL_ISA_ERR_OVERSIZE
                                           : NVMTL_ISA_ERR_INVARIANT);
    }

    const uint64_t payload_size =
        (uint64_t)hmeta.code_size + (uint64_t)hmeta.resource_table_size;
    if (file_size != (uint64_t)NVMTL_ISA_ENTRY_HEADER_BYTES + payload_size) {
        close(fd);
        return isa_reject_entry_locked(c, path, &st, key, 0,
                                       NVMTL_ISA_ERR_CORRUPT);
    }

    uint8_t *code_buf = malloc(hmeta.code_size);
    uint8_t *res_buf = hmeta.resource_table_size > 0u
                           ? malloc(hmeta.resource_table_size)
                           : NULL;
    if (!code_buf || (hmeta.resource_table_size > 0u && !res_buf)) {
        free(code_buf);
        free(res_buf);
        close(fd);
        return NVMTL_ISA_ERR_OOM;
    }

    if (isa_read_all(fd, code_buf, hmeta.code_size) != 0 ||
        (hmeta.resource_table_size > 0u &&
         isa_read_all(fd, res_buf, hmeta.resource_table_size) != 0)) {
        free(code_buf);
        free(res_buf);
        close(fd);
        return isa_reject_entry_locked(c, path, &st, key, 0,
                                       NVMTL_ISA_ERR_CORRUPT);
    }

    uint32_t crc = isa_crc32_update(0, code_buf, hmeta.code_size);
    if (hmeta.resource_table_size > 0u)
        crc = isa_crc32_update(crc, res_buf, hmeta.resource_table_size);
    if (crc != payload_crc) {
        free(code_buf);
        free(res_buf);
        close(fd);
        return isa_reject_entry_locked(c, path, &st, key, 0,
                                       NVMTL_ISA_ERR_CORRUPT);
    }

    uint64_t touch = 0;
    if (update_recency) {
        touch = isa_next_touch_ns_locked(c);
        struct timespec times[2];
        isa_ts_from_ns(touch, &times[0]);
        times[1] = times[0];
        (void)futimens(fd, times);
        close(fd);
        (void)isa_slot_upsert_locked(c, key, file_size, touch);
    } else {
        close(fd);
    }
    *out_touch_ns = touch;
    *out_code = code_buf;
    *out_code_size = hmeta.code_size;
    *out_res = res_buf;
    *out_res_size = hmeta.resource_table_size;
    if (out_meta) *out_meta = hmeta;
    return NVMTL_ISA_OK;
}

/* ---- Public API ---------------------------------------------------------- */

void nvmtl_isa_cache_config_init(nvmtl_isa_cache_config_t *cfg,
                                 const char *cache_dir)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof *cfg);
    cfg->max_bytes = NVMTL_ISA_DEFAULT_MAX_BYTES;
    cfg->max_entries = NVMTL_ISA_DEFAULT_MAX_ENTRIES;
    cfg->require_wave32 = 1u;
    cfg->fsync_writes = 1u;
    cfg->prewarm_max_keys = NVMTL_ISA_DEFAULT_PREWARM_KEYS;
    if (cache_dir) {
        size_t n = isa_strnlen(cache_dir, NVMTL_ISA_CACHE_DIR_MAX);
        if (n >= NVMTL_ISA_CACHE_DIR_MAX) n = NVMTL_ISA_CACHE_DIR_MAX - 1u;
        memcpy(cfg->cache_dir, cache_dir, n);
        cfg->cache_dir[n] = '\0';
    }
}

const char *nvmtl_isa_status_name(nvmtl_isa_status_t status)
{
    switch (status) {
    case NVMTL_ISA_OK:            return "ok";
    case NVMTL_ISA_ERR_ARG:       return "bad argument";
    case NVMTL_ISA_ERR_MISS:      return "cache miss";
    case NVMTL_ISA_ERR_CORRUPT:   return "corrupt entry";
    case NVMTL_ISA_ERR_VERSION:   return "version mismatch";
    case NVMTL_ISA_ERR_INVARIANT: return "gfx11 invariant violation";
    case NVMTL_ISA_ERR_OVERSIZE:  return "oversize entry";
    case NVMTL_ISA_ERR_IO:        return "io error";
    case NVMTL_ISA_ERR_OOM:       return "out of memory";
    case NVMTL_ISA_ERR_SYMLINK:   return "symlink rejected";
    case NVMTL_ISA_ERR_QUOTA:     return "entry exceeds quota";
    }
    return "unknown";
}

nvmtl_isa_status_t nvmtl_isa_cache_open(const nvmtl_isa_cache_config_t *cfg,
                                        nvmtl_isa_cache_t **out_cache)
{
    if (!cfg || !out_cache) return NVMTL_ISA_ERR_ARG;
    *out_cache = NULL;
    const size_t dlen = isa_strnlen(cfg->cache_dir, NVMTL_ISA_CACHE_DIR_MAX);
    if (dlen == 0 || dlen >= NVMTL_ISA_CACHE_DIR_MAX) return NVMTL_ISA_ERR_ARG;

    const uint64_t max_bytes = cfg->max_bytes > 0
                                   ? cfg->max_bytes
                                   : NVMTL_ISA_DEFAULT_MAX_BYTES;
    const uint32_t max_entries = cfg->max_entries > 0
                                     ? cfg->max_entries
                                     : NVMTL_ISA_DEFAULT_MAX_ENTRIES;
    const uint32_t prewarm_max = cfg->prewarm_max_keys > 0
                                     ? cfg->prewarm_max_keys
                                     : NVMTL_ISA_DEFAULT_PREWARM_KEYS;
    if (max_entries > NVMTL_ISA_MAX_ENTRIES ||
        prewarm_max > NVMTL_ISA_PREWARM_MAX_KEYS) {
        return NVMTL_ISA_ERR_ARG;
    }

    struct stat dst;
    if (lstat(cfg->cache_dir, &dst) != 0) {
        if (errno != ENOENT) return NVMTL_ISA_ERR_IO;
        if (mkdir(cfg->cache_dir, 0700) != 0 && errno != EEXIST)
            return NVMTL_ISA_ERR_IO;
        if (lstat(cfg->cache_dir, &dst) != 0) return NVMTL_ISA_ERR_IO;
    }
    if (S_ISLNK(dst.st_mode)) return NVMTL_ISA_ERR_SYMLINK;
    if (!S_ISDIR(dst.st_mode)) return NVMTL_ISA_ERR_ARG;

    nvmtl_isa_cache_t *c = calloc(1, sizeof *c);
    if (!c) return NVMTL_ISA_ERR_OOM;
    if (pthread_mutex_init(&c->mutex, NULL) != 0) {
        free(c);
        return NVMTL_ISA_ERR_OOM;
    }
    memcpy(c->dir, cfg->cache_dir, dlen);
    c->dir[dlen] = '\0';
    c->max_bytes = max_bytes;
    c->max_entries = max_entries;
    c->require_wave32 = cfg->require_wave32 ? 1u : 0u;
    c->fsync_writes = cfg->fsync_writes ? 1u : 0u;
    c->prewarm_max_keys = prewarm_max;

    pthread_mutex_lock(&c->mutex);
    isa_cleanup_stale_tmp_locked(c);
    const nvmtl_isa_status_t scan_st = isa_scan_entries_locked(c);
    if (scan_st != NVMTL_ISA_OK) {
        pthread_mutex_unlock(&c->mutex);
        pthread_mutex_destroy(&c->mutex);
        free(c->slots);
        free(c);
        return scan_st;
    }
    isa_load_prewarm_index_locked(c);
    isa_seed_prewarm_from_slots_locked(c);
    if (isa_evict_to_quota_locked(c, NULL))
        (void)isa_persist_prewarm_index_locked(c);
    pthread_mutex_unlock(&c->mutex);

    *out_cache = c;
    return NVMTL_ISA_OK;
}

void nvmtl_isa_cache_close(nvmtl_isa_cache_t *cache)
{
    if (!cache) return;
    pthread_mutex_lock(&cache->mutex);
    (void)isa_persist_prewarm_index_locked(cache);
    pthread_mutex_unlock(&cache->mutex);
    pthread_mutex_destroy(&cache->mutex);
    free(cache->slots);
    free(cache);
}

nvmtl_isa_status_t nvmtl_isa_cache_store(nvmtl_isa_cache_t *cache,
                                         const nvmtl_isa_entry_meta_t *meta,
                                         const uint8_t *code, size_t code_size,
                                         const uint8_t *resource_table,
                                         size_t resource_table_size)
{
    if (!cache || !meta) return NVMTL_ISA_ERR_ARG;
    if (!code || code_size == 0) return NVMTL_ISA_ERR_ARG;
    if (resource_table_size > 0 && !resource_table) return NVMTL_ISA_ERR_ARG;
    if (code_size > (size_t)NVMTL_ISA_MAX_CODE_BYTES) return NVMTL_ISA_ERR_OVERSIZE;
    if (resource_table_size > (size_t)NVMTL_ISA_MAX_RESOURCE_TABLE_BYTES)
        return NVMTL_ISA_ERR_OVERSIZE;
    if (!isa_entry_name_valid(meta->entry_name)) return NVMTL_ISA_ERR_ARG;

    nvmtl_isa_entry_meta_t m = *meta;
    m.code_size = (uint32_t)code_size;
    m.resource_table_size = (uint32_t)resource_table_size;

    const nvmtl_isa_status_t vst = isa_validate_meta(&m, cache->require_wave32);
    if (vst != NVMTL_ISA_OK) return vst;

    const uint64_t entry_size = (uint64_t)NVMTL_ISA_ENTRY_HEADER_BYTES +
                                (uint64_t)code_size +
                                (uint64_t)resource_table_size;
    if (entry_size > cache->max_bytes) return NVMTL_ISA_ERR_QUOTA;

    nvmtl_isa_cache_key_t key;
    const nvmtl_isa_status_t kst = nvmtl_isa_cache_compute_key(&m, &key);
    if (kst != NVMTL_ISA_OK) return kst;

    uint32_t payload_crc = isa_crc32_update(0, code, code_size);
    if (resource_table_size > 0)
        payload_crc = isa_crc32_update(payload_crc, resource_table, resource_table_size);

    uint8_t hdr[NVMTL_ISA_ENTRY_HEADER_BYTES];
    isa_encode_header(hdr, &m, &key, payload_crc);

    char path[ISA_PATH_MAX];
    if (isa_build_entry_path(cache->dir, &key, path, sizeof path) != 0)
        return NVMTL_ISA_ERR_ARG;

    pthread_mutex_lock(&cache->mutex);
    const uint64_t touch = isa_next_touch_ns_locked(cache);
    const nvmtl_isa_status_t wst = isa_write_atomic_locked(
        cache, path,
        hdr, sizeof hdr,
        code, code_size,
        resource_table, resource_table_size,
        touch);
    if (wst != NVMTL_ISA_OK) {
        pthread_mutex_unlock(&cache->mutex);
        return wst;
    }
    cache->stats.stores++;
    (void)isa_slot_upsert_locked(cache, &key, entry_size, touch);
    isa_prewarm_upsert_locked(cache, &key, touch);
    (void)isa_evict_to_quota_locked(cache, &key);
    (void)isa_persist_prewarm_index_locked(cache);
    pthread_mutex_unlock(&cache->mutex);
    return NVMTL_ISA_OK;
}

nvmtl_isa_status_t nvmtl_isa_cache_load(
    nvmtl_isa_cache_t *cache,
    const nvmtl_isa_entry_meta_t *expected,
    nvmtl_isa_entry_meta_t *out_meta,
    uint8_t **out_code, size_t *out_code_size,
    uint8_t **out_resources, size_t *out_resource_size)
{
    if (!cache || !expected || !out_meta ||
        !out_code || !out_code_size || !out_resources || !out_resource_size)
        return NVMTL_ISA_ERR_ARG;
    *out_code = NULL;
    *out_code_size = 0;
    *out_resources = NULL;
    *out_resource_size = 0;
    memset(out_meta, 0, sizeof *out_meta);
    if (!isa_entry_name_valid(expected->entry_name)) return NVMTL_ISA_ERR_ARG;

    nvmtl_isa_cache_key_t key;
    const nvmtl_isa_status_t kst = nvmtl_isa_cache_compute_key(expected, &key);
    if (kst != NVMTL_ISA_OK) return kst;

    pthread_mutex_lock(&cache->mutex);
    cache->stats.lookups++;
    int missing = 0;
    uint64_t touch = 0;
    size_t code_sz = 0;
    size_t res_sz = 0;
    const nvmtl_isa_status_t st = isa_load_entry_core_locked(
        cache, &key, expected, 1, out_meta,
        out_code, &code_sz, out_resources, &res_sz,
        &missing, &touch);
    if (st == NVMTL_ISA_OK) {
        cache->stats.hits++;
        *out_code_size = code_sz;
        *out_resource_size = res_sz;
        isa_prewarm_upsert_locked(cache, &key, touch);
        (void)isa_persist_prewarm_index_locked(cache);
    } else if (st == NVMTL_ISA_ERR_MISS) {
        cache->stats.misses++;
    }
    pthread_mutex_unlock(&cache->mutex);
    return st;
}

void nvmtl_isa_cache_free_buffers(uint8_t *code, uint8_t *resources)
{
    free(code);
    free(resources);
}

nvmtl_isa_status_t nvmtl_isa_cache_prewarm(nvmtl_isa_cache_t *cache,
                                           uint32_t max_items,
                                           nvmtl_isa_prewarm_cb_fn cb,
                                           void *user_ctx,
                                           nvmtl_isa_prewarm_report_t *out_report)
{
    if (!cache) return NVMTL_ISA_ERR_ARG;
    if (out_report) memset(out_report, 0, sizeof *out_report);

    isa_prewarm_slot_t snap[NVMTL_ISA_PREWARM_MAX_KEYS];
    pthread_mutex_lock(&cache->mutex);
    size_t n = cache->prewarm_count;
    if (n > NVMTL_ISA_PREWARM_MAX_KEYS) n = NVMTL_ISA_PREWARM_MAX_KEYS;
    uint32_t limit = max_items;
    if (limit == 0 || limit > cache->prewarm_max_keys)
        limit = cache->prewarm_max_keys;
    if (n > (size_t)limit) n = (size_t)limit;
    if (n > 0) memcpy(snap, cache->prewarm, n * sizeof(snap[0]));
    pthread_mutex_unlock(&cache->mutex);

    if (n > 1u) qsort(snap, n, sizeof(snap[0]), isa_cmp_prewarm_desc);

    for (size_t i = 0; i < n; ++i) {
        nvmtl_isa_entry_meta_t meta;
        uint8_t *code = NULL;
        uint8_t *res = NULL;
        size_t code_sz = 0;
        size_t res_sz = 0;
        int missing = 0;
        uint64_t touch = 0;

        pthread_mutex_lock(&cache->mutex);
        cache->stats.prewarm_planned++;
        const nvmtl_isa_status_t st = isa_load_entry_core_locked(
            cache, &snap[i].key, NULL, 0, &meta,
            &code, &code_sz, &res, &res_sz, &missing, &touch);
        if (st == NVMTL_ISA_OK) {
            cache->stats.prewarm_loaded++;
        } else if (st == NVMTL_ISA_ERR_MISS) {
            (void)isa_prewarm_remove_locked(cache, &snap[i].key);
            (void)isa_persist_prewarm_index_locked(cache);
        }
        pthread_mutex_unlock(&cache->mutex);

        if (out_report) {
            out_report->planned++;
            if (st == NVMTL_ISA_OK) {
                out_report->loaded++;
                out_report->bytes_loaded += (uint64_t)code_sz + (uint64_t)res_sz;
            } else if (st == NVMTL_ISA_ERR_MISS) {
                out_report->missing++;
            } else {
                out_report->rejected++;
            }
        }
        if (st == NVMTL_ISA_OK && cb != NULL) {
            const nvmtl_isa_cache_key_t k = snap[i].key;
            cb(&k, &meta, code, code_sz, res, res_sz, user_ctx);
        }
        nvmtl_isa_cache_free_buffers(code, res);
    }
    return NVMTL_ISA_OK;
}

nvmtl_isa_status_t nvmtl_isa_cache_flush_index(nvmtl_isa_cache_t *cache)
{
    if (!cache) return NVMTL_ISA_ERR_ARG;
    pthread_mutex_lock(&cache->mutex);
    const nvmtl_isa_status_t st = isa_persist_prewarm_index_locked(cache);
    pthread_mutex_unlock(&cache->mutex);
    return st;
}

void nvmtl_isa_cache_get_stats(nvmtl_isa_cache_t *cache,
                               nvmtl_isa_cache_stats_t *out_stats)
{
    if (!out_stats) return;
    memset(out_stats, 0, sizeof *out_stats);
    if (!cache) return;
    pthread_mutex_lock(&cache->mutex);
    *out_stats = cache->stats;
    pthread_mutex_unlock(&cache->mutex);
}
