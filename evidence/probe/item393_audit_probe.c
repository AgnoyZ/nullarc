/* Item 393 offline read-only bounded descriptor audit probe.
 *
 * Reads one bounded AIR bitcode range (or one entry from a fixed NACONST1
 * sample bundle), decodes it with the existing original C decoder, then:
 *   - runs the existing Item 390 typed read-only descriptor parser;
 *   - independently traces the actual metadata references, value/constant
 *     types, constant payloads and output bindings of every fragment output
 *     descriptor (including both i32 operands of air.render_target);
 *   - distinguishes module DATA constants referenced by llvm.module.flags
 *     from descriptor operands and reports whether any output operand
 *     references such DATA;
 *   - classifies structural validity separately from execution permission
 *     (permission is granted only for the narrow proven fragment shape that
 *     existing production guards/text paths accept; unproven shapes remain
 *     structurally valid when they are well-formed, but are NOT permitted).
 *
 * The probe is read-only on its inputs, never writes the input range, never
 * special-cases a SHA, path or entry name, and contains no loader, network,
 * environment or allocator side effects beyond bounded local buffers.
 */
#include "nvmtl_air_decode.h"
#include "item393_validator.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#define P_MAX_INPUT (8u * 1024u * 1024u)

static const nvmtl_air_sem_md_t *md_at(const nvmtl_air_sem_module_t *m, int32_t idx)
{
    if (idx < 0 || (uint32_t)idx >= m->md_count) return NULL;
    return &m->metadata[(uint32_t)idx];
}

static int md_operand(const nvmtl_air_sem_module_t *m,
                      const nvmtl_air_sem_md_t *node, uint32_t i, int32_t *out)
{
    if (!node || i >= node->operand_count) return -1;
    if (node->operand_count <= NVMTL_AIR_SEM_MAX_MD_OPERANDS) {
        *out = node->operands[i];
        return 0;
    }
    if (node->node_operand_offset == NVMTL_AIR_SEM_NO_INDEX) return -1;
    const uint64_t off = (uint64_t)node->node_operand_offset + i;
    if (off >= m->md_node_operand_pool_count) return -1;
    *out = m->md_node_operand_pool[off];
    return 0;
}

static void print_md_ref(const nvmtl_air_sem_module_t *m, int32_t idx,
                         int *ref_is_data, int sdk_ref)
{
    *ref_is_data = 0;
    const nvmtl_air_sem_md_t *n = md_at(m, idx);
    if (!n) { printf("MD[%d]<out-of-range>", idx); return; }
    printf("MD[%d] kind=%u", idx, n->kind);
    if (n->kind == NVMTL_AIR_SEM_MD_STRING) {
        char buf[96];
        size_t j = 0;
        for (; j + 1 < sizeof buf && n->string[j]; j++)
            buf[j] = (n->string[j] >= 0x20 && n->string[j] < 0x7f) ? n->string[j] : '?';
        buf[j] = 0;
        printf(" str=\"%s\"", buf);
    } else if (n->kind == NVMTL_AIR_SEM_MD_VALUE) {
        printf(" vtype=%u vid=%u", n->value_type_id, n->value_id);
        if (n->value_type_id < m->type_count) {
            const nvmtl_air_sem_type_t *t = &m->types[n->value_type_id];
            printf(" vtype_kind=%u vtype_bits=%u", t->kind,
                   t->kind == NVMTL_AIR_SEM_TYPE_INTEGER ? t->int_bits : 0u);
        }
        if (n->value_id < m->value_count) {
            const nvmtl_air_sem_value_t *v = &m->values[n->value_id];
            printf(" valkind=%u valtype=%u validx=%u", v->kind, v->type_id, v->index);
            if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT && v->index < m->const_count) {
                const nvmtl_air_sem_const_t *c = &m->constants[v->index];
                printf(" cidx=%u ckind=%u ctype=%u cwidth=%u cbits=%llu "
                       "csigned=%lld cexec=%u crec=%u",
                       v->index, c->kind, c->type_id, c->bit_width,
                       (unsigned long long)c->bits, (long long)c->signed_value,
                       c->executable, c->record_code);
                if (c->kind == NVMTL_AIR_SEM_CONST_DATA) {
                    printf(" data_elems=%u[", c->elem_count);
                    for (uint32_t k = 0; k < c->elem_count; k++)
                        printf("%s%llu", k ? "," : "",
                               (unsigned long long)c->elem_bits[k]);
                    printf("]");
                    if ((int)v->index == sdk_ref) {
                        *ref_is_data = 1;
                        printf(" IS_SDK_DATA");
                    }
                }
            }
        }
    } else if (n->kind == NVMTL_AIR_SEM_MD_NODE) {
        printf(" nops=%u", n->operand_count);
    }
}

