/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * native_render_g0_probe.c - Standalone GFX11 IP_GFX Offscreen PM4 Render Probe (Item 116).
 *
 * Default mode (--dry-run or no flags):
 *   - ZERO IOKit calls, ZERO PhxBringup opens, ZERO GPU submissions, ZERO WindowServer touches.
 *   - Constructs a complete 256x256 BGRA8_UNORM SW_LINEAR fullscreen-triangle solid-color
 *     GFX11 IP_GFX render IB using the checked-in Wave32 ACO NGG-VS + PS blobs, validates it
 *     via nvmtl_pm4_gfx11_render_validate_ib(), prints a structured packet & register dump,
 *     and exits 0.
 *
 * --live scaffold:
 *   - Intentionally gated behind BOTH `--live` AND `--i-understand-live-gpu` and currently
 *     refuses execution in G0A (offline prototype) with an explicit message outlining the
 *     exact PhxNativeABI IP_GFX submission sequence for future authorized Stage G0B hardware
 *     bring-up. Never touches IOKit or hardware in offline runs.
 */
#include "nvmtl_pm4_gfx11_render.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *pkt3_op_name(uint32_t op)
{
    switch (op) {
    case NVMTL_GFX11_PKT3_NOP:                    return "NOP";
    case NVMTL_GFX11_PKT3_CONTEXT_CONTROL:        return "CONTEXT_CONTROL";
    case NVMTL_GFX11_PKT3_DRAW_INDEX_AUTO:        return "DRAW_INDEX_AUTO";
    case NVMTL_GFX11_PKT3_NUM_INSTANCES:          return "NUM_INSTANCES";
    case NVMTL_GFX11_PKT3_EVENT_WRITE:            return "EVENT_WRITE";
    case NVMTL_GFX11_PKT3_RELEASE_MEM:            return "RELEASE_MEM";
    case NVMTL_GFX11_PKT3_ACQUIRE_MEM:            return "ACQUIRE_MEM";
    case NVMTL_GFX11_PKT3_SET_CONTEXT_REG:        return "SET_CONTEXT_REG";
    case NVMTL_GFX11_PKT3_SET_SH_REG:             return "SET_SH_REG";
    case NVMTL_GFX11_PKT3_SET_UCONFIG_REG:        return "SET_UCONFIG_REG";
    case NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX:  return "SET_UCONFIG_REG_INDEX";
    default:                                      return "UNKNOWN";
    }
}

static void dump_ib(const uint32_t *ib, size_t ndw, int verbose)
{
    size_t pos = 0u;
    uint32_t pkt_idx = 0u;

    while (pos < ndw) {
        const uint32_t hdr = ib[pos];
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count = (hdr >> 16) & 0x3FFFu;
        const uint32_t payload = (op == NVMTL_GFX11_PKT3_NOP && count == 0x3FFFu) ? 0u : (count + 1u);

        if (verbose) {
            printf("  [%03u] dw=%03zu %-22s hdr=0x%08X payload=%u",
                   pkt_idx, pos, pkt3_op_name(op), hdr, payload);
            if ((op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG ||
                 op == NVMTL_GFX11_PKT3_SET_SH_REG ||
                 op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG ||
                 op == NVMTL_GFX11_PKT3_SET_UCONFIG_REG_INDEX) && payload >= 2u) {
                const uint32_t raw_idx = ib[pos + 1u];
                const uint32_t reg_off = raw_idx & 0xFFFFu;
                const uint32_t base = (op == NVMTL_GFX11_PKT3_SET_CONTEXT_REG) ? NVMTL_GFX11_CONTEXT_REG_BASE
                                    : (op == NVMTL_GFX11_PKT3_SET_SH_REG)      ? NVMTL_GFX11_SH_REG_BASE
                                                                               : NVMTL_GFX11_UCONFIG_REG_BASE;
                const uint32_t reg_addr = base + (reg_off << 2);
                const uint32_t idx_sel = raw_idx >> 28;
                printf(" reg=0x%06X", reg_addr);
                if (idx_sel) printf("(idx=%u)", idx_sel);
                printf(" vals=[");
                for (uint32_t i = 0; i < payload - 1u; i++) {
                    printf("%s0x%08X", i ? "," : "", ib[pos + 2u + i]);
                }
                printf("]");
            } else {
                for (uint32_t i = 0; i < payload; i++) {
                    printf(" w%u=0x%08X", i + 1u, ib[pos + 1u + i]);
                }
            }
            printf("\n");
        }

        pos += 1u + (size_t)payload;
        pkt_idx++;
    }
}

