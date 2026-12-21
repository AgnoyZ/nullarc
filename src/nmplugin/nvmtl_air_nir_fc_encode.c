/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_air_nir_fc_encode.c - Wave 10 (W10-NM3, Item 233): Metal function constant encoder + canonical hash.
 * Pure C11, no allocation, no I/O, no device. Uses the self-contained SHA-256 helper in nvmtl_native_isa_cache.
 */
#include "nvmtl_air_nir_fc_encode.h"

#include <stdio.h>
#include <string.h>

/* Status codes (NVMTL_AIR_NIR_OK / NVMTL_AIR_NIR_ERR_*) and the MTLDataType conversion helper prototypes. */
#include "nvmtl_air_nir_loader.h"
#include "nvmtl_native_isa_cache.h"

static void fce_set_err(char *err, size_t err_len, const char *msg)
{
    if (!err || !err_len)
        return;
    if (!msg)
        msg = "";
    size_t n = strlen(msg);
    if (n >= err_len)
        n = err_len - 1u;
    memcpy(err, msg, n);
    err[n] = 0;
}

static int fce_fail(char *err, size_t err_len, const char *msg)
{
    fce_set_err(err, err_len, msg);
    return NVMTL_AIR_NIR_ERR_UNSUPPORTED;
}

static int fce_append(char *buf, size_t cap, size_t *pos, const char *s)
{
    const size_t n = strlen(s);
    if (*pos + n >= cap)
        return -1;
    memcpy(buf + *pos, s, n);
    *pos += n;
    buf[*pos] = 0;
    return 0;
}

static int fce_append_hex(char *buf, size_t cap, size_t *pos, const uint8_t *bytes, uint32_t n)
{
    static const char hex[] = "0123456789abcdef";
    if (*pos + (size_t)n * 2u >= cap)
        return -1;
    for (uint32_t i = 0; i < n; i++) {
        buf[*pos + i * 2u] = hex[bytes[i] >> 4];
        buf[*pos + i * 2u + 1u] = hex[bytes[i] & 0x0Fu];
    }
    *pos += (size_t)n * 2u;
    buf[*pos] = 0;
    return 0;
}

static int fce_format_sorted(const nullarc_air_nir_fc_spec_t *sorted, uint32_t count,
                             char *out_spec_str, size_t spec_str_len,
                             uint8_t out_sha256[32],
                             char *err, size_t err_len)
{
    char buf[NVMTL_AIR_NIR_FC_SPEC_STR_MAX];
    size_t pos = 0u;
    buf[0] = 0;
    if (fce_append(buf, sizeof buf, &pos, "FC1") != 0)
        return fce_fail(err, err_len, "FC canonical string overflow");
    for (uint32_t i = 0; i < count; i++) {
        const nullarc_air_nir_fc_spec_t *s = &sorted[i];
        char head[48];
        int k = snprintf(head, sizeof head, "|%u:%u:", s->index, s->data_type);
        if (k <= 0 || (size_t)k >= sizeof head)
            return fce_fail(err, err_len, "FC canonical string entry overflow");
        if (fce_append(buf, sizeof buf, &pos, head) != 0 ||
            fce_append_hex(buf, sizeof buf, &pos, s->value, s->byte_size) != 0)
            return fce_fail(err, err_len, "FC canonical string buffer overflow");
    }
    if (out_spec_str) {
        if (spec_str_len == 0u || spec_str_len < pos + 1u)
            return fce_fail(err, err_len, "FC canonical string output buffer is too small");
        memcpy(out_spec_str, buf, pos + 1u);
    }
    if (out_sha256) {
        if (nvmtl_isa_sha256_bytes((const uint8_t *)buf, pos, out_sha256) != 0)
            return fce_fail(err, err_len, "FC canonical string SHA-256 failed");
    }
    return NVMTL_AIR_NIR_OK;
}

static void fce_sort_specs(nullarc_air_nir_fc_spec_t *specs, uint32_t count)
{
    for (uint32_t i = 1u; i < count; i++) {
        nullarc_air_nir_fc_spec_t v = specs[i];
        uint32_t j = i;
        while (j > 0u && specs[j - 1u].index > v.index) {
            specs[j] = specs[j - 1u];
            j--;
        }
        specs[j] = v;
    }
}

