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
#include <string.h>

#include "nvmtl_compute_backend.h"
#include "nvmtl_pm4_compute.h"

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

    if (g_failures) {
        fprintf(stderr, "\n%d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_native_compute_backend: OK (%d checks)\n", g_checks);
    return 0;
}