static const char *type_name_hint(const nvmtl_air_sem_module_t *m, uint32_t tid)
{
    if (tid >= m->type_count) return "out-of-range";
    const nvmtl_air_sem_type_t *t = &m->types[tid];
    if (t->kind == NVMTL_AIR_SEM_TYPE_VECTOR && t->elem_count == 4 &&
        t->elem_type < m->type_count &&
        m->types[t->elem_type].kind == NVMTL_AIR_SEM_TYPE_FLOAT)
        return "vec4f32";
    if (t->kind == NVMTL_AIR_SEM_TYPE_INTEGER && t->int_bits == 32)
        return "i32";
    return "other";
}

/* Print the validated named-metadata chain behind the SDK DATA constant. */
static void print_sdk_chain(const nvmtl_air_sem_module_t *m, int ci, uint32_t md_value)
{
    for (uint32_t bi = 0; bi < m->md_named_count; bi++) {
        const nvmtl_air_sem_md_named_t *b = &m->md_named[bi];
        if (b->name[0] == 0 || strcmp(b->name, "llvm.module.flags") != 0) continue;
        if ((uint64_t)b->ref_offset + b->ref_count > m->md_named_ref_count) continue;
        for (uint32_t ri = 0; ri < b->ref_count; ri++) {
            const uint32_t ref = m->md_named_refs[b->ref_offset + ri];
            if (ref >= m->md_count) continue;
            const nvmtl_air_sem_md_t *fn = &m->metadata[ref];
            if (fn->kind != NVMTL_AIR_SEM_MD_NODE || fn->operand_count != 3u) continue;
            int32_t key_md = -1, val_md = -1;
            if (md_operand(m, fn, 1u, &key_md) || md_operand(m, fn, 2u, &val_md)) continue;
            if ((uint32_t)val_md != md_value) continue;
            const nvmtl_air_sem_md_t *km = md_at(m, key_md);
            if (!km || km->kind != NVMTL_AIR_SEM_MD_STRING) continue;
            int32_t beh_md = -1;
            if (md_operand(m, fn, 0u, &beh_md)) continue;
            int is_data = 0;
            printf("SDKCHAIN named=llvm.module.flags ref=MD[%u] op0=", ref);
            print_md_ref(m, beh_md, &is_data, ci);
            printf(" op1=\"%s\" op2=MD[%u]", km->string, val_md);
            printf(" const=%d elem_count=%u elems=", ci, m->constants[ci].elem_count);
            for (uint32_t k = 0; k < m->constants[ci].elem_count; k++)
                printf("%s%llu", k ? "," : "",
                       (unsigned long long)m->constants[ci].elem_bits[k]);
            printf("\n");
        }
    }
}

