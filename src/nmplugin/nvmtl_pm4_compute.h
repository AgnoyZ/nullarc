/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_compute.h - RDNA 3 (gfx1103) compute PM4 encoder and transport abstraction.
 *
 * Stage 1 offline foundation. This header and nvmtl_pm4_compute.c turn a
 * nvmtl_native_compute_shader plus a dispatch description into the exact
 * command stream the gfx1103 compute queue expects, and hand it to a transport.
 * In Stage 1 the only transport is the in-memory mock: the encoder never
 * reaches a device, and no test submits GPU work.
 *
 * Every register index and packet constant here was verified three ways (see
 * docs/NATIVE-COMPUTE-BACKEND.md section 2.4):
 *
 *   - the SH register index is (R_00Bxxx - SI_SH_REG_OFFSET) >> 2, with
 *     SI_SH_REG_OFFSET == 0xB000, and every one of them was compared against
 *     the hardware-validated gfx11 dispatch IB in
 *     tools/upstream34_layout/ib_preamble_packets.h;
 *   - the ACQUIRE_MEM GCR word 0xC381 decodes from the Linux field shifts to
 *     the value the working compute ring uses in tools/phxctl/mesboot.c;
 *   - the RELEASE_MEM GCR word 0x06603514 decodes to kFenceGcr in
 *     src/phxbringup/core/sched/submit.cpp.
 *
 * The unit tests assert all three equalities, so drift fails offline.
 *
 * WAVE32 IS NOT A PGM_RSRC FIELD. On gfx1103 the hardware selects the wave
 * size with COMPUTE_DISPATCH_INITIATOR.CS_W32_EN (bit 15). COMPUTE_PGM_RSRC1
 * has no wave-size bit at all; writing one would set BULKY or reserved space.
 * The interlock therefore derives CS_W32_EN from the shader's declared wave
 * size and refuses a wave64 NN/MPS shader before emitting a single dword.
 */
#ifndef NVMTL_PM4_COMPUTE_H
#define NVMTL_PM4_COMPUTE_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "nvmtl_wave_size.h"   /* nvmtl_wave_parse: the ONE definition of a legal wave size */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- gfx1103 SH register indices ---------------------------------------------------------------------------------
 *
 * regCOMPUTE_* in gc_11_0_0_offset.h is an MMIO index; the packet carries
 * (R_00Bxxx - 0xB000) >> 2 instead. Both forms are recorded so neither can be
 * mistaken for the other. */
#define NVMTL_GFX11_SH_REG_OFFSET      0x0000B000u

#define NVMTL_R_00B81C_COMPUTE_NUM_THREAD_X  0x0000B81Cu
#define NVMTL_R_00B820_COMPUTE_NUM_THREAD_Y  0x0000B820u
#define NVMTL_R_00B824_COMPUTE_NUM_THREAD_Z  0x0000B824u
#define NVMTL_R_00B830_COMPUTE_PGM_LO        0x0000B830u
#define NVMTL_R_00B834_COMPUTE_PGM_HI        0x0000B834u
/* GFX11 compute scratch base. The two registers are R_00B840/R_00B844 in Mesa's generated amdgfxregs.h
 * (R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO / R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI) and RADV writes them
 * as one SET_SH_REG sequence with va >> 8 and va >> 40 (src/amd/vulkan/radv_queue.c:505-507). Note that
 * 0xB8A4 and 0xB8A8 are COMPUTE_DDID_INDEX and COMPUTE_SHADER_CHKSUM on gfx10+, NOT the scratch base. */
#define NVMTL_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO 0x0000B840u
#define NVMTL_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI 0x0000B844u
#define NVMTL_R_00B848_COMPUTE_PGM_RSRC1     0x0000B848u
#define NVMTL_R_00B84C_COMPUTE_PGM_RSRC2     0x0000B84Cu
#define NVMTL_R_00B854_COMPUTE_RESOURCE_LIMITS 0x0000B854u
#define NVMTL_R_00B860_COMPUTE_TMPRING_SIZE  0x0000B860u
#define NVMTL_R_00B8A0_COMPUTE_PGM_RSRC3     0x0000B8A0u
#define NVMTL_R_00B900_COMPUTE_USER_DATA_0   0x0000B900u

#define NVMTL_PM4_SH_REG_INDEX(reg)  (((reg) - NVMTL_GFX11_SH_REG_OFFSET) >> 2)

#define NVMTL_SH_COMPUTE_NUM_THREAD_X  NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B81C_COMPUTE_NUM_THREAD_X) /* 0x207 */
#define NVMTL_SH_COMPUTE_NUM_THREAD_Y  NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B820_COMPUTE_NUM_THREAD_Y) /* 0x208 */
#define NVMTL_SH_COMPUTE_NUM_THREAD_Z  NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B824_COMPUTE_NUM_THREAD_Z) /* 0x209 */
#define NVMTL_SH_COMPUTE_PGM_LO        NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B830_COMPUTE_PGM_LO)       /* 0x20C */
#define NVMTL_SH_COMPUTE_PGM_HI        NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B834_COMPUTE_PGM_HI)       /* 0x20D */
#define NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO \
    NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO)                        /* 0x210 */
#define NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_HI \
    NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI)                        /* 0x211 */
#define NVMTL_SH_COMPUTE_PGM_RSRC1     NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B848_COMPUTE_PGM_RSRC1)    /* 0x212 */
#define NVMTL_SH_COMPUTE_PGM_RSRC2     NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B84C_COMPUTE_PGM_RSRC2)    /* 0x213 */
#define NVMTL_SH_COMPUTE_RESOURCE_LIMITS NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B854_COMPUTE_RESOURCE_LIMITS) /* 0x215 */
#define NVMTL_SH_COMPUTE_TMPRING_SIZE  NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B860_COMPUTE_TMPRING_SIZE) /* 0x218 */
#define NVMTL_SH_COMPUTE_PGM_RSRC3     NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B8A0_COMPUTE_PGM_RSRC3)    /* 0x228 */
#define NVMTL_SH_COMPUTE_USER_DATA_0   NVMTL_PM4_SH_REG_INDEX(NVMTL_R_00B900_COMPUTE_USER_DATA_0)  /* 0x240 */

/* ---- packet opcodes and header construction ----------------------------------------------------------------------
 *
 * PKT3(op, n) = (3 << 30) | ((op & 0xFF) << 8) | ((n & 0x3FFF) << 16), where n
 * is payload dwords MINUS ONE. Verified against Linux's soc15d.h PACKET3 and
 * against the repo's own validated packets: e.g. INDIRECT_BUFFER with 3 payload
 * dwords is 0xC0023F00, which is what submit.cpp emits. */
#define NVMTL_PKT3_TYPE3              0x3u

#define NVMTL_PKT3_OP_NOP             0x10u
#define NVMTL_PKT3_OP_SET_BASE        0x11u   /* sid.h: PKT3_SET_BASE */
#define NVMTL_PKT3_OP_DISPATCH_DIRECT 0x15u
#define NVMTL_PKT3_OP_DISPATCH_INDIRECT 0x16u /* sid.h: PKT3_DISPATCH_INDIRECT */
#define NVMTL_PKT3_OP_CONTEXT_CONTROL 0x28u
#define NVMTL_PKT3_OP_INDIRECT_BUFFER 0x3Fu
#define NVMTL_PKT3_OP_EVENT_WRITE     0x46u   /* sid.h: PKT3_EVENT_WRITE */
#define NVMTL_PKT3_OP_RELEASE_MEM     0x49u
#define NVMTL_PKT3_OP_ACQUIRE_MEM     0x58u
#define NVMTL_PKT3_OP_SET_SH_REG      0x76u
#define NVMTL_PKT3_OP_SET_UCONFIG_REG 0x79u   /* sid.h: PKT3_SET_UCONFIG_REG; the proven preamble's 0xC0017900 */
#define NVMTL_PKT3_OP_SET_SH_REG_INDEX 0x9Bu  /* sid.h: PKT3_SET_SH_REG_INDEX; the proven preamble's 0xC0029B02 */

#define NVMTL_PKT3_HEADER(op, payload_dwords) \
    ((NVMTL_PKT3_TYPE3 << 30) | (((uint32_t)(op) & 0xFFu) << 8) | ((((uint32_t)(payload_dwords) - 1u) & 0x3FFFu) << 16))

/* Bit 1 of a compute-ring packet header marks the compute shader type (PKT3_SHADER_TYPE_S(1)). RADV sets it on
 * DISPATCH_DIRECT and INDIRECT_BUFFER on the compute queue. */
#define NVMTL_PKT3_SHADER_TYPE_BIT    0x2u

/* ---- COMPUTE_DISPATCH_INITIATOR (S_00B800_*) --------------------------------------------------------------------- */
#define NVMTL_INIT_COMPUTE_SHADER_EN     (1u << 0)
#define NVMTL_INIT_PARTIAL_TG_EN         (1u << 1)
#define NVMTL_INIT_FORCE_START_AT_000    (1u << 2)
#define NVMTL_INIT_USE_THREAD_DIMENSIONS (1u << 5)
#define NVMTL_INIT_ORDER_MODE            (1u << 6)
#define NVMTL_INIT_TUNNEL_ENABLE         (1u << 13)
#define NVMTL_INIT_CS_W32_EN             (1u << 15)   /* the ONLY wave-size control on gfx11 */

