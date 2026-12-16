/*
 * native_compute_probe.cpp - the standalone live-GPU probe for the native compute backend.
 *
 * Drives the live PhxBringup (v2, build 36) on the 780M through nvmtl_pm4_compute's encoders and
 * nvmtl_pm4_phxn_transport's real ABI adapter. It changes nothing on the system: no kext, bundle, AuxKC, EFI,
 * NMTrustList or WindowServer state is touched.
 *
 * Three modes, all with the same abort discipline (the five fault counters and the WindowServer PID are sampled
 * before the run and after EVERY submission; any movement stops the run with exit 9 and nothing is retried):
 *
 *   --mode clear   (default) the Stage 1B hardware-proven constant-fill clear, 80-dword IB.
 *   --mode vecadd  the extracted gfx1103 Wave32 C[tid] = A[tid] + B[tid] kernel, 4096 elements.
 *   --mode reduce  the extracted gfx1103 Wave32 LDS tree-reduction kernel, 4096 elements -> 64 workgroups.
 *   --mode batch-vecadd  Stage 2: N chained vecadd dispatches in ONE IB (N-1 inter-dispatch barriers). --dry-run
 *                        encodes and gates offline; without it the probe submits the whole chain on the compute queue.
 *
 * What a Stage 1C run proves, in order:
 *   1. GPUVM BO allocation and mapping through the real ABI (one arena BO, CPU-readable for readback).
 *   2. nvmtl_pm4_emit_compute_dispatch_bda encodes the kernel's IB.
 *   3. The IB passes the CP packet-walk gate and its preamble equals the hardware-proven 36 dwords.
 *   4. PhxNativeABI submits it on the compute queue and the fence retires.
 *   5. The readback is bit-exact against the workload the probe staged.
 *   6. N consecutive submissions, reporting the median submit-to-fence latency.
 *   7. The WindowServer PID and all five fault counters are unchanged across the run.
 *
 * Usage: native_compute_probe [--iters N] [--no-gpu] [--mode clear|vecadd|reduce|batch-vecadd] [--batch N]
 *                              [--dry-run|--dump-ib]
 *   --dry-run  encode and verify the IB offline; returns before the first IOKit call, so no device is opened
 *   --dump-ib  as --dry-run, and print every IB dword
 *   --no-gpu   open PhxBringup read-only; no submit
 *
 * Exit codes: 0 all checks passed; 2 argument error; 3 no service; 4 ABI mismatch;
 *             5 allocation/mapping failed; 6 encode failed; 7 submit or fence failed;
 *             8 readback mismatch; 9 a fault counter moved or WindowServer changed.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <atomic>

#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_phxn_transport.h"
#include "nvmtl_pm4_phxn_c.h"
#include "nvmtl_native_async.h"
#include "nvmtl_native_abi.h"
#include "nvmtl_gfx1103_vecadd_u32.h"
#include "nvmtl_gfx1103_reduce_u32.h"
#include "nvmtl_gfx1103_vecadd_set0_u32.h"
#include "nvmtl_gfx1103_matmul_f32.h"
#include "nvmtl_gfx1103_matmul_f32_spv.h"
#include "nvmtl_gfx1103_conv2d_f32.h"
#include "nvmtl_gfx1103_conv2d_f32_spv.h"
#include "nvmtl_gfx1103_reduce_f32.h"
#include "nvmtl_gfx1103_reduce_f32_spv.h"

/* The hardware-verified constant-fill clear shader (libdrm 2.4.123 tests/amdgpu/shader_code_gfx11.h), the same
 * bytes tools/upstream34_layout/ib_preamble_packets.h carries. It reads its destination descriptor and the fill
 * pattern from USER_DATA and writes the pattern to the destination. */
static const uint32_t kClearShader[] = {
    0xB0802006, 0xBF840003, 0x360000FF, 0x000003FF,
    0x7E020205, 0x7E040206, 0x7E060207, 0xBF870004,
    0xD6460004, 0x04010C08, 0x7E000204, 0xE01C0000,
    0x80800004, 0xBFB60003, 0xBFB00000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
    0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
};

/* Arena geometry. The Stage 1B clear uses a 16 KiB page: the ISA at 0, the IB at 0x1000 and a 1024-byte output
 * region the clear writes. Stage 1C needs a larger arena because vecadd and the reduction work on 4096 uint32
 * elements: A, B and C are 16384 bytes each. The ISA and IB keep their Stage 1B offsets so the proven clear still
 * lays out identically, and the three data buffers follow, each on a 256-byte boundary.
 *
 *   0x0000  ISA             (4096 bytes, the proven region)
 *   0x1000  IB              (up to 4096 bytes)
 *   0x2000  C / output      (16384 bytes)   -- the clear writes at 0x2010 inside it
 *   0x6000  A               (16384 bytes)
 *   0xA000  B               (16384 bytes)
 *  0xE000   (end, 64 KiB arena)
 */
static const uint64_t kArenaBytes   = 65536;
static const uint64_t kIsaOffset    = 0;
static const uint64_t kIbOffset     = 0x1000;
static const uint64_t kOutputOffset = 0x2000;
static const uint64_t kInputAOffset = 0x6000;
static const uint64_t kInputBOffset = 0xA000;
static const uint32_t kRecords      = 64;                          /* the proven clear's record count */
static const uint32_t kStride       = 16;
static const uint32_t kOutDwords    = (kRecords * kStride) / 4;    /* 256 dwords, the clear's comparison */

/* The Stage 1C workload: 4096 uint32 elements, which is 64 workgroups of 64 threads. The same number is used by the
 * RADV benchmark so the two latency figures are comparable. */
static const uint32_t kStage1cElements = 4096;
static const uint32_t kStage1cGroups   = kStage1cElements / 64u;   /* 64 */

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
    /* pgrep is not available to a sandboxed tool without a fork; kinfo_proc via sysctl is direct. */
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t len = 0;
    if (sysctl(mib, 4, nullptr, &len, nullptr, 0) != 0 || len == 0) return 0;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(len);
    if (!procs) return 0;
    if (sysctl(mib, 4, procs, &len, nullptr, 0) != 0) { free(procs); return 0; }
    const size_t count = len / sizeof(struct kinfo_proc);
    pid_t found = 0;
    for (size_t i = 0; i < count; i++) {
        if (!strcmp(procs[i].kp_proc.p_comm, "WindowServer")) { found = procs[i].kp_proc.p_pid; break; }
    }
    free(procs);
    return found;
}

static double now_ms(void)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}

struct Snapshot {
    pid_t ws;
    uint64_t fault[kFaultCount];
    int ok;
};

static Snapshot snapshot(void)
{
    Snapshot s;
    memset(&s, 0, sizeof s);
    s.ws = windowserver_pid();
    s.ok = s.ws != 0;
    for (int i = 0; i < kFaultCount; i++) s.ok = s.ok && read_sysctl_u64(kFaultSysctls[i], &s.fault[i]);
    return s;
}

static void print_snapshot(const char *tag, const Snapshot *s)
{
    printf("%s: WindowServer=%d", tag, (int)s->ws);
    for (int i = 0; i < kFaultCount; i++)
        printf(" %s=%llu", kFaultSysctls[i] + 6, (unsigned long long)s->fault[i]);
    printf("\n");
}

/* Has anything moved since `base`? Returns 1 and prints the first difference when it has. Used between the very
 * first submission and every later one, so a fault stops the run instead of letting 49 more dispatches follow it. */
static int snapshot_drifted(const Snapshot *base, const char *when)
{
    const Snapshot now = snapshot();
    if (!now.ok) {
        fprintf(stderr, "%s: cannot read the fault counters -- stopping\n", when);
        return 1;
    }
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

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

/* ---- the offline IB gate ----------------------------------------------------------------------------------------
 *
 * Stage 1B hung the GPU because the encoder wrote its addresses into packet HEADERS, turning a register index into a
 * PKT0 NOP with a 546-dword count. The CP then walked 486 dwords past the end of the IB, never reached
 * DISPATCH_DIRECT, and the submission never retired.
 *
 * This walk decodes an IB with the CP's own packet rules and refuses anything that does not end cleanly on the
 * proven 0xffff1000 terminator after passing a DISPATCH_DIRECT. It runs on the encoded buffer BEFORE any submit,
 * so the live path cannot send the CP a stream this project has not proved offline. --dry-run exercises the same
 * gate with no IOKit call at all. */
struct IbWalk {
    uint32_t packets;
    uint32_t dispatch_at;   /* dword index of the DISPATCH_DIRECT header, or 0 if never reached */
    uint32_t desync_at;     /* dword index where the walk left the IB, or UINT32_MAX when clean */
};

static IbWalk walk_ib(const uint32_t *ib, uint32_t n)
{
    IbWalk w = { 0, 0, UINT32_MAX };
    uint32_t i = 0;
    while (i < n) {
        const uint32_t h = ib[i];
        const uint32_t type = (h >> 30) & 3u;
        if (type == 3u) {
            const uint32_t op = (h >> 8) & 0xffu;
            const uint32_t count = (h >> 16) & 0x3fffu;
            if (op == NVMTL_PKT3_OP_DISPATCH_DIRECT && !w.dispatch_at) w.dispatch_at = i;
            if (op == NVMTL_PKT3_OP_NOP && count == 0x3fffu) {
                w.packets++;
                /* The proven terminator must be the LAST thing in the IB. */
                if (i + 2u != n) { w.desync_at = i; }
                return w;
            }
            const uint32_t step = 1u + count + 1u;
            if (i + step > n) { w.desync_at = i; return w; }
            i += step;
            w.packets++;
        } else if (type == 0u) {
            const uint32_t step = 1u + (h & 0xffffu);
            if (i + step > n) { w.desync_at = i; return w; }
            i += step;
            w.packets++;
        } else if (type == 2u) {
            i++;
            w.packets++;
        } else {
            w.desync_at = i;
            return w;
        }
    }
    /* Ran out of dwords without the terminator: not the proven shape. */
    if (i != n) w.desync_at = i;
    return w;
}

static int ib_is_proven(const uint32_t *ib, uint32_t n, const char *what)
{
    const IbWalk w = walk_ib(ib, n);
    if (w.desync_at != UINT32_MAX) {
        fprintf(stderr, "%s: IB DESYNC at dword %u (header 0x%08X) -- refusing to submit\n",
                what, w.desync_at, ib[w.desync_at]);
        return 0;
    }
    if (!w.dispatch_at) {
        fprintf(stderr, "%s: IB has no DISPATCH_DIRECT -- refusing to submit\n", what);
        return 0;
    }
    if (n != NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS) {
        fprintf(stderr, "%s: IB is %u dwords, the proven submission is %u -- refusing to submit\n",
                what, n, NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS);
        return 0;
    }
    return 1;
}

/* Encode the proven dispatch for a given arena and print every dword. Used by --dry-run/--dump-ib and by the live
 * path so both print and submit exactly the same bytes. Returns 0 on success. */
static int encode_proven(uint64_t arena_va, uint32_t *ib, uint32_t capacity, uint32_t *out_dwords,
                         const uint32_t pattern[4])
{
    nvmtl_pm4_cmd cmd;
    if (nvmtl_pm4_begin(&cmd, ib, capacity) != NVMTL_PM4_OK) return 0;
    const nvmtl_pm4_status st = nvmtl_pm4_emit_verified_clear(&cmd, arena_va + kIsaOffset,
                                                              arena_va + kOutputOffset, pattern);
    if (st != NVMTL_PM4_OK) {
        fprintf(stderr, "encode failed: %s\n", nvmtl_pm4_status_name(st));
        return 0;
    }
    *out_dwords = cmd.count_dwords;
    return 1;
}

static void dump_ib(const uint32_t *ib, uint32_t n)
{
    printf("IB: %u dwords (%u bytes), submit length %u dwords\n", n, n * 4u,
           NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS);
    /* Walk the packet structure and annotate only real packet HEADERS. A payload dword can carry type-3 bits by
     * accident (e.g. 0xFFFFFFFF), so labelling every dword by its top two bits would print nonsense. */
    uint32_t i = 0;
    while (i < n) {
        const uint32_t h = ib[i];
        const uint32_t type = (h >> 30) & 3u;
        char note[64] = "";
        uint32_t step = 1;
        if (type == 3u) {
            const uint32_t op = (h >> 8) & 0xffu;
            const uint32_t count = (h >> 16) & 0x3fffu;
            if (op == NVMTL_PKT3_OP_DISPATCH_DIRECT) snprintf(note, sizeof note, "DISPATCH_DIRECT");
            else if (op == NVMTL_PKT3_OP_ACQUIRE_MEM) snprintf(note, sizeof note, "ACQUIRE_MEM");
            else if (op == NVMTL_PKT3_OP_SET_SH_REG) snprintf(note, sizeof note, "SET_SH_REG");
            else if (op == 0x79u) snprintf(note, sizeof note, "SET_UCONFIG_REG");
            else if (op == NVMTL_PKT3_OP_NOP) snprintf(note, sizeof note, "NOP(count=0x%x)", count);
            else snprintf(note, sizeof note, "op=0x%02x", op);
            step = 1u + count + 1u;
            if (op == NVMTL_PKT3_OP_NOP && count == 0x3fffu) step = n - i;   /* the terminator */
        } else if (type == 0u) {
            snprintf(note, sizeof note, "PKT0 NOP(count=0x%x)", h & 0xffffu);
            step = 1u + (h & 0xffffu);
        } else if (type == 2u) {
            snprintf(note, sizeof note, "PKT2 filler");
        } else {
            snprintf(note, sizeof note, "PKT1 (illegal on a compute ring)");
        }
        printf("  [%02u] %08X  %s\n", i, h, note);
        for (uint32_t j = i + 1; j < i + step && j < n; j++) printf("  [%02u] %08X\n", j, ib[j]);
        if (step == 0 || i + step > n) break;
        i += step;
    }
}



/* ---- Stage 1C: the multi-buffer kernels ------------------------------------------------------------------------
 *
 * vecadd and reduce drive the extracted gfx1103 Wave32 kernels through nvmtl_pm4_emit_compute_dispatch_bda(). The
 * ISA and the RSRC words come from the generated headers, i.e. from the project's own RADV/ACO compiler; nothing
 * here is hand-assembled.
 *
 * --dry-run encodes and walks both IBs and returns before the first IOKit call, so it is safe on any machine. The
 * live path is Stage 1C's second half and needs explicit owner approval before it runs: it submits real GPU work.
 */
enum Stage1cMode { S1C_VECADD, S1C_REDUCE, S1C_MODE_COUNT };

static const char *stage1c_name(Stage1cMode m)
{
    return m == S1C_VECADD ? "vecadd" : "reduce";
}

/* Build the dispatch for one kernel. The arena layout is the same as the proven clear's: ISA at kIsaOffset, the
 * output at kOutputOffset. The inputs (A, B for vecadd; src for reduce) are staged from the same arena. */
static int encode_stage1c(Stage1cMode mode, uint64_t arena_va, uint32_t ib[256], uint32_t *out_dwords)
{
    nvmtl_pm4_stage1c_dispatch d;
    memset(&d, 0, sizeof d);
    d.isa_gpu_va = arena_va + kIsaOffset;
    d.wave_size = 32;
    d.grid[1] = 1;
    d.grid[2] = 1;

    if (mode == S1C_VECADD) {
        d.isa = nvmtl_gfx1103_vecadd_u32_isa;
        d.isa_dwords = NVMTL_GFX1103_VECADD_U32_ISA_DWORDS;
        d.rsrc1 = NVMTL_GFX1103_VECADD_U32_RSRC1;
        d.rsrc2 = NVMTL_GFX1103_VECADD_U32_RSRC2;
        d.rsrc3 = NVMTL_GFX1103_VECADD_U32_RSRC3;
        d.tg_size[0] = 64; d.tg_size[1] = 1; d.tg_size[2] = 1;
        const nvmtl_pm4_bda bdas[3] = {
            { .bda = arena_va + kInputAOffset, .scalar = 0 },
            { .bda = arena_va + kInputBOffset, .scalar = 0 },
            { .bda = arena_va + kOutputOffset, .scalar = 0 },
        };
        d.n_user_data = nvmtl_pm4_build_bda_user_data(bdas, 3, 1, kStage1cElements, d.user_data);
        d.grid[0] = kStage1cGroups;
    } else {
        d.isa = nvmtl_gfx1103_reduce_u32_isa;
        d.isa_dwords = NVMTL_GFX1103_REDUCE_U32_ISA_DWORDS;
        d.rsrc1 = NVMTL_GFX1103_REDUCE_U32_RSRC1;
        d.rsrc2 = NVMTL_GFX1103_REDUCE_U32_RSRC2;
        d.rsrc3 = NVMTL_GFX1103_REDUCE_U32_RSRC3;
        d.tg_size[0] = 64; d.tg_size[1] = 1; d.tg_size[2] = 1;
        const nvmtl_pm4_bda bdas[2] = {
            { .bda = arena_va + kInputAOffset, .scalar = 0 },
            { .bda = arena_va + kOutputOffset, .scalar = 0 },
        };
        d.n_user_data = nvmtl_pm4_build_bda_user_data(bdas, 2, 1, kStage1cElements, d.user_data);
        /* One workgroup per 64 elements; each writes one sum. */
        d.grid[0] = kStage1cGroups;
    }

    nvmtl_pm4_cmd cmd;
    if (nvmtl_pm4_begin(&cmd, ib, 256) != NVMTL_PM4_OK) return 0;
    const nvmtl_pm4_status st = nvmtl_pm4_emit_compute_dispatch_bda(&cmd, &d);
    if (st != NVMTL_PM4_OK) {
        fprintf(stderr, "%s: encode failed: %s\n", stage1c_name(mode), nvmtl_pm4_status_name(st));
        return 0;
    }
    *out_dwords = cmd.count_dwords;
    return 1;
}

/* Walk a Stage 1C IB with the CP's rules. Unlike the proven clear's gate this one does not require a fixed length:
 * the IB is preamble + state + dispatch + tail, and the only shape requirement is that it ends on the proven
 * 0xffff1000 terminator after a DISPATCH_DIRECT. */
static int stage1c_ib_is_proven(const uint32_t *ib, uint32_t n, Stage1cMode mode)
{
    const IbWalk w = walk_ib(ib, n);
    if (w.desync_at != UINT32_MAX) {
        fprintf(stderr, "%s: IB DESYNC at dword %u (header 0x%08X)\n", stage1c_name(mode), w.desync_at,
                ib[w.desync_at]);
        return 0;
    }
    if (!w.dispatch_at) {
        fprintf(stderr, "%s: IB has no DISPATCH_DIRECT\n", stage1c_name(mode));
        return 0;
    }
    /* The last two dwords must be the proven terminator pair. */
    if (n < 2 || ib[n - 1] != 0xffff1000u || ib[n - 2] != 0xffff1000u) {
        fprintf(stderr, "%s: IB does not end in the proven 0xffff1000 terminator\n", stage1c_name(mode));
        return 0;
    }
    return 1;
}

/* Print a Stage 1C IB in the same shape dump_ib uses, so a reviewer can read every packet. */
static void dump_stage1c_ib(const uint32_t *ib, uint32_t n, Stage1cMode mode)
{
    printf("%s IB: %u dwords (%u bytes)\n", stage1c_name(mode), n, n * 4u);
    uint32_t i = 0;
    while (i < n) {
        const uint32_t h = ib[i];
        const uint32_t type = (h >> 30) & 3u;
        char note[80] = "";
        uint32_t step = 1;
        if (type == 3u) {
            const uint32_t op = (h >> 8) & 0xffu;
            const uint32_t count = (h >> 16) & 0x3fffu;
            if (op == NVMTL_PKT3_OP_DISPATCH_DIRECT) snprintf(note, sizeof note, "DISPATCH_DIRECT");
            else if (op == NVMTL_PKT3_OP_ACQUIRE_MEM) snprintf(note, sizeof note, "ACQUIRE_MEM");
            else if (op == NVMTL_PKT3_OP_SET_SH_REG) {
                const uint32_t reg = (i + 1 < n) ? ib[i + 1] : 0xFFFFFFFFu;
                snprintf(note, sizeof note, "SET_SH_REG reg=0x%03X", reg);
            } else if (op == 0x79u) snprintf(note, sizeof note, "SET_UCONFIG_REG");
            else if (op == NVMTL_PKT3_OP_NOP) snprintf(note, sizeof note, "NOP(count=0x%x)", count);
            else snprintf(note, sizeof note, "op=0x%02x", op);
            step = 1u + count + 1u;
            if (op == NVMTL_PKT3_OP_NOP && count == 0x3fffu) step = n - i;
        } else if (type == 0u) {
            snprintf(note, sizeof note, "PKT0 NOP(count=0x%x)", h & 0xffffu);
            step = 1u + (h & 0xffffu);
        } else if (type == 2u) {
            snprintf(note, sizeof note, "PKT2 filler");
        } else {
            snprintf(note, sizeof note, "PKT1 (illegal on a compute ring)");
        }
        printf("  [%02u] %08X  %s\n", i, h, note);
        for (uint32_t j = i + 1; j < i + step && j < n; j++) printf("  [%02u] %08X\n", j, ib[j]);
        if (step == 0 || i + step > n) break;
        i += step;
    }
}

/* ---- the Stage 1C live run ---------------------------------------------------------------------------------------
 *
 * One arena BO holds the ISA, the IB and the three data buffers. The kernel is the extracted one; the IB is the one
 * nvmtl_pm4_emit_compute_dispatch_bda() builds; the gate is the same CP packet walk the dry run uses. The run is
 * single-shot first (so the first submission is checked before any repeat), then optionally timed.
 *
 * ABORT DISCIPLINE. The five fault counters and the WindowServer PID are sampled before the run and again after
 * EVERY submission. Any movement stops the run immediately with exit 9; nothing is retried. That is the same
 * discipline Stage 1B's live probe uses, and it is why a fault can never be followed by 49 more dispatches. */
static void stage1c_stage_inputs(uint8_t *cpu)
{
    uint32_t *a = (uint32_t *)(cpu + kInputAOffset);
    uint32_t *b = (uint32_t *)(cpu + kInputBOffset);
    uint32_t *c = (uint32_t *)(cpu + kOutputOffset);
    for (uint32_t i = 0; i < kStage1cElements; i++) {
        a[i] = i;
        b[i] = i * 3u;          /* so A[i] + B[i] == i * 4 */
        c[i] = 0xDEADBEEFu;     /* poison, so a no-op is caught */
    }
}

/* Verify the readback for one mode. Returns the number of wrong elements; writes the first bad index. */
static uint32_t stage1c_check(uint8_t *cpu, Stage1cMode mode, uint32_t *first_bad, uint32_t *first_want,
                              uint32_t *first_got)
{
    const uint32_t *c = (const uint32_t *)(cpu + kOutputOffset);
    uint32_t bad = 0;
    if (mode == S1C_VECADD) {
        for (uint32_t i = 0; i < kStage1cElements; i++) {
            const uint32_t want = i * 4u;   /* A[i] + B[i] == i + i*3 */
            if (c[i] != want) {
                if (!bad) { *first_bad = i; *first_want = want; *first_got = c[i]; }
                bad++;
            }
        }
    } else {
        /* The reduction reads src, which this probe stages at A: A[i] = i. Workgroup g sums elements 64g..64g+63,
         * so the sum is 64*64g + sum(0..63) = 4096g + 2016. (It does NOT read the C buffer, so the vecadd
         * expectation of 4i does not apply here.) */
        for (uint32_t g = 0; g < kStage1cGroups; g++) {
            const uint32_t want = 4096u * g + 2016u;
            if (c[g] != want) {
                if (!bad) { *first_bad = g; *first_want = want; *first_got = c[g]; }
                bad++;
            }
        }
    }
    return bad;
}

static int run_stage1c_live(Stage1cMode mode, int iters, const Snapshot &before)
{
    const char *name = stage1c_name(mode);

    nvmtl_live::PhxnState st;
    if (!nvmtl_live::phxn_open(&st)) { fprintf(stderr, "%s: cannot open PhxBringup\n", name); return 3; }
    printf("%s: PhxBringup opened, context=%u\n", name, st.context);

    nvmtl_pm4_transport t = nvmtl_live::phxn_transport_ops(&st);
    uint32_t ctx = 0;
    if (!t.ctx_create(t.ctx, &ctx)) {
        fprintf(stderr, "%s: ctx_create failed\n", name);
        nvmtl_live::phxn_close(&st);
        return 5;
    }

    uint32_t arena_handle = 0;
    uint64_t arena_va = 0, arena_size = 0;
    if (!t.bo_alloc(t.ctx, kArenaBytes, 4096, 0, &arena_handle, &arena_va, &arena_size)) {
        fprintf(stderr, "%s: arena BO allocation/mapping failed\n", name);
        nvmtl_live::phxn_close(&st);
        return 5;
    }
    printf("%s: arena handle=%u va=0x%llx size=%llu\n", name, arena_handle, (unsigned long long)arena_va,
           (unsigned long long)arena_size);

    uint8_t *cpu = nullptr;
    for (uint32_t i = 0; i < st.n_entries; i++)
        if (st.entries[i].handle == arena_handle) cpu = (uint8_t *)st.entries[i].cpu;
    if (!cpu) {
        fprintf(stderr, "%s: arena has no CPU mapping\n", name);
        nvmtl_live::phxn_close(&st);
        return 5;
    }

    /* ---- stage the ISA and encode ---- */
    memset(cpu, 0, (size_t)kArenaBytes);
    const uint32_t *isa = (mode == S1C_VECADD) ? nvmtl_gfx1103_vecadd_u32_isa : nvmtl_gfx1103_reduce_u32_isa;
    const uint32_t isa_dwords = (mode == S1C_VECADD) ? NVMTL_GFX1103_VECADD_U32_ISA_DWORDS
                                                     : NVMTL_GFX1103_REDUCE_U32_ISA_DWORDS;
    memcpy(cpu + kIsaOffset, isa, isa_dwords * 4u);
    stage1c_stage_inputs(cpu);

    uint32_t ib[256];
    uint32_t ib_dwords = 0;
    if (!encode_stage1c(mode, arena_va, ib, &ib_dwords)) { nvmtl_live::phxn_close(&st); return 6; }
    printf("%s: encoded %u dwords\n", name, ib_dwords);

    /* THE GATE. The encoded IB must decode as a clean CP packet stream before it goes near the hardware. */
    if (!stage1c_ib_is_proven(ib, ib_dwords, mode)) {
        fprintf(stderr, "%s: REFUSING to submit: the encoded IB is not a clean CP packet stream\n", name);
        nvmtl_live::phxn_close(&st);
        return 6;
    }
    /* The preamble must be the proven one, byte for byte, in the live buffer too. */
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++) {
        if (ib[i] != nvmtl_pm4_stage1c_preamble[i]) {
            fprintf(stderr, "%s: REFUSING to submit: preamble dword %u is 0x%08X, proven 0x%08X\n", name, i,
                    ib[i], nvmtl_pm4_stage1c_preamble[i]);
            nvmtl_live::phxn_close(&st);
            return 6;
        }
    }
    const uint32_t initiator = ib[ib_dwords - 3];
    if (initiator != (NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN)) {
        fprintf(stderr, "%s: REFUSING to submit: initiator 0x%x does not carry CS_W32_EN\n", name, initiator);
        nvmtl_live::phxn_close(&st);
        return 6;
    }
    const IbWalk walk = walk_ib(ib, ib_dwords);
    printf("%s: gate PASS - %u packets, DISPATCH_DIRECT at dword %u, initiator 0x%x\n", name, walk.packets,
           walk.dispatch_at, initiator);

    const uint64_t ib_va = arena_va + kIbOffset;
    memcpy(cpu + kIbOffset, ib, ib_dwords * sizeof(uint32_t));
    __sync_synchronize();

    /* ---- one dispatch ---- */
    uint64_t seq = 0;
    const double t0 = now_ms();
    if (!t.submit_ib(t.ctx, ctx, ib_va, ib_dwords, NVMTL_PM4_IP_COMPUTE, &seq)) {
        fprintf(stderr, "%s: submit failed\n", name);
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 7;
    }
    int retired = 0;
    if (!t.wait_seq(t.ctx, seq, PHXN_WAIT_CAP_NS, &retired) || !retired) {
        fprintf(stderr, "%s: fence did not retire (seq=%llu)\n", name, (unsigned long long)seq);
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 7;
    }
    const double t1 = now_ms();
    printf("%s: submit seq=%llu retired, first submit-to-fence %.3f ms\n", name, (unsigned long long)seq, t1 - t0);

    /* The first submission is the risky one: check the counters BEFORE any repeat. */
    if (snapshot_drifted(&before, "after the first submit")) {
        fprintf(stderr, "%s: ABORT after the first submit\n", name);
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 9;
    }

    /* ---- readback ---- */
    __sync_synchronize();
    uint32_t first_bad = 0, first_want = 0, first_got = 0;
    const uint32_t checked = (mode == S1C_VECADD) ? kStage1cElements : kStage1cGroups;
    uint32_t bad = stage1c_check(cpu, mode, &first_bad, &first_want, &first_got);
    printf("%s: readback %u/%u %s match, %u mismatches", name, checked - bad, checked,
           mode == S1C_VECADD ? "elements" : "workgroup sums", bad);
    if (bad) printf(" (first bad index %u: got 0x%08X, want 0x%08X)", first_bad, first_got, first_want);
    printf("\n");
    if (bad) {
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 8;
    }

    /* ---- N iterations of submit-to-fence ---- */
    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) { (void)t.bo_free(t.ctx, arena_handle); nvmtl_live::phxn_close(&st); return 5; }
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        /* Re-poison the output so every iteration does real work and a no-op is caught. */
        uint32_t *c = (uint32_t *)(cpu + kOutputOffset);
        for (uint32_t k = 0; k < (mode == S1C_VECADD ? kStage1cElements : kStage1cGroups); k++)
            c[k] = 0xDEADBEEFu;
        __sync_synchronize();
        const double a = now_ms();
        uint64_t s2 = 0;
        if (!t.submit_ib(t.ctx, ctx, ib_va, ib_dwords, NVMTL_PM4_IP_COMPUTE, &s2)) break;
        int r2 = 0;
        if (!t.wait_seq(t.ctx, s2, PHXN_WAIT_CAP_NS, &r2) || !r2) break;
        lat[measured++] = now_ms() - a;
        if (snapshot_drifted(&before, "during the latency loop")) {
            fprintf(stderr, "%s: ABORT after %d submissions\n", name, measured);
            free(lat);
            (void)t.bo_free(t.ctx, arena_handle);
            nvmtl_live::phxn_close(&st);
            return 9;
        }
    }
    if (measured == 0) {
        free(lat);
        fprintf(stderr, "%s: the latency loop submitted nothing\n", name);
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 7;
    }
    qsort(lat, (size_t)measured, sizeof(double), cmp_double);
    const double median = lat[measured / 2];
    printf("%s: latency %d/%d submissions, median %.3f ms, min %.3f ms, max %.3f ms\n", name, measured, iters,
           median, lat[0], lat[measured - 1]);
    free(lat);

    /* The result must still be correct after the timing loop. */
    __sync_synchronize();
    bad = stage1c_check(cpu, mode, &first_bad, &first_want, &first_got);
    if (bad) {
        fprintf(stderr, "%s: %u values wrong after the timing loop\n", name, bad);
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 8;
    }

    const int freed = t.bo_free(t.ctx, arena_handle);
    nvmtl_live::phxn_close(&st);
    printf("%s: teardown, arena %s\n", name, freed ? "freed" : "FREE FAILED");

    const Snapshot after = snapshot();
    if (!after.ok) { fprintf(stderr, "%s: cannot read the post-run snapshot\n", name); return 9; }
    print_snapshot("after ", &after);
    int moved = 0;
    if (after.ws != before.ws) {
        fprintf(stderr, "%s: WindowServer PID changed %d -> %d\n", name, (int)before.ws, (int)after.ws);
        moved = 1;
    }
    for (int i = 0; i < kFaultCount; i++) {
        if (after.fault[i] != before.fault[i]) {
            fprintf(stderr, "%s: fault counter %s moved %llu -> %llu\n", name, kFaultSysctls[i],
                    (unsigned long long)before.fault[i], (unsigned long long)after.fault[i]);
            moved = 1;
        }
    }
    if (moved) return 9;

    printf("RESULT: PASS - %s, %u/%u values bit-exact, %d submissions, median %.3f ms, 0 faults, "
           "WindowServer unchanged\n", name, checked, checked, measured, median);
    return 0;
}

