/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_private_mirror.h - Item 275: fail-closed G2 mirror policy for a bounded
 * MTLStorageModePrivate MTLBuffer bound as an opt-in G2 native render buffer (VS/PS/IBO).
 *
 * OWNER-APPROVED DESIGN: the RADV VMID-A copy is AUTHORITATIVE and the VMID-B mirror is
 * READ-ONLY for native G2. There is exactly one copy direction, A -> B, performed when a
 * native read is prepared while A is dirty. Native writes are refused and latch the mirror
 * in the sticky DESYNC state. This is deliberately NOT the general Shared-buffer coherency
 * machine (B -> A writeback / CPU-authoritative B / overwrite recovery are not used here).
 *
 * INDEPENDENCE: this path is selected only by the default-OFF exact-"1" gate
 * NVMTL_RENDER_G2_PRIVATE_BUF. It never consults the compute P3 opt-in, the compute backend or
 * the P3 opt-in state. A compute/P3-created private backing is refused by G2 because it has
 * no G2 private mirror.
 *
 * STICKY FAIL-CLOSED: every rejection listed below latches sticky_desync = 1 and state =
 * DESYNC; later admission/read attempts keep refusing until the buffer is recreated:
 *   - missing host alias (A or B CPU mapping absent)
 *   - zero, non-16-byte-aligned or non-canonical binding/base VA (base plus offset)
 *   - overflowing VA range, declared-size mismatch or out-of-bounds slot (bounds)
 *   - unresolved dirty or coherency state (dirty with refs in flight, unknown state,
 *     corrupt state, fence failure)
 *   - any native write request (a read-only mirror never accepts a native write)
 *
 * PURE POLICY: no allocation, no I/O, no locks (the driver wraps calls with its existing
 * mutex/cond), and no driver/GPU/Metal calls. Unit tests drive this header directly under
 * ASan/UBSan; the driver includes the same inline implementation.
 *
 * Visibility / fence contract for a refresh:
 *   copy A -> B, then a full host memory fence, then (and only then) acquire the native
 *   read reference and mark CLEAN. A fence failure leaves state DESYNC and never acquires
 *   the native read reference. A dirty mirror is only refreshed when no RADV and no native
 *   read reference is in flight; a dirty mirror that cannot be resolved latches DESYNC.
 */
#ifndef NVMTL_G2_PRIVATE_MIRROR_H
#define NVMTL_G2_PRIVATE_MIRROR_H

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Exact-"1" default-OFF opt-in gate; never enabled by the compute P3 gate. */
#define NVMTL_G2_PMIRROR_ENV "NVMTL_RENDER_G2_PRIVATE_BUF"
#define NVMTL_G2_PMIRROR_MAX_BYTES (64ull << 20)
#define NVMTL_G2_PMIRROR_VA_ALIGN 16u

typedef enum {
    NVMTL_G2_PMIRROR_OK = 0,
    NVMTL_G2_PMIRROR_ERR_ARG,
    NVMTL_G2_PMIRROR_ERR_GATE_OFF,
    NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS,
    NVMTL_G2_PMIRROR_ERR_VA_ALIGN16,
    NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL,
    NVMTL_G2_PMIRROR_ERR_BOUNDS,
    NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH,
    NVMTL_G2_PMIRROR_ERR_DIRTY_STATE,
    NVMTL_G2_PMIRROR_ERR_NATIVE_WRITE,
    NVMTL_G2_PMIRROR_ERR_BUSY,
    NVMTL_G2_PMIRROR_ERR_FENCE,
    NVMTL_G2_PMIRROR_ERR_DESYNC
} nvmtl_g2_pmirror_status;

typedef enum {
    NVMTL_G2_PMIRROR_STATE_EMPTY = 0,
    NVMTL_G2_PMIRROR_STATE_CLEAN,   /* A and B identical; A remains authoritative */
    NVMTL_G2_PMIRROR_STATE_DIRTY,   /* A changed; B stale; refresh A -> B before native read */
    NVMTL_G2_PMIRROR_STATE_DESYNC   /* sticky fail-closed; recreate the buffer to recover */
} nvmtl_g2_pmirror_state;

