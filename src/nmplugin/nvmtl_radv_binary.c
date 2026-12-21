/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_radv_binary.c - pure-C decoder for Mesa's struct radv_shader_binary_legacy.
 *
 * The layout and every refusal are the ones tools/radv_isa_extract.py documents and its --selftest exercises; this is
 * the same parser without Python, so NVMTLDriver can decode its own VkPipelineCache in-process. Offline only: no
 * Vulkan, no IOKit, no allocation, no device. See nvmtl_radv_binary.h for the provenance of every offset.
 */
#include "nvmtl_radv_binary.h"

#include <string.h>

const char *nvmtl_radv_status_name(nvmtl_radv_status s)
{
    switch (s) {
    case NVMTL_RADV_OK:              return "ok";
    case NVMTL_RADV_ERR_ARG:         return "bad argument";
    case NVMTL_RADV_ERR_TRUNCATED:   return "blob truncated";
    case NVMTL_RADV_ERR_HEADER:      return "cache header is not AMD's";
    case NVMTL_RADV_ERR_BIN_TYPE:    return "shader binary is not the legacy layout";
    case NVMTL_RADV_ERR_NO_ISA:      return "no dword run ends in s_endpgm";
    case NVMTL_RADV_ERR_ISA_LAYOUT:  return "no consistent size run locates the code section";
    case NVMTL_RADV_ERR_TERMINATOR:  return "code section does not end in s_endpgm";
    case NVMTL_RADV_ERR_NO_SHADER:   return "the cache holds no legacy shader binary";
    case NVMTL_RADV_ERR_INCONSISTENT: return "derived field contradicts the compiler's words";
    }
    return "unknown";
}

/* ---- little-endian reads ----------------------------------------------------------------------------------------- */

/* The decoder runs on the host, which is little-endian, but it reads arbitrary byte offsets, so it uses explicit
 * loads rather than casting a possibly-unaligned pointer to uint32_t* (which is UB and UBSan-flagged). */
static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t rd_u32_at(const uint8_t *blob, size_t bytes, size_t off)
{
    if (off + 4u > bytes) return 0;
    return rd_u32(blob + off);
}

