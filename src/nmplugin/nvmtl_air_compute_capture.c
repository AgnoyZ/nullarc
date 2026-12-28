/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_compute_capture.c - Item 323 strict NVSC compute pipeline and
 * offline pre-submission capture/validation. Pure C11; no Vulkan, LLVM,
 * translator, dynamic loader, subprocess, device or environment access.
 */
#include "nvmtl_air_compute_capture.h"

#include "nvmtl_air_nir_loader.h"
#include "nvmtl_native_compute.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CAP_PIPELINE_MAGIC 0x43495033u /* "CIP3" */

static void cap_err(char *err, size_t err_len, const char *fmt, ...)
{
    if (!err || err_len == 0u) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_len, fmt, ap);
    va_end(ap);
}

static uint32_t cap_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t cap_get64(const uint8_t *p)
{
    uint64_t v = 0u;
    for (unsigned i = 0; i < 8u; i++) v |= (uint64_t)p[i] << (8u * i);
    return v;
}

static uint64_t cap_fnv1a64(const uint8_t *data, size_t len)
{
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ull;
    }
    return h;
}

static int cap_bare_name(const char *s)
{
    if (!s || !s[0]) return 0;
    const unsigned char c0 = (unsigned char)s[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z') || c0 == '_'))
        return 0;
    for (size_t i = 1; s[i]; i++) {
        const unsigned char c = (unsigned char)s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return 0;
    }
    return 1;
}

struct nvmtl_air_compute_pipeline {
    uint32_t magic;
    uint32_t refs;
    uint8_t *isa;
    nvmtl_air_compute_pipeline_info_t info;
    nullarc_air_nir_arg_slot slots[NVMTL_AIR_NVSC_MAX_SLOTS];
};

static void cap_pipeline_retain(nvmtl_air_compute_pipeline_t *p)
{
    if (p && p->magic == CAP_PIPELINE_MAGIC) p->refs++;
}

static void cap_pipeline_release(nvmtl_air_compute_pipeline_t *p)
{
    if (!p || p->magic != CAP_PIPELINE_MAGIC) return;
    if (p->refs > 0u) p->refs--;
    if (p->refs == 0u) {
        p->magic = 0u;
        free(p->isa);
        p->isa = NULL;
        free(p);
    }
}

static int cap_validate_summary_fields(const nvmtl_air_compute_pipeline_info_t *in,
                                       char *err, size_t err_len)
{
    if (in->param_count > NVMTL_AIR_NVSC_MAX_PARAMS) {
        cap_err(err, err_len, "NVSC param_count exceeds limit");
        return 0;
    }
    if (in->n_buffers == 0u || in->n_buffers > NVMTL_AIR_NVSC_MAX_BUFFERS ||
        in->n_scalars > NVMTL_AIR_NVSC_MAX_SCALARS ||
        in->n_buffers + in->n_scalars > in->param_count ||
        in->n_arg_slots != in->n_buffers + in->n_scalars ||
        in->n_arg_slots > NVMTL_AIR_NVSC_MAX_SLOTS) {
        cap_err(err, err_len, "NVSC buffer/scalar/param counts are inconsistent");
        return 0;
    }
    if (in->mode != NVMTL_AIR_NVSC_COMPUTE_MODE_CLASSIC &&
        in->mode != NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS) {
        cap_err(err, err_len, "NVSC compute mode is unknown");
        return 0;
    }
    uint32_t params_seen = 0u;
    for (uint32_t i = 0; i < in->n_buffers; i++) {
        const uint32_t pi = in->buffer_param_index[i];
        if (pi >= in->param_count || (params_seen & (1u << pi))) {
            cap_err(err, err_len, "NVSC buffer param index is invalid or duplicated");
            return 0;
        }
        params_seen |= 1u << pi;
        if (in->buffer_binding[i] >= NVMTL_AIR_COMPUTE_MAX_BINDINGS) {
            cap_err(err, err_len, "NVSC buffer binding is out of range");
            return 0;
        }
        for (uint32_t j = i + 1u; j < in->n_buffers; j++)
            if (in->buffer_binding[j] == in->buffer_binding[i]) {
                cap_err(err, err_len, "NVSC buffer bindings are duplicated");
                return 0;
            }
        if (in->buffer_access[i] < NVMTL_AIR_NVSC_ACCESS_READ ||
            in->buffer_access[i] > NVMTL_AIR_NVSC_ACCESS_READ_WRITE) {
            cap_err(err, err_len, "NVSC buffer access is invalid");
            return 0;
        }
        if (in->buffer_type_size[i] != 4u || in->buffer_type_align[i] < 4u ||
            (in->buffer_type_align[i] & (in->buffer_type_align[i] - 1u)) != 0u) {
            cap_err(err, err_len, "NVSC buffer type size/alignment must be 4 and a power of two >= 4");
            return 0;
        }
        if ((in->buffer_flags[i] & ~(uint32_t)(NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED |
                                               NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT)) != 0u ||
            (in->buffer_flags[i] & NVMTL_AIR_NVSC_BUFFER_FLAG_ACCESSED) == 0u) {
            cap_err(err, err_len, "NVSC buffer flags are invalid");
            return 0;
        }
    }
    for (uint32_t i = 0; i < in->n_scalars; i++) {
        const uint32_t pi = in->scalar_param_index[i];
        if (pi >= in->param_count || (params_seen & (1u << pi))) {
            cap_err(err, err_len, "NVSC scalar param index is invalid or duplicated");
            return 0;
        }
        params_seen |= 1u << pi;
        if (in->scalar_binding[i] >= NVMTL_AIR_COMPUTE_MAX_BINDINGS ||
            in->scalar_bytes[i] != 4u) {
            cap_err(err, err_len, "NVSC scalar binding/bytes is invalid");
            return 0;
        }
        for (uint32_t j = i + 1u; j < in->n_scalars; j++)
            if (in->scalar_binding[j] == in->scalar_binding[i]) {
                cap_err(err, err_len, "NVSC scalar bindings are duplicated");
                return 0;
            }
    }
    if (in->mode == NVMTL_AIR_NVSC_COMPUTE_MODE_BUFFER_OPS) {
        if (in->n_scalars != 0u || in->has_thread_position > 1u) {
            cap_err(err, err_len, "NVSC BUFFER_OPS summary is inconsistent");
            return 0;
        }
        if (in->has_thread_position) {
            const uint32_t tp = in->thread_position_param_index;
            if (tp >= in->param_count || (params_seen & (1u << tp))) {
                cap_err(err, err_len, "NVSC thread_position param index is invalid");
                return 0;
            }
            params_seen |= 1u << tp;
        } else if (in->thread_position_param_index != 0u) {
            cap_err(err, err_len, "NVSC thread_position param set without flag");
            return 0;
        }
        for (uint32_t i = 0; i < in->n_buffers; i++) {
            if ((in->buffer_flags[i] & NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT) &&
                !in->has_thread_position) {
                cap_err(err, err_len, "NVSC thread-extent buffer lacks thread_position");
                return 0;
            }
        }
    } else {
        if (in->has_thread_position != 0u || in->thread_position_param_index != 0u) {
            cap_err(err, err_len, "NVSC classic compute unexpectedly has thread_position");
            return 0;
        }
        for (uint32_t i = 0; i < in->n_buffers; i++) {
            if (in->buffer_access[i] != NVMTL_AIR_NVSC_ACCESS_READ ||
                (in->buffer_flags[i] & NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT)) {
                cap_err(err, err_len, "NVSC classic compute buffer access/flags are invalid");
                return 0;
            }
        }
    }
    const uint32_t all = (in->param_count == 32u) ? 0xFFFFFFFFu
                                                   : ((1u << in->param_count) - 1u);
    if (params_seen != all) {
        cap_err(err, err_len, "NVSC summary does not cover every parameter");
        return 0;
    }
    return 1;
}

int nvmtl_air_compute_pipeline_create(const uint8_t *nvsc, size_t nvsc_len,
                                      nvmtl_air_compute_pipeline_t **out,
                                      char *err, size_t err_len)
{
    if (out) *out = NULL;
    if (err && err_len) err[0] = 0;
    if (!nvsc || !out) {
        cap_err(err, err_len, "null NVSC input or output");
        return NVMTL_AIR_COMPUTE_ERR_ARG;
    }
    if (nvsc_len < NVMTL_AIR_NVSC_HEADER_BYTES ||
        nvsc_len > 64u * 1024u * 1024u) {
        cap_err(err, err_len, "NVSC container size is outside bounds");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_SIZE;
    }
    if (memcmp(nvsc + NVMTL_AIR_NVSC_OFF_MAGIC, NVMTL_AIR_NVSC_MAGIC, 4u) != 0) {
        cap_err(err, err_len, "NVSC magic mismatch");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_MAGIC;
    }
    if (cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_VERSION) != NVMTL_AIR_NVSC_VERSION) {
        cap_err(err, err_len, "NVSC version is unsupported");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_VERSION;
    }
    const uint32_t stage = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_STAGE);
    const uint32_t kind = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_NATIVE_KIND);
    if (stage != NVMTL_AIR_NVSC_STAGE_COMPUTE) {
        cap_err(err, err_len, "NVSC is not a compute entry");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_STAGE;
    }
    if (kind != NVMTL_AIR_NVSC_NATIVE_COMPUTE) {
        cap_err(err, err_len, "NVSC native kind is not compute");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_KIND;
    }
    if (cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_NATIVE_STATUS) != 0u) {
        cap_err(err, err_len, "NVSC native status is not OK");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD;
    }
    for (size_t i = NVMTL_AIR_NVSC_OFF_RESERVED_END;
         i < NVMTL_AIR_NVSC_HEADER_BYTES; i++) {
        if (nvsc[i] != 0u) {
            cap_err(err, err_len, "NVSC reserved header bytes are nonzero");
            return NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD;
        }
    }
    const uint32_t entry_len = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_ENTRY_LEN);
    const uint64_t isa_len64 = cap_get64(nvsc + NVMTL_AIR_NVSC_OFF_ISA_LEN);
    const uint64_t text_len64 = cap_get64(nvsc + NVMTL_AIR_NVSC_OFF_TEXT_LEN);
    if (entry_len == 0u || entry_len > NVMTL_AIR_COMPUTE_MAX_ENTRY ||
        isa_len64 == 0u || isa_len64 > 0xFFFFFFFFu ||
        (isa_len64 & 3u) != 0u ||
        text_len64 == 0u || text_len64 > 4095u) {
        cap_err(err, err_len, "NVSC entry/ISA/text length is invalid");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_SIZE;
    }
    if ((uint64_t)NVMTL_AIR_NVSC_HEADER_BYTES + entry_len >
            (uint64_t)nvsc_len ||
        (uint64_t)NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + text_len64 >
            (uint64_t)nvsc_len ||
        (uint64_t)NVMTL_AIR_NVSC_HEADER_BYTES + entry_len + text_len64 + isa_len64 !=
            (uint64_t)nvsc_len) {
        cap_err(err, err_len, "NVSC trailing sizes do not match the container");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_SIZE;
    }
    const size_t isa_len = (size_t)isa_len64;
    const size_t text_len = (size_t)text_len64;
    const uint8_t *entry_ptr = nvsc + NVMTL_AIR_NVSC_HEADER_BYTES;
    const uint8_t *text_ptr = entry_ptr + entry_len;
    const uint8_t *isa_ptr = text_ptr + text_len;
    for (size_t i = 0; i < entry_len; i++) {
        if (entry_ptr[i] == 0u || entry_ptr[i] < 0x21u || entry_ptr[i] > 0x7eu) {
            cap_err(err, err_len, "NVSC entry name has an unsafe byte");
            return NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD;
        }
    }
    char entry[NVMTL_AIR_COMPUTE_MAX_ENTRY + 1u];
    memcpy(entry, entry_ptr, entry_len);
    entry[entry_len] = 0;
    if (!cap_bare_name(entry)) {
        cap_err(err, err_len, "NVSC entry name is not a bare identifier");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD;
    }

    nvmtl_air_compute_pipeline_info_t info;
    memset(&info, 0, sizeof info);
    info.stage = stage;
    info.native_kind = kind;
    memcpy(info.entry_name, entry, sizeof entry);
    info.isa_bytes = (uint32_t)isa_len;
    info.instructions = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_INSTRUCTIONS);
    info.vgprs = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_VGPRS);
    info.sgprs = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_SGPRS);
    info.rsrc1 = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_RSRC1);
    info.rsrc2 = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_RSRC2);
    info.rsrc3 = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_RSRC3);
    info.wave_size = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_WAVE_SIZE);
    info.exec_size = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_EXEC_SIZE);
    info.lds_bytes = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_LDS_BYTES);
    info.scratch_bytes_per_wave = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_SCRATCH_PER_WAVE);
    info.user_sgpr_count = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_USER_SGPR_COUNT);
    info.arg_abi = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_ARG_ABI);
    info.arg_buffer_bytes = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_ARG_BUFFER_BYTES);
    info.layout_valid = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_LAYOUT_VALID);
    info.n_buffers = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_N_BUFFERS);
    info.n_scalars = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_N_SCALARS);
    info.n_arg_slots = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_N_ARG_SLOTS);
    info.tg[0] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_TG0);
    info.tg[1] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_TG1);
    info.tg[2] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_TG2);
    info.param_count = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_PARAM_COUNT);
    info.has_thread_position = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_HAS_THREAD_POS);
    info.thread_position_param_index = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_THREAD_POS_PARAM);
    info.mode = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_COMPUTE_MODE);

    if (cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_SUMMARY_PRESENT) != 1u) {
        cap_err(err, err_len, "NVSC compute summary is missing");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_SUMMARY;
    }
    if (cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_FEATURE_FLAGS) != 0u ||
        cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_RESERVED0) != 0u ||
        cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_RSRC4) != 0u) {
        cap_err(err, err_len, "NVSC compute feature/reserved fields are nonzero");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD;
    }
    if (info.wave_size != 32u) {
        cap_err(err, err_len, "NVSC compute is not Wave32");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_ISA;
    }
    if (info.lds_bytes != 0u || info.scratch_bytes_per_wave != 0u) {
        cap_err(err, err_len, "NVSC compute LDS/scratch is not supported by strict capture");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT;
    }
    if (info.layout_valid != 1u ||
        info.arg_abi != NULLARC_AIR_NIR_LAYOUT_DIRECT ||
        info.arg_buffer_bytes != 0u) {
        cap_err(err, err_len, "NVSC compute layout is not a validated direct ABI");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT;
    }
    if (info.instructions == 0u || (uint64_t)info.instructions > (uint64_t)isa_len / 4u ||
        (isa_len & 3u) != 0u || isa_len < 4u ||
        cap_get32(isa_ptr + isa_len - 4u) != 0xBFB00000u) {
        cap_err(err, err_len, "NVSC compute ISA failed the s_endpgm/size check");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_ISA;
    }
    if (info.tg[0] == 0u || info.tg[1] == 0u || info.tg[2] == 0u ||
        info.tg[0] > 1024u || info.tg[1] > 1024u || info.tg[2] > 1024u ||
        (uint64_t)info.tg[0] * info.tg[1] * info.tg[2] > 1024u) {
        cap_err(err, err_len, "NVSC compute workgroup size is invalid");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT;
    }

    for (uint32_t i = 0; i < NVMTL_AIR_NVSC_MAX_BUFFERS; i++) {
        info.buffer_param_index[i] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_PARAM + i * 4u);
        info.buffer_binding[i] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_BINDING + i * 4u);
        info.buffer_access[i] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_ACCESS + i * 4u);
        info.buffer_type_size[i] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_SIZE + i * 4u);
        info.buffer_type_align[i] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_TYPE_ALIGN + i * 4u);
        info.buffer_flags[i] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_BUFFER_FLAGS + i * 4u);
        if (i >= info.n_buffers &&
            (info.buffer_param_index[i] | info.buffer_binding[i] | info.buffer_access[i] |
             info.buffer_type_size[i] | info.buffer_type_align[i] | info.buffer_flags[i]) != 0u) {
            cap_err(err, err_len, "NVSC unused buffer summary entries must be zero");
            return NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD;
        }
    }
    for (uint32_t i = 0; i < NVMTL_AIR_NVSC_MAX_SCALARS; i++) {
        info.scalar_param_index[i] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_SCALAR_PARAM + i * 4u);
        info.scalar_binding[i] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_SCALAR_BINDING + i * 4u);
        info.scalar_bytes[i] = cap_get32(nvsc + NVMTL_AIR_NVSC_OFF_SCALAR_BYTES + i * 4u);
        if (i >= info.n_scalars &&
            (info.scalar_param_index[i] | info.scalar_binding[i] | info.scalar_bytes[i]) != 0u) {
            cap_err(err, err_len, "NVSC unused scalar summary entries must be zero");
            return NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD;
        }
    }
    if (!cap_validate_summary_fields(&info, err, err_len))
        return NVMTL_AIR_COMPUTE_ERR_NVSC_SUMMARY;

    nullarc_air_nir_arg_slot slots[NVMTL_AIR_NVSC_MAX_SLOTS];
    memset(slots, 0, sizeof slots);
    for (uint32_t k = 0; k < NVMTL_AIR_NVSC_MAX_SLOTS; k++) {
        const uint8_t *sp = nvsc + NVMTL_AIR_NVSC_OFF_ARG_SLOTS +
                            (size_t)k * NVMTL_AIR_NVSC_ARG_SLOT_BYTES;
        info.arg_slot_kind[k] = cap_get32(sp + 0u);
        info.arg_slot_index[k] = cap_get32(sp + 4u);
        info.arg_slot_offset[k] = cap_get32(sp + 8u);
        info.arg_slot_size[k] = cap_get32(sp + 12u);
        if (k >= info.n_arg_slots) {
            if ((info.arg_slot_kind[k] | info.arg_slot_index[k] |
                 info.arg_slot_offset[k] | info.arg_slot_size[k]) != 0u) {
                cap_err(err, err_len, "NVSC unused arg slot entries must be zero");
                return NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD;
            }
            continue;
        }
        slots[k].kind = info.arg_slot_kind[k];
        slots[k].index = info.arg_slot_index[k];
        slots[k].offset = info.arg_slot_offset[k];
        slots[k].size = info.arg_slot_size[k];
    }

    /* Direct USER_DATA layout must cover every word exactly once. */
    const uint32_t want_ud = info.n_buffers * 2u + info.n_scalars;
    if (want_ud == 0u || want_ud > NULLARC_AIR_NIR_MAX_USER_DATA ||
        info.user_sgpr_count != want_ud || info.n_arg_slots > NULLARC_AIR_NIR_MAX_SLOTS) {
        cap_err(err, err_len, "NVSC direct USER_DATA word count disagrees with layout");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT;
    }
    uint32_t seen_b = 0u, seen_s = 0u, used = 0u;
    for (uint32_t k = 0; k < info.n_arg_slots; k++) {
        const nullarc_air_nir_arg_slot *s = &slots[k];
        if (s->kind == NULLARC_AIR_NIR_SLOT_BUFFER) {
            if (s->index >= info.n_buffers || s->size != 2u ||
                (seen_b & (1u << s->index))) {
                cap_err(err, err_len, "NVSC arg slot buffer index/width is invalid");
                return NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT;
            }
            seen_b |= 1u << s->index;
        } else if (s->kind == NULLARC_AIR_NIR_SLOT_SCALAR) {
            if (s->index >= info.n_scalars || s->size != 1u ||
                (seen_s & (1u << s->index))) {
                cap_err(err, err_len, "NVSC arg slot scalar index/width is invalid");
                return NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT;
            }
            seen_s |= 1u << s->index;
        } else {
            cap_err(err, err_len, "NVSC arg slot kind is unsupported");
            return NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT;
        }
        if (s->offset + s->size > info.user_sgpr_count) {
            cap_err(err, err_len, "NVSC arg slot runs past USER_DATA");
            return NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT;
        }
        const uint32_t bits = ((1u << s->size) - 1u) << s->offset;
        if (used & bits) {
            cap_err(err, err_len, "NVSC arg slots overlap");
            return NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT;
        }
        used |= bits;
    }
    const uint32_t all_b = info.n_buffers ? ((1u << info.n_buffers) - 1u) : 0u;
    const uint32_t all_s = info.n_scalars ? ((1u << info.n_scalars) - 1u) : 0u;
    if (seen_b != all_b || seen_s != all_s || used != ((1u << info.user_sgpr_count) - 1u)) {
        cap_err(err, err_len, "NVSC USER_DATA layout has holes or missing arguments");
        return NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT;
    }

    nvmtl_air_compute_pipeline_t *p =
        (nvmtl_air_compute_pipeline_t *)calloc(1u, sizeof *p);
    if (!p) {
        cap_err(err, err_len, "out of memory allocating compute pipeline");
        return NVMTL_AIR_COMPUTE_ERR_NOMEM;
    }
    p->isa = (uint8_t *)malloc(isa_len);
    if (!p->isa) {
        free(p);
        cap_err(err, err_len, "out of memory copying compute ISA");
        return NVMTL_AIR_COMPUTE_ERR_NOMEM;
    }
    memcpy(p->isa, isa_ptr, isa_len);
    p->magic = CAP_PIPELINE_MAGIC;
    p->refs = 1u;
    info.isa_fnv1a64 = cap_fnv1a64(p->isa, isa_len);
    p->info = info;
    memcpy(p->slots, slots, sizeof slots);
    *out = p;
    return NVMTL_AIR_COMPUTE_OK;
}