typedef struct nvmtl_g2_pmirror {
    void    *a_host;          /* VMID-A host alias (RADV-mapped Private buffer); required */
    void    *b_host;          /* VMID-B host map (mirror); required */
    uint64_t b_va;            /* VMID-B base GPUVA, 16-byte aligned, canonical and non-zero */
    uint64_t len;             /* logical MTLBuffer length */
    uint64_t b_capacity;      /* VMID-B BO byte capacity (>= len) */
    uint32_t radv_refs;       /* in-flight RADV submission references (A is authoritative) */
    uint32_t native_read_refs;/* in-flight native G2 read references (B is read-only) */
    uint32_t refresh_count;   /* successful A -> B refreshes */
    uint32_t native_write_refusals;
    uint32_t radv_write_groups;
    uint32_t fence_count;     /* successful copy + fence + acquire sequences */
    uint8_t  state;           /* nvmtl_g2_pmirror_state */
    uint8_t  inited;
    uint8_t  gate_ok;
    uint8_t  sticky_desync;
    uint8_t  last_error;      /* nvmtl_g2_pmirror_status */
    uint8_t  radv_group_wrote;
    uint8_t  reserved[2];
    /* Optional test hooks. NULL uses memcpy() and __atomic_thread_fence(). The driver leaves
     * both NULL; unit tests use them to observe the one-way copy and fence ordering. */
    void (*copy_hook)(void *ctx, void *dst, const void *src, size_t n);
    int  (*fence_hook)(void *ctx);   /* returns 0 when the visibility fence succeeded */
    void *hook_ctx;
} nvmtl_g2_pmirror;

static inline int nvmtl_g2_pmirror_env_selected(const char *env)
{
    return (env && env[0] == '1' && env[1] == '\0') ? 1 : 0;
}

/* Canonical 48-bit GPUVA check shared with the G2 runtime (low and high canonical halves). */
static inline int nvmtl_g2_pmirror_canonical_va(uint64_t va)
{
    if (va == 0ull) return 0;
    const uint64_t upper = va >> 47;
    return (upper == 0ull || upper == 0x1FFFFull) ? 1 : 0;
}

static inline int nvmtl_g2_pmirror_va_ok(uint64_t va)
{
    if (va == 0ull || (va & (NVMTL_G2_PMIRROR_VA_ALIGN - 1u)) != 0ull) return 0;
    return nvmtl_g2_pmirror_canonical_va(va);
}

/* A declared byte range [va, va + span) must be non-empty, must not wrap 64 bits, and its
 * last byte must remain canonical in the same 48-bit canonical half as va. */
static inline int nvmtl_g2_pmirror_range_ok(uint64_t va, uint64_t span)
{
    if (span == 0ull || !nvmtl_g2_pmirror_canonical_va(va)) return 0;
    if (span > UINT64_MAX - va) return 0;
    const uint64_t last = va + (span - 1ull);
    if (!nvmtl_g2_pmirror_canonical_va(last)) return 0;
    return ((last >> 47) == (va >> 47)) ? 1 : 0;
}

static inline int nvmtl_g2_pmirror_eligible(int gate_selected, int storage_private, int plain, uint64_t len)
{
    if (!gate_selected || !storage_private || !plain) return 0;
    if (len == 0ull || len > NVMTL_G2_PMIRROR_MAX_BYTES) return 0;
    return 1;
}

static inline const char *nvmtl_g2_pmirror_state_name(nvmtl_g2_pmirror_state s)
{
    switch (s) {
    case NVMTL_G2_PMIRROR_STATE_EMPTY:  return "empty";
    case NVMTL_G2_PMIRROR_STATE_CLEAN:  return "clean";
    case NVMTL_G2_PMIRROR_STATE_DIRTY:  return "dirty";
    case NVMTL_G2_PMIRROR_STATE_DESYNC: return "desync";
    default:                            return "unknown";
    }
}

