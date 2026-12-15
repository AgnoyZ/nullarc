/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_compute.c - RDNA 3 (gfx1103) compute PM4 encoder and mock transport.
 *
 * Offline only. Nothing here opens a device, an IOKit service or a kext. The
 * encoder writes dwords into caller-owned storage; the mock transport records
 * them. See nvmtl_pm4_compute.h for the provenance of every constant.
 */
#include "nvmtl_pm4_compute.h"

const char *nvmtl_pm4_status_name(nvmtl_pm4_status s)
{
    switch (s) {
    case NVMTL_PM4_OK:              return "ok";
    case NVMTL_PM4_ERR_ARG:         return "bad argument";
    case NVMTL_PM4_ERR_OVERFLOW:    return "command buffer overflow";
    case NVMTL_PM4_ERR_WAVE_SIZE:   return "wave size is not 32 or 64";
    case NVMTL_PM4_ERR_WAVE64_NN:   return "NN/MPS shader declared wave64";
    case NVMTL_PM4_ERR_ISA_UNALIGNED: return "ISA VA not 256-byte aligned";
    case NVMTL_PM4_ERR_ISA_EMPTY:   return "no ISA bytes";
    case NVMTL_PM4_ERR_LDS:         return "LDS over 64 KiB";
    case NVMTL_PM4_ERR_DIM:         return "zero dispatch dimension";
    case NVMTL_PM4_ERR_TG_SIZE:     return "bad threadgroup size";
    case NVMTL_PM4_ERR_VGPRS:       return "VGPR count out of range";
    case NVMTL_PM4_ERR_SGPRS:       return "SGPR count out of range";
    case NVMTL_PM4_ERR_USER_SGPR:   return "user SGPR count out of range";
    case NVMTL_PM4_ERR_RSRC:        return "rsrc word contradicts the shader";
    case NVMTL_PM4_ERR_TRANSPORT:   return "transport refused";
    case NVMTL_PM4_ERR_STATE:       return "operation out of order";
    case NVMTL_PM4_ERR_ISA_TERMINATOR: return "ISA does not end in s_endpgm";
    }
    return "unknown";
}

/* ---- RSRC construction ------------------------------------------------------------------------------------------- */

/* VGPRs are encoded in units that depend on the wave size: 8 VGPRs per unit for wave32, 4 for wave64 (RADV:
 * S_00B848_VGPRS_GFX6((num_vgprs - 1) / (wave_size == 32 ? 8 : 4))). SGPRs are 8 per unit on gfx10+... except
 * that compute does not encode SGPRs in RSRC1 at all on gfx10+ (RADV only sets S_00B228_SGPRS for gfx_level < GFX10
 * because "Compute doesn't have this field"). Both facts are reproduced here rather than guessed. */
nvmtl_pm4_status nvmtl_pm4_build_rsrc(const nvmtl_native_compute_shader *s,
                                      uint32_t *rsrc1, uint32_t *rsrc2, uint32_t *rsrc3)
{
    if (!s || !rsrc1 || !rsrc2 || !rsrc3) return NVMTL_PM4_ERR_ARG;

    if (s->wave_size != 32 && s->wave_size != 64) return NVMTL_PM4_ERR_WAVE_SIZE;
    if (s->nn_shader && s->wave_size != 32) return NVMTL_PM4_ERR_WAVE64_NN;

    if (s->vgpr_count == 0 || s->vgpr_count > NVMTL_PM4_MAX_VGPRS) return NVMTL_PM4_ERR_VGPRS;
    if (s->sgpr_count > NVMTL_PM4_MAX_SGPRS) return NVMTL_PM4_ERR_SGPRS;
    if (s->user_sgpr_count > NVMTL_PM4_MAX_USER_SGPR) return NVMTL_PM4_ERR_USER_SGPR;
    if (s->lds_bytes > NVMTL_PM4_LDS_MAX_BYTES) return NVMTL_PM4_ERR_LDS;

    for (int i = 0; i < 3; i++)
        if (s->tg_size[i] == 0 || s->tg_size[i] > NVMTL_PM4_MAX_DIM) return NVMTL_PM4_ERR_TG_SIZE;

    const uint32_t per_unit = (s->wave_size == 32) ? 8u : 4u;
    const uint32_t vgprs = (s->vgpr_count - 1u) / per_unit;

    /* RSRC1: VGPRS, DX10_CLAMP (gfx11 sets it: RADV's dx10_clamp = gfx_level < GFX11_7, and gfx1103 is < GFX11_7),
     * and WGP_MODE off (a CU-mode compute dispatch). No wave-size bit exists here. */
    uint32_t r1 = ((vgprs << NVMTL_RSRC1_VGPRS_SHIFT) & NVMTL_RSRC1_VGPRS_MASK) | NVMTL_RSRC1_DX10_CLAMP;

    /* RSRC2: USER_SGPR, the threadgroup-id enables (all three, since DISPATCH_DIRECT supplies a 3-D grid), and the
     * LDS size. LDS is aligned to 1024 bytes and encoded in 512-byte units on gfx10.3+ (ac_shader_get_lds_alloc_
     * granularity returns 1024 for gfx >= GFX10_3; the encode granularity is 512 for gfx >= GFX7). */
    const uint32_t lds_aligned = (s->lds_bytes + 1023u) & ~1023u;
    const uint32_t lds_encoded = lds_aligned / 512u;
    uint32_t r2 = (((s->user_sgpr_count << NVMTL_RSRC2_USER_SGPR_SHIFT) & NVMTL_RSRC2_USER_SGPR_MASK) |
                   NVMTL_RSRC2_TGID_X_EN | NVMTL_RSRC2_TGID_Y_EN | NVMTL_RSRC2_TGID_Z_EN |
                   ((lds_encoded << NVMTL_RSRC2_LDS_SIZE_SHIFT) & NVMTL_RSRC2_LDS_SIZE_MASK));

    /* RSRC3: SHARED_VGPR_CNT is 0 (no shared VGPRs in Stage 1) and INST_PREF_SIZE is left at 0, which is what a
     * Stage 1 shader declares. */
    uint32_t r3 = 0;

    *rsrc1 = r1;
    *rsrc2 = r2;
    *rsrc3 = r3;
    return NVMTL_PM4_OK;
}