static size_t align_up(size_t v, size_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

/* ---- the VkPipelineCache walk ----------------------------------------------------------------------------------- */

nvmtl_radv_status nvmtl_radv_cache_walk(const uint8_t *blob, size_t bytes,
                                        nvmtl_radv_cache_entry *out, uint32_t max_entries,
                                        uint32_t *out_count, uint32_t *declared_count)
{
    if (out_count) *out_count = 0;
    if (declared_count) *declared_count = 0;
    if (!blob) return NVMTL_RADV_ERR_ARG;
    if (bytes < NVMTL_RADV_CACHE_HEADER_SIZE + 4u) return NVMTL_RADV_ERR_TRUNCATED;

    const uint32_t header_size    = rd_u32_at(blob, bytes, 0);
    const uint32_t header_version = rd_u32_at(blob, bytes, 4);
    const uint32_t vendor         = rd_u32_at(blob, bytes, 8);

    if (header_size != NVMTL_RADV_CACHE_HEADER_SIZE) return NVMTL_RADV_ERR_HEADER;
    if (header_version != NVMTL_RADV_CACHE_HEADER_VERSION) return NVMTL_RADV_ERR_HEADER;
    if (vendor != NVMTL_RADV_CACHE_VENDOR_AMD) return NVMTL_RADV_ERR_HEADER;

    const uint32_t count = rd_u32_at(blob, bytes, 32);
    if (declared_count) *declared_count = count;

    size_t off = 36;
    uint32_t stored = 0;

    for (uint32_t index = 0; index < count; index++) {
        if (off + 12u > bytes) return NVMTL_RADV_ERR_TRUNCATED;

        const int32_t  etype     = (int32_t)rd_u32_at(blob, bytes, off);
        const uint32_t key_size  = rd_u32_at(blob, bytes, off + 4u);
        const uint32_t data_size = rd_u32_at(blob, bytes, off + 8u);

        /* A key larger than 4 KiB is not something Mesa writes; refuse it rather than walk a wild offset. */
        if (key_size > 4096u) return NVMTL_RADV_ERR_TRUNCATED;

        const size_t key_at = off + 12u;
        if (key_at + key_size > bytes) return NVMTL_RADV_ERR_TRUNCATED;

        /* The object's data is 8-byte aligned. This is the only alignment the writer applies to the payload. */
        const size_t data_at = align_up(key_at + key_size, NVMTL_RADV_BLOB_ALIGN);
        if (data_at + data_size > bytes) return NVMTL_RADV_ERR_TRUNCATED;

        if (out && stored < max_entries) {
            out[stored].type = etype;
            out[stored].key = blob + key_at;
            out[stored].key_size = key_size;
            out[stored].data = blob + data_at;
            out[stored].data_size = data_size;
            stored++;
        }

        off = data_at + data_size;
        /* The next object's header resumes on a dword boundary; the last object is not padded. */
        if (index + 1u < count) off = align_up(off, NVMTL_RADV_HEADER_ALIGN);
    }

    /* The walk is self-checking: the declared count must have consumed the blob, give or take the final object's
     * alignment slack. A drift here is what a wrong alignment rule looks like. */
    if (off > bytes || bytes - off > NVMTL_RADV_HEADER_ALIGN) return NVMTL_RADV_ERR_TRUNCATED;

    if (out_count) *out_count = stored;
    return NVMTL_RADV_OK;
}

/* ---- locating the code section ----------------------------------------------------------------------------------- */

/* Find the last dword run that ends in s_endpgm, then find the size run 0x14 bytes before its start whose exec_size
 * equals the run length. This is tools/radv_isa_extract.py's _find_isa, in C. The property that makes a run the code
 * section is that its length equals the exec_size declared just before it, AND the size words that follow are
 * self-consistent with the blob length, so a chance dword pair cannot masquerade as the header. */
static int find_isa_layout(const uint8_t *blob, size_t bytes, size_t *code_start, uint32_t *exec_size,
                           uint32_t *code_size, uint32_t *ir_size, uint32_t *disasm_size)
{
    /* The last s_endpgm in the blob. */
    size_t last = (size_t)-1;
    for (size_t p = 0; p + 4u <= bytes; p += 4u) {
        if (rd_u32(blob + p) == NVMTL_RADV_S_ENDPGM) last = p;
    }
    if (last == (size_t)-1) return 0;
    const size_t end = last + 4u;

    /* The size run is a few hundred bytes at most before the code; scan the same window the Python does. */
    size_t limit = bytes > NVMTL_RADV_SIZE_RUN_BYTES ? bytes - NVMTL_RADV_SIZE_RUN_BYTES : 0;
    if (limit > NVMTL_RADV_SIZE_SCAN_LIMIT) limit = NVMTL_RADV_SIZE_SCAN_LIMIT;

    for (size_t size_at = NVMTL_RADV_SIZE_SCAN_START; size_at + NVMTL_RADV_SIZE_RUN_BYTES <= limit; size_at += 4u) {
        const uint32_t c_size  = rd_u32_at(blob, bytes, size_at);
        const uint32_t e_size  = rd_u32_at(blob, bytes, size_at + 4u);
        const uint32_t i_size  = rd_u32_at(blob, bytes, size_at + 8u);
        const uint32_t d_size  = rd_u32_at(blob, bytes, size_at + 12u);
        const size_t   start   = size_at + NVMTL_RADV_SIZE_RUN_BYTES;

        if ((size_t)e_size != end - start) continue;
        if (c_size < e_size || c_size > e_size + 0x400u) continue;
        if (i_size > 0x200000u || d_size > 0x200000u) continue;
        if (start + (size_t)e_size + (size_t)i_size + (size_t)d_size > bytes) continue;

        *code_start = start;
        *exec_size = e_size;
        *code_size = c_size;
        *ir_size = i_size;
        *disasm_size = d_size;
        return 1;
    }
    return 0;
}

/* ---- the shader binary ------------------------------------------------------------------------------------------ */

nvmtl_radv_status nvmtl_radv_parse_shader_binary(const uint8_t *blob, size_t bytes, nvmtl_radv_shader *out)
{
    if (!blob || !out) return NVMTL_RADV_ERR_ARG;
    if (bytes < NVMTL_RADV_BINARY_MIN_BYTES) return NVMTL_RADV_ERR_TRUNCATED;

    const uint32_t btype = rd_u32_at(blob, bytes, 0);
    if (btype != NVMTL_RADV_BIN_TYPE_LEGACY) return NVMTL_RADV_ERR_BIN_TYPE;

    memset(out, 0, sizeof *out);
    out->num_sgprs        = rd_u32_at(blob, bytes, NVMTL_RADV_CFG_NUM_SGPRS);
    out->num_vgprs        = rd_u32_at(blob, bytes, NVMTL_RADV_CFG_NUM_VGPRS);
    out->num_shared_vgprs = rd_u32_at(blob, bytes, NVMTL_RADV_CFG_NUM_SHARED_VGPRS);
    out->spilled_sgprs    = rd_u32_at(blob, bytes, NVMTL_RADV_CFG_SPILLED_SGPRS);
    out->spilled_vgprs    = rd_u32_at(blob, bytes, NVMTL_RADV_CFG_SPILLED_VGPRS);
    out->lds_size         = rd_u32_at(blob, bytes, NVMTL_RADV_CFG_LDS_SIZE);
    out->scratch_bytes_per_wave = rd_u32_at(blob, bytes, NVMTL_RADV_CFG_SCRATCH_PER_WAVE);
    out->wgp_mode         = blob[NVMTL_RADV_CFG_WGP_MODE] ? 1 : 0;
    out->mem_ordered      = blob[NVMTL_RADV_CFG_MEM_ORDERED] ? 1 : 0;
    out->rsrc1            = rd_u32_at(blob, bytes, NVMTL_RADV_CFG_RSRC1);
    out->rsrc2            = rd_u32_at(blob, bytes, NVMTL_RADV_CFG_RSRC2);
    out->rsrc3            = rd_u32_at(blob, bytes, NVMTL_RADV_CFG_RSRC3);

    size_t code_start = 0;
    uint32_t exec_size = 0, code_size = 0, ir_size = 0, disasm_size = 0;
    if (!find_isa_layout(blob, bytes, &code_start, &exec_size, &code_size, &ir_size, &disasm_size))
        return NVMTL_RADV_ERR_ISA_LAYOUT;

    /* Belt and braces: the located region must end in s_endpgm. */
    if (exec_size < 4u || code_start + exec_size > bytes) return NVMTL_RADV_ERR_ISA_LAYOUT;
    if (rd_u32(blob + code_start + exec_size - 4u) != NVMTL_RADV_S_ENDPGM) return NVMTL_RADV_ERR_TERMINATOR;

    out->isa = blob + code_start;
    out->isa_bytes = exec_size;
    out->code_size = code_size;
    out->ir_size = ir_size;
    out->disasm_size = disasm_size;
    out->binary = blob;
    /* Only the header region before the code section belongs to radv_shader_info; a blob whose code starts before
     * the userdata-location offsets (a synthetic fixture) has no readable table and decodes as "unknown". */
    out->binary_bytes = (uint32_t)(code_start > 0xFFFFFFFFu ? 0xFFFFFFFFu : code_start);
    return NVMTL_RADV_OK;
}

void nvmtl_radv_decode_abi(const nvmtl_radv_shader *s, nvmtl_radv_abi *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!s) return;

    out->user_sgpr        = (s->rsrc2 >> 1) & 0x1Fu;   /* RSRC2.USER_SGPR, bits [5:1] */
    out->vgprs_field      = s->rsrc1 & 0x3Fu;          /* RSRC1.VGPRS, bits [5:0] */
    out->lds_size_field   = (s->rsrc2 >> 15) & 0xFFu;  /* RSRC2.LDS_SIZE, bits [22:15] */
    out->lds_size_decoded = out->lds_size_field * 512u;
    out->inst_pref_size   = (s->rsrc3 >> 4) & 0x3Fu;   /* RSRC3.INST_PREF_SIZE, bits [9:4] */
    out->shared_vgpr_cnt  = s->rsrc3 & 0xFu;           /* RSRC3.SHARED_VGPR_CNT, bits [3:0] */
    out->tgid_x_en        = (s->rsrc2 & (1u << 7)) ? 1 : 0;
    out->tgid_y_en        = (s->rsrc2 & (1u << 8)) ? 1 : 0;
    out->tgid_z_en        = (s->rsrc2 & (1u << 9)) ? 1 : 0;
    out->dx10_clamp       = (s->rsrc1 & (1u << 21)) ? 1 : 0;
    out->wgp_mode         = (s->rsrc1 & (1u << 29)) ? 1 : 0;

    if (s->num_vgprs > 0) {
        out->vgpr_encoding_matches_wave32 = (out->vgprs_field == (s->num_vgprs - 1u) / 8u);
        out->vgpr_encoding_matches_wave64 = (out->vgprs_field == (s->num_vgprs - 1u) / 4u);
    }

    /* Stage 2D: radv_userdata_locations. The offsets are the ones tools/radv_isa_extract.py reads from this
     * RADV build: descriptor_sets[0..7] is eight { int8 sgpr_idx; uint8 num_sgprs; } entries at 0x70, the
     * push-constant user-data info is the same pair at 0xb8, and AC_UD_CS_STATE is at 0xec. A negative sgpr_idx
     * is stored as 0xFF and means "not in user data". A blob too short to carry them is left at zero/-1 and the
     * caller refuses Set-0. */
    out->set0_sgpr_idx = -1;
    out->pc_sgpr_idx = -1;
    out->cs_state_sgpr_idx = -1;
    if (s->binary && s->binary_bytes >= NVMTL_RADV_USERDATA_LOCATIONS_OFFSET + 2u) {
        out->have_userdata_locations = 1;
        /* The inline push-constant mask lives in radv_shader_info before the userdata table. Only read it
         * once the blob is proven long enough to carry radv_shader_info + radv_userdata_locations: a
         * minimal synthetic blob can end before 0x70 with unrelated bytes at 0x48. */
        if (s->binary_bytes >= NVMTL_RADV_INLINE_PC_MASK_OFFSET + 8u) {
            uint64_t mask = 0;
            for (unsigned b = 0; b < 8u; b++)
                mask |= (uint64_t)s->binary[NVMTL_RADV_INLINE_PC_MASK_OFFSET + b] << (8u * b);
            out->inline_push_constant_mask = mask;
            out->have_inline_pc_mask = 1;
        }
        int8_t sidx = (int8_t)s->binary[NVMTL_RADV_USERDATA_LOCATIONS_OFFSET];
        out->set0_sgpr_idx = (int32_t)sidx;
        out->set0_num_sgprs = s->binary[NVMTL_RADV_USERDATA_LOCATIONS_OFFSET + 1u];
        if (out->set0_sgpr_idx < 0) out->set0_num_sgprs = 0;
        out->set0_pointer_32bit = (out->set0_sgpr_idx >= 0 && out->set0_num_sgprs == 1u) ? 1 : 0;
        if (s->binary_bytes >= NVMTL_RADV_PUSH_CONSTANT_LOCATIONS_OFFSET + 2u) {
            int8_t pidx = (int8_t)s->binary[NVMTL_RADV_PUSH_CONSTANT_LOCATIONS_OFFSET];
            out->pc_sgpr_idx = (int32_t)pidx;
            out->pc_num_sgprs = s->binary[NVMTL_RADV_PUSH_CONSTANT_LOCATIONS_OFFSET + 1u];
            if (out->pc_sgpr_idx < 0) out->pc_num_sgprs = 0;
        }
        if (s->binary_bytes >= NVMTL_RADV_CS_STATE_LOCATIONS_OFFSET + 2u) {
            int8_t cidx = (int8_t)s->binary[NVMTL_RADV_CS_STATE_LOCATIONS_OFFSET];
            out->cs_state_sgpr_idx = (int32_t)cidx;
            out->cs_state_num_sgprs = s->binary[NVMTL_RADV_CS_STATE_LOCATIONS_OFFSET + 1u];
            if (out->cs_state_sgpr_idx < 0) out->cs_state_num_sgprs = 0;
        }
    }
}

