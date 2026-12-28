/*
 * Item 405 minimal standalone NIR probe (test-only).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Hand-written dual-vec4 AIR IR fixture probe based on the Item 327 Mesa
 * static-library build approach. It validates the strict test-side interface
 * gate, builds NIR through the existing AIR text front end, inspects the
 * pre-optimization and post-optimization NIR dataflow independently of the
 * front-end metadata, runs the Mesa NIR validator where the build provides a
 * real validator, and compiles through the existing ACO path.
 *
 * It never contains or opens a real corpus sample, never modifies production
 * source, gateway, build wiring or backend, and writes no files.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nir.h"
#include "air_nir_abi.h"
#include "air_nir_internal.h"

#define MAX_NODES 128
#define MAX_ELEMS 24
#define MAX_PARAMS 8
#define MAX_LEAVES 64

typedef enum {
   EL_OTHER = 0,
   EL_STR,
   EL_I32,
   EL_REF,
} el_kind;

typedef struct {
   el_kind kind;
   int ival;
   char str[160];
} elem_t;

typedef struct {
   unsigned id;
   int n;
   elem_t e[MAX_ELEMS];
} node_t;

typedef struct {
   char *ll;
   node_t nodes[MAX_NODES];
   int nnodes;
   int entry_ref;
   char fn_name[128];
   char ret_type[64];
   char param_name[MAX_PARAMS][64];
   char param_type[MAX_PARAMS][64];
   int nparams;
   int body_lines;
   char ret_line[256];
   int pos_unused;
} parsed_ir_t;

static int g_fail;
static char g_reason[256];

static void set_reason(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(g_reason, sizeof g_reason, fmt, ap);
   va_end(ap);
   g_fail = 1;
}

static char *read_file(const char *path)
{
   FILE *f = fopen(path, "rb");
   if (!f) return NULL;
   if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
   long n = ftell(f);
   if (n < 0) { fclose(f); return NULL; }
   if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
   char *b = (char *)calloc(1, (size_t)n + 1u);
   if (!b) { fclose(f); return NULL; }
   if (fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
   fclose(f);
   return b;
}

static void trim_range(const char **p, const char **end)
{
   while (*p < *end && (**p == ' ' || **p == '\t' || **p == '\r')) (*p)++;
   while (*end > *p && ((*end)[-1] == ' ' || (*end)[-1] == '\t' || (*end)[-1] == '\r')) (*end)--;
}

static int copy_range(char *dst, size_t cap, const char *p, const char *end)
{
   trim_range(&p, &end);
   size_t n = (size_t)(end - p);
   if (n >= cap) return 0;
   memcpy(dst, p, n);
   dst[n] = 0;
   return 1;
}

static node_t *node_by_id(parsed_ir_t *p, unsigned id)
{
   for (int i = 0; i < p->nnodes; i++)
      if (p->nodes[i].id == id) return &p->nodes[i];
   return NULL;
}

static int parse_node_line(parsed_ir_t *p, const char *line)
{
   if (line[0] != '!') return 0;
   const char *q = line + 1;
   char *endp = NULL;
   unsigned long id = strtoul(q, &endp, 10);
   if (!endp || endp == q) return 0;
   q = endp;
   while (*q == ' ' || *q == '\t') q++;
   if (*q != '=') return 0;
   q++;
   while (*q == ' ' || *q == '\t') q++;
   if (strncmp(q, "!{", 2u) != 0) return 0;
   q += 2;
   const char *close = strrchr(q, '}');
   if (!close) return 0;
   if (p->nnodes >= MAX_NODES) { set_reason("too_many_metadata_nodes"); return 1; }
   node_t *node = &p->nodes[p->nnodes];
   memset(node, 0, sizeof *node);
   node->id = (unsigned)id;
   const char *cur = q;
   while (cur < close) {
      const char *e = cur;
      int in_str = 0;
      int depth = 0;
      while (e < close) {
         char c = *e;
         if (c == '"') in_str = !in_str;
         else if (!in_str && (c == '<' || c == '{' || c == '[')) depth++;
         else if (!in_str && (c == '>' || c == '}' || c == ']')) depth--;
         else if (!in_str && depth == 0 && c == ',') break;
         e++;
      }
      if (node->n >= MAX_ELEMS) { set_reason("too_many_metadata_operands"); return 1; }
      const char *a = cur, *b = e;
      trim_range(&a, &b);
      elem_t *el = &node->e[node->n];
      memset(el, 0, sizeof *el);
      size_t len = (size_t)(b - a);
      if (len >= 3u && a[0] == '!' && a[1] == '"' && a[len - 1u] == '"') {
         el->kind = EL_STR;
         size_t copy = len - 3u;
         if (copy >= sizeof el->str) copy = sizeof el->str - 1u;
         memcpy(el->str, a + 2, copy);
         el->str[copy] = 0;
      } else if (len >= 2u && a[0] == '!' && a[1] >= '0' && a[1] <= '9') {
         el->kind = EL_REF;
         el->ival = (int)strtol(a + 1, NULL, 10);
      } else if (len >= 4u && strncmp(a, "i32 ", 4u) == 0) {
         el->kind = EL_I32;
         el->ival = (int)strtol(a + 4, NULL, 10);
      } else {
         el->kind = EL_OTHER;
         size_t copy = len < sizeof el->str - 1u ? len : sizeof el->str - 1u;
         memcpy(el->str, a, copy);
         el->str[copy] = 0;
      }
      node->n++;
      cur = e < close ? e + 1 : close;
   }
   p->nnodes++;
   return 1;
}

static int parse_define_line(parsed_ir_t *p, const char *line)
{
   const char *at = strchr(line, '@');
   if (!at) return 0;
   const char *rp = line + 7;
   while (*rp == ' ' || *rp == '\t') rp++;
   if (!copy_range(p->ret_type, sizeof p->ret_type, rp, at)) return 0;
   const char *q = at + 1;
   const char *lp = strchr(q, '(');
   if (!lp) return 0;
   if (!copy_range(p->fn_name, sizeof p->fn_name, q, lp)) return 0;
   const char *open = lp + 1;
   const char *close = strchr(open, ')');
   if (!close) return 0;
   const char *ps = open;
   while (ps < close) {
      const char *pe = ps;
      int angle = 0;
      while (pe < close) {
         char c = *pe;
         if (c == '<') angle++;
         else if (c == '>') angle--;
         else if (c == ',' && angle == 0) break;
         pe++;
      }
      const char *a = ps, *b = pe;
      trim_range(&a, &b);
      if (b > a) {
         if (p->nparams >= MAX_PARAMS) return 0;
         const char *name = NULL;
         for (const char *s = b; s > a; s--) {
            if (s[-1] == '%') { name = s - 1; break; }
         }
         const char *type_end = name ? name : b;
         if (!copy_range(p->param_type[p->nparams], sizeof p->param_type[0], a, type_end)) return 0;
         if (name && !copy_range(p->param_name[p->nparams], sizeof p->param_name[0], name, b)) return 0;
         else if (!name) p->param_name[p->nparams][0] = 0;
         p->nparams++;
      }
      ps = pe < close ? pe + 1 : close;
   }
   return 1;
}

static int parse_ir(const char *ll, parsed_ir_t *p)
{
   memset(p, 0, sizeof *p);
   p->entry_ref = -1;
   p->ll = (char *)ll;
   const char *cur = ll;
   int in_body = 0;
   while (*cur) {
      const char *eol = strchr(cur, '\n');
      if (!eol) eol = cur + strlen(cur);
      char line[1024];
      if (!copy_range(line, sizeof line, cur, eol)) { set_reason("ir_line_too_long"); return 0; }
      if (strncmp(line, "define ", 7u) == 0) {
         if (!parse_define_line(p, line)) { set_reason("bad_define_line"); return 0; }
         in_body = 1;
      } else if (in_body) {
         if (line[0] == '}') {
            in_body = 0;
         } else if (strncmp(line, "ret ", 4u) == 0) {
            if (p->body_lines == 0) snprintf(p->ret_line, sizeof p->ret_line, "%s", line);
            p->body_lines++;
         } else if (line[0] && strcmp(line, "entry:") != 0) {
            p->body_lines++;
      }
      } else if (strncmp(line, "!air.fragment", 13u) == 0) {
         const char *r = strchr(line, '!');
         r = strchr(r + 1, '!');
         if (r) p->entry_ref = (int)strtol(r + 1, NULL, 10);
      } else if (line[0] == '!' && strstr(line, "!{")) {
         if (!parse_node_line(p, line)) return 0;
      }
      cur = eol;
      if (*cur == '\n') cur++;
   }
   if (p->entry_ref < 0) { set_reason("missing_air_fragment_entry"); return 0; }
   if (p->fn_name[0] == 0) { set_reason("missing_define"); return 0; }
   return 1;
}

static int is_generated_name(const char *s)
{
   size_t n = strlen(s);
   if (n < 12u || strncmp(s, "generated(", 10u) != 0 || s[n - 1u] != ')') return 0;
   for (size_t i = 10u; i + 1u < n; i++) {
      unsigned char c = (unsigned char)s[i];
      if (c < 0x21u || c > 0x7eu || c == '"' || c == '\\' || c == ')') return 0;
   }
   return 1;
}

static int is_valid_name(const char *s)
{
   if (!s[0]) return 0;
   for (const unsigned char *t = (const unsigned char *)s; *t; t++)
      if (*t < 0x21u || *t > 0x7eu || *t == '"' || *t == '\\') return 0;
   return 1;
}

static int elem_is_str(const elem_t *e, const char *want)
{
   return e->kind == EL_STR && strcmp(e->str, want) == 0;
}

/*
 * Strict test-side interface gate. The existing NIR text front end is more
 * permissive than the proven Item 327 strict subset (for example it maps
 * unknown qualifiers to smooth perspective and ignores a secondary RT i32),
 * so this probe refuses shapes outside the explicitly hand-written strict
 * fixture interface before touching NIR.
 */
