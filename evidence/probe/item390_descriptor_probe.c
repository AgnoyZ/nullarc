/* Item 390 evidence probe: decode one entry from the fixed sample bundle and
 * run the read-only typed descriptor parser. Optional mutation modes exercise
 * fail-closed evidence checks on a caller-side copy of the decoded module. */
#include "nvmtl_air_decode.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

static uint8_t *load_entry(const char *path, int want, uint32_t *len_out)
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

static void dump_result(const nvmtl_air_descriptor_module_t *r)
{
    printf("parse_ok=1 stage=%u entry=%s inputs=%u outputs=%u return_kind=%u "
           "return_value_id=%u return_param_index=%u return_type_id=%u "
           "return_param_type_id=%u data_count=%u field_mask=0x%x\n",
           r->stage, r->entry_name, r->input_count, r->output_count,
           r->return_kind, r->return_value_id, r->return_param_index,
           r->return_type_id, r->return_param_type_id, r->data_count,
           r->field_mask);
    for (uint32_t i = 0; i < r->input_count; i++) {
        const nvmtl_air_descriptor_input_t *in = &r->inputs[i];
        printf("IN[%u] role=%u param=%u slot=%u meta=%u nops=%u builtin=%u "
               "sem=%s builtin_name=%s gen=%u gen_name=%s interp=%u persp=%u "
               "type=%s ptid=%u tid=%u arg=%s unused=%u loc=%u loc_cnt=%u "
               "access=%u as=%u size=%u align=%u has_align=%u mask=0x%x\n",
               i, in->role, in->param_index, in->slot, in->metadata_index,
               in->operand_count, in->is_builtin, in->semantic, in->builtin,
               in->has_generated_name, in->generated_name, in->interpolation,
               in->perspective, in->type_name, in->param_type_id, in->type_id,
               in->arg_name, in->unused, in->location_index, in->location_count,
               in->access, in->address_space, in->type_size, in->type_align,
               in->has_type_align, in->field_mask);
    }
    for (uint32_t i = 0; i < r->output_count; i++) {
        const nvmtl_air_descriptor_output_t *o = &r->outputs[i];
        printf("OUT[%u] role=%u slot=%u rt=%u has_aux=%u aux=%u meta=%u "
               "nops=%u builtin=%u sem=%s gen=%u gen_name=%s type=%s tid=%u "
               "has_arg=%u arg=%s mask=0x%x\n",
               i, o->role, o->slot, o->render_target_index, o->has_aux_index,
               o->aux_index, o->metadata_index, o->operand_count, o->is_builtin,
               o->semantic, o->has_generated_name, o->generated_name,
               o->type_name, o->type_id, o->has_arg_name, o->arg_name,
               o->field_mask);
    }
    for (uint32_t i = 0; i < r->data_count; i++) {
        const nvmtl_air_descriptor_data_t *d = &r->data[i];
        printf("DATA[%u] const=%u vid=%u type=%u elem_type=%u elem_count=%u "
               "bw=%u role=%u flag=%s behavior=%lld meta=%u mask=0x%x elems=",
               i, d->const_index, d->value_id, d->type_id, d->elem_type,
               d->elem_count, d->bit_width, d->role, d->module_flag_name,
               (long long)d->module_flag_behavior, d->metadata_index,
               d->field_mask);
        for (uint32_t j = 0; j < d->element_count; j++)
            printf("%s%llu", j ? "," : "", (unsigned long long)d->elements[j]);
        printf("\n");
    }
}

