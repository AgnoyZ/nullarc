/*
 * air_nir_phase1.c - Stage 3 Phase 1 harness: compile the three AIR fixtures through the narrow ABI and print the
 * G1/G2/G3 evidence.
 *
 * Host-only. It links libnir, libaco and the compiler half of libamd_common statically, opens no IOKit service,
 * creates no Vulkan device, allocates no BO and submits no command. GPU submission count for this work is 0.
 *
 * Usage:
 *   air_nir_phase1 --fixture=<path.ll> --tg=64,1,1 [--json] [--dump-nir] [--passes] [--repeat=N] [--quiet]
 *   air_nir_phase1 --all [--json]           run the three Phase 1 fixtures at their declared shapes
 *   air_nir_phase1 --list-passes            print the lowering chain
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "air_nir_abi.h"
#include "air_nir_internal.h"

/* ---- reading a fixture ---------------------------------------------------------------------------------- */

static char *
read_file(const char *path)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   char *buf = malloc((size_t)n + 1);
   if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
      free(buf);
      buf = NULL;
   }
   if (buf)
      buf[n] = 0;
   fclose(f);
   return buf;
}

/* ---- one compile ---------------------------------------------------------------------------------------- */

typedef struct {
   int rc;
   char err[1024];
   air_nir_stats stats;
   unsigned char *isa;
   size_t isa_len;
   /* G4's two phases, measured separately so the report can say what each costs:
    *   parse_ms      air_nir_compile_text(): the AIR text front end
    *   lower_aco_ms  air_nir_to_isa(): the whole NIR lowering chain plus aco_compile_shader() */
   double parse_ms;
   double lower_aco_ms;
   char meta[256];
} result;

static double
ms_between(const struct timespec *a, const struct timespec *b)
{
   return (double)(b->tv_sec - a->tv_sec) * 1000.0 + (double)(b->tv_nsec - a->tv_nsec) / 1e6;
}

/*
 * Compile one fixture.
 *
 * `run_validate` selects whether G1 runs. It must be true for the G1/G2 evidence and false for the G4 timing
 * loop, and the reason is a real bug this parameter exists to prevent: air_nir_validate() runs the lowering chain
 * and leaves sh->lowered set, so a timed air_nir_to_isa() on the same shader would skip the chain entirely and
 * measure ACO alone. A timed run therefore always builds a fresh, un-lowered shader and lets air_nir_to_isa()
 * do the lowering it is being timed for.
 */
static uint32_t g_opts_flags = 0;
static uint32_t g_opts_stage = AIR_NIR_STAGE_COMPUTE;

static result
compile_one(const char *ll, unsigned tg0, unsigned tg1, unsigned tg2, bool run_validate)
{
   result r = {0};
   air_nir_opts opts = {.stage = g_opts_stage, .wave_size = 32, .tg = {tg0, tg1, tg2}, .flags = g_opts_flags};

   air_nir_shader *sh = NULL;
   struct timespec p0, p1, l0, l1;
   clock_gettime(CLOCK_MONOTONIC, &p0);
   r.rc = air_nir_compile_text(ll, &opts, &sh, r.err, sizeof r.err);
   clock_gettime(CLOCK_MONOTONIC, &p1);
   r.parse_ms = ms_between(&p0, &p1);
   if (r.rc != AIR_NIR_OK)
      return r;
   air_nir_metadata_summary(sh, r.meta, sizeof r.meta);

   if (run_validate) {
      /* G1: validate on the built NIR and after every lowering step. This consumes the lowering chain, so the
       * timed call below is not meaningful for this shader; callers that time pass run_validate = false. */
      r.rc = air_nir_validate(sh, r.err, sizeof r.err);
      if (r.rc != AIR_NIR_OK) {
         air_nir_free(sh);
         return r;
      }
   }

   /* G2/G4: the lowering chain plus ACO, on a shader whose lowering has not already been done. */
   clock_gettime(CLOCK_MONOTONIC, &l0);
   r.rc = air_nir_to_isa(sh, (void **)&r.isa, &r.isa_len, &r.stats, r.err, sizeof r.err);
   clock_gettime(CLOCK_MONOTONIC, &l1);
   r.lower_aco_ms = ms_between(&l0, &l1);

   air_nir_free(sh);
   return r;
}

