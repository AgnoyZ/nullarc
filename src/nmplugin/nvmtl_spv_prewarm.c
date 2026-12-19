/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_spv_prewarm.c - Cross-version persistent 3D pipeline / SPIR-V disk
 * cache index, atomic integrity verifier, bounded LRU evictor, and async
 * background prewarm queue.
 *
 * Pure C11, zero external library dependencies.
 */

#if !defined(_POSIX_C_SOURCE) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#endif

#include "nvmtl_spv_prewarm.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* ---- Little-Endian Serialization Helpers --------------------------------- */

static inline void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void put_le64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8u; ++i) {
        p[i] = (uint8_t)((v >> (8u * i)) & 0xFFu);
    }
}

static inline uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t get_le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8u; ++i) {
        v |= ((uint64_t)p[i]) << (8u * i);
    }
    return v;
}

static size_t bounded_strnlen(const char *s, size_t max_len)
{
    size_t i = 0;
    if (!s) return 0;
    while (i < max_len && s[i] != '\0') ++i;
    return i;
}

static void copy_cstr_padded(uint8_t *dst, size_t dst_cap, const char *src)
{
    memset(dst, 0, dst_cap);
    if (!src || dst_cap == 0) return;
    size_t n = bounded_strnlen(src, dst_cap - 1u);
    if (n > 0) memcpy(dst, src, n);
}

static void read_cstr_padded(char *dst, size_t dst_cap, const uint8_t *src, size_t src_len)
{
    if (!dst || dst_cap == 0) return;
    memset(dst, 0, dst_cap);
    if (!src || src_len == 0) return;
    size_t lim = src_len < (dst_cap - 1u) ? src_len : (dst_cap - 1u);
    size_t n = 0;
    while (n < lim && src[n] != '\0') {
        dst[n] = (char)src[n];
        ++n;
    }
    dst[n] = '\0';
}

/* ---- Self-Contained CRC32C (Castagnoli) ---------------------------------- */

static uint32_t crc32c_update(uint32_t crc, const uint8_t *p, size_t len)
{
    crc = ~crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)p[i];
        for (unsigned b = 0; b < 8u; ++b) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0x82F63B78u & mask);
        }
    }
    return ~crc;
}

uint32_t nvmtl_spv_prewarm_crc32c(const void *data, size_t len)
{
    if (!data || len == 0) return 0u;
    return crc32c_update(0u, (const uint8_t *)data, len);
}

/* ---- Self-Contained FNV-1a 64-bit ---------------------------------------- */

static uint64_t fnv1a64_update(uint64_t h, const uint8_t *p, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t nvmtl_spv_prewarm_fnv1a64(const void *data, size_t len)
{
    const uint64_t offset_basis = 14695981039346656037ULL;
    if (!data || len == 0) return offset_basis;
    return fnv1a64_update(offset_basis, (const uint8_t *)data, len);
}

/* ---- Self-Contained FIPS 180-4 SHA-256 ----------------------------------- */

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  buf[64];
    size_t   buf_len;
} sha256_ctx_t;