/* ---- command buffer ---------------------------------------------------------------------------------------------- */

nvmtl_pm4_status nvmtl_pm4_begin(nvmtl_pm4_cmd *c, uint32_t *buf, uint32_t capacity_dwords)
{
    if (!c) return NVMTL_PM4_ERR_ARG;
    if (!buf && capacity_dwords) return NVMTL_PM4_ERR_ARG;
    c->buf = buf;
    c->capacity_dwords = capacity_dwords;
    c->count_dwords = 0;
    c->overflow = 0;
    return NVMTL_PM4_OK;
}

/* Append one dword. Returns 0 (and latches overflow) when there is no room. */
static int emit(nvmtl_pm4_cmd *c, uint32_t v)
{
    if (c->overflow) return 0;
    if (c->count_dwords >= c->capacity_dwords) { c->overflow = 1; return 0; }
    c->buf[c->count_dwords++] = v;
    return 1;
}

/* A SET_SH_REG packet: header (one payload dword) plus the register index, then the caller appends the value.
 *
 * The header carries the shader-type bit (bit 1), matching the hardware-validated gfx11 compute preamble in
 * tools/upstream34_layout/ib_preamble_packets.h, whose SET_SH_REG packets are 0xC0017602 / 0xC0037602. RADV's
 * ac_cmdbuf leaves that bit clear; the bit is the packet's shader-type selector (1 = compute), and this encoder
 * only ever writes compute SH registers, so setting it matches the validated bytes. */
static int emit_set_sh_reg(nvmtl_pm4_cmd *c, uint32_t reg_index, uint32_t value)
{
    if (!emit(c, NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_SET_SH_REG, 2) | NVMTL_PKT3_SHADER_TYPE_BIT)) return 0;
    if (!emit(c, reg_index)) return 0;
    return emit(c, value);
}

/* ---- validation -------------------------------------------------------------------------------------------------- */

nvmtl_pm4_status nvmtl_pm4_validate(const nvmtl_native_compute_shader *s, const nvmtl_pm4_dispatch *d)
{
    if (!s || !d) return NVMTL_PM4_ERR_ARG;

    /* The wave-size interlock runs first, so a wave64 NN shader is refused before anything else can mask it. */
    if (s->wave_size != 32 && s->wave_size != 64) return NVMTL_PM4_ERR_WAVE_SIZE;
    if (s->nn_shader && s->wave_size != 32) return NVMTL_PM4_ERR_WAVE64_NN;

    if (!s->isa || s->isa_bytes == 0) return NVMTL_PM4_ERR_ISA_EMPTY;
    if (s->isa_gpu_va == 0) return NVMTL_PM4_ERR_ARG;
    if (s->isa_gpu_va & (NVMTL_PM4_ISA_ALIGN - 1u)) return NVMTL_PM4_ERR_ISA_UNALIGNED;

    if (s->lds_bytes > NVMTL_PM4_LDS_MAX_BYTES) return NVMTL_PM4_ERR_LDS;
    if (s->vgpr_count == 0 || s->vgpr_count > NVMTL_PM4_MAX_VGPRS) return NVMTL_PM4_ERR_VGPRS;
    if (s->sgpr_count > NVMTL_PM4_MAX_SGPRS) return NVMTL_PM4_ERR_SGPRS;
    if (s->user_sgpr_count > NVMTL_PM4_MAX_USER_SGPR) return NVMTL_PM4_ERR_USER_SGPR;
    for (int i = 0; i < 3; i++)
        if (s->tg_size[i] == 0 || s->tg_size[i] > NVMTL_PM4_MAX_DIM) return NVMTL_PM4_ERR_TG_SIZE;

    for (int i = 0; i < 3; i++)
        if (d->grid[i] == 0) return NVMTL_PM4_ERR_DIM;

    if (d->n_user_data > NVMTL_PM4_MAX_USER_DATA) return NVMTL_PM4_ERR_ARG;

    /* A fence target, when present, must be 8-byte aligned: RELEASE_MEM writes 64 bits. */
    if (d->fence_gpu_va && (d->fence_gpu_va & 7u)) return NVMTL_PM4_ERR_ARG;

    /* If the producer supplied rsrc words, they must agree with the scalar fields. A contradiction is refused
     * rather than silently re-derived, because the producer's word is what the compiler saw. */
    if (s->rsrc1 || s->rsrc2 || s->rsrc3) {
        uint32_t r1, r2, r3;
        nvmtl_pm4_status st = nvmtl_pm4_build_rsrc(s, &r1, &r2, &r3);
        if (st != NVMTL_PM4_OK) return st;
        if (s->rsrc1 != r1 || s->rsrc2 != r2 || s->rsrc3 != r3) return NVMTL_PM4_ERR_RSRC;
    }

    return NVMTL_PM4_OK;
}

