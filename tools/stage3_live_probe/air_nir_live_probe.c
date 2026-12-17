/*
 * air_nir_live_probe.c - Stage 3 Phase 4A: the first real-hardware run of AIR -> NIR -> ACO on the Radeon 780M.
 *
 * WHAT THIS DOES
 *
 * For each of the nine hand-written Stage 3 AIR fixtures (ten cases, because ptr_phi_store is run with cond=1 and
 * cond=0, and simdgroup_reduce is run at 64x1x1 and 48x1x1), the probe:
 *
 *   1. compiles the AIR text through the narrow C ABI: air_nir_compile_text() -> air_nir_validate() (G1, the NIR
 *      validation gate) -> air_nir_to_isa() (G2, zero ACO diagnostics, Wave32, s_endpgm last);
 *   2. checks the compiler's own resource signature (COMPUTE_PGM_RSRC1/2/3, USER_SGPR, LDS_SIZE, scratch);
 *   3. packs COMPUTE_USER_DATA from the AIR metadata order (each buffer is one 64-bit BDA, two words; then each
 *      scalar argument one word) and builds a Stage 1C dispatch with nvmtl_pm4_emit_compute_dispatch_bda();
 *   4. walks the resulting IB with nvmtl_pm4_validate_ib(), the CP packet-walk gate.
 *
 * --dry-run stops there. It makes no IOKit call, opens no device and submits nothing; it can run on any host with
 * a Mesa checkout and the probe built.
 *
 * --live opens the unprivileged PhxBringup user client through nvmtl_pm4_phxn_c, allocates one BO per case
 * (ISA + IB + data + optional scratch), stages deterministic inputs and a CPU reference, submits, waits for the
 * fence, and compares the output buffer bit for bit. The abort discipline is the same one every earlier live probe
 * uses: the five fault counters and the WindowServer PID are sampled before the run, after EVERY submission, and
 * at the end; any movement stops the run with exit 9 and nothing is retried. The kext build is read from
 * PHXN_SEL_QUERYINFO and must be 36.
 *
 * No system file is modified: no bundle, trust list, AuxKC, EFI, NVRAM, SIP or AMFI change. This is an
 * unprivileged user-client submission on the compute queue, and the caller runs it at euid 501.
 *
 * Exit codes: 0 pass; 2 argument error; 3 PhxBringup open failed; 4 ABI/kext-build mismatch; 5 BO/map failed;
 *             6 compile or encode refused; 7 submit/fence failed; 8 readback mismatch; 9 fault counter moved,
 *             WindowServer changed or a zero-copy gate is not online.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/types.h>

#include "air_nir_abi.h"
#include "nvmtl_pm4_compute.h"
#include "nvmtl_pm4_phxn_c.h"

#define PROBE_WAIT_NS        2000000000ull
#define PROBE_IB_DWORDS      512u
#define PROBE_ARENA_ISA_OFF  0u
#define PROBE_ARENA_IB_OFF   0x1000u
#define PROBE_ARENA_DATA_OFF 0x2000u
/* Enough scratch ring slots for every wave a 64-workgroup grid can have resident. A 64-thread workgroup is two
 * waves, so the largest grid here is 128 waves; 512 leaves ample headroom and costs 128 KiB for a 256-byte wave. */
#define PROBE_SCRATCH_WAVES  512u

static const uint32_t kIsaMagicEnd = NVMTL_GFX11_S_ENDPGM;

/* ---- system health snapshot ---------------------------------------------------------------------------------- */

static const char *const kFaultSysctls[] = {
    "debug.phx_pm_errors",
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
};
#define PROBE_FAULT_COUNT ((int)(sizeof kFaultSysctls / sizeof kFaultSysctls[0]))

/* The five display-stack gates that read 1/1/1/1/1 when the three-layer async zero-copy path is online. */
static const char *const kZcGateSysctls[] = {
    "debug.phx_surfshare",
    "debug.nvaccel_iop",
    "debug.nvaccel_iop_flip",
    "debug.phxfb_zerocopy",
    "debug.phxfb_zc_async",
};
#define PROBE_GATE_COUNT ((int)(sizeof kZcGateSysctls / sizeof kZcGateSysctls[0]))

typedef struct {
    pid_t ws;
    uint64_t fault[PROBE_FAULT_COUNT];
    uint64_t gate[PROBE_GATE_COUNT];
    int ok;
} probe_snapshot;

static int read_sysctl_u64(const char *name, uint64_t *out)
{
    uint64_t v = 0;
    size_t n = sizeof v;
    if (sysctlbyname(name, &v, &n, NULL, 0) != 0) return 0;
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
    for (size_t i = 0; i < count; i++) {
        if (!strcmp(procs[i].kp_proc.p_comm, "WindowServer")) { found = procs[i].kp_proc.p_pid; break; }
    }
    free(procs);
    return found;
}

static probe_snapshot take_snapshot(void)
{
    probe_snapshot s;
    memset(&s, 0, sizeof s);
    s.ws = windowserver_pid();
    s.ok = s.ws != 0;
    for (int i = 0; i < PROBE_FAULT_COUNT; i++) s.ok = s.ok && read_sysctl_u64(kFaultSysctls[i], &s.fault[i]);
    for (int i = 0; i < PROBE_GATE_COUNT; i++) s.ok = s.ok && read_sysctl_u64(kZcGateSysctls[i], &s.gate[i]);
    return s;
}

static void print_snapshot(const char *tag, const probe_snapshot *s)
{
    printf("%s: euid=%u WindowServer=%d", tag, (unsigned)geteuid(), (int)s->ws);
    for (int i = 0; i < PROBE_FAULT_COUNT; i++)
        printf(" %s=%llu", kFaultSysctls[i] + 6, (unsigned long long)s->fault[i]);
    printf(" zc_gates=");
    for (int i = 0; i < PROBE_GATE_COUNT; i++)
        printf("%s%llu", i ? "/" : "", (unsigned long long)s->gate[i]);
    printf("\n");
}

static int snapshot_faults_zero(const probe_snapshot *s)
{
    for (int i = 0; i < PROBE_FAULT_COUNT; i++)
        if (s->fault[i] != 0) return 0;
    return 1;
}

static int snapshot_gates_online(const probe_snapshot *s)
{
    for (int i = 0; i < PROBE_GATE_COUNT; i++)
        if (s->gate[i] != 1) return 0;
    return 1;
}

static int snapshot_drifted(const probe_snapshot *base, const char *when)
{
    const probe_snapshot now = take_snapshot();
    if (!now.ok) {
        fprintf(stderr, "%s: cannot read the health counters -- stopping\n", when);
        return 1;
    }
    int moved = 0;
    if (now.ws != base->ws) {
        fprintf(stderr, "%s: WindowServer PID changed %d -> %d -- stopping\n", when, (int)base->ws, (int)now.ws);
        moved = 1;
    }
    for (int i = 0; i < PROBE_FAULT_COUNT; i++) {
        if (now.fault[i] != base->fault[i]) {
            fprintf(stderr, "%s: fault counter %s moved %llu -> %llu -- stopping\n", when, kFaultSysctls[i],
                    (unsigned long long)base->fault[i], (unsigned long long)now.fault[i]);
            moved = 1;
        }
    }
    return moved;
}

