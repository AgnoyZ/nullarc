/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_nir_fc_encode.h - Wave 10 (W10-NM3, Item 233): pure C11 Metal function constant encoder for the
 * Stage 3 AIR -> NIR specialization ABI and its persistent disk ISA cache key.
 *
 * Converts a bounded list of Metal MTLFunctionConstantValues entries (location index, MTLDataType enum value,
 * raw little-endian payload bytes) into a deterministic, sorted, duplicate-free nullarc_air_nir_fc_spec_t[]
 * plus a canonical index/type/value string and its SHA-256 digest. Fails closed on any unsupported MTLDataType,
 * payload size mismatch, null payload, count overflow or output-buffer overflow.
 *
 * Supported MTLDataType families (matching nvmtl_air_nir_fc_type_from_mtl_datatype()):
 *   Bool/Bool2/3/4, Char/UChar + 2/3/4, Short/UShort + 2/3/4, Int/UInt + 2/3/4, Half + 2/3/4,
 *   Float + 2/3/4, Long, ULong.
 *
 * Duplicate location indices are deterministically deduplicated with later entries overriding earlier ones
 * (matching MTLFunctionConstantValues setConstantValue:type:atIndex: semantics), then sorted ascending by index.
 * Strict compile callers validate that the resulting typed table has unique indices.
 * Bool components are normalized to 0 or 1.
 */
#ifndef NVMTL_AIR_NIR_FC_ENCODE_H
#define NVMTL_AIR_NIR_FC_ENCODE_H

#include <stddef.h>
#include <stdint.h>

#include "nvmtl_air_nir_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Canonical string: "FC1" when empty, else "FC1|<index>:<fc_type>:<hex>|..." sorted by index (lowercase hex). */
#define NVMTL_AIR_NIR_FC_SPEC_STR_MAX 16384u

typedef struct {
    uint32_t index;          /* Metal [[function_constant(index)]] location index */
    uint32_t mtl_data_type;  /* Metal MTLDataType enum value */
    const uint8_t *bytes;    /* raw little-endian payload bytes */
    uint32_t byte_size;      /* payload length; must equal the width of mtl_data_type */
} nvmtl_air_nir_fc_entry;

/* Metal MTLDataType conversion helpers (defined in nvmtl_air_nir_loader.c; declared here so this helper can be
 * built as its own translation unit). */
uint32_t nvmtl_air_nir_fc_type_from_mtl_datatype(uint32_t mtl_data_type);
uint32_t nvmtl_air_nir_fc_type_bytes(uint32_t fc_type);

/* Encode `count` Metal function constant entries into:
 *   out_specs[0..*out_count)   sorted, deduplicated nullarc_air_nir_fc_spec_t table
 *   out_spec_str               canonical string (if non-NULL; capacity spec_str_len)
 *   out_sha256                 SHA-256 of the canonical string (if non-NULL)
 * Returns NVMTL_AIR_NIR_OK (0) on success or a negative NVMTL_AIR_NIR_ERR_* fail-closed status with a
 * single-line diagnostic in err. `out_specs` / `out_spec_str` / `out_sha256` are left zeroed on failure. */
int nvmtl_air_nir_fc_encode(const nvmtl_air_nir_fc_entry *entries, size_t count,
                            nullarc_air_nir_fc_spec_t *out_specs, uint32_t max_specs,
                            uint32_t *out_count,
                            char *out_spec_str, size_t spec_str_len,
                            uint8_t out_sha256[32],
                            char *err, size_t err_len);

/* Canonicalize an already-typed FC spec table (unique indices required; sorted output) into the canonical
 * string and SHA-256 digest. Useful for tests and cache-key diagnostics. */
int nvmtl_air_nir_fc_specs_canonicalize(const nullarc_air_nir_fc_spec_t *specs, uint32_t count,
                                        char *out_spec_str, size_t spec_str_len,
                                        uint8_t out_sha256[32],
                                        char *err, size_t err_len);

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_NIR_FC_ENCODE_H */
