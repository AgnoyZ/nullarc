/*
 * Item 393 offline read-only bounded AIR descriptor audit validator.
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 */
#include "item393_validator.h"

#include <string.h>

static const nvmtl_air_sem_md_t *vmd_at(const nvmtl_air_sem_module_t *m, int32_t idx)
{
    if (!m || idx < 0 || (uint32_t)idx >= m->md_count) return NULL;
    return &m->metadata[(uint32_t)idx];
}

static int vmd_operand(const nvmtl_air_sem_module_t *m,
                       const nvmtl_air_sem_md_t *node, uint32_t i, int32_t *out)
{
    if (!m || !node || !out || i >= node->operand_count) return -1;
    if (node->operand_count <= NVMTL_AIR_SEM_MAX_MD_OPERANDS) {
        *out = node->operands[i];
        return 0;
    }
    if (node->node_operand_offset == NVMTL_AIR_SEM_NO_INDEX) return -1;
    const uint64_t off = (uint64_t)node->node_operand_offset + (uint64_t)i;
    if (off >= m->md_node_operand_pool_count) return -1;
    *out = m->md_node_operand_pool[off];
    return 0;
}

static int type_is_vec4f32(const nvmtl_air_sem_module_t *m, uint32_t tid)
{
    if (tid >= m->type_count) return 0;
    const nvmtl_air_sem_type_t *t = &m->types[tid];
    if (t->kind != NVMTL_AIR_SEM_TYPE_VECTOR || t->elem_count != 4u) return 0;
    if (t->elem_type >= m->type_count) return 0;
    const nvmtl_air_sem_type_t *e = &m->types[t->elem_type];
    return e->kind == NVMTL_AIR_SEM_TYPE_FLOAT && e->float_bits == 32u;
}

/* Locate the SDK Version DATA constant and its metadata MD_VALUE index via
 * bounded named-metadata traversal.  Returns constant index or -1. */
static int find_sdk_data(const nvmtl_air_sem_module_t *m, uint32_t *md_out)
{
    *md_out = NVMTL_AIR_SEM_NO_INDEX;
    for (uint32_t ci = 0; ci < m->const_count; ci++) {
        const nvmtl_air_sem_const_t *c = &m->constants[ci];
        if (c->kind != NVMTL_AIR_SEM_CONST_DATA) continue;
        for (uint32_t bi = 0; bi < m->md_named_count; bi++) {
            const nvmtl_air_sem_md_named_t *b = &m->md_named[bi];
            if (b->name[0] == 0 || memchr(b->name, 0, sizeof b->name) == NULL)
                continue;
            if (strcmp(b->name, "llvm.module.flags") != 0) continue;
            if ((uint64_t)b->ref_offset + b->ref_count > m->md_named_ref_count)
                continue;
            for (uint32_t ri = 0; ri < b->ref_count; ri++) {
                const uint32_t ref = m->md_named_refs[b->ref_offset + ri];
                if (ref >= m->md_count) continue;
                const nvmtl_air_sem_md_t *fn = &m->metadata[ref];
                if (fn->kind != NVMTL_AIR_SEM_MD_NODE || fn->operand_count != 3u)
                    continue;
                int32_t key_md = -1, val_md = -1;
                if (vmd_operand(m, fn, 1u, &key_md)) continue;
                if (vmd_operand(m, fn, 2u, &val_md)) continue;
                const nvmtl_air_sem_md_t *km = vmd_at(m, key_md);
                if (!km || km->kind != NVMTL_AIR_SEM_MD_STRING) continue;
                if (strcmp(km->string, "SDK Version") != 0) continue;
                const nvmtl_air_sem_md_t *vm = vmd_at(m, val_md);
                if (!vm || vm->kind != NVMTL_AIR_SEM_MD_VALUE) continue;
                if (vm->value_id >= m->value_count) continue;
                const nvmtl_air_sem_value_t *v = &m->values[vm->value_id];
                if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || v->index != ci)
                    continue;
                if (vm->value_type_id != c->type_id || v->type_id != c->type_id)
                    continue;
                *md_out = (uint32_t)val_md;
                return (int)ci;
            }
        }
    }
    return -1;
}

