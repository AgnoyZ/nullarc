/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_strict_compile.h - Item 318: production strict LLVM-free AIR
 * compile adapter. Calls the guarded gateway text entry and then the existing
 * native AIR -> NIR -> ACO compiler loader interfaces. No legacy translator or external
 * decoder-tool call is made; a missing/refusing native compiler fails closed
 * without fallback.
 */
#ifndef NVMTL_AIR_STRICT_COMPILE_H
#define NVMTL_AIR_STRICT_COMPILE_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_loader_strict.h"
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_air_nvsc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AIR_STRICT_COMPILE_MAGIC   NVMTL_AIR_NVSC_MAGIC
#define NVMTL_AIR_STRICT_COMPILE_VERSION NVMTL_AIR_NVSC_VERSION
#define NVMTL_AIR_STRICT_COMPILE_HEADER_BYTES NVMTL_AIR_NVSC_HEADER_BYTES
#define NVMTL_AIR_STRICT_NATIVE_COMPUTE  NVMTL_AIR_NVSC_NATIVE_COMPUTE
#define NVMTL_AIR_STRICT_NATIVE_GRAPHICS NVMTL_AIR_NVSC_NATIVE_GRAPHICS

typedef struct {
    int32_t                   status;        /* 0 or negative gateway/native status */
    nvmtl_air_strict_result_t text;          /* gateway text/stage/entry/diag */
    uint32_t                  native_kind;   /* COMPUTE or GRAPHICS */
    int32_t                   native_status; /* raw nvmtl_air_nir status */
    nvmtl_air_nir_compiled    compute;       /* valid when native_kind == COMPUTE */
    nullarc_air_nir_graphics_result_t graphics; /* valid when native_kind == GRAPHICS */
    char                      native_error[NULLARC_AIR_NIR_DIAG_MAX];
} nvmtl_air_strict_compile_result_t;

/*
 * Strict production compile entry: guarded gateway cold/warm text for the
 * expected stage/entry, then the existing native compiler interface. On any
 * decode/guard/cache/compiler refusal returns a negative status with no
 * legacy fallback; caller must release with result_free().
 */
int nvmtl_air_strict_compile_expected(const uint8_t *air, size_t air_size,
                                      uint32_t stage, const char *entry_name,
                                      const char *cache_dir, uint32_t options,
                                      nvmtl_air_strict_compile_result_t *result);

int nvmtl_air_strict_compile_expected_fc(const uint8_t *air, size_t air_size,
                                         uint32_t stage, const char *entry_name,
                                         const char *cache_dir, uint32_t options,
                                         const nullarc_air_nir_fc_spec_t *fc_specs,
                                         uint32_t fc_spec_count, const char *fc_spec_str,
                                         nvmtl_air_strict_compile_result_t *result);

/*
 * Serialize the successful native compile result into the versioned NVSC
 * non-SPIR-V blob (640-byte fixed header with layout + guarded compute summary
 * + entry + gateway text + native ISA) for the Objective-C library/function
 * wrapper and strict compute pipeline/capture consumer. Legacy single-RT
 * graphics/compute entries keep container version 2 with the exact historical
 * bytes. A QuartzCore compositor fragment that needs multi-RT, texture or
 * sampler metadata is emitted as container version 3: the same base header and
 * payload layout followed by the fixed 64-byte compositor extension defined in
 * nvmtl_air_nvsc.h (parse with nvmtl_air_nvsc_parse_compositor_ext()).
 * Returns 0 on success and hands the caller a malloc'd buffer.
 */
int nvmtl_air_strict_compile_serialize(const nvmtl_air_strict_compile_result_t *result,
                                       uint8_t **out_bytes, size_t *out_len);

void nvmtl_air_strict_compile_result_free(nvmtl_air_strict_compile_result_t *result);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_STRICT_COMPILE_H */