void nvmtl_air_compute_pipeline_destroy(nvmtl_air_compute_pipeline_t *p)
{
    cap_pipeline_release(p);
}

int nvmtl_air_compute_pipeline_info(const nvmtl_air_compute_pipeline_t *p,
                                    nvmtl_air_compute_pipeline_info_t *out)
{
    if (!p || p->magic != CAP_PIPELINE_MAGIC || !out)
        return NVMTL_AIR_COMPUTE_ERR_ARG;
    *out = p->info;
    return NVMTL_AIR_COMPUTE_OK;
}

/* ---- Offline capture ---- */

typedef struct {
    int      used;
    uint64_t id;
    uint64_t base;
    uint64_t length;
    uint32_t app_live;
    uint32_t refs;
    int writable;
} cap_resource_t;

typedef struct {
    int      bound;
    uint64_t resource_id;
    uint64_t offset;
    uint64_t length;
    uint64_t base;
    uint64_t bound_length;
} cap_binding_t;

typedef struct {
    int      set;
    uint32_t length;
    uint8_t  data[16];
} cap_bytes_binding_t;

struct nvmtl_air_compute_capture {
    nvmtl_air_compute_pipeline_t *pipeline;
    cap_resource_t resources[NVMTL_AIR_COMPUTE_MAX_RESOURCES];
    cap_binding_t binds[NVMTL_AIR_COMPUTE_MAX_BINDINGS];
    cap_bytes_binding_t bytes[NVMTL_AIR_COMPUTE_MAX_BINDINGS];
    uint32_t dispatch_count;
    nvmtl_air_compute_dispatch_record_t records[NVMTL_AIR_COMPUTE_MAX_DISPATCHES];
    nvmtl_air_compute_pipeline_t *record_pipelines[NVMTL_AIR_COMPUTE_MAX_DISPATCHES];
};

