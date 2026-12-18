/* SPDX-License-Identifier: MIT OR GPL-2.0-only
 * phx_vram_policy.c — Automatic VRAM / UMA carveout memory layout planner.
 *
 * Pure C11, freestanding-friendly (no libc stdio/stdlib/string dependency required).
 * All uint64 arithmetic is overflow-checked before addition.
 */
#include "phx_vram_policy.h"

/* Upper physical address ceiling to guard against pathological 64-bit wrap inputs (48-bit). */
#define PHX_VRAM_MAX_SUPPORTED_BYTES (1ull << 48)

static void vram_memzero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) {
        p[i] = 0u;
    }
}

static bool is_pow2_u64(uint64_t v) {
    return v != 0ull && (v & (v - 1ull)) == 0ull;
}

static bool add_u64_safe(uint64_t a, uint64_t b, uint64_t *out) {
    if (a > UINT64_MAX - b) {
        return false;
    }
    *out = a + b;
    return true;
}

static bool align_up_u64_safe(uint64_t val, uint64_t align, uint64_t *out) {
    if (!is_pow2_u64(align)) {
        return false;
    }
    uint64_t tmp = 0;
    if (!add_u64_safe(val, align - 1ull, &tmp)) {
        return false;
    }
    *out = tmp & ~(align - 1ull);
    return true;
}

static bool is_aligned_u64(uint64_t val, uint64_t align) {
    return is_pow2_u64(align) && ((val & (align - 1ull)) == 0ull);
}

static uint64_t align_down_u64(uint64_t val, uint64_t align) {
    return is_pow2_u64(align) ? (val & ~(align - 1ull)) : 0ull;
}

static uint64_t min_u64(uint64_t a, uint64_t b) {
    return (a < b) ? a : b;
}

static phx_vram_status_t fail_plan(phx_vram_plan_t *out, phx_vram_status_t st) {
    if (out) {
        vram_memzero(out, sizeof(*out));
        out->status = st;
    }
    return st;
}

/* Compute recommended wired system-RAM cap (bytes) scaling cleanly with host RAM and VRAM tier. */
static uint64_t compute_wired_cap(bool is_apu, uint64_t vram_bytes, uint64_t sys_ram_bytes) {
    if (sys_ram_bytes == 0ull) {
        /* Fallback when system RAM is unspecified. */
        if (!is_apu) {
            return 4ull * PHX_VRAM_GIB;
        }
        if (vram_bytes < 1ull * PHX_VRAM_GIB) {
            return 2ull * PHX_VRAM_GIB;
        }
        if (vram_bytes < 2ull * PHX_VRAM_GIB) {
            return 4ull * PHX_VRAM_GIB;
        }
        return 6ull * PHX_VRAM_GIB; /* Matches legacy kDefaultCapMb = 6144 on 32 GiB / 4 GiB */
    }

    /* Cap wired GPU memory at ~25% of remaining host RAM (after APU carveout), bounded safely. */
    uint64_t avail_ram = sys_ram_bytes;
    if (is_apu && sys_ram_bytes > vram_bytes) {
        avail_ram = sys_ram_bytes - vram_bytes;
    }
    uint64_t quarter = align_down_u64(avail_ram / 4ull, PHX_VRAM_ALIGN_2M);
    if (quarter < 512ull * PHX_VRAM_MIB) {
        quarter = 512ull * PHX_VRAM_MIB;
    }
    if (is_apu) {
        if (vram_bytes < 1ull * PHX_VRAM_GIB) {
            return min_u64(quarter, 3ull * PHX_VRAM_GIB);
        }
        if (vram_bytes < 2ull * PHX_VRAM_GIB) {
            return min_u64(quarter, 4ull * PHX_VRAM_GIB);
        }
        if (sys_ram_bytes >= 64ull * PHX_VRAM_GIB) {
            return min_u64(quarter, 12ull * PHX_VRAM_GIB);
        }
        return min_u64(quarter, 6ull * PHX_VRAM_GIB);
    }
    /* dGPU keeps GTT staging wired cap conservative relative to host RAM. */
    return min_u64(quarter, 8ull * PHX_VRAM_GIB);
}

