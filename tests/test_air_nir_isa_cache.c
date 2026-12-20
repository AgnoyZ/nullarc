/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * tests/test_air_nir_isa_cache.c - Stage 3 Phase 16 offline unit suite for the AIR->NIR disk ISA cache glue.
 *
 * Covers: full-identity key derivation (AIR bytes, entry name, stage/ABI, Wave32, Phase 15/16 option flags, FC
 * specialization values, compute workgroup size, dylib fingerprint), cold miss -> atomic store -> warm hit
 * byte-for-byte ISA + metadata parity for compute/VS/PS/FC-distinct keys, corrupt/truncated/stale-ABI rejection
 * with clean recompile+overwrite, the NVMTL_AIR_NIR_CACHE=0 kill-switch, multi-thread concurrent hit/store safety
 * and the bounded quota. Pure CPU, ASan/UBSan; no device, no Metal, no Vulkan, no dylib, no Mesa.
 */
#include "nvmtl_air_nir_isa_cache.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                                                     \
    do {                                                                                                \
        g_checks++;                                                                                     \
        if (!(cond)) {                                                                                  \
            g_failures++;                                                                               \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
        }                                                                                               \
    } while (0)

#define CHECK_EQ_U64(a, b)                                                                              \
    do {                                                                                                \
        const unsigned long long _a = (unsigned long long)(a);                                          \
        const unsigned long long _b = (unsigned long long)(b);                                          \
        g_checks++;                                                                                     \
        if (_a != _b) {                                                                                 \
            g_failures++;                                                                               \
            fprintf(stderr, "FAIL %s:%d: %s=%llu != %s=%llu\n", __FILE__, __LINE__, #a, _a, #b, _b);    \
        }                                                                                               \
    } while (0)

static const char *CS_LL =
    "; ModuleID = 'phase16_cs'\n"
    "target triple = \"air64-apple-macosx15.0.0\"\n"
    "define void @kernel_a(ptr addrspace(2) %params) {\n"
    "entry:\n  ret void\n}\n"
    "!air.kernel = !{!0}\n"
    "!0 = !{ptr @kernel_a, !1, !2}\n"
    "!1 = !{}\n!2 = !{}\n";

static const char *VS_LL =
    "; ModuleID = 'phase16_vs'\n"
    "target triple = \"air64-apple-macosx15.0.0\"\n"
    "define void @vs_main(ptr addrspace(2) %params) {\n"
    "entry:\n  ret void\n}\n"
    "!air.vertex = !{!0}\n"
    "!0 = !{ptr @vs_main, !1}\n"
    "!1 = !{}\n";

static const char *PS_LL =
    "; ModuleID = 'phase16_ps'\n"
    "target triple = \"air64-apple-macosx15.0.0\"\n"
    "define void @ps_main(ptr addrspace(2) %params) {\n"
    "entry:\n  ret void\n}\n"
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @ps_main, !1}\n"
    "!1 = !{}\n";

static int fill_isa(uint8_t **out, size_t *out_bytes)
{
    uint8_t *isa = calloc(1, 64);
    if (!isa)
        return -1;
    ((uint32_t *)(void *)isa)[15] = NVMTL_GFX11_S_ENDPGM;
    *out = isa;
    *out_bytes = 64;
    return 0;
}

static void fill_compute(nvmtl_air_nir_compiled *c, int variant)
{
    memset(c, 0, sizeof *c);
    (void)fill_isa(&c->isa, &c->isa_bytes);
    c->instructions = 6u + (uint32_t)variant;
    c->vgprs = 32u + (uint32_t)variant;
    c->sgprs = 108u;
    c->lds_bytes = 0u;
    c->rsrc1 = 0x1234u + (uint32_t)variant;
    c->rsrc2 = 0x0056u;
    c->rsrc3 = 0x0002u;
    c->wave_size = 32u;
    c->exec_size = 64u;
    c->scratch_bytes_per_wave = 0u;
    c->user_sgpr_count = 2u;
    c->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    c->arg_buffer_bytes = 0u;
    c->n_buffers = 1u;
    c->n_scalars = 0u;
    c->n_arg_slots = 1u;
    c->arg_slots[0].kind = NULLARC_AIR_NIR_SLOT_BUFFER;
    c->arg_slots[0].index = 0u;
    c->arg_slots[0].offset = 0u;
    c->arg_slots[0].size = 2u;
    c->layout_valid = 1u;
    c->buffer_binding[0] = 0u;
    c->buffer_type_size[0] = 16u;
    c->buffer_type_align[0] = 4u;
    c->has_textures = 0u;
    c->tg[0] = 16u;
    c->tg[1] = 16u;
    c->tg[2] = 1u;
}