/* ---- Stage 2: the live batched dependent-chain run ----------------------------------------------------------------
 *
 * One arena BO holds the ISA, the batch IB and the three data buffers. The chain is C = A + B then C += B (N-1) more
 * times, so after N dispatches C[i] == A[i] + N*B[i]. The IB is the one nvmtl_pm4_batch_* built; the gate is the
 * same mandatory CP packet walk (nvmtl_pm4_validate_ib) the encoder runs, re-run here on the live bytes.
 *
 * ABORT DISCIPLINE, identical to Stage 1B/1C. The five fault counters and the WindowServer PID are sampled before the
 * run and again after EVERY submission. Any movement stops the run immediately with exit 9 and nothing is retried,
 * so a fault can never be followed by more dispatches. The first submission is checked before any repeat. */

/* The batch chain length default. The IB window below holds the encoder's full 256-dispatch cap. */
static const uint32_t kBatchDefaultSteps = 64;

/* Batch arena layout, inside one 128 KiB BO:
 *   0x00000  ISA           (4096 bytes; the proven region)
 *   0x01000  IB            (up to 64 KiB: 256 dispatches = 9269 dwords = 37076 bytes)
 *   0x11000  C / output    (16384 bytes)
 *   0x15000  A             (16384 bytes)
 *   0x19000  B             (16384 bytes)
 *   0x20000  (end, 128 KiB) */
static const uint64_t kBatchIsaOffset    = 0x00000;
static const uint64_t kBatchIbOffset     = 0x01000;
static const uint64_t kBatchOutputOffset = 0x11000;
static const uint64_t kBatchInputAOffset = 0x15000;
static const uint64_t kBatchInputBOffset = 0x19000;
static const uint64_t kBatchArenaBytes   = 0x20000;

/* Defined below with the encoder; forward-declared so the live runner can call it. */
static uint32_t encode_batch_vecadd(uint64_t isa_va, uint64_t a_va, uint64_t b_va, uint64_t out_va,
                                    uint32_t steps, uint32_t *ib, uint32_t cap);

static int run_batch_live(uint32_t steps, int iters, const Snapshot &before)
{
    const char *name = "batch-vecadd";

    nvmtl_live::PhxnState st;
    if (!nvmtl_live::phxn_open(&st)) { fprintf(stderr, "%s: cannot open PhxBringup\n", name); return 3; }
    printf("%s: PhxBringup opened, context=%u\n", name, st.context);

    nvmtl_pm4_transport t = nvmtl_live::phxn_transport_ops(&st);
    uint32_t ctx = 0;
    if (!t.ctx_create(t.ctx, &ctx)) {
        fprintf(stderr, "%s: ctx_create failed\n", name);
        nvmtl_live::phxn_close(&st);
        return 5;
    }

    uint32_t arena_handle = 0;
    uint64_t arena_va = 0, arena_size = 0;
    if (!t.bo_alloc(t.ctx, kBatchArenaBytes, 4096, 0, &arena_handle, &arena_va, &arena_size)) {
        fprintf(stderr, "%s: arena BO allocation/mapping failed\n", name);
        nvmtl_live::phxn_close(&st);
        return 5;
    }
    printf("%s: arena handle=%u va=0x%llx size=%llu\n", name, arena_handle, (unsigned long long)arena_va,
           (unsigned long long)arena_size);

    uint8_t *cpu = nullptr;
    for (uint32_t i = 0; i < st.n_entries; i++)
        if (st.entries[i].handle == arena_handle) cpu = (uint8_t *)st.entries[i].cpu;
    if (!cpu) {
        fprintf(stderr, "%s: arena has no CPU mapping\n", name);
        nvmtl_live::phxn_close(&st);
        return 5;
    }

    /* ---- stage the ISA and the inputs, then encode the whole chain ---- */
    memset(cpu, 0, (size_t)kBatchArenaBytes);
    memcpy(cpu + kBatchIsaOffset, nvmtl_gfx1103_vecadd_u32_isa, NVMTL_GFX1103_VECADD_U32_ISA_DWORDS * 4u);
    {
        uint32_t *a = (uint32_t *)(cpu + kBatchInputAOffset);
        uint32_t *bb = (uint32_t *)(cpu + kBatchInputBOffset);
        uint32_t *c = (uint32_t *)(cpu + kBatchOutputOffset);
        for (uint32_t i = 0; i < kStage1cElements; i++) {
            a[i] = i;
            bb[i] = i * 3u;       /* so C[i] == A[i] + N*B[i] == i + N*(i*3) */
            c[i] = 0xDEADBEEFu;   /* poison, so a no-op is caught */
        }
    }

    static uint32_t ib[16384];
    const uint32_t ib_dwords = encode_batch_vecadd(arena_va + kBatchIsaOffset, arena_va + kBatchInputAOffset,
                                                   arena_va + kBatchInputBOffset, arena_va + kBatchOutputOffset,
                                                   steps, ib, 16384);
    if (!ib_dwords) { (void)t.bo_free(t.ctx, arena_handle); nvmtl_live::phxn_close(&st); return 6; }
    printf("%s: encoded %u dwords (%u bytes) for %u chained dispatches\n", name, ib_dwords, ib_dwords * 4u, steps);

    /* THE GATE. The whole multi-dispatch IB must decode as a clean CP packet stream before it goes near hardware. */
    size_t bad_at = 0;
    if (nvmtl_pm4_validate_ib(ib, ib_dwords, &bad_at) != NVMTL_PM4_OK) {
        fprintf(stderr, "%s: REFUSING to submit: CP packet walk refused dword %zu (header 0x%08X)\n", name, bad_at,
                ib[bad_at]);
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 6;
    }
    /* The preamble is the proven 36 dwords, once, in the live buffer too. */
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++) {
        if (ib[i] != nvmtl_pm4_stage1c_preamble[i]) {
            fprintf(stderr, "%s: REFUSING to submit: preamble dword %u is 0x%08X, proven 0x%08X\n", name, i, ib[i],
                    nvmtl_pm4_stage1c_preamble[i]);
            (void)t.bo_free(t.ctx, arena_handle);
            nvmtl_live::phxn_close(&st);
            return 6;
        }
    }
    printf("%s: gate PASS - %u dwords, %u dispatches, %u inter-dispatch barriers\n", name, ib_dwords, steps,
           steps > 0 ? steps - 1u : 0u);

    const uint64_t ib_va = arena_va + kBatchIbOffset;
    memcpy(cpu + kBatchIbOffset, ib, ib_dwords * sizeof(uint32_t));
    __sync_synchronize();

    /* ---- one submission of the whole chain ---- */
    uint64_t seq = 0;
    const double t0 = now_ms();
    if (!t.submit_ib(t.ctx, ctx, ib_va, ib_dwords, NVMTL_PM4_IP_COMPUTE, &seq)) {
        fprintf(stderr, "%s: submit failed\n", name);
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 7;
    }
    int retired = 0;
    if (!t.wait_seq(t.ctx, seq, PHXN_WAIT_CAP_NS, &retired) || !retired) {
        fprintf(stderr, "%s: fence did not retire (seq=%llu)\n", name, (unsigned long long)seq);
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 7;
    }
    const double t1 = now_ms();
    printf("%s: submit seq=%llu retired, first submit-to-fence %.3f ms\n", name, (unsigned long long)seq, t1 - t0);

    /* The first submission is the risky one: check the counters BEFORE any repeat. */
    if (snapshot_drifted(&before, "after the first batch submit")) {
        fprintf(stderr, "%s: ABORT after the first submit\n", name);
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 9;
    }

    /* ---- readback: C[i] == A[i] + N*B[i] == i + steps*(i*3) ---- */
    __sync_synchronize();
    uint32_t first_bad = 0, first_want = 0, first_got = 0, bad = 0;
    {
        const uint32_t *c = (const uint32_t *)(cpu + kBatchOutputOffset);
        for (uint32_t i = 0; i < kStage1cElements; i++) {
            const uint32_t want = i + steps * (i * 3u);
            if (c[i] != want) {
                if (!bad) { first_bad = i; first_want = want; first_got = c[i]; }
                bad++;
            }
        }
    }
    printf("%s: readback %u/%u elements match (C[i] == A[i] + %u*B[i]), %u mismatches", name,
           kStage1cElements - bad, kStage1cElements, steps, bad);
    if (bad) printf(" (first bad index %u: got 0x%08X, want 0x%08X)", first_bad, first_got, first_want);
    printf("\n");
    if (bad) {
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 8;
    }

    /* ---- N iterations of submit-to-fence over the whole chain ---- */
    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) { (void)t.bo_free(t.ctx, arena_handle); nvmtl_live::phxn_close(&st); return 5; }
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        /* Re-poison the output so every iteration runs the whole chain for real and a no-op is caught. */
        uint32_t *c = (uint32_t *)(cpu + kBatchOutputOffset);
        for (uint32_t k = 0; k < kStage1cElements; k++) c[k] = 0xDEADBEEFu;
        __sync_synchronize();
        const double a = now_ms();
        uint64_t s2 = 0;
        if (!t.submit_ib(t.ctx, ctx, ib_va, ib_dwords, NVMTL_PM4_IP_COMPUTE, &s2)) break;
        int r2 = 0;
        if (!t.wait_seq(t.ctx, s2, PHXN_WAIT_CAP_NS, &r2) || !r2) break;
        lat[measured++] = now_ms() - a;
        if (snapshot_drifted(&before, "during the batch latency loop")) {
            fprintf(stderr, "%s: ABORT after %d submissions\n", name, measured);
            free(lat);
            (void)t.bo_free(t.ctx, arena_handle);
            nvmtl_live::phxn_close(&st);
            return 9;
        }
    }
    if (measured == 0) {
        free(lat);
        fprintf(stderr, "%s: the latency loop submitted nothing\n", name);
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 7;
    }
    qsort(lat, (size_t)measured, sizeof(double), cmp_double);
    const double median = lat[measured / 2];
    const double per_dispatch_us = median * 1000.0 / (double)steps;
    printf("%s: latency %d/%d submissions, median %.3f ms, min %.3f ms, max %.3f ms (%.3f us/dispatch)\n", name,
           measured, iters, median, lat[0], lat[measured - 1], per_dispatch_us);
    free(lat);

    /* The result must still be correct after the timing loop. */
    __sync_synchronize();
    {
        const uint32_t *c = (const uint32_t *)(cpu + kBatchOutputOffset);
        bad = 0;
        for (uint32_t i = 0; i < kStage1cElements; i++)
            if (c[i] != i + steps * (i * 3u)) bad++;
    }
    if (bad) {
        fprintf(stderr, "%s: %u elements wrong after the timing loop\n", name, bad);
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 8;
    }

    const int freed = t.bo_free(t.ctx, arena_handle);
    nvmtl_live::phxn_close(&st);
    printf("%s: teardown, arena %s\n", name, freed ? "freed" : "FREE FAILED");

    const Snapshot after = snapshot();
    if (!after.ok) { fprintf(stderr, "%s: cannot read the post-run snapshot\n", name); return 9; }
    print_snapshot("after ", &after);
    int moved = 0;
    if (after.ws != before.ws) {
        fprintf(stderr, "%s: WindowServer PID changed %d -> %d\n", name, (int)before.ws, (int)after.ws);
        moved = 1;
    }
    for (int i = 0; i < kFaultCount; i++) {
        if (after.fault[i] != before.fault[i]) {
            fprintf(stderr, "%s: fault counter %s moved %llu -> %llu\n", name, kFaultSysctls[i],
                    (unsigned long long)before.fault[i], (unsigned long long)after.fault[i]);
            moved = 1;
        }
    }
    if (moved) return 9;

    printf("RESULT: PASS - %s, %u dispatches (C = A + %u*B), %u/%u bit-exact, %d submissions, median %.3f ms "
           "(%.3f us/dispatch), 0 faults, WindowServer unchanged\n", name, steps, steps, kStage1cElements,
           kStage1cElements, measured, median, per_dispatch_us);
    return 0;
}

