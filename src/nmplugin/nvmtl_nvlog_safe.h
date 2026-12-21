/*
 * nvmtl_nvlog_safe.h -- compact, re-entrant-safe formatting core for nvlog.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Issue #57 (upstream luuumi-dev/nullarc) crashed with EXC_BAD_ACCESS /
 * SIGSEGV in the stack guard region of
 *   nvlog -> nvmtl_vk_cmd_begin -> -[NVMTLCommandQueue commandBuffer]
 * on a worker thread with a constrained stack.  The old nvlog put 1152 bytes
 * (char b[512] + char t[640]) on every caller's stack before handing a %s to
 * the libc formatter.  On a thread whose stack is already near its guard page
 * that frame, plus vsnprintf's own scratch, crossed the guard.
 *
 * The fast path below is one 256-byte buffer.  A line longer than 255 bytes
 * falls back to a heap buffer (TLS is not needed: the heap allocation is local
 * to this call and freed before return).  A per-thread re-entrancy guard drops
 * a log emitted from inside the emitter (allocator/error paths) instead of
 * recursing.  The whole nvlog frame stays under 512 bytes.
 */
#ifndef NVMTL_NVLOG_SAFE_H
#define NVMTL_NVLOG_SAFE_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <syslog.h>
#include <unistd.h>

#include "nvmtl_log_failure.h"
#include "nvmtl_file_safety.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NVMTL_NVLOG_STACK_BYTES 160

const char *nvmtl_log_path(void);

/* Format into the stack fast path; if the line does not fit, malloc a
 * correctly sized heap copy.  The stack buffer is always NUL-terminated. */
static inline void nvmtl_nvlog_format(char *stack_buf, size_t stack_cap,
                                      char **heap_out, const char *fmt,
                                      va_list ap)
{
    if (heap_out) *heap_out = NULL;
    if (!stack_buf || stack_cap == 0) return;
    stack_buf[0] = '\0';
    va_list cp;
    va_copy(cp, ap);
    const int n = vsnprintf(stack_buf, stack_cap, fmt, cp);
    va_end(cp);
    if (n < 0) { stack_buf[0] = '\0'; return; }
    if ((size_t)n >= stack_cap) {
        char *h = (char *)malloc((size_t)n + 1u);
        if (h) {
            va_list cp2;
            va_copy(cp2, ap);
            const int m = vsnprintf(h, (size_t)n + 1u, fmt, cp2);
            va_end(cp2);
            if (m >= 0) {
                if (heap_out) *heap_out = h;
                else free(h);
            } else {
                free(h);
            }
        }
    }
}

/* Emit one already-formatted line.  Kept small so it inlines into nvlog's
 * compact frame; it never formats and never recurses into nvlog.  The repeat
 * suffix is passed as a number, not a second stack buffer. */
static inline void nvmtl_nvlog_emit(const char *msg, uint64_t rep)
{
#if NVMTL_RELEASE
    if (!nvmtl_log_failure(msg)) return;
    if (rep) syslog(LOG_ERR, "NullMoth: %s   [logged %llu times now]", msg, (unsigned long long)rep);
    else syslog(LOG_ERR, "NullMoth: %s", msg);
#else
    if (rep) syslog(LOG_NOTICE, "NVMTL: %s   [logged %llu times now]", msg, (unsigned long long)rep);
    else syslog(LOG_NOTICE, "NVMTL: %s", msg);
    FILE *f = nvmtl_safe_fopen(nvmtl_log_path(), "a");
    if (f) {
        if (rep) fprintf(f, "pid %d NVMTL: %s   [logged %llu times now]\n", getpid(), msg, (unsigned long long)rep);
        else fprintf(f, "pid %d NVMTL: %s\n", getpid(), msg);
        fclose(f);
    }
#endif
}

/* Per-thread re-entrancy guard shared by the macro below. */
static __thread int nvmtl_nvlog_busy;

/* Body of void nvlog(const char *fmt, ...) after the rate limiter has run and
 * `rep` is in scope.  Shared verbatim by production and the constrained-stack
 * ASan/UBSan test. */
#define NVMTL_NVLOG_BODY                                                  \
    char nvmtl_b[NVMTL_NVLOG_STACK_BYTES];                                \
    char *nvmtl_heap = NULL;                                              \
    if (nvmtl_nvlog_busy) return;                                         \
    nvmtl_nvlog_busy = 1;                                                 \
    {                                                                     \
        va_list nvmtl_a;                                                  \
        va_start(nvmtl_a, fmt);                                           \
        nvmtl_nvlog_format(nvmtl_b, sizeof nvmtl_b, &nvmtl_heap, fmt, nvmtl_a); \
        va_end(nvmtl_a);                                                  \
    }                                                                     \
    nvmtl_nvlog_emit(nvmtl_heap ? nvmtl_heap : nvmtl_b, rep);             \
    free(nvmtl_heap);                                                     \
    nvmtl_nvlog_busy = 0

#ifdef __cplusplus
}
#endif

#endif /* NVMTL_NVLOG_SAFE_H */
