/*
 * Item 408 partial-allocation-failure sweep probe (test-only, offline).
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nir.h"
#include "air_nir_abi.h"
#include "air_nir_internal.h"

extern void item408_alloc_reset(unsigned long long fail_at);
extern unsigned long long item408_alloc_calls(void);
extern unsigned long long item408_alloc_failures(void);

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

static int run_once(const char *ll, unsigned long long fail_at,
                    int *out_rc, int *out_sh_null)
{
   air_nir_opts opts;
   memset(&opts, 0, sizeof opts);
   opts.stage = AIR_NIR_STAGE_FRAGMENT;
   opts.wave_size = 32u;
   opts.flags = AIR_NIR_OPT_ALLOW_GRAPHICS;
   item408_alloc_reset(fail_at);
   char err[512] = "";
   air_nir_shader *sh = NULL;
   int rc = air_nir_compile_text(ll, &opts, &sh, err, sizeof err);
   *out_rc = rc;
   *out_sh_null = (sh == NULL);
   if (sh) air_nir_free(sh);
   return 0;
}

int main(int argc, char **argv)
{
   if (argc != 2) {
      fprintf(stderr, "usage: %s <fixture.ll>\n", argv[0]);
      return 64;
   }
   char *ll = read_file(argv[1]);
   if (!ll) return 66;
   int rc = 0, sh_null = 1;
   run_once(ll, 0ull, &rc, &sh_null);
   unsigned long long total = item408_alloc_calls();
   printf("OOM_BASELINE fail_at=0 calls=%llu rc=%d sh_null=%d\n", total, rc, sh_null);
   if (rc != 0 || sh_null) {
      printf("OOM_RESULT FAIL baseline_failed\n");
      free(ll);
      return 1;
   }
   int bad = 0;
   for (unsigned long long n = 1ull; n <= total; n++) {
      rc = 0; sh_null = 1;
      run_once(ll, n, &rc, &sh_null);
      unsigned long long calls = item408_alloc_calls();
      unsigned long long fails = item408_alloc_failures();
      printf("OOM fail_at=%llu calls=%llu failures=%llu rc=%d sh_null=%d\n",
             n, calls, fails, rc, sh_null);
      if (fails != 1ull) {
         printf("OOM_INVALID fail_at=%llu failures=%llu\n", n, fails);
         bad = 1;
      }
      if (rc == 0 && sh_null) {
         printf("OOM_INVALID fail_at=%llu rc0_null_shader\n", n);
         bad = 1;
      }
      if (rc != 0 && !sh_null) {
         printf("OOM_INVALID fail_at=%llu err_nonnull_shader\n", n);
         bad = 1;
      }
   }
   free(ll);
   printf("OOM_RESULT %s total=%llu\n", bad ? "FAIL" : "OK", total);
   return bad ? 1 : 0;
}