static cap_resource_t *cap_resource_find(cap_resource_t *res, uint64_t id)
{
    for (uint32_t i = 0; i < NVMTL_AIR_COMPUTE_MAX_RESOURCES; i++) {
        if (res[i].used && res[i].id == id) return &res[i];
    }
    return NULL;
}

static const cap_resource_t *cap_resource_find_const(const cap_resource_t *res, uint64_t id)
{
    for (uint32_t i = 0; i < NVMTL_AIR_COMPUTE_MAX_RESOURCES; i++) {
        if (res[i].used && res[i].id == id) return &res[i];
    }
    return NULL;
}

static int cap_resource_live(const cap_resource_t *r)
{
    return r && r->used && (r->app_live || r->refs > 0u);
}

int nvmtl_air_compute_capture_create(nvmtl_air_compute_capture_t **out,
                                     char *err, size_t err_len)
{
    if (out) *out = NULL;
    if (err && err_len) err[0] = 0;
    if (!out) return NVMTL_AIR_COMPUTE_ERR_ARG;
    nvmtl_air_compute_capture_t *c =
        (nvmtl_air_compute_capture_t *)calloc(1u, sizeof *c);
    if (!c) {
        cap_err(err, err_len, "out of memory allocating capture");
        return NVMTL_AIR_COMPUTE_ERR_NOMEM;
    }
    *out = c;
    return NVMTL_AIR_COMPUTE_OK;
}