static inline const char *nvmtl_g2_pmirror_status_name(nvmtl_g2_pmirror_status st)
{
    switch (st) {
    case NVMTL_G2_PMIRROR_OK:                  return "ok";
    case NVMTL_G2_PMIRROR_ERR_ARG:             return "arg";
    case NVMTL_G2_PMIRROR_ERR_GATE_OFF:        return "gate_off";
    case NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS:   return "missing_host_alias";
    case NVMTL_G2_PMIRROR_ERR_VA_ALIGN16:      return "va_align16";
    case NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL: return "va_noncanonical";
    case NVMTL_G2_PMIRROR_ERR_BOUNDS:          return "bounds";
    case NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH:   return "size_mismatch";
    case NVMTL_G2_PMIRROR_ERR_DIRTY_STATE:     return "dirty_state";
    case NVMTL_G2_PMIRROR_ERR_NATIVE_WRITE:    return "native_write";
    case NVMTL_G2_PMIRROR_ERR_BUSY:            return "busy";
    case NVMTL_G2_PMIRROR_ERR_FENCE:           return "fence";
    case NVMTL_G2_PMIRROR_ERR_DESYNC:          return "desync";
    default:                                    return "unknown";
    }
}

static inline nvmtl_g2_pmirror_status nvmtl_g2_pmirror_latch(nvmtl_g2_pmirror *m,
                                                             nvmtl_g2_pmirror_status st)
{
    if (m) {
        m->sticky_desync = 1u;
        m->state = (uint8_t)NVMTL_G2_PMIRROR_STATE_DESYNC;
        m->last_error = (uint8_t)st;
    }
    return st;
}

/* Create the policy state for one Private buffer. On any refusal the state is latched DESYNC. */
static inline nvmtl_g2_pmirror_status nvmtl_g2_pmirror_init(nvmtl_g2_pmirror *m, int gate_on,
                                                            void *a_host, void *b_host,
                                                            uint64_t b_va, uint64_t len,
                                                            uint64_t b_capacity)
{
    if (!m) return NVMTL_G2_PMIRROR_ERR_ARG;
    memset(m, 0, sizeof *m);
    m->inited = 1u;
    m->state = (uint8_t)NVMTL_G2_PMIRROR_STATE_EMPTY;
    m->last_error = (uint8_t)NVMTL_G2_PMIRROR_OK;
    if (!gate_on) return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_GATE_OFF);
    if (!a_host || !b_host) return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS);
    if (b_va == 0ull || (b_va & (NVMTL_G2_PMIRROR_VA_ALIGN - 1u)) != 0ull)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
    if (!nvmtl_g2_pmirror_canonical_va(b_va))
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL);
    if (len == 0ull || len > NVMTL_G2_PMIRROR_MAX_BYTES || b_capacity < len)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH);
    if (b_capacity > UINT64_MAX - b_va || !nvmtl_g2_pmirror_range_ok(b_va, len) ||
        !nvmtl_g2_pmirror_range_ok(b_va, b_capacity))
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_BOUNDS);
    m->a_host = a_host;
    m->b_host = b_host;
    m->b_va = b_va;
    m->len = len;
    m->b_capacity = b_capacity;
    m->gate_ok = 1u;
    m->state = (uint8_t)NVMTL_G2_PMIRROR_STATE_CLEAN;
    return NVMTL_G2_PMIRROR_OK;
}

/* Validate a bound slice (va_b = base B VA + offset, MTL buffer length `size`). On refusal the
 * mirror latches sticky DESYNC. A CLEAN or DIRTY mirror passes static validation; `prepare`
 * resolves DIRTY. */