static void print_module_audit(const nvmtl_air_sem_module_t *m,
                               const nvmtl_air_descriptor_module_t *r,
                               int desc_rc, const char *label)
{
    nvmtl_item393_report_t rep;
    nvmtl_item393_validate(m, &rep);
    const int sdk_const = rep.sdk_data_const;
    const uint32_t sdk_md = rep.sdk_data_md;

    printf("MOD stage=%u entry=%s inputs=%u outputs=%u return_kind=%u "
           "return_value_id=%u return_param_index=%u return_type_id=%u "
           "return_param_type_id=%u data_count=%u\n",
           r->stage, r->entry_name, r->input_count, r->output_count,
           r->return_kind, r->return_value_id, r->return_param_index,
           r->return_type_id, r->return_param_type_id, r->data_count);

    if (m->air_entry_function < m->func_count) {
        const nvmtl_air_sem_function_t *fn = &m->functions[m->air_entry_function];
        printf("FN name=%s value_id=%u value_base=%u param_count=%u ret_type=%u "
               "return_value_id=%u return_const_index=%u inst_count=%u "
               "return_void=%d\n",
               fn->name, fn->value_id, fn->value_base, fn->param_count,
               fn->ret_type, fn->return_value_id, fn->return_const_index,
               fn->inst_count, fn->return_void);
        for (uint32_t i = 0; i < fn->param_count; i++)
            printf("PARAM[%u] type_id=%u type=%s\n", i, fn->param_types[i],
                   type_name_hint(m, fn->param_types[i]));
    }

    for (uint32_t i = 0; i < r->output_count; i++) {
        const nvmtl_air_descriptor_output_t *o = &r->outputs[i];
        printf("OUT[%u] role=%u slot=%u rt=%u has_aux=%u aux=%u meta=%u nops=%u "
               "sem=%s type=%s tid=%u has_arg=%u arg=%s mask=0x%x\n",
               i, o->role, o->slot, o->render_target_index, o->has_aux_index,
               o->aux_index, o->metadata_index, o->operand_count, o->semantic,
               o->type_name, o->type_id, o->has_arg_name, o->arg_name,
               o->field_mask);
    }

    /* Independent per-operand metadata trace for fragment output descriptors. */
    const nvmtl_air_sem_md_t *outp = md_at(m, (int32_t)m->air_outputs_node);
    if (outp && outp->kind == NVMTL_AIR_SEM_MD_NODE) {
        for (uint32_t i = 0; i < outp->operand_count; i++) {
            int32_t dmd = -1;
            if (md_operand(m, outp, i, &dmd)) continue;
            const nvmtl_air_sem_md_t *dn = md_at(m, dmd);
            if (!dn || dn->kind != NVMTL_AIR_SEM_MD_NODE) continue;
            int is_str = 0;
            int32_t k0 = -1;
            if (md_operand(m, dn, 0u, &k0) == 0) {
                const nvmtl_air_sem_md_t *k0n = md_at(m, k0);
                if (k0n && k0n->kind == NVMTL_AIR_SEM_MD_STRING &&
                    strcmp(k0n->string, "air.render_target") == 0)
                    is_str = 1;
            }
            if (!is_str) continue;
            printf("RTRACE[%u] ordinal=%u desc_meta=MD[%d] nops=%u\n",
                   i, i, dmd, dn->operand_count);
            for (uint32_t k = 0; k < dn->operand_count; k++) {
                int32_t omd = -1;
                if (md_operand(m, dn, k, &omd)) { printf("  OP[%u]<truncated>\n", k); continue; }
                int is_data = 0;
                printf("  OP[%u]=", k);
                print_md_ref(m, omd, &is_data, sdk_const);
                printf("\n");
            }
            int32_t rt_md = -1, aux_md = -1;
            if (dn->operand_count > 1u) (void)md_operand(m, dn, 1u, &rt_md);
            if (dn->operand_count > 2u) (void)md_operand(m, dn, 2u, &aux_md);
            const nvmtl_air_sem_md_t *rn = md_at(m, rt_md);
            const nvmtl_air_sem_md_t *an = md_at(m, aux_md);
            int rt_i32 = -1, aux_i32 = -1;
            int rt_const = -1, aux_const = -1;
            if (rn && rn->kind == NVMTL_AIR_SEM_MD_VALUE &&
                rn->value_id < m->value_count) {
                const nvmtl_air_sem_value_t *v = &m->values[rn->value_id];
                if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT &&
                    v->index < m->const_count) {
                    rt_const = (int)v->index;
                    rt_i32 = (int)m->constants[v->index].signed_value;
                }
            }
            if (an && an->kind == NVMTL_AIR_SEM_MD_VALUE &&
                an->value_id < m->value_count) {
                const nvmtl_air_sem_value_t *v = &m->values[an->value_id];
                if (v->kind == NVMTL_AIR_SEM_VALUE_CONSTANT &&
                    v->index < m->const_count) {
                    aux_const = (int)v->index;
                    aux_i32 = (int)m->constants[v->index].signed_value;
                }
            }
            printf("BINDING[%u] ordinal=%u rt_md=MD[%d] rt_const=%d rt_val=%d "
                   "aux_present=%u aux_md=MD[%d] aux_const=%d aux_val=%d "
                   "op1_op2_same_md=%d\n",
                   i, i, rt_md, rt_const, rt_i32,
                   dn->operand_count >= 3u ? 1u : 0u, aux_md,
                   aux_const, aux_i32,
                   (rt_md >= 0 && aux_md >= 0 && rt_md == aux_md) ? 1 : 0);
        }
    }

    if (sdk_const >= 0) {
        printf("SDK const=%d md_value=MD[%u] type=%u elem_type=%u elem_count=%u "
               "bw=%u elems=", sdk_const, sdk_md,
               m->constants[sdk_const].type_id, m->constants[sdk_const].elem_type,
               m->constants[sdk_const].elem_count,
               m->constants[sdk_const].bit_width);
        for (uint32_t k = 0; k < m->constants[sdk_const].elem_count; k++)
            printf("%s%llu", k ? "," : "",
                   (unsigned long long)m->constants[sdk_const].elem_bits[k]);
        printf("\n");
        print_sdk_chain(m, sdk_const, sdk_md);
    } else {
        printf("SDK none\n");
    }

    int secondary_present = 0, binding_mismatch = 0;
    uint32_t secondary_value = 0;
    for (uint32_t i = 0; i < rep.rt_count; i++) {
        if (rep.rt[i].has_secondary) {
            secondary_present = 1;
            secondary_value = rep.rt[i].secondary_value;
        }
        if (!rep.rt[i].binding_ok) binding_mismatch = 1;
    }
    int inputs_proven = rep.structural_valid &&
        !(rep.deny_reasons & NVMTL_ITEM393_DENY_INPUTS);
    int return_proven = rep.structural_valid &&
        !(rep.deny_reasons & NVMTL_ITEM393_DENY_RETURN);
    char deny[256];
    nvmtl_item393_deny_reasons_str(rep.deny_reasons, deny, sizeof deny);
    printf("AUDIT[%s] structure=%s consistency=%d exec_permitted=%d "
           "rt_shape_permitted=%d secondary_present=%d secondary_value=%u "
           "secondary_known=0 binding_mismatch=%d inputs_proven=%d "
           "return_proven=%d data_present=%d any_sdk_data_ref=%d "
           "sdk_data_const=%d deny=%s\n",
           label, rep.structural_valid ? "valid" : "invalid",
           rep.consistency_ok, rep.execution_permitted,
           rep.rt_descriptor_permitted, secondary_present, secondary_value,
           binding_mismatch, inputs_proven, return_proven,
           rep.data_count > 0 ? 1 : 0, rep.any_sdk_data_operand,
           rep.sdk_data_const, deny);
    (void)desc_rc;
}