static void print_usage(const char *argv0)
{
    printf("Usage: %s [--dry-run] [--verbose] [--width N] [--height N] [--rgba8|--bgra8]\n"
           "          [--blend opaque|premul|srcalpha] [--color R,G,B,A]\n"
           "          [--live --i-understand-live-gpu]\n"
           "\n"
           "Default mode is strictly --dry-run (0 IOKit calls, 0 GPU submissions).\n",
           argv0);
}

int main(int argc, char **argv)
{
    int live_flag = 0;
    int live_ack = 0;
    int verbose = 0;
    uint32_t width = 256u;
    uint32_t height = 256u;
    nvmtl_gfx11_rt_format fmt = NVMTL_GFX11_RT_BGRA8_UNORM;
    nvmtl_gfx11_blend_mode blend = NVMTL_GFX11_BLEND_OPAQUE;
    float rgba[4] = { 0.25f, 0.50f, 0.75f, 1.00f };

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            live_flag = 0;
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            verbose = 1;
        } else if (strcmp(argv[i], "--rgba8") == 0) {
            fmt = NVMTL_GFX11_RT_RGBA8_UNORM;
        } else if (strcmp(argv[i], "--bgra8") == 0) {
            fmt = NVMTL_GFX11_RT_BGRA8_UNORM;
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--blend") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "opaque") == 0) blend = NVMTL_GFX11_BLEND_OPAQUE;
            else if (strcmp(m, "premul") == 0) blend = NVMTL_GFX11_BLEND_PREMUL_SRCOVER;
            else if (strcmp(m, "srcalpha") == 0) blend = NVMTL_GFX11_BLEND_SRC_ALPHA_OVER;
            else {
                fprintf(stderr, "native_render_g0_probe: unknown blend mode '%s'\n", m);
                return 2;
            }
        } else if (strcmp(argv[i], "--color") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%f,%f,%f,%f", &rgba[0], &rgba[1], &rgba[2], &rgba[3]) != 4) {
                fprintf(stderr, "native_render_g0_probe: --color expects R,G,B,A\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--live") == 0) {
            live_flag = 1;
        } else if (strcmp(argv[i], "--i-understand-live-gpu") == 0) {
            live_ack = 1;
        } else {
            fprintf(stderr, "native_render_g0_probe: unknown option '%s'\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (live_flag) {
        if (!live_ack) {
            fprintf(stderr,
                    "native_render_g0_probe: REFUSED --live without --i-understand-live-gpu.\n"
                    "Live IP_GFX submission is disabled in G0A offline prototype.\n");
            return 3;
        }
        /* Stage G0B live IP_GFX submission scaffold (explicitly not linked or executed in G0A):
         *   1. Open PhxBringup user client (PHXN_UC_TYPE = 'N48N', ABI 1.12, kKextBuild=36).
         *   2. Allocate VMID B BOs:
         *        - ISA BO (4 KiB, 256B aligned): upload ref_vs at +0x000, ref_ps at +0x100
         *        - Color Target BO (pitch * height, 256B aligned, SW_LINEAR)
         *        - Command IB BO (4 KiB, 256B aligned): copy validated PM4 dwords
         *   3. Snapshot fault/refusal sysctls + WindowServer PID before submit.
         *   4. Submit homogeneous IB array via selector 7 (PHXN_SEL_SUBMIT) with
         *      phxn_cs_ib.ip_type = PHX_AMDGPU_HW_IP_GFX (0), ring = 0, ip_instance = 0.
         *   5. Wait via selector 8 (PHXN_SEL_WAITSEQ) with bounded timeout.
         *   6. Verify zero fault/hang/reset drift, readback color target pixels, compare exact.
         */
        fprintf(stderr,
                "native_render_g0_probe: Stage G0A build is offline-only (0 IOKit calls).\n"
                "Authorized Stage G0B live IP_GFX submission requires owner hardware gate approval.\n");
        return 4;
    }

    /* Offline --dry-run synthetic VMID B addresses (all 256-byte aligned, canonical 48-bit). */
    const uint64_t synthetic_rt_va = 0x0000000100100000ull;
    const uint64_t synthetic_vs_va = 0x0000000100010000ull;
    const uint64_t synthetic_ps_va = 0x0000000100010100ull;
    const uint32_t row_bytes = width * 4u;
    const uint32_t pitch_bytes = (row_bytes + NVMTL_GFX11_RT_PITCH_ALIGN - 1u) & ~(NVMTL_GFX11_RT_PITCH_ALIGN - 1u);

    nvmtl_gfx11_rt_desc rt;
    rt.gpu_va = synthetic_rt_va;
    rt.width = width;
    rt.height = height;
    rt.pitch_bytes = pitch_bytes;
    rt.format = fmt;

    nvmtl_gfx11_render_draw_desc draw;
    nvmtl_gfx11_render_status st = nvmtl_gfx11_init_solid_fullscreen_draw(
        &draw, &rt, blend, synthetic_vs_va, synthetic_ps_va, rgba);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "native_render_g0_probe: init draw failed: %s\n",
                nvmtl_gfx11_render_status_name(st));
        return 1;
    }

    uint32_t ib_words[512];
    nvmtl_gfx11_ib ib;
    nvmtl_gfx11_ib_init(&ib, ib_words, sizeof(ib_words) / sizeof(ib_words[0]));

    st = nvmtl_gfx11_encode_render_ib(&ib, &draw);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "native_render_g0_probe: encode IB failed: %s\n",
                nvmtl_gfx11_render_status_name(st));
        return 1;
    }

    nvmtl_gfx11_validate_info vinfo;
    st = nvmtl_pm4_gfx11_render_validate_ib(ib.buf, ib.ndw, &vinfo);
    if (st != NVMTL_GFX11_RENDER_OK) {
        fprintf(stderr, "native_render_g0_probe: IB validation FAILED at dw=%u: %s\n",
                vinfo.first_bad_dw, vinfo.error_reason ? vinfo.error_reason : "unknown");
        return 1;
    }

    nvmtl_gfx11_ref_shader vs_ref, ps_ref;
    nvmtl_gfx11_get_ref_fullscreen_ngg_vs(&vs_ref);
    nvmtl_gfx11_get_ref_solid_ps(&ps_ref);

    printf("native_render_g0_probe: DRY-RUN PASS (0 IOKit calls, 0 GPU submissions)\n");
    printf("  target: %ux%u pitch=%uB format=%s blend=%d rt_va=0x%012llX\n",
           rt.width, rt.height, rt.pitch_bytes,
           rt.format == NVMTL_GFX11_RT_BGRA8_UNORM ? "BGRA8_UNORM" : "RGBA8_UNORM",
           (int)blend, (unsigned long long)rt.gpu_va);
    printf("  color:  RGBA=(%.3f, %.3f, %.3f, %.3f)\n", rgba[0], rgba[1], rgba[2], rgba[3]);
    printf("  ngg_vs: va=0x%012llX ndw=%u exec=%uB rsrc1=0x%08X rsrc2=0x%08X rsrc3=0x%08X rsrc4=0x%08X\n",
           (unsigned long long)draw.ngg_vs.gpu_va, vs_ref.ndw, vs_ref.exec_bytes,
           vs_ref.rsrc1, vs_ref.rsrc2, vs_ref.rsrc3, vs_ref.rsrc4);
    printf("  ps:     va=0x%012llX ndw=%u exec=%uB rsrc1=0x%08X rsrc2=0x%08X rsrc3=0x%08X rsrc4=0x%08X\n",
           (unsigned long long)draw.ps.gpu_va, ps_ref.ndw, ps_ref.exec_bytes,
           ps_ref.rsrc1, ps_ref.rsrc2, ps_ref.rsrc3, ps_ref.rsrc4);
    printf("  ib:     ndw=%zu (%zu bytes) packets=%u ctx_regs=%u sh_regs=%u ucfg_regs=%u draws=%u\n",
           ib.ndw, ib.ndw * 4u, vinfo.packet_count, vinfo.context_reg_writes,
           vinfo.sh_reg_writes, vinfo.uconfig_reg_writes, vinfo.draw_count);
    printf("  checks: context_ctrl=%d cb0=%d ngg_gs=%d ps=%d draw=%d cb_flush=%d\n",
           vinfo.saw_context_control, vinfo.saw_cb0, vinfo.saw_ngg_gs,
           vinfo.saw_ps, vinfo.saw_draw, vinfo.saw_cb_flush);

    if (verbose) {
        printf("  packet_dump:\n");
        dump_ib(ib.buf, ib.ndw, 1);
    }

    return 0;
}