void nvmtl_air_compute_capture_destroy(nvmtl_air_compute_capture_t *c)
{
    if (!c) return;
    for (uint32_t i = 0; i < NVMTL_AIR_COMPUTE_MAX_DISPATCHES; i++) {
        if (c->record_pipelines[i]) {
            cap_pipeline_release(c->record_pipelines[i]);
            c->record_pipelines[i] = NULL;
        }
    }
    if (c->pipeline) {
        cap_pipeline_release(c->pipeline);
        c->pipeline = NULL;
    }
    memset(c, 0, sizeof *c);
    free(c);
}

int nvmtl_air_compute_capture_resource_add(nvmtl_air_compute_capture_t *c,
                                           uint64_t id, uint64_t base, uint64_t length)
{
    return nvmtl_air_compute_capture_resource_add_access(c, id, base, length, 1);
}

int nvmtl_air_compute_capture_resource_add_access(nvmtl_air_compute_capture_t *c,
                                                  uint64_t id, uint64_t base,
                                                  uint64_t length, int writable)
{
    if (!c || !id || !base || !length || (writable != 0 && writable != 1)) return NVMTL_AIR_COMPUTE_ERR_ARG;
    cap_resource_t *r = cap_resource_find(c->resources, id);
    if (r) {
        if (!cap_resource_live(r))
            return NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIFETIME;
        if (r->base != base || r->length != length || r->writable != writable)
            return NVMTL_AIR_COMPUTE_ERR_RESOURCE;
        r->app_live = 1u;
        return NVMTL_AIR_COMPUTE_OK;
    }
    for (uint32_t i = 0; i < NVMTL_AIR_COMPUTE_MAX_RESOURCES; i++) {
        if (!c->resources[i].used) {
            memset(&c->resources[i], 0, sizeof c->resources[i]);
            c->resources[i].used = 1;
            c->resources[i].id = id;
            c->resources[i].base = base;
            c->resources[i].length = length;
            c->resources[i].app_live = 1u;
            c->resources[i].refs = 0u;
            c->resources[i].writable = writable;
            return NVMTL_AIR_COMPUTE_OK;
        }
    }
    return NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIMIT;
}

int nvmtl_air_compute_capture_resource_release(nvmtl_air_compute_capture_t *c,
                                               uint64_t id)
{
    if (!c || !id) return NVMTL_AIR_COMPUTE_ERR_ARG;
    cap_resource_t *r = cap_resource_find(c->resources, id);
    if (!r) return NVMTL_AIR_COMPUTE_ERR_RESOURCE;
    if (!r->app_live) return NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIFETIME;
    r->app_live = 0u;
    return NVMTL_AIR_COMPUTE_OK;
}