/* ---- the cases ----------------------------------------------------------------------------------------------- */

typedef enum {
    CASE_VECADD = 0,
    CASE_REDUCE_64,
    CASE_REDUCE_48,
    CASE_SWITCH_SELECT,
    CASE_SHUFFLEVECTOR,
    CASE_AIR_MATH,
    CASE_THREADGROUP,
    CASE_PARSER_SHAPES,
    CASE_PTR_PHI_COND1,
    CASE_PTR_PHI_COND0,
    CASE_HELPER_INLINE,
    CASE_WIDE_ARG,
    CASE_COUNT
} case_id;

typedef struct {
    case_id id;
    const char *name;
    const char *fixture;
    unsigned tg[3];
    unsigned grid[3];
    unsigned n_buffers;     /* BDA buffer arguments in AIR metadata order */
    unsigned n_scalars;     /* scalar arguments that follow the buffers */
    uint32_t scalar[4];
    unsigned user_sgpr;     /* n_buffers * 2 + n_scalars, or 2 in the argument-table ABI */
    unsigned lds_bytes;     /* expected ACO config.lds_size */
    uint32_t scratch_bytes_per_wave; /* 0 or the expected ACO value */
    unsigned expect_arg_buffer;      /* 1 -> the indirect argument-table ABI must be selected */
    unsigned expect_arg_buffer_bytes;
} case_desc;

static const case_desc kCases[CASE_COUNT] = {
    { CASE_VECADD, "vecadd", "vecadd.ll",
      {64, 1, 1}, {64, 1, 1}, 3, 1, {4096u, 0u, 0u, 0u}, 7, 0, 0u, 0, 0u },
    { CASE_REDUCE_64, "simdgroup_reduce@64x1x1", "simdgroup_reduce.ll",
      {64, 1, 1}, {64, 1, 1}, 2, 1, {4096u, 0u, 0u, 0u}, 5, 256, 0u, 0, 0u },
    { CASE_REDUCE_48, "simdgroup_reduce@48x1x1", "simdgroup_reduce.ll",
      {48, 1, 1}, {64, 1, 1}, 2, 1, {4096u, 0u, 0u, 0u}, 5, 256, 0u, 0, 0u },
    { CASE_SWITCH_SELECT, "switch_select", "switch_select.ll",
      {64, 1, 1}, {64, 1, 1}, 2, 0, {0u, 0u, 0u, 0u}, 4, 0, 0u, 0, 0u },
    { CASE_SHUFFLEVECTOR, "shufflevector_shapes", "shufflevector_shapes.ll",
      {64, 1, 1}, {4, 1, 1}, 3, 0, {0u, 0u, 0u, 0u}, 6, 0, 0u, 0, 0u },
    { CASE_AIR_MATH, "air_math_family", "air_math_family.ll",
      {64, 1, 1}, {1, 1, 1}, 2, 0, {0u, 0u, 0u, 0u}, 4, 0, 0u, 0, 0u },
    { CASE_THREADGROUP, "threadgroup_buffer", "threadgroup_buffer.ll",
      {64, 1, 1}, {1, 1, 1}, 2, 0, {0u, 0u, 0u, 0u}, 4, 256, 0u, 0, 0u },
    { CASE_PARSER_SHAPES, "parser_shapes", "parser_shapes.ll",
      {64, 1, 1}, {4, 1, 1}, 3, 0, {0u, 0u, 0u, 0u}, 6, 0, 0u, 0, 0u },
    { CASE_PTR_PHI_COND1, "ptr_phi_store@cond=1", "ptr_phi_store.ll",
      {64, 1, 1}, {1, 1, 1}, 1, 1, {1u, 0u, 0u, 0u}, 3, 0, 256u, 0, 0u },
    { CASE_PTR_PHI_COND0, "ptr_phi_store@cond=0", "ptr_phi_store.ll",
      {64, 1, 1}, {1, 1, 1}, 1, 1, {0u, 0u, 0u, 0u}, 3, 0, 256u, 0, 0u },
    /* Phase 4B. helper_inline_basic: the helper's alloca makes it use scratch (256 B/wave). */
    { CASE_HELPER_INLINE, "helper_inline_basic", "helper_inline_basic.ll",
      {64, 1, 1}, {4, 1, 1}, 1, 1, {200u, 0u, 0u, 0u}, 3, 0, 256u, 0, 0u },
    /* Phase 4B. 9 buffers + 4 scalars = 22 direct USER_DATA words -> indirect argument-table ABI.
     * Layout in metadata order: b0..b7 at 0..56, out at 64, s0..s3 at 72,76,80,84; padded to 88 bytes. */
    { CASE_WIDE_ARG, "wide_arg_buffer", "wide_arg_buffer.ll",
      {64, 1, 1}, {1, 1, 1}, 9, 4, {1000u, 2000u, 3000u, 4000u}, 2, 0, 0u, 1, 88u },
};

static uint64_t align_up_u64(uint64_t v, uint64_t a)
{
    if (!a) a = 1;
    return (v + a - 1u) & ~(a - 1u);
}

static uint64_t case_buffer_bytes(case_id id, unsigned b)
{
    switch (id) {
    case CASE_VECADD:         return 4096ull * 4ull;
    case CASE_REDUCE_64:
    case CASE_REDUCE_48:      return b == 0 ? 4096ull * 4ull : 64ull * 4ull;
    case CASE_SWITCH_SELECT:  return 4096ull * 4ull;
    case CASE_SHUFFLEVECTOR:  return b == 0 ? 256ull * 12ull : b == 1 ? 256ull * 8ull : 256ull * 4ull;
    case CASE_AIR_MATH:       return 64ull * 4ull;
    case CASE_THREADGROUP:    return 64ull * 4ull;
    case CASE_PARSER_SHAPES:  return 1024ull;
    case CASE_PTR_PHI_COND1:
    case CASE_PTR_PHI_COND0:  return 256ull;
    case CASE_HELPER_INLINE:  return 256ull * 4ull;
    case CASE_WIDE_ARG:       return 64ull * 4ull;
    default:                  return 0;
    }
}

