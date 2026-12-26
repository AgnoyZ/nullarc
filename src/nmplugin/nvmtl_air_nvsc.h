/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_nvsc.h - Item 323: shared on-memory NVSC (native strict compute /
 * graphics result) version-2 container layout. The strict compile adapter emits
 * it and the strict compute pipeline/capture loader consumes compute entries.
 * Fixed little-endian header followed by entry name, canonical AIR text and
 * native NIR/ACO ISA. No LLVM, Vulkan, device or environment dependency.
 */
#ifndef NVMTL_AIR_NVSC_H
#define NVMTL_AIR_NVSC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_AIR_NVSC_MAGIC          "NVSC"
#define NVMTL_AIR_NVSC_VERSION        2u
#define NVMTL_AIR_NVSC_HEADER_BYTES   640u

#define NVMTL_AIR_NVSC_NATIVE_COMPUTE  1u
#define NVMTL_AIR_NVSC_NATIVE_GRAPHICS 2u

#define NVMTL_AIR_NVSC_STAGE_COMPUTE  1u
#define NVMTL_AIR_NVSC_STAGE_VERTEX   2u
#define NVMTL_AIR_NVSC_STAGE_FRAGMENT 3u

#define NVMTL_AIR_NVSC_MAX_BUFFERS 8u
#define NVMTL_AIR_NVSC_MAX_SCALARS 8u
#define NVMTL_AIR_NVSC_MAX_SLOTS   8u
#define NVMTL_AIR_NVSC_MAX_PARAMS  8u
#define NVMTL_AIR_NVSC_MAX_ENTRY   63u

/* Match the guarded semantic decoder access encoding (0 none, 1 read,
 * 2 write, 3 read_write) without depending on the decoder header. */
#define NVMTL_AIR_NVSC_ACCESS_NONE       0u
#define NVMTL_AIR_NVSC_ACCESS_READ       1u
#define NVMTL_AIR_NVSC_ACCESS_WRITE      2u
#define NVMTL_AIR_NVSC_ACCESS_READ_WRITE 3u

#define NVMTL_AIR_NVSC_COMPUTE_MODE_CLASSIC    0u
#define NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS 1u

#define NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED      1u
#define NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT 2u

/* Header offsets (little endian). Fields 0..63 are the historical NVSC v1
 * header prefix; v2 appends the structured layout/summary fields and fixes the
 * header at NVMTL_AIR_NVSC_HEADER_BYTES. Every unused byte must be zero. */
#define NVMTL_AIR_NVSC_OFF_MAGIC              0u
#define NVMTL_AIR_NVSC_OFF_VERSION            4u
#define NVMTL_AIR_NVSC_OFF_STAGE              8u
#define NVMTL_AIR_NVSC_OFF_NATIVE_KIND        12u
#define NVMTL_AIR_NVSC_OFF_NATIVE_STATUS      16u
#define NVMTL_AIR_NVSC_OFF_ENTRY_LEN          20u
#define NVMTL_AIR_NVSC_OFF_ISA_LEN            24u
#define NVMTL_AIR_NVSC_OFF_TEXT_LEN           32u
#define NVMTL_AIR_NVSC_OFF_RSRC1              40u
#define NVMTL_AIR_NVSC_OFF_RSRC2              44u
#define NVMTL_AIR_NVSC_OFF_RSRC3              48u
#define NVMTL_AIR_NVSC_OFF_RSRC4              52u
#define NVMTL_AIR_NVSC_OFF_INSTRUCTIONS       56u
#define NVMTL_AIR_NVSC_OFF_ARG_ABI            60u
#define NVMTL_AIR_NVSC_OFF_WAVE_SIZE          64u
#define NVMTL_AIR_NVSC_OFF_EXEC_SIZE          68u
#define NVMTL_AIR_NVSC_OFF_VGPRS              72u
#define NVMTL_AIR_NVSC_OFF_SGPRS              76u
#define NVMTL_AIR_NVSC_OFF_LDS_BYTES          80u
#define NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE   84u
#define NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT    88u
#define NVMTL_AIR_NVSC_OFF_ARG_BUFFER_BYTES   92u
#define NVMTL_AIR_NVSC_OFF_N_BUFFERS          96u
#define NVMTL_AIR_NVSC_OFF_N_SCALARS          100u
#define NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS        104u
#define NVMTL_AIR_NVSC_OFF_LAYOUT_VALID       108u
#define NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS      112u
#define NVMTL_AIR_NVSC_OFF_RESERVED0          116u
#define NVMTL_AIR_NVSC_OFF_TG0                120u
#define NVMTL_AIR_NVSC_OFF_TG1                124u
#define NVMTL_AIR_NVSC_OFF_TG2                128u
#define NVMTL_AIR_NVSC_OFF_PARAM_COUNT        132u
#define NVMTL_AIR_NVSC_OFF_HAS_THREAD_POS     136u
#define NVMTL_AIR_NVSC_OFF_THREAD_POS_PARAM   140u
#define NVMTL_AIR_NVSC_OFF_COMPUTE_MODE       144u
#define NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT    148u
#define NVMTL_AIR_NVSC_OFF_BUFFER_PARAM       152u
#define NVMTL_AIR_NVSC_OFF_BUFFER_BINDING     184u
#define NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS      216u
#define NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE   248u
#define NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN  280u
#define NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS       312u
#define NVMTL_AIR_NVSC_OFF_SCALAR_PARAM       344u
#define NVMTL_AIR_NVSC_OFF_SCALAR_BINDING     376u
#define NVMTL_AIR_NVSC_OFF_SCALAR_BYTES       408u
#define NVMTL_AIR_NVSC_OFF_ARG_SLOTS          440u
#define NVMTL_AIR_NVSC_ARG_SLOT_BYTES         16u
#define NVMTL_AIR_NVSC_OFF_RESERVED_END       568u

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(NVMTL_AIR_NVSC_OFF_ARG_SLOTS +
                   NVMTL_AIR_NVSC_MAX_SLOTS * NVMTL_AIR_NVSC_ARG_SLOT_BYTES ==
                   NVMTL_AIR_NVSC_OFF_RESERVED_END,
               "NVSC arg slot table must end at the reserved region");
_Static_assert(NVMTL_AIR_NVSC_OFF_RESERVED_END <= NVMTL_AIR_NVSC_HEADER_BYTES,
               "NVSC fixed field region exceeds the header");
#endif

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_AIR_NVSC_H */
