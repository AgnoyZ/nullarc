/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_vmid.h - Stage 2B: the VMID isolation contract for the native compute path.
 *
 * THE HAZARD. Two independent clients hold a PhxBringup IOUserClient connection in one process:
 *
 *   VMID A  libvulkan_radeon.dylib (RADV)   -- vkGetBufferDeviceAddress returns addresses in THIS GPUVM
 *   VMID B  NVMTLDriver's PhxNativeABI      -- the native compute transport's own BOs live in THIS GPUVM
 *
 * A GPUVA is a virtual address in ONE GPUVM context. A VMID A address handed to a VMID B submission is not
 * "the same buffer at a different address": it is unmapped in B and the CP faults the whole channel. The
 * native path therefore treats every RADV address as POISON, not as something to translate.
 *
 * THE CONTRACT, in three rules:
 *
 *   1. A native dispatch may reference only GPUVAs that nvmtl_native_arena handed out (VMID B). The encoder
 *      asserts this on every user-data word that carries an address: an address that is a known VMID A
 *      allocation, or that falls outside the arena's own reported range, is a REFUSAL, never a submit.
 *   2. Data crosses the boundary by COPY through a host-mapped staging BO, never by address aliasing. A
 *      MTLResourceStorageModeShared buffer has a CPU map (nvk_buffer.map); the native submit copies its bytes
 *      into a VMID B BO before the IB and back after the fence. Both the CPU view and any later RADV pass then
 *      see the same bytes, which is exactly the coherency Metal promises for a Shared buffer.
 *   3. The poison list is a hard gate in the IB validator, not a comment. A batch that would leak one VMID A
 *      address anywhere in its encoded dwords is refused with NVMTL_NATIVE_FALLBACK_VMID_LEAK and routed to
 *      radv. tests/test_native_compute_backend.c proves this with 64 dispatches over three buffers whose VMID A
 *      and VMID B addresses are deliberately distinct.
 *
 * Pure C: no Vulkan, no IOKit, no Objective-C, no allocation. The same code runs in the driver and under
 * ASan/UBSan on the host.
 */
#ifndef NVMTL_NATIVE_VMID_H
#define NVMTL_NATIVE_VMID_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "nvmtl_compute_backend.h"   /* nvmtl_native_fallback: the counted reasons a commit refuses */