static unsigned case_out_buffer(case_id id)
{
    switch (id) {
    case CASE_VECADD:         return 2;
    case CASE_REDUCE_64:
    case CASE_REDUCE_48:      return 1;
    case CASE_SWITCH_SELECT:  return 1;
    case CASE_SHUFFLEVECTOR:  return 2;
    case CASE_AIR_MATH:       return 1;
    case CASE_THREADGROUP:    return 1;
    case CASE_PARSER_SHAPES:  return 2;
    case CASE_PTR_PHI_COND1:
    case CASE_PTR_PHI_COND0:  return 0;
    case CASE_HELPER_INLINE:  return 0;
    case CASE_WIDE_ARG:       return 8;
    default:                  return 0;
    }
}

static uint32_t case_out_words(case_id id)
{
    return (uint32_t)(case_buffer_bytes(id, case_out_buffer(id)) / 4ull);
}

/* ---- arena layout -------------------------------------------------------------------------------------------- */

typedef struct {
    uint64_t base_va;
    uint64_t isa_off;
    uint64_t ib_off;
    uint64_t buf_off[16];
    uint64_t buf_bytes[16];
    uint64_t scratch_off;
    uint64_t scratch_size;
    uint64_t total_size;
} probe_layout;

static int make_layout(const case_desc *c, uint64_t isa_bytes, uint32_t scratch_bytes_per_wave,
                       uint64_t base_va, probe_layout *L)
{
    memset(L, 0, sizeof *L);
    L->base_va = base_va;
    L->isa_off = PROBE_ARENA_ISA_OFF;
    L->ib_off = PROBE_ARENA_IB_OFF;
    if (isa_bytes == 0 || isa_bytes > PROBE_ARENA_IB_OFF) return 0;
    uint64_t off = PROBE_ARENA_DATA_OFF;
    for (unsigned b = 0; b < c->n_buffers; b++) {
        L->buf_off[b] = off;
        L->buf_bytes[b] = case_buffer_bytes(c->id, b);
        off += align_up_u64(L->buf_bytes[b], 256u);
    }
    if (scratch_bytes_per_wave) {
        const uint32_t stride = scratch_bytes_per_wave | NVMTL_GFX11_SCRATCH_GRANULE;
        L->scratch_off = align_up_u64(off, 256u);
        L->scratch_size = (uint64_t)PROBE_SCRATCH_WAVES * (uint64_t)stride;
        off = L->scratch_off + L->scratch_size;
    }
    L->total_size = align_up_u64(off, 4096u);
    return L->total_size != 0;
}

/* ---- fixture staging and CPU reference ----------------------------------------------------------------------- */