static int validate_interface(parsed_ir_t *p)
{
   g_fail = 0;
   g_reason[0] = 0;
   if (!parse_ir(p->ll, p)) return 0;
   node_t *entry = node_by_id(p, (unsigned)p->entry_ref);
   if (!entry || entry->n != 3 || entry->e[0].kind != EL_OTHER ||
       entry->e[1].kind != EL_REF || entry->e[2].kind != EL_REF) {
      set_reason("bad_entry_node");
      return 0;
   }
   char fnref[160];
   snprintf(fnref, sizeof fnref, "ptr @%s", p->fn_name);
   if (strcmp(entry->e[0].str, fnref) != 0) { set_reason("entry_function_mismatch"); return 0; }
   node_t *outs = node_by_id(p, (unsigned)entry->e[1].ival);
   node_t *ins = node_by_id(p, (unsigned)entry->e[2].ival);
   if (!outs || !ins) { set_reason("missing_io_lists"); return 0; }

   if (strcmp(p->ret_type, "<4 x float>") != 0) { set_reason("wrong_return_type"); return 0; }
   if (p->nparams != 2 || strcmp(p->param_type[0], "<4 x float>") != 0 ||
       strcmp(p->param_type[1], "<4 x float>") != 0) {
      set_reason("wrong_function_parameters");
      return 0;
   }
   if (p->body_lines != 1) { set_reason("unexpected_body_instructions"); return 0; }

   if (outs->n != 1 || outs->e[0].kind != EL_REF) {
      set_reason("output_binding_count");
      return 0;
   }
   node_t *outd = node_by_id(p, (unsigned)outs->e[0].ival);
   if (!outd) { set_reason("missing_output_descriptor"); return 0; }
   if (outd->n > 4 && outd->n > 0 && outd->e[0].kind == EL_STR &&
       strcmp(outd->e[0].str, "air.render_target") == 0) {
      set_reason("unknown_output_secondary_i32");
      return 0;
   }
   if (outd->n != 4 || !elem_is_str(&outd->e[0], "air.render_target") ||
       outd->e[1].kind != EL_I32 || outd->e[1].ival != 0 ||
       !elem_is_str(&outd->e[2], "air.arg_type_name") ||
       !elem_is_str(&outd->e[3], "float4")) {
      set_reason("bad_output_binding");
      return 0;
   }

   if (ins->n != 2 || ins->e[0].kind != EL_REF || ins->e[1].kind != EL_REF) {
      set_reason(ins->n < 2 ? "missing_input_binding" : "unexpected_input_binding");
      return 0;
   }
   node_t *in0 = node_by_id(p, (unsigned)ins->e[0].ival);
   node_t *in1 = node_by_id(p, (unsigned)ins->e[1].ival);
   if (!in0 || !in1) { set_reason("missing_input_descriptor"); return 0; }

   if (in0->n < 6 || in0->e[0].kind != EL_I32 || in0->e[0].ival != 0 ||
       !elem_is_str(&in0->e[1], "air.position")) {
      set_reason("input0_binding_order");
      return 0;
   }
   if (in0->n != 8 && in0->n != 9) { set_reason("bad_position_descriptor"); return 0; }
   if (!elem_is_str(&in0->e[2], "air.center") ||
       !elem_is_str(&in0->e[3], "air.perspective")) {
      set_reason("unsupported_position_interpolation");
      return 0;
   }
   if (!elem_is_str(&in0->e[4], "air.arg_type_name") ||
       !elem_is_str(&in0->e[5], "float4")) {
      set_reason("wrong_position_type");
      return 0;
   }
   if (!elem_is_str(&in0->e[6], "air.arg_name") || in0->e[7].kind != EL_STR ||
       !is_valid_name(in0->e[7].str)) {
      set_reason("bad_position_arg_name");
      return 0;
   }
   char want0[80];
   snprintf(want0, sizeof want0, "%%%s", in0->e[7].str);
   if (strcmp(p->param_name[0], want0) != 0) { set_reason("position_parameter_order"); return 0; }
   if (in0->n == 9) {
      if (!elem_is_str(&in0->e[8], "air.arg_unused")) {
         set_reason("bad_position_unused_marker");
         return 0;
      }
      p->pos_unused = 1;
   }

   if (in1->n != 9 || in1->e[0].kind != EL_I32 || in1->e[0].ival != 1 ||
       !elem_is_str(&in1->e[1], "air.fragment_input")) {
      if (in1->n == 8 && in1->e[0].kind == EL_I32 && in1->e[0].ival == 1 &&
          elem_is_str(&in1->e[1], "air.fragment_input"))
         set_reason("bad_or_missing_generated");
      else
         set_reason("input1_binding_order");
      return 0;
   }
   if (in1->e[2].kind != EL_STR || !is_generated_name(in1->e[2].str)) {
      set_reason("bad_or_missing_generated");
      return 0;
   }
   if (!elem_is_str(&in1->e[3], "air.center") ||
       !elem_is_str(&in1->e[4], "air.perspective")) {
      set_reason("unsupported_interpolation");
      return 0;
   }
   if (!elem_is_str(&in1->e[5], "air.arg_type_name") ||
       !elem_is_str(&in1->e[6], "float4")) {
      set_reason("wrong_varying_type");
      return 0;
   }
   if (!elem_is_str(&in1->e[7], "air.arg_name") || in1->e[8].kind != EL_STR ||
       !is_valid_name(in1->e[8].str)) {
      set_reason("bad_varying_arg_name");
      return 0;
   }
   char want1[80];
   snprintf(want1, sizeof want1, "%%%s", in1->e[8].str);
   if (strcmp(p->param_name[1], want1) != 0) { set_reason("varying_parameter_order"); return 0; }

   int n_pos = 0, n_fi = 0, n_rt = 0;
   for (int i = 0; i < p->nnodes; i++) {
      const node_t *nd = &p->nodes[i];
      for (int j = 0; j < nd->n; j++) {
         if (nd->e[j].kind != EL_STR) continue;
         if (strcmp(nd->e[j].str, "air.position") == 0) n_pos++;
         else if (strcmp(nd->e[j].str, "air.fragment_input") == 0) n_fi++;
         else if (strcmp(nd->e[j].str, "air.render_target") == 0) n_rt++;
         else if (strcmp(nd->e[j].str, "air.flat") == 0 ||
                  strcmp(nd->e[j].str, "air.no_perspective") == 0 ||
                  strcmp(nd->e[j].str, "air.centroid") == 0 ||
                  strcmp(nd->e[j].str, "air.sample") == 0 ||
                  strcmp(nd->e[j].str, "air.pull_model") == 0) {
            set_reason("unsupported_interpolation");
            return 0;
         } else if (strncmp(nd->e[j].str, "air.", 4u) == 0) {
            static const char *const allowed[] = {
               "air.fragment_input", "air.position", "air.render_target",
               "air.arg_type_name", "air.arg_name", "air.arg_unused",
               "air.center", "air.perspective",
            };
            int known = 0;
            for (size_t k = 0; k < sizeof allowed / sizeof allowed[0]; k++)
               if (strcmp(nd->e[j].str, allowed[k]) == 0) { known = 1; break; }
            if (!known) { set_reason("unsupported_air_token"); return 0; }
         }
      }
   }
   if (n_pos != 1 || n_fi != 1) {
      set_reason(n_pos > 1 || n_fi > 1 ? "duplicate_input_binding" : "missing_input_binding");
      return 0;
   }
   if (n_rt != 1) {
      set_reason(n_rt > 1 ? "duplicate_output_binding" : "missing_output_binding");
      return 0;
   }
   return 1;
}