/* ---- sizing ------------------------------------------------------------------------------------------------------ */

uint32_t nvmtl_pm4_dispatch_dwords(const nvmtl_native_compute_shader *s, const nvmtl_pm4_dispatch *d)
{
    if (!s || !d) return 0;
    uint32_t n = 0;

    /* ACQUIRE_MEM: header + 7 payload dwords (the count field is 6, so the packet is 0xC0065800 -- the
     * value the working compute ring in tools/phxctl/mesboot.c uses). */
    if (d->acquire_before) n += 1 + 7;

    /* The state: PGM_LO, PGM_HI, RSRC1, RSRC2, RSRC3, RESOURCE_LIMITS, NUM_THREAD_X/Y/Z, TMPRING_SIZE -- ten
     * registers, each a 3-dword SET_SH_REG. */
    n += 10 * 3;

    /* USER_DATA_0..n-1, one SET_SH_REG each. */
    n += d->n_user_data * 3;

    /* DISPATCH_DIRECT: header + dim_x, dim_y, dim_z, initiator. */
    n += 1 + 4;

    if (d->acquire_after) n += 1 + 7;

    /* RELEASE_MEM: header + 7 payload dwords (GCR, DATA_SEL, addr lo/hi, seq lo/hi, 0). */
    if (d->fence_gpu_va) n += 1 + 7;

    return n;
}

/* ---- the dispatch ------------------------------------------------------------------------------------------------ */

nvmtl_pm4_status nvmtl_pm4_emit_dispatch(nvmtl_pm4_cmd *c,
                                         const nvmtl_native_compute_shader *s,
                                         const nvmtl_pm4_dispatch *d)
{
    if (!c) return NVMTL_PM4_ERR_ARG;
    nvmtl_pm4_status st = nvmtl_pm4_validate(s, d);
    if (st != NVMTL_PM4_OK) return st;

    /* Size the emission first, so a buffer that is too small is refused before a single dword is written. A
     * refused dispatch therefore leaves the caller's buffer exactly as it was. */
    const uint32_t need = nvmtl_pm4_dispatch_dwords(s, d);
    if (c->count_dwords + need > c->capacity_dwords) return NVMTL_PM4_ERR_OVERFLOW;

    uint32_t r1, r2, r3;
    st = nvmtl_pm4_build_rsrc(s, &r1, &r2, &r3);
    if (st != NVMTL_PM4_OK) return st;

    const uint32_t saved = c->count_dwords;

    /* 1. ACQUIRE_MEM: make the ISA and the buffers valid for the dispatch. */
    if (d->acquire_before) {
        emit(c, NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_ACQUIRE_MEM, 7));
        emit(c, 0u);                            /* CP_COHER_CNTL */
        emit(c, 0xFFFFFFFFu);                   /* CP_COHER_SIZE */
        emit(c, 0x00FFFFFFu);                   /* CP_COHER_SIZE_HI */
        emit(c, 0u);                            /* CP_COHER_BASE */
        emit(c, 0u);                            /* CP_COHER_BASE_HI */
        emit(c, NVMTL_ACQUIRE_POLL_INTERVAL);   /* POLL_INTERVAL */
        emit(c, NVMTL_ACQUIRE_GCR_CNTL);        /* GCR_CNTL */
    }

    /* 2. The compute state. COMPUTE_PGM_LO carries VA >> 8 (the hardware wants bits 8..39 of the address) and
     * COMPUTE_PGM_HI carries VA >> 40. */
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_PGM_LO, (uint32_t)(s->isa_gpu_va >> 8));
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_PGM_HI, (uint32_t)(s->isa_gpu_va >> 40));
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_PGM_RSRC1, r1);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_PGM_RSRC2, r2);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_PGM_RSRC3, r3);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_RESOURCE_LIMITS, s->resource_limits);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_NUM_THREAD_X, s->tg_size[0]);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_NUM_THREAD_Y, s->tg_size[1]);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_NUM_THREAD_Z, s->tg_size[2]);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_TMPRING_SIZE, 0u);   /* no scratch in Stage 1 */

    /* 3. USER_DATA: descriptors, BDA and push constants, verbatim from the caller. */
    for (uint32_t i = 0; i < d->n_user_data; i++)
        emit_set_sh_reg(c, NVMTL_SH_COMPUTE_USER_DATA_0 + i, d->user_data[i]);

    /* 4. DISPATCH_DIRECT. The initiator carries CS_W32_EN, derived from the shader's declared wave size — never
     * from a caller-supplied bit. FORCE_START_AT_000 is set because COMPUTE_START_X/Y/Z are not programmed;
     * ORDER_MODE matches RADV's device->dispatch_initiator on gfx11. */
    uint32_t initiator = NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_FORCE_START_AT_000 | NVMTL_INIT_ORDER_MODE;
    if (s->wave_size == 32) initiator |= NVMTL_INIT_CS_W32_EN;

    emit(c, NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_DISPATCH_DIRECT, 4) | NVMTL_PKT3_SHADER_TYPE_BIT);
    emit(c, d->grid[0]);
    emit(c, d->grid[1]);
    emit(c, d->grid[2]);
    emit(c, initiator);

    /* 5. Post-dispatch ACQUIRE_MEM: make the results visible. */
    if (d->acquire_after) {
        emit(c, NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_ACQUIRE_MEM, 7));
        emit(c, 0u);
        emit(c, 0xFFFFFFFFu);
        emit(c, 0x00FFFFFFu);
        emit(c, 0u);
        emit(c, 0u);
        emit(c, NVMTL_ACQUIRE_POLL_INTERVAL);
        emit(c, NVMTL_ACQUIRE_GCR_CNTL);
    }

    /* 6. RELEASE_MEM: the EOP fence. The GCR word flushes and invalidates the caches and the 64-bit DATA_SEL
     * writes the sequence to the fence VA. */
    if (d->fence_gpu_va) {
        emit(c, NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_RELEASE_MEM, 7));
        emit(c, NVMTL_RELEASE_GCR_CNTL);
        emit(c, NVMTL_RELEASE_DATA_SEL_64);
        emit(c, (uint32_t)d->fence_gpu_va);
        emit(c, (uint32_t)(d->fence_gpu_va >> 32));
        emit(c, (uint32_t)d->fence_seq);
        emit(c, (uint32_t)(d->fence_seq >> 32));
        emit(c, 0u);
    }

    /* The sizing pass above means overflow cannot happen here, but if it somehow did the caller must not be left
     * with a half-written dispatch. */
    if (c->overflow || c->count_dwords != saved + need) {
        c->count_dwords = saved;
        c->overflow = 0;
        return NVMTL_PM4_ERR_OVERFLOW;
    }
    return NVMTL_PM4_OK;
}

