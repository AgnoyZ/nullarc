/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_loader_strict.c - Item 318: production strict LLVM-free AIR
 * cold/warm loader entry. Pure C11 over the Item 317/318 gateway ABI only.
 */
#include "nvmtl_air_loader_strict.h"

#include <string.h>

static void strict_result_zero(nvmtl_air_strict_result_t *result)
{
    if (result) memset(result, 0, sizeof *result);
}

static void strict_copy_entry(char dst[NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME + 1u],
                              const char *src)
{
    size_t i = 0u;
    if (!dst) return;
    if (src) {
        while (i < NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME && src[i] != 0) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = 0;
}

int nvmtl_air_strict_gate_selected(const char *value)
{
    return (value && value[0] == '1' && value[1] == '\0') ? 1 : 0;
}

uint32_t nvmtl_air_strict_stage_from_name(const char *stage_name)
{
    if (!stage_name) return 0u;
    if (strcmp(stage_name, "kernel") == 0) return NVMTL_AIR_GATEWAY_STAGE_COMPUTE;
    if (strcmp(stage_name, "vertex") == 0) return NVMTL_AIR_GATEWAY_STAGE_VERTEX;
    if (strcmp(stage_name, "fragment") == 0) return NVMTL_AIR_GATEWAY_STAGE_FRAGMENT;
    return 0u;
}

const char *nvmtl_air_strict_stage_name(uint32_t stage)
{
    switch (stage) {
    case NVMTL_AIR_GATEWAY_STAGE_COMPUTE: return "kernel";
    case NVMTL_AIR_GATEWAY_STAGE_VERTEX: return "vertex";
    case NVMTL_AIR_GATEWAY_STAGE_FRAGMENT: return "fragment";
    default: return "unknown";
    }
}

const char *nvmtl_air_strict_status_str(int status)
{
    return nullarc_air_gateway_status_str(status);
}

const char *nvmtl_air_strict_guard_reason_str(int reason)
{
    return nullarc_air_gateway_guard_reason_str(reason);
}

void nvmtl_air_strict_result_free(nvmtl_air_strict_result_t *result)
{
    if (!result) return;
    nullarc_air_gateway_free(&result->gw);
    memset(result, 0, sizeof *result);
}

int nvmtl_air_strict_air_to_text(const uint8_t *air, size_t air_size,
                                 const char *cache_dir, uint32_t options,
                                 nvmtl_air_strict_result_t *result)
{
    if (!result) return NVMTL_AIR_GATEWAY_ERR_ARG;
    strict_result_zero(result);
    if (!air) {
        result->status = NVMTL_AIR_GATEWAY_ERR_ARG;
        result->diag.status = NVMTL_AIR_GATEWAY_ERR_ARG;
        return result->status;
    }
    const int rc = nullarc_air_gateway_bytes_to_text_auto(
        air, air_size, 0u, NULL, cache_dir, options, &result->gw, &result->diag);
    result->status = rc;
    if (rc == NVMTL_AIR_GATEWAY_OK) {
        result->stage = result->gw.stage;
        strict_copy_entry(result->entry_name, result->gw.entry_name);
    } else {
        nullarc_air_gateway_free(&result->gw);
        result->stage = result->diag.stage;
    }
    return rc;
}

int nvmtl_air_strict_air_to_text_expected(const uint8_t *air, size_t air_size,
                                          uint32_t stage, const char *entry_name,
                                          const char *cache_dir, uint32_t options,
                                          nvmtl_air_strict_result_t *result)
{
    if (!result) return NVMTL_AIR_GATEWAY_ERR_ARG;
    strict_result_zero(result);
    if (!air || !entry_name) {
        result->status = NVMTL_AIR_GATEWAY_ERR_ARG;
        result->diag.status = NVMTL_AIR_GATEWAY_ERR_ARG;
        return result->status;
    }
    const int rc = nullarc_air_gateway_bytes_to_text_auto(
        air, air_size, stage, entry_name, cache_dir, options,
        &result->gw, &result->diag);
    result->status = rc;
    if (rc != NVMTL_AIR_GATEWAY_OK) {
        nullarc_air_gateway_free(&result->gw);
        result->stage = result->diag.stage;
        return rc;
    }
    if (result->gw.stage != stage || strcmp(result->gw.entry_name, entry_name) != 0) {
        const uint32_t reason = result->gw.stage != stage
            ? NVMTL_AIR_GATEWAY_GUARD_STAGE
            : NVMTL_AIR_GATEWAY_GUARD_ENTRY_MISMATCH;
        nullarc_air_gateway_free(&result->gw);
        result->status = NVMTL_AIR_GATEWAY_ERR_GUARD;
        result->diag.status = NVMTL_AIR_GATEWAY_ERR_GUARD;
        result->diag.guard_reason = reason;
        return result->status;
    }
    result->stage = result->gw.stage;
    strict_copy_entry(result->entry_name, result->gw.entry_name);
    return NVMTL_AIR_GATEWAY_OK;
}
