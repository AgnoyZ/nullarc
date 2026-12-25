/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_g2_managed_mirror.h - Item 287: fail-closed, ordered VMID-B mirror policy for a
 * bounded MTLStorageModeManaged MTLBuffer bound as an opt-in G2 native render buffer (VS/PS/IBO).
 *
 * DESIGN: a Managed MTLBuffer has a RADV VMID-A backing (`_b`, VRAM) and a CPU-visible Managed
 * shadow (`_shadow.map`). RADV remains authoritative for its own submissions: the existing
 * `didModifyRange:`/`nvmtl_managed_flush()` path uploads the shadow into VMID-A before a RADV
 * submit, and GPU VMID-A writes are made CPU-visible only through `synchronizeResource:`.
 * The VMID-B BO allocated here is a READ-ONLY snapshot mirror for native G2. It is NEVER copied
 * from the shadow at bind time and there is NO B -> A copy.
 *
 * ORDERED SNAPSHOT / OWNERSHIP CONTRACT:
 *   - A shadow -> B snapshot is allowed ONLY when ownership is exclusive:
 *       radv_refs == 0 AND native_read_refs == 0 AND the owner/shadow alias is still live.
 *   - A snapshot copies the whole logical length, then issues a full host memory fence, and only
 *     then acquires the native read reference and marks the mirror CLEAN. A fence failure latches
 *     sticky DESYNC and never acquires the reference.
 *   - A RADV boundary drains in-flight native reads, takes a RADV reference (no copy), and releases
 *     it on completion. If the RADV submission may have written VMID-A (or failed/aborted in an
 *     ambiguous state), the shadow can no longer be proven to match VMID-A: the mirror latches
 *     sticky DESYNC. Only a positively proven read-only RADV release keeps the mirror usable.
 *   - Native writes (including any CPU write through the B mapping, a native fill, or a CPU upload)
 *     are refused and latch sticky DESYNC. The shadow is updated only through the Managed CPU path.
 *
 * STICKY FAIL-CLOSED: every rejection latches sticky_desync = 1 and state = DESYNC; later admission
 * or native-read attempts keep refusing until the buffer is recreated (RADV fallback stays intact).
 *
 * INDEPENDENCE: selected only by the default-OFF exact-"1" gate NVMTL_RENDER_G2_MANAGED_BUF in
 * addition to the existing G2 opt-in. It never consults NVMTL_RENDER_G2_PRIVATE_BUF, the compute
 * P3 opt-in, or the compute backend.
 *
 * PURE POLICY: no allocation, no I/O, no locks, no driver/GPU/Metal calls. The driver wraps calls
 * with its existing mutex/condition; unit tests drive this header directly under ASan/UBSan.
 */
#ifndef NVMTL_G2_MANAGED_MIRROR_H
#define NVMTL_G2_MANAGED_MIRROR_H

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Exact-"1" default-OFF opt-in gate; independent of the Private/P3 gates. */
#define NVMTL_G2_MMIRROR_ENV "NVMTL_RENDER_G2_MANAGED_BUF"
#define NVMTL_G2_MMIRROR_MAX_BYTES (64ull << 20)
#define NVMTL_G2_MMIRROR_VA_ALIGN 16u

typedef enum {
    NVMTL_G2_MMIRROR_OK = 0,
    NVMTL_G2_MMIRROR_ERR_ARG,
    NVMTL_G2_MMIRROR_ERR_GATE_OFF,
    NVMTL_G2_MMIRROR_ERR_NO_HOST_ALIAS,
    NVMTL_G2_MMIRROR_ERR_VA_ALIGN16,
    NVMTL_G2_MMIRROR_ERR_VA_NONCANONICAL,
    NVMTL_G2_MMIRROR_ERR_BOUNDS,
    NVMTL_G2_MMIRROR_ERR_SIZE_MISMATCH,
    NVMTL_G2_MMIRROR_ERR_DIRTY_STATE,
    NVMTL_G2_MMIRROR_ERR_NATIVE_WRITE,
    NVMTL_G2_MMIRROR_ERR_BUSY,
    NVMTL_G2_MMIRROR_ERR_FENCE,
    NVMTL_G2_MMIRROR_ERR_RADV_AMBIGUOUS,
    NVMTL_G2_MMIRROR_ERR_DESYNC
} nvmtl_g2_mmirror_status;

