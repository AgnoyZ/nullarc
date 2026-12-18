/* SPDX-License-Identifier: MIT OR GPL-2.0-only
 * test_hw_generalization.c — ASan+UBSan offline unit tests for NullArc hardware
 * generalization modules: phx_hw_profiles, phx_vram_policy, and phx_machine_quirks.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "phx_hw_profiles.h"
#include "phx_machine_quirks.h"
#include "phx_vram_policy.h"

static unsigned g_checks = 0;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        g_checks++;                                                                         \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond);               \
            return 1;                                                                       \
        }                                                                                   \
    } while (0)

static int test_hw_profiles_catalog(void) {
    CHECK(phx_hw_profile_count() >= 10u);
    CHECK(phx_hw_profile_at(0u) != NULL);
    CHECK(phx_hw_profile_at(phx_hw_profile_count()) == NULL);

    phx_hw_profile_t p;

    /* 1. Phoenix1 780M (0x15bf) */
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_PHOENIX1, PHX_PCI_REV_ANY,
                                PHX_CU_COUNT_UNKNOWN, &p));
    CHECK(p.family == PHX_HW_FAMILY_PHOENIX1);
    CHECK(p.support_tier == PHX_HW_TIER_SUPPORTED);
    CHECK(p.is_apu == true);
    CHECK(strcmp(p.gfx_target, "gfx1103") == 0);
    CHECK(phx_ip_ver_eq(p.gfx_ip, phx_ip_ver(11, 0, 1)));
    CHECK(phx_ip_ver_eq(p.dcn_ip, phx_ip_ver(3, 1, 4)));
    CHECK(phx_ip_ver_eq(p.vcn_ip, phx_ip_ver(4, 0, 2)));
    CHECK(phx_ip_ver_eq(p.smu_ip, phx_ip_ver(13, 0, 4)));
    CHECK(p.cu_active_count == 12u);
    CHECK(p.psp_mbox_base_idx == 1u && p.smu_mbox_base_idx == 1u);
    CHECK(strcmp(p.fw.gc, "gc_11_0_1") == 0);
    CHECK(strcmp(p.fw.vcn, "vcn_4_0_2") == 0);
    CHECK(phx_hw_profile_is_admitted(&p, false));

    /* 2. Phoenix1 760M sub-SKU via rev_id (0xca) and via CU hint (8) */
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_PHOENIX1, 0xcau,
                                PHX_CU_COUNT_UNKNOWN, &p));
    CHECK(p.cu_active_count == 8u);
    CHECK(strstr(p.name, "760M") != NULL);

    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_PHOENIX1, 0xc8u, 8u, &p));
    CHECK(p.cu_active_count == 8u);
    CHECK(strstr(p.name, "760M") != NULL);

    /* 3. Hawk Point (0x1900) */
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_HAWK_POINT, 0xccu,
                                PHX_CU_COUNT_UNKNOWN, &p));
    CHECK(p.family == PHX_HW_FAMILY_HAWK_POINT);
    CHECK(p.support_tier == PHX_HW_TIER_SUPPORTED);
    CHECK(p.cu_active_count == 12u);
    CHECK(strstr(p.name, "780M") != NULL);
    CHECK(phx_hw_profile_is_admitted(&p, false));

    /* 4. Phoenix2 / Little Phoenix 740M (0x15c8) */
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_PHOENIX2, 0xc4u,
                                PHX_CU_COUNT_UNKNOWN, &p));
    CHECK(p.family == PHX_HW_FAMILY_PHOENIX2);
    CHECK(p.support_tier == PHX_HW_TIER_EXPERIMENTAL);
    CHECK(phx_ip_ver_eq(p.gfx_ip, phx_ip_ver(11, 0, 4)));
    CHECK(phx_ip_ver_eq(p.smu_ip, phx_ip_ver(13, 0, 11)));
    CHECK(p.psp_mbox_base_idx == 0u && p.smu_mbox_base_idx == 0u);
    CHECK(p.cu_active_count == 4u);
    CHECK(strcmp(p.fw.gc, "gc_11_0_4") == 0);
    CHECK(strcmp(p.fw.psp, "psp_13_0_11") == 0);
    CHECK(!phx_hw_profile_is_admitted(&p, false));
    CHECK(phx_hw_profile_is_admitted(&p, true));

    /* 5. Strix Point (0x150e), Strix Halo (0x1586), Krackan Point (0x1114) */
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_STRIX_POINT, PHX_PCI_REV_ANY,
                                PHX_CU_COUNT_UNKNOWN, &p));
    CHECK(p.family == PHX_HW_FAMILY_STRIX_POINT);
    CHECK(p.support_tier == PHX_HW_TIER_PLANNED);
    CHECK(strcmp(p.gfx_target, "gfx1150") == 0);
    CHECK(phx_ip_ver_eq(p.dcn_ip, phx_ip_ver(3, 5, 0)));
    CHECK(phx_ip_ver_eq(p.vcn_ip, phx_ip_ver(4, 0, 5)));
    CHECK(phx_ip_ver_eq(p.smu_ip, phx_ip_ver(14, 0, 0)));
    CHECK((p.caps & PHX_HW_CAP_SMU14_MAILBOX) != 0u);
    CHECK(!phx_hw_profile_is_admitted(&p, true));

    /* Strix Point 880M via 12 CU hint */
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_STRIX_POINT, PHX_PCI_REV_ANY,
                                12u, &p));
    CHECK(strstr(p.name, "880M") != NULL);

    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_STRIX_HALO, PHX_PCI_REV_ANY,
                                PHX_CU_COUNT_UNKNOWN, &p));
    CHECK(p.family == PHX_HW_FAMILY_STRIX_HALO);
    CHECK(strcmp(p.gfx_target, "gfx1151") == 0);
    CHECK(p.cu_active_count == 40u);

    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_KRACKAN_POINT, PHX_PCI_REV_ANY,
                                PHX_CU_COUNT_UNKNOWN, &p));
    CHECK(p.family == PHX_HW_FAMILY_KRACKAN_POINT);
    CHECK(strcmp(p.gfx_target, "gfx1152") == 0);

    /* 6. Desktop RDNA3 dGPUs: Navi 31 / 32 / 33 */
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_NAVI31, PHX_PCI_REV_ANY,
                                PHX_CU_COUNT_UNKNOWN, &p));
    CHECK(p.family == PHX_HW_FAMILY_NAVI31 && !p.is_apu);
    CHECK(strcmp(p.gfx_target, "gfx1100") == 0);
    CHECK(phx_ip_ver_eq(p.dcn_ip, phx_ip_ver(3, 2, 0)));
    CHECK(phx_ip_ver_eq(p.vcn_ip, phx_ip_ver(4, 0, 0)));
    CHECK(phx_ip_ver_eq(p.smu_ip, phx_ip_ver(13, 0, 0)));
    CHECK((p.caps & PHX_HW_CAP_REBAR_CAPABLE) != 0u);
    CHECK(p.cu_active_count == 96u);

    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_NAVI32, PHX_PCI_REV_ANY,
                                PHX_CU_COUNT_UNKNOWN, &p));
    CHECK(p.family == PHX_HW_FAMILY_NAVI32 && !p.is_apu);
    CHECK(strcmp(p.gfx_target, "gfx1101") == 0);
    CHECK(phx_ip_ver_eq(p.smu_ip, phx_ip_ver(13, 0, 10)));
    CHECK(p.cu_active_count == 60u);

    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_NAVI33, PHX_PCI_REV_ANY,
                                PHX_CU_COUNT_UNKNOWN, &p));
    CHECK(p.family == PHX_HW_FAMILY_NAVI33 && !p.is_apu);
    CHECK(strcmp(p.gfx_target, "gfx1102") == 0);
    CHECK(phx_ip_ver_eq(p.dcn_ip, phx_ip_ver(3, 2, 1)));
    CHECK(phx_ip_ver_eq(p.vcn_ip, phx_ip_ver(4, 0, 4)));
    CHECK(phx_ip_ver_eq(p.smu_ip, phx_ip_ver(13, 0, 7)));
    CHECK(p.cu_active_count == 32u);

    /* 7. Fail-closed on unknown PCI vendor / device IDs & NULL out */
    CHECK(!phx_hw_profile_lookup(0x8086u, 0x15bfu, PHX_PCI_REV_ANY, 0u, &p));
    CHECK(p.support_tier == PHX_HW_TIER_UNSUPPORTED);
    CHECK(p.family == PHX_HW_FAMILY_UNKNOWN);
    CHECK(!phx_hw_profile_is_admitted(&p, true));

    CHECK(!phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, 0x164eu, PHX_PCI_REV_ANY, 0u, &p));
    CHECK(p.support_tier == PHX_HW_TIER_UNSUPPORTED);

    CHECK(!phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, 0xdead, PHX_PCI_REV_ANY, 0u, &p));
    CHECK(!phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_PHOENIX1, PHX_PCI_REV_ANY,
                                 0u, NULL));

    /* Enum string coverage */
    CHECK(strcmp(phx_hw_family_name(PHX_HW_FAMILY_HAWK_POINT), "hawk_point") == 0);
    CHECK(strcmp(phx_hw_support_tier_name(PHX_HW_TIER_SUPPORTED), "SUPPORTED") == 0);
    CHECK(strcmp(phx_hw_support_tier_name(PHX_HW_TIER_UNSUPPORTED), "UNSUPPORTED") == 0);

    return 0;
}