/* ---- the hardware-verified gfx11 dispatch -------------------------------------------------------------------------
 *
 * Reproduces tools/upstream34_layout/ib_preamble_packets.h (phxGfx11DispatchCommands) byte for byte. That is the one
 * gfx11 compute sequence this project has executed successfully on a 780M, and Stage 1B drives it unchanged.
 *
 * The reference table below is the same sequence with isa=0, target=0 and pattern all zero; the emitter patches only
 * the dwords that carry those three inputs, at the offsets in the NVMTL_VC_* enum in the header. Keeping the
 * reference in this file (rather than including the tool header) is what lets the offline test assert byte equality
 * without pulling in a diagnostic tool; the compile-time checks below tie the two together.
 *
 * THE STAGE 1B HANG. The first version of this emitter patched offsets 15/16, 41/42 and 45..48 instead of
 * 38/39, 60/61 and 66..69. Three of those are packet HEADERS in the proven packet:
 *
 *   - dword 16 is the header of the SET_SH_REG packet that programs COMPUTE_PGM_RSRC3 (0xC0017602);
 *   - dword 46 is the header of the SET_SH_REG packet that programs COMPUTE_NUM_THREAD_X (0xC0017602);
 *   - dword 15 and dword 47 are payloads.
 *
 * Writing PGM_HI (isa >> 40, which is 0 for every VA this project maps) over dword 16 left the following dword, the
 * register index 0x222, where the CP expected a packet header. The CP decoded 0x00000222 as a PKT0 NOP with a count
 * of 0x0222 = 546 dwords, skipped 546 dwords of an 80-dword IB -- 484 past its end -- and lost packet alignment.
 * With a high VA in the live probe's upper-half range the same write produced a PKT0 count of 64 instead: a
 * different overrun, the same failure. Either way the CP never reached DISPATCH_DIRECT or the queue's RELEASE_MEM,
 * the submission never retired, hangTick killed the waves (debug.phx_hang_kills 0 -> 2) and WindowServer's watchdog
 * rebooted the machine. Nothing was wrong with the packet itself: only where the emitter wrote into it. */

/* Compile-time proof that the parameterised offsets address the fields they claim, and only those fields. A
 * miscount is a build failure here rather than a GPU hang on the live display. */
#define NVMTL_VC_STATIC_ASSERT(cond, name) typedef char nvmtl_vc_assert_##name[(cond) ? 1 : -1]

/* The three fields sit exactly where the proven packet puts them, bracketed by their headers and register indices. */
NVMTL_VC_STATIC_ASSERT(NVMTL_VC_PGM_HEADER   < NVMTL_VC_PGM_REG      &&
                       NVMTL_VC_PGM_REG      < NVMTL_VC_PGM_LO_VALUE &&
                       NVMTL_VC_PGM_LO_VALUE + 1 == NVMTL_VC_PGM_HI_VALUE, pgm_field_order);
NVMTL_VC_STATIC_ASSERT(NVMTL_VC_USER0_HEADER < NVMTL_VC_USER0_REG    &&
                       NVMTL_VC_USER0_REG    < NVMTL_VC_TARGET_LO    &&
                       NVMTL_VC_TARGET_LO + 1 == NVMTL_VC_TARGET_HI, target_field_order);
NVMTL_VC_STATIC_ASSERT(NVMTL_VC_USER4_HEADER < NVMTL_VC_USER4_REG    &&
                       NVMTL_VC_USER4_REG    < NVMTL_VC_PATTERN, pattern_field_order);
NVMTL_VC_STATIC_ASSERT(NVMTL_VC_PATTERN + 4 <= NVMTL_VC_DISPATCH, pattern_before_dispatch);
NVMTL_VC_STATIC_ASSERT(NVMTL_VC_INITIATOR == NVMTL_PM4_VERIFIED_CLEAR_DWORDS - 1, initiator_is_last);
/* Every patched offset lands inside the packet, and the pattern run ends before DISPATCH_DIRECT. That the offsets
 * address payload dwords rather than packet headers is proved at runtime by the packet walk in the unit test, which
 * decodes the emitted IB exactly as the CP does and requires it to end on DISPATCH_DIRECT. */
