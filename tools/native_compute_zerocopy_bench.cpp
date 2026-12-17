/*
 * native_compute_zerocopy_bench.cpp - P0 zero-copy 780M A/B benchmark (16-CB async batch).
 *
 * Runs the extracted gfx1103 Wave32 vecadd_set0_u32 kernel through nvmtl_native_async + nvmtl_pm4_phxn_c
 * against the live PhxBringup build 36 on the 780M and compares two buffer paths on the same workload:
 *
 *   A (staged)     is_native_backed = 0: every CB copies host -> VMID B inputs and VMID B -> host output
 *                  (the Stage 2D behaviour that cost 1.975 ms/batch on the Metal API path).
 *   B (zero-copy)  is_native_backed = 1: persistent VMID B BOs, bound directly, zero staging copies.
 *
 * Each batch is 16 independent command buffers committed back-to-back with shared A/B and 16 distinct outputs,
 * matching tools/native_compute_metal_e2e.mm's async 16-CB batch. Two sizes are measured: 4096 x 32-bit
 * (16 KiB) and 65536 x 32-bit (256 KiB); 20 rounds per size, A/B order alternating every round.
 *
 * Non-invasive: it opens its own unprivileged PhxBringup connection, allocates its own BOs and submits its own
 * work. It never touches NVMTLDriver.bundle, NMTrustList, AuxKC, EFI, NVRAM, SIP, AMFI or WindowServer. The five
 * debug.phx* fault counters and the WindowServer PID are sampled before the run and after every batch; any drift
 * aborts with exit 9 and nothing is retried.
 *
 * Usage: native_compute_zerocopy_bench [--rounds N] [--cb N]
 * Exit codes: 0 PASS; 2 usage; 3 service/ABI; 5 allocation; 6 encode; 7 submit/wait; 8 data/stats mismatch;
 *             9 fault counter or WindowServer drift.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/sysctl.h>

#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_phxn_c.h"
#include "nvmtl_native_async.h"
#include "nvmtl_gfx1103_vecadd_set0_u32.h"

static const char *const kFaultSysctls[] = {
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
};
static const int kFaultCount = (int)(sizeof kFaultSysctls / sizeof kFaultSysctls[0]);

static int read_sysctl_u64(const char *name, uint64_t *out)
{
    uint64_t v = 0;
    size_t n = sizeof v;
    if (sysctlbyname(name, &v, &n, nullptr, 0) != 0) return 0;
    *out = v;
    return 1;
}

static pid_t windowserver_pid(void)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0) return 0;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(len);
    if (!procs) return 0;
    if (sysctl(mib, 4, procs, &len, NULL, 0) != 0) { free(procs); return 0; }
    const size_t count = len / sizeof(struct kinfo_proc);
    pid_t found = 0;
    for (size_t i = 0; i < count; i++)
        if (!strcmp(procs[i].kp_proc.p_comm, "WindowServer")) { found = procs[i].kp_proc.p_pid; break; }
    free(procs);
    return found;
}

struct Snap { pid_t ws; uint64_t fault[kFaultCount]; int ok; };

static Snap snapshot(void)
{
    Snap s;
    memset(&s, 0, sizeof s);
    s.ws = windowserver_pid();
    s.ok = s.ws != 0;
    for (int i = 0; i < kFaultCount; i++) s.ok = s.ok && read_sysctl_u64(kFaultSysctls[i], &s.fault[i]);
    return s;
}

static void print_snap(const char *tag, const Snap *s)
{
    printf("%s: WindowServer=%d", tag, (int)s->ws);
    for (int i = 0; i < kFaultCount; i++)
        printf(" %s=%llu", kFaultSysctls[i] + 6, (unsigned long long)s->fault[i]);
    printf("\n");
}

static int drifted(const Snap *base, const char *when)
{
    const Snap now = snapshot();
    if (!now.ok) { fprintf(stderr, "%s: cannot read the fault counters -- stopping\n", when); return 1; }
    int moved = 0;
    if (now.ws != base->ws) {
        fprintf(stderr, "%s: WindowServer PID changed %d -> %d -- stopping\n", when, (int)base->ws, (int)now.ws);
        moved = 1;
    }
    for (int i = 0; i < kFaultCount; i++) {
        if (now.fault[i] != base->fault[i]) {
            fprintf(stderr, "%s: fault counter %s moved %llu -> %llu -- stopping\n", when, kFaultSysctls[i],
                    (unsigned long long)base->fault[i], (unsigned long long)now.fault[i]);
            moved = 1;
        }
    }
    return moved;
}

static double now_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

static double median_of(double *v, int n)
{
    if (n <= 0) return 0.0;
    qsort(v, (size_t)n, sizeof *v, cmp_double);
    return v[n / 2];
}

static void make_dispatch(nvmtl_native_async_dispatch *ad, uint64_t isa_va, uint32_t n)
{
    memset(ad, 0, sizeof *ad);
    ad->d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
    ad->d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
    ad->d.isa_gpu_va = isa_va;
    ad->d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
    ad->d.rsrc2 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC2;
    ad->d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
    ad->d.resource_limits = 0;
    ad->d.wave_size = 32;
    ad->d.tg_size[0] = 64; ad->d.tg_size[1] = 1; ad->d.tg_size[2] = 1;
    ad->d.grid[0] = (n + 63u) / 64u; ad->d.grid[1] = 1; ad->d.grid[2] = 1;
    ad->set0_ptr_sgprs = NVMTL_GFX1103_VECADD_SET0_U32_SET0_NUM_SGPRS;
    ad->n_set0_bindings = 3;
    ad->set0_buffer_index[0] = 0; ad->set0_buffer_index[1] = 1; ad->set0_buffer_index[2] = 2;
    ad->n_scalars = 1;
    ad->scalars[0] = n;
}

typedef struct {
    uint32_t handle;
    uint64_t va;
    void    *map;
    uint64_t size;
} bench_bo;

static int alloc_bo(nvmtl_phxn_c *tc, uint64_t bytes, bench_bo *out)
{
    memset(out, 0, sizeof *out);
    if (!nvmtl_phxn_c_bo_alloc(tc, bytes, 4096u, 0, 0, &out->handle, &out->va, &out->size)) return 0;
    out->map = nvmtl_phxn_c_bo_cpu_map(tc, out->handle);
    if (!out->map || out->size < bytes) {
        (void)nvmtl_phxn_c_bo_free(tc, out->handle);
        memset(out, 0, sizeof *out);
        return 0;
    }
    return 1;
}

typedef struct {
    uint32_t n;
    uint64_t bytes;
    nvmtl_native_async_dispatch ad;
    /* staged group */
    uint32_t *a_host, *b_host;
    uint32_t *out_host[32];
    /* zero-copy group: persistent VMID B BOs */
    bench_bo a_bo, b_bo, out_bo[32];
} size_state;

