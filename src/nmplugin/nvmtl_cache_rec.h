/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Bounded, checksummed, atomically written on-disk cache records.
 *
 * A record is a fixed 48-byte header followed by its payload:
 *
 *   off  size  field
 *     0     4  magic "NVC1"
 *     4     2  record format version, little endian
 *     6     2  payload kind, little endian
 *     8     8  payload length in bytes, little endian
 *    16    32  SHA-256 of the payload
 *    48     n  payload
 *
 * The decoder requires the claimed payload length to equal the bytes that
 * follow the header exactly, so a truncated or over-long file is rejected
 * before any caller sees the payload.  The SHA-256 rejects silent bit-rot and
 * torn writes that atomic replace cannot prevent (a damaged inode, a bad
 * sector, a writer killed between write and rename on a file system that does
 * not give atomic replacement).
 *
 * Everything here is plain C so the same code is compiled into the driver and
 * into the offline regression harness.
 */
#ifndef NVMTL_CACHE_REC_H
#define NVMTL_CACHE_REC_H

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nvmtl_cache_version.h"

#define NVMTL_CACHE_FORMAT_VERSION 1u
#define NVMTL_CACHE_MAGIC          "NVC1"
#define NVMTL_CACHE_HEADER_BYTES   48u

enum {
    NVMTL_CACHE_OK            =  0,
    NVMTL_CACHE_ERR_TRUNCATED = -1,
    NVMTL_CACHE_ERR_MAGIC     = -2,
    NVMTL_CACHE_ERR_VERSION   = -3,
    NVMTL_CACHE_ERR_KIND      = -4,
    NVMTL_CACHE_ERR_OVERSIZE  = -5,
    NVMTL_CACHE_ERR_LENGTH    = -6,
    NVMTL_CACHE_ERR_CHECKSUM  = -7,
};

enum {
    NVMTL_CACHE_KIND_SPIRV    = 1,   /* AIR -> SPIR-V translation           */
    NVMTL_CACHE_KIND_FN_CONST = 2,   /* function-constant specialization    */
    NVMTL_CACHE_KIND_AIR_TEXT = 3,   /* AIR bitcode -> LLVM IR text         */
    NVMTL_CACHE_KIND_INDEX    = 4,   /* metallib index (binary plist)       */
    NVMTL_CACHE_KIND_REFLECT  = 5,   /* reflection JSON                     */
    NVMTL_CACHE_KIND_LINK     = 6,   /* linked SPIR-V                       */
    NVMTL_CACHE_KIND_VARIANT  = 7,   /* linked variant SPIR-V               */
    NVMTL_CACHE_KIND_LOWERED  = 8,   /* address-lowered SPIR-V + align info */
    NVMTL_CACHE_KIND_PIPELINE = 9,   /* VkPipelineCache serialized blob     */
};

/* Per-record payload bounds.  The lowered record is 16 bytes of align-guard
 * diagnostics followed by the final SPIR-V module; the pipeline blob is the
 * VkPipelineCache serialization.  Both are bounded before allocation so a
 * corrupt length cannot make the driver reserve unbounded memory. */
#define NVMTL_CACHE_LOWERED_MAX_BYTES   (16u * 1024u * 1024u)
#define NVMTL_CACHE_PIPELINE_MAX_BYTES  (32u * 1024u * 1024u)

static inline const char *nvmtl_cache_errstr(int code)
{
    switch (code) {
    case NVMTL_CACHE_OK:            return "ok";
    case NVMTL_CACHE_ERR_TRUNCATED: return "truncated";
    case NVMTL_CACHE_ERR_MAGIC:     return "bad magic";
    case NVMTL_CACHE_ERR_VERSION:   return "unsupported format version";
    case NVMTL_CACHE_ERR_KIND:      return "wrong payload kind";
    case NVMTL_CACHE_ERR_OVERSIZE:  return "payload over the caller's bound";
    case NVMTL_CACHE_ERR_LENGTH:    return "length does not match file";
    case NVMTL_CACHE_ERR_CHECKSUM:  return "checksum mismatch";
    default:                        return "unknown";
    }
}

/* Little-endian accessors.  SPIR-V and this record format are both defined
 * little endian, so decoding is done byte by byte rather than by aliasing. */
static inline void nvmtl_cache_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static inline void nvmtl_cache_put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8u * i));
}