typedef enum {
    NVMTL_G2_MMIRROR_STATE_EMPTY = 0,
    NVMTL_G2_MMIRROR_STATE_CLEAN,     /* B matches the last ordered shadow snapshot */
    NVMTL_G2_MMIRROR_STATE_SNAPSHOT,  /* shadow changed; an exclusive snapshot is required */
    NVMTL_G2_MMIRROR_STATE_DESYNC     /* sticky fail-closed; recreate the buffer to recover */
} nvmtl_g2_mmirror_state;

typedef struct nvmtl_g2_mmirror {
    void    *shadow_host;     /* Managed CPU shadow (snapshot source, RADV VMID-A upload source) */
    void    *b_host;          /* VMID-B host map (read-only snapshot mirror) */
    uint64_t b_va;            /* VMID-B base GPUVA, 16-byte aligned, canonical and non-zero */
    uint64_t len;             /* logical MTLBuffer length */
    uint64_t b_capacity;      /* VMID-B BO byte capacity (>= len) */
    uint32_t radv_refs;       /* in-flight RADV submission references */
    uint32_t native_read_refs;/* in-flight native G2 read references */
    uint32_t snapshot_count;  /* successful shadow -> B snapshots */
    uint32_t fence_count;     /* successful copy + fence + acquire sequences */
    uint32_t native_write_refusals;
    uint32_t radv_boundaries;
    uint32_t radv_write_ambiguities;
    uint8_t  state;           /* nvmtl_g2_mmirror_state */
    uint8_t  inited;
    uint8_t  gate_ok;
    uint8_t  sticky_desync;
    uint8_t  last_error;      /* nvmtl_g2_mmirror_status */
    uint8_t  owner_gone;      /* owner_released: shadow alias is no longer readable */
    uint8_t  reserved[2];
    /* Optional test hooks. NULL uses memcpy() and __atomic_thread_fence(). The driver leaves
     * both NULL; unit tests use them to observe copy/fence ordering. */
    void (*copy_hook)(void *ctx, void *dst, const void *src, size_t n);
    int  (*fence_hook)(void *ctx);   /* returns 0 when the visibility fence succeeded */
    void *hook_ctx;
} nvmtl_g2_mmirror;

static inline int nvmtl_g2_mmirror_env_selected(const char *env)
{
    return (env && env[0] == '1' && env[1] == '\0') ? 1 : 0;
}

/* Canonical 48-bit GPUVA check shared with the G2 runtime (low and high canonical halves). */
static inline int nvmtl_g2_mmirror_canonical_va(uint64_t va)
{
    if (va == 0ull) return 0;
    const uint64_t upper = va >> 47;
    return (upper == 0ull || upper == 0x1FFFFull) ? 1 : 0;
}

static inline int nvmtl_g2_mmirror_va_ok(uint64_t va)
{
    if (va == 0ull || (va & (NVMTL_G2_MMIRROR_VA_ALIGN - 1u)) != 0ull) return 0;
    return nvmtl_g2_mmirror_canonical_va(va);
}

/* A declared byte range [va, va + span) must be non-empty, must not wrap 64 bits, and its last
 * byte must remain canonical in the same 48-bit canonical half as va. */
static inline int nvmtl_g2_mmirror_range_ok(uint64_t va, uint64_t span)
{
    if (span == 0ull || !nvmtl_g2_mmirror_canonical_va(va)) return 0;
    if (span > UINT64_MAX - va) return 0;
    const uint64_t last = va + (span - 1ull);
    if (!nvmtl_g2_mmirror_canonical_va(last)) return 0;
    return ((last >> 47) == (va >> 47)) ? 1 : 0;
}

