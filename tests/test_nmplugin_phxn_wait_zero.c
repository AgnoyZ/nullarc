/*
 * Offline regression: Wave 8B RC3 (Item 221) WAITSEQ zero-timeout handling.
 *
 * nvmtl_phxn_wait_timeout_ns() must preserve 0 (a non-blocking query, matching nvmtl_phxn_c_wait_seq); the
 * historical probe-only C++ transport rewrote it to PHXN_WAIT_CAP_NS (2 s), turning a query into a blocking wait
 * and a latent timeout miscount. This also scans the shipped headers to prove the conversion cannot come back.
 * CPU only; no IOKit, no device.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#define _DARWIN_C_SOURCE 1

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_phxn_wait_policy.h"

static int g_failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)

static int file_contains(const char *path, const char *needle, int want)
{
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "FAIL: cannot open %s\n", path); return 0; }
    static char buf[1 << 18];
    const size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    return (strstr(buf, needle) != NULL) == (want != 0);
}

int main(void)
{
    /* Behaviour: 0 stays 0; everything else passes through (the kernel applies its own 2 s cap). */
    CHECK(nvmtl_phxn_wait_timeout_ns(0) == 0ull);
    CHECK(nvmtl_phxn_wait_timeout_ns(1) == 1ull);
    CHECK(nvmtl_phxn_wait_timeout_ns(1000000000ull) == 1000000000ull);

    /* Source: the converted form is gone and both transports use the shared policy. */
    CHECK(file_contains("src/nmplugin/nvmtl_pm4_phxn_transport.h", "timeout_ns ? timeout_ns : PHXN_WAIT_CAP_NS", 0));
    CHECK(file_contains("src/nmplugin/nvmtl_pm4_phxn_transport.h", "nvmtl_phxn_wait_timeout_ns(timeout_ns)", 1));
    CHECK(file_contains("src/nmplugin/nvmtl_pm4_phxn_c.c", "nvmtl_phxn_wait_timeout_ns(timeout_ns)", 1));
    CHECK(file_contains("src/nmplugin/nvmtl_phxn_wait_policy.h", "return timeout_ns;", 1));

    if (g_failures) { fprintf(stderr, "test_nmplugin_phxn_wait_zero: %d failure(s)\n", g_failures); return 1; }
    printf("test_nmplugin_phxn_wait_zero: OK (timeout 0 preserved as a non-blocking query)\n");
    return 0;
}