static inline void nvmtl_cache_put64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8u * i));
}

static inline uint16_t nvmtl_cache_get16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t nvmtl_cache_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t nvmtl_cache_get64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8u * i);
    return v;
}

static inline int nvmtl_cache_has_magic(const uint8_t *b, size_t n)
{
    return b && n >= 4 && b[0] == 'N' && b[1] == 'V' && b[2] == 'C' && b[3] == '1';
}

/* Size of the encoded record for a payload, or 0 when it cannot be encoded. */
static inline size_t nvmtl_cache_encoded_size(size_t payload_len)
{
    if (payload_len > SIZE_MAX - NVMTL_CACHE_HEADER_BYTES) return 0;
    return payload_len + NVMTL_CACHE_HEADER_BYTES;
}

static inline int nvmtl_cache_encode(uint8_t *out, size_t cap,
                                     const void *payload, size_t payload_len,
                                     uint16_t kind)
{
    if (!out || (!payload && payload_len) || kind == 0) return -1;
    if (payload_len > UINT32_MAX) return -1;           /* CC_SHA256 length is 32-bit */
    const size_t need = nvmtl_cache_encoded_size(payload_len);
    if (!need || cap < need) return -1;

    memcpy(out, NVMTL_CACHE_MAGIC, 4);
    nvmtl_cache_put16(out + 4, (uint16_t)NVMTL_CACHE_FORMAT_VERSION);
    nvmtl_cache_put16(out + 6, kind);
    nvmtl_cache_put64(out + 8, (uint64_t)payload_len);
    if (payload_len) CC_SHA256(payload, (CC_LONG)payload_len, out + 16);
    else             memset(out + 16, 0, CC_SHA256_DIGEST_LENGTH);
    if (payload_len) memcpy(out + NVMTL_CACHE_HEADER_BYTES, payload, payload_len);
    return 0;
}

/* Decode one whole file.  `max_payload` is the caller's bound; a record that
 * claims more is rejected before the payload pointer is handed back.  Pass 0
 * for `kind` to accept any kind. */
static inline int nvmtl_cache_decode(const uint8_t *buf, size_t buf_len,
                                     size_t max_payload, uint16_t kind,
                                     const uint8_t **payload, size_t *payload_len)
{
    if (!buf || buf_len < NVMTL_CACHE_HEADER_BYTES) return NVMTL_CACHE_ERR_TRUNCATED;
    if (!nvmtl_cache_has_magic(buf, buf_len)) return NVMTL_CACHE_ERR_MAGIC;
    if (nvmtl_cache_get16(buf + 4) != NVMTL_CACHE_FORMAT_VERSION) return NVMTL_CACHE_ERR_VERSION;
    if (kind && nvmtl_cache_get16(buf + 6) != kind) return NVMTL_CACHE_ERR_KIND;
    const uint64_t claimed = nvmtl_cache_get64(buf + 8);
    if (claimed > (uint64_t)max_payload) return NVMTL_CACHE_ERR_OVERSIZE;
    if (claimed != (uint64_t)(buf_len - NVMTL_CACHE_HEADER_BYTES)) return NVMTL_CACHE_ERR_LENGTH;

    const uint8_t *body = buf + NVMTL_CACHE_HEADER_BYTES;
    const size_t n = (size_t)claimed;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    if (n) CC_SHA256(body, (CC_LONG)n, digest);
    else   memset(digest, 0, sizeof digest);
    if (memcmp(digest, buf + 16, CC_SHA256_DIGEST_LENGTH) != 0) return NVMTL_CACHE_ERR_CHECKSUM;

    if (payload) *payload = body;
    if (payload_len) *payload_len = n;
    return NVMTL_CACHE_OK;
}

/* Structural validation of a *legacy* (unwrapped) SPIR-V blob.  The module has
 * no total-length word, so the only way to know a blob is whole is to walk the
 * instruction stream and require it to end exactly at the last byte.  This
 * turns a truncated or over-long file into a cache miss instead of a module
 * that the Vulkan driver might partially consume. */