static inline int nvmtl_g2_mmirror_eligible(int gate_selected, int storage_managed, int plain, uint64_t len)
{
    if (!gate_selected || !storage_managed || !plain) return 0;
    if (len == 0ull || len > NVMTL_G2_MMIRROR_MAX_BYTES) return 0;
    return 1;
}

static inline const char *nvmtl_g2_mmirror_state_name(nvmtl_g2_mmirror_state s)
{
    switch (s) {
    case NVMTL_G2_MMIRROR_STATE_EMPTY:    return "empty";
    case NVMTL_G2_MMIRROR_STATE_CLEAN:    return "clean";
    case NVMTL_G2_MMIRROR_STATE_SNAPSHOT: return "snapshot";
    case NVMTL_G2_MMIRROR_STATE_DESYNC:   return "desync";
    default:                              return "unknown";
    }
}

static inline const char *nvmtl_g2_mmirror_status_name(nvmtl_g2_mmirror_status st)
{
    switch (st) {
    case NVMTL_G2_MMIRROR_OK:                   return "ok";
    case NVMTL_G2_MMIRROR_ERR_ARG:              return "arg";
    case NVMTL_G2_MMIRROR_ERR_GATE_OFF:         return "gate_off";
    case NVMTL_G2_MMIRROR_ERR_NO_HOST_ALIAS:    return "missing_host_alias";
    case NVMTL_G2_MMIRROR_ERR_VA_ALIGN16:       return "va_align16";
    case NVMTL_G2_MMIRROR_ERR_VA_NONCANONICAL:  return "va_noncanonical";
    case NVMTL_G2_MMIRROR_ERR_BOUNDS:           return "bounds";
    case NVMTL_G2_MMIRROR_ERR_SIZE_MISMATCH:    return "size_mismatch";
    case NVMTL_G2_MMIRROR_ERR_DIRTY_STATE:      return "dirty_state";
    case NVMTL_G2_MMIRROR_ERR_NATIVE_WRITE:     return "native_write";
    case NVMTL_G2_MMIRROR_ERR_BUSY:             return "busy";
    case NVMTL_G2_MMIRROR_ERR_FENCE:            return "fence";
    case NVMTL_G2_MMIRROR_ERR_RADV_AMBIGUOUS:   return "radv_ambiguous";
    case NVMTL_G2_MMIRROR_ERR_DESYNC:           return "desync";
    default:                                    return "unknown";
    }
}

static inline nvmtl_g2_mmirror_status nvmtl_g2_mmirror_latch(nvmtl_g2_mmirror *m,
                                                             nvmtl_g2_mmirror_status st)
{
    if (m) {
        m->sticky_desync = 1u;
        m->state = (uint8_t)NVMTL_G2_MMIRROR_STATE_DESYNC;
        m->last_error = (uint8_t)st;
    }
    return st;
}

/* Create the policy state for one Managed buffer. The creation path seeds B from the shadow and
 * enters CLEAN; on any refusal the state is latched DESYNC. */
static inline nvmtl_g2_mmirror_status nvmtl_g2_mmirror_init(nvmtl_g2_mmirror *m, int gate_on,
                                                            void *shadow_host, void *b_host,
                                                            uint64_t b_va, uint64_t len,
                                                            uint64_t b_capacity)
{
    if (!m) return NVMTL_G2_MMIRROR_ERR_ARG;
    memset(m, 0, sizeof *m);
    m->inited = 1u;
    m->state = (uint8_t)NVMTL_G2_MMIRROR_STATE_EMPTY;
    m->last_error = (uint8_t)NVMTL_G2_MMIRROR_ERR_ARG;
    if (!gate_on) return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_GATE_OFF);
    if (!shadow_host || !b_host) return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_NO_HOST_ALIAS);
    if (b_va == 0ull || (b_va & (NVMTL_G2_MMIRROR_VA_ALIGN - 1u)) != 0ull)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_VA_ALIGN16);
    if (!nvmtl_g2_mmirror_canonical_va(b_va))
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_VA_NONCANONICAL);
    if (len == 0ull || len > NVMTL_G2_MMIRROR_MAX_BYTES || b_capacity < len)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_SIZE_MISMATCH);
    if (b_capacity > UINT64_MAX - b_va || !nvmtl_g2_mmirror_range_ok(b_va, len) ||
        !nvmtl_g2_mmirror_range_ok(b_va, b_capacity))
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_BOUNDS);
    m->shadow_host = shadow_host;
    m->b_host = b_host;
    m->b_va = b_va;
    m->len = len;
    m->b_capacity = b_capacity;
    m->gate_ok = 1u;
    m->state = (uint8_t)NVMTL_G2_MMIRROR_STATE_CLEAN;
    m->last_error = (uint8_t)NVMTL_G2_MMIRROR_OK;
    return NVMTL_G2_MMIRROR_OK;
}

