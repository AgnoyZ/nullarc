/*
 * Item 408 AIR front-end ownership probe (test-only, offline).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * Exercises air_nir_compile_text on success, early/late rejection,
 * alternating success/rejection and post-return validation/lowering/ACO.
 * It contains only hand-written test fixtures and never opens a device.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nir.h"
#include "air_nir_abi.h"
#include "air_nir_internal.h"

static unsigned long long fnv1a64(const uint8_t *p, size_t n)
{
   unsigned long long h = 14695981039346656037ull;
   for (size_t i = 0; i < n; i++) {
      h ^= p[i];
      h *= 1099511628211ull;
   }
   return h;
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

/* Deterministic post-return noise to expose dangling references under ASAN. */
static int churn_memory(unsigned seed)
{
   for (unsigned i = 0; i < 32u; i++) {
      size_t sz = 4096u + ((seed + i) * 997u) % 65536u;
      unsigned char *p = (unsigned char *)malloc(sz);
      if (!p) return 0;
      for (size_t k = 0; k < sz; k += 61u)
         p[k] = (unsigned char)(seed + i + k);
      free(p);
   }
   return 1;
}

static void fill_opts(air_nir_opts *opts)
{
   memset(opts, 0, sizeof *opts);
   opts->stage = AIR_NIR_STAGE_FRAGMENT;
   opts->wave_size = 32u;
   opts->flags = AIR_NIR_OPT_ALLOW_GRAPHICS;
}

static int compile_full(const char *ll, unsigned call, char *err, size_t err_len,
                        size_t *out_len, unsigned long long *out_fnv, int quiet)
{
   air_nir_opts opts;
   fill_opts(&opts);
   air_nir_shader *sh = NULL;
   int rc = air_nir_compile_text(ll, &opts, &sh, err, err_len);
   if (rc != 0 || !sh || !sh->nir) {
      if (!quiet)
         printf("CALL %u rc=%d sh=%s err=%s\n", call, rc, sh ? "nonnull" : "null", err);
      if (sh) air_nir_free(sh);
      return 1;
   }
   if (!sh->nir->options) {
      if (!quiet)
         printf("CALL %u rc=0 options_nonnull=0\n", call);
      air_nir_free(sh);
      return 1;
   }
   if (!churn_memory(call + 17u)) {
      if (!quiet)
         printf("CALL %u churn_failed\n", call);
      air_nir_free(sh);
      return 1;
   }
   nir_validate_shader(sh->nir, "item408 post-return pre-lower");
   int lrc = air_nir_lower(sh, 0u, 0u, NULL, NULL, err, err_len);
   if (lrc != 0) {
      if (!quiet)
         printf("CALL %u lower_rc=%d err=%s\n", call, lrc, err);
      air_nir_free(sh);
      return 1;
   }
   nir_validate_shader(sh->nir, "item408 post-return post-lower");
   void *isa = NULL;
   size_t isa_len = 0;
   air_nir_stats st;
   memset(&st, 0, sizeof st);
   int arc = air_nir_to_isa(sh, &isa, &isa_len, &st, err, err_len);
   if (arc != 0 || !isa || isa_len < 4u ||
       ((const uint32_t *)isa)[isa_len / 4u - 1u] != 0xBFB00000u) {
      if (!quiet)
         printf("CALL %u aco_rc=%d isa_len=%zu err=%s\n", call, arc, isa_len, err);
      free(isa);
      air_nir_free(sh);
      return 1;
   }
   unsigned long long fnv = fnv1a64((const uint8_t *)isa, isa_len);
   if (out_len) *out_len = isa_len;
   if (out_fnv) *out_fnv = fnv;
   if (!quiet)
      printf("CALL %u rc=0 options_nonnull=1 isa_bytes=%zu last=%08x fnv=%016llx\n",
             call, isa_len, ((const uint32_t *)isa)[isa_len / 4u - 1u], fnv);
   free(isa);
   air_nir_free(sh);
   return 0;
}

static int compile_reject(const char *ll, unsigned call, char *err, size_t err_len, int quiet)
{
   air_nir_opts opts;
   fill_opts(&opts);
   air_nir_shader *sh = NULL;
   int rc = air_nir_compile_text(ll, &opts, &sh, err, err_len);
   if (rc == 0 || sh != NULL) {
      if (!quiet)
         printf("REJECT %u failed rc=%d sh=%s\n", call, rc, sh ? "nonnull" : "null");
      if (sh) air_nir_free(sh);
      return 1;
   }
   if (!quiet)
      printf("REJECT %u rc=%d sh=null err=%s\n", call, rc, err);
   return 0;
}

int main(int argc, char **argv)
{
   if (argc < 3) {
      fprintf(stderr, "usage: %s <full|reject|alternate> <fixture> [fixture2/cycles]\n", argv[0]);
      return 64;
   }
   const char *mode = argv[1];
   char *ll = read_file(argv[2]);
   if (!ll) {
      fprintf(stderr, "cannot read %s\n", argv[2]);
      return 66;
   }
   char err[1024] = "";
   int bad = 0;
   if (strcmp(mode, "full") == 0) {
      unsigned repeat = argc > 3 ? (unsigned)atoi(argv[3]) : 1u;
      if (repeat < 1u || repeat > 4u) { free(ll); return 65; }
      for (unsigned i = 0; i < repeat; i++)
         bad |= compile_full(ll, i, err, sizeof err, NULL, NULL, 0);
   } else if (strcmp(mode, "reject") == 0) {
      unsigned repeat = argc > 3 ? (unsigned)atoi(argv[3]) : 1u;
      if (repeat < 1u || repeat > 4u) { free(ll); return 65; }
      for (unsigned i = 0; i < repeat; i++)
         bad |= compile_reject(ll, i, err, sizeof err, 0);
   } else if (strcmp(mode, "alternate") == 0) {
      if (argc != 5) { free(ll); return 64; }
      char *bad_ll = read_file(argv[3]);
      unsigned cycles = (unsigned)atoi(argv[4]);
      if (!bad_ll || cycles < 1u || cycles > 4u) {
         free(bad_ll); free(ll); return 66;
      }
      size_t first_len = 0;
      unsigned long long first_fnv = 0;
      for (unsigned i = 0; i < cycles; i++) {
         size_t len = 0;
         unsigned long long fnv = 0;
         if (compile_full(ll, i, err, sizeof err, &len, &fnv, 0)) {
            bad = 1;
            continue;
         }
         if (i == 0u) { first_len = len; first_fnv = fnv; }
         else if (len != first_len || fnv != first_fnv) {
            printf("ALTERNATE_DRIFT cycle=%u len=%zu fnv=%016llx first_len=%zu first_fnv=%016llx\n",
                   i, len, fnv, first_len, first_fnv);
            bad = 1;
         }
         if (compile_reject(bad_ll, i, err, sizeof err, 0))
            bad = 1;
      }
      free(bad_ll);
   } else {
      free(ll);
      return 64;
   }
   free(ll);
   printf("OWNERSHIP_RESULT %s\n", bad ? "FAIL" : "OK");
   return bad ? 1 : 0;
}
