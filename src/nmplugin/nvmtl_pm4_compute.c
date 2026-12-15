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
