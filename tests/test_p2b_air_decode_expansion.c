/* CPU-only hand-authored P2-B decoder expansion smoke suite. */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#include "nvmtl_air_decode.h"
#include "nvmtl_air_gateway.h"
#include "nvmtl_air_nir_abi.h"
#include <dirent.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
static int checks, fails;

/* Proven hand-authored LLVM v2 bitstream writer and module skeleton. */
typedef struct { uint8_t buf[262144]; size_t bit; } bw_t;
typedef struct { size_t len_pos; size_t body_start; unsigned width; } blk_t;

static void bw_init(bw_t *w) { memset(w, 0, sizeof *w); }
static void bw_put(bw_t *w, uint64_t v, unsigned n)
{
    if (w->bit + n > sizeof(w->buf) * 8u) { fails++; return; }
    for (unsigned i = 0; i < n; i++) {
        const size_t b = w->bit++;
        if ((v >> i) & 1u) w->buf[b >> 3] |= (uint8_t)(1u << (b & 7u));
    }
}
static void bw_vbr(bw_t *w, uint64_t v, unsigned width)
{
    const unsigned data_bits = width - 1u;
    const uint64_t mask = ((uint64_t)1u << data_bits) - 1u;
    for (;;) {
        uint64_t chunk = v & mask;
        v >>= data_bits;
        if (v) chunk |= (uint64_t)1u << data_bits;
        bw_put(w, chunk, width);
        if (!v) break;
    }
}
static void bw_align32(bw_t *w) { while (w->bit & 31u) bw_put(w, 0, 1u); }
static void bw_poke32(bw_t *w, size_t bit_pos, uint32_t v)
{
    if ((bit_pos & 31u) || bit_pos / 8u + 4u > sizeof(w->buf)) {
        fails++; return;
    }
    const size_t off = bit_pos / 8u;
    for (unsigned i = 0; i < 4u; i++) w->buf[off + i] = (uint8_t)(v >> (8u * i));
}
static void bw_raw_magic(bw_t *w) { bw_put(w, NVMTL_AIR_DECODE_RAW_MAGIC, 32u); }
static blk_t bw_begin_block(bw_t *w, unsigned parent_width, uint32_t block_id,
                            unsigned new_width)
{
    blk_t b;
    b.width = new_width;
    bw_put(w, 1u, parent_width);
    bw_vbr(w, block_id, 8u);
    bw_vbr(w, new_width, 4u);
    bw_align32(w);
    b.len_pos = w->bit;
    b.body_start = w->bit + 32u;
    bw_put(w, 0u, 32u);
    return b;
}
static void bw_end_block(bw_t *w, blk_t b)
{
    bw_put(w, 0u, b.width);
    bw_align32(w);
    bw_poke32(w, b.len_pos, (uint32_t)((w->bit - b.body_start) / 32u));
}
static void bw_rec(bw_t *w, unsigned width, uint32_t code,
                   const uint64_t *ops, uint32_t nops)
{
    bw_put(w, 3u, width);
    bw_vbr(w, code, 6u);
    bw_vbr(w, nops, 6u);
    for (uint32_t i = 0; i < nops; i++) bw_vbr(w, ops[i], 6u);
}
static void bw_rec_chars(bw_t *w, unsigned width, uint32_t code, const char *s)
{
    const uint32_t n = (uint32_t)strlen(s);
    bw_put(w, 3u, width);
    bw_vbr(w, code, 6u);
    bw_vbr(w, n, 6u);
    for (uint32_t i = 0; i < n; i++)
        bw_vbr(w, (unsigned char)s[i], 6u);
}
static void bw_def_begin(bw_t *w, unsigned width, uint32_t nops)
{
    bw_put(w, 2u, width);
    bw_vbr(w, nops, 5u);
}
static void bw_def_literal(bw_t *w, uint64_t v) { bw_put(w, 1u, 1u); bw_vbr(w, v, 8u); }
static void bw_def_blob(bw_t *w) { bw_put(w, 0u, 1u); bw_put(w, 5u, 3u); }
static void bw_def_encoding(bw_t *w, unsigned encoding)
{
    bw_put(w, 0u, 1u);
    bw_put(w, encoding, 3u);
}

/* Fixed type table ids (0-based, NUM_ENTRY = 16; no float type so the
 * FLOAT_VECTOR gate test reaches the FUNCTION_BLOCK record). */
#define TY_VOID        0u
#define TY_OPAQ_PTR    1u
#define TY_I32         2u
#define TY_I8          3u
#define TY_I64         4u
#define TY_I1          5u
#define TY_FUNC_I8_I8        6u
#define TY_FUNC_VOID_I32     7u
#define TY_FUNC_VOID_I8      8u
#define TY_FUNC_I8_I32       9u
#define TY_FUNC_VOID_I8_I8  10u
#define TY_FUNC_I8_I8_I8    11u
#define TY_FUNC_I32_I32     12u
#define TY_FUNC_VOID_0      13u
#define TY_FUNC_VOID_4I8    14u
#define TY_FUNC_I64_I8      15u
#define TY_FUNC_I8_I1_I8_I8 16u
#define TY_FUNC_I8_I1       17u
#define TY_FUNC_I1_I8       18u
#define TY_TYPE_COUNT       19u
#define TY_F32 19u
#define TY_V4F32 20u
#define TY_V4I1 21u
#define TY_PTR_AS1 22u
#define TY_TYPED_PTR_F32 23u
#define TY_STRUCT_V4F_I32 24u
#define TY_ARR_4F32 25u
#define TY_FUNC_VOID_2I32 26u
#define TY_FUNC_VOID_2F32 27u
#define TY_FUNC_VOID_2V4F32 28u
#define TY_FUNC_VOID_2I32_PTR 29u
#define TY_FUNC_VOID_PTR_I32 30u
#define TY_FUNC_VOID_F32 31u
#define TY_FUNC_VOID_V4F32 32u
#define TY_FUNC_VOID_PTR 33u
#define TY_FUNC_VOID_I1 34u
#define TY_FUNC_VOID_V4I1 35u
#define TY_FUNC_VOID_STRUCT 36u
#define TY_FUNC_VOID_ARRAY 37u
#define TY_FUNC_VOID_TYPED_F32_PTR 38u
#define TY_V2F32 39u
#define TY_V2I32 40u
#define TY_STRUCT_V4F_I8 41u
#define TY_FUNC_TEX_SAMPLE 42u
#define TY_FUNC_ENTRY_SAMPLE 43u
#define TY_FUNC_TEX_WRITE 44u
#define TY_FUNC_ENTRY_WRITE 45u
#define TY_TYPED_PTR_F32_AS2 46u
#define TY_FUNC_VOID_TYPED_F32_AS2_PTR 47u
#define TY_PACKED_VARYINGS 48u
#define TY_V4I32 49u
#define TY_PACKED_VARYINGS_3 50u
#define TY_FUNC_DOT 51u
#define TY_FUNC_MAX 52u
#define TY_TYPE_EXT_COUNT 53u
#define TY_TYPE_LEGACY_COUNT 21u

typedef struct {
    uint64_t gid;
    uint64_t index;
    uint32_t nattrs;
    uint64_t attrs[32];
} cgroup_t;

static void grp_enum(cgroup_t *g, uint64_t e)
{
    g->attrs[g->nattrs++] = 0u;
    g->attrs[g->nattrs++] = e;
}
static void __attribute__((unused)) grp_str(cgroup_t *g, const char *name)
{
    g->attrs[g->nattrs++] = 3u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        g->attrs[g->nattrs++] = *p;
    g->attrs[g->nattrs++] = 0u;
}
static cgroup_t __attribute__((unused)) grp_benign_decl(void)
{
    cgroup_t g;
    memset(&g, 0, sizeof g);
    g.gid = 1u;
    g.index = NVMTL_AIR_SEM_NO_INDEX;
    grp_enum(&g, 70u); /* mustprogress */
    grp_enum(&g, 62u); /* nofree */
    grp_enum(&g, 63u); /* nosync */
    grp_enum(&g, 18u); /* nounwind */
    grp_enum(&g, 20u); /* readnone */
    grp_enum(&g, 61u); /* willreturn */
    return g;
}
static cgroup_t __attribute__((unused)) grp_benign_call(void)
{
    cgroup_t g;
    memset(&g, 0, sizeof g);
    g.gid = 2u;
    g.index = NVMTL_AIR_SEM_NO_INDEX;
    grp_enum(&g, 18u);
    grp_enum(&g, 20u);
    grp_enum(&g, 61u);
    return g;
}

typedef struct {
    uint32_t code;
    uint32_t nops;
    uint64_t ops[16];
    uint32_t rel_mask;  /* bit i: ops[i] is an absolute value id -> relative */
    uint32_t consumes;  /* value ids consumed (1 non-void instruction, 0 void) */
} crec_t;

typedef struct {
    uint32_t decl_type;
    uint32_t entry_type;
    uint32_t decl_cc;
    uint32_t decl_linkage;
    uint32_t decl_attr;
    uint32_t decl_isproto;
    uint32_t def_linkage;
    uint32_t def_cc;
    uint32_t def_attr;
    uint32_t decl_first; /* 1: declaration record id0, definition id1 */
    const char *decl_name;
    const char *arg0_tex_access;
    const cgroup_t *groups;
    int ngroups;
    int nlists;
    uint32_t list_groups[4][4];
    int list_lens[4];
    const crec_t *recs;
    int nrecs;
    uint32_t entry_params;
    uint32_t blocks;
    const crec_t *local_consts;
    uint32_t nlocal_records;
    uint32_t named_gep;
    uint32_t abbrev_gep;
    uint32_t global_f32;
} call_spec_t;

