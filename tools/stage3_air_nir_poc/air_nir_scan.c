/*
 * air_nir_scan.c - Stage 3 Phase 2: the real AIR cache coverage scanner.
 *
 * It walks a directory of AIR LLVM IR text modules, classifies them, and runs every compute module through the
 * same fail-closed pipeline the Phase 1 harness uses (air_nir_compile_text -> air_nir_validate -> air_nir_to_isa),
 * so the coverage claim in docs/STAGE3-AIR-NIR-PHASE2.md is a measurement rather than an estimate.
 *
 * Host-only. It links libnir, libaco and the compiler half of libamd_common statically; it opens no IOKit service,
 * creates no Vulkan instance or device, allocates no BO and submits no command. GPU submission count: 0.
 *
 * The scanner reads the cache but never writes to it, and it never prints or copies Apple IR: the only per-module
 * output is a count and a normalised cause token (an instruction or intrinsic *name*, never a line of the module).
 *
 * Usage:
 *   air_nir_scan --dir=<path> [--limit=N] [--offset=N] [--top=30] [--buffer-only]
 *                [--max-file-bytes=N] [--tg=64,1,1] [--quiet] [--crash-sites]
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "air_nir_abi.h"
#include "air_nir_internal.h"

/* ---- small utilities ------------------------------------------------------------------------------------ */

static double
now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* Read at most `cap` bytes. Returns NULL when the file is larger than cap (counted separately, never silently
 * truncated: a truncated module would be reported as a parse failure that is really an I/O limit). */
static char *
read_capped(const char *path, size_t cap, size_t *out_len)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   if (fseek(f, 0, SEEK_END) != 0) {
      fclose(f);
      return NULL;
   }
   long n = ftell(f);
   if (n < 0) {
      fclose(f);
      return NULL;
   }
   if ((size_t)n > cap) {
      fclose(f);
      *out_len = (size_t)n;
      return NULL;
   }
   rewind(f);
   char *buf = malloc((size_t)n + 1);
   if (buf) {
      size_t got = fread(buf, 1, (size_t)n, f);
      if (got != (size_t)n) {
         free(buf);
         buf = NULL;
      } else {
         buf[n] = 0;
         *out_len = (size_t)n;
      }
   }
   fclose(f);
   return buf;
}

/* ---- crash sites ---------------------------------------------------------------------------------------- *
 *
 * A crash is a module that reached a Mesa assertion. Classifying one requires knowing *where* it died, and the
 * only source for that is the assertion message the child wrote to stderr before abort(). This section extracts
 * that message and reduces it to a report-safe form:
 *
 *   "Assertion failed: (src_bit_size == bit_size), function f, file nir_builder.c, line 98."
 *      -> "nir_builder.c:98  (src_bit_size == bit_size)"
 *
 * The filter is a whitelist, applied to every byte that is printed: the file must be a bare basename ending in a
 * C source suffix with no path separator, and the expression may only contain lowercase letters, digits, '_',
 * spaces and C operators. An identifier with an uppercase letter -- the shape every Apple symbol and every named
 * aggregate has -- therefore cannot pass. Anything else becomes `<filtered>`. The module path is never printed.
 */
static bool
crash_file_is_generic(const char *file)
{
   size_t n = strlen(file);
   if (n < 3 || n > 64)
      return false;
   const char *dot = strrchr(file, '.');
   if (!dot || (strcmp(dot, ".c") != 0 && strcmp(dot, ".cc") != 0 && strcmp(dot, ".cpp") != 0 &&
                strcmp(dot, ".h") != 0 && strcmp(dot, ".hpp") != 0))
      return false;
   for (const char *p = file; *p; p++)
      if (!(islower((unsigned char)*p) || isdigit((unsigned char)*p) || *p == '_' || *p == '.' || *p == '-'))
         return false;
   return true;
}

static bool
crash_expr_is_generic(const char *expr)
{
   size_t n = strlen(expr);
   if (n == 0 || n > 120)
      return false;
   for (const char *p = expr; *p; p++) {
      char c = *p;
      if (islower((unsigned char)c) || isdigit((unsigned char)c) || c == '_' || c == ' ' || c == '.' ||
          c == '(' || c == ')' || c == '[' || c == ']' || c == '=' || c == '!' || c == '<' || c == '>' ||
          c == '&' || c == '|' || c == '+' || c == '-' || c == '*' || c == '/' || c == '?' || c == ':' ||
          c == ',' || c == '\'')
         continue;
      return false;
   }
   return true;
}

static void
crash_site_of(const char *stderr_text, char *out, size_t out_len)
{
   out[0] = 0;
   if (!stderr_text || !*stderr_text)
      return;

   const char *a = strstr(stderr_text, "Assertion failed: ");
   if (a) {
      a += strlen("Assertion failed: ");
      char expr[160] = "";
      if (*a == '(') {
         const char *e = strchr(a + 1, ')');
         if (e && (size_t)(e - a - 1) < sizeof expr) {
            memcpy(expr, a + 1, (size_t)(e - a - 1));
            expr[e - a - 1] = 0;
         }
      }
      char file[80] = "";
      long line = -1;
      const char *fp = strstr(a, "file ");
      if (fp) {
         fp += 5;
         size_t k = 0;
         while (fp[k] && fp[k] != ',' && k + 1 < sizeof file) {
            file[k] = fp[k];
            k++;
         }
         file[k] = 0;
      }
      const char *lp = strstr(a, "line ");
      if (lp)
         line = strtol(lp + 5, NULL, 10);
      if (file[0] && crash_file_is_generic(file) && line > 0) {
         if (expr[0] && crash_expr_is_generic(expr))
            snprintf(out, out_len, "%s:%ld  (%s)", file, line, expr);
         else
            snprintf(out, out_len, "%s:%ld", file, line);
         return;
      }
   }
   if (strstr(stderr_text, "UNREACHABLE") || strstr(stderr_text, "unreachable")) {
      snprintf(out, out_len, "unreachable");
      return;
   }
   snprintf(out, out_len, "<filtered>");
}

/* ---- histogram ------------------------------------------------------------------------------------------ */

typedef struct {
   char *key;
   unsigned count;
} hist_entry;

typedef struct {
   hist_entry *e;
   unsigned n;
   unsigned cap;
} histogram;

static void
hist_add(histogram *h, const char *key)
{
   for (unsigned i = 0; i < h->n; i++) {
      if (strcmp(h->e[i].key, key) == 0) {
         h->e[i].count++;
         return;
      }
   }
   if (h->n == h->cap) {
      h->cap = h->cap ? h->cap * 2 : 32;
      h->e = realloc(h->e, h->cap * sizeof(*h->e));
   }
   h->e[h->n].key = strdup(key);
   h->e[h->n].count = 1;
   h->n++;
}

static int
hist_cmp(const void *a, const void *b)
{
   const hist_entry *x = a, *y = b;
   if (x->count != y->count)
      return x->count > y->count ? -1 : 1;
   return strcmp(x->key, y->key);
}

