/*
 * Offline unit/integration tests for the Stage 3 Phase 5 strict-opt-in loader and AIR PM4 layout helpers.
 *
 * CPU only: no Vulkan, no Metal, no IOKit, no device, no GPU submission. The default mode (no arguments) tests
 * the pure selection rule, the no-dlopen default invariant, missing-dylib / unsupported-request fail-closed
 * behavior, and the synthetic direct / overflow-argument-table / GFX11-scratch PM4 encodings. The --compile
 * mode reads one AIR fixture, compiles it through NVMTL_AIR_NIR_DYLIB (set by the Python test), and emits and
 * validates a PM4 IB for the resulting layout.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#define _DARWIN_C_SOURCE 1
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_nir_isa_cache.h"
#include "nvmtl_gfx11_spi_baryc.h"
#include "nvmtl_native_compute.h"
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
        fprintf(stderr, "FAIL %s:%d: %s == %u (0x%X), expected %u (0x%X)\n", __FILE__, __LINE__, #a, a_, a_, b_, b_); \
        g_failures++; \
    } \
} while (0)

#define CHECK_EQ_U64(a, b) do { \
    g_checks++; \
    const uint64_t a_ = (uint64_t)(a), b_ = (uint64_t)(b); \
    if (a_ != b_) { \
        fprintf(stderr, "FAIL %s:%d: %s == 0x%llX, expected 0x%llX\n", __FILE__, __LINE__, #a, \
                (unsigned long long)a_, (unsigned long long)b_); \
        g_failures++; \
    } \
} while (0)

static void clear_env(void)
{
    unsetenv("NVMTL_COMPUTE_BACKEND");
    unsetenv("NVMTL_AIR_COMPILER");
    unsetenv("NVMTL_AIR_COMPILER_TEX");
    unsetenv("NVMTL_AIR_COMPILER_PHASE15");
    unsetenv("NVMTL_AIR_COMPILER_FC");
    unsetenv("NVMTL_AIR_COMPILER_ARGBUF");
    unsetenv("NVMTL_AIR_COMPILER_TEX3D");
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    unsetenv("NVMTL_AIR_NIR_DYLIB");
    unsetenv("NVMTL_RENDER_G2_AIR_NIR");
    unsetenv("NVMTL_AIR_NIR_CACHE");
    unsetenv("NVMTL_AIR_NIR_CACHE_DIR");
    unsetenv("NULLARC_AIR_FC_SPEC");
}

static void set_env(const char *backend, const char *compiler, const char *dylib)
{
    if (backend) setenv("NVMTL_COMPUTE_BACKEND", backend, 1); else unsetenv("NVMTL_COMPUTE_BACKEND");
    if (compiler) setenv("NVMTL_AIR_COMPILER", compiler, 1); else unsetenv("NVMTL_AIR_COMPILER");
    if (dylib) setenv("NVMTL_AIR_NIR_DYLIB", dylib, 1); else unsetenv("NVMTL_AIR_NIR_DYLIB");
}

static nvmtl_air_nir_opts make_opts(uint32_t x, uint32_t y, uint32_t z)
{
    nvmtl_air_nir_opts o;
    memset(&o, 0, sizeof o);
    o.stage = 1;
    o.wave_size = 32;
    o.tg[0] = x; o.tg[1] = y; o.tg[2] = z;
    return o;
}

static void test_selection_rule(void)
{
    CHECK_EQ_U32(nvmtl_air_nir_selected(NULL, NULL, "MyApp"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("radv", "nir", "MyApp"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", NULL, "MyApp"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", "", "MyApp"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", "spirv", "MyApp"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", "NIR", "MyApp"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", "nir ", "MyApp"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", "nir", "MyApp"), 1);
    CHECK_EQ_U32(nvmtl_air_nir_selected("Native", "nir", "MyApp"), 0);
    /* Hard exclusions win even when both env selectors are exact. */
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", "nir", "WindowServer"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", "nir", "loginwindow"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", "nir", "CoreDisplay"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", "nir", "Dock"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", "nir", "WindowManager"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_selected("native", "nir", NULL), 0);

    /* Phase 10: NVMTL_AIR_COMPILER_TEX opt-in (default OFF; only exact "1" enables). */
    CHECK_EQ_U32(nvmtl_air_nir_textures_selected(NULL), 0);
    CHECK_EQ_U32(nvmtl_air_nir_textures_selected(""), 0);
    CHECK_EQ_U32(nvmtl_air_nir_textures_selected("0"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_textures_selected("true"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_textures_selected("1 "), 0);
    CHECK_EQ_U32(nvmtl_air_nir_textures_selected("10"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_textures_selected("1"), 1);
}

static void test_default_never_dlopens(void)
{
    nvmtl_air_nir_telemetry t;
    nvmtl_air_nir_compiled c;
    nvmtl_air_nir_opts opts = make_opts(64, 1, 1);
    char err[256];

    /* Default, explicit "spirv", and a bogus dylib path: the loader must refuse before any dlopen, leaving every
     * counter at zero (in particular dlopen_failures and attempts). */
    static const char *const compilers[] = { NULL, "", "spirv", "SPIRV", "1" };
    for (size_t i = 0; i < sizeof compilers / sizeof compilers[0]; i++) {
        nvmtl_air_nir_loader_reset();
        nvmtl_air_nir_telemetry_reset();
        set_env("native", compilers[i], "/nonexistent/nullarc-default-must-not-open.dylib");
        CHECK_EQ_U32(nvmtl_air_nir_enabled(), 0);
        memset(&c, 0, sizeof c);
        err[0] = 0;
        const int rc = nvmtl_air_nir_compile("define void @k() { ret void }", &opts, &c, err, sizeof err);
        CHECK_EQ_U32(rc, NVMTL_AIR_NIR_ERR_NOT_SELECTED);
        nvmtl_air_nir_telemetry_get(&t);
        CHECK_EQ_U64(t.attempts, 0);
        CHECK_EQ_U64(t.hits, 0);
        CHECK_EQ_U64(t.fallbacks, 0);
        CHECK_EQ_U64(t.dlopen_ok, 0);
        CHECK_EQ_U64(t.dlopen_failures, 0);
        CHECK_EQ_U64(t.abi_mismatches, 0);
        CHECK_EQ_U64(t.compile_failures, 0);
        CHECK_EQ_U64(t.unsupported_fallbacks, 0);
        CHECK(c.isa == NULL);
    }

    /* Backend not native: NVMTL_AIR_COMPILER=nir alone must also refuse without dlopen. */
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("radv", "nir", "/nonexistent/nullarc-default-must-not-open.dylib");
    CHECK_EQ_U32(nvmtl_air_nir_enabled(), 0);
    memset(&c, 0, sizeof c);
    CHECK_EQ_U32(nvmtl_air_nir_compile("define void @k() { ret void }", &opts, &c, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_NOT_SELECTED);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.attempts, 0);
    CHECK_EQ_U64(t.dlopen_failures, 0);
    CHECK_EQ_U64(t.fallbacks, 0);
    clear_env();
}

static void test_missing_dylib_fails_closed(void)
{
    nvmtl_air_nir_telemetry t;
    nvmtl_air_nir_compiled c;
    nvmtl_air_nir_opts opts = make_opts(64, 1, 1);
    char err[256];

    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-phase5-missing.dylib");
    CHECK_EQ_U32(nvmtl_air_nir_enabled(), 1);
    CHECK(strstr(nvmtl_air_nir_dylib_path(), "nullarc-phase5-missing") != NULL);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    const int rc = nvmtl_air_nir_compile("define void @k() { ret void }", &opts, &c, err, sizeof err);
    CHECK(rc != 0 && rc != NVMTL_AIR_NIR_ERR_NOT_SELECTED);
    CHECK(err[0] != 0);
    CHECK(c.isa == NULL);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.attempts, 1);
    CHECK_EQ_U64(t.hits, 0);
    CHECK_EQ_U64(t.fallbacks, 1);
    CHECK_EQ_U64(t.dlopen_ok, 0);
    CHECK_EQ_U64(t.dlopen_failures, 1);
    CHECK_EQ_U64(t.abi_mismatches, 0);
    CHECK_EQ_U64(t.compile_failures, 0);
    CHECK_EQ_U64(t.unsupported_fallbacks, 0);
    clear_env();
}

static void test_texture_and_indirect_fall_back_before_dlopen(void)
{
    nvmtl_air_nir_telemetry t;
    nvmtl_air_nir_compiled c;
    nvmtl_air_nir_opts opts = make_opts(64, 1, 1);
    char err[256];

    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-phase5-flags.dylib");
    static const uint32_t flags[] = { NVMTL_AIR_NIR_FLAG_INDIRECT, NVMTL_AIR_NIR_FLAG_TEXTURE,
                                      NVMTL_AIR_NIR_FLAG_INDIRECT | NVMTL_AIR_NIR_FLAG_TEXTURE };
    for (size_t i = 0; i < sizeof flags / sizeof flags[0]; i++) {
        opts.flags = flags[i];
        memset(&c, 0, sizeof c);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile("define void @k() { ret void }", &opts, &c, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK(err[0] != 0);
        CHECK(c.isa == NULL);
    }
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.attempts, 3);
    CHECK_EQ_U64(t.fallbacks, 3);
    CHECK_EQ_U64(t.unsupported_fallbacks, 3); /* intentional fail-closed capability refusals */
    CHECK_EQ_U64(t.compile_failures, 0);      /* MUST stay 0: not compiler errors */
    CHECK_EQ_U64(t.dlopen_failures, 0);       /* flags refused before any dlopen */
    CHECK_EQ_U64(t.dlopen_ok, 0);
    CHECK_EQ_U64(t.hits, 0);

    /* Unexpected request-argument error (bad wave_size) still counts as compile_failures, NOT unsupported_fallbacks. */
    opts.flags = 0;
    opts.wave_size = 64;
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile("define void @k() { ret void }", &opts, &c, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_ARG);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.attempts, 4);
    CHECK_EQ_U64(t.fallbacks, 4);
    CHECK_EQ_U64(t.unsupported_fallbacks, 3);
    CHECK_EQ_U64(t.compile_failures, 1);
    opts.wave_size = 32;

    /* Phase 10: with NVMTL_AIR_COMPILER_TEX=1, NVMTL_AIR_NIR_FLAG_TEXTURE passes the pre-dlopen gate
     * (reaches dlopen and fails closed cleanly on the missing dylib), while NVMTL_AIR_NIR_FLAG_INDIRECT
     * STILL fails closed before dlopen. */
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    setenv("NVMTL_AIR_COMPILER_TEX", "1", 1);
    CHECK_EQ_U32(nvmtl_air_nir_textures_enabled(), 1);
    opts.flags = NVMTL_AIR_NIR_FLAG_INDIRECT | NVMTL_AIR_NIR_FLAG_TEXTURE;
    memset(&c, 0, sizeof c);
    CHECK_EQ_U32(nvmtl_air_nir_compile("define void @k() { ret void }", &opts, &c, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    opts.flags = NVMTL_AIR_NIR_FLAG_TEXTURE;
    memset(&c, 0, sizeof c);
    CHECK_EQ_U32(nvmtl_air_nir_compile("define void @k() { ret void }", &opts, &c, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.attempts, 2);
    CHECK_EQ_U64(t.unsupported_fallbacks, 1);
    CHECK_EQ_U64(t.dlopen_failures, 1);
    CHECK_EQ_U64(t.compile_failures, 0);
    clear_env();
}

/* ---- synthetic PM4 helper tests ------------------------------------------------------------------------------- */

typedef struct {
    uint32_t isa[2];
    nvmtl_air_nir_compiled c;
} synthetic_shader;

static void synthetic_init(synthetic_shader *s, uint32_t user_sgpr, int scratch)
{
    memset(s, 0, sizeof *s);
    s->isa[0] = NVMTL_GFX11_S_NOP;
    s->isa[1] = NVMTL_GFX11_S_ENDPGM;
    s->c.isa = (uint8_t *)s->isa;
    s->c.isa_bytes = sizeof s->isa;
    s->c.instructions = 2;
    s->c.vgprs = 16;
    s->c.sgprs = 32;
    s->c.lds_bytes = 0;
    s->c.wave_size = 32;
    s->c.tg[0] = 64; s->c.tg[1] = 1; s->c.tg[2] = 1;
    s->c.user_sgpr_count = user_sgpr;
    s->c.rsrc1 = (1u << NVMTL_RSRC1_VGPRS_SHIFT) | NVMTL_RSRC1_DX10_CLAMP;
    s->c.rsrc2 = ((user_sgpr << NVMTL_RSRC2_USER_SGPR_SHIFT) & NVMTL_RSRC2_USER_SGPR_MASK);
    s->c.rsrc3 = 0;
    if (scratch) {
        s->c.scratch_bytes_per_wave = 256;
        s->c.rsrc2 |= NVMTL_RSRC2_SCRATCH_EN;
    }
}

static void fill_direct_synthetic(synthetic_shader *s)
{
    /* Two buffers (words 0..3) and one scalar (word 4): user_sgpr 5. */
    synthetic_init(s, 5, 0);
    s->c.arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->c.n_buffers = 2;
    s->c.n_scalars = 1;
    s->c.n_arg_slots = 3;
    s->c.arg_slots[0] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 0, 0, 2 };
    s->c.arg_slots[1] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 1, 2, 2 };
    s->c.arg_slots[2] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_SCALAR, 0, 4, 1 };
}

static void fill_overflow_synthetic(synthetic_shader *s)
{
    /* 9 buffers + 4 scalars = 88-byte table, USER_DATA[0:1] table pointer, user_sgpr 2. */
    synthetic_init(s, 2, 0);
    s->c.arg_abi = NULLARC_AIR_NIR_LAYOUT_ARG_TABLE;
    s->c.arg_buffer_bytes = 88;
    s->c.n_buffers = 9;
    s->c.n_scalars = 4;
    s->c.n_arg_slots = 13;
    for (uint32_t i = 0; i < 9; i++)
        s->c.arg_slots[i] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, i, i * 8u, 8 };
    for (uint32_t i = 0; i < 4; i++)
        s->c.arg_slots[9 + i] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_SCALAR, i, 72u + i * 4u, 4 };
}

static void fill_bindings_common(nvmtl_air_nir_bindings *b, const nvmtl_air_nir_compiled *c)
{
    memset(b, 0, sizeof *b);
    b->n_buffers = c->n_buffers;
    b->n_scalars = c->n_scalars;
    for (uint32_t i = 0; i < c->n_buffers; i++)
        b->buffer_va[i] = 0x10000000ull + (uint64_t)i * 0x10000ull;
    for (uint32_t i = 0; i < c->n_scalars; i++)
        b->scalar[i] = 1000u + i;
    b->arg_table_va = 0x20000000ull;
    if (c->has_textures)
        b->desc_table_va = 0x50000000ull;
    b->isa_gpu_va = 0x400000ull;
    b->grid[0] = 3; b->grid[1] = 2; b->grid[2] = 1;
    b->tg[0] = c->tg[0]; b->tg[1] = c->tg[1]; b->tg[2] = c->tg[2];
    if (c->scratch_bytes_per_wave) {
        const uint64_t stride = (uint64_t)(c->scratch_bytes_per_wave | 256u);
        b->scratch_va = 0x300000ull;
        b->scratch_size = 512ull * stride;
    }
}

/* Find the value written to a COMPUTE SH register by a SET_SH_REG packet. Returns 1 when found; the last
 * occurrence wins because the Stage 1C preamble primes some registers (e.g. TMPRING_SIZE=0) before the kernel's
 * own state packet writes them. */
static int find_set_sh_reg(const uint32_t *ib, size_t dwords, uint32_t sh_reg, uint32_t *value)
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

static void test_direct_user_data_pm4(void)
{
    synthetic_shader s;
    fill_direct_synthetic(&s);
    nvmtl_air_nir_bindings b;
    fill_bindings_common(&b, &s.c);

    uint32_t words[NULLARC_AIR_NIR_MAX_USER_DATA];
    uint32_t nwords = 0;
    char err[256] = {0};
    CHECK_EQ_U32(nvmtl_air_nir_build_user_data(&s.c, &b, words, &nwords, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(nwords, 5);
    CHECK_EQ_U32(words[0], (uint32_t)0x10000000ull);
    CHECK_EQ_U32(words[1], 0);
    CHECK_EQ_U32(words[2], (uint32_t)0x10010000ull);
    CHECK_EQ_U32(words[3], 0);
    CHECK_EQ_U32(words[4], 1000u);

    nvmtl_pm4_stage1c_dispatch d;
    CHECK_EQ_U32(nvmtl_air_nir_prepare_dispatch(&s.c, &b, &d, err, sizeof err), NVMTL_PM4_OK);
    CHECK_EQ_U32(d.n_user_data, 5);
    CHECK_EQ_U32(d.user_data[4], 1000u);
    CHECK_EQ_U32(d.scratch_bytes_per_wave, 0);

    uint32_t ib[512];
    size_t ib_dwords = 0;
    CHECK_EQ_U32(nvmtl_native_air_emit_ib(&s.c, &b, ib, 512, &ib_dwords, err, sizeof err), NVMTL_PM4_OK);
    CHECK(ib_dwords > 36);
    uint32_t v = 0;
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 0, &v));
    CHECK_EQ_U32(v, (uint32_t)0x10000000ull);
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 2, &v));
    CHECK_EQ_U32(v, (uint32_t)0x10010000ull);
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 4, &v));
    CHECK_EQ_U32(v, 1000u);
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 5, &v) == 0);

    /* Mismatched tg and missing buffer BDA fail closed. */
    b.tg[0] = 32;
    CHECK_EQ_U32(nvmtl_air_nir_prepare_dispatch(&s.c, &b, &d, err, sizeof err), NVMTL_PM4_ERR_TG_SIZE);
    b.tg[0] = 64;
    b.buffer_va[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_build_user_data(&s.c, &b, words, &nwords, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    CHECK_EQ_U32(nvmtl_air_nir_fill_arg_table(&s.c, &b, words, sizeof words, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_LAYOUT);
}

static void test_overflow_arg_table_pm4(void)
{
    synthetic_shader s;
    fill_overflow_synthetic(&s);
    nvmtl_air_nir_bindings b;
    fill_bindings_common(&b, &s.c);

    uint8_t table[128];
    memset(table, 0xAA, sizeof table);
    char err[256] = {0};
    CHECK_EQ_U32(nvmtl_air_nir_fill_arg_table(&s.c, &b, table, sizeof table, err, sizeof err), NVMTL_AIR_NIR_OK);
    for (uint32_t i = 0; i < 9; i++) {
        uint64_t got = 0;
        memcpy(&got, table + i * 8u, 8u);
        CHECK_EQ_U64(got, 0x10000000ull + (uint64_t)i * 0x10000ull);
    }
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t got = 0;
        memcpy(&got, table + 72u + i * 4u, 4u);
        CHECK_EQ_U32(got, 1000u + i);
    }
    for (uint32_t i = 88; i < sizeof table; i++) CHECK_EQ_U32(table[i], 0xAA); /* only arg_buffer_bytes written */
    /* Too-small destination and unaligned table GPUVA are refused without touching the destination. */
    uint8_t small[64];
    memset(small, 0x55, sizeof small);
    CHECK_EQ_U32(nvmtl_air_nir_fill_arg_table(&s.c, &b, small, sizeof small, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_LAYOUT);
    for (size_t i = 0; i < sizeof small; i++) CHECK_EQ_U32(small[i], 0x55);

    uint32_t words[NULLARC_AIR_NIR_MAX_USER_DATA];
    uint32_t nwords = 0;
    CHECK_EQ_U32(nvmtl_air_nir_build_user_data(&s.c, &b, words, &nwords, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(nwords, 2);
    CHECK_EQ_U32(words[0], (uint32_t)(0x20000000ull & 0xFFFFFFFFu));
    CHECK_EQ_U32(words[1], (uint32_t)(0x20000000ull >> 32));

    nvmtl_pm4_stage1c_dispatch d;
    CHECK_EQ_U32(nvmtl_air_nir_prepare_dispatch(&s.c, &b, &d, err, sizeof err), NVMTL_PM4_OK);
    CHECK_EQ_U32(d.n_user_data, 2);
    CHECK_EQ_U64(d.isa_gpu_va, 0x400000ull);

    uint32_t ib[512];
    size_t ib_dwords = 0;
    CHECK_EQ_U32(nvmtl_native_air_emit_ib(&s.c, &b, ib, 512, &ib_dwords, err, sizeof err), NVMTL_PM4_OK);
    uint32_t v = 0;
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 0, &v));
    CHECK_EQ_U32(v, (uint32_t)(0x20000000ull & 0xFFFFFFFFu));
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 1, &v));
    CHECK_EQ_U32(v, (uint32_t)(0x20000000ull >> 32));
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 2, &v) == 0);

    b.arg_table_va = 0x20000004ull;   /* not 8-byte aligned */
    memset(&d, 0, sizeof d);
    CHECK_EQ_U32(nvmtl_air_nir_prepare_dispatch(&s.c, &b, &d, err, sizeof err), NVMTL_PM4_ERR_STATE);
    b.arg_table_va = 0;
    CHECK_EQ_U32(nvmtl_air_nir_build_user_data(&s.c, &b, words, &nwords, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
}

static void test_scratch_pm4(void)
{
    synthetic_shader s;
    synthetic_init(&s, 5, 1);
    s.c.arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s.c.n_buffers = 2;
    s.c.n_scalars = 1;
    s.c.n_arg_slots = 3;
    s.c.arg_slots[0] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 0, 0, 2 };
    s.c.arg_slots[1] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 1, 2, 2 };
    s.c.arg_slots[2] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_SCALAR, 0, 4, 1 };

    nvmtl_air_nir_bindings b;
    fill_bindings_common(&b, &s.c);
    nvmtl_pm4_stage1c_dispatch d;
    char err[256] = {0};
    CHECK_EQ_U32(nvmtl_air_nir_prepare_dispatch(&s.c, &b, &d, err, sizeof err), NVMTL_PM4_OK);
    CHECK_EQ_U32(d.scratch_bytes_per_wave, 256);
    CHECK_EQ_U64(d.scratch_va, 0x300000ull);
    CHECK_EQ_U64(d.scratch_size, 512ull * (256u | 256u));

    uint32_t ib[512];
    size_t ib_dwords = 0;
    CHECK_EQ_U32(nvmtl_native_air_emit_ib(&s.c, &b, ib, 512, &ib_dwords, err, sizeof err), NVMTL_PM4_OK);
    uint32_t lo = 0, hi = 0, tmpring = 0, expect_tmpring = 0;
    CHECK_EQ_U32(nvmtl_pm4_gfx11_tmpring(256, b.scratch_size, &expect_tmpring, NULL), NVMTL_PM4_OK);
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO, &lo));
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_HI, &hi));
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_TMPRING_SIZE, &tmpring));
    CHECK_EQ_U32(lo, (uint32_t)(0x300000ull >> 8));
    CHECK_EQ_U32(hi, (uint32_t)(0x300000ull >> 40));
    CHECK_EQ_U32(tmpring, expect_tmpring);
    CHECK(tmpring != 0);

    /* Scratch is fail-closed: a required scratch BO absent, or a BO supplied to a scratch-free shader. */
    nvmtl_air_nir_bindings nos = b;
    nos.scratch_va = 0; nos.scratch_size = 0;
    CHECK_EQ_U32(nvmtl_air_nir_prepare_dispatch(&s.c, &nos, &d, err, sizeof err), NVMTL_PM4_ERR_SCRATCH);
    synthetic_shader sf;
    fill_direct_synthetic(&sf);
    nvmtl_air_nir_bindings bf;
    fill_bindings_common(&bf, &sf.c);
    bf.scratch_va = 0x300000ull; bf.scratch_size = 131072ull;
    CHECK_EQ_U32(nvmtl_air_nir_prepare_dispatch(&sf.c, &bf, &d, err, sizeof err), NVMTL_PM4_ERR_SCRATCH);
}

static void test_emit_full_dispatch_overflow_scratch(void)
{
    /* The wide fixture's compiled shape also exercises the emitter's full Stage 1C path. */
    synthetic_shader s;
    fill_overflow_synthetic(&s);
    s.c.scratch_bytes_per_wave = 256;
    s.c.rsrc2 |= NVMTL_RSRC2_SCRATCH_EN;
    nvmtl_air_nir_bindings b;
    fill_bindings_common(&b, &s.c);
    uint32_t ib[512];
    size_t ib_dwords = 0;
    char err[256] = {0};
    CHECK_EQ_U32(nvmtl_native_air_emit_ib(&s.c, &b, ib, 512, &ib_dwords, err, sizeof err), NVMTL_PM4_OK);
    size_t bad = 0;
    CHECK_EQ_U32(nvmtl_pm4_validate_ib(ib, ib_dwords, &bad), NVMTL_PM4_OK);
    CHECK_EQ_U32(ib[ib_dwords - 1u], 0xffff1000u);
    CHECK_EQ_U32(ib[ib_dwords - 2u], 0xffff1000u);
    uint32_t tmpring = 0;
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_TMPRING_SIZE, &tmpring));
    CHECK(tmpring != 0);
}