static uint32_t f32_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static float bits_f32(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

/* Fill every buffer in the arena (inputs plus a poisoned output) and write the expected output words into `ref`.
 * The reference is derived from the AIR fixture's semantics; it is computed with the same IEEE operations the
 * shader performs. */
static void fill_case(const case_desc *c, uint8_t *mem, const probe_layout *L, uint32_t *ref)
{
    const unsigned outb = case_out_buffer(c->id);
    uint32_t *out = (uint32_t *)(mem + L->buf_off[outb]);
    const uint32_t out_words = case_out_words(c->id);
    for (uint32_t i = 0; i < out_words; i++) out[i] = 0xDEADBEEFu;
    memset(ref, 0, (size_t)out_words * sizeof(uint32_t));

    switch (c->id) {
    case CASE_VECADD: {
        uint32_t *a = (uint32_t *)(mem + L->buf_off[0]);
        uint32_t *b = (uint32_t *)(mem + L->buf_off[1]);
        for (uint32_t i = 0; i < 4096u; i++) {
            a[i] = (i * 13u) ^ 0xA5A50000u;
            b[i] = (i * 29u) + 7u;
            out[i] = 0xDEADBEEFu;
            ref[i] = a[i] + b[i];
        }
        break;
    }
    case CASE_REDUCE_64:
    case CASE_REDUCE_48: {
        uint32_t *src = (uint32_t *)(mem + L->buf_off[0]);
        for (uint32_t i = 0; i < 4096u; i++) src[i] = (i * 37u + 11u) ^ 0x5A5A5A5Au;
        for (uint32_t g = 0; g < 64u; g++) {
            uint32_t sum = 0;
            /* tid 0 is lane 0 of wave 0; simd_sum over that wave covers tids 0..31, whose global ids are
             * g * tg_x + tid. The second wave never writes dst because only tid == 0 does. */
            for (uint32_t t = 0; t < 32u; t++) sum += src[g * c->tg[0] + t];
            ref[g] = sum;
        }
        break;
    }
    case CASE_SWITCH_SELECT: {
        uint32_t *in = (uint32_t *)(mem + L->buf_off[0]);
        for (uint32_t i = 0; i < 4096u; i++) {
            const uint32_t sel = i % 7u;
            in[i] = sel;
            /* Each case adds the selector: case0 = sel+1, case1 = sel+2, case2 = sel+3, default = sel+100. */
            ref[i] = sel == 0u ? sel + 1u : sel == 1u ? sel + 2u : sel == 2u ? sel + 3u : sel + 100u;
        }
        break;
    }
    case CASE_SHUFFLEVECTOR: {
        float *a = (float *)(mem + L->buf_off[0]);
        uint32_t *b = (uint32_t *)(mem + L->buf_off[1]);
        for (uint32_t i = 0; i < 256u; i++) {
            a[i * 3u + 0u] = (float)(i % 7u + 1u);
            a[i * 3u + 1u] = (float)(i % 3u);
            a[i * 3u + 2u] = (float)(i % 5u + 2u);
            b[i * 2u + 0u] = i * 5u + 7u;
            b[i * 2u + 1u] = i * 3u + 1u;
            const float f = 2.0f * (a[i * 3u + 0u] + a[i * 3u + 2u]);
            const uint32_t fi = (uint32_t)f;
            const uint32_t s = b[i * 2u + 0u] + b[i * 2u + 1u];
            ref[i] = s + fi;
        }
        break;
    }
    case CASE_AIR_MATH: {
        uint32_t *in = (uint32_t *)(mem + L->buf_off[0]);
        /* The lowered NIR is, per lane: raw = in[gid]; f_from_s = float((int8)raw); f_from_u =
         * float((uint16)raw); i_from_f = int(f_from_s); mn = min_u(i_from_f, raw); mx = max_s(mn, raw);
         * fl = fmin(f_from_s, f_from_u); fh = fmax(fl, f_from_u); cl = clamp(fh, 0, 1); ab = |cl|;
         * fm = ab*ab+ab; sq = sqrt(fm); rs = rsqrt(sq); fq = max(rs, sq); h = f16(fq);
         * dp = f16(h*h + h*h) + f16(2.0*h*h) summed lane by lane in half; vsum = 2.0 * float(h);
         * total = (is_uniform ? float(dp) : fq) + vsum; res = bits(total) + mx.
         *
         * Wave 0 (tids 0..31): raw = 0x00010002. f_from_s = 2, f_from_u = 2, fh = 2, cl = 1, fm = 2,
         * sq = sqrt(2) = 1.41421356, rs = 2^-0.25 = 0.84089642, fq = max(rs, sq) = sqrt(2),
         * h = f16(1.41421356) = 1.4140625. The dot is 4*h*h: 4*1.99957... = 7.998... rounds in half to 8.0
         * (the NIR computes 2h^2 + 2h^2 with each product rounded to half), so dp = 8.0, vsum = 2.828125,
         * total = 10.828125 = 0x412D4000, mx = 0x10002, res = 0x412E4002.
         * Wave 1 (tids 32..63): raw = 0x00010000, so every value up to sq is 0, rs = +inf, fq = inf, h = inf,
         * dp = inf, total = inf (0x7F800000), mx = 0x10000, res = 0x7F810000. */
        for (uint32_t i = 0; i < 64u; i++) {
            in[i] = i < 32u ? 0x00010002u : 0x00010000u;
            ref[i] = i < 32u ? 0x412E4002u : 0x7F810000u;
        }
        break;
    }
    case CASE_THREADGROUP: {
        uint32_t *in = (uint32_t *)(mem + L->buf_off[0]);
        for (uint32_t i = 0; i < 64u; i++) {
            in[i] = (i * 17u + 3u) ^ 0xC0FFEE00u;
            ref[i] = in[i];
        }
        break;
    }
    case CASE_PARSER_SHAPES: {
        uint32_t *aw = (uint32_t *)(mem + L->buf_off[0]);
        uint32_t *bw = (uint32_t *)(mem + L->buf_off[1]);
        /* %struct.item = { i32, <8 x float> }: vector at +16, item size 48, align 16.
         * %struct.header = { i32, [2 x %struct.item] }: array at +16; header element 0 field 1 is therefore
         * at +32, and its lanes 3 and 7 at +44 and +60. %struct.with_array = { i32, [8 x i32] } puts its
         * array at +4, so index 5 is at +24. The values are multiples of 128 so every fadd below is exact
         * in float32; word 6 (offset 24) doubles as the integer 1147142144 loaded by the array field. */
        for (uint32_t i = 0; i < 256u; i++) {
            aw[i] = f32_bits(128.0f * (float)((i % 32u) + 1u));
            bw[i] = f32_bits(128.0f * (float)((i % 16u) + 1u));
        }
        const float w0 = bits_f32(aw[11]);   /* offset 44 */
        const float w1 = bits_f32(aw[15]);   /* offset 60 */
        const float ws = w0 + w1;
        const float ai = (float)(int32_t)aw[6];   /* offset 24: 0x44600000 == 1147142144 */
        for (uint32_t tid = 0; tid < 256u; tid++) {
            const float sv = bits_f32(tid < 32u ? aw[tid] : bw[tid]);
            const float prod = sv * 1.0f;   /* fpext half 0xH3C00 == 1.0f */
            const float total = ws + prod;
            const float total2 = total + ai;
            ref[tid] = f32_bits(total2);
        }
        break;
    }
    case CASE_PTR_PHI_COND1:
    case CASE_PTR_PHI_COND0: {
        /* Every thread stores 11 through the merged scratch pointer and writes it back to out[0]. The rest of
         * the buffer must stay poisoned: an overrun is a failure, not ignored. */
        for (uint32_t i = 1; i < out_words; i++) ref[i] = 0xDEADBEEFu;
        ref[0] = 11u;
        break;
    }
    case CASE_HELPER_INLINE: {
        /* Grid 4 x tg 64 = 256 threads, count = 200. For tid < count:
         *   v = tid > 50 ? 50 : tid + 7
         *   n = v * 3 + 5      (all values are <= 155)
         *   c = n > 1000 ? 1000 : n + 7
         *   out[tid] = c
         * Unwritten slots keep the poison pattern. */
        for (uint32_t i = 0; i < out_words; i++) ref[i] = 0xDEADBEEFu;
        for (uint32_t tid = 0; tid < 200u; tid++) {
            const uint32_t v = tid > 50u ? 50u : tid + 7u;
            const uint32_t n = v * 3u + 5u;
            const uint32_t c = n > 1000u ? 1000u : n + 7u;
            ref[tid] = c;
        }
        break;
    }
    case CASE_WIDE_ARG: {
        /* 9 buffers (8 inputs + out) and 4 scalars, all reached through the argument-table BO. */
        for (unsigned b = 0; b < 8u; b++) {
            uint32_t *in = (uint32_t *)(mem + L->buf_off[b]);
            for (uint32_t i = 0; i < 64u; i++)
                in[i] = i * (b + 3u) + b * 7u + 1u;
        }
        for (uint32_t i = 0; i < 64u; i++) {
            uint32_t sum = c->scalar[0] + c->scalar[1] + c->scalar[2] + c->scalar[3];
            for (unsigned b = 0; b < 8u; b++)
                sum += i * (b + 3u) + b * 7u + 1u;
            ref[i] = sum;
        }
        break;
    }
    default:
        break;
    }
}

/* ---- compile and encode -------------------------------------------------------------------------------------- */

typedef struct {
    uint32_t *code;
    size_t code_bytes;
    air_nir_stats stats;
    air_nir_arg_slot arg_slots[64];
    unsigned n_arg_slots;
} compiled_case;

static char *read_text_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)n + 1u);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    buf[n] = 0;
    fclose(f);
    return buf;
}