static void test_compiled_free(nvmtl_air_nir_compiled *c)
{
    if (!c)
        return;
    free(c->isa);
    memset(c, 0, sizeof *c);
}

static void test_gfx_free(nullarc_air_nir_graphics_result_t *r)
{
    if (!r)
        return;
    free(r->isa);
    memset(r, 0, sizeof *r);
}

static void fill_graphics(nullarc_air_nir_graphics_result_t *r, uint32_t stage, int variant)
{
    memset(r, 0, sizeof *r);
    r->struct_size = (uint32_t)sizeof *r;
    r->abi_version = NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION;
    r->stage = stage;
    r->reason = NULLARC_AIR_NIR_GFX_REASON_OK;
    (void)fill_isa(&r->isa, &r->isa_bytes);
    r->instructions = 10u + (uint32_t)variant;
    r->vgprs = 24u + (uint32_t)variant;
    r->sgprs = 104u;
    r->lds_bytes = 0u;
    r->wave_size = 32u;
    r->exec_size = 128u;
    r->scratch_bytes_per_wave = 0u;
    r->rsrc1 = 0x00A0u + (uint32_t)variant;
    r->rsrc2 = 0x0102u;
    r->rsrc3 = 0x0003u;
    r->rsrc4 = 0x0004u;
    r->num_inputs = 2u;
    r->num_outputs = 1u;
    r->has_discard = (stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) ? 1u : 0u;
    r->has_textures = 0u;
    r->spi_vs_out_config = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? 0x00000001u : 0u;
    r->spi_shader_pos_format = 0x00000004u;
    r->pa_cl_vs_out_cntl = 0x00000011u;
    r->user_sgprs = 2u;
    r->desc_table_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    r->attr_ring_sgpr_offset = NULLARC_AIR_NIR_GFX_SGPR_NONE;
    r->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    r->arg_buffer_bytes = 0u;
    r->n_buffers = 1u;
    r->n_scalars = 0u;
    r->n_arg_slots = 1u;
    r->arg_slots[0].kind = NULLARC_AIR_NIR_SLOT_BUFFER;
    r->arg_slots[0].index = 0u;
    r->arg_slots[0].offset = 0u;
    r->arg_slots[0].size = 2u;
    if (stage == NULLARC_AIR_NIR_STAGE_FRAGMENT) {
        r->spi_ps_input_ena = 0x00000001u;
        r->spi_ps_input_addr = 0x00000001u;
        r->spi_ps_in_control = 0x00000002u;
        r->spi_shader_col_format = 0x00000040u;
        r->cb_shader_mask = 0x0000000Fu;
        r->spi_baryc_cntl = 0x00000000u;
        r->db_shader_control = 0x00000001u;
        r->spi_ps_input_cntl_count = 1u;
        r->spi_ps_input_cntl[0] = 0x00000000u;
    }
}

static int build_meta(nvmtl_isa_entry_meta_t *m, const char *ll, uint32_t abi, uint32_t stage,
                      uint32_t request_flags, uint32_t ext_flags, uint32_t allow_tex, uint32_t tg0,
                      uint32_t tg1, uint32_t tg2, const nullarc_air_nir_fc_spec_t *specs,
                      uint32_t spec_count, const char *spec_str, uint8_t fp_seed)
{
    uint8_t fp[32];
    memset(fp, fp_seed, sizeof fp);
    nvmtl_air_nir_cache_id_t id;
    memset(&id, 0, sizeof id);
    id.ll = ll;
    id.ll_len = ll ? strlen(ll) : 0u;
    id.abi_version = abi;
    id.stage = stage;
    id.wave_size = 32u;
    id.request_flags = request_flags;
    id.ext_flags = ext_flags;
    id.allow_textures = allow_tex;
    id.tg[0] = tg0;
    id.tg[1] = tg1;
    id.tg[2] = tg2;
    id.fc_specs = specs;
    id.fc_spec_count = spec_count;
    id.fc_spec_str = spec_str;
    id.dylib_fingerprint = fp;
    return nvmtl_air_nir_cache_build_meta(&id, m) == NVMTL_ISA_OK;
}

static int keys_differ(const nvmtl_isa_entry_meta_t *a, const nvmtl_isa_entry_meta_t *b)
{
    nvmtl_isa_cache_key_t ka, kb;
    if (nvmtl_isa_cache_compute_key(a, &ka) != NVMTL_ISA_OK)
        return 0;
    if (nvmtl_isa_cache_compute_key(b, &kb) != NVMTL_ISA_OK)
        return 0;
    return memcmp(ka.bytes, kb.bytes, NVMTL_ISA_SHA256_BYTES) != 0;
}

