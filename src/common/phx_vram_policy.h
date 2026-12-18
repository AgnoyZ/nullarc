/* SPDX-License-Identifier: MIT OR GPL-2.0-only
 * phx_vram_policy.h — Automatic VRAM / UMA carveout memory layout planner.
 *
 * Pure C11, kernel+userspace portable, zero external dependencies.
 * Computes safe, strictly non-overlapping, overflow-checked regions for:
 *   - APU 512 MiB / 1 GiB / 2 GiB / 4 GiB+ BIOS UMA carveouts
 *   - Discrete RX 7000 dGPUs (8..24 GiB) with Resizable BAR vs 256 MiB small-BAR checks
 */
#ifndef PHX_VRAM_POLICY_H
#define PHX_VRAM_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "phx_hw_profiles.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PHX_VRAM_KIB (1024ull)
#define PHX_VRAM_MIB (1024ull * 1024ull)
#define PHX_VRAM_GIB (1024ull * 1024ull * 1024ull)

#define PHX_VRAM_ALIGN_4K (4ull * PHX_VRAM_KIB)
#define PHX_VRAM_ALIGN_2M (2ull * PHX_VRAM_MIB)

/* Legacy BAR0 CPU-visible window size (256 MiB). */
#define PHX_VRAM_LEGACY_BAR0_BYTES (256ull * PHX_VRAM_MIB)
/* Minimum accepted total VRAM carveout (256 MiB; fail-closed below). */
#define PHX_VRAM_MIN_BYTES         (256ull * PHX_VRAM_MIB)
/* Minimum accepted APU carveout with full v2 layout (512 MiB). */
#define PHX_VRAM_MIN_APU_BYTES     (256ull * PHX_VRAM_MIB)

/* Proven low-BAR0 region constants (shared with live v2 build 36). */
#define PHX_VRAM_CONSOLE_FB_BYTES  (0x00FA0000ull) /* ~15.625 MiB (2560x1600x4) */
#define PHX_VRAM_CURSOR_OFF        (0x00FC0000ull) /* 128 KiB double-buffered HW cursor */
#define PHX_VRAM_CURSOR_BYTES      (0x00020000ull) /* 128 KiB */
#define PHX_VRAM_FW_RING_OFF       (0x01100000ull) /* PSP ring/cmd/fence + SMU table */
#define PHX_VRAM_FW_RING_BYTES     (0x00200000ull) /* 2 MiB reserved */
#define PHX_VRAM_GART_BOOT_OFF     (0x02400000ull) /* GART PT + KIQ/MES/MEC/GFX queues */
#define PHX_VRAM_GART_BOOT_BYTES   (0x00200000ull) /* 2 MiB reserved (0x2400000..0x2600000) */
#define PHX_VRAM_FW_BUF_OFF        (0x04000000ull) /* 16 MiB firmware staging buffer */
#define PHX_VRAM_FW_BUF_BYTES      (0x01000000ull)
#define PHX_VRAM_SCALED_FB_OFF     (0x05000000ull) /* 48 MiB scaled HiDPI scanout window */
#define PHX_VRAM_SCALED_FB_BYTES   (0x03000000ull)
#define PHX_VRAM_POLICY_TMR_OFF    (0x08000000ull) /* 64 MiB PSP TMR */
#define PHX_VRAM_TMR_BYTES         (0x04000000ull)
#ifndef PHX_VRAM_TMR_OFF
#define PHX_VRAM_TMR_OFF           PHX_VRAM_POLICY_TMR_OFF
#endif
#define PHX_VRAM_VCN_WIN_OFF       (0x0C400000ull) /* 2 MiB VCN kernel windows */
#define PHX_VRAM_VCN_WIN_BYTES     (0x00200000ull)
#define PHX_VRAM_VCN_BAR0_OFF      (0x0C600000ull) /* Proven 58 MiB BAR0 VCN arena fallback */
#define PHX_VRAM_VCN_BAR0_BYTES    (58ull * PHX_VRAM_MIB)
#define PHX_VRAM_TOP_RESERVE_BYTES (64ull * PHX_VRAM_MIB) /* Top-of-VRAM PSP/IP discovery reserve */