static inline nvmtl_g2_pmirror_status nvmtl_g2_pmirror_validate_binding(nvmtl_g2_pmirror *m,
                                                                        uint64_t va_b,
                                                                        uint64_t size,
                                                                        uint64_t offset)
{
    if (!m || !m->inited) return NVMTL_G2_PMIRROR_ERR_ARG;
    if (m->sticky_desync || m->state == (uint8_t)NVMTL_G2_PMIRROR_STATE_DESYNC)
        return NVMTL_G2_PMIRROR_ERR_DESYNC;
    if (!m->gate_ok) return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_GATE_OFF);
    if (!m->a_host || !m->b_host)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS);
    if (m->len == 0ull || m->len > NVMTL_G2_PMIRROR_MAX_BYTES || m->len > m->b_capacity)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH);
    if (m->b_va == 0ull || (m->b_va & (NVMTL_G2_PMIRROR_VA_ALIGN - 1u)) != 0ull ||
        va_b == 0ull || (va_b & (NVMTL_G2_PMIRROR_VA_ALIGN - 1u)) != 0ull ||
        (offset & (NVMTL_G2_PMIRROR_VA_ALIGN - 1u)) != 0ull)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_VA_ALIGN16);
    if (!nvmtl_g2_pmirror_canonical_va(m->b_va) || !nvmtl_g2_pmirror_canonical_va(va_b))
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_VA_NONCANONICAL);
    if (m->b_capacity > UINT64_MAX - m->b_va || !nvmtl_g2_pmirror_range_ok(m->b_va, m->len) ||
        !nvmtl_g2_pmirror_range_ok(m->b_va, m->b_capacity))
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_BOUNDS);
    if (size == 0ull || size != m->len)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_SIZE_MISMATCH);
    if (offset >= size || offset > UINT64_MAX - m->b_va ||
        va_b != m->b_va + offset)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_BOUNDS);
    const uint64_t span = size - offset;
    if (!nvmtl_g2_pmirror_range_ok(va_b, span) || span > m->b_capacity ||
        offset > m->b_capacity - span)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_BOUNDS);
    if (m->state != (uint8_t)NVMTL_G2_PMIRROR_STATE_CLEAN &&
        m->state != (uint8_t)NVMTL_G2_PMIRROR_STATE_DIRTY)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_DIRTY_STATE);
    return NVMTL_G2_PMIRROR_OK;
}

/* Pre-submit check: statically valid AND clean. A dirty (unresolved) state latches DESYNC. */
static inline nvmtl_g2_pmirror_status nvmtl_g2_pmirror_check_ready(nvmtl_g2_pmirror *m)
{
    if (!m || !m->inited) return NVMTL_G2_PMIRROR_ERR_ARG;
    const nvmtl_g2_pmirror_status st = nvmtl_g2_pmirror_validate_binding(m, m->b_va, m->len, 0ull);
    if (st != NVMTL_G2_PMIRROR_OK) return st;
    if (m->state != (uint8_t)NVMTL_G2_PMIRROR_STATE_CLEAN)
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_DIRTY_STATE);
    return NVMTL_G2_PMIRROR_OK;
}

/* Prepare one native G2 READ of B. A DIRTY mirror is refreshed with a single A -> B copy,
 * followed by a full host fence, and only then is the native read reference acquired. The
 * mirror never copies B -> A and never accepts a native write. */
static inline nvmtl_g2_pmirror_status nvmtl_g2_pmirror_prepare_native_read(nvmtl_g2_pmirror *m,
                                                                           uint64_t va_b,
                                                                           uint64_t size,
                                                                           uint64_t offset)
{
    nvmtl_g2_pmirror_status st = nvmtl_g2_pmirror_validate_binding(m, va_b, size, offset);
    if (st != NVMTL_G2_PMIRROR_OK) return st;
    if (m->state == (uint8_t)NVMTL_G2_PMIRROR_STATE_DIRTY) {
        /* Unresolved dirty state: never refresh while A may still be in flight, never race a
         * live native read of B, and never continue without a proven host alias. */
        if (m->radv_refs != 0u || m->native_read_refs != 0u)
            return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_DIRTY_STATE);
        if (!m->a_host || !m->b_host)
            return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_NO_HOST_ALIAS);
        if (m->copy_hook)
            m->copy_hook(m->hook_ctx, m->b_host, m->a_host, (size_t)m->len);
        else
            memcpy(m->b_host, m->a_host, (size_t)m->len);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (m->fence_hook && m->fence_hook(m->hook_ctx) != 0)
            return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_FENCE);
        m->fence_count++;
        m->refresh_count++;
        m->state = (uint8_t)NVMTL_G2_PMIRROR_STATE_CLEAN;
    } else if (m->state == (uint8_t)NVMTL_G2_PMIRROR_STATE_CLEAN) {
        /* Transient busy: the driver drains RADV references before calling this. Do not latch. */
        if (m->radv_refs != 0u) return NVMTL_G2_PMIRROR_ERR_BUSY;
    } else {
        return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_DIRTY_STATE);
    }
    m->native_read_refs++;
    return NVMTL_G2_PMIRROR_OK;
}

/* The native read retired. B stays a read-only mirror; A is untouched. */
static inline void nvmtl_g2_pmirror_native_read_release(nvmtl_g2_pmirror *m)
{
    if (m && m->native_read_refs > 0u) m->native_read_refs--;
}

