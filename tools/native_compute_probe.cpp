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

#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_phxn_transport.h"
#include "nvmtl_gfx1103_vecadd_u32.h"
#include "nvmtl_gfx1103_reduce_u32.h"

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

int main(int argc, char **argv)
{
    int iters = 50;
    int no_gpu = 0;
    int dry_run = 0;
    int dump = 0;
    uint32_t batch_steps = kBatchDefaultSteps;
    const char *mode_name = "clear";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-gpu")) no_gpu = 1;
        else if (!strcmp(argv[i], "--dry-run")) dry_run = 1;
        else if (!strcmp(argv[i], "--dump-ib")) { dry_run = 1; dump = 1; }
        else if (!strcmp(argv[i], "--iters") && i + 1 < argc) iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--batch") && i + 1 < argc) batch_steps = (uint32_t)strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(argv[i], "--mode") && i + 1 < argc) mode_name = argv[++i];
        else {
            fprintf(stderr, "usage: %s [--iters N] [--no-gpu] [--mode clear|vecadd|reduce|batch-vecadd] [--batch N] "
                            "[--dry-run|--dump-ib]\n"
                            "  --mode clear        the proven constant-fill clear (default, Stage 1B)\n"
                            "  --mode vecadd       the extracted gfx1103 Wave32 C[tid] = A[tid] + B[tid] kernel\n"
                            "  --mode reduce       the extracted gfx1103 Wave32 LDS tree-reduction kernel\n"
                            "  --mode batch-vecadd N chained vecadd dispatches in ONE IB (Stage 2; --dry-run to encode\n"
                            "                      offline, otherwise it submits on the compute queue)\n"
                            "  --batch N           the chain length for batch-vecadd (default 64, max %u)\n"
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

    int have_mode = 0;
    int batch_mode = 0;
    Stage1cMode stage1c = S1C_VECADD;
    if (!strcmp(mode_name, "vecadd")) { stage1c = S1C_VECADD; have_mode = 1; }
    else if (!strcmp(mode_name, "reduce")) { stage1c = S1C_REDUCE; have_mode = 1; }
    else if (!strcmp(mode_name, "batch-vecadd")) { batch_mode = 1; }
    else if (strcmp(mode_name, "clear")) {
        fprintf(stderr, "unknown mode '%s'\n", mode_name);
        return 2;
    }

    /* The pattern the hardware-proven probe used. */
    const uint32_t pattern[4] = { 0x7800c0deu, 0x13579bdfu, 0x2468ace0u, 0xc001d00du };

    /* ---- --dry-run: everything the live path does to the bytes, and nothing that touches a device ---- */
    if (dry_run) {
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

    nvmtl_live::PhxnState st;
    if (!nvmtl_live::phxn_open(&st)) { fprintf(stderr, "cannot open PhxBringup\n"); return 3; }
    printf("PhxBringup: opened, context=%u\n", st.context);

    if (no_gpu) {
        nvmtl_live::phxn_close(&st);
        printf("--no-gpu: read-only checks only, nothing submitted\n");
        return 0;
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