int nvmtl_air_compute_capture_resource_refs(const nvmtl_air_compute_capture_t *c,
                                            uint64_t id, uint32_t *out_refs)
{
    if (out_refs) *out_refs = 0u;
    if (!c || !out_refs || !id) return NVMTL_AIR_COMPUTE_ERR_ARG;
    const cap_resource_t *r = cap_resource_find_const(c->resources, id);
    if (!r) return NVMTL_AIR_COMPUTE_ERR_RESOURCE;
    *out_refs = r->refs;
    return NVMTL_AIR_COMPUTE_OK;
}

int nvmtl_air_compute_capture_set_pipeline(nvmtl_air_compute_capture_t *c,
                                           nvmtl_air_compute_pipeline_t *p)
{
    if (!c || !p || p->magic != CAP_PIPELINE_MAGIC)
        return NVMTL_AIR_COMPUTE_ERR_PIPELINE;
    cap_pipeline_retain(p);
    if (c->pipeline) cap_pipeline_release(c->pipeline);
    c->pipeline = p;
    return NVMTL_AIR_COMPUTE_OK;
}

int nvmtl_air_compute_capture_bind_buffer(nvmtl_air_compute_capture_t *c,
                                          uint32_t index, uint64_t resource_id,
                                          uint64_t offset, uint64_t length)
{
    if (!c || index >= NVMTL_AIR_COMPUTE_MAX_BINDINGS) return NVMTL_AIR_COMPUTE_ERR_BIND_INDEX;
    cap_resource_t *r = cap_resource_find(c->resources, resource_id);
    if (!r) return NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME;
    if (length != 0u && length != r->length) return NVMTL_AIR_COMPUTE_ERR_BIND_BOUNDS;
    if (offset > r->length) return NVMTL_AIR_COMPUTE_ERR_BIND_BOUNDS;
    return nvmtl_air_compute_capture_bind_buffer_range(c, index, resource_id, offset, r->length - offset);
}

int nvmtl_air_compute_capture_bind_buffer_range(nvmtl_air_compute_capture_t *c,
                                                uint32_t index, uint64_t resource_id,
                                                uint64_t offset, uint64_t bound_length)
{
    if (!c || index >= NVMTL_AIR_COMPUTE_MAX_BINDINGS)
        return NVMTL_AIR_COMPUTE_ERR_BIND_INDEX;
    cap_resource_t *r = cap_resource_find(c->resources, resource_id);
    if (!r) return NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME;
    if (!cap_resource_live(r))
        return NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME;
    if (offset > r->length || bound_length > r->length - offset || bound_length == 0u) return NVMTL_AIR_COMPUTE_ERR_BIND_BOUNDS;
    if ((offset & 3u) != 0u) return NVMTL_AIR_COMPUTE_ERR_BIND_ALIGN;
    cap_binding_t *b = &c->binds[index];
    if (b->bound) {
        cap_resource_t *old = cap_resource_find(c->resources, b->resource_id);
        if (old && old->refs > 0u) old->refs--;
    }
    b->bound = 1;
    b->resource_id = resource_id;
    b->offset = offset;
    b->length = r->length;
    b->base = r->base;
    b->bound_length = bound_length;
    r->refs++;
    return NVMTL_AIR_COMPUTE_OK;
}

int nvmtl_air_compute_capture_unbind_buffer(nvmtl_air_compute_capture_t *c,
                                            uint32_t index)
{
    if (!c || index >= NVMTL_AIR_COMPUTE_MAX_BINDINGS)
        return NVMTL_AIR_COMPUTE_ERR_BIND_INDEX;
    cap_binding_t *b = &c->binds[index];
    if (b->bound) {
        cap_resource_t *r = cap_resource_find(c->resources, b->resource_id);
        if (r && r->refs > 0u) r->refs--;
        memset(b, 0, sizeof *b);
    }
    return NVMTL_AIR_COMPUTE_OK;
}

int nvmtl_air_compute_capture_set_bytes(nvmtl_air_compute_capture_t *c,
                                        uint32_t index, const void *bytes,
                                        uint32_t length)
{
    if (!c || index >= NVMTL_AIR_COMPUTE_MAX_BINDINGS || !bytes ||
        length == 0u || length > 16u)
        return NVMTL_AIR_COMPUTE_ERR_ARG;
    cap_bytes_binding_t *b = &c->bytes[index];
    memset(b, 0, sizeof *b);
    b->set = 1;
    b->length = length;
    memcpy(b->data, bytes, length);
    return NVMTL_AIR_COMPUTE_OK;
}

int nvmtl_air_compute_capture_unset_bytes(nvmtl_air_compute_capture_t *c,
                                          uint32_t index)
{
    if (!c || index >= NVMTL_AIR_COMPUTE_MAX_BINDINGS)
        return NVMTL_AIR_COMPUTE_ERR_ARG;
    memset(&c->bytes[index], 0, sizeof c->bytes[index]);
    return NVMTL_AIR_COMPUTE_OK;
}

static int cap_mul_u64(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0u && b > UINT64_MAX / a) return 0;
    *out = a * b;
    return 1;
}