/* ---- Stage 2: the batched dependent-chain probe --------------------------------------------------------------------
 *
 * --mode batch-vecadd encodes N vecadd dispatches into ONE IB. The chain is a real dependency: dispatch 0 computes
 * C = A + B, and every later dispatch computes C = C + B, reading the C the previous dispatch wrote. After N steps
 * C[i] == A[i] + N*B[i]. Every step after the first therefore needs the inter-dispatch sync (EVENT_WRITE
 * CS_PARTIAL_FLUSH + ACQUIRE_MEM) for the next step to observe the previous one's stores, which is exactly the
 * data-visibility property Phase 2 proves bit-for-bit on hardware.
 *
 * Phase 1 was offline only. Phase 2 (owner-approved Option 1 on Item 92) enables the live path: --dry-run still
 * encodes and gates without a device, and without --dry-run the probe submits the chained IB on the compute queue
 * under the same abort discipline Stage 1B/1C use (the five fault counters and the WindowServer PID are sampled
 * before the run and after EVERY submission; any movement stops the run with exit 9 and nothing is retried).
 *
 * BATCH ARENA LAYOUT. A 64-dispatch IB is 2357 dwords (9428 bytes), far larger than the Stage 1C IB region, so the
 * batch path lays its own BO out differently: a 64 KiB IB window (0x1000..0x11000) holds up to 256 dispatches (the
 * encoder's cap; 256 dispatches is 9269 dwords = 37076 bytes), and the three data buffers follow. The constants and
 * the arena layout live beside the live runner, above. */

/* Build the chained batch into `ib`. `isa_va`, `a_va`, `b_va`, `out_va` are where each region is mapped, so the same
 * encoder serves the synthetic dry-run arena and the live BO. Returns the dword count, or 0 on any refusal. */
static uint32_t encode_batch_vecadd(uint64_t isa_va, uint64_t a_va, uint64_t b_va, uint64_t out_va,
                                    uint32_t steps, uint32_t *ib, uint32_t cap)
{
    nvmtl_pm4_batch b;
    if (nvmtl_pm4_batch_begin(&b, ib, cap) != NVMTL_PM4_OK) {
        fprintf(stderr, "batch-vecadd: batch_begin refused (cap %u)\n", cap);
        return 0;
    }

    for (uint32_t step = 0; step < steps; step++) {
        nvmtl_pm4_bda_dispatch d;
        memset(&d, 0, sizeof d);
        d.d.isa = nvmtl_gfx1103_vecadd_u32_isa;
        d.d.isa_dwords = NVMTL_GFX1103_VECADD_U32_ISA_DWORDS;
        d.d.isa_gpu_va = isa_va;
        d.d.rsrc1 = NVMTL_GFX1103_VECADD_U32_RSRC1;
        d.d.rsrc2 = NVMTL_GFX1103_VECADD_U32_RSRC2;
        d.d.rsrc3 = NVMTL_GFX1103_VECADD_U32_RSRC3;
        d.d.resource_limits = 0;
        d.d.wave_size = 32;
        d.d.tg_size[0] = 64; d.d.tg_size[1] = 1; d.d.tg_size[2] = 1;

        /* Step 0: C = A + B. Step k > 0: C = C + B, i.e. the A operand is the SAME buffer as C, so the kernel
         * accumulates into C. */
        const uint64_t step_a = (step == 0) ? a_va : out_va;
        const nvmtl_pm4_bda bdas[3] = {
            { .bda = step_a, .scalar = 0 },
            { .bda = b_va, .scalar = 0 },
            { .bda = out_va, .scalar = 0 },
        };
        d.d.n_user_data = nvmtl_pm4_build_bda_user_data(bdas, 3, 1, kStage1cElements, d.d.user_data);
        d.d.grid[0] = kStage1cGroups; d.d.grid[1] = 1; d.d.grid[2] = 1;

        /* Every step after the first depends on the previous one's stores. The same pipeline every step, so the
         * same_pipeline fast path is exercised for steps 1..N-1. */
        const int barrier = (step > 0);
        d.same_pipeline = (step > 0);
        if (nvmtl_pm4_batch_append_dispatch_bda(&b, &d, barrier) != NVMTL_PM4_OK) {
            fprintf(stderr, "batch-vecadd: append of step %u refused\n", step);
            nvmtl_pm4_batch_abort(&b);
            return 0;
        }
    }

    size_t n = 0;
    if (nvmtl_pm4_batch_end(&b, &n) != NVMTL_PM4_OK) {
        fprintf(stderr, "batch-vecadd: batch_end refused (the CP walk gate failed)\n");
        return 0;
    }
    return (uint32_t)n;
}

static void dump_batch_ib(const uint32_t *ib, uint32_t n, uint32_t steps)
{
    printf("batch-vecadd IB: %u dwords (%u bytes), %u chained dispatches, %u inter-dispatch barriers\n", n, n * 4u,
           steps, steps > 0 ? steps - 1u : 0u);
    uint32_t i = 0;
    uint32_t shown = 0;
    while (i < n) {
        const uint32_t h = ib[i];
        const uint32_t type = (h >> 30) & 3u;
        char note[80] = "";
        uint32_t step = 1;
        if (type == 3u) {
            const uint32_t op = (h >> 8) & 0xffu;
            const uint32_t count = (h >> 16) & 0x3fffu;
            if (op == NVMTL_PKT3_OP_DISPATCH_DIRECT) snprintf(note, sizeof note, "DISPATCH_DIRECT");
            else if (op == NVMTL_PKT3_OP_ACQUIRE_MEM) snprintf(note, sizeof note, "ACQUIRE_MEM");
            else if (op == NVMTL_PKT3_OP_EVENT_WRITE) snprintf(note, sizeof note, "EVENT_WRITE (CS_PARTIAL_FLUSH)");
            else if (op == NVMTL_PKT3_OP_SET_SH_REG) {
                const uint32_t reg = (i + 1 < n) ? ib[i + 1] : 0xFFFFFFFFu;
                snprintf(note, sizeof note, "SET_SH_REG reg=0x%03X", reg);
            } else if (op == NVMTL_PKT3_OP_SET_UCONFIG_REG) snprintf(note, sizeof note, "SET_UCONFIG_REG");
            else if (op == NVMTL_PKT3_OP_SET_SH_REG_INDEX) snprintf(note, sizeof note, "SET_SH_REG_INDEX");
            else if (op == NVMTL_PKT3_OP_NOP) snprintf(note, sizeof note, "NOP(count=0x%x)", count);
            else snprintf(note, sizeof note, "op=0x%02x", op);
            step = 1u + count + 1u;
            if (op == NVMTL_PKT3_OP_NOP && count == 0x3fffu) step = n - i;
        } else if (type == 0u) {
            snprintf(note, sizeof note, "PKT0 NOP(count=0x%x)", h & 0xffffu);
            step = 1u + (h & 0xffffu);
        } else if (type == 2u) {
            snprintf(note, sizeof note, "PKT2 filler");
        } else {
            snprintf(note, sizeof note, "PKT1 (illegal on a compute ring)");
        }
        /* The IB is large; print the first few dispatches in full, then summarise. */
        if (shown < 96u || (type == 3u && (ib[i] == NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH || (ib[i] >> 8 & 0xffu) == NVMTL_PKT3_OP_DISPATCH_DIRECT))) {
            printf("  [%05u] %08X  %s\n", i, h, note);
            for (uint32_t j = i + 1; j < i + step && j < n; j++) printf("  [%05u] %08X\n", j, ib[j]);
        }
        shown++;
        if (step == 0 || i + step > n) break;
        i += step;
    }
    if (shown > 96u) printf("  ... %u further packets (every barrier and DISPATCH_DIRECT shown above)\n", shown - 96u);
}

/* ---- Stage 2C: the Set-0 modes ------------------------------------------------------------------------------------
 *
 * set0-vecadd drives vecadd_set0_u32: the same C = A + B workload as Stage 1C, but the three buffers arrive as
 * DescriptorSet 0 storage-buffer descriptors (bindings 0, 1, 2) instead of push-constant BDAs. That is the
 * metal2vulkan `[[buffer(N)]]` ABI, and it is the shape a translated Metal compute kernel actually has.
 *
 * The descriptor table lives in its own VMID B BO in the kernel's HIGH window, because RADV passes the set pointer
 * as 32 bits and the shader rebuilds 0xFFFF8000 in the upper half (see nvmtl_gfx1103_vecadd_set0_u32.h and
 * nvmtl_native_vmid.h for the three-line proof from the compiler's own ISA and IR).
 *
 * set0-batch-vecadd chains N of those dispatches into ONE IB, with N-1 inter-dispatch barriers, through the BO
 * reuse pool and zero-copy native-backed buffers: the table BO and the three data BOs are acquired once and reused
 * for every dispatch, and no bytes are copied between host and GPUVM after the initial fill.
 *
 * Both modes encode and gate offline under --dry-run, which returns before the first IOKit call. */

/* Build the Set-0 dispatch for the vecadd workload. `table_va` and the three buffer addresses are where the caller
 * mapped them. */
static void set0_fill_dispatch(nvmtl_pm4_set0_dispatch *sd, uint64_t isa_va, uint64_t table_va, uint64_t a_va,
                               uint64_t b_va, uint64_t c_va)
{
    memset(sd, 0, sizeof *sd);
    sd->d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
    sd->d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
    sd->d.isa_gpu_va = isa_va;
    sd->d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
    sd->d.rsrc2 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC2;
    sd->d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
    sd->d.resource_limits = 0;
    sd->d.wave_size = 32;
    sd->d.tg_size[0] = 64; sd->d.tg_size[1] = 1; sd->d.tg_size[2] = 1;
    sd->d.grid[0] = kStage1cGroups; sd->d.grid[1] = 1; sd->d.grid[2] = 1;

    sd->table.table_va = table_va;
    sd->table.ptr_sgprs = NVMTL_GFX1103_VECADD_SET0_U32_SET0_NUM_SGPRS;
    sd->table.n_bindings = 3;
    sd->table.has_scalar = 1;
    sd->table.scalar = kStage1cElements;
    sd->table.binding[0] = (nvmtl_pm4_set0_binding){ a_va, kStage1cElements * 4u, 4u };
    sd->table.binding[1] = (nvmtl_pm4_set0_binding){ b_va, kStage1cElements * 4u, 4u };
    sd->table.binding[2] = (nvmtl_pm4_set0_binding){ c_va, kStage1cElements * 4u, 4u };
}

/* Encode one Set-0 dispatch into `ib`. Returns the dword count, or 0 on a refusal. */
static uint32_t encode_set0_single(uint64_t isa_va, uint64_t table_va, uint64_t a_va, uint64_t b_va, uint64_t c_va,
                                   uint32_t *ib, uint32_t cap)
{
    nvmtl_pm4_set0_dispatch sd;
    set0_fill_dispatch(&sd, isa_va, table_va, a_va, b_va, c_va);

    nvmtl_pm4_cmd cmd;
    if (nvmtl_pm4_begin(&cmd, ib, cap) != NVMTL_PM4_OK) return 0;
    const nvmtl_pm4_status st = nvmtl_pm4_emit_compute_dispatch_set0(&cmd, &sd);
    if (st != NVMTL_PM4_OK) {
        fprintf(stderr, "set0-vecadd: encode failed: %s\n", nvmtl_pm4_status_name(st));
        return 0;
    }
    return cmd.count_dwords;
}

/* Encode N chained Set-0 dispatches into ONE IB. Step 0 computes C = A + B; every later step computes C = C + B, so
 * the chain is a real dependency and every step after the first needs the inter-dispatch barrier.
 *
 * EACH STEP GETS ITS OWN TABLE SLOT. Step 0 binds A at binding 0; every later step binds C there instead. A shared
 * table would make all N steps read step 0's binding and the chain would compute A + B once, N times over -- which
 * is exactly what the first live 64-dispatch run did before the slot was added. `table_va` is the base of the table
 * BO; slot k is table_va + k*NVMTL_PM4_SET0_TABLE_ALIGN. Returns the dword count, or 0 on a refusal. */
static uint32_t encode_set0_batch(uint64_t isa_va, uint64_t table_va, uint64_t a_va, uint64_t b_va, uint64_t c_va,
                                  uint32_t steps, uint32_t *ib, uint32_t cap)
{
    nvmtl_pm4_batch b;
    if (nvmtl_pm4_batch_begin(&b, ib, cap) != NVMTL_PM4_OK) {
        fprintf(stderr, "set0-batch-vecadd: batch_begin refused (cap %u)\n", cap);
        return 0;
    }

    for (uint32_t step = 0; step < steps; step++) {
        nvmtl_pm4_set0_dispatch sd;
        /* Step 0 reads A; every later step reads C, which is the previous step's output. The C binding is the same
         * buffer as the A binding from step 1 on, which is what makes the chain accumulate. */
        const uint64_t step_a = (step == 0) ? a_va : c_va;
        const uint64_t slot_va = table_va + (uint64_t)step * NVMTL_PM4_SET0_TABLE_ALIGN;
        set0_fill_dispatch(&sd, isa_va, slot_va, step_a, b_va, c_va);

        const int barrier = (step > 0);
        const int same_pipeline = (step > 0);
        const nvmtl_pm4_status st = nvmtl_pm4_batch_append_dispatch_set0(&b, &sd, barrier, same_pipeline);
        if (st != NVMTL_PM4_OK) {
            fprintf(stderr, "set0-batch-vecadd: append of step %u refused: %s\n", step, nvmtl_pm4_status_name(st));
            nvmtl_pm4_batch_abort(&b);
            return 0;
        }
    }

    size_t n = 0;
    if (nvmtl_pm4_batch_end(&b, &n) != NVMTL_PM4_OK) {
        fprintf(stderr, "set0-batch-vecadd: batch_end refused (the CP walk gate failed)\n");
        return 0;
    }
    return (uint32_t)n;
}

/* The Set-0 arena, for the offline dry run. One representative high-window layout, so the bytes the dry run walks
 * are the shape the live run produces. The dry run's layout mirrors the live one's two-window split: the ISA and the
 * IB in a low region, the table and the three buffers in the high window. */
static const uint64_t kSet0IsaOffset    = 0x0000;
static const uint64_t kSet0TableOffset  = 0x8000;   /* the descriptor table: 64-byte aligned */
static const uint64_t kSet0OutputOffset = 0x10000;
static const uint64_t kSet0InputAOffset = 0x14000;
static const uint64_t kSet0InputBOffset = 0x18000;
/* The dry run's representative high-window base: the shape a 32-bit descriptor pointer needs. */
static const uint64_t kSet0HighBase     = 0xFFFF800000000000ull;

/* Walk a Set-0 IB with the same rules the Stage 1C/2 gates use, and report the dispatch and barrier counts. */
static int set0_ib_is_proven(const uint32_t *ib, uint32_t n, const char *what, uint32_t expect_dispatches,
                             uint32_t *out_dispatches, uint32_t *out_barriers)
{
    size_t bad_at = 0;
    if (nvmtl_pm4_validate_ib(ib, n, &bad_at) != NVMTL_PM4_OK) {
        fprintf(stderr, "%s: CP packet walk REFUSED the IB at dword %zu (header 0x%08X)\n", what, bad_at,
                ib[bad_at]);
        return 0;
    }
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++) {
        if (ib[i] != nvmtl_pm4_stage1c_preamble[i]) {
            fprintf(stderr, "%s: preamble dword %u is 0x%08X, the proven value is 0x%08X\n", what, i, ib[i],
                    nvmtl_pm4_stage1c_preamble[i]);
            return 0;
        }
    }
    uint32_t dispatches = 0, barriers = 0, i = 0;
    while (i < n) {
        const uint32_t h = ib[i];
        const uint32_t op = (h >> 8) & 0xffu;
        const uint32_t count = (h >> 16) & 0x3fffu;
        if (op == NVMTL_PKT3_OP_NOP && count == 0x3fffu) break;
        if (op == NVMTL_PKT3_OP_DISPATCH_DIRECT) {
            dispatches++;
            const uint32_t init = ib[i + 4u];
            if (init != (NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN)) {
                fprintf(stderr, "%s: dispatch at dword %u has initiator 0x%x, not CS_W32_EN\n", what, i, init);
                return 0;
            }
        }
        if (h == NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH) {
            barriers++;
            if (ib[i + 1u] != NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH) {
                fprintf(stderr, "%s: EVENT_WRITE at dword %u has payload 0x%08X\n", what, i, ib[i + 1u]);
                return 0;
            }
        }
        i += 1u + count + 1u;
    }
    if (out_dispatches) *out_dispatches = dispatches;
    if (out_barriers) *out_barriers = barriers;
    if (dispatches != expect_dispatches) {
        fprintf(stderr, "%s: walked %u dispatches, expected %u\n", what, dispatches, expect_dispatches);
        return 0;
    }
    return 1;
}

/* The dry run for both Set-0 modes: encode, walk, and verify the table and user data without touching a device. */
static int set0_dry_run(int batch_mode, uint32_t steps, int dump)
{
    const char *what = batch_mode ? "set0-batch-vecadd" : "set0-vecadd";
    const uint64_t base = kSet0HighBase;
    const uint64_t isa_va = base + kSet0IsaOffset;
    const uint64_t table_va = base + kSet0TableOffset;
    const uint64_t a_va = base + kSet0InputAOffset;
    const uint64_t b_va = base + kSet0InputBOffset;
    const uint64_t c_va = base + kSet0OutputOffset;

    printf("native_compute_probe: Stage 2C OFFLINE dry run, mode=%s%s (no IOKit, no GPU)\n", what,
           batch_mode ? "" : " (single dispatch)");

    /* The descriptor table the dispatch will carry, written exactly as the runtime writes it. */
    {
        nvmtl_pm4_set0_dispatch sd;
        set0_fill_dispatch(&sd, isa_va, table_va, a_va, b_va, c_va);
        uint8_t table[256];
        if (nvmtl_pm4_write_set0_table(&sd.table, table, sizeof table) != NVMTL_PM4_OK) {
            fprintf(stderr, "%s: the descriptor table was refused\n", what);
            return 6;
        }
        const uint32_t *w = (const uint32_t *)table;
        printf("table: 3 bindings at 0x%llx (bindings 0/1/2 at +0/+16/+32)\n",
               (unsigned long long)table_va);
        for (uint32_t i = 0; i < 3; i++) {
            if (w[i * 4 + 3] != NVMTL_GFX11_WORD3_UINT_BUF) {
                fprintf(stderr, "%s: binding %u word3 is 0x%08X, expected the proven 0x%08X\n", what, i,
                        w[i * 4 + 3], NVMTL_GFX11_WORD3_UINT_BUF);
                return 6;
            }
            printf("  binding %u: base=0x%08X%04X stride=%u records=%u word3=0x%08X\n", i, w[i * 4 + 1] & 0xFFFFu,
                   w[i * 4 + 0], (w[i * 4 + 1] >> 16) & 0x3FFFu, w[i * 4 + 2], w[i * 4 + 3]);
        }
    }

    static uint32_t ib[16384];
    const uint32_t n = batch_mode
        ? encode_set0_batch(isa_va, table_va, a_va, b_va, c_va, steps, ib, 16384)
        : encode_set0_single(isa_va, table_va, a_va, b_va, c_va, ib, 16384);
    if (!n) return 6;

    uint32_t dispatches = 0, barriers = 0;
    if (!set0_ib_is_proven(ib, n, what, batch_mode ? steps : 1u, &dispatches, &barriers)) return 6;

    printf("encoded: %u dwords (%u bytes), %u dispatch(es), %u inter-dispatch barrier(s)\n", n, n * 4u, dispatches,
           barriers);
    printf("preamble: %u dwords match the hardware-proven packet (emitted once)\n",
           nvmtl_pm4_stage1c_preamble_dwords);
    printf("descriptor table: VMID B high-window address 0x%llx (a 32-bit set pointer needs 0x%08X in the high half)\n",
           (unsigned long long)table_va, NVMTL_PM4_DESC_PTR_HIGH);
    printf("user data: USER_DATA_0 = 0x%08X (the table's low half), USER_DATA_1 = %u (the count)\n",
           (uint32_t)(table_va & 0xFFFFFFFFu), kStage1cElements);
    printf("walk: CP packet-walk gate PASS over all %u dwords, terminator clean\n", n);
    if (dump) {
        for (uint32_t i = 0; i < n; i++) printf("  [%05u] %08X\n", i, ib[i]);
    }
    printf("RESULT: PASS - offline encode of the %s Set-0 kernel, no device opened\n", what);
    return 0;
}

/* ---- Stage 2C: the live Set-0 run ----------------------------------------------------------------------------------
 *
 * The descriptor table and the three data buffers all live in the kernel's HIGH window, because a 32-bit descriptor
 * pointer can only name 0xFFFF8000_xxxxxxxx. The ISA and the IB stay in the LOW window, where every Stage 1B/1C/2
 * submission has always put them, so the proven layout is untouched.
 *
 * ABORT DISCIPLINE is Stage 1B/1C/2's, unchanged: the five fault counters and the WindowServer PID are sampled
 * before the run and after EVERY submission; any movement stops the run with exit 9 and nothing is retried. */