static inline int nvmtl_spirv_is_whole(const uint8_t *b, size_t n)
{
    if (!b || n < 20 || (n % 4) != 0) return 0;
    if (nvmtl_cache_get32(b) != 0x07230203u) return 0;
    const uint32_t version = nvmtl_cache_get32(b + 4);
    const uint32_t bound   = nvmtl_cache_get32(b + 12);
    if (version < 0x00010000u || version >= 0x00020000u) return 0;
    if (bound == 0) return 0;                          /* every module has an id bound */
    size_t off = 20;
    while (off < n) {
        const uint32_t first = nvmtl_cache_get32(b + off);
        const uint32_t words = first >> 16;
        if (words == 0) return 0;                      /* zero-length instruction */
        const size_t span = (size_t)words * 4u;
        if (span > n - off) return 0;                  /* runs past the end */
        off += span;
    }
    /* A bare 20-byte header is not a translated shader and is exactly what a
     * one-instruction module looks like after its tail is truncated. */
    return off == n && n > 20;
}

/* --- Address-lowered ("align guard") cache keys and payloads ----------------
 *
 * The lowered output of nvmtl_address_shader_g0 depends on the raw pre-lowering
 * SPIR-V and on every knob that function reads: the caller's pass flags, the
 * uniform address table (nvmtl_table_ubo), the align guard
 * (nvmtl_align_guard_on), whether the translator exports
 * nvmtl_lower_buffer_addresses_ex, whether the translator is open yet, the
 * translator cache tag (which already embeds the translator dylib SHA-256 and
 * the unroll mode), and the shared cache contract version.  The key below
 * serializes exactly those, length-prefixed and in a fixed order, so no two
 * different inputs collide by concatenation.
 *
 * The payload is a 16-byte little-endian header (the four align-guard
 * diagnostic words from pass 0, so the "align guard: ... built SAFE" counters
 * and binding masks survive a cache hit) followed by the final lowered SPIR-V
 * module.  A payload is only accepted when the tail is a structurally whole
 * SPIR-V module (nvmtl_spirv_is_whole).
 */
enum {
    NVMTL_LOWERED_ENV_UBO         = 1u << 0,  /* nvmtl_table_ubo()             */
    NVMTL_LOWERED_ENV_ALIGN_GUARD = 1u << 1,  /* nvmtl_align_guard_on()        */
    NVMTL_LOWERED_ENV_LOWER_EX    = 1u << 2,  /* xlate_lower_ex != NULL        */
    NVMTL_LOWERED_ENV_XLATE_READY = 1u << 3,  /* nvmtl_xlate_ready()           */
};

#define NVMTL_LOWERED_HEADER_BYTES 16u

typedef struct {
    uint32_t    flags;       /* pass flags handed to the lowering          */
    uint32_t    env_bits;    /* NVMTL_LOWERED_ENV_*                        */
    const char *domain;      /* "ag_render_v1" or "ag_g_v1"                */
    const char *xlate_tag;   /* translator cache tag (gXlateTag)           */
    const char *contract;    /* NULL -> NVMTL_CACHE_CONTRACT_VERSION       */
    const void *input;       /* raw pre-lowering SPIR-V                    */
    size_t      input_len;
} nvmtl_lowered_key_inputs;

static inline void nvmtl_cache_hash_u32(CC_SHA256_CTX *ctx, uint32_t v)
{
    uint8_t b[4];
    nvmtl_cache_put32(b, v);
    CC_SHA256_Update(ctx, b, 4);
}

static inline void nvmtl_cache_hash_u64(CC_SHA256_CTX *ctx, uint64_t v)
{
    uint8_t b[8];
    nvmtl_cache_put64(b, v);
    CC_SHA256_Update(ctx, b, 8);
}

/* A NULL string and the empty string are distinct: 0xffffffff marks NULL. */
static inline void nvmtl_cache_hash_str(CC_SHA256_CTX *ctx, const char *s)
{
    if (!s) { nvmtl_cache_hash_u32(ctx, 0xffffffffu); return; }
    const size_t n = strlen(s);
    nvmtl_cache_hash_u32(ctx, n > UINT32_MAX ? 0xfffffffeu : (uint32_t)n);
    for (size_t off = 0; off < n; off += 1u << 30)
        CC_SHA256_Update(ctx, s + off, (CC_LONG)((n - off) < (1u << 30) ? (n - off) : (1u << 30)));
}

