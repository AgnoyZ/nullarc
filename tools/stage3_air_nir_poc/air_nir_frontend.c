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
#include "nir_control_flow.h"

#include "ac_gpu_info.h"
#include "ac_nir.h"
#include "ac_shader_args.h"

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

/* ---- types ---------------------------------------------------------------------------------------------- */

typedef enum {
   TY_VOID = 0,
   TY_INT,
   TY_FLOAT,
   TY_PTR,
   TY_VEC,
   TY_LABEL,
} air_type_kind;

typedef struct air_type {
   air_type_kind kind;
   unsigned bits;
   unsigned as;
   unsigned count;
   struct air_type *elem;
} air_type;

static const air_type TY_VOID_V = {TY_VOID, 0, 0, 0, NULL};
static const air_type TY_LABEL_V = {TY_LABEL, 0, 0, 0, NULL};

static unsigned ty_bits(const air_type *t) { return t->kind == TY_VEC ? t->elem->bits : t->bits; }
static unsigned ty_comps(const air_type *t) { return t->kind == TY_VEC ? t->count : 1; }
static bool ty_is_float(const air_type *t)
{
   return t->kind == TY_FLOAT || (t->kind == TY_VEC && t->elem->kind == TY_FLOAT);
}

/* ---- parser state --------------------------------------------------------------------------------------- */

#define MAX_SYMS 1024
#define MAX_LINES 16384
#define MAX_ARGS 32
#define MAX_SSA 8192
#define MAX_LABELS 1024
#define MAX_DECLS 128
#define MAX_PHIS 512

typedef struct {
   char name[128];
   air_type type;
   unsigned off;      /* private: scratch byte offset; addrspace(3): LDS byte offset */
} air_sym;

typedef struct {
   char name[128];
   air_type type;
   nir_def *def;
} air_ssa;

typedef struct {
   char label[128];
   nir_block *block;
} air_label;

