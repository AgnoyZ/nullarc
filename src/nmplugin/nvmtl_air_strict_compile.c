/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_strict_compile.c - Item 318: production strict LLVM-free AIR
 * compile adapter over the gateway text loader and the existing native
 * AIR -> NIR -> ACO compiler interfaces. Pure C11; no legacy translator or external
 * decoder-tool fallback.
 */
#include "nvmtl_air_strict_compile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NV_ISAC_SC_ENDPGM 0xBFB00000u
#define NV_ISAC_SC_HEADER_BYTES 64u

static void sc_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void sc_put64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8u; i++) p[i] = (uint8_t)(v >> (8u * i));
}

static int sc_isa_ok(const uint8_t *isa, size_t bytes)
{
    if (!isa || bytes < 4u || (bytes & 3u) != 0u) return 0;
    uint32_t last = 0u;
    memcpy(&last, isa + bytes - 4u, 4u);
    return last == NV_ISAC_SC_ENDPGM;
}

static int sc_graphics_isa_ok(const nullarc_air_nir_graphics_result_t *g)
{
    return g && g->reason == NULLARC_AIR_NIR_GFX_REASON_OK && g->wave_size == 32u &&
           sc_isa_ok(g->isa, g->isa_bytes);
}

static int sc_compute_isa_ok(const nvmtl_air_nir_compiled *c)
{
    return c && c->wave_size == 32u && c->layout_valid == 1u &&
           sc_isa_ok(c->isa, c->isa_bytes);
}

int nvmtl_air_strict_compile_expected(const uint8_t *air, size_t air_size,
                                      uint32_t stage, const char *entry_name,
                                      const char *cache_dir, uint32_t options,
                                      nvmtl_air_strict_compile_result_t *result)
{
    if (!result) return NVMTL_AIR_GATEWAY_ERR_ARG;
    memset(result, 0, sizeof *result);
    if (!air || !entry_name) {
        result->status = NVMTL_AIR_GATEWAY_ERR_ARG;
        result->text.status = NVMTL_AIR_GATEWAY_ERR_ARG;
        result->text.diag.status = NVMTL_AIR_GATEWAY_ERR_ARG;
        return result->status;
    }

    /* 1. Guarded LLVM-free gateway text (cold/warm isolated cache). */
    int rc = nvmtl_air_strict_air_to_text_expected(air, air_size, stage, entry_name,
                                                   cache_dir, options, &result->text);
    if (rc != NVMTL_AIR_GATEWAY_OK) {
        result->status = rc;
        return rc;
    }

    /* 2. Existing native AIR -> NIR -> ACO compiler interface; never the legacy
     * translator. The loader's default gates still apply; missing/disabled
     * compiler fails closed here. */
    if (stage == NVMTL_AIR_GATEWAY_STAGE_COMPUTE) {
        result->native_kind = NVMTL_AIR_STRICT_NATIVE_COMPUTE;
        nvmtl_air_nir_opts opts;
        memset(&opts, 0, sizeof opts);
        opts.stage = 1u;
        opts.wave_size = 32u;
        opts.tg[0] = 64u;
        opts.tg[1] = 1u;
        opts.tg[2] = 1u;
        opts.flags = 0u;
        nvmtl_air_nir_strict_selection_push();
        const int nrc = nvmtl_air_nir_compile_ex(
            result->text.gw.text, &opts, NULL, 0u, NULL, &result->compute,
            result->native_error, sizeof result->native_error);
        nvmtl_air_nir_strict_selection_pop();
        result->native_status = nrc;
        if (nrc != NVMTL_AIR_NIR_OK || !sc_compute_isa_ok(&result->compute)) {
            if (nrc == NVMTL_AIR_NIR_OK) {
                result->native_error[0] = 0;
                snprintf(result->native_error, sizeof result->native_error,
                         "native compute result failed ISA/layout sanity gate");
                result->native_status = NVMTL_AIR_NIR_ERR_COMPILE;
            }
            nvmtl_air_nir_compiled_free(&result->compute);
            result->status = result->native_status != 0 ? result->native_status
                                                        : NVMTL_AIR_NIR_ERR_COMPILE;
            return result->status;
        }
        result->status = NVMTL_AIR_GATEWAY_OK;
        return NVMTL_AIR_GATEWAY_OK;
    }

    if (stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX ||
        stage == NVMTL_AIR_GATEWAY_STAGE_FRAGMENT) {
        result->native_kind = NVMTL_AIR_STRICT_NATIVE_GRAPHICS;
        nvmtl_air_nir_graphics_opts opts;
        memset(&opts, 0, sizeof opts);
        opts.stage = stage == NVMTL_AIR_GATEWAY_STAGE_VERTEX
                         ? NULLARC_AIR_NIR_STAGE_VERTEX
                         : NULLARC_AIR_NIR_STAGE_FRAGMENT;
        opts.wave_size = 32u;
        opts.flags = 0u;
        nvmtl_air_nir_strict_selection_push();
        const int nrc = nvmtl_air_nir_compile_graphics_ex(
            result->text.gw.text, &opts, NULL, 0u, NULL, &result->graphics,
            result->native_error, sizeof result->native_error);
        nvmtl_air_nir_strict_selection_pop();
        result->native_status = nrc;
        if (nrc != NULLARC_AIR_NIR_OK || !sc_graphics_isa_ok(&result->graphics)) {
            if (nrc == NULLARC_AIR_NIR_OK) {
                result->native_error[0] = 0;
                snprintf(result->native_error, sizeof result->native_error,
                         "native graphics result failed ISA/reason sanity gate");
                result->native_status = NVMTL_AIR_NIR_ERR_COMPILE;
            }
            nvmtl_air_nir_graphics_result_free(&result->graphics);
            result->status = result->native_status != 0 ? result->native_status
                                                        : NVMTL_AIR_NIR_ERR_COMPILE;
            return result->status;
        }
        result->status = NVMTL_AIR_GATEWAY_OK;
        return NVMTL_AIR_GATEWAY_OK;
    }

    result->status = NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_STAGE;
    return result->status;
}