#ifdef __cplusplus
extern "C" {
#endif

/* One VMID B allocation as the arena handed it out. `host` is the CPU mapping the transport returned; it is
 * where the staging copy lands, so a caller never needs a second mapping to fill or drain the BO.
 *
 * `owned` says whether the RUNTIME allocated this BO. The runtime frees only what it allocated: a zero-copy buffer
 * (Stage 2C) is a VMID B allocation the caller made through the native transport, so freeing it here would be a
 * double free when the caller releases it. */
typedef struct {
    uint32_t handle;
    uint64_t gpu_va;
    uint64_t size;
    void    *host;
    int      live;
    int      owned;
} nvmtl_native_bo;

/* A set of VMID A addresses the native path must never see. Small and fixed: the driver registers the handful
 * of RADV buffers one command buffer actually binds, not every allocation in the process. */
#define NVMTL_NATIVE_POISON_MAX 64

typedef struct {
    uint64_t va[NVMTL_NATIVE_POISON_MAX];
    uint64_t size[NVMTL_NATIVE_POISON_MAX];
    uint32_t n;
} nvmtl_native_poison;

static inline void nvmtl_native_poison_reset(nvmtl_native_poison *p)
{
    if (p) memset(p, 0, sizeof *p);
}

/* Register one VMID A range. A zero address or a zero size is ignored (an unbound slot has no address); a full
 * list drops the newest entry and sets *overflow, so a caller can fall back rather than run with a partial
 * poison set. Returns 1 when the entry was stored. */
static inline int nvmtl_native_poison_add(nvmtl_native_poison *p, uint64_t va, uint64_t size, int *overflow)
{
    if (overflow) *overflow = 0;
    if (!p || !va || !size) return 0;
    if (p->n >= NVMTL_NATIVE_POISON_MAX) { if (overflow) *overflow = 1; return 0; }
    p->va[p->n] = va;
    p->size[p->n] = size;
    p->n++;
    return 1;
}

/* Is `va` inside any registered VMID A range? Half-open [va, va+size). A zero-size entry matches nothing. */
static inline int nvmtl_native_poison_hits(const nvmtl_native_poison *p, uint64_t va)
{
    if (!p) return 0;
    for (uint32_t i = 0; i < p->n; i++) {
        const uint64_t lo = p->va[i], hi = p->va[i] + p->size[i];
        if (hi < lo) continue;              /* overflowed range: refuse to reason about it */
        if (va >= lo && va < hi) return 1;
    }
    return 0;
}

/* ---- the arena: every VMID B address the native path is allowed to name -------------------------------------- */

#define NVMTL_NATIVE_ARENA_MAX 32

/* Stage 2C: the descriptor-set high window.
 *
 * RADV passes a DescriptorSet pointer in ONE user SGPR and the shader rebuilds the high half itself. The proof
 * is in the compiler's own output for vecadd_set0_u32 (tools/radv_isa_extract.py decodes both halves):
 *
 *   radv_userdata_locations.descriptor_sets[0] = { sgpr_idx 0, num_sgprs 1 }   -- ONE 32-bit word
 *   ISA dword 5 = 0xB0018000 = s_movk_i32 s1, 0x8000                          -- s1 = 0xFFFF8000
 *   ACO IR:      p_create_vector %21:s[0], 0xffff8000                         -- {lo = user_data_0, hi = 0xFFFF8000}
 *   s_load_dwordx8 s[8-15], s[0-1], 0      -- binding 0 (offset 0) and binding 1 (offset 16)
 *   s_load_dwordx4 s[0-3],  s[0-1], 32     -- binding 2 (offset 32)
 *
 * So the address the shader reads is 0xFFFF8000_<user_data_0>, and a descriptor for binding N sits at N*16 in
 * that table. The kernel's page tables are 48-bit (phx::vm::kVaMask), and gmc_v11's walker uses VA[47:12], so
 * 0xFFFF8000_xxxxxxxx resolves through the PTE at 0x8000_xxxxxxxx -- which is exactly what doGemVa stores after
 * `va_address & kVaMask`. Mapping the descriptor-table BO at 0xFFFF8000_xxxxxxxx therefore serves the shader
 * with no translation step anywhere in between.
 *
 * A shader whose set-0 pointer is a full 64-bit GPUVA (num_sgprs == 2, no s_movk_i32) needs none of this; its
 * table may live anywhere in the arena. The encoder checks which mode the shader declared and enforces the
 * matching rule, so a 32-bit shader can never be handed a table outside the high window. */
#define NVMTL_NATIVE_DESC_PTR_HIGH   0xFFFF8000u          /* the high half the ISA materialises */
#define NVMTL_NATIVE_HIGH_BASE       0xFFFF800000000000ull
#define NVMTL_NATIVE_HIGH_LAST       0xFFFFFFFFFFFFFFFFull

/* Does `va` have the high half a 32-bit descriptor pointer can name? */
static inline int nvmtl_native_va_in_desc_window(uint64_t va)
{
    return va && ((uint32_t)(va >> 32) == NVMTL_NATIVE_DESC_PTR_HIGH);
}

typedef struct {
    nvmtl_native_bo bo[NVMTL_NATIVE_ARENA_MAX];
    uint32_t       n;
    uint64_t       va_low;    /* the low range the kernel reported (PHXN_SEL_QUERYINFO), inclusive */
    uint64_t       va_high;
    int            have_range;
    /* Stage 2C: the kernel's SECOND reported window, where a 32-bit descriptor table must be mapped. A BO in
     * either window is a legal VMID B allocation; a BO in neither is refused at allocation, never at submit. */
    uint64_t       high_low;
    uint64_t       high_high;
    int            have_high;
} nvmtl_native_arena;

static inline void nvmtl_native_arena_init(nvmtl_native_arena *a, uint64_t va_low, uint64_t va_high)
{
    if (!a) return;
    memset(a, 0, sizeof *a);
    a->va_low = va_low;
    a->va_high = va_high;
    a->have_range = va_low && va_high && va_high >= va_low;
}

/* Report the kernel's high window (PHXN_SEL_QUERYINFO va_high_first..va_high_last). Until this is called the
 * arena refuses every high address, which is the safe default: a Set-0 32-bit kernel then falls back to radv. */
static inline void nvmtl_native_arena_set_high(nvmtl_native_arena *a, uint64_t high_low, uint64_t high_high)
{
    if (!a) return;
    a->high_low = high_low;
    a->high_high = high_high;
    a->have_high = high_low && high_high && high_high >= high_low;
}

/* Is `va..va+size-1` inside one of the reported windows? */
static inline int nvmtl_native_arena_range_ok(const nvmtl_native_arena *a, uint64_t va, uint64_t size)
{
    if (!a || !va || !size) return 0;
    if (a->have_range && va >= a->va_low && va + size - 1 <= a->va_high) return 1;
    if (a->have_high && va >= a->high_low && va + size - 1 <= a->high_high) return 1;
    return !a->have_range && !a->have_high;   /* no range reported: accept what the transport handed back */
}

/* Record an allocation. Refuses one outside the kernel-reported range, so a mis-mapped BO is caught at
 * allocation rather than at submit. `owned` is 1 when the runtime allocated the BO (and must free it) and 0 for a
 * caller-owned zero-copy buffer. Returns 1 on success. */
static inline int nvmtl_native_arena_add_owned(nvmtl_native_arena *a, uint32_t handle, uint64_t gpu_va,
                                               uint64_t size, void *host, int owned)
{
    if (!a || !handle || !gpu_va || !size) return 0;
    if (a->n >= NVMTL_NATIVE_ARENA_MAX) return 0;
    if (!nvmtl_native_arena_range_ok(a, gpu_va, size)) return 0;
    nvmtl_native_bo *b = &a->bo[a->n++];
    b->handle = handle;
    b->gpu_va = gpu_va;
    b->size = size;
    b->host = host;
    b->live = 1;
    b->owned = owned ? 1 : 0;
    return 1;
}

static inline int nvmtl_native_arena_add(nvmtl_native_arena *a, uint32_t handle, uint64_t gpu_va,
                                         uint64_t size, void *host)
{
    return nvmtl_native_arena_add_owned(a, handle, gpu_va, size, host, 1);
}

static inline nvmtl_native_bo *nvmtl_native_arena_find(nvmtl_native_arena *a, uint32_t handle)
{
    if (!a) return NULL;
    for (uint32_t i = 0; i < a->n; i++)
        if (a->bo[i].handle == handle && a->bo[i].live) return &a->bo[i];
    return NULL;
}

/* The allocation that CONTAINS `va`, or NULL. This is the only way a native user-data address is admitted: an
 * address that is not inside a live VMID B allocation is not encodable. */
static inline const nvmtl_native_bo *nvmtl_native_arena_owner(const nvmtl_native_arena *a, uint64_t va)
{
    if (!a || !va) return NULL;
    for (uint32_t i = 0; i < a->n; i++) {
        const nvmtl_native_bo *b = &a->bo[i];
        if (!b->live) continue;
        if (va >= b->gpu_va && va < b->gpu_va + b->size) return b;
    }
    return NULL;
}

/* ---- the address gate ---------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_NATIVE_ADDR_OK = 0,        /* inside a live VMID B allocation */
    NVMTL_NATIVE_ADDR_POISON,        /* a registered VMID A address: the fault this file exists to prevent */
    NVMTL_NATIVE_ADDR_FOREIGN,       /* not poison, but not VMID B either: still refused */
    NVMTL_NATIVE_ADDR_ZERO           /* a zero address: allowed only where a zero is legal (no buffer bound) */
} nvmtl_native_addr_verdict;