/* ---- NIR dataflow inspection ---- */

typedef struct {
   nir_shader *nir;
   int load_interp;
   int load_amd;
   int load_frag;
   int load_flat;
   int bary_pixel;
   int bary_smooth;
   int bary_nopersp;
   int store_output;
   int export_amd;
   int ps_info[8];
   int ps_info_n;
} scan_t;

static void scan_shader(scan_t *s, nir_shader *nir)
{
   memset(s, 0, sizeof *s);
   s->nir = nir;
   nir_foreach_function_impl(impl, nir) {
      foreach_list_typed(nir_cf_node, cn, node, &impl->body) {
         if (cn->type != nir_cf_node_block) continue;
         nir_block *block = nir_cf_node_as_block(cn);
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            switch (intr->intrinsic) {
            case nir_intrinsic_load_interpolated_input:
               s->load_interp++;
               break;
            case nir_intrinsic_load_interpolated_input_amd:
               s->load_amd++;
               if (s->ps_info_n < 8) {
                  nir_ps_input_info_amd info = nir_intrinsic_ps_input_info_amd(intr);
                  s->ps_info[s->ps_info_n++] = (int)(info.slot | (info.component << 5) |
                                                     (info.high_16bits << 7) | (info.vertex_index << 8));
               }
               break;
            case nir_intrinsic_load_frag_coord:
               s->load_frag++;
               break;
            case nir_intrinsic_load_input:
               s->load_flat++;
               break;
            case nir_intrinsic_load_barycentric_pixel: {
               s->bary_pixel++;
               unsigned mode = nir_intrinsic_interp_mode(intr);
               if (mode == INTERP_MODE_SMOOTH) s->bary_smooth++;
               if (mode == INTERP_MODE_NOPERSPECTIVE) s->bary_nopersp++;
               break;
            }
            case nir_intrinsic_store_output:
               s->store_output++;
               break;
            case nir_intrinsic_export_amd:
               s->export_amd++;
               break;
            default:
               break;
            }
         }
      }
   }
}