static int apply_mutation(const char *mode, nvmtl_air_sem_module_t *m)
{
    if (!mode || strcmp(mode, "none") == 0) return 0;
    if (strcmp(mode, "drop_input_order") == 0) {
        /* Swap the two input descriptor references while keeping operand-0
         * slot evidence; parser must reject the slot-order mismatch. */
        if (m->air_inputs_node >= m->md_count) return -1;
        nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
        if (inp->operand_count != 2u) return -1;
        int32_t t = inp->operands[0];
        inp->operands[0] = inp->operands[1];
        inp->operands[1] = t;
        return 0;
    }
    if (strcmp(mode, "drop_module_flags") == 0) {
        /* Remove named metadata so the DATA array's role evidence vanishes. */
        m->md_named_count = 0u;
        m->md_named_ref_count = 0u;
        return 0;
    }
    if (strcmp(mode, "swap_return_param") == 0) {
        nvmtl_air_sem_function_t *fn = &m->functions[m->air_entry_function];
        if (fn->return_value_id < fn->value_base) return -1;
        const uint32_t rel = fn->return_value_id - fn->value_base;
        if (rel != 1u || fn->param_count < 2u) return -1;
        fn->return_value_id = fn->value_base; /* return parameter 0 */
        return 0;
    }
    if (strcmp(mode, "wrong_index_type") == 0) {
        /* Replace input-0 parameter-index metadata with a string reference. */
        nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
        if (inp->operand_count < 1u) return -1;
        int32_t desc = inp->operands[0];
        if (desc < 0 || (uint32_t)desc >= m->md_count) return -1;
        nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
        if (d->operand_count < 6u) return -1;
        d->operands[0] = d->operands[5]; /* "float4" string, not i32 value */
        return 0;
    }
    if (strcmp(mode, "duplicate_field") == 0) {
        /* Point the arg-name string at the type-name key (duplicate key). */
        nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
        int32_t desc = inp->operands[0];
        nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
        if (d->operand_count < 9u) return -1;
        d->operands[7] = d->operands[4]; /* second air.arg_type_name key */
        return 0;
    }
    if (strcmp(mode, "out_of_range_ref") == 0) {
        nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
        int32_t desc = inp->operands[0];
        nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
        if (d->operand_count < 1u) return -1;
        d->operands[0] = (int32_t)m->md_count + 7;
        return 0;
    }
    if (strcmp(mode, "truncate_descriptor") == 0) {
        nvmtl_air_sem_md_t *inp = &m->metadata[m->air_inputs_node];
        int32_t desc = inp->operands[1];
        nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
        if (d->operand_count != 9u) return -1;
        d->operand_count = 8u; /* generated 9-op descriptor cut short */
        return 0;
    }
    if (strcmp(mode, "rt_out_of_range") == 0) {
        nvmtl_air_sem_md_t *outp = &m->metadata[m->air_outputs_node];
        int32_t desc = outp->operands[0];
        nvmtl_air_sem_md_t *d = &m->metadata[(uint32_t)desc];
        if (d->operand_count != 5u) return -1;
        int32_t eight_md = -1;
        for (uint32_t i = 0; i < m->md_count; i++) {
            const nvmtl_air_sem_md_t *mnd = &m->metadata[i];
            if (mnd->kind != NVMTL_AIR_SEM_MD_VALUE ||
                mnd->value_id >= m->value_count) continue;
            const nvmtl_air_sem_value_t *v = &m->values[mnd->value_id];
            if (v->kind != NVMTL_AIR_SEM_VALUE_CONSTANT ||
                v->index >= m->const_count) continue;
            const nvmtl_air_sem_const_t *c = &m->constants[v->index];
            if (c->kind == NVMTL_AIR_SEM_CONST_INTEGER &&
                c->signed_value == 8) { eight_md = (int32_t)i; break; }
        }
        if (eight_md < 0) return -1;
        d->operands[1] = eight_md; /* render target index 8 > max 7 */
        return 0;
    }
    return -2;
}

int main(int argc, char **argv)
{
    if (argc != 5) {
        fprintf(stderr, "usage: %s <samples.bin> <entry_index> <flags> <mode>\n",
                argv[0]);
        return 2;
    }
    uint32_t len = 0;
    uint8_t *buf = load_entry(argv[1], atoi(argv[2]), &len);
    if (!buf) return 3;
    uint32_t flags = (uint32_t)strtoul(argv[3], NULL, 0);
    const int truncate_air = (strcmp(argv[4], "truncate_air") == 0);
    if (truncate_air && len > 0u) len--;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod =
        (nvmtl_air_sem_module_t *)calloc(1, sizeof *mod);
    if (!mod) { free(buf); return 4; }
    int rc = nvmtl_air_decode_semantic_ex(buf, (size_t)len, flags, &info, mod, &err);
    if (truncate_air) {
        printf("mode=truncate_air decode_rc=%d status=%d block=%u record=%u\n",
               rc, err.status, err.block_id, err.record_code);
        free(mod); free(buf);
        return rc == 0 ? 1 : 0;
    }
    if (rc != 0) {
        printf("decode_rc=%d status=%d block=%u record=%u\n",
               rc, err.status, err.block_id, err.record_code);
        free(mod); free(buf);
        return 1;
    }
    if (apply_mutation(argv[4], mod) != 0) {
        printf("mutation_failed=%s\n", argv[4]);
        free(mod); free(buf);
        return 5;
    }
    nvmtl_air_descriptor_module_t *res =
        (nvmtl_air_descriptor_module_t *)calloc(1, sizeof *res);
    if (!res) { free(mod); free(buf); return 6; }
    memset(res, 0xA5, sizeof *res);
    int prc = nvmtl_air_decode_descriptor_parse(mod, res);
    printf("mode=%s parse_rc=%d(%s)\n", argv[4], prc,
           nvmtl_air_decode_descriptor_status_str(prc));
    if (prc == 0) {
        dump_result(res);
    } else {
        const unsigned char *raw = (const unsigned char *)res;
        int zero = 1;
        for (size_t i = 0; i < sizeof *res; i++)
            if (raw[i] != 0u) { zero = 0; break; }
        printf("parse_failed result_zeroed=%d\n", zero);
    }
    free(res); free(mod); free(buf);
    return prc == 0 ? 0 : 1;
}
