/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 *
 * tests/test_wave18c_coherency.c - Wave 18C W18C-NM3 (Item 273) offline coherency state-machine suite:
 *   1. Step 1D: a clean-started native acquire/release group whose every release has gpu_wrote == 0
 *      restores NVMTL_COH_BOTH_CLEAN (failed native compile/validate/encode no longer leaves the plane
 *      marked NATIVE, so the following RADV boundary does not latch desync).
 *   2. Nested concurrent acquires (0->1->2): all-clean restores BOTH_CLEAN; any gpu_wrote == 1 keeps
 *      NATIVE and a subsequent RADV boundary without an alias still fails closed.
 *   3. Read-only RADV access classification: BOTH_CLEAN + read-only RADV stays BOTH_CLEAN (desync 0);
 *      NATIVE + read-only RADV still latches desync fail-closed; a RADV write still sets RADV + desync.
 *   4. Full-plane CPU upload clearing sticky desync (idle refs only); partial upload and in-flight refs
 *      keep the fail-closed latch.
 *   5. Pure-C nvmtl_g2_radv_plane_access() / nvmtl_g2_plane_lookup() conservative classifier.
 *
 * Strictly offline: pure C policy + state machine, zero driver/GPU/Metal calls.
 * Build: clang -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
 *        -fno-sanitize-recover=all -Isrc/nmplugin tests/test_wave18c_coherency.c \
 *        -o build/tests/test_wave18c_coherency
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nvmtl_native_driver.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

/* Mirrors nvmtl_vk_native_buf_mark_cpu_upload_ex()'s G2-surface branch (vk.c is not linked offline). */
static void sim_cpu_upload_g2(nvmtl_buf_coh *c, int *desync, int full_plane)
{
    if (full_plane && nvmtl_coh_mark_full_cpu_upload(c)) {
        *desync = 0;
    } else if (!*desync) {
        nvmtl_coh_mark_both_clean(c);
    }
}