/* One arena BO holds the ISA and the IB (low window); another holds the table and the three data buffers (high
 * window). Two BOs rather than one because the two windows are separate GPUVM ranges.
 *
 *   low BO, 0x0000..0x10000   ISA (4096) + IB (up to 0xF000 = 61440 bytes = 15360 dwords)
 *   high BO, 0x0000..0x14000  table slots (0x0000..0x4000, 256 x 64B) + C (0x4000) + A (0x8000) + B (0xC000)
 *
 * The IB region is sized for the encoder's 256-dispatch cap, not just for one dispatch: a 64-dispatch Set-0 batch is
 * 1397 dwords (5588 bytes), and the Stage 2 BDA batch at 256 dispatches is 9269 dwords (37076 bytes) -- which is why
 * the low BO is 0x10000 here rather than the 0x2000 a single dispatch needs. Sizing it too small is not a fault, but
 * it IS a refusal (the transport rejects an IB that runs past its BO), so the probe must not be the thing that caps
 * the batch.
 *
 * The table region holds one 64-byte table per dispatch (256 x 64 = 16 KiB) because a chained batch binds a
 * different buffer at each step and therefore needs a different table at each step. */
static const uint64_t kSet0LowBytes      = 0x10000;
static const uint64_t kSet0LowIsaOffset  = 0x0000;
static const uint64_t kSet0LowIbOffset   = 0x1000;
static const uint64_t kSet0HighBytes     = 0x14000;
static const uint64_t kSet0HighTableOff  = 0x0000;
static const uint64_t kSet0HighCOff      = 0x4000;
static const uint64_t kSet0HighAOff      = 0x8000;
static const uint64_t kSet0HighBOff      = 0xC000;

static void set0_stage_inputs(uint8_t *high)
{
    uint32_t *a = (uint32_t *)(high + kSet0HighAOff);
    uint32_t *b = (uint32_t *)(high + kSet0HighBOff);
    uint32_t *c = (uint32_t *)(high + kSet0HighCOff);
    for (uint32_t i = 0; i < kStage1cElements; i++) {
        a[i] = i;
        b[i] = i * 3u;          /* A[i] + B[i] == i * 4 */
        c[i] = 0xDEADBEEFu;
    }
}

static uint32_t set0_check(uint8_t *high, uint32_t steps, uint32_t *first_bad, uint32_t *first_want,
                           uint32_t *first_got)
{
    const uint32_t *c = (const uint32_t *)(high + kSet0HighCOff);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < kStage1cElements; i++) {
        /* Step 0 computes C = A + B; each later step computes C = C + B. After N steps: A[i] + N*B[i]. */
        const uint32_t want = i + steps * (i * 3u);
        if (c[i] != want) {
            if (!bad) { *first_bad = i; *first_want = want; *first_got = c[i]; }
            bad++;
        }
    }
    return bad;
}

static int run_set0_live(int batch_mode, uint32_t steps, int iters, const Snapshot &before)
{
    const char *name = batch_mode ? "set0-batch-vecadd" : "set0-vecadd";
    const uint32_t dispatches_per_submit = batch_mode ? steps : 1u;

    nvmtl_live::PhxnState st;
    if (!nvmtl_live::phxn_open(&st)) { fprintf(stderr, "%s: cannot open PhxBringup\n", name); return 3; }
    printf("%s: PhxBringup opened, context=%u\n", name, st.context);

    /* The high window is a precondition, not an optimisation: without it a 32-bit set pointer cannot be served. */
    if (!nvmtl_live::phxn_set_high_window(&st)) {
        fprintf(stderr, "%s: the kernel reports no usable high GPUVM window -- refusing to place a Set-0 table\n",
                name);
        nvmtl_live::phxn_close(&st);
        return 3;
    }
    printf("%s: high window 0x%llx..0x%llx, first placement 0x%llx\n", name,
           (unsigned long long)st.high_first, (unsigned long long)st.high_last,
           (unsigned long long)st.high_next);

    nvmtl_pm4_transport t = nvmtl_live::phxn_transport_ops(&st);
    uint32_t ctx = 0;
    if (!t.ctx_create(t.ctx, &ctx)) {
        fprintf(stderr, "%s: ctx_create failed\n", name);
        nvmtl_live::phxn_close(&st);
        return 5;
    }

    /* Low window: the ISA and the IB. */
    uint32_t low_handle = 0;
    uint64_t low_va = 0, low_size = 0;
    if (!t.bo_alloc(t.ctx, kSet0LowBytes, 4096, 0, &low_handle, &low_va, &low_size)) {
        fprintf(stderr, "%s: low-window BO allocation failed\n", name);
        nvmtl_live::phxn_close(&st);
        return 5;
    }
    /* High window: the descriptor table and the three data buffers. */
    st.next_high = 1;
    uint32_t high_handle = 0;
    uint64_t high_va = 0, high_size = 0;
    const int high_ok = t.bo_alloc(t.ctx, kSet0HighBytes, 4096, 0, &high_handle, &high_va, &high_size);
    st.next_high = 0;
    if (!high_ok) {
        fprintf(stderr, "%s: high-window BO allocation failed\n", name);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 5;
    }
    printf("%s: low BO handle=%u va=0x%llx; high BO handle=%u va=0x%llx\n", name, low_handle,
           (unsigned long long)low_va, high_handle, (unsigned long long)high_va);

    if ((uint32_t)(high_va >> 32) != NVMTL_PM4_DESC_PTR_HIGH) {
        fprintf(stderr, "%s: the high BO landed at 0x%llx, whose high half is 0x%08X, not 0x%08X -- refusing\n",
                name, (unsigned long long)high_va, (uint32_t)(high_va >> 32), NVMTL_PM4_DESC_PTR_HIGH);
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 5;
    }

    uint8_t *low = nullptr, *high = nullptr;
    for (uint32_t i = 0; i < st.n_entries; i++) {
        if (st.entries[i].handle == low_handle) low = (uint8_t *)st.entries[i].cpu;
        if (st.entries[i].handle == high_handle) high = (uint8_t *)st.entries[i].cpu;
    }
    if (!low || !high) {
        fprintf(stderr, "%s: a BO has no CPU mapping\n", name);
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 5;
    }

    const uint64_t isa_va = low_va + kSet0LowIsaOffset;
    const uint64_t ib_va = low_va + kSet0LowIbOffset;
    const uint64_t table_va = high_va + kSet0HighTableOff;
    const uint64_t a_va = high_va + kSet0HighAOff;
    const uint64_t b_va = high_va + kSet0HighBOff;
    const uint64_t c_va = high_va + kSet0HighCOff;

    /* ---- stage the ISA, the inputs and the descriptor table ---- */
    memset(low, 0, (size_t)kSet0LowBytes);
    memset(high, 0, (size_t)kSet0HighBytes);
    memcpy(low + kSet0LowIsaOffset, nvmtl_gfx1103_vecadd_set0_u32_isa,
           NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS * 4u);
    set0_stage_inputs(high);

    {
        /* One table slot per dispatch, exactly as the encoder points each dispatch at. Writing only slot 0 would
         * make a chained batch read step 0's bindings at every step, which is the bug the first live 64-dispatch
         * run exposed. */
        for (uint32_t step = 0; step < dispatches_per_submit; step++) {
            nvmtl_pm4_set0_dispatch sd;
            const uint64_t step_a = (step == 0) ? a_va : c_va;
            const uint64_t slot_va = table_va + (uint64_t)step * NVMTL_PM4_SET0_TABLE_ALIGN;
            set0_fill_dispatch(&sd, isa_va, slot_va, step_a, b_va, c_va);
            uint8_t *slot = high + kSet0HighTableOff + (size_t)step * NVMTL_PM4_SET0_TABLE_ALIGN;
            if (kSet0HighTableOff + (uint64_t)(step + 1u) * NVMTL_PM4_SET0_TABLE_ALIGN > kSet0HighCOff) {
                fprintf(stderr, "%s: %u table slots do not fit the table region\n", name, dispatches_per_submit);
                (void)t.bo_free(t.ctx, high_handle);
                (void)t.bo_free(t.ctx, low_handle);
                nvmtl_live::phxn_close(&st);
                return 6;
            }
            if (nvmtl_pm4_write_set0_table(&sd.table, slot, NVMTL_PM4_SET0_TABLE_ALIGN) != NVMTL_PM4_OK) {
                fprintf(stderr, "%s: descriptor table slot %u was refused\n", name, step);
                (void)t.bo_free(t.ctx, high_handle);
                (void)t.bo_free(t.ctx, low_handle);
                nvmtl_live::phxn_close(&st);
                return 6;
            }
        }
        printf("%s: wrote %u descriptor table slot(s) at 0x%llx\n", name, dispatches_per_submit,
               (unsigned long long)table_va);
    }

    /* ---- encode the whole submission ---- */
    static uint32_t ib[16384];
    const uint32_t ib_dwords = batch_mode
        ? encode_set0_batch(isa_va, table_va, a_va, b_va, c_va, steps, ib, 16384)
        : encode_set0_single(isa_va, table_va, a_va, b_va, c_va, ib, 16384);
    if (!ib_dwords) {
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 6;
    }

    /* THE GATE. Re-run the whole-IB walk on the bytes that are about to reach the CP. */
    uint32_t walked_dispatches = 0, walked_barriers = 0;
    if (!set0_ib_is_proven(ib, ib_dwords, name, dispatches_per_submit, &walked_dispatches, &walked_barriers)) {
        fprintf(stderr, "%s: REFUSING to submit: the encoded IB is not a clean CP packet stream\n", name);
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 6;
    }
    printf("%s: gate PASS - %u dwords, %u dispatch(es), %u barrier(s)\n", name, ib_dwords, walked_dispatches,
           walked_barriers);

    /* The IB must fit the low BO, or the transport will (correctly) refuse the submit. Checking here turns that
     * refusal into a clear message before any device call, rather than a bare "submit failed". */
    if (kSet0LowIbOffset + (uint64_t)ib_dwords * 4u > kSet0LowBytes) {
        fprintf(stderr, "%s: the IB is %u bytes but the low BO's IB window is %llu bytes -- refusing\n", name,
                ib_dwords * 4u, (unsigned long long)(kSet0LowBytes - kSet0LowIbOffset));
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 6;
    }

    memcpy(low + kSet0LowIbOffset, ib, ib_dwords * sizeof(uint32_t));
    __sync_synchronize();

    /* ---- one submission ---- */
    uint64_t seq = 0;
    const double t0 = now_ms();
    if (!t.submit_ib(t.ctx, ctx, ib_va, ib_dwords, NVMTL_PM4_IP_COMPUTE, &seq)) {
        fprintf(stderr, "%s: submit failed\n", name);
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 7;
    }
    int retired = 0;
    if (!t.wait_seq(t.ctx, seq, PHXN_WAIT_CAP_NS, &retired) || !retired) {
        fprintf(stderr, "%s: fence did not retire (seq=%llu)\n", name, (unsigned long long)seq);
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 7;
    }
    const double t1 = now_ms();
    printf("%s: submit seq=%llu retired, first submit-to-fence %.3f ms\n", name, (unsigned long long)seq, t1 - t0);

    /* The first submission is the risky one: check the counters BEFORE any repeat. */
    if (snapshot_drifted(&before, "after the first Set-0 submit")) {
        fprintf(stderr, "%s: ABORT after the first submit\n", name);
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 9;
    }

    /* ---- readback ---- */
    __sync_synchronize();
    uint32_t first_bad = 0, first_want = 0, first_got = 0;
    uint32_t bad = set0_check(high, dispatches_per_submit, &first_bad, &first_want, &first_got);
    printf("%s: readback %u/%u elements match (C[i] == A[i] + %u*B[i]), %u mismatches", name,
           kStage1cElements - bad, kStage1cElements, dispatches_per_submit, bad);
    if (bad) printf(" (first bad index %u: got 0x%08X, want 0x%08X)", first_bad, first_got, first_want);
    printf("\n");
    if (bad) {
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 8;
    }

    /* ---- N submissions ---- */
    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) {
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 5;
    }
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        uint32_t *c = (uint32_t *)(high + kSet0HighCOff);
        for (uint32_t k = 0; k < kStage1cElements; k++) c[k] = 0xDEADBEEFu;
        __sync_synchronize();
        const double a = now_ms();
        uint64_t s2 = 0;
        if (!t.submit_ib(t.ctx, ctx, ib_va, ib_dwords, NVMTL_PM4_IP_COMPUTE, &s2)) break;
        int r2 = 0;
        if (!t.wait_seq(t.ctx, s2, PHXN_WAIT_CAP_NS, &r2) || !r2) break;
        lat[measured++] = now_ms() - a;
        if (snapshot_drifted(&before, "during the Set-0 latency loop")) {
            fprintf(stderr, "%s: ABORT after %d submissions\n", name, measured);
            free(lat);
            (void)t.bo_free(t.ctx, high_handle);
            (void)t.bo_free(t.ctx, low_handle);
            nvmtl_live::phxn_close(&st);
            return 9;
        }
    }
    if (measured == 0) {
        free(lat);
        fprintf(stderr, "%s: the latency loop submitted nothing\n", name);
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 7;
    }
    qsort(lat, (size_t)measured, sizeof(double), cmp_double);
    const double median = lat[measured / 2];
    const double per_dispatch_us = median * 1000.0 / (double)dispatches_per_submit;
    printf("%s: latency %d/%d submissions, median %.3f ms, min %.3f ms, max %.3f ms (%.3f us/dispatch)\n", name,
           measured, iters, median, lat[0], lat[measured - 1], per_dispatch_us);
    free(lat);

    /* The result must still be correct after the timing loop. */
    __sync_synchronize();
    bad = set0_check(high, dispatches_per_submit, &first_bad, &first_want, &first_got);
    if (bad) {
        fprintf(stderr, "%s: %u elements wrong after the timing loop\n", name, bad);
        (void)t.bo_free(t.ctx, high_handle);
        (void)t.bo_free(t.ctx, low_handle);
        nvmtl_live::phxn_close(&st);
        return 8;
    }

    const int freed_high = t.bo_free(t.ctx, high_handle);
    const int freed_low = t.bo_free(t.ctx, low_handle);
    nvmtl_live::phxn_close(&st);
    printf("%s: teardown, high BO %s, low BO %s\n", name, freed_high ? "freed" : "FREE FAILED",
           freed_low ? "freed" : "FREE FAILED");

    const Snapshot after = snapshot();
    if (!after.ok) { fprintf(stderr, "%s: cannot read the post-run snapshot\n", name); return 9; }
    print_snapshot("after ", &after);
    int moved = 0;
    if (after.ws != before.ws) {
        fprintf(stderr, "%s: WindowServer PID changed %d -> %d\n", name, (int)before.ws, (int)after.ws);
        moved = 1;
    }
    for (int i = 0; i < kFaultCount; i++) {
        if (after.fault[i] != before.fault[i]) {
            fprintf(stderr, "%s: fault counter %s moved %llu -> %llu\n", name, kFaultSysctls[i],
                    (unsigned long long)before.fault[i], (unsigned long long)after.fault[i]);
            moved = 1;
        }
    }
    if (moved) return 9;

    printf("RESULT: PASS - %s, %u dispatch(es), %u/%u bit-exact, %d submissions, median %.3f ms "
           "(%.3f us/dispatch), 0 faults, WindowServer unchanged\n", name, dispatches_per_submit,
           kStage1cElements, kStage1cElements, measured, median, per_dispatch_us);
    return 0;
}


/* =================================================================================================================
 * Stage 2D: MPS/CoreML-shaped Wave32 Set-0 kernels, the true async multi-CB pipeline, and live verification.
 *
 * Three new modes, all with the same abort discipline as the stages above (the five debug.phx* counters and the
 * WindowServer PID are sampled before the run and after EVERY submission; drift exits 9 and nothing is retried):
 *
 *   --mode matmul      128x128 fp32 C = A*B, 16x16 workgroup, LDS tiling + barrier()
 *   --mode conv2d      3x3 NCHW conv, C_in=16 C_out=16 H=32 W=32, pad/stride 1, bias + ReLU
 *   --mode reduce-f32  65536 fp32 sum + max -> 256 workgroup partials, 64-thread LDS tree reduction
 *   --mode async-pipeline  N concurrent vecadd_set0 command buffers through nvmtl_native_async + nvmtl_pm4_phxn_c;
 *                          verifies cross-CB nvmtl_native_event ordering, FIFO completion callbacks and bit-exact
 *                          readback on every CB, then compares the async ring against synchronous per-CB submits.
 *
 * Every mode has an offline --dry-run that encodes, checks the ABI classification and walks the CP packet stream with
 * ZERO IOKit calls. The live path uses the pure-C PhxNativeABI transport (nvmtl_pm4_phxn_c), never the live bundle.
 * ================================================================================================================= */

struct ProbeKernel {
    const char *name;
    const uint32_t *isa;
    uint32_t isa_dwords, rsrc1, rsrc2, rsrc3, user_sgpr, lds_bytes, set0_num_sgprs;
    const uint32_t *spv;
    size_t spv_bytes;
    uint32_t n_bindings;
    uint64_t buf_bytes[4];
    uint32_t tg[3], grid[3];
    int out_begin, n_out;
};

static int probe_kernel_get(const char *name, ProbeKernel *k)
{
    memset(k, 0, sizeof *k);
    if (!strcmp(name, "matmul")) {
        k->name = "matmul_f32";
        k->isa = nvmtl_gfx1103_matmul_f32_isa;
        k->isa_dwords = NVMTL_GFX1103_MATMUL_F32_ISA_DWORDS;
        k->rsrc1 = NVMTL_GFX1103_MATMUL_F32_RSRC1;
        k->rsrc2 = NVMTL_GFX1103_MATMUL_F32_RSRC2;
        k->rsrc3 = NVMTL_GFX1103_MATMUL_F32_RSRC3;
        k->user_sgpr = NVMTL_GFX1103_MATMUL_F32_USER_SGPR;
        k->lds_bytes = NVMTL_GFX1103_MATMUL_F32_LDS_BYTES;
        k->set0_num_sgprs = NVMTL_GFX1103_MATMUL_F32_SET0_NUM_SGPRS;
        k->spv = nvmtl_gfx1103_matmul_f32_spv;
        k->spv_bytes = sizeof nvmtl_gfx1103_matmul_f32_spv;
        k->n_bindings = 3;
        for (int i = 0; i < 3; i++) k->buf_bytes[i] = 128u * 128u * 4u;
        k->tg[0] = 16; k->tg[1] = 16; k->tg[2] = 1;
        k->grid[0] = 8; k->grid[1] = 8; k->grid[2] = 1;
        k->out_begin = 2; k->n_out = 1;
        return 1;
    }
    if (!strcmp(name, "conv2d")) {
        k->name = "conv2d_f32";
        k->isa = nvmtl_gfx1103_conv2d_f32_isa;
        k->isa_dwords = NVMTL_GFX1103_CONV2D_F32_ISA_DWORDS;
        k->rsrc1 = NVMTL_GFX1103_CONV2D_F32_RSRC1;
        k->rsrc2 = NVMTL_GFX1103_CONV2D_F32_RSRC2;
        k->rsrc3 = NVMTL_GFX1103_CONV2D_F32_RSRC3;
        k->user_sgpr = NVMTL_GFX1103_CONV2D_F32_USER_SGPR;
        k->lds_bytes = NVMTL_GFX1103_CONV2D_F32_LDS_BYTES;
        k->set0_num_sgprs = NVMTL_GFX1103_CONV2D_F32_SET0_NUM_SGPRS;
        k->spv = nvmtl_gfx1103_conv2d_f32_spv;
        k->spv_bytes = sizeof nvmtl_gfx1103_conv2d_f32_spv;
        k->n_bindings = 4;
        k->buf_bytes[0] = 16u * 32u * 32u * 4u;
        k->buf_bytes[1] = 16u * 16u * 9u * 4u;
        k->buf_bytes[2] = 16u * 4u;
        k->buf_bytes[3] = 16u * 32u * 32u * 4u;
        k->tg[0] = 8; k->tg[1] = 8; k->tg[2] = 1;
        k->grid[0] = 4; k->grid[1] = 4; k->grid[2] = 16;
        k->out_begin = 3; k->n_out = 1;
        return 1;
    }
    if (!strcmp(name, "reduce-f32")) {
        k->name = "reduce_f32";
        k->isa = nvmtl_gfx1103_reduce_f32_isa;
        k->isa_dwords = NVMTL_GFX1103_REDUCE_F32_ISA_DWORDS;
        k->rsrc1 = NVMTL_GFX1103_REDUCE_F32_RSRC1;
        k->rsrc2 = NVMTL_GFX1103_REDUCE_F32_RSRC2;
        k->rsrc3 = NVMTL_GFX1103_REDUCE_F32_RSRC3;
        k->user_sgpr = NVMTL_GFX1103_REDUCE_F32_USER_SGPR;
        k->lds_bytes = NVMTL_GFX1103_REDUCE_F32_LDS_BYTES;
        k->set0_num_sgprs = NVMTL_GFX1103_REDUCE_F32_SET0_NUM_SGPRS;
        k->spv = nvmtl_gfx1103_reduce_f32_spv;
        k->spv_bytes = sizeof nvmtl_gfx1103_reduce_f32_spv;
        k->n_bindings = 3;
        k->buf_bytes[0] = 65536u * 4u;
        k->buf_bytes[1] = 256u * 4u;
        k->buf_bytes[2] = 256u * 4u;
        k->tg[0] = 64; k->tg[1] = 1; k->tg[2] = 1;
        k->grid[0] = 256; k->grid[1] = 1; k->grid[2] = 1;
        k->out_begin = 1; k->n_out = 2;
        return 1;
    }
    return 0;
}

static void probe_grid_words(const ProbeKernel *k, uint32_t block[12])
{
    for (int d = 0; d < 3; d++) block[d] = k->grid[d] * k->tg[d];
    block[3] = block[4] = block[5] = 0;
    block[6] = block[7] = block[8] = 0;
    block[9] = k->grid[0]; block[10] = k->grid[1]; block[11] = k->grid[2];
}