int nvmtl_air_strict_compile_serialize(const nvmtl_air_strict_compile_result_t *result,
                                       uint8_t **out_bytes, size_t *out_len)
{
    if (out_bytes) *out_bytes = NULL;
    if (out_len) *out_len = 0u;
    if (!result || !out_bytes || !out_len || result->status != NVMTL_AIR_GATEWAY_OK ||
        !result->text.gw.text || result->text.gw.text_len == 0u)
        return -1;

    const uint8_t *isa = NULL;
    size_t isa_len = 0u;
    uint32_t rsrc1 = 0u, rsrc2 = 0u, rsrc3 = 0u, rsrc4 = 0u, instructions = 0u;
    uint32_t arg_abi = 0u, user_sgprs = 0u, outputs = 0u;
    if (result->native_kind == NVMTL_AIR_STRICT_NATIVE_COMPUTE) {
        isa = result->compute.isa;
        isa_len = result->compute.isa_bytes;
        rsrc1 = result->compute.rsrc1;
        rsrc2 = result->compute.rsrc2;
        rsrc3 = result->compute.rsrc3;
        rsrc4 = 0u;
        instructions = result->compute.instructions;
        arg_abi = result->compute.arg_abi;
        user_sgprs = result->compute.user_sgpr_count;
        outputs = 0u;
    } else if (result->native_kind == NVMTL_AIR_STRICT_NATIVE_GRAPHICS) {
        isa = result->graphics.isa;
        isa_len = result->graphics.isa_bytes;
        rsrc1 = result->graphics.rsrc1;
        rsrc2 = result->graphics.rsrc2;
        rsrc3 = result->graphics.rsrc3;
        rsrc4 = result->graphics.rsrc4;
        instructions = result->graphics.instructions;
        arg_abi = result->graphics.arg_abi;
        user_sgprs = result->graphics.user_sgprs;
        outputs = result->graphics.num_outputs;
    } else {
        return -1;
    }
    if (!isa || isa_len == 0u) return -1;

    const size_t entry_len = strlen(result->text.entry_name);
    const size_t text_len = result->text.gw.text_len;
    if (entry_len == 0u || entry_len > NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME) return -1;
    if (text_len > NVMTL_AIR_GATEWAY_MAX_TEXT_BYTES || isa_len > 0xFFFFFFFFu) return -1;
    if (entry_len > SIZE_MAX - NV_ISAC_SC_HEADER_BYTES ||
        text_len > SIZE_MAX - NV_ISAC_SC_HEADER_BYTES - entry_len ||
        isa_len > SIZE_MAX - NV_ISAC_SC_HEADER_BYTES - entry_len - text_len)
        return -1;
    const size_t total = NV_ISAC_SC_HEADER_BYTES + entry_len + text_len + isa_len;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return -1;
    memset(buf, 0, NV_ISAC_SC_HEADER_BYTES);
    memcpy(buf, NVMTL_AIR_STRICT_COMPILE_MAGIC, 4u);
    sc_put32(buf + 4u, NVMTL_AIR_STRICT_COMPILE_VERSION);
    sc_put32(buf + 8u, result->text.stage);
    sc_put32(buf + 12u, result->native_kind);
    sc_put32(buf + 16u, (uint32_t)result->native_status);
    sc_put32(buf + 20u, (uint32_t)entry_len);
    sc_put64(buf + 24u, (uint64_t)isa_len);
    sc_put64(buf + 32u, (uint64_t)text_len);
    sc_put32(buf + 40u, rsrc1);
    sc_put32(buf + 44u, rsrc2);
    sc_put32(buf + 48u, rsrc3);
    sc_put32(buf + 52u, rsrc4);
    sc_put32(buf + 56u, instructions);
    sc_put32(buf + 60u, arg_abi);
    size_t off = NV_ISAC_SC_HEADER_BYTES;
    memcpy(buf + off, result->text.entry_name, entry_len);
    off += entry_len;
    memcpy(buf + off, result->text.gw.text, text_len);
    off += text_len;
    memcpy(buf + off, isa, isa_len);
    (void)user_sgprs;
    (void)outputs;
    *out_bytes = buf;
    *out_len = total;
    return 0;
}

void nvmtl_air_strict_compile_result_free(nvmtl_air_strict_compile_result_t *result)
{
    if (!result) return;
    nvmtl_air_strict_result_free(&result->text);
    nvmtl_air_nir_compiled_free(&result->compute);
    nvmtl_air_nir_graphics_result_free(&result->graphics);
    memset(result, 0, sizeof *result);
}