static bool place_low_bar0_regions(phx_vram_plan_t *p, bool include_scaled_fb,
                                   bool include_bar0_vcn_arena, uint64_t bar0_limit) {
    /* Console FB and 128 KiB double-buffered hardware cursor [0x0FC0000, 0x0FE0000). */
    p->console_fb.offset = 0ull;
    p->console_fb.bytes = PHX_VRAM_CONSOLE_FB_BYTES;

    p->cursor.offset = PHX_VRAM_CURSOR_OFF;
    p->cursor.bytes = PHX_VRAM_CURSOR_BYTES;

    p->fw_rings.offset = PHX_VRAM_FW_RING_OFF;
    p->fw_rings.bytes = PHX_VRAM_FW_RING_BYTES;

    p->gart_boot.offset = PHX_VRAM_GART_BOOT_OFF;
    p->gart_boot.bytes = PHX_VRAM_GART_BOOT_BYTES;

    p->fw_staging.offset = PHX_VRAM_FW_BUF_OFF;
    p->fw_staging.bytes = PHX_VRAM_FW_BUF_BYTES;

    if (include_scaled_fb) {
        p->scaled_fb.offset = PHX_VRAM_SCALED_FB_OFF;
        p->scaled_fb.bytes = PHX_VRAM_SCALED_FB_BYTES;
    } else {
        p->scaled_fb.offset = 0ull;
        p->scaled_fb.bytes = 0ull;
        p->warnings |= PHX_VRAM_WARN_SCALED_FB_OMITTED;
    }

    p->psp_tmr.offset = PHX_VRAM_POLICY_TMR_OFF;
    p->psp_tmr.bytes = PHX_VRAM_TMR_BYTES;

    p->vcn_windows.offset = PHX_VRAM_VCN_WIN_OFF;
    p->vcn_windows.bytes = PHX_VRAM_VCN_WIN_BYTES;

    if (include_bar0_vcn_arena) {
        uint64_t end = 0;
        if (!add_u64_safe(PHX_VRAM_VCN_BAR0_OFF, PHX_VRAM_VCN_BAR0_BYTES, &end)) {
            return false;
        }
        if (end <= bar0_limit) {
            p->vcn_arena.offset = PHX_VRAM_VCN_BAR0_OFF;
            p->vcn_arena.bytes = PHX_VRAM_VCN_BAR0_BYTES;
            p->vcn_arena_mode = PHX_VCN_ARENA_BAR0_58M;
        } else {
            return false;
        }
    }

    uint64_t vcn_win_end = 0;
    if (!add_u64_safe(p->vcn_windows.offset, p->vcn_windows.bytes, &vcn_win_end)) {
        return false;
    }
    return vcn_win_end <= bar0_limit;
}