static void test_layout_binding_map_and_telemetry(void)
{
    synthetic_shader s;
    fill_direct_synthetic(&s);
    s.c.layout_valid = 1;
    s.c.buffer_binding[0] = 4u;
    s.c.buffer_binding[1] = 7u;
    s.c.buffer_type_size[0] = 4u;
    s.c.buffer_type_size[1] = 8u;
    s.c.buffer_type_align[0] = 4u;
    s.c.buffer_type_align[1] = 8u;
    s.c.scalar_binding[0] = 9u;
    s.c.scalar_bytes[0] = 4u;

    nvmtl_air_nir_layout l;
    char err[256] = {0};
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(l.arg_abi, NULLARC_AIR_NIR_LAYOUT_DIRECT);
    CHECK_EQ_U32(l.user_sgpr_count, 5u);
    CHECK_EQ_U32(l.n_buffers, 2u);
    CHECK_EQ_U32(l.n_scalars, 1u);
    CHECK_EQ_U32(l.n_arg_slots, 3u);
    CHECK_EQ_U32(l.buffer_binding[0], 4u);
    CHECK_EQ_U32(l.buffer_binding[1], 7u);
    CHECK_EQ_U32(l.buffer_type_size[1], 8u);
    CHECK_EQ_U32(l.buffer_type_align[1], 8u);
    CHECK_EQ_U32(l.scalar_binding[0], 9u);
    CHECK_EQ_U32(l.scalar_bytes[0], 4u);
    CHECK_EQ_U32(l.slots[0].kind, NULLARC_AIR_NIR_SLOT_BUFFER);
    CHECK_EQ_U32(l.slots[2].offset, 4u);

    /* A compile without a parsed AIR binding map fails closed. */
    s.c.layout_valid = 0;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    CHECK(err[0] != 0);
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(NULL, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_ARG);
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, NULL, err, sizeof err), NVMTL_AIR_NIR_ERR_ARG);

    /* Phase 5C telemetry counter: only a non-zero note increments; reset clears it. */
    nvmtl_air_nir_telemetry_reset();
    nvmtl_air_nir_note_dispatch(3u);
    nvmtl_air_nir_note_dispatch(0u);
    nvmtl_air_nir_telemetry t;
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.dispatches_air_nir, 3u);
    CHECK_EQ_U64(t.attempts, 0u);
    CHECK_EQ_U64(t.hits, 0u);
    nvmtl_air_nir_note_dispatch(2u);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.dispatches_air_nir, 5u);
    nvmtl_air_nir_telemetry_reset();
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.dispatches_air_nir, 0u);
}

static void test_graphics_selection_and_fail_closed_defaults(void)
{
    /* Pure selection rule: default OFF; only exact "nir" enables Graphics ABI v2. */
    CHECK_EQ_U32(nvmtl_air_nir_graphics_selected(NULL), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_graphics_selected(""), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_graphics_selected("spirv"), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_graphics_selected("NIR"), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_graphics_selected("nir "), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_graphics_selected("1"), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_graphics_selected("nir"), 1u);

    /* Default OFF must never call dlopen or touch telemetry counters. */
    nvmtl_air_nir_telemetry t;
    nullarc_air_nir_graphics_result_t r;
    nvmtl_air_nir_graphics_opts gopts;
    memset(&gopts, 0, sizeof gopts);
    gopts.stage = NULLARC_AIR_NIR_STAGE_VERTEX;
    gopts.wave_size = 32u;
    gopts.flags = 0u;
    char err[256];

    static const char *const vals[] = { NULL, "", "spirv", "NIR", "1" };
    for (size_t i = 0; i < sizeof vals / sizeof vals[0]; i++) {
        nvmtl_air_nir_loader_reset();
        nvmtl_air_nir_telemetry_reset();
        clear_env();
        if (vals[i]) setenv("NVMTL_AIR_GRAPHICS_COMPILER", vals[i], 1);
        setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-gfx-must-not-open.dylib", 1);
        CHECK_EQ_U32(nvmtl_air_nir_graphics_enabled(), 0u);
        err[0] = 0;
        const int rc = nvmtl_air_nir_compile_graphics("define void @v() { ret void }", &gopts, &r, err, sizeof err);
        CHECK_EQ_U32(rc, NVMTL_AIR_NIR_ERR_NOT_SELECTED);
        CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_NOT_SELECTED);
        CHECK(r.isa == NULL);
        CHECK(r.isa_bytes == 0);
        nvmtl_air_nir_telemetry_get(&t);
        CHECK_EQ_U64(t.graphics_attempts, 0u);
        CHECK_EQ_U64(t.graphics_hits, 0u);
        CHECK_EQ_U64(t.graphics_unsupported_fallbacks, 0u);
        CHECK_EQ_U64(t.graphics_compile_failures, 0u);
        CHECK_EQ_U64(t.graphics_abi_unavailable, 0u);
        CHECK_EQ_U64(t.dlopen_failures, 0u);
        nvmtl_air_nir_graphics_result_free(&r);
    }

    /* Opt-in active: invalid stage, wave_size != 32, unknown flag, and missing dylib all fail closed cleanly. */
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    clear_env();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-gfx-missing.dylib", 1);
    CHECK_EQ_U32(nvmtl_air_nir_graphics_enabled(), 1u);

    /* Stage = compute (1) is unsupported by graphics entry point -> unsupported_fallbacks++ before dlopen. */
    gopts.stage = NULLARC_AIR_NIR_STAGE_COMPUTE;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics("define void @k() { ret void }", &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_STAGE);

    /* Wave64 interlock violation -> compile_failures++ before dlopen. */
    gopts.stage = NULLARC_AIR_NIR_STAGE_VERTEX;
    gopts.wave_size = 64u;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics("define void @v() { ret void }", &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_ARG);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG);

    /* Unknown request flag -> unsupported_fallbacks++ before dlopen. */
    gopts.wave_size = 32u;
    gopts.flags = (1u << 7);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics("define void @v() { ret void }", &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);

    /* Missing dylib -> DLOPEN error + graphics_abi_unavailable++. */
    gopts.flags = 0u;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics("define void @v() { ret void }", &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE);
    CHECK(r.isa == NULL);

    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.graphics_attempts, 4u);
    CHECK_EQ_U64(t.graphics_hits, 0u);
    CHECK_EQ_U64(t.graphics_unsupported_fallbacks, 2u);
    CHECK_EQ_U64(t.graphics_compile_failures, 1u);
    CHECK_EQ_U64(t.graphics_abi_unavailable, 1u);
    CHECK_EQ_U64(t.dlopen_failures, 1u);

    /* Reason names are non-NULL and well-defined. */
    CHECK(strcmp(nvmtl_air_nir_graphics_reason_name(NULLARC_AIR_NIR_GFX_REASON_OK), "ok") == 0);
    CHECK(strcmp(nvmtl_air_nir_graphics_reason_name(NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_STAGE),
                 "unsupported_stage") == 0);
    CHECK(strcmp(nvmtl_air_nir_graphics_reason_name(NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE),
                 "abi_unavailable") == 0);
    nvmtl_air_nir_graphics_result_free(NULL);
    clear_env();
}

static void test_g2_air_nir_selection_and_fail_closed(void)
{
    /* Wave 9A W9-NATIVE: pure G2 bridge selector is exact "1" only. */
    CHECK_EQ_U32(nvmtl_air_nir_g2_air_nir_selected(NULL), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_g2_air_nir_selected(""), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_g2_air_nir_selected("0"), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_g2_air_nir_selected("yes"), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_g2_air_nir_selected(" 1"), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_g2_air_nir_selected("10"), 0u);
    CHECK_EQ_U32(nvmtl_air_nir_g2_air_nir_selected("1"), 1u);

    nvmtl_air_nir_graphics_opts gopts;
    memset(&gopts, 0, sizeof gopts);
    gopts.stage = NULLARC_AIR_NIR_STAGE_VERTEX;
    gopts.wave_size = 32u;
    nullarc_air_nir_graphics_result_t r;
    nvmtl_air_nir_telemetry t;
    char err[256];

    /* NVMTL_RENDER_G2_AIR_NIR=1 alone selects the loader (NVMTL_AIR_GRAPHICS_COMPILER stays unset). */
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    clear_env();
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    setenv("NVMTL_RENDER_G2_AIR_NIR", "1", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-g2-bridge-missing.dylib", 1);
    CHECK_EQ_U32(nvmtl_air_nir_g2_air_nir_enabled(), 1u);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2("define void @v() { ret void }", &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE);
    CHECK(r.isa == NULL);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.graphics_attempts, 1u);
    CHECK_EQ_U64(t.graphics_abi_unavailable, 1u);
    CHECK_EQ_U64(t.dlopen_failures, 1u);
    nvmtl_air_nir_graphics_result_free(&r);

    /* Both gates unset: the G2 entry point returns NOT_SELECTED without any dlopen/telemetry. */
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    clear_env();
    unsetenv("NVMTL_AIR_GRAPHICS_COMPILER");
    unsetenv("NVMTL_RENDER_G2_AIR_NIR");
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2("define void @v() { ret void }", &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_NOT_SELECTED);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_NOT_SELECTED);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.graphics_attempts, 0u);
    CHECK_EQ_U64(t.dlopen_failures, 0u);
    nvmtl_air_nir_graphics_result_free(&r);
    clear_env();
}

static void test_texture_desc_table_pm4(void)
{
    /* Direct layout with 1 buffer (USER_DATA[0:1]) + Set-0 T#/S# desc table (USER_DATA[2:3]): user_sgpr 4. */
    synthetic_shader s;
    synthetic_init(&s, 4, 0);
    s.c.arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s.c.n_buffers = 1;
    s.c.n_scalars = 0;
    s.c.has_textures = 1;
    s.c.n_textures = 1;
    s.c.n_samplers = 1;
    s.c.desc_table_sgpr_offset = 2u;
    s.c.desc_table_bytes = 64u;
    s.c.n_tex_slots = 2u;
    s.c.tex_slots[0] = (nvmtl_air_nir_tex_slot){ NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D, 0u, 0u, 0u };
    s.c.tex_slots[1] = (nvmtl_air_nir_tex_slot){ NVMTL_AIR_NIR_TEX_KIND_SAMPLER, 0u, 32u, 0u };
    s.c.n_arg_slots = 2;
    s.c.arg_slots[0] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 0, 0, 2 };
    s.c.arg_slots[1] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_DESC_TABLE, 0, 2, 2 };
    s.c.layout_valid = 1;
    s.c.buffer_binding[0] = 0u;

    nvmtl_air_nir_layout l;
    char err[256] = {0};
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(l.has_textures, 1u);
    CHECK_EQ_U32(l.n_textures, 1u);
    CHECK_EQ_U32(l.n_samplers, 1u);
    CHECK_EQ_U32(l.desc_table_sgpr_offset, 2u);
    CHECK_EQ_U32(l.desc_table_bytes, 64u);
    CHECK_EQ_U32(l.n_tex_slots, 2u);
    CHECK_EQ_U32(l.tex_slots[0].kind, NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D);
    CHECK_EQ_U32(l.tex_slots[1].kind, NVMTL_AIR_NIR_TEX_KIND_SAMPLER);
    CHECK_EQ_U32(l.tex_slots[1].table_byte_off, 32u);

    nvmtl_air_nir_bindings b;
    fill_bindings_common(&b, &s.c);
    uint32_t words[NULLARC_AIR_NIR_MAX_USER_DATA];
    uint32_t nwords = 0;
    CHECK_EQ_U32(nvmtl_air_nir_build_user_data(&s.c, &b, words, &nwords, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(nwords, 4u);
    CHECK_EQ_U32(words[0], (uint32_t)(b.buffer_va[0] & 0xFFFFFFFFu));
    CHECK_EQ_U32(words[1], (uint32_t)(b.buffer_va[0] >> 32));
    CHECK_EQ_U32(words[2], (uint32_t)(b.desc_table_va & 0xFFFFFFFFu));
    CHECK_EQ_U32(words[3], (uint32_t)(b.desc_table_va >> 32));

    uint32_t ib[512];
    size_t ib_dwords = 0;
    CHECK_EQ_U32(nvmtl_native_air_emit_ib(&s.c, &b, ib, 512, &ib_dwords, err, sizeof err), NVMTL_PM4_OK);
    uint32_t v = 0;
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 2u, &v));
    CHECK_EQ_U32(v, (uint32_t)(b.desc_table_va & 0xFFFFFFFFu));
    CHECK(find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 3u, &v));
    CHECK_EQ_U32(v, (uint32_t)(b.desc_table_va >> 32));

    /* Missing or misaligned (<32B) desc_table_va must fail closed. */
    b.desc_table_va = 0x50000010ull;
    CHECK_EQ_U32(nvmtl_air_nir_build_user_data(&s.c, &b, words, &nwords, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    b.desc_table_va = 0ull;
    CHECK_EQ_U32(nvmtl_air_nir_build_user_data(&s.c, &b, words, &nwords, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);

    /* Arg-table overflow + textures: USER_DATA[0:1] = arg_table_va, USER_DATA[2:3] = desc_table_va (user_sgpr 4). */
    synthetic_shader ov;
    fill_overflow_synthetic(&ov);
    ov.c.layout_valid = 1u;
    ov.c.user_sgpr_count = 4u;
    ov.c.rsrc2 = ((4u << NVMTL_RSRC2_USER_SGPR_SHIFT) & NVMTL_RSRC2_USER_SGPR_MASK);
    ov.c.has_textures = 1u;
    ov.c.n_textures = 1u;
    ov.c.desc_table_sgpr_offset = 2u;
    ov.c.desc_table_bytes = 32u;
    ov.c.n_tex_slots = 1u;
    ov.c.tex_slots[0] = (nvmtl_air_nir_tex_slot){ NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D, 0u, 0u, 0u };
    ov.c.arg_slots[ov.c.n_arg_slots++] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_DESC_TABLE, 0, 2, 2 };
    nvmtl_air_nir_bindings bo;
    fill_bindings_common(&bo, &ov.c);
    uint8_t table[128];
    CHECK_EQ_U32(nvmtl_air_nir_fill_arg_table(&ov.c, &bo, table, sizeof table, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(nvmtl_air_nir_build_user_data(&ov.c, &bo, words, &nwords, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(nwords, 4u);
    CHECK_EQ_U32(words[0], (uint32_t)(bo.arg_table_va & 0xFFFFFFFFu));
    CHECK_EQ_U32(words[2], (uint32_t)(bo.desc_table_va & 0xFFFFFFFFu));
    CHECK_EQ_U32(nvmtl_native_air_emit_ib(&ov.c, &bo, ib, 512, &ib_dwords, err, sizeof err), NVMTL_PM4_OK);
}

static void fill_texture_synthetic(synthetic_shader *s)
{
    synthetic_init(s, 4, 0);
    s->c.arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    s->c.n_buffers = 1;
    s->c.n_scalars = 0;
    s->c.has_textures = 1;
    s->c.n_textures = 1;
    s->c.n_samplers = 1;
    s->c.desc_table_sgpr_offset = 2u;
    s->c.desc_table_bytes = 64u;
    s->c.n_tex_slots = 2u;
    s->c.tex_slots[0] = (nvmtl_air_nir_tex_slot){ NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D, 0u, 0u, 0u };
    s->c.tex_slots[1] = (nvmtl_air_nir_tex_slot){ NVMTL_AIR_NIR_TEX_KIND_SAMPLER, 0u, 32u, 0u };
    s->c.n_arg_slots = 2;
    s->c.arg_slots[0] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_BUFFER, 0, 0, 2 };
    s->c.arg_slots[1] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_DESC_TABLE, 0, 2, 2 };
    s->c.layout_valid = 1;
    s->c.buffer_binding[0] = 0u;
}

static void test_texture_desc_table_validation(void)
{
    synthetic_shader s;
    nvmtl_air_nir_layout l;
    char err[256] = {0};
    fill_texture_synthetic(&s);
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);

    /* Textured layout without any tex slot / table bytes is refused. */
    synthetic_shader b = s;
    b.c.n_tex_slots = 0u;
    b.c.desc_table_bytes = 0u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    /* desc_table_bytes must equal n_tex_slots * 32. */
    b = s;
    b.c.desc_table_bytes = 32u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    /* Misaligned, overlapping and out-of-bounds table slots fail closed. */
    b = s;
    b.c.tex_slots[1].table_byte_off = 32u;
    b.c.tex_slots[0].table_byte_off = 32u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    b = s;
    b.c.tex_slots[1].table_byte_off = 16u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    b = s;
    b.c.tex_slots[1].table_byte_off = 64u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    /* Unknown kind, sampler write flag, and count/kind mismatches fail closed. */
    b = s;
    b.c.tex_slots[1].kind = 7u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    b = s;
    b.c.tex_slots[1].access_write = 1u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    b = s;
    b.c.n_textures = 0u;
    b.c.n_samplers = 2u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    /* Direct desc_table_sgpr_offset must match the DESC_TABLE arg slot offset. */
    b = s;
    b.c.desc_table_sgpr_offset = 3u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    /* A single write-texture descriptor-table slot is valid. */
    b = s;
    b.c.n_samplers = 0u;
    b.c.n_textures = 1u;
    b.c.n_tex_slots = 1u;
    b.c.desc_table_bytes = 32u;
    b.c.tex_slots[0].access_write = 1u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(l.tex_slots[0].access_write, 1u);

    /* Arg-table overflow + textures requires user_sgpr_count == 4 and desc_table_sgpr_offset == 2. */
    synthetic_shader ov;
    fill_overflow_synthetic(&ov);
    ov.c.layout_valid = 1u;
    ov.c.user_sgpr_count = 4u;
    ov.c.rsrc2 = ((4u << NVMTL_RSRC2_USER_SGPR_SHIFT) & NVMTL_RSRC2_USER_SGPR_MASK);
    ov.c.has_textures = 1u;
    ov.c.n_textures = 1u;
    ov.c.desc_table_sgpr_offset = 2u;
    ov.c.desc_table_bytes = 32u;
    ov.c.n_tex_slots = 1u;
    ov.c.tex_slots[0] = (nvmtl_air_nir_tex_slot){ NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D, 0u, 0u, 0u };
    ov.c.arg_slots[ov.c.n_arg_slots++] = (nullarc_air_nir_arg_slot){ NULLARC_AIR_NIR_SLOT_DESC_TABLE, 0, 2, 2 };
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&ov.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);
    synthetic_shader bad_ov = ov;
    bad_ov.c.user_sgpr_count = 2u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&bad_ov.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    bad_ov = ov;
    bad_ov.c.desc_table_sgpr_offset = 0u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&bad_ov.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
}

static void test_texture2d_array_opt_in_gate_before_dlopen(void)
{
    nvmtl_air_nir_telemetry t;
    nvmtl_air_nir_compiled c;
    nvmtl_air_nir_opts opts;
    char err[256];
    static const char arr_ll[] =
        "define void @k() { ret void }\n"
        "; texture2d_array<float, access::sample>\n";
    static const char plain_ll[] = "define void @k() { ret void }\n";

    /* TEX unset and TEX=0: 2D-array modules are refused fail-closed before dlopen. With
     * NVMTL_AIR_NIR_FLAG_TEXTURE the generic opt-in gate fires; without the flag the dedicated
     * texture2d_array substring gate fires. Either way telemetry is an unsupported fallback. */
    for (int pass = 0; pass < 2; pass++) {
        clear_env();
        nvmtl_air_nir_loader_reset();
        nvmtl_air_nir_telemetry_reset();
        set_env("native", "nir", "/nonexistent/nullarc-phase12-array.dylib");
        if (pass == 1) setenv("NVMTL_AIR_COMPILER_TEX", "0", 1);
        opts = make_opts(16, 16, 1);
        opts.flags = NVMTL_AIR_NIR_FLAG_TEXTURE;
        memset(&c, 0, sizeof c);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile(arr_ll, &opts, &c, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK(strstr(err, "refuses texture/sampler or indirect dispatch") != NULL);
        CHECK(c.isa == NULL);
        opts.flags = 0;
        memset(&c, 0, sizeof c);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile(arr_ll, &opts, &c, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK(strstr(err, "AIR texture2d_array descriptors are not supported at runtime (fail closed)") != NULL);
        CHECK(c.diagnostic[0] != 0);
        CHECK(c.isa == NULL);
        nvmtl_air_nir_telemetry_get(&t);
        CHECK_EQ_U64(t.attempts, 2);
        CHECK_EQ_U64(t.fallbacks, 2);
        CHECK_EQ_U64(t.unsupported_fallbacks, 2);
        CHECK_EQ_U64(t.compile_failures, 0);
        CHECK_EQ_U64(t.dlopen_failures, 0);
        CHECK_EQ_U64(t.dlopen_ok, 0);
        CHECK_EQ_U64(t.hits, 0);
    }

    /* TEX=1: 2D-array modules pass the pre-dlopen gates and reach dylib loading; a missing dylib is a
     * clean DLOPEN failure (not an unsupported-capability refusal), identical to plain modules. */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-phase12-array.dylib");
    setenv("NVMTL_AIR_COMPILER_TEX", "1", 1);
    opts = make_opts(16, 16, 1);
    opts.flags = NVMTL_AIR_NIR_FLAG_TEXTURE;
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(arr_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    opts.flags = 0;
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(arr_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(plain_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.attempts, 3);
    CHECK_EQ_U64(t.fallbacks, 3);
    CHECK_EQ_U64(t.unsupported_fallbacks, 0);
    CHECK_EQ_U64(t.compile_failures, 0);
    CHECK_EQ_U64(t.dlopen_failures, 3);
    CHECK_EQ_U64(t.dlopen_ok, 0);
    CHECK_EQ_U64(t.hits, 0);
    clear_env();
}

static void test_texture3d_cube_and_array_ref_gate_before_dlopen(void)
{
    nvmtl_air_nir_telemetry t;
    nvmtl_air_nir_compiled c;
    nvmtl_air_nir_opts opts = make_opts(16, 16, 1);
    char err[256];
    static const char tex3d[] = "define void @k() { ret void }\n; texture3d<float, access::sample>\n";
    static const char texcube[] = "define void @k() { ret void }\n; texturecube<float, access::sample>\n";
    static const char arrtex[] = "define void @k() { ret void }\n; array_ref<texture2d<float, sample>>\n";
    static const char arrtex2[] =
        "define void @k() { ret void }\n; array_ref<texture2d_array<float, sample>>\n";
    static const char arrbuf[] = "define void @k() { ret void }\n; array_ref<void>\n";
    static const struct {
        const char *ll;
        const char *diag;
    } bad[] = {
        { tex3d, "AIR texture3d/texturecube descriptors are not supported at runtime (fail closed)" },
        { texcube, "AIR texture3d/texturecube descriptors are not supported at runtime (fail closed)" },
        { arrtex, "AIR array_ref texture descriptors are not supported at runtime (fail closed)" },
        { arrtex2, "AIR array_ref texture descriptors are not supported at runtime (fail closed)" },
    };

    /* Phase 13: even with NVMTL_AIR_COMPILER_TEX=1, texture3d / texturecube / array_ref<texture...>
     * modules fail closed BEFORE dlopen; unsupported fallback counters increment, compile_failures stays 0. */
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-phase13-forbidden.dylib");
    setenv("NVMTL_AIR_COMPILER_TEX", "1", 1);
    opts.flags = NVMTL_AIR_NIR_FLAG_TEXTURE;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memset(&c, 0, sizeof c);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile(bad[i].ll, &opts, &c, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK(strstr(err, bad[i].diag) != NULL);
        CHECK(strstr(c.diagnostic, bad[i].diag) != NULL);
        CHECK(c.isa == NULL);
    }
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.attempts, 4);
    CHECK_EQ_U64(t.fallbacks, 4);
    CHECK_EQ_U64(t.unsupported_fallbacks, 4);
    CHECK_EQ_U64(t.compile_failures, 0);
    CHECK_EQ_U64(t.dlopen_failures, 0);
    CHECK_EQ_U64(t.dlopen_ok, 0);

    /* Buffer-only array_ref<void> (no array_ref<texture...> metadata) is NOT blocked by the texture guard:
     * with TEX=1 and a missing dylib it reaches clean DLOPEN failure. */
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-phase13-bufarr.dylib");
    setenv("NVMTL_AIR_COMPILER_TEX", "1", 1);
    opts.flags = NVMTL_AIR_NIR_FLAG_TEXTURE;
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(arrbuf, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.attempts, 1);
    CHECK_EQ_U64(t.fallbacks, 1);
    CHECK_EQ_U64(t.unsupported_fallbacks, 0);
    CHECK_EQ_U64(t.compile_failures, 0);
    CHECK_EQ_U64(t.dlopen_failures, 1);
    CHECK_EQ_U64(t.dlopen_ok, 0);
    clear_env();
}

static void test_graphics_texture3d_cube_and_array_ref_gate_before_dlopen(void)
{
    nvmtl_air_nir_telemetry t;
    nullarc_air_nir_graphics_result_t r;
    nvmtl_air_nir_graphics_opts gopts;
    char err[256];
    static const char tex3d[] = "define void @f() { ret void }\n; texture3d<float, access::sample>\n";
    static const char texcube[] = "define void @f() { ret void }\n; texturecube<float, access::sample>\n";
    static const char arrtex[] = "define void @f() { ret void }\n; array_ref<texture2d<float, sample>>\n";
    static const struct {
        const char *ll;
        const char *diag;
    } bad[] = {
        { tex3d, "AIR texture3d/texturecube graphics descriptors are not supported at runtime (fail closed)" },
        { texcube, "AIR texture3d/texturecube graphics descriptors are not supported at runtime (fail closed)" },
        { arrtex, "AIR array_ref graphics texture descriptors are not supported at runtime (fail closed)" },
    };

    memset(&gopts, 0, sizeof gopts);
    gopts.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    gopts.wave_size = 32u;
    gopts.flags = NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES;

    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    clear_env();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-phase13-gfx-forbidden.dylib", 1);
    CHECK_EQ_U32(nvmtl_air_nir_graphics_enabled(), 1u);

    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memset(&r, 0, sizeof r);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(bad[i].ll, &gopts, &r, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);
        CHECK(strstr(err, bad[i].diag) != NULL);
        CHECK(strstr(r.diagnostic, bad[i].diag) != NULL);
        CHECK(r.isa == NULL);
        nvmtl_air_nir_graphics_result_free(&r);
    }
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.graphics_attempts, 3u);
    CHECK_EQ_U64(t.graphics_hits, 0u);
    CHECK_EQ_U64(t.graphics_unsupported_fallbacks, 3u);
    CHECK_EQ_U64(t.graphics_compile_failures, 0u);
    CHECK_EQ_U64(t.graphics_abi_unavailable, 0u);
    CHECK_EQ_U64(t.dlopen_failures, 0u);
    CHECK_EQ_U64(t.dlopen_ok, 0u);
    clear_env();
}

static void test_phase14_funcconst_argbuf_gate_before_dlopen(void)
{
    nvmtl_air_nir_telemetry t;
    nvmtl_air_nir_compiled c;
    nvmtl_air_nir_opts opts = make_opts(16, 16, 1);
    char err[256];
    static const char fc1[] = "define void @k() { ret void }\n; !air.function_constants = !{}\n";
    static const char fc2[] = "define void @k() { ret void }\n; MTL_FC_INIT_0_b section air.fc_initializer\n";
    static const char ab1[] = "define void @k() { ret void }\n; !\"air.indirect_argument\"\n";
    static const char ab2[] = "define void @k() { ret void }\n; !\"air.indirect_buffer\"\n";
    static const char ab3[] = "define void @k() { ret void }\n; %struct.texture2d_wrapper = type { i32 }\n";
    static const char gfx1[] = "define void @k() { ret void }\n; !\"air.clip_distance\"\n";
    static const char gfx2[] = "define void @k() { ret void }\n; !\"air.render_target_array_index\"\n";
    static const char plain[] = "define void @k() { ret void }\n";
    static const struct {
        const char *ll;
        const char *diag;
    } bad[] = {
        { fc1, "AIR function constants are not supported at runtime (fail closed)" },
        { fc2, "AIR function constants are not supported at runtime (fail closed)" },
        { ab1, "AIR argument buffer / bindless descriptors are not supported at runtime (fail closed)" },
        { ab2, "AIR argument buffer / bindless descriptors are not supported at runtime (fail closed)" },
        { ab3, "AIR argument buffer / bindless descriptors are not supported at runtime (fail closed)" },
        { gfx1, "AIR unverified graphics outputs are not supported at runtime (fail closed)" },
        { gfx2, "AIR unverified graphics outputs are not supported at runtime (fail closed)" },
    };

    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    clear_env();
    set_env("native", "nir", "/nonexistent/nullarc-phase14-compute.dylib");
    setenv("NVMTL_AIR_COMPILER_TEX", "1", 1);
    /* Wave 18C FC graduation: FC is default-ON, so pin the exact FC=0 kill-switch for the FC refusals. */
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    opts.flags = NVMTL_AIR_NIR_FLAG_TEXTURE;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memset(&c, 0, sizeof c);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile(bad[i].ll, &opts, &c, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK(strstr(err, bad[i].diag) != NULL);
        CHECK(strstr(c.diagnostic, bad[i].diag) != NULL);
        CHECK(c.isa == NULL);
    }
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.attempts, 7);
    CHECK_EQ_U64(t.fallbacks, 7);
    CHECK_EQ_U64(t.unsupported_fallbacks, 7);
    CHECK_EQ_U64(t.compile_failures, 0);
    CHECK_EQ_U64(t.dlopen_failures, 0);
    CHECK_EQ_U64(t.dlopen_ok, 0);
    CHECK_EQ_U64(t.hits, 0);

    /* Wave 18C: with the default env (FC unset) the FC module is admitted past the pre-dlopen guard and
     * reaches the missing dylib. */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-phase14-compute-fc-default.dylib");
    setenv("NVMTL_AIR_COMPILER_TEX", "1", 1);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(fc1, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.unsupported_fallbacks, 0);
    CHECK_EQ_U64(t.dlopen_failures, 1);

    /* A plain compute module without the new metadata is not over-blocked: it reaches dlopen. */
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-phase14-plain.dylib");
    opts.flags = NVMTL_AIR_NIR_FLAG_TEXTURE;
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(plain, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.attempts, 1);
    CHECK_EQ_U64(t.fallbacks, 1);
    CHECK_EQ_U64(t.unsupported_fallbacks, 0);
    CHECK_EQ_U64(t.compile_failures, 0);
    CHECK_EQ_U64(t.dlopen_failures, 1);
    CHECK_EQ_U64(t.dlopen_ok, 0);
    clear_env();
}

static void test_graphics_phase14_gate_before_dlopen(void)
{
    nvmtl_air_nir_telemetry t;
    nullarc_air_nir_graphics_result_t r;
    nvmtl_air_nir_graphics_opts gopts;
    char err[256];
    static const char fc1[] = "define void @f() { ret void }\n; !air.function_constants = !{}\n";
    static const char fc2[] = "define void @f() { ret void }\n; MTL_FC_INIT_0_f section air.fc_initializer\n";
    static const char ab1[] = "define void @f() { ret void }\n; !\"air.indirect_argument\"\n";
    static const char ab2[] = "define void @f() { ret void }\n; !\"air.indirect_constant\"\n";
    static const char ab3[] = "define void @f() { ret void }\n; %struct.sampler_wrapper = type { i32 }\n";
    static const char gfx1[] = "define void @f() { ret void }\n; !\"air.clip_distance\"\n";
    static const char gfx2[] = "define void @f() { ret void }\n; !\"air.render_target_array_index\"\n";
    static const char gfx3[] = "define void @f() { ret void }\n; !\"air.viewport_array_index\"\n";
    static const char plain[] = "define void @f() { ret void }\n";
    static const struct {
        const char *ll;
        const char *diag;
    } bad[] = {
        { fc1, "AIR function constants graphics modules are not supported at runtime (fail closed)" },
        { fc2, "AIR function constants graphics modules are not supported at runtime (fail closed)" },
        { ab1, "AIR argument buffer / bindless graphics descriptors are not supported at runtime (fail closed)" },
        { ab2, "AIR argument buffer / bindless graphics descriptors are not supported at runtime (fail closed)" },
        { ab3, "AIR argument buffer / bindless graphics descriptors are not supported at runtime (fail closed)" },
        { gfx1, "AIR unverified graphics outputs (clip distance / array index) are not supported at runtime (fail closed)" },
        { gfx2, "AIR unverified graphics outputs (clip distance / array index) are not supported at runtime (fail closed)" },
        { gfx3, "AIR unverified graphics outputs (clip distance / array index) are not supported at runtime (fail closed)" },
    };

    memset(&gopts, 0, sizeof gopts);
    gopts.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    gopts.wave_size = 32u;
    gopts.flags = NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES;

    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    clear_env();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-phase14-gfx.dylib", 1);
    /* Wave 18C FC graduation: FC is default-ON, so pin the exact FC=0 kill-switch for the FC refusals. */
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    CHECK_EQ_U32(nvmtl_air_nir_graphics_enabled(), 1u);

    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memset(&r, 0, sizeof r);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(bad[i].ll, &gopts, &r, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);
        CHECK(strstr(err, bad[i].diag) != NULL);
        CHECK(strstr(r.diagnostic, bad[i].diag) != NULL);
        CHECK(r.isa == NULL);
        nvmtl_air_nir_graphics_result_free(&r);
    }
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.graphics_attempts, 8u);
    CHECK_EQ_U64(t.graphics_hits, 0u);
    CHECK_EQ_U64(t.graphics_unsupported_fallbacks, 8u);
    CHECK_EQ_U64(t.graphics_compile_failures, 0u);
    CHECK_EQ_U64(t.graphics_abi_unavailable, 0u);
    CHECK_EQ_U64(t.dlopen_failures, 0u);
    CHECK_EQ_U64(t.dlopen_ok, 0u);

    /* Wave 18C: with the default env (FC unset) the FC graphics module reaches the missing dylib. */
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    clear_env();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-phase14-gfx-fc-default.dylib", 1);
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(fc1, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE);
    nvmtl_air_nir_graphics_result_free(&r);

    /* A plain graphics module reaches dlopen and fails only because the dylib is missing. */
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    clear_env();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-phase14-gfx-plain.dylib", 1);
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(plain, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE);
    CHECK(r.isa == NULL);
    nvmtl_air_nir_graphics_result_free(&r);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.graphics_attempts, 1u);
    CHECK_EQ_U64(t.graphics_unsupported_fallbacks, 0u);
    CHECK_EQ_U64(t.graphics_compile_failures, 0u);
    CHECK_EQ_U64(t.graphics_abi_unavailable, 1u);
    clear_env();
}