static inline int nvmtl_lowered_key(const nvmtl_lowered_key_inputs *in,
                                    uint8_t out[CC_SHA256_DIGEST_LENGTH])
{
    if (!in || !out || (!in->input && in->input_len)) return -1;
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    nvmtl_cache_hash_str(&ctx, "nvmtl-lowered-key-v1");
    nvmtl_cache_hash_str(&ctx, in->domain);
    nvmtl_cache_hash_str(&ctx, in->xlate_tag);
    nvmtl_cache_hash_str(&ctx, in->contract ? in->contract : NVMTL_CACHE_CONTRACT_VERSION);
    nvmtl_cache_hash_u32(&ctx, in->flags);
    nvmtl_cache_hash_u32(&ctx, in->env_bits);
    nvmtl_cache_hash_u64(&ctx, (uint64_t)in->input_len);
    const uint8_t *p = in->input;
    for (size_t off = 0; off < in->input_len; off += 1u << 30)
        CC_SHA256_Update(&ctx, p + off,
                         (CC_LONG)((in->input_len - off) < (1u << 30) ? (in->input_len - off) : (1u << 30)));
    CC_SHA256_Final(out, &ctx);
    return 0;
}

static inline int nvmtl_lowered_payload_encode(uint8_t *out, size_t cap,
                                               const uint32_t info[4],
                                               const void *spv, size_t spv_len)
{
    if (!out || (!spv && spv_len)) return -1;
    if (spv_len > NVMTL_CACHE_LOWERED_MAX_BYTES - NVMTL_LOWERED_HEADER_BYTES) return -1;
    const size_t need = NVMTL_LOWERED_HEADER_BYTES + spv_len;
    if (cap < need) return -1;
    for (unsigned i = 0; i < 4; i++)
        nvmtl_cache_put32(out + 4u * i, info ? info[i] : 0u);
    if (spv_len) memcpy(out + NVMTL_LOWERED_HEADER_BYTES, spv, spv_len);
    return 0;
}

/* Parse a lowered payload.  The fixed header must be present and the tail must
 * be a whole SPIR-V module; anything else is a clean cache miss. */
static inline int nvmtl_lowered_payload_decode(const uint8_t *payload, size_t payload_len,
                                               uint32_t info[4],
                                               const uint8_t **spv, size_t *spv_len)
{
    if (spv) *spv = NULL;
    if (spv_len) *spv_len = 0;
    if (!payload || payload_len < NVMTL_LOWERED_HEADER_BYTES) return -1;
    const uint8_t *tail = payload + NVMTL_LOWERED_HEADER_BYTES;
    const size_t tail_len = payload_len - NVMTL_LOWERED_HEADER_BYTES;
    if (!nvmtl_spirv_is_whole(tail, tail_len)) return -1;
    if (info) for (unsigned i = 0; i < 4; i++) info[i] = nvmtl_cache_get32(payload + 4u * i);
    if (spv) *spv = tail;
    if (spv_len) *spv_len = tail_len;
    return 0;
}

/* --- VkPipelineCache key ---------------------------------------------------
 *
 * A pipeline cache blob is only valid for the device and driver that produced
 * it.  VkPhysicalDeviceProperties::pipelineCacheUUID is Vulkan's own answer for
 * that; vendor, device and driver version make the intent explicit, and the
 * shared contract version invalidates blobs across a driver change. */
typedef struct {
    uint32_t    vendor_id;
    uint32_t    device_id;
    uint32_t    driver_version;
    uint8_t     pipeline_cache_uuid[16];
    const char *contract;    /* NULL -> NVMTL_CACHE_CONTRACT_VERSION       */
} nvmtl_pipeline_cache_key_inputs;

static inline int nvmtl_pipeline_cache_key(const nvmtl_pipeline_cache_key_inputs *in,
                                           uint8_t out[CC_SHA256_DIGEST_LENGTH])
{
    if (!in || !out) return -1;
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    nvmtl_cache_hash_str(&ctx, "nvmtl-vk-pipeline-key-v1");
    nvmtl_cache_hash_str(&ctx, in->contract ? in->contract : NVMTL_CACHE_CONTRACT_VERSION);
    nvmtl_cache_hash_u32(&ctx, in->vendor_id);
    nvmtl_cache_hash_u32(&ctx, in->device_id);
    nvmtl_cache_hash_u32(&ctx, in->driver_version);
    CC_SHA256_Update(&ctx, in->pipeline_cache_uuid, 16);
    CC_SHA256_Final(out, &ctx);
    return 0;
}