phx_vram_status_t phx_vram_plan_compute_ex(bool is_apu, uint64_t total_vram_bytes,
                                           uint64_t bar0_bytes, uint64_t system_ram_bytes,
                                           const phx_hw_profile_t *hw_profile,
                                           phx_vram_plan_t *out) {
    if (!out) {
        return PHX_VRAM_ERR_INVALID_ARG;
    }
    vram_memzero(out, sizeof(*out));

    if (hw_profile && hw_profile->is_apu != is_apu) {
        return fail_plan(out, PHX_VRAM_ERR_INVALID_ARG);
    }

    /* Overflow and extreme value guards. */
    if (total_vram_bytes > PHX_VRAM_MAX_SUPPORTED_BYTES ||
        bar0_bytes > PHX_VRAM_MAX_SUPPORTED_BYTES ||
        system_ram_bytes > PHX_VRAM_MAX_SUPPORTED_BYTES) {
        return fail_plan(out, PHX_VRAM_ERR_OVERFLOW);
    }
    if (!is_aligned_u64(total_vram_bytes, PHX_VRAM_ALIGN_4K)) {
        return fail_plan(out, PHX_VRAM_ERR_INVALID_ARG);
    }
    if (total_vram_bytes < PHX_VRAM_MIN_BYTES) {
        return fail_plan(out, PHX_VRAM_ERR_VRAM_TOO_SMALL);
    }
    if (bar0_bytes < PHX_VRAM_LEGACY_BAR0_BYTES || !is_pow2_u64(bar0_bytes)) {
        return fail_plan(out, PHX_VRAM_ERR_BAR0_TOO_SMALL);
    }

    /* Guard against impossible APU carveout >= system RAM (when RAM is known). */
    if (is_apu && system_ram_bytes > 0ull) {
        if (system_ram_bytes <= total_vram_bytes) {
            return fail_plan(out, PHX_VRAM_ERR_SYS_RAM_TOO_SMALL);
        }
        /* Require at least 2 GiB left for macOS host kernel/userspace. */
        if (system_ram_bytes - total_vram_bytes < 2ull * PHX_VRAM_GIB) {
            return fail_plan(out, PHX_VRAM_ERR_SYS_RAM_TOO_SMALL);
        }
    }

    out->is_apu = is_apu;
    out->total_vram_bytes = total_vram_bytes;
    out->bar0_bytes = bar0_bytes;
    out->system_ram_bytes = system_ram_bytes;
    out->wired_budget_cap_bytes = compute_wired_cap(is_apu, total_vram_bytes, system_ram_bytes);
    out->gtt_cap_bytes = align_down_u64(out->wired_budget_cap_bytes / 2ull, PHX_VRAM_ALIGN_2M);
    if (out->gtt_cap_bytes < 256ull * PHX_VRAM_MIB) {
        out->gtt_cap_bytes = 256ull * PHX_VRAM_MIB;
    }

    if (is_apu) {
        out->is_full_rebar = (bar0_bytes >= total_vram_bytes);
        out->small_bar_detected = false;

        const uint64_t low_limit = min_u64(bar0_bytes, PHX_VRAM_LEGACY_BAR0_BYTES);

        if (total_vram_bytes < 512ull * PHX_VRAM_MIB) {
            /* 256 MiB emergency minimal carveout: no high-UMA, compact 64 KiB top discovery reserve. */
            out->tier = PHX_VRAM_TIER_APU_MINIMAL;
            out->high_uma_enabled = false;
            out->vcn_gpuvm_preferred = true;
            out->warnings |= PHX_VRAM_WARN_TIGHT_BUDGET | PHX_VRAM_WARN_NO_HIGH_UMA |
                             PHX_VRAM_WARN_VCN_GPUVM_PREFERRED;

            out->top_reserve.bytes = 64ull * PHX_VRAM_KIB;
            out->top_reserve.offset = total_vram_bytes - out->top_reserve.bytes;

            /* Leave space before top_reserve; omit scaled FB and trim BAR0 VCN arena to fit. */
            if (!place_low_bar0_regions(out, false, false, low_limit)) {
                return fail_plan(out, PHX_VRAM_ERR_LAYOUT_FIT);
            }
            uint64_t arena_base = PHX_VRAM_VCN_BAR0_OFF;
            uint64_t arena_avail = align_down_u64(out->top_reserve.offset - arena_base,
                                                  PHX_VRAM_ALIGN_2M);
            if (arena_avail >= 16ull * PHX_VRAM_MIB) {
                out->vcn_arena.offset = arena_base;
                out->vcn_arena.bytes = min_u64(arena_avail, 56ull * PHX_VRAM_MIB);
                out->vcn_arena_mode = PHX_VCN_ARENA_BAR0_58M;
            }
        } else if (total_vram_bytes < 1ull * PHX_VRAM_GIB) {
            /* 512 MiB BIOS carveout: tight budget.
             * Low 256 MiB holds console FB, cursor, firmware/TMR, and VCN windows.
             * High region [256 MiB, total - 64 MiB): 192 MiB on 512 MiB carveout.
             * Use BAR0 58 MiB fallback arena + mark dynamic GPUVM preferred, OR 64 MiB UMA slice.
             */
            out->tier = PHX_VRAM_TIER_APU_512M;
            out->high_uma_enabled = true;
            out->vcn_gpuvm_preferred = true;
            out->warnings |= PHX_VRAM_WARN_TIGHT_BUDGET | PHX_VRAM_WARN_VCN_GPUVM_PREFERRED;

            if (!place_low_bar0_regions(out, true, true, low_limit)) {
                return fail_plan(out, PHX_VRAM_ERR_LAYOUT_FIT);
            }

            out->top_reserve.bytes = PHX_VRAM_TOP_RESERVE_BYTES;
            out->top_reserve.offset = total_vram_bytes - out->top_reserve.bytes;

            uint64_t high_cursor = PHX_VRAM_LEGACY_BAR0_BYTES;
            if (!align_up_u64_safe(high_cursor, PHX_VRAM_ALIGN_2M, &high_cursor)) {
                return fail_plan(out, PHX_VRAM_ERR_OVERFLOW);
            }

            /* Reserve 32 MiB pilot window on tight 512 MiB budget, remainder to gpuvm_pool. */
            const uint64_t pilot_sz = 32ull * PHX_VRAM_MIB;
            uint64_t pilot_end = 0;
            if (!add_u64_safe(high_cursor, pilot_sz, &pilot_end) ||
                pilot_end > out->top_reserve.offset) {
                return fail_plan(out, PHX_VRAM_ERR_LAYOUT_FIT);
            }
            out->pilot_window.offset = high_cursor;
            out->pilot_window.bytes = pilot_sz;
            high_cursor = pilot_end;

            uint64_t rem = align_down_u64(out->top_reserve.offset - high_cursor, PHX_VRAM_ALIGN_2M);
            if (rem > 0ull) {
                out->gpuvm_pool.offset = high_cursor;
                out->gpuvm_pool.bytes = rem;
            }
        } else {
            /* 1 GiB, 2 GiB, 4 GiB+ BIOS carveout. */
            if (total_vram_bytes < 2ull * PHX_VRAM_GIB) {
                out->tier = PHX_VRAM_TIER_APU_1G;
                out->vcn_gpuvm_preferred = true;
                out->warnings |= PHX_VRAM_WARN_VCN_GPUVM_PREFERRED;
            } else if (total_vram_bytes < 4ull * PHX_VRAM_GIB) {
                out->tier = PHX_VRAM_TIER_APU_2G;
                out->vcn_gpuvm_preferred = false;
            } else {
                out->tier = PHX_VRAM_TIER_APU_4G_PLUS;
                out->vcn_gpuvm_preferred = false;
            }
            out->high_uma_enabled = true;

            if (!place_low_bar0_regions(out, true, false, low_limit)) {
                return fail_plan(out, PHX_VRAM_ERR_LAYOUT_FIT);
            }

            out->top_reserve.bytes = PHX_VRAM_TOP_RESERVE_BYTES;
            out->top_reserve.offset = total_vram_bytes - out->top_reserve.bytes;

            uint64_t high_cursor = PHX_VRAM_LEGACY_BAR0_BYTES;
            if (!align_up_u64_safe(high_cursor, PHX_VRAM_ALIGN_2M, &high_cursor)) {
                return fail_plan(out, PHX_VRAM_ERR_OVERFLOW);
            }

            /* 64 MiB pilot window at 0x10000000..0x14000000 (matches PhxUmaPool.h). */
            const uint64_t pilot_sz = 64ull * PHX_VRAM_MIB;
            uint64_t pilot_end = 0;
            if (!add_u64_safe(high_cursor, pilot_sz, &pilot_end) ||
                pilot_end > out->top_reserve.offset) {
                return fail_plan(out, PHX_VRAM_ERR_LAYOUT_FIT);
            }
            out->pilot_window.offset = high_cursor;
            out->pilot_window.bytes = pilot_sz;
            high_cursor = pilot_end;

            /* VCN arena: 64 MiB on 1 GiB carveout, 128 MiB on >= 2 GiB carveout. */
            const uint64_t vcn_sz = (out->tier == PHX_VRAM_TIER_APU_1G)
                                        ? (64ull * PHX_VRAM_MIB)
                                        : (128ull * PHX_VRAM_MIB);
            uint64_t vcn_end = 0;
            if (!add_u64_safe(high_cursor, vcn_sz, &vcn_end) ||
                vcn_end > out->top_reserve.offset) {
                return fail_plan(out, PHX_VRAM_ERR_LAYOUT_FIT);
            }
            out->vcn_arena.offset = high_cursor;
            out->vcn_arena.bytes = vcn_sz;
            out->vcn_arena_mode = (out->tier == PHX_VRAM_TIER_APU_1G)
                                      ? PHX_VCN_ARENA_UMA_64M
                                      : PHX_VCN_ARENA_UMA_128M;
            high_cursor = vcn_end;

            uint64_t rem = align_down_u64(out->top_reserve.offset - high_cursor, PHX_VRAM_ALIGN_2M);
            if (rem == 0ull) {
                return fail_plan(out, PHX_VRAM_ERR_LAYOUT_FIT);
            }
            out->gpuvm_pool.offset = high_cursor;
            out->gpuvm_pool.bytes = rem;
        }
    } else {
        /* Discrete GPU (RX 7000 series: Navi 31/32/33). No APU UMA carveout assumptions. */
        out->high_uma_enabled = false;
        out->vcn_gpuvm_preferred = false;

        if (total_vram_bytes < 4ull * PHX_VRAM_GIB) {
            return fail_plan(out, PHX_VRAM_ERR_VRAM_TOO_SMALL);
        }

        if (bar0_bytes <= PHX_VRAM_LEGACY_BAR0_BYTES && total_vram_bytes > PHX_VRAM_LEGACY_BAR0_BYTES) {
            /* Fail closed on 256 MiB legacy small-BAR dGPU until CPU-invisible eviction exists. */
            out->tier = PHX_VRAM_TIER_DGPU_SMALL_BAR;
            out->is_full_rebar = false;
            out->small_bar_detected = true;
            out->warnings |= PHX_VRAM_WARN_SMALL_BAR_UNSUPPORTED;
            out->status = PHX_VRAM_ERR_SMALL_BAR_DGPU;
            return PHX_VRAM_ERR_SMALL_BAR_DGPU;
        }

        out->tier = PHX_VRAM_TIER_DGPU_REBAR;
        out->small_bar_detected = false;
        out->is_full_rebar = (bar0_bytes >= total_vram_bytes);
        if (!out->is_full_rebar) {
            out->warnings |= PHX_VRAM_WARN_PARTIAL_REBAR;
        }

        /* Dedicated VRAM layout: low 256 MiB holds boot/cursor/FW/TMR/VCN windows. */
        if (!place_low_bar0_regions(out, true, false, PHX_VRAM_LEGACY_BAR0_BYTES)) {
            return fail_plan(out, PHX_VRAM_ERR_LAYOUT_FIT);
        }

        /* Top 64 MiB reserve for IP discovery & PSP tables. */
        out->top_reserve.bytes = PHX_VRAM_TOP_RESERVE_BYTES;
        out->top_reserve.offset = total_vram_bytes - out->top_reserve.bytes;

        /* Dedicated 128 MiB VCN arena at 256 MiB (2 MiB aligned); no APU pilot window. */
        uint64_t cursor = PHX_VRAM_LEGACY_BAR0_BYTES;
        uint64_t vcn_end = 0;
        if (!add_u64_safe(cursor, 128ull * PHX_VRAM_MIB, &vcn_end) ||
            vcn_end > out->top_reserve.offset) {
            return fail_plan(out, PHX_VRAM_ERR_LAYOUT_FIT);
        }
        out->vcn_arena.offset = cursor;
        out->vcn_arena.bytes = 128ull * PHX_VRAM_MIB;
        out->vcn_arena_mode = PHX_VCN_ARENA_DEDICATED_128M;
        cursor = vcn_end;

        uint64_t rem = align_down_u64(out->top_reserve.offset - cursor, PHX_VRAM_ALIGN_2M);
        if (rem == 0ull) {
            return fail_plan(out, PHX_VRAM_ERR_LAYOUT_FIT);
        }
        out->gpuvm_pool.offset = cursor;
        out->gpuvm_pool.bytes = rem;
    }

    out->status = PHX_VRAM_OK;
    if (!phx_vram_plan_verify_invariants(out)) {
        return fail_plan(out, PHX_VRAM_ERR_LAYOUT_FIT);
    }
    return PHX_VRAM_OK;
}