static void test_texture2d_array_layout_slot_validation(void)
{
    synthetic_shader s;
    nvmtl_air_nir_layout l;
    char err[256] = {0};
    fill_texture_synthetic(&s);
    s.c.tex_slots[0].kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(l.tex_slots[0].kind, NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY);
    CHECK_EQ_U32(l.tex_slots[1].kind, NVMTL_AIR_NIR_TEX_KIND_SAMPLER);

    /* Array write slot (access_write=1) is accepted; other write flags stay refused. */
    synthetic_shader b = s;
    b.c.tex_slots[0].access_write = 1u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(l.tex_slots[0].access_write, 1u);
    b.c.tex_slots[0].access_write = 2u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);

    /* Dedicated single 2D-array texture slot without a sampler. */
    b = s;
    b.c.n_samplers = 0u;
    b.c.n_textures = 1u;
    b.c.n_tex_slots = 1u;
    b.c.desc_table_bytes = 32u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(l.tex_slots[0].kind, NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY);

    /* Mixed plain 2D + 2D-array + sampler descriptor table. */
    synthetic_shader mix;
    fill_texture_synthetic(&mix);
    mix.c.n_textures = 2u;
    mix.c.n_samplers = 1u;
    mix.c.n_tex_slots = 3u;
    mix.c.desc_table_bytes = 96u;
    mix.c.tex_slots[0] = (nvmtl_air_nir_tex_slot){ NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D, 0u, 0u, 0u };
    mix.c.tex_slots[1] = (nvmtl_air_nir_tex_slot){ NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY, 0u, 32u, 0u };
    mix.c.tex_slots[2] = (nvmtl_air_nir_tex_slot){ NVMTL_AIR_NIR_TEX_KIND_SAMPLER, 0u, 64u, 0u };
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&mix.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(l.tex_slots[1].kind, NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY);
    CHECK_EQ_U32(l.tex_slots[2].kind, NVMTL_AIR_NIR_TEX_KIND_SAMPLER);

    /* Kind/count mismatches and unknown kinds stay fail-closed. */
    b = s;
    b.c.n_samplers = 2u;
    b.c.n_textures = 0u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    b = s;
    b.c.tex_slots[0].kind = 3u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
}

static void test_phase15_selection_rules(void)
{
    /* Master switch NVMTL_AIR_COMPILER_PHASE15: strict exact "1" only. */
    CHECK_EQ_U32(nvmtl_air_nir_phase15_selected(NULL), 0);
    CHECK_EQ_U32(nvmtl_air_nir_phase15_selected(""), 0);
    CHECK_EQ_U32(nvmtl_air_nir_phase15_selected("0"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_phase15_selected("true"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_phase15_selected("1 "), 0);
    CHECK_EQ_U32(nvmtl_air_nir_phase15_selected("1"), 1);

    /* Granular flags: Wave 18C FC is default-ON (unset/empty -> 1, exact "0" kill-switch -> 0 overriding
     * PHASE15=1, exact "1" -> 1, unexpected non-empty -> falls back to PHASE15 exact "1"); ARGBUF and TEX3D
     * remain default-OFF. */
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected(NULL, NULL), 1);
    CHECK_EQ_U32(nvmtl_air_nir_argbuf_selected(NULL, NULL), 0);
    CHECK_EQ_U32(nvmtl_air_nir_tex3d_selected(NULL, NULL), 0);

    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("1", NULL), 1);
    CHECK_EQ_U32(nvmtl_air_nir_argbuf_selected("1", NULL), 1);
    CHECK_EQ_U32(nvmtl_air_nir_tex3d_selected("1", NULL), 1);

    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("1", "0"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_argbuf_selected("1", "0"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_tex3d_selected("1", "0"), 0);

    CHECK_EQ_U32(nvmtl_air_nir_fc_selected(NULL, "1"), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("0", "1"), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("0", NULL), 1);   /* PHASE15=0 does not disable default-ON FC */
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected(NULL, ""), 1);    /* empty == unset -> default-ON */
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected(NULL, "0"), 0);   /* kill-switch */
    CHECK_EQ_U32(nvmtl_air_nir_argbuf_selected(NULL, "1"), 1);
    CHECK_EQ_U32(nvmtl_air_nir_tex3d_selected(NULL, "1"), 1);

    CHECK_EQ_U32(nvmtl_air_nir_fc_selected(NULL, "true"), 0); /* unexpected value falls back to PHASE15 */
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("1", "true"), 1);
    CHECK_EQ_U32(nvmtl_air_nir_argbuf_selected("0", "1 "), 0);
    CHECK_EQ_U32(nvmtl_air_nir_tex3d_selected("true", "10"), 0);
}