static int probe_kernel_abi(const ProbeKernel *k, nvmtl_native_shader_facts *f, uint32_t *scalars,
                            uint32_t *n_scalars)
{
    if (!nvmtl_native_facts_from_spirv(k->spv, k->spv_bytes, f)) return 0;
    f->wave32 = 1;
    f->user_sgpr = k->user_sgpr;
    f->lds_bytes = k->lds_bytes;
    f->isa_256_aligned = 1;
    f->set0_ptr_sgprs = k->set0_num_sgprs;
    f->set0_user_sgpr = 0;
    const int kind_ok = nvmtl_native_abi_classify(f) == NVMTL_NATIVE_ABI_SET0_STORAGE &&
                        nvmtl_native_abi_eligible(f) == NVMTL_NATIVE_OK;
    uint32_t block[12];
    probe_grid_words(k, block);
    const uint32_t n = nvmtl_native_abi_pack_scalars(f, block, 12, scalars, NVMTL_PM4_MAX_USER_DATA);
    if (n != f->pc_scalar_used) return 0;
    if (f->user_sgpr != f->set0_ptr_sgprs + f->pc_scalar_used) return 0;
    *n_scalars = n;
    return kind_ok;
}

static int operator_dry_run(const ProbeKernel *k)
{
    printf("native_compute_probe: Stage 2D OFFLINE dry run, mode=%s (no IOKit, no GPU)\n", k->name);
    nvmtl_native_shader_facts f;
    uint32_t scalars[NVMTL_PM4_MAX_USER_DATA];
    uint32_t n_scalars = 0;
    if (!probe_kernel_abi(k, &f, scalars, &n_scalars)) {
        fprintf(stderr, "%s: ABI classification/eligibility REFUSED (kind %s, eligible %s)\n", k->name,
                nvmtl_native_abi_kind_name(nvmtl_native_abi_classify(&f)),
                nvmtl_native_fallback_name(nvmtl_native_abi_eligible(&f)));
        return 6;
    }
    printf("%s: ABI %s, %u Set-0 bindings, %u used push constants (mask 0x%X), USER_SGPR %u, LDS %u, ISA %u dwords\n",
           k->name, nvmtl_native_abi_kind_name(nvmtl_native_abi_classify(&f)), f.set0_storage_buffers,
           f.pc_scalar_used, f.pc_scalar_mask, f.user_sgpr, f.lds_bytes, k->isa_dwords);
    printf("%s: shape tg %ux%ux%u grid %ux%ux%u, %u buffers", k->name, k->tg[0], k->tg[1], k->tg[2],
           k->grid[0], k->grid[1], k->grid[2], k->n_bindings);
    for (uint32_t b = 0; b < k->n_bindings; b++) printf(" %llu", (unsigned long long)k->buf_bytes[b]);
    printf(" bytes\n");

    const uint64_t table_va = 0xFFFF800000010000ull;
    nvmtl_pm4_set0_dispatch sd;
    memset(&sd, 0, sizeof sd);
    sd.d.isa = k->isa;
    sd.d.isa_dwords = k->isa_dwords;
    sd.d.isa_gpu_va = 0x0000000100000000ull;
    sd.d.rsrc1 = k->rsrc1; sd.d.rsrc2 = k->rsrc2; sd.d.rsrc3 = k->rsrc3;
    sd.d.wave_size = 32;
    for (int d = 0; d < 3; d++) { sd.d.tg_size[d] = k->tg[d]; sd.d.grid[d] = k->grid[d]; }
    sd.table.table_va = table_va;
    sd.table.ptr_sgprs = k->set0_num_sgprs;
    sd.table.n_bindings = k->n_bindings;
    sd.table.n_scalars = n_scalars;
    for (uint32_t i = 0; i < n_scalars; i++) sd.table.scalars[i] = scalars[i];
    for (uint32_t b = 0; b < k->n_bindings; b++) {
        sd.table.binding[b].gpu_va = 0x0000000100020000ull + (uint64_t)b * 0x100000ull;
        sd.table.binding[b].size_bytes = k->buf_bytes[b];
        sd.table.binding[b].stride_bytes = 4u;
    }
    if (nvmtl_pm4_set0_validate(&sd) != NVMTL_PM4_OK) {
        fprintf(stderr, "%s: Set-0 validation refused the dispatch\n", k->name);
        return 6;
    }
    static uint8_t table[512];
    memset(table, 0, sizeof table);
    if (nvmtl_pm4_write_set0_table(&sd.table, table, sizeof table) != NVMTL_PM4_OK) {
        fprintf(stderr, "%s: descriptor table write refused\n", k->name);
        return 6;
    }
    const uint32_t *tw = (const uint32_t *)table;
    for (uint32_t b = 0; b < k->n_bindings; b++) {
        if (tw[b * 4u + 3u] != NVMTL_GFX11_WORD3_UINT_BUF) {
            fprintf(stderr, "%s: binding %u word3 0x%08X is not the proven V#\n", k->name, b, tw[b * 4u + 3u]);
            return 6;
        }
    }
    static uint32_t ib[2048];
    nvmtl_pm4_cmd cmd;
    if (nvmtl_pm4_begin(&cmd, ib, sizeof ib / sizeof ib[0]) != NVMTL_PM4_OK ||
        nvmtl_pm4_emit_compute_dispatch_set0(&cmd, &sd) != NVMTL_PM4_OK) {
        fprintf(stderr, "%s: encode failed\n", k->name);
        return 6;
    }
    size_t bad_at = 0;
    if (nvmtl_pm4_validate_ib(ib, cmd.count_dwords, &bad_at) != NVMTL_PM4_OK) {
        fprintf(stderr, "%s: CP packet walk refused dword %zu\n", k->name, bad_at);
        return 6;
    }
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++) {
        if (ib[i] != nvmtl_pm4_stage1c_preamble[i]) {
            fprintf(stderr, "%s: preamble drifted at dword %u\n", k->name, i);
            return 6;
        }
    }
    int found = 0;
    for (uint32_t i = 0; i + 5u < cmd.count_dwords; i++) {
        if (((ib[i] >> 8) & 0xffu) == NVMTL_PKT3_OP_DISPATCH_DIRECT) {
            found = 1;
            if (!(ib[i + 4u] & NVMTL_INIT_CS_W32_EN)) {
                fprintf(stderr, "%s: initiator lacks CS_W32_EN\n", k->name);
                return 6;
            }
            break;
        }
    }
    if (!found) { fprintf(stderr, "%s: no DISPATCH_DIRECT\n", k->name); return 6; }
    printf("%s: table %u bindings, IB %u dwords, preamble exact, CP packet-walk gate PASS, CS_W32_EN set\n",
           k->name, k->n_bindings, cmd.count_dwords);
    printf("RESULT: PASS - offline encode of %s, no device opened\n", k->name);
    return 0;
}

/* ---- CPU references for the three operators (deterministic, exactly representable values) ---- */

static void ref_matmul(const float *A, const float *B, float *C, uint32_t N)
{
    for (uint32_t r = 0; r < N; r++)
        for (uint32_t c = 0; c < N; c++) {
            float acc = 0.0f;
            for (uint32_t k = 0; k < N; k++) acc += A[r * N + k] * B[k * N + c];
            C[r * N + c] = acc;
        }
}

static void ref_conv2d(const float *x, const float *w, const float *bias, float *y)
{
    const int CIN = 16, COUT = 16, H = 32, W = 32;
    for (int oc = 0; oc < COUT; oc++)
        for (int oy = 0; oy < H; oy++)
            for (int ox = 0; ox < W; ox++) {
                float acc = bias[oc];
                for (int ic = 0; ic < CIN; ic++)
                    for (int ky = 0; ky < 3; ky++) {
                        int iy = oy + ky - 1;
                        if (iy < 0 || iy >= H) continue;
                        for (int kx = 0; kx < 3; kx++) {
                            int ix = ox + kx - 1;
                            if (ix < 0 || ix >= W) continue;
                            acc += x[(ic * H + iy) * W + ix] * w[((oc * CIN + ic) * 3 + ky) * 3 + kx];
                        }
                    }
                if (acc < 0.0f) acc = 0.0f;
                y[(oc * H + oy) * W + ox] = acc;
            }
}

static void ref_reduce(const float *x, float *sums, float *maxs)
{
    for (uint32_t wg = 0; wg < 256u; wg++) {
        float s = 0.0f, mx = -1.0e38f;
        for (uint32_t j = 0; j < 256u; j++) {
            const float v = x[wg * 256u + j];
            s += v;
            if (v > mx) mx = v;
        }
        sums[wg] = s;
        maxs[wg] = mx;
    }
}

/* Fill the device CPU maps for inputs and the reference arrays; compute reference outputs. */
static void operator_fill_and_reference(const ProbeKernel *k, void *dev_cpu[4], float *ref[4])
{
    if (!strcmp(k->name, "matmul_f32")) {
        float *A = (float *)dev_cpu[0], *B = (float *)dev_cpu[1];
        for (uint32_t i = 0; i < 128u * 128u; i++) {
            A[i] = (float)((int)((i * 7u) % 11u) - 5);
            B[i] = (float)((int)((i * 5u) % 13u) - 6);
        }
        for (uint32_t i = 0; i < 128u * 128u; i++) { ref[0][i] = A[i]; ref[1][i] = B[i]; }
        ref_matmul(ref[0], ref[1], ref[2], 128u);
    } else if (!strcmp(k->name, "conv2d_f32")) {
        float *x = (float *)dev_cpu[0], *w = (float *)dev_cpu[1], *b = (float *)dev_cpu[2];
        for (uint32_t i = 0; i < 16u * 32u * 32u; i++) x[i] = (float)((int)((i * 3u) % 7u) - 3);
        for (uint32_t i = 0; i < 16u * 16u * 9u; i++) w[i] = (float)((int)((i * 5u) % 5u) - 2);
        for (uint32_t i = 0; i < 16u; i++) b[i] = (float)((int)i - 8);
        for (uint32_t i = 0; i < 16u * 32u * 32u; i++) ref[0][i] = x[i];
        for (uint32_t i = 0; i < 16u * 16u * 9u; i++) ref[1][i] = w[i];
        for (uint32_t i = 0; i < 16u; i++) ref[2][i] = b[i];
        ref_conv2d(ref[0], ref[1], ref[2], ref[3]);
    } else {
        float *x = (float *)dev_cpu[0];
        for (uint32_t i = 0; i < 65536u; i++) x[i] = (float)((int)(i % 17u) - 8);
        for (uint32_t i = 0; i < 65536u; i++) ref[0][i] = x[i];
        ref_reduce(ref[0], ref[1], ref[2]);
    }
}

static int operator_compare(const ProbeKernel *k, void *dev_cpu[4], float *ref[4], uint32_t *out_bad,
                            double *out_max)
{
    uint32_t bad = 0;
    double mx = 0.0;
    for (int o = 0; o < k->n_out; o++) {
        const int b = k->out_begin + o;
        const float *got = (const float *)dev_cpu[b];
        const uint32_t n = (uint32_t)(k->buf_bytes[b] / 4u);
        for (uint32_t i = 0; i < n; i++) {
            const double d = (double)got[i] - (double)ref[b][i];
            const double ad = d < 0 ? -d : d;
            if (ad > mx) mx = ad;
            if (!(ad <= 1e-5)) bad++;
        }
    }
    if (out_bad) *out_bad = bad;
    if (out_max) *out_max = mx;
    return bad == 0;
}

struct ProbeLiveCb {
    std::atomic<int> calls{0};
    std::atomic<int> errors{0};
};

static void probe_live_cb(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    (void)seqno;
    ProbeLiveCb *s = (ProbeLiveCb *)user;
    s->calls.fetch_add(1);
    if (status != NVMTL_PM4_OK) s->errors.fetch_add(1);
}

static void probe_make_set0_dispatch(const ProbeKernel *k, uint64_t isa_va, const uint32_t *scalars,
                                     uint32_t n_scalars, nvmtl_native_async_dispatch *ad)
{
    memset(ad, 0, sizeof *ad);
    ad->d.isa = k->isa;
    ad->d.isa_dwords = k->isa_dwords;
    ad->d.isa_gpu_va = isa_va;
    ad->d.rsrc1 = k->rsrc1; ad->d.rsrc2 = k->rsrc2; ad->d.rsrc3 = k->rsrc3;
    ad->d.wave_size = 32;
    for (int d = 0; d < 3; d++) { ad->d.tg_size[d] = k->tg[d]; ad->d.grid[d] = k->grid[d]; }
    ad->set0_ptr_sgprs = k->set0_num_sgprs;
    ad->n_set0_bindings = k->n_bindings;
    for (uint32_t b = 0; b < k->n_bindings; b++) {
        ad->set0_buffer_index[b] = b;
        ad->set0_stride_bytes[b] = 4u;
    }
    ad->n_scalars = n_scalars;
    for (uint32_t i = 0; i < n_scalars; i++) ad->scalars[i] = scalars[i];
}

static int run_operator_live(const ProbeKernel *k, int iters, const Snapshot &before)
{
    printf("%s: live run (euid=%u)\n", k->name, (unsigned)geteuid());
    nvmtl_phxn_c *tc = NULL;
    char perr[160] = {0};
    if (!nvmtl_phxn_c_open(&tc, perr, sizeof perr)) {
        fprintf(stderr, "%s: cannot open PhxBringup: %s\n", k->name, perr[0] ? perr : "unknown");
        return 3;
    }
    if (!nvmtl_phxn_c_enable_high_window(tc)) {
        fprintf(stderr, "%s: kernel reports no usable high GPUVM window\n", k->name);
        nvmtl_phxn_c_close(tc);
        return 5;
    }
    nvmtl_phxn_c_info info;
    memset(&info, 0, sizeof info);
    if (!nvmtl_phxn_c_query_info(tc, &info)) {
        fprintf(stderr, "%s: QUERYINFO failed\n", k->name);
        nvmtl_phxn_c_close(tc);
        return 5;
    }
    printf("%s: PhxBringup opened (kext build %u, vmid %u); windows low 0x%llx..0x%llx high 0x%llx..0x%llx\n",
           k->name, info.kext_build, info.vmid,
           (unsigned long long)info.va_low_first, (unsigned long long)info.va_low_last,
           (unsigned long long)info.va_high_first, (unsigned long long)info.va_high_last);

    nvmtl_pm4_transport t;
    if (!nvmtl_phxn_c_transport_ops(tc, &t)) { nvmtl_phxn_c_close(tc); return 5; }
    const nvmtl_native_async_maps maps = { nvmtl_phxn_c_alloc_window_cb, nvmtl_phxn_c_map_cb, tc };
    nvmtl_native_async *rt = NULL;
    if (nvmtl_native_async_open(&rt, t, maps, info.va_low_first, info.va_low_last,
                                info.va_high_first, info.va_high_last, 2000000000ull) != 0) {
        fprintf(stderr, "%s: native async runtime open failed\n", k->name);
        nvmtl_phxn_c_close(tc);
        return 5;
    }
    nvmtl_native_shader_facts f;
    uint32_t scalars[NVMTL_PM4_MAX_USER_DATA];
    uint32_t n_scalars = 0;
    if (!probe_kernel_abi(k, &f, scalars, &n_scalars)) {
        fprintf(stderr, "%s: ABI refused\n", k->name);
        nvmtl_native_async_close(rt); nvmtl_phxn_c_close(tc); return 6;
    }
    uint64_t isa_va = 0;
    if (nvmtl_native_async_register_shader(rt, k->isa, k->isa_dwords, &isa_va) != 0) {
        fprintf(stderr, "%s: shader upload refused\n", k->name);
        nvmtl_native_async_close(rt); nvmtl_phxn_c_close(tc); return 5;
    }
    printf("%s: ISA uploaded at 0x%llx (%u dwords); %u Set-0 bindings, push constants %u, USER_SGPR %u, LDS %u\n",
           k->name, (unsigned long long)isa_va, k->isa_dwords, k->n_bindings, n_scalars, k->user_sgpr,
           k->lds_bytes);

    uint32_t h[4] = {0, 0, 0, 0};
    uint64_t va[4] = {0, 0, 0, 0}, sz[4] = {0, 0, 0, 0};
    void *cpu[4] = {nullptr, nullptr, nullptr, nullptr};
    float *ref[4] = {nullptr, nullptr, nullptr, nullptr};
    for (uint32_t b = 0; b < k->n_bindings; b++) {
        if (!nvmtl_phxn_c_bo_alloc(tc, k->buf_bytes[b], 4096u, 0, 0, &h[b], &va[b], &sz[b])) {
            fprintf(stderr, "%s: buffer %u allocation failed\n", k->name, b);
            nvmtl_native_async_close(rt);
            for (uint32_t j = 0; j < b; j++) nvmtl_phxn_c_bo_free(tc, h[j]);
            nvmtl_phxn_c_close(tc);
            return 5;
        }
        cpu[b] = nvmtl_phxn_c_bo_cpu_map(tc, h[b]);
        ref[b] = (float *)calloc(1, (size_t)k->buf_bytes[b]);
        if (!cpu[b] || !ref[b]) {
            fprintf(stderr, "%s: buffer %u map/reference failed\n", k->name, b);
            nvmtl_native_async_close(rt);
            for (uint32_t j = 0; j <= b; j++) { nvmtl_phxn_c_bo_free(tc, h[j]); free(ref[j]); }
            nvmtl_phxn_c_close(tc);
            return 5;
        }
        memset(cpu[b], 0, (size_t)k->buf_bytes[b]);
    }
    operator_fill_and_reference(k, cpu, ref);

    const nvmtl_native_async_buffer bufs[4] = {
        { cpu[0], (size_t)k->buf_bytes[0], 0, 0, 0, 1, va[0], h[0] },
        { cpu[1], (size_t)k->buf_bytes[1], 0, 0, 0, 1, va[1], h[1] },
        { cpu[2], (size_t)k->buf_bytes[2], 0, 0, 0, 1, va[2], h[2] },
        { cpu[3], (size_t)k->buf_bytes[3], 0, 0, 0, 1, va[3], h[3] },
    };
    nvmtl_native_async_dispatch ad;
    probe_make_set0_dispatch(k, isa_va, scalars, n_scalars, &ad);
    ProbeLiveCb cb;
    nvmtl_native_async_submit_desc desc;
    memset(&desc, 0, sizeof desc);
    desc.buffers = bufs;
    desc.n_buffers = k->n_bindings;
    desc.dispatches = &ad;
    desc.n_dispatches = 1;
    desc.on_complete = probe_live_cb;
    desc.user = &cb;

    /* Poison the outputs so a no-op cannot pass. */
    for (int o = 0; o < k->n_out; o++) memset(cpu[k->out_begin + o], 0xA5, (size_t)k->buf_bytes[k->out_begin + o]);
    __sync_synchronize();
    uint64_t seq = 0;
    const double t0 = now_ms();
    if (nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK) {
        fprintf(stderr, "%s: first submit refused\n", k->name);
        nvmtl_native_async_close(rt);
        for (uint32_t b = 0; b < k->n_bindings; b++) { nvmtl_phxn_c_bo_free(tc, h[b]); free(ref[b]); }
        nvmtl_phxn_c_close(tc);
        return 7;
    }
    if (nvmtl_native_async_wait(rt, 2000000000ull) != 0) {
        fprintf(stderr, "%s: first submission did not complete\n", k->name);
        nvmtl_native_async_close(rt);
        for (uint32_t b = 0; b < k->n_bindings; b++) { nvmtl_phxn_c_bo_free(tc, h[b]); free(ref[b]); }
        nvmtl_phxn_c_close(tc);
        return 7;
    }
    const double t1 = now_ms();
    if (snapshot_drifted(&before, "after the first submit")) {
        nvmtl_native_async_close(rt);
        for (uint32_t b = 0; b < k->n_bindings; b++) { nvmtl_phxn_c_bo_free(tc, h[b]); free(ref[b]); }
        nvmtl_phxn_c_close(tc);
        return 9;
    }
    __sync_synchronize();
    uint32_t bad = 0; double max_err = 0;
    const int ok = operator_compare(k, cpu, ref, &bad, &max_err);
    printf("%s: first submit seq=%llu completed in %.3f ms; readback %s (max abs err %.3g, %u mismatches)\n",
           k->name, (unsigned long long)seq, t1 - t0, ok ? "bit-exact within 1e-5" : "MISMATCH", max_err, bad);
    if (!ok) {
        nvmtl_native_async_close(rt);
        for (uint32_t b = 0; b < k->n_bindings; b++) { nvmtl_phxn_c_bo_free(tc, h[b]); free(ref[b]); }
        nvmtl_phxn_c_close(tc);
        return 8;
    }

    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) { nvmtl_native_async_close(rt); for (uint32_t b = 0; b < k->n_bindings; b++) { nvmtl_phxn_c_bo_free(tc, h[b]); free(ref[b]); } nvmtl_phxn_c_close(tc); return 5; }
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        for (int o = 0; o < k->n_out; o++)
            memset(cpu[k->out_begin + o], 0xA5, (size_t)k->buf_bytes[k->out_begin + o]);
        __sync_synchronize();
        const double a = now_ms();
        if (nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK) break;
        if (nvmtl_native_async_wait(rt, 2000000000ull) != 0) break;
        lat[measured++] = now_ms() - a;
        if (snapshot_drifted(&before, "during the latency loop")) {
            fprintf(stderr, "%s: ABORT after %d submissions\n", k->name, measured);
            free(lat);
            nvmtl_native_async_close(rt);
            for (uint32_t b = 0; b < k->n_bindings; b++) { nvmtl_phxn_c_bo_free(tc, h[b]); free(ref[b]); }
            nvmtl_phxn_c_close(tc);
            return 9;
        }
    }
    if (measured == 0) {
        free(lat);
        fprintf(stderr, "%s: latency loop submitted nothing\n", k->name);
        nvmtl_native_async_close(rt);
        for (uint32_t b = 0; b < k->n_bindings; b++) { nvmtl_phxn_c_bo_free(tc, h[b]); free(ref[b]); }
        nvmtl_phxn_c_close(tc);
        return 7;
    }
    qsort(lat, (size_t)measured, sizeof(double), cmp_double);
    const double median = lat[measured / 2];
    printf("%s: latency %d/%d submissions, median %.3f ms, min %.3f ms, max %.3f ms\n", k->name, measured,
           iters, median, lat[0], lat[measured - 1]);
    free(lat);

    __sync_synchronize();
    bad = 0; max_err = 0;
    if (!operator_compare(k, cpu, ref, &bad, &max_err)) {
        fprintf(stderr, "%s: %u values wrong after the timing loop (max abs err %.3g)\n", k->name, bad, max_err);
        nvmtl_native_async_close(rt);
        for (uint32_t b = 0; b < k->n_bindings; b++) { nvmtl_phxn_c_bo_free(tc, h[b]); free(ref[b]); }
        nvmtl_phxn_c_close(tc);
        return 8;
    }
    if (cb.errors.load() != 0) {
        fprintf(stderr, "%s: %d completion callbacks reported an error\n", k->name, cb.errors.load());
        nvmtl_native_async_close(rt);
        for (uint32_t b = 0; b < k->n_bindings; b++) { nvmtl_phxn_c_bo_free(tc, h[b]); free(ref[b]); }
        nvmtl_phxn_c_close(tc);
        return 7;
    }
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    printf("%s: runtime stats submits=%llu completed=%llu failed=%llu set0_tables=%llu zero_copy_binds=%llu\n",
           k->name, (unsigned long long)st.submits, (unsigned long long)st.completed,
           (unsigned long long)st.failed, (unsigned long long)st.set0_tables_written,
           (unsigned long long)st.zero_copy_binds);

    nvmtl_native_async_close(rt);
    for (uint32_t b = 0; b < k->n_bindings; b++) {
        const int freed = nvmtl_phxn_c_bo_free(tc, h[b]);
        if (!freed) fprintf(stderr, "%s: buffer %u free FAILED\n", k->name, b);
        free(ref[b]);
    }
    nvmtl_phxn_c_close(tc);

    const Snapshot after = snapshot();
    if (!after.ok) { fprintf(stderr, "%s: cannot read the post-run snapshot\n", k->name); return 9; }
    print_snapshot("after ", &after);
    int moved = 0;
    if (after.ws != before.ws) { fprintf(stderr, "%s: WindowServer PID changed %d -> %d\n", k->name, (int)before.ws, (int)after.ws); moved = 1; }
    for (int i = 0; i < kFaultCount; i++) {
        if (after.fault[i] != before.fault[i]) {
            fprintf(stderr, "%s: fault counter %s moved %llu -> %llu\n", k->name, kFaultSysctls[i],
                    (unsigned long long)before.fault[i], (unsigned long long)after.fault[i]);
            moved = 1;
        }
    }
    if (moved) return 9;
    printf("RESULT: PASS - %s, %d submissions, median %.3f ms, max abs err %.3g, 0 faults, WindowServer unchanged\n",
           k->name, measured, median, max_err);
    return 0;
}