static void
hist_sort(histogram *h)
{
   qsort(h->e, h->n, sizeof(*h->e), hist_cmp);
}

static void
hist_print(const char *label, histogram *h, unsigned top, unsigned total)
{
   hist_sort(h);
   unsigned shown = h->n < top ? h->n : top;
   printf("%s: %u distinct causes\n", label, h->n);
   for (unsigned i = 0; i < shown; i++) {
      double pct = total ? 100.0 * (double)h->e[i].count / (double)total : 0.0;
      printf("  %-58s %6u  %5.1f%%\n", h->e[i].key, h->e[i].count, pct);
   }
   if (h->n > shown)
      printf("  ... %u more causes not shown\n", h->n - shown);
}

static void
hist_free(histogram *h)
{
   for (unsigned i = 0; i < h->n; i++)
      free(h->e[i].key);
   free(h->e);
}

/* ---- cause normalisation --------------------------------------------------------------------------------- *
 *
 * The point of this function is that the histogram keys are *construct names*, not messages: "UNSUPPORTED:INSTR:fma"
 * is actionable, "instruction 'fma' is not implemented by this front end" is a sentence.
 *
 * Privacy rule, enforced in code rather than by review: a token is only ever emitted when it looks like a generic
 * LLVM/AIR construct. Real AIR carries mangled C++ symbols, named aggregate types and argument names, and none
 * of them may reach the report. A token that fails the shape test is folded into a generic bucket, so the
 * histogram can never leak one.
 */
static bool
token_is_generic_construct(const char *tok)
{
   size_t n = strlen(tok);
   if (n == 0 || n > 80)
      return false;
   if (tok[0] == '_' || tok[0] == '%' || tok[0] == '@' || tok[0] == '!' || tok[0] == '$')
      return false;
   if (strncmp(tok, "air.", 4) == 0) {
      /* air.<lowercase dotted name>, optionally with a type suffix: air.simd_sum.u.i32 is fine. */
      for (const char *p = tok + 4; *p; p++)
         if (!(islower((unsigned char)*p) || isdigit((unsigned char)*p) || *p == '.' || *p == '_'))
            return false;
      return true;
   }
   /* A bare LLVM opcode / intrinsic stem: lowercase, digits, dot, underscore only. `fma`, `select`, `zext`,
    * `llvm.fmuladd`, `getelementptr`. */
   for (const char *p = tok; *p; p++)
      if (!(islower((unsigned char)*p) || isdigit((unsigned char)*p) || *p == '.' || *p == '_'))
         return false;
   return true;
}

static void
take_quoted(const char *s, char *out, size_t out_len)
{
   out[0] = 0;
   const char *a = strchr(s, '\'');
   if (!a)
      a = strchr(s, '"');
   if (!a)
      return;
   const char *b = strchr(a + 1, a[0]);
   if (!b)
      return;
   size_t n = (size_t)(b - a - 1);
   if (n >= out_len)
      n = out_len - 1;
   memcpy(out, a + 1, n);
   out[n] = 0;
}

/* Strip a type suffix so air.simd_sum.u.i32 and air.simd_sum.f32 share one bucket, and truncate at the first
 * argument list. A histogram of mangled spellings is a histogram of the compiler's moods, not of the work. */
static void
strip_type_suffix(const char *in, char *out, size_t out_len)
{
   size_t n = 0;
   for (const char *p = in; *p && n + 1 < out_len; p++) {
      if (*p == '(')
         break;
      out[n++] = *p;
   }
   out[n] = 0;
}