/* ---- COMPUTE_PGM_RSRC1 (S_00B848_*) ------------------------------------------------------------------------------ */
#define NVMTL_RSRC1_VGPRS_SHIFT      0u
#define NVMTL_RSRC1_VGPRS_MASK       0x0000003Fu
#define NVMTL_RSRC1_SGPRS_SHIFT      6u
#define NVMTL_RSRC1_SGPRS_MASK       0x000003C0u
#define NVMTL_RSRC1_PRIORITY_SHIFT   10u
#define NVMTL_RSRC1_FLOAT_MODE_SHIFT 12u
#define NVMTL_RSRC1_DX10_CLAMP       (1u << 21)
#define NVMTL_RSRC1_IEEE_MODE        (1u << 23)
#define NVMTL_RSRC1_BULKY            (1u << 24)
#define NVMTL_RSRC1_FP16_OVFL        (1u << 26)
#define NVMTL_RSRC1_WGP_MODE         (1u << 29)
#define NVMTL_RSRC1_MEM_ORDERED      (1u << 30)
#define NVMTL_RSRC1_FWD_PROGRESS     (1u << 31)

/* ---- COMPUTE_PGM_RSRC2 (S_00B84C_*) ------------------------------------------------------------------------------ */
#define NVMTL_RSRC2_SCRATCH_EN       (1u << 0)
#define NVMTL_RSRC2_USER_SGPR_SHIFT  1u
#define NVMTL_RSRC2_USER_SGPR_MASK   0x0000003Eu
#define NVMTL_RSRC2_TRAP_PRESENT     (1u << 6)
#define NVMTL_RSRC2_TGID_X_EN        (1u << 7)
#define NVMTL_RSRC2_TGID_Y_EN        (1u << 8)
#define NVMTL_RSRC2_TGID_Z_EN        (1u << 9)
#define NVMTL_RSRC2_TG_SIZE_EN       (1u << 10)
#define NVMTL_RSRC2_TIDIG_COMP_CNT_SHIFT 11u
#define NVMTL_RSRC2_TIDIG_COMP_CNT_MASK  0x00001800u
#define NVMTL_RSRC2_EXCP_EN_MSB_SHIFT 13u
#define NVMTL_RSRC2_LDS_SIZE_SHIFT   15u
#define NVMTL_RSRC2_LDS_SIZE_MASK    0x00FF8000u
#define NVMTL_RSRC2_EXCP_EN_SHIFT    24u
#define NVMTL_RSRC2_EXCP_EN_MASK     0x7F000000u

/* ---- COMPUTE_PGM_RSRC3 (S_00B8A0_*) ------------------------------------------------------------------------------ */
#define NVMTL_RSRC3_SHARED_VGPR_CNT_SHIFT 0u
#define NVMTL_RSRC3_SHARED_VGPR_CNT_MASK  0x0000000Fu
#define NVMTL_RSRC3_INST_PREF_SIZE_SHIFT  4u
#define NVMTL_RSRC3_INST_PREF_SIZE_MASK   0x000003F0u

/* ---- GFX11 compute scratch: COMPUTE_TMPRING_SIZE and the scratch base ---------------------------------------------
 *
 * Every constant below is taken from the external Mesa tree this project compiles against, not guessed:
 *
 *   - S_00B860_WAVES(x)     = (x & 0xFFF) << 0        (build/.../amdgfxregs.h: S_00B860_WAVES)
 *   - S_00B860_WAVESIZE(x)  = (x & 0x3FFFF) << 12     (amdgfxregs.h: S_00B860_WAVESIZE)
 *   - GFX11 WAVESIZE is in 256-byte units: ac_binary.c decodes G_00B860_WAVESIZE(value) * 256 for
 *     gfx_level >= GFX11, versus * 1024 below GFX11; ac_gpu_info.c sets scratch_wavesize_granularity_shift = 8
 *     for GFX11 and 10 below it.
 *   - ac_compute_scratch_wavesize() (ac_shader_util.c:1039-1051) ORs bytes_per_wave with 256 on GFX11 so the
 *     number of scratch items is odd; ac_get_scratch_tmpring_size() (ac_shader_util.c:1054-1084) then encodes
 *     WAVESIZE = bytes_per_wave >> 8 and, on GFX11, WAVES = num_scratch_waves / max_se (WAVES is per shader
 *     engine on GFX11). gfx1103 (Phoenix) reports max_se = 1 (amdgpu_devices.c: "phoenix", .num_shader_engines = 1),
 *     so WAVES here is the total wave count.
 *   - RADV programs the base as radeon_set_sh_reg_seq(R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO, 2) followed by
 *     scratch_va >> 8 and scratch_va >> 40, then writes R_00B860_COMPUTE_TMPRING_SIZE (radv_queue.c:479-517).
 */
#define NVMTL_TMPRING_WAVES_SHIFT          0u
#define NVMTL_TMPRING_WAVES_MASK           0x00000FFFu
#define NVMTL_TMPRING_WAVESIZE_SHIFT       12u
#define NVMTL_TMPRING_WAVESIZE_MASK        0x3FFFF000u
#define NVMTL_TMPRING_WAVESIZE_MAX         0x0003FFFFu

#define NVMTL_GFX11_SCRATCH_GRANULE       256u
#define NVMTL_GFX11_SCRATCH_GRANULE_SHIFT 8u
#define NVMTL_GFX11_SCRATCH_ALIGN         256u
#define NVMTL_GFX11_SCRATCH_MAX_WAVES     NVMTL_TMPRING_WAVES_MASK

/* ---- ACQUIRE_MEM / RELEASE_MEM field words -----------------------------------------------------------------------
 *
 * ACQUIRE_MEM GCR_CNTL, from PACKET3_ACQUIRE_MEM_GCR_CNTL_*: GLI_INV(0), GLK_INV(7), GLV_INV(8), GL1_INV(9),
 * GL2_INV(14), GL2_WB(15). 0xC381 is the word the working compute ring in tools/phxctl/mesboot.c uses. */
#define NVMTL_ACQUIRE_GCR_CNTL       0x0000C381u
#define NVMTL_ACQUIRE_POLL_INTERVAL  0x0000000Au

/* ---- EVENT_WRITE (CS_PARTIAL_FLUSH): the compute inter-dispatch sync ----------------------------------------------
 *
 * A dependent dispatch k+1 must not read what dispatch k wrote until k's waves have retired AND the write has left
 * the GPU caches. On gfx11 that is two packets, in this order (Mesa's ac_barrier.c does exactly this for
 * AC_BARRIER_SYNC_CS: `ac_cmdbuf_event_write(V_028A90_CS_PARTIAL_FLUSH)` then `ac_emit_cp_acquire_mem`):
 *
 *   1. PKT3_EVENT_WRITE with EVENT_TYPE = CS_PARTIAL_FLUSH. It waits for every CS wave to finish.
 *   2. PKT3_ACQUIRE_MEM with GCR_CNTL 0xC381. It invalidates L1/L2 and writes L2 back, so the next dispatch's
 *      loads observe the previous dispatch's stores.
 *
 * The three numbers below are read from Mesa, not guessed:
 *   - PKT3_EVENT_WRITE is opcode 0x46            (src/amd/common/sid.h: `#define PKT3_EVENT_WRITE 0x46`);
 *   - EVENT_TYPE is bits [5:0] and EVENT_INDEX is bits [12:8]
 *                                                 (sid.h: `EVENT_TYPE(x) ((x) << 0)`, `EVENT_INDEX(x) ((x) << 8)`);
 *   - CS_PARTIAL_FLUSH is event type 7            (src/amd/registers/gfx11.json, VGT_EVENT_TYPE);
 *   - the partial-flush EVENT_INDEX is 4          (ac_cmdbuf.h: `... == V_028A90_CS_PARTIAL_FLUSH ? 4 : ...`).
 *
 * So the single payload dword is (7 << 0) | (4 << 8) = 0x0407 and the header is PKT3(0x46, 0) = 0xC0004600. The
 * packet is two dwords; it carries no address. Both words are asserted against these derivations in the unit tests,
 * so a drift fails offline rather than on the ring that drives the panel. */
#define NVMTL_EVENT_TYPE_SHIFT              0u
#define NVMTL_EVENT_TYPE_MASK               0x0000003Fu
#define NVMTL_EVENT_TYPE_CS_PARTIAL_FLUSH   7u
#define NVMTL_EVENT_INDEX_SHIFT             8u
#define NVMTL_EVENT_INDEX_MASK              0x00001F00u
#define NVMTL_EVENT_INDEX_PARTIAL_FLUSH     4u

#define NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH \
    (((NVMTL_EVENT_TYPE_CS_PARTIAL_FLUSH << NVMTL_EVENT_TYPE_SHIFT) & NVMTL_EVENT_TYPE_MASK) | \
     ((NVMTL_EVENT_INDEX_PARTIAL_FLUSH << NVMTL_EVENT_INDEX_SHIFT) & NVMTL_EVENT_INDEX_MASK))   /* 0x0407 */

#define NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH \
    NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_EVENT_WRITE, 1)                                            /* 0xC0004600 */
#define NVMTL_EVENT_WRITE_DWORDS 2u
#define NVMTL_ACQUIRE_MEM_DWORDS 8u

/* RELEASE_MEM GCR, from PACKET3_RELEASE_MEM_GCR_*: GLM_WB(12), GLM_INV(13), GL2_WB(21), SEQ(22), CACHE_POLICY(25)
 * = 3 (bypass), EVENT_TYPE(0) = 0x14 (CACHE_FLUSH_AND_INV_TS), EVENT_INDEX(8) = 5. Equals kFenceGcr in submit.cpp. */
#define NVMTL_RELEASE_GCR_CNTL       0x06603514u
#define NVMTL_RELEASE_DATA_SEL_64    0x40000000u   /* DATA_SEL(2): write 64 bits */

