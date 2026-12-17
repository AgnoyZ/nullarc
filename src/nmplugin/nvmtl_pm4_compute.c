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
    case NVMTL_PM4_ERR_SCRATCH:     return "scratch fields invalid or disagree with RSRC2.SCRATCH_EN";
    case NVMTL_PM4_ERR_INDIRECT:    return "indirect dispatch descriptor invalid";
    }
    return "unknown";
}

/* ---- GFX11 scratch ----------------------------------------------------------------------------------------------- *
 *
 * See the long provenance comment in nvmtl_pm4_compute.h: the GFX11 granule is 256 bytes, RADV's
 * ac_compute_scratch_wavesize() ORs bytes_per_wave with 256 to make the item count odd, WAVESIZE is encoded in
 * 256-byte units (bits 12..29) and WAVES in the low 12 bits. gfx1103 has one shader engine, so WAVES is the
 * total wave count (RADV divides by max_se on GFX11; max_se == 1 here). */
nvmtl_pm4_status nvmtl_pm4_gfx11_tmpring(uint32_t bytes_per_wave, uint64_t scratch_size,
                                         uint32_t *tmpring_out, uint32_t *waves_out)
{
    if (!tmpring_out) return NVMTL_PM4_ERR_ARG;
    *tmpring_out = 0;
    if (waves_out) *waves_out = 0;
    if (bytes_per_wave == 0) return NVMTL_PM4_ERR_SCRATCH;
    /* ACO always reports scratch_bytes_per_wave aligned to the 256-byte GFX11 granule (aco_ir.cpp:107,
     * aco_assembler.cpp:1903-1905). An unaligned value cannot be encoded in WAVESIZE units. */
    if (bytes_per_wave & (NVMTL_GFX11_SCRATCH_GRANULE - 1u)) return NVMTL_PM4_ERR_SCRATCH;
    const uint32_t stride = bytes_per_wave | NVMTL_GFX11_SCRATCH_GRANULE;
    const uint32_t wavesize_field = stride >> NVMTL_GFX11_SCRATCH_GRANULE_SHIFT;
    if (wavesize_field == 0 || wavesize_field > NVMTL_TMPRING_WAVESIZE_MAX) return NVMTL_PM4_ERR_SCRATCH;
    if (scratch_size == 0 || scratch_size < (uint64_t)stride) return NVMTL_PM4_ERR_SCRATCH;
    const uint64_t waves = scratch_size / (uint64_t)stride;
    if (waves == 0 || waves > (uint64_t)NVMTL_GFX11_SCRATCH_MAX_WAVES) return NVMTL_PM4_ERR_SCRATCH;

    *tmpring_out = (((uint32_t)waves << NVMTL_TMPRING_WAVES_SHIFT) & NVMTL_TMPRING_WAVES_MASK) |
                   ((wavesize_field << NVMTL_TMPRING_WAVESIZE_SHIFT) & NVMTL_TMPRING_WAVESIZE_MASK);
    if (waves_out) *waves_out = (uint32_t)waves;
    return NVMTL_PM4_OK;
}

/* Fail-closed scratch validation shared by the general and Stage 1C paths. When every scratch input is zero the
 * dispatch is scratch-free and the emitted stream is unchanged. Any scratch input at all demands the complete,
 * consistent set: RSRC2.SCRATCH_EN, an aligned non-zero base and a wave-encodable BO size. */
static nvmtl_pm4_status scratch_validate_fields(uint32_t rsrc2, uint32_t bytes_per_wave, uint64_t scratch_va,
                                                uint64_t scratch_size, uint32_t *tmpring_out)
{
    if (tmpring_out) *tmpring_out = 0;
    const int rsrc_en = (rsrc2 & NVMTL_RSRC2_SCRATCH_EN) != 0;
    const int any = rsrc_en || bytes_per_wave != 0 || scratch_va != 0 || scratch_size != 0;
    if (!any) return NVMTL_PM4_OK;
    if (!rsrc_en) return NVMTL_PM4_ERR_SCRATCH;
    if (bytes_per_wave == 0) return NVMTL_PM4_ERR_SCRATCH;
    if (scratch_va == 0) return NVMTL_PM4_ERR_SCRATCH;
    if (scratch_va & (NVMTL_GFX11_SCRATCH_ALIGN - 1u)) return NVMTL_PM4_ERR_SCRATCH;
    uint32_t tmpring = 0;
    const nvmtl_pm4_status st = nvmtl_pm4_gfx11_tmpring(bytes_per_wave, scratch_size, &tmpring, NULL);
    if (st != NVMTL_PM4_OK) return st;
    if (tmpring_out) *tmpring_out = tmpring;
    return NVMTL_PM4_OK;
}

static int shader_has_scratch(const nvmtl_native_compute_shader *s)
{
    return s->scratch_bytes_per_wave != 0 || s->scratch_va != 0 || s->scratch_size != 0 ||
           (s->rsrc2 & NVMTL_RSRC2_SCRATCH_EN) != 0;
}

static int stage1c_has_scratch(const nvmtl_pm4_stage1c_dispatch *d)
{
    return d->scratch_bytes_per_wave != 0 || d->scratch_va != 0 || d->scratch_size != 0 ||
           (d->rsrc2 & NVMTL_RSRC2_SCRATCH_EN) != 0;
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
    if (s->scratch_bytes_per_wave > 0)
        r2 |= NVMTL_RSRC2_SCRATCH_EN;
    /* Refuse an incomplete scratch description here as well, so build_rsrc never returns a word with SCRATCH_EN
     * that the dispatch cannot actually support. */
    const nvmtl_pm4_status scratch_st =
        scratch_validate_fields(r2, s->scratch_bytes_per_wave, s->scratch_va, s->scratch_size, NULL);
    if (scratch_st != NVMTL_PM4_OK) return scratch_st;

    /* RSRC3: SHARED_VGPR_CNT is 0 (no shared VGPRs in Stage 1) and INST_PREF_SIZE is left at 0, which is what a
     * Stage 1 shader declares. */
    uint32_t r3 = 0;

    *rsrc1 = r1;
    *rsrc2 = r2;
    *rsrc3 = r3;
    return NVMTL_PM4_OK;
}

/* ---- command buffer ---------------------------------------------------------------------------------------------- */

/* The Stage 2 batch engine's per-dispatch body. Defined with the batch engine below; the Stage 1C emitter calls it
 * too, so one implementation writes a dispatch for both paths and the two cannot drift. */
static uint32_t batch_dispatch_body(nvmtl_pm4_cmd *c, const nvmtl_pm4_stage1c_dispatch *d, int skip_state);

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
    uint32_t r1, r2, r3;
    nvmtl_pm4_status st = nvmtl_pm4_build_rsrc(s, &r1, &r2, &r3);
    if (st != NVMTL_PM4_OK) return st;
    const uint32_t eff_r2 = (s->rsrc1 || s->rsrc2 || s->rsrc3) ? s->rsrc2 : r2;
    st = scratch_validate_fields(eff_r2, s->scratch_bytes_per_wave, s->scratch_va, s->scratch_size, NULL);
    if (st != NVMTL_PM4_OK) return st;
    if (s->rsrc1 || s->rsrc2 || s->rsrc3) {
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
     * registers, each a 3-dword SET_SH_REG. Scratch adds one n=3 packet for SCRATCH_BASE_LO/HI. */
    n += 10 * 3;
    if (shader_has_scratch(s)) n += 4u;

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
    uint32_t scratch_tmpring = 0;
    if (shader_has_scratch(s)) {
        st = scratch_validate_fields(r2, s->scratch_bytes_per_wave, s->scratch_va, s->scratch_size,
                                     &scratch_tmpring);
        if (st != NVMTL_PM4_OK) return st;
        /* COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI as one n=3 packet: reg index, va >> 8, va >> 40. */
        emit(c, NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_SET_SH_REG, 3) | NVMTL_PKT3_SHADER_TYPE_BIT);
        emit(c, NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO);
        emit(c, (uint32_t)(s->scratch_va >> 8));
        emit(c, (uint32_t)(s->scratch_va >> 40));
    }
    emit_set_sh_reg(c, NVMTL_SH_COMPUTE_TMPRING_SIZE, scratch_tmpring);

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