/* Validate a bound slice (va_b = base B VA + offset, MTL buffer length `size`). On refusal the
 * mirror latches sticky DESYNC. CLEAN and SNAPSHOT mirrors pass static validation. */
static inline nvmtl_g2_mmirror_status nvmtl_g2_mmirror_validate_binding(nvmtl_g2_mmirror *m,
                                                                        uint64_t va_b,
                                                                        uint64_t size,
                                                                        uint64_t offset)
{
    if (!m || !m->inited) return NVMTL_G2_MMIRROR_ERR_ARG;
    if (m->sticky_desync || m->state == (uint8_t)NVMTL_G2_MMIRROR_STATE_DESYNC)
        return NVMTL_G2_MMIRROR_ERR_DESYNC;
    if (!m->gate_ok) return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_GATE_OFF);
    if (m->owner_gone || !m->shadow_host || !m->b_host)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_NO_HOST_ALIAS);
    if (m->len == 0ull || m->len > NVMTL_G2_MMIRROR_MAX_BYTES || m->len > m->b_capacity)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_SIZE_MISMATCH);
    if (m->b_va == 0ull || (m->b_va & (NVMTL_G2_MMIRROR_VA_ALIGN - 1u)) != 0ull ||
        va_b == 0ull || (va_b & (NVMTL_G2_MMIRROR_VA_ALIGN - 1u)) != 0ull ||
        (offset & (NVMTL_G2_MMIRROR_VA_ALIGN - 1u)) != 0ull)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_VA_ALIGN16);
    if (!nvmtl_g2_mmirror_canonical_va(m->b_va) || !nvmtl_g2_mmirror_canonical_va(va_b))
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_VA_NONCANONICAL);
    if (m->b_capacity > UINT64_MAX - m->b_va || !nvmtl_g2_mmirror_range_ok(m->b_va, m->len) ||
        !nvmtl_g2_mmirror_range_ok(m->b_va, m->b_capacity))
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_BOUNDS);
    if (size == 0ull || size != m->len)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_SIZE_MISMATCH);
    if (offset >= size || offset > UINT64_MAX - m->b_va || va_b != m->b_va + offset)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_BOUNDS);
    const uint64_t span = size - offset;
    if (!nvmtl_g2_mmirror_range_ok(va_b, span) || span > m->b_capacity ||
        offset > m->b_capacity - span)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_BOUNDS);
    if (m->state != (uint8_t)NVMTL_G2_MMIRROR_STATE_CLEAN &&
        m->state != (uint8_t)NVMTL_G2_MMIRROR_STATE_SNAPSHOT)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_DIRTY_STATE);
    return NVMTL_G2_MMIRROR_OK;
}

/* The Managed CPU shadow changed through the RADV/CPU upload path. B is now stale; a later native
 * read must take the ordered exclusive snapshot. Never touches B itself. */