int nvmtl_air_compute_capture_dispatch(nvmtl_air_compute_capture_t *c,
                                       const uint32_t grid[3], const uint32_t tg[3],
                                       char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c || !grid || !tg) {
        cap_err(err, err_len, "null capture/grid/threadgroup argument");
        return NVMTL_AIR_COMPUTE_ERR_ARG;
    }
    nvmtl_air_compute_pipeline_t *p = c->pipeline;
    if (!p || p->magic != CAP_PIPELINE_MAGIC) {
        cap_err(err, err_len, "dispatch has no valid strict compute pipeline state");
        return NVMTL_AIR_COMPUTE_ERR_NO_PIPELINE;
    }
    if (c->dispatch_count >= NVMTL_AIR_COMPUTE_MAX_DISPATCHES) {
        cap_err(err, err_len, "capture dispatch table is full");
        return NVMTL_AIR_COMPUTE_ERR_CAPTURE_FULL;
    }
    for (uint32_t i = 0; i < 3u; i++) {
        if (grid[i] == 0u || tg[i] == 0u) {
            cap_err(err, err_len, "dispatch grid and threadgroup dimensions must be nonzero");
            return NVMTL_AIR_COMPUTE_ERR_DISPATCH_GRID;
        }
    }
    if (tg[0] != p->info.tg[0] || tg[1] != p->info.tg[1] || tg[2] != p->info.tg[2]) {
        cap_err(err, err_len, "dispatch threadgroup size %ux%ux%u disagrees with compiled %ux%ux%u",
                tg[0], tg[1], tg[2], p->info.tg[0], p->info.tg[1], p->info.tg[2]);
        return NVMTL_AIR_COMPUTE_ERR_DISPATCH_TG;
    }
    if (p->info.has_thread_position &&
        (grid[1] != 1u || grid[2] != 1u || tg[1] != 1u || tg[2] != 1u)) {
        cap_err(err, err_len,
                "thread_position_in_grid scalar subset requires a one-dimensional grid/threadgroup");
        return NVMTL_AIR_COMPUTE_ERR_DISPATCH_GRID;
    }
    uint64_t x_threads = 0u, total = 0u;
    if (!cap_mul_u64(grid[0], tg[0], &x_threads) || x_threads > UINT32_MAX ||
        !cap_mul_u64(grid[0], tg[0], &total) ||
        !cap_mul_u64(total, grid[1], &total) ||
        !cap_mul_u64(total, grid[2], &total) ||
        !cap_mul_u64(total, tg[1], &total) ||
        !cap_mul_u64(total, tg[2], &total)) {
        cap_err(err, err_len, "dispatch thread count overflows");
        return NVMTL_AIR_COMPUTE_ERR_DISPATCH_GRID;
    }
    uint64_t want_t = 1u;
    for (uint32_t i = 0; i < 3u; i++) {
        if (!cap_mul_u64(want_t, tg[i], &want_t) || want_t > 1024u) {
            cap_err(err, err_len, "dispatch threadgroup exceeds the 1024-invocation limit");
            return NVMTL_AIR_COMPUTE_ERR_DISPATCH_TG;
        }
    }

    nvmtl_air_compute_dispatch_record_t rec;
    memset(&rec, 0, sizeof rec);
    rec.grid[0] = grid[0]; rec.grid[1] = grid[1]; rec.grid[2] = grid[2];
    rec.tg[0] = tg[0]; rec.tg[1] = tg[1]; rec.tg[2] = tg[2];
    rec.x_threads = x_threads;
    rec.total_threads = total;
    rec.pipeline = p->info;
    rec.buffer_count = p->info.n_buffers;
    rec.scalar_count = p->info.n_scalars;

    for (uint32_t i = 0; i < p->info.n_buffers; i++) {
        const uint32_t idx = p->info.buffer_binding[i];
        if (idx >= NVMTL_AIR_COMPUTE_MAX_BINDINGS || !c->binds[idx].bound) {
            cap_err(err, err_len, "buffer %u (Metal binding %u) is not bound", i, idx);
            return NVMTL_AIR_COMPUTE_ERR_BIND_UNBOUND;
        }
        const cap_binding_t *b = &c->binds[idx];
        const cap_resource_t *r = cap_resource_find_const(c->resources, b->resource_id);
        if (!cap_resource_live(r) || b->length != r->length || b->base != r->base) {
            cap_err(err, err_len, "bound buffer %u resource lifetime is not live", i);
            return NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME;
        }
        if (p->info.buffer_access[i] != NVMTL_AIR_NVSC_ACCESS_READ && !r->writable) {
            cap_err(err, err_len, "buffer %u resource %llu is not writable", i, (unsigned long long)b->resource_id);
            return NVMTL_AIR_COMPUTE_ERR_WRITE_PERMISSION;
        }
        const uint64_t align = p->info.buffer_type_align[i];
        if (align == 0u || (align & (align - 1u)) != 0u || b->base > UINT64_MAX - b->offset ||
            ((b->base + b->offset) % align) != 0u || ((b->base + b->offset) & 3u) != 0u) {
            cap_err(err, err_len, "buffer %u offset %llu is not aligned to %llu",
                    i, (unsigned long long)b->offset, (unsigned long long)align);
            return NVMTL_AIR_COMPUTE_ERR_BIND_ALIGN;
        }
        uint64_t required = p->info.buffer_type_size[i];
        if (p->info.buffer_flags[i] & NVMTL_AIR_NVSC_BUFFER_FLAG_THREAD_EXTENT) {
            if (!cap_mul_u64(total, p->info.buffer_type_size[i], &required)) {
                cap_err(err, err_len, "buffer %u required byte range overflows", i);
                return NVMTL_AIR_COMPUTE_ERR_DISPATCH_BOUNDS;
            }
        }
        if (b->offset > b->length || b->bound_length > b->length - b->offset ||
            required > b->bound_length) {
            cap_err(err, err_len,
                    "buffer %u range [%llu,+%llu) exceeds bound length %llu",
                    i, (unsigned long long)b->offset,
                    (unsigned long long)required, (unsigned long long)b->bound_length);
            return NVMTL_AIR_COMPUTE_ERR_DISPATCH_BOUNDS;
        }
        if (b->base > UINT64_MAX - b->offset ||
            required > UINT64_MAX - (b->base + b->offset)) {
            cap_err(err, err_len, "buffer %u capture range overflows", i);
            return NVMTL_AIR_COMPUTE_ERR_BIND_BOUNDS;
        }
        uint64_t va = 0u;
        if (!cap_mul_u64(1u, b->base, &va) || va > UINT64_MAX - b->offset) {
            cap_err(err, err_len, "buffer %u capture address overflows", i);
            return NVMTL_AIR_COMPUTE_ERR_BIND_BOUNDS;
        }
        rec.buffer_resource_id[i] = b->resource_id;
        rec.buffer_base[i] = b->base;
        rec.buffer_offset[i] = b->offset;
        rec.buffer_length[i] = b->length;
        rec.buffer_required[i] = required;
        rec.buffer_bound_length[i] = b->bound_length;
        rec.buffer_binding[i] = idx;
        rec.buffer_access[i] = p->info.buffer_access[i];
        rec.buffer_flags[i] = p->info.buffer_flags[i];
    }
    for (uint32_t i = 0; i < p->info.n_buffers; i++) {
        const uint64_t a0 = rec.buffer_base[i] + rec.buffer_offset[i];
        const uint64_t a1 = a0 + rec.buffer_required[i];
        for (uint32_t j = 0; j < p->info.n_buffers; j++) {
            if (i == j) continue;
            const uint64_t b0 = rec.buffer_base[j] + rec.buffer_offset[j];
            const uint64_t b1 = b0 + rec.buffer_required[j];
            if ((p->info.buffer_access[j] != NVMTL_AIR_NVSC_ACCESS_READ ||
                 p->info.buffer_access[i] != NVMTL_AIR_NVSC_ACCESS_READ) &&
                rec.buffer_required[i] <= UINT64_MAX - a0 &&
                rec.buffer_required[j] <= UINT64_MAX - b0 && a0 < b1 && b0 < a1) {
                cap_err(err, err_len, "buffer %u overlaps writable binding %u", i, j);
                return NVMTL_AIR_COMPUTE_ERR_BIND_ALIAS;
            }
        }
    }
    for (uint32_t i = 0; i < p->info.n_scalars; i++) {
        const uint32_t idx = p->info.scalar_binding[i];
        if (idx >= NVMTL_AIR_COMPUTE_MAX_BINDINGS || !c->bytes[idx].set) {
            cap_err(err, err_len, "scalar %u (Metal binding %u) bytes are not set", i, idx);
            return NVMTL_AIR_COMPUTE_ERR_SCALAR_MISSING;
        }
        if (c->bytes[idx].length != p->info.scalar_bytes[i]) {
            cap_err(err, err_len, "scalar %u bytes length %u disagrees with %u",
                    i, c->bytes[idx].length, p->info.scalar_bytes[i]);
            return NVMTL_AIR_COMPUTE_ERR_SCALAR_BYTES;
        }
        rec.scalar_binding[i] = idx;
        rec.scalar_value[i] = (uint32_t)c->bytes[idx].data[0] |
                              ((uint32_t)c->bytes[idx].data[1] << 8) |
                              ((uint32_t)c->bytes[idx].data[2] << 16) |
                              ((uint32_t)c->bytes[idx].data[3] << 24);
    }

    /* Reuse the real native dispatch preparation and PM4 packet-walk gate
     * with a capture-only ISA placement placeholder. No transport/submission
     * occurs here and the placeholder is never handed to any device. */
    nvmtl_air_nir_compiled compiled;
    memset(&compiled, 0, sizeof compiled);
    compiled.isa = p->isa;
    compiled.isa_bytes = p->info.isa_bytes;
    compiled.instructions = p->info.instructions;
    compiled.vgprs = p->info.vgprs;
    compiled.sgprs = p->info.sgprs;
    compiled.lds_bytes = p->info.lds_bytes;
    compiled.rsrc1 = p->info.rsrc1;
    compiled.rsrc2 = p->info.rsrc2;
    compiled.rsrc3 = p->info.rsrc3;
    compiled.wave_size = p->info.wave_size;
    compiled.exec_size = p->info.exec_size;
    compiled.scratch_bytes_per_wave = p->info.scratch_bytes_per_wave;
    compiled.user_sgpr_count = p->info.user_sgpr_count;
    compiled.arg_abi = p->info.arg_abi;
    compiled.arg_buffer_bytes = p->info.arg_buffer_bytes;
    compiled.n_buffers = p->info.n_buffers;
    compiled.n_scalars = p->info.n_scalars;
    compiled.n_arg_slots = p->info.n_arg_slots;
    for (uint32_t k = 0; k < p->info.n_arg_slots && k < NULLARC_AIR_NIR_MAX_SLOTS; k++)
        compiled.arg_slots[k] = p->slots[k];
    compiled.layout_valid = p->info.layout_valid;
    for (uint32_t i = 0; i < p->info.n_buffers; i++) {
        compiled.buffer_binding[i] = p->info.buffer_binding[i];
        compiled.buffer_type_size[i] = p->info.buffer_type_size[i];
        compiled.buffer_type_align[i] = p->info.buffer_type_align[i];
    }
    for (uint32_t i = 0; i < p->info.n_scalars; i++) {
        compiled.scalar_binding[i] = p->info.scalar_binding[i];
        compiled.scalar_bytes[i] = p->info.scalar_bytes[i];
    }
    compiled.tg[0] = p->info.tg[0];
    compiled.tg[1] = p->info.tg[1];
    compiled.tg[2] = p->info.tg[2];

    nvmtl_air_nir_bindings bindings;
    memset(&bindings, 0, sizeof bindings);
    bindings.n_buffers = p->info.n_buffers;
    for (uint32_t i = 0; i < p->info.n_buffers; i++)
        bindings.buffer_va[i] = rec.buffer_base[i] + rec.buffer_offset[i];
    bindings.n_scalars = p->info.n_scalars;
    for (uint32_t i = 0; i < p->info.n_scalars; i++)
        bindings.scalar[i] = rec.scalar_value[i];
    bindings.isa_gpu_va = NVMTL_AIR_COMPUTE_CAPTURE_ISA_VA;
    bindings.grid[0] = grid[0]; bindings.grid[1] = grid[1]; bindings.grid[2] = grid[2];
    bindings.tg[0] = tg[0]; bindings.tg[1] = tg[1]; bindings.tg[2] = tg[2];
    bindings.resource_limits = 0u;
    bindings.nn_shader = 0;

    char perr[NULLARC_AIR_NIR_DIAG_MAX];
    perr[0] = 0;
    nvmtl_pm4_stage1c_dispatch prep;
    nvmtl_pm4_status pst = nvmtl_air_nir_prepare_dispatch(&compiled, &bindings, &prep,
                                                          perr, sizeof perr);
    if (pst != NVMTL_PM4_OK) {
        cap_err(err, err_len, "native dispatch preparation refused: %s",
                perr[0] ? perr : nvmtl_pm4_status_name(pst));
        return NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP;
    }
    rec.n_user_data = prep.n_user_data;
    memcpy(rec.user_data, prep.user_data, sizeof rec.user_data);
    size_t out_dwords = 0u;
    perr[0] = 0;
    pst = nvmtl_native_air_emit_ib(&compiled, &bindings, rec.pm4_ib,
                                   NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS, &out_dwords,
                                   perr, sizeof perr);
    if (pst != NVMTL_PM4_OK || out_dwords == 0u ||
        out_dwords > NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS) {
        cap_err(err, err_len, "native PM4 command capture refused: %s",
                perr[0] ? perr : nvmtl_pm4_status_name(pst));
        return NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP;
    }
    rec.pm4_status = pst;
    rec.pm4_dwords = (uint32_t)out_dwords;

    /* Pin every dispatched buffer and the pipeline for the command lifetime. */
    for (uint32_t i = 0; i < p->info.n_buffers; i++) {
        cap_resource_t *r = cap_resource_find(c->resources, rec.buffer_resource_id[i]);
        if (!r) return NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME;
        r->refs++;
    }
    cap_pipeline_retain(p);
    const uint32_t at = c->dispatch_count;
    c->records[at] = rec;
    c->record_pipelines[at] = p;
    c->dispatch_count++;
    return NVMTL_AIR_COMPUTE_OK;
}