/* ---- Stage 2D: async-pipeline mode ----------------------------------------------------------------------------- */

struct AsyncOrderTracker {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    uint32_t completed;
    uint32_t errors;
    uint32_t max_items;
    uint32_t n;
    int *order;
};

struct AsyncCbItem {
    AsyncOrderTracker *tr;
    int tag;
};

static void async_order_cb(void *user, uint64_t seqno, nvmtl_pm4_status status)
{
    (void)seqno;
    AsyncCbItem *it = (AsyncCbItem *)user;
    pthread_mutex_lock(&it->tr->lock);
    if (it->tr->n < it->tr->max_items && it->tr->order) it->tr->order[it->tr->n] = it->tag;
    it->tr->n++;
    it->tr->completed++;
    if (status != NVMTL_PM4_OK) it->tr->errors++;
    pthread_cond_broadcast(&it->tr->cond);
    pthread_mutex_unlock(&it->tr->lock);
}

static void tracker_init(AsyncOrderTracker *tr, int *order, uint32_t max_items)
{
    memset(tr, 0, sizeof *tr);
    pthread_mutex_init(&tr->lock, NULL);
    pthread_cond_init(&tr->cond, NULL);
    tr->order = order;
    tr->max_items = max_items;
}

static void tracker_destroy(AsyncOrderTracker *tr)
{
    pthread_cond_destroy(&tr->cond);
    pthread_mutex_destroy(&tr->lock);
}

static void tracker_reset(AsyncOrderTracker *tr)
{
    pthread_mutex_lock(&tr->lock);
    tr->completed = 0; tr->errors = 0; tr->n = 0;
    pthread_mutex_unlock(&tr->lock);
}

static void tracker_wait_completed(AsyncOrderTracker *tr, uint32_t want)
{
    pthread_mutex_lock(&tr->lock);
    while (tr->completed < want) pthread_cond_wait(&tr->cond, &tr->lock);
    pthread_mutex_unlock(&tr->lock);
}

static void tracker_get(AsyncOrderTracker *tr, uint32_t *completed, uint32_t *errors, uint32_t *n)
{
    pthread_mutex_lock(&tr->lock);
    if (completed) *completed = tr->completed;
    if (errors) *errors = tr->errors;
    if (n) *n = tr->n;
    pthread_mutex_unlock(&tr->lock);
}

/* Compact host-backed mock for the offline async-pipeline dry run (ZERO IOKit). */
struct ProbeMock {
    pthread_mutex_t lock;
    int auto_retire, fail_submit, fail_wait;
    uint32_t next_handle, live_bos;
    uint64_t next_seqno, retired_seqno, submit_count;
    uint64_t low_next, high_next;
    struct { uint32_t handle; uint64_t gpu_va, size; void *mem; int live; } bo[512];
    uint32_t n_bo;
};

static uint64_t pmock_align(uint64_t v, uint64_t a) { return (v + a - 1u) & ~(a - 1u); }

static void pmock_init(ProbeMock *m)
{
    memset(m, 0, sizeof *m);
    pthread_mutex_init(&m->lock, NULL);
    m->auto_retire = 1;
    m->low_next = 0x0000000100000000ull;
    m->high_next = 0xFFFF800000000000ull;
}

static void pmock_destroy(ProbeMock *m)
{
    for (uint32_t i = 0; i < m->n_bo; i++) if (m->bo[i].live) free(m->bo[i].mem);
    pthread_mutex_destroy(&m->lock);
}

static void pmock_release_all(ProbeMock *m)
{
    pthread_mutex_lock(&m->lock);
    m->auto_retire = 1;
    m->retired_seqno = m->next_seqno;
    pthread_mutex_unlock(&m->lock);
}

static int pmock_alloc_window(void *ctx, uint64_t size, uint32_t align, uint32_t domain, int high,
                              uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    (void)domain;
    ProbeMock *m = (ProbeMock *)ctx;
    if (!m || !size || !handle || !gpu_va || !out_size) return 0;
    pthread_mutex_lock(&m->lock);
    if (m->n_bo >= 512) { pthread_mutex_unlock(&m->lock); return 0; }
    const uint64_t rounded = pmock_align(size, 4096u);
    const uint64_t step = align < 0x10000u ? 0x10000u : align;
    const uint64_t last = high ? 0xFFFFFFFFFFFFFFFFull : 0x00007FFFFFFFFFFFull;
    uint64_t va = pmock_align(high ? m->high_next : m->low_next, step);
    if (va + rounded - 1u < va || va + rounded - 1u > last) { pthread_mutex_unlock(&m->lock); return 0; }
    void *mem = calloc(1, (size_t)rounded);
    if (!mem) { pthread_mutex_unlock(&m->lock); return 0; }
    const uint32_t slot = m->n_bo++;
    const uint32_t h = ++m->next_handle;
    m->bo[slot].handle = h;
    m->bo[slot].gpu_va = va;
    m->bo[slot].size = rounded;
    m->bo[slot].mem = mem;
    m->bo[slot].live = 1;
    if (high) m->high_next = pmock_align(va + rounded, 0x10000u);
    else m->low_next = pmock_align(va + rounded, 0x10000u);
    m->live_bos++;
    pthread_mutex_unlock(&m->lock);
    *handle = h;
    *gpu_va = va;
    *out_size = rounded;
    return 1;
}

static int pmock_bo_alloc_cb(void *ctx, uint64_t size, uint32_t align, uint32_t domain,
                             uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    return pmock_alloc_window(ctx, size, align, domain, 0, handle, gpu_va, out_size);
}