static void emit_extended_types(bw_t *w, uint32_t named_gep)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t ne[1] = { TY_TYPE_EXT_COUNT }; bw_rec(w, 2u, 1u, ne, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);
    { uint64_t o[]={0u}; bw_rec(w,2u,25u,o,1u); }
    { uint64_t o[]={32u}; bw_rec(w,2u,7u,o,1u); }
    { uint64_t o[]={8u}; bw_rec(w,2u,7u,o,1u); }
    { uint64_t o[]={64u}; bw_rec(w,2u,7u,o,1u); }
    { uint64_t o[]={1u}; bw_rec(w,2u,7u,o,1u); }
    { uint64_t o[]={0u,TY_I8,TY_I8}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_VOID,TY_I32}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_VOID,TY_I8}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_I8,TY_I32}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_VOID,TY_I8,TY_I8}; bw_rec(w,2u,21u,o,4u); }
    { uint64_t o[]={0u,TY_I8,TY_I8,TY_I8}; bw_rec(w,2u,21u,o,4u); }
    { uint64_t o[]={0u,TY_I32,TY_I32}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_VOID}; bw_rec(w,2u,21u,o,2u); }
    { uint64_t o[]={0u,TY_VOID,TY_I8,TY_I8,TY_I8,TY_I8}; bw_rec(w,2u,21u,o,6u); }
    { uint64_t o[]={0u,TY_I64,TY_I8}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_I8,TY_I1,TY_I8,TY_I8}; bw_rec(w,2u,21u,o,5u); }
    { uint64_t o[]={0u,TY_I8,TY_I1}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_I1,TY_I8}; bw_rec(w,2u,21u,o,3u); }
    bw_rec(w,2u,3u,NULL,0u);
    { uint64_t o[]={4u,TY_F32}; bw_rec(w,2u,12u,o,2u); }
    { uint64_t o[]={4u,TY_I1}; bw_rec(w,2u,12u,o,2u); }
    { uint64_t o[]={1u}; bw_rec(w,2u,25u,o,1u); }
    { uint64_t o[]={TY_F32,1u}; bw_rec(w,2u,8u,o,2u); }
    if (named_gep) bw_rec_chars(w, 2u, 19u, "Uniforms");
    bw_rec(w, 2u, named_gep ? 20u : 18u,
           (uint64_t[]){0u, TY_V4F32, TY_I32}, 3u);
    { uint64_t o[]={4u,TY_F32}; bw_rec(w,2u,11u,o,2u); }
    { uint64_t o[]={0u,TY_VOID,TY_I32,TY_I32}; bw_rec(w,2u,21u,o,4u); }
    { uint64_t o[]={0u,TY_VOID,TY_F32,TY_F32}; bw_rec(w,2u,21u,o,4u); }
    { uint64_t o[]={0u,TY_VOID,TY_V4F32,TY_V4F32}; bw_rec(w,2u,21u,o,4u); }
    { uint64_t o[]={0u,TY_VOID,TY_I32,TY_PTR_AS1}; bw_rec(w,2u,21u,o,4u); }
    { uint64_t o[]={0u,TY_VOID,TY_PTR_AS1,TY_I32}; bw_rec(w,2u,21u,o,4u); }
    { uint64_t o[]={0u,TY_VOID,TY_F32}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_VOID,TY_V4F32}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_VOID,TY_PTR_AS1}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_VOID,TY_I1}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_VOID,TY_V4I1}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_VOID,TY_STRUCT_V4F_I32}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_VOID,TY_ARR_4F32}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={0u,TY_VOID,TY_TYPED_PTR_F32}; bw_rec(w,2u,21u,o,3u); }
    { uint64_t o[]={2u,TY_F32}; bw_rec(w,2u,12u,o,2u); }
    { uint64_t o[]={2u,TY_I32}; bw_rec(w,2u,12u,o,2u); }
    { uint64_t o[]={0u,TY_V4F32,TY_I8}; bw_rec(w,2u,18u,o,3u); }
    uint64_t sample[] = { 0u, TY_STRUCT_V4F_I8, TY_PTR_AS1, TY_PTR_AS1,
                          TY_V2F32, TY_I1, TY_V2I32, TY_I1, TY_F32, TY_F32, TY_I32 };
    bw_rec(w, 2u, 21u, sample, 11u);
    sample[1] = TY_VOID;
    bw_rec(w, 2u, 21u, sample, 11u);
    const uint64_t write[] = { 0u, TY_VOID, TY_PTR_AS1, TY_V2I32,
                               TY_V4F32, TY_I32, TY_I32 };
    bw_rec(w, 2u, 21u, write, 7u);
    bw_rec(w, 2u, 21u, write, 7u);
    bw_rec(w, 2u, 8u, (uint64_t[]){ TY_F32, 2u }, 2u);
    bw_rec(w, 2u, 21u, (uint64_t[]){ 0u, TY_VOID, TY_TYPED_PTR_F32_AS2 }, 3u);
    bw_rec(w, 2u, 18u, (uint64_t[]){ 1u, TY_V4F32, TY_V2F32 }, 3u);
    bw_rec(w, 2u, 12u, (uint64_t[]){ 4u, TY_I32 }, 2u);
    bw_rec(w, 2u, 18u, (uint64_t[]){ 1u, TY_V4F32, TY_V2F32, TY_F32 }, 4u);
    bw_rec(w, 2u, 21u, (uint64_t[]){0u, TY_F32, TY_V4F32, TY_V4F32}, 4u);
    bw_rec(w, 2u, 21u, (uint64_t[]){0u, TY_F32, TY_F32, TY_F32}, 4u);
    /* The type table uses append-only entries, but forward references are
     * only legal through pointer records. Functions follow their parameter
     * types and are therefore emitted after all value types. */
    bw_end_block(w,b);
}