static int size_state_init(size_state *ss, nvmtl_phxn_c *tc, uint64_t isa_va, uint32_t n, int ncb)
{
    memset(ss, 0, sizeof *ss);
    ss->n = n;
    ss->bytes = (uint64_t)n * 4u;
    make_dispatch(&ss->ad, isa_va, n);
    ss->a_host = (uint32_t *)malloc((size_t)ss->bytes);
    ss->b_host = (uint32_t *)malloc((size_t)ss->bytes);
    if (!ss->a_host || !ss->b_host) return 0;
    for (uint32_t i = 0; i < n; i++) {
        ss->a_host[i] = i % 17u;
        ss->b_host[i] = (i * 3u) % 13u;
    }
    if (!alloc_bo(tc, ss->bytes, &ss->a_bo) || !alloc_bo(tc, ss->bytes, &ss->b_bo)) return 0;
    uint32_t *am = (uint32_t *)ss->a_bo.map, *bm = (uint32_t *)ss->b_bo.map;
    for (uint32_t i = 0; i < n; i++) { am[i] = ss->a_host[i]; bm[i] = ss->b_host[i]; }
    for (int i = 0; i < ncb; i++) {
        ss->out_host[i] = (uint32_t *)malloc((size_t)ss->bytes);
        if (!ss->out_host[i]) return 0;
        memset(ss->out_host[i], 0xA5, (size_t)ss->bytes);
        if (!alloc_bo(tc, ss->bytes, &ss->out_bo[i])) return 0;
        memset(ss->out_bo[i].map, 0xA5, (size_t)ss->bytes);
    }
    return 1;
}