static void test_phase15_fc_metal_marshaling(void)
{
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(53u), NULLARC_AIR_NIR_FC_TYPE_BOOL);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(3u), NULLARC_AIR_NIR_FC_TYPE_FLOAT);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(6u), NULLARC_AIR_NIR_FC_TYPE_FLOAT4);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(16u), NULLARC_AIR_NIR_FC_TYPE_HALF);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(29u), NULLARC_AIR_NIR_FC_TYPE_INT32);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(33u), NULLARC_AIR_NIR_FC_TYPE_UINT32);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(81u), NULLARC_AIR_NIR_FC_TYPE_INT64);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(85u), NULLARC_AIR_NIR_FC_TYPE_UINT64);
    /* Unsupported MTLDataType values (None/Struct/Matrix/Texture/BFloat) fail closed -> NONE (0). */
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(0u), NULLARC_AIR_NIR_FC_TYPE_NONE);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(1u), NULLARC_AIR_NIR_FC_TYPE_NONE);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(2u), NULLARC_AIR_NIR_FC_TYPE_NONE);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(7u), NULLARC_AIR_NIR_FC_TYPE_NONE);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(15u), NULLARC_AIR_NIR_FC_TYPE_NONE);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(58u), NULLARC_AIR_NIR_FC_TYPE_NONE);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_from_mtl_datatype(121u), NULLARC_AIR_NIR_FC_TYPE_NONE);

    CHECK_EQ_U32(nvmtl_air_nir_fc_type_bytes(NULLARC_AIR_NIR_FC_TYPE_BOOL), 1u);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_bytes(NULLARC_AIR_NIR_FC_TYPE_HALF), 2u);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_bytes(NULLARC_AIR_NIR_FC_TYPE_FLOAT), 4u);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_bytes(NULLARC_AIR_NIR_FC_TYPE_FLOAT4), 16u);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_bytes(NULLARC_AIR_NIR_FC_TYPE_UINT64), 8u);
    CHECK_EQ_U32(nvmtl_air_nir_fc_type_bytes(NULLARC_AIR_NIR_FC_TYPE_NONE), 0u);

    uint8_t bval = 0xFFu;
    float fval = 2.5f;
    uint32_t indices[2] = { 0u, 1u };
    uint32_t dtypes[2] = { 53u, 3u }; /* MTLDataTypeBool, MTLDataTypeFloat */
    uint32_t sizes[2] = { 1u, 4u };
    const uint8_t *pays[2] = { &bval, (const uint8_t *)&fval };
    nullarc_air_nir_fc_spec_t specs[4];
    uint32_t out_n = 0;
    char err[256] = {0};

    CHECK_EQ_U32(nvmtl_air_nir_fc_marshal_metal(indices, dtypes, sizes, pays, 2u, specs, 4u, &out_n, err, sizeof err),
                 NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(out_n, 2u);
    CHECK_EQ_U32(specs[0].index, 0u);
    CHECK_EQ_U32(specs[0].data_type, NULLARC_AIR_NIR_FC_TYPE_BOOL);
    CHECK_EQ_U32(specs[0].byte_size, 1u);
    CHECK_EQ_U32(specs[0].value[0], 1u); /* BOOL normalized 0xFF -> 1 */
    CHECK_EQ_U32(specs[1].index, 1u);
    CHECK_EQ_U32(specs[1].data_type, NULLARC_AIR_NIR_FC_TYPE_FLOAT);
    CHECK_EQ_U32(specs[1].byte_size, 4u);
    float fback = 0.0f;
    memcpy(&fback, specs[1].value, 4u);
    CHECK(fback == 2.5f);

    /* Fail-closed refusals: unsupported type, byte_size mismatch, duplicate index, NULL payload. */
    uint32_t bad_dtypes[2] = { 58u, 3u };
    CHECK_EQ_U32(nvmtl_air_nir_fc_marshal_metal(indices, bad_dtypes, sizes, pays, 2u, specs, 4u, &out_n, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    uint32_t bad_sizes[2] = { 4u, 4u };
    CHECK_EQ_U32(nvmtl_air_nir_fc_marshal_metal(indices, dtypes, bad_sizes, pays, 2u, specs, 4u, &out_n, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    uint32_t dup_indices[2] = { 1u, 1u };
    CHECK_EQ_U32(nvmtl_air_nir_fc_marshal_metal(dup_indices, dtypes, sizes, pays, 2u, specs, 4u, &out_n, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    const uint8_t *null_pays[2] = { &bval, NULL };
    CHECK_EQ_U32(nvmtl_air_nir_fc_marshal_metal(indices, dtypes, sizes, null_pays, 2u, specs, 4u, &out_n, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);

    /* Wave 18B: vector/half FC marshaling round-trips exact little-endian payloads. */
    uint16_t hval = 0x3C00u; /* half 1.0 */
    float f2val[2] = { 1.5f, -2.25f };
    float f4val[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    uint32_t v_idx[3] = { 4u, 5u, 6u };
    uint32_t v_dt[3] = { 16u, 4u, 6u }; /* Half, Float2, Float4 */
    uint32_t v_sz[3] = { 2u, 8u, 16u };
    const uint8_t *v_pays[3] = { (const uint8_t *)&hval, (const uint8_t *)f2val, (const uint8_t *)f4val };
    CHECK_EQ_U32(nvmtl_air_nir_fc_marshal_metal(v_idx, v_dt, v_sz, v_pays, 3u, specs, 4u, &out_n, err, sizeof err),
                 NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(out_n, 3u);
    CHECK_EQ_U32(specs[0].data_type, NULLARC_AIR_NIR_FC_TYPE_HALF);
    CHECK_EQ_U32(specs[1].data_type, NULLARC_AIR_NIR_FC_TYPE_FLOAT2);
    CHECK_EQ_U32(specs[1].byte_size, 8u);
    CHECK_EQ_U32(specs[2].data_type, NULLARC_AIR_NIR_FC_TYPE_FLOAT4);
    CHECK_EQ_U32(specs[2].byte_size, 16u);
    float f2back[2] = {0};
    float f4back[4] = {0};
    memcpy(f2back, specs[1].value, 8u);
    memcpy(f4back, specs[2].value, 16u);
    CHECK(f2back[0] == 1.5f && f2back[1] == -2.25f);
    CHECK(f4back[0] == 0.25f && f4back[3] == 1.0f);

    /* Struct/array/matrix MTLDataType values fail closed at marshaling. */
    uint32_t unsup_dt[3] = { 1u, 2u, 7u };
    for (size_t k = 0; k < 3u; k++) {
        CHECK_EQ_U32(nvmtl_air_nir_fc_marshal_metal(indices, &unsup_dt[k], sizes, pays, 1u, specs, 4u,
                                                    &out_n, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK(strstr(err, "unsupported Metal MTLDataType (fail closed)") != NULL);
    }
}

static void test_phase15_opt_in_unblocks_and_unsupported_stays_closed(void)
{
    nvmtl_air_nir_telemetry t;
    nvmtl_air_nir_compiled c;
    nullarc_air_nir_graphics_result_t gr;
    nvmtl_air_nir_opts opts = make_opts(16, 16, 1);
    nvmtl_air_nir_graphics_opts gopts;
    char err[256];

    static const char fc_ll[] = "define void @k() { ret void }\n; !air.function_constants = !{}\n";
    static const char ab_ll[] = "define void @k() { ret void }\n; !\"air.indirect_buffer\"\n";
    static const char t3d_ll[] = "define void @k() { ret void }\n; texture3d<float, access::sample>\n";
    static const char tcube_ll[] = "define void @k() { ret void }\n; texturecube<float, access::sample>\n";
    static const char arr2d_ll[] = "define void @k() { ret void }\n; array_ref<texture2d<float, sample>>\n";
    static const char *const always_unsupported[] = {
        "define void @k() { ret void }\n; !\"air.clip_distance\"\n",
        "define void @k() { ret void }\n; !\"air.render_target_array_index\"\n",
        "define void @k() { ret void }\n; !\"air.viewport_array_index\"\n",
        "define void @k() { ret void }\n; call void @air.intersect.triangle()\n",
        "define void @k() { ret void }\n; !\"acceleration_structure\"\n",
        "define void @k() { ret void }\n; !air.mesh = !{}\n",
        "define void @k() { ret void }\n; !air.object = !{}\n",
        "define void @k() { ret void }\n; !\"air.patch\"\n",
        "define void @k() { ret void }\n; texturecube_array<float, access::sample>\n",
        "define void @k() { ret void }\n; texture1d<float, access::sample>\n",
        "define void @k() { ret void }\n; texture2d_ms<float, access::read>\n",
        "define void @k() { ret void }\n; texture_buffer<float, access::read>\n",
        "define void @k() { ret void }\n; array_ref<texture3d<float, sample>>\n",
    };

    /* Granular FC=1: unblocks ONLY FC (reaches dlopen); ArgBuf and 3D stay refused pre-dlopen. */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-phase15-fc.dylib");
    setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
    opts.flags = 0u;
    CHECK_EQ_U32(nvmtl_air_nir_compile(fc_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile(ab_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK_EQ_U32(nvmtl_air_nir_compile(t3d_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.dlopen_failures, 1u);
    CHECK_EQ_U64(t.unsupported_fallbacks, 2u);
    CHECK_EQ_U64(t.compile_failures, 0u);

    /* Granular ARGBUF=1: unblocks ONLY ArgBuf. Wave 18C: FC is default-ON, so pin FC=0 to verify the
     * granular flags stay independent of each other. */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-phase15-ab.dylib");
    setenv("NVMTL_AIR_COMPILER_ARGBUF", "1", 1);
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    CHECK_EQ_U32(nvmtl_air_nir_compile(ab_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile(fc_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK_EQ_U32(nvmtl_air_nir_compile(t3d_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);

    /* Granular TEX3D=1: unblocks 3D, Cube, array_ref<texture2d<...>> (including FLAG_TEXTURE), keeps FC/ArgBuf
     * closed (FC=0 kill-switch pinned for the isolation check). */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-phase15-tex3d.dylib");
    setenv("NVMTL_AIR_COMPILER_TEX3D", "1", 1);
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    opts.flags = NVMTL_AIR_NIR_FLAG_TEXTURE;
    CHECK_EQ_U32(nvmtl_air_nir_compile(t3d_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile(tcube_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile(arr2d_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile(fc_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK_EQ_U32(nvmtl_air_nir_compile(ab_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);

    /* Master switch PHASE15=1: unblocks FC, ArgBuf, 3D/Cube/array_ref<texture2d<...>>, while ALWAYS
     * failing closed pre-dlopen on genuinely unsupported features and malformed FC specs. */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-phase15-all.dylib");
    setenv("NVMTL_AIR_COMPILER_PHASE15", "1", 1);
    opts.flags = NVMTL_AIR_NIR_FLAG_TEXTURE;
    CHECK_EQ_U32(nvmtl_air_nir_compile(fc_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile(ab_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile(t3d_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile(tcube_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile(arr2d_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);

    /* Granular disable override: PHASE15=1 + FC=0 keeps FC closed. */
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    CHECK_EQ_U32(nvmtl_air_nir_compile(fc_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    unsetenv("NVMTL_AIR_COMPILER_FC");

    /* Malformed FC spec array fails closed pre-dlopen even under PHASE15=1. */
    nullarc_air_nir_fc_spec_t bad_fc;
    memset(&bad_fc, 0, sizeof bad_fc);
    bad_fc.index = 0u;
    bad_fc.data_type = NULLARC_AIR_NIR_FC_TYPE_FLOAT;
    bad_fc.byte_size = 1u; /* disagrees with FLOAT (4 B) */
    CHECK_EQ_U32(nvmtl_air_nir_compile_ex(fc_ll, &opts, &bad_fc, 1u, NULL, &c, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    bad_fc.byte_size = 4u;
    bad_fc.reserved = 1u; /* non-zero reserved */
    CHECK_EQ_U32(nvmtl_air_nir_compile_ex(fc_ll, &opts, &bad_fc, 1u, NULL, &c, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);

    /* Every genuinely unsupported AIR feature fails closed pre-dlopen even under PHASE15=1 (compute + graphics). */
    nvmtl_air_nir_telemetry_reset();
    for (size_t i = 0; i < sizeof always_unsupported / sizeof always_unsupported[0]; i++) {
        CHECK_EQ_U32(nvmtl_air_nir_compile(always_unsupported[i], &opts, &c, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    }
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.unsupported_fallbacks, sizeof always_unsupported / sizeof always_unsupported[0]);
    CHECK_EQ_U64(t.dlopen_failures, 0u);
    CHECK_EQ_U64(t.compile_failures, 0u);

    /* Graphics path under PHASE15=1: FC, ArgBuf, 3D/Cube unblock to dlopen; unsupported features stay closed. */
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    memset(&gopts, 0, sizeof gopts);
    gopts.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    gopts.wave_size = 32u;
    gopts.flags = NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(fc_ll, &gopts, &gr, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(ab_ll, &gopts, &gr, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(t3d_ll, &gopts, &gr, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(tcube_ll, &gopts, &gr, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    for (size_t i = 0; i < sizeof always_unsupported / sizeof always_unsupported[0]; i++) {
        CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(always_unsupported[i], &gopts, &gr, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK_EQ_U32(gr.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);
    }
    clear_env();
}

static void test_phase15_tex3d_cube_layout_slot_validation(void)
{
    synthetic_shader s;
    nvmtl_air_nir_layout l;
    char err[256] = {0};

    clear_env();
    fill_texture_synthetic(&s);
    s.c.tex_slots[0].kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_3D;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    s.c.tex_slots[0].kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_CUBE;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);

    setenv("NVMTL_AIR_COMPILER_TEX3D", "1", 1);
    s.c.tex_slots[0].kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_3D;
    s.c.has_tex3d_or_cube = 1u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(l.tex_slots[0].kind, NVMTL_AIR_NIR_TEX_KIND_TEXTURE_3D);
    CHECK_EQ_U32(l.has_tex3d_or_cube, 1u);

    s.c.tex_slots[0].kind = NVMTL_AIR_NIR_TEX_KIND_TEXTURE_CUBE;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(l.tex_slots[0].kind, NVMTL_AIR_NIR_TEX_KIND_TEXTURE_CUBE);

    s.c.tex_slots[0].kind = 6u; /* unknown kind always rejected */
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    clear_env();
}

/* ---- Wave 10 (W10-NM3): GFX11 graphics binding layout contract + Metal FC encoder ------------------------- */

static uint32_t g_w10_ps_isa[2] = { 0xBF9F0000u, 0xBFB00000u };
static uint32_t g_w10_vs_isa[3] = { 0xBF9F0000u, 0xBF9F0001u, 0xBFB00000u };

static void w10_init_fragment(nullarc_air_nir_graphics_result_t *r)
{
    memset(r, 0, sizeof *r);
    r->struct_size = (uint32_t)sizeof *r;
    r->abi_version = NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
    r->stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    r->reason = NULLARC_AIR_NIR_GFX_REASON_OK;
    r->isa = (uint8_t *)(void *)g_w10_ps_isa;
    r->isa_bytes = sizeof g_w10_ps_isa;
    r->wave_size = 32u;
    r->rsrc2 = 0x00000001u; /* SCRATCH_EN */
    r->scratch_bytes_per_wave = 256u;
    r->spi_ps_input_ena = 0x00000002u;
    r->spi_ps_input_addr = 0x00000002u;
    r->spi_ps_in_control = 0x00008001u; /* PS_W32_EN | NUM_INTERP=1 */
    r->spi_shader_col_format = 0x00000004u;
    r->cb_shader_mask = 0x0000000Fu;
    r->spi_baryc_cntl = 0x00020000u;
    r->db_shader_control = 0x00000010u; /* EARLY_Z_THEN_LATE_Z, no kill */
    r->num_inputs = 1u;
    r->spi_ps_input_cntl_count = 1u;
    r->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    r->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    r->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
}

static void w10_init_vertex(nullarc_air_nir_graphics_result_t *r)
{
    memset(r, 0, sizeof *r);
    r->struct_size = (uint32_t)sizeof *r;
    r->abi_version = NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
    r->stage = NULLARC_AIR_NIR_STAGE_VERTEX;
    r->reason = NULLARC_AIR_NIR_GFX_REASON_OK;
    r->isa = (uint8_t *)(void *)g_w10_vs_isa;
    r->isa_bytes = sizeof g_w10_vs_isa;
    r->wave_size = 32u;
    r->rsrc2 = 0x00000001u;
    r->scratch_bytes_per_wave = 256u;
    r->rsrc4 = 0x00020000u; /* LATE_ALLOC_GS = 2 -> GE_PC_ALLOC = OVERSUB_EN | NUM_PC_LINES(255) */
    r->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    r->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    r->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
}

static void w10_add_slot(nullarc_air_nir_graphics_result_t *r, uint32_t kind, uint32_t index,
                         uint32_t offset, uint32_t size)
{
    nullarc_air_nir_arg_slot *s = &r->arg_slots[r->n_arg_slots++];
    s->kind = kind;
    s->index = index;
    s->offset = offset;
    s->size = size;
}

static void test_wave10_gfx_layout_contract(void)
{
    nvmtl_air_nir_gfx_layout_info info;
    char err[256];
    nullarc_air_nir_graphics_result_t r;

    /* Valid PS: 2 buffers + 1 inline scalar + 2 textures + 2 samplers in the Set-0 desc table. */
    w10_init_fragment(&r);
    r.user_sgprs = 7u;
    r.n_buffers = 2u;
    r.n_scalars = 1u;
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 0u, 0u, 2u);
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 1u, 2u, 2u);
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_SCALAR, 0u, 4u, 1u);
    r.has_textures = 1u;
    r.n_textures = 2u;
    r.n_samplers = 2u;
    r.desc_table_sgpr_offset = 5u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, &info, err, sizeof err), 0);
    CHECK_EQ_U32(info.sgpr_footprint, 7u);
    CHECK_EQ_U32(info.desc_table_sgpr_offset, 5u);
    CHECK_EQ_U32(info.n_buffer_slots, 2u);
    CHECK_EQ_U32(info.n_scalar_slots, 1u);
    CHECK_EQ_U32(info.n_textures, 2u);
    CHECK_EQ_U32(info.n_samplers, 2u);

    /* Valid VS: 2 buffers + 1 inline scalar + 4-word attr ring at USER_DATA_GS[5:8]. */
    w10_init_vertex(&r);
    r.user_sgprs = 9u;
    r.n_buffers = 2u;
    r.n_scalars = 1u;
    r.vs_param_exports = 1u;
    r.vs_has_attr_ring = 1u;
    r.attr_ring_sgpr_offset = 5u;
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 0u, 0u, 2u);
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 1u, 2u, 2u);
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_SCALAR, 0u, 4u, 1u);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, &info, err, sizeof err), 0);
    CHECK_EQ_U32(info.ge_pc_alloc, NVMTL_AIR_NIR_GFX_GE_PC_ALLOC_OVERSUB_EN |
                                   NVMTL_AIR_NIR_GFX_GE_PC_ALLOC_NUM_PC_LINES_255);

    /* Valid argument-table PS: 8 buffers + 1 scalar (72-byte aligned table). */
    w10_init_fragment(&r);
    r.arg_abi = NULLARC_AIR_NIR_LAYOUT_ARG_TABLE;
    r.user_sgprs = 2u;
    r.arg_buffer_bytes = 72u;
    r.n_buffers = 8u;
    r.n_scalars = 1u;
    for (uint32_t i = 0; i < 8u; i++)
        w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, i, i * 8u, 8u);
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_SCALAR, 0u, 64u, 4u);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, &info, err, sizeof err), 0);
    CHECK_EQ_U32(info.sgpr_footprint, 2u);

    /* Valid argument-table textured PS: table pointer [0:1] + Set-0 desc table [2:3]. */
    w10_init_fragment(&r);
    r.arg_abi = NULLARC_AIR_NIR_LAYOUT_ARG_TABLE;
    r.user_sgprs = 4u;
    r.arg_buffer_bytes = 8u;
    r.n_buffers = 1u;
    r.has_textures = 1u;
    r.n_textures = 1u;
    r.n_samplers = 1u;
    r.desc_table_sgpr_offset = 2u;
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 0u, 0u, 8u);
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_DESC_TABLE, 0u, 2u, 2u);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, &info, err, sizeof err), 0);
    CHECK_EQ_U32(info.desc_table_sgpr_offset, 2u);

    /* Valid classic NGG-VS shape keeps the exact ring_offsets prefix invariant. */
    {
        static uint32_t isa[3] = { 0xBE8E010Cu, 0xBF9F0000u, 0xBFB00000u };
        w10_init_vertex(&r);
        r.isa = (uint8_t *)(void *)isa;
        r.isa_bytes = sizeof isa;
        r.user_sgprs = 6u;
        r.n_buffers = 1u;
        r.vs_param_exports = 1u;
        r.vs_has_attr_ring = 1u;
        r.attr_ring_sgpr_offset = 2u;
        w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 0u, 0u, 2u);
        CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, &info, err, sizeof err), 0);
        isa[0] = 0xBF9F0000u; /* corrupt the prefix */
        CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, &info, err, sizeof err), -1);
    }

    /* Negative: direct SGPR overlap / overflow / user_sgprs == 1 / non-Wave32. */
    w10_init_fragment(&r);
    r.user_sgprs = 3u;
    r.n_buffers = 1u;
    r.n_scalars = 1u;
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 0u, 0u, 2u);
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_SCALAR, 0u, 1u, 1u); /* overlaps buffer word 1 */
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    w10_init_fragment(&r);
    r.user_sgprs = 17u; /* exceeds hardware 16-SGPR limit */
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    w10_init_fragment(&r);
    r.user_sgprs = 1u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    w10_init_fragment(&r);
    r.wave_size = 64u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    /* Negative: scalar slot width out of contract; descriptor table overlap; unknown slot kind. */
    w10_init_fragment(&r);
    r.user_sgprs = 4u;
    r.n_scalars = 1u;
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_SCALAR, 0u, 0u, 3u);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    w10_init_fragment(&r);
    r.user_sgprs = 4u;
    r.n_buffers = 1u;
    r.has_textures = 1u;
    r.n_textures = 1u;
    r.desc_table_sgpr_offset = 0u; /* overlaps buffer BDA [0:1] */
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 0u, 0u, 2u);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    w10_init_fragment(&r);
    r.user_sgprs = 2u;
    w10_add_slot(&r, 9u, 0u, 0u, 2u);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    /* Negative: VS varyings without attribute ring; PS input/baryc/DB invariants. */
    w10_init_vertex(&r);
    r.user_sgprs = 2u;
    r.n_buffers = 1u;
    r.vs_param_exports = 1u;
    r.vs_has_attr_ring = 0u;
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 0u, 0u, 2u);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    w10_init_fragment(&r);
    r.spi_ps_input_ena = 0u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    w10_init_fragment(&r);
    r.spi_ps_input_ena = (1u << 11); /* POS_W without PERSP */
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    w10_init_fragment(&r);
    r.num_inputs = 1u;
    r.spi_baryc_cntl = 0u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    w10_init_fragment(&r);
    r.db_shader_control = 0x00000050u; /* KILL_ENABLE without has_discard */
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    w10_init_fragment(&r);
    r.db_shader_control = 0x00000000u; /* Z_ORDER not EARLY_Z_THEN_LATE_Z */
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    /* Negative: argument-table misalignment, out-of-bounds, overlap. */
    w10_init_fragment(&r);
    r.arg_abi = NULLARC_AIR_NIR_LAYOUT_ARG_TABLE;
    r.user_sgprs = 2u;
    r.arg_buffer_bytes = 16u;
    r.n_buffers = 1u;
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 0u, 4u, 8u); /* not 8-byte aligned */
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    w10_init_fragment(&r);
    r.arg_abi = NULLARC_AIR_NIR_LAYOUT_ARG_TABLE;
    r.user_sgprs = 2u;
    r.arg_buffer_bytes = 16u;
    r.n_buffers = 1u;
    r.n_scalars = 1u;
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 0u, 0u, 8u);
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_SCALAR, 0u, 4u, 4u); /* overlaps buffer [0:8) */
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    /* GE_PC_ALLOC derivation / bad value rejection. */
    uint32_t ge = 0u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_expected_ge_pc_alloc(0x00000000u, &ge), 0);
    CHECK_EQ_U32(ge, 0u);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_expected_ge_pc_alloc(0x00020000u, &ge), 0);
    CHECK_EQ_U32(ge, 0x000001FFu);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_check_ge_pc_alloc(0x00020000u, 0x000001FFu, err, sizeof err), 0);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_check_ge_pc_alloc(0x00020000u, 0u, err, sizeof err), -1);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_check_ge_pc_alloc(0u, 0x000001FFu, err, sizeof err), -1);

    /* Split PWS + 64-bit EOP fence invariant. */
    {
        uint32_t ib[24];
        size_t n = 0;
        /* PWS RELEASE_MEM: PKT3(0x49, 7) header + w1 (PWS_ENABLE) + w2..w7 zero. */
        ib[n++] = 0xC0064900u; ib[n++] = 0x80000000u;
        for (int i = 0; i < 6; i++) ib[n++] = 0u;
        /* PWS ACQUIRE_MEM: PKT3(0x58, 7) header + w1 (PWS_ENA2) + w2..w5 + w6 (PWS_ENA) + w7. */
        ib[n++] = 0xC0065800u; ib[n++] = (1u << 17); ib[n++] = 0u; ib[n++] = 0u; ib[n++] = 0u;
        ib[n++] = 0u; ib[n++] = (1u << 31); ib[n++] = 0u;
        /* 64-bit fence RELEASE_MEM: non-PWS, DATA_SEL=64BIT in w2[31:29]. */
        ib[n++] = 0xC0064900u; ib[n++] = 0u; ib[n++] = (2u << 29);
        for (int i = 0; i < 5; i++) ib[n++] = 0u;
        CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_check_split_pws_fence(ib, n, err, sizeof err), 0);
        ib[1] = 0u; /* drop PWS on the first RELEASE_MEM */
        CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_check_split_pws_fence(ib, n, err, sizeof err), -1);
    }
}

static void test_wave10_fc_encode(void)
{
    nvmtl_air_nir_fc_entry e[4];
    nullarc_air_nir_fc_spec_t specs[8];
    uint32_t out_count = 0u;
    char str[NVMTL_AIR_NIR_FC_SPEC_STR_MAX];
    char err[256];
    uint8_t h1[32], h2[32];

    /* Sorting + all supported scalar/vector families: bool, float4, half3, uint64. */
    uint8_t bval = 0xFFu;
    uint32_t f4[4] = { 0x3F800000u, 0x40000000u, 0x40400000u, 0x40800000u };
    uint16_t h3[3] = { 0x3C00u, 0x4000u, 0x4200u };
    uint64_t u64 = 0x1122334455667788ull;
    memset(e, 0, sizeof e);
    e[0].index = 3u; e[0].mtl_data_type = 53u; e[0].bytes = &bval; e[0].byte_size = 1u;
    e[1].index = 0u; e[1].mtl_data_type = 6u; e[1].bytes = (const uint8_t *)f4; e[1].byte_size = 16u;
    e[2].index = 2u; e[2].mtl_data_type = 18u; e[2].bytes = (const uint8_t *)h3; e[2].byte_size = 6u;
    e[3].index = 1u; e[3].mtl_data_type = 85u; e[3].bytes = (const uint8_t *)&u64; e[3].byte_size = 8u;
    CHECK_EQ_U32(nvmtl_air_nir_fc_encode(e, 4u, specs, 8u, &out_count, str, sizeof str, h1, err, sizeof err),
                 NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(out_count, 4u);
    CHECK_EQ_U32(specs[0].index, 0u);
    CHECK_EQ_U32(specs[0].data_type, NULLARC_AIR_NIR_FC_TYPE_FLOAT4);
    CHECK_EQ_U32(specs[0].byte_size, 16u);
    CHECK_EQ_U32(specs[1].index, 1u);
    CHECK_EQ_U32(specs[1].data_type, NULLARC_AIR_NIR_FC_TYPE_UINT64);
    CHECK_EQ_U32(specs[2].index, 2u);
    CHECK_EQ_U32(specs[2].data_type, NULLARC_AIR_NIR_FC_TYPE_HALF3);
    CHECK_EQ_U32(specs[3].index, 3u);
    CHECK_EQ_U32(specs[3].data_type, NULLARC_AIR_NIR_FC_TYPE_BOOL);
    CHECK_EQ_U32(specs[3].value[0], 1u); /* Bool normalized */
    CHECK(strncmp(str, "FC1|0:", 6) == 0);
    CHECK(strstr(str, "|3:") != NULL);

    /* Every supported MTLDataType family / vector width encodes with the exact fixed width. */
    static const uint32_t all_mtl_types[] = {
        53u, 54u, 55u, 56u,          /* Bool 1..4 */
        45u, 46u, 47u, 48u, 49u, 50u, 51u, 52u, /* Char/UChar 1..4 */
        37u, 38u, 39u, 40u, 41u, 42u, 43u, 44u, /* Short/UShort 1..4 */
        29u, 30u, 31u, 32u, 33u, 34u, 35u, 36u, /* Int/UInt 1..4 */
        16u, 17u, 18u, 19u, 3u, 4u, 5u, 6u,     /* Half / Float 1..4 */
        81u, 85u,
    };
    for (size_t i = 0; i < sizeof all_mtl_types / sizeof all_mtl_types[0]; i++) {
        uint8_t zero[32];
        memset(zero, 0, sizeof zero);
        const uint32_t ft = nvmtl_air_nir_fc_type_from_mtl_datatype(all_mtl_types[i]);
        const uint32_t width = nvmtl_air_nir_fc_type_bytes(ft);
        CHECK(ft != NULLARC_AIR_NIR_FC_TYPE_NONE);
        CHECK(width >= 1u && width <= 32u);
        memset(e, 0, sizeof e);
        e[0].index = 5u; e[0].mtl_data_type = all_mtl_types[i];
        e[0].bytes = zero; e[0].byte_size = width;
        CHECK_EQ_U32(nvmtl_air_nir_fc_encode(e, 1u, specs, 8u, &out_count, str, sizeof str, h1,
                                            err, sizeof err),
                     NVMTL_AIR_NIR_OK);
        CHECK_EQ_U32(out_count, 1u);
        CHECK_EQ_U32(specs[0].data_type, ft);
        CHECK_EQ_U32(specs[0].byte_size, width);
    }

    /* Canonical hash: caller order is irrelevant. */
    memset(e, 0, sizeof e);
    e[0].index = 3u; e[0].mtl_data_type = 53u; e[0].bytes = &bval; e[0].byte_size = 1u;
    e[1].index = 0u; e[1].mtl_data_type = 6u; e[1].bytes = (const uint8_t *)f4; e[1].byte_size = 16u;
    e[2].index = 2u; e[2].mtl_data_type = 18u; e[2].bytes = (const uint8_t *)h3; e[2].byte_size = 6u;
    e[3].index = 1u; e[3].mtl_data_type = 85u; e[3].bytes = (const uint8_t *)&u64; e[3].byte_size = 8u;
    CHECK_EQ_U32(nvmtl_air_nir_fc_encode(e, 4u, specs, 8u, &out_count, str, sizeof str, h1, err, sizeof err),
                 NVMTL_AIR_NIR_OK);
    nvmtl_air_nir_fc_entry e2[4];
    memcpy(e2, e, sizeof e);
    nvmtl_air_nir_fc_entry tmp = e2[0]; e2[0] = e2[3]; e2[3] = e2[1]; e2[1] = tmp;
    CHECK_EQ_U32(nvmtl_air_nir_fc_encode(e2, 4u, specs, 8u, &out_count, str, sizeof str, h2, err, sizeof err),
                 NVMTL_AIR_NIR_OK);
    CHECK(memcmp(h1, h2, 32u) == 0);

    /* Dedup/override: a later duplicate index wins. */
    memset(e, 0, sizeof e);
    uint32_t v5 = 5u, v9 = 9u;
    e[0].index = 1u; e[0].mtl_data_type = 33u; e[0].bytes = (const uint8_t *)&v5; e[0].byte_size = 4u;
    e[1].index = 1u; e[1].mtl_data_type = 33u; e[1].bytes = (const uint8_t *)&v9; e[1].byte_size = 4u;
    CHECK_EQ_U32(nvmtl_air_nir_fc_encode(e, 2u, specs, 8u, &out_count, str, sizeof str, h1, err, sizeof err),
                 NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(out_count, 1u);
    uint32_t got = 0u;
    memcpy(&got, specs[0].value, 4u);
    CHECK_EQ_U32(got, 9u);

    /* Fail-closed: unsupported type, byte_size mismatch, null payload, count overflow. */
    memset(e, 0, sizeof e);
    e[0].index = 0u; e[0].mtl_data_type = 58u; e[0].bytes = (const uint8_t *)&v5; e[0].byte_size = 4u;
    CHECK_EQ_U32(nvmtl_air_nir_fc_encode(e, 1u, specs, 8u, &out_count, str, sizeof str, h1, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    e[0].mtl_data_type = 33u; e[0].byte_size = 8u;
    CHECK_EQ_U32(nvmtl_air_nir_fc_encode(e, 1u, specs, 8u, &out_count, str, sizeof str, h1, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    e[0].byte_size = 4u; e[0].bytes = NULL;
    CHECK_EQ_U32(nvmtl_air_nir_fc_encode(e, 1u, specs, 8u, &out_count, str, sizeof str, h1, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK_EQ_U32(nvmtl_air_nir_fc_encode(e, NULLARC_AIR_NIR_MAX_FC_SPECS + 1u, specs, 8u, &out_count,
                                        str, sizeof str, h1, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);

    /* Canonicalize typed specs: order-independent, duplicate rejected. */
    nullarc_air_nir_fc_spec_t typed[2], typed2[2];
    memset(typed, 0, sizeof typed);
    typed[0].index = 2u; typed[0].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32; typed[0].byte_size = 4u;
    typed[0].value[0] = 7u;
    typed[1].index = 1u; typed[1].data_type = NULLARC_AIR_NIR_FC_TYPE_FLOAT; typed[1].byte_size = 4u;
    typed2[0] = typed[1]; typed2[1] = typed[0];
    CHECK_EQ_U32(nvmtl_air_nir_fc_specs_canonicalize(typed, 2u, str, sizeof str, h1, err, sizeof err),
                 NVMTL_AIR_NIR_OK);
    char str2[NVMTL_AIR_NIR_FC_SPEC_STR_MAX];
    CHECK_EQ_U32(nvmtl_air_nir_fc_specs_canonicalize(typed2, 2u, str2, sizeof str2, h2, err, sizeof err),
                 NVMTL_AIR_NIR_OK);
    CHECK(strcmp(str, str2) == 0);
    CHECK(memcmp(h1, h2, 32u) == 0);
    typed2[1] = typed2[0];
    CHECK_EQ_U32(nvmtl_air_nir_fc_specs_canonicalize(typed2, 2u, str, sizeof str, h1, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
}

static void test_wave10_cache_key_separation(void)
{
    static const char ll[] =
        "!air.fragment = !{!0}\n!0 = !{ptr @ps, !1, !2}\n!1 = !{}\n!2 = !{}\n";
    uint8_t fp[32];
    memset(fp, 0x5A, sizeof fp);
    nvmtl_air_nir_cache_id_t id;
    nvmtl_isa_entry_meta_t ma, mb;
    nvmtl_isa_cache_key_t ka, kb;

    /* Same AIR/stage/flags, different graphics binding caps -> distinct cache keys. */
    memset(&id, 0, sizeof id);
    id.ll = ll; id.ll_len = strlen(ll);
    id.abi_version = NVMTL_ISA_ABI_GRAPHICS_V2;
    id.stage = NVMTL_ISA_STAGE_PS;
    id.wave_size = 32u;
    id.allow_textures = 1u;
    id.dylib_fingerprint = fp;
    id.gfx_binding_opts = NVMTL_AIR_NIR_CACHE_GFX_BIND_PACK(8u, 8u, 32u);
    CHECK_EQ_U32(nvmtl_air_nir_cache_build_meta(&id, &ma), NVMTL_ISA_OK);
    id.gfx_binding_opts = NVMTL_AIR_NIR_CACHE_GFX_BIND_PACK(4u, 8u, 32u);
    CHECK_EQ_U32(nvmtl_air_nir_cache_build_meta(&id, &mb), NVMTL_ISA_OK);
    CHECK(nvmtl_isa_cache_compute_key(&ma, &ka) == NVMTL_ISA_OK);
    CHECK(nvmtl_isa_cache_compute_key(&mb, &kb) == NVMTL_ISA_OK);
    CHECK(memcmp(ka.bytes, kb.bytes, sizeof ka.bytes) != 0);

    /* Same AIR/function name, different FC value sets -> distinct keys; sorted order -> same key. */
    nullarc_air_nir_fc_spec_t fa[2], fb[2], fc[2];
    memset(fa, 0, sizeof fa);
    fa[0].index = 0u; fa[0].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32; fa[0].byte_size = 4u; fa[0].value[0] = 1u;
    fa[1].index = 1u; fa[1].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32; fa[1].byte_size = 4u; fa[1].value[0] = 2u;
    fb[0] = fa[0]; fb[0].value[0] = 3u; fb[1] = fa[1];
    fc[0] = fa[1]; fc[1] = fa[0];
    memset(&id, 0, sizeof id);
    id.ll = ll; id.ll_len = strlen(ll);
    id.abi_version = NVMTL_ISA_ABI_GRAPHICS_V2;
    id.stage = NVMTL_ISA_STAGE_PS;
    id.wave_size = 32u;
    id.ext_flags = NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC;
    id.dylib_fingerprint = fp;
    id.fc_specs = fa; id.fc_spec_count = 2u;
    CHECK_EQ_U32(nvmtl_air_nir_cache_build_meta(&id, &ma), NVMTL_ISA_OK);
    id.fc_specs = fb;
    CHECK_EQ_U32(nvmtl_air_nir_cache_build_meta(&id, &mb), NVMTL_ISA_OK);
    id.fc_specs = fc;
    nvmtl_isa_entry_meta_t mc;
    CHECK_EQ_U32(nvmtl_air_nir_cache_build_meta(&id, &mc), NVMTL_ISA_OK);
    CHECK(nvmtl_isa_cache_compute_key(&ma, &ka) == NVMTL_ISA_OK);
    CHECK(nvmtl_isa_cache_compute_key(&mb, &kb) == NVMTL_ISA_OK);
    nvmtl_isa_cache_key_t kc;
    CHECK(nvmtl_isa_cache_compute_key(&mc, &kc) == NVMTL_ISA_OK);
    CHECK(memcmp(ka.bytes, kb.bytes, sizeof ka.bytes) != 0);
    CHECK(memcmp(ka.bytes, kc.bytes, sizeof ka.bytes) == 0);
}

static void test_phase18_selection_rules(void)
{
    CHECK_EQ_U32(nvmtl_air_nir_gfx_tex_ext_selected(NULL), 0);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_tex_ext_selected(""), 0);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_tex_ext_selected("0"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_tex_ext_selected("true"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_tex_ext_selected("1 "), 0);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_tex_ext_selected("10"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_tex_ext_selected("1"), 1);

    clear_env();
    CHECK_EQ_U32(nvmtl_air_nir_gfx_tex_ext_enabled(), 0);
    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_tex_ext_enabled(), 1);
    clear_env();
    setenv("NVMTL_AIR_COMPILER_TEX", "1", 1);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_tex_ext_enabled(), 1);
    clear_env();
    setenv("NVMTL_AIR_COMPILER_PHASE15", "1", 1);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_tex_ext_enabled(), 0);
    clear_env();
}

static void test_phase18_compute_depth2d_kind_validation(void)
{
    synthetic_shader s;
    nvmtl_air_nir_layout l;
    char err[256] = {0};
    clear_env();
    fill_texture_synthetic(&s);
    s.c.tex_slots[0].kind = NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&s.c, &l, err, sizeof err), NVMTL_AIR_NIR_OK);
    CHECK_EQ_U32(l.tex_slots[0].kind, NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D);
    CHECK_EQ_U32(l.tex_slots[1].kind, NVMTL_AIR_NIR_TEX_KIND_SAMPLER);

    /* depth2d counts as a texture, never as a sampler. */
    synthetic_shader b = s;
    b.c.n_textures = 0u;
    b.c.n_samplers = 2u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
    /* depth2d_array never reaches a runtime slot kind (kind 6 remains unknown). */
    b = s;
    b.c.tex_slots[0].kind = 6u;
    CHECK_EQ_U32(nvmtl_air_nir_get_layout(&b.c, &l, err, sizeof err), NVMTL_AIR_NIR_ERR_LAYOUT);
}

static void test_phase18_graphics_binding_map_tex_kinds_and_sysvals(void)
{
    nvmtl_air_nir_gfx_binding_map bm;
    char err[256] = {0};
    static const char arr_ll[] =
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4, !5, !6}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 1}\n"
        "!5 = !{i32 1, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<float, access::sample>\", !\"air.arg_name\", !\"tex\"}\n"
        "!6 = !{i32 2, !\"air.sampler\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"sampler\", !\"air.arg_name\", !\"smp\"}\n";
    static const char depth_ll[] =
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4, !5}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0}\n"
        "!4 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"depth2d<float, access::sample>\", !\"air.arg_name\", !\"dtex\"}\n"
        "!5 = !{i32 1, !\"air.sampler\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"sampler\", !\"air.arg_name\", !\"smp\"}\n";
    static const char sysval_ll[] =
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4, !5, !6}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 2, i32 1, !\"air.read\", !\"air.address_space\", i32 1}\n"
        "!5 = !{i32 1, !\"air.point_coord\", !\"air.arg_type_name\", !\"float2\", !\"air.arg_name\", !\"pc\"}\n"
        "!6 = !{i32 2, !\"air.base_instance\", !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"bi\"}\n";

    clear_env();
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_bindings(arr_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, 1u, 1u, 1u,
                                                       &bm, err, sizeof err), 0);
    CHECK(err[0] != 0);
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_bindings(depth_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, 0u, 1u, 1u,
                                                       &bm, err, sizeof err), 0);
    CHECK(err[0] != 0);

    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_bindings(arr_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, 1u, 1u, 1u,
                                                       &bm, err, sizeof err), 1);
    CHECK_EQ_U32(bm.tex_slots[0].kind, NVMTL_AIR_NIR_TEX_KIND_TEXTURE_2D_ARRAY);
    CHECK_EQ_U32(bm.tex_slots[0].metal_index, 0u);
    CHECK_EQ_U32(bm.tex_slots[1].kind, NVMTL_AIR_NIR_TEX_KIND_SAMPLER);
    CHECK_EQ_U32(bm.buffer_binding[0], 0u);
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_bindings(depth_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, 0u, 1u, 1u,
                                                       &bm, err, sizeof err), 1);
    CHECK_EQ_U32(bm.tex_slots[0].kind, NVMTL_AIR_NIR_TEX_KIND_DEPTH_2D);
    CHECK_EQ_U32(bm.tex_slots[1].kind, NVMTL_AIR_NIR_TEX_KIND_SAMPLER);

    /* Phase 18 sysvals (air.point_coord / air.base_instance) are skipped like other non-binding arguments. */
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_bindings(sysval_ll, NULLARC_AIR_NIR_STAGE_FRAGMENT, 1u, 0u, 0u,
                                                       &bm, err, sizeof err), 1);
    CHECK_EQ_U32(bm.n_buffers, 1u);
    CHECK_EQ_U32(bm.buffer_binding[0], 2u);
    CHECK_EQ_U32(bm.n_tex_slots, 0u);
    clear_env();
}

