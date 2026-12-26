/*
 * NullArc Item 323 test-only external frontend boundary double.
 * SPDX-License-Identifier: MIT
 *
 * Used ONLY when no real Mesa-built libnullarc_air_nir.dylib is supplied to
 * the ObjC integration runner. It implements the narrow Compute ABI v1
 * (nullarc_air_nir_abi_version/compile/result_free) at the external compiler
 * boundary and returns a deterministic valid Wave32 direct-ABI add_one layout:
 * one read_write uint buffer (USER_DATA words 0/1) and a 4-byte s_endpgm ISA.
 * It validates the request shape/options and rejects non-kernel/unsupported
 * text, and is never part of the production plugin or release.
 */
#include "nvmtl_air_nir_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STUB_API __attribute__((visibility("default")))

STUB_API uint32_t nullarc_air_nir_abi_version(void)
{
    return NULLARC_AIR_NIR_ABI_VERSION;
}

STUB_API int nullarc_air_nir_compile(const char *ll, const nullarc_air_nir_opts *opts,
                                     nullarc_air_nir_result *out)
{
    if (!out) return NULLARC_AIR_NIR_ERR_ARG;
    memset(out, 0, sizeof *out);
    out->struct_size = (uint32_t)sizeof *out;
    out->abi_version = NULLARC_AIR_NIR_ABI_VERSION;
    if (!ll || !opts || opts->struct_size != (uint32_t)sizeof *opts ||
        opts->stage != 1u || opts->wave_size != 32u ||
        !opts->tg[0] || !opts->tg[1] || !opts->tg[2])
        return NULLARC_AIR_NIR_ERR_ARG;
    if ((opts->flags & ~NULLARC_AIR_NIR_OPT_ALLOW_TEXTURES) != 0u)
        return NULLARC_AIR_NIR_ERR_ARG;
    const int two_buffers = strstr(ll, "define void @item319_add_two_buffers(") != NULL;
    if (strstr(ll, "!air.kernel") == NULL ||
        strstr(ll, "getelementptr inbounds i32, ptr addrspace(1)") == NULL ||
        strstr(ll, "load i32") == NULL ||
        strstr(ll, "store i32 ") == NULL ||
        (two_buffers ? (strstr(ll, "air.write") == NULL || strstr(ll, "air.read") == NULL)
                     : strstr(ll, "define void @item319_add_one(") == NULL)) {
        snprintf(out->diagnostic, sizeof out->diagnostic,
                 "test frontend double refused unsupported AIR text");
        return NULLARC_AIR_NIR_ERR_PARSE;
    }
    const uint32_t insn = 0xBFB00000u; /* s_endpgm */
    out->isa = (uint8_t *)malloc(sizeof insn);
    if (!out->isa) return NULLARC_AIR_NIR_ERR_NOMEM;
    memcpy(out->isa, &insn, sizeof insn);
    out->isa_bytes = sizeof insn;
    out->instructions = 1u;
    out->vgprs = 16u;
    out->sgprs = 108u;
    out->lds_bytes = 0u;
    out->rsrc1 = 0x202C0001u;
    out->rsrc2 = two_buffers ? 0x00000088u : 0x00000084u; /* USER_SGPR = 2 or 4 */
    out->rsrc3 = 0x00000030u;
    out->wave_size = 32u;
    out->exec_size = 32u;
    out->scratch_bytes_per_wave = 0u;
    out->user_sgpr_count = two_buffers ? 4u : 2u;
    out->arg_abi = NULLARC_AIR_NIR_LAYOUT_DIRECT;
    out->arg_buffer_bytes = 0u;
    out->n_buffers = two_buffers ? 2u : 1u;
    out->n_scalars = 0u;
    out->n_arg_slots = out->n_buffers;
    out->arg_slots[0].kind = NULLARC_AIR_NIR_SLOT_BUFFER;
    out->arg_slots[0].index = 0u;
    out->arg_slots[0].offset = 0u;
    out->arg_slots[0].size = 2u;
    if (two_buffers) {
        out->arg_slots[1].kind = NULLARC_AIR_NIR_SLOT_BUFFER;
        out->arg_slots[1].index = 1u;
        out->arg_slots[1].offset = 2u;
        out->arg_slots[1].size = 2u;
    }
    out->diagnostic[0] = 0;
    return NULLARC_AIR_NIR_OK;
}

STUB_API void nullarc_air_nir_result_free(nullarc_air_nir_result *out)
{
    if (!out) return;
    free(out->isa);
    memset(out, 0, sizeof *out);
}