int nvmtl_air_compute_capture_dispatch_threads(nvmtl_air_compute_capture_t *c,
                                               const uint32_t threads[3],
                                               const uint32_t tg[3],
                                               char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c || !threads || !tg) return NVMTL_AIR_COMPUTE_ERR_ARG;
    for (uint32_t i = 0; i < 3u; i++) {
        if (threads[i] == 0u || tg[i] == 0u || (threads[i] % tg[i]) != 0u) {
            cap_err(err, err_len,
                    "dispatchThreads requires nonzero threadsPerThreadgroup dividing each dimension");
            return NVMTL_AIR_COMPUTE_ERR_DISPATCH_TG;
        }
    }
    uint32_t grid[3];
    for (uint32_t i = 0; i < 3u; i++) grid[i] = threads[i] / tg[i];
    return nvmtl_air_compute_capture_dispatch(c, grid, tg, err, err_len);
}

int nvmtl_air_compute_capture_validate(const nvmtl_air_compute_capture_t *c,
                                       char *err, size_t err_len)
{
    if (err && err_len) err[0] = 0;
    if (!c) return NVMTL_AIR_COMPUTE_ERR_ARG;
    if (c->dispatch_count == 0u) {
        cap_err(err, err_len, "strict AIR capture has no dispatch to validate");
        return NVMTL_AIR_COMPUTE_ERR_CAPTURE_EMPTY;
    }
    for (uint32_t d = 0; d < c->dispatch_count; d++) {
        const nvmtl_air_compute_dispatch_record_t *r = &c->records[d];
        const nvmtl_air_compute_pipeline_t *p = c->record_pipelines[d];
        if (!p || p->magic != CAP_PIPELINE_MAGIC || p->refs == 0u) {
            cap_err(err, err_len, "dispatch %u pipeline lifetime is not live", d);
            return NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME;
        }
        if (r->pm4_status != NVMTL_PM4_OK || r->pm4_dwords == 0u ||
            r->pm4_dwords > NVMTL_AIR_COMPUTE_MAX_PM4_DWORDS) {
            cap_err(err, err_len, "dispatch %u PM4 capture is incomplete", d);
            return NVMTL_AIR_COMPUTE_ERR_CAPTURE_INVALID;
        }
        if (r->pipeline.isa_fnv1a64 != p->info.isa_fnv1a64 ||
            r->pipeline.isa_bytes != p->info.isa_bytes ||
            strcmp(r->pipeline.entry_name, p->info.entry_name) != 0) {
            cap_err(err, err_len, "dispatch %u pipeline identity changed", d);
            return NVMTL_AIR_COMPUTE_ERR_CAPTURE_INVALID;
        }
        if (r->pipeline.wave_size != 32u || r->pipeline.isa_bytes < 4u) {
            cap_err(err, err_len, "dispatch %u pipeline ISA is not Wave32", d);
            return NVMTL_AIR_COMPUTE_ERR_CAPTURE_INVALID;
        }
        for (uint32_t i = 0; i < r->buffer_count; i++) {
            const cap_resource_t *res =
                cap_resource_find_const(c->resources, r->buffer_resource_id[i]);
            if (!cap_resource_live(res) || res->refs == 0u) {
                cap_err(err, err_len, "dispatch %u buffer %u resource lifetime expired", d, i);
                return NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME;
            }
            if (r->buffer_offset[i] > r->buffer_length[i] ||
                r->buffer_offset[i] > r->buffer_length[i] ||
                r->buffer_required[i] > r->buffer_bound_length[i] ||
                r->buffer_bound_length[i] > r->buffer_length[i] - r->buffer_offset[i]) {
                cap_err(err, err_len, "dispatch %u buffer %u bounds are invalid", d, i);
                return NVMTL_AIR_COMPUTE_ERR_DISPATCH_BOUNDS;
            }
        }
    }
    return NVMTL_AIR_COMPUTE_OK;
}

