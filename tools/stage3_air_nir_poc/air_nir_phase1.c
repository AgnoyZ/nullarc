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
   double ms;
} result;

static result
compile_one(const char *ll, unsigned tg0, unsigned tg1, unsigned tg2)
{
   result r = {0};
   air_nir_opts opts = {.stage = 1, .wave_size = 32, .tg = {tg0, tg1, tg2}, .flags = 0};

   air_nir_shader *sh = NULL;
   r.rc = air_nir_compile_text(ll, &opts, &sh, r.err, sizeof r.err);
   if (r.rc != AIR_NIR_OK)
      return r;

   /* G1: validate on the built NIR and after every lowering step. */
   r.rc = air_nir_validate(sh, r.err, sizeof r.err);
   if (r.rc != AIR_NIR_OK) {
      air_nir_free(sh);
      return r;
   }

   /* G2: the timed call is the ACO compile; the validation above is not part of the cold-compile measurement. */
   struct timespec t0, t1;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   r.rc = air_nir_to_isa(sh, (void **)&r.isa, &r.isa_len, &r.stats, r.err, sizeof r.err);
   clock_gettime(CLOCK_MONOTONIC, &t1);
   r.ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;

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
   printf("G2 %-18s rsrc=%08X/%08X/%08X wave_size=%u exec_size=%u\n", label, s->rsrc1, s->rsrc2, s->rsrc3,
          s->wave_size, s->exec_size);
   printf("G2 %-18s barrier=%u lds_ops=%u global_mem=%u store=%u\n", label, s->has_barrier, s->has_lds,
          s->has_global_mem, s->has_store);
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
           "usage: air_nir_phase1 [--fixture=<path.ll>] [--tg=N,M,K] [--all] [--repeat=N]\n"
           "                      [--dump-isa] [--list-passes] [--quiet]\n");
}

int
main(int argc, char **argv)
{
   const char *fixture_path = NULL;
   unsigned tg[3] = {64, 1, 1};
   bool all = false, dump_isa = false, list = false, quiet = false;
   unsigned repeat = 1;

   for (int i = 1; i < argc; i++) {
      const char *a = argv[i];
      if (strncmp(a, "--fixture=", 10) == 0) {
         fixture_path = a + 10;
      } else if (strncmp(a, "--tg=", 5) == 0) {
         unsigned x = 1, y = 1, z = 1;
         if (sscanf(a + 5, "%u,%u,%u", &x, &y, &z) < 1) {
            fprintf(stderr, "air_nir_phase1: --tg expects N,M,K\n");
            return 2;
         }
         tg[0] = x; tg[1] = y; tg[2] = z;
      } else if (strcmp(a, "--all") == 0) {
         all = true;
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
      printf("structurize\n");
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
         result r = compile_one(ll, fx->tg[0], fx->tg[1], fx->tg[2]);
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
   result warm = compile_one(ll, tg[0], tg[1], tg[2]);
   if (warm.rc != AIR_NIR_OK) {
      printf("G2 %-18s FAIL rc=%d %s\n", fixture_path, warm.rc, warm.err);
      free(warm.isa);
      free(ll);
      return 1;
   }
   free(warm.isa);

measured:;
   double *times = repeat > 1 ? calloc(repeat, sizeof(double)) : NULL;
   result last = {0};
   for (unsigned i = 0; i < repeat; i++) {
      result r = compile_one(ll, tg[0], tg[1], tg[2]);
      if (r.rc != AIR_NIR_OK) {
         printf("G2 %-18s FAIL rc=%d %s\n", fixture_path, r.rc, r.err);
         free(r.isa);
         free(times);
         free(ll);
         return 1;
      }
      if (times)
         times[i] = r.ms;
      free(last.isa);
      last = r;
   }
   free(ll);

   print_stats(fixture_path, &last);
   if (dump_isa)
      print_isa(&last);
   if (times) {
      qsort(times, repeat, sizeof(double), cmp_double);
      double sum = 0;
      for (unsigned i = 0; i < repeat; i++)
         sum += times[i];
      printf("G4 %-18s runs=%u median=%.3fms p10=%.3fms p90=%.3fms mean=%.3fms\n", fixture_path, repeat,
             times[repeat / 2], times[repeat / 10], times[(repeat * 9) / 10], sum / repeat);
      free(times);
   } else {
      printf("G4 %-18s ms=%.3f\n", fixture_path, last.ms);
   }
   free(last.isa);
   return 0;
}