typedef enum {
   LEAF_NONE = 0,
   LEAF_VARYING,
   LEAF_VARYING_AMD,
   LEAF_POSITION,
   LEAF_CONST,
   LEAF_UNDEF,
   LEAF_OTHER,
} leaf_kind;

typedef struct {
   leaf_kind kind;
   unsigned base;
   unsigned comp;
   unsigned loc;
   unsigned slots;
   unsigned dest_type;
   unsigned interp_mode;
   unsigned ps_info;
   unsigned slot;
   unsigned high16;
   unsigned vertex;
   const nir_def *bary_def;
} leaf_t;

typedef struct {
   leaf_t v[MAX_LEAVES];
   int n;
   int overflow;
} leaves_t;

static void trace_def_pre(nir_def *def, leaves_t *out, int depth)
{
   if (!def) return;
   if (out->n >= MAX_LEAVES) { out->overflow = 1; return; }
   if (depth > 64) { leaf_t *l = &out->v[out->n++]; l->kind = LEAF_OTHER; return; }
   nir_instr *instr = nir_def_instr_nonconst(def);
   if (!instr) { leaf_t *l = &out->v[out->n++]; l->kind = LEAF_OTHER; return; }
   if (instr->type == nir_instr_type_alu) {
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      unsigned nsrc = nir_op_infos[alu->op].num_inputs;
      for (unsigned i = 0; i < nsrc && i < 8u; i++)
         trace_def_pre(alu->src[i].src.ssa, out, depth + 1);
      return;
   }
   if (instr->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      leaf_t *l = &out->v[out->n];
      memset(l, 0, sizeof *l);
      if (intr->intrinsic == nir_intrinsic_load_interpolated_input) {
         l->kind = LEAF_VARYING;
         l->base = (unsigned)nir_intrinsic_base(intr);
         l->comp = nir_intrinsic_component(intr);
         struct nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
         l->loc = sem.location;
         l->slots = sem.num_slots;
         l->dest_type = (unsigned)nir_intrinsic_dest_type(intr);
         l->bary_def = intr->src[0].ssa;
         out->n++;
         return;
      }
      if (intr->intrinsic == nir_intrinsic_load_frag_coord) {
         l->kind = LEAF_POSITION;
         out->n++;
         return;
      }
      if (intr->intrinsic == nir_intrinsic_load_barycentric_pixel) {
         l->kind = LEAF_OTHER;
         l->interp_mode = nir_intrinsic_interp_mode(intr);
         out->n++;
         return;
      }
      l->kind = LEAF_OTHER;
      l->ps_info = (unsigned)intr->intrinsic;
      out->n++;
      return;
   }
   if (instr->type == nir_instr_type_load_const) {
      leaf_t *l = &out->v[out->n++]; memset(l, 0, sizeof *l); l->kind = LEAF_CONST;
      return;
   }
   if (instr->type == nir_instr_type_undef) {
      leaf_t *l = &out->v[out->n++]; memset(l, 0, sizeof *l); l->kind = LEAF_UNDEF;
      return;
   }
   leaf_t *l = &out->v[out->n++]; memset(l, 0, sizeof *l); l->kind = LEAF_OTHER;
}

