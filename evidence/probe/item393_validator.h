/*
 * Item 393 offline read-only bounded AIR descriptor audit validator.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * The validator is a pure function over a caller-provided decoded module.
 * It never writes through the module pointer, performs no allocation, I/O,
 * environment access or dynamic loading, and bounds every traversal of the
 * module's metadata/type/value/constant tables.
 *
 * It layers two distinct verdicts on top of the Item 390 typed descriptor
 * parser:
 *   1. structural validity: the descriptor graph is well-formed and agrees
 *      with the independent bounded operand trace;
 *   2. execution permission: only the narrow fragment shape that existing
 *      explicit production guards/text paths prove is permitted. Unknown
 *      operand roles (notably the secondary air.render_target i32) are never
 *      permitted merely because they are zero or bounded.
 */
#ifndef NVMTL_ITEM393_VALIDATOR_H
#define NVMTL_ITEM393_VALIDATOR_H

#include "nvmtl_air_decode.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_ITEM393_MAX_RT_OUTPUTS 16u
#define NVMTL_ITEM393_MAX_RT_OPS 16u

#define NVMTL_ITEM393_DENY_STRUCTURAL       0x0001u
#define NVMTL_ITEM393_DENY_STAGE            0x0002u
#define NVMTL_ITEM393_DENY_SECONDARY        0x0004u /* secondary i32 role unproven */
#define NVMTL_ITEM393_DENY_RT_SHAPE         0x0008u /* not proven 4-operand RT0 shape */
#define NVMTL_ITEM393_DENY_BINDING          0x0010u /* output ordinal vs RT index mismatch */
#define NVMTL_ITEM393_DENY_INPUTS           0x0020u
#define NVMTL_ITEM393_DENY_RETURN           0x0040u
#define NVMTL_ITEM393_DENY_DATA             0x0080u /* module DATA not text-representable */
#define NVMTL_ITEM393_DENY_SDK_REF          0x0100u /* descriptor references SDK DATA */

typedef struct {
    int32_t  md_index;
    int      md_in_range;
    uint32_t kind;              /* NVMTL_AIR_SEM_MD_* or 0 when out of range */
    uint32_t value_type_id;
    uint32_t value_id;
    int      value_in_range;
    uint32_t value_kind;
    uint32_t value_type_id_check;
    uint32_t const_index;
    int      const_in_range;
    uint32_t const_kind;
    uint32_t const_type_id;
    uint32_t const_bit_width;
    uint64_t const_bits;
    int64_t  const_signed;
    uint32_t const_executable;
    uint32_t const_record_code;
    int      resolves_i32;      /* owned i32 32-bit executable INTEGER/NULL constant */
    int32_t  i32_value;
    int      is_sdk_data;       /* metadata/value/const resolves to SDK Version DATA */
    int      is_sdk_data_md;    /* metadata index equals SDK DATA MD_VALUE index */
} nvmtl_item393_operand_t;

typedef struct {
    uint32_t ordinal;
    int32_t  descriptor_md;
    int      descriptor_in_range;
    uint32_t operand_count;
    nvmtl_item393_operand_t ops[NVMTL_ITEM393_MAX_RT_OPS];
    int      has_secondary;
    int      secondary_resolves_i32;
    uint32_t secondary_value;
    int      rt_index_resolves_i32;
    uint32_t rt_index_value;
    int      binding_ok;        /* ordinal == rt index (proven binding order) */
    int      type_name_is_float4;
    uint32_t type_id;
    uint32_t constant_refs_sdk; /* any operand resolves to SDK DATA */
} nvmtl_item393_rt_trace_t;

typedef struct {
    int      descriptor_rc;     /* NVMTL_AIR_DESCRIPTOR_* */
    int      structural_valid;
    int      consistency_ok;    /* independent trace agrees with parser */
    int      execution_permitted;
    int      rt_descriptor_permitted;
    int      secondary_operand_proven; /* 0: role unknown */
    int      any_sdk_data_operand;
    uint32_t deny_reasons;      /* NVMTL_ITEM393_DENY_* */
    uint32_t stage;
    uint32_t input_count;
    uint32_t output_count;
    uint32_t return_kind;
    uint32_t return_param_index;
    uint32_t return_type_id;
    uint32_t data_count;
    int      sdk_data_const;    /* constant index or -1 */
    uint32_t sdk_data_md;       /* metadata[] MD_VALUE index or NO_INDEX */
    uint32_t sdk_elem_count;
    uint64_t sdk_elements[NVMTL_AIR_DESCRIPTOR_MAX_DATA_ELEMENTS];
    uint32_t rt_count;
    nvmtl_item393_rt_trace_t rt[NVMTL_ITEM393_MAX_RT_OUTPUTS];
} nvmtl_item393_report_t;

/* Returns 0 on success (report always filled), negative on NULL argument. */
int nvmtl_item393_validate(const nvmtl_air_sem_module_t *mod,
                           nvmtl_item393_report_t *out);

const char *nvmtl_item393_deny_reasons_str(uint32_t reasons, char *buf,
                                           size_t cap);

#ifdef __cplusplus
}
#endif
#endif