/* ---- limits ------------------------------------------------------------------------------------------------------ */
#define NVMTL_PM4_LDS_MAX_BYTES      65536u
#define NVMTL_PM4_ISA_ALIGN          256u
#define NVMTL_PM4_MAX_USER_DATA      16u
#define NVMTL_PM4_MAX_USER_SGPR      16u
#define NVMTL_PM4_MAX_VGPRS          256u
#define NVMTL_PM4_MAX_SGPRS          128u
#define NVMTL_PM4_MAX_DIM            0xFFFFFFFFu

/* The gfx11 shader terminator. Every gfx11 shader ends in s_endpgm, and ACO pads after it with s_nop 0. The Stage 1C
 * encoder refuses an ISA whose last dword is not s_endpgm, so a truncated or mis-parsed kernel cannot be dispatched. */
#define NVMTL_GFX11_S_ENDPGM         0xBFB00000u
#define NVMTL_GFX11_S_NOP            0xBF9F0000u

/* ---- status ------------------------------------------------------------------------------------------------------ */

typedef enum {
    NVMTL_PM4_OK = 0,
    NVMTL_PM4_ERR_ARG,            /* null pointer or a nonsensical struct */
    NVMTL_PM4_ERR_OVERFLOW,       /* the command buffer is too small: nothing partial is left behind */
    NVMTL_PM4_ERR_WAVE_SIZE,      /* wave_size is neither 32 nor 64 */
    NVMTL_PM4_ERR_WAVE64_NN,      /* an NN/MPS/Espresso shader declared wave64: refused before emission */
    NVMTL_PM4_ERR_ISA_UNALIGNED,  /* ISA GPU VA is not 256-byte aligned */
    NVMTL_PM4_ERR_ISA_EMPTY,      /* no ISA bytes */
    NVMTL_PM4_ERR_LDS,            /* lds_bytes > 64 KiB */
    NVMTL_PM4_ERR_DIM,            /* a dispatch dimension is 0 */
    NVMTL_PM4_ERR_TG_SIZE,        /* a threadgroup dimension is 0 or over the limit */
    NVMTL_PM4_ERR_VGPRS,          /* vgpr_count outside 1..256 */
    NVMTL_PM4_ERR_SGPRS,          /* sgpr_count outside 0..128 */
    NVMTL_PM4_ERR_USER_SGPR,      /* user_sgpr_count outside 0..16 */
    NVMTL_PM4_ERR_RSRC,           /* a pre-computed rsrc word contradicts the shader */
    NVMTL_PM4_ERR_TRANSPORT,      /* the transport refused a submit or a wait */
    NVMTL_PM4_ERR_STATE,          /* an operation ran out of order (dispatch before bind, ...) */
    NVMTL_PM4_ERR_ISA_TERMINATOR, /* the ISA does not end in s_endpgm: truncated or mis-parsed */
    NVMTL_PM4_ERR_SCRATCH,        /* scratch fields incomplete, misaligned or disagree with RSRC2.SCRATCH_EN */
    NVMTL_PM4_ERR_INDIRECT        /* indirect args descriptor invalid: zero/unaligned VA, OOB, bad offset or tg */
} nvmtl_pm4_status;

const char *nvmtl_pm4_status_name(nvmtl_pm4_status s);

/* ---- the shader ISA handoff boundary -----------------------------------------------------------------------------
 *
 * The PM4 backend knows nothing about a compiler. This struct is the only
 * contract, so today's SPIR-V -> ACO output and a future AIR -> NIR -> ACO
 * output both fit without touching the encoder. The encoder re-validates every
 * field it consumes rather than trusting the producer. */
typedef struct {
    const void *isa;             /* ISA bytes; 256-byte aligned allocation */
    size_t      isa_bytes;
    uint64_t    isa_gpu_va;      /* where the ISA BO is mapped (256-byte aligned) */
    uint32_t    vgpr_count;      /* total VGPRs; encoding is wave-size dependent */
    uint32_t    sgpr_count;
    uint32_t    lds_bytes;       /* 0..65536 */
    uint32_t    wave_size;       /* 32 or 64; MUST be 32 for NN/MPS */
    uint32_t    tg_size[3];
    uint32_t    user_sgpr_count; /* 0..16 */
    uint32_t    resource_limits; /* COMPUTE_RESOURCE_LIMITS, as the compiler computed it */
    int         nn_shader;       /* an Apple NN/MPS/Espresso kernel: wave32 only */
    /* Pre-computed RSRC words. The encoder re-validates them against the fields above; a contradiction is
     * NVMTL_PM4_ERR_RSRC rather than a silently different dispatch. Set all three to 0 to let the encoder build
     * them from vgpr_count/sgpr_count/lds_bytes/tg_size/user_sgpr_count. */
    uint32_t    rsrc1;
    uint32_t    rsrc2;
    uint32_t    rsrc3;

    /* Optional GFX11 scratch. All zero = disabled and the emitted stream is byte-identical to before. Non-zero
     * means RSRC2.SCRATCH_EN must be set, scratch_va must be 256-byte aligned and non-zero, and scratch_size
     * must hold at least one wave of the encoded stride (see nvmtl_pm4_gfx11_tmpring). */
    uint32_t    scratch_bytes_per_wave;
    uint64_t    scratch_va;
    uint64_t    scratch_size;
} nvmtl_native_compute_shader;

/* Compute the GFX11 COMPUTE_TMPRING_SIZE word for a scratch allocation.
 *
 * `bytes_per_wave` is ACO's scratch_bytes_per_wave (already aligned to the 256-byte GFX11 allocation granule);
 * the encoded stride is `bytes_per_wave | 256`, matching Mesa's ac_compute_scratch_wavesize(). `scratch_size` is
 * the byte length of the scratch BO; the wave count is scratch_size / stride and must fit WAVES (1..4095).
 * On success *tmpring_out is the exact register value and *waves_out (when non-NULL) the WAVES field.
 * Returns NVMTL_PM4_ERR_SCRATCH for any value that cannot be encoded; never rounds or clamps silently. */
nvmtl_pm4_status nvmtl_pm4_gfx11_tmpring(uint32_t bytes_per_wave, uint64_t scratch_size,
                                         uint32_t *tmpring_out, uint32_t *waves_out);

/* Build the three RSRC words from a shader's scalar fields. Returns NVMTL_PM4_OK or the reason the fields cannot
 * be encoded. This is the function the encoder uses when rsrc1/2/3 are all zero, and the function the tests use to
 * prove the field layout. */
nvmtl_pm4_status nvmtl_pm4_build_rsrc(const nvmtl_native_compute_shader *s,
                                      uint32_t *rsrc1, uint32_t *rsrc2, uint32_t *rsrc3);

/* ---- the dispatch description ------------------------------------------------------------------------------------ */

typedef struct {
    uint32_t grid[3];            /* workgroup counts; each must be > 0 */
    uint64_t fence_gpu_va;       /* 8-byte-aligned EOP fence target, or 0 for no fence */
    uint64_t fence_seq;          /* the value RELEASE_MEM writes */
    uint32_t user_data[NVMTL_PM4_MAX_USER_DATA]; /* descriptors / BDA / push constants, verbatim */
    uint32_t n_user_data;
    int      acquire_before;     /* emit ACQUIRE_MEM before the dispatch (cache invalidate) */
    int      acquire_after;      /* emit ACQUIRE_MEM after the dispatch (visibility) */
} nvmtl_pm4_dispatch;

/* ---- the command buffer ------------------------------------------------------------------------------------------ */

typedef struct {
    uint32_t *buf;
    uint32_t  capacity_dwords;
    uint32_t  count_dwords;
    int       overflow;          /* sticky: once set, every further emit is refused */
} nvmtl_pm4_cmd;

/* Point a command buffer at caller-owned storage. `buf` may be NULL only with capacity 0 (a sizing pass). */
nvmtl_pm4_status nvmtl_pm4_begin(nvmtl_pm4_cmd *c, uint32_t *buf, uint32_t capacity_dwords);

/* How many dwords a full dispatch for this shader and description will take. Lets a caller size a buffer exactly;
 * it never writes. */
uint32_t nvmtl_pm4_dispatch_dwords(const nvmtl_native_compute_shader *s, const nvmtl_pm4_dispatch *d);

/* Validate everything a dispatch would consume, without emitting. The tests use it to prove the refusal order. */
nvmtl_pm4_status nvmtl_pm4_validate(const nvmtl_native_compute_shader *s, const nvmtl_pm4_dispatch *d);

/* Emit the whole compute dispatch: ACQUIRE_MEM, the SET_SH_REG state, DISPATCH_DIRECT, the post-dispatch
 * ACQUIRE_MEM and the RELEASE_MEM fence. On any error the buffer's count is left exactly as it was, so a refused
 * dispatch leaves nothing partial behind. */
nvmtl_pm4_status nvmtl_pm4_emit_dispatch(nvmtl_pm4_cmd *c,
                                         const nvmtl_native_compute_shader *s,
                                         const nvmtl_pm4_dispatch *d);