static void size_state_free(size_state *ss, nvmtl_phxn_c *tc, int ncb)
{
    free(ss->a_host); ss->a_host = nullptr;
    free(ss->b_host); ss->b_host = nullptr;
    if (ss->a_bo.handle) (void)nvmtl_phxn_c_bo_free(tc, ss->a_bo.handle);
    if (ss->b_bo.handle) (void)nvmtl_phxn_c_bo_free(tc, ss->b_bo.handle);
    for (int i = 0; i < ncb; i++) {
        free(ss->out_host[i]); ss->out_host[i] = nullptr;
        if (ss->out_bo[i].handle) (void)nvmtl_phxn_c_bo_free(tc, ss->out_bo[i].handle);
        memset(&ss->out_bo[i], 0, sizeof ss->out_bo[i]);
    }
    memset(&ss->a_bo, 0, sizeof ss->a_bo);
    memset(&ss->b_bo, 0, sizeof ss->b_bo);
}

static int verify_outputs(const size_state *ss, int zc, int ncb)
{
    const uint32_t *a = zc ? (const uint32_t *)ss->a_bo.map : ss->a_host;
    const uint32_t *b = zc ? (const uint32_t *)ss->b_bo.map : ss->b_host;
    uint32_t bad = 0;
    for (int i = 0; i < ncb; i++) {
        const uint32_t *out = zc ? (const uint32_t *)ss->out_bo[i].map : ss->out_host[i];
        for (uint32_t j = 0; j < ss->n; j++) {
            if (out[j] != (uint32_t)(a[j] + b[j])) { bad++; break; }
        }
    }
    if (bad) {
        fprintf(stderr, "verify: %s group had %u/%d outputs wrong\n", zc ? "zero-copy" : "staged", bad, ncb);
        return -1;
    }
    return 0;
}