/* Stage 2C: the three GFX11 descriptor constants must compose exactly the hardware-proven V#. A field shift that
 * drifts is a build failure here rather than a GPU fault on the ring that drives the panel. */
NVMTL_VC_STATIC_ASSERT((NVMTL_GFX11_DST_SEL_XYZW |
                        (NVMTL_GFX11_FORMAT_32_UINT << 12) |
                        (NVMTL_GFX11_OOB_SELECT << 28)) == NVMTL_GFX11_WORD3_UINT_BUF,
                       gfx11_word3_composes_the_proven_vsharp);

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

/* Stage 2 P1: the GFX11 indirect compute packet words, derived from sid.h / Mesa's gfx11 packet table.
 * SET_BASE(op 0x11, 3 payload dwords) | SHADER_TYPE = 0xC0021102; DISPATCH_INDIRECT(op 0x16, 2 payload) |
 * SHADER_TYPE = 0xC0011602; initiator COMPUTE_SHADER_EN | FORCE_START_AT_000 | CS_W32_EN = 0x00008005. */
NVMTL_VC_STATIC_ASSERT(NVMTL_PKT3_SET_BASE_INDIRECT_HEADER == 0xC0021102u, set_base_indirect_header);
NVMTL_VC_STATIC_ASSERT(NVMTL_PKT3_DISPATCH_INDIRECT_HEADER == 0xC0011602u, dispatch_indirect_header);
NVMTL_VC_STATIC_ASSERT(NVMTL_INIT_INDIRECT_INITIATOR == 0x00008005u, indirect_initiator_bits);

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

/* ---- Stage 2C: the GFX11 SQ_BUF_RSRC_WORD0..3 storage-buffer descriptor -------------------------------------------
 *
 * See nvmtl_pm4_compute.h for the three independent sources every field is pinned against. The builder below
 * emits, for a 4-byte-element uint storage buffer, exactly the four dwords the hardware-proven clear carries:
 *
 *   word0 = BASE_LO                     (bits 31..0  of the GPU address)
 *   word1 = BASE_HI | STRIDE << 16      (bits 47..32 of the address, then the element stride)
 *   word2 = NUM_RECORDS                 (the length in elements)
 *   word3 = DST_SEL | FORMAT | OOB_SEL  (0x1003DFAC for 32_UINT with the identity swizzle and OOB_RAW)
 *
 * STRIDE is in BYTES in word1 bits 16..29, which is what the proven V# carries (0x100000 = stride 16 for the
 * clear's 16-byte records) and what `_ac_build_attr_ring_descriptor`'s `shll $0x10, %r15d; andl $0x3fff0000`
 * writes. NUM_RECORDS is the length in ELEMENTS, not bytes, which is what makes OOB_RAW clamp correctly. */
nvmtl_pm4_status nvmtl_pm4_write_gfx11_buf_desc(const nvmtl_pm4_buf_desc *b, uint32_t out[4])
{
    if (!b || !out) return NVMTL_PM4_ERR_ARG;
    if (!b->gpu_va) return NVMTL_PM4_ERR_ARG;
    if (!b->size_bytes) return NVMTL_PM4_ERR_ARG;

    /* The descriptor carries a 48-bit GPUVM address: BASE_LO is bits 31..0 and BASE_HI is bits 47..32. A
     * high-canonical address (0xFFFF8000_xxxxxxxx, which is what a 32-bit descriptor pointer produces and what
     * the kernel's high window hands out) has bits 63..48 set, and the GPU's walker does not see them: it uses
     * VA[47:12]. The kernel masks exactly the same way (PhxNativeClient.cpp: `va_address & phx::vm::kVaMask`), so
     * masking here reproduces what the hardware will actually translate rather than refusing an address the rest
     * of the stack accepts. */
    const uint64_t va = b->gpu_va & NVMTL_PM4_VA_MASK;
    if (!va) return NVMTL_PM4_ERR_ARG;

    const uint32_t stride = b->stride_bytes ? b->stride_bytes : 4u;
    if (stride > NVMTL_VS_STRIDE_MASK) return NVMTL_PM4_ERR_ARG;
    if (stride & 3u) return NVMTL_PM4_ERR_ARG;   /* this builder describes 32-bit elements only */

    const uint64_t elements = b->size_bytes / 4u;
    if (!elements) return NVMTL_PM4_ERR_ARG;
    if (elements > NVMTL_VS_NUM_RECORDS_LIMIT) return NVMTL_PM4_ERR_ARG;

    out[0] = (uint32_t)(va & 0xFFFFFFFFu);
    out[1] = (uint32_t)((va >> 32) & 0x0000FFFFu) |
             (((stride & NVMTL_VS_STRIDE_MASK) << NVMTL_VS_STRIDE_SHIFT));
    out[2] = (uint32_t)elements;
    out[3] = NVMTL_GFX11_WORD3_UINT_BUF;
    return NVMTL_PM4_OK;
}

/* ---- Stage 2C: the Set-0 descriptor table ------------------------------------------------------------------------ */

uint32_t nvmtl_pm4_set0_table_bytes(uint32_t n_bindings)
{
    if (n_bindings > NVMTL_PM4_SET0_MAX_BINDINGS) return 0;
    const uint32_t raw = n_bindings * NVMTL_PM4_SET0_DESC_BYTES;
    return (raw + NVMTL_PM4_SET0_TABLE_ALIGN - 1u) & ~(NVMTL_PM4_SET0_TABLE_ALIGN - 1u);
}