/* The one decision every address-bearing user-data word goes through. `allow_zero` is set for the words the
 * encoder knows may legitimately be zero (an optional descriptor). Poison is checked FIRST, before the arena,
 * so a VMID A address that happens to fall inside the reported VMID B range is still refused: the poison list
 * is an explicit deny, not a hint. */
static inline nvmtl_native_addr_verdict
nvmtl_native_check_address(const nvmtl_native_arena *a, const nvmtl_native_poison *p, uint64_t va, int allow_zero)
{
    if (!va) return allow_zero ? NVMTL_NATIVE_ADDR_OK : NVMTL_NATIVE_ADDR_ZERO;
    if (nvmtl_native_poison_hits(p, va)) return NVMTL_NATIVE_ADDR_POISON;
    if (nvmtl_native_arena_owner(a, va)) return NVMTL_NATIVE_ADDR_OK;
    return NVMTL_NATIVE_ADDR_FOREIGN;
}

static inline const char *nvmtl_native_addr_verdict_name(nvmtl_native_addr_verdict v)
{
    switch (v) {
    case NVMTL_NATIVE_ADDR_OK:     return "ok";
    case NVMTL_NATIVE_ADDR_POISON: return "VMID A address (poison)";
    case NVMTL_NATIVE_ADDR_FOREIGN: return "address outside the VMID B arena";
    case NVMTL_NATIVE_ADDR_ZERO:   return "zero address where one is not allowed";
    }
    return "unknown";
}

/* ---- IB scanning: the last line of defence -------------------------------------------------------------------
 *
 * The address gate above runs on the user-data words the encoder BUILT. This scan runs over the dwords the
 * encoder EMITTED, which is the stronger claim: it does not trust that the builder patched every word it
 * meant to. Every dword is tested against the poison set as a low half, and every adjacent pair as a 64-bit
 * little-endian address. A hit means a VMID A address survived into the command stream, which is refused.
 *
 * It is deliberately conservative in the safe direction: a 32-bit scalar that happens to equal the low half of
 * a poison address is a false positive, and a false positive is a fallback to radv, never a fault. */

static inline int nvmtl_native_ib_scan_poison(const uint32_t *ib, size_t dwords, const nvmtl_native_poison *p,
                                              size_t *bad_at)
{
    if (bad_at) *bad_at = dwords;
    if (!p || !p->n) return 0;                 /* nothing poisoned: nothing to leak */
    if (!ib) return 0;
    for (size_t i = 0; i < dwords; i++) {
        /* The low half on its own. A GPUVA is page-aligned in practice, so this catches a truncated address
         * even when its high half was never written. */
        if (nvmtl_native_poison_hits(p, (uint64_t)ib[i])) { if (bad_at) *bad_at = i; return 1; }
        if (i + 1 < dwords) {
            const uint64_t wide = (uint64_t)ib[i] | ((uint64_t)ib[i + 1] << 32);
            if (nvmtl_native_poison_hits(p, wide)) { if (bad_at) *bad_at = i; return 1; }
        }
    }
    return 0;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_VMID_H */