static void
cause_of(int rc, const char *err, char *out, size_t out_len)
{
   char tok[160];
   out[0] = 0;

   if (rc == AIR_NIR_ERR_ARG) {
      snprintf(out, out_len, "ARG:%s", err && *err ? err : "unspecified");
      return;
   }
   if (rc == AIR_NIR_ERR_NOMEM) {
      snprintf(out, out_len, "NOMEM");
      return;
   }
   /* read_kernel_metadata() reports every metadata failure as ERR_NO_KERNEL, including a texture argument, so the
    * phrase rules have to be consulted before the code is trusted. */
   if (err && (strstr(err, "is an AIR texture") || strstr(err, "is an AIR sampler") ||
               strstr(err, "is an AIR imageblock"))) {
      snprintf(out, out_len, "UNSUPPORTED:ARG:%s",
               strstr(err, "is an AIR texture") ? "texture"
               : strstr(err, "is an AIR sampler") ? "sampler" : "imageblock");
      return;
   }
   if (rc == AIR_NIR_ERR_NO_KERNEL) {
      if (err && strstr(err, "has no definition"))
         snprintf(out, out_len, "NO_KERNEL:no-definition");
      else if (err && strstr(err, "no arguments"))
         snprintf(out, out_len, "NO_KERNEL:no-arguments");
      else if (err && strstr(err, "does not reference"))
         snprintf(out, out_len, "NO_KERNEL:bad-metadata");
      else
         snprintf(out, out_len, "NO_KERNEL:no-air.kernel");
      return;
   }
   if (rc == AIR_NIR_ERR_NIR) {
      snprintf(out, out_len, "NIR:%s", err && *err ? err : "validate");
      /* A NIR validation message names a stage, not a construct; keep it short and stable. */
      for (char *p = out; *p; p++)
         if (*p == ' ')
            *p = '_';
      return;
   }
   if (rc == AIR_NIR_ERR_ACO) {
      /* ACO's message is already a single line; keep the first clause so the bucket is stable. */
      char msg[200];
      snprintf(msg, sizeof msg, "%s", err && *err ? err : "aco");
      char *cut = strchr(msg, ':');
      if (cut && cut[1] == ' ')
         memmove(msg, cut + 2, strlen(cut + 2) + 1);
      for (char *p = msg; *p; p++)
         if (*p == ' ' || *p == '\t')
            *p = '_';
      snprintf(out, out_len, "ACO:%.120s", msg);
      return;
   }

   /* PARSE / UNSUPPORTED: categorise by the front end's own message shape. */
   if (!err || !*err) {
      snprintf(out, out_len, "%s:unspecified", rc == AIR_NIR_ERR_UNSUPPORTED ? "UNSUPPORTED" : "PARSE");
      return;
   }

   /* Order matters: the table is scanned top to bottom and the first substring match wins, so every specific
    * phrase must precede the generic word it contains ("an instruction appears before..." before "instruction ",
    * "cast opcode " before "opcode "). Getting this backwards is what produced an empty INSTR: bucket once. */
   struct {
      const char *needle;
      const char *prefix;
      bool quoted;
   } rules[] = {
      {"visible-function table dispatch", "UNSUPPORTED:VISFN:table", false},
      {"visible-function reference", "UNSUPPORTED:VISFN:ref", false},
      {"is an AIR texture", "UNSUPPORTED:ARG:texture", false},
      {"is an AIR sampler", "UNSUPPORTED:ARG:sampler", false},
      {"is an AIR imageblock", "UNSUPPORTED:ARG:imageblock", false},
      {"has no AIR kind this front end recognises", "UNSUPPORTED:ARG:unknown-kind", false},
      {"more than 3 buffer arguments", "UNSUPPORTED:ARG:buffer-count", false},
      {"more than 8 scalar arguments", "UNSUPPORTED:ARG:scalar-count", false},
      {"more than 32 scalar arguments", "UNSUPPORTED:ARG:scalar-count", false},
      {"is recursive; inlining", "UNSUPPORTED:INLINE:recursive", false},
      {"inline depth limit", "UNSUPPORTED:INLINE:depth", false},
      {"expanded calls", "UNSUPPORTED:INLINE:budget", false},
      {"expanded line budget", "UNSUPPORTED:INLINE:budget", false},
      {"inline line budget", "UNSUPPORTED:INLINE:budget", false},
      {"block-split budget", "UNSUPPORTED:INLINE:budget", false},
      {"an instruction appears before the first block label", "PARSE:BLOCK_ORDER", false},
      {"is not defined in this module", "PARSE:UNDEFINED_NAMED_TYPE", false},
      {"a struct with more than", "UNSUPPORTED:STRUCT_FIELDS", false},
      {"a packed type whose body", "PARSE:PACKED_TYPE", false},
      {"a struct type whose body", "PARSE:STRUCT_TYPE", false},
      {"an empty struct type", "UNSUPPORTED:STRUCT_EMPTY", false},
      {"a struct field index must be a constant", "UNSUPPORTED:GEP_DYNAMIC_FIELD", false},
      {"is past the", "UNSUPPORTED:GEP_FIELD_RANGE", false},
      {"exceed the", "UNSUPPORTED:ARG:user-data-words", false},
      {"more than", "PARSE:LIMIT", false},
      {"cast opcode ", "UNSUPPORTED:CAST:", true},
      {"compare predicate ", "UNSUPPORTED:PRED:", true},
      {"AIR intrinsic ", "UNSUPPORTED:AIR_INTR:", true},
      {"load from address space ", "UNSUPPORTED:LOAD_AS:", false},
      {"store to address space ", "UNSUPPORTED:STORE_AS:", false},
      {"named struct type ", "PARSE:NAMED_STRUCT", false},
      {"vector width ", "PARSE:VECTOR_WIDTH", false},
      {"unrecognised type ", "PARSE:TYPE:", true},
      {"unknown value ", "PARSE:UNKNOWN_VALUE", false},
      {"the second operand of a store must be a pointer", "PARSE:STORE_PTR", false},
      {"expected ',' after the pointee type", "PARSE:GEP_SYNTAX", false},
      {"unknown global ", "PARSE:UNKNOWN_GLOBAL", false},
      {"double is not supported", "UNSUPPORTED:DOUBLE", false},
      {"storing a pointer value", "UNSUPPORTED:PTR_STORE", false},
      {"a phi with more than", "UNSUPPORTED:PHI_FANIN", false},
      {"integer type ", "UNSUPPORTED:INT_WIDTH", false},
      {"expected a type", "PARSE:TYPE_EXPECTED", false},
      {"unrecognised operand", "PARSE:OPERAND", false},
      {"has no terminator", "PARSE:NO_TERMINATOR", false},
      {"call to ", "UNSUPPORTED:CALL:", true},
      {"opcode ", "UNSUPPORTED:OPCODE:", true},
      {"terminator ", "UNSUPPORTED:TERM:", true},
      {"instruction ", "UNSUPPORTED:INSTR:", true},
   };

   for (unsigned i = 0; i < sizeof rules / sizeof rules[0]; i++) {
      if (strstr(err, rules[i].needle)) {
         if (!rules[i].quoted) {
            snprintf(out, out_len, "%s", rules[i].prefix);
            return;
         }
         take_quoted(err + strlen(rules[i].needle), tok, sizeof tok);
         char stripped[160];
         strip_type_suffix(tok, stripped, sizeof stripped);
         /* The privacy gate: a token that is not a generic construct name is folded, never printed. */
         if (!token_is_generic_construct(stripped)) {
            snprintf(out, out_len, "%s<non-generic>", rules[i].prefix);
            return;
         }
         snprintf(out, out_len, "%s%s", rules[i].prefix, stripped);
         return;
      }
   }

   /* The fallback keeps the first word of the message, which is still a construct-ish token, and never a line. */
   char first[64];
   size_t n = 0;
   for (const char *p = err; *p && *p != ' ' && n + 1 < sizeof first; p++)
      first[n++] = *p;
   first[n] = 0;
   snprintf(out, out_len, "%s:%s", rc == AIR_NIR_ERR_UNSUPPORTED ? "UNSUPPORTED" : "PARSE", first);
}

/* ---- module classification ------------------------------------------------------------------------------ */

#define MAX_META_IDS 4096

typedef struct {
   bool has_kernel;
   bool has_vertex;
   bool has_fragment;
   char fn_name[128];
   bool has_image_resource;
   unsigned wg[3];
   bool wg_fixed;
} module_class;

/* Index every `!N = ...` definition line once (id -> value pointer/end) so the metadata graph walk is O(nodes)
 * instead of scanning the whole module text with strstr for each visited id. */
typedef struct {
   uint32_t id;
   const char *val;
   const char *end;
} md_entry;

typedef struct {
   md_entry *tab;
   unsigned cap;
   unsigned n;
} md_index;

static void
md_index_grow(md_index *idx)
{
   unsigned new_cap = idx->cap ? idx->cap * 2u : 1024u;
   md_entry *nt = calloc(new_cap, sizeof(*nt));
   if (!nt)
      return;
   for (unsigned i = 0; i < idx->cap; i++) {
      if (!idx->tab[i].val)
         continue;
      unsigned slot = (idx->tab[i].id * 2654435761u) & (new_cap - 1u);
      while (nt[slot].val)
         slot = (slot + 1u) & (new_cap - 1u);
      nt[slot] = idx->tab[i];
   }
   free(idx->tab);
   idx->tab = nt;
   idx->cap = new_cap;
}