static void trace_def_post(nir_def *def, leaves_t *out, int depth)
{
   if (!def) return;
   if (out->n >= MAX_LEAVES) { out->overflow = 1; return; }
   if (depth > 64) { leaf_t *l = &out->v[out->n++]; l->kind = LEAF_OTHER; return; }
   nir_instr *instr = nir_def_instr_nonconst(def);
   if (!instr) { leaf_t *l = &out->v[out->n++]; l->kind = LEAF_OTHER; return; }
   if (instr->type == nir_instr_type_alu) {
      nir_alu_instr *alu = nir_instr_as_alu(instr);
      unsigned nsrc = nir_op_infos[alu->op].num_inputs;
      for (unsigned i = 0; i < nsrc && i < 8u; i++)
         trace_def_post(alu->src[i].src.ssa, out, depth + 1);
      return;
   }
   if (instr->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      leaf_t *l = &out->v[out->n];
      memset(l, 0, sizeof *l);
      if (intr->intrinsic == nir_intrinsic_load_interpolated_input_amd) {
         nir_ps_input_info_amd info = nir_intrinsic_ps_input_info_amd(intr);
         l->kind = LEAF_VARYING_AMD;
         l->slot = info.slot;
         l->comp = info.component;
         l->high16 = info.high_16bits;
         l->vertex = info.vertex_index;
         l->ps_info = info.slot | (info.component << 5) | (info.high_16bits << 7) |
                      (info.vertex_index << 8);
         l->bary_def = intr->src[0].ssa;
         out->n++;
         return;
      }
      if (intr->intrinsic == nir_intrinsic_load_frag_coord) {
         l->kind = LEAF_POSITION;
         out->n++;
         return;
      }
      l->kind = LEAF_OTHER;
      l->ps_info = (unsigned)intr->intrinsic;
      out->n++;
      return;
   }
   if (instr->type == nir_instr_type_load_const) {
      leaf_t *l = &out->v[out->n++]; memset(l, 0, sizeof *l); l->kind = LEAF_CONST;
      return;
   }
   if (instr->type == nir_instr_type_undef) {
      leaf_t *l = &out->v[out->n++]; memset(l, 0, sizeof *l); l->kind = LEAF_UNDEF;
      return;
   }
   leaf_t *l = &out->v[out->n++]; memset(l, 0, sizeof *l); l->kind = LEAF_OTHER;
}

static const nir_intrinsic_instr *find_one_intrinsic(nir_shader *nir, nir_intrinsic_op op,
                                                     nir_instr **store_out)
{
   const nir_intrinsic_instr *found = NULL;
   nir_foreach_function_impl(impl, nir) {
      foreach_list_typed(nir_cf_node, cn, node, &impl->body) {
         if (cn->type != nir_cf_node_block) continue;
         nir_block *block = nir_cf_node_as_block(cn);
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            if (nir_instr_as_intrinsic(instr)->intrinsic == op) {
               if (found) return NULL;
               found = nir_instr_as_intrinsic(instr);
               if (store_out) *store_out = instr;
            }
         }
      }
   }
   return found;
}

static const char *leaf_kind_name(leaf_kind k)
{
   switch (k) {
   case LEAF_VARYING: return "V";
   case LEAF_VARYING_AMD: return "VA";
   case LEAF_POSITION: return "POS";
   case LEAF_CONST: return "CONST";
   case LEAF_UNDEF: return "UNDEF";
   case LEAF_OTHER: return "OTHER";
   default: return "NONE";
   }
}

static void print_leaves(const char *tag, const leaves_t *lv)
{
   printf("%s n=%d", tag, lv->n);
   for (int i = 0; i < lv->n; i++) {
      const leaf_t *l = &lv->v[i];
      if (l->kind == LEAF_VARYING)
         printf(" V(base=%u,comp=%u,loc=%u,slots=%u,dest=%u)", l->base, l->comp, l->loc, l->slots, l->dest_type);
      else if (l->kind == LEAF_VARYING_AMD)
         printf(" VA(slot=%u,comp=%u,info=%u,high=%u,vertex=%u)", l->slot, l->comp, l->ps_info, l->high16, l->vertex);
      else
         printf(" %s", leaf_kind_name(l->kind));
   }
   printf("\n");
}