static void test_phase18_graphics_texture_guard_relaxation(void)
{
    nvmtl_air_nir_telemetry t;
    nullarc_air_nir_graphics_result_t r;
    nvmtl_air_nir_graphics_opts gopts;
    char err[256];
    static const char arr_ll[] = "define void @f() { ret void }\n; texture2d_array<float, access::sample>\n";
    static const char depth_ll[] = "define void @f() { ret void }\n; depth2d<float, access::sample>\n";
    static const char arr_ref_ll[] =
        "define void @f() { ret void }\n; array_ref<texture2d<float, sample>>\n";
    static const char *const always_closed[] = {
        "define void @f() { ret void }\n; texture3d<float, access::sample>\n",
        "define void @f() { ret void }\n; texturecube<float, access::sample>\n",
        "define void @f() { ret void }\n; texture1d<float, access::sample>\n",
        "define void @f() { ret void }\n; texture2d_ms<float, access::read>\n",
        "define void @f() { ret void }\n; texture_buffer<float, access::read>\n",
        "define void @f() { ret void }\n; depth2d_array<float, access::sample>\n",
        "define void @f() { ret void }\n; !\"air.patch\"\n",
        "define void @f() { ret void }\n; MTL_VISIBLE_FN_REF\n",
        "define void @f() { ret void }\n; !\"air.indirect_argument\"\n",
    };

    memset(&gopts, 0, sizeof gopts);
    gopts.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    gopts.wave_size = 32u;
    gopts.flags = NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES;

    /* Default: G2 graphics compile refuses texture2d_array and depth2d fail-closed before dlopen. */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-phase18-gfx-tex.dylib", 1);
    memset(&r, 0, sizeof r);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2(arr_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);
    CHECK(strstr(err, "AIR texture2d_array graphics descriptors are not supported at runtime (fail closed)") != NULL);
    nvmtl_air_nir_graphics_result_free(&r);
    memset(&r, 0, sizeof r);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2(depth_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);
    CHECK(strstr(err, "AIR depth2d graphics descriptors are not supported at runtime (fail closed)") != NULL);
    nvmtl_air_nir_graphics_result_free(&r);
    /* Legacy Graphics ABI v2 compile gates texture2d_array too, but keeps the Phase 13 depth2d contract. */
    memset(&r, 0, sizeof r);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(arr_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_nir_graphics_result_free(&r);
    memset(&r, 0, sizeof r);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(depth_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.graphics_unsupported_fallbacks, 3u);
    CHECK_EQ_U64(t.dlopen_failures, 1u);
    CHECK_EQ_U64(t.dlopen_ok, 0u);

    /* Explicit token (NVMTL_AIR_COMPILER_GFX_TEX_EXT=1) admits both kinds to dylib loading. */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-phase18-gfx-tex-optin.dylib", 1);
    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);
    memset(&r, 0, sizeof r);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2(arr_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);
    memset(&r, 0, sizeof r);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2(depth_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);
    memset(&r, 0, sizeof r);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(arr_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);
    /* The token never relaxes the always-closed feature set. */
    for (size_t i = 0; i < sizeof always_closed / sizeof always_closed[0]; i++) {
        memset(&r, 0, sizeof r);
        CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2(always_closed[i], &gopts, &r, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);
        nvmtl_air_nir_graphics_result_free(&r);
    }
    memset(&r, 0, sizeof r);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2(arr_ref_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_nir_graphics_result_free(&r);

    /* NVMTL_AIR_COMPILER_TEX=1 is accepted as the existing texture opt-in token too. */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-phase18-gfx-tex-texx.dylib", 1);
    setenv("NVMTL_AIR_COMPILER_TEX", "1", 1);
    memset(&r, 0, sizeof r);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2(arr_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);
    memset(&r, 0, sizeof r);
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2(depth_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);
    clear_env();
}

static void test_phase18_base_instance_layout_contract(void)
{
    nvmtl_air_nir_gfx_layout_info info;
    char err[256];
    nullarc_air_nir_graphics_result_t r;

    /* VS: 1 buffer + attr ring + {base_vertex, base_instance} pair (8 SGPRs total). */
    w10_init_vertex(&r);
    r.user_sgprs = 8u;
    r.n_buffers = 1u;
    r.vs_param_exports = 1u;
    r.vs_has_attr_ring = 1u;
    r.attr_ring_sgpr_offset = 2u;
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 0u, 0u, 2u);
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BASE_INSTANCE, 0u, 6u, 2u);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, &info, err, sizeof err), 0);
    CHECK_EQ_U32(info.base_instance_sgpr_offset, 6u);
    CHECK_EQ_U32(info.sgpr_footprint, 8u);
    /* VS pair must be 2 words and unique. */
    r.arg_slots[1].size = 1u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);
    r.arg_slots[1].size = 2u;
    r.arg_slots[1].index = 1u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    /* PS: base_instance as the only USER_DATA word (user_sgprs == 1 is valid only for this shape). */
    w10_init_fragment(&r);
    r.user_sgprs = 1u;
    r.num_inputs = 0u;
    r.spi_ps_input_cntl_count = 0u;
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BASE_INSTANCE, 0u, 0u, 1u);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, &info, err, sizeof err), 0);
    CHECK_EQ_U32(info.base_instance_sgpr_offset, 0u);
    /* PS base_instance width must be 1 word. */
    r.arg_slots[0].size = 2u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    /* VS texture binding layout contract: Set-0 table [0:1] followed by the attr ring [2:5]. */
    w10_init_vertex(&r);
    r.user_sgprs = 6u;
    r.has_textures = 1u;
    r.n_textures = 1u;
    r.n_samplers = 1u;
    r.desc_table_sgpr_offset = 0u;
    r.vs_param_exports = 1u;
    r.vs_has_attr_ring = 1u;
    r.attr_ring_sgpr_offset = 2u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, &info, err, sizeof err), 0);
    CHECK_EQ_U32(info.desc_table_sgpr_offset, 0u);
    CHECK_EQ_U32(info.attr_ring_sgpr_offset, 2u);

    /* Argument-table VS with base_instance pair after the table pointer + attr ring. */
    w10_init_vertex(&r);
    r.arg_abi = NULLARC_AIR_NIR_LAYOUT_ARG_TABLE;
    r.user_sgprs = 8u;
    r.arg_buffer_bytes = 8u;
    r.n_buffers = 1u;
    r.vs_param_exports = 1u;
    r.vs_has_attr_ring = 1u;
    r.attr_ring_sgpr_offset = 2u;
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BUFFER, 0u, 0u, 8u);
    w10_add_slot(&r, NULLARC_AIR_NIR_SLOT_BASE_INSTANCE, 0u, 6u, 2u);
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, &info, err, sizeof err), 0);
    CHECK_EQ_U32(info.base_instance_sgpr_offset, 6u);
}

static void test_wave18a_fc_gate_audit(void)
{
    /* Wave 18A-2 (Item 270) / Wave 18C (Item 273): FC gate matrix. NVMTL_AIR_COMPILER_FC is DEFAULT-ON for
     * AIR-NIR opt-in processes; the exact "0" kill-switch still overrides NVMTL_AIR_COMPILER_PHASE15=1;
     * unexpected non-empty values fall back to PHASE15 exact "1"; malformed/unsupported typed specs fail
     * closed before dlopen. */
    clear_env();
    CHECK_EQ_U32(nvmtl_air_nir_fc_enabled(), 1);
    setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_enabled(), 1);
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    setenv("NVMTL_AIR_COMPILER_PHASE15", "1", 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_enabled(), 0);
    unsetenv("NVMTL_AIR_COMPILER_PHASE15");
    setenv("NVMTL_AIR_COMPILER_FC", "true", 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_enabled(), 0);
    setenv("NVMTL_AIR_COMPILER_FC", "1 ", 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_enabled(), 0);
    unsetenv("NVMTL_AIR_COMPILER_FC");
    setenv("NVMTL_AIR_COMPILER_PHASE15", "1", 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_enabled(), 1);
    clear_env();

    static const char fc_ll[] =
        "@fc_b.MTL_FC_INIT_0_b = internal addrspace(2) externally_initialized constant i8 undef, section \"air.fc_initializer\", align 1\n"
        "define <4 x float> @f(<2 x float> %uv) {\n"
        "entry:\n"
        "  %v = load i8, ptr addrspace(2) @fc_b.MTL_FC_INIT_0_b, align 1\n"
        "  %c = icmp ne i8 %v, 0\n"
        "  ret <4 x float> zeroinitializer\n"
        "}\n"
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0}\n"
        "!4 = !{ptr addrspace(2) @fc_b.MTL_FC_INIT_0_b, !\"bool\", !\"b\", i32 0, i1 false}\n"
        "!air.function_constants = !{!4}\n";

    nvmtl_air_nir_graphics_opts gopts;
    memset(&gopts, 0, sizeof gopts);
    gopts.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    gopts.wave_size = 32u;
    gopts.flags = NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES;

    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    clear_env();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-wave18a-fc.dylib", 1);
    nullarc_air_nir_graphics_result_t r;
    char err[256];
    /* Wave 18C: default env (FC unset) is default-ON -> FC module reaches the missing dylib. */
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(fc_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE);
    nvmtl_air_nir_graphics_result_free(&r);

    /* FC=0 overrides PHASE15=1: still refused before dlopen. */
    setenv("NVMTL_AIR_COMPILER_PHASE15", "1", 1);
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(fc_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);
    CHECK(strstr(err, "AIR function constants graphics modules are not supported at runtime (fail closed)") != NULL);
    nvmtl_air_nir_graphics_result_free(&r);

    /* FC=1 admits the module past the pre-dlopen guard (reaches the missing dylib). */
    setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(fc_ll, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE);
    nvmtl_air_nir_graphics_result_free(&r);

    /* Unsupported typed FC spec data_type fails closed before dlopen. */
    nullarc_air_nir_fc_spec_t bad_spec;
    memset(&bad_spec, 0, sizeof bad_spec);
    bad_spec.index = 0u;
    bad_spec.data_type = 999u;
    bad_spec.byte_size = 1u;
    bad_spec.value[0] = 1u;
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_ex(fc_ll, &gopts, &bad_spec, 1u, NULL, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);
    CHECK(strstr(err, "fail closed") != NULL);
    nvmtl_air_nir_graphics_result_free(&r);

    /* Valid typed bool spec passes the pre-dlopen validation (reaches the missing dylib). */
    bad_spec.data_type = NULLARC_AIR_NIR_FC_TYPE_BOOL;
    bad_spec.byte_size = 1u;
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_ex(fc_ll, &gopts, &bad_spec, 1u, NULL, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);

    nvmtl_air_nir_telemetry t;
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.dlopen_ok, 0u);
    clear_env();
}

static int w18b_fc_cache_key(const nvmtl_air_nir_cache_id_t *base,
                             const nullarc_air_nir_fc_spec_t *specs, uint32_t count,
                             nvmtl_isa_cache_key_t *out_key)
{
    nvmtl_air_nir_cache_id_t id = *base;
    id.fc_specs = specs;
    id.fc_spec_count = count;
    nvmtl_isa_entry_meta_t meta;
    if (nvmtl_air_nir_cache_build_meta(&id, &meta) != NVMTL_ISA_OK)
        return 0;
    return nvmtl_isa_cache_compute_key(&meta, out_key) == NVMTL_ISA_OK;
}

/* Build a synthetic graphics module declaring one FC type name. */
static void w18c_make_single_fc_ll(char *buf, size_t n, const char *type_name)
{
    snprintf(buf, n,
             "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
             "!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n!1 = !{}\n!2 = !{}\n"
             "!3 = !{ptr addrspace(2) @fc, !\"%s\", !\"v\", i32 0, i1 true}\n"
             "!air.function_constants = !{!3}\n",
             type_name);
}

/* Every FC type spelling accepted by the loader's pre-dlopen type guard (Wave 18C full matrix). */
static const char *const kW18cSupportedFcTypes[] = {
    "bool", "bool2", "bool3", "bool4", "boolean",
    "char", "char2", "char3", "char4",
    "uchar", "uchar2", "uchar3", "uchar4",
    "short", "short2", "short3", "short4",
    "ushort", "ushort2", "ushort3", "ushort4",
    "int", "int2", "int3", "int4",
    "uint", "uint2", "uint3", "uint4",
    "half", "half2", "half3", "half4",
    "float", "float2", "float3", "float4",
    "long", "ulong",
};

/* Build one module declaring every supported FC type (indices 0..N-1). Returns 1 on success. */
static int w18c_make_fc_matrix_ll(char *buf, size_t cap)
{
    size_t off = (size_t)snprintf(buf, cap,
                                  "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
                                  "!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n!1 = !{}\n!2 = !{}\n");
    const size_t ntypes = sizeof kW18cSupportedFcTypes / sizeof kW18cSupportedFcTypes[0];
    for (size_t i = 0; i < ntypes; i++) {
        if (off + 128u >= cap)
            return 0;
        off += (size_t)snprintf(buf + off, cap - off,
                                "!%zu = !{ptr addrspace(2) @fc%zu, !\"%s\", !\"v%zu\", i32 %zu, i1 true}\n",
                                i + 3u, i, kW18cSupportedFcTypes[i], i, i);
    }
    if (off + 64u >= cap)
        return 0;
    off += (size_t)snprintf(buf + off, cap - off, "!air.function_constants = !{");
    for (size_t i = 0; i < ntypes; i++) {
        if (off + 16u >= cap)
            return 0;
        off += (size_t)snprintf(buf + off, cap - off, "%s!%zu", i ? ", " : "", i + 3u);
    }
    if (off + 4u >= cap)
        return 0;
    snprintf(buf + off, cap - off, "}\n");
    return 1;
}