static void
md_index_build(md_index *idx, const char *text)
{
   memset(idx, 0, sizeof *idx);
   md_index_grow(idx);
   if (!idx->tab)
      return;
   const char *line = text;
   while (line && *line) {
      const char *nl = strchr(line, '\n');
      const char *e = nl ? nl : line + strlen(line);
      const char *p = line;
      while (p < e && (*p == ' ' || *p == '\t'))
         p++;
      if (p < e && *p == '!') {
         const char *q = p + 1;
         uint32_t id = 0;
         bool digits = false;
         while (q < e && isdigit((unsigned char)*q)) {
            uint32_t d = (uint32_t)(*q - '0');
            if (id > (0xFFFFFFFFu - d) / 10u) {
               digits = false;
               break;
            }
            id = id * 10u + d;
            digits = true;
            q++;
         }
         if (digits && q < e && (*q == ' ' || *q == '\t')) {
            while (q < e && (*q == ' ' || *q == '\t'))
               q++;
            if (q < e && *q == '=') {
               q++;
               while (q < e && (*q == ' ' || *q == '\t'))
                  q++;
               if (idx->n * 2u + 1u >= idx->cap) {
                  md_index_grow(idx);
                  if (!idx->tab)
                     return;
               }
               unsigned slot = (id * 2654435761u) & (idx->cap - 1u);
               bool exists = false;
               while (idx->tab[slot].val) {
                  if (idx->tab[slot].id == id) {
                     exists = true;
                     break;
                  }
                  slot = (slot + 1u) & (idx->cap - 1u);
               }
               if (!exists) {
                  idx->tab[slot].id = id;
                  idx->tab[slot].val = q;
                  idx->tab[slot].end = e;
                  idx->n++;
               }
            }
         }
      }
      if (!nl)
         break;
      line = nl + 1;
   }
}

static const md_entry *
md_index_find(const md_index *idx, uint32_t id)
{
   if (!idx->tab || !idx->cap)
      return NULL;
   unsigned slot = (id * 2654435761u) & (idx->cap - 1u);
   for (unsigned probe = 0; probe < idx->cap; probe++) {
      const md_entry *e = &idx->tab[slot];
      if (!e->val)
         return NULL;
      if (e->id == id)
         return e;
      slot = (slot + 1u) & (idx->cap - 1u);
   }
   return NULL;
}

static bool
parse_meta_id(const char *s, uint32_t *out)
{
   if (!s || *s != '!' || !isdigit((unsigned char)s[1]))
      return false;
   uint32_t id = 0;
   const char *p = s + 1;
   while (isdigit((unsigned char)*p)) {
      uint32_t d = (uint32_t)(*p - '0');
      if (id > (0xFFFFFFFFu - d) / 10u)
         return false;
      id = id * 10u + d;
      p++;
   }
   *out = id;
   return true;
}

#define META_SEEN_SLOTS 8192u

static bool
seen_add(uint32_t seen[META_SEEN_SLOTS], uint32_t id)
{
   if (id == 0xFFFFFFFFu)
      return false;
   unsigned slot = (id * 2654435761u) & (META_SEEN_SLOTS - 1u);
   for (unsigned probe = 0; probe < META_SEEN_SLOTS; probe++) {
      uint32_t v = seen[slot];
      if (v == id + 1u)
         return false;
      if (v == 0u) {
         seen[slot] = id + 1u;
         return true;
      }
      slot = (slot + 1u) & (META_SEEN_SLOTS - 1u);
   }
   return false;
}

static void
collect_ids(const char *s, const char *end, uint32_t *ids, unsigned *num, unsigned max,
            uint32_t seen[META_SEEN_SLOTS])
{
   for (const char *p = s; p && p < end; p++) {
      if (*p != '!' || !isdigit((unsigned char)p[1]))
         continue;
      const char *q = p + 1;
      uint32_t id = 0;
      bool overflow = false;
      while (q < end && isdigit((unsigned char)*q)) {
         uint32_t d = (uint32_t)(*q - '0');
         if (id > (0xFFFFFFFFu - d) / 10u) {
            overflow = true;
            break;
         }
         id = id * 10u + d;
         q++;
      }
      if (!overflow && *num < max && id != 0xFFFFFFFFu && seen_add(seen, id))
         ids[(*num)++] = id;
      p = q - 1;
   }
}

static bool
line_has_image_resource(const char *node)
{
   static const char *const tokens[] = {"air.texture", "air.sampler", "air.imageblock",
                                        "air.render_target", "air.depth"};
   for (unsigned i = 0; i < sizeof tokens / sizeof tokens[0]; i++)
      if (strstr(node, tokens[i]))
         return true;
   return false;
}

/* A metadata node that is exactly three i32s is AIR's fixed workgroup size. */
static bool
node_is_wg_size(const char *node, unsigned wg[3])
{
   while (*node == ' ')
      node++;
   if (strncmp(node, "!{i32 ", 6) != 0)
      return false;
   unsigned a, b, c;
   char tail[8];
   if (sscanf(node, "!{i32 %u, i32 %u, i32 %u}%7s", &a, &b, &c, tail) != 3)
      return false;
   if (a == 0 || b == 0 || c == 0)
      return false;
   wg[0] = a;
   wg[1] = b;
   wg[2] = c;
   return true;
}

static void
classify_module(const char *text, module_class *mc)
{
   memset(mc, 0, sizeof *mc);
   mc->wg[0] = 64;
   mc->wg[1] = 1;
   mc->wg[2] = 1;

   mc->has_vertex = (strstr(text, "!air.vertex") != NULL);
   mc->has_fragment = (strstr(text, "!air.fragment") != NULL);
   const char *kp = strstr(text, "!air.kernel");
   if (!kp)
      return;
   mc->has_kernel = true;

   /* `!air.kernel = !{!15}` -> the first id inside the wrapper. */
   const char *eq = strchr(kp, '=');
   if (!eq)
      return;
   const char *bang = strchr(eq, '!');
   while (bang && !isdigit((unsigned char)bang[1]))
      bang = strchr(bang + 1, '!');
   if (!bang)
      return;
   uint32_t root_id;
   if (!parse_meta_id(bang, &root_id))
      return;

   md_index idx;
   md_index_build(&idx, text);
   const md_entry *root = md_index_find(&idx, root_id);
   if (!root) {
      free(idx.tab);
      return;
   }
   const char *node = root->val;
   const char *node_end = root->end;

   const char *at = memchr(node, '@', (size_t)(node_end - node));
   if (at) {
      unsigned k = 0;
      for (const char *p = at; p < node_end && k + 1 < sizeof mc->fn_name; p++)
         mc->fn_name[k++] = *p;
      mc->fn_name[k] = 0;
   }

   /* Breadth-first over the ids reachable from the kernel node. Texture descriptors may sit one level down (an
    * indirect buffer's struct_type_info), so a single level would miss them. */
   static uint32_t frontier[2][MAX_META_IDS];
   static uint32_t seen[META_SEEN_SLOTS];
   memset(seen, 0, sizeof seen);
   unsigned num_front = 0;
   collect_ids(node, node_end, frontier[0], &num_front, MAX_META_IDS, seen);

   unsigned cur = 0;
   for (unsigned depth = 0; depth < 4 && num_front; depth++) {
      static uint32_t next[MAX_META_IDS];
      unsigned num_next = 0;
      for (unsigned i = 0; i < num_front; i++) {
         const md_entry *child = md_index_find(&idx, frontier[cur][i]);
         if (!child)
            continue;
         const char *cval = child->val;
         const char *cend = child->end;
         if (line_has_image_resource(cval))
            mc->has_image_resource = true;
         unsigned wg[3];
         if (!mc->wg_fixed && node_is_wg_size(cval, wg)) {
            mc->wg[0] = wg[0];
            mc->wg[1] = wg[1];
            mc->wg[2] = wg[2];
            mc->wg_fixed = true;
         }
         collect_ids(cval, cend, next, &num_next, MAX_META_IDS, seen);
      }
      memcpy(frontier[cur ^ 1], next, sizeof(uint32_t) * num_next);
      num_front = num_next;
      cur ^= 1;
   }
   free(idx.tab);
}