static void resolve_operand(const nvmtl_air_sem_module_t *m, int32_t md_idx,
                            int sdk_const, uint32_t sdk_md,
                            nvmtl_item393_operand_t *o)
{
    memset(o, 0, sizeof *o);
    o->md_index = md_idx;
    o->const_index = NVMTL_AIR_SEM_NO_INDEX;
    o->is_sdk_data_md = (sdk_md != NVMTL_AIR_SEM_NO_INDEX &&
                         md_idx >= 0 && (uint32_t)md_idx == sdk_md);
    const nvmtl_air_sem_md_t *n = vmd_at(m, md_idx);
    if (!n) return;
    o->md_in_range = 1;
    o->kind = n->kind;
    if (n->kind != NVMTL_AIR_SEM_MD_VALUE) return;
    o->value_type_id = n->value_type_id;
    o->value_id = n->value_id;
    if (n->value_type_id >= m->type_count) return;
    const nvmtl_air_sem_type_t *vt = &m->types[n->value_type_id];
    if (vt->kind != NVMTL_AIR_SEM_TYPE_INTEGER || vt->int_bits != 32u) return;
    if (n->value_id >= m->value_count) return;
    o->value_in_range = 1;
    const nvmtl_air_sem_value_t *v = &m->values[n->value_id];
    o->value_kind = v->kind;
    o->value_type_id_check = v->type_id;
    if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT) return;
    if (v->type_id != n->value_type_id) return;
    if (v->index >= m->const_count) return;
    o->const_in_range = 1;
    o->const_index = v->index;
    const nvmtl_air_sem_const_t *c = &m->constants[v->index];
    o->const_kind = c->kind;
    o->const_type_id = c->type_id;
    o->const_bit_width = c->bit_width;
    o->const_bits = c->bits;
    o->const_signed = c->signed_value;
    o->const_executable = c->executable;
    o->const_record_code = c->record_code;
    o->is_sdk_data = (sdk_const >= 0 && (int)v->index == sdk_const);
    if (c->type_id >= m->type_count || c->type_id != n->value_type_id) return;
    const nvmtl_air_sem_type_t *ct = &m->types[c->type_id];
    if (ct->kind != NVMTL_AIR_SEM_TYPE_INTEGER || ct->int_bits != 32u) return;
    if (c->bit_width != 32u || !c->executable) return;
    if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER) {
        if (c->signed_value < INT32_MIN || c->signed_value > INT32_MAX) return;
        o->resolves_i32 = 1;
        o->i32_value = (int32_t)c->signed_value;
    } else if (c->kind == NVMTL_AIR_SEM_CONST_NULL &&
               c->bits == 0u && c->signed_value == 0) {
        o->resolves_i32 = 1;
        o->i32_value = 0;
    }
}