static int
cmp_double(const void *a, const void *b)
{
   double x = *(const double *)a, y = *(const double *)b;
   return x < y ? -1 : x > y ? 1 : 0;
}

/* ---- reporting ------------------------------------------------------------------------------------------ */

static void
print_stats(const char *label, const result *r)
{
   const air_nir_stats *s = &r->stats;
   printf("G2 %-18s PASS insn=%u vgprs=%u sgprs=%u lds=%u user_sgpr=%u scratch=%u\n", label,
          s->instructions, s->vgprs, s->sgprs, s->lds_bytes, s->user_sgpr, s->scratch_bytes_per_wave);
   if (s->stage == AIR_NIR_STAGE_VERTEX) {
      printf("G2 %-18s rsrc=%08X/%08X/%08X/%08X wave_size=%u exec_size=%u\n", label, s->rsrc1, s->rsrc2,
             s->rsrc3, s->rsrc4, s->wave_size, s->exec_size);
      printf("G2 %-18s vs_out_cfg=%08X pos_fmt=%08X pa_cl_vs_out=%08X params=%u attr_ring=%u\n", label,
             s->spi_vs_out_config, s->spi_shader_pos_format, s->pa_cl_vs_out_cntl,
             s->vs_param_exports, s->vs_has_attr_ring);
   } else if (s->stage == AIR_NIR_STAGE_FRAGMENT) {
      printf("G2 %-18s rsrc=%08X/%08X/%08X/%08X wave_size=%u exec_size=%u\n", label, s->rsrc1, s->rsrc2,
             s->rsrc3, s->rsrc4, s->wave_size, s->exec_size);
      printf("G2 %-18s ps_in_ena=%08X ps_in_addr=%08X ps_in_ctrl=%08X col_fmt=%08X cb_mask=%08X baryc=%08X db_ctrl=%08X interp=%u discard=%u tex=%u\n",
             label, s->spi_ps_input_ena, s->spi_ps_input_addr, s->spi_ps_in_control,
             s->spi_shader_col_format, s->cb_shader_mask, s->spi_baryc_cntl, s->db_shader_control,
             s->n_ps_input_cntl, s->has_discard, s->has_textures);
   } else {
      printf("G2 %-18s rsrc=%08X/%08X/%08X wave_size=%u exec_size=%u\n", label, s->rsrc1, s->rsrc2, s->rsrc3,
             s->wave_size, s->exec_size);
      printf("G2 %-18s barrier=%u lds_ops=%u global_mem=%u store=%u\n", label, s->has_barrier, s->has_lds,
             s->has_global_mem, s->has_store);
   }
   if (r->meta[0])
      printf("meta %-17s %s\n", label, r->meta);
}

static void
print_isa(const result *r)
{
   const uint32_t *code = (const uint32_t *)r->isa;
   unsigned n = (unsigned)(r->isa_len / 4);
   printf("---- ISA (%u dwords) ----\n", n);
   for (unsigned i = 0; i < n; i++)
      printf("0x%08X%s", code[i], (i % 6 == 5) ? ",\n" : ", ");
   printf("\n");
}

/* ---- the three fixtures --------------------------------------------------------------------------------- */

typedef struct {
   const char *name;
   const char *path;
   unsigned tg[3];
} fixture;

static const fixture FIXTURES[] = {
   {"vecadd", "tests/fixtures/stage3_air/vecadd.ll", {64, 1, 1}},
   {"simdgroup_reduce", "tests/fixtures/stage3_air/simdgroup_reduce.ll", {64, 1, 1}},
   {"simdgroup_reduce", "tests/fixtures/stage3_air/simdgroup_reduce.ll", {48, 1, 1}},
   {"ptr_phi_store", "tests/fixtures/stage3_air/ptr_phi_store.ll", {64, 1, 1}},
};