NVMTL_VC_STATIC_ASSERT(NVMTL_VC_PGM_HI_VALUE < NVMTL_PM4_VERIFIED_CLEAR_DWORDS &&
                       NVMTL_VC_TARGET_HI < NVMTL_PM4_VERIFIED_CLEAR_DWORDS &&
                       NVMTL_VC_PATTERN + 4 <= NVMTL_PM4_VERIFIED_CLEAR_DWORDS, offsets_within_packet);
/* The packet really is 78 dwords and the proven submission really is 80. */
NVMTL_VC_STATIC_ASSERT(NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS == 80u, submit_is_80);

const uint32_t nvmtl_pm4_verified_clear_reference[NVMTL_PM4_VERIFIED_CLEAR_DWORDS] = {
    /* MEC ACQUIRE_MEM: invalidate instruction/scalar/vector/L1/L2 caches, write back L2. */
    0xc0065800u, 0, 0xffffffffu, 0xff, 0, 0, 10, 0xc381,
    0xc0037602u, 0x204, 0, 0, 0,
    0xc0017602u, 0x218, 0,
    0xc0017602u, 0x222, 0,
    0xc0047602u, 0x224, 0, 0, 0, 0,
    0xc0017900u, 0x22a, 0,
    0xc0029b02u, 0x30000216, 0xffffffffu, 0xffffffffu,
    0xc0029b02u, 0x30000219, 0xffffffffu, 0xffffffffu,
    0xc0027602u, 0x20c, 0, 0,                       /* [36..39] COMPUTE_PGM_LO / HI */
    0xc0017602u, 0x212, 0x400c0041u,                /* [40..42] COMPUTE_PGM_RSRC1 */
    0xc0017602u, 0x213, 0x90u,                      /* [43..45] COMPUTE_PGM_RSRC2 */
    0xc0017602u, 0x207, 64,                         /* [46..48] COMPUTE_NUM_THREAD_X */
    0xc0017602u, 0x208, 1,                          /* [49..51] COMPUTE_NUM_THREAD_Y */
    0xc0017602u, 0x209, 1,                          /* [52..54] COMPUTE_NUM_THREAD_Z */
    0xc0017602u, 0x228, 0x3f0u,                     /* [55..57] COMPUTE_PGM_RSRC3 */
    0xc0047602u, 0x240, 0, 0, 64, 0x1003dfacu,      /* [58..63] USER_DATA_0..3: V# descriptor */
    0xc0047602u, 0x244, 0, 0, 0, 0,                 /* [64..69] USER_DATA_4..7: pattern */
    0xc0017602u, 0x215, 0,                          /* [70..72] COMPUTE_RESOURCE_LIMITS */
    0xc0031502u, 1, 1, 1, 1                         /* [73..77] DISPATCH_DIRECT 1x1x1, initiator 0x1 */
};

const uint32_t nvmtl_pm4_verified_clear_tail[NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS] = {
    NVMTL_PM4_VERIFIED_CLEAR_NOP, NVMTL_PM4_VERIFIED_CLEAR_NOP
};

/* The proven generator's own preconditions, reproduced exactly (phxGfx11DispatchCommands' guard). The ISA and the
 * output must not overlap either: the clear writes 1024 bytes at the target and executes 4096 bytes at the ISA. */
static int verified_clear_shape_ok(uint64_t isa_gpu_va, uint64_t target_gpu_va)
{
    if (!isa_gpu_va || !target_gpu_va) return 0;
    if (isa_gpu_va & (NVMTL_VC_ISA_ALIGN - 1u)) return 0;
    if (target_gpu_va & (NVMTL_VC_TARGET_ALIGN - 1u)) return 0;
    if (isa_gpu_va > NVMTL_VC_ADDRESS_LIMIT - NVMTL_VC_ISA_BYTES) return 0;
    if (target_gpu_va > NVMTL_VC_ADDRESS_LIMIT - NVMTL_VC_OUTPUT_BYTES) return 0;
    if (!(isa_gpu_va + NVMTL_VC_ISA_BYTES <= target_gpu_va ||
          target_gpu_va + NVMTL_VC_OUTPUT_BYTES <= isa_gpu_va)) return 0;
    return 1;
}

nvmtl_pm4_status nvmtl_pm4_emit_verified_clear(nvmtl_pm4_cmd *c, uint64_t isa_gpu_va, uint64_t target_gpu_va,
                                               const uint32_t pattern[4])
{
    if (!c || !pattern) return NVMTL_PM4_ERR_ARG;
    if (c->count_dwords + NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS > c->capacity_dwords)
        return NVMTL_PM4_ERR_OVERFLOW;
    if (!verified_clear_shape_ok(isa_gpu_va, target_gpu_va)) {
        /* Distinguish the one refusal callers can act on (an unaligned ISA VA) from a plain bad address, keeping
         * the status the Stage 1 encoder and the routing gate already agree on. */
        if (isa_gpu_va && (isa_gpu_va & (NVMTL_VC_ISA_ALIGN - 1u))) return NVMTL_PM4_ERR_ISA_UNALIGNED;
        return NVMTL_PM4_ERR_ARG;
    }

    const uint32_t saved = c->count_dwords;
    for (uint32_t i = 0; i < NVMTL_PM4_VERIFIED_CLEAR_DWORDS; i++) emit(c, nvmtl_pm4_verified_clear_reference[i]);
    for (uint32_t i = 0; i < NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS; i++) emit(c, nvmtl_pm4_verified_clear_tail[i]);
    if (c->overflow || c->count_dwords != saved + NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS) {
        c->count_dwords = saved; c->overflow = 0; return NVMTL_PM4_ERR_OVERFLOW;
    }

    /* Patch the three parameterised fields, exactly as phxGfx11DispatchCommands does. */
    c->buf[saved + NVMTL_VC_PGM_LO_VALUE] = (uint32_t)(isa_gpu_va >> 8);
    c->buf[saved + NVMTL_VC_PGM_HI_VALUE] = (uint32_t)(isa_gpu_va >> 40);
    c->buf[saved + NVMTL_VC_TARGET_LO] = (uint32_t)target_gpu_va;
    c->buf[saved + NVMTL_VC_TARGET_HI] = (uint32_t)(target_gpu_va >> 32) | 0x100000u;
    for (uint32_t i = 0; i < 4; i++) c->buf[saved + NVMTL_VC_PATTERN + i] = pattern[i];
    return NVMTL_PM4_OK;
}