static void test_clean_native_failure_restores_both_clean(void)
{
    nvmtl_buf_coh c;
    nvmtl_coh_init(&c);
    int fail_closed = 0;

    /* Clean plane: native acquire succeeds, but the native commit fails before submitting (gpu_wrote=0). */
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(c.state == NVMTL_COH_NATIVE && c.in_flight_native_refs == 1u);
    CHECK(nvmtl_coh_native_release(&c, 0) == 0);
    CHECK(c.state == NVMTL_COH_BOTH_CLEAN && c.in_flight_native_refs == 0u);

    /* The following RADV boundary needs no copy and must NOT latch desync. */
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(fail_closed == 0 && c.state == NVMTL_COH_BOTH_CLEAN && c.in_flight_radv_refs == 1u);
    CHECK(nvmtl_g2_coh_radv_after(&c, 0, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(fail_closed == 0 && c.state == NVMTL_COH_BOTH_CLEAN && c.in_flight_radv_refs == 0u);

    /* A later native acquire still succeeds (plane was never poisoned). */
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(c.state == NVMTL_COH_NATIVE);
    CHECK(nvmtl_coh_native_release(&c, 0) == 0);
    CHECK(c.state == NVMTL_COH_BOTH_CLEAN);
}

static void test_nested_native_acquires(void)
{
    nvmtl_buf_coh c;
    int fail_closed = 0;

    /* Nested 0->1->2: both releases clean -> restore BOTH_CLEAN. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(c.in_flight_native_refs == 2u && c.state == NVMTL_COH_NATIVE);
    CHECK(nvmtl_coh_native_release(&c, 0) == 0);
    CHECK(c.in_flight_native_refs == 1u && c.state == NVMTL_COH_NATIVE);
    CHECK(nvmtl_coh_native_release(&c, 0) == 0);
    CHECK(c.in_flight_native_refs == 0u && c.state == NVMTL_COH_BOTH_CLEAN);
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(fail_closed == 0);
    CHECK(nvmtl_g2_coh_radv_after(&c, 0, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(fail_closed == 0 && c.state == NVMTL_COH_BOTH_CLEAN);

    /* Nested 0->1->2: one gpu_wrote=1 + one gpu_wrote=0 -> stays NATIVE; RADV without alias fails closed. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_coh_native_release(&c, 1) == 0);
    CHECK(c.in_flight_native_refs == 1u && c.state == NVMTL_COH_NATIVE);
    CHECK(nvmtl_coh_native_release(&c, 0) == 0);
    CHECK(c.in_flight_native_refs == 0u && c.state == NVMTL_COH_NATIVE);
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(fail_closed == 1);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);

    /* Reverse release order (clean first, write last) keeps NATIVE too. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_coh_native_release(&c, 0) == 0);
    CHECK(c.in_flight_native_refs == 1u && c.state == NVMTL_COH_NATIVE);
    CHECK(nvmtl_coh_native_release(&c, 1) == 0);
    CHECK(c.in_flight_native_refs == 0u && c.state == NVMTL_COH_NATIVE);
}

static void test_radv_read_only_vs_write(void)
{
    nvmtl_buf_coh c;
    int fail_closed = 0;

    /* BOTH_CLEAN + read-only RADV pass -> stays BOTH_CLEAN, desync 0, native acquire still succeeds. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(fail_closed == 0 && c.state == NVMTL_COH_BOTH_CLEAN && c.in_flight_radv_refs == 1u);
    CHECK(nvmtl_g2_coh_radv_after(&c, 0, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(fail_closed == 0 && c.state == NVMTL_COH_BOTH_CLEAN && c.in_flight_radv_refs == 0u);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_coh_native_release(&c, 0) == 0);
    CHECK(c.state == NVMTL_COH_BOTH_CLEAN);

    /* NATIVE (native GPU wrote B) + read-only RADV pass: A is stale, so it MUST still fail closed. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_coh_native_release(&c, 1) == 0);
    CHECK(c.state == NVMTL_COH_NATIVE);
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(fail_closed == 1 && c.in_flight_radv_refs == 1u);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);
    (void)nvmtl_g2_coh_radv_after(&c, 0, 0, &fail_closed);
    CHECK(fail_closed == 1 && c.in_flight_radv_refs == 0u);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    (void)nvmtl_coh_native_release(&c, 0);

    /* BOTH_CLEAN + RADV write -> state RADV and sticky desync latch without an alias. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_g2_coh_radv_after(&c, 1, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(fail_closed == 1 && c.state == NVMTL_COH_RADV && c.in_flight_radv_refs == 0u);
    CHECK(nvmtl_g2_coh_native_usable(&c, fail_closed) == 0);
}

static void test_full_plane_cpu_upload(void)
{
    nvmtl_buf_coh c;
    int fail_closed = 0;
    int desync = 0;

    /* Latch sticky desync on a VMID-B-only plane via a RADV write without an alias. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    desync = 0;
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_g2_coh_radv_after(&c, 1, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(fail_closed == 1 && desync == 0 && c.state == NVMTL_COH_RADV);
    desync = 1; /* production latch lives on nvmtl_native_buf.desync */

    /* Partial upload (full_plane=0) keeps the sticky latch and RADV state. */
    sim_cpu_upload_g2(&c, &desync, 0);
    CHECK(desync == 1 && c.state == NVMTL_COH_RADV);

    /* Full-plane upload while idle clears the sticky desync and restores BOTH_CLEAN. */
    sim_cpu_upload_g2(&c, &desync, 1);
    CHECK(desync == 0 && c.state == NVMTL_COH_BOTH_CLEAN);
    CHECK(nvmtl_g2_coh_native_usable(&c, desync) == 1);
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &desync) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_coh_native_release(&c, 0) == 0);
    CHECK(c.state == NVMTL_COH_BOTH_CLEAN);

    /* Full-plane upload with an in-flight RADV reference refuses to clear desync. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(nvmtl_g2_coh_radv_after(&c, 1, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    desync = 1;
    CHECK(nvmtl_g2_coh_radv_before(&c, 0, &fail_closed) == NVMTL_G2_COH_FAIL_CLOSED);
    CHECK(c.in_flight_radv_refs == 1u);
    sim_cpu_upload_g2(&c, &desync, 1);
    CHECK(desync == 1 && c.state == NVMTL_COH_RADV && c.in_flight_radv_refs == 1u);
    CHECK(nvmtl_coh_mark_full_cpu_upload(&c) == 0);
    (void)nvmtl_g2_coh_radv_after(&c, 0, 0, &fail_closed);

    /* Full-plane upload with an in-flight native reference refuses to clear state. */
    nvmtl_coh_init(&c);
    fail_closed = 0;
    desync = 0;
    CHECK(nvmtl_g2_coh_native_acquire(&c, 0, &fail_closed) == NVMTL_G2_COH_OK);
    CHECK(c.in_flight_native_refs == 1u);
    CHECK(nvmtl_coh_mark_full_cpu_upload(&c) == 0);
    CHECK(c.state == NVMTL_COH_NATIVE && c.in_flight_native_refs == 1u);
    CHECK(nvmtl_coh_mark_full_cpu_upload(NULL) == 0);
    CHECK(nvmtl_coh_native_release(&c, 0) == 0);
    CHECK(c.state == NVMTL_COH_BOTH_CLEAN);
}

