/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_loader_strict.h - Item 318: production strict LLVM-free AIR
 * cold/warm loader entry used by NVMTLLibraryLoad.m.
 *
 * The production loader opts in with NVMTL_AIR_STRICT exact "1" (default OFF).
 * When active it calls the pure-C AIR gateway before any LLVM cold-decode tool load or
 * translation edge and returns the canonical AIR text or a structured refusal;
 * it never falls back to the legacy LLVM/tool cold path or the legacy AIR
 * text cache. The module itself has no environment reads, dynamic loader,
 * subprocess, LLVM, Vulkan, IOKit or device dependency: the caller reads the
 * environment and passes the cache directory.
 */
#ifndef NVMTL_AIR_LOADER_STRICT_H
#define NVMTL_AIR_LOADER_STRICT_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_gateway.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AIR_STRICT_ENV "NVMTL_AIR_STRICT"

typedef struct {
    int32_t                   status;     /* NVMTL_AIR_GATEWAY_OK or negative */
    nvmtl_air_gateway_result_t gw;        /* caller-owned text, freed by result_free */
    uint32_t                  stage;      /* gateway stage of the accepted module */
    char                      entry_name[NVMTL_AIR_GATEWAY_MAX_ENTRY_NAME + 1u];
    nvmtl_air_gateway_diag_t  diag;
} nvmtl_air_strict_result_t;

/* Exact "1" only; NULL/empty/"0"/"true"/"yes"/wildcards are OFF (default path). */
int nvmtl_air_strict_gate_selected(const char *value);

/* Exact production stage names emitted by the AIR metadata parser. */
uint32_t nvmtl_air_strict_stage_from_name(const char *stage_name);
const char *nvmtl_air_strict_stage_name(uint32_t stage);
const char *nvmtl_air_strict_status_str(int status);
const char *nvmtl_air_strict_guard_reason_str(int reason);

/*
 * Primary extraction/lazy entry: discover and guard the stage/entry from the
 * AIR bytes through the gateway auto (source-identity) cold/warm cache, write
 * canonical text into result->gw, or fail closed with result->status/diag.
 * Unknown/malformed/unsupported input returns an error and no text.
 */
int nvmtl_air_strict_air_to_text(const uint8_t *air, size_t air_size,
                                 const char *cache_dir, uint32_t options,
                                 nvmtl_air_strict_result_t *result);

/*
 * Compile-entry path: call the gateway with the expected stage/name before any
 * translation edge. The module (and any warm record) must match the expected
 * stage/name exactly; mismatch fails closed with ERR_GUARD and no record is
 * written. Cache validation can re-decode the source to verify canonical text
 * for some graphics profiles.
 */
int nvmtl_air_strict_air_to_text_expected(const uint8_t *air, size_t air_size,
                                          uint32_t stage, const char *entry_name,
                                          const char *cache_dir, uint32_t options,
                                          nvmtl_air_strict_result_t *result);

void nvmtl_air_strict_result_free(nvmtl_air_strict_result_t *result);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_LOADER_STRICT_H */