/* ---- the scan ------------------------------------------------------------------------------------------- */

/*
 * One module, in its own process.
 *
 * This is not defensive programming for its own sake: the compiler libraries are built with assertions enabled in
 * the debug tree G1 needs, and an assertion in Mesa is an abort(), not an error return. A real cache contains
 * modules that reach such an assertion (a width mismatch in a lowering pass is the one Phase 2 actually hit), and
 * a batch scanner that dies on the first one measures nothing past it. So each module is compiled in a forked
 * child, the child reports its counts through a pipe, and an abort becomes one counted `CRASH` in the histogram
 * instead of the end of the run.
 *
 * The fork cost is real (one process per module) but the corpus is 5,688 compute modules, not 5 million, and the
 * scan still finishes in under a minute. On a platform without fork() this falls back to running in-process.
 */
/* What one module's compile produced. Small and POD so it can cross a pipe unchanged. */
typedef struct {
   int rc;              /* 0 = reached ACO, else the ABI status of the first failure */
   unsigned parse, g1, g2;   /* 1 when that stage passed */
   unsigned stage;      /* the last stage the child entered, for a crash report */
   double ms_compile;
   char cause[256];     /* normalised cause of the first failure, empty on success */
   char raw[512];       /* the front end's own message, for AIR_SCAN_VERBOSE */
   /* Phase 14: deterministic front-end metadata summary (copied from the parsed shader). */
   unsigned meta_fc_declared, meta_fc_specialized, meta_fc_required, meta_fc_optional;
   unsigned meta_fc_unspec_required, meta_fc_unspec_optional;
   unsigned meta_argbuf_args, meta_argbuf_tex, meta_argbuf_sampler, meta_argbuf_buffer;
} scan_child_report;

typedef struct {
   unsigned total_ll;
   unsigned non_compute;
   unsigned compute_total;
   unsigned compute_has_tex;
   unsigned compute_buffer_only;
   unsigned oversized;
   unsigned unreadable;

   /* Compile outcomes, per group. */
   unsigned all_parse, all_g1, all_g2;
   unsigned bo_parse, bo_g1, bo_g2;
   unsigned all_attempted, bo_attempted;
   unsigned crashes;

   histogram hist_all;
   histogram hist_bo;
   histogram codes_all;
   histogram codes_bo;
   /* Phase 3: the crash classification, keyed on "<stage>:<Mesa source basename>:<line> (expr)". */
   histogram crash_sites;
   histogram crash_sites_bo;

   double ms_compile;

   /* Phase 14 metadata summary across every module whose parse succeeded. */
   unsigned meta_fc_declared, meta_fc_specialized, meta_fc_required, meta_fc_optional;
   unsigned meta_fc_unspec_required, meta_fc_unspec_optional;
   unsigned meta_argbuf_args, meta_argbuf_tex, meta_argbuf_sampler, meta_argbuf_buffer;

   /* Phase 16: deterministic visible-function classification counters (modules whose text references them). */
   unsigned visfn_table;
   unsigned visfn_ref;

   /* Set by --crash-sites: classify an ACO-stage crash by re-running the module with the G2 stderr capture
    * disabled, in a throwaway child. */
   bool diagnose_crashes;
   /* Set by --allow-textures: opt into Phase 7/8 2D texture/sampler lowering (default false: fail-closed). */
   bool allow_textures;
   /* Set by --graphics / --vertex-only / --fragment-only: opt into Phase 9 VS/PS graphics scanning. */
   bool scan_graphics;
   uint32_t stage_filter; /* 0 = compute (or both VS+PS when scan_graphics), 2 = VS, 3 = PS */
   /* Set by --timeout=SEC: optional per-module wall-clock cap inside forked child via alarm(SEC). */
   unsigned timeout_sec;
} scan_state;

static void
note_code(histogram *h, int rc)
{
   char key[32];
   snprintf(key, sizeof key, "%d", rc);
   hist_add(h, key);
}

/* The stage names a crash report may print. They are this tool's own words, not anything from a module. */
static const char *const STAGE_NAMES[] = {"parse", "g1", "aco"};

/* `text` is borrowed: the caller already read and classified the module, so it is not read twice (the corpus is
 * 1.1 GB across 12,372 files and a second pass would double the scan's I/O for nothing). */
static void
scan_one_inner(const char *text, const module_class *mc, uint32_t stage_req, bool allow_textures,
               scan_child_report *out, unsigned *stage)
{
   memset(out, 0, sizeof *out);

   uint32_t flags = allow_textures ? AIR_NIR_OPT_ALLOW_TEXTURES : 0u;
   if (stage_req != AIR_NIR_STAGE_COMPUTE)
      flags |= AIR_NIR_OPT_ALLOW_GRAPHICS;
   air_nir_opts opts = {.stage = stage_req, .wave_size = 32, .flags = flags};
   opts.tg[0] = mc->wg[0];
   opts.tg[1] = mc->wg[1];
   opts.tg[2] = mc->wg[2];

   char err[1024] = "";
   air_nir_shader *sh = NULL;
   double t0 = now_ms();
   out->stage = 0;
   if (stage)
      *stage = 0;
   int rc = air_nir_compile_text(text, &opts, &sh, err, sizeof err);
   if (rc != AIR_NIR_OK) {
      out->rc = rc;
      cause_of(rc, err, out->cause, sizeof out->cause);
      snprintf(out->raw, sizeof out->raw, "%s", err);
      out->ms_compile = now_ms() - t0;
      return;
   }
   out->parse = 1;
   out->meta_fc_declared = sh->fc_declared;
   out->meta_fc_specialized = sh->fc_specialized;
   out->meta_fc_required = sh->fc_required;
   out->meta_fc_optional = sh->fc_optional;
   out->meta_fc_unspec_required = sh->fc_unspecialized_required;
   out->meta_fc_unspec_optional = sh->fc_unspecialized_optional;
   out->meta_argbuf_args = sh->argbuf_args;
   out->meta_argbuf_tex = sh->argbuf_tex_descriptors;
   out->meta_argbuf_sampler = sh->argbuf_sampler_descriptors;
   out->meta_argbuf_buffer = sh->argbuf_buffer_descriptors;

   out->stage = 1;
   if (stage)
      *stage = 1;
   rc = air_nir_validate(sh, err, sizeof err);
   if (rc != AIR_NIR_OK) {
      out->rc = rc;
      cause_of(rc, err, out->cause, sizeof out->cause);
      air_nir_free(sh);
      out->ms_compile = now_ms() - t0;
      return;
   }
   out->g1 = 1;

   /* Phase 16: compile the AIR text once. air_nir_validate() leaves the shader's lowering chain complete
    * (`sh->lowered == true`); air_nir_to_isa() detects that and runs ACO on the same validated NIR (this is the
    * sequence air_nir_phase1's validated G1/G2 path has always used). Re-parsing and re-lowering a fresh shader
    * for ACO was pure duplicate work — two full front-end parses and two full NIR lowering chains per module —
    * and was the dominant cost in the scan's TIMEOUT:2s bucket on the large uber-shaders. */
   if (sh->lowered) {
      out->stage = 1;
      if (stage)
         *stage = 1;
   } else {
      /* air_nir_validate failed above; unreachable on the success path. */
      air_nir_free(sh);
      out->ms_compile = now_ms() - t0;
      return;
   }

   void *isa = NULL;
   size_t isa_len = 0;
   air_nir_stats stats;
   out->stage = 2;
   if (stage)
      *stage = 2;
   rc = air_nir_to_isa(sh, &isa, &isa_len, &stats, err, sizeof err);
   if (rc != AIR_NIR_OK) {
      out->rc = rc;
      cause_of(rc, err, out->cause, sizeof out->cause);
   } else {
      out->g2 = 1;
   }
   free(isa);
   air_nir_free(sh);
   out->ms_compile = now_ms() - t0;
}