static inline nvmtl_g2_mmirror_status nvmtl_g2_mmirror_mark_shadow_modified(nvmtl_g2_mmirror *m)
{
    if (!m || !m->inited) return NVMTL_G2_MMIRROR_ERR_ARG;
    if (m->sticky_desync || m->state == (uint8_t)NVMTL_G2_MMIRROR_STATE_DESYNC)
        return NVMTL_G2_MMIRROR_ERR_DESYNC;
    if (m->state == (uint8_t)NVMTL_G2_MMIRROR_STATE_CLEAN)
        m->state = (uint8_t)NVMTL_G2_MMIRROR_STATE_SNAPSHOT;
    return NVMTL_G2_MMIRROR_OK;
}

/* Pre-submit native read check: statically valid, no RADV reference live, and CLEAN. A pending
 * snapshot is not ready and latches DESYNC. */
static inline nvmtl_g2_mmirror_status nvmtl_g2_mmirror_check_ready(nvmtl_g2_mmirror *m)
{
    if (!m || !m->inited) return NVMTL_G2_MMIRROR_ERR_ARG;
    const nvmtl_g2_mmirror_status st = nvmtl_g2_mmirror_validate_binding(m, m->b_va, m->len, 0ull);
    if (st != NVMTL_G2_MMIRROR_OK) return st;
    if (m->radv_refs != 0u) return NVMTL_G2_MMIRROR_ERR_BUSY;
    if (m->state != (uint8_t)NVMTL_G2_MMIRROR_STATE_CLEAN)
        return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_DIRTY_STATE);
    return NVMTL_G2_MMIRROR_OK;
}

/* Prepare one native G2 READ of B.
 *   CLEAN:     no copy; acquire a native read reference (concurrent reads are allowed).
 *   SNAPSHOT:  requires exclusive ownership (radv_refs == 0 and native_read_refs == 0); a BUSY
 *              return is transient and the driver waits for prior references to drain. The copy
 *              is shadow -> B, followed by a full host fence, and only then the read reference is
 *              acquired and the state becomes CLEAN. A fence failure latches DESYNC without a ref.
 */
static inline nvmtl_g2_mmirror_status nvmtl_g2_mmirror_prepare_native_read(nvmtl_g2_mmirror *m,
                                                                           uint64_t va_b,
                                                                           uint64_t size,
                                                                           uint64_t offset)
{
    nvmtl_g2_mmirror_status st = nvmtl_g2_mmirror_validate_binding(m, va_b, size, offset);
    if (st != NVMTL_G2_MMIRROR_OK) return st;
    if (m->radv_refs != 0u) return NVMTL_G2_MMIRROR_ERR_BUSY;
    if (m->state == (uint8_t)NVMTL_G2_MMIRROR_STATE_CLEAN) {
        m->native_read_refs++;
        return NVMTL_G2_MMIRROR_OK;
    }
    if (m->state == (uint8_t)NVMTL_G2_MMIRROR_STATE_SNAPSHOT) {
        /* Never snapshot while a prior native read (or RADV reference) is live. */
        if (m->native_read_refs != 0u || m->radv_refs != 0u)
            return NVMTL_G2_MMIRROR_ERR_BUSY;
        if (m->owner_gone || !m->shadow_host || !m->b_host)
            return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_NO_HOST_ALIAS);
        if (m->copy_hook)
            m->copy_hook(m->hook_ctx, m->b_host, m->shadow_host, (size_t)m->len);
        else
            memcpy(m->b_host, m->shadow_host, (size_t)m->len);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (m->fence_hook && m->fence_hook(m->hook_ctx) != 0)
            return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_FENCE);
        m->fence_count++;
        m->snapshot_count++;
        m->state = (uint8_t)NVMTL_G2_MMIRROR_STATE_CLEAN;
        m->native_read_refs++;
        return NVMTL_G2_MMIRROR_OK;
    }
    return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_DIRTY_STATE);
}

/* The native read retired. B stays read-only; the shadow is untouched. */
static inline void nvmtl_g2_mmirror_native_read_release(nvmtl_g2_mmirror *m)
{
    if (m && m->native_read_refs > 0u) m->native_read_refs--;
}

/* A RADV submission touching this Managed buffer begins. The driver drains native reads before
 * calling (serialization). No copy is performed in either direction here. */