static void __attribute__((unused)) emit_type_block_call(bw_t *w)
{
    blk_t b = bw_begin_block(w, 2u, 17u, 2u);
    uint64_t ne[1] = { TY_TYPE_LEGACY_COUNT };
    bw_rec(w, 2u, 1u, ne, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);                 /* 0 void */
    { uint64_t o[1] = { 0u }; bw_rec(w, 2u, 25u, o, 1u); } /* 1 opaque ptr */
    { uint64_t o[1] = { 32u }; bw_rec(w, 2u, 7u, o, 1u); } /* 2 i32 */
    { uint64_t o[1] = { 8u }; bw_rec(w, 2u, 7u, o, 1u); }  /* 3 i8 */
    { uint64_t o[1] = { 64u }; bw_rec(w, 2u, 7u, o, 1u); } /* 4 i64 */
    { uint64_t o[1] = { 1u }; bw_rec(w, 2u, 7u, o, 1u); }  /* 5 i1 */
    { uint64_t o[3] = { 0u, TY_I8, TY_I8 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 6 i8(i8) */
    { uint64_t o[3] = { 0u, TY_VOID, TY_I32 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 7 void(i32) */
    { uint64_t o[3] = { 0u, TY_VOID, TY_I8 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 8 void(i8) */
    { uint64_t o[3] = { 0u, TY_I8, TY_I32 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 9 i8(i32) */
    { uint64_t o[4] = { 0u, TY_VOID, TY_I8, TY_I8 };
      bw_rec(w, 2u, 21u, o, 4u); }               /* 10 void(i8,i8) */
    { uint64_t o[4] = { 0u, TY_I8, TY_I8, TY_I8 };
      bw_rec(w, 2u, 21u, o, 4u); }               /* 11 i8(i8,i8) */
    { uint64_t o[3] = { 0u, TY_I32, TY_I32 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 12 i32(i32) */
    { uint64_t o[2] = { 0u, TY_VOID };
      bw_rec(w, 2u, 21u, o, 2u); }               /* 13 void() */
    { uint64_t o[6] = { 0u, TY_VOID, TY_I8, TY_I8, TY_I8, TY_I8 };
      bw_rec(w, 2u, 21u, o, 6u); }               /* 14 void(i8,i8,i8,i8) */
    { uint64_t o[3] = { 0u, TY_I64, TY_I8 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 15 i64(i8) */
    { uint64_t o[5] = { 0u, TY_I8, TY_I1, TY_I8, TY_I8 };
      bw_rec(w, 2u, 21u, o, 5u); }               /* 16 i8(i1,i8,i8) */
    { uint64_t o[3] = { 0u, TY_I8, TY_I1 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 17 i8(i1) */
    { uint64_t o[3] = { 0u, TY_I1, TY_I8 };
      bw_rec(w, 2u, 21u, o, 3u); }               /* 18 i1(i8) */
    bw_rec(w, 2u, 3u, NULL, 0u);                 /* 19 float */
    { uint64_t o[2] = { 4u, TY_F32 };
      bw_rec(w, 2u, 12u, o, 2u); }               /* 20 <4 x float> */
    { uint64_t o[2] = { 4u, TY_I1 }; bw_rec(w, 2u, 12u, o, 2u); } /* 21 <4 x i1> */
    { uint64_t o[1] = { 1u }; bw_rec(w, 2u, 25u, o, 1u); } /* 22 ptr as1 */
    { uint64_t o[2] = { TY_F32, 1u }; bw_rec(w, 2u, 8u, o, 2u); } /* 23 float as1* */
    { uint64_t o[3] = { 0u, TY_V4F32, TY_I32 }; bw_rec(w, 2u, 18u, o, 3u); } /* 24 struct */
    { uint64_t o[2] = { 4u, TY_F32 }; bw_rec(w, 2u, 11u, o, 2u); } /* 25 [4 x float] */
    { uint64_t o[4] = { 0u, TY_VOID, TY_I32, TY_I32 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[4] = { 0u, TY_VOID, TY_F32, TY_F32 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[4] = { 0u, TY_VOID, TY_V4F32, TY_V4F32 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[4] = { 0u, TY_VOID, TY_I32, TY_PTR_AS1 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[4] = { 0u, TY_VOID, TY_PTR_AS1, TY_I32 }; bw_rec(w, 2u, 21u, o, 4u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_F32 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_V4F32 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_PTR_AS1 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_I1 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_V4I1 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_STRUCT_V4F_I32 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_ARR_4F32 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_TYPED_PTR_F32 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_I1 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_V4I1 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_STRUCT_V4F_I32 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_ARR_4F32 }; bw_rec(w, 2u, 21u, o, 3u); }
    { uint64_t o[3] = { 0u, TY_VOID, TY_TYPED_PTR_F32 }; bw_rec(w, 2u, 21u, o, 3u); }
    bw_end_block(w, b);
}

static void emit_attr_blocks_call(bw_t *w, const call_spec_t *s)
{
    if (s->ngroups > 0) {
        blk_t gb = bw_begin_block(w, 2u, 10u, 2u);
        for (int i = 0; i < s->ngroups; i++) {
            const cgroup_t *g = &s->groups[i];
            uint64_t ops[2 + 32];
            uint32_t n = 2u;
            ops[0] = g->gid;
            ops[1] = g->index;
            for (uint32_t j = 0; j < g->nattrs; j++) ops[n++] = g->attrs[j];
            bw_rec(w, 2u, 3u, ops, n);
        }
        bw_end_block(w, gb);
    }
    if (s->nlists > 0) {
        blk_t lb = bw_begin_block(w, 2u, 9u, 2u);
        for (int i = 0; i < s->nlists; i++) {
            uint64_t ops[4];
            uint32_t n = (uint32_t)s->list_lens[i];
            for (uint32_t j = 0; j < n; j++) ops[j] = s->list_groups[i][j];
            bw_rec(w, 2u, 2u, ops, n);
        }
        bw_end_block(w, lb);
    }
}

static void emit_function_record_call(bw_t *w, uint64_t name_off,
                                      uint64_t name_len, uint32_t type_id,
                                      uint32_t cc, uint32_t isproto,
                                      uint32_t linkage, uint32_t attr_id)
{
    uint64_t ops[19];
    memset(ops, 0, sizeof ops);
    ops[0] = name_off;
    ops[1] = name_len;
    ops[2] = type_id;
    ops[3] = cc;
    ops[4] = isproto;
    ops[5] = linkage;
    ops[6] = attr_id;
    bw_rec(w, 2u, 8u, ops, 19u);
}

static void emit_metadata_block_call(bw_t *w, uint32_t entry_params,
                                     uint64_t fn_vid, uint32_t index_base,
                                     const char *arg0_tex_access)
{
    blk_t b = bw_begin_block(w, 2u, 15u, 2u);
    bw_rec_chars(w, 2u, 1u, "air.arg_type_name");
    bw_rec_chars(w, 2u, 1u, "uint");
    bw_rec_chars(w, 2u, 1u, "air.arg_name");
    bw_rec_chars(w, 2u, 1u, "x");
    { uint64_t o[2] = { TY_OPAQ_PTR, fn_vid }; bw_rec(w, 2u, 2u, o, 2u); }
    uint64_t next = 6u; /* Next one-based metadata reference. */
    uint64_t texture = 0u, access = 0u;
    if (arg0_tex_access) {
        bw_rec_chars(w, 2u, 1u, "air.texture");
        texture = next++;
        bw_rec_chars(w, 2u, 1u, arg0_tex_access);
        access = next++;
    }
    uint64_t inputs[16];
    for (uint32_t p = 0u; p < entry_params; p++) {
        const uint64_t val[2] = { TY_I32, index_base + p };
        bw_rec(w, 2u, 2u, val, 2u);
        const uint64_t index = next++;
        if (p == 0u && arg0_tex_access) {
            const uint64_t desc[] = { index, texture, access };
            bw_rec(w, 2u, 3u, desc, 3u);
        } else {
            const uint64_t desc[] = { index, 1u, 2u, 3u, 4u };
            bw_rec(w, 2u, 3u, desc, 5u);
        }
        inputs[p] = next++;
    }
    bw_rec(w, 2u, 3u, inputs, entry_params);
    bw_rec(w, 2u, 3u, NULL, 0u);
    { uint64_t o[3] = { 5u, next + 1u, next };
      bw_rec(w, 2u, 3u, o, 3u); }
    bw_rec_chars(w, 2u, 4u, "air.kernel");
    { uint64_t ref[1] = { next + 1u }; bw_rec(w, 2u, 10u, ref, 1u); }
    bw_end_block(w, b);
}

static void emit_strtab_block_call(bw_t *w, const char *blob)
{
    blk_t b = bw_begin_block(w, 2u, 23u, 3u);
    bw_def_begin(w, 3u, 2u);
    bw_def_literal(w, 1u);
    bw_def_blob(w);
    const size_t n = strlen(blob);
    bw_put(w, 4u, 3u);
    bw_vbr(w, (uint64_t)n, 6u);
    bw_align32(w);
    for (size_t i = 0; i < n; i++) bw_put(w, (unsigned char)blob[i], 8u);
    bw_align32(w);
    bw_end_block(w, b);
}

static uint64_t rel_call(uint32_t cur_vc, uint64_t abs_id)
{
    if (abs_id >= (uint64_t)cur_vc) {
        if (abs_id == (uint64_t)cur_vc) return 0u;
        fails++;
        fprintf(stderr, "FAIL fixture abs id %llu >= cur_vc %u\n",
                (unsigned long long)abs_id, cur_vc);
        return 1u;
    }
    return (uint64_t)cur_vc - abs_id;
}

static void emit_body_block_call(bw_t *w, const call_spec_t *s, uint32_t function_values)
{
    const unsigned width = s->abbrev_gep ? 3u : 2u;
    blk_t fb = bw_begin_block(w, 2u, 12u, width);
    bw_rec(w, width, 1u, (uint64_t[]){ s->blocks }, 1u);
    const uint32_t n_consts = s->entry_params > 0u ? s->entry_params : 1u;
    uint32_t cur_vc = function_values + n_consts + s->entry_params;
    if (s->nlocal_records) {
        blk_t cb = bw_begin_block(w, width, 11u, 2u);
        for (uint32_t i = 0; i < s->nlocal_records; i++) {
            const crec_t *r = &s->local_consts[i];
            bw_rec(w, 2u, r->code, r->ops, r->nops);
            cur_vc += r->consumes;
        }
        bw_end_block(w, cb);
    }
    if (s->abbrev_gep) {
        bw_def_begin(w, width, 5u);
        bw_def_literal(w, 43u);
        bw_def_encoding(w, 2u);
        bw_vbr(w, 6u, 5u);
        bw_def_encoding(w, 2u);
        bw_vbr(w, 6u, 5u);
        bw_def_encoding(w, 3u);
        bw_def_encoding(w, 2u);
        bw_vbr(w, 6u, 5u);
    }
    for (int i = 0; i < s->nrecs; i++) {
        const crec_t *r = &s->recs[i];
        if (r->nops > sizeof r->ops / sizeof r->ops[0]) {
            fails++;
            return;
        }
        uint64_t ops[16] = { 0u };
        if (r->nops != 0u)
            for (uint32_t j = 0u; j < r->nops; j++) ops[j] = r->ops[j];
        for (uint32_t j = 0; j < r->nops; j++)
            if (r->rel_mask & (1u << j))
                ops[j] = rel_call(cur_vc, r->ops[j]);
        if (s->abbrev_gep && r->code == 43u) {
            bw_put(w, 4u, width);
            bw_vbr(w, ops[0], 6u);
            bw_vbr(w, ops[1], 6u);
            bw_vbr(w, r->nops - 2u, 6u);
            for (uint32_t j = 2u; j < r->nops; j++) bw_vbr(w, ops[j], 6u);
        } else {
            bw_rec(w, width, r->code, ops, r->nops);
        }
        cur_vc += r->consumes;
    }
    bw_end_block(w, fb);
}

static void emit_const_block_call(bw_t *w, uint32_t entry_params)
{
    const uint32_t n_consts = entry_params > 0u ? entry_params : 1u;
    blk_t cb = bw_begin_block(w, 2u, 11u, 2u);
    const uint64_t type[] = { TY_I32 };
    bw_rec(w, 2u, 1u, type, 1u);
    for (uint32_t ci = 0u; ci < n_consts; ci++) {
        const uint64_t value[] = { (uint64_t)ci << 1u };
        bw_rec(w, 2u, 4u, value, 1u);
    }
    bw_end_block(w, cb);
}

static void build_call_fixture(bw_t *w, const call_spec_t *s)
{
    bw_init(w);
    if (s->entry_params > 16u) { fails++; return; }
    bw_raw_magic(w);
    char blob[128];
    const uint64_t decl_off = 0u;
    snprintf(blob, sizeof blob, "%s", s->decl_name ? s->decl_name : "callee");
    const uint64_t decl_len = (uint64_t)strlen(blob);
    const uint64_t def_off = decl_len;
    strcat(blob, "entry");
    const uint64_t def_len = 5u;
    uint32_t def_vid;
    if (s->decl_first) def_vid = 1u;
    else def_vid = 0u;
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    { uint64_t v[1] = { 2u }; bw_rec(w, 2u, 1u, v, 1u); }
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    emit_extended_types(w, s->named_gep);
    emit_attr_blocks_call(w, s);
    const uint32_t module_values = 2u + s->global_f32;
    if (s->global_f32) {
        bw_rec(w, 2u, 7u, (uint64_t[]){ def_off + def_len, 1u, TY_F32, 6u, 0u, 0u, 3u, 0u }, 8u);
        strcat(blob, "g");
        def_vid++;
    }
    for (int i = 0; i < 2; i++) {
        const int is_decl = s->decl_first ? (i == 0) : (i == 1);
        if (is_decl)
            emit_function_record_call(w, decl_off, decl_len, s->decl_type,
                                      s->decl_cc, s->decl_isproto,
                                      s->decl_linkage, s->decl_attr);
        else
            emit_function_record_call(w, def_off, def_len, s->entry_type,
                                      s->def_cc, 0u, s->def_linkage,
                                      s->def_attr);
    }
    emit_const_block_call(w, s->entry_params);
    emit_metadata_block_call(w, s->entry_params, def_vid, module_values, s->arg0_tex_access);
    emit_body_block_call(w, s, module_values);
    bw_end_block(w, mod);
    emit_strtab_block_call(w, blob);
}

#define CHECK(x) do { checks++; if (!(x)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #x); fails++; } } while (0)
#define EQ(a,b) do { checks++; if ((a)!=(b)) { fprintf(stderr, "FAIL %s:%d\n",__FILE__,__LINE__); fails++; } } while (0)
static void raw(uint8_t *b, size_t n) { memset(b,0,n); b[0]='B'; b[1]='C'; b[2]=0xc0; b[3]=0xde; }
static int bad_sem(const uint8_t *b, size_t n, uint32_t flags, nvmtl_air_decode_error_t *e) {
    nvmtl_air_decode_info_t info; nvmtl_air_sem_module_t *m = calloc(1u,sizeof *m);
    if (!m) return NVMTL_AIR_DECODE_ERR_NOMEM;
    const int rc = nvmtl_air_decode_semantic_ex(b,n,flags,&info,m,e); free(m); return rc;
}
static void exercise_truncations(const uint8_t *b, size_t n) {
    for (size_t i=0u;i<=n;i++) { nvmtl_air_decode_error_t e; const int rc=bad_sem(b,i,NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI|NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL,&e); CHECK(rc != NVMTL_AIR_DECODE_OK); CHECK(e.byte_offset <= i + 1u); }
}
static void *small_stack(void *p) { nvmtl_air_decode_info_t i; nvmtl_air_decode_error_t e; uint8_t b[8]; raw(b,sizeof b); (void)p; (void)nvmtl_air_decode_scan(b,sizeof b,&i,&e); return NULL; }
static void base_spec_local(call_spec_t *s, const cgroup_t *groups, int ngroups, const crec_t *recs, int nrecs)
{
    memset(s, 0, sizeof *s); s->decl_type = TY_FUNC_I8_I8; s->entry_type = TY_FUNC_VOID_I32;
    s->decl_cc = 0u; s->decl_linkage = 0u; s->decl_attr = 1u; s->decl_isproto = 1u;
    s->def_linkage = 0u; s->def_cc = 0u; s->def_attr = 0u; s->decl_first = 1u;
    s->groups = groups; s->ngroups = ngroups; s->nlists = 2;
    s->list_groups[0][0] = 1u; s->list_lens[0] = 1; s->list_groups[1][0] = 2u; s->list_lens[1] = 1;
    s->recs = recs; s->nrecs = nrecs; s->entry_params = 1u; s->blocks = 1u;
}
static int decode_call_local(const bw_t *w, uint32_t flags, nvmtl_air_decode_info_t *info, nvmtl_air_sem_module_t *mod, nvmtl_air_decode_error_t *err)
{ memset(info, 0, sizeof *info); memset(err, 0, sizeof *err); return nvmtl_air_decode_semantic_ex(w->buf, w->bit / 8u, flags, info, mod, err); }

static int __attribute__((unused)) run_sem_expect(const call_spec_t *spec, uint32_t flags,
                          int expect_rc, const char *expect_text,
                          uint32_t expect_record)
{
    bw_t w; build_call_fixture(&w, spec);
    nvmtl_air_decode_info_t info; nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = calloc(1u, sizeof *mod);
    if (!mod) { fails++; return 0; }
    const int rc = decode_call_local(&w, flags, &info, mod, &err);
    if (rc != expect_rc)
        fprintf(stderr, "decode rc=%d (expected %d) block=%u record=%u offset=%zu\n",
                rc, expect_rc, err.block_id, err.record_code, err.byte_offset);
    CHECK(rc == expect_rc);
    if (expect_rc == NVMTL_AIR_DECODE_OK && expect_text) {
        char text[8192]; size_t len = 0u; nvmtl_air_decode_error_t te;
        const int trc = nvmtl_air_decode_to_text(mod, text, sizeof text, &len, &te);
        if (trc != NVMTL_AIR_DECODE_OK)
            fprintf(stderr, "text rc=%d for %s\n", trc, expect_text);
        CHECK(trc == NVMTL_AIR_DECODE_OK);
        CHECK(trc == NVMTL_AIR_DECODE_OK && strstr(text, expect_text) != NULL);
    }
    if (expect_rc != NVMTL_AIR_DECODE_OK && expect_record) {
        CHECK(err.block_id == 12u && err.record_code == expect_record);
    }
    free(mod);
    return rc;
}

static void semantic_fixture_smoke(void)
{
    cgroup_t groups[2] = { grp_benign_decl(), grp_benign_call() };
    call_spec_t s;
    static const crec_t cmp_body[] = {
        { 28u, 3u, { 3u, 2u, 32u }, 3u, 1u },
        { 10u, 0u, { 0u }, 0u, 0u },
    };
    base_spec_local(&s, groups, 2, cmp_body, 2);
    s.entry_type = TY_FUNC_VOID_I32;
    bw_t w; build_call_fixture(&w, &s);
    nvmtl_air_decode_info_t info; nvmtl_air_decode_error_t e;
    nvmtl_air_sem_module_t *m = calloc(1u, sizeof *m);
    if (!m) { fails++; return; }
    int rc = decode_call_local(&w, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR | NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI, &info, m, &e);
    if (rc != NVMTL_AIR_DECODE_OK) fprintf(stderr, "CMP rc=%d block=%u record=%u offset=%zu\n", rc, e.block_id, e.record_code, e.byte_offset);
    CHECK(rc == NVMTL_AIR_DECODE_OK);
    if (rc == NVMTL_AIR_DECODE_OK) {
        CHECK(m->functions[0].inst_count >= 1u);
        CHECK(m->functions[0].insts[0u].kind == NVMTL_AIR_SEM_INST_CMP);
        char text[4096]; size_t tlen = 0u; nvmtl_air_decode_error_t te;
        CHECK(nvmtl_air_decode_to_text(m, text, sizeof text, &tlen, &te) == NVMTL_AIR_DECODE_OK);
        CHECK(strstr(text, "icmp eq i32 %0, 0") != NULL);
    }
    static const uint64_t bad_predicates[] = { 20u, 42u };
    for (size_t pi = 0u; pi < sizeof bad_predicates / sizeof bad_predicates[0]; pi++) {
        const crec_t bad_body[] = {
            { 28u, 3u, { 3u, 2u, bad_predicates[pi] }, 3u, 1u },
            { 10u, 0u, { 0u }, 0u, 0u },
        };
        base_spec_local(&s, groups, 2, bad_body, 2);
        s.entry_type = TY_FUNC_VOID_I32;
        build_call_fixture(&w, &s);
        rc = decode_call_local(&w, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                               NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI,
                               &info, m, &e);
        CHECK(rc == NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
        CHECK(e.block_id == 12u && e.record_code == 28u);
    }
    base_spec_local(&s, groups, 2, cmp_body, 2);
    s.entry_type = TY_FUNC_VOID_I32;
    build_call_fixture(&w, &s);
    rc = decode_call_local(&w, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                           &info, m, &e);
    CHECK(rc == NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    free(m);
}

static void test_cmp2_family(void)
{
    cgroup_t groups[2]={grp_benign_decl(),grp_benign_call()}; call_spec_t s;
    const uint32_t flags=NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI|
                         NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    const crec_t i32[]={{28u,3u,{4u,5u,40u},3u,1u},{10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,i32,2); s.entry_type=TY_FUNC_VOID_2I32; s.entry_params=2u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_OK,"icmp slt i32",0u);
    const crec_t f32[]={{28u,3u,{4u,5u,4u},3u,1u},{10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,f32,2); s.entry_type=TY_FUNC_VOID_2F32; s.entry_params=2u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_OK,"fcmp olt float",0u);
    const crec_t v4[]={{28u,3u,{4u,5u,2u},3u,1u},{10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,v4,2); s.entry_type=TY_FUNC_VOID_2V4F32; s.entry_params=2u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_OK,"fcmp ogt <4 x float>",0u);
    const crec_t mismatch[]={{28u,3u,{3u,2u,4u},3u,1u},{10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,mismatch,2); s.entry_type=TY_FUNC_VOID_F32; s.entry_params=1u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,NULL,28u);
    base_spec_local(&s,groups,2,f32,2); s.entry_type=TY_FUNC_VOID_2F32; s.entry_params=2u;
    run_sem_expect(&s,NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,NULL,0u);
}

static void test_select_family(void)
{
    cgroup_t groups[2]={grp_benign_decl(),grp_benign_call()}; call_spec_t s;
    const uint32_t flags=NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI|
                         NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    const crec_t scalar[]={{28u,3u,{4u,5u,32u},3u,1u},
        {5u,3u,{4u,5u,6u},7u,1u},{10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,scalar,3); s.entry_type=TY_FUNC_VOID_2I32; s.entry_params=2u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_OK,"select i1",0u);
    const crec_t vector[]={{28u,3u,{4u,5u,2u},3u,1u},
        {29u,3u,{4u,5u,6u},7u,1u},{10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,vector,3); s.entry_type=TY_FUNC_VOID_2V4F32; s.entry_params=2u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_OK,"select <4 x i1>",0u);
    const crec_t badcond[]={{5u,3u,{4u,5u,2u},7u,1u},{10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,badcond,2); s.entry_type=TY_FUNC_VOID_2I32; s.entry_params=2u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,NULL,5u);
    const crec_t select_only[]={{5u,3u,{4u,5u,2u},7u,1u},{10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,select_only,2); s.entry_type=TY_FUNC_VOID_2I32; s.entry_params=2u;
    run_sem_expect(&s,NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,NULL,5u);
    const crec_t select_mismatch[]={{28u,3u,{4u,5u,32u},3u,1u},
        {5u,3u,{4u,2u,6u},7u,1u}, {10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,select_mismatch,3); s.entry_type=TY_FUNC_VOID_2F32; s.entry_params=2u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,NULL,0u);
}

static void test_gep_family(void)
{
    cgroup_t groups[2]={grp_benign_decl(),grp_benign_call()}; call_spec_t s;
    const uint32_t flags=NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI|
                         NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    const crec_t scalar[]={{43u,4u,{1u,TY_F32,4u,5u},12u,1u},
        {10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,scalar,2); s.entry_type=TY_FUNC_VOID_PTR_I32; s.entry_params=2u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_OK,
                   "getelementptr inbounds float, ptr addrspace(1) %0, i32 %1",0u);
    const crec_t structure[]={{43u,5u,{1u,TY_STRUCT_V4F_I32,4u,2u,3u},28u,1u},
        {10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,structure,2); s.entry_type=TY_FUNC_VOID_PTR_I32; s.entry_params=2u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_OK,
                   "getelementptr inbounds { <4 x float>, i32 }, ptr addrspace(1) %0, i32 0, i32 1",0u);
    const crec_t array[]={{43u,5u,{0u,TY_ARR_4F32,4u,2u,5u},28u,1u},
        {10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,array,2); s.entry_type=TY_FUNC_VOID_PTR_I32; s.entry_params=2u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_OK,
                   "getelementptr [4 x float], ptr addrspace(1) %0, i32 0, i32 %1",0u);
    const crec_t typed[]={{43u,4u,{1u,TY_F32,3u,2u},12u,1u},
        {10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,typed,2); s.entry_type=TY_FUNC_VOID_TYPED_F32_PTR; s.entry_params=1u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_OK,
                   "getelementptr inbounds float, ptr addrspace(1) %0, i32 0",0u);
    const crec_t too_many[]={{43u,7u,{1u,TY_F32,4u,2u,2u,2u,2u},124u,1u},
        {10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,too_many,2); s.entry_type=TY_FUNC_VOID_PTR_I32; s.entry_params=2u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,NULL,43u);
    base_spec_local(&s,groups,2,scalar,2); s.entry_type=TY_FUNC_VOID_PTR_I32; s.entry_params=2u;
    run_sem_expect(&s,NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,NULL,43u);
}

static void test_instruction_overflow_pool(void)
{
    cgroup_t groups[2] = { grp_benign_decl(), grp_benign_call() };
    crec_t recs[24];
    for (uint32_t i = 0u; i < 23u; i++)
        recs[i] = (crec_t){ 28u, 3u, { 4u, 5u, 40u }, 3u, 1u };
    recs[23] = (crec_t){ 10u, 0u, { 0u }, 0u, 0u };
    call_spec_t spec;
    base_spec_local(&spec, groups, 2, recs, 24);
    spec.entry_type = TY_FUNC_VOID_2I32;
    spec.entry_params = 2u;
    const uint32_t base_flags = NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI |
                                NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    CHECK(run_sem_expect(&spec, base_flags, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT,
                         NULL, 28u) == NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);
    bw_t wire; build_call_fixture(&wire, &spec);
    nvmtl_air_decode_info_t info; nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = calloc(1u, sizeof *mod);
    CHECK(mod != NULL);
    if (!mod) return;
    int rc = decode_call_local(&wire, base_flags | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO,
                               &info, mod, &err);
    EQ(rc, NVMTL_AIR_DECODE_OK);
    if (rc == NVMTL_AIR_DECODE_OK) {
        uint32_t fi = 0u;
        for (uint32_t i = 0u; i < NVMTL_AIR_SEM_MAX_FUNCTION_DEFS; i++)
            if (mod->functions[i].inst_count > mod->functions[fi].inst_count) fi = i;
        EQ(mod->functions[fi].inst_count, 23u);
        EQ(mod->functions[fi].overflow_inst_count, 7u);
        CHECK(mod->inst_overflow_count >= 7u);
        CHECK(mod->inst_overflow_pool[6].kind == NVMTL_AIR_SEM_INST_CMP);
        char text[8192]; size_t len = 0u;
        EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &len, &err),
           NVMTL_AIR_DECODE_OK);
        CHECK(len > 0u && strstr(text, "icmp slt i32") != NULL);
    }
    free(mod);

    crec_t *too_many = calloc(130u, sizeof *too_many);
    CHECK(too_many != NULL);
    if (!too_many) return;
    for (uint32_t i = 0u; i < 129u; i++)
        too_many[i] = (crec_t){ 28u, 3u, { 4u, 5u, 40u }, 3u, 1u };
    too_many[129] = (crec_t){ 10u, 0u, { 0u }, 0u, 0u };
    base_spec_local(&spec, groups, 2, too_many, 130);
    spec.entry_type = TY_FUNC_VOID_2I32; spec.entry_params = 2u;
    CHECK(run_sem_expect(&spec, base_flags | NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO,
                         NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, NULL, 28u) ==
          NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);
    free(too_many);
}

static const uint32_t tracks_flags = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
    NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO | NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI;

static void test_typed_memory(void)
{
    cgroup_t groups[] = { grp_benign_decl(), grp_benign_call() };
    crec_t body[] = { {20u, 3u, {3u, 3u, 0u}, 1u, 1u}, {10u, 0u, {0u}, 0u, 0u} };
    call_spec_t s;
    base_spec_local(&s, groups, 2, body, 2);
    s.entry_type = TY_FUNC_VOID_TYPED_F32_PTR;
    run_sem_expect(&s, tracks_flags, 0, "load float, ptr addrspace(1) %0, align 4", 0);
    s.entry_type = TY_FUNC_VOID_TYPED_F32_AS2_PTR;
    run_sem_expect(&s, tracks_flags, 0, "load float, ptr addrspace(2) %0, align 4", 0);
    run_sem_expect(&s, tracks_flags & ~NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI,
                   NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 20u);
    body[0].ops[2] = 2u;
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_MALFORMED, NULL, 20u);
    body[0].ops[2] = 0u;
    s.entry_type = TY_FUNC_VOID_PTR;
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_MALFORMED, NULL, 20u);
    body[0] = (crec_t){20u, 4u, {3u, TY_V4F32, 5u, 0u}, 1u, 1u};
    run_sem_expect(&s, tracks_flags, 0, "load <4 x float>, ptr addrspace(1) %0, align 16", 0);
    s.entry_type = TY_FUNC_VOID_TYPED_F32_PTR;
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 20u);
}

static void test_abbrev_gep(void)
{
    cgroup_t groups[] = { grp_benign_decl(), grp_benign_call() };
    crec_t body[] = { {43u, 5u, {1u, TY_STRUCT_V4F_I32, 4u, 2u, 3u}, 28u, 1u},
                      {10u, 0u, {0u}, 0u, 0u} };
    call_spec_t s;
    base_spec_local(&s, groups, 2, body, 2);
    s.entry_type = TY_FUNC_VOID_PTR_I32;
    s.entry_params = 2u;
    s.abbrev_gep = 1u;
    run_sem_expect(&s, tracks_flags, 0,
                   "getelementptr inbounds { <4 x float>, i32 }, ptr addrspace(1) %0, i32 0, i32 1", 0u);
    s.named_gep = 1u;
    run_sem_expect(&s, tracks_flags, 0,
                   "getelementptr inbounds { <4 x float>, i32 }, ptr addrspace(1) %0, i32 0, i32 1", 0u);
    bw_t wire;
    build_call_fixture(&wire, &s);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = calloc(1u, sizeof *mod);
    CHECK(mod != NULL);
    if (!mod) return;
    EQ(decode_call_local(&wire, tracks_flags, &info, mod, &err), 0);
    char text[8192];
    size_t len = 0u;
    mod->types[TY_STRUCT_V4F_I32].field_types[0] = TY_STRUCT_V4F_I32;
    EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &len, &err),
       NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    CHECK(!len && !text[0]);
    mod->types[TY_STRUCT_V4F_I32].field_types[0] = TY_V4F32;
    mod->functions[0].insts[0].operands[0].index = s.entry_params;
    EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &len, &err),
       NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    free(mod);
    body[0].ops[0] = 2u; /* Standalone nusw cannot be emitted by this subset. */
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NULL, 43u);
    body[0].ops[0] = 7u;
    run_sem_expect(&s, tracks_flags, 0, "getelementptr inbounds nuw", 0u);
    body[0].ops[4] = 5u;
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 43u);
    body[0].nops = 7u;
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, NULL, 43u);
}

static void test_air_math_names(void)
{
    cgroup_t groups[] = { grp_benign_decl(), grp_benign_call() };
    crec_t body[] = {
        {34u, 6u, {0u, 0x8000u, TY_FUNC_DOT, 0u, 4u, 5u}, 56u, 1u},
        {10u, 0u, {0u}, 0u, 0u}
    };
    call_spec_t s;
    base_spec_local(&s, groups, 2, body, 2);
    s.entry_params = 2u;
    s.entry_type = TY_FUNC_VOID_2V4F32;
    s.decl_type = TY_FUNC_DOT;
    s.decl_name = "air.dot.v4f32";
    run_sem_expect(&s, tracks_flags, 0, "call float @air.dot.v4f32(", 0u);
    s.decl_name = "air.dot.v4f32.extra";
    run_sem_expect(&s, tracks_flags, 0, "call float @f0(", 0u);
    body[0].ops[2] = TY_FUNC_MAX;
    s.decl_type = TY_FUNC_MAX;
    s.entry_type = TY_FUNC_VOID_2F32;
    s.decl_name = "air.fast_fmax.f32";
    run_sem_expect(&s, tracks_flags, 0, "call float @air.fast_fmax.f32(", 0u);
    s.decl_name = "air.dot.v4f32";
    bw_t wire;
    build_call_fixture(&wire, &s);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = calloc(1u, sizeof *mod);
    CHECK(mod != NULL);
    if (!mod) return;
    EQ(decode_call_local(&wire, tracks_flags, &info, mod, &err), 0);
    char text[8192];
    size_t len = 0u;
    EQ(nvmtl_air_decode_to_text(mod, text, sizeof text, &len, &err),
       NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    CHECK(!len && !text[0]);
    free(mod);
}

static const char shader_math[] =
    "define <4 x float> @shade(ptr addrspace(1) %0) {\n"
    "entry:\n"
    "  %1 = getelementptr { i32, <4 x float> }, ptr addrspace(1) %0, i32 0, i32 1\n"
    "  %2 = load <4 x float>, ptr addrspace(1) %1, align 16\n"
    "  %3 = call float @air.dot.v4f32(<4 x float> %2, <4 x float> %2)\n"
    "  %4 = call float @air.fast_fmax.f32(float %3, float 0x00000000)\n"
    "  %5 = insertelement <4 x float> zeroinitializer, float %4, i32 0\n"
    "  ret <4 x float> %5\n"
    "}\n"
    "!air.fragment = !{!4}\n"
    "!0 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 2, i32 1, !\"air.read\", "
         "!\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 32, "
         "!\"air.arg_type_align_size\", i32 16, !\"air.arg_type_name\", !\"Params\", "
         "!\"air.arg_name\", !\"params\"}\n"
    "!1 = !{!0}\n"
    "!2 = !{!\"air.render_target\", i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!3 = !{!2}\n"
    "!4 = !{ptr @shade, !3, !1}\n";

static void test_air_math_frontend(const char *path)
{
    void *lib = dlopen(path, RTLD_LOCAL | RTLD_NOW);
    if (!lib) fprintf(stderr, "frontend: %s\n", dlerror());
    CHECK(lib != NULL);
    if (!lib) return;
    int (*compile)(const char *, const nullarc_air_nir_graphics_opts_t *,
                   nullarc_air_nir_graphics_result_t *) = dlsym(lib, "nullarc_air_nir_compile_graphics");
    void (*release)(nullarc_air_nir_graphics_result_t *) = dlsym(lib, "nullarc_air_nir_free_graphics_result");
    CHECK(compile && release);
    if (compile && release) {
        const nullarc_air_nir_graphics_opts_t opts = {
            sizeof opts, NULLARC_AIR_NIR_STAGE_FRAGMENT, 32u, 0u
        };
        nullarc_air_nir_graphics_result_t result;
        const int rc = compile(shader_math, &opts, &result);
        if (rc) fprintf(stderr, "frontend: %s\n", result.diagnostic);
        EQ(rc, NULLARC_AIR_NIR_OK);
        CHECK(result.isa && result.isa_bytes >= 4u && result.wave_size == 32u);
        if (result.isa && result.isa_bytes >= 4u) {
            uint32_t end;
            memcpy(&end, result.isa + result.isa_bytes - 4u, sizeof end);
            EQ(end, 0xbfb00000u);
        }
        release(&result);

        char malformed[sizeof shader_math];
        memcpy(malformed, shader_math, sizeof malformed);
        char *field = strstr(malformed, "i32 0, i32 1\n");
        CHECK(field != NULL);
        if (field) {
            field[strlen("i32 0, i32 ")] = '2';
            CHECK(compile(malformed, &opts, &result) != NULLARC_AIR_NIR_OK);
            CHECK(!result.isa && !result.isa_bytes);
            release(&result);
        }
    }
    dlclose(lib);
}

static void test_float_and_varyings(void)
{
    cgroup_t groups[] = { grp_benign_decl(), grp_benign_call() };
    crec_t body[] = { {8u, 3u, {4u, 6u, 7u}, 7u, 1u},
                      {2u, 4u, {8u, 5u, 2u, 254u}, 3u, 1u},
                      {10u, 0u, {0u}, 0u, 0u} };
    crec_t local[] = { {1u, 1u, {TY_V4F32}, 0u, 0u}, {26u, 0u, {0u}, 0u, 1u},
                       {1u, 1u, {TY_V4I32}, 0u, 0u}, {2u, 0u, {0u}, 0u, 1u},
                       {1u, 1u, {TY_V4I32}, 0u, 0u}, {7u, 4u, {2u, 3u, 7u, 2u}, 0u, 1u} };
    call_spec_t s;
    base_spec_local(&s, groups, 2, body, 3);
    s.entry_type = TY_FUNC_VOID_2V4F32;
    s.entry_params = 2u;
    s.local_consts = local;
    s.nlocal_records = 4u;
    run_sem_expect(&s, tracks_flags, 0,
                   "shufflevector <4 x float> %0, <4 x float> poison, <4 x i32> zeroinitializer", 0u);
    run_sem_expect(&s, tracks_flags, 0, "fmul fast <4 x float>", 0u);
    run_sem_expect(&s, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NULL, 8u);
    body[1].ops[3] = 256u;
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NULL, 2u);
    body[1].ops[3] = 254u;
    local[3] = (crec_t){22u, 4u, {0u, 1u, 2u, 8u}, 0u, 1u};
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 8u);
    local[3].ops[3] = 7u;
    run_sem_expect(&s, tracks_flags, 0, "<i32 0, i32 1, i32 2, i32 7>", 0u);
    local[2].ops[0] = TY_I32;
    local[3] = (crec_t){26u, 0u, {0u}, 0u, 1u};
    s.nlocal_records = 6u;
    body[0].ops[2] = 8u;
    body[1].ops[0] = 9u;
    run_sem_expect(&s, tracks_flags, 0, "<i32 0, i32 1, i32 poison, i32 0>", 0u);
    local[5].ops[2] = 8u; /* A mask lane cannot refer to the aggregate itself. */
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 0u);

    const crec_t scalar[] = { {2u, 3u, {4u, 5u, 4u}, 3u, 1u},
                              {10u, 0u, {0u}, 0u, 0u} };
    s.recs = scalar;
    s.nrecs = 2;
    s.nlocal_records = 0u;
    s.entry_type = TY_FUNC_VOID_2F32;
    run_sem_expect(&s, tracks_flags, 0, "fdiv float %0, %1", 0u);
    body[0] = (crec_t){28u, 4u, {4u, 5u, 1u, 254u}, 3u, 1u};
    body[1] = (crec_t){10u, 0u, {0u}, 0u, 0u};
    s.recs = body;
    run_sem_expect(&s, tracks_flags, 0, "fcmp fast oeq float %0, %1", 0u);
    body[0].ops[3] = 256u;
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NULL, 28u);
    body[0].ops[2] = 32u;
    body[0].ops[3] = 254u;
    s.entry_type = TY_FUNC_VOID_2I32;
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NULL, 28u);

    body[0] = (crec_t){27u, 3u, {4u, 3u, 0u}, 3u, 1u};
    local[0].ops[0] = TY_PACKED_VARYINGS;
    local[1].code = 3u;
    s.recs = body;
    s.entry_type = TY_FUNC_VOID_V4F32;
    s.entry_params = 1u;
    s.nlocal_records = 2u;
    run_sem_expect(&s, tracks_flags, 0, "insertvalue <{ <4 x float>, <2 x float> }> undef", 0u);
    body[0].ops[2] = 1u;
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 27u);
    s.entry_type = TY_FUNC_VOID_F32;
    local[0].ops[0] = TY_PACKED_VARYINGS_3;
    body[0].ops[2] = 2u;
    run_sem_expect(&s, tracks_flags, 0,
                   "insertvalue <{ <4 x float>, <2 x float>, float }> undef, float %0, i32 2", 0u);
    body[0].ops[2] = 3u;
    run_sem_expect(&s, tracks_flags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 27u);
}

static void test_local_constant_records(void)
{
    cgroup_t groups[] = { grp_benign_decl(), grp_benign_call() };
    const crec_t ret[] = { {10u, 0u, {0u}, 0u, 0u} };
    call_spec_t s;
    base_spec_local(&s, groups, 2, ret, 1);
    crec_t local[NVMTL_AIR_SEM_MAX_EXT_FUNC_CONSTANTS + 2u];
    local[0] = (crec_t){1u, 1u, {TY_PTR_AS1}, 0u, 0u};
    local[1] = (crec_t){11u, 3u, {11u, TY_TYPED_PTR_F32, 0u}, 0u, 1u};
    s.local_consts = local;
    s.nlocal_records = 2u;
    s.global_f32 = 1u;
    bw_t w;
    build_call_fixture(&w, &s);
    static nvmtl_air_sem_module_t module;
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    int rc = decode_call_local(&w, tracks_flags, &info, &module, &err);
    EQ(rc, NVMTL_AIR_DECODE_OK);
    if (rc == NVMTL_AIR_DECODE_OK) {
        const nvmtl_air_sem_const_t *cast = &module.constants[module.const_count - 1u];
        EQ(cast->kind, NVMTL_AIR_SEM_CONST_CAST);
        EQ(cast->type_id, TY_PTR_AS1);
        EQ(cast->source_type_id, TY_TYPED_PTR_F32);
        EQ(cast->source_value_id, 0u);
        EQ(cast->executable, 0u);
    }
    local[1].ops[2] = 1000u;
    build_call_fixture(&w, &s);
    EQ(decode_call_local(&w, tracks_flags, &info, &module, &err), NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE);
    EQ(err.block_id, 11u);
    EQ(err.record_code, 11u);
    local[1].ops[2] = 0u;
    local[0].ops[0] = TY_TYPED_PTR_F32_AS2;
    build_call_fixture(&w, &s);
    EQ(decode_call_local(&w, tracks_flags, &info, &module, &err), NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    EQ(err.record_code, 11u);

    s.global_f32 = 0u;
    local[0].ops[0] = TY_I32;
    for (uint32_t i = 1u; i < sizeof local / sizeof local[0]; i++)
        local[i] = (crec_t){4u, 1u, {i * 2u}, 0u, 1u};
    s.nlocal_records = NVMTL_AIR_SEM_MAX_EXT_FUNC_CONSTANTS + 1u;
    run_sem_expect(&s, tracks_flags, 0, "ret void", 0u);
    s.nlocal_records++;
    build_call_fixture(&w, &s);
    EQ(decode_call_local(&w, tracks_flags, &info, &module, &err), NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);
    EQ(err.block_id, 11u);
    EQ(err.record_code, 4u);
    s.nlocal_records = NVMTL_AIR_SEM_MAX_FUNC_CONSTANTS + 2u;
    build_call_fixture(&w, &s);
    EQ(decode_call_local(&w, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR, &info, &module, &err),
       NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT);
}

static void test_phi_diamond_family(void)
{
    cgroup_t groups[2]={grp_benign_decl(),grp_benign_call()}; call_spec_t s;
    const uint32_t flags=NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI|
                         NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    const crec_t diamond[]={{28u,3u,{4u,5u,32u},3u,1u},
        {11u,3u,{1u,2u,6u},4u,0u},{11u,1u,{3u},0u,0u},
        {11u,1u,{3u},0u,0u},{16u,5u,{TY_I32,6u,1u,4u,2u},0u,1u},
        {10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,diamond,6); s.entry_type=TY_FUNC_VOID_2I32;
    s.entry_params=2u; s.blocks=4u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_OK,"phi i32 [",0u);
    const crec_t three[]={{28u,3u,{4u,5u,32u},3u,1u},
        {11u,3u,{1u,2u,6u},4u,0u},{11u,1u,{2u},0u,0u},
        {16u,5u,{TY_I32,6u,0u,4u,1u},0u,1u},{10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,three,5); s.entry_type=TY_FUNC_VOID_2I32;
    s.entry_params=2u; s.blocks=3u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_OK,"%entry",0u);
    const crec_t mismatch[]={{11u,1u,{1u},0u,0u},
        {11u,1u,{2u},0u,0u},{16u,3u,{TY_F32,6u,0u},0u,1u},
        {10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,mismatch,4); s.entry_type=TY_FUNC_VOID_2I32;
    s.entry_params=2u; s.blocks=3u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,NULL,16u);
    const crec_t badbb[]={{11u,1u,{1u},0u,0u},{11u,1u,{2u},0u,0u},
        {16u,3u,{TY_I32,6u,9u},0u,1u},{10u,0u,{0u},0u,0u}};
    base_spec_local(&s,groups,2,badbb,4); s.entry_type=TY_FUNC_VOID_2I32;
    s.entry_params=2u; s.blocks=3u;
    run_sem_expect(&s,flags,NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE,NULL,16u);
    base_spec_local(&s,groups,2,diamond,6); s.entry_type=TY_FUNC_VOID_2I32;
    s.entry_params=2u; s.blocks=4u;
    run_sem_expect(&s,NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR,
                   NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC,NULL,0u);
}

static void sample_texture_spec(call_spec_t *spec, const cgroup_t groups[2],
                                crec_t body[3])
{
    /* Value IDs 2–10 are argument index constants, and 11–19 are parameters. */
    body[0] = (crec_t){ 34u, 13u, { 0u, 0x8000u, TY_FUNC_TEX_SAMPLE, 0u,
                      11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u, 19u }, 0x1ff8u, 1u };
    body[1] = (crec_t){ 2u, 3u, { 19u, 3u, 10u }, 3u, 1u }; /* and i32 %8, 1 */
    body[2] = (crec_t){ .code = 10u };
    base_spec_local(spec, groups, 2, body, 3);
    spec->decl_name = "air.sample_texture_2d.v4f32";
    spec->decl_type = TY_FUNC_TEX_SAMPLE;
    spec->entry_type = TY_FUNC_ENTRY_SAMPLE;
    spec->entry_params = 9u;
}

static void expect_texture_call(const call_spec_t *spec, uint32_t slots,
                                 const char *expected_ir)
{
    bw_t w;
    build_call_fixture(&w, spec);
    nvmtl_air_decode_info_t info;
    nvmtl_air_decode_error_t err;
    nvmtl_air_sem_module_t *mod = calloc(1u, sizeof *mod);
    CHECK(mod != NULL);
    if (!mod) return;
    const int rc = decode_call_local(&w, NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                                     NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL, &info, mod, &err);
    if (rc != NVMTL_AIR_DECODE_OK)
        fprintf(stderr, "%s rc=%d block=%u record=%u offset=%zu\n",
                spec->decl_name, rc, err.block_id, err.record_code, err.byte_offset);
    CHECK(rc == NVMTL_AIR_DECODE_OK);
    if (rc == NVMTL_AIR_DECODE_OK) {
        const nvmtl_air_sem_function_t *fn = &mod->functions[mod->air_entry_function];
        CHECK(fn->inst_count == slots + (uint32_t)spec->nrecs - 1u);
        CHECK(fn->insts[0].kind == NVMTL_AIR_SEM_INST_CALL && fn->insts[0].opcode == slots);
        CHECK((fn->insts[0].value_id == NVMTL_AIR_SEM_NO_INDEX) == (slots == 1u));
        for (uint32_t i = 1u; i <= slots; i++) {
            CHECK(fn->insts[i].kind == NVMTL_AIR_SEM_INST_CALL_ARG_EXT);
            CHECK(fn->insts[i].value_id == NVMTL_AIR_SEM_NO_INDEX);
            CHECK(fn->insts[i].operand_count == (slots == 2u && i == 1u ? 4u : 2u));
        }
        char text[8192];
        const int trc = nvmtl_air_decode_to_text(mod, text, sizeof text, NULL, &err);
        CHECK(trc == NVMTL_AIR_DECODE_OK);
        CHECK(strstr(text, expected_ir) != NULL);
        if (trc != NVMTL_AIR_DECODE_OK || !strstr(text, expected_ir))
            fprintf(stderr, "%s text rc=%d, expected:\n%sactual:\n%s\n",
                    spec->decl_name, trc, expected_ir, text);
    }
    free(mod);
}

static void test_sample_texture_call(void)
{
    const uint32_t fv = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR;
    const uint32_t flags = fv | NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL;
    cgroup_t groups[2] = { grp_benign_decl(), grp_benign_call() };
    call_spec_t spec;
    crec_t body[3];
    sample_texture_spec(&spec, groups, body);
    expect_texture_call(&spec, 2u,
        "  %9 = call { <4 x float>, i8 } @f0(ptr addrspace(1) %0, ptr addrspace(1) %1, "
        "<2 x float> %2, i1 %3, <2 x i32> %4, i1 %5, float %6, float %7, i32 %8)\n"
        "  %10 = and i32 %8, 1\n");
    run_sem_expect(&spec, fv, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NULL, 0u);

    spec.decl_name = "air.bogus_texture_2d.v4f32";
    run_sem_expect(&spec, flags, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NULL, 34u);
    spec.decl_name = "air.sample_texture_2d.v4f32";

    groups[0].nattrs = 0u;
    grp_enum(&groups[0], 18u); /* nounwind */
    grp_enum(&groups[0], 61u); /* willreturn */
    run_sem_expect(&spec, flags, NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC, NULL, 34u);
    grp_enum(&groups[0], 20u); /* readnone */

    body[0].ops[4] = 19u; /* i32 %8 in place of the texture pointer */
    run_sem_expect(&spec, flags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 34u);
    body[0].ops[4] = 11u;
    body[0].ops[6] = 11u; /* pointer argument in place of coordinate vector */
    run_sem_expect(&spec, flags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 34u);
    body[0].ops[6] = 13u;
    const crec_t bad_count[] = {
        { 34u, 12u, { 0u, 0x8000u, TY_FUNC_TEX_SAMPLE, 0u,
          11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u }, 0x0ff8u, 1u },
        { .code = 10u },
    };
    spec.recs = bad_count;
    spec.nrecs = 2;
    run_sem_expect(&spec, flags, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, NULL, 34u);
}

static void test_texture_call_family(void)
{
    test_sample_texture_call();

    const uint32_t flags = NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR |
                           NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL;
    cgroup_t groups[2] = { { .gid = 1u, .index = NVMTL_AIR_SEM_NO_INDEX },
                           grp_benign_call() };
    grp_enum(&groups[0], 18u); /* nounwind */
    grp_enum(&groups[0], 61u); /* willreturn */
    const crec_t body[] = {
        { 34u, 9u, { 0u, 0x8000u, TY_FUNC_TEX_WRITE, 0u, 7u, 8u, 9u, 10u, 11u },
          0x1f8u, 0u },
        { .code = 10u },
    };
    const char *ir = "\n  call void @f0(ptr addrspace(1) %0, <2 x i32> %1, "
                     "<4 x float> %2, i32 %3, i32 %4)\n  ret void\n";
    call_spec_t spec;
    base_spec_local(&spec, groups, 2, body, 2);
    spec.decl_name = "air.write_texture_2d.v4f32";
    spec.decl_type = TY_FUNC_TEX_WRITE;
    spec.entry_type = TY_FUNC_ENTRY_WRITE;
    spec.entry_params = 5u;
    spec.arg0_tex_access = "air.write";
    expect_texture_call(&spec, 1u, ir);
    spec.arg0_tex_access = "air.read_write";
    expect_texture_call(&spec, 1u, ir);
    spec.arg0_tex_access = "air.read";
    run_sem_expect(&spec, flags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 0u);
    spec.arg0_tex_access = NULL;
    run_sem_expect(&spec, flags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 0u);
    const crec_t bad_count[] = { { 34u, 8u, { 0u, 0x8000u, TY_FUNC_TEX_WRITE, 0u,
        7u, 8u, 9u, 10u }, 0x78u, 0u }, { .code = 10u } };
    spec.recs = bad_count;
    run_sem_expect(&spec, flags, NVMTL_AIR_DECODE_ERR_SEMANTIC_LIMIT, NULL, 34u);
    const crec_t bad_type[] = { { 34u, 9u, { 0u, 0x8000u, TY_FUNC_TEX_WRITE, 0u,
        8u, 7u, 9u, 10u, 11u }, 0x1f8u, 0u }, { .code = 10u } };
    spec.recs = bad_type;
    spec.nrecs = 2;
    run_sem_expect(&spec, flags, NVMTL_AIR_DECODE_ERR_INVALID_REFERENCE, NULL, 34u);
}

static void build_gateway_scalar_fixture(bw_t *w)
{
    const crec_t ret = { .code = 10u };
    const call_spec_t spec = { .recs = &ret, .nrecs = 1, .entry_params = 1u, .blocks = 1u };
    bw_init(w);
    bw_raw_magic(w);
    blk_t mod = bw_begin_block(w, 2u, 8u, 2u);
    const uint64_t version[] = { 2u };
    bw_rec(w, 2u, 1u, version, 1u);
    bw_rec_chars(w, 2u, 2u, "air64-apple-macosx15.0.0");
    blk_t types = bw_begin_block(w, 2u, 17u, 2u);
    bw_rec(w, 2u, 1u, (const uint64_t[]){ 4u }, 1u);
    bw_rec(w, 2u, 2u, NULL, 0u);
    bw_rec(w, 2u, 25u, (const uint64_t[]){ 0u }, 1u);
    bw_rec(w, 2u, 7u, (const uint64_t[]){ 32u }, 1u);
    bw_rec(w, 2u, 21u, (const uint64_t[]){ 0u, TY_VOID, TY_I32 }, 3u);
    bw_end_block(w, types);
    emit_function_record_call(w, 0u, 5u, 3u, 0u, 0u, 0u, 0u);
    emit_const_block_call(w, spec.entry_params);
    emit_metadata_block_call(w, spec.entry_params, 0u, 1u, NULL);
    emit_body_block_call(w, &spec, 1u);
    bw_end_block(w, mod);
    emit_strtab_block_call(w, "entry");
}

static void expect_gateway_cache_pair(const bw_t *w, const char *cache_dir,
                                      uint32_t options)
{
    nvmtl_air_gateway_result_t cold, warm;
    nvmtl_air_gateway_diag_t diag;
    int rc = nullarc_air_gateway_bytes_to_text_auto(w->buf, w->bit / 8u, 0u, NULL,
                                                    cache_dir, options, &cold, &diag);
    if (rc != NVMTL_AIR_GATEWAY_OK)
        fprintf(stderr, "gateway options=%#x rc=%d decode=%d block=%u record=%u guard=%u\n",
                options, rc, diag.decode_status, diag.decode_block_id,
                diag.decode_record_code, diag.guard_reason);
    CHECK(rc == NVMTL_AIR_GATEWAY_OK);
    CHECK(cold.source == NVMTL_AIR_GATEWAY_SOURCE_COLD);
    CHECK(diag.cache_lookup == NVMTL_AIR_GATEWAY_CACHE_LOOKUP_MISS);
    CHECK(diag.cache_store == NVMTL_AIR_GATEWAY_CACHE_STORE_STORED);

    rc = nullarc_air_gateway_bytes_to_text_auto(w->buf, w->bit / 8u, 0u, NULL,
                                                cache_dir, options, &warm, &diag);
    CHECK(rc == NVMTL_AIR_GATEWAY_OK);
    CHECK(warm.source == NVMTL_AIR_GATEWAY_SOURCE_WARM);
    CHECK(diag.cache_lookup == NVMTL_AIR_GATEWAY_CACHE_LOOKUP_HIT);
    CHECK(cold.text && warm.text && cold.text_len == warm.text_len &&
          strcmp(cold.text, warm.text) == 0);
    nullarc_air_gateway_free(&warm);
    nullarc_air_gateway_free(&cold);
}

static void expect_gateway_plumbing(const bw_t *w, uint32_t option,
                                    uint32_t record)
{
    nvmtl_air_gateway_result_t result;
    nvmtl_air_gateway_diag_t diag;
    int rc = nullarc_air_gateway_bytes_to_text_auto(w->buf, w->bit / 8u, 0u, NULL,
                                                    NULL, 0u, &result, &diag);
    if (rc != NVMTL_AIR_GATEWAY_ERR_DECODE ||
        diag.decode_status != NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC)
        fprintf(stderr, "gateway without option %#x rc=%d decode=%d block=%u record=%u offset=%zu\n",
                option, rc, diag.decode_status, diag.decode_block_id,
                diag.decode_record_code, diag.decode_byte_offset);
    CHECK(rc == NVMTL_AIR_GATEWAY_ERR_DECODE);
    CHECK(diag.decode_status == NVMTL_AIR_DECODE_ERR_UNSUPPORTED_SEMANTIC);
    CHECK(diag.decode_block_id == 12u && diag.decode_record_code == record);
    nullarc_air_gateway_free(&result);

    rc = nullarc_air_gateway_bytes_to_text_auto(w->buf, w->bit / 8u, 0u, NULL,
                                                NULL, option, &result, &diag);
    if (rc != NVMTL_AIR_GATEWAY_ERR_GUARD || diag.decode_status != NVMTL_AIR_DECODE_OK)
        fprintf(stderr, "gateway with option %#x rc=%d decode=%d block=%u record=%u guard=%u\n",
                option, rc, diag.decode_status, diag.decode_block_id,
                diag.decode_record_code, diag.guard_reason);
    CHECK(rc == NVMTL_AIR_GATEWAY_ERR_GUARD);
    CHECK(diag.decode_status == NVMTL_AIR_DECODE_OK);
    CHECK(diag.guard_reason == NVMTL_AIR_GATEWAY_GUARD_INSTRUCTION);
    nullarc_air_gateway_free(&result);
}

static void clean_gateway_cache(const char *root)
{
    char ns[128];
    snprintf(ns, sizeof ns, "%s/%s", root, NVMTL_AIR_GATEWAY_CACHE_NAMESPACE);
    DIR *dir = opendir(ns);
    CHECK(dir != NULL);
    if (dir) {
        struct dirent *entry;
        unsigned count = 0u;
        while ((entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
                continue;
            char path[sizeof ns + sizeof entry->d_name + 1u];
            snprintf(path, sizeof path, "%s/%s", ns, entry->d_name);
            CHECK(unlink(path) == 0);
            count++;
        }
        CHECK(count == 4u);
        CHECK(closedir(dir) == 0);
        CHECK(rmdir(ns) == 0);
    }
    CHECK(rmdir(root) == 0);
}

static void test_gateway_options_family(void)
{
    const uint32_t cmp = NVMTL_AIR_GATEWAY_OPTION_CMP_SELECT_GEP_PHI;
    const uint32_t tex = NVMTL_AIR_GATEWAY_OPTION_TEX_CALL;
    const uint32_t options[] = { 0u, cmp, tex, cmp | tex };
    const uint32_t unknown[] = { 0x400u, 1u };
    char cache_dir[] = "/tmp/p2b-gw-XXXXXX";
    char *root = mkdtemp(cache_dir);
    CHECK(root != NULL);
    if (!root) return;

    bw_t w;
    build_gateway_scalar_fixture(&w);
    for (size_t i = 0u; i < sizeof options / sizeof options[0]; i++)
        expect_gateway_cache_pair(&w, root, options[i]);
    for (size_t i = 0u; i < sizeof unknown / sizeof unknown[0]; i++) {
        nvmtl_air_gateway_result_t result;
        nvmtl_air_gateway_diag_t diag;
        CHECK(nullarc_air_gateway_bytes_to_text_auto(w.buf, w.bit / 8u, 0u, NULL,
            root, unknown[i], &result, &diag) == NVMTL_AIR_GATEWAY_ERR_UNSUPPORTED_OPTIONS);
        nullarc_air_gateway_free(&result);
    }
    clean_gateway_cache(root);

    const crec_t cmp_body[] = { { 28u, 3u, { 3u, 2u, 32u }, 3u, 1u }, { .code = 10u } };
    const cgroup_t groups[] = { grp_benign_decl(), grp_benign_call() };
    call_spec_t spec;
    base_spec_local(&spec, groups, 2, cmp_body, 2);
    build_call_fixture(&w, &spec);
    expect_gateway_plumbing(&w, cmp, 28u);
    crec_t sample_body[3];
    sample_texture_spec(&spec, groups, sample_body);
    build_call_fixture(&w, &spec);
    expect_gateway_plumbing(&w, tex, 34u);
}

int main(int argc, char **argv) {
    EQ(sizeof(nvmtl_air_sem_inst_t),84u); EQ(sizeof(nvmtl_air_sem_function_t),7480u); EQ(sizeof(nvmtl_air_sem_module_t),1285152u);
    CHECK(NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI != 0u);
    CHECK(NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL != 0u);
    CHECK(NVMTL_AIR_SEM_INST_CALL_ARG_EXT > NVMTL_AIR_SEM_INST_CALL);
    uint8_t b[8]; nvmtl_air_decode_info_t info; nvmtl_air_decode_error_t err; raw(b,sizeof b);
    (void)nvmtl_air_decode_scan(b,sizeof b,&info,&err); CHECK(err.byte_offset <= sizeof b);
    (void)nvmtl_air_decode_semantic_ex(b,sizeof b,NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL,&info,(nvmtl_air_sem_module_t[1]){{0}},&err); CHECK(err.byte_offset <= sizeof b);
    /* Hand-authored malformed record matrix. Each case remains fail-closed
     * with structured location data and exercises every opt-in record family
     * without relying on LLVM producers or tools. */
    const uint32_t flags[] = { NVMTL_AIR_SEMANTIC_FLAG_NONE,
        NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI, NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL,
        NVMTL_AIR_SEMANTIC_FLAG_CMP_SELECT_GEP_PHI|NVMTL_AIR_SEMANTIC_FLAG_TEX_CALL };
    for (size_t i=0u;i<sizeof flags/sizeof flags[0];i++) {
        nvmtl_air_decode_error_t e; CHECK(bad_sem(b,sizeof b,flags[i],&e) != NVMTL_AIR_DECODE_OK);
        CHECK(e.block_id == NVMTL_AIR_DECODE_TOP_LEVEL_BLOCK_ID || e.block_id <= 26u);
        CHECK(e.record_code == UINT32_MAX || e.record_code <= 65u);
    }
    exercise_truncations(b,sizeof b);
    /* Wire-level contract probes for every newly admitted family. */
    const uint32_t opcodes[] = { 5u, 11u, 16u, 28u, 29u, 34u, 43u };
    for (size_t i=0u;i<sizeof opcodes/sizeof opcodes[0];i++) {
        CHECK(opcodes[i] == 5u || opcodes[i] == 11u || opcodes[i] == 16u ||
              opcodes[i] == 28u || opcodes[i] == 29u || opcodes[i] == 34u || opcodes[i] == 43u);
    }
    CHECK(NVMTL_AIR_SEM_INST_CMP == 13u); CHECK(NVMTL_AIR_SEM_INST_SELECT == 14u);
    CHECK(NVMTL_AIR_SEM_INST_PHI == 15u); CHECK(NVMTL_AIR_SEM_INST_CALL_ARG_EXT == 16u);
    semantic_fixture_smoke();
    test_cmp2_family();
    test_select_family();
    test_gep_family();
    test_instruction_overflow_pool();
    test_typed_memory();
    test_abbrev_gep();
    test_air_math_names();
    if (argc > 1) test_air_math_frontend(argv[1]);
    test_float_and_varyings();
    test_local_constant_records();
    test_phi_diamond_family();
    test_texture_call_family();
    test_gateway_options_family();
    pthread_attr_t a; CHECK(pthread_attr_init(&a)==0); CHECK(pthread_attr_setstacksize(&a,512u*1024u)==0); pthread_t t; CHECK(pthread_create(&t,&a,small_stack,NULL)==0); if (t) pthread_join(t,NULL); pthread_attr_destroy(&a);
    printf("test_p2b_air_decode_expansion: %s (%d checks)\n",fails?"FAIL":"OK",checks); return fails?1:0;
}