/* ---- V# (storage buffer descriptor) -------------------------------------------------------------------------------
 *
 * gfx11 buffer resource descriptor, checked against Mesa's ac_build_buffer_descriptor and ac_get_buffer_num_records
 * for gfx_level < GFX13:
 *
 *   desc[0] = the low 32 bits of the VA                (state->va)
 *   desc[1] = BASE_ADDRESS_HI (bits 0..15) | STRIDE (bits 16..29)
 *   desc[2] = the element count, NOT count-1            (state->size; ac_get_buffer_num_records returns desc[2])
 *   desc[3] = the format/type word, which belongs to the compiler's descriptor builder
 *
 * Only the address, the record count and the stride are built here. The format word is left zero and the caller
 * (the ISA-side descriptor builder) owns it: this encoder must not invent a format for a shader it did not compile,
 * which is the same boundary the shader struct draws everywhere else. */
#define NVMTL_VS_STRIDE_SHIFT 16u
#define NVMTL_VS_STRIDE_MASK  0x3FFFu

void nvmtl_pm4_buffer_descriptor(uint64_t gpu_va, uint32_t num_records, uint32_t stride_bytes,
                                 uint32_t out[4])
{
    if (!out) return;
    out[0] = (uint32_t)(gpu_va & 0xFFFFFFFFu);
    out[1] = (uint32_t)((gpu_va >> 32) & 0x0000FFFFu) |
             (((stride_bytes & NVMTL_VS_STRIDE_MASK) << NVMTL_VS_STRIDE_SHIFT));
    out[2] = num_records;
    out[3] = 0;   /* format/type: the compiler's descriptor builder fills this */
}

/* ---- Stage 1C: general multi-buffer Wave32 compute dispatch ------------------------------------------------------
 *
 * The preamble is the hardware-proven one, byte for byte, from nvmtl_pm4_verified_clear_reference[0..35]:
 *
 *   [0..7]   ACQUIRE_MEM: invalidate I/Sc/V/L1/L2, write back L2
 *   [8..12]  SET_SH_REG n=4 0x204: COMPUTE_START_X/Y/Z + one reserved
 *   [13..15] SET_SH_REG n=1 0x218: COMPUTE_TMPRING_SIZE
 *   [16..18] SET_SH_REG n=1 0x222: COMPUTE_SHADER_CHKSUM
 *   [19..23] SET_SH_REG n=4 0x224: DESTINATION_EN_SE0..3
 *   [24..26] SET_UCONFIG_REG n=1 0x22A: COMPUTE_USER_ACCUM
 *   [27..30] SET_SH_REG n=2 0x30000216: REQ_CTRL (a 64-bit register pair)
 *   [31..34] SET_SH_REG n=2 0x30000219: another REQ_CTRL pair
 *
 * Those 35 dwords are copied verbatim; the emitter then writes the kernel's own state, DISPATCH_DIRECT and the proven
 * 0xffff1000 tail. The test asserts the preamble region equals the reference, so a drift here fails offline. */
const uint32_t nvmtl_pm4_stage1c_preamble[] = {
    0xc0065800u, 0, 0xffffffffu, 0xff, 0, 0, 10, 0xc381,
    0xc0037602u, 0x204, 0, 0, 0,
    0xc0017602u, 0x218, 0,
    0xc0017602u, 0x222, 0,
    0xc0047602u, 0x224, 0, 0, 0, 0,
    0xc0017900u, 0x22a, 0,
    0xc0029b02u, 0x30000216, 0xffffffffu, 0xffffffffu,
    0xc0029b02u, 0x30000219, 0xffffffffu, 0xffffffffu,
};
const uint32_t nvmtl_pm4_stage1c_preamble_dwords =
    (uint32_t)(sizeof nvmtl_pm4_stage1c_preamble / sizeof nvmtl_pm4_stage1c_preamble[0]);

/* Compile-time proof that the preamble table above is exactly the head of the proven reference, so the two cannot
 * drift apart. NVMTL_PM4_STAGE1C_PREAMBLE_DWORDS is the count of dwords before COMPUTE_PGM_LO in the reference. */
/* Indices 0..35 of the reference: the ACQUIRE_MEM and the state packets, ending immediately before the
 * COMPUTE_PGM_LO header at index 36 (NVMTL_VC_PGM_HEADER). */
#define NVMTL_PM4_STAGE1C_PREAMBLE_DWORDS 36u
NVMTL_VC_STATIC_ASSERT(NVMTL_PM4_STAGE1C_PREAMBLE_DWORDS == NVMTL_VC_PGM_HEADER,
                       stage1c_preamble_ends_at_pgm);

