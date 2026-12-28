/*
 * Item 408 test-only allocation wrapper for partial-allocation failure
 * sweeps. Compiled only into the dedicated OOM probe; the frontend source is
 * built with -Dmalloc=item408_malloc etc. for that probe.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

static unsigned long long g_calls;
static unsigned long long g_fail_at;
static unsigned long long g_failures;

void item408_alloc_reset(unsigned long long fail_at)
{
   g_calls = 0;
   g_fail_at = fail_at;
   g_failures = 0;
}

unsigned long long item408_alloc_calls(void) { return g_calls; }
unsigned long long item408_alloc_failures(void) { return g_failures; }

static int fail_now(void)
{
   g_calls++;
   if (g_fail_at != 0ull && g_calls == g_fail_at) {
      g_failures++;
      errno = ENOMEM;
      return 1;
   }
   return 0;
}

void *item408_malloc(size_t size)
{
   if (fail_now()) return NULL;
   return malloc(size);
}

void *item408_calloc(size_t n, size_t size)
{
   if (fail_now()) return NULL;
   return calloc(n, size);
}

void *item408_realloc(void *ptr, size_t size)
{
   if (fail_now()) return NULL;
   return realloc(ptr, size);
}

char *item408_strdup(const char *s)
{
   if (fail_now()) return NULL;
   size_t n = strlen(s) + 1u;
   char *p = (char *)malloc(n);
   if (!p) return NULL;
   memcpy(p, s, n);
   return p;
}