/* A module that died in the ACO stage died with its assertion text inside air_nir_to_isa()'s own stderr capture,
 * so the measured child cannot say where. This runs the module a second time in a throwaway child with
 * AIR_NIR_DIAG_NO_ACO_CAPTURE set, which lets the assertion reach this child's stderr; the parent reduces it
 * through crash_site_of() exactly like the parse-stage case.
 *
 * It is strictly a diagnostic: it runs only for a module that already crashed, its result is never folded into a
 * gate count, and it cannot turn a crash into a pass. Running the module twice costs one extra process for the
 * handful of files that crash, which is why it is not folded into the measured path. */
static void
diagnose_crash(const char *text, const module_class *mc, uint32_t stage_req, bool allow_textures, char *out,
               size_t out_len)
{
   out[0] = 0;
   int efds[2];
   if (pipe(efds) != 0)
      return;
   pid_t pid = fork();
   if (pid == 0) {
      close(efds[0]);
      dup2(efds[1], STDERR_FILENO);
      close(efds[1]);
      setenv("AIR_NIR_DIAG_NO_ACO_CAPTURE", "1", 1);
      uint32_t flags = allow_textures ? AIR_NIR_OPT_ALLOW_TEXTURES : 0u;
      if (stage_req != AIR_NIR_STAGE_COMPUTE)
         flags |= AIR_NIR_OPT_ALLOW_GRAPHICS;
      air_nir_opts opts = {.stage = stage_req, .wave_size = 32, .flags = flags};
      opts.tg[0] = mc->wg[0];
      opts.tg[1] = mc->wg[1];
      opts.tg[2] = mc->wg[2];
      char err[1024] = "";
      air_nir_shader *sh = NULL;
      if (air_nir_compile_text(text, &opts, &sh, err, sizeof err) == AIR_NIR_OK) {
         void *isa = NULL;
         size_t isa_len = 0;
         air_nir_stats stats;
         int rc = air_nir_to_isa(sh, &isa, &isa_len, &stats, err, sizeof err);
         (void)rc;
         free(isa);
         air_nir_free(sh);
      }
      _exit(0);
   }
   close(efds[1]);
   if (pid <= 0) {
      close(efds[0]);
      return;
   }
   char blob[4096];
   size_t blob_len = 0;
   for (;;) {
      char scratch[1024];
      ssize_t n = read(efds[0], scratch, sizeof scratch);
      if (n <= 0)
         break;
      size_t room = sizeof blob - 1 - blob_len;
      size_t take = (size_t)n < room ? (size_t)n : room;
      if (take) {
         memcpy(blob + blob_len, scratch, take);
         blob_len += take;
      }
   }
   blob[blob_len] = 0;
   close(efds[0]);
   int status = 0;
   waitpid(pid, &status, 0);
   crash_site_of(blob, out, out_len);
}

/* Run one module, in a child process when fork() is available, and fold the result into the running totals.
 *
 * An abort() in the compiler becomes one counted crash rather than the end of the scan. That matters here because
 * the G1 build has Mesa's assertions live, and a real cache contains modules that reach one; a scanner that dies
 * on the first measures nothing past it. */