static int test_ip_discovery_override(void) {
    phx_hw_profile_t p;
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_PHOENIX1, 0xc8u,
                                PHX_CU_COUNT_UNKNOWN, &p));
    CHECK(!p.ip_discovery_applied);
    CHECK(p.cu_active_count == 12u);

    /* Valid IP Discovery override updating GC, SMU, PSP, VCN, geometry, and CU count */
    phx_ip_discovery_override_t disc;
    memset(&disc, 0, sizeof(disc));
    disc.flags = PHX_IP_DISC_HAS_GFX_IP | PHX_IP_DISC_HAS_SMU_IP | PHX_IP_DISC_HAS_PSP_IP |
                 PHX_IP_DISC_HAS_VCN_IP | PHX_IP_DISC_HAS_GEOMETRY | PHX_IP_DISC_HAS_CU_ACTIVE;
    disc.gfx_ip = phx_ip_ver(11, 0, 4);
    disc.smu_ip = phx_ip_ver(13, 0, 11);
    disc.psp_ip = phx_ip_ver(13, 0, 11);
    disc.vcn_ip = phx_ip_ver(4, 0, 2);
    disc.num_se = 1u;
    disc.num_sa_per_se = 2u;
    disc.num_cu_per_sa = 4u;
    disc.num_rb_pipes = 2u;
    disc.cu_active_count = 8u;

    CHECK(phx_hw_profile_apply_ip_discovery(&p, &disc));
    CHECK(p.ip_discovery_applied);
    CHECK(phx_ip_ver_eq(p.gfx_ip, phx_ip_ver(11, 0, 4)));
    CHECK(strcmp(p.fw.gc, "gc_11_0_4") == 0);
    CHECK(strcmp(p.fw.smu, "smu_13_0_11") == 0);
    CHECK(strcmp(p.fw.psp, "psp_13_0_11") == 0);
    CHECK(p.psp_mbox_base_idx == 0u && p.smu_mbox_base_idx == 0u);
    CHECK(p.cu_active_count == 8u);
    CHECK(strstr(p.name, "760M") != NULL);

    /* Invalid override (flagged GFX_IP with 0.0.0) must fail atomically without mutating p */
    phx_hw_profile_t snapshot = p;
    phx_ip_discovery_override_t bad;
    memset(&bad, 0, sizeof(bad));
    bad.flags = PHX_IP_DISC_HAS_GFX_IP | PHX_IP_DISC_HAS_CU_ACTIVE;
    bad.gfx_ip = phx_ip_ver(0, 0, 0);
    bad.cu_active_count = 4u;
    CHECK(!phx_hw_profile_apply_ip_discovery(&p, &bad));
    CHECK(memcmp(&p, &snapshot, sizeof(p)) == 0);

    CHECK(!phx_hw_profile_apply_ip_discovery(NULL, &disc));
    CHECK(!phx_hw_profile_apply_ip_discovery(&p, NULL));

    return 0;
}