static int pmock_bo_free_cb(void *ctx, uint32_t handle)
{
    ProbeMock *m = (ProbeMock *)ctx;
    if (!m || !handle) return 0;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++) {
        if (m->bo[i].live && m->bo[i].handle == handle) {
            free(m->bo[i].mem);
            m->bo[i].mem = NULL;
            m->bo[i].live = 0;
            if (m->live_bos) m->live_bos--;
            pthread_mutex_unlock(&m->lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return 0;
}

static void *pmock_map_cb(void *ctx, uint32_t handle)
{
    ProbeMock *m = (ProbeMock *)ctx;
    if (!m || !handle) return NULL;
    void *mem = NULL;
    pthread_mutex_lock(&m->lock);
    for (uint32_t i = 0; i < m->n_bo; i++)
        if (m->bo[i].live && m->bo[i].handle == handle) { mem = m->bo[i].mem; break; }
    pthread_mutex_unlock(&m->lock);
    return mem;
}

static int pmock_ctx_cb(void *ctx, uint32_t *ctx_id)
{
    (void)ctx;
    if (!ctx_id) return 0;
    *ctx_id = 1;
    return 1;
}

static int pmock_submit_cb(void *ctx, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                           nvmtl_pm4_ip_type ip, uint64_t *seqno)
{
    ProbeMock *m = (ProbeMock *)ctx;
    (void)ip;
    if (!m || !seqno || ctx_id != 1 || !ib_dwords || (ib_gpu_va & 3u)) return 0;
    pthread_mutex_lock(&m->lock);
    if (m->fail_submit) { pthread_mutex_unlock(&m->lock); return 0; }
    const uint64_t seq = ++m->next_seqno;
    m->submit_count++;
    if (m->auto_retire) m->retired_seqno = seq;
    pthread_mutex_unlock(&m->lock);
    *seqno = seq;
    return 1;
}

static int pmock_wait_cb(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    ProbeMock *m = (ProbeMock *)ctx;
    (void)timeout_ns;
    if (!m || !retired) return 0;
    pthread_mutex_lock(&m->lock);
    if (m->fail_wait) { pthread_mutex_unlock(&m->lock); return 0; }
    *retired = (seqno && seqno <= m->retired_seqno) ? 1 : 0;
    pthread_mutex_unlock(&m->lock);
    return 1;
}

static int async_pipeline_dry_run(uint32_t total, uint32_t inflight)
{
    (void)inflight;
    printf("native_compute_probe: Stage 2D OFFLINE dry run, mode=async-pipeline, %u CBs (no IOKit, no GPU)\n", total);
    if (total == 0 || total > 256) { fprintf(stderr, "async-pipeline: --total out of range (1..256)\n"); return 2; }
    ProbeMock m;
    pmock_init(&m);
    nvmtl_pm4_transport t;
    memset(&t, 0, sizeof t);
    t.bo_alloc = pmock_bo_alloc_cb;
    t.bo_free = pmock_bo_free_cb;
    t.ctx_create = pmock_ctx_cb;
    t.submit_ib = pmock_submit_cb;
    t.wait_seq = pmock_wait_cb;
    t.ctx = &m;
    const nvmtl_native_async_maps maps = { pmock_alloc_window, pmock_map_cb, &m };
    nvmtl_native_async *rt = NULL;
    if (nvmtl_native_async_open(&rt, t, maps, 0x0000000100000000ull, 0x00007FFFFFFFFFFFull,
                                0xFFFF800000000000ull, 0xFFFFFFFFFFFFFFFFull, 1000000000ull) != 0) {
        fprintf(stderr, "async-pipeline: mock runtime open failed\n");
        pmock_destroy(&m);
        return 5;
    }
    uint64_t isa_va = 0;
    if (nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                           NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) != 0) {
        fprintf(stderr, "async-pipeline: shader registration failed\n");
        nvmtl_native_async_close(rt); pmock_destroy(&m); return 6;
    }
    const uint32_t n = 4096u;
    const size_t bytes = (size_t)n * 4u;
    uint32_t *a = (uint32_t *)malloc(bytes), *b = (uint32_t *)malloc(bytes), *c = (uint32_t *)malloc(bytes);
    for (uint32_t i = 0; i < n; i++) { a[i] = i; b[i] = i * 3u; c[i] = 0xDEADBEEFu; }
    const nvmtl_native_async_buffer bufs[3] = {
        { a, bytes, 0x0000007100000000ull, 1, 0, 0, 0, 0 },
        { b, bytes, 0x0000007200000000ull, 1, 0, 0, 0, 0 },
        { c, bytes, 0x0000007300000000ull, 0, 1, 0, 0, 0 },
    };
    nvmtl_native_async_dispatch ad;
    memset(&ad, 0, sizeof ad);
    ad.d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
    ad.d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
    ad.d.isa_gpu_va = isa_va;
    ad.d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
    ad.d.rsrc2 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC2;
    ad.d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
    ad.d.wave_size = 32;
    ad.d.tg_size[0] = 64; ad.d.tg_size[1] = 1; ad.d.tg_size[2] = 1;
    ad.d.grid[0] = 64; ad.d.grid[1] = 1; ad.d.grid[2] = 1;
    ad.set0_ptr_sgprs = NVMTL_GFX1103_VECADD_SET0_U32_SET0_NUM_SGPRS;
    ad.n_set0_bindings = 3;
    ad.set0_buffer_index[0] = 0; ad.set0_buffer_index[1] = 1; ad.set0_buffer_index[2] = 2;
    ad.n_scalars = 1; ad.scalars[0] = n;

    int order[512];
    AsyncOrderTracker tr;
    tracker_init(&tr, order, 512);
    AsyncCbItem *items = (AsyncCbItem *)calloc(total + 2u, sizeof *items);
    for (uint32_t i = 0; i < total; i++) { items[i].tr = &tr; items[i].tag = (int)i; }
    for (uint32_t i = 0; i < total; i++) {
        nvmtl_native_async_submit_desc desc;
        memset(&desc, 0, sizeof desc);
        desc.buffers = bufs; desc.n_buffers = 3; desc.dispatches = &ad; desc.n_dispatches = 1;
        desc.on_complete = async_order_cb; desc.user = &items[i];
        uint64_t seq = 0;
        if (nvmtl_native_async_submit(rt, &desc, &seq) != NVMTL_PM4_OK) {
            fprintf(stderr, "async-pipeline: mock submit %u refused\n", i);
            free(items); tracker_destroy(&tr); free(a); free(b); free(c);
            nvmtl_native_async_close(rt); pmock_destroy(&m); return 6;
        }
    }
    if (nvmtl_native_async_wait(rt, 5000000000ull) != 0) {
        fprintf(stderr, "async-pipeline: mock wait failed\n");
        free(items); tracker_destroy(&tr); free(a); free(b); free(c);
        nvmtl_native_async_close(rt); pmock_destroy(&m); return 7;
    }
    uint32_t completed = 0, errors = 0, count = 0;
    tracker_get(&tr, &completed, &errors, &count);
    int order_ok = completed == total && errors == 0 && count == total;
    for (uint32_t i = 0; i < total && order_ok; i++) if (order[i] != (int)i) order_ok = 0;
    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    if (!order_ok || st.submits != total || st.completed != total || st.set0_tables_written != total) {
        fprintf(stderr, "async-pipeline: mock batch FAILED (completed %u order_ok %d submits %llu)\n",
                completed, order_ok, (unsigned long long)st.submits);
        free(items); tracker_destroy(&tr); free(a); free(b); free(c);
        nvmtl_native_async_close(rt); pmock_destroy(&m); return 6;
    }

    /* Cross-CB event dependency: CB1 signals e1=1, CB2 waits on e1 and signals e2=2. CB2 must be deferred. */
    nvmtl_native_event e1, e2;
    nvmtl_native_event_init(&e1);
    nvmtl_native_event_init(&e2);
    pthread_mutex_lock(&m.lock);
    m.auto_retire = 0;
    pthread_mutex_unlock(&m.lock);
    items[total].tr = &tr; items[total].tag = (int)total;
    items[total + 1].tr = &tr; items[total + 1].tag = (int)total + 1;
    nvmtl_native_async_submit_desc d1, d2;
    memset(&d1, 0, sizeof d1); memset(&d2, 0, sizeof d2);
    d1.buffers = bufs; d1.n_buffers = 3; d1.dispatches = &ad; d1.n_dispatches = 1;
    d1.signal_event = &e1; d1.signal_value = 1;
    d1.on_complete = async_order_cb; d1.user = &items[total];
    d2.buffers = bufs; d2.n_buffers = 3; d2.dispatches = &ad; d2.n_dispatches = 1;
    d2.wait_event = &e1; d2.wait_value = 1;
    d2.signal_event = &e2; d2.signal_value = 2;
    d2.on_complete = async_order_cb; d2.user = &items[total + 1];
    uint64_t seq1 = 0, seq2 = 99;
    if (nvmtl_native_async_submit(rt, &d1, &seq1) != NVMTL_PM4_OK || !seq1) {
        fprintf(stderr, "async-pipeline: event-chain CB1 refused\n"); return 6;
    }
    if (nvmtl_native_async_submit(rt, &d2, &seq2) != NVMTL_PM4_OK || seq2 != 0) {
        fprintf(stderr, "async-pipeline: event-chain CB2 was not deferred (seq %llu)\n", (unsigned long long)seq2);
        return 6;
    }
    pmock_release_all(&m);
    if (nvmtl_native_async_wait(rt, 5000000000ull) != 0) {
        fprintf(stderr, "async-pipeline: event-chain wait failed\n"); return 7;
    }
    tracker_get(&tr, &completed, &errors, &count);
    nvmtl_native_async_stats_get(rt, &st);
    const int chain_ok = completed == total + 2u && errors == 0 && st.deferred >= 1u &&
                         nvmtl_native_event_value(&e1) == 1 && nvmtl_native_event_value(&e2) == 2 &&
                         order[total] == (int)total && order[total + 1] == (int)total + 1;
    printf("async-pipeline: offline mock %u CBs FIFO callbacks OK, %llu tables written, event chain %s "
           "(deferred=%llu completed=%u errors=%u)\n", total, (unsigned long long)st.set0_tables_written,
           chain_ok ? "OK" : "FAILED", (unsigned long long)st.deferred, completed, errors);
    nvmtl_native_async_close(rt);
    const int live_after = (int)m.live_bos;
    nvmtl_native_event_destroy(&e1);
    nvmtl_native_event_destroy(&e2);
    tracker_destroy(&tr);
    free(items); free(a); free(b); free(c);
    pmock_destroy(&m);
    if (!chain_ok || live_after != 0) {
        fprintf(stderr, "async-pipeline: offline dry run FAILED (live_bos %d)\n", live_after);
        return 6;
    }
    printf("RESULT: PASS - offline async-pipeline dry run (%u CBs, FIFO callbacks, event chain), no device opened\n", total);
    return 0;
}

static int run_async_pipeline_live(uint32_t total, uint32_t inflight, int iters, const Snapshot &before)
{
    if (total == 0 || total > 256) { fprintf(stderr, "--total out of range (1..256)\n"); return 2; }
    if (inflight == 0) inflight = 1;
    if (inflight > NVMTL_NATIVE_ASYNC_DEPTH) inflight = NVMTL_NATIVE_ASYNC_DEPTH;
    const uint32_t n = kStage1cElements;
    const uint64_t bytes = (uint64_t)n * 4u;
    printf("async-pipeline: live run (euid=%u) total=%u inflight=%u iters=%d, %u elements\n",
           (unsigned)geteuid(), total, inflight, iters, n);

    nvmtl_phxn_c *tc = NULL;
    char perr[160] = {0};
    if (!nvmtl_phxn_c_open(&tc, perr, sizeof perr)) {
        fprintf(stderr, "async-pipeline: cannot open PhxBringup: %s\n", perr[0] ? perr : "unknown");
        return 3;
    }
    if (!nvmtl_phxn_c_enable_high_window(tc)) {
        fprintf(stderr, "async-pipeline: no usable high GPUVM window\n");
        nvmtl_phxn_c_close(tc); return 5;
    }
    nvmtl_phxn_c_info info;
    memset(&info, 0, sizeof info);
    if (!nvmtl_phxn_c_query_info(tc, &info)) { nvmtl_phxn_c_close(tc); return 5; }
    nvmtl_pm4_transport t;
    if (!nvmtl_phxn_c_transport_ops(tc, &t)) { nvmtl_phxn_c_close(tc); return 5; }
    const nvmtl_native_async_maps maps = { nvmtl_phxn_c_alloc_window_cb, nvmtl_phxn_c_map_cb, tc };
    nvmtl_native_async *rt = NULL;
    if (nvmtl_native_async_open(&rt, t, maps, info.va_low_first, info.va_low_last,
                                info.va_high_first, info.va_high_last, 2000000000ull) != 0) {
        fprintf(stderr, "async-pipeline: runtime open failed\n");
        nvmtl_phxn_c_close(tc); return 5;
    }
    uint64_t isa_va = 0;
    if (nvmtl_native_async_register_shader(rt, nvmtl_gfx1103_vecadd_set0_u32_isa,
                                           NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS, &isa_va) != 0) {
        fprintf(stderr, "async-pipeline: shader registration failed\n");
        nvmtl_native_async_close(rt); nvmtl_phxn_c_close(tc); return 5;
    }

    uint32_t ha = 0, hb = 0;
    uint64_t vaa = 0, vab = 0, sza = 0, szb = 0;
    if (!nvmtl_phxn_c_bo_alloc(tc, bytes, 4096u, 0, 0, &ha, &vaa, &sza) ||
        !nvmtl_phxn_c_bo_alloc(tc, bytes, 4096u, 0, 0, &hb, &vab, &szb)) {
        fprintf(stderr, "async-pipeline: A/B BO allocation failed\n");
        nvmtl_native_async_close(rt); nvmtl_phxn_c_close(tc); return 5;
    }
    void *ca = nvmtl_phxn_c_bo_cpu_map(tc, ha), *cb = nvmtl_phxn_c_bo_cpu_map(tc, hb);
    if (!ca || !cb) { nvmtl_native_async_close(rt); nvmtl_phxn_c_close(tc); return 5; }
    uint32_t *ah = (uint32_t *)ca, *bh = (uint32_t *)cb;
    for (uint32_t i = 0; i < n; i++) { ah[i] = i; bh[i] = i * 3u; }

    uint32_t *ch = (uint32_t *)calloc(total, sizeof *ch);
    uint64_t *cva = (uint64_t *)calloc(total, sizeof *cva);
    uint32_t *csz = (uint32_t *)calloc(total, sizeof *csz);
    void **ccpu = (void **)calloc(total, sizeof *ccpu);
    int fail_alloc = 0;
    for (uint32_t i = 0; i < total; i++) {
        uint64_t sz = 0;
        if (!nvmtl_phxn_c_bo_alloc(tc, bytes, 4096u, 0, 0, &ch[i], &cva[i], &sz)) { fail_alloc = 1; total = i; break; }
        csz[i] = (uint32_t)sz;
        ccpu[i] = nvmtl_phxn_c_bo_cpu_map(tc, ch[i]);
        if (!ccpu[i]) { fail_alloc = 1; total = i + 1u; break; }
        memset(ccpu[i], 0xEF, (size_t)bytes);
    }
    if (fail_alloc) {
        fprintf(stderr, "async-pipeline: C BO allocation failed\n");
        for (uint32_t i = 0; i < total; i++) nvmtl_phxn_c_bo_free(tc, ch[i]);
        free(ch); free(cva); free(csz); free(ccpu);
        nvmtl_native_async_close(rt); nvmtl_phxn_c_close(tc); return 5;
    }

    nvmtl_native_async_dispatch ad;
    memset(&ad, 0, sizeof ad);
    ad.d.isa = nvmtl_gfx1103_vecadd_set0_u32_isa;
    ad.d.isa_dwords = NVMTL_GFX1103_VECADD_SET0_U32_ISA_DWORDS;
    ad.d.isa_gpu_va = isa_va;
    ad.d.rsrc1 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC1;
    ad.d.rsrc2 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC2;
    ad.d.rsrc3 = NVMTL_GFX1103_VECADD_SET0_U32_RSRC3;
    ad.d.wave_size = 32;
    ad.d.tg_size[0] = 64; ad.d.tg_size[1] = 1; ad.d.tg_size[2] = 1;
    ad.d.grid[0] = 64; ad.d.grid[1] = 1; ad.d.grid[2] = 1;
    ad.set0_ptr_sgprs = NVMTL_GFX1103_VECADD_SET0_U32_SET0_NUM_SGPRS;
    ad.n_set0_bindings = 3;
    ad.set0_buffer_index[0] = 0; ad.set0_buffer_index[1] = 1; ad.set0_buffer_index[2] = 2;
    ad.n_scalars = 1; ad.scalars[0] = n;

    int *order = (int *)calloc(total + 2u, sizeof *order);
    AsyncCbItem *items = (AsyncCbItem *)calloc(total + 2u, sizeof *items);
    AsyncOrderTracker tr;
    tracker_init(&tr, order, total + 2u);
    for (uint32_t i = 0; i < total; i++) { items[i].tr = &tr; items[i].tag = (int)i; }

    auto verify_cb = [&](const char *when) -> int {
        /* Verify every C_i == A + B bit-exactly. */
        __sync_synchronize();
        uint32_t bad = 0, first_bad = 0;
        for (uint32_t i = 0; i < total; i++) {
            const uint32_t *ci = (const uint32_t *)ccpu[i];
            for (uint32_t j = 0; j < n; j++) {
                if (ci[j] != j * 4u) { if (!bad) first_bad = i; bad++; }
            }
        }
        if (bad) {
            fprintf(stderr, "async-pipeline: %s: %u element(s) wrong (first CB %u)\n", when, bad, first_bad);
            return 8;
        }
        return 0;
    };

    /* ---- 1. Cross-CB event chain (CB1 signals e1, CB2 waits on e1 and signals e2) ---- */
    {
        nvmtl_native_event e1, e2;
        nvmtl_native_event_init(&e1);
        nvmtl_native_event_init(&e2);
        memset(ccpu[0], 0xEF, (size_t)bytes);
        if (total < 2u) {
            nvmtl_native_event_destroy(&e1); nvmtl_native_event_destroy(&e2);
        } else {
            memset(ccpu[1], 0xEF, (size_t)bytes);
            const nvmtl_native_async_buffer bc1[3] = {
                { ca, bytes, 0, 0, 0, 1, vaa, ha },
                { cb, bytes, 0, 0, 0, 1, vab, hb },
                { ccpu[0], bytes, 0, 0, 0, 1, cva[0], ch[0] },
            };
            const nvmtl_native_async_buffer bc2[3] = {
                { ccpu[0], bytes, 0, 0, 0, 1, cva[0], ch[0] },
                { cb, bytes, 0, 0, 0, 1, vab, hb },
                { ccpu[1], bytes, 0, 0, 0, 1, cva[1], ch[1] },
            };
            tracker_reset(&tr);
            items[total].tr = &tr; items[total].tag = (int)total;
            items[total + 1].tr = &tr; items[total + 1].tag = (int)total + 1;
            nvmtl_native_async_submit_desc d1, d2;
            memset(&d1, 0, sizeof d1); memset(&d2, 0, sizeof d2);
            d1.buffers = bc1; d1.n_buffers = 3; d1.dispatches = &ad; d1.n_dispatches = 1;
            d1.signal_event = &e1; d1.signal_value = 1;
            d1.on_complete = async_order_cb; d1.user = &items[total];
            d2.buffers = bc2; d2.n_buffers = 3; d2.dispatches = &ad; d2.n_dispatches = 1;
            d2.wait_event = &e1; d2.wait_value = 1;
            d2.signal_event = &e2; d2.signal_value = 2;
            d2.on_complete = async_order_cb; d2.user = &items[total + 1];
            uint64_t s1 = 0, s2 = 99;
            nvmtl_pm4_status r1 = nvmtl_native_async_submit(rt, &d1, &s1);
            nvmtl_pm4_status r2 = nvmtl_native_async_submit(rt, &d2, &s2);
            if (r1 != NVMTL_PM4_OK || r2 != NVMTL_PM4_OK) {
                fprintf(stderr, "async-pipeline: event chain submit refused (%d/%d)\n", (int)r1, (int)r2);
                return 7;
            }
            if (nvmtl_native_async_wait(rt, 2000000000ull) != 0) {
                fprintf(stderr, "async-pipeline: event chain did not complete\n"); return 7;
            }
            if (snapshot_drifted(&before, "after the event chain")) return 9;
            __sync_synchronize();
            uint32_t bad = 0;
            for (uint32_t j = 0; j < n; j++) {
                const uint32_t c0 = ((const uint32_t *)ccpu[0])[j];
                const uint32_t c1 = ((const uint32_t *)ccpu[1])[j];
                if (c0 != j * 4u || c1 != j * 7u) bad++;
            }
            uint32_t completed = 0, errors = 0, count = 0;
            tracker_get(&tr, &completed, &errors, &count);
            const uint64_t ve1 = nvmtl_native_event_value(&e1);
            const uint64_t ve2 = nvmtl_native_event_value(&e2);
            printf("async-pipeline: event chain CB1(A+B)->C0, CB2(wait e1) C0+B->C1: %s; e1=%llu e2=%llu, "
                   "callback order %d,%d, deferred-seq2=%llu, mismatches=%u\n",
                   (bad == 0 && completed == 2 && errors == 0 && ve1 == 1 && ve2 == 2 &&
                    order[0] == (int)total && order[1] == (int)total + 1) ? "OK" : "FAILED",
                   (unsigned long long)ve1, (unsigned long long)ve2, order[0], order[1],
                   (unsigned long long)s2, bad);
            if (bad || completed != 2 || errors != 0 || ve1 != 1 || ve2 != 2 ||
                order[0] != (int)total || order[1] != (int)total + 1) {
                return 8;
            }
            nvmtl_native_event_destroy(&e1);
            nvmtl_native_event_destroy(&e2);
        }
    }

    /* ---- 2. CPU-gated deferred submission: wait_event signals from the host after submit returns ---- */
    {
        nvmtl_native_event eg;
        nvmtl_native_event_init(&eg);
        memset(ccpu[0], 0xEF, (size_t)bytes);
        const nvmtl_native_async_buffer bg[3] = {
            { ca, bytes, 0, 0, 0, 1, vaa, ha },
            { cb, bytes, 0, 0, 0, 1, vab, hb },
            { ccpu[0], bytes, 0, 0, 0, 1, cva[0], ch[0] },
        };
        nvmtl_native_async_submit_desc dg;
        memset(&dg, 0, sizeof dg);
        dg.buffers = bg; dg.n_buffers = 3; dg.dispatches = &ad; dg.n_dispatches = 1;
        dg.wait_event = &eg; dg.wait_value = 1;
        uint64_t seq = 123;
        nvmtl_pm4_status r = nvmtl_native_async_submit(rt, &dg, &seq);
        if (r != NVMTL_PM4_OK || seq != 0) {
            fprintf(stderr, "async-pipeline: CPU-gated submit was not deferred (%d, seq %llu)\n", (int)r,
                    (unsigned long long)seq);
            nvmtl_native_event_destroy(&eg);
            return 6;
        }
        if (nvmtl_native_async_inflight(rt) == 0) {
            fprintf(stderr, "async-pipeline: deferred CB is not inflight\n");
            nvmtl_native_event_destroy(&eg);
            return 6;
        }
        nvmtl_native_event_signal(&eg, 1);
        if (nvmtl_native_async_wait(rt, 2000000000ull) != 0) {
            fprintf(stderr, "async-pipeline: CPU-gated CB did not complete\n");
            nvmtl_native_event_destroy(&eg);
            return 7;
        }
        if (snapshot_drifted(&before, "after the CPU-gated CB")) { nvmtl_native_event_destroy(&eg); return 9; }
        __sync_synchronize();
        uint32_t bad = 0;
        for (uint32_t j = 0; j < n; j++) if (((const uint32_t *)ccpu[0])[j] != j * 4u) bad++;
        printf("async-pipeline: CPU-gated deferred CB (seq 0 until event signal): %s\n", bad == 0 ? "OK" : "FAILED");
        nvmtl_native_event_destroy(&eg);
        if (bad) return 8;
    }

    /* ---- 3. Staged live path (runtime BO reuse pool + host<->VMID B copy) ---- */
    {
        uint32_t *ha2 = (uint32_t *)malloc(bytes), *hb2 = (uint32_t *)malloc(bytes), *hc2 = (uint32_t *)malloc(bytes);
        if (!ha2 || !hb2 || !hc2) { free(ha2); free(hb2); free(hc2); return 5; }
        for (uint32_t i = 0; i < n; i++) { ha2[i] = i + 1u; hb2[i] = i * 5u; hc2[i] = 0xDEADBEEFu; }
        const nvmtl_native_async_buffer bst[3] = {
            { ha2, bytes, 0, 1, 0, 0, 0, 0 },
            { hb2, bytes, 0, 1, 0, 0, 0, 0 },
            { hc2, bytes, 0, 0, 1, 0, 0, 0 },
        };
        nvmtl_native_async_submit_desc ds;
        memset(&ds, 0, sizeof ds);
        ds.buffers = bst; ds.n_buffers = 3; ds.dispatches = &ad; ds.n_dispatches = 1;
        uint64_t seq = 0;
        nvmtl_pm4_status r = nvmtl_native_async_submit(rt, &ds, &seq);
        if (r != NVMTL_PM4_OK || nvmtl_native_async_wait(rt, 2000000000ull) != 0) {
            fprintf(stderr, "async-pipeline: staged CB failed (%d)\n", (int)r);
            free(ha2); free(hb2); free(hc2); return 7;
        }
        if (snapshot_drifted(&before, "after the staged CB")) { free(ha2); free(hb2); free(hc2); return 9; }
        __sync_synchronize();
        uint32_t bad = 0;
        for (uint32_t i = 0; i < n; i++) if (hc2[i] != (i + 1u) + i * 5u) bad++;
        printf("async-pipeline: staged live CB (host->VMID B->host): %s\n", bad == 0 ? "OK" : "FAILED");
        free(ha2); free(hb2); free(hc2);
        if (bad) return 8;
    }

    /* ---- 4. Async multi-CB throughput vs synchronous per-CB submission ---- */
    double *async_lat = (double *)calloc((size_t)iters, sizeof(double));
    double *sync_lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!async_lat || !sync_lat) { free(async_lat); free(sync_lat); return 5; }

    int async_measured = 0;
    for (int it = 0; it < iters; it++) {
        for (uint32_t i = 0; i < total; i++) memset(ccpu[i], 0xEF, (size_t)bytes);
        tracker_reset(&tr);
        __sync_synchronize();
        const double a = now_ms();
        int submit_ok = 1;
        for (uint32_t i = 0; i < total; i++) {
            if (i >= inflight) tracker_wait_completed(&tr, i - inflight + 1);
            const nvmtl_native_async_buffer b3[3] = {
                { ca, bytes, 0, 0, 0, 1, vaa, ha },
                { cb, bytes, 0, 0, 0, 1, vab, hb },
                { ccpu[i], bytes, 0, 0, 0, 1, cva[i], ch[i] },
            };
            nvmtl_native_async_submit_desc d;
            memset(&d, 0, sizeof d);
            d.buffers = b3; d.n_buffers = 3; d.dispatches = &ad; d.n_dispatches = 1;
            d.on_complete = async_order_cb; d.user = &items[i];
            if (nvmtl_native_async_submit(rt, &d, NULL) != NVMTL_PM4_OK) { submit_ok = 0; break; }
            if (snapshot_drifted(&before, "during the async-pipeline loop")) {
                free(async_lat); free(sync_lat);
                return 9;
            }
        }
        if (!submit_ok || nvmtl_native_async_wait(rt, 5000000000ull) != 0) {
            fprintf(stderr, "async-pipeline: async batch %d failed\n", it);
            free(async_lat); free(sync_lat); return 7;
        }
        async_lat[async_measured++] = now_ms() - a;
        uint32_t completed = 0, errors = 0, count = 0;
        tracker_get(&tr, &completed, &errors, &count);
        int ok = completed == total && errors == 0 && count == total;
        for (uint32_t i = 0; i < total && ok; i++) if (order[i] != (int)i) ok = 0;
        if (!ok) {
            fprintf(stderr, "async-pipeline: callback FIFO order FAILED in batch %d (completed %u errors %u)\n",
                    it, completed, errors);
            free(async_lat); free(sync_lat); return 8;
        }
        const int vr = verify_cb("async batch");
        if (vr) { free(async_lat); free(sync_lat); return vr; }
    }
    qsort(async_lat, (size_t)async_measured, sizeof(double), cmp_double);
    const double async_med = async_lat[async_measured / 2];

    int sync_measured = 0;
    for (int it = 0; it < iters; it++) {
        for (uint32_t i = 0; i < total; i++) memset(ccpu[i], 0xEF, (size_t)bytes);
        __sync_synchronize();
        const double a = now_ms();
        int ok = 1;
        for (uint32_t i = 0; i < total; i++) {
            const nvmtl_native_async_buffer b3[3] = {
                { ca, bytes, 0, 0, 0, 1, vaa, ha },
                { cb, bytes, 0, 0, 0, 1, vab, hb },
                { ccpu[i], bytes, 0, 0, 0, 1, cva[i], ch[i] },
            };
            nvmtl_native_async_submit_desc d;
            memset(&d, 0, sizeof d);
            d.buffers = b3; d.n_buffers = 3; d.dispatches = &ad; d.n_dispatches = 1;
            if (nvmtl_native_async_submit(rt, &d, NULL) != NVMTL_PM4_OK) { ok = 0; break; }
            if (nvmtl_native_async_wait(rt, 2000000000ull) != 0) { ok = 0; break; }
            if (snapshot_drifted(&before, "during the sync-pipeline loop")) {
                free(async_lat); free(sync_lat);
                return 9;
            }
        }
        if (!ok) { fprintf(stderr, "async-pipeline: sync batch %d failed\n", it); free(async_lat); free(sync_lat); return 7; }
        sync_lat[sync_measured++] = now_ms() - a;
        const int vr = verify_cb("sync batch");
        if (vr) { free(async_lat); free(sync_lat); return vr; }
    }
    qsort(sync_lat, (size_t)sync_measured, sizeof(double), cmp_double);
    const double sync_med = sync_lat[sync_measured / 2];

    nvmtl_native_async_stats st;
    nvmtl_native_async_stats_get(rt, &st);
    const double async_per_cb = async_med / (double)total;
    const double sync_per_cb = sync_med / (double)total;
    printf("async-pipeline: %u CBs/batch, %u max inflight, %d batches; async median %.3f ms/batch (%.3f us/CB), "
           "sync median %.3f ms/batch (%.3f us/CB), speedup %.2fx\n",
           total, inflight, iters, async_med, async_per_cb * 1000.0, sync_med, sync_per_cb * 1000.0,
           sync_med > 0 ? sync_med / async_med : 0.0);
    printf("async-pipeline: runtime stats submits=%llu completed=%llu failed=%llu deferred=%llu "
           "backpressure_waits=%llu set0_tables=%llu zero_copy_binds=%llu pool_hits=%llu\n",
           (unsigned long long)st.submits, (unsigned long long)st.completed, (unsigned long long)st.failed,
           (unsigned long long)st.deferred, (unsigned long long)st.backpressure_waits,
           (unsigned long long)st.set0_tables_written, (unsigned long long)st.zero_copy_binds,
           (unsigned long long)st.bo_pool_hits);
    free(async_lat); free(sync_lat);

    nvmtl_native_async_close(rt);
    nvmtl_phxn_c_bo_free(tc, ha);
    nvmtl_phxn_c_bo_free(tc, hb);
    for (uint32_t i = 0; i < total; i++) nvmtl_phxn_c_bo_free(tc, ch[i]);
    nvmtl_phxn_c_close(tc);
    free(ch); free(cva); free(csz); free(ccpu);
    free(order); free(items);
    tracker_destroy(&tr);

    const Snapshot after = snapshot();
    if (!after.ok) { fprintf(stderr, "async-pipeline: cannot read post-run snapshot\n"); return 9; }
    print_snapshot("after ", &after);
    int moved = 0;
    if (after.ws != before.ws) { fprintf(stderr, "async-pipeline: WindowServer PID changed %d -> %d\n", (int)before.ws, (int)after.ws); moved = 1; }
    for (int i = 0; i < kFaultCount; i++) {
        if (after.fault[i] != before.fault[i]) {
            fprintf(stderr, "async-pipeline: fault counter %s moved %llu -> %llu\n", kFaultSysctls[i],
                    (unsigned long long)before.fault[i], (unsigned long long)after.fault[i]);
            moved = 1;
        }
    }
    if (moved) return 9;
    printf("RESULT: PASS - async-pipeline, %u CBs/batch, async median %.3f ms (%.3f us/CB), sync median %.3f ms "
           "(%.3f us/CB), bit-exact every CB, 0 faults, WindowServer unchanged\n",
           total, async_med, async_per_cb * 1000.0, sync_med, sync_per_cb * 1000.0);
    return 0;
}