static int verify_pre_dataflow(nir_shader *nir, scan_t *sc, leaves_t *lv, int *out_ok)
{
   *out_ok = 0;
   if (sc->store_output != 1) {
      set_reason("pre_store_output_count=%d", sc->store_output);
      return 0;
   }
   nir_instr *store_instr = NULL;
   const nir_intrinsic_instr *store = find_one_intrinsic(nir, nir_intrinsic_store_output, &store_instr);
   if (!store) { set_reason("pre_missing_store_output"); return 0; }
   leaves_t tmp;
   memset(&tmp, 0, sizeof tmp);
   trace_def_pre(store->src[0].ssa, &tmp, 0);
   *lv = tmp;
   for (int i = 0; i < tmp.n; i++) {
      const leaf_t *l = &tmp.v[i];
      if (l->kind == LEAF_POSITION) { set_reason("output_source_position"); return 0; }
      if (l->kind == LEAF_CONST) { set_reason("output_source_constant"); return 0; }
      if (l->kind == LEAF_OTHER && l->interp_mode == 0 && l->ps_info == 0) {
         set_reason("output_source_other");
         return 0;
      }
   }
   if (tmp.overflow || tmp.n != 4) {
      set_reason("pre_output_source_leaf_count=%d", tmp.n);
      return 0;
   }
   struct nir_io_semantics sem = nir_intrinsic_io_semantics(store);
   if (sem.location != FRAG_RESULT_DATA0 || sem.num_slots != 1 ||
       nir_intrinsic_write_mask(store) != 0xFu ||
       (unsigned)nir_intrinsic_src_type(store) != (unsigned)nir_type_float32 ||
       nir_intrinsic_base(store) != 0 || nir_intrinsic_component(store) != 0) {
      set_reason("pre_store_semantics loc=%u slots=%u mask=%x src_type=%u base=%d comp=%u",
                 sem.location, sem.num_slots, nir_intrinsic_write_mask(store),
                 (unsigned)nir_intrinsic_src_type(store), nir_intrinsic_base(store),
                 nir_intrinsic_component(store));
      return 0;
   }
   for (int i = 0; i < 4; i++) {
      const leaf_t *l = &tmp.v[i];
      if (l->kind != LEAF_VARYING) { set_reason("output_source_non_varying"); return 0; }
      if (l->base != 0 || l->comp != (unsigned)i || l->loc != VARYING_SLOT_VAR0 ||
          l->slots != 1 || l->dest_type != (unsigned)nir_type_float32) {
         set_reason("pre_varying_binding base=%u comp=%u loc=%u slots=%u dest=%u",
                    l->base, l->comp, l->loc, l->slots, l->dest_type);
         return 0;
      }
      if (!l->bary_def) { set_reason("pre_missing_barycentric"); return 0; }
      nir_instr *bi = nir_def_instr_nonconst((nir_def *)l->bary_def);
      if (!bi || bi->type != nir_instr_type_intrinsic ||
          nir_instr_as_intrinsic(bi)->intrinsic != nir_intrinsic_load_barycentric_pixel ||
          nir_intrinsic_interp_mode(nir_instr_as_intrinsic(bi)) != INTERP_MODE_SMOOTH) {
         set_reason("pre_barycentric_not_smooth_pixel");
         return 0;
      }
   }
   if (sc->load_frag != 0 || sc->load_interp != 4 ||
       sc->bary_pixel != 1 || sc->bary_smooth != 1 || sc->bary_nopersp != 0 ||
       sc->load_flat != 0) {
      set_reason("pre_intrinsic_shape frag=%d interp=%d bary=%d smooth=%d nopersp=%d flat=%d",
                 sc->load_frag, sc->load_interp, sc->bary_pixel,
                 sc->bary_smooth, sc->bary_nopersp, sc->load_flat);
      return 0;
   }
   *out_ok = 1;
   return 1;
}

static int verify_post_dataflow(nir_shader *nir, scan_t *sc, leaves_t *lv, int *out_ok)
{
   *out_ok = 0;
   if (sc->export_amd != 1 || sc->store_output != 0 || sc->load_frag != 0 ||
       sc->load_amd != 4 || sc->load_interp != 0 || sc->load_flat != 0 ||
       sc->bary_pixel != 0) {
      set_reason("post_intrinsic_shape export=%d store=%d frag=%d amd=%d interp=%d flat=%d bary=%d",
                 sc->export_amd, sc->store_output, sc->load_frag, sc->load_amd,
                 sc->load_interp, sc->load_flat, sc->bary_pixel);
      return 0;
   }
   nir_instr *exp_instr = NULL;
   const nir_intrinsic_instr *exp = find_one_intrinsic(nir, nir_intrinsic_export_amd, &exp_instr);
   if (!exp) { set_reason("post_missing_export"); return 0; }
   if (nir_intrinsic_target(exp) != 0 || nir_intrinsic_enabled_channels(exp) != 3u ||
       nir_intrinsic_flags(exp) != 6u) {
      set_reason("post_export_semantics target=%u enabled=%u flags=%u",
                 nir_intrinsic_target(exp), nir_intrinsic_enabled_channels(exp),
                 nir_intrinsic_flags(exp));
      return 0;
   }
   leaves_t tmp;
   memset(&tmp, 0, sizeof tmp);
   trace_def_post(exp->src[0].ssa, &tmp, 0);
   *lv = tmp;
   int varn = 0, undefn = 0;
   const nir_def *bary0 = NULL;
   int idx = 0;
   for (int i = 0; i < tmp.n; i++) {
      const leaf_t *l = &tmp.v[i];
      if (l->kind == LEAF_POSITION) { set_reason("output_source_position"); return 0; }
      if (l->kind == LEAF_CONST) { set_reason("output_source_constant"); return 0; }
      if (l->kind == LEAF_UNDEF) { undefn++; continue; }
      if (l->kind != LEAF_VARYING_AMD) { set_reason("post_output_source_other"); return 0; }
      if (l->slot != 0 || l->comp != (unsigned)idx || l->high16 != 0 || l->vertex != 0 ||
          l->ps_info != (unsigned)(idx * 32)) {
         set_reason("post_varying_binding idx=%d slot=%u comp=%u info=%u", idx, l->slot, l->comp, l->ps_info);
         return 0;
      }
      if (idx == 0) bary0 = l->bary_def;
      else if (l->bary_def != bary0) { set_reason("post_barycentric_input_mismatch"); return 0; }
      idx++; varn++;
   }
   if (varn != 4 || idx != 4) { set_reason("post_varying_leaf_count=%d", varn); return 0; }
   if (tmp.overflow || undefn != 2) { set_reason("post_unexpected_padding undef=%d", undefn); return 0; }
   *out_ok = 1;
   return 1;
}