static int test_vram_policy_apu_matrix(void) {
    phx_hw_profile_t apu;
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_HAWK_POINT, 0xccu, 0u, &apu));

    const uint64_t ram32 = 32ull * PHX_VRAM_GIB;
    phx_vram_plan_t plan;

    /* 1. 512 MiB BIOS carveout (tight budget) */
    CHECK(phx_vram_plan_compute(true, 512ull * PHX_VRAM_MIB, ram32, &apu, &plan) == PHX_VRAM_OK);
    CHECK(plan.tier == PHX_VRAM_TIER_APU_512M);
    CHECK(plan.high_uma_enabled == true);
    CHECK(plan.vcn_gpuvm_preferred == true);
    CHECK((plan.warnings & PHX_VRAM_WARN_TIGHT_BUDGET) != 0u);
    CHECK(plan.vcn_arena_mode == PHX_VCN_ARENA_BAR0_58M);
    CHECK(plan.vcn_arena.offset == PHX_VRAM_VCN_BAR0_OFF);
    CHECK(plan.vcn_arena.bytes == 58ull * PHX_VRAM_MIB);
    CHECK(plan.cursor.offset == PHX_VRAM_CURSOR_OFF && plan.cursor.bytes == 128ull * PHX_VRAM_KIB);
    CHECK(phx_vram_plan_verify_invariants(&plan));

    /* 2. 1 GiB BIOS carveout */
    CHECK(phx_vram_plan_compute(true, 1ull * PHX_VRAM_GIB, ram32, &apu, &plan) == PHX_VRAM_OK);
    CHECK(plan.tier == PHX_VRAM_TIER_APU_1G);
    CHECK(plan.vcn_arena_mode == PHX_VCN_ARENA_UMA_64M);
    CHECK(plan.vcn_arena.bytes == 64ull * PHX_VRAM_MIB);
    CHECK(plan.pilot_window.offset == 256ull * PHX_VRAM_MIB);
    CHECK(plan.pilot_window.bytes == 64ull * PHX_VRAM_MIB);
    CHECK(plan.gpuvm_pool.bytes > 0ull);
    CHECK(phx_vram_plan_verify_invariants(&plan));

    /* 3. 2 GiB BIOS carveout */
    CHECK(phx_vram_plan_compute(true, 2ull * PHX_VRAM_GIB, ram32, &apu, &plan) == PHX_VRAM_OK);
    CHECK(plan.tier == PHX_VRAM_TIER_APU_2G);
    CHECK(plan.vcn_arena_mode == PHX_VCN_ARENA_UMA_128M);
    CHECK(plan.vcn_arena.bytes == 128ull * PHX_VRAM_MIB);
    CHECK(plan.vcn_gpuvm_preferred == false);
    CHECK(phx_vram_plan_verify_invariants(&plan));

    /* 4. 4 GiB BIOS carveout (ThinkBook 16 G6+ AHP baseline) */
    CHECK(phx_vram_plan_compute(true, 4ull * PHX_VRAM_GIB, ram32, &apu, &plan) == PHX_VRAM_OK);
    CHECK(plan.tier == PHX_VRAM_TIER_APU_4G_PLUS);
    CHECK(plan.vcn_arena_mode == PHX_VCN_ARENA_UMA_128M);
    CHECK(plan.vcn_arena.bytes == 128ull * PHX_VRAM_MIB);
    CHECK(plan.wired_budget_cap_bytes == 6ull * PHX_VRAM_GIB);
    CHECK(plan.top_reserve.offset == (4ull * PHX_VRAM_GIB) - (64ull * PHX_VRAM_MIB));
    CHECK(phx_vram_plan_verify_invariants(&plan));

    /* 5. 256 MiB emergency minimal carveout */
    CHECK(phx_vram_plan_compute(true, 256ull * PHX_VRAM_MIB, 16ull * PHX_VRAM_GIB, &apu, &plan) ==
          PHX_VRAM_OK);
    CHECK(plan.tier == PHX_VRAM_TIER_APU_MINIMAL);
    CHECK(!plan.high_uma_enabled);
    CHECK((plan.warnings & PHX_VRAM_WARN_NO_HIGH_UMA) != 0u);
    CHECK(phx_vram_plan_verify_invariants(&plan));

    /* 6. Fail-closed on < 256 MiB carveout */
    CHECK(phx_vram_plan_compute(true, 128ull * PHX_VRAM_MIB, ram32, &apu, &plan) ==
          PHX_VRAM_ERR_VRAM_TOO_SMALL);
    CHECK(plan.status == PHX_VRAM_ERR_VRAM_TOO_SMALL);
    CHECK(!phx_vram_plan_verify_invariants(&plan));

    /* 7. Fail-closed on system RAM too small for carveout */
    CHECK(phx_vram_plan_compute(true, 4ull * PHX_VRAM_GIB, 4ull * PHX_VRAM_GIB, &apu, &plan) ==
          PHX_VRAM_ERR_SYS_RAM_TOO_SMALL);

    return 0;
}