phx_vram_status_t phx_vram_plan_compute(bool is_apu, uint64_t vram_bar_bytes,
                                        uint64_t system_ram_bytes,
                                        const phx_hw_profile_t *hw_profile,
                                        phx_vram_plan_t *out) {
    uint64_t bar0_bytes = 0;
    if (is_apu) {
        bar0_bytes = PHX_VRAM_LEGACY_BAR0_BYTES;
    } else {
        /* For dGPU single-arg wrapper, assume Resizable BAR covers vram_bar_bytes (next pow2). */
        if (vram_bar_bytes <= PHX_VRAM_LEGACY_BAR0_BYTES) {
            bar0_bytes = vram_bar_bytes;
        } else {
            uint64_t p2 = PHX_VRAM_LEGACY_BAR0_BYTES;
            while (p2 < vram_bar_bytes && p2 < (1ull << 62)) {
                p2 <<= 1;
            }
            bar0_bytes = p2;
        }
    }
    return phx_vram_plan_compute_ex(is_apu, vram_bar_bytes, bar0_bytes, system_ram_bytes,
                                    hw_profile, out);
}

bool phx_vram_plan_verify_invariants(const phx_vram_plan_t *plan) {
    if (!plan || plan->status != PHX_VRAM_OK) {
        return false;
    }
    if (plan->total_vram_bytes == 0ull || plan->total_vram_bytes > PHX_VRAM_MAX_SUPPORTED_BYTES) {
        return false;
    }

    const phx_vram_region_t regions[] = {
        plan->console_fb,
        plan->cursor,
        plan->fw_rings,
        plan->gart_boot,
        plan->fw_staging,
        plan->scaled_fb,
        plan->psp_tmr,
        plan->vcn_windows,
        plan->vcn_arena,
        plan->pilot_window,
        plan->gpuvm_pool,
        plan->top_reserve,
    };
    const size_t n = sizeof(regions) / sizeof(regions[0]);

    for (size_t i = 0; i < n; i++) {
        if (regions[i].bytes == 0ull) {
            continue;
        }
        /* Check 4 KiB alignment and bounds with overflow protection. */
        if (!is_aligned_u64(regions[i].offset, PHX_VRAM_ALIGN_4K) ||
            !is_aligned_u64(regions[i].bytes, PHX_VRAM_ALIGN_4K)) {
            return false;
        }
        uint64_t end_i = 0;
        if (!add_u64_safe(regions[i].offset, regions[i].bytes, &end_i)) {
            return false;
        }
        if (end_i > plan->total_vram_bytes) {
            return false;
        }

        /* Pairwise non-overlap check against all subsequent active regions. */
        for (size_t j = i + 1u; j < n; j++) {
            if (regions[j].bytes == 0ull) {
                continue;
            }
            uint64_t end_j = 0;
            if (!add_u64_safe(regions[j].offset, regions[j].bytes, &end_j)) {
                return false;
            }
            if (regions[i].offset < end_j && regions[j].offset < end_i) {
                return false;
            }
        }
    }

    /* High-pool / VCN arena / pilot window require strict 2 MiB alignment when present. */
    const phx_vram_region_t aligned_2m[] = {
        plan->vcn_arena,
        plan->pilot_window,
        plan->gpuvm_pool,
    };
    for (size_t i = 0; i < sizeof(aligned_2m) / sizeof(aligned_2m[0]); i++) {
        if (aligned_2m[i].bytes != 0ull) {
            if (!is_aligned_u64(aligned_2m[i].offset, PHX_VRAM_ALIGN_2M) ||
                !is_aligned_u64(aligned_2m[i].bytes, PHX_VRAM_ALIGN_2M)) {
                return false;
            }
        }
    }

    return true;
}