/* ---- the hardware-verified gfx11 dispatch ------------------------------------------------------------------------
 *
 * The Stage 1 encoder above is a general builder. It has NOT been run on hardware. The only gfx11 compute dispatch
 * this project has ever executed successfully on a 780M is the one in
 * tools/upstream34_layout/ib_preamble_packets.h (phxGfx11DispatchCommands), and Stage 1B therefore drives that
 * exact sequence and nothing else.
 *
 * nvmtl_pm4_emit_verified_clear() reproduces that packet byte for byte -- the 78 proven dwords plus the proven
 * 2-dword 0xffff1000 tail, an 80-dword submission -- parameterised only by the ISA address, the output address and
 * the four pattern words, the same three inputs the verified generator takes. The offline test asserts the output
 * equals the reference bytes on all 80 dwords, so the live probe can never drift from what hardware proved.
 *
 * THE PARAMETERISED DWORDS ARE AT FIXED OFFSETS AND NOTHING ELSE MAY MOVE.
 * The first version of this emitter patched offsets 15/16, 41/42 and 45..48 -- they were counted by eye instead of
 * read off the packet. Dword 16 is the HEADER of the SET_SH_REG packet that programs COMPUTE_PGM_RSRC3 (0xC0017602)
 * and dword 46 is the HEADER of the COMPUTE_NUM_THREAD_X packet. Writing isa >> 40 (0 for a low VA, 0x40 for the live
 * probe's upper-half VA) over dword 16 left the register index 0x222 where the CP expected a header: it decoded a
 * PKT0 NOP of 546 dwords (or 64, for a high VA) and walked past the end of the IB. That is the Stage 1B hang. The
 * offsets now live in one enum below, are derived from the packet layout, and are asserted against the reference
 * table and the proven header at build and test time.
 *
 * Two properties of the verified sequence are deliberately NOT the general builder's:
 *   - the dispatch initiator is 0x1 (COMPUTE_SHADER_EN only). No CS_W32_EN, no FORCE_START_AT_000, no ORDER_MODE.
 *     Those bits are unproven on hardware and are not gambled on the GPU driving the live display.
 *   - it uses COMPUTE_START_X/Y/Z, DESTINATION_EN_SE0/2, REQ_CTRL, USER_ACCUM and SHADER_CHKSUM, which the general
 *     builder does not emit at all.
 * The shader it drives is a constant-fill clear: it reads its descriptor and pattern from USER_DATA_0..7 and writes
 * the pattern to the output. It takes no buffer inputs, which is why it cannot implement vecadd or a reduction --
 * that needs verified ISA from an assembler (Stage 1C). */

/* The 78 dwords the proven generator emits. */
#define NVMTL_PM4_VERIFIED_CLEAR_DWORDS 78u

/* The two NOP dwords phxGfx11DispatchCommands' caller appends (ib_preamble_probe.cpp: packets[pass][78..79] =
 * 0xffff1000). They are NOT part of the packet: the probe writes them so the 320-byte IB ends on a 0xffff1000 NOP
 * pair that a CP may read speculatively past the final DISPATCH_DIRECT. The proven submission length is therefore
 * 80 dwords, and this emitter produces the same 80 -- 78 proven packet dwords plus this proven tail. */
#define NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS 2u
#define NVMTL_PM4_VERIFIED_CLEAR_NOP         0xffff1000u
#define NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS \
    (NVMTL_PM4_VERIFIED_CLEAR_DWORDS + NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS)

/* Where the three inputs land inside the 78 proven dwords. Derived from the packet in
 * tools/upstream34_layout/ib_preamble_packets.h, not counted by hand:
 *
 *   [36] 0xC0027602  SET_SH_REG n=3   -> [37] 0x20C PGM_LO  [38] shader>>8  [39] shader>>40
 *   [58] 0xC0047602  SET_SH_REG n=5   -> [59] 0x240 USER_DATA_0
 *                                        [60] target lo  [61] target hi | 0x100000  [62] 64  [63] 0x1003dfac
 *   [64] 0xC0047602  SET_SH_REG n=5   -> [65] 0x244 USER_DATA_4
 *                                        [66..69] pattern[0..3]
 *
 * The compile-time checks below make a miscounted offset a build failure rather than a GPU hang. They reference
 * the reference table, so they also fail if the table and the offsets ever disagree. */
enum {
    NVMTL_VC_PGM_LO_VALUE  = 38,   /* COMPUTE_PGM_LO  = isa_gpu_va >> 8   */
    NVMTL_VC_PGM_HI_VALUE  = 39,   /* COMPUTE_PGM_HI  = isa_gpu_va >> 40  */
    NVMTL_VC_TARGET_LO     = 60,   /* USER_DATA_0     = target_gpu_va     */
    NVMTL_VC_TARGET_HI     = 61,   /* USER_DATA_1     = target >> 32 | 0x100000 (V# NUM_RECORDS/DST_SEL) */
    NVMTL_VC_PATTERN       = 66,   /* USER_DATA_4..7  = pattern[0..3]     */
    /* The headers and register indices that bracket the parameterised fields. Asserted so an offset that drifts
     * into a header is caught here. */
    NVMTL_VC_PGM_HEADER    = 36,
    NVMTL_VC_PGM_REG       = 37,
    NVMTL_VC_USER0_HEADER  = 58,
    NVMTL_VC_USER0_REG     = 59,
    NVMTL_VC_USER4_HEADER  = 64,
    NVMTL_VC_USER4_REG     = 65,
    NVMTL_VC_DISPATCH      = 73,   /* 0xC0031502 DISPATCH_DIRECT, payload at 74..77 */
    NVMTL_VC_INITIATOR     = 77
};

#define NVMTL_VC_PKT3_SET_SH_REG_N3  0xC0027602u
#define NVMTL_VC_PKT3_SET_SH_REG_N5  0xC0047602u
#define NVMTL_VC_PKT3_DISPATCH       0xC0031502u
#define NVMTL_VC_SH_PGM_LO           0x20Cu
#define NVMTL_VC_SH_USER_DATA_0      0x240u
#define NVMTL_VC_SH_USER_DATA_4      0x244u
#define NVMTL_VC_INITIATOR_PROVEN    0x1u

/* The proven generator's own preconditions, so a caller cannot be handed a shape hardware never saw. */
#define NVMTL_VC_ISA_ALIGN           256u
#define NVMTL_VC_TARGET_ALIGN        16u
#define NVMTL_VC_ISA_BYTES           4096u    /* the ISA region the proven arena reserves */
#define NVMTL_VC_OUTPUT_BYTES        1024u    /* 64 records x 16 bytes, the proven V# */
#define NVMTL_VC_ADDRESS_LIMIT       (1ull << 48)

/* Emit the 80-dword proven IB (78 packet dwords + the 0xffff1000 tail). On any refusal the command buffer's count
 * is left exactly as it was. */
nvmtl_pm4_status nvmtl_pm4_emit_verified_clear(nvmtl_pm4_cmd *c, uint64_t isa_gpu_va, uint64_t target_gpu_va,
                                               const uint32_t pattern[4]);

/* The reference bytes the verified emitter must reproduce, so a test can compare without including the tool header.
 * These are the 78 packet dwords with the three inputs at their zero placeholder. */
extern const uint32_t nvmtl_pm4_verified_clear_reference[NVMTL_PM4_VERIFIED_CLEAR_DWORDS];

/* The proven tail, so a test can assert the submission ends the way the hardware-proven probe ended it. */
extern const uint32_t nvmtl_pm4_verified_clear_tail[NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS];

/* ---- a gfx11 storage-buffer descriptor (V#) ----------------------------------------------------------------------
 *
 * Four dwords, field positions from the gfx11 buffer resource descriptor. Stage 1 binds plain storage buffers;
 * this is the only descriptor kind it builds. Tests decode the fields back out. */
#define NVMTL_VS_NUM_RECORDS_LIMIT 0xFFFFFFFFu

void nvmtl_pm4_buffer_descriptor(uint64_t gpu_va, uint32_t num_records, uint32_t stride_bytes,
                                 uint32_t out[4]);

/* ---- Stage 2C: the GFX11 SQ_BUF_RSRC_WORD0..3 storage-buffer descriptor -------------------------------------------
 *
 * WHAT A DESCRIPTOR IS. A gfx11 buffer resource descriptor is four dwords the shader loads out of memory and
 * hands to a buffer_load/store as the `s[4n-4n+3]` operand. There is no descriptor cache and no hardware set
 * layout: the 16 bytes ARE the descriptor, and the shader reads them from wherever the driver points it.
 *
 * THE FIELDS, and where each one is pinned. Every number below is checked against one of three independent
 * sources, and the unit tests assert all three agree:
 *
 *   (1) THE PROJECT'S OWN HARDWARE-PROVEN V#. The constant-fill clear that has run on this 780M since Stage 1B
 *       carries 0x1003DFAC in SQ_BUF_RSRC_WORD3 (tools/upstream34_layout/ib_preamble_packets.h:80, and the
 *       reference table in nvmtl_pm4_compute.c). Decoding it with the field positions below:
 *         DST_SEL_X/Y/Z/W (bits 0,3,6,9) = 4,5,6,7   -> identity swizzle (the low 12 bits are 0xFAC)
 *         FORMAT (bits 12..18)           = 61        -> the 32-bit unsigned int format
 *         OOB field (bits 28..29)        = 1
 *       That is exactly the descriptor a `uint` storage buffer needs, and it is the only descriptor this path
 *       has ever put in front of real hardware.
 *
 *   (2) THE LIVE COMPILER'S OWN BUILDER. `_ac_build_raw_buffer_descriptor` and `_ac_set_buf_desc_word3` in
 *       /Library/GPUBundles/nvmtl/libvulkan_radeon.dylib are the functions that produce every descriptor this
 *       RADV build gives a shader. Disassembled (otool -tvV -p _ac_build_raw_buffer_descriptor):
 *         word0 = (uint32)address
 *         word1 = (uint16)(address >> 32) | (stride << 16)      -- shrq $0x20 / movzwl / shll $0x9, orl $0x180
 *         word2 = num_records                                    -- movl %r14d, 0x8(%rbx)
 *         word3 = _ac_set_buf_desc_word3(...)                    -- dst_sel | format | oob_select
 *       `_ac_set_buf_desc_word3` builds the swizzle from four tables at bits 0..11, the format at bits 12..18
 *       (`shll $0xc` then `andl $0x3f`), and the OOB field at bits 28..29 (`shll $0x15`, `andl $0x30000000`).
 *       That is the same layout the proven word decodes to, which is why the two agree.
 *
 *   (3) MESA'S NAMES. V_008F0C_GFX11_FORMAT_32_UINT and the four V_008F0C_BUF_WORD0..3 shifts. The header does
 *       NOT restate the OOB_SELECT enum spelling: those names are not in this tree, and a citation this project
 *       cannot back is worse than naming the field by its proven value. What the header pins is the arithmetic:
 *       the three constants must compose exactly the proven word, asserted at compile time below.
 *
 * WHY THE PROVEN CONSTANT IS THE DEFAULT. This path has exactly one descriptor the 780M has accepted, and a
 * wrong descriptor is a GPU fault on the ring that drives the panel. So the builder's output for a 4-byte-element
 * uint storage buffer is asserted equal to the proven 0x1003DFAC at test time: if a field shift ever drifts, the
 * build fails offline instead of the hardware failing live. */