static int test_vram_policy_dgpu_and_guards(void) {
    phx_hw_profile_t n31, n32, n33;
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_NAVI31, PHX_PCI_REV_ANY, 0u, &n31));
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_NAVI32, PHX_PCI_REV_ANY, 0u, &n32));
    CHECK(phx_hw_profile_lookup(PHX_PCI_VENDOR_AMD, PHX_PCI_DEV_NAVI33, PHX_PCI_REV_ANY, 0u, &n33));

    const uint64_t ram64 = 64ull * PHX_VRAM_GIB;
    phx_vram_plan_t plan;

    /* 8 GiB (Navi 33), 16 GiB (Navi 32), 24 GiB (Navi 31) with ReBAR */
    const uint64_t sizes[] = {
        8ull * PHX_VRAM_GIB,
        12ull * PHX_VRAM_GIB,
        16ull * PHX_VRAM_GIB,
        20ull * PHX_VRAM_GIB,
        24ull * PHX_VRAM_GIB,
    };
    const phx_hw_profile_t *profs[] = {&n33, &n32, &n32, &n31, &n31};

    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        CHECK(phx_vram_plan_compute(false, sizes[i], ram64, profs[i], &plan) == PHX_VRAM_OK);
        CHECK(plan.tier == PHX_VRAM_TIER_DGPU_REBAR);
        CHECK(!plan.is_apu && !plan.high_uma_enabled);
        CHECK(plan.is_full_rebar && !plan.small_bar_detected);
        CHECK(plan.pilot_window.bytes == 0ull);
        CHECK(plan.vcn_arena_mode == PHX_VCN_ARENA_DEDICATED_128M);
        CHECK(plan.vcn_arena.bytes == 128ull * PHX_VRAM_MIB);
        CHECK(plan.gpuvm_pool.bytes > sizes[i] - (1ull * PHX_VRAM_GIB));
        CHECK(phx_vram_plan_verify_invariants(&plan));
    }

    /* Small-BAR dGPU rejection (16 GiB VRAM with 256 MiB BAR0) */
    CHECK(phx_vram_plan_compute_ex(false, 16ull * PHX_VRAM_GIB, 256ull * PHX_VRAM_MIB, ram64, &n32,
                                   &plan) == PHX_VRAM_ERR_SMALL_BAR_DGPU);
    CHECK(plan.small_bar_detected);
    CHECK((plan.warnings & PHX_VRAM_WARN_SMALL_BAR_UNSUPPORTED) != 0u);
    CHECK(plan.tier == PHX_VRAM_TIER_DGPU_SMALL_BAR);

    /* Partial ReBAR dGPU (16 GiB VRAM with 8 GiB BAR0) succeeds with advisory warning */
    CHECK(phx_vram_plan_compute_ex(false, 16ull * PHX_VRAM_GIB, 8ull * PHX_VRAM_GIB, ram64, &n32,
                                   &plan) == PHX_VRAM_OK);
    CHECK(!plan.is_full_rebar && !plan.small_bar_detected);
    CHECK((plan.warnings & PHX_VRAM_WARN_PARTIAL_REBAR) != 0u);
    CHECK(phx_vram_plan_verify_invariants(&plan));

    /* Mismatched is_apu vs hw_profile fails closed */
    CHECK(phx_vram_plan_compute(true, 16ull * PHX_VRAM_GIB, ram64, &n32, &plan) ==
          PHX_VRAM_ERR_INVALID_ARG);

    /* Overflow & alignment guards */
    CHECK(phx_vram_plan_compute_ex(true, UINT64_MAX, 256ull * PHX_VRAM_MIB, ram64, NULL, &plan) ==
          PHX_VRAM_ERR_OVERFLOW);
    CHECK(phx_vram_plan_compute_ex(true, 4ull * PHX_VRAM_GIB, UINT64_MAX, ram64, NULL, &plan) ==
          PHX_VRAM_ERR_OVERFLOW);
    CHECK(phx_vram_plan_compute_ex(true, 4ull * PHX_VRAM_GIB, 300ull * PHX_VRAM_MIB, ram64, NULL,
                                   &plan) == PHX_VRAM_ERR_BAR0_TOO_SMALL);
    CHECK(phx_vram_plan_compute_ex(true, (4ull * PHX_VRAM_GIB) + 123ull, 256ull * PHX_VRAM_MIB,
                                   ram64, NULL, &plan) == PHX_VRAM_ERR_INVALID_ARG);
    CHECK(phx_vram_plan_compute(true, 4ull * PHX_VRAM_GIB, ram64, NULL, NULL) ==
          PHX_VRAM_ERR_INVALID_ARG);

    /* Corrupted overlapping plan must fail invariant verifier */
    CHECK(phx_vram_plan_compute(true, 4ull * PHX_VRAM_GIB, ram64, NULL, &plan) == PHX_VRAM_OK);
    plan.vcn_arena.offset = plan.pilot_window.offset; /* force overlap */
    CHECK(!phx_vram_plan_verify_invariants(&plan));

    /* Enum string coverage */
    CHECK(strcmp(phx_vram_status_name(PHX_VRAM_ERR_SMALL_BAR_DGPU), "ERR_SMALL_BAR_DGPU") == 0);
    CHECK(strcmp(phx_vram_tier_name(PHX_VRAM_TIER_DGPU_REBAR), "DGPU_REBAR") == 0);
    CHECK(strcmp(phx_vcn_arena_mode_name(PHX_VCN_ARENA_UMA_128M), "UMA_128M") == 0);

    return 0;
}

