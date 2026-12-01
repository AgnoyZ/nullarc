// SPDX-License-Identifier: MIT
// wired_budget.cpp — see mm/wired_budget.h. The .cpp holds only what needs a non-inline body: the log formatter
// (os_iface's log is printf-style; the refusal lines are composed here so the counters stay header-inline) and the
// sysctl block. Pure C++17 over os_iface; compiles -nostdinc++ -fno-rtti -fno-exceptions.
#include "wired_budget.h"
#include <stdarg.h>
#include <stddef.h>

namespace phx {
namespace mm {

// Bounded formatting without libc's snprintf (none under -nostdinc in the kernel): the lines carry a string, one
// unsigned, one signed and one int. Fixed buffers, always terminated.
namespace {
void append(char *dst, size_t cap, size_t &n, const char *s) {
    for (; s && *s && n + 1 < cap; s++) dst[n++] = *s;
    dst[n] = 0;
}
void appendU(char *dst, size_t cap, size_t &n, unsigned long long v) {
    char tmp[24]; int k = 0;
    do { tmp[k++] = static_cast<char>('0' + (v % 10)); v /= 10; } while (v && k < 24);
    while (k > 0 && n + 1 < cap) dst[n++] = tmp[--k];
    dst[n] = 0;
}
void appendS(char *dst, size_t cap, size_t &n, long long v) {
    if (v < 0) { append(dst, cap, n, "-"); appendU(dst, cap, n, static_cast<unsigned long long>(-(v + 1)) + 1ull); }
    else appendU(dst, cap, n, static_cast<unsigned long long>(v));
}
} // namespace

void WiredBudget::logf(const char *fmt, ...) {
    if (!logFn_ && !os_) return;
    char line[192];
    size_t n = 0;
    line[0] = 0;
    // the three formats this class emits, by their first conversion: %s (refusals) or a literal (below-zero)
    va_list ap;
    va_start(ap, fmt);
    for (const char *f = fmt; *f && n + 1 < sizeof(line); f++) {
        if (*f != '%') { line[n++] = *f; line[n] = 0; continue; }
        f++;
        if (*f == 's') append(line, sizeof(line), n, va_arg(ap, const char *));
        else if (*f == 'l' && f[1] == 'l' && f[2] == 'u') { appendU(line, sizeof(line), n, va_arg(ap, unsigned long long)); f += 2; }
        else if (*f == 'l' && f[1] == 'l' && f[2] == 'd') { appendS(line, sizeof(line), n, va_arg(ap, long long)); f += 2; }
        else if (*f == 'd') appendS(line, sizeof(line), n, static_cast<long long>(va_arg(ap, int)));
        else { line[n++] = '%'; line[n++] = *f ? *f : '?'; line[n] = 0; }
    }
    va_end(ap);
    if (logFn_) logFn_(logUser_, line);
    else phx_os_log(os_, PHX_OS_LOG_INFO, "%s", line);
}

uint32_t WiredBudget::fillSysctls(struct phx_os_sysctl_def *defs, uint32_t max) {
    if (!defs || max < 12) return 0;
    uint32_t i = 0;
    defs[i++] = {"phx_mem_bytes", 'q', &bytes_,       "bytes of BOs and host imports wired for all clients (UMA-pool BOs excluded)"};
    defs[i++] = {"phx_mem_peak",  'q', &peak_,        "peak of phx_mem_bytes"};
    defs[i++] = {"phx_mem_cap_mb",'i', &capMb_,       "MiB all clients may have wired together (0 no cap)"};
    defs[i++] = {"phx_mem_ref_vis",     'i', &refusals_[static_cast<uint32_t>(Refusal::Vis)],     "VRAM BOs refused: the client's CPU-visible pool was full"};
    defs[i++] = {"phx_mem_ref_hi",      'i', &refusals_[static_cast<uint32_t>(Refusal::Hi)],      "VRAM BOs refused: the wired high pool was full"};
    defs[i++] = {"phx_mem_ref_gtt",     'i', &refusals_[static_cast<uint32_t>(Refusal::Gtt)],     "GTT BOs refused: the client's GTT pool was full or the BO too big"};
    defs[i++] = {"phx_mem_ref_cap",     'i', &refusals_[static_cast<uint32_t>(Refusal::Cap)],     "BOs refused by phx_mem_cap_mb"};
    defs[i++] = {"phx_mem_ref_handles", 'i', &refusals_[static_cast<uint32_t>(Refusal::Handles)], "BOs refused: the client had no free handle"};
    defs[i++] = {"phx_mem_ref_maps",    'i', &refusals_[static_cast<uint32_t>(Refusal::Maps)],    "GPU mappings refused: the client had no free map slot"};
    defs[i++] = {"phx_mem_ref_pt",      'i', &refusals_[static_cast<uint32_t>(Refusal::Pt)],      "GPU mappings refused: the client's page tables were full"};
    defs[i++] = {"phx_mem_ref_alloc",   'i', &refusals_[static_cast<uint32_t>(Refusal::Alloc)],   "BOs refused: the kernel had no memory for them"};
    defs[i++] = {"phx_mem_ref_host",    'i', &refusals_[static_cast<uint32_t>(Refusal::Host)],    "host imports refused: the client's import budget was full"};
    return i;
}

} // namespace phx::mm
} // namespace phx