static inline nvmtl_g2_mmirror_status nvmtl_g2_mmirror_radv_begin(nvmtl_g2_mmirror *m)
{
    if (!m || !m->inited) return NVMTL_G2_MMIRROR_ERR_ARG;
    if (m->native_read_refs != 0u) return NVMTL_G2_MMIRROR_ERR_BUSY;
    m->radv_refs++;
    return NVMTL_G2_MMIRROR_OK;
}

/* RADV submission retired. A failed or potentially writing RADV submission leaves VMID-A and the
 * Managed shadow in an ambiguous ownership state: latch sticky DESYNC. Only a positively proven
 * read-only successful submission keeps the snapshot/clean state usable. */
static inline nvmtl_g2_mmirror_status nvmtl_g2_mmirror_radv_end(nvmtl_g2_mmirror *m, int ok, int wrote)
{
    if (!m || !m->inited) return NVMTL_G2_MMIRROR_ERR_ARG;
    if (m->radv_refs == 0u) return NVMTL_G2_MMIRROR_ERR_ARG;
    m->radv_boundaries++;
    nvmtl_g2_mmirror_status ret = NVMTL_G2_MMIRROR_OK;
    if (!ok || wrote) {
        m->radv_write_ambiguities++;
        if (!m->sticky_desync && m->state != (uint8_t)NVMTL_G2_MMIRROR_STATE_DESYNC)
            ret = nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_RADV_AMBIGUOUS);
        else
            ret = NVMTL_G2_MMIRROR_ERR_DESYNC;
    }
    m->radv_refs--;
    return ret;
}

/* RADV submission never started: drop its reference without changing ownership. */
static inline void nvmtl_g2_mmirror_radv_abort(nvmtl_g2_mmirror *m)
{
    if (!m) return;
    if (m->radv_refs > 0u) m->radv_refs--;
}

/* Native writes are forbidden: B is a read-only snapshot mirror and the shadow is the only CPU
 * update path. Any attempt is refused and latches sticky DESYNC; shadow and B are untouched. */
static inline nvmtl_g2_mmirror_status nvmtl_g2_mmirror_native_write(nvmtl_g2_mmirror *m,
                                                                    uint64_t offset, uint64_t size)
{
    (void)offset; (void)size;
    if (!m) return NVMTL_G2_MMIRROR_ERR_ARG;
    m->native_write_refusals++;
    return nvmtl_g2_mmirror_latch(m, NVMTL_G2_MMIRROR_ERR_NATIVE_WRITE);
}

/* Owner release invalidates the shadow alias so a later snapshot can never read a retired map. */
static inline void nvmtl_g2_mmirror_owner_released(nvmtl_g2_mmirror *m)
{
    if (!m) return;
    m->owner_gone = 1u;
    m->shadow_host = NULL;
}

static inline int nvmtl_g2_mmirror_snapshot_required(const nvmtl_g2_mmirror *m)
{
    return (m && m->inited && !m->sticky_desync &&
            m->state == (uint8_t)NVMTL_G2_MMIRROR_STATE_SNAPSHOT) ? 1 : 0;
}

static inline int nvmtl_g2_mmirror_is_clean(const nvmtl_g2_mmirror *m)
{
    return (m && m->inited && m->gate_ok && !m->sticky_desync && !m->owner_gone &&
            m->state == (uint8_t)NVMTL_G2_MMIRROR_STATE_CLEAN &&
            m->shadow_host && m->b_host && m->len != 0ull && m->len <= m->b_capacity &&
            nvmtl_g2_mmirror_va_ok(m->b_va) &&
            nvmtl_g2_mmirror_range_ok(m->b_va, m->len)) ? 1 : 0;
}

static inline int nvmtl_g2_mmirror_refs_idle(const nvmtl_g2_mmirror *m)
{
    return (m && m->radv_refs == 0u && m->native_read_refs == 0u) ? 1 : 0;
}

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_G2_MANAGED_MIRROR_H */