static int run_batch(nvmtl_native_async *rt, const size_state *ss, int zc, int ncb, const Snap *before,
                     double *out_ms, uint64_t *out_staged_copies, uint64_t *out_zc_binds)
{
    const uint64_t bytes = ss->bytes;
    /* Reset the 16 outputs to a poison pattern before timing (the CPU work metal_e2e does before t0). */
    for (int i = 0; i < ncb; i++) {
        void *p = zc ? ss->out_bo[i].map : (void *)ss->out_host[i];
        memset(p, 0xA5, (size_t)bytes);
    }
    __sync_synchronize();
    nvmtl_native_async_stats s0, s1;
    nvmtl_native_async_stats_get(rt, &s0);

    const double t0 = now_ms();
    for (int i = 0; i < ncb; i++) {
        nvmtl_native_async_buffer bufs[3];
        memset(bufs, 0, sizeof bufs);
        if (zc) {
            bufs[0].host = ss->a_bo.map; bufs[0].size = bytes; bufs[0].vmid_a = 0x0000800000100000ull;
            bufs[0].is_native_backed = 1; bufs[0].native_va = ss->a_bo.va; bufs[0].native_handle = ss->a_bo.handle;
            bufs[1].host = ss->b_bo.map; bufs[1].size = bytes; bufs[1].vmid_a = 0x0000800000200000ull;
            bufs[1].is_native_backed = 1; bufs[1].native_va = ss->b_bo.va; bufs[1].native_handle = ss->b_bo.handle;
            bufs[2].host = ss->out_bo[i].map; bufs[2].size = bytes;
            bufs[2].vmid_a = 0x0000800000300000ull + (uint64_t)i * 0x10000ull;
            bufs[2].is_native_backed = 1; bufs[2].native_va = ss->out_bo[i].va;
            bufs[2].native_handle = ss->out_bo[i].handle;
        } else {
            bufs[0].host = ss->a_host; bufs[0].size = bytes; bufs[0].vmid_a = 0x0000800000100000ull;
            bufs[0].input = 1;
            bufs[1].host = ss->b_host; bufs[1].size = bytes; bufs[1].vmid_a = 0x0000800000200000ull;
            bufs[1].input = 1;
            bufs[2].host = ss->out_host[i]; bufs[2].size = bytes;
            bufs[2].vmid_a = 0x0000800000300000ull + (uint64_t)i * 0x10000ull;
            bufs[2].output = 1;
        }
        nvmtl_native_async_submit_desc desc;
        memset(&desc, 0, sizeof desc);
        desc.buffers = bufs;
        desc.n_buffers = 3;
        desc.dispatches = &ss->ad;
        desc.n_dispatches = 1;
        if (nvmtl_native_async_submit(rt, &desc, NULL) != NVMTL_PM4_OK) {
            fprintf(stderr, "batch: %s submit %d refused\n", zc ? "zero-copy" : "staged", i);
            return 7;
        }
    }
    if (nvmtl_native_async_wait(rt, 5000000000ull) != 0) {
        fprintf(stderr, "batch: %s wait failed\n", zc ? "zero-copy" : "staged");
        return 7;
    }
    *out_ms = now_ms() - t0;
    if (drifted(before, zc ? "during zero-copy batch" : "during staged batch")) return 9;
    __sync_synchronize();
    if (verify_outputs(ss, zc, ncb) != 0) return 8;

    nvmtl_native_async_stats_get(rt, &s1);
    const uint64_t staged_delta = s1.staged_copies - s0.staged_copies;
    const uint64_t zc_delta = s1.zero_copy_bindings - s0.zero_copy_bindings;
    const uint64_t in_delta = s1.bytes_staged_in - s0.bytes_staged_in;
    const uint64_t out_delta = s1.bytes_staged_out - s0.bytes_staged_out;
    if (zc) {
        if (staged_delta != 0 || in_delta != 0 || out_delta != 0 || zc_delta < (uint64_t)(3 * ncb)) {
            fprintf(stderr, "batch: zero-copy stats wrong (staged_copies=%llu in=%llu out=%llu zc_bindings=%llu)\n",
                    (unsigned long long)staged_delta, (unsigned long long)in_delta,
                    (unsigned long long)out_delta, (unsigned long long)zc_delta);
            return 8;
        }
    } else {
        if (staged_delta != (uint64_t)(3 * ncb) || zc_delta != 0 ||
            in_delta != (uint64_t)(2 * ncb) * bytes || out_delta != (uint64_t)ncb * bytes) {
            fprintf(stderr, "batch: staged stats wrong (staged_copies=%llu in=%llu out=%llu zc_bindings=%llu)\n",
                    (unsigned long long)staged_delta, (unsigned long long)in_delta,
                    (unsigned long long)out_delta, (unsigned long long)zc_delta);
            return 8;
        }
    }
    *out_staged_copies = staged_delta;
    *out_zc_binds = zc_delta;
    return 0;
}