static void test_radv_access_classifier(void)
{
    /* Conservative classifier: only positive proof of a sampled read returns READ; everything else fails
     * closed to WRITE/UNKNOWN (both map to radv_wrote = 1). */
    CHECK(nvmtl_g2_radv_plane_access(NVMTL_G2_PLANE_F_UNSAFE, 1, 0, 1,
                                     NVMTL_G2_RADV_ACCESS_UNKNOWN) == NVMTL_G2_RADV_ACCESS_READ);
    CHECK(nvmtl_g2_radv_plane_access(NVMTL_G2_PLANE_F_UNSAFE, 1, 0, 1,
                                     NVMTL_G2_RADV_ACCESS_UNKNOWN) != NVMTL_G2_RADV_ACCESS_WRITE);
    CHECK(nvmtl_g2_radv_plane_access(NVMTL_G2_PLANE_F_OVERWRITE, 1, 0, 1,
                                     NVMTL_G2_RADV_ACCESS_UNKNOWN) == NVMTL_G2_RADV_ACCESS_WRITE);
    CHECK(nvmtl_g2_radv_plane_access(NVMTL_G2_PLANE_F_OVERWRITE | NVMTL_G2_PLANE_F_UNSAFE, 1, 0, 1,
                                     NVMTL_G2_RADV_ACCESS_UNKNOWN) == NVMTL_G2_RADV_ACCESS_WRITE);
    CHECK(nvmtl_g2_radv_plane_access(NVMTL_G2_PLANE_F_UNSAFE, 0, 0, 1,
                                     NVMTL_G2_RADV_ACCESS_UNKNOWN) == NVMTL_G2_RADV_ACCESS_UNKNOWN);
    CHECK(nvmtl_g2_radv_plane_access(NVMTL_G2_PLANE_F_UNSAFE, 1, 1, 1,
                                     NVMTL_G2_RADV_ACCESS_UNKNOWN) == NVMTL_G2_RADV_ACCESS_WRITE);
    CHECK(nvmtl_g2_radv_plane_access(NVMTL_G2_PLANE_F_UNSAFE, 1, 0, 0,
                                     NVMTL_G2_RADV_ACCESS_UNKNOWN) == NVMTL_G2_RADV_ACCESS_UNKNOWN);
    CHECK(nvmtl_g2_radv_plane_access(0u, 0, 1, 0, NVMTL_G2_RADV_ACCESS_READ) == NVMTL_G2_RADV_ACCESS_READ);
    CHECK(nvmtl_g2_radv_plane_access(NVMTL_G2_PLANE_F_OVERWRITE, 1, 0, 0,
                                     NVMTL_G2_RADV_ACCESS_READ) == NVMTL_G2_RADV_ACCESS_WRITE);
    CHECK(nvmtl_g2_radv_plane_access(NVMTL_G2_PLANE_F_UNSAFE, 1, 0, 1,
                                     NVMTL_G2_RADV_ACCESS_WRITE) == NVMTL_G2_RADV_ACCESS_WRITE);

    CHECK(nvmtl_g2_radv_plane_wrote(NVMTL_G2_RADV_ACCESS_READ) == 0);
    CHECK(nvmtl_g2_radv_plane_wrote(NVMTL_G2_RADV_ACCESS_UNKNOWN) == 1);
    CHECK(nvmtl_g2_radv_plane_wrote(NVMTL_G2_RADV_ACCESS_WRITE) == 1);

    int a = 0, b = 0, other = 0;
    nvmtl_g2_plane_usage_rec recs[NVMTL_G2_PLANE_MAX_RECS];
    uint32_t n = 0u;
    memset(recs, 0, sizeof recs);
    nvmtl_g2_plane_note(recs, &n, &a, NVMTL_G2_PLANE_F_OVERWRITE);
    nvmtl_g2_plane_note(recs, &n, &b, NVMTL_G2_PLANE_F_UNSAFE);
    uint32_t flags = 0u;
    CHECK(nvmtl_g2_plane_lookup(recs, n, &a, &flags) == 1 && flags == NVMTL_G2_PLANE_F_OVERWRITE);
    CHECK(nvmtl_g2_plane_lookup(recs, n, &b, &flags) == 1 && flags == NVMTL_G2_PLANE_F_UNSAFE);
    CHECK(nvmtl_g2_plane_lookup(recs, n, &other, &flags) == 0 && flags == 0u);
    CHECK(nvmtl_g2_plane_lookup(NULL, 0u, &a, &flags) == 0 && flags == 0u);
}

int main(void)
{
    test_clean_native_failure_restores_both_clean();
    test_nested_native_acquires();
    test_radv_read_only_vs_write();
    test_full_plane_cpu_upload();
    test_radv_access_classifier();
    printf("test_wave18c_coherency: %d passed, %d failed (assertions=%d)\n",
           g_checks - g_failures, g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