static int test_machine_quirks_isolation(void) {
    CHECK(phx_machine_quirk_count() >= 1u);

    phx_machine_identity_t id;
    phx_machine_quirk_t q;
    phx_panel_mm_t mm;

    /* 1. ThinkBook 16 G6+ AHP via PCI subsystem (OpenCore SMBIOS spoofed) */
    memset(&id, 0, sizeof(id));
    strcpy(id.board_vendor, "Acidanthera");
    strcpy(id.board_product, "MacBookPro16,1");
    id.pci_subsys_vendor = PHX_SUBSYS_VENDOR_LENOVO;
    id.pci_subsys_device = PHX_SUBSYS_DEV_THINKBOOK_16_G6_AHP;
    id.edid_manufacturer = PHX_EDID_VENDOR_CSOT;
    id.edid_product_id = PHX_EDID_PRODUCT_MNG007DA1_J;

    CHECK(phx_machine_quirk_match(&id, &q));
    CHECK(q.id == NULLARC_QUIRK_THINKBOOK_16_G6_PLUS_AHP);
    CHECK(q.ec_stapm_cliff_watts == 50u);
    CHECK(q.recommended_cppc_max == 160);
    CHECK(q.recommended_cppc_epp == 160u);
    CHECK(q.panel_edid_override_mm.width_mm == 344u && q.panel_edid_override_mm.height_mm == 215u);

    /* When real EDID provides valid mm, NEVER override it */
    CHECK(!phx_machine_quirk_resolve_panel_mm(&q, PHX_EDID_VENDOR_CSOT,
                                              PHX_EDID_PRODUCT_MNG007DA1_J, 344u, 215u, &mm));
    CHECK(mm.width_mm == 344u && mm.height_mm == 215u);

    /* When external monitor connected on ThinkBook provides valid mm, trust EDID */
    CHECK(!phx_machine_quirk_resolve_panel_mm(&q, 0x10ACu, 0x4123u, 597u, 336u, &mm));
    CHECK(mm.width_mm == 597u && mm.height_mm == 336u);

    /* When CSOT MNG007DA1-J lacks EDID mm (0x0), apply 344x215 fallback (both 0x0e6f & 0x0e14 alias) */
    CHECK(phx_machine_quirk_resolve_panel_mm(&q, PHX_EDID_VENDOR_CSOT,
                                             PHX_EDID_PRODUCT_MNG007DA1_J, 0u, 0u, &mm));
    CHECK(mm.width_mm == 344u && mm.height_mm == 215u);

    CHECK(phx_machine_quirk_resolve_panel_mm(&q, PHX_EDID_VENDOR_CSOT_LEGACY_ALIAS,
                                             PHX_EDID_PRODUCT_MNG007DA1_J, 0u, 0u, &mm));
    CHECK(mm.width_mm == 344u && mm.height_mm == 215u);

    /* When a DIFFERENT panel on ThinkBook lacks EDID mm (0x0), do NOT apply CSOT 344x215 */
    CHECK(!phx_machine_quirk_resolve_panel_mm(&q, 0x10ACu, 0x9999u, 0u, 0u, &mm));
    CHECK(mm.width_mm == 0u && mm.height_mm == 0u);

    /* 2. ThinkBook via unspoofed DMI vendor + product */
    memset(&id, 0, sizeof(id));
    strcpy(id.board_vendor, "LENOVO");
    strcpy(id.board_product, "ThinkBook 16 G6+ AHP");
    CHECK(phx_machine_quirk_match(&id, &q));
    CHECK(q.id == NULLARC_QUIRK_THINKBOOK_16_G6_PLUS_AHP);

    /* 3. Generic fallback on unrelated machine (e.g. ASUS / Firebat / Desktop) */
    memset(&id, 0, sizeof(id));
    strcpy(id.board_vendor, "ASUSTeK COMPUTER INC.");
    strcpy(id.board_product, "ROG Ally / Desktop");
    id.pci_subsys_vendor = 0x1043u;
    id.pci_subsys_device = 0x1234u;
    CHECK(!phx_machine_quirk_match(&id, &q));
    CHECK(q.id == NULLARC_QUIRK_GENERIC);
    CHECK(q.flags == 0u);
    CHECK(q.ec_stapm_cliff_watts == 0u);
    CHECK(q.recommended_cppc_max == -2);
    CHECK(q.recommended_cppc_epp == 128u);
    CHECK(q.panel_edid_override_mm.width_mm == 0u && q.panel_edid_override_mm.height_mm == 0u);

    /* Generic quirk never overrides even if EDID is 0x0 */
    CHECK(!phx_machine_quirk_resolve_panel_mm(&q, PHX_EDID_VENDOR_CSOT,
                                              PHX_EDID_PRODUCT_MNG007DA1_J, 0u, 0u, &mm));
    CHECK(mm.width_mm == 0u && mm.height_mm == 0u);

    /* NULL identity returns generic safely */
    CHECK(!phx_machine_quirk_match(NULL, &q));
    CHECK(q.id == NULLARC_QUIRK_GENERIC);
    CHECK(strcmp(phx_quirk_id_name(NULLARC_QUIRK_GENERIC), "NULLARC_QUIRK_GENERIC") == 0);

    return 0;
}

int main(void) {
    if (test_hw_profiles_catalog() != 0) return 1;
    if (test_ip_discovery_override() != 0) return 1;
    if (test_vram_policy_apu_matrix() != 0) return 1;
    if (test_vram_policy_dgpu_and_guards() != 0) return 1;
    if (test_machine_quirks_isolation() != 0) return 1;

    printf("test_hw_generalization: PASS (%u checks)\n", g_checks);
    return 0;
}