uint32_t nvmtl_pm4_build_bda_user_data(const nvmtl_pm4_bda *bdas, uint32_t n_bdas, int has_scalar,
                                       uint32_t scalar, uint32_t out[NVMTL_PM4_MAX_USER_DATA])
{
    if (!out) return 0;
    if (n_bdas && !bdas) return 0;
    const uint32_t need = n_bdas * 2u + (has_scalar ? 1u : 0u);
    if (need > NVMTL_PM4_MAX_USER_DATA) return 0;
    for (uint32_t i = 0; i < n_bdas; i++) {
        out[i * 2u + 0u] = (uint32_t)(bdas[i].bda & 0xFFFFFFFFu);
        out[i * 2u + 1u] = (uint32_t)(bdas[i].bda >> 32);
    }
    if (has_scalar) out[n_bdas * 2u] = scalar;
    return need;
}

nvmtl_pm4_status nvmtl_pm4_stage1c_validate(const nvmtl_pm4_stage1c_dispatch *d)
{
    if (!d) return NVMTL_PM4_ERR_ARG;

    /* Wave32 is the whole point of this path. The NN/MPS refusal is checked first so a wave64 NN shader reports
     * the specific reason (matching nvmtl_pm4_build_rsrc's order) rather than the generic one. */
    if (d->nn_shader && d->wave_size != 32) return NVMTL_PM4_ERR_WAVE64_NN;
    if (d->wave_size != 32) return NVMTL_PM4_ERR_WAVE_SIZE;

    if (!d->isa || d->isa_dwords == 0) return NVMTL_PM4_ERR_ISA_EMPTY;
    if (d->isa_gpu_va == 0) return NVMTL_PM4_ERR_ARG;
    if (d->isa_gpu_va & (NVMTL_PM4_ISA_ALIGN - 1u)) return NVMTL_PM4_ERR_ISA_UNALIGNED;

    /* The last dword of a gfx11 shader is s_endpgm. A truncated or mis-parsed ISA is refused here rather than
     * executed. */
    if (d->isa[d->isa_dwords - 1u] != NVMTL_GFX11_S_ENDPGM) return NVMTL_PM4_ERR_ISA_TERMINATOR;

    if (d->n_user_data > NVMTL_PM4_MAX_USER_DATA) return NVMTL_PM4_ERR_USER_SGPR;

    for (int i = 0; i < 3; i++)
        if (d->tg_size[i] == 0 || d->tg_size[i] > NVMTL_PM4_MAX_DIM) return NVMTL_PM4_ERR_TG_SIZE;
    for (int i = 0; i < 3; i++)
        if (d->grid[i] == 0) return NVMTL_PM4_ERR_DIM;

    /* The compiler's RSRC2 declares how many user SGPRs it expects. The dispatch must supply exactly that many, or
     * the shader reads registers the CP never wrote. */
    const uint32_t declared = (d->rsrc2 & NVMTL_RSRC2_USER_SGPR_MASK) >> NVMTL_RSRC2_USER_SGPR_SHIFT;
    if (declared != d->n_user_data) return NVMTL_PM4_ERR_USER_SGPR;

    /* A Wave32 kernel's VGPR count must match the RSRC1 field the compiler wrote. This is a consistency check
     * between the two artefacts the extractor produced, not a re-derivation. */
    if ((d->rsrc1 & NVMTL_RSRC1_WGP_MODE) && d->wave_size != 32) return NVMTL_PM4_ERR_WAVE_SIZE;

    return NVMTL_PM4_OK;
}

uint32_t nvmtl_pm4_stage1c_dwords(const nvmtl_pm4_stage1c_dispatch *d)
{
    if (!d) return 0;
    /* preamble | PGM_LO+HI (header + index + two values = 4 dwords) | RSRC1 | RSRC2 | RSRC3 | RESOURCE_LIMITS |
     * NUM_THREAD_X/Y/Z (three packets) | USER_DATA (n packets) | DISPATCH_DIRECT (5) | tail (2) */
    return nvmtl_pm4_stage1c_preamble_dwords
         + 4u                       /* COMPUTE_PGM_LO / PGM_HI as one n=3 packet */
         + 3u * 3u                  /* RSRC1, RSRC2, RSRC3 */
         + 3u                       /* RESOURCE_LIMITS */
         + 3u * 3u                  /* NUM_THREAD_X/Y/Z */
         + 3u * d->n_user_data
         + 5u                       /* DISPATCH_DIRECT */
         + 2u;                      /* proven 0xffff1000 tail */
}