nvmtl_radv_status nvmtl_radv_extract(const uint8_t *cache_blob, size_t bytes, nvmtl_radv_extraction *out)
{
    if (!cache_blob || !out) return NVMTL_RADV_ERR_ARG;
    memset(out, 0, sizeof *out);

    /* A cache can hold many objects; the shader objects are the ones that are a legacy binary AND carry an s_endpgm.
     * Walk into a bounded stack buffer, then decode each in turn, keeping the longest ISA (the Python's rule: the
     * real kernel is the largest shader object). */
    enum { kMaxEntries = 64 };
    nvmtl_radv_cache_entry entries[kMaxEntries];
    uint32_t count = 0, declared = 0;
    nvmtl_radv_status st = nvmtl_radv_cache_walk(cache_blob, bytes, entries, kMaxEntries, &count, &declared);
    if (st != NVMTL_RADV_OK) return st;
    out->cache_objects = count;

    int have = 0;
    nvmtl_radv_shader best;
    memset(&best, 0, sizeof best);

    for (uint32_t i = 0; i < count; i++) {
        const nvmtl_radv_cache_entry *e = &entries[i];
        if (!e->data || e->data_size < NVMTL_RADV_BINARY_MIN_BYTES) continue;
        if (rd_u32(e->data) != NVMTL_RADV_BIN_TYPE_LEGACY) continue;

        /* Identify by structure (type word plus an s_endpgm), not by size, exactly as the Python does. */
        int has_endpgm = 0;
        for (size_t p = 0; p + 4u <= e->data_size; p += 4u) {
            if (rd_u32(e->data + p) == NVMTL_RADV_S_ENDPGM) { has_endpgm = 1; break; }
        }
        if (!has_endpgm) continue;

        nvmtl_radv_shader sh;
        if (nvmtl_radv_parse_shader_binary(e->data, e->data_size, &sh) != NVMTL_RADV_OK) continue;

        out->shader_objects++;
        if (!have || sh.isa_bytes > best.isa_bytes) { best = sh; have = 1; }
    }

    if (!have) return NVMTL_RADV_ERR_NO_SHADER;

    out->shader = best;
    nvmtl_radv_decode_abi(&best, &out->abi);

    /* The native path is wave32 only. An ISA whose VGPR field is not the wave32 encoding of its VGPR count is a
     * wave64 shader (or a mis-parse), and is refused here rather than dispatched with the wrong register file. */
    if (!out->abi.vgpr_encoding_matches_wave32) return NVMTL_RADV_ERR_INCONSISTENT;

    return NVMTL_RADV_OK;
}