static void test_wave18b_fc_gate_and_type_guard(void)
{
    /* Wave 18B (Item 272) / Wave 18C (Item 273): FC gate matrix. Graduated default-ON: unset/empty -> 1;
     * exact "1" -> 1; exact "0" kill-switch -> 0 (overrides PHASE15=1); unexpected non-empty -> PHASE15 exact
     * "1". */
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected(NULL, NULL), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected(NULL, ""), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("1", NULL), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("1", "0"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("1", "1"), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected(NULL, "1"), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected(NULL, "true"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("0", "1"), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("0", NULL), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("0", "0"), 0);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("1", "true"), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("true", "1"), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected("1", "1 "), 1);
    CHECK_EQ_U32(nvmtl_air_nir_fc_selected(NULL, "1 "), 0);

    /* Unsupported FC types (double/struct/array/matrix/long2) fail closed pre-dlopen with deterministic
     * diagnostics on both the compute and graphics paths. */
    static const char fc_double_ll[] =
        "@fc_d.MTL_FC_INIT_0_d = internal addrspace(2) externally_initialized constant double undef, section \"air.fc_initializer\", align 8\n"
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n!1 = !{}\n!2 = !{}\n"
        "!3 = !{ptr addrspace(2) @fc_d.MTL_FC_INIT_0_d, !\"double\", !\"d\", i32 0, i1 true}\n"
        "!air.function_constants = !{!3}\n";
    static const char fc_struct_ll[] =
        "%struct.fcparams = type { float, i32 }\n"
        "@fc_s.MTL_FC_INIT_0_s = internal addrspace(2) externally_initialized constant %struct.fcparams undef, section \"air.fc_initializer\", align 8\n"
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n!1 = !{}\n!2 = !{}\n"
        "!3 = !{ptr addrspace(2) @fc_s.MTL_FC_INIT_0_s, !\"struct.fcparams\", !\"s\", i32 0, i1 true}\n"
        "!air.function_constants = !{!3}\n";
    static const char fc_array_ll[] =
        "@fc_a.MTL_FC_INIT_0_a = internal addrspace(2) externally_initialized constant [4 x float] undef, section \"air.fc_initializer\", align 16\n"
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n!1 = !{}\n!2 = !{}\n"
        "!3 = !{ptr addrspace(2) @fc_a.MTL_FC_INIT_0_a, !\"float[4]\", !\"a\", i32 0, i1 true}\n"
        "!air.function_constants = !{!3}\n";
    static const char fc_matrix_ll[] =
        "@fc_m.MTL_FC_INIT_0_m = internal addrspace(2) externally_initialized constant [4 x float] undef, section \"air.fc_initializer\", align 16\n"
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n!1 = !{}\n!2 = !{}\n"
        "!3 = !{ptr addrspace(2) @fc_m.MTL_FC_INIT_0_m, !\"float2x2\", !\"m\", i32 0, i1 true}\n"
        "!air.function_constants = !{!3}\n";
    static const char fc_longvec_ll[] =
        "@fc_l.MTL_FC_INIT_0_l = internal addrspace(2) externally_initialized constant [2 x i64] undef, section \"air.fc_initializer\", align 16\n"
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n!1 = !{}\n!2 = !{}\n"
        "!3 = !{ptr addrspace(2) @fc_l.MTL_FC_INIT_0_l, !\"long2\", !\"l\", i32 0, i1 true}\n"
        "!air.function_constants = !{!3}\n";
    static const char fc_missing_node_ll[] =
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n!1 = !{}\n!2 = !{}\n"
        "!air.function_constants = !{!9}\n";
    /* Every supported scalar/vector FC type name must pass the pre-dlopen type guard. */
    static const char fc_supported_ll[] =
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n!1 = !{}\n!2 = !{}\n"
        "!3 = !{ptr addrspace(2) @a, !\"bool\", !\"a\", i32 0, i1 true}\n"
        "!4 = !{ptr addrspace(2) @b, !\"bool4\", !\"b\", i32 1, i1 true}\n"
        "!5 = !{ptr addrspace(2) @c, !\"boolean\", !\"c\", i32 2, i1 true}\n"
        "!6 = !{ptr addrspace(2) @d, !\"char3\", !\"d\", i32 3, i1 true}\n"
        "!7 = !{ptr addrspace(2) @e, !\"uchar4\", !\"e\", i32 4, i1 true}\n"
        "!8 = !{ptr addrspace(2) @g, !\"short2\", !\"g\", i32 5, i1 true}\n"
        "!9 = !{ptr addrspace(2) @h, !\"ushort3\", !\"h\", i32 6, i1 true}\n"
        "!10 = !{ptr addrspace(2) @i, !\"int4\", !\"i\", i32 7, i1 true}\n"
        "!11 = !{ptr addrspace(2) @j, !\"uint2\", !\"j\", i32 8, i1 true}\n"
        "!12 = !{ptr addrspace(2) @k, !\"half4\", !\"k\", i32 9, i1 true}\n"
        "!13 = !{ptr addrspace(2) @l, !\"float3\", !\"l\", i32 10, i1 true}\n"
        "!14 = !{ptr addrspace(2) @m, !\"long\", !\"m\", i32 11, i1 true}\n"
        "!15 = !{ptr addrspace(2) @n, !\"ulong\", !\"n\", i32 12, i1 true}\n"
        "!air.function_constants = !{!3, !4, !5, !6, !7, !8, !9, !10, !11, !12, !13, !14, !15}\n";

    const struct { const char *ll; const char *type; } bad[] = {
        { fc_double_ll, "double" },
        { fc_struct_ll, "struct.fcparams" },
        { fc_array_ll, "float[4]" },
        { fc_matrix_ll, "float2x2" },
        { fc_longvec_ll, "long2" },
    };
    nvmtl_air_nir_opts opts = make_opts(16, 16, 1);
    nvmtl_air_nir_graphics_opts gopts;
    memset(&gopts, 0, sizeof gopts);
    gopts.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    gopts.wave_size = 32u;
    nvmtl_air_nir_compiled c;
    nullarc_air_nir_graphics_result_t gr;
    nvmtl_air_nir_telemetry t;
    char err[256];

    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char want[200];
        snprintf(want, sizeof want,
                 "AIR function constant type '%s' is not supported at runtime (fail closed)", bad[i].type);

        clear_env();
        nvmtl_air_nir_loader_reset();
        nvmtl_air_nir_telemetry_reset();
        set_env("native", "nir", "/nonexistent/nullarc-w18b-fc.dylib");
        setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
        memset(&c, 0, sizeof c);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile(bad[i].ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK(strstr(err, want) != NULL);
        nvmtl_air_nir_telemetry_get(&t);
        CHECK_EQ_U64(t.unsupported_fallbacks, 1u);
        CHECK_EQ_U64(t.dlopen_failures, 0u);
        CHECK_EQ_U64(t.compile_failures, 0u);

        clear_env();
        nvmtl_air_nir_loader_reset();
        nvmtl_air_nir_telemetry_reset();
        set_env(NULL, NULL, "/nonexistent/nullarc-w18b-fc.dylib");
        setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
        setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
        memset(&gr, 0, sizeof gr);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(bad[i].ll, &gopts, &gr, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK_EQ_U32(gr.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);
        CHECK(strstr(gr.diagnostic, want) != NULL);
        nvmtl_air_nir_graphics_result_free(&gr);
        nvmtl_air_nir_telemetry_get(&t);
        CHECK_EQ_U64(t.graphics_unsupported_fallbacks, 1u);
        CHECK_EQ_U64(t.dlopen_ok, 0u);
        CHECK_EQ_U64(t.graphics_compile_failures, 0u);
    }

    /* Wave 18C (Item 273) spelling alignment: the untouched live dylib's fc_type_layout() splits the base
     * name at the first digit, so int8/uint8/int16/uint16 parse as 8/16-component 32-bit int vectors and
     * int32/uint32/int64/uint64 exceed its component cap; none are width-matched. bfloat/double/struct/array/
     * matrix/long2..4 and unknown spellings likewise stay strictly fail-closed pre-dlopen. */
    static const char *const bad_spellings[] = {
        "bfloat", "int8", "uint8", "int16", "uint16", "int32", "uint32", "int64", "uint64",
        "long3", "long4", "ulong2", "ulong4", "float5", "bool0", "double2", "Bool", "floatx",
    };
    for (size_t i = 0; i < sizeof bad_spellings / sizeof bad_spellings[0]; i++) {
        char ll[512];
        char want[200];
        w18c_make_single_fc_ll(ll, sizeof ll, bad_spellings[i]);
        snprintf(want, sizeof want,
                 "AIR function constant type '%s' is not supported at runtime (fail closed)",
                 bad_spellings[i]);

        clear_env();
        nvmtl_air_nir_loader_reset();
        nvmtl_air_nir_telemetry_reset();
        set_env("native", "nir", "/nonexistent/nullarc-w18c-fc-spell.dylib");
        setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
        memset(&c, 0, sizeof c);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile(ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK(strstr(err, want) != NULL);
        nvmtl_air_nir_telemetry_get(&t);
        CHECK_EQ_U64(t.dlopen_failures, 0u);
        CHECK_EQ_U64(t.unsupported_fallbacks, 1u);

        clear_env();
        nvmtl_air_nir_loader_reset();
        nvmtl_air_nir_telemetry_reset();
        set_env(NULL, NULL, "/nonexistent/nullarc-w18c-fc-spell.dylib");
        setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
        setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
        memset(&gr, 0, sizeof gr);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(ll, &gopts, &gr, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK_EQ_U32(gr.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);
        CHECK(strstr(gr.diagnostic, want) != NULL);
        nvmtl_air_nir_graphics_result_free(&gr);
    }

    /* Full supported type matrix: every scalar/vector spelling accepted by air_fc_type_name_supported passes
     * the pre-dlopen guard on both compute and graphics paths under the graduated default env (FC unset). */
    {
        static char matrix_ll[8192];
        CHECK(w18c_make_fc_matrix_ll(matrix_ll, sizeof matrix_ll));
        clear_env();
        nvmtl_air_nir_loader_reset();
        nvmtl_air_nir_telemetry_reset();
        set_env("native", "nir", "/nonexistent/nullarc-w18c-fc-matrix.dylib");
        memset(&c, 0, sizeof c);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile(matrix_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
        set_env(NULL, NULL, "/nonexistent/nullarc-w18c-fc-matrix.dylib");
        setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
        memset(&gr, 0, sizeof gr);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(matrix_ll, &gopts, &gr, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_DLOPEN);
        CHECK_EQ_U32(gr.reason, NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE);
        nvmtl_air_nir_graphics_result_free(&gr);
        nvmtl_air_nir_telemetry_get(&t);
        CHECK_EQ_U64(t.unsupported_fallbacks, 0u);
        CHECK_EQ_U64(t.graphics_unsupported_fallbacks, 0u);
        CHECK_EQ_U64(t.dlopen_failures, 2u);

        /* Same matrix under the exact FC=0 kill-switch stays fail-closed pre-dlopen. */
        clear_env();
        nvmtl_air_nir_loader_reset();
        nvmtl_air_nir_telemetry_reset();
        set_env("native", "nir", "/nonexistent/nullarc-w18c-fc-matrix.dylib");
        setenv("NVMTL_AIR_COMPILER_PHASE15", "1", 1);
        setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
        memset(&c, 0, sizeof c);
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_compile(matrix_ll, &opts, &c, err, sizeof err),
                     NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        CHECK(strstr(err, "AIR function constants are not supported at runtime (fail closed)") != NULL);
        nvmtl_air_nir_telemetry_get(&t);
        CHECK_EQ_U64(t.dlopen_failures, 0u);
        CHECK_EQ_U64(t.unsupported_fallbacks, 1u);
    }

    /* PHASE15=1 + FC=0 keeps the default fail-closed FC refusal (type guard is never reached). */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-w18b-fc.dylib");
    setenv("NVMTL_AIR_COMPILER_PHASE15", "1", 1);
    setenv("NVMTL_AIR_COMPILER_FC", "0", 1);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(fc_double_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK(strstr(err, "AIR function constants are not supported at runtime (fail closed)") != NULL);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.dlopen_ok, 0u);
    CHECK_EQ_U64(t.unsupported_fallbacks, 1u);

    /* Supported scalar/vector FC types pass the pre-dlopen type guard and reach the missing dylib. */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-w18b-fc.dylib");
    setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(fc_supported_ll, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    set_env(NULL, NULL, "/nonexistent/nullarc-w18b-fc.dylib");
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    memset(&gr, 0, sizeof gr);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(fc_supported_ll, &gopts, &gr, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(gr.reason, NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE);
    nvmtl_air_nir_graphics_result_free(&gr);

    /* Missing metadata node reference fails closed with a deterministic diagnostic. */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-w18b-fc.dylib");
    setenv("NVMTL_AIR_COMPILER_FC", "1", 1);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(fc_missing_node_ll, &opts, &c, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK(strstr(err, "AIR function constant metadata node !9 is missing (fail closed)") != NULL);

    clear_env();
    nvmtl_air_nir_loader_reset();
}

static void test_wave18b_fc_cache_key_distinctness(void)
{
    /* Wave 18B (Item 272): airc_spec_digest distinctness across FC values, types, index sets and ordering. */
    static const char ll[] =
        "!air.fragment = !{!0}\n!0 = !{ptr @ps, !1, !2}\n!1 = !{}\n!2 = !{}\n";
    uint8_t fp[32];
    memset(fp, 0x3C, sizeof fp);
    nvmtl_air_nir_cache_id_t base;
    memset(&base, 0, sizeof base);
    base.ll = ll;
    base.ll_len = strlen(ll);
    base.abi_version = NVMTL_ISA_ABI_GRAPHICS_V2;
    base.stage = NVMTL_ISA_STAGE_PS;
    base.wave_size = 32u;
    base.ext_flags = NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC;
    base.dylib_fingerprint = fp;

    nullarc_air_nir_fc_spec_t a[3], b[3], c[3];
    memset(a, 0, sizeof a);
    float fv = 1.0f;
    a[0].index = 0u;
    a[0].data_type = NULLARC_AIR_NIR_FC_TYPE_FLOAT;
    a[0].byte_size = 4u;
    memcpy(a[0].value, &fv, 4u);
    a[1].index = 1u;
    a[1].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32;
    a[1].byte_size = 4u;
    a[1].value[0] = 7u;
    a[2].index = 2u;
    a[2].data_type = NULLARC_AIR_NIR_FC_TYPE_BOOL;
    a[2].byte_size = 1u;
    a[2].value[0] = 1u;

    nvmtl_isa_cache_key_t k0, k1;
    CHECK(w18b_fc_cache_key(&base, a, 2u, &k0));

    /* Different FC value -> distinct key. */
    memcpy(b, a, sizeof a);
    float fv2 = 2.0f;
    memcpy(b[0].value, &fv2, 4u);
    CHECK(w18b_fc_cache_key(&base, b, 2u, &k1));
    CHECK(memcmp(k0.bytes, k1.bytes, sizeof k0.bytes) != 0);

    /* Different FC type with identical raw bytes -> distinct key. */
    memcpy(b, a, sizeof a);
    b[0].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32;
    CHECK(w18b_fc_cache_key(&base, b, 2u, &k1));
    CHECK(memcmp(k0.bytes, k1.bytes, sizeof k0.bytes) != 0);

    /* Different byte_size -> distinct key. */
    memcpy(b, a, sizeof a);
    b[1].byte_size = 8u;
    CHECK(w18b_fc_cache_key(&base, b, 2u, &k1));
    CHECK(memcmp(k0.bytes, k1.bytes, sizeof k0.bytes) != 0);

    /* Different index set ({0,1} vs {0,2}) -> distinct key. */
    memcpy(b, a, sizeof a);
    b[1] = a[2];
    CHECK(w18b_fc_cache_key(&base, b, 2u, &k1));
    CHECK(memcmp(k0.bytes, k1.bytes, sizeof k0.bytes) != 0);

    /* Different FC count ({0,1} vs {0,1,2}) -> distinct key. */
    CHECK(w18b_fc_cache_key(&base, a, 3u, &k1));
    CHECK(memcmp(k0.bytes, k1.bytes, sizeof k0.bytes) != 0);

    /* No FC specs vs FC specs -> distinct key (same ext flags). */
    CHECK(w18b_fc_cache_key(&base, NULL, 0u, &k1));
    CHECK(memcmp(k0.bytes, k1.bytes, sizeof k0.bytes) != 0);

    /* Identical specs in different input orders -> identical key (canonical sorted digest). */
    c[0] = a[1];
    c[1] = a[0];
    CHECK(w18b_fc_cache_key(&base, c, 2u, &k1));
    CHECK(memcmp(k0.bytes, k1.bytes, sizeof k0.bytes) == 0);
    c[0] = a[2];
    c[1] = a[0];
    c[2] = a[1];
    nvmtl_isa_cache_key_t k3a, k3b;
    CHECK(w18b_fc_cache_key(&base, a, 3u, &k3a));
    CHECK(w18b_fc_cache_key(&base, c, 3u, &k3b));
    CHECK(memcmp(k3a.bytes, k3b.bytes, sizeof k3a.bytes) == 0);
}

/* ---- Wave 18C (Item 273): metadata-aware live-argument scan, SPI_BARYC whitelist, FC type matrix ---- */

static void test_wave18c_live_texture_arg_scan(void)
{
    nvmtl_air_nir_telemetry t;
    nvmtl_air_nir_compiled c;
    nvmtl_air_nir_opts opts = make_opts(16, 16, 1);
    nullarc_air_nir_graphics_result_t r;
    nvmtl_air_nir_graphics_opts gopts;
    char err[512];

    static const char gfx_unused_cube_live_2darr[] =
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4, !5, !6}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
        "!4 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texturecube<float, access::sample>\", !\"air.arg_name\", !\"env\", !\"air.arg_unused\"}\n"
        "!5 = !{i32 1, !\"air.texture\", !\"air.location_index\", i32 1, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<float, access::sample>\", !\"air.arg_name\", !\"layers\"}\n"
        "!6 = !{i32 2, !\"air.sampler\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"sampler\", !\"air.arg_name\", !\"smp\"}\n";
    static const char gfx_unused_cube_only[] =
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
        "!4 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texturecube<float, access::sample>\", !\"air.arg_name\", !\"env\", !\"air.arg_unused\"}\n";
    static const char gfx_live_cube[] =
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0}\n"
        "!4 = !{i32 2, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texturecube<float, access::sample>\", !\"air.arg_name\", !\"env\"}\n";
    static const char gfx_live_2darr[] =
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
        "!4 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<float, access::sample>\", !\"air.arg_name\", !\"layers\"}\n";
    static const char gfx_unused_2darr[] =
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
        "!4 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<float, access::sample>\", !\"air.arg_name\", !\"layers\", !\"air.arg_unused\"}\n";
    static const char gfx_live_depth2d[] =
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
        "!4 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"depth2d<float, access::sample>\", !\"air.arg_name\", !\"dtex\"}\n";
    static const char gfx_unused_depth2d[] =
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
        "!4 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"depth2d<float, access::sample>\", !\"air.arg_name\", !\"dtex\", !\"air.arg_unused\"}\n";
    /* Malformed metadata: the entry references a missing argument node but the raw text mentions texturecube. */
    static const char gfx_malformed_cube[] =
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
        "; raw texturecube<float, access::sample> mention without a parseable argument node\n";
    /* Malformed argument node: no leading i32 index. */
    static const char gfx_bad_arg_node_cube[] =
        "define <4 x float> @f() { ret <4 x float> zeroinitializer }\n"
        "!air.fragment = !{!0}\n"
        "!0 = !{ptr @f, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4}\n"
        "!3 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
        "!4 = !{!\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"texturecube<float, access::sample>\", !\"air.arg_name\", !\"env\"}\n";

    static const char cs_unused_tex3d[] =
        "define void @k() { ret void }\n"
        "!air.kernel = !{!0}\n"
        "!0 = !{ptr @k, !1, !2}\n"
        "!1 = !{}\n"
        "!2 = !{!3}\n"
        "!3 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture3d<float, access::sample>\", !\"air.arg_name\", !\"vol\", !\"air.arg_unused\"}\n";
    static const char cs_live_tex3d[] =
        "define void @k() { ret void }\n"
        "!air.kernel = !{!0}\n"
        "!0 = !{ptr @k, !1, !2}\n"
        "!1 = !{}\n"
        "!2 = !{!3}\n"
        "!3 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture3d<float, access::sample>\", !\"air.arg_name\", !\"vol\"}\n";
    static const char cs_unused_2darr[] =
        "define void @k() { ret void }\n"
        "!air.kernel = !{!0}\n"
        "!0 = !{ptr @k, !1, !2}\n"
        "!1 = !{}\n"
        "!2 = !{!3}\n"
        "!3 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<float, access::sample>\", !\"air.arg_name\", !\"arr\", !\"air.arg_unused\"}\n";
    static const char cs_live_2darr[] =
        "define void @k() { ret void }\n"
        "!air.kernel = !{!0}\n"
        "!0 = !{ptr @k, !1, !2}\n"
        "!1 = !{}\n"
        "!2 = !{!3}\n"
        "!3 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d_array<float, access::sample>\", !\"air.arg_name\", !\"arr\"}\n";
    static const char cs_unused_depth2d[] =
        "define void @k() { ret void }\n"
        "!air.kernel = !{!0}\n"
        "!0 = !{ptr @k, !1, !2}\n"
        "!1 = !{}\n"
        "!2 = !{!3}\n"
        "!3 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"depth2d<float, access::sample>\", !\"air.arg_name\", !\"dtex\", !\"air.arg_unused\"}\n";
    static const char cs_live_depth2d[] =
        "define void @k() { ret void }\n"
        "!air.kernel = !{!0}\n"
        "!0 = !{ptr @k, !1, !2}\n"
        "!1 = !{}\n"
        "!2 = !{!3}\n"
        "!3 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"depth2d<float, access::sample>\", !\"air.arg_name\", !\"dtex\"}\n";

    memset(&gopts, 0, sizeof gopts);
    gopts.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    gopts.wave_size = 32u;
    gopts.flags = NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES;

    /* ---- Graphics: unused texturecube is skipped; a live texture2d_array is still GFX_TEX_EXT-gated ---- */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-w18c-live-scan.dylib", 1);

    /* Unused cube only + default env: no TEX3D needed, reaches dlopen. */
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(gfx_unused_cube_only, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_ABI_UNAVAILABLE);
    nvmtl_air_nir_graphics_result_free(&r);

    /* Unused cube + live texture2d_array + default env (GFX_TEX_EXT OFF): the unused cube does not trip the
     * 3D/cube guard; the live 2D-array argument is rejected with its exact index/name/type diagnostic. */
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(gfx_unused_cube_live_2darr, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK_EQ_U32(r.reason, NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE);
    CHECK(strstr(err, "AIR texture2d_array graphics descriptors are not supported at runtime (fail closed)") != NULL);
    CHECK(strstr(err, "live arg=1 name=layers type=texture2d_array<float, access::sample> (unused=0)") != NULL);
    CHECK(strstr(err, "texture3d/texturecube") == NULL);
    nvmtl_air_nir_graphics_result_free(&r);

    /* With GFX_TEX_EXT=1 the same module (unused cube + live 2D-array) passes both guards and reaches dlopen. */
    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(gfx_unused_cube_live_2darr, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);
    clear_env();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-w18c-live-scan.dylib", 1);

    /* Live cube: rejected pre-dlopen with exact argument detail. */
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(gfx_live_cube, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK(strstr(err, "AIR texture3d/texturecube graphics descriptors are not supported at runtime (fail closed)") != NULL);
    CHECK(strstr(err, "live arg=2 name=env type=texturecube<float, access::sample> (unused=0)") != NULL);
    nvmtl_air_nir_graphics_result_free(&r);

    /* Live 2D-array: rejected when GFX_TEX_EXT is OFF, admitted to dlopen when GFX_TEX_EXT=1. */
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(gfx_live_2darr, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK(strstr(err, "live arg=0 name=layers type=texture2d_array<float, access::sample> (unused=0)") != NULL);
    nvmtl_air_nir_graphics_result_free(&r);
    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(gfx_live_2darr, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);
    /* Unused 2D-array: skipped even with GFX_TEX_EXT OFF. */
    unsetenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT");
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(gfx_unused_2darr, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);

    /* G2 depth2d gate: live rejected when OFF (exact detail), admitted when GFX_TEX_EXT=1; unused skipped. */
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2(gfx_live_depth2d, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK(strstr(err, "AIR depth2d graphics descriptors are not supported at runtime (fail closed)") != NULL);
    CHECK(strstr(err, "live arg=0 name=dtex type=depth2d<float, access::sample> (unused=0)") != NULL);
    nvmtl_air_nir_graphics_result_free(&r);
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2(gfx_unused_depth2d, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);
    setenv("NVMTL_AIR_COMPILER_GFX_TEX_EXT", "1", 1);
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics_g2(gfx_live_depth2d, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_DLOPEN);
    nvmtl_air_nir_graphics_result_free(&r);

    /* Malformed metadata + raw texturecube mention: fail closed with the base diagnostic (never bypass). */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    setenv("NVMTL_AIR_GRAPHICS_COMPILER", "nir", 1);
    setenv("NVMTL_AIR_NIR_DYLIB", "/nonexistent/nullarc-w18c-live-scan-malformed.dylib", 1);
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(gfx_malformed_cube, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK(strstr(err, "AIR texture3d/texturecube graphics descriptors are not supported at runtime (fail closed)") != NULL);
    nvmtl_air_nir_graphics_result_free(&r);
    memset(&r, 0, sizeof r);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile_graphics(gfx_bad_arg_node_cube, &gopts, &r, err, sizeof err),
                 NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    nvmtl_air_nir_graphics_result_free(&r);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.graphics_unsupported_fallbacks, 2u);
    CHECK_EQ_U64(t.dlopen_ok, 0u);

    /* ---- Compute: unused 3D/2D-array/depth2d skipped; live ones stay strictly gated ---- */
    clear_env();
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();
    set_env("native", "nir", "/nonexistent/nullarc-w18c-live-scan-cs.dylib");
    opts.flags = 0u;

    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(cs_unused_tex3d, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(cs_unused_2darr, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(cs_unused_depth2d, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);

    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(cs_live_tex3d, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK(strstr(err, "AIR texture3d/texturecube descriptors are not supported at runtime (fail closed)") != NULL);
    CHECK(strstr(err, "live arg=0 name=vol type=texture3d<float, access::sample> (unused=0)") != NULL);
    CHECK(c.isa == NULL);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(cs_live_2darr, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK(strstr(err, "live arg=0 name=arr type=texture2d_array<float, access::sample> (unused=0)") != NULL);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(cs_live_depth2d, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_UNSUPPORTED);
    CHECK(strstr(err, "live arg=0 name=dtex type=depth2d<float, access::sample> (unused=0)") != NULL);
    nvmtl_air_nir_telemetry_get(&t);
    CHECK_EQ_U64(t.unsupported_fallbacks, 3u);
    CHECK_EQ_U64(t.compile_failures, 0u);

    /* Compute live 2D-array/depth2d admitted with TEX=1. */
    setenv("NVMTL_AIR_COMPILER_TEX", "1", 1);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(cs_live_2darr, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    memset(&c, 0, sizeof c);
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_compile(cs_live_depth2d, &opts, &c, err, sizeof err), NVMTL_AIR_NIR_ERR_DLOPEN);
    clear_env();
    nvmtl_air_nir_loader_reset();
}

static void test_wave18c_spi_baryc_whitelist(void)
{
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid_1x_raw(NVMTL_GFX11_SPI_BARYC_SAMPLE), 1);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid_1x_raw(NVMTL_GFX11_SPI_BARYC_CENTER), 1);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid_1x_raw(0x00010000u), 0); /* CENTROID */
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid_1x_raw(0x00030000u), 0); /* reserved */
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid_1x_raw(0x00100000u), 0); /* POS_FLOAT_ULC bit 20 */
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid_1x_raw(0x01000000u), 0); /* FRONT_FACE_ALL_BITS bit 24 */
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid_1x_raw(0x00020001u), 0); /* stray low bit */
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid_1x_raw(0xFFFFFFFFu), 0);

    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid(0x00020000u, 0x00000000u), 1);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid(0x00020000u, 0x00000F02u), 1);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid(0x00000000u, 0x00000F02u), 1);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid(0x00000000u, 0x00000F00u), 1);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid(0x00000000u, 0x00000002u), 0);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid(0x00000000u, 0x00000000u), 0);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid(0x00010000u, 0x00000F02u), 0);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid(0x00030000u, 0x00000F02u), 0);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid(0x00100000u, 0x00000F02u), 0);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid(0x01000000u, 0x00000F02u), 0);
    CHECK_EQ_U32(nvmtl_gfx11_spi_baryc_valid(0x00020001u, 0x00000F02u), 0);

    nullarc_air_nir_graphics_result_t r;
    char err[256];

    /* Frag-coord + interpolated inputs: CENTER (0x00000000) with POS_FLOAT_ENA (0x0F02) passes. */
    w10_init_fragment(&r);
    r.num_inputs = 2u;
    r.spi_ps_input_ena = 0x00000F02u;
    r.spi_ps_input_addr = 0x00000F02u;
    r.spi_baryc_cntl = 0x00000000u;
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), 0);

    /* Same but without POS_FLOAT_ENA: fails closed with the hex diagnostic. */
    w10_init_fragment(&r);
    r.num_inputs = 2u;
    r.spi_ps_input_ena = 0x00000002u;
    r.spi_ps_input_addr = 0x00000002u;
    r.spi_baryc_cntl = 0x00000000u;
    err[0] = 0;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);
    CHECK(strstr(err, "PS SPI_BARYC_CNTL=0x00000000") != NULL);
    CHECK(strstr(err, "SPI_PS_INPUT_ENA=0x00000002") != NULL);
    CHECK(strstr(err, "allowed 0x00020000, or 0x00000000 with POS_FLOAT_ENA") != NULL);

    /* SAMPLE is always accepted for interpolated inputs. */
    w10_init_fragment(&r);
    r.num_inputs = 2u;
    r.spi_ps_input_ena = 0x00000002u;
    r.spi_ps_input_addr = 0x00000002u;
    r.spi_baryc_cntl = 0x00020000u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), 0);

    /* Invalid values rejected even with POS_FLOAT_ENA set, with hex diagnostics. */
    static const uint32_t bad_baryc[] = {
        0x00010000u, 0x00030000u, 0x00100000u, 0x01000000u, 0x00020001u, 0xFFFFFFFFu,
    };
    for (size_t i = 0; i < sizeof bad_baryc / sizeof bad_baryc[0]; i++) {
        char want[64];
        w10_init_fragment(&r);
        r.num_inputs = 2u;
        r.spi_ps_input_ena = 0x00000F02u;
        r.spi_ps_input_addr = 0x00000F02u;
        r.spi_baryc_cntl = bad_baryc[i];
        err[0] = 0;
        CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);
        snprintf(want, sizeof want, "PS SPI_BARYC_CNTL=0x%08x", bad_baryc[i]);
        CHECK(strstr(err, want) != NULL);
    }

    /* num_inputs == 0 keeps the {0, 0x00020000} policy; other bits fail closed. */
    w10_init_fragment(&r);
    r.num_inputs = 0u;
    r.spi_baryc_cntl = 0x00000000u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), 0);
    w10_init_fragment(&r);
    r.num_inputs = 0u;
    r.spi_baryc_cntl = 0x00020000u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), 0);
    w10_init_fragment(&r);
    r.num_inputs = 0u;
    r.spi_baryc_cntl = 0x00010000u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);

    /* CENTER requires POS_FLOAT_ENA in both ENA and ADDR (the frontend mirrors ENA == ADDR). */
    w10_init_fragment(&r);
    r.num_inputs = 2u;
    r.spi_ps_input_ena = 0x00000F02u;
    r.spi_ps_input_addr = 0x00000002u;
    r.spi_baryc_cntl = 0x00000000u;
    CHECK_EQ_U32(nvmtl_air_nir_gfx_layout_validate(&r, NULL, NULL, err, sizeof err), -1);
}

