/*
 * test_nmplugin_nvlog_stack.c -- offline ASan/UBSan constrained-stack test for
 * the production nvlog body (Item 210 / upstream Issue #57).
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * The test compiles the exact NVMTL_NVLOG_BODY used by src/nmplugin/NVMTLDevice.m
 * and drives it from pthreads with an explicitly small (64 KiB) stack.  It
 * covers short, boundary (255/256 bytes), oversized (>8 KiB) and concurrent
 * calls plus re-entrancy from inside the emitter.  No device, no Metal, no
 * Vulkan, no GPU and no sysctl are touched.
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#define NVMTL_RELEASE 0

static _Atomic unsigned long g_emitted;
static __thread int g_reenter_armed;
static __thread unsigned long g_thread_calls;

void nvlog(const char *fmt, ...);

/* Keep the non-release file sink inert in the test (no log file is written). */
const char *nvmtl_log_path(void) { return "/dev/null"; }

static int nvlog_dropped(const char *fmt, uint64_t *rep)
{
    (void)fmt;
    if (rep) *rep = 0;
    return 0;
}

static void test_syslog(int priority, const char *format, ...)
{
    (void)priority;
    (void)format;
    atomic_fetch_add(&g_emitted, 1);
    /* Re-entrancy: an emitter may itself log.  The guard must drop the nested
     * call rather than recurse until the stack is gone. */
    if (g_reenter_armed) {
        g_reenter_armed = 0;
        nvlog("reentrant nested call from the emitter");
    }
}

#define syslog test_syslog
#include "nvmtl_nvlog_safe.h"

void nvlog(const char *fmt, ...)
{
    uint64_t rep;
    if (nvlog_dropped(fmt, &rep)) return;
    NVMTL_NVLOG_BODY;
}

#define THREAD_STACK_BYTES (64u * 1024u)
#define THREADS 8
#define ITERS   2000

static char g_boundary255[256];
static char g_boundary256[257];
static char g_big[9000];

static void *worker(void *arg)
{
    const unsigned id = (unsigned)(uintptr_t)arg;
    for (unsigned i = 0; i < ITERS; i++) {
        nvlog("worker %u short line %u", id, i);
        if ((i % 50) == 0) nvlog("boundary255 %s", g_boundary255);
        if ((i % 100) == 0) nvlog("boundary256 %s", g_boundary256);
        if ((i % 200) == 0) nvlog("oversize %s", g_big);
        g_thread_calls++;
    }
    return NULL;
}

static int check(int ok, const char *what)
{
    if (!ok) fprintf(stderr, "FAIL: %s\n", what);
    return ok ? 0 : 1;
}

int main(void)
{
    memset(g_boundary255, 'a', sizeof g_boundary255 - 1);
    g_boundary255[sizeof g_boundary255 - 1] = '\0';
    memset(g_boundary256, 'b', sizeof g_boundary256 - 1);
    g_boundary256[sizeof g_boundary256 - 1] = '\0';
    memset(g_big, 'Z', sizeof g_big - 1);
    g_big[sizeof g_big - 1] = '\0';

    int failures = 0;

    /* 1. Short and oversized calls on the main thread. */
    {
        const unsigned long before = atomic_load(&g_emitted);
        nvlog("short");
        failures += check(atomic_load(&g_emitted) == before + 1, "short call not emitted");
        nvlog("boundary255 %s", g_boundary255);
        failures += check(atomic_load(&g_emitted) == before + 2, "255-byte boundary not emitted");
        nvlog("boundary256 %s", g_boundary256);
        failures += check(atomic_load(&g_emitted) == before + 3, "256-byte boundary not emitted");
        nvlog("oversize %s", g_big);
        failures += check(atomic_load(&g_emitted) == before + 4, ">8 KiB line not emitted");
    }

    /* 2. Re-entrancy guard: one root line, nested call dropped before emit. */
    {
        const unsigned long before = atomic_load(&g_emitted);
        g_reenter_armed = 1;
        nvlog("reentrancy root");
        failures += check(atomic_load(&g_emitted) == before + 1,
                          "re-entrant nested nvlog was not dropped");
        g_reenter_armed = 0;
    }

    /* 3. Concurrent calls on 64 KiB stacks. */
    {
        pthread_t th[THREADS];
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0) return 2;
        if (pthread_attr_setstacksize(&attr, THREAD_STACK_BYTES) != 0) {
            fprintf(stderr, "FAIL: pthread_attr_setstacksize(%u)\n", THREAD_STACK_BYTES);
            return 2;
        }
        const unsigned long before = atomic_load(&g_emitted);
        for (unsigned i = 0; i < THREADS; i++) {
            if (pthread_create(&th[i], &attr, worker, (void *)(uintptr_t)(i + 1)) != 0) {
                fprintf(stderr, "FAIL: pthread_create %u\n", i);
                return 2;
            }
        }
        for (unsigned i = 0; i < THREADS; i++) pthread_join(th[i], NULL);
        pthread_attr_destroy(&attr);
        const unsigned long emitted = atomic_load(&g_emitted) - before;
        /* Every thread emits exactly ITERS lines; boundary/oversize are extra. */
        failures += check(emitted >= (unsigned long)THREADS * ITERS,
                          "concurrent emission count too low");
        printf("  concurrent: %d threads x %d iters on %u KiB stacks, %lu lines emitted\n",
               THREADS, ITERS, THREAD_STACK_BYTES / 1024, emitted);
    }

    printf("test_nmplugin_nvlog_stack: %s (%lu lines, 64 KiB stacks, ASan/UBSan)\n",
           failures ? "FAIL" : "PASS", atomic_load(&g_emitted));
    return failures ? 1 : 0;
}