static int compile_case(const case_desc *c, const char *fixtures_dir, compiled_case *out,
                        char *err, size_t err_len)
{
    memset(out, 0, sizeof *out);
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", fixtures_dir, c->fixture);
    char *ll = read_text_file(path);
    if (!ll) {
        snprintf(err, err_len, "cannot read %s", path);
        return 0;
    }

    air_nir_opts opts;
    memset(&opts, 0, sizeof opts);
    opts.stage = 1;
    opts.wave_size = 32;
    opts.tg[0] = c->tg[0];
    opts.tg[1] = c->tg[1];
    opts.tg[2] = c->tg[2];

    air_nir_shader *sh = NULL;
    int rc = air_nir_compile_text(ll, &opts, &sh, err, err_len);
    free(ll);
    if (rc != AIR_NIR_OK) return 0;

    /* Export the Phase 4B overflow argument-table layout while the shader handle is alive. */
    out->n_arg_slots = air_nir_arg_buffer_slots(sh, out->arg_slots,
                                                (unsigned)(sizeof out->arg_slots / sizeof out->arg_slots[0]));

    /* G1: nir_validate_shader on the built NIR and after every lowering step. */
    rc = air_nir_validate(sh, err, err_len);
    if (rc != AIR_NIR_OK) { air_nir_free(sh); return 0; }

    /* G2: the lowering chain plus ACO, zero diagnostics, s_endpgm last. */
    void *isa = NULL;
    size_t isa_len = 0;
    rc = air_nir_to_isa(sh, &isa, &isa_len, &out->stats, err, err_len);
    air_nir_free(sh);
    if (rc != AIR_NIR_OK) return 0;

    out->code = (uint32_t *)isa;
    out->code_bytes = isa_len;
    const air_nir_stats *s = &out->stats;

    if (isa_len == 0 || (isa_len % 4u) != 0 || out->code[isa_len / 4u - 1u] != kIsaMagicEnd) {
        snprintf(err, err_len, "ISA does not end in s_endpgm");
        free(out->code); out->code = NULL;
        return 0;
    }
    if (s->wave_size != 32) {
        snprintf(err, err_len, "ACO compiled wave_size=%u, expected 32", s->wave_size);
        free(out->code); out->code = NULL;
        return 0;
    }
    if (s->instructions != (uint32_t)(isa_len / 4u)) {
        snprintf(err, err_len, "stats.instructions=%u disagrees with ISA length %u", s->instructions,
                 (unsigned)(isa_len / 4u));
        free(out->code); out->code = NULL;
        return 0;
    }
    if (s->user_sgpr != c->user_sgpr) {
        snprintf(err, err_len, "user_sgpr=%u, expected %u", s->user_sgpr, c->user_sgpr);
        free(out->code); out->code = NULL;
        return 0;
    }
    if (((s->rsrc2 & NVMTL_RSRC2_USER_SGPR_MASK) >> NVMTL_RSRC2_USER_SGPR_SHIFT) != c->user_sgpr) {
        snprintf(err, err_len, "RSRC2.USER_SGPR disagrees with the metadata layout");
        free(out->code); out->code = NULL;
        return 0;
    }
    if (s->lds_bytes != c->lds_bytes) {
        snprintf(err, err_len, "lds_bytes=%u, expected %u", s->lds_bytes, c->lds_bytes);
        free(out->code); out->code = NULL;
        return 0;
    }
    /* RSRC2.LDS_SIZE: aligned to the 1024-byte GFX10.3+ allocation granule, encoded in 512-byte units
     * (ac_shader_encode_lds_size, ac_shader_util.h). */
    const uint32_t expected_lds_field = c->lds_bytes ? ((c->lds_bytes + 1023u) & ~1023u) / 512u : 0u;
    const uint32_t lds_field = (s->rsrc2 & NVMTL_RSRC2_LDS_SIZE_MASK) >> NVMTL_RSRC2_LDS_SIZE_SHIFT;
    if (lds_field != expected_lds_field) {
        snprintf(err, err_len, "RSRC2.LDS_SIZE=%u, expected %u for lds_bytes=%u", lds_field, expected_lds_field,
                 c->lds_bytes);
        free(out->code); out->code = NULL;
        return 0;
    }
    const int rsrc_scratch = (s->rsrc2 & NVMTL_RSRC2_SCRATCH_EN) != 0;
    if (s->scratch_bytes_per_wave != c->scratch_bytes_per_wave) {
        snprintf(err, err_len, "scratch_bytes_per_wave=%u, expected %u", s->scratch_bytes_per_wave,
                 c->scratch_bytes_per_wave);
        free(out->code); out->code = NULL;
        return 0;
    }
    if (rsrc_scratch != (c->scratch_bytes_per_wave != 0)) {
        snprintf(err, err_len, "RSRC2.SCRATCH_EN=%d disagrees with scratch_bytes_per_wave=%u", rsrc_scratch,
                 s->scratch_bytes_per_wave);
        free(out->code); out->code = NULL;
        return 0;
    }
    if (s->uses_arg_buffer != c->expect_arg_buffer) {
        snprintf(err, err_len, "uses_arg_buffer=%u, expected %u", s->uses_arg_buffer, c->expect_arg_buffer);
        free(out->code); out->code = NULL;
        return 0;
    }
    if (s->arg_buffer_bytes != c->expect_arg_buffer_bytes) {
        snprintf(err, err_len, "arg_buffer_bytes=%u, expected %u", s->arg_buffer_bytes,
                 c->expect_arg_buffer_bytes);
        free(out->code); out->code = NULL;
        return 0;
    }
    if (s->uses_arg_buffer && out->n_arg_slots == 0) {
        snprintf(err, err_len, "argument-table ABI selected but no argument slots were exported");
        free(out->code); out->code = NULL;
        return 0;
    }
    return 1;
}