static void rm_rf(const char *dir)
{
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        char path[1200];
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            (void)unlink(path);
        }
        closedir(d);
    }
    (void)rmdir(dir);
}

static int count_entries(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d)
        return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const size_t l = strlen(e->d_name);
        if (l > 6 && strcmp(e->d_name + l - 6, ".nmisa") == 0)
            n++;
    }
    closedir(d);
    return n;
}

static int find_entry_file(const char *dir, char *out, size_t out_len)
{
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d)) != NULL) {
        const size_t l = strlen(e->d_name);
        if (l > 6 && strcmp(e->d_name + l - 6, ".nmisa") == 0) {
            snprintf(out, out_len, "%s/%s", dir, e->d_name);
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

static int read_file(const char *path, uint8_t **out, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    const long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return -1;
    }
    rewind(f);
    uint8_t *buf = malloc((size_t)sz ? (size_t)sz : 1u);
    if (!buf) {
        fclose(f);
        return -1;
    }
    if ((size_t)sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    *out = buf;
    *out_len = (size_t)sz;
    return 0;
}

static int write_file(const char *path, const uint8_t *buf, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    if (len > 0 && fwrite(buf, 1, len, f) != len) {
        fclose(f);
        return -1;
    }
    fclose(f);
    return 0;
}

static int compute_equal(const nvmtl_air_nir_compiled *a, const nvmtl_air_nir_compiled *b)
{
    if (a->isa_bytes != b->isa_bytes || !a->isa || !b->isa)
        return 0;
    if (memcmp(a->isa, b->isa, a->isa_bytes) != 0)
        return 0;
    return a->instructions == b->instructions && a->vgprs == b->vgprs && a->sgprs == b->sgprs &&
           a->lds_bytes == b->lds_bytes && a->rsrc1 == b->rsrc1 && a->rsrc2 == b->rsrc2 &&
           a->rsrc3 == b->rsrc3 && a->wave_size == b->wave_size && a->exec_size == b->exec_size &&
           a->scratch_bytes_per_wave == b->scratch_bytes_per_wave &&
           a->user_sgpr_count == b->user_sgpr_count && a->arg_abi == b->arg_abi &&
           a->arg_buffer_bytes == b->arg_buffer_bytes && a->n_buffers == b->n_buffers &&
           a->n_scalars == b->n_scalars && a->n_arg_slots == b->n_arg_slots &&
           a->layout_valid == b->layout_valid &&
           memcmp(a->arg_slots, b->arg_slots, sizeof a->arg_slots) == 0 &&
           memcmp(a->buffer_binding, b->buffer_binding, sizeof a->buffer_binding) == 0 &&
           memcmp(a->buffer_type_size, b->buffer_type_size, sizeof a->buffer_type_size) == 0 &&
           memcmp(a->buffer_type_align, b->buffer_type_align, sizeof a->buffer_type_align) == 0 &&
           memcmp(a->scalar_binding, b->scalar_binding, sizeof a->scalar_binding) == 0 &&
           memcmp(a->scalar_bytes, b->scalar_bytes, sizeof a->scalar_bytes) == 0 &&
           a->has_textures == b->has_textures && a->n_textures == b->n_textures &&
           a->n_samplers == b->n_samplers && a->desc_table_sgpr_offset == b->desc_table_sgpr_offset &&
           a->desc_table_bytes == b->desc_table_bytes && a->n_tex_slots == b->n_tex_slots &&
           a->has_argbuf == b->has_argbuf && a->argbuf_mask == b->argbuf_mask &&
           a->has_tex3d_or_cube == b->has_tex3d_or_cube && a->tg[0] == b->tg[0] &&
           a->tg[1] == b->tg[1] && a->tg[2] == b->tg[2];
}

static int graphics_equal(const nullarc_air_nir_graphics_result_t *a,
                          const nullarc_air_nir_graphics_result_t *b)
{
    if (a->isa_bytes != b->isa_bytes || !a->isa || !b->isa)
        return 0;
    if (memcmp(a->isa, b->isa, a->isa_bytes) != 0)
        return 0;
    if (a->struct_size != b->struct_size || a->abi_version != b->abi_version ||
        a->stage != b->stage || a->reason != b->reason || a->instructions != b->instructions ||
        a->vgprs != b->vgprs || a->sgprs != b->sgprs || a->lds_bytes != b->lds_bytes ||
        a->wave_size != b->wave_size || a->exec_size != b->exec_size ||
        a->scratch_bytes_per_wave != b->scratch_bytes_per_wave || a->rsrc1 != b->rsrc1 ||
        a->rsrc2 != b->rsrc2 || a->rsrc3 != b->rsrc3 || a->rsrc4 != b->rsrc4 ||
        a->num_inputs != b->num_inputs || a->num_outputs != b->num_outputs ||
        a->has_discard != b->has_discard || a->has_textures != b->has_textures ||
        a->n_textures != b->n_textures || a->n_samplers != b->n_samplers ||
        a->spi_vs_out_config != b->spi_vs_out_config ||
        a->spi_shader_pos_format != b->spi_shader_pos_format ||
        a->pa_cl_vs_out_cntl != b->pa_cl_vs_out_cntl || a->vs_param_exports != b->vs_param_exports ||
        a->vs_has_attr_ring != b->vs_has_attr_ring || a->spi_ps_input_ena != b->spi_ps_input_ena ||
        a->spi_ps_input_addr != b->spi_ps_input_addr || a->spi_ps_in_control != b->spi_ps_in_control ||
        a->spi_shader_col_format != b->spi_shader_col_format || a->cb_shader_mask != b->cb_shader_mask ||
        a->spi_baryc_cntl != b->spi_baryc_cntl || a->db_shader_control != b->db_shader_control ||
        a->spi_ps_input_cntl_count != b->spi_ps_input_cntl_count ||
        a->user_sgprs != b->user_sgprs || a->desc_table_sgpr_offset != b->desc_table_sgpr_offset ||
        a->attr_ring_sgpr_offset != b->attr_ring_sgpr_offset || a->arg_abi != b->arg_abi ||
        a->arg_buffer_bytes != b->arg_buffer_bytes || a->n_buffers != b->n_buffers ||
        a->n_scalars != b->n_scalars || a->n_arg_slots != b->n_arg_slots)
        return 0;
    return memcmp(a->spi_ps_input_cntl, b->spi_ps_input_cntl, sizeof a->spi_ps_input_cntl) == 0 &&
           memcmp(a->arg_slots, b->arg_slots, sizeof a->arg_slots) == 0;
}

static void test_selection(void)
{
    CHECK_EQ_U64(nvmtl_air_nir_cache_selected(NULL), 1u);
    CHECK_EQ_U64(nvmtl_air_nir_cache_selected(""), 1u);
    CHECK_EQ_U64(nvmtl_air_nir_cache_selected("1"), 1u);
    CHECK_EQ_U64(nvmtl_air_nir_cache_selected("0"), 0u);
    CHECK_EQ_U64(nvmtl_air_nir_cache_selected("00"), 1u);
}

static void test_key_identity(void)
{
    nvmtl_isa_entry_meta_t base, other;
    CHECK(build_meta(&base, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u, 0u, 0u, 16u, 16u,
                     1u, NULL, 0u, NULL, 0x11));
    CHECK(strcmp(base.entry_name, "kernel_a") == 0);
    nvmtl_isa_cache_key_t kbase;
    CHECK(nvmtl_isa_cache_compute_key(&base, &kbase) == NVMTL_ISA_OK);

    /* Entry name / AIR bytes. */
    const char *ll2 = "; other\n!air.kernel = !{!0}\n!0 = !{ptr @kernel_b, !1}\n!1 = !{}\n";
    CHECK(build_meta(&other, ll2, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u, 0u, 0u, 16u, 16u, 1u,
                     NULL, 0u, NULL, 0x11));
    CHECK(strcmp(other.entry_name, "kernel_b") == 0);
    CHECK(keys_differ(&base, &other));

    /* Stage / ABI. */
    CHECK(build_meta(&other, VS_LL, NVMTL_ISA_ABI_GRAPHICS_V2, NVMTL_ISA_STAGE_VS, 0u, 0u, 0u, 0u, 0u, 0u,
                     NULL, 0u, NULL, 0x11));
    CHECK(keys_differ(&base, &other));
    CHECK(build_meta(&other, PS_LL, NVMTL_ISA_ABI_GRAPHICS_V2, NVMTL_ISA_STAGE_PS, 0u, 0u, 0u, 0u, 0u, 0u,
                     NULL, 0u, NULL, 0x11));
    CHECK(keys_differ(&base, &other));

    /* Compute workgroup size must change the key. */
    CHECK(build_meta(&other, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u, 0u, 0u, 32u, 8u, 1u,
                     NULL, 0u, NULL, 0x11));
    CHECK(keys_differ(&base, &other));

    /* Request / ext option flags. */
    CHECK(build_meta(&other, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u,
                     NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC, 0u, 16u, 16u, 1u, NULL, 0u, NULL, 0x11));
    CHECK(keys_differ(&base, &other));
    CHECK(build_meta(&other, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u, 0u, 1u, 16u, 16u, 1u,
                     NULL, 0u, NULL, 0x11));
    CHECK(keys_differ(&base, &other));

    /* Dylib fingerprint. */
    CHECK(build_meta(&other, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u, 0u, 0u, 16u, 16u, 1u,
                     NULL, 0u, NULL, 0x22));
    CHECK(keys_differ(&base, &other));

    /* FC specialization values: typed table vs typed table with a different value vs a free-form spec string. */
    nullarc_air_nir_fc_spec_t spec_a, spec_b;
    memset(&spec_a, 0, sizeof spec_a);
    spec_a.index = 3u;
    spec_a.data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32;
    spec_a.byte_size = 4u;
    spec_a.value[0] = 0x2Au;
    spec_b = spec_a;
    spec_b.value[0] = 0x2Bu;
    nvmtl_isa_entry_meta_t ma, mb, ms;
    CHECK(build_meta(&ma, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u,
                     NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC, 0u, 16u, 16u, 1u, &spec_a, 1u, NULL, 0x11));
    CHECK(build_meta(&mb, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u,
                     NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC, 0u, 16u, 16u, 1u, &spec_b, 1u, NULL, 0x11));
    CHECK(build_meta(&ms, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u,
                     NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC, 0u, 16u, 16u, 1u, NULL, 0u, "3=42", 0x11));
    CHECK(keys_differ(&ma, &mb));
    CHECK(keys_differ(&ma, &ms));
    CHECK(keys_differ(&base, &ma));

    /* FC table order must be canonical (sorted) so identical specs in a different order share one key. */
    nullarc_air_nir_fc_spec_t two_a[2], two_b[2];
    memset(two_a, 0, sizeof two_a);
    two_a[0].index = 1u;
    two_a[0].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32;
    two_a[0].byte_size = 4u;
    two_a[0].value[0] = 7u;
    two_a[1].index = 2u;
    two_a[1].data_type = NULLARC_AIR_NIR_FC_TYPE_UINT32;
    two_a[1].byte_size = 4u;
    two_a[1].value[0] = 9u;
    two_b[0] = two_a[1];
    two_b[1] = two_a[0];
    nvmtl_isa_entry_meta_t mo1, mo2;
    CHECK(build_meta(&mo1, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u,
                     NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC, 0u, 16u, 16u, 1u, two_a, 2u, NULL, 0x11));
    CHECK(build_meta(&mo2, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u,
                     NULLARC_AIR_NIR_EXT_FLAG_ALLOW_FC, 0u, 16u, 16u, 1u, two_b, 2u, NULL, 0x11));
    CHECK(!keys_differ(&mo1, &mo2));

    /* Wave64 is rejected by the Wave32 interlock. */
    nvmtl_air_nir_cache_id_t id;
    memset(&id, 0, sizeof id);
    uint8_t fp[32];
    memset(fp, 0x11, sizeof fp);
    id.ll = CS_LL;
    id.ll_len = strlen(CS_LL);
    id.abi_version = NVMTL_ISA_ABI_COMPUTE_V1;
    id.stage = NVMTL_ISA_STAGE_CS;
    id.wave_size = 64u;
    id.dylib_fingerprint = fp;
    nvmtl_isa_entry_meta_t bad;
    CHECK(nvmtl_air_nir_cache_build_meta(&id, &bad) == NVMTL_ISA_ERR_INVARIANT);
}

static void test_roundtrip(const char *root)
{
    char dir[1100];
    snprintf(dir, sizeof dir, "%s/rt", root);
    nvmtl_air_nir_isa_cache_config_t cfg;
    nvmtl_air_nir_isa_cache_config_init(&cfg);
    snprintf(cfg.dir, sizeof cfg.dir, "%s", dir);
    nvmtl_air_nir_isa_cache_t *cache = NULL;
    CHECK(nvmtl_air_nir_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    CHECK(cache != NULL);

    /* ---- Compute cold miss -> store -> warm hit ---- */
    nvmtl_isa_entry_meta_t cm;
    CHECK(build_meta(&cm, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u, 0u, 0u, 16u, 16u, 1u,
                     NULL, 0u, NULL, 0x33));
    nvmtl_air_nir_compiled c1;
    fill_compute(&c1, 0);
    nvmtl_air_nir_compiled hit1;
    memset(&hit1, 0, sizeof hit1);
    CHECK(nvmtl_air_nir_isa_cache_get_compute(cache, &cm, &hit1) == NVMTL_ISA_ERR_MISS);
    CHECK(nvmtl_air_nir_isa_cache_put_compute(cache, &cm, &c1) == NVMTL_ISA_OK);
    CHECK(nvmtl_air_nir_isa_cache_get_compute(cache, &cm, &hit1) == NVMTL_ISA_OK);
    CHECK(compute_equal(&c1, &hit1));
    free(hit1.isa);
    test_compiled_free(&c1);

    /* Second key (different workgroup size) is a distinct entry with distinct metadata. */
    nvmtl_isa_entry_meta_t cm2;
    CHECK(build_meta(&cm2, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u, 0u, 0u, 32u, 8u, 1u,
                     NULL, 0u, NULL, 0x33));
    nvmtl_air_nir_compiled c2;
    fill_compute(&c2, 5);
    CHECK(nvmtl_air_nir_isa_cache_put_compute(cache, &cm2, &c2) == NVMTL_ISA_OK);
    nvmtl_air_nir_compiled hit2;
    memset(&hit2, 0, sizeof hit2);
    CHECK(nvmtl_air_nir_isa_cache_get_compute(cache, &cm2, &hit2) == NVMTL_ISA_OK);
    CHECK(compute_equal(&c2, &hit2));
    free(hit2.isa);
    test_compiled_free(&c2);

    /* ---- VS + PS round-trips (graphics ABI v2) ---- */
    for (uint32_t stage = NULLARC_AIR_NIR_STAGE_VERTEX; stage <= NULLARC_AIR_NIR_STAGE_FRAGMENT; stage++) {
        const char *ll = (stage == NULLARC_AIR_NIR_STAGE_VERTEX) ? VS_LL : PS_LL;
        nvmtl_isa_entry_meta_t gm;
        CHECK(build_meta(&gm, ll, NVMTL_ISA_ABI_GRAPHICS_V2, stage, 0u, 0u, 0u, 0u, 0u, 0u, NULL, 0u, NULL,
                         0x44));
        nullarc_air_nir_graphics_result_t g, gh;
        fill_graphics(&g, stage, 1);
        memset(&gh, 0, sizeof gh);
        CHECK(nvmtl_air_nir_isa_cache_get_graphics(cache, &gm, &gh) == NVMTL_ISA_ERR_MISS);
        CHECK(nvmtl_air_nir_isa_cache_put_graphics(cache, &gm, &g) == NVMTL_ISA_OK);
        CHECK(nvmtl_air_nir_isa_cache_get_graphics(cache, &gm, &gh) == NVMTL_ISA_OK);
        CHECK(graphics_equal(&g, &gh));
        free(gh.isa);
        test_gfx_free(&g);
    }

    nvmtl_air_nir_isa_cache_stats_t stats;
    nvmtl_air_nir_isa_cache_stats(cache, &stats);
    CHECK(stats.hits >= 4u);
    CHECK(stats.misses >= 3u);
    CHECK(stats.stores >= 4u);
    nvmtl_air_nir_isa_cache_close(cache);
    rm_rf(dir);
}

static void test_corruption(const char *root)
{
    char dir[1100];
    snprintf(dir, sizeof dir, "%s/corrupt", root);
    nvmtl_air_nir_isa_cache_config_t cfg;
    nvmtl_air_nir_isa_cache_config_init(&cfg);
    snprintf(cfg.dir, sizeof cfg.dir, "%s", dir);
    nvmtl_air_nir_isa_cache_t *cache = NULL;
    CHECK(nvmtl_air_nir_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);

    nvmtl_isa_entry_meta_t cm;
    CHECK(build_meta(&cm, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u, 0u, 0u, 16u, 16u, 1u,
                     NULL, 0u, NULL, 0x55));
    nvmtl_air_nir_compiled c;
    fill_compute(&c, 0);
    CHECK(nvmtl_air_nir_isa_cache_put_compute(cache, &cm, &c) == NVMTL_ISA_OK);

    char file[1300];
    CHECK(find_entry_file(dir, file, sizeof file));
    uint8_t *buf = NULL;
    size_t len = 0;
    CHECK(read_file(file, &buf, &len) == 0);
    CHECK(len > 340u);

    /* Corrupt the ISA payload (native payload CRC rejects it, unlinks, recompiles). */
    buf[320u + 4u] ^= 0xFFu;
    CHECK(write_file(file, buf, len) == 0);
    free(buf);
    nvmtl_air_nir_compiled hit;
    memset(&hit, 0, sizeof hit);
    const nvmtl_isa_status_t st = nvmtl_air_nir_isa_cache_get_compute(cache, &cm, &hit);
    CHECK(st == NVMTL_ISA_ERR_CORRUPT || st == NVMTL_ISA_ERR_VERSION || st == NVMTL_ISA_ERR_INVARIANT);
    CHECK(!find_entry_file(dir, file, sizeof file));
    /* Recompile path: re-store then warm hit. */
    CHECK(nvmtl_air_nir_isa_cache_put_compute(cache, &cm, &c) == NVMTL_ISA_OK);
    CHECK(nvmtl_air_nir_isa_cache_get_compute(cache, &cm, &hit) == NVMTL_ISA_OK);
    CHECK(compute_equal(&c, &hit));
    free(hit.isa);

    /* Truncated file rejects cleanly. */
    CHECK(find_entry_file(dir, file, sizeof file));
    CHECK(read_file(file, &buf, &len) == 0);
    CHECK(write_file(file, buf, 100u) == 0);
    free(buf);
    memset(&hit, 0, sizeof hit);
    CHECK(nvmtl_air_nir_isa_cache_get_compute(cache, &cm, &hit) != NVMTL_ISA_OK);
    CHECK(nvmtl_air_nir_isa_cache_put_compute(cache, &cm, &c) == NVMTL_ISA_OK);

    /* Stale ABI/build: flip a compiler_build_fingerprint byte and repair the header CRC -> VERSION reject. */
    CHECK(find_entry_file(dir, file, sizeof file));
    CHECK(read_file(file, &buf, &len) == 0);
    CHECK(len >= NVMTL_ISA_ENTRY_HEADER_BYTES);
    buf[176u] ^= 0x5Au;
    memset(buf + 304u, 0, 4u);
    const uint32_t crc = nvmtl_isa_crc32(buf, NVMTL_ISA_ENTRY_HEADER_BYTES);
    buf[304u] = (uint8_t)(crc & 0xFFu);
    buf[305u] = (uint8_t)((crc >> 8) & 0xFFu);
    buf[306u] = (uint8_t)((crc >> 16) & 0xFFu);
    buf[307u] = (uint8_t)((crc >> 24) & 0xFFu);
    CHECK(write_file(file, buf, len) == 0);
    free(buf);
    memset(&hit, 0, sizeof hit);
    const nvmtl_isa_status_t vst = nvmtl_air_nir_isa_cache_get_compute(cache, &cm, &hit);
    CHECK(vst == NVMTL_ISA_ERR_VERSION || vst == NVMTL_ISA_ERR_CORRUPT);
    CHECK(!find_entry_file(dir, file, sizeof file));

    nvmtl_air_nir_isa_cache_stats_t stats;
    nvmtl_air_nir_isa_cache_stats(cache, &stats);
    CHECK(stats.corrupt_rejects >= 3u);

    nvmtl_air_nir_isa_cache_close(cache);
    test_compiled_free(&c);
    rm_rf(dir);
}

static void test_bounds(const char *root)
{
    char dir[1100];
    snprintf(dir, sizeof dir, "%s/bound", root);
    nvmtl_air_nir_isa_cache_config_t cfg;
    nvmtl_air_nir_isa_cache_config_init(&cfg);
    snprintf(cfg.dir, sizeof cfg.dir, "%s", dir);
    cfg.max_entries = 2u;
    cfg.max_bytes = 256u * 1024u;
    nvmtl_air_nir_isa_cache_t *cache = NULL;
    CHECK(nvmtl_air_nir_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);
    for (int i = 0; i < 6; i++) {
        nvmtl_isa_entry_meta_t m;
        CHECK(build_meta(&m, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u, 0u, 0u,
                         (uint32_t)(16 + i), 16u, 1u, NULL, 0u, NULL, (uint8_t)(0x60 + i)));
        nvmtl_air_nir_compiled c;
        fill_compute(&c, i);
        CHECK(nvmtl_air_nir_isa_cache_put_compute(cache, &m, &c) == NVMTL_ISA_OK);
        test_compiled_free(&c);
    }
    const int n = count_entries(dir);
    CHECK(n >= 0 && n <= 2);
    nvmtl_air_nir_isa_cache_close(cache);
    rm_rf(dir);
}

typedef struct {
    nvmtl_air_nir_isa_cache_t *cache;
    nvmtl_isa_entry_meta_t meta;
    int thread_id;
    int ok;
} thread_ctx_t;

static void *thread_worker(void *arg)
{
    thread_ctx_t *ctx = arg;
    ctx->ok = 1;
    for (int i = 0; i < 20; i++) {
        nvmtl_air_nir_compiled hit;
        memset(&hit, 0, sizeof hit);
        const nvmtl_isa_status_t st = nvmtl_air_nir_isa_cache_get_compute(ctx->cache, &ctx->meta, &hit);
        if (st == NVMTL_ISA_OK) {
            test_compiled_free(&hit);
            continue;
        }
        if (st != NVMTL_ISA_ERR_MISS) {
            ctx->ok = 0;
            return NULL;
        }
        nvmtl_air_nir_compiled c;
        fill_compute(&c, ctx->thread_id);
        if (nvmtl_air_nir_isa_cache_put_compute(ctx->cache, &ctx->meta, &c) != NVMTL_ISA_OK)
            ctx->ok = 0;
        test_compiled_free(&c);
    }
    return NULL;
}

static void test_concurrency(const char *root)
{
    char dir[1100];
    snprintf(dir, sizeof dir, "%s/conc", root);
    nvmtl_air_nir_isa_cache_config_t cfg;
    nvmtl_air_nir_isa_cache_config_init(&cfg);
    snprintf(cfg.dir, sizeof cfg.dir, "%s", dir);
    nvmtl_air_nir_isa_cache_t *cache = NULL;
    CHECK(nvmtl_air_nir_isa_cache_open(&cfg, &cache) == NVMTL_ISA_OK);

    enum { NTHREADS = 8 };
    pthread_t tids[NTHREADS];
    thread_ctx_t ctx[NTHREADS];
    for (int i = 0; i < NTHREADS; i++) {
        memset(&ctx[i], 0, sizeof ctx[i]);
        ctx[i].cache = cache;
        ctx[i].thread_id = i;
        CHECK(build_meta(&ctx[i].meta, CS_LL, NVMTL_ISA_ABI_COMPUTE_V1, NVMTL_ISA_STAGE_CS, 0u, 0u, 0u,
                         16u, 16u, 1u, NULL, 0u, NULL, 0x77));
        CHECK(pthread_create(&tids[i], NULL, thread_worker, &ctx[i]) == 0);
    }
    for (int i = 0; i < NTHREADS; i++) {
        CHECK(pthread_join(tids[i], NULL) == 0);
        CHECK(ctx[i].ok == 1);
    }
    nvmtl_air_nir_compiled hit;
    memset(&hit, 0, sizeof hit);
    CHECK(nvmtl_air_nir_isa_cache_get_compute(cache, &ctx[0].meta, &hit) == NVMTL_ISA_OK);
    CHECK(hit.isa != NULL && hit.isa_bytes == 64u);
    test_compiled_free(&hit);
    CHECK(count_entries(dir) == 1);
    nvmtl_air_nir_isa_cache_close(cache);
    rm_rf(dir);
}

static void test_resolve_dir(void)
{
    char buf[NVMTL_ISA_CACHE_DIR_MAX];
    unsetenv(NVMTL_AIR_NIR_CACHE_DIR_ENV);
    /* HOME is always set under the test harness. */
    CHECK(nvmtl_air_nir_cache_resolve_dir(buf, sizeof buf) == 1);
    CHECK(strstr(buf, "nullarc") != NULL);
    CHECK(strstr(buf, "air-nir-isa-v1") != NULL);
    setenv(NVMTL_AIR_NIR_CACHE_DIR_ENV, "/tmp/phase16_override_dir", 1);
    CHECK(nvmtl_air_nir_cache_resolve_dir(buf, sizeof buf) == 1);
    CHECK(strcmp(buf, "/tmp/phase16_override_dir") == 0);
    unsetenv(NVMTL_AIR_NIR_CACHE_DIR_ENV);
}

int main(void)
{
    char tmpl[] = "/tmp/nair_isa_cache_test_XXXXXX";
    char *root = mkdtemp(tmpl);
    if (!root) {
        fprintf(stderr, "mkdtemp failed\n");
        return 1;
    }

    test_selection();
    test_key_identity();
    test_resolve_dir();
    test_roundtrip(root);
    test_corruption(root);
    test_bounds(root);
    test_concurrency(root);

    rm_rf(root);
    if (g_failures != 0) {
        fprintf(stderr, "test_air_nir_isa_cache: FAIL (%d failures / %d checks)\n", g_failures, g_checks);
        return 1;
    }
    printf("test_air_nir_isa_cache: PASS (%d checks; key identity, compute/VS/PS/FC parity, corrupt/truncated/"
           "stale rejection, bounds, concurrency)\n", g_checks);
    return 0;
}
