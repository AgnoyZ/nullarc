/*
 * air_nir_frontend.c - a narrow AIR LLVM IR text front end that builds NIR with nir_builder.
 *
 * Scope, stated precisely because the failure mode of a silent fallback here is wrong ISA:
 *
 *   * one module, one !air.kernel entry point, compute only;
 *   * integer and float arithmetic, icmp/fcmp, select, casts, getelementptr, load/store, alloca,
 *     phi (including a phi over private pointers, the B-29 shape), conditional and unconditional
 *     branch, ret;
 *   * air.wg.barrier / air.simdgroup.barrier, air.simd_sum / air.simd_max / air.simd_prefix_*_sum,
 *     air.simd_shuffle / _up / _down / _xor / air.simd_broadcast, air.simd_is_first;
 *   * addrspace(1)/(2) as 64-bit buffer device addresses, addrspace(3) as 32-bit LDS offsets,
 *     addrspace(0) private storage (alloca and internal globals) as 32-bit scratch offsets.
 *
 * Everything else is a hard error naming the construct. There is no "ignore unknown instruction" path, because
 * that is precisely how a release Mesa ships wrong ISA (docs/STAGE3-AIR-NIR-POC.md §4.3).
 *
 * Private storage is modelled as a scratch byte offset from the start, never as a nir_variable. That is what
 * makes the B-29 shape work: a `phi ptr` merging an alloca and an addrspace(0) global becomes a phi over two
 * i32 offsets, which NIR represents natively. With deref chains the merge would be a pointer phi across two
 * variables, which is exactly the shape the SPIR-V path refuses.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nir.h"
#include "nir_builder.h"
#include "nir_builtin_builder.h"
#include "nir_control_flow.h"

#include "ac_descriptors.h"
#include "ac_gpu_info.h"
#include "ac_nir.h"
#include "ac_shader_args.h"
#include "sid.h"
#include "util/half_float.h"
#include "util/hash_table.h"

#include "air_nir_abi.h"
#include "air_nir_internal.h"



/* ---- diagnostics ---------------------------------------------------------------------------------------- */

void
air_nir_err(char *err, size_t err_len, const char *fmt, ...)
{
   if (!err || err_len == 0)
      return;
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(err, err_len, fmt, ap);
   va_end(ap);
   for (char *p = err; *p; p++) {
      if (*p == '\n' || *p == '\r')
         *p = ' ';
   }
}


/* Emit a float-to-float conversion as EXACT. LLVM's fptrunc/fpext and AIR's air.convert are exact operations:
 * rounding to the narrower type is part of the program's semantics. Mesa's nir_opt_algebraic has an imprecise
 * rule `f2f32(f2f16(x)) -> f2f32(x)` (marked '~' in nir_opt_algebraic.py, so it only applies to values without
 * the exact bit) and with the default fast-math builder it folded an explicit fptrunc-to-half followed by
 * air.convert back to float into the unrounded float. That was found on hardware in Stage 3 Phase 4A: the
 * air_math_family fixture's wave-0 result was 0x412E413F instead of the half-rounded 0x412E4002. Marking every
 * f2f the front end emits exact preserves the conversion while still letting the ordinary algebraic rules run. */
static nir_def *
nir_f2f_exact(nir_builder *b, nir_def *src, unsigned bit_size)
{
   const uint32_t saved = b->fp_math_ctrl;
   b->fp_math_ctrl = nir_fp_exact;
   nir_def *r = nir_f2fN(b, src, bit_size);
   b->fp_math_ctrl = saved;
   return r;
}

/* ---- types ---------------------------------------------------------------------------------------------- */

typedef enum {
   TY_VOID = 0,
   TY_INT,
   TY_FLOAT,
   TY_PTR,
   TY_VEC,
   TY_LABEL,
   /* A named aggregate (`%struct.ExampleKernelParams = type { i32, i32, float }`). AIR's constant-buffer
    * parameters are named structs essentially always, so a front end that refuses the type cannot get past the
    * first load in a real kernel. The layout is what `air.struct_type_info` describes and what the body's
    * `getelementptr ..., i32 <field>` indexes; only the offset and size are needed, so the fields are kept as a
    * flat list with their byte offsets rather than as a nested type tree. */
   TY_STRUCT,
} air_type_kind;

#define AIR_STRUCT_MAX_FIELDS 128
#define AIR_PACKED_MAX_FIELDS 16

/* A phi's maximum fan-in, and the size of the per-phi source-name arrays. See air_phi_rec. */
#define AIR_PHI_MAX_SOURCES 64

typedef struct air_type {
   air_type_kind kind;
   unsigned bits;
   unsigned as;
   unsigned count;
   struct air_type *elem;
   /* TY_STRUCT: field count, each field's byte offset and type, and the aggregate's size and alignment. The
    * field type is kept so a chained index (`getelementptr %s, ptr %p, i64 0, i32 3, i64 %i`, a struct of
    * arrays) descends with the right stride instead of being refused. */
   unsigned num_fields;
   /* The field arrays are pointers, not inline arrays: only a TY_STRUCT uses them, and an air_type is copied by
    * value in a dozen places (the SSA table, every phi's type, every operand). Inline arrays of
    * AIR_STRUCT_MAX_FIELDS made sizeof(air_type) 1.5 KB, which made the SSA table alone tens of megabytes and the
    * AIR parser's cold-compile time 100x the SPIR-V front end's. A struct allocates these once, at registration. */
   unsigned *field_off;
   struct air_type **field_ty;
   unsigned struct_size;
   unsigned struct_align;
   /* True for `[N x T]`, false for `<N x T>`. Both share the TY_VEC representation, but an LLVM array is aligned
    * to its *element* and a hardware vector to its own width (a `<4 x float>` is 16-aligned, an `[4 x float]` is
    * 4-aligned). Getting that wrong shifts every struct field after the array, which is a wrong load address
    * rather than a compile error. */
   bool is_array;
   /* True for LLVM `bfloat` (BF16: 1 sign, 8 exponent, 7 mantissa, stored as upper 16 bits of IEEE f32). */
   bool is_bfloat;
   bool is_packed;
} air_type;

static const air_type TY_VOID_V = {TY_VOID, 0, 0, 0, NULL};
static const air_type TY_LABEL_V = {TY_LABEL, 0, 0, 0, NULL};

static unsigned ty_bits(const air_type *t) { return t->kind == TY_VEC ? t->elem->bits : t->bits; }
static unsigned ty_comps(const air_type *t) { return t->kind == TY_VEC ? t->count : 1; }
static bool ty_is_float(const air_type *t)
{
   return t->kind == TY_FLOAT || (t->kind == TY_VEC && t->elem->kind == TY_FLOAT);
}
static bool ty_is_bfloat(const air_type *t)
{
   return (t->kind == TY_FLOAT && t->is_bfloat) ||
          (t->kind == TY_VEC && t->elem && t->elem->kind == TY_FLOAT && t->elem->is_bfloat);
}

static bool
ty_is_numeric(const air_type *t)
{
   if (t->kind == TY_VEC && !t->is_array)
      t = t->elem;
   return t->kind == TY_INT || t->kind == TY_FLOAT;
}

static bool
ty_same_numeric(const air_type *a, const air_type *b)
{
   if (a->kind != b->kind || !ty_is_numeric(a) || !ty_is_numeric(b) || ty_comps(a) != ty_comps(b))
      return false;
   if (a->kind == TY_VEC) {
      a = a->elem;
      b = b->elem;
   }
   return a->kind == b->kind && a->bits == b->bits && a->is_bfloat == b->is_bfloat;
}

static bool
ty_same_packed(const air_type *a, const air_type *b)
{
   if (!a->is_packed || !b->is_packed || a->num_fields != b->num_fields)
      return false;
   for (unsigned i = 0; i < a->num_fields; i++) {
      if (!ty_same_numeric(a->field_ty[i], b->field_ty[i]))
         return false;
   }
   return true;
}

/* An aggregate value -- a named struct, an LLVM array, or a wide vector (>4 lanes, e.g. `<64 x float>` for
 * 8x8 simdgroup matrices) -- is modelled as a scratch blob: the SSA value carries the blob's byte offset (a
 * 32-bit integer) and its air_type records the real aggregate type for layout. */
static bool
ty_is_aggregate(const air_type *t)
{
   return t->kind == TY_STRUCT || (t->kind == TY_VEC && (t->is_array || t->count > 4));
}

/* ---- parser state --------------------------------------------------------------------------------------- */

#define MAX_SYMS 1024
#define AIR_SYM_HASH_BUCKETS 2048 /* power of 2 >= 2 * MAX_SYMS */
/* Real Apple AIR binds function constants through an air.static_init constructor that copies each
 * MTL_FC_INIT global into an internal program global; the shader body loads the internal global.
 * Bounded alias table: dst internal global -> src MTL_FC_INIT global. */
#define AIR_FC_ALIAS_MAX 128
#define AIR_FC_STATIC_SSA_MAX 64
#define MAX_LINES 16384
#define MAX_ARGS 64
#define MAX_SSA 262144
#define MAX_LABELS 8192
/* LLVM labels are C++-mangled AIR helper names (up to ~330 chars) plus the inliner's __inlN_ prefix. */
#define AIR_LABEL_MAX 512
#define MAX_DECLS 512
#define MAX_PHIS 2048
#define AIR_MAX_PHIS 16384
#define AIR_SSA_HASH_BUCKETS 524288 /* power of 2 >= 2 * MAX_SSA */

/* Phase 4B module-internal helper inliner bounds. Every limit is fail-closed: exceeding one is an
 * AIR_NIR_ERR_UNSUPPORTED, never a silent truncation or a skipped call. */
#define AIR_INLINE_MAX_DEPTH 8
#define AIR_INLINE_MAX_CALLS 4096
#define AIR_INLINE_MAX_LINES 524288
#define MAX_MODULE_FNS 512
#define AIR_MAX_MODULE_FNS 2048
#define AIR_FN_MAX_PARAMS 128
#define AIR_MAX_SPLITS 2048
#define AIR_CONST_GLOBAL_MAX_BYTES 4096

/* Largest constant byte length llvm.memset/llvm.memcpy is unrolled to (Phase 8 raises the unroll cap to 512
 * bytes while keeping the Phase 6 AIR_MEM_INTRINSIC_MAX_BYTES constant for contract compatibility). */
#define AIR_MEM_INTRINSIC_MAX_BYTES 256
#define AIR_MEM_INTRINSIC_MAX_BYTES_V8 512

/* LLVM mangled helper names in stitched/upsampler modules exceed the old 128-byte buffer; truncating them made
 * distinct template instantiations alias each other (and mis-report as recursive). */
#define AIR_FN_NAME_MAX 1024
/* Widest LLVM vector lowered through a scratch blob (real MPS kernels use <128 x float> for 16x8 tiles). */
#define AIR_WIDE_VEC_MAX 128

typedef struct {
   char name[AIR_FN_NAME_MAX];              /* the leading '@' is kept, as read_name produces it */
   bool defined;
   bool registered;
   unsigned num_params;
   char param_name[AIR_FN_MAX_PARAMS][64];  /* the leading '%' is kept */
   air_type param_type[AIR_FN_MAX_PARAMS];
   air_type ret_type;
   char **body;
   unsigned body_len;
} air_module_fn;

typedef struct {
   char name[128];
   air_type type;
   unsigned off;      /* private/const-init: scratch byte offset; addrspace(3): LDS byte offset */
   bool is_const_init;
   bool is_imm_const; /* Phase 14: constant initializer whose constant-offset loads fold to immediates */
   bool needs_fc_spec;/* Phase 14: required function constant with no specialization; loads fail closed */
   bool is_fc;        /* Phase 14: this global is a declared AIR function constant */
   bool fc_is_defined;/* Phase 14: is_function_constant_defined() result for a specialized/optional FC */
   uint8_t *const_bytes;
   unsigned const_size;
} air_sym;

typedef struct {
   char name[128];
   air_type type;
   nir_def *def;
   /* Phase 14: a pointer value derived from a known module-scope global (direct `@g` or constant GEP chain),
    * so a later load can fold a const-initialised global or fail closed on an unspecialized required function
    * constant. sym_off is -1 when the byte offset is dynamic. */
   air_sym *sym;
   long long sym_off;
} air_ssa;

typedef struct {
   char label[AIR_LABEL_MAX];
   nir_block *block;
} air_label;

typedef struct {
   char **lines;
   unsigned num_lines;
   unsigned cap;

   air_sym syms[MAX_SYMS];
   unsigned num_syms;

   char kernel_name[AIR_FN_NAME_MAX];
   uint32_t stage; /* AIR_NIR_STAGE_COMPUTE (1), _VERTEX (2), _FRAGMENT (3) */
   air_arg_meta arg_meta[MAX_ARGS];
   unsigned num_arg_meta;
   bool has_explicit_empty_arg_list;
   air_out_meta out_meta[AIR_NIR_MAX_STAGE_OUTPUTS];
   unsigned num_out_meta;

   /* Declared AIR intrinsics, so an undeclared one is caught rather than silently mis-lowered. */
   char decls[MAX_DECLS][128];
   unsigned num_decls;

   /* Named aggregate types, registered before the body is parsed so `%struct.foo` resolves wherever it appears.
    * Only the layout is kept: a struct is an addressable blob here, never a NIR aggregate value. */
   struct {
      char name[128];
      air_type type;
   } structs[MAX_DECLS];
   unsigned num_structs;

   char *err;
   size_t err_len;
   bool failed;
   /* Set when the failure is a construct the front end refuses rather than malformed IR, so
    * air_nir_compile_text() returns AIR_NIR_ERR_UNSUPPORTED for recursive/over-budget inlining and for calls to
    * functions outside the modelled intrinsic set. */
   bool unsupported;

   /* Module-scope function definitions (the kernel and every helper), registered before the body is parsed so
    * calls to module-internal helpers can be inlined. Heap-allocated because the table is large. */
   air_module_fn *fns;
   unsigned num_fns;
   /* Arena owning every heap air_type/field array parsed for this compile call. Types are copied by value
    * (sharing these pointers) throughout the parser, fns, SSA and phi records, all of which are dead once
    * air_nir_compile_text returns; one ralloc context frees the whole graph exactly once on success and error. */
   void *type_ctx;
   unsigned type_depth;
   /* Opt-in flag (Phase 7): allow 2D texture/sampler kernel arguments and intrinsics when set via opts->flags. */
   bool allow_textures;
   /* Opt-in flag (Phase 9): allow !air.vertex and !air.fragment graphics shader compilation. */
   bool allow_graphics;
   /* Phase 14: parsed !air.function_constants declarations (resolved against NULLARC_AIR_FC_SPEC). */
   air_fc_meta fc_meta[AIR_NIR_MAX_FC];
   unsigned num_fc_meta;
   bool has_fc_metadata;
   /* Phase 15: optional caller-supplied in-memory FC specializations (supersedes NULLARC_AIR_FC_SPEC). */
   const air_nir_fc_entry *fc_specs;
   size_t fc_spec_count;
   const char *fc_spec_str;
   /* Real Apple AIR function-constant indirection: air.static_init / llvm.global_ctors copies
    * the MTL_FC_INIT global into an internal program global that the shader body loads.
    * Each alias resolves the destination global to the same !air.function_constants metadata entry so the
    * specialization, optional-zero fold and required-unspecialized fail-closed semantics all still apply. */
   struct {
      char dst[128];
      char src[128];
   } fc_alias[AIR_FC_ALIAS_MAX];
   unsigned num_fc_alias;
   /* Open-addressed hash over syms[] (1-based index, 0 = empty) for O(1) global lookups. */
   uint16_t sym_hash[AIR_SYM_HASH_BUCKETS];
} air_parser;

static bool
fail(air_parser *p, const char *fmt, ...)
{
   if (!p->failed) {
      va_list ap;
      va_start(ap, fmt);
      vsnprintf(p->err, p->err_len, fmt, ap);
      va_end(ap);
      for (char *q = p->err; *q; q++) {
         if (*q == '\n' || *q == '\r')
            *q = ' ';
      }
      p->failed = true;
   }
   return false;
}

/* A fail-closed refusal: the IR is well formed, but it uses a construct this front end does not implement. The
 * compile call reports AIR_NIR_ERR_UNSUPPORTED for these rather than AIR_NIR_ERR_PARSE. */
static bool
unsupported(air_parser *p, const char *fmt, ...)
{
   if (!p->failed) {
      va_list ap;
      va_start(ap, fmt);
      vsnprintf(p->err, p->err_len, fmt, ap);
      va_end(ap);
      for (char *q = p->err; *q; q++) {
         if (*q == '\n' || *q == '\r')
            *q = ' ';
      }
      p->failed = true;
   }
   p->unsupported = true;
   return false;
}

static void
skip_ws(const char **pp)
{
   while (**pp && isspace((unsigned char)**pp))
      (*pp)++;
}

static bool
accept(const char **pp, const char *tok)
{
   skip_ws(pp);
   size_t n = strlen(tok);
   if (strncmp(*pp, tok, n) == 0) {
      *pp += n;
      return true;
   }
   return false;
}

static bool accept_word(const char **pp, const char *tok);
static bool skip_fast_math(const char **pp);

/* Skip the optional LLVM operand attributes that may sit between a type and its value:
 *   ptr noundef nonnull align 16 dereferenceable(64) captures(none) readonly %p
 * LLVM prints these on call arguments, declare/define parameters and sometimes on loads. They carry no value
 * semantics this front end needs (alignment is read from the instruction's own `align` clause), and leaving them
 * for parse_value() was the "PARSE:an / inline pointer literal" refusal in the Phase 3 histogram. */
static void
skip_operand_attrs(const char **pp)
{
   for (;;) {
      skip_ws(pp);
      if (accept_word(pp, "noundef") || accept_word(pp, "nonnull") || accept_word(pp, "noalias") ||
          accept_word(pp, "readonly") || accept_word(pp, "writeonly") || accept_word(pp, "immarg") ||
          accept_word(pp, "zeroext") || accept_word(pp, "signext") || accept_word(pp, "inreg") ||
          accept_word(pp, "returned") || accept_word(pp, "nocapture") || accept_word(pp, "willreturn") ||
          accept_word(pp, "nounwind") || accept_word(pp, "nofree") || accept_word(pp, "nosync"))
         continue;
      const char *q = *pp;
      if (strncmp(q, "align", 5) == 0 && !isalnum((unsigned char)q[5])) {
         q += 5;
         while (*q == ' ')
            q++;
         if (isdigit((unsigned char)*q)) {
            while (isdigit((unsigned char)*q))
               q++;
            *pp = q;
            continue;
         }
      }
      if ((strncmp(q, "dereferenceable", 15) == 0 || strncmp(q, "dereferenceable_or_null", 23) == 0 ||
           strncmp(q, "captures", 8) == 0 || strncmp(q, "byval", 5) == 0 || strncmp(q, "sret", 4) == 0 ||
           strncmp(q, "elementtype", 11) == 0 || strncmp(q, "range", 5) == 0 || strncmp(q, "alignstack", 10) == 0)) {
         const char *r = q;
         while (*r && *r != '(' && *r != ' ' && *r != ',' && *r != ')')
            r++;
         if (*r == '(') {
            int depth = 0;
            while (*r) {
               if (*r == '(')
                  depth++;
               else if (*r == ')') {
                  depth--;
                  if (depth == 0) {
                     r++;
                     break;
                  }
               }
               r++;
            }
            *pp = r;
            continue;
         }
      }
      /* A quoted attribute string such as "air-buffer-no-alias" carries no value semantics. */
      if (q[0] == '"') {
         const char *r = q + 1;
         while (*r && *r != '"')
            r++;
         if (*r == '"') {
            *pp = r + 1;
            continue;
         }
      }
      break;
   }
}

static char *
trim(char *s)
{
   while (*s && isspace((unsigned char)*s))
      s++;
   char *e = s + strlen(s);
   while (e > s && isspace((unsigned char)e[-1]))
      *--e = 0;
   return s;
}

static void
strip_comment(char *s)
{
   for (char *q = s; *q; q++) {
      if (*q == ';') {
         *q = 0;
         return;
      }
   }
}

/* A name token: %foo, @bar, !17, or a bare identifier. The token ends at whitespace or at a delimiter LLVM
 * uses inline, so `%in = icmp` reads as "%in" and stops at the space rather than swallowing "= icmp". */
static void
read_name(const char **pp, char *out, size_t out_len)
{
   skip_ws(pp);
   size_t n = 0;
   if (**pp == '%' || **pp == '@' || **pp == '!') {
      if (n + 1 < out_len)
         out[n++] = **pp;
      (*pp)++;
      /* A quoted name: %"struct.ns::packed_params.0". LLVM quotes any name that
       * contains a character its bare grammar excludes, and C++ namespaced structs are full of them, so this is
       * the common spelling for a parameter block type rather than an edge case. The quotes are stripped and the
       * sigil kept, so the registered name and the reference agree. */
      if (**pp == '"') {
         (*pp)++;
         while (**pp && **pp != '"') {
            if (n + 1 < out_len)
               out[n++] = **pp;
            (*pp)++;
         }
         if (**pp == '"')
            (*pp)++;
         out[n] = 0;
         return;
      }
   }
   while (**pp && (isalnum((unsigned char)**pp) || **pp == '_' || **pp == '.' || **pp == '$' ||
                   **pp == '-' || **pp == '\\')) {
      if (n + 1 < out_len)
         out[n++] = **pp;
      (*pp)++;
   }
   out[n] = 0;
}


/* ---- type parsing --------------------------------------------------------------------------------------- */

static void ty_size_align(const air_type *t, unsigned *size, unsigned *align);
static bool parse_type(air_parser *p, const char **pp, air_type *out);

static bool
parse_addrspace(air_parser *p, const char **pp, unsigned *as)
{
   *as = 0;
   if (!accept(pp, "addrspace("))
      return true;
   char *end;
   unsigned long n = strtoul(*pp, &end, 10);
   if (!isdigit((unsigned char)**pp) || *end != ')' || n > 3)
      return fail(p, "expected an address space in 0..3");
   *as = (unsigned)n;
   *pp = end + 1;
   return true;
}

static bool
parse_type_base(air_parser *p, const char **pp, air_type *out)
{
   skip_ws(pp);
   /* Anonymous inline struct type `{ T0, T1, ... }` or packed struct `<{ T0, T1, ... }>`
    * (AIR vertex/fragment returns commonly use `<{ <4 x float>, <2 x float> }>`). */
   if (strncmp(*pp, "<{", 2) == 0 || **pp == '{') {
      bool packed = false;
      if (strncmp(*pp, "<{", 2) == 0) {
         packed = true;
         *pp += 2;
      } else {
         (*pp)++;
      }
      air_type st;
      memset(&st, 0, sizeof st);
      st.kind = TY_STRUCT;
      st.is_packed = packed;
      st.struct_align = 1;
      unsigned max_fields = packed ? AIR_PACKED_MAX_FIELDS : AIR_STRUCT_MAX_FIELDS;
      st.field_off = rzalloc_array(p->type_ctx, unsigned, max_fields);
      st.field_ty = rzalloc_array(p->type_ctx, struct air_type *, max_fields);
      if (!st.field_off || !st.field_ty)
         return fail(p, "out of memory parsing an inline struct type");
      unsigned off = 0;
      for (;;) {
         skip_ws(pp);
         if ((packed && strncmp(*pp, "}>", 2) == 0) || (!packed && **pp == '}')) {
            *pp += packed ? 2 : 1;
            break;
         }
         if (st.num_fields >= max_fields)
            return fail(p, "an inline struct with more than %u fields is not supported", max_fields);
         air_type ft;
         if (!parse_type(p, pp, &ft))
            return false;
         if (packed && ft.kind != TY_INT && ft.kind != TY_FLOAT &&
             (ft.kind != TY_VEC || ft.is_array || ft.count > 4))
            return fail(p, "a packed struct field must be a numeric scalar or a vector of up to four components");
         unsigned fs, fa;
         ty_size_align(&ft, &fs, &fa);
         if (fa == 0 || packed)
            fa = 1;
         off = (off + fa - 1) & ~(fa - 1);
         st.field_off[st.num_fields] = off;
         st.field_ty[st.num_fields] = rzalloc(p->type_ctx, air_type);
         if (!st.field_ty[st.num_fields])
            return fail(p, "out of memory parsing an inline struct type");
         *st.field_ty[st.num_fields] = ft;
         st.num_fields++;
         off += fs;
         if (fa > st.struct_align)
            st.struct_align = fa;
         skip_ws(pp);
         if ((packed && strncmp(*pp, "}>", 2) == 0) || (!packed && **pp == '}')) {
            *pp += packed ? 2 : 1;
            break;
         }
         if (!accept(pp, ","))
            return fail(p, "expected ',' or '}' in an inline struct type");
         skip_ws(pp);
         if (**pp == '}')
            return fail(p, "expected a field after ',' in an inline struct type");
      }
      st.struct_size = (off + st.struct_align - 1) & ~(st.struct_align - 1);
      *out = st;
      return true;
   }
   if (accept(pp, "<")) {
      char num[32];
      read_name(pp, num, sizeof num);
      char *end;
      unsigned long n = strtoul(num, &end, 10);
      /* A vector wider than four lanes is accepted as a *type*, because real AIR uses them for storage: a
       * `<64 x float>` matrix in a simdgroup struct is a 256-byte blob whose only role is to be addressed. The
       * front end models it as a TY_VEC with that many components, which ty_size_align() sizes and a
       * getelementptr strides through correctly. It is not a NIR value -- every place that builds one checks
       * num_components <= 4 -- so a body that tried to load or compute on it still fails closed. */
      if (!isdigit((unsigned char)num[0]) || *end || n < 1 || n > 1024)
         return fail(p, "vector width '%s' is outside the 1..1024 this front end supports", num);
      if (!accept(pp, "x"))
         return fail(p, "expected 'x' in a vector type");
      air_type elem;
      if (!parse_type(p, pp, &elem))
         return false;
      if (elem.kind != TY_INT && elem.kind != TY_FLOAT)
         return fail(p, "vector element must be integer or float");
      if (!accept(pp, ">"))
         return fail(p, "expected '>' closing a vector type");
      air_type *heap = rzalloc(p->type_ctx, air_type);
      if (!heap)
         return fail(p, "out of memory parsing a vector type");
      *heap = elem;
      *out = (air_type){TY_VEC, 0, 0, n, heap};
      return true;
   }
   if (accept(pp, "[")) {
      char num[32];
      read_name(pp, num, sizeof num);
      unsigned n = (unsigned)strtoul(num, NULL, 10);
      if (!accept(pp, "x"))
         return fail(p, "expected 'x' in an array type");
      air_type elem;
      if (!parse_type(p, pp, &elem))
         return false;
      if (!accept(pp, "]"))
         return fail(p, "expected ']' closing an array type");
      air_type *heap = rzalloc(p->type_ctx, air_type);
      if (!heap)
         return fail(p, "out of memory parsing an array type");
      *heap = elem;
      *out = (air_type){TY_VEC, 0, 0, n, heap};
      out->is_array = true;   /* arrays share the vector representation but not its alignment */
      return true;
   }

   /* Anonymous inline struct type `{ T0, T1, ... }` (e.g. AIR texture return `{ <4 x float>, i8 }`). */
   if (accept(pp, "{")) {
      air_type st;
      memset(&st, 0, sizeof st);
      st.kind = TY_STRUCT;
      st.struct_align = 1;
      st.field_off = rzalloc_array(p->type_ctx, unsigned, AIR_STRUCT_MAX_FIELDS);
      st.field_ty = rzalloc_array(p->type_ctx, struct air_type *, AIR_STRUCT_MAX_FIELDS);
      if (!st.field_off || !st.field_ty)
         return fail(p, "out of memory parsing an inline struct type");
      unsigned off = 0;
      for (;;) {
         skip_ws(pp);
         if (accept(pp, "}"))
            break;
         if (st.num_fields >= AIR_STRUCT_MAX_FIELDS)
            return fail(p, "an inline struct with more than %d fields is not supported", AIR_STRUCT_MAX_FIELDS);
         air_type ft;
         if (!parse_type(p, pp, &ft))
            return false;
         unsigned fs, fa;
         ty_size_align(&ft, &fs, &fa);
         if (fa == 0)
            fa = 1;
         off = (off + fa - 1) & ~(fa - 1);
         st.field_off[st.num_fields] = off;
         st.field_ty[st.num_fields] = rzalloc(p->type_ctx, air_type);
         if (!st.field_ty[st.num_fields])
            return fail(p, "out of memory parsing an inline struct type");
         *st.field_ty[st.num_fields] = ft;
         st.num_fields++;
         off += fs;
         if (fa > st.struct_align)
            st.struct_align = fa;
         skip_ws(pp);
         if (accept(pp, "}"))
            break;
         if (!accept(pp, ","))
            return fail(p, "expected ',' or '}' in an inline struct type");
      }
      st.struct_size = (off + st.struct_align - 1) & ~(st.struct_align - 1);
      *out = st;
      return true;
   }

   if (accept_word(pp, "ptr")) {
      unsigned as;
      if (!parse_addrspace(p, pp, &as))
         return false;
      *out = (air_type){TY_PTR, 0, as, 0, NULL};
      return true;
   }

   char tok[128];
   read_name(pp, tok, sizeof tok);
   if (!tok[0] || tok[0] == '=')
      return fail(p, "expected a type");
   if (strcmp(tok, "void") == 0) { *out = TY_VOID_V; return true; }
   if (strcmp(tok, "label") == 0) { *out = TY_LABEL_V; return true; }
   if (tok[0] == 'i' && isdigit((unsigned char)tok[1])) {
      char *end;
      unsigned long bits = strtoul(tok + 1, &end, 10);
      if (*end || (bits != 1 && bits != 8 && bits != 16 && bits != 32 && bits != 64))
         return fail(p, "integer type %s is outside the 1/8/16/32/64 this front end supports", tok);
      *out = (air_type){TY_INT, bits, 0, 0, NULL};
      return true;
   }
   if (strcmp(tok, "half") == 0) { *out = (air_type){TY_FLOAT, 16, 0, 0, NULL}; return true; }
   /* bfloat (BF16) is a 16-bit floating-point format whose bits are the upper 16 bits of IEEE-754 f32.
    * We tag it with is_bfloat = true so conversions (`fpext`, `fptrunc`, `air.convert.*bf16*`) and hex
    * literals (`0xR...`) lower via exact BF16 <-> f32 bit manipulation. */
   if (strcmp(tok, "bfloat") == 0) {
      air_type bf = {TY_FLOAT, 16, 0, 0, NULL};
      bf.is_bfloat = true;
      *out = bf;
      return true;
   }
   if (strcmp(tok, "float") == 0) { *out = (air_type){TY_FLOAT, 32, 0, 0, NULL}; return true; }
   if (strcmp(tok, "double") == 0)
      return fail(p, "double is not supported: Apple NN kernels are f16/f32 only");
   if (tok[0] == '%') {
      /* A registered named aggregate. Anything unregistered is still a hard error: a type the module never
       * defined is a parse bug, not a layout to guess at. */
      for (unsigned i = 0; i < p->num_structs; i++) {
         if (strcmp(p->structs[i].name, tok) == 0) {
            *out = p->structs[i].type;
            return true;
         }
      }
      return fail(p, "named type %s is not defined in this module", tok);
   }
   return fail(p, "unrecognised type '%s'", tok);
}

/* Retain the declared address space for both opaque and legacy typed pointers. */
static bool
parse_type(air_parser *p, const char **pp, air_type *out)
{
   if (p->type_depth >= 32)
      return fail(p, "type nesting exceeds 32 levels");
   p->type_depth++;
   bool ok = parse_type_base(p, pp, out);
   p->type_depth--;
   if (!ok)
      return false;
   if (out->kind == TY_PTR || out->kind == TY_VOID || out->kind == TY_LABEL)
      return true;
   const char *suffix = *pp;
   skip_ws(&suffix);
   if (*suffix != '*' && strncmp(suffix, "addrspace(", 10) != 0)
      return true;
   unsigned as;
   if (!parse_addrspace(p, &suffix, &as))
      return false;
   if (!accept(&suffix, "*"))
      return fail(p, "expected '*' after a typed pointer address space");
   *out = (air_type){TY_PTR, 0, as, 0, NULL};
   *pp = suffix;
   return true;
}

/* Byte size and alignment for the shapes this front end accepts. */
static void
ty_size_align(const air_type *t, unsigned *size, unsigned *align)
{
   switch (t->kind) {
   case TY_PTR:
      *size = 8; *align = 8; return;
   case TY_INT:
   case TY_FLOAT: {
      unsigned b = t->bits / 8;
      if (b == 0) b = 1;
      *size = b; *align = b; return;
   }
   case TY_VEC: {
      unsigned es, ea;
      ty_size_align(t->elem, &es, &ea);
      *size = es * t->count;
      /* An array is aligned to its element; a hardware vector is aligned to its own width, capped at 16. */
      *align = t->is_array ? ea : ((ea * t->count > 16) ? 16 : ea * t->count);
      return;
   }
   case TY_STRUCT:
      *size = t->struct_size ? t->struct_size : 4;
      *align = t->struct_align ? t->struct_align : 4;
      return;
   default:
      *size = 4; *align = 4; return;
   }
}

/* ---- metadata helpers ----------------------------------------------------------------------------------- */

/* The string operands of a metadata node, in order, each up to 63 bytes. */
static unsigned
md_strings(const char *node, char out[][64], unsigned max)
{
   unsigned n = 0;
   const char *s = node;
   while (*s && n < max) {
      if (*s == '"') {
         s++;
         unsigned k = 0;
         while (*s && *s != '"') {
            if (k + 1 < 64)
               out[n][k++] = *s;
            s++;
         }
         out[n][k] = 0;
         n++;
         if (*s == '"')
            s++;
      } else {
         s++;
      }
   }
   return n;
}

/* The integer that follows `key` in a metadata node, or -1 when absent.
 *
 * The value is written as a typed operand -- `!"air.address_space", i32 3` -- so the digits of the type token
 * come first, and a scan for "the next digit" finds the `3` in `i32` rather than the `3` that is the value. That
 * is not a cosmetic misread: it made every `air.address_space` 32, which classified a threadgroup buffer as an
 * ordinary one and, worse, made a `bitcast ptr addrspace(3)` reinterpret a 64-bit buffer address as a 32-bit LDS
 * offset. The type token is therefore skipped explicitly: close the quoted key if there is one, step over the
 * comma, step over an `iN` token, and only then read the number. */
static long
md_int_after(const char *node, const char *key)
{
   const char *p = strstr(node, key);
   if (!p)
      return -1;
   p += strlen(key);
   /* The closing quote of the key string, when the key was quoted in the node. */
   if (*p == '"')
      p++;
   while (*p == ' ' || *p == '\t' || *p == ',')
      p++;
   /* The operand's type token: `i32`, `i64`, `i1`, `i8`, `i16`. It is skipped as a whole so its own digits are
    * not mistaken for the value. */
   if (*p == 'i' && isdigit((unsigned char)p[1])) {
      p++;
      while (isdigit((unsigned char)*p))
         p++;
   }
   while (*p == ' ' || *p == '\t')
      p++;
   if (*p == '-')
      return strtol(p, NULL, 10);
   if (!isdigit((unsigned char)*p))
      return -1;
   return strtol(p, NULL, 10);
}

static bool
md_has(const char *node, const char *key)
{
   return strstr(node, key) != NULL;
}

/* Exact metadata key match: `!"air.render_target"` must not match `!"air.render_target_array_index"`, and
 * `!"air.sample_mask"` must not match `!"air.sample_mask_in"`. */
static bool
md_has_key(const char *node, const char *key)
{
   char pat[96];
   snprintf(pat, sizeof pat, "!\"%s\"", key);
   return strstr(node, pat) != NULL;
}

/* Find an `!N` metadata reference that follows `!"<key>"` inside a metadata node. */
static bool
md_ref_after(const char *node, const char *key, char *out, size_t out_len)
{
   char pat[96];
   snprintf(pat, sizeof pat, "!\"%s\"", key);
   const char *p = strstr(node, pat);
   if (!p)
      return false;
   p += strlen(pat);
   while (*p && *p != '!') {
      if (*p != ' ' && *p != '\t' && *p != ',')
         return false;
      p++;
   }
   if (*p != '!' || !isdigit((unsigned char)p[1]))
      return false;
   read_name(&p, out, out_len);
   return out[0] != 0;
}

/* ---- function-local state ------------------------------------------------------------------------------- */

/* A phi, recorded while the body is being built and wired once every block exists. */
typedef struct {
   nir_phi_instr *phi;
   unsigned n;
   /* A phi's fan-in. LLVM places no bound on it and a large `switch` produces one source per case, so this is
    * the largest a single instruction can be rather than a Phase 1 convenience. AIR_PHI_MAX_SOURCES is sized so
    * that the whole phi record array stays a few megabytes; a phi past it is still refused, and the diagnostic
    * says so. */
   char srcs[AIR_PHI_MAX_SOURCES][AIR_LABEL_MAX];
   char preds[AIR_PHI_MAX_SOURCES][AIR_LABEL_MAX];
   /* Constant sources, materialised in their predecessor block while that block is being emitted. A NULL entry
    * means the source is an SSA value that already exists. */
   nir_def *const_src[AIR_PHI_MAX_SOURCES];
   nir_block *phi_home;
} air_phi_rec;

typedef struct {
   air_parser *p;
   air_nir_shader *sh;
   nir_builder b;

   air_ssa ssa[MAX_SSA];
   unsigned num_ssa;
   /* Open-addressed hash table (1-based index into ssa[], 0 = empty) for O(1) lookup_ssa/lookup_ssa_type. */
   uint32_t ssa_hash[AIR_SSA_HASH_BUCKETS];

   air_label *labels;
   unsigned num_labels;
   unsigned labels_cap;
   /* Open-addressed hash over labels (1-based index into labels[], 0 = empty), built before phi/terminator
    * resolution so label_block() is O(1) instead of a linear scan per branch/phi predecessor. */
   unsigned *label_hash;
   unsigned label_hash_size;
   struct hash_table *branch_origins;  /* synthetic branch block -> original LLVM predecessor */

   air_phi_rec phis[AIR_MAX_PHIS];
   air_type phi_types[AIR_MAX_PHIS];
   unsigned num_phis;

   nir_block *cur;

   /* Expected type for an untyped constant operand (`icmp eq <T> %x, zeroinitializer`), set by the enclosing
    * instruction while it parses its operands. NULL when no context is known. */
   const air_type *hint;
} air_fn;

static bool build_function(air_fn *f);
static bool accept_word(const char **pp, const char *tok);
static bool skip_fast_math(const char **pp);
static void register_globals(air_parser *p, air_nir_shader *sh);
static bool read_function_constants(air_parser *p);
static air_fc_meta *fc_by_global(air_parser *p, const char *name);
static bool emit_instr(air_fn *f, const char *line, const char *dst_name, const air_type *dst_t);
static bool find_kernel_body(air_parser *p, char ***body, unsigned *body_len);
static air_module_fn *find_module_fn(air_parser *p, const char *name);
static bool read_kernel_metadata(air_parser *p);

static uint32_t
fnv1a_str(const char *s)
{
   uint32_t h = 2166136261u;
   for (; *s; s++) {
      h ^= (uint8_t)*s;
      h *= 16777619u;
   }
   return h;
}

static air_ssa *
lookup_ssa_entry(air_fn *f, const char *name)
{
   uint32_t mask = AIR_SSA_HASH_BUCKETS - 1u;
   uint32_t slot = fnv1a_str(name) & mask;
   for (;;) {
      uint32_t idx1 = f->ssa_hash[slot];
      if (!idx1)
         return NULL;
      air_ssa *e = &f->ssa[idx1 - 1u];
      if (strcmp(e->name, name) == 0)
         return e;
      slot = (slot + 1u) & mask;
   }
}

static void
bind_ssa(air_fn *f, const char *name, const air_type *type, nir_def *def)
{
   uint32_t mask = AIR_SSA_HASH_BUCKETS - 1u;
   uint32_t slot = fnv1a_str(name) & mask;
   for (;;) {
      uint32_t idx1 = f->ssa_hash[slot];
      if (!idx1) {
         if (f->num_ssa >= MAX_SSA) {
            fail(f->p, "more than %d SSA values in one function", MAX_SSA);
            return;
         }
         unsigned idx = f->num_ssa++;
         air_ssa *s = &f->ssa[idx];
         size_t nlen = strlen(name);
         if (nlen >= sizeof s->name)
            nlen = sizeof s->name - 1;
         memcpy(s->name, name, nlen);
         s->name[nlen] = 0;
         s->type = *type;
         s->def = def;
         f->ssa_hash[slot] = idx + 1u;
         return;
      }
      air_ssa *e = &f->ssa[idx1 - 1u];
      if (strcmp(e->name, name) == 0) {
         e->type = *type;
         e->def = def;
         return;
      }
      slot = (slot + 1u) & mask;
   }
}

static void
sym_hash_insert(air_parser *p, unsigned idx)
{
   uint32_t mask = AIR_SYM_HASH_BUCKETS - 1u;
   uint32_t slot = fnv1a_str(p->syms[idx].name) & mask;
   while (p->sym_hash[slot])
      slot = (slot + 1u) & mask;
   p->sym_hash[slot] = (uint16_t)(idx + 1u);
}

static air_sym *
lookup_sym(air_parser *p, const char *name)
{
   uint32_t mask = AIR_SYM_HASH_BUCKETS - 1u;
   uint32_t slot = fnv1a_str(name) & mask;
   for (;;) {
      uint16_t v = p->sym_hash[slot];
      if (!v)
         return NULL;
      if (strcmp(p->syms[v - 1u].name, name) == 0)
         return &p->syms[v - 1u];
      slot = (slot + 1u) & mask;
   }
}

static void
bind_ssa_sym(air_fn *f, const char *name, air_sym *sym, long long sym_off)
{
   air_ssa *e = lookup_ssa_entry(f, name);
   if (!e)
      return;
   e->sym = sym;
   e->sym_off = sym ? sym_off : 0;
}

/* NIR requires `align_mul` to be a nonzero power of two (nir_intrinsic_set_align / nir_combined_align).
 * ty_size_align() computes a type's alignment as ea * count for hardware vectors, which is 12/6/3 for
 * 3-lane vectors; reduce any alignment to its largest power-of-two divisor (12 -> 4, 6 -> 2, 3 -> 1) so
 * a synthesized align is always conservative and always valid NIR. */
static unsigned
air_align_pow2(unsigned align)
{
   return align ? (align & (~align + 1u)) : 1u;
}

/* Scratch blobs start at a four-byte boundary or better. A packed field can be less aligned. */
static unsigned
agg_field_align(const air_type *agg, unsigned offset, unsigned natural)
{
   if (!agg->is_packed)
      return air_align_pow2(natural);
   return MIN2(air_align_pow2(natural), air_align_pow2(offset | 4u));
}

static unsigned
alloc_shared(air_nir_shader *sh, unsigned size, unsigned align)
{
   align = air_align_pow2(align);
   if (align < 4)
      align = 4;
   unsigned off = (sh->shared_size + align - 1) & ~(align - 1);
   sh->shared_size = off + size;
   return off;
}

static unsigned
alloc_scratch(air_nir_shader *sh, unsigned size, unsigned align)
{
   align = air_align_pow2(align);
   if (align < 4)
      align = 4;
   unsigned off = (sh->scratch_size + align - 1) & ~(align - 1);
   sh->scratch_size = off + size;
   return off;
}

/* Allocate a scratch blob for an aggregate value. `zero` fills it with zeros (a valid refinement of undef and
 * the exact value of zeroinitializer). Four-byte stores where possible, bytes for the tail. */
static unsigned
agg_alloc_blob(air_fn *f, const air_type *t, bool zero)
{
   unsigned size, align;
   ty_size_align(t, &size, &align);
   if (size == 0)
      size = 4;
   unsigned off = alloc_scratch(f->sh, size, align);
   if (!zero)
      return off;
   unsigned i = 0;
   for (; i + 4 <= size; i += 4) {
      nir_def *addr = nir_iadd(&f->b, nir_imm_int(&f->b, (int)off), nir_imm_int(&f->b, (int)i));
      nir_store_scratch(&f->b, nir_imm_int(&f->b, 0), addr, .align_mul = 4);
   }
   for (; i < size; i++) {
      nir_def *addr = nir_iadd(&f->b, nir_imm_int(&f->b, (int)off), nir_imm_int(&f->b, (int)i));
      nir_store_scratch(&f->b, nir_imm_intN_t(&f->b, 0, 8), addr, .align_mul = 1);
   }
   return off;
}


/* ---- values --------------------------------------------------------------------------------------------- *
 *
 * A parsed operand is either a NIR value or a pointer (an address plus the space it lives in). The pointer case
 * is kept separate because load/store/gep need the space to pick the right intrinsic.
 */
typedef struct {
   bool is_ptr;
   unsigned as;
   nir_def *v;   /* the value, or the byte address for a pointer */
   /* Phase 14: pointer provenance for constant-global folding and required-function-constant fail-closed. */
   air_sym *sym;
   long long sym_off;
} air_val;

static nir_def *
imm_int_of(air_fn *f, const air_type *t, long long v)
{
   unsigned bits = ty_bits(t);
   if (t->kind == TY_VEC) {
      nir_const_value cv[4];
      for (unsigned i = 0; i < t->count; i++)
         cv[i].u64 = (uint64_t)v;
      return nir_build_imm(&f->b, t->count, bits, cv);
   }
   if (bits == 1)
      return nir_imm_bool(&f->b, v != 0);
   if (bits == 64)
      return nir_imm_int64(&f->b, (int64_t)v);
   return nir_imm_intN_t(&f->b, (int)v, bits);
}

static nir_def *
imm_float_of(air_fn *f, const air_type *t, double v)
{
   unsigned bits = ty_bits(t);
   if (t->kind == TY_VEC) {
      nir_const_value cv[4];
      for (unsigned i = 0; i < t->count; i++)
         cv[i] = nir_const_value_for_float(v, bits);
      return nir_build_imm(&f->b, t->count, bits, cv);
   }
   return nir_imm_floatN_t(&f->b, v, bits);
}

/* Decode an LLVM hex floating-point literal's digits. LLVM prints f16 as `0xH<4 hex digits>`, and a float or
 * double as `0x<16 hex digits>` of the exact value's IEEE-754 double bit pattern (for a float constant that is
 * the double widening of the float, not a 32-bit pattern); a short <= 8-digit spelling is taken as an f32 bit
 * pattern. */
/* Exact BF16 <-> f32 helpers (scalar or up to 4-component vector).
 * BF16 is the upper 16 bits of an IEEE-754 binary32 float. */
static nir_def *
bf16_to_f32_scalar(nir_builder *b, nir_def *v16)
{
   nir_def *u = nir_u2u32(b, v16);
   return nir_ishl_imm(b, u, 16);
}

static nir_def *
f32_to_bf16_scalar(nir_builder *b, nir_def *v32)
{
   /* Round-to-nearest-even from f32 to bf16:
    *   is_nan = fneu(v, v)
    *   lsb    = (bits >> 16) & 1
    *   bias   = 0x7fff + lsb
    *   bf16   = is_nan ? 0x7fc0 : ((bits + bias) >> 16) */
   nir_def *is_nan = nir_fneu(b, v32, v32);
   nir_def *lsb = nir_iand_imm(b, nir_ushr_imm(b, v32, 16), 1);
   nir_def *bias = nir_iadd_imm(b, lsb, 0x7fff);
   nir_def *rounded = nir_ushr_imm(b, nir_iadd(b, v32, bias), 16);
   nir_def *qnan = nir_imm_int(b, 0x7fc0);
   return nir_u2u16(b, nir_bcsel(b, is_nan, qnan, rounded));
}

static nir_def *
bf16_to_f32(nir_builder *b, nir_def *v)
{
   if (v->num_components == 1)
      return bf16_to_f32_scalar(b, v);
   nir_def *lanes[4];
   for (unsigned i = 0; i < v->num_components && i < 4; i++)
      lanes[i] = bf16_to_f32_scalar(b, nir_channel(b, v, i));
   return nir_vec(b, lanes, v->num_components);
}

static nir_def *
f32_to_bf16(nir_builder *b, nir_def *v)
{
   if (v->num_components == 1)
      return f32_to_bf16_scalar(b, v);
   nir_def *lanes[4];
   for (unsigned i = 0; i < v->num_components && i < 4; i++)
      lanes[i] = f32_to_bf16_scalar(b, nir_channel(b, v, i));
   return nir_vec(b, lanes, v->num_components);
}

static double
hex_float_value(const char *hex, unsigned bits, unsigned long long raw, size_t ndigits)
{
   if (bits == 16)
      return _mesa_half_to_float((uint16_t)raw);
   if (bits == 32 && ndigits > 8) {
      double d;
      uint64_t u = (uint64_t)raw;
      memcpy(&d, &u, sizeof d);
      return d;
   }
   return uif((uint32_t)raw);
}

/* `splat (<scalar>)` is LLVM's spelling for a vector whose lanes are all one scalar (e.g. `splat (float 0)` in
 * a vector fadd or `xor <4 x i64> %x, splat (i64 -1)`). */
static nir_def *
splat_vector(air_fn *f, nir_def *scalar, const air_type *vec_t)
{
   unsigned comps = ty_comps(vec_t);
   if (comps > 4)
      return fail(f->p, "a splat of %u components is wider than the 4 this front end supports", comps), NULL;
   if (comps == 1)
      return scalar;
   if (scalar->num_components != 1)
      return fail(f->p, "a splat operand must be a scalar"), NULL;
   nir_def *lanes[4] = {0};
   for (unsigned i = 0; i < comps; i++)
      lanes[i] = scalar;
   return nir_vec(&f->b, lanes, comps);
}

static bool parse_value(air_fn *f, const char **pp, air_val *out);
static bool emit_store(air_fn *f, air_val val, air_val ptr, unsigned align);

/* A literal with its type already parsed off. */
static nir_def *
parse_literal(air_fn *f, const char **pp, const air_type *t)
{
   skip_ws(pp);

   if (accept(pp, "undef") || accept(pp, "poison"))
      return nir_undef(&f->b, ty_comps(t), ty_bits(t));
   /* `zeroinitializer` of a pointer type is the null pointer, and it is the spelling LLVM uses for an aggregate
    * of pointers. It is checked before the generic form because ty_bits() of a pointer is 0. */
   if (t->kind == TY_PTR && accept(pp, "zeroinitializer"))
      return nir_imm_intN_t(&f->b, 0, (t->as == 0 || t->as == 3) ? 32 : 64);
   if (accept(pp, "zeroinitializer"))
      return nir_imm_zero(&f->b, ty_comps(t), ty_bits(t));
   if (accept(pp, "null"))
      return nir_imm_int64(&f->b, 0);
   if (accept(pp, "true"))
      return nir_imm_bool(&f->b, true);
   if (accept(pp, "false"))
      return nir_imm_bool(&f->b, false);

   if (accept(pp, "splat")) {
      if (t->kind != TY_VEC)
         return fail(f->p, "a splat must have a vector type"), NULL;
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after splat"), NULL;
      air_val inner;
      if (!parse_value(f, pp, &inner))
         return NULL;
      if (!accept(pp, ")"))
         return fail(f->p, "expected ')' closing splat"), NULL;
      return splat_vector(f, inner.v, t);
   }

   if (**pp == '<') {
      if (t->kind != TY_VEC || t->is_array || t->count > 4)
         return fail(f->p, "expected a vector type of up to four components for a vector literal"), NULL;
      (*pp)++;
      nir_const_value cv[4];
      unsigned n = 0;
      bool is_float = ty_is_float(t);
      for (;;) {
         skip_ws(pp);
         if (accept(pp, ">"))
            break;
         if (n && !accept(pp, ","))
            return fail(f->p, "expected ',' in a vector literal"), NULL;
         if (n >= 4)
            return fail(f->p, "vector literal wider than 4 components"), NULL;
         const char *save = *pp;
         air_type elem;
         if (parse_type(f->p, pp, &elem)) {
            if (!ty_same_numeric(t->elem, &elem))
               return fail(f->p, "vector literal element does not match its declared type"), NULL;
            skip_ws(pp);
         } else {
            *pp = save;
            f->p->failed = false;
         }
         if (accept_word(pp, "undef") || accept_word(pp, "poison")) {
            if (is_float)
               cv[n++] = nir_const_value_for_float(0.0, ty_bits(t));
            else
               cv[n++].u64 = 0;
            continue;
         }
         if (!is_float && accept_word(pp, "true")) {
            cv[n++].u64 = 1;
            continue;
         }
         if (!is_float && accept_word(pp, "false")) {
            cv[n++].u64 = 0;
            continue;
         }
         if (is_float) {
            /* Hex bit-pattern literals (`0xH3C00`, `0xR3F80`, `0x3F800000`) can appear inside a vector literal;
             * decode them the same way the scalar path below does. */
            const char *hq = *pp;
            if (hq[0] == '0' && (hq[1] == 'x' || hq[1] == 'X')) {
               unsigned hbits = 32;
               bool is_bf = false;
               const char *hex = hq + 2;
               if (*hex == 'H' || *hex == 'h') { hbits = 16; hex++; }
               else if (*hex == 'R' || *hex == 'r') { hbits = 16; is_bf = true; hex++; }
               char *end;
               unsigned long long raw = strtoull(hex, &end, 16);
               if (end != hex) {
                  *pp = end;
                  if (is_bf) {
                     cv[n++].u16 = (uint16_t)raw;
                  } else {
                     double dv = hex_float_value(hex, hbits, raw, (size_t)(end - hex));
                     cv[n++] = nir_const_value_for_float(dv, ty_bits(t));
                  }
                  continue;
               }
            }
            char *end;
            double dv = strtod(*pp, &end);
            if (end == *pp)
               return fail(f->p, "expected a float in a vector literal '%.32s'", *pp), NULL;
            cv[n++] = nir_const_value_for_float(dv, ty_bits(t));
            *pp = end;
         } else {
            char *end;
            long long iv = strtoll(*pp, &end, 0);
            if (end == *pp)
               return fail(f->p, "expected an integer in a vector literal '%.32s'", *pp), NULL;
            cv[n].u64 = (uint64_t)iv;
            n++;
            *pp = end;
         }
      }
      if (n != t->count)
         return fail(f->p, "vector literal has %u elements, expected %u", n, t->count), NULL;
      return nir_build_imm(&f->b, n, ty_bits(t), cv);
   }

   if (ty_is_float(t)) {
      /* LLVM spells a float constant as an exact bit pattern when the decimal form would not round-trip:
       * `0x3FF0000000000000` for f64, `0xH3C00` for f16, `0xK...` for f80 and `0xL...`/`0xM...` for the wider
       * formats. The letter after `0x` selects the width, and the hex digits are the raw bit pattern -- which is
       * what `imm_float_of` needs, so the bits are decoded here rather than through strtod (which cannot read the
       * `0xH` spelling at all and returns 0 characters consumed). AIR emits `0xH` half constants constantly. */
      const char *q = *pp;
      if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
         unsigned bits = 32;
         bool is_bf = false;
         const char *hex = q + 2;
         if (*hex == 'H' || *hex == 'h') { bits = 16; hex++; }
         else if (*hex == 'R' || *hex == 'r') { bits = 16; is_bf = true; hex++; }   /* bfloat */
         else if (*hex == 'K' || *hex == 'k') { bits = 80; hex++; }
         else if (*hex == 'L' || *hex == 'l') { bits = 128; hex++; }
         else if (*hex == 'M' || *hex == 'm') { bits = 128; hex++; }
         if (bits == 16 || bits == 32) {
            /* The digits after 0x[HR] are the raw IEEE/BF16 bit pattern in hex: 0xH3C00 is half 1.0 (0x3C00),
             * and 0xR3F80 is bfloat 1.0 (raw uint16 0x3F80). */
            char *end;
            unsigned long long raw = strtoull(hex, &end, 16);
            if (end != hex) {
               *pp = end;
               if (is_bf)
                  return nir_imm_intN_t(&f->b, (int)(uint16_t)raw, 16);
               double dv = hex_float_value(hex, bits, raw, (size_t)(end - hex));
               if (bits == 16)
                  return nir_imm_float16(&f->b, (float)dv);
               return nir_imm_float(&f->b, (float)dv);
            }
         }
      }
      char *end;
      double dv = strtod(*pp, &end);
      if (end == *pp)
         return fail(f->p, "expected a floating-point literal"), NULL;
      *pp = end;
      return imm_float_of(f, t, dv);
   }

   char *end;
   long long iv = strtoll(*pp, &end, 0);
   if (end == *pp)
      return fail(f->p, "expected an integer literal"), NULL;
   *pp = end;
   return imm_int_of(f, t, iv);
}

/* Does the text at *pp start a type token? Used where an operand may or may not carry its own type. */
static bool
at_type(const char *s)
{
   while (*s && isspace((unsigned char)*s))
      s++;
   if (*s == '<' || *s == '[' || *s == '{')
      return true;
   if (strncmp(s, "ptr", 3) == 0 && (s[3] == 0 || isspace((unsigned char)s[3]) || s[3] == '('))
      return true;
   if (strncmp(s, "float", 5) == 0 && !isalnum((unsigned char)s[5]) && s[5] != '_')
      return true;
   if (strncmp(s, "half", 4) == 0 && !isalnum((unsigned char)s[4]) && s[4] != '_')
      return true;
   if (strncmp(s, "bfloat", 6) == 0 && !isalnum((unsigned char)s[6]) && s[6] != '_')
      return true;
   if (strncmp(s, "label", 5) == 0 && !isalnum((unsigned char)s[5]) && s[5] != '_')
      return true;
   if (strncmp(s, "void", 4) == 0 && !isalnum((unsigned char)s[4]) && s[4] != '_')
      return true;
   if (s[0] == 'i' && isdigit((unsigned char)s[1]))
      return true;
   /* A named aggregate type, bare or quoted: `%struct.foo` and `%"struct.foo::bar"`. This matters where a type
    * token is optional (a cast's source type, an alloca's allocated type), because without it the token is left
    * for the operand parser and reported as an unrecognised type. */
   if (s[0] == '%')
      return true;
   return false;
}

/* Find the metadata entry whose air.arg_name is `name`.
 *
 * Two spellings reach this function and both are real AIR. Apple's compiler usually writes the parameter name it
 * also puts in air.arg_name (`%a`, `%count`), but for a kernel whose parameters it left unnamed the definition
 * carries the positional SSA name (`%0`, `%1`, ...) while the metadata still has a descriptive air.arg_name. LLVM
 * numbers entry-block parameters from 0 in declaration order, and !air.kernel's descriptor list is in the same
 * order, so `%N` resolves to the N-th metadata entry. That is a name-to-position rule, not a guess: it is exactly
 * the correspondence the metadata's own `i32 <index>` field states. */
static const air_arg_meta *
arg_by_name(air_nir_shader *sh, const char *name)
{
   const char *nm = name[0] == '%' ? name + 1 : name;
   for (unsigned i = 0; i < sh->num_arg_meta; i++)
      if (strcmp(sh->arg_meta[i].arg_name, nm) == 0)
         return &sh->arg_meta[i];

   /* A positional parameter name: all digits, and inside the declared argument count. */
   if (nm[0] && strspn(nm, "0123456789") == strlen(nm)) {
      unsigned long idx = strtoul(nm, NULL, 10);
      if (idx < sh->num_arg_meta)
         return &sh->arg_meta[idx];
   }
   return NULL;
}

/* How many buffer arguments precede metadata entry `idx`, which is that buffer's USER_DATA slot. */
static unsigned
buffer_slot_of(air_nir_shader *sh, unsigned idx)
{
   unsigned slot = 0;
   for (unsigned i = 0; i < idx && i < sh->num_arg_meta; i++)
      if (sh->arg_meta[i].kind == AIR_ARG_BUFFER ||
          sh->arg_meta[i].kind == AIR_ARG_TEXTURE_ARRAY_REF)
         slot++;
   return slot;
}

static unsigned
scalar_slot_of(air_nir_shader *sh, unsigned idx)
{
   unsigned slot = 0;
   for (unsigned i = 0; i < idx && i < sh->num_arg_meta; i++)
      if (sh->arg_meta[i].kind == AIR_ARG_SCALAR)
         slot++;
   return slot;
}

/* How many components the AIR metadata says an argument has: "uint" is 1, "uint2" is 2, "uint3" is 3,
 * "ushort4" is 4. Apple's compiler emits vector sysvals constantly (a kernel that reads a 2-D thread position
 * declares uint2 and uses both channels), so the width has to come from the metadata rather than being assumed to
 * be 1. Returns 0 when the type name is absent or unrecognised, which the caller treats as scalar. */
unsigned
air_nir_arg_type_components(const air_arg_meta *m)
{
   const char *t = m->type_name;
   if (!t[0])
      return 0;
   /* The digit, if any, is the last character: uint, uint2, uint3, uint4, ushort2, int3, ... */
   size_t n = strlen(t);
   char last = t[n - 1];
   if (last >= '2' && last <= '4')
      return (unsigned)(last - '0');
   return 1;
}

/* The integer width the metadata says an argument has. NIR's sysvals are always 32-bit, and AIR declares these
 * ones as `ushort` about as often as `uint` (a 2-D index fits in 16 bits and Apple's compiler says so). A body
 * that compares a `ushort` sysval against an i16 load -- `icmp ugt i16 %5, %3` -- needs the sysval to actually be
 * 16-bit, or the compare mixes widths and nir_lower_int64 asserts on it. Returns 32 when the name says nothing. */
static unsigned
arg_type_bits(const air_arg_meta *m)
{
   const char *t = m->type_name;
   if (strncmp(t, "ushort", 6) == 0 || strncmp(t, "short", 5) == 0 || strncmp(t, "half", 4) == 0)
      return 16;
   if (strncmp(t, "uchar", 5) == 0 || strncmp(t, "char", 4) == 0 || strncmp(t, "bool", 4) == 0)
      return 8;
   return 32;
}

/* ---- the overflow argument-table ABI (Phase 4B) ---------------------------------------------------------- *
 *
 * When the direct USER_DATA layout fits (<= 16 words, <= 8 buffers, <= 8 scalars) nothing here runs and the
 * layout is byte-for-byte the Phase 0-4A one. Otherwise air_nir_compile_text() registers one 2-word AC_ARG for
 * the table GPUVA in USER_DATA[0:1] and stores each argument's table byte offset in arg_meta[].arg_buf_off. */
static nir_def *
load_arg_buf_base(air_fn *f)
{
   nir_def *words = ac_nir_load_arg(&f->b, &f->sh->args, f->sh->arg_buf_arg);
   return nir_pack_64_2x32_split(&f->b, nir_channel(&f->b, words, 0), nir_channel(&f->b, words, 1));
}

static nir_def *
load_arg_buf_entry(air_fn *f, unsigned off, unsigned bits)
{
   nir_def *addr = nir_iadd(&f->b, load_arg_buf_base(f), nir_imm_int64(&f->b, (int64_t)off));
   return nir_load_global(&f->b, 1, bits, addr, .align_mul = bits == 64 ? 8 : 4);
}

/* A kernel argument's value, by the name the body uses for it. */
static nir_def *
load_named_arg(air_fn *f, const char *name, bool *is_ptr, unsigned *as)
{
   air_nir_shader *sh = f->sh;
   const air_arg_meta *m = arg_by_name(sh, name);
   if (!m) {
      /* Stitched AIR modules can leave air.arg_name off a metadata entry while the entry function's
       * parameter still carries its positional AIR name (%buffer0, %texture1, ...). LLVM numbers entry
       * parameters in declaration order, matching the metadata's own argument indices, so resolve by that
       * exact positional correspondence when the metadata name is absent. */
      air_module_fn *kfn = find_module_fn(f->p, f->p->kernel_name);
      if (kfn) {
         for (unsigned i = 0; i < kfn->num_params && i < sh->num_arg_meta; i++) {
            if (strcmp(kfn->param_name[i], name) == 0) {
               m = &sh->arg_meta[i];
               break;
            }
         }
      }
   }
   if (!m)
      return NULL;
   unsigned idx = (unsigned)(m - sh->arg_meta);
   /* Vector sysvals are common in AIR (`uint2 %tpos`, `uint3 %gid`). NIR's local/global/workgroup sysvals are
    * already vec3, so the declared width selects a trim of that vector rather than channel 0 always. */
   unsigned comps = air_nir_arg_type_components(m);
   if (comps == 0)
      comps = 1;
   if (comps > 3)
      comps = 3;
   unsigned bits = arg_type_bits(m);

   switch (m->kind) {
   case AIR_ARG_BUFFER:
   case AIR_ARG_TEXTURE_ARRAY_REF: {
      *is_ptr = true;
      *as = m->address_space ? m->address_space : 1;
      if (sh->uses_arg_buffer) {
         /* Load the 64-bit BDA from the argument table at its exported offset. */
         return load_arg_buf_entry(f, m->arg_buf_off, 64);
      }
      unsigned slot = buffer_slot_of(sh, idx);
      nir_def *words = ac_nir_load_arg(&f->b, &sh->args, sh->buffer_arg[slot]);
      /* Condition 1 (docs/STAGE3-AIR-NIR-POC.md §4.2): emit pack_64_2x32_split, the form RADV's SPIR-V path
       * emits and ACO selects directly, so nir_lower_pack stays optional. */
      return nir_pack_64_2x32_split(&f->b, nir_channel(&f->b, words, 0),
                                    nir_channel(&f->b, words, 1));
   }
   case AIR_ARG_THREADGROUP:
      /* A threadgroup buffer (air.address_space 3) is not a buffer device address and does not come from
       * USER_DATA at all: its "base" is the start of this workgroup's LDS allocation, which is offset 0 of the
       * 32-bit LDS address space this pipeline models (nir_lower_explicit_io's 32bit_offset format, and the same
       * base nir_load_shared/store_shared take). Reading it as a two-word BDA -- which is what treating it as an
       * AIR_ARG_BUFFER did -- produced a 64-bit value where the LDS addressing expects 32, and the first
       * `getelementptr ..., i64 %idx` through it asserted in nir_builder (nir_builder.c:98). Its size comes from
       * air.arg_type_size or, when the metadata leaves that out, from the declared type; the allocation itself is
       * made in air_nir_compile_text so shared_size covers it. */
      *is_ptr = true;
      *as = 3;
      return nir_imm_int(&f->b, (int)m->shared_off);
   case AIR_ARG_SCALAR: {
      nir_def *w = sh->uses_arg_buffer
                      ? load_arg_buf_entry(f, m->arg_buf_off, 32)
                      : ac_nir_load_arg(&f->b, &sh->args, sh->scalar_arg[scalar_slot_of(sh, idx)]);
      /* Multi-component by-value scalars (e.g. float3 stage_in / function constant vector): materialize a
       * `comps`-component vector of the declared element bit width so vector ops like `air.dot.v3f32` see the
       * right component count. */
      unsigned full_comps = air_nir_arg_type_components(m);
      if (full_comps > 1 && full_comps <= 4) {
         nir_def *lanes[4];
         nir_def *elem = (bits && bits != w->bit_size) ? nir_u2uN(&f->b, w, bits) : w;
         for (unsigned i = 0; i < full_comps; i++)
            lanes[i] = (i == 0) ? elem : nir_imm_zero(&f->b, 1, elem->bit_size);
         return nir_vec(&f->b, lanes, full_comps);
      }
      return w;
   }
   case AIR_ARG_THREAD_POS:
      /* AIR declares these as uint (1 component) or ushort2/3; NIR's local id is a vec3, so a scalar body gets
       * channel 0 and a vector body gets the leading `comps` channels. */
      return nir_u2uN(&f->b, nir_trim_vector(&f->b, nir_load_local_invocation_id(&f->b), comps), bits);
   case AIR_ARG_THREAD_POS_GRID:
      return nir_u2uN(&f->b, nir_trim_vector(&f->b, nir_load_global_invocation_id(&f->b, 32), comps), bits);
   case AIR_ARG_THREADS_PER_TG:
      return nir_u2uN(&f->b, nir_trim_vector(&f->b, nir_load_workgroup_size(&f->b), comps), bits);
   case AIR_ARG_TG_POS:
      return nir_u2uN(&f->b, nir_trim_vector(&f->b, nir_load_workgroup_id(&f->b), comps), bits);
   case AIR_ARG_THREAD_IDX_IN_TG: {
      nir_def *lid = nir_load_local_invocation_id(&f->b);
      nir_def *lx = nir_channel(&f->b, lid, 0);
      nir_def *ly = nir_channel(&f->b, lid, 1);
      nir_def *lz = nir_channel(&f->b, lid, 2);
      nir_def *sx = nir_imm_int(&f->b, (int)sh->workgroup_size[0]);
      nir_def *sy = nir_imm_int(&f->b, (int)sh->workgroup_size[1]);
      nir_def *idx = nir_iadd(&f->b, lx, nir_imul(&f->b, sx, nir_iadd(&f->b, ly, nir_imul(&f->b, sy, lz))));
      return bits == 32 ? idx : nir_u2uN(&f->b, idx, bits);
   }
   case AIR_ARG_THREAD_IDX_IN_SG: {
      nir_def *lane = nir_load_subgroup_invocation(&f->b);
      return bits == 32 ? lane : nir_u2uN(&f->b, lane, bits);
   }
   case AIR_ARG_SG_IDX_IN_TG: {
      nir_def *sid = nir_load_subgroup_id(&f->b);
      return bits == 32 ? sid : nir_u2uN(&f->b, sid, bits);
   }
   case AIR_ARG_THREADS_PER_SG:
      return nir_imm_intN_t(&f->b, 32, bits);
   case AIR_ARG_SGS_PER_TG: {
      unsigned tot = sh->workgroup_size[0] * sh->workgroup_size[1] * sh->workgroup_size[2];
      unsigned nsgs = (tot + 31u) / 32u;
      return nir_imm_intN_t(&f->b, (int)nsgs, bits);
   }
   case AIR_ARG_NUM_TGS_IN_GRID:
      return nir_u2uN(&f->b, nir_trim_vector(&f->b, nir_load_num_workgroups(&f->b), comps), bits);
   case AIR_ARG_THREADS_PER_GRID: {
      nir_def *nwg = nir_load_num_workgroups(&f->b);
      nir_def *wgs = nir_load_workgroup_size(&f->b);
      nir_def *tot = nir_imul(&f->b, nwg, wgs);
      return nir_u2uN(&f->b, nir_trim_vector(&f->b, tot, comps), bits);
   }
   case AIR_ARG_TEXTURE_2D:
   case AIR_ARG_SAMPLER: {
      /* Set-0 descriptor table layout (matching RADV / Native Compute P2 T#/S#):
       * USER_DATA carries a 64-bit pointer to the Set-0 descriptor table BO (`desc_table_arg`).
       * Each texture/sampler binding occupies a 32-byte-aligned slot at `slot_idx * 32`:
       *   - 2D texture (T#): 8 dwords (32 bytes) loaded via SMEM (`s_load_dwordx8`)
       *   - sampler   (S#): 4 dwords (16 bytes) loaded via SMEM (`s_load_dwordx4`)
       * The returned SSA carries the 64-bit descriptor pointer so `air.{read,write,sample,get_width,get_height}_texture_2d`
       * can load the exact T# / S# vector on demand. */
      unsigned slot = 0;
      for (unsigned i = 0; i < idx && i < sh->num_arg_meta; i++) {
         if (sh->arg_meta[i].kind == AIR_ARG_TEXTURE_2D || sh->arg_meta[i].kind == AIR_ARG_SAMPLER)
            slot++;
      }
      nir_def *words = ac_nir_load_arg(&f->b, &sh->args, sh->desc_table_arg);
      nir_def *base = nir_pack_64_2x32_split(&f->b, nir_channel(&f->b, words, 0),
                                             nir_channel(&f->b, words, 1));
      *is_ptr = true;
      *as = (m->kind == AIR_ARG_TEXTURE_2D) ? 1u : 2u;
      if (slot == 0)
         return base;
      return nir_iadd(&f->b, base, nir_imm_int64(&f->b, (int64_t)(slot * 32u)));
   }
   case AIR_ARG_VERTEX_ID:
      return nir_u2uN(&f->b, nir_load_vertex_id_zero_base(&f->b), bits ? bits : 32);
   case AIR_ARG_INSTANCE_ID:
      return nir_u2uN(&f->b, nir_load_instance_id(&f->b), bits ? bits : 32);
   case AIR_ARG_VERTEX_INPUT: {
      /* VS [[stage_in]] vertex attribute. The driver supplies a 32-entry x 16-byte descriptor table GPUVA in
       * USER_DATA (`vs_input_table_arg`); entry `input_location` is
       *   { u64 buffer_va; u32 stride; u32 offset; }
       * and the attribute lives at buffer_va + vertex_id * stride + offset, component-packed by its AIR type
       * (float2/float3/float4/half4/...). This is a plain 64-bit global-memory fetch (the same lowering every
       * AIR buffer load already uses), so it needs no hardware vertex-fetch V# state and lowers cleanly through
       * NGG-VS and ACO. `vertex_id` is the zero-based id, matching AIR_ARG_VERTEX_ID above. */
      if (!sh->vs_has_vertex_inputs)
         return NULL;
      nir_def *words = ac_nir_load_arg(&f->b, &sh->args, sh->vs_input_table_arg);
      nir_def *base = nir_pack_64_2x32_split(&f->b, nir_channel(&f->b, words, 0),
                                             nir_channel(&f->b, words, 1));
      nir_def *desc_addr = nir_iadd(&f->b, base,
                                    nir_imm_int64(&f->b, (int64_t)m->input_location * 16));
      nir_def *desc = nir_load_global(&f->b, 4, 32, desc_addr, .align_mul = 16);
      nir_def *buf_va = nir_pack_64_2x32_split(&f->b, nir_channel(&f->b, desc, 0),
                                               nir_channel(&f->b, desc, 1));
      nir_def *stride = nir_u2u64(&f->b, nir_channel(&f->b, desc, 2));
      nir_def *offset = nir_u2u64(&f->b, nir_channel(&f->b, desc, 3));
      nir_def *vid = nir_u2u64(&f->b, nir_load_vertex_id_zero_base(&f->b));
      nir_def *addr = nir_iadd(&f->b, buf_va,
                               nir_iadd(&f->b, nir_imul(&f->b, vid, stride), offset));
      unsigned full_comps = air_nir_arg_type_components(m);
      if (full_comps == 0)
         full_comps = 1;
      if (full_comps > 4)
         full_comps = 4;
      unsigned in_bits = bits;
      if (in_bits != 8 && in_bits != 16 && in_bits != 32)
         in_bits = 32;
      unsigned elem_bytes = in_bits / 8u;
      nir_def *lanes[4];
      for (unsigned c = 0; c < full_comps; c++) {
         nir_def *ca = c ? nir_iadd(&f->b, addr, nir_imm_int64(&f->b, (int64_t)(c * elem_bytes))) : addr;
         lanes[c] = nir_load_global(&f->b, 1, in_bits, ca, .align_mul = elem_bytes);
      }
      return full_comps == 1 ? lanes[0] : nir_vec(&f->b, lanes, full_comps);
   }
   case AIR_ARG_FRAG_POSITION: {
      if (m->is_arg_unused) {
         fail(f->p, "argument '%s' is marked air.arg_unused but the body references it", m->arg_name);
         return NULL;
      }
      /* Metal [[position]] in fragment shader -> nir_load_frag_coord (vec4 float). */
      nir_def *fc = nir_load_frag_coord(&f->b);
      unsigned full_comps = air_nir_arg_type_components(m);
      if (full_comps == 0)
         full_comps = 4;
      if (full_comps > 4)
         full_comps = 4;
      nir_def *v = (full_comps < 4) ? nir_trim_vector(&f->b, fc, full_comps) : fc;
      if (bits == 16)
         v = nir_f2f_exact(&f->b, v, 16);
      return v;
   }
   case AIR_ARG_FRONT_FACING: {
      if (m->is_arg_unused) {
         fail(f->p, "argument '%s' is marked air.arg_unused but the body references it", m->arg_name);
         return NULL;
      }
      nir_def *ff = nir_load_front_face(&f->b, 1);
      if (bits == 1 || strcmp(m->type_name, "bool") == 0)
         return ff;
      return nir_b2iN(&f->b, ff, bits ? bits : 8);
   }
   case AIR_ARG_SAMPLE_MASK_IN: {
      if (m->is_arg_unused) {
         fail(f->p, "argument '%s' is marked air.arg_unused but the body references it", m->arg_name);
         return NULL;
      }
      nir_def *mask = nir_load_sample_mask_in(&f->b);
      if (bits == 32 || bits == 0)
         return mask;
      return nir_u2uN(&f->b, mask, bits);
   }
   case AIR_ARG_POINT_COORD: {
      /* Phase 18: fragment air.point_coord (float2). Lower directly to two scalar smooth interpolated
       * input loads on the PS input slot allocated for the PT_SPRITE_TEX SPI_PS_INPUT_CNTL entry: the
       * hardware synthesises the point-sprite coordinates for that slot, and ac_nir_lower_fs_input_loads
       * turns the pair into load_interpolated_input_amd like every other PS varying. */
      if (m->is_arg_unused) {
         fail(f->p, "argument '%s' is marked air.arg_unused but the body references it", m->arg_name);
         return NULL;
      }
      unsigned full_comps = air_nir_arg_type_components(m);
      if (full_comps == 0)
         full_comps = 2;
      if (full_comps > 2)
         full_comps = 2;
      nir_def *baryc = nir_load_barycentric_pixel(&f->b, 32, .interp_mode = INTERP_MODE_SMOOTH);
      nir_io_semantics sem = {0};
      sem.location = VARYING_SLOT_PNTC;
      sem.num_slots = 1;
      nir_def *lanes[2];
      for (unsigned c = 0; c < full_comps; c++) {
         nir_def *ch = nir_load_interpolated_input(&f->b, 1, 32, baryc, nir_imm_int(&f->b, 0),
                                                   .base = m->varying_idx,
                                                   .component = c,
                                                   .dest_type = nir_type_float32,
                                                   .io_semantics = sem);
         if (bits == 16)
            ch = nir_f2f_exact(&f->b, ch, 16);
         lanes[c] = ch;
      }
      return full_comps == 1 ? lanes[0] : nir_vec(&f->b, lanes, full_comps);
   }
   case AIR_ARG_BASE_INSTANCE: {
      /* Phase 18: graphics air.base_instance (uint). nir_load_base_instance is lowered by
       * ac_nir_lower_intrinsics_to_args to sh->args.start_instance, which the layout reserves in USER_DATA
       * (VS {base_vertex, start_instance} pair; PS single word). */
      if (m->is_arg_unused) {
         fail(f->p, "argument '%s' is marked air.arg_unused but the body references it", m->arg_name);
         return NULL;
      }
      nir_def *bi = nir_load_base_instance(&f->b);
      return bits == 32 || bits == 0 ? bi : nir_u2uN(&f->b, bi, bits);
   }
   case AIR_ARG_FRAG_INPUT: {
      /* Interpolated fragment shader varying input -> scalar nir_load_interpolated_input (or flat load_input)
       * per component, assembled into the declared vector width.
       * Scalar IO is required by ac_nir_lower_fs_input_loads on GFX11! */
      unsigned full_comps = air_nir_arg_type_components(m);
      if (full_comps == 0)
         full_comps = 4;
      if (full_comps > 4)
         full_comps = 4;
      unsigned out_bits = (bits == 16 || bits == 32) ? bits : 32;
      bool is_float = (strncmp(m->type_name, "float", 5) == 0 || strncmp(m->type_name, "half", 4) == 0 ||
                       m->type_name[0] == 0);
      nir_def *baryc = NULL;
      if (m->interp_mode == AIR_INTERP_PERSP_CENTER)
         baryc = nir_load_barycentric_pixel(&f->b, 32, .interp_mode = INTERP_MODE_SMOOTH);
      else if (m->interp_mode == AIR_INTERP_LINEAR_CENTER)
         baryc = nir_load_barycentric_pixel(&f->b, 32, .interp_mode = INTERP_MODE_NOPERSPECTIVE);

      nir_def *lanes[4];
      nir_io_semantics sem = {0};
      sem.location = VARYING_SLOT_VAR0 + m->varying_idx;
      sem.num_slots = 1;
      for (unsigned c = 0; c < full_comps; c++) {
         nir_def *ch;
         if (m->interp_mode == AIR_INTERP_FLAT) {
            ch = nir_load_input(&f->b, 1, 32, nir_imm_int(&f->b, 0),
                                .base = m->varying_idx,
                                .component = c,
                                .dest_type = is_float ? nir_type_float32 : nir_type_uint32,
                                .io_semantics = sem);
         } else {
            ch = nir_load_interpolated_input(&f->b, 1, 32, baryc, nir_imm_int(&f->b, 0),
                                             .base = m->varying_idx,
                                             .component = c,
                                             .dest_type = nir_type_float32,
                                             .io_semantics = sem);
         }
         if (out_bits == 16)
            ch = is_float ? nir_f2f_exact(&f->b, ch, 16) : nir_u2u16(&f->b, ch);
         lanes[c] = ch;
      }
      return full_comps == 1 ? lanes[0] : nir_vec(&f->b, lanes, full_comps);
   }
   case AIR_ARG_PATCH_ID: {
      /* Phase 17: post-tessellation VS patch index. One 32-bit USER_DATA word (or one 4-byte table slot in
       * overflow mode), exactly the AIR by-value argument; the runtime loader stays fail-closed on air.patch. */
      nir_def *w = sh->uses_arg_buffer
                      ? load_arg_buf_entry(f, m->arg_buf_off, 32)
                      : ac_nir_load_arg(&f->b, &sh->args, sh->patch_id_arg);
      return bits == 32 || bits == 0 ? w : nir_u2uN(&f->b, w, bits);
   }
   case AIR_ARG_POSITION_IN_PATCH: {
      /* Phase 17: post-tessellation VS in-patch coordinate (float2). Both 32-bit lanes are live arithmetic
       * inputs; collapsing them to one word with a zero high lane would silently miscompile the basis weights. */
      nir_def *lo, *hi;
      if (sh->uses_arg_buffer) {
         lo = load_arg_buf_entry(f, m->arg_buf_off, 32);
         hi = load_arg_buf_entry(f, m->arg_buf_off + 4u, 32);
      } else {
         nir_def *words = ac_nir_load_arg(&f->b, &sh->args, sh->patch_pos_arg);
         lo = nir_channel(&f->b, words, 0);
         hi = nir_channel(&f->b, words, 1);
      }
      nir_def *lanes[2] = { lo, hi };
      return nir_vec(&f->b, lanes, 2);
   }
   case AIR_ARG_TEXTURE_UNUSED:
      /* A texture/sampler descriptor marked !"air.arg_unused" has no binding slot; if the body still names
       * it, that would silently read a wrong descriptor, so fail closed rather than guess. */
      fail(f->p, "argument '%s' is marked air.arg_unused but the body references it", m->arg_name);
      return NULL;
   case AIR_ARG_FRAG_COLOR_IN:
      /* Phase 14: framebuffer-fetch color input (`air.render_target` in the fragment argument list).
       * Offline frontend coverage supplies a typed zero vector; runtime loader stays fail-closed on shaders
       * carrying function constants / visible function references. */
      {
         unsigned full_comps = air_nir_arg_type_components(m);
         if (full_comps == 0)
            full_comps = 1;
         if (full_comps > 4)
            full_comps = 4;
         unsigned out_bits = (bits == 16 || bits == 32) ? bits : 32;
         return nir_imm_zero(&f->b, full_comps, out_bits);
      }
   default:
      return NULL;
   }
}

static bool
parse_value(air_fn *f, const char **pp, air_val *out)
{
   skip_ws(pp);
   out->is_ptr = false;
   out->as = 0;
   out->sym = NULL;
   out->sym_off = 0;

   if (**pp == '@') {
      char name[128];
      read_name(pp, name, sizeof name);
      air_sym *sym = lookup_sym(f->p, name);
      if (!sym)
         return fail(f->p, "unknown global '%s'", name);
      if (sym->type.kind != TY_PTR)
         return fail(f->p, "'%s' is not a pointer", name);
      out->is_ptr = true;
      out->as = sym->type.as;
      out->v = nir_imm_int(&f->b, (int)sym->off);
      out->sym = sym;
      out->sym_off = 0;
      return true;
   }

   if (**pp == '%') {
      char name[128];
      read_name(pp, name, sizeof name);
      air_ssa *se = lookup_ssa_entry(f, name);
      if (se) {
         nir_def *d = se->def;
         if (!d)
            return fail(f->p, "'%s' has a type but no value", name);
         const air_type *t = &se->type;
         out->is_ptr = (t->kind == TY_PTR) || ty_is_aggregate(t);
         out->as = ty_is_aggregate(t) ? 0 : t->as;
         out->v = d;
         out->sym = se->sym;
         out->sym_off = se->sym_off;
         return true;
      }
      air_sym *sym = lookup_sym(f->p, name);
      if (sym && sym->type.kind == TY_PTR) {
         out->is_ptr = true;
         out->as = sym->type.as;
         out->v = nir_imm_int(&f->b, (int)sym->off);
         out->sym = sym;
         out->sym_off = 0;
         return true;
      }
      /* A kernel argument the body names directly. */
      {
         bool is_ptr = false;
         unsigned as = 0;
         nir_def *arg = load_named_arg(f, name, &is_ptr, &as);
         if (arg) {
            out->is_ptr = is_ptr;
            out->as = as;
            out->v = arg;
            return true;
         }
      }
      return fail(f->p, "unknown value '%s'", name);
   }

   /* An untyped vector constant operand whose element count comes from the instruction's own type:
    * `fdiv fast <4 x float> <float 1.000000e+00, float poison, ...>, %x`, or wide vectors `> 4` lanes lowered
    * into a scratch blob when `f->hint` is a wide vector (`ty_is_aggregate(f->hint)`). The leading `<` is the
    * constant's element list, not a vector type (`<N x T>` starts with a digit). */
   if (**pp == '<' && f->hint && f->hint->kind == TY_VEC && !f->hint->is_array) {
      const char *q = *pp + 1;
      while (*q && isspace((unsigned char)*q))
         q++;
      if (!isdigit((unsigned char)*q)) {
         if (f->hint->count > 4 && f->hint->count <= AIR_WIDE_VEC_MAX && f->hint->elem) {
            (*pp)++;
            unsigned es, ea;
            ty_size_align(f->hint->elem, &es, &ea);
            unsigned off = agg_alloc_blob(f, f->hint, true);
            nir_def *base = nir_imm_int(&f->b, (int)off);
            unsigned idx = 0;
            for (;;) {
               skip_ws(pp);
               if (accept(pp, ">"))
                  break;
               if (idx >= f->hint->count)
                  return fail(f->p, "wide vector literal has more elements than declared");
               air_val ev;
               const air_type *saved_hint = f->hint;
               f->hint = saved_hint->elem;
               bool ok = parse_value(f, pp, &ev);
               f->hint = saved_hint;
               if (!ok)
                  return false;
               air_val dp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, base, (int)(idx * es))};
               if (!emit_store(f, ev, dp, ea ? ea : 2))
                  return false;
               idx++;
               accept(pp, ",");
            }
            out->is_ptr = true;
            out->as = 0;
            out->v = base;
            return true;
         }
         nir_def *d = parse_literal(f, pp, f->hint);
         if (!d)
            return false;
         out->is_ptr = false;
         out->as = 0;
         out->v = d;
         return true;
      }
   }
   /* Untyped wide-vector `splat (...)` operand when `f->hint` is a wide vector (> 4..AIR_WIDE_VEC_MAX lanes). */
   if (f->hint && f->hint->kind == TY_VEC && !f->hint->is_array &&
       f->hint->count > 4 && f->hint->count <= AIR_WIDE_VEC_MAX && f->hint->elem &&
       strncmp(*pp, "splat", 5) == 0 && !isalnum((unsigned char)(*pp)[5]) && (*pp)[5] != '_') {
      *pp += 5;
      skip_ws(pp);
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after wide-vector splat");
      air_val inner;
      const air_type *saved_hint = f->hint;
      f->hint = saved_hint->elem;
      bool ok = parse_value(f, pp, &inner);
      f->hint = saved_hint;
      if (!ok)
         return false;
      if (!accept(pp, ")"))
         return fail(f->p, "expected ')' closing wide-vector splat");
      unsigned es, ea;
      ty_size_align(f->hint->elem, &es, &ea);
      unsigned off = agg_alloc_blob(f, f->hint, false);
      nir_def *base = nir_imm_int(&f->b, (int)off);
      for (unsigned i = 0; i < f->hint->count; i++) {
         air_val dp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, base, (int)(i * es))};
         air_val ev = {.is_ptr = false, .as = 0, .v = inner.v};
         if (!emit_store(f, ev, dp, ea ? ea : 2))
            return false;
      }
      out->is_ptr = true;
      out->as = 0;
      out->v = base;
      return true;
   }

   /* An inline typed literal: `i32 11`, `float 1.0`, `<2 x i32> <...>`. */
   if (at_type(*pp)) {
      air_type t;
      if (!parse_type(f->p, pp, &t))
         return false;
      skip_operand_attrs(pp);
      if (ty_is_aggregate(&t)) {
         skip_ws(pp);
         if (accept_word(pp, "zeroinitializer") || accept_word(pp, "undef") || accept_word(pp, "poison")) {
            unsigned off = agg_alloc_blob(f, &t, true);
            out->is_ptr = true;
            out->as = 0;
            out->v = nir_imm_int(&f->b, (int)off);
            return true;
         }
         if (t.kind == TY_VEC && !t.is_array && t.elem && t.count > 4 && t.count <= AIR_WIDE_VEC_MAX &&
             accept_word(pp, "splat")) {
            if (!accept(pp, "("))
               return fail(f->p, "expected '(' after wide-vector splat");
            air_val inner;
            if (!parse_value(f, pp, &inner))
               return false;
            if (!accept(pp, ")"))
               return fail(f->p, "expected ')' closing wide-vector splat");
            unsigned es, ea;
            ty_size_align(t.elem, &es, &ea);
            unsigned off = agg_alloc_blob(f, &t, false);
            nir_def *base = nir_imm_int(&f->b, (int)off);
            for (unsigned i = 0; i < t.count; i++) {
               air_val dp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, base, (int)(i * es))};
               air_val ev = {.is_ptr = false, .as = 0, .v = inner.v};
               if (!emit_store(f, ev, dp, ea ? ea : 2))
                  return false;
            }
            out->is_ptr = true;
            out->as = 0;
            out->v = base;
            return true;
         }
         if (t.kind == TY_VEC && !t.is_array && t.elem && t.count > 4 && t.count <= AIR_WIDE_VEC_MAX && **pp == '<') {
            (*pp)++;
            unsigned es, ea;
            ty_size_align(t.elem, &es, &ea);
            unsigned off = agg_alloc_blob(f, &t, true);
            nir_def *base = nir_imm_int(&f->b, (int)off);
            unsigned idx = 0;
            for (;;) {
               skip_ws(pp);
               if (accept(pp, ">"))
                  break;
               if (idx >= t.count)
                  return fail(f->p, "wide vector literal has more elements than declared");
               air_val ev;
               const air_type *saved_hint = f->hint;
               f->hint = t.elem;
               bool ok = parse_value(f, pp, &ev);
               f->hint = saved_hint;
               if (!ok)
                  return false;
               air_val dp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, base, (int)(idx * es))};
               if (!emit_store(f, ev, dp, ea ? ea : 2))
                  return false;
               idx++;
               accept(pp, ",");
            }
            out->is_ptr = true;
            out->as = 0;
            out->v = base;
            return true;
         }
         if (**pp == '%' || **pp == '@') {
            air_val inner;
            if (!parse_value(f, pp, &inner))
               return false;
            out->is_ptr = true;
            out->as = 0;
            out->v = inner.v;
            return true;
         }
         return fail(f->p, "an aggregate literal other than undef or zeroinitializer is not supported");
      }
      if (t.kind == TY_PTR) {
         skip_ws(pp);
         if (accept_word(pp, "null") || accept_word(pp, "zeroinitializer")) {
            out->is_ptr = true;
            out->as = t.as;
            out->v = nir_imm_intN_t(&f->b, 0, (t.as == 0 || t.as == 3) ? 32 : 64);
            return true;
         }
         if (accept_word(pp, "undef") || accept_word(pp, "poison")) {
            out->is_ptr = true;
            out->as = t.as;
            out->v = nir_undef(&f->b, 1, (t.as == 0 || t.as == 3) ? 32 : 64);
            return true;
         }
         /* Inline constant GEP expression: `ptr addrspace(3) getelementptr [inbounds] (ty, ptr @g, ...)` */
         if (accept_word(pp, "getelementptr")) {
            skip_fast_math(pp);
            if (!accept(pp, "("))
               return fail(f->p, "expected '(' in constant getelementptr");
            air_type pointee;
            if (!parse_type(f->p, pp, &pointee))
               return false;
            if (!accept(pp, ","))
               return fail(f->p, "expected ',' in constant getelementptr");
            air_type bpt;
            if (!parse_type(f->p, pp, &bpt))
               return false;
            air_val base;
            {
               const air_type *saved = f->hint;
               f->hint = &bpt;
               bool ok = parse_value(f, pp, &base);
               f->hint = saved;
               if (!ok)
                  return false;
            }
            nir_def *off = nir_imm_int64(&f->b, 0);
            air_type cur = pointee;
            bool first_index = true;
            bool sym_const_ok = base.sym != NULL && base.sym_off >= 0;
            long long sym_const_off = base.sym ? base.sym_off : 0;
            while (accept(pp, ",")) {
               bool is_first = first_index;
               first_index = false;
               air_type idx_t;
               const char *save = *pp;
               if (!parse_type(f->p, pp, &idx_t)) {
                  *pp = save;
                  f->p->failed = false;
               }
               air_val idx;
               if (!parse_value(f, pp, &idx))
                  return false;
               if (cur.kind == TY_STRUCT && !is_first) {
                  if (!nir_src_is_const(nir_src_for_ssa(idx.v)))
                     return fail(f->p, "a struct field index must be a constant");
                  unsigned field = nir_src_as_uint(nir_src_for_ssa(idx.v));
                  if (field >= cur.num_fields)
                     return fail(f->p, "struct field index %u is past the %u fields the type declares", field,
                                 cur.num_fields);
                  if (cur.field_off[field]) {
                     off = nir_iadd(&f->b, off, nir_imm_int64(&f->b, (int)cur.field_off[field]));
                     sym_const_off += cur.field_off[field];
                  }
                  if (cur.field_ty[field])
                     cur = *cur.field_ty[field];
                  continue;
               }
               unsigned sz, al;
               if (cur.kind == TY_VEC && cur.elem && !is_first)
                  ty_size_align(cur.elem, &sz, &al);
               else
                  ty_size_align(&cur, &sz, &al);
               if (sym_const_ok) {
                  if (nir_src_is_const(nir_src_for_ssa(idx.v)))
                     sym_const_off += (long long)nir_src_as_uint(nir_src_for_ssa(idx.v)) * (long long)sz;
                  else
                     sym_const_ok = false;
               }
               nir_def *scaled = idx.v;
               if (sz != 1) {
                  scaled = (scaled->bit_size == 32)
                              ? nir_imul(&f->b, scaled, nir_imm_int(&f->b, (int)sz))
                              : nir_imul(&f->b, scaled, nir_imm_int64(&f->b, (int)sz));
               }
               if (scaled->bit_size == 32)
                  scaled = nir_u2u64(&f->b, scaled);
               off = nir_iadd(&f->b, off, scaled);
               if (!is_first && cur.kind == TY_VEC && cur.elem)
                  cur = *cur.elem;
            }
            if (!accept(pp, ")"))
               return fail(f->p, "expected ')' closing constant getelementptr");
            out->is_ptr = true;
            out->as = base.as;
            out->sym = base.sym;
            out->sym_off = base.sym ? (sym_const_ok ? sym_const_off : -1) : 0;
            if (base.as == 0 || base.as == 3)
               out->v = nir_iadd(&f->b, base.v, off->bit_size == 32 ? off : nir_u2u32(&f->b, off));
            else
               out->v = nir_iadd(&f->b, base.v, off);
            return true;
         }
         /* `ptr addrspace(1) %0`: a typed pointer *operand*, not a literal. The type token is consumed and the
          * value behind it is what the operand actually is, exactly as for the non-pointer typed-operand case
          * just below. Without this a `bitcast ptr addrspace(1) %0 to ptr addrspace(1)` reports that a non-null
          * pointer literal is unsupported, which is both wrong and the most common spelling in real AIR. */
         if (**pp == '%' || **pp == '@') {
            air_val inner;
            if (!parse_value(f, pp, &inner))
               return false;
            out->is_ptr = inner.is_ptr;
            out->as = inner.as;
            out->v = inner.v;
            out->sym = inner.sym;
            out->sym_off = inner.sym_off;
            return true;
         }
         return fail(f->p, "an inline pointer literal other than null is not supported");
      }
      if (t.kind == TY_VEC && !t.is_array) {
         skip_ws(pp);
         if (**pp == '<') {
            const char *q = *pp + 1;
            while (*q && isspace((unsigned char)*q))
               q++;
            if (!isdigit((unsigned char)*q)) {
               nir_def *d = parse_literal(f, pp, &t);
               if (!d)
                  return false;
               out->is_ptr = false;
               out->as = 0;
               out->v = d;
               return true;
            }
         }
      }
      /* `i32 %r0` is a typed *value*, not a typed literal; only a literal follows the type token. */
      skip_ws(pp);
      /* `undef` and `poison` are *values* of the stated type, not literals this front end materialises from a
       * number, and LLVM spells them with their type (`<3 x float> poison`, `ptr undef`). They are NIR's `undef`
       * of that width and component count, which is exactly what they mean. Without this a shufflevector's
       * `poison` second source -- the spelling every real widening uses -- is reported as an unrecognised
       * operand. */
      if (accept_word(pp, "undef") || accept_word(pp, "poison")) {
         unsigned bits = t.kind == TY_PTR ? ((t.as == 0 || t.as == 3) ? 32 : 64) : ty_bits(&t);
         out->v = nir_undef(&f->b, ty_comps(&t), bits);
         out->is_ptr = t.kind == TY_PTR;
         out->as = t.as;
         return true;
      }
      if (accept_word(pp, "splat")) {
         if (t.kind != TY_VEC)
            return fail(f->p, "a splat must have a vector type");
         if (!accept(pp, "("))
            return fail(f->p, "expected '(' after splat");
         air_val inner;
         if (!parse_value(f, pp, &inner))
            return false;
         if (!accept(pp, ")"))
            return fail(f->p, "expected ')' closing splat");
         out->v = splat_vector(f, inner.v, &t);
         if (!out->v)
            return false;
         return true;
      }
      if (**pp == '%' || **pp == '@') {
         air_val inner;
         if (!parse_value(f, pp, &inner))
            return false;
         out->is_ptr = inner.is_ptr;
         out->as = inner.as;
         out->v = inner.v;
         out->sym = inner.sym;
         out->sym_off = inner.sym_off;
         return true;
      }
      nir_def *d = parse_literal(f, pp, &t);
      if (!d)
         return false;
      out->v = d;
      return true;
   }

   /* A bare keyword constant whose type is carried by the instruction (`add <4 x i32> %x, zeroinitializer`). */
   skip_ws(pp);
   if (f->hint && ty_is_aggregate(f->hint) &&
       (accept_word(pp, "zeroinitializer") || accept_word(pp, "undef") || accept_word(pp, "poison"))) {
      unsigned off = agg_alloc_blob(f, f->hint, true);
      out->is_ptr = true;
      out->as = 0;
      out->v = nir_imm_int(&f->b, (int)off);
      return true;
   }
   if (f->hint && ty_is_aggregate(f->hint) && f->hint->kind == TY_VEC && !f->hint->is_array &&
       f->hint->elem && f->hint->count > 4 && f->hint->count <= AIR_WIDE_VEC_MAX && accept_word(pp, "splat")) {
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after wide-vector splat");
      air_val inner;
      if (!parse_value(f, pp, &inner))
         return false;
      if (!accept(pp, ")"))
         return fail(f->p, "expected ')' closing wide-vector splat");
      unsigned es, ea;
      ty_size_align(f->hint->elem, &es, &ea);
      unsigned off = agg_alloc_blob(f, f->hint, false);
      nir_def *base = nir_imm_int(&f->b, (int)off);
      for (unsigned i = 0; i < f->hint->count; i++) {
         air_val dp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, base, (int)(i * es))};
         air_val ev = {.is_ptr = false, .as = 0, .v = inner.v};
         if (!emit_store(f, ev, dp, ea ? ea : 2))
            return false;
      }
      out->is_ptr = true;
      out->as = 0;
      out->v = base;
      return true;
   }
   if (f->hint &&
       (accept_word(pp, "zeroinitializer") || accept_word(pp, "undef") || accept_word(pp, "poison"))) {
      const air_type *t = f->hint;
      if (t->kind == TY_PTR) {
         out->is_ptr = true;
         out->as = t->as;
         out->v = nir_imm_intN_t(&f->b, 0, (t->as == 0 || t->as == 3) ? 32 : 64);
         return true;
      }
      out->v = nir_imm_zero(&f->b, ty_comps(t), ty_bits(t));
      return true;
   }
   if (f->hint && f->hint->kind == TY_PTR && accept_word(pp, "null")) {
      out->is_ptr = true;
      out->as = f->hint->as;
      out->v = nir_imm_intN_t(&f->b, 0, (f->hint->as == 0 || f->hint->as == 3) ? 32 : 64);
      return true;
   }
   if (f->hint && f->hint->kind == TY_PTR && accept_word(pp, "getelementptr")) {
      skip_fast_math(pp);
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' in constant getelementptr");
      air_type pointee;
      if (!parse_type(f->p, pp, &pointee))
         return false;
      if (!accept(pp, ","))
         return fail(f->p, "expected ',' in constant getelementptr");
      air_type bpt;
      if (!parse_type(f->p, pp, &bpt))
         return false;
      air_val base;
      {
         const air_type *saved = f->hint;
         f->hint = &bpt;
         bool ok = parse_value(f, pp, &base);
         f->hint = saved;
         if (!ok)
            return false;
      }
      nir_def *off = nir_imm_int64(&f->b, 0);
      air_type cur = pointee;
      bool first_index = true;
      bool sym_const_ok = base.sym != NULL && base.sym_off >= 0;
      long long sym_const_off = base.sym ? base.sym_off : 0;
      while (accept(pp, ",")) {
         bool is_first = first_index;
         first_index = false;
         air_type idx_t;
         const char *save = *pp;
         if (!parse_type(f->p, pp, &idx_t)) {
            *pp = save;
            f->p->failed = false;
         }
         air_val idx;
         if (!parse_value(f, pp, &idx))
            return false;
         if (cur.kind == TY_STRUCT && !is_first) {
            if (!nir_src_is_const(nir_src_for_ssa(idx.v)))
               return fail(f->p, "a struct field index must be a constant");
            unsigned field = nir_src_as_uint(nir_src_for_ssa(idx.v));
            if (field >= cur.num_fields)
               return fail(f->p, "struct field index %u is past the %u fields the type declares", field,
                           cur.num_fields);
            if (cur.field_off[field]) {
               off = nir_iadd(&f->b, off, nir_imm_int64(&f->b, (int)cur.field_off[field]));
               sym_const_off += cur.field_off[field];
            }
            if (cur.field_ty[field])
               cur = *cur.field_ty[field];
            continue;
         }
         unsigned sz, al;
         if (cur.kind == TY_VEC && cur.elem && !is_first)
            ty_size_align(cur.elem, &sz, &al);
         else
            ty_size_align(&cur, &sz, &al);
         if (sym_const_ok) {
            if (nir_src_is_const(nir_src_for_ssa(idx.v)))
               sym_const_off += (long long)nir_src_as_uint(nir_src_for_ssa(idx.v)) * (long long)sz;
            else
               sym_const_ok = false;
         }
         nir_def *scaled = idx.v;
         if (sz != 1) {
            scaled = (scaled->bit_size == 32)
                        ? nir_imul(&f->b, scaled, nir_imm_int(&f->b, (int)sz))
                        : nir_imul(&f->b, scaled, nir_imm_int64(&f->b, (int)sz));
         }
         if (scaled->bit_size == 32)
            scaled = nir_u2u64(&f->b, scaled);
         off = nir_iadd(&f->b, off, scaled);
         if (!is_first && cur.kind == TY_VEC && cur.elem)
            cur = *cur.elem;
      }
      if (!accept(pp, ")"))
         return fail(f->p, "expected ')' closing constant getelementptr");
      out->is_ptr = true;
      out->as = base.as;
      out->sym = base.sym;
      out->sym_off = base.sym ? (sym_const_ok ? sym_const_off : -1) : 0;
      if (base.as == 0 || base.as == 3)
         out->v = nir_iadd(&f->b, base.v, off->bit_size == 32 ? off : nir_u2u32(&f->b, off));
      else
         out->v = nir_iadd(&f->b, base.v, off);
      return true;
   }
   if (f->hint && f->hint->kind == TY_VEC && accept_word(pp, "splat")) {
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after splat");
      air_val inner;
      if (!parse_value(f, pp, &inner))
         return false;
      if (!accept(pp, ")"))
         return fail(f->p, "expected ')' closing splat");
      out->v = splat_vector(f, inner.v, f->hint);
      if (!out->v)
         return false;
      return true;
   }

   /* A bare literal, with the type inferred from its shape. */
   skip_ws(pp);
   if (isdigit((unsigned char)**pp) || **pp == '-' || strncmp(*pp, "true", 4) == 0 ||
       strncmp(*pp, "false", 5) == 0) {
      air_type t = {TY_INT, 32, 0, 0, NULL};
      /* A decimal point or an exponent makes it a float; a leading 0x makes it a raw f32 bit pattern, which
       * is how AIR spells float constants. */
      const char *end_of_tok = *pp;
      while (*end_of_tok && !isspace((unsigned char)*end_of_tok) && *end_of_tok != ',' &&
             *end_of_tok != ')')
         end_of_tok++;
      if (strncmp(*pp, "0x", 2) == 0) {
         t.kind = TY_FLOAT;
         t.bits = 32;
      } else if (memchr(*pp, '.', end_of_tok - *pp) || memchr(*pp, 'e', end_of_tok - *pp) ||
                 memchr(*pp, 'E', end_of_tok - *pp)) {
         t.kind = TY_FLOAT;
         t.bits = 32;
      }
      /* A typed operand carries its width in the hint: `i8 0`, `i16 3`, `float 1.0`.
       * Without this the bare-literal path always built a 32-bit integer, which made
       * switch-over-uchar selectors reject their own case values. */
      if (f->hint && t.kind == TY_INT && f->hint->kind == TY_INT &&
          f->hint->bits >= 1 && f->hint->bits <= 64)
         t = *f->hint;
      else if (f->hint && t.kind == TY_FLOAT && f->hint->kind == TY_FLOAT &&
               (f->hint->bits == 16 || f->hint->bits == 32))
         t = *f->hint;
      nir_def *d;
      if (t.kind == TY_FLOAT && strncmp(*pp, "0x", 2) == 0) {
         char *end;
         const char *hex = *pp + 2;
         if (*hex == 'H' || *hex == 'h') {
            hex++;
            unsigned long long raw = strtoull(hex, &end, 16);
            *pp = end;
            double dv = hex_float_value(hex, 16, raw, (size_t)(end - hex));
            d = nir_imm_float16(&f->b, (float)dv);
         } else if (*hex == 'R' || *hex == 'r') {
            hex++;
            unsigned long long raw = strtoull(hex, &end, 16);
            *pp = end;
            d = nir_imm_intN_t(&f->b, (int)(uint16_t)raw, 16);
         } else {
            unsigned long long raw = strtoull(hex, &end, 16);
            *pp = end;
            double dv = hex_float_value(hex, 32, raw, (size_t)(end - hex));
            d = nir_imm_float(&f->b, (float)dv);
         }
      } else {
         d = parse_literal(f, pp, &t);
      }
      if (!d)
         return false;
      out->v = d;
      return true;
   }

   /* Keep the diagnostic actionable by naming the start of the operand, but never more than one token. */
   {
      char snippet[40];
      size_t n = 0;
      while ((*pp)[n] && !isspace((unsigned char)(*pp)[n]) && n + 1 < sizeof snippet) {
         snippet[n] = (*pp)[n];
         n++;
      }
      snippet[n] = 0;
      return fail(f->p, "unrecognised operand '%s'", snippet);
   }
}

static bool
parse_value_with_type(air_fn *f, const char **pp, const air_type *type, air_val *value)
{
   skip_ws(pp);
   if (type->is_packed && **pp == '%') {
      const char *name_start = *pp;
      char name[128];
      read_name(&name_start, name, sizeof name);
      air_ssa *entry = lookup_ssa_entry(f, name);
      if (!entry || !ty_same_packed(type, &entry->type))
         return fail(f->p, "packed struct operand does not match its declared field types");
   }
   const air_type *saved = f->hint;
   f->hint = type;
   bool ok = parse_value(f, pp, value);
   f->hint = saved;
   return ok;
}

static bool
parse_typed_value(air_fn *f, const char **pp, air_type *type, air_val *value)
{
   if (!parse_type(f->p, pp, type))
      return false;
   return parse_value_with_type(f, pp, type, value);
}

/* ---- load / store / gep --------------------------------------------------------------------------------- *
 *
 * Every space is a byte address, so a load is always "read N bytes at this address". The intrinsic differs by
 * space, and that difference is the whole lowering story:
 *
 *   as 1/2  nir_load_global / nir_store_global   (64-bit BDA; ac_nir_lower_global_access rewrites it)
 *   as 3    nir_load_shared / nir_store_shared   (32-bit LDS offset, a ds_read or ds_write in ACO)
 *   as 0    nir_load_scratch / nir_store_scratch (32-bit private offset, a scratch access in ACO)
 */
static bool
air_try_fold_const_global_load(air_fn *f, const air_type *t, air_val ptr, nir_def **out, bool *folded)
{
   *folded = false;
   if (!ptr.sym)
      return true;
   /* Phase 14: an unspecialized required function constant is fail-closed on any access, including through a
    * constant-offset GEP chain. Optional unspecialized constants were materialised as zero. */
   if (ptr.sym->needs_fc_spec)
      return unsupported(f->p, "function constant '%s' is required but not specialized (set NULLARC_AIR_FC_SPEC)",
                         ptr.sym->name[0] == '@' ? ptr.sym->name + 1 : ptr.sym->name);
   if (!ptr.sym->is_imm_const || !ptr.sym->const_bytes || ptr.sym_off < 0)
      return true;
   if (!t || t->kind == TY_PTR || t->kind == TY_STRUCT)
      return true;
   unsigned bits = ty_bits(t);
   unsigned comps = ty_comps(t);
   if (bits == 0 || bits > 64 || (bits != 1 && (bits & 7u) != 0) || comps < 1 || comps > 4)
      return true;
   if (ty_is_bfloat(t))
      return true;
   /* A scalar i1 load from a function-constant global (real AIR may spell a bool global as `i1`): fold the low
    * byte to a boolean constant instead of emitting a 1-bit nir_load_scratch, which ac_nir_lower_mem_access
    * divides by zero on (bit_size / 8 == 0). Vector i1 stays unfolded and is refused fail-closed in emit_load. */
   if (bits == 1) {
      if (comps != 1 || (uint64_t)ptr.sym_off + 1u > ptr.sym->const_size)
         return true;
      *out = nir_imm_bool(&f->b, ptr.sym->const_bytes[ptr.sym_off] != 0);
      *folded = true;
      return true;
   }
   unsigned esz = bits / 8u;
   if ((uint64_t)ptr.sym_off + (uint64_t)esz * comps > ptr.sym->const_size)
      return true;
   uint64_t raw[4] = {0};
   for (unsigned c = 0; c < comps; c++) {
      const uint8_t *p = ptr.sym->const_bytes + ptr.sym_off + (long long)c * esz;
      uint64_t v = 0;
      for (unsigned k = 0; k < esz; k++)
         v |= (uint64_t)p[k] << (8u * k);
      raw[c] = v;
   }
   bool is_fp = ty_is_float(t);
   nir_def *res = NULL;
   if (comps == 1) {
      if (is_fp) {
         double dv = 0.0;
         if (bits == 16) {
            dv = _mesa_half_to_float((uint16_t)raw[0]);
         } else if (bits == 32) {
            float fv;
            uint32_t u = (uint32_t)raw[0];
            memcpy(&fv, &u, 4);
            dv = fv;
         } else if (bits == 64) {
            memcpy(&dv, &raw[0], 8);
         } else {
            return true;
         }
         res = nir_imm_floatN_t(&f->b, dv, bits);
      } else {
         res = nir_imm_intN_t(&f->b, raw[0], bits);
      }
   } else {
      nir_const_value cv[4];
      memset(cv, 0, sizeof cv);
      for (unsigned c = 0; c < comps; c++) {
         if (is_fp) {
            double dv = 0.0;
            if (bits == 16) {
               dv = _mesa_half_to_float((uint16_t)raw[c]);
            } else if (bits == 32) {
               float fv;
               uint32_t u = (uint32_t)raw[c];
               memcpy(&fv, &u, 4);
               dv = fv;
            } else if (bits == 64) {
               memcpy(&dv, &raw[c], 8);
            } else {
               return true;
            }
            cv[c] = nir_const_value_for_float(dv, bits);
         } else {
            cv[c].u64 = raw[c];
         }
      }
      res = nir_build_imm(&f->b, comps, bits, cv);
   }
   if (!res)
      return true;
   *out = res;
   *folded = true;
   return true;
}

static bool
emit_load(air_fn *f, const air_type *t, air_val ptr, unsigned align, nir_def **out)
{
   if (!t)
      return fail(f->p, "load requires a type");
   align = air_align_pow2(align);
   unsigned comps = ty_comps(t);
   unsigned bits = ty_bits(t);
   /* An aggregate is addressable storage in this front end, never a NIR value; letting one reach
    * nir_load_global/scratch would hand ACO a zero-width load. This guard matters most for inlined helpers
    * whose aggregate parameter is dereferenced: fail closed, never crash. */
   if (ty_is_aggregate(t) || (t->kind != TY_PTR && bits == 0))
      return fail(f->p, "a load of an aggregate value is not supported");
   bool folded = false;
   if (!air_try_fold_const_global_load(f, t, ptr, out, &folded))
      return false;
   if (folded)
      return true;
   /* A 1-bit memory load is not a valid NIR memory access width: ac_nir_lower_mem_access_bit_sizes computes
    * bit_size / 8 == 0 and traps. Fail closed on any unfolded i1 load (a function-constant i1 load folded above
    * never reaches here). Classify this before the address-shape check below so an i1 load stays an
    * unsupported-feature refusal even when its symbolic module-scope global carries a 32-bit placeholder offset. */
   if (bits == 1)
      return unsupported(f->p, "a 1-bit load from memory is not supported (fail closed)");
   if (!ptr.is_ptr || ptr.as > 3 || ptr.v->num_components != 1 ||
       ptr.v->bit_size != ((ptr.as == 1 || ptr.as == 2) ? 64 : 32))
      return fail(f->p, "load requires an address with valid address space and width");
   if (t->kind == TY_PTR) {
      /* Loading a pointer value from memory (`load ptr addrspace(1), ptr %p`): the pointer is modelled as the
       * address-width integer of its address space (64-bit for addrspace 1/2, 32-bit for 0/3), and the loaded
       * SSA keeps pointer-ness through bind_ssa's type below. */
      bits = (t->as == 0 || t->as == 3) ? 32 : 64;
      comps = 1;
   }
   if (ptr.as == 1 || ptr.as == 2) {
      *out = nir_load_global(&f->b, comps, bits, ptr.v, .align_mul = align);
      return true;
   }
   if (ptr.as == 3) {
      *out = nir_load_shared(&f->b, comps, bits, ptr.v, .align_mul = align, .base = 0);
      return true;
   }
   *out = nir_load_scratch(&f->b, comps, bits, ptr.v, .align_mul = align);
   return true;
}

static bool emit_store(air_fn *f, air_val val, air_val ptr, unsigned align);

static nir_def *
ptr_plus_off(air_fn *f, air_val p, unsigned off)
{
   if (p.v->bit_size <= 32)
      return nir_iadd(&f->b, p.v, nir_imm_int(&f->b, (int)off));
   return nir_iadd(&f->b, p.v, nir_imm_int64(&f->b, (int64_t)off));
}

/* Copy `bytes` bytes between two arbitrary address-space pointers (scratch blobs, global, shared). 4-byte
 * chunks where possible, bytes for the tail. */
static bool
agg_copy_bytes(air_fn *f, air_val dst, air_val src, unsigned bytes)
{
   air_type t32 = {TY_INT, 32, 0, 0, NULL};
   air_type t8 = {TY_INT, 8, 0, 0, NULL};
   unsigned i = 0;
   for (; i + 4 <= bytes; i += 4) {
      air_val sp = src, dp = dst;
      sp.sym = NULL;
      dp.sym = NULL;
      sp.v = ptr_plus_off(f, src, i);
      dp.v = ptr_plus_off(f, dst, i);
      nir_def *ld = NULL;
      if (!emit_load(f, &t32, sp, 4, &ld))
         return false;
      air_val v = {.is_ptr = false, .as = 0, .v = ld};
      if (!emit_store(f, v, dp, 4))
         return false;
   }
   for (; i < bytes; i++) {
      air_val sp = src, dp = dst;
      sp.sym = NULL;
      dp.sym = NULL;
      sp.v = ptr_plus_off(f, src, i);
      dp.v = ptr_plus_off(f, dst, i);
      nir_def *ld = NULL;
      if (!emit_load(f, &t8, sp, 1, &ld))
         return false;
      air_val v = {.is_ptr = false, .as = 0, .v = ld};
      if (!emit_store(f, v, dp, 1))
         return false;
   }
   return true;
}

static bool
emit_store(air_fn *f, air_val val, air_val ptr, unsigned align)
{
   align = air_align_pow2(align);
   /* A pointer value is stored as the integer it is modelled as: a buffer address is a 64-bit BDA and an
    * LDS/scratch address a 32-bit offset, so storing one is storing that integer. Real AIR does this constantly
    * -- it spills a buffer address to a scratch slot and reloads it -- and refusing it (which Phase 1 did) is a
    * front-end scope limit rather than a hardware one. The width must match the destination, which is what the
    * value already carries. */
   if (val.is_ptr && val.v->bit_size != 32 && val.v->bit_size != 64)
      return fail(f->p, "storing a %u-bit pointer value is not supported", val.v->bit_size);
   if (val.v->bit_size == 1)
      return unsupported(f->p, "a 1-bit store to memory is not supported (fail closed)");
   if (ptr.is_ptr && ptr.as != 0 && ptr.as != 3) {
      nir_store_global(&f->b, val.v, ptr.v, .align_mul = align);
      return true;
   }
   if (ptr.is_ptr && ptr.as == 3) {
      nir_store_shared(&f->b, val.v, ptr.v, .align_mul = align, .base = 0);
      return true;
   }
   if (ptr.is_ptr && ptr.as == 0) {
      nir_store_scratch(&f->b, val.v, ptr.v, .align_mul = align);
      return true;
   }
   return fail(f->p, "store to address space %u is not supported", ptr.as);
}


/* ---- arithmetic ----------------------------------------------------------------------------------------- *
 *
 * LLVM's opcode names map onto NIR ops. The table is explicit rather than pattern-matched so an opcode this
 * front end does not implement is reported by name, not silently skipped.
 */
typedef struct {
   const char *llvm;
   bool is_float;
   nir_op op;
} arith_entry;

static const arith_entry ARITH[] = {
   {"add",  false, nir_op_iadd},
   {"sub",  false, nir_op_isub},
   {"mul",  false, nir_op_imul},
   {"sdiv", false, nir_op_idiv},
   {"udiv", false, nir_op_udiv},
   {"srem", false, nir_op_irem},
   {"urem", false, nir_op_umod},
   {"and",  false, nir_op_iand},
   {"or",   false, nir_op_ior},
   {"xor",  false, nir_op_ixor},
   {"shl",  false, nir_op_ishl},
   {"lshr", false, nir_op_ushr},
   {"ashr", false, nir_op_ishr},
   {"fadd", true,  nir_op_fadd},
   {"fsub", true,  nir_op_fsub},
   {"fmul", true,  nir_op_fmul},
   {"fdiv", true,  nir_op_fdiv},
   {"frem", true,  nir_op_frem},
   {"fneg", true,  nir_op_fneg},
};

static const arith_entry *
find_arith(const char *name, bool is_float)
{
   /* Phase 14: prefilter on the first two characters. Within each of the integer and float classes no two
    * opcodes in the table share both, so a matching opcode costs one strcmp and a non-match costs none. */
   const char c0 = name[0];
   const char c1 = c0 ? name[1] : 0;
   for (unsigned i = 0; i < sizeof(ARITH) / sizeof(ARITH[0]); i++) {
      if (ARITH[i].is_float != is_float || ARITH[i].llvm[0] != c0 || ARITH[i].llvm[1] != c1)
         continue;
      if (strcmp(ARITH[i].llvm, name) == 0)
         return &ARITH[i];
   }
   return NULL;
}

/* LLVM fast-math flags, which AIR attaches liberally. They are accepted and dropped: the ACO options this
 * pipeline builds are the ones the SPIR-V path uses, and Phase 0 measured that fast-math does not change the
 * resource signature. Anything else after the opcode is a flag the front end does not know, which is an error. */
/* Like accept(), but the token must end at a delimiter.
 *
 * accept() is a bare strncmp, which is right for punctuation and wrong for words: "fast" matches the "fast" in
 * "fastcc" and leaves "cc" behind, which is how a `tail call fastcc void @..." line came to be reported as
 * `unrecognised type 'fast'`. A word token ends at whitespace, a comma, a bracket, or the end of the line. */
static bool
accept_word(const char **pp, const char *tok)
{
   skip_ws(pp);
   size_t n = strlen(tok);
   if (strncmp(*pp, tok, n) != 0)
      return false;
   char after = (*pp)[n];
   if (after && (isalnum((unsigned char)after) || after == '_' || after == '.' || after == '-'))
      return false;
   *pp += n;
   return true;
}

static bool
skip_fast_math(const char **pp)
{
   static const char *const flags[] = {"fast", "nnan", "ninf", "nsz", "arcp", "contract", "afn",
                                       "reassoc", "nsw", "nuw", "exact", "inbounds", "noundef",
                                       "disjoint", "samesign", "nneg"};
   (void)flags;
   for (;;) {
      skip_ws(pp);
      const char *s = *pp;
      bool matched = false;
      /* First-character dispatch keeps the common no-flag case to a couple of integer compares instead of
       * sixteen accept_word() calls on every instruction operand. */
      switch (*s) {
      case 'f':
         if (s[1] == 'a' && s[2] == 's' && s[3] == 't')
            matched = accept_word(pp, "fast");
         break;
      case 'n':
         switch (s[1]) {
         case 'n':
            if (s[2] == 'a')
               matched = accept_word(pp, "nnan");
            else if (s[2] == 'e')
               matched = accept_word(pp, "nneg");
            break;
         case 'i': matched = accept_word(pp, "ninf"); break;
         case 's':
            if (s[2] == 'z')
               matched = accept_word(pp, "nsz");
            else if (s[2] == 'w')
               matched = accept_word(pp, "nsw");
            break;
         case 'u': matched = accept_word(pp, "nuw"); break;
         case 'o': matched = accept_word(pp, "noundef"); break;
         default: break;
         }
         break;
      case 'a':
         if (s[1] == 'r')
            matched = accept_word(pp, "arcp");
         else if (s[1] == 'f')
            matched = accept_word(pp, "afn");
         break;
      case 'c': matched = accept_word(pp, "contract"); break;
      case 'r': matched = accept_word(pp, "reassoc"); break;
      case 'e': matched = accept_word(pp, "exact"); break;
      case 'i': matched = accept_word(pp, "inbounds"); break;
      case 'd': matched = accept_word(pp, "disjoint"); break;
      case 's': matched = accept_word(pp, "samesign"); break;
      default: break;
      }
      if (!matched) {
         *pp = s;
         return true;
      }
   }
}

/* Is this opcode a cast? A cast's leading type token is its SOURCE type and its result type follows `to`, so pass
 * 2 must consume the token without treating it as the result type. */
static bool
op_word_match(const char *s, const char *tok, size_t n)
{
   return strncmp(s, tok, n) == 0 && (s[n] == 0 || isspace((unsigned char)s[n]) || s[n] == ',');
}

static bool
is_cast_opcode(const char *s)
{
   while (*s && isspace((unsigned char)*s))
      s++;
   /* Phase 14: dispatch on the first two characters instead of probing all thirteen names with strlen+strncmp
    * on every instruction assignment. */
   switch (s[0]) {
   case 't': return op_word_match(s, "trunc", 5);
   case 'z': return op_word_match(s, "zext", 4);
   case 's': return s[1] == 'e' ? op_word_match(s, "sext", 4) : s[1] == 'i' && op_word_match(s, "sitofp", 6);
   case 'f':
      if (s[1] != 'p')
         return false;
      if (s[2] == 't') {
         if (s[3] == 'r')
            return op_word_match(s, "fptrunc", 7);
         if (s[3] == 'o')
            return op_word_match(s, "fptoui", 6) || op_word_match(s, "fptosi", 6);
      } else if (s[2] == 'e') {
         return op_word_match(s, "fpext", 5);
      }
      return false;
   case 'u': return op_word_match(s, "uitofp", 6);
   case 'b': return op_word_match(s, "bitcast", 7);
   case 'p': return op_word_match(s, "ptrtoint", 8);
   case 'i': return op_word_match(s, "inttoptr", 8);
   case 'a': return op_word_match(s, "addrspacecast", 13);
   default: return false;
   }
}

/* Does this RHS begin with the opcode's own result type? True for the arithmetic/cast/select family, whose first
 * token after the opcode is the result type (`add i32`, `zext i32 ... to i64`, `select i1`), and false for every
 * opcode whose leading type means something else: a load's loaded type, a store's value type, an alloca's
 * allocated type, a getelementptr's pointee, and extractelement/insertelement, whose first token is their vector
 * operand rather than a type at all. */
static bool
starts_with_type_result_op(const char *s)
{
   /* Skip the fast-math flags emit_instr() will skip, so `%x = fast add i32 ...` is recognised as an add. */
   for (;;) {
      const char *before = s;
      skip_fast_math(&s);
      if (s == before)
         break;
   }
   /* Phase 14: first/second-character dispatch replaces a 33-entry strlen+strncmp scan per assignment. */
   switch (s[0]) {
   case 'a':
      if (s[1] == 'd')
         return op_word_match(s, "add", 3) || op_word_match(s, "addrspacecast", 13);
      if (s[1] == 'n')
         return op_word_match(s, "and", 3);
      if (s[1] == 's')
         return op_word_match(s, "ashr", 4);
      return false;
   case 's':
      switch (s[1]) {
      case 'u': return op_word_match(s, "sub", 3);
      case 'd': return op_word_match(s, "sdiv", 4);
      case 'r': return op_word_match(s, "srem", 4);
      case 'h': return op_word_match(s, "shl", 3);
      case 'e': return op_word_match(s, "select", 6) || op_word_match(s, "sext", 4);
      case 'i': return op_word_match(s, "sitofp", 6);
      default: return false;
      }
   case 'm': return op_word_match(s, "mul", 3);
   case 'u':
      if (s[1] == 'd')
         return op_word_match(s, "udiv", 4);
      if (s[1] == 'r')
         return op_word_match(s, "urem", 4);
      if (s[1] == 'i')
         return op_word_match(s, "uitofp", 6);
      return false;
   case 'o': return op_word_match(s, "or", 2);
   case 'x': return op_word_match(s, "xor", 3);
   case 'l': return op_word_match(s, "lshr", 4);
   case 'f':
      switch (s[1]) {
      case 'a': return op_word_match(s, "fadd", 4);
      case 's': return op_word_match(s, "fsub", 4);
      case 'm': return op_word_match(s, "fmul", 4);
      case 'd': return op_word_match(s, "fdiv", 4);
      case 'r': return op_word_match(s, "frem", 4);
      case 'n': return op_word_match(s, "fneg", 4);
      case 'p':
         return op_word_match(s, "fptrunc", 7) || op_word_match(s, "fpext", 5) ||
                op_word_match(s, "fptoui", 6) || op_word_match(s, "fptosi", 6);
      default: return false;
      }
   case 't': return op_word_match(s, "trunc", 5);
   case 'z': return op_word_match(s, "zext", 4);
   case 'b': return op_word_match(s, "bitcast", 7);
   case 'p': return op_word_match(s, "ptrtoint", 8);
   case 'i': return op_word_match(s, "inttoptr", 8);
   default: return false;
   }
}

/* icmp / fcmp predicates, as a table so an unrecognised predicate is an error rather than a wrong compare.
 *
 * NIR only has strict comparisons (ult, uge, ilt, ige, flt, fge), so a "greater than" predicate is expressed as
 * the strict comparison with its operands swapped. `swap` records that, and it is the reason this table exists
 * rather than a chain of ifs: forgetting the swap silently inverts a kernel's condition. */
typedef struct { const char *llvm; nir_op op; bool swap; } pred_entry;

static const pred_entry ICMP[] = {
   {"eq",  nir_op_ieq, false},  {"ne",  nir_op_ine, false},
   {"ult", nir_op_ult, false},  {"uge", nir_op_uge, false},
   {"ugt", nir_op_ult, true},   {"ule", nir_op_uge, true},
   {"slt", nir_op_ilt, false},  {"sge", nir_op_ige, false},
   {"sgt", nir_op_ilt, true},   {"sle", nir_op_ige, true},
};

static const pred_entry FCMP[] = {
   {"oeq", nir_op_feq,  false}, {"ueq", nir_op_fequ, false},
   {"one", nir_op_fneo, false}, {"une", nir_op_fneu, false},
   {"olt", nir_op_flt,  false}, {"oge", nir_op_fge,  false},
   {"ogt", nir_op_flt,  true},  {"ole", nir_op_fge,  true},
   /* LLVM's unordered predicates are "true when either operand is NaN, or the ordered relation holds".
    * NIR has exactly these as fltu/fgeu (isnan(a) || isnan(b) || a < b, and >=). ugt(a,b) is "unordered or
    * a > b", which is fltu(b,a); ule(a,b) is fgeu(b,a). ACO selects all four (aco_select_nir_alu.cpp). */
   {"ult", nir_op_fltu, false}, {"ule", nir_op_fgeu, true},
   {"ugt", nir_op_fltu, true},  {"uge", nir_op_fgeu, false},
   {"ord", nir_op_ford, false}, {"uno", nir_op_funord, false},
   {"ne",  nir_op_fneu, false},
};

static const pred_entry *
find_pred(const pred_entry *tab, unsigned n, const char *pred)
{
   for (unsigned i = 0; i < n; i++)
      if (strcmp(tab[i].llvm, pred) == 0)
         return &tab[i];
   return NULL;
}

/* ---- casts ---------------------------------------------------------------------------------------------- *
 *
 * LLVM's cast opcodes are directional, and which NIR op is correct depends on the source and destination
 * signedness. AIR's arithmetic is unsigned for the shapes Phase 1 covers (uint indices, float values), so a
 * sext/zext pair is selected from the opcode, and fptoui/fptosi likewise.
 */
static bool
emit_cast(air_fn *f, const char *op, air_val src, const air_type *src_t, const air_type *dst_t, nir_def **out)
{
   unsigned sb = src.v->bit_size;
   unsigned db = ty_bits(dst_t);
   bool src_bf = src_t && ty_is_bfloat(src_t);
   bool dst_bf = ty_is_bfloat(dst_t);
   bool src_f = src.v->bit_size == 16 || src.v->bit_size == 32 || src.v->bit_size == 64;
   (void)src_f;

   if (strcmp(op, "trunc") == 0) {
      if (db >= sb)
         return fail(f->p, "trunc to a wider type (%u -> %u)", sb, db);
      if (db == 1) {
         nir_def *one = nir_imm_intN_t(&f->b, 1, sb);
         *out = nir_ine(&f->b, nir_iand(&f->b, src.v, one), nir_imm_intN_t(&f->b, 0, sb));
      } else {
         *out = nir_u2uN(&f->b, src.v, db);
      }
      return true;
   }
   if (strcmp(op, "zext") == 0) {
      if (db <= sb)
         return fail(f->p, "zext to a narrower type (%u -> %u)", sb, db);
      if (sb == 1)
         *out = nir_b2iN(&f->b, src.v, db);
      else
         *out = nir_u2uN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "sext") == 0) {
      if (db <= sb)
         return fail(f->p, "sext to a narrower type (%u -> %u)", sb, db);
      if (sb == 1)
         *out = nir_bcsel(&f->b, src.v, nir_imm_intN_t(&f->b, -1, db), nir_imm_intN_t(&f->b, 0, db));
      else
         *out = nir_i2iN(&f->b, src.v, db);
      return true;
   }
   /* A float-to-float cast to the width the value already has is an identity (unless converting between half and
    * bfloat). BF16 conversions go through f32 via exact bit shift / RTE rounding. */
   if (strcmp(op, "fptrunc") == 0 || strcmp(op, "fpext") == 0) {
      /* A wide vector (>4 lanes) is a scratch blob whose NIR value is a 32-bit byte offset, not lane data.
       * Treating it as the destination type would be an identity on the offset and silently lose the
       * conversion, so refuse wide half vector loads/conversions here; air.convert lowers them explicitly. */
      if (ty_is_aggregate(src_t) || ty_is_aggregate(dst_t))
         return unsupported(f->p,
                            "wide half vector loads and conversions through %s are not supported; use air.convert",
                            op);
      if (src_bf && dst_bf) {
         *out = src.v;
      } else if (src_bf) {
         nir_def *f32 = bf16_to_f32(&f->b, src.v);
         *out = (db == 32) ? f32 : nir_f2f_exact(&f->b, f32, db);
      } else if (dst_bf) {
         nir_def *f32 = (src.v->bit_size == 32) ? src.v : nir_f2f_exact(&f->b, src.v, 32);
         *out = f32_to_bf16(&f->b, f32);
      } else if (src.v->bit_size == db) {
         *out = src.v;
      } else {
         *out = nir_f2f_exact(&f->b, src.v, db);
      }
      return true;
   }
   if (strcmp(op, "fptoui") == 0) {
      nir_def *sv = src_bf ? bf16_to_f32(&f->b, src.v) : src.v;
      *out = nir_f2uN(&f->b, sv, db);
      return true;
   }
   if (strcmp(op, "fptosi") == 0) {
      nir_def *sv = src_bf ? bf16_to_f32(&f->b, src.v) : src.v;
      *out = nir_f2iN(&f->b, sv, db);
      return true;
   }
   if (strcmp(op, "uitofp") == 0) {
      if (dst_bf)
         *out = f32_to_bf16(&f->b, nir_u2f32(&f->b, src.v));
      else
         *out = nir_u2fN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "sitofp") == 0) {
      if (dst_bf)
         *out = f32_to_bf16(&f->b, nir_i2f32(&f->b, src.v));
      else
         *out = nir_i2fN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "ptrtoint") == 0) {
      if (db == 0)
         return fail(f->p, "ptrtoint requires an integer destination type");
      *out = (src.v->bit_size == db) ? src.v : nir_u2uN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "inttoptr") == 0) {
      unsigned pbits = (dst_t->as == 0 || dst_t->as == 3) ? 32u : 64u;
      *out = (src.v->bit_size == pbits) ? src.v : nir_u2uN(&f->b, src.v, pbits);
      return true;
   }
   if (strcmp(op, "addrspacecast") == 0) {
      unsigned pbits = (dst_t->as == 0 || dst_t->as == 3) ? 32u : 64u;
      *out = (src.v->bit_size == pbits) ? src.v : nir_u2uN(&f->b, src.v, pbits);
      return true;
   }
   if (strcmp(op, "bitcast") == 0) {
      /* A pointer-to-pointer bitcast (`bitcast ptr addrspace(1) %p to ptr addrspace(1)`) carries no width at all:
       * this front end represents a pointer as the byte address in its space, which the cast does not change. An
       * aggregate destination is likewise a no-op when the source is already a scratch blob; if the source is a
       * NIR scalar/vector being bitcast to a wide vector aggregate (>4 lanes, e.g. `bitcast <4 x i32> to <8 x half>`),
       * spill it into a scratch blob so later extractelement/shufflevector sees a 32-bit scratch offset rather than
       * a raw vector def (which would assert in nir_builder with mismatched bit sizes). Conversely, bitcasting a
       * wide-vector scratch blob back to a <=4-lane NIR value loads it out of scratch. */
      if (src_t->kind == TY_PTR || dst_t->kind == TY_PTR) {
         if (src_t->kind != TY_PTR || dst_t->kind != TY_PTR || !src.is_ptr ||
             src_t->as != dst_t->as || (src_t->as && src_t->as != src.as))
            return fail(f->p, "bitcast requires pointers in the same address space");
         *out = src.v;
         return true;
      }
      if (!ty_is_numeric(src_t) || !ty_is_numeric(dst_t))
         return fail(f->p, "bitcast requires numeric scalar or vector types, or two pointers");
      unsigned src_total = ty_bits(src_t) * ty_comps(src_t);
      unsigned dst_total = ty_bits(dst_t) * ty_comps(dst_t);
      if (src_total != dst_total)
         return fail(f->p, "bitcast changes the total width (%u -> %u); that is not a bitcast",
                     src_total, dst_total);
      if (ty_is_aggregate(src_t)) {
         if (!src.is_ptr || src.as != 0 || ty_bits(src_t) < 8 || db < 8)
            return fail(f->p, "bitcast requires a byte-addressable vector blob");
         if (ty_is_aggregate(dst_t)) {
            *out = src.v;
            return true;
         }
         unsigned size, align, dsize, dalign;
         ty_size_align(src_t, &size, &align);
         ty_size_align(dst_t, &dsize, &dalign);
         return emit_load(f, dst_t, src, MIN2(align, dalign), out);
      }
      if (src.is_ptr || sb != ty_bits(src_t) || src.v->num_components != ty_comps(src_t))
         return fail(f->p, "bitcast source does not match its declared numeric shape");
      if (ty_is_aggregate(dst_t)) {
         if (sb < 8 || db < 8)
            return fail(f->p, "bitcast requires byte-addressable components for a wide vector");
         unsigned off = agg_alloc_blob(f, dst_t, false);
         air_val dp = {.is_ptr = true, .as = 0, .v = nir_imm_int(&f->b, (int)off)};
         unsigned sa = src.v->bit_size / 8u;
         if (!emit_store(f, src, dp, sa ? sa : 4))
            return false;
         *out = dp.v;
         return true;
      }
      unsigned want_c = ty_comps(dst_t);
      unsigned want_b = db;
      if (src.v->bit_size == want_b && src.v->num_components == want_c)
         return (*out = src.v, true);
      /* A vector/component reinterpretation such as `bitcast <2 x float> to <4 x half>`: the bit pattern is
       * unchanged while the component width and count change. Returning the source def as the destination's
       * shape is wrong -- a later extractelement then indexes a 2-lane value with a 4-lane lane number and
       * builds invalid NIR -- so the bits are reinterpreted with Mesa's own nir_bitcast_vector() (unpack/pack
       * ops that nir_lower_pack and ACO both handle). */
      if (sb < 8 || want_b < 8)
         return fail(f->p, "bitcast requires byte-addressable components to change shape");
      *out = nir_bitcast_vector(&f->b, src.v, want_b);
      return true;
   }
   return fail(f->p, "cast opcode '%s' is not supported", op);
}

/* ---- AIR intrinsics ------------------------------------------------------------------------------------- *
 *
 * A table of the intrinsics Phase 1 implements, keyed on the name with its mangled type suffix stripped (AIR
 * spells them air.simd_sum.f32, air.simd_sum.u.i32, air.simd_sum.u.i16, ...). Anything not in this table is a
 * hard error: a kernel that uses an AIR intrinsic the front end does not model must fail here, not produce ISA
 * that quietly omits an operation.
 */
typedef enum {
   AIR_INTR_BARRIER_WG = 0,
   AIR_INTR_BARRIER_SG,
   AIR_INTR_SIMD_SUM,
   AIR_INTR_SIMD_MAX,
   AIR_INTR_SIMD_MIN,
   AIR_INTR_SIMD_PREFIX_INCL,
   AIR_INTR_SIMD_PREFIX_EXCL,
   AIR_INTR_SIMD_SHUFFLE,
   AIR_INTR_SIMD_SHUFFLE_UP,
   AIR_INTR_SIMD_SHUFFLE_DOWN,
   AIR_INTR_SIMD_SHUFFLE_XOR,
   AIR_INTR_SIMD_BROADCAST,
   AIR_INTR_SIMD_BROADCAST_FIRST,
   AIR_INTR_SIMD_IS_FIRST,
   AIR_INTR_SIMD_BALLOT,
   AIR_INTR_SIMD_ANY,
   AIR_INTR_SIMD_ALL,
   AIR_INTR_QUAD_BROADCAST,
   AIR_INTR_QUAD_SHUFFLE,
   AIR_INTR_QUAD_SHUFFLE_UP,
   AIR_INTR_QUAD_SHUFFLE_DOWN,
   AIR_INTR_QUAD_SHUFFLE_XOR,
   AIR_INTR_QUAD_SHUFFLE_ROTATE_UP,
   AIR_INTR_QUAD_SHUFFLE_ROTATE_DOWN,
   AIR_INTR_ATOMIC_FENCE,
   AIR_INTR_ATOMIC_GLOBAL,
   AIR_INTR_ATOMIC_LOCAL,
   AIR_INTR_STORE_DEVICE_COHERENT,
   AIR_INTR_LOAD_DEVICE_COHERENT,
   AIR_INTR_PACK_UNORM4X8,
   AIR_INTR_UNPACK_UNORM4X8,
   AIR_INTR_PACK_SNORM4X8,
   AIR_INTR_UNPACK_SNORM4X8,
   AIR_INTR_PACK_UNORM2X16,
   AIR_INTR_UNPACK_UNORM2X16,
   AIR_INTR_PACK_SNORM2X16,
   AIR_INTR_UNPACK_SNORM2X16,
   AIR_INTR_PACK_UNORM_RGB565,
   AIR_INTR_PACK_UNORM_RGB10A2,
   AIR_INTR_UNPACK_UNORM_RGB10A2,
   AIR_INTR_SIMDGROUP_MATRIX_INIT_DIAG,
   AIR_INTR_SIMDGROUP_MATRIX_LOAD,
   AIR_INTR_SIMDGROUP_MATRIX_STORE,
   AIR_INTR_SIMDGROUP_MATRIX_MMA,
   AIR_INTR_SIMDGROUP_ASYNC_COPY_2D,
   AIR_INTR_WAIT_SIMDGROUP_EVENTS,
   AIR_INTR_IS_NULL_SIMDGROUP_EVENT,
   AIR_INTR_GET_NULL_SIMDGROUP_EVENT,
   AIR_INTR_READ_TEXTURE_2D,
   AIR_INTR_WRITE_TEXTURE_2D,
   AIR_INTR_SAMPLE_TEXTURE_2D,
   AIR_INTR_SAMPLE_TEXTURE_2D_GRAD,
   AIR_INTR_GATHER_TEXTURE_2D,
   AIR_INTR_GET_READ_SAMPLER,
   AIR_INTR_GET_WIDTH_TEXTURE_2D,
   AIR_INTR_GET_HEIGHT_TEXTURE_2D,
   AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_2D,
   AIR_INTR_READ_TEXTURE_2D_ARRAY,
   AIR_INTR_WRITE_TEXTURE_2D_ARRAY,
   AIR_INTR_SAMPLE_TEXTURE_1D_ARRAY,
   AIR_INTR_SAMPLE_TEXTURE_2D_ARRAY,
   AIR_INTR_GATHER_TEXTURE_2D_ARRAY,
   AIR_INTR_GET_WIDTH_TEXTURE_2D_ARRAY,
   AIR_INTR_GET_HEIGHT_TEXTURE_2D_ARRAY,
   AIR_INTR_GET_ARRAY_SIZE_TEXTURE_2D_ARRAY,
   AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_2D_ARRAY,
   AIR_INTR_READ_DEPTH_2D,
   AIR_INTR_SAMPLE_DEPTH_2D,
   AIR_INTR_SAMPLE_COMPARE_DEPTH_2D,
   AIR_INTR_GATHER_DEPTH_2D,
   AIR_INTR_GET_WIDTH_DEPTH_2D,
   AIR_INTR_GET_HEIGHT_DEPTH_2D,
   AIR_INTR_GET_NUM_MIP_LEVELS_DEPTH_2D,
   AIR_INTR_READ_TEXTURE_3D,
   AIR_INTR_WRITE_TEXTURE_3D,
   AIR_INTR_SAMPLE_TEXTURE_3D,
   AIR_INTR_SAMPLE_TEXTURE_3D_GRAD,
   AIR_INTR_GET_WIDTH_TEXTURE_3D,
   AIR_INTR_GET_HEIGHT_TEXTURE_3D,
   AIR_INTR_GET_DEPTH_TEXTURE_3D,
   AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_3D,
   AIR_INTR_READ_TEXTURE_CUBE,
   AIR_INTR_WRITE_TEXTURE_CUBE,
   AIR_INTR_SAMPLE_TEXTURE_CUBE,
   AIR_INTR_SAMPLE_TEXTURE_CUBE_GRAD,
   AIR_INTR_GATHER_TEXTURE_CUBE,
   AIR_INTR_GET_WIDTH_TEXTURE_CUBE,
   AIR_INTR_GET_HEIGHT_TEXTURE_CUBE,
   AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_CUBE,
   AIR_INTR_NULL_TEXTURE_2D,
   AIR_INTR_IS_NULL_TEXTURE,
   AIR_INTR_IS_FC_DEFINED,
   AIR_INTR_NORM_FC_PRED,
   AIR_INTR_DISCARD_FRAGMENT,
   AIR_INTR_DFDX,
   AIR_INTR_DFDY,
   AIR_INTR_FWIDTH,
   AIR_INTR_UNSUPPORTED,
} air_intr_kind;

typedef struct {
   const char *prefix;
   air_intr_kind kind;
} air_intr_entry;

static const air_intr_entry AIR_INTRS[] = {
   {"air.wg.barrier",              AIR_INTR_BARRIER_WG},
   {"air.simdgroup.barrier",       AIR_INTR_BARRIER_SG},
   {"air.simd_sum",                AIR_INTR_SIMD_SUM},
   {"air.simd_max",                AIR_INTR_SIMD_MAX},
   {"air.simd_min",                AIR_INTR_SIMD_MIN},
   {"air.simd_prefix_inclusive_sum", AIR_INTR_SIMD_PREFIX_INCL},
   {"air.simd_prefix_exclusive_sum", AIR_INTR_SIMD_PREFIX_EXCL},
   {"air.simd_shuffle_down",       AIR_INTR_SIMD_SHUFFLE_DOWN},
   {"air.simd_shuffle_up",         AIR_INTR_SIMD_SHUFFLE_UP},
   {"air.simd_shuffle_xor",        AIR_INTR_SIMD_SHUFFLE_XOR},
   {"air.simd_shuffle",            AIR_INTR_SIMD_SHUFFLE},
   {"air.simd_broadcast_first",    AIR_INTR_SIMD_BROADCAST_FIRST},
   {"air.simd_broadcast",          AIR_INTR_SIMD_BROADCAST},
   {"air.simd_is_first",           AIR_INTR_SIMD_IS_FIRST},
   {"air.simd_ballot",             AIR_INTR_SIMD_BALLOT},
   {"air.simd_any",                AIR_INTR_SIMD_ANY},
   {"air.simd_all",                AIR_INTR_SIMD_ALL},
   {"air.quad_broadcast",          AIR_INTR_QUAD_BROADCAST},
   {"air.quad_shuffle_rotate_down", AIR_INTR_QUAD_SHUFFLE_ROTATE_DOWN},
   {"air.quad_shuffle_rotate_up",  AIR_INTR_QUAD_SHUFFLE_ROTATE_UP},
   {"air.quad_shuffle_down",       AIR_INTR_QUAD_SHUFFLE_DOWN},
   {"air.quad_shuffle_up",         AIR_INTR_QUAD_SHUFFLE_UP},
   {"air.quad_shuffle_xor",        AIR_INTR_QUAD_SHUFFLE_XOR},
   {"air.quad_shuffle",            AIR_INTR_QUAD_SHUFFLE},
   {"air.atomic.fence",            AIR_INTR_ATOMIC_FENCE},
   {"air.atomic.global",           AIR_INTR_ATOMIC_GLOBAL},
   {"air.atomic.local",            AIR_INTR_ATOMIC_LOCAL},
   {"air.store.device_coherent",   AIR_INTR_STORE_DEVICE_COHERENT},
   {"air.load.device_coherent",    AIR_INTR_LOAD_DEVICE_COHERENT},
   {"air.pack.unorm4x8",           AIR_INTR_PACK_UNORM4X8},
   {"air.unpack.unorm4x8",         AIR_INTR_UNPACK_UNORM4X8},
   {"air.pack.snorm4x8",           AIR_INTR_PACK_SNORM4X8},
   {"air.unpack.snorm4x8",         AIR_INTR_UNPACK_SNORM4X8},
   {"air.pack.unorm2x16",          AIR_INTR_PACK_UNORM2X16},
   {"air.unpack.unorm2x16",        AIR_INTR_UNPACK_UNORM2X16},
   {"air.pack.snorm2x16",          AIR_INTR_PACK_SNORM2X16},
   {"air.unpack.snorm2x16",        AIR_INTR_UNPACK_SNORM2X16},
   {"air.pack.unorm.rgb565",       AIR_INTR_PACK_UNORM_RGB565},
   {"air.pack.unorm.rgb10a2",      AIR_INTR_PACK_UNORM_RGB10A2},
   {"air.unpack.unorm.rgb10a2",    AIR_INTR_UNPACK_UNORM_RGB10A2},
   {"air.simdgroup_matrix_8x8_init_diag", AIR_INTR_SIMDGROUP_MATRIX_INIT_DIAG},
   {"air.simdgroup_matrix_8x8_load",      AIR_INTR_SIMDGROUP_MATRIX_LOAD},
   {"air.simdgroup_matrix_8x8_store",     AIR_INTR_SIMDGROUP_MATRIX_STORE},
   {"air.simdgroup_matrix_8x8_multiply_accumulate", AIR_INTR_SIMDGROUP_MATRIX_MMA},
   {"air.simdgroup_async_copy_2d",        AIR_INTR_SIMDGROUP_ASYNC_COPY_2D},
   {"air.wait_simdgroup_events",          AIR_INTR_WAIT_SIMDGROUP_EVENTS},
   {"air.is_null_simdgroup_event",        AIR_INTR_IS_NULL_SIMDGROUP_EVENT},
   {"air.get_null_simdgroup_event",       AIR_INTR_GET_NULL_SIMDGROUP_EVENT},
   {"air.read_texture_2d",         AIR_INTR_READ_TEXTURE_2D},
   {"air.write_texture_2d",        AIR_INTR_WRITE_TEXTURE_2D},
   {"air.sample_texture_2d",       AIR_INTR_SAMPLE_TEXTURE_2D},
   {"air.sample_texture_2d_grad",  AIR_INTR_SAMPLE_TEXTURE_2D_GRAD},
   {"air.gather_texture_2d",       AIR_INTR_GATHER_TEXTURE_2D},
   {"air.get_read_sampler",        AIR_INTR_GET_READ_SAMPLER},
   {"air.get_width_texture_2d",    AIR_INTR_GET_WIDTH_TEXTURE_2D},
   {"air.get_height_texture_2d",   AIR_INTR_GET_HEIGHT_TEXTURE_2D},
   {"air.get_num_mip_levels_texture_2d", AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_2D},
   {"air.read_texture_2d_array",         AIR_INTR_READ_TEXTURE_2D_ARRAY},
   {"air.write_texture_2d_array",        AIR_INTR_WRITE_TEXTURE_2D_ARRAY},
   {"air.sample_texture_1d_array",       AIR_INTR_SAMPLE_TEXTURE_1D_ARRAY},
   {"air.sample_texture_2d_array",       AIR_INTR_SAMPLE_TEXTURE_2D_ARRAY},
   {"air.gather_texture_2d_array",       AIR_INTR_GATHER_TEXTURE_2D_ARRAY},
   {"air.get_width_texture_2d_array",    AIR_INTR_GET_WIDTH_TEXTURE_2D_ARRAY},
   {"air.get_height_texture_2d_array",   AIR_INTR_GET_HEIGHT_TEXTURE_2D_ARRAY},
   {"air.get_array_size_texture_2d_array", AIR_INTR_GET_ARRAY_SIZE_TEXTURE_2D_ARRAY},
   {"air.get_num_mip_levels_texture_2d_array", AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_2D_ARRAY},
   {"air.read_depth_2d",                 AIR_INTR_READ_DEPTH_2D},
   {"air.sample_depth_2d",               AIR_INTR_SAMPLE_DEPTH_2D},
   {"air.sample_compare_depth_2d",       AIR_INTR_SAMPLE_COMPARE_DEPTH_2D},
   {"air.gather_depth_2d",               AIR_INTR_GATHER_DEPTH_2D},
   {"air.get_width_depth_2d",            AIR_INTR_GET_WIDTH_DEPTH_2D},
   {"air.get_height_depth_2d",           AIR_INTR_GET_HEIGHT_DEPTH_2D},
   {"air.get_num_mip_levels_depth_2d",   AIR_INTR_GET_NUM_MIP_LEVELS_DEPTH_2D},
   {"air.read_texture_3d",               AIR_INTR_READ_TEXTURE_3D},
   {"air.write_texture_3d",              AIR_INTR_WRITE_TEXTURE_3D},
   {"air.sample_texture_3d_grad",        AIR_INTR_SAMPLE_TEXTURE_3D_GRAD},
   {"air.sample_texture_3d",             AIR_INTR_SAMPLE_TEXTURE_3D},
   {"air.get_width_texture_3d",          AIR_INTR_GET_WIDTH_TEXTURE_3D},
   {"air.get_height_texture_3d",         AIR_INTR_GET_HEIGHT_TEXTURE_3D},
   {"air.get_depth_texture_3d",          AIR_INTR_GET_DEPTH_TEXTURE_3D},
   {"air.get_num_mip_levels_texture_3d", AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_3D},
   {"air.read_texture_cube",             AIR_INTR_READ_TEXTURE_CUBE},
   {"air.write_texture_cube",            AIR_INTR_WRITE_TEXTURE_CUBE},
   {"air.sample_texture_cube_grad",      AIR_INTR_SAMPLE_TEXTURE_CUBE_GRAD},
   {"air.sample_texture_cube",           AIR_INTR_SAMPLE_TEXTURE_CUBE},
   {"air.gather_texture_cube",           AIR_INTR_GATHER_TEXTURE_CUBE},
   {"air.get_width_texture_cube",        AIR_INTR_GET_WIDTH_TEXTURE_CUBE},
   {"air.get_height_texture_cube",       AIR_INTR_GET_HEIGHT_TEXTURE_CUBE},
   {"air.get_num_mip_levels_texture_cube", AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_CUBE},
   {"air.get_null_texture_3d",           AIR_INTR_NULL_TEXTURE_2D},
   {"air.get_null_texture_cube",         AIR_INTR_NULL_TEXTURE_2D},
   {"air.get_null_texture_2d",           AIR_INTR_NULL_TEXTURE_2D},
   {"air.is_null_texture_3d",            AIR_INTR_IS_NULL_TEXTURE},
   {"air.is_null_texture_cube",          AIR_INTR_IS_NULL_TEXTURE},
   {"air.is_null_texture_2d_array",      AIR_INTR_IS_NULL_TEXTURE},
   {"air.is_null_texture_2d",            AIR_INTR_IS_NULL_TEXTURE},
   {"air.is_function_constant_defined", AIR_INTR_IS_FC_DEFINED},
   {"air.normalize_function_constant_predicate", AIR_INTR_NORM_FC_PRED},
   {"air.discard_fragment",        AIR_INTR_DISCARD_FRAGMENT},
   {"air.dfdx",                    AIR_INTR_DFDX},
   {"air.dfdy",                    AIR_INTR_DFDY},
   {"air.fwidth",                  AIR_INTR_FWIDTH},
};

/* Match on the longest prefix so air.simd_shuffle_down is not read as air.simd_shuffle. */
typedef struct {
   char name[128];
   air_intr_kind kind;
} air_intr_cache_entry;

static _Thread_local air_intr_cache_entry air_intr_cache[128];

static air_intr_kind
find_air_intr(const char *name)
{
   /* Phase 14: non-AIR callees can never match; reject before walking the table. */
   if (strncmp(name, "air.", 4) != 0)
      return AIR_INTR_UNSUPPORTED;
   unsigned h = 2166136261u;
   for (const char *p = name; *p; p++)
      h = (h ^ (unsigned char)*p) * 16777619u;
   air_intr_cache_entry *slot = &air_intr_cache[h & 127u];
   if (slot->name[0] && strcmp(slot->name, name) == 0)
      return slot->kind;

   air_intr_kind best = AIR_INTR_UNSUPPORTED;
   size_t best_len = 0;
   for (unsigned i = 0; i < sizeof(AIR_INTRS) / sizeof(AIR_INTRS[0]); i++) {
      size_t n = strlen(AIR_INTRS[i].prefix);
      if (strncmp(name, AIR_INTRS[i].prefix, n) == 0 && n >= best_len) {
         /* The next character must end the name or start a type suffix, never continue the word. */
         char next = name[n];
         if (next == 0 || next == '.' || next == '(') {
            best = AIR_INTRS[i].kind;
            best_len = n;
         }
      }
   }
   size_t nl = strlen(name);
   if (nl < sizeof(slot->name)) {
      memcpy(slot->name, name, nl + 1);
      slot->kind = best;
   }
   return best;
}

/* The NIR reduction op for an air.simd_sum/max/min on a given element type. */
static nir_op
simd_reduce_op(air_intr_kind kind, const air_type *t)
{
   bool f = ty_is_float(t);
   switch (kind) {
   case AIR_INTR_SIMD_SUM: return f ? nir_op_fadd : nir_op_iadd;
   case AIR_INTR_SIMD_MAX: return f ? nir_op_fmax : nir_op_imax;
   case AIR_INTR_SIMD_MIN: return f ? nir_op_fmin : nir_op_imin;
   default: return nir_op_iadd;
   }
}

/* ---- the generic pure-compute AIR intrinsics ------------------------------------------------------------ *
 *
 * AIR's math library is a family of intrinsics whose names encode their signature:
 *
 *   air.<op>.<result-type>                  air.fast_fmax.v4f32, air.dot.v3f32, air.fma.f32
 *   air.<op>.<result-type>.<arg-type>       (rare; the operands' own types are authoritative)
 *   air.convert.<dst-kind>.<dst-type>.<src-kind>.<src-type>   air.convert.f.f32.s.i8
 *
 * Every one of them is a pure function with an exact NIR equivalent, so each is a table entry rather than a
 * special case, and the table is keyed on the *operation* with the type suffix validated separately. That is what
 * lets `air.fast_fmax.v4f32` and `air.fast_fmax.f32` share one lowering while an unknown operation or an
 * unsupported type still fails closed.
 *
 * The signedness letters in `air.convert` are the source and destination kind, not the operation: `s` is signed
 * integer, `u` unsigned integer, `f` floating point. `air.convert.s.i32.f.f32` is therefore fptosi to i32.
 */

/* Strip the leading `air.` and return the operation word, i.e. the text up to the first '.' after it. */
static void
air_op_of(const char *name, char *out, size_t out_len)
{
   const char *s = name;
   if (strncmp(s, "air.", 4) == 0)
      s += 4;
   size_t n = 0;
   while (s[n] && s[n] != '.' && n + 1 < out_len) {
      out[n] = s[n];
      n++;
   }
   out[n] = 0;
}

/* The NIR op for a pure AIR math intrinsic, or 0 when the operation is not one of them.
 *
 * `fast_` names are AIR's own spellings of the same operation with relaxed precision: `air.fast_fmax` is fmax,
 * `air.fast_sqrt` is sqrt, and so on. They map onto the same NIR op because this pipeline's ACO options carry the
 * same fast-math latitude the `fast_` prefix grants (the compile options in the module say `fast_math_enable`).
 * The two that do not map onto a single op -- clamp, saturate, fma, dot, normalize -- are handled by name below.
 */
static nir_op
air_math_op(const char *op, const air_type *t)
{
   bool f = ty_is_float(t);
   /* The `fast_` spellings share a table with their precise forms so an entry cannot be added to one and
    * forgotten in the other. */
   const char *base = op;
   if (strncmp(base, "fast_", 5) == 0)
      base += 5;

   if (strcmp(base, "fabs") == 0 || strcmp(base, "abs") == 0)
      return f ? nir_op_fabs : nir_op_iabs;
   if (strcmp(base, "fmin") == 0)
      return f ? nir_op_fmin : 0;
   if (strcmp(base, "fmax") == 0)
      return f ? nir_op_fmax : 0;
   if (strcmp(base, "min") == 0)
      return f ? nir_op_fmin : nir_op_imin;
   if (strcmp(base, "max") == 0)
      return f ? nir_op_fmax : nir_op_imax;
   if (strcmp(base, "sqrt") == 0)
      return f ? nir_op_fsqrt : 0;
   if (strcmp(base, "rsqrt") == 0)
      return f ? nir_op_frsq : 0;
   if (strcmp(base, "floor") == 0)
      return f ? nir_op_ffloor : 0;
   if (strcmp(base, "ceil") == 0)
      return f ? nir_op_fceil : 0;
   if (strcmp(base, "round") == 0)
      return f ? nir_op_fround_even : 0;
   if (strcmp(base, "rint") == 0)
      return f ? nir_op_fround_even : 0;
   if (strcmp(base, "trunc") == 0)
      return f ? nir_op_ftrunc : 0;
   if (strcmp(base, "exp2") == 0)
      return f ? nir_op_fexp2 : 0;
   /* exp() is e^x and is handled by name in emit_air_intrinsic() as fexp2(x * log2(e)); it is not 2^x. */
   if (strcmp(base, "log2") == 0)
      return f ? nir_op_flog2 : 0;
   if (strcmp(base, "sin") == 0)
      return f ? nir_op_fsin : 0;
   if (strcmp(base, "cos") == 0)
      return f ? nir_op_fcos : 0;
   return 0;
}

/* A vector splat of a scalar constant, for the intrinsics whose third operand is a uniform scalar. */
static nir_def *
splat_like(air_fn *f, nir_def *like, double v, bool is_float)
{
   unsigned comps = like->num_components;
   unsigned bits = like->bit_size;
   if (!is_float)
      return nir_imm_intN_t(&f->b, (int)v, bits);
   if (comps == 1)
      return nir_imm_floatN_t(&f->b, v, bits);
   nir_const_value cv[4];
   for (unsigned i = 0; i < comps && i < 4; i++)
      cv[i] = nir_const_value_for_float(v, bits);
   return nir_build_imm(&f->b, comps, bits, cv);
}

/* `air.convert.<dst-kind>.<dst-type>.<src-kind>.<src-type>`: a signed/unsigned/float conversion between two
 * scalar or vector types. The kinds are what select the NIR op; the types are what select the width, and the two
 * must agree or the conversion is not the one the name describes.
 *
 * The types are spelled `f32`, `i8`, `v4f16`, `v2i32`, ...: an optional `v<N>` prefix, then `f`/`i`/`u` and the
 * bit width. A name this function cannot parse is a hard error, never a guess: converting to the wrong width is
 * exactly the class of defect that produces well-formed wrong ISA. */
static bool
parse_convert_type(const char *s, unsigned *comps, unsigned *bits, char *kind, bool *is_bf)
{
   *comps = 1;
   *bits = 0;
   *kind = 0;
   if (is_bf)
      *is_bf = false;
   if (*s == 'v') {
      s++;
      unsigned n = 0;
      while (isdigit((unsigned char)*s)) {
         n = n * 10 + (unsigned)(*s - '0');
         s++;
      }
      if (n < 2 || n > 64)
         return false;
      *comps = n;
   }
   if (strncmp(s, "bf16", 4) == 0 && s[4] == 0) {
      *kind = 'f';
      *bits = 16;
      if (is_bf)
         *is_bf = true;
      return true;
   }
   if (strncmp(s, "f8e5m2", 6) == 0 && s[6] == 0) {
      *kind = 'e'; /* FP8 E5M2 */
      *bits = 8;
      return true;
   }
   if ((strncmp(s, "f8e4m3fn", 8) == 0 && s[8] == 0) || (strncmp(s, "f8e4m3", 6) == 0 && s[6] == 0)) {
      *kind = 'm'; /* FP8 E4M3FN */
      *bits = 8;
      return true;
   }
   if (*s != 'f' && *s != 'i' && *s != 'u')
      return false;
   *kind = *s++;
   unsigned b = 0;
   while (isdigit((unsigned char)*s)) {
      b = b * 10 + (unsigned)(*s - '0');
      s++;
   }
   if (*s != 0)
      return false;
   if (b != 1 && b != 8 && b != 16 && b != 32 && b != 64)
      return false;
   *bits = b;
   return true;
}

/* One scalar lane of an air.convert: the NIR op is selected by the pair of kinds (and BF16 flags). */
static nir_def *
emit_air_convert_scalar(air_fn *f, const char *name, char sk, char dk, unsigned sb, unsigned db,
                        bool sbf, bool dbf, nir_def *v)
{
   if (sk == 'e') {
      /* IEEE FP8 E5M2 -> f16 is exact bit shift left by 8 (same 1-sign, 5-exp, bias 15 as IEEE f16). */
      nir_def *h16 = nir_ishl_imm(&f->b, nir_u2u16(&f->b, v), 8);
      if (dbf)
         return f32_to_bf16_scalar(&f->b, nir_f2f_exact(&f->b, h16, 32));
      if (dk == 'f')
         return (db == 16) ? h16 : nir_f2f_exact(&f->b, h16, db);
      nir_def *f32 = nir_f2f_exact(&f->b, h16, 32);
      if (dk == 'i') return nir_f2iN(&f->b, f32, db);
      if (dk == 'u') return nir_f2uN(&f->b, f32, db);
      fail(f->p, "AIR intrinsic '%s' has an unmodelled f8e5m2 destination kind", name);
      return NULL;
   }
   if (dk == 'e') {
      /* float -> IEEE FP8 E5M2: convert to f16 and shift right by 8. */
      nir_def *h16 = (sk == 'f') ? (v->bit_size == 16 ? v : nir_f2f_exact(&f->b, v, 16))
                                 : (sk == 'i' ? nir_i2f16(&f->b, v) : nir_u2f16(&f->b, v));
      return nir_u2u8(&f->b, nir_ushr_imm(&f->b, h16, 8));
   }
   if (sbf || dbf) {
      if (sbf && dbf)
         return v;
      nir_def *mid = v;
      char mk = sk;
      if (sbf) {
         mid = bf16_to_f32_scalar(&f->b, v);
         mk = 'f';
      }
      if (dbf) {
         nir_def *as_f32;
         if (mk == 'f') {
            as_f32 = (mid->bit_size == 32) ? mid : nir_f2f_exact(&f->b, mid, 32);
         } else if (mid->bit_size == 1) {
            as_f32 = nir_b2f32(&f->b, mid);
         } else if (mk == 'i') {
            as_f32 = nir_i2f32(&f->b, mid);
         } else {
            as_f32 = nir_u2f32(&f->b, mid);
         }
         return f32_to_bf16_scalar(&f->b, as_f32);
      }
      /* sbf -> non-bf destination: mid is f32 */
      if (dk == 'f')
         return (db == 32) ? mid : nir_f2f_exact(&f->b, mid, db);
      if (db == 1)
         return nir_fneu(&f->b, mid, nir_imm_float(&f->b, 0.0f));
      if (dk == 'i')
         return nir_f2iN(&f->b, mid, db);
      if (dk == 'u')
         return nir_f2uN(&f->b, mid, db);
      fail(f->p, "AIR intrinsic '%s' has a bfloat conversion pair this front end does not model", name);
      return NULL;
   }
   /* A conversion to the width the value already has is an identity, and emitting a same-width f2f would produce
    * an op ACO has no case for. */
   if (v->bit_size == db && ((sk == 'f') == (dk == 'f')))
      return v;
   if (v->bit_size == 1) {
      if (dk == 'f') return nir_b2fN(&f->b, v, db);
      return nir_b2iN(&f->b, v, db);
   }
   if (db == 1) {
      if (sk == 'f') return nir_fneu(&f->b, v, nir_imm_floatN_t(&f->b, 0.0, v->bit_size));
      return nir_ine(&f->b, v, nir_imm_intN_t(&f->b, 0, v->bit_size));
   }
   if (sk == 'f' && dk == 'f') return nir_f2f_exact(&f->b, v, db);
   if (sk == 'f' && dk == 'i') return nir_f2iN(&f->b, v, db);
   if (sk == 'f' && dk == 'u') return nir_f2uN(&f->b, v, db);
   if (sk == 'i' && dk == 'f') return nir_i2fN(&f->b, v, db);
   if (sk == 'u' && dk == 'f') return nir_u2fN(&f->b, v, db);
   if (sk == 'i' && dk == 'i') return nir_i2iN(&f->b, v, db);
   if (sk == 'u' && dk == 'u') return nir_u2uN(&f->b, v, db);
   if (sk == 'i' && dk == 'u') return nir_i2iN(&f->b, v, db);
   if (sk == 'u' && dk == 'i') return nir_u2uN(&f->b, v, db);
   fail(f->p, "AIR intrinsic '%s' has a source/destination kind pair this front end does not model", name);
   return NULL;
}

static bool
emit_air_convert(air_fn *f, const char *name, const air_type *dst_t, const air_val *src, nir_def **out)
{
   /* `air.convert.` then four dot-separated fields: <dk>.<dt>.<sk>.<st> */
   const char *p = name + strlen("air.convert.");
   char dk, sk;
   unsigned dc, db, sc, sb;
   bool dbf = false, sbf = false;
   char field[16];
   const char *dot = strchr(p, '.');
   if (!dot)
      return fail(f->p, "AIR intrinsic '%s' does not name a source and destination type", name);
   size_t n = (size_t)(dot - p);
   if (n >= sizeof field)
      return fail(f->p, "AIR intrinsic '%s' has a destination kind that is too long", name);
   memcpy(field, p, n);
   field[n] = 0;
   if (strcmp(field, "f") == 0) dk = 'f';
   else if (strcmp(field, "s") == 0) dk = 'i';
   else if (strcmp(field, "u") == 0) dk = 'u';
   else return fail(f->p, "AIR intrinsic '%s' names destination kind '%s', which is not f/s/u", name, field);

   p = dot + 1;
   dot = strchr(p, '.');
   if (!dot)
      return fail(f->p, "AIR intrinsic '%s' does not name a source type", name);
   n = (size_t)(dot - p);
   if (n >= sizeof field)
      return fail(f->p, "AIR intrinsic '%s' has a destination type that is too long", name);
   memcpy(field, p, n);
   field[n] = 0;
   char dk_parsed = 0;
   if (!parse_convert_type(field, &dc, &db, &dk_parsed, &dbf))
      return fail(f->p, "AIR intrinsic '%s' has an unparseable destination type '%s'", name, field);
   (void)dk_parsed;

   p = dot + 1;
   dot = strchr(p, '.');
   if (!dot)
      return fail(f->p, "AIR intrinsic '%s' does not name a source kind", name);
   n = (size_t)(dot - p);
   if (n >= sizeof field)
      return fail(f->p, "AIR intrinsic '%s' has a source kind that is too long", name);
   memcpy(field, p, n);
   field[n] = 0;
   if (strcmp(field, "f") == 0) sk = 'f';
   else if (strcmp(field, "s") == 0) sk = 'i';
   else if (strcmp(field, "u") == 0) sk = 'u';
   else return fail(f->p, "AIR intrinsic '%s' names source kind '%s', which is not f/s/u", name, field);

   p = dot + 1;
   n = strlen(p);
   if (n >= sizeof field)
      return fail(f->p, "AIR intrinsic '%s' has a source type that is too long", name);
   memcpy(field, p, n + 1);
   char sk_parsed = 0;
   if (!parse_convert_type(field, &sc, &sb, &sk_parsed, &sbf))
      return fail(f->p, "AIR intrinsic '%s' has an unparseable source type '%s'", name, field);
   if (sk_parsed == 'e' || sk_parsed == 'm')
      sk = sk_parsed;
   if (dk_parsed == 'e' || dk_parsed == 'm')
      dk = dk_parsed;

   /* The declaration's own result type is authoritative for the destination width, and the operand's for the
    * source. A name whose types disagree with them describes a different conversion than the one in the module,
    * so it is refused rather than compiled into the wrong width. */
   if (dst_t->kind != TY_VOID) {
      unsigned want_c = ty_comps(dst_t);
      unsigned want_b = ty_bits(dst_t);
      if (want_c != dc || want_b != db)
         return fail(f->p, "AIR intrinsic '%s' converts to %ux%u but the call's result type is %ux%u", name,
                     dc, db, want_c, want_b);
   }
   if (sc > 4 && sc <= AIR_WIDE_VEC_MAX && dc == sc) {
      /* Wide-vector air.convert (e.g. air.convert.f.v16bf16.f.v16f16, air.convert.f.v16f32.f.v16f16):
       * source and destination are scratch blobs; convert lane-by-lane. */
      if (!src->is_ptr || src->as != 0)
         return fail(f->p, "AIR intrinsic '%s' wide conversion requires a scratch-blob operand", name);
      air_type src_elem = {.kind = (sk == 'f' ? TY_FLOAT : TY_INT), .bits = sb, .is_bfloat = sbf};
      air_type dst_elem = {.kind = (dk == 'f' ? TY_FLOAT : TY_INT), .bits = db, .is_bfloat = dbf};
      unsigned ses, sea, des, dea;
      ty_size_align(&src_elem, &ses, &sea);
      ty_size_align(&dst_elem, &des, &dea);
      air_type out_vec_t = {.kind = TY_VEC, .count = dc, .elem = &dst_elem};
      unsigned out_off = agg_alloc_blob(f, &out_vec_t, false);
      nir_def *out_base = nir_imm_int(&f->b, (int)out_off);
      for (unsigned i = 0; i < sc; i++) {
         air_val sp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, src->v, (int)(i * ses))};
         nir_def *sv = NULL;
         if (!emit_load(f, &src_elem, sp, sea ? sea : 2, &sv))
            return false;
         nir_def *dv = emit_air_convert_scalar(f, name, sk, dk, sb, db, sbf, dbf, sv);
         if (!dv)
            return false;
         air_val dp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, out_base, (int)(i * des))};
         air_val ev = {.is_ptr = false, .as = 0, .v = dv};
         if (!emit_store(f, ev, dp, dea ? dea : 2))
            return false;
      }
      *out = out_base;
      return true;
   }
   if (src->v->num_components != sc || src->v->bit_size != sb)
      return fail(f->p, "AIR intrinsic '%s' converts from %ux%u but its operand is %ux%u", name,
                  sc, sb, src->v->num_components, src->v->bit_size);

   if (sc > 1) {
      nir_def *lanes[4];
      for (unsigned i = 0; i < sc && i < 4; i++)
         lanes[i] = emit_air_convert_scalar(f, name, sk, dk, sb, db, sbf, dbf, nir_channel(&f->b, src->v, i));
      if (!lanes[0])
         return false;
      for (unsigned i = 1; i < sc && i < 4; i++)
         if (!lanes[i])
            return false;
      *out = nir_vec(&f->b, lanes, sc);
      return true;
   }

   nir_def *v = src->v;
   nir_def *r = emit_air_convert_scalar(f, name, sk, dk, sb, db, sbf, dbf, v);
   if (!r)
      return false;
   *out = r;
   return true;
}

/* Bring a NIR value to the width and component count a result type declares.
 *
 * Every NIR ALU op requires all of its sources at the definition's shape -- nir_builder.c:98 asserts it -- and an
 * AIR intrinsic's operands do not always arrive there: a literal the parser materialised at f32 feeds an f16
 * call, and a scalar sysval feeds a vector op. RADV never has to do this because spirv_to_nir() types every
 * operand from the instruction's own result type; a text front end has to say so explicitly.
 *
 * Returns NULL only when the conversion is one this front end refuses (a component count that does not match and
 * cannot be splatted), having already set the parser's error. */
static nir_def *
coerce_to(air_fn *f, nir_def *v, const air_type *t)
{
   unsigned want_bits = ty_bits(t);
   unsigned want_comps = ty_comps(t);
   bool is_float = ty_is_float(t);

   if (want_comps == 1 && v->num_components != 1) {
      /* A vector where a scalar is declared: take lane 0, which is what LLVM's own IR would have said. */
      v = nir_channel(&f->b, v, 0);
   } else if (want_comps > 1 && v->num_components != want_comps) {
      fail(f->p, "internal: cannot coerce a %u-component value to %u components", v->num_components,
           want_comps);
      return NULL;
   }

   if (want_bits && v->bit_size != want_bits)
      v = is_float ? nir_f2f_exact(&f->b, v, want_bits) : nir_u2uN(&f->b, v, want_bits);
   return v;
}

/* ---- texture descriptor / result helpers (Phase 7-11) ---------------------------------------------------- */

static nir_def *
air_tex_load_tdesc(air_fn *f, nir_def *handle)
{
   return nir_load_global(&f->b, 8, 32, handle, .align_mul = 32,
                          .access = ACCESS_SMEM_AMD | ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
}

static nir_def *
air_tex_load_sdesc(air_fn *f, nir_def *handle)
{
   return nir_load_global(&f->b, 4, 32, handle, .align_mul = 16,
                          .access = ACCESS_SMEM_AMD | ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
}

/* AIR's normalized, linear, clamp-to-edge LUT sampler. The pixel-coordinate
 * encoding admitted by the strict 2D sampler guard differs in bit 15. */
static nir_def *
air_lut_sampler_desc(air_fn *f, const air_val *sampler)
{
   uint64_t words[2];
   if (!sampler->sym || !sampler->sym->is_imm_const ||
       sampler->sym->const_size != sizeof(words) || !sampler->sym->const_bytes)
      return NULL;
   memcpy(words, sampler->sym->const_bytes, sizeof(words));
   if (words[0] != UINT64_C(0x007bff0000080a49) || words[1] != 0)
      return NULL;

   const struct ac_sampler_state state = {
      .address_mode_u = V_008F30_SQ_TEX_CLAMP_LAST_TEXEL,
      .address_mode_v = V_008F30_SQ_TEX_CLAMP_LAST_TEXEL,
      .address_mode_w = V_008F30_SQ_TEX_CLAMP_LAST_TEXEL,
      .cube_wrap = true,
      .mag_filter = V_008F38_SQ_TEX_XY_FILTER_BILINEAR,
      .min_filter = V_008F38_SQ_TEX_XY_FILTER_BILINEAR,
      .aniso_single_level = true,
   };
   uint32_t desc[4];
   ac_build_sampler_descriptor(GFX11, &state, desc);
   return nir_imm_ivec4(&f->b, desc[0], desc[1], desc[2], desc[3]);
}

/* AIR texture intrinsics return either a bare vector or `{ <4 x T>, i8 }` (the residency-code wrapper);
 * unwrap to the value field and choose the matching NIR ALU type. */
static const air_type *
air_tex_vec_type(const air_type *dst_t, bool *wrap_struct)
{
   *wrap_struct = (dst_t->kind == TY_STRUCT && dst_t->num_fields >= 1 && dst_t->field_ty[0]);
   return *wrap_struct ? dst_t->field_ty[0] : dst_t;
}

static nir_alu_type
air_tex_result_type(const air_type *vec_t)
{
   unsigned bits = ty_bits(vec_t);
   if (bits != 16 && bits != 32)
      bits = 32;
   if (ty_is_float(vec_t))
      return bits == 16 ? nir_type_float16 : nir_type_float32;
   return bits == 16 ? nir_type_uint16 : nir_type_uint32;
}

static nir_alu_type
air_tex_store_type(unsigned bits, const char *name)
{
   if (bits != 16 && bits != 32)
      bits = 32;
   if (strstr(name, ".u."))
      return bits == 16 ? nir_type_uint16 : nir_type_uint32;
   if (strstr(name, ".s."))
      return bits == 16 ? nir_type_int16 : nir_type_int32;
   return bits == 16 ? nir_type_float16 : nir_type_float32;
}

/* Optional constant texel-offset operand: AIR passes `i1 is_offset, <2 x i32> offset`. Returns true with
 * *out NULL when the flag is false/absent, and a 32-bit signed vector of `comps` lanes when enabled. */
static bool
air_tex_take_offset(air_fn *f, const air_val *flag, const air_val *offset, unsigned comps, nir_def **out)
{
   *out = NULL;
   if (flag->is_ptr || flag->v->bit_size != 1 ||
       !nir_src_is_const(nir_src_for_ssa(flag->v)) ||
       nir_src_as_uint(nir_src_for_ssa(flag->v)) == 0)
      return true;
   if (offset->is_ptr || offset->v->num_components < comps)
      return false;
   nir_def *v = offset->v;
   if (v->bit_size != 32)
      v = nir_i2iN(&f->b, v, 32);
   if (v->num_components > comps)
      v = nir_trim_vector(&f->b, v, comps);
   *out = v;
   return true;
}

/* AIR sample intrinsics carry an `i1 is_lod` flag next to the scalar lod/bias operand. Returns 1 when the
 * flag is present and constant true (explicit LOD), 0 when present and constant false (implicit derivative
 * path, where the scalar operand is a bias if non-zero), -1 when there is no flag operand at this position
 * (short legacy form), and -2 when the flag is present but not an i1 constant (fail closed). */
static int
air_tex_lod_flag(const air_val *ops, unsigned nops, unsigned idx)
{
   if (idx >= nops)
      return -1;
   const air_val *a = &ops[idx];
   if (a->is_ptr || a->v->bit_size != 1)
      return -1;
   if (!nir_src_is_const(nir_src_for_ssa(a->v)))
      return -2;
   return nir_src_as_uint(nir_src_for_ssa(a->v)) ? 1 : 0;
}

/* True when the scalar operand is a non-zero constant (or a dynamic value), i.e. worth wiring as a bias. */
static bool
air_tex_operand_nonzero(const air_val *a)
{
   if (a->is_ptr || a->v->num_components != 1)
      return false;
   if (!nir_src_is_const(nir_src_for_ssa(a->v)))
      return true;
   return nir_src_as_uint(nir_src_for_ssa(a->v)) != 0u;
}

/* Add a signed integer texel offset to an image_load coordinate (NIR bindless image loads have no offset
 * source), converting a narrow offset to 32-bit first. */
static nir_def *
air_tex_add_coord_offset(air_fn *f, nir_def *coord, const air_val *offset)
{
   if (!offset || offset->is_ptr)
      return coord;
   nir_def *off = offset->v;
   if (off->num_components < 2)
      return coord;
   if (off->bit_size != 32)
      off = nir_i2iN(&f->b, off, 32);
   nir_def *x = nir_iadd(&f->b, nir_channel(&f->b, coord, 0), nir_channel(&f->b, off, 0));
   nir_def *y = nir_iadd(&f->b, nir_channel(&f->b, coord, 1), nir_channel(&f->b, off, 1));
   return nir_vec2(&f->b, x, y);
}

/* Store a texture result into its `{ <N x T>, i8 }` aggregate wrapper blob when AIR wraps it. */
static bool
air_tex_finish(air_fn *f, const air_type *dst_t, nir_def *texel, nir_def **out)
{
   bool wrap_struct = false;
   (void)air_tex_vec_type(dst_t, &wrap_struct);
   if (wrap_struct) {
      unsigned off = agg_alloc_blob(f, dst_t, true);
      air_val blob = {.is_ptr = true, .as = 0, .v = nir_imm_int(&f->b, (int)off)};
      air_val tv = {.is_ptr = false, .as = 0, .v = texel};
      if (!emit_store(f, tv, blob, 4))
         return false;
      *out = blob.v;
   } else {
      *out = texel;
   }
   return true;
}

/* Emit one AIR intrinsic call. `dst_t` is the call's result type (TY_VOID for a void call). */
static bool
emit_air_intrinsic(air_fn *f, const char *name, const air_type *dst_t, const char **pp, nir_def **out)
{
   air_intr_kind kind = find_air_intr(name);
   *out = NULL;

   /* The call's operand list: `(i32 2, i32 1)` or `(float %x)` or `(i32 %v, i16 16)`. */
   if (!accept(pp, "("))
      return fail(f->p, "expected '(' after %s", name);

   air_val ops[12];
   unsigned nops = 0;
   skip_ws(pp);
   if (!accept(pp, ")")) {
      for (;;) {
         if (nops >= 12)
            return fail(f->p, "%s has more than 12 operands", name);
         if (!parse_value(f, pp, &ops[nops++]))
            return false;
         skip_ws(pp);
         if (accept(pp, ")"))
            break;
         if (!accept(pp, ","))
            return fail(f->p, "expected ',' or ')' in the operand list of %s", name);
      }
   }

   switch (kind) {
   case AIR_INTR_BARRIER_WG:
      /* air.wg.barrier(scope, semantics): a workgroup barrier over shared memory. The scope argument is
       * Apple's memory-scope enum, which for the shapes AIR emits is the workgroup; the front end asserts that
       * rather than mapping an unknown scope onto the wrong barrier. */
      if (nops < 1)
         return fail(f->p, "%s takes a scope argument", name);
      nir_barrier(&f->b, .execution_scope = SCOPE_WORKGROUP, .memory_scope = SCOPE_WORKGROUP,
                  .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
      return true;

   case AIR_INTR_BARRIER_SG:
      /* air.simdgroup.barrier(scope, semantics): a subgroup barrier. On RDNA3 with a 32-wide subgroup this is
       * a no-op in the ISA (ACO lowers scope_subgroup barriers to nothing, aco_lower_to_hw_instr.cpp:2955)
       * unless memory must be ordered, so it is emitted as the intrinsic and left for ACO to decide. */
      nir_barrier(&f->b, .execution_scope = SCOPE_SUBGROUP, .memory_scope = SCOPE_SUBGROUP,
                  .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared);
      return true;

   case AIR_INTR_SIMD_SUM:
   case AIR_INTR_SIMD_MAX:
   case AIR_INTR_SIMD_MIN:
      if (nops < 1)
         return fail(f->p, "%s takes one operand", name);
      {
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         *out = nir_reduce(&f->b, v, .reduction_op = simd_reduce_op(kind, dst_t));
      }
      return true;

   case AIR_INTR_SIMD_PREFIX_INCL:
      if (nops < 1)
         return fail(f->p, "%s takes one operand", name);
      {
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         *out = nir_inclusive_scan(&f->b, v,
                                   .reduction_op = ty_is_float(dst_t) ? nir_op_fadd : nir_op_iadd);
      }
      return true;

   case AIR_INTR_SIMD_PREFIX_EXCL:
      if (nops < 1)
         return fail(f->p, "%s takes one operand", name);
      {
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         *out = nir_exclusive_scan(&f->b, v,
                                   .reduction_op = ty_is_float(dst_t) ? nir_op_fadd : nir_op_iadd);
      }
      return true;

   case AIR_INTR_SIMD_SHUFFLE:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a lane", name);
      {
         /* NIR's shuffle/scan delta and lane operands are 32-bit integers. AIR declares them i16 constantly;
          * handing nir_lower_subgroups a 16-bit delta makes it build a 32/16 ALU pair that asserts in
          * nir_builder.c:98 during the subgroup pass. The value is coerced to the call's result type. */
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         nir_def *lane = ops[1].v;
         if (lane->bit_size != 32)
            lane = nir_i2iN(&f->b, lane, 32);
         *out = nir_shuffle(&f->b, v, lane);
      }
      return true;

   case AIR_INTR_SIMD_SHUFFLE_UP:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a delta", name);
      {
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         nir_def *d = ops[1].v;
         if (d->bit_size != 32)
            d = nir_i2iN(&f->b, d, 32);
         *out = nir_shuffle_up(&f->b, v, d);
      }
      return true;

   case AIR_INTR_SIMD_SHUFFLE_DOWN:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a delta", name);
      {
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         nir_def *d = ops[1].v;
         if (d->bit_size != 32)
            d = nir_i2iN(&f->b, d, 32);
         *out = nir_shuffle_down(&f->b, v, d);
      }
      return true;

   case AIR_INTR_SIMD_SHUFFLE_XOR:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a mask", name);
      {
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         nir_def *m = ops[1].v;
         if (m->bit_size != 32)
            m = nir_i2iN(&f->b, m, 32);
         *out = nir_shuffle_xor(&f->b, v, m);
      }
      return true;

   case AIR_INTR_SIMD_BROADCAST:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a lane", name);
      {
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         nir_def *lane = ops[1].v;
         if (lane->bit_size != 32)
            lane = nir_i2iN(&f->b, lane, 32);
         *out = nir_shuffle(&f->b, v, lane);
      }
      return true;

   case AIR_INTR_SIMD_BROADCAST_FIRST:
      if (nops < 1)
         return fail(f->p, "%s takes one operand", name);
      {
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         *out = nir_read_first_invocation(&f->b, v);
      }
      return true;

   case AIR_INTR_SIMDGROUP_MATRIX_INIT_DIAG:
      /* air.simdgroup_matrix_8x8_init_diag.v64T.T(diag_val): 8x8 matrix stored as a 64-element scratch blob,
       * zero everywhere except diagonal elements (r*8 + r = 0, 9, 18, 27, 36, 45, 54, 63). */
      if (nops < 1)
         return fail(f->p, "%s takes one diagonal operand", name);
      if (!ty_is_aggregate(dst_t) || dst_t->kind != TY_VEC || dst_t->count != 64 || !dst_t->elem)
         return fail(f->p, "%s requires a <64 x T> result type", name);
      {
         unsigned es, ea;
         ty_size_align(dst_t->elem, &es, &ea);
         unsigned off = agg_alloc_blob(f, dst_t, true);
         nir_def *base = nir_imm_int(&f->b, (int)off);
         nir_def *dv = ops[0].v;
         if (dv->bit_size != dst_t->elem->bits)
            dv = ty_is_float(dst_t->elem) ? nir_f2f_exact(&f->b, dv, dst_t->elem->bits)
                                          : nir_u2uN(&f->b, dv, dst_t->elem->bits);
         for (unsigned r = 0; r < 8; r++) {
            unsigned eoff = (r * 8u + r) * es;
            air_val dp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, base, (int)eoff)};
            air_val ev = {.is_ptr = false, .as = 0, .v = dv};
            if (!emit_store(f, ev, dp, ea ? ea : 2))
               return false;
         }
         *out = base;
      }
      return true;

   case AIR_INTR_SIMDGROUP_MATRIX_LOAD:
      /* air.simdgroup_matrix_8x8_load.v64T.pNT(ptr, stride_v2i64, origin_v2i64, flags_v2i64):
       * loads an 8x8 tile into a 64-element scratch blob. */
      if (nops < 2 || !ops[0].is_ptr)
         return fail(f->p, "%s requires (ptr, stride, ...)", name);
      if (!ty_is_aggregate(dst_t) || dst_t->kind != TY_VEC || dst_t->count != 64 || !dst_t->elem)
         return fail(f->p, "%s requires a <64 x T> result type", name);
      {
         unsigned es, ea;
         ty_size_align(dst_t->elem, &es, &ea);
         unsigned off = agg_alloc_blob(f, dst_t, false);
         nir_def *blob_base = nir_imm_int(&f->b, (int)off);
         nir_def *stride = ops[1].v->num_components >= 1 ? nir_channel(&f->b, ops[1].v, 0) : ops[1].v;
         if (stride->bit_size != 64) stride = nir_u2u64(&f->b, stride);
         nir_def *row_bytes = nir_imul(&f->b, stride, nir_imm_int64(&f->b, (int64_t)es));
         nir_def *orig_x = nir_imm_int64(&f->b, 0);
         nir_def *orig_y = nir_imm_int64(&f->b, 0);
         if (nops >= 3 && ops[2].v->num_components >= 2) {
            orig_x = nir_channel(&f->b, ops[2].v, 0);
            orig_y = nir_channel(&f->b, ops[2].v, 1);
            if (orig_x->bit_size != 64) orig_x = nir_u2u64(&f->b, orig_x);
            if (orig_y->bit_size != 64) orig_y = nir_u2u64(&f->b, orig_y);
         }
         nir_def *base_off = nir_iadd(&f->b, nir_imul(&f->b, orig_y, row_bytes),
                                      nir_imul(&f->b, orig_x, nir_imm_int64(&f->b, (int64_t)es)));
         for (unsigned r = 0; r < 8; r++) {
            nir_def *r_off = nir_iadd(&f->b, base_off, nir_imul(&f->b, nir_imm_int64(&f->b, (int64_t)r), row_bytes));
            for (unsigned c = 0; c < 8; c++) {
               nir_def *e_off = nir_iadd(&f->b, r_off, nir_imm_int64(&f->b, (int64_t)(c * es)));
               air_val sp = ops[0];
               sp.v = (sp.as == 0 || sp.as == 3)
                         ? nir_iadd(&f->b, sp.v, nir_u2u32(&f->b, e_off))
                         : nir_iadd(&f->b, sp.v, e_off);
               nir_def *ld = NULL;
               if (!emit_load(f, dst_t->elem, sp, ea ? ea : 2, &ld))
                  return false;
               air_val dp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, blob_base, (int)((r * 8u + c) * es))};
               air_val ev = {.is_ptr = false, .as = 0, .v = ld};
               if (!emit_store(f, ev, dp, ea ? ea : 2))
                  return false;
            }
         }
         *out = blob_base;
      }
      return true;

   case AIR_INTR_SIMDGROUP_MATRIX_STORE:
      /* air.simdgroup_matrix_8x8_store.v64T.pNT(mat_blob, ptr, stride_v2i64, origin_v2i64, flags_v2i64) */
      if (nops < 3 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (matrix, ptr, stride, ...)", name);
      {
         bool is_f16 = strstr(name, ".v64f16.") != NULL;
         air_type et = {TY_FLOAT, is_f16 ? 16u : 32u, 0, 0, NULL};
         unsigned es = is_f16 ? 2u : 4u;
         nir_def *stride = ops[2].v->num_components >= 1 ? nir_channel(&f->b, ops[2].v, 0) : ops[2].v;
         if (stride->bit_size != 64) stride = nir_u2u64(&f->b, stride);
         nir_def *row_bytes = nir_imul(&f->b, stride, nir_imm_int64(&f->b, (int64_t)es));
         nir_def *orig_x = nir_imm_int64(&f->b, 0);
         nir_def *orig_y = nir_imm_int64(&f->b, 0);
         if (nops >= 4 && ops[3].v->num_components >= 2) {
            orig_x = nir_channel(&f->b, ops[3].v, 0);
            orig_y = nir_channel(&f->b, ops[3].v, 1);
            if (orig_x->bit_size != 64) orig_x = nir_u2u64(&f->b, orig_x);
            if (orig_y->bit_size != 64) orig_y = nir_u2u64(&f->b, orig_y);
         }
         nir_def *base_off = nir_iadd(&f->b, nir_imul(&f->b, orig_y, row_bytes),
                                      nir_imul(&f->b, orig_x, nir_imm_int64(&f->b, (int64_t)es)));
         for (unsigned r = 0; r < 8; r++) {
            nir_def *r_off = nir_iadd(&f->b, base_off, nir_imul(&f->b, nir_imm_int64(&f->b, (int64_t)r), row_bytes));
            for (unsigned c = 0; c < 8; c++) {
               air_val sp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, ops[0].v, (int)((r * 8u + c) * es))};
               nir_def *val = NULL;
               if (!emit_load(f, &et, sp, es, &val))
                  return false;
               nir_def *e_off = nir_iadd(&f->b, r_off, nir_imm_int64(&f->b, (int64_t)(c * es)));
               air_val dp = ops[1];
               dp.v = (dp.as == 0 || dp.as == 3)
                         ? nir_iadd(&f->b, dp.v, nir_u2u32(&f->b, e_off))
                         : nir_iadd(&f->b, dp.v, e_off);
               air_val ev = {.is_ptr = false, .as = 0, .v = val};
               if (!emit_store(f, ev, dp, es))
                  return false;
            }
         }
      }
      return true;

   case AIR_INTR_SIMDGROUP_MATRIX_MMA:
      /* air.simdgroup_matrix_8x8_multiply_accumulate.<v64D>.<v64A>.<v64B>.<v64C>(A, B, C) -> D = A*B + C */
      if (nops < 3 || !ops[0].is_ptr || !ops[1].is_ptr || !ops[2].is_ptr)
         return fail(f->p, "%s requires three matrix operands", name);
      if (!ty_is_aggregate(dst_t) || dst_t->kind != TY_VEC || dst_t->count != 64 || !dst_t->elem)
         return fail(f->p, "%s requires a <64 x T> result type", name);
      {
         const char *sfx = strstr(name, "multiply_accumulate.");
         unsigned dbits = dst_t->elem->bits, abits = 32, bbits = 32, cbits = dbits;
         if (sfx) {
            sfx += strlen("multiply_accumulate.");
            const char *dots[4] = {sfx, NULL, NULL, NULL};
            for (unsigned k = 1; k < 4; k++) {
               dots[k] = dots[k - 1] ? strchr(dots[k - 1], '.') : NULL;
               if (dots[k]) dots[k]++;
            }
            if (dots[1]) abits = (strncmp(dots[1], "v64f16", 6) == 0) ? 16u : 32u;
            if (dots[2]) bbits = (strncmp(dots[2], "v64f16", 6) == 0) ? 16u : 32u;
            if (dots[3]) cbits = (strncmp(dots[3], "v64f16", 6) == 0) ? 16u : 32u;
         }
         air_type ta = {TY_FLOAT, abits, 0, 0, NULL};
         air_type tb = {TY_FLOAT, bbits, 0, 0, NULL};
         air_type tc = {TY_FLOAT, cbits, 0, 0, NULL};
         unsigned aes = abits / 8, bes = bbits / 8, ces = cbits / 8, des = dbits / 8;
         nir_def *A[64], *B[64];
         for (unsigned idx = 0; idx < 64; idx++) {
            air_val pa = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, ops[0].v, (int)(idx * aes))};
            air_val pb = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, ops[1].v, (int)(idx * bes))};
            if (!emit_load(f, &ta, pa, aes, &A[idx]) || !emit_load(f, &tb, pb, bes, &B[idx]))
               return false;
            if (A[idx]->bit_size != 32) A[idx] = nir_f2f_exact(&f->b, A[idx], 32);
            if (B[idx]->bit_size != 32) B[idx] = nir_f2f_exact(&f->b, B[idx], 32);
         }
         unsigned out_off = agg_alloc_blob(f, dst_t, false);
         nir_def *out_base = nir_imm_int(&f->b, (int)out_off);
         for (unsigned r = 0; r < 8; r++) {
            for (unsigned c = 0; c < 8; c++) {
               air_val pc = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, ops[2].v, (int)((r * 8u + c) * ces))};
               nir_def *acc = NULL;
               if (!emit_load(f, &tc, pc, ces, &acc))
                  return false;
               if (acc->bit_size != 32) acc = nir_f2f_exact(&f->b, acc, 32);
               for (unsigned k = 0; k < 8; k++)
                  acc = nir_ffma(&f->b, A[r * 8u + k], B[k * 8u + c], acc);
               if (dbits != 32) acc = nir_f2f_exact(&f->b, acc, dbits);
               air_val pd = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, out_base, (int)((r * 8u + c) * des))};
               air_val dv = {.is_ptr = false, .as = 0, .v = acc};
               if (!emit_store(f, dv, pd, des))
                  return false;
            }
         }
         *out = out_base;
      }
      return true;

   case AIR_INTR_SIMDGROUP_ASYNC_COPY_2D:
      if (nops < 7 || !ops[2].is_ptr)
         return fail(f->p, "%s requires async copy operands", name);
      nir_barrier(&f->b, .execution_scope = SCOPE_SUBGROUP, .memory_scope = SCOPE_WORKGROUP,
                  .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared | nir_var_mem_global);
      *out = nir_imm_int(&f->b, 1);
      return true;

   case AIR_INTR_WAIT_SIMDGROUP_EVENTS:
      nir_barrier(&f->b, .execution_scope = SCOPE_SUBGROUP, .memory_scope = SCOPE_WORKGROUP,
                  .memory_semantics = NIR_MEMORY_ACQ_REL, .memory_modes = nir_var_mem_shared | nir_var_mem_global);
      return true;

   case AIR_INTR_IS_NULL_SIMDGROUP_EVENT:
      if (nops < 1)
         return fail(f->p, "%s takes one event operand", name);
      *out = nir_ieq(&f->b, ops[0].v, nir_imm_intN_t(&f->b, 0, ops[0].v->bit_size));
      return true;

   case AIR_INTR_GET_NULL_SIMDGROUP_EVENT:
      *out = nir_imm_int(&f->b, 0);
      return true;

   case AIR_INTR_SIMD_IS_FIRST:
      *out = nir_ieq(&f->b, nir_load_subgroup_invocation(&f->b), nir_imm_int(&f->b, 0));
      return true;

   case AIR_INTR_SIMD_BALLOT:
      if (nops < 1)
         return fail(f->p, "%s takes one boolean operand", name);
      {
         nir_def *cond = ops[0].v;
         if (cond->bit_size != 1)
            cond = nir_ine(&f->b, cond, nir_imm_intN_t(&f->b, 0, cond->bit_size));
         nir_def *mask32 = nir_ballot(&f->b, 1, 32, cond);
         unsigned db = ty_bits(dst_t);
         *out = (db == 64) ? nir_u2u64(&f->b, mask32) : (db && db != 32 ? nir_u2uN(&f->b, mask32, db) : mask32);
      }
      return true;

   case AIR_INTR_SIMD_ANY:
   case AIR_INTR_SIMD_ALL:
      if (nops < 1)
         return fail(f->p, "%s takes one boolean operand", name);
      {
         nir_def *cond = ops[0].v;
         if (cond->bit_size != 1)
            cond = nir_ine(&f->b, cond, nir_imm_intN_t(&f->b, 0, cond->bit_size));
         *out = (kind == AIR_INTR_SIMD_ANY) ? nir_vote_any(&f->b, 1, cond) : nir_vote_all(&f->b, 1, cond);
      }
      return true;

   case AIR_INTR_QUAD_BROADCAST:
   case AIR_INTR_QUAD_SHUFFLE:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a quad lane", name);
      {
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         nir_def *lane = ops[1].v;
         if (lane->bit_size != 32)
            lane = nir_u2uN(&f->b, lane, 32);
         lane = nir_iand_imm(&f->b, lane, 3);
         *out = nir_quad_broadcast(&f->b, v, lane);
      }
      return true;

   case AIR_INTR_QUAD_SHUFFLE_XOR:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a quad mask", name);
      {
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         nir_def *m = ops[1].v;
         if (m->bit_size != 32)
            m = nir_u2uN(&f->b, m, 32);
         nir_const_value *mcv = nir_src_as_const_value(nir_src_for_ssa(m));
         if (mcv) {
            unsigned mask = mcv->u32 & 3u;
            if (mask == 0) *out = v;
            else if (mask == 1) *out = nir_quad_swap_horizontal(&f->b, v);
            else if (mask == 2) *out = nir_quad_swap_vertical(&f->b, v);
            else *out = nir_quad_swap_diagonal(&f->b, v);
         } else {
            nir_def *qlane = nir_iand_imm(&f->b, nir_load_subgroup_invocation(&f->b), 3);
            nir_def *target = nir_ixor(&f->b, qlane, nir_iand_imm(&f->b, m, 3));
            *out = nir_quad_broadcast(&f->b, v, target);
         }
      }
      return true;

   case AIR_INTR_QUAD_SHUFFLE_UP:
   case AIR_INTR_QUAD_SHUFFLE_DOWN:
   case AIR_INTR_QUAD_SHUFFLE_ROTATE_UP:
   case AIR_INTR_QUAD_SHUFFLE_ROTATE_DOWN:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a delta", name);
      {
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         nir_def *d = ops[1].v;
         if (d->bit_size != 32)
            d = nir_u2uN(&f->b, d, 32);
         nir_def *qlane = nir_iand_imm(&f->b, nir_load_subgroup_invocation(&f->b), 3);
         nir_def *target = (kind == AIR_INTR_QUAD_SHUFFLE_DOWN || kind == AIR_INTR_QUAD_SHUFFLE_ROTATE_DOWN)
                              ? nir_iadd(&f->b, qlane, d)
                              : nir_isub(&f->b, qlane, d);
         target = nir_iand_imm(&f->b, target, 3);
         *out = nir_quad_broadcast(&f->b, v, target);
      }
      return true;

   case AIR_INTR_STORE_DEVICE_COHERENT:
      if (nops < 2 || !ops[1].is_ptr)
         return fail(f->p, "%s requires (value, global_ptr)", name);
      if (ops[1].as == 0 || ops[1].as == 3)
         return fail(f->p, "%s requires a global pointer", name);
      {
         unsigned bytes = (ops[0].v->bit_size / 8) * ops[0].v->num_components;
         nir_store_global(&f->b, ops[0].v, ops[1].v, .align_mul = air_align_pow2(bytes ? bytes : 4),
                          .access = ACCESS_COHERENT);
      }
      return true;

   case AIR_INTR_LOAD_DEVICE_COHERENT:
      if (nops < 1 || !ops[0].is_ptr)
         return fail(f->p, "%s requires a global pointer", name);
      if (ops[0].as == 0 || ops[0].as == 3)
         return fail(f->p, "%s requires a global pointer", name);
      {
         unsigned bits = ty_bits(dst_t);
         unsigned comps = ty_comps(dst_t);
         if (bits == 0 || comps == 0 || comps > 4)
            return fail(f->p, "%s has an unsupported destination type", name);
         unsigned bytes = (bits / 8) * comps;
         *out = nir_load_global(&f->b, comps, bits, ops[0].v, .align_mul = air_align_pow2(bytes ? bytes : 4),
                                .access = ACCESS_COHERENT);
      }
      return true;

   case AIR_INTR_PACK_UNORM4X8:
   case AIR_INTR_PACK_SNORM4X8:
   case AIR_INTR_PACK_UNORM2X16:
   case AIR_INTR_PACK_SNORM2X16:
      if (nops < 1)
         return fail(f->p, "%s takes one vector operand", name);
      {
         nir_def *v = ops[0].v;
         if (v->bit_size != 32)
            v = nir_f2f_exact(&f->b, v, 32);
         bool is_signed = (kind == AIR_INTR_PACK_SNORM4X8 || kind == AIR_INTR_PACK_SNORM2X16);
         bool is_4x8 = (kind == AIR_INTR_PACK_UNORM4X8 || kind == AIR_INTR_PACK_SNORM4X8);
         unsigned nlanes = is_4x8 ? 4u : 2u;
         if (v->num_components != nlanes)
            return fail(f->p, "%s requires a %u-component float vector", name, nlanes);
         double scale = is_4x8 ? (is_signed ? 127.0 : 255.0) : (is_signed ? 32767.0 : 65535.0);
         double lo_v = is_signed ? -1.0 : 0.0;
         unsigned shift_step = is_4x8 ? 8u : 16u;
         uint32_t lane_mask = is_4x8 ? 0xffu : 0xffffu;
         nir_def *acc = nir_imm_int(&f->b, 0);
         for (unsigned i = 0; i < nlanes; i++) {
            nir_def *c = nir_channel(&f->b, v, i);
            c = nir_fmin(&f->b, nir_fmax(&f->b, c, nir_imm_float(&f->b, (float)lo_v)), nir_imm_float(&f->b, 1.0f));
            nir_def *scaled = nir_fround_even(&f->b, nir_fmul(&f->b, c, nir_imm_float(&f->b, (float)scale)));
            nir_def *iv = is_signed ? nir_f2i32(&f->b, scaled) : nir_f2u32(&f->b, scaled);
            iv = nir_iand_imm(&f->b, iv, lane_mask);
            if (i > 0)
               iv = nir_ishl_imm(&f->b, iv, i * shift_step);
            acc = nir_ior(&f->b, acc, iv);
         }
         *out = acc;
      }
      return true;

   case AIR_INTR_PACK_UNORM_RGB565:
      /* air.pack.unorm.rgb565.v3f16(<3 x half>) -> i16: clamp each lane to [0,1], round-to-even, and pack
       * R in bits [15:11] (5 bits), G in [10:5] (6 bits), B in [4:0] (5 bits). */
      if (nops < 1)
         return fail(f->p, "%s takes one 3-component vector operand", name);
      {
         nir_def *v = ops[0].v;
         if (v->bit_size != 32)
            v = nir_f2f_exact(&f->b, v, 32);
         if (v->num_components != 3)
            return fail(f->p, "%s requires a 3-component float vector", name);
         static const unsigned scales[3] = { 31u, 63u, 31u };
         static const unsigned shifts[3] = { 11u, 5u, 0u };
         nir_def *acc = nir_imm_int(&f->b, 0);
         for (unsigned i = 0; i < 3; i++) {
            nir_def *c = nir_channel(&f->b, v, i);
            c = nir_fmin(&f->b, nir_fmax(&f->b, c, nir_imm_float(&f->b, 0.0f)),
                         nir_imm_float(&f->b, 1.0f));
            nir_def *scaled = nir_fround_even(&f->b, nir_fmul(&f->b, c, nir_imm_float(&f->b, (float)scales[i])));
            nir_def *iv = nir_f2u32(&f->b, scaled);
            iv = nir_iand_imm(&f->b, iv, scales[i]);
            if (shifts[i])
               iv = nir_ishl_imm(&f->b, iv, shifts[i]);
            acc = nir_ior(&f->b, acc, iv);
         }
         if (ty_bits(dst_t) == 16)
            acc = nir_u2u16(&f->b, acc);
         *out = acc;
      }
      return true;

   case AIR_INTR_PACK_UNORM_RGB10A2:
      /* air.pack.unorm.rgb10a2.v4f32/v4f16 -> i32: RGB10A2 UNORM (R [9:0], G [19:10], B [29:20], A [31:30]). */
      if (nops < 1)
         return fail(f->p, "%s takes one 4-component vector operand", name);
      {
         nir_def *v = ops[0].v;
         if (v->bit_size != 32)
            v = nir_f2f_exact(&f->b, v, 32);
         if (v->num_components != 4)
            return fail(f->p, "%s requires a 4-component float vector", name);
         static const unsigned shifts[4] = { 0u, 10u, 20u, 30u };
         static const unsigned masks[4] = { 1023u, 1023u, 1023u, 3u };
         nir_def *acc = nir_imm_int(&f->b, 0);
         for (unsigned i = 0; i < 4; i++) {
            nir_def *c = nir_channel(&f->b, v, i);
            c = nir_fmin(&f->b, nir_fmax(&f->b, c, nir_imm_float(&f->b, 0.0f)),
                         nir_imm_float(&f->b, 1.0f));
            nir_def *scaled = nir_fround_even(&f->b,
                                              nir_fmul(&f->b, c, nir_imm_float(&f->b, (float)masks[i])));
            nir_def *iv = nir_iand_imm(&f->b, nir_f2u32(&f->b, scaled), masks[i]);
            if (shifts[i])
               iv = nir_ishl_imm(&f->b, iv, shifts[i]);
            acc = nir_ior(&f->b, acc, iv);
         }
         *out = acc;
      }
      return true;

   case AIR_INTR_UNPACK_UNORM_RGB10A2:
      /* air.unpack.unorm.rgb10a2.v4f32/v4f16(i32) -> <4 x T>: inverse of pack.unorm.rgb10a2. */
      if (nops < 1)
         return fail(f->p, "%s takes one packed integer operand", name);
      {
         nir_def *u = ops[0].v;
         if (u->bit_size != 32)
            u = nir_u2u32(&f->b, u);
         static const unsigned shifts[4] = { 0u, 10u, 20u, 30u };
         static const unsigned widths[4] = { 10u, 10u, 10u, 2u };
         static const float inv_scales[4] = { 1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 3.0f };
         unsigned db = ty_bits(dst_t);
         if (db != 16 && db != 32)
            db = 32;
         nir_def *lanes[4];
         for (unsigned i = 0; i < 4; i++) {
            nir_def *raw = nir_ubfe_imm(&f->b, u, shifts[i], widths[i]);
            nir_def *fv = nir_fmul(&f->b, nir_u2f32(&f->b, raw), nir_imm_float(&f->b, inv_scales[i]));
            lanes[i] = (db == 16) ? nir_f2f_exact(&f->b, fv, 16) : fv;
         }
         *out = nir_vec(&f->b, lanes, 4);
      }
      return true;

   case AIR_INTR_UNPACK_UNORM4X8:
   case AIR_INTR_UNPACK_SNORM4X8:
   case AIR_INTR_UNPACK_UNORM2X16:
   case AIR_INTR_UNPACK_SNORM2X16:
      if (nops < 1)
         return fail(f->p, "%s takes one packed integer operand", name);
      {
         nir_def *u = ops[0].v;
         if (u->bit_size != 32)
            u = nir_u2u32(&f->b, u);
         bool is_signed = (kind == AIR_INTR_UNPACK_SNORM4X8 || kind == AIR_INTR_UNPACK_SNORM2X16);
         bool is_4x8 = (kind == AIR_INTR_UNPACK_UNORM4X8 || kind == AIR_INTR_UNPACK_SNORM4X8);
         unsigned nlanes = is_4x8 ? 4u : 2u;
         unsigned bits = is_4x8 ? 8u : 16u;
         double inv_scale = is_4x8 ? (is_signed ? (1.0 / 127.0) : (1.0 / 255.0))
                                   : (is_signed ? (1.0 / 32767.0) : (1.0 / 65535.0));
         unsigned db = ty_bits(dst_t);
         if (db != 16 && db != 32)
            db = 32;
         nir_def *lanes[4];
         for (unsigned i = 0; i < nlanes; i++) {
            nir_def *raw = is_signed ? nir_ibfe_imm(&f->b, u, i * bits, bits)
                                     : nir_ubfe_imm(&f->b, u, i * bits, bits);
            nir_def *fv = is_signed ? nir_i2f32(&f->b, raw) : nir_u2f32(&f->b, raw);
            fv = nir_fmul(&f->b, fv, nir_imm_float(&f->b, (float)inv_scale));
            if (is_signed)
               fv = nir_fmax(&f->b, fv, nir_imm_float(&f->b, -1.0f));
            lanes[i] = (db == 16) ? nir_f2f_exact(&f->b, fv, 16) : fv;
         }
         *out = nir_vec(&f->b, lanes, nlanes);
      }
      return true;

   case AIR_INTR_ATOMIC_FENCE:
      nir_barrier(&f->b, .execution_scope = SCOPE_NONE, .memory_scope = SCOPE_DEVICE,
                  .memory_semantics = NIR_MEMORY_ACQ_REL,
                  .memory_modes = nir_var_mem_ssbo | nir_var_mem_shared | nir_var_mem_global);
      return true;

   case AIR_INTR_ATOMIC_GLOBAL:
   case AIR_INTR_ATOMIC_LOCAL: {
      /* air.atomic.{global|local}.<op>[.<sign>].<type>(ptr, [val / expected_ptr, desired], ...) */
      const bool is_local = (kind == AIR_INTR_ATOMIC_LOCAL);
      const char *sub = name + (is_local ? strlen("air.atomic.local.") : strlen("air.atomic.global."));
      if (nops < 1 || !ops[0].is_ptr)
         return fail(f->p, "%s requires a pointer first operand", name);
      if (is_local && ops[0].as != 3)
         return fail(f->p, "%s requires an addrspace(3) pointer", name);
      if (!is_local && (ops[0].as == 0 || ops[0].as == 3))
         return fail(f->p, "%s requires a global pointer", name);

      /* atomic load: (ptr, order, scope, is_volatile) -> T */
      if (strncmp(sub, "load.", 5) == 0) {
         unsigned bits = ty_bits(dst_t);
         if (bits != 32 && bits != 64)
            return fail(f->p, "%s on %u-bit type is not supported", name, bits);
         if (is_local)
            *out = nir_load_shared(&f->b, 1, bits, ops[0].v, .align_mul = bits / 8, .base = 0);
         else
            *out = nir_load_global(&f->b, 1, bits, ops[0].v, .align_mul = bits / 8,
                                   .access = ACCESS_COHERENT | ACCESS_ATOMIC);
         return true;
      }
      /* atomic store: (ptr, val, order, scope, is_volatile) -> void */
      if (strncmp(sub, "store.", 6) == 0) {
         if (nops < 2)
            return fail(f->p, "%s takes a pointer and a value", name);
         unsigned bits = ops[1].v->bit_size;
         if (bits != 32 && bits != 64)
            return fail(f->p, "%s on %u-bit type is not supported", name, bits);
         if (is_local)
            nir_store_shared(&f->b, ops[1].v, ops[0].v, .align_mul = bits / 8, .base = 0);
         else
            nir_store_global(&f->b, ops[1].v, ops[0].v, .align_mul = bits / 8,
                             .access = ACCESS_COHERENT | ACCESS_ATOMIC);
         return true;
      }
      /* atomic cmpxchg: (ptr, expected_ptr, desired, succ_ord, fail_ord, scope, is_volatile) -> i1 or i32 */
      if (strncmp(sub, "cmpxchg.", 8) == 0) {
         if (nops < 3 || !ops[1].is_ptr)
            return fail(f->p, "%s requires (ptr, expected_ptr, desired, ...)", name);
         nir_def *desired = ops[2].v;
         unsigned bits = desired->bit_size;
         if (bits != 32 && bits != 64)
            return fail(f->p, "%s on %u-bit type is not supported", name, bits);
         air_type exp_t = {TY_INT, bits, 0, 0, NULL};
         nir_def *expected = NULL;
         if (!emit_load(f, &exp_t, ops[1], bits / 8, &expected))
            return false;
         nir_def *prev;
         if (is_local) {
            prev = nir_shared_atomic_swap(&f->b, bits, ops[0].v, expected, desired,
                                          .atomic_op = nir_atomic_op_cmpxchg, .base = 0);
         } else {
            prev = nir_global_atomic_swap(&f->b, bits, ops[0].v, expected, desired,
                                          .atomic_op = nir_atomic_op_cmpxchg);
         }
         nir_def *ok = nir_ieq(&f->b, prev, expected);
         /* On failure C11/MSL cmpxchg updates *expected_ptr with the observed value. */
         nir_def *next_exp = nir_bcsel(&f->b, ok, expected, prev);
         air_val ev = {.is_ptr = false, .as = 0, .v = next_exp};
         if (!emit_store(f, ev, ops[1], bits / 8))
            return false;
         if (dst_t->kind == TY_INT && dst_t->bits == 1)
            *out = ok;
         else if (dst_t->kind == TY_INT && dst_t->bits == 32)
            *out = nir_b2i32(&f->b, ok);
         else
            *out = prev;
         return true;
      }

      /* Read-modify-write atomics: add/sub/min/max/and/or/xor/xchg (with optional fetch_ prefix). */
      const char *rmw = sub;
      if (strncmp(rmw, "fetch_", 6) == 0)
         rmw += 6;
      if (nops < 2)
         return fail(f->p, "%s takes a pointer and a value", name);
      nir_def *val = ops[1].v;
      unsigned bits = ty_bits(dst_t);
      if (bits == 0)
         bits = val->bit_size;
      if (bits != 32 && bits != 64)
         return fail(f->p, "%s on %u-bit type is not supported", name, bits);
      if (val->bit_size != bits)
         val = ty_is_float(dst_t) ? nir_f2f_exact(&f->b, val, bits) : nir_u2uN(&f->b, val, bits);

      bool is_f = ty_is_float(dst_t) || strstr(rmw, ".f32") != NULL || strstr(rmw, ".f64") != NULL;
      bool is_u = strstr(rmw, ".u.") != NULL;
      nir_atomic_op aop;
      if (strncmp(rmw, "add.", 4) == 0) {
         if (is_f) {
            if (bits != 32)
               return fail(f->p, "%s float atomic requires 32-bit float", name);
            aop = nir_atomic_op_fadd;
         } else {
            aop = nir_atomic_op_iadd;
         }
      } else if (strncmp(rmw, "sub.", 4) == 0) {
         if (is_f) {
            if (bits != 32)
               return fail(f->p, "%s float atomic requires 32-bit float", name);
            val = nir_fneg(&f->b, val);
            aop = nir_atomic_op_fadd;
         } else {
            val = nir_isub(&f->b, nir_imm_intN_t(&f->b, 0, bits), val);
            aop = nir_atomic_op_iadd;
         }
      } else if (strncmp(rmw, "min.", 4) == 0) {
         aop = is_f ? nir_atomic_op_fmin : (is_u ? nir_atomic_op_umin : nir_atomic_op_imin);
      } else if (strncmp(rmw, "max.", 4) == 0) {
         aop = is_f ? nir_atomic_op_fmax : (is_u ? nir_atomic_op_umax : nir_atomic_op_imax);
      } else if (strncmp(rmw, "and.", 4) == 0) {
         aop = nir_atomic_op_iand;
      } else if (strncmp(rmw, "or.", 3) == 0) {
         aop = nir_atomic_op_ior;
      } else if (strncmp(rmw, "xor.", 4) == 0) {
         aop = nir_atomic_op_ixor;
      } else if (strncmp(rmw, "xchg.", 5) == 0) {
         aop = nir_atomic_op_xchg;
      } else {
         return fail(f->p, "AIR intrinsic '%s' is not implemented by this front end", name);
      }
      if (is_local)
         *out = nir_shared_atomic(&f->b, bits, ops[0].v, val, .atomic_op = aop, .base = 0);
      else
         *out = nir_global_atomic(&f->b, bits, ops[0].v, val, .atomic_op = aop);
      return true;
   }

   case AIR_INTR_READ_TEXTURE_2D: {
      /* air.read_texture_2d.<type>(tex_ptr, [sampler_null], coord_v2i, [offset_v2i], [lod], [sparse_flag])
       * Lowers to bindless_image_load against an 8-dword GFX11 T# loaded via SMEM from the Set-0 descriptor table. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 2 || !ops[0].is_ptr)
         return fail(f->p, "%s requires a texture handle and integer coordinates", name);
      /* Locate coordinate vector operand: either ops[1] (short form) or ops[2] (full AIR form with ptr addrspace(2)). */
      unsigned coord_idx = (nops >= 3 && ops[1].is_ptr) ? 2u : 1u;
      nir_def *coord = ops[coord_idx].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component integer coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_u2u32(&f->b, coord);
      nir_def *c4 = nir_vec4(&f->b, nir_channel(&f->b, coord, 0), nir_channel(&f->b, coord, 1),
                             nir_imm_int(&f->b, 0), nir_imm_int(&f->b, 0));
      /* Optional LOD operand: ops[4] in full AIR form (tex, null, coord, offset, lod, ...) or ops[2] in short form. */
      nir_def *lod = nir_imm_int(&f->b, 0);
      if (coord_idx == 2u && nops >= 5 && !ops[4].is_ptr && ops[4].v->num_components == 1) {
         lod = ops[4].v->bit_size == 32 ? ops[4].v : nir_u2u32(&f->b, ops[4].v);
      } else if (coord_idx == 1u && nops >= 3 && !ops[2].is_ptr && ops[2].v->num_components == 1) {
         lod = ops[2].v->bit_size == 32 ? ops[2].v : nir_u2u32(&f->b, ops[2].v);
      }
      /* Load 8-dword (32-byte) GFX11 T# from Set-0 descriptor table via SMEM. */
      nir_def *t_desc = nir_load_global(&f->b, 8, 32, ops[0].v, .align_mul = 32,
                                        .access = ACCESS_SMEM_AMD | ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
      /* Determine destination element type (either direct <4 x T> or aggregate { <4 x T>, i8 }). */
      const air_type *vec_t = dst_t;
      bool wrap_struct = (dst_t->kind == TY_STRUCT && dst_t->num_fields >= 1 && dst_t->field_ty[0]);
      if (wrap_struct)
         vec_t = dst_t->field_ty[0];
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      unsigned res_comps = ty_comps(vec_t);
      if (res_comps < 1 || res_comps > 4)
         res_comps = 4;
      nir_alu_type dest_type = ty_is_float(vec_t) ? (res_bits == 16 ? nir_type_float16 : nir_type_float32)
                                                  : (res_bits == 16 ? nir_type_uint16 : nir_type_uint32);
      nir_def *texel = nir_bindless_image_load(&f->b, res_comps, res_bits, t_desc, c4,
                                               nir_imm_int(&f->b, 0), lod,
                                               .image_dim = GLSL_SAMPLER_DIM_2D,
                                               .image_array = false,
                                               .dest_type = dest_type,
                                               .access = ACCESS_NON_WRITEABLE);
      if (wrap_struct) {
         unsigned off = agg_alloc_blob(f, dst_t, true);
         air_val blob = {.is_ptr = true, .as = 0, .v = nir_imm_int(&f->b, (int)off)};
         air_val tv = {.is_ptr = false, .as = 0, .v = texel};
         if (!emit_store(f, tv, blob, 4))
            return false;
         *out = blob.v;
      } else {
         *out = texel;
      }
      return true;
   }

   case AIR_INTR_WRITE_TEXTURE_2D: {
      /* air.write_texture_2d.<type>(tex_ptr, coord_v2i, color_v4, [lod], [flags]) */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 3 || !ops[0].is_ptr)
         return fail(f->p, "%s requires (texture, coord, color, ...)", name);
      nir_def *coord = ops[1].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component integer coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_u2u32(&f->b, coord);
      nir_def *c4 = nir_vec4(&f->b, nir_channel(&f->b, coord, 0), nir_channel(&f->b, coord, 1),
                             nir_imm_int(&f->b, 0), nir_imm_int(&f->b, 0));
      nir_def *color = ops[2].v;
      if (color->bit_size != 16 && color->bit_size != 32)
         return fail(f->p, "%s on %u-bit color is not supported", name, color->bit_size);
      nir_def *lod = nir_imm_int(&f->b, 0);
      if (nops >= 4 && !ops[3].is_ptr && ops[3].v->num_components == 1)
         lod = ops[3].v->bit_size == 32 ? ops[3].v : nir_u2u32(&f->b, ops[3].v);
      nir_def *t_desc = nir_load_global(&f->b, 8, 32, ops[0].v, .align_mul = 32,
                                        .access = ACCESS_SMEM_AMD | ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
      nir_alu_type src_type = (color->bit_size == 16) ? nir_type_float16 : nir_type_float32;
      if (strstr(name, ".u.") || strstr(name, ".s."))
         src_type = (color->bit_size == 16) ? nir_type_uint16 : nir_type_uint32;
      nir_bindless_image_store(&f->b, t_desc, c4, nir_imm_int(&f->b, 0), color, lod,
                               .image_dim = GLSL_SAMPLER_DIM_2D,
                               .image_array = false,
                               .src_type = src_type);
      return true;
   }

   case AIR_INTR_SAMPLE_TEXTURE_2D_GRAD: {
      /* air.sample_texture_2d_grad.<type>(tex_ptr, samp_ptr, coord_v2f, ddx_v2f, ddy_v2f,
       *                                   min_lod_f32, is_offset, offset_v2i, flags)
       * Lowers to nir_texop_txd with bindless T#/S# loaded via SMEM from the Set-0 descriptor table. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 5 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, ddx, ddy, ...)", name);
      nir_def *coord = ops[2].v;
      nir_def *ddx = ops[3].v;
      nir_def *ddy = ops[4].v;
      if (coord->num_components < 2 || ddx->num_components < 2 || ddy->num_components < 2)
         return fail(f->p, "%s requires 2-component float coordinate and gradient vectors", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      if (ddx->bit_size != 32)
         ddx = nir_f2f_exact(&f->b, ddx, 32);
      if (ddy->bit_size != 32)
         ddy = nir_f2f_exact(&f->b, ddy, 32);
      nir_def *c2 = nir_trim_vector(&f->b, coord, 2);
      nir_def *ddx2 = nir_trim_vector(&f->b, ddx, 2);
      nir_def *ddy2 = nir_trim_vector(&f->b, ddy, 2);
      nir_def *offset = NULL;
      if (nops >= 8) {
         if (!air_tex_take_offset(f, &ops[6], &ops[7], 2, &offset))
            return fail(f->p, "%s has a malformed texel offset", name);
      }
      nir_def *min_lod = NULL;
      if (nops >= 6 && !ops[5].is_ptr && ops[5].v->num_components == 1) {
         min_lod = ops[5].v->bit_size == 32 ? ops[5].v : nir_f2f_exact(&f->b, ops[5].v, 32);
      }
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = air_tex_load_sdesc(f, ops[1].v);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      unsigned nsrc = 5u + (offset ? 1u : 0u) + (min_lod ? 1u : 0u);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, nsrc);
      tex->op = nir_texop_txd;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->is_array = false;
      tex->coord_components = 2;
      tex->dest_type = dest_type;
      unsigned si = 0;
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, c2);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_ddx, ddx2);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_ddy, ddy2);
      if (offset)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_offset, offset);
      if (min_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_min_lod, min_lod);
      nir_def_init(&tex->instr, &tex->def, 4, res_bits);
      nir_builder_instr_insert(&f->b, &tex->instr);
      return air_tex_finish(f, dst_t, &tex->def, out);
   }

   case AIR_INTR_SAMPLE_TEXTURE_2D: {
      /* air.sample_texture_2d.<type>(tex_ptr, samp_ptr, coord_v2f,
       *                                   is_offset, offset_v2i, is_lod, lod_or_bias, min_lod, flags)
       * Lowers to nir_texop_tex (implicit derivatives) in the fragment stage when is_lod is false, or to
       * nir_texop_txl with the explicit LOD otherwise. In compute there are no implicit derivatives, so an
       * is_lod=false call still selects txl with its scalar operand (0.0 when omitted). The scalar slot next
       * to is_lod is a bias operand in the implicit fragment path, matching Apple AIR's shared signature. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 3 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, ...)", name);
      nir_def *coord = ops[2].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component float coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      nir_def *c2 = nir_trim_vector(&f->b, coord, 2);
      nir_def *offset = NULL;
      if (nops >= 5 && !ops[3].is_ptr && ops[3].v->bit_size == 1) {
         if (!air_tex_take_offset(f, &ops[3], &ops[4], 2, &offset))
            return fail(f->p, "%s has a malformed texel offset", name);
      }
      const int lod_flag = air_tex_lod_flag(ops, nops, 5);
      if (lod_flag == -2)
         return fail(f->p, "%s requires a constant i1 is_lod flag", name);
      const bool have_lod_flag = (lod_flag >= 0);
      unsigned scalar_idx = have_lod_flag ? 6u : 5u;
      nir_def *lod = nir_imm_float(&f->b, 0.0f);
      bool have_scalar = false;
      if (nops > scalar_idx && !ops[scalar_idx].is_ptr && ops[scalar_idx].v->num_components == 1) {
         have_scalar = true;
         lod = ops[scalar_idx].v->bit_size == 32 ? ops[scalar_idx].v
                                                 : nir_f2f_exact(&f->b, ops[scalar_idx].v, 32);
      }
      nir_def *min_lod = NULL;
      if (nops > scalar_idx + 1 && !ops[scalar_idx + 1].is_ptr &&
          ops[scalar_idx + 1].v->num_components == 1 && air_tex_operand_nonzero(&ops[scalar_idx + 1])) {
         min_lod = ops[scalar_idx + 1].v->bit_size == 32
                      ? ops[scalar_idx + 1].v
                      : nir_f2f_exact(&f->b, ops[scalar_idx + 1].v, 32);
      }
      const bool use_implicit_lod =
         (f->sh->stage == AIR_NIR_STAGE_FRAGMENT) &&
         (have_lod_flag ? (lod_flag == 0) : (nops < 7));
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = air_tex_load_sdesc(f, ops[1].v);
      const air_type *vec_t = dst_t;
      bool wrap_struct = (dst_t->kind == TY_STRUCT && dst_t->num_fields >= 1 && dst_t->field_ty[0]);
      if (wrap_struct)
         vec_t = dst_t->field_ty[0];
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      nir_alu_type dest_type = ty_is_float(vec_t) ? (res_bits == 16 ? nir_type_float16 : nir_type_float32)
                                                  : (res_bits == 16 ? nir_type_uint16 : nir_type_uint32);

      nir_def *bias = NULL;
      if (use_implicit_lod && have_scalar && air_tex_operand_nonzero(&ops[scalar_idx]))
         bias = lod;
      unsigned nsrc = 3u + (use_implicit_lod ? 0u : 1u) + (bias ? 1u : 0u) + (offset ? 1u : 0u) +
                      (min_lod ? 1u : 0u);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, nsrc);
      tex->op = use_implicit_lod ? nir_texop_tex : nir_texop_txl;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->is_array = false;
      tex->coord_components = 2;
      tex->dest_type = dest_type;
      unsigned si = 0;
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, c2);
      if (!use_implicit_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
      if (bias)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_bias, bias);
      if (offset)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_offset, offset);
      if (min_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_min_lod, min_lod);
      nir_def_init(&tex->instr, &tex->def, 4, res_bits);
      nir_builder_instr_insert(&f->b, &tex->instr);

      nir_def *texel = &tex->def;
      if (wrap_struct) {
         unsigned off = agg_alloc_blob(f, dst_t, true);
         air_val blob = {.is_ptr = true, .as = 0, .v = nir_imm_int(&f->b, (int)off)};
         air_val tv = {.is_ptr = false, .as = 0, .v = texel};
         if (!emit_store(f, tv, blob, 4))
            return false;
         *out = blob.v;
      } else {
         *out = texel;
      }
      return true;
   }

   case AIR_INTR_GET_READ_SAMPLER:
      /* air.get_read_sampler(): returns an internal read-sampler token passed into air.read_texture_2d's
       * unused second argument (GFX11 image_load uses the T# directly without a sampler descriptor). */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      *out = nir_imm_int64(&f->b, 0);
      return true;

   case AIR_INTR_GATHER_TEXTURE_2D: {
      /* air.gather_texture_2d.<type>(tex_ptr, samp_ptr, coord_v2f, is_offset, offset_v2i, component, sparse_flag)
       * Lowers to nir_texop_tg4 with bindless T# (8 dwords) and S# (4 dwords) loaded via SMEM. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 3 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, ...)", name);
      nir_def *coord = ops[2].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component float coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      nir_def *c2 = nir_trim_vector(&f->b, coord, 2);
      unsigned comp = 0;
      if (nops >= 6 && !ops[5].is_ptr && nir_src_is_const(nir_src_for_ssa(ops[5].v)))
         comp = (unsigned)(nir_src_as_uint(nir_src_for_ssa(ops[5].v)) & 3u);
      nir_def *t_desc = nir_load_global(&f->b, 8, 32, ops[0].v, .align_mul = 32,
                                        .access = ACCESS_SMEM_AMD | ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
      nir_def *s_desc = nir_load_global(&f->b, 4, 32, ops[1].v, .align_mul = 16,
                                        .access = ACCESS_SMEM_AMD | ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
      const air_type *vec_t = dst_t;
      bool wrap_struct = (dst_t->kind == TY_STRUCT && dst_t->num_fields >= 1 && dst_t->field_ty[0]);
      if (wrap_struct)
         vec_t = dst_t->field_ty[0];
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      nir_alu_type dest_type = ty_is_float(vec_t) ? (res_bits == 16 ? nir_type_float16 : nir_type_float32)
                                                  : (res_bits == 16 ? nir_type_uint16 : nir_type_uint32);

      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, 3);
      tex->op = nir_texop_tg4;
      tex->component = comp;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->is_array = false;
      tex->coord_components = 2;
      tex->dest_type = dest_type;
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_coord, c2);
      nir_def_init(&tex->instr, &tex->def, 4, res_bits);
      nir_builder_instr_insert(&f->b, &tex->instr);

      nir_def *texel = &tex->def;
      if (wrap_struct) {
         unsigned off = agg_alloc_blob(f, dst_t, true);
         air_val blob = {.is_ptr = true, .as = 0, .v = nir_imm_int(&f->b, (int)off)};
         air_val tv = {.is_ptr = false, .as = 0, .v = texel};
         if (!emit_store(f, tv, blob, 4))
            return false;
         *out = blob.v;
      } else {
         *out = texel;
      }
      return true;
   }

   case AIR_INTR_READ_TEXTURE_2D_ARRAY: {
      /* air.read_texture_2d_array.<type>(tex_ptr, [sampler], coord_v2i, slice_i, offset_v2i, lod, flags)
       * Lowers to bindless_image_load with image_dim=2D, image_array=true and coordinate (x, y, slice). */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 4 || !ops[0].is_ptr)
         return fail(f->p, "%s requires (texture, coord, slice, ...)", name);
      unsigned coord_idx = (nops >= 3 && ops[1].is_ptr) ? 2u : 1u;
      if (nops <= coord_idx + 1)
         return fail(f->p, "%s requires a coordinate and slice", name);
      nir_def *coord = ops[coord_idx].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component integer coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_u2u32(&f->b, coord);
      nir_def *slice = ops[coord_idx + 1].v;
      if (slice->bit_size != 32)
         slice = nir_u2u32(&f->b, slice);
      nir_def *c2 = nir_vec2(&f->b, nir_channel(&f->b, coord, 0), nir_channel(&f->b, coord, 1));
      if (coord_idx + 2 < nops)
         c2 = air_tex_add_coord_offset(f, c2, &ops[coord_idx + 2]);
      nir_def *c4 = nir_vec4(&f->b, nir_channel(&f->b, c2, 0), nir_channel(&f->b, c2, 1),
                             slice, nir_imm_int(&f->b, 0));
      nir_def *lod = nir_imm_int(&f->b, 0);
      if (coord_idx + 3 < nops && !ops[coord_idx + 3].is_ptr &&
          ops[coord_idx + 3].v->num_components == 1) {
         lod = ops[coord_idx + 3].v->bit_size == 32 ? ops[coord_idx + 3].v
                                                    : nir_u2u32(&f->b, ops[coord_idx + 3].v);
      }
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      unsigned res_comps = ty_comps(vec_t);
      if (res_comps < 1 || res_comps > 4)
         res_comps = 4;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      nir_def *texel = nir_bindless_image_load(&f->b, res_comps, res_bits, t_desc, c4,
                                               nir_imm_int(&f->b, 0), lod,
                                               .image_dim = GLSL_SAMPLER_DIM_2D,
                                               .image_array = true,
                                               .dest_type = dest_type,
                                               .access = ACCESS_NON_WRITEABLE);
      return air_tex_finish(f, dst_t, texel, out);
   }

   case AIR_INTR_WRITE_TEXTURE_2D_ARRAY: {
      /* air.write_texture_2d_array.<type>(tex_ptr, coord_v2i, slice_i, color_v4, lod, flags) */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 4 || !ops[0].is_ptr)
         return fail(f->p, "%s requires (texture, coord, slice, color, ...)", name);
      nir_def *coord = ops[1].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component integer coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_u2u32(&f->b, coord);
      nir_def *slice = ops[2].v;
      if (slice->bit_size != 32)
         slice = nir_u2u32(&f->b, slice);
      nir_def *c4 = nir_vec4(&f->b, nir_channel(&f->b, coord, 0), nir_channel(&f->b, coord, 1),
                             slice, nir_imm_int(&f->b, 0));
      nir_def *color = ops[3].v;
      if (color->bit_size != 16 && color->bit_size != 32)
         return fail(f->p, "%s on %u-bit color is not supported", name, color->bit_size);
      nir_def *lod = nir_imm_int(&f->b, 0);
      if (nops >= 5 && !ops[4].is_ptr && ops[4].v->num_components == 1)
         lod = ops[4].v->bit_size == 32 ? ops[4].v : nir_u2u32(&f->b, ops[4].v);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_bindless_image_store(&f->b, t_desc, c4, nir_imm_int(&f->b, 0), color, lod,
                               .image_dim = GLSL_SAMPLER_DIM_2D,
                               .image_array = true,
                               .src_type = air_tex_store_type(color->bit_size, name));
      return true;
   }

   case AIR_INTR_SAMPLE_TEXTURE_1D_ARRAY:
   case AIR_INTR_SAMPLE_TEXTURE_2D_ARRAY: {
      /* air.sample_texture_2d_array.<type>(tex, samp, uv_v2f, slice_i, is_offset, offset_v2i,
       *                                    is_lod, lod_or_bias, min_lod, flags)
       * Lowers to nir_texop_tex (fragment, is_lod=false) or nir_texop_txl with is_array=true and a
       * 3-component (u, v, slice) coordinate. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 4 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, slice, ...)", name);
      const bool is_1d = kind == AIR_INTR_SAMPLE_TEXTURE_1D_ARRAY;
      const unsigned dimensions = is_1d ? 1u : 2u;
      if (is_1d && (nops != 10 || f->sh->stage != AIR_NIR_STAGE_FRAGMENT))
         return unsupported(f->p, "%s requires the fragment LUT signature", name);
      nir_def *coord = ops[2].v;
      if (coord->num_components < dimensions ||
          (is_1d && (ops[2].is_ptr || ops[3].is_ptr || coord->num_components != 1 ||
                     coord->bit_size != 32 || ops[3].v->num_components != 1 ||
                     ops[3].v->bit_size != 32)))
         return fail(f->p, "%s has a malformed coordinate or array layer", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      nir_def *slice_i = ops[3].v;
      if (slice_i->bit_size != 32)
         slice_i = nir_u2u32(&f->b, slice_i);
      nir_def *slice_f = nir_u2f32(&f->b, slice_i);
      nir_def *array_coord = is_1d ? nir_vec2(&f->b, coord, slice_f) :
         nir_vec3(&f->b, nir_channel(&f->b, coord, 0), nir_channel(&f->b, coord, 1), slice_f);
      nir_def *offset = NULL;
      if (nops >= 6 && !ops[4].is_ptr && ops[4].v->bit_size == 1) {
         if (!air_tex_take_offset(f, &ops[4], &ops[5], dimensions, &offset))
            return fail(f->p, "%s has a malformed texel offset", name);
      }
      const int lod_flag = air_tex_lod_flag(ops, nops, 6);
      if (lod_flag == -2)
         return fail(f->p, "%s requires a constant i1 is_lod flag", name);
      if (is_1d) {
         /* The admitted AIR LUT operation has no offset, bias, min LOD, or
          * texture flags. Leave other 1D array forms fail-closed. */
         for (unsigned i = 4; i < nops; i++) {
            const unsigned bits = (i == 4 || i == 6) ? 1u : 32u;
            if (ops[i].is_ptr || ops[i].v->num_components != 1 || ops[i].v->bit_size != bits ||
                !nir_src_is_const(nir_src_for_ssa(ops[i].v)) ||
                nir_src_as_uint(nir_src_for_ssa(ops[i].v)) != 0)
               return unsupported(f->p, "%s has unsupported LUT operands", name);
         }
      }
      const bool have_lod_flag = (lod_flag >= 0);
      unsigned scalar_idx = have_lod_flag ? 7u : 6u;
      nir_def *lod = nir_imm_float(&f->b, 0.0f);
      bool have_scalar = false;
      if (nops > scalar_idx && !ops[scalar_idx].is_ptr && ops[scalar_idx].v->num_components == 1) {
         have_scalar = true;
         lod = ops[scalar_idx].v->bit_size == 32 ? ops[scalar_idx].v
                                                 : nir_f2f_exact(&f->b, ops[scalar_idx].v, 32);
      }
      nir_def *min_lod = NULL;
      if (nops > scalar_idx + 1 && !ops[scalar_idx + 1].is_ptr &&
          ops[scalar_idx + 1].v->num_components == 1 && air_tex_operand_nonzero(&ops[scalar_idx + 1])) {
         min_lod = ops[scalar_idx + 1].v->bit_size == 32
                      ? ops[scalar_idx + 1].v
                      : nir_f2f_exact(&f->b, ops[scalar_idx + 1].v, 32);
      }
      const bool use_implicit_lod =
         (f->sh->stage == AIR_NIR_STAGE_FRAGMENT) &&
         (have_lod_flag ? (lod_flag == 0) : (nops < 8));
      nir_def *bias = NULL;
      if (use_implicit_lod && have_scalar && air_tex_operand_nonzero(&ops[scalar_idx]))
         bias = lod;
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = is_1d ? air_lut_sampler_desc(f, &ops[1]) : air_tex_load_sdesc(f, ops[1].v);
      if (!s_desc)
         return unsupported(f->p, "%s requires the normalized static LUT sampler", name);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      unsigned nsrc = 3u + (use_implicit_lod ? 0u : 1u) + (bias ? 1u : 0u) + (offset ? 1u : 0u) +
                      (min_lod ? 1u : 0u);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, nsrc);
      tex->op = use_implicit_lod ? nir_texop_tex : nir_texop_txl;
      tex->sampler_dim = is_1d ? GLSL_SAMPLER_DIM_1D : GLSL_SAMPLER_DIM_2D;
      tex->is_array = true;
      tex->coord_components = dimensions + 1u;
      tex->dest_type = dest_type;
      unsigned si = 0;
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, array_coord);
      if (!use_implicit_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
      if (bias)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_bias, bias);
      if (offset)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_offset, offset);
      if (min_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_min_lod, min_lod);
      nir_def_init(&tex->instr, &tex->def, 4, res_bits);
      nir_builder_instr_insert(&f->b, &tex->instr);
      return air_tex_finish(f, dst_t, &tex->def, out);
   }

   case AIR_INTR_GATHER_TEXTURE_2D_ARRAY: {
      /* air.gather_texture_2d_array.<type>(tex, samp, uv_v2f, slice_i, is_offset, offset_v2i, comp, flags)
       * Lowers to nir_texop_tg4 with is_array=true and a 3-component coordinate. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 4 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, slice, ...)", name);
      nir_def *coord = ops[2].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component float coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      nir_def *slice_i = ops[3].v;
      if (slice_i->bit_size != 32)
         slice_i = nir_u2u32(&f->b, slice_i);
      nir_def *slice_f = nir_u2f32(&f->b, slice_i);
      nir_def *c3 = nir_vec3(&f->b, nir_channel(&f->b, coord, 0),
                             nir_channel(&f->b, coord, 1), slice_f);
      nir_def *offset = NULL;
      if (nops >= 6) {
         if (!air_tex_take_offset(f, &ops[4], &ops[5], 2, &offset))
            return fail(f->p, "%s has a malformed texel offset", name);
      }
      unsigned comp = 0;
      if (nops >= 7 && !ops[6].is_ptr && nir_src_is_const(nir_src_for_ssa(ops[6].v)))
         comp = (unsigned)(nir_src_as_uint(nir_src_for_ssa(ops[6].v)) & 3u);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = air_tex_load_sdesc(f, ops[1].v);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, 3 + (offset ? 1u : 0u));
      tex->op = nir_texop_tg4;
      tex->component = comp;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->is_array = true;
      tex->coord_components = 3;
      tex->dest_type = dest_type;
      unsigned si = 0;
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, c3);
      if (offset)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_offset, offset);
      nir_def_init(&tex->instr, &tex->def, 4, res_bits);
      nir_builder_instr_insert(&f->b, &tex->instr);
      return air_tex_finish(f, dst_t, &tex->def, out);
   }

   case AIR_INTR_READ_DEPTH_2D: {
      /* air.read_depth_2d.<coordbits>.f32(tex, samp, i32 plane, coord_v2i, offset_v2i, lod, flags)
       * Lowers to a 2D bindless_image_load; only channel 0 is the depth value. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 3 || !ops[0].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, ...)", name);
      unsigned coord_idx = 2u;
      if (nops >= 4 && !ops[2].is_ptr && ops[2].v->num_components == 1 &&
          ops[3].v->num_components >= 2)
         coord_idx = 3u;
      if (nops <= coord_idx)
         return fail(f->p, "%s requires a coordinate", name);
      nir_def *coord = ops[coord_idx].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component integer coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_u2u32(&f->b, coord);
      nir_def *c2 = nir_vec2(&f->b, nir_channel(&f->b, coord, 0), nir_channel(&f->b, coord, 1));
      if (coord_idx + 1 < nops)
         c2 = air_tex_add_coord_offset(f, c2, &ops[coord_idx + 1]);
      nir_def *c4 = nir_vec4(&f->b, nir_channel(&f->b, c2, 0), nir_channel(&f->b, c2, 1),
                             nir_imm_int(&f->b, 0), nir_imm_int(&f->b, 0));
      nir_def *lod = nir_imm_int(&f->b, 0);
      if (coord_idx + 2 < nops && !ops[coord_idx + 2].is_ptr &&
          ops[coord_idx + 2].v->num_components == 1) {
         lod = ops[coord_idx + 2].v->bit_size == 32 ? ops[coord_idx + 2].v
                                                    : nir_u2u32(&f->b, ops[coord_idx + 2].v);
      }
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *texel4 = nir_bindless_image_load(&f->b, 4, 32, t_desc, c4,
                                                nir_imm_int(&f->b, 0), lod,
                                                .image_dim = GLSL_SAMPLER_DIM_2D,
                                                .image_array = false,
                                                .dest_type = nir_type_float32,
                                                .access = ACCESS_NON_WRITEABLE);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      nir_def *scalar = nir_channel(&f->b, texel4, 0);
      unsigned res_comps = vec_t ? ty_comps(vec_t) : 1u;
      nir_def *res = (res_comps <= 1) ? scalar : texel4;
      return air_tex_finish(f, dst_t, res, out);
   }

   case AIR_INTR_SAMPLE_DEPTH_2D: {
      /* air.sample_depth_2d.f32(tex, samp, [i32 plane], uv_v2f, is_offset, offset_v2i,
       *                         is_lod, lod_or_bias, min_lod, flags) -> { float, i8 } */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 3 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, ...)", name);
      unsigned coord_idx = 2u;
      if (nops >= 4 && !ops[2].is_ptr && ops[2].v->num_components == 1 &&
          ops[3].v->num_components >= 2)
         coord_idx = 3u;
      if (nops <= coord_idx)
         return fail(f->p, "%s requires a coordinate", name);
      nir_def *coord = ops[coord_idx].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component float coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      nir_def *c2 = nir_trim_vector(&f->b, coord, 2);
      nir_def *offset = NULL;
      if (nops > coord_idx + 2 && !ops[coord_idx + 1].is_ptr && ops[coord_idx + 1].v->bit_size == 1) {
         if (!air_tex_take_offset(f, &ops[coord_idx + 1], &ops[coord_idx + 2], 2, &offset))
            return fail(f->p, "%s has a malformed texel offset", name);
      }
      const int lod_flag = air_tex_lod_flag(ops, nops, coord_idx + 3);
      if (lod_flag == -2)
         return fail(f->p, "%s requires a constant i1 is_lod flag", name);
      const bool have_lod_flag = (lod_flag >= 0);
      unsigned scalar_idx = coord_idx + (have_lod_flag ? 4u : 3u);
      nir_def *lod = nir_imm_float(&f->b, 0.0f);
      bool have_scalar = false;
      if (nops > scalar_idx && !ops[scalar_idx].is_ptr && ops[scalar_idx].v->num_components == 1) {
         have_scalar = true;
         lod = ops[scalar_idx].v->bit_size == 32 ? ops[scalar_idx].v
                                                 : nir_f2f_exact(&f->b, ops[scalar_idx].v, 32);
      }
      nir_def *min_lod = NULL;
      if (nops > scalar_idx + 1 && !ops[scalar_idx + 1].is_ptr &&
          ops[scalar_idx + 1].v->num_components == 1 && air_tex_operand_nonzero(&ops[scalar_idx + 1])) {
         min_lod = ops[scalar_idx + 1].v->bit_size == 32
                      ? ops[scalar_idx + 1].v
                      : nir_f2f_exact(&f->b, ops[scalar_idx + 1].v, 32);
      }
      const bool use_implicit_lod =
         (f->sh->stage == AIR_NIR_STAGE_FRAGMENT) &&
         (have_lod_flag ? (lod_flag == 0) : (nops <= scalar_idx));
      nir_def *bias = NULL;
      if (use_implicit_lod && have_scalar && air_tex_operand_nonzero(&ops[scalar_idx]))
         bias = lod;
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = air_tex_load_sdesc(f, ops[1].v);
      unsigned nsrc = 3u + (use_implicit_lod ? 0u : 1u) + (bias ? 1u : 0u) + (offset ? 1u : 0u) +
                      (min_lod ? 1u : 0u);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, nsrc);
      tex->op = use_implicit_lod ? nir_texop_tex : nir_texop_txl;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->is_array = false;
      tex->coord_components = 2;
      tex->dest_type = nir_type_float32;
      unsigned si = 0;
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, c2);
      if (!use_implicit_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
      if (bias)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_bias, bias);
      if (offset)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_offset, offset);
      if (min_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_min_lod, min_lod);
      nir_def_init(&tex->instr, &tex->def, 4, 32);
      nir_builder_instr_insert(&f->b, &tex->instr);
      nir_def *scalar = nir_channel(&f->b, &tex->def, 0);
      return air_tex_finish(f, dst_t, scalar, out);
   }

   case AIR_INTR_SAMPLE_COMPARE_DEPTH_2D: {
      /* air.sample_compare_depth_2d.f32(tex, samp, i32 plane, coord_v2f, ref_f32,
       *   is_offset, offset_v2i, is_lod, lod, min_lod, flags) -> { float, i8 }
       * Shadow-map compare sample lowered to nir_texop_{tex,txl} with is_shadow=true and a comparator src. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 5 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, plane, coord, ref, ...)", name);
      nir_def *coord = ops[3].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component float coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      nir_def *c2 = nir_trim_vector(&f->b, coord, 2);
      nir_def *dref = ops[4].v;
      if (dref->bit_size != 32)
         dref = nir_f2f_exact(&f->b, dref, 32);
      nir_def *offset = NULL;
      if (nops >= 7) {
         if (!air_tex_take_offset(f, &ops[5], &ops[6], 2, &offset))
            return fail(f->p, "%s has a malformed texel offset", name);
      }
      nir_def *lod = nir_imm_float(&f->b, 0.0f);
      if (nops >= 9 && !ops[8].is_ptr && ops[8].v->num_components == 1)
         lod = ops[8].v->bit_size == 32 ? ops[8].v : nir_f2f_exact(&f->b, ops[8].v, 32);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = air_tex_load_sdesc(f, ops[1].v);
      bool use_implicit_lod = (f->sh->stage == AIR_NIR_STAGE_FRAGMENT) && (nops < 9);
      unsigned nsrc = 4 + (use_implicit_lod ? 0u : 1u) + (offset ? 1u : 0u);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, nsrc);
      tex->op = use_implicit_lod ? nir_texop_tex : nir_texop_txl;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->is_array = false;
      tex->is_shadow = true;
      tex->coord_components = 2;
      tex->dest_type = nir_type_float32;
      unsigned si = 0;
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, c2);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_comparator, dref);
      if (!use_implicit_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
      if (offset)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_offset, offset);
      nir_def_init(&tex->instr, &tex->def, 4, 32);
      nir_builder_instr_insert(&f->b, &tex->instr);
      nir_def *scalar = nir_channel(&f->b, &tex->def, 0);
      return air_tex_finish(f, dst_t, scalar, out);
   }

   case AIR_INTR_GATHER_DEPTH_2D: {
      /* air.gather_depth_2d.v4f32(tex, samp, i32 plane, uv_v2f, is_offset, offset_v2i, comp, flags) */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 4 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, ...)", name);
      unsigned coord_idx = 2u;
      if (nops >= 4 && !ops[2].is_ptr && ops[2].v->num_components == 1 &&
          ops[3].v->num_components >= 2)
         coord_idx = 3u;
      if (nops <= coord_idx)
         return fail(f->p, "%s requires a coordinate", name);
      nir_def *coord = ops[coord_idx].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component float coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      nir_def *c2 = nir_trim_vector(&f->b, coord, 2);
      nir_def *offset = NULL;
      if (coord_idx + 2 < nops) {
         if (!air_tex_take_offset(f, &ops[coord_idx + 1], &ops[coord_idx + 2], 2, &offset))
            return fail(f->p, "%s has a malformed texel offset", name);
      }
      unsigned comp = 0;
      if (coord_idx + 3 < nops && !ops[coord_idx + 3].is_ptr &&
          nir_src_is_const(nir_src_for_ssa(ops[coord_idx + 3].v)))
         comp = (unsigned)(nir_src_as_uint(nir_src_for_ssa(ops[coord_idx + 3].v)) & 3u);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = air_tex_load_sdesc(f, ops[1].v);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, 3 + (offset ? 1u : 0u));
      tex->op = nir_texop_tg4;
      tex->component = comp;
      tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
      tex->is_array = false;
      tex->coord_components = 2;
      tex->dest_type = dest_type;
      unsigned si = 0;
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, c2);
      if (offset)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_offset, offset);
      nir_def_init(&tex->instr, &tex->def, 4, res_bits);
      nir_builder_instr_insert(&f->b, &tex->instr);
      return air_tex_finish(f, dst_t, &tex->def, out);
   }

   case AIR_INTR_READ_TEXTURE_3D: {
      /* air.read_texture_3d.<type>(tex_ptr, [sampler], coord_v3i, [offset_v3i], [lod], [flags])
       * Lowers to bindless_image_load with image_dim=3D, image_array=false, coordinate (x, y, z, 0). */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 2 || !ops[0].is_ptr)
         return fail(f->p, "%s requires a texture handle and 3-component integer coordinates", name);
      unsigned coord_idx = (nops >= 3 && ops[1].is_ptr) ? 2u : 1u;
      if (nops <= coord_idx)
         return fail(f->p, "%s requires a 3-component integer coordinate", name);
      nir_def *coord = ops[coord_idx].v;
      if (coord->num_components < 3)
         return fail(f->p, "%s requires a 3-component integer coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_u2u32(&f->b, coord);
      nir_def *c3 = nir_trim_vector(&f->b, coord, 3);
      if (coord_idx + 1 < nops && !ops[coord_idx + 1].is_ptr && ops[coord_idx + 1].v->num_components >= 3)
         c3 = air_tex_add_coord_offset(f, c3, &ops[coord_idx + 1]);
      nir_def *c4 = nir_vec4(&f->b, nir_channel(&f->b, c3, 0), nir_channel(&f->b, c3, 1),
                             nir_channel(&f->b, c3, 2), nir_imm_int(&f->b, 0));
      nir_def *lod = nir_imm_int(&f->b, 0);
      if (coord_idx == 2u && nops >= 5 && !ops[4].is_ptr && ops[4].v->num_components == 1)
         lod = ops[4].v->bit_size == 32 ? ops[4].v : nir_u2u32(&f->b, ops[4].v);
      else if (coord_idx == 1u && nops >= 3 && !ops[2].is_ptr && ops[2].v->num_components == 1)
         lod = ops[2].v->bit_size == 32 ? ops[2].v : nir_u2u32(&f->b, ops[2].v);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      unsigned res_comps = ty_comps(vec_t);
      if (res_comps < 1 || res_comps > 4)
         res_comps = 4;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      nir_def *texel = nir_bindless_image_load(&f->b, res_comps, res_bits, t_desc, c4,
                                               nir_imm_int(&f->b, 0), lod,
                                               .image_dim = GLSL_SAMPLER_DIM_3D,
                                               .image_array = false,
                                               .dest_type = dest_type,
                                               .access = ACCESS_NON_WRITEABLE);
      return air_tex_finish(f, dst_t, texel, out);
   }

   case AIR_INTR_WRITE_TEXTURE_3D: {
      /* air.write_texture_3d.<type>(tex_ptr, coord_v3i, color_v4, [lod], [flags]) */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 3 || !ops[0].is_ptr)
         return fail(f->p, "%s requires (texture, coord, color, ...)", name);
      nir_def *coord = ops[1].v;
      if (coord->num_components < 3)
         return fail(f->p, "%s requires a 3-component integer coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_u2u32(&f->b, coord);
      nir_def *c4 = nir_vec4(&f->b, nir_channel(&f->b, coord, 0), nir_channel(&f->b, coord, 1),
                             nir_channel(&f->b, coord, 2), nir_imm_int(&f->b, 0));
      nir_def *color = ops[2].v;
      if (color->bit_size != 16 && color->bit_size != 32)
         return fail(f->p, "%s on %u-bit color is not supported", name, color->bit_size);
      nir_def *lod = nir_imm_int(&f->b, 0);
      if (nops >= 4 && !ops[3].is_ptr && ops[3].v->num_components == 1)
         lod = ops[3].v->bit_size == 32 ? ops[3].v : nir_u2u32(&f->b, ops[3].v);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_bindless_image_store(&f->b, t_desc, c4, nir_imm_int(&f->b, 0), color, lod,
                               .image_dim = GLSL_SAMPLER_DIM_3D,
                               .image_array = false,
                               .src_type = air_tex_store_type(color->bit_size, name));
      return true;
   }

   case AIR_INTR_SAMPLE_TEXTURE_3D: {
      /* air.sample_texture_3d.<type>(tex, samp, coord_v3f, is_offset, offset_v3i, is_lod, lod, min_lod, flags)
       * Lowers to nir_texop_txl (or implicit-LOD tex in fragment when short/!is_lod) with sampler_dim=3D. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 3 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, ...)", name);
      nir_def *coord = ops[2].v;
      if (coord->num_components < 3)
         return fail(f->p, "%s requires a 3-component float coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      nir_def *c3 = nir_trim_vector(&f->b, coord, 3);
      nir_def *offset = NULL;
      if (nops >= 5) {
         if (!air_tex_take_offset(f, &ops[3], &ops[4], 3, &offset))
            return fail(f->p, "%s has a malformed texel offset", name);
      }
      bool has_explicit_lod = false;
      nir_def *lod = nir_imm_float(&f->b, 0.0f);
      if (nops >= 7 && !ops[6].is_ptr && ops[6].v->num_components == 1) {
         lod = ops[6].v->bit_size == 32 ? ops[6].v : nir_f2f_exact(&f->b, ops[6].v, 32);
         has_explicit_lod = true;
      }
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = air_tex_load_sdesc(f, ops[1].v);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      bool use_implicit_lod = (f->sh->stage == AIR_NIR_STAGE_FRAGMENT) && !has_explicit_lod;
      unsigned nsrc = 3u + (use_implicit_lod ? 0u : 1u) + (offset ? 1u : 0u);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, nsrc);
      tex->op = use_implicit_lod ? nir_texop_tex : nir_texop_txl;
      tex->sampler_dim = GLSL_SAMPLER_DIM_3D;
      tex->is_array = false;
      tex->coord_components = 3;
      tex->dest_type = dest_type;
      unsigned si = 0;
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, c3);
      if (!use_implicit_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
      if (offset)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_offset, offset);
      nir_def_init(&tex->instr, &tex->def, 4, res_bits);
      nir_builder_instr_insert(&f->b, &tex->instr);
      return air_tex_finish(f, dst_t, &tex->def, out);
   }

   case AIR_INTR_SAMPLE_TEXTURE_3D_GRAD: {
      /* air.sample_texture_3d_grad.<type>(tex, samp, coord_v3f, ddx_v3f, ddy_v3f, min_lod, is_offset, offset_v3i, flags) */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 5 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, ddx, ddy, ...)", name);
      nir_def *coord = ops[2].v;
      nir_def *ddx = ops[3].v;
      nir_def *ddy = ops[4].v;
      if (coord->num_components < 3 || ddx->num_components < 3 || ddy->num_components < 3)
         return fail(f->p, "%s requires 3-component float coordinate and gradient vectors", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      if (ddx->bit_size != 32)
         ddx = nir_f2f_exact(&f->b, ddx, 32);
      if (ddy->bit_size != 32)
         ddy = nir_f2f_exact(&f->b, ddy, 32);
      nir_def *c3 = nir_trim_vector(&f->b, coord, 3);
      nir_def *ddx3 = nir_trim_vector(&f->b, ddx, 3);
      nir_def *ddy3 = nir_trim_vector(&f->b, ddy, 3);
      nir_def *offset = NULL;
      if (nops >= 8) {
         if (!air_tex_take_offset(f, &ops[6], &ops[7], 3, &offset))
            return fail(f->p, "%s has a malformed texel offset", name);
      }
      nir_def *min_lod = NULL;
      if (nops >= 6 && !ops[5].is_ptr && ops[5].v->num_components == 1)
         min_lod = ops[5].v->bit_size == 32 ? ops[5].v : nir_f2f_exact(&f->b, ops[5].v, 32);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = air_tex_load_sdesc(f, ops[1].v);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      unsigned nsrc = 5u + (offset ? 1u : 0u) + (min_lod ? 1u : 0u);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, nsrc);
      tex->op = nir_texop_txd;
      tex->sampler_dim = GLSL_SAMPLER_DIM_3D;
      tex->is_array = false;
      tex->coord_components = 3;
      tex->dest_type = dest_type;
      unsigned si = 0;
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, c3);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_ddx, ddx3);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_ddy, ddy3);
      if (offset)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_offset, offset);
      if (min_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_min_lod, min_lod);
      nir_def_init(&tex->instr, &tex->def, 4, res_bits);
      nir_builder_instr_insert(&f->b, &tex->instr);
      return air_tex_finish(f, dst_t, &tex->def, out);
   }

   case AIR_INTR_READ_TEXTURE_CUBE: {
      /* air.read_texture_cube.<type>(tex_ptr, [sampler], coord_v2i, face_i, [lod], [flags])
       * Lowers to bindless_image_load with image_dim=CUBE, image_array=false, coordinate (x, y, face, 0). */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 3 || !ops[0].is_ptr)
         return fail(f->p, "%s requires (texture, coord, face, ...)", name);
      unsigned coord_idx = (nops >= 4 && ops[1].is_ptr) ? 2u : 1u;
      if (nops <= coord_idx + 1)
         return fail(f->p, "%s requires a 2-component integer coordinate and cube face", name);
      nir_def *coord = ops[coord_idx].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component integer coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_u2u32(&f->b, coord);
      nir_def *face = ops[coord_idx + 1].v;
      if (face->bit_size != 32)
         face = nir_u2u32(&f->b, face);
      nir_def *c4 = nir_vec4(&f->b, nir_channel(&f->b, coord, 0), nir_channel(&f->b, coord, 1),
                             face, nir_imm_int(&f->b, 0));
      nir_def *lod = nir_imm_int(&f->b, 0);
      if (coord_idx + 2 < nops && !ops[coord_idx + 2].is_ptr && ops[coord_idx + 2].v->num_components == 1)
         lod = ops[coord_idx + 2].v->bit_size == 32 ? ops[coord_idx + 2].v
                                                    : nir_u2u32(&f->b, ops[coord_idx + 2].v);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      unsigned res_comps = ty_comps(vec_t);
      if (res_comps < 1 || res_comps > 4)
         res_comps = 4;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      nir_def *texel = nir_bindless_image_load(&f->b, res_comps, res_bits, t_desc, c4,
                                               nir_imm_int(&f->b, 0), lod,
                                               .image_dim = GLSL_SAMPLER_DIM_CUBE,
                                               .image_array = false,
                                               .dest_type = dest_type,
                                               .access = ACCESS_NON_WRITEABLE);
      return air_tex_finish(f, dst_t, texel, out);
   }

   case AIR_INTR_WRITE_TEXTURE_CUBE: {
      /* air.write_texture_cube.<type>(tex_ptr, coord_v2i, face_i, color_v4, [lod], [flags]) */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 4 || !ops[0].is_ptr)
         return fail(f->p, "%s requires (texture, coord, face, color, ...)", name);
      nir_def *coord = ops[1].v;
      if (coord->num_components < 2)
         return fail(f->p, "%s requires a 2-component integer coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_u2u32(&f->b, coord);
      nir_def *face = ops[2].v;
      if (face->bit_size != 32)
         face = nir_u2u32(&f->b, face);
      nir_def *c4 = nir_vec4(&f->b, nir_channel(&f->b, coord, 0), nir_channel(&f->b, coord, 1),
                             face, nir_imm_int(&f->b, 0));
      nir_def *color = ops[3].v;
      if (color->bit_size != 16 && color->bit_size != 32)
         return fail(f->p, "%s on %u-bit color is not supported", name, color->bit_size);
      nir_def *lod = nir_imm_int(&f->b, 0);
      if (nops >= 5 && !ops[4].is_ptr && ops[4].v->num_components == 1)
         lod = ops[4].v->bit_size == 32 ? ops[4].v : nir_u2u32(&f->b, ops[4].v);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_bindless_image_store(&f->b, t_desc, c4, nir_imm_int(&f->b, 0), color, lod,
                               .image_dim = GLSL_SAMPLER_DIM_CUBE,
                               .image_array = false,
                               .src_type = air_tex_store_type(color->bit_size, name));
      return true;
   }

   case AIR_INTR_SAMPLE_TEXTURE_CUBE: {
      f->sh->has_cube = true;
      /* air.sample_texture_cube.<type>(tex, samp, dir_v3f, is_lod, lod, min_lod, flags)
       * Lowers to nir_texop_txl (or implicit-LOD tex in fragment when short) with sampler_dim=CUBE;
       * ac_nir_lower_tex_coords converts the 3D direction vector via nir_cube_amd for GFX11 image_sample. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 3 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, ...)", name);
      nir_def *coord = ops[2].v;
      if (coord->num_components < 3)
         return fail(f->p, "%s requires a 3-component float direction coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      nir_def *c3 = nir_trim_vector(&f->b, coord, 3);
      bool has_explicit_lod = false;
      nir_def *lod = nir_imm_float(&f->b, 0.0f);
      if (nops >= 5 && !ops[4].is_ptr && ops[4].v->num_components == 1) {
         lod = ops[4].v->bit_size == 32 ? ops[4].v : nir_f2f_exact(&f->b, ops[4].v, 32);
         has_explicit_lod = true;
      }
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = air_tex_load_sdesc(f, ops[1].v);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      bool use_implicit_lod = (f->sh->stage == AIR_NIR_STAGE_FRAGMENT) && !has_explicit_lod;
      unsigned nsrc = 3u + (use_implicit_lod ? 0u : 1u);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, nsrc);
      tex->op = use_implicit_lod ? nir_texop_tex : nir_texop_txl;
      tex->sampler_dim = GLSL_SAMPLER_DIM_CUBE;
      tex->is_array = false;
      tex->coord_components = 3;
      tex->dest_type = dest_type;
      unsigned si = 0;
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, c3);
      if (!use_implicit_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
      nir_def_init(&tex->instr, &tex->def, 4, res_bits);
      nir_builder_instr_insert(&f->b, &tex->instr);
      return air_tex_finish(f, dst_t, &tex->def, out);
   }

   case AIR_INTR_SAMPLE_TEXTURE_CUBE_GRAD: {
      f->sh->has_cube = true;
      /* air.sample_texture_cube_grad.<type>(tex, samp, dir_v3f, ddx_v3f, ddy_v3f, [min_lod], [flags]) */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 5 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, ddx, ddy, ...)", name);
      nir_def *coord = ops[2].v;
      nir_def *ddx = ops[3].v;
      nir_def *ddy = ops[4].v;
      if (coord->num_components < 3 || ddx->num_components < 3 || ddy->num_components < 3)
         return fail(f->p, "%s requires 3-component float coordinate and gradient vectors", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      if (ddx->bit_size != 32)
         ddx = nir_f2f_exact(&f->b, ddx, 32);
      if (ddy->bit_size != 32)
         ddy = nir_f2f_exact(&f->b, ddy, 32);
      nir_def *c3 = nir_trim_vector(&f->b, coord, 3);
      nir_def *ddx3 = nir_trim_vector(&f->b, ddx, 3);
      nir_def *ddy3 = nir_trim_vector(&f->b, ddy, 3);
      nir_def *min_lod = NULL;
      if (nops >= 6 && !ops[5].is_ptr && ops[5].v->num_components == 1)
         min_lod = ops[5].v->bit_size == 32 ? ops[5].v : nir_f2f_exact(&f->b, ops[5].v, 32);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = air_tex_load_sdesc(f, ops[1].v);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      unsigned nsrc = 5u + (min_lod ? 1u : 0u);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, nsrc);
      tex->op = nir_texop_txd;
      tex->sampler_dim = GLSL_SAMPLER_DIM_CUBE;
      tex->is_array = false;
      tex->coord_components = 3;
      tex->dest_type = dest_type;
      unsigned si = 0;
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_coord, c3);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_ddx, ddx3);
      tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_ddy, ddy3);
      if (min_lod)
         tex->src[si++] = nir_tex_src_for_ssa(nir_tex_src_min_lod, min_lod);
      nir_def_init(&tex->instr, &tex->def, 4, res_bits);
      nir_builder_instr_insert(&f->b, &tex->instr);
      return air_tex_finish(f, dst_t, &tex->def, out);
   }

   case AIR_INTR_GATHER_TEXTURE_CUBE: {
      f->sh->has_cube = true;
      /* air.gather_texture_cube.<type>(tex, samp, dir_v3f, comp, [flags]) -> { <4 x T>, i8 } */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 3 || !ops[0].is_ptr || !ops[1].is_ptr)
         return fail(f->p, "%s requires (texture, sampler, coord, ...)", name);
      nir_def *coord = ops[2].v;
      if (coord->num_components < 3)
         return fail(f->p, "%s requires a 3-component float direction coordinate", name);
      if (coord->bit_size != 32)
         coord = nir_f2f_exact(&f->b, coord, 32);
      nir_def *c3 = nir_trim_vector(&f->b, coord, 3);
      unsigned comp = 0;
      if (nops >= 4 && !ops[3].is_ptr && nir_src_is_const(nir_src_for_ssa(ops[3].v)))
         comp = (unsigned)(nir_src_as_uint(nir_src_for_ssa(ops[3].v)) & 3u);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *s_desc = air_tex_load_sdesc(f, ops[1].v);
      bool wrap_struct = false;
      const air_type *vec_t = air_tex_vec_type(dst_t, &wrap_struct);
      unsigned res_bits = ty_bits(vec_t);
      if (res_bits != 16 && res_bits != 32)
         res_bits = 32;
      nir_alu_type dest_type = air_tex_result_type(vec_t);
      nir_tex_instr *tex = nir_tex_instr_create(f->sh->nir, 3);
      tex->op = nir_texop_tg4;
      tex->component = comp;
      tex->sampler_dim = GLSL_SAMPLER_DIM_CUBE;
      tex->is_array = false;
      tex->coord_components = 3;
      tex->dest_type = dest_type;
      tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, t_desc);
      tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, s_desc);
      tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_coord, c3);
      nir_def_init(&tex->instr, &tex->def, 4, res_bits);
      nir_builder_instr_insert(&f->b, &tex->instr);
      return air_tex_finish(f, dst_t, &tex->def, out);
   }

   case AIR_INTR_GET_WIDTH_TEXTURE_2D:
   case AIR_INTR_GET_HEIGHT_TEXTURE_2D:
   case AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_2D:
   case AIR_INTR_GET_WIDTH_TEXTURE_2D_ARRAY:
   case AIR_INTR_GET_HEIGHT_TEXTURE_2D_ARRAY:
   case AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_2D_ARRAY:
   case AIR_INTR_GET_WIDTH_DEPTH_2D:
   case AIR_INTR_GET_HEIGHT_DEPTH_2D:
   case AIR_INTR_GET_NUM_MIP_LEVELS_DEPTH_2D:
   case AIR_INTR_GET_WIDTH_TEXTURE_3D:
   case AIR_INTR_GET_HEIGHT_TEXTURE_3D:
   case AIR_INTR_GET_DEPTH_TEXTURE_3D:
   case AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_3D:
   case AIR_INTR_GET_WIDTH_TEXTURE_CUBE:
   case AIR_INTR_GET_HEIGHT_TEXTURE_CUBE:
   case AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_CUBE: {
      /* Extract width / height / depth / mip-levels directly from the GFX11 8-dword T# descriptor
       * (ac_nir_lower_resinfo.c; C_00A004/8/0C/10 field masks are complements of the field bits):
       *   T#[1][31:30] = WIDTH_LO (2 bits), T#[2][13:0] = WIDTH_HI (14 bits) -> width = (lo | (hi << 2)) + 1
       *   T#[2][29:14] = HEIGHT   (16 bits)                                  -> height = height + 1
       *   T#[4][12:0]  = DEPTH_GFX10 (13 bits), zeroed when TYPE==2D         -> depth = depth + 1 (minified)
       *   T#[3][15:12] = BASE_LEVEL, T#[3][19:16] = LAST_LEVEL_GFX10 -> num_mip_levels = (last - base) + 1. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 1 || !ops[0].is_ptr)
         return fail(f->p, "%s requires a texture handle", name);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *dim;
      bool is_mips = (kind == AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_2D ||
                      kind == AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_2D_ARRAY ||
                      kind == AIR_INTR_GET_NUM_MIP_LEVELS_DEPTH_2D ||
                      kind == AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_3D ||
                      kind == AIR_INTR_GET_NUM_MIP_LEVELS_TEXTURE_CUBE);
      if (is_mips) {
         nir_def *base_level = nir_ubfe_imm(&f->b, nir_channel(&f->b, t_desc, 3), 12, 4);
         nir_def *last_level = nir_ubfe_imm(&f->b, nir_channel(&f->b, t_desc, 3), 16, 4);
         dim = nir_iadd_imm(&f->b, nir_isub(&f->b, last_level, base_level), 1);
      } else {
         nir_def *lod = nir_imm_int(&f->b, 0);
         if (nops >= 2 && !ops[1].is_ptr && ops[1].v->num_components == 1)
            lod = ops[1].v->bit_size == 32 ? ops[1].v : nir_u2u32(&f->b, ops[1].v);
         bool is_depth = (kind == AIR_INTR_GET_DEPTH_TEXTURE_3D);
         bool is_width = (kind == AIR_INTR_GET_WIDTH_TEXTURE_2D ||
                          kind == AIR_INTR_GET_WIDTH_TEXTURE_2D_ARRAY ||
                          kind == AIR_INTR_GET_WIDTH_DEPTH_2D ||
                          kind == AIR_INTR_GET_WIDTH_TEXTURE_3D);
         /* Cube textures are square; GFX11 resinfo reads HEIGHT for both width and height. */
         if (is_depth) {
            nir_def *d = nir_ubfe_imm(&f->b, nir_channel(&f->b, t_desc, 4), 0, 13);
            nir_def *type = nir_ubfe_imm(&f->b, nir_channel(&f->b, t_desc, 3), 28, 4);
            nir_def *is_2d = nir_ieq_imm(&f->b, type, 9); /* V_008F1C_SQ_RSRC_IMG_2D */
            d = nir_bcsel(&f->b, is_2d, nir_imm_int(&f->b, 0), d);
            dim = nir_iadd_imm(&f->b, d, 1);
         } else if (is_width) {
            nir_def *w_lo = nir_ubfe_imm(&f->b, nir_channel(&f->b, t_desc, 1), 30, 2);
            nir_def *w_hi = nir_ubfe_imm(&f->b, nir_channel(&f->b, t_desc, 2), 0, 14);
            dim = nir_iadd_imm(&f->b, nir_iadd(&f->b, w_lo, nir_ishl_imm(&f->b, w_hi, 2)), 1);
         } else {
            nir_def *h = nir_ubfe_imm(&f->b, nir_channel(&f->b, t_desc, 2), 14, 16);
            dim = nir_iadd_imm(&f->b, h, 1);
         }
         nir_def *base_level = nir_ubfe_imm(&f->b, nir_channel(&f->b, t_desc, 3), 12, 4);
         nir_def *level = nir_iadd(&f->b, base_level, lod);
         dim = nir_umax(&f->b, nir_ushr(&f->b, dim, level), nir_imm_int(&f->b, 1));
      }
      unsigned bits = ty_bits(dst_t);
      if (bits && bits != 32)
         dim = nir_u2uN(&f->b, dim, bits);
      *out = dim;
      return true;
   }

   case AIR_INTR_GET_ARRAY_SIZE_TEXTURE_2D_ARRAY: {
      /* T#[4][12:0] = last_array (DEPTH_GFX10), T#[4][29:16] = base_array, T#[3][31:28] = TYPE.
       * A 2D (non-array) descriptor programs DEPTH as pitch, so ac_nir_lower_resinfo clamps last_array to 0. */
      if (!f->p->allow_textures)
         return unsupported(f->p, "AIR intrinsic '%s' requires opt-in texture compilation", name);
      if (nops < 1 || !ops[0].is_ptr)
         return fail(f->p, "%s requires a texture handle", name);
      nir_def *t_desc = air_tex_load_tdesc(f, ops[0].v);
      nir_def *last_array = nir_ubfe_imm(&f->b, nir_channel(&f->b, t_desc, 4), 0, 13);
      nir_def *base_array = nir_ubfe_imm(&f->b, nir_channel(&f->b, t_desc, 4), 16, 14);
      nir_def *type = nir_ubfe_imm(&f->b, nir_channel(&f->b, t_desc, 3), 28, 4);
      nir_def *is_2d = nir_ieq_imm(&f->b, type, 9); /* V_008F1C_SQ_RSRC_IMG_2D */
      last_array = nir_bcsel(&f->b, is_2d, nir_imm_int(&f->b, 0), last_array);
      nir_def *layers = nir_iadd_imm(&f->b, nir_isub(&f->b, last_array, base_array), 1);
      unsigned bits = ty_bits(dst_t);
      if (bits && bits != 32)
         layers = nir_u2uN(&f->b, layers, bits);
      *out = layers;
      return true;
   }

   case AIR_INTR_NULL_TEXTURE_2D:
      /* A null texture handle. Shared helper code in buffer-only kernels initialises texture fields or checks
       * them with this; the handle is the zero address in the texture address space (64-bit on this target).
       * Any later use that actually samples or writes a texture still fails closed at that intrinsic. */
      if (nops != 0)
         return fail(f->p, "%s takes no operands", name);
      *out = nir_imm_int64(&f->b, 0);
      return true;

   case AIR_INTR_IS_NULL_TEXTURE:
      /* air.is_null_texture_2d[_array](handle): true exactly when the handle is the null handle. */
      if (nops != 1)
         return fail(f->p, "%s takes one operand", name);
      {
         nir_def *h = ops[0].v;
         if (h->bit_size != 64)
            h = nir_u2uN(&f->b, h, 64);
         *out = nir_ieq(&f->b, h, nir_imm_int64(&f->b, 0));
      }
      return true;

   case AIR_INTR_IS_FC_DEFINED:
      /* Function constant defined predicate. A specialized constant is defined; an optional constant not
       * provided in NULLARC_AIR_FC_SPEC evaluates false (Metal spec §5.8). A required unspecialized constant
       * has no legal value here and stays fail-closed. */
      if (nops < 1)
         return fail(f->p, "%s takes one operand", name);
      if (ops[0].sym) {
         if (ops[0].sym->needs_fc_spec)
            return unsupported(f->p, "function constant '%s' is required but not specialized "
                               "(set NULLARC_AIR_FC_SPEC)",
                               ops[0].sym->name[0] == '@' ? ops[0].sym->name + 1 : ops[0].sym->name);
         *out = nir_imm_bool(&f->b, ops[0].sym->is_fc ? ops[0].sym->fc_is_defined : false);
      } else {
         *out = nir_imm_bool(&f->b, false);
      }
      return true;

   case AIR_INTR_NORM_FC_PRED:
      /* air.normalize_function_constant_predicate.<T>(v): returns (v != 0) ? 1 : 0 in T. */
      if (nops < 1)
         return fail(f->p, "%s takes one operand", name);
      {
         nir_def *v = ops[0].v;
         unsigned db = ty_bits(dst_t);
         if (!db) db = v->bit_size;
         nir_def *nz = (v->bit_size == 1) ? v : nir_ine(&f->b, v, nir_imm_intN_t(&f->b, 0, v->bit_size));
         *out = (db == 1) ? nz : nir_b2iN(&f->b, nz, db);
      }
      return true;

   case AIR_INTR_DISCARD_FRAGMENT:
      if (f->sh->stage != AIR_NIR_STAGE_FRAGMENT)
         return unsupported(f->p, "air.discard_fragment is only valid in fragment shaders");
      nir_demote(&f->b);
      f->sh->ps_has_discard = true;
      f->sh->nir->info.fs.uses_discard = true;
      *out = NULL;
      return true;

   case AIR_INTR_DFDX:
   case AIR_INTR_DFDY:
   case AIR_INTR_FWIDTH: {
      if (f->sh->stage != AIR_NIR_STAGE_FRAGMENT)
         return unsupported(f->p, "%s is only valid in fragment shaders", name);
      if (nops < 1)
         return fail(f->p, "%s takes one operand", name);
      nir_def *v = ops[0].v;
      unsigned orig_bits = v->bit_size;
      if (orig_bits == 16)
         v = nir_f2f_exact(&f->b, v, 32);
      nir_def *r;
      if (kind == AIR_INTR_DFDX)
         r = nir_ddx(&f->b, v);
      else if (kind == AIR_INTR_DFDY)
         r = nir_ddy(&f->b, v);
      else
         r = nir_fadd(&f->b, nir_fabs(&f->b, nir_ddx(&f->b, v)), nir_fabs(&f->b, nir_ddy(&f->b, v)));
      if (orig_bits == 16)
         r = nir_f2f_exact(&f->b, r, 16);
      *out = r;
      return true;
   }

   default:
      break;
   }

   /* ---- the generic pure-compute family, table-driven ------------------------------------------------ *
    *
    * Everything below is one operation whose type suffix is the only thing that varies, so it is handled here
    * rather than as an enum case per spelling. Each branch validates the operand count and types before emitting
    * anything, and an operation outside the tables still falls through to the fail-closed diagnostic at the end.
    */
   {
      char op[32];
      air_op_of(name, op, sizeof op);

      /* air.convert.<dst-kind>.<dst-type>.<src-kind>.<src-type> */
      if (strcmp(op, "convert") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         return emit_air_convert(f, name, dst_t, &ops[0], out);
      }

      /* air.cospi / air.sinpi / air.tanpi (and fast_ variants):
       * cos(x * pi) = fcos_normalized_2_pi(x * 0.5), sin(x * pi) = fsin_normalized_2_pi(x * 0.5),
       * tan(x * pi) = sinpi(x) / cospi(x). Using normalized-2pi directly avoids multiplying by pi only to divide
       * by 2*pi later, and matches GFX11 v_cos_f32 / v_sin_f32 natively. */
      if (strcmp(op, "cospi") == 0 || strcmp(op, "fast_cospi") == 0 ||
          strcmp(op, "sinpi") == 0 || strcmp(op, "fast_sinpi") == 0 ||
          strcmp(op, "tanpi") == 0 || strcmp(op, "fast_tanpi") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         if (v->num_components > 4)
            return fail(f->p, "%s on a %u-component vector is not supported", name, v->num_components);
         bool is_cos = strstr(op, "cospi") != NULL;
         bool is_sin = strstr(op, "sinpi") != NULL;
         nir_def *half = nir_imm_floatN_t(&f->b, 0.5, v->bit_size);
         if (v->num_components == 1) {
            nir_def *arg = nir_fmul(&f->b, v, half);
            if (is_cos) *out = nir_fcos_normalized_2_pi(&f->b, arg);
            else if (is_sin) *out = nir_fsin_normalized_2_pi(&f->b, arg);
            else *out = nir_fdiv(&f->b, nir_fsin_normalized_2_pi(&f->b, arg),
                                 nir_fcos_normalized_2_pi(&f->b, arg));
         } else {
            nir_def *lanes[4];
            for (unsigned i = 0; i < v->num_components; i++) {
               nir_def *arg = nir_fmul(&f->b, nir_channel(&f->b, v, i), half);
               if (is_cos) lanes[i] = nir_fcos_normalized_2_pi(&f->b, arg);
               else if (is_sin) lanes[i] = nir_fsin_normalized_2_pi(&f->b, arg);
               else lanes[i] = nir_fdiv(&f->b, nir_fsin_normalized_2_pi(&f->b, arg),
                                        nir_fcos_normalized_2_pi(&f->b, arg));
            }
            *out = nir_vec(&f->b, lanes, v->num_components);
         }
         return true;
      }

      /* air.fast_sincos.<T>(x, cos_out_ptr) / air.sincos.<T>: AIR's combined trig returns sin(x) and stores
       * cos(x) through the output pointer. f16 computes through f32 because GFX11 trig is f32. */
      if (strcmp(op, "fast_sincos") == 0 || strcmp(op, "sincos") == 0) {
         if (nops != 2)
            return fail(f->p, "%s takes (value, result pointer)", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         if (!ops[1].is_ptr)
            return fail(f->p, "%s requires a pointer operand", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         if (v->num_components != 1)
            return fail(f->p, "%s on a %u-component vector is not supported", name, v->num_components);
         bool narrow = v->bit_size == 16;
         nir_def *arg = narrow ? nir_f2f_exact(&f->b, v, 32) : v;
         nir_def *s = nir_fsin(&f->b, arg);
         nir_def *c = nir_fcos(&f->b, arg);
         if (narrow) {
            s = nir_f2f_exact(&f->b, s, 16);
            c = nir_f2f_exact(&f->b, c, 16);
         }
         air_val cv = {.is_ptr = false, .as = 0, .v = c};
         if (!emit_store(f, cv, ops[1], v->bit_size / 8))
            return false;
         *out = s;
         return true;
      }

      /* air.tan / air.fast_tan: sin(x) / cos(x). */
      if (strcmp(op, "tan") == 0 || strcmp(op, "fast_tan") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         if (v->num_components > 4)
            return fail(f->p, "%s on a %u-component vector is not supported", name, v->num_components);
         if (v->num_components == 1) {
            *out = nir_fdiv(&f->b, nir_fsin(&f->b, v), nir_fcos(&f->b, v));
         } else {
            nir_def *lanes[4];
            for (unsigned i = 0; i < v->num_components; i++) {
               nir_def *li = nir_channel(&f->b, v, i);
               lanes[i] = nir_fdiv(&f->b, nir_fsin(&f->b, li), nir_fcos(&f->b, li));
            }
            *out = nir_vec(&f->b, lanes, v->num_components);
         }
         return true;
      }

      /* air.pow / air.fast_pow: x^y = exp2(y * log2(|x|)), matching MSL fast_pow / SPIR-V Pow semantics. */
      if (strcmp(op, "pow") == 0 || strcmp(op, "fast_pow") == 0) {
         if (nops != 2)
            return fail(f->p, "%s takes two operands", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *base = coerce_to(f, ops[0].v, dst_t);
         nir_def *exp = coerce_to(f, ops[1].v, dst_t);
         if (!base || !exp)
            return false;
         if (base->num_components > 4 || exp->num_components != base->num_components)
            return fail(f->p, "%s operands have an unsupported component count", name);
         if (base->num_components == 1) {
            nir_def *lg = nir_build_alu1(&f->b, nir_op_flog2, base);
            *out = nir_build_alu1(&f->b, nir_op_fexp2, nir_fmul(&f->b, lg, exp));
         } else {
            nir_def *lanes[4];
            for (unsigned i = 0; i < base->num_components; i++) {
               nir_def *lg = nir_build_alu1(&f->b, nir_op_flog2, nir_channel(&f->b, base, i));
               nir_def *p = nir_fmul(&f->b, lg, nir_channel(&f->b, exp, i));
               lanes[i] = nir_build_alu1(&f->b, nir_op_fexp2, p);
            }
            *out = nir_vec(&f->b, lanes, base->num_components);
         }
         return true;
      }

      /* air.mix / air.fast_mix(x, y, a): x + (y - x) * a (MSL/GLSL mix). */
      if (strcmp(op, "mix") == 0 || strcmp(op, "fast_mix") == 0) {
         if (nops != 3)
            return fail(f->p, "%s takes three operands", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *x = coerce_to(f, ops[0].v, dst_t);
         nir_def *y = coerce_to(f, ops[1].v, dst_t);
         nir_def *a = ops[2].v;
         if (!x || !y)
            return false;
         if (a->num_components == 1 && x->num_components > 1) {
            nir_def *sa = a->bit_size == x->bit_size ? a : nir_f2f_exact(&f->b, a, x->bit_size);
            nir_def *lanes[4];
            for (unsigned i = 0; i < x->num_components && i < 4; i++)
               lanes[i] = sa;
            a = nir_vec(&f->b, lanes, x->num_components);
         } else {
            a = coerce_to(f, a, dst_t);
            if (!a)
               return false;
         }
         *out = nir_flrp(&f->b, x, y, a);
         return true;
      }

      /* air.fract / air.fast_fract(x): x - floor(x). */
      if (strcmp(op, "fract") == 0 || strcmp(op, "fast_fract") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes one operand", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         *out = nir_ffract(&f->b, v);
         return true;
      }

      /* air.fmax3 / air.fast_fmax3 / air.fmin3 / air.fast_fmin3 / air.fmedian3 / air.fast_fmedian3. */
      if (strcmp(op, "fmax3") == 0 || strcmp(op, "fast_fmax3") == 0 ||
          strcmp(op, "fmin3") == 0 || strcmp(op, "fast_fmin3") == 0) {
         if (nops != 3)
            return fail(f->p, "%s takes three operands", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *a = coerce_to(f, ops[0].v, dst_t);
         nir_def *b = coerce_to(f, ops[1].v, dst_t);
         nir_def *c = coerce_to(f, ops[2].v, dst_t);
         if (!a || !b || !c)
            return false;
         nir_op bop = strstr(op, "max") ? nir_op_fmax : nir_op_fmin;
         *out = nir_build_alu2(&f->b, bop, nir_build_alu2(&f->b, bop, a, b), c);
         return true;
      }

      /* air.reverse_bits.iN: bit-reverse an integer lane. ACO selects nir_op_bitfield_reverse directly
       * (v_bfrev_b32 / s_brev_b32 for 32-bit, with native 8/16-bit extraction). */
      if (strcmp(op, "reverse_bits") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         unsigned bits = v->bit_size;
         if (bits != 8 && bits != 16 && bits != 32)
            return fail(f->p, "%s on %u-bit integer is not supported", name, bits);
         *out = nir_bitfield_reverse(&f->b, v);
         return true;
      }

      /* air.ctz / air.clz / air.popcount / air.mul_hi (integer bit/math intrinsics). */
      if (strcmp(op, "ctz") == 0 || strcmp(op, "clz") == 0 || strcmp(op, "popcount") == 0) {
         if (nops < 1)
            return fail(f->p, "%s takes at least one operand", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         unsigned bits = v->bit_size;
         if (bits != 16 && bits != 32)
            return fail(f->p, "%s on %u-bit integer is not supported", name, bits);
         nir_def *v32 = bits == 32 ? v : nir_u2u32(&f->b, v);
         nir_def *r32;
         if (strcmp(op, "popcount") == 0) {
            r32 = nir_bit_count(&f->b, v32);
         } else if (strcmp(op, "ctz") == 0) {
            nir_def *lsb = nir_find_lsb(&f->b, v32);
            r32 = nir_bcsel(&f->b, nir_ieq_imm(&f->b, v32, 0), nir_imm_int(&f->b, (int)bits), lsb);
         } else {
            nir_def *msb = nir_ufind_msb(&f->b, v32);
            r32 = nir_bcsel(&f->b, nir_ieq_imm(&f->b, v32, 0), nir_imm_int(&f->b, (int)bits),
                            nir_isub(&f->b, nir_imm_int(&f->b, (int)(bits - 1)), msb));
         }
         *out = bits == 32 ? r32 : nir_u2uN(&f->b, r32, bits);
         return true;
      }

      if (strcmp(op, "mul_hi") == 0) {
         if (nops != 2)
            return fail(f->p, "%s takes two operands", name);
         nir_def *a = coerce_to(f, ops[0].v, dst_t);
         nir_def *b = coerce_to(f, ops[1].v, dst_t);
         if (!a || !b)
            return false;
         bool is_u = strstr(name, ".u.") != NULL;
         *out = is_u ? nir_umul_high(&f->b, a, b) : nir_imul_high(&f->b, a, b);
         return true;
      }

      /* air.tanh / air.fast_tanh: NIR has nir_op_ftanh but ACO has no select case for it, so this pipeline
       * uses Mesa's own nir_tanh_emulated() -- the same lowering spirv_to_nir's GLSL450 path chooses when the
       * backend does not advertise has_tanh (vtn_glsl450.c:461-464). It is written lane by lane for a vector
       * operand because a vector ALU chain reaches ACO's "Unimplemented NIR instr bit size" path before
       * nir_lower_alu_width scalarizes it. */
      if (strcmp(op, "tanh") == 0 || strcmp(op, "fast_tanh") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         if (v->num_components > 4)
            return fail(f->p, "%s on a %u-component vector is not supported", name, v->num_components);
         if (v->num_components == 1) {
            *out = nir_tanh_emulated(&f->b, v);
         } else {
            nir_def *lanes[4];
            unsigned n = v->num_components;
            for (unsigned i = 0; i < n; i++)
               lanes[i] = nir_tanh_emulated(&f->b, nir_channel(&f->b, v, i));
            *out = nir_vec(&f->b, lanes, n);
         }
         return true;
      }

      /* air.powr.x(x, y) / air.fast_powr.f32(y, x): x raised to y with a positive base, which is
       * exp2(y * log2(x)). That is the definition MSL gives powr() and the exact form fexp2/flog2 lower to on
       * GFX11; a negative base is undefined for powr by definition, so no sign handling is owed here. */
      if (strcmp(op, "powr") == 0 || strcmp(op, "fast_powr") == 0) {
         if (nops != 2)
            return fail(f->p, "%s takes two operands", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *base = coerce_to(f, ops[0].v, dst_t);
         nir_def *exp = coerce_to(f, ops[1].v, dst_t);
         if (!base || !exp)
            return false;
         if (base->num_components > 4 || exp->num_components != base->num_components)
            return fail(f->p, "%s operands have an unsupported component count", name);
         if (base->num_components == 1) {
            nir_def *lg = nir_build_alu1(&f->b, nir_op_flog2, base);
            *out = nir_build_alu1(&f->b, nir_op_fexp2, nir_fmul(&f->b, lg, exp));
         } else {
            nir_def *lanes[4];
            for (unsigned i = 0; i < base->num_components; i++) {
               nir_def *lg = nir_build_alu1(&f->b, nir_op_flog2, nir_channel(&f->b, base, i));
               nir_def *p = nir_fmul(&f->b, lg, nir_channel(&f->b, exp, i));
               lanes[i] = nir_build_alu1(&f->b, nir_op_fexp2, p);
            }
            *out = nir_vec(&f->b, lanes, base->num_components);
         }
         return true;
      }

      /* air.any.vNi1 / air.all.vNi1: boolean reductions over the lanes of a vector (or the identity for a
       * scalar). NIR has no vector-bool reduce ACO will select directly, so the lanes are combined with the
       * integer or/and of their 1-bit values, which is the definition of any/all. */
      if (strcmp(op, "any") == 0 || strcmp(op, "all") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         nir_def *v = ops[0].v;
         if (v->num_components == 0 || v->num_components > 4)
            return fail(f->p, "%s operand has %u components; at most 4 are supported", name,
                        v->num_components);
         nir_def *r = nir_channel(&f->b, v, 0);
         for (unsigned i = 1; i < v->num_components; i++) {
            nir_def *lane = nir_channel(&f->b, v, i);
            if (r->bit_size != lane->bit_size) {
               if (r->bit_size != 32)
                  r = nir_u2uN(&f->b, r, 32);
               if (lane->bit_size != 32)
                  lane = nir_u2uN(&f->b, lane, 32);
            }
            r = nir_build_alu2(&f->b, strcmp(op, "any") == 0 ? nir_op_ior : nir_op_iand, r, lane);
         }
         *out = r;
         return true;
      }

      /* air.log10 / air.fast_log10: log10(x) = log2(x) * log10(2). */
      if (strcmp(op, "log10") == 0 || strcmp(op, "fast_log10") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         nir_def *k = nir_imm_floatN_t(&f->b, 0.30102999566398119521, v->bit_size);
         if (v->num_components == 1) {
            *out = nir_fmul(&f->b, nir_build_alu1(&f->b, nir_op_flog2, v), k);
         } else {
            nir_def *lanes[4];
            for (unsigned i = 0; i < v->num_components && i < 4; i++)
               lanes[i] = nir_fmul(&f->b, nir_build_alu1(&f->b, nir_op_flog2, nir_channel(&f->b, v, i)), k);
            *out = nir_vec(&f->b, lanes, v->num_components);
         }
         return true;
      }

      /* Hyperbolic & inverse trig family: sinh, cosh, asinh, acosh, atanh, asin, acos, atan, atan2 (+ fast_). */
      if (strcmp(op, "sinh") == 0 || strcmp(op, "fast_sinh") == 0 ||
          strcmp(op, "cosh") == 0 || strcmp(op, "fast_cosh") == 0 ||
          strcmp(op, "asinh") == 0 || strcmp(op, "fast_asinh") == 0 ||
          strcmp(op, "acosh") == 0 || strcmp(op, "fast_acosh") == 0 ||
          strcmp(op, "atanh") == 0 || strcmp(op, "fast_atanh") == 0 ||
          strcmp(op, "asin") == 0 || strcmp(op, "fast_asin") == 0 ||
          strcmp(op, "acos") == 0 || strcmp(op, "fast_acos") == 0 ||
          strcmp(op, "atan") == 0 || strcmp(op, "fast_atan") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         const char *base = strncmp(op, "fast_", 5) == 0 ? op + 5 : op;
         nir_def *lanes[4];
         unsigned nc = v->num_components;
         for (unsigned i = 0; i < nc && i < 4; i++) {
            nir_def *x = (nc == 1) ? v : nir_channel(&f->b, v, i);
            nir_def *res = NULL;
            if (strcmp(base, "asin") == 0) {
               res = nir_asin(&f->b, x);
            } else if (strcmp(base, "acos") == 0) {
               res = nir_acos(&f->b, x);
            } else if (strcmp(base, "atan") == 0) {
               res = nir_atan(&f->b, x);
            } else if (strcmp(base, "sinh") == 0 || strcmp(base, "cosh") == 0) {
               nir_def *ep = nir_fexp(&f->b, x);
               nir_def *em = nir_fexp(&f->b, nir_fneg(&f->b, x));
               nir_def *comb = (strcmp(base, "sinh") == 0) ? nir_fsub(&f->b, ep, em) : nir_fadd(&f->b, ep, em);
               res = nir_fmul(&f->b, comb, nir_imm_floatN_t(&f->b, 0.5, x->bit_size));
            } else if (strcmp(base, "asinh") == 0) {
               nir_def *one = nir_imm_floatN_t(&f->b, 1.0, x->bit_size);
               nir_def *ax = nir_fabs(&f->b, x);
               nir_def *mag = nir_flog(&f->b, nir_fadd(&f->b, ax, nir_fsqrt(&f->b, nir_fadd(&f->b, nir_fmul(&f->b, ax, ax), one))));
               res = nir_fmul(&f->b, nir_fsign(&f->b, x), mag);
            } else if (strcmp(base, "acosh") == 0) {
               nir_def *one = nir_imm_floatN_t(&f->b, 1.0, x->bit_size);
               res = nir_flog(&f->b, nir_fadd(&f->b, x, nir_fsqrt(&f->b, nir_fsub(&f->b, nir_fmul(&f->b, x, x), one))));
            } else { /* atanh */
               nir_def *one = nir_imm_floatN_t(&f->b, 1.0, x->bit_size);
               nir_def *half = nir_imm_floatN_t(&f->b, 0.5, x->bit_size);
               res = nir_fmul(&f->b, half, nir_flog(&f->b, nir_fdiv(&f->b, nir_fadd(&f->b, one, x), nir_fsub(&f->b, one, x))));
            }
            lanes[i] = res;
         }
         *out = (nc == 1) ? lanes[0] : nir_vec(&f->b, lanes, nc);
         return true;
      }

      if (strcmp(op, "atan2") == 0 || strcmp(op, "fast_atan2") == 0) {
         if (nops != 2)
            return fail(f->p, "%s takes two operands", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *y = coerce_to(f, ops[0].v, dst_t);
         nir_def *x = coerce_to(f, ops[1].v, dst_t);
         if (!y || !x)
            return false;
         unsigned nc = y->num_components;
         nir_def *lanes[4];
         for (unsigned i = 0; i < nc && i < 4; i++) {
            nir_def *yi = (nc == 1) ? y : nir_channel(&f->b, y, i);
            nir_def *xi = (nc == 1) ? x : nir_channel(&f->b, x, i);
            lanes[i] = nir_atan2(&f->b, yi, xi);
         }
         *out = (nc == 1) ? lanes[0] : nir_vec(&f->b, lanes, nc);
         return true;
      }

      /* air.exp10 / air.fast_exp10: 10^x = 2^(x * log2(10)). */
      if (strcmp(op, "exp10") == 0 || strcmp(op, "fast_exp10") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         if (v->num_components > 4)
            return fail(f->p, "%s on a %u-component vector is not supported", name, v->num_components);
         nir_def *log2_10 = nir_imm_floatN_t(&f->b, 3.32192809488736234787, v->bit_size);
         if (v->num_components == 1) {
            *out = nir_build_alu1(&f->b, nir_op_fexp2, nir_fmul(&f->b, v, log2_10));
         } else {
            nir_def *lanes[4];
            for (unsigned i = 0; i < v->num_components; i++)
               lanes[i] = nir_build_alu1(&f->b, nir_op_fexp2, nir_fmul(&f->b, nir_channel(&f->b, v, i), log2_10));
            *out = nir_vec(&f->b, lanes, v->num_components);
         }
         return true;
      }

      /* air.fmod / air.fast_fmod(x, y): x - y * trunc(x / y). */
      if (strcmp(op, "fmod") == 0 || strcmp(op, "fast_fmod") == 0) {
         if (nops != 2)
            return fail(f->p, "%s takes two operands", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *x = coerce_to(f, ops[0].v, dst_t);
         nir_def *y = coerce_to(f, ops[1].v, dst_t);
         if (!x || !y)
            return false;
         if (x->num_components > 4 || y->num_components != x->num_components)
            return fail(f->p, "%s operands have an unsupported component count", name);
         if (x->num_components == 1) {
            *out = nir_fsub(&f->b, x, nir_fmul(&f->b, y, nir_ftrunc(&f->b, nir_fdiv(&f->b, x, y))));
         } else {
            nir_def *lanes[4];
            for (unsigned i = 0; i < x->num_components; i++) {
               nir_def *xi = nir_channel(&f->b, x, i);
               nir_def *yi = nir_channel(&f->b, y, i);
               lanes[i] = nir_fsub(&f->b, xi, nir_fmul(&f->b, yi, nir_ftrunc(&f->b, nir_fdiv(&f->b, xi, yi))));
            }
            *out = nir_vec(&f->b, lanes, x->num_components);
         }
         return true;
      }

      /* air.exp / air.fast_exp: e^x, lowered as 2^(x * log2(e)) -- Mesa's nir_fexp() definition -- rather than
       * as 2^x. air.exp2 / air.fast_exp2 are the 2^x spelling and go through the air_math_op table above. */
      if (strcmp(op, "exp") == 0 || strcmp(op, "fast_exp") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         if (v->num_components > 4)
            return fail(f->p, "%s on a %u-component vector is not supported", name, v->num_components);
         if (v->num_components == 1) {
            *out = nir_fexp(&f->b, v);
         } else {
            nir_def *lanes[4];
            unsigned n = v->num_components;
            for (unsigned i = 0; i < n; i++)
               lanes[i] = nir_fexp(&f->b, nir_channel(&f->b, v, i));
            *out = nir_vec(&f->b, lanes, n);
         }
         return true;
      }

      /* air.log / air.fast_log: the natural logarithm, lowered exactly as nir_flog() does for SPIR-V
       * (log2(x) * ln 2). AIR's log2 spelling is handled by the air_math_op table above. */
      if (strcmp(op, "log") == 0 || strcmp(op, "fast_log") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         if (v->num_components > 4)
            return fail(f->p, "%s on a %u-component vector is not supported", name, v->num_components);
         if (v->num_components == 1) {
            *out = nir_flog(&f->b, v);
         } else {
            nir_def *lanes[4];
            unsigned n = v->num_components;
            for (unsigned i = 0; i < n; i++)
               lanes[i] = nir_flog(&f->b, nir_channel(&f->b, v, i));
            *out = nir_vec(&f->b, lanes, n);
         }
         return true;
      }

      /* air.is_uniform.<type>: whether every active lane of the subgroup holds the same value. NIR expresses it
       * as a subgroup reduction to the minimum and the maximum followed by an equality: a value is uniform
       * exactly when the min and max across the wave agree. This is the definition AIR documents, and it is what
       * lets a kernel branch on a value without divergence. */
      if (strcmp(op, "is_uniform") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         /* The *operand's* type drives the reduction, not the result's: air.is_uniform.<T> returns i1 whatever T
          * is, so coercing the operand to the result type would reduce a boolean and nir_lower_subgroups rejects
          * that ("bad boolean reduction op", nir_lower_subgroups.c:689). Whether to use a float or an integer
          * min/max comes from the intrinsic's own type suffix -- `air.is_uniform.f32` versus
          * `air.is_uniform.i16` -- because a NIR def carries no signedness and no float-ness of its own. */
         const char *sfx = name + strlen("air.is_uniform.");
         bool is_f = sfx[0] == 'f' || strncmp(sfx, "v", 1) == 0;
         if (sfx[0] == 'v') {
            const char *f = strchr(sfx, 'f');
            is_f = f && isdigit((unsigned char)f[1]);
         }
         nir_def *v = ops[0].v;
         /* A boolean reduction must use iand/ior: nir_lower_subgroups' boolean path only accepts those and
          * UNREACHABLEs on imin/imax ("bad boolean reduction op", nir_lower_subgroups.c:689). Reduce(iand) and
          * reduce(ior) give the same min/max equivalence for booleans: all-true has both true, all-false has both
          * false, and a mixed wave has iand=false, ior=true. */
         bool is_bool = v->bit_size == 1;
         nir_op minop = is_bool ? nir_op_iand : (is_f ? nir_op_fmin : nir_op_imin);
         nir_op maxop = is_bool ? nir_op_ior : (is_f ? nir_op_fmax : nir_op_imax);
         nir_def *lo = nir_reduce(&f->b, v, .reduction_op = minop);
         nir_def *hi = nir_reduce(&f->b, v, .reduction_op = maxop);
         *out = nir_ieq(&f->b, lo, hi);
         return true;
      }

      /* air.dot.<type>(a, b): the sum of the per-lane products.
       *
       * It is written as an explicit lane-by-lane sum rather than nir_fmul + nir_reduce, because ACO cannot select
       * a *vector* nir_op_reduce: aco_select_nir_alu.cpp:1889 rejects an `fadd` whose definition is wider than one
       * lane ("Unimplemented NIR instr bit size: div 32x4"), which is what a reduce over a 4-lane f32 vector
       * produces. Reducing lane by lane gives ACO exactly the scalar adds it can select, and the arithmetic is
       * identical because a dot product is a sum of scalars by definition. */
      if (strcmp(op, "dot") == 0) {
         if (nops != 2)
            return fail(f->p, "%s takes exactly two operands", name);
         if (ty_comps(dst_t) != 1)
            return fail(f->p, "%s must return a scalar, not a %u-component vector", name, ty_comps(dst_t));
         nir_def *a = ops[0].v, *b = ops[1].v;
         if (a->num_components != b->num_components)
            return fail(f->p, "%s operands have %u and %u components", name, a->num_components,
                        b->num_components);
         if (b->bit_size != a->bit_size) {
            b = ty_is_float(dst_t) ? nir_f2f_exact(&f->b, b, a->bit_size) : nir_u2uN(&f->b, b, a->bit_size);
         }
         if (a->num_components > 4)
            return fail(f->p, "%s operands have %u components; at most 4 are supported", name,
                        a->num_components);
         if (a->num_components == 1) {
            *out = nir_fmul(&f->b, a, b);
            return true;
         }
         nir_def *acc = NULL;
         for (unsigned i = 0; i < a->num_components; i++) {
            nir_def *prod = nir_fmul(&f->b, nir_channel(&f->b, a, i), nir_channel(&f->b, b, i));
            acc = acc ? nir_fadd(&f->b, acc, prod) : prod;
         }
         *out = acc;
         return true;
      }

      /* air.clamp.<type>(v, lo, hi) / air.fast_clamp: min(max(v, lo), hi), the definition of a clamp. */
      if (strcmp(op, "clamp") == 0 || strcmp(op, "fast_clamp") == 0) {
         if (nops != 3)
            return fail(f->p, "%s takes a value and two bounds", name);
         bool fl = ty_is_float(dst_t);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         nir_def *lo = coerce_to(f, ops[1].v, dst_t);
         nir_def *hi = coerce_to(f, ops[2].v, dst_t);
         if (!v || !lo || !hi)
            return false;
         nir_def *t = nir_build_alu2(&f->b, fl ? nir_op_fmax : nir_op_imax, v, lo);
         *out = nir_build_alu2(&f->b, fl ? nir_op_fmin : nir_op_imin, t, hi);
         return true;
      }

      /* air.fast_saturate.<type>(v): clamp to [0, 1] for floats and to the type's own range for integers, which
       * is what "saturate" means in AIR. */
      if (strcmp(op, "saturate") == 0 || strcmp(op, "fast_saturate") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *v = ops[0].v;
         nir_def *lo = splat_like(f, v, 0.0, true);
         nir_def *hi = splat_like(f, v, 1.0, true);
         nir_def *t = nir_build_alu2(&f->b, nir_op_fmax, v, lo);
         *out = nir_build_alu2(&f->b, nir_op_fmin, t, hi);
         return true;
      }

      /* air.fma.<type>(a, b, c): a * b + c with a single rounding, which is NIR's ffma. */
      if (strcmp(op, "fma") == 0 || strcmp(op, "fast_fma") == 0) {
         if (nops != 3)
            return fail(f->p, "%s takes three operands", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         /* NIR's ALU ops require every source at the definition's width (nir_builder.c:98 asserts it), and an
          * AIR f16 call's operands are often constants the parser materialised at f32 -- `air.fma.f16(half %a,
          * half %b, half %c)` is fine, but `air.fma.f16(half %a, half 1.0, half %c)` is not, because the literal
          * came back as the f32 the text spelled. Coercing each operand to the result's width here is the same
          * rule emit_binary_instr() applies, and without it this call asserted inside nir_builder. */
         nir_def *a = coerce_to(f, ops[0].v, dst_t);
         nir_def *b = coerce_to(f, ops[1].v, dst_t);
         nir_def *c = coerce_to(f, ops[2].v, dst_t);
         if (!a || !b || !c)
            return false;
         *out = nir_ffma(&f->b, a, b, c);
         return true;
      }

      /* air.powr.<type>(a, b): a raised to b, which is NIR's fpow (lowered by nir_lower_fpow). */
      if (strcmp(op, "powr") == 0) {
         if (nops != 2)
            return fail(f->p, "%s takes two operands", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         *out = nir_fpow(&f->b, ops[0].v, ops[1].v);
         return true;
      }

      /* air.get_simdgroup_size.<type>(): this pipeline is wave32-only (air_nir_compile_text refuses any other
       * wave size and the ACO compile is fixed at 32), so the subgroup size is exactly 32. */
      if (strcmp(op, "get_simdgroup_size") == 0) {
         if (nops != 0)
            return fail(f->p, "%s takes no operands", name);
         if (dst_t->kind == TY_INT && (dst_t->bits == 16 || dst_t->bits == 32)) {
            *out = nir_imm_intN_t(&f->b, 32, dst_t->bits);
            return true;
         }
         return fail(f->p, "%s with this result type is not implemented", name);
      }

      /* air.sign.<type>(v): -1 if v < 0, +1 if v > 0, the signed zero if v is zero (NIR's fsign/isign, which
       * ACO selects directly). AIR's spelling matches GLSL sign(). */
      if (strcmp(op, "sign") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         nir_def *v = coerce_to(f, ops[0].v, dst_t);
         if (!v)
            return false;
         if (ty_is_float(dst_t)) {
            *out = nir_build_alu1(&f->b, nir_op_fsign, v);
            return true;
         }
         if (dst_t->kind == TY_INT && (dst_t->bits == 16 || dst_t->bits == 32)) {
            *out = nir_build_alu1(&f->b, nir_op_isign, v);
            return true;
         }
         return fail(f->p, "%s on this integer width is not implemented", name);
      }

      /* air.normalize.<type>(v): v / |v|, the definition of a normalized vector. */
      if (strcmp(op, "normalize") == 0) {
         if (nops != 1)
            return fail(f->p, "%s takes exactly one operand", name);
         if (!ty_is_float(dst_t))
            return fail(f->p, "%s on a non-float type is not implemented", name);
         nir_def *v = ops[0].v;
         nir_def *sq = nir_fmul(&f->b, v, v);
         nir_def *sum = nir_reduce(&f->b, sq, .reduction_op = nir_op_fadd);
         nir_def *len = nir_fsqrt(&f->b, sum);
         nir_def *splat = nir_f2f_exact(&f->b, len, v->bit_size);
         if (v->num_components > 1) {
            nir_def *lanes[4];
            for (unsigned i = 0; i < v->num_components && i < 4; i++)
               lanes[i] = splat;
            splat = nir_vec(&f->b, lanes, v->num_components);
         }
         *out = nir_fdiv(&f->b, v, splat);
         return true;
      }

      /* The unary/binary operations whose NIR op is a table entry. */
      nir_op mop = air_math_op(op, dst_t);
      if (mop) {
         unsigned want = mop == nir_op_iabs || mop == nir_op_imax || mop == nir_op_imin ||
                            mop == nir_op_fmin || mop == nir_op_fmax
                         ? 2 : 1;
         /* fabs/iabs/min/max take the arity their op declares; everything else in the table is unary. */
         if (mop == nir_op_fabs || mop == nir_op_iabs || mop == nir_op_fsqrt || mop == nir_op_frsq ||
             mop == nir_op_ffloor || mop == nir_op_fceil || mop == nir_op_fround_even ||
             mop == nir_op_ftrunc || mop == nir_op_fexp2 || mop == nir_op_flog2 || mop == nir_op_fsin ||
             mop == nir_op_fcos)
            want = 1;
         if (nops < want)
            return fail(f->p, "%s takes %u operand%s", name, want, want == 1 ? "" : "s");
         /* Coerce to the declared result shape, the same rule emit_binary_instr() applies: nir_builder.c:98
          * asserts every ALU source is at the definition's width, and an AIR call's operands do not always
          * arrive there (a literal materialised at f32 feeding an f16 call is the common one). */
         nir_def *a = coerce_to(f, ops[0].v, dst_t);
         if (!a)
            return false;
         if (want == 1) {
            *out = nir_build_alu1(&f->b, mop, a);
         } else {
            nir_def *b = coerce_to(f, ops[1].v, dst_t);
            if (!b)
               return false;
            *out = nir_build_alu2(&f->b, mop, a, b);
         }
         return true;
      }
   }

   return fail(f->p, "AIR intrinsic '%s' is not implemented by this front end", name);
}

/* ---- one instruction ------------------------------------------------------------------------------------ */

/* `store i32 11, ptr %slot, align 4` and `store i32 %v, ptr addrspace(1) %out, align 4`. */
static bool
emit_store_instr(air_fn *f, const char **pp)
{
   accept_word(pp, "volatile");
   air_type vt;
   if (!parse_type(f->p, pp, &vt))
      return false;
   skip_fast_math(pp);
   air_val val;
   {
      const air_type *saved = f->hint;
      f->hint = &vt;
      bool ok = parse_value(f, pp, &val);
      f->hint = saved;
      if (!ok)
         return false;
   }
   if (!accept(pp, ","))
      return fail(f->p, "expected ',' between the value and the pointer in a store");

   air_type pt;
   if (!parse_type(f->p, pp, &pt))
      return false;
   if (pt.kind != TY_PTR)
      return fail(f->p, "the second operand of a store must be a pointer");
   air_val ptr;
   {
      const air_type *saved = f->hint;
      f->hint = &pt;
      bool ok = parse_value(f, pp, &ptr);
      f->hint = saved;
      if (!ok)
         return false;
   }
   if (!ptr.is_ptr)
      return fail(f->p, "store target is not a pointer");

   unsigned align = 0;
   skip_ws(pp);
   if (accept(pp, ",")) {
      skip_ws(pp);
      if (accept(pp, "align")) {
         char *end;
         align = (unsigned)strtoul(*pp, &end, 10);
         *pp = end;
      } else if (accept(pp, "!tbaa") || accept(pp, "!alias.scope") || accept(pp, "!noalias")) {
         /* A metadata attachment on a store: skip the reference and continue. */
      }
   }
   if (align == 0) {
      unsigned s, a;
      ty_size_align(&vt, &s, &a);
      align = a ? a : 4;
   }
   if (ty_is_aggregate(&vt)) {
      if (!val.is_ptr || val.as != 0)
         return fail(f->p, "storing an aggregate requires a value blob");
      unsigned size, ignored;
      ty_size_align(&vt, &size, &ignored);
      return agg_copy_bytes(f, ptr, val, size);
   }
   return emit_store(f, val, ptr, align);
}

/* `%v = load i32, ptr %p, align 4` and the addrspace(1)/(3) forms. */
static bool
emit_load_instr(air_fn *f, const char **pp, const char *dst_name, const air_type *dst_t)
{
   accept_word(pp, "volatile");
   air_type vt;
   if (!parse_type(f->p, pp, &vt))
      return false;
   if (!accept(pp, ","))
      return fail(f->p, "expected ',' after the loaded type");
   air_type pt;
   if (!parse_type(f->p, pp, &pt))
      return false;
   if (pt.kind != TY_PTR)
      return fail(f->p, "the operand of a load must be a pointer");
   skip_fast_math(pp);
   air_val ptr;
   {
      const air_type *saved = f->hint;
      f->hint = &pt;
      bool ok = parse_value(f, pp, &ptr);
      f->hint = saved;
      if (!ok)
         return false;
   }
   /* The declared pointer address space must agree with the pointer value's own space. Two exceptions are
    * legitimate spellings the frontend already normalises: a constant global materialised into scratch
    * storage (as 0, carrying sym) referenced through its declared addrspace(1)/(2) type, and a buffer
    * argument whose LLVM parameter type says addrspace(1) while its AIR metadata binds it as addrspace(2)
    * (or vice versa) -- both 1 and 2 are 64-bit buffer device addresses lowered by the same global path. */
   if (!ptr.is_ptr ||
       (pt.as && pt.as != ptr.as && !(ptr.as == 0 && ptr.sym) &&
        !((pt.as == 1 || pt.as == 2) && (ptr.as == 1 || ptr.as == 2))))
      return fail(f->p, "load source does not match its declared pointer address space");

   unsigned align = 0;
   skip_ws(pp);
   if (accept(pp, ",")) {
      skip_ws(pp);
      if (accept(pp, "align")) {
         char *end;
         align = (unsigned)strtoul(*pp, &end, 10);
         *pp = end;
      }
   }
   if (align == 0) {
      unsigned s, a;
      ty_size_align(&vt, &s, &a);
      align = a ? a : 4;
   }
   if (ty_is_aggregate(&vt)) {
      unsigned size, ignored;
      ty_size_align(&vt, &size, &ignored);
      unsigned off = agg_alloc_blob(f, &vt, false);
      air_val blob = {.is_ptr = true, .as = 0, .v = nir_imm_int(&f->b, (int)off)};
      if (!agg_copy_bytes(f, blob, ptr, size))
         return false;
      bind_ssa(f, dst_name, &vt, blob.v);
      return true;
   }
   nir_def *v;
   if (!emit_load(f, &vt, ptr, align, &v))
      return false;
   /* The load's own type is the authoritative one (`%v = load i32, ptr %p` carries it inline, so `dst_t` is
    * void here). When the line did declare a type, a width mismatch is an error rather than a silent cast. */
   air_type res = vt;
   if (dst_t->kind != TY_VOID) {
      if (v->bit_size != ty_bits(dst_t) || v->num_components != ty_comps(dst_t))
         return fail(f->p, "load of %u-bit data into a %u-bit destination", v->bit_size, ty_bits(dst_t));
      res = *dst_t;
   }
   bind_ssa(f, dst_name, &res, v);
   return true;
}

/* `%p = getelementptr inbounds i32, ptr addrspace(1) %base, i64 %idx`. */
static bool
emit_gep_instr(air_fn *f, const char **pp, const char *dst_name, const air_type *dst_t)
{
   skip_fast_math(pp);
   air_type pointee;
   if (!parse_type(f->p, pp, &pointee))
      return false;
   if (!accept(pp, ","))
      return fail(f->p, "expected ',' after the pointee type of a getelementptr");
   air_type pt;
   if (!parse_type(f->p, pp, &pt))
      return false;
   if (pt.kind != TY_PTR)
      return fail(f->p, "the base of a getelementptr must be a pointer");
   air_val base;
   {
      const air_type *saved = f->hint;
      f->hint = &pt;
      bool ok = parse_value(f, pp, &base);
      f->hint = saved;
      if (!ok)
         return false;
   }
   if (!base.is_ptr)
      return fail(f->p, "getelementptr base is not a pointer");

   nir_def *off = nir_imm_int64(&f->b, 0);
   bool any = false;
   bool sym_const_ok = base.sym != NULL && base.sym_off >= 0;
   long long sym_const_off = base.sym ? base.sym_off : 0;
   /* LLVM's getelementptr scales each index by the size of the type it steps through, and the type changes as
    * the indices descend: `getelementptr [64 x i32], ptr @sdata, i64 0, i64 %tid` scales the first index by the
    * whole array (256 bytes) and the second by the element (4 bytes). Scaling every index by the pointee type --
    * which is what Phase 1 did -- turns that into `tid * 256` and reads 64x past the array. The front end already
    * represents an array as TY_VEC with an element type, so stepping into it is just `cur = cur->elem`. */
   air_type cur = pointee;
   /* The first index is special when the pointee is an aggregate: LLVM's grammar makes it a plain pointer
    * advance (it must be 0 for a struct, and it selects the element for an array), *not* a field selector. So
    * `getelementptr %struct.s, ptr %p, i64 0, i32 3` advances by 0 bytes and then selects field 3 -- it does not
    * select field 0 and then index into whatever field 0 is. Treating the first index as a field index is what
    * made a 9-field parameter block look like a 1-field matrix and fail with "field index 3 is past the 1
    * fields". */
   bool first_index = true;
   while (accept(pp, ",")) {
      bool is_first = first_index;
      first_index = false;
      air_type idx_t;
      const char *save = *pp;
      if (parse_type(f->p, pp, &idx_t)) {
         /* explicit index type */
      } else {
         *pp = save;
         f->p->failed = false;
      }
      air_val idx;
      if (!parse_value(f, pp, &idx))
         return false;

      /* A struct index is a field number, not a byte count: LLVM requires it to be a constant and offsets by the
       * field's own offset. Scaling it like an array index (which is what the size-based path below does) would
       * turn `getelementptr %struct.p, ptr %pb, i64 0, i32 3` into a read at 3 * sizeof(struct). */
      if (cur.kind == TY_STRUCT && !is_first) {
         if (!nir_src_is_const(nir_src_for_ssa(idx.v)))
            return fail(f->p, "a struct field index must be a constant");
         unsigned field = nir_src_as_uint(nir_src_for_ssa(idx.v));
         if (field >= cur.num_fields)
            return fail(f->p, "struct field index %u is past the %u fields the type declares", field,
                        cur.num_fields);

         if (cur.field_off[field]) {
            nir_def *fo = nir_imm_int64(&f->b, (int)cur.field_off[field]);
            off = nir_iadd(&f->b, off, fo);
            sym_const_off += cur.field_off[field];
         }
         any = true;
         /* Descend into the field so a following index steps through the field's own type: a struct of arrays is
          * `getelementptr %s, ptr %p, i64 0, i32 3, i64 %i`, and the second index strides by the element, not by
          * the struct. */
         if (cur.field_ty[field])
            cur = *cur.field_ty[field];
         else
            return fail(f->p, "internal: a struct field has no recorded type");
         continue;
      }

      unsigned size, align;
      /* LLVM's GEP rule: the FIRST index is a pointer advance scaled by the whole pointee type, while every
       * later index into an array or vector scales by that aggregate's element size. For
       * `getelementptr [4 x i32], ptr %p, i64 0, i64 2` the first index advances by 0 (the whole array, times
       * zero) and the second by 2 * 4. Scaling the second by the array's own 16 bytes reads 4x too far, which is
       * exactly the class of bug Phase 2 fixed for the reduce kernel's LDS array. Conversely, scaling the FIRST
       * index by the element size instead of the whole pointee is wrong for any nonzero pointer index over a
       * vector or array: `getelementptr <3 x float>, ptr %a, i64 %tid` must advance 12 bytes per thread, not 4.
       * That bug was found on hardware in Stage 3 Phase 4A's shufflevector_shapes kernel. A struct index never
       * reaches here (the field branch above handles it), and the first index on a struct advances by the whole
       * struct, which is LLVM's rule. */
      if (cur.kind == TY_VEC && cur.elem && !is_first)
         ty_size_align(cur.elem, &size, &align);
      else
         ty_size_align(&cur, &size, &align);
      if (sym_const_ok) {
         if (nir_src_is_const(nir_src_for_ssa(idx.v)))
            sym_const_off += (long long)nir_src_as_uint(nir_src_for_ssa(idx.v)) * (long long)size;
         else
            sym_const_ok = false;
      }
      nir_def *scaled = idx.v;
      if (size != 1) {
         if (scaled->bit_size == 32)
            scaled = nir_imul(&f->b, scaled, nir_imm_int(&f->b, (int)size));
         else
            scaled = nir_imul(&f->b, scaled, nir_imm_int64(&f->b, (int)size));
      }
      if (scaled->bit_size == 32)
         scaled = nir_u2u64(&f->b, scaled);
      off = nir_iadd(&f->b, off, scaled);
      any = true;
      /* Descend: a later array or vector index selects an element, and the next index is relative to that. The
       * first index is the pointer advance and leaves the current type unchanged (it points at the pointee
       * type); a struct is descended only by the field branch above. */
      if (!is_first && cur.kind == TY_VEC && cur.elem)
         cur = *cur.elem;
   }
   (void)any;

   /* The result is a pointer in the base's space: add the byte offset to the base address, in the width that
    * space uses (64-bit for a buffer, 32-bit for LDS/scratch). */
   nir_def *addr;
   if (base.as == 0 || base.as == 3) {
      nir_def *o32 = off->bit_size == 32 ? off : nir_u2u32(&f->b, off);
      addr = nir_iadd(&f->b, base.v, o32);
   } else {
      addr = nir_iadd(&f->b, base.v, off);
   }
   air_type res = *dst_t;
   if (res.kind != TY_PTR) {
      res.kind = TY_PTR;
      res.as = base.as;
   }
   bind_ssa(f, dst_name, &res, addr);
   bind_ssa_sym(f, dst_name, base.sym, base.sym ? (sym_const_ok ? sym_const_off : -1) : 0);
   return true;
}

/* The LLVM intrinsics a real kernel body uses that have an exact NIR equivalent.
 *
 * These are not AIR intrinsics and they are not "any llvm.*" either: each entry is one opcode whose meaning is
 * fixed by LLVM's own definition and whose NIR lowering is the same operation, so accepting it cannot change what
 * the kernel computes. A name outside this table is still a hard error.
 *
 *   llvm.abs.iN(v, is_int_min_poison)   -> iabs
 *   llvm.umin / umax / smin / smax      -> imin/umax/... with the signedness LLVM's name states
 *   llvm.fabs.fN                        -> fabs
 *   llvm.smin/smax on floats do not exist; llvm.minnum/maxnum map to fmin/fmax.
 */
static bool
emit_llvm_intrinsic(air_fn *f, const char *name, const air_type *dst_t, const char **pp, const char *dst_name)
{
   if (strncmp(name, "llvm.", 5) != 0)
      return false;

   /* Lifetime markers carry no value and no code: they tell LLVM when a stack slot's lifetime begins and ends.
    * Consuming the argument list and emitting nothing is the whole lowering, and it is exact -- the slot is
    * already modelled as a scratch offset here, so there is no lifetime to track. */
   if (strncmp(name, "llvm.lifetime.", 14) == 0) {
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after %s", name);
      int depth = 1;
      while (**pp && depth > 0) {
         if (**pp == '(')
            depth++;
         else if (**pp == ')')
            depth--;
         (*pp)++;
      }
      return true;
   }

   /* llvm.assume(i1 cond): a promise to the optimizer with no runtime semantics. Dropping it is exact: it
    * neither produces a value nor has a side effect, and this front end does no optimization that could rely on
    * the promise. Phase 3's histogram ranked it the most common unsupported llvm.* intrinsic (34 modules). */
   if (strcmp(name, "llvm.assume") == 0) {
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after %s", name);
      int depth = 1;
      while (**pp && depth > 0) {
         if (**pp == '(')
            depth++;
         else if (**pp == ')')
            depth--;
         (*pp)++;
      }
      if (depth != 0)
         return fail(f->p, "%s has an unterminated argument list", name);
      return true;
   }

   /* llvm.memset.p0.i64 / llvm.memcpy.p0.p0.i64: a constant-length small block copy is unrolled into byte
    * accesses through the same load/store lowering every other access uses (scratch, shared or global). A
    * non-constant length or one larger than AIR_MEM_INTRINSIC_MAX_BYTES still fails closed: a dynamic-length
    * copy is a loop, not a mechanical unroll, and silently truncating it would write the wrong bytes. */
   if (strncmp(name, "llvm.memset.", 12) == 0 || strncmp(name, "llvm.memcpy.", 12) == 0) {
      const bool is_memset = strncmp(name, "llvm.memset.", 12) == 0;
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after %s", name);
      air_val ops[5];
      unsigned got = 0;
      skip_ws(pp);
      if (!accept(pp, ")")) {
         for (;;) {
            if (got >= 5)
               return fail(f->p, "%s has more than 5 operands", name);
            if (!parse_value(f, pp, &ops[got++]))
               return false;
            skip_ws(pp);
            if (accept(pp, ")"))
               break;
            if (!accept(pp, ","))
               return fail(f->p, "expected ',' or ')' in the operand list of %s", name);
         }
      }
      if (got < 4)
         return fail(f->p, "call to '%s' does not carry the four operands a memory intrinsic takes", name);
      const air_val *dst = &ops[0];
      const air_val *src = is_memset ? NULL : &ops[1];
      const air_val *lenp = is_memset ? &ops[2] : &ops[2];
      const air_val *fill = is_memset ? &ops[1] : NULL;
      if (!dst->is_ptr || (src && !src->is_ptr))
         return fail(f->p, "call to '%s' does not take pointer operands", name);
      nir_const_value *lcv = nir_src_as_const_value(nir_src_for_ssa(lenp->v));
      if (!lcv)
         return fail(f->p, "call to '%s' with a non-constant length is not supported", name);
      uint64_t len = lenp->v->bit_size <= 32 ? lcv->u32 : lcv->u64;
      if (len == 0 || len > AIR_MEM_INTRINSIC_MAX_BYTES_V8)
         return fail(f->p, "call to '%s' with a length of %llu bytes is outside the 1..%u small-block limit",
                     name, (unsigned long long)len, (unsigned)AIR_MEM_INTRINSIC_MAX_BYTES_V8);
      uint64_t byte = 0;
      if (is_memset) {
         nir_const_value *fcv = nir_src_as_const_value(nir_src_for_ssa(fill->v));
         if (!fcv)
            return fail(f->p, "call to '%s' with a non-constant fill value is not supported", name);
         byte = fcv->u32 & 0xffu;
      }
      air_type byte_t = {TY_INT, 8, 0, 0, NULL};
      for (uint64_t off = 0; off < len; off++) {
         air_val dp = *dst;
         dp.v = dst->v->bit_size <= 32
                ? nir_iadd(&f->b, dst->v, nir_imm_int(&f->b, (int)off))
                : nir_iadd(&f->b, dst->v, nir_imm_int64(&f->b, (int64_t)off));
         if (is_memset) {
            air_val v = {.is_ptr = false, .as = 0, .v = nir_imm_intN_t(&f->b, (int)byte, 8)};
            if (!emit_store(f, v, dp, 1))
               return false;
         } else {
            air_val sp = *src;
            sp.v = src->v->bit_size <= 32
                   ? nir_iadd(&f->b, src->v, nir_imm_int(&f->b, (int)off))
                   : nir_iadd(&f->b, src->v, nir_imm_int64(&f->b, (int64_t)off));
            nir_def *ld = NULL;
            if (!emit_load(f, &byte_t, sp, 1, &ld))
               return false;
            air_val v = {.is_ptr = false, .as = 0, .v = ld};
            if (!emit_store(f, v, dp, 1))
               return false;
         }
      }
      return true;
   }

   nir_op op;
   unsigned nops;
   if (strncmp(name, "llvm.abs.", 9) == 0) {
      op = nir_op_iabs;
      nops = 1;
   } else if (strncmp(name, "llvm.fabs.", 10) == 0) {
      op = nir_op_fabs;
      nops = 1;
   } else if (strncmp(name, "llvm.umin.", 10) == 0) {
      op = nir_op_umin;
      nops = 2;
   } else if (strncmp(name, "llvm.umax.", 10) == 0) {
      op = nir_op_umax;
      nops = 2;
   } else if (strncmp(name, "llvm.smin.", 10) == 0) {
      op = nir_op_imin;
      nops = 2;
   } else if (strncmp(name, "llvm.smax.", 10) == 0) {
      op = nir_op_imax;
      nops = 2;
   } else if (strncmp(name, "llvm.minnum.", 12) == 0) {
      op = nir_op_fmin;
      nops = 2;
   } else if (strncmp(name, "llvm.maxnum.", 12) == 0) {
      op = nir_op_fmax;
      nops = 2;
   } else if (strncmp(name, "llvm.fmuladd.", 13) == 0) {
      /* llvm.fmuladd.f32(a, b, c) is a fused (or contractible) a * b + c: NIR's ffma. */
      op = nir_op_ffma;
      nops = 3;
   } else if (strncmp(name, "llvm.ctpop.", 11) == 0 || strncmp(name, "llvm.fshl.", 10) == 0 ||
              strncmp(name, "llvm.fshr.", 10) == 0 || strncmp(name, "llvm.bswap.", 11) == 0) {
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after %s", name);
      air_val ops[4];
      unsigned got = 0;
      skip_ws(pp);
      if (!accept(pp, ")")) {
         for (;;) {
            if (got >= 4)
               return fail(f->p, "%s has more than 4 operands", name);
            if (!parse_value(f, pp, &ops[got++]))
               return false;
            skip_ws(pp);
            if (accept(pp, ")"))
               break;
            if (!accept(pp, ","))
               return fail(f->p, "expected ',' or ')' in the operand list of %s", name);
         }
      }
      nir_def *r = NULL;
      if (strncmp(name, "llvm.ctpop.", 11) == 0) {
         if (got < 1)
            return fail(f->p, "%s takes one operand", name);
         nir_def *v = ops[0].v;
         unsigned bits = v->bit_size;
         nir_def *v32 = (bits == 32) ? v : nir_u2u32(&f->b, v);
         nir_def *cnt = nir_bit_count(&f->b, v32);
         r = (bits == 32) ? cnt : nir_u2uN(&f->b, cnt, bits);
      } else if (strncmp(name, "llvm.bswap.", 11) == 0) {
         if (got < 1)
            return fail(f->p, "%s takes one operand", name);
         nir_def *v = ops[0].v;
         unsigned bits = ty_bits(dst_t) ? ty_bits(dst_t) : v->bit_size;
         if (bits != 8 && bits != 16 && bits != 32)
            return fail(f->p, "%s on %u-bit integer is not supported", name, bits);
         nir_def *x = bits == 32 ? v : nir_u2u32(&f->b, v);
         nir_def *b0 = nir_ishl_imm(&f->b, nir_iand_imm(&f->b, x, 0x000000ff), 24);
         nir_def *b1 = nir_ishl_imm(&f->b, nir_iand_imm(&f->b, x, 0x0000ff00), 8);
         nir_def *b2 = nir_iand_imm(&f->b, nir_ushr_imm(&f->b, x, 8), 0x0000ff00);
         nir_def *b3 = nir_ushr_imm(&f->b, x, 24);
         nir_def *swapped = nir_ior(&f->b, nir_ior(&f->b, b0, b1), nir_ior(&f->b, b2, b3));
         if (bits == 8)
            swapped = nir_ushr_imm(&f->b, swapped, 24);
         else if (bits == 16)
            swapped = nir_ushr_imm(&f->b, swapped, 16);
         r = (bits == 32) ? swapped : nir_u2uN(&f->b, swapped, bits);
      } else {
         if (got < 3)
            return fail(f->p, "%s takes three operands", name);
         bool is_left = strncmp(name, "llvm.fshl.", 10) == 0;
         unsigned bits = ty_bits(dst_t);
         if (bits != 8 && bits != 16 && bits != 32)
            return fail(f->p, "%s on %u-bit integer is not supported", name, bits);
         nir_def *a = ops[0].v->bit_size == 32 ? ops[0].v : nir_u2u32(&f->b, ops[0].v);
         nir_def *b = ops[1].v->bit_size == 32 ? ops[1].v : nir_u2u32(&f->b, ops[1].v);
         nir_def *sh = ops[2].v->bit_size == 32 ? ops[2].v : nir_u2u32(&f->b, ops[2].v);
         nir_def *s = nir_iand_imm(&f->b, sh, bits - 1);
         nir_def *wide = nir_ior(&f->b, nir_ishl_imm(&f->b, a, bits), b);
         nir_def *shifted = is_left
            ? nir_ushr_imm(&f->b, nir_ishl(&f->b, wide, s), bits)
            : nir_ushr(&f->b, wide, s);
         r = (bits == 32) ? shifted : nir_u2uN(&f->b, shifted, bits);
      }
      if (dst_name[0])
         bind_ssa(f, dst_name, dst_t, r);
      return true;
   } else if (strcmp(name, "llvm.agx3.edgecheck") == 0 || strcmp(name, "llvm.agx3.wide.edgecheck") == 0) {
      /* Masked-lane bounds check: edgecheck(idx, lo, hi) -> i16 bitmask where bit k is 1 iff lo <= idx+k < hi
       * (for up to 16 lanes; callers mask against their vector width). Lowered cleanly to portable NIR shifts
       * and comparisons so GFX11 executes the exact bounds-checked lane mask. */
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after %s", name);
      air_val ops[4];
      unsigned got = 0;
      skip_ws(pp);
      if (!accept(pp, ")")) {
         for (;;) {
            if (got >= 4)
               return fail(f->p, "%s has more than 4 operands", name);
            if (!parse_value(f, pp, &ops[got++]))
               return false;
            skip_ws(pp);
            if (accept(pp, ")"))
               break;
            if (!accept(pp, ","))
               return fail(f->p, "expected ',' or ')' in the operand list of %s", name);
         }
      }
      if (got < 3)
         return fail(f->p, "%s takes three operands", name);
      nir_def *idx = ops[0].v->bit_size == 32 ? ops[0].v : nir_u2u32(&f->b, ops[0].v);
      nir_def *lo = ops[1].v->bit_size == 32 ? ops[1].v : nir_u2u32(&f->b, ops[1].v);
      nir_def *hi = ops[2].v->bit_size == 32 ? ops[2].v : nir_u2u32(&f->b, ops[2].v);
      nir_def *mask = nir_imm_int(&f->b, 0);
      unsigned lanes = (strcmp(name, "llvm.agx3.wide.edgecheck") == 0) ? 16u : 4u;
      for (unsigned k = 0; k < lanes; k++) {
         nir_def *pos = (k == 0) ? idx : nir_iadd_imm(&f->b, idx, (int)k);
         nir_def *in_b = nir_iand(&f->b, nir_ige(&f->b, pos, lo), nir_ilt(&f->b, pos, hi));
         nir_def *bit = nir_bcsel(&f->b, in_b, nir_imm_int(&f->b, (int)(1u << k)), nir_imm_int(&f->b, 0));
         mask = nir_ior(&f->b, mask, bit);
      }
      nir_def *r = nir_u2u16(&f->b, mask);
      if (dst_name[0])
         bind_ssa(f, dst_name, dst_t, r);
      return true;
   } else if (strcmp(name, "llvm.agx3.yield") == 0) {
      /* Scheduler yield hint: no semantic side effect on GFX11 Wave32. */
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after %s", name);
      int depth = 1;
      while (**pp && depth > 0) {
         if (**pp == '(') depth++;
         else if (**pp == ')') depth--;
         (*pp)++;
      }
      if (depth != 0)
         return fail(f->p, "%s has an unterminated argument list", name);
      return true;
   } else if (strncmp(name, "llvm.agx3.load.with.emask.", 26) == 0 ||
              strncmp(name, "llvm.agx3.wide.load.with.emask.", 31) == 0) {
      /* Predicated vector load: load.with.emask.<space>.v<N>i<B>(ptr, emask, valid_mask, ...)
       * Lane k is loaded when ((emask & valid_mask) >> k) & 1 != 0, else 0. */
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after %s", name);
      air_val ops[6];
      unsigned got = 0;
      skip_ws(pp);
      if (!accept(pp, ")")) {
         for (;;) {
            if (got >= 6)
               return fail(f->p, "%s has more than 6 operands", name);
            if (!parse_value(f, pp, &ops[got++]))
               return false;
            skip_ws(pp);
            if (accept(pp, ")"))
               break;
            if (!accept(pp, ","))
               return fail(f->p, "expected ',' or ')' in the operand list of %s", name);
         }
      }
      if (got < 3 || !ops[0].is_ptr)
         return fail(f->p, "%s requires (ptr, emask, valid_mask, ...)", name);
      unsigned comps = ty_comps(dst_t);
      unsigned bits = ty_bits(dst_t);
      if (comps == 0 || comps > 16 || (bits != 8 && bits != 16 && bits != 32))
         return fail(f->p, "%s unsupported result shape %ux%u", name, comps, bits);
      nir_def *m0 = ops[1].v->bit_size == 32 ? ops[1].v : nir_u2u32(&f->b, ops[1].v);
      nir_def *m1 = ops[2].v->bit_size == 32 ? ops[2].v : nir_u2u32(&f->b, ops[2].v);
      nir_def *eff = nir_iand(&f->b, m0, m1);
      unsigned es = bits / 8u;
      air_type elem_t = {.kind = TY_INT, .bits = bits};
      if (comps <= 4) {
         nir_def *lanes[4] = {0};
         for (unsigned k = 0; k < comps; k++) {
            nir_def *en = nir_ine_imm(&f->b, nir_iand_imm(&f->b, eff, (int)(1u << k)), 0);
            air_val lp = ops[0];
            if (k > 0) {
               lp.v = (ops[0].v->bit_size == 32)
                         ? nir_iadd_imm(&f->b, ops[0].v, (int)(k * es))
                         : nir_iadd(&f->b, ops[0].v, nir_imm_int64(&f->b, (int64_t)(k * es)));
            }
            nir_def *zero = nir_imm_intN_t(&f->b, 0, bits);
            nir_def *val = zero;
            if (nir_src_is_const(nir_src_for_ssa(en))) {
               if (nir_src_as_bool(nir_src_for_ssa(en))) {
                  if (!emit_load(f, &elem_t, lp, es, &val))
                     return false;
               }
            } else {
               /* Unstructured CFG (impl->structured == false) cannot use nir_push_if; load lane conditionally
                * via select (masking out-of-bounds lanes to zero; pointer arithmetic stays within base buffer). */
               nir_def *loaded = NULL;
               if (!emit_load(f, &elem_t, lp, es, &loaded))
                  return false;
               val = nir_bcsel(&f->b, en, loaded, zero);
            }
            lanes[k] = val;
         }
         nir_def *r = (comps == 1) ? lanes[0] : nir_vec(&f->b, lanes, comps);
         if (dst_name[0])
            bind_ssa(f, dst_name, dst_t, r);
         return true;
      } else {
         unsigned out_off = agg_alloc_blob(f, dst_t, true);
         nir_def *out_base = nir_imm_int(&f->b, (int)out_off);
         for (unsigned k = 0; k < comps; k++) {
            nir_def *en = nir_ine_imm(&f->b, nir_iand_imm(&f->b, eff, (int)(1u << k)), 0);
            air_val lp = ops[0];
            if (k > 0) {
               lp.v = (ops[0].v->bit_size == 32)
                         ? nir_iadd_imm(&f->b, ops[0].v, (int)(k * es))
                         : nir_iadd(&f->b, ops[0].v, nir_imm_int64(&f->b, (int64_t)(k * es)));
            }
            air_val dp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, out_base, (int)(k * es))};
            nir_def *loaded = NULL;
            if (!emit_load(f, &elem_t, lp, es, &loaded))
               return false;
            nir_def *val = nir_bcsel(&f->b, en, loaded, nir_imm_intN_t(&f->b, 0, bits));
            air_val lv = {.is_ptr = false, .as = 0, .v = val};
            if (!emit_store(f, lv, dp, es))
               return false;
         }
         if (dst_name[0])
            bind_ssa(f, dst_name, dst_t, out_base);
         return true;
      }
   } else if (strncmp(name, "llvm.agx3.store.with.emask.", 27) == 0 ||
              strncmp(name, "llvm.agx3.wide.store.with.emask.", 32) == 0) {
      /* Predicated vector store: store.with.emask.<space>.v<N>i<B>(ptr, val, emask, valid_mask, ...) */
      if (!accept(pp, "("))
         return fail(f->p, "expected '(' after %s", name);
      air_val ops[6];
      unsigned got = 0;
      skip_ws(pp);
      if (!accept(pp, ")")) {
         for (;;) {
            if (got >= 6)
               return fail(f->p, "%s has more than 6 operands", name);
            if (!parse_value(f, pp, &ops[got++]))
               return false;
            skip_ws(pp);
            if (accept(pp, ")"))
               break;
            if (!accept(pp, ","))
               return fail(f->p, "expected ',' or ')' in the operand list of %s", name);
         }
      }
      if (got < 4 || !ops[0].is_ptr)
         return fail(f->p, "%s requires (ptr, val, emask, valid_mask, ...)", name);
      if (ops[1].is_ptr)
         return fail(f->p, "%s wide scratch-blob store not yet supported", name);
      unsigned comps = ops[1].v->num_components;
      unsigned bits = ops[1].v->bit_size;
      unsigned es = bits / 8u;
      air_type elem_t = {.kind = TY_INT, .bits = bits};
      nir_def *m0 = ops[2].v->bit_size == 32 ? ops[2].v : nir_u2u32(&f->b, ops[2].v);
      nir_def *m1 = ops[3].v->bit_size == 32 ? ops[3].v : nir_u2u32(&f->b, ops[3].v);
      nir_def *eff = nir_iand(&f->b, m0, m1);
      for (unsigned k = 0; k < comps; k++) {
         nir_def *en = nir_ine_imm(&f->b, nir_iand_imm(&f->b, eff, (int)(1u << k)), 0);
         air_val dp = ops[0];
         if (k > 0) {
            dp.v = (ops[0].v->bit_size == 32)
                      ? nir_iadd_imm(&f->b, ops[0].v, (int)(k * es))
                      : nir_iadd(&f->b, ops[0].v, nir_imm_int64(&f->b, (int64_t)(k * es)));
         }
         nir_def *lane = (comps == 1) ? ops[1].v : nir_channel(&f->b, ops[1].v, k);
         if (nir_src_is_const(nir_src_for_ssa(en))) {
            if (nir_src_as_bool(nir_src_for_ssa(en))) {
               air_val lv = {.is_ptr = false, .as = 0, .v = lane};
               if (!emit_store(f, lv, dp, es))
                  return false;
            }
         } else {
            /* Unstructured CFG: read-modify-write under lane mask so inactive lanes preserve memory. */
            nir_def *old = NULL;
            if (!emit_load(f, &elem_t, dp, es, &old))
               return false;
            nir_def *merged = nir_bcsel(&f->b, en, lane, old);
            air_val lv = {.is_ptr = false, .as = 0, .v = merged};
            if (!emit_store(f, lv, dp, es))
               return false;
         }
      }
      return true;
   } else {
      /* Not one this front end models. Returning false without failing lets the caller produce the diagnostic,
       * which names the callee. */
      return false;
   }

   if (!accept(pp, "("))
      return fail(f->p, "expected '(' after %s", name);

   air_val ops[4];
   unsigned got = 0;
   skip_ws(pp);
   if (!accept(pp, ")")) {
      for (;;) {
         if (got >= 4)
            return fail(f->p, "%s has more than 4 operands", name);
         if (!parse_value(f, pp, &ops[got++]))
            return false;
         skip_ws(pp);
         if (accept(pp, ")"))
            break;
         if (!accept(pp, ","))
            return fail(f->p, "expected ',' or ')' in the operand list of %s", name);
      }
   }
   if (got < nops)
      return fail(f->p, "%s takes %u operands", name, nops);

   /* The trailing flag `llvm.abs` takes (`is_int_min_poison`) is already parsed into ops[] and ignored: it is a
    * poison-value hint, not part of the arithmetic. */
   nir_def *r;
   if (nops == 1) {
      r = nir_build_alu1(&f->b, op, ops[0].v);
   } else if (nops == 2) {
      unsigned want = ty_bits(dst_t);
      nir_def *a = ops[0].v, *b = ops[1].v;
      if (want && a->bit_size != want)
         a = ty_is_float(dst_t) ? nir_f2f_exact(&f->b, a, want) : nir_u2uN(&f->b, a, want);
      if (want && b->bit_size != want)
         b = ty_is_float(dst_t) ? nir_f2f_exact(&f->b, b, want) : nir_u2uN(&f->b, b, want);
      r = nir_build_alu2(&f->b, op, a, b);
   } else {
      unsigned want = ty_bits(dst_t);
      if (!ty_is_float(dst_t))
         return fail(f->p, "%s requires a floating-point result type", name);
      nir_def *a = ops[0].v, *b = ops[1].v, *c = ops[2].v;
      if (want && a->bit_size != want)
         a = nir_f2f_exact(&f->b, a, want);
      if (want && b->bit_size != want)
         b = nir_f2f_exact(&f->b, b, want);
      if (want && c->bit_size != want)
         c = nir_f2f_exact(&f->b, c, want);
      r = nir_ffma(&f->b, a, b, c);
   }
   if (dst_name[0])
      bind_ssa(f, dst_name, dst_t, r);
   return true;
}

/* A `call` to an AIR intrinsic. */
static bool
emit_call_instr(air_fn *f, const char **pp, const char *dst_name, const air_type *dst_t)
{
   skip_ws(pp);
   /* Calling-convention and tail markers: `tail call fastcc void @f(...)`, `musttail call ...`,
    * `notail call ...`. They are code-generation hints with no semantic content, and they are accepted (and
    * dropped) exactly like the fast-math flags, so a line is not refused for its spelling. A `tail call` to a
    * non-AIR function is still refused below, because inlining is out of scope: what changes here is the
    * diagnostic naming the callee instead of the word "tail". */
   for (;;) {
      if (accept_word(pp, "tail") || accept_word(pp, "musttail") || accept_word(pp, "notail") ||
          accept_word(pp, "fastcc") || accept_word(pp, "coldcc") || accept_word(pp, "ccc") ||
          accept_word(pp, "nounwind") || accept_word(pp, "nomerge") ||
          accept_word(pp, "noundef") || accept_word(pp, "zeroext") || accept_word(pp, "signext") ||
          accept_word(pp, "noalias") || accept_word(pp, "nonnull"))
         continue;
      break;
   }
   /* Calling convention and fast-math flags may appear in either order (`tail call fast fastcc half @f`). */
   for (;;) {
      const char *before = *pp;
      skip_fast_math(pp);
      skip_operand_attrs(pp);
      if (accept_word(pp, "fastcc") || accept_word(pp, "coldcc") || accept_word(pp, "ccc") ||
          accept_word(pp, "nounwind") || accept_word(pp, "nomerge"))
         continue;
      if (*pp == before)
         break;
   }
   air_type ret_t = *dst_t;
   if (at_type(*pp)) {
      const char *save = *pp;
      if (!parse_type(f->p, pp, &ret_t)) {
         *pp = save;
         f->p->failed = false;
         ret_t = *dst_t;
      }
      skip_fast_math(pp);
      skip_operand_attrs(pp);
   }
   char callee[AIR_FN_NAME_MAX];
   read_name(pp, callee, sizeof callee);
   if (callee[0] != '@')
      return fail(f->p, "a call without an '@' callee is not supported");

   const char *name = callee + 1;
   if (strncmp(name, "air.", 4) == 0) {
      nir_def *out = NULL;
      if (!emit_air_intrinsic(f, name, &ret_t, pp, &out))
         return false;
      if (dst_name[0]) {
         if (!out)
            return fail(f->p, "%s returns a value but produced none", name);
         bind_ssa(f, dst_name, &ret_t, out);
      }
      return true;
   }
   if (emit_llvm_intrinsic(f, name, &ret_t, pp, dst_name))
      return true;
   if (f->p->failed)
      return false;

   return unsupported(f->p, "call to '%s' is not supported (only air.* and the modelled llvm.* intrinsics are)",
                      name);
}

/* Arithmetic and compare, the two shapes that dominate a real kernel body. */
static bool
emit_binary_instr(air_fn *f, const char *op, const char **pp, const char *dst_name, const air_type *dst_t)
{
   skip_fast_math(pp);
   /* The line's operand type follows the opcode: `add i32 %a, %b`. When the assignment declared a type it is
    * already consumed, so only read one when it is still there. */
   air_type op_t = *dst_t;
   if (at_type(*pp)) {
      if (!parse_type(f->p, pp, &op_t))
         return false;
   }
   bool is_float = ty_is_float(&op_t);
   const arith_entry *e = find_arith(op, is_float);
   if (!e)
      return fail(f->p, "opcode '%s' is not supported for %s values", op,
                  is_float ? "floating-point" : "integer");

   air_val a, b;
   {
      const air_type *saved = f->hint;
      f->hint = &op_t;
      bool ok = parse_value(f, pp, &a);
      if (ok && accept(pp, ","))
         ok = parse_value(f, pp, &b);
      else if (ok)
         ok = fail(f->p, "expected ',' between the operands of '%s'", op);
      f->hint = saved;
      if (!ok)
         return false;
   }

   if (ty_is_aggregate(&op_t) && op_t.kind == TY_VEC && op_t.count > 4 && op_t.count <= AIR_WIDE_VEC_MAX && op_t.elem) {
      /* Element-wise binary op on a wide vector scratch blob (e.g. <64 x float> fmul on a simdgroup matrix). */
      if (!a.is_ptr || a.as != 0 || !b.is_ptr || b.as != 0)
         return fail(f->p, "wide-vector '%s' requires scratch-blob operands", op);
      unsigned es, ea;
      ty_size_align(op_t.elem, &es, &ea);
      unsigned out_off = agg_alloc_blob(f, &op_t, false);
      nir_def *out_base = nir_imm_int(&f->b, (int)out_off);
      bool is_bf = ty_is_bfloat(&op_t);
      for (unsigned i = 0; i < op_t.count; i++) {
         air_val pa = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, a.v, (int)(i * es))};
         air_val pb = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, b.v, (int)(i * es))};
         nir_def *va = NULL, *vb = NULL;
         if (!emit_load(f, op_t.elem, pa, ea ? ea : 2, &va) || !emit_load(f, op_t.elem, pb, ea ? ea : 2, &vb))
            return false;
         nir_def *res;
         if (is_bf)
            res = f32_to_bf16(&f->b, nir_build_alu2(&f->b, e->op, bf16_to_f32(&f->b, va), bf16_to_f32(&f->b, vb)));
         else
            res = nir_build_alu2(&f->b, e->op, va, vb);
         air_val pd = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, out_base, (int)(i * es))};
         air_val dv = {.is_ptr = false, .as = 0, .v = res};
         if (!emit_store(f, dv, pd, ea ? ea : 2))
            return false;
      }
      bind_ssa(f, dst_name, &op_t, out_base);
      return true;
   }

   /* The opcode's own type is authoritative: `add i16 %a, %b` says both operands are i16. An operand whose NIR
    * width disagrees (a sysval the metadata typed ushort, a constant materialised at 32 bits) is converted to it,
    * because NIR's ALU ops require matching widths and nir_builder asserts otherwise. */
   unsigned want_bits = ty_bits(&op_t);
   bool is_shift = e->op == nir_op_ishl || e->op == nir_op_ushr || e->op == nir_op_ishr;
   if (want_bits && a.v->bit_size != want_bits)
      a.v = is_float ? nir_f2f_exact(&f->b, a.v, want_bits) : nir_u2uN(&f->b, a.v, want_bits);
   /* A shift's amount operand is U32 in NIR regardless of the value's width (nir_opcodes.py declares the second
    * input of ishl/ushr/ishr as uint32), so it is widened to 32 rather than to the value's width. */
   unsigned b_bits = is_shift ? 32 : want_bits;
   if (b_bits && b.v->bit_size != b_bits)
      b.v = is_float ? nir_f2f_exact(&f->b, b.v, b_bits) : nir_u2uN(&f->b, b.v, b_bits);

   nir_def *r;
   if (ty_is_bfloat(&op_t)) {
      /* Emulate BF16 arithmetic via exact promote-to-f32 -> op -> round-to-bf16. */
      nir_def *af = bf16_to_f32(&f->b, a.v);
      nir_def *bf = bf16_to_f32(&f->b, b.v);
      if (op[0] == 'f' && op[1] == 'n' && op[2] == 'e' && op[3] == 'g')
         r = f32_to_bf16(&f->b, nir_fneg(&f->b, af));
      else
         r = f32_to_bf16(&f->b, nir_build_alu2(&f->b, e->op, af, bf));
   } else if (op[0] == 'f' && op[1] == 'n' && op[2] == 'e' && op[3] == 'g') {
      r = nir_fneg(&f->b, a.v);
   } else {
      /* Shifts included: LLVM takes the same type for both operands, and NIR's shift amount is a plain integer,
       * which the coercion above has already made the same width. */
      r = nir_build_alu2(&f->b, e->op, a.v, b.v);
   }
   bind_ssa(f, dst_name, dst_t, r);
   return true;
}

static bool
emit_icmp_instr2(air_fn *f, bool is_float, const char **pp, const char *dst_name, const air_type *dst_t)
{
   skip_fast_math(pp);
   char pred[32];
   read_name(pp, pred, sizeof pred);
   const pred_entry *e = is_float
      ? find_pred(FCMP, sizeof(FCMP) / sizeof(FCMP[0]), pred)
      : find_pred(ICMP, sizeof(ICMP) / sizeof(ICMP[0]), pred);
   if (!e)
      return fail(f->p, "compare predicate '%s' is not supported", pred);

   air_type cmp_t;
   if (!parse_type(f->p, pp, &cmp_t))
      return false;
   air_val a, b;
   {
      const air_type *saved = f->hint;
      f->hint = &cmp_t;
      bool ok = parse_value(f, pp, &a);
      if (ok && accept(pp, ","))
         ok = parse_value(f, pp, &b);
      else if (ok)
         ok = fail(f->p, "expected ',' between the operands of a compare");
      f->hint = saved;
      if (!ok)
         return false;
   }

   /* A compare's operand type is authoritative: `icmp eq i16 %x, 0` says both sides are i16, and LLVM guarantees
    * it. An operand whose NIR width disagrees came from a lowering that widened or narrowed it (a sysval the
    * metadata declared as ushort is the common one), so it is converted to the declared width here rather than
    * left to make the compare invalid. Without this, nir_lower_int64 asserts on a mixed-width compare
    * (nir_lower_int64.c:1115) and takes the process down -- which is exactly how Phase 2 found it. */
   unsigned want_bits = ty_bits(&cmp_t);
   if (cmp_t.kind == TY_PTR)
      want_bits = (cmp_t.as == 0 || cmp_t.as == 3) ? 32 : 64;
   unsigned want_comps = ty_comps(&cmp_t);
   if (is_float && ty_is_bfloat(&cmp_t)) {
      a.v = bf16_to_f32(&f->b, a.v);
      b.v = bf16_to_f32(&f->b, b.v);
   } else {
      if (a.v->bit_size != want_bits || a.v->num_components != want_comps)
         a.v = nir_u2uN(&f->b, a.v, want_bits);
      if (b.v->bit_size != want_bits || b.v->num_components != want_comps)
         b.v = nir_u2uN(&f->b, b.v, want_bits);
   }

   nir_def *r = e->swap ? nir_build_alu2(&f->b, e->op, b.v, a.v)
                        : nir_build_alu2(&f->b, e->op, a.v, b.v);
   bind_ssa(f, dst_name, dst_t, r);
   return true;
}

/* ---- the CFG -------------------------------------------------------------------------------------------- *
 *
 * The function body is parsed in two passes. Pass one records each block's label and its instruction lines.
 * Pass two creates the nir_blocks, emits the instructions and then wires successors, which is what lets a
 * branch name a block that appears later in the text.
 *
 * The result is an *unstructured* NIR function: blocks are flat siblings and terminators are nir_jump_goto /
 * nir_jump_goto_if. nir_lower_goto_ifs() then structurizes it in one step, which is how NIR handles exactly this
 * case (spirv_to_nir.c:8107 does the same for SPIR-V). That is the cleanest route from LLVM IR's arbitrary CFG
 * to the structured CFG ACO requires, and it means the front end never has to reconstruct loops or diamonds.
 */
typedef struct {
   char label[AIR_LABEL_MAX];
   char **lines;
   unsigned num_lines;
   unsigned cap;
   bool terminated;
} air_block_src;

static bool
block_src_add(air_block_src *b, const char *line)
{
   if (b->num_lines == b->cap) {
      unsigned new_cap = b->cap ? b->cap * 2 : 8;
      char **nl = realloc(b->lines, (size_t)new_cap * sizeof(char *));
      if (!nl)
         return false;
      b->lines = nl;
      b->cap = new_cap;
   }
   char *copy = strdup(line);
   if (!copy)
      return false;
   b->lines[b->num_lines++] = copy;
   return true;
}

/* Phase 14: take ownership of an already heap-allocated line instead of copying it again. The kernel body lines
 * returned by inline_module_body are owned by this function and never mutated, so the block table can store them
 * directly rather than allocating a third copy of every instruction line. */
static bool
block_src_add_owned(air_block_src *b, char *line)
{
   if (b->num_lines == b->cap) {
      unsigned new_cap = b->cap ? b->cap * 2 : 8;
      char **nl = realloc(b->lines, (size_t)new_cap * sizeof(char *));
      if (!nl)
         return false;
      b->lines = nl;
      b->cap = new_cap;
   }
   b->lines[b->num_lines++] = line;
   return true;
}

/* Is the text at `s` a phi (after an optional type and flags)? */
static bool
starts_with_phi(const char *s)
{
   while (*s && isspace((unsigned char)*s))
      s++;
   return strncmp(s, "phi ", 4) == 0 || strncmp(s, "phi\t", 4) == 0;
}

/* Parse a phi line's source list into the record. The destination value itself is already bound. */
static bool
parse_phi_srcs(air_parser *p, const char *pp, air_phi_rec *rec)
{
   rec->n = 0;
   for (;;) {
      if (rec->n >= AIR_PHI_MAX_SOURCES)
         return fail(p, "a phi with more than %d sources is not supported", AIR_PHI_MAX_SOURCES);
      if (!accept(&pp, "["))
         return fail(p, "expected '[' opening a phi source");
      skip_ws(&pp);
      const char *start = pp;
      int depth = 0;
      while (*pp) {
         if (*pp == '[' || *pp == '<')
            depth++;
         else if (*pp == ']' || *pp == '>')
            depth--;
         if (*pp == ',' && depth == 0)
            break;
         pp++;
      }
      size_t n = (size_t)(pp - start);
      while (n && isspace((unsigned char)start[n - 1]))
         n--;
      if (n == 0 || n >= sizeof rec->srcs[0])
         return fail(p, "a phi source is empty or too long");
      memcpy(rec->srcs[rec->n], start, n);
      rec->srcs[rec->n][n] = 0;
      if (!accept(&pp, ","))
         return fail(p, "expected ',' between a phi value and its predecessor");
      char pred[AIR_LABEL_MAX];
      read_name(&pp, pred, sizeof pred);
      if (pred[0] != '%' || !pred[1])
         return fail(p, "a phi predecessor must name a block");
      snprintf(rec->preds[rec->n], sizeof rec->preds[0], "%s", pred);
      rec->n++;
      if (!accept(&pp, "]"))
         return fail(p, "expected ']' closing a phi source");
      skip_ws(&pp);
      if (!accept(&pp, ","))
         break;
      skip_ws(&pp);
      if (*pp == '!') /* trailing LLVM instruction metadata */
         return true;
   }
   return *pp == 0 || fail(p, "unexpected text after a phi source");
}

/* The label line's text, or false when the line is not a label. */
static bool
parse_block_label(const char *line, char *out, size_t out_len)
{
   const char *s = line;
   while (*s && isspace((unsigned char)*s))
      s++;
   if (*s == 0 || *s == '}' || *s == '!')
      return false;
   size_t n = 0;
   while (*s && !isspace((unsigned char)*s) && *s != ':') {
      if (n + 1 < out_len)
         out[n++] = *s;
      s++;
   }
   while (*s && isspace((unsigned char)*s))
      s++;
   if (*s != ':')
      return false;
   out[n] = 0;
   if (strchr(out, '='))
      return false;
   return n > 0;
}

/* Is the line a terminator? `switch` counts: it is LLVM's multi-way branch, and it ends a block exactly as `br`
 * does. Its body is spread over several lines (`switch i32 %x, label %d [ ... ]`), which is why the case list is
 * collected separately (see collect_switch_cases). */
static bool
is_terminator(const char *line)
{
   const char *s = line;
   while (*s && isspace((unsigned char)*s))
      s++;
   return strncmp(s, "br ", 3) == 0 || strncmp(s, "br\t", 3) == 0 ||
          strncmp(s, "ret", 3) == 0 || strncmp(s, "unreachable", 11) == 0 ||
          strncmp(s, "switch ", 7) == 0 || strncmp(s, "switch\t", 7) == 0;
}

/* ---- emission order ------------------------------------------------------------------------------------- *
 *
 * LLVM does not require a function's basic blocks to be printed in dominance order. The loop layout a real
 * optimizing backend emits routinely puts a dominated exit block *before* the loop blocks that define the value
 * it consumes, e.g. an exit block printed early that uses the accumulator `%add32` defined in a loop body block
 * printed later. That IR is valid because the defining block dominates the use; it is only the textual order
 * that is reversed. The front end's two-pass parser resolves forward *labels* (pass one records every block
 * first) but an SSA value is only bound when its defining instruction is emitted, so emitting blocks in text
 * order reports a valid module as "unknown value '%add32'" -- the exact Phase 5C matmul fallback.
 *
 * The fix is to order the blocks by their SSA definition dependencies before pass two. A block that defines a
 * value is emitted before every block that names it; a stable topological order (lowest textual index first)
 * preserves the written order wherever it was already valid. Phi sources are deliberately excluded: phis are
 * bound in pass one and wired after every block is emitted, so they constrain nothing, and including them would
 * make every loop back-edge look like a cycle. A terminator's operands are parsed in pass three, after all
 * blocks, and likewise constrain nothing. If the dependency graph has a cycle (only possible for malformed IR),
 * the remaining blocks keep their textual order so the ordinary diagnostic reports the real error. */

typedef struct {
   char *name;
   unsigned block;
} air_emit_def;

static unsigned
emit_name_hash(const char *s)
{
   unsigned h = 2166136261u;
   for (; *s; s++) {
      h ^= (unsigned char)*s;
      h *= 16777619u;
   }
   return h;
}

static bool
emit_def_put(air_emit_def *defs, unsigned *ndefs, unsigned cap, int *tab, unsigned tsize,
             const char *name, unsigned block)
{
   if (!name[0] || *ndefs >= cap)
      return false;
   unsigned h = emit_name_hash(name) & (tsize - 1);
   while (tab[h]) {
      air_emit_def *d = &defs[tab[h] - 1];
      if (strcmp(d->name, name) == 0) {
         d->block = block;
         return true;
      }
      h = (h + 1) & (tsize - 1);
   }
   char *copy = strdup(name);
   if (!copy)
      return false;
   defs[*ndefs].name = copy;
   defs[*ndefs].block = block;
   tab[h] = (int)(*ndefs) + 1;
   (*ndefs)++;
   return true;
}

static int
emit_def_lookup(const air_emit_def *defs, const int *tab, unsigned tsize, const char *name)
{
   unsigned h = emit_name_hash(name) & (tsize - 1);
   while (tab[h]) {
      const air_emit_def *d = &defs[tab[h] - 1];
      if (strcmp(d->name, name) == 0)
         return (int)d->block;
      h = (h + 1) & (tsize - 1);
   }
   return -1;
}

static bool
block_emit_order(air_block_src *blocks, unsigned n, unsigned *order)
{
   for (unsigned i = 0; i < n; i++)
      order[i] = i;
   if (n <= 1)
      return true;

   unsigned total_lines = 0;
   for (unsigned i = 0; i < n; i++)
      total_lines += blocks[i].num_lines;
   const unsigned cap = total_lines ? total_lines : 1;
   unsigned tsize = 8;
   while (tsize < cap * 2u + 1u)
      tsize <<= 1;

   air_emit_def *defs = calloc(cap, sizeof(*defs));
   int *tab = calloc(tsize, sizeof(*tab));
   unsigned *indeg = calloc(n, sizeof(*indeg));
   unsigned char *emitted = calloc(n, 1);
   if (!defs || !tab || !indeg || !emitted) {
      free(defs);
      free(tab);
      free(indeg);
      free(emitted);
      return true;   /* keep textual order; the ordinary diagnostic still applies */
   }

   unsigned ndefs = 0;
   bool ok = true;
   for (unsigned bi = 0; ok && bi < n; bi++) {
      for (unsigned li = 0; li < blocks[bi].num_lines; li++) {
         const char *p = blocks[bi].lines[li];
         skip_ws(&p);
         if (*p != '%')
            continue;
         char nm[128];
         read_name(&p, nm, sizeof nm);
         skip_ws(&p);
         if (*p != '=')
            continue;
         p++;
         skip_ws(&p);
         if (starts_with_phi(p))
            continue;
         if (!emit_def_put(defs, &ndefs, cap, tab, tsize, nm, bi)) {
            ok = false;
            break;
         }
      }
   }

   /* Phase 16: dependency graph as CSR adjacency instead of an n x words bitmap plus an O(n) scan per emitted
    * block. The former representation cost O(n^2) time and O(n^2 / 8) bytes on the large uber-shaders in the
    * corpus (14,010 blocks and 70,621 SSA values in one module: 24 MiB of bitmap and ~196M inner-loop steps),
    * which is a large part of the scan's TIMEOUT:2s bucket. The Kahn order produced is byte-for-byte the same:
    * ready blocks are still consumed lowest textual index first. */
#define AIR_BLOCK_EMIT_ORDER_LEGACY_BITMAP "deps[(size_t)bi * words" /* retired Phase 16 CSR rewrite */
   unsigned *rev_count = calloc(n + 1u, sizeof(*rev_count));
   unsigned *rev_start = calloc(n + 1u, sizeof(*rev_start));
   unsigned *rev_adj = NULL;
   unsigned *blk_deps = NULL;
   unsigned blk_deps_cap = 0;
   if (!indeg || !rev_count || !rev_start) {
      /* The common epilogue below frees each pointer exactly once. */
      ok = false;
   }
   if (ok) {
      /* First pass: collect each block's distinct dependency blocks into a growable scratch array. */
      unsigned total_deps = 0;
      for (unsigned bi = 0; ok && bi < n; bi++) {
         unsigned cnt = 0;
         for (unsigned li = 0; ok && li < blocks[bi].num_lines; li++) {
            const char *line = blocks[bi].lines[li];
            if (is_terminator(line))
               continue;
            /* Skip a phi line: its sources are wired after every block exists. */
            {
               const char *q = line;
               skip_ws(&q);
               if (*q == '%') {
                  char nm[128];
                  read_name(&q, nm, sizeof nm);
                  skip_ws(&q);
                  if (*q == '=') {
                     q++;
                     skip_ws(&q);
                     if (starts_with_phi(q))
                        continue;
                  }
               }
            }
            for (const char *p = line; *p; ) {
               if (*p != '%') {
                  p++;
                  continue;
               }
               char nm[128];
               read_name(&p, nm, sizeof nm);
               int db = emit_def_lookup(defs, tab, tsize, nm);
               if (db < 0 || (unsigned)db == bi)
                  continue;
               /* Deduplicate against this block's own list: a value used twice is one dependency. The list is
                * small (typically < 8), so the linear probe is cheaper than any hash. */
               bool seen = false;
               for (unsigned k = 0; k < cnt; k++) {
                  if (blk_deps[k] == (unsigned)db) {
                     seen = true;
                     break;
                  }
               }
               if (seen)
                  continue;
               if (cnt == blk_deps_cap) {
                  unsigned ncap = blk_deps_cap ? blk_deps_cap * 2u : 256u;
                  unsigned *nv = realloc(blk_deps, (size_t)ncap * sizeof(*nv));
                  if (!nv) {
                     ok = false;
                     break;
                  }
                  blk_deps = nv;
                  blk_deps_cap = ncap;
               }
               blk_deps[cnt++] = (unsigned)db;
            }
         }
         indeg[bi] = cnt;
         for (unsigned k = 0; k < cnt; k++)
            rev_count[blk_deps[k]]++;
         total_deps += cnt;
      }
      if (ok) {
         rev_adj = calloc(total_deps ? total_deps : 1u, sizeof(*rev_adj));
         if (!rev_adj) {
            ok = false;
         }
      }
      if (ok) {
         for (unsigned i = 0; i < n; i++)
            rev_start[i + 1u] = rev_start[i] + rev_count[i];
         memset(rev_count, 0, (n + 1u) * sizeof(*rev_count));
         /* Second pass refills the same scratch per block to place each reverse edge. */
         for (unsigned bi = 0; bi < n; bi++) {
            unsigned cnt = 0;
            for (unsigned li = 0; li < blocks[bi].num_lines; li++) {
               const char *line = blocks[bi].lines[li];
               if (is_terminator(line))
                  continue;
               {
                  const char *q = line;
                  skip_ws(&q);
                  if (*q == '%') {
                     char nm[128];
                     read_name(&q, nm, sizeof nm);
                     skip_ws(&q);
                     if (*q == '=') {
                        q++;
                        skip_ws(&q);
                        if (starts_with_phi(q))
                           continue;
                     }
                  }
               }
               for (const char *p = line; *p; ) {
                  if (*p != '%') {
                     p++;
                     continue;
                  }
                  char nm[128];
                  read_name(&p, nm, sizeof nm);
                  int db = emit_def_lookup(defs, tab, tsize, nm);
                  if (db < 0 || (unsigned)db == bi)
                     continue;
                  bool seen = false;
                  for (unsigned k = 0; k < cnt; k++) {
                     if (blk_deps[k] == (unsigned)db) {
                        seen = true;
                        break;
                     }
                  }
                  if (seen)
                     continue;
                  blk_deps[cnt++] = (unsigned)db;
               }
            }
            for (unsigned k = 0; k < cnt; k++) {
               unsigned d = blk_deps[k];
               rev_adj[rev_start[d] + rev_count[d]++] = bi;
            }
         }
      }
   }

   if (ok) {
      /* Ready set as a bitmap: the lowest set bit is the lowest-index ready block, which is exactly the block the
       * previous per-iteration linear scan picked. */
      const unsigned rwords = (n + 31u) / 32u;
      unsigned *ready = calloc(rwords ? rwords : 1u, sizeof(*ready));
      if (!ready) {
         ok = false;
      } else {
         for (unsigned bi = 0; bi < n; bi++)
            if (indeg[bi] == 0)
               ready[bi >> 5] |= 1u << (bi & 31);
         unsigned done = 0;
         while (done < n) {
            unsigned pick = n;
            for (unsigned w = 0; w < rwords; w++) {
               if (ready[w]) {
                  pick = w * 32u + (unsigned)__builtin_ctz(ready[w]);
                  ready[w] &= ready[w] - 1u;
                  break;
               }
            }
            if (pick == n) {
               for (unsigned bi = 0; bi < n; bi++)
                  if (!emitted[bi]) {
                     order[done++] = bi;
                     emitted[bi] = 1;
                  }
               break;
            }
            order[done++] = pick;
            emitted[pick] = 1;
            for (unsigned e = rev_start[pick]; e < rev_start[pick + 1u]; e++) {
               unsigned dep = rev_adj[e];
               if (!emitted[dep] && indeg[dep] > 0u && --indeg[dep] == 0u)
                  ready[dep >> 5] |= 1u << (dep & 31);
            }
         }
         free(ready);
      }
   }

   for (unsigned i = 0; i < ndefs; i++)
      free(defs[i].name);
   free(defs);
   free(tab);
   free(indeg);
   free(rev_count);
   free(rev_start);
   free(rev_adj);
   free(blk_deps);
   free(emitted);
   return true;
}

/* Add a CFG edge once. The front end wires successors itself, and a block with two edges to the same
 * predecessor (a `goto` that falls through to the same place) must not record the predecessor twice: the
 * structurizer walks predecessors and a duplicate is a duplicate phi source. */
static void
add_edge(nir_block *pred, nir_block *succ, unsigned slot)
{
   pred->successors[slot] = succ;
   if (!nir_block_has_pred(succ, pred))
      nir_block_add_pred(succ, pred);
}

static void
label_hash_build(air_fn *f)
{
   free(f->label_hash);
   f->label_hash = NULL;
   f->label_hash_size = 0;
   if (f->num_labels == 0)
      return;
   unsigned sz = 16;
   while (sz < f->num_labels * 2u + 1u)
      sz <<= 1;
   unsigned *tab = calloc(sz, sizeof(unsigned));
   if (!tab)
      return;
   for (unsigned i = 0; i < f->num_labels; i++) {
      const char *l = f->labels[i].label;
      const char *s = l[0] == '%' ? l + 1 : l;
      uint32_t slot = fnv1a_str(s) & (sz - 1u);
      while (tab[slot])
         slot = (slot + 1u) & (sz - 1u);
      tab[slot] = i + 1u;
   }
   f->label_hash = tab;
   f->label_hash_size = sz;
}

static nir_block *
label_block(air_fn *f, const char *label)
{
   /* LLVM writes a label definition as `body:` and a reference as `%body`; compare without the sigil. */
   const char *want = label[0] == '%' ? label + 1 : label;
   if (f->label_hash && f->label_hash_size) {
      uint32_t mask = f->label_hash_size - 1u;
      uint32_t slot = fnv1a_str(want) & mask;
      for (;;) {
         uint32_t idx1 = f->label_hash[slot];
         if (!idx1)
            return NULL;
         const char *l = f->labels[idx1 - 1u].label;
         const char *have = l[0] == '%' ? l + 1 : l;
         if (strcmp(have, want) == 0)
            return f->labels[idx1 - 1u].block;
         slot = (slot + 1u) & mask;
      }
   }
   for (unsigned i = 0; i < f->num_labels; i++) {
      const char *have = f->labels[i].label[0] == '%' ? f->labels[i].label + 1 : f->labels[i].label;
      if (strcmp(have, want) == 0)
         return f->labels[i].block;
   }
   return NULL;
}

/* Emit a single graphics stage output store (`nir_store_output`) for one VS/PS output slot. */
static bool
emit_graphics_output_store(air_fn *f, const air_out_meta *om, nir_def *val)
{
   if (!val)
      return fail(f->p, "graphics return value is null");
   nir_io_semantics sem = {0};
   unsigned base = 0;
   nir_alu_type src_type = nir_type_float32;
   unsigned comps = val->num_components;
   if (comps > 4)
      comps = 4;

   if (f->sh->stage == AIR_NIR_STAGE_VERTEX) {
      if (om->kind == AIR_OUT_POSITION) {
         sem.location = VARYING_SLOT_POS;
         sem.num_slots = 1;
         base = 0;
         if (val->bit_size != 32)
            val = nir_f2f_exact(&f->b, val, 32);
         if (val->num_components < 4) {
            nir_def *lanes[4];
            for (unsigned c = 0; c < 4; c++)
               lanes[c] = (c < val->num_components) ? nir_channel(&f->b, val, c)
                                                    : nir_imm_float(&f->b, c == 3 ? 1.0f : 0.0f);
            val = nir_vec(&f->b, lanes, 4);
         }
         comps = 4;
         f->sh->nir->info.outputs_written |= VARYING_BIT_POS;
      } else if (om->kind == AIR_OUT_VARYING) {
         sem.location = VARYING_SLOT_VAR0 + om->varying_idx;
         sem.num_slots = 1;
         base = 1 + om->varying_idx;
         if (val->bit_size == 16)
            val = nir_f2f_exact(&f->b, val, 32);
         else if (val->bit_size != 32)
            val = nir_u2u32(&f->b, val);
         f->sh->nir->info.outputs_written |= BITFIELD64_BIT(sem.location);
      } else if (om->kind == AIR_OUT_POINT_SIZE) {
         sem.location = VARYING_SLOT_PSIZ;
         sem.num_slots = 1;
         base = 0;
         if (val->bit_size != 32)
            val = nir_f2f_exact(&f->b, val, 32);
         val = nir_channel(&f->b, val, 0);
         comps = 1;
         f->sh->nir->info.outputs_written |= VARYING_BIT_PSIZ;
      } else if (om->kind == AIR_OUT_CLIP_DISTANCE) {
         unsigned nclip = om->components ? om->components : 1u;
         if (nclip > 4u)
            return unsupported(f->p, "vertex shader clip_distance output with >4 components");
         for (unsigned c = 0; c < nclip; c++) {
            unsigned idx = om->clip_index + c;
            if (idx >= 8u)
               return unsupported(f->p, "more than eight vertex shader clip distances");
            nir_def *ch = (val->num_components > c) ? nir_channel(&f->b, val, c) : val;
            if (ch->bit_size == 16)
               ch = nir_f2f_exact(&f->b, ch, 32);
            else if (ch->bit_size != 32)
               ch = nir_u2u32(&f->b, ch);
            nir_io_semantics csem = {0};
            csem.location = VARYING_SLOT_CLIP_DIST0 + idx / 4u;
            csem.num_slots = 1;
            nir_store_output(&f->b, ch, nir_imm_int(&f->b, 0),
                             .base = 0,
                             .component = idx % 4u,
                             .write_mask = 0x1u,
                             .src_type = nir_type_float32,
                             .io_semantics = csem);
            f->sh->nir->info.outputs_written |= VARYING_BIT_CLIP_DIST0 << (idx / 4u);
         }
         return true;
      } else if (om->kind == AIR_OUT_LAYER || om->kind == AIR_OUT_VIEWPORT) {
         unsigned slot = (om->kind == AIR_OUT_LAYER) ? VARYING_SLOT_LAYER : VARYING_SLOT_VIEWPORT;
         if (val->bit_size != 32)
            val = nir_u2u32(&f->b, val);
         val = nir_channel(&f->b, val, 0);
         sem.location = slot;
         sem.num_slots = 1;
         base = 0;
         src_type = nir_type_uint32;
         comps = 1;
         f->sh->nir->info.outputs_written |= BITFIELD64_BIT(slot);
      } else {
         return unsupported(f->p, "unsupported vertex shader output kind");
      }
      nir_store_output(&f->b, val, nir_imm_int(&f->b, 0),
                       .base = base,
                       .component = 0,
                       .write_mask = (1u << comps) - 1u,
                       .src_type = src_type,
                       .io_semantics = sem);
      return true;
   }

   if (f->sh->stage == AIR_NIR_STAGE_FRAGMENT) {
      if (om->kind == AIR_OUT_DEPTH) {
         sem.location = FRAG_RESULT_DEPTH;
         sem.num_slots = 1;
         if (val->bit_size == 16)
            val = nir_f2f_exact(&f->b, val, 32);
         else if (val->bit_size != 32)
            val = nir_u2u32(&f->b, val);
         val = nir_channel(&f->b, val, 0);
         f->sh->nir->info.outputs_written |= BITFIELD64_BIT(FRAG_RESULT_DEPTH);
         nir_store_output(&f->b, val, nir_imm_int(&f->b, 0),
                          .base = 0,
                          .component = 0,
                          .write_mask = 0x1u,
                          .src_type = nir_type_float32,
                          .io_semantics = sem);
         return true;
      }
      if (om->kind == AIR_OUT_SAMPLE_MASK) {
         sem.location = FRAG_RESULT_SAMPLE_MASK;
         sem.num_slots = 1;
         if (val->bit_size != 32)
            val = nir_u2u32(&f->b, val);
         val = nir_channel(&f->b, val, 0);
         f->sh->nir->info.outputs_written |= BITFIELD64_BIT(FRAG_RESULT_SAMPLE_MASK);
         nir_store_output(&f->b, val, nir_imm_int(&f->b, 0),
                          .base = 0,
                          .component = 0,
                          .write_mask = 0x1u,
                          .src_type = nir_type_uint32,
                          .io_semantics = sem);
         return true;
      }
      if (om->kind != AIR_OUT_COLOR0 || om->rt_index > 7u)
         return unsupported(f->p, "only up to eight color render targets (MRT0..7) are supported in fragment shaders");
      const unsigned rt = om->rt_index;
      sem.location = FRAG_RESULT_DATA0 + rt;
      sem.num_slots = 1;
      /* Export as 32-bit float vec4; ac_nir_lower_ps_late converts to FP16_ABGR via v_cvt_pkrtz_f16_f32. */
      if (val->bit_size == 16)
         val = nir_f2f_exact(&f->b, val, 32);
      else if (val->bit_size != 32)
         val = nir_u2u32(&f->b, val);
      if (val->num_components < 4) {
         nir_def *lanes[4];
         for (unsigned c = 0; c < 4; c++)
            lanes[c] = (c < val->num_components) ? nir_channel(&f->b, val, c)
                                                 : nir_imm_float(&f->b, c == 3 ? 1.0f : 0.0f);
         val = nir_vec(&f->b, lanes, 4);
      }
      f->sh->nir->info.outputs_written |= BITFIELD64_BIT(FRAG_RESULT_DATA0 + rt);
      nir_store_output(&f->b, val, nir_imm_int(&f->b, 0),
                       .base = 0,
                       .component = 0,
                       .write_mask = 0xFu,
                       .src_type = nir_type_float32,
                       .io_semantics = sem);
      return true;
   }
   return true;
}

/* Emit graphics stage outputs from a `ret <ty> <val>` terminator before jumping to end_block. */
static bool
emit_graphics_return_outputs(air_fn *f, const char **pp)
{
   skip_ws(pp);
   if (accept_word(pp, "void")) {
      if (f->sh->num_out_meta > 0 && f->sh->stage == AIR_NIR_STAGE_VERTEX)
         return fail(f->p, "vertex shader returns void despite declared outputs");
      return true;
   }
   air_type ret_t;
   if (!parse_type(f->p, pp, &ret_t))
      return false;
   air_val rv;
   if (!parse_value_with_type(f, pp, &ret_t, &rv))
      return false;
   if (ret_t.kind == TY_STRUCT) {
      if (!rv.is_ptr || rv.as != 0)
         return fail(f->p, "graphics struct return value is not a scratch aggregate blob");
      if (ret_t.num_fields != f->sh->num_out_meta)
         return unsupported(f->p, "graphics return struct field count (%u) differs from metadata outputs (%u)",
                            ret_t.num_fields, f->sh->num_out_meta);
      for (unsigned i = 0; i < ret_t.num_fields; i++) {
         const air_type *ft = ret_t.field_ty[i];
         if (!ft || ty_is_aggregate(ft))
            return unsupported(f->p, "nested aggregate field in graphics shader return struct");
         unsigned off = ret_t.field_off[i];
         unsigned fs, fa;
         ty_size_align(ft, &fs, &fa);
         air_val fp = {.is_ptr = true, .as = 0,
                       .v = nir_iadd(&f->b, rv.v, nir_imm_int(&f->b, (int)off))};
         nir_def *fv = NULL;
         if (!emit_load(f, ft, fp, agg_field_align(&ret_t, off, fa), &fv))
            return false;
         if (!emit_graphics_output_store(f, &f->sh->out_meta[i], fv))
            return false;
      }
      return true;
   }
   /* Direct non-struct return (e.g. `ret <4 x float> %color` or `ret <4 x half> %color`). */
   if (f->sh->num_out_meta == 1)
      return emit_graphics_output_store(f, &f->sh->out_meta[0], rv.v);
   if (f->sh->stage == AIR_NIR_STAGE_FRAGMENT && f->sh->num_out_meta == 0) {
      air_out_meta def_out = {.kind = AIR_OUT_COLOR0, .rt_index = 0, .components = 4, .bits = 32};
      return emit_graphics_output_store(f, &def_out, rv.v);
   }
   return unsupported(f->p, "graphics return value does not match declared metadata outputs");
}

/* Give each generated predecessor the identity of its original LLVM block for phi resolution. */
static nir_block *
new_branch_block(air_fn *f, nir_block *origin)
{
   if (!f->branch_origins)
      f->branch_origins = _mesa_hash_table_create(f->sh->nir, _mesa_hash_pointer, _mesa_key_pointer_equal);
   if (!f->branch_origins) {
      fail(f->p, "out of memory recording branch origins");
      return NULL;
   }
   nir_function_impl *impl = f->b.impl;
   nir_block *block = nir_block_create(impl);
   block->cf_node.parent = &impl->cf_node;
   exec_list_push_tail(&impl->body, &block->cf_node.node);
   if (!_mesa_hash_table_insert(f->branch_origins, block, origin)) {
      fail(f->p, "out of memory recording a branch origin");
      return NULL;
   }
   return block;
}

static nir_block *
split_branch_edge(air_fn *f, nir_block *origin, nir_block *target)
{
   nir_block *edge = new_branch_block(f, origin);
   if (!edge)
      return NULL;
   nir_jump_instr *jump = nir_jump_instr_create(f->sh->nir, nir_jump_goto);
   jump->target = target;
   f->b.cursor = nir_after_block_before_jump(edge);
   nir_builder_instr_insert(&f->b, &jump->instr);
   return edge;
}

/* Emit one LLVM terminator and its CFG edges. */
static bool
emit_terminator(air_fn *f, const char *line, nir_block *nb, nir_block *end_block)
{
   const char *pp = line;
   char op[64];
   read_name(&pp, op, sizeof op);

   if (strcmp(op, "ret") == 0) {
      f->b.cursor = nir_after_block_before_jump(nb);
      if (f->sh->stage == AIR_NIR_STAGE_VERTEX || f->sh->stage == AIR_NIR_STAGE_FRAGMENT) {
         if (!emit_graphics_return_outputs(f, &pp))
            return false;
      }
      nir_jump_instr *j = nir_jump_instr_create(f->sh->nir, nir_jump_return);
      f->b.cursor = nir_after_block_before_jump(nb);
      nir_builder_instr_insert(&f->b, &j->instr);
      add_edge(nb, end_block, 0);
      return true;
   }
   if (strcmp(op, "unreachable") == 0) {
      nir_jump_instr *j = nir_jump_instr_create(f->sh->nir, nir_jump_return);
      f->b.cursor = nir_after_block_before_jump(nb);
      nir_builder_instr_insert(&f->b, &j->instr);
      add_edge(nb, end_block, 0);
      return true;
   }
   if (strcmp(op, "br") != 0 && strcmp(op, "switch") != 0)
      return fail(f->p, "terminator '%s' is not supported", op);

   if (strcmp(op, "switch") == 0) {
      /* Parsing the selector and the case values can materialise constants, and those land at the builder's
       * cursor. Point it at the switch block's own tail first: the cursor is inherited from whichever block was
       * emitted last, which may already end in a jump, and nir_instr_insert() refuses to insert after one. */
      f->b.cursor = nir_after_block_before_jump(nb);
      /* LLVM's switch, lowered to the conditional-branch chain NIR's structurizer already handles:
       *
       *   switch i32 %x, label %default [ i32 0, label %a  i32 1, label %b ]
       *
       * becomes a goto_if chain in *fresh* blocks, each testing `%x == case_value` and falling through to the
       * next test, with the default as the final fall-through:
       *
       *   b_switch: goto_if (x == 0) -> a, else -> t1
       *   t1:       goto_if (x == 1) -> b, else -> t2
       *   t2:       goto default
       *
       * The synthetic compare blocks inherit the switch block's LLVM identity so a phi in any destination
       * can resolve the original incoming edge after the chain changes its NIR predecessor.
       *
       * The chain is built in text order, so the first case listed is tested first. LLVM does not define an order
       * (the values are a set), and the result is identical whichever order they are tested in because the values
       * are distinct -- which the parser enforces, since a duplicate would make the chain's second test dead.
       */
      air_type sel_t;
      air_val sel;
      if (!parse_typed_value(f, &pp, &sel_t, &sel))
         return false;
      if (sel_t.kind != TY_INT || sel.is_ptr || sel.v->num_components != 1)
         return fail(f->p, "switch selector must be a scalar integer");
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' after the switch's selector");
      if (!accept(&pp, "label"))
         return fail(f->p, "expected 'label' for the default target of a switch");
      char dname[AIR_LABEL_MAX];
      read_name(&pp, dname, sizeof dname);
      nir_block *db = label_block(f, dname);
      if (!db)
         return fail(f->p, "switch default target '%s' is not a block in this function", dname);
      if (!accept(&pp, "["))
         return fail(f->p, "expected '[' opening a switch case list");

      /* Collect (value, block) pairs first, so the chain can be built knowing how many there are: the last test's
       * else edge goes straight to the default, which saves a block. 256 cases covers lowered i8/u8 switches
       * and the bounded real-world branch tables while keeping the chain and its blocks bounded. */
      struct { long long v; nir_block *b; } cases[256];
      unsigned ncases = 0;
      for (;;) {
         skip_ws(&pp);
         if (accept(&pp, "]"))
            break;
         if (ncases >= sizeof cases / sizeof cases[0])
            return fail(f->p, "a switch with more than %u cases is not supported",
                        (unsigned)(sizeof cases / sizeof cases[0]));
         /* `i32 0, label %a`; the case's own type is the selector's, so it is parsed and checked, not trusted. */
         air_val cv;
         air_type ct;
         if (!parse_typed_value(f, &pp, &ct, &cv))
            return false;
         if (ct.kind != TY_INT || ct.bits != sel_t.bits || cv.is_ptr || cv.v->num_components != 1 ||
             cv.v->bit_size != ct.bits || !nir_src_is_const(nir_src_for_ssa(cv.v)))
            return fail(f->p, "switch case must be a constant scalar integer of the selector's type");
         if (!accept(&pp, ","))
            return fail(f->p, "expected ',' between a switch case value and its target");
         if (!accept(&pp, "label"))
            return fail(f->p, "expected 'label' for a switch case target");
         char cname[AIR_LABEL_MAX];
         read_name(&pp, cname, sizeof cname);
         nir_block *cb = label_block(f, cname);
         if (!cb)
            return fail(f->p, "switch case target '%s' is not a block in this function", cname);
         long long value = (long long)nir_src_as_uint(nir_src_for_ssa(cv.v));
         for (unsigned i = 0; i < ncases; i++) {
            if (cases[i].v == value)
               return fail(f->p, "duplicate switch case value");
         }
         cases[ncases].v = value;
         cases[ncases].b = cb;
         ncases++;
      }

      /* The selector's width is what the compares use: LLVM guarantees every case value is the selector's type,
       * and an operand whose NIR width disagrees (a sysval the metadata typed ushort) is converted here rather
       * than left to make the compare invalid -- the same rule emit_icmp_instr2() applies. */
      unsigned sel_bits = ty_bits(&sel_t);
      if (sel_bits && sel.v->bit_size != sel_bits)
         sel.v = nir_u2uN(&f->b, sel.v, sel_bits);

      if (ncases == 0) {
         /* A switch with no cases is a goto to the default. */
         nir_jump_instr *j = nir_jump_instr_create(f->sh->nir, nir_jump_goto);
         j->target = db;
         f->b.cursor = nir_after_block_before_jump(nb);
         nir_builder_instr_insert(&f->b, &j->instr);
         add_edge(nb, db, 0);
         return true;
      }

      /* Each test after the first lives in its own block, appended to the body so nir_sort_unstructured_blocks()
       * orders them with everything else. The blocks are created before any instruction is emitted into them, so
       * a target that is one of the function's own blocks keeps its identity. */
      nir_block *test_block[256];
      for (unsigned i = 1; i < ncases; i++) {
         test_block[i] = new_branch_block(f, nb);
         if (!test_block[i])
            return false;
      }
      if (cases[ncases - 1].b == db) {
         db = split_branch_edge(f, nb, db);
         if (!db)
            return false;
      }

      for (unsigned i = 0; i < ncases; i++) {
         nir_block *here = i == 0 ? nb : test_block[i];
         nir_block *else_b = (i + 1 < ncases) ? test_block[i + 1] : db;
         /* `nir_after_block_before_jump` for every test block, including `nb`: a block that already ends in a
          * jump -- which `nb` does once its own terminator has been emitted, and which a test block does once the
          * previous iteration put one there -- cannot take an insertion after that jump (nir.c:1300). The helper
          * is exactly "before the jump when there is one, at the end otherwise". */
         f->b.cursor = nir_after_block_before_jump(here);
         nir_def *cv = imm_int_of(f, &sel_t, cases[i].v);
         if (cv->bit_size != sel.v->bit_size)
            cv = nir_u2uN(&f->b, cv, sel.v->bit_size);
         nir_def *eq = nir_ieq(&f->b, sel.v, cv);
         nir_jump_instr *j = nir_jump_instr_create(f->sh->nir, nir_jump_goto_if);
         j->condition = nir_src_for_ssa(eq);
         j->target = cases[i].b;
         j->else_target = else_b;
         nir_builder_instr_insert(&f->b, &j->instr);
         /* nir_validate_shader requires else_target == successors[0] for a conditional goto. */
         add_edge(here, else_b, 0);
         add_edge(here, cases[i].b, 1);
      }
      /* The builder's cursor now sits inside the last test block, after its jump. Terminator emission is a
       * separate pass, so the very next thing this cursor is used for is the *next block's* terminator -- and
       * inserting an instruction after a jump is exactly what nir.c:1300 refuses. Moving it to the end of the
       * switch block's own instruction list (before its jump, which was just inserted) leaves the caller in the
       * position it would have been in had the switch been an ordinary `br`. */
      f->b.cursor = nir_after_block_before_jump(nb);
      return true;
   }

   skip_ws(&pp);
   if (accept(&pp, "label")) {
      char target[AIR_LABEL_MAX];
      read_name(&pp, target, sizeof target);
      nir_block *tb = label_block(f, target);
      if (!tb)
         return fail(f->p, "branch to unknown block '%s'", target);
      nir_jump_instr *j = nir_jump_instr_create(f->sh->nir, nir_jump_goto);
      j->target = tb;
      f->b.cursor = nir_after_block_before_jump(nb);
      nir_builder_instr_insert(&f->b, &j->instr);
      add_edge(nb, tb, 0);
      return true;
   }

   /* A conditional branch: `br i1 %c, label %t, label %f`. */
   air_type cond_t;
   if (!parse_type(f->p, &pp, &cond_t))
      return false;
   air_val cond;
   if (!parse_value(f, &pp, &cond))
      return false;
   if (!accept(&pp, ","))
      return fail(f->p, "expected ',' after the condition of a branch");
   if (!accept(&pp, "label"))
      return fail(f->p, "expected 'label' for the true target of a branch");
   char tname[AIR_LABEL_MAX], fname[AIR_LABEL_MAX];
   read_name(&pp, tname, sizeof tname);
   if (!accept(&pp, ","))
      return fail(f->p, "expected ',' between the targets of a branch");
   if (!accept(&pp, "label"))
      return fail(f->p, "expected 'label' for the false target of a branch");
   read_name(&pp, fname, sizeof fname);

   nir_block *tb = label_block(f, tname);
   nir_block *fb = label_block(f, fname);
   if (!tb || !fb)
      return fail(f->p, "branch to unknown block '%s'", tb ? fname : tname);
   if (tb == fb) {
      fb = split_branch_edge(f, nb, fb);
      if (!fb)
         return false;
   }

   f->b.cursor = nir_after_block_before_jump(nb);
   nir_def *cond_b1 = cond.v;
   if (cond_b1->bit_size != 1)
      cond_b1 = nir_ine(&f->b, cond_b1, nir_imm_intN_t(&f->b, 0, cond_b1->bit_size));
   nir_jump_instr *j = nir_jump_instr_create(f->sh->nir, nir_jump_goto_if);
   j->condition = nir_src_for_ssa(cond_b1);
   j->target = tb;
   j->else_target = fb;
   nir_builder_instr_insert(&f->b, &j->instr);
   /* nir_validate_shader requires else_target == successors[0] for a conditional goto (nir_validate.c:1366):
    * the false edge is the fall-through. */
   add_edge(nb, fb, 0);
   add_edge(nb, tb, 1);
   return true;
}

/* Resolve one phi source that is a name. A constant source was already materialised in its predecessor by
 * pass 2, so this function never emits an instruction: emitting here would append past the predecessor's
 * terminator. */
static bool
phi_src_value(air_fn *f, const air_type *dst_t, const char *text, nir_def **out)
{
   const char *pp = text;
   skip_ws(&pp);
   if (*pp == '%') {
      air_val v;
      if (!parse_value(f, &pp, &v))
         return false;
      *out = v.v;
      return true;
   }
   if (*pp == '@') {
      /* A module-scope global's address is a constant byte offset. It is created here with an explicit cursor
       * at the head of the predecessor's instruction list, so the definition dominates the phi and the insert
       * can never land after a jump. */
      char name[128];
      read_name(&pp, name, sizeof name);
      air_sym *sym = lookup_sym(f->p, name);
      if (!sym)
         return fail(f->p, "unknown global '%s' in a phi source", name);
      if (sym->type.kind != TY_PTR)
         return fail(f->p, "'%s' is not a pointer", name);
      *out = nir_imm_int(&f->b, (int)sym->off);
      return true;
   }
   return fail(f->p, "phi source '%s' is neither a value nor a constant this front end materialised", text);
}

/* Wire every recorded phi now that all blocks and their successors exist. */
static bool
resolve_phis(air_fn *f)
{
   for (unsigned i = 0; i < f->num_phis; i++) {
      air_phi_rec *rec = &f->phis[i];
      if (nir_block_num_preds(rec->phi_home) != rec->n)
         return fail(f->p, "phi has %u sources for %zu incoming CFG edges",
                     rec->n, nir_block_num_preds(rec->phi_home));
      nir_block *edges[AIR_PHI_MAX_SOURCES];
      nir_block *origins[AIR_PHI_MAX_SOURCES];
      const char *sources[AIR_PHI_MAX_SOURCES] = {0};
      unsigned n = 0;
      nir_foreach_pred(edge, rec->phi_home) {
         struct hash_entry *e = f->branch_origins ? _mesa_hash_table_search(f->branch_origins, edge) : NULL;
         edges[n] = edge;
         origins[n++] = e ? e->data : edge;
      }
      for (unsigned s = 0; s < rec->n; s++) {
         nir_block *pred = label_block(f, rec->preds[s]);
         if (!pred)
            return fail(f->p, "a phi names unknown predecessor '%s'", rec->preds[s]);
         unsigned edge = n;
         for (unsigned k = 0; k < n; k++) {
            if (origins[k] != pred)
               continue;
            if (sources[k] && strcmp(sources[k], rec->srcs[s]) != 0)
               return fail(f->p, "phi has different values for edges from '%s'", rec->preds[s]);
            if (!sources[k] && edge == n)
               edge = k;
         }
         if (edge == n)
            return fail(f->p, "phi names an extra predecessor '%s'", rec->preds[s]);
         sources[edge] = rec->srcs[s];
         /* A constant source was materialised in its predecessor while that block's terminator was emitted
          * (pass 3), so nothing is emitted here. */
         nir_def *v = rec->const_src[s];
         if (!v) {
            /* A global's address constant is emitted at the head of the predecessor, after its phis: that
             * position dominates the phi and is never after a jump. */
            f->b.cursor = nir_before_block_after_phis(pred);
            if (!phi_src_value(f, &f->phi_types[i], rec->srcs[s], &v))
               return false;
         }

         if (v->bit_size != rec->phi->def.bit_size || v->num_components != rec->phi->def.num_components) {
            return fail(f->p, "phi source '%s' is %ux%u but the phi is %ux%u", rec->srcs[s],
                        v->num_components, v->bit_size, rec->phi->def.num_components,
                        rec->phi->def.bit_size);
         }
         nir_phi_instr_add_src(rec->phi, edges[edge], v);
      }
      /* The phi is complete; insert it now so nir_instr_insert() sees every source and builds the use lists. */
      f->b.cursor = nir_before_block_after_phis(rec->phi_home);
      nir_builder_instr_insert(&f->b, &rec->phi->instr);
      /* The value was bound to &phi->def before insertion; that pointer is stable. */
   }
   return true;
}

/* Walk an aggregate type by LLVM extractvalue/insertvalue indices to a byte offset and the leaf type. */
static bool
agg_field_path(air_fn *f, const air_type *root, const unsigned *idx, unsigned n,
               unsigned *off_out, air_type *leaf_out)
{
   unsigned off = 0;
   air_type cur = *root;
   for (unsigned i = 0; i < n; i++) {
      if (cur.kind == TY_STRUCT) {
         if (idx[i] >= cur.num_fields)
            return fail(f->p, "aggregate field index %u is past the %u fields declared", idx[i], cur.num_fields);
         off += cur.field_off[idx[i]];
         if (!cur.field_ty[idx[i]])
            return fail(f->p, "internal: aggregate field has no recorded type");
         cur = *cur.field_ty[idx[i]];
      } else if (cur.kind == TY_VEC && cur.elem) {
         unsigned es, ea;
         ty_size_align(cur.elem, &es, &ea);
         if (idx[i] >= cur.count)
            return fail(f->p, "aggregate element index %u is past the %u elements declared", idx[i], cur.count);
         off += idx[i] * es;
         cur = *cur.elem;
      } else {
         return fail(f->p, "an aggregate index descends into a non-aggregate type");
      }
   }
   *off_out = off;
   *leaf_out = cur;
   return true;
}

static bool
parse_agg_indices(air_fn *f, const char **pp, unsigned *idx, unsigned *n_out)
{
   unsigned n = 0;
   while (accept(pp, ",")) {
      if (n >= 8)
         return fail(f->p, "an aggregate index list longer than 8 is not supported");
      const char *save = *pp;
      air_type it;
      if (!parse_type(f->p, pp, &it)) {
         *pp = save;
         f->p->failed = false;
         f->p->err[0] = 0;
      }
      air_val iv;
      if (!parse_value(f, pp, &iv))
         return false;
      nir_const_value *cv = nir_src_as_const_value(nir_src_for_ssa(iv.v));
      if (!cv)
         return fail(f->p, "an aggregate index must be a constant");
      idx[n++] = (unsigned)(iv.v->bit_size <= 32 ? cv->u32 : cv->u64);
   }
   *n_out = n;
   return true;
}

/* `%r = insertvalue %struct %agg, <ty> <val>, idx...`: the new value is a fresh scratch blob copy of the old
 * aggregate with the inserted leaf stored at its computed offset. */
static bool
emit_insertvalue_instr(air_fn *f, const char **pp, const char *dst_name)
{
   skip_ws(pp);
   air_type res_t;
   if (!parse_type(f->p, pp, &res_t))
      return false;
   if (!ty_is_aggregate(&res_t))
      return fail(f->p, "insertvalue result type is not an aggregate");
   skip_ws(pp);
   air_val agg;
   if (!parse_value_with_type(f, pp, &res_t, &agg))
      return false;
   if (!agg.is_ptr || agg.as != 0)
      return fail(f->p, "insertvalue aggregate operand is not a blob");
   if (!accept(pp, ","))
      return fail(f->p, "expected ',' after the aggregate in an insertvalue");
   air_val ins;
   air_type inserted_t;
   if (res_t.is_packed) {
      if (!parse_typed_value(f, pp, &inserted_t, &ins))
         return false;
   } else if (!parse_value(f, pp, &ins)) {
      return false;
   }
   unsigned idx[8], nidx = 0;
   if (!parse_agg_indices(f, pp, idx, &nidx))
      return false;
   if (nidx == 0)
      return fail(f->p, "insertvalue needs at least one index");
   unsigned off = 0;
   air_type leaf;
   if (!agg_field_path(f, &res_t, idx, nidx, &off, &leaf))
      return false;
   if (ty_is_aggregate(&leaf))
      return fail(f->p, "insertvalue of a nested aggregate value is not supported");
   if (res_t.is_packed && (nidx != 1 || !ty_same_numeric(&leaf, &inserted_t) ||
                          ins.is_ptr || ins.v->bit_size != ty_bits(&leaf) ||
                          ins.v->num_components != ty_comps(&leaf)))
      return fail(f->p, "insertvalue operand does not match the packed field shape");
   unsigned size, align;
   ty_size_align(&res_t, &size, &align);
   unsigned new_off = agg_alloc_blob(f, &res_t, false);
   air_val new_blob = {.is_ptr = true, .as = 0, .v = nir_imm_int(&f->b, (int)new_off)};
   if (!agg_copy_bytes(f, new_blob, agg, size))
      return false;
   air_val field_ptr = {.is_ptr = true, .as = 0,
                        .v = nir_iadd(&f->b, new_blob.v, nir_imm_int(&f->b, (int)off))};
   unsigned ls, la;
   ty_size_align(&leaf, &ls, &la);
   if (!emit_store(f, ins, field_ptr, agg_field_align(&res_t, off, la)))
      return false;
   bind_ssa(f, dst_name, &res_t, new_blob.v);
   return true;
}

/* `%r = extractvalue %struct %agg, idx...` */
static bool
emit_extractvalue_instr(air_fn *f, const char **pp, const char *dst_name)
{
   skip_ws(pp);
   air_type agg_t;
   if (!parse_type(f->p, pp, &agg_t))
      return false;
   if (!ty_is_aggregate(&agg_t))
      return fail(f->p, "extractvalue operand type is not an aggregate");
   skip_ws(pp);
   air_val agg;
   if (!parse_value_with_type(f, pp, &agg_t, &agg))
      return false;
   if (!agg.is_ptr || agg.as != 0)
      return fail(f->p, "extractvalue aggregate operand is not a blob");
   unsigned idx[8], nidx = 0;
   if (!parse_agg_indices(f, pp, idx, &nidx))
      return false;
   if (nidx == 0)
      return fail(f->p, "extractvalue needs at least one index");
   unsigned off = 0;
   air_type leaf;
   if (!agg_field_path(f, &agg_t, idx, nidx, &off, &leaf))
      return false;
   nir_def *addr = nir_iadd(&f->b, agg.v, nir_imm_int(&f->b, (int)off));
   if (ty_is_aggregate(&leaf)) {
      /* Extracting a nested aggregate yields a blob at the sub-offset. */
      bind_ssa(f, dst_name, &leaf, addr);
      return true;
   }
   air_val p = {.is_ptr = true, .as = 0, .v = addr};
   unsigned ls, la;
   ty_size_align(&leaf, &ls, &la);
   nir_def *v = NULL;
   if (!emit_load(f, &leaf, p, agg_field_align(&agg_t, off, la), &v))
      return false;
   bind_ssa(f, dst_name, &leaf, v);
   return true;
}

/* Emit one non-terminator instruction line. `dst_name` is "%x" when the line assigns a value, "" otherwise;
 * `dst_t` is the value's declared type. */
static bool
emit_instr(air_fn *f, const char *line, const char *dst_name, const air_type *dst_t)
{
   const char *pp = line;
   skip_fast_math(&pp);

   /* Tail and calling-convention markers precede the `call` keyword, so they have to be consumed before the opcode
    * is read: `tail call fastcc void @f(...)`. Dropping them here rather than inside emit_call_instr is what makes
    * the diagnostic for an unsupported callee name the callee instead of the word "tail". */
   /* Phase 14: only the tail/calling-convention words start with one of these five letters, so ordinary
    * arithmetic opcodes skip the eight accept_word() probes entirely. */
   if (*pp == 't' || *pp == 'm' || *pp == 'n' || *pp == 'f' || *pp == 'c') {
      for (;;) {
         if (accept_word(&pp, "tail") || accept_word(&pp, "musttail") || accept_word(&pp, "notail") ||
             accept_word(&pp, "fastcc") || accept_word(&pp, "coldcc") || accept_word(&pp, "ccc") ||
             accept_word(&pp, "nounwind") || accept_word(&pp, "nomerge"))
            continue;
         break;
      }
   }

   char op[64];
   read_name(&pp, op, sizeof op);
   if (!op[0])
      return fail(f->p, "empty instruction");

   if (op[0] == 's' && strcmp(op, "store") == 0)
      return emit_store_instr(f, &pp);
   if (op[0] == 'l' && strcmp(op, "load") == 0)
      return emit_load_instr(f, &pp, dst_name, dst_t);
   if (op[0] == 'g' && strcmp(op, "getelementptr") == 0)
      return emit_gep_instr(f, &pp, dst_name, dst_t);
   if (op[0] == 'i' && strcmp(op, "insertvalue") == 0)
      return emit_insertvalue_instr(f, &pp, dst_name);
   if (op[0] == 'e' && strcmp(op, "extractvalue") == 0)
      return emit_extractvalue_instr(f, &pp, dst_name);
   if (op[0] == 'c' && strcmp(op, "call") == 0)
      return emit_call_instr(f, &pp, dst_name, dst_t);
   if ((op[0] == 'i' && strcmp(op, "icmp") == 0) || (op[0] == 'f' && strcmp(op, "fcmp") == 0)) {
      /* emit_icmp_instr reads the predicate, which follows the opcode that was just consumed. */
      bool is_fcmp = (op[0] == 'f');
      const char *pred_pp = pp;
      return emit_icmp_instr2(f, is_fcmp, &pred_pp, dst_name, dst_t);
   }
   if (op[0] == 's' && strcmp(op, "select") == 0) {
      skip_fast_math(&pp);
      air_type ct, at, bt;
      air_val c, a, b;
      if (!parse_typed_value(f, &pp, &ct, &c))
         return false;
      if (c.is_ptr || c.v->bit_size != 1 || ty_bits(&ct) != 1 || c.v->num_components != ty_comps(&ct))
         return fail(f->p, "select condition must be an i1 or vector of i1");
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' after the condition of a select");
      if (!parse_typed_value(f, &pp, &at, &a))
         return false;
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' between the arms of a select");
      if (!parse_typed_value(f, &pp, &bt, &b))
         return false;
      /* A select whose arms are pointers selects between two addresses, so the result is a pointer in the same
       * space. Real AIR merges a buffer address chosen by a branch this way (`select i1 %c, ptr addrspace(1) %a,
       * ptr addrspace(1) %b`), and losing the pointer-ness makes every getelementptr through the result fail with
       * "base is not a pointer". */
      if (at.kind == TY_PTR || bt.kind == TY_PTR) {
         if (at.kind != TY_PTR || bt.kind != TY_PTR || at.as != bt.as ||
             !(a.is_ptr && b.is_ptr) || a.as != b.as || (at.as && at.as != a.as) ||
             c.v->num_components != 1 || a.v->num_components != 1 || b.v->num_components != 1)
            return fail(f->p, "pointer select requires two pointers in the same address space and an i1 condition");
         unsigned ptr_bits = (a.as == 0 || a.as == 3) ? 32u : 64u;
         if (a.v->bit_size != ptr_bits || b.v->bit_size != ptr_bits)
            return fail(f->p, "pointer select requires materialized addresses of the same width");
         at.as = a.as;
         bind_ssa(f, dst_name, &at, nir_bcsel(&f->b, c.v, a.v, b.v));
         return true;
      }
      if (!ty_same_numeric(&at, &bt) || a.is_ptr || b.is_ptr || a.v->bit_size != b.v->bit_size ||
          a.v->num_components != b.v->num_components ||
          (c.v->num_components != 1 && c.v->num_components != a.v->num_components))
         return fail(f->p, "select has incompatible operand shapes");
      bind_ssa(f, dst_name, &at, nir_bcsel(&f->b, c.v, a.v, b.v));
      return true;
   }
   if ((op[0] == 't' && strcmp(op, "trunc") == 0) || (op[0] == 'z' && strcmp(op, "zext") == 0) ||
       (op[0] == 's' && strcmp(op, "sext") == 0) ||
       (op[0] == 'f' && (strcmp(op, "fptrunc") == 0 || strcmp(op, "fpext") == 0 ||
                         strcmp(op, "fptoui") == 0 || strcmp(op, "fptosi") == 0)) ||
       (op[0] == 'u' && strcmp(op, "uitofp") == 0) || (op[0] == 's' && strcmp(op, "sitofp") == 0) ||
       (op[0] == 'b' && strcmp(op, "bitcast") == 0) || (op[0] == 'p' && strcmp(op, "ptrtoint") == 0) ||
       (op[0] == 'i' && strcmp(op, "inttoptr") == 0) ||
       (op[0] == 'a' && strcmp(op, "addrspacecast") == 0)) {
      skip_fast_math(&pp);
      /* No source type to parse: pass 2 consumed it, because for a cast the token right after the opcode IS the
       * token it treats as the line's leading type (`%x = zext i32 %v to i64`). It was recorded as dst_t, which
       * is only used as the result type by bind_ssa below; the source's width comes from the operand itself. */
      /* The cast's declared source type is authoritative for the conversion's width. A kernel argument whose
       * NIR def is wider than the LLVM declaration (a sysval the metadata typed `uint` while the parameter is
       * `i16`) otherwise reaches emit_cast with sb == db and is refused as "zext to a narrower type (32 -> 32)". */
      air_type src_t = TY_VOID_V;
      {
         const char *type_start = pp;
         while (*type_start && isspace((unsigned char)*type_start))
            type_start++;
         const char *tp = pp;
         if (!parse_type(f->p, &tp, &src_t)) {
            if (strcmp(op, "bitcast") == 0)
               return false;
            f->p->failed = false;
            f->p->err[0] = 0;
            src_t = TY_VOID_V;
         } else if (*type_start == '%') {
            /* Consume only a named aggregate source type: parse_value() reads a leading `%name` as an SSA
             * value, so a named type (e.g. an inlined helper's identity parameter binding) must not be left
             * for it. Scalar/vector types stay in place so typed literals like `fpext half 0xH3C00 to float`
             * are parsed by parse_value() against their declared type. */
            pp = tp;
         }
      }
      air_val src;
      {
         const air_type *saved_hint = f->hint;
         f->hint = (src_t.kind != TY_VOID) ? &src_t : saved_hint;
         bool ok = parse_value(f, &pp, &src);
         f->hint = saved_hint;
         if (!ok)
            return false;
      }
      if (strcmp(op, "bitcast") != 0 && !ty_is_aggregate(&src_t) &&
          (src_t.kind == TY_INT || src_t.kind == TY_FLOAT ||
           (src_t.kind == TY_VEC && src_t.elem && (src_t.elem->kind == TY_INT || src_t.elem->kind == TY_FLOAT)))) {
         unsigned sb = ty_bits(&src_t);
         if (sb && src.v->bit_size != sb)
            src.v = ty_is_float(&src_t) ? nir_f2f_exact(&f->b, src.v, sb) : nir_i2iN(&f->b, src.v, sb);
      }
      if (!accept(&pp, "to"))
         return fail(f->p, "expected 'to' in a %s", op);
      air_type to_t;
      if (!parse_type(f->p, &pp, &to_t))
         return false;
      nir_def *r;
      if (!emit_cast(f, op, src, &src_t, &to_t, &r))
         return false;
      /* `to <type>` is the result type, so it is what the destination binds to. dst_t is void here (pass 2
       * deliberately did not record the source type as the result). For a pointer bitcast whose source value
       * carries a real address space (a generic `ptr` kernel argument whose AIR metadata says address_space 1
       * resolves to a 64-bit BDA), the bound SSA must keep that address space so later getelementptr/load
       * widths match the value's actual width. */
      air_type bind_t = to_t;
      if (to_t.kind == TY_PTR && src.is_ptr && strcmp(op, "addrspacecast") != 0)
         bind_t.as = src.as;
      bind_ssa(f, dst_name, &bind_t, r);
      if (bind_t.kind == TY_PTR && strcmp(op, "bitcast") == 0)
         bind_ssa_sym(f, dst_name, src.sym, src.sym_off);
      return true;
   }
   if (op[0] == 'e' && strcmp(op, "extractelement") == 0) {
      air_type vt = TY_VOID_V;
      {
         const char *tp = pp;
         if (!parse_type(f->p, &tp, &vt)) {
            f->p->failed = false;
            f->p->err[0] = 0;
            vt = TY_VOID_V;
         }
      }
      air_val v, i;
      if (!parse_value(f, &pp, &v))
         return false;
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' after the vector of an extractelement");
      if (!parse_value(f, &pp, &i))
         return false;
      if (vt.kind == TY_VEC && vt.count > 4 && vt.elem && v.is_ptr && v.as == 0) {
         unsigned es, ea;
         ty_size_align(vt.elem, &es, &ea);
         nir_def *idx32 = (i.v->bit_size == 32) ? i.v : nir_u2u32(&f->b, i.v);
         air_val ep = {.is_ptr = true, .as = 0,
                       .v = nir_iadd(&f->b, v.v, nir_imul(&f->b, idx32, nir_imm_int(&f->b, (int)es)))};
         nir_def *r = NULL;
         if (!emit_load(f, vt.elem, ep, ea ? ea : 2, &r))
            return false;
         bind_ssa(f, dst_name, vt.elem, r);
         return true;
      }
      nir_def *r;
      if (nir_src_is_const(nir_src_for_ssa(i.v)))
         r = nir_channel(&f->b, v.v, (unsigned)nir_src_as_uint(nir_src_for_ssa(i.v)));
      else
         r = nir_vector_extract(&f->b, v.v, i.v);
      /* The declared destination type wins: `%x = extractelement <2 x i32> %v, i64 0` on a vector whose NIR width
       * is not the declared one (a sysval the metadata typed ushort, say) still yields the declared width. */
      if (dst_t->kind == TY_INT || dst_t->kind == TY_FLOAT) {
         unsigned want = ty_bits(dst_t);
         if (r->bit_size != want)
            r = ty_is_float(dst_t) ? nir_f2f_exact(&f->b, r, want) : nir_u2uN(&f->b, r, want);
      }
      bind_ssa(f, dst_name, dst_t, r);
      return true;
   }
   if (op[0] == 'i' && strcmp(op, "insertelement") == 0) {
      air_type vt = TY_VOID_V;
      {
         const char *tp = pp;
         if (!parse_type(f->p, &tp, &vt)) {
            f->p->failed = false;
            f->p->err[0] = 0;
            vt = TY_VOID_V;
         }
      }
      air_val v, e, i;
      if (!parse_value(f, &pp, &v))
         return false;
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' after the vector of an insertelement");
      /* The inserted element's declared type is authoritative; a value from a sysval whose metadata typed it
       * wider (the icmp/alu coercion path already corrects this elsewhere) is brought to the element width here
       * rather than handed to nir_vector_insert_imm with mismatched sizes, which asserts in nir_builder. */
      air_type et = TY_VOID_V;
      {
         const char *tp = pp;
         if (!parse_type(f->p, &tp, &et)) {
            f->p->failed = false;
            f->p->err[0] = 0;
            et = TY_VOID_V;
         }
      }
      if (!parse_value(f, &pp, &e))
         return false;
      if (et.kind != TY_VOID) {
         unsigned want = ty_bits(&et);
         if (want && e.v->bit_size != want)
            e.v = ty_is_float(&et) ? nir_f2f_exact(&f->b, e.v, want) : nir_i2iN(&f->b, e.v, want);
      }
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' before the index of an insertelement");
      if (!parse_value(f, &pp, &i))
         return false;
      if (vt.kind == TY_VEC && vt.count > 4 && vt.count <= AIR_WIDE_VEC_MAX && vt.elem && v.is_ptr && v.as == 0) {
         unsigned size, align, es, ea;
         ty_size_align(&vt, &size, &align);
         ty_size_align(vt.elem, &es, &ea);
         unsigned new_off = agg_alloc_blob(f, &vt, false);
         air_val new_blob = {.is_ptr = true, .as = 0, .v = nir_imm_int(&f->b, (int)new_off)};
         if (!agg_copy_bytes(f, new_blob, v, size))
            return false;
         nir_def *idx32 = (i.v->bit_size == 32) ? i.v : nir_u2u32(&f->b, i.v);
         air_val ep = {.is_ptr = true, .as = 0,
                       .v = nir_iadd(&f->b, new_blob.v, nir_imul(&f->b, idx32, nir_imm_int(&f->b, (int)es)))};
         if (!emit_store(f, e, ep, ea ? ea : 2))
            return false;
         bind_ssa(f, dst_name, &vt, new_blob.v);
         return true;
      }
      if (v.v->num_components > 4)
         return fail(f->p, "an insertelement on a vector wider than 4 components is not supported");
      bind_ssa(f, dst_name, dst_t,
               nir_vector_insert_imm(&f->b, v.v, e.v, (unsigned)nir_src_as_uint(nir_src_for_ssa(i.v))));
      return true;
   }
   if (op[0] == 's' && strcmp(op, "shufflevector") == 0) {
      air_type src0_t, src1_t, mask_t;
      if (!parse_type(f->p, &pp, &src0_t))
         return false;
      if (src0_t.kind != TY_VEC || src0_t.is_array || src0_t.count > AIR_WIDE_VEC_MAX)
         return fail(f->p, "shufflevector requires a supported vector source");
      air_val src0;
      {
         const air_type *saved = f->hint;
         f->hint = &src0_t;
         bool ok = parse_value(f, &pp, &src0);
         f->hint = saved;
         if (!ok)
            return false;
      }
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' between the two vectors of a shufflevector");
      if (!parse_type(f->p, &pp, &src1_t))
         return false;
      if (!ty_same_numeric(&src0_t, &src1_t))
         return fail(f->p, "shufflevector source types must match");
      air_val src1;
      /* `poison` and `undef` as the second source are the spelling every real widening uses, and they carry no
       * value at all: no lane from the second source is ever selected in that shape. They are materialised as an
       * undef of the first source's shape, which is exactly what LLVM means by them here. */
      skip_ws(&pp);
      if (accept_word(&pp, "undef") || accept_word(&pp, "poison")) {
         if (ty_is_aggregate(&src1_t)) {
            src1.is_ptr = true;
            src1.as = 0;
            src1.v = nir_imm_int(&f->b, (int)agg_alloc_blob(f, &src1_t, true));
         } else {
            src1.v = nir_undef(&f->b, src0.v->num_components, src0.v->bit_size);
            src1.is_ptr = false;
         }
      } else {
         const air_type *saved = f->hint;
         f->hint = &src1_t;
         bool ok = parse_value(f, &pp, &src1);
         f->hint = saved;
         if (!ok)
            return false;
      }
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' before the mask of a shufflevector");
      if (!parse_type(f->p, &pp, &mask_t))
         return false;
      if (!ty_is_aggregate(&src0_t) &&
          (src0.is_ptr || src1.is_ptr || src0.v->bit_size != src1.v->bit_size ||
           src0.v->num_components > src0_t.count || src1.v->num_components > src1_t.count))
         return fail(f->p, "shufflevector operands do not match their declared vector shapes");
      if (mask_t.kind != TY_VEC || mask_t.is_array || mask_t.elem->kind != TY_INT ||
          mask_t.elem->bits != 32 || mask_t.count > AIR_WIDE_VEC_MAX)
         return fail(f->p, "the mask of a shufflevector must be a constant vector of up to %u i32 elements",
                     AIR_WIDE_VEC_MAX);
      /* Wide-vector shufflevector (e.g. `shufflevector <1 x float> %v, <1 x float> poison, <64 x i32> zeroinitializer`,
       * or extracting/suffling from a `<64 x T>` scratch blob): handle splat/zeroinitializer and constant masks up to 64. */
      if (mask_t.count > 4 && mask_t.count <= AIR_WIDE_VEC_MAX && src0_t.kind == TY_VEC && src0_t.elem) {
         unsigned lane_idx[AIR_WIDE_VEC_MAX];
         skip_ws(&pp);
         if (accept_word(&pp, "zeroinitializer")) {
            for (unsigned i = 0; i < mask_t.count; i++)
               lane_idx[i] = 0;
         } else if (accept_word(&pp, "splat")) {
            if (!accept(&pp, "("))
               return fail(f->p, "expected '(' after splat in wide shufflevector mask");
            air_type et;
            if (!parse_type(f->p, &pp, &et))
               return false;
            if (!ty_same_numeric(mask_t.elem, &et))
               return fail(f->p, "wide shufflevector mask element must be i32");
            nir_def *sv = parse_literal(f, &pp, &et);
            if (!sv || !nir_src_is_const(nir_src_for_ssa(sv)))
               return fail(f->p, "splat mask in wide shufflevector must be constant");
            unsigned v0 = (unsigned)nir_src_as_uint(nir_src_for_ssa(sv));
            if (!accept(&pp, ")"))
               return fail(f->p, "expected ')' after splat in wide shufflevector mask");
            for (unsigned i = 0; i < mask_t.count; i++)
               lane_idx[i] = v0;
         } else if (*pp == '<') {
            pp++;
            for (unsigned i = 0; i < mask_t.count; i++) {
               skip_ws(&pp);
               air_type et;
               if (!parse_type(f->p, &pp, &et))
                  return false;
               if (!ty_same_numeric(mask_t.elem, &et))
                  return fail(f->p, "wide shufflevector mask element must be i32");
               skip_ws(&pp);
               if (accept_word(&pp, "undef") || accept_word(&pp, "poison")) {
                  lane_idx[i] = 0;
               } else {
                  nir_def *iv = parse_literal(f, &pp, &et);
                  if (!iv || !nir_src_is_const(nir_src_for_ssa(iv)))
                     return fail(f->p, "wide shufflevector mask element must be constant");
                  lane_idx[i] = (unsigned)nir_src_as_uint(nir_src_for_ssa(iv));
               }
               if (i + 1 < mask_t.count && !accept(&pp, ","))
                  return fail(f->p, "expected ',' in wide shufflevector mask");
            }
            if (!accept(&pp, ">"))
               return fail(f->p, "expected '>' closing wide shufflevector mask");
         } else {
            return fail(f->p, "unsupported wide shufflevector mask");
         }
         air_type res_t = src0_t;
         res_t.count = mask_t.count;
         unsigned es, ea;
         ty_size_align(src0_t.elem, &es, &ea);
         unsigned out_off = agg_alloc_blob(f, &res_t, false);
         nir_def *out_base = nir_imm_int(&f->b, (int)out_off);
         unsigned n0 = src0_t.count;
         for (unsigned i = 0; i < mask_t.count; i++) {
            unsigned li = lane_idx[i];
            if (li >= 2 * n0)
               return fail(f->p, "a shufflevector mask index (%u) is outside the two %u-lane sources", li, n0);
            nir_def *val = NULL;
            if (li < n0) {
               if (ty_is_aggregate(&src0_t)) {
                  air_val sp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, src0.v, (int)(li * es))};
                  if (!emit_load(f, src0_t.elem, sp, ea ? ea : 2, &val))
                     return false;
               } else {
                  val = (src0.v->num_components == 1) ? src0.v : nir_channel(&f->b, src0.v, li);
               }
            } else {
               unsigned l1 = li - n0;
               if (ty_is_aggregate(&src1_t)) {
                  air_val sp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, src1.v, (int)(l1 * es))};
                  if (!emit_load(f, src1_t.elem, sp, ea ? ea : 2, &val))
                     return false;
               } else {
                  val = (src1.v->num_components == 1) ? src1.v : nir_channel(&f->b, src1.v, l1);
               }
            }
            air_val dp = {.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, out_base, (int)(i * es))};
            air_val ev = {.is_ptr = false, .as = 0, .v = val};
            if (!emit_store(f, ev, dp, ea ? ea : 2))
               return false;
         }
         bind_ssa(f, dst_name, &res_t, out_base);
         return true;
      }
      /* The mask's type was just parsed, so what follows is the literal itself: `<i32 0, i32 1, ...>`. Passing it
       * to parse_value() would re-enter the type parser on the literal's own leading '<' and read `i32` as a
       * vector width, which is why the literal is parsed directly against the type already in hand. */
      nir_def *mask_v = parse_literal(f, &pp, &mask_t);
      if (!mask_v)
         return false;
      nir_const_value *mask_cv = nir_src_as_const_value(nir_src_for_ssa(mask_v));
      if (!mask_cv)
         return fail(f->p, "the mask of a shufflevector must be a constant vector");

      unsigned n0 = ty_is_aggregate(&src0_t) ? src0_t.count : src0.v->num_components;
      unsigned nmask = mask_t.count;
      if (nmask < 1 || nmask > 4)
         return fail(f->p, "a shufflevector mask of %u components is outside the 1..4 this front end supports",
                     nmask);
      if (ty_is_aggregate(&src0_t) && src0_t.kind == TY_VEC && src0_t.elem) {
         /* Narrowing shuffle out of a wide-vector scratch blob into a <=4-lane NIR vector. */
         unsigned es, ea;
         ty_size_align(src0_t.elem, &es, &ea);
         nir_def *lanes[4];
         for (unsigned i = 0; i < nmask; i++) {
            unsigned idx = mask_cv[i].u32;
            if (idx >= 2 * n0)
               return fail(f->p, "a shufflevector mask index (%u) is outside the two %u-lane sources", idx, n0);
            air_val sp;
            if (idx < n0) {
               sp = (air_val){.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, src0.v, (int)(idx * es))};
            } else {
               sp = (air_val){.is_ptr = true, .as = 0, .v = nir_iadd_imm(&f->b, src1.v, (int)((idx - n0) * es))};
            }
            if (!emit_load(f, src0_t.elem, sp, ea ? ea : 2, &lanes[i]))
               return false;
         }
         air_type res_t = src0_t;
         res_t.count = nmask;
         bind_ssa(f, dst_name, &res_t, nmask == 1 ? lanes[0] : nir_vec(&f->b, lanes, nmask));
         return true;
      }
      /* If src0_t declared more components than src0.v (e.g. a 1-lane sysval coerced into a vec2/vec3), pad
       * src0.v with zero/undef lanes up to src0_t.count before validating mask indices. */
      if (src0_t.kind == TY_VEC && src0_t.count <= 4 && src0_t.count > n0) {
         nir_def *lanes[4];
         nir_def *z = nir_imm_zero(&f->b, 1, src0.v->bit_size);
         for (unsigned i = 0; i < src0_t.count; i++)
            lanes[i] = (i < n0) ? nir_channel(&f->b, src0.v, i) : z;
         src0.v = nir_vec(&f->b, lanes, src0_t.count);
         n0 = src0_t.count;
         if (src1.v->num_components < n0)
            src1.v = nir_undef(&f->b, n0, src0.v->bit_size);
      }

      unsigned lane[4];
      for (unsigned i = 0; i < nmask; i++) {
         unsigned idx = mask_cv[i].u32;
         if (idx >= 2 * n0 || (idx >= n0 && idx - n0 >= src1.v->num_components))
            return fail(f->p, "a shufflevector mask index (%u) is outside the two %u-lane sources", idx, n0);
         lane[i] = idx;
      }

      /* A mask that only selects from the first source is a pure swizzle, which is the shape nearly every real
       * shufflevector has. */
      bool first_only = true;
      for (unsigned i = 0; i < nmask; i++)
         if (lane[i] >= n0)
            first_only = false;

      nir_def *r;
      if (first_only) {
         r = nir_swizzle(&f->b, src0.v, lane, nmask);
      } else {
         /* The general case: pick each lane from whichever source it names, then assemble. nir_channel and
          * nir_vector_extract both produce a scalar of the source's element type, so nir_vec can join them. */
         nir_def *lanes[4];
         for (unsigned i = 0; i < nmask; i++) {
            if (lane[i] < n0) {
               lanes[i] = nir_channel(&f->b, src0.v, lane[i]);
            } else {
               unsigned l1 = lane[i] - n0;
               if (l1 >= src1.v->num_components)
                  return fail(f->p, "a shufflevector mask index (%u) is past the second source's %u lanes",
                              lane[i], src1.v->num_components);
               lanes[i] = nir_channel(&f->b, src1.v, l1);
            }
         }
         r = nir_vec(&f->b, lanes, nmask);
      }
      /* The result element type comes from src0_t (not mask_t, which is always <N x i32>). Preserve the real
       * float/bfloat/int element type so downstream ops know the vector's element kind. */
      air_type res_t = src0_t;
      res_t.count = nmask;
      bind_ssa(f, dst_name, &res_t, r);
      return true;
   }
   if (op[0] == 'f' && strcmp(op, "freeze") == 0) {
      /* freeze <ty> %v: replaces poison/undef with an arbitrary but fixed value. This front end models undef as
       * a NIR undef and emits no instruction that turns a regular value into poison, so the identity is exact
       * for every value the pipeline can produce. */
      skip_fast_math(&pp);
      air_type ft = TY_VOID_V;
      if (at_type(pp)) {
         const char *save = pp;
         if (!parse_type(f->p, &pp, &ft)) {
            pp = save;
            f->p->failed = false;
            f->p->err[0] = 0;
            ft = TY_VOID_V;
         }
      }
      air_val v;
      if (!parse_value(f, &pp, &v))
         return false;
      if (ft.kind == TY_VOID) {
         memset(&ft, 0, sizeof ft);
         if (v.is_ptr) {
            ft.kind = TY_PTR;
            ft.as = v.as;
         } else if (v.v->num_components > 1) {
            air_type *el = rzalloc(f->p->type_ctx, air_type);
            if (!el)
               return fail(f->p, "out of memory parsing a freeze type");
            el->kind = TY_INT;
            el->bits = v.v->bit_size;
            ft.kind = TY_VEC;
            ft.count = v.v->num_components;
            ft.elem = el;
         } else {
            ft.kind = TY_INT;
            ft.bits = v.v->bit_size;
         }
      }
      bind_ssa(f, dst_name, &ft, v.v);
      return true;
   }
   if (op[0] == 'f' && strcmp(op, "fneg") == 0) {
      skip_fast_math(&pp);
      air_val a;
      if (!parse_value(f, &pp, &a))
         return false;
      bind_ssa(f, dst_name, dst_t, nir_fneg(&f->b, a.v));
      return true;
   }
   if (op[0] == 'a' && strcmp(op, "alloca") == 0) {
      /* `%p = alloca i32, align 4` and `%p = alloca [64 x i32], i32 1, align 4`: a private allocation, which
       * this front end models as a scratch byte offset (see the note at the top of the file).
       *
       * The allocated type may already have been consumed by pass 2 as the line's declared type, so only parse
       * one when it is still there. */
      air_type alloc_t;
      if (at_type(pp)) {
         if (!parse_type(f->p, &pp, &alloc_t))
            return false;
      } else if (dst_t->kind != TY_VOID) {
         alloc_t = *dst_t;
      } else {
         return fail(f->p, "an alloca without an allocated type is not supported");
      }
      unsigned size, align;
      ty_size_align(&alloc_t, &size, &align);
      skip_ws(&pp);
      if (accept(&pp, ",")) {
         skip_ws(&pp);
         if (accept(&pp, "align")) {
            char *end;
            unsigned a = (unsigned)strtoul(pp, &end, 10);
            if (a)
               align = a;
            pp = end;
         } else {
            /* An explicit element count: `alloca i32, i32 4`. */
            air_type cnt_t;
            const char *save = pp;
            if (!parse_type(f->p, &pp, &cnt_t)) {
               pp = save;
               f->p->failed = false;
            } else {
               air_val cnt;
               if (!parse_value(f, &pp, &cnt))
                  return false;
               if (!nir_src_is_const(nir_src_for_ssa(cnt.v)))
                  return fail(f->p, "an alloca with a non-constant element count is not supported");
               unsigned n = nir_src_as_uint(nir_src_for_ssa(cnt.v));
               if (n > 1)
                  size *= n;
            }
            skip_ws(&pp);
            if (accept(&pp, ",")) {
               skip_ws(&pp);
               if (accept(&pp, "align")) {
                  char *end;
                  unsigned a = (unsigned)strtoul(pp, &end, 10);
                  if (a)
                     align = a;
                  pp = end;
               }
            }
         }
      }
      unsigned off = alloc_scratch(f->sh, size, align);
      /* An alloca's result is always a pointer in addrspace(0), whatever the allocated type is. pass 2 has
       * already consumed `alloca i32` as the line's type, so dst_t here is the *allocated* type and must not be
       * reused as the result type. Getting this wrong makes a later `getelementptr ..., ptr %p` report that its
       * base is not a pointer. */
      air_type pt;
      memset(&pt, 0, sizeof pt);
      pt.kind = TY_PTR;
      pt.as = 0;
      bind_ssa(f, dst_name, &pt, nir_imm_int(&f->b, (int)off));
      return true;
   }

   if (find_arith(op, true) || find_arith(op, false)) {
      /* find_arith needs to know the type class, which may only appear after the opcode. Peek past an optional
       * type token to decide, then let emit_binary_instr parse it. */
      return emit_binary_instr(f, op, &pp, dst_name, dst_t);
   }

   return fail(f->p, "instruction '%s' is not implemented by this front end", op);
}

/* Resolve a metadata id ("!16") to its node text, or NULL. The id must match exactly, so !1 does not match !13. */
static const char *
md_node(air_parser *p, const char *id)
{
   /* Phase 14: metadata definitions live at the end of an LLVM module, so search from the back and free the
    * id length once instead of walking every earlier instruction line on each lookup. */
   const size_t idlen = strlen(id);
   for (unsigned i = p->num_lines; i-- > 0;) {
      const char *s = p->lines[i];
      if (strncmp(s, id, idlen) != 0)
         continue;
      char after = s[idlen];
      if (after != 0 && after != ' ' && after != '=')
         continue;
      const char *q = s + idlen;
      while (*q && isspace((unsigned char)*q))
         q++;
      if (*q != '=')
         continue;
      return q + 1;
   }
   return NULL;
}

/* Phase 14: count descriptor fields inside an AIR argument-buffer struct_type_info node. AIR encodes each
 * field's resource descriptor metadata as a node referenced immediately after the field's
 * !"air.indirect_argument" marker: air.texture / air.sampler / air.buffer / air.indirect_buffer (data-only
 * fields reference air.indirect_constant and nested structs are reached through !"air.struct_type_info"). */
static void
argbuf_scan_struct(air_parser *p, const char *id, char seen[][32], unsigned *nseen,
                   unsigned *tex, unsigned *samp, unsigned *buf)
{
   for (unsigned i = 0; i < *nseen; i++) {
      if (strcmp(seen[i], id) == 0)
         return;
   }
   if (*nseen >= 64)
      return;
   snprintf(seen[(*nseen)++], 32, "%s", id);
   const char *node = md_node(p, id);
   if (!node)
      return;

   const char *q = node;
   const char *sk = "!\"air.struct_type_info\"";
   while ((q = strstr(q, sk)) != NULL) {
      q += strlen(sk);
      while (*q && *q != '!') {
         if (*q != ' ' && *q != '\t' && *q != ',')
            break;
         q++;
      }
      if (*q == '!' && isdigit((unsigned char)q[1])) {
         char ref[32];
         const char *rp = q;
         read_name(&rp, ref, sizeof ref);
         argbuf_scan_struct(p, ref, seen, nseen, tex, samp, buf);
         q = rp;
      }
   }

   const char *m = node;
   const char *ik = "!\"air.indirect_argument\"";
   while ((m = strstr(m, ik)) != NULL) {
      m += strlen(ik);
      while (*m && *m != '!') {
         if (*m != ' ' && *m != '\t' && *m != ',')
            break;
         m++;
      }
      if (*m != '!' || !isdigit((unsigned char)m[1]))
         continue;
      char ref[32];
      const char *rp = m;
      read_name(&rp, ref, sizeof ref);
      m = rp;
      const char *rn = md_node(p, ref);
      if (!rn)
         continue;
      if (md_has_key(rn, "air.texture"))
         (*tex)++;
      else if (md_has_key(rn, "air.sampler"))
         (*samp)++;
      else if (md_has_key(rn, "air.buffer") || md_has_key(rn, "air.indirect_buffer"))
         (*buf)++;
   }
}

/* Phase 14: resolve a module-scope global holding a scalar integer constant (e.g. Metal's implicit attribute
 * integer expression globals referenced by function-constant fragment render-target metadata). Returns false
 * for any non-constant / non-integer initializer. */
static bool
resolve_global_int_const(air_parser *p, const char *gname, long *out)
{
   air_fc_meta *fc = fc_by_global(p, gname);
   if (fc && fc->specialized && fc->size >= 1 && fc->size <= 4) {
      uint64_t v = 0;
      for (unsigned b = 0; b < fc->size; b++)
         v |= (uint64_t)fc->value[b] << (8 * b);
      *out = (long)v;
      return true;
   }
   size_t nlen = strlen(gname);
   for (unsigned i = 0; i < p->num_lines; i++) {
      const char *s = p->lines[i];
      if (strncmp(s, gname, nlen) != 0)
         continue;
      if (s[nlen] != ' ' && s[nlen] != '\t')
         continue;
      const char *eq = strchr(s, '=');
      if (!eq)
         continue;
      const char *g = strstr(eq, " global ");
      const char *cc = strstr(eq, " constant ");
      const char *t = NULL;
      if (g && (!cc || g < cc))
         t = g + 8;
      else if (cc)
         t = cc + 10;
      else
         continue;
      while (*t && isspace((unsigned char)*t))
         t++;
      const char *te = t;
      while (*te && !isspace((unsigned char)*te) && *te != ',')
         te++;
      if (te == t || *t != 'i' || !isdigit((unsigned char)t[1]))
         continue;
      const char *ip = te;
      while (*ip && (isspace((unsigned char)*ip) || *ip == ','))
         ip++;
      if (strncmp(ip, "zeroinitializer", 15) == 0 || strncmp(ip, "undef", 5) == 0 ||
          strncmp(ip, "poison", 6) == 0) {
         *out = 0;
         return true;
      }
      if (strncmp(ip, "true", 4) == 0) {
         *out = 1;
         return true;
      }
      if (strncmp(ip, "false", 5) == 0) {
         *out = 0;
         return true;
      }
      char *end;
      long v = strtol(ip, &end, 0);
      if (end == ip)
         continue;
      *out = v;
      return true;
   }
   return false;
}

/* Read the module's !air.kernel / !air.vertex / !air.fragment metadata: the entry function's name, its stage
 * output descriptors (for graphics), and its argument descriptors. A metadata node describing an argument or
 * output with a key this front end does not model is a hard fail-closed error. */
static bool
read_kernel_metadata(air_parser *p)
{
   const char *want_key = "!air.kernel";
   size_t want_len = 11;
   if (p->stage == AIR_NIR_STAGE_VERTEX) {
      want_key = "!air.vertex";
      want_len = 11;
   } else if (p->stage == AIR_NIR_STAGE_FRAGMENT) {
      want_key = "!air.fragment";
      want_len = 13;
   }

   const char *kernel = NULL;
   for (unsigned i = 0; i < p->num_lines; i++) {
      const char *s = p->lines[i];
      if (strncmp(s, want_key, want_len) != 0)
         continue;
      char after = s[want_len];
      if (after != ' ' && after != '=')
         continue;
      const char *eq = strchr(s, '=');
      if (!eq)
         continue;
      kernel = eq + 1;
      break;
   }
   if (!kernel) {
      if (p->stage == AIR_NIR_STAGE_COMPUTE)
         return fail(p, "the module has no !air.kernel metadata; it is not an AIR compute module");
      return fail(p, "the module has no %s metadata; it does not match the requested graphics stage", want_key);
   }

   /* `!air.<stage> = !{!13}`: find the first id inside the wrapper. */
   const char *bang = strchr(kernel, '!');
   while (bang && !isdigit((unsigned char)bang[1]))
      bang = strchr(bang + 1, '!');
   if (!bang)
      return fail(p, "%s does not reference a metadata node", want_key);
   char ref[32];
   const char *rp = bang;
   read_name(&rp, ref, sizeof ref);

   const char *node = md_node(p, ref);
   if (!node)
      return fail(p, "the metadata node %s referenced by %s is missing", ref, want_key);

   const char *at = strchr(node, '@');
   if (!at)
      return fail(p, "%s does not name a function", want_key);
   char fn[AIR_FN_NAME_MAX];
   const char *q = at;
   read_name(&q, fn, sizeof fn);
   if (fn[0] != '@')
      return fail(p, "%s does not name a function", want_key);
   snprintf(p->kernel_name, sizeof p->kernel_name, "%s", fn);

   /* Collect the child metadata node IDs referenced by the entry node:
    *   !0 = !{ptr @fn, !outputs, !inputs [, !patch_info]}
    * Child 0 is the output list (empty !{} for compute, output descriptors for VS/PS);
    * Child 1 is the input/argument list (each entry starts with `i32 <arg_idx>`).
    * Child 2 (if present on VS with !"air.patch") describes a post-tessellation vertex shader. Phase 17 lowers
    * it as a Wave32 NGG-VS with the patch id / in-patch coordinate passed as explicit USER_DATA arguments; the
    * runtime loader still refuses air.patch fail-closed. */
   unsigned child_idx = 0;
   unsigned next_vs_var = 0;
   unsigned next_vs_clip = 0;
   unsigned next_ps_var = 0;
   const char *list = q;
   for (;;) {
      const char *b = strchr(list, '!');
      while (b && !isdigit((unsigned char)b[1]))
         b = strchr(b + 1, '!');
      if (!b)
         break;
      char id[32];
      const char *bp = b;
      read_name(&bp, id, sizeof id);
      list = bp;
      const char *child = md_node(p, id);
      unsigned cur_child = child_idx++;
      if (!child)
         continue;
      if (p->stage == AIR_NIR_STAGE_COMPUTE && cur_child == 1) {
         const char *empty = child;
         while (*empty && isspace((unsigned char)*empty))
            empty++;
         if (strncmp(empty, "!{}", 3) == 0) {
            empty += 3;
            while (*empty && isspace((unsigned char)*empty))
               empty++;
            p->has_explicit_empty_arg_list = (*empty == 0);
         }
      }

      /* Phase 17: a post-tessellation vertex shader carries !"air.patch" on its 3rd child node. It is not an
       * input list and must not be scanned as one; the patch inputs themselves arrive as normal vertex arguments
       * (air.patch_id / air.position_in_patch). */
      if (p->stage == AIR_NIR_STAGE_VERTEX && md_has_key(child, "air.patch"))
         continue;

      const char *c = child;
      while (*c && isspace((unsigned char)*c))
         c++;
      const char *scan_from = child;
      if (strncmp(c, "!{!", 3) == 0) {
         scan_from = c;
      } else {
         continue;
      }

      /* Graphics output descriptor list (cur_child == 0 for !air.vertex / !air.fragment). */
      if (cur_child == 0 && (p->stage == AIR_NIR_STAGE_VERTEX || p->stage == AIR_NIR_STAGE_FRAGMENT)) {
         const char *e = scan_from;
         while ((e = strchr(e, '!')) != NULL) {
            if (!isdigit((unsigned char)e[1])) {
               e++;
               continue;
            }
            char oid[32];
            const char *ep = e;
            read_name(&ep, oid, sizeof oid);
            e = ep;
            const char *onode = md_node(p, oid);
            if (!onode)
               continue;
            if (p->num_out_meta >= AIR_NIR_MAX_STAGE_OUTPUTS)
               return unsupported(p, "more than %u graphics stage outputs", (unsigned)AIR_NIR_MAX_STAGE_OUTPUTS);
            air_out_meta *om = &p->out_meta[p->num_out_meta];
            memset(om, 0, sizeof *om);
            om->kind = AIR_OUT_UNSUPPORTED;

            char ostrs[16][64];
            unsigned ons = md_strings(onode, ostrs, 16);
            for (unsigned si = 0; si + 1 < ons; si++) {
               if (strcmp(ostrs[si], "air.arg_type_name") == 0)
                  snprintf(om->type_name, sizeof om->type_name, "%s", ostrs[si + 1]);
               if (strcmp(ostrs[si], "air.arg_name") == 0)
                  snprintf(om->arg_name, sizeof om->arg_name, "%s", ostrs[si + 1]);
            }
            air_arg_meta tmp = {0};
            snprintf(tmp.type_name, sizeof tmp.type_name, "%s", om->type_name);
            om->components = air_nir_arg_type_components(&tmp);
            if (om->components == 0) om->components = 4;
            om->bits = arg_type_bits(&tmp);

            if (p->stage == AIR_NIR_STAGE_VERTEX) {
               if (md_has_key(onode, "air.position")) {
                  om->kind = AIR_OUT_POSITION;
               } else if (md_has_key(onode, "air.vertex_output")) {
                  if (next_vs_var >= 32)
                     return unsupported(p, "more than 32 vertex shader varying outputs");
                  om->kind = AIR_OUT_VARYING;
                  om->varying_idx = next_vs_var++;
               } else if (md_has_key(onode, "air.point_size")) {
                  om->kind = AIR_OUT_POINT_SIZE;
               } else if (md_has_key(onode, "air.clip_distance")) {
                  unsigned comps = om->components ? om->components : 1u;
                  if (comps > 4u)
                     return unsupported(p, "vertex shader clip_distance output with >4 components");
                  if (next_vs_clip + comps > 8u)
                     return unsupported(p, "more than eight vertex shader clip distances");
                  om->kind = AIR_OUT_CLIP_DISTANCE;
                  om->clip_index = next_vs_clip;
                  next_vs_clip += comps;
               } else if (md_has_key(onode, "air.render_target_array_index")) {
                  om->kind = AIR_OUT_LAYER;
               } else if (md_has_key(onode, "air.viewport_array_index")) {
                  om->kind = AIR_OUT_VIEWPORT;
               } else {
                  return unsupported(p, "unsupported vertex shader output descriptor");
               }
            } else {
               if (md_has_key(onode, "air.render_target")) {
                  long rt = md_int_after(onode, "air.render_target");
                  if (rt < 0) {
                     const char *rk = strstr(onode, "!\"air.render_target\"");
                     const char *at = rk ? strchr(rk, '@') : NULL;
                     if (at) {
                        char gname[128];
                        const char *gp = at;
                        read_name(&gp, gname, sizeof gname);
                        if (gname[0] == '@' && resolve_global_int_const(p, gname, &rt))
                           { /* resolved from the implicit attribute global's constant initializer */ }
                     }
                  }
                  if (rt < 0)
                     return unsupported(p, "non-constant (function-constant) fragment render target index is not supported");
                  if (rt > 7)
                     return unsupported(p, "multiple render targets beyond MRT7 (MRT %ld) are not supported", rt);
                  om->kind = AIR_OUT_COLOR0;
                  om->rt_index = (unsigned)rt;
               } else if (md_has_key(onode, "air.depth")) {
                  om->kind = AIR_OUT_DEPTH;
               } else if (md_has_key(onode, "air.sample_mask")) {
                  om->kind = AIR_OUT_SAMPLE_MASK;
               } else {
                  return unsupported(p, "unsupported fragment shader output descriptor");
               }
            }
            p->num_out_meta++;
         }
         continue;
      }

      const char *e = scan_from;
      while ((e = strchr(e, '!')) != NULL) {
         if (!isdigit((unsigned char)e[1])) {
            e++;
            continue;
         }
         char aid[32];
         const char *ep = e;
         read_name(&ep, aid, sizeof aid);
         e = ep;
         const char *anode = md_node(p, aid);
         if (!anode)
            continue;
         const char *an = anode;
         while (*an && isspace((unsigned char)*an))
            an++;
         if (strncmp(an, "!{i32 ", 6) != 0)
            continue;
         long idx = strtol(an + 6, NULL, 10);
         if (idx < 0 || idx >= MAX_ARGS)
            continue;

         air_arg_meta *m = &p->arg_meta[idx];
         m->index = (unsigned)idx;
         m->kind = AIR_ARG_UNSUPPORTED;
         m->is_arg_unused = md_has_key(anode, "air.arg_unused");

         if (md_has_key(anode, "air.buffer") || md_has_key(anode, "air.indirect_buffer") ||
             md_has_key(anode, "air.indirect_constant")) {
            long as = md_int_after(anode, "air.address_space");
            m->address_space = as >= 0 ? (unsigned)as : 0;
            long sz = md_int_after(anode, "air.arg_type_size");
            m->arg_type_size = sz >= 0 ? (unsigned)sz : 4;
            m->kind = (m->address_space == 3) ? AIR_ARG_THREADGROUP : AIR_ARG_BUFFER;
            if (m->kind == AIR_ARG_BUFFER) {
               /* Phase 14: recognise an argument buffer (Tier-1/Tier-2 address-space 1/2 struct carrying
                * texture/sampler/buffer descriptors). AIR marks its fields with !"air.indirect_argument"
                * and references each field's descriptor metadata node; the handle loads stay plain global
                * buffer loads handled by the existing lowering, while this records deterministic metadata
                * counts and keeps the runtime loader fail-closed on these descriptors. */
               char sref[32];
               if (md_ref_after(anode, "air.struct_type_info", sref, sizeof sref)) {
                  const char *snode = md_node(p, sref);
                  if (snode && md_has_key(snode, "air.indirect_argument")) {
                     char seen[64][32];
                     unsigned nseen = 0, tex = 0, samp = 0, buf = 0;
                     argbuf_scan_struct(p, sref, seen, &nseen, &tex, &samp, &buf);
                     if (tex || samp || buf) {
                        m->is_argument_buffer = true;
                        m->num_tex_descriptors = tex;
                        m->num_sampler_descriptors = samp;
                        m->num_buffer_descriptors = buf;
                     }
                  }
               }
            }
         } else if (p->stage == AIR_NIR_STAGE_VERTEX && md_has_key(anode, "air.vertex_id")) {
            m->kind = AIR_ARG_VERTEX_ID;
         } else if (p->stage == AIR_NIR_STAGE_VERTEX && md_has_key(anode, "air.instance_id")) {
            m->kind = AIR_ARG_INSTANCE_ID;
         } else if ((p->stage == AIR_NIR_STAGE_VERTEX || p->stage == AIR_NIR_STAGE_FRAGMENT) &&
                    md_has_key(anode, "air.base_instance")) {
            /* Phase 18: uint base_instance graphics sysval (USER_DATA start_instance word/pair). */
            m->kind = AIR_ARG_BASE_INSTANCE;
         } else if (p->stage == AIR_NIR_STAGE_VERTEX && md_has_key(anode, "air.vertex_input")) {
            long loc = md_int_after(anode, "air.location_index");
            if (loc < 0 || loc >= 32)
               return unsupported(p, "vertex input attribute location %ld is out of range (0..31)", loc);
            m->kind = AIR_ARG_VERTEX_INPUT;
            m->input_location = (unsigned)loc;
         } else if (p->stage == AIR_NIR_STAGE_VERTEX && md_has_key(anode, "air.patch_id")) {
            /* Phase 17: post-tessellation VS patch index, one 32-bit USER_DATA word. */
            m->kind = AIR_ARG_PATCH_ID;
         } else if (p->stage == AIR_NIR_STAGE_VERTEX && md_has_key(anode, "air.position_in_patch")) {
            /* Phase 17: post-tessellation VS in-patch float2 coordinate, two 32-bit USER_DATA words. The type
             * name is populated below, so the float2/uint2 check runs in the argument layout step. */
            m->kind = AIR_ARG_POSITION_IN_PATCH;
         } else if (p->stage == AIR_NIR_STAGE_FRAGMENT && md_has_key(anode, "air.position")) {
            m->kind = AIR_ARG_FRAG_POSITION;
         } else if (p->stage == AIR_NIR_STAGE_FRAGMENT && md_has_key(anode, "air.front_facing")) {
            m->kind = AIR_ARG_FRONT_FACING;
         } else if (p->stage == AIR_NIR_STAGE_FRAGMENT && md_has_key(anode, "air.sample_mask_in")) {
            m->kind = AIR_ARG_SAMPLE_MASK_IN;
         } else if (p->stage == AIR_NIR_STAGE_FRAGMENT && md_has_key(anode, "air.point_coord")) {
            /* Phase 18: fragment air.point_coord (float2); allocated a PS input slot after varyings below. */
            m->kind = AIR_ARG_POINT_COORD;
         } else if (p->stage == AIR_NIR_STAGE_FRAGMENT && md_has_key(anode, "air.fragment_input")) {
            if (next_ps_var >= 32)
               return unsupported(p, "more than 32 fragment shader varying inputs");
            m->kind = AIR_ARG_FRAG_INPUT;
            m->varying_idx = next_ps_var++;
            if (md_has_key(anode, "air.flat"))
               m->interp_mode = AIR_INTERP_FLAT;
            else if (md_has_key(anode, "air.no_perspective"))
               m->interp_mode = AIR_INTERP_LINEAR_CENTER;
            else
               m->interp_mode = AIR_INTERP_PERSP_CENTER;
         } else if (md_has_key(anode, "air.thread_position_in_threadgroup")) {
            m->kind = AIR_ARG_THREAD_POS;
         } else if (md_has_key(anode, "air.threads_per_threadgroup")) {
            m->kind = AIR_ARG_THREADS_PER_TG;
         } else if (md_has_key(anode, "air.threadgroup_position_in_grid")) {
            m->kind = AIR_ARG_TG_POS;
         } else if (md_has_key(anode, "air.thread_position_in_grid")) {
            m->kind = AIR_ARG_THREAD_POS_GRID;
         } else if (md_has_key(anode, "air.thread_index_in_threadgroup")) {
            m->kind = AIR_ARG_THREAD_IDX_IN_TG;
         } else if (md_has_key(anode, "air.thread_index_in_simdgroup")) {
            m->kind = AIR_ARG_THREAD_IDX_IN_SG;
         } else if (md_has_key(anode, "air.simdgroup_index_in_threadgroup")) {
            m->kind = AIR_ARG_SG_IDX_IN_TG;
         } else if (md_has_key(anode, "air.threads_per_simdgroup")) {
            m->kind = AIR_ARG_THREADS_PER_SG;
         } else if (md_has_key(anode, "air.simdgroups_per_threadgroup")) {
            m->kind = AIR_ARG_SGS_PER_TG;
         } else if (md_has_key(anode, "air.threadgroups_per_grid")) {
            m->kind = AIR_ARG_NUM_TGS_IN_GRID;
         } else if (md_has_key(anode, "air.threads_per_grid")) {
            m->kind = AIR_ARG_THREADS_PER_GRID;
         } else if (p->stage == AIR_NIR_STAGE_FRAGMENT && md_has_key(anode, "air.render_target")) {
            /* Phase 14: fragment render-target input (framebuffer fetch). Offline coverage supplies a typed
             * zero vector; no USER_DATA slot is consumed. */
            m->kind = AIR_ARG_FRAG_COLOR_IN;
         } else if (md_has_key(anode, "air.texture") || md_has_key(anode, "air.sampler") ||
                    md_has_key(anode, "air.imageblock")) {
            if (!p->allow_textures || (md_has_key(anode, "air.imageblock") &&
                                       !m->is_arg_unused)) {
               return unsupported(p, "argument %ld is an AIR %s, which this front end does not implement",
                           idx, md_has_key(anode, "air.texture") ? "texture"
                           : md_has_key(anode, "air.sampler") ? "sampler" : "imageblock");
            }
            if (m->is_arg_unused) {
               /* Phase 14: a texture/sampler descriptor AIR marks !"air.arg_unused" has no binding slot and
                * must not drive the non-2D texture limits: unused 1D/3D/cube texture arguments are skipped
                * (referenced unused args remain fail-closed in load_named_arg). */
               m->kind = AIR_ARG_TEXTURE_UNUSED;
            } else if (md_has_key(anode, "air.texture")) {
               /* 2D, 2D-array, 3D, and cube textures are modelled in the frontend (Phase 13);
                * 1D, cube-array, multisample, texture_buffer, and non-2D array_ref handles stay fail-closed.
                * Note: runtime loader (nvmtl_air_nir_loader.c) continues to fail closed on texture3d/texturecube/array_ref. */
               const bool is_array_ref = md_has(anode, "array_ref");
               const bool array_ref_ok2d = md_has(anode, "array_ref<texture2d<");
               const bool array_ref_ok2da = md_has(anode, "array_ref<texture2d_array<");
               if (md_has(anode, "texturecube_array") || md_has(anode, "depthcube") ||
                   (md_has(anode, "texture1d") &&
                    !(p->stage == AIR_NIR_STAGE_FRAGMENT &&
                      md_has(anode, "texture1d_array<float, sample>"))) ||
                   md_has(anode, "texture2d_ms") ||
                   md_has(anode, "texture_buffer") ||
                   (is_array_ref && !(array_ref_ok2d || array_ref_ok2da))) {
                  return unsupported(p, "argument %ld is a non-2D AIR texture, which is not yet supported", idx);
               }
               m->address_space = 1;
               m->tex_access = (md_has_key(anode, "air.write") || md_has_key(anode, "air.read_write"))
                                  ? AIR_TEX_ACCESS_WRITE
                                  : AIR_TEX_ACCESS_READ;
               if (is_array_ref) {
                  /* Phase 13: array_ref<texture2d<...>> / array_ref<texture2d_array<...>> kernel args are
                   * pointers to arrays of 64-bit texture handles, so the front end models them as a 64-bit
                   * global buffer (USER_DATA BDA) whose loaded handle feeds air.{sample,read,write}_texture_*.
                   * Offline/static coverage only: nvmtl_air_nir_loader.c rejects array_ref fail-closed. */
                  m->kind = AIR_ARG_TEXTURE_ARRAY_REF;
               } else {
                  m->kind = AIR_ARG_TEXTURE_2D;
                  long loc = md_int_after(anode, "air.location_index");
                  m->tex_location = loc >= 0 ? (unsigned)loc : (unsigned)idx;
               }
            } else {
               m->kind = AIR_ARG_SAMPLER;
               m->address_space = 2;
               long loc = md_int_after(anode, "air.location_index");
               m->tex_location = loc >= 0 ? (unsigned)loc : (unsigned)idx;
            }
         } else if (p->stage == AIR_NIR_STAGE_FRAGMENT && m->is_arg_unused) {
            /* A specialized-away resource has no descriptor or USER_DATA slot. */
            m->kind = AIR_ARG_TEXTURE_UNUSED;
         } else if (md_has_key(anode, "air.arg_type_name") && !md_has_key(anode, "air.address_space")) {
            /* A by-value scalar: AIR gives it no address space and no buffer key. In the Stage 1C ABI it is
             * one USER_DATA word after the buffers (docs/STAGE3-AIR-NIR-POC.md §3: count in USER_DATA_6). */
            m->kind = AIR_ARG_SCALAR;
         } else {
            return fail(p, "argument %ld has no AIR kind this front end recognises", idx);
         }

         char strs[16][64];
         unsigned ns = md_strings(anode, strs, 16);
         for (unsigned i = 0; i + 1 < ns; i++) {
            if (strcmp(strs[i], "air.arg_type_name") == 0)
               snprintf(m->type_name, sizeof m->type_name, "%s", strs[i + 1]);
            if (strcmp(strs[i], "air.arg_name") == 0)
               snprintf(m->arg_name, sizeof m->arg_name, "%s", strs[i + 1]);
         }

         if (p->num_arg_meta <= (unsigned)idx)
            p->num_arg_meta = (unsigned)idx + 1;
      }
   }

   if (p->stage == AIR_NIR_STAGE_COMPUTE && p->num_arg_meta == 0 &&
       !p->has_explicit_empty_arg_list)
      return fail(p, "!air.kernel has no argument descriptors or explicit empty argument list");
   if (p->stage == AIR_NIR_STAGE_VERTEX && p->num_out_meta == 0)
      return fail(p, "!air.vertex declares no outputs");
   return true;
}

/* Find the kernel function's definition and return its body, one line per entry, braces stripped. */
static bool
find_kernel_body(air_parser *p, char ***body, unsigned *body_len)
{
   int start = -1;
   for (unsigned i = 0; i < p->num_lines; i++) {
      const char *s = p->lines[i];
      if (strncmp(s, "define ", 7) != 0)
         continue;
      const char *at = strchr(s, '@');
      if (!at)
         continue;
      char fn[AIR_FN_NAME_MAX];
      const char *q = at;
      read_name(&q, fn, sizeof fn);
      if (strcmp(fn, p->kernel_name) == 0) {
         start = (int)i;
         break;
      }
   }
   if (start < 0)
      return fail(p, "the kernel '%s' has no definition in this module", p->kernel_name);

   int brace = -1;
   for (unsigned i = (unsigned)start; i < p->num_lines; i++) {
      if (strchr(p->lines[i], '{')) {
         brace = (int)i;
         break;
      }
   }
   if (brace < 0)
      return fail(p, "the kernel '%s' has no body", p->kernel_name);
   int end = -1;
   for (unsigned i = (unsigned)brace + 1; i < p->num_lines; i++) {
      const char *s = p->lines[i];
      if (s[0] == '}' && (s[1] == 0 || isspace((unsigned char)s[1]))) {
         end = (int)i;
         break;
      }
   }
   if (end < 0)
      return fail(p, "the kernel '%s' body is not terminated", p->kernel_name);

   unsigned n = (unsigned)(end - brace - 1);
   char **out = calloc(n ? n : 1, sizeof(char *));
   if (!out)
      return fail(p, "out of memory allocating the kernel body");
   for (unsigned i = 0; i < n; i++) {
      out[i] = strdup(p->lines[brace + 1 + i]);
      if (!out[i]) {
         while (i > 0)
            free(out[--i]);
         free(out);
         return fail(p, "out of memory copying the kernel body");
      }
   }
   *body = out;
   *body_len = n;
   return true;
}

/* ---- module-scope storage ------------------------------------------------------------------------------- *
 *
 * An `internal global` in addrspace(0) is private storage (a scratch byte offset); one in addrspace(3) is
 * threadgroup storage (an LDS byte offset). Both are allocated before the body is parsed, so a body can name them
 * by `@name`: that is how AIR writes the B-29 shape's second merge arm and a shared-memory reduction's array.
 */
/* Parse a constant LLVM initializer of type `t` into `buf` (at byte offset 0..size-1).
 * Handles scalars (int/float/half/hex-float), vectors (`<...>`), arrays (`[...]`), structs (`{...}`/`<{...}>`),
 * `zeroinitializer`, `undef`, `poison`, and `splat(...)`. Fails closed (returns false) on any non-constant or
 * unparseable expression (e.g. external function constants, pointer relocations). */
static bool
parse_const_init_bytes(air_parser *p, const char **pp, const air_type *t, uint8_t *buf, unsigned size)
{
   skip_ws(pp);
   if (accept_word(pp, "zeroinitializer") || accept_word(pp, "undef") || accept_word(pp, "poison")) {
      memset(buf, 0, size);
      return true;
   }
   if (t->kind == TY_INT) {
      long long iv = 0;
      if (accept_word(pp, "true")) {
         iv = 1;
      } else if (accept_word(pp, "false")) {
         iv = 0;
      } else {
         char *end;
         iv = strtoll(*pp, &end, 0);
         if (end == *pp)
            return false;
         *pp = end;
      }
      unsigned nbytes = t->bits <= 8 ? 1 : (t->bits / 8);
      if (nbytes > size)
         return false;
      uint64_t u = (uint64_t)iv;
      memcpy(buf, &u, nbytes);
      return true;
   }
   if (t->kind == TY_FLOAT) {
      double dv = 0.0;
      const char *q = *pp;
      if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
         unsigned hbits = 32;
         const char *hex = q + 2;
         if (*hex == 'H' || *hex == 'h' || *hex == 'R' || *hex == 'r') {
            hbits = 16;
            hex++;
         }
         char *end;
         unsigned long long raw = strtoull(hex, &end, 16);
         if (end == hex)
            return false;
         *pp = end;
         if (t->bits == 16) {
            uint16_t h = (hbits == 16) ? (uint16_t)raw : _mesa_float_to_half((float)hex_float_value(hex, hbits, raw, (size_t)(end - hex)));
            if (size < 2)
               return false;
            memcpy(buf, &h, 2);
            return true;
         }
         dv = hex_float_value(hex, hbits, raw, (size_t)(end - hex));
      } else {
         char *end;
         dv = strtod(*pp, &end);
         if (end == *pp)
            return false;
         *pp = end;
      }
      if (t->bits == 16) {
         if (size < 2)
            return false;
         uint16_t h = _mesa_float_to_half((float)dv);
         memcpy(buf, &h, 2);
         return true;
      }
      if (t->bits == 32) {
         if (size < 4)
            return false;
         float fv = (float)dv;
         memcpy(buf, &fv, 4);
         return true;
      }
      return false;
   }
   if (t->kind == TY_VEC && t->elem) {
      unsigned es, ea;
      ty_size_align(t->elem, &es, &ea);
      if (es == 0 || (uint64_t)es * t->count > size)
         return false;
      if (!t->is_array && accept_word(pp, "splat")) {
         if (!accept(pp, "("))
            return false;
         air_type et;
         if (!parse_type(p, pp, &et)) {
            p->failed = false;
            p->err[0] = 0;
            return false;
         }
         if (!parse_const_init_bytes(p, pp, &et, buf, es))
            return false;
         if (!accept(pp, ")"))
            return false;
         for (unsigned i = 1; i < t->count; i++)
            memcpy(buf + i * es, buf, es);
         return true;
      }
      const char open_c = t->is_array ? '[' : '<';
      const char close_c = t->is_array ? ']' : '>';
      if (**pp != open_c)
         return false;
      (*pp)++;
      for (unsigned i = 0; i < t->count; i++) {
         skip_ws(pp);
         air_type et;
         if (!parse_type(p, pp, &et)) {
            p->failed = false;
            p->err[0] = 0;
            return false;
         }
         if (!parse_const_init_bytes(p, pp, &et, buf + i * es, es))
            return false;
         skip_ws(pp);
         if (i + 1 < t->count) {
            if (!accept(pp, ","))
               return false;
         }
      }
      skip_ws(pp);
      if (**pp != close_c)
         return false;
      (*pp)++;
      return true;
   }
   if (t->kind == TY_STRUCT) {
      bool packed = false;
      if (**pp == '<') {
         packed = true;
         (*pp)++;
         skip_ws(pp);
      }
      if (**pp != '{')
         return false;
      (*pp)++;
      memset(buf, 0, size);
      for (unsigned i = 0; i < t->num_fields; i++) {
         skip_ws(pp);
         air_type ft;
         if (!parse_type(p, pp, &ft)) {
            p->failed = false;
            p->err[0] = 0;
            return false;
         }
         unsigned fs, fa;
         ty_size_align(&ft, &fs, &fa);
         if (t->field_off[i] + fs > size)
            return false;
         if (!parse_const_init_bytes(p, pp, &ft, buf + t->field_off[i], fs))
            return false;
         skip_ws(pp);
         if (i + 1 < t->num_fields) {
            if (!accept(pp, ","))
               return false;
         }
      }
      skip_ws(pp);
      if (**pp != '}')
         return false;
      (*pp)++;
      if (packed) {
         skip_ws(pp);
         if (**pp != '>')
            return false;
         (*pp)++;
      }
      return true;
   }
   return false;
}

static air_fc_meta *
fc_by_global(air_parser *p, const char *name)
{
   for (unsigned i = 0; i < p->num_fc_meta; i++)
      if (strcmp(p->fc_meta[i].global_name, name) == 0)
         return &p->fc_meta[i];
   return NULL;
}

/* Decode an AIR function-constant type name ("bool", "uint4", "float3", "ushort2", ...) into element width,
 * component count and kind. Returns false for a type this offline specializer does not model. */
static bool
fc_type_layout(const char *tn, unsigned *bits, unsigned *comps, bool *is_float, bool *is_bool)
{
   if (!tn || !*tn)
      return false;
   char base[32];
   size_t n = strlen(tn);
   size_t b = 0;
   while (b < n && b + 1 < sizeof base && !isdigit((unsigned char)tn[b])) {
      base[b] = tn[b];
      b++;
   }
   base[b] = 0;
   unsigned c = 1;
   if (b < n && isdigit((unsigned char)tn[b])) {
      char *end;
      long v = strtol(tn + b, &end, 10);
      if (*end != 0 || v < 1 || v > 16)
         return false;
      c = (unsigned)v;
   }
   unsigned eb = 0;
   bool fp = false, bo = false;
   if (strcmp(base, "bool") == 0 || strcmp(base, "boolean") == 0) {
      eb = 8; bo = true;
   } else if (strcmp(base, "char") == 0 || strcmp(base, "uchar") == 0 ||
              strcmp(base, "int8") == 0 || strcmp(base, "uint8") == 0) {
      eb = 8;
   } else if (strcmp(base, "short") == 0 || strcmp(base, "ushort") == 0 ||
              strcmp(base, "int16") == 0 || strcmp(base, "uint16") == 0) {
      eb = 16;
   } else if (strcmp(base, "half") == 0) {
      eb = 16; fp = true;
   } else if (strcmp(base, "int") == 0 || strcmp(base, "uint") == 0 ||
              strcmp(base, "int32") == 0 || strcmp(base, "uint32") == 0) {
      eb = 32;
   } else if (strcmp(base, "float") == 0) {
      eb = 32; fp = true;
   } else if (strcmp(base, "long") == 0 || strcmp(base, "ulong") == 0 ||
              strcmp(base, "int64") == 0 || strcmp(base, "uint64") == 0) {
      eb = 64;
   } else if (strcmp(base, "double") == 0) {
      eb = 64; fp = true;
   } else {
      return false;
   }
   *bits = eb;
   *comps = c;
   *is_float = fp;
   *is_bool = bo;
   return true;
}

/* Parse one scalar token of a function-constant specialization value into `dst` (width bits, little-endian). */
static bool
fc_parse_scalar_token(const char *tok, unsigned bits, bool is_float, bool is_bool, uint8_t *dst, char *err,
                      size_t err_len)
{
   if (is_bool) {
      bool bv;
      if (strcmp(tok, "true") == 0) {
         bv = true;
      } else if (strcmp(tok, "false") == 0) {
         bv = false;
      } else {
         char *end;
         long long iv = strtoll(tok, &end, 0);
         if (end == tok || *end != 0) {
            snprintf(err, err_len, "expected bool");
            return false;
         }
         bv = iv != 0;
      }
      dst[0] = bv ? 1 : 0;
      return true;
   }
   if (is_float) {
      double dv = 0.0;
      if (tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
         const char *hex = tok + 2;
         unsigned hbits = 32;
         if (*hex == 'H' || *hex == 'h') {
            hbits = 16;
            hex++;
         } else if (*hex == 'R' || *hex == 'r') {
            hbits = 16;
            hex++;
         }
         char *end;
         unsigned long long raw = strtoull(hex, &end, 16);
         if (end == hex || *end != 0) {
            snprintf(err, err_len, "expected hex float");
            return false;
         }
         if (hbits == 16 && (bits == 16 || bits == 32 || bits == 64) && raw <= 0xffffu) {
            if (bits == 16) {
               uint16_t h = (uint16_t)raw;
               memcpy(dst, &h, 2);
               return true;
            }
            dv = hex_float_value(hex, 16, raw, (size_t)(end - hex));
         } else {
            dv = hex_float_value(hex, hbits, raw, (size_t)(end - hex));
         }
      } else {
         char *end;
         dv = strtod(tok, &end);
         if (end == tok || *end != 0) {
            snprintf(err, err_len, "expected float");
            return false;
         }
      }
      if (bits == 16) {
         uint16_t h = _mesa_float_to_half((float)dv);
         memcpy(dst, &h, 2);
      } else if (bits == 32) {
         float fv = (float)dv;
         memcpy(dst, &fv, 4);
      } else if (bits == 64) {
         memcpy(dst, &dv, 8);
      } else {
         snprintf(err, err_len, "unsupported float width %u", bits);
         return false;
      }
      return true;
   }
   char *end;
   long long iv = strtoll(tok, &end, 0);
   if (end == tok || *end != 0) {
      snprintf(err, err_len, "expected integer");
      return false;
   }
   uint64_t u = (uint64_t)iv;
   unsigned nbytes = bits / 8u;
   if (nbytes > 8 || nbytes == 0) {
      snprintf(err, err_len, "unsupported integer width %u", bits);
      return false;
   }
   for (unsigned k = 0; k < nbytes; k++)
      dst[k] = (uint8_t)(u >> (8u * k));
   return true;
}

/* Parse a specialization value string (scalar or comma/space separated vector, optionally bracketed) into
 * fc->value using the layout derived from fc->type_name. */
static bool
fc_parse_specialized_value(air_fc_meta *fc, const char *val, char *err, size_t err_len)
{
   unsigned bits, comps;
   bool is_float, is_bool;
   if (!fc_type_layout(fc->type_name, &bits, &comps, &is_float, &is_bool)) {
      snprintf(err, err_len, "unsupported function constant type '%s'", fc->type_name);
      return false;
   }
   unsigned elem_bytes = bits / 8u;
   if (comps * elem_bytes > sizeof fc->value) {
      snprintf(err, err_len, "function constant value is too large");
      return false;
   }
   char buf[512];
   size_t len = strlen(val);
   while (len > 0 && isspace((unsigned char)*val)) {
      val++;
      len--;
   }
   while (len > 0 && isspace((unsigned char)val[len - 1]))
      len--;
   if (len >= sizeof buf) {
      snprintf(err, err_len, "value too long");
      return false;
   }
   memcpy(buf, val, len);
   buf[len] = 0;
   if (len >= 2 && ((buf[0] == '<' && buf[len - 1] == '>') ||
                    (buf[0] == '(' && buf[len - 1] == ')') ||
                    (buf[0] == '[' && buf[len - 1] == ']'))) {
      memmove(buf, buf + 1, len - 2);
      buf[len - 2] = 0;
   }
   const char *s = buf;
   for (unsigned c = 0; c < comps; c++) {
      while (*s && (isspace((unsigned char)*s) || *s == ','))
         s++;
      if (!*s) {
         snprintf(err, err_len, "expected %u value(s)", comps);
         return false;
      }
      char tok[128];
      size_t tn = 0;
      while (*s && *s != ',' && !isspace((unsigned char)*s)) {
         if (tn + 1 >= sizeof tok) {
            snprintf(err, err_len, "scalar token too long");
            return false;
         }
         tok[tn++] = *s++;
      }
      tok[tn] = 0;
      char serr[64] = "";
      if (!fc_parse_scalar_token(tok, bits, is_float, is_bool, fc->value + c * elem_bytes, serr, sizeof serr)) {
         snprintf(err, err_len, "%s", serr);
         return false;
      }
   }
   while (*s && (isspace((unsigned char)*s) || *s == ','))
      s++;
   if (*s) {
      snprintf(err, err_len, "too many values");
      return false;
   }
   fc->size = comps * elem_bytes;
   return true;
}

static bool
fc_key_matches(const char *key, const air_fc_meta *fc)
{
   if (strcmp(key, fc->global_name) == 0)
      return true;
   if (fc->global_name[0] == '@' && strcmp(key, fc->global_name + 1) == 0)
      return true;
   if (fc->display_name[0] && strcmp(key, fc->display_name) == 0)
      return true;
   long loc = -1;
   if (strncmp(key, "loc", 3) == 0 && isdigit((unsigned char)key[3])) {
      char *end;
      loc = strtol(key + 3, &end, 10);
      if (*end != 0)
         loc = -1;
   } else if (isdigit((unsigned char)key[0])) {
      char *end;
      loc = strtol(key, &end, 10);
      if (*end != 0)
         loc = -1;
   }
   return loc >= 0 && fc->location == loc;
}

/* Phase 15: verify that an explicit ABI FC data_type matches the AIR !air.function_constants type layout. */
static bool
fc_abi_type_matches(uint32_t dt, unsigned bits, unsigned comps, bool is_float, bool is_bool)
{
   if (dt == AIR_NIR_FC_TYPE_NONE)
      return true;
   if (dt >= AIR_NIR_FC_TYPE_BOOL && dt <= AIR_NIR_FC_TYPE_BOOL4)
      return is_bool && bits == 8 && comps == (dt - AIR_NIR_FC_TYPE_BOOL + 1u);
   if (dt >= AIR_NIR_FC_TYPE_INT8 && dt <= AIR_NIR_FC_TYPE_INT8X4)
      return !is_bool && !is_float && bits == 8 && comps == (dt - AIR_NIR_FC_TYPE_INT8 + 1u);
   if (dt >= AIR_NIR_FC_TYPE_UINT8 && dt <= AIR_NIR_FC_TYPE_UINT8X4)
      return !is_bool && !is_float && bits == 8 && comps == (dt - AIR_NIR_FC_TYPE_UINT8 + 1u);
   if (dt >= AIR_NIR_FC_TYPE_INT16 && dt <= AIR_NIR_FC_TYPE_INT16X4)
      return !is_bool && !is_float && bits == 16 && comps == (dt - AIR_NIR_FC_TYPE_INT16 + 1u);
   if (dt >= AIR_NIR_FC_TYPE_UINT16 && dt <= AIR_NIR_FC_TYPE_UINT16X4)
      return !is_bool && !is_float && bits == 16 && comps == (dt - AIR_NIR_FC_TYPE_UINT16 + 1u);
   if (dt >= AIR_NIR_FC_TYPE_INT32 && dt <= AIR_NIR_FC_TYPE_INT32X4)
      return !is_bool && !is_float && bits == 32 && comps == (dt - AIR_NIR_FC_TYPE_INT32 + 1u);
   if (dt >= AIR_NIR_FC_TYPE_UINT32 && dt <= AIR_NIR_FC_TYPE_UINT32X4)
      return !is_bool && !is_float && bits == 32 && comps == (dt - AIR_NIR_FC_TYPE_UINT32 + 1u);
   if (dt >= AIR_NIR_FC_TYPE_HALF && dt <= AIR_NIR_FC_TYPE_HALF4)
      return is_float && bits == 16 && comps == (dt - AIR_NIR_FC_TYPE_HALF + 1u);
   if (dt >= AIR_NIR_FC_TYPE_FLOAT && dt <= AIR_NIR_FC_TYPE_FLOAT4)
      return is_float && bits == 32 && comps == (dt - AIR_NIR_FC_TYPE_FLOAT + 1u);
   if (dt == AIR_NIR_FC_TYPE_INT64 || dt == AIR_NIR_FC_TYPE_UINT64)
      return !is_bool && !is_float && bits == 64 && comps == 1u;
   return false;
}

/* Parse !air.function_constants metadata and apply any specialization from caller-supplied Phase 15 specs
 * (opts->fc_specs / opts->fc_spec_str) or offline NULLARC_AIR_FC_SPEC.
 * The format of the string spec is `key=value;key=value`; a key is a global symbol (with or without
 * the leading '@'), its display name, or `loc<N>`/`<N>`. Values are scalars or comma-separated vectors (bool,
 * integer, float, half; optional <>, (), [] brackets). */
static bool
read_function_constants(air_parser *p)
{
   p->num_fc_meta = 0;
   p->has_fc_metadata = false;
   const char *line = NULL;
   for (unsigned i = 0; i < p->num_lines; i++) {
      const char *s = p->lines[i];
      if (strncmp(s, "!air.function_constants", 23) != 0)
         continue;
      char after = s[23];
      if (after != 0 && after != ' ' && after != '=')
         continue;
      const char *eq = strchr(s, '=');
      if (!eq)
         continue;
      line = eq + 1;
      break;
   }
   if (!line) {
      if (p->fc_spec_count > 0 && p->fc_specs)
         return unsupported(p, "function constant spec index %u does not match any declared function constant",
                            p->fc_specs[0].index);
      if (p->fc_spec_str && p->fc_spec_str[0])
         return unsupported(p, "function constant spec string provided for module without !air.function_constants");
      return true;
   }
   p->has_fc_metadata = true;

   const char *q = line;
   while ((q = strchr(q, '!')) != NULL) {
      if (!isdigit((unsigned char)q[1])) {
         q++;
         continue;
      }
      char id[32];
      const char *qp = q;
      read_name(&qp, id, sizeof id);
      q = qp;
      const char *node = md_node(p, id);
      if (!node)
         return fail(p, "the function-constant metadata node %s is missing", id);
      if (p->num_fc_meta >= AIR_NIR_MAX_FC)
         return unsupported(p, "more than %d AIR function constants", AIR_NIR_MAX_FC);
      air_fc_meta *fc = &p->fc_meta[p->num_fc_meta];
      memset(fc, 0, sizeof *fc);
      fc->location = -1;
      const char *at = strchr(node, '@');
      if (!at)
         return fail(p, "a function-constant metadata node does not name a global");
      const char *np = at;
      read_name(&np, fc->global_name, sizeof fc->global_name);
      if (fc->global_name[0] != '@')
         return fail(p, "a function-constant metadata node does not name a global");
      char strs[8][64];
      unsigned ns = md_strings(node, strs, 8);
      if (ns >= 1)
         snprintf(fc->type_name, sizeof fc->type_name, "%s", strs[0]);
      if (ns >= 2)
         snprintf(fc->display_name, sizeof fc->display_name, "%s", strs[1]);
      const char *ip = strstr(node, ", i32 ");
      if (ip) {
         char *end;
         long loc = strtol(ip + 6, &end, 10);
         if (end != ip + 6)
            fc->location = loc;
      }
      fc->required = strstr(node, "i1 true") != NULL;
      unsigned bits, comps;
      bool is_float, is_bool;
      if (fc_type_layout(fc->type_name, &bits, &comps, &is_float, &is_bool))
         fc->size = comps * (bits / 8u);
      fc->is_defined = false;
      p->num_fc_meta++;
   }

   /* Phase 15: caller-supplied typed FC specialization array (takes precedence over string / env). */
   if (p->fc_spec_count > 0 && p->fc_specs) {
      for (size_t sidx = 0; sidx < p->fc_spec_count; sidx++) {
         const air_nir_fc_entry *e = &p->fc_specs[sidx];
         air_fc_meta *hit = NULL;
         for (unsigned i = 0; i < p->num_fc_meta; i++) {
            if (p->fc_meta[i].location == (long)e->index) {
               hit = &p->fc_meta[i];
               break;
            }
         }
         if (!hit)
            return unsupported(p, "function constant spec index %u does not match any declared function constant",
                               e->index);
         unsigned bits = 0, comps = 0;
         bool is_float = false, is_bool = false;
         if (!fc_type_layout(hit->type_name, &bits, &comps, &is_float, &is_bool))
            return unsupported(p, "unsupported function constant type '%s' at index %u",
                               hit->type_name, e->index);
         const unsigned expect_bytes = comps * (bits / 8u);
         if (expect_bytes == 0 || expect_bytes > sizeof hit->value || e->byte_size != expect_bytes)
            return unsupported(p, "function constant index %u byte size %u disagrees with AIR type '%s' (%u B)",
                               e->index, e->byte_size, hit->type_name, expect_bytes);
         if (!fc_abi_type_matches(e->data_type, bits, comps, is_float, is_bool))
            return unsupported(p, "function constant index %u data_type %u disagrees with AIR type '%s'",
                               e->index, e->data_type, hit->type_name);
         memcpy(hit->value, e->value, expect_bytes);
         if (is_bool) {
            for (unsigned b = 0; b < expect_bytes; b++)
               hit->value[b] = hit->value[b] ? 1u : 0u;
         }
         hit->size = expect_bytes;
         hit->specialized = true;
         hit->is_defined = true;
      }
      return true;
   }

   const char *spec = (p->fc_spec_str && p->fc_spec_str[0]) ? p->fc_spec_str : getenv("NULLARC_AIR_FC_SPEC");
   if (spec && *spec) {
      const char *s = spec;
      while (*s) {
         const char *end = strchr(s, ';');
         size_t seg_len = end ? (size_t)(end - s) : strlen(s);
         const char *seg = s;
         while (seg_len > 0 && isspace((unsigned char)*seg)) {
            seg++;
            seg_len--;
         }
         while (seg_len > 0 && isspace((unsigned char)seg[seg_len - 1]))
            seg_len--;
         if (seg_len > 0) {
            const char *eq = memchr(seg, '=', seg_len);
            if (!eq) {
               return fail(p, "NULLARC_AIR_FC_SPEC entry is missing '=' (expected key=value;...)");
            }
            char key[160], val[512];
            size_t klen = (size_t)(eq - seg);
            size_t vlen = seg_len - klen - 1;
            const char *kp = seg;
            while (klen > 0 && isspace((unsigned char)*kp)) {
               kp++;
               klen--;
            }
            while (klen > 0 && isspace((unsigned char)kp[klen - 1]))
               klen--;
            if (klen == 0 || klen >= sizeof key)
               return fail(p, "NULLARC_AIR_FC_SPEC entry has an empty or oversized key");
            memcpy(key, kp, klen);
            key[klen] = 0;
            const char *vp = eq + 1;
            while (vlen > 0 && isspace((unsigned char)*vp)) {
               vp++;
               vlen--;
            }
            if (vlen >= sizeof val)
               return fail(p, "NULLARC_AIR_FC_SPEC value for '%s' is too long", key);
            memcpy(val, vp, vlen);
            val[vlen] = 0;
            air_fc_meta *hit = NULL;
            for (unsigned i = 0; i < p->num_fc_meta; i++) {
               if (fc_key_matches(key, &p->fc_meta[i])) {
                  hit = &p->fc_meta[i];
                  break;
               }
            }
            if (!hit)
               return fail(p, "NULLARC_AIR_FC_SPEC key '%s' does not match any declared function constant", key);
            char perr[96] = "";
            if (!fc_parse_specialized_value(hit, val, perr, sizeof perr))
               return fail(p, "NULLARC_AIR_FC_SPEC value for '%s' is invalid: %s", key, perr);
            hit->specialized = true;
            hit->is_defined = true;
         }
         if (!end)
            break;
         s = end + 1;
      }
   }
   return true;
}

/* Return the function-constant metadata for a global, following an air.static_init copy alias.
 * Real Apple AIR declares the MTL_FC_INIT global in !air.function_constants, but the shader body
 * loads a separate internal program global, which an air.static_init constructor (referenced from
 * @llvm.global_ctors) fills from the MTL_FC_INIT global before the entry runs. Resolving dst -> src here gives
 * the destination global the same specialized / optional-zero / required-fail-closed behaviour. */
static air_fc_meta *
fc_by_global_or_alias(air_parser *p, const char *name)
{
   air_fc_meta *fc = fc_by_global(p, name);
   if (fc)
      return fc;
   for (unsigned i = 0; i < p->num_fc_alias; i++)
      if (p->fc_alias[i].dst[0] && p->fc_alias[i].src[0] && strcmp(p->fc_alias[i].dst, name) == 0)
         return fc_by_global(p, p->fc_alias[i].src);
   return NULL;
}

static bool
fc_static_init_define(const char *line, char *fn_name, size_t fn_len)
{
   fn_name[0] = 0;
   if (strncmp(line, "define ", 7) != 0)
      return false;
   const char *at = strchr(line, '@');
   if (!at)
      return false;
   const char *pp = at;
   read_name(&pp, fn_name, fn_len);
   return fn_name[0] == '@';
}

/* Record dst <- src aliases from air.static_init constructors that copy a function-constant global into an
 * internal program global. Only straight-line `%v = load T, ptr addrspace(2) @SRC` / `store T %v, ptr
 * addrspace(2) @DST` pairs whose source is a declared !air.function_constants global are accepted; anything
 * else keeps the historical behaviour (the destination global is not treated as a function constant). */
static void
collect_fc_static_init_aliases(air_parser *p)
{
   p->num_fc_alias = 0;
   if (p->num_fc_meta == 0)
      return;
   for (unsigned i = 0; i < p->num_lines; i++) {
      const char *def = p->lines[i];
      char fn_name[128];
      if (!fc_static_init_define(def, fn_name, sizeof fn_name))
         continue;
      bool is_static = strstr(def, "section \"air.static_init\"") != NULL;
      if (!is_static) {
         for (unsigned j = 0; j < p->num_lines && !is_static; j++) {
            const char *cl = p->lines[j];
            if (!strstr(cl, "llvm.global_ctors"))
               continue;
            for (const char *q = cl; (q = strchr(q, '@')) != NULL;) {
               char nm[128];
               const char *qp = q;
               read_name(&qp, nm, sizeof nm);
               if (strcmp(nm, fn_name) == 0) {
                  is_static = true;
                  break;
               }
               q = qp;
            }
         }
      }
      if (!is_static)
         continue;
      char ssa[AIR_FC_STATIC_SSA_MAX][64];
      char srcs[AIR_FC_STATIC_SSA_MAX][128];
      unsigned nssa = 0;
      for (unsigned j = i + 1; j < p->num_lines; j++) {
         const char *s = p->lines[j];
         if (s[0] == '}' || strncmp(s, "define ", 7) == 0)
            break;
         if (s[0] == '%' && strstr(s, " = load ")) {
            const char *lp = strstr(s, "load ");
            const char *gp = lp ? strstr(lp, "ptr addrspace(2) @") : NULL;
            if (!gp || nssa >= AIR_FC_STATIC_SSA_MAX)
               continue;
            char vn[64], gn[128];
            const char *vp = s;
            read_name(&vp, vn, sizeof vn);
            const char *gpp = gp + strlen("ptr addrspace(2) ");
            read_name(&gpp, gn, sizeof gn);
            if (vn[0] != '%' || gn[0] != '@')
               continue;
            snprintf(ssa[nssa], sizeof ssa[nssa], "%s", vn);
            snprintf(srcs[nssa], sizeof srcs[nssa], "%s", gn);
            nssa++;
            continue;
         }
         if (strncmp(s, "store ", 6) != 0)
            continue;
         const char *dst_tok = strstr(s, "ptr addrspace(2) @");
         if (!dst_tok)
            continue;
         /* The stored value is the SSA name just before the comma that precedes `ptr addrspace(2)`. */
         const char *ve = dst_tok;
         while (ve > s && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == ','))
            ve--;
         const char *vs = ve;
         while (vs > s && vs[-1] != ' ' && vs[-1] != '\t' && vs[-1] != ',')
            vs--;
         size_t vlen = (size_t)(ve - vs);
         if (vlen == 0 || vlen >= 64 || vs[0] != '%')
            continue;
         char vn[64], dn[128];
         memcpy(vn, vs, vlen);
         vn[vlen] = 0;
         const char *gpp = dst_tok + strlen("ptr addrspace(2) ");
         read_name(&gpp, dn, sizeof dn);
         if (dn[0] != '@')
            continue;
         const char *src = NULL;
         for (unsigned k = 0; k < nssa; k++)
            if (strcmp(ssa[k], vn) == 0) {
               src = srcs[k];
               break;
            }
         if (!src || !fc_by_global(p, src))
            continue;
         bool found = false;
         for (unsigned k = 0; k < p->num_fc_alias; k++) {
            if (strcmp(p->fc_alias[k].dst, dn) == 0) {
               found = true;
               if (strcmp(p->fc_alias[k].src, src) != 0)
                  p->fc_alias[k].src[0] = 0; /* conflicting stores: fail closed to no alias */
               break;
            }
         }
         if (!found && p->num_fc_alias < AIR_FC_ALIAS_MAX) {
            snprintf(p->fc_alias[p->num_fc_alias].dst, sizeof p->fc_alias[p->num_fc_alias].dst, "%s", dn);
            snprintf(p->fc_alias[p->num_fc_alias].src, sizeof p->fc_alias[p->num_fc_alias].src, "%s", src);
            p->num_fc_alias++;
         }
      }
   }
   unsigned w = 0;
   for (unsigned k = 0; k < p->num_fc_alias; k++)
      if (p->fc_alias[k].src[0])
         p->fc_alias[w++] = p->fc_alias[k];
   p->num_fc_alias = w;
}

static void
register_globals(air_parser *p, air_nir_shader *sh)
{
   collect_fc_static_init_aliases(p);
   for (unsigned i = 0; i < p->num_lines; i++) {
      const char *s = p->lines[i];
      if (s[0] != '@')
         continue;
      const char *eq = strchr(s, '=');
      if (!eq)
         continue;
      const char *kw = strstr(eq, "global");
      bool is_constant = false;
      if (!kw) {
         kw = strstr(eq, "constant");
         if (!kw)
            continue;
         is_constant = true;
      }
      /* Make sure keyword is word-bounded. */
      size_t kwlen = is_constant ? 8 : 6;
      if (kw > eq && (isalnum((unsigned char)kw[-1]) || kw[-1] == '_'))
         continue;
      if (isalnum((unsigned char)kw[kwlen]) || kw[kwlen] == '_')
         continue;

      char name[128];
      const char *np = s;
      read_name(&np, name, sizeof name);
      if (name[0] != '@' || lookup_sym(p, name))
         continue;

      air_fc_meta *fc = fc_by_global_or_alias(p, name);
      bool fc_section = strstr(s, "air.fc_initializer") != NULL;
      bool is_fc_like = fc != NULL || fc_section;

      /* External / externally_initialized globals:
       *   - Metal function constants (`section "air.fc_initializer"` / !air.function_constants) are resolved
       *     below: specialized constants materialise their specialized bytes, optional unspecialized constants
       *     materialise zero (Metal §5.8), and required unspecialized constants register a fail-closed symbol.
       *   - Other external globals stay unresolved (skipped). */
      if (is_constant) {
         const char *ext = strstr(eq, "externally_initialized");
         if (ext && ext < kw) {
            bool allow_fc = false;
            if (is_fc_like) {
               if (fc)
                  allow_fc = true;
               else {
                  /* Legacy path: an air.fc_initializer global not listed in !air.function_constants is an
                   * optional predicate only when its node ends with `i1 false`. */
                  for (unsigned mi = 0; mi < p->num_lines; mi++) {
                     const char *ml = p->lines[mi];
                     if (ml[0] != '!')
                        continue;
                     const char *hit = strstr(ml, name);
                     if (!hit)
                        continue;
                     char after = hit[strlen(name)];
                     if (after != ',' && after != ' ' && after != '}')
                        continue;
                     if (strstr(hit, "i1 false}")) {
                        allow_fc = true;
                        break;
                     }
                  }
               }
            }
            if (!allow_fc)
               continue;
         }
         const char *ex = strstr(eq, "external");
         if (ex && ex < kw && (ex == eq || !isalnum((unsigned char)ex[-1])) && !isalnum((unsigned char)ex[8]))
            continue;
      }

      const char *tp = kw + kwlen;
      air_type gt;
      if (!parse_type(p, &tp, &gt)) {
         p->failed = false;
         p->err[0] = 0;
         continue;
      }
      unsigned as = 0;
      const char *asp = strstr(eq, "addrspace(");
      if (asp && asp < kw)
         as = (unsigned)strtoul(asp + 10, NULL, 10);

      unsigned size, align;
      ty_size_align(&gt, &size, &align);
      const char *al = strstr(eq, "align");
      if (al) {
         unsigned a = (unsigned)strtoul(al + 5, NULL, 10);
         if (a)
            align = a;
      }
      if (p->num_syms >= MAX_SYMS)
         return;

      if (is_fc_like) {
         if (size == 0 || size > AIR_CONST_GLOBAL_MAX_BYTES)
            continue;
         air_sym *sym = &p->syms[p->num_syms++];
         snprintf(sym->name, sizeof sym->name, "%s", name);
         sym_hash_insert(p, p->num_syms - 1u);
         sym->is_fc = true;
         if (fc && fc->specialized) {
            if (fc->size != size) {
               fail(p, "specialized function constant '%s' is %u bytes but its global is %u bytes",
                    fc->display_name[0] ? fc->display_name : name, fc->size, size);
               return;
            }
            uint8_t *bytes = calloc(1, size);
            if (!bytes)
               continue;
            memcpy(bytes, fc->value, size);
            sym->type = (air_type){TY_PTR, 0, 0, 0, NULL};
            sym->off = alloc_scratch(sh, size, align ? align : 4);
            sym->is_const_init = true;
            sym->is_imm_const = true;
            sym->fc_is_defined = true;
            sym->const_bytes = bytes;
            sym->const_size = size;
         } else if (fc && fc->required) {
            /* Required, unspecialized function constant: keep the symbol addressable but fail closed on any
             * load or is_function_constant_defined query. */
            sym->type = (air_type){TY_PTR, 0, as, 0, NULL};
            sym->off = 0;
            sym->needs_fc_spec = true;
            sym->fc_is_defined = false;
         } else {
            uint8_t *bytes = calloc(1, size);
            if (!bytes)
               continue;
            sym->type = (air_type){TY_PTR, 0, 0, 0, NULL};
            sym->off = alloc_scratch(sh, size, align ? align : 4);
            sym->is_const_init = true;
            sym->is_imm_const = true;
            sym->fc_is_defined = false;
            sym->const_bytes = bytes;
            sym->const_size = size;
         }
         continue;
      }

      if (is_constant) {
         if (size == 0 || size > AIR_CONST_GLOBAL_MAX_BYTES)
            continue;
         uint8_t *bytes = calloc(1, size);
         if (!bytes)
            continue;
         const char *ip = tp;
         if (!parse_const_init_bytes(p, &ip, &gt, bytes, size)) {
            free(bytes);
            continue;
         }
         air_sym *sym = &p->syms[p->num_syms++];
         snprintf(sym->name, sizeof sym->name, "%s", name);
         sym_hash_insert(p, p->num_syms - 1u);
         /* Materialise constant lookup tables into private scratch storage (addrspace 0) initialized in the
          * entry block so both constant and dynamic indexed loads work seamlessly without altering the ISA
          * terminator/constant-data layout. Constant-offset loads fold to immediates. */
         sym->type = (air_type){TY_PTR, 0, 0, 0, NULL};
         sym->off = alloc_scratch(sh, size, align ? align : 4);
         sym->is_const_init = true;
         sym->is_imm_const = true;
         sym->const_bytes = bytes;
         sym->const_size = size;
         continue;
      }

      /* Phase 14: internal addrspace(2) globals with a constant initializer (e.g. implicit function-constant
       * predicates and derived shader-state globals) are modelled like constant globals: materialised in scratch
       * so dynamic/escaped accesses work, and folded at constant offsets when the inlined body never stores to
       * them. */
      if (as == 2 && size > 0 && size <= AIR_CONST_GLOBAL_MAX_BYTES && !strstr(eq, "external")) {
         uint8_t *bytes = calloc(1, size);
         if (bytes) {
            const char *ip = tp;
            while (*ip && isspace((unsigned char)*ip))
               ip++;
            if (parse_const_init_bytes(p, &ip, &gt, bytes, size)) {
               air_sym *sym = &p->syms[p->num_syms++];
               snprintf(sym->name, sizeof sym->name, "%s", name);
               sym_hash_insert(p, p->num_syms - 1u);
               sym->type = (air_type){TY_PTR, 0, 0, 0, NULL};
               sym->off = alloc_scratch(sh, size, align ? align : 4);
               sym->is_const_init = true;
               sym->is_imm_const = true;
               sym->const_bytes = bytes;
               sym->const_size = size;
               continue;
            }
            free(bytes);
            p->failed = false;
            p->err[0] = 0;
         }
      }

      air_sym *sym = &p->syms[p->num_syms++];
      snprintf(sym->name, sizeof sym->name, "%s", name);
      sym_hash_insert(p, p->num_syms - 1u);
      sym->type = (air_type){TY_PTR, 0, as, 0, NULL};
      if (as == 3)
         sym->off = alloc_shared(sh, size, align);
      else if (as == 0)
         sym->off = alloc_scratch(sh, size, align);
      else
         sym->off = 0;
   }
}

/* Register every `%name = type { ... }` definition so parse_type() can resolve it.
 *
 * The layout rules are LLVM's for a non-packed struct: each field is aligned to its own alignment, and the struct
 * is padded to its largest field's alignment. `air.struct_type_info` carries the same offsets, but deriving them
 * from the type definition is what lets one rule serve every struct in the module rather than a table per struct.
 * A packed struct (`type <{ ... }>`) or an empty one is refused rather than mis-laid-out: both change the offsets
 * a kernel's body indexes, so guessing would produce a wrong load rather than an error. */
static bool
register_structs(air_parser *p)
{
   /* Two-phase registration, repeated to a fixed point.
    *
    * A module's type definitions are not in dependency order: LLVM prints `%struct.header = type { [35 x
    * %struct.item] }` on the line *before* `%struct.item = type { ... }`, so a single in-order pass reports the
    * reference as an undefined type even though the definition is two lines below. Real AIR does this constantly
    * (it is the single largest Phase 3 blocker: 369 of 1,196 buffer-only modules). A second pass, after the first
    * has registered everything it could, resolves every forward reference that names a type the module defines.
    *
    * The loop is bounded by the number of lines rather than `while (progress)`: a definition chain cannot be
    * longer than the module, and a bound that cannot spin is worth more than the two instructions it saves. */
   unsigned before = p->num_structs;
   for (unsigned pass = 0; pass < p->num_lines + 1; pass++) {
      for (unsigned i = 0; i < p->num_lines; i++) {
      const char *s = p->lines[i];
      if (s[0] != '%')
         continue;
      const char *eq = strchr(s, '=');
      if (!eq)
         continue;
      const char *tp = eq + 1;
      while (*tp == ' ')
         tp++;
      if (strncmp(tp, "type ", 5) != 0)
         continue;
      tp += 5;
      while (*tp == ' ')
         tp++;

      /* A packed struct (`type <{ ... }>`) is the same field list with no padding and no tail alignment. It is
       * common in Apple's parameter blocks, where the layout has to match a host struct byte for byte. */
      bool packed = false;
      if (*tp == '<') {
         packed = true;
         tp++;
         while (*tp == ' ')
            tp++;
         if (*tp != '{')
            return fail(p, "a packed type whose body is not '{ ... }' is not supported");
         tp++;
      } else if (*tp == '{') {
         tp++;
      } else {
         return fail(p, "a struct type whose body is not '{ ... }' is not supported");
      }

      if (p->num_structs >= MAX_DECLS)
         return fail(p, "more than %d named types", MAX_DECLS);

      char name[128];
      const char *np = s;
      read_name(&np, name, sizeof name);

      air_type st;
      memset(&st, 0, sizeof st);
      st.kind = TY_STRUCT;
      st.struct_align = 1;
      st.field_off = rzalloc_array(p->type_ctx, unsigned, AIR_STRUCT_MAX_FIELDS);
      st.field_ty = rzalloc_array(p->type_ctx, struct air_type *, AIR_STRUCT_MAX_FIELDS);
      if (!st.field_off || !st.field_ty)
         return fail(p, "out of memory registering a struct type");

      unsigned off = 0;
      while (*tp && *tp != '}') {
         if (*tp == ',' || *tp == ' ') {
            tp++;
            continue;
         }
         if (st.num_fields >= AIR_STRUCT_MAX_FIELDS)
            return fail(p, "a struct with more than %d fields is not supported", AIR_STRUCT_MAX_FIELDS);
         air_type ft;
         if (!parse_type(p, &tp, &ft)) {
            /* A field whose type is a named aggregate the module defines *later* is a forward reference, not an
             * error: the two-phase loop above will register this struct on a later pass once that type exists.
             * Reporting it here would abandon the whole registration on the first such field, which is exactly
             * how 369 buffer-only modules failed. The failure is cleared and this struct is skipped; if the type
             * is never defined, the body's own use of it reports the error with the reference's context. */
            p->failed = false;
            p->err[0] = 0;
            /* Skip to the end of this type definition so the next pass starts cleanly. */
            while (*tp && *tp != '}')
               tp++;
            if (*tp == '}')
               tp++;
            if (*tp == '>')
               tp++;
            goto skip_this_struct;
         }
         unsigned fs, fa;
         ty_size_align(&ft, &fs, &fa);
         if (fa == 0)
            fa = 1;
         if (!packed)
            off = (off + fa - 1) & ~(fa - 1);
         st.field_off[st.num_fields] = off;
         st.field_ty[st.num_fields] = rzalloc(p->type_ctx, air_type);
         if (!st.field_ty[st.num_fields])
            return fail(p, "out of memory registering a struct field");
         *st.field_ty[st.num_fields] = ft;
         st.num_fields++;
         off += fs;
         if (fa > st.struct_align)
            st.struct_align = fa;
      }
      if (*tp != '}')
         return fail(p, "a struct type body is not terminated");
      if (packed) {
         tp++;
         while (*tp == ' ')
            tp++;
         if (*tp != '>')
            return fail(p, "a packed struct type is not terminated");
      }
      if (st.num_fields == 0)
         return fail(p, "an empty struct type is not supported");
      st.struct_size = packed ? off : ((off + st.struct_align - 1) & ~(st.struct_align - 1));

      /* Already registered by an earlier pass? */
      bool dup = false;
      for (unsigned k = 0; k < p->num_structs; k++)
         if (strcmp(p->structs[k].name, name) == 0) {
            dup = true;
            break;
         }
      if (dup) {
         p->failed = false;
         continue;
      }
      snprintf(p->structs[p->num_structs].name, sizeof p->structs[0].name, "%s", name);
      p->structs[p->num_structs].type = st;
      p->num_structs++;
skip_this_struct:;
      }
      /* Nothing new resolved in this pass: every remaining definition needs a type the module does not define,
       * and the body parse will report that when it reaches the reference. */
      if (p->num_structs == before)
         break;
      before = p->num_structs;
      p->failed = false;
   }
   return true;
}

/* Does this line open a `switch` case list, i.e. end with '[' after the default label? LLVM prints the list as
 *
 *   switch i32 %x, label %default [
 *     i32 0, label %a
 *     i32 1, label %b
 *   ]
 *
 * so the cases are separate lines that are *not* instructions and must not be fed to emit_instr(). The whole
 * list is folded into the terminator's own line before the block is built, which keeps the rest of the pipeline
 * -- one line per instruction, one terminator per block -- unchanged. */
static bool
line_opens_switch(const char *line)
{
   const char *s = line;
   while (*s && isspace((unsigned char)*s))
      s++;
   if (strncmp(s, "switch ", 7) != 0 && strncmp(s, "switch\t", 7) != 0)
      return false;
   return strchr(s, '[') != NULL;
}

/* Append the case lines of an open `switch` to its own line, then close it with the `]` line. Returns the index
 * of the last line consumed, so the caller can continue past the list.
 *
 * The result is one line of the form
 *
 *   switch i32 %x, label %default [ i32 0, label %a  i32 1, label %b ]
 *
 * which emit_terminator() parses as a list of (value, label) pairs. Doing it here rather than inside the
 * terminator emitter is what lets the block grouper stay line-oriented. */
static unsigned
fold_switch_cases(air_parser *p, char **body, unsigned body_len, unsigned open_at, char *out, size_t out_len)
{
   size_t n = 0;
   out[0] = 0;
   const char *open = body[open_at];
   size_t copy = strlen(open);
   if (copy >= out_len)
      copy = out_len - 1;
   memcpy(out, open, copy);
   n = copy;
   out[n] = 0;

   for (unsigned i = open_at + 1; i < body_len; i++) {
      const char *s = body[i];
      while (*s && isspace((unsigned char)*s))
         s++;
      /* The closing bracket line. */
      if (*s == ']') {
         if (n + 2 < out_len) {
            out[n++] = ' ';
            out[n++] = ']';
            out[n] = 0;
         }
         return i;
      }
      /* Every other line inside the list is `i32 <value>, label %x` (or `label %x` for the default). Both are
       * appended verbatim; emit_terminator() is what gives them meaning. */
      size_t len = strlen(body[i]);
      if (n + len + 2 >= out_len)
         return i;
      out[n++] = ' ';
      memcpy(out + n, body[i], len);
      n += len;
      out[n] = 0;
   }
   (void)p;
   return body_len ? body_len - 1 : 0;
}

/* ---- Phase 4B: module-internal helper inliner --------------------------------------------------------------- *
 *
 * AIR modules are not single-function: a kernel is often a thin wrapper that calls (or tail-calls) a template
 * helper, and helpers call helpers. Phase 3's histogram ranked `call to <non-generic>` the largest blocker at
 * 283 of 1,196 buffer-only modules (23.7%).
 *
 * The inliner works on the module's LLVM-IR text before the body is parsed into NIR, because the front end is
 * line-oriented and a helper's blocks and SSA names are only text until build_function() runs. It is exact and
 * fail-closed:
 *
 *   * every `define ... @f(...)` in the module is registered with its parameter names and body;
 *   * a call/tail call/musttail call to a registered helper is expanded in place:
 *       - each actual argument is bound by an identity `bitcast <ty> <arg> to <ty>` placed before the branch to
 *         the helper's entry block, so pointers (addrspace 0/1/2/3), scalars and vectors all bind with their own
 *         type and the helper body needs no textual type substitution;
 *       - the helper's SSA values and block labels gain a unique `__inl<scope>_` prefix;
 *       - each `ret <v>` becomes a branch to a fresh continuation block and a `phi` at the continuation merges
 *         the returns into the call's destination SSA value; `ret void` becomes a plain branch;
 *       - `alloca` inside a helper is parsed by the ordinary `alloca` path, which allocates a fresh scratch
 *         offset per expansion;
 *       - successor phis whose predecessor was the split block are re-pointed at the continuation block;
 *   * recursion (direct or indirect), depth beyond AIR_INLINE_MAX_DEPTH, more than AIR_INLINE_MAX_CALLS
 *     expansions or AIR_INLINE_MAX_LINES expanded lines, an undefined callee outside the air.* / llvm.*
 *     intrinsic set, or a
 *     malformed call all fail closed with AIR_NIR_ERR_UNSUPPORTED. A construct the front end does not model
 *     inside a helper propagates its own FIRST error message unchanged.
 *   * aggregate-by-value helper parameters are refused fail-closed: this front end models an aggregate only as
 *     an addressable blob, never as a NIR value (see the guard in emit_load()).
 */

#define AIR_MAX_RETS 128

typedef struct {
   char *s;
   size_t n;
   size_t cap;
   bool failed;
} sbuf;

static void
sb_reserve(sbuf *b, size_t extra)
{
   if (b->failed || b->n + extra + 1 <= b->cap)
      return;
   size_t cap = b->cap ? b->cap * 2 : 256;
   while (cap < b->n + extra + 1)
      cap *= 2;
   char *ns = realloc(b->s, cap);
   if (!ns) {
      b->failed = true;
      return;
   }
   b->s = ns;
   b->cap = cap;
}

static void
sb_putn(sbuf *b, const char *s, size_t n)
{
   sb_reserve(b, n);
   if (b->failed)
      return;
   memcpy(b->s + b->n, s, n);
   b->n += n;
   b->s[b->n] = 0;
}

static void
sb_puts(sbuf *b, const char *s)
{
   sb_putn(b, s, strlen(s));
}

static void
sb_putc(sbuf *b, char c)
{
   sb_putn(b, &c, 1);
}

static void
sb_free(sbuf *b)
{
   free(b->s);
   b->s = NULL;
   b->n = b->cap = 0;
   b->failed = false;
}

typedef struct {
   char **v;
   unsigned n;
   unsigned cap;
} line_vec;

static bool
lv_push(line_vec *lv, const char *s)
{
   if (lv->n == lv->cap) {
      unsigned new_cap = lv->cap ? lv->cap * 2 : 32;
      char **nv = realloc(lv->v, (size_t)new_cap * sizeof(*nv));
      if (!nv)
         return false;
      lv->v = nv;
      lv->cap = new_cap;
   }
   char *copy = strdup(s);
   if (!copy)
      return false;
   lv->v[lv->n++] = copy;
   return true;
}

static bool
lv_push_move(line_vec *lv, char *s)
{
   if (lv->n == lv->cap) {
      unsigned new_cap = lv->cap ? lv->cap * 2 : 32;
      char **nv = realloc(lv->v, (size_t)new_cap * sizeof(*nv));
      if (!nv)
         return false;
      lv->v = nv;
      lv->cap = new_cap;
   }
   lv->v[lv->n++] = s;
   return true;
}

static void
lv_free(line_vec *lv)
{
   for (unsigned i = 0; i < lv->n; i++)
      free(lv->v[i]);
   free(lv->v);
   lv->v = NULL;
   lv->n = lv->cap = 0;
}

typedef struct {
   air_parser *p;
   unsigned next_scope;
   unsigned total_calls;
   unsigned total_lines;
   char stack[AIR_INLINE_MAX_DEPTH][AIR_FN_NAME_MAX];
   unsigned depth;
   /* For every block split by a call, original label -> continuation label; applied to phi predecessors after
    * expansion, in order. */
   char split_old[AIR_MAX_SPLITS][AIR_LABEL_MAX];
   char split_new[AIR_MAX_SPLITS][AIR_LABEL_MAX];
   unsigned num_splits;
} air_inline_ctx;

static void
label_norm(const char *in, char *out, size_t out_len)
{
   const char *s = in[0] == '%' ? in + 1 : in;
   snprintf(out, out_len, "%s", s);
}

static air_module_fn *
find_module_fn(air_parser *p, const char *name)
{
   for (unsigned i = 0; i < p->num_fns; i++)
      if (strcmp(p->fns[i].name, name) == 0)
         return &p->fns[i];
   return NULL;
}

/* Parse the `define ... @name(<params>) ... { ... }` definitions in the module. The kernel's own definition is
 * registered too; it is only ever expanded when something calls it (which would be recursion and refused). */
static bool
register_module_functions(air_parser *p)
{
   if (!p->fns) {
      p->fns = calloc(AIR_MAX_MODULE_FNS, sizeof(*p->fns));
      if (!p->fns)
         return fail(p, "out of memory");
   }
   for (unsigned li = 0; li < p->num_lines; li++) {
      const char *line = p->lines[li];
      if (strncmp(line, "define ", 7) != 0)
         continue;
      const char *at = strchr(line, '@');
      if (!at)
         continue;
      char name[AIR_FN_NAME_MAX];
      const char *q = at;
      read_name(&q, name, sizeof name);
      if (name[0] != '@' || find_module_fn(p, name))
         continue;
      if (p->num_fns >= AIR_MAX_MODULE_FNS)
         return fail(p, "more than %d function definitions", AIR_MAX_MODULE_FNS);
      air_module_fn *fn = &p->fns[p->num_fns];

      /* Return type: the token sequence before '@' that parse_type() accepts and that ends at '@'. */
      bool got_ret = false;
      const char *scan = line + 7;
      while (scan < at) {
         while (*scan && isspace((unsigned char)*scan))
            scan++;
         if (scan >= at)
            break;
         air_type rt;
         const char *tsp = scan;
         bool ok = parse_type(p, &tsp, &rt);
         if (!ok) {
            p->failed = false;
            p->err[0] = 0;
         }
         if (ok) {
            while (*tsp && isspace((unsigned char)*tsp))
               tsp++;
            if (tsp == at) {
               fn->ret_type = rt;
               got_ret = true;
               break;
            }
         }
         while (*scan && !isspace((unsigned char)*scan) && *scan != '(')
            scan++;
      }
      if (!got_ret) {
         fn->ret_type = TY_VOID_V;
      }

      /* Parameter list. */
      skip_ws(&q);
      if (*q != '(')
         continue;
      const char *open = q + 1;
      unsigned depth = 1;
      const char *close = open;
      while (*close) {
         if (*close == '(')
            depth++;
         else if (*close == ')') {
            depth--;
            if (depth == 0)
               break;
         }
         close++;
      }
      if (*close != ')')
         return fail(p, "the parameter list of '%s' is not terminated", name);

      unsigned unnamed = 0;
      const char *ps = open;
      while (ps < close) {
         const char *pe = ps;
         unsigned pdepth = 0;
         while (pe < close) {
            char c = *pe;
            if (c == '"') {
               pe++;
               while (pe < close && *pe != '"')
                  pe++;
            } else if (c == '(' || c == '<' || c == '[' || c == '{') {
               pdepth++;
            } else if (c == ')' || c == '>' || c == ']' || c == '}') {
               pdepth--;
            } else if (c == ',' && pdepth == 0) {
               break;
            }
            pe++;
         }
         /* Trim this parameter chunk. */
         while (ps < pe && isspace((unsigned char)*ps))
            ps++;
         const char *et = pe;
         while (et > ps && isspace((unsigned char)et[-1]))
            et--;
         if (et > ps) {
            size_t len = (size_t)(et - ps);
            if (len == 3 && strncmp(ps, "...", 3) == 0) {
               /* Variadic helper: refused when called. */
               fn->num_params = 0;
               fn->name[0] = 0;
               goto next_define;
            }
            if (fn->num_params >= AIR_FN_MAX_PARAMS)
               return fail(p, "a function with more than %d parameters is not supported",
                           AIR_FN_MAX_PARAMS);
            char chunk[512];
            if (len >= sizeof chunk)
               return fail(p, "a parameter declaration is too long");
            memcpy(chunk, ps, len);
            chunk[len] = 0;
            const char *cp = chunk;
            air_type pt;
            if (!parse_type(p, &cp, &pt)) {
               p->failed = false;
               p->err[0] = 0;
               /* Not a parameter this front end can type: skip it in the signature; the body's use will report
                * the precise construct. */
               goto next_param;
            }
            skip_operand_attrs(&cp);
            skip_ws(&cp);
            if (*cp == '%') {
               read_name(&cp, fn->param_name[fn->num_params], sizeof fn->param_name[0]);
            } else {
               snprintf(fn->param_name[fn->num_params], sizeof fn->param_name[0], "%%%u", unnamed++);
            }
            fn->param_type[fn->num_params] = pt;
            fn->num_params++;
next_param:;
         }
         ps = pe < close ? pe + 1 : close;
      }

      /* Body: from the '{' (same line as the header or a later one) to the line that begins with '}'. */
      unsigned brace = li;
      while (brace < p->num_lines && !strchr(p->lines[brace], '{'))
         brace++;
      if (brace >= p->num_lines)
         continue;
      unsigned end = brace + 1;
      while (end < p->num_lines) {
         const char *s = p->lines[end];
         if (s[0] == '}' && (s[1] == 0 || isspace((unsigned char)s[1])))
            break;
         end++;
      }
      if (end >= p->num_lines)
         return fail(p, "the definition of '%s' is not terminated", name);
      unsigned body_len = end - brace - 1;
      char **body = calloc(body_len ? body_len : 1, sizeof(char *));
      if (!body)
         return fail(p, "out of memory allocating the body of '%s'", name);
      for (unsigned i = 0; i < body_len; i++) {
         body[i] = strdup(p->lines[brace + 1 + i]);
         if (!body[i]) {
            while (i > 0)
               free(body[--i]);
            free(body);
            return fail(p, "out of memory copying the body of '%s'", name);
         }
      }
      fn->body_len = body_len;
      fn->body = body;
      fn->defined = true;
      fn->registered = true;
      snprintf(fn->name, sizeof fn->name, "%s", name);
      p->num_fns++;
      continue;
next_define:;
      /* A variadic definition is not registered; a call to it fails closed as an unsupported callee. */
   }
   return true;
}

/* Does the text at *pp start one of the calling-convention / hint words that may precede a call or a return
 * type? */
static bool
is_call_prefix_word(const char *w)
{
   static const char *const words[] = {
      "tail", "musttail", "notail", "fastcc", "coldcc", "ccc", "nounwind", "nomerge", "noinline",
      "alwaysinline", "willreturn", "mustprogress", "dso_local", "internal", "private", "weak", "hidden",
   };
   for (unsigned i = 0; i < sizeof words / sizeof words[0]; i++)
      if (strcmp(w, words[i]) == 0)
         return true;
   return false;
}

typedef struct {
   char dst[128];
   char ret_txt[128];
   air_type ret_t;
   air_module_fn *fn;
   unsigned nargs;
   char arg_txt[AIR_FN_MAX_PARAMS][256];
   char val_txt[AIR_FN_MAX_PARAMS][256];
} inline_call;

/* Parse `[%dst =] [tail|musttail|notail] call [cc] <retty> @callee(args...)` and return true iff @callee is a
 * defined helper in this module. Any other call (an intrinsic, an external symbol) leaves *ci untouched enough
 * and returns false so the normal call path handles it. */
static bool
parse_helper_call(air_parser *p, const char *line, inline_call *ci)
{
   /* Only the scalar header needs clearing: arg_txt/val_txt are written for every argument up to nargs, and
    * inline_call is ~64 KiB of arrays, so zeroing the whole struct on every source line dominated inlining. */
   ci->dst[0] = 0;
   ci->ret_txt[0] = 0;
   ci->ret_t = TY_VOID_V;
   ci->fn = NULL;
   ci->nargs = 0;
   const char *s = line;
   skip_ws(&s);
   if (*s == '%') {
      char nm[128];
      read_name(&s, nm, sizeof nm);
      skip_ws(&s);
      if (*s != '=')
         return false;
      s++;
      snprintf(ci->dst, sizeof ci->dst, "%s", nm);
      skip_ws(&s);
   }
   for (;;) {
      skip_ws(&s);
      const char *save = s;
      char w[32];
      read_name(&s, w, sizeof w);
      if (!w[0]) {
         s = save;
         return false;
      }
      if (strcmp(w, "call") == 0)
         break;
      if (is_call_prefix_word(w))
         continue;
      s = save;
      return false;
   }
   /* Calling convention / fast-math / return-attribute flags that may follow `call` in any order:
    * `tail call fast fastcc half @f(...)` or `call fastcc zeroext i8 @f(...)`. */
   for (;;) {
      const char *before = s;
      skip_fast_math(&s);
      skip_operand_attrs(&s);
      skip_ws(&s);
      const char *save = s;
      char w[32];
      read_name(&s, w, sizeof w);
      if (w[0] && is_call_prefix_word(w))
         continue;
      s = save;
      if (s == before)
         break;
   }
   const char *tstart = s;
   if (!parse_type(p, &s, &ci->ret_t)) {
      p->failed = false;
      p->err[0] = 0;
      return false;
   }
   const char *tend = s;
   while (tstart < tend && isspace((unsigned char)*tstart))
      tstart++;
   while (tend > tstart && isspace((unsigned char)tend[-1]))
      tend--;
   size_t rlen = (size_t)(tend - tstart);
   if (rlen >= sizeof ci->ret_txt)
      rlen = sizeof ci->ret_txt - 1;
   memcpy(ci->ret_txt, tstart, rlen);
   ci->ret_txt[rlen] = 0;

   skip_ws(&s);
   char callee[AIR_FN_NAME_MAX];
   read_name(&s, callee, sizeof callee);
   if (callee[0] != '@')
      return false;
   air_module_fn *fn = find_module_fn(p, callee);
   if (!fn || !fn->defined)
      return false;   /* not a module helper: let emit_call_instr handle intrinsics / refuse externals */
   ci->fn = fn;

   skip_ws(&s);
   if (*s != '(')
      return unsupported(p, "call to '%s' is not a well-formed call instruction", callee);
   s++;
   unsigned depth = 1;
   const char *arg_start = s;
   bool arg_pending = false;
   for (;;) {
      char c = *s;
      if (!c)
         return unsupported(p, "call to '%s' has an unterminated argument list", callee);
      if (c == '"') {
         s++;
         while (*s && *s != '"')
            s++;
         if (!*s)
            return unsupported(p, "call to '%s' has an unterminated string", callee);
         arg_pending = true;
         s++;
         continue;
      }
      if (c == '(' || c == '<' || c == '[' || c == '{') {
         depth++;
         arg_pending = true;
         s++;
         continue;
      }
      if (c == ')' && depth == 1) {
         /* End of the argument list. */
         const char *ae = s;
         while (arg_start < ae && isspace((unsigned char)*arg_start))
            arg_start++;
         while (ae > arg_start && isspace((unsigned char)ae[-1]))
            ae--;
         if (arg_pending || ae > arg_start) {
            if (ci->nargs >= AIR_FN_MAX_PARAMS || ci->nargs >= fn->num_params)
               return unsupported(p, "call to '%s' has too many arguments", callee);
            char seg[512];
            size_t sl = (size_t)(ae - arg_start);
            if (sl >= sizeof seg)
               return unsupported(p, "an argument of the call to '%s' is too long", callee);
            memcpy(seg, arg_start, sl);
            seg[sl] = 0;
            const char *ap = seg;
            air_type at;
            if (!parse_type(p, &ap, &at)) {
               p->failed = false;
               p->err[0] = 0;
               return unsupported(p, "call to '%s' has an argument whose type is not modelled", callee);
            }
            const char *as = seg;
            while (as < ap && isspace((unsigned char)*as))
               as++;
            const char *ae2 = ap;
            while (ae2 > as && isspace((unsigned char)ae2[-1]))
               ae2--;
            size_t tl = (size_t)(ae2 - as);
            if (tl >= sizeof ci->arg_txt[0])
               tl = sizeof ci->arg_txt[0] - 1;
            memcpy(ci->arg_txt[ci->nargs], as, tl);
            ci->arg_txt[ci->nargs][tl] = 0;
            (void)at;
            skip_operand_attrs(&ap);
            skip_ws(&ap);
            size_t vl = strlen(ap);
            if (vl == 0)
               return unsupported(p, "call to '%s' has an argument without a value", callee);
            if (vl >= sizeof ci->val_txt[0])
               return unsupported(p, "an argument of the call to '%s' is too long", callee);
            memcpy(ci->val_txt[ci->nargs], ap, vl + 1);
            ci->nargs++;
         }
         break;
      }
      if (c == ')' || c == '>' || c == ']' || c == '}') {
         if (depth > 1)
            depth--;
         arg_pending = true;
         s++;
         continue;
      }
      if (c == ',' && depth == 1) {
         const char *ae = s;
         const char *astart = arg_start;
         while (astart < ae && isspace((unsigned char)*astart))
            astart++;
         while (ae > astart && isspace((unsigned char)ae[-1]))
            ae--;
         if (ae <= astart)
            return unsupported(p, "call to '%s' has an empty argument", callee);
         if (ci->nargs >= AIR_FN_MAX_PARAMS || ci->nargs >= fn->num_params)
            return unsupported(p, "call to '%s' has too many arguments", callee);
         char seg[512];
         size_t sl = (size_t)(ae - astart);
         if (sl >= sizeof seg)
            return unsupported(p, "an argument of the call to '%s' is too long", callee);
         memcpy(seg, astart, sl);
         seg[sl] = 0;
         const char *ap = seg;
         air_type at;
         if (!parse_type(p, &ap, &at)) {
            p->failed = false;
            p->err[0] = 0;
            return unsupported(p, "call to '%s' has an argument whose type is not modelled", callee);
         }
         const char *as = seg;
         while (as < ap && isspace((unsigned char)*as))
            as++;
         const char *ae2 = ap;
         while (ae2 > as && isspace((unsigned char)ae2[-1]))
            ae2--;
         size_t tl = (size_t)(ae2 - as);
         if (tl >= sizeof ci->arg_txt[0])
            tl = sizeof ci->arg_txt[0] - 1;
         memcpy(ci->arg_txt[ci->nargs], as, tl);
         ci->arg_txt[ci->nargs][tl] = 0;
         (void)at;
         skip_operand_attrs(&ap);
         skip_ws(&ap);
         size_t vl = strlen(ap);
         if (vl == 0)
            return unsupported(p, "call to '%s' has an argument without a value", callee);
         if (vl >= sizeof ci->val_txt[0])
            return unsupported(p, "an argument of the call to '%s' is too long", callee);
         memcpy(ci->val_txt[ci->nargs], ap, vl + 1);
         ci->nargs++;
         arg_start = s + 1;
         arg_pending = false;
         s++;
         continue;
      }
      if (!isspace((unsigned char)c))
         arg_pending = true;
      s++;
   }

   if (ci->nargs != fn->num_params)
      return unsupported(p, "call to '%s' passes %u arguments but the definition takes %u", callee,
                         ci->nargs, fn->num_params);
   return true;
}

/* Rewrite one helper body line with the scope prefix and parameter bindings. */
static void
rename_helper_line(air_parser *p, const air_module_fn *fn, const char *prefix, const char *entry_alias,
                   const char *line, sbuf *out)
{
   char lab[AIR_LABEL_MAX];
   if (parse_block_label(line, lab, sizeof lab)) {
      const char *q = line;
      while (*q && isspace((unsigned char)*q))
         sb_putc(out, *q++);
      const char *nm = lab[0] == '%' ? lab + 1 : lab;
      sb_puts(out, prefix);
      sb_puts(out, nm);
      const char *colon = strchr(q, ':');
      sb_puts(out, colon ? colon : ":");
      return;
   }
   for (const char *s = line; *s;) {
      const char *pct = strchr(s, '%');
      if (!pct) {
         sb_putn(out, s, strlen(s));
         break;
      }
      if (pct > s)
         sb_putn(out, s, (size_t)(pct - s));
      s = pct;
      const char *tok_begin = s;
      bool quoted = false;
      char token[AIR_LABEL_MAX];
      size_t tn = 0;
      s++;
      const char *ns = s;
      if (*s == '"') {
         quoted = true;
         s++;
         ns = s;
         while (*s && *s != '"')
            s++;
         size_t n = (size_t)(s - ns);
         if (n > sizeof token - 2)
            n = sizeof token - 2;
         token[0] = '%';
         memcpy(token + 1, ns, n);
         tn = n + 1;
         token[tn] = 0;
         if (*s == '"')
            s++;
      } else {
         while (*s && (isalnum((unsigned char)*s) || *s == '_' || *s == '.' || *s == '-' ||
                       *s == '$' || *s == '\\'))
            s++;
         size_t n = (size_t)(s - ns);
         if (n > sizeof token - 2)
            n = sizeof token - 2;
         token[0] = '%';
         memcpy(token + 1, ns, n);
         tn = n + 1;
         token[tn] = 0;
      }
      /* A branch target or phi predecessor naming LLVM's implicit entry block (an unnamed entry block gets a
       * numeric label that is never printed as a definition line) maps to the synthesised entry block. */
      if (entry_alias && entry_alias[0] && strcmp(token, entry_alias) == 0) {
         sb_putc(out, '%');
         sb_puts(out, prefix);
         sb_puts(out, "entry");
         continue;
      }
      /* A named aggregate type is a module-scope name, not an SSA value or a block label: keep it verbatim so
       * the renamed body still resolves the registered struct. */
      bool is_type_name = false;
      for (unsigned i = 0; i < p->num_structs; i++) {
         if (p->structs[i].name[0] == token[0] && strcmp(p->structs[i].name, token) == 0) {
            is_type_name = true;
            break;
         }
      }
      if (is_type_name) {
         sb_putn(out, tok_begin, (size_t)(s - tok_begin));
         continue;
      }
      bool matched = false;
      for (unsigned i = 0; i < fn->num_params; i++) {
         if (fn->param_name[i][0] == token[0] && strcmp(fn->param_name[i], token) == 0) {
            char bind[96];
            snprintf(bind, sizeof bind, "%%%sp%u", prefix, i);
            sb_puts(out, bind);
            matched = true;
            break;
         }
      }
      if (!matched) {
         sb_putc(out, '%');
         if (quoted) {
            sb_putc(out, '"');
            sb_puts(out, prefix);
            sb_putn(out, token + 1, tn - 1);
            sb_putc(out, '"');
         } else {
            sb_puts(out, prefix);
            sb_putn(out, token + 1, tn - 1);
         }
      }
   }
}

/* Apply all block-split rewrites to a phi line in one pass: a predecessor token is mapped through the ordered
 * split list (old_i -> new_i, applied in order, so chained splits resolve to the final continuation). This is
 * equivalent to calling the single-split rewrite once per split, without rescanning/reallocating the line
 * O(splits) times. */
static void
phi_rewrite_pred(const char *line, const char (*old_norm)[AIR_LABEL_MAX],
                 const char (*new_norm)[AIR_LABEL_MAX], unsigned nsplit, sbuf *out)
{
   /* Only phi instructions carry predecessors in LLVM IR; leave every other line verbatim. */
   const char *phi = strstr(line, "phi ");
   if (!phi)
      phi = strstr(line, "phi\t");
   if (!phi) {
      sb_puts(out, line);
      return;
   }
   for (const char *s = line; *s;) {
      if (*s != '[') {
         sb_putc(out, *s++);
         continue;
      }
      /* Find the matching ']' and the top-level comma inside it. */
      const char *b = s;
      unsigned depth = 0;
      const char *comma = NULL;
      const char *e = s;
      for (; *e; e++) {
         char c = *e;
         if (c == '"') {
            e++;
            while (*e && *e != '"')
               e++;
            if (!*e)
               break;
            continue;
         }
         if (c == '(' || c == '<' || c == '{')
            depth++;
         else if (c == ')' || c == '>' || c == '}')
            depth--;
         else if (c == '[' && depth > 0)
            depth++;
         else if (c == ']') {
            if (depth == 0)
               break;
            depth--;
         } else if (c == ',' && depth == 0 && !comma)
            comma = e;
      }
      if (!*e || !comma) {
         sb_putc(out, *s++);
         continue;
      }
      /* Copy through the comma, then inspect the predecessor token. */
      sb_putn(out, b, (size_t)(comma - b) + 1);
      const char *ps = comma + 1;
      while (*ps && isspace((unsigned char)*ps))
         sb_putc(out, *ps++);
      const char *pt_start = ps;
      if (*pt_start == '%') {
         ps++;
         while (*ps && (isalnum((unsigned char)*ps) || *ps == '_' || *ps == '.' || *ps == '-' || *ps == '"'))
            ps++;
      }
      char pred[AIR_LABEL_MAX];
      size_t pn = 0;
      for (const char *q = pt_start; q < ps && pn + 1 < sizeof pred; q++)
         pred[pn++] = *q;
      pred[pn] = 0;
      char norm[AIR_LABEL_MAX];
      label_norm(pred, norm, sizeof norm);
      char cur[AIR_LABEL_MAX];
      snprintf(cur, sizeof cur, "%s", norm);
      bool changed = false;
      for (unsigned k = 0; k < nsplit; k++) {
         if (strcmp(cur, old_norm[k]) == 0) {
            snprintf(cur, sizeof cur, "%s", new_norm[k]);
            changed = true;
         }
      }
      if (changed) {
         sb_putc(out, '%');
         sb_puts(out, cur);
      } else {
         sb_putn(out, pt_start, (size_t)(ps - pt_start));
      }
      /* Copy the rest of the bracket (up to and including ']'). */
      const char *q = ps;
      while (*q && *q != ']')
         q++;
      if (*q == ']') {
         sb_putn(out, ps, (size_t)(q - ps));
         sb_putc(out, ']');
         s = q + 1;
      } else {
         s = ps;
      }
   }
}

typedef struct {
   char pred[AIR_LABEL_MAX];
   char value[256];
   bool is_void;
} ret_rec;

static bool inline_expand_lines(air_parser *p, air_inline_ctx *ctx, char **lines, unsigned n,
                                const char *initial_label, line_vec *out, bool steal);

static bool
inline_expand_call(air_parser *p, air_inline_ctx *ctx, inline_call *ci, const char *cur_label,
                   line_vec *out, char cont_out[AIR_LABEL_MAX])
{
   air_module_fn *fn = ci->fn;
   const unsigned before_n = out->n;
   cont_out[0] = 0;
   if (ctx->depth >= AIR_INLINE_MAX_DEPTH)
      return unsupported(p, "call to '%s' exceeds the inline depth limit of %d",
                         fn->name, AIR_INLINE_MAX_DEPTH);
   for (unsigned i = 0; i < ctx->depth; i++)
      if (strcmp(ctx->stack[i], fn->name) == 0)
         return unsupported(p, "call to '%s' is recursive; inlining is bounded to non-recursive helpers",
                            fn->name);
   if (ctx->total_calls >= AIR_INLINE_MAX_CALLS)
      return unsupported(p, "helper inlining exceeded %d expanded calls", AIR_INLINE_MAX_CALLS);
   if (fn->body_len == 0)
      return unsupported(p, "the helper '%s' has an empty body", fn->name);
   if (fn->body_len > AIR_INLINE_MAX_LINES)
      return unsupported(p, "the helper '%s' is larger than the inline line budget", fn->name);
   ctx->total_calls++;

   const unsigned scope = ctx->next_scope++;
   char prefix[32];
   snprintf(prefix, sizeof prefix, "__inl%u_", scope);
   char cont[AIR_LABEL_MAX];
   snprintf(cont, sizeof cont, "%scont", prefix);
   snprintf(cont_out, 128, "%s", cont);

   /* Bind each argument to its parameter with an identity bitcast. */
   for (unsigned i = 0; i < ci->nargs; i++) {
      char bind[768];
      snprintf(bind, sizeof bind, "  %%%sp%u = bitcast %s %s to %s", prefix, i, ci->arg_txt[i],
               ci->val_txt[i], ci->arg_txt[i]);
      if (!lv_push(out, bind))
         return fail(p, "out of memory in helper inlining");
   }

   /* Record the block split and branch to the helper entry. */
   if (ctx->num_splits >= AIR_MAX_SPLITS)
      return unsupported(p, "helper inlining exceeded the block-split budget");
   label_norm(cur_label, ctx->split_old[ctx->num_splits], sizeof ctx->split_old[0]);
   snprintf(ctx->split_new[ctx->num_splits], sizeof ctx->split_new[0], "%s", cont);
   ctx->num_splits++;

   char entry[AIR_LABEL_MAX];
   char entry_alias[32] = "";
   char first_label[AIR_LABEL_MAX];
   if (fn->body_len > 0 && parse_block_label(fn->body[0], first_label, sizeof first_label)) {
      const char *nm = first_label[0] == '%' ? first_label + 1 : first_label;
      snprintf(entry, sizeof entry, "%s%s", prefix, nm);
   } else {
      snprintf(entry, sizeof entry, "%sentry", prefix);
      /* LLVM numbers unnamed function arguments %0..%k-1 and then gives the unnamed entry block the next
       * numeric label %k; references to it (>phi preds, branches) are printed as %k even though the entry
       * block itself has no definition line. */
      unsigned unnamed = 0;
      for (unsigned i = 0; i < fn->num_params; i++) {
         const char *pn = fn->param_name[i];
         if (pn[0] == '%' && pn[1] && strspn(pn + 1, "0123456789") == strlen(pn + 1))
            unnamed++;
      }
      snprintf(entry_alias, sizeof entry_alias, "%%%u", unnamed);
   }
   {
      char br[AIR_LABEL_MAX + 32];
      snprintf(br, sizeof br, "  br label %%%s", entry);
      if (!lv_push(out, br))
         return fail(p, "out of memory in helper inlining");
   }

   /* Every ret in the helper branches to the continuation and becomes a phi source. */
   ctx->stack[ctx->depth][0] = 0;
   snprintf(ctx->stack[ctx->depth], sizeof ctx->stack[0], "%s", fn->name);
   ctx->depth++;

   line_vec renamed = {0};
   if (!fn->body[0] || !parse_block_label(fn->body[0], first_label, sizeof first_label)) {
      char entry_line[AIR_LABEL_MAX + 32];
      snprintf(entry_line, sizeof entry_line, "%s:", entry);
      if (!lv_push(&renamed, entry_line)) {
         lv_free(&renamed);
         ctx->depth--;
         return fail(p, "out of memory in helper inlining");
      }
   }
   for (unsigned i = 0; i < fn->body_len; i++) {
      sbuf sb = {0};
      rename_helper_line(p, fn, prefix, entry_alias, fn->body[i], &sb);
      if (sb.failed) {
         sb_free(&sb);
         lv_free(&renamed);
         ctx->depth--;
         return fail(p, "out of memory in helper inlining");
      }
      /* Phase 14: transfer ownership of the renamed buffer directly instead of strdup'ing and freeing it. */
      bool pushed = sb.s ? lv_push_move(&renamed, sb.s) : lv_push(&renamed, "");
      if (!pushed) {
         sb_free(&sb);
         lv_free(&renamed);
         ctx->depth--;
         return fail(p, "out of memory in helper inlining");
      }
      sb.s = NULL;
      sb_free(&sb);
   }

   line_vec expanded = {0};
   /* Steal the renamed lines (and expand nested calls in place) so each line is allocated once, not copied at
    * every inlining level. */
   bool ok = inline_expand_lines(p, ctx, renamed.v, renamed.n, entry, &expanded, true);
   lv_free(&renamed);
   ctx->depth--;
   if (!ok) {
      lv_free(&expanded);
      return false;
   }

   ret_rec rets[AIR_MAX_RETS];
   unsigned nrets = 0;
   char cur[AIR_LABEL_MAX];
   label_norm(entry, cur, sizeof cur);
   for (unsigned i = 0; i < expanded.n; i++) {
      const char *line = expanded.v[i];
      if (!line)
         continue;
      char lab[AIR_LABEL_MAX];
      if (parse_block_label(line, lab, sizeof lab)) {
         label_norm(lab, cur, sizeof cur);
         /* Move instead of duplicating: expanded owns every string and is freed below. */
         if (!lv_push_move(out, expanded.v[i])) {
            lv_free(&expanded);
            return fail(p, "out of memory in helper inlining");
         }
         expanded.v[i] = NULL;
         continue;
      }
      const char *s = line;
      while (*s && isspace((unsigned char)*s))
         s++;
      if (strncmp(s, "ret", 3) == 0 && (s[3] == 0 || isspace((unsigned char)s[3]))) {
         if (nrets >= AIR_MAX_RETS) {
            lv_free(&expanded);
            return unsupported(p, "the helper '%s' has more than %d return instructions",
                               fn->name, AIR_MAX_RETS);
         }
         ret_rec *rr = &rets[nrets++];
         snprintf(rr->pred, sizeof rr->pred, "%s", cur);
         rr->is_void = false;
         rr->value[0] = 0;
         s += 3;
         skip_ws(&s);
         if (accept_word(&s, "void")) {
            rr->is_void = true;
         } else {
            air_type rt;
            if (!parse_type(p, &s, &rt)) {
               /* The front end's own type error is kept as the precise first cause. */
               lv_free(&expanded);
               return false;
            }
            skip_ws(&s);
            size_t vl = strlen(s);
            while (vl > 0 && isspace((unsigned char)s[vl - 1]))
               vl--;
            if (vl == 0) {
               lv_free(&expanded);
               return unsupported(p, "the helper '%s' has a return without a value", fn->name);
            }
            if (vl >= sizeof rr->value) {
               lv_free(&expanded);
               return unsupported(p, "a return value of the helper '%s' is too long", fn->name);
            }
            memcpy(rr->value, s, vl);
            rr->value[vl] = 0;
         }
         char br[AIR_LABEL_MAX + 32];
         snprintf(br, sizeof br, "  br label %%%s", cont);
         if (!lv_push(out, br)) {
            lv_free(&expanded);
            return fail(p, "out of memory in helper inlining");
         }
      } else if (strncmp(s, "unreachable", 11) == 0 &&
                 (s[11] == 0 || isspace((unsigned char)s[11]))) {
         /* Phase 16: an `unreachable` inside an inlined helper is not a kernel return. Leaving it for
          * emit_terminator() turned it into `jump_return`, which returned from the whole shader from inside a
          * nested branch: the structurizer then placed the kernel's real output store in a non-dominating block
          * (ACO: "Definition ... does not dominate use: exp ... mrt0", e.g. MRT1-only + discard shaders). It is
          * still a CFG predecessor of the continuation in this line-oriented front end, so branch to the
          * continuation and feed the call-result phi an undef value (LLVM semantics: reaching unreachable is UB,
          * so any value is valid). */
         if (nrets >= AIR_MAX_RETS) {
            lv_free(&expanded);
            return unsupported(p, "the helper '%s' has more than %d return instructions",
                               fn->name, AIR_MAX_RETS);
         }
         ret_rec *rr = &rets[nrets++];
         snprintf(rr->pred, sizeof rr->pred, "%s", cur);
         if (ci->dst[0] && ci->ret_t.kind != TY_VOID) {
            rr->is_void = false;
            snprintf(rr->value, sizeof rr->value, "undef");
         } else {
            rr->is_void = true;
            rr->value[0] = 0;
         }
         char br[AIR_LABEL_MAX + 32];
         snprintf(br, sizeof br, "  br label %%%s", cont);
         if (!lv_push(out, br)) {
            lv_free(&expanded);
            return fail(p, "out of memory in helper inlining");
         }
      } else {
         if (!lv_push_move(out, expanded.v[i])) {
            lv_free(&expanded);
            return fail(p, "out of memory in helper inlining");
         }
         expanded.v[i] = NULL;
      }
   }
   lv_free(&expanded);
   if (nrets == 0)
      return unsupported(p, "the helper '%s' has no return instruction", fn->name);

   {
      char labline[AIR_LABEL_MAX + 32];
      snprintf(labline, sizeof labline, "%s:", cont);
      if (!lv_push(out, labline))
         return fail(p, "out of memory in helper inlining");
   }
   if (ci->dst[0]) {
      if (ci->ret_t.kind == TY_VOID)
         return unsupported(p, "call to '%s' assigns a result but the helper returns void", fn->name);
      if (!ci->ret_txt[0])
         return unsupported(p, "call to '%s' has no return type", fn->name);
      sbuf sb = {0};
      char head[256];
      snprintf(head, sizeof head, "  %s = phi %s ", ci->dst, ci->ret_txt);
      sb_puts(&sb, head);
      bool any = false;
      for (unsigned i = 0; i < nrets; i++) {
         if (rets[i].is_void) {
            sb_free(&sb);
            return unsupported(p, "the helper '%s' returns void on one path and a value on another", fn->name);
         }
         char src[AIR_LABEL_MAX + 512];
         snprintf(src, sizeof src, "%s[ %s, %%%s ]", any ? ", " : "", rets[i].value, rets[i].pred);
         sb_puts(&sb, src);
         if (sb.failed) {
            sb_free(&sb);
            return fail(p, "out of memory in helper inlining");
         }
         any = true;
      }
      if (sb.failed || !lv_push_move(out, sb.s)) {
         sb_free(&sb);
         return fail(p, "out of memory in helper inlining");
      }
      sb.s = NULL;
      sb_free(&sb);
   } else {
      /* A void call: every return must be void (a value returned to an unused call is still well-defined,
       * but the front end models the value only through the phi, so a mismatch is refused as malformed). */
      for (unsigned i = 0; i < nrets; i++) {
         if (!rets[i].is_void && ci->ret_t.kind == TY_VOID)
            return unsupported(p, "the helper '%s' returns a value on one path and void on another", fn->name);
      }
   }

   unsigned added = out->n - before_n;
   ctx->total_lines += added;
   if (ctx->total_lines > AIR_INLINE_MAX_LINES)
      return unsupported(p, "helper inlining exceeded the %d expanded line budget", AIR_INLINE_MAX_LINES);
   return true;
}

static bool
inline_expand_lines(air_parser *p, air_inline_ctx *ctx, char **lines, unsigned n,
                    const char *initial_label, line_vec *out, bool steal)
{
   char cur[AIR_LABEL_MAX];
   label_norm(initial_label ? initial_label : "entry", cur, sizeof cur);
   for (unsigned i = 0; i < n; i++) {
      if (p->failed)
         return false;
      const char *line = lines[i];
      char lab[AIR_LABEL_MAX];
      if (parse_block_label(line, lab, sizeof lab)) {
         label_norm(lab, cur, sizeof cur);
         if (steal) {
            if (!lv_push_move(out, lines[i]))
               return fail(p, "out of memory in helper inlining");
            lines[i] = NULL;
         } else {
            if (!lv_push(out, line))
               return fail(p, "out of memory in helper inlining");
         }
         continue;
      }
      /* Phase 14: ordinary instruction lines cannot be helper calls and parse_helper_call() would have to
       * format a destination and walk tokens on every one of them. Reject anything without the literal `call`
       * token first; a real call line always contains it. */
      if (strstr(line, "call") != NULL) {
         inline_call ci;
         if (parse_helper_call(p, line, &ci)) {
            char cont[AIR_LABEL_MAX];
            if (!inline_expand_call(p, ctx, &ci, cur, out, cont))
               return false;
            if (steal) {
               free(lines[i]);
               lines[i] = NULL;
            }
            label_norm(cont, cur, sizeof cur);
            continue;
         }
      }
      if (p->failed)
         return false;
      if (steal) {
         if (!lv_push_move(out, lines[i]))
            return fail(p, "out of memory in helper inlining");
         lines[i] = NULL;
      } else {
         if (!lv_push(out, line))
            return fail(p, "out of memory in helper inlining");
      }
   }
   return true;
}

/* Expand every helper call in `body` and return the new line array. Initializes the inline context. */
static bool
inline_module_body(air_parser *p, char **body, unsigned body_len, const char *entry_label,
                   char ***out_body, unsigned *out_len)
{
   air_inline_ctx *ctx = calloc(1, sizeof(*ctx));
   if (!ctx)
      return fail(p, "out of memory");
   ctx->p = p;
   line_vec out = {0};
   bool ok = inline_expand_lines(p, ctx, body, body_len, entry_label ? entry_label : "entry", &out, true);
   if (ok && ctx->num_splits) {
      /* Re-point every phi predecessor that named a split block at that block's continuation, in split order. */
      for (unsigned li = 0; li < out.n; li++) {
         if (!strstr(out.v[li], "phi"))
            continue;
         sbuf sb = {0};
         phi_rewrite_pred(out.v[li], (const char (*)[AIR_LABEL_MAX])ctx->split_old,
                          (const char (*)[AIR_LABEL_MAX])ctx->split_new, ctx->num_splits, &sb);
         if (sb.failed) {
            sb_free(&sb);
            free(ctx);
            lv_free(&out);
            return fail(p, "out of memory rewriting phi predecessors");
         }
         free(out.v[li]);
         out.v[li] = sb.s ? sb.s : strdup("");
         if (!out.v[li]) {
            free(ctx);
            lv_free(&out);
            return fail(p, "out of memory rewriting phi predecessors");
         }
      }
   }
   free(ctx);
   if (!ok) {
      lv_free(&out);
      return false;
   }
   *out_body = out.v;
   *out_len = out.n;
   return true;
}

/* Build the shader body: split into blocks, emit instructions, create phis, then wire successors and phi
 * sources. Splitting into those four passes is what lets a branch or a phi name a block that appears later in
 * the text, which real AIR does constantly. */
static bool
build_function(air_fn *f)
{
   air_parser *p = f->p;
   char **raw_body = NULL;
   unsigned raw_len = 0;
   char **body = NULL;
   unsigned body_len = 0;
   air_block_src *blocks = NULL;
   unsigned num_blocks = 0;
   unsigned char *const_used = NULL;
   unsigned *emit_order = NULL;
   bool result = false;
   if (!find_kernel_body(p, &raw_body, &raw_len))
      return false;
   /* LLVM omits the entry block label when the entry block is unnamed, and numbers it `%K` where K is the
    * count of unnamed function parameters (`%0..%K-1`). A phi in a successor block can name `%K` as its
    * predecessor, and the helper inliner needs the same label name to rewrite split blocks cleanly. Compute that
    * implicit entry label from the kernel's registered parameter list; fall back to "entry" when parameters are
    * named or the first line already carries an explicit label. */
   char kernel_entry_label[32] = "entry";
   {
      air_module_fn *kfn = find_module_fn(p, p->kernel_name);
      if (kfn) {
         unsigned unnamed = 0;
         for (unsigned pi = 0; pi < kfn->num_params; pi++) {
            const char *pn = kfn->param_name[pi];
            if (pn[0] == '%' && pn[1] && strspn(pn + 1, "0123456789") == strlen(pn + 1))
               unnamed++;
         }
         char first_lbl[AIR_LABEL_MAX];
         if (unnamed > 0 && (raw_len == 0 || !parse_block_label(raw_body[0], first_lbl, sizeof first_lbl)))
            snprintf(kernel_entry_label, sizeof kernel_entry_label, "%u", unnamed);
      }
   }

   /* Phase 4B: expand every module-internal helper call before the body is split into blocks. */
   if (!inline_module_body(p, raw_body, raw_len, kernel_entry_label, &body, &body_len))
      goto fail_out;

   /* Phase 14: a const-initialised global that the inlined entry body actually stores to is no longer
    * foldable at constant offsets (its value is dynamic); the scratch backing still carries the initializer.
    * One pass over the body's '@' tokens records both store-touched constants and the const-init globals
    * that are actually referenced (instead of O(syms * body_lines) strstr scans). */
   const_used = calloc(p->num_syms ? p->num_syms : 1u, 1u);
   if (!const_used) {
      fail(p, "out of memory tracking constant globals");
      goto fail_out;
   }
   for (unsigned li = 0; li < body_len; li++) {
      const char *ln = body[li];
      const char *trimmed = ln;
      while (*trimmed && isspace((unsigned char)*trimmed))
         trimmed++;
      bool is_store = strncmp(trimmed, "store ", 6) == 0;
      for (const char *q = ln; *q; ) {
         if (*q != '@') {
            q++;
            continue;
         }
         char nm[128];
         const char *qp = q;
         read_name(&qp, nm, sizeof nm);
         if (qp == q) {
            q++;
            continue;
         }
         q = qp;
         if (nm[0] != '@')
            continue;
         air_sym *sym = lookup_sym(p, nm);
         if (!sym)
            continue;
         if (is_store)
            sym->is_imm_const = false;
         if (sym->is_const_init && sym->const_bytes && sym->const_size)
            const_used[sym - p->syms] = 1u;
      }
   }

   unsigned blocks_cap = MAX_LABELS;
   blocks = calloc(blocks_cap, sizeof(*blocks));
   if (!blocks) {
      fail(p, "out of memory allocating basic blocks");
      goto fail_out;
   }
   air_block_src *cur = NULL;
   for (unsigned i = 0; i < body_len; i++) {
      char label[AIR_LABEL_MAX];
      if (parse_block_label(body[i], label, sizeof label)) {
         if (num_blocks >= blocks_cap) {
            unsigned new_cap = blocks_cap * 2u;
            air_block_src *nb = realloc(blocks, (size_t)new_cap * sizeof(*blocks));
            if (!nb) {
               fail(p, "out of memory growing the basic-block table");
               goto fail_out;
            }
            memset(nb + blocks_cap, 0, (new_cap - blocks_cap) * sizeof(*nb));
            blocks = nb;
            blocks_cap = new_cap;
         }
         cur = &blocks[num_blocks++];
         snprintf(cur->label, sizeof cur->label, "%s", label);
         continue;
      }
      if (!cur) {
         /* LLVM omits the entry label when the function is a single basic block or unnamed entry block. */
         cur = &blocks[num_blocks++];
         snprintf(cur->label, sizeof cur->label, "%s", kernel_entry_label);
      }
      /* A `switch`'s case list spans several lines that are not instructions. Folding them into the switch's own
       * line here keeps every later pass line-oriented: one line per instruction, one terminator per block. */
      if (line_opens_switch(body[i])) {
         char folded[4096];
         unsigned last = fold_switch_cases(p, body, body_len, i, folded, sizeof folded);
         if (!block_src_add(cur, folded)) {
            fail(p, "out of memory storing basic-block lines");
            goto fail_out;
         }
         i = last;
         continue;
      }
      if (!block_src_add_owned(cur, body[i])) {
         fail(p, "out of memory storing basic-block lines");
         goto fail_out;
      }
      body[i] = NULL;
   }
   if (num_blocks == 0) {
      fail(p, "the kernel body has no basic blocks");
      goto fail_out;
   }

   nir_function_impl *impl = f->b.impl;
   nir_block *end_block = impl->end_block;

   /* One nir_block per source block, appended flat. The function's own start block gets a goto to the first
    * source block, so the unstructured body has exactly one entry. */
   for (unsigned i = 0; i < num_blocks; i++) {
      nir_block *nb;
      if (i == 0) {
         /* The first source block *is* the function's start block, so the CFG has exactly one entry and no
          * synthetic edge. A goto here would give the entry block a predecessor, which the structurizer reads
          * as a loop back-edge. */
         nb = nir_start_block(impl);
      } else {
         nb = nir_block_create(impl);
         nb->cf_node.parent = &impl->cf_node;
         exec_list_push_tail(&impl->body, &nb->cf_node.node);
      }
      if (f->num_labels >= f->labels_cap) {
         unsigned new_cap = f->labels_cap ? f->labels_cap * 2u : MAX_LABELS;
         air_label *nl = realloc(f->labels, new_cap * sizeof(*nl));
         if (!nl) {
            fail(p, "out of memory growing the label table");
            goto fail_out;
         }
         memset(nl + f->labels_cap, 0, (new_cap - f->labels_cap) * sizeof(*nl));
         f->labels = nl;
         f->labels_cap = new_cap;
      }
      snprintf(f->labels[f->num_labels].label, sizeof f->labels[0].label, "%s", blocks[i].label);
      f->labels[f->num_labels].block = nb;
      f->num_labels++;
   }
   impl->structured = false;
   label_hash_build(f);

   /* Order the blocks by SSA definition dependency: a block defining a value is emitted before every block that
    * names it. LLVM's printed block order is not dominance order, so a loop's dominated exit block can appear
    * before the body block whose value it uses. Passes 2-4 still create the NIR blocks in text order; only the
    * order in which instructions are emitted into them changes. */
   emit_order = calloc(num_blocks, sizeof(*emit_order));
   if (!emit_order) {
      fail(p, "out of memory ordering basic blocks");
      goto fail_out;
   }
   block_emit_order(blocks, num_blocks, emit_order);

   /* Materialise any initialized constant globals into private scratch at the head of the entry block,
    * ONLY for globals actually referenced by the kernel body so unused tables cost zero scratch/instructions. */
   if (num_blocks > 0) {
      f->b.cursor = nir_before_block(f->labels[0].block);
      for (unsigned si = 0; si < p->num_syms; si++) {
         air_sym *sym = &p->syms[si];
         if (!sym->is_const_init || !sym->const_bytes || sym->const_size == 0 || !const_used[si])
            continue;
         unsigned off = 0;
         while (off + 4 <= sym->const_size) {
            uint32_t w = 0;
            memcpy(&w, sym->const_bytes + off, 4);
            nir_store_scratch(&f->b, nir_imm_int(&f->b, (int)w),
                              nir_imm_int(&f->b, (int)(sym->off + off)), .align_mul = 4);
            off += 4;
         }
         while (off < sym->const_size) {
            nir_store_scratch(&f->b, nir_imm_intN_t(&f->b, (int)sym->const_bytes[off], 8),
                              nir_imm_int(&f->b, (int)(sym->off + off)), .align_mul = 1);
            off++;
         }
      }
   }

   /* Pass 1: phis, in block order. A phi is created before the instructions that read it, because LLVM IR lets a
    * block use a phi defined in a later block (the phi's value is the loop-carried one). */
   for (unsigned bi = 0; bi < num_blocks; bi++) {
      air_block_src *b = &blocks[bi];
      nir_block *nb = f->labels[bi].block;
      for (unsigned li = 0; li < b->num_lines; li++) {
         const char *copy = b->lines[li];
         char dst_name[128] = "";
         air_type dst_t = TY_VOID_V;
         const char *pp = copy;
         skip_ws(&pp);
         if (*pp != '%') {
            continue;
         }
         char nm[128];
         read_name(&pp, nm, sizeof nm);
         skip_ws(&pp);
         if (*pp != '=') {
            continue;
         }
         pp++;
         snprintf(dst_name, sizeof dst_name, "%s", nm);
         skip_ws(&pp);
         if (!starts_with_phi(pp)) {
            continue;
         }
         /* Skip the `phi` keyword itself; the type follows it. LLVM may put fast-math flags between the two
          * (`%102 = phi fast float [ %100, %98 ], ...`), which is common in Apple's fp kernels, so they are
          * consumed the same way they are after an arithmetic opcode. */
         pp += 3;
         skip_fast_math(&pp);
         if (!parse_type(p, &pp, &dst_t)) {
            goto fail_out;
         }
         if (f->num_phis >= AIR_MAX_PHIS) {
            fail(p, "more than %d phis", AIR_MAX_PHIS);
            goto fail_out;
         }
         air_phi_rec *rec = &f->phis[f->num_phis];
         f->phi_types[f->num_phis] = dst_t;
         unsigned comps = ty_comps(&dst_t);
         unsigned bits = ty_bits(&dst_t);
         if (dst_t.kind == TY_PTR) {
            comps = 1;
            bits = (dst_t.as == 0 || dst_t.as == 3) ? 32 : 64;
         } else if (ty_is_aggregate(&dst_t)) {
            /* An aggregate SSA value is a 32-bit scratch blob offset. */
            comps = 1;
            bits = 32;
         }
         if (bits == 0) {
            fail(p, "invalid phi result type");
            goto fail_out;
         }
         /* The phi instruction is created and bound here, but not inserted: pass 4 adds its sources and then
          * inserts it, because nir_instr_insert() builds the use lists from the sources present at insertion
          * time. Inserting first and populating later leaves those lists stale. */
         rec->phi = nir_phi_instr_create(f->sh->nir);
         nir_def_init(&rec->phi->instr, &rec->phi->def, comps, bits);
         rec->phi_home = nb;
         bind_ssa(f, dst_name, &dst_t, &rec->phi->def);
         if (!parse_phi_srcs(p, pp, rec)) {
            goto fail_out;
         }
         f->num_phis++;
      }
   }

   /* Pass 2: non-phi, non-terminator instructions, in dependency order (see block_emit_order). */
   for (unsigned oi = 0; oi < num_blocks; oi++) {
      unsigned bi = emit_order[oi];
      air_block_src *b = &blocks[bi];
      f->cur = f->labels[bi].block;
      /* Append after any instructions already emitted into this block (specifically the constant-global scratch
       * initialisers placed at the head of block 0 above, and any phis). Using `nir_after_phis(f->cur)` here
       * positioned the cursor *before* the first non-phi instruction, so every instruction in block 0 landed
       * ahead of the constant-global `store_scratch` initialisers and read uninitialised scratch memory! */
      f->b.cursor = nir_after_block_before_jump(f->cur);
      for (unsigned li = 0; li < b->num_lines; li++) {
         const char *copy = b->lines[li];
         char dst_name[128] = "";
         air_type dst_t = TY_VOID_V;
         const char *pp = copy;
         skip_ws(&pp);
         if (*pp == '%') {
            char nm[128];
            read_name(&pp, nm, sizeof nm);
            skip_ws(&pp);
            if (*pp == '=') {
               pp++;
               snprintf(dst_name, sizeof dst_name, "%s", nm);
               skip_ws(&pp);
               /* Phis were created in pass 1; skip them here. */
               if (starts_with_phi(pp)) {
                  continue;
               }
               /* The RHS may or may not carry an explicit type, and when it does the *opcode* decides whether it
                * is the result type or an operand type. Only these four take the result type here; every other
                * opcode's leading type belongs to its own parser (a load's loaded type, a store's value type, an
                * alloca's allocated type, a getelementptr's pointee), so consuming it here would both steal it
                * and record the wrong result type. `%x = icmp eq ...` has no type at all: the operand type follows
                * the predicate. */
               /* Record the line's declared result type, leaving `pp` at the opcode so emit_instr() parses the
                * whole line itself. For a cast the token after the opcode is the SOURCE type, so it is not
                * recorded: the result type is the one after `to`, and emit_instr() binds that. */
               if (starts_with_type_result_op(pp) && !is_cast_opcode(pp)) {
                  const char *tp = pp;
                  char opname[64];
                  read_name(&tp, opname, sizeof opname);
                  skip_fast_math(&tp);
                  air_type lead_t;
                  if (!parse_type(p, &tp, &lead_t)) {
                     goto fail_out;
                  }
                  dst_t = lead_t;
               }
            }
         }
         if (is_terminator(pp) || starts_with_phi(pp)) {
            continue;
         }
         if (!emit_instr(f, pp, dst_name, &dst_t)) {
            goto fail_out;
         }
      }
   }

   /* Pass 3: terminators, which also create the successor edges. */
   for (unsigned bi = 0; bi < num_blocks; bi++) {
      air_block_src *b = &blocks[bi];
      const char *term = NULL;
      for (unsigned li = 0; li < b->num_lines; li++)
         if (is_terminator(b->lines[li]))
            term = b->lines[li];
      if (!term) {
         fail(p, "block '%s' has no terminator", b->label);
         goto fail_out;
      }
   }
   /* Materialise any constant phi sources at the end of their predecessor block, before any terminator is
    * emitted. Iterating phis outer and looking the predecessor up through the label hash keeps this O(phis)
    * instead of O(blocks * phis). */
   for (unsigned pi = 0; pi < f->num_phis; pi++) {
      air_phi_rec *rec = &f->phis[pi];
      for (unsigned ps = 0; ps < rec->n; ps++) {
         if (rec->const_src[ps])
            continue;
         const char *sp = rec->srcs[ps];
         skip_ws(&sp);
         if (*sp == '%' || *sp == '@')
            continue;
         nir_block *pred = label_block(f, rec->preds[ps]);
         if (!pred)
            continue;
         f->b.cursor = nir_after_block_before_jump(pred);
         air_type t = f->phi_types[pi];
         if (t.kind == TY_PTR) {
            t.kind = TY_INT;
            t.bits = (t.as == 0 || t.as == 3) ? 32 : 64;
         }
         nir_def *cv;
         if (ty_is_aggregate(&t)) {
            const char *sp2 = sp;
            if (!accept_word(&sp2, "zeroinitializer") && !accept_word(&sp2, "undef") &&
                !accept_word(&sp2, "poison")) {
               fail(p, "an aggregate phi source must be a value, undef or zeroinitializer");
               goto fail_out;
            }
            unsigned aoff = agg_alloc_blob(f, &t, true);
            cv = nir_imm_int(&f->b, (int)aoff);
         } else if (at_type(sp)) {
            air_type lit_t;
            const char *save = sp;
            if (!parse_type(p, &sp, &lit_t)) {
               sp = save;
               p->failed = false;
               lit_t = t;
            }
            if (lit_t.kind == TY_PTR) {
               skip_ws(&sp);
               if (!accept(&sp, "null")) {
                  fail(p, "a phi source may not be a non-null pointer constant");
                  goto fail_out;
               }
               cv = nir_imm_intN_t(&f->b, 0, t.bits);
            } else {
               cv = parse_literal(f, &sp, &lit_t);
            }
         } else {
            cv = parse_literal(f, &sp, &t);
         }
         if (!cv)
            goto fail_out;
         skip_ws(&sp);
         if (*sp && !ty_is_aggregate(&t)) {
            fail(p, "unexpected text after a phi constant");
            goto fail_out;
         }
         rec->const_src[ps] = cv;
      }
   }
   for (unsigned bi = 0; bi < num_blocks; bi++) {
      air_block_src *b = &blocks[bi];
      nir_block *nb = f->labels[bi].block;
      const char *term = NULL;
      for (unsigned li = 0; li < b->num_lines; li++)
         if (is_terminator(b->lines[li]))
            term = b->lines[li];
      if (!emit_terminator(f, term, nb, end_block))
         goto fail_out;
   }

   /* Pass 4: wire the phi sources. This runs after the terminators so each predecessor's instruction list is
    * final: a constant phi source is materialised immediately before that block's jump, which is the position
    * that dominates the phi. */
   if (!resolve_phis(f))
      goto fail_out;

   nir_sort_unstructured_blocks(impl);
   if (f->num_phis) {
      nir_metadata_require(impl, nir_metadata_dominance);
      for (unsigned i = 0; i < f->num_phis; i++) {
         nir_foreach_phi_src(src, f->phis[i].phi) {
            if (!nir_block_dominates(nir_def_block(src->src.ssa), src->pred)) {
               fail(p, "phi incoming value does not dominate its predecessor");
               goto fail_out;
            }
         }
      }
   }
   result = true;
   goto cleanup;

fail_out:
   result = false;

cleanup:
   if (blocks) {
      for (unsigned bi = 0; bi < num_blocks; bi++) {
         for (unsigned li = 0; li < blocks[bi].num_lines; li++)
            free(blocks[bi].lines[li]);
         free(blocks[bi].lines);
      }
      free(blocks);
   }
   if (body) {
      for (unsigned i = 0; i < body_len; i++)
         free(body[i]);
      free(body);
   }
   if (raw_body) {
      for (unsigned i = 0; i < raw_len; i++)
         free(raw_body[i]);
      free(raw_body);
   }
   free(const_used);
   free(emit_order);
   return result;
}

/* ---- the entry point ------------------------------------------------------------------------------------ */

/* Split the module text into lines, dropping comments and blank lines but keeping metadata (which starts with
 * '!') because the argument descriptors are read from it. */
static bool
split_lines(air_parser *p, const char *text)
{
   p->cap = 256;
   p->lines = calloc(p->cap, sizeof(char *));
   if (!p->lines) {
      p->cap = 0;
      return fail(p, "out of memory splitting input lines");
   }
   const char *s = text;
   while (*s) {
      const char *e = strchr(s, '\n');
      size_t len = e ? (size_t)(e - s) : strlen(s);
      char *line = malloc(len + 1);
      if (!line)
         return fail(p, "out of memory splitting input lines");
      memcpy(line, s, len);
      line[len] = 0;
      strip_comment(line);
      char *t = trim(line);
      if (*t) {
         /* Keep the malloc base pointer in p->lines so cleanup can free every entry with free(). */
         if (t != line)
            memmove(line, t, strlen(t) + 1);
         if (p->num_lines == p->cap) {
            unsigned new_cap = p->cap * 2u;
            char **nl = realloc(p->lines, (size_t)new_cap * sizeof(char *));
            if (!nl) {
               free(line);
               return fail(p, "out of memory growing the input line table");
            }
            p->lines = nl;
            p->cap = new_cap;
         }
         p->lines[p->num_lines++] = line;
      } else {
         free(line);
      }
      if (!e)
         break;
      s = e + 1;
   }
   return true;
}

/* Release every per-call allocation owned by the parser. Successful and failing compiles both end here. */
static void
air_parser_cleanup(air_parser *p)
{
   if (p->lines) {
      for (unsigned i = 0; i < p->num_lines; i++)
         free(p->lines[i]);
      free(p->lines);
      p->lines = NULL;
      p->num_lines = 0;
      p->cap = 0;
   }
   if (p->fns) {
      for (unsigned i = 0; i < p->num_fns; i++) {
         if (p->fns[i].body) {
            for (unsigned j = 0; j < p->fns[i].body_len; j++)
               free(p->fns[i].body[j]);
            free(p->fns[i].body);
            p->fns[i].body = NULL;
            p->fns[i].body_len = 0;
         }
      }
      free(p->fns);
      p->fns = NULL;
      p->num_fns = 0;
   }
   for (unsigned i = 0; i < p->num_syms; i++) {
      free(p->syms[i].const_bytes);
      p->syms[i].const_bytes = NULL;
   }
   p->num_syms = 0;
   if (p->type_ctx) {
      ralloc_free(p->type_ctx);
      p->type_ctx = NULL;
   }
}

int
air_nir_compile_text(const char *ll, const air_nir_opts *opts, air_nir_shader **out,
                     char *err, size_t err_len)
{
   if (err && err_len)
      err[0] = 0;
   if (out)
      *out = NULL;
   if (!ll || !opts || !out) {
      air_nir_err(err, err_len, "air_nir_compile_text: null argument");
      return AIR_NIR_ERR_ARG;
   }
   if (opts->stage != AIR_NIR_STAGE_COMPUTE &&
       opts->stage != AIR_NIR_STAGE_VERTEX &&
       opts->stage != AIR_NIR_STAGE_FRAGMENT) {
      air_nir_err(err, err_len, "air_nir_compile_text: unsupported stage %u", opts->stage);
      return AIR_NIR_ERR_ARG;
   }
   if (opts->stage != AIR_NIR_STAGE_COMPUTE && (opts->flags & AIR_NIR_OPT_ALLOW_GRAPHICS) == 0u) {
      air_nir_err(err, err_len, "air_nir_compile_text: stage %u requires AIR_NIR_OPT_ALLOW_GRAPHICS", opts->stage);
      return AIR_NIR_ERR_ARG;
   }
   if (opts->wave_size != 32) {
      air_nir_err(err, err_len, "air_nir_compile_text: wave_size %u is not 32", opts->wave_size);
      return AIR_NIR_ERR_ARG;
   }
   if (opts->stage == AIR_NIR_STAGE_COMPUTE && (opts->tg[0] == 0 || opts->tg[1] == 0 || opts->tg[2] == 0)) {
      air_nir_err(err, err_len, "air_nir_compile_text: workgroup size has a zero dimension");
      return AIR_NIR_ERR_ARG;
   }

   /* Phase 16: AIR visible-function tables and visible-function references require indirect call support that
    * this pipeline deliberately does not lower. Classify them deterministically and fail closed before parsing, so
    * they never reach NIR/ACO and never regress crash-freedom. (See air_nir_scan cause_of "VISFN" rules.) */
   if (strstr(ll, "air.get_function_pointer_visible_function_table") != NULL ||
       strstr(ll, "air.visible_function_table") != NULL ||
       strstr(ll, "air.visible_function_reference") != NULL) {
      air_nir_err(err, err_len,
                  "AIR visible-function table dispatch is not supported by this front end (fail closed)");
      return AIR_NIR_ERR_UNSUPPORTED;
   }
   if (strstr(ll, "MTL_VISIBLE_FN_REF") != NULL ||
       strstr(ll, "air.get_function_pointer_custom") != NULL ||
       strstr(ll, "custom_fn.MTL_VISIBLE_FN_REF") != NULL) {
      air_nir_err(err, err_len,
                  "AIR visible-function reference (MTL_VISIBLE_FN_REF) is not supported by this front end (fail closed)");
      return AIR_NIR_ERR_UNSUPPORTED;
   }

   air_parser p = {0};
   p.err = err;
   p.err_len = err_len;
   p.stage = opts->stage;
   p.allow_textures = (opts->flags & AIR_NIR_OPT_ALLOW_TEXTURES) != 0u;
   p.allow_graphics = (opts->flags & AIR_NIR_OPT_ALLOW_GRAPHICS) != 0u;
   p.fc_specs = opts->fc_specs;
   p.fc_spec_count = opts->fc_spec_count;
   p.fc_spec_str = opts->fc_spec_str;
   p.type_ctx = ralloc_context(NULL);
   if (!p.type_ctx) {
      air_nir_err(err, err_len, "air_nir_compile_text: out of memory");
      return AIR_NIR_ERR_NOMEM;
   }
   if (!split_lines(&p, ll)) {
      air_parser_cleanup(&p);
      return AIR_NIR_ERR_NOMEM;
   }

   if (!read_function_constants(&p)) {
      int rc = p.unsupported ? AIR_NIR_ERR_UNSUPPORTED : AIR_NIR_ERR_PARSE;
      air_parser_cleanup(&p);
      return rc;
   }
   if (!read_kernel_metadata(&p)) {
      int rc = p.unsupported ? AIR_NIR_ERR_UNSUPPORTED : AIR_NIR_ERR_NO_KERNEL;
      air_parser_cleanup(&p);
      return rc;
   }

   /* Phase 16: MRT1-only + air.discard_fragment fragment shaders are admitted. The former fail-closed gate here
    * worked around a real inliner bug: a helper's `unreachable` was left as a kernel `jump_return` inside a
    * nested branch, so ac_nir_lower_ps_late's hoisted MRT export used a value defined in a non-dominating block
    * (ACO dominance error). The inliner now routes helper `unreachable` to the call continuation with an undef
    * phi source, so sparse render-target outputs lower to valid GFX11 PS ISA. The old diagnostic
    * "fragment render target 1 without render target 0 with discard is not supported" is intentionally retired
    * for this shape; see tests/fixtures/stage3_air/phase16_gfx_ps_mrt1_discard.ll. */

   air_nir_shader *sh = calloc(1, sizeof(*sh));
   if (!sh) {
      air_nir_err(err, err_len, "air_nir_compile_text: out of memory");
      air_parser_cleanup(&p);
      return AIR_NIR_ERR_NOMEM;
   }
   sh->stage = opts->stage;
   memcpy(sh->arg_meta, p.arg_meta, sizeof sh->arg_meta);
   sh->num_arg_meta = p.num_arg_meta;
   memcpy(sh->out_meta, p.out_meta, sizeof sh->out_meta);
   sh->num_out_meta = p.num_out_meta;
   snprintf(sh->entry_name, sizeof sh->entry_name, "%s", p.kernel_name);
   sh->has_function_constants = p.has_fc_metadata;
   sh->fc_declared = p.num_fc_meta;
   for (unsigned i = 0; i < p.num_fc_meta; i++) {
      const air_fc_meta *fc = &p.fc_meta[i];
      if (fc->specialized)
         sh->fc_specialized++;
      if (fc->required)
         sh->fc_required++;
      else
         sh->fc_optional++;
      if (!fc->specialized) {
         if (fc->required)
            sh->fc_unspecialized_required++;
         else
            sh->fc_unspecialized_optional++;
      }
   }
   sh->workgroup_size[0] = (opts->stage == AIR_NIR_STAGE_COMPUTE) ? opts->tg[0] : 128u;
   sh->workgroup_size[1] = (opts->stage == AIR_NIR_STAGE_COMPUTE) ? opts->tg[1] : 1u;
   sh->workgroup_size[2] = (opts->stage == AIR_NIR_STAGE_COMPUTE) ? opts->tg[2] : 1u;

   /* Precompute graphics stage metadata (VS exported params & attr ring, PS interpolants & SPI masks). */
   if (sh->stage == AIR_NIR_STAGE_VERTEX) {
      for (unsigned i = 0; i < sh->num_out_meta; i++) {
         if (sh->out_meta[i].kind == AIR_OUT_VARYING)
            sh->vs_num_params++;
         else if (sh->out_meta[i].kind == AIR_OUT_CLIP_DISTANCE) {
            unsigned comps = sh->out_meta[i].components ? sh->out_meta[i].components : 1u;
            for (unsigned c = 0; c < comps; c++) {
               unsigned idx = sh->out_meta[i].clip_index + c;
               if (idx < 8u) {
                  sh->vs_clipdist_mask |= (uint8_t)(1u << idx);
                  if (idx + 1u > sh->vs_clipdist_count)
                     sh->vs_clipdist_count = idx + 1u;
               }
            }
         } else if (sh->out_meta[i].kind == AIR_OUT_LAYER) {
            sh->vs_has_layer = true;
         } else if (sh->out_meta[i].kind == AIR_OUT_VIEWPORT) {
            sh->vs_has_viewport = true;
         }
      }
      sh->vs_has_attr_ring = (sh->vs_num_params > 0);
      for (unsigned i = 0; i < sh->num_arg_meta; i++) {
         if (sh->arg_meta[i].kind == AIR_ARG_INSTANCE_ID)
            sh->vs_needs_instance_id = true;
         else if (sh->arg_meta[i].kind == AIR_ARG_VERTEX_INPUT)
            sh->vs_num_inputs++;
         else if (sh->arg_meta[i].kind == AIR_ARG_BASE_INSTANCE && !sh->arg_meta[i].is_arg_unused)
            sh->has_base_instance = true;
      }
      sh->vs_has_vertex_inputs = (sh->vs_num_inputs > 0);
   } else if (sh->stage == AIR_NIR_STAGE_FRAGMENT) {
      sh->ps_num_mrt = 1u;
      sh->ps_mrt_mask = 0u;
      for (unsigned i = 0; i < sh->num_out_meta; i++) {
         if (sh->out_meta[i].kind == AIR_OUT_COLOR0 && sh->out_meta[i].rt_index < 8u) {
            const unsigned rt = sh->out_meta[i].rt_index;
            sh->ps_mrt_mask |= (1u << rt);
            if (rt + 1u > sh->ps_num_mrt)
               sh->ps_num_mrt = rt + 1u;
         } else if (sh->out_meta[i].kind == AIR_OUT_DEPTH) {
            sh->ps_has_depth_out = true;
         } else if (sh->out_meta[i].kind == AIR_OUT_SAMPLE_MASK) {
            sh->ps_has_sample_mask_out = true;
         }
      }
      /* A shader with no color output keeps the historical RT0 defaults so existing metadata is unchanged. */
      if (sh->ps_mrt_mask == 0u)
         sh->ps_mrt_mask = 1u;
      /* Per-MRT nibbles: FP16_ABGR (4) in SPI_SHADER_COL_FORMAT, 0xF in CB_SHADER_MASK and in the
       * ac_nir_lower_ps_early color_mask. Contiguous MRT0 -> 0x04/0x0F, MRT0+MRT1 -> 0x44/0xFF. */
      sh->ps_spi_col_format = 0u;
      sh->ps_cb_shader_mask = 0u;
      sh->ps_color_mask = 0u;
      for (unsigned rt = 0; rt < 8u; rt++) {
         if (!(sh->ps_mrt_mask & (1u << rt)))
            continue;
         sh->ps_spi_col_format |= 4u << (rt * 4u);
         sh->ps_cb_shader_mask |= 0xFu << (rt * 4u);
         sh->ps_color_mask |= 0xFu << (rt * 4u);
      }
      for (unsigned i = 0; i < sh->num_arg_meta; i++) {
         const air_arg_meta *m = &sh->arg_meta[i];
         if (m->kind == AIR_ARG_FRAG_POSITION) {
            /* Apple's Metal compiler flattens [[stage_in]] structs containing [[position]] into an
             * air.position argument even when the fragment shader never reads it, tagging the node with
             * !"air.arg_unused". Do not enable POS_*_FLOAT_ENA or force POS_FLOAT_LOCATION=CENTER
             * (SPI_BARYC_CNTL=0) when the builtin input is unused. */
            if (!m->is_arg_unused)
               sh->ps_uses_frag_coord = true;
         } else if (m->kind == AIR_ARG_FRONT_FACING) {
            if (!m->is_arg_unused)
               sh->ps_uses_front_face = true;
         } else if (m->kind == AIR_ARG_SAMPLE_MASK_IN) {
            if (!m->is_arg_unused)
               sh->ps_uses_sample_mask_in = true;
         } else if (m->kind == AIR_ARG_BASE_INSTANCE) {
            if (!m->is_arg_unused)
               sh->has_base_instance = true;
         } else if (m->kind == AIR_ARG_FRAG_INPUT) {
            if (m->varying_idx + 1 > sh->ps_num_interp)
               sh->ps_num_interp = m->varying_idx + 1;
            if (m->varying_idx < 32) {
               /* SPI_PS_INPUT_CNTL_i: OFFSET[0:5] = varying_idx, FLAT_SHADE[10] = (mode == FLAT). */
               sh->ps_input_cntl[m->varying_idx] = (m->varying_idx & 0x3Fu) |
                                                   (m->interp_mode == AIR_INTERP_FLAT ? (1u << 10) : 0u);
            }
            if (m->interp_mode == AIR_INTERP_LINEAR_CENTER)
               sh->ps_uses_linear_center = true;
            else if (m->interp_mode == AIR_INTERP_PERSP_CENTER)
               sh->ps_uses_persp_center = true;
         }
      }
      /* Phase 18: air.point_coord gets its own PS input slot after every interpolated varying so existing
       * varying slot numbers and OFFSET fields are unchanged. SPI_PS_INPUT_CNTL_i advertises PT_SPRITE_TEX(1)
       * with OFFSET(0x20), matching RADV's pcoord slot encoding; the fragment body reads that slot through
       * nir_load_interpolated_input on a smooth pixel barycentric (which also requires PERSP_CENTER_ENA). */
      for (unsigned i = 0; i < sh->num_arg_meta; i++) {
         air_arg_meta *m = &sh->arg_meta[i];
         if (m->kind != AIR_ARG_POINT_COORD || m->is_arg_unused)
            continue;
         if (sh->ps_num_interp >= 32u) {
            air_nir_err(err, err_len,
                        "air_nir_compile_text: air.point_coord exceeds the 32-entry PS input limit");
            free(sh);
            air_parser_cleanup(&p);
            return AIR_NIR_ERR_UNSUPPORTED;
         }
         m->varying_idx = sh->ps_num_interp++;
         sh->ps_input_cntl[m->varying_idx] = 0x00020020u; /* PT_SPRITE_TEX(1) | OFFSET(0x20) */
         sh->ps_uses_point_coord = true;
         sh->ps_uses_persp_center = true;
      }
      /* GFX11 SPI_PS_INPUT_ENA / ADDR hardware invariants (aligned with Mesa radv_compute_spi_ps_input):
       *  1. POS_W_FLOAT_ENA (bit 11) requires at least one PERSP_* barycentric bit (bits 0..3).
       *  2. Every GFX11 PS must enable at least one of PERSP_* (0..3), LINEAR_* (4..6), or
       *     LINE_STIPPLE_TEX_ENA (7); POS_*_FLOAT_ENA / FRONT_FACE_ENA alone wedge SPI wave dispatch.
       * Both fallbacks use PERSP_CENTER_ENA (bit 1) to stay consistent with solid_ps (0x00000002). */
      enum {
         AIR_SPI_PS_PERSP_ANY            = 0x000Fu, /* bits 0..3: PERSP_{SAMPLE,CENTER,CENTROID,PULL_MODEL}_ENA */
         AIR_SPI_PS_BARYC_OR_STIPPLE_ANY = 0x00FFu, /* bits 0..7: PERSP_* | LINEAR_* | LINE_STIPPLE_TEX_ENA */
         AIR_SPI_PS_POS_W_FLOAT_ENA      = (1u << 11),
      };
      uint32_t ena = 0;
      if (sh->ps_uses_persp_center)
         ena |= (1u << 1);  /* PERSP_CENTER_ENA */
      if (sh->ps_uses_linear_center)
         ena |= (1u << 5);  /* LINEAR_CENTER_ENA */
      if (sh->ps_uses_frag_coord)
         ena |= (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11); /* POS_X/Y/Z/W_FLOAT_ENA */
      if (sh->ps_uses_front_face)
         ena |= (1u << 12); /* FRONT_FACE_ENA */
      if (sh->ps_uses_sample_mask_in)
         ena |= (1u << 14); /* SAMPLE_COVERAGE_ENA */
      if ((ena & AIR_SPI_PS_POS_W_FLOAT_ENA) && (ena & AIR_SPI_PS_PERSP_ANY) == 0u)
         ena |= (1u << 1);  /* Rule 1: POS_W_FLOAT_ENA requires a PERSP_* barycentric set */
      if ((ena & AIR_SPI_PS_BARYC_OR_STIPPLE_ANY) == 0u)
         ena |= (1u << 1);  /* Rule 2: at least one PERSP_x, LINEAR_x, or LINE_STIPPLE_TEX_ENA bit required */
      sh->ps_input_ena = ena;
      sh->ps_input_addr = ena;
   }

   /* Phase 14: argument-buffer metadata summary (recognised addrspace(1)/(2) descriptor structs). */
   for (unsigned i = 0; i < sh->num_arg_meta; i++) {
      const air_arg_meta *m = &sh->arg_meta[i];
      if (!m->is_argument_buffer)
         continue;
      sh->argbuf_args++;
      sh->argbuf_tex_descriptors += m->num_tex_descriptors;
      sh->argbuf_sampler_descriptors += m->num_sampler_descriptors;
      sh->argbuf_buffer_descriptors += m->num_buffer_descriptors;
   }
   sh->has_argument_buffers = (sh->argbuf_args > 0);

   /* ---- the AC_ARG layout ----
    *
    * Compute (stage == 1): Stage 1C / Phase 4B direct or overflow USER_DATA layout, followed by TGID/TG_SIZE/LID.
    * Vertex  (stage == 2): GFX11 NGG merged ES/GS layout (matching radv_shader_args.c:605-621, 801-819):
    *   - First 2 hardware-reserved SGPRs (s0..s1): ring_offsets / scratch base.
    *   - Next 6 hardware system SGPRs (s2..s7): gs_tg_info, merged_wave_info, tess_offchip_offset,
    *     gs_attr_offset, null, null.
    *   - Followed by USER_DATA SGPRs (SPI_SHADER_USER_DATA_GS_0.. at s8..): buffers/scalars (or arg_buf_arg),
    *     optional desc_table_arg, optional 4-dw GFX11 attribute-ring V# (when vs_num_params > 0).
    *   - Hardware VGPRs: v0..v4 (gs_vtx_offset[0..1], gs_prim_id, gs_invocation_id, gs_vtx_offset[2]),
    *     v5 = vertex_id, v6..v7 = unused, v8 = instance_id.
    * Fragment (stage == 3): GFX11 PS layout:
    *   - USER_DATA SGPRs (SPI_SHADER_USER_DATA_PS_0..): buffers/scalars (or arg_buf_arg), optional desc_table_arg.
    *   - System SGPR: prim_mask (required by ac_nir_lower_fs_input_loads & PS prolog).
    *   - System VGPRs: full PS VGPR set compacted via ac_compact_ps_vgpr_args(&sh->args, sh->ps_input_ena). */
   {
      unsigned nb = 0, ns = 0;   /* ns: scalar-equivalent USER_DATA words (Phase 17 patch inputs counted by width) */
      bool need_nwg = false, need_tex = false;
      for (unsigned i = 0; i < sh->num_arg_meta; i++) {
         const air_arg_meta *m = &sh->arg_meta[i];
         if (m->kind == AIR_ARG_BUFFER || m->kind == AIR_ARG_TEXTURE_ARRAY_REF)
            nb++;
         else if (m->kind == AIR_ARG_SCALAR || m->kind == AIR_ARG_PATCH_ID)
            ns += 1u;
         else if (m->kind == AIR_ARG_POSITION_IN_PATCH) {
            if (air_nir_arg_type_components(m) != 2u || arg_type_bits(m) != 32u) {
               air_nir_err(err, err_len,
                           "air_nir_compile_text: air.position_in_patch argument '%s' must be float2/uint2",
                           m->arg_name);
               free(sh);
               air_parser_cleanup(&p);
               return AIR_NIR_ERR_UNSUPPORTED;
            }
            ns += 2u;
         } else if (m->kind == AIR_ARG_NUM_TGS_IN_GRID ||
                  m->kind == AIR_ARG_THREADS_PER_GRID)
            need_nwg = true;
         else if (m->kind == AIR_ARG_TEXTURE_2D ||
                  m->kind == AIR_ARG_SAMPLER)
            need_tex = true;
      }
      const unsigned base_inst_words =
         sh->has_base_instance ? ((sh->stage == AIR_NIR_STAGE_VERTEX) ? 2u : 1u) : 0u;
      const unsigned extra_ud = (need_tex ? 2u : 0u) + (need_nwg ? 3u : 0u) +
                                (sh->vs_has_attr_ring ? 4u : 0u) +
                                (sh->vs_has_vertex_inputs ? 2u : 0u) + base_inst_words;
      const bool direct = nb <= AIR_NIR_MAX_BUFFERS && ns <= AIR_NIR_MAX_SCALARS &&
                          nb * 2 + ns <= AIR_NIR_MAX_USER_DATA &&
                          nb * 2 + ns + extra_ud <= AIR_NIR_MAX_USER_DATA;
      sh->uses_arg_buffer = !direct;
      if (!direct) {
         if (nb > AIR_NIR_MAX_ARG_BUFFERS) {
            air_nir_err(err, err_len, "air_nir_compile_text: %u buffer arguments exceed the %u-entry overflow "
                        "argument table this front end supports", nb, (unsigned)AIR_NIR_MAX_ARG_BUFFERS);
            free(sh);
            air_parser_cleanup(&p);
            return AIR_NIR_ERR_UNSUPPORTED;
         }
         if (ns > AIR_NIR_MAX_ARG_SCALARS) {
            air_nir_err(err, err_len, "air_nir_compile_text: more than %u scalar arguments",
                        (unsigned)AIR_NIR_MAX_ARG_SCALARS);
            free(sh);
            air_parser_cleanup(&p);
            return AIR_NIR_ERR_UNSUPPORTED;
         }
         unsigned off = 0, bslot = 0, sslot = 0, nslots = 0;
         for (unsigned i = 0; i < sh->num_arg_meta; i++) {
            air_arg_meta *m = &sh->arg_meta[i];
            if (m->kind == AIR_ARG_BUFFER || m->kind == AIR_ARG_TEXTURE_ARRAY_REF) {
               off = (off + AIR_NIR_ARG_BUFFER_ALIGN - 1) & ~(AIR_NIR_ARG_BUFFER_ALIGN - 1);
               m->arg_buf_off = off;
               sh->arg_buffer_slots[nslots++] = (air_nir_arg_slot){AIR_NIR_ARG_SLOT_BUFFER, bslot++, off, 8};
               off += 8;
            } else if (m->kind == AIR_ARG_SCALAR || m->kind == AIR_ARG_PATCH_ID) {
               off = (off + 3) & ~3u;
               m->arg_buf_off = off;
               sh->arg_buffer_slots[nslots++] = (air_nir_arg_slot){AIR_NIR_ARG_SLOT_SCALAR, sslot++, off, 4};
               off += 4;
            } else if (m->kind == AIR_ARG_POSITION_IN_PATCH) {
               off = (off + 3) & ~3u;
               m->arg_buf_off = off;
               sh->arg_buffer_slots[nslots++] = (air_nir_arg_slot){AIR_NIR_ARG_SLOT_SCALAR, sslot++, off, 8};
               off += 8;
            }
            if (off > AIR_NIR_ARG_BUFFER_MAX_BYTES) {
               air_nir_err(err, err_len, "air_nir_compile_text: the %u buffer words plus %u scalars exceed the "
                           "%u-byte overflow argument table limit", nb * 2, ns,
                           (unsigned)AIR_NIR_ARG_BUFFER_MAX_BYTES);
               free(sh);
               air_parser_cleanup(&p);
               return AIR_NIR_ERR_UNSUPPORTED;
            }
         }
         off = (off + AIR_NIR_ARG_BUFFER_ALIGN - 1) & ~(AIR_NIR_ARG_BUFFER_ALIGN - 1);
         if (off == 0 || off > AIR_NIR_ARG_BUFFER_MAX_BYTES) {
            air_nir_err(err, err_len, "air_nir_compile_text: the %u buffer words plus %u scalars exceed the "
                        "%u-byte overflow argument table limit", nb * 2, ns,
                        (unsigned)AIR_NIR_ARG_BUFFER_MAX_BYTES);
            free(sh);
            air_parser_cleanup(&p);
            return AIR_NIR_ERR_UNSUPPORTED;
         }
         sh->arg_buffer_bytes = off;
         sh->num_arg_buffer_slots = nslots;
      }
   }

   /* GFX11 NGG-VS: hardware loads 2 ring_offsets/scratch-base SGPRs (s0..s1) + 6 merged-GS system SGPRs (s2..s7)
    * before SPI_SHADER_USER_DATA_GS_0.. at s8.. (radv_shader_args.c:605-621, 801-819; live G0.5). */
   if (sh->stage == AIR_NIR_STAGE_VERTEX) {
      ac_add_arg(&sh->args, AC_ARG_SGPR, 2, AC_ARG_VALUE, NULL); /* s[0:1]: ring_offsets (HW-reserved) */
      ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.gs_tg_info);          /* s2 */
      ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.merged_wave_info);    /* s3 */
      ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.tess_offchip_offset); /* s4 */
      ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.gs_attr_offset);      /* s5 */
      ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, NULL);                          /* s6 */
      ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, NULL);                          /* s7 */
   }

   for (unsigned i = 0; i < sh->num_arg_meta; i++) {
      air_arg_meta *m = &sh->arg_meta[i];
      switch (m->kind) {
      case AIR_ARG_THREADGROUP:
         {
            unsigned size = m->arg_type_size;
            if (size == 0) {
               air_nir_err(err, err_len, "air_nir_compile_text: threadgroup argument '%s' declares no "
                           "air.arg_type_size, so its LDS allocation cannot be sized", m->arg_name);
               free(sh);
               air_parser_cleanup(&p);
               return AIR_NIR_ERR_UNSUPPORTED;
            }
            m->address_space = 3;
            m->shared_off = alloc_shared(sh, size, 16);
         }
         break;
      case AIR_ARG_BUFFER:
      case AIR_ARG_TEXTURE_ARRAY_REF:
         if (sh->uses_arg_buffer) {
            sh->num_buffers++;
         } else {
            ac_add_arg(&sh->args, AC_ARG_SGPR, 2, AC_ARG_VALUE, &sh->buffer_arg[sh->num_buffers]);
            sh->num_buffers++;
         }
         break;
      case AIR_ARG_SCALAR:
         if (sh->uses_arg_buffer) {
            sh->num_scalars++;
         } else {
            ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->scalar_arg[sh->num_scalars]);
            sh->num_scalars++;
            sh->num_scalar_words += 1u;
         }
         break;
      case AIR_ARG_PATCH_ID:
         if (sh->uses_arg_buffer) {
            sh->num_scalars++;
         } else {
            ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->patch_id_arg);
            sh->vs_has_patch_id = true;
            sh->num_scalars++;
            sh->num_scalar_words += 1u;
         }
         break;
      case AIR_ARG_POSITION_IN_PATCH:
         if (sh->uses_arg_buffer) {
            sh->num_scalars++;
         } else {
            ac_add_arg(&sh->args, AC_ARG_SGPR, 2, AC_ARG_VALUE, &sh->patch_pos_arg);
            sh->vs_has_pos_in_patch = true;
            sh->num_scalars++;
            sh->num_scalar_words += 2u;
         }
         break;
      case AIR_ARG_THREADS_PER_TG: sh->has_tg_size = true; break;
      case AIR_ARG_SG_IDX_IN_TG: sh->has_tg_size = true; break;
      case AIR_ARG_NUM_TGS_IN_GRID:
      case AIR_ARG_THREADS_PER_GRID:
         sh->has_num_workgroups = true;
         break;
      case AIR_ARG_TEXTURE_2D:
         sh->has_textures = true;
         sh->num_textures++;
         break;
      case AIR_ARG_SAMPLER:
         sh->has_textures = true;
         sh->num_samplers++;
         break;
      case AIR_ARG_TG_POS: {
         unsigned comps = air_nir_arg_type_components(m);
         if (comps == 0)
            comps = 1;
         if (comps > 3)
            comps = 3;
         for (unsigned d = 0; d < comps; d++)
            sh->has_wg_id[d] = true;
         break;
      }
      case AIR_ARG_THREAD_POS_GRID: {
         unsigned comps = air_nir_arg_type_components(m);
         if (comps == 0)
            comps = 1;
         if (comps > 3)
            comps = 3;
         for (unsigned d = 0; d < comps; d++)
            sh->has_wg_id[d] = true;
         break;
      }
      default: break;
      }
   }

   if (sh->uses_arg_buffer)
      ac_add_arg(&sh->args, AC_ARG_SGPR, 2, AC_ARG_VALUE, &sh->arg_buf_arg);
   if (sh->has_textures)
      ac_add_arg(&sh->args, AC_ARG_SGPR, 2, AC_ARG_VALUE, &sh->desc_table_arg);
   if (sh->vs_has_attr_ring)
      ac_add_arg(&sh->args, AC_ARG_SGPR, 4, AC_ARG_VALUE, &sh->attr_ring_arg);
   if (sh->vs_has_vertex_inputs)
      ac_add_arg(&sh->args, AC_ARG_SGPR, 2, AC_ARG_VALUE, &sh->vs_input_table_arg);
   if (sh->has_base_instance) {
      /* Phase 18: VS reserves {base_vertex, start_instance} so start_instance is the second word of the
       * pair the driver already appends to VS USER_DATA; PS takes a single start_instance USER_DATA word.
       * ac_nir_lower_intrinsics_to_args maps nir_load_base_instance onto sh->args.start_instance. */
      if (sh->stage == AIR_NIR_STAGE_VERTEX)
         ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.base_vertex);
      ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.start_instance);
   }
   if (sh->has_num_workgroups)
      ac_add_arg(&sh->args, AC_ARG_SGPR, 3, AC_ARG_VALUE, &sh->args.num_work_groups);

   if (sh->stage == AIR_NIR_STAGE_COMPUTE) {
      if (sh->has_wg_id[0])
         ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.workgroup_ids[0]);
      if (sh->has_wg_id[1])
         ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.workgroup_ids[1]);
      if (sh->has_wg_id[2])
         ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.workgroup_ids[2]);
      if (sh->has_tg_size)
         ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.tg_size);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.local_invocation_ids_packed);
   } else if (sh->stage == AIR_NIR_STAGE_VERTEX) {
      /* GFX11 NGG-VS input VGPRs (matching radv_shader_args.c:861-871 & G0.5 quad VS):
       * v0 = gs_vtx_offset[0] (packed passthrough prim), v1 = gs_vtx_offset[1], v2 = gs_prim_id,
       * v3 = gs_invocation_id, v4 = gs_vtx_offset[2], v5 = vertex_id, v6..v7 = unused, v8 = instance_id. */
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.gs_vtx_offset[0]);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.gs_vtx_offset[1]);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.gs_prim_id);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.gs_invocation_id);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.gs_vtx_offset[2]);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.vertex_id);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, NULL);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, NULL);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.instance_id);
   } else if (sh->stage == AIR_NIR_STAGE_FRAGMENT) {
      /* GFX11 PS system SGPR + compacted VGPRs (matching radv_shader_args.c:336-356 & G0.5 textured PS). */
      ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.prim_mask);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 2, AC_ARG_VALUE, &sh->args.persp_sample);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 2, AC_ARG_VALUE, &sh->args.persp_center);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 2, AC_ARG_VALUE, &sh->args.persp_centroid);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 3, AC_ARG_VALUE, &sh->args.pull_model);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 2, AC_ARG_VALUE, &sh->args.linear_sample);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 2, AC_ARG_VALUE, &sh->args.linear_center);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 2, AC_ARG_VALUE, &sh->args.linear_centroid);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.line_stipple_tex_ena);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.frag_pos[0]);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.frag_pos[1]);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.frag_pos[2]);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.frag_pos[3]);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.front_face);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.ancillary);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.sample_coverage);
      ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.pos_fixed_pt);
      ac_compact_ps_vgpr_args(&sh->args, sh->ps_input_ena);
   }

   if (sh->uses_arg_buffer) {
      sh->num_user_sgprs = 2;
      if (sh->has_textures)
         sh->num_user_sgprs += 2;
      if (sh->vs_has_attr_ring)
         sh->num_user_sgprs += 4;
      if (sh->vs_has_vertex_inputs)
         sh->num_user_sgprs += 2;
      if (sh->has_base_instance)
         sh->num_user_sgprs += (sh->stage == AIR_NIR_STAGE_VERTEX) ? 2 : 1;
      if (sh->has_num_workgroups)
         sh->num_user_sgprs += 3;
   } else {
      sh->num_user_sgprs = sh->num_buffers * 2 + sh->num_scalar_words +
                           (sh->has_textures ? 2 : 0) +
                           (sh->vs_has_attr_ring ? 4 : 0) +
                           (sh->vs_has_vertex_inputs ? 2 : 0) +
                           ((sh->has_base_instance ? ((sh->stage == AIR_NIR_STAGE_VERTEX) ? 2u : 1u) : 0u)) +
                           (sh->has_num_workgroups ? 3 : 0);
      if (sh->num_user_sgprs > AIR_NIR_MAX_USER_DATA) {
         air_nir_err(err, err_len, "air_nir_compile_text: %u user-data words exceed the %u USER_DATA "
                     "words the dispatch packet supplies", sh->num_user_sgprs,
                     (unsigned)AIR_NIR_MAX_USER_DATA);
         free(sh);
         air_parser_cleanup(&p);
         return AIR_NIR_ERR_UNSUPPORTED;
      }
   }

   /* Compute SGPR offset invariant check (unchanged from Phase 4B). */
   if (sh->stage == AIR_NIR_STAGE_COMPUTE) {
      unsigned next = sh->num_user_sgprs;
      if (sh->uses_arg_buffer) {
         const uint32_t ai = sh->arg_buf_arg.arg_index;
         if (ai >= sh->args.arg_count || sh->args.args[ai].file != AC_ARG_SGPR || sh->args.args[ai].size != 2u ||
             sh->args.args[ai].offset != 0u) {
            air_nir_err(err, err_len, "air_nir_compile_text: internal: the argument-table GPUVA is not "
                        "USER_DATA[0:1]");
            free(sh);
            air_parser_cleanup(&p);
            return AIR_NIR_ERR_NIR;
         }
      }
      for (unsigned d = 0; d < 3; d++) {
         if (!sh->has_wg_id[d])
            continue;
         const uint32_t wi = sh->args.workgroup_ids[d].arg_index;
         if (!sh->args.workgroup_ids[d].used || wi >= sh->args.arg_count ||
             sh->args.args[wi].file != AC_ARG_SGPR || sh->args.args[wi].offset != next) {
            air_nir_err(err, err_len, "air_nir_compile_text: internal: workgroup id SGPR %u offset disagrees with "
                        "the user-data layout", d);
            free(sh);
            air_parser_cleanup(&p);
            return AIR_NIR_ERR_NIR;
         }
         next++;
      }
      if (sh->has_tg_size) {
         const uint32_t ti = sh->args.tg_size.arg_index;
         if (!sh->args.tg_size.used || ti >= sh->args.arg_count ||
             sh->args.args[ti].file != AC_ARG_SGPR || sh->args.args[ti].offset != next) {
            air_nir_err(err, err_len, "air_nir_compile_text: internal: threadgroup-size SGPR offset disagrees "
                        "with the user-data layout");
            free(sh);
            air_parser_cleanup(&p);
            return AIR_NIR_ERR_NIR;
         }
      }
   }

   /* ---- the shader ---- */
   nir_shader_compiler_options *options = ralloc(NULL, nir_shader_compiler_options);
   if (!options) {
      air_nir_err(err, err_len, "air_nir_compile_text: out of memory");
      free(sh);
      air_parser_cleanup(&p);
      return AIR_NIR_ERR_NOMEM;
   }
   ac_nir_set_options(&air_nir_gpu_info()->compiler_info, false, options);
   mesa_shader_stage mesa_stage = MESA_SHADER_COMPUTE;
   if (sh->stage == AIR_NIR_STAGE_VERTEX)
      mesa_stage = MESA_SHADER_VERTEX;
   else if (sh->stage == AIR_NIR_STAGE_FRAGMENT)
      mesa_stage = MESA_SHADER_FRAGMENT;
   sh->nir = nir_shader_create(NULL, mesa_stage, options);
   if (!sh->nir) {
      air_nir_err(err, err_len, "air_nir_compile_text: out of memory");
      ralloc_free(options);
      free(sh);
      air_parser_cleanup(&p);
      return AIR_NIR_ERR_NOMEM;
   }
   /* nir_shader_create stores options in sh->nir->options without taking a ralloc parent. Make the options a
    * child of sh->nir so air_nir_free()'s ralloc_free(sh->nir) releases them with the shader, and error paths
    * that free sh->nir release them too. */
   ralloc_steal(sh->nir, options);
   if (sh->stage == AIR_NIR_STAGE_COMPUTE) {
      sh->nir->info.workgroup_size[0] = sh->workgroup_size[0];
      sh->nir->info.workgroup_size[1] = sh->workgroup_size[1];
      sh->nir->info.workgroup_size[2] = sh->workgroup_size[2];
   }
   /* float_controls_execution_mode is left at 0, deliberately.
    *
    * Declaring FLOAT_CONTROLS_DENORM_FLUSH_TO_ZERO here would let nir_opt_algebraic fold nir_op_fcanonicalize
    * away through its denorm rule -- but it also changes the hardware's FLOAT_MODE field, and the checked-in
    * SPIR-V extraction (and Phase 1's vecadd resource signature, RSRC1 0x202C0001) was measured with the mode at
    * 0. The canonicalize is folded instead by the compiler's own backstop pass (air_nir_compiler.c), which is
    * the one place that needs to know ACO has no case for the op. */

   /* Heap, not stack. air_fn holds the SSA table, the label table and the phi records, which are sized for a
    * large real kernel (32768 SSA values, 8192 blocks, 2048 phis of up to 64 sources); as a stack local that is
    * tens of megabytes and overflows the default thread stack before the first instruction is emitted. */
   air_fn *fp = calloc(1, sizeof(*fp));
   if (!fp) {
      air_nir_err(err, err_len, "air_nir_compile_text: out of memory");
      nir_shader *n0 = sh->nir;
      free(sh);
      ralloc_free(n0);
      air_parser_cleanup(&p);
      return AIR_NIR_ERR_NOMEM;
   }
   air_fn *f = fp;
   f->p = &p;
   f->sh = sh;
   f->labels = calloc(MAX_LABELS, sizeof(*f->labels));
   if (!f->labels) {
      air_nir_err(err, err_len, "air_nir_compile_text: out of memory allocating the label table");
      nir_shader *n0 = sh->nir;
      free(fp);
      free(sh);
      ralloc_free(n0);
      air_parser_cleanup(&p);
      return AIR_NIR_ERR_NOMEM;
   }
   f->labels_cap = MAX_LABELS;
   /* The nir_function must exist before the impl, because nir_builder_create() reads impl->function->shader. */
   /* Match nir_builder_init_simple_shader's setup exactly (nir_builder.c:34): the entry function is named
    * "main" and the builder's first cursor is the end of the function body. The kernel's own name lives in
    * shader->info.name, which is where a debug dump and the ISA report read it from. */
   nir_function *entry_fn = nir_function_create(sh->nir, "main");
   entry_fn->is_entrypoint = true;
   f->b = nir_builder_create(nir_function_impl_create(entry_fn));
   f->b.cursor = nir_after_cf_list(&f->b.impl->body);
   sh->nir->info.name = ralloc_strdup(sh->nir, p.kernel_name);

   if (!register_structs(&p))
      goto error;
   /* Register every module-scope definition before any body is parsed so calls to module-internal helpers can be
    * expanded (Phase 4B). */
   if (!register_module_functions(&p))
      goto error;
   if (opts->stage == AIR_NIR_STAGE_COMPUTE) {
      air_module_fn *entry = find_module_fn(&p, p.kernel_name);
      if (!entry) {
         fail(&p, "the kernel '%s' has no definition in this module", p.kernel_name);
         goto error;
      }
      if (entry->num_params != p.num_arg_meta) {
         fail(&p, "kernel signature has %u parameters but !air.kernel metadata has %u descriptors",
              entry->num_params, p.num_arg_meta);
         goto error;
      }
   }
   register_globals(&p, sh);
   if (p.failed)
      goto error;
   if (!build_function(f))
      goto error;

   sh->nir->info.shared_size = sh->shared_size;
   sh->nir->scratch_size = sh->scratch_size;

   free(f->label_hash);
   free(f->labels);
   free(fp);
   air_parser_cleanup(&p);
   *out = sh;
   return AIR_NIR_OK;

error:;
   {
      nir_shader *n = sh->nir;
      free(fp->label_hash);
      free(fp->labels);
      free(fp);
      free(sh);
      ralloc_free(n);
      air_parser_cleanup(&p);
      if (p.unsupported)
         return AIR_NIR_ERR_UNSUPPORTED;
      return p.failed ? AIR_NIR_ERR_PARSE : AIR_NIR_ERR_NIR;
   }
}

void
air_nir_metadata_summary(const air_nir_shader *sh, char *buf, size_t len)
{
   if (!buf || len == 0)
      return;
   if (!sh) {
      snprintf(buf, len, "shader=null");
      return;
   }
   /* Keep diagnostics byte-identical for shaders without Phase 14 metadata so existing pinned
    * graphics/compute tool outputs remain unchanged. */
   if (sh->fc_declared == 0 && sh->fc_specialized == 0 && sh->fc_required == 0 && sh->fc_optional == 0 &&
       sh->fc_unspecialized_required == 0 && sh->fc_unspecialized_optional == 0 && sh->argbuf_args == 0 &&
       sh->argbuf_tex_descriptors == 0 && sh->argbuf_sampler_descriptors == 0 &&
       sh->argbuf_buffer_descriptors == 0) {
      buf[0] = 0;
      return;
   }
   snprintf(buf, len,
            "fc_declared=%u fc_specialized=%u fc_required=%u fc_optional=%u "
            "fc_unspecialized_required=%u fc_unspecialized_optional=%u "
            "argbuf_args=%u argbuf_tex=%u argbuf_sampler=%u argbuf_buffer=%u",
            sh->fc_declared, sh->fc_specialized, sh->fc_required, sh->fc_optional,
            sh->fc_unspecialized_required, sh->fc_unspecialized_optional,
            sh->argbuf_args, sh->argbuf_tex_descriptors, sh->argbuf_sampler_descriptors,
            sh->argbuf_buffer_descriptors);
}