typedef enum phx_vram_status {
    PHX_VRAM_OK = 0,
    PHX_VRAM_ERR_INVALID_ARG = 1,
    PHX_VRAM_ERR_OVERFLOW = 2,
    PHX_VRAM_ERR_VRAM_TOO_SMALL = 3,   /* < 256 MiB carveout / VRAM */
    PHX_VRAM_ERR_BAR0_TOO_SMALL = 4,   /* BAR0 < 256 MiB or not power of 2 */
    PHX_VRAM_ERR_SMALL_BAR_DGPU = 5,   /* dGPU without ReBAR (256 MiB small BAR) */
    PHX_VRAM_ERR_SYS_RAM_TOO_SMALL = 6,/* System RAM insufficient for requested APU carveout */
    PHX_VRAM_ERR_LAYOUT_FIT = 7,       /* Required non-overlapping regions do not fit */
} phx_vram_status_t;

typedef enum phx_vram_tier {
    PHX_VRAM_TIER_NONE = 0,
    PHX_VRAM_TIER_APU_MINIMAL = 1,     /* 256 MiB (tight/emergency, no high-UMA) */
    PHX_VRAM_TIER_APU_512M = 2,        /* 512 MiB..1023 MiB (tight budget) */
    PHX_VRAM_TIER_APU_1G = 3,          /* 1 GiB..2047 MiB */
    PHX_VRAM_TIER_APU_2G = 4,          /* 2 GiB..4095 MiB */
    PHX_VRAM_TIER_APU_4G_PLUS = 5,     /* >= 4 GiB */
    PHX_VRAM_TIER_DGPU_REBAR = 6,      /* Discrete GPU with full/large Resizable BAR */
    PHX_VRAM_TIER_DGPU_SMALL_BAR = 7,  /* Discrete GPU with 256 MiB legacy BAR (fail-closed) */
} phx_vram_tier_t;

typedef enum phx_vcn_arena_mode {
    PHX_VCN_ARENA_NONE = 0,
    PHX_VCN_ARENA_BAR0_58M = 1,        /* Fallback 58 MiB at 0x0C600000 inside BAR0 */
    PHX_VCN_ARENA_UMA_64M = 2,         /* 64 MiB high-UMA slice (or dynamic GPUVM preferred) */
    PHX_VCN_ARENA_UMA_128M = 3,        /* 128 MiB high-UMA slice */
    PHX_VCN_ARENA_DEDICATED_128M = 4,  /* 128 MiB dedicated dGPU VRAM arena */
} phx_vcn_arena_mode_t;

/* Warning / advisory flags in phx_vram_plan_t.warnings */
#define PHX_VRAM_WARN_TIGHT_BUDGET          (1u << 0)
#define PHX_VRAM_WARN_SMALL_BAR_UNSUPPORTED (1u << 1)
#define PHX_VRAM_WARN_NO_HIGH_UMA           (1u << 2)
#define PHX_VRAM_WARN_VCN_GPUVM_PREFERRED   (1u << 3)
#define PHX_VRAM_WARN_PARTIAL_REBAR         (1u << 4)
#define PHX_VRAM_WARN_SCALED_FB_OMITTED     (1u << 5)

typedef struct phx_vram_region {
    uint64_t offset; /* Byte offset relative to VRAM/MC base (0) */
    uint64_t bytes;  /* Length in bytes (0 = absent/disabled) */
} phx_vram_region_t;

