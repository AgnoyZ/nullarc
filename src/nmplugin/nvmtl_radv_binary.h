/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_radv_binary.h - in-process decoder for Mesa's struct radv_shader_binary_legacy.
 *
 * Stage 2 Phase 1. NVMTLDriver holds a VkPipelineCache (g_vk_pipe_cache) and can read it back with
 * vkGetPipelineCacheData. The native PM4 path needs three things out of that blob for a kernel it did not compile
 * itself: the exact ISA, the compiler's COMPUTE_PGM_RSRC1/2/3 words, and the user-SGPR ABI. tools/radv_isa_extract.py
 * already parses the same layout, but a driver cannot spawn Python; this is the same parser in pure C, with the same
 * strict refusals.
 *
 * THE LAYOUT. Every offset below is read from Mesa, and the same ones tools/radv_isa_extract.py uses, so the C and the
 * Python cannot disagree about where a field is:
 *
 *   vk_pipeline_cache.c   header (32 bytes) | object count | per object:
 *                           int32 type, uint32 key_size, uint32 data_size,
 *                           key[key_size], pad to 8, data[data_size]
 *   radv_pipeline_cache.c a shader object's data is a struct radv_shader_binary_legacy
 *   radv_shader.c         whose data[] is stats | code | symbols | ir | disasm | debug_info, in that order
 *   ac_binary.h           struct ac_shader_config { unsigned num_sgprs; ... bool wgp_mode; bool mem_ordered;
 *                           unsigned rsrc1, rsrc2, rsrc3; }
 *
 * The decoder is a pure function of the bytes: no Vulkan, no IOKit, no allocation, so it compiles and runs under
 * ASan/UBSan on the host, which is how tests/test_native_compute_backend.c exercises it against a synthetic cache
 * built in the exact layout Mesa writes (the same fixture tools/radv_isa_extract.py --selftest uses).
 *
 * A parse that disagrees with itself is a HARD FAILURE, never a warning. A silently mis-parsed ISA is exactly the
 * class of bug that hung Stage 1B (docs/NATIVE-COMPUTE-BACKEND.md §3A): the wrong bytes reach the ring and the CP
 * never reaches DISPATCH_DIRECT.
 */
#ifndef NVMTL_RADV_BINARY_H
#define NVMTL_RADV_BINARY_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the fixed layout, from Mesa ---------------------------------------------------------------- */

#define NVMTL_RADV_CACHE_HEADER_SIZE      32u
#define NVMTL_RADV_CACHE_HEADER_VERSION   1u
#define NVMTL_RADV_CACHE_VENDOR_AMD       0x1002u
#define NVMTL_RADV_BLOB_ALIGN             8u    /* VK_PIPELINE_CACHE_BLOB_ALIGN, before an object's data */
#define NVMTL_RADV_HEADER_ALIGN           4u    /* the next object's header resumes on a dword boundary */

/* struct radv_shader_binary_legacy: base { uint32 type; ac_shader_config config; ... }. The type word is 0 for the
 * legacy layout; anything else is a binary this decoder does not know and must refuse. */
#define NVMTL_RADV_BIN_TYPE_LEGACY        0u

/* struct ac_shader_config field offsets (ac_binary.h), in bytes from the start of the blob. */
#define NVMTL_RADV_CFG_NUM_SGPRS          0x04u
#define NVMTL_RADV_CFG_NUM_VGPRS          0x08u
#define NVMTL_RADV_CFG_NUM_SHARED_VGPRS   0x0Cu
#define NVMTL_RADV_CFG_SPILLED_SGPRS      0x10u
#define NVMTL_RADV_CFG_SPILLED_VGPRS      0x14u
#define NVMTL_RADV_CFG_LDS_SIZE           0x18u
#define NVMTL_RADV_CFG_SPI_PS_INPUT_ENA   0x1Cu
#define NVMTL_RADV_CFG_SPI_PS_INPUT_ADDR  0x20u
#define NVMTL_RADV_CFG_FLOAT_MODE         0x24u
#define NVMTL_RADV_CFG_SCRATCH_PER_WAVE   0x28u
#define NVMTL_RADV_CFG_WGP_MODE           0x2Cu   /* bool */
#define NVMTL_RADV_CFG_MEM_ORDERED        0x2Du   /* bool */
#define NVMTL_RADV_CFG_RSRC1              0x30u
#define NVMTL_RADV_CFG_RSRC2              0x34u
#define NVMTL_RADV_CFG_RSRC3              0x38u
#define NVMTL_RADV_BINARY_MIN_BYTES       0x60u

/* gfx11 instruction words the ISA terminator and ACO's padding use. */
#define NVMTL_RADV_S_ENDPGM               0xBFB00000u
#define NVMTL_RADV_S_NOP                  0xBF9F0000u

/* The size run that sits immediately before data[]: code_size, exec_size, ir_size, disasm_size, then two more. */
#define NVMTL_RADV_SIZE_RUN_BYTES         0x18u
#define NVMTL_RADV_SIZE_SCAN_START        0x40u
#define NVMTL_RADV_SIZE_SCAN_LIMIT        0x2000u