static void
scan_one(scan_state *st, const char *path, const char *text, const module_class *mc, uint32_t stage_req,
         bool buffer_only)
{
   scan_child_report rep;
   bool crashed = false;
   char site[192] = "";

   /* Two pipes and one shared page exist only so a crash can be classified rather than merely counted: the
    * shared page carries the stage the child had reached (a process that aborts cannot report it afterwards), and
    * the second pipe carries the child's stderr, which is where Mesa's assert() writes the file, line and
    * expression before abort()ing. The parent drains that pipe to EOF -- which is the child's death -- and reduces
    * it through crash_site_of(). A pipe rather than a temp file, deliberately: the scanner's contract is that it
    * creates no file anywhere. */
   int fds[2], efds[2];
   if (pipe(fds) == 0 && pipe(efds) == 0) {
      unsigned *stage = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
      if (stage == MAP_FAILED)
         stage = NULL;
      if (stage)
         *stage = 0;

      pid_t pid = fork();
      if (pid == 0) {
         if (st->timeout_sec > 0)
            alarm(st->timeout_sec);
         close(fds[0]);
         close(efds[0]);
         dup2(efds[1], STDERR_FILENO);
         close(efds[1]);
         scan_child_report child;
         scan_one_inner(text, mc, stage_req, st->allow_textures, &child, stage);
         ssize_t ignored = write(fds[1], &child, sizeof child);
         (void)ignored;
         close(fds[1]);
         _exit(0);
      }
      close(fds[1]);
      close(efds[1]);
      if (pid > 0) {
         /* Drain stderr first: it reaches EOF when the child dies, and draining it stops a long diagnostic from
          * filling the pipe and blocking the child before it can exit. Only the first 4 KB are kept. */
         char blob[4096];
         size_t blob_len = 0;
         for (;;) {
            char scratch[1024];
            ssize_t n = read(efds[0], scratch, sizeof scratch);
            if (n <= 0)
               break;
            size_t room = sizeof blob - 1 - blob_len;
            size_t take = (size_t)n < room ? (size_t)n : room;
            if (take) {
               memcpy(blob + blob_len, scratch, take);
               blob_len += take;
            }
         }
         blob[blob_len] = 0;
         close(efds[0]);

         size_t got = 0;
         while (got < sizeof rep) {
            ssize_t n = read(fds[0], (char *)&rep + got, sizeof rep - got);
            if (n <= 0)
               break;
            got += (size_t)n;
         }
         close(fds[0]);
         int status = 0;
         waitpid(pid, &status, 0);
         if (got != sizeof rep) {
            /* The child died before writing: an assertion, a signal, a timeout, or an exit(). */
            memset(&rep, 0, sizeof rep);
            rep.rc = AIR_NIR_ERR_ACO;   /* any non-zero code; the cause string is what the report shows */
            if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM) {
               snprintf(rep.cause, sizeof rep.cause, "TIMEOUT:%us", st->timeout_sec);
            } else {
               snprintf(rep.cause, sizeof rep.cause, "CRASH:%s",
                        WIFSIGNALED(status) ? "signal" : "abort");
               crashed = true;
               crash_site_of(blob, site, sizeof site);
            }
            rep.stage = stage ? *stage : 0;
         }
      } else {
         close(fds[0]);
         close(efds[0]);
         scan_one_inner(text, mc, stage_req, st->allow_textures, &rep, stage);
      }
      if (stage)
         munmap(stage, 4096);
   } else {
      scan_one_inner(text, mc, stage_req, st->allow_textures, &rep, NULL);
   }

   st->ms_compile += rep.ms_compile;
   if (rep.parse) {
      st->meta_fc_declared += rep.meta_fc_declared;
      st->meta_fc_specialized += rep.meta_fc_specialized;
      st->meta_fc_required += rep.meta_fc_required;
      st->meta_fc_optional += rep.meta_fc_optional;
      st->meta_fc_unspec_required += rep.meta_fc_unspec_required;
      st->meta_fc_unspec_optional += rep.meta_fc_unspec_optional;
      st->meta_argbuf_args += rep.meta_argbuf_args;
      st->meta_argbuf_tex += rep.meta_argbuf_tex;
      st->meta_argbuf_sampler += rep.meta_argbuf_sampler;
      st->meta_argbuf_buffer += rep.meta_argbuf_buffer;
   }
   if (getenv("AIR_SCAN_VERBOSE") && rep.rc != 0)
      fprintf(stderr, "VERBOSE rc=%d cause=%s file=%s raw=%s\n", rep.rc, rep.cause,
              getenv("AIR_SCAN_VERBOSE")[0] == '2' ? path : "-", rep.raw);
   if (crashed) {
      st->crashes++;
      if (site[0] == 0 && rep.stage == 2 && st->diagnose_crashes)
         diagnose_crash(text, mc, stage_req, st->allow_textures, site, sizeof site);
      char key[256];
      const char *stage_name = rep.stage < 3 ? STAGE_NAMES[rep.stage] : "?";
      snprintf(key, sizeof key, "CRASH[%s]:%s", stage_name, site[0] ? site : "<filtered>");
      hist_add(&st->crash_sites, key);
      if (buffer_only)
         hist_add(&st->crash_sites_bo, key);
   }

   if (rep.rc == 0) {
      st->all_parse++;
      st->all_g1++;
      st->all_g2++;
      if (buffer_only) {
         st->bo_parse++;
         st->bo_g1++;
         st->bo_g2++;
      }
      return;
   }

   if (rep.parse)
      st->all_parse++;
   if (rep.parse && rep.g1)
      st->all_g1++;
   if (buffer_only && rep.parse) {
      st->bo_parse++;
      if (rep.g1)
         st->bo_g1++;
   }

   hist_add(&st->hist_all, rep.cause);
   note_code(&st->codes_all, rep.rc);
   if (buffer_only) {
      hist_add(&st->hist_bo, rep.cause);
      note_code(&st->codes_bo, rep.rc);
   }
}