typedef struct {
    uint64_t gpu_va;        /* the buffer's VMID B GPU address (the descriptor's BASE) */
    uint64_t size_bytes;    /* the buffer's length; becomes NUM_RECORDS in elements */
    uint32_t stride_bytes;  /* the element stride; 4 for a uint storage buffer */
} nvmtl_pm4_buf_desc;

/* Build one GFX11 4-dword storage-buffer descriptor for a 32-bit-element buffer. `out[0..3]` are
 * SQ_BUF_RSRC_WORD0..3. Returns NVMTL_PM4_OK, or ARG when the arguments cannot describe a buffer (a zero address, a
 * zero size, a stride that is not 1..4 bytes or is not a multiple of 4 for the element size, or a size that
 * overflows the NUM_RECORDS field). */
nvmtl_pm4_status nvmtl_pm4_write_gfx11_buf_desc(const nvmtl_pm4_buf_desc *b, uint32_t out[4]);

/* The two field values the builder emits for a 32-bit-element storage buffer, and the word they compose.
 *
 * DERIVED FROM THE PROVEN WORD, NOT FROM A REMEMBERED ENUM. 0x1003DFAC is the WORD3 the constant-fill clear has
 * carried on this 780M since Stage 1B (ib_preamble_packets.h:80). Decoding it with the field positions the live
 * builder uses gives:
 *
 *   bits  0..11  0xFAC   DST_SEL_X=4, DST_SEL_Y=5, DST_SEL_Z=6, DST_SEL_W=7   (the identity swizzle)
 *   bits 12..18  0x3D=61 the format field, V_008F0C_GFX11_FORMAT_32_UINT
 *   bits 28..29  1       the OOB_SELECT field
 *
 * The OOB field is named by its VALUE and its provenance rather than by a Mesa enum spelling: the enum's names are
 * not in this tree, and asserting one that has not been read would be a citation this file cannot back. What is
 * certain is that the hardware accepted a descriptor with this field set to 1 for a 32-bit storage buffer, so the
 * builder reproduces exactly that word. */
#define NVMTL_GFX11_FORMAT_32_UINT   61u       /* bits 12..18: the 32-bit unsigned int format */
#define NVMTL_GFX11_OOB_SELECT       1u        /* bits 28..29: the value the proven V# carries */
#define NVMTL_GFX11_DST_SEL_XYZW     0xFACu    /* bits 0..11: DST_SEL 4,5,6,7 */
#define NVMTL_GFX11_WORD3_UINT_BUF   0x1003DFACu  /* the hardware-proven V# for a uint storage buffer */

/* The compile-time proof that the three constants compose the proven word lives beside NVMTL_VC_STATIC_ASSERT,
 * below, because the macro is defined with the verified-clear section. */

/* The GPUVM address width the descriptor's BASE_LO/BASE_HI pair can carry. The hardware walker translates
 * VA[47:12] and the kernel stores mappings as `va_address & kVaMask`, so a high-canonical address
 * (0xFFFF8000_xxxxxxxx) is the SAME mapping as 0x8000_xxxxxxxx. The builder masks with this, exactly as the
 * kernel does, rather than refusing an address the rest of the stack accepts. */
#define NVMTL_PM4_VA_MASK            0x0000FFFFFFFFFFFFull

/* ---- Stage 2C: the Set-0 descriptor table ------------------------------------------------------------------------
 *
 * metal2vulkan turns Metal `[[buffer(N)]]` into `layout(set = 0, binding = N)`, and RADV hands the shader ONE
 * user-data word holding the descriptor set's address. So the driver must materialise the set itself: a table of
 * 4-dword descriptors, binding N at byte offset N*16, living in a VMID B BO.
 *
 * WHERE THE TABLE MUST LIVE is a property of the shader, not a choice. RADV passes the set pointer as a 32-bit
 * value and the shader rebuilds the high half (see nvmtl_native_vmid.h's NVMTL_NATIVE_DESC_PTR_HIGH for the
 * three-line proof from the compiler's own ISA and IR). A table outside that window is a fault, so the encoder
 * refuses to emit one: `desc_table_va` is checked against the shader's declared pointer width before a dword is
 * written.
 *
 * WHAT THE TABLE CONTAINS. Only the bindings the caller actually bound, in binding order. An unbound slot is left
 * zero and is never read: the shader only loads the bindings its SPIR-V declares, and the ABI classifier has
 * already refused any module with an image, sampler, set-2 or address-table binding. */
#define NVMTL_PM4_SET0_MAX_BINDINGS  32u              /* the driver's fixed set-0 buffer band (NVMTL_ABI_NBUF) */
#define NVMTL_PM4_SET0_DESC_BYTES    16u              /* SQ_BUF_RSRC_WORD0..3 */
#define NVMTL_PM4_SET0_TABLE_ALIGN   64u              /* a table is 64-byte aligned in its BO */

/* The high half of a 32-bit descriptor-set pointer. RADV passes the set address in ONE user SGPR and the shader
 * materialises 0xFFFF8000 in the upper half itself, so a table a 32-bit-pointer shader can address always lives at
 * 0xFFFF8000_xxxxxxxx. The proof, from the compiler's own output for vecadd_set0_u32, is in nvmtl_native_vmid.h,
 * which owns the arena rule this constant enforces. */
#define NVMTL_PM4_DESC_PTR_HIGH      0xFFFF8000u

typedef struct {
    /* The buffer bound at this slot. `size_bytes == 0` means the slot is unbound and is written as zeros. */
    uint64_t gpu_va;
    uint64_t size_bytes;
    uint32_t stride_bytes;
} nvmtl_pm4_set0_binding;

typedef struct {
    /* The table's own VMID B address: where the driver will write the 16-byte descriptors. */
    uint64_t table_va;
    /* The shader's declared set-0 pointer width, from the extracted header. 1 = 32-bit (the table must be in the
     * high window), 2 = a full 64-bit GPUVA (anywhere in the arena). */
    uint32_t ptr_sgprs;

    nvmtl_pm4_set0_binding binding[NVMTL_PM4_SET0_MAX_BINDINGS];
    uint32_t n_bindings;      /* how many slots the module declares; the table writes exactly this many */

    /* The scalar push constant that follows the set pointer in user data, when the kernel has one. */
    int      has_scalar;
    uint32_t scalar;

    /* Stage 2D: multi-word push constants after the set pointer. metal2vulkan's translated kernels carry a
     * 48-byte `metal2vulkan_dispatch_region` block (12 uint32 grid words) and RADV packs the members the shader
     * actually reads into consecutive user-data words after the descriptor-set pointer. When n_scalars > 0 this
     * array is used and has_scalar/scalar are ignored; the legacy single-scalar shape is unchanged when
     * n_scalars == 0. */
    uint32_t n_scalars;
    uint32_t scalars[NVMTL_PM4_MAX_USER_DATA];
} nvmtl_pm4_set0_table;

/* The effective number of scalar words a Set-0 table contributes to user data (n_scalars when set, else the
 * legacy has_scalar flag). */
uint32_t nvmtl_pm4_set0_table_n_scalars(const nvmtl_pm4_set0_table *t);

/* The byte size a table for `n_bindings` occupies, rounded to NVMTL_PM4_SET0_TABLE_ALIGN. Never writes. */
uint32_t nvmtl_pm4_set0_table_bytes(uint32_t n_bindings);

/* Write the whole table into caller-owned storage (the CPU mapping of the table BO). `capacity_bytes` must be at
 * least nvmtl_pm4_set0_table_bytes(n_bindings). Every bound slot is validated by nvmtl_pm4_write_gfx11_buf_desc, so
 * an unencodable binding refuses the WHOLE table rather than leaving a half-written one: on any refusal nothing is
 * written at all. Unbound slots are zero-filled. */
nvmtl_pm4_status nvmtl_pm4_write_set0_table(const nvmtl_pm4_set0_table *t, void *storage,
                                            size_t capacity_bytes);

/* The COMPUTE_USER_DATA words a Set-0 dispatch needs: the set pointer in the SGPR the compiler assigned, then the
 * optional scalar. `set0_user_sgpr` comes from the extracted header (nvmtl_gfx1103_*_SET0_USER_SGPR). Returns the
 * number of words written, or 0 on a bad argument or an overflow. This is the (B)-shape counterpart of
 * nvmtl_pm4_build_bda_user_data: it never writes a 64-bit address pair, because RADV does not pass one. */
uint32_t nvmtl_pm4_build_set0_user_data(uint64_t table_va, uint32_t ptr_sgprs, uint32_t set0_user_sgpr,
                                        int has_scalar, uint32_t scalar,
                                        uint32_t out[NVMTL_PM4_MAX_USER_DATA]);