/* Stage 2D: radv_userdata_locations offsets, from tools/radv_isa_extract.py (measured on this RADV build).
 * Each entry is { int8 sgpr_idx; uint8 num_sgprs; }.
 *   0x70: descriptor_sets[0]              (offset 0x00 inside radv_userdata_locations)
 *   0xb8: shader_data[AC_UD_INLINE_PUSH_CONSTANTS]  (32 sets + 2 heaps + 2 = slot 36 -> +0x48)
 *   0xec: shader_data[AC_UD_CS_STATE]               (32 sets + 2 heaps + 28 = slot 62 -> +0x7c)
 * On GFX11 compute shaders that declare a sampler, RADV emits one extra user SGPR for AC_UD_CS_STATE
 * (`CS_STATE_IS_COMPUTE_QUEUE` bit 0 = 1 on compute queues) after the inline push constants so the shader
 * clears custom border color pointers on the compute queue (radv_shader_args.c:radv_cs_needs_state_sgpr). */
#define NVMTL_RADV_USERDATA_LOCATIONS_OFFSET      0x70u
#define NVMTL_RADV_PUSH_CONSTANT_LOCATIONS_OFFSET 0xb8u
#define NVMTL_RADV_CS_STATE_LOCATIONS_OFFSET      0xecu
#define NVMTL_RADV_CS_STATE_IS_COMPUTE_QUEUE_BIT  1u

/* radv_shader_info starts at blob offset 0x40 (after `uint32 type` + `struct ac_shader_config`, the latter
 * padded to 8-byte alignment). Field offsets inside it are fixed by radv_shader_info.h:
 *   +0x00 workgroup_size (0x40), +0x04 nir_shared_size (0x44),
 *   +0x08 inline_push_constant_mask (uint64_t, blob 0x48), +0x10 push_constant_size (0x50),
 *   +0x14 desc_set_used_mask (0x54), +0x30 radv_userdata_locations (0x70).
 * The mask is the set of 32-bit push-constant members RADV actually packed into inline USER_DATA after all NIR
 * optimizations: it can be a strict subset of the members the SPIR-V statically references (NIR DCE removes a
 * dead lane's constant load, e.g. `uint2 gid.y`-only). Verified against live RADV blobs: popcount(mask) equals
 * pc_num_sgprs in every Set-0 object. */
#define NVMTL_RADV_INLINE_PC_MASK_OFFSET          0x48u

/* ---- the decoded view --------------------------------------------------------------------------- */

typedef struct {
    /* The shader binary's own configuration words. */
    uint32_t num_sgprs;
    uint32_t num_vgprs;
    uint32_t num_shared_vgprs;
    uint32_t spilled_sgprs;
    uint32_t spilled_vgprs;
    uint32_t lds_size;
    uint32_t scratch_bytes_per_wave;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    int      wgp_mode;
    int      mem_ordered;

    /* Where the executable region is inside the blob the caller handed in, and how long it is. The ISA pointer
     * aliases the caller's bytes; the decoder never copies or allocates. */
    const uint8_t *isa;
    uint32_t       isa_bytes;
    uint32_t       code_size;      /* code_size from the size run: >= exec_size, covers ACO's trailing s_nop pad */
    uint32_t       ir_size;
    uint32_t       disasm_size;

    /* Stage 2D: the shader binary's header region (before the code section), so the ABI decoder can read
     * radv_userdata_locations (descriptor_sets[0] at 0x70, push_constant at 0xb8 on this RADV build). The
     * decoder never allocates; these alias the caller's VkPipelineCache bytes. */
    const uint8_t *binary;
    uint32_t       binary_bytes;
} nvmtl_radv_shader;