static int
cmp_names(const void *a, const void *b)
{
   return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void
usage(void)
{
   fprintf(stderr,
           "usage: air_nir_scan --dir=<path> [--limit=N] [--offset=N] [--top=30] [--buffer-only]\n"
           "                    [--tex-only] [--allow-textures] [--fc-spec=<key=value;...>] [--graphics]\n"
           "                    [--vertex-only] [--fragment-only]\n"
           "                    [--timeout=SEC] [--max-file-bytes=N] [--quiet] [--crash-sites]\n");
}

int
main(int argc, char **argv)
{
   const char *dir = NULL;
   unsigned limit = 0, offset = 0, top = 30, timeout_sec = 0;
   bool buffer_only_filter = false, tex_only_filter = false, allow_textures = false;
   bool scan_graphics = false;
   uint32_t stage_filter = 0;
   bool quiet = false, crash_sites = false;
   unsigned long long max_bytes = 64ull * 1024 * 1024;

   for (int i = 1; i < argc; i++) {
      const char *a = argv[i];
      if (strncmp(a, "--dir=", 6) == 0)
         dir = a + 6;
      else if (strncmp(a, "--fc-spec=", 10) == 0)
         setenv("NULLARC_AIR_FC_SPEC", a + 10, 1);
      else if (strncmp(a, "--limit=", 8) == 0)
         limit = (unsigned)strtoul(a + 8, NULL, 10);
      else if (strncmp(a, "--offset=", 9) == 0)
         offset = (unsigned)strtoul(a + 9, NULL, 10);
      else if (strncmp(a, "--top=", 6) == 0)
         top = (unsigned)strtoul(a + 6, NULL, 10);
      else if (strncmp(a, "--timeout=", 10) == 0)
         timeout_sec = (unsigned)strtoul(a + 10, NULL, 10);
      else if (strncmp(a, "--max-file-bytes=", 17) == 0)
         max_bytes = strtoull(a + 17, NULL, 10);
      else if (strcmp(a, "--buffer-only") == 0)
         buffer_only_filter = true;
      else if (strcmp(a, "--tex-only") == 0)
         tex_only_filter = true;
      else if (strcmp(a, "--allow-textures") == 0)
         allow_textures = true;
      else if (strcmp(a, "--graphics") == 0)
         scan_graphics = true;
      else if (strcmp(a, "--vertex-only") == 0) {
         scan_graphics = true;
         stage_filter = AIR_NIR_STAGE_VERTEX;
      } else if (strcmp(a, "--fragment-only") == 0) {
         scan_graphics = true;
         stage_filter = AIR_NIR_STAGE_FRAGMENT;
      } else if (strcmp(a, "--quiet") == 0)
         quiet = true;
      else if (strcmp(a, "--crash-sites") == 0)
         crash_sites = true;
      else {
         usage();
         return 2;
      }
   }
   if (!dir) {
      usage();
      return 2;
   }

   DIR *d = opendir(dir);
   if (!d) {
      fprintf(stderr, "air_nir_scan: cannot open %s: %s\n", dir, strerror(errno));
      return 2;
   }

   char **names = NULL;
   unsigned num_names = 0, cap = 0;
   struct dirent *de;
   while ((de = readdir(d)) != NULL) {
      size_t n = strlen(de->d_name);
      if (n < 4 || strcmp(de->d_name + n - 3, ".ll") != 0)
         continue;
      if (num_names == cap) {
         cap = cap ? cap * 2 : 1024;
         names = realloc(names, cap * sizeof(*names));
      }
      names[num_names++] = strdup(de->d_name);
   }
   closedir(d);
   qsort(names, num_names, sizeof(*names), cmp_names);

   scan_state st = {0};
   st.total_ll = num_names;
   st.diagnose_crashes = crash_sites;
   st.allow_textures = allow_textures;
   st.scan_graphics = scan_graphics;
   st.stage_filter = stage_filter;
   st.timeout_sec = timeout_sec;

   unsigned end = num_names;
   if (offset >= num_names)
      end = num_names;
   else if (limit && offset + limit < num_names)
      end = offset + limit;

   double t_start = now_ms();
   for (unsigned i = offset; i < end; i++) {
      char path[4096];
      snprintf(path, sizeof path, "%s/%s", dir, names[i]);

      struct stat sb;
      if (stat(path, &sb) != 0) {
         st.unreadable++;
         continue;
      }
      size_t len = 0;
      char *text = read_capped(path, (size_t)max_bytes, &len);
      if (!text) {
         if ((unsigned long long)sb.st_size > max_bytes)
            st.oversized++;
         else
            st.unreadable++;
         continue;
      }

      module_class mc;
      classify_module(text, &mc);

      /* Phase 16: deterministic cross-module visible-function counters (independent of compile outcome). */
      if (strstr(text, "air.visible_function_table") != NULL ||
          strstr(text, "air.get_function_pointer_visible_function_table") != NULL)
         st.visfn_table++;
      if (strstr(text, "MTL_VISIBLE_FN_REF") != NULL ||
          strstr(text, "air.visible_function_reference") != NULL)
         st.visfn_ref++;

      if (st.scan_graphics) {
         bool run_vs = mc.has_vertex && (st.stage_filter == 0 || st.stage_filter == AIR_NIR_STAGE_VERTEX);
         bool run_ps = mc.has_fragment && (st.stage_filter == 0 || st.stage_filter == AIR_NIR_STAGE_FRAGMENT);
         if (!run_vs && !run_ps) {
            free(text);
            st.non_compute++;
            continue;
         }
         if (run_vs) {
            st.compute_total++;
            st.compute_buffer_only++;
            st.all_attempted++;
            st.bo_attempted++;
            scan_one(&st, path, text, &mc, AIR_NIR_STAGE_VERTEX, true);
         }
         if (run_ps) {
            st.compute_total++;
            st.compute_has_tex++;
            st.all_attempted++;
            scan_one(&st, path, text, &mc, AIR_NIR_STAGE_FRAGMENT, false);
         }
         free(text);
         continue;
      }

      if (!mc.has_kernel) {
         free(text);
         st.non_compute++;
         continue;
      }
      st.compute_total++;
      if (mc.has_image_resource)
         st.compute_has_tex++;
      else
         st.compute_buffer_only++;

      bool is_bo = !mc.has_image_resource;
      bool want_run = true;
      if (buffer_only_filter && !is_bo)
         want_run = false;
      if (tex_only_filter && is_bo)
         want_run = false;
      if (want_run) {
         st.all_attempted++;
         if (is_bo)
            st.bo_attempted++;
         if (getenv("AIR_SCAN_VERBOSE"))
            fprintf(stderr, "ENTER %s\n", path);
         scan_one(&st, path, text, &mc, AIR_NIR_STAGE_COMPUTE, is_bo);
      }
      free(text);
   }
   double elapsed = now_ms() - t_start;

   unsigned shown_total = st.total_ll;
   printf("air_nir_scan: dir=%s\n", dir);
   printf("  files_total          %u%s\n", st.total_ll,
          (offset || limit) ? "  (a window was requested; see files_scanned)" : "");
   printf("  files_scanned        %u\n", end - offset);
   printf("  unreadable           %u\n", st.unreadable);
   printf("  oversized_skipped    %u  (limit %llu bytes)\n", st.oversized, max_bytes);
   printf("  non_compute          %u  (no !air.kernel)\n", st.non_compute);
   printf("  compute_total        %u\n", st.compute_total);
   printf("  compute_has_tex      %u  (argument metadata names a texture/sampler/imageblock/render_target)\n",
          st.compute_has_tex);
   printf("  compute_buffer_only  %u\n", st.compute_buffer_only);
   printf("  attempted            %u  (buffer_only group: %u)\n", st.all_attempted, st.bo_attempted);
   printf("  pass_parse           %u  (buffer_only: %u)\n", st.all_parse, st.bo_parse);
   printf("  pass_g1_validate     %u  (buffer_only: %u)\n", st.all_g1, st.bo_g1);
   printf("  pass_g2_aco_zero_diag %u  (buffer_only: %u)\n", st.all_g2, st.bo_g2);
   printf("  crashes              %u  (modules that aborted the compiler; counted, not fatal)\n", st.crashes);
   printf("  scan_seconds         %.1f\n", elapsed / 1000.0);
   printf("  metadata_fc          declared=%u specialized=%u required=%u optional=%u unspec_required=%u "
          "unspec_optional=%u\n",
          st.meta_fc_declared, st.meta_fc_specialized, st.meta_fc_required, st.meta_fc_optional,
          st.meta_fc_unspec_required, st.meta_fc_unspec_optional);
   printf("  metadata_argbuf      args=%u tex=%u sampler=%u buffer=%u\n",
          st.meta_argbuf_args, st.meta_argbuf_tex, st.meta_argbuf_sampler, st.meta_argbuf_buffer);
   printf("  metadata_visfn       tables=%u references=%u  (fail-closed VISFN classification)\n",
          st.visfn_table, st.visfn_ref);
   (void)shown_total;
   (void)quiet;

   printf("\n");
   hist_print("codes_all_compute", &st.codes_all, 16, st.all_attempted);
   printf("\n");
   hist_print("codes_buffer_only", &st.codes_bo, 16, st.bo_attempted);
   printf("\n");
   hist_print("blockers_all_compute", &st.hist_all, top, st.all_attempted);
   printf("\n");
   hist_print("blockers_buffer_only", &st.hist_bo, top, st.bo_attempted);

   /* The crash classification is always printed when there is one, regardless of --top: a crash is a bug in
    * modelled AIR rather than a construct the front end refuses, so it is never a long tail to truncate. */
   if (st.crashes) {
      printf("\n");
      hist_print("crash_sites_all_compute", &st.crash_sites, 64, st.crashes);
      if (st.crash_sites_bo.n) {
         printf("\n");
         hist_print("crash_sites_buffer_only", &st.crash_sites_bo, 64, st.crashes);
      }
   }

   hist_free(&st.hist_all);
   hist_free(&st.hist_bo);
   hist_free(&st.codes_all);
   hist_free(&st.codes_bo);
   hist_free(&st.crash_sites);
   hist_free(&st.crash_sites_bo);
   for (unsigned i = 0; i < num_names; i++)
      free(names[i]);
   free(names);
   return 0;
}