/* Stage 2D: the multi-scalar form. Writes the set pointer (one word for ptr_sgprs == 1, two for 2) followed by
 * `n_scalars` push-constant words, in the order the compiler packed them. Returns the number of words written, or
 * 0 on a bad argument/overflow. The 32-bit pointer rule (high window) applies exactly as for the single scalar. */
uint32_t nvmtl_pm4_build_set0_user_data_words(uint64_t table_va, uint32_t ptr_sgprs, uint32_t set0_user_sgpr,
                                              const uint32_t *scalars, uint32_t n_scalars,
                                              uint32_t out[NVMTL_PM4_MAX_USER_DATA]);

/* ---- Stage 1C: general multi-buffer Wave32 compute dispatch ------------------------------------------------------
 *
 * nvmtl_pm4_emit_compute_dispatch_bda() drives a kernel that takes 64-bit GPUVM buffer-device-addresses in its
 * COMPUTE_USER_DATA registers, which is what RADV/ACO produces for a SPIR-V kernel that uses
 * GL_EXT_buffer_reference with a push-constant block of buffer references. The ISA and the three RSRC words it is
 * given come from tools/radv_isa_extract.c + tools/radv_isa_extract.py, i.e. from the project's own live RADV/ACO
 * compiler, never from a hand-written opcode.
 *
 * The preamble is the hardware-proven gfx1103 one (see nvmtl_pm4_emit_verified_clear and §3B of
 * docs/NATIVE-COMPUTE-BACKEND.md): ACQUIRE_MEM, COMPUTE_START_X/Y/Z, DESTINATION_EN_SE0..3, REQ_CTRL,
 * COMPUTE_USER_ACCUM, COMPUTE_SHADER_CHKSUM and COMPUTE_TMPRING_SIZE are all emitted because the proven packet
 * emits them. Dropping any of them would be an unproven change on the GPU that drives the panel.
 *
 * What differs from the proven clear, and why each difference is required rather than optional:
 *
 *   - COMPUTE_PGM_RSRC1/2/3 come from the compiler, not from the clear's constants. A kernel with more VGPRs or
 *     LDS than the clear needs a different RSRC word; using the clear's would under-allocate registers.
 *   - COMPUTE_NUM_THREAD_X/Y/Z are the kernel's real workgroup size.
 *   - COMPUTE_USER_DATA_0..N carry the caller's BDA pointers and scalars.
 *   - DISPATCH_DIRECT's initiator carries CS_W32_EN (bit 15) because these kernels are Wave32. The proven clear's
 *     initiator is 0x1 because its shader happened to be Wave64-agnostic; a Wave32 kernel without CS_W32_EN would
 *     launch the wrong wave size. This is the ONE initiator bit Stage 1C adds, and it is the bit
 *     docs §0.1 establishes as the only wave-size control on gfx11.
 *
 * The trailing RELEASE_MEM is omitted for the same reason the proven clear omits it: the queue's own fence retires
 * the submission, and an in-IB fence would be an unproven packet on this ring. A caller that needs an in-IB fence
 * gets one from nvmtl_pm4_emit_dispatch() instead, which is the general (unproven-on-hardware) builder.
 *
 * REFUSALS. The encoder refuses, before writing a dword: a non-Wave32 shader; a wave64 NN/MPS shader; an unaligned
 * ISA VA; an empty ISA; an ISA that does not end in s_endpgm (the truncated or mis-parsed case); a zero dispatch or
 * threadgroup dimension; a user-data count over 16; and a user-data count that disagrees with the RSRC2 USER_SGPR
 * field the compiler wrote. */

/* The proven preamble's dwords, so a test can assert the emitter reproduces them and so a reader can see the exact
 * bytes the hardware proved. This is the ACQUIRE_MEM plus the state registers up to (not including) PGM_LO. */
extern const uint32_t nvmtl_pm4_stage1c_preamble[];
extern const uint32_t nvmtl_pm4_stage1c_preamble_dwords;
/* A user-data descriptor for a 64-bit BDA. The encoder splits it into the two COMPUTE_USER_DATA words ACO expects
 * for a buffer-reference push constant: low dword first, high dword second. */
typedef struct {
    uint64_t bda;      /* a 64-bit GPUVM buffer device address */
    uint32_t scalar;   /* a 32-bit push constant that follows the BDA, when present */
} nvmtl_pm4_bda;

/* A Stage 1C dispatch: the kernel, its workgroup shape, the BDA push constants and the grid. */
typedef struct {
    /* The kernel's ISA, exactly as tools/radv_isa_extract.py printed it. `isa_gpu_va` is where the caller mapped
     * those bytes; it must be 256-byte aligned. */
    const uint32_t *isa;
    uint32_t        isa_dwords;
    uint64_t        isa_gpu_va;

    /* The compiler's own configuration words and register counts, from the extracted header. */
    uint32_t        rsrc1;
    uint32_t        rsrc2;
    uint32_t        rsrc3;
    uint32_t        resource_limits;   /* COMPUTE_RESOURCE_LIMITS; 0 is what RADV emits for these kernels */
    uint32_t        wave_size;         /* MUST be 32: this path is the Wave32 path */

    /* Workgroup shape, which becomes COMPUTE_NUM_THREAD_X/Y/Z. */
    uint32_t        tg_size[3];

    /* COMPUTE_USER_DATA_0..N, verbatim, in the order the compiler assigned them. For a kernel taking two BDAs and
     * a count that is {src_lo, src_hi, dst_lo, dst_hi, count}. */
    uint32_t        user_data[NVMTL_PM4_MAX_USER_DATA];
    uint32_t        n_user_data;

    /* The dispatch grid, in workgroups. */
    uint32_t        grid[3];

    /* Whether the shader is an Apple NN/MPS/Espresso kernel. A wave64 NN shader is refused. */
    int             nn_shader;

    /* Optional GFX11 scratch, appended for backward compatibility: all zero keeps the emitted IB byte-identical
     * to the scratch-free Stage 1C stream. When RSRC2.SCRATCH_EN is set OR scratch_bytes_per_wave is non-zero,
     * validation is fail-closed: RSRC2.SCRATCH_EN must be set, scratch_bytes_per_wave must be a non-zero multiple
     * of 256, scratch_va must be non-zero and 256-byte aligned, and scratch_size must yield 1..4095 waves of the
     * encoded stride. The encoder then writes COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI (va >> 8, va >> 40) and
     * COMPUTE_TMPRING_SIZE before the dispatch. */
    uint32_t        scratch_bytes_per_wave;
    uint64_t        scratch_va;
    uint64_t        scratch_size;

    /* Stage 2 P1: indirect dispatch (PKT3_DISPATCH_INDIRECT). When `indirect` is non-zero, the grid is read by
     * the CP from the 3 x uint32 MTLDispatchThreadgroupsIndirectArguments at indirect_va + indirect_offset and
     * `grid` is ignored (zero is the normal value). `indirect_va` is the indirect buffer's VMID B GPU VA: it
     * must be non-zero and 4-byte aligned. `indirect_offset` must be 4-byte aligned and offset + 12 must fit in
     * `indirect_buffer_size` without overflow. `tg_size` must be non-zero and within the GFX11 threadgroup
     * limits. See nvmtl_pm4_validate_indirect(). All zero keeps the emitted stream byte-identical to the direct
     * path. */
    int             indirect;
    uint64_t        indirect_va;
    uint64_t        indirect_buffer_size;
    uint32_t        indirect_offset;
} nvmtl_pm4_stage1c_dispatch;

/* ---- Stage 2 P1: GFX11 indirect compute dispatch -----------------------------------------------------------------
 *
 * The packet sequence is Mesa RADV's GFX11 indirect compute path (radv_cmd_buffer.c: radv_emit_indirect_buffer +
 * radv_emit_dispatch_packets; radeonsi si_compute.c does the same for compute), with every word derived from the
 * tree's sid.h / gfx11 packet table rather than guessed:
 *
 *   SET_BASE (opcode 0x11, sid.h: PKT3_SET_BASE)
 *     header  NVMTL_PKT3_HEADER(0x11, 3) | PKT3_SHADER_TYPE_S(1)   = 0xC0021102
 *     [1]     base_index = 1 (NVMTL_PM4_SET_BASE_BASE_INDEX_INDIRECT; what RADV emits)
 *     [2]     indirect base GPUVA bits 31:3 (word field `address_lo`, low 3 bits reserved/zero)
 *     [3]     indirect base GPUVA bits 63:32 (word field `address_hi`)
 *
 *   DISPATCH_INDIRECT (opcode 0x16, sid.h: PKT3_DISPATCH_INDIRECT)
 *     header  NVMTL_PKT3_HEADER(0x16, 2) | PKT3_SHADER_TYPE_S(1)   = 0xC0011602
 *     [1]     data_offset: byte offset from the BASE_INDEX 1 base to the 3 x uint32 args
 *     [2]     COMPUTE_DISPATCH_INITIATOR
 *
 * The non-MEC form of DISPATCH_INDIRECT (2 payload dwords: offset + initiator) reads the args through the
 * BASE_INDEX 1 base set by SET_BASE; the MEC form instead takes a full 64-bit VA in the dispatch packet itself.
 * This path emits the SET_BASE + offset form, the one a compute ring's PFP/ME front end consumes and the one the
 * task brief specifies. The initiator is COMPUTE_SHADER_EN | FORCE_START_AT_000 | CS_W32_EN = 0x00008005: RADV
 * always sets FORCE_START_AT_000 for an indirect dispatch (no COMPUTE_START_X/Y/Z is programmed) and sets
 * CS_W32_EN for a wave32 shader.
 *
 * ALIGNMENT. SET_BASE's address_lo carries bits [31:3], so the hardware drops the low 3 bits of the base. A
 * descriptor whose VMID B VA is only 4-byte aligned (the API rule) is still encoded without truncation by
 * folding the low 3 bits into data_offset: base = va & ~7, offset = indirect_offset + (va & 7). For every BO the
 * runtime allocates (256-byte aligned) the fold is a no-op. */