static uint8_t *read_range(const char *path, long long off, long long len,
                           size_t *len_out)
{
    if (len <= 0 || (unsigned long long)len > P_MAX_INPUT) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseeko(f, (off_t)off, SEEK_SET)) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)len);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf); fclose(f); return NULL;
    }
    fclose(f);
    *len_out = (size_t)len;
    return buf;
}

static uint8_t *read_bundle(const char *path, int want, uint32_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char magic[8];
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "NACONST1", 8) != 0) {
        fclose(f); return NULL;
    }
    uint32_t count = 0;
    if (fread(&count, 4, 1, f) != 1) { fclose(f); return NULL; }
    for (int i = 0; i < (int)count; i++) {
        uint32_t n = 0;
        if (fread(&n, 4, 1, f) != 1) { fclose(f); return NULL; }
        if (n == 0u || n > P_MAX_INPUT) { fclose(f); return NULL; }
        if (i == want) {
            uint8_t *buf = (uint8_t *)malloc(n);
            if (!buf) { fclose(f); return NULL; }
            if (fread(buf, 1, n, f) != n) { free(buf); fclose(f); return NULL; }
            fclose(f);
            *len_out = n;
            return buf;
        }
        if (fseek(f, (long)n, SEEK_CUR) != 0) { fclose(f); return NULL; }
    }
    fclose(f);
    return NULL;
}