int main(int argc, char **argv)
{
    int rounds = 20;
    int ncb = 16;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--rounds") && i + 1 < argc) rounds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cb") && i + 1 < argc) ncb = atoi(argv[++i]);
        else {
            fprintf(stderr, "usage: %s [--rounds N] [--cb N] (default 20 rounds, 16 CB/batch)\n", argv[0]);
            return 2;
        }
    }
    if (rounds < 1 || rounds > 200 || ncb < 1 || ncb > 16) {
        fprintf(stderr, "rounds out of range (1..200) or cb out of range (1..16)\n");
        return 2;
    }

    printf("native_compute_zerocopy_bench: P0 zero-copy 16-CB async A/B (euid=%u, rounds=%d, cb=%d)\n",
           (unsigned)geteuid(), rounds, ncb);
    const Snap before = snapshot();
    if (!before.ok) { fprintf(stderr, "cannot read pre-run snapshot\n"); return 9; }
    print_snap("before", &before);
    for (int i = 0; i < kFaultCount; i++) {
        if (before.fault[i] != 0) {
            fprintf(stderr, "preflight: fault counter %s is %llu, expected 0 -- stopping\n",
                    kFaultSysctls[i], (unsigned long long)before.fault[i]);
            return 9;
        }
    }

    nvmtl_phxn_c *tc = NULL;
    char err[160] = {0};
    if (!nvmtl_phxn_c_open(&tc, err, sizeof err)) {
        fprintf(stderr, "cannot open PhxBringup: %s\n", err[0] ? err : "unknown");
        return 3;
    }
    nvmtl_phxn_c_info info;
    memset(&info, 0, sizeof info);
    if (!nvmtl_phxn_c_enable_high_window(tc) || !nvmtl_phxn_c_query_info(tc, &info)) {
        fprintf(stderr, "QUERYINFO/enable high window failed\n");
        nvmtl_phxn_c_close(tc);
        return 3;
    }
    if (info.kext_build != 36) {
        fprintf(stderr, "PhxBringup kext build %u, expected 36 -- stopping\n", info.kext_build);
        nvmtl_phxn_c_close(tc);
        return 3;
    }
    printf("PhxBringup opened (kext build %u, vmid %u, low 0x%llx..0x%llx high 0x%llx..0x%llx)\n",
           info.kext_build, info.vmid, (unsigned long long)info.va_low_first,
           (unsigned long long)info.va_low_last, (unsigned long long)info.va_high_first,
           (unsigned long long)info.va_high_last);

    nvmtl_pm4_transport t;
    if (!nvmtl_phxn_c_transport_ops(tc, &t)) { nvmtl_phxn_c_close(tc); return 3; }
    const nvmtl_native_async_maps maps = { nvmtl_phxn_c_alloc_window_cb, nvmtl_phxn_c_map_cb, tc };
    nvmtl_native_async *rt = NULL;
    if (nvmtl_native_async_open(&rt, t, maps, info.va_low_first, info.va_low_last,
                                info.va_high_first, info.va_high_last, 2000000000ull) != 0) {
        fprintf(stderr, "native async runtime open failed\n");
        nvmtl_phxn_c_close(tc);
        return 5;
    }
    uint64_t isa_va = 0;
    if (nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                           NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) != 0) {
        fprintf(stderr, "shader upload refused\n");
        nvmtl_native_async_close(rt); nvmtl_phxn_c_close(tc);
        return 5;
    }

    static const uint32_t kSizes[2] = { 4096u, 65536u };
    for (int si = 0; si < 2; si++) {
        const uint32_t n = kSizes[si];
        const uint64_t bytes = (uint64_t)n * 4u;
        size_state ss;
        if (!size_state_init(&ss, tc, isa_va, n, ncb)) {
            fprintf(stderr, "size %u: allocation failed\n", n);
            size_state_free(&ss, tc, ncb);
            nvmtl_native_async_close(rt); nvmtl_phxn_c_close(tc);
            return 5;
        }
        double *staged_lat = (double *)calloc((size_t)rounds, sizeof(double));
        double *zc_lat = (double *)calloc((size_t)rounds, sizeof(double));
        if (!staged_lat || !zc_lat) { free(staged_lat); free(zc_lat); size_state_free(&ss, tc, ncb);
            nvmtl_native_async_close(rt); nvmtl_phxn_c_close(tc); return 5; }
        int staged_n = 0, zc_n = 0;
        uint64_t staged_copies = 0, zc_binds = 0;
        int rc = 0;
        for (int r = 0; r < rounds && rc == 0; r++) {
            const int zc_first = (r & 1) != 0;
            for (int ord = 0; ord < 2 && rc == 0; ord++) {
                const int zc = zc_first ? (ord == 0) : (ord == 1);
                double ms = 0;
                uint64_t sc = 0, zb = 0;
                rc = run_batch(rt, &ss, zc, ncb, &before, &ms, &sc, &zb);
                if (rc != 0) break;
                if (zc) { zc_lat[zc_n++] = ms; zc_binds += zb; }
                else { staged_lat[staged_n++] = ms; staged_copies += sc; }
            }
        }
        if (rc != 0) {
            free(staged_lat); free(zc_lat); size_state_free(&ss, tc, ncb);
            nvmtl_native_async_close(rt); nvmtl_phxn_c_close(tc);
            return rc;
        }
        const double staged_med = median_of(staged_lat, staged_n);
        const double zc_med = median_of(zc_lat, zc_n);
        const double staged_min = staged_lat[0], staged_max = staged_lat[staged_n - 1];
        const double zc_min = zc_lat[0], zc_max = zc_lat[zc_n - 1];
        printf("\n=== size %u elements (%llu bytes = %llu KiB), %d CB/batch, %d alternating rounds ===\n",
               n, (unsigned long long)bytes, (unsigned long long)(bytes >> 10), ncb, rounds);
        printf("  staged    : median %.3f ms/batch (%.1f us/CB), min %.3f, max %.3f; staged_copies=%llu\n",
               staged_med, staged_med * 1000.0 / ncb, staged_min, staged_max,
               (unsigned long long)staged_copies);
        printf("  zero-copy : median %.3f ms/batch (%.1f us/CB), min %.3f, max %.3f; staged_copies=0, zero_copy_bindings=%llu\n",
               zc_med, zc_med * 1000.0 / ncb, zc_min, zc_max, (unsigned long long)zc_binds);
        printf("  speedup zero-copy vs staged: %.2fx; copy-cost eliminated: %.3f ms/batch\n",
               staged_med > 0 ? staged_med / zc_med : 0.0, staged_med - zc_med);
        free(staged_lat); free(zc_lat);
        size_state_free(&ss, tc, ncb);
    }

    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    printf("\nruntime stats: submits=%llu completed=%llu failed=%llu staged_copies=%llu bytes_staged_in=%llu "
           "bytes_staged_out=%llu zero_copy_bindings=%llu vmid_refusals=%llu bo_allocs=%llu pool_hits=%llu\n",
           (unsigned long long)st.submits, (unsigned long long)st.completed, (unsigned long long)st.failed,
           (unsigned long long)st.staged_copies, (unsigned long long)st.bytes_staged_in,
           (unsigned long long)st.bytes_staged_out, (unsigned long long)st.zero_copy_bindings,
           (unsigned long long)st.vmid_refusals, (unsigned long long)st.bo_allocs,
           (unsigned long long)st.bo_pool_hits);
    nvmtl_native_async_close(rt);
    nvmtl_phxn_c_close(tc);

    const Snap after = snapshot();
    if (!after.ok) { fprintf(stderr, "cannot read post-run snapshot\n"); return 9; }
    print_snap("after ", &after);
    int moved = 0;
    if (after.ws != before.ws) { fprintf(stderr, "WindowServer PID changed %d -> %d\n", (int)before.ws, (int)after.ws); moved = 1; }
    for (int i = 0; i < kFaultCount; i++) {
        if (after.fault[i] != before.fault[i]) {
            fprintf(stderr, "fault counter %s moved %llu -> %llu\n", kFaultSysctls[i],
                    (unsigned long long)before.fault[i], (unsigned long long)after.fault[i]);
            moved = 1;
        }
    }
    if (moved) return 9;
    printf("RESULT: PASS - zero-copy A/B complete, 100%% bit-exact, 0 faults, WindowServer unchanged\n");
    return 0;
}