/* ---- Mesa validator hook ---- */

typedef struct {
   int passes;
   int invoked;
} validate_ctx;

static void validate_cb(nir_shader *nir, const char *stage, void *data)
{
   validate_ctx *ctx = (validate_ctx *)data;
   if (ctx) ctx->invoked++;
   nir_validate_shader(nir, stage);
}

static const char *validator_impl(void)
{
#ifdef NDEBUG
   return "release_header_noop";
#else
   return "debug_real";
#endif
}

static unsigned long long fnv1a64(const uint8_t *p, size_t n)
{
   unsigned long long h = 14695981039346656037ull;
   for (size_t i = 0; i < n; i++) {
      h ^= p[i];
      h *= 1099511628211ull;
   }
   return h;
}

int main(int argc, char **argv)
{
   if (argc < 2 || argc > 4) {
      fprintf(stderr, "usage: %s <fixture.ll> [strict|frontend] [dump]\n", argv[0]);
      return 64;
   }
   const int frontend_mode = (argc >= 3 && strcmp(argv[2], "frontend") == 0);
   const int dump_nir = (argc >= 4 && strcmp(argv[3], "dump") == 0);
   char *ll = read_file(argv[1]);
   if (!ll) {
      fprintf(stderr, "cannot read fixture %s\n", argv[1]);
      return 65;
   }
   parsed_ir_t parsed;
   memset(&parsed, 0, sizeof parsed);
   parsed.ll = ll;
   int gate_ok = validate_interface(&parsed);
   char gate_reason[256];
   snprintf(gate_reason, sizeof gate_reason, "%s", g_reason);
   printf("GATE %s\n", gate_ok ? "accept" : "reject");
   if (!gate_ok) {
      printf("GATE_REASON %s\n", gate_reason);
      if (!frontend_mode) {
         printf("RESULT reject gate=%s\n", gate_reason);
         free(ll);
         return 2;
      }
   }

   if (gate_ok) {
      printf("IFACE fn=%s nparams=%d ret=%s p0=%s:%s p1=%s:%s entry=air.fragment "
             "in0_role=position unused=%u interp=center/perspective type=float4 binding=0 "
             "in1_role=fragment_input generated=valid interp=center/perspective type=float4 binding=1 "
             "out0_role=render_target rt=0 nops=4 type=float4\n",
             parsed.fn_name, parsed.nparams, parsed.ret_type,
             parsed.param_name[0], parsed.param_type[0],
             parsed.param_name[1], parsed.param_type[1],
             (unsigned)(parsed.pos_unused ? 1u : 0u));
   }

   air_nir_opts opts;
   memset(&opts, 0, sizeof opts);
   opts.stage = AIR_NIR_STAGE_FRAGMENT;
   opts.wave_size = 32u;
   opts.flags = AIR_NIR_OPT_ALLOW_GRAPHICS;
   char err[512] = "";
   air_nir_shader *sh = NULL;
   int rc = air_nir_compile_text(ll, &opts, &sh, err, sizeof err);
   printf("FRONTEND_COMPILE rc=%d err=%s\n", rc, err);
   if (rc != AIR_NIR_OK || !sh) {
      if (frontend_mode) { printf("RESULT frontend_reject rc=%d\n", rc); free(ll); return 0; }
      printf("RESULT reject frontend_rc=%d\n", rc);
      free(ll);
      return 3;
   }

   scan_t pre_scan;
   scan_shader(&pre_scan, sh->nir);
   printf("PRE_SCAN interp=%d amd=%d frag_coord=%d flat=%d bary_pixel=%d bar_smooth=%d bar_nopersp=%d "
          "store_output=%d export_amd=%d ps_num_interp=%u ena=0x%x addr=0x%x cntl0=0x%x uses_frag_coord=%d\n",
          pre_scan.load_interp, pre_scan.load_amd, pre_scan.load_frag, pre_scan.load_flat,
          pre_scan.bary_pixel, pre_scan.bary_smooth, pre_scan.bary_nopersp,
          pre_scan.store_output, pre_scan.export_amd,
          sh->ps_num_interp, sh->ps_input_ena, sh->ps_input_addr,
          sh->ps_input_cntl[0], (int)sh->ps_uses_frag_coord);
   if (dump_nir) {
      printf("=== ITEM405 PRE NIR ===\n");
      nir_print_shader(sh->nir, stdout);
      printf("=== ITEM405 PRE NIR END ===\n");
   }

   leaves_t pre_leaves;
   memset(&pre_leaves, 0, sizeof pre_leaves);
   int pre_ok = 0;
   verify_pre_dataflow(sh->nir, &pre_scan, &pre_leaves, &pre_ok);
   print_leaves("PRE_DATAFLOW", &pre_leaves);
   char pre_reason[256];
   snprintf(pre_reason, sizeof pre_reason, "%s", g_reason);
   printf("PRE_DATAFLOW_RESULT %s%s%s\n", pre_ok ? "ok" : "reject",
          pre_ok ? "" : " reason=", pre_ok ? "" : pre_reason);

   printf("VALIDATOR impl=%s pre_invoked=1\n", validator_impl());
   nir_validate_shader(sh->nir, "item405 pre-lowering");

   if (pre_ok && (sh->ps_num_interp != 1u || sh->ps_input_ena != 0x2u ||
                  sh->ps_input_addr != 0x2u || sh->ps_input_cntl[0] != 0u ||
                  sh->ps_uses_frag_coord)) {
      set_reason("frontend_ps_metadata differs");
      pre_ok = 0;
   }
   if (!pre_ok && !frontend_mode) {
      printf("RESULT reject pre_dataflow=%s\n", pre_reason[0] ? pre_reason : "unspecified");
      air_nir_free(sh);
      free(ll);
      return 4;
   }

   validate_ctx vctx = {0, 0};
   rc = air_nir_lower(sh, 0u, 0u, validate_cb, &vctx, err, sizeof err);
   printf("LOWER rc=%d passes_validated=%d err=%s\n", rc, vctx.invoked, err);
   if (rc != AIR_NIR_OK) {
      if (frontend_mode) { printf("RESULT frontend_lower_fail rc=%d\n", rc); air_nir_free(sh); free(ll); return 0; }
      printf("RESULT reject lower_rc=%d\n", rc);
      air_nir_free(sh);
      free(ll);
      return 4;
   }

   scan_t post_scan;
   scan_shader(&post_scan, sh->nir);
   printf("POST_SCAN interp=%d amd=%d frag_coord=%d flat=%d bary_pixel=%d store_output=%d export_amd=%d ps_info=",
          post_scan.load_interp, post_scan.load_amd, post_scan.load_frag, post_scan.load_flat,
          post_scan.bary_pixel, post_scan.store_output, post_scan.export_amd);
   for (int i = 0; i < post_scan.ps_info_n; i++)
      printf("%s%d", i ? "," : "", post_scan.ps_info[i]);
   printf("\n");
   if (dump_nir) {
      printf("=== ITEM405 POST NIR ===\n");
      nir_print_shader(sh->nir, stdout);
      printf("=== ITEM405 POST NIR END ===\n");
   }

   leaves_t post_leaves;
   memset(&post_leaves, 0, sizeof post_leaves);
   int post_ok = 0;
   verify_post_dataflow(sh->nir, &post_scan, &post_leaves, &post_ok);
   print_leaves("POST_DATAFLOW", &post_leaves);
   char post_reason[256];
   snprintf(post_reason, sizeof post_reason, "%s", g_reason);
   printf("POST_DATAFLOW_RESULT %s%s%s\n", post_ok ? "ok" : "reject",
          post_ok ? "" : " reason=", post_ok ? "" : post_reason);
   nir_validate_shader(sh->nir, "item405 post-lowering");

   void *isa = NULL;
   size_t isa_len = 0;
   air_nir_stats st;
   memset(&st, 0, sizeof st);
   rc = air_nir_to_isa(sh, &isa, &isa_len, &st, err, sizeof err);
   if (rc != AIR_NIR_OK) {
      printf("ACO rc=%d err=%s\n", rc, err);
      if (frontend_mode) { printf("RESULT frontend_aco_fail rc=%d\n", rc); free(isa); air_nir_free(sh); free(ll); return 0; }
      printf("RESULT reject aco_rc=%d\n", rc);
      free(isa); air_nir_free(sh); free(ll);
      return 5;
   }
   uint32_t last = isa_len >= 4u ? ((const uint32_t *)isa)[isa_len / 4u - 1u] : 0u;
   printf("STATS stage=%u wave=%u exec=%u isa_bytes=%zu insn=%u vgprs=%u sgprs=%u "
          "rsrc1=0x%08x rsrc2=0x%08x rsrc3=0x%08x rsrc4=0x%08x "
          "ena=0x%x addr=0x%x in_control=0x%x col=0x%x cb=0x%x baryc=0x%x db=0x%x "
          "ncntl=%u cntl0=0x%x num_in=%u last=0x%08x fnv=%016llx\n",
          st.stage, st.wave_size, st.exec_size, isa_len, st.instructions,
          st.vgprs, st.sgprs, st.rsrc1, st.rsrc2, st.rsrc3, st.rsrc4,
          st.spi_ps_input_ena, st.spi_ps_input_addr,
          st.spi_ps_in_control, st.spi_shader_col_format, st.cb_shader_mask,
          st.spi_baryc_cntl, st.db_shader_control, st.n_ps_input_cntl,
          st.n_ps_input_cntl ? st.ps_input_cntl[0] : 0u, st.n_ps_input_cntl,
          last, fnv1a64((const uint8_t *)isa, isa_len));

   if (frontend_mode) {
      printf("RESULT frontend_complete pre_ok=%d post_ok=%d stats_ok=%d\n",
             pre_ok, post_ok, st.wave_size == 32u && last == 0xBFB00000u);
      free(isa); air_nir_free(sh); free(ll);
      return 0;
   }
   if (!post_ok) {
      printf("RESULT reject post_dataflow=%s\n", post_reason[0] ? post_reason : "unspecified");
      free(isa); air_nir_free(sh); free(ll);
      return 4;
   }
   int stats_ok = st.stage == 3u && st.wave_size == 32u &&
                  st.instructions > 0u && isa_len % 4u == 0u &&
                  last == 0xBFB00000u && st.spi_ps_input_ena == 0x2u &&
                  st.spi_ps_input_addr == 0x2u && st.spi_ps_in_control == 0x8001u &&
                  st.spi_shader_col_format == 4u && st.cb_shader_mask == 0xFu &&
                  st.spi_baryc_cntl == 0x20000u && st.db_shader_control == 0x10u &&
                  st.n_ps_input_cntl == 1u && st.ps_input_cntl[0] == 0u;
   if (!stats_ok) {
      printf("RESULT reject stats_mismatch\n");
      free(isa); air_nir_free(sh); free(ll);
      return 6;
   }
   printf("RESULT ok\n");
   free(isa); air_nir_free(sh); free(ll);
   return 0;
}