uint32_t nvmtl_air_compute_capture_dispatch_count(const nvmtl_air_compute_capture_t *c)
{
    return c ? c->dispatch_count : 0u;
}

int nvmtl_air_compute_capture_dispatch_record(const nvmtl_air_compute_capture_t *c,
                                              uint32_t index,
                                              nvmtl_air_compute_dispatch_record_t *out)
{
    if (!c || !out || index >= c->dispatch_count)
        return NVMTL_AIR_COMPUTE_ERR_ARG;
    *out = c->records[index];
    return NVMTL_AIR_COMPUTE_OK;
}

const char *nvmtl_air_compute_status_str(int status)
{
    switch (status) {
    case NVMTL_AIR_COMPUTE_OK: return "ok";
    case NVMTL_AIR_COMPUTE_ERR_ARG: return "invalid argument";
    case NVMTL_AIR_COMPUTE_ERR_NOMEM: return "out of memory";
    case NVMTL_AIR_COMPUTE_ERR_NVSC_MAGIC: return "nvsc magic mismatch";
    case NVMTL_AIR_COMPUTE_ERR_NVSC_VERSION: return "nvsc version unsupported";
    case NVMTL_AIR_COMPUTE_ERR_NVSC_STAGE: return "nvsc not compute";
    case NVMTL_AIR_COMPUTE_ERR_NVSC_KIND: return "nvsc kind not compute";
    case NVMTL_AIR_COMPUTE_ERR_NVSC_SIZE: return "nvsc size invalid";
    case NVMTL_AIR_COMPUTE_ERR_NVSC_FIELD: return "nvsc field invalid";
    case NVMTL_AIR_COMPUTE_ERR_NVSC_ISA: return "nvsc isa invalid";
    case NVMTL_AIR_COMPUTE_ERR_NVSC_LAYOUT: return "nvsc layout invalid";
    case NVMTL_AIR_COMPUTE_ERR_NVSC_SUMMARY: return "nvsc summary invalid";
    case NVMTL_AIR_COMPUTE_ERR_PIPELINE: return "invalid pipeline";
    case NVMTL_AIR_COMPUTE_ERR_NO_PIPELINE: return "no pipeline set";
    case NVMTL_AIR_COMPUTE_ERR_RESOURCE: return "resource mismatch";
    case NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIFETIME: return "resource lifetime invalid";
    case NVMTL_AIR_COMPUTE_ERR_RESOURCE_LIMIT: return "resource table full";
    case NVMTL_AIR_COMPUTE_ERR_BIND_INDEX: return "binding index out of range";
    case NVMTL_AIR_COMPUTE_ERR_BIND_UNBOUND: return "required buffer unbound";
    case NVMTL_AIR_COMPUTE_ERR_BIND_ALIGN: return "binding offset misaligned";
    case NVMTL_AIR_COMPUTE_ERR_BIND_BOUNDS: return "binding range invalid";
    case NVMTL_AIR_COMPUTE_ERR_BIND_LIFETIME: return "binding resource lifetime invalid";
    case NVMTL_AIR_COMPUTE_ERR_SCALAR_MISSING: return "scalar bytes missing";
    case NVMTL_AIR_COMPUTE_ERR_SCALAR_BYTES: return "scalar bytes mismatch";
    case NVMTL_AIR_COMPUTE_ERR_DISPATCH_GRID: return "dispatch grid invalid";
    case NVMTL_AIR_COMPUTE_ERR_DISPATCH_TG: return "dispatch threadgroup invalid";
    case NVMTL_AIR_COMPUTE_ERR_DISPATCH_BOUNDS: return "dispatch buffer bounds exceeded";
    case NVMTL_AIR_COMPUTE_ERR_DISPATCH_PREP: return "native dispatch preparation refused";
    case NVMTL_AIR_COMPUTE_ERR_DISPATCH_LIMIT: return "dispatch limit exceeded";
    case NVMTL_AIR_COMPUTE_ERR_CAPTURE_FULL: return "capture full";
    case NVMTL_AIR_COMPUTE_ERR_CAPTURE_EMPTY: return "capture empty";
    case NVMTL_AIR_COMPUTE_ERR_CAPTURE_INVALID: return "capture invalid";
    case NVMTL_AIR_COMPUTE_ERR_WRITE_PERMISSION: return "resource is not writable";
    case NVMTL_AIR_COMPUTE_ERR_BIND_ALIAS: return "writable buffer ranges overlap";
    default: return "unknown";
    }
}