int nvmtl_item393_validate(const nvmtl_air_sem_module_t *mod,
                           nvmtl_item393_report_t *out)
{
    if (!out) return NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT;
    memset(out, 0, sizeof *out);
    out->sdk_data_const = -1;
    out->sdk_data_md = NVMTL_AIR_SEM_NO_INDEX;
    if (!mod) return NVMTL_AIR_DESCRIPTOR_ERR_ARGUMENT;

    /* Structural parse uses the existing read-only Item 390 parser. */
    nvmtl_air_descriptor_module_t desc;
    const int rc = nvmtl_air_decode_descriptor_parse(mod, &desc);
    out->descriptor_rc = rc;
    out->structural_valid = (rc == NVMTL_AIR_DESCRIPTOR_OK) ? 1 : 0;
    out->consistency_ok = out->structural_valid;
    out->stage = mod->air_stage;
    if (!out->structural_valid) {
        out->deny_reasons = NVMTL_ITEM393_DENY_STRUCTURAL;
        return 0;
    }

    uint32_t sdk_md = NVMTL_AIR_SEM_NO_INDEX;
    const int sdk_const = find_sdk_data(mod, &sdk_md);
    out->sdk_data_const = sdk_const;
    out->sdk_data_md = sdk_md;
    if (sdk_const >= 0) {
        const nvmtl_air_sem_const_t *sc = &mod->constants[sdk_const];
        uint32_t n = sc->elem_count;
        if (n > NVMTL_AIR_DESCRIPTOR_MAX_DATA_ELEMENTS)
            n = NVMTL_AIR_DESCRIPTOR_MAX_DATA_ELEMENTS;
        out->sdk_elem_count = n;
        for (uint32_t i = 0; i < n; i++) out->sdk_elements[i] = sc->elem_bits[i];
    }

    out->input_count = desc.input_count;
    out->output_count = desc.output_count;
    out->return_kind = desc.return_kind;
    out->return_param_index = desc.return_param_index;
    out->return_type_id = desc.return_type_id;
    out->data_count = desc.data_count;
    out->secondary_operand_proven = 0;

    const nvmtl_air_sem_md_t *outp =
        vmd_at(mod, (int32_t)mod->air_outputs_node);
    if (!outp || outp->kind != NVMTL_AIR_SEM_MD_NODE ||
        outp->operand_count != desc.output_count || outp->operand_count > 16u) {
        out->consistency_ok = 0;
        out->structural_valid = 0;
        out->deny_reasons |= NVMTL_ITEM393_DENY_STRUCTURAL;
        return 0;
    }

    uint32_t seen_rt = 0;
    for (uint32_t i = 0; i < outp->operand_count; i++) {
        int32_t dmd = -1;
        if (vmd_operand(mod, outp, i, &dmd)) {
            out->consistency_ok = 0;
            continue;
        }
        const nvmtl_air_sem_md_t *dn = vmd_at(mod, dmd);
        if (!dn || dn->kind != NVMTL_AIR_SEM_MD_NODE) {
            out->consistency_ok = 0;
            continue;
        }
        int32_t first = -1;
        const nvmtl_air_sem_md_t *fn = NULL;
        if (vmd_operand(mod, dn, 0u, &first) == 0) fn = vmd_at(mod, first);
        if (!fn || fn->kind != NVMTL_AIR_SEM_MD_STRING ||
            strcmp(fn->string, "air.render_target") != 0)
            continue;
        if (seen_rt >= NVMTL_ITEM393_MAX_RT_OUTPUTS) {
            out->consistency_ok = 0;
            break;
        }
        nvmtl_item393_rt_trace_t *tr = &out->rt[seen_rt++];
        tr->ordinal = i;
        tr->descriptor_md = dmd;
        tr->descriptor_in_range = 1;
        tr->operand_count = dn->operand_count;
        if (dn->operand_count > NVMTL_ITEM393_MAX_RT_OPS) {
            out->consistency_ok = 0;
            tr->operand_count = NVMTL_ITEM393_MAX_RT_OPS;
        }
        for (uint32_t k = 0; k < tr->operand_count; k++) {
            tr->ops[k].md_index = -1;
            int32_t omd = -1;
            if (vmd_operand(mod, dn, k, &omd)) continue;
            resolve_operand(mod, omd, sdk_const, sdk_md, &tr->ops[k]);
            if (tr->ops[k].is_sdk_data || tr->ops[k].is_sdk_data_md)
                tr->constant_refs_sdk = 1;
            if (tr->ops[k].is_sdk_data_md || tr->ops[k].is_sdk_data)
                out->any_sdk_data_operand = 1;
        }
        if (tr->ops[1].resolves_i32) {
            tr->rt_index_resolves_i32 = 1;
            tr->rt_index_value = (uint32_t)tr->ops[1].i32_value;
        }
        if (tr->operand_count >= 3u && tr->ops[2].kind == NVMTL_AIR_SEM_MD_VALUE &&
            tr->ops[2].resolves_i32) {
            tr->has_secondary = 1;
            tr->secondary_resolves_i32 = 1;
            tr->secondary_value = (uint32_t)tr->ops[2].i32_value;
        } else if (tr->operand_count == 5u || tr->operand_count == 7u) {
            /* Parser accepts 5/7-operand shapes only with a secondary i32; if
             * the independent trace cannot resolve it, structural evidence is
             * inconsistent. */
            out->consistency_ok = 0;
        }
        tr->binding_ok = (tr->rt_index_resolves_i32 &&
                          tr->rt_index_value == tr->ordinal);
        tr->type_name_is_float4 = 0;
        tr->type_id = NVMTL_AIR_SEM_NO_INDEX;
        /* Locate the type name operand: 4-op -> op3; 5-op -> op3; 6-op -> op4
         * (arg_name present without secondary); 7-op -> op4.  Record only the
         * value when it is the "float4" string. */
        for (uint32_t k = 0; k + 1u < tr->operand_count && k < 4u; k++) {
            const nvmtl_air_sem_md_t *kn = vmd_at(mod, tr->ops[k].md_index);
            if (kn && kn->kind == NVMTL_AIR_SEM_MD_STRING &&
                strcmp(kn->string, "air.arg_type_name") == 0) {
                const nvmtl_air_sem_md_t *vn =
                    vmd_at(mod, tr->ops[k + 1u].md_index);
                if (vn && vn->kind == NVMTL_AIR_SEM_MD_STRING &&
                    strcmp(vn->string, "float4") == 0)
                    tr->type_name_is_float4 = 1;
                break;
            }
        }
        if (i < desc.output_count) {
            const nvmtl_air_descriptor_output_t *po = &desc.outputs[i];
            if (po->metadata_index != (uint32_t)dmd ||
                po->operand_count != dn->operand_count ||
                po->role != NVMTL_AIR_DESCRIPTOR_OUTPUT_RENDER_TARGET ||
                !tr->rt_index_resolves_i32 ||
                po->render_target_index != tr->rt_index_value ||
                po->has_aux_index != (uint32_t)tr->has_secondary ||
                (tr->has_secondary && po->aux_index != tr->secondary_value) ||
                (tr->type_name_is_float4 && !type_is_vec4f32(mod, po->type_id)))
                out->consistency_ok = 0;
            tr->type_id = po->type_id;
        } else {
            out->consistency_ok = 0;
        }
        if (tr->has_secondary) {
            out->deny_reasons |= NVMTL_ITEM393_DENY_SECONDARY;
            out->secondary_operand_proven = 0;
        }
    }
    out->rt_count = seen_rt;

    if (!out->consistency_ok) {
        out->structural_valid = 0;
        out->deny_reasons |= NVMTL_ITEM393_DENY_STRUCTURAL;
        return 0;
    }

    int inputs_proven = (desc.input_count == 1u &&
                         desc.inputs[0].role == NVMTL_AIR_DESCRIPTOR_INPUT_FRAGMENT &&
                         desc.inputs[0].param_index == 0u &&
                         desc.inputs[0].interpolation == NVMTL_AIR_DESCRIPTOR_INTERP_CENTER &&
                         desc.inputs[0].perspective == NVMTL_AIR_DESCRIPTOR_PERSP_PERSPECTIVE &&
                         strcmp(desc.inputs[0].type_name, "float4") == 0 &&
                         type_is_vec4f32(mod, desc.inputs[0].type_id));
    int return_proven = (desc.return_kind == NVMTL_AIR_DESCRIPTOR_RETURN_ARGUMENT &&
                         desc.return_param_index == 0u &&
                         type_is_vec4f32(mod, desc.return_type_id));

    int rt_shape_permitted = (mod->air_stage == NVMTL_AIR_SEM_STAGE_FRAGMENT &&
                              desc.output_count == 1u &&
                              seen_rt == 1u &&
                              out->rt[0].ordinal == 0u &&
                              out->rt[0].rt_index_resolves_i32 &&
                              out->rt[0].rt_index_value == 0u &&
                              out->rt[0].operand_count == 4u &&
                              out->rt[0].binding_ok &&
                              out->rt[0].type_name_is_float4 &&
                              !out->rt[0].has_secondary &&
                              !out->any_sdk_data_operand &&
                              desc.outputs[0].role == NVMTL_AIR_DESCRIPTOR_OUTPUT_RENDER_TARGET);
    out->rt_descriptor_permitted = rt_shape_permitted;

    if (mod->air_stage != NVMTL_AIR_SEM_STAGE_FRAGMENT)
        out->deny_reasons |= NVMTL_ITEM393_DENY_STAGE;
    if (!rt_shape_permitted)
        out->deny_reasons |= NVMTL_ITEM393_DENY_RT_SHAPE;
    for (uint32_t i = 0; i < seen_rt; i++)
        if (!out->rt[i].binding_ok) out->deny_reasons |= NVMTL_ITEM393_DENY_BINDING;
    if (!inputs_proven) out->deny_reasons |= NVMTL_ITEM393_DENY_INPUTS;
    if (!return_proven) out->deny_reasons |= NVMTL_ITEM393_DENY_RETURN;
    if (desc.data_count > 0u) out->deny_reasons |= NVMTL_ITEM393_DENY_DATA;
    if (out->any_sdk_data_operand) out->deny_reasons |= NVMTL_ITEM393_DENY_SDK_REF;

    out->execution_permitted =
        (out->deny_reasons == 0u && rt_shape_permitted) ? 1 : 0;
    return 0;
}