static const uint32_t k_sha256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t rotr32(uint32_t x, unsigned n)
{
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(sha256_ctx_t *ctx, const uint8_t block[64])
{
    uint32_t w[64];
    for (unsigned i = 0; i < 16u; ++i) {
        w[i] = ((uint32_t)block[4u * i] << 24) |
               ((uint32_t)block[4u * i + 1u] << 16) |
               ((uint32_t)block[4u * i + 2u] << 8) |
               ((uint32_t)block[4u * i + 3u]);
    }
    for (unsigned i = 16u; i < 64u; ++i) {
        uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (unsigned i = 0; i < 64u; ++i) {
        uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + k_sha256[i] + w[i];
        uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(sha256_ctx_t *ctx)
{
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0;
    ctx->buf_len = 0;
}

static void sha256_update(sha256_ctx_t *ctx, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    if (!p || len == 0) return;
    for (size_t i = 0; i < len; ++i) {
        ctx->buf[ctx->buf_len++] = p[i];
        if (ctx->buf_len == 64u) {
            sha256_transform(ctx, ctx->buf);
            ctx->bitlen += 512ULL;
            ctx->buf_len = 0;
        }
    }
}

static void sha256_final(sha256_ctx_t *ctx, uint8_t out[NVMTL_PREWARM_SHA256_BYTES])
{
    uint64_t total_bits = ctx->bitlen + (uint64_t)ctx->buf_len * 8ULL;
    ctx->buf[ctx->buf_len++] = 0x80u;
    if (ctx->buf_len > 56u) {
        while (ctx->buf_len < 64u) ctx->buf[ctx->buf_len++] = 0u;
        sha256_transform(ctx, ctx->buf);
        ctx->buf_len = 0;
    }
    while (ctx->buf_len < 56u) ctx->buf[ctx->buf_len++] = 0u;
    for (int i = 7; i >= 0; --i) {
        ctx->buf[ctx->buf_len++] = (uint8_t)((total_bits >> (8 * i)) & 0xFFu);
    }
    sha256_transform(ctx, ctx->buf);

    for (unsigned i = 0; i < 8u; ++i) {
        out[4u * i]      = (uint8_t)((ctx->state[i] >> 24) & 0xFFu);
        out[4u * i + 1u] = (uint8_t)((ctx->state[i] >> 16) & 0xFFu);
        out[4u * i + 2u] = (uint8_t)((ctx->state[i] >> 8) & 0xFFu);
        out[4u * i + 3u] = (uint8_t)(ctx->state[i] & 0xFFu);
    }
}

static void sha256_hash_u32(sha256_ctx_t *ctx, uint32_t v)
{
    uint8_t b[4];
    put_le32(b, v);
    sha256_update(ctx, b, sizeof b);
}

static void sha256_hash_str(sha256_ctx_t *ctx, const char *s, size_t max_len)
{
    if (!s) {
        sha256_hash_u32(ctx, 0xFFFFFFFFu);
        return;
    }
    size_t n = bounded_strnlen(s, max_len);
    sha256_hash_u32(ctx, (uint32_t)n);
    if (n > 0) sha256_update(ctx, s, n);
}

void nvmtl_spv_prewarm_sha256(const void *data, size_t len,
                              uint8_t out[NVMTL_PREWARM_SHA256_BYTES])
{
    if (!out) return;
    sha256_ctx_t ctx;
    sha256_init(&ctx);
    if (data && len > 0) sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
}

/* ---- Status / Enum Strings ----------------------------------------------- */

const char *nvmtl_spv_prewarm_status_str(nvmtl_prewarm_status_t st)
{
    switch (st) {
    case NVMTL_PREWARM_OK:             return "ok";
    case NVMTL_PREWARM_ERR_ARG:        return "invalid argument";
    case NVMTL_PREWARM_ERR_MISS:       return "cache miss";
    case NVMTL_PREWARM_ERR_CORRUPT:    return "corrupt record";
    case NVMTL_PREWARM_ERR_VERSION:    return "unsupported version";
    case NVMTL_PREWARM_ERR_PATH:       return "unsafe path";
    case NVMTL_PREWARM_ERR_OVERSIZE:   return "oversize payload";
    case NVMTL_PREWARM_ERR_IO:         return "i/o error";
    case NVMTL_PREWARM_ERR_OOM:        return "out of memory";
    case NVMTL_PREWARM_ERR_QUEUE_FULL: return "prewarm queue full";
    case NVMTL_PREWARM_ERR_STOPPED:    return "prewarm queue stopped";
    }
    return "unknown";
}

const char *nvmtl_spv_prewarm_backend_tag(nvmtl_prewarm_backend_t backend)
{
    switch (backend) {
    case NVMTL_PREWARM_BACKEND_RADV:      return "radv";
    case NVMTL_PREWARM_BACKEND_NATIVE_NB: return "native-nb";
    case NVMTL_PREWARM_BACKEND_AIR_NIR:   return "air-nir";
    case NVMTL_PREWARM_BACKEND_INVALID:   break;
    }
    return NULL;
}

const char *nvmtl_spv_prewarm_stage_tag(nvmtl_prewarm_stage_t stage)
{
    switch (stage) {
    case NVMTL_PREWARM_STAGE_VS:      return "vs";
    case NVMTL_PREWARM_STAGE_PS:      return "ps";
    case NVMTL_PREWARM_STAGE_CS:      return "cs";
    case NVMTL_PREWARM_STAGE_INVALID: break;
    }
    return NULL;
}

const char *nvmtl_spv_prewarm_xlate_suffix(nvmtl_prewarm_backend_t backend)
{
    if (backend == NVMTL_PREWARM_BACKEND_NATIVE_NB) {
        return NVMTL_PREWARM_XLATE_NB_SUFFIX;
    }
    return "";
}

static uint32_t stage_to_mask_bit(nvmtl_prewarm_stage_t stage)
{
    switch (stage) {
    case NVMTL_PREWARM_STAGE_VS: return NVMTL_PREWARM_STAGE_MASK_VS;
    case NVMTL_PREWARM_STAGE_PS: return NVMTL_PREWARM_STAGE_MASK_PS;
    case NVMTL_PREWARM_STAGE_CS: return NVMTL_PREWARM_STAGE_MASK_CS;
    default:                     return 0u;
    }
}

/* ---- Path Safety & Validation -------------------------------------------- */

int nvmtl_spv_prewarm_is_safe_leaf(const char *leaf)
{
    if (!leaf || leaf[0] == '\0') return 0;
    if (leaf[0] == '.' || leaf[0] == '-') return 0;

    size_t len = 0;
    int prev_dot = 0;
    for (; leaf[len] != '\0'; ++len) {
        unsigned char c = (unsigned char)leaf[len];
        if (len >= NVMTL_PREWARM_LEAF_MAX - 1u) return 0;
        if (c == '/' || c == '\\' || c == ':' || c < 0x20u || c >= 0x7Fu) return 0;
        if (!(isalnum(c) || c == '.' || c == '_' || c == '-')) return 0;
        if (c == '.') {
            if (prev_dot) return 0; /* reject ".." anywhere in leaf */
            prev_dot = 1;
        } else {
            prev_dot = 0;
        }
    }
    if (len == 0 || leaf[len - 1u] == '.') return 0;
    return 1;
}

static int is_safe_token_string(const char *s, size_t max_len, int allow_empty)
{
    if (!s) return allow_empty ? 1 : 0;
    size_t n = bounded_strnlen(s, max_len);
    if (n == max_len) return 0; /* missing NUL terminator within field */
    if (n == 0) return allow_empty ? 1 : 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c >= 0x7Fu) return 0;
        if (c == '/' || c == '\\') return 0;
    }
    if (strstr(s, "..") != NULL) return 0;
    return 1;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_resolve_safe_path(const char *cache_dir,
                                                           const char *leaf,
                                                           char *out_path,
                                                           size_t out_cap)
{
    if (!cache_dir || cache_dir[0] == '\0' || !leaf) {
        return NVMTL_PREWARM_ERR_PATH;
    }
    if (!nvmtl_spv_prewarm_is_safe_leaf(leaf)) {
        return NVMTL_PREWARM_ERR_PATH;
    }

    char resolved_root[PATH_MAX];
    if (!realpath(cache_dir, resolved_root)) {
        return NVMTL_PREWARM_ERR_PATH;
    }
    struct stat root_st;
    if (stat(resolved_root, &root_st) != 0 || !S_ISDIR(root_st.st_mode)) {
        return NVMTL_PREWARM_ERR_PATH;
    }

    size_t root_len = strlen(resolved_root);
    while (root_len > 1u && resolved_root[root_len - 1u] == '/') {
        resolved_root[--root_len] = '\0';
    }

    char joined[PATH_MAX];
    int written = snprintf(joined, sizeof joined, "%s/%s", resolved_root, leaf);
    if (written <= 0 || (size_t)written >= sizeof joined) {
        return NVMTL_PREWARM_ERR_PATH;
    }

    /* If the target already exists, reject symlinks or non-regular files. */
    struct stat st;
    if (lstat(joined, &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
            return NVMTL_PREWARM_ERR_PATH;
        }
    } else if (errno != ENOENT) {
        return NVMTL_PREWARM_ERR_PATH;
    }

    if (out_path) {
        if (out_cap <= (size_t)written) return NVMTL_PREWARM_ERR_PATH;
        memcpy(out_path, joined, (size_t)written + 1u);
    }
    return NVMTL_PREWARM_OK;
}

/* ---- Key Validation, Key-ID Derivation & Leaf Formatting ----------------- */

void nvmtl_spv_prewarm_key_init(nvmtl_spv_prewarm_key_t *key)
{
    if (!key) return;
    memset(key, 0, sizeof *key);
    key->wave_size = NVMTL_PREWARM_DEFAULT_WAVE_SIZE;
    memcpy(key->contract_version, NVMTL_PREWARM_DEFAULT_CONTRACT,
           sizeof NVMTL_PREWARM_DEFAULT_CONTRACT);
}

static nvmtl_prewarm_status_t validate_key(const nvmtl_spv_prewarm_key_t *key)
{
    if (!key) return NVMTL_PREWARM_ERR_ARG;
    if (key->driver_abi_version == 0u) return NVMTL_PREWARM_ERR_ARG;
    if (key->wave_size != 32u && key->wave_size != 64u) return NVMTL_PREWARM_ERR_ARG;
    if (!nvmtl_spv_prewarm_backend_tag(key->backend)) return NVMTL_PREWARM_ERR_ARG;
    if (!nvmtl_spv_prewarm_stage_tag(key->stage)) return NVMTL_PREWARM_ERR_ARG;
    if (!is_safe_token_string(key->contract_version, NVMTL_PREWARM_CONTRACT_MAX, 0)) {
        return NVMTL_PREWARM_ERR_ARG;
    }
    if (!is_safe_token_string(key->mesa_radv_fingerprint, NVMTL_PREWARM_FINGERPRINT_MAX, 0)) {
        return NVMTL_PREWARM_ERR_ARG;
    }
    if (!is_safe_token_string(key->profile_tag, NVMTL_PREWARM_PROFILE_MAX, 1)) {
        return NVMTL_PREWARM_ERR_ARG;
    }
    if (!is_safe_token_string(key->app_bundle_id, NVMTL_PREWARM_APP_ID_MAX, 1)) {
        return NVMTL_PREWARM_ERR_ARG;
    }
    return NVMTL_PREWARM_OK;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_derive_key_id(
    const nvmtl_spv_prewarm_key_t *key,
    uint8_t out_key_id[NVMTL_PREWARM_SHA256_BYTES])
{
    if (!out_key_id) return NVMTL_PREWARM_ERR_ARG;
    nvmtl_prewarm_status_t st = validate_key(key);
    if (st != NVMTL_PREWARM_OK) return st;

    const char *btag = nvmtl_spv_prewarm_backend_tag(key->backend);
    const char *stag = nvmtl_spv_prewarm_stage_tag(key->stage);
    const char *xsuf = nvmtl_spv_prewarm_xlate_suffix(key->backend);

    sha256_ctx_t ctx;
    sha256_init(&ctx);
    sha256_hash_str(&ctx, "nvmtl-spv-prewarm-key-v1", 64u);
    sha256_hash_u32(&ctx, key->driver_abi_version);
    sha256_hash_u32(&ctx, key->wave_size);
    sha256_hash_str(&ctx, key->contract_version, NVMTL_PREWARM_CONTRACT_MAX);
    sha256_hash_str(&ctx, key->mesa_radv_fingerprint, NVMTL_PREWARM_FINGERPRINT_MAX);
    sha256_hash_str(&ctx, btag, 32u);
    sha256_hash_str(&ctx, xsuf, 16u);
    sha256_hash_str(&ctx, stag, 16u);
    sha256_hash_str(&ctx, key->profile_tag, NVMTL_PREWARM_PROFILE_MAX);
    sha256_update(&ctx, key->air_sha256, NVMTL_PREWARM_SHA256_BYTES);
    sha256_final(&ctx, out_key_id);
    return NVMTL_PREWARM_OK;
}

static void bytes_to_hex(const uint8_t *in, size_t nbytes, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < nbytes; ++i) {
        out[2u * i]      = hex[(in[i] >> 4) & 0x0Fu];
        out[2u * i + 1u] = hex[in[i] & 0x0Fu];
    }
    out[2u * nbytes] = '\0';
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_format_leaf(
    const nvmtl_spv_prewarm_key_t *key,
    char *out_leaf,
    size_t out_cap)
{
    if (!out_leaf || out_cap == 0) return NVMTL_PREWARM_ERR_ARG;
    uint8_t key_id[NVMTL_PREWARM_SHA256_BYTES];
    nvmtl_prewarm_status_t st = nvmtl_spv_prewarm_derive_key_id(key, key_id);
    if (st != NVMTL_PREWARM_OK) return st;

    char hex[2u * NVMTL_PREWARM_SHA256_BYTES + 1u];
    bytes_to_hex(key_id, sizeof key_id, hex);

    const char *btag = nvmtl_spv_prewarm_backend_tag(key->backend);
    const char *stag = nvmtl_spv_prewarm_stage_tag(key->stage);

    /* Leaf carries backend + stage + wave + full 256-bit derived key digest:
     * e.g. "p1.radv.ps.w32.<64-hex>.nvpp" or "p1.native-nb.cs.w32.<64-hex>.nvpp" */
    int n = snprintf(out_leaf, out_cap, "p1.%s.%s.w%u.%s.nvpp",
                     btag, stag, (unsigned)key->wave_size, hex);
    if (n <= 0 || (size_t)n >= out_cap) return NVMTL_PREWARM_ERR_ARG;
    if (!nvmtl_spv_prewarm_is_safe_leaf(out_leaf)) return NVMTL_PREWARM_ERR_PATH;
    return NVMTL_PREWARM_OK;
}

/* ---- Clock & Atomic File I/O Helpers ------------------------------------- */

static uint64_t default_wall_clock_ns(void *ctx)
{
    (void)ctx;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 1ULL;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int write_all_fd(int fd, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

static int atomic_write_file_opts(const char *path, const uint8_t *data, size_t len, int do_fsync)
{
    static _Atomic uint32_t g_tmp_seq = 0;
    char tmp[PATH_MAX];
    int fd = -1;

    if (!path || (!data && len > 0)) return -1;

    for (int tries = 0; tries < 16; ++tries) {
        uint32_t seq = atomic_fetch_add(&g_tmp_seq, 1u);
        int n = snprintf(tmp, sizeof tmp, "%s.tmp.%ld.%u",
                         path, (long)getpid(), (unsigned)seq);
        if (n <= 0 || (size_t)n >= sizeof tmp) return -1;
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (fd >= 0) break;
        if (errno != EEXIST) return -1;
    }
    if (fd < 0) return -1;

    int ok = 1;
    if (len > 0 && write_all_fd(fd, data, len) != 0) ok = 0;
    if (ok && do_fsync) (void)fsync(fd);
    if (close(fd) != 0) ok = 0;
    if (ok && rename(tmp, path) != 0) ok = 0;
    if (!ok) (void)unlink(tmp);
    return ok ? 0 : -1;
}

static int parse_tmp_leaf_pid(const char *name, pid_t *out_pid)
{
    if (!name || !out_pid) return 0;
    const char *marker = strstr(name, ".tmp.");
    if (!marker || marker == name) return 0;

    const char *p = marker + 5; /* past ".tmp." */
    if (*p < '0' || *p > '9') return 0;
    unsigned long long pid_val = 0;
    while (*p >= '0' && *p <= '9') {
        if (pid_val > (unsigned long long)INT_MAX) return 0;
        pid_val = pid_val * 10ULL + (unsigned long long)(*p - '0');
        ++p;
    }
    if (*p != '.' || pid_val == 0) return 0;
    ++p;
    if (*p < '0' || *p > '9') return 0;
    while (*p >= '0' && *p <= '9') ++p;
    if (*p != '\0') return 0;

    *out_pid = (pid_t)pid_val;
    return 1;
}

static int pid_is_dead_or_gone(pid_t pid)
{
    if (pid <= 0) return 1;
    if (pid == getpid()) return 0;
    if (kill(pid, 0) == 0) return 0;
    return (errno == ESRCH) ? 1 : 0;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_cleanup_stale_temps(
    const char *cache_dir,
    uint64_t min_age_sec,
    size_t *out_removed)
{
    if (out_removed) *out_removed = 0;
    if (!cache_dir || cache_dir[0] == '\0') return NVMTL_PREWARM_ERR_ARG;

    char resolved_root[PATH_MAX];
    if (!realpath(cache_dir, resolved_root)) {
        return NVMTL_PREWARM_ERR_PATH;
    }
    struct stat root_st;
    if (stat(resolved_root, &root_st) != 0 || !S_ISDIR(root_st.st_mode)) {
        return NVMTL_PREWARM_ERR_PATH;
    }

    DIR *dh = opendir(resolved_root);
    if (!dh) return NVMTL_PREWARM_ERR_IO;

    time_t now_s = time(NULL);
    size_t removed = 0;
    struct dirent *de;
    while ((de = readdir(dh)) != NULL) {
        if (!nvmtl_spv_prewarm_is_safe_leaf(de->d_name)) continue;
        pid_t owner_pid = 0;
        if (!parse_tmp_leaf_pid(de->d_name, &owner_pid)) continue;

        char full[PATH_MAX];
        if (nvmtl_spv_prewarm_resolve_safe_path(resolved_root, de->d_name,
                                                full, sizeof full) != NVMTL_PREWARM_OK) {
            continue;
        }

        struct stat st;
        if (lstat(full, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
            continue;
        }

        int stale = 0;
        if (pid_is_dead_or_gone(owner_pid)) {
            stale = 1;
        } else if (min_age_sec > 0 && now_s > st.st_mtime &&
                   (uint64_t)(now_s - st.st_mtime) >= min_age_sec) {
            stale = 1;
        }

        if (stale && unlink(full) == 0) {
            removed++;
        }
    }
    closedir(dh);

    if (out_removed) *out_removed = removed;
    return NVMTL_PREWARM_OK;
}

static nvmtl_prewarm_status_t read_regular_file_bounded(const char *path,
                                                        size_t max_bytes,
                                                        uint8_t **out_buf,
                                                        size_t *out_len)
{
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    if (!path || !out_buf || !out_len) return NVMTL_PREWARM_ERR_ARG;

    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return NVMTL_PREWARM_ERR_MISS;
        if (errno == ELOOP) return NVMTL_PREWARM_ERR_PATH;
        return NVMTL_PREWARM_ERR_IO;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return NVMTL_PREWARM_ERR_IO;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        return NVMTL_PREWARM_ERR_PATH;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > (uint64_t)max_bytes) {
        close(fd);
        return NVMTL_PREWARM_ERR_OVERSIZE;
    }

    size_t want = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(want > 0 ? want : 1u);
    if (!buf) {
        close(fd);
        return NVMTL_PREWARM_ERR_OOM;
    }

    size_t got = 0;
    while (got < want) {
        ssize_t r = read(fd, buf + got, want - got);
        if (r > 0) {
            got += (size_t)r;
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        free(buf);
        close(fd);
        return NVMTL_PREWARM_ERR_CORRUPT;
    }

    /* Detect concurrent growth past fstat size (torn read guard). */
    uint8_t extra = 0;
    for (;;) {
        ssize_t r = read(fd, &extra, 1u);
        if (r == 0) break;
        if (r < 0 && errno == EINTR) continue;
        free(buf);
        close(fd);
        return NVMTL_PREWARM_ERR_CORRUPT;
    }

    close(fd);
    *out_buf = buf;
    *out_len = got;
    return NVMTL_PREWARM_OK;
}

static void quarantine_or_unlink(const char *cache_dir, const char *full_path,
                                 const char *leaf_label, int do_quarantine)
{
    static _Atomic uint32_t g_qseq = 0;
    if (!full_path) return;
    if (do_quarantine && cache_dir && leaf_label) {
        char qdir[PATH_MAX];
        int qn = snprintf(qdir, sizeof qdir, "%s/.quarantine", cache_dir);
        if (qn > 0 && (size_t)qn < sizeof qdir) {
            if (mkdir(qdir, 0755) == 0 || errno == EEXIST) {
                char qdst[PATH_MAX];
                uint32_t seq = atomic_fetch_add(&g_qseq, 1u);
                int dn = snprintf(qdst, sizeof qdst, "%s/%s.bad.%ld.%u",
                                  qdir, leaf_label, (long)getpid(), (unsigned)seq);
                if (dn > 0 && (size_t)dn < sizeof qdst) {
                    if (rename(full_path, qdst) == 0) return;
                }
            }
        }
    }
    (void)unlink(full_path);
}

/* ---- Payload Envelope Wire Format (NVPP) --------------------------------- */
/*
 * Fixed 64-byte header + N payload bytes:
 *   off  size  field
 *     0     4  magic "NVPP"
 *     4     2  version (1)
 *     6     2  flags (bit 0 = has SHA-256)
 *     8     8  payload_bytes (little-endian)
 *    16     4  payload_crc32c
 *    20     4  header_crc32c (CRC32C over bytes [0..20) || [24..64))
 *    24     8  payload_fnv1a64
 *    32    32  payload_sha256 (zeros if HAS_SHA256 flag is clear)
 *    64     N  payload bytes
 */

static uint32_t payload_header_crc32c(const uint8_t hdr[NVMTL_PREWARM_PAYLOAD_HEADER_BYTES])
{
    uint32_t c = 0u;
    c = crc32c_update(c, hdr, 20u);
    c = crc32c_update(c, hdr + 24u, NVMTL_PREWARM_PAYLOAD_HEADER_BYTES - 24u);
    return c;
}

static nvmtl_prewarm_status_t encode_payload_record(
    const uint8_t *payload,
    size_t payload_len,
    int with_sha256,
    uint32_t *out_crc32c,
    uint64_t *out_fnv1a64,
    uint8_t out_sha256[NVMTL_PREWARM_SHA256_BYTES],
    uint8_t **out_wire,
    size_t *out_wire_len)
{
    if (payload_len > SIZE_MAX - NVMTL_PREWARM_PAYLOAD_HEADER_BYTES) {
        return NVMTL_PREWARM_ERR_OVERSIZE;
    }
    size_t total = NVMTL_PREWARM_PAYLOAD_HEADER_BYTES + payload_len;
    uint8_t *wire = (uint8_t *)malloc(total);
    if (!wire) return NVMTL_PREWARM_ERR_OOM;

    memset(wire, 0, NVMTL_PREWARM_PAYLOAD_HEADER_BYTES);
    memcpy(wire, NVMTL_PREWARM_PAYLOAD_MAGIC, 4u);
    put_le16(wire + 4u, (uint16_t)NVMTL_PREWARM_FORMAT_VERSION);
    put_le16(wire + 6u, with_sha256 ? (uint16_t)NVMTL_PREWARM_ENTRY_HAS_SHA256 : 0u);
    put_le64(wire + 8u, (uint64_t)payload_len);

    uint32_t crc = nvmtl_spv_prewarm_crc32c(payload, payload_len);
    uint64_t fnv = nvmtl_spv_prewarm_fnv1a64(payload, payload_len);
    uint8_t sha[NVMTL_PREWARM_SHA256_BYTES];
    memset(sha, 0, sizeof sha);
    if (with_sha256) {
        nvmtl_spv_prewarm_sha256(payload, payload_len, sha);
    }

    put_le32(wire + 16u, crc);
    put_le64(wire + 24u, fnv);
    memcpy(wire + 32u, sha, sizeof sha);
    put_le32(wire + 20u, payload_header_crc32c(wire));

    if (payload_len > 0) {
        memcpy(wire + NVMTL_PREWARM_PAYLOAD_HEADER_BYTES, payload, payload_len);
    }

    if (out_crc32c) *out_crc32c = crc;
    if (out_fnv1a64) *out_fnv1a64 = fnv;
    if (out_sha256) memcpy(out_sha256, sha, sizeof sha);
    *out_wire = wire;
    *out_wire_len = total;
    return NVMTL_PREWARM_OK;
}

static nvmtl_prewarm_status_t decode_and_verify_payload_record(
    const uint8_t *wire,
    size_t wire_len,
    uint64_t max_payload_bytes,
    int require_sha256,
    const nvmtl_spv_prewarm_entry_t *expected_entry,
    uint8_t **out_payload,
    size_t *out_payload_len)
{
    if (!wire || wire_len < NVMTL_PREWARM_PAYLOAD_HEADER_BYTES) {
        return NVMTL_PREWARM_ERR_CORRUPT;
    }
    if (memcmp(wire, NVMTL_PREWARM_PAYLOAD_MAGIC, 4u) != 0) {
        return NVMTL_PREWARM_ERR_CORRUPT;
    }
    uint16_t ver = get_le16(wire + 4u);
    if (ver != (uint16_t)NVMTL_PREWARM_FORMAT_VERSION) {
        return NVMTL_PREWARM_ERR_VERSION;
    }
    uint16_t flags = get_le16(wire + 6u);
    uint64_t claimed_len = get_le64(wire + 8u);
    uint32_t claimed_crc = get_le32(wire + 16u);
    uint32_t claimed_hcrc = get_le32(wire + 20u);
    uint64_t claimed_fnv = get_le64(wire + 24u);
    const uint8_t *claimed_sha = wire + 32u;

    if (claimed_hcrc != payload_header_crc32c(wire)) {
        return NVMTL_PREWARM_ERR_CORRUPT;
    }
    if (claimed_len > max_payload_bytes) {
        return NVMTL_PREWARM_ERR_OVERSIZE;
    }
    if (claimed_len != (uint64_t)(wire_len - NVMTL_PREWARM_PAYLOAD_HEADER_BYTES)) {
        return NVMTL_PREWARM_ERR_CORRUPT;
    }

    const uint8_t *body = wire + NVMTL_PREWARM_PAYLOAD_HEADER_BYTES;
    size_t n = (size_t)claimed_len;

    uint32_t actual_crc = nvmtl_spv_prewarm_crc32c(body, n);
    if (actual_crc != claimed_crc) return NVMTL_PREWARM_ERR_CORRUPT;

    uint64_t actual_fnv = nvmtl_spv_prewarm_fnv1a64(body, n);
    if (actual_fnv != claimed_fnv) return NVMTL_PREWARM_ERR_CORRUPT;

    int has_sha = (flags & NVMTL_PREWARM_ENTRY_HAS_SHA256) != 0;
    if (require_sha256 && !has_sha) return NVMTL_PREWARM_ERR_CORRUPT;

    uint8_t actual_sha[NVMTL_PREWARM_SHA256_BYTES];
    if (has_sha || (expected_entry && (expected_entry->entry_flags & NVMTL_PREWARM_ENTRY_HAS_SHA256))) {
        nvmtl_spv_prewarm_sha256(body, n, actual_sha);
        if (has_sha && memcmp(actual_sha, claimed_sha, sizeof actual_sha) != 0) {
            return NVMTL_PREWARM_ERR_CORRUPT;
        }
    }

    if (expected_entry) {
        if (expected_entry->payload_bytes != claimed_len ||
            expected_entry->payload_crc32c != actual_crc ||
            expected_entry->payload_fnv1a64 != actual_fnv) {
            return NVMTL_PREWARM_ERR_CORRUPT;
        }
        if ((expected_entry->entry_flags & NVMTL_PREWARM_ENTRY_HAS_SHA256) &&
            memcmp(actual_sha, expected_entry->payload_sha256, sizeof actual_sha) != 0) {
            return NVMTL_PREWARM_ERR_CORRUPT;
        }
    }

    uint8_t *copy = (uint8_t *)malloc(n > 0 ? n : 1u);
    if (!copy) return NVMTL_PREWARM_ERR_OOM;
    if (n > 0) memcpy(copy, body, n);

    *out_payload = copy;
    *out_payload_len = n;
    return NVMTL_PREWARM_OK;
}

/* ---- Binary Index Wire Format (NVPI) ------------------------------------- */
/*
 * Header (96 bytes):
 *   off  size  field
 *     0     4  magic "NVPI"
 *     4     2  format_version (1)
 *     6     2  header_bytes (96)
 *     8     4  record_bytes (480)
 *    12     4  entry_count
 *    16     8  total_payload_bytes
 *    24     8  generation
 *    32     4  entries_crc32c
 *    36     4  header_crc32c (CRC32C over [0..36) || [40..96))
 *    40     8  entries_fnv1a64
 *    48    32  entries_sha256
 *    80    16  reserved (zero)
 *
 * Record (480 bytes):
 *   off  size  field
 *     0    32  key_id
 *    32     4  driver_abi_version
 *    36     4  wave_size
 *    40     2  backend
 *    42     2  stage
 *    44     4  entry_flags
 *    48    16  contract_version (NUL-padded)
 *    64    64  mesa_radv_fingerprint (NUL-padded)
 *   128    48  profile_tag (NUL-padded)
 *   176    96  app_bundle_id (NUL-padded)
 *   272    32  air_sha256
 *   304    96  leaf_name (NUL-padded)
 *   400     8  payload_bytes
 *   408     8  created_ns
 *   416     8  last_access_ns
 *   424     8  hit_count
 *   432     4  payload_crc32c
 *   436     4  reserved (zero)
 *   440     8  payload_fnv1a64
 *   448    32  payload_sha256
 */

static uint32_t index_header_crc32c(const uint8_t hdr[NVMTL_PREWARM_INDEX_HEADER_BYTES])
{
    uint32_t c = 0u;
    c = crc32c_update(c, hdr, 36u);
    c = crc32c_update(c, hdr + 40u, NVMTL_PREWARM_INDEX_HEADER_BYTES - 40u);
    return c;
}

static void encode_index_record(uint8_t out[NVMTL_PREWARM_INDEX_RECORD_BYTES],
                                const nvmtl_spv_prewarm_entry_t *e)
{
    memset(out, 0, NVMTL_PREWARM_INDEX_RECORD_BYTES);
    memcpy(out + 0u, e->key_id, NVMTL_PREWARM_SHA256_BYTES);
    put_le32(out + 32u, e->key.driver_abi_version);
    put_le32(out + 36u, e->key.wave_size);
    put_le16(out + 40u, (uint16_t)e->key.backend);
    put_le16(out + 42u, (uint16_t)e->key.stage);
    put_le32(out + 44u, e->entry_flags);
    copy_cstr_padded(out + 48u, NVMTL_PREWARM_CONTRACT_MAX, e->key.contract_version);
    copy_cstr_padded(out + 64u, NVMTL_PREWARM_FINGERPRINT_MAX, e->key.mesa_radv_fingerprint);
    copy_cstr_padded(out + 128u, NVMTL_PREWARM_PROFILE_MAX, e->key.profile_tag);
    copy_cstr_padded(out + 176u, NVMTL_PREWARM_APP_ID_MAX, e->key.app_bundle_id);
    memcpy(out + 272u, e->key.air_sha256, NVMTL_PREWARM_SHA256_BYTES);
    copy_cstr_padded(out + 304u, NVMTL_PREWARM_LEAF_MAX, e->leaf_name);
    put_le64(out + 400u, e->payload_bytes);
    put_le64(out + 408u, e->created_ns);
    put_le64(out + 416u, e->last_access_ns);
    put_le64(out + 424u, e->hit_count);
    put_le32(out + 432u, e->payload_crc32c);
    put_le32(out + 436u, 0u);
    put_le64(out + 440u, e->payload_fnv1a64);
    memcpy(out + 448u, e->payload_sha256, NVMTL_PREWARM_SHA256_BYTES);
}

static nvmtl_prewarm_status_t decode_index_record(
    const uint8_t in[NVMTL_PREWARM_INDEX_RECORD_BYTES],
    nvmtl_spv_prewarm_entry_t *e)
{
    memset(e, 0, sizeof *e);
    memcpy(e->key_id, in + 0u, NVMTL_PREWARM_SHA256_BYTES);
    e->key.driver_abi_version = get_le32(in + 32u);
    e->key.wave_size = get_le32(in + 36u);
    e->key.backend = (nvmtl_prewarm_backend_t)get_le16(in + 40u);
    e->key.stage = (nvmtl_prewarm_stage_t)get_le16(in + 42u);
    e->entry_flags = get_le32(in + 44u);
    read_cstr_padded(e->key.contract_version, NVMTL_PREWARM_CONTRACT_MAX,
                     in + 48u, NVMTL_PREWARM_CONTRACT_MAX);
    read_cstr_padded(e->key.mesa_radv_fingerprint, NVMTL_PREWARM_FINGERPRINT_MAX,
                     in + 64u, NVMTL_PREWARM_FINGERPRINT_MAX);
    read_cstr_padded(e->key.profile_tag, NVMTL_PREWARM_PROFILE_MAX,
                     in + 128u, NVMTL_PREWARM_PROFILE_MAX);
    read_cstr_padded(e->key.app_bundle_id, NVMTL_PREWARM_APP_ID_MAX,
                     in + 176u, NVMTL_PREWARM_APP_ID_MAX);
    memcpy(e->key.air_sha256, in + 272u, NVMTL_PREWARM_SHA256_BYTES);
    read_cstr_padded(e->leaf_name, NVMTL_PREWARM_LEAF_MAX,
                     in + 304u, NVMTL_PREWARM_LEAF_MAX);
    e->payload_bytes = get_le64(in + 400u);
    e->created_ns = get_le64(in + 408u);
    e->last_access_ns = get_le64(in + 416u);
    e->hit_count = get_le64(in + 424u);
    e->payload_crc32c = get_le32(in + 432u);
    e->payload_fnv1a64 = get_le64(in + 440u);
    memcpy(e->payload_sha256, in + 448u, NVMTL_PREWARM_SHA256_BYTES);

    /* Validate key, leaf safety, and key_id consistency (fail closed on tamper). */
    uint8_t derived[NVMTL_PREWARM_SHA256_BYTES];
    if (nvmtl_spv_prewarm_derive_key_id(&e->key, derived) != NVMTL_PREWARM_OK) {
        return NVMTL_PREWARM_ERR_CORRUPT;
    }
    if (memcmp(derived, e->key_id, sizeof derived) != 0) {
        return NVMTL_PREWARM_ERR_CORRUPT;
    }
    if (!nvmtl_spv_prewarm_is_safe_leaf(e->leaf_name)) {
        return NVMTL_PREWARM_ERR_PATH;
    }
    return NVMTL_PREWARM_OK;
}

/* ---- Store Internals ----------------------------------------------------- */

struct nvmtl_spv_prewarm_store {
    pthread_mutex_t             lock;
    char                        cache_dir[PATH_MAX];
    char                        index_path[PATH_MAX];
    nvmtl_spv_prewarm_config_t  cfg;
    nvmtl_spv_prewarm_entry_t  *entries;
    size_t                      count;
    size_t                      cap;
    uint64_t                    total_bytes;
    uint64_t                    generation;
    nvmtl_spv_prewarm_telemetry_t telemetry;
};

static uint64_t store_now_ns(const nvmtl_spv_prewarm_store_t *s)
{
    if (s && s->cfg.clock_fn) {
        return s->cfg.clock_fn(s->cfg.clock_ctx);
    }
    return default_wall_clock_ns(NULL);
}

static ssize_t store_find_index_locked(const nvmtl_spv_prewarm_store_t *s,
                                       const uint8_t key_id[NVMTL_PREWARM_SHA256_BYTES])
{
    for (size_t i = 0; i < s->count; ++i) {
        if (memcmp(s->entries[i].key_id, key_id, NVMTL_PREWARM_SHA256_BYTES) == 0) {
            return (ssize_t)i;
        }
    }
    return -1;
}

static nvmtl_prewarm_status_t store_ensure_cap_locked(nvmtl_spv_prewarm_store_t *s,
                                                      size_t need)
{
    if (need > NVMTL_PREWARM_MAX_ENTRIES) return NVMTL_PREWARM_ERR_OVERSIZE;
    if (need <= s->cap) return NVMTL_PREWARM_OK;

    size_t new_cap = s->cap ? s->cap * 2u : 32u;
    while (new_cap < need) new_cap *= 2u;
    if (new_cap > NVMTL_PREWARM_MAX_ENTRIES) new_cap = NVMTL_PREWARM_MAX_ENTRIES;

    nvmtl_spv_prewarm_entry_t *arr = (nvmtl_spv_prewarm_entry_t *)realloc(
        s->entries, new_cap * sizeof(*arr));
    if (!arr) return NVMTL_PREWARM_ERR_OOM;

    s->entries = arr;
    s->cap = new_cap;
    return NVMTL_PREWARM_OK;
}

static void store_recompute_total_locked(nvmtl_spv_prewarm_store_t *s)
{
    uint64_t sum = 0;
    for (size_t i = 0; i < s->count; ++i) {
        if (sum > UINT64_MAX - s->entries[i].payload_bytes) {
            sum = UINT64_MAX;
            break;
        }
        sum += s->entries[i].payload_bytes;
    }
    s->total_bytes = sum;
}

static void store_remove_at_locked(nvmtl_spv_prewarm_store_t *s, size_t idx)
{
    if (idx >= s->count) return;
    if (idx + 1u < s->count) {
        memmove(&s->entries[idx], &s->entries[idx + 1u],
                (s->count - idx - 1u) * sizeof(s->entries[0]));
    }
    s->count--;
    store_recompute_total_locked(s);
}

static nvmtl_prewarm_status_t store_flush_locked(nvmtl_spv_prewarm_store_t *s)
{
    if (s->count > NVMTL_PREWARM_MAX_ENTRIES) return NVMTL_PREWARM_ERR_OVERSIZE;

    size_t body_bytes = s->count * NVMTL_PREWARM_INDEX_RECORD_BYTES;
    size_t total_len = NVMTL_PREWARM_INDEX_HEADER_BYTES + body_bytes;
    uint8_t *buf = (uint8_t *)malloc(total_len);
    if (!buf) return NVMTL_PREWARM_ERR_OOM;

    memset(buf, 0, NVMTL_PREWARM_INDEX_HEADER_BYTES);
    uint8_t *body = buf + NVMTL_PREWARM_INDEX_HEADER_BYTES;
    for (size_t i = 0; i < s->count; ++i) {
        encode_index_record(body + i * NVMTL_PREWARM_INDEX_RECORD_BYTES, &s->entries[i]);
    }

    uint32_t body_crc = nvmtl_spv_prewarm_crc32c(body, body_bytes);
    uint64_t body_fnv = nvmtl_spv_prewarm_fnv1a64(body, body_bytes);
    uint8_t body_sha[NVMTL_PREWARM_SHA256_BYTES];
    nvmtl_spv_prewarm_sha256(body, body_bytes, body_sha);

    uint64_t next_gen = s->generation + 1ULL;

    memcpy(buf + 0u, NVMTL_PREWARM_INDEX_MAGIC, 4u);
    put_le16(buf + 4u, (uint16_t)NVMTL_PREWARM_FORMAT_VERSION);
    put_le16(buf + 6u, (uint16_t)NVMTL_PREWARM_INDEX_HEADER_BYTES);
    put_le32(buf + 8u, (uint32_t)NVMTL_PREWARM_INDEX_RECORD_BYTES);
    put_le32(buf + 12u, (uint32_t)s->count);
    put_le64(buf + 16u, s->total_bytes);
    put_le64(buf + 24u, next_gen);
    put_le32(buf + 32u, body_crc);
    put_le64(buf + 40u, body_fnv);
    memcpy(buf + 48u, body_sha, sizeof body_sha);
    put_le32(buf + 36u, index_header_crc32c(buf));

    int do_fsync = (s->cfg.flags & NVMTL_PREWARM_CFG_FSYNC) != 0;
    int rc = atomic_write_file_opts(s->index_path, buf, total_len, do_fsync);
    free(buf);
    if (rc != 0) return NVMTL_PREWARM_ERR_IO;

    s->generation = next_gen;
    s->telemetry.index_saves++;
    return NVMTL_PREWARM_OK;
}

static nvmtl_prewarm_status_t store_reload_locked(nvmtl_spv_prewarm_store_t *s)
{
    const size_t max_index_bytes =
        NVMTL_PREWARM_INDEX_HEADER_BYTES +
        (size_t)NVMTL_PREWARM_MAX_ENTRIES * NVMTL_PREWARM_INDEX_RECORD_BYTES;

    uint8_t *buf = NULL;
    size_t len = 0;
    nvmtl_prewarm_status_t rst = read_regular_file_bounded(
        s->index_path, max_index_bytes, &buf, &len);

    if (rst == NVMTL_PREWARM_ERR_MISS) {
        s->count = 0;
        s->total_bytes = 0;
        return NVMTL_PREWARM_OK;
    }

    if (rst != NVMTL_PREWARM_OK) {
        s->count = 0;
        s->total_bytes = 0;
        if (rst == NVMTL_PREWARM_ERR_CORRUPT || rst == NVMTL_PREWARM_ERR_OVERSIZE) {
            s->telemetry.corrupt_rejections++;
            s->telemetry.index_corrupt_recoveries++;
            quarantine_or_unlink(s->cache_dir, s->index_path, NVMTL_PREWARM_INDEX_FILENAME,
                                 (s->cfg.flags & NVMTL_PREWARM_CFG_QUARANTINE_BAD) != 0);
        }
        return rst;
    }

    nvmtl_prewarm_status_t err = NVMTL_PREWARM_OK;
    nvmtl_spv_prewarm_entry_t *parsed = NULL;
    size_t parsed_count = 0;
    uint64_t claimed_gen = 0;

    if (len < NVMTL_PREWARM_INDEX_HEADER_BYTES) {
        err = NVMTL_PREWARM_ERR_CORRUPT;
    } else if (memcmp(buf, NVMTL_PREWARM_INDEX_MAGIC, 4u) != 0) {
        err = NVMTL_PREWARM_ERR_CORRUPT;
    } else if (get_le16(buf + 4u) != (uint16_t)NVMTL_PREWARM_FORMAT_VERSION) {
        err = NVMTL_PREWARM_ERR_VERSION;
    } else if (get_le16(buf + 6u) != (uint16_t)NVMTL_PREWARM_INDEX_HEADER_BYTES ||
               get_le32(buf + 8u) != (uint32_t)NVMTL_PREWARM_INDEX_RECORD_BYTES) {
        err = NVMTL_PREWARM_ERR_CORRUPT;
    } else if (get_le32(buf + 36u) != index_header_crc32c(buf)) {
        err = NVMTL_PREWARM_ERR_CORRUPT;
    }

    if (err == NVMTL_PREWARM_OK) {
        uint32_t entry_count = get_le32(buf + 12u);
        claimed_gen = get_le64(buf + 24u);
        uint32_t claimed_crc = get_le32(buf + 32u);
        uint64_t claimed_fnv = get_le64(buf + 40u);
        const uint8_t *claimed_sha = buf + 48u;

        if (entry_count > NVMTL_PREWARM_MAX_ENTRIES) {
            err = NVMTL_PREWARM_ERR_CORRUPT;
        } else {
            size_t expect_body = (size_t)entry_count * NVMTL_PREWARM_INDEX_RECORD_BYTES;
            if (len != NVMTL_PREWARM_INDEX_HEADER_BYTES + expect_body) {
                err = NVMTL_PREWARM_ERR_CORRUPT;
            } else {
                const uint8_t *body = buf + NVMTL_PREWARM_INDEX_HEADER_BYTES;
                uint32_t actual_crc = nvmtl_spv_prewarm_crc32c(body, expect_body);
                uint64_t actual_fnv = nvmtl_spv_prewarm_fnv1a64(body, expect_body);
                uint8_t actual_sha[NVMTL_PREWARM_SHA256_BYTES];
                nvmtl_spv_prewarm_sha256(body, expect_body, actual_sha);

                if (actual_crc != claimed_crc ||
                    actual_fnv != claimed_fnv ||
                    memcmp(actual_sha, claimed_sha, sizeof actual_sha) != 0) {
                    err = NVMTL_PREWARM_ERR_CORRUPT;
                } else if (entry_count > 0) {
                    parsed = (nvmtl_spv_prewarm_entry_t *)malloc(
                        (size_t)entry_count * sizeof(*parsed));
                    if (!parsed) {
                        err = NVMTL_PREWARM_ERR_OOM;
                    } else {
                        for (uint32_t i = 0; i < entry_count; ++i) {
                            nvmtl_spv_prewarm_entry_t tmp;
                            nvmtl_prewarm_status_t dst = decode_index_record(
                                body + (size_t)i * NVMTL_PREWARM_INDEX_RECORD_BYTES, &tmp);
                            if (dst == NVMTL_PREWARM_OK) {
                                parsed[parsed_count++] = tmp;
                            } else {
                                /* Fail closed on tampered/unsafe records inside manifest. */
                                if (dst == NVMTL_PREWARM_ERR_PATH) {
                                    s->telemetry.path_rejections++;
                                } else {
                                    s->telemetry.corrupt_rejections++;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    free(buf);

    if (err != NVMTL_PREWARM_OK) {
        free(parsed);
        s->count = 0;
        s->total_bytes = 0;
        if (err == NVMTL_PREWARM_ERR_CORRUPT || err == NVMTL_PREWARM_ERR_VERSION) {
            s->telemetry.corrupt_rejections++;
            s->telemetry.index_corrupt_recoveries++;
            quarantine_or_unlink(s->cache_dir, s->index_path, NVMTL_PREWARM_INDEX_FILENAME,
                                 (s->cfg.flags & NVMTL_PREWARM_CFG_QUARANTINE_BAD) != 0);
        }
        return err;
    }

    free(s->entries);
    s->entries = parsed;
    s->count = parsed_count;
    s->cap = parsed_count;
    s->generation = claimed_gen;
    store_recompute_total_locked(s);
    s->telemetry.index_loads++;
    return NVMTL_PREWARM_OK;
}

/* ---- Bounded LRU Eviction Internals -------------------------------------- */

typedef struct {
    size_t   idx;
    uint64_t last_access_ns;
    uint64_t created_ns;
    uint64_t payload_bytes;
} lru_victim_t;

static int cmp_lru_victim(const void *a, const void *b)
{
    const lru_victim_t *va = (const lru_victim_t *)a;
    const lru_victim_t *vb = (const lru_victim_t *)b;
    if (va->last_access_ns < vb->last_access_ns) return -1;
    if (va->last_access_ns > vb->last_access_ns) return 1;
    if (va->created_ns < vb->created_ns) return -1;
    if (va->created_ns > vb->created_ns) return 1;
    if (va->idx < vb->idx) return -1;
    if (va->idx > vb->idx) return 1;
    return 0;
}

static nvmtl_prewarm_status_t store_evict_lru_locked(
    nvmtl_spv_prewarm_store_t *s,
    uint64_t max_bytes,
    nvmtl_spv_prewarm_evict_report_t *out_report)
{
    nvmtl_spv_prewarm_evict_report_t rep;
    memset(&rep, 0, sizeof rep);
    store_recompute_total_locked(s);
    rep.bytes_before = s->total_bytes;
    rep.bytes_after = s->total_bytes;

    if (s->total_bytes <= max_bytes || s->count == 0) {
        if (out_report) *out_report = rep;
        return NVMTL_PREWARM_OK;
    }

    lru_victim_t *order = (lru_victim_t *)malloc(s->count * sizeof(*order));
    uint8_t *evicted_mask = (uint8_t *)calloc(s->count, 1u);
    if (!order || !evicted_mask) {
        free(order);
        free(evicted_mask);
        return NVMTL_PREWARM_ERR_OOM;
    }

    for (size_t i = 0; i < s->count; ++i) {
        order[i].idx = i;
        order[i].last_access_ns = s->entries[i].last_access_ns;
        order[i].created_ns = s->entries[i].created_ns;
        order[i].payload_bytes = s->entries[i].payload_bytes;
    }
    qsort(order, s->count, sizeof(*order), cmp_lru_victim);

    uint64_t remaining = s->total_bytes;
    for (size_t k = 0; k < s->count && remaining > max_bytes; ++k) {
        size_t idx = order[k].idx;
        const nvmtl_spv_prewarm_entry_t *e = &s->entries[idx];

        char full[PATH_MAX];
        if (nvmtl_spv_prewarm_resolve_safe_path(s->cache_dir, e->leaf_name,
                                                full, sizeof full) != NVMTL_PREWARM_OK) {
            rep.skipped_unsafe++;
            s->telemetry.path_rejections++;
            continue;
        }

        if (unlink(full) != 0 && errno != ENOENT) {
            rep.unlink_errors++;
            continue;
        }

        evicted_mask[idx] = 1u;
        if (remaining >= e->payload_bytes) remaining -= e->payload_bytes;
        else remaining = 0;
        rep.evicted_entries++;
        rep.evicted_bytes += e->payload_bytes;
        s->telemetry.evicted_entries++;
        s->telemetry.evicted_bytes += e->payload_bytes;
    }

    size_t dst = 0;
    for (size_t i = 0; i < s->count; ++i) {
        if (!evicted_mask[i]) {
            if (dst != i) s->entries[dst] = s->entries[i];
            ++dst;
        }
    }
    s->count = dst;
    store_recompute_total_locked(s);
    rep.bytes_after = s->total_bytes;

    free(order);
    free(evicted_mask);

    nvmtl_prewarm_status_t flush_st = NVMTL_PREWARM_OK;
    if (rep.evicted_entries > 0 && (s->cfg.flags & NVMTL_PREWARM_CFG_SYNC_INDEX)) {
        flush_st = store_flush_locked(s);
    }

    if (out_report) *out_report = rep;
    return flush_st;
}

/* ---- Public Store API ---------------------------------------------------- */

void nvmtl_spv_prewarm_config_default(nvmtl_spv_prewarm_config_t *cfg)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof *cfg);
    cfg->max_bytes = NVMTL_PREWARM_DEFAULT_MAX_BYTES;
    cfg->max_payload_bytes = NVMTL_PREWARM_MAX_PAYLOAD_BYTES;
    cfg->flags = NVMTL_PREWARM_CFG_VERIFY_SHA256 |
                 NVMTL_PREWARM_CFG_QUARANTINE_BAD |
                 NVMTL_PREWARM_CFG_AUTO_EVICT |
                 NVMTL_PREWARM_CFG_SYNC_INDEX;
    cfg->clock_fn = NULL;
    cfg->clock_ctx = NULL;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_open(
    const char *cache_dir,
    const nvmtl_spv_prewarm_config_t *cfg,
    nvmtl_spv_prewarm_store_t **out_store)
{
    if (!cache_dir || cache_dir[0] == '\0' || !out_store) {
        return NVMTL_PREWARM_ERR_ARG;
    }
    *out_store = NULL;

    /* Ensure directory exists (create single leaf if needed). */
    struct stat st;
    if (stat(cache_dir, &st) != 0) {
        if (errno != ENOENT || mkdir(cache_dir, 0755) != 0) {
            return NVMTL_PREWARM_ERR_IO;
        }
    } else if (!S_ISDIR(st.st_mode)) {
        return NVMTL_PREWARM_ERR_PATH;
    }

    char resolved[PATH_MAX];
    if (!realpath(cache_dir, resolved)) {
        return NVMTL_PREWARM_ERR_PATH;
    }

    nvmtl_spv_prewarm_store_t *s = (nvmtl_spv_prewarm_store_t *)calloc(1u, sizeof(*s));
    if (!s) return NVMTL_PREWARM_ERR_OOM;

    if (pthread_mutex_init(&s->lock, NULL) != 0) {
        free(s);
        return NVMTL_PREWARM_ERR_IO;
    }

    nvmtl_spv_prewarm_config_default(&s->cfg);
    if (cfg) {
        s->cfg = *cfg;
        if (s->cfg.max_bytes == 0) s->cfg.max_bytes = NVMTL_PREWARM_DEFAULT_MAX_BYTES;
        if (s->cfg.max_payload_bytes == 0) {
            s->cfg.max_payload_bytes = NVMTL_PREWARM_MAX_PAYLOAD_BYTES;
        }
    }

    size_t rlen = strlen(resolved);
    if (rlen >= sizeof s->cache_dir) {
        pthread_mutex_destroy(&s->lock);
        free(s);
        return NVMTL_PREWARM_ERR_PATH;
    }
    memcpy(s->cache_dir, resolved, rlen + 1u);

    int ipn = snprintf(s->index_path, sizeof s->index_path, "%s/%s",
                       s->cache_dir, NVMTL_PREWARM_INDEX_FILENAME);
    if (ipn <= 0 || (size_t)ipn >= sizeof s->index_path) {
        pthread_mutex_destroy(&s->lock);
        free(s);
        return NVMTL_PREWARM_ERR_PATH;
    }

    /* Sweep any orphaned `*.tmp.<dead-pid>.<seq>` files from crashed/exited processes. */
    (void)nvmtl_spv_prewarm_cleanup_stale_temps(s->cache_dir, 60ULL, NULL);

    /* Fail-closed load: a corrupt or unknown-version manifest is quarantined
     * cleanly and the store opens with an empty live index (never crashes). */
    nvmtl_prewarm_status_t rst = store_reload_locked(s);
    if (rst != NVMTL_PREWARM_OK &&
        rst != NVMTL_PREWARM_ERR_CORRUPT &&
        rst != NVMTL_PREWARM_ERR_VERSION &&
        rst != NVMTL_PREWARM_ERR_OVERSIZE) {
        pthread_mutex_destroy(&s->lock);
        free(s->entries);
        free(s);
        return rst;
    }

    *out_store = s;
    return NVMTL_PREWARM_OK;
}

void nvmtl_spv_prewarm_store_close(nvmtl_spv_prewarm_store_t *store)
{
    if (!store) return;
    pthread_mutex_lock(&store->lock);
    free(store->entries);
    store->entries = NULL;
    store->count = 0;
    store->cap = 0;
    pthread_mutex_unlock(&store->lock);
    pthread_mutex_destroy(&store->lock);
    free(store);
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_reload(
    nvmtl_spv_prewarm_store_t *store)
{
    if (!store) return NVMTL_PREWARM_ERR_ARG;
    pthread_mutex_lock(&store->lock);
    nvmtl_prewarm_status_t st = store_reload_locked(store);
    pthread_mutex_unlock(&store->lock);
    return st;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_flush(
    nvmtl_spv_prewarm_store_t *store)
{
    if (!store) return NVMTL_PREWARM_ERR_ARG;
    pthread_mutex_lock(&store->lock);
    nvmtl_prewarm_status_t st = store_flush_locked(store);
    pthread_mutex_unlock(&store->lock);
    return st;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_put(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_key_t *key,
    const void *payload,
    size_t payload_len)
{
    if (!store || !key || (!payload && payload_len > 0)) {
        return NVMTL_PREWARM_ERR_ARG;
    }

    uint8_t key_id[NVMTL_PREWARM_SHA256_BYTES];
    nvmtl_prewarm_status_t kst = nvmtl_spv_prewarm_derive_key_id(key, key_id);
    if (kst != NVMTL_PREWARM_OK) return kst;

    char leaf[NVMTL_PREWARM_LEAF_MAX];
    kst = nvmtl_spv_prewarm_format_leaf(key, leaf, sizeof leaf);
    if (kst != NVMTL_PREWARM_OK) return kst;

    pthread_mutex_lock(&store->lock);

    if ((uint64_t)payload_len > store->cfg.max_payload_bytes) {
        pthread_mutex_unlock(&store->lock);
        return NVMTL_PREWARM_ERR_OVERSIZE;
    }

    char full_path[PATH_MAX];
    nvmtl_prewarm_status_t pst = nvmtl_spv_prewarm_resolve_safe_path(
        store->cache_dir, leaf, full_path, sizeof full_path);
    if (pst != NVMTL_PREWARM_OK) {
        store->telemetry.path_rejections++;
        pthread_mutex_unlock(&store->lock);
        return pst;
    }

    int with_sha = (store->cfg.flags & NVMTL_PREWARM_CFG_VERIFY_SHA256) != 0;
    uint32_t crc = 0;
    uint64_t fnv = 0;
    uint8_t sha[NVMTL_PREWARM_SHA256_BYTES];
    uint8_t *wire = NULL;
    size_t wire_len = 0;
    nvmtl_prewarm_status_t est = encode_payload_record(
        (const uint8_t *)payload, payload_len, with_sha,
        &crc, &fnv, sha, &wire, &wire_len);
    if (est != NVMTL_PREWARM_OK) {
        pthread_mutex_unlock(&store->lock);
        return est;
    }

    int do_fsync = (store->cfg.flags & NVMTL_PREWARM_CFG_FSYNC) != 0;
    if (atomic_write_file_opts(full_path, wire, wire_len, do_fsync) != 0) {
        free(wire);
        pthread_mutex_unlock(&store->lock);
        return NVMTL_PREWARM_ERR_IO;
    }
    free(wire);

    uint64_t now = store_now_ns(store);
    ssize_t existing = store_find_index_locked(store, key_id);
    if (existing >= 0) {
        nvmtl_spv_prewarm_entry_t *e = &store->entries[existing];
        e->key = *key;
        memcpy(e->leaf_name, leaf, sizeof e->leaf_name);
        e->payload_bytes = (uint64_t)payload_len;
        e->last_access_ns = now;
        e->payload_crc32c = crc;
        e->payload_fnv1a64 = fnv;
        memcpy(e->payload_sha256, sha, sizeof sha);
        e->entry_flags = with_sha ? NVMTL_PREWARM_ENTRY_HAS_SHA256 : 0u;
    } else {
        nvmtl_prewarm_status_t cst = store_ensure_cap_locked(store, store->count + 1u);
        if (cst != NVMTL_PREWARM_OK) {
            pthread_mutex_unlock(&store->lock);
            return cst;
        }
        nvmtl_spv_prewarm_entry_t *e = &store->entries[store->count++];
        memset(e, 0, sizeof *e);
        memcpy(e->key_id, key_id, sizeof key_id);
        e->key = *key;
        memcpy(e->leaf_name, leaf, sizeof e->leaf_name);
        e->payload_bytes = (uint64_t)payload_len;
        e->created_ns = now;
        e->last_access_ns = now;
        e->hit_count = 0;
        e->payload_crc32c = crc;
        e->payload_fnv1a64 = fnv;
        memcpy(e->payload_sha256, sha, sizeof sha);
        e->entry_flags = with_sha ? NVMTL_PREWARM_ENTRY_HAS_SHA256 : 0u;
    }

    store_recompute_total_locked(store);
    store->telemetry.stores++;

    if ((store->cfg.flags & NVMTL_PREWARM_CFG_AUTO_EVICT) &&
        store->total_bytes > store->cfg.max_bytes) {
        (void)store_evict_lru_locked(store, store->cfg.max_bytes, NULL);
    }

    nvmtl_prewarm_status_t fst = NVMTL_PREWARM_OK;
    if (store->cfg.flags & NVMTL_PREWARM_CFG_SYNC_INDEX) {
        fst = store_flush_locked(store);
    }

    pthread_mutex_unlock(&store->lock);
    return fst;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_load(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_key_t *key,
    uint8_t **out_buf,
    size_t *out_len)
{
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    if (!store || !key || !out_buf || !out_len) return NVMTL_PREWARM_ERR_ARG;

    uint8_t key_id[NVMTL_PREWARM_SHA256_BYTES];
    nvmtl_prewarm_status_t kst = nvmtl_spv_prewarm_derive_key_id(key, key_id);
    if (kst != NVMTL_PREWARM_OK) return kst;

    pthread_mutex_lock(&store->lock);

    ssize_t idx = store_find_index_locked(store, key_id);
    if (idx < 0) {
        store->telemetry.misses++;
        pthread_mutex_unlock(&store->lock);
        return NVMTL_PREWARM_ERR_MISS;
    }

    nvmtl_spv_prewarm_entry_t snap = store->entries[idx];
    char full_path[PATH_MAX];
    nvmtl_prewarm_status_t pst = nvmtl_spv_prewarm_resolve_safe_path(
        store->cache_dir, snap.leaf_name, full_path, sizeof full_path);
    if (pst != NVMTL_PREWARM_OK) {
        store->telemetry.path_rejections++;
        store->telemetry.misses++;
        store_remove_at_locked(store, (size_t)idx);
        pthread_mutex_unlock(&store->lock);
        return NVMTL_PREWARM_ERR_PATH;
    }

    const size_t max_wire =
        NVMTL_PREWARM_PAYLOAD_HEADER_BYTES + (size_t)store->cfg.max_payload_bytes;
    uint8_t *wire = NULL;
    size_t wire_len = 0;
    nvmtl_prewarm_status_t rst = read_regular_file_bounded(
        full_path, max_wire, &wire, &wire_len);

    if (rst != NVMTL_PREWARM_OK) {
        store->telemetry.misses++;
        if (rst == NVMTL_PREWARM_ERR_CORRUPT || rst == NVMTL_PREWARM_ERR_OVERSIZE) {
            store->telemetry.corrupt_rejections++;
            quarantine_or_unlink(store->cache_dir, full_path, snap.leaf_name,
                                 (store->cfg.flags & NVMTL_PREWARM_CFG_QUARANTINE_BAD) != 0);
        }
        store_remove_at_locked(store, (size_t)idx);
        if (store->cfg.flags & NVMTL_PREWARM_CFG_SYNC_INDEX) {
            (void)store_flush_locked(store);
        }
        pthread_mutex_unlock(&store->lock);
        return rst;
    }

    int req_sha = (store->cfg.flags & NVMTL_PREWARM_CFG_VERIFY_SHA256) != 0;
    uint8_t *payload = NULL;
    size_t payload_len = 0;
    nvmtl_prewarm_status_t dst = decode_and_verify_payload_record(
        wire, wire_len, store->cfg.max_payload_bytes, req_sha, &snap,
        &payload, &payload_len);
    free(wire);

    if (dst != NVMTL_PREWARM_OK) {
        store->telemetry.misses++;
        if (dst == NVMTL_PREWARM_ERR_CORRUPT ||
            dst == NVMTL_PREWARM_ERR_VERSION ||
            dst == NVMTL_PREWARM_ERR_OVERSIZE) {
            store->telemetry.corrupt_rejections++;
            quarantine_or_unlink(store->cache_dir, full_path, snap.leaf_name,
                                 (store->cfg.flags & NVMTL_PREWARM_CFG_QUARANTINE_BAD) != 0);
            store_remove_at_locked(store, (size_t)idx);
            if (store->cfg.flags & NVMTL_PREWARM_CFG_SYNC_INDEX) {
                (void)store_flush_locked(store);
            }
        }
        pthread_mutex_unlock(&store->lock);
        return dst;
    }

    /* Update hit counter and LRU timestamp. */
    store->entries[idx].hit_count++;
    store->entries[idx].last_access_ns = store_now_ns(store);
    store->telemetry.hits++;

    pthread_mutex_unlock(&store->lock);
    *out_buf = payload;
    *out_len = payload_len;
    return NVMTL_PREWARM_OK;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_stat(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_key_t *key,
    nvmtl_spv_prewarm_entry_t *out_entry)
{
    if (!store || !key) return NVMTL_PREWARM_ERR_ARG;

    uint8_t key_id[NVMTL_PREWARM_SHA256_BYTES];
    nvmtl_prewarm_status_t kst = nvmtl_spv_prewarm_derive_key_id(key, key_id);
    if (kst != NVMTL_PREWARM_OK) return kst;

    pthread_mutex_lock(&store->lock);
    ssize_t idx = store_find_index_locked(store, key_id);
    if (idx < 0) {
        pthread_mutex_unlock(&store->lock);
        return NVMTL_PREWARM_ERR_MISS;
    }
    if (out_entry) *out_entry = store->entries[idx];
    pthread_mutex_unlock(&store->lock);
    return NVMTL_PREWARM_OK;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_remove(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_key_t *key)
{
    if (!store || !key) return NVMTL_PREWARM_ERR_ARG;

    uint8_t key_id[NVMTL_PREWARM_SHA256_BYTES];
    nvmtl_prewarm_status_t kst = nvmtl_spv_prewarm_derive_key_id(key, key_id);
    if (kst != NVMTL_PREWARM_OK) return kst;

    pthread_mutex_lock(&store->lock);
    ssize_t idx = store_find_index_locked(store, key_id);
    if (idx < 0) {
        pthread_mutex_unlock(&store->lock);
        return NVMTL_PREWARM_ERR_MISS;
    }

    char full_path[PATH_MAX];
    if (nvmtl_spv_prewarm_resolve_safe_path(store->cache_dir, store->entries[idx].leaf_name,
                                            full_path, sizeof full_path) == NVMTL_PREWARM_OK) {
        (void)unlink(full_path);
    }
    store_remove_at_locked(store, (size_t)idx);

    nvmtl_prewarm_status_t fst = NVMTL_PREWARM_OK;
    if (store->cfg.flags & NVMTL_PREWARM_CFG_SYNC_INDEX) {
        fst = store_flush_locked(store);
    }
    pthread_mutex_unlock(&store->lock);
    return fst;
}

size_t nvmtl_spv_prewarm_store_entry_count(nvmtl_spv_prewarm_store_t *store)
{
    if (!store) return 0;
    pthread_mutex_lock(&store->lock);
    size_t n = store->count;
    pthread_mutex_unlock(&store->lock);
    return n;
}

uint64_t nvmtl_spv_prewarm_store_total_bytes(nvmtl_spv_prewarm_store_t *store)
{
    if (!store) return 0;
    pthread_mutex_lock(&store->lock);
    uint64_t b = store->total_bytes;
    pthread_mutex_unlock(&store->lock);
    return b;
}

void nvmtl_spv_prewarm_store_get_telemetry(
    nvmtl_spv_prewarm_store_t *store,
    nvmtl_spv_prewarm_telemetry_t *out_telemetry)
{
    if (!store || !out_telemetry) return;
    pthread_mutex_lock(&store->lock);
    *out_telemetry = store->telemetry;
    pthread_mutex_unlock(&store->lock);
}

void nvmtl_spv_prewarm_store_reset_telemetry(nvmtl_spv_prewarm_store_t *store)
{
    if (!store) return;
    pthread_mutex_lock(&store->lock);
    memset(&store->telemetry, 0, sizeof store->telemetry);
    pthread_mutex_unlock(&store->lock);
}

/* ---- Bounded LRU Eviction Public API ------------------------------------- */

nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_evict_lru(
    nvmtl_spv_prewarm_store_t *store,
    uint64_t max_bytes,
    nvmtl_spv_prewarm_evict_report_t *out_report)
{
    if (!store) return NVMTL_PREWARM_ERR_ARG;
    pthread_mutex_lock(&store->lock);
    nvmtl_prewarm_status_t st = store_evict_lru_locked(store, max_bytes, out_report);
    pthread_mutex_unlock(&store->lock);
    return st;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_evict_lru(
    const char *dir,
    uint64_t max_bytes,
    nvmtl_spv_prewarm_evict_report_t *out_report)
{
    if (!dir || dir[0] == '\0') return NVMTL_PREWARM_ERR_ARG;

    nvmtl_spv_prewarm_config_t cfg;
    nvmtl_spv_prewarm_config_default(&cfg);
    cfg.max_bytes = max_bytes;
    cfg.flags = NVMTL_PREWARM_CFG_VERIFY_SHA256 |
                NVMTL_PREWARM_CFG_QUARANTINE_BAD |
                NVMTL_PREWARM_CFG_SYNC_INDEX;

    nvmtl_spv_prewarm_store_t *store = NULL;
    nvmtl_prewarm_status_t st = nvmtl_spv_prewarm_store_open(dir, &cfg, &store);
    if (st != NVMTL_PREWARM_OK) return st;

    st = nvmtl_spv_prewarm_store_evict_lru(store, max_bytes, out_report);
    nvmtl_spv_prewarm_store_close(store);
    return st;
}

/* ---- Per-App Hot-Set Prewarm Planner ------------------------------------- */

static int hotset_matches(const nvmtl_spv_prewarm_entry_t *e,
                          const nvmtl_spv_prewarm_hotset_filter_t *f)
{
    if (!f) return 1;
    if (f->app_bundle_id && f->app_bundle_id[0] != '\0') {
        if (strcmp(e->key.app_bundle_id, f->app_bundle_id) != 0) return 0;
    }
    if (f->mesa_radv_fingerprint && f->mesa_radv_fingerprint[0] != '\0') {
        if (strcmp(e->key.mesa_radv_fingerprint, f->mesa_radv_fingerprint) != 0) return 0;
    }
    if (f->driver_abi_version != 0u && e->key.driver_abi_version != f->driver_abi_version) {
        return 0;
    }
    if (f->wave_size != 0u && e->key.wave_size != f->wave_size) {
        return 0;
    }
    if (f->backend != NVMTL_PREWARM_BACKEND_INVALID && e->key.backend != f->backend) {
        return 0;
    }
    uint32_t smask = f->stage_mask ? f->stage_mask : NVMTL_PREWARM_STAGE_MASK_ALL;
    if ((stage_to_mask_bit(e->key.stage) & smask) == 0u) {
        return 0;
    }
    return 1;
}

/* Higher priority_score comes first; tie-break by hit_count, last_access_ns, key_id. */
static int cmp_hotset_item(const void *a, const void *b)
{
    const nvmtl_spv_prewarm_hotset_item_t *ia = (const nvmtl_spv_prewarm_hotset_item_t *)a;
    const nvmtl_spv_prewarm_hotset_item_t *ib = (const nvmtl_spv_prewarm_hotset_item_t *)b;
    if (ia->priority_score > ib->priority_score) return -1;
    if (ia->priority_score < ib->priority_score) return 1;
    if (ia->hit_count > ib->hit_count) return -1;
    if (ia->hit_count < ib->hit_count) return 1;
    if (ia->last_access_ns > ib->last_access_ns) return -1;
    if (ia->last_access_ns < ib->last_access_ns) return 1;
    return memcmp(ia->key_id, ib->key_id, NVMTL_PREWARM_SHA256_BYTES);
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_plan_hotset(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_hotset_filter_t *filter,
    nvmtl_spv_prewarm_hotset_item_t *out_items,
    size_t max_items,
    size_t *out_count)
{
    if (out_count) *out_count = 0;
    if (!store || !out_count || (max_items > 0 && !out_items)) {
        return NVMTL_PREWARM_ERR_ARG;
    }
    if (max_items == 0) return NVMTL_PREWARM_OK;

    pthread_mutex_lock(&store->lock);
    if (store->count == 0) {
        pthread_mutex_unlock(&store->lock);
        return NVMTL_PREWARM_OK;
    }

    nvmtl_spv_prewarm_hotset_item_t *all = (nvmtl_spv_prewarm_hotset_item_t *)malloc(
        store->count * sizeof(*all));
    if (!all) {
        pthread_mutex_unlock(&store->lock);
        return NVMTL_PREWARM_ERR_OOM;
    }

    size_t matched = 0;
    uint64_t newest_ns = 0;
    for (size_t i = 0; i < store->count; ++i) {
        const nvmtl_spv_prewarm_entry_t *e = &store->entries[i];
        if (!hotset_matches(e, filter)) continue;
        if (e->last_access_ns > newest_ns) newest_ns = e->last_access_ns;

        nvmtl_spv_prewarm_hotset_item_t *it = &all[matched++];
        memset(it, 0, sizeof *it);
        it->key = e->key;
        memcpy(it->key_id, e->key_id, sizeof it->key_id);
        memcpy(it->leaf_name, e->leaf_name, sizeof it->leaf_name);
        it->payload_bytes = e->payload_bytes;
        it->hit_count = e->hit_count;
        it->last_access_ns = e->last_access_ns;
    }
    pthread_mutex_unlock(&store->lock);

    /* Priority favors frequency strongly (hit_count * 1024), with a bounded
     * recency bonus (0..255) and mild preference for 3D VS/PS graphics shaders
     * (+16) so first-frame draw pipelines warm before auxiliary compute passes. */
    for (size_t i = 0; i < matched; ++i) {
        uint64_t hits = all[i].hit_count;
        uint64_t freq_term = (hits > (UINT64_MAX / 2048ULL))
                                 ? (UINT64_MAX / 2ULL)
                                 : (hits * 1024ULL);
        uint64_t recency_bonus = 0;
        if (newest_ns > 0) {
            uint64_t age_s = (newest_ns >= all[i].last_access_ns)
                                 ? ((newest_ns - all[i].last_access_ns) / 1000000000ULL)
                                 : 0ULL;
            recency_bonus = (age_s >= 255ULL) ? 0ULL : (255ULL - age_s);
        }
        uint64_t stage_bonus = (all[i].key.stage == NVMTL_PREWARM_STAGE_VS ||
                                all[i].key.stage == NVMTL_PREWARM_STAGE_PS)
                                   ? 16ULL
                                   : 0ULL;
        all[i].priority_score = freq_term + recency_bonus + stage_bonus;
    }

    if (matched > 1u) {
        qsort(all, matched, sizeof(*all), cmp_hotset_item);
    }

    size_t emit = matched < max_items ? matched : max_items;
    if (emit > 0) {
        memcpy(out_items, all, emit * sizeof(*out_items));
    }
    free(all);
    *out_count = emit;
    return NVMTL_PREWARM_OK;
}

/* ---- Async Background Prewarm Queue -------------------------------------- */

struct nvmtl_spv_prewarm_queue {
    nvmtl_spv_prewarm_store_t    *store;
    nvmtl_spv_prewarm_callback_fn callback;
    void                         *user_ctx;

    pthread_mutex_t               lock;
    pthread_cond_t                cv_not_empty;
    pthread_cond_t                cv_idle;

    nvmtl_spv_prewarm_key_t      *ring;
    size_t                        cap;
    size_t                        head;
    size_t                        tail;
    size_t                        queued;
    size_t                        in_flight;
    int                           stopping;

    pthread_t                    *workers;
    size_t                        num_workers;
};

static void *prewarm_worker_main(void *arg)
{
    nvmtl_spv_prewarm_queue_t *q = (nvmtl_spv_prewarm_queue_t *)arg;

    for (;;) {
        pthread_mutex_lock(&q->lock);
        while (q->queued == 0 && !q->stopping) {
            pthread_cond_wait(&q->cv_not_empty, &q->lock);
        }
        if (q->queued == 0 && q->stopping) {
            pthread_mutex_unlock(&q->lock);
            break;
        }

        nvmtl_spv_prewarm_key_t key = q->ring[q->head];
        q->head = (q->head + 1u) % q->cap;
        q->queued--;
        q->in_flight++;
        pthread_mutex_unlock(&q->lock);

        uint8_t *payload = NULL;
        size_t payload_len = 0;
        nvmtl_prewarm_status_t lst = nvmtl_spv_prewarm_store_load(
            q->store, &key, &payload, &payload_len);

        int ok = 0;
        if (lst == NVMTL_PREWARM_OK) {
            if (!q->callback || q->callback(&key, payload, payload_len, q->user_ctx) == 0) {
                ok = 1;
            }
            free(payload);
        }

        pthread_mutex_lock(&q->store->lock);
        if (ok) {
            q->store->telemetry.prewarmed_entries++;
            uint8_t key_id[NVMTL_PREWARM_SHA256_BYTES];
            if (nvmtl_spv_prewarm_derive_key_id(&key, key_id) == NVMTL_PREWARM_OK) {
                ssize_t idx = store_find_index_locked(q->store, key_id);
                if (idx >= 0) {
                    q->store->entries[idx].entry_flags |= NVMTL_PREWARM_ENTRY_PREWARMED;
                }
            }
        } else {
            q->store->telemetry.prewarm_failures++;
        }
        pthread_mutex_unlock(&q->store->lock);

        pthread_mutex_lock(&q->lock);
        q->in_flight--;
        if (q->queued == 0 && q->in_flight == 0) {
            pthread_cond_broadcast(&q->cv_idle);
        }
        pthread_mutex_unlock(&q->lock);
    }

    return NULL;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_queue_create(
    nvmtl_spv_prewarm_store_t *store,
    size_t queue_capacity,
    size_t num_workers,
    nvmtl_spv_prewarm_callback_fn callback,
    void *user_ctx,
    nvmtl_spv_prewarm_queue_t **out_queue)
{
    if (!store || !out_queue) return NVMTL_PREWARM_ERR_ARG;
    *out_queue = NULL;

    if (queue_capacity == 0) queue_capacity = 64u;
    if (queue_capacity > 4096u) queue_capacity = 4096u;
    if (num_workers == 0) num_workers = 1u;
    if (num_workers > 2u) num_workers = 2u; /* conservative background concurrency */

    nvmtl_spv_prewarm_queue_t *q = (nvmtl_spv_prewarm_queue_t *)calloc(1u, sizeof(*q));
    if (!q) return NVMTL_PREWARM_ERR_OOM;

    q->ring = (nvmtl_spv_prewarm_key_t *)calloc(queue_capacity, sizeof(*q->ring));
    q->workers = (pthread_t *)calloc(num_workers, sizeof(*q->workers));
    if (!q->ring || !q->workers) {
        free(q->ring);
        free(q->workers);
        free(q);
        return NVMTL_PREWARM_ERR_OOM;
    }

    if (pthread_mutex_init(&q->lock, NULL) != 0) {
        free(q->ring);
        free(q->workers);
        free(q);
        return NVMTL_PREWARM_ERR_IO;
    }
    if (pthread_cond_init(&q->cv_not_empty, NULL) != 0) {
        pthread_mutex_destroy(&q->lock);
        free(q->ring);
        free(q->workers);
        free(q);
        return NVMTL_PREWARM_ERR_IO;
    }
    if (pthread_cond_init(&q->cv_idle, NULL) != 0) {
        pthread_cond_destroy(&q->cv_not_empty);
        pthread_mutex_destroy(&q->lock);
        free(q->ring);
        free(q->workers);
        free(q);
        return NVMTL_PREWARM_ERR_IO;
    }

    q->store = store;
    q->callback = callback;
    q->user_ctx = user_ctx;
    q->cap = queue_capacity;

    size_t started = 0;
    for (size_t i = 0; i < num_workers; ++i) {
        if (pthread_create(&q->workers[i], NULL, prewarm_worker_main, q) != 0) {
            break;
        }
        started++;
    }
    q->num_workers = started;

    if (started == 0) {
        pthread_cond_destroy(&q->cv_idle);
        pthread_cond_destroy(&q->cv_not_empty);
        pthread_mutex_destroy(&q->lock);
        free(q->ring);
        free(q->workers);
        free(q);
        return NVMTL_PREWARM_ERR_IO;
    }

    *out_queue = q;
    return NVMTL_PREWARM_OK;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_queue_enqueue(
    nvmtl_spv_prewarm_queue_t *queue,
    const nvmtl_spv_prewarm_key_t *key)
{
    if (!queue || !key) return NVMTL_PREWARM_ERR_ARG;
    nvmtl_prewarm_status_t kst = validate_key(key);
    if (kst != NVMTL_PREWARM_OK) return kst;

    pthread_mutex_lock(&queue->lock);
    if (queue->stopping) {
        pthread_mutex_unlock(&queue->lock);
        return NVMTL_PREWARM_ERR_STOPPED;
    }
    if (queue->queued >= queue->cap) {
        pthread_mutex_unlock(&queue->lock);
        pthread_mutex_lock(&queue->store->lock);
        queue->store->telemetry.prewarm_dropped++;
        pthread_mutex_unlock(&queue->store->lock);
        return NVMTL_PREWARM_ERR_QUEUE_FULL;
    }

    queue->ring[queue->tail] = *key;
    queue->tail = (queue->tail + 1u) % queue->cap;
    queue->queued++;
    pthread_cond_signal(&queue->cv_not_empty);
    pthread_mutex_unlock(&queue->lock);
    return NVMTL_PREWARM_OK;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_queue_enqueue_hotset(
    nvmtl_spv_prewarm_queue_t *queue,
    const nvmtl_spv_prewarm_hotset_filter_t *filter,
    size_t max_items,
    size_t *out_enqueued)
{
    if (out_enqueued) *out_enqueued = 0;
    if (!queue) return NVMTL_PREWARM_ERR_ARG;
    if (max_items == 0) return NVMTL_PREWARM_OK;

    nvmtl_spv_prewarm_hotset_item_t *items = (nvmtl_spv_prewarm_hotset_item_t *)malloc(
        max_items * sizeof(*items));
    if (!items) return NVMTL_PREWARM_ERR_OOM;

    size_t planned = 0;
    nvmtl_prewarm_status_t pst = nvmtl_spv_prewarm_plan_hotset(
        queue->store, filter, items, max_items, &planned);
    if (pst != NVMTL_PREWARM_OK) {
        free(items);
        return pst;
    }

    size_t enqueued = 0;
    for (size_t i = 0; i < planned; ++i) {
        nvmtl_prewarm_status_t est = nvmtl_spv_prewarm_queue_enqueue(queue, &items[i].key);
        if (est == NVMTL_PREWARM_OK) {
            enqueued++;
        } else if (est == NVMTL_PREWARM_ERR_QUEUE_FULL || est == NVMTL_PREWARM_ERR_STOPPED) {
            break;
        }
    }

    free(items);
    if (out_enqueued) *out_enqueued = enqueued;
    return NVMTL_PREWARM_OK;
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_queue_drain(
    nvmtl_spv_prewarm_queue_t *queue)
{
    if (!queue) return NVMTL_PREWARM_ERR_ARG;
    pthread_mutex_lock(&queue->lock);
    while (queue->queued > 0 || queue->in_flight > 0) {
        pthread_cond_wait(&queue->cv_idle, &queue->lock);
    }
    pthread_mutex_unlock(&queue->lock);
    return NVMTL_PREWARM_OK;
}

void nvmtl_spv_prewarm_queue_destroy(nvmtl_spv_prewarm_queue_t *queue)
{
    if (!queue) return;

    pthread_mutex_lock(&queue->lock);
    queue->stopping = 1;
    pthread_cond_broadcast(&queue->cv_not_empty);
    pthread_mutex_unlock(&queue->lock);

    for (size_t i = 0; i < queue->num_workers; ++i) {
        (void)pthread_join(queue->workers[i], NULL);
    }

    pthread_cond_destroy(&queue->cv_idle);
    pthread_cond_destroy(&queue->cv_not_empty);
    pthread_mutex_destroy(&queue->lock);
    free(queue->ring);
    free(queue->workers);
    free(queue);
}

/* ---- Phase 2 Driver Wiring Helpers --------------------------------------- */

int nvmtl_spv_prewarm_env_enabled(const char *env_val)
{
    if (!env_val || env_val[0] == '\0') return 0;
    if (strcmp(env_val, "1") == 0 ||
        strcmp(env_val, "true") == 0 ||
        strcmp(env_val, "yes") == 0 ||
        strcmp(env_val, "on") == 0) {
        return 1;
    }
    return 0;
}

uint64_t nvmtl_spv_prewarm_parse_max_bytes(const char *env_val)
{
    if (!env_val || env_val[0] == '\0') {
        return NVMTL_PREWARM_DEFAULT_MAX_BYTES;
    }
    /* Strictly accept unsigned decimal digits (optional surrounding whitespace). */
    const char *p = env_val;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p < '0' || *p > '9') return NVMTL_PREWARM_DEFAULT_MAX_BYTES;

    uint64_t mib = 0;
    while (*p >= '0' && *p <= '9') {
        uint64_t d = (uint64_t)(*p - '0');
        if (mib > NVMTL_PREWARM_MAX_MAX_MIB) {
            mib = NVMTL_PREWARM_MAX_MAX_MIB;
        } else {
            mib = mib * 10ULL + d;
        }
        ++p;
    }
    while (*p == ' ' || *p == '\t') ++p;
    if (*p != '\0') return NVMTL_PREWARM_DEFAULT_MAX_BYTES;

    if (mib < NVMTL_PREWARM_MIN_MAX_MIB) mib = NVMTL_PREWARM_MIN_MAX_MIB;
    if (mib > NVMTL_PREWARM_MAX_MAX_MIB) mib = NVMTL_PREWARM_MAX_MAX_MIB;
    return mib * 1024ULL * 1024ULL;
}

nvmtl_prewarm_stage_t nvmtl_spv_prewarm_stage_from_str(const char *stage)
{
    if (!stage || stage[0] == '\0') return NVMTL_PREWARM_STAGE_INVALID;
    if (strcmp(stage, "vertex") == 0 || strcmp(stage, "vs") == 0) {
        return NVMTL_PREWARM_STAGE_VS;
    }
    if (strcmp(stage, "fragment") == 0 || strcmp(stage, "ps") == 0) {
        return NVMTL_PREWARM_STAGE_PS;
    }
    if (strcmp(stage, "kernel") == 0 || strcmp(stage, "cs") == 0) {
        return NVMTL_PREWARM_STAGE_CS;
    }
    return NVMTL_PREWARM_STAGE_INVALID;
}

nvmtl_prewarm_backend_t nvmtl_spv_prewarm_backend_from_xlate(
    const char *xlate_tag,
    int bindless_all_disabled)
{
    if (bindless_all_disabled) return NVMTL_PREWARM_BACKEND_NATIVE_NB;
    if (xlate_tag && xlate_tag[0] != '\0') {
        size_t xlen = strlen(xlate_tag);
        size_t suf_len = sizeof(NVMTL_PREWARM_XLATE_NB_SUFFIX) - 1u;
        if (xlen >= suf_len &&
            strcmp(xlate_tag + xlen - suf_len, NVMTL_PREWARM_XLATE_NB_SUFFIX) == 0) {
            return NVMTL_PREWARM_BACKEND_NATIVE_NB;
        }
    }
    return NVMTL_PREWARM_BACKEND_RADV;
}

uint32_t nvmtl_spv_prewarm_wave_size_from_env(const char *wave_env)
{
    if (wave_env && strcmp(wave_env, "64") == 0) return 64u;
    return NVMTL_PREWARM_DEFAULT_WAVE_SIZE;
}

static void sanitize_token_copy(char *dst, size_t dst_cap, const char *src)
{
    if (!dst || dst_cap == 0) return;
    dst[0] = '\0';
    if (!src || src[0] == '\0') return;

    size_t out = 0;
    int prev_dot = 0;
    for (size_t i = 0; src[i] != '\0' && out + 1u < dst_cap; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20u || c >= 0x7Fu) continue;
        if (c == '/' || c == '\\') c = '_';
        if (c == '.') {
            if (prev_dot) continue; /* collapse ".." */
            prev_dot = 1;
        } else {
            prev_dot = 0;
        }
        dst[out++] = (char)c;
    }
    dst[out] = '\0';
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_build_library_key(
    uint32_t driver_abi_version,
    uint32_t wave_size,
    const char *contract_version,
    const char *mesa_radv_fp,
    const char *xlate_tag,
    int bindless_all_disabled,
    const char *stage_str,
    const char *profile_tag,
    const char *app_id,
    const uint8_t air_sha256[NVMTL_PREWARM_SHA256_BYTES],
    nvmtl_spv_prewarm_key_t *out_key)
{
    if (!out_key || !air_sha256) return NVMTL_PREWARM_ERR_ARG;

    nvmtl_prewarm_stage_t stage = nvmtl_spv_prewarm_stage_from_str(stage_str);
    if (stage == NVMTL_PREWARM_STAGE_INVALID) return NVMTL_PREWARM_ERR_ARG;

    nvmtl_spv_prewarm_key_init(out_key);
    out_key->driver_abi_version = driver_abi_version ? driver_abi_version
                                                     : NVMTL_PREWARM_DRIVER_ABI_VERSION;
    out_key->wave_size = (wave_size == 64u) ? 64u : NVMTL_PREWARM_DEFAULT_WAVE_SIZE;
    out_key->backend = nvmtl_spv_prewarm_backend_from_xlate(xlate_tag, bindless_all_disabled);
    out_key->stage = stage;

    if (contract_version && contract_version[0] != '\0') {
        sanitize_token_copy(out_key->contract_version, sizeof out_key->contract_version,
                            contract_version);
    }
    if (out_key->contract_version[0] == '\0') {
        memcpy(out_key->contract_version, NVMTL_PREWARM_DEFAULT_CONTRACT,
               sizeof NVMTL_PREWARM_DEFAULT_CONTRACT);
    }

    const char *fp_src = NULL;
    if (mesa_radv_fp && mesa_radv_fp[0] != '\0') {
        fp_src = mesa_radv_fp;
    } else if (xlate_tag && xlate_tag[0] != '\0' && strcmp(xlate_tag, "untagged") != 0) {
        fp_src = xlate_tag;
    } else {
        fp_src = "radv-default";
    }
    sanitize_token_copy(out_key->mesa_radv_fingerprint, sizeof out_key->mesa_radv_fingerprint,
                        fp_src);
    if (out_key->mesa_radv_fingerprint[0] == '\0') {
        snprintf(out_key->mesa_radv_fingerprint, sizeof out_key->mesa_radv_fingerprint,
                 "%s", "radv-default");
    }

    sanitize_token_copy(out_key->profile_tag, sizeof out_key->profile_tag, profile_tag);
    sanitize_token_copy(out_key->app_bundle_id, sizeof out_key->app_bundle_id, app_id);
    memcpy(out_key->air_sha256, air_sha256, NVMTL_PREWARM_SHA256_BYTES);

    return validate_key(out_key);
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_store_record_event(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_key_t *key,
    const void *payload,
    size_t payload_len,
    int is_hit)
{
    if (!store || !key) return NVMTL_PREWARM_ERR_ARG;

    uint8_t key_id[NVMTL_PREWARM_SHA256_BYTES];
    nvmtl_prewarm_status_t kst = nvmtl_spv_prewarm_derive_key_id(key, key_id);
    if (kst != NVMTL_PREWARM_OK) return kst;

    if (is_hit) {
        pthread_mutex_lock(&store->lock);
        ssize_t idx = store_find_index_locked(store, key_id);
        if (idx >= 0) {
            store->entries[idx].hit_count++;
            store->entries[idx].last_access_ns = store_now_ns(store);
            if (key->app_bundle_id[0] != '\0' &&
                store->entries[idx].key.app_bundle_id[0] == '\0') {
                memcpy(store->entries[idx].key.app_bundle_id, key->app_bundle_id,
                       sizeof store->entries[idx].key.app_bundle_id);
            }
            store->telemetry.hits++;
            nvmtl_prewarm_status_t fst = NVMTL_PREWARM_OK;
            if (store->cfg.flags & NVMTL_PREWARM_CFG_SYNC_INDEX) {
                fst = store_flush_locked(store);
            }
            pthread_mutex_unlock(&store->lock);
            return fst;
        }
        pthread_mutex_unlock(&store->lock);

        /* Hit in legacy spvcache not yet tracked in prewarm index: backfill if
         * caller provided the verified payload. */
        if (!payload || payload_len == 0) return NVMTL_PREWARM_ERR_MISS;
        nvmtl_prewarm_status_t pst = nvmtl_spv_prewarm_store_put(
            store, key, payload, payload_len);
        if (pst != NVMTL_PREWARM_OK) return pst;

        pthread_mutex_lock(&store->lock);
        ssize_t nidx = store_find_index_locked(store, key_id);
        if (nidx >= 0) {
            store->entries[nidx].hit_count++;
            store->entries[nidx].last_access_ns = store_now_ns(store);
            store->telemetry.hits++;
            if (store->cfg.flags & NVMTL_PREWARM_CFG_SYNC_INDEX) {
                (void)store_flush_locked(store);
            }
        }
        pthread_mutex_unlock(&store->lock);
        return NVMTL_PREWARM_OK;
    }

    if (!payload || payload_len == 0) return NVMTL_PREWARM_ERR_ARG;
    return nvmtl_spv_prewarm_store_put(store, key, payload, payload_len);
}

nvmtl_prewarm_status_t nvmtl_spv_prewarm_run_hotset_pass(
    nvmtl_spv_prewarm_store_t *store,
    const nvmtl_spv_prewarm_hotset_filter_t *filter,
    size_t max_items,
    uint64_t max_bytes,
    nvmtl_spv_prewarm_callback_fn callback,
    void *user_ctx,
    nvmtl_spv_prewarm_pass_report_t *out_report)
{
    nvmtl_spv_prewarm_pass_report_t rep;
    memset(&rep, 0, sizeof rep);
    if (out_report) *out_report = rep;
    if (!store) return NVMTL_PREWARM_ERR_ARG;

    if (max_items == 0) max_items = NVMTL_PREWARM_DEFAULT_HOTSET_LIMIT;
    if (max_items > NVMTL_PREWARM_MAX_HOTSET_LIMIT) {
        max_items = NVMTL_PREWARM_MAX_HOTSET_LIMIT;
    }

    nvmtl_spv_prewarm_hotset_item_t *items = (nvmtl_spv_prewarm_hotset_item_t *)malloc(
        max_items * sizeof(*items));
    if (!items) return NVMTL_PREWARM_ERR_OOM;

    size_t planned = 0;
    nvmtl_prewarm_status_t pst = nvmtl_spv_prewarm_plan_hotset(
        store, filter, items, max_items, &planned);
    if (pst != NVMTL_PREWARM_OK) {
        free(items);
        return pst;
    }
    rep.planned = planned;

    for (size_t i = 0; i < planned; ++i) {
        uint8_t *payload = NULL;
        size_t payload_len = 0;
        nvmtl_prewarm_status_t lst = nvmtl_spv_prewarm_store_load(
            store, &items[i].key, &payload, &payload_len);
        if (lst == NVMTL_PREWARM_OK) {
            int cb_ok = (!callback ||
                         callback(&items[i].key, payload, payload_len, user_ctx) == 0);
            free(payload);

            pthread_mutex_lock(&store->lock);
            if (cb_ok) {
                rep.warmed++;
                rep.bytes_warmed += (uint64_t)payload_len;
                store->telemetry.prewarmed_entries++;
                ssize_t idx = store_find_index_locked(store, items[i].key_id);
                if (idx >= 0) {
                    store->entries[idx].entry_flags |= NVMTL_PREWARM_ENTRY_PREWARMED;
                }
            } else {
                rep.failed++;
                store->telemetry.prewarm_failures++;
            }
            pthread_mutex_unlock(&store->lock);
        } else {
            if (lst == NVMTL_PREWARM_ERR_CORRUPT ||
                lst == NVMTL_PREWARM_ERR_VERSION ||
                lst == NVMTL_PREWARM_ERR_OVERSIZE ||
                lst == NVMTL_PREWARM_ERR_PATH) {
                rep.verified_corrupt++;
            } else {
                rep.failed++;
            }
            pthread_mutex_lock(&store->lock);
            store->telemetry.prewarm_failures++;
            pthread_mutex_unlock(&store->lock);
        }
    }
    free(items);

    /* Enforce bounded LRU eviction cap after hot-set verification pass. */
    uint64_t cap_bytes = max_bytes ? max_bytes : NVMTL_PREWARM_DEFAULT_MAX_BYTES;
    (void)nvmtl_spv_prewarm_store_evict_lru(store, cap_bytes, &rep.evict);

    if (out_report) *out_report = rep;
    return NVMTL_PREWARM_OK;
}