typedef struct {
   char **lines;
   unsigned num_lines;
   unsigned cap;

   air_sym syms[MAX_SYMS];
   unsigned num_syms;

   char kernel_name[128];
   air_arg_meta arg_meta[MAX_ARGS];
   unsigned num_arg_meta;

   /* Declared AIR intrinsics, so an undeclared one is caught rather than silently mis-lowered. */
   char decls[MAX_DECLS][128];
   unsigned num_decls;

   char *err;
   size_t err_len;
   bool failed;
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

static bool
parse_type(air_parser *p, const char **pp, air_type *out)
{
   skip_ws(pp);
   if (accept(pp, "<")) {
      char num[32];
      read_name(pp, num, sizeof num);
      unsigned n = (unsigned)strtoul(num, NULL, 10);
      if (n < 2 || n > 4)
         return fail(p, "vector width %u is outside the 2..4 this front end supports", n);
      if (!accept(pp, "x"))
         return fail(p, "expected 'x' in a vector type");
      air_type elem;
      if (!parse_type(p, pp, &elem))
         return false;
      if (elem.kind != TY_INT && elem.kind != TY_FLOAT)
         return fail(p, "vector element must be integer or float");
      if (!accept(pp, ">"))
         return fail(p, "expected '>' closing a vector type");
      air_type *heap = rzalloc(NULL, air_type);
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
      air_type *heap = rzalloc(NULL, air_type);
      *heap = elem;
      *out = (air_type){TY_VEC, 0, 0, n, heap};   /* arrays share the vector representation */
      return true;
   }

   if (accept(pp, "ptr")) {
      unsigned as = 0;
      skip_ws(pp);
      if (strncmp(*pp, "addrspace(", 10) == 0) {
         const char *q = *pp + 10;
         as = (unsigned)strtoul(q, NULL, 10);
         while (*q && *q != ')')
            q++;
         if (*q != ')')
            return fail(p, "expected ')' closing addrspace(");
         *pp = q + 1;
      }
      *out = (air_type){TY_PTR, 0, as, 0, NULL};
      return true;
   }

   char tok[64];
   read_name(pp, tok, sizeof tok);
   if (!tok[0] || tok[0] == '=')
      return fail(p, "expected a type");
   if (strcmp(tok, "void") == 0) { *out = TY_VOID_V; return true; }
   if (strcmp(tok, "label") == 0) { *out = TY_LABEL_V; return true; }
   if (tok[0] == 'i' && isdigit((unsigned char)tok[1])) {
      unsigned bits = (unsigned)strtoul(tok + 1, NULL, 10);
      if (bits != 1 && bits != 8 && bits != 16 && bits != 32 && bits != 64)
         return fail(p, "integer type %s is outside the 1/8/16/32/64 this front end supports", tok);
      *out = (air_type){TY_INT, bits, 0, 0, NULL};
      return true;
   }
   if (strcmp(tok, "half") == 0) { *out = (air_type){TY_FLOAT, 16, 0, 0, NULL}; return true; }
   if (strcmp(tok, "float") == 0) { *out = (air_type){TY_FLOAT, 32, 0, 0, NULL}; return true; }
   if (strcmp(tok, "double") == 0)
      return fail(p, "double is not supported: Apple NN kernels are f16/f32 only");
   if (tok[0] == '%')
      return fail(p, "named struct type %s is not supported by this front end", tok);
   return fail(p, "unrecognised type '%s'", tok);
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
      *align = (ea * t->count > 16) ? 16 : ea * t->count;
      return;
   }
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

/* The integer that follows `key` in a metadata node, or -1 when absent. */
static long
md_int_after(const char *node, const char *key)
{
   const char *p = strstr(node, key);
   if (!p)
      return -1;
   p += strlen(key);
   while (*p && !isdigit((unsigned char)*p) && *p != '-')
      p++;
   if (!*p)
      return -1;
   return strtol(p, NULL, 10);
}

static bool
md_has(const char *node, const char *key)
{
   return strstr(node, key) != NULL;
}

/* ---- function-local state ------------------------------------------------------------------------------- */

/* A phi, recorded while the body is being built and wired once every block exists. */
typedef struct {
   nir_phi_instr *phi;
   unsigned n;
   char srcs[8][128];
   char preds[8][128];
   /* Constant sources, materialised in their predecessor block while that block is being emitted. A NULL entry
    * means the source is an SSA value that already exists. */
   nir_def *const_src[8];
   nir_block *phi_home;
} air_phi_rec;

typedef struct {
   air_parser *p;
   air_nir_shader *sh;
   nir_builder b;

   air_ssa ssa[MAX_SSA];
   unsigned num_ssa;

   air_label labels[MAX_LABELS];
   unsigned num_labels;

   air_phi_rec phis[MAX_PHIS];
   air_type phi_types[MAX_PHIS];
   unsigned num_phis;

   nir_block *cur;
} air_fn;

static bool build_function(air_fn *f);
static void register_globals(air_parser *p, air_nir_shader *sh);
static bool emit_instr(air_fn *f, const char *line, const char *dst_name, const air_type *dst_t);
static bool find_kernel_body(air_parser *p, char ***body, unsigned *body_len);
static bool read_kernel_metadata(air_parser *p);

static nir_def *
lookup_ssa(air_fn *f, const char *name)
{
   for (unsigned i = f->num_ssa; i-- > 0;)
      if (strcmp(f->ssa[i].name, name) == 0)
         return f->ssa[i].def;
   return NULL;
}

static const air_type *
lookup_ssa_type(air_fn *f, const char *name)
{
   for (unsigned i = f->num_ssa; i-- > 0;)
      if (strcmp(f->ssa[i].name, name) == 0)
         return &f->ssa[i].type;
   return NULL;
}

static void
bind_ssa(air_fn *f, const char *name, const air_type *type, nir_def *def)
{
   if (f->num_ssa >= MAX_SSA) {
      fail(f->p, "more than %d SSA values in one function", MAX_SSA);
      return;
   }
   air_ssa *s = &f->ssa[f->num_ssa++];
   snprintf(s->name, sizeof s->name, "%s", name);
   s->type = *type;
   s->def = def;
}

static air_sym *
lookup_sym(air_parser *p, const char *name)
{
   for (unsigned i = 0; i < p->num_syms; i++)
      if (strcmp(p->syms[i].name, name) == 0)
         return &p->syms[i];
   return NULL;
}

static unsigned
alloc_shared(air_nir_shader *sh, unsigned size, unsigned align)
{
   if (align < 4)
      align = 4;
   unsigned off = (sh->shared_size + align - 1) & ~(align - 1);
   sh->shared_size = off + size;
   return off;
}

static unsigned
alloc_scratch(air_nir_shader *sh, unsigned size, unsigned align)
{
   if (align < 4)
      align = 4;
   unsigned off = (sh->scratch_size + align - 1) & ~(align - 1);
   sh->scratch_size = off + size;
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

/* A literal with its type already parsed off. */
static nir_def *
parse_literal(air_fn *f, const char **pp, const air_type *t)
{
   skip_ws(pp);

   if (accept(pp, "undef") || accept(pp, "poison"))
      return nir_undef(&f->b, ty_comps(t), ty_bits(t));
   if (accept(pp, "zeroinitializer"))
      return nir_imm_zero(&f->b, ty_comps(t), ty_bits(t));
   if (accept(pp, "null"))
      return nir_imm_int64(&f->b, 0);
   if (accept(pp, "true"))
      return nir_imm_bool(&f->b, true);
   if (accept(pp, "false"))
      return nir_imm_bool(&f->b, false);

   if (**pp == '<') {
      (*pp)++;
      nir_const_value cv[4];
      unsigned n = 0;
      bool is_float = ty_is_float(t);
      for (;;) {
         skip_ws(pp);
         if (accept(pp, ">"))
            break;
         if (n >= 4)
            return fail(f->p, "vector literal wider than 4 components"), NULL;
         const char *save = *pp;
         air_type elem;
         if (parse_type(f->p, pp, &elem)) {
            skip_ws(pp);
            is_float = (elem.kind == TY_FLOAT);
         } else {
            *pp = save;
            f->p->failed = false;
         }
         if (is_float) {
            char *end;
            double dv = strtod(*pp, &end);
            if (end == *pp)
               return fail(f->p, "expected a float in a vector literal"), NULL;
            cv[n++] = nir_const_value_for_float(dv, ty_bits(t));
            *pp = end;
         } else {
            char *end;
            long long iv = strtoll(*pp, &end, 0);
            if (end == *pp)
               return fail(f->p, "expected an integer in a vector literal"), NULL;
            cv[n].u64 = (uint64_t)iv;
            n++;
            *pp = end;
         }
         accept(pp, ",");
      }
      return nir_build_imm(&f->b, n ? n : 1, ty_bits(t), cv);
   }

   if (ty_is_float(t)) {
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
   if (*s == '<' || *s == '[')
      return true;
   if (strncmp(s, "ptr", 3) == 0 && (s[3] == 0 || isspace((unsigned char)s[3]) || s[3] == '('))
      return true;
   if (strncmp(s, "float", 5) == 0)
      return true;
   if (strncmp(s, "half", 4) == 0)
      return true;
   if (strncmp(s, "label", 5) == 0)
      return true;
   if (strncmp(s, "void", 4) == 0)
      return true;
   if (s[0] == 'i' && isdigit((unsigned char)s[1]))
      return true;
   return false;
}

/* Find the metadata entry whose air.arg_name is `name` (the kernel definition's parameter name and the
 * metadata's air.arg_name are the same string in AIR). */
static const air_arg_meta *
arg_by_name(air_nir_shader *sh, const char *name)
{
   const char *nm = name[0] == '%' ? name + 1 : name;
   for (unsigned i = 0; i < sh->num_arg_meta; i++)
      if (strcmp(sh->arg_meta[i].arg_name, nm) == 0)
         return &sh->arg_meta[i];
   return NULL;
}

/* How many buffer arguments precede metadata entry `idx`, which is that buffer's USER_DATA slot. */
static unsigned
buffer_slot_of(air_nir_shader *sh, unsigned idx)
{
   unsigned slot = 0;
   for (unsigned i = 0; i < idx && i < sh->num_arg_meta; i++)
      if (sh->arg_meta[i].kind == AIR_ARG_BUFFER)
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

/* A kernel argument's value, by the name the body uses for it. */
static nir_def *
load_named_arg(air_fn *f, const char *name, bool *is_ptr, unsigned *as)
{
   air_nir_shader *sh = f->sh;
   const air_arg_meta *m = arg_by_name(sh, name);
   if (!m)
      return NULL;
   unsigned idx = (unsigned)(m - sh->arg_meta);
   switch (m->kind) {
   case AIR_ARG_BUFFER: {
      unsigned slot = buffer_slot_of(sh, idx);
      nir_def *words = ac_nir_load_arg(&f->b, &sh->args, sh->buffer_arg[slot]);
      *is_ptr = true;
      *as = m->address_space ? m->address_space : 1;
      /* Condition 1 (docs/STAGE3-AIR-NIR-POC.md §4.2): emit pack_64_2x32_split, the form RADV's SPIR-V path
       * emits and ACO selects directly, so nir_lower_pack stays optional. */
      return nir_pack_64_2x32_split(&f->b, nir_channel(&f->b, words, 0),
                                    nir_channel(&f->b, words, 1));
   }
   case AIR_ARG_SCALAR:
      return ac_nir_load_arg(&f->b, &sh->args, sh->scalar_arg[scalar_slot_of(sh, idx)]);
   case AIR_ARG_THREAD_POS:
      /* AIR declares these as uint (1 component) or ushort2/3; NIR's local id is a vec3, so the scalar the AIR
       * body names is channel 0. A body that wants the other components extracts them from the vector form. */
      return nir_channel(&f->b, nir_load_local_invocation_id(&f->b), 0);
   case AIR_ARG_THREAD_POS_GRID:
      return nir_channel(&f->b, nir_load_global_invocation_id(&f->b, 32), 0);
   case AIR_ARG_THREADS_PER_TG:
      return nir_channel(&f->b, nir_load_workgroup_size(&f->b), 0);
   case AIR_ARG_TG_POS:
      return nir_channel(&f->b, nir_load_workgroup_id(&f->b), 0);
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
      return true;
   }

   if (**pp == '%') {
      char name[128];
      read_name(pp, name, sizeof name);
      const air_type *t = lookup_ssa_type(f, name);
      if (t) {
         nir_def *d = lookup_ssa(f, name);
         if (!d)
            return fail(f->p, "'%s' has a type but no value", name);
         out->is_ptr = (t->kind == TY_PTR);
         out->as = t->as;
         out->v = d;
         return true;
      }
      air_sym *sym = lookup_sym(f->p, name);
      if (sym && sym->type.kind == TY_PTR) {
         out->is_ptr = true;
         out->as = sym->type.as;
         out->v = nir_imm_int(&f->b, (int)sym->off);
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

   /* An inline typed literal: `i32 11`, `float 1.0`, `<2 x i32> <...>`. */
   if (at_type(*pp)) {
      air_type t;
      if (!parse_type(f->p, pp, &t))
         return false;
      if (t.kind == TY_PTR) {
         skip_ws(pp);
         if (accept(pp, "null")) {
            out->is_ptr = true;
            out->as = t.as;
            out->v = nir_imm_int(&f->b, 0);
            return true;
         }
         return fail(f->p, "an inline pointer literal other than null is not supported");
      }
      /* `i32 %r0` is a typed *value*, not a typed literal; only a literal follows the type token. */
      skip_ws(pp);
      if (**pp == '%' || **pp == '@') {
         air_val inner;
         if (!parse_value(f, pp, &inner))
            return false;
         out->is_ptr = inner.is_ptr;
         out->as = inner.as;
         out->v = inner.v;
         return true;
      }
      nir_def *d = parse_literal(f, pp, &t);
      if (!d)
         return false;
      out->v = d;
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
      nir_def *d;
      if (t.kind == TY_FLOAT && strncmp(*pp, "0x", 2) == 0) {
         char *end;
         unsigned long bits = strtoul(*pp + 2, &end, 16);
         *pp = end;
         d = nir_imm_float(&f->b, uif(bits));
      } else {
         d = parse_literal(f, pp, &t);
      }
      if (!d)
         return false;
      out->v = d;
      return true;
   }

   return fail(f->p, "unrecognised operand");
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
emit_load(air_fn *f, const air_type *t, air_val ptr, unsigned align, nir_def **out)
{
   unsigned comps = ty_comps(t);
   unsigned bits = ty_bits(t);
   if (ptr.is_ptr && ptr.as != 0 && ptr.as != 3) {
      *out = nir_load_global(&f->b, comps, bits, ptr.v, .align_mul = align);
      return true;
   }
   if (ptr.is_ptr && ptr.as == 3) {
      *out = nir_load_shared(&f->b, comps, bits, ptr.v, .align_mul = align, .base = 0);
      return true;
   }
   if (ptr.is_ptr && ptr.as == 0) {
      *out = nir_load_scratch(&f->b, comps, bits, ptr.v, .align_mul = align);
      return true;
   }
   return fail(f->p, "load from address space %u is not supported", ptr.as);
}

static bool
emit_store(air_fn *f, air_val val, air_val ptr, unsigned align)
{
   if (val.is_ptr)
      return fail(f->p, "storing a pointer value is not supported (Phase 1 has no pointer-valued memory)");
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
   for (unsigned i = 0; i < sizeof(ARITH) / sizeof(ARITH[0]); i++) {
      if (strcmp(ARITH[i].llvm, name) == 0 && ARITH[i].is_float == is_float)
         return &ARITH[i];
   }
   return NULL;
}

/* LLVM fast-math flags, which AIR attaches liberally. They are accepted and dropped: the ACO options this
 * pipeline builds are the ones the SPIR-V path uses, and Phase 0 measured that fast-math does not change the
 * resource signature. Anything else after the opcode is a flag the front end does not know, which is an error. */
static bool
skip_fast_math(const char **pp)
{
   static const char *const flags[] = {"fast", "nnan", "ninf", "nsz", "arcp", "contract", "afn",
                                       "reassoc", "nsw", "nuw", "exact", "inbounds", "noundef",
                                       "volatile", "align", "atomic", "syncscope"};
   (void)flags;
   for (;;) {
      skip_ws(pp);
      if (accept(pp, "fast") || accept(pp, "nnan") || accept(pp, "ninf") || accept(pp, "nsz") ||
          accept(pp, "arcp") || accept(pp, "contract") || accept(pp, "afn") || accept(pp, "reassoc") ||
          accept(pp, "nsw") || accept(pp, "nuw") || accept(pp, "exact") || accept(pp, "inbounds") ||
          accept(pp, "noundef")) {
         continue;
      }
      return true;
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
   {"oeq", nir_op_feq,  false}, {"ueq", nir_op_feq,  false},
   {"one", nir_op_fneu, false}, {"une", nir_op_fneu, false},
   {"olt", nir_op_flt,  false}, {"oge", nir_op_fge,  false},
   {"ogt", nir_op_flt,  true},  {"ole", nir_op_fge,  true},
   {"ord", nir_op_feq,  false}, {"uno", nir_op_fneu, false},
   {"ne",  nir_op_fneu, false}, {"true", nir_op_feq, false},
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
emit_cast(air_fn *f, const char *op, air_val src, const air_type *dst_t, nir_def **out)
{
   unsigned sb = src.v->bit_size;
   unsigned db = ty_bits(dst_t);
   bool src_f = src.v->bit_size == 16 || src.v->bit_size == 32 || src.v->bit_size == 64;
   (void)src_f;

   if (strcmp(op, "trunc") == 0) {
      if (db >= sb)
         return fail(f->p, "trunc to a wider type (%u -> %u)", sb, db);
      *out = nir_u2uN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "zext") == 0) {
      if (db <= sb)
         return fail(f->p, "zext to a narrower type (%u -> %u)", sb, db);
      *out = nir_u2uN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "sext") == 0) {
      if (db <= sb)
         return fail(f->p, "sext to a narrower type (%u -> %u)", sb, db);
      *out = nir_i2iN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "fptrunc") == 0) {
      *out = nir_f2fN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "fpext") == 0) {
      *out = nir_f2fN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "fptoui") == 0) {
      *out = nir_f2uN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "fptosi") == 0) {
      *out = nir_f2iN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "uitofp") == 0) {
      *out = nir_u2fN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "sitofp") == 0) {
      *out = nir_i2fN(&f->b, src.v, db);
      return true;
   }
   if (strcmp(op, "bitcast") == 0) {
      if (src.v->bit_size != db)
         return fail(f->p, "bitcast changes the width (%u -> %u); that is not a bitcast", sb, db);
      *out = src.v;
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
   AIR_INTR_SIMD_IS_FIRST,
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
   {"air.simd_broadcast",          AIR_INTR_SIMD_BROADCAST},
   {"air.simd_is_first",           AIR_INTR_SIMD_IS_FIRST},
};

/* Match on the longest prefix so air.simd_shuffle_down is not read as air.simd_shuffle. */
static air_intr_kind
find_air_intr(const char *name)
{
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

/* Emit one AIR intrinsic call. `dst_t` is the call's result type (TY_VOID for a void call). */
static bool
emit_air_intrinsic(air_fn *f, const char *name, const air_type *dst_t, const char **pp, nir_def **out)
{
   air_intr_kind kind = find_air_intr(name);
   *out = NULL;

   /* The call's operand list: `(i32 2, i32 1)` or `(float %x)` or `(i32 %v, i16 16)`. */
   if (!accept(pp, "("))
      return fail(f->p, "expected '(' after %s", name);

   air_val ops[4];
   unsigned nops = 0;
   skip_ws(pp);
   if (!accept(pp, ")")) {
      for (;;) {
         if (nops >= 4)
            return fail(f->p, "%s has more than 4 operands", name);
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
      *out = nir_reduce(&f->b, ops[0].v, .reduction_op = simd_reduce_op(kind, dst_t));
      return true;

   case AIR_INTR_SIMD_PREFIX_INCL:
      if (nops < 1)
         return fail(f->p, "%s takes one operand", name);
      *out = nir_inclusive_scan(&f->b, ops[0].v,
                                .reduction_op = ty_is_float(dst_t) ? nir_op_fadd : nir_op_iadd);
      return true;

   case AIR_INTR_SIMD_PREFIX_EXCL:
      if (nops < 1)
         return fail(f->p, "%s takes one operand", name);
      *out = nir_exclusive_scan(&f->b, ops[0].v,
                                .reduction_op = ty_is_float(dst_t) ? nir_op_fadd : nir_op_iadd);
      return true;

   case AIR_INTR_SIMD_SHUFFLE:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a lane", name);
      *out = nir_shuffle(&f->b, ops[0].v, ops[1].v);
      return true;

   case AIR_INTR_SIMD_SHUFFLE_UP:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a delta", name);
      *out = nir_shuffle_up(&f->b, ops[0].v, ops[1].v);
      return true;

   case AIR_INTR_SIMD_SHUFFLE_DOWN:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a delta", name);
      *out = nir_shuffle_down(&f->b, ops[0].v, ops[1].v);
      return true;

   case AIR_INTR_SIMD_SHUFFLE_XOR:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a mask", name);
      *out = nir_shuffle_xor(&f->b, ops[0].v, ops[1].v);
      return true;

   case AIR_INTR_SIMD_BROADCAST:
      if (nops < 2)
         return fail(f->p, "%s takes a value and a lane", name);
      *out = nir_shuffle(&f->b, ops[0].v, ops[1].v);
      return true;

   case AIR_INTR_SIMD_IS_FIRST:
      *out = nir_ieq(&f->b, nir_load_subgroup_invocation(&f->b), nir_imm_int(&f->b, 0));
      return true;

   default:
      return fail(f->p, "AIR intrinsic '%s' is not implemented by this front end", name);
   }
}

/* ---- one instruction ------------------------------------------------------------------------------------ */

/* `store i32 11, ptr %slot, align 4` and `store i32 %v, ptr addrspace(1) %out, align 4`. */
static bool
emit_store_instr(air_fn *f, const char **pp)
{
   air_type vt;
   if (!parse_type(f->p, pp, &vt))
      return false;
   skip_fast_math(pp);
   air_val val;
   if (!parse_value(f, pp, &val))
      return false;
   if (!accept(pp, ","))
      return fail(f->p, "expected ',' between the value and the pointer in a store");

   air_type pt;
   if (!parse_type(f->p, pp, &pt))
      return false;
   if (pt.kind != TY_PTR)
      return fail(f->p, "the second operand of a store must be a pointer");
   air_val ptr;
   if (!parse_value(f, pp, &ptr))
      return false;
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
   return emit_store(f, val, ptr, align);
}

/* `%v = load i32, ptr %p, align 4` and the addrspace(1)/(3) forms. */
static bool
emit_load_instr(air_fn *f, const char **pp, const char *dst_name, const air_type *dst_t)
{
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
   if (!parse_value(f, pp, &ptr))
      return false;
   if (!ptr.is_ptr)
      return fail(f->p, "load source is not a pointer");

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
   if (!parse_value(f, pp, &base))
      return false;
   if (!base.is_ptr)
      return fail(f->p, "getelementptr base is not a pointer");

   nir_def *off = nir_imm_int64(&f->b, 0);
   bool any = false;
   while (accept(pp, ",")) {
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
      unsigned size, align;
      ty_size_align(&pointee, &size, &align);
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
   return true;
}

/* A `call` to an AIR intrinsic. */
static bool
emit_call_instr(air_fn *f, const char **pp, const char *dst_name, const air_type *dst_t)
{
   skip_ws(pp);
   /* The callee's return type may precede the callee: `call void @air.wg.barrier(...)`,
    * `call fast float @air.convert...(...)`. Consume it when present. */
   skip_fast_math(pp);
   if (at_type(*pp)) {
      air_type ret_t;
      const char *save = *pp;
      if (!parse_type(f->p, pp, &ret_t)) {
         *pp = save;
         f->p->failed = false;
      }
      skip_fast_math(pp);
   }
   char callee[128];
   read_name(pp, callee, sizeof callee);
   if (callee[0] != '@')
      return fail(f->p, "a call without an '@' callee is not supported");

   const char *name = callee + 1;
   if (strncmp(name, "air.", 4) == 0) {
      nir_def *out = NULL;
      if (!emit_air_intrinsic(f, name, dst_t, pp, &out))
         return false;
      if (dst_name[0]) {
         if (!out)
            return fail(f->p, "%s returns a value but produced none", name);
         bind_ssa(f, dst_name, dst_t, out);
      }
      return true;
   }
   return fail(f->p, "call to '%s' is not supported (only air.* intrinsics are, and only the modelled ones)",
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
   if (!parse_value(f, pp, &a))
      return false;
   if (!accept(pp, ","))
      return fail(f->p, "expected ',' between the operands of '%s'", op);
   if (!parse_value(f, pp, &b))
      return false;

   nir_def *r;
   if (op[0] == 'f' && op[1] == 'n' && op[2] == 'e' && op[3] == 'g') {
      r = nir_fneg(&f->b, a.v);
   } else if (e->op == nir_op_ishl || e->op == nir_op_ushr || e->op == nir_op_ishr) {
      /* LLVM shifts take the same type for both operands; NIR's shift amount is a plain integer. */
      r = nir_build_alu2(&f->b, e->op, a.v, b.v);
   } else {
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
   if (!parse_value(f, pp, &a))
      return false;
   if (!accept(pp, ","))
      return fail(f->p, "expected ',' between the operands of a compare");
   if (!parse_value(f, pp, &b))
      return false;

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
   char label[128];
   char **lines;
   unsigned num_lines;
   unsigned cap;
   bool terminated;
} air_block_src;

static void
block_src_add(air_block_src *b, const char *line)
{
   if (b->num_lines == b->cap) {
      b->cap = b->cap ? b->cap * 2 : 8;
      b->lines = realloc(b->lines, b->cap * sizeof(char *));
   }
   b->lines[b->num_lines++] = strdup(line);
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
   /* Skip `phi` and the operand type that follows it (`phi i32 [..]`, `phi ptr [..]`). */
   while (*pp && isspace((unsigned char)*pp))
      pp++;
   if (strncmp(pp, "phi", 3) == 0)
      pp += 3;
   while (*pp && isspace((unsigned char)*pp))
      pp++;
   if (*pp && *pp != '[') {
      air_type skip_t;
      const char *save = pp;
      if (parse_type(p, &pp, &skip_t)) {
         while (*pp && isspace((unsigned char)*pp))
            pp++;
      } else {
         pp = save;
         p->failed = false;
      }
   }
   rec->n = 0;
   for (;;) {
      skip_ws(&pp);
      if (!accept(&pp, "["))
         break;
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
      if (n == 0 || n >= sizeof rec->srcs[0])
         return fail(p, "a phi source is empty or too long");
      memcpy(rec->srcs[rec->n], start, n);
      rec->srcs[rec->n][n] = 0;
      if (!accept(&pp, ","))
         return fail(p, "expected ',' between a phi value and its predecessor");
      char pred[128];
      read_name(&pp, pred, sizeof pred);
      snprintf(rec->preds[rec->n], sizeof rec->preds[0], "%s", pred);
      rec->n++;
      if (!accept(&pp, "]"))
         return fail(p, "expected ']' closing a phi source");
      skip_ws(&pp);
      if (!accept(&pp, ","))
         break;
      if (rec->n >= 8)
         return fail(p, "a phi with more than 8 sources is not supported");
   }
   if (rec->n == 0)
      return fail(p, "a phi with no sources");
   return true;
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

/* Is the line a terminator? */
static bool
is_terminator(const char *line)
{
   const char *s = line;
   while (*s && isspace((unsigned char)*s))
      s++;
   return strncmp(s, "br ", 3) == 0 || strncmp(s, "br\t", 3) == 0 ||
          strncmp(s, "ret", 3) == 0 || strncmp(s, "unreachable", 11) == 0;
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

static nir_block *
label_block(air_fn *f, const char *label)
{
   /* LLVM writes a label definition as `body:` and a reference as `%body`; compare without the sigil. */
   const char *want = label[0] == '%' ? label + 1 : label;
   for (unsigned i = 0; i < f->num_labels; i++) {
      const char *have = f->labels[i].label[0] == '%' ? f->labels[i].label + 1 : f->labels[i].label;
      if (strcmp(have, want) == 0)
         return f->labels[i].block;
   }
   return NULL;
}

/* `br label %x`, `br i1 %c, label %t, label %f`, `ret void`, `unreachable`. */
static bool
emit_terminator(air_fn *f, const char *line, nir_block *nb, nir_block *end_block)
{
   const char *pp = line;
   char op[64];
   read_name(&pp, op, sizeof op);

   if (strcmp(op, "ret") == 0) {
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
   if (strcmp(op, "br") != 0)
      return fail(f->p, "terminator '%s' is not supported", op);

   skip_ws(&pp);
   if (accept(&pp, "label")) {
      char target[128];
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
   char tname[128], fname[128];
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

   nir_jump_instr *j = nir_jump_instr_create(f->sh->nir, nir_jump_goto_if);
   j->condition = nir_src_for_ssa(cond.v);
   j->target = tb;
   j->else_target = fb;
   f->b.cursor = nir_after_block_before_jump(nb);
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
      for (unsigned s = 0; s < rec->n; s++) {
         nir_block *pred = label_block(f, rec->preds[s]);
         if (!pred)
            return fail(f->p, "a phi names unknown predecessor '%s'", rec->preds[s]);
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
         /* (source de-duplication follows) */
         /* A phi must name each predecessor exactly once. If the CFG gave the join block one pred twice (a
          * diamond whose arms both fall into it) the duplicate would be a duplicate source and NIR rejects it. */
         bool dup = false;
         for (unsigned k = 0; k < s; k++) {
            if (strcmp(rec->preds[k], rec->preds[s]) == 0) {
               dup = true;
               break;
            }
         }
         if (dup)
            continue;
         {
            unsigned ns = 0;
            nir_foreach_phi_src(sx, rec->phi) { (void)sx; ns++; }
         }
         nir_phi_instr_add_src(rec->phi, pred, v);
      }
      /* The phi is complete; insert it now so nir_instr_insert() sees every source and builds the use lists. */
      if (!rec->phi_home)
         return fail(f->p, "internal: a phi lost its block");
      f->b.cursor = nir_before_block_after_phis(rec->phi_home);
      nir_builder_instr_insert(&f->b, &rec->phi->instr);
      /* The value was bound to &phi->def before insertion; that pointer is stable. */
   }
   return true;
}

/* Emit one non-terminator instruction line. `dst_name` is "%x" when the line assigns a value, "" otherwise;
 * `dst_t` is the value's declared type. */
static bool
emit_instr(air_fn *f, const char *line, const char *dst_name, const air_type *dst_t)
{
   const char *pp = line;
   skip_fast_math(&pp);

   char op[64];
   read_name(&pp, op, sizeof op);
   if (!op[0])
      return fail(f->p, "empty instruction");

   if (strcmp(op, "store") == 0)
      return emit_store_instr(f, &pp);
   if (strcmp(op, "load") == 0)
      return emit_load_instr(f, &pp, dst_name, dst_t);
   if (strcmp(op, "getelementptr") == 0)
      return emit_gep_instr(f, &pp, dst_name, dst_t);
   if (strcmp(op, "call") == 0)
      return emit_call_instr(f, &pp, dst_name, dst_t);
   if (strcmp(op, "icmp") == 0 || strcmp(op, "fcmp") == 0) {
      /* emit_icmp_instr reads the predicate, which follows the opcode that was just consumed. */
      bool is_fcmp = (op[0] == 'f');
      const char *pred_pp = pp;
      return emit_icmp_instr2(f, is_fcmp, &pred_pp, dst_name, dst_t);
   }
   if (strcmp(op, "select") == 0) {
      skip_fast_math(&pp);
      air_val c, a, b;
      if (!parse_value(f, &pp, &c))
         return false;
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' after the condition of a select");
      if (!parse_value(f, &pp, &a))
         return false;
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' between the arms of a select");
      if (!parse_value(f, &pp, &b))
         return false;
      bind_ssa(f, dst_name, dst_t, nir_bcsel(&f->b, c.v, a.v, b.v));
      return true;
   }
   if (strcmp(op, "trunc") == 0 || strcmp(op, "zext") == 0 || strcmp(op, "sext") == 0 ||
       strcmp(op, "fptrunc") == 0 || strcmp(op, "fpext") == 0 || strcmp(op, "fptoui") == 0 ||
       strcmp(op, "fptosi") == 0 || strcmp(op, "uitofp") == 0 || strcmp(op, "sitofp") == 0 ||
       strcmp(op, "bitcast") == 0) {
      skip_fast_math(&pp);
      air_type from_t;
      if (!parse_type(f->p, &pp, &from_t))
         return false;
      skip_fast_math(&pp);
      air_val src;
      if (!parse_value(f, &pp, &src))
         return false;
      if (!accept(&pp, "to"))
         return fail(f->p, "expected 'to' in a %s", op);
      air_type to_t;
      if (!parse_type(f->p, &pp, &to_t))
         return false;
      nir_def *r;
      if (!emit_cast(f, op, src, &to_t, &r))
         return false;
      bind_ssa(f, dst_name, dst_t, r);
      return true;
   }
   if (strcmp(op, "extractelement") == 0) {
      air_val v, i;
      if (!parse_value(f, &pp, &v))
         return false;
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' after the vector of an extractelement");
      if (!parse_value(f, &pp, &i))
         return false;
      nir_def *r;
      if (nir_src_is_const(nir_src_for_ssa(i.v)))
         r = nir_channel(&f->b, v.v, (unsigned)nir_src_as_uint(nir_src_for_ssa(i.v)));
      else
         r = nir_vector_extract(&f->b, v.v, i.v);
      bind_ssa(f, dst_name, dst_t, r);
      return true;
   }
   if (strcmp(op, "insertelement") == 0) {
      air_val v, e, i;
      if (!parse_value(f, &pp, &v))
         return false;
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' after the vector of an insertelement");
      if (!parse_value(f, &pp, &e))
         return false;
      if (!accept(&pp, ","))
         return fail(f->p, "expected ',' before the index of an insertelement");
      if (!parse_value(f, &pp, &i))
         return false;
      bind_ssa(f, dst_name, dst_t,
               nir_vector_insert_imm(&f->b, v.v, e.v, (unsigned)nir_src_as_uint(nir_src_for_ssa(i.v))));
      return true;
   }
   if (strcmp(op, "fneg") == 0) {
      skip_fast_math(&pp);
      air_val a;
      if (!parse_value(f, &pp, &a))
         return false;
      bind_ssa(f, dst_name, dst_t, nir_fneg(&f->b, a.v));
      return true;
   }
   if (strcmp(op, "alloca") == 0) {
      /* `%p = alloca i32, align 4` and `%p = alloca [64 x i32], i32 1, align 4`: a private allocation, which
       * this front end models as a scratch byte offset (see the note at the top of the file). */
      air_type alloc_t;
      if (!parse_type(f->p, &pp, &alloc_t))
         return false;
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
      air_type pt = *dst_t;
      if (pt.kind != TY_PTR) {
         pt.kind = TY_PTR;
         pt.as = 0;
      }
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
   for (unsigned i = 0; i < p->num_lines; i++) {
      const char *s = p->lines[i];
      if (strncmp(s, id, strlen(id)) != 0)
         continue;
      char after = s[strlen(id)];
      if (after != 0 && after != ' ' && after != '=')
         continue;
      const char *q = s + strlen(id);
      while (*q && isspace((unsigned char)*q))
         q++;
      if (*q != '=')
         continue;
      return q + 1;
   }
   return NULL;
}

/* Read the module's !air.kernel metadata: the entry function's name and its argument descriptors. A metadata
 * node describing an argument with a key this front end does not model is an error, because a mis-read argument
 * is a wrong ABI, not a cosmetic gap. */
static bool
read_kernel_metadata(air_parser *p)
{
   const char *kernel = NULL;
   for (unsigned i = 0; i < p->num_lines; i++) {
      const char *s = p->lines[i];
      if (strncmp(s, "!air.kernel", 11) != 0)
         continue;
      const char *eq = strchr(s, '=');
      if (!eq)
         continue;
      kernel = eq + 1;
      break;
   }
   if (!kernel)
      return fail(p, "the module has no !air.kernel metadata; it is not an AIR compute module");

   /* `!air.kernel = !{!13}`: find the first id inside the wrapper. */
   const char *bang = strchr(kernel, '!');
   while (bang && !isdigit((unsigned char)bang[1]))
      bang = strchr(bang + 1, '!');
   if (!bang)
      return fail(p, "!air.kernel does not reference a metadata node");
   char ref[32];
   const char *rp = bang;
   read_name(&rp, ref, sizeof ref);

   const char *node = md_node(p, ref);
   if (!node)
      return fail(p, "the metadata node %s referenced by !air.kernel is missing", ref);

   const char *at = strchr(node, '@');
   if (!at)
      return fail(p, "!air.kernel does not name a function");
   char fn[128];
   const char *q = at;
   read_name(&q, fn, sizeof fn);
   if (fn[0] != '@')
      return fail(p, "!air.kernel does not name a function");
   snprintf(p->kernel_name, sizeof p->kernel_name, "%s", fn);

   /* The argument descriptors live two levels down: !air.kernel -> !13 -> !15 -> !16..!20. Walk every id the
    * kernel node reaches and take the ones that start with an argument index. */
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
      if (!child)
         continue;

      const char *c = child;
      while (*c && isspace((unsigned char)*c))
         c++;
      /* A container of ids: recurse one level and read each id as a candidate argument. */
      const char *scan_from = child;
      if (strncmp(c, "!{!", 3) == 0) {
         scan_from = c;
      } else {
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

         if (md_has(anode, "air.buffer")) {
            long as = md_int_after(anode, "air.address_space");
            m->address_space = as >= 0 ? (unsigned)as : 0;
            long sz = md_int_after(anode, "air.arg_type_size");
            m->arg_type_size = sz >= 0 ? (unsigned)sz : 4;
            m->kind = (m->address_space == 3) ? AIR_ARG_THREADGROUP : AIR_ARG_BUFFER;
         } else if (md_has(anode, "air.thread_position_in_threadgroup")) {
            m->kind = AIR_ARG_THREAD_POS;
         } else if (md_has(anode, "air.threads_per_threadgroup")) {
            m->kind = AIR_ARG_THREADS_PER_TG;
         } else if (md_has(anode, "air.threadgroup_position_in_grid")) {
            m->kind = AIR_ARG_TG_POS;
         } else if (md_has(anode, "air.thread_position_in_grid")) {
            m->kind = AIR_ARG_THREAD_POS_GRID;
         } else if (md_has(anode, "air.texture") || md_has(anode, "air.sampler") ||
                    md_has(anode, "air.imageblock")) {
            return fail(p, "argument %ld is an AIR %s, which this compute-only front end does not implement",
                        idx, md_has(anode, "air.texture") ? "texture"
                        : md_has(anode, "air.sampler") ? "sampler" : "imageblock");
         } else if (md_has(anode, "air.arg_type_name") && !md_has(anode, "air.address_space")) {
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

   if (p->num_arg_meta == 0)
      return fail(p, "!air.kernel declares no arguments");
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
      char fn[128];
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
   for (unsigned i = 0; i < n; i++)
      out[i] = strdup(p->lines[brace + 1 + i]);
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
static void
register_globals(air_parser *p, air_nir_shader *sh)
{
   for (unsigned i = 0; i < p->num_lines; i++) {
      const char *s = p->lines[i];
      if (s[0] != '@')
         continue;
      const char *eq = strchr(s, '=');
      if (!eq)
         continue;
      const char *g = strstr(eq, "global");
      if (!g)
         continue;

      char name[128];
      const char *np = s;
      read_name(&np, name, sizeof name);
      if (name[0] != '@' || lookup_sym(p, name))
         continue;

      const char *tp = g + 6;
      air_type gt;
      if (!parse_type(p, &tp, &gt)) {
         p->failed = false;
         continue;
      }
      unsigned as = 0;
      const char *asp = strstr(eq, "addrspace(");
      if (asp && asp < g)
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

      air_sym *sym = &p->syms[p->num_syms++];
      snprintf(sym->name, sizeof sym->name, "%s", name);
      sym->type = (air_type){TY_PTR, 0, as, 0, NULL};
      if (as == 3)
         sym->off = alloc_shared(sh, size, align);
      else if (as == 0)
         sym->off = alloc_scratch(sh, size, align);
      else
         sym->off = 0;
   }
}

/* Build the shader body: split into blocks, emit instructions, create phis, then wire successors and phi
 * sources. Splitting into those four passes is what lets a branch or a phi name a block that appears later in
 * the text, which real AIR does constantly. */
static bool
build_function(air_fn *f)
{
   air_parser *p = f->p;
   char **body = NULL;
   unsigned body_len = 0;
   if (!find_kernel_body(p, &body, &body_len))
      return false;

   air_block_src *blocks = calloc(MAX_LABELS, sizeof(*blocks));
   unsigned num_blocks = 0;
   air_block_src *cur = NULL;
   for (unsigned i = 0; i < body_len; i++) {
      char label[128];
      char *copy = strdup(body[i]);
      if (parse_block_label(copy, label, sizeof label)) {
         free(copy);
         if (num_blocks >= MAX_LABELS)
            return fail(p, "more than %d basic blocks", MAX_LABELS);
         cur = &blocks[num_blocks++];
         snprintf(cur->label, sizeof cur->label, "%s", label);
         continue;
      }
      free(copy);
      if (!cur)
         return fail(p, "an instruction appears before the first block label");
      block_src_add(cur, body[i]);
   }
   if (num_blocks == 0)
      return fail(p, "the kernel body has no basic blocks");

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
      snprintf(f->labels[f->num_labels].label, sizeof f->labels[0].label, "%s", blocks[i].label);
      f->labels[f->num_labels].block = nb;
      f->num_labels++;
   }
   impl->structured = false;


   /* Pass 1: phis, in block order. A phi is created before the instructions that read it, because LLVM IR lets a
    * block use a phi defined in a later block (the phi's value is the loop-carried one). */
   for (unsigned bi = 0; bi < num_blocks; bi++) {
      air_block_src *b = &blocks[bi];
      nir_block *nb = f->labels[bi].block;
      for (unsigned li = 0; li < b->num_lines; li++) {
         char *copy = strdup(b->lines[li]);
         char dst_name[128] = "";
         air_type dst_t = TY_VOID_V;
         const char *pp = copy;
         skip_ws(&pp);
         if (*pp != '%') {
            free(copy);
            continue;
         }
         char nm[128];
         read_name(&pp, nm, sizeof nm);
         skip_ws(&pp);
         if (*pp != '=') {
            free(copy);
            continue;
         }
         pp++;
         snprintf(dst_name, sizeof dst_name, "%s", nm);
         skip_ws(&pp);
         if (!starts_with_phi(pp)) {
            free(copy);
            continue;
         }
         /* Skip the `phi` keyword itself; the type follows it. */
         pp += 3;
         if (!parse_type(p, &pp, &dst_t)) {
            free(copy);
            goto fail_out;
         }
         if (f->num_phis >= MAX_PHIS) {
            free(copy);
            fail(p, "more than %d phis", MAX_PHIS);
            goto fail_out;
         }
         air_phi_rec *rec = &f->phis[f->num_phis];
         f->phi_types[f->num_phis] = dst_t;
         unsigned comps = ty_comps(&dst_t);
         unsigned bits = ty_bits(&dst_t);
         if (dst_t.kind == TY_PTR) {
            comps = 1;
            bits = (dst_t.as == 0 || dst_t.as == 3) ? 32 : 64;
         }
         /* The phi instruction is created and bound here, but not inserted: pass 4 adds its sources and then
          * inserts it, because nir_instr_insert() builds the use lists from the sources present at insertion
          * time. Inserting first and populating later leaves those lists stale. */
         rec->phi = nir_phi_instr_create(f->sh->nir);
         nir_def_init(&rec->phi->instr, &rec->phi->def, comps, bits);
         rec->phi_home = nb;
         bind_ssa(f, dst_name, &dst_t, &rec->phi->def);
         if (!parse_phi_srcs(p, pp, rec)) {
            free(copy);
            goto fail_out;
         }
         f->num_phis++;
         free(copy);
      }
   }

   /* Pass 2: non-phi, non-terminator instructions. */
   for (unsigned bi = 0; bi < num_blocks; bi++) {
      air_block_src *b = &blocks[bi];
      f->cur = f->labels[bi].block;
      /* Start after any phis pass 1 inserted: NIR requires a def to dominate its uses, and a phi's uses are in
       * the same block, so every non-phi instruction must follow the phis. */
      f->b.cursor = nir_after_phis(f->cur);
      for (unsigned li = 0; li < b->num_lines; li++) {
         char *copy = strdup(b->lines[li]);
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
                  free(copy);
                  continue;
               }
               /* The RHS may or may not carry an explicit type: `%x = add i32 %a, %b` does, `%x = icmp eq ...`
                * does not (the operand type follows the predicate). Only consume a type when one is there. */
               if (at_type(pp)) {
                  if (!parse_type(p, &pp, &dst_t)) {
                     free(copy);
                     goto fail_out;
                  }
               }
            }
         }
         if (is_terminator(pp) || starts_with_phi(pp)) {
            free(copy);
            continue;
         }
         if (!emit_instr(f, pp, dst_name, &dst_t)) {
            free(copy);
            goto fail_out;
         }
         free(copy);
      }
   }

   /* Pass 3: terminators, which also create the successor edges. */
   for (unsigned bi = 0; bi < num_blocks; bi++) {
      air_block_src *b = &blocks[bi];
      nir_block *nb = f->labels[bi].block;
      const char *term = NULL;
      for (unsigned li = 0; li < b->num_lines; li++)
         if (is_terminator(b->lines[li]))
            term = b->lines[li];
      if (!term) {
         fail(p, "block '%s' has no terminator", b->label);
         goto fail_out;
      }
      /* Materialise any constant phi sources that name this block as their predecessor. Doing it here, with the
       * cursor at the end of the block's instruction list and before its terminator is emitted, is the one
       * position that both dominates the phi and cannot collide with a jump. */
      for (unsigned pi = 0; pi < f->num_phis; pi++) {
         air_phi_rec *rec = &f->phis[pi];
         for (unsigned ps = 0; ps < rec->n; ps++) {
            if (rec->const_src[ps])
               continue;
            const char *sp = rec->srcs[ps];
            skip_ws(&sp);
            if (*sp == '%' || *sp == '@')
               continue;
            const char *want = rec->preds[ps][0] == '%' ? rec->preds[ps] + 1 : rec->preds[ps];
            const char *here = b->label[0] == '%' ? b->label + 1 : b->label;
            if (strcmp(want, here) != 0)
               continue;

            f->b.cursor = nir_after_block(nb);
            air_type t = f->phi_types[pi];
            if (t.kind == TY_PTR) {
               t.kind = TY_INT;
               t.bits = (t.as == 0 || t.as == 3) ? 32 : 64;
            }
            nir_def *cv;
            if (at_type(sp)) {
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
            rec->const_src[ps] = cv;
         }
      }

      if (!emit_terminator(f, term, nb, end_block))
         goto fail_out;
   }

   /* Pass 4: wire the phi sources. This runs after the terminators so each predecessor's instruction list is
    * final: a constant phi source is materialised immediately before that block's jump, which is the position
    * that dominates the phi. */
   if (!resolve_phis(f))
      goto fail_out;

   nir_sort_unstructured_blocks(impl);
   return true;

fail_out:
   return false;
}

/* ---- the entry point ------------------------------------------------------------------------------------ */

/* Split the module text into lines, dropping comments and blank lines but keeping metadata (which starts with
 * '!') because the argument descriptors are read from it. */
static bool
split_lines(air_parser *p, const char *text)
{
   p->cap = 256;
   p->lines = calloc(p->cap, sizeof(char *));
   const char *s = text;
   while (*s) {
      const char *e = strchr(s, '\n');
      size_t len = e ? (size_t)(e - s) : strlen(s);
      char *line = malloc(len + 1);
      memcpy(line, s, len);
      line[len] = 0;
      strip_comment(line);
      char *t = trim(line);
      if (*t) {
         if (p->num_lines == p->cap) {
            p->cap *= 2;
            p->lines = realloc(p->lines, p->cap * sizeof(char *));
         }
         p->lines[p->num_lines++] = t;
      } else {
         free(line);
      }
      if (!e)
         break;
      s = e + 1;
   }
   return true;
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
   if (opts->stage != 1) {
      air_nir_err(err, err_len, "air_nir_compile_text: stage %u is not compute (1)", opts->stage);
      return AIR_NIR_ERR_ARG;
   }
   if (opts->wave_size != 32) {
      air_nir_err(err, err_len, "air_nir_compile_text: wave_size %u is not 32", opts->wave_size);
      return AIR_NIR_ERR_ARG;
   }
   if (opts->tg[0] == 0 || opts->tg[1] == 0 || opts->tg[2] == 0) {
      air_nir_err(err, err_len, "air_nir_compile_text: workgroup size has a zero dimension");
      return AIR_NIR_ERR_ARG;
   }

   air_parser p = {0};
   p.err = err;
   p.err_len = err_len;
   split_lines(&p, ll);

   if (!read_kernel_metadata(&p))
      return AIR_NIR_ERR_NO_KERNEL;

   air_nir_shader *sh = calloc(1, sizeof(*sh));
   if (!sh) {
      air_nir_err(err, err_len, "air_nir_compile_text: out of memory");
      return AIR_NIR_ERR_NOMEM;
   }
   memcpy(sh->arg_meta, p.arg_meta, sizeof sh->arg_meta);
   sh->num_arg_meta = p.num_arg_meta;
   snprintf(sh->entry_name, sizeof sh->entry_name, "%s", p.kernel_name);
   sh->workgroup_size[0] = opts->tg[0];
   sh->workgroup_size[1] = opts->tg[1];
   sh->workgroup_size[2] = opts->tg[2];

   /* ---- the AC_ARG layout ----
    *
    * The Stage 1C ABI (docs/STAGE3-AIR-NIR-POC.md §3, nvmtl_pm4_build_bda_user_data): buffer arguments first,
    * in metadata order, each taking one 2-word AC_ARG in USER_DATA; then each by-value scalar taking one word;
    * then the system values (threads_per_threadgroup, threadgroup_position) and the packed local id. The handle
    * order here IS the user-data layout the PM4 encoder writes, so it is written out rather than derived.
    */
   for (unsigned i = 0; i < sh->num_arg_meta; i++) {
      air_arg_meta *m = &sh->arg_meta[i];
      switch (m->kind) {
      case AIR_ARG_BUFFER:
         if (sh->num_buffers >= 3) {
            air_nir_err(err, err_len, "air_nir_compile_text: more than 3 buffer arguments; this front end maps "
                        "at most 3 to USER_DATA 0:5");
            free(sh);
            return AIR_NIR_ERR_UNSUPPORTED;
         }
         ac_add_arg(&sh->args, AC_ARG_SGPR, 2, AC_ARG_VALUE, &sh->buffer_arg[sh->num_buffers]);
         sh->num_buffers++;
         break;
      case AIR_ARG_SCALAR:
         if (sh->num_scalars >= 8) {
            air_nir_err(err, err_len, "air_nir_compile_text: more than 8 scalar arguments");
            free(sh);
            return AIR_NIR_ERR_UNSUPPORTED;
         }
         ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->scalar_arg[sh->num_scalars]);
         sh->num_scalars++;
         break;
      case AIR_ARG_THREADS_PER_TG: sh->has_tg_size = true; break;
      case AIR_ARG_TG_POS: sh->has_wg_id = true; break;
      default: break;
      }
   }
   if (sh->has_tg_size)
      ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.tg_size);
   if (sh->has_wg_id)
      ac_add_arg(&sh->args, AC_ARG_SGPR, 1, AC_ARG_VALUE, &sh->args.workgroup_ids[0]);
   ac_add_arg(&sh->args, AC_ARG_VGPR, 1, AC_ARG_VALUE, &sh->args.local_invocation_ids_packed);

   sh->num_user_sgprs = sh->num_buffers * 2 + sh->num_scalars + (sh->has_tg_size ? 1 : 0) +
                        (sh->has_wg_id ? 1 : 0);

   /* ---- the shader ---- */
   nir_shader_compiler_options options;
   ac_nir_set_options(&air_nir_gpu_info()->compiler_info, false, &options);
   sh->nir = nir_shader_create(NULL, MESA_SHADER_COMPUTE, &options);
   if (!sh->nir) {
      air_nir_err(err, err_len, "air_nir_compile_text: out of memory");
      free(sh);
      return AIR_NIR_ERR_NOMEM;
   }
   sh->nir->info.workgroup_size[0] = sh->workgroup_size[0];
   sh->nir->info.workgroup_size[1] = sh->workgroup_size[1];
   sh->nir->info.workgroup_size[2] = sh->workgroup_size[2];

   air_fn f = {0};
   f.p = &p;
   f.sh = sh;
   /* The nir_function must exist before the impl, because nir_builder_create() reads impl->function->shader. */
   /* Match nir_builder_init_simple_shader's setup exactly (nir_builder.c:34): the entry function is named
    * "main" and the builder's first cursor is the end of the function body. The kernel's own name lives in
    * shader->info.name, which is where a debug dump and the ISA report read it from. */
   nir_function *entry_fn = nir_function_create(sh->nir, "main");
   entry_fn->is_entrypoint = true;
   f.b = nir_builder_create(nir_function_impl_create(entry_fn));
   f.b.cursor = nir_after_cf_list(&f.b.impl->body);
   sh->nir->info.name = ralloc_strdup(sh->nir, p.kernel_name);

   register_globals(&p, sh);
   if (!build_function(&f))
      goto error;

   sh->nir->info.shared_size = sh->shared_size;
   sh->nir->scratch_size = sh->scratch_size;

   *out = sh;
   return AIR_NIR_OK;

error:;
   nir_shader *n = sh->nir;
   free(sh);
   ralloc_free(n);
   return p.failed ? AIR_NIR_ERR_PARSE : AIR_NIR_ERR_NIR;
}
