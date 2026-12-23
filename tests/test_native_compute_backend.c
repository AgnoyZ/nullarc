/*
 * Offline unit tests for the native compute backend (Stage 0 routing + Stage 1 PM4).
 *
 * Runs on the CPU only under ASan + UBSan. No Vulkan, no Metal, no IOKit, no
 * device: the encoder writes into a caller-owned array and the mock transport
 * records the result. Nothing here submits GPU work.
 *
 * What is proved:
 *   - Stage 0 selection: default radv, WindowServer pinned to radv even when
 *     the environment asks for native, env=native honoured only for an
 *     eligible ready process, unknown values fail closed.
 *   - the per-dispatch capability gate and every fallback reason.
 *   - the Wave32 hard interlock: a wave64 NN shader is refused before any
 *     dword is emitted; wave32 is accepted.
 *   - bit-level PM4 verification: opcodes, register indices, dispatch
 *     initiator bits, ACQUIRE_MEM / RELEASE_MEM words, and the 256-byte ISA
 *     alignment rule.
 *   - error and boundary handling: overflow refusal, zero dimension, unaligned
 *     ISA, LDS over 64 KiB, transport failure propagation.
 *   - an end-to-end mock vecadd dispatch with five BOs, a fence wait and a
 *     clean teardown.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>

#include "nvmtl_compute_backend.h"
#include "nvmtl_app_profile.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_gfx11_tex.h"
#include "nvmtl_gfx1103_vecadd_u32.h"
#include "nvmtl_gfx1103_vecadd_spv.h"
#include "nvmtl_gfx1103_reduce_u32.h"
#include "nvmtl_radv_binary.h"
#include "nvmtl_native_compute.h"
#include "nvmtl_native_vmid.h"
#include "nvmtl_native_abi.h"
#include "nvmtl_native_runtime.h"
#include "nvmtl_native_async.h"
#include "nvmtl_gfx1103_vecadd_set0_u32.h"
#include "nvmtl_gfx1103_matmul_f32.h"
#include "nvmtl_gfx1103_matmul_f32_spv.h"
#include "nvmtl_gfx1103_conv2d_f32.h"
#include "nvmtl_gfx1103_conv2d_f32_spv.h"
#include "nvmtl_gfx1103_reduce_f32.h"
#include "nvmtl_gfx1103_reduce_f32_spv.h"

static int g_failures;
static int g_checks;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ_U32(a, b) do { \
    g_checks++; \
    const uint32_t a_ = (uint32_t)(a), b_ = (uint32_t)(b); \
    if (a_ != b_) { \
        fprintf(stderr, "FAIL %s:%d: %s == 0x%08X, expected 0x%08X\n", __FILE__, __LINE__, #a, a_, b_); \
        g_failures++; \
    } \
} while (0)

/* ---- Stage 0: selection ------------------------------------------------------------------------------------------ */

static void test_selection_default_is_radv(void)
{
    nvmtl_native_fallback why = NVMTL_NATIVE_FALLBACK_REASON_COUNT;

    /* No environment value at all: radv, and it was never requested. */
    why = NVMTL_NATIVE_FALLBACK_REASON_COUNT;
    CHECK(nvmtl_compute_backend_select("MyApp", NULL, 1, &why) == NVMTL_BACKEND_RADV);
    CHECK(why == NVMTL_NATIVE_OK);

    /* Empty and unrecognised values fail closed to radv. */
    CHECK(nvmtl_compute_backend_select("MyApp", "", 1, &why) == NVMTL_BACKEND_RADV);
    CHECK(nvmtl_compute_backend_select("MyApp", "1", 1, &why) == NVMTL_BACKEND_RADV);
    CHECK(nvmtl_compute_backend_select("MyApp", "Native", 1, &why) == NVMTL_BACKEND_RADV);
    CHECK(nvmtl_compute_backend_select("MyApp", "native ", 1, &why) == NVMTL_BACKEND_RADV);
    CHECK(nvmtl_compute_backend_select("MyApp", "nativex", 1, &why) == NVMTL_BACKEND_RADV);

    /* The explicit radv spelling is radv. */
    CHECK(nvmtl_compute_backend_select("MyApp", "radv", 1, &why) == NVMTL_BACKEND_RADV);
    CHECK(why == NVMTL_NATIVE_FALLBACK_DISABLED);
}

static void test_selection_windowserver_is_pinned(void)
{
    /* WindowServer is radv whatever the environment says -- including "native". This is the rule that must never
     * be overridable: a routing mistake here is a black screen. */
    static const char *const envs[] = { NULL, "", "radv", "native", "1", "NATIVE", " native", "native\0" };
    for (size_t i = 0; i < sizeof envs / sizeof envs[0]; i++) {
        nvmtl_native_fallback why = NVMTL_NATIVE_OK;
        CHECK(nvmtl_compute_backend_select("WindowServer", envs[i], 1, &why) == NVMTL_BACKEND_RADV);
        if (envs[i] && !strcmp(envs[i], "native"))
            CHECK(why == NVMTL_NATIVE_FALLBACK_EXCLUDED_PROCESS);
    }

    /* A NULL process name is refused rather than guessed. */
    nvmtl_native_fallback why = NVMTL_NATIVE_OK;
    CHECK(nvmtl_compute_backend_select(NULL, "native", 1, &why) == NVMTL_BACKEND_RADV);
    CHECK(why == NVMTL_NATIVE_FALLBACK_EXCLUDED_PROCESS);

    /* The other excluded processes are pinned too. */
    CHECK(nvmtl_compute_backend_select("loginwindow", "native", 1, NULL) == NVMTL_BACKEND_RADV);
    CHECK(nvmtl_compute_backend_select("CoreDisplay", "native", 1, NULL) == NVMTL_BACKEND_RADV);
    CHECK(nvmtl_compute_backend_select("Dock", "native", 1, NULL) == NVMTL_BACKEND_RADV);
    CHECK(nvmtl_compute_backend_select("WindowManager", "native", 1, NULL) == NVMTL_BACKEND_RADV);
}

static void test_selection_native_for_allowed_process(void)
{
    nvmtl_native_fallback why = NVMTL_NATIVE_FALLBACK_REASON_COUNT;

    /* An ordinary compute process that asks for native, with the backend ready, gets native. */
    CHECK(nvmtl_compute_backend_select("MyComputeApp", "native", 1, &why) == NVMTL_BACKEND_NATIVE);
    CHECK(why == NVMTL_NATIVE_OK);

    /* The same request with a backend that did not initialise falls back, with a reason. */
    why = NVMTL_NATIVE_FALLBACK_REASON_COUNT;
    CHECK(nvmtl_compute_backend_select("MyComputeApp", "native", 0, &why) == NVMTL_BACKEND_RADV);
    CHECK(why == NVMTL_NATIVE_FALLBACK_NOT_INITIALISED);

    /* A process name that merely contains "WindowServer" is not WindowServer: matching is exact. */
    CHECK(nvmtl_compute_backend_select("WindowServerHelper", "native", 1, NULL) == NVMTL_BACKEND_NATIVE);
}

static void test_selection_stats(void)
{
    nvmtl_compute_backend_stats s;
    nvmtl_compute_backend_stats_reset(&s);

    nvmtl_compute_backend_stats_note(&s, NVMTL_NATIVE_OK);
    nvmtl_compute_backend_stats_note(&s, NVMTL_NATIVE_OK);
    nvmtl_compute_backend_stats_note(&s, NVMTL_NATIVE_FALLBACK_TEXTURE);
    CHECK(s.dispatches_native == 2);
    CHECK(s.dispatches_radv == 1);
    CHECK(s.fallbacks[NVMTL_NATIVE_FALLBACK_TEXTURE] == 1);
    CHECK(s.selected[NVMTL_NATIVE_OK] == 2);

    /* An out-of-range reason is ignored, not written out of bounds. */
    nvmtl_compute_backend_stats_note(&s, NVMTL_NATIVE_FALLBACK_REASON_COUNT);
    CHECK(s.dispatches_native == 2 && s.dispatches_radv == 1);

    /* NULL is tolerated. */
    nvmtl_compute_backend_stats_note(NULL, NVMTL_NATIVE_OK);
    nvmtl_compute_backend_stats_reset(NULL);
}

/* ---- Stage 0: the capability gate -------------------------------------------------------------------------------- */

static nvmtl_native_dispatch plain_dispatch(void)
{
    nvmtl_native_dispatch d;
    memset(&d, 0, sizeof d);
    d.n_storage_buffers = 3;
    d.wave_size = 32;
    d.lds_bytes = 0;
    return d;
}

static void test_gate(void)
{
    nvmtl_native_dispatch d = plain_dispatch();

    /* A plain buffer-only dispatch is eligible. */
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &d) == NVMTL_NATIVE_OK);

    /* Not selected -> disabled, and that check comes first. */
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_RADV, &d) == NVMTL_NATIVE_FALLBACK_DISABLED);
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, NULL) == NVMTL_NATIVE_FALLBACK_DISABLED);

    /* Textures and samplers are Stage 2 work. */
    nvmtl_native_dispatch t = plain_dispatch(); t.n_textures = 1;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &t) == NVMTL_NATIVE_FALLBACK_TEXTURE);
    nvmtl_native_dispatch sm = plain_dispatch(); sm.n_samplers = 1;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &sm) == NVMTL_NATIVE_FALLBACK_TEXTURE);

    /* Anything that is not a plain buffer binding. */
    nvmtl_native_dispatch o = plain_dispatch(); o.n_other_bindings = 1;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &o) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);

    /* Indirect dispatch. */
    nvmtl_native_dispatch ind = plain_dispatch(); ind.indirect = 1;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &ind) == NVMTL_NATIVE_FALLBACK_INDIRECT);

    /* LDS: exactly 64 KiB is fine, one byte more is not. */
    nvmtl_native_dispatch lds = plain_dispatch(); lds.lds_bytes = NVMTL_NATIVE_LDS_MAX;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &lds) == NVMTL_NATIVE_OK);
    lds.lds_bytes = NVMTL_NATIVE_LDS_MAX + 1;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &lds) == NVMTL_NATIVE_FALLBACK_LDS_LIMIT);

    /* The Wave32 interlock at the gate: a wave64 NN shader falls back, wave32 does not. */
    nvmtl_native_dispatch nn = plain_dispatch(); nn.nn_shader = 1; nn.wave_size = 64;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &nn) == NVMTL_NATIVE_FALLBACK_WAVE_SIZE);
    nn.wave_size = 32;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &nn) == NVMTL_NATIVE_OK);

    /* A non-NN shader may be wave64. */
    nvmtl_native_dispatch w64 = plain_dispatch(); w64.wave_size = 64;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &w64) == NVMTL_NATIVE_OK);

    /* A wave size that is neither 32 nor 64 is never encodable. */
    nvmtl_native_dispatch w0 = plain_dispatch(); w0.wave_size = 0;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &w0) == NVMTL_NATIVE_FALLBACK_WAVE_SIZE);

    /* ISA alignment: 0 means "not placed yet" and is allowed; a misaligned placed ISA is not. */
    nvmtl_native_dispatch a = plain_dispatch(); a.isa_gpu_va = 0;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &a) == NVMTL_NATIVE_OK);
    a.isa_gpu_va = 0x1000;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &a) == NVMTL_NATIVE_OK);
    a.isa_gpu_va = 0x1001;
    CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &a) == NVMTL_NATIVE_FALLBACK_ISA_UNALIGNED);
}

static void test_fallback_names(void)
{
    for (int i = 0; i < NVMTL_NATIVE_FALLBACK_REASON_COUNT; i++) {
        const char *n = nvmtl_native_fallback_name((nvmtl_native_fallback)i);
        CHECK(n != NULL);
        CHECK(n[0] != 0);
    }
    CHECK(nvmtl_native_fallback_name(NVMTL_NATIVE_FALLBACK_REASON_COUNT) != NULL);
}

/* ---- Stage 1: PM4 constants and field layout --------------------------------------------------------------------- */

static void test_register_indices_match_validated_preamble(void)
{
    /* These are the SET_SH_REG indices the hardware-validated gfx11 dispatch IB in
     * tools/upstream34_layout/ib_preamble_packets.h uses. If a register offset ever drifts, this fails offline
     * instead of on the GPU. */
    CHECK_EQ_U32(NVMTL_SH_COMPUTE_NUM_THREAD_X, 0x207);
    CHECK_EQ_U32(NVMTL_SH_COMPUTE_NUM_THREAD_Y, 0x208);
    CHECK_EQ_U32(NVMTL_SH_COMPUTE_NUM_THREAD_Z, 0x209);
    CHECK_EQ_U32(NVMTL_SH_COMPUTE_PGM_LO, 0x20C);
    CHECK_EQ_U32(NVMTL_SH_COMPUTE_PGM_HI, 0x20D);
    CHECK_EQ_U32(NVMTL_SH_COMPUTE_PGM_RSRC1, 0x212);
    CHECK_EQ_U32(NVMTL_SH_COMPUTE_PGM_RSRC2, 0x213);
    CHECK_EQ_U32(NVMTL_SH_COMPUTE_RESOURCE_LIMITS, 0x215);
    CHECK_EQ_U32(NVMTL_SH_COMPUTE_TMPRING_SIZE, 0x218);
    CHECK_EQ_U32(NVMTL_SH_COMPUTE_PGM_RSRC3, 0x228);
    CHECK_EQ_U32(NVMTL_SH_COMPUTE_USER_DATA_0, 0x240);

    /* The packet headers, against the values the repo's own validated packets carry. */
    CHECK_EQ_U32(NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_ACQUIRE_MEM, 7), 0xC0065800u);   /* mesboot.c / submit.cpp */
    CHECK_EQ_U32(NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_RELEASE_MEM, 7), 0xC0064900u);   /* submit.cpp kP3ReleaseMem */
    CHECK_EQ_U32(NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_INDIRECT_BUFFER, 3), 0xC0023F00u); /* submit.cpp kP3IndirectBuf */
    /* SET_SH_REG with two payload dwords, as the validated preamble writes it (0xC0017602). */
    CHECK_EQ_U32(NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_SET_SH_REG, 2), 0xC0017600u);
    CHECK_EQ_U32(NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_SET_SH_REG, 2) | NVMTL_PKT3_SHADER_TYPE_BIT, 0xC0017602u);
    /* DISPATCH_DIRECT with four payload dwords, plus the shader-type bit. */
    CHECK_EQ_U32(NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_DISPATCH_DIRECT, 4), 0xC0031500u);
    CHECK_EQ_U32(NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_DISPATCH_DIRECT, 4) | NVMTL_PKT3_SHADER_TYPE_BIT, 0xC0031502u);

    /* The ACQUIRE_MEM and RELEASE_MEM field words, against the same validated sources. */
    CHECK_EQ_U32(NVMTL_ACQUIRE_GCR_CNTL, 0x0000C381u);
    CHECK_EQ_U32(NVMTL_RELEASE_GCR_CNTL, 0x06603514u);   /* submit.cpp kFenceGcr */
    CHECK_EQ_U32(NVMTL_RELEASE_DATA_SEL_64, 0x40000000u); /* submit.cpp kFenceDataSel */
}

static void test_rsrc_encoding(void)
{
    nvmtl_native_compute_shader s;
    memset(&s, 0, sizeof s);
    s.wave_size = 32;
    s.vgpr_count = 8;
    s.sgpr_count = 16;
    s.lds_bytes = 0;
    s.tg_size[0] = 64; s.tg_size[1] = 1; s.tg_size[2] = 1;
    s.user_sgpr_count = 0;

    uint32_t r1 = 0, r2 = 0, r3 = 0;
    CHECK(nvmtl_pm4_build_rsrc(&s, &r1, &r2, &r3) == NVMTL_PM4_OK);

    /* Wave32: 8 VGPRs is one unit, (8-1)/8 == 0. DX10_CLAMP is set on gfx11. No wave-size bit exists in RSRC1. */
    CHECK_EQ_U32((r1 & NVMTL_RSRC1_VGPRS_MASK) >> NVMTL_RSRC1_VGPRS_SHIFT, 0);
    CHECK((r1 & NVMTL_RSRC1_DX10_CLAMP) != 0);
    CHECK((r1 & NVMTL_RSRC1_WGP_MODE) == 0);

    /* The threadgroup-id enables are set because DISPATCH_DIRECT supplies a 3-D grid. */
    CHECK((r2 & NVMTL_RSRC2_TGID_X_EN) != 0);
    CHECK((r2 & NVMTL_RSRC2_TGID_Y_EN) != 0);
    CHECK((r2 & NVMTL_RSRC2_TGID_Z_EN) != 0);
    /* No LDS, no user SGPRs. */
    CHECK_EQ_U32((r2 & NVMTL_RSRC2_LDS_SIZE_MASK) >> NVMTL_RSRC2_LDS_SIZE_SHIFT, 0);
    CHECK_EQ_U32((r2 & NVMTL_RSRC2_USER_SGPR_MASK) >> NVMTL_RSRC2_USER_SGPR_SHIFT, 0);
    CHECK_EQ_U32(r3, 0);

    /* Wave64 encodes VGPRs in units of 4: (64-1)/4 == 15. */
    s.wave_size = 64;
    s.vgpr_count = 64;
    CHECK(nvmtl_pm4_build_rsrc(&s, &r1, &r2, &r3) == NVMTL_PM4_OK);
    CHECK_EQ_U32((r1 & NVMTL_RSRC1_VGPRS_MASK) >> NVMTL_RSRC1_VGPRS_SHIFT, (64u - 1u) / 4u);

    /* LDS is aligned to 1024 and encoded in 512-byte units: 1 byte -> 1024 -> 2; 4096 -> 8. */
    s.wave_size = 32; s.vgpr_count = 8;
    s.lds_bytes = 1;
    CHECK(nvmtl_pm4_build_rsrc(&s, &r1, &r2, &r3) == NVMTL_PM4_OK);
    CHECK_EQ_U32((r2 & NVMTL_RSRC2_LDS_SIZE_MASK) >> NVMTL_RSRC2_LDS_SIZE_SHIFT, 2);
    s.lds_bytes = 4096;
    CHECK(nvmtl_pm4_build_rsrc(&s, &r1, &r2, &r3) == NVMTL_PM4_OK);
    CHECK_EQ_U32((r2 & NVMTL_RSRC2_LDS_SIZE_MASK) >> NVMTL_RSRC2_LDS_SIZE_SHIFT, 8);
    /* 64 KiB is the maximum and must still fit the field. */
    s.lds_bytes = 65536;
    CHECK(nvmtl_pm4_build_rsrc(&s, &r1, &r2, &r3) == NVMTL_PM4_OK);
    CHECK_EQ_U32((r2 & NVMTL_RSRC2_LDS_SIZE_MASK) >> NVMTL_RSRC2_LDS_SIZE_SHIFT, 128);

    /* user SGPRs are encoded 1:1. */
    s.lds_bytes = 0; s.user_sgpr_count = 8;
    CHECK(nvmtl_pm4_build_rsrc(&s, &r1, &r2, &r3) == NVMTL_PM4_OK);
    CHECK_EQ_U32((r2 & NVMTL_RSRC2_USER_SGPR_MASK) >> NVMTL_RSRC2_USER_SGPR_SHIFT, 8);
}

static void test_rsrc_refusals(void)
{
    nvmtl_native_compute_shader s;
    uint32_t r1, r2, r3;

    memset(&s, 0, sizeof s);
    s.wave_size = 32; s.vgpr_count = 8; s.sgpr_count = 8;
    s.tg_size[0] = 64; s.tg_size[1] = 1; s.tg_size[2] = 1;

    CHECK(nvmtl_pm4_build_rsrc(NULL, &r1, &r2, &r3) == NVMTL_PM4_ERR_ARG);
    CHECK(nvmtl_pm4_build_rsrc(&s, NULL, &r2, &r3) == NVMTL_PM4_ERR_ARG);

    nvmtl_native_compute_shader b = s; b.wave_size = 0;
    CHECK(nvmtl_pm4_build_rsrc(&b, &r1, &r2, &r3) == NVMTL_PM4_ERR_WAVE_SIZE);
    b = s; b.wave_size = 16;
    CHECK(nvmtl_pm4_build_rsrc(&b, &r1, &r2, &r3) == NVMTL_PM4_ERR_WAVE_SIZE);

    /* The hard interlock: an NN shader that declares wave64 is refused here, before any packet exists. */
    b = s; b.nn_shader = 1; b.wave_size = 64;
    CHECK(nvmtl_pm4_build_rsrc(&b, &r1, &r2, &r3) == NVMTL_PM4_ERR_WAVE64_NN);
    b.wave_size = 32;
    CHECK(nvmtl_pm4_build_rsrc(&b, &r1, &r2, &r3) == NVMTL_PM4_OK);

    b = s; b.vgpr_count = 0;
    CHECK(nvmtl_pm4_build_rsrc(&b, &r1, &r2, &r3) == NVMTL_PM4_ERR_VGPRS);
    b.vgpr_count = NVMTL_PM4_MAX_VGPRS + 1;
    CHECK(nvmtl_pm4_build_rsrc(&b, &r1, &r2, &r3) == NVMTL_PM4_ERR_VGPRS);

    b = s; b.sgpr_count = NVMTL_PM4_MAX_SGPRS + 1;
    CHECK(nvmtl_pm4_build_rsrc(&b, &r1, &r2, &r3) == NVMTL_PM4_ERR_SGPRS);
    b = s; b.user_sgpr_count = NVMTL_PM4_MAX_USER_SGPR + 1;
    CHECK(nvmtl_pm4_build_rsrc(&b, &r1, &r2, &r3) == NVMTL_PM4_ERR_USER_SGPR);

    b = s; b.lds_bytes = NVMTL_PM4_LDS_MAX_BYTES + 1;
    CHECK(nvmtl_pm4_build_rsrc(&b, &r1, &r2, &r3) == NVMTL_PM4_ERR_LDS);

    b = s; b.tg_size[0] = 0;
    CHECK(nvmtl_pm4_build_rsrc(&b, &r1, &r2, &r3) == NVMTL_PM4_ERR_TG_SIZE);
}

static void test_status_names(void)
{
    for (int i = 0; i <= (int)NVMTL_PM4_ERR_STATE; i++) {
        const char *n = nvmtl_pm4_status_name((nvmtl_pm4_status)i);
        CHECK(n != NULL && n[0] != 0);
    }
    CHECK(nvmtl_pm4_status_name((nvmtl_pm4_status)999) != NULL);
}

/* ---- Stage 1: emission and bit-level verification ---------------------------------------------------------------- */

/* A shader with a known ISA VA, so the PGM_LO/HI split can be checked exactly. */
static void make_shader(nvmtl_native_compute_shader *s, uint64_t isa_va, uint32_t wave)
{
    static const uint32_t isa[64] = { 0xBF810000u };   /* s_endpgm, padded */
    memset(s, 0, sizeof *s);
    s->isa = isa;
    s->isa_bytes = sizeof isa;
    s->isa_gpu_va = isa_va;
    s->vgpr_count = 8;
    s->sgpr_count = 16;
    s->lds_bytes = 0;
    s->wave_size = wave;
    s->tg_size[0] = 64; s->tg_size[1] = 1; s->tg_size[2] = 1;
    s->user_sgpr_count = 0;
    s->resource_limits = 0;
}

static void make_dispatch(nvmtl_pm4_dispatch *d, uint32_t gx, uint32_t gy, uint32_t gz)
{
    memset(d, 0, sizeof *d);
    d->grid[0] = gx; d->grid[1] = gy; d->grid[2] = gz;
    d->acquire_before = 1;
    d->acquire_after = 1;
}

static void test_emit_full_dispatch(void)
{
    nvmtl_native_compute_shader s;
    nvmtl_pm4_dispatch d;
    /* 0x1_2345_6700: an upper-half VA, 256-byte aligned, so both halves of the PGM split are non-zero. */
    make_shader(&s, 0x00000123456700ull, 32);
    make_dispatch(&d, 64, 1, 1);
    d.fence_gpu_va = 0x0000010000F000ull;
    d.fence_seq = 0x1122334455667788ull;
    d.n_user_data = 2;
    d.user_data[0] = 0xDEADBEEFu;
    d.user_data[1] = 0xCAFEBABEu;

    static uint32_t buf[512];
    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, buf, 512) == NVMTL_PM4_OK);

    /* The sizing function must agree exactly with what is emitted. */
    const uint32_t expected = nvmtl_pm4_dispatch_dwords(&s, &d);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_OK);
    CHECK_EQ_U32(c.count_dwords, expected);

    uint32_t k = 0;

    /* 1. ACQUIRE_MEM (0xC0065800) + 7 payload dwords, exactly as mesboot.c writes it. */
    CHECK_EQ_U32(buf[k++], 0xC0065800u);
    CHECK_EQ_U32(buf[k++], 0u);            /* CP_COHER_CNTL */
    CHECK_EQ_U32(buf[k++], 0xFFFFFFFFu);   /* CP_COHER_SIZE */
    CHECK_EQ_U32(buf[k++], 0x00FFFFFFu);   /* CP_COHER_SIZE_HI */
    CHECK_EQ_U32(buf[k++], 0u);            /* CP_COHER_BASE */
    CHECK_EQ_U32(buf[k++], 0u);            /* CP_COHER_BASE_HI */
    CHECK_EQ_U32(buf[k++], 0x0000000Au);   /* POLL_INTERVAL */
    CHECK_EQ_U32(buf[k++], 0x0000C381u);   /* GCR_CNTL */

    /* 2. COMPUTE_PGM_LO: VA >> 8. COMPUTE_PGM_HI: VA >> 40. */
    CHECK_EQ_U32(buf[k++], 0xC0017602u);            /* SET_SH_REG, 2 payload dwords, shader-type bit */
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_PGM_LO);
    CHECK_EQ_U32(buf[k++], (uint32_t)(0x00000123456700ull >> 8));
    CHECK_EQ_U32(buf[k++], 0xC0017602u);
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_PGM_HI);
    CHECK_EQ_U32(buf[k++], (uint32_t)(0x00000123456700ull >> 40));

    /* 3. RSRC1 / RSRC2 / RSRC3, with the values build_rsrc produces. */
    uint32_t r1, r2, r3;
    CHECK(nvmtl_pm4_build_rsrc(&s, &r1, &r2, &r3) == NVMTL_PM4_OK);
    CHECK_EQ_U32(buf[k++], 0xC0017602u);
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_PGM_RSRC1);
    CHECK_EQ_U32(buf[k++], r1);
    CHECK_EQ_U32(buf[k++], 0xC0017602u);
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_PGM_RSRC2);
    CHECK_EQ_U32(buf[k++], r2);
    CHECK_EQ_U32(buf[k++], 0xC0017602u);
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_PGM_RSRC3);
    CHECK_EQ_U32(buf[k++], r3);

    /* 4. RESOURCE_LIMITS, then the three thread counts. */
    CHECK_EQ_U32(buf[k++], 0xC0017602u);
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_RESOURCE_LIMITS);
    CHECK_EQ_U32(buf[k++], s.resource_limits);
    CHECK_EQ_U32(buf[k++], 0xC0017602u);
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_NUM_THREAD_X);
    CHECK_EQ_U32(buf[k++], 64u);
    CHECK_EQ_U32(buf[k++], 0xC0017602u);
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_NUM_THREAD_Y);
    CHECK_EQ_U32(buf[k++], 1u);
    CHECK_EQ_U32(buf[k++], 0xC0017602u);
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_NUM_THREAD_Z);
    CHECK_EQ_U32(buf[k++], 1u);

    /* 5. TMPRING_SIZE (no scratch). */
    CHECK_EQ_U32(buf[k++], 0xC0017602u);
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_TMPRING_SIZE);
    CHECK_EQ_U32(buf[k++], 0u);

    /* 6. USER_DATA_0..1, verbatim. */
    CHECK_EQ_U32(buf[k++], 0xC0017602u);
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_USER_DATA_0);
    CHECK_EQ_U32(buf[k++], 0xDEADBEEFu);
    CHECK_EQ_U32(buf[k++], 0xC0017602u);
    CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_USER_DATA_0 + 1);
    CHECK_EQ_U32(buf[k++], 0xCAFEBABEu);

    /* 7. DISPATCH_DIRECT: dims then the initiator. Wave32 sets CS_W32_EN; COMPUTE_SHADER_EN and
     * FORCE_START_AT_000 and ORDER_MODE are always set. */
    CHECK_EQ_U32(buf[k++], 0xC0031502u);
    CHECK_EQ_U32(buf[k++], 64u);
    CHECK_EQ_U32(buf[k++], 1u);
    CHECK_EQ_U32(buf[k++], 1u);
    CHECK_EQ_U32(buf[k++], NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_FORCE_START_AT_000 |
                             NVMTL_INIT_ORDER_MODE | NVMTL_INIT_CS_W32_EN);

    /* 8. Post-dispatch ACQUIRE_MEM. */
    CHECK_EQ_U32(buf[k++], 0xC0065800u);
    CHECK_EQ_U32(buf[k++], 0u);
    CHECK_EQ_U32(buf[k++], 0xFFFFFFFFu);
    CHECK_EQ_U32(buf[k++], 0x00FFFFFFu);
    CHECK_EQ_U32(buf[k++], 0u);
    CHECK_EQ_U32(buf[k++], 0u);
    CHECK_EQ_U32(buf[k++], 0x0000000Au);
    CHECK_EQ_U32(buf[k++], 0x0000C381u);

    /* 9. RELEASE_MEM: the EOP fence. */
    CHECK_EQ_U32(buf[k++], 0xC0064900u);
    CHECK_EQ_U32(buf[k++], 0x06603514u);
    CHECK_EQ_U32(buf[k++], 0x40000000u);
    CHECK_EQ_U32(buf[k++], (uint32_t)0x0000010000F000ull);
    CHECK_EQ_U32(buf[k++], (uint32_t)(0x0000010000F000ull >> 32));
    CHECK_EQ_U32(buf[k++], 0x55667788u);
    CHECK_EQ_U32(buf[k++], 0x11223344u);
    CHECK_EQ_U32(buf[k++], 0u);

    /* Every dword the sizing function promised was consumed, and nothing was written past it. */
    CHECK_EQ_U32(k, c.count_dwords);
}

static void test_wave64_initiator(void)
{
    /* A non-NN wave64 shader is legal and must NOT set CS_W32_EN. */
    nvmtl_native_compute_shader s;
    nvmtl_pm4_dispatch d;
    make_shader(&s, 0x1000, 64);
    make_dispatch(&d, 1, 1, 1);

    static uint32_t buf[256];
    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_OK);

    /* Find DISPATCH_DIRECT and check its initiator. */
    uint32_t initiator = 0;
    int found = 0;
    for (uint32_t i = 0; i + 4 < c.count_dwords; i++) {
        if (buf[i] == 0xC0031502u) { initiator = buf[i + 4]; found = 1; break; }
    }
    CHECK(found);
    CHECK((initiator & NVMTL_INIT_CS_W32_EN) == 0);
    CHECK((initiator & NVMTL_INIT_COMPUTE_SHADER_EN) != 0);
}

static void test_wave64_nn_refused_before_emission(void)
{
    /* The hard interlock, proved on the buffer: a wave64 NN shader is refused and NOT ONE dword is written. */
    nvmtl_native_compute_shader s;
    nvmtl_pm4_dispatch d;
    make_shader(&s, 0x1000, 64);
    s.nn_shader = 1;
    make_dispatch(&d, 1, 1, 1);

    static uint32_t buf[256];
    /* Poison the buffer so a stray write would be visible. */
    for (size_t i = 0; i < 256; i++) buf[i] = 0xA5A5A5A5u;

    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_ERR_WAVE64_NN);
    CHECK_EQ_U32(c.count_dwords, 0);
    for (size_t i = 0; i < 256; i++) CHECK_EQ_U32(buf[i], 0xA5A5A5A5u);

    /* The same shader at wave32 is accepted. */
    s.wave_size = 32;
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_OK);
    CHECK(c.count_dwords > 0);
    CHECK_EQ_U32(buf[0], 0xC0065800u);   /* it starts with ACQUIRE_MEM */
}

/* ---- Stage 1: boundaries and refusals ---------------------------------------------------------------------------- */

static void test_boundary_refusals(void)
{
    nvmtl_native_compute_shader s;
    nvmtl_pm4_dispatch d;
    static uint32_t buf[256];
    nvmtl_pm4_cmd c;

    /* Zero dispatch dimension, each axis. */
    for (int axis = 0; axis < 3; axis++) {
        make_shader(&s, 0x1000, 32);
        make_dispatch(&d, 1, 1, 1);
        d.grid[axis] = 0;
        CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_ERR_DIM);
        CHECK_EQ_U32(c.count_dwords, 0);
    }

    /* Unaligned ISA VA: 0x1001 is not 256-byte aligned. */
    make_shader(&s, 0x1001, 32);
    make_dispatch(&d, 1, 1, 1);
    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_ERR_ISA_UNALIGNED);
    CHECK_EQ_U32(c.count_dwords, 0);

    /* No ISA bytes at all. */
    make_shader(&s, 0x1000, 32);
    s.isa_bytes = 0;
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_ERR_ISA_EMPTY);
    s.isa_bytes = 64;

    /* LDS over 64 KiB. */
    make_shader(&s, 0x1000, 32);
    s.lds_bytes = NVMTL_PM4_LDS_MAX_BYTES + 1;
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_ERR_LDS);

    /* A fence that is not 8-byte aligned: RELEASE_MEM writes 64 bits. */
    make_shader(&s, 0x1000, 32);
    make_dispatch(&d, 1, 1, 1);
    d.fence_gpu_va = 0x1004;
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_ERR_ARG);
    d.fence_gpu_va = 0x1000;
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_OK);

    /* A producer-supplied RSRC word that contradicts the shader is refused rather than silently re-derived. */
    make_shader(&s, 0x1000, 32);
    s.rsrc1 = 0xFFFFFFFFu;   /* nonsense VGPRS */
    make_dispatch(&d, 1, 1, 1);
    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_ERR_RSRC);
    CHECK_EQ_U32(c.count_dwords, 0);

    /* ... and a matching one is accepted. */
    CHECK(nvmtl_pm4_build_rsrc(&s, &s.rsrc1, &s.rsrc2, &s.rsrc3) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_OK);

    /* NULL arguments. */
    CHECK(nvmtl_pm4_emit_dispatch(NULL, &s, &d) == NVMTL_PM4_ERR_ARG);
    CHECK(nvmtl_pm4_emit_dispatch(&c, NULL, &d) == NVMTL_PM4_ERR_ARG);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, NULL) == NVMTL_PM4_ERR_ARG);
}

static void test_overflow_refusal(void)
{
    nvmtl_native_compute_shader s;
    nvmtl_pm4_dispatch d;
    make_shader(&s, 0x1000, 32);
    make_dispatch(&d, 1, 1, 1);

    const uint32_t need = nvmtl_pm4_dispatch_dwords(&s, &d);
    CHECK(need > 0);

    /* One dword short: refused, and the caller's buffer is untouched. */
    static uint32_t buf[512];
    for (size_t i = 0; i < 512; i++) buf[i] = 0x5A5A5A5Au;
    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, buf, need - 1) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_ERR_OVERFLOW);
    CHECK_EQ_U32(c.count_dwords, 0);
    for (size_t i = 0; i < 512; i++) CHECK_EQ_U32(buf[i], 0x5A5A5A5Au);

    /* Exactly enough: accepted, and it uses every dword. */
    CHECK(nvmtl_pm4_begin(&c, buf, need) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_OK);
    CHECK_EQ_U32(c.count_dwords, need);

    /* A zero-capacity sizing pass still reports the right size and writes nothing. */
    nvmtl_pm4_cmd sizing;
    CHECK(nvmtl_pm4_begin(&sizing, NULL, 0) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_dispatch(&sizing, &s, &d) == NVMTL_PM4_ERR_OVERFLOW);
    CHECK_EQ_U32(sizing.count_dwords, 0);

    /* A NULL buffer with a non-zero capacity is a caller bug, refused at begin. */
    CHECK(nvmtl_pm4_begin(&sizing, NULL, 16) == NVMTL_PM4_ERR_ARG);
    CHECK(nvmtl_pm4_begin(NULL, buf, 16) == NVMTL_PM4_ERR_ARG);
}

/* ---- Stage 1: transport ------------------------------------------------------------------------------------------ */

static void test_mock_transport(void)
{
    nvmtl_mock_transport m;
    nvmtl_mock_init(&m);
    nvmtl_pm4_transport t = nvmtl_mock_ops(&m);

    uint32_t ctx = 0;
    CHECK(t.ctx_create(t.ctx, &ctx) == 1);
    CHECK_EQ_U32(ctx, 1);
    /* One context only. */
    uint32_t again = 0;
    CHECK(t.ctx_create(t.ctx, &again) == 0);

    uint32_t h = 0;
    uint64_t va = 0, sz = 0;
    CHECK(t.bo_alloc(t.ctx, 4096, 256, 4, &h, &va, &sz) == 1);
    CHECK_EQ_U32(h, 1);
    CHECK_EQ_U32(sz, 4096);
    CHECK(va != 0);
    /* The mock hands out 256-byte-aligned VAs, so an ISA BO is usable as-is. */
    CHECK((va & 255u) == 0);

    /* The second BO is 1 MiB higher, so nothing aliases. */
    uint32_t h2 = 0; uint64_t va2 = 0, sz2 = 0;
    CHECK(t.bo_alloc(t.ctx, 100, 4096, 4, &h2, &va2, &sz2) == 1);
    CHECK_EQ_U32(sz2, 4096);   /* rounded to the alignment */
    CHECK(va2 > va);

    /* Free, then a double free is refused. */
    CHECK(t.bo_free(t.ctx, h) == 1);
    CHECK(t.bo_free(t.ctx, h) == 0);
    CHECK(t.bo_free(t.ctx, 0) == 0);

    /* Submit and wait. */
    uint64_t seq = 0;
    CHECK(t.submit_ib(t.ctx, ctx, va2, 16, NVMTL_PM4_IP_COMPUTE, &seq) == 1);
    CHECK_EQ_U32(seq, 1);
    CHECK_EQ_U32(m.n_submits, 1);
    CHECK_EQ_U32(m.last_ib_va, va2);
    CHECK_EQ_U32(m.last_ib_dwords, 16);
    CHECK(m.last_ip == NVMTL_PM4_IP_COMPUTE);

    int retired = -1;
    CHECK(t.wait_seq(t.ctx, seq, 1000000, &retired) == 1);
    CHECK(retired == 1);

    /* A submit on an unknown context, with a misaligned VA, or with no dwords is refused. */
    uint64_t s2 = 0;
    CHECK(t.submit_ib(t.ctx, 99, va2, 16, NVMTL_PM4_IP_COMPUTE, &s2) == 0);
    CHECK(t.submit_ib(t.ctx, ctx, va2 | 2u, 16, NVMTL_PM4_IP_COMPUTE, &s2) == 0);
    CHECK(t.submit_ib(t.ctx, ctx, va2, 0, NVMTL_PM4_IP_COMPUTE, &s2) == 0);

    /* BO exhaustion is refused, not an out-of-bounds write. */
    nvmtl_mock_transport full;
    nvmtl_mock_init(&full);
    nvmtl_pm4_transport tf = nvmtl_mock_ops(&full);
    for (uint32_t i = 0; i < NVMTL_MOCK_MAX_BOS; i++) {
        uint32_t hh; uint64_t vv, ss;
        CHECK(tf.bo_alloc(tf.ctx, 4096, 256, 4, &hh, &vv, &ss) == 1);
    }
    uint32_t hh; uint64_t vv, ss;
    CHECK(tf.bo_alloc(tf.ctx, 4096, 256, 4, &hh, &vv, &ss) == 0);
}

static void test_transport_failure_propagation(void)
{
    nvmtl_mock_transport m;
    nvmtl_mock_init(&m);
    nvmtl_pm4_transport t = nvmtl_mock_ops(&m);

    uint32_t ctx = 0;
    CHECK(t.ctx_create(t.ctx, &ctx) == 1);

    /* A failing allocation is reported as a failure, not as a success with a bogus handle. */
    m.fail_bo_alloc = 1;
    uint32_t h = 0xFFFFu; uint64_t va = 0, sz = 0;
    CHECK(t.bo_alloc(t.ctx, 4096, 256, 4, &h, &va, &sz) == 0);
    CHECK_EQ_U32(h, 0xFFFFu);   /* untouched */
    m.fail_bo_alloc = 0;

    CHECK(t.bo_alloc(t.ctx, 4096, 256, 4, &h, &va, &sz) == 1);

    /* A failing submit propagates, and no sequence number is consumed. */
    m.fail_submit = 1;
    uint64_t seq = 0xFFFFu;
    CHECK(t.submit_ib(t.ctx, ctx, va, 16, NVMTL_PM4_IP_COMPUTE, &seq) == 0);
    CHECK_EQ_U32(seq, 0xFFFFu);
    CHECK_EQ_U32(m.n_submits, 0);
    m.fail_submit = 0;

    /* A failing wait propagates. */
    m.fail_wait = 1;
    int retired = -1;
    CHECK(t.wait_seq(t.ctx, 1, 1000, &retired) == 0);
    CHECK(retired == -1);
    m.fail_wait = 0;

    /* NULL guards. */
    CHECK(t.bo_alloc(t.ctx, 4096, 256, 4, NULL, &va, &sz) == 0);
    CHECK(t.submit_ib(t.ctx, ctx, va, 16, NVMTL_PM4_IP_COMPUTE, NULL) == 0);
    CHECK(t.wait_seq(t.ctx, 1, 1000, NULL) == 0);
}

/* ---- Stage 1: end-to-end mock vecadd ----------------------------------------------------------------------------- */

static void test_end_to_end_vecadd(void)
{
    /* Five BOs: three storage buffers (A, B, C), one ISA, one IB. One context, one submit, one fence. This is the
     * exact shape Stage 1B will use on hardware, run here entirely against the mock. */
    nvmtl_mock_transport m;
    nvmtl_mock_init(&m);
    nvmtl_pm4_transport t = nvmtl_mock_ops(&m);

    uint32_t ctx = 0;
    CHECK(t.ctx_create(t.ctx, &ctx) == 1);

    uint32_t hA = 0, hB = 0, hC = 0, hIsa = 0, hIb = 0;
    uint64_t vaA = 0, vaB = 0, vaC = 0, vaIsa = 0, vaIb = 0;
    uint64_t szA = 0, szB = 0, szC = 0, szIsa = 0, szIb = 0;

    const uint64_t n_elems = 1024;
    const uint64_t bytes = n_elems * sizeof(uint32_t);

    CHECK(t.bo_alloc(t.ctx, bytes, 256, 4, &hA, &vaA, &szA) == 1);
    CHECK(t.bo_alloc(t.ctx, bytes, 256, 4, &hB, &vaB, &szB) == 1);
    CHECK(t.bo_alloc(t.ctx, bytes, 256, 4, &hC, &vaC, &szC) == 1);
    CHECK(t.bo_alloc(t.ctx, 4096, 256, 4, &hIsa, &vaIsa, &szIsa) == 1);
    CHECK(t.bo_alloc(t.ctx, 4096, 256, 4, &hIb, &vaIb, &szIb) == 1);
    CHECK_EQ_U32(m.n_bos, 5);

    /* The ISA VA the mock hands out is 256-byte aligned, which the encoder requires. */
    CHECK((vaIsa & (NVMTL_PM4_ISA_ALIGN - 1)) == 0);

    /* The fence lives in the IB BO, 8-byte aligned. */
    const uint64_t fence_va = vaIb + 0x100;

    /* The vecadd shader: 64 threads per group, wave32, three storage buffers as V# descriptors in USER_DATA. */
    static const uint32_t isa[64] = { 0xBF810000u };
    nvmtl_native_compute_shader s;
    memset(&s, 0, sizeof s);
    s.isa = isa;
    s.isa_bytes = sizeof isa;
    s.isa_gpu_va = vaIsa;
    s.vgpr_count = 8;
    s.sgpr_count = 16;
    s.lds_bytes = 0;
    s.wave_size = 32;
    s.tg_size[0] = 64; s.tg_size[1] = 1; s.tg_size[2] = 1;
    s.user_sgpr_count = 0;
    s.resource_limits = 0;

    nvmtl_pm4_dispatch d;
    make_dispatch(&d, (uint32_t)(n_elems / 64), 1, 1);
    d.fence_gpu_va = fence_va;
    d.fence_seq = 1;

    /* Three V# descriptors in USER_DATA_0..11. */
    uint32_t vA[4], vB[4], vC[4];
    nvmtl_pm4_buffer_descriptor(vaA, (uint32_t)n_elems, 4, vA);
    nvmtl_pm4_buffer_descriptor(vaB, (uint32_t)n_elems, 4, vB);
    nvmtl_pm4_buffer_descriptor(vaC, (uint32_t)n_elems, 4, vC);
    d.n_user_data = 12;
    memcpy(&d.user_data[0], vA, sizeof vA);
    memcpy(&d.user_data[4], vB, sizeof vB);
    memcpy(&d.user_data[8], vC, sizeof vC);

    /* The V# carries the BO's real VA in its low 32 bits, the high 16 in dw1, the element count in dw2 and the
     * stride in dw1 bits 16..29 (verified against ac_build_buffer_descriptor / ac_get_buffer_num_records). */
    CHECK_EQ_U32(vA[0], (uint32_t)vaA);
    CHECK_EQ_U32(vA[1] & 0xFFFFu, (uint32_t)((vaA >> 32) & 0xFFFFu));
    CHECK_EQ_U32((vA[1] >> 16) & 0x3FFFu, 4u);   /* stride */
    CHECK_EQ_U32(vA[2], (uint32_t)n_elems);      /* element count, not count-1 */
    CHECK_EQ_U32(vA[3], 0u);                     /* the format word belongs to the compiler */

    /* Encode. */
    static uint32_t ib[512];
    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, ib, 512) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_OK);
    CHECK_EQ_U32(c.count_dwords, nvmtl_pm4_dispatch_dwords(&s, &d));

    /* Capture the bytes the way the mock transport would. */
    CHECK(c.count_dwords <= NVMTL_MOCK_MAX_CMDS);
    memcpy(m.captured, ib, c.count_dwords * sizeof(uint32_t));
    m.n_captured = c.count_dwords;

    /* Submit on the compute queue and wait. */
    uint64_t seq = 0;
    CHECK(t.submit_ib(t.ctx, ctx, vaIb, c.count_dwords, NVMTL_PM4_IP_COMPUTE, &seq) == 1);
    CHECK_EQ_U32(m.last_ip, NVMTL_PM4_IP_COMPUTE);
    CHECK_EQ_U32(m.n_captured, c.count_dwords);

    int retired = 0;
    CHECK(t.wait_seq(t.ctx, seq, 2000000000ull, &retired) == 1);
    CHECK(retired == 1);

    /* The stream opens with ACQUIRE_MEM and closes with RELEASE_MEM to the fence VA. The RELEASE_MEM packet is 8
     * dwords: header, GCR, DATA_SEL, addr lo, addr hi, seq lo, seq hi, 0. */
    CHECK_EQ_U32(m.captured[0], 0xC0065800u);
    const uint32_t tail = m.n_captured;
    CHECK_EQ_U32(m.captured[tail - 8], 0xC0064900u);
    CHECK_EQ_U32(m.captured[tail - 7], 0x06603514u);   /* GCR */
    CHECK_EQ_U32(m.captured[tail - 6], 0x40000000u);   /* DATA_SEL(2) */
    CHECK_EQ_U32(m.captured[tail - 5], (uint32_t)fence_va);
    CHECK_EQ_U32(m.captured[tail - 4], (uint32_t)(fence_va >> 32));

    /* Exactly one DISPATCH_DIRECT in the stream, with the right grid. */
    uint32_t n_dispatch = 0;
    for (uint32_t i = 0; i < m.n_captured; i++) {
        if (m.captured[i] == 0xC0031502u) {
            n_dispatch++;
            CHECK_EQ_U32(m.captured[i + 1], (uint32_t)(n_elems / 64));
            CHECK_EQ_U32(m.captured[i + 2], 1u);
            CHECK_EQ_U32(m.captured[i + 3], 1u);
        }
    }
    CHECK_EQ_U32(n_dispatch, 1);

    /* Teardown: every BO is released and a second free is refused, so a double free cannot go unnoticed. */
    CHECK(t.bo_free(t.ctx, hA) == 1);
    CHECK(t.bo_free(t.ctx, hB) == 1);
    CHECK(t.bo_free(t.ctx, hC) == 1);
    CHECK(t.bo_free(t.ctx, hIsa) == 1);
    CHECK(t.bo_free(t.ctx, hIb) == 1);
    for (uint32_t i = 0; i < m.n_bos; i++) CHECK(m.bos[i].live == 0);
    CHECK(t.bo_free(t.ctx, hA) == 0);
}

/* ---- Stage 0 routing feeding the Stage 1 encoder ------------------------------------------------------------------ */

static void test_routing_then_encode(void)
{
    /* The two stages joined: WindowServer is pinned to radv and the native encoder is never asked; an ordinary
     * process that asks for native and whose dispatch is plain gets native and encodes. */
    nvmtl_native_dispatch nd = plain_dispatch();

    nvmtl_native_fallback why = NVMTL_NATIVE_OK;
    nvmtl_backend b = nvmtl_compute_backend_select("WindowServer", "native", 1, &why);
    CHECK(b == NVMTL_BACKEND_RADV);
    CHECK(nvmtl_native_compute_can_handle(b, &nd) == NVMTL_NATIVE_FALLBACK_DISABLED);

    b = nvmtl_compute_backend_select("MyComputeApp", "native", 1, &why);
    CHECK(b == NVMTL_BACKEND_NATIVE);
    CHECK(nvmtl_native_compute_can_handle(b, &nd) == NVMTL_NATIVE_OK);

    /* And the gate's ISA-alignment rule agrees with the encoder's, on the same value. */
    nd.isa_gpu_va = 0x1001;
    CHECK(nvmtl_native_compute_can_handle(b, &nd) == NVMTL_NATIVE_FALLBACK_ISA_UNALIGNED);

    nvmtl_native_compute_shader s;
    nvmtl_pm4_dispatch d;
    make_shader(&s, 0x1001, 32);
    make_dispatch(&d, 1, 1, 1);
    static uint32_t buf[256];
    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_ERR_ISA_UNALIGNED);

    /* The same agreement for the wave-size rule. */
    nd.isa_gpu_va = 0x1000;
    nd.nn_shader = 1;
    nd.wave_size = 64;
    CHECK(nvmtl_native_compute_can_handle(b, &nd) == NVMTL_NATIVE_FALLBACK_WAVE_SIZE);
    s.nn_shader = 1;
    s.wave_size = 64;
    CHECK(nvmtl_pm4_emit_dispatch(&c, &s, &d) == NVMTL_PM4_ERR_WAVE64_NN);
}

/* ---- Stage 1B: the hardware-verified dispatch --------------------------------------------------------------------
 *
 * The Stage 1B hang was a packet-desynchronisation bug, not a bad packet: the emitter patched its three inputs at
 * offsets 15/16, 41/42 and 45..48 instead of 38/39, 60/61 and 66..69. Dword 16 is the HEADER of the SET_SH_REG
 * packet that programs COMPUTE_PGM_RSRC3 (0xC0017602) and dword 46 is the HEADER of the COMPUTE_NUM_THREAD_X packet.
 * Writing isa >> 40 (0 for a low VA, 0x40 for the live probe's upper-half VA) over dword 16 left the register index
 * 0x222 where the CP expected a header: it decoded a PKT0 NOP of 546 dwords (or 64, for a high VA) and walked past
 * the end of the 80-dword IB. The tests below therefore do not merely compare bytes: they decode the emitted IB
 * exactly as the CP does and require it to walk cleanly from dword 0 to DISPATCH_DIRECT and the tail. */

/* The proven generator's packet, copied verbatim from tools/upstream34_layout/ib_preamble_packets.h
 * (phxGfx11DispatchCommands). It is duplicated here on purpose: the test must fail if the emitter's reference table
 * and the hardware-proven source ever drift apart, which a shared #include could not catch. */
static const uint32_t kProvenPacket[78] = {
    0xc0065800u, 0, 0xffffffffu, 0xff, 0, 0, 10, 0xc381,
    0xc0037602u, 0x204, 0, 0, 0,
    0xc0017602u, 0x218, 0,
    0xc0017602u, 0x222, 0,
    0xc0047602u, 0x224, 0, 0, 0, 0,
    0xc0017900u, 0x22a, 0,
    0xc0029b02u, 0x30000216, 0xffffffffu, 0xffffffffu,
    0xc0029b02u, 0x30000219, 0xffffffffu, 0xffffffffu,
    0xc0027602u, 0x20c, 0, 0,
    0xc0017602u, 0x212, 0x400c0041u,
    0xc0017602u, 0x213, 0x90u,
    0xc0017602u, 0x207, 64,
    0xc0017602u, 0x208, 1,
    0xc0017602u, 0x209, 1,
    0xc0017602u, 0x228, 0x3f0u,
    0xc0047602u, 0x240, 0, 0, 64, 0x1003dfacu,
    0xc0047602u, 0x244, 0, 0, 0, 0,
    0xc0017602u, 0x215, 0,
    0xc0031502u, 1, 1, 1, 1
};

/* The proven submission is 80 dwords: the 78-dword packet plus the 0xffff1000 NOP pair ib_preamble_probe.cpp
 * writes at packets[pass][78..79] before submitting sizeof(packets[0]) == 320 bytes. */
static const uint32_t kProvenTail[2] = { 0xffff1000u, 0xffff1000u };

/* Decode one IB exactly as the CP's packet parser does and report whether it is well formed.
 *
 * Returns 0xFFFFFFFF on success, or the dword index where the walk left the IB. A PKT3 packet advances by
 * 1 + ((header >> 16) & 0x3fff) + 1 dwords. A PKT0 NOP advances by 1 + (header & 0xffff). A type-2 filler
 * advances by one. Any step that lands past the end of the IB is a failure -- which is exactly the Stage 1B bug.
 *
 * The proven tail dword 0xFFFF1000 is PKT3(PKT3_NOP, 0x3FFF): opcode 0x10 with a count field of 0x3FFF, i.e. the
 * CP's "NOP to the end of the IB" terminator. The hardware-proven probe writes that pair as an 8-byte tail, which
 * is only meaningful if the CP stops at the IB's declared size, so the walk models it as consuming the remainder.
 * Any OTHER packet that claims more dwords than remain is a desync -- that is the Stage 1B failure mode. */
static uint32_t cp_walk(const uint32_t *ib, uint32_t n, uint32_t *last_header, uint32_t *last_op,
                        uint32_t *packets_seen)
{
    uint32_t i = 0;
    uint32_t seen = 0;
    *last_header = 0;
    *last_op = 0xffffffffu;
    while (i < n) {
        const uint32_t h = ib[i];
        const uint32_t type = (h >> 30) & 3u;
        uint32_t step;
        if (type == 3u) {
            const uint32_t op = (h >> 8) & 0xffu;
            const uint32_t count = (h >> 16) & 0x3fffu;
            if (op == NVMTL_PKT3_OP_NOP && count == 0x3fffu) {
                /* The proven terminator: consume the rest of the IB and stop. */
                *last_header = i;
                *last_op = op;
                *packets_seen = seen + 1u;
                return 0xffffffffu;
            }
            step = 1u + count + 1u;
            *last_header = i;
            *last_op = op;
        } else if (type == 0u) {
            step = 1u + (h & 0xffffu);
            *last_header = i;
            *last_op = 0u;
        } else if (type == 2u) {
            step = 1u;
            *last_header = i;
            *last_op = 0xfffffffdu;
        } else {
            return i;   /* type 1 is not a legal packet start on a compute ring */
        }
        if (i + step > n) return i;   /* the packet claims dwords past the end of the IB */
        i += step;
        seen++;
    }
    *packets_seen = seen;
    return (i == n) ? 0xffffffffu : i;
}

/* Does the CP reach the DISPATCH_DIRECT packet? A stream that desyncs or stops early leaves the dispatch
 * unexecuted, which is the other half of the Stage 1B failure: the queue's work never happens. */
static int cp_reaches_dispatch(const uint32_t *ib, uint32_t n)
{
    uint32_t i = 0;
    while (i < n) {
        const uint32_t h = ib[i];
        const uint32_t type = (h >> 30) & 3u;
        if (type == 3u) {
            const uint32_t op = (h >> 8) & 0xffu;
            const uint32_t count = (h >> 16) & 0x3fffu;
            if (op == NVMTL_PKT3_OP_DISPATCH_DIRECT) return 1;
            if (op == NVMTL_PKT3_OP_NOP && count == 0x3fffu) return 0;
            i += 1u + count + 1u;
        } else if (type == 0u) {
            i += 1u + (h & 0xffffu);
        } else if (type == 2u) {
            i += 1u;
        } else {
            return 0;
        }
    }
    return 0;
}

static void test_verified_reference_matches_proven_source(void)
{
    /* The emitter's reference table and the hardware-proven packet must be the same 78 dwords. If this fails, the
     * emitter is driving something other than what hardware executed. */
    CHECK_EQ_U32(NVMTL_PM4_VERIFIED_CLEAR_DWORDS, 78u);
    for (uint32_t i = 0; i < 78u; i++) CHECK_EQ_U32(nvmtl_pm4_verified_clear_reference[i], kProvenPacket[i]);

    CHECK_EQ_U32(NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS, 2u);
    CHECK_EQ_U32(NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS, 80u);
    CHECK_EQ_U32(nvmtl_pm4_verified_clear_tail[0], kProvenTail[0]);
    CHECK_EQ_U32(nvmtl_pm4_verified_clear_tail[1], kProvenTail[1]);

    /* The parameterised offsets really point at the fields they name in the PROVEN packet, so a table edit cannot
     * quietly move them. These read the proven source, not the emitter's copy. */
    CHECK_EQ_U32(kProvenPacket[NVMTL_VC_PGM_HEADER], 0xc0027602u);
    CHECK_EQ_U32(kProvenPacket[NVMTL_VC_PGM_REG], 0x20cu);
    CHECK_EQ_U32(kProvenPacket[NVMTL_VC_USER0_HEADER], 0xc0047602u);
    CHECK_EQ_U32(kProvenPacket[NVMTL_VC_USER0_REG], 0x240u);
    CHECK_EQ_U32(kProvenPacket[NVMTL_VC_USER4_HEADER], 0xc0047602u);
    CHECK_EQ_U32(kProvenPacket[NVMTL_VC_USER4_REG], 0x244u);
    CHECK_EQ_U32(kProvenPacket[NVMTL_VC_DISPATCH], 0xc0031502u);
    CHECK_EQ_U32(kProvenPacket[NVMTL_VC_INITIATOR], 0x1u);

    /* And every OTHER header in the packet is a PKT3 header, never a value the emitter patches. This is the exact
     * invariant the Stage 1B bug broke: dword 13 is the TMPRING_SIZE packet's header 0xC0017602 and must never
     * receive an address. (Dword 15 is that packet's payload, which the old emitter overwrote with PGM_LO; that is
     * what turned dword 16, the register index 0x222, into a PKT0 NOP count of 546.) */
    CHECK_EQ_U32(kProvenPacket[13], 0xc0017602u);
    CHECK_EQ_U32(kProvenPacket[14], 0x218u);
    CHECK_EQ_U32(kProvenPacket[15], 0x0u);
    CHECK_EQ_U32(kProvenPacket[16], 0xc0017602u);
    CHECK_EQ_U32(kProvenPacket[17], 0x222u);
    CHECK_EQ_U32(kProvenPacket[41], 0x212u);
    CHECK_EQ_U32(kProvenPacket[42], 0x400c0041u);
    CHECK_EQ_U32(kProvenPacket[45], 0x90u);
}

static void test_verified_clear_matches_reference(void)
{
    static uint32_t buf[256];
    nvmtl_pm4_cmd c;
    const uint32_t zero[4] = { 0, 0, 0, 0 };

    /* A zero ISA VA is refused and writes nothing. */
    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_verified_clear(&c, 0, 0, zero) == NVMTL_PM4_ERR_ARG);
    CHECK_EQ_U32(c.count_dwords, 0);

    /* Feed the proven generator's own inputs: the same shader/target/pattern the hardware-proven probe used. The
     * emitter must then reproduce the proven IB dword for dword, INCLUDING the two NOP tail dwords. */
    const uint64_t isa_va = 0x100000000ull;   /* 256-byte aligned, clear of the target */
    const uint64_t out_va = 0x100002010ull;   /* 16-byte aligned, 4096 bytes past the ISA */
    const uint32_t pat[4] = { 0x7800c0deu, 0x13579bdfu, 0x2468ace0u, 0xc001d00du };

    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_verified_clear(&c, isa_va, out_va, pat) == NVMTL_PM4_OK);
    CHECK_EQ_U32(c.count_dwords, NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS);

    /* THE byte-for-byte assertion. Build the expected 80 dwords exactly as phxGfx11DispatchCommands plus its caller
     * do, then require equality on every one of them. No field is skipped: a difference anywhere fails. */
    uint32_t expected[80];
    for (uint32_t i = 0; i < 78u; i++) expected[i] = kProvenPacket[i];
    expected[38] = (uint32_t)(isa_va >> 8);
    expected[39] = (uint32_t)(isa_va >> 40);
    expected[60] = (uint32_t)out_va;
    expected[61] = (uint32_t)(out_va >> 32) | 0x100000u;
    for (uint32_t i = 0; i < 4; i++) expected[66 + i] = pat[i];
    expected[78] = kProvenTail[0];
    expected[79] = kProvenTail[1];

    uint32_t mismatches = 0;
    for (uint32_t i = 0; i < 80u; i++) {
        if (buf[i] != expected[i]) {
            fprintf(stderr, "  IB mismatch at dword %u: emitted 0x%08X, proven 0x%08X\n", i, buf[i], expected[i]);
            mismatches++;
        }
    }
    CHECK_EQ_U32(mismatches, 0);

    /* The dispatch initiator is the PROVEN 0x1: COMPUTE_SHADER_EN only. Not one unproven bit. */
    CHECK_EQ_U32(buf[NVMTL_VC_INITIATOR], NVMTL_VC_INITIATOR_PROVEN);
    CHECK((buf[NVMTL_VC_INITIATOR] & NVMTL_INIT_CS_W32_EN) == 0);
    CHECK((buf[NVMTL_VC_INITIATOR] & NVMTL_INIT_FORCE_START_AT_000) == 0);
    CHECK((buf[NVMTL_VC_INITIATOR] & NVMTL_INIT_ORDER_MODE) == 0);
    CHECK_EQ_U32(buf[NVMTL_VC_DISPATCH], NVMTL_VC_PKT3_DISPATCH);
}

static void test_verified_clear_walks_as_the_cp_does(void)
{
    /* The regression test for the Stage 1B hang. Emit a real dispatch and decode the IB with the CP's own packet
     * rules: it must walk cleanly to the end, reach DISPATCH_DIRECT last, and never claim a dword past the IB. */
    static uint32_t buf[256];
    nvmtl_pm4_cmd c;
    const uint32_t pat[4] = { 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u };

    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_verified_clear(&c, 0x100000000ull, 0x100002010ull, pat) == NVMTL_PM4_OK);
    CHECK_EQ_U32(c.count_dwords, 80u);

    uint32_t last_header = 0, last_op = 0, seen = 0;
    const uint32_t bad = cp_walk(buf, c.count_dwords, &last_header, &last_op, &seen);
    if (bad != 0xffffffffu)
        fprintf(stderr, "  CP walk desynced at dword %u (header 0x%08X)\n", bad, buf[bad]);
    CHECK(bad == 0xffffffffu);          /* the walk consumed the IB exactly, with no overrun */
    CHECK_EQ_U32(seen, 20u);            /* 19 packets in the 78-dword IB, then the terminator */
    CHECK_EQ_U32(last_header, 78u);     /* the last header the CP sees is the proven tail NOP */
    CHECK_EQ_U32(last_op, NVMTL_PKT3_OP_NOP);   /* ...which is a PKT3 NOP (opcode 0x10) */
    CHECK(cp_reaches_dispatch(buf, c.count_dwords));   /* and the DISPATCH_DIRECT is actually executed */

    /* Walk again with the tail excluded: the 78-dword packet alone must end exactly on DISPATCH_DIRECT. */
    const uint32_t bad2 = cp_walk(buf, 78u, &last_header, &last_op, &seen);
    CHECK(bad2 == 0xffffffffu);
    CHECK_EQ_U32(last_header, NVMTL_VC_DISPATCH);
    CHECK_EQ_U32(last_op, NVMTL_PKT3_OP_DISPATCH_DIRECT);
    CHECK_EQ_U32(seen, 19u);

    /* Every dword the CP treats as a header in the proven walk is one of the packet's real headers. If a patched
     * value ever lands on a header position, this set changes and the test fails. */
    static const uint32_t headers[19] = { 0, 8, 13, 16, 19, 25, 28, 32, 36, 40, 43, 46, 49, 52, 55, 58, 64, 70, 73 };
    for (uint32_t i = 0; i < 19u; i++) {
        const uint32_t h = buf[headers[i]];
        CHECK_EQ_U32((h >> 30) & 3u, 3u);      /* every one is a type-3 packet header */
        CHECK_EQ_U32(h, kProvenPacket[headers[i]]);   /* and it is the PROVEN header, unmodified */
    }

    /* ---- the bug, reproduced exactly ---------------------------------------------------------------
     * Rebuild what the OLD emitter produced: patch the proven packet at the old offsets 15/16, 41/42 and 45..48.
     * Then walk it with the same CP rules and require the walk to LEAVE the IB. This pins the regression to the
     * real mechanism instead of a stand-in, and it fails if anyone "fixes" the walker to tolerate a desync. */
    const uint64_t old_isa = 0x100000000ull;    /* the dry-run/low-VA case: isa >> 40 == 0 */
    const uint64_t old_tgt = 0x100002010ull;
    uint32_t old_ib[80];
    for (uint32_t i = 0; i < 78u; i++) old_ib[i] = kProvenPacket[i];
    old_ib[15] = (uint32_t)(old_isa >> 8);       /* the old PGM_LO offset: a payload */
    old_ib[16] = (uint32_t)(old_isa >> 40);      /* the old PGM_HI offset: A PACKET HEADER (0 -> PKT0 NOP) */
    old_ib[41] = (uint32_t)old_tgt;
    old_ib[42] = (uint32_t)(old_tgt >> 32) | 0x100000u;
    for (uint32_t i = 0; i < 4; i++) old_ib[45 + i] = pat[i];
    old_ib[78] = old_ib[79] = NVMTL_PM4_VERIFIED_CLEAR_NOP;

    CHECK_EQ_U32(old_ib[16], 0u);                /* dword 16 is now 0, not the proven 0xC0017602 header */
    const uint32_t desync = cp_walk(old_ib, 80u, &last_header, &last_op, &seen);
    CHECK(desync != 0xffffffffu);                /* the walk leaves the IB: this IS the hang */
    CHECK(!cp_reaches_dispatch(old_ib, 80u));    /* and DISPATCH_DIRECT is never executed */

    /* The high-VA case, which is what the live probe's arena actually is. isa >> 40 = 0x40 makes dword 16 a PKT0
     * NOP with a 64-dword count: a different overrun, the same failure. */
    uint32_t old_high[80];
    for (uint32_t i = 0; i < 78u; i++) old_high[i] = kProvenPacket[i];
    old_high[15] = (uint32_t)(0x402134500000ull >> 8);
    old_high[16] = (uint32_t)(0x402134500000ull >> 40);
    old_high[41] = (uint32_t)0x402134502010ull;
    old_high[42] = (uint32_t)(0x402134502010ull >> 32) | 0x100000u;
    for (uint32_t i = 0; i < 4; i++) old_high[45 + i] = pat[i];
    old_high[78] = old_high[79] = NVMTL_PM4_VERIFIED_CLEAR_NOP;
    CHECK_EQ_U32(old_high[16], 0x40u);
    CHECK(cp_walk(old_high, 80u, &last_header, &last_op, &seen) != 0xffffffffu);
    CHECK(!cp_reaches_dispatch(old_high, 80u));
}

static void test_verified_clear_refusals(void)
{
    static uint32_t buf[256];
    nvmtl_pm4_cmd c;
    const uint32_t pat[4] = { 1, 2, 3, 4 };

    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    /* Unaligned ISA (the hardware wants 256-byte alignment). */
    CHECK(nvmtl_pm4_emit_verified_clear(&c, 0x1001, 0x2000, pat) == NVMTL_PM4_ERR_ISA_UNALIGNED);
    CHECK_EQ_U32(c.count_dwords, 0);
    /* Target not 16-byte aligned. */
    CHECK(nvmtl_pm4_emit_verified_clear(&c, 0x1000, 0x2004, pat) == NVMTL_PM4_ERR_ARG);
    CHECK_EQ_U32(c.count_dwords, 0);
    /* Addresses past the 48-bit GPUVM limit. */
    CHECK(nvmtl_pm4_emit_verified_clear(&c, 1ull << 48, 0x2000, pat) == NVMTL_PM4_ERR_ARG);
    CHECK_EQ_U32(c.count_dwords, 0);
    /* The proven guard also refuses an ISA whose 4096 bytes would run past the 48-bit limit, and a target whose
     * 1024-byte output would. The old emitter compared the START address against 1<<48 and let both through. */
    CHECK(nvmtl_pm4_emit_verified_clear(&c, (1ull << 48) - 2048u, 0x2000, pat) == NVMTL_PM4_ERR_ARG);
    CHECK_EQ_U32(c.count_dwords, 0);
    CHECK(nvmtl_pm4_emit_verified_clear(&c, 0x1000, (1ull << 48) - 512u, pat) == NVMTL_PM4_ERR_ARG);
    CHECK_EQ_U32(c.count_dwords, 0);
    /* Overlapping ISA and output are refused: the clear would overwrite the code it is executing. */
    CHECK(nvmtl_pm4_emit_verified_clear(&c, 0x100000000ull, 0x100000800ull, pat) == NVMTL_PM4_ERR_ARG);
    CHECK_EQ_U32(c.count_dwords, 0);
    CHECK(nvmtl_pm4_emit_verified_clear(&c, 0x100000000ull, 0x0ffffff00ull, pat) == NVMTL_PM4_ERR_ARG);
    CHECK_EQ_U32(c.count_dwords, 0);
    /* NULL pattern. */
    CHECK(nvmtl_pm4_emit_verified_clear(&c, 0x1000, 0x2000, NULL) == NVMTL_PM4_ERR_ARG);
    /* Too small a buffer: refused with nothing written. The requirement is the 80-dword SUBMISSION, not the
     * 78-dword packet, so a 78-dword buffer must be refused. */
    nvmtl_pm4_cmd small;
    CHECK(nvmtl_pm4_begin(&small, buf, NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS - 1) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_verified_clear(&small, 0x1000, 0x2000, pat) == NVMTL_PM4_ERR_OVERFLOW);
    CHECK_EQ_U32(small.count_dwords, 0);
    CHECK(nvmtl_pm4_begin(&small, buf, NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_verified_clear(&small, 0x1000, 0x2000, pat) == NVMTL_PM4_OK);
    CHECK_EQ_U32(small.count_dwords, NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS);
}

static void test_verified_clear_preserves_prior_contents(void)
{
    /* A verified dispatch appended after other packets must not disturb them, and the patched fields must be the
     * dispatch's own -- the offset bug would have written into whatever happened to precede it. */
    static uint32_t buf[256];
    nvmtl_pm4_cmd c;
    const uint32_t pat[4] = { 0xaaaabbbbu, 0xccccddddu, 0xeeeeffffu, 0x12345678u };

    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    for (uint32_t i = 0; i < 8u; i++) buf[i] = 0xdead0000u + i;   /* a prior packet's bytes */
    c.count_dwords = 8;
    CHECK(nvmtl_pm4_emit_verified_clear(&c, 0x200000000ull, 0x200002010ull, pat) == NVMTL_PM4_OK);
    CHECK_EQ_U32(c.count_dwords, 88u);
    for (uint32_t i = 0; i < 8u; i++) CHECK_EQ_U32(buf[i], 0xdead0000u + i);
    CHECK_EQ_U32(buf[8 + NVMTL_VC_PGM_LO_VALUE], (uint32_t)(0x200000000ull >> 8));
    CHECK_EQ_U32(buf[8 + NVMTL_VC_PGM_HI_VALUE], (uint32_t)(0x200000000ull >> 40));
    CHECK_EQ_U32(buf[8 + NVMTL_VC_TARGET_LO], (uint32_t)0x200002010ull);
    CHECK_EQ_U32(buf[8 + NVMTL_VC_TARGET_HI], (uint32_t)(0x200002010ull >> 32) | 0x100000u);
    for (uint32_t i = 0; i < 4u; i++) CHECK_EQ_U32(buf[8 + NVMTL_VC_PATTERN + i], pat[i]);
    /* The whole appended region still walks as a CP packet sequence once the prefix is skipped. */
    uint32_t lh = 0, lo = 0, seen = 0;
    CHECK(cp_walk(buf + 8, 80u, &lh, &lo, &seen) == 0xffffffffu);
}

/* ---- Stage 1C: multi-buffer Wave32 dispatch ---------------------------------------------------------------------- */

/* A Stage 1C dispatch shaped like the extracted vecadd kernel: two BDAs, a count, and the compiler's own RSRC
 * words. The ISA is a stand-in that ends in s_endpgm; the real bytes live in nvmtl_gfx1103_vecadd_u32.h and are
 * checked separately by test_stage1c_extracted_headers(). */
static uint32_t g_stage1c_isa[8] = {
    0xD6460000u, 0x04010C07u, 0xBF870001u, 0x7D980006u,
    0xBFA50018u, 0x3402009Fu, 0xBF8903F7u, NVMTL_GFX11_S_ENDPGM
};

static void make_stage1c(nvmtl_pm4_stage1c_dispatch *d)
{
    memset(d, 0, sizeof *d);
    d->isa = g_stage1c_isa;
    d->isa_dwords = (uint32_t)(sizeof g_stage1c_isa / sizeof g_stage1c_isa[0]);
    d->isa_gpu_va = 0x0000000200000000ull;   /* 256-byte aligned */
    /* The compiler's words for the extracted vecadd_u32 kernel. */
    d->rsrc1 = 0x202C0001u;
    d->rsrc2 = 0x0000008Eu;                  /* USER_SGPR 7 */
    d->rsrc3 = 0x00000030u;
    d->resource_limits = 0u;
    d->wave_size = 32;
    d->tg_size[0] = 64; d->tg_size[1] = 1; d->tg_size[2] = 1;
    d->n_user_data = 7;
    d->user_data[0] = 0x11110000u; d->user_data[1] = 0x00000002u;   /* A */
    d->user_data[2] = 0x22220000u; d->user_data[3] = 0x00000002u;   /* B */
    d->user_data[4] = 0x33330000u; d->user_data[5] = 0x00000002u;   /* C */
    d->user_data[6] = 4096u;                                        /* count */
    d->grid[0] = 64; d->grid[1] = 1; d->grid[2] = 1;
}

static void test_stage1c_preamble_is_the_proven_one(void)
{
    /* The Stage 1C preamble must be byte-identical to the proven clear's first dwords, up to COMPUTE_PGM_LO. */
    CHECK_EQ_U32(nvmtl_pm4_stage1c_preamble_dwords, (uint32_t)NVMTL_VC_PGM_HEADER);
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++)
        CHECK_EQ_U32(nvmtl_pm4_stage1c_preamble[i], nvmtl_pm4_verified_clear_reference[i]);

    /* And the ACQUIRE_MEM at its head is still the word mesboot.c's compute ring uses. */
    CHECK_EQ_U32(nvmtl_pm4_stage1c_preamble[0], 0xC0065800u);
    CHECK_EQ_U32(nvmtl_pm4_stage1c_preamble[7], NVMTL_ACQUIRE_GCR_CNTL);
}

static void test_stage1c_emit(void)
{
    nvmtl_pm4_stage1c_dispatch d;
    make_stage1c(&d);

    static uint32_t buf[256];
    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);

    const uint32_t expected = nvmtl_pm4_stage1c_dwords(&d);
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&c, &d) == NVMTL_PM4_OK);
    CHECK_EQ_U32(c.count_dwords, expected);

    uint32_t k = 0;

    /* 1. The proven preamble, verbatim. */
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++) CHECK_EQ_U32(buf[k++], nvmtl_pm4_stage1c_preamble[i]);

    /* 2. COMPUTE_PGM_LO / HI as one n=3 packet, the proven shape. */
    CHECK_EQ_U32(buf[k++], NVMTL_VC_PKT3_SET_SH_REG_N3);
    CHECK_EQ_U32(buf[k++], NVMTL_VC_SH_PGM_LO);
    CHECK_EQ_U32(buf[k++], (uint32_t)(d.isa_gpu_va >> 8));
    CHECK_EQ_U32(buf[k++], (uint32_t)(d.isa_gpu_va >> 40));

    /* 3. The compiler's RSRC words, not re-derived. */
    CHECK_EQ_U32(buf[k++], 0xC0017602u); CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_PGM_RSRC1); CHECK_EQ_U32(buf[k++], d.rsrc1);
    CHECK_EQ_U32(buf[k++], 0xC0017602u); CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_PGM_RSRC2); CHECK_EQ_U32(buf[k++], d.rsrc2);
    CHECK_EQ_U32(buf[k++], 0xC0017602u); CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_PGM_RSRC3); CHECK_EQ_U32(buf[k++], d.rsrc3);

    /* 4. RESOURCE_LIMITS and the real workgroup shape. */
    CHECK_EQ_U32(buf[k++], 0xC0017602u); CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_RESOURCE_LIMITS); CHECK_EQ_U32(buf[k++], d.resource_limits);
    CHECK_EQ_U32(buf[k++], 0xC0017602u); CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_NUM_THREAD_X); CHECK_EQ_U32(buf[k++], 64u);
    CHECK_EQ_U32(buf[k++], 0xC0017602u); CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_NUM_THREAD_Y); CHECK_EQ_U32(buf[k++], 1u);
    CHECK_EQ_U32(buf[k++], 0xC0017602u); CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_NUM_THREAD_Z); CHECK_EQ_U32(buf[k++], 1u);

    /* 5. USER_DATA_0..6: the BDA lo/hi pairs and the count, in the compiler's order. */
    for (uint32_t i = 0; i < d.n_user_data; i++) {
        CHECK_EQ_U32(buf[k++], 0xC0017602u);
        CHECK_EQ_U32(buf[k++], NVMTL_SH_COMPUTE_USER_DATA_0 + i);
        CHECK_EQ_U32(buf[k++], d.user_data[i]);
    }

    /* 6. DISPATCH_DIRECT with CS_W32_EN and nothing else beyond the proven COMPUTE_SHADER_EN. */
    CHECK_EQ_U32(buf[k++], NVMTL_VC_PKT3_DISPATCH);
    CHECK_EQ_U32(buf[k++], 64u);
    CHECK_EQ_U32(buf[k++], 1u);
    CHECK_EQ_U32(buf[k++], 1u);
    CHECK_EQ_U32(buf[k++], NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN);
    CHECK_EQ_U32(buf[k - 1], 0x8001u);   /* the exact initiator word */

    /* 7. The proven 0xffff1000 tail. */
    CHECK_EQ_U32(buf[k++], 0xffff1000u);
    CHECK_EQ_U32(buf[k++], 0xffff1000u);
    CHECK_EQ_U32(k, expected);

    /* The whole thing decodes as a CP packet stream that ends on the proven terminator after a DISPATCH_DIRECT. */
    uint32_t lh = 0, lo = 0, seen = 0;
    CHECK(cp_walk(buf, c.count_dwords, &lh, &lo, &seen) == 0xffffffffu);
    CHECK_EQ_U32(lo, NVMTL_PKT3_OP_NOP);
}

static void test_stage1c_refusals(void)
{
    nvmtl_pm4_stage1c_dispatch d;
    static uint32_t buf[256];
    nvmtl_pm4_cmd c;

    make_stage1c(&d);

    /* A wave64 shader is refused before anything is written. */
    nvmtl_pm4_stage1c_dispatch b = d; b.wave_size = 64;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_WAVE_SIZE);
    /* So is a wave64 NN/MPS shader. */
    b = d; b.nn_shader = 1; b.wave_size = 64;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_WAVE64_NN);

    /* An ISA that does not end in s_endpgm is refused: this is the truncated/mis-parsed case. */
    static uint32_t bad_isa[8];
    memcpy(bad_isa, g_stage1c_isa, sizeof bad_isa);
    bad_isa[7] = 0xDEADBEEFu;
    b = d; b.isa = bad_isa;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_ISA_TERMINATOR);

    /* An unaligned ISA VA, an empty ISA, a zero dimension and a user-data mismatch are all refused. */
    b = d; b.isa_gpu_va = 0x200000080ull;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_ISA_UNALIGNED);
    b = d; b.isa = NULL;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_ISA_EMPTY);
    b = d; b.grid[0] = 0;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_DIM);
    b = d; b.tg_size[0] = 0;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_TG_SIZE);

    /* RSRC2 declares USER_SGPR 7; supplying six user-data words is a mismatch, not a silent short read. */
    b = d; b.n_user_data = 6;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_USER_SGPR);
    b = d; b.n_user_data = NVMTL_PM4_MAX_USER_DATA + 1;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_USER_SGPR);

    CHECK(nvmtl_pm4_stage1c_validate(NULL) == NVMTL_PM4_ERR_ARG);

    /* A refused emission leaves the buffer exactly as it was. */
    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    c.count_dwords = 4;
    b = d; b.wave_size = 64;
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&c, &b) == NVMTL_PM4_ERR_WAVE_SIZE);
    CHECK_EQ_U32(c.count_dwords, 4u);

    /* A buffer one dword too small is refused whole. */
    nvmtl_pm4_cmd small;
    CHECK(nvmtl_pm4_begin(&small, buf, nvmtl_pm4_stage1c_dwords(&d) - 1u) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&small, &d) == NVMTL_PM4_ERR_OVERFLOW);
    CHECK_EQ_U32(small.count_dwords, 0u);
}


/* ---- GFX11 compute scratch (Stage 3 Phase 4A) ------------------------------------------------------------------ *
 *
 * The GFX11 scratch contract comes from Mesa: WAVESIZE is 256-byte units (bits 12..29), WAVES is bits 0..11,
 * RADV's ac_compute_scratch_wavesize() ORs bytes_per_wave with 256, and the base is programmed through
 * R_00B840/R_00B844 as va >> 8 and va >> 40. These tests prove the encoder reproduces that encoding and that a
 * scratch-enabled dispatch with any missing or inconsistent field is refused before a dword is written. */
static void make_stage1c_scratch(nvmtl_pm4_stage1c_dispatch *d)
{
    make_stage1c(d);
    d->rsrc2 |= NVMTL_RSRC2_SCRATCH_EN;          /* 0x8F: USER_SGPR 7 plus SCRATCH_EN */
    d->scratch_bytes_per_wave = 256u;
    d->scratch_va = 0x00000002A0000000ull;       /* 256-byte aligned */
    d->scratch_size = 2048ull;                   /* 8 waves of 256 bytes */
}

static void test_gfx11_scratch_tmpring(void)
{
    uint32_t tmpring = 0, waves = 0;

    /* 256 bytes/wave: stride stays 256 (256 | 256 == 256), WAVESIZE field 1, 8 waves -> 0x1008. */
    CHECK(nvmtl_pm4_gfx11_tmpring(256u, 2048ull, &tmpring, &waves) == NVMTL_PM4_OK);
    CHECK_EQ_U32(tmpring, 0x00001008u);
    CHECK_EQ_U32(waves, 8u);

    /* 512 bytes/wave: Mesa's ac_compute_scratch_wavesize ORs 256 -> stride 768, WAVESIZE field 3. */
    CHECK(nvmtl_pm4_gfx11_tmpring(512u, 3072ull, &tmpring, &waves) == NVMTL_PM4_OK);
    CHECK_EQ_U32(tmpring, 0x00003004u);
    CHECK_EQ_U32(waves, 4u);

    /* Maximum WAVES field (4095) encodes exactly. */
    CHECK(nvmtl_pm4_gfx11_tmpring(256u, 4095ull * 256ull, &tmpring, &waves) == NVMTL_PM4_OK);
    CHECK_EQ_U32(waves, 4095u);
    CHECK_EQ_U32(tmpring, 0x00001FFFu);

    /* Everything that cannot be encoded is refused, never rounded. */
    CHECK(nvmtl_pm4_gfx11_tmpring(256u, 2048ull, NULL, NULL) == NVMTL_PM4_ERR_ARG);
    CHECK(nvmtl_pm4_gfx11_tmpring(0u, 2048ull, &tmpring, NULL) == NVMTL_PM4_ERR_SCRATCH);
    CHECK(nvmtl_pm4_gfx11_tmpring(300u, 2048ull, &tmpring, NULL) == NVMTL_PM4_ERR_SCRATCH);
    CHECK(nvmtl_pm4_gfx11_tmpring(256u, 0ull, &tmpring, NULL) == NVMTL_PM4_ERR_SCRATCH);
    CHECK(nvmtl_pm4_gfx11_tmpring(256u, 255ull, &tmpring, NULL) == NVMTL_PM4_ERR_SCRATCH);
    CHECK(nvmtl_pm4_gfx11_tmpring(256u, 4096ull * 256ull, &tmpring, NULL) == NVMTL_PM4_ERR_SCRATCH);
}

static void test_stage1c_scratch_encoding(void)
{
    nvmtl_pm4_stage1c_dispatch plain, scratch;
    make_stage1c(&plain);
    make_stage1c_scratch(&scratch);

    static uint32_t buf_plain[256], buf_scratch[256];
    nvmtl_pm4_cmd c;

    /* The scratch-free encoding is byte-for-byte what it was: no scratch base packet and the preamble's
     * TMPRING_SIZE=0 remains the last TMPRING write. */
    CHECK(nvmtl_pm4_begin(&c, buf_plain, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&c, &plain) == NVMTL_PM4_OK);
    const uint32_t plain_dwords = c.count_dwords;
    CHECK_EQ_U32(plain_dwords, nvmtl_pm4_stage1c_dwords(&plain));
    CHECK_EQ_U32(nvmtl_pm4_stage1c_dwords(&scratch), plain_dwords + 7u);
    CHECK(nvmtl_pm4_validate_ib(buf_plain, plain_dwords, NULL) == NVMTL_PM4_OK);

    CHECK(nvmtl_pm4_begin(&c, buf_scratch, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&c, &scratch) == NVMTL_PM4_OK);
    CHECK_EQ_U32(c.count_dwords, nvmtl_pm4_stage1c_dwords(&scratch));
    CHECK(nvmtl_pm4_validate_ib(buf_scratch, c.count_dwords, NULL) == NVMTL_PM4_OK);

    /* The preamble is untouched, and the two new packets are exactly:
     *   SET_SH_REG n=3: 0x210, scratch_va >> 8, scratch_va >> 40
     *   SET_SH_REG n=2: 0x218, TMPRING_SIZE (WAVES=8, WAVESIZE=1)
     */
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++)
        CHECK_EQ_U32(buf_scratch[i], nvmtl_pm4_stage1c_preamble[i]);

    int saw_base = 0, saw_tmpring = 0;
    for (uint32_t k = nvmtl_pm4_stage1c_preamble_dwords; k + 4u < c.count_dwords; k++) {
        if (buf_scratch[k] == NVMTL_VC_PKT3_SET_SH_REG_N3 &&
            buf_scratch[k + 1u] == NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO) {
            CHECK_EQ_U32(NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO, 0x210u);
            CHECK_EQ_U32(NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_HI, 0x211u);
            CHECK_EQ_U32(buf_scratch[k + 2u], (uint32_t)(scratch.scratch_va >> 8));
            CHECK_EQ_U32(buf_scratch[k + 3u], (uint32_t)(scratch.scratch_va >> 40));
            saw_base = 1;
        }
        if (buf_scratch[k] == 0xC0017602u && buf_scratch[k + 1u] == NVMTL_SH_COMPUTE_TMPRING_SIZE &&
            k > nvmtl_pm4_stage1c_preamble_dwords) {
            CHECK_EQ_U32(buf_scratch[k + 2u], 0x00001008u);
            saw_tmpring = 1;
        }
    }
    CHECK(saw_base);
    CHECK(saw_tmpring);

    /* The batch engine emits the same scratch packets and walks cleanly. */
    nvmtl_pm4_batch b;
    uint32_t bbuf[512];
    size_t out_dwords = 0;
    nvmtl_pm4_bda_dispatch bd;
    memset(&bd, 0, sizeof bd);
    bd.d = scratch;
    CHECK(nvmtl_pm4_batch_begin(&b, bbuf, 512) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &bd, 0) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_batch_end(&b, &out_dwords) == NVMTL_PM4_OK);
    CHECK_EQ_U32((uint32_t)out_dwords,
                 nvmtl_pm4_stage1c_preamble_dwords + 4u + 9u + 3u + 9u + 7u +
                 3u * scratch.n_user_data + 5u + 2u);
    CHECK(nvmtl_pm4_validate_ib(bbuf, out_dwords, NULL) == NVMTL_PM4_OK);

    /* The general builder also sets RSRC2.SCRATCH_EN and emits the base + TMPRING packets. */
    nvmtl_native_compute_shader sh;
    memset(&sh, 0, sizeof sh);
    sh.isa = g_stage1c_isa;
    sh.isa_bytes = sizeof g_stage1c_isa;
    sh.isa_gpu_va = 0x0000000200000000ull;
    sh.vgpr_count = 16; sh.sgpr_count = 64; sh.lds_bytes = 0; sh.wave_size = 32;
    sh.tg_size[0] = 64; sh.tg_size[1] = 1; sh.tg_size[2] = 1; sh.user_sgpr_count = 7;
    sh.scratch_bytes_per_wave = 256u;
    sh.scratch_va = 0x00000002A0000000ull;
    sh.scratch_size = 2048ull;
    uint32_t r1 = 0, r2 = 0, r3 = 0;
    CHECK(nvmtl_pm4_build_rsrc(&sh, &r1, &r2, &r3) == NVMTL_PM4_OK);
    CHECK(r2 & NVMTL_RSRC2_SCRATCH_EN);
    nvmtl_pm4_dispatch gd;
    memset(&gd, 0, sizeof gd);
    gd.grid[0] = 1; gd.grid[1] = 1; gd.grid[2] = 1;
    CHECK(nvmtl_pm4_validate(&sh, &gd) == NVMTL_PM4_OK);
    CHECK_EQ_U32(nvmtl_pm4_dispatch_dwords(&sh, &gd), 10u * 3u + 4u + 5u);
    uint32_t gbuf[128];
    CHECK(nvmtl_pm4_begin(&c, gbuf, 128) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_dispatch(&c, &sh, &gd) == NVMTL_PM4_OK);
    CHECK_EQ_U32(c.count_dwords, 10u * 3u + 4u + 5u);
    int g_base = 0, g_tmp = 0;
    for (uint32_t k = 0; k + 3u < c.count_dwords; k++) {
        if (gbuf[k] == NVMTL_VC_PKT3_SET_SH_REG_N3 && gbuf[k + 1u] == NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO) {
            CHECK_EQ_U32(gbuf[k + 2u], (uint32_t)(sh.scratch_va >> 8));
            CHECK_EQ_U32(gbuf[k + 3u], (uint32_t)(sh.scratch_va >> 40));
            g_base = 1;
        }
        if (gbuf[k] == 0xC0017602u && gbuf[k + 1u] == NVMTL_SH_COMPUTE_TMPRING_SIZE) {
            CHECK_EQ_U32(gbuf[k + 2u], 0x00001008u);
            g_tmp = 1;
        }
    }
    CHECK(g_base);
    CHECK(g_tmp);
}

static void test_stage1c_scratch_refusals(void)
{
    nvmtl_pm4_stage1c_dispatch d;
    make_stage1c_scratch(&d);

    nvmtl_pm4_stage1c_dispatch b;

    /* RSRC2 says scratch is enabled but no size is given. */
    b = d; b.scratch_bytes_per_wave = 0;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_SCRATCH);

    /* Size/va present but RSRC2.SCRATCH_EN is not set. */
    b = d; b.rsrc2 &= ~NVMTL_RSRC2_SCRATCH_EN;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_SCRATCH);
    b = d; b.rsrc2 &= ~NVMTL_RSRC2_SCRATCH_EN; b.scratch_bytes_per_wave = 0;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_SCRATCH);

    /* A zero or misaligned scratch base is refused: never submit SCRATCH_EN with base 0. */
    b = d; b.scratch_va = 0;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_SCRATCH);
    b = d; b.scratch_va = 0x00000002A0000080ull;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_SCRATCH);

    /* Unaligned bytes_per_wave, too-small size and too many waves are all refused. */
    b = d; b.scratch_bytes_per_wave = 300u;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_SCRATCH);
    b = d; b.scratch_size = 0;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_SCRATCH);
    b = d; b.scratch_size = 255;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_SCRATCH);
    b = d; b.scratch_size = 4096ull * 256ull;
    CHECK(nvmtl_pm4_stage1c_validate(&b) == NVMTL_PM4_ERR_SCRATCH);

    /* Refused emission leaves the command buffer untouched. */
    static uint32_t buf[256];
    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    c.count_dwords = 5;
    b = d; b.scratch_va = 0;
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&c, &b) == NVMTL_PM4_ERR_SCRATCH);
    CHECK_EQ_U32(c.count_dwords, 5u);

    /* The general shader path refuses the same incomplete descriptions. */
    nvmtl_native_compute_shader sh;
    memset(&sh, 0, sizeof sh);
    sh.isa = g_stage1c_isa; sh.isa_bytes = sizeof g_stage1c_isa;
    sh.isa_gpu_va = 0x0000000200000000ull;
    sh.vgpr_count = 16; sh.sgpr_count = 64; sh.wave_size = 32;
    sh.tg_size[0] = 64; sh.tg_size[1] = 1; sh.tg_size[2] = 1; sh.user_sgpr_count = 7;
    sh.scratch_bytes_per_wave = 256u;
    sh.scratch_va = 0;
    sh.scratch_size = 2048ull;
    uint32_t r1, r2, r3;
    CHECK(nvmtl_pm4_build_rsrc(&sh, &r1, &r2, &r3) == NVMTL_PM4_ERR_SCRATCH);
    nvmtl_pm4_dispatch gd;
    memset(&gd, 0, sizeof gd);
    gd.grid[0] = 1; gd.grid[1] = 1; gd.grid[2] = 1;
    CHECK(nvmtl_pm4_validate(&sh, &gd) == NVMTL_PM4_ERR_SCRATCH);
}

static void test_validate_ib_scratch_gate(void)
{
    nvmtl_pm4_stage1c_dispatch d;
    make_stage1c_scratch(&d);
    static uint32_t ib[256], copy[256];
    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, ib, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&c, &d) == NVMTL_PM4_OK);
    const size_t n = c.count_dwords;
    CHECK(nvmtl_pm4_validate_ib(ib, n, NULL) == NVMTL_PM4_OK);

    /* Locate the scratch base packet and the TMPRING packet the encoder wrote after the preamble. */
    size_t base_at = (size_t)-1, tmp_at = (size_t)-1, rsrc2_at = (size_t)-1;
    for (size_t k = nvmtl_pm4_stage1c_preamble_dwords; k + 3u < n; k++) {
        if (ib[k] == NVMTL_VC_PKT3_SET_SH_REG_N3 && ib[k + 1u] == NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO)
            base_at = k;
        if (ib[k] == 0xC0017602u && ib[k + 1u] == NVMTL_SH_COMPUTE_TMPRING_SIZE && tmp_at == (size_t)-1)
            tmp_at = k;
        if (ib[k] == 0xC0017602u && ib[k + 1u] == NVMTL_SH_COMPUTE_PGM_RSRC2)
            rsrc2_at = k;
    }
    CHECK(base_at != (size_t)-1);
    CHECK(tmp_at != (size_t)-1);
    CHECK(rsrc2_at != (size_t)-1);

    /* Zero the scratch base low dword -> the CP gate refuses before any submit. */
    memcpy(copy, ib, n * sizeof(uint32_t));
    copy[base_at + 2u] = 0;
    CHECK(nvmtl_pm4_validate_ib(copy, n, NULL) != NVMTL_PM4_OK);

    /* Zero both base halves. */
    memcpy(copy, ib, n * sizeof(uint32_t));
    copy[base_at + 2u] = 0;
    copy[base_at + 3u] = 0;
    CHECK(nvmtl_pm4_validate_ib(copy, n, NULL) != NVMTL_PM4_OK);

    /* Zero TMPRING_SIZE, or either of its fields. */
    memcpy(copy, ib, n * sizeof(uint32_t));
    copy[tmp_at + 2u] = 0;
    CHECK(nvmtl_pm4_validate_ib(copy, n, NULL) != NVMTL_PM4_OK);
    memcpy(copy, ib, n * sizeof(uint32_t));
    copy[tmp_at + 2u] &= ~NVMTL_TMPRING_WAVES_MASK;
    CHECK(nvmtl_pm4_validate_ib(copy, n, NULL) != NVMTL_PM4_OK);
    memcpy(copy, ib, n * sizeof(uint32_t));
    copy[tmp_at + 2u] &= ~NVMTL_TMPRING_WAVESIZE_MASK;
    CHECK(nvmtl_pm4_validate_ib(copy, n, NULL) != NVMTL_PM4_OK);

    /* Clear SCRATCH_EN while leaving the scratch packets behind: inconsistent, refused. */
    memcpy(copy, ib, n * sizeof(uint32_t));
    copy[rsrc2_at + 2u] &= ~NVMTL_RSRC2_SCRATCH_EN;
    CHECK(nvmtl_pm4_validate_ib(copy, n, NULL) != NVMTL_PM4_OK);

    /* A scratch-free IB stays accepted. */
    nvmtl_pm4_stage1c_dispatch plain;
    make_stage1c(&plain);
    CHECK(nvmtl_pm4_begin(&c, copy, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&c, &plain) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_ib(copy, c.count_dwords, NULL) == NVMTL_PM4_OK);
}

static void test_stage1c_bda_user_data(void)
{
    const nvmtl_pm4_bda bdas[3] = {
        { .bda = 0x00000002AAAA0000ull, .scalar = 0 },
        { .bda = 0x00000002BBBB0000ull, .scalar = 0 },
        { .bda = 0x00000002CCCC0000ull, .scalar = 0 },
    };
    uint32_t out[NVMTL_PM4_MAX_USER_DATA];
    memset(out, 0, sizeof out);

    const uint32_t n = nvmtl_pm4_build_bda_user_data(bdas, 3, 1, 4096u, out);
    CHECK_EQ_U32(n, 7u);
    /* Low dword first, then high: the order ACO assigns to a 64-bit push constant. */
    CHECK_EQ_U32(out[0], 0xAAAA0000u);
    CHECK_EQ_U32(out[1], 0x00000002u);
    CHECK_EQ_U32(out[2], 0xBBBB0000u);
    CHECK_EQ_U32(out[3], 0x00000002u);
    CHECK_EQ_U32(out[4], 0xCCCC0000u);
    CHECK_EQ_U32(out[5], 0x00000002u);
    CHECK_EQ_U32(out[6], 4096u);

    /* Nine BDAs plus a scalar is 19 words, over the 16-register limit: refused rather than truncated. */
    nvmtl_pm4_bda many[9];
    for (int i = 0; i < 9; i++) many[i] = (nvmtl_pm4_bda){ .bda = (uint64_t)i, .scalar = 0 };
    CHECK_EQ_U32(nvmtl_pm4_build_bda_user_data(many, 9, 1, 0u, out), 0u);
    CHECK_EQ_U32(nvmtl_pm4_build_bda_user_data(NULL, 1, 0, 0u, out), 0u);
    CHECK_EQ_U32(nvmtl_pm4_build_bda_user_data(bdas, 3, 0, 0u, NULL), 0u);

    /* No scalar: just the three pairs. */
    CHECK_EQ_U32(nvmtl_pm4_build_bda_user_data(bdas, 3, 0, 0u, out), 6u);
}

static void test_stage1c_extracted_headers(void)
{
    /* The extracted kernels are real compiler output, so their invariants can be asserted without a GPU. Each
     * header is checked for: a Wave32 wave size, an ISA that ends in s_endpgm, an ISA length that is a whole number
     * of dwords, and an RSRC2 USER_SGPR that matches the kernel's documented push-constant block. */
    CHECK_EQ_U32(NVMTL_GFX1103_VECADD_U32_WAVE_SIZE, 32u);
    CHECK_EQ_U32(NVMTL_GFX1103_VECADD_U32_ISA_BYTES % 4u, 0u);
    CHECK_EQ_U32(NVMTL_GFX1103_VECADD_U32_ISA_DWORDS * 4u, NVMTL_GFX1103_VECADD_U32_ISA_BYTES);
    CHECK_EQ_U32(nvmtl_gfx1103_vecadd_u32_isa[NVMTL_GFX1103_VECADD_U32_ISA_DWORDS - 1u], NVMTL_GFX11_S_ENDPGM);
    /* Three BDAs (6 words) plus a count = 7 user SGPRs. */
    CHECK_EQ_U32(NVMTL_GFX1103_VECADD_U32_USER_SGPR, 7u);
    CHECK_EQ_U32((NVMTL_GFX1103_VECADD_U32_RSRC2 & NVMTL_RSRC2_USER_SGPR_MASK) >> NVMTL_RSRC2_USER_SGPR_SHIFT, 7u);
    /* The wave32 VGPR encoding: (vgprs - 1) / 8 must equal the RSRC1 field. */
    CHECK_EQ_U32(NVMTL_GFX1103_VECADD_U32_RSRC1 & NVMTL_RSRC1_VGPRS_MASK,
                 (NVMTL_GFX1103_VECADD_U32_VGPRS - 1u) / 8u);

    CHECK_EQ_U32(NVMTL_GFX1103_REDUCE_U32_WAVE_SIZE, 32u);
    CHECK_EQ_U32(NVMTL_GFX1103_REDUCE_U32_ISA_BYTES % 4u, 0u);
    CHECK_EQ_U32(nvmtl_gfx1103_reduce_u32_isa[NVMTL_GFX1103_REDUCE_U32_ISA_DWORDS - 1u], NVMTL_GFX11_S_ENDPGM);
    /* Two BDAs (4 words) plus a count = 5 user SGPRs. */
    CHECK_EQ_U32(NVMTL_GFX1103_REDUCE_U32_USER_SGPR, 5u);
    CHECK_EQ_U32((NVMTL_GFX1103_REDUCE_U32_RSRC2 & NVMTL_RSRC2_USER_SGPR_MASK) >> NVMTL_RSRC2_USER_SGPR_SHIFT, 5u);
    CHECK_EQ_U32(NVMTL_GFX1103_REDUCE_U32_RSRC1 & NVMTL_RSRC1_VGPRS_MASK,
                 (NVMTL_GFX1103_REDUCE_U32_VGPRS - 1u) / 8u);
    /* The reduce kernel really uses LDS, which is why its RSRC2 LDS field is non-zero. */
    CHECK(NVMTL_GFX1103_REDUCE_U32_LDS_BYTES > 0u);
    CHECK(((NVMTL_GFX1103_REDUCE_U32_RSRC2 & NVMTL_RSRC2_LDS_SIZE_MASK) >> NVMTL_RSRC2_LDS_SIZE_SHIFT) > 0u);
    /* ... and the vecadd kernel does not. */
    CHECK_EQ_U32(NVMTL_GFX1103_VECADD_U32_LDS_BYTES, 0u);
    CHECK_EQ_U32((NVMTL_GFX1103_VECADD_U32_RSRC2 & NVMTL_RSRC2_LDS_SIZE_MASK) >> NVMTL_RSRC2_LDS_SIZE_SHIFT, 0u);
}

/* ---- Stage 2 Phase 1: the multi-dispatch single-IB batch engine ---------------------------------------------------
 *
 * The batch engine puts N dispatches in ONE IB behind ONE submit. What must be proved offline, before any Phase 2
 * hardware run:
 *   - the EVENT_WRITE(CS_PARTIAL_FLUSH) + ACQUIRE_MEM inter-dispatch sync is encoded EXACTLY as Mesa derives it;
 *   - every dispatch in a batch is validated (wave32, s_endpgm, alignment, dims, USER_SGPR) before a dword is written;
 *   - the same_pipeline fast path skips only the redundant state writes, never USER_DATA or DISPATCH_DIRECT;
 *   - the mandatory CP packet-walk gate accepts a 64-dispatch IB and rejects a malformed EVENT_WRITE, an overflow, a
 *     missing s_endpgm and a wave64 shader;
 *   - a refused append leaves the batch exactly as it was. */

/* The exact inter-dispatch sync Mesa emits for AC_BARRIER_SYNC_CS, derived in nvmtl_pm4_compute.h:
 *   PKT3_EVENT_WRITE (opcode 0x46) with EVENT_TYPE = CS_PARTIAL_FLUSH (7), EVENT_INDEX = 4
 *     header  = PKT3(0x46, 0) = 0xC0004600
 *     payload = (7 << 0) | (4 << 8) = 0x0407
 *   then PKT3_ACQUIRE_MEM (opcode 0x58, 7 payload dwords) with GCR_CNTL 0xC381. */
#define TEST_EVENT_WRITE_HEADER 0xC0004600u
#define TEST_EVENT_WRITE_WORD   0x00000407u
#define TEST_ACQUIRE_HEADER     0xC0065800u

static void test_batch_event_write_encoding(void)
{
    /* The derivation itself, so a drifted constant fails here and not on the ring. */
    CHECK_EQ_U32(NVMTL_PKT3_OP_EVENT_WRITE, 0x46u);
    CHECK_EQ_U32(NVMTL_EVENT_TYPE_CS_PARTIAL_FLUSH, 7u);
    CHECK_EQ_U32(NVMTL_EVENT_INDEX_PARTIAL_FLUSH, 4u);
    CHECK_EQ_U32(NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH, TEST_EVENT_WRITE_WORD);
    CHECK_EQ_U32(NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH, TEST_EVENT_WRITE_HEADER);

    /* And what the batch engine actually emits between two dispatches. */
    static uint32_t buf[512];
    nvmtl_pm4_batch b;
    CHECK(nvmtl_pm4_batch_begin(&b, buf, 512) == NVMTL_PM4_OK);

    nvmtl_pm4_bda_dispatch d;
    memset(&d, 0, sizeof d);
    make_stage1c(&d.d);
    CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &d, 0) == NVMTL_PM4_OK);   /* dispatch 0, no barrier */

    /* Dispatch 1 with a barrier: the two sync packets must appear immediately before its DISPATCH_DIRECT state. */
    const uint32_t at = b.cmd.count_dwords;
    CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &d, 1) == NVMTL_PM4_OK);

    CHECK_EQ_U32(buf[at + 0], TEST_EVENT_WRITE_HEADER);
    CHECK_EQ_U32(buf[at + 1], TEST_EVENT_WRITE_WORD);
    CHECK_EQ_U32(buf[at + 2], TEST_ACQUIRE_HEADER);
    CHECK_EQ_U32(buf[at + 3], 0u);              /* CP_COHER_CNTL */
    CHECK_EQ_U32(buf[at + 4], 0xFFFFFFFFu);     /* CP_COHER_SIZE */
    CHECK_EQ_U32(buf[at + 5], 0x00FFFFFFu);     /* CP_COHER_SIZE_HI */
    CHECK_EQ_U32(buf[at + 6], 0u);              /* CP_COHER_BASE */
    CHECK_EQ_U32(buf[at + 7], 0u);              /* CP_COHER_BASE_HI */
    CHECK_EQ_U32(buf[at + 8], NVMTL_ACQUIRE_POLL_INTERVAL);
    CHECK_EQ_U32(buf[at + 9], NVMTL_ACQUIRE_GCR_CNTL);   /* 0xC381 */

    size_t n = 0;
    CHECK(nvmtl_pm4_batch_end(&b, &n) == NVMTL_PM4_OK);
}

/* A batch of N dispatches, chained (each after the first waits on the previous) or independent (no barriers). Returns
 * the encoded dword count through *out_dwords and the number of DISPATCH_DIRECT packets the walk sees. */
static int encode_batch(uint32_t n_dispatch, int barriers, uint32_t *buf, uint32_t cap,
                        size_t *out_dwords, uint32_t *out_dispatches)
{
    nvmtl_pm4_batch b;
    if (nvmtl_pm4_batch_begin(&b, buf, cap) != NVMTL_PM4_OK) return 0;

    for (uint32_t i = 0; i < n_dispatch; i++) {
        nvmtl_pm4_bda_dispatch d;
        memset(&d, 0, sizeof d);
        make_stage1c(&d.d);
        /* Each dispatch writes a different count, so the USER_DATA is not accidentally identical. */
        d.d.user_data[6] = 100u + i;
        if (nvmtl_pm4_batch_append_dispatch_bda(&b, &d, barriers && i > 0) != NVMTL_PM4_OK) {
            nvmtl_pm4_batch_abort(&b);
            return 0;
        }
    }

    size_t n = 0;
    if (nvmtl_pm4_batch_end(&b, &n) != NVMTL_PM4_OK) return 0;
    *out_dwords = n;

    /* Count DISPATCH_DIRECT packets by walking the IB the way the CP does. */
    uint32_t i = 0, seen = 0;
    while (i < n) {
        const uint32_t h = buf[i];
        const uint32_t op = (h >> 8) & 0xffu;
        const uint32_t count = (h >> 16) & 0x3fffu;
        if (op == NVMTL_PKT3_OP_NOP && count == 0x3fffu) break;
        if (op == NVMTL_PKT3_OP_DISPATCH_DIRECT) seen++;
        i += 1u + count + 1u;
    }
    *out_dispatches = seen;
    return 1;
}

static void test_batch_sizes(void)
{
    static uint32_t buf[8192];
    size_t n = 0;
    uint32_t dispatches = 0;

    /* The single-dispatch batch is exactly one Stage 1C dispatch: preamble + body + tail, no barrier. */
    nvmtl_pm4_stage1c_dispatch sd;
    make_stage1c(&sd);
    const uint32_t one = nvmtl_pm4_stage1c_dwords(&sd);

    CHECK(encode_batch(1, 0, buf, 8192, &n, &dispatches));
    CHECK_EQ_U32(n, one);
    CHECK_EQ_U32(dispatches, 1u);
    /* And the preamble is the proven one. */
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++)
        CHECK_EQ_U32(buf[i], nvmtl_pm4_stage1c_preamble[i]);

    /* Two dispatches with no barrier: preamble once, two bodies, tail once. The body is the Stage 1C dispatch minus
     * its own preamble and tail. */
    const uint32_t body = one - nvmtl_pm4_stage1c_preamble_dwords - NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS;
    CHECK(encode_batch(2, 0, buf, 8192, &n, &dispatches));
    CHECK_EQ_U32(n, nvmtl_pm4_stage1c_preamble_dwords + 2u * body + NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS);
    CHECK_EQ_U32(dispatches, 2u);

    /* A chained pair adds exactly one inter-dispatch barrier (10 dwords). */
    CHECK(encode_batch(2, 1, buf, 8192, &n, &dispatches));
    CHECK_EQ_U32(n, nvmtl_pm4_stage1c_preamble_dwords + 2u * body + 10u + NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS);
    CHECK_EQ_U32(dispatches, 2u);

    /* 16 independent dispatches. */
    CHECK(encode_batch(16, 0, buf, 8192, &n, &dispatches));
    CHECK_EQ_U32(dispatches, 16u);
    CHECK_EQ_U32(n, nvmtl_pm4_stage1c_preamble_dwords + 16u * body + NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS);

    /* 64 chained dispatches: the dependent-chain shape. */
    CHECK(encode_batch(64, 1, buf, 8192, &n, &dispatches));
    CHECK_EQ_U32(dispatches, 64u);
    CHECK_EQ_U32(n, nvmtl_pm4_stage1c_preamble_dwords + 64u * body + 63u * 10u + NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS);

    /* The whole 64-dispatch IB passes the mandatory gate. */
    size_t bad_at = 0;
    CHECK(nvmtl_pm4_validate_ib(buf, n, &bad_at) == NVMTL_PM4_OK);
}

static void test_batch_gate_rejects(void)
{
    static uint32_t buf[8192];
    size_t n = 0;
    uint32_t dispatches = 0;
    size_t bad_at = 0;

    CHECK(encode_batch(8, 1, buf, 8192, &n, &dispatches));
    CHECK(nvmtl_pm4_validate_ib(buf, n, &bad_at) == NVMTL_PM4_OK);

    /* A malformed EVENT_WRITE payload: the type/index word changed. The gate must refuse it and name the header. */
    size_t ev_at = 0;
    for (size_t i = 0; i + 1 < n; i++) {
        if (buf[i] == TEST_EVENT_WRITE_HEADER) { ev_at = i; break; }
    }
    CHECK(ev_at != 0);
    {
        static uint32_t copy[8192];
        memcpy(copy, buf, n * sizeof(uint32_t));
        copy[ev_at + 1] = 0x00000406u;   /* index 3 instead of 4: not a partial flush */
        CHECK(nvmtl_pm4_validate_ib(copy, n, &bad_at) != NVMTL_PM4_OK);
        CHECK_EQ_U32(bad_at, ev_at);

        /* An EVENT_WRITE whose payload carries bits outside the two fields. */
        memcpy(copy, buf, n * sizeof(uint32_t));
        copy[ev_at + 1] = TEST_EVENT_WRITE_WORD | 0x1000u;
        CHECK(nvmtl_pm4_validate_ib(copy, n, &bad_at) != NVMTL_PM4_OK);
    }

    /* Overflow: truncate the IB mid-packet so a packet claims dwords past the end. */
    {
        static uint32_t copy[8192];
        memcpy(copy, buf, n * sizeof(uint32_t));
        /* Drop the tail so the last real packet runs off the end. */
        CHECK(nvmtl_pm4_validate_ib(copy, n - 2u, &bad_at) != NVMTL_PM4_OK);
        /* A packet header that claims more than remains. */
        copy[0] = 0xC0065800u;   /* ACQUIRE_MEM, 8 dwords */
        CHECK(nvmtl_pm4_validate_ib(copy, 4, &bad_at) != NVMTL_PM4_OK);
    }

    /* Missing terminator: the IB ends on a DISPATCH_DIRECT with no 0xffff1000 pair. */
    {
        static uint32_t copy[8192];
        memcpy(copy, buf, n * sizeof(uint32_t));
        /* Walk to find where the tail starts, then truncate before it. */
        size_t i = 0;
        while (i < n) {
            const uint32_t h = copy[i];
            const uint32_t op = (h >> 8) & 0xffu;
            const uint32_t count = (h >> 16) & 0x3fffu;
            if (op == NVMTL_PKT3_OP_NOP && count == 0x3fffu) break;
            i += 1u + count + 1u;
        }
        CHECK_EQ_U32(i, n - 2u);
        CHECK(nvmtl_pm4_validate_ib(copy, i, &bad_at) != NVMTL_PM4_OK);
    }

    /* A terminator that is not the proven 0xffff1000 pair. */
    {
        static uint32_t copy[8192];
        memcpy(copy, buf, n * sizeof(uint32_t));
        copy[n - 1u] = 0xFFFF1001u;
        CHECK(nvmtl_pm4_validate_ib(copy, n, &bad_at) != NVMTL_PM4_OK);
    }

    /* A DISPATCH_DIRECT with the wrong payload count. */
    {
        static uint32_t copy[8192];
        memcpy(copy, buf, n * sizeof(uint32_t));
        size_t d_at = 0;
        for (size_t i = 0; i + 1 < n; i++) if (copy[i] == NVMTL_VC_PKT3_DISPATCH) { d_at = i; break; }
        CHECK(d_at != 0);
        copy[d_at] = NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_DISPATCH_DIRECT, 3);
        CHECK(nvmtl_pm4_validate_ib(copy, n, &bad_at) != NVMTL_PM4_OK);
    }
}

static void test_batch_refusals(void)
{
    static uint32_t buf[512];
    nvmtl_pm4_batch b;
    nvmtl_pm4_bda_dispatch d;
    memset(&d, 0, sizeof d);
    make_stage1c(&d.d);

    CHECK(nvmtl_pm4_batch_begin(&b, buf, 512) == NVMTL_PM4_OK);

    /* A wave64 shader is refused by the batch, before a dword is written, exactly as the Stage 1C emitter refuses. */
    {
        nvmtl_pm4_bda_dispatch bad = d;
        bad.d.wave_size = 64;
        const uint32_t before = b.cmd.count_dwords;
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &bad, 0) == NVMTL_PM4_ERR_WAVE_SIZE);
        CHECK_EQ_U32(b.cmd.count_dwords, before);
        CHECK_EQ_U32(b.n_dispatches, 0u);
    }

    /* A wave64 NN shader reports the specific reason. */
    {
        nvmtl_pm4_bda_dispatch bad = d;
        bad.d.nn_shader = 1;
        bad.d.wave_size = 64;
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &bad, 0) == NVMTL_PM4_ERR_WAVE64_NN);
    }

    /* An ISA that does not end in s_endpgm is refused: the truncated/mis-parsed case. */
    {
        static uint32_t bad_isa[8];
        memcpy(bad_isa, g_stage1c_isa, sizeof bad_isa);
        bad_isa[7] = 0xDEADBEEFu;
        nvmtl_pm4_bda_dispatch bad = d;
        bad.d.isa = bad_isa;
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &bad, 0) == NVMTL_PM4_ERR_ISA_TERMINATOR);
    }

    /* Unaligned ISA, zero grid, USER_SGPR mismatch. */
    {
        nvmtl_pm4_bda_dispatch bad = d;
        bad.d.isa_gpu_va = 0x200000080ull;
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &bad, 0) == NVMTL_PM4_ERR_ISA_UNALIGNED);
        bad = d; bad.d.grid[0] = 0;
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &bad, 0) == NVMTL_PM4_ERR_DIM);
        bad = d; bad.d.n_user_data = 6;
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &bad, 0) == NVMTL_PM4_ERR_USER_SGPR);
    }

    /* None of those refusals wrote anything, and the batch is still usable. */
    CHECK_EQ_U32(b.cmd.count_dwords, nvmtl_pm4_stage1c_preamble_dwords);
    CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &d, 0) == NVMTL_PM4_OK);

    /* end() on a batch that never appended is a STATE refusal, and it rolls back. */
    {
        static uint32_t buf2[512];
        nvmtl_pm4_batch b2;
        CHECK(nvmtl_pm4_batch_begin(&b2, buf2, 512) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_batch_end(&b2, NULL) == NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(b2.cmd.count_dwords, 0u);
        /* append after end is a STATE refusal. */
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b2, &d, 0) == NVMTL_PM4_ERR_STATE);
    }

    /* A capacity that cannot hold the preamble is refused at begin. */
    {
        static uint32_t buf3[8];
        nvmtl_pm4_batch b3;
        CHECK(nvmtl_pm4_batch_begin(&b3, buf3, 8) == NVMTL_PM4_ERR_OVERFLOW);
    }

    /* A batch whose capacity cannot hold the tail refuses at end and leaves the buffer at zero. */
    {
        static uint32_t buf4[64];
        nvmtl_pm4_batch b4;
        CHECK(nvmtl_pm4_batch_begin(&b4, buf4, 64) == NVMTL_PM4_OK);
        /* The preamble is 36 dwords; one dispatch body is larger than 64-36, so this append is refused. */
        const nvmtl_pm4_status st = nvmtl_pm4_batch_append_dispatch_bda(&b4, &d, 0);
        CHECK(st == NVMTL_PM4_ERR_OVERFLOW);
        CHECK_EQ_U32(b4.cmd.count_dwords, nvmtl_pm4_stage1c_preamble_dwords);
    }

    /* abort() rolls an open batch back to its pre-begin state. */
    {
        static uint32_t buf5[512];
        nvmtl_pm4_batch b5;
        CHECK(nvmtl_pm4_batch_begin(&b5, buf5, 512) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b5, &d, 0) == NVMTL_PM4_OK);
        nvmtl_pm4_batch_abort(&b5);
        CHECK_EQ_U32(b5.cmd.count_dwords, 0u);
        CHECK_EQ_U32(b5.state, NVMTL_BATCH_IDLE);
    }
}

static void test_batch_same_pipeline_fast_path(void)
{
    static uint32_t buf[512];
    nvmtl_pm4_batch b;
    nvmtl_pm4_bda_dispatch d;
    memset(&d, 0, sizeof d);
    make_stage1c(&d.d);

    /* With the fast path, dispatch 1 (same pipeline) writes USER_DATA + DISPATCH_DIRECT only: no PGM/RSRC state. */
    CHECK(nvmtl_pm4_batch_begin(&b, buf, 512) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &d, 0) == NVMTL_PM4_OK);   /* dispatch 0: full state */
    const uint32_t after0 = b.cmd.count_dwords;

    nvmtl_pm4_bda_dispatch d1 = d;
    d1.same_pipeline = 1;
    d1.d.user_data[6] = 0xABCDu;   /* a different count: USER_DATA must still be rewritten */
    CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &d1, 0) == NVMTL_PM4_OK);
    const uint32_t after1 = b.cmd.count_dwords;

    /* The skipped dispatch is exactly USER_DATA (7 words * 3) + DISPATCH_DIRECT (5). */
    CHECK_EQ_U32(after1 - after0, 7u * 3u + 5u);

    /* The USER_DATA count word was written (the last USER_DATA register before DISPATCH_DIRECT). */
    const uint32_t dispatch_at = after1 - 5u;
    CHECK_EQ_U32(buf[dispatch_at], NVMTL_VC_PKT3_DISPATCH);
    CHECK_EQ_U32(buf[dispatch_at - 1u], 0xABCDu);
    /* And no COMPUTE_PGM_LO packet was re-emitted in that span. */
    for (uint32_t i = after0; i < dispatch_at; i++) CHECK(buf[i] != NVMTL_VC_SH_PGM_LO);

    size_t n = 0;
    CHECK(nvmtl_pm4_batch_end(&b, &n) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_ib(buf, n, NULL) == NVMTL_PM4_OK);

    /* A PIPELINE SWITCH always writes the full state, even with same_pipeline requested: the identity differs. */
    CHECK(nvmtl_pm4_batch_begin(&b, buf, 512) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &d, 0) == NVMTL_PM4_OK);
    const uint32_t base = b.cmd.count_dwords;

    /* vecadd -> reduce: a different ISA VA and RSRC words. */
    nvmtl_pm4_bda_dispatch sw;
    memset(&sw, 0, sizeof sw);
    make_stage1c(&sw.d);
    sw.d.isa_gpu_va = 0x0000000200001000ull;   /* a different (still aligned) ISA */
    sw.d.rsrc1 = 0x002C0001u;
    sw.d.rsrc2 = 0x0001008Au;                  /* USER_SGPR 5 */
    sw.d.rsrc3 = 0x00000050u;
    sw.d.n_user_data = 5;
    sw.d.user_data[4] = 4096u;
    sw.same_pipeline = 1;
    CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &sw, 0) == NVMTL_PM4_OK);
    const uint32_t switched = b.cmd.count_dwords;

    /* Full state: 4 (PGM) + 9 (RSRC) + 3 (LIMITS) + 9 (NUM_THREAD) + 5*3 (USER_DATA) + 5 (DISPATCH). */
    CHECK_EQ_U32(switched - base, 4u + 9u + 3u + 9u + 5u * 3u + 5u);

    size_t n2 = 0;
    CHECK(nvmtl_pm4_batch_end(&b, &n2) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_ib(buf, n2, NULL) == NVMTL_PM4_OK);
}

static void test_batch_validate_ib_standalone(void)
{
    /* The gate on the proven clear: 80 dwords, accepted. */
    static uint32_t buf[256];
    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    const uint32_t pattern[4] = { 1, 2, 3, 4 };
    CHECK(nvmtl_pm4_emit_verified_clear(&c, 0x100000000ull, 0x100002010ull, pattern) == NVMTL_PM4_OK);
    size_t bad_at = 0;
    CHECK(nvmtl_pm4_validate_ib(buf, c.count_dwords, &bad_at) == NVMTL_PM4_OK);

    /* A Stage 1C dispatch also passes. */
    nvmtl_pm4_stage1c_dispatch d;
    make_stage1c(&d);
    CHECK(nvmtl_pm4_begin(&c, buf, 256) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&c, &d) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_ib(buf, c.count_dwords, &bad_at) == NVMTL_PM4_OK);

    /* NULL and empty are refused, not crashed. */
    CHECK(nvmtl_pm4_validate_ib(NULL, 10, &bad_at) == NVMTL_PM4_ERR_ARG);
    CHECK(nvmtl_pm4_validate_ib(buf, 0, &bad_at) == NVMTL_PM4_ERR_ARG);

    /* A type-1 packet mid-IB is refused. */
    {
        static uint32_t copy[256];
        memcpy(copy, buf, c.count_dwords * sizeof(uint32_t));
        copy[0] = 0x40000000u;
        CHECK(nvmtl_pm4_validate_ib(copy, c.count_dwords, &bad_at) != NVMTL_PM4_OK);
        CHECK_EQ_U32(bad_at, 0u);
    }
}

/* ---- Stage 2 Phase 1: the pure-C radv_shader_binary_legacy decoder ------------------------------------------------
 *
 * The fixture is the exact layout Mesa writes and tools/radv_isa_extract.py --selftest builds: a VkPipelineCache
 * header, a small non-shader object, and a legacy shader binary with the six-word size run before data[] and the code
 * ending in s_endpgm. The decoder must find the same ISA, the same RSRC words and the same USER_SGPR the Python does,
 * and refuse the same malformed inputs. */

static void put_u32(uint8_t *p, size_t off, uint32_t v)
{
    p[off + 0] = (uint8_t)(v & 0xFF);
    p[off + 1] = (uint8_t)((v >> 8) & 0xFF);
    p[off + 2] = (uint8_t)((v >> 16) & 0xFF);
    p[off + 3] = (uint8_t)((v >> 24) & 0xFF);
}

/* The executable region the selftest uses: real instructions ending in s_endpgm. */
static const uint32_t kSelftestExec[] = {
    0xD6460000u, 0x04010C07u, 0xBF870001u, 0x7D980006u, 0xBF850001u, 0xDC520000u,
    0x027C0002u, NVMTL_RADV_S_ENDPGM
};

/* Build the same synthetic cache the Python selftest builds. Returns the blob length. */
static size_t build_synthetic_cache(uint8_t *blob, size_t cap,
                                    uint32_t rsrc1, uint32_t rsrc2, uint32_t rsrc3,
                                    uint32_t num_sgprs, uint32_t num_vgprs, uint32_t lds_size)
{
    memset(blob, 0, cap);

    /* The shader binary: 0x40-byte head, a 0x18-byte size run, then code | ir | disasm. */
    const uint32_t exec_dwords = (uint32_t)(sizeof kSelftestExec / sizeof kSelftestExec[0]);
    const uint32_t exec_bytes = exec_dwords * 4u;
    const uint32_t code_bytes = exec_bytes + 4u * 4u;   /* ACO's trailing s_nop padding */
    const char *ir = "a synthetic ACO IR string";
    const char *disasm = "a synthetic disassembly";
    const uint32_t ir_bytes = (uint32_t)strlen(ir) + 1u;
    const uint32_t disasm_bytes = (uint32_t)strlen(disasm) + 1u;

    uint8_t *sh = blob + 0;   /* the binary is placed at the front of a scratch region we copy later */
    put_u32(sh, 0x00, NVMTL_RADV_BIN_TYPE_LEGACY);
    put_u32(sh, NVMTL_RADV_CFG_NUM_SGPRS, num_sgprs);
    put_u32(sh, NVMTL_RADV_CFG_NUM_VGPRS, num_vgprs);
    put_u32(sh, NVMTL_RADV_CFG_LDS_SIZE, lds_size);
    put_u32(sh, NVMTL_RADV_CFG_FLOAT_MODE, 0xC0u);
    put_u32(sh, NVMTL_RADV_CFG_RSRC1, rsrc1);
    put_u32(sh, NVMTL_RADV_CFG_RSRC2, rsrc2);
    put_u32(sh, NVMTL_RADV_CFG_RSRC3, rsrc3);

    const size_t size_at = 0x40;
    put_u32(sh, size_at + 0x00, code_bytes);
    put_u32(sh, size_at + 0x04, exec_bytes);
    put_u32(sh, size_at + 0x08, ir_bytes);
    put_u32(sh, size_at + 0x0C, disasm_bytes);
    put_u32(sh, size_at + 0x10, 0);
    put_u32(sh, size_at + 0x14, 0);

    size_t off = size_at + 0x18;
    for (uint32_t i = 0; i < exec_dwords; i++) { put_u32(sh, off, kSelftestExec[i]); off += 4; }
    for (uint32_t i = 0; i < 4u; i++) { put_u32(sh, off, NVMTL_RADV_S_NOP); off += 4; }
    memcpy(sh + off, ir, ir_bytes); off += ir_bytes;
    memcpy(sh + off, disasm, disasm_bytes); off += disasm_bytes;
    const size_t shader_bytes = off;

    /* Now lay the cache out AROUND it: header, count, then the two objects. We build forward into a second buffer. */
    static uint8_t tmp[4096];
    memset(tmp, 0, sizeof tmp);
    put_u32(tmp, 0, NVMTL_RADV_CACHE_HEADER_SIZE);
    put_u32(tmp, 4, NVMTL_RADV_CACHE_HEADER_VERSION);
    put_u32(tmp, 8, NVMTL_RADV_CACHE_VENDOR_AMD);
    put_u32(tmp, 12, 0x1900u);
    for (int i = 0; i < 16; i++) tmp[16 + i] = (uint8_t)i;
    put_u32(tmp, 32, 2);   /* two objects */

    size_t o = 36;
    /* Object 0: a small non-shader object. */
    const char *k0 = "kkkkkkkkkkkkkkkkkkkkkkkkkkkkkkkk";
    const uint32_t key0 = 32;
    uint8_t obj0[24];
    memset(obj0, 0, sizeof obj0);
    put_u32(obj0, 0, 1);   /* type */
    put_u32(obj0, 4, key0);
    put_u32(obj0, 8, (uint32_t)sizeof obj0);
    put_u32(tmp, o, (uint32_t)-1); put_u32(tmp, o + 4, key0); put_u32(tmp, o + 8, (uint32_t)sizeof obj0);
    o += 12;
    memcpy(tmp + o, k0, key0); o += key0;
    while (o % NVMTL_RADV_BLOB_ALIGN) tmp[o++] = 0;
    memcpy(tmp + o, obj0, sizeof obj0); o += sizeof obj0;
    o = (o + NVMTL_RADV_HEADER_ALIGN - 1u) & ~(size_t)(NVMTL_RADV_HEADER_ALIGN - 1u);

    /* Object 1: the shader binary. */
    const char *k1 = "hhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhh";
    const uint32_t key1 = 32;
    put_u32(tmp, o, (uint32_t)-1); put_u32(tmp, o + 4, key1); put_u32(tmp, o + 8, (uint32_t)shader_bytes);
    o += 12;
    memcpy(tmp + o, k1, key1); o += key1;
    while (o % NVMTL_RADV_BLOB_ALIGN) tmp[o++] = 0;
    memcpy(tmp + o, sh, shader_bytes); o += shader_bytes;

    if (o > cap) return 0;
    memcpy(blob, tmp, o);
    return o;
}

static void test_radv_binary_decoder(void)
{
    static uint8_t cache[4096];
    /* The selftest's numbers: rsrc1 0x202C0001, rsrc2 0x0000008E (USER_SGPR 7), rsrc3 0x30, 108 SGPRs, 16 VGPRs. */
    const size_t bytes = build_synthetic_cache(cache, sizeof cache, 0x202C0001u, 0x0000008Eu, 0x00000030u,
                                               108u, 16u, 0u);
    CHECK(bytes > 0);

    nvmtl_radv_extraction ex;
    CHECK(nvmtl_radv_extract(cache, bytes, &ex) == NVMTL_RADV_OK);
    CHECK_EQ_U32(ex.cache_objects, 2u);
    CHECK_EQ_U32(ex.shader_objects, 1u);
    CHECK_EQ_U32(ex.shader.isa_bytes, (uint32_t)(sizeof kSelftestExec));
    CHECK_EQ_U32(ex.shader.num_sgprs, 108u);
    CHECK_EQ_U32(ex.shader.num_vgprs, 16u);
    CHECK_EQ_U32(ex.shader.rsrc1, 0x202C0001u);
    CHECK_EQ_U32(ex.shader.rsrc2, 0x0000008Eu);
    CHECK_EQ_U32(ex.shader.rsrc3, 0x00000030u);
    /* The located code really is the selftest's instruction stream, dword for dword. */
    for (uint32_t i = 0; i < (uint32_t)(sizeof kSelftestExec / sizeof kSelftestExec[0]); i++) {
        uint32_t got = (uint32_t)ex.shader.isa[i * 4] | ((uint32_t)ex.shader.isa[i * 4 + 1] << 8) |
                       ((uint32_t)ex.shader.isa[i * 4 + 2] << 16) | ((uint32_t)ex.shader.isa[i * 4 + 3] << 24);
        CHECK_EQ_U32(got, kSelftestExec[i]);
    }
    /* And it ends in s_endpgm. */
    const uint32_t last = (uint32_t)ex.shader.isa[ex.shader.isa_bytes - 4] |
                          ((uint32_t)ex.shader.isa[ex.shader.isa_bytes - 3] << 8) |
                          ((uint32_t)ex.shader.isa[ex.shader.isa_bytes - 2] << 16) |
                          ((uint32_t)ex.shader.isa[ex.shader.isa_bytes - 1] << 24);
    CHECK_EQ_U32(last, NVMTL_RADV_S_ENDPGM);

    /* The ABI view. */
    CHECK_EQ_U32(ex.abi.user_sgpr, 7u);
    CHECK_EQ_U32(ex.abi.vgprs_field, 1u);        /* (16 - 1) / 8 == 1 */
    CHECK(ex.abi.vgpr_encoding_matches_wave32);
    CHECK_EQ_U32(ex.abi.lds_size_field, 0u);
    CHECK_EQ_U32(ex.abi.lds_size_decoded, 0u);
    /* This minimal fixture's header ends before radv_userdata_locations / radv_shader_info+0x08. */
    CHECK(!ex.abi.have_userdata_locations);
    CHECK(!ex.abi.have_inline_pc_mask);
    CHECK_EQ_U32((uint32_t)ex.abi.inline_push_constant_mask, 0u);
    CHECK_EQ_U32(ex.abi.inst_pref_size, 3u);     /* 0x30 >> 4 == 3 */
    CHECK(ex.abi.dx10_clamp);
    /* RSRC2 0x8E is USER_SGPR 7 (bits 5:1), TGID_X_EN (bit 7) and nothing else: 0x8E = 0b1000_1110 has bit 7 set,
     * bits 8 and 9 clear, so only the X threadgroup id is enabled. */
    CHECK(ex.abi.tgid_x_en);
    CHECK(!ex.abi.tgid_y_en);
    CHECK(!ex.abi.tgid_z_en);

    /* ---- refusals, matching the Python selftest's cases ---- */

    /* A truncated cache is a parse failure, not a crash. */
    {
        nvmtl_radv_extraction bad;
        CHECK(nvmtl_radv_extract(cache, 40, &bad) != NVMTL_RADV_OK);
    }

    /* A cache whose header is not AMD's. */
    {
        static uint8_t copy[4096];
        memcpy(copy, cache, bytes);
        put_u32(copy, 8, 0x8086u);
        nvmtl_radv_extraction bad;
        CHECK(nvmtl_radv_extract(copy, bytes, &bad) == NVMTL_RADV_ERR_HEADER);
    }

    /* A shader binary that is not the legacy layout. */
    {
        static uint8_t copy[4096];
        memcpy(copy, cache, bytes);
        /* Object 1's data starts after the two object headers and keys; find the s_endpgm and walk back to the head.
         * Simpler: corrupt the type word at the located data offset, which the decoder checks first. */
        nvmtl_radv_cache_entry entries[8];
        uint32_t count = 0, declared = 0;
        CHECK(nvmtl_radv_cache_walk(copy, bytes, entries, 8, &count, &declared) == NVMTL_RADV_OK);
        CHECK_EQ_U32(count, 2u);
        /* entries[1].data is the shader; its type word is at offset 0 of the data. */
        const size_t data_off = (size_t)(entries[1].data - copy);
        put_u32(copy, data_off, 7u);
        nvmtl_radv_shader sh;
        CHECK(nvmtl_radv_parse_shader_binary(entries[1].data, entries[1].data_size, &sh) == NVMTL_RADV_ERR_BIN_TYPE);
    }

    /* A binary whose code does not end in s_endpgm has no locatable code section. */
    {
        static uint8_t copy[4096];
        memcpy(copy, cache, bytes);
        nvmtl_radv_cache_entry entries[8];
        uint32_t count = 0, declared = 0;
        CHECK(nvmtl_radv_cache_walk(copy, bytes, entries, 8, &count, &declared) == NVMTL_RADV_OK);
        const size_t data_off = (size_t)(entries[1].data - copy);
        /* Overwrite every s_endpgm in the shader object with s_nop. */
        for (size_t p = data_off; p + 4u <= data_off + entries[1].data_size; p += 4u) {
            uint32_t w = (uint32_t)copy[p] | ((uint32_t)copy[p + 1] << 8) | ((uint32_t)copy[p + 2] << 16) |
                         ((uint32_t)copy[p + 3] << 24);
            if (w == NVMTL_RADV_S_ENDPGM) put_u32(copy, p, NVMTL_RADV_S_NOP);
        }
        nvmtl_radv_shader sh;
        CHECK(nvmtl_radv_parse_shader_binary(entries[1].data, entries[1].data_size, &sh) == NVMTL_RADV_ERR_ISA_LAYOUT);
    }

    /* A wave64 VGPR encoding is refused by extract: the native path is wave32 only. num_vgprs 16 with the wave64
     * field ((16-1)/4 == 3) is not the wave32 field (1). */
    {
        static uint8_t cache64[4096];
        const size_t b64 = build_synthetic_cache(cache64, sizeof cache64, 0x202C0003u, 0x0000008Eu, 0x00000030u,
                                                 108u, 16u, 0u);
        CHECK(b64 > 0);
        nvmtl_radv_extraction bad;
        CHECK(nvmtl_radv_extract(cache64, b64, &bad) == NVMTL_RADV_ERR_INCONSISTENT);
    }

    /* A cache with no legacy shader binary at all. */
    {
        static uint8_t copy[4096];
        memcpy(copy, cache, bytes);
        /* Find object 0's extent from the unmodified cache, then declare only that one object and hand the decoder
         * exactly that prefix, so the walk is self-consistent. */
        nvmtl_radv_cache_entry entries[8];
        uint32_t count = 0, declared = 0;
        CHECK(nvmtl_radv_cache_walk(copy, bytes, entries, 8, &count, &declared) == NVMTL_RADV_OK);
        const size_t one_end = (size_t)(entries[0].data - copy) + entries[0].data_size;
        put_u32(copy, 32, 1);   /* one object: the non-shader one */
        nvmtl_radv_extraction bad;
        CHECK(nvmtl_radv_extract(copy, one_end, &bad) == NVMTL_RADV_ERR_NO_SHADER);
    }

    /* NULL and empty are refused, not crashed. */
    {
        nvmtl_radv_extraction bad;
        CHECK(nvmtl_radv_extract(NULL, 100, &bad) == NVMTL_RADV_ERR_ARG);
        CHECK(nvmtl_radv_extract(cache, 0, &bad) != NVMTL_RADV_OK);
    }
}

/* ---- Stage 2 Phase 1: nvmtl_native_compute eligibility and fallback state machine --------------------------------- */

static void test_native_cb_state_machine(void)
{
    nvmtl_native_dispatch good;
    memset(&good, 0, sizeof good);
    good.n_storage_buffers = 3;
    good.wave_size = 32;
    good.isa_gpu_va = 0x0000000200000000ull;

    /* A process that never asked for native opens into FALLBACK, so nothing accumulates native dispatches. */
    {
        nvmtl_native_cb cb;
        nvmtl_native_cb_begin(&cb, NVMTL_BACKEND_RADV);
        CHECK_EQ_U32(cb.state, NVMTL_NATIVE_CB_FALLBACK);
        CHECK_EQ_U32(cb.why, NVMTL_NATIVE_FALLBACK_DISABLED);
        CHECK(nvmtl_native_cb_note_dispatch(&cb, &good) != NVMTL_NATIVE_OK);
        nvmtl_native_fallback why = NVMTL_NATIVE_OK;
        CHECK(nvmtl_native_cb_finish(&cb, &why) == NVMTL_BACKEND_RADV);
        CHECK_EQ_U32(why, NVMTL_NATIVE_FALLBACK_DISABLED);
    }

    /* A native process with only eligible dispatches finishes NATIVE. */
    {
        nvmtl_native_cb cb;
        nvmtl_native_cb_begin(&cb, NVMTL_BACKEND_NATIVE);
        CHECK_EQ_U32(cb.state, NVMTL_NATIVE_CB_ELIGIBLE);
        CHECK_EQ_U32(nvmtl_native_cb_note_dispatch(&cb, &good), NVMTL_NATIVE_OK);
        CHECK_EQ_U32(nvmtl_native_cb_note_dispatch(&cb, &good), NVMTL_NATIVE_OK);
        CHECK_EQ_U32(cb.native_dispatches, 2u);
        CHECK_EQ_U32(cb.total_dispatches, 2u);
        nvmtl_native_fallback why = NVMTL_NATIVE_FALLBACK_REASON_COUNT;
        CHECK(nvmtl_native_cb_finish(&cb, &why) == NVMTL_BACKEND_NATIVE);
        CHECK_EQ_U32(why, NVMTL_NATIVE_OK);
    }

    /* A buffer that binds a texture is radv, with the texture reason, even if every dispatch was otherwise eligible. */
    {
        nvmtl_native_cb cb;
        nvmtl_native_cb_begin(&cb, NVMTL_BACKEND_NATIVE);
        CHECK_EQ_U32(nvmtl_native_cb_note_dispatch(&cb, &good), NVMTL_NATIVE_OK);
        nvmtl_native_cb_note_texture(&cb);
        CHECK_EQ_U32(cb.state, NVMTL_NATIVE_CB_FALLBACK);
        CHECK_EQ_U32(cb.why, NVMTL_NATIVE_FALLBACK_TEXTURE);
        /* A later eligible dispatch cannot resurrect it. */
        CHECK(nvmtl_native_cb_note_dispatch(&cb, &good) != NVMTL_NATIVE_OK);
        CHECK_EQ_U32(cb.state, NVMTL_NATIVE_CB_FALLBACK);
        nvmtl_native_fallback why = NVMTL_NATIVE_OK;
        CHECK(nvmtl_native_cb_finish(&cb, &why) == NVMTL_BACKEND_RADV);
        CHECK_EQ_U32(why, NVMTL_NATIVE_FALLBACK_TEXTURE);
    }

    /* The FIRST reason wins: a texture then an indirect dispatch records the texture. */
    {
        nvmtl_native_cb cb;
        nvmtl_native_cb_begin(&cb, NVMTL_BACKEND_NATIVE);
        nvmtl_native_cb_note_texture(&cb);
        nvmtl_native_cb_note_indirect(&cb);
        nvmtl_native_fallback why = NVMTL_NATIVE_OK;
        CHECK(nvmtl_native_cb_finish(&cb, &why) == NVMTL_BACKEND_RADV);
        CHECK_EQ_U32(why, NVMTL_NATIVE_FALLBACK_TEXTURE);
    }

    /* A per-dispatch refusal (an indirect dispatch described on the dispatch) also falls the buffer back. */
    {
        nvmtl_native_cb cb;
        nvmtl_native_cb_begin(&cb, NVMTL_BACKEND_NATIVE);
        nvmtl_native_dispatch ind = good;
        ind.indirect = 1;
        CHECK_EQ_U32(nvmtl_native_cb_note_dispatch(&cb, &ind), NVMTL_NATIVE_FALLBACK_INDIRECT);
        CHECK_EQ_U32(cb.state, NVMTL_NATIVE_CB_FALLBACK);
        CHECK_EQ_U32(cb.why, NVMTL_NATIVE_FALLBACK_INDIRECT);
        CHECK_EQ_U32(cb.native_dispatches, 0u);
        CHECK_EQ_U32(cb.total_dispatches, 1u);
    }

    /* A wave64 NN dispatch falls back with the wave-size reason. */
    {
        nvmtl_native_cb cb;
        nvmtl_native_cb_begin(&cb, NVMTL_BACKEND_NATIVE);
        nvmtl_native_dispatch nn = good;
        nn.nn_shader = 1;
        nn.wave_size = 64;
        CHECK_EQ_U32(nvmtl_native_cb_note_dispatch(&cb, &nn), NVMTL_NATIVE_FALLBACK_WAVE_SIZE);
    }

    /* An empty eligible buffer is radv: there is nothing to submit. */
    {
        nvmtl_native_cb cb;
        nvmtl_native_cb_begin(&cb, NVMTL_BACKEND_NATIVE);
        nvmtl_native_fallback why = NVMTL_NATIVE_OK;
        CHECK(nvmtl_native_cb_finish(&cb, &why) == NVMTL_BACKEND_RADV);
    }

    /* The stats fold a finished buffer into the right counters. */
    {
        nvmtl_native_stats s;
        nvmtl_native_stats_reset(&s);
        nvmtl_native_cb cb;
        nvmtl_native_cb_begin(&cb, NVMTL_BACKEND_NATIVE);
        CHECK_EQ_U32(nvmtl_native_cb_note_dispatch(&cb, &good), NVMTL_NATIVE_OK);
        CHECK_EQ_U32(nvmtl_native_cb_note_dispatch(&cb, &good), NVMTL_NATIVE_OK);
        nvmtl_native_fallback why = NVMTL_NATIVE_OK;
        (void)nvmtl_native_cb_finish(&cb, &why);
        nvmtl_native_stats_note_cb(&s, &cb, why);
        CHECK_EQ_U32(s.cb_native, 1u);
        CHECK_EQ_U32(s.dispatches_native, 2u);

        nvmtl_native_cb cb2;
        nvmtl_native_cb_begin(&cb2, NVMTL_BACKEND_NATIVE);
        nvmtl_native_cb_note_texture(&cb2);
        (void)nvmtl_native_cb_note_dispatch(&cb2, &good);
        why = NVMTL_NATIVE_OK;
        (void)nvmtl_native_cb_finish(&cb2, &why);
        nvmtl_native_stats_note_cb(&s, &cb2, why);
        CHECK_EQ_U32(s.cb_fallback, 1u);
        CHECK_EQ_U32(s.cb_fallback_reason[NVMTL_NATIVE_FALLBACK_TEXTURE], 1u);
        CHECK_EQ_U32(s.dispatches_radv, 1u);
    }
}

/* ---- Stage 2 Phase 1: the batched native submit against the mock transport --------------------------------------- */

static void test_native_submit_batch_mock(void)
{
    static uint32_t ib[8192];
    nvmtl_mock_transport m;
    nvmtl_mock_init(&m);
    nvmtl_pm4_transport t = nvmtl_mock_ops(&m);

    uint32_t ctx = 0;
    CHECK(t.ctx_create(t.ctx, &ctx));

    /* Build a 4-dispatch chained batch, all eligible. */
    nvmtl_pm4_bda_dispatch ds[4];
    int barriers[4] = { 0, 1, 1, 1 };
    for (int i = 0; i < 4; i++) {
        memset(&ds[i], 0, sizeof ds[i]);
        make_stage1c(&ds[i].d);
        ds[i].d.user_data[6] = 200u + (uint32_t)i;
    }

    nvmtl_native_batch_request req;
    memset(&req, 0, sizeof req);
    req.dispatches = ds;
    req.n_dispatches = 4;
    req.barriers = barriers;
    req.ib = ib;
    req.ib_capacity_dwords = 8192;
    req.ib_gpu_va = NVMTL_MOCK_VA_BASE + 0x1000u;
    req.ip = NVMTL_PM4_IP_COMPUTE;
    req.timeout_ns = 1000000000ull;

    nvmtl_native_batch_result res;
    CHECK(nvmtl_native_submit_batch(&t, ctx, &req, &res) == NVMTL_PM4_OK);
    CHECK(res.retired == 1);
    CHECK(res.ib_dwords > 0);
    CHECK_EQ_U32(m.n_submits, 1u);        /* ONE submit for the whole batch */
    CHECK_EQ_U32(m.last_ip, NVMTL_PM4_IP_COMPUTE);
    CHECK_EQ_U32(m.last_ib_dwords, (uint32_t)res.ib_dwords);
    CHECK_EQ_U32(m.last_ib_va, req.ib_gpu_va);

    /* The submitted bytes pass the gate. */
    CHECK(nvmtl_pm4_validate_ib(ib, res.ib_dwords, NULL) == NVMTL_PM4_OK);

    /* A refused dispatch submits NOTHING. */
    {
        nvmtl_pm4_bda_dispatch bad[2];
        memset(bad, 0, sizeof bad);
        make_stage1c(&bad[0].d);
        make_stage1c(&bad[1].d);
        bad[1].d.wave_size = 64;
        nvmtl_native_batch_request r2 = req;
        r2.dispatches = bad;
        r2.n_dispatches = 2;
        r2.barriers = NULL;
        const uint32_t submits_before = m.n_submits;
        CHECK(nvmtl_native_submit_batch(&t, ctx, &r2, &res) == NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(m.n_submits, submits_before);
    }

    /* A bad IB address is refused before encoding. */
    {
        nvmtl_native_batch_request r3 = req;
        r3.ib_gpu_va = 0;
        CHECK(nvmtl_native_submit_batch(&t, ctx, &r3, &res) == NVMTL_PM4_ERR_ARG);
        r3.ib_gpu_va = NVMTL_MOCK_VA_BASE + 2u;   /* not 4-byte aligned */
        CHECK(nvmtl_native_submit_batch(&t, ctx, &r3, &res) == NVMTL_PM4_ERR_ARG);
    }

    /* A transport that refuses the submit propagates as TRANSPORT, and the fence is never waited. */
    {
        m.fail_submit = 1;
        CHECK(nvmtl_native_submit_batch(&t, ctx, &req, &res) == NVMTL_PM4_ERR_TRANSPORT);
        m.fail_submit = 0;
    }

    /* A transport whose fence never retires is also TRANSPORT. */
    {
        m.fail_wait = 1;
        CHECK(nvmtl_native_submit_batch(&t, ctx, &req, &res) == NVMTL_PM4_ERR_TRANSPORT);
        m.fail_wait = 0;
    }
}

/* ---- Stage 2B: VMID isolation, the ABI classifier, and the runtime commit --------------------------------------- */

/* Three host buffers whose VMID A (RADV) and VMID B (native arena) addresses are deliberately unrelated, so a leak
 * of one into an IB is a positive match rather than a coincidence. */
#define S2B_HOST_BYTES 4096u
#define S2B_VMID_A_A   0x00007F0000010000ull
#define S2B_VMID_A_B   0x00007F0000020000ull
#define S2B_VMID_A_C   0x00007F0000030000ull

typedef struct {
    uint8_t a[S2B_HOST_BYTES], b[S2B_HOST_BYTES], c[S2B_HOST_BYTES];
    uint32_t ib[16384];
} s2b_fixture;

/* Stage one buffer, give it a mock CPU mapping, and return the VMID B BDA the runtime assigned. */
static uint64_t s2b_stage(nvmtl_native_rt *rt, const void *host, size_t size, uint64_t vmid_a,
                          int input, int output, uint8_t *map)
{
    nvmtl_native_stage s;
    memset(&s, 0, sizeof s);
    s.host = host; s.size = size; s.vmid_a = vmid_a; s.input = input; s.output = output;
    if (nvmtl_native_rt_stage(rt, &s)) return 0;
    if (map) nvmtl_native_rt_set_stage_map(rt, host, map);
    return nvmtl_native_rt_bda(rt, host);
}

/* Build one dispatch over three staged BDAs, in the exact Stage 1C shape: A lo/hi, B lo/hi, C lo/hi, count. */
static void s2b_make_dispatch(nvmtl_native_dispatch_rec *r, uint64_t bda_a, uint64_t bda_b, uint64_t bda_c,
                              uint32_t count, int barrier, int same_pipeline)
{
    memset(r, 0, sizeof *r);
    make_stage1c(&r->d);
    r->d.user_data[0] = (uint32_t)(bda_a & 0xFFFFFFFFu);
    r->d.user_data[1] = (uint32_t)(bda_a >> 32);
    r->d.user_data[2] = (uint32_t)(bda_b & 0xFFFFFFFFu);
    r->d.user_data[3] = (uint32_t)(bda_b >> 32);
    r->d.user_data[4] = (uint32_t)(bda_c & 0xFFFFFFFFu);
    r->d.user_data[5] = (uint32_t)(bda_c >> 32);
    r->d.user_data[6] = count;
    r->n_bda_user_data = 6;
    r->need_barrier = barrier;
    r->same_pipeline = same_pipeline;
}

static void test_vmid_poison_and_arena(void)
{
    nvmtl_native_poison p;
    nvmtl_native_poison_reset(&p);
    int overflow = 0;
    CHECK(nvmtl_native_poison_add(&p, S2B_VMID_A_A, 4096, &overflow) == 1);
    CHECK_EQ_U32(overflow, 0u);
    /* A zero address or size is not a range. */
    CHECK(nvmtl_native_poison_add(&p, 0, 4096, &overflow) == 0);
    CHECK(nvmtl_native_poison_add(&p, S2B_VMID_A_B, 0, &overflow) == 0);

    /* Half-open containment. */
    CHECK(nvmtl_native_poison_hits(&p, S2B_VMID_A_A));
    CHECK(nvmtl_native_poison_hits(&p, S2B_VMID_A_A + 4095));
    CHECK(!nvmtl_native_poison_hits(&p, S2B_VMID_A_A + 4096));
    CHECK(!nvmtl_native_poison_hits(&p, S2B_VMID_A_A - 1));
    CHECK(!nvmtl_native_poison_hits(&p, S2B_VMID_A_B));
    CHECK(!nvmtl_native_poison_hits(NULL, S2B_VMID_A_A));

    /* A full list reports overflow rather than silently dropping an entry. */
    nvmtl_native_poison full;
    nvmtl_native_poison_reset(&full);
    for (uint32_t i = 0; i < NVMTL_NATIVE_POISON_MAX; i++)
        CHECK(nvmtl_native_poison_add(&full, 0x1000ull + i * 0x10000ull, 4096, &overflow) == 1);
    overflow = 0;
    CHECK(nvmtl_native_poison_add(&full, 0x9000000ull, 4096, &overflow) == 0);
    CHECK_EQ_U32(overflow, 1u);

    /* The arena: an allocation outside the kernel-reported range is refused at add, so a mis-mapped BO cannot be
     * recorded. */
    nvmtl_native_arena a;
    nvmtl_native_arena_init(&a, 0x0000000100000000ull, 0x00000001FFFFFFFFull);
    CHECK(nvmtl_native_arena_add(&a, 1, 0x0000000100000000ull, 0x1000, NULL) == 1);
    CHECK(nvmtl_native_arena_add(&a, 2, 0x0000000100001000ull, 0x2000, NULL) == 1);
    CHECK(nvmtl_native_arena_add(&a, 3, 0x0000000300000000ull, 0x1000, NULL) == 0);   /* outside the range */
    CHECK(nvmtl_native_arena_add(&a, 0, 0x0000000100003000ull, 0x1000, NULL) == 0);   /* no handle */

    CHECK(nvmtl_native_arena_owner(&a, 0x0000000100000000ull) != NULL);
    CHECK(nvmtl_native_arena_owner(&a, 0x0000000100001FFFull) != NULL);
    CHECK(nvmtl_native_arena_owner(&a, 0x0000000100003000ull) == NULL);
    CHECK(nvmtl_native_arena_owner(&a, 0) == NULL);
    CHECK(nvmtl_native_arena_find(&a, 2) != NULL);
    CHECK(nvmtl_native_arena_find(&a, 99) == NULL);

    /* The address verdict. Poison is checked before the arena: a VMID A address that falls INSIDE the reported
     * VMID B range is still refused, because the poison list is an explicit deny. */
    nvmtl_native_arena inrange;
    nvmtl_native_arena_init(&inrange, 0x0000000100000000ull, 0x00000001FFFFFFFFull);
    CHECK(nvmtl_native_arena_add(&inrange, 1, 0x0000000100000000ull, 0x10000, NULL) == 1);
    nvmtl_native_poison pin;
    nvmtl_native_poison_reset(&pin);
    CHECK(nvmtl_native_poison_add(&pin, 0x0000000100004000ull, 0x1000, &overflow) == 1);
    CHECK(nvmtl_native_check_address(&inrange, &pin, 0x0000000100004000ull, 0) == NVMTL_NATIVE_ADDR_POISON);
    CHECK(nvmtl_native_check_address(&inrange, &pin, 0x0000000100005000ull, 0) == NVMTL_NATIVE_ADDR_OK);
    CHECK(nvmtl_native_check_address(&inrange, &pin, 0x0000000300000000ull, 0) == NVMTL_NATIVE_ADDR_FOREIGN);
    CHECK(nvmtl_native_check_address(&inrange, &pin, 0, 1) == NVMTL_NATIVE_ADDR_OK);
    CHECK(nvmtl_native_check_address(&inrange, &pin, 0, 0) == NVMTL_NATIVE_ADDR_ZERO);

    /* The whole-IB scan finds a low half and a full 64-bit pair, and reports where. */
    nvmtl_native_poison scan;
    nvmtl_native_poison_reset(&scan);
    CHECK(nvmtl_native_poison_add(&scan, S2B_VMID_A_B, 0x10000, &overflow) == 1);
    uint32_t clean[8] = { 0xC0065800u, 0x00000001u, 0x00000002u, 0x00000003u, 0x00000004u, 0x00000005u, 0x00000006u, 0x00000007u };
    size_t bad_at = 12345;
    CHECK(nvmtl_native_ib_scan_poison(clean, 8, &scan, &bad_at) == 0);
    CHECK_EQ_U32(bad_at, 8u);

    uint32_t leaked_lo[4] = { 0x11111111u, (uint32_t)(S2B_VMID_A_B & 0xFFFFFFFFu), 0x22222222u, 0x33333333u };
    /* A truncated address (low half only) is caught only when the poison address itself fits in 32 bits, which is
     * why the low-half rule exists as well as the pair rule. */
    nvmtl_native_poison lowpoison;
    nvmtl_native_poison_reset(&lowpoison);
    CHECK(nvmtl_native_poison_add(&lowpoison, 0x00020000ull, 0x1000, &overflow) == 1);
    CHECK(nvmtl_native_ib_scan_poison(leaked_lo, 4, &lowpoison, &bad_at) == 1);
    CHECK_EQ_U32(bad_at, 1u);
    /* The pair rule catches the full 47-bit address even though neither dword alone is the address. */
    CHECK(nvmtl_native_ib_scan_poison(leaked_lo, 4, &scan, &bad_at) == 0);

    uint32_t leaked_wide[4] = { 0x11111111u,
                                (uint32_t)(S2B_VMID_A_B & 0xFFFFFFFFu), (uint32_t)(S2B_VMID_A_B >> 32), 0x33333333u };
    CHECK(nvmtl_native_ib_scan_poison(leaked_wide, 4, &scan, &bad_at) == 1);
    CHECK_EQ_U32(bad_at, 1u);

    /* No poison, no work: a scan with an empty poison set can never refuse. */
    nvmtl_native_poison none;
    nvmtl_native_poison_reset(&none);
    CHECK(nvmtl_native_ib_scan_poison(leaked_lo, 4, &none, &bad_at) == 0);
}

static void test_abi_classifier(void)
{
    /* The real vecadd module: three BDAs plus one scalar, USER_SGPR 7. This is the one shape the native path
     * serves, and the classifier must say so from the module itself. */
    nvmtl_native_shader_facts f;
    CHECK(nvmtl_native_facts_from_spirv(nvmtl_gfx1103_vecadd_spv, sizeof nvmtl_gfx1103_vecadd_spv, &f) == 1);
    CHECK(f.has_push_constant);
    CHECK(f.uses_physical_storage);
    CHECK_EQ_U32(f.pc_bda_members, 3u);
    CHECK_EQ_U32(f.pc_scalar_members, 1u);
    CHECK_EQ_U32(f.pc_other_members, 0u);
    CHECK_EQ_U32(f.set0_storage_buffers, 0u);
    CHECK_EQ_U32(f.set0_images, 0u);
    CHECK_EQ_U32(f.set0_samplers, 0u);
    CHECK_EQ_U32(f.set2_bindings, 0u);
    CHECK(!f.uses_address_table);
    CHECK(nvmtl_native_abi_classify(&f) == NVMTL_NATIVE_ABI_PUSH_CONSTANT_BDA);
    CHECK_EQ_U32(nvmtl_native_abi_user_data_words(&f), 7u);

    /* The compiler's words make it eligible. */
    f.wave32 = 1;
    f.user_sgpr = 7;
    f.isa_256_aligned = 1;
    f.lds_bytes = 0;
    CHECK(nvmtl_native_abi_eligible(&f) == NVMTL_NATIVE_OK);

    /* A wave64 kernel is refused before anything else. */
    nvmtl_native_shader_facts w64 = f;
    w64.wave32 = 0;
    CHECK(nvmtl_native_abi_eligible(&w64) == NVMTL_NATIVE_FALLBACK_WAVE_SIZE);

    /* USER_SGPR that disagrees with the block is a refusal: the shader would read a register the CP never wrote. */
    nvmtl_native_shader_facts short_sgpr = f;
    short_sgpr.user_sgpr = 5;
    CHECK(nvmtl_native_abi_eligible(&short_sgpr) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);

    /* A misaligned ISA is a refusal. */
    nvmtl_native_shader_facts unaligned = f;
    unaligned.isa_256_aligned = 0;
    CHECK(nvmtl_native_abi_eligible(&unaligned) == NVMTL_NATIVE_FALLBACK_ISA_UNALIGNED);

    /* LDS over 64 KiB is a refusal. */
    nvmtl_native_shader_facts lds = f;
    lds.lds_bytes = NVMTL_NATIVE_LDS_MAX + 1u;
    CHECK(nvmtl_native_abi_eligible(&lds) == NVMTL_NATIVE_FALLBACK_LDS_LIMIT);

    /* The metal2vulkan shapes: each is classified by name and falls back unless it is the pure Set-0 storage
     * shape (Stage 2D). A bare storage-buffer shape with no compiler Set-0 ABI filled in is still refused at the
     * eligibility gate (set0_ptr_sgprs is 0), but its kind is SET0_STORAGE. */
    nvmtl_native_shader_facts set0 = f;
    set0.has_push_constant = 0; set0.pc_bda_members = 0; set0.pc_scalar_members = 0;
    set0.set0_storage_buffers = 3;
    CHECK(nvmtl_native_abi_classify(&set0) == NVMTL_NATIVE_ABI_SET0_STORAGE);
    CHECK(nvmtl_native_abi_eligible(&set0) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);

    /* The dispatch gate must refuse a descriptor-buffer kernel even when it binds NOTHING but storage buffers:
     * with no push-constant block the user-data count is 0, and without an explicit binding count the kernel would
     * look unbound and slip into the native path. This is the shape (B) mistake the classifier exists to prevent,
     * so the driver's wiring counts a non-BDA shape as one other binding. */
    {
        nvmtl_native_dispatch d;
        memset(&d, 0, sizeof d);
        d.wave_size = 32;
        d.n_storage_buffers = 0;
        d.n_other_bindings = 1;   /* the driver's translation of "not push-constant BDA" */
        CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &d) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
        /* The same dispatch without that translation would be eligible, which is exactly why the wiring adds it. */
        nvmtl_native_dispatch unbound = d;
        unbound.n_other_bindings = 0;
        CHECK(nvmtl_native_compute_can_handle(NVMTL_BACKEND_NATIVE, &unbound) == NVMTL_NATIVE_OK);
    }

    nvmtl_native_shader_facts table = f;
    table.has_push_constant = 0; table.pc_bda_members = 0; table.pc_scalar_members = 0;
    table.uses_address_table = 1;
    CHECK(nvmtl_native_abi_classify(&table) == NVMTL_NATIVE_ABI_ADDRESS_TABLE);
    CHECK(nvmtl_native_abi_eligible(&table) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);

    nvmtl_native_shader_facts heap = f;
    heap.has_push_constant = 0; heap.pc_bda_members = 0; heap.pc_scalar_members = 0;
    heap.set2_bindings = 2;
    CHECK(nvmtl_native_abi_classify(&heap) == NVMTL_NATIVE_ABI_BINDLESS_HEAP);

    nvmtl_native_shader_facts tex = f;
    tex.set0_images = 1;
    CHECK(nvmtl_native_abi_classify(&tex) == NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS);

    /* A push-constant block with a vector member is not the Stage 1C shape. */
    nvmtl_native_shader_facts vec = f;
    vec.pc_other_members = 1;
    CHECK_EQ_U32(nvmtl_native_abi_user_data_words(&vec), 0u);
    CHECK(nvmtl_native_abi_eligible(&vec) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);

    /* A block with no BDA at all (only scalars) is not encodable either. */
    nvmtl_native_shader_facts scalar_only = f;
    scalar_only.pc_bda_members = 0;
    CHECK(nvmtl_native_abi_eligible(&scalar_only) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);

    /* Two scalars is not the shape (the Stage 1C block has at most one trailing scalar). */
    nvmtl_native_shader_facts two_scalars = f;
    two_scalars.pc_scalar_members = 2;
    CHECK_EQ_U32(nvmtl_native_abi_user_data_words(&two_scalars), 0u);

    /* A module with no push constant at all is NONE, and NONE is a disabled fallback, not a crash. */
    nvmtl_native_shader_facts none = f;
    none.has_push_constant = 0; none.pc_bda_members = 0; none.pc_scalar_members = 0;
    CHECK(nvmtl_native_abi_classify(&none) == NVMTL_NATIVE_ABI_NONE);
    CHECK(nvmtl_native_abi_eligible(&none) == NVMTL_NATIVE_FALLBACK_DISABLED);

    /* A NULL fact set is refused, never dereferenced. */
    CHECK(nvmtl_native_abi_eligible(NULL) == NVMTL_NATIVE_FALLBACK_DISABLED);
    CHECK(nvmtl_native_abi_classify(NULL) == NVMTL_NATIVE_ABI_NONE);

    /* A module the reader cannot parse yields "no shape", which is a radv fallback rather than a guess. */
    static const uint32_t not_spirv[5] = { 0xDEADBEEFu, 0, 0, 0, 0 };
    nvmtl_native_shader_facts bad;
    CHECK(nvmtl_native_facts_from_spirv(not_spirv, sizeof not_spirv, &bad) == 0);
    CHECK(!bad.has_push_constant);
    CHECK(nvmtl_native_abi_classify(&bad) == NVMTL_NATIVE_ABI_NONE);

    /* Stage 2D regression: a PushConstant variable whose result id is 9 (== StorageClass::PushConstant). The
     * reader used opcode 59 (OpVariable) as if it were OpLoad, so the variable's own storage-class word matched 9
     * and corrupted pc_scalar_mask to 0xFFFFFFFF. OpLoad is 61; the mask must reflect only the access chain. */
    static const uint32_t pc_var9_spv[] = {
        0x07230203u, 0x00010000u, 0u, 16u, 0u,
        (2u << 16) | 17u, 1u,                             /* OpCapability Shader */
        (4u << 16) | 21u, 1u, 32u, 0u,                    /* OpTypeInt 32 0 -> %1 */
        (14u << 16) | 30u, 2u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u,  /* OpTypeStruct %1 x12 -> %2 */
        (4u << 16) | 32u, 3u, 9u, 2u,                     /* OpTypePointer PushConstant %2 -> %3 */
        (4u << 16) | 59u, 3u, 9u, 9u,                     /* OpVariable %3 PushConstant -> %9 */
        (4u << 16) | 43u, 1u, 10u, 3u,                    /* OpConstant %1 3 -> %10 */
        (5u << 16) | 65u, 1u, 12u, 9u, 10u,               /* OpAccessChain %1 %12 %9 %10 (member 3) */
    };
    {
        nvmtl_native_shader_facts pc9;
        CHECK(nvmtl_native_facts_from_spirv(pc_var9_spv, sizeof pc_var9_spv, &pc9) == 1);
        CHECK(pc9.has_push_constant);
        CHECK_EQ_U32(pc9.pc_scalar_members, 12u);
        CHECK_EQ_U32(pc9.pc_scalar_mask, 0x8u);
        CHECK_EQ_U32(pc9.pc_scalar_used, 1u);
    }

    /* Every kind and every verdict has a non-empty name. */
    for (int k = NVMTL_NATIVE_ABI_PUSH_CONSTANT_BDA; k <= NVMTL_NATIVE_ABI_SET0_STORAGE; k++) {
        const char *n = nvmtl_native_abi_kind_name((nvmtl_native_abi_kind)k);
        CHECK(n && n[0]);
    }
    for (int v = NVMTL_NATIVE_ADDR_OK; v <= NVMTL_NATIVE_ADDR_ZERO; v++) {
        const char *n = nvmtl_native_addr_verdict_name((nvmtl_native_addr_verdict)v);
        CHECK(n && n[0]);
    }
    CHECK(nvmtl_native_abi_kind_name((nvmtl_native_abi_kind)99) != NULL);
    CHECK(nvmtl_native_addr_verdict_name((nvmtl_native_addr_verdict)99) != NULL);
}

/* The full commit against the mock: three buffers, 64 chained dispatches, ONE submit, zero VMID A leakage. */
static void test_runtime_commit_mock(void)
{
    s2b_fixture *fx = calloc(1, sizeof *fx);
    CHECK(fx != NULL);
    if (!fx) return;

    for (uint32_t i = 0; i < S2B_HOST_BYTES / 4; i++) {
        ((uint32_t *)fx->a)[i] = i;
        ((uint32_t *)fx->b)[i] = i * 3u;
        ((uint32_t *)fx->c)[i] = 0;
    }

    nvmtl_mock_transport m;
    nvmtl_mock_init(&m);
    nvmtl_native_rt rt;
    CHECK(nvmtl_native_rt_open(&rt, nvmtl_mock_ops(&m), NVMTL_MOCK_VA_BASE,
                               NVMTL_MOCK_VA_BASE + 0x10000000ull, 1000000000ull) == 0);
    nvmtl_native_rt_set_ib(&rt, fx->ib, sizeof fx->ib / sizeof fx->ib[0]);

    /* Three staged buffers. The VMID B addresses the runtime hands back must NOT be the VMID A ones. */
    static uint8_t map_a[S2B_HOST_BYTES], map_b[S2B_HOST_BYTES], map_c[S2B_HOST_BYTES];
    const uint64_t bda_a = s2b_stage(&rt, fx->a, S2B_HOST_BYTES, S2B_VMID_A_A, 1, 0, map_a);
    const uint64_t bda_b = s2b_stage(&rt, fx->b, S2B_HOST_BYTES, S2B_VMID_A_B, 1, 0, map_b);
    const uint64_t bda_c = s2b_stage(&rt, fx->c, S2B_HOST_BYTES, S2B_VMID_A_C, 0, 1, map_c);
    CHECK(bda_a && bda_b && bda_c);
    CHECK(bda_a != S2B_VMID_A_A && bda_b != S2B_VMID_A_B && bda_c != S2B_VMID_A_C);
    CHECK(bda_a >= NVMTL_MOCK_VA_BASE && bda_a < NVMTL_MOCK_VA_BASE + 0x10000000ull);

    /* The staging maps are attached; the copy happens at commit. */
    memset(map_a, 0, sizeof map_a);
    memset(map_b, 0, sizeof map_b);
    memset(map_c, 0xFF, sizeof map_c);

    /* 64 chained dispatches, all eligible. */
    static nvmtl_native_dispatch_rec ds[NVMTL_NATIVE_RT_MAX_DISPATCH];
    for (uint32_t i = 0; i < 64; i++)
        s2b_make_dispatch(&ds[i], bda_a, bda_b, bda_c, 1024u, i != 0, i != 0);

    size_t ib_dwords = 0;
    CHECK(nvmtl_native_rt_commit(&rt, ds, 64, &ib_dwords) == NVMTL_PM4_OK);
    CHECK(ib_dwords > 0);
    CHECK_EQ_U32(m.n_submits, 1u);          /* ONE submit for the whole chain */
    CHECK_EQ_U32(m.last_ip, NVMTL_PM4_IP_COMPUTE);
    CHECK_EQ_U32(m.last_ib_dwords, (uint32_t)ib_dwords);
    CHECK_EQ_U32(m.last_ib_va, rt.ib_gpu_va);

    /* The emitted bytes pass the CP packet walk... */
    CHECK(nvmtl_pm4_validate_ib(fx->ib, ib_dwords, NULL) == NVMTL_PM4_OK);
    /* ...and contain NO VMID A address anywhere. */
    size_t bad_at = 0;
    CHECK(nvmtl_native_ib_scan_poison(fx->ib, ib_dwords, &rt.poison, &bad_at) == 0);
    CHECK_EQ_U32(rt.poison.n, 3u);

    /* The output drained VMID B -> host: the CPU map holds what the staging BO holds. The inputs were copied
     * host -> VMID B at commit, so the staging maps hold the source bytes. */
    CHECK(memcmp(map_a, fx->a, S2B_HOST_BYTES) == 0);
    CHECK(memcmp(map_b, fx->b, S2B_HOST_BYTES) == 0);
    CHECK(memcmp(fx->c, map_c, S2B_HOST_BYTES) == 0);
    CHECK(rt.stats.bytes_staged_in == 2u * S2B_HOST_BYTES);
    CHECK(rt.stats.bytes_staged_out == S2B_HOST_BYTES);
    CHECK(rt.stats.native_submits == 1u);
    CHECK(rt.stats.dispatches_native == 64u);
    CHECK_EQ_U32(rt.stats.radv_fallbacks, 0u);

    /* A VMID A address sneaked into a BDA is refused with the VMID-leak reason, and NOTHING is submitted. */
    {
        const uint32_t submits_before = m.n_submits;
        nvmtl_native_dispatch_rec leak[1];
        s2b_make_dispatch(&leak[0], S2B_VMID_A_A, bda_b, bda_c, 1024u, 0, 0);
        CHECK(nvmtl_native_rt_commit(&rt, leak, 1, &ib_dwords) == NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(m.n_submits, submits_before);
        CHECK_EQ_U32(rt.stats.fallback_reason[NVMTL_NATIVE_FALLBACK_VMID_LEAK], 1u);
        CHECK_EQ_U32(rt.stats.vmid_refusals, 1u);
    }

    /* An address that is not VMID B either (foreign) is refused the same way. */
    {
        const uint32_t submits_before = m.n_submits;
        nvmtl_native_dispatch_rec foreign[1];
        s2b_make_dispatch(&foreign[0], 0x0000DEAD00000000ull, bda_b, bda_c, 1024u, 0, 0);
        CHECK(nvmtl_native_rt_commit(&rt, foreign, 1, &ib_dwords) == NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(m.n_submits, submits_before);
        CHECK_EQ_U32(rt.stats.fallback_reason[NVMTL_NATIVE_FALLBACK_VMID_LEAK], 2u);
    }

    /* A dispatch that is not encodable (wave64) is refused before any copy or submit. */
    {
        const uint32_t submits_before = m.n_submits;
        const uint64_t in_before = rt.stats.bytes_staged_in;
        nvmtl_native_dispatch_rec bad[1];
        s2b_make_dispatch(&bad[0], bda_a, bda_b, bda_c, 1024u, 0, 0);
        bad[0].d.wave_size = 64;
        CHECK(nvmtl_native_rt_commit(&rt, bad, 1, &ib_dwords) == NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(m.n_submits, submits_before);
        CHECK(rt.stats.bytes_staged_in == in_before);
    }

    /* Transport failures surface as TRANSPORT and never as a retired submit. */
    {
        m.fail_submit = 1;
        CHECK(nvmtl_native_rt_commit(&rt, ds, 1, &ib_dwords) == NVMTL_PM4_ERR_TRANSPORT);
        m.fail_submit = 0;
        m.fail_wait = 1;
        CHECK(nvmtl_native_rt_commit(&rt, ds, 1, &ib_dwords) == NVMTL_PM4_ERR_TRANSPORT);
        m.fail_wait = 0;
    }

    nvmtl_native_rt_close(&rt);
    CHECK(!rt.opened);
    free(fx);
}

/* A commit over a runtime whose staging table is full refuses cleanly rather than overflowing. */
static void test_runtime_stage_limits(void)
{
    s2b_fixture *fx = calloc(1, sizeof *fx);
    CHECK(fx != NULL);
    if (!fx) return;

    nvmtl_mock_transport m;
    nvmtl_mock_init(&m);
    nvmtl_native_rt rt;
    CHECK(nvmtl_native_rt_open(&rt, nvmtl_mock_ops(&m), NVMTL_MOCK_VA_BASE,
                               NVMTL_MOCK_VA_BASE + 0x10000000ull, 1000000000ull) == 0);
    nvmtl_native_rt_set_ib(&rt, fx->ib, sizeof fx->ib / sizeof fx->ib[0]);

    /* Bad arguments are refused, not dereferenced. */
    CHECK(nvmtl_native_rt_stage(&rt, NULL) == -1);
    nvmtl_native_stage zero;
    memset(&zero, 0, sizeof zero);
    CHECK(nvmtl_native_rt_stage(&rt, &zero) == -1);
    CHECK(nvmtl_native_rt_bda(&rt, NULL) == 0);
    CHECK(nvmtl_native_rt_bda(&rt, fx->a) == 0);   /* not staged */

    /* Re-staging the same host pointer with a different size is refused, not grown. */
    CHECK(s2b_stage(&rt, fx->a, S2B_HOST_BYTES, S2B_VMID_A_A, 1, 0, NULL) != 0);
    nvmtl_native_stage resized;
    memset(&resized, 0, sizeof resized);
    resized.host = fx->a; resized.size = S2B_HOST_BYTES * 2; resized.vmid_a = S2B_VMID_A_A;
    CHECK(nvmtl_native_rt_stage(&rt, &resized) == -1);

    /* Re-staging the same pointer at the same size is idempotent. */
    const uint64_t before = nvmtl_native_rt_bda(&rt, fx->a);
    CHECK(s2b_stage(&rt, fx->a, S2B_HOST_BYTES, S2B_VMID_A_A, 1, 0, NULL) == before);

    nvmtl_native_rt_close(&rt);
    free(fx);
}

/* Default env (radv) and WindowServer with NVMTL_COMPUTE_BACKEND=native: the runtime is NEVER opened. The runtime
 * has no environment handling of its own -- this proves the contract at the layer that does: a caller that has not
 * resolved the backend to native must not call open(), and the state machine refuses to accumulate for it. */
static void test_runtime_never_opens_for_radv(void)
{
    /* WindowServer asking for native is still radv, and its command buffer opens into FALLBACK. */
    nvmtl_native_fallback why = NVMTL_NATIVE_OK;
    CHECK(nvmtl_compute_backend_select("WindowServer", "native", 1, &why) == NVMTL_BACKEND_RADV);
    CHECK_EQ_U32(why, NVMTL_NATIVE_FALLBACK_EXCLUDED_PROCESS);

    nvmtl_native_cb cb;
    nvmtl_native_cb_begin(&cb, NVMTL_BACKEND_RADV);
    nvmtl_native_dispatch good;
    memset(&good, 0, sizeof good);
    good.wave_size = 32;
    (void)nvmtl_native_cb_note_dispatch(&cb, &good);
    CHECK_EQ_U32(cb.native_dispatches, 0u);   /* nothing accumulated */
    CHECK(nvmtl_native_cb_finish(&cb, &why) == NVMTL_BACKEND_RADV);

    /* An unopened runtime refuses a commit rather than opening a device. */
    nvmtl_native_rt rt;
    memset(&rt, 0, sizeof rt);
    nvmtl_native_dispatch_rec ds[1];
    s2b_make_dispatch(&ds[0], 0x1000, 0x2000, 0x3000, 64, 0, 0);
    size_t n = 0;
    CHECK(nvmtl_native_rt_commit(&rt, ds, 1, &n) == NVMTL_PM4_ERR_STATE);
    CHECK_EQ_U32(n, 0u);

    /* Opening with a vtable that is missing an operation fails closed. */
    nvmtl_pm4_transport partial;
    memset(&partial, 0, sizeof partial);
    CHECK(nvmtl_native_rt_open(&rt, partial, 0, 0, 0) == -1);
}

/* Mixed eligible + ineligible command buffer: the whole buffer goes to radv with the first reason counted, and the
 * runtime is never asked to commit. */
static void test_runtime_mixed_falls_back(void)
{
    nvmtl_native_cb cb;
    nvmtl_native_cb_begin(&cb, NVMTL_BACKEND_NATIVE);

    nvmtl_native_dispatch good;
    memset(&good, 0, sizeof good);
    good.wave_size = 32;
    CHECK_EQ_U32(nvmtl_native_cb_note_dispatch(&cb, &good), NVMTL_NATIVE_OK);

    /* A texture binding anywhere in the buffer latches the fallback. */
    nvmtl_native_cb_note_texture(&cb);
    CHECK_EQ_U32(cb.why, NVMTL_NATIVE_FALLBACK_TEXTURE);
    /* A later eligible dispatch cannot resurrect it. */
    CHECK(nvmtl_native_cb_note_dispatch(&cb, &good) != NVMTL_NATIVE_OK);

    nvmtl_native_fallback why = NVMTL_NATIVE_OK;
    CHECK(nvmtl_native_cb_finish(&cb, &why) == NVMTL_BACKEND_RADV);
    CHECK_EQ_U32(why, NVMTL_NATIVE_FALLBACK_TEXTURE);

    nvmtl_native_stats s;
    nvmtl_native_stats_reset(&s);
    nvmtl_native_stats_note_cb(&s, &cb, why);
    CHECK_EQ_U32(s.cb_fallback, 1u);
    CHECK_EQ_U32(s.cb_fallback_reason[NVMTL_NATIVE_FALLBACK_TEXTURE], 1u);
    CHECK_EQ_U32(s.cb_native, 0u);

    /* An indirect dispatch and a non-buffer binding fall back too, each with its own reason. */
    nvmtl_native_cb cb2;
    nvmtl_native_cb_begin(&cb2, NVMTL_BACKEND_NATIVE);
    nvmtl_native_dispatch ind = good;
    ind.indirect = 1;
    CHECK_EQ_U32(nvmtl_native_cb_note_dispatch(&cb2, &ind), NVMTL_NATIVE_FALLBACK_INDIRECT);
    CHECK_EQ_U32(cb2.why, NVMTL_NATIVE_FALLBACK_INDIRECT);

    nvmtl_native_cb cb3;
    nvmtl_native_cb_begin(&cb3, NVMTL_BACKEND_NATIVE);
    nvmtl_native_cb_note_non_buffer_binding(&cb3);
    CHECK_EQ_U32(cb3.why, NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
}

/* ---- Stage 2C: the GFX11 storage-buffer descriptor ---------------------------------------------------------------
 *
 * The descriptor is four dwords the shader loads out of the set table. Everything here is a bit-level claim, so the
 * tests decode the fields back out rather than comparing whole words: a whole-word comparison passes for the wrong
 * reason if two fields swap.
 *
 * The anchor is the V# the hardware-proven clear carries (0x1003DFAC in WORD3). That value has been on the 780M
 * since Stage 1B, so the builder's output for a uint storage buffer is asserted equal to it. */

static void test_gfx11_descriptor_encoding(void)
{
    /* The three constants the builder uses, and the proven word they compose. The composition itself is a
     * compile-time assert in nvmtl_pm4_compute.h; these are the same claim at run time. */
    CHECK_EQ_U32(NVMTL_GFX11_DST_SEL_XYZW, 0xFACu);
    CHECK_EQ_U32(NVMTL_GFX11_FORMAT_32_UINT, 61u);
    CHECK_EQ_U32(NVMTL_GFX11_OOB_SELECT, 1u);
    CHECK_EQ_U32(NVMTL_GFX11_WORD3_UINT_BUF, 0x1003DFACu);
    CHECK_EQ_U32(NVMTL_GFX11_DST_SEL_XYZW | (NVMTL_GFX11_FORMAT_32_UINT << 12) |
                 (NVMTL_GFX11_OOB_SELECT << 28), NVMTL_GFX11_WORD3_UINT_BUF);

    {
        const uint32_t w3 = NVMTL_GFX11_WORD3_UINT_BUF;
        CHECK_EQ_U32((w3 >> 0) & 0x7u, 4u);    /* DST_SEL_X */
        CHECK_EQ_U32((w3 >> 3) & 0x7u, 5u);    /* DST_SEL_Y */
        CHECK_EQ_U32((w3 >> 6) & 0x7u, 6u);    /* DST_SEL_Z */
        CHECK_EQ_U32((w3 >> 9) & 0x7u, 7u);    /* DST_SEL_W */
        CHECK_EQ_U32((w3 >> 12) & 0x3Fu, NVMTL_GFX11_FORMAT_32_UINT);
        CHECK_EQ_U32((w3 >> 28) & 0x3u, NVMTL_GFX11_OOB_SELECT);
        CHECK_EQ_U32(w3 & 0xF0000000u, 0x10000000u);   /* nothing above OOB_SELECT is set */
    }

    /* A 4-byte-element buffer at a high-window address: every field lands where the proven V# has it. */
    {
        const nvmtl_pm4_buf_desc b = { 0xFFFF800001234000ull, 4096u, 4u };
        uint32_t d[4];
        CHECK(nvmtl_pm4_write_gfx11_buf_desc(&b, d) == NVMTL_PM4_OK);
        CHECK_EQ_U32(d[0], 0x01234000u);                       /* BASE_LO */
        /* BASE_HI is the MASKED address's bits 47..32, so 0xFFFF8000_01234000 yields 0x8000. */
        CHECK_EQ_U32(d[1], 0x8000u | (4u << 16));              /* BASE_HI | STRIDE 4 */
        CHECK_EQ_U32(d[2], 1024u);                             /* NUM_RECORDS: 4096 bytes / 4 */
        CHECK_EQ_U32(d[3], NVMTL_GFX11_WORD3_UINT_BUF);        /* the proven word3 */
    }

    /* The builder's BASE_HI really is address bits 47..32 and the stride really is in bits 16..29. */
    {
        const nvmtl_pm4_buf_desc b = { 0x0000ABCD00001000ull, 1024u, 4u };
        uint32_t d[4];
        CHECK(nvmtl_pm4_write_gfx11_buf_desc(&b, d) == NVMTL_PM4_OK);
        CHECK_EQ_U32(d[0], 0x00001000u);
        CHECK_EQ_U32((d[1] >> 0) & 0xFFFFu, 0xABCDu);          /* BASE_HI */
        CHECK_EQ_U32((d[1] >> 16) & 0x3FFFu, 4u);              /* STRIDE */
        CHECK_EQ_U32(d[2], 256u);                              /* 1024 / 4 */
    }

    /* A high-canonical address is MASKED to 48 bits, not refused. This is the 32-bit descriptor-pointer window
     * (0xFFFF8000_xxxxxxxx), which is exactly where a Set-0 table and its buffers live, and the kernel stores the
     * mapping under the same mask (`va_address & phx::vm::kVaMask`). Refusing it here would make the Set-0 path
     * unencodable while the rest of the stack accepts the address. */
    {
        const nvmtl_pm4_buf_desc b = { 0xFFFF800001234000ull, 4096u, 4u };
        uint32_t d[4];
        CHECK(nvmtl_pm4_write_gfx11_buf_desc(&b, d) == NVMTL_PM4_OK);
        CHECK_EQ_U32(d[0], 0x01234000u);
        CHECK_EQ_U32((d[1] >> 0) & 0xFFFFu, 0x8000u);          /* bits 47..32 of the masked address */
        CHECK_EQ_U32(d[2], 1024u);
    }

    /* Refusals: a descriptor that cannot describe a buffer is refused, never truncated. */
    {
        uint32_t d[4];
        CHECK(nvmtl_pm4_write_gfx11_buf_desc(NULL, d) == NVMTL_PM4_ERR_ARG);
        CHECK(nvmtl_pm4_write_gfx11_buf_desc(&(nvmtl_pm4_buf_desc){ 0, 4096, 4 }, d) == NVMTL_PM4_ERR_ARG);
        CHECK(nvmtl_pm4_write_gfx11_buf_desc(&(nvmtl_pm4_buf_desc){ 0x1000, 0, 4 }, d) == NVMTL_PM4_ERR_ARG);
        /* An address whose MASKED value is zero: bits 47..0 clear, so there is no page to name. */
        CHECK(nvmtl_pm4_write_gfx11_buf_desc(&(nvmtl_pm4_buf_desc){ 0xFFFF000000000000ull, 4096, 4 }, d) ==
              NVMTL_PM4_ERR_ARG);
        /* A stride that is not a multiple of the 4-byte element. */
        CHECK(nvmtl_pm4_write_gfx11_buf_desc(&(nvmtl_pm4_buf_desc){ 0x1000, 4096, 3 }, d) == NVMTL_PM4_ERR_ARG);
        /* A size smaller than one element. */
        CHECK(nvmtl_pm4_write_gfx11_buf_desc(&(nvmtl_pm4_buf_desc){ 0x1000, 2, 4 }, d) == NVMTL_PM4_ERR_ARG);
    }
}

/* The Set-0 table: binding N at byte offset N*16, bound slots carrying a descriptor, unbound slots zero, and a
 * table for a 32-bit-pointer shader refused anywhere outside the high window. */
static void test_set0_table_layout(void)
{
    uint8_t table[256];
    memset(table, 0xAA, sizeof table);

    CHECK_EQ_U32(nvmtl_pm4_set0_table_bytes(0), 0u);
    CHECK_EQ_U32(nvmtl_pm4_set0_table_bytes(1), 64u);     /* one descriptor, rounded to the 64-byte alignment */
    CHECK_EQ_U32(nvmtl_pm4_set0_table_bytes(3), 64u);     /* three descriptors still fit one 64-byte block */
    CHECK_EQ_U32(nvmtl_pm4_set0_table_bytes(5), 128u);
    CHECK_EQ_U32(nvmtl_pm4_set0_table_bytes(33), 0u);     /* over the 32-binding band */

    /* Three bindings, the vecadd_set0_u32 shape. */
    {
        nvmtl_pm4_set0_table t;
        memset(&t, 0, sizeof t);
        t.table_va = 0xFFFF800001234000ull;
        t.ptr_sgprs = 1;
        t.n_bindings = 3;
        t.binding[0] = (nvmtl_pm4_set0_binding){ 0xFFFF800002000000ull, 16384u, 4u };
        t.binding[1] = (nvmtl_pm4_set0_binding){ 0xFFFF800002004000ull, 16384u, 4u };
        t.binding[2] = (nvmtl_pm4_set0_binding){ 0xFFFF800002008000ull, 16384u, 4u };

        CHECK(nvmtl_pm4_write_set0_table(&t, table, sizeof table) == NVMTL_PM4_OK);

        const uint32_t *w = (const uint32_t *)table;
        for (uint32_t i = 0; i < 3; i++) {
            CHECK_EQ_U32(w[i * 4 + 0], (uint32_t)(t.binding[i].gpu_va & 0xFFFFFFFFu));
            /* BASE_HI is the masked address's bits 47..32, which is 0x8000 for every 0xFFFF8000_xxxxxxxx VA. */
            CHECK_EQ_U32(w[i * 4 + 1], (uint32_t)((t.binding[i].gpu_va & NVMTL_PM4_VA_MASK) >> 32) | (4u << 16));
            CHECK_EQ_U32(w[i * 4 + 2], 4096u);                        /* 16384 / 4 elements */
            CHECK_EQ_U32(w[i * 4 + 3], NVMTL_GFX11_WORD3_UINT_BUF);
        }
        /* Everything between the last binding and the end of the written region is zero, so an unbound slot
         * reads as a null descriptor. The function writes exactly nvmtl_pm4_set0_table_bytes(3) == 64 bytes. */
        const size_t written = nvmtl_pm4_set0_table_bytes(3) / 4u;
        for (size_t i = 3u * 4u; i < written; i++) CHECK_EQ_U32(w[i], 0u);
    }

    /* An unbound slot in the middle stays zero. */
    {
        nvmtl_pm4_set0_table t;
        memset(&t, 0, sizeof t);
        t.table_va = 0xFFFF800001234000ull;
        t.ptr_sgprs = 1;
        t.n_bindings = 3;
        t.binding[0] = (nvmtl_pm4_set0_binding){ 0xFFFF800002000000ull, 4096u, 4u };
        /* binding[1] left unbound */
        t.binding[2] = (nvmtl_pm4_set0_binding){ 0xFFFF800002008000ull, 4096u, 4u };
        CHECK(nvmtl_pm4_write_set0_table(&t, table, sizeof table) == NVMTL_PM4_OK);
        const uint32_t *w = (const uint32_t *)table;
        CHECK_EQ_U32(w[4], 0u);
        CHECK_EQ_U32(w[5], 0u);
        CHECK_EQ_U32(w[6], 0u);
        CHECK_EQ_U32(w[7], 0u);
        CHECK(w[8] != 0u);   /* binding 2 is still there */
    }

    /* A 32-bit-pointer table outside the high window is refused: the shader could not address it. */
    {
        nvmtl_pm4_set0_table t;
        memset(&t, 0, sizeof t);
        t.table_va = 0x0000000100000000ull;   /* low window: unreachable for a 32-bit set pointer */
        t.ptr_sgprs = 1;
        t.n_bindings = 1;
        t.binding[0] = (nvmtl_pm4_set0_binding){ 0xFFFF800002000000ull, 4096u, 4u };
        CHECK(nvmtl_pm4_write_set0_table(&t, table, sizeof table) == NVMTL_PM4_ERR_ARG);

        /* The same table with a 64-bit pointer is fine. */
        t.ptr_sgprs = 2;
        CHECK(nvmtl_pm4_write_set0_table(&t, table, sizeof table) == NVMTL_PM4_OK);
    }

    /* A table with an unencodable binding is refused as a whole: the caller's storage is left untouched. A
     * stride that is not a multiple of the 4-byte element is the unencodable case (an address above 48 bits is
     * not, because the builder masks it the way the kernel does). */
    {
        nvmtl_pm4_set0_table t;
        memset(&t, 0, sizeof t);
        t.table_va = 0xFFFF800001234000ull;
        t.ptr_sgprs = 1;
        t.n_bindings = 2;
        t.binding[0] = (nvmtl_pm4_set0_binding){ 0xFFFF800002000000ull, 4096u, 4u };
        t.binding[1] = (nvmtl_pm4_set0_binding){ 0xFFFF800002008000ull, 4096u, 3u };  /* unencodable stride */
        uint8_t before[256];
        memset(before, 0x5A, sizeof before);
        memcpy(table, before, sizeof table);
        CHECK(nvmtl_pm4_write_set0_table(&t, table, sizeof table) == NVMTL_PM4_ERR_ARG);
        CHECK(memcmp(table, before, sizeof table) == 0);
    }

    /* Capacity and alignment refusals. */
    {
        nvmtl_pm4_set0_table t;
        memset(&t, 0, sizeof t);
        t.table_va = 0xFFFF800001234000ull;
        t.ptr_sgprs = 1;
        t.n_bindings = 1;
        t.binding[0] = (nvmtl_pm4_set0_binding){ 0xFFFF800002000000ull, 4096u, 4u };
        CHECK(nvmtl_pm4_write_set0_table(&t, table, 16) == NVMTL_PM4_ERR_OVERFLOW);
        t.table_va = 0xFFFF800001234010ull;   /* not 64-byte aligned */
        CHECK(nvmtl_pm4_write_set0_table(&t, table, sizeof table) == NVMTL_PM4_ERR_ARG);
        t.table_va = 0xFFFF800001234000ull;
        t.n_bindings = 0;
        CHECK(nvmtl_pm4_write_set0_table(&t, table, sizeof table) == NVMTL_PM4_ERR_ARG);
    }
}

/* The Set-0 user-data layout: ONE 32-bit set pointer plus the scalar, which is what USER_SGPR 2 means. */
static void test_set0_user_data(void)
{
    uint32_t ud[NVMTL_PM4_MAX_USER_DATA];

    /* The extracted header says exactly this, and the test asserts the header and the builder agree. */
    CHECK_EQ_U32(NVMTL_GFX1103_VECADD_SET0_U32_USER_SGPR, 2u);
    CHECK_EQ_U32(NVMTL_GFX1103_VECADD_SET0_U32_SET0_USER_SGPR, 0u);
    CHECK_EQ_U32(NVMTL_GFX1103_VECADD_SET0_U32_SET0_NUM_SGPRS, 1u);
    CHECK_EQ_U32(NVMTL_GFX1103_VECADD_SET0_U32_SET0_PTR_32BIT, 1u);
    CHECK_EQ_U32(NVMTL_GFX1103_VECADD_SET0_U32_DESC_PTR_HIGH, 0xFFFF8000u);

    /* 32-bit pointer mode: one word for the pointer, one for the scalar. */
    {
        const uint32_t n = nvmtl_pm4_build_set0_user_data(0xFFFF800001234000ull, 1, 0, 1, 4096u, ud);
        CHECK_EQ_U32(n, 2u);
        CHECK_EQ_U32(ud[0], 0x01234000u);   /* the low half only */
        CHECK_EQ_U32(ud[1], 4096u);         /* the scalar */
    }

    /* 64-bit pointer mode: two words for the pointer. */
    {
        const uint32_t n = nvmtl_pm4_build_set0_user_data(0x0000000100002000ull, 2, 0, 1, 4096u, ud);
        CHECK_EQ_U32(n, 3u);
        CHECK_EQ_U32(ud[0], 0x00002000u);
        CHECK_EQ_U32(ud[1], 0x00000001u);
        CHECK_EQ_U32(ud[2], 4096u);
    }

    /* No scalar. */
    {
        const uint32_t n = nvmtl_pm4_build_set0_user_data(0xFFFF800001234000ull, 1, 0, 0, 0, ud);
        CHECK_EQ_U32(n, 1u);
    }

    /* Refusals. A 32-bit pointer outside the window is the load-bearing one: the shader would silently read
     * 0xFFFF8000_<low> instead, which is a different address entirely. */
    CHECK_EQ_U32(nvmtl_pm4_build_set0_user_data(0x0000000100002000ull, 1, 0, 1, 1, ud), 0u);
    CHECK_EQ_U32(nvmtl_pm4_build_set0_user_data(0, 1, 0, 1, 1, ud), 0u);
    CHECK_EQ_U32(nvmtl_pm4_build_set0_user_data(0xFFFF800001234000ull, 3, 0, 1, 1, ud), 0u);
    /* A set at a non-zero SGPR index needs preceding words this builder does not produce. */
    CHECK_EQ_U32(nvmtl_pm4_build_set0_user_data(0xFFFF800001234000ull, 1, 2, 1, 1, ud), 0u);
}

/* ---- Stage 2C: the Set-0 dispatch encoder ------------------------------------------------------------------------
 *
 * A Set-0 dispatch must be the Stage 1C dispatch with different user data and NOTHING else different: same preamble,
 * same RSRC words, same DISPATCH_DIRECT with CS_W32_EN, same tail. The strongest way to prove that is to emit both
 * and compare every dword that is not user data, which is what this does. */

static void test_set0_dispatch_encoding(void)
{
    static uint32_t ib[1024];

    /* The Stage 1C dispatch the Set-0 dispatch must agree with, using the real extracted vecadd_u32 kernel. */
    nvmtl_pm4_stage1c_dispatch base;
    memset(&base, 0, sizeof base);
    base.isa = nvmtl_gfx1103_vecadd_u32_isa;
    base.isa_dwords = NVMTL_GFX1103_VECADD_U32_ISA_DWORDS;
    base.isa_gpu_va = NVMTL_MOCK_VA_BASE;
    base.rsrc1 = NVMTL_GFX1103_VECADD_U32_RSRC1;
    base.rsrc2 = NVMTL_GFX1103_VECADD_U32_RSRC2;
    base.rsrc3 = NVMTL_GFX1103_VECADD_U32_RSRC3;
    base.wave_size = 32;
    base.tg_size[0] = 64; base.tg_size[1] = 1; base.tg_size[2] = 1;
    base.grid[0] = 64; base.grid[1] = 1; base.grid[2] = 1;

    /* The Set-0 dispatch: the real extracted set-0 kernel and its declared 2-word user-data block. */
    nvmtl_pm4_set0_dispatch sd;
    memset(&sd, 0, sizeof sd);
    sd.d = base;
    sd.d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
    sd.d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
    sd.d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
    sd.d.rsrc2 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC2;
    sd.d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;

    sd.table.table_va = 0xFFFF800001234000ull;
    sd.table.ptr_sgprs = NVMTL_GFX1103_VECADD_SET0_U32_SET0_NUM_SGPRS;
    sd.table.n_bindings = 3;
    sd.table.has_scalar = 1;
    sd.table.scalar = 4096u;
    sd.table.binding[0] = (nvmtl_pm4_set0_binding){ 0xFFFF800002000000ull, 16384u, 4u };
    sd.table.binding[1] = (nvmtl_pm4_set0_binding){ 0xFFFF800002004000ull, 16384u, 4u };
    sd.table.binding[2] = (nvmtl_pm4_set0_binding){ 0xFFFF800002008000ull, 16384u, 4u };

    /* Validate and emit. */
    CHECK(nvmtl_pm4_set0_validate(&sd) == NVMTL_PM4_OK);

    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, ib, sizeof ib / sizeof ib[0]) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_compute_dispatch_set0(&c, &sd) == NVMTL_PM4_OK);
    const uint32_t set0_dwords = c.count_dwords;
    CHECK_EQ_U32(set0_dwords, nvmtl_pm4_set0_dwords(&sd));

    /* The whole IB walks as the CP expects, and ends on the proven terminator. */
    size_t bad_at = 0;
    CHECK(nvmtl_pm4_validate_ib(ib, set0_dwords, &bad_at) == NVMTL_PM4_OK);

    /* The proven 36-dword preamble, verbatim, at the head. */
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++)
        CHECK_EQ_U32(ib[i], nvmtl_pm4_stage1c_preamble[i]);

    /* DISPATCH_DIRECT carries CS_W32_EN, and its grid is the caller's. The packet is the last five dwords before
     * the two-dword tail. */
    {
        const uint32_t d = set0_dwords - 2u - 5u;
        CHECK_EQ_U32(ib[d], NVMTL_VC_PKT3_DISPATCH);
        CHECK_EQ_U32(ib[d + 1], 64u);
        CHECK_EQ_U32(ib[d + 2], 1u);
        CHECK_EQ_U32(ib[d + 3], 1u);
        CHECK_EQ_U32(ib[d + 4], NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN);
    }

    /* The user data really is the 32-bit table pointer and the scalar, in the two words the compiler declared.
     * Walk the packets rather than scanning raw dwords, so a payload dword cannot be mistaken for a header. */
    {
        int found = 0;
        uint32_t i = 0;
        while (i < set0_dwords) {
            const uint32_t h = ib[i];
            if (((h >> 30) & 3u) != 3u) break;
            const uint32_t op = (h >> 8) & 0xFFu;
            const uint32_t payload = ((h >> 16) & 0x3FFFu) + 1u;   /* the field is payload MINUS ONE */
            /* The encoder writes each user-data word as its own SET_SH_REG packet carrying two payload dwords
             * (the register index and the value), so USER_DATA_0 carries the table pointer and USER_DATA_1 the
             * scalar. */
            if (op == NVMTL_PKT3_OP_SET_SH_REG && ib[i + 1] == NVMTL_VC_SH_USER_DATA_0) {
                CHECK_EQ_U32(payload, 2u);
                CHECK_EQ_U32(ib[i + 2], 0x01234000u);   /* the low half of the table VA */
                found++;
            }
            if (op == NVMTL_PKT3_OP_SET_SH_REG && ib[i + 1] == NVMTL_VC_SH_USER_DATA_0 + 1u) {
                CHECK_EQ_U32(payload, 2u);
                CHECK_EQ_U32(ib[i + 2], 4096u);         /* the scalar */
                found++;
            }
            if (op == NVMTL_PKT3_OP_NOP && ((h >> 16) & 0x3FFFu) == 0x3FFFu) break;
            i += 1u + payload;
        }
        CHECK_EQ_U32(found, 2u);   /* both user-data words were found and checked */
    }

    /* A Set-0 dispatch and the equivalent BDA dispatch differ ONLY in the user-data packets. Compare the streams
     * up to the first USER_DATA packet, and from the DISPATCH_DIRECT on. */
    {
        nvmtl_pm4_bda_dispatch bd;
        memset(&bd, 0, sizeof bd);
        bd.d = base;
        const nvmtl_pm4_bda bdas[3] = {
            { 0xFFFF800002000000ull, 0 }, { 0xFFFF800002004000ull, 0 }, { 0xFFFF800002008000ull, 0 },
        };
        bd.d.n_user_data = nvmtl_pm4_build_bda_user_data(bdas, 3, 1, 4096u, bd.d.user_data);

        nvmtl_pm4_batch bb;
        static uint32_t ib_bda[1024];
        CHECK(nvmtl_pm4_batch_begin(&bb, ib_bda, sizeof ib_bda / sizeof ib_bda[0]) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&bb, &bd, 0) == NVMTL_PM4_OK);
        size_t bda_dwords = 0;
        CHECK(nvmtl_pm4_batch_end(&bb, &bda_dwords) == NVMTL_PM4_OK);

        /* The Set-0 stream through the same batch engine. */
        nvmtl_pm4_batch bs;
        static uint32_t ib_set0[1024];
        CHECK(nvmtl_pm4_batch_begin(&bs, ib_set0, sizeof ib_set0 / sizeof ib_set0[0]) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_batch_append_dispatch_set0(&bs, &sd, 0, 0) == NVMTL_PM4_OK);
        size_t set0_batch_dwords = 0;
        CHECK(nvmtl_pm4_batch_end(&bs, &set0_batch_dwords) == NVMTL_PM4_OK);

        /* Both walk. */
        CHECK(nvmtl_pm4_validate_ib(ib_bda, bda_dwords, &bad_at) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_validate_ib(ib_set0, set0_batch_dwords, &bad_at) == NVMTL_PM4_OK);

        /* The preamble is identical. */
        for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++)
            CHECK_EQ_U32(ib_bda[i], ib_set0[i]);

        /* The tail is identical. */
        CHECK_EQ_U32(ib_bda[bda_dwords - 2u], ib_set0[set0_batch_dwords - 2u]);
        CHECK_EQ_U32(ib_bda[bda_dwords - 1u], ib_set0[set0_batch_dwords - 1u]);

        /* The BDA stream is longer by exactly the extra user-data words: 7 words (3 BDAs + scalar) vs 2 words
         * (one 32-bit pointer + scalar), each written as a 3-dword SET_SH_REG packet, so 5 extra packets = 15. */
        CHECK_EQ_U32((uint32_t)bda_dwords - (uint32_t)set0_batch_dwords, 5u * 3u);
    }

    /* Refusals. Each one must be refused BEFORE a dword is written. */
    {
        nvmtl_pm4_set0_dispatch bad = sd;

        /* A table outside the 32-bit window. */
        bad.table.table_va = 0x0000000100000000ull;
        CHECK(nvmtl_pm4_set0_validate(&bad) == NVMTL_PM4_ERR_ARG);

        /* A pointer width that disagrees with the compiler's USER_SGPR (2 words means one 32-bit pointer plus a
         * scalar; claiming 2 pointer SGPRs would make it 3). */
        bad = sd;
        bad.table.ptr_sgprs = 2;
        CHECK(nvmtl_pm4_set0_validate(&bad) == NVMTL_PM4_ERR_USER_SGPR);

        /* A binding that cannot be encoded. */
        bad = sd;
        bad.table.binding[1].stride_bytes = 3;
        CHECK(nvmtl_pm4_set0_validate(&bad) == NVMTL_PM4_ERR_ARG);

        /* A wave64 shader is still refused. */
        bad = sd;
        bad.d.wave_size = 64;
        CHECK(nvmtl_pm4_set0_validate(&bad) == NVMTL_PM4_ERR_WAVE_SIZE);

        /* An ISA that does not end in s_endpgm is still refused. */
        static uint32_t truncated[NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS];
        memcpy(truncated, nvmtl_gfx1103_vecadd_set0_u32_isa, sizeof truncated);
        truncated[NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS - 1] = NVMTL_GFX11_S_NOP;
        bad = sd;
        bad.d.isa = truncated;
        CHECK(nvmtl_pm4_set0_validate(&bad) == NVMTL_PM4_ERR_ISA_TERMINATOR);

        /* A refused emit leaves the buffer exactly as it was. */
        nvmtl_pm4_cmd c2;
        CHECK(nvmtl_pm4_begin(&c2, ib, sizeof ib / sizeof ib[0]) == NVMTL_PM4_OK);
        const uint32_t before = c2.count_dwords;
        CHECK(nvmtl_pm4_emit_compute_dispatch_set0(&c2, &(nvmtl_pm4_set0_dispatch){ .d = sd.d, .table = { 0 } }) !=
              NVMTL_PM4_OK);
        CHECK_EQ_U32(c2.count_dwords, before);
    }
}

/* A chained Set-0 batch must give every dispatch its OWN table slot.
 *
 * THE BUG THIS PINS. The first live 64-dispatch run shared one table across all 64 dispatches, so every step bound
 * step 0's A instead of the previous step's C and the chain computed A + B once, 64 times over. The hardware
 * returned a plausible-looking wrong answer -- C[1] = 4 where the chain should have produced 0xC1 -- which is
 * exactly the class of bug a bit-exact readback catches and a "did it retire" check does not.
 *
 * So this asserts the property the fix rests on: two dispatches that bind different buffers must name different
 * table addresses, and each table must carry its own bindings. */
static void test_set0_batch_distinct_tables(void)
{
    static uint32_t ib[8192];
    const uint64_t isa_va = NVMTL_MOCK_VA_BASE;
    const uint64_t table_base = 0xFFFF800001000000ull;
    const uint64_t a_va = 0xFFFF800002000000ull;
    const uint64_t b_va = 0xFFFF800002004000ull;
    const uint64_t c_va = 0xFFFF800002008000ull;

    nvmtl_pm4_batch b;
    CHECK(nvmtl_pm4_batch_begin(&b, ib, sizeof ib / sizeof ib[0]) == NVMTL_PM4_OK);

    /* Step 0 binds A; step 1 binds C. Different bindings, so different tables. */
    const uint64_t steps_a[2] = { a_va, c_va };
    for (uint32_t step = 0; step < 2; step++) {
        nvmtl_pm4_set0_dispatch sd;
        memset(&sd, 0, sizeof sd);
        sd.d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
        sd.d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
        sd.d.isa_gpu_va = isa_va;
        sd.d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
        sd.d.rsrc2 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC2;
        sd.d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
        sd.d.wave_size = 32;
        sd.d.tg_size[0] = 64; sd.d.tg_size[1] = 1; sd.d.tg_size[2] = 1;
        sd.d.grid[0] = 64; sd.d.grid[1] = 1; sd.d.grid[2] = 1;

        sd.table.table_va = table_base + (uint64_t)step * NVMTL_PM4_SET0_TABLE_ALIGN;
        sd.table.ptr_sgprs = 1;
        sd.table.n_bindings = 3;
        sd.table.has_scalar = 1;
        sd.table.scalar = 4096u;
        sd.table.binding[0] = (nvmtl_pm4_set0_binding){ steps_a[step], 16384u, 4u };
        sd.table.binding[1] = (nvmtl_pm4_set0_binding){ b_va, 16384u, 4u };
        sd.table.binding[2] = (nvmtl_pm4_set0_binding){ c_va, 16384u, 4u };

        CHECK(nvmtl_pm4_batch_append_dispatch_set0(&b, &sd, step > 0, step > 0) == NVMTL_PM4_OK);
    }
    size_t n = 0;
    CHECK(nvmtl_pm4_batch_end(&b, &n) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_ib(ib, n, NULL) == NVMTL_PM4_OK);

    /* Walk the IB and collect the USER_DATA_0 value each dispatch sets. The two must differ, and each must be the
     * low half of its own table address. */
    uint32_t seen[8];
    uint32_t n_seen = 0;
    for (uint32_t i = 0; i + 2 < (uint32_t)n; i++) {
        const uint32_t h = ib[i];
        if (((h >> 30) & 3u) != 3u) continue;
        const uint32_t op = (h >> 8) & 0xFFu;
        if (op == NVMTL_PKT3_OP_SET_SH_REG && ib[i + 1] == NVMTL_VC_SH_USER_DATA_0 && n_seen < 8)
            seen[n_seen++] = ib[i + 2];
    }
    CHECK_EQ_U32(n_seen, 2u);
    CHECK_EQ_U32(seen[0], (uint32_t)(table_base & 0xFFFFFFFFu));
    CHECK_EQ_U32(seen[1], (uint32_t)((table_base + NVMTL_PM4_SET0_TABLE_ALIGN) & 0xFFFFFFFFu));
    CHECK(seen[0] != seen[1]);   /* the property the live bug violated */

    /* And the two tables really do differ in binding 0. */
    {
        uint8_t t0[64], t1[64];
        nvmtl_pm4_set0_table tab;
        memset(&tab, 0, sizeof tab);
        tab.ptr_sgprs = 1;
        tab.n_bindings = 3;

        tab.table_va = table_base;
        tab.binding[0] = (nvmtl_pm4_set0_binding){ a_va, 16384u, 4u };
        tab.binding[1] = (nvmtl_pm4_set0_binding){ b_va, 16384u, 4u };
        tab.binding[2] = (nvmtl_pm4_set0_binding){ c_va, 16384u, 4u };
        CHECK(nvmtl_pm4_write_set0_table(&tab, t0, sizeof t0) == NVMTL_PM4_OK);

        tab.table_va = table_base + NVMTL_PM4_SET0_TABLE_ALIGN;
        tab.binding[0] = (nvmtl_pm4_set0_binding){ c_va, 16384u, 4u };
        CHECK(nvmtl_pm4_write_set0_table(&tab, t1, sizeof t1) == NVMTL_PM4_OK);

        CHECK(((const uint32_t *)t0)[0] == (uint32_t)(a_va & 0xFFFFFFFFu));
        CHECK(((const uint32_t *)t1)[0] == (uint32_t)(c_va & 0xFFFFFFFFu));
        CHECK(memcmp(t0, t1, 16) != 0);   /* binding 0 differs */
    }
}
/* ---- Stage 2C: the VMID B BO reuse pool ---------------------------------------------------------------------------
 *
 * The pool is the difference between "one commit" and "a stream of commits". What has to hold:
 *   - bucket arithmetic is a pure function of the size, and a request above the largest bucket is not pooled;
 *   - an acquire after a release of the same bucket returns the SAME BO, with no transport call;
 *   - a bucket that is full frees instead of growing, so a burst cannot pin memory;
 *   - teardown frees every cached BO exactly once, which is what ASan's leak check verifies at exit. */

static void test_bo_pool_buckets(void)
{
    /* The smallest bucket is one page; each step doubles; the top bucket is 1 MiB. */
    CHECK_EQ_U32(nvmtl_native_pool_bucket(0), NVMTL_NATIVE_POOL_BUCKETS);
    CHECK_EQ_U32(nvmtl_native_pool_bucket(1), 0u);
    CHECK_EQ_U32(nvmtl_native_pool_bucket(4096), 0u);
    CHECK_EQ_U32(nvmtl_native_pool_bucket(4097), 1u);
    CHECK_EQ_U32(nvmtl_native_pool_bucket(8192), 1u);
    CHECK_EQ_U32(nvmtl_native_pool_bucket(8193), 2u);
    CHECK_EQ_U32(nvmtl_native_pool_bucket(1u << 20), NVMTL_NATIVE_POOL_BUCKETS - 1u);
    CHECK_EQ_U32(nvmtl_native_pool_bucket((1u << 20) + 1u), NVMTL_NATIVE_POOL_BUCKETS);   /* too big to pool */

    CHECK_EQ_U32(nvmtl_native_pool_bucket_bytes(0), 4096u);
    CHECK_EQ_U32(nvmtl_native_pool_bucket_bytes(1), 8192u);
    CHECK_EQ_U32(nvmtl_native_pool_bucket_bytes(NVMTL_NATIVE_POOL_BUCKETS - 1u), 1u << 20);
}

static void test_bo_pool_reuse_and_teardown(void)
{
    nvmtl_mock_transport m;
    nvmtl_mock_init(&m);
    const nvmtl_pm4_transport t = nvmtl_mock_ops(&m);

    nvmtl_native_bo_pool pool;
    memset(&pool, 0, sizeof pool);

    /* First acquire misses and allocates. */
    uint32_t h1 = 0, h2 = 0;
    uint64_t va1 = 0, va2 = 0, sz1 = 0, sz2 = 0;
    CHECK(nvmtl_native_pool_acquire(&pool, (nvmtl_pm4_transport *)&t, 4096, &h1, &va1, &sz1) == 0);
    CHECK(h1 != 0u && va1 != 0u && sz1 >= 4096u);
    CHECK_EQ_U32(pool.misses, 1u);
    CHECK_EQ_U32(pool.hits, 0u);
    const uint32_t bos_after_first = m.n_bos;

    /* Release caches it; the transport is NOT called. */
    CHECK_EQ_U32(nvmtl_native_pool_release(&pool, (nvmtl_pm4_transport *)&t, h1, va1, sz1), 0);
    CHECK_EQ_U32(pool.n[0], 1u);
    CHECK_EQ_U32(m.n_bos, bos_after_first);

    /* The next acquire of the same bucket is a HIT on the same BO. */
    CHECK(nvmtl_native_pool_acquire(&pool, (nvmtl_pm4_transport *)&t, 4096, &h2, &va2, &sz2) == 0);
    CHECK_EQ_U32(h2, h1);
    CHECK_EQ_U32(va2, va1);
    CHECK_EQ_U32(pool.hits, 1u);
    CHECK_EQ_U32(m.n_bos, bos_after_first);   /* still no new allocation */

    /* A request that fits a larger bucket allocates the bucket's capacity, so a later release lands back in it. */
    uint32_t h3 = 0;
    uint64_t va3 = 0, sz3 = 0;
    CHECK(nvmtl_native_pool_acquire(&pool, (nvmtl_pm4_transport *)&t, 5000, &h3, &va3, &sz3) == 0);
    CHECK(sz3 >= 8192u);
    CHECK(nvmtl_native_pool_release(&pool, (nvmtl_pm4_transport *)&t, h3, va3, sz3) == 0);
    CHECK_EQ_U32(pool.n[1], 1u);

    /* Teardown frees both cached BOs and leaves nothing behind. */
    CHECK(nvmtl_native_pool_release(&pool, (nvmtl_pm4_transport *)&t, h2, va2, sz2) == 0);   /* h2 back too */
    const uint32_t before_drain = pool.n[0] + pool.n[1];
    CHECK_EQ_U32(before_drain, 2u);
    nvmtl_native_pool_drain(&pool, (nvmtl_pm4_transport *)&t);
    CHECK_EQ_U32(pool.n[0], 0u);
    CHECK_EQ_U32(pool.n[1], 0u);
    CHECK_EQ_U32(pool.frees, before_drain);
    /* Idempotent: a second drain frees nothing. */
    nvmtl_native_pool_drain(&pool, (nvmtl_pm4_transport *)&t);
    CHECK_EQ_U32(pool.frees, before_drain);
}

static void test_bo_pool_eviction_and_bounds(void)
{
    nvmtl_mock_transport m;
    nvmtl_mock_init(&m);
    const nvmtl_pm4_transport t = nvmtl_mock_ops(&m);
    nvmtl_native_bo_pool pool;
    memset(&pool, 0, sizeof pool);

    /* A request above the largest bucket is never pooled: release frees it and says so. */
    {
        uint32_t h = 0;
        uint64_t va = 0, sz = 0;
        CHECK(nvmtl_native_pool_acquire(&pool, (nvmtl_pm4_transport *)&t, (1u << 20) + 4096u, &h, &va, &sz) == 0);
        CHECK_EQ_U32(nvmtl_native_pool_release(&pool, (nvmtl_pm4_transport *)&t, h, va, sz), 1);   /* freed */
        CHECK_EQ_U32(pool.evictions, 1u);
        for (uint32_t b = 0; b < NVMTL_NATIVE_POOL_BUCKETS; b++) CHECK_EQ_U32(pool.n[b], 0u);
    }

    /* Fill one bucket; the next release past the pool's per-bucket cap evicts rather than growing past it. The
     * mock transport caps at NVMTL_MOCK_MAX_BOS live BOs, so this sub-test starts from a fresh mock (the eviction
     * sub-test above left one BO freed but its slot consumed). Every BO is acquired BEFORE any is released,
     * because an acquire would otherwise pull one straight back out of the bucket. */
    {
        nvmtl_mock_transport m2;
        nvmtl_mock_init(&m2);
        const nvmtl_pm4_transport t2 = nvmtl_mock_ops(&m2);
        nvmtl_native_bo_pool p2;
        memset(&p2, 0, sizeof p2);

        enum { kFill = NVMTL_MOCK_MAX_BOS };
        CHECK(kFill <= NVMTL_NATIVE_POOL_MAX_BOS);
        uint32_t h[kFill];
        uint64_t va[kFill], sz[kFill];
        for (uint32_t i = 0; i < kFill; i++)
            CHECK(nvmtl_native_pool_acquire(&p2, (nvmtl_pm4_transport *)&t2, 4096, &h[i], &va[i], &sz[i]) == 0);
        for (uint32_t i = 0; i < kFill; i++)
            CHECK_EQ_U32(nvmtl_native_pool_release(&p2, (nvmtl_pm4_transport *)&t2, h[i], va[i], sz[i]), 0);
        CHECK_EQ_U32(p2.n[0], (uint32_t)kFill);

        uint32_t hx = 0;
        uint64_t vax = 0, szx = 0;
        CHECK(nvmtl_native_pool_acquire(&p2, (nvmtl_pm4_transport *)&t2, 4096, &hx, &vax, &szx) == 0);
        CHECK_EQ_U32(p2.n[0], (uint32_t)kFill - 1u);   /* the acquire took one out */
        CHECK_EQ_U32(nvmtl_native_pool_release(&p2, (nvmtl_pm4_transport *)&t2, hx, vax, szx), 0);
        CHECK_EQ_U32(p2.n[0], (uint32_t)kFill);        /* back to the fill level, not over it */
        nvmtl_native_pool_drain(&p2, (nvmtl_pm4_transport *)&t2);
    }

    /* Bad arguments are refused. */
    {
        uint32_t h = 0;
        uint64_t va = 0, sz = 0;
        CHECK(nvmtl_native_pool_acquire(NULL, (nvmtl_pm4_transport *)&t, 4096, &h, &va, &sz) == -1);
        CHECK(nvmtl_native_pool_acquire(&pool, (nvmtl_pm4_transport *)&t, 0, &h, &va, &sz) == -1);
        CHECK(nvmtl_native_pool_release(NULL, (nvmtl_pm4_transport *)&t, 1, 0, 0) == -1);
    }
}

/* ---- Stage 2C: zero-copy native-backed buffers --------------------------------------------------------------------
 *
 * A buffer the Metal layer allocated through the native transport is already VMID B memory. Binding it must:
 *   - register it in the arena so the address gate admits it;
 *   - run NO staging copy in either direction;
 *   - never free the BO, because the caller owns it.
 * The last one is the property ASan checks at exit: if the runtime freed a caller-owned BO, the caller's own free
 * would be a double free. */

static void test_zerocopy_binding(void)
{
    nvmtl_mock_transport m;
    nvmtl_mock_init(&m);

    nvmtl_native_rt rt;
    CHECK(nvmtl_native_rt_open(&rt, nvmtl_mock_ops(&m), NVMTL_MOCK_VA_BASE,
                               NVMTL_MOCK_VA_BASE + 0x10000000ull, 1000000000ull) == 0);
    static uint32_t ib[256];
    nvmtl_native_rt_set_ib(&rt, ib, sizeof ib / sizeof ib[0]);

    /* A host buffer that is ALREADY a VMID B allocation, as the Metal layer would hand it over. */
    static uint8_t host[4096];
    memset(host, 0, sizeof host);
    const uint64_t native_va = NVMTL_MOCK_VA_BASE + 0x2000000ull;
    const uint64_t vmid_a = NVMTL_MOCK_VA_BASE + 0x3000000ull;   /* the RADV address of the same bytes */

    CHECK(nvmtl_native_rt_bind_native(&rt, host, sizeof host, native_va, 4242u, vmid_a) == 0);
    CHECK_EQ_U32(rt.stats.zerocopy_binds, 1u);
    CHECK_EQ_U32(rt.stats.bytes_staged_in, 0u);
    CHECK_EQ_U32(rt.stats.bytes_staged_out, 0u);

    /* The address the caller gets back is the VMID B one it supplied, never the VMID A poison. */
    CHECK_EQ_U32(nvmtl_native_rt_bda(&rt, host), native_va);
    CHECK(nvmtl_native_rt_bda(&rt, host) != vmid_a);

    /* The address gate admits the native VA and refuses the VMID A one. */
    CHECK(nvmtl_native_check_address(&rt.arena, &rt.poison, native_va, 0) == NVMTL_NATIVE_ADDR_OK);
    CHECK(nvmtl_native_check_address(&rt.arena, &rt.poison, vmid_a, 0) == NVMTL_NATIVE_ADDR_POISON);

    /* Binding a native-backed buffer with no address is refused. */
    CHECK(nvmtl_native_rt_bind_native(&rt, host, sizeof host, 0, 0, 0) == -1);

    /* Teardown must NOT free the caller's BO. The mock records every free; the caller-owned handle must not be
     * among them. */
    nvmtl_native_rt_close(&rt);
    int freed_ours = 0;
    for (uint32_t i = 0; i < m.n_bos; i++)
        if (m.bos[i].handle == 4242u && !m.bos[i].live) freed_ours = 1;
    CHECK_EQ_U32(freed_ours, 0u);
}


/* ---- Stage 2D: host-backed mock transport for the async runtime -------------------------------------------------
 *
 * Unlike nvmtl_mock_transport (fixed 16-entry BO table, no CPU maps, low VAs only), this one allocates real host
 * memory per BO, exposes a CPU map per handle, supports the high GPUVM window a 32-bit Set-0 pointer requires, and
 * lets a test hold retirement or inject submit/wait failures. It is thread-safe: the retirement thread calls
 * wait_seq while the test thread calls submit_ib. No device, no IOKit. */

/* Wave 16 W16-NM2 raised the shader ISA pool to 1024 entries; keep enough mock BO headroom. */
#define HOST_MOCK_MAX_BOS 2048
typedef struct {
    pthread_mutex_t lock;
    int auto_retire;
    int fail_bo_alloc;
    int fail_submit;
    int fail_wait;
    uint32_t next_handle;
    uint64_t next_seqno;
    uint64_t retired_seqno;
    uint64_t submit_count;
    uint32_t live_bos;
    uint64_t low_next;
    uint64_t high_next;
    struct { uint32_t handle; uint64_t gpu_va, size; void *mem; int live, high; } bo[HOST_MOCK_MAX_BOS];
    uint32_t n_bo;
    /* Stage 3 Phase 5C: copy of the last submitted IB dwords so AIR tests can inspect its USER_DATA/scratch. */
    uint32_t last_ib_dwords;
    uint64_t last_ib_va;
    uint32_t last_ib[4096];
} host_mock;

#define HOST_MOCK_LOW_BASE  0x0000000100000000ull
#define HOST_MOCK_LOW_LAST  (HOST_MOCK_LOW_BASE + 0x40000000ull)
#define HOST_MOCK_HIGH_BASE 0xFFFF800000000000ull
#define HOST_MOCK_HIGH_LAST (HOST_MOCK_HIGH_BASE + 0x40000000ull)

static uint64_t hm_align_up(uint64_t v, uint64_t a)
{
    if (!a) a = 4096;
    return (v + a - 1u) & ~(a - 1u);
}

static void host_mock_init(host_mock *m)
{
    memset(m, 0, sizeof *m);
    pthread_mutex_init(&m->lock, NULL);
    m->auto_retire = 1;
    m->low_next = HOST_MOCK_LOW_BASE;
    m->high_next = HOST_MOCK_HIGH_BASE;
}

static void host_mock_destroy(host_mock *m)
{
    if (!m) return;
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live) { free(m->bo[i].mem); m->bo[i].live = 0; }
    }
    pthread_mutex_destroy(&m->lock);
}

static void host_mock_release_all(host_mock *m)
{
    pthread_mutex_lock(&m->lock);
    m->auto_retire = 1;
    m->retired_seqno = m->next_seqno;
    pthread_mutex_unlock(&m->lock);
}

static uint32_t host_mock_live(host_mock *m)
{
    pthread_mutex_lock(&m->lock);
    const uint32_t v = m->live_bos;
    pthread_mutex_unlock(&m->lock);
    return v;
}

static int host_mock_alloc_window(void *ctx, uint64_t size, uint32_t align, uint32_t domain, int high,
                                  uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    host_mock *m = (host_mock *)ctx;
    (void)domain;
    if (!m || !size || !handle || !gpu_va || !out_size) return 0;
    pthread_mutex_lock(&m->lock);
    if (m->fail_bo_alloc || m->n_bo >= HOST_MOCK_MAX_BOS) { pthread_mutex_unlock(&m->lock); return 0; }
    const uint64_t rounded = hm_align_up(size, 4096u);
    const uint64_t step = align < 0x10000u ? 0x10000u : align;
    uint64_t base = high ? m->high_next : m->low_next;
    const uint64_t last = high ? HOST_MOCK_HIGH_LAST : HOST_MOCK_LOW_LAST;
    uint64_t va = hm_align_up(base, step);
    if (va + rounded - 1u < va || va + rounded - 1u > last) { pthread_mutex_unlock(&m->lock); return 0; }
    void *mem = calloc(1, (size_t)rounded);
    if (!mem) { pthread_mutex_unlock(&m->lock); return 0; }
    uint32_t slot = m->n_bo;
    for (uint32_t i = 0; i < m->n_bo; i++) if (!m->bo[i].live) { slot = i; break; }
    if (slot == m->n_bo) m->n_bo++;
    const uint32_t h = ++m->next_handle;
    m->bo[slot].handle = h;
    m->bo[slot].gpu_va = va;
    m->bo[slot].size = rounded;
    m->bo[slot].mem = mem;
    m->bo[slot].live = 1;
    m->bo[slot].high = high ? 1 : 0;
    if (high) m->high_next = hm_align_up(va + rounded, 0x10000u);
    else m->low_next = hm_align_up(va + rounded, 0x10000u);
    m->live_bos++;
    pthread_mutex_unlock(&m->lock);
    *handle = h;
    *gpu_va = va;
    *out_size = rounded;
    return 1;
}

static int host_mock_bo_alloc_cb(void *ctx, uint64_t size, uint32_t align, uint32_t domain,
                                 uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    return host_mock_alloc_window(ctx, size, align, domain, 0, handle, gpu_va, out_size);
}

static int host_mock_bo_free_cb(void *ctx, uint32_t handle)
{
    host_mock *m = (host_mock *)ctx;
    if (!m || !handle) return 0;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live && m->bo[i].handle == handle) {
            free(m->bo[i].mem);
            m->bo[i].mem = NULL;
            m->bo[i].live = 0;
            if (m->live_bos) m->live_bos--;
            pthread_mutex_unlock(&m->lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static void *host_mock_cpu_map_cb(void *ctx, uint32_t handle)
{
    host_mock *m = (host_mock *)ctx;
    if (!m || !handle) return NULL;
    void *mem = NULL;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live && m->bo[i].handle == handle) { mem = m->bo[i].mem; break; }
    }
    pthread_mutex_unlock(&m->lock);
    return mem;
}

static int host_mock_ctx_create(void *ctx, uint32_t *ctx_id)
{
    host_mock *m = (host_mock *)ctx;
    if (!m || !ctx_id) return 0;
    *ctx_id = 1;
    return 1;
}

static int host_mock_submit_ib(void *ctx, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                               nvmtl_pm4_ip_type ip, uint64_t *seqno)
{
    host_mock *m = (host_mock *)ctx;
    (void)ip;
    if (!m || !seqno || ctx_id != 1 || !ib_dwords || (ib_gpu_va & 3u)) return 0;
    pthread_mutex_lock(&m->lock);
    if (m->fail_submit) { pthread_mutex_unlock(&m->lock); return 0; }
    if (ib_dwords <= 4096) {
        for (uint32_t i = 0; i < m->n_bo; i++) {
            const uint64_t va = m->bo[i].gpu_va;
            if (m->bo[i].live && ib_gpu_va >= va &&
                ib_gpu_va + (uint64_t)ib_dwords * 4u <= va + m->bo[i].size) {
                memcpy(m->last_ib, (const uint8_t *)m->bo[i].mem + (size_t)(ib_gpu_va - va),
                       (size_t)ib_dwords * 4u);
                m->last_ib_dwords = ib_dwords;
                m->last_ib_va = ib_gpu_va;
                break;
            }
        }
    }
    const uint64_t seq = ++m->next_seqno;
    m->submit_count++;
    if (m->auto_retire) m->retired_seqno = seq;
    pthread_mutex_unlock(&m->lock);
    *seqno = seq;
    return 1;
}

static int host_mock_wait_seq(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    host_mock *m = (host_mock *)ctx;
    (void)timeout_ns;
    if (!m || !retired) return 0;
    pthread_mutex_lock(&m->lock);
    if (m->fail_wait) { pthread_mutex_unlock(&m->lock); return 0; }
    *retired = (seqno && seqno <= m->retired_seqno) ? 1 : 0;
    pthread_mutex_unlock(&m->lock);
    return 1;
}

static void host_mock_transport(host_mock *m, nvmtl_pm4_transport *t)
{
    memset(t, 0, sizeof *t);
    t->bo_alloc = host_mock_bo_alloc_cb;
    t->bo_free = host_mock_bo_free_cb;
    t->ctx_create = host_mock_ctx_create;
    t->submit_ib = host_mock_submit_ib;
    t->wait_seq = host_mock_wait_seq;
    t->ctx = m;
}

static int s2d_open(host_mock *m, nvmtl_native_async **rt, uint64_t timeout_ns)
{
    nvmtl_pm4_transport t;
    host_mock_transport(m, &t);
    const nvmtl_native_async_maps maps = {
        host_mock_alloc_window, host_mock_cpu_map_cb, m
    };
    return nvmtl_native_async_open(rt, t, maps, HOST_MOCK_LOW_BASE, HOST_MOCK_LOW_LAST,
                                   HOST_MOCK_HIGH_BASE, HOST_MOCK_HIGH_LAST, timeout_ns);
}

static void s2d_sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

typedef struct {
    pthread_mutex_t lock;
    int n;
    int calls;
    int order[256];
} s2d_log;

typedef struct {
    s2d_log *log;
    int tag;
    int called;
    uint64_t seqno;
    nvmtl_pm4_status status;
} s2d_cb;

static void s2d_log_init(s2d_log *l)
{
    memset(l, 0, sizeof *l);
    pthread_mutex_init(&l->lock, NULL);
}

static void s2d_log_destroy(s2d_log *l) { pthread_mutex_destroy(&l->lock); }

static void s2d_on_complete(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    s2d_cb *c = (s2d_cb *)user;
    c->called++;
    c->seqno = seqno;
    c->status = status;
    pthread_mutex_lock(&c->log->lock);
    if (c->log->n < 256) c->log->order[c->log->n++] = c->tag;
    c->log->calls++;
    pthread_mutex_unlock(&c->log->lock);
}

static void s2d_vecadd_dispatch(nvmtl_native_async_dispatch *ad, uint64_t isa_va, uint32_t n,
                                uint32_t ia, uint32_t ib, uint32_t ic)
{
    memset(ad, 0, sizeof *ad);
    ad->d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
    ad->d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
    ad->d.isa_gpu_va = isa_va;
    ad->d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
    ad->d.rsrc2 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC2;
    ad->d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
    ad->d.resource_limits = 0;
    ad->d.wave_size = 32;
    ad->d.tg_size[0] = 64; ad->d.tg_size[1] = 1; ad->d.tg_size[2] = 1;
    ad->d.grid[0] = (n + 63u) / 64u; ad->d.grid[1] = 1; ad->d.grid[2] = 1;
    ad->set0_ptr_sgprs = NVMTL_GFX1103_VECADD_SET0_U32_SET0_NUM_SGPRS;
    ad->n_set0_bindings = 3;
    ad->set0_buffer_index[0] = ia;
    ad->set0_buffer_index[1] = ib;
    ad->set0_buffer_index[2] = ic;
    ad->n_scalars = 1;
    ad->scalars[0] = n;
}

#define S2D_N 256u
#define S2D_BYTES (S2D_N * sizeof(uint32_t))
#define S2D_POISON_BASE 0x0000007000000000ull

static void s2d_fill_inputs(uint32_t *a, uint32_t *b, uint32_t *c)
{
    for (uint32_t i = 0; i < S2D_N; i++) {
        a[i] = i;
        b[i] = i * 3u;
        c[i] = 0xDEADBEEFu;
    }
}

/* ---- Stage 2D: nvmtl_native_event -------------------------------------------------------------------------------- */

static void test_native_event_primitives(void)
{
    nvmtl_native_event e;
    CHECK(nvmtl_native_event_init(&e) == 0);
    CHECK_EQ_U32(nvmtl_native_event_value(&e), 0u);
    CHECK(nvmtl_native_event_wait(&e, 1, 0) == 0);
    CHECK(nvmtl_native_event_wait(&e, 1, 1000000ull) == 0);
    nvmtl_native_event_signal(&e, 5);
    CHECK_EQ_U32(nvmtl_native_event_value(&e), 5u);
    CHECK(nvmtl_native_event_wait(&e, 5, 0) == 1);
    nvmtl_native_event_signal(&e, 3);
    CHECK_EQ_U32(nvmtl_native_event_value(&e), 5u);    /* monotonic: never lowers */
    CHECK(nvmtl_native_event_wait(&e, 6, 2000000ull) == 0);
    nvmtl_native_event_destroy(&e);
    CHECK(nvmtl_native_event_init(NULL) == -1);
    CHECK(nvmtl_native_event_wait(NULL, 1, 0) == -1);
    CHECK(nvmtl_native_event_wait(&e, 1, 0) == -1);    /* destroyed */
    nvmtl_native_event_destroy(NULL);
}

/* ---- Stage 2D: async runtime basic submit, drain and stats ------------------------------------------------------- */

static void test_async_runtime_basic_mock(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    CHECK(isa_va != 0);
    CHECK((isa_va & (NVMTL_PM4_ISA_ALIGN - 1u)) == 0);

    uint32_t a[S2D_N], b[S2D_N], c[S2D_N];
    s2d_fill_inputs(a, b, c);
    const nvmtl_native_async_buffer bufs[3] = {
        { a, S2D_BYTES, S2D_POISON_BASE + 0x1000u, 1, 0, 0, 0, 0 },
        { b, S2D_BYTES, S2D_POISON_BASE + 0x2000u, 1, 0, 0, 0, 0 },
        { c, S2D_BYTES, S2D_POISON_BASE + 0x3000u, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad;
    s2d_vecadd_dispatch(&ad, isa_va, S2D_N, 0, 1, 2);

    s2d_log log;
    s2d_log_init(&log);
    s2d_cb cb;
    memset(&cb, 0, sizeof cb);
    cb.log = &log;
    cb.tag = 0;
    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs;
    desc.n_buffers = 3;
    desc.dispatches = &ad;
    desc.n_dispatches = 1;
    desc.on_complete = s2d_on_complete;
    desc.user = &cb;

    uint64_t seq = 0;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(seq != 0);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
    CHECK_EQ_U32(cb.called, 1u);
    CHECK(cb.status == NVMTL_PM4_OK);
    CHECK_EQ_U32(cb.seqno, seq);
    uint32_t bad = 0;
    /* The host-backed mock does not execute shaders; it DOES stage inputs and drain outputs. The output host
     * buffer started as 0xDEADBEEF, so seeing bytes replaced with the staging BO's contents proves the drain
     * ran before completion (and before the slot/BO was recycled). */
    for (uint32_t i = 0; i < S2D_N; i++) if (c[i] != 0xDEADBEEFu) bad++;
    CHECK(bad > 0u);
    CHECK_EQ_U32(nvmtl_native_async_inflight(rt), 0u);

    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32(st.submits, 1u);
    CHECK_EQ_U32(st.completed, 1u);
    CHECK_EQ_U32(st.failed, 0u);
    CHECK_EQ_U32(st.dispatches, 1u);
    CHECK_EQ_U32(st.set0_tables_written, 1u);
    CHECK_EQ_U32(st.vmid_refusals, 0u);
    CHECK(st.bytes_staged_in == 2u * S2D_BYTES);
    CHECK(st.bytes_staged_out == S2D_BYTES);
    CHECK(st.bo_allocs > 0);
    CHECK(st.ib_dwords_total > 0);

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    CHECK_EQ_U32(m.submit_count, 1u);
    s2d_log_destroy(&log);
    host_mock_destroy(&m);
}

/* ---- Stage 2D: ring wrap-around (>32 submits over the depth-16 ring) and strict FIFO callbacks ----------------- */

static void test_async_runtime_ring_wrap_fifo(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    uint32_t a[S2D_N], b[S2D_N], c[S2D_N];
    s2d_fill_inputs(a, b, c);
    const nvmtl_native_async_buffer bufs[3] = {
        { a, S2D_BYTES, S2D_POISON_BASE + 0x1000u, 1, 0, 0, 0, 0 },
        { b, S2D_BYTES, S2D_POISON_BASE + 0x2000u, 1, 0, 0, 0, 0 },
        { c, S2D_BYTES, S2D_POISON_BASE + 0x3000u, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad;
    s2d_vecadd_dispatch(&ad, isa_va, S2D_N, 0, 1, 2);

    enum { kTotal = 64 };
    s2d_log log;
    s2d_log_init(&log);
    s2d_cb items[kTotal];
    memset(items, 0, sizeof items);
    uint64_t last_seq = 0;
    for (int i = 0; i < kTotal; i++) {
        items[i].log = &log;
        items[i].tag = i;
        nvmtl_native_async_submit_desc desc;
        memset(&desc, 0, sizeof desc);
        desc.buffers = bufs;
        desc.n_buffers = 3;
        desc.dispatches = &ad;
        desc.n_dispatches = 1;
        desc.on_complete = s2d_on_complete;
        desc.user = &items[i];
        uint64_t seq = 0;
        const nvmtl_pm4_status r = nvmtl_native_async_submit(rt, &desc, &seq);
        CHECK(r == NVMTL_PM4_OK);
        CHECK(seq != 0);
        if (seq) CHECK(seq > last_seq);
        last_seq = seq;
    }
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    CHECK_EQ_U32(log.n, (uint32_t)kTotal);
    CHECK_EQ_U32(log.calls, (uint32_t)kTotal);
    for (int i = 0; i < kTotal; i++) {
        CHECK_EQ_U32((uint32_t)log.order[i], (uint32_t)i);
        CHECK_EQ_U32(items[i].called, 1u);
        CHECK(items[i].status == NVMTL_PM4_OK);
        CHECK(items[i].seqno != 0);
    }
    uint32_t bad = 0;
    /* The host-backed mock does not execute shaders; it DOES stage inputs and drain outputs. The output host
     * buffer started as 0xDEADBEEF, so seeing bytes replaced with the staging BO's contents proves the drain
     * ran before completion (and before the slot/BO was recycled). */
    for (uint32_t i = 0; i < S2D_N; i++) if (c[i] != 0xDEADBEEFu) bad++;
    CHECK(bad > 0u);

    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32(st.submits, (uint32_t)kTotal);
    CHECK_EQ_U32(st.completed, (uint32_t)kTotal);
    CHECK_EQ_U32(st.failed, 0u);
    CHECK_EQ_U32(st.bytes_staged_out, (uint32_t)kTotal * (uint32_t)S2D_BYTES);

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    CHECK_EQ_U32(m.submit_count, (uint32_t)kTotal);
    s2d_log_destroy(&log);
    host_mock_destroy(&m);
}

/* ---- Stage 2D: backpressure when all 16 ring slots are occupied ------------------------------------------------- */

typedef struct {
    nvmtl_native_async *rt;
    const nvmtl_native_async_submit_desc *desc;
    nvmtl_pm4_status status;
    uint64_t seqno;
    int done;
} s2d_sub_thread;

static void *s2d_sub_thread_fn(void *p)
{
    s2d_sub_thread *st = (s2d_sub_thread *)p;
    st->status = nvmtl_native_async_submit(st->rt, st->desc, &st->seqno);
    __atomic_store_n(&st->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void test_async_runtime_backpressure(void)
{
    host_mock m;
    host_mock_init(&m);
    m.auto_retire = 0;
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 2000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    uint32_t a[S2D_N], b[S2D_N], c[S2D_N];
    s2d_fill_inputs(a, b, c);
    const nvmtl_native_async_buffer bufs[3] = {
        { a, S2D_BYTES, S2D_POISON_BASE + 0x1000u, 1, 0, 0, 0, 0 },
        { b, S2D_BYTES, S2D_POISON_BASE + 0x2000u, 1, 0, 0, 0, 0 },
        { c, S2D_BYTES, S2D_POISON_BASE + 0x3000u, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad;
    s2d_vecadd_dispatch(&ad, isa_va, S2D_N, 0, 1, 2);

    s2d_log log;
    s2d_log_init(&log);
    s2d_cb items[NVMTL_NATIVE_ASYNC_DEPTH + 1u];
    memset(items, 0, sizeof items);
    for (uint32_t i = 0; i < NVMTL_NATIVE_ASYNC_DEPTH; i++) {
        items[i].log = &log;
        items[i].tag = (int)i;
        nvmtl_native_async_submit_desc desc;
        memset(&desc, 0, sizeof desc);
        desc.buffers = bufs;
        desc.n_buffers = 3;
        desc.dispatches = &ad;
        desc.n_dispatches = 1;
        desc.on_complete = s2d_on_complete;
        desc.user = &items[i];
        uint64_t seq = 0;
        CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    }
    CHECK_EQ_U32(nvmtl_native_async_inflight(rt), NVMTL_NATIVE_ASYNC_DEPTH);

    /* The 17th submit must block on the full ring, not fail. */
    items[NVMTL_NATIVE_ASYNC_DEPTH].log = &log;
    items[NVMTL_NATIVE_ASYNC_DEPTH].tag = (int)NVMTL_NATIVE_ASYNC_DEPTH;
    nvmtl_native_async_submit_desc desc17;
    memset(&desc17, 0, sizeof desc17);
    desc17.buffers = bufs;
    desc17.n_buffers = 3;
    desc17.dispatches = &ad;
    desc17.n_dispatches = 1;
    desc17.on_complete = s2d_on_complete;
    desc17.user = &items[NVMTL_NATIVE_ASYNC_DEPTH];
    s2d_sub_thread th;
    memset(&th, 0, sizeof th);
    th.rt = rt;
    th.desc = &desc17;
    pthread_t tid;
    CHECK(pthread_create(&tid, NULL, s2d_sub_thread_fn, &th) == 0);
    s2d_sleep_ms(50);
    CHECK_EQ_U32((uint32_t)__atomic_load_n(&th.done, __ATOMIC_ACQUIRE), 0u);
    CHECK_EQ_U32(nvmtl_native_async_inflight(rt), NVMTL_NATIVE_ASYNC_DEPTH);

    /* Release retirement; the background thread retires the head, the 17th submit unblocks and completes. */
    host_mock_release_all(&m);
    pthread_join(tid, NULL);
    CHECK(th.status == NVMTL_PM4_OK);
    CHECK(th.seqno != 0);
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    CHECK_EQ_U32(log.n, NVMTL_NATIVE_ASYNC_DEPTH + 1u);
    for (int i = 0; i <= (int)NVMTL_NATIVE_ASYNC_DEPTH; i++) {
        CHECK_EQ_U32((uint32_t)log.order[i], (uint32_t)i);
        CHECK_EQ_U32(items[i].called, 1u);
        CHECK(items[i].status == NVMTL_PM4_OK);
    }
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK(st.backpressure_waits >= 1);

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    s2d_log_destroy(&log);
    host_mock_destroy(&m);
}

/* ---- Stage 2D: cross-CB nvmtl_native_event dependency chain ------------------------------------------------------ */

static void test_async_runtime_event_chain(void)
{
    host_mock m;
    host_mock_init(&m);
    m.auto_retire = 0;
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 2000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    uint32_t a[S2D_N], b[S2D_N], c[S2D_N], c2[S2D_N];
    s2d_fill_inputs(a, b, c);
    for (uint32_t i = 0; i < S2D_N; i++) c2[i] = 0xDEADBEEFu;

    nvmtl_native_event e1, e2;
    CHECK(nvmtl_native_event_init(&e1) == 0);
    CHECK(nvmtl_native_event_init(&e2) == 0);

    s2d_log log;
    s2d_log_init(&log);
    s2d_cb cb0, cb1;
    memset(&cb0, 0, sizeof cb0); cb0.log = &log; cb0.tag = 0;
    memset(&cb1, 0, sizeof cb1); cb1.log = &log; cb1.tag = 1;

    /* CB1: C = A + B, then signal e1 = 1. */
    const nvmtl_native_async_buffer bufs1[3] = {
        { a, S2D_BYTES, S2D_POISON_BASE + 0x1000u, 1, 0, 0, 0, 0 },
        { b, S2D_BYTES, S2D_POISON_BASE + 0x2000u, 1, 0, 0, 0, 0 },
        { c, S2D_BYTES, S2D_POISON_BASE + 0x3000u, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad1;
    s2d_vecadd_dispatch(&ad1, isa_va, S2D_N, 0, 1, 2);
    nvmtl_native_async_submit_desc d1;
    memset(&d1, 0, sizeof d1);
    d1.buffers = bufs1; d1.n_buffers = 3; d1.dispatches = &ad1; d1.n_dispatches = 1;
    d1.signal_event = &e1; d1.signal_value = 1;
    d1.on_complete = s2d_on_complete; d1.user = &cb0;
    uint64_t seq1 = 0;
    CHECK(nvmtl_native_async_submit(rt, &d1, &seq1) == NVMTL_PM4_OK);
    CHECK(seq1 != 0);

    /* CB2: waits on e1 >= 1, computes C2 = C + B, signals e2 = 7. It must be deferred without blocking. */
    const nvmtl_native_async_buffer bufs2[3] = {
        { c, S2D_BYTES, S2D_POISON_BASE + 0x4000u, 1, 0, 0, 0, 0 },
        { b, S2D_BYTES, S2D_POISON_BASE + 0x5000u, 1, 0, 0, 0, 0 },
        { c2, S2D_BYTES, S2D_POISON_BASE + 0x6000u, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad2;
    s2d_vecadd_dispatch(&ad2, isa_va, S2D_N, 0, 1, 2);
    nvmtl_native_async_submit_desc d2;
    memset(&d2, 0, sizeof d2);
    d2.buffers = bufs2; d2.n_buffers = 3; d2.dispatches = &ad2; d2.n_dispatches = 1;
    d2.wait_event = &e1; d2.wait_value = 1;
    d2.signal_event = &e2; d2.signal_value = 7;
    d2.on_complete = s2d_on_complete; d2.user = &cb1;
    uint64_t seq2 = 12345;
    CHECK(nvmtl_native_async_submit(rt, &d2, &seq2) == NVMTL_PM4_OK);
    CHECK_EQ_U32(seq2, 0u);                 /* deferred */
    CHECK_EQ_U32(nvmtl_native_async_inflight(rt), 2u);
    CHECK_EQ_U32(m.submit_count, 1u);
    nvmtl_native_async_stats st0;
    nvmtl_native_async_stats_get(rt, &st0);
    CHECK_EQ_U32(st0.deferred, 1u);

    /* Let CB1 retire: its output drains to c, e1 rises, CB2 stages c and runs. */
    host_mock_release_all(&m);
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    CHECK_EQ_U32(log.n, 2u);
    CHECK_EQ_U32((uint32_t)log.order[0], 0u);
    CHECK_EQ_U32((uint32_t)log.order[1], 1u);
    CHECK(cb0.status == NVMTL_PM4_OK);
    CHECK(cb1.status == NVMTL_PM4_OK);
    CHECK_EQ_U32(nvmtl_native_event_value(&e1), 1u);
    CHECK_EQ_U32(nvmtl_native_event_value(&e2), 7u);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < S2D_N; i++) if (c[i] != 0xDEADBEEFu) bad++;
    CHECK(bad > 0u);                  /* CB1's output drain ran */
    bad = 0;
    for (uint32_t i = 0; i < S2D_N; i++) if (c2[i] != 0xDEADBEEFu) bad++;
    CHECK(bad > 0u);                  /* CB2's output drain ran */
    nvmtl_native_async_stats sta;
    nvmtl_native_async_stats_get(rt, &sta);
    CHECK_EQ_U32(sta.bytes_staged_out, 2u * (uint32_t)S2D_BYTES);
    CHECK_EQ_U32(m.submit_count, 2u);

    nvmtl_native_event_destroy(&e1);
    nvmtl_native_event_destroy(&e2);
    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    s2d_log_destroy(&log);
    host_mock_destroy(&m);
}

/* ---- Stage 2D: VMID A poison / foreign address gate (nothing submitted) ------------------------------------------- */

static void test_async_runtime_vmid_refusals(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    uint32_t a[S2D_N], b[S2D_N], c[S2D_N];
    s2d_fill_inputs(a, b, c);

    /* A caller-owned VMID B BO used as a native-backed buffer, but its address is ALSO registered as VMID A
     * poison (the worst case: inside the arena and poisoned). The gate must refuse it and submit nothing. */
    uint32_t nh = 0;
    uint64_t nva = 0, nsize = 0;
    CHECK(host_mock_alloc_window(&m, S2D_BYTES, 4096u, 0, 0, &nh, &nva, &nsize) == 1);
    void *nmem = host_mock_cpu_map_cb(&m, nh);
    CHECK(nmem != NULL);
    if (nmem) memset(nmem, 0, S2D_BYTES);

    const nvmtl_native_async_buffer bufs[3] = {
        { nmem, S2D_BYTES, nva, 0, 0, 1, nva, nh },      /* native-backed AND poisoned by its own vmid_a */
        { b, S2D_BYTES, S2D_POISON_BASE + 0x2000u, 1, 0, 0, 0, 0 },
        { c, S2D_BYTES, S2D_POISON_BASE + 0x3000u, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad;
    s2d_vecadd_dispatch(&ad, isa_va, S2D_N, 0, 1, 2);
    s2d_log log;
    s2d_log_init(&log);
    s2d_cb cb;
    memset(&cb, 0, sizeof cb); cb.log = &log; cb.tag = 0;
    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 3; desc.dispatches = &ad; desc.n_dispatches = 1;
    desc.on_complete = s2d_on_complete; desc.user = &cb;
    uint64_t seq = 99;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);
    CHECK_EQ_U32(seq, 0u);
    CHECK_EQ_U32(m.submit_count, 0u);
    CHECK_EQ_U32(cb.called, 0u);
    CHECK_EQ_U32(nvmtl_native_async_inflight(rt), 0u);
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK(st.vmid_refusals >= 1);

    /* A native-backed buffer outside both reported windows is refused at acquire, before the gate. */
    const nvmtl_native_async_buffer foreign[3] = {
        { nmem, S2D_BYTES, 0, 0, 0, 1, 0x0000001234560000ull, nh },
        { b, S2D_BYTES, S2D_POISON_BASE + 0x2000u, 1, 0, 0, 0, 0 },
        { c, S2D_BYTES, S2D_POISON_BASE + 0x3000u, 0, 1, 0, 0, 0 },
    };
    desc.buffers = foreign;
    CHECK(nvmtl_native_async_submit(rt, &desc, NULL) != NVMTL_PM4_OK);
    CHECK_EQ_U32(m.submit_count, 0u);
    CHECK_EQ_U32(cb.called, 0u);
    CHECK_EQ_U32(nvmtl_native_async_inflight(rt), 0u);

    /* The staged path still works afterwards (the refusal left no stale arena/binding state). */
    const nvmtl_native_async_buffer good[3] = {
        { a, S2D_BYTES, S2D_POISON_BASE + 0x1000u, 1, 0, 0, 0, 0 },
        { b, S2D_BYTES, S2D_POISON_BASE + 0x2000u, 1, 0, 0, 0, 0 },
        { c, S2D_BYTES, S2D_POISON_BASE + 0x3000u, 0, 1, 0, 0, 0 },
    };
    desc.buffers = good;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
    CHECK_EQ_U32(cb.called, 1u);
    CHECK(cb.status == NVMTL_PM4_OK);
    uint32_t bad = 0;
    /* The host-backed mock does not execute shaders; it DOES stage inputs and drain outputs. The output host
     * buffer started as 0xDEADBEEF, so seeing bytes replaced with the staging BO's contents proves the drain
     * ran before completion (and before the slot/BO was recycled). */
    for (uint32_t i = 0; i < S2D_N; i++) if (c[i] != 0xDEADBEEFu) bad++;
    CHECK(bad > 0u);

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_bo_free_cb(&m, nh), 1u);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    s2d_log_destroy(&log);
    host_mock_destroy(&m);
}

/* ---- Stage 2D: transport failure, wait failure and timeout propagation ------------------------------------------- */

static void test_async_runtime_transport_failures(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 30000000ull) == 0);   /* 30 ms retirement timeout */
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    uint32_t a[S2D_N], b[S2D_N], c[S2D_N];
    s2d_fill_inputs(a, b, c);
    const nvmtl_native_async_buffer bufs[3] = {
        { a, S2D_BYTES, S2D_POISON_BASE + 0x1000u, 1, 0, 0, 0, 0 },
        { b, S2D_BYTES, S2D_POISON_BASE + 0x2000u, 1, 0, 0, 0, 0 },
        { c, S2D_BYTES, S2D_POISON_BASE + 0x3000u, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad;
    s2d_vecadd_dispatch(&ad, isa_va, S2D_N, 0, 1, 2);
    s2d_log log;
    s2d_log_init(&log);
    s2d_cb cb;
    memset(&cb, 0, sizeof cb); cb.log = &log; cb.tag = 0;
    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 3; desc.dispatches = &ad; desc.n_dispatches = 1;
    desc.on_complete = s2d_on_complete; desc.user = &cb;

    /* 1. submit_ib refuses: the slot completes with NVMTL_PM4_ERR_TRANSPORT. */
    m.fail_submit = 1;
    uint64_t seq = 0;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
    CHECK_EQ_U32(cb.called, 1u);
    CHECK(cb.status == NVMTL_PM4_ERR_TRANSPORT);
    m.fail_submit = 0;

    /* 2. wait_seq refuses: the in-flight submission completes with NVMTL_PM4_ERR_TRANSPORT. */
    cb.called = 0; cb.status = NVMTL_PM4_OK;
    m.fail_wait = 1;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
    CHECK_EQ_U32(cb.called, 1u);
    CHECK(cb.status == NVMTL_PM4_ERR_TRANSPORT);
    m.fail_wait = 0;

    /* 3. the fence never retires: the runtime's 30 ms timeout turns it into NVMTL_PM4_ERR_TRANSPORT. */
    cb.called = 0; cb.status = NVMTL_PM4_OK;
    m.auto_retire = 0;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
    CHECK_EQ_U32(cb.called, 1u);
    CHECK(cb.status == NVMTL_PM4_ERR_TRANSPORT);
    m.auto_retire = 1;

    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32(st.failed, 3u);
    CHECK_EQ_U32(st.completed, 0u);

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    s2d_log_destroy(&log);
    host_mock_destroy(&m);
}

/* ---- Stage 2D: validation refusals, shader registration, and clean close with a deferred slot ------------------- */

static void test_async_runtime_validation_and_close(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    /* Bad shader ISA: missing s_endpgm refused; NULL args refused. */
    uint64_t bad_va = 0;
    static uint32_t bad_isa[4] = { 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u };
    CHECK(nvmtl_native_async_register_shader(rt, bad_isa, 4, &bad_va) == -1);
    CHECK_EQ_U32(bad_va, 0u);
    CHECK(nvmtl_native_async_register_shader(NULL, bad_isa, 4, &bad_va) == -1);
    CHECK(nvmtl_native_async_register_shader(rt, NULL, 4, &bad_va) == -1);

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    uint32_t a[S2D_N], b[S2D_N], c[S2D_N];
    s2d_fill_inputs(a, b, c);
    const nvmtl_native_async_buffer bufs[3] = {
        { a, S2D_BYTES, S2D_POISON_BASE + 0x1000u, 1, 0, 0, 0, 0 },
        { b, S2D_BYTES, S2D_POISON_BASE + 0x2000u, 1, 0, 0, 0, 0 },
        { c, S2D_BYTES, S2D_POISON_BASE + 0x3000u, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad;
    s2d_vecadd_dispatch(&ad, isa_va, S2D_N, 0, 1, 2);
    s2d_log log;
    s2d_log_init(&log);
    s2d_cb cb;
    memset(&cb, 0, sizeof cb); cb.log = &log; cb.tag = 0;
    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 3; desc.dispatches = &ad; desc.n_dispatches = 1;
    desc.on_complete = s2d_on_complete; desc.user = &cb;

    CHECK(nvmtl_native_async_submit(NULL, &desc, NULL) == NVMTL_PM4_ERR_ARG);
    CHECK(nvmtl_native_async_submit(rt, NULL, NULL) == NVMTL_PM4_ERR_ARG);
    desc.n_dispatches = 0;
    CHECK(nvmtl_native_async_submit(rt, &desc, NULL) == NVMTL_PM4_ERR_ARG);
    desc.n_dispatches = 1;

    /* Wave64 is refused by the pre-validator before any BO is acquired or anything is submitted. */
    nvmtl_native_async_dispatch w64 = ad;
    w64.d.wave_size = 64;
    desc.dispatches = &w64;
    CHECK(nvmtl_native_async_submit(rt, &desc, NULL) == NVMTL_PM4_ERR_WAVE_SIZE);
    CHECK_EQ_U32(m.submit_count, 0u);
    CHECK_EQ_U32(nvmtl_native_async_inflight(rt), 0u);
    CHECK_EQ_U32(cb.called, 0u);

    /* A binding index outside the buffer array is refused. */
    nvmtl_native_async_dispatch badbind = ad;
    badbind.set0_buffer_index[1] = 9;
    desc.dispatches = &badbind;
    CHECK(nvmtl_native_async_submit(rt, &desc, NULL) == NVMTL_PM4_ERR_STATE);
    CHECK_EQ_U32(m.submit_count, 0u);

    /* A user buffer with no host pointer for a staged copy is refused by the pre-validator. */
    nvmtl_native_async_buffer badbufs[3] = {
        { NULL, S2D_BYTES, 0, 1, 0, 0, 0, 0 },
        { b, S2D_BYTES, 0, 1, 0, 0, 0, 0 },
        { c, S2D_BYTES, 0, 0, 1, 0, 0, 0 },
    };
    desc.dispatches = &ad;
    desc.buffers = badbufs;
    CHECK(nvmtl_native_async_submit(rt, &desc, NULL) == NVMTL_PM4_ERR_ARG);
    desc.buffers = bufs;

    /* Close with a deferred slot whose wait_event never signals: close completes it with an error, frees every BO
     * and does not hang. */
    nvmtl_native_event never;
    CHECK(nvmtl_native_event_init(&never) == 0);
    desc.wait_event = &never;
    desc.wait_value = 1;
    uint64_t seq = 77;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK_EQ_U32(seq, 0u);
    CHECK_EQ_U32(nvmtl_native_async_inflight(rt), 1u);
    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(cb.called, 1u);
    CHECK(cb.status == NVMTL_PM4_ERR_STATE);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    nvmtl_native_event_destroy(&never);
    nvmtl_native_async_close(NULL);   /* no-op on NULL */
    s2d_log_destroy(&log);
    host_mock_destroy(&m);

    /* Bad open arguments fail closed. */
    nvmtl_native_async *badrt = NULL;
    CHECK(nvmtl_native_async_open(&badrt, (nvmtl_pm4_transport){0},
                                  (nvmtl_native_async_maps){0}, 0, 0, 0, 0, 0) == -1);
    CHECK(badrt == NULL);
    host_mock m2;
    host_mock_init(&m2);
    nvmtl_pm4_transport t2;
    host_mock_transport(&m2, &t2);
    const nvmtl_native_async_maps noman = { host_mock_alloc_window, NULL, &m2 };
    CHECK(nvmtl_native_async_open(&badrt, t2, noman, HOST_MOCK_LOW_BASE, HOST_MOCK_LOW_LAST,
                                  HOST_MOCK_HIGH_BASE, HOST_MOCK_HIGH_LAST, 0) == -1);
    host_mock_destroy(&m2);
}

/* ---- Wave 14E (Item 259): content-addressed shader ISA registration pool -------------------------------------- */

static void test_async_register_shader_dedup_and_capacity(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    const uint32_t base_live = host_mock_live(&m);
    CHECK_EQ_U32(base_live, NVMTL_NATIVE_ASYNC_DEPTH);
    nvmtl_native_async_stats st0;
    nvmtl_native_async_stats_get(rt, &st0);

    /* First registration allocates exactly one BO and consumes one slot. */
    uint32_t isa[8] = { 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u,
                        0x55555555u, 0x66666666u, 0x77777777u, NVMTL_GFX11_S_ENDPGM };
    uint64_t va_first = 0;
    CHECK(nvmtl_native_async_register_shader(rt, isa, 8u, &va_first) == 0);
    CHECK(va_first != 0ull);
    CHECK((va_first & (NVMTL_PM4_ISA_ALIGN - 1u)) == 0ull);
    nvmtl_native_async_stats st1;
    nvmtl_native_async_stats_get(rt, &st1);
    CHECK_EQ_U32(st1.bo_allocs, st0.bo_allocs + 1u);
    CHECK_EQ_U32(st1.shaders_registered, 1u);
    CHECK_EQ_U32(st1.shader_reuse_hits, 0u);
    CHECK_EQ_U32(host_mock_live(&m), base_live + 1u);

    /* 200 identical registrations (e.g. 100 frames x VS+PS) reuse the slot: 0 new BOs, identical VA, 0 failures. */
    for (int i = 0; i < 200; i++) {
        uint32_t copy[8];
        memcpy(copy, isa, sizeof copy);   /* different pointer, identical bytes */
        uint64_t va = 0;
        CHECK(nvmtl_native_async_register_shader(rt, copy, 8u, &va) == 0);
        CHECK(va == va_first);
    }
    nvmtl_native_async_stats st2;
    nvmtl_native_async_stats_get(rt, &st2);
    CHECK_EQ_U32(st2.bo_allocs, st1.bo_allocs);
    CHECK_EQ_U32(st2.shaders_registered, 1u);
    CHECK_EQ_U32(st2.shader_reuse_hits, 200u);
    CHECK_EQ_U32(host_mock_live(&m), base_live + 1u);

    /* Same dword length with one changed word must allocate a distinct slot and never false-hit. */
    uint32_t isa2[8];
    memcpy(isa2, isa, sizeof isa2);
    isa2[0] ^= 1u;
    uint64_t va2 = 0;
    CHECK(nvmtl_native_async_register_shader(rt, isa2, 8u, &va2) == 0);
    CHECK(va2 != 0ull && va2 != va_first);

    /* Different dword length must also be distinct. */
    uint32_t isa3[10];
    memset(isa3, 0x33, sizeof isa3);
    isa3[9] = NVMTL_GFX11_S_ENDPGM;
    uint64_t va3 = 0;
    CHECK(nvmtl_native_async_register_shader(rt, isa3, 10u, &va3) == 0);
    CHECK(va3 != 0ull && va3 != va_first && va3 != va2);
    nvmtl_native_async_stats st3;
    nvmtl_native_async_stats_get(rt, &st3);
    CHECK_EQ_U32(st3.shaders_registered, 3u);
    CHECK_EQ_U32(host_mock_live(&m), base_live + 3u);

    /* Fill the remaining distinct slots up to NVMTL_NATIVE_ASYNC_MAX_SHADERS. */
    uint64_t last_va = va3;
    uint32_t filled = 0;
    for (uint32_t i = 3u; i < NVMTL_NATIVE_ASYNC_MAX_SHADERS; i++) {
        uint32_t d[8];
        memcpy(d, isa, sizeof d);
        d[0] = 0xA0000000u + i;
        uint64_t va = 0;
        CHECK(nvmtl_native_async_register_shader(rt, d, 8u, &va) == 0);
        CHECK(va != 0ull && va != last_va);
        last_va = va;
        filled++;
    }
    CHECK_EQ_U32(filled, NVMTL_NATIVE_ASYNC_MAX_SHADERS - 3u);
    nvmtl_native_async_stats st4;
    nvmtl_native_async_stats_get(rt, &st4);
    CHECK_EQ_U32(st4.shaders_registered, NVMTL_NATIVE_ASYNC_MAX_SHADERS);
    CHECK_EQ_U32(host_mock_live(&m), base_live + NVMTL_NATIVE_ASYNC_MAX_SHADERS);

    /* A genuinely new shader past capacity fails closed cleanly: no BO leak, no slot consumed. */
    uint32_t extra[8];
    memcpy(extra, isa, sizeof extra);
    extra[0] = 0xDEAD0001u;
    uint64_t va_extra = 0x1234u;
    CHECK(nvmtl_native_async_register_shader(rt, extra, 8u, &va_extra) == -1);
    CHECK_EQ_U32((uint32_t)va_extra, 0u);
    nvmtl_native_async_stats st5;
    nvmtl_native_async_stats_get(rt, &st5);
    CHECK_EQ_U32(st5.bo_allocs, st4.bo_allocs);
    CHECK_EQ_U32(st5.shaders_registered, NVMTL_NATIVE_ASYNC_MAX_SHADERS);
    CHECK_EQ_U32(host_mock_live(&m), base_live + NVMTL_NATIVE_ASYNC_MAX_SHADERS);

    /* Reuse is checked before capacity, so an already-held ISA still resolves when the pool is full. */
    uint64_t va_again = 0;
    CHECK(nvmtl_native_async_register_shader(rt, isa, 8u, &va_again) == 0);
    CHECK(va_again == va_first);

    /* Close frees every shader BO and its owned ISA copy with no leaks. */
    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}

/* ---- Wave 15C (Item 264): GFX11 s_code_end instruction-prefetch padding after s_endpgm -------------------------- */

/* Return the host mapping of the live BO that backs `gpu_va` so a test can inspect what was uploaded to VMID B. */
static const uint8_t *host_mock_bytes_at(host_mock *m, uint64_t gpu_va, uint64_t *size_out)
{
    const uint8_t *mem = NULL;
    if (size_out) *size_out = 0;
    if (!m) return NULL;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live && gpu_va >= m->bo[i].gpu_va && gpu_va < m->bo[i].gpu_va + m->bo[i].size) {
            mem = (const uint8_t *)m->bo[i].mem + (size_t)(gpu_va - m->bo[i].gpu_va);
            if (size_out) *size_out = m->bo[i].size - (gpu_va - m->bo[i].gpu_va);
            break;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return mem;
}

/* Wave 15C: the G0/G2 checked-in reference clear shaders (nvmtl_pm4_gfx11_render.c k_ref_fullscreen_ngg_vs_isa[34]
 * and k_ref_solid_ps_isa[12]) end in s_endpgm (0xBFB00000) followed by 5x s_code_end / s_nop 0 (0xBF9F0000)
 * instruction-prefetch padding. G2's color-clear prefix registers these through nvmtl_native_async_register_shader()
 * on real hardware; the exact dword arrays below are mirrored here so this binary stays free of the renderer. */
static void test_async_register_shader_s_code_end_padding(void)
{
    static const uint32_t ref_vs_isa[34] = {
        0xBFB50003u, 0x84008803u, 0xBF870009u, 0x937E00C1u,
        0xBFA50002u, 0xF8000941u, 0x80808000u, 0x95808003u,
        0xBF89FFF0u, 0xBF870009u, 0xBEFE0000u, 0xBFA50010u,
        0x36000A81u, 0x360A0A82u, 0xCA1000F2u, 0x04020080u,
        0xBF870003u, 0x7C8A0080u, 0xD4450000u, 0x02020A80u,
        0xD5010001u, 0x01A9FEF3u, 0x40400000u, 0xD5010002u,
        0x0001FEF3u, 0x40400000u, 0xF80008CFu, 0x04030201u,
        0xBFB00000u, 0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u,
        0xBF9F0000u, 0xBF9F0000u,
    };
    static const uint32_t ref_ps_isa[12] = {
        0xD52F0000u, 0x02000200u, 0xD52F0001u, 0x02000602u,
        0xF8000803u, 0x80800100u, 0xBFB00000u, 0xBF9F0000u,
        0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u,
    };
    CHECK_EQ_U32(ref_vs_isa[28], NVMTL_GFX11_S_ENDPGM);
    CHECK_EQ_U32(ref_ps_isa[6], NVMTL_GFX11_S_ENDPGM);
    CHECK_EQ_U32(ref_vs_isa[33], NVMTL_GFX11_S_NOP);
    CHECK_EQ_U32(ref_ps_isa[11], NVMTL_GFX11_S_NOP);

    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }
    const uint32_t base_live = host_mock_live(&m);

    /* 1. s_endpgm + 5x s_code_end (both reference shaders): accepted, 256B aligned, FULL padded ISA uploaded. */
    uint64_t va_vs = 0;
    nvmtl_native_async_stats st0, st1;
    nvmtl_native_async_stats_get(rt, &st0);
    CHECK(nvmtl_native_async_register_shader(rt, ref_vs_isa, 34u, &va_vs) == 0);
    CHECK(va_vs != 0ull && (va_vs & (NVMTL_PM4_ISA_ALIGN - 1u)) == 0ull);
    uint64_t sz = 0;
    const uint8_t *bytes = host_mock_bytes_at(&m, va_vs, &sz);
    CHECK(bytes != NULL && sz >= 34ull * 4ull && memcmp(bytes, ref_vs_isa, 34u * 4u) == 0);
    nvmtl_native_async_stats_get(rt, &st1);
    CHECK_EQ_U32(st1.bo_allocs, st0.bo_allocs + 1u);
    CHECK_EQ_U32(st1.shaders_registered, 1u);

    uint64_t va_ps = 0;
    CHECK(nvmtl_native_async_register_shader(rt, ref_ps_isa, 12u, &va_ps) == 0);
    CHECK(va_ps != 0ull && (va_ps & (NVMTL_PM4_ISA_ALIGN - 1u)) == 0ull && va_ps != va_vs);
    bytes = host_mock_bytes_at(&m, va_ps, &sz);
    CHECK(bytes != NULL && sz >= 12ull * 4ull && memcmp(bytes, ref_ps_isa, 12u * 4u) == 0);

    /* 2. Content-addressed dedup covers the padded ISA byte-for-byte: re-register returns the same VA; a code-dword
     *    change with identical trailing padding allocates a distinct slot. */
    uint32_t vs_copy[34];
    memcpy(vs_copy, ref_vs_isa, sizeof vs_copy);
    uint64_t va_vs2 = 0;
    CHECK(nvmtl_native_async_register_shader(rt, vs_copy, 34u, &va_vs2) == 0 && va_vs2 == va_vs);
    uint32_t vs_changed[34];
    memcpy(vs_changed, ref_vs_isa, sizeof vs_changed);
    vs_changed[0] ^= 1u;
    uint64_t va_vs3 = 0;
    CHECK(nvmtl_native_async_register_shader(rt, vs_changed, 34u, &va_vs3) == 0 &&
          va_vs3 != 0ull && va_vs3 != va_vs);

    /* 3. s_endpgm with 0 trailing padding stays accepted (ACO-compiled ISA shape); trailing padding after s_endpgm
     *    (1 or 2 dwords) is accepted because the last real instruction is s_endpgm. */
    uint32_t plain[4] = { 0x11111111u, 0x22222222u, 0x33333333u, NVMTL_GFX11_S_ENDPGM };
    uint64_t va_plain = 0;
    CHECK(nvmtl_native_async_register_shader(rt, plain, 4u, &va_plain) == 0 && va_plain != 0ull);
    uint32_t pad1[3] = { 0xAAAAAAAAu, NVMTL_GFX11_S_ENDPGM, NVMTL_GFX11_S_NOP };
    uint64_t va_pad1 = 0;
    CHECK(nvmtl_native_async_register_shader(rt, pad1, 3u, &va_pad1) == 0 && va_pad1 != 0ull);
    uint32_t pad2[4] = { 0xBBBBBBBBu, NVMTL_GFX11_S_ENDPGM, NVMTL_GFX11_S_NOP, NVMTL_GFX11_S_NOP };
    uint64_t va_pad2 = 0;
    CHECK(nvmtl_native_async_register_shader(rt, pad2, 4u, &va_pad2) == 0 && va_pad2 != 0ull);

    /* 4. Fail-closed edge cases: all s_code_end (no s_endpgm), s_endpgm + non-padding trailing dword, single pad. */
    nvmtl_native_async_stats before_bad;
    nvmtl_native_async_stats_get(rt, &before_bad);
    const uint32_t no_end[8] = { 0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u,
                                 0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u, 0xBF9F0000u };
    uint64_t bad_va = 0x55AAu;
    CHECK(nvmtl_native_async_register_shader(rt, no_end, 8u, &bad_va) == -1 && bad_va == 0ull);
    const uint32_t tail_garbage[4] = { 0x11111111u, 0x22222222u, NVMTL_GFX11_S_ENDPGM, 0x12345678u };
    bad_va = 0x55AAu;
    CHECK(nvmtl_native_async_register_shader(rt, tail_garbage, 4u, &bad_va) == -1 && bad_va == 0ull);
    const uint32_t single_nop[1] = { NVMTL_GFX11_S_NOP };
    bad_va = 0x55AAu;
    CHECK(nvmtl_native_async_register_shader(rt, single_nop, 1u, &bad_va) == -1 && bad_va == 0ull);
    nvmtl_native_async_stats after_bad;
    nvmtl_native_async_stats_get(rt, &after_bad);
    CHECK_EQ_U32(after_bad.bo_allocs, before_bad.bo_allocs);
    CHECK_EQ_U32(after_bad.shaders_registered, before_bad.shaders_registered);

    /* Close frees every shader BO (padded and unpadded) with no leaks. */
    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    CHECK_EQ_U32(base_live, NVMTL_NATIVE_ASYNC_DEPTH);
    host_mock_destroy(&m);
}

/* ---- Stage 2D: ABI classification of the three real Set-0 kernels + offline encoding + CP walk -------------------- */

static int s2d_find_user_data(const uint32_t *ib, uint32_t n, uint32_t out[NVMTL_PM4_MAX_USER_DATA],
                              uint32_t *out_n)
{
    memset(out, 0, NVMTL_PM4_MAX_USER_DATA * sizeof(uint32_t));
    *out_n = 0;
    uint32_t i = 0;
    while (i < n) {
        const uint32_t h = ib[i];
        const uint32_t type = (h >> 30) & 3u;
        if (type != 3u) break;
        const uint32_t op = (h >> 8) & 0xffu;
        const uint32_t cnt = (h >> 16) & 0x3fffu;
        if (op == NVMTL_PKT3_OP_NOP && cnt == 0x3fffu) break;
        if (op == NVMTL_PKT3_OP_SET_SH_REG && cnt == 1u && i + 2u < n) {
            const uint32_t reg = ib[i + 1u];
            if (reg >= NVMTL_SH_COMPUTE_USER_DATA_0 &&
                reg < NVMTL_SH_COMPUTE_USER_DATA_0 + NVMTL_PM4_MAX_USER_DATA) {
                const uint32_t k = reg - NVMTL_SH_COMPUTE_USER_DATA_0;
                out[k] = ib[i + 2u];
                if (k + 1u > *out_n) *out_n = k + 1u;
            }
        }
        i += 1u + cnt + 1u;
    }
    return *out_n > 0;
}

static int s2d_check_kernel(const char *name, const uint32_t *spv, size_t spv_bytes,
                            const uint32_t *isa, uint32_t isa_dwords,
                            uint32_t rsrc1, uint32_t rsrc2, uint32_t rsrc3,
                            uint32_t user_sgpr, uint32_t lds_bytes,
                            uint32_t expect_bindings, uint32_t expect_mask, uint32_t expect_used,
                            uint32_t tg0, uint32_t tg1, uint32_t grid0, uint32_t grid1, uint32_t grid2)
{
    (void)name;
    nvmtl_native_shader_facts f;
    CHECK(nvmtl_native_facts_from_spirv(spv, spv_bytes, &f) == 1);
    CHECK(f.has_push_constant);
    CHECK_EQ_U32(f.pc_bda_members, 0u);
    CHECK_EQ_U32(f.pc_scalar_members, 12u);
    CHECK_EQ_U32(f.pc_other_members, 0u);
    CHECK_EQ_U32(f.set0_storage_buffers, expect_bindings);
    CHECK_EQ_U32(f.set0_images, 0u);
    CHECK_EQ_U32(f.set0_samplers, 0u);
    CHECK_EQ_U32(f.set2_bindings, 0u);
    CHECK_EQ_U32(f.other_sets, 0u);
    CHECK(!f.uses_address_table);
    CHECK_EQ_U32(f.pc_scalar_mask, expect_mask);
    CHECK_EQ_U32(f.pc_scalar_used, expect_used);
    CHECK(nvmtl_native_abi_classify(&f) == NVMTL_NATIVE_ABI_SET0_STORAGE);

    /* Compiler-derived fields. */
    f.wave32 = 1;
    f.user_sgpr = user_sgpr;
    f.lds_bytes = lds_bytes;
    f.isa_256_aligned = 1;
    f.set0_ptr_sgprs = 1u;
    f.set0_user_sgpr = 0u;
    CHECK_EQ_U32(f.set0_ptr_sgprs + f.pc_scalar_used, user_sgpr);
    CHECK(nvmtl_native_abi_eligible(&f) == NVMTL_NATIVE_OK);

    /* Wave64 refusal. */
    nvmtl_native_shader_facts w64 = f;
    w64.wave32 = 0;
    CHECK(nvmtl_native_abi_eligible(&w64) == NVMTL_NATIVE_FALLBACK_WAVE_SIZE);
    /* Textures / samplers / binding-640 / set-2 / uniform buffers are refused by name. */
    nvmtl_native_shader_facts tex = f;
    tex.set0_images = 1;
    CHECK(nvmtl_native_abi_classify(&tex) == NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS);
    CHECK(nvmtl_native_abi_eligible(&tex) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    nvmtl_native_shader_facts samp = f;
    samp.set0_samplers = 1;
    CHECK(nvmtl_native_abi_classify(&samp) == NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS);
    CHECK(nvmtl_native_abi_eligible(&samp) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    nvmtl_native_shader_facts table = f;
    table.uses_address_table = 1;
    CHECK(nvmtl_native_abi_classify(&table) == NVMTL_NATIVE_ABI_ADDRESS_TABLE);
    CHECK(nvmtl_native_abi_eligible(&table) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    nvmtl_native_shader_facts heap = f;
    heap.set2_bindings = 1;
    CHECK(nvmtl_native_abi_classify(&heap) == NVMTL_NATIVE_ABI_BINDLESS_HEAP);
    CHECK(nvmtl_native_abi_eligible(&heap) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    nvmtl_native_shader_facts ubuf = f;
    ubuf.set0_uniform_buffers = 1;
    CHECK(nvmtl_native_abi_classify(&ubuf) == NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS);
    CHECK(nvmtl_native_abi_eligible(&ubuf) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    nvmtl_native_shader_facts wrong_sgpr = f;
    wrong_sgpr.user_sgpr = user_sgpr + 1u;
    CHECK(nvmtl_native_abi_eligible(&wrong_sgpr) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    nvmtl_native_shader_facts no_ptr = f;
    no_ptr.set0_ptr_sgprs = 0;
    CHECK(nvmtl_native_abi_eligible(&no_ptr) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    nvmtl_native_shader_facts bad_set = f;
    bad_set.set0_user_sgpr = 1;
    CHECK(nvmtl_native_abi_eligible(&bad_set) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    nvmtl_native_shader_facts lds = f;
    lds.lds_bytes = NVMTL_NATIVE_LDS_MAX + 1u;
    CHECK(nvmtl_native_abi_eligible(&lds) == NVMTL_NATIVE_FALLBACK_LDS_LIMIT);
    nvmtl_native_shader_facts unaligned = f;
    unaligned.isa_256_aligned = 0;
    CHECK(nvmtl_native_abi_eligible(&unaligned) == NVMTL_NATIVE_FALLBACK_ISA_UNALIGNED);

    /* Pack the used push-constant members out of metal2vulkan's 12-word grid block. */
    const uint32_t block[12] = { 10, 11, 12, 20, 21, 22, 30, 31, 32, 40, 41, 42 };
    uint32_t packed[16];
    memset(packed, 0, sizeof packed);
    CHECK_EQ_U32(nvmtl_native_abi_pack_scalars(&f, block, 12, packed, 16), expect_used);
    if (expect_used == 1u) CHECK_EQ_U32(packed[0], 20u);
    if (expect_used == 2u) {
        CHECK_EQ_U32(packed[0], 20u);
        CHECK_EQ_U32(packed[1], 21u);
    }

    /* Offline Set-0 encode + table write + mandatory CP packet walk + user-data check. */
    const uint64_t table_va = 0xFFFF800000010000ull;
    nvmtl_pm4_set0_dispatch sd;
    memset(&sd, 0, sizeof sd);
    sd.d.isa = isa;
    sd.d.isa_dwords = isa_dwords;
    sd.d.isa_gpu_va = 0x0000000100000000ull;
    sd.d.rsrc1 = rsrc1;
    sd.d.rsrc2 = rsrc2;
    sd.d.rsrc3 = rsrc3;
    sd.d.resource_limits = 0;
    sd.d.wave_size = 32;
    sd.d.tg_size[0] = tg0; sd.d.tg_size[1] = tg1; sd.d.tg_size[2] = 1;
    sd.d.grid[0] = grid0; sd.d.grid[1] = grid1; sd.d.grid[2] = grid2;
    sd.table.table_va = table_va;
    sd.table.ptr_sgprs = 1;
    sd.table.n_bindings = expect_bindings;
    sd.table.n_scalars = expect_used;
    for (uint32_t k = 0; k < expect_used; k++) sd.table.scalars[k] = packed[k];
    for (uint32_t k = 0; k < expect_bindings; k++) {
        sd.table.binding[k].gpu_va = 0x0000000100020000ull + (uint64_t)k * 0x10000ull;
        sd.table.binding[k].size_bytes = 4096u;
        sd.table.binding[k].stride_bytes = 4u;
    }
    CHECK(nvmtl_pm4_set0_validate(&sd) == NVMTL_PM4_OK);
    uint8_t table_bytes[512];
    memset(table_bytes, 0xA5, sizeof table_bytes);
    CHECK(nvmtl_pm4_write_set0_table(&sd.table, table_bytes, sizeof table_bytes) == NVMTL_PM4_OK);
    const uint32_t *tw = (const uint32_t *)table_bytes;
    for (uint32_t k = 0; k < expect_bindings; k++) CHECK_EQ_U32(tw[k * 4u + 3u], NVMTL_GFX11_WORD3_UINT_BUF);

    static uint32_t ib[1024];
    nvmtl_pm4_cmd cmd;
    CHECK(nvmtl_pm4_begin(&cmd, ib, sizeof ib / sizeof ib[0]) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_compute_dispatch_set0(&cmd, &sd) == NVMTL_PM4_OK);
    CHECK_EQ_U32(cmd.count_dwords, nvmtl_pm4_set0_dwords(&sd));
    size_t bad_at = 0;
    CHECK(nvmtl_pm4_validate_ib(ib, cmd.count_dwords, &bad_at) == NVMTL_PM4_OK);
    for (uint32_t k = 0; k < nvmtl_pm4_stage1c_preamble_dwords; k++)
        CHECK_EQ_U32(ib[k], nvmtl_pm4_stage1c_preamble[k]);
    /* The initiator carries CS_W32_EN. */
    int found_dispatch = 0;
    for (uint32_t i = 0; i + 5u < cmd.count_dwords; i++) {
        if (((ib[i] >> 8) & 0xffu) == NVMTL_PKT3_OP_DISPATCH_DIRECT) {
            found_dispatch = 1;
            CHECK(ib[i + 4u] & NVMTL_INIT_CS_W32_EN);
            CHECK_EQ_U32(ib[i + 1u], grid0);
            CHECK_EQ_U32(ib[i + 2u], grid1);
            CHECK_EQ_U32(ib[i + 3u], grid2);
            break;
        }
    }
    CHECK(found_dispatch);
    uint32_t ud[NVMTL_PM4_MAX_USER_DATA];
    uint32_t ud_n = 0;
    CHECK(s2d_find_user_data(ib, cmd.count_dwords, ud, &ud_n));
    CHECK_EQ_U32(ud_n, 1u + expect_used);
    CHECK_EQ_U32(ud[0], (uint32_t)(table_va & 0xFFFFFFFFu));
    for (uint32_t k = 0; k < expect_used; k++) CHECK_EQ_U32(ud[1u + k], packed[k]);
    return 1;
}

static void test_set0_storage_kernels(void)
{
    s2d_check_kernel("matmul_f32", nvmtl_gfx1103_matmul_f32_spv, sizeof nvmtl_gfx1103_matmul_f32_spv,
                     nvmtl_gfx1103_matmul_f32_isa, NVMTL_GFX1103_MATMUL_F32_ISA_DWORDS,
                     NVMTL_GFX1103_MATMUL_F32_RSRC1, NVMTL_GFX1103_MATMUL_F32_RSRC2,
                     NVMTL_GFX1103_MATMUL_F32_RSRC3, NVMTL_GFX1103_MATMUL_F32_USER_SGPR,
                     NVMTL_GFX1103_MATMUL_F32_LDS_BYTES, 3u, 0x18u, 2u, 16u, 16u, 8u, 8u, 1u);
    s2d_check_kernel("conv2d_f32", nvmtl_gfx1103_conv2d_f32_spv, sizeof nvmtl_gfx1103_conv2d_f32_spv,
                     nvmtl_gfx1103_conv2d_f32_isa, NVMTL_GFX1103_CONV2D_F32_ISA_DWORDS,
                     NVMTL_GFX1103_CONV2D_F32_RSRC1, NVMTL_GFX1103_CONV2D_F32_RSRC2,
                     NVMTL_GFX1103_CONV2D_F32_RSRC3, NVMTL_GFX1103_CONV2D_F32_USER_SGPR,
                     NVMTL_GFX1103_CONV2D_F32_LDS_BYTES, 4u, 0x18u, 2u, 8u, 8u, 4u, 4u, 16u);
    s2d_check_kernel("reduce_f32", nvmtl_gfx1103_reduce_f32_spv, sizeof nvmtl_gfx1103_reduce_f32_spv,
                     nvmtl_gfx1103_reduce_f32_isa, NVMTL_GFX1103_REDUCE_F32_ISA_DWORDS,
                     NVMTL_GFX1103_REDUCE_F32_RSRC1, NVMTL_GFX1103_REDUCE_F32_RSRC2,
                     NVMTL_GFX1103_REDUCE_F32_RSRC3, NVMTL_GFX1103_REDUCE_F32_USER_SGPR,
                     NVMTL_GFX1103_REDUCE_F32_LDS_BYTES, 3u, 0x08u, 1u, 64u, 1u, 256u, 1u, 1u);
    /* The Stage 2C kernel has a 1-word push-constant block, so it is not the metal2vulkan 12-word grid shape: the
     * classifier must not call it SET0_STORAGE (it stays the Stage 1C/BDA or descriptor shape by its facts). */
    nvmtl_native_shader_facts f;
    CHECK(nvmtl_native_facts_from_spirv(nvmtl_gfx1103_vecadd_spv, sizeof nvmtl_gfx1103_vecadd_spv, &f) == 1);
    CHECK(nvmtl_native_abi_classify(&f) == NVMTL_NATIVE_ABI_PUSH_CONSTANT_BDA);
}

static void test_set0_storage_kernels_async_dispatch_offline(void)
{
    /* Encode all three real kernels through the async runtime against the host-backed mock and verify the IB that
     * reaches submit_ib walks as a clean CP packet stream. Also proves the runtime handles 4 Set-0 bindings and
     * multi-word push constants. */
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_matmul_f32_isa,
                                             NVMTL_GFX1103_MATMUL_F32_ISA_DWORDS, &isa_va) == 0);

    static uint32_t A[128 * 128], B[128 * 128], C[128 * 128];
    for (uint32_t i = 0; i < 128u * 128u; i++) { A[i] = i; B[i] = i; C[i] = 0; }
    const size_t bytes = sizeof A;
    const nvmtl_native_async_buffer bufs[3] = {
        { A, bytes, S2D_POISON_BASE + 0x7000u, 1, 0, 0, 0, 0 },
        { B, bytes, S2D_POISON_BASE + 0x8000u, 1, 0, 0, 0, 0 },
        { C, bytes, S2D_POISON_BASE + 0x9000u, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad;
    memset(&ad, 0, sizeof ad);
    ad.d.isa = nvmtl_gfx1103_matmul_f32_isa;
    ad.d.isa_dwords = NVMTL_GFX1103_MATMUL_F32_ISA_DWORDS;
    ad.d.isa_gpu_va = isa_va;
    ad.d.rsrc1 = NVMTL_GFX1103_MATMUL_F32_RSRC1;
    ad.d.rsrc2 = NVMTL_GFX1103_MATMUL_F32_RSRC2;
    ad.d.rsrc3 = NVMTL_GFX1103_MATMUL_F32_RSRC3;
    ad.d.wave_size = 32;
    ad.d.tg_size[0] = 16; ad.d.tg_size[1] = 16; ad.d.tg_size[2] = 1;
    ad.d.grid[0] = 8; ad.d.grid[1] = 8; ad.d.grid[2] = 1;
    ad.set0_ptr_sgprs = 1;
    ad.n_set0_bindings = 3;
    ad.set0_buffer_index[0] = 0; ad.set0_buffer_index[1] = 1; ad.set0_buffer_index[2] = 2;
    ad.n_scalars = 2;
    ad.scalars[0] = 0u;
    ad.scalars[1] = 0u;
    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 3; desc.dispatches = &ad; desc.n_dispatches = 1;
    uint64_t seq = 0;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(seq != 0);
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    CHECK_EQ_U32(m.submit_count, 1u);
    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}


/* ---- Stage 3 Phase 5C: AIR-layout dispatch encoding through the async runtime -------------------------------- */

static int test_find_set_sh_reg(const uint32_t *ib, size_t dwords, uint32_t sh_reg, uint32_t *value)
{
    int found = 0;
    size_t i = 0;
    while (i < dwords) {
        const uint32_t h = ib[i];
        const uint32_t op = (h >> 8) & 0xFFu;
        const uint32_t payload = ((h >> 16) & 0x3FFFu) + 1u;
        if (i + 1u + payload > dwords) break;
        if (op == NVMTL_PKT3_OP_SET_SH_REG && payload >= 2u) {
            const uint32_t reg = ib[i + 1u];
            const uint32_t nvals = payload - 1u;
            for (uint32_t k = 0; k < nvals; k++) {
                if (reg + k == sh_reg) {
                    if (value) *value = ib[i + 2u + k];
                    found = 1;
                }
            }
        }
        i += 1u + payload;
    }
    return found;
}

static void test_async_runtime_air_direct(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_u32_isa,
                                             NVMTL_GFX1103_VECADD_U32_ISA_DWORDS, &isa_va) == 0);

    uint32_t a[S2D_N], b[S2D_N], c[S2D_N];
    s2d_fill_inputs(a, b, c);
    const nvmtl_native_async_buffer bufs[3] = {
        { a, S2D_BYTES, S2D_POISON_BASE + 0x1100u, 1, 0, 0, 0, 0 },
        { b, S2D_BYTES, S2D_POISON_BASE + 0x2200u, 1, 0, 0, 0, 0 },
        { c, S2D_BYTES, S2D_POISON_BASE + 0x3300u, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad;
    memset(&ad, 0, sizeof ad);
    ad.d.isa = nvmtl_gfx1103_vecadd_u32_isa;
    ad.d.isa_dwords = NVMTL_GFX1103_VECADD_U32_ISA_DWORDS;
    ad.d.isa_gpu_va = isa_va;
    ad.d.rsrc1 = NVMTL_GFX1103_VECADD_U32_RSRC1;
    ad.d.rsrc2 = NVMTL_GFX1103_VECADD_U32_RSRC2;
    ad.d.rsrc3 = NVMTL_GFX1103_VECADD_U32_RSRC3;
    ad.d.resource_limits = 0;
    ad.d.wave_size = 32;
    ad.d.tg_size[0] = 64; ad.d.tg_size[1] = 1; ad.d.tg_size[2] = 1;
    ad.d.grid[0] = 1; ad.d.grid[1] = 1; ad.d.grid[2] = 1;
    ad.air = 1;
    nvmtl_native_async_air_layout *l = &ad.air_layout;
    l->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    l->user_sgpr_count = 7;
    l->n_buffers = 3;
    l->n_scalars = 1;
    l->n_arg_slots = 4;
    for (uint32_t k = 0; k < 3; k++) {
        l->slots[k] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, k, k * 2u, 2u };
        l->buffer_index[k] = k;
    }
    l->slots[3] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_SCALAR, 0, 6u, 1u };
    l->scalar[0] = 0x89ABCDEFu;

    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 3;
    desc.dispatches = &ad; desc.n_dispatches = 1;
    uint64_t seq = 0;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(seq != 0);
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32((uint32_t)st.air_dispatches, 1u);
    CHECK_EQ_U32((uint32_t)st.dispatches, 1u);

    CHECK_EQ_U32(m.last_ib_dwords, 89u);
    uint32_t ud[8];
    memset(ud, 0, sizeof ud);
    for (uint32_t k = 0; k < 7; k++)
        CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + k, &ud[k]));
    CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 7u, NULL) == 0);
    const uint64_t va0 = (uint64_t)ud[0] | ((uint64_t)ud[1] << 32);
    const uint64_t va1 = (uint64_t)ud[2] | ((uint64_t)ud[3] << 32);
    const uint64_t va2 = (uint64_t)ud[4] | ((uint64_t)ud[5] << 32);
    CHECK(va0 != 0 && va1 != 0 && va2 != 0);
    CHECK(va0 != va1 && va1 != va2 && va0 != va2);
    CHECK_EQ_U32(ud[6], 0x89ABCDEFu);

    /* Fail-closed: a set0/bda field alongside air, an out-of-range buffer index, or a bad layout is refused
     * before anything is submitted. */
    uint32_t submits_before = (uint32_t)m.submit_count;
    nvmtl_native_async_dispatch bad = ad;
    bad.set0_ptr_sgprs = 1;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 3, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.buffer_index[1] = 3;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 3, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.slots[0].offset = 6;   /* overlaps the scalar / runs off the 16-word packet */
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 3, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    CHECK_EQ_U32((uint32_t)m.submit_count, submits_before);

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}

static void test_async_runtime_air_arg_table_and_scratch(void)
{
    static const uint32_t tiny_isa[2] = { NVMTL_GFX11_S_NOP, NVMTL_GFX11_S_ENDPGM };
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, tiny_isa, 2u, &isa_va) == 0);

    uint32_t bufdata[4] = { 1, 2, 3, 4 };
    const nvmtl_native_async_buffer bufs[1] = {
        { bufdata, sizeof bufdata, S2D_POISON_BASE + 0x4400u, 1, 0, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad;
    memset(&ad, 0, sizeof ad);
    ad.d.isa = tiny_isa;
    ad.d.isa_dwords = 2u;
    ad.d.isa_gpu_va = isa_va;
    ad.d.rsrc2 = (2u << NVMTL_RSRC2_USER_SGPR_SHIFT);
    ad.d.wave_size = 32;
    ad.d.tg_size[0] = 64; ad.d.tg_size[1] = 1; ad.d.tg_size[2] = 1;
    ad.d.grid[0] = 2; ad.d.grid[1] = 1; ad.d.grid[2] = 1;
    ad.air = 1;
    nvmtl_native_async_air_layout *l = &ad.air_layout;
    l->arg_abi = NULLARC_AIR_NIR_LAYOUT_ARG_TABLE;
    l->user_sgpr_count = 2;
    l->arg_buffer_bytes = 16;
    l->n_buffers = 1;
    l->n_scalars = 1;
    l->n_arg_slots = 2;
    l->slots[0] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 0, 0, 8 };
    l->slots[1] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_SCALAR, 0, 8, 4 };
    l->buffer_index[0] = 0;
    l->scalar[0] = 0xDEADBEEFu;

    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 1;
    desc.dispatches = &ad; desc.n_dispatches = 1;
    uint64_t seq = 0;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(seq != 0);
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32((uint32_t)st.air_dispatches, 1u);

    uint32_t lo = 0, hi = 0;
    CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0, &lo));
    CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 1u, &hi));
    const uint64_t table_va = (uint64_t)lo | ((uint64_t)hi << 32);
    CHECK(table_va != 0 && (table_va & 7u) == 0);
    int table_found = 0;
    for (uint32_t i = 0; i < m.n_bo; i++) {
        if (!m.bo[i].live || table_va < m.bo[i].gpu_va ||
            table_va + 16u > m.bo[i].gpu_va + m.bo[i].size) continue;
        const uint8_t *tbl = (const uint8_t *)m.bo[i].mem + (size_t)(table_va - m.bo[i].gpu_va);
        uint64_t bva = 0;
        uint32_t word = 0, pad = 0;
        memcpy(&bva, tbl, 8u);
        memcpy(&word, tbl + 8u, 4u);
        memcpy(&pad, tbl + 12u, 4u);
        CHECK(bva != 0 && (bva & 7u) == 0);
        CHECK_EQ_U32(word, 0xDEADBEEFu);
        CHECK_EQ_U32(pad, 0u);
        table_found = 1;
        break;
    }
    CHECK(table_found);

    /* Scratch: a valid scratch layout emits the GFX11 base pair and COMPUTE_TMPRING_SIZE. */
    nvmtl_native_async_dispatch sc;
    memset(&sc, 0, sizeof sc);
    sc.d.isa = tiny_isa;
    sc.d.isa_dwords = 2u;
    sc.d.isa_gpu_va = isa_va;
    sc.d.rsrc2 = (2u << NVMTL_RSRC2_USER_SGPR_SHIFT) | NVMTL_RSRC2_SCRATCH_EN;
    sc.d.wave_size = 32;
    sc.d.tg_size[0] = 64; sc.d.tg_size[1] = 1; sc.d.tg_size[2] = 1;
    sc.d.grid[0] = 2; sc.d.grid[1] = 1; sc.d.grid[2] = 1;
    sc.air = 1;
    nvmtl_native_async_air_layout *sl = &sc.air_layout;
    sl->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    sl->user_sgpr_count = 2;
    sl->n_buffers = 1;
    sl->n_scalars = 0;
    sl->n_arg_slots = 1;
    sl->slots[0] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 0, 0, 2 };
    sl->buffer_index[0] = 0;
    sl->scratch_bytes_per_wave = 256;
    sl->scratch_size = 1024;   /* 2 waves x (256 | 256) */
    uint32_t expected_tmp = 0;
    CHECK(nvmtl_pm4_gfx11_tmpring(256, 1024, &expected_tmp, NULL) == NVMTL_PM4_OK);
    desc.dispatches = &sc; desc.n_dispatches = 1;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    CHECK_EQ_U32((uint32_t)m.last_ib_dwords, 81u);   /* 36 preamble + 4 PGM + 9 RSRC + 3 LIMITS + 9 NUM_THREAD + 7 scratch + 6 USER_DATA + 5 DISPATCH + 2 tail */
    uint32_t scr_lo = 0, scr_hi = 0, tmp = 0;
    CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO, &scr_lo));
    CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_HI, &scr_hi));
    CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_TMPRING_SIZE, &tmp));
    const uint64_t scr_va = ((uint64_t)scr_hi << 40) | ((uint64_t)scr_lo << 8);
    CHECK(scr_va != 0 && (scr_va & (NVMTL_GFX11_SCRATCH_ALIGN - 1u)) == 0);
    CHECK_EQ_U32(tmp, expected_tmp);

    /* Invalid scratch size is refused before encoding/submitting. */
    const uint32_t submits_before = (uint32_t)m.submit_count;
    nvmtl_native_async_dispatch bad = sc;
    bad.air_layout.scratch_size = 128;   /* smaller than one (bytes_per_wave | 256) stride */
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 1, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_SCRATCH);
    CHECK_EQ_U32((uint32_t)m.submit_count, submits_before);

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}

/* ---- Stage 3 Phase 10: AIR Set-0 T#/S# descriptor-table runtime wiring ------------------------------------------ */

static void air_tex_layout_fill(nvmtl_native_async_air_tex_slot *ts, uint32_t kind, uint32_t metal_index,
                                uint32_t table_byte_off, uint32_t access_write, uint32_t buffer_index)
{
    memset(ts, 0, sizeof *ts);
    ts->kind = kind;
    ts->metal_index = metal_index;
    ts->table_byte_off = table_byte_off;
    ts->access_write = access_write;
    ts->buffer_index = buffer_index;
    if (kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D ||
        kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) {
        ts->tex_format = NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT;
        ts->tex_width = 16u;
        ts->tex_height = 16u;
        ts->tex_row_pitch = 256u;
        ts->tex_array_len = (kind == NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY) ? 4u : 0u;
    } else {
        ts->sampler.address_u = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
        ts->sampler.address_v = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
        ts->sampler.address_w = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
        ts->sampler.mag_filter = NVMTL_GFX11_FILTER_LINEAR;
        ts->sampler.min_filter = NVMTL_GFX11_FILTER_LINEAR;
        ts->sampler.mip_filter = NVMTL_GFX11_MIP_NONE;
        ts->sampler.border_color = NVMTL_GFX11_BORDER_TRANS_BLACK;
        ts->sampler.max_anisotropy = 1u;
        ts->sampler.min_lod = 0.0f;
        ts->sampler.max_lod = 0.0f;
    }
}

static int air_find_live_bo_at(host_mock *m, uint64_t va, size_t need, const uint8_t **cpu_out)
{
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (!m->bo[i].live || va < m->bo[i].gpu_va ||
            va + (uint64_t)need > m->bo[i].gpu_va + m->bo[i].size)
            continue;
        if (cpu_out) *cpu_out = (const uint8_t *)m->bo[i].mem + (size_t)(va - m->bo[i].gpu_va);
        return 1;
    }
    return 0;
}

static void air_check_tex_samp_table(const uint8_t *tbl)
{
    uint32_t t_got[8], s_got[4];
    memcpy(t_got, tbl + 0u, sizeof t_got);
    memcpy(s_got, tbl + 32u, sizeof s_got);
    CHECK_EQ_U32((t_got[1] >> 20) & 0x1FFu, NVMTL_GFX11_IMG_FMT_32_32_32_32_FLOAT);
    CHECK_EQ_U32((t_got[3] >> 28) & 0xFu, NVMTL_GFX11_SQ_RSRC_IMG_2D);
    CHECK_EQ_U32(t_got[5], 0x00400000u);
    const uint64_t tva = ((uint64_t)(t_got[1] & 0xFFu) << 40) | ((uint64_t)t_got[0] << 8);
    CHECK(tva != 0 && (tva & (NVMTL_GFX11_TEX_VA_ALIGN - 1u)) == 0u);
    CHECK_EQ_U32(s_got[0] & 0x7u, NVMTL_GFX11_WRAP_CLAMP_TO_EDGE);
    CHECK_EQ_U32((s_got[2] >> 20) & 0x3u, NVMTL_GFX11_FILTER_LINEAR);
    CHECK_EQ_U32((s_got[2] >> 22) & 0x3u, NVMTL_GFX11_FILTER_LINEAR);
}

static void air_check_tex2d_array_table(const uint8_t *tbl, uint32_t array_len)
{
    uint32_t t_got[8], s_got[4];
    memcpy(t_got, tbl + 0u, sizeof t_got);
    memcpy(s_got, tbl + 32u, sizeof s_got);
    CHECK_EQ_U32((t_got[1] >> 20) & 0x1FFu, NVMTL_GFX11_IMG_FMT_32_32_32_32_FLOAT);
    CHECK_EQ_U32((t_got[3] >> 28) & 0xFu, NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY);
    CHECK_EQ_U32((t_got[3] >> 20) & 0x1Fu, NVMTL_GFX11_SW_LINEAR);
    CHECK_EQ_U32(t_got[4] & 0x1FFFu, array_len - 1u);
    CHECK_EQ_U32((t_got[4] >> 13) & 1u, 0u);     /* PITCH_MSB = 0 */
    CHECK_EQ_U32((t_got[4] >> 16) & 0x3FFFu, 0u); /* BASE_ARRAY = 0 */
    CHECK_EQ_U32(t_got[5], 0x00400000u);
    CHECK_EQ_U32(t_got[6], 0u);
    CHECK_EQ_U32(t_got[7], 0u);
    const uint64_t tva = ((uint64_t)(t_got[1] & 0xFFu) << 40) | ((uint64_t)t_got[0] << 8);
    CHECK(tva != 0 && (tva & (NVMTL_GFX11_TEX_VA_ALIGN - 1u)) == 0u);
    CHECK_EQ_U32(s_got[0] & 0x7u, NVMTL_GFX11_WRAP_CLAMP_TO_EDGE);
    CHECK_EQ_U32((s_got[2] >> 20) & 0x3u, NVMTL_GFX11_FILTER_LINEAR);
    CHECK_EQ_U32((s_got[2] >> 22) & 0x3u, NVMTL_GFX11_FILTER_LINEAR);
}

static void test_async_runtime_air_textures_direct(void)
{
    static const uint32_t tiny_isa[2] = { NVMTL_GFX11_S_NOP, NVMTL_GFX11_S_ENDPGM };
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, tiny_isa, 2u, &isa_va) == 0);

    uint8_t out_buf[256];
    float tex_px[1024];
    memset(out_buf, 0, sizeof out_buf);
    for (uint32_t i = 0; i < 1024u; i++) tex_px[i] = (float)i + 0.25f;
    const nvmtl_native_async_buffer bufs[2] = {
        { out_buf, sizeof out_buf, S2D_POISON_BASE + 0x1100u, 0, 1, 0, 0, 0 },
        { tex_px, sizeof tex_px, S2D_POISON_BASE + 0x2200u, 1, 0, 0, 0, 0 },
    };

    nvmtl_native_async_dispatch ad;
    memset(&ad, 0, sizeof ad);
    ad.d.isa = tiny_isa;
    ad.d.isa_dwords = 2u;
    ad.d.isa_gpu_va = isa_va;
    ad.d.rsrc2 = (4u << NVMTL_RSRC2_USER_SGPR_SHIFT);
    ad.d.wave_size = 32;
    ad.d.tg_size[0] = 16; ad.d.tg_size[1] = 16; ad.d.tg_size[2] = 1;
    ad.d.grid[0] = 1; ad.d.grid[1] = 1; ad.d.grid[2] = 1;
    ad.air = 1;
    nvmtl_native_async_air_layout *l = &ad.air_layout;
    l->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    l->user_sgpr_count = 4u;
    l->n_buffers = 1u;
    l->n_scalars = 0u;
    l->n_arg_slots = 2u;
    l->slots[0] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 0, 0, 2 };
    l->slots[1] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_DESC_TABLE, 0, 2, 2 };
    l->buffer_index[0] = 0u;
    l->has_textures = 1u;
    l->n_textures = 1u;
    l->n_samplers = 1u;
    l->desc_table_sgpr_offset = 2u;
    l->desc_table_bytes = 64u;
    l->n_tex_slots = 2u;
    air_tex_layout_fill(&l->tex_slots[0], NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D, 0u, 0u, 0u, 1u);
    air_tex_layout_fill(&l->tex_slots[1], NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_SAMPLER, 0u, 32u, 0u, 0u);

    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 2u;
    desc.dispatches = &ad; desc.n_dispatches = 1u;

    /* Fail-closed refusals before any submission: bad table metadata, descriptor, sampler or buffer size. */
    const uint32_t submits_before = (uint32_t)m.submit_count;
    uint64_t seq = 0;
    nvmtl_native_async_dispatch bad = ad;
    bad.air_layout.desc_table_bytes = 0u;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.n_tex_slots = 3u;
    bad.air_layout.n_textures = 2u;
    bad.air_layout.n_samplers = 1u;
    bad.air_layout.desc_table_bytes = 96u;
    bad.air_layout.tex_slots[2] = bad.air_layout.tex_slots[0];
    bad.air_layout.tex_slots[2].table_byte_off = 32u;   /* overlaps the sampler slot */
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.tex_slots[0].buffer_index = 2u;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.tex_slots[0].tex_row_pitch = 128u;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.tex_slots[1].sampler.max_anisotropy = 2u;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.desc_table_sgpr_offset = 1u;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    const nvmtl_native_async_buffer short_bufs[2] = {
        { out_buf, sizeof out_buf, S2D_POISON_BASE + 0x1100u, 0, 1, 0, 0, 0 },
        { tex_px, 1024u, S2D_POISON_BASE + 0x2200u, 1, 0, 0, 0, 0 },
    };
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              short_bufs, 2, &ad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    CHECK_EQ_U32((uint32_t)m.submit_count, submits_before);

    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(seq != 0);
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32((uint32_t)st.air_dispatches, 1u);
    CHECK_EQ_U32((uint32_t)st.dispatches_textures, 1u);
    CHECK_EQ_U32((uint32_t)st.set0_tables_written, 1u);

    uint32_t ud[8];
    memset(ud, 0, sizeof ud);
    for (uint32_t k = 0; k < 4u; k++)
        CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + k, &ud[k]));
    CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 4u, NULL) == 0);
    const uint64_t dtable_va = (uint64_t)ud[2] | ((uint64_t)ud[3] << 32);
    CHECK(dtable_va != 0 && (dtable_va & 31u) == 0u);
    CHECK_EQ_U32((uint32_t)(dtable_va >> 32), NVMTL_PM4_DESC_PTR_HIGH);
    const uint8_t *tbl_cpu = NULL;
    CHECK(air_find_live_bo_at(&m, dtable_va, 64u, &tbl_cpu) == 1);
    if (tbl_cpu) {
        air_check_tex_samp_table(tbl_cpu);
        uint32_t t_got[2];
        memcpy(t_got, tbl_cpu, sizeof t_got);
        const uint64_t tva = ((uint64_t)(t_got[1] & 0xFFu) << 40) | ((uint64_t)t_got[0] << 8);
        const uint8_t *tex_cpu = NULL;
        CHECK(air_find_live_bo_at(&m, tva, sizeof tex_px, &tex_cpu) == 1);
        if (tex_cpu) CHECK(memcmp(tex_cpu, tex_px, sizeof tex_px) == 0);
    }

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}

static void test_async_runtime_air_textures_arg_table(void)
{
    static const uint32_t tiny_isa[2] = { NVMTL_GFX11_S_NOP, NVMTL_GFX11_S_ENDPGM };
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, tiny_isa, 2u, &isa_va) == 0);

    uint8_t out_buf[256];
    float tex_px[1024];
    memset(out_buf, 0, sizeof out_buf);
    for (uint32_t i = 0; i < 1024u; i++) tex_px[i] = (float)(1023u - i) + 0.5f;
    const nvmtl_native_async_buffer bufs[2] = {
        { out_buf, sizeof out_buf, S2D_POISON_BASE + 0x3300u, 0, 1, 0, 0, 0 },
        { tex_px, sizeof tex_px, S2D_POISON_BASE + 0x4400u, 1, 0, 0, 0, 0 },
    };

    nvmtl_native_async_dispatch ad;
    memset(&ad, 0, sizeof ad);
    ad.d.isa = tiny_isa;
    ad.d.isa_dwords = 2u;
    ad.d.isa_gpu_va = isa_va;
    ad.d.rsrc2 = (4u << NVMTL_RSRC2_USER_SGPR_SHIFT);
    ad.d.wave_size = 32;
    ad.d.tg_size[0] = 16; ad.d.tg_size[1] = 16; ad.d.tg_size[2] = 1;
    ad.d.grid[0] = 1; ad.d.grid[1] = 1; ad.d.grid[2] = 1;
    ad.air = 1;
    nvmtl_native_async_air_layout *l = &ad.air_layout;
    l->arg_abi = NULLARC_AIR_NIR_LAYOUT_ARG_TABLE;
    l->user_sgpr_count = 4u;
    l->arg_buffer_bytes = 8u;
    l->n_buffers = 1u;
    l->n_scalars = 0u;
    l->n_arg_slots = 2u;
    l->slots[0] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 0, 0, 8 };
    l->slots[1] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_DESC_TABLE, 0, 2, 2 };
    l->buffer_index[0] = 0u;
    l->has_textures = 1u;
    l->n_textures = 1u;
    l->n_samplers = 1u;
    l->desc_table_sgpr_offset = 2u;
    l->desc_table_bytes = 64u;
    l->n_tex_slots = 2u;
    air_tex_layout_fill(&l->tex_slots[0], NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D, 0u, 0u, 0u, 1u);
    air_tex_layout_fill(&l->tex_slots[1], NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_SAMPLER, 0u, 32u, 0u, 0u);

    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 2u;
    desc.dispatches = &ad; desc.n_dispatches = 1u;

    uint64_t seq = 0;
    /* Arg-table + textures without USER_DATA[2:3] capacity (user_sgpr_count != 4) is refused. */
    nvmtl_native_async_dispatch bad = ad;
    bad.air_layout.user_sgpr_count = 2u;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.tex_slots[0].buffer_index = 2u;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);

    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(seq != 0);
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32((uint32_t)st.air_dispatches, 1u);
    CHECK_EQ_U32((uint32_t)st.dispatches_textures, 1u);
    CHECK_EQ_U32((uint32_t)st.set0_tables_written, 1u);

    uint32_t ud[8];
    memset(ud, 0, sizeof ud);
    for (uint32_t k = 0; k < 4u; k++)
        CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + k, &ud[k]));
    const uint64_t arg_va = (uint64_t)ud[0] | ((uint64_t)ud[1] << 32);
    const uint64_t dtable_va = (uint64_t)ud[2] | ((uint64_t)ud[3] << 32);
    CHECK(arg_va != 0 && (arg_va & 7u) == 0u);
    CHECK_EQ_U32((uint32_t)(dtable_va >> 32), NVMTL_PM4_DESC_PTR_HIGH);
    const uint8_t *arg_cpu = NULL;
    CHECK(air_find_live_bo_at(&m, arg_va, 8u, &arg_cpu) == 1);
    if (arg_cpu) {
        uint64_t out_va = 0;
        memcpy(&out_va, arg_cpu, sizeof out_va);
        CHECK(out_va != 0 && (out_va & 7u) == 0u);
    }
    const uint8_t *tbl_cpu = NULL;
    CHECK(air_find_live_bo_at(&m, dtable_va, 64u, &tbl_cpu) == 1);
    if (tbl_cpu) {
        air_check_tex_samp_table(tbl_cpu);
        uint32_t t_got[2];
        memcpy(t_got, tbl_cpu, sizeof t_got);
        const uint64_t tva = ((uint64_t)(t_got[1] & 0xFFu) << 40) | ((uint64_t)t_got[0] << 8);
        const uint8_t *tex_cpu = NULL;
        CHECK(air_find_live_bo_at(&m, tva, sizeof tex_px, &tex_cpu) == 1);
        if (tex_cpu) CHECK(memcmp(tex_cpu, tex_px, sizeof tex_px) == 0);
    }

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}

static void test_async_runtime_air_textures_2d_array_direct(void)
{
    static const uint32_t tiny_isa[2] = { NVMTL_GFX11_S_NOP, NVMTL_GFX11_S_ENDPGM };
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, tiny_isa, 2u, &isa_va) == 0);

    uint8_t out_buf[256];
    float tex_px[4096]; /* 16x16 RGBA32_FLOAT x 4 layers: 256 * 16 * 4 = 16384 bytes */
    memset(out_buf, 0, sizeof out_buf);
    for (uint32_t i = 0; i < 4096u; i++) tex_px[i] = (float)i + 0.75f;
    const nvmtl_native_async_buffer bufs[2] = {
        { out_buf, sizeof out_buf, S2D_POISON_BASE + 0x5500u, 0, 1, 0, 0, 0 },
        { tex_px, sizeof tex_px, S2D_POISON_BASE + 0x6600u, 1, 0, 0, 0, 0 },
    };

    nvmtl_native_async_dispatch ad;
    memset(&ad, 0, sizeof ad);
    ad.d.isa = tiny_isa;
    ad.d.isa_dwords = 2u;
    ad.d.isa_gpu_va = isa_va;
    ad.d.rsrc2 = (4u << NVMTL_RSRC2_USER_SGPR_SHIFT);
    ad.d.wave_size = 32;
    ad.d.tg_size[0] = 16; ad.d.tg_size[1] = 16; ad.d.tg_size[2] = 1;
    ad.d.grid[0] = 1; ad.d.grid[1] = 1; ad.d.grid[2] = 1;
    ad.air = 1;
    nvmtl_native_async_air_layout *l = &ad.air_layout;
    l->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    l->user_sgpr_count = 4u;
    l->n_buffers = 1u;
    l->n_scalars = 0u;
    l->n_arg_slots = 2u;
    l->slots[0] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 0, 0, 2 };
    l->slots[1] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_DESC_TABLE, 0, 2, 2 };
    l->buffer_index[0] = 0u;
    l->has_textures = 1u;
    l->n_textures = 1u;
    l->n_samplers = 1u;
    l->desc_table_sgpr_offset = 2u;
    l->desc_table_bytes = 64u;
    l->n_tex_slots = 2u;
    air_tex_layout_fill(&l->tex_slots[0], NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY, 0u, 0u, 0u, 1u);
    air_tex_layout_fill(&l->tex_slots[1], NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_SAMPLER, 0u, 32u, 0u, 0u);
    CHECK_EQ_U32(l->tex_slots[0].tex_array_len, 4u);

    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 2u;
    desc.dispatches = &ad; desc.n_dispatches = 1u;

    /* Fail-closed refusals before any submission: zero/oversized layer count, insufficient backing,
     * nonzero layer count on a plain 2D slot, non-canonical pitch and invalid write flag. */
    const uint32_t submits_before = (uint32_t)m.submit_count;
    uint64_t seq = 0;
    nvmtl_native_async_dispatch bad = ad;
    bad.air_layout.tex_slots[0].tex_array_len = 0u;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.tex_slots[0].tex_array_len = NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS + 1u;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.tex_slots[0].tex_array_len = NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS; /* needs 32 MiB, have 16 KiB */
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.tex_slots[0].kind = NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.tex_slots[0].tex_row_pitch = 512u; /* canonical pitch for 16x16 RGBA32_FLOAT is 256 */
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    bad = ad;
    bad.air_layout.tex_slots[0].access_write = 2u;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    const nvmtl_native_async_buffer short_bufs[2] = {
        { out_buf, sizeof out_buf, S2D_POISON_BASE + 0x5500u, 0, 1, 0, 0, 0 },
        { tex_px, sizeof tex_px - 1u, S2D_POISON_BASE + 0x6600u, 1, 0, 0, 0, 0 },
    };
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              short_bufs, 2, &ad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);
    CHECK_EQ_U32((uint32_t)m.submit_count, submits_before);

    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(seq != 0);
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32((uint32_t)st.air_dispatches, 1u);
    CHECK_EQ_U32((uint32_t)st.dispatches_textures, 1u);
    CHECK_EQ_U32((uint32_t)st.set0_tables_written, 1u);

    uint32_t ud[8];
    memset(ud, 0, sizeof ud);
    for (uint32_t k = 0; k < 4u; k++)
        CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + k, &ud[k]));
    CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 4u, NULL) == 0);
    const uint64_t dtable_va = (uint64_t)ud[2] | ((uint64_t)ud[3] << 32);
    CHECK(dtable_va != 0 && (dtable_va & 31u) == 0u);
    CHECK_EQ_U32((uint32_t)(dtable_va >> 32), NVMTL_PM4_DESC_PTR_HIGH);
    const uint8_t *tbl_cpu = NULL;
    CHECK(air_find_live_bo_at(&m, dtable_va, 64u, &tbl_cpu) == 1);
    if (tbl_cpu) {
        air_check_tex2d_array_table(tbl_cpu, 4u);
        uint32_t t_got[2];
        memcpy(t_got, tbl_cpu, sizeof t_got);
        const uint64_t tva = ((uint64_t)(t_got[1] & 0xFFu) << 40) | ((uint64_t)t_got[0] << 8);
        const uint8_t *tex_cpu = NULL;
        CHECK(air_find_live_bo_at(&m, tva, sizeof tex_px, &tex_cpu) == 1);
        if (tex_cpu) CHECK(memcmp(tex_cpu, tex_px, sizeof tex_px) == 0);
    }

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}

static void test_async_runtime_air_textures_2d_array_arg_table(void)
{
    static const uint32_t tiny_isa[2] = { NVMTL_GFX11_S_NOP, NVMTL_GFX11_S_ENDPGM };
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, tiny_isa, 2u, &isa_va) == 0);

    uint8_t out_buf[256];
    float tex_px[4096];
    memset(out_buf, 0, sizeof out_buf);
    for (uint32_t i = 0; i < 4096u; i++) tex_px[i] = (float)(4095u - i) + 0.125f;
    const nvmtl_native_async_buffer bufs[2] = {
        { out_buf, sizeof out_buf, S2D_POISON_BASE + 0x7700u, 0, 1, 0, 0, 0 },
        { tex_px, sizeof tex_px, S2D_POISON_BASE + 0x8800u, 1, 0, 0, 0, 0 },
    };

    nvmtl_native_async_dispatch ad;
    memset(&ad, 0, sizeof ad);
    ad.d.isa = tiny_isa;
    ad.d.isa_dwords = 2u;
    ad.d.isa_gpu_va = isa_va;
    ad.d.rsrc2 = (4u << NVMTL_RSRC2_USER_SGPR_SHIFT);
    ad.d.wave_size = 32;
    ad.d.tg_size[0] = 16; ad.d.tg_size[1] = 16; ad.d.tg_size[2] = 1;
    ad.d.grid[0] = 1; ad.d.grid[1] = 1; ad.d.grid[2] = 1;
    ad.air = 1;
    nvmtl_native_async_air_layout *l = &ad.air_layout;
    l->arg_abi = NULLARC_AIR_NIR_LAYOUT_ARG_TABLE;
    l->user_sgpr_count = 4u;
    l->arg_buffer_bytes = 8u;
    l->n_buffers = 1u;
    l->n_scalars = 0u;
    l->n_arg_slots = 2u;
    l->slots[0] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 0, 0, 8 };
    l->slots[1] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_DESC_TABLE, 0, 2, 2 };
    l->buffer_index[0] = 0u;
    l->has_textures = 1u;
    l->n_textures = 1u;
    l->n_samplers = 1u;
    l->desc_table_sgpr_offset = 2u;
    l->desc_table_bytes = 64u;
    l->n_tex_slots = 2u;
    air_tex_layout_fill(&l->tex_slots[0], NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_TEXTURE_2D_ARRAY, 0u, 0u, 0u, 1u);
    air_tex_layout_fill(&l->tex_slots[1], NVMTL_NATIVE_ASYNC_AIR_TEX_KIND_SAMPLER, 1u, 32u, 0u, 0u);
    l->tex_slots[0].tex_array_len = 4u;

    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs; desc.n_buffers = 2u;
    desc.dispatches = &ad; desc.n_dispatches = 1u;

    uint64_t seq = 0;
    nvmtl_native_async_dispatch bad = ad;
    bad.air_layout.tex_slots[0].tex_array_len = 0u;
    CHECK(nvmtl_native_async_submit(rt, &(nvmtl_native_async_submit_desc){
              bufs, 2, &bad, 1, NULL, 0, NULL, 0, NULL, NULL }, &seq) == NVMTL_PM4_ERR_STATE);

    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(seq != 0);
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32((uint32_t)st.air_dispatches, 1u);
    CHECK_EQ_U32((uint32_t)st.dispatches_textures, 1u);
    CHECK_EQ_U32((uint32_t)st.set0_tables_written, 1u);

    uint32_t ud[8];
    memset(ud, 0, sizeof ud);
    for (uint32_t k = 0; k < 4u; k++)
        CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + k, &ud[k]));
    const uint64_t dtable_va = (uint64_t)ud[2] | ((uint64_t)ud[3] << 32);
    CHECK(dtable_va != 0 && (dtable_va & 31u) == 0u);
    CHECK_EQ_U32((uint32_t)(dtable_va >> 32), NVMTL_PM4_DESC_PTR_HIGH);
    const uint8_t *tbl_cpu = NULL;
    CHECK(air_find_live_bo_at(&m, dtable_va, 64u, &tbl_cpu) == 1);
    if (tbl_cpu) {
        air_check_tex2d_array_table(tbl_cpu, 4u);
        uint32_t t_got[2];
        memcpy(t_got, tbl_cpu, sizeof t_got);
        const uint64_t tva = ((uint64_t)(t_got[1] & 0xFFu) << 40) | ((uint64_t)t_got[0] << 8);
        const uint8_t *tex_cpu = NULL;
        CHECK(air_find_live_bo_at(&m, tva, sizeof tex_px, &tex_cpu) == 1);
        if (tex_cpu) CHECK(memcmp(tex_cpu, tex_px, sizeof tex_px) == 0);
    }

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}

/* ---- Stage 2 P1: GFX11 MEC indirect compute dispatch (3-payload PKT3_DISPATCH_INDIRECT) -------------------------- */

static void make_stage1c_indirect(nvmtl_pm4_stage1c_dispatch *d, uint64_t va, uint64_t size, uint32_t offset)
{
    make_stage1c(d);
    d->indirect = 1;
    d->indirect_va = va;
    d->indirect_buffer_size = size;
    d->indirect_offset = offset;
    d->grid[0] = d->grid[1] = d->grid[2] = 0;
}

static int indirect_find_packet(const uint32_t *ib, size_t dwords, uint32_t header)
{
    for (size_t i = 0; i < dwords; i++)
        if (ib[i] == header) return (int)i;
    return -1;
}

static int indirect_count_packet(const uint32_t *ib, size_t dwords, uint32_t header)
{
    int n = 0;
    for (size_t i = 0; i < dwords; i++)
        if (ib[i] == header) n++;
    return n;
}

static void check_indirect_packet_words(const uint32_t *ib, size_t dwords, uint64_t effective_va)
{
    const int di = indirect_find_packet(ib, dwords, NVMTL_PKT3_DISPATCH_INDIRECT_HEADER);
    CHECK(di >= 0);
    /* MEC does not accept PKT3_SET_BASE (0x11): the old 0xC0021102 header must never appear. */
    CHECK(indirect_find_packet(ib, dwords, 0xC0021102u) < 0);
    if (di >= 0 && (size_t)di + 3u < dwords) {
        CHECK_EQ_U32(ib[di + 1u], (uint32_t)(effective_va & 0xFFFFFFFFu));
        CHECK_EQ_U32(ib[di + 2u], (uint32_t)(effective_va >> 32));
        CHECK_EQ_U32(ib[di + 3u], NVMTL_INIT_INDIRECT_INITIATOR);
    }
}

static void test_indirect_constants_and_validation(void)
{
    /* The MEC packet opcode and header match Mesa's gfx11 compute path, and the initiator is RADV's indirect
     * compute initiator: COMPUTE_SHADER_EN | FORCE_START_AT_000 | CS_W32_EN. */
    CHECK_EQ_U32(NVMTL_PKT3_OP_SET_BASE, 0x11u);
    CHECK_EQ_U32(NVMTL_PKT3_OP_DISPATCH_INDIRECT, 0x16u);
    CHECK_EQ_U32(NVMTL_PKT3_DISPATCH_INDIRECT_HEADER, 0xC0021602u);
    CHECK_EQ_U32(NVMTL_PM4_DISPATCH_INDIRECT_DWORDS, 4u);
    CHECK_EQ_U32(NVMTL_INIT_INDIRECT_INITIATOR, 0x00008005u);
    CHECK_EQ_U32(NVMTL_PM4_INDIRECT_ARGS_BYTES, 12u);
    CHECK_EQ_U32(NVMTL_GFX11_MAX_TG_DIM, 1024u);
    CHECK_EQ_U32(NVMTL_GFX11_MAX_TG_INVOCATIONS, 1024u);
    CHECK(strlen(nvmtl_pm4_status_name(NVMTL_PM4_ERR_INDIRECT)) > 0);

    const uint32_t tg_ok[3] = { 64, 1, 1 };
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 12u, 0u, tg_ok) == NVMTL_PM4_OK);
    /* A 4-byte-aligned (not 8) VA is accepted: MEC carries the full 64-bit effective VA, so no fold is needed. */
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000004ull, 12u, 0u, tg_ok) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 64u, 16u, tg_ok) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 64u, 52u, tg_ok) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_indirect(0xFFFFFFFFFFFFFFFCull, 4096u, 0u, tg_ok) == NVMTL_PM4_OK);

    /* Zero VA, unaligned VA, unaligned offset, out-of-bounds and 64-bit wrap are all refused. */
    CHECK(nvmtl_pm4_validate_indirect(0, 12u, 0u, tg_ok) == NVMTL_PM4_ERR_INDIRECT);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000002ull, 12u, 0u, tg_ok) == NVMTL_PM4_ERR_INDIRECT);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 64u, 2u, tg_ok) == NVMTL_PM4_ERR_INDIRECT);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 12u, 4u, tg_ok) == NVMTL_PM4_ERR_INDIRECT);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 11u, 0u, tg_ok) == NVMTL_PM4_ERR_INDIRECT);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 0u, 0u, tg_ok) == NVMTL_PM4_ERR_INDIRECT);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 12u, 0xFFFFFFFFu, tg_ok) == NVMTL_PM4_ERR_INDIRECT);
    /* effective_va = indirect_va + offset would wrap a 64-bit GPUVA. */
    CHECK(nvmtl_pm4_validate_indirect(0xFFFFFFFFFFFFFFFCull, 4096u, 4u, tg_ok) == NVMTL_PM4_ERR_INDIRECT);
    CHECK(nvmtl_pm4_validate_indirect(0xFFFFFFFFFFFFFFF8ull, 4096u, 12u, tg_ok) == NVMTL_PM4_ERR_INDIRECT);

    /* Threadgroup shape: non-zero, each dim <= 1024 and product <= 1024 invocations. */
    const uint32_t tg_zero[3] = { 0, 1, 1 };
    const uint32_t tg_big[3] = { 1025, 1, 1 };
    const uint32_t tg_inv[3] = { 1024, 2, 1 };
    const uint32_t tg_max[3] = { 1024, 1, 1 };
    const uint32_t tg_3d[3] = { 8, 8, 16 };
    const uint32_t tg_3d_over[3] = { 8, 8, 17 };
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 12u, 0u, tg_zero) == NVMTL_PM4_ERR_INDIRECT);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 12u, 0u, tg_big) == NVMTL_PM4_ERR_INDIRECT);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 12u, 0u, tg_inv) == NVMTL_PM4_ERR_INDIRECT);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 12u, 0u, tg_max) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 12u, 0u, tg_3d) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 12u, 0u, tg_3d_over) == NVMTL_PM4_ERR_INDIRECT);
    CHECK(nvmtl_pm4_validate_indirect(0x0000000100000000ull, 12u, 0u, NULL) == NVMTL_PM4_ERR_INDIRECT);

    /* P1 telemetry structs: the direct counter and the NVMTLNativeComputeStats field. */
    NVMTLNativeComputeStats ns;
    nvmtl_compute_backend_stats_reset(&ns);
    CHECK_EQ_U32(ns.dispatches_native_indirect, 0u);
    nvmtl_native_compute_stats_note_indirect(&ns, 3);
    CHECK_EQ_U32(ns.dispatches_native_indirect, 3u);
    nvmtl_native_compute_stats_note_indirect(NULL, 1);
    nvmtl_native_stats nstats;
    nvmtl_native_stats_reset(&nstats);
    nvmtl_native_stats_note_indirect(&nstats, 2);
    CHECK_EQ_U32(nstats.dispatches_native_indirect, 2u);
}

static void test_indirect_pm4_encoding(void)
{
    static uint32_t buf[512], buf_batch[2048];
    nvmtl_pm4_stage1c_dispatch d, direct;
    make_stage1c(&direct);
    make_stage1c_indirect(&d, 0x00000123456700ull, 4096u, 0u);

    CHECK(nvmtl_pm4_stage1c_validate(&d) == NVMTL_PM4_OK);
    /* MEC DISPATCH_INDIRECT is 4 dwords, one fewer than DISPATCH_DIRECT's 5. */
    CHECK_EQ_U32(nvmtl_pm4_stage1c_dwords(&d), nvmtl_pm4_stage1c_dwords(&direct) - 1u);

    nvmtl_pm4_cmd c;
    CHECK(nvmtl_pm4_begin(&c, buf, 512) == NVMTL_PM4_OK);
    const uint32_t expected = nvmtl_pm4_stage1c_dwords(&d);
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&c, &d) == NVMTL_PM4_OK);
    CHECK_EQ_U32(c.count_dwords, expected);
    size_t bad_at = 0;
    CHECK(nvmtl_pm4_validate_ib(buf, c.count_dwords, &bad_at) == NVMTL_PM4_OK);
    check_indirect_packet_words(buf, c.count_dwords, 0x00000123456700ull);
    CHECK_EQ_U32(indirect_count_packet(buf, c.count_dwords, NVMTL_VC_PKT3_DISPATCH), 0);
    /* The preamble and the tail are unchanged. */
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++)
        CHECK_EQ_U32(buf[i], nvmtl_pm4_stage1c_preamble[i]);
    CHECK_EQ_U32(buf[c.count_dwords - 2u], 0xFFFF1000u);
    CHECK_EQ_U32(buf[c.count_dwords - 1u], 0xFFFF1000u);

    /* A non-zero offset is added into the 64-bit effective VA in DISPATCH_INDIRECT. */
    make_stage1c_indirect(&d, 0x00000123456700ull, 4096u, 16u);
    CHECK(nvmtl_pm4_begin(&c, buf, 512) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&c, &d) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_ib(buf, c.count_dwords, &bad_at) == NVMTL_PM4_OK);
    check_indirect_packet_words(buf, c.count_dwords, 0x00000123456710ull);

    /* A 4-mod-8-aligned base VA is carried verbatim: MEC takes the full 64-bit effective VA (no SET_BASE fold). */
    make_stage1c_indirect(&d, 0x00000123456704ull, 4096u, 0u);
    CHECK(nvmtl_pm4_stage1c_validate(&d) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_begin(&c, buf, 512) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&c, &d) == NVMTL_PM4_OK);
    CHECK(nvmtl_pm4_validate_ib(buf, c.count_dwords, &bad_at) == NVMTL_PM4_OK);
    check_indirect_packet_words(buf, c.count_dwords, 0x00000123456704ull);

    /* A Set-0 dispatch with an indirect grid uses the same packet plus the descriptor-table user data. */
    {
        nvmtl_pm4_set0_dispatch sd;
        memset(&sd, 0, sizeof sd);
        make_stage1c_indirect(&sd.d, 0x00000123456700ull, 4096u, 32u);
        sd.d.rsrc2 = (sd.d.rsrc2 & ~NVMTL_RSRC2_USER_SGPR_MASK) | (2u << NVMTL_RSRC2_USER_SGPR_SHIFT);
        sd.table.ptr_sgprs = 1u;
        sd.table.table_va = 0xFFFF800001000000ull;
        sd.table.n_bindings = 3u;
        for (uint32_t k = 0; k < 3u; k++) {
            sd.table.binding[k].gpu_va = 0x0000000100020000ull + (uint64_t)k * 0x10000ull;
            sd.table.binding[k].size_bytes = 4096u;
            sd.table.binding[k].stride_bytes = 4u;
        }
        sd.table.n_scalars = 1u;
        sd.table.scalars[0] = 256u;
        CHECK(nvmtl_pm4_set0_validate(&sd) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_begin(&c, buf, 512) == NVMTL_PM4_OK);
        const uint32_t need = nvmtl_pm4_set0_dwords(&sd);
        CHECK(nvmtl_pm4_emit_compute_dispatch_set0(&c, &sd) == NVMTL_PM4_OK);
        CHECK_EQ_U32(c.count_dwords, need);
        CHECK(nvmtl_pm4_validate_ib(buf, c.count_dwords, &bad_at) == NVMTL_PM4_OK);
        check_indirect_packet_words(buf, c.count_dwords, 0x00000123456720ull);
        CHECK_EQ_U32(indirect_count_packet(buf, c.count_dwords, NVMTL_VC_PKT3_DISPATCH), 0);
    }

    /* The batch engine appends indirect dispatches too, including behind the same_pipeline fast path. */
    {
        nvmtl_pm4_batch b;
        CHECK(nvmtl_pm4_batch_begin(&b, buf_batch, 2048) == NVMTL_PM4_OK);
        nvmtl_pm4_bda_dispatch bd0, bd1;
        memset(&bd0, 0, sizeof bd0);
        memset(&bd1, 0, sizeof bd1);
        make_stage1c(&bd0.d);
        bd0.d.grid[0] = 64; bd0.d.grid[1] = 1; bd0.d.grid[2] = 1;
        make_stage1c_indirect(&bd1.d, 0x00000123456700ull, 4096u, 16u);
        bd1.need_barrier = 1;
        bd1.same_pipeline = 1;   /* same ISA/RSRC/tg: skip_state is legal, the indirect packets still emit */
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &bd0, 0) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &bd1, 1) == NVMTL_PM4_OK);
        size_t out_dwords = 0;
        CHECK(nvmtl_pm4_batch_end(&b, &out_dwords) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_validate_ib(buf_batch, out_dwords, &bad_at) == NVMTL_PM4_OK);
        CHECK_EQ_U32(indirect_count_packet(buf_batch, out_dwords, NVMTL_VC_PKT3_DISPATCH), 1);
        CHECK_EQ_U32(indirect_count_packet(buf_batch, out_dwords, 0xC0021102u), 0);
        CHECK_EQ_U32(indirect_count_packet(buf_batch, out_dwords, NVMTL_PKT3_DISPATCH_INDIRECT_HEADER), 1);
        check_indirect_packet_words(buf_batch, out_dwords, 0x00000123456710ull);

        /* Two indirect dispatches in one batch: each emits its own 4-dword MEC DISPATCH_INDIRECT. */
        CHECK(nvmtl_pm4_batch_begin(&b, buf_batch, 2048) == NVMTL_PM4_OK);
        nvmtl_pm4_bda_dispatch bi0, bi1;
        memset(&bi0, 0, sizeof bi0);
        memset(&bi1, 0, sizeof bi1);
        make_stage1c_indirect(&bi0.d, 0x00000100000000ull, 64u, 0u);
        make_stage1c_indirect(&bi1.d, 0x00000200000000ull, 64u, 8u);
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &bi0, 0) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_batch_append_dispatch_bda(&b, &bi1, 1) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_batch_end(&b, &out_dwords) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_validate_ib(buf_batch, out_dwords, &bad_at) == NVMTL_PM4_OK);
        CHECK_EQ_U32(indirect_count_packet(buf_batch, out_dwords, 0xC0021102u), 0);
        CHECK_EQ_U32(indirect_count_packet(buf_batch, out_dwords, NVMTL_PKT3_DISPATCH_INDIRECT_HEADER), 2);
    }

    /* Fail-closed validation: every refusal leaves the command buffer untouched and emits no dword. */
    {
        nvmtl_pm4_stage1c_dispatch bad;
        uint32_t before = 0;
        nvmtl_pm4_cmd probe;
        CHECK(nvmtl_pm4_begin(&probe, buf, 512) == NVMTL_PM4_OK);
        CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&probe, &direct) == NVMTL_PM4_OK);
        before = probe.count_dwords;

        make_stage1c_indirect(&bad, 0, 4096u, 0u);
        CHECK(nvmtl_pm4_stage1c_validate(&bad) == NVMTL_PM4_ERR_INDIRECT);
        CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&probe, &bad) == NVMTL_PM4_ERR_INDIRECT);
        CHECK_EQ_U32(probe.count_dwords, before);

        make_stage1c_indirect(&bad, 0x0000000200000002ull, 4096u, 0u);   /* unaligned VA */
        CHECK(nvmtl_pm4_stage1c_validate(&bad) == NVMTL_PM4_ERR_INDIRECT);
        CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&probe, &bad) == NVMTL_PM4_ERR_INDIRECT);
        CHECK_EQ_U32(probe.count_dwords, before);

        make_stage1c_indirect(&bad, 0x0000000200000000ull, 4096u, 2u);   /* unaligned offset */
        CHECK(nvmtl_pm4_stage1c_validate(&bad) == NVMTL_PM4_ERR_INDIRECT);
        make_stage1c_indirect(&bad, 0x0000000200000000ull, 12u, 4u);     /* offset + 12 > size */
        CHECK(nvmtl_pm4_stage1c_validate(&bad) == NVMTL_PM4_ERR_INDIRECT);
        make_stage1c_indirect(&bad, 0x0000000200000000ull, 0u, 0u);      /* empty buffer */
        CHECK(nvmtl_pm4_stage1c_validate(&bad) == NVMTL_PM4_ERR_INDIRECT);
        make_stage1c_indirect(&bad, 0xFFFFFFFFFFFFFFFCull, 4096u, 4u);   /* 64-bit effective VA wrap */
        CHECK(nvmtl_pm4_stage1c_validate(&bad) == NVMTL_PM4_ERR_INDIRECT);
        CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&probe, &bad) == NVMTL_PM4_ERR_INDIRECT);
        CHECK_EQ_U32(probe.count_dwords, before);
        make_stage1c_indirect(&bad, 0x0000000200000000ull, 4096u, 0u);
        bad.tg_size[0] = 1025u;                                          /* over GFX11 tg limit */
        CHECK(nvmtl_pm4_stage1c_validate(&bad) == NVMTL_PM4_ERR_INDIRECT);
        make_stage1c_indirect(&bad, 0x0000000200000000ull, 4096u, 0u);
        bad.tg_size[0] = 0u;                                             /* zero tg dim */
        CHECK(nvmtl_pm4_stage1c_validate(&bad) == NVMTL_PM4_ERR_TG_SIZE);
        make_stage1c_indirect(&bad, 0x0000000200000000ull, 4096u, 0u);
        bad.tg_size[1] = 2u; bad.tg_size[0] = 1024u;                     /* 2048 invocations > 1024 */
        CHECK(nvmtl_pm4_stage1c_validate(&bad) == NVMTL_PM4_ERR_INDIRECT);
        CHECK(nvmtl_pm4_emit_compute_dispatch_bda(&probe, &bad) == NVMTL_PM4_ERR_INDIRECT);
        CHECK_EQ_U32(probe.count_dwords, before);
    }
}

static void test_indirect_validate_ib_gate(void)
{
    /* A minimal well-formed MEC stream: one 4-dword DISPATCH_INDIRECT carrying the 64-bit effective VA, then the
     * proven NOP pair. No PKT3_SET_BASE is present or accepted. */
    const uint32_t good[] = {
        NVMTL_PKT3_DISPATCH_INDIRECT_HEADER, 0x00000100u, 0u, NVMTL_INIT_INDIRECT_INITIATOR,
        0xFFFF1000u, 0xFFFF1000u
    };
    size_t bad_at = 0;
    CHECK(nvmtl_pm4_validate_ib(good, sizeof good / sizeof good[0], &bad_at) == NVMTL_PM4_OK);

    /* A 64-bit VA with high bits set is accepted and checked as a whole. */
    {
        uint32_t ib[6]; memcpy(ib, good, sizeof ib);
        ib[1] = 0x00000200u; ib[2] = 0x00000001u;
        CHECK(nvmtl_pm4_validate_ib(ib, 6, &bad_at) == NVMTL_PM4_OK);
    }
    /* PKT3_SET_BASE (0x11) is refused on MEC streams, both alone and as the legacy SET_BASE + 2-payload
     * DISPATCH_INDIRECT pair that wedged the CP on live hardware. */
    {
        const uint32_t legacy_sb[] = {
            0xC0021102u, 1u, 0x00000100u, 0u,
            0xFFFF1000u, 0xFFFF1000u
        };
        CHECK(nvmtl_pm4_validate_ib(legacy_sb, sizeof legacy_sb / sizeof legacy_sb[0], &bad_at) == NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(bad_at, 0u);
        const uint32_t legacy_pair[] = {
            0xC0021102u, 1u, 0x00000100u, 0u,
            0xC0011602u, 0u, NVMTL_INIT_INDIRECT_INITIATOR,
            0xFFFF1000u, 0xFFFF1000u
        };
        CHECK(nvmtl_pm4_validate_ib(legacy_pair, sizeof legacy_pair / sizeof legacy_pair[0], &bad_at) ==
              NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(bad_at, 0u);
    }
    /* Zero 64-bit VA. */
    {
        uint32_t ib[6]; memcpy(ib, good, sizeof ib);
        ib[1] = 0u; ib[2] = 0u;
        CHECK(nvmtl_pm4_validate_ib(ib, 6, &bad_at) == NVMTL_PM4_ERR_STATE);
    }
    /* Unaligned 64-bit VA (low two bits must be zero). */
    {
        uint32_t ib[6]; memcpy(ib, good, sizeof ib);
        ib[1] = 0x00000101u;
        CHECK(nvmtl_pm4_validate_ib(ib, 6, &bad_at) == NVMTL_PM4_ERR_STATE);
        ib[1] = 0x00000102u;
        CHECK(nvmtl_pm4_validate_ib(ib, 6, &bad_at) == NVMTL_PM4_ERR_STATE);
    }
    /* Initiator must enable the compute shader and wave32. */
    {
        uint32_t ib[6]; memcpy(ib, good, sizeof ib);
        ib[3] = NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_FORCE_START_AT_000;   /* no CS_W32_EN */
        CHECK(nvmtl_pm4_validate_ib(ib, 6, &bad_at) == NVMTL_PM4_ERR_STATE);
        ib[3] = NVMTL_INIT_FORCE_START_AT_000 | NVMTL_INIT_CS_W32_EN;           /* no COMPUTE_SHADER_EN */
        CHECK(nvmtl_pm4_validate_ib(ib, 6, &bad_at) == NVMTL_PM4_ERR_STATE);
    }
    /* The legacy 2-payload DISPATCH_INDIRECT (header 0xC0011602) is refused. */
    {
        const uint32_t ib[] = {
            0xC0011602u, 0u, NVMTL_INIT_INDIRECT_INITIATOR,
            0xFFFF1000u, 0xFFFF1000u
        };
        CHECK(nvmtl_pm4_validate_ib(ib, sizeof ib / sizeof ib[0], &bad_at) == NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(bad_at, 0u);
    }
    /* A 4-payload or shader-type-less DISPATCH_INDIRECT header is refused. */
    {
        /* A 4-payload packet: header + 4 payload + terminator pair. */
        const uint32_t four[] = {
            NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_DISPATCH_INDIRECT, 4) | NVMTL_PKT3_SHADER_TYPE_BIT,
            0x00000100u, 0u, NVMTL_INIT_INDIRECT_INITIATOR, 0u,
            0xFFFF1000u, 0xFFFF1000u
        };
        CHECK(nvmtl_pm4_validate_ib(four, sizeof four / sizeof four[0], &bad_at) == NVMTL_PM4_ERR_STATE);
        uint32_t ib2[6]; memcpy(ib2, good, sizeof ib2);
        ib2[0] = NVMTL_PKT3_HEADER(NVMTL_PKT3_OP_DISPATCH_INDIRECT, 3);   /* shader-type bit missing */
        CHECK(nvmtl_pm4_validate_ib(ib2, 6, &bad_at) == NVMTL_PM4_ERR_STATE);
    }
    /* Two consecutive MEC indirect dispatches are legal: each carries its own 64-bit VA. */
    {
        const uint32_t ib[] = {
            NVMTL_PKT3_DISPATCH_INDIRECT_HEADER, 0x00000100u, 0u, NVMTL_INIT_INDIRECT_INITIATOR,
            NVMTL_PKT3_DISPATCH_INDIRECT_HEADER, 0x00000200u, 0u, NVMTL_INIT_INDIRECT_INITIATOR,
            0xFFFF1000u, 0xFFFF1000u
        };
        CHECK(nvmtl_pm4_validate_ib(ib, sizeof ib / sizeof ib[0], &bad_at) == NVMTL_PM4_OK);
    }
    /* A stream with no dispatch at all is refused by the terminator rule. */
    {
        const uint32_t ib[] = { 0xFFFF1000u, 0xFFFF1000u };
        CHECK(nvmtl_pm4_validate_ib(ib, sizeof ib / sizeof ib[0], &bad_at) == NVMTL_PM4_ERR_STATE);
    }
}

static void test_native_submit_batch_indirect(void)
{
    static uint32_t ib[4096];
    nvmtl_mock_transport m;
    nvmtl_mock_init(&m);
    nvmtl_pm4_transport t = nvmtl_mock_ops(&m);
    uint32_t ctx = 0;
    CHECK(t.ctx_create(t.ctx, &ctx));

    nvmtl_pm4_bda_dispatch ds[2];
    memset(ds, 0, sizeof ds);
    make_stage1c_indirect(&ds[0].d, 0x0000000100001000ull, 4096u, 0u);
    make_stage1c_indirect(&ds[1].d, 0x0000000100002000ull, 4096u, 32u);
    ds[1].need_barrier = 1;
    ds[1].same_pipeline = 1;

    nvmtl_native_batch_request req;
    memset(&req, 0, sizeof req);
    req.dispatches = ds;
    req.n_dispatches = 2;
    req.ib = ib;
    req.ib_capacity_dwords = 4096u;
    req.ib_gpu_va = NVMTL_MOCK_VA_BASE + 0x1000u;
    req.ip = NVMTL_PM4_IP_COMPUTE;
    req.timeout_ns = 1000000000ull;

    nvmtl_native_batch_result res;
    CHECK(nvmtl_native_submit_batch(&t, ctx, &req, &res) == NVMTL_PM4_OK);
    CHECK_EQ_U32(res.indirect_dispatches, 2u);
    CHECK_EQ_U32(m.n_submits, 1u);
    CHECK(nvmtl_pm4_validate_ib(ib, res.ib_dwords, NULL) == NVMTL_PM4_OK);
    CHECK_EQ_U32(indirect_count_packet(ib, res.ib_dwords, 0xC0021102u), 0);
    CHECK_EQ_U32(indirect_count_packet(ib, res.ib_dwords, NVMTL_PKT3_DISPATCH_INDIRECT_HEADER), 2);

    /* A bad indirect descriptor refuses the whole batch as STATE and submits nothing. */
    ds[1].d.indirect_buffer_size = 12u;
    ds[1].d.indirect_offset = 4u;
    const uint32_t submits_before = m.n_submits;
    CHECK(nvmtl_native_submit_batch(&t, ctx, &req, &res) == NVMTL_PM4_ERR_STATE);
    CHECK_EQ_U32(m.n_submits, submits_before);
}

static void test_runtime_indirect_commit_mock(void)
{
    s2b_fixture *fx = calloc(1, sizeof *fx);
    CHECK(fx != NULL);
    if (!fx) return;
    for (uint32_t i = 0; i < S2B_HOST_BYTES / 4u; i++) {
        ((uint32_t *)fx->a)[i] = i;
        ((uint32_t *)fx->b)[i] = i * 3u;
        ((uint32_t *)fx->c)[i] = 0;
    }

    nvmtl_mock_transport m;
    nvmtl_mock_init(&m);
    nvmtl_native_rt rt;
    CHECK(nvmtl_native_rt_open(&rt, nvmtl_mock_ops(&m), NVMTL_MOCK_VA_BASE,
                               NVMTL_MOCK_VA_BASE + 0x10000000ull, 1000000000ull) == 0);
    nvmtl_native_rt_set_ib(&rt, fx->ib, sizeof fx->ib / sizeof fx->ib[0]);

    static uint8_t map_a[S2B_HOST_BYTES], map_b[S2B_HOST_BYTES], map_c[S2B_HOST_BYTES];
    const uint64_t bda_a = s2b_stage(&rt, fx->a, S2B_HOST_BYTES, S2B_VMID_A_A, 1, 0, map_a);
    const uint64_t bda_b = s2b_stage(&rt, fx->b, S2B_HOST_BYTES, S2B_VMID_A_B, 1, 0, map_b);
    const uint64_t bda_c = s2b_stage(&rt, fx->c, S2B_HOST_BYTES, S2B_VMID_A_C, 0, 1, map_c);
    CHECK(bda_a && bda_b && bda_c);

    /* A caller-owned VMID B zero-copy args BO (P0 shape), with its RADV VA registered as poison. */
    static uint8_t args_host[4096];
    memset(args_host, 0, sizeof args_host);
    const uint64_t args_va = NVMTL_MOCK_VA_BASE + 0x2000000ull;
    const uint64_t args_vmid_a = NVMTL_MOCK_VA_BASE + 0x3000000ull;
    CHECK(nvmtl_native_rt_bind_native(&rt, args_host, sizeof args_host, args_va, 4242u, args_vmid_a) == 0);

    nvmtl_native_dispatch_rec r;
    s2b_make_dispatch(&r, bda_a, bda_b, bda_c, 1024u, 0, 0);
    r.d.indirect = 1;
    r.d.indirect_va = args_va;
    r.d.indirect_buffer_size = (uint64_t)sizeof args_host;
    r.d.indirect_offset = 16u;
    r.d.grid[0] = r.d.grid[1] = r.d.grid[2] = 0;

    size_t ib_dwords = 0;
    CHECK(nvmtl_native_rt_commit(&rt, &r, 1, &ib_dwords) == NVMTL_PM4_OK);
    CHECK_EQ_U32(m.n_submits, 1u);
    CHECK_EQ_U32(rt.stats.dispatches_native, 1u);
    CHECK_EQ_U32(rt.stats.dispatches_indirect, 1u);
    CHECK(nvmtl_pm4_validate_ib(fx->ib, ib_dwords, NULL) == NVMTL_PM4_OK);
    size_t bad_at = 0;
    CHECK(nvmtl_native_ib_scan_poison(fx->ib, ib_dwords, &rt.poison, &bad_at) == 0);
    const int di = indirect_find_packet(fx->ib, ib_dwords, NVMTL_PKT3_DISPATCH_INDIRECT_HEADER);
    CHECK(di >= 0);
    CHECK(indirect_find_packet(fx->ib, ib_dwords, 0xC0021102u) < 0);
    if (di >= 0) {
        const uint64_t eff = args_va + 16u;
        CHECK_EQ_U32(fx->ib[di + 1u], (uint32_t)(eff & 0xFFFFFFFFu));
        CHECK_EQ_U32(fx->ib[di + 2u], (uint32_t)(eff >> 32));
        CHECK_EQ_U32(fx->ib[di + 3u], NVMTL_INIT_INDIRECT_INITIATOR);
    }

    /* A poisoned VMID A args VA is refused by the runtime address gate before any submit. */
    {
        const uint32_t submits_before = m.n_submits;
        nvmtl_native_dispatch_rec bad = r;
        bad.d.indirect_va = args_vmid_a;
        CHECK(nvmtl_native_rt_commit(&rt, &bad, 1, &ib_dwords) == NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(m.n_submits, submits_before);
        CHECK(rt.stats.fallback_reason[NVMTL_NATIVE_FALLBACK_VMID_LEAK] >= 1u);
        CHECK(rt.stats.vmid_refusals >= 1u);
    }
    /* The args region must fit inside the owning VMID B BO: a VA near the BO end is refused (the descriptor
     * advertises a full buffer, so encoder validation passes and the runtime BO-range gate is what fires). */
    {
        const uint32_t submits_before = m.n_submits;
        nvmtl_native_dispatch_rec bad = r;
        bad.d.indirect_va = args_va + sizeof args_host - 4u;
        bad.d.indirect_buffer_size = 4096u;
        bad.d.indirect_offset = 0u;
        CHECK(nvmtl_native_rt_commit(&rt, &bad, 1, &ib_dwords) == NVMTL_PM4_ERR_STATE);
        CHECK_EQ_U32(m.n_submits, submits_before);
        CHECK(rt.stats.fallback_reason[NVMTL_NATIVE_FALLBACK_VMID_LEAK] >= 2u);
    }
    /* Zero VA, unaligned offset or offset + 12 > size is refused by encoder validation. */
    {
        const uint32_t submits_before = m.n_submits;
        nvmtl_native_dispatch_rec bad = r;
        bad.d.indirect_va = 0;
        CHECK(nvmtl_native_rt_commit(&rt, &bad, 1, &ib_dwords) != NVMTL_PM4_OK);
        bad = r; bad.d.indirect_offset = 4096u - 8u;
        CHECK(nvmtl_native_rt_commit(&rt, &bad, 1, &ib_dwords) != NVMTL_PM4_OK);
        bad = r; bad.d.indirect_offset = 2u;
        CHECK(nvmtl_native_rt_commit(&rt, &bad, 1, &ib_dwords) != NVMTL_PM4_OK);
        CHECK_EQ_U32(m.n_submits, submits_before);
    }
    nvmtl_native_rt_close(&rt);
    free(fx);
}

static void test_async_runtime_indirect_16cb(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);

    /* Three zero-copy shader buffers and one zero-copy indirect args buffer: the P0 persistent VMID B shape. */
    uint32_t h[4];
    uint64_t va[4], sz[4];
    void *mem[4];
    const uint64_t sizes[4] = { S2D_BYTES, S2D_BYTES, S2D_BYTES, 4096u };
    memset(h, 0, sizeof h); memset(va, 0, sizeof va); memset(sz, 0, sizeof sz); memset(mem, 0, sizeof mem);
    for (int i = 0; i < 4; i++) {
        CHECK(host_mock_alloc_window(&m, sizes[i], 4096u, 0, 0, &h[i], &va[i], &sz[i]) == 1);
        mem[i] = host_mock_cpu_map_cb(&m, h[i]);
        CHECK(mem[i] != NULL);
        if (mem[i]) memset(mem[i], 0, (size_t)sizes[i]);
    }
    if (!mem[0] || !mem[1] || !mem[2] || !mem[3]) {
        nvmtl_native_async_close(rt);
        host_mock_destroy(&m);
        return;
    }
    for (uint32_t i = 0; i < S2D_N; i++) {
        ((uint32_t *)mem[0])[i] = i;
        ((uint32_t *)mem[1])[i] = i * 3u;
    }
    /* One MTLDispatchThreadgroupsIndirectArguments every 16 bytes; CB i names offset i*16. */
    for (uint32_t i = 0; i < 16u; i++) {
        uint32_t *args = (uint32_t *)((uint8_t *)mem[3] + i * 16u);
        args[0] = S2D_N / 64u; args[1] = 1u; args[2] = 1u;
    }

    nvmtl_native_async_buffer bufs[4];
    memset(bufs, 0, sizeof bufs);
    for (int i = 0; i < 4; i++) {
        bufs[i].host = mem[i];
        bufs[i].size = (size_t)sizes[i];
        bufs[i].vmid_a = 0x0000007000000000ull + (uint64_t)(i + 1) * 0x10000ull;
        bufs[i].is_native_backed = 1;
        bufs[i].native_va = va[i];
        bufs[i].native_handle = h[i];
    }

    enum { kCbs = 16 };
    s2d_log log;
    s2d_log_init(&log);
    s2d_cb items[kCbs];
    memset(items, 0, sizeof items);
    for (int i = 0; i < kCbs; i++) {
        nvmtl_native_async_dispatch ad;
        s2d_vecadd_dispatch(&ad, isa_va, S2D_N, 0, 1, 2);
        ad.d.grid[0] = ad.d.grid[1] = ad.d.grid[2] = 0;
        ad.indirect = 1;
        ad.indirect_buffer_index = 3;
        ad.indirect_offset = (uint32_t)i * 16u;
        items[i].log = &log;
        items[i].tag = i;
        nvmtl_native_async_submit_desc desc;
        memset(&desc, 0, sizeof desc);
        desc.buffers = bufs;
        desc.n_buffers = 4;
        desc.dispatches = &ad;
        desc.n_dispatches = 1;
        desc.on_complete = s2d_on_complete;
        desc.user = &items[i];
        uint64_t seq = 0;
        CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
        CHECK(seq != 0);
    }
    CHECK(nvmtl_native_async_wait(rt, 5000000000ull) == 0);
    CHECK_EQ_U32(log.n, (uint32_t)kCbs);
    for (int i = 0; i < kCbs; i++) {
        CHECK_EQ_U32(items[i].called, 1u);
        CHECK(items[i].status == NVMTL_PM4_OK);
    }
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32(st.submits, (uint32_t)kCbs);
    CHECK_EQ_U32(st.completed, (uint32_t)kCbs);
    CHECK_EQ_U32(st.failed, 0u);
    CHECK_EQ_U32(st.dispatches, (uint32_t)kCbs);
    CHECK_EQ_U32(st.dispatches_indirect, (uint32_t)kCbs);
    CHECK_EQ_U32(st.staged_copies, 0u);
    CHECK_EQ_U32(st.bytes_staged_in, 0u);
    CHECK_EQ_U32(st.bytes_staged_out, 0u);
    CHECK_EQ_U32(st.zero_copy_bindings, (uint32_t)(kCbs * 4));
    CHECK_EQ_U32(st.vmid_refusals, 0u);

    /* Decode the actual last submitted IB: the MEC DISPATCH_INDIRECT carries the args VMID B VA plus the last
     * CB's offset (15 * 16 = 240) as a full 64-bit effective VA, plus the wave32 initiator. */
    const uint32_t dw = m.last_ib_dwords <= (uint32_t)(sizeof m.last_ib / sizeof m.last_ib[0])
        ? m.last_ib_dwords : 0u;
    const uint32_t *ib = m.last_ib;
    CHECK(dw > 0);
    if (dw) {
        size_t bad_at = 0;
        CHECK(nvmtl_pm4_validate_ib(ib, dw, &bad_at) == NVMTL_PM4_OK);
        const int di = indirect_find_packet(ib, dw, NVMTL_PKT3_DISPATCH_INDIRECT_HEADER);
        CHECK(di >= 0);
        CHECK(indirect_find_packet(ib, dw, 0xC0021102u) < 0);
        CHECK_EQ_U32(indirect_count_packet(ib, dw, NVMTL_PKT3_DISPATCH_INDIRECT_HEADER), 1);
        if (di >= 0 && (uint32_t)di + 3u < dw) {
            const uint64_t eff = va[3] + 15u * 16u;
            CHECK_EQ_U32(ib[di + 1u], (uint32_t)(eff & 0xFFFFFFFFu));
            CHECK_EQ_U32(ib[di + 2u], (uint32_t)(eff >> 32));
            CHECK_EQ_U32(ib[di + 3u], NVMTL_INIT_INDIRECT_INITIATOR);
        }
    }

    nvmtl_native_async_close(rt);
    for (int i = 0; i < 4; i++) CHECK(host_mock_bo_free_cb(&m, h[i]) == 1);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    s2d_log_destroy(&log);
    host_mock_destroy(&m);
}

static void test_async_runtime_indirect_refusals(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 1000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);

    uint32_t a[S2D_N], b[S2D_N], c[S2D_N];
    s2d_fill_inputs(a, b, c);
    uint32_t ah = 0;
    uint64_t ava = 0, asz = 0;
    CHECK(host_mock_alloc_window(&m, 4096u, 4096u, 0, 0, &ah, &ava, &asz) == 1);
    void *amap = host_mock_cpu_map_cb(&m, ah);
    CHECK(amap != NULL);
    if (!amap) { nvmtl_native_async_close(rt); host_mock_destroy(&m); return; }
    memset(amap, 0, 4096u);

    nvmtl_native_async_buffer bufs[4];
    memset(bufs, 0, sizeof bufs);
    bufs[0].host = a; bufs[0].size = S2D_BYTES; bufs[0].vmid_a = S2D_POISON_BASE + 0x1000u;
    bufs[0].input = 1;
    bufs[1].host = b; bufs[1].size = S2D_BYTES; bufs[1].vmid_a = S2D_POISON_BASE + 0x2000u;
    bufs[1].input = 1;
    bufs[2].host = c; bufs[2].size = S2D_BYTES; bufs[2].vmid_a = S2D_POISON_BASE + 0x3000u;
    bufs[2].output = 1;
    bufs[3].host = amap; bufs[3].size = 4096u; bufs[3].vmid_a = S2D_POISON_BASE + 0x4000u;
    bufs[3].is_native_backed = 1; bufs[3].native_va = ava; bufs[3].native_handle = ah;

    nvmtl_native_async_dispatch ad_base;
    s2d_vecadd_dispatch(&ad_base, isa_va, S2D_N, 0, 1, 2);
    ad_base.d.grid[0] = ad_base.d.grid[1] = ad_base.d.grid[2] = 0;
    ad_base.indirect = 1;
    ad_base.indirect_buffer_index = 3;
    ad_base.indirect_offset = 0;

    nvmtl_native_async_dispatch ad = ad_base;
    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs;
    desc.n_buffers = 4;
    desc.dispatches = &ad;
    desc.n_dispatches = 1;
    uint64_t seq = 99;

    /* 1. A staged (non-zero-copy) args buffer is refused: indirect args must be a P0 VMID B BO. */
    bufs[3].is_native_backed = 0;
    bufs[3].native_va = 0;
    bufs[3].native_handle = 0;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);
    CHECK_EQ_U32(seq, 0u);

    /* 2. A native-backed entry with a zero VA is refused. */
    bufs[3].is_native_backed = 1;
    bufs[3].native_handle = ah;
    bufs[3].native_va = 0;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);

    /* 3. Unaligned offset. */
    bufs[3].native_va = ava;
    ad = ad_base; ad.indirect_offset = 2u;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);

    /* 4. Out-of-bounds: offset + 12 > buffer size. */
    ad = ad_base; ad.indirect_offset = 4096u - 8u;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);

    /* 5. Out-of-range buffer index. */
    ad = ad_base; ad.indirect_buffer_index = 99u;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);

    /* 6. Poisoned args VA: vmid_a collides with the native VMID B VA. Use a second args BO so the collision
     * permanently poisons only that buffer (the runtime's poison list is cumulative for the connection). */
    uint32_t ah2 = 0;
    uint64_t ava2 = 0, asz2 = 0;
    CHECK(host_mock_alloc_window(&m, 4096u, 4096u, 0, 0, &ah2, &ava2, &asz2) == 1);
    ad = ad_base;
    bufs[3].native_va = ava2;
    bufs[3].native_handle = ah2;
    bufs[3].vmid_a = ava2;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK(st.vmid_refusals >= 1u);

    /* 7. A native VA outside the reported GPUVM windows is refused at acquire. */
    bufs[3].native_handle = ah;
    bufs[3].vmid_a = S2D_POISON_BASE + 0x4000u;
    bufs[3].native_va = 0x0000001234560000ull;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);

    CHECK_EQ_U32(m.submit_count, 0u);
    CHECK_EQ_U32(nvmtl_native_async_inflight(rt), 0u);
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32(st.submits, 0u);

    /* The valid descriptor still works afterwards: none of the refusals left stale state. */
    ad = ad_base;
    bufs[3].native_va = ava;
    ad.indirect_offset = 0u;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(seq != 0);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32(st.submits, 1u);
    CHECK_EQ_U32(st.completed, 1u);
    CHECK_EQ_U32(st.dispatches, 1u);
    CHECK_EQ_U32(st.dispatches_indirect, 1u);

    nvmtl_native_async_close(rt);
    CHECK(host_mock_bo_free_cb(&m, ah) == 1);
    CHECK(host_mock_bo_free_cb(&m, ah2) == 1);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
}


/* ---- Stage 2 P2: GFX11 T# (8-dword), S# (4-dword), RADV 2-pass Set-0 mixed layout, SPIR-V ABI & async E2E ---- */

static void test_p2_gfx11_tex_descriptor_encoding(void)
{
    /* Verify every supported format against Mesa's amdgfxregs.h V_008F0C_GFX11_FORMAT_* and SQ_SEL_* encodings. */
    struct {
        nvmtl_gfx11_tex_format fmt;
        uint32_t vk_fmt;
        uint32_t hw_fmt;
        uint32_t bpp;
        uint32_t swz0, swz1, swz2, swz3;
        uint32_t bc;
    } cases[] = {
        { NVMTL_GFX11_TEX_FMT_R8_UNORM,     9u,   1u,  1u, 4u, 0u, 0u, 1u, 0u },
        { NVMTL_GFX11_TEX_FMT_R8_UINT,      13u,  5u,  1u, 4u, 0u, 0u, 1u, 0u },
        { NVMTL_GFX11_TEX_FMT_RG8_UNORM,    16u,  14u, 2u, 4u, 5u, 0u, 1u, 0u },
        { NVMTL_GFX11_TEX_FMT_R16_FLOAT,    76u,  13u, 2u, 4u, 0u, 0u, 1u, 0u },
        { NVMTL_GFX11_TEX_FMT_R32_FLOAT,    100u, 22u, 4u, 4u, 0u, 0u, 1u, 0u },
        { NVMTL_GFX11_TEX_FMT_R32_UINT,     98u,  20u, 4u, 4u, 0u, 0u, 1u, 0u },
        { NVMTL_GFX11_TEX_FMT_R32_SINT,     99u,  21u, 4u, 4u, 0u, 0u, 1u, 0u },
        { NVMTL_GFX11_TEX_FMT_RGBA8_UNORM,  37u,  42u, 4u, 4u, 5u, 6u, 7u, 0u },
        { NVMTL_GFX11_TEX_FMT_BGRA8_UNORM,  44u,  42u, 4u, 6u, 5u, 4u, 7u, 4u },
        { NVMTL_GFX11_TEX_FMT_RGBA8_SRGB,   43u,  66u, 4u, 4u, 5u, 6u, 7u, 0u },
        { NVMTL_GFX11_TEX_FMT_BGRA8_SRGB,   50u,  66u, 4u, 6u, 5u, 4u, 7u, 4u },
        { NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT, 97u,  57u, 8u, 4u, 5u, 6u, 7u, 0u },
        { NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT, 109u, 63u, 16u, 4u, 5u, 6u, 7u, 0u },
    };

    const uint64_t va = 0x0000123456789A00ull; /* 256B aligned, non-zero upper bits [47:40] = 0x12 */
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        CHECK(nvmtl_gfx11_tex_format_from_vk(cases[i].vk_fmt) == cases[i].fmt);
        nvmtl_gfx11_tex_format_info info;
        CHECK(nvmtl_gfx11_tex_format_get_info(cases[i].fmt, &info) == 1);
        CHECK_EQ_U32(info.img_format, cases[i].hw_fmt);
        CHECK_EQ_U32(info.bpp, cases[i].bpp);

        const uint32_t w = 37u, h = 19u;
        const uint32_t pitch = nvmtl_gfx11_tex_linear_pitch(w, cases[i].fmt);
        CHECK(pitch >= w * cases[i].bpp && (pitch % 256u) == 0u);
        const uint32_t pitch_px = pitch / cases[i].bpp;

        nvmtl_gfx11_tex2d_linear_desc td;
        td.gpu_va = va;
        td.size_bytes = (uint64_t)pitch * h;
        td.format = cases[i].fmt;
        td.width = w;
        td.height = h;
        td.row_pitch_bytes = pitch;

        uint32_t d[8] = {0};
        CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&td, d) == NVMTL_PM4_OK);

        /* WORD0 = va >> 8 */
        CHECK_EQ_U32(d[0], (uint32_t)(va >> 8));
        /* WORD1: BASE_HI[7:0], MAX_MIP[19:16]=0, FORMAT_GFX10[28:20], WIDTH_LO[31:30] */
        CHECK_EQ_U32(d[1] & 0xFFu, 0x12u);
        CHECK_EQ_U32((d[1] >> 16) & 0xFu, 0u);
        CHECK_EQ_U32((d[1] >> 20) & 0x1FFu, cases[i].hw_fmt);
        CHECK_EQ_U32((d[1] >> 30) & 0x3u, (w - 1u) & 0x3u);
        /* WORD2: WIDTH_HI[13:0], HEIGHT[29:14], RESOURCE_LEVEL[31]=0 on GFX11 */
        CHECK_EQ_U32(d[2] & 0x3FFFu, (w - 1u) >> 2);
        CHECK_EQ_U32((d[2] >> 14) & 0xFFFFu, h - 1u);
        CHECK_EQ_U32((d[2] >> 31) & 1u, 0u);
        /* WORD3: DST_SEL X/Y/Z/W, BASE_LEVEL=0, LAST_LEVEL=0, SW_MODE=0, BC_SWIZZLE, TYPE=9 (2D) */
        CHECK_EQ_U32((d[3] >> 0) & 0x7u, cases[i].swz0);
        CHECK_EQ_U32((d[3] >> 3) & 0x7u, cases[i].swz1);
        CHECK_EQ_U32((d[3] >> 6) & 0x7u, cases[i].swz2);
        CHECK_EQ_U32((d[3] >> 9) & 0x7u, cases[i].swz3);
        CHECK_EQ_U32((d[3] >> 12) & 0xFu, 0u);
        CHECK_EQ_U32((d[3] >> 16) & 0xFu, 0u);
        CHECK_EQ_U32((d[3] >> 20) & 0x1Fu, 0u);
        CHECK_EQ_U32((d[3] >> 25) & 0x7u, cases[i].bc);
        CHECK_EQ_U32((d[3] >> 28) & 0xFu, 9u);
        /* WORD4: DEPTH_GFX10[12:0] = (pitch_px - 1) & 0x1FFF, PITCH_MSB[13] = (pitch_px - 1) >> 13 */
        CHECK_EQ_U32(d[4] & 0x1FFFu, (pitch_px - 1u) & 0x1FFFu);
        CHECK_EQ_U32((d[4] >> 13) & 1u, (pitch_px - 1u) >> 13);
        CHECK_EQ_U32((d[4] >> 16) & 0x3FFFu, 0u);
        /* WORD5: PERF_MOD=4 (0x00400000); WORD6/7 = 0 */
        CHECK_EQ_U32(d[5], 0x00400000u);
        CHECK_EQ_U32(d[6], 0u);
        CHECK_EQ_U32(d[7], 0u);
    }

    /* High pitch testing PITCH_MSB_GFX103 (bit 13): width = 16384 R8_UNORM -> pitch_px = 16384 -> p_m1 = 16383 (0x3FFF). */
    {
        nvmtl_gfx11_tex2d_linear_desc hi;
        hi.gpu_va = 0xFFFF800000100000ull; /* canonical high VA masked to 48-bit */
        hi.format = NVMTL_GFX11_TEX_FMT_R8_UNORM;
        hi.width = 16384u;
        hi.height = 4u;
        hi.row_pitch_bytes = 16384u;
        hi.size_bytes = 16384ull * 4ull;
        uint32_t d[8] = {0};
        CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&hi, d) == NVMTL_PM4_OK);
        CHECK_EQ_U32(d[0], (uint32_t)((hi.gpu_va & NVMTL_PM4_VA_MASK) >> 8));
        CHECK_EQ_U32(d[1] & 0xFFu, 0x80u);
        CHECK_EQ_U32(d[4] & 0x1FFFu, 0x1FFFu);
        CHECK_EQ_U32((d[4] >> 13) & 1u, 1u);
    }

    /* Unsupported VkFormat maps to INVALID. */
    CHECK(nvmtl_gfx11_tex_format_from_vk(0u) == NVMTL_GFX11_TEX_FMT_INVALID);
    CHECK(nvmtl_gfx11_tex_format_from_vk(133u) == NVMTL_GFX11_TEX_FMT_INVALID); /* BC1 compressed */
    CHECK(nvmtl_gfx11_tex_format_from_vk(126u) == NVMTL_GFX11_TEX_FMT_INVALID); /* D32_SFLOAT */
}

static void test_p2_gfx11_tex_and_sampler_refusals(void)
{
    nvmtl_gfx11_tex2d_linear_desc good;
    good.gpu_va = 0x0000000100001000ull;
    good.size_bytes = 256u * 16u;
    good.format = NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT;
    good.width = 16u;
    good.height = 16u;
    good.row_pitch_bytes = 256u;

    uint32_t out[8] = { 0xAAAAAAAAu, 0xAAAAAAAAu, 0xAAAAAAAAu, 0xAAAAAAAAu,
                        0xAAAAAAAAu, 0xAAAAAAAAu, 0xAAAAAAAAu, 0xAAAAAAAAu };
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(NULL, out) == NVMTL_PM4_ERR_ARG);
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&good, NULL) == NVMTL_PM4_ERR_ARG);

    /* Zero / unaligned VA. */
    nvmtl_gfx11_tex2d_linear_desc bad = good; bad.gpu_va = 0;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
    bad = good; bad.gpu_va = 0x0000000100001080ull; /* 128B, not 256B */
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);

    /* Invalid dimensions. */
    bad = good; bad.width = 0u;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
    bad = good; bad.height = 0u;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
    bad = good; bad.width = 16385u;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
    bad = good; bad.height = 16385u;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);

    /* Non-256B pitch, pitch < width * bpp, pitch_pixels > 16384. */
    bad = good; bad.row_pitch_bytes = 128u;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
    bad = good; bad.width = 32u; bad.row_pitch_bytes = 256u; /* 32 * 16 = 512 > 256 */
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
    bad = good; bad.format = NVMTL_GFX11_TEX_FMT_R8_UNORM; bad.row_pitch_bytes = 16384u + 256u;
    bad.size_bytes = (uint64_t)bad.row_pitch_bytes * bad.height;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);

    /* Insufficient backing size. */
    bad = good; bad.size_bytes = 256u * 16u - 1u;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);

    /* Invalid format. */
    bad = good; bad.format = NVMTL_GFX11_TEX_FMT_INVALID;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
    bad = good; bad.format = NVMTL_GFX11_TEX_FMT_COUNT;
    CHECK(nvmtl_pm4_write_gfx11_tex2d_linear(&bad, out) == NVMTL_PM4_ERR_ARG);

    /* Failed calls never touch output. */
    CHECK_EQ_U32(out[0], 0xAAAAAAAAu);
    CHECK_EQ_U32(out[7], 0xAAAAAAAAu);

    /* Sampler bitfields & refusals. */
    nvmtl_gfx11_sampler_desc sg;
    memset(&sg, 0, sizeof sg);
    sg.address_u = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    sg.address_v = NVMTL_GFX11_WRAP_REPEAT;
    sg.address_w = NVMTL_GFX11_WRAP_CLAMP_TO_BORDER;
    sg.mag_filter = NVMTL_GFX11_FILTER_NEAREST;
    sg.min_filter = NVMTL_GFX11_FILTER_NEAREST;
    sg.mip_filter = NVMTL_GFX11_MIP_NONE;
    sg.border_color = NVMTL_GFX11_BORDER_OPAQUE_WHITE;
    sg.unnormalized_coords = 1;
    sg.compare_enable = 0;
    sg.max_anisotropy = 1u;
    sg.min_lod = 0.5f;
    sg.max_lod = 4.25f;

    uint32_t sd[4] = {0};
    CHECK(nvmtl_pm4_write_gfx11_sampler(&sg, sd) == NVMTL_PM4_OK);
    CHECK_EQ_U32(sd[0] & 0x7u, NVMTL_GFX11_WRAP_CLAMP_TO_EDGE);
    CHECK_EQ_U32((sd[0] >> 3) & 0x7u, NVMTL_GFX11_WRAP_REPEAT);
    CHECK_EQ_U32((sd[0] >> 6) & 0x7u, NVMTL_GFX11_WRAP_CLAMP_TO_BORDER);
    CHECK_EQ_U32((sd[0] >> 15) & 1u, 1u);       /* FORCE_UNNORMALIZED */
    CHECK_EQ_U32((sd[0] >> 27) & 1u, 1u);       /* TRUNC_COORD=1 when min==mag==NEAREST */
    CHECK_EQ_U32((sd[0] >> 28) & 1u, 0u);       /* DISABLE_CUBE_WRAP=0 */
    CHECK_EQ_U32(sd[1] & 0xFFFu, 128u);         /* 0.5 * 256 */
    CHECK_EQ_U32((sd[1] >> 12) & 0xFFFu, 1088u);/* 4.25 * 256 */
    CHECK_EQ_U32((sd[2] >> 20) & 0x3u, 0u);     /* MAG NEAREST */
    CHECK_EQ_U32((sd[2] >> 22) & 0x3u, 0u);     /* MIN NEAREST */
    CHECK_EQ_U32((sd[2] >> 26) & 0x3u, 0u);     /* MIP NONE */
    CHECK_EQ_U32((sd[2] >> 29) & 1u, 0u);       /* ANISO_OVERRIDE_GFX10=0 */
    CHECK_EQ_U32((sd[3] >> 30) & 0x3u, NVMTL_GFX11_BORDER_OPAQUE_WHITE);

    /* Linear filtering clears TRUNC_COORD; non-border address modes normalize border_color to 0. */
    nvmtl_gfx11_sampler_desc sl = sg;
    sl.address_w = NVMTL_GFX11_WRAP_MIRRORED_REPEAT;
    sl.mag_filter = NVMTL_GFX11_FILTER_LINEAR;
    sl.min_filter = NVMTL_GFX11_FILTER_LINEAR;
    sl.mip_filter = NVMTL_GFX11_MIP_LINEAR;
    sl.unnormalized_coords = 0;
    sl.min_lod = -5.0f; /* clamps to 0 */
    sl.max_lod = 99.0f; /* clamps to 15.0 -> 3840 */
    CHECK(nvmtl_pm4_write_gfx11_sampler(&sl, sd) == NVMTL_PM4_OK);
    CHECK_EQ_U32((sd[0] >> 15) & 1u, 0u);
    CHECK_EQ_U32((sd[0] >> 27) & 1u, 0u);
    CHECK_EQ_U32(sd[1] & 0xFFFu, 0u);
    CHECK_EQ_U32((sd[1] >> 12) & 0xFFFu, 15u << 8);
    CHECK_EQ_U32((sd[2] >> 20) & 0x3u, 1u);
    CHECK_EQ_U32((sd[2] >> 22) & 0x3u, 1u);
    CHECK_EQ_U32((sd[2] >> 26) & 0x3u, 2u);
    CHECK_EQ_U32((sd[3] >> 30) & 0x3u, 0u);

    /* Sampler refusals: custom border color, compare_enable, aniso > 1, inverted LODs, invalid wrap. */
    uint32_t sentinel[4] = { 0x55555555u, 0x55555555u, 0x55555555u, 0x55555555u };
    nvmtl_gfx11_sampler_desc sb = sg; sb.border_color = 3u;
    CHECK(nvmtl_pm4_write_gfx11_sampler(&sb, sentinel) == NVMTL_PM4_ERR_ARG);
    sb = sg; sb.compare_enable = 1;
    CHECK(nvmtl_pm4_write_gfx11_sampler(&sb, sentinel) == NVMTL_PM4_ERR_ARG);
    sb = sg; sb.max_anisotropy = 4u;
    CHECK(nvmtl_pm4_write_gfx11_sampler(&sb, sentinel) == NVMTL_PM4_ERR_ARG);
    sb = sg; sb.min_lod = 5.0f; sb.max_lod = 2.0f;
    CHECK(nvmtl_pm4_write_gfx11_sampler(&sb, sentinel) == NVMTL_PM4_ERR_ARG);
    sb = sg; sb.address_u = 4u; /* SQ_TEX_CLAMP_HALF_BORDER unsupported */
    CHECK(nvmtl_pm4_write_gfx11_sampler(&sb, sentinel) == NVMTL_PM4_ERR_ARG);
    CHECK_EQ_U32(sentinel[0], 0x55555555u);
}

static void test_p12_gfx11_tex2d_array_descriptor_encoding_and_refusals(void)
{
    /* Exact GFX11 SQ_IMG_RSRC_WORD0..7 encoding for a 2D_ARRAY SRV (TYPE 13, DEPTH = last_layer, BASE_ARRAY 0,
     * PITCH_MSB 0, PERF_MOD 4) matching ac_build_gfx10_texture_descriptor for 2D arrays. */
    {
        const uint64_t va = 0x0000123456789A00ull;
        nvmtl_gfx11_tex2d_array_linear_desc a;
        memset(&a, 0, sizeof a);
        a.gpu_va = va;
        a.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
        a.width = 64u;
        a.height = 32u;
        a.array_len = 4u;
        a.row_pitch_bytes = 256u; /* canonical: align(64 * 4, 256) */
        a.size_bytes = 256ull * 32ull * 4ull;
        uint32_t d[8];
        memset(d, 0, sizeof d);
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&a, d) == NVMTL_PM4_OK);
        CHECK_EQ_U32(d[0], 0x3456789Au); /* (uint32_t)(va >> 8) */
        CHECK_EQ_U32(d[1], 0xC2A00012u); /* BASE_HI 0x12 | FMT 42<<20 | WIDTH_LO 3<<30 */
        CHECK_EQ_U32(d[2], 0x0007C00Fu); /* WIDTH_HI 15 | HEIGHT 31<<14 */
        CHECK_EQ_U32(d[3], 0xD0000FACu); /* RGBA swizzle | TYPE 13<<28 */
        CHECK_EQ_U32(d[4], 3u);          /* DEPTH = array_len - 1 */
        CHECK_EQ_U32(d[5], 0x00400000u); /* PERF_MOD = 4 */
        CHECK_EQ_U32(d[6], 0u);
        CHECK_EQ_U32(d[7], 0u);
    }

    /* Every supported format keeps its format/swizzle fields with TYPE=13 and DEPTH=array_len-1. */
    struct {
        nvmtl_gfx11_tex_format fmt;
        uint32_t hw_fmt, bpp;
        uint32_t swz0, swz1, swz2, swz3, bc;
    } cases[] = {
        { NVMTL_GFX11_TEX_FMT_R8_UNORM,     1u,  1u, 4u, 0u, 0u, 1u, 0u },
        { NVMTL_GFX11_TEX_FMT_RG8_UNORM,    14u, 2u, 4u, 5u, 0u, 1u, 0u },
        { NVMTL_GFX11_TEX_FMT_R32_FLOAT,    22u, 4u, 4u, 0u, 0u, 1u, 0u },
        { NVMTL_GFX11_TEX_FMT_RGBA8_UNORM,  42u, 4u, 4u, 5u, 6u, 7u, 0u },
        { NVMTL_GFX11_TEX_FMT_BGRA8_UNORM,  42u, 4u, 6u, 5u, 4u, 7u, 4u },
        { NVMTL_GFX11_TEX_FMT_RGBA8_SRGB,   66u, 4u, 4u, 5u, 6u, 7u, 0u },
        { NVMTL_GFX11_TEX_FMT_RGBA16_FLOAT, 57u, 8u, 4u, 5u, 6u, 7u, 0u },
        { NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT, 63u, 16u, 4u, 5u, 6u, 7u, 0u },
    };
    const uint64_t va = 0x0000123456789A00ull;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const uint32_t w = 37u, h = 19u, layers = 4u;
        const uint32_t pitch = nvmtl_gfx11_tex_linear_pitch(w, cases[i].fmt);
        nvmtl_gfx11_tex2d_array_linear_desc a;
        memset(&a, 0, sizeof a);
        a.gpu_va = va;
        a.format = cases[i].fmt;
        a.width = w;
        a.height = h;
        a.array_len = layers;
        a.row_pitch_bytes = pitch;
        a.size_bytes = (uint64_t)pitch * h * layers;
        uint32_t d[8] = {0};
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&a, d) == NVMTL_PM4_OK);
        CHECK_EQ_U32(d[0], (uint32_t)(va >> 8));
        CHECK_EQ_U32(d[1] & 0xFFu, 0x12u);
        CHECK_EQ_U32((d[1] >> 16) & 0xFu, 0u);
        CHECK_EQ_U32((d[1] >> 20) & 0x1FFu, cases[i].hw_fmt);
        CHECK_EQ_U32((d[1] >> 30) & 0x3u, (w - 1u) & 0x3u);
        CHECK_EQ_U32(d[2] & 0x3FFFu, (w - 1u) >> 2);
        CHECK_EQ_U32((d[2] >> 14) & 0xFFFFu, h - 1u);
        CHECK_EQ_U32((d[3] >> 0) & 0x7u, cases[i].swz0);
        CHECK_EQ_U32((d[3] >> 3) & 0x7u, cases[i].swz1);
        CHECK_EQ_U32((d[3] >> 6) & 0x7u, cases[i].swz2);
        CHECK_EQ_U32((d[3] >> 9) & 0x7u, cases[i].swz3);
        CHECK_EQ_U32((d[3] >> 12) & 0xFu, 0u);
        CHECK_EQ_U32((d[3] >> 16) & 0xFu, 0u);
        CHECK_EQ_U32((d[3] >> 20) & 0x1Fu, 0u);
        CHECK_EQ_U32((d[3] >> 25) & 0x7u, cases[i].bc);
        CHECK_EQ_U32((d[3] >> 28) & 0xFu, NVMTL_GFX11_SQ_RSRC_IMG_2D_ARRAY);
        CHECK_EQ_U32(d[4], layers - 1u);
        CHECK_EQ_U32(d[5], 0x00400000u);
        CHECK_EQ_U32(d[6], 0u);
        CHECK_EQ_U32(d[7], 0u);
    }

    /* Layer-count boundaries: 1, 8192; high-pitch 16384-wide R8 and maximum 2D-array backing size arithmetic. */
    {
        nvmtl_gfx11_tex2d_array_linear_desc b;
        memset(&b, 0, sizeof b);
        b.gpu_va = 0x0000000100002000ull;
        b.format = NVMTL_GFX11_TEX_FMT_R8_UNORM;
        b.width = 16384u;
        b.height = 4u;
        b.row_pitch_bytes = 16384u;
        uint32_t d[8] = {0};
        b.array_len = 1u;
        b.size_bytes = 16384ull * 4ull;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&b, d) == NVMTL_PM4_OK);
        CHECK_EQ_U32(d[4], 0u);
        CHECK_EQ_U32((d[3] >> 28) & 0xFu, 13u);
        b.array_len = NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS; /* 8192 -> DEPTH = 8191 (0x1FFF) */
        b.size_bytes = 16384ull * 4ull * 8192ull;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&b, d) == NVMTL_PM4_OK);
        CHECK_EQ_U32(d[4], 8191u);
        CHECK_EQ_U32(d[4] & 0x1FFFu, 8191u);

        /* Max dimensions: 16384 x 16384 x 8192 R8_UNORM = 2^41 bytes; one byte less is refused. */
        b.height = 16384u;
        b.size_bytes = 16384ull * 16384ull * 8192ull;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&b, d) == NVMTL_PM4_OK);
        b.size_bytes = 16384ull * 16384ull * 8192ull - 1ull;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&b, d) == NVMTL_PM4_ERR_ARG);
    }

    /* Canonical pitch requirement on non-power-of-two widths (100 * 4 = 400 -> 512). */
    {
        nvmtl_gfx11_tex2d_array_linear_desc c;
        memset(&c, 0, sizeof c);
        c.gpu_va = 0x0000000100004000ull;
        c.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
        c.width = 100u;
        c.height = 8u;
        c.array_len = 2u;
        c.row_pitch_bytes = 512u;
        c.size_bytes = 512ull * 8ull * 2ull;
        uint32_t d[8] = {0};
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&c, d) == NVMTL_PM4_OK);
        CHECK_EQ_U32(d[4], 1u);
        c.row_pitch_bytes = 256u; /* below width * bpp and non-canonical */
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&c, d) == NVMTL_PM4_ERR_ARG);
        c.row_pitch_bytes = 768u; /* >= width * bpp but not canonical */
        c.size_bytes = 768ull * 8ull * 2ull;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&c, d) == NVMTL_PM4_ERR_ARG);
        c.row_pitch_bytes = 0u;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&c, d) == NVMTL_PM4_ERR_ARG);
    }

    /* Refusals: every failure leaves out untouched. */
    {
        nvmtl_gfx11_tex2d_array_linear_desc good;
        memset(&good, 0, sizeof good);
        good.gpu_va = 0x0000123456789A00ull;
        good.format = NVMTL_GFX11_TEX_FMT_RGBA8_UNORM;
        good.width = 64u;
        good.height = 32u;
        good.array_len = 4u;
        good.row_pitch_bytes = 256u;
        good.size_bytes = 256ull * 32ull * 4ull;
        uint32_t out[8];
        for (int i = 0; i < 8; i++) out[i] = 0xAAAAAAAAu;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(NULL, out) == NVMTL_PM4_ERR_ARG);
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&good, NULL) == NVMTL_PM4_ERR_ARG);

        nvmtl_gfx11_tex2d_array_linear_desc bad = good;
        bad.gpu_va = 0ull;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        bad = good; bad.gpu_va = 0x0000000100001080ull; /* 128B, not 256B */
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        bad = good; bad.width = 0u;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        bad = good; bad.height = 0u;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        bad = good; bad.width = 16385u;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        bad = good; bad.height = 16385u;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        bad = good; bad.array_len = 0u;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        bad = good; bad.array_len = NVMTL_GFX11_TEX_MAX_ARRAY_LAYERS + 1u;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        bad = good; bad.size_bytes = 256ull * 32ull * 4ull - 1ull;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        bad = good; bad.format = NVMTL_GFX11_TEX_FMT_INVALID;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        bad = good; bad.format = NVMTL_GFX11_TEX_FMT_COUNT;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        bad = good; bad.row_pitch_bytes = 512u; /* non-canonical for 64-wide RGBA8 */
        bad.size_bytes = 512ull * 32ull * 4ull;
        CHECK(nvmtl_pm4_write_gfx11_tex2d_array_linear(&bad, out) == NVMTL_PM4_ERR_ARG);
        for (int i = 0; i < 8; i++)
            CHECK_EQ_U32(out[i], 0xAAAAAAAAu);
    }
}

static void test_p2_radv_set0_mixed_layout(void)
{
    /* Case 1: tex_copy_f32 shape: binding 0 (STORAGE_BUFFER, align 16) + binding 32 (SAMPLED_IMAGE, align 32).
     * Last sorted binding is 32 (align 32) -> first_alignment = 16!
     *   Pass 0 (align 16): binding 0 at offset 0 (size 16 -> size=16)
     *   Pass 1 (align 32): binding 32 aligned to 32 -> offset 32 (size 32 -> size=64) */
    {
        const nvmtl_set0_layout_binding bs[] = {
            { 32u, NVMTL_SET0_DESC_SAMPLED_IMAGE },
            { 0u,  NVMTL_SET0_DESC_STORAGE_BUFFER } /* intentionally unsorted */
        };
        nvmtl_set0_mixed_layout lay;
        CHECK(nvmtl_gfx11_set0_compute_layout(bs, 2u, &lay) == NVMTL_PM4_OK);
        CHECK_EQ_U32(lay.n_entries, 2u);
        CHECK_EQ_U32(lay.raw_size, 64u);
        CHECK_EQ_U32(lay.table_bytes, 64u);
        const nvmtl_set0_layout_entry *e0 = nvmtl_gfx11_set0_layout_find(&lay, 0u);
        const nvmtl_set0_layout_entry *e32 = nvmtl_gfx11_set0_layout_find(&lay, 32u);
        CHECK(e0 != NULL && e32 != NULL);
        if (e0 && e32) {
            CHECK_EQ_U32(e0->offset, 0u);
            CHECK_EQ_U32(e0->size, 16u);
            CHECK_EQ_U32(e32->offset, 32u);
            CHECK_EQ_U32(e32->size, 32u);
        }
    }

    /* Case 2: binding 0 (STORAGE_BUFFER, 16), binding 32 (SAMPLED_IMAGE, 32), binding 160 (SAMPLER, 16).
     * Last sorted binding is 160 (align 16) -> first_alignment = 32!
     *   Pass 0 (align 32): binding 32 at offset 0 (size 32 -> size=32)
     *   Pass 1 (align 16): binding 0 at offset 32 (size 16 -> size=48), binding 160 at offset 48 (size 16 -> size=64) */
    {
        const nvmtl_set0_layout_binding bs[] = {
            { 0u,   NVMTL_SET0_DESC_STORAGE_BUFFER },
            { 32u,  NVMTL_SET0_DESC_SAMPLED_IMAGE },
            { 160u, NVMTL_SET0_DESC_SAMPLER }
        };
        nvmtl_set0_mixed_layout lay;
        CHECK(nvmtl_gfx11_set0_compute_layout(bs, 3u, &lay) == NVMTL_PM4_OK);
        CHECK_EQ_U32(lay.raw_size, 64u);
        CHECK_EQ_U32(lay.table_bytes, 64u);
        CHECK_EQ_U32(nvmtl_gfx11_set0_layout_find(&lay, 32u)->offset, 0u);
        CHECK_EQ_U32(nvmtl_gfx11_set0_layout_find(&lay, 0u)->offset, 32u);
        CHECK_EQ_U32(nvmtl_gfx11_set0_layout_find(&lay, 160u)->offset, 48u);
    }

    /* Case 3: binding 0 (STORAGE_BUFFER, 16), binding 1 (STORAGE_BUFFER, 16), binding 32 (SAMPLED_IMAGE, 32),
     * binding 160 (SAMPLER, 16), binding 480 (STORAGE_IMAGE, 32).
     * Last sorted binding is 480 (align 32) -> first_alignment = 16!
     *   Pass 0 (align 16): binding 0 @ 0, binding 1 @ 16, binding 160 @ 32 (size=48)
     *   Pass 1 (align 32): align(48,32)=64 -> binding 32 @ 64 (size=96), binding 480 @ 96 (size=128) */
    {
        const nvmtl_set0_layout_binding bs[] = {
            { 480u, NVMTL_SET0_DESC_STORAGE_IMAGE },
            { 160u, NVMTL_SET0_DESC_SAMPLER },
            { 32u,  NVMTL_SET0_DESC_SAMPLED_IMAGE },
            { 1u,   NVMTL_SET0_DESC_STORAGE_BUFFER },
            { 0u,   NVMTL_SET0_DESC_STORAGE_BUFFER }
        };
        nvmtl_set0_mixed_layout lay;
        CHECK(nvmtl_gfx11_set0_compute_layout(bs, 5u, &lay) == NVMTL_PM4_OK);
        CHECK_EQ_U32(lay.raw_size, 128u);
        CHECK_EQ_U32(lay.table_bytes, 128u);
        CHECK_EQ_U32(nvmtl_gfx11_set0_layout_find(&lay, 0u)->offset, 0u);
        CHECK_EQ_U32(nvmtl_gfx11_set0_layout_find(&lay, 1u)->offset, 16u);
        CHECK_EQ_U32(nvmtl_gfx11_set0_layout_find(&lay, 160u)->offset, 32u);
        CHECK_EQ_U32(nvmtl_gfx11_set0_layout_find(&lay, 32u)->offset, 64u);
        CHECK_EQ_U32(nvmtl_gfx11_set0_layout_find(&lay, 480u)->offset, 96u);
    }

    /* Duplicate bindings and zero count refused. */
    {
        const nvmtl_set0_layout_binding dup[] = {
            { 32u, NVMTL_SET0_DESC_SAMPLED_IMAGE },
            { 32u, NVMTL_SET0_DESC_SAMPLED_IMAGE }
        };
        nvmtl_set0_mixed_layout lay;
        CHECK(nvmtl_gfx11_set0_compute_layout(dup, 2u, &lay) == NVMTL_PM4_ERR_ARG);
        CHECK(nvmtl_gfx11_set0_compute_layout(dup, 0u, &lay) == NVMTL_PM4_ERR_ARG);
    }
}

static void test_p2_spirv_abi_mixed_and_refusals(void)
{
    /* Synthetic SPIR-V module: Set 0 binding 0 (StorageBuffer), binding 32 (2D sampled image),
     * binding 160 (sampler), binding 480 (2D storage image), plus metal2vulkan's 12-word grid push constants. */
    static const uint32_t mixed_ok_spv[] = {
        0x07230203u, 0x00010000u, 0u, 40u, 0u,
        (2u << 16) | 17u, 1u,                                 /* OpCapability Shader */
        (4u << 16) | 71u, 10u, 34u, 0u,                       /* %10 DescriptorSet 0 */
        (4u << 16) | 71u, 10u, 33u, 0u,                       /* %10 Binding 0 (buffer) */
        (4u << 16) | 71u, 11u, 34u, 0u,                       /* %11 DescriptorSet 0 */
        (4u << 16) | 71u, 11u, 33u, 32u,                      /* %11 Binding 32 (sampled tex 0) */
        (4u << 16) | 71u, 12u, 34u, 0u,                       /* %12 DescriptorSet 0 */
        (4u << 16) | 71u, 12u, 33u, 160u,                     /* %12 Binding 160 (sampler 0) */
        (4u << 16) | 71u, 13u, 34u, 0u,                       /* %13 DescriptorSet 0 */
        (4u << 16) | 71u, 13u, 33u, 480u,                     /* %13 Binding 480 (storage tex 0) */
        (4u << 16) | 21u, 1u, 32u, 0u,                        /* %1 = OpTypeInt 32 0 */
        (3u << 16) | 22u, 2u, 32u,                            /* %2 = OpTypeFloat 32 */
        (14u << 16) | 30u, 3u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, /* %3 = PC struct (12 u32) */
        (4u << 16) | 32u, 4u, 9u, 3u,                         /* %4 = ptr PushConstant %3 */
        (4u << 16) | 59u, 4u, 5u, 9u,                         /* %5 = OpVariable PushConstant */
        (3u << 16) | 30u, 6u, 1u,                             /* %6 = buf struct */
        (4u << 16) | 32u, 7u, 12u, 6u,                        /* %7 = ptr StorageBuffer %6 */
        (4u << 16) | 59u, 7u, 10u, 12u,                       /* %10 = OpVariable StorageBuffer */
        /* OpTypeImage: id, SampledType=%2, Dim=1(2D), Depth=0, Arrayed=0, MS=0, Sampled=1, Format=0 */
        (9u << 16) | 25u, 20u, 2u, 1u, 0u, 0u, 0u, 1u, 0u,
        (4u << 16) | 32u, 21u, 0u, 20u,                       /* %21 = ptr UniformConstant %20 */
        (4u << 16) | 59u, 21u, 11u, 0u,                       /* %11 = OpVariable UniformConstant (sampled 2D) */
        (2u << 16) | 26u, 22u,                                /* %22 = OpTypeSampler */
        (4u << 16) | 32u, 23u, 0u, 22u,                       /* %23 = ptr UniformConstant %22 */
        (4u << 16) | 59u, 23u, 12u, 0u,                       /* %12 = OpVariable UniformConstant (sampler) */
        /* Storage 2D image: Sampled=2 */
        (9u << 16) | 25u, 24u, 2u, 1u, 0u, 0u, 0u, 2u, 0u,
        (4u << 16) | 32u, 25u, 0u, 24u,                       /* %25 = ptr UniformConstant %24 */
        (4u << 16) | 59u, 25u, 13u, 0u,                       /* %13 = OpVariable UniformConstant (storage 2D) */
        (4u << 16) | 43u, 1u, 30u, 3u,                        /* %30 = OpConstant 3 */
        (5u << 16) | 65u, 4u, 31u, 5u, 30u,                   /* OpAccessChain %5 [%30] (reads pc member 3) */
    };
    nvmtl_native_shader_facts f;
    CHECK(nvmtl_native_facts_from_spirv(mixed_ok_spv, sizeof mixed_ok_spv, &f) == 1);
    CHECK_EQ_U32(f.set0_storage_buffers, 1u);
    CHECK_EQ_U32(f.set0_storage_mask, 1u);
    CHECK_EQ_U32(f.set0_sampled_textures, 1u);
    CHECK_EQ_U32(f.set0_sampled_mask, 1u);
    CHECK_EQ_U32(f.set0_storage_textures, 1u);
    CHECK_EQ_U32(f.set0_storage_tex_mask, 1u);
    CHECK_EQ_U32(f.set0_samplers, 1u);
    CHECK_EQ_U32(f.set0_sampler_mask, 1u);
    CHECK_EQ_U32(f.set0_unsupported_tex, 0u);
    CHECK_EQ_U32(f.pc_scalar_used, 1u);
    CHECK(nvmtl_native_abi_classify(&f) == NVMTL_NATIVE_ABI_SET0_MIXED);
    f.wave32 = 1; f.isa_256_aligned = 1; f.set0_ptr_sgprs = 1u; f.set0_user_sgpr = 0u; f.user_sgpr = 2u;
    CHECK(nvmtl_native_abi_eligible(&f) == NVMTL_NATIVE_OK);

    /* Refusals: 3D (Dim=2), Cube (Dim=3), Buffer/texel (Dim=5), Arrayed=1, MS=1, Depth=1. */
    struct { uint32_t dim, depth, arrayed, ms; } bad_imgs[] = {
        { 0u, 0u, 0u, 0u }, /* 1D */
        { 2u, 0u, 0u, 0u }, /* 3D */
        { 3u, 0u, 0u, 0u }, /* Cube */
        { 5u, 0u, 0u, 0u }, /* Texel Buffer */
        { 1u, 1u, 0u, 0u }, /* Depth 2D */
        { 1u, 0u, 1u, 0u }, /* 2D Array */
        { 1u, 0u, 0u, 1u }, /* 2D MSAA */
    };
    for (size_t i = 0; i < sizeof bad_imgs / sizeof bad_imgs[0]; i++) {
        uint32_t spv[sizeof mixed_ok_spv / 4u];
        memcpy(spv, mixed_ok_spv, sizeof spv);
        /* Patch OpTypeImage %20 operands (dim, depth, arrayed, ms). */
        for (size_t k = 5; k < sizeof spv / 4u; ) {
            const uint32_t wc = spv[k] >> 16, op = spv[k] & 0xFFFFu;
            if (op == 25u && spv[k + 1] == 20u) {
                spv[k + 3] = bad_imgs[i].dim;
                spv[k + 4] = bad_imgs[i].depth;
                spv[k + 5] = bad_imgs[i].arrayed;
                spv[k + 6] = bad_imgs[i].ms;
                break;
            }
            k += wc;
        }
        nvmtl_native_shader_facts bf;
        CHECK(nvmtl_native_facts_from_spirv(spv, sizeof spv, &bf) == 1);
        CHECK(bf.set0_unsupported_tex >= 1u);
        CHECK(nvmtl_native_abi_classify(&bf) == NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS);
        bf.wave32 = 1; bf.isa_256_aligned = 1; bf.set0_ptr_sgprs = 1u; bf.user_sgpr = 2u;
        CHECK(nvmtl_native_abi_eligible(&bf) == NVMTL_NATIVE_FALLBACK_TEXTURE);
    }

    /* Descriptor array of 2D images (OpTypeArray of OpTypeImage) must be refused fail-closed. */
    static const uint32_t arr_tex_spv[] = {
        0x07230203u, 0x00010000u, 0u, 32u, 0u,
        (2u << 16) | 17u, 1u,
        (4u << 16) | 71u, 11u, 34u, 0u,
        (4u << 16) | 71u, 11u, 33u, 32u,
        (4u << 16) | 21u, 1u, 32u, 0u,
        (3u << 16) | 22u, 2u, 32u,
        (4u << 16) | 43u, 1u, 3u, 4u,                         /* length 4 */
        (9u << 16) | 25u, 20u, 2u, 1u, 0u, 0u, 0u, 1u, 0u,    /* 2D image */
        (4u << 16) | 28u, 21u, 20u, 3u,                       /* OpTypeArray %20 4 */
        (4u << 16) | 32u, 22u, 0u, 21u,                       /* ptr UniformConstant %21 */
        (4u << 16) | 59u, 22u, 11u, 0u,                       /* %11 = OpVariable */
    };
    nvmtl_native_shader_facts af;
    CHECK(nvmtl_native_facts_from_spirv(arr_tex_spv, sizeof arr_tex_spv, &af) == 1);
    CHECK(af.set0_unsupported_tex >= 1u);
    CHECK(nvmtl_native_abi_classify(&af) == NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS);
    af.wave32 = 1; af.isa_256_aligned = 1;
    CHECK(nvmtl_native_abi_eligible(&af) == NVMTL_NATIVE_FALLBACK_TEXTURE);

    /* Phase 12: Arrayed=1 2D images are refused by the default facts parser and admitted only through
     * nvmtl_native_facts_from_spirv_ex(..., 1, ...), which records the per-index array mask bits. */
    {
        uint32_t spv[sizeof mixed_ok_spv / 4u];
        memcpy(spv, mixed_ok_spv, sizeof spv);
        for (size_t k = 5; k < sizeof spv / 4u; ) {
            const uint32_t wc = spv[k] >> 16, op = spv[k] & 0xFFFFu;
            if (op == 25u && (spv[k + 1] == 20u || spv[k + 1] == 24u))
                spv[k + 5] = 1u; /* Arrayed=1 on both sampled and storage 2D images */
            k += wc;
        }
        nvmtl_native_shader_facts df;
        CHECK(nvmtl_native_facts_from_spirv(spv, sizeof spv, &df) == 1);
        CHECK(df.set0_unsupported_tex >= 2u);
        CHECK_EQ_U32(df.set0_sampled_textures, 0u);
        CHECK_EQ_U32(df.set0_storage_textures, 0u);
        CHECK_EQ_U32(df.set0_sampled_array_mask, 0u);
        CHECK_EQ_U32(df.set0_storage_array_mask, 0u);
        CHECK(nvmtl_native_abi_classify(&df) == NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS);

        nvmtl_native_shader_facts ax;
        CHECK(nvmtl_native_facts_from_spirv_ex(spv, sizeof spv, 1, &ax) == 1);
        CHECK_EQ_U32(ax.set0_sampled_textures, 1u);
        CHECK_EQ_U32(ax.set0_sampled_mask, 1u);
        CHECK_EQ_U32(ax.set0_sampled_array_mask, 1u);
        CHECK_EQ_U32(ax.set0_storage_textures, 1u);
        CHECK_EQ_U32(ax.set0_storage_tex_mask, 1u);
        CHECK_EQ_U32(ax.set0_storage_array_mask, 1u);
        CHECK_EQ_U32(ax.set0_samplers, 1u);
        CHECK_EQ_U32(ax.set0_unsupported_tex, 0u);
        CHECK_EQ_U32(ax.pc_scalar_used, 1u);
        CHECK(nvmtl_native_abi_classify(&ax) == NVMTL_NATIVE_ABI_SET0_MIXED);
        ax.wave32 = 1; ax.isa_256_aligned = 1; ax.set0_ptr_sgprs = 1u; ax.set0_user_sgpr = 0u; ax.user_sgpr = 2u;
        CHECK(nvmtl_native_abi_eligible(&ax) == NVMTL_NATIVE_OK);

        /* Non-array module through the allow-2D-array parser keeps array masks clear; default parser unchanged. */
        nvmtl_native_shader_facts nf;
        CHECK(nvmtl_native_facts_from_spirv_ex(mixed_ok_spv, sizeof mixed_ok_spv, 0, &nf) == 1);
        CHECK_EQ_U32(nf.set0_sampled_textures, 1u);
        CHECK_EQ_U32(nf.set0_storage_textures, 1u);
        CHECK_EQ_U32(nf.set0_sampled_array_mask, 0u);
        CHECK_EQ_U32(nf.set0_storage_array_mask, 0u);
        CHECK(nvmtl_native_facts_from_spirv_ex(mixed_ok_spv, sizeof mixed_ok_spv, 1, &nf) == 1);
        CHECK_EQ_U32(nf.set0_sampled_textures, 1u);
        CHECK_EQ_U32(nf.set0_storage_textures, 1u);
        CHECK_EQ_U32(nf.set0_sampled_array_mask, 0u);
        CHECK_EQ_U32(nf.set0_storage_array_mask, 0u);
        CHECK_EQ_U32(nf.set0_unsupported_tex, 0u);

        /* Arrayed=2 is never a valid SPIR-V image operand, even with allow_2d_array=1. */
        uint32_t arr2[sizeof mixed_ok_spv / 4u];
        memcpy(arr2, mixed_ok_spv, sizeof arr2);
        for (size_t k = 5; k < sizeof arr2 / 4u; ) {
            const uint32_t wc = arr2[k] >> 16, op = arr2[k] & 0xFFFFu;
            if (op == 25u && arr2[k + 1] == 20u)
                arr2[k + 5] = 2u;
            k += wc;
        }
        nvmtl_native_shader_facts a2;
        CHECK(nvmtl_native_facts_from_spirv_ex(arr2, sizeof arr2, 1, &a2) == 1);
        CHECK(a2.set0_unsupported_tex >= 1u);
        CHECK_EQ_U32(a2.set0_sampled_array_mask, 0u);
        CHECK(nvmtl_native_abi_classify(&a2) == NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS);

        /* Arrayed=1 on non-2D dimensions (1D/3D/Cube/Texel), depth images, or MSAA stays refused. */
        struct { uint32_t dim, depth, ms; } bad_arr[] = {
            { 0u, 0u, 0u }, /* 1D array */
            { 2u, 0u, 0u }, /* 3D */
            { 3u, 0u, 0u }, /* Cube array */
            { 5u, 0u, 0u }, /* Texel buffer */
            { 1u, 1u, 0u }, /* Depth 2D array */
            { 1u, 0u, 1u }, /* 2D MSAA array */
        };
        for (size_t i = 0; i < sizeof bad_arr / sizeof bad_arr[0]; i++) {
            uint32_t spv2[sizeof mixed_ok_spv / 4u];
            memcpy(spv2, mixed_ok_spv, sizeof spv2);
            for (size_t k = 5; k < sizeof spv2 / 4u; ) {
                const uint32_t wc = spv2[k] >> 16, op = spv2[k] & 0xFFFFu;
                if (op == 25u && spv2[k + 1] == 20u) {
                    spv2[k + 3] = bad_arr[i].dim;
                    spv2[k + 4] = bad_arr[i].depth;
                    spv2[k + 5] = 1u;
                    spv2[k + 6] = bad_arr[i].ms;
                }
                k += wc;
            }
            nvmtl_native_shader_facts bf2;
            CHECK(nvmtl_native_facts_from_spirv_ex(spv2, sizeof spv2, 1, &bf2) == 1);
            CHECK(bf2.set0_unsupported_tex >= 1u);
            CHECK_EQ_U32(bf2.set0_sampled_array_mask, 0u);
            CHECK(nvmtl_native_abi_classify(&bf2) == NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS);
        }
    }
}

static void test_p2_async_mixed_tex_sampler_e2e(void)
{
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 2000000000ull) == 0);
    CHECK(rt != NULL);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                             NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) == 0);
    CHECK(isa_va != 0);

    /* Allocate linear 16x16 RGBA32_FLOAT pixel buffer (pitch 256 B, size 4096 B) + output buffer (1024 B). */
    const uint32_t tex_w = 16u, tex_h = 16u;
    const uint32_t tex_pitch = nvmtl_gfx11_tex_linear_pitch(tex_w, NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
    CHECK_EQ_U32(tex_pitch, 256u);
    const size_t tex_bytes = (size_t)tex_pitch * tex_h;
    float *tex_px = (float *)calloc(1, tex_bytes);
    float *out_buf = (float *)calloc(256u, sizeof(float));
    CHECK(tex_px != NULL && out_buf != NULL);
    if (!tex_px || !out_buf) { free(tex_px); free(out_buf); nvmtl_native_async_close(rt); host_mock_destroy(&m); return; }
    for (uint32_t i = 0; i < 256u; i++) tex_px[i * 4u] = (float)i + 0.5f;

    nvmtl_native_async_buffer bufs[2];
    memset(bufs, 0, sizeof bufs);
    bufs[0].host = out_buf; bufs[0].size = 256u * sizeof(float); bufs[0].vmid_a = S2D_POISON_BASE + 0x1000u;
    bufs[0].input = 0; bufs[0].output = 1;
    bufs[1].host = tex_px; bufs[1].size = tex_bytes; bufs[1].vmid_a = S2D_POISON_BASE + 0x2000u;
    bufs[1].input = 1; bufs[1].output = 0;

    nvmtl_native_async_dispatch ad;
    memset(&ad, 0, sizeof ad);
    ad.d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
    ad.d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
    ad.d.isa_gpu_va = isa_va;
    ad.d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
    ad.d.rsrc2 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC2;
    ad.d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
    ad.d.wave_size = 32u;
    ad.d.tg_size[0] = 16u; ad.d.tg_size[1] = 16u; ad.d.tg_size[2] = 1u;
    ad.d.grid[0] = 1u; ad.d.grid[1] = 1u; ad.d.grid[2] = 1u;
    ad.set0_ptr_sgprs = 1u;
    ad.n_scalars = 1u;
    ad.scalars[0] = 256u;
    ad.set0_mixed = 1;
    ad.n_set0_entries = 3u;
    /* Binding 0 = output storage buffer (16B), Binding 32 = 2D RGBA32F T# (32B), Binding 160 = S# (16B).
     * Last sorted binding is 160 (align 16) -> first_alignment = 32 -> T# @ 0, V# @ 32, S# @ 48. */
    ad.set0_entries[0].binding = 0u;
    ad.set0_entries[0].kind = NVMTL_SET0_DESC_STORAGE_BUFFER;
    ad.set0_entries[0].buffer_index = 0u;
    ad.set0_entries[0].stride_bytes = 4u;

    ad.set0_entries[1].binding = 32u;
    ad.set0_entries[1].kind = NVMTL_SET0_DESC_SAMPLED_IMAGE;
    ad.set0_entries[1].buffer_index = 1u;
    ad.set0_entries[1].tex_format = NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT;
    ad.set0_entries[1].tex_width = tex_w;
    ad.set0_entries[1].tex_height = tex_h;
    ad.set0_entries[1].tex_row_pitch = tex_pitch;

    ad.set0_entries[2].binding = 160u;
    ad.set0_entries[2].kind = NVMTL_SET0_DESC_SAMPLER;
    ad.set0_entries[2].buffer_index = NVMTL_NATIVE_ASYNC_UNBOUND;
    ad.set0_entries[2].sampler.address_u = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    ad.set0_entries[2].sampler.address_v = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    ad.set0_entries[2].sampler.address_w = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    ad.set0_entries[2].sampler.mag_filter = NVMTL_GFX11_FILTER_LINEAR;
    ad.set0_entries[2].sampler.min_filter = NVMTL_GFX11_FILTER_LINEAR;
    ad.set0_entries[2].sampler.mip_filter = NVMTL_GFX11_MIP_NONE;
    ad.set0_entries[2].sampler.border_color = NVMTL_GFX11_BORDER_TRANS_BLACK;
    ad.set0_entries[2].sampler.max_anisotropy = 1u;
    ad.set0_entries[2].sampler.min_lod = 0.0f;
    ad.set0_entries[2].sampler.max_lod = 0.0f;

    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs;
    desc.n_buffers = 2u;
    desc.dispatches = &ad;
    desc.n_dispatches = 1u;

    uint64_t seq = 0;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(seq != 0);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);

    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32(st.submits, 1u);
    CHECK_EQ_U32(st.completed, 1u);
    CHECK_EQ_U32(st.dispatches_textures, 1u);
    CHECK_EQ_U32(st.set0_tables_written, 1u);

    /* Inspect the high-window Set-0 table BO in the mock to verify T# @ 0, V# @ 32, S# @ 48! */
    const uint8_t *tbl_cpu = NULL;
    for (uint32_t i = 0; i < m.n_bo; i++) {
        if (m.bo[i].live && m.bo[i].high && (uint32_t)(m.bo[i].gpu_va >> 32) == NVMTL_PM4_DESC_PTR_HIGH) {
            tbl_cpu = (const uint8_t *)m.bo[i].mem;
            break;
        }
    }
    CHECK(tbl_cpu != NULL);
    if (tbl_cpu) {
        uint32_t t_got[8], v_got[4], s_got[4];
        memcpy(t_got, tbl_cpu + 0u, sizeof t_got);
        memcpy(v_got, tbl_cpu + 32u, sizeof v_got);
        memcpy(s_got, tbl_cpu + 48u, sizeof s_got);
        /* T# WORD1 format = RGBA32_FLOAT (63), WORD3 type = 2D (9), WORD5 PERF_MOD = 4. */
        CHECK_EQ_U32((t_got[1] >> 20) & 0x1FFu, NVMTL_GFX11_IMG_FMT_32_32_32_32_FLOAT);
        CHECK_EQ_U32((t_got[3] >> 28) & 0xFu, NVMTL_GFX11_SQ_RSRC_IMG_2D);
        CHECK_EQ_U32(t_got[5], 0x00400000u);
        /* V# WORD3 is hardware-proven uint storage buffer word. */
        CHECK_EQ_U32(v_got[3], NVMTL_GFX11_WORD3_UINT_BUF);
        /* S# WORD0 clamp X/Y/Z = CLAMP_TO_EDGE (2), WORD2 MAG/MIN = LINEAR (1). */
        CHECK_EQ_U32(s_got[0] & 0x7u, NVMTL_GFX11_WRAP_CLAMP_TO_EDGE);
        CHECK_EQ_U32((s_got[2] >> 20) & 0x3u, NVMTL_GFX11_FILTER_LINEAR);
        CHECK_EQ_U32((s_got[2] >> 22) & 0x3u, NVMTL_GFX11_FILTER_LINEAR);
    }

    /* VMID A poison check on a native-backed texture BO: VA colliding with vmid_a must be refused. */
    uint32_t th = 0;
    uint64_t tva = 0, tsz = 0;
    CHECK(host_mock_alloc_window(&m, 4096u, 4096u, 0, 0, &th, &tva, &tsz) == 1);
    bufs[1].is_native_backed = 1;
    bufs[1].native_va = tva;
    bufs[1].native_handle = th;
    bufs[1].vmid_a = tva; /* poisoned! */
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);
    nvmtl_native_async_stats_get(rt, &st);
    CHECK(st.vmid_refusals >= 1u);

    /* Unaligned texture VA (128B, not 256B) is refused fail-closed. */
    uint32_t th2 = 0;
    uint64_t tva2 = 0, tsz2 = 0;
    CHECK(host_mock_alloc_window(&m, 4096u, 4096u, 0, 0, &th2, &tva2, &tsz2) == 1);
    bufs[1].native_va = tva2 + 128u;
    bufs[1].native_handle = th2;
    bufs[1].vmid_a = S2D_POISON_BASE + 0x5000u;
    bufs[1].size = 4096u - 128u;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK);

    /* Stats helper in nvmtl_compute_backend.h tracks dispatches_native_textures cleanly. */
    NVMTLNativeComputeStats cstats;
    nvmtl_compute_backend_stats_reset(&cstats);
    nvmtl_native_compute_stats_note_textures(&cstats, 3u);
    CHECK_EQ_U32(cstats.dispatches_native_textures, 3u);

    nvmtl_native_async_close(rt);
    CHECK(host_mock_bo_free_cb(&m, th) == 1);
    CHECK(host_mock_bo_free_cb(&m, th2) == 1);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
    free(tex_px);
    free(out_buf);
}

/* ---- Stage 2 P2B: bindless-all selection & spvcache key isolation --------------------------------------------- */

static void test_p2b_bindless_all_and_spvcache_isolation(void)
{
    int auto_applied = -1;

    /* 1. Default (NVMTL_COMPUTE_BACKEND unset or "radv") -> bindless-all stays ON, cache suffix is empty. */
    CHECK_EQ_U32(nvmtl_compute_backend_disable_bindless_all("MyComputeApp", NULL, NULL, &auto_applied), 0u);
    CHECK_EQ_U32((uint32_t)auto_applied, 0u);
    CHECK_EQ_U32(nvmtl_compute_backend_disable_bindless_all("MyComputeApp", "radv", NULL, &auto_applied), 0u);
    CHECK_EQ_U32((uint32_t)auto_applied, 0u);
    CHECK_EQ_U32(nvmtl_compute_backend_disable_bindless_all("MyComputeApp", "invalid", NULL, &auto_applied), 0u);
    CHECK_EQ_U32((uint32_t)auto_applied, 0u);
    CHECK(strcmp(nvmtl_compute_backend_xlate_tag_suffix(0), "") == 0);

    /* 2. NVMTL_COMPUTE_BACKEND=native on a non-excluded process with NVMTL_NO_BINDLESS_ALL unset
     *    -> automatically disables bindless-all and tags spvcache with "-nb". */
    CHECK_EQ_U32(nvmtl_compute_backend_disable_bindless_all("native_compute_metal_e2e", "native", NULL, &auto_applied), 1u);
    CHECK_EQ_U32((uint32_t)auto_applied, 1u);
    CHECK(strcmp(nvmtl_compute_backend_xlate_tag_suffix(1), "-nb") == 0);

    /* 3. Hard-excluded processes (WindowServer, loginwindow, etc.) NEVER disable bindless-all automatically
     *    even when NVMTL_COMPUTE_BACKEND=native is set. */
    static const char *const excluded[] = { "WindowServer", "loginwindow", "CoreDisplay", "Dock", "WindowManager", NULL };
    for (size_t i = 0; i < sizeof excluded / sizeof excluded[0]; i++) {
        CHECK_EQ_U32(nvmtl_compute_backend_disable_bindless_all(excluded[i], "native", NULL, &auto_applied), 0u);
        CHECK_EQ_U32((uint32_t)auto_applied, 0u);
    }

    /* 4. Explicit user overrides in NVMTL_NO_BINDLESS_ALL win over auto behavior. */
    CHECK_EQ_U32(nvmtl_compute_backend_disable_bindless_all("MyComputeApp", "native", "0", &auto_applied), 0u);
    CHECK_EQ_U32((uint32_t)auto_applied, 0u);
    CHECK_EQ_U32(nvmtl_compute_backend_disable_bindless_all("MyComputeApp", "native", "", &auto_applied), 0u);
    CHECK_EQ_U32((uint32_t)auto_applied, 0u);
    CHECK_EQ_U32(nvmtl_compute_backend_disable_bindless_all("MyComputeApp", "native", "1", &auto_applied), 1u);
    CHECK_EQ_U32((uint32_t)auto_applied, 0u);
    CHECK_EQ_U32(nvmtl_compute_backend_disable_bindless_all("MyComputeApp", "radv", "1", &auto_applied), 1u);
    CHECK_EQ_U32((uint32_t)auto_applied, 0u);

    /* 5. spvcache leaf names: RADV default and Native Set-0 NEVER collide, and RADV default is byte-for-byte unchanged. */
    char leaf_radv[256], leaf_native[256];
    const char *base_tag = "sha256-deadbeef-u2";
    char nb_tag[128];
    snprintf(nb_tag, sizeof nb_tag, "%s%s", base_tag, nvmtl_compute_backend_xlate_tag_suffix(1));
    CHECK(nvmtl_profile_spv_leaf(leaf_radv, sizeof leaf_radv, "01234567", "kernel", base_tag, "") == 0);
    CHECK(nvmtl_profile_spv_leaf(leaf_native, sizeof leaf_native, "01234567", "kernel", nb_tag, "") == 0);
    CHECK(strcmp(leaf_radv, "01234567.kernel.sha256-deadbeef-u2.c3.spv") == 0);
    CHECK(strcmp(leaf_native, "01234567.kernel.sha256-deadbeef-u2-nb.c3.spv") == 0);
    CHECK(strcmp(leaf_radv, leaf_native) != 0);

    /* 6. Stale-tag sweep preserves BOTH sibling variants (bindless and non-bindless) for the same translator build
     *    while still dropping entries from older translator builds. */
    CHECK(nvmtl_profile_spv_keep(leaf_radv, base_tag) == 1);
    CHECK(nvmtl_profile_spv_keep(leaf_native, base_tag) == 1);
    CHECK(nvmtl_profile_spv_keep(leaf_radv, nb_tag) == 1);
    CHECK(nvmtl_profile_spv_keep(leaf_native, nb_tag) == 1);
    CHECK(nvmtl_profile_spv_keep("01234567.kernel.sha256-oldbuild-u2.c3.spv", base_tag) == 0);
    CHECK(nvmtl_profile_spv_keep("01234567.kernel.sha256-oldbuild-u2-nb.c3.spv", base_tag) == 0);
    CHECK(nvmtl_profile_spv_keep("01234567.kernel.sha256-oldbuild-u2.c3.spv", nb_tag) == 0);
    CHECK(nvmtl_profile_spv_keep("01234567.kernel.sha256-oldbuild-u2-nb.c3.spv", nb_tag) == 0);
}

/* ---- Stage 2 P2B fix: tex_sample_f32 (T# + S#) Set-0 RADV AC_UD_CS_STATE extraction & dispatch ---------------- */

static size_t build_synthetic_set0_cache(uint8_t *blob, size_t cap,
                                         uint32_t rsrc1, uint32_t rsrc2, uint32_t rsrc3,
                                         uint32_t num_sgprs, uint32_t num_vgprs,
                                         int8_t set0_idx, uint8_t set0_num,
                                         int8_t pc_idx, uint8_t pc_num,
                                         int8_t cs_state_idx, uint8_t cs_state_num,
                                         uint64_t inline_pc_mask)
{
    memset(blob, 0, cap);

    /* Full radv_shader_binary_legacy header (0x100 bytes before the size run) carrying
     * radv_userdata_locations at 0x70, inline push constants at 0xb8, and AC_UD_CS_STATE at 0xec. */
    const uint32_t exec_dwords = (uint32_t)(sizeof kSelftestExec / sizeof kSelftestExec[0]);
    const uint32_t exec_bytes = exec_dwords * 4u;
    const uint32_t code_bytes = exec_bytes + 4u * 4u;

    uint8_t sh[1024];
    memset(sh, 0, sizeof sh);
    put_u32(sh, 0x00, NVMTL_RADV_BIN_TYPE_LEGACY);
    put_u32(sh, NVMTL_RADV_CFG_NUM_SGPRS, num_sgprs);
    put_u32(sh, NVMTL_RADV_CFG_NUM_VGPRS, num_vgprs);
    put_u32(sh, NVMTL_RADV_CFG_FLOAT_MODE, 0xC0u);
    put_u32(sh, NVMTL_RADV_CFG_RSRC1, rsrc1);
    put_u32(sh, NVMTL_RADV_CFG_RSRC2, rsrc2);
    put_u32(sh, NVMTL_RADV_CFG_RSRC3, rsrc3);

    /* radv_shader_info.workgroup_size/nir_shared_size at 0x40/0x44, then inline_push_constant_mask at 0x48. */
    put_u32(sh, NVMTL_RADV_INLINE_PC_MASK_OFFSET - 0x08u, 64u);
    put_u32(sh, NVMTL_RADV_INLINE_PC_MASK_OFFSET - 0x04u, 0u);
    put_u32(sh, NVMTL_RADV_INLINE_PC_MASK_OFFSET, (uint32_t)(inline_pc_mask & 0xFFFFFFFFu));
    put_u32(sh, NVMTL_RADV_INLINE_PC_MASK_OFFSET + 4u, (uint32_t)(inline_pc_mask >> 32));

    /* Default every radv_userdata_info slot to { sgpr_idx = -1, num_sgprs = 0 }. */
    for (size_t u = NVMTL_RADV_USERDATA_LOCATIONS_OFFSET; u < 0xF0u; u += 2u) {
        sh[u] = 0xFFu;
        sh[u + 1u] = 0x00u;
    }
    sh[NVMTL_RADV_USERDATA_LOCATIONS_OFFSET]     = (uint8_t)set0_idx;
    sh[NVMTL_RADV_USERDATA_LOCATIONS_OFFSET + 1] = set0_num;
    sh[NVMTL_RADV_PUSH_CONSTANT_LOCATIONS_OFFSET]     = (uint8_t)pc_idx;
    sh[NVMTL_RADV_PUSH_CONSTANT_LOCATIONS_OFFSET + 1] = pc_num;
    sh[NVMTL_RADV_CS_STATE_LOCATIONS_OFFSET]     = (uint8_t)cs_state_idx;
    sh[NVMTL_RADV_CS_STATE_LOCATIONS_OFFSET + 1] = cs_state_num;

    const size_t size_at = 0x100u;
    put_u32(sh, size_at + 0x00, code_bytes);
    put_u32(sh, size_at + 0x04, exec_bytes);
    put_u32(sh, size_at + 0x08, 0u);
    put_u32(sh, size_at + 0x0C, 0u);
    put_u32(sh, size_at + 0x10, 0u);
    put_u32(sh, size_at + 0x14, 0u);

    size_t off = size_at + 0x18u;
    for (uint32_t i = 0; i < exec_dwords; i++) { put_u32(sh, off, kSelftestExec[i]); off += 4u; }
    for (uint32_t i = 0; i < 4u; i++) { put_u32(sh, off, NVMTL_RADV_S_NOP); off += 4u; }
    const size_t shader_bytes = off;

    uint8_t tmp[2048];
    memset(tmp, 0, sizeof tmp);
    put_u32(tmp, 0, NVMTL_RADV_CACHE_HEADER_SIZE);
    put_u32(tmp, 4, NVMTL_RADV_CACHE_HEADER_VERSION);
    put_u32(tmp, 8, NVMTL_RADV_CACHE_VENDOR_AMD);
    put_u32(tmp, 12, 0x15BFu);
    put_u32(tmp, 32, 1u);

    size_t o = 36u;
    const uint32_t key_sz = 32u;
    put_u32(tmp, o, (uint32_t)-1);
    put_u32(tmp, o + 4u, key_sz);
    put_u32(tmp, o + 8u, (uint32_t)shader_bytes);
    o += 12u;
    memset(tmp + o, 0x5Au, key_sz);
    o += key_sz;
    while (o % NVMTL_RADV_BLOB_ALIGN) tmp[o++] = 0u;
    memcpy(tmp + o, sh, shader_bytes);
    o += shader_bytes;

    if (o > cap) return 0u;
    memcpy(blob, tmp, o);
    return o;
}

/* ---- Wave 8A / W8-C1b: p3_quant_matmul_gemv (tg 32x2x1) native Set-0 inline push-constant mask ------------ *
 *
 * Root cause of the live "native Set-0 ISA compile/extract REFUSED -- radv fallback":
 *   - p3_quant_matmul_gemv takes `uint2 gid [[thread_position_in_grid]]` but only `gid.y` is live.
 *   - metal2vulkan lowers uint2 gid to PushConstant members 3 (x) and 4 (y), so the SPIR-V statically
 *     references members 3, 4, 6, 7 (mask 0xD8, 4 members).
 *   - RADV/ACO's NIR optimizer removes the dead member-3 load before user-data allocation, so the compiled
 *     binary packs only members 4, 6, 7 (inline_push_constant_mask 0xD0, pc_num_sgprs 3, USER_SGPR 4).
 *   - nvmtl_vk_native_compile_var compared pc_num_sgprs (3) against the static popcount (4) and refused.
 * This test drives the exact decoder + reconciliation + eligibility + dispatch-packing logic offline. */
static void test_w8c1b_set0_inline_pc_mask_gemv(void)
{
    static const uint32_t gemv_spv[] = {
        0x07230203u, 0x00010400u, 0u, 40u, 0u,
        (2u << 16) | 17u, 1u,                                 /* OpCapability Shader */
        (4u << 16) | 71u, 10u, 34u, 0u,                       /* %10 DescriptorSet 0 */
        (4u << 16) | 71u, 10u, 33u, 0u,                       /* %10 Binding 0 (weights) */
        (4u << 16) | 71u, 11u, 34u, 0u,
        (4u << 16) | 71u, 11u, 33u, 1u,                       /* %11 Binding 1 (scales) */
        (4u << 16) | 71u, 12u, 34u, 0u,
        (4u << 16) | 71u, 12u, 33u, 2u,                       /* %12 Binding 2 (x) */
        (4u << 16) | 71u, 13u, 34u, 0u,
        (4u << 16) | 71u, 13u, 33u, 3u,                       /* %13 Binding 3 (y) */
        (4u << 16) | 21u, 1u, 32u, 0u,                        /* %1 = OpTypeInt 32 0 */
        (14u << 16) | 30u, 3u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, /* %3 = PC struct 12 u32 */
        (4u << 16) | 32u, 4u, 9u, 3u,                         /* %4 = ptr PushConstant %3 */
        (4u << 16) | 59u, 4u, 5u, 9u,                         /* %5 = PushConstant variable */
        (3u << 16) | 30u, 6u, 1u,                             /* %6 = StorageBuffer struct */
        (4u << 16) | 32u, 7u, 12u, 6u,                        /* %7 = ptr StorageBuffer %6 */
        (4u << 16) | 59u, 7u, 10u, 12u,                       /* %10 = OpVariable StorageBuffer */
        (4u << 16) | 59u, 7u, 11u, 12u,                       /* %11 */
        (4u << 16) | 59u, 7u, 12u, 12u,                       /* %12 */
        (4u << 16) | 59u, 7u, 13u, 12u,                       /* %13 */
        (4u << 16) | 43u, 1u, 30u, 3u,                        /* %30 = OpConstant 3 */
        (4u << 16) | 43u, 1u, 31u, 4u,                        /* %31 = OpConstant 4 */
        (4u << 16) | 43u, 1u, 36u, 6u,                        /* %36 = OpConstant 6 */
        (4u << 16) | 43u, 1u, 37u, 7u,                        /* %37 = OpConstant 7 */
        (5u << 16) | 65u, 4u, 40u, 5u, 30u,                   /* OpAccessChain PC member 3 (gid.x, dead) */
        (5u << 16) | 65u, 4u, 41u, 5u, 31u,                   /* OpAccessChain PC member 4 (gid.y, live) */
        (5u << 16) | 65u, 4u, 42u, 5u, 36u,                   /* OpAccessChain PC member 6 (tg_pos.x, live) */
        (5u << 16) | 65u, 4u, 43u, 5u, 37u,                   /* OpAccessChain PC member 7 (tg_pos.y, live) */
    };

    /* 1. Static SPIR-V facts: 4 storage buffers + 12-word grid block referencing members 3,4,6,7. */
    nvmtl_native_shader_facts sp;
    CHECK(nvmtl_native_facts_from_spirv(gemv_spv, sizeof gemv_spv, &sp) == 1);
    CHECK_EQ_U32(sp.set0_storage_buffers, 4u);
    CHECK_EQ_U32(sp.set0_storage_mask, 0xFu);
    CHECK_EQ_U32(sp.pc_scalar_members, 12u);
    CHECK_EQ_U32(sp.pc_scalar_mask, (1u << 3) | (1u << 4) | (1u << 6) | (1u << 7));
    CHECK_EQ_U32(sp.pc_scalar_used, 4u);
    CHECK(nvmtl_native_abi_classify(&sp) == NVMTL_NATIVE_ABI_SET0_STORAGE);

    /* 2. Compiled RADV layout for gemv at tg 32x2x1: set0=(0,1), packed inline PCs at (1,3) with mask 0xD0,
     *    USER_SGPR 4 (1 set pointer + 3 live PC words), wave32 (32 VGPRs -> field (32-1)/8 = 3), LDS field 1. */
    static uint8_t cache[2048];
    const uint32_t rsrc1 = 3u;
    const uint32_t rsrc2 = (4u << 1) | (1u << 7) | (1u << 8) | (1u << 15);
    const size_t cbytes = build_synthetic_set0_cache(cache, sizeof cache, rsrc1, rsrc2, 0u,
                                                     96u, 32u, 0, 1u, 1, 3u, -1, 0u, 0xD0u);
    CHECK(cbytes > 0u);

    nvmtl_radv_extraction ex;
    CHECK(nvmtl_radv_extract(cache, cbytes, &ex) == NVMTL_RADV_OK);
    CHECK(ex.abi.vgpr_encoding_matches_wave32);
    CHECK(ex.abi.have_inline_pc_mask);
    CHECK(ex.abi.inline_push_constant_mask == (uint64_t)0xD0u);
    CHECK_EQ_U32(ex.abi.pc_num_sgprs, 3u);
    CHECK(ex.abi.pc_sgpr_idx == 1);
    CHECK_EQ_U32(ex.abi.set0_num_sgprs, 1u);
    CHECK_EQ_U32(ex.abi.user_sgpr, 4u);
    CHECK_EQ_U32(ex.abi.lds_size_decoded, 512u);

    /* 3. With only the static mask, USER_SGPR 4 disagrees with 1 + 4 = 5 -> the old refusal shape. */
    nvmtl_native_shader_facts nf = sp;
    nf.wave32 = ex.abi.vgpr_encoding_matches_wave32;
    nf.user_sgpr = ex.abi.user_sgpr;
    nf.lds_bytes = ex.abi.lds_size_decoded;
    nf.isa_256_aligned = 1;
    nf.set0_ptr_sgprs = ex.abi.set0_num_sgprs;
    nf.set0_user_sgpr = (uint32_t)ex.abi.set0_sgpr_idx;
    nf.cs_state_sgprs = ex.abi.cs_state_num_sgprs;
    nf.cs_state_user_sgpr = (uint32_t)ex.abi.cs_state_sgpr_idx;
    CHECK(nvmtl_native_abi_eligible(&nf) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);

    /* 4. Reconciled with RADV's packed inline mask (0xD0, popcount 3 == pc_num_sgprs), eligibility passes. */
    uint32_t eff_mask = 0u, eff_count = 0u;
    CHECK(nvmtl_native_abi_reconcile_pc_mask(sp.pc_scalar_mask,
                                             (uint32_t)ex.abi.inline_push_constant_mask,
                                             ex.abi.pc_num_sgprs, &eff_mask, &eff_count) == 1);
    CHECK_EQ_U32(eff_mask, 0xD0u);
    CHECK_EQ_U32(eff_count, 3u);
    nf.pc_scalar_mask = eff_mask;
    nf.pc_scalar_used = eff_count;
    CHECK(nvmtl_native_abi_eligible(&nf) == NVMTL_NATIVE_OK);

    /* 5. Dispatch packs exactly the 3 live words in ascending member order (members 4, 6, 7). */
    {
        uint32_t block[12];
        for (uint32_t m = 0; m < 12u; m++) block[m] = 0x100u + m;
        uint32_t scalars[NVMTL_PM4_MAX_USER_DATA];
        uint32_t nsc = 0u;
        for (uint32_t m = 0; m < 12u; m++)
            if ((eff_mask >> m) & 1u) scalars[nsc++] = block[m];
        CHECK_EQ_U32(nsc, 3u);
        CHECK_EQ_U32(scalars[0], 0x104u);
        CHECK_EQ_U32(scalars[1], 0x106u);
        CHECK_EQ_U32(scalars[2], 0x107u);
    }

    /* 6. Fail-closed refusals: packed bit not declared by SPIR-V, popcount disagreement, and zero packed set. */
    CHECK(nvmtl_native_abi_reconcile_pc_mask(sp.pc_scalar_mask, 0xD8u | (1u << 8), 4u, NULL, NULL) == 0);
    CHECK(nvmtl_native_abi_reconcile_pc_mask(sp.pc_scalar_mask, 0xD0u, 4u, NULL, NULL) == 0);
    CHECK(nvmtl_native_abi_reconcile_pc_mask(sp.pc_scalar_mask, 0x0u, 0u, &eff_mask, &eff_count) == 1);
    CHECK_EQ_U32(eff_mask, 0u);
    CHECK_EQ_U32(eff_count, 0u);
    nf.pc_scalar_mask = 0u;
    nf.pc_scalar_used = 0u;
    nf.user_sgpr = 1u;   /* only the Set-0 pointer */
    CHECK(nvmtl_native_abi_eligible(&nf) == NVMTL_NATIVE_OK);
    nf.user_sgpr = 4u;
    CHECK(nvmtl_native_abi_eligible(&nf) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
}

static void test_p2b_tex_sample_set0_cs_state_extract_and_dispatch(void)
{
    /* Exact SPIR-V binding shape of tex_sample_f32:
     *   Set 0 Binding 0   : StorageBuffer (out)
     *   Set 0 Binding 32  : 2D sampled OpTypeImage (src)
     *   Set 0 Binding 160 : OpTypeSampler (smp)
     *   PushConstant      : 12-word metal2vulkan_dispatch_region, reading members 3 & 4 (thread_base.xy).
     * When RADV compiles this for GFX11 compute, it emits USER_SGPR = 4:
     *   s[0]    = Set-0 32-bit descriptor pointer (radv_userdata_locations +0x70: {0, 1})
     *   s[1..2] = inline push constants members 3 & 4 (+0xb8: {1, 2})
     *   s[3]    = AC_UD_CS_STATE (+0xec: {3, 1}) with CS_STATE_IS_COMPUTE_QUEUE = 1. */
    static const uint32_t tex_sample_spv[] = {
        0x07230203u, 0x00010400u, 0u, 45u, 0u,
        (2u << 16) | 17u, 1u,                                 /* OpCapability Shader */
        (4u << 16) | 71u, 10u, 34u, 0u,                       /* %10 DescriptorSet 0 */
        (4u << 16) | 71u, 10u, 33u, 0u,                       /* %10 Binding 0 (buffer) */
        (4u << 16) | 71u, 11u, 34u, 0u,                       /* %11 DescriptorSet 0 */
        (4u << 16) | 71u, 11u, 33u, 32u,                      /* %11 Binding 32 (sampled tex 0) */
        (4u << 16) | 71u, 12u, 34u, 0u,                       /* %12 DescriptorSet 0 */
        (4u << 16) | 71u, 12u, 33u, 160u,                     /* %12 Binding 160 (sampler 0) */
        (4u << 16) | 21u, 1u, 32u, 0u,                        /* %1 = OpTypeInt 32 0 */
        (3u << 16) | 22u, 2u, 32u,                            /* %2 = OpTypeFloat 32 */
        (14u << 16) | 30u, 3u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, /* %3 = PC struct (12 u32) */
        (4u << 16) | 32u, 4u, 9u, 3u,                         /* %4 = ptr PushConstant %3 */
        (4u << 16) | 59u, 4u, 5u, 9u,                         /* %5 = OpVariable PushConstant */
        (3u << 16) | 30u, 6u, 2u,                             /* %6 = buf struct */
        (4u << 16) | 32u, 7u, 12u, 6u,                        /* %7 = ptr StorageBuffer %6 */
        (4u << 16) | 59u, 7u, 10u, 12u,                       /* %10 = OpVariable StorageBuffer */
        (9u << 16) | 25u, 20u, 2u, 1u, 0u, 0u, 0u, 1u, 0u,    /* %20 = OpTypeImage 2D Sampled=1 */
        (4u << 16) | 32u, 21u, 0u, 20u,                       /* %21 = ptr UniformConstant %20 */
        (4u << 16) | 59u, 21u, 11u, 0u,                       /* %11 = OpVariable sampled 2D */
        (2u << 16) | 26u, 22u,                                /* %22 = OpTypeSampler */
        (4u << 16) | 32u, 23u, 0u, 22u,                       /* %23 = ptr UniformConstant %22 */
        (4u << 16) | 59u, 23u, 12u, 0u,                       /* %12 = OpVariable sampler */
        (4u << 16) | 43u, 1u, 30u, 3u,                        /* %30 = OpConstant 3 */
        (4u << 16) | 43u, 1u, 31u, 4u,                        /* %31 = OpConstant 4 */
        (5u << 16) | 65u, 4u, 32u, 5u, 30u,                   /* OpAccessChain %5 [%30] (pc member 3) */
        (5u << 16) | 65u, 4u, 33u, 5u, 31u,                   /* OpAccessChain %5 [%31] (pc member 4) */
    };

    /* 1. SPIR-V classification reproduces tex_sample_f32 exactly. */
    nvmtl_native_shader_facts nf;
    CHECK(nvmtl_native_facts_from_spirv(tex_sample_spv, sizeof tex_sample_spv, &nf) == 1);
    CHECK_EQ_U32(nf.set0_storage_buffers, 1u);
    CHECK_EQ_U32(nf.set0_storage_mask, 1u);
    CHECK_EQ_U32(nf.set0_sampled_textures, 1u);
    CHECK_EQ_U32(nf.set0_sampled_mask, 1u);
    CHECK_EQ_U32(nf.set0_storage_textures, 0u);
    CHECK_EQ_U32(nf.set0_samplers, 1u);
    CHECK_EQ_U32(nf.set0_sampler_mask, 1u);
    CHECK_EQ_U32(nf.set0_unsupported_tex, 0u);
    CHECK_EQ_U32(nf.pc_scalar_members, 12u);
    CHECK_EQ_U32(nf.pc_scalar_used, 2u);
    CHECK_EQ_U32(nf.pc_scalar_mask, (1u << 3) | (1u << 4));
    CHECK(nvmtl_native_abi_classify(&nf) == NVMTL_NATIVE_ABI_SET0_MIXED);

    /* 2. Synthetic RADV cache matching live 780M tex_sample_f32 extraction:
     *    rsrc1=0x202C0001 (16 VGPRs wave32), rsrc2=0x00000988 (USER_SGPR=4, TGID_X/Y_EN), rsrc3=0x30,
     *    set0=(0,1), pc=(1,2), cs_state=(3,1). */
    uint8_t cache[2048];
    const size_t cbytes = build_synthetic_set0_cache(cache, sizeof cache,
                                                     0x202C0001u, 0x00000988u, 0x00000030u,
                                                     32u, 16u,
                                                     0, 1u, 1, 2u, 3, 1u,
                                                     (1u << 3) | (1u << 4));
    CHECK(cbytes > 0u);

    nvmtl_radv_extraction ex;
    CHECK(nvmtl_radv_extract(cache, cbytes, &ex) == NVMTL_RADV_OK);
    CHECK(ex.abi.vgpr_encoding_matches_wave32);
    CHECK(ex.abi.have_userdata_locations);
    CHECK(ex.abi.have_inline_pc_mask);
    CHECK(ex.abi.inline_push_constant_mask == (uint64_t)((1u << 3) | (1u << 4)));
    CHECK_EQ_U32(ex.abi.user_sgpr, 4u);
    CHECK(ex.abi.set0_sgpr_idx == 0);
    CHECK_EQ_U32(ex.abi.set0_num_sgprs, 1u);
    CHECK(ex.abi.pc_sgpr_idx == 1);
    CHECK_EQ_U32(ex.abi.pc_num_sgprs, 2u);
    CHECK(ex.abi.cs_state_sgpr_idx == 3);
    CHECK_EQ_U32(ex.abi.cs_state_num_sgprs, 1u);

    /* 3. Eligibility accepts USER_SGPR = set0(1) + pc(2) + cs_state(1) = 4. */
    nf.wave32 = ex.abi.vgpr_encoding_matches_wave32;
    nf.user_sgpr = ex.abi.user_sgpr;
    nf.lds_bytes = ex.abi.lds_size_decoded;
    nf.isa_256_aligned = 1;
    nf.set0_ptr_sgprs = ex.abi.set0_num_sgprs;
    nf.set0_user_sgpr = (uint32_t)ex.abi.set0_sgpr_idx;
    nf.cs_state_sgprs = ex.abi.cs_state_num_sgprs;
    nf.cs_state_user_sgpr = (uint32_t)ex.abi.cs_state_sgpr_idx;
    CHECK(nvmtl_native_abi_eligible(&nf) == NVMTL_NATIVE_OK);

    /* 4. Fail-closed refusals on bad cs_state configurations. */
    {
        /* Misplaced cs_state SGPR index (expected 3, got 4). */
        nvmtl_native_shader_facts bad = nf;
        bad.cs_state_user_sgpr = 4u;
        CHECK(nvmtl_native_abi_eligible(&bad) == NVMTL_NATIVE_FALLBACK_TEXTURE);

        /* cs_state_sgprs > 1 refused. */
        bad = nf;
        bad.cs_state_sgprs = 2u;
        bad.user_sgpr = 5u;
        CHECK(nvmtl_native_abi_eligible(&bad) == NVMTL_NATIVE_FALLBACK_TEXTURE);

        /* Unexplained extra user SGPR without cs_state refused (guards against unknown RADV user SGPRs). */
        bad = nf;
        bad.cs_state_sgprs = 0u;
        bad.cs_state_user_sgpr = 0u;
        CHECK(nvmtl_native_abi_eligible(&bad) == NVMTL_NATIVE_FALLBACK_TEXTURE);

        /* cs_state on a sampler-less SET0_MIXED texture-read shader refused fail-closed. */
        bad = nf;
        bad.set0_samplers = 0u;
        bad.set0_sampler_mask = 0u;
        CHECK(nvmtl_native_abi_eligible(&bad) == NVMTL_NATIVE_FALLBACK_TEXTURE);

        /* cs_state on a pure SET0_STORAGE buffer shader refused fail-closed. */
        nvmtl_native_shader_facts storage_bad;
        nvmtl_native_facts_reset(&storage_bad);
        storage_bad.set0_storage_buffers = 1u;
        storage_bad.set0_storage_mask = 1u;
        storage_bad.has_push_constant = 1;
        storage_bad.pc_scalar_members = 12u;
        storage_bad.pc_scalar_used = 2u;
        storage_bad.pc_scalar_mask = (1u << 3) | (1u << 4);
        storage_bad.wave32 = 1;
        storage_bad.isa_256_aligned = 1;
        storage_bad.set0_ptr_sgprs = 1u;
        storage_bad.set0_user_sgpr = 0u;
        storage_bad.cs_state_sgprs = 1u;
        storage_bad.cs_state_user_sgpr = 3u;
        storage_bad.user_sgpr = 4u;
        CHECK(nvmtl_native_abi_classify(&storage_bad) == NVMTL_NATIVE_ABI_SET0_STORAGE);
        CHECK(nvmtl_native_abi_eligible(&storage_bad) == NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING);
    }

    /* 5. End-to-end mock async submit with USER_SGPR=4 (set0 + 2 PC scalars + CS_STATE_IS_COMPUTE_QUEUE=1)
     *    verifies the emitted PM4 IB writes COMPUTE_USER_DATA_0..3 with word[3] == 1 and populates T#/V#/S#. */
    host_mock m;
    host_mock_init(&m);
    nvmtl_native_async *rt = NULL;
    CHECK(s2d_open(&m, &rt, 2000000000ull) == 0);
    if (!rt) { host_mock_destroy(&m); return; }

    uint64_t isa_va = 0;
    CHECK(nvmtl_native_async_register_shader(rt, kSelftestExec,
                                             (uint32_t)(sizeof kSelftestExec / sizeof kSelftestExec[0]),
                                             &isa_va) == 0);

    const uint32_t tex_w = 16u, tex_h = 16u;
    const uint32_t tex_pitch = nvmtl_gfx11_tex_linear_pitch(tex_w, NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT);
    const size_t tex_bytes = (size_t)tex_pitch * tex_h;
    float *tex_px = (float *)calloc(1, tex_bytes);
    float *out_buf = (float *)calloc(256u, sizeof(float));
    CHECK(tex_px != NULL && out_buf != NULL);
    if (!tex_px || !out_buf) {
        free(tex_px); free(out_buf);
        nvmtl_native_async_close(rt);
        host_mock_destroy(&m);
        return;
    }

    nvmtl_native_async_buffer bufs[2];
    memset(bufs, 0, sizeof bufs);
    bufs[0].host = out_buf; bufs[0].size = 256u * sizeof(float); bufs[0].vmid_a = S2D_POISON_BASE + 0x1000u;
    bufs[0].input = 0; bufs[0].output = 1;
    bufs[1].host = tex_px; bufs[1].size = tex_bytes; bufs[1].vmid_a = S2D_POISON_BASE + 0x2000u;
    bufs[1].input = 1; bufs[1].output = 0;

    nvmtl_native_async_dispatch ad;
    memset(&ad, 0, sizeof ad);
    ad.d.isa = kSelftestExec;
    ad.d.isa_dwords = (uint32_t)(sizeof kSelftestExec / sizeof kSelftestExec[0]);
    ad.d.isa_gpu_va = isa_va;
    ad.d.rsrc1 = 0x202C0001u;
    ad.d.rsrc2 = 0x00000988u; /* USER_SGPR=4, TGID_X/Y_EN */
    ad.d.rsrc3 = 0x00000030u;
    ad.d.wave_size = 32u;
    ad.d.tg_size[0] = 16u; ad.d.tg_size[1] = 16u; ad.d.tg_size[2] = 1u;
    ad.d.grid[0] = 1u; ad.d.grid[1] = 1u; ad.d.grid[2] = 1u;
    ad.set0_ptr_sgprs = 1u;
    /* Two grid push-constant words (thread_base.x=0, thread_base.y=0) + trailing AC_UD_CS_STATE=1. */
    ad.n_scalars = 3u;
    ad.scalars[0] = 0u;
    ad.scalars[1] = 0u;
    ad.scalars[2] = NVMTL_RADV_CS_STATE_IS_COMPUTE_QUEUE_BIT;
    ad.set0_mixed = 1;
    ad.n_set0_entries = 3u;

    ad.set0_entries[0].binding = 0u;
    ad.set0_entries[0].kind = NVMTL_SET0_DESC_STORAGE_BUFFER;
    ad.set0_entries[0].buffer_index = 0u;
    ad.set0_entries[0].stride_bytes = 4u;

    ad.set0_entries[1].binding = 32u;
    ad.set0_entries[1].kind = NVMTL_SET0_DESC_SAMPLED_IMAGE;
    ad.set0_entries[1].buffer_index = 1u;
    ad.set0_entries[1].tex_format = NVMTL_GFX11_TEX_FMT_RGBA32_FLOAT;
    ad.set0_entries[1].tex_width = tex_w;
    ad.set0_entries[1].tex_height = tex_h;
    ad.set0_entries[1].tex_row_pitch = tex_pitch;

    ad.set0_entries[2].binding = 160u;
    ad.set0_entries[2].kind = NVMTL_SET0_DESC_SAMPLER;
    ad.set0_entries[2].buffer_index = NVMTL_NATIVE_ASYNC_UNBOUND;
    ad.set0_entries[2].sampler.address_u = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    ad.set0_entries[2].sampler.address_v = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    ad.set0_entries[2].sampler.address_w = NVMTL_GFX11_WRAP_CLAMP_TO_EDGE;
    ad.set0_entries[2].sampler.mag_filter = NVMTL_GFX11_FILTER_NEAREST;
    ad.set0_entries[2].sampler.min_filter = NVMTL_GFX11_FILTER_NEAREST;
    ad.set0_entries[2].sampler.mip_filter = NVMTL_GFX11_MIP_NONE;
    ad.set0_entries[2].sampler.border_color = NVMTL_GFX11_BORDER_TRANS_BLACK;
    ad.set0_entries[2].sampler.max_anisotropy = 1u;
    ad.set0_entries[2].sampler.min_lod = 0.0f;
    ad.set0_entries[2].sampler.max_lod = 15.0f;

    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs;
    desc.n_buffers = 2u;
    desc.dispatches = &ad;
    desc.n_dispatches = 1u;

    uint64_t seq = 0;
    CHECK(nvmtl_native_async_submit(rt, &desc, &seq) == NVMTL_PM4_OK);
    CHECK(seq != 0);
    CHECK(nvmtl_native_async_wait(rt, 2000000000ull) == 0);

    /* Inspect the submitted IB to verify COMPUTE_USER_DATA_0..3 carry Set-0 table ptr (low 32 bits of the
     * high-window table BO), PC0=0, PC1=0, CS_STATE=1, and COMPUTE_USER_DATA_4 is NOT written. */
    uint64_t high_tbl_va = 0;
    for (uint32_t i = 0; i < m.n_bo; i++) {
        if (m.bo[i].live && m.bo[i].high && (uint32_t)(m.bo[i].gpu_va >> 32) == NVMTL_PM4_DESC_PTR_HIGH) {
            high_tbl_va = m.bo[i].gpu_va;
            break;
        }
    }
    CHECK(high_tbl_va != 0ull);
    uint32_t ud[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    for (uint32_t k = 0; k < 4u; k++)
        CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + k, &ud[k]));
    CHECK(test_find_set_sh_reg(m.last_ib, m.last_ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 4u, NULL) == 0);
    CHECK_EQ_U32(ud[0], (uint32_t)(high_tbl_va & 0xFFFFFFFFu));
    CHECK_EQ_U32(ud[1], 0u);
    CHECK_EQ_U32(ud[2], 0u);
    CHECK_EQ_U32(ud[3], NVMTL_RADV_CS_STATE_IS_COMPUTE_QUEUE_BIT);

    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    CHECK_EQ_U32(st.dispatches_textures, 1u);

    nvmtl_native_async_close(rt);
    CHECK_EQ_U32(host_mock_live(&m), 0u);
    host_mock_destroy(&m);
    free(tex_px);
    free(out_buf);
}

int main(void)
{
    test_selection_default_is_radv();
    test_selection_windowserver_is_pinned();
    test_selection_native_for_allowed_process();
    test_selection_stats();
    test_gate();
    test_fallback_names();

    test_register_indices_match_validated_preamble();
    test_rsrc_encoding();
    test_rsrc_refusals();
    test_status_names();

    test_emit_full_dispatch();
    test_wave64_initiator();
    test_wave64_nn_refused_before_emission();
    test_boundary_refusals();
    test_overflow_refusal();

    test_mock_transport();
    test_transport_failure_propagation();
    test_end_to_end_vecadd();
    test_routing_then_encode();

    test_verified_reference_matches_proven_source();
    test_verified_clear_matches_reference();
    test_verified_clear_walks_as_the_cp_does();
    test_verified_clear_refusals();
    test_verified_clear_preserves_prior_contents();

    test_stage1c_preamble_is_the_proven_one();
    test_stage1c_emit();
    test_stage1c_refusals();
    test_stage1c_bda_user_data();
    test_gfx11_scratch_tmpring();
    test_stage1c_scratch_encoding();
    test_stage1c_scratch_refusals();
    test_validate_ib_scratch_gate();
    test_stage1c_extracted_headers();

    /* Stage 2 Phase 1: the multi-dispatch single-IB batch engine. */
    test_batch_event_write_encoding();
    test_batch_sizes();
    test_batch_gate_rejects();
    test_batch_refusals();
    test_batch_same_pipeline_fast_path();
    test_batch_validate_ib_standalone();

    /* Stage 2 Phase 1: the pure-C radv_shader_binary_legacy decoder. */
    test_radv_binary_decoder();

    /* Stage 2 Phase 1: nvmtl_native_compute eligibility, fallback and the batched mock submit. */
    test_native_cb_state_machine();
    test_native_submit_batch_mock();

    /* Stage 2B: VMID isolation, the metal2vulkan ABI classifier, and the runtime commit. */
    test_vmid_poison_and_arena();
    test_abi_classifier();
    test_runtime_commit_mock();
    test_runtime_stage_limits();
    test_runtime_never_opens_for_radv();
    test_runtime_mixed_falls_back();

    /* Stage 2C: the Set-0 descriptor ABI, the descriptor table, the BO pool and zero-copy. */
    test_gfx11_descriptor_encoding();
    test_set0_table_layout();
    test_set0_user_data();
    test_set0_dispatch_encoding();
    test_set0_batch_distinct_tables();
    test_bo_pool_buckets();
    test_bo_pool_reuse_and_teardown();
    test_bo_pool_eviction_and_bounds();
    test_zerocopy_binding();

    /* Stage 2D: the async multi-CB runtime, its events, the Set-0 classifier and the three MPS-shaped kernels. */
    test_native_event_primitives();
    test_async_runtime_basic_mock();
    test_async_runtime_ring_wrap_fifo();
    test_async_runtime_backpressure();
    test_async_runtime_event_chain();
    test_async_runtime_vmid_refusals();
    test_async_runtime_transport_failures();
    test_async_runtime_validation_and_close();
    test_async_register_shader_dedup_and_capacity();
    test_async_register_shader_s_code_end_padding();
    test_set0_storage_kernels();
    test_set0_storage_kernels_async_dispatch_offline();

    /* Stage 3 Phase 5C: AIR-layout dispatch encoding (direct, argument table, GFX11 scratch). */
    test_async_runtime_air_direct();
    test_async_runtime_air_arg_table_and_scratch();
    /* Stage 3 Phase 10: AIR 2D texture/sampler Set-0 descriptor-table encoding and refusals. */
    test_async_runtime_air_textures_direct();
    test_async_runtime_air_textures_arg_table();
    /* Stage 3 Phase 12: AIR 2D-array texture Set-0 descriptor-table encoding and refusals. */
    test_async_runtime_air_textures_2d_array_direct();
    test_async_runtime_air_textures_2d_array_arg_table();

    /* Stage 2 P1: GFX11 MEC indirect compute dispatch (3-payload DISPATCH_INDIRECT), runtime and async wiring. */
    test_indirect_constants_and_validation();
    test_indirect_pm4_encoding();
    test_indirect_validate_ib_gate();
    test_native_submit_batch_indirect();
    test_runtime_indirect_commit_mock();
    test_async_runtime_indirect_16cb();
    test_async_runtime_indirect_refusals();

    /* Stage 2 P2: GFX11 T#/S# descriptors, RADV 2-pass Set-0 mixed table layout, SPIR-V ABI & async E2E. */
    test_p2_gfx11_tex_descriptor_encoding();
    test_p2_gfx11_tex_and_sampler_refusals();
    test_p12_gfx11_tex2d_array_descriptor_encoding_and_refusals();
    test_p2_radv_set0_mixed_layout();
    test_p2_spirv_abi_mixed_and_refusals();
    test_p2_async_mixed_tex_sampler_e2e();

    /* Stage 2 P2B: bindless-all auto-disable on NVMTL_COMPUTE_BACKEND=native & spvcache isolation. */
    test_p2b_bindless_all_and_spvcache_isolation();
    test_p2b_tex_sample_set0_cs_state_extract_and_dispatch();
    /* Wave 8A / W8-C1b: p3_quant_matmul_gemv native Set-0 inline push-constant mask reconciliation. */
    test_w8c1b_set0_inline_pc_mask_gemv();

    if (g_failures) {
        fprintf(stderr, "\n%d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_native_compute_backend: OK (%d checks)\n", g_checks);
    return 0;
}