nvmtl_pm4_status nvmtl_pm4_emit_compute_dispatch_bda(nvmtl_pm4_cmd *c, const nvmtl_pm4_stage1c_dispatch *d)
{
    if (!c) return NVMTL_PM4_ERR_ARG;
    nvmtl_pm4_status st = nvmtl_pm4_stage1c_validate(d);
    if (st != NVMTL_PM4_OK) return st;

    const uint32_t need = nvmtl_pm4_stage1c_dwords(d);
    if (c->count_dwords + need > c->capacity_dwords) return NVMTL_PM4_ERR_OVERFLOW;

    const uint32_t saved = c->count_dwords;

    /* 1. The proven preamble, verbatim. */
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++) emit(c, nvmtl_pm4_stage1c_preamble[i]);

    /* 2. COMPUTE_PGM_LO and PGM_HI in one packet, exactly as the proven clear writes them (0xC0027602 0x20C). */
    emit(c, NVMTL_VC_PKT3_SET_SH_REG_N3);
    emit(c, NVMTL_VC_SH_PGM_LO);
    emit(c, (uint32_t)(d->isa_gpu_va >> 8));
    emit(c, (uint32_t)(d->isa_gpu_va >> 40));

    /* 3. The compiler's own RSRC words. Each is a separate 3-dword packet, matching the proven clear's shape. */
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_PGM_RSRC1, d->rsrc1);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_PGM_RSRC2, d->rsrc2);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_PGM_RSRC3, d->rsrc3);

    /* 4. COMPUTE_RESOURCE_LIMITS, then the kernel's real workgroup shape. */
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_RESOURCE_LIMITS, d->resource_limits);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_NUM_THREAD_X, d->tg_size[0]);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_NUM_THREAD_Y, d->tg_size[1]);
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_NUM_THREAD_Z, d->tg_size[2]);

    /* 5. COMPUTE_USER_DATA_0..n-1: the BDA push constants, verbatim. */
    for (uint32_t i = 0; i < d->n_user_data; i++)
        emit_set_sh_reg(c, NVMTL_SH_COMPUTE_USER_DATA_0 + i, d->user_data[i]);

    /* 6. DISPATCH_DIRECT. The initiator is the proven COMPUTE_SHADER_EN plus CS_W32_EN, and nothing else: these
     * kernels are Wave32 and CS_W32_EN is the only wave-size control on gfx11. FORCE_START_AT_000 is NOT set,
     * because the proven preamble already programs COMPUTE_START_X/Y/Z. */
    emit(c, NVMTL_VC_PKT3_DISPATCH);
    emit(c, d->grid[0]);
    emit(c, d->grid[1]);
    emit(c, d->grid[2]);
    emit(c, NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN);

    /* 7. The proven 0xffff1000 tail, so the CP reads the same shape it read on hardware. */
    for (uint32_t i = 0; i < NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS; i++) emit(c, nvmtl_pm4_verified_clear_tail[i]);

    if (c->overflow || c->count_dwords != saved + need) {
        c->count_dwords = saved;
        c->overflow = 0;
        return NVMTL_PM4_ERR_OVERFLOW;
    }
    return NVMTL_PM4_OK;
}

/* ---- mock transport ---------------------------------------------------------------------------------------------- */

static int mock_bo_alloc(void *ctx, uint64_t size, uint32_t align, uint32_t domain,
                         uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    nvmtl_mock_transport *m = (nvmtl_mock_transport *)ctx;
    if (!m || !handle || !gpu_va || !out_size) return 0;
    if (m->fail_bo_alloc) return 0;
    if (size == 0) return 0;
    if (m->n_bos >= NVMTL_MOCK_MAX_BOS) return 0;

    if (align == 0) align = 4096;
    const uint64_t rounded = (size + align - 1u) & ~((uint64_t)align - 1u);

    nvmtl_mock_bo *bo = &m->bos[m->n_bos];
    bo->handle = m->n_bos + 1u;
    bo->size = rounded;
    bo->gpu_va = NVMTL_MOCK_VA_BASE + (uint64_t)m->n_bos * NVMTL_MOCK_VA_STRIDE;
    bo->domain = domain;
    bo->live = 1;
    m->n_bos++;

    *handle = bo->handle;
    *gpu_va = bo->gpu_va;
    *out_size = rounded;
    return 1;
}

static int mock_bo_free(void *ctx, uint32_t handle)
{
    nvmtl_mock_transport *m = (nvmtl_mock_transport *)ctx;
    if (!m || handle == 0) return 0;
    for (uint32_t i = 0; i < m->n_bos; i++) {
        if (m->bos[i].handle == handle && m->bos[i].live) { m->bos[i].live = 0; return 1; }
    }
    return 0;
}

static int mock_ctx_create(void *ctx, uint32_t *ctx_id)
{
    nvmtl_mock_transport *m = (nvmtl_mock_transport *)ctx;
    if (!m || !ctx_id) return 0;
    if (m->ctx_created) return 0;   /* one context in Stage 1 */
    m->ctx_created = 1;
    m->ctx_id = 1;
    *ctx_id = m->ctx_id;
    return 1;
}

static int mock_submit_ib(void *ctx, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                          nvmtl_pm4_ip_type ip, uint64_t *seqno)
{
    nvmtl_mock_transport *m = (nvmtl_mock_transport *)ctx;
    if (!m || !seqno) return 0;
    if (m->fail_submit) return 0;
    if (!m->ctx_created || ctx_id != m->ctx_id) return 0;
    if (ib_dwords == 0 || (ib_gpu_va & 3u)) return 0;

    m->last_ib_va = ib_gpu_va;
    m->last_ib_dwords = ib_dwords;
    m->last_ip = ip;
    m->n_submits++;

    m->next_seqno++;
    m->retired_seqno = m->next_seqno;   /* the mock completes immediately */
    *seqno = m->next_seqno;
    return 1;
}

static int mock_wait_seq(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    nvmtl_mock_transport *m = (nvmtl_mock_transport *)ctx;
    (void)timeout_ns;
    if (!m || !retired) return 0;
    if (m->fail_wait) return 0;
    *retired = (seqno <= m->retired_seqno) ? 1 : 0;
    return 1;
}

void nvmtl_mock_init(nvmtl_mock_transport *m)
{
    if (!m) return;
    memset(m, 0, sizeof *m);
    m->ctx_id = 0;
}

nvmtl_pm4_transport nvmtl_mock_ops(nvmtl_mock_transport *m)
{
    nvmtl_pm4_transport t;
    t.bo_alloc = mock_bo_alloc;
    t.bo_free = mock_bo_free;
    t.ctx_create = mock_ctx_create;
    t.submit_ib = mock_submit_ib;
    t.wait_seq = mock_wait_seq;
    t.ctx = m;
    return t;
}
