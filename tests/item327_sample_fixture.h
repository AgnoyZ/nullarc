/* SPDX-License-Identifier: MIT */
#ifndef ITEM327_SAMPLE_FIXTURE_H
#define ITEM327_SAMPLE_FIXTURE_H

#include "item327_air_fixture.h"

/* Original AIR bitcode fixture for one color extraction from a 2D sample. */
static void build_sample_fixture(fixture_t *fx, int pixel_sampler, unsigned binding,
                                 int bad_sampler, int bad_shape)
{
    static const char entry[] = "sample_fragment";
    static const char intrinsic[] = "air.sample_texture_2d.v4f32";
    static const char state[] = "pixel_sampler";
    spec_t spec = {.name = entry, .ret_kind = 2, .ret_rel = 1, .indexed_metadata = 1};
    spec_t *s = &spec;
    const unsigned f32 = ty_f32(s), i32 = ty_i32(s);
    const unsigned i1 = ty_add(s, (ty_t){.kind = TK_INT, .bits = 1});
    const unsigned i8 = ty_add(s, (ty_t){.kind = TK_INT, .bits = 8});
    const unsigned uv = ty_vec(s, f32, 2), color = ty_vec(s, f32, 4), offsets = ty_vec(s, i32, 2);
    const unsigned image = ty_ptr(s, 1), sampler = ty_ptr(s, 2);
    const unsigned pair = ty_struct(s, color, i8);
    s->fn_ty = ty_func(s, color, (uint32_t[]){color, uv, image, sampler}, pixel_sampler ? 3u : 4u);
    const unsigned builtin = ty_func(s, pair, (uint32_t[]){image, sampler, uv, i1, offsets, i1, f32, f32, i32}, 9u);
    unsigned array_type = 0, state_ptr = 0;
    if (pixel_sampler) {
        const unsigned i64 = ty_i64(s);
        array_type = ty_add(s, (ty_t){.kind = TK_ARRAY, .elem = i64, .count = 2});
        state_ptr = ty_add(s, (ty_t){.kind = TK_TYPED_PTR, .elem = array_type, .as = 2});
    }

    const unsigned entry_id = pixel_sampler ? 1u : 0u;
    const unsigned builtin_id = entry_id + 1u;
    const unsigned first_constant = builtin_id + 1u;
    if (pixel_sampler) {
        cn_t *c = const_add(s->mconst, &s->nmconst, CK_DATA, array_type);
        c->data[0] = UINT64_C(0x007bff0000088a49) + (unsigned)bad_sampler;
    }
    const unsigned index = first_constant + (unsigned)s->nmconst;
    for (unsigned i = 0; i <= 3u; i++) mconst_int(s, i32, i);
    const unsigned arg = first_constant + (unsigned)s->nmconst;
    const unsigned local = arg + s->types[s->fn_ty].nparams;
    (void)const_add(s->fconst, &s->nfconst, CK_NULL, i1);
    const_add(s->fconst, &s->nfconst, CK_INT, i1)->sval = -1;
    (void)const_add(s->fconst, &s->nfconst, CK_NULL, offsets);
    fconst_float(s, f32, 0);
    const unsigned call = local + (unsigned)s->nfconst;
    s->insts[s->ninst++] = (in_t){.code = 34, .nops = 13, .ops = {
        0, 0x8000, builtin, call - builtin_id, call - (arg + 2u),
        call - (pixel_sampler ? 0u : arg + 3u), call - (arg + 1u),
        call - (local + 1u), call - (local + 2u), call - local,
        call - (local + 3u), call - (local + 3u), call - index,
    }};
    s->insts[s->ninst++] = (in_t){.code = 26, .nops = 2, .ops = {1, 0}};

    const int32_t ty = md_str(s, "air.arg_type_name"), label = md_str(s, "air.arg_name");
    const int32_t pos = md_str(s, "air.position"), unused = md_str(s, "air.arg_unused");
    const int32_t center = md_str(s, "air.center"), perspective = md_str(s, "air.perspective");
    const int32_t affine = md_str(s, "air.no_perspective"), input = md_str(s, "air.fragment_input");
    const int32_t vec4 = md_str(s, "float4"), vec2 = md_str(s, "float2");
    const int32_t coords = md_str(s, "user(coords)"), name = md_str(s, "value");
    const int32_t loc = md_str(s, "air.location_index"), target = md_str(s, "air.render_target");
    const int32_t tex = md_str(s, "air.texture"), smp = md_str(s, "air.sampler");
    const int32_t sample = md_str(s, "air.sample"), smpty = md_str(s, "sampler");
    const int32_t texty = md_str(s, bad_shape ? "texture2d_array<float, sample>" : "texture2d<float, sample>");
    const int32_t sampler_state = md_str(s, "air.sampler_state");
    int32_t n[4];
    for (unsigned i = 0; i < 4u; i++) n[i] = md_val(s, i32, index + i);
    const int32_t rt = md_node(s, (int32_t[]){target, n[0], n[0], ty, vec4}, 5);
    const int32_t outs = md_node(s, &rt, 1);
    const int32_t a = md_node(s, (int32_t[]){n[0], pos, center, affine, ty, vec4, label, name, unused}, 9);
    const int32_t b = md_node(s, (int32_t[]){n[1], input, coords, center, perspective, ty, vec2, label, name}, 9);
    const int32_t c = md_node(s, (int32_t[]){n[2], tex, loc, n[binding], n[1], sample, ty, texty, label, name}, 10);
    const int32_t d = md_node(s, (int32_t[]){n[3], smp, loc, n[0], n[1], ty, smpty, label, name}, 9);
    const int32_t ins = md_node(s, (int32_t[]){a, b, c, d}, pixel_sampler ? 3u : 4u);
    const int32_t fn = md_val(s, (unsigned)s->fn_ty, entry_id);
    const int32_t stage = md_node(s, (int32_t[]){fn, outs, ins}, 3);
    int32_t global = -1;
    if (pixel_sampler) {
        const int32_t value = md_val(s, state_ptr, 0);
        global = md_node(s, (int32_t[]){sampler_state, value}, 2);
    }
    s->md[md_next(s)] = (md_t){.kind = MDK_NAME, .str = "air.fragment"};
    s->md[md_next(s)] = (md_t){.kind = MDK_NAMED, .ops = {stage}};
    if (pixel_sampler) {
        s->md[md_next(s)] = (md_t){.kind = MDK_NAME, .str = "air.sampler_states"};
        s->md[md_next(s)] = (md_t){.kind = MDK_NAMED, .ops = {global}};
    }

    bw_t w;
    bw_init(&w);
    bw_raw_magic(&w);
    blk_t module = bw_begin(&w, 2u, 8u, 2u);
    bw_rec(&w, 2u, 1u, (uint64_t[]){2}, 1);
    bw_rec_chars(&w, 2u, 2u, kItem327Triple);
    blk_t attribute = bw_begin(&w, 2u, 10u, 2u);
    /* Function attribute group 1: nounwind, readnone, willreturn. */
    bw_rec(&w, 2u, 3u, (uint64_t[]){1, UINT32_MAX, 0, 18, 0, 20, 0, 61}, 8);
    bw_end(&w, attribute);
    attribute = bw_begin(&w, 2u, 9u, 2u);
    bw_rec(&w, 2u, 2u, (uint64_t[]){1}, 1);
    bw_end(&w, attribute);
    emit_type_block(&w, s);
    if (pixel_sampler) {
        bw_rec(&w, 2u, 7u, (uint64_t[]){strlen(entry) + strlen(intrinsic), strlen(state),
            array_type, 11, first_constant + 1u, NVMTL_AIR_SEM_LINK_INTERNAL, 4, 0}, 8);
    }
    emit_function_record(&w, s);
    bw_rec(&w, 2u, 8u, (uint64_t[19]){strlen(entry), strlen(intrinsic), builtin, 0, 1, 0, 1}, 19);
    emit_const_block(&w, s, s->mconst, s->nmconst);
    emit_metadata_block(&w, s);
    emit_function_block(&w, s);
    bw_end(&w, module);
    char names[sizeof entry + sizeof intrinsic + sizeof state];
    snprintf(names, sizeof names, "%s%s%s", entry, intrinsic, pixel_sampler ? state : "");
    emit_strtab_block(&w, names);
    fx->size = w.bit / 8u;
    memcpy(fx->data, w.buf, fx->size);
}

#endif