#define NVMTL_PM4_SET_BASE_BASE_INDEX_INDIRECT 1u
#define NVMTL_PM4_SET_BASE_BASE_INDEX_MASK     0xFu
#define NVMTL_PM4_INDIRECT_ARGS_BYTES          12u   /* 3 x uint32 MTLDispatchThreadgroupsIndirectArguments */
#define NVMTL_PM4_INDIRECT_ARGS_ALIGN          4u
#define NVMTL_PM4_INDIRECT_BASE_GRANULE        8u    /* SET_BASE address_lo is bits [31:3] */

#define NVMTL_PM4_SET_BASE_INDIRECT_DWORDS     4u    /* header + base_index + addr_lo + addr_hi */
#define NVMTL_PM4_DISPATCH_INDIRECT_DWORDS     3u    /* header + data_offset + initiator */

#define NVMTL_PKT3_SET_BASE_INDIRECT_HEADER \
    (NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_SET_BASE, 3) | NVMTL_PKT3_SHADER_TYPE_BIT)            /* 0xC0021102 */
#define NVMTL_PKT3_DISPATCH_INDIRECT_HEADER \
    (NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_DISPATCH_INDIRECT, 2) | NVMTL_PKT3_SHADER_TYPE_BIT)   /* 0xC0011602 */
#define NVMTL_INIT_INDIRECT_INITIATOR \
    (NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_FORCE_START_AT_000 | NVMTL_INIT_CS_W32_EN) /* 0x00008005 */

/* GFX11 threadgroup limits the indirect path enforces before encoding. RDNA3 (gfx1103) reports
 * maxComputeWorkGroupSize = 1024 x 1024 x 1024 and maxComputeWorkGroupInvocations = 1024. */
#define NVMTL_GFX11_MAX_TG_DIM         1024u
#define NVMTL_GFX11_MAX_TG_INVOCATIONS 1024u

/* Validate an indirect dispatch descriptor without emitting. Checks, in order: non-zero 4-byte-aligned GPU VA;
 * 4-byte-aligned offset; offset + 12 <= buffer_size without overflow; the SET_BASE fold plus offset fits the
 * 32-bit data_offset field; and tg_size[0..2] non-zero, each <= NVMTL_GFX11_MAX_TG_DIM, product <=
 * NVMTL_GFX11_MAX_TG_INVOCATIONS. Returns NVMTL_PM4_OK or NVMTL_PM4_ERR_INDIRECT (never clamps or rounds). */
nvmtl_pm4_status nvmtl_pm4_validate_indirect(uint64_t indirect_va, uint64_t buffer_size, uint32_t offset,
                                             const uint32_t tg_size[3]);

/* Build the COMPUTE_USER_DATA words for a kernel whose push constants are N 64-bit BDAs followed by an optional
 * 32-bit scalar. Writes low/high dwords per BDA in order; returns the number of words written, or 0 on a bad
 * argument or an overflow. This is the exact layout ACO assigns to
 * `layout(push_constant) uniform { Buf A; Buf B; uint count; }`. */
uint32_t nvmtl_pm4_build_bda_user_data(const nvmtl_pm4_bda *bdas, uint32_t n_bdas, int has_scalar,
                                       uint32_t scalar, uint32_t out[NVMTL_PM4_MAX_USER_DATA]);

/* How many dwords a Stage 1C dispatch takes. Never writes. */
uint32_t nvmtl_pm4_stage1c_dwords(const nvmtl_pm4_stage1c_dispatch *d);

/* Validate everything the emitter would consume, without emitting. */
nvmtl_pm4_status nvmtl_pm4_stage1c_validate(const nvmtl_pm4_stage1c_dispatch *d);

/* Emit the Stage 1C dispatch. On any refusal the command buffer's count is left exactly as it was. */
nvmtl_pm4_status nvmtl_pm4_emit_compute_dispatch_bda(nvmtl_pm4_cmd *c, const nvmtl_pm4_stage1c_dispatch *d);

/* The proven preamble's dwords, so a test can assert the emitter reproduces them and so a reader can see the exact
 * bytes the hardware proved. This is the ACQUIRE_MEM plus the state registers up to (not including) PGM_LO. */
extern const uint32_t nvmtl_pm4_stage1c_preamble[];
extern const uint32_t nvmtl_pm4_stage1c_preamble_dwords;

/* ---- Stage 2C: a Set-0 dispatch ----------------------------------------------------------------------------------
 *
 * A Set-0 dispatch is a Stage 1C dispatch whose user data is the descriptor-table pointer instead of three BDAs.
 * Everything else -- the proven preamble, the compiler's RSRC words, the workgroup shape, DISPATCH_DIRECT with
 * CS_W32_EN, the 0xffff1000 tail -- is identical, so the emitter below reuses the exact same body and therefore
 * cannot drift from the kernel the 780M has already retired.
 *
 * The descriptor table itself is NOT written by the encoder: it lives in its own VMID B BO and is filled by
 * nvmtl_pm4_write_set0_table through the BO's CPU mapping. Keeping the two apart is what lets the table be written
 * once and reused across every dispatch in a batch, which is the whole point of the BO pool (Stage 2C). */
typedef struct {
    /* The Stage 1C dispatch fields: ISA, RSRC words, workgroup shape, grid. `user_data`/`n_user_data` are IGNORED
     * and rebuilt from `table` below, so a caller cannot accidentally pass a BDA layout to a Set-0 kernel. */
    nvmtl_pm4_stage1c_dispatch d;
    nvmtl_pm4_set0_table         table;
} nvmtl_pm4_set0_dispatch;

/* Validate a Set-0 dispatch without emitting. Checks everything nvmtl_pm4_stage1c_validate checks, plus that the
 * table's pointer width and placement agree with the shader's declared set-0 ABI, that the binding count matches
 * what the module declares, and that the resulting user-data count equals RSRC2.USER_SGPR (2 for the Stage 2C
 * kernels: one set pointer plus one scalar). */
nvmtl_pm4_status nvmtl_pm4_set0_validate(const nvmtl_pm4_set0_dispatch *d);

/* How many dwords a Set-0 dispatch takes. Never writes. */
uint32_t nvmtl_pm4_set0_dwords(const nvmtl_pm4_set0_dispatch *d);

/* Emit one Set-0 dispatch: the proven preamble, the state, the descriptor-table pointer as user data, and
 * DISPATCH_DIRECT. On any refusal the command buffer's count is left exactly as it was. */
nvmtl_pm4_status nvmtl_pm4_emit_compute_dispatch_set0(nvmtl_pm4_cmd *c, const nvmtl_pm4_set0_dispatch *d);


/* ---- Stage 2 Phase 1: the multi-dispatch single-IB batch engine ---------------------------------------------------
 *
 * Stage 1C emits ONE dispatch per IB: a preamble, the state, one DISPATCH_DIRECT and the 0xffff1000 tail. A chain of
 * dependent kernels (C = A + B, then D = C + B, or a reduction over C) would then need one submit and one fence
 * wait per step. The batch engine puts N dispatches in a SINGLE IB behind ONE submit:
 *
 *   [proven 36-dword preamble]  emitted ONCE
 *   dispatch 0                  state + USER_DATA + DISPATCH_DIRECT
 *   [EVENT_WRITE CS_PARTIAL_FLUSH][ACQUIRE_MEM 0xC381]     when a barrier is requested before dispatch 1
 *   dispatch 1                  ...
 *   ...
 *   [0xffff1000 NOP pair]       emitted ONCE, at the very end
 *
 * WHAT IS UNPROVEN. The 36-dword preamble and the per-dispatch state/DISPATCH_DIRECT shape are the bytes hardware
 * proved in Stage 1B/1C. The inter-dispatch EVENT_WRITE + ACQUIRE_MEM pair is a NEW packet on this ring and has NOT
 * been run on the 780M: Stage 2 Phase 1 is offline only. The pair's encoding is Mesa's, cross-checked field by field
 * in the header comment above, and the CP packet walk gate validates it structurally. The dependent-chain data
 * visibility it provides is proved bit-for-bit only by a Phase 2 hardware run, which needs explicit owner approval.
 *
 * Every dispatch is validated by nvmtl_pm4_stage1c_validate() before a dword is written, so all the Stage 1C
 * refusals (wave32, s_endpgm, 256-byte alignment, non-zero dims, USER_SGPR agreement) apply to every dispatch in a
 * batch. A refused append leaves the batch exactly as it was; a refused batch leaves the caller's buffer untouched.
 *
 * THE `same_pipeline` FAST PATH. When consecutive dispatches bind the exact same ISA VA, RSRC1/2/3 and
 * NUM_THREAD_X/Y/Z, re-writing COMPUTE_PGM_* and RSRC1/2/3 is redundant: the CP already holds them. The encoder
 * skips those writes and still rewrites every COMPUTE_USER_DATA_* word and the DISPATCH_DIRECT. The caller asks for
 * it explicitly (the batch remembers the last dispatch's pipeline identity, and `same_pipeline` is checked against
 * it, so a caller cannot silently skip a state write for a DIFFERENT pipeline). A pipeline switch always writes the
 * full state.
 *
 * The batch is a small, deterministic state machine: begin -> append* -> end. `nvmtl_pm4_batch_end` is the gate: it
 * appends the proven tail, checks the length against the capacity, and runs nvmtl_pm4_validate_ib over the WHOLE
 * emitted region. If any of that fails the caller's buffer is left exactly as it was before begin(). */