static void test_wave18c_fc_type_matrix_digest(void)
{
    static const uint32_t mtl_dtypes[] = {
        3u, 4u, 5u, 6u,         /* Float..Float4 */
        16u, 17u, 18u, 19u,     /* Half..Half4 */
        29u, 30u, 31u, 32u,     /* Int..Int4 */
        33u, 34u, 35u, 36u,     /* UInt..UInt4 */
        37u, 38u, 39u, 40u,     /* Short..Short4 */
        41u, 42u, 43u, 44u,     /* UShort..UShort4 */
        45u, 46u, 47u, 48u,     /* Char..Char4 */
        49u, 50u, 51u, 52u,     /* UChar..UChar4 */
        53u, 54u, 55u, 56u,     /* Bool..Bool4 */
        81u, 85u,               /* Long, ULong */
    };
    const size_t n = sizeof mtl_dtypes / sizeof mtl_dtypes[0];
    CHECK_EQ_U32(n, 38u);

    static const char ll[] = "!air.fragment = !{!0}\n!0 = !{ptr @ps, !1, !2}\n!1 = !{}\n!2 = !{}\n";
    uint8_t fp[32];
    memset(fp, 0x5A, sizeof fp);
    nvmtl_air_nir_cache_id_t base;
    memset(&base, 0, sizeof base);
    base.ll = ll;
    base.ll_len = strlen(ll);
    base.abi_version = NVMTL_ISA_ABI_GRAPHICS_V2;
    base.stage = NVMTL_ISA_STAGE_PS;
    base.wave_size = 32u;
    base.ext_flags = NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC;
    base.dylib_fingerprint = fp;

    nvmtl_isa_cache_key_t keys[38];
    for (size_t i = 0; i < n; i++) {
        const uint32_t ft = nvmtl_air_nir_fc_type_from_mtl_datatype(mtl_dtypes[i]);
        CHECK_EQ_U32(ft != NULLARC_AIR_NIR_FC_TYPE_NONE, 1u);
        const uint32_t bytes = nvmtl_air_nir_fc_type_bytes(ft);
        CHECK(bytes >= 1u && bytes <= NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES);
        nullarc_air_nir_fc_spec_t s;
        memset(&s, 0, sizeof s);
        s.index = 0u;
        s.data_type = ft;
        s.byte_size = bytes;
        for (uint32_t b = 0; b < bytes; b++)
            s.value[b] = (uint8_t)(0x11u + (uint8_t)i);
        CHECK(w18b_fc_cache_key(&base, &s, 1u, &keys[i]));

        /* Every mapped MTLDataType marshals with exact type/byte_size; bools normalize to 0/1. */
        uint8_t payload[32];
        memset(payload, 0xFF, sizeof payload);
        const uint32_t idx[1] = { (uint32_t)i };
        const uint32_t dt[1] = { mtl_dtypes[i] };
        uint32_t sz[1] = { bytes };
        const uint8_t *pays[1] = { payload };
        nullarc_air_nir_fc_spec_t out[1];
        uint32_t out_n = 0u;
        char merr[128] = {0};
        CHECK_EQ_U32(nvmtl_air_nir_fc_marshal_metal(idx, dt, sz, pays, 1u, out, 1u, &out_n, merr, sizeof merr),
                     NVMTL_AIR_NIR_OK);
        CHECK_EQ_U32(out_n, 1u);
        CHECK_EQ_U32(out[0].data_type, ft);
        CHECK_EQ_U32(out[0].byte_size, bytes);
        if (ft >= NULLARC_AIR_NIR_FC_TYPE_BOOL && ft <= NULLARC_AIR_NIR_FC_TYPE_BOOL4) {
            for (uint32_t b = 0; b < bytes; b++)
                CHECK_EQ_U32(out[0].value[b], 1u);
        } else {
            CHECK_EQ_U32(out[0].value[0], 0xFFu);
        }
        if (bytes + 1u <= NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES) {
            uint32_t bad_sz[1] = { bytes + 1u };
            CHECK_EQ_U32(nvmtl_air_nir_fc_marshal_metal(idx, dt, bad_sz, pays, 1u, out, 1u, &out_n,
                                                        merr, sizeof merr),
                         NVMTL_AIR_NIR_ERR_UNSUPPORTED);
        }
    }

    /* Pairwise distinct cache keys across all 38 mapped types (type + size + value are all in the digest). */
    for (size_t i = 0; i < n; i++)
        for (size_t j = i + 1u; j < n; j++)
            CHECK(memcmp(keys[i].bytes, keys[j].bytes, sizeof keys[i].bytes) != 0);

    /* Value distinctness within the same type, and order invariance for a multi-entry table. */
    nullarc_air_nir_fc_spec_t a[2], b[2], c[2];
    memset(a, 0, sizeof a);
    a[0].index = 0u;
    a[0].data_type = NULLARC_AIR_NIR_FC_TYPE_FLOAT4;
    a[0].byte_size = 16u;
    for (uint32_t k = 0; k < 16u; k++)
        a[0].value[k] = (uint8_t)(k + 1u);
    a[1].index = 1u;
    a[1].data_type = NULLARC_AIR_NIR_FC_TYPE_INT8X4;
    a[1].byte_size = 4u;
    a[1].value[0] = 1u; a[1].value[1] = 2u; a[1].value[2] = 3u; a[1].value[3] = 4u;
    nvmtl_isa_cache_key_t k0, k1;
    CHECK(w18b_fc_cache_key(&base, a, 2u, &k0));
    memcpy(b, a, sizeof a);
    b[0].value[15] ^= 0x80u;
    CHECK(w18b_fc_cache_key(&base, b, 2u, &k1));
    CHECK(memcmp(k0.bytes, k1.bytes, sizeof k0.bytes) != 0);
    c[0] = a[1];
    c[1] = a[0];
    CHECK(w18b_fc_cache_key(&base, c, 2u, &k1));
    CHECK(memcmp(k0.bytes, k1.bytes, sizeof k0.bytes) == 0);
}

/* Item 285: explicit AIR/NIR air.arg_unused metadata for graphics buffer slots. Unused declared buffer
 * arguments keep their dense compiler slot and are flagged in buffer_unused_mask; texture/sampler unused
 * metadata does not set buffer bits; missing/malformed/ambiguous usage metadata fails closed as live. */
static void test_item285_graphics_buffer_unused_metadata(void)
{
    nvmtl_air_nir_gfx_binding_map bm;
    nvmtl_air_nir_gfx_buffer_usage bu;
    char err[256] = {0};

    static const char ll_unused[] =
        "!air.vertex = !{!0}\n"
        "!0 = !{ptr @vs, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4, !5, !6, !7, !8}\n"
        "!3 = !{!\"air.position\"}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 16, !\"air.arg_name\", !\"a\"}\n"
        "!5 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 16, !\"air.arg_name\", !\"b\", !\"air.arg_unused\"}\n"
        "!6 = !{i32 2, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_type_name\", !\"texture2d<float, access::sample>\", !\"air.arg_name\", !\"t0\"}\n"
        "!7 = !{i32 3, !\"air.sampler\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_type_name\", !\"sampler\", !\"air.arg_name\", !\"s0\", !\"air.arg_unused\"}\n"
        "!8 = !{i32 4, !\"air.buffer\", !\"air.location_index\", i32 2, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"c\", !\"air.arg_unused\"}\n";
    clear_env();
    memset(&bm, 0, sizeof bm);
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_bindings(ll_unused, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                       3u, 1u, 0u, &bm, err, sizeof err), 1);
    CHECK_EQ_U32(bm.n_buffers, 3u);
    CHECK_EQ_U32(bm.buffer_unused_mask, 0x6u);
    CHECK_EQ_U32(bm.buffer_binding[0], 0u);
    CHECK_EQ_U32(bm.buffer_binding[1], 1u);
    CHECK_EQ_U32(bm.buffer_binding[2], 2u);
    CHECK_EQ_U32(bm.n_tex_slots, 1u);

    memset(&bu, 0, sizeof bu);
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_buffer_usage(ll_unused, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                            &bu, err, sizeof err), 1);
    CHECK_EQ_U32(bu.has_buffer_bindings, 1u);
    CHECK_EQ_U32(bu.n_buffers, 3u);
    CHECK_EQ_U32(bu.buffer_unused_mask, 0x6u);
    CHECK_EQ_U32(bu.buffer_binding[2], 2u);

    static const char ll_live[] =
        "!air.vertex = !{!0}\n"
        "!0 = !{ptr @vs, !1, !2}\n"
        "!1 = !{!3}\n"
        "!2 = !{!4, !5}\n"
        "!3 = !{!\"air.position\"}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_name\", !\"a\"}\n"
        "!5 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_name\", !\"b\"}\n";
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_bindings(ll_live, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                       2u, 0u, 0u, &bm, err, sizeof err), 1);
    CHECK_EQ_U32(bm.buffer_unused_mask, 0u);
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_buffer_usage(ll_live, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                            &bu, err, sizeof err), 1);
    CHECK_EQ_U32(bu.buffer_unused_mask, 0u);

    /* Ambiguous/malformed usage metadata fails closed as live (mask bit stays 0). */
    static const char ll_dup_unused[] =
        "!air.vertex = !{!0}\n!0 = !{ptr @vs, !1, !2}\n!1 = !{!3}\n!2 = !{!4}\n!3 = !{!\"air.position\"}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_unused\", !\"air.arg_unused\"}\n";
    static const char ll_name_value[] =
        "!air.vertex = !{!0}\n!0 = !{ptr @vs, !1, !2}\n!1 = !{!3}\n!2 = !{!4}\n!3 = !{!\"air.position\"}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_name\", !\"air.arg_unused\"}\n";
    static const char ll_bad_value[] =
        "!air.vertex = !{!0}\n!0 = !{ptr @vs, !1, !2}\n!1 = !{!3}\n!2 = !{!4}\n!3 = !{!\"air.position\"}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.arg_unused\", i32 1}\n";
    static const char ll_no_unused_buf_only[] =
        "!air.vertex = !{!0}\n!0 = !{ptr @vs, !1, !2}\n!1 = !{!3}\n!2 = !{!4, !5}\n!3 = !{!\"air.position\"}\n"
        "!4 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\"}\n"
        "!5 = !{i32 1, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.sample\", !\"air.arg_unused\"}\n";
    const char *const ambiguous[] = { ll_dup_unused, ll_name_value, ll_bad_value };
    for (size_t i = 0; i < sizeof ambiguous / sizeof ambiguous[0]; i++) {
        memset(&bm, 0, sizeof bm);
        CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_bindings(ambiguous[i], NULLARC_AIR_NIR_STAGE_VERTEX,
                                                           1u, 0u, 0u, &bm, err, sizeof err), 1);
        CHECK_EQ_U32(bm.buffer_unused_mask, 0u);
        CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_buffer_usage(ambiguous[i], NULLARC_AIR_NIR_STAGE_VERTEX,
                                                                &bu, err, sizeof err), 1);
        CHECK_EQ_U32(bu.buffer_unused_mask, 0u);
    }

    /* Unused texture/sampler metadata never sets a buffer bit. */
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_bindings(ll_no_unused_buf_only, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                       1u, 0u, 0u, &bm, err, sizeof err), 1);
    CHECK_EQ_U32(bm.buffer_unused_mask, 0u);
    CHECK_EQ_U32(bm.buffer_binding[0], 0u);

    /* Missing stage metadata: usage API fails closed (caller treats usage as unknown => all live). */
    static const char ll_missing[] = "!air.fragment = !{!0}\n!0 = !{ptr @f, !1, !2}\n";
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_buffer_usage(ll_missing, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                            &bu, err, sizeof err), 0);
    CHECK(err[0] != 0);

    /* Item 294: strict argument-list presence helper detects missing argument metadata without changing the
     * existing Item 285 buffer-usage parser contract (which still parses the stage node as zero buffers). */
    static const char ll_missing_args[] =
        "!air.vertex = !{!0}\n!0 = !{ptr @vs, !1}\n!1 = !{!2}\n!2 = !{!\"air.position\"}\n";
    CHECK_EQ_U32(nvmtl_air_nir_graphics_arg_list_present(ll_unused, NULLARC_AIR_NIR_STAGE_VERTEX), 1);
    CHECK_EQ_U32(nvmtl_air_nir_graphics_arg_list_present(ll_missing_args, NULLARC_AIR_NIR_STAGE_VERTEX), 0);
    CHECK_EQ_U32(nvmtl_air_nir_graphics_arg_list_present(ll_missing_args, NULLARC_AIR_NIR_STAGE_FRAGMENT), 0);
    CHECK_EQ_U32(nvmtl_air_nir_parse_graphics_buffer_usage(ll_missing_args, NULLARC_AIR_NIR_STAGE_VERTEX,
                                                            &bu, err, sizeof err), 1);
    CHECK_EQ_U32(bu.n_buffers, 0u);
}

static int unit_main(void)
{
    clear_env();
    test_selection_rule();
    test_default_never_dlopens();
    test_missing_dylib_fails_closed();
    test_texture_and_indirect_fall_back_before_dlopen();
    test_texture2d_array_opt_in_gate_before_dlopen();
    test_texture3d_cube_and_array_ref_gate_before_dlopen();
    test_graphics_texture3d_cube_and_array_ref_gate_before_dlopen();
    test_phase14_funcconst_argbuf_gate_before_dlopen();
    test_graphics_phase14_gate_before_dlopen();
    test_direct_user_data_pm4();
    test_overflow_arg_table_pm4();
    test_scratch_pm4();
    test_emit_full_dispatch_overflow_scratch();
    test_layout_binding_map_and_telemetry();
    test_texture_desc_table_pm4();
    test_texture_desc_table_validation();
    test_texture2d_array_layout_slot_validation();
    test_graphics_selection_and_fail_closed_defaults();
    test_g2_air_nir_selection_and_fail_closed();
    test_phase15_selection_rules();
    test_phase15_fc_metal_marshaling();
    test_phase15_opt_in_unblocks_and_unsupported_stays_closed();
    test_phase15_tex3d_cube_layout_slot_validation();
    test_wave10_gfx_layout_contract();
    test_wave10_fc_encode();
    test_wave10_cache_key_separation();
    test_phase18_selection_rules();
    test_phase18_compute_depth2d_kind_validation();
    test_phase18_graphics_binding_map_tex_kinds_and_sysvals();
    test_phase18_graphics_texture_guard_relaxation();
    test_phase18_base_instance_layout_contract();
    test_wave18a_fc_gate_audit();
    test_wave18b_fc_gate_and_type_guard();
    test_wave18b_fc_cache_key_distinctness();
    test_wave18c_live_texture_arg_scan();
    test_wave18c_spi_baryc_whitelist();
    test_wave18c_fc_type_matrix_digest();
    test_item285_graphics_buffer_unused_metadata();
    clear_env();
    if (g_failures) {
        fprintf(stderr, "test_air_nir_loader: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_air_nir_loader: PASS (%d checks, no dlopen on default path, fail-closed refusals, "
           "direct/overflow/scratch PM4)\n", g_checks);
    return 0;
}

/* ---- --compile mode: real dylib end-to-end --------------------------------------------------------------------- */

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)n + 1u);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    buf[n] = 0;
    fclose(f);
    return buf;
}

static const char *layout_name(uint32_t abi)
{
    return abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE ? "arg-table" : "direct";
}

/* Convert a float to IEEE binary16 (round-to-nearest, ties up) for --fc-metal Half test encodings. */
static uint16_t fc_test_f32_to_f16(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4u);
    const uint32_t sign = (u >> 16) & 0x8000u;
    const uint32_t exp_raw = (u >> 23) & 0xFFu;
    uint32_t mant = u & 0x7FFFFFu;
    if (exp_raw == 0xFFu)
        return (uint16_t)(sign | (mant ? 0x7E00u : 0x7C00u));
    const int exp = (int)exp_raw - 127 + 15;
    if (exp <= 0) {
        if (exp < -10)
            return (uint16_t)sign;
        mant |= 0x800000u;
        const uint32_t shift = (uint32_t)(14 - exp);
        uint32_t half = mant >> shift;
        if ((mant >> (shift - 1u)) & 1u)
            half++;
        return (uint16_t)(sign | half);
    }
    if (exp >= 31)
        return (uint16_t)(sign | 0x7C00u);
    uint32_t half = ((uint32_t)exp << 10) | (mant >> 13);
    if (mant & 0x1000u)
        half++;
    return (uint16_t)(sign | half);
}

/* Fill a little-endian FC payload for an MTLDataType. Vector components are separated by '/'.
 * Unknown MTLDataType values keep the legacy 4-byte payload so the marshal layer refuses them fail-closed. */
static int fc_test_fill_metal_payload(uint32_t dt, const char *vstr, uint8_t *buf, size_t buf_cap,
                                      uint32_t *out_size, char *err, size_t err_len)
{
    enum { K_BOOL, K_S8, K_U8, K_S16, K_U16, K_S32, K_U32, K_F16, K_F32, K_S64, K_U64, K_RAW } kind = K_RAW;
    uint32_t comps = 1u, elem = 4u;
    switch (dt) {
    case 53u: case 54u: case 55u: case 56u: kind = K_BOOL; elem = 1u; comps = dt - 53u + 1u; break;
    case 45u: case 46u: case 47u: case 48u: kind = K_S8;   elem = 1u; comps = dt - 45u + 1u; break;
    case 49u: case 50u: case 51u: case 52u: kind = K_U8;   elem = 1u; comps = dt - 49u + 1u; break;
    case 37u: case 38u: case 39u: case 40u: kind = K_S16;  elem = 2u; comps = dt - 37u + 1u; break;
    case 41u: case 42u: case 43u: case 44u: kind = K_U16;  elem = 2u; comps = dt - 41u + 1u; break;
    case 29u: case 30u: case 31u: case 32u: kind = K_S32;  elem = 4u; comps = dt - 29u + 1u; break;
    case 33u: case 34u: case 35u: case 36u: kind = K_U32;  elem = 4u; comps = dt - 33u + 1u; break;
    case 16u: case 17u: case 18u: case 19u: kind = K_F16;  elem = 2u; comps = dt - 16u + 1u; break;
    case 3u:  case 4u:  case 5u:  case 6u:  kind = K_F32;  elem = 4u; comps = dt - 3u + 1u;  break;
    case 81u: kind = K_S64; elem = 8u; break;
    case 85u: kind = K_U64; elem = 8u; break;
    default: {
        uint32_t u32 = (uint32_t)strtoul(vstr, NULL, 0);
        if (buf_cap < 4u) {
            snprintf(err, err_len, "FC payload buffer too small");
            return -1;
        }
        memcpy(buf, &u32, 4u);
        *out_size = 4u;
        return 0;
    }
    }
    const uint32_t total = comps * elem;
    if (total > buf_cap) {
        snprintf(err, err_len, "FC payload buffer too small");
        return -1;
    }
    memset(buf, 0, total);
    const char *p = vstr;
    for (uint32_t c = 0; c < comps; c++) {
        while (*p == ' ')
            p++;
        const char *slash = strchr(p, '/');
        if ((c + 1u < comps) != (slash != NULL) || (c + 1u == comps && slash && slash[1] != 0)) {
            snprintf(err, err_len, "expected %u component(s) separated by '/'", comps);
            return -1;
        }
        const size_t n = slash ? (size_t)(slash - p) : strlen(p);
        char tok[96];
        if (n == 0 || n >= sizeof tok) {
            snprintf(err, err_len, "malformed --fc-metal component");
            return -1;
        }
        memcpy(tok, p, n);
        tok[n] = 0;
        uint8_t *dst = buf + c * elem;
        switch (kind) {
        case K_BOOL: dst[0] = (strcmp(tok, "true") == 0 || strtol(tok, NULL, 0) != 0) ? 1u : 0u; break;
        case K_S8: case K_U8: dst[0] = (uint8_t)strtol(tok, NULL, 0); break;
        case K_S16: case K_U16: { uint16_t u16 = (uint16_t)strtol(tok, NULL, 0); memcpy(dst, &u16, 2u); break; }
        case K_S32: case K_U32: { uint32_t u32 = (uint32_t)strtoul(tok, NULL, 0); memcpy(dst, &u32, 4u); break; }
        case K_S64: case K_U64: { uint64_t u64 = (uint64_t)strtoull(tok, NULL, 0); memcpy(dst, &u64, 8u); break; }
        case K_F16: { uint16_t h = fc_test_f32_to_f16(strtof(tok, NULL)); memcpy(dst, &h, 2u); break; }
        case K_F32: { float fv = strtof(tok, NULL); memcpy(dst, &fv, 4u); break; }
        default: break;
        }
        p = slash ? slash + 1 : p + n;
    }
    *out_size = total;
    return 0;
}

/* Parse `--fc-metal=<idx>:<mtl_dtype>:<val>[,...]` and marshal through nvmtl_air_nir_fc_marshal_metal().
 * Supported encodings: Bool 53 (+2/3/4), Char/UChar 45/49 (+2/3/4), Short/UShort 37/41 (+2/3/4),
 * Int/UInt 29/33 (+2/3/4), Half 16 (+2/3/4), Float 3 (+2/3/4), Long/ULong 81/85, vector components
 * separated by '/', or any unknown dtype to test fail-closed refusal. */
static int parse_fc_metal_arg(const char *arg, nullarc_air_nir_fc_spec_t *out_specs, uint32_t max_specs,
                              uint32_t *out_count, char *err, size_t err_len)
{
    *out_count = 0;
    if (!arg || !arg[0])
        return NVMTL_AIR_NIR_OK;
    uint32_t indices[32];
    uint32_t dtypes[32];
    uint32_t sizes[32];
    uint8_t storage[32][32];
    const uint8_t *pays[32];
    size_t n = 0;

    const char *p = arg;
    while (*p) {
        if (n >= 32u) {
            snprintf(err, err_len, "too many --fc-metal entries");
            return NVMTL_AIR_NIR_ERR_ARG;
        }
        const char *comma = strchr(p, ',');
        char seg[160];
        size_t slen = comma ? (size_t)(comma - p) : strlen(p);
        if (slen == 0 || slen >= sizeof seg) {
            snprintf(err, err_len, "malformed --fc-metal entry");
            return NVMTL_AIR_NIR_ERR_ARG;
        }
        memcpy(seg, p, slen);
        seg[slen] = 0;

        char *c1 = strchr(seg, ':');
        char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
        if (!c1 || !c2) {
            snprintf(err, err_len, "--fc-metal entry expected idx:mtl_dtype:val");
            return NVMTL_AIR_NIR_ERR_ARG;
        }
        *c1 = 0;
        *c2 = 0;
        const uint32_t idx = (uint32_t)strtoul(seg, NULL, 10);
        const uint32_t dt = (uint32_t)strtoul(c1 + 1, NULL, 10);
        const char *vstr = c2 + 1;
        uint32_t sz = 4u;
        if (fc_test_fill_metal_payload(dt, vstr, storage[n], sizeof storage[n], &sz, err, err_len) != 0)
            return NVMTL_AIR_NIR_ERR_ARG;
        indices[n] = idx;
        dtypes[n] = dt;
        sizes[n] = sz;
        pays[n] = storage[n];
        n++;
        if (!comma) break;
        p = comma + 1;
    }
    return nvmtl_air_nir_fc_marshal_metal(indices, dtypes, sizes, pays, n,
                                          out_specs, max_specs, out_count, err, err_len);
}