const char *phx_vram_status_name(phx_vram_status_t status) {
    switch (status) {
    case PHX_VRAM_OK:                    return "OK";
    case PHX_VRAM_ERR_INVALID_ARG:       return "ERR_INVALID_ARG";
    case PHX_VRAM_ERR_OVERFLOW:          return "ERR_OVERFLOW";
    case PHX_VRAM_ERR_VRAM_TOO_SMALL:    return "ERR_VRAM_TOO_SMALL";
    case PHX_VRAM_ERR_BAR0_TOO_SMALL:    return "ERR_BAR0_TOO_SMALL";
    case PHX_VRAM_ERR_SMALL_BAR_DGPU:    return "ERR_SMALL_BAR_DGPU";
    case PHX_VRAM_ERR_SYS_RAM_TOO_SMALL: return "ERR_SYS_RAM_TOO_SMALL";
    case PHX_VRAM_ERR_LAYOUT_FIT:        return "ERR_LAYOUT_FIT";
    default:                             return "ERR_UNKNOWN";
    }
}

const char *phx_vram_tier_name(phx_vram_tier_t tier) {
    switch (tier) {
    case PHX_VRAM_TIER_APU_MINIMAL:    return "APU_MINIMAL_256M";
    case PHX_VRAM_TIER_APU_512M:       return "APU_512M";
    case PHX_VRAM_TIER_APU_1G:         return "APU_1G";
    case PHX_VRAM_TIER_APU_2G:         return "APU_2G";
    case PHX_VRAM_TIER_APU_4G_PLUS:    return "APU_4G_PLUS";
    case PHX_VRAM_TIER_DGPU_REBAR:     return "DGPU_REBAR";
    case PHX_VRAM_TIER_DGPU_SMALL_BAR: return "DGPU_SMALL_BAR";
    case PHX_VRAM_TIER_NONE:
    default:                           return "NONE";
    }
}

const char *phx_vcn_arena_mode_name(phx_vcn_arena_mode_t mode) {
    switch (mode) {
    case PHX_VCN_ARENA_BAR0_58M:       return "BAR0_58M_FALLBACK";
    case PHX_VCN_ARENA_UMA_64M:        return "UMA_64M";
    case PHX_VCN_ARENA_UMA_128M:       return "UMA_128M";
    case PHX_VCN_ARENA_DEDICATED_128M: return "DEDICATED_128M";
    case PHX_VCN_ARENA_NONE:
    default:                           return "NONE";
    }
}
