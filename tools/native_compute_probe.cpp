/*
 * native_compute_probe.cpp - Stage 1B: the standalone live-GPU probe for the native compute backend.
 *
 * Drives the live PhxBringup (v2, build 36) on the 780M through nvmtl_pm4_compute's hardware-verified encoder and
 * nvmtl_pm4_phxn_transport's real ABI adapter. It changes nothing on the system: no kext, bundle, AuxKC, EFI,
 * NMTrustList or WindowServer state is touched, and the only GPU work it submits is the constant-fill clear that
 * this project has already executed successfully on hardware.
 *
 * What it proves, in order:
 *   1. GPUVM BO allocation and mapping through the real ABI (one arena BO, CPU-readable for readback).
 *   2. nvmtl_pm4_emit_verified_clear encodes the proven 78-dword sequence.
 *   3. PhxNativeABI submits it on the compute queue.
 *   4. The EOP sequence retires.
 *   5. The readback is bit-exact: every element equals the pattern the shader was given.
 *   6. 50 consecutive submissions, reporting the median submit-to-fence latency.
 *   7. The WindowServer PID and all five fault counters are unchanged across the run.
 *
 * Usage: native_compute_probe [--iters N] [--no-gpu]
 *   --no-gpu   run only the read-only ABI checks (no submit). Safe on any machine.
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

/* Arena geometry, matching the verified probe: a 16 KiB command page whose first 8 KiB are the ISA, and a 4 KiB
 * output region the clear writes. The verified packet's descriptor is stride 16 x 64 records = 1024 bytes, so the
 * output region is 1024 bytes and 64 dwords are compared. */
static const uint64_t kArenaBytes   = 16384;
static const uint64_t kIsaOffset    = 0;
static const uint64_t kIbOffset     = 0x1000;
static const uint64_t kOutputOffset = 0x2010;
static const uint32_t kRecords      = 64;
static const uint32_t kStride       = 16;
static const uint32_t kOutDwords    = (kRecords * kStride) / 4;   /* 256 dwords */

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

int main(int argc, char **argv)
{
    int iters = 50;
    int no_gpu = 0;
    int dry_run = 0;
    int dump = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-gpu")) no_gpu = 1;
        else if (!strcmp(argv[i], "--dry-run")) dry_run = 1;
        else if (!strcmp(argv[i], "--dump-ib")) { dry_run = 1; dump = 1; }
        else if (!strcmp(argv[i], "--iters") && i + 1 < argc) iters = atoi(argv[++i]);
        else {
            fprintf(stderr, "usage: %s [--iters N] [--no-gpu] [--dry-run|--dump-ib]\n"
                            "  --dry-run   encode and verify the proven IB offline; no IOKit, no GPU, no sysctl\n"
                            "  --dump-ib   as --dry-run, and print every IB dword\n"
                            "  --no-gpu    open PhxBringup read-only; no submit\n", argv[0]);
            return 2;
        }
    }
    if (iters < 1 || iters > 1000) { fprintf(stderr, "iters out of range\n"); return 2; }

    /* The pattern the hardware-proven probe used. */
    const uint32_t pattern[4] = { 0x7800c0deu, 0x13579bdfu, 0x2468ace0u, 0xc001d00du };

    /* ---- --dry-run: everything the live path does to the bytes, and nothing that touches a device ---- */
    if (dry_run) {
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

    printf("native_compute_probe: Stage 1B live probe (euid=%u)\n", (unsigned)geteuid());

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