static int build_dispatch(const case_desc *c, const compiled_case *cc, const probe_layout *L,
                          uint8_t *arg_table_cpu, uint64_t arg_table_va,
                          nvmtl_pm4_stage1c_dispatch *d, uint32_t *ib, uint32_t *ib_dwords,
                          char *err, size_t err_len)
{
    memset(d, 0, sizeof *d);
    d->isa = cc->code;
    d->isa_dwords = (uint32_t)(cc->code_bytes / 4u);
    d->isa_gpu_va = L->base_va + L->isa_off;
    d->rsrc1 = cc->stats.rsrc1;
    d->rsrc2 = cc->stats.rsrc2;
    d->rsrc3 = cc->stats.rsrc3;
    d->resource_limits = 0u;
    d->wave_size = 32u;
    d->tg_size[0] = c->tg[0]; d->tg_size[1] = c->tg[1]; d->tg_size[2] = c->tg[2];
    d->grid[0] = c->grid[0]; d->grid[1] = c->grid[1]; d->grid[2] = c->grid[2];
    d->nn_shader = 0;

    uint32_t n = 0;
    if (cc->stats.uses_arg_buffer) {
        /* Phase 4B indirect argument-table ABI: USER_DATA[0:1] is the 64-bit table GPUVA and the table carries
         * each buffer BDA and scalar at the offsets exported by air_nir_arg_buffer_slots(). */
        const uint32_t table_bytes = cc->stats.arg_buffer_bytes;
        if (table_bytes == 0 || table_bytes > AIR_NIR_ARG_BUFFER_TABLE_MAX || !arg_table_cpu) {
            snprintf(err, err_len, "argument table BO is missing or larger than %u bytes",
                     AIR_NIR_ARG_BUFFER_TABLE_MAX);
            return 0;
        }
        memset(arg_table_cpu, 0, table_bytes);
        for (unsigned i = 0; i < cc->n_arg_slots; i++) {
            const air_nir_arg_slot *slot = &cc->arg_slots[i];
            if (slot->offset + slot->size > table_bytes) {
                snprintf(err, err_len, "arg-table slot %u [%u..%u) is past the %u-byte table", i,
                         slot->offset, slot->offset + slot->size, table_bytes);
                return 0;
            }
            if (slot->kind == AIR_NIR_ARG_SLOT_BUFFER) {
                if (slot->index >= c->n_buffers || slot->size != 8u) {
                    snprintf(err, err_len, "arg-table buffer slot %u is out of range", slot->index);
                    return 0;
                }
                const uint64_t bva = L->base_va + L->buf_off[slot->index];
                memcpy(arg_table_cpu + slot->offset, &bva, sizeof bva);
            } else if (slot->kind == AIR_NIR_ARG_SLOT_SCALAR) {
                if (slot->index >= c->n_scalars || slot->size != 4u) {
                    snprintf(err, err_len, "arg-table scalar slot %u is out of range", slot->index);
                    return 0;
                }
                const uint32_t sv = c->scalar[slot->index];
                memcpy(arg_table_cpu + slot->offset, &sv, sizeof sv);
            } else {
                snprintf(err, err_len, "arg-table slot %u has unknown kind %u", i, slot->kind);
                return 0;
            }
        }
        d->user_data[0] = (uint32_t)(arg_table_va & 0xFFFFFFFFu);
        d->user_data[1] = (uint32_t)(arg_table_va >> 32);
        n = 2;
    } else {
        for (unsigned b = 0; b < c->n_buffers; b++) {
            const uint64_t va = L->base_va + L->buf_off[b];
            d->user_data[n++] = (uint32_t)(va & 0xFFFFFFFFu);
            d->user_data[n++] = (uint32_t)(va >> 32);
        }
        for (unsigned s = 0; s < c->n_scalars; s++) d->user_data[n++] = c->scalar[s];
    }
    d->n_user_data = n;
    if (n != cc->stats.user_sgpr || n > NVMTL_PM4_MAX_USER_DATA) {
        snprintf(err, err_len, "USER_DATA count %u disagrees with user_sgpr %u", n, cc->stats.user_sgpr);
        return 0;
    }

    if (cc->stats.scratch_bytes_per_wave > 0) {
        d->scratch_bytes_per_wave = cc->stats.scratch_bytes_per_wave;
        d->scratch_va = L->base_va + L->scratch_off;
        d->scratch_size = L->scratch_size;
    }

    nvmtl_pm4_cmd cmd;
    if (nvmtl_pm4_begin(&cmd, ib, PROBE_IB_DWORDS) != NVMTL_PM4_OK) {
        snprintf(err, err_len, "command buffer begin failed");
        return 0;
    }
    const nvmtl_pm4_status st = nvmtl_pm4_emit_compute_dispatch_bda(&cmd, d);
    if (st != NVMTL_PM4_OK) {
        snprintf(err, err_len, "PM4 encode refused: %s", nvmtl_pm4_status_name(st));
        return 0;
    }
    *ib_dwords = cmd.count_dwords;

    size_t bad_at = 0;
    const nvmtl_pm4_status gate = nvmtl_pm4_validate_ib(ib, cmd.count_dwords, &bad_at);
    if (gate != NVMTL_PM4_OK) {
        snprintf(err, err_len, "CP packet-walk gate refused at dword %zu: %s", bad_at,
                 nvmtl_pm4_status_name(gate));
        return 0;
    }
    for (uint32_t i = 0; i < nvmtl_pm4_stage1c_preamble_dwords; i++) {
        if (ib[i] != nvmtl_pm4_stage1c_preamble[i]) {
            snprintf(err, err_len, "preamble dword %u is 0x%08X, proven 0x%08X", i, ib[i],
                     nvmtl_pm4_stage1c_preamble[i]);
            return 0;
        }
    }
    if (cmd.count_dwords < 2u || ib[cmd.count_dwords - 1u] != 0xffff1000u ||
        ib[cmd.count_dwords - 2u] != 0xffff1000u) {
        snprintf(err, err_len, "IB does not end in the proven 0xffff1000 terminator");
        return 0;
    }
    if (ib[cmd.count_dwords - 3u] != (NVMTL_INIT_COMPUTE_SHADER_EN | NVMTL_INIT_CS_W32_EN)) {
        snprintf(err, err_len, "dispatch initiator 0x%08X does not carry CS_W32_EN", ib[cmd.count_dwords - 3u]);
        return 0;
    }
    return 1;
}

/* ---- dry run ------------------------------------------------------------------------------------------------- */

static int run_dry(const char *fixtures_dir, const char *only)
{
    int ran = 0;
    for (unsigned ci = 0; ci < CASE_COUNT; ci++) {
        const case_desc *c = &kCases[ci];
        if (only && !strstr(only, c->name)) continue;

        compiled_case cc;
        char err[512] = "";
        if (!compile_case(c, fixtures_dir, &cc, err, sizeof err)) {
            fprintf(stderr, "DRY %-26s FAIL compile: %s\n", c->name, err);
            free(cc.code);
            return 6;
        }

        probe_layout L;
        if (!make_layout(c, cc.code_bytes, cc.stats.scratch_bytes_per_wave, 0x0000000100000000ull, &L)) {
            fprintf(stderr, "DRY %-26s FAIL layout\n", c->name);
            free(cc.code);
            return 6;
        }
        uint8_t *mem = (uint8_t *)calloc(1, (size_t)L.total_size);
        uint32_t *ref = (uint32_t *)calloc(1, (size_t)case_out_words(c->id) * sizeof(uint32_t));
        if (!mem || !ref) {
            fprintf(stderr, "DRY %-26s FAIL out of memory\n", c->name);
            free(mem); free(ref); free(cc.code);
            return 5;
        }
        fill_case(c, mem, &L, ref);

        nvmtl_pm4_stage1c_dispatch d;
        uint32_t ib[PROBE_IB_DWORDS];
        uint32_t ib_dwords = 0;
        uint8_t arg_table[AIR_NIR_ARG_BUFFER_TABLE_MAX];
        const uint64_t arg_table_va = cc.stats.uses_arg_buffer ? (L.base_va + 0x20000ull) : 0ull;
        if (!build_dispatch(c, &cc, &L, arg_table, arg_table_va, &d, ib, &ib_dwords, err, sizeof err)) {
            fprintf(stderr, "DRY %-26s FAIL encode: %s\n", c->name, err);
            free(mem); free(ref); free(cc.code);
            return 6;
        }

        printf("DRY %-26s PASS insn=%u vgprs=%u sgprs=%u lds=%u user_sgpr=%u scratch=%u "
               "rsrc=%08X/%08X/%08X wave_size=%u ib=%u dwords%s%s\n",
               c->name, cc.stats.instructions, cc.stats.vgprs, cc.stats.sgprs, cc.stats.lds_bytes,
               cc.stats.user_sgpr, cc.stats.scratch_bytes_per_wave, cc.stats.rsrc1, cc.stats.rsrc2,
               cc.stats.rsrc3, cc.stats.wave_size, ib_dwords,
               cc.stats.scratch_bytes_per_wave ? " (scratch base+TMPRING_SIZE encoded and gated)" : "",
               cc.stats.uses_arg_buffer ? " (arg-table ABI: table BO laid out and gated)" : "");
        free(mem);
        free(ref);
        free(cc.code);
        ran++;
    }
    if (ran == 0) {
        fprintf(stderr, "dry-run: --only matched no case\n");
        return 2;
    }
    printf("RESULT: PASS - offline dry run of %d case(s): compile + G1 + G2 + PM4 encode + CP walk, "
           "no device opened\n", ran);
    return 0;
}