/* Mutation modes operate only on a caller-side copy of the decoded module and
 * only change metadata references; the original module bytes stay untouched. */
static int apply_mutation(const char *mode, nvmtl_air_sem_module_t *m,
                          size_t *new_len, const uint8_t **new_data,
                          const uint8_t *orig, size_t orig_len)
{
    if (!mode || strcmp(mode, "none") == 0) return 0;
    if (strcmp(mode, "truncate_air") == 0) {
        *new_data = orig;
        *new_len = orig_len > 17 ? orig_len - 17 : 0;
        return 0;
    }
    const nvmtl_air_sem_md_t *outp = md_at(m, (int32_t)m->air_outputs_node);
    if (!outp || outp->kind != NVMTL_AIR_SEM_MD_NODE || outp->operand_count < 1u)
        return -1;
    int32_t dmd = -1;
    if (md_operand(m, outp, 0u, &dmd)) return -1;
    nvmtl_air_sem_md_t *dn = (nvmtl_air_sem_md_t *)md_at(m, dmd);
    if (!dn || dn->kind != NVMTL_AIR_SEM_MD_NODE || dn->operand_count < 2u)
        return -1;
    /* Locate an i32 value metadata index different from MD[36]'s zero only
     * when needed: search for an INTEGER i32 constant with signed value 1. */
    int32_t md_one = -1;
    for (uint32_t i = 0; i < m->md_count; i++) {
        const nvmtl_air_sem_md_t *n = &m->metadata[i];
        if (n->kind != NVMTL_AIR_SEM_MD_VALUE || n->value_id >= m->value_count)
            continue;
        const nvmtl_air_sem_value_t *v = &m->values[n->value_id];
        if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT || v->index >= m->const_count)
            continue;
        const nvmtl_air_sem_const_t *c = &m->constants[v->index];
        if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER && c->signed_value == 1 &&
            c->type_id < m->type_count &&
            m->types[c->type_id].kind == NVMTL_AIR_SEM_TYPE_INTEGER &&
            m->types[c->type_id].int_bits == 32u) {
            md_one = (int32_t)i;
            break;
        }
    }
    if (strcmp(mode, "wrong_type") == 0) {
        /* Replace op1 with a metadata string index. */
        for (uint32_t i = 0; i < m->md_count; i++) {
            if (m->metadata[i].kind == NVMTL_AIR_SEM_MD_STRING) {
                dn->operands[1] = (int32_t)i;
                return 0;
            }
        }
        return -1;
    }
    if (strcmp(mode, "illegal_ref") == 0) {
        dn->operands[1] = (int32_t)m->md_count + 7;
        return 0;
    }
    if (strcmp(mode, "truncate_descriptor") == 0) {
        dn->operand_count = 3u;
        return 0;
    }
    if (strcmp(mode, "swap_rt_aux") == 0) {
        if (dn->operand_count < 3u || md_one < 0) return -1;
        /* Set op1 = 1 and op2 = 0: swaps which i32 is the RT binding. */
        dn->operands[1] = md_one;
        return 0;
    }
    if (strcmp(mode, "nonzero_aux") == 0) {
        if (dn->operand_count < 3u || md_one < 0) return -1;
        dn->operands[2] = md_one;
        return 0;
    }
    return -2;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s --bundle PATH IDX [FLAGS] [MODE] | "
                        "--file PATH OFF LEN [FLAGS] [MODE]\n", argv[0]);
        return 2;
    }
    const char *path = NULL;
    unsigned flags = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    const char *mode = "none";
    uint8_t *data = NULL;
    size_t len = 0;
    if (strcmp(argv[1], "--bundle") == 0) {
        if (argc < 4) return 2;
        path = argv[2];
        int idx = atoi(argv[3]);
        if (argc > 4) flags = (unsigned)strtoul(argv[4], NULL, 0);
        if (argc > 5) mode = argv[5];
        uint32_t n = 0;
        data = read_bundle(path, idx, &n);
        len = n;
    } else if (strcmp(argv[1], "--file") == 0) {
        if (argc < 5) return 2;
        path = argv[2];
        long long off = atoll(argv[3]), n = atoll(argv[4]);
        if (argc > 5) flags = (unsigned)strtoul(argv[5], NULL, 0);
        if (argc > 6) mode = argv[6];
        data = read_range(path, off, n, &len);
    } else {
        return 2;
    }
    if (!data) { fprintf(stderr, "input unavailable\n"); return 3; }

    nvmtl_air_sem_module_t *mod = (nvmtl_air_sem_module_t *)malloc(sizeof *mod);
    if (!mod) { free(data); return 5; }
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    memset(mod, 0, sizeof *mod);
    memset(&info, 0, sizeof info);
    memset(&err, 0, sizeof err);

    const uint8_t *use_data = data;
    size_t use_len = len;
    if (strcmp(mode, "truncate_air") == 0) {
        use_len = len > 17 ? len - 17 : 0;
    }
    int rc = nvmtl_air_decode_semantic_ex(use_data, use_len, flags,
                                          &info, mod, &err);
    if (rc != NVMTL_AIR_DECODE_OK) {
        printf("DECODE rc=%d status=%d block=%u record=%u bit_offset=%zu "
               "records_seen=%u blocks_total=%u\n",
               rc, err.status, err.block_id, err.record_code, err.bit_offset,
               info.records_seen, info.blocks_total);
        free(mod);
        free(data);
        return 0;
    }
    printf("DECODE rc=0 status=0 bit_offset=%zu records_seen=%u blocks_total=%u\n",
           err.bit_offset, info.records_seen, info.blocks_total);

    /* Optional mutation works on a copy; decode is not repeated for metadata
     * mutations, matching item390's caller-side copy model. */
    nvmtl_air_sem_module_t *mut = NULL;
    if (strcmp(mode, "none") != 0 && strcmp(mode, "truncate_air") != 0) {
        mut = (nvmtl_air_sem_module_t *)malloc(sizeof *mut);
        if (!mut) { free(mod); free(data); return 5; }
        memcpy(mut, mod, sizeof *mut);
        size_t nl = 0;
        const uint8_t *nd = NULL;
        int mrc = apply_mutation(mode, mut, &nl, &nd, data, len);
        if (mrc != 0) {
            printf("MUTATE mode=%s rc=%d\n", mode, mrc);
            free(mut); free(mod); free(data);
            return 4;
        }
    }
    const nvmtl_air_sem_module_t *use = mut ? mut : mod;
    nvmtl_air_descriptor_module_t *res =
        (nvmtl_air_descriptor_module_t *)malloc(sizeof *res);
    if (!res) { free(mut); free(mod); free(data); return 5; }
    memset(res, 0xA5, sizeof *res);
    int prc = nvmtl_air_decode_descriptor_parse(use, res);
    int all_zero = 1;
    if (prc != 0) {
        const unsigned char *p = (const unsigned char *)res;
        for (size_t i = 0; i < sizeof *res; i++)
            if (p[i] != 0) { all_zero = 0; break; }
    }
    printf("PARSE rc=%d(%s) zeroed=%d\n", prc,
           nvmtl_air_decode_descriptor_status_str(prc),
           prc == 0 ? 0 : all_zero);
    if (prc == 0) {
        print_module_audit(use, res, prc, mode);
    } else {
        printf("AUDIT[%s] structure=invalid parse_rc=%d zeroed=%d exec_permitted=0\n",
               mode, prc, all_zero);
    }
    free(res);
    free(mut);
    free(mod);
    free(data);
    return 0;
}