static int compile_main(const char *path, uint32_t tgx, uint32_t tgy, uint32_t tgz, uint32_t req_flags,
                        int dump_isa, const char *fc_spec_str, const char *fc_metal_arg)
{
    nvmtl_air_nir_telemetry t;
    nvmtl_air_nir_compiled c;
    nvmtl_air_nir_opts opts = make_opts(tgx, tgy, tgz);
    opts.flags = req_flags;
    char err[256] = {0};

    /* Do not clear the env here: the caller sets the strict opt-in and the dylib path. */
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();

    nullarc_air_nir_fc_spec_t fc_specs[32];
    uint32_t fc_spec_count = 0u;
    if (fc_metal_arg && fc_metal_arg[0]) {
        const int mrc = parse_fc_metal_arg(fc_metal_arg, fc_specs, 32u, &fc_spec_count, err, sizeof err);
        if (mrc != NVMTL_AIR_NIR_OK) {
            printf("STATUS rc=%d name=%s isa_bytes=0 diag=%s\n", mrc, nvmtl_air_nir_status_name(mrc),
                   err[0] ? err : "fc-marshal-failed");
            return 1;
        }
    }

    char *ll = read_file(path);
    if (!ll) {
        printf("STATUS rc=%d name=fixture-read-error isa_bytes=0\n", NVMTL_AIR_NIR_ERR_ARG);
        return 1;
    }
    memset(&c, 0, sizeof c);
    const int rc = (fc_spec_count > 0u || (fc_spec_str && fc_spec_str[0]))
        ? nvmtl_air_nir_compile_ex(ll, &opts, fc_spec_count ? fc_specs : NULL, fc_spec_count, fc_spec_str,
                                   &c, err, sizeof err)
        : nvmtl_air_nir_compile(ll, &opts, &c, err, sizeof err);
    free(ll);
    nvmtl_air_nir_telemetry_get(&t);
    if (rc != NVMTL_AIR_NIR_OK) {
        printf("STATUS rc=%d name=%s isa_bytes=0 diag=%s\n", rc, nvmtl_air_nir_status_name(rc),
               err[0] ? err : "none");
        printf("TELEMETRY attempts=%llu hits=%llu fallbacks=%llu dlopen_ok=%llu dlopen_failures=%llu "
               "abi_mismatches=%llu compile_failures=%llu unsupported_fallbacks=%llu "
               "cache_hits=%llu cache_misses=%llu cache_stores=%llu cache_corrupt_rejects=%llu\n",
               (unsigned long long)t.attempts, (unsigned long long)t.hits, (unsigned long long)t.fallbacks,
               (unsigned long long)t.dlopen_ok, (unsigned long long)t.dlopen_failures,
               (unsigned long long)t.abi_mismatches, (unsigned long long)t.compile_failures,
               (unsigned long long)t.unsupported_fallbacks,
               (unsigned long long)t.cache_hits, (unsigned long long)t.cache_misses,
               (unsigned long long)t.cache_stores, (unsigned long long)t.cache_corrupt_rejects);
        nvmtl_air_nir_compiled_free(&c);
        return 1;
    }

    nvmtl_air_nir_bindings b;
    fill_bindings_common(&b, &c);
    b.grid[0] = 3; b.grid[1] = 2; b.grid[2] = 1;

    /* Overflow: fill the argument-table BO and check its layout. */
    uint8_t table[NULLARC_AIR_NIR_ARG_BUFFER_MAX];
    int table_ok = 1;
    if (c.arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE) {
        memset(table, 0xCC, sizeof table);
        table_ok = nvmtl_air_nir_fill_arg_table(&c, &b, table, sizeof table, err, sizeof err) == NVMTL_AIR_NIR_OK;
    }

    nvmtl_pm4_stage1c_dispatch d;
    char perr[256] = {0};
    const nvmtl_pm4_status pst = nvmtl_air_nir_prepare_dispatch(&c, &b, &d, perr, sizeof perr);
    int layout_ok = (pst == NVMTL_PM4_OK) && table_ok;
    if (layout_ok) {
        if (c.arg_abi == NULLARC_AIR_NIR_LAYOUT_ARG_TABLE) {
            const uint32_t want_ud = c.has_textures ? 4u : 2u;
            layout_ok = d.n_user_data == want_ud &&
                        d.user_data[0] == (uint32_t)(b.arg_table_va & 0xFFFFFFFFu) &&
                        d.user_data[1] == (uint32_t)(b.arg_table_va >> 32);
            if (layout_ok && c.has_textures) {
                layout_ok = d.user_data[2] == (uint32_t)(b.desc_table_va & 0xFFFFFFFFu) &&
                            d.user_data[3] == (uint32_t)(b.desc_table_va >> 32);
            }
        } else {
            layout_ok = d.n_user_data == c.user_sgpr_count;
        }
        if (c.scratch_bytes_per_wave) {
            layout_ok = layout_ok && d.scratch_bytes_per_wave == c.scratch_bytes_per_wave &&
                        d.scratch_va == b.scratch_va && d.scratch_size == b.scratch_size;
        }
    }

    uint32_t ib[512];
    size_t ib_dwords = 0;
    char ierr[256] = {0};
    const nvmtl_pm4_status ist = layout_ok
        ? nvmtl_native_air_emit_ib(&c, &b, ib, 512, &ib_dwords, ierr, sizeof ierr)
        : NVMTL_PM4_ERR_STATE;

    /* Verify the emitted IB actually carries the layout the compiled metadata selected. */
    int ib_checks_ok = (ist == NVMTL_PM4_OK && ib_dwords > 0);
    if (ib_checks_ok) {
        if (c.arg_abi == NULLARC_AIR_NIR_LAYOUT_DIRECT) {
            for (uint32_t i = 0; i < c.n_arg_slots; i++) {
                const nullarc_air_nir_arg_slot *s = &c.arg_slots[i];
                uint32_t v = 0;
                if (s->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
                    const uint64_t va = b.buffer_va[s->index];
                    if (!find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + s->offset, &v) ||
                        v != (uint32_t)(va & 0xFFFFFFFFu)) ib_checks_ok = 0;
                    if (!find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + s->offset + 1u, &v) ||
                        v != (uint32_t)(va >> 32)) ib_checks_ok = 0;
                } else if (s->kind == NULLARC_AIR_NIR_SLOT_DESC_TABLE) {
                    const uint64_t va = b.desc_table_va;
                    if (!find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + s->offset, &v) ||
                        v != (uint32_t)(va & 0xFFFFFFFFu)) ib_checks_ok = 0;
                    if (!find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + s->offset + 1u, &v) ||
                        v != (uint32_t)(va >> 32)) ib_checks_ok = 0;
                } else {
                    if (!find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + s->offset, &v) ||
                        v != b.scalar[s->index]) ib_checks_ok = 0;
                }
            }
        } else {
            uint32_t lo = 0, hi = 0;
            if (!find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 0u, &lo) ||
                !find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 1u, &hi) ||
                lo != (uint32_t)(b.arg_table_va & 0xFFFFFFFFu) ||
                hi != (uint32_t)(b.arg_table_va >> 32)) ib_checks_ok = 0;
            if (c.has_textures) {
                uint32_t dlo = 0, dhi = 0;
                if (!find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 2u, &dlo) ||
                    !find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_USER_DATA_0 + 3u, &dhi) ||
                    dlo != (uint32_t)(b.desc_table_va & 0xFFFFFFFFu) ||
                    dhi != (uint32_t)(b.desc_table_va >> 32)) ib_checks_ok = 0;
            }
        }
        if (c.scratch_bytes_per_wave) {
            uint32_t lo = 0, hi = 0, tmpring = 0;
            if (!find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_LO, &lo) ||
                !find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_DISPATCH_SCRATCH_BASE_HI, &hi) ||
                !find_set_sh_reg(ib, ib_dwords, NVMTL_SH_COMPUTE_TMPRING_SIZE, &tmpring) ||
                lo != (uint32_t)(b.scratch_va >> 8) || hi != (uint32_t)(b.scratch_va >> 40) ||
                tmpring == 0) ib_checks_ok = 0;
        }
    }

    char bindings[512];
    size_t blen = 0;
    bindings[0] = 0;
    for (uint32_t i = 0; i < c.n_buffers && blen + 16 < sizeof bindings; i++)
        blen += (size_t)snprintf(bindings + blen, sizeof bindings - blen, "%s%u", i ? "," : "",
                                 c.buffer_binding[i]);
    if (blen + 16 < sizeof bindings)
        blen += (size_t)snprintf(bindings + blen, sizeof bindings - blen, ";");
    for (uint32_t i = 0; i < c.n_scalars && blen + 16 < sizeof bindings; i++)
        blen += (size_t)snprintf(bindings + blen, sizeof bindings - blen, "%s%u", i ? "," : "",
                                 c.scalar_binding[i]);

    printf("STATUS rc=%d name=%s isa_bytes=%zu instructions=%u vgprs=%u sgprs=%u lds=%u "
           "rsrc1=0x%08X rsrc2=0x%08X rsrc3=0x%08X user_sgpr=%u scratch=%u layout=%s "
           "n_buffers=%u n_scalars=%u n_slots=%u arg_buffer_bytes=%u layout_valid=%u "
           "has_textures=%u n_textures=%u n_samplers=%u desc_sgpr=0x%X desc_bytes=%u "
           "has_argbuf=%u argbuf_mask=0x%X has_tex3d_or_cube=%u bindings=%s "
           "layout_ok=%d pm4_rc=%d ib_dwords=%zu ib_checks_ok=%d diag=%s\n",
           rc, nvmtl_air_nir_status_name(rc), c.isa_bytes, c.instructions, c.vgprs, c.sgprs, c.lds_bytes,
           c.rsrc1, c.rsrc2, c.rsrc3, c.user_sgpr_count, c.scratch_bytes_per_wave, layout_name(c.arg_abi),
           c.n_buffers, c.n_scalars, c.n_arg_slots, c.arg_buffer_bytes, c.layout_valid,
           c.has_textures, c.n_textures, c.n_samplers, c.desc_table_sgpr_offset, c.desc_table_bytes,
           c.has_argbuf, c.argbuf_mask, c.has_tex3d_or_cube, bindings,
           layout_ok, (int)ist, ib_dwords,
           ib_checks_ok, ierr[0] ? ierr : (perr[0] ? perr : "none"));
    printf("TELEMETRY attempts=%llu hits=%llu fallbacks=%llu dlopen_ok=%llu dlopen_failures=%llu "
           "abi_mismatches=%llu compile_failures=%llu unsupported_fallbacks=%llu "
           "cache_hits=%llu cache_misses=%llu cache_stores=%llu cache_corrupt_rejects=%llu\n",
           (unsigned long long)t.attempts, (unsigned long long)t.hits, (unsigned long long)t.fallbacks,
           (unsigned long long)t.dlopen_ok, (unsigned long long)t.dlopen_failures,
           (unsigned long long)t.abi_mismatches, (unsigned long long)t.compile_failures,
           (unsigned long long)t.unsupported_fallbacks,
           (unsigned long long)t.cache_hits, (unsigned long long)t.cache_misses,
           (unsigned long long)t.cache_stores, (unsigned long long)t.cache_corrupt_rejects);
    if (dump_isa && c.isa && c.isa_bytes > 0) {
        const uint32_t *code = (const uint32_t *)(const void *)c.isa;
        const size_t n = c.isa_bytes / 4u;
        printf("COMPUTE_ISA");
        for (size_t i = 0; i < n; i++)
            printf(" 0x%08X", code[i]);
        printf("\n");
    }

    nvmtl_air_nir_compiled_free(&c);
    return (rc == 0 && layout_ok && ib_checks_ok && ib_dwords > 0) ? 0 : 1;
}

static int compile_graphics_main(const char *path, const char *stage_str, uint32_t flags, int dump_isa,
                                 const char *fc_spec_str, const char *fc_metal_arg, int g2_mode)
{
    nvmtl_air_nir_telemetry t;
    nullarc_air_nir_graphics_result_t r;
    nvmtl_air_nir_graphics_opts gopts;
    memset(&gopts, 0, sizeof gopts);
    if (strcmp(stage_str, "vertex") == 0)
        gopts.stage = NULLARC_AIR_NIR_STAGE_VERTEX;
    else if (strcmp(stage_str, "fragment") == 0)
        gopts.stage = NULLARC_AIR_NIR_STAGE_FRAGMENT;
    else if (strcmp(stage_str, "compute") == 0)
        gopts.stage = NULLARC_AIR_NIR_STAGE_COMPUTE;
    else
        gopts.stage = (uint32_t)strtoul(stage_str, NULL, 10);
    gopts.wave_size = 32u;
    gopts.flags = flags;

    char err[256] = {0};
    nvmtl_air_nir_loader_reset();
    nvmtl_air_nir_telemetry_reset();

    nullarc_air_nir_fc_spec_t fc_specs[32];
    uint32_t fc_spec_count = 0u;
    if (fc_metal_arg && fc_metal_arg[0]) {
        const int mrc = parse_fc_metal_arg(fc_metal_arg, fc_specs, 32u, &fc_spec_count, err, sizeof err);
        if (mrc != NVMTL_AIR_NIR_OK) {
            printf("GFX_STATUS rc=%d reason=%u reason_name=unsupported_feature isa_bytes=0 diag=%s\n",
                   mrc, (unsigned)NULLARC_AIR_NIR_GFX_REASON_UNSUPPORTED_FEATURE,
                   err[0] ? err : "fc-marshal-failed");
            return 1;
        }
    }

    char *ll = read_file(path);
    if (!ll) {
        printf("GFX_STATUS rc=%d reason=%u reason_name=fixture-read-error isa_bytes=0\n",
               NVMTL_AIR_NIR_ERR_ARG, (unsigned)NULLARC_AIR_NIR_GFX_REASON_INVALID_ARG);
        return 1;
    }

    const int has_fc = (fc_spec_count > 0u || (fc_spec_str && fc_spec_str[0]));
    const int rc = g2_mode
        ? (has_fc ? nvmtl_air_nir_compile_graphics_g2_ex(ll, &gopts, fc_spec_count ? fc_specs : NULL,
                                                         fc_spec_count, fc_spec_str, &r, err, sizeof err)
                  : nvmtl_air_nir_compile_graphics_g2(ll, &gopts, &r, err, sizeof err))
        : (has_fc ? nvmtl_air_nir_compile_graphics_ex(ll, &gopts, fc_spec_count ? fc_specs : NULL,
                                                       fc_spec_count, fc_spec_str, &r, err, sizeof err)
                  : nvmtl_air_nir_compile_graphics(ll, &gopts, &r, err, sizeof err));
    free(ll);
    nvmtl_air_nir_telemetry_get(&t);

    if (rc != NVMTL_AIR_NIR_OK) {
        printf("GFX_STATUS rc=%d name=%s reason=%u reason_name=%s isa_bytes=0 diag=%s\n",
               rc, nvmtl_air_nir_status_name(rc), r.reason,
               nvmtl_air_nir_graphics_reason_name(r.reason),
               err[0] ? err : (r.diagnostic[0] ? r.diagnostic : "none"));
        printf("GFX_TELEMETRY graphics_attempts=%llu graphics_hits=%llu "
               "graphics_unsupported_fallbacks=%llu graphics_compile_failures=%llu "
               "graphics_abi_unavailable=%llu dlopen_ok=%llu dlopen_failures=%llu "
               "cache_hits=%llu cache_misses=%llu cache_stores=%llu cache_corrupt_rejects=%llu\n",
               (unsigned long long)t.graphics_attempts, (unsigned long long)t.graphics_hits,
               (unsigned long long)t.graphics_unsupported_fallbacks,
               (unsigned long long)t.graphics_compile_failures,
               (unsigned long long)t.graphics_abi_unavailable,
               (unsigned long long)t.dlopen_ok, (unsigned long long)t.dlopen_failures,
               (unsigned long long)t.cache_hits, (unsigned long long)t.cache_misses,
               (unsigned long long)t.cache_stores, (unsigned long long)t.cache_corrupt_rejects);
        nvmtl_air_nir_graphics_result_free(&r);
        return 1;
    }

    printf("GFX_STATUS rc=%d abi_version=%u stage=%u reason=%u reason_name=%s "
           "isa_bytes=%zu instructions=%u vgprs=%u sgprs=%u lds=%u wave_size=%u exec_size=%u "
           "scratch=%u rsrc1=0x%08X rsrc2=0x%08X rsrc3=0x%08X rsrc4=0x%08X "
           "user_sgprs=%u desc_sgpr=0x%X attr_ring_sgpr=0x%X arg_abi=%u arg_buffer_bytes=%u "
           "n_buffers=%u n_scalars=%u n_slots=%u num_inputs=%u num_outputs=%u "
           "has_discard=%u has_textures=%u n_textures=%u n_samplers=%u "
           "vs_out_cfg=0x%08X pos_fmt=0x%08X pa_cl_vs_out=0x%08X vs_params=%u vs_attr_ring=%u "
           "ps_in_ena=0x%08X ps_in_addr=0x%08X ps_in_ctrl=0x%08X col_fmt=0x%08X "
           "cb_mask=0x%08X baryc=0x%08X db_ctrl=0x%08X ps_cntl_count=%u ps_cntl0=0x%08X\n",
           rc, r.abi_version, r.stage, r.reason, nvmtl_air_nir_graphics_reason_name(r.reason),
           r.isa_bytes, r.instructions, r.vgprs, r.sgprs, r.lds_bytes, r.wave_size, r.exec_size,
           r.scratch_bytes_per_wave, r.rsrc1, r.rsrc2, r.rsrc3, r.rsrc4,
           r.user_sgprs, r.desc_table_sgpr_offset, r.attr_ring_sgpr_offset, r.arg_abi, r.arg_buffer_bytes,
           r.n_buffers, r.n_scalars, r.n_arg_slots, r.num_inputs, r.num_outputs,
           r.has_discard, r.has_textures, r.n_textures, r.n_samplers,
           r.spi_vs_out_config, r.spi_shader_pos_format, r.pa_cl_vs_out_cntl,
           r.vs_param_exports, r.vs_has_attr_ring,
           r.spi_ps_input_ena, r.spi_ps_input_addr, r.spi_ps_in_control, r.spi_shader_col_format,
           r.cb_shader_mask, r.spi_baryc_cntl, r.db_shader_control, r.spi_ps_input_cntl_count,
           r.spi_ps_input_cntl_count ? r.spi_ps_input_cntl[0] : 0u);
    printf("GFX_TELEMETRY graphics_attempts=%llu graphics_hits=%llu "
           "graphics_unsupported_fallbacks=%llu graphics_compile_failures=%llu "
           "graphics_abi_unavailable=%llu dlopen_ok=%llu dlopen_failures=%llu "
           "cache_hits=%llu cache_misses=%llu cache_stores=%llu cache_corrupt_rejects=%llu\n",
           (unsigned long long)t.graphics_attempts, (unsigned long long)t.graphics_hits,
           (unsigned long long)t.graphics_unsupported_fallbacks,
           (unsigned long long)t.graphics_compile_failures,
           (unsigned long long)t.graphics_abi_unavailable,
           (unsigned long long)t.dlopen_ok, (unsigned long long)t.dlopen_failures,
           (unsigned long long)t.cache_hits, (unsigned long long)t.cache_misses,
           (unsigned long long)t.cache_stores, (unsigned long long)t.cache_corrupt_rejects);

    if (dump_isa && r.isa && r.isa_bytes > 0) {
        const uint32_t *code = (const uint32_t *)(const void *)r.isa;
        const size_t n = r.isa_bytes / 4u;
        printf("GFX_ISA");
        for (size_t i = 0; i < n; i++)
            printf(" 0x%08X", code[i]);
        printf("\n");
    }

    nvmtl_air_nir_graphics_result_free(&r);
    return 0;
}

/* ---- --direct-dylib mode: call the exported dylib ABI directly, bypassing the loader's runtime gates --------
 *
 * Phase 13 evidence that texture3d / texturecube / array_ref modules compile cleanly in the dylib itself while
 * nvmtl_air_nir_compile() / nvmtl_air_nir_compile_graphics() still refuse them fail-closed before dlopen.
 * Runs in the ASan/UBSan-instrumented test binary; the dylib path comes from NVMTL_AIR_NIR_DYLIB. */
static int direct_dylib_main(const char *path, const char *stage_str, uint32_t flags, int dump_isa)
{
    char *ll = read_file(path);
    if (!ll) {
        printf("DIRECT_STATUS rc=-1 isa_bytes=0 diag=fixture-read-error\n");
        return 1;
    }
    const char *dpath = getenv("NVMTL_AIR_NIR_DYLIB");
    if (!dpath || !dpath[0]) {
        free(ll);
        printf("DIRECT_STATUS rc=-1 isa_bytes=0 diag=missing-NVMTL_AIR_NIR_DYLIB\n");
        return 1;
    }
    void *h = dlopen(dpath, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        printf("DIRECT_STATUS rc=-1 isa_bytes=0 diag=dlopen-failed:%s\n", dlerror());
        free(ll);
        return 1;
    }
    int rc = -1;
    if (strcmp(stage_str, "compute") == 0) {
        int (*compile)(const char *, const nullarc_air_nir_opts *, nullarc_air_nir_result *) = NULL;
        void (*result_free)(nullarc_air_nir_result *) = NULL;
        void *s0 = dlsym(h, "nullarc_air_nir_compile");
        void *s1 = dlsym(h, "nullarc_air_nir_result_free");
        if (s0) memcpy(&compile, &s0, sizeof compile);
        if (s1) memcpy(&result_free, &s1, sizeof result_free);
        if (!compile || !result_free) {
            printf("DIRECT_STATUS rc=-1 isa_bytes=0 diag=missing-symbol\n");
        } else {
            nullarc_air_nir_opts opts;
            memset(&opts, 0, sizeof opts);
            opts.struct_size = (uint32_t)sizeof opts;
            opts.stage = 1u;
            opts.wave_size = 32u;
            opts.tg[0] = 16u;
            opts.tg[1] = 16u;
            opts.tg[2] = 1u;
            opts.flags = (flags & 1u) ? NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES : 0u;
            nullarc_air_nir_result res;
            memset(&res, 0, sizeof res);
            rc = compile(ll, &opts, &res);
            printf("DIRECT_STATUS rc=%d isa_bytes=%zu instructions=%u vgprs=%u sgprs=%u lds=%u "
                   "scratch=%u user_sgpr=%u n_buffers=%u n_scalars=%u diag=%s\n",
                   rc, res.isa_bytes, res.instructions, res.vgprs, res.sgprs, res.lds_bytes,
                   res.scratch_bytes_per_wave, res.user_sgpr_count, res.n_buffers, res.n_scalars,
                   res.diagnostic[0] ? res.diagnostic : "none");
            if (dump_isa && rc == NULLARC_AIR_NIR_OK && res.isa && res.isa_bytes > 0) {
                const uint32_t *code = (const uint32_t *)(const void *)res.isa;
                printf("DIRECT_ISA");
                for (size_t i = 0; i < res.isa_bytes / 4u; i++)
                    printf(" 0x%08X", code[i]);
                printf("\n");
            }
            result_free(&res);
        }
    } else if (strcmp(stage_str, "vertex") == 0 || strcmp(stage_str, "fragment") == 0) {
        int (*gfx_compile)(const char *, const nullarc_air_nir_graphics_opts_t *,
                           nullarc_air_nir_graphics_result_t *) = NULL;
        void (*gfx_free)(nullarc_air_nir_graphics_result_t *) = NULL;
        void *s0 = dlsym(h, "nullarc_air_nir_compile_graphics");
        void *s1 = dlsym(h, "nullarc_air_nir_free_graphics_result");
        if (s0) memcpy(&gfx_compile, &s0, sizeof gfx_compile);
        if (s1) memcpy(&gfx_free, &s1, sizeof gfx_free);
        if (!gfx_compile || !gfx_free) {
            printf("DIRECT_STATUS rc=-1 isa_bytes=0 diag=missing-symbol\n");
        } else {
            nullarc_air_nir_graphics_opts_t opts;
            memset(&opts, 0, sizeof opts);
            opts.struct_size = (uint32_t)sizeof opts;
            opts.stage = strcmp(stage_str, "vertex") == 0 ? NULLARC_AIR_NIR_STAGE_VERTEX
                                                           : NULLARC_AIR_NIR_STAGE_FRAGMENT;
            opts.wave_size = 32u;
            opts.flags = (flags & 1u) ? NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES : 0u;
            nullarc_air_nir_graphics_result_t res;
            memset(&res, 0, sizeof res);
            rc = gfx_compile(ll, &opts, &res);
            printf("DIRECT_STATUS rc=%d reason=%u isa_bytes=%zu instructions=%u vgprs=%u sgprs=%u "
                   "has_textures=%u n_textures=%u n_samplers=%u num_inputs=%u num_outputs=%u diag=%s\n",
                   rc, (unsigned)res.reason, res.isa_bytes, res.instructions, res.vgprs, res.sgprs,
                   res.has_textures, res.n_textures, res.n_samplers, res.num_inputs, res.num_outputs,
                   res.diagnostic[0] ? res.diagnostic : "none");
            if (dump_isa && rc == NULLARC_AIR_NIR_OK && res.isa && res.isa_bytes > 0) {
                const uint32_t *code = (const uint32_t *)(const void *)res.isa;
                printf("DIRECT_ISA");
                for (size_t i = 0; i < res.isa_bytes / 4u; i++)
                    printf(" 0x%08X", code[i]);
                printf("\n");
            }
            gfx_free(&res);
        }
    } else {
        printf("DIRECT_STATUS rc=-1 isa_bytes=0 diag=unknown-stage\n");
    }
    free(ll);
    dlclose(h);
    return rc == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "--compile") == 0) {
        if (argc < 6) {
            fprintf(stderr, "usage: %s --compile <fixture.ll> <tgx> <tgy> <tgz> [--tex-flag] [--dump-isa] [--fc-spec=S] [--fc-metal=M]\n", argv[0]);
            return 2;
        }
        uint32_t req_flags = 0u;
        int dump_isa = 0;
        const char *fc_spec_str = NULL;
        const char *fc_metal = NULL;
        for (int i = 6; i < argc; i++) {
            if (strcmp(argv[i], "--tex-flag") == 0)
                req_flags |= NVMTL_AIR_NIR_FLAG_TEXTURE;
            else if (strcmp(argv[i], "--dump-isa") == 0)
                dump_isa = 1;
            else if (strncmp(argv[i], "--fc-spec=", 10) == 0)
                fc_spec_str = argv[i] + 10;
            else if (strncmp(argv[i], "--fc-metal=", 11) == 0)
                fc_metal = argv[i] + 11;
            else {
                fprintf(stderr, "unknown flag: %s\n", argv[i]);
                return 2;
            }
        }
        return compile_main(argv[2], (uint32_t)strtoul(argv[3], NULL, 10),
                            (uint32_t)strtoul(argv[4], NULL, 10), (uint32_t)strtoul(argv[5], NULL, 10),
                            req_flags, dump_isa, fc_spec_str, fc_metal);
    }
    if (argc >= 2 && strcmp(argv[1], "--compile-graphics") == 0) {
        if (argc < 4) {
            fprintf(stderr, "usage: %s --compile-graphics <fixture.ll> <vertex|fragment> [--allow-textures] [--dump-isa] [--fc-spec=S] [--fc-metal=M]\n",
                    argv[0]);
            return 2;
        }
        uint32_t flags = 0u;
        int dump_isa = 0;
        int g2_mode = 0;
        const char *fc_spec_str = NULL;
        const char *fc_metal = NULL;
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--allow-textures") == 0)
                flags |= NULLARC_AIR_NIR_GFX_FLAG_ALLOW_TEXTURES;
            else if (strcmp(argv[i], "--dump-isa") == 0)
                dump_isa = 1;
            else if (strcmp(argv[i], "--g2") == 0)
                g2_mode = 1;
            else if (strncmp(argv[i], "--fc-spec=", 10) == 0)
                fc_spec_str = argv[i] + 10;
            else if (strncmp(argv[i], "--fc-metal=", 11) == 0)
                fc_metal = argv[i] + 11;
            else {
                fprintf(stderr, "unknown flag: %s\n", argv[i]);
                return 2;
            }
        }
        return compile_graphics_main(argv[2], argv[3], flags, dump_isa, fc_spec_str, fc_metal, g2_mode);
    }
    if (argc >= 4 && strcmp(argv[1], "--direct-dylib") == 0) {
        uint32_t flags = 0u;
        int dump_isa = 0;
        for (int i = 4; i < argc; i++) {
            if (strcmp(argv[i], "--allow-textures") == 0)
                flags |= 1u;
            else if (strcmp(argv[i], "--dump-isa") == 0)
                dump_isa = 1;
            else {
                fprintf(stderr, "unknown flag: %s\n", argv[i]);
                return 2;
            }
        }
        return direct_dylib_main(argv[2], argv[3], flags, dump_isa);
    }
    return unit_main();
}