static void
usage(void)
{
   fprintf(stderr,
           "usage: air_nir_phase1 [--fixture=<path.ll>] [--tg=N,M,K] [--stage=compute|vertex|fragment]\n"
           "                      [--allow-graphics] [--allow-textures] [--fc-spec=<key=value;...>]\n"
           "                      [--all] [--repeat=N] [--dump-isa] [--list-passes] [--quiet]\n");
}

int
main(int argc, char **argv)
{
   const char *fixture_path = NULL;
   unsigned tg[3] = {64, 1, 1};
   bool all = false, dump_isa = false, list = false, quiet = false;
   g_opts_flags = 0;
   g_opts_stage = AIR_NIR_STAGE_COMPUTE;
   unsigned repeat = 1;

   for (int i = 1; i < argc; i++) {
      const char *a = argv[i];
      if (strncmp(a, "--fixture=", 10) == 0) {
         fixture_path = a + 10;
      } else if (strncmp(a, "--fc-spec=", 10) == 0) {
         setenv("NULLARC_AIR_FC_SPEC", a + 10, 1);
      } else if (strncmp(a, "--tg=", 5) == 0) {
         unsigned x = 1, y = 1, z = 1;
         if (sscanf(a + 5, "%u,%u,%u", &x, &y, &z) < 1) {
            fprintf(stderr, "air_nir_phase1: --tg expects N,M,K\n");
            return 2;
         }
         tg[0] = x; tg[1] = y; tg[2] = z;
      } else if (strncmp(a, "--stage=", 8) == 0) {
         const char *st = a + 8;
         if (strcmp(st, "compute") == 0)
            g_opts_stage = AIR_NIR_STAGE_COMPUTE;
         else if (strcmp(st, "vertex") == 0)
            g_opts_stage = AIR_NIR_STAGE_VERTEX;
         else if (strcmp(st, "fragment") == 0)
            g_opts_stage = AIR_NIR_STAGE_FRAGMENT;
         else {
            fprintf(stderr, "air_nir_phase1: unknown --stage=%s\n", st);
            return 2;
         }
      } else if (strcmp(a, "--all") == 0) {
         all = true;
      } else if (strcmp(a, "--allow-textures") == 0) {
         g_opts_flags |= AIR_NIR_OPT_ALLOW_TEXTURES;
      } else if (strcmp(a, "--allow-graphics") == 0) {
         g_opts_flags |= AIR_NIR_OPT_ALLOW_GRAPHICS;
      } else if (strcmp(a, "--dump-isa") == 0) {
         dump_isa = true;
      } else if (strcmp(a, "--list-passes") == 0) {
         list = true;
      } else if (strcmp(a, "--quiet") == 0) {
         quiet = true;
      } else if (strncmp(a, "--repeat=", 9) == 0) {
         repeat = (unsigned)strtoul(a + 9, NULL, 10);
         if (repeat == 0)
            repeat = 1;
      } else {
         usage();
         return 2;
      }
   }

   if (list) {
      for (unsigned i = 0; i < air_nir_num_passes(); i++)
         printf("%s\n", air_nir_pass_name(i));
      return 0;
   }

   if (!all && !fixture_path) {
      usage();
      return 2;
   }

   int failures = 0;

   if (all) {
      for (unsigned i = 0; i < sizeof(FIXTURES) / sizeof(FIXTURES[0]); i++) {
         const fixture *fx = &FIXTURES[i];
         char *ll = read_file(fx->path);
         if (!ll) {
            fprintf(stderr, "G2 %-18s FAIL cannot read %s\n", fx->name, fx->path);
            failures++;
            continue;
         }
         char label[64];
         snprintf(label, sizeof label, "%s@%ux%ux%u", fx->name, fx->tg[0], fx->tg[1], fx->tg[2]);
         result r = compile_one(ll, fx->tg[0], fx->tg[1], fx->tg[2], /*run_validate=*/true);
         free(ll);
         if (r.rc != AIR_NIR_OK) {
            printf("G2 %-18s FAIL rc=%d %s\n", label, r.rc, r.err);
            failures++;
            free(r.isa);
            continue;
         }
         if (!quiet)
            print_stats(label, &r);
         if (dump_isa)
            print_isa(&r);
         free(r.isa);
      }
      return failures ? 1 : 0;
   }

   char *ll = read_file(fixture_path);
   if (!ll) {
      fprintf(stderr, "air_nir_phase1: cannot read %s\n", fixture_path);
      return 2;
   }

   /* One warm run so a --repeat measurement is not dominated by the first-touch page faults of the Mesa
    * libraries, then the measured runs. */
   if (getenv("AIR_NIR_NOWARM"))
      goto measured;
   result warm = compile_one(ll, tg[0], tg[1], tg[2], /*run_validate=*/true);
   if (warm.rc != AIR_NIR_OK) {
      printf("G2 %-18s FAIL rc=%d %s\n", fixture_path, warm.rc, warm.err);
      free(warm.isa);
      free(ll);
      return 1;
   }
   free(warm.isa);

measured:;
   /* Every timed iteration builds a fresh, un-lowered shader (run_validate = false). That is what makes the
    * lower_aco_ms column include the whole NIR lowering chain: air_nir_validate() would have set sh->lowered and
    * air_nir_to_isa() would then skip straight to ACO. */
   double *parse_t = repeat > 1 ? calloc(repeat, sizeof(double)) : NULL;
   double *lower_t = repeat > 1 ? calloc(repeat, sizeof(double)) : NULL;
   result last = {0};
   for (unsigned i = 0; i < repeat; i++) {
      result r = compile_one(ll, tg[0], tg[1], tg[2], /*run_validate=*/false);
      if (r.rc != AIR_NIR_OK) {
         printf("G2 %-18s FAIL rc=%d %s\n", fixture_path, r.rc, r.err);
         free(r.isa);
         free(parse_t);
         free(lower_t);
         free(ll);
         return 1;
      }
      if (parse_t) {
         parse_t[i] = r.parse_ms;
         lower_t[i] = r.lower_aco_ms;
      }
      free(last.isa);
      last = r;
   }
   free(ll);

   print_stats(fixture_path, &last);
   if (dump_isa)
      print_isa(&last);
   if (parse_t) {
      /* Median and the 10th/90th percentile of each phase, plus the total. A percentile over a phase is only
       * meaningful because both arrays are sorted independently; the total is reported as the median of the
       * phase medians' sum only when the two are measured in the same iteration, which they are, so the median
       * of (parse + lower) is computed from the per-iteration sums. */
      double *total_t = calloc(repeat, sizeof(double));
      for (unsigned i = 0; i < repeat; i++)
         total_t[i] = parse_t[i] + lower_t[i];
      qsort(parse_t, repeat, sizeof(double), cmp_double);
      qsort(lower_t, repeat, sizeof(double), cmp_double);
      qsort(total_t, repeat, sizeof(double), cmp_double);
      double psum = 0, lsum = 0, tsum = 0;
      for (unsigned i = 0; i < repeat; i++) {
         psum += parse_t[i];
         lsum += lower_t[i];
         tsum += total_t[i];
      }
      printf("G4 %-18s runs=%u total_median=%.3fms total_p10=%.3fms total_p90=%.3fms total_mean=%.3fms\n",
             fixture_path, repeat, total_t[repeat / 2], total_t[repeat / 10],
             total_t[(repeat * 9) / 10], tsum / repeat);
      printf("G4 %-18s parse_median=%.3fms lower+aco_median=%.3fms (parse_mean=%.3fms lower+aco_mean=%.3fms)\n",
             fixture_path, parse_t[repeat / 2], lower_t[repeat / 2], psum / repeat, lsum / repeat);
      free(total_t);
      free(parse_t);
      free(lower_t);
   } else {
      printf("G4 %-18s parse=%.3fms lower+aco=%.3fms total=%.3fms\n", fixture_path, last.parse_ms,
             last.lower_aco_ms, last.parse_ms + last.lower_aco_ms);
   }
   free(last.isa);
   return 0;
}