const char *nvmtl_item393_deny_reasons_str(uint32_t reasons, char *buf,
                                           size_t cap)
{
    static const struct { uint32_t bit; const char *name; } k[] = {
        { NVMTL_ITEM393_DENY_STRUCTURAL, "structural" },
        { NVMTL_ITEM393_DENY_STAGE, "stage_not_fragment" },
        { NVMTL_ITEM393_DENY_SECONDARY, "secondary_i32_unproven" },
        { NVMTL_ITEM393_DENY_RT_SHAPE, "rt_shape_not_proven" },
        { NVMTL_ITEM393_DENY_BINDING, "output_binding_mismatch" },
        { NVMTL_ITEM393_DENY_INPUTS, "inputs_not_proven" },
        { NVMTL_ITEM393_DENY_RETURN, "return_form_not_proven" },
        { NVMTL_ITEM393_DENY_DATA, "module_data_unrepresented" },
        { NVMTL_ITEM393_DENY_SDK_REF, "sdk_data_operand_reference" },
    };
    if (!buf || cap == 0u) return "";
    buf[0] = 0;
    size_t used = 0;
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        if (!(reasons & k[i].bit)) continue;
        const size_t n = strlen(k[i].name);
        if (used + n + 2u >= cap) { buf[used] = 0; break; }
        if (used) { buf[used++] = ','; }
        memcpy(buf + used, k[i].name, n);
        used += n;
        buf[used] = 0;
    }
    return buf;
}