/* ---- live run ------------------------------------------------------------------------------------------------ */

static int compare_output(const uint32_t *got, const uint32_t *want, uint32_t words,
                          uint32_t *first_bad, uint32_t *first_got, uint32_t *first_want)
{
    uint32_t bad = 0;
    for (uint32_t i = 0; i < words; i++) {
        if (got[i] != want[i]) {
            if (!bad) { *first_bad = i; *first_got = got[i]; *first_want = want[i]; }
            bad++;
        }
    }
    return (int)bad;
}

static int run_live(const char *fixtures_dir, const char *only)
{
    if (geteuid() != 501) {
        fprintf(stderr, "live: refusing to run as euid=%u; the unprivileged user client is expected at euid 501\n",
                (unsigned)geteuid());
        return 4;
    }

    const probe_snapshot before = take_snapshot();
    if (!before.ok) {
        fprintf(stderr, "live: cannot read the preflight health snapshot\n");
        return 9;
    }
    print_snapshot("preflight", &before);
    if (!snapshot_faults_zero(&before)) {
        fprintf(stderr, "live: refusing to start: a fault counter is non-zero\n");
        return 9;
    }
    if (!snapshot_gates_online(&before)) {
        fprintf(stderr, "live: refusing to start: the display zero-copy gates are not 1/1/1/1/1\n");
        return 9;
    }

    nvmtl_phxn_c *tc = NULL;
    char perr[160] = "";
    if (!nvmtl_phxn_c_open(&tc, perr, sizeof perr)) {
        fprintf(stderr, "live: cannot open PhxBringup: %s\n", perr[0] ? perr : "unknown");
        return 3;
    }
    nvmtl_phxn_c_info info;
    memset(&info, 0, sizeof info);
    if (!nvmtl_phxn_c_query_info(tc, &info)) {
        fprintf(stderr, "live: QUERYINFO failed\n");
        nvmtl_phxn_c_close(tc);
        return 3;
    }
    if (info.kext_build != 36u) {
        fprintf(stderr, "live: kext build is %u, expected 36 -- refusing to submit\n", info.kext_build);
        nvmtl_phxn_c_close(tc);
        return 4;
    }
    uint32_t ctx = 0;
    if (!nvmtl_phxn_c_ctx_id(tc, &ctx)) {
        fprintf(stderr, "live: no context id\n");
        nvmtl_phxn_c_close(tc);
        return 3;
    }
    printf("live: PhxBringup opened, kext_build=%u vmid=%u ctx=%u windows low 0x%llx..0x%llx high 0x%llx..0x%llx\n",
           info.kext_build, info.vmid, ctx,
           (unsigned long long)info.va_low_first, (unsigned long long)info.va_low_last,
           (unsigned long long)info.va_high_first, (unsigned long long)info.va_high_last);

    int ran = 0;
    for (unsigned ci = 0; ci < CASE_COUNT; ci++) {
        const case_desc *c = &kCases[ci];
        if (only && !strstr(only, c->name)) continue;

        compiled_case cc;
        char err[512] = "";
        if (!compile_case(c, fixtures_dir, &cc, err, sizeof err)) {
            fprintf(stderr, "LIVE %-26s FAIL compile: %s\n", c->name, err);
            free(cc.code);
            nvmtl_phxn_c_close(tc);
            return 6;
        }

        probe_layout L;
        if (!make_layout(c, cc.code_bytes, cc.stats.scratch_bytes_per_wave, 0ull, &L)) {
            fprintf(stderr, "LIVE %-26s FAIL layout\n", c->name);
            free(cc.code);
            nvmtl_phxn_c_close(tc);
            return 6;
        }

        uint32_t handle = 0;
        uint32_t table_handle = 0;
        uint64_t va = 0, sz = 0;
        uint64_t table_va = 0;
        uint8_t *table_cpu = NULL;

        if (!nvmtl_phxn_c_bo_alloc(tc, L.total_size, 4096u, 0, 0, &handle, &va, &sz)) {
            fprintf(stderr, "LIVE %-26s FAIL BO allocation (%llu bytes)\n", c->name,
                    (unsigned long long)L.total_size);
            free(cc.code);
            nvmtl_phxn_c_close(tc);
            return 5;
        }
        uint8_t *cpu = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(tc, handle);
        if (!cpu) {
            fprintf(stderr, "LIVE %-26s FAIL BO has no CPU mapping\n", c->name);
            (void)nvmtl_phxn_c_bo_free(tc, handle);
            free(cc.code);
            nvmtl_phxn_c_close(tc);
            return 5;
        }
        memset(cpu, 0, (size_t)L.total_size);
        L.base_va = va;

        /* Phase 4B: the overflow argument table lives in its own VMID B BO. */
        if (cc.stats.uses_arg_buffer) {
            const uint64_t table_size = cc.stats.arg_buffer_bytes < 4096u ? 4096u
                                                                          : (uint64_t)cc.stats.arg_buffer_bytes;
            uint64_t tsz = 0;
            if (!nvmtl_phxn_c_bo_alloc(tc, table_size, 4096u, 0, 0, &table_handle, &table_va, &tsz)) {
                fprintf(stderr, "LIVE %-26s FAIL argument-table BO allocation (%llu bytes)\n", c->name,
                        (unsigned long long)table_size);
                (void)nvmtl_phxn_c_bo_free(tc, handle);
                free(cc.code);
                nvmtl_phxn_c_close(tc);
                return 5;
            }
            table_cpu = (uint8_t *)nvmtl_phxn_c_bo_cpu_map(tc, table_handle);
            if (!table_cpu) {
                fprintf(stderr, "LIVE %-26s FAIL argument-table BO has no CPU mapping\n", c->name);
                (void)nvmtl_phxn_c_bo_free(tc, table_handle);
                (void)nvmtl_phxn_c_bo_free(tc, handle);
                free(cc.code);
                nvmtl_phxn_c_close(tc);
                return 5;
            }
            memset(table_cpu, 0, cc.stats.arg_buffer_bytes);
        }

        uint32_t *ref = (uint32_t *)calloc(1, (size_t)case_out_words(c->id) * sizeof(uint32_t));
        if (!ref) {
            if (table_handle) (void)nvmtl_phxn_c_bo_free(tc, table_handle);
            (void)nvmtl_phxn_c_bo_free(tc, handle);
            free(cc.code);
            nvmtl_phxn_c_close(tc);
            return 5;
        }
        fill_case(c, cpu, &L, ref);

        nvmtl_pm4_stage1c_dispatch d;
        uint32_t ib[PROBE_IB_DWORDS];
        uint32_t ib_dwords = 0;
        if (!build_dispatch(c, &cc, &L, table_cpu, table_va, &d, ib, &ib_dwords, err, sizeof err)) {
            fprintf(stderr, "LIVE %-26s FAIL encode: %s\n", c->name, err);
            free(ref);
            if (table_handle) (void)nvmtl_phxn_c_bo_free(tc, table_handle);
            (void)nvmtl_phxn_c_bo_free(tc, handle);
            free(cc.code);
            nvmtl_phxn_c_close(tc);
            return 6;
        }

        memcpy(cpu + L.isa_off, cc.code, cc.code_bytes);
        memcpy(cpu + L.ib_off, ib, (size_t)ib_dwords * sizeof(uint32_t));
        __sync_synchronize();

        uint64_t seq = 0;
        if (!nvmtl_phxn_c_submit(tc, ctx, va + L.ib_off, ib_dwords, NVMTL_PM4_IP_COMPUTE, &seq)) {
            fprintf(stderr, "LIVE %-26s FAIL submit\n", c->name);
            free(ref);
            if (table_handle) (void)nvmtl_phxn_c_bo_free(tc, table_handle);
            (void)nvmtl_phxn_c_bo_free(tc, handle);
            free(cc.code);
            nvmtl_phxn_c_close(tc);
            return 7;
        }
        int retired = 0;
        if (!nvmtl_phxn_c_wait_seq(tc, seq, PROBE_WAIT_NS, &retired) || !retired) {
            fprintf(stderr, "LIVE %-26s FAIL fence did not retire (seq=%llu)\n", c->name,
                    (unsigned long long)seq);
            free(ref);
            if (table_handle) (void)nvmtl_phxn_c_bo_free(tc, table_handle);
            (void)nvmtl_phxn_c_bo_free(tc, handle);
            free(cc.code);
            nvmtl_phxn_c_close(tc);
            return 7;
        }
        if (snapshot_drifted(&before, "after the submit")) {
            fprintf(stderr, "LIVE %-26s ABORT: health counter moved\n", c->name);
            free(ref);
            if (table_handle) (void)nvmtl_phxn_c_bo_free(tc, table_handle);
            (void)nvmtl_phxn_c_bo_free(tc, handle);
            free(cc.code);
            nvmtl_phxn_c_close(tc);
            return 9;
        }

        __sync_synchronize();
        const uint32_t *got = (const uint32_t *)(cpu + L.buf_off[case_out_buffer(c->id)]);
        const uint32_t words = case_out_words(c->id);
        uint32_t first_bad = 0, first_got = 0, first_want = 0;
        const int bad = compare_output(got, ref, words, &first_bad, &first_got, &first_want);
        const uint64_t out_va = va + L.buf_off[case_out_buffer(c->id)];

        printf("LIVE %-26s %s insn=%u vgprs=%u sgprs=%u lds=%u user_sgpr=%u scratch=%u "
               "rsrc=%08X/%08X/%08X ib=%u dwords out=0x%llx %u/%u bit-exact seq=%llu",
               c->name, bad ? "FAIL" : "PASS", cc.stats.instructions, cc.stats.vgprs, cc.stats.sgprs,
               cc.stats.lds_bytes, cc.stats.user_sgpr, cc.stats.scratch_bytes_per_wave, cc.stats.rsrc1,
               cc.stats.rsrc2, cc.stats.rsrc3, ib_dwords, (unsigned long long)out_va, words - (uint32_t)bad,
               words, (unsigned long long)seq);
        if (cc.stats.uses_arg_buffer)
            printf(" arg_buf=%u", cc.stats.arg_buffer_bytes);
        if (bad)
            printf(" (first bad index %u: got 0x%08X, want 0x%08X)", first_bad, first_got, first_want);
        printf("\n");

        const int freed = nvmtl_phxn_c_bo_free(tc, handle);
        int table_freed = 1;
        if (table_handle)
            table_freed = nvmtl_phxn_c_bo_free(tc, table_handle);
        free(ref);
        free(cc.code);
        if (bad) {
            fprintf(stderr, "LIVE %-26s FAIL readback mismatch\n", c->name);
            nvmtl_phxn_c_close(tc);
            return 8;
        }
        if (!freed || !table_freed) {
            fprintf(stderr, "LIVE %-26s FAIL BO free refused\n", c->name);
            nvmtl_phxn_c_close(tc);
            return 5;
        }
        ran++;
    }

    nvmtl_phxn_c_close(tc);
    if (ran == 0) {
        fprintf(stderr, "live: --only matched no case\n");
        return 2;
    }

    const probe_snapshot after = take_snapshot();
    if (!after.ok) {
        fprintf(stderr, "live: cannot read the post-run health snapshot\n");
        return 9;
    }
    print_snapshot("after    ", &after);
    if (!snapshot_faults_zero(&after)) {
        fprintf(stderr, "live: a fault counter is non-zero after the run\n");
        return 9;
    }
    if (after.ws != before.ws) {
        fprintf(stderr, "live: WindowServer PID changed %d -> %d\n", (int)before.ws, (int)after.ws);
        return 9;
    }
    if (!snapshot_gates_online(&after)) {
        fprintf(stderr, "live: the display zero-copy gates are not 1/1/1/1/1 after the run\n");
        return 9;
    }
    printf("RESULT: PASS - %d live case(s) bit-exact on the 780M, 0 faults, WindowServer PID %d unchanged, "
           "zero-copy gates online\n", ran, (int)after.ws);
    return 0;
}