/* The batch's view of one dispatch: the Stage 1C dispatch plus the barrier and fast-path requests. */
typedef struct {
    nvmtl_pm4_stage1c_dispatch d;

    /* Emit EVENT_WRITE(CS_PARTIAL_FLUSH) + ACQUIRE_MEM BEFORE this dispatch, so it observes the previous dispatch's
     * stores. Meaningless (and ignored) on the first dispatch: there is nothing before it in the IB. */
    int need_barrier;

    /* Skip the redundant COMPUTE_PGM and RSRC writes when this dispatch's pipeline identity equals the previous
     * dispatch's. The encoder verifies the identity itself; a mismatch writes the full state regardless. */
    int same_pipeline;
} nvmtl_pm4_bda_dispatch;

#define NVMTL_PM4_BATCH_MAX_DISPATCHES 256u

typedef enum {
    NVMTL_BATCH_IDLE = 0,     /* begin() not called, or end()/abort() already ran */
    NVMTL_BATCH_OPEN = 1      /* between begin() and end() */
} nvmtl_pm4_batch_state;

typedef struct {
    nvmtl_pm4_cmd       cmd;                 /* the command buffer the batch appends to */
    nvmtl_pm4_batch_state state;

    uint32_t            start_dwords;        /* cmd.count_dwords when begin() ran; the rollback point */
    uint32_t            n_dispatches;

    /* The previous dispatch's pipeline identity, for the same_pipeline fast path. Valid once n_dispatches > 0. */
    int                 have_prev;
    uint64_t            prev_isa_gpu_va;
    uint32_t            prev_rsrc1, prev_rsrc2, prev_rsrc3;
    uint32_t            prev_resource_limits;
    uint32_t            prev_tg[3];
    /* The scratch state is part of the pipeline identity: a same_pipeline skip_state fast path must not reuse a
     * different scratch base or size. */
    uint32_t            prev_scratch_bytes_per_wave;
    uint64_t            prev_scratch_va;
    uint64_t            prev_scratch_size;
} nvmtl_pm4_batch;

/* Open a batch over caller-owned storage. Emits the proven 36-dword preamble once. On any refusal the command
 * buffer's count is left exactly as it was and the batch stays IDLE. */
nvmtl_pm4_status nvmtl_pm4_batch_begin(nvmtl_pm4_batch *b, uint32_t *dst, size_t cap_dwords);

/* Append one dispatch. `need_barrier` emits EVENT_WRITE(CS_PARTIAL_FLUSH) + ACQUIRE_MEM first (ignored on the first
 * dispatch). The same_pipeline fast path is taken only when `same_pipeline` is non-zero AND the pipeline identity
 * matches the previous dispatch's. Returns NVMTL_PM4_OK or the exact refusal; on refusal nothing is written. */
nvmtl_pm4_status nvmtl_pm4_batch_append_dispatch_bda(nvmtl_pm4_batch *b, const nvmtl_pm4_bda_dispatch *d,
                                                     int need_barrier);

/* Close the batch: append the proven 0xffff1000 tail, verify out_dwords <= cap_dwords, and run the mandatory CP
 * packet-walk gate (nvmtl_pm4_validate_ib) over the whole IB. On any failure the command buffer is rolled back to
 * its state before begin() and the batch is left IDLE, so a caller can never submit a stream that failed the gate. */
nvmtl_pm4_status nvmtl_pm4_batch_end(nvmtl_pm4_batch *b, size_t *out_dwords);

/* Abandon an open batch: roll the command buffer back to its pre-begin() count. Safe on an IDLE batch (no-op). */
void nvmtl_pm4_batch_abort(nvmtl_pm4_batch *b);

/* How many dwords one appended dispatch will take, including its optional barrier. Never writes. Used to size a
 * buffer exactly; the batch itself re-checks on every append. */
uint32_t nvmtl_pm4_batch_dispatch_dwords(const nvmtl_pm4_bda_dispatch *d, int need_barrier, int skip_state);

/* Append one Set-0 dispatch to an open batch. The preamble and the tail are still emitted once by begin()/end(),
 * so a chain of Set-0 dispatches shares them exactly as the BDA chain does. The barrier and same_pipeline arguments
 * mean what they mean for the BDA append, and the same identity check decides the fast path. */
nvmtl_pm4_status nvmtl_pm4_batch_append_dispatch_set0(nvmtl_pm4_batch *b, const nvmtl_pm4_set0_dispatch *d,
                                                      int need_barrier, int same_pipeline);

/* ---- the CP packet-walk gate --------------------------------------------------------------------------------------
 *
 * Decodes a whole IB with the CP's own packet rules and refuses anything that is not a well-formed type-3 stream
 * ending on the proven 0xffff1000 terminator. Stage 1B hung because a mis-patched header decoded as a PKT0 NOP with
 * a 546-dword count; this walk is the gate that makes that shape impossible to submit.
 *
 * It validates, structurally:
 *   - every packet header is type 3 (a type 0/2 filler is accepted only as the proven NOP padding, never mid-IB);
 *   - every packet's declared count fits inside the IB;
 *   - DISPATCH_DIRECT (0x15) carries exactly 4 payload dwords and its initiator has CS_W32_EN when wave32 is asked;
 *   - SET_BASE (0x11) carries exactly 3 payload dwords, BASE_INDEX 1, a zero low-3-bit address_lo and a non-zero
 *     address;
 *   - DISPATCH_INDIRECT (0x16) carries exactly 2 payload dwords, follows a SET_BASE, has a 4-byte-aligned
 *     data_offset and an initiator with COMPUTE_SHADER_EN and CS_W32_EN set;
 *   - EVENT_WRITE (0x46) carries exactly 1 payload dword and, when it is a CS_PARTIAL_FLUSH, that the event type
 *     and index are the values this file derives;
 *   - ACQUIRE_MEM (0x58) carries exactly 7 payload dwords;
 *   - the IB ends on the two-dword 0xffff1000 terminator.
 *
 * Returns NVMTL_PM4_OK when the whole stream walks cleanly, or NVMTL_PM4_ERR_STATE when it does not. `*bad_at`
 * (when non-NULL) receives the dword index the walk refused, or the IB length when the walk ran off the end. */
nvmtl_pm4_status nvmtl_pm4_validate_ib(const uint32_t *ib, size_t dwords, size_t *bad_at);

/* ---- transport ---------------------------------------------------------------------------------------------------
 *
 * Five operations, mapped one-to-one onto R3nUserClient (bo_create / gem_va / ctx_create / submit_cs / wait_seq).
 * The encoder never sees either implementation. Stage 1 ships the mock; the r3n adapter is compiled and
 * type-checked but is not invoked by any test. */

typedef enum {
    NVMTL_PM4_IP_GFX     = 0,
    NVMTL_PM4_IP_COMPUTE = 1,
    NVMTL_PM4_IP_SDMA    = 2
} nvmtl_pm4_ip_type;

typedef struct nvmtl_pm4_transport {
    /* Allocate a BO. Fills handle, the GPU VA it was mapped at, and the rounded size. */
    int (*bo_alloc)(void *ctx, uint64_t size, uint32_t align, uint32_t domain,
                    uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size);
    int (*bo_free)(void *ctx, uint32_t handle);
    int (*ctx_create)(void *ctx, uint32_t *ctx_id);
    /* Submit one IB on the given IP. Fills the sequence number. */
    int (*submit_ib)(void *ctx, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                     nvmtl_pm4_ip_type ip, uint64_t *seqno);
    /* Wait for `seqno`. Sets *retired to 1 when it retired, 0 on timeout. */
    int (*wait_seq)(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired);
    void *ctx;
} nvmtl_pm4_transport;

/* ---- the in-memory mock transport ---------------------------------------------------------------------------------
 *
 * Captures every emitted PM4 dword, every BO allocation and its VA, and every fence sequence, so a test can assert
 * on the exact bytes. No device, no kernel, no IOKit. */
#define NVMTL_MOCK_MAX_BOS   16
#define NVMTL_MOCK_MAX_CMDS  4096
#define NVMTL_MOCK_VA_BASE   0x0000000100000000ull   /* 4 GiB: clear of any real aperture */
#define NVMTL_MOCK_VA_STRIDE 0x0000000000100000ull   /* 1 MiB between allocations */

typedef struct {
    uint32_t handle;
    uint64_t size;
    uint64_t gpu_va;
    uint32_t domain;
    int      live;
} nvmtl_mock_bo;

typedef struct {
    nvmtl_mock_bo bos[NVMTL_MOCK_MAX_BOS];
    uint32_t      n_bos;

    uint32_t      captured[NVMTL_MOCK_MAX_CMDS];
    uint32_t      n_captured;
    int           capture_overflow;

    uint64_t      last_ib_va;
    uint32_t      last_ib_dwords;
    nvmtl_pm4_ip_type last_ip;
    uint32_t      n_submits;

    uint64_t      next_seqno;
    uint64_t      retired_seqno;

    /* Fault injection. When set, the matching call returns 0 (failure) without doing anything. */
    int           fail_bo_alloc;
    int           fail_submit;
    int           fail_wait;

    int           ctx_created;
    uint32_t      ctx_id;
} nvmtl_mock_transport;

void nvmtl_mock_init(nvmtl_mock_transport *m);
nvmtl_pm4_transport nvmtl_mock_ops(nvmtl_mock_transport *m);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_PM4_COMPUTE_H */