/* Structural validation of a *legacy* (unwrapped) LLVM IR text blob.  ASCII
 * text has no terminator at the end, so this cannot prove the tail is present;
 * it rejects empty/short files, binary junk and the obvious torn case where a
 * NUL was spliced in.  New AIR text entries are checksummed records instead. */
static inline int nvmtl_air_text_is_whole(const uint8_t *b, size_t n)
{
    if (!b || n < 16) return 0;
    int saw_marker = 0;
    for (size_t i = 0; i < n; i++) {
        if (b[i] == 0) return 0;
    }
    /* "target triple", "define ", or the "; ModuleID" banner. */
    for (size_t i = 0; i + 13 <= n && !saw_marker; i++)
        if (memcmp(b + i, "target triple", 13) == 0) saw_marker = 1;
    for (size_t i = 0; i + 7 <= n && !saw_marker; i++)
        if (memcmp(b + i, "define ", 7) == 0) saw_marker = 1;
    for (size_t i = 0; i + 11 <= n && !saw_marker; i++)
        if (memcmp(b + i, "; ModuleID", 11) == 0) saw_marker = 1;
    return saw_marker;
}

/* Read at most `cap` bytes of a regular file.  Returns a malloc'ed buffer (the
 * caller frees it) and sets *out_len, or NULL when the file is missing, is not
 * a regular file, is larger than `cap`, or cannot be read whole.  A file that
 * grows while it is read is rejected rather than half-consumed. */
static inline uint8_t *nvmtl_cache_read_file(const char *path, size_t cap, size_t *out_len)
{
    if (out_len) *out_len = 0;
    if (!path) return NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > (uint64_t)cap) {
        close(fd);
        return NULL;
    }
    const size_t want = (size_t)st.st_size;
    uint8_t *buf = malloc(want ? want : 1);
    if (!buf) { close(fd); return NULL; }
    size_t got = 0;
    while (got < want) {
        ssize_t r = read(fd, buf + got, want - got);
        if (r > 0) { got += (size_t)r; continue; }
        if (r < 0 && errno == EINTR) continue;
        free(buf);
        close(fd);
        return NULL;
    }
    /* Refuse a file that grew between fstat and read: the extra bytes mean the
     * buffer is not the whole file and the digest would not describe it. */
    uint8_t extra;
    for (;;) {
        ssize_t r = read(fd, &extra, 1);
        if (r == 0) break;
        if (r < 0 && errno == EINTR) continue;
        free(buf);
        close(fd);
        return NULL;
    }
    close(fd);
    if (out_len) *out_len = got;
    return buf;
}

/* Write `data` to `path` with a same-directory temp file and rename(2), so a
 * concurrent reader sees either the old file or the complete new one, never a
 * torn mixture.  fsync is best effort: some sandboxes deny it, and the rename
 * is what makes the replacement atomic for readers.  On failure *step names
 * the operation and errno describes the reason. */
static inline int nvmtl_cache_write_atomic(const char *path, const void *data,
                                           size_t len, const char **step)
{
    static _Atomic unsigned seq;
    char tmp[PATH_MAX];
    int fd = -1;

    if (step) *step = "open";
    if (!path || (!data && len)) return -1;
    if (snprintf(tmp, sizeof tmp, "%s.tmp-%d-%u", path, (int)getpid(),
                 atomic_fetch_add(&seq, 1)) >= (int)sizeof tmp) return -1;

    for (int tries = 0; tries < 8; tries++) {
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd >= 0 || errno != EEXIST) break;
        if (snprintf(tmp, sizeof tmp, "%s.tmp-%d-%u", path, (int)getpid(),
                     atomic_fetch_add(&seq, 1)) >= (int)sizeof tmp) return -1;
    }
    if (fd < 0) return -1;

    const uint8_t *p = data;
    size_t left = len;
    int ok = 1;
    while (left) {
        ssize_t w = write(fd, p, left);
        if (w > 0) { p += w; left -= (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (step) *step = "write";
        ok = 0;
        break;
    }
    if (ok) { if (step) *step = "fsync"; (void)fsync(fd); }
    if (ok && close(fd) != 0) { if (step) *step = "close"; ok = 0; }
    else if (!ok) close(fd);
    if (ok && rename(tmp, path) != 0) { if (step) *step = "rename"; ok = 0; }
    if (!ok) unlink(tmp);
    return ok ? 0 : -1;
}

#endif /* NVMTL_CACHE_REC_H */