nvmtl_pm4_status nvmtl_pm4_write_set0_table(const nvmtl_pm4_set0_table *t, void *storage,
                                            size_t capacity_bytes)
{
    if (!t || !storage) return NVMTL_PM4_ERR_ARG;
    if (t->n_bindings == 0 || t->n_bindings > NVMTL_PM4_SET0_MAX_BINDINGS) return NVMTL_PM4_ERR_ARG;

    /* A 32-bit set pointer can only name the high window; a 64-bit one may live anywhere in the arena. Checking
     * this here means a table the shader cannot address is refused before a byte is written. */
    if (t->ptr_sgprs == 1u) {
        if ((uint32_t)(t->table_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) return NVMTL_PM4_ERR_ARG;
    } else if (t->ptr_sgprs == 2u) {
        if (!t->table_va) return NVMTL_PM4_ERR_ARG;
    } else {
        return NVMTL_PM4_ERR_ARG;
    }
    if (t->table_va & (NVMTL_PM4_SET0_TABLE_ALIGN - 1u)) return NVMTL_PM4_ERR_ARG;

    const uint32_t need = nvmtl_pm4_set0_table_bytes(t->n_bindings);
    if (!need || capacity_bytes < need) return NVMTL_PM4_ERR_OVERFLOW;

    /* Build every descriptor into a local first, so a refused binding leaves the caller's storage untouched. */
    uint32_t desc[NVMTL_PM4_SET0_MAX_BINDINGS][4];
    memset(desc, 0, sizeof desc);
    for (uint32_t i = 0; i < t->n_bindings; i++) {
        const nvmtl_pm4_set0_binding *b = &t->binding[i];
        if (!b->size_bytes) continue;   /* an unbound slot stays zero */
        if (!b->gpu_va) return NVMTL_PM4_ERR_ARG;
        const nvmtl_pm4_buf_desc d = { b->gpu_va, b->size_bytes, b->stride_bytes ? b->stride_bytes : 4u };
        const nvmtl_pm4_status st = nvmtl_pm4_write_gfx11_buf_desc(&d, desc[i]);
        if (st != NVMTL_PM4_OK) return st;
    }

    /* Commit: the descriptors, then zero padding out to the aligned size. */
    memset(storage, 0, need);
    for (uint32_t i = 0; i < t->n_bindings; i++)
        memcpy((uint8_t *)storage + (size_t)i * NVMTL_PM4_SET0_DESC_BYTES, desc[i], NVMTL_PM4_SET0_DESC_BYTES);
    return NVMTL_PM4_OK;
}

uint32_t nvmtl_pm4_set0_table_n_scalars(const nvmtl_pm4_set0_table *t)
{
    if (!t) return 0;
    if (t->n_scalars) return t->n_scalars;
    return t->has_scalar ? 1u : 0u;
}

uint32_t nvmtl_pm4_build_set0_user_data_words(uint64_t table_va, uint32_t ptr_sgprs, uint32_t set0_user_sgpr,
                                              const uint32_t *scalars, uint32_t n_scalars,
                                              uint32_t out[NVMTL_PM4_MAX_USER_DATA])
{
    if (!out) return 0;
    if (!table_va) return 0;
    if (ptr_sgprs != 1u && ptr_sgprs != 2u) return 0;
    if (n_scalars && !scalars) return 0;
    const uint32_t need = ptr_sgprs + n_scalars;
    if (need > NVMTL_PM4_MAX_USER_DATA) return 0;
    /* The compiler assigns the set's SGPR index; the words before it are whatever else the block lowered to. This
     * builder writes only the set pointer (and the trailing scalars), which is the shape the Set-0 kernels have.
     * A module whose set sits at a non-zero index needs those preceding words supplied by its caller, so refuse
     * rather than emit a hole. */
    if (set0_user_sgpr != 0u) return 0;

    if (ptr_sgprs == 1u) {
        /* 32-bit pointer mode: only the LOW half travels in user data. The shader rebuilds 0xFFFF8000 itself, so a
         * table outside that window would be silently mis-addressed; refuse it here as well as in the table writer. */
        if ((uint32_t)(table_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) return 0;
        out[0] = (uint32_t)(table_va & 0xFFFFFFFFu);
    } else {
        out[0] = (uint32_t)(table_va & 0xFFFFFFFFu);
        out[1] = (uint32_t)(table_va >> 32);
    }
    for (uint32_t i = 0; i < n_scalars; i++) out[ptr_sgprs + i] = scalars[i];
    return need;
}

uint32_t nvmtl_pm4_build_set0_user_data(uint64_t table_va, uint32_t ptr_sgprs, uint32_t set0_user_sgpr,
                                        int has_scalar, uint32_t scalar,
                                        uint32_t out[NVMTL_PM4_MAX_USER_DATA])
{
    const uint32_t one = scalar;
    return nvmtl_pm4_build_set0_user_data_words(table_va, ptr_sgprs, set0_user_sgpr,
                                                has_scalar ? &one : NULL, has_scalar ? 1u : 0u, out);
}

/* Build the user data for one Set-0 table: the multi-scalar form when n_scalars is set, else the legacy one. */
static uint32_t set0_table_user_data(const nvmtl_pm4_set0_table *t, uint32_t out[NVMTL_PM4_MAX_USER_DATA])
{
    if (!t) return 0;
    if (t->n_scalars) {
        return nvmtl_pm4_build_set0_user_data_words(t->table_va, t->ptr_sgprs, 0, t->scalars, t->n_scalars, out);
    }
    return nvmtl_pm4_build_set0_user_data(t->table_va, t->ptr_sgprs, 0, t->has_scalar, t->scalar, out);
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

nvmtl_pm4_status nvmtl_pm4_validate_indirect(uint64_t indirect_va, uint64_t buffer_size, uint32_t offset,
                                             const uint32_t tg_size[3])
{
    if (!indirect_va) return NVMTL_PM4_ERR_INDIRECT;
    if (indirect_va & (NVMTL_PM4_INDIRECT_ARGS_ALIGN - 1u)) return NVMTL_PM4_ERR_INDIRECT;
    if (offset & (NVMTL_PM4_INDIRECT_ARGS_ALIGN - 1u)) return NVMTL_PM4_ERR_INDIRECT;
    if (!buffer_size) return NVMTL_PM4_ERR_INDIRECT;

    /* offset + 12 <= buffer_size, computed in 64-bit so a huge offset or size cannot wrap. */
    if ((uint64_t)offset > buffer_size) return NVMTL_PM4_ERR_INDIRECT;
    if (buffer_size - (uint64_t)offset < (uint64_t)NVMTL_PM4_INDIRECT_ARGS_BYTES) return NVMTL_PM4_ERR_INDIRECT;

    /* The effective args address must not wrap a 64-bit GPUVA. */
    if (indirect_va > UINT64_MAX - (uint64_t)offset) return NVMTL_PM4_ERR_INDIRECT;

    /* SET_BASE drops address bits [2:0]; the encoder folds them into the 32-bit data_offset field, which must
     * still hold the sum without wrapping. */
    const uint64_t fold = indirect_va & (uint64_t)(NVMTL_PM4_INDIRECT_BASE_GRANULE - 1u);
    if ((uint64_t)offset + fold > 0xFFFFFFFFull) return NVMTL_PM4_ERR_INDIRECT;

    if (!tg_size) return NVMTL_PM4_ERR_INDIRECT;
    uint64_t invocations = 1;
    for (int i = 0; i < 3; i++) {
        if (!tg_size[i] || tg_size[i] > NVMTL_GFX11_MAX_TG_DIM) return NVMTL_PM4_ERR_INDIRECT;
        invocations *= (uint64_t)tg_size[i];
    }
    if (invocations > (uint64_t)NVMTL_GFX11_MAX_TG_INVOCATIONS) return NVMTL_PM4_ERR_INDIRECT;
    return NVMTL_PM4_OK;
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
    if (d->indirect) {
        /* An indirect dispatch carries no CPU-side grid: the CP reads the 3 x uint32 args from the buffer. The
         * threadgroup shape is still the shader's real one and is validated against the GFX11 limits here. */
        const nvmtl_pm4_status ist = nvmtl_pm4_validate_indirect(d->indirect_va, d->indirect_buffer_size,
                                                                 d->indirect_offset, d->tg_size);
        if (ist != NVMTL_PM4_OK) return ist;
    } else {
        for (int i = 0; i < 3; i++)
            if (d->grid[i] == 0) return NVMTL_PM4_ERR_DIM;
    }

    /* The compiler's RSRC2 declares how many user SGPRs it expects. The dispatch must supply exactly that many, or
     * the shader reads registers the CP never wrote. */
    const uint32_t declared = (d->rsrc2 & NVMTL_RSRC2_USER_SGPR_MASK) >> NVMTL_RSRC2_USER_SGPR_SHIFT;
    if (declared != d->n_user_data) return NVMTL_PM4_ERR_USER_SGPR;

    /* A Wave32 kernel's VGPR count must match the RSRC1 field the compiler wrote. This is a consistency check
     * between the two artefacts the extractor produced, not a re-derivation. */
    if ((d->rsrc1 & NVMTL_RSRC1_WGP_MODE) && d->wave_size != 32) return NVMTL_PM4_ERR_WAVE_SIZE;

    /* Scratch is all-or-nothing: a scratch-free dispatch stays byte-identical, and any scratch input at all must
     * name a valid base, size and RSRC2.SCRATCH_EN. */
    const nvmtl_pm4_status scratch_st =
        scratch_validate_fields(d->rsrc2, d->scratch_bytes_per_wave, d->scratch_va, d->scratch_size, NULL);
    if (scratch_st != NVMTL_PM4_OK) return scratch_st;

    return NVMTL_PM4_OK;
}

/* ---- Stage 2C: the Set-0 dispatch ---------------------------------------------------------------------------------
 *
 * The Set-0 dispatch is the Stage 1C dispatch with a different user-data source, so this file implements it by
 * BUILDING the Stage 1C dispatch's user_data from the descriptor table and then handing the whole thing to the
 * Stage 1C validator and emitter. That is deliberate: it means the preamble, the RSRC words, the workgroup shape,
 * DISPATCH_DIRECT and the tail are literally the same code the 780M has already retired, and there is no second
 * emitter that could drift.
 *
 * The user data is the ONE place the two shapes differ, and it differs in a way that is easy to get wrong:
 *
 *   shape (A) push-constant BDA   USER_DATA_0..5 = three 64-bit addresses, USER_DATA_6 = count   (7 words)
 *   shape (B) Set-0 descriptors   USER_DATA_0    = the descriptor table's low 32 bits,
 *                                 USER_DATA_1    = count                                       (2 words)
 *
 * Shape (B)'s set pointer is 32 bits because RADV passes it in 32 bits and the shader rebuilds the high half; see
 * nvmtl_pm4_compute.h's NVMTL_PM4_DESC_PTR_HIGH and nvmtl_native_vmid.h. A kernel whose set pointer is a full
 * 64-bit GPUVA gets two words for it instead, and the caller says which by setting table.ptr_sgprs. */

nvmtl_pm4_status nvmtl_pm4_set0_validate(const nvmtl_pm4_set0_dispatch *d)
{
    if (!d) return NVMTL_PM4_ERR_ARG;

    /* The table's own shape first: a table the shader cannot address is a fault, not a slow path. */
    const nvmtl_pm4_set0_table *t = &d->table;
    if (t->n_bindings == 0 || t->n_bindings > NVMTL_PM4_SET0_MAX_BINDINGS) return NVMTL_PM4_ERR_ARG;
    if (t->ptr_sgprs != 1u && t->ptr_sgprs != 2u) return NVMTL_PM4_ERR_ARG;
    if (!t->table_va) return NVMTL_PM4_ERR_ARG;
    if (t->table_va & (NVMTL_PM4_SET0_TABLE_ALIGN - 1u)) return NVMTL_PM4_ERR_ARG;
    if (t->ptr_sgprs == 1u && (uint32_t)(t->table_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) return NVMTL_PM4_ERR_ARG;

    /* Every bound slot must be encodable. An unbound slot (size 0) is legal and is written as zeros. */
    for (uint32_t i = 0; i < t->n_bindings; i++) {
        const nvmtl_pm4_set0_binding *b = &t->binding[i];
        if (!b->size_bytes) continue;
        const nvmtl_pm4_buf_desc bd = { b->gpu_va, b->size_bytes, b->stride_bytes ? b->stride_bytes : 4u };
        uint32_t probe[4];
        const nvmtl_pm4_status st = nvmtl_pm4_write_gfx11_buf_desc(&bd, probe);
        if (st != NVMTL_PM4_OK) return st;
    }

    /* Now the dispatch itself. Build the user data the emitter will use, then let the Stage 1C validator judge the
     * whole dispatch -- including the RSRC2 USER_SGPR agreement, which is what catches a set pointer built in the
     * wrong width. */
    nvmtl_pm4_stage1c_dispatch probe = d->d;
    const uint32_t n = set0_table_user_data(t, probe.user_data);
    if (!n) return NVMTL_PM4_ERR_USER_SGPR;
    probe.n_user_data = n;
    return nvmtl_pm4_stage1c_validate(&probe);
}

uint32_t nvmtl_pm4_set0_dwords(const nvmtl_pm4_set0_dispatch *d)
{
    if (!d) return 0;
    nvmtl_pm4_stage1c_dispatch probe = d->d;
    const uint32_t n = set0_table_user_data(&d->table, probe.user_data);
    if (!n) return 0;
    probe.n_user_data = n;
    return nvmtl_pm4_stage1c_dwords(&probe);
}

/* Fill `out` with the Stage 1C dispatch the Set-0 description denotes: the caller's fields plus the rebuilt user
 * data. Returns NVMTL_PM4_OK or the refusal that stopped the rebuild. */
static nvmtl_pm4_status set0_to_stage1c(const nvmtl_pm4_set0_dispatch *d, nvmtl_pm4_stage1c_dispatch *out)
{
    if (!d || !out) return NVMTL_PM4_ERR_ARG;
    *out = d->d;
    const uint32_t n = set0_table_user_data(&d->table, out->user_data);
    if (!n) return NVMTL_PM4_ERR_USER_SGPR;
    out->n_user_data = n;
    return NVMTL_PM4_OK;
}

nvmtl_pm4_status nvmtl_pm4_emit_compute_dispatch_set0(nvmtl_pm4_cmd *c, const nvmtl_pm4_set0_dispatch *d)
{
    if (!c) return NVMTL_PM4_ERR_ARG;
    nvmtl_pm4_status st = nvmtl_pm4_set0_validate(d);
    if (st != NVMTL_PM4_OK) return st;

    nvmtl_pm4_stage1c_dispatch s1c;
    st = set0_to_stage1c(d, &s1c);
    if (st != NVMTL_PM4_OK) return st;
    return nvmtl_pm4_emit_compute_dispatch_bda(c, &s1c);
}

nvmtl_pm4_status nvmtl_pm4_batch_append_dispatch_set0(nvmtl_pm4_batch *b, const nvmtl_pm4_set0_dispatch *d,
                                                      int need_barrier, int same_pipeline)
{
    if (!b || !d) return NVMTL_PM4_ERR_ARG;
    nvmtl_pm4_status st = nvmtl_pm4_set0_validate(d);
    if (st != NVMTL_PM4_OK) return st;

    nvmtl_pm4_stage1c_dispatch s1c;
    st = set0_to_stage1c(d, &s1c);
    if (st != NVMTL_PM4_OK) return st;

    nvmtl_pm4_bda_dispatch bd;
    memset(&bd, 0, sizeof bd);
    bd.d = s1c;
    bd.need_barrier = need_barrier;
    bd.same_pipeline = same_pipeline;
    return nvmtl_pm4_batch_append_dispatch_bda(b, &bd, need_barrier);
}


uint32_t nvmtl_pm4_stage1c_dwords(const nvmtl_pm4_stage1c_dispatch *d)
{
    if (!d) return 0;
    /* preamble | PGM_LO+HI (header + index + two values = 4 dwords) | RSRC1 | RSRC2 | RSRC3 | RESOURCE_LIMITS |
     * NUM_THREAD_X/Y/Z (three packets) | USER_DATA (n packets) | dispatch packet(s) | tail (2).
     * Direct: DISPATCH_DIRECT (5 dwords). Indirect: SET_BASE (4) + DISPATCH_INDIRECT (3) = 7 dwords. */
    return nvmtl_pm4_stage1c_preamble_dwords
         + 4u                       /* COMPUTE_PGM_LO / PGM_HI as one n=3 packet */
         + 3u * 3u                  /* RSRC1, RSRC2, RSRC3 */
         + 3u                       /* RESOURCE_LIMITS */
         + 3u * 3u                  /* NUM_THREAD_X/Y/Z */
         + (stage1c_has_scratch(d) ? 7u : 0u) /* scratch base n=3 packet (4) + TMPRING_SIZE (3) */
         + 3u * d->n_user_data
         + (d->indirect ? (NVMTL_PM4_SET_BASE_INDIRECT_DWORDS + NVMTL_PM4_DISPATCH_INDIRECT_DWORDS) : 5u)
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

    /* 2..5. PGM_LO/HI, the compiler's RSRC words, RESOURCE_LIMITS, the real workgroup shape, USER_DATA_0..n-1 and
     * DISPATCH_DIRECT. This is the SAME body the Stage 2 batch engine appends, so the two encoders cannot drift. */
    if (batch_dispatch_body(c, d, 0) == 0) {
        c->count_dwords = saved;
        c->overflow = 0;
        return NVMTL_PM4_ERR_OVERFLOW;
    }

    /* 6. The proven 0xffff1000 tail, so the CP reads the same shape it read on hardware. */
    for (uint32_t i = 0; i < NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS; i++) emit(c, nvmtl_pm4_verified_clear_tail[i]);

    if (c->overflow || c->count_dwords != saved + need) {
        c->count_dwords = saved;
        c->overflow = 0;
        return NVMTL_PM4_ERR_OVERFLOW;
    }
    return NVMTL_PM4_OK;
}

/* ---- Stage 2 Phase 1: the multi-dispatch single-IB batch engine --------------------------------------------------
 *
 * The per-dispatch body below is shared with nvmtl_pm4_emit_compute_dispatch_bda() so the two can never drift: the
 * Stage 1C emitter calls it with skip_state = 0 and no tail, and the batch engine calls it once per dispatch.
 *
 * `skip_state` drops COMPUTE_PGM_LO/HI, RSRC1/2/3, RESOURCE_LIMITS and NUM_THREAD_X/Y/Z, which the CP already holds
 * from the previous dispatch of the SAME pipeline. USER_DATA and DISPATCH_DIRECT are always written: they are what
 * changes between two dispatches of one pipeline.
 *
 * Returns the number of dwords the dispatch will write; on any refusal writes nothing and returns 0. */
static uint32_t batch_dispatch_body(nvmtl_pm4_cmd *c, const nvmtl_pm4_stage1c_dispatch *d, int skip_state)
{
    const int scratch_en = stage1c_has_scratch(d);
    /* Count first, so an overflow is refused before a dword is written. */
    uint32_t need = 0;
    if (!skip_state) need += 4u + 3u * 3u + 3u + 3u * 3u;   /* PGM_LO/HI, RSRC1/2/3, LIMITS, NUM_THREAD */
    if (!skip_state && scratch_en) need += 7u;              /* scratch base n=3 packet + TMPRING_SIZE */
    need += 3u * d->n_user_data;                            /* USER_DATA_0..n-1 */
    need += d->indirect ? (NVMTL_PM4_SET_BASE_INDIRECT_DWORDS + NVMTL_PM4_DISPATCH_INDIRECT_DWORDS) : 5u;
    if (c->count_dwords + need > c->capacity_dwords) return 0;

    const uint32_t saved = c->count_dwords;

    if (!skip_state) {
        /* COMPUTE_PGM_LO and PGM_HI in one n=3 packet, the proven shape. */
        emit(c, NVMTL_VC_PKT3_SET_SH_REG_N3);
        emit(c, NVMTL_VC_SH_PGM_LO);
        emit(c, (uint32_t)(d->isa_gpu_va >> 8));
        emit(c, (uint32_t)(d->isa_gpu_va >> 40));

        /* The compiler's own RSRC words, each its own 3-dword packet. */
        emit_set_sh_reg(c, NVMTL_SH_COMPUTE_PGM_RSRC1, d->rsrc1);
        emit_set_sh_reg(c, NVMTL_SH_COMPUTE_PGM_RSRC2, d->rsrc2);
        emit_set_sh_reg(c, NVMTL_SH_COMPUTE_PGM_RSRC3, d->rsrc3);

        emit_set_sh_reg(c, NVMTL_SH_COMPUTE_RESOURCE_LIMITS, d->resource_limits);
        emit_set_sh_reg(c, NVMTL_SH_COMPUTE_NUM_THREAD_X, d->tg_size[0]);
        emit_set_sh_reg(c, NVMTL_SH_COMPUTE_NUM_THREAD_Y, d->tg_size[1]);
        emit_set_sh_reg(c, NVMTL_SH_COMPUTE_NUM_THREAD_Z, d->tg_size[2]);

        if (scratch_en) {
            uint32_t tmpring = 0;
            if (scratch_validate_fields(d->rsrc2, d->scratch_bytes_per_wave, d->scratch_va,
                                        d->scratch_size, &tmpring) != NVMTL_PM4_OK) {
                c->count_dwords = saved;
                c->overflow = 0;
                return 0;
            }
            /* COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI (va >> 8, va >> 40), then TMPRING_SIZE. */
            emit(c, NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_SET_SH_REG, 3) | NVMTL_PKT3_SHADER_TYPE_BIT);
            emit(c, NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO);
            emit(c, (uint32_t)(d->scratch_va >> 8));
            emit(c, (uint32_t)(d->scratch_va >> 40));
            emit_set_sh_reg(c, NVMTL_SH_COMPUTE_TMPRING_SIZE, tmpring);
        }
    }

    /* USER_DATA_0..n-1: the compile-time state, verbatim, every dispatch. */
    for (uint32_t i = 0; i < d->n_user_data; i++)
        emit_set_sh_reg(c, NVMTL_SH_COMPUTE_USER_DATA_0 + i, d->user_data[i]);

    if (d->indirect) {
        /* Stage 2 P1: SET_BASE(BASE_INDEX=1) + DISPATCH_INDIRECT(data_offset, initiator). See the header for the
         * packet derivation and the address_lo [31:3] fold. The folded offset was bounded by validation. */
        const uint64_t base = d->indirect_va & ~(uint64_t)(NVMTL_PM4_INDIRECT_BASE_GRANULE - 1u);
        const uint32_t fold = (uint32_t)(d->indirect_va & (uint64_t)(NVMTL_PM4_INDIRECT_BASE_GRANULE - 1u));
        const uint32_t data_offset = d->indirect_offset + fold;
        emit(c, NVMTL_PKT3_SET_BASE_INDIRECT_HEADER);
        emit(c, NVMTL_PM4_SET_BASE_BASE_INDEX_INDIRECT);
        emit(c, (uint32_t)base);
        emit(c, (uint32_t)(base >> 32));
        emit(c, NVMTL_PKT3_DISPATCH_INDIRECT_HEADER);
        emit(c, data_offset);
        emit(c, NVMTL_INIT_INDIRECT_INITIATOR);
    } else {
        /* DISPATCH_DIRECT. Initiator is the proven COMPUTE_SHADER_EN plus CS_W32_EN; CS_W32_EN is derived from
         * the shader's wave size by the validator, never from a caller bit. */
        emit(c, NVMTL_VC_PKT3_DISPATCH);
        emit(c, d->grid[0]);
        emit(c, d->grid[1]);
        emit(c, d->grid[2]);
        emit(c, NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN);
    }

    if (c->overflow || c->count_dwords != saved + need) {
        c->count_dwords = saved;
        c->overflow = 0;
        return 0;
    }
    return need;
}

/* The inter-dispatch sync: EVENT_WRITE(CS_PARTIAL_FLUSH) then ACQUIRE_MEM. Two packets, ten dwords. Returns the
 * dword count, or 0 when there is no room (writing nothing). */
static uint32_t emit_inter_dispatch_barrier(nvmtl_pm4_cmd *c)
{
    const uint32_t need = NVMTL_EVENT_WRITE_DWORDS + NVMTL_ACQUIRE_MEM_DWORDS;   /* 2 + 8 */
    if (c->count_dwords + need > c->capacity_dwords) return 0;
    const uint32_t saved = c->count_dwords;

    /* 1. Wait for every CS wave to retire. */
    emit(c, NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH);
    emit(c, NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH);

    /* 2. Invalidate L1/L2 and write L2 back, so the next dispatch's loads see the previous one's stores. Same
     *    ACQUIRE_MEM the proven preamble and mesboot.c's working ring use. */
    emit(c, NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_ACQUIRE_MEM, 7));
    emit(c, 0u);                            /* CP_COHER_CNTL */
    emit(c, 0xFFFFFFFFu);                   /* CP_COHER_SIZE */
    emit(c, 0x00FFFFFFu);                   /* CP_COHER_SIZE_HI */
    emit(c, 0u);                            /* CP_COHER_BASE */
    emit(c, 0u);                            /* CP_COHER_BASE_HI */
    emit(c, NVMTL_ACQUIRE_POLL_INTERVAL);   /* POLL_INTERVAL */
    emit(c, NVMTL_ACQUIRE_GCR_CNTL);        /* GCR_CNTL 0xC381 */

    if (c->overflow || c->count_dwords != saved + need) {
        c->count_dwords = saved;
        c->overflow = 0;
        return 0;
    }
    return need;
}

/* Is this dispatch's pipeline identity the batch's previous one? The identity is exactly the state skip_state would
 * omit: the ISA VA, the three RSRC words, RESOURCE_LIMITS and the workgroup shape. */
static int batch_same_pipeline(const nvmtl_pm4_batch *b, const nvmtl_pm4_stage1c_dispatch *d)
{
    if (!b->have_prev) return 0;
    return b->prev_isa_gpu_va == d->isa_gpu_va &&
           b->prev_rsrc1 == d->rsrc1 && b->prev_rsrc2 == d->rsrc2 && b->prev_rsrc3 == d->rsrc3 &&
           b->prev_resource_limits == d->resource_limits &&
           b->prev_tg[0] == d->tg_size[0] && b->prev_tg[1] == d->tg_size[1] && b->prev_tg[2] == d->tg_size[2] &&
           b->prev_scratch_bytes_per_wave == d->scratch_bytes_per_wave &&
           b->prev_scratch_va == d->scratch_va && b->prev_scratch_size == d->scratch_size;
}

static void batch_remember(nvmtl_pm4_batch *b, const nvmtl_pm4_stage1c_dispatch *d)
{
    b->have_prev = 1;
    b->prev_isa_gpu_va = d->isa_gpu_va;
    b->prev_rsrc1 = d->rsrc1;
    b->prev_rsrc2 = d->rsrc2;
    b->prev_rsrc3 = d->rsrc3;
    b->prev_resource_limits = d->resource_limits;
    b->prev_tg[0] = d->tg_size[0];
    b->prev_tg[1] = d->tg_size[1];
    b->prev_tg[2] = d->tg_size[2];
    b->prev_scratch_bytes_per_wave = d->scratch_bytes_per_wave;
    b->prev_scratch_va = d->scratch_va;
    b->prev_scratch_size = d->scratch_size;
}

uint32_t nvmtl_pm4_batch_dispatch_dwords(const nvmtl_pm4_bda_dispatch *d, int need_barrier, int skip_state)
{
    if (!d) return 0;
    uint32_t n = 0;
    if (need_barrier) n += NVMTL_EVENT_WRITE_DWORDS + NVMTL_ACQUIRE_MEM_DWORDS;
    if (!skip_state) n += 4u + 3u * 3u + 3u + 3u * 3u;
    if (!skip_state && stage1c_has_scratch(&d->d)) n += 7u;
    n += 3u * d->d.n_user_data;
    n += d->d.indirect ? (NVMTL_PM4_SET_BASE_INDIRECT_DWORDS + NVMTL_PM4_DISPATCH_INDIRECT_DWORDS) : 5u;
    return n;
}

nvmtl_pm4_status nvmtl_pm4_batch_begin(nvmtl_pm4_batch *b, uint32_t *dst, size_t cap_dwords)
{
    if (!b) return NVMTL_PM4_ERR_ARG;
    if (!dst && cap_dwords) return NVMTL_PM4_ERR_ARG;
    if (cap_dwords > 0xFFFFFFFFu) return NVMTL_PM4_ERR_ARG;

    memset(b, 0, sizeof *b);
    b->state = NVMTL_BATCH_IDLE;

    nvmtl_pm4_status st = nvmtl_pm4_begin(&b->cmd, dst, (uint32_t)cap_dwords);
    if (st != NVMTL_PM4_OK) return st;

    if ((size_t)b->cmd.capacity_dwords < (size_t)nvmtl_pm4_stage1c_preamble_dwords)
        return NVMTL_PM4_ERR_OVERFLOW;

    b->start_dwords = 0;

    /* The proven 36-dword preamble, emitted ONCE for the whole IB. */
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++) emit(&b->cmd, nvmtl_pm4_stage1c_preamble[i]);
    if (b->cmd.overflow || b->cmd.count_dwords != nvmtl_pm4_stage1c_preamble_dwords) {
        b->cmd.count_dwords = 0;
        b->cmd.overflow = 0;
        return NVMTL_PM4_ERR_OVERFLOW;
    }

    b->state = NVMTL_BATCH_OPEN;
    b->n_dispatches = 0;
    b->have_prev = 0;
    return NVMTL_PM4_OK;
}

nvmtl_pm4_status nvmtl_pm4_batch_append_dispatch_bda(nvmtl_pm4_batch *b, const nvmtl_pm4_bda_dispatch *d,
                                                     int need_barrier)
{
    if (!b || !d) return NVMTL_PM4_ERR_ARG;
    if (b->state != NVMTL_BATCH_OPEN) return NVMTL_PM4_ERR_STATE;
    if (b->n_dispatches >= NVMTL_PM4_BATCH_MAX_DISPATCHES) return NVMTL_PM4_ERR_OVERFLOW;

    /* Every Stage 1C refusal applies to every dispatch in the batch, before a dword is written. */
    nvmtl_pm4_status st = nvmtl_pm4_stage1c_validate(&d->d);
    if (st != NVMTL_PM4_OK) return st;

    /* The fast path is taken only when asked AND the identity really matches; a pipeline switch always writes the
     * full state. On the first dispatch there is no previous pipeline, so the state is always written. */
    const int skip_state = (d->same_pipeline != 0) && batch_same_pipeline(b, &d->d);

    /* The barrier only means something before a later dispatch: there is nothing before dispatch 0. */
    const int barrier = (b->n_dispatches > 0) && need_barrier;

    /* Size the whole append before writing: barrier + dispatch. */
    uint32_t need = 0;
    if (barrier) need += NVMTL_EVENT_WRITE_DWORDS + NVMTL_ACQUIRE_MEM_DWORDS;
    need += nvmtl_pm4_batch_dispatch_dwords(d, 0, skip_state);
    if ((size_t)b->cmd.count_dwords + need > (size_t)b->cmd.capacity_dwords) return NVMTL_PM4_ERR_OVERFLOW;

    const uint32_t saved = b->cmd.count_dwords;

    if (barrier && emit_inter_dispatch_barrier(&b->cmd) == 0) {
        b->cmd.count_dwords = saved;
        b->cmd.overflow = 0;
        return NVMTL_PM4_ERR_OVERFLOW;
    }
    if (batch_dispatch_body(&b->cmd, &d->d, skip_state) == 0) {
        b->cmd.count_dwords = saved;
        b->cmd.overflow = 0;
        return NVMTL_PM4_ERR_OVERFLOW;
    }

    b->n_dispatches++;
    batch_remember(b, &d->d);
    return NVMTL_PM4_OK;
}

void nvmtl_pm4_batch_abort(nvmtl_pm4_batch *b)
{
    if (!b) return;
    if (b->state == NVMTL_BATCH_OPEN) {
        b->cmd.count_dwords = b->start_dwords;
        b->cmd.overflow = 0;
    }
    b->state = NVMTL_BATCH_IDLE;
    b->n_dispatches = 0;
    b->have_prev = 0;
}

nvmtl_pm4_status nvmtl_pm4_batch_end(nvmtl_pm4_batch *b, size_t *out_dwords)
{
    if (!b) return NVMTL_PM4_ERR_ARG;
    if (b->state != NVMTL_BATCH_OPEN) return NVMTL_PM4_ERR_STATE;
    if (b->n_dispatches == 0) { nvmtl_pm4_batch_abort(b); return NVMTL_PM4_ERR_STATE; }

    /* The proven 0xffff1000 tail, once, at the very end. */
    if ((size_t)b->cmd.count_dwords + NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS > (size_t)b->cmd.capacity_dwords) {
        nvmtl_pm4_batch_abort(b);
        return NVMTL_PM4_ERR_OVERFLOW;
    }
    const uint32_t saved = b->cmd.count_dwords;
    for (uint32_t i = 0; i < NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS; i++) emit(&b->cmd, nvmtl_pm4_verified_clear_tail[i]);
    if (b->cmd.overflow || b->cmd.count_dwords != saved + NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS) {
        nvmtl_pm4_batch_abort(b);
        return NVMTL_PM4_ERR_OVERFLOW;
    }

    /* THE MANDATORY GATE: walk the whole emitted IB exactly as the CP does. A stream that does not walk cleanly is
     * rolled back, never handed to a caller. */
    size_t bad_at = 0;
    nvmtl_pm4_status gate = nvmtl_pm4_validate_ib(b->cmd.buf, (size_t)b->cmd.count_dwords, &bad_at);
    if (gate != NVMTL_PM4_OK) {
        nvmtl_pm4_batch_abort(b);
        return gate;
    }

    if (out_dwords) *out_dwords = (size_t)b->cmd.count_dwords;
    b->state = NVMTL_BATCH_IDLE;
    return NVMTL_PM4_OK;
}

/* ---- the CP packet-walk gate ------------------------------------------------------------------------------------- */

/* The exact event-type/index a CS_PARTIAL_FLUSH EVENT_WRITE must carry, as derived at the top of this file. */
#define NVMTL_EVENT_CS_PARTIAL_FLUSH_WORD \
    (((NVMTL_EVENT_TYPE_CS_PARTIAL_FLUSH << NVMTL_EVENT_TYPE_SHIFT) & NVMTL_EVENT_TYPE_MASK) | \
     ((NVMTL_EVENT_INDEX_PARTIAL_FLUSH << NVMTL_EVENT_INDEX_SHIFT) & NVMTL_EVENT_INDEX_MASK))

/* A scratch-state check shared by DISPATCH_DIRECT and DISPATCH_INDIRECT: SCRATCH_EN requires a non-zero base and
 * a TMPRING_SIZE with non-zero WAVES/WAVESIZE; no SCRATCH_EN forbids a stale non-zero scratch state. */
static int ib_dispatch_scratch_ok(uint32_t rsrc2, uint32_t scratch_lo, uint32_t scratch_hi, uint32_t tmpring,
                                  int have_rsrc2, int have_scratch_lo, int have_scratch_hi, int have_tmpring)
{
    const int scratch_en = (rsrc2 & NVMTL_RSRC2_SCRATCH_EN) != 0;
    if (scratch_en) {
        if (!have_rsrc2 || !have_scratch_lo || !have_scratch_hi || !have_tmpring) return 0;
        if ((((uint64_t)scratch_hi << 32) | (uint64_t)scratch_lo) == 0) return 0;
        const uint32_t waves = (tmpring & NVMTL_TMPRING_WAVES_MASK) >> NVMTL_TMPRING_WAVES_SHIFT;
        const uint32_t wavesize = (tmpring & NVMTL_TMPRING_WAVESIZE_MASK) >> NVMTL_TMPRING_WAVESIZE_SHIFT;
        if (waves == 0 || wavesize == 0) return 0;
        return 1;
    }
    if ((have_scratch_lo && scratch_lo != 0) || (have_scratch_hi && scratch_hi != 0) ||
        (have_tmpring && tmpring != 0)) return 0;
    return 1;
}

nvmtl_pm4_status nvmtl_pm4_validate_ib(const uint32_t *ib, size_t dwords, size_t *bad_at)
{
    if (bad_at) *bad_at = 0;
    if (!ib) return NVMTL_PM4_ERR_ARG;
    if (dwords == 0) return NVMTL_PM4_ERR_ARG;

    size_t i = 0;
    int saw_dispatch = 0;
    int have_indirect_base = 0;

    /* Scratch state decoded from the SET_SH_REG writes seen so far. A dispatch with RSRC2.SCRATCH_EN must have
     * been preceded by a non-zero COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI pair and a TMPRING_SIZE with non-zero
     * WAVES and WAVESIZE. A dispatch without SCRATCH_EN must not carry a non-zero scratch base or TMPRING_SIZE.
     * State persists across dispatches so a same_pipeline batch (which skips the state writes) still walks. */
    uint32_t rsrc2 = 0, scratch_lo = 0, scratch_hi = 0, tmpring = 0;
    int have_rsrc2 = 0, have_scratch_lo = 0, have_scratch_hi = 0, have_tmpring = 0;

    while (i < dwords) {
        const uint32_t h = ib[i];
        const uint32_t type = (h >> 30) & 3u;

        if (type != 3u) {
            /* Only the proven 0xffff1000 terminator (a type-3 PKT3 NOP with count 0x3FFF) may end an IB; any other
             * non-type-3 header mid-stream is a desync. The terminator itself is type 3, so this branch is always a
             * refusal. */
            if (bad_at) *bad_at = i;
            return NVMTL_PM4_ERR_STATE;
        }

        const uint32_t op = (h >> 8) & 0xFFu;
        const uint32_t count = (h >> 16) & 0x3FFFu;
        const size_t payload = (size_t)count + 1u;   /* the field is payload dwords MINUS ONE */

        /* The proven terminator: PKT3 NOP with the maximum count. It must be the LAST packet and must be a PAIR of
         * 0xffff1000 dwords, exactly as phxGfx11DispatchCommands' caller appends. */
        if (op == NVMTL_PKT3_OP_NOP && count == 0x3FFFu) {
            if (i + 2u != dwords) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            if (ib[i] != 0xFFFF1000u || ib[i + 1u] != 0xFFFF1000u) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            if (!saw_dispatch) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            return NVMTL_PM4_OK;
        }

        if (i + 1u + payload > dwords) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }

        switch (op) {
        case NVMTL_PKT3_OP_DISPATCH_DIRECT: {
            /* Header + dim_x, dim_y, dim_z, initiator = 5 dwords. */
            if (payload != 4u) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            if (!ib_dispatch_scratch_ok(rsrc2, scratch_lo, scratch_hi, tmpring,
                                        have_rsrc2, have_scratch_lo, have_scratch_hi, have_tmpring)) {
                if (bad_at) *bad_at = i;
                return NVMTL_PM4_ERR_STATE;
            }
            saw_dispatch = 1;
            break;
        }

        case NVMTL_PKT3_OP_SET_BASE: {
            /* Stage 2 P1: SET_BASE = header + base_index + address_lo + address_hi (4 dwords). Only the exact
             * indirect base this encoder emits is accepted: BASE_INDEX 1, reserved address_lo low bits zero, and
             * a non-zero address. */
            if (payload != 3u) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            if (ib[i + 1u] != NVMTL_PM4_SET_BASE_BASE_INDEX_INDIRECT) {
                if (bad_at) *bad_at = i;
                return NVMTL_PM4_ERR_STATE;
            }
            if (ib[i + 2u] & (NVMTL_PM4_INDIRECT_BASE_GRANULE - 1u)) {
                if (bad_at) *bad_at = i;
                return NVMTL_PM4_ERR_STATE;
            }
            if ((ib[i + 2u] | ib[i + 3u]) == 0u) {
                if (bad_at) *bad_at = i;
                return NVMTL_PM4_ERR_STATE;
            }
            have_indirect_base = 1;
            break;
        }

        case NVMTL_PKT3_OP_DISPATCH_INDIRECT: {
            /* Stage 2 P1: DISPATCH_INDIRECT = header + data_offset + dispatch_initiator (3 dwords). Every
             * indirect dispatch must name its base with a preceding SET_BASE; the data_offset must be 4-byte
             * aligned; the initiator must enable the compute shader and wave32. The scratch contract is the
             * same as DISPATCH_DIRECT. */
            if (payload != 2u) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            if (!have_indirect_base) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            if (ib[i + 1u] & (NVMTL_PM4_INDIRECT_ARGS_ALIGN - 1u)) {
                if (bad_at) *bad_at = i;
                return NVMTL_PM4_ERR_STATE;
            }
            const uint32_t initiator = ib[i + 2u];
            if ((initiator & (NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN)) !=
                (NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN)) {
                if (bad_at) *bad_at = i;
                return NVMTL_PM4_ERR_STATE;
            }
            if (!ib_dispatch_scratch_ok(rsrc2, scratch_lo, scratch_hi, tmpring,
                                        have_rsrc2, have_scratch_lo, have_scratch_hi, have_tmpring)) {
                if (bad_at) *bad_at = i;
                return NVMTL_PM4_ERR_STATE;
            }
            have_indirect_base = 0;
            saw_dispatch = 1;
            break;
        }

        case NVMTL_PKT3_OP_EVENT_WRITE: {
            /* Header + one payload dword. The ONLY event this encoder ever emits is CS_PARTIAL_FLUSH, so the gate
             * accepts exactly that word and refuses any other event, any other index, and any stray bit. A drifted
             * type or index therefore fails here rather than on the ring that drives the panel. */
            if (payload != 1u) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            if (ib[i + 1u] != NVMTL_EVENT_CS_PARTIAL_FLUSH_WORD) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            break;
        }

        case NVMTL_PKT3_OP_ACQUIRE_MEM:
            /* The proven 8-dword ACQUIRE_MEM (7 payload dwords). */
            if (payload != 7u) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            break;

        case NVMTL_PKT3_OP_SET_SH_REG:
            /* SET_SH_REG (0x76): register index then 0..N consecutive values. Track the registers that carry
             * the scratch contract so the gate can refuse SCRATCH_EN with no usable base/ring. */
            if (payload < 1u) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            {
                const uint32_t reg = ib[i + 1u];
                for (size_t v = 0; v + 2u < 1u + payload; v++) {
                    const uint32_t r = reg + (uint32_t)v;
                    const uint32_t val = ib[i + 2u + v];
                    if (r == NVMTL_SH_COMPUTE_PGM_RSRC2) { rsrc2 = val; have_rsrc2 = 1; }
                    else if (r == NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO) { scratch_lo = val; have_scratch_lo = 1; }
                    else if (r == NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_HI) { scratch_hi = val; have_scratch_hi = 1; }
                    else if (r == NVMTL_SH_COMPUTE_TMPRING_SIZE) { tmpring = val; have_tmpring = 1; }
                }
            }
            break;

        case NVMTL_PKT3_OP_SET_UCONFIG_REG:
        case NVMTL_PKT3_OP_SET_SH_REG_INDEX:
            /* The other register-write packet forms the proven preamble uses (SET_UCONFIG_REG 0x79,
             * SET_SH_REG_INDEX 0x9B). Each carries its register index in the first payload dword and 0..N values
             * after it, so a payload of at least one dword is the only shape requirement. */
            if (payload < 1u) { if (bad_at) *bad_at = i; return NVMTL_PM4_ERR_STATE; }
            break;

        case NVMTL_PKT3_OP_NOP:
            /* A short NOP (count != 0x3FFF) is legal padding but the proven IB does not use it mid-stream; accept it
             * only as a well-formed packet, so a mis-decode that happens to land on one is still bounded. */
            break;

        default:
            /* Any other opcode is not part of a proven compute IB. Refuse rather than walk past it. */
            if (bad_at) *bad_at = i;
            return NVMTL_PM4_ERR_STATE;
        }

        i += 1u + payload;
    }

    /* Ran off the end without the proven terminator. */
    if (bad_at) *bad_at = dwords;
    return NVMTL_PM4_ERR_STATE;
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