/* A RADV submission touching this buffer begins. A is authoritative, so no B -> A copy is
 * needed; the driver waits for native reads to drain before calling (serialization). */
static inline nvmtl_g2_pmirror_status nvmtl_g2_pmirror_radv_begin(nvmtl_g2_pmirror *m)
{
    if (!m || !m->inited) return NVMTL_G2_PMIRROR_ERR_ARG;
    if (m->native_read_refs != 0u) return NVMTL_G2_PMIRROR_ERR_BUSY;
    if (m->radv_refs == 0u) m->radv_group_wrote = 0u;
    m->radv_refs++;
    return NVMTL_G2_PMIRROR_OK;
}

/* RADV submission retired. A successful write marks the mirror DIRTY; read-only accesses keep
 * CLEAN. DESYNC stays DESYNC (RADV fallback always remains available). */
static inline nvmtl_g2_pmirror_status nvmtl_g2_pmirror_radv_end(nvmtl_g2_pmirror *m, int ok, int wrote)
{
    if (!m || !m->inited) return NVMTL_G2_PMIRROR_ERR_ARG;
    if (m->radv_refs == 0u) return NVMTL_G2_PMIRROR_ERR_ARG;
    if (ok && wrote) {
        m->radv_group_wrote = 1u;
        if (!m->sticky_desync && m->state != (uint8_t)NVMTL_G2_PMIRROR_STATE_DESYNC) {
            m->state = (uint8_t)NVMTL_G2_PMIRROR_STATE_DIRTY;
            m->radv_write_groups++;
        }
    }
    m->radv_refs--;
    if (m->radv_refs == 0u) m->radv_group_wrote = 0u;
    return NVMTL_G2_PMIRROR_OK;
}

/* RADV submission never started: drop its reference without dirtying A. */
static inline void nvmtl_g2_pmirror_radv_abort(nvmtl_g2_pmirror *m)
{
    if (!m) return;
    if (m->radv_refs > 0u) m->radv_refs--;
    if (m->radv_refs == 0u) m->radv_group_wrote = 0u;
}

/* An A-side writer (e.g. an untracked blit/prologue path) changed A. */
static inline nvmtl_g2_pmirror_status nvmtl_g2_pmirror_mark_dirty(nvmtl_g2_pmirror *m)
{
    if (!m || !m->inited) return NVMTL_G2_PMIRROR_ERR_ARG;
    if (m->sticky_desync || m->state == (uint8_t)NVMTL_G2_PMIRROR_STATE_DESYNC)
        return NVMTL_G2_PMIRROR_ERR_DESYNC;
    m->state = (uint8_t)NVMTL_G2_PMIRROR_STATE_DIRTY;
    return NVMTL_G2_PMIRROR_OK;
}

/* Native writes are forbidden: B is a read-only mirror and A is RADV-authoritative. Any
 * attempt is refused and latches sticky DESYNC; A and B stay untouched. */
static inline nvmtl_g2_pmirror_status nvmtl_g2_pmirror_native_write(nvmtl_g2_pmirror *m,
                                                                    uint64_t offset, uint64_t size)
{
    (void)offset; (void)size;
    if (!m) return NVMTL_G2_PMIRROR_ERR_ARG;
    m->native_write_refusals++;
    return nvmtl_g2_pmirror_latch(m, NVMTL_G2_PMIRROR_ERR_NATIVE_WRITE);
}

static inline int nvmtl_g2_pmirror_is_clean(const nvmtl_g2_pmirror *m)
{
    return (m && m->inited && m->gate_ok && !m->sticky_desync &&
            m->state == (uint8_t)NVMTL_G2_PMIRROR_STATE_CLEAN &&
            m->a_host && m->b_host && m->len != 0ull && m->len <= m->b_capacity &&
            nvmtl_g2_pmirror_va_ok(m->b_va) &&
            nvmtl_g2_pmirror_range_ok(m->b_va, m->len)) ? 1 : 0;
}

static inline int nvmtl_g2_pmirror_refs_idle(const nvmtl_g2_pmirror *m)
{
    return (m && m->radv_refs == 0u && m->native_read_refs == 0u) ? 1 : 0;
}

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_G2_PRIVATE_MIRROR_H */