int main(int argc, char **argv)
{
    int iters = 50;
    int no_gpu = 0;
    int dry_run = 0;
    int dump = 0;
    uint32_t batch_steps = kBatchDefaultSteps;
    uint32_t total_steps = 64;
    uint32_t inflight = NVMTL_NATIVE_ASYNC_DEPTH;
    const char *mode_name = "clear";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-gpu")) no_gpu = 1;
        else if (!strcmp(argv[i], "--dry-run")) dry_run = 1;
        else if (!strcmp(argv[i], "--dump-ib")) { dry_run = 1; dump = 1; }
        else if (!strcmp(argv[i], "--iters") && i + 1 < argc) iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--batch") && i + 1 < argc) batch_steps = (uint32_t)strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(argv[i], "--total") && i + 1 < argc) total_steps = (uint32_t)strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(argv[i], "--inflight") && i + 1 < argc) inflight = (uint32_t)strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(argv[i], "--mode") && i + 1 < argc) mode_name = argv[++i];
        else {
            fprintf(stderr, "usage: %s [--iters N] [--no-gpu] "
                            "[--mode clear|vecadd|reduce|batch-vecadd|set0-vecadd|set0-batch-vecadd|"
                            "matmul|conv2d|reduce-f32|async-pipeline] [--batch N] [--total N] [--inflight N] "
                            "[--dry-run|--dump-ib]\n"
                            "  --mode clear        the proven constant-fill clear (default, Stage 1B)\n"
                            "  --mode vecadd       the extracted gfx1103 Wave32 C[tid] = A[tid] + B[tid] kernel\n"
                            "  --mode reduce       the extracted gfx1103 Wave32 LDS tree-reduction kernel\n"
                            "  --mode batch-vecadd N chained vecadd dispatches in ONE IB (Stage 2)\n"
                            "  --mode set0-vecadd  the same vecadd through DescriptorSet 0 storage buffers, the\n"
                            "                      metal2vulkan [[buffer(N)]] ABI (Stage 2C)\n"
                            "  --mode set0-batch-vecadd  N chained Set-0 dispatches in ONE IB (Stage 2C)\n"
                            "  --mode matmul       Stage 2D 128x128 fp32 matmul (Set-0 storage buffers, LDS tiling)\n"
                            "  --mode conv2d       Stage 2D 16x16x32x32 3x3 conv2d + bias + ReLU (Set-0)\n"
                            "  --mode reduce-f32   Stage 2D 65536-element fp32 sum+max tree reduction (Set-0)\n"
                            "  --mode async-pipeline  Stage 2D async multi-CB vecadd ring + event chain + async/sync\n"
                            "  --batch N           the chain length for the batch modes (default 64, max %u)\n"
                            "  --total N           async-pipeline: total command buffers per batch (default 64, max 256)\n"
                            "  --inflight N        async-pipeline: max CBs in flight (default 16, max 16)\n"
                            "  --dry-run           encode and verify the IB offline; no IOKit, no GPU, no sysctl\n"
                            "  --dump-ib           as --dry-run, and print every IB dword\n"
                            "  --no-gpu            open PhxBringup read-only; no submit\n", argv[0],
                    NVMTL_PM4_BATCH_MAX_DISPATCHES);
            return 2;
        }
    }
    if (iters < 1 || iters > 1000) { fprintf(stderr, "iters out of range\n"); return 2; }
    if (batch_steps < 1 || batch_steps > NVMTL_PM4_BATCH_MAX_DISPATCHES) {
        fprintf(stderr, "--batch out of range (1..%u)\n", NVMTL_PM4_BATCH_MAX_DISPATCHES);
        return 2;
    }
    if (total_steps < 1 || total_steps > 256) { fprintf(stderr, "--total out of range (1..256)\n"); return 2; }
    if (inflight < 1 || inflight > NVMTL_NATIVE_ASYNC_DEPTH) {
        fprintf(stderr, "--inflight out of range (1..%u)\n", NVMTL_NATIVE_ASYNC_DEPTH);
        return 2;
    }

    int have_mode = 0;
    int batch_mode = 0;
    int set0_mode = 0;        /* Stage 2C: --mode set0-vecadd */
    int set0_batch_mode = 0;  /* Stage 2C: --mode set0-batch-vecadd */
    int op_mode = 0;          /* Stage 2D: --mode matmul|conv2d|reduce-f32 */
    int async_pipeline_mode = 0;  /* Stage 2D: --mode async-pipeline */
    ProbeKernel op_kernel;
    memset(&op_kernel, 0, sizeof op_kernel);
    Stage1cMode stage1c = S1C_VECADD;
    if (!strcmp(mode_name, "vecadd")) { stage1c = S1C_VECADD; have_mode = 1; }
    else if (!strcmp(mode_name, "reduce")) { stage1c = S1C_REDUCE; have_mode = 1; }
    else if (!strcmp(mode_name, "batch-vecadd")) { batch_mode = 1; }
    else if (!strcmp(mode_name, "set0-vecadd")) { set0_mode = 1; }
    else if (!strcmp(mode_name, "set0-batch-vecadd")) { set0_batch_mode = 1; }
    else if (!strcmp(mode_name, "matmul") || !strcmp(mode_name, "conv2d") || !strcmp(mode_name, "reduce-f32")) {
        if (!probe_kernel_get(mode_name, &op_kernel)) { fprintf(stderr, "unknown Stage 2D operator '%s'\n", mode_name); return 2; }
        op_mode = 1;
    }
    else if (!strcmp(mode_name, "async-pipeline")) { async_pipeline_mode = 1; }
    else if (strcmp(mode_name, "clear")) {
        fprintf(stderr, "unknown mode '%s'\n", mode_name);
        return 2;
    }

    /* The pattern the hardware-proven probe used. */
    const uint32_t pattern[4] = { 0x7800c0deu, 0x13579bdfu, 0x2468ace0u, 0xc001d00du };

    /* ---- --dry-run: everything the live path does to the bytes, and nothing that touches a device ---- */
    if (dry_run) {
        /* Stage 2D: the three MPS-shaped Set-0 kernels and the async pipeline (zero IOKit). */
        if (op_mode) return operator_dry_run(&op_kernel);
        if (async_pipeline_mode) return async_pipeline_dry_run(total_steps, inflight);
        /* Stage 2C: the Set-0 descriptor ABI. Both modes share one encoder and one gate. */
        if (set0_mode) return set0_dry_run(0, 1, dump);
        if (set0_batch_mode) return set0_dry_run(1, batch_steps, dump);
        if (batch_mode) {
            printf("native_compute_probe: Stage 2 OFFLINE dry run, mode=batch-vecadd, %u chained dispatches "
                   "(no IOKit, no GPU)\n", batch_steps);
            const uint64_t arena_va = 0x0000000100000000ull;
            /* 256 dispatches is 9269 dwords; the batch arena's IB window is 64 KiB. */
            static uint32_t ib[16384];
            const uint32_t n = encode_batch_vecadd(arena_va + kBatchIsaOffset, arena_va + kBatchInputAOffset,
                                                   arena_va + kBatchInputBOffset, arena_va + kBatchOutputOffset,
                                                   batch_steps, ib, 16384);
            if (!n) return 6;
            if (dump) dump_batch_ib(ib, n, batch_steps);
            printf("encoded: %u dwords (%u bytes) for %u dispatches\n", n, n * 4u, batch_steps);

            /* The mandatory gate: the WHOLE multi-dispatch IB must decode as a clean CP stream. */
            size_t bad_at = 0;
            if (nvmtl_pm4_validate_ib(ib, n, &bad_at) != NVMTL_PM4_OK) {
                fprintf(stderr, "dry-run: CP packet walk REFUSED the IB at dword %zu (header 0x%08X)\n", bad_at,
                        ib[bad_at]);
                return 6;
            }

            /* The preamble is the proven 36 dwords, once. */
            for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++) {
                if (ib[i] != nvmtl_pm4_stage1c_preamble[i]) {
                    fprintf(stderr, "dry-run: preamble dword %u is 0x%08X, the proven value is 0x%08X\n", i, ib[i],
                            nvmtl_pm4_stage1c_preamble[i]);
                    return 6;
                }
            }

            /* Count the DISPATCH_DIRECT and CS_PARTIAL_FLUSH packets, so the reported shape is read off the bytes. */
            uint32_t dispatches = 0, barriers = 0, i = 0;
            while (i < n) {
                const uint32_t h = ib[i];
                const uint32_t op = (h >> 8) & 0xffu;
                const uint32_t count = (h >> 16) & 0x3fffu;
                if (op == NVMTL_PKT3_OP_NOP && count == 0x3fffu) break;
                if (op == NVMTL_PKT3_OP_DISPATCH_DIRECT) {
                    dispatches++;
                    const uint32_t init = ib[i + 4u];
                    if (init != (NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN)) {
                        fprintf(stderr, "dry-run: dispatch at dword %u has initiator 0x%x, not CS_W32_EN\n", i, init);
                        return 6;
                    }
                }
                if (h == NVMTL_PKT3_EVENT_WRITE_CS_PARTIAL_FLUSH) {
                    barriers++;
                    if (ib[i + 1u] != NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH) {
                        fprintf(stderr, "dry-run: EVENT_WRITE at dword %u has payload 0x%08X, not 0x%08X\n", i,
                                ib[i + 1u], NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH);
                        return 6;
                    }
                }
                i += 1u + count + 1u;
            }
            if (dispatches != batch_steps || barriers != (batch_steps > 0 ? batch_steps - 1u : 0u)) {
                fprintf(stderr, "dry-run: walked %u dispatches and %u barriers, expected %u and %u\n", dispatches,
                        barriers, batch_steps, batch_steps > 0 ? batch_steps - 1u : 0u);
                return 6;
            }

            printf("preamble: %u dwords match the hardware-proven packet (emitted once)\n",
                   nvmtl_pm4_stage1c_preamble_dwords);
            printf("dispatches: %u, each with CS_W32_EN initiator 0x%x\n", dispatches,
                   NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN);
            printf("inter-dispatch sync: %u x EVENT_WRITE(CS_PARTIAL_FLUSH 0x%04X) + ACQUIRE_MEM(GCR 0x%04X)\n",
                   barriers, NVMTL_EVENT_WRITE_CS_PARTIAL_FLUSH, NVMTL_ACQUIRE_GCR_CNTL);
            printf("walk: CP packet-walk gate PASS over all %u dwords, terminator clean\n", n);
            printf("RESULT: PASS - offline encode of a %u-dispatch single-IB batch, no device opened\n", batch_steps);
            return 0;
        }
        if (have_mode) {
            printf("native_compute_probe: Stage 1C OFFLINE dry run, mode=%s (no IOKit, no GPU)\n",
                   stage1c_name(stage1c));
            const uint64_t arena_va = 0x0000000100000000ull;
            uint32_t ib[256];
            uint32_t n = 0;
            if (!encode_stage1c(stage1c, arena_va, ib, &n)) return 6;
            if (dump) dump_stage1c_ib(ib, n, stage1c);
            printf("encoded: %u dwords (%u bytes)\n", n, n * 4u);
            if (!stage1c_ib_is_proven(ib, n, stage1c)) return 6;

            /* Every invariant the live path relies on, checked on the bytes themselves. */
            const uint32_t preamble = nvmtl_pm4_stage1c_preamble_dwords;
            for (uint32_t i = 0; i < preamble; i++) {
                if (ib[i] != nvmtl_pm4_stage1c_preamble[i]) {
                    fprintf(stderr, "dry-run: preamble dword %u is 0x%08X, the proven value is 0x%08X\n",
                            i, ib[i], nvmtl_pm4_stage1c_preamble[i]);
                    return 6;
                }
            }
            const uint32_t initiator = ib[n - 3];   /* header, dims, initiator, then the 2-dword tail */
            if (initiator != (NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN)) {
                fprintf(stderr, "dry-run: initiator 0x%x does not carry CS_W32_EN\n", initiator);
                return 6;
            }
            const IbWalk w = walk_ib(ib, n);
            printf("preamble: %u dwords match the hardware-proven packet\n", preamble);
            printf("initiator: 0x%x (COMPUTE_SHADER_EN | CS_W32_EN)\n", initiator);
            printf("walk: %u packets, DISPATCH_DIRECT at dword %u, terminator clean\n", w.packets, w.dispatch_at);
            printf("RESULT: PASS - offline encode of the %s kernel, no device opened\n", stage1c_name(stage1c));
            return 0;
        }
        printf("native_compute_probe: Stage 1B OFFLINE dry run (no IOKit, no GPU)\n");
        /* A representative arena: 4096-byte-aligned, low VA, clear of the output. */
        const uint64_t arena_va = 0x0000000100000000ull;
        uint32_t ib[256];
        uint32_t n = 0;
        if (!encode_proven(arena_va, ib, 256, &n, pattern)) return 6;
        if (dump) dump_ib(ib, n);
        printf("encoded: %u dwords (%u expected: %u packet + %u tail)\n", n,
               NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS, NVMTL_PM4_VERIFIED_CLEAR_DWORDS,
               NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS);
        printf("initiator: 0x%x (proven 0x%x)\n", ib[NVMTL_VC_INITIATOR], NVMTL_VC_INITIATOR_PROVEN);
        if (!ib_is_proven(ib, n, "dry-run")) return 6;
        if (ib[NVMTL_VC_INITIATOR] != NVMTL_VC_INITIATOR_PROVEN) {
            fprintf(stderr, "dry-run: initiator is not the proven value\n");
            return 6;
        }
        /* The three parameterised fields must carry this arena's addresses. */
        if (ib[NVMTL_VC_PGM_LO_VALUE] != (uint32_t)((arena_va + kIsaOffset) >> 8) ||
            ib[NVMTL_VC_PGM_HI_VALUE] != (uint32_t)((arena_va + kIsaOffset) >> 40) ||
            ib[NVMTL_VC_TARGET_LO] != (uint32_t)(arena_va + kOutputOffset) ||
            ib[NVMTL_VC_TARGET_HI] != ((uint32_t)((arena_va + kOutputOffset) >> 32) | 0x100000u)) {
            fprintf(stderr, "dry-run: the address fields do not carry the arena addresses\n");
            return 6;
        }
        const IbWalk w = walk_ib(ib, n);
        printf("walk: %u packets, DISPATCH_DIRECT at dword %u, terminator clean\n", w.packets, w.dispatch_at);
        printf("RESULT: PASS - offline encode is the proven %u-dword IB, no device opened\n",
               NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS);
        return 0;
    }

    printf("native_compute_probe: live probe (euid=%u)\n", (unsigned)geteuid());

    const Snapshot before = snapshot();
    if (!before.ok) { fprintf(stderr, "cannot read the pre-run snapshot\n"); return 3; }
    print_snapshot("before", &before);

    /* Stage 2D live paths use the pure-C PhxNativeABI transport (nvmtl_pm4_phxn_c), not the C++ probe adapter. */
    if (op_mode || async_pipeline_mode) {
        if (no_gpu) {
            nvmtl_phxn_c *tc = NULL; char e[160] = {0};
            if (!nvmtl_phxn_c_open(&tc, e, sizeof e)) { fprintf(stderr, "cannot open PhxBringup: %s\n", e); return 3; }
            nvmtl_phxn_c_info info; memset(&info, 0, sizeof info);
            (void)nvmtl_phxn_c_query_info(tc, &info);
            printf("--no-gpu: PhxBringup opened (kext build %u, vmid %u), nothing submitted\n", info.kext_build, info.vmid);
            nvmtl_phxn_c_close(tc);
            return 0;
        }
        if (op_mode) return run_operator_live(&op_kernel, iters, before);
        return run_async_pipeline_live(total_steps, inflight, iters, before);
    }

    nvmtl_live::PhxnState st;
    if (!nvmtl_live::phxn_open(&st)) { fprintf(stderr, "cannot open PhxBringup\n"); return 3; }
    printf("PhxBringup: opened, context=%u\n", st.context);

    if (no_gpu) {
        nvmtl_live::phxn_close(&st);
        printf("--no-gpu: read-only checks only, nothing submitted\n");
        return 0;
    }

    /* ---- Stage 2C live path: the Set-0 descriptor ABI ---- */
    if (set0_mode || set0_batch_mode) {
        nvmtl_live::phxn_close(&st);
        return run_set0_live(set0_batch_mode, set0_batch_mode ? batch_steps : 1u, iters, before);
    }

    /* ---- Stage 1C live path: the extracted Wave32 kernels ---- */
    if (have_mode) return run_stage1c_live(stage1c, iters, before);

    /* ---- Stage 2 live path: the chained single-IB batch ---- */
    if (batch_mode) {
        nvmtl_live::phxn_close(&st);
        return run_batch_live(batch_steps, iters, before);
    }

    nvmtl_pm4_transport t = nvmtl_live::phxn_transport_ops(&st);
    uint32_t ctx = 0;
    if (!t.ctx_create(t.ctx, &ctx)) { fprintf(stderr, "ctx_create failed\n"); nvmtl_live::phxn_close(&st); return 5; }

    /* ---- 1. one arena BO: ISA + IB + output, CPU-readable ---- */
    uint32_t arena_handle = 0;
    uint64_t arena_va = 0, arena_size = 0;
    if (!t.bo_alloc(t.ctx, kArenaBytes, 4096, 0, &arena_handle, &arena_va, &arena_size)) {
        fprintf(stderr, "arena BO allocation/mapping failed\n"); nvmtl_live::phxn_close(&st); return 5;
    }
    printf("arena: handle=%u va=0x%llx size=%llu\n", arena_handle, (unsigned long long)arena_va,
           (unsigned long long)arena_size);

    uint8_t *cpu = nullptr;
    for (uint32_t i = 0; i < st.n_entries; i++)
        if (st.entries[i].handle == arena_handle) cpu = (uint8_t *)st.entries[i].cpu;
    if (!cpu) { fprintf(stderr, "arena has no CPU mapping\n"); nvmtl_live::phxn_close(&st); return 5; }

    const uint64_t ib_va = arena_va + kIbOffset;

    /* ---- 2. stage the ISA and encode the proven dispatch ---- */
    memset(cpu, 0, (size_t)kArenaBytes);
    memcpy(cpu + kIsaOffset, kClearShader, sizeof kClearShader);

    uint32_t ib[256];
    uint32_t ib_dwords = 0;
    if (!encode_proven(arena_va, ib, 256, &ib_dwords, pattern)) {
        nvmtl_live::phxn_close(&st); return 6;
    }
    printf("encoded: %u dwords (%u expected: %u packet + %u tail), initiator=0x%x\n", ib_dwords,
           NVMTL_PM4_VERIFIED_CLEAR_SUBMIT_DWORDS, NVMTL_PM4_VERIFIED_CLEAR_DWORDS,
           NVMTL_PM4_VERIFIED_CLEAR_TAIL_DWORDS, ib[NVMTL_VC_INITIATOR]);

    /* THE GATE. The encoded IB must decode as a clean CP packet stream before it is allowed anywhere near the
     * hardware. Stage 1B's hang was an IB that walked 486 dwords off its own end; this refuses that shape. */
    if (!ib_is_proven(ib, ib_dwords, "pre-submit")) {
        fprintf(stderr, "REFUSING to submit: the encoded IB is not the proven packet stream\n");
        nvmtl_live::phxn_close(&st); return 6;
    }
    if (ib[NVMTL_VC_INITIATOR] != NVMTL_VC_INITIATOR_PROVEN) {
        fprintf(stderr, "REFUSING to submit: initiator 0x%x is not the proven 0x%x\n",
                ib[NVMTL_VC_INITIATOR], NVMTL_VC_INITIATOR_PROVEN);
        nvmtl_live::phxn_close(&st); return 6;
    }
    memcpy(cpu + kIbOffset, ib, ib_dwords * sizeof(uint32_t));

    /* Poison the output so a no-op would be caught. */
    for (uint32_t i = 0; i < kOutDwords; i++) {
        const uint32_t poison = ~pattern[i & 3];
        memcpy(cpu + kOutputOffset + i * 4, &poison, 4);
    }
    __sync_synchronize();

    /* ---- 3 and 4. submit and wait ---- */
    uint64_t seq = 0;
    const double t0 = now_ms();
    if (!t.submit_ib(t.ctx, ctx, ib_va, ib_dwords, NVMTL_PM4_IP_COMPUTE, &seq)) {
        fprintf(stderr, "submit failed\n"); nvmtl_live::phxn_close(&st); return 7;
    }
    int retired = 0;
    if (!t.wait_seq(t.ctx, seq, PHXN_WAIT_CAP_NS, &retired) || !retired) {
        fprintf(stderr, "fence did not retire (seq=%llu)\n", (unsigned long long)seq);
        nvmtl_live::phxn_close(&st); return 7;
    }
    const double t1 = now_ms();
    printf("submit: seq=%llu retired, first submit-to-fence %.3f ms\n", (unsigned long long)seq, t1 - t0);

    /* The first submission is the risky one: check the fault counters and WindowServer BEFORE any repeat. */
    if (snapshot_drifted(&before, "after the first submit")) {
        fprintf(stderr, "ABORT: a fault counter moved or WindowServer changed after the first submit\n");
        (void)t.bo_free(t.ctx, arena_handle);
        nvmtl_live::phxn_close(&st);
        return 9;
    }

    /* ---- 5. bit-exact readback ---- */
    __sync_synchronize();
    uint32_t mismatches = 0, first_bad = 0;
    for (uint32_t i = 0; i < kOutDwords; i++) {
        uint32_t got = 0;
        memcpy(&got, cpu + kOutputOffset + i * 4, 4);
        if (got != pattern[i & 3]) { if (!mismatches) first_bad = i; mismatches++; }
    }
    printf("readback: %u/%u dwords match, %u mismatches", kOutDwords - mismatches, kOutDwords, mismatches);
    if (mismatches) printf(" (first bad index %u)", first_bad);
    printf("\n");
    if (mismatches) { nvmtl_live::phxn_close(&st); return 8; }

    /* ---- 6. latency over N submissions ---- */
    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) { nvmtl_live::phxn_close(&st); return 5; }
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        for (uint32_t k = 0; k < kOutDwords; k++) {
            const uint32_t poison = ~pattern[k & 3];
            memcpy(cpu + kOutputOffset + k * 4, &poison, 4);
        }
        __sync_synchronize();
        const double a = now_ms();
        uint64_t s2 = 0;
        if (!t.submit_ib(t.ctx, ctx, ib_va, ib_dwords, NVMTL_PM4_IP_COMPUTE, &s2)) break;
        int r2 = 0;
        if (!t.wait_seq(t.ctx, s2, PHXN_WAIT_CAP_NS, &r2) || !r2) break;
        lat[measured++] = now_ms() - a;
        /* Check after every submission, so a fault aborts immediately rather than after the remaining iterations. */
        if (snapshot_drifted(&before, "during the latency loop")) {
            fprintf(stderr, "ABORT: a fault counter moved or WindowServer changed after %d submissions\n", measured);
            free(lat);
            (void)t.bo_free(t.ctx, arena_handle);
            nvmtl_live::phxn_close(&st);
            return 9;
        }
    }
    if (measured == 0) { free(lat); fprintf(stderr, "latency loop submitted nothing\n"); nvmtl_live::phxn_close(&st); return 7; }
    qsort(lat, (size_t)measured, sizeof(double), cmp_double);
    const double median = lat[measured / 2];
    printf("latency: %d/%d submissions, median %.3f ms, min %.3f ms, max %.3f ms\n",
           measured, iters, median, lat[0], lat[measured - 1]);
    free(lat);

    /* ---- 7. teardown and the post-run snapshot ---- */
    const int freed = t.bo_free(t.ctx, arena_handle);
    nvmtl_live::phxn_close(&st);
    printf("teardown: arena %s\n", freed ? "freed" : "FREE FAILED");

    const Snapshot after = snapshot();
    if (!after.ok) { fprintf(stderr, "cannot read the post-run snapshot\n"); return 9; }
    print_snapshot("after ", &after);

    int bad = 0;
    if (after.ws != before.ws) { fprintf(stderr, "WindowServer PID changed %d -> %d\n", (int)before.ws, (int)after.ws); bad = 1; }
    for (int i = 0; i < kFaultCount; i++) {
        if (after.fault[i] != before.fault[i]) {
            fprintf(stderr, "fault counter %s moved %llu -> %llu\n", kFaultSysctls[i],
                    (unsigned long long)before.fault[i], (unsigned long long)after.fault[i]);
            bad = 1;
        }
    }
    if (bad) return 9;

    printf("RESULT: PASS - %u dwords bit-exact, %d submissions, median %.3f ms, 0 faults, WindowServer unchanged\n",
           kOutDwords, measured, median);
    return 0;
}