typedef struct phx_vram_plan {
    phx_vram_status_t status;
    phx_vram_tier_t tier;
    bool is_apu;
    bool is_full_rebar;
    bool small_bar_detected;
    bool high_uma_enabled;
    bool vcn_gpuvm_preferred;
    uint32_t warnings;

    uint64_t total_vram_bytes;
    uint64_t bar0_bytes;
    uint64_t system_ram_bytes;

    /* Recommended host-RAM wired budget & per-client pool caps (bytes) */
    uint64_t wired_budget_cap_bytes;
    uint64_t gtt_cap_bytes;

    /* VCN arena policy */
    phx_vcn_arena_mode_t vcn_arena_mode;

    /* Non-overlapping physical/MC-relative regions inside [0, total_vram_bytes). */
    phx_vram_region_t console_fb;      /* Boot console framebuffer [0, ...) */
    phx_vram_region_t cursor;          /* 128 KiB double-buffered hardware cursor */
    phx_vram_region_t fw_rings;        /* PSP ring + SMU metrics table page */
    phx_vram_region_t gart_boot;       /* GART PT + KIQ/MES/MEC/GFX bootstrap rings */
    phx_vram_region_t fw_staging;      /* PSP firmware staging buffer */
    phx_vram_region_t scaled_fb;       /* Scaled HiDPI scanout window (0 if omitted) */
    phx_vram_region_t psp_tmr;         /* PSP Trusted Memory Region */
    phx_vram_region_t vcn_windows;     /* VCN stack/ctx/fw_shared/ring/fence windows */
    phx_vram_region_t vcn_arena;       /* Coherent VCN arena (BAR0 fallback or high-UMA/VRAM) */
    phx_vram_region_t pilot_window;    /* High-UMA pilot window (APU >= 512 MiB) */
    phx_vram_region_t gpuvm_pool;      /* Remaining high-UMA or dedicated VRAM pool */
    phx_vram_region_t top_reserve;     /* Top-of-VRAM reserve (IP discovery / PSP) */
} phx_vram_plan_t;

/* Compute an automatic, non-overlapping VRAM layout plan.
 *
 * Parameters:
 *   is_apu           - true for APU UMA carveout, false for discrete GPU
 *   vram_bar_bytes   - total VRAM size in bytes (for APUs: BIOS carveout; for dGPUs: total VRAM)
 *                      NOTE: pass bar0_bytes via phx_vram_plan_compute_ex() when BAR0 != total VRAM.
 *                      For phx_vram_plan_compute(): APUs assume 256 MiB BAR0 unless vram_bar_bytes == 256 MiB;
 *                      dGPUs assume bar0 == vram_bar_bytes (full ReBAR).
 *   system_ram_bytes - total host physical RAM in bytes (0 = unknown/skip RAM ratio check)
 *   hw_profile       - optional hardware profile (may be NULL; when non-NULL, profile->is_apu
 *                      must match is_apu or PHX_VRAM_ERR_INVALID_ARG is returned)
 *   out              - output plan (zeroed on failure)
 */
phx_vram_status_t phx_vram_plan_compute(bool is_apu, uint64_t vram_bar_bytes,
                                        uint64_t system_ram_bytes,
                                        const phx_hw_profile_t *hw_profile,
                                        phx_vram_plan_t *out);

/* Extended planner separating total VRAM bytes from PCIe BAR0 CPU-visible aperture bytes.
 * Required to accurately detect dGPU 256 MiB small-BAR (e.g. total_vram=16 GiB, bar0=256 MiB)
 * or partial ReBAR configurations.
 */
phx_vram_status_t phx_vram_plan_compute_ex(bool is_apu, uint64_t total_vram_bytes,
                                           uint64_t bar0_bytes, uint64_t system_ram_bytes,
                                           const phx_hw_profile_t *hw_profile,
                                           phx_vram_plan_t *out);

/* Validate that all non-empty regions in a plan are properly aligned, do not overflow,
 * fit within [0, plan->total_vram_bytes), and are strictly pairwise non-overlapping.
 */
bool phx_vram_plan_verify_invariants(const phx_vram_plan_t *plan);

/* Return human-readable enum names (never NULL). */
const char *phx_vram_status_name(phx_vram_status_t status);
const char *phx_vram_tier_name(phx_vram_tier_t tier);
const char *phx_vcn_arena_mode_name(phx_vcn_arena_mode_t mode);

#ifdef __cplusplus
}
#endif

#endif /* PHX_VRAM_POLICY_H */