/* The ABI view the PM4 encoder consumes, derived from the compiler's own words. */
typedef struct {
    uint32_t user_sgpr;        /* RSRC2.USER_SGPR */
    uint32_t vgprs_field;      /* RSRC1.VGPRS */
    uint32_t lds_size_field;   /* RSRC2.LDS_SIZE */
    uint32_t lds_size_decoded; /* lds_size_field * 512 */
    uint32_t inst_pref_size;   /* RSRC3.INST_PREF_SIZE */
    uint32_t shared_vgpr_cnt;  /* RSRC3.SHARED_VGPR_CNT */
    int      tgid_x_en;
    int      tgid_y_en;
    int      tgid_z_en;
    int      dx10_clamp;
    int      wgp_mode;
    int      vgpr_encoding_matches_wave32;   /* vgprs_field == (num_vgprs - 1) / 8 */
    int      vgpr_encoding_matches_wave64;   /* vgprs_field == (num_vgprs - 1) / 4 */

    /* Stage 2D: the descriptor-set / push-constant / cs_state user-data layout, read from radv_userdata_locations
     * in the shader binary. `set0_num_sgprs == 1` is RADV's 32-bit descriptor-pointer mode (the shader rebuilds
     * 0xFFFF8000 itself); 2 is a full 64-bit GPUVA. `pc_num_sgprs` is the number of used push-constant words
     * packed after the descriptor set pointer, and `pc_sgpr_idx` is where the first one lands (normally
     * set0_num_sgprs). `cs_state_num_sgprs` (0 or 1) and `cs_state_sgpr_idx` record AC_UD_CS_STATE, which RADV
     * appends after inline push constants on compute shaders that use a sampler. Zero/negative when absent or
     * when the blob is too short to carry the table; the caller refuses Set-0 rather than guess. */
    int      have_userdata_locations;
    int32_t  set0_sgpr_idx;
    uint32_t set0_num_sgprs;
    int      set0_pointer_32bit;
    int32_t  pc_sgpr_idx;
    uint32_t pc_num_sgprs;
    int32_t  cs_state_sgpr_idx;
    uint32_t cs_state_num_sgprs;

    /* W8-C1b: the inline push-constant mask RADV/ACO actually allocated (radv_shader_info.+
     * 0x08, blob 0x48). Bit i = push-constant member i sits in USER_DATA in ascending order. The static
     * SPIR-V OpAccessChain scan can over-count dead multi-lane builtin members; this is the compiler's own
     * packed set. `have_inline_pc_mask` is 0 when the header is too short (synthetic/minimal blobs). */
    int      have_inline_pc_mask;
    uint64_t inline_push_constant_mask;
} nvmtl_radv_abi;

/* ---- status ------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_RADV_OK = 0,
    NVMTL_RADV_ERR_ARG,            /* null pointer / zero length */
    NVMTL_RADV_ERR_TRUNCATED,      /* the blob, the cache, or an object ends early */
    NVMTL_RADV_ERR_HEADER,         /* cache header_size / version / vendor is not AMD's */
    NVMTL_RADV_ERR_BIN_TYPE,       /* the shader binary is not the legacy layout */
    NVMTL_RADV_ERR_NO_ISA,         /* no dword run ends in s_endpgm */
    NVMTL_RADV_ERR_ISA_LAYOUT,     /* no self-consistent size run locates the code section */
    NVMTL_RADV_ERR_TERMINATOR,     /* the located code section does not end in s_endpgm */
    NVMTL_RADV_ERR_NO_SHADER,      /* the cache holds no legacy shader binary */
    NVMTL_RADV_ERR_INCONSISTENT    /* a derived field contradicts the compiler's words (wave32 VGPR encoding) */
} nvmtl_radv_status;

const char *nvmtl_radv_status_name(nvmtl_radv_status s);

/* ---- the VkPipelineCache walk ------------------------------------------------------------------- */

/* One object in the cache. `data` aliases the caller's bytes. */
typedef struct {
    int32_t        type;
    const uint8_t *key;
    uint32_t       key_size;
    const uint8_t *data;
    uint32_t       data_size;
} nvmtl_radv_cache_entry;

/* Walk a VkPipelineCache blob. Fills up to `max_entries` entries and writes the declared object count to
 * *declared_count. The walk is self-checking: the objects must consume the blob to within the final object's
 * alignment slack. A cache that does not is refused, because a wrong alignment rule is exactly how a mis-parse
 * starts. Returns NVMTL_RADV_OK, or the first reason the walk refused. */
nvmtl_radv_status nvmtl_radv_cache_walk(const uint8_t *blob, size_t bytes,
                                        nvmtl_radv_cache_entry *out, uint32_t max_entries,
                                        uint32_t *out_count, uint32_t *declared_count);

/* ---- the shader binary -------------------------------------------------------------------------- */

/* Decode one struct radv_shader_binary_legacy from an object's data. Fills `out` with the configuration words and the
 * located ISA region (aliasing `blob`). Refuses a blob that is too small, of the wrong type, without an s_endpgm, or
 * whose size run does not self-consistently locate the code. */
nvmtl_radv_status nvmtl_radv_parse_shader_binary(const uint8_t *blob, size_t bytes, nvmtl_radv_shader *out);

/* Derive the ABI view from a decoded shader. Never fails; a caller that cares about the wave32 VGPR encoding checks
 * abi.vgpr_encoding_matches_wave32 (nvmtl_radv_extract does, and refuses when it is false). */
void nvmtl_radv_decode_abi(const nvmtl_radv_shader *s, nvmtl_radv_abi *out);

/* The whole extraction: walk a cache, find the legacy shader binary with the longest ISA, decode it, and derive the
 * ABI. Refuses when the cache holds no shader, or when the ISA's VGPR field is not the wave32 encoding of its VGPR
 * count (the native path is wave32 only). This is the entry point NVMTLDriver's opt-in native path calls. */
typedef struct {
    nvmtl_radv_shader shader;
    nvmtl_radv_abi    abi;
    uint32_t          cache_objects;
    uint32_t          shader_objects;
} nvmtl_radv_extraction;

nvmtl_radv_status nvmtl_radv_extract(const uint8_t *cache_blob, size_t bytes, nvmtl_radv_extraction *out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_RADV_BINARY_H */