/* ---- CLI ----------------------------------------------------------------------------------------------------- */

static void usage(void)
{
    fprintf(stderr,
            "usage: air_nir_live_probe (--dry-run | --live) [--fixtures-dir=DIR] [--only=SUBSTR]\n"
            "  --dry-run   compile all cases, run G1/G2, encode and CP-walk the IBs; opens no device\n"
            "  --live      submit on the 780M through PhxBringup at euid 501; requires explicit owner approval\n"
            "  --only=     run only cases whose name contains SUBSTR (e.g. vecadd, simdgroup_reduce@48x1x1)\n");
}

int main(int argc, char **argv)
{
    int dry = 0, live = 0;
    const char *fixtures_dir = "tests/fixtures/stage3_air";
    const char *only = NULL;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--dry-run") == 0) {
            dry = 1;
        } else if (strcmp(a, "--live") == 0) {
            live = 1;
        } else if (strncmp(a, "--fixtures-dir=", 15) == 0) {
            fixtures_dir = a + 15;
        } else if (strncmp(a, "--only=", 7) == 0) {
            only = a + 7;
        } else {
            usage();
            return 2;
        }
    }
    if (dry == live) {
        usage();
        return 2;
    }
    return dry ? run_dry(fixtures_dir, only) : run_live(fixtures_dir, only);
}