int nvmtl_air_nir_fc_encode(const nvmtl_air_nir_fc_entry *entries, size_t count,
                            nullarc_air_nir_fc_spec_t *out_specs, uint32_t max_specs,
                            uint32_t *out_count,
                            char *out_spec_str, size_t spec_str_len,
                            uint8_t out_sha256[32],
                            char *err, size_t err_len)
{
    if (err && err_len)
        err[0] = 0;
    if (out_count)
        *out_count = 0u;
    if (out_spec_str && spec_str_len)
        out_spec_str[0] = 0;
    if (out_sha256)
        memset(out_sha256, 0, 32u);
    if (!out_count)
        return fce_fail(err, err_len, "FC encode: null output count");

    if (count == 0u)
        return fce_format_sorted(NULL, 0u, out_spec_str, spec_str_len, out_sha256, err, err_len);
    if (!entries || !out_specs)
        return fce_fail(err, err_len, "FC encode: null entries or output table");
    if (count > NULLARC_AIR_NIR_MAX_FC_SPECS || count > (size_t)max_specs ||
        max_specs > NULLARC_AIR_NIR_MAX_FC_SPECS)
        return fce_fail(err, err_len, "FC encode: constant count exceeds ABI limit");

    nullarc_air_nir_fc_spec_t tmp[NULLARC_AIR_NIR_MAX_FC_SPECS];
    memset(tmp, 0, sizeof tmp);
    uint32_t n = 0u;
    for (size_t i = 0; i < count; i++) {
        const nvmtl_air_nir_fc_entry *e = &entries[i];
        const uint32_t ft = nvmtl_air_nir_fc_type_from_mtl_datatype(e->mtl_data_type);
        const uint32_t expect = nvmtl_air_nir_fc_type_bytes(ft);
        if (ft == NULLARC_AIR_NIR_FC_TYPE_NONE || expect == 0u ||
            expect > NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES)
            return fce_fail(err, err_len, "FC encode: unsupported Metal MTLDataType (fail closed)");
        if (!e->bytes || e->byte_size != expect)
            return fce_fail(err, err_len, "FC encode: null payload or byte_size disagrees with type");

        /* Dedup/override: a later entry with the same index replaces the earlier one. */
        uint32_t slot = n;
        for (uint32_t k = 0; k < n; k++) {
            if (tmp[k].index == e->index) {
                slot = k;
                break;
            }
        }
        if (slot == n) {
            if (n >= NULLARC_AIR_NIR_MAX_FC_SPECS)
                return fce_fail(err, err_len, "FC encode: constant count exceeds ABI limit");
            n++;
        }
        nullarc_air_nir_fc_spec_t *dst = &tmp[slot];
        memset(dst, 0, sizeof *dst);
        dst->index = e->index;
        dst->data_type = ft;
        dst->byte_size = expect;
        memcpy(dst->value, e->bytes, expect);
        if (ft >= NULLARC_AIR_NIR_FC_TYPE_BOOL && ft <= NULLARC_AIR_NIR_FC_TYPE_BOOL4) {
            for (uint32_t b = 0; b < expect; b++)
                dst->value[b] = dst->value[b] ? 1u : 0u;
        }
    }

    fce_sort_specs(tmp, n);
    memcpy(out_specs, tmp, (size_t)n * sizeof *out_specs);
    *out_count = n;
    const int rc = fce_format_sorted(tmp, n, out_spec_str, spec_str_len, out_sha256, err, err_len);
    if (rc != NVMTL_AIR_NIR_OK) {
        memset(out_specs, 0, (size_t)n * sizeof *out_specs);
        *out_count = 0u;
    }
    return rc;
}

int nvmtl_air_nir_fc_specs_canonicalize(const nullarc_air_nir_fc_spec_t *specs, uint32_t count,
                                        char *out_spec_str, size_t spec_str_len,
                                        uint8_t out_sha256[32],
                                        char *err, size_t err_len)
{
    if (err && err_len)
        err[0] = 0;
    if (out_spec_str && spec_str_len)
        out_spec_str[0] = 0;
    if (out_sha256)
        memset(out_sha256, 0, 32u);
    if (count > NULLARC_AIR_NIR_MAX_FC_SPECS)
        return fce_fail(err, err_len, "FC canonicalize: spec count exceeds ABI limit");
    if (count == 0u)
        return fce_format_sorted(NULL, 0u, out_spec_str, spec_str_len, out_sha256, err, err_len);
    if (!specs)
        return fce_fail(err, err_len, "FC canonicalize: null spec table");

    nullarc_air_nir_fc_spec_t tmp[NULLARC_AIR_NIR_MAX_FC_SPECS];
    memset(tmp, 0, sizeof tmp);
    for (uint32_t i = 0; i < count; i++) {
        const nullarc_air_nir_fc_spec_t *s = &specs[i];
        if (s->reserved != 0u || s->byte_size == 0u ||
            s->byte_size > NULLARC_AIR_NIR_MAX_FC_VALUE_BYTES)
            return fce_fail(err, err_len, "FC canonicalize: invalid reserved or byte_size");
        if (s->data_type != NULLARC_AIR_NIR_FC_TYPE_NONE) {
            const uint32_t expect = nvmtl_air_nir_fc_type_bytes(s->data_type);
            if (expect == 0u || expect != s->byte_size)
                return fce_fail(err, err_len, "FC canonicalize: data_type/byte_size mismatch");
        }
        for (uint32_t j = 0; j < i; j++) {
            if (specs[j].index == s->index)
                return fce_fail(err, err_len, "FC canonicalize: duplicate index");
        }
        tmp[i] = *s;
    }
    fce_sort_specs(tmp, count);
    return fce_format_sorted(tmp, count, out_spec_str, spec_str_len, out_sha256, err, err_len);
}
