/* SPDX-License-Identifier: MIT OR GPL-2.0-only
 * phx_hw_profiles.c — RDNA 3 / RDNA 3.5 PCI ID and IP Discovery hardware profile registry.
 *
 * Pure C11, freestanding-friendly (no libc stdio/stdlib/string dependency required).
 */
#include "phx_hw_profiles.h"

static void phx_memzero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) {
        p[i] = 0u;
    }
}

static void phx_strlcpy(char *dst, const char *src, size_t dst_size) {
    if (!dst || dst_size == 0u) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (i + 1u < dst_size && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static size_t phx_append_u8(char *dst, size_t pos, size_t dst_size, uint8_t val) {
    char tmp[3];
    size_t len = 0;
    if (val == 0u) {
        tmp[len++] = '0';
    } else {
        uint8_t v = val;
        while (v > 0u) {
            tmp[len++] = (char)('0' + (v % 10u));
            v = (uint8_t)(v / 10u);
        }
    }
    while (len > 0u && pos + 1u < dst_size) {
        dst[pos++] = tmp[--len];
    }
    if (dst_size > 0u) {
        dst[pos < dst_size ? pos : dst_size - 1u] = '\0';
    }
    return pos;
}

static void phx_format_fw_prefix(char *dst, size_t dst_size, const char *prefix,
                                 phx_ip_version_t ver) {
    if (!dst || dst_size == 0u) {
        return;
    }
    if (!prefix || prefix[0] == '\0' || !phx_ip_ver_valid(ver)) {
        dst[0] = '\0';
        return;
    }
    size_t pos = 0;
    while (prefix[pos] != '\0' && pos + 1u < dst_size) {
        dst[pos] = prefix[pos];
        pos++;
    }
    if (pos + 1u < dst_size) dst[pos++] = '_';
    pos = phx_append_u8(dst, pos, dst_size, ver.major);
    if (pos + 1u < dst_size) dst[pos++] = '_';
    pos = phx_append_u8(dst, pos, dst_size, ver.minor);
    if (pos + 1u < dst_size) dst[pos++] = '_';
    (void)phx_append_u8(dst, pos, dst_size, ver.rev);
}

static const uint32_t kCapsRdna3ApuBase =
    PHX_HW_CAP_WAVE32 | PHX_HW_CAP_WAVE64 | PHX_HW_CAP_RAYTRACING |
    PHX_HW_CAP_VCN_GPUVM | PHX_HW_CAP_VCN_AV1_DEC | PHX_HW_CAP_VCN_AV1_ENC |
    PHX_HW_CAP_GFXOFF | PHX_HW_CAP_IP_DISCOVERY | PHX_HW_CAP_DCN_DEEP_COLOR |
    PHX_HW_CAP_SMU13_MAILBOX | PHX_HW_CAP_WMMA;

static const uint32_t kCapsRdna35ApuBase =
    PHX_HW_CAP_WAVE32 | PHX_HW_CAP_WAVE64 | PHX_HW_CAP_RAYTRACING |
    PHX_HW_CAP_VCN_GPUVM | PHX_HW_CAP_VCN_AV1_DEC | PHX_HW_CAP_VCN_AV1_ENC |
    PHX_HW_CAP_GFXOFF | PHX_HW_CAP_IP_DISCOVERY | PHX_HW_CAP_DCN_DEEP_COLOR |
    PHX_HW_CAP_SMU14_MAILBOX | PHX_HW_CAP_WMMA;

static const uint32_t kCapsRdna3DgpuBase =
    PHX_HW_CAP_WAVE32 | PHX_HW_CAP_WAVE64 | PHX_HW_CAP_RAYTRACING |
    PHX_HW_CAP_VCN_GPUVM | PHX_HW_CAP_VCN_AV1_DEC | PHX_HW_CAP_VCN_AV1_ENC |
    PHX_HW_CAP_REBAR_CAPABLE | PHX_HW_CAP_GFXOFF | PHX_HW_CAP_IP_DISCOVERY |
    PHX_HW_CAP_DCN_DEEP_COLOR | PHX_HW_CAP_SMU13_MAILBOX | PHX_HW_CAP_WMMA;

static const phx_hw_profile_t kHwProfiles[] = {
    /* Phoenix1 (0x15bf): Radeon 780M / 760M (rev/CU differentiated) */
    {
        .vendor_id = PHX_PCI_VENDOR_AMD,
        .device_id = PHX_PCI_DEV_PHOENIX1,
        .rev_id = PHX_PCI_REV_ANY,
        .family = PHX_HW_FAMILY_PHOENIX1,
        .support_tier = PHX_HW_TIER_SUPPORTED,
        .is_apu = true,
        .ip_discovery_applied = false,
        .psp_mbox_base_idx = 1u,
        .smu_mbox_base_idx = 1u,
        .name = "AMD Radeon 780M Graphics (Phoenix1)",
        .gfx_target = "gfx1103",
        .gfx_ip = {11u, 0u, 1u, 0u},
        .dcn_ip = {3u, 1u, 4u, 0u},
        .vcn_ip = {4u, 0u, 2u, 0u},
        .smu_ip = {13u, 0u, 4u, 0u},
        .psp_ip = {13u, 0u, 4u, 0u},
        .mmhub_ip = {3u, 0u, 1u, 0u},
        .sdma_ip = {6u, 0u, 1u, 0u},
        .num_se = 1u,
        .num_sa_per_se = 2u,
        .num_cu_per_sa = 6u,
        .num_rb_pipes = 4u,
        .cu_active_count = 12u,
        .pc_lines = 1024u,
        .fw = {
            .gc = "gc_11_0_1",
            .psp = "psp_13_0_4",
            .sdma = "sdma_6_0_1",
            .vcn = "vcn_4_0_2",
            .dcn = "dcn_3_1_4",
            .smu = "smu_13_0_4",
        },
        .caps = kCapsRdna3ApuBase,
    },
    /* Hawk Point (0x1900): Radeon 780M / 760M (8845H / 8840HS / 8640HS) */
    {
        .vendor_id = PHX_PCI_VENDOR_AMD,
        .device_id = PHX_PCI_DEV_HAWK_POINT,
        .rev_id = PHX_PCI_REV_ANY,
        .family = PHX_HW_FAMILY_HAWK_POINT,
        .support_tier = PHX_HW_TIER_SUPPORTED,
        .is_apu = true,
        .ip_discovery_applied = false,
        .psp_mbox_base_idx = 1u,
        .smu_mbox_base_idx = 1u,
        .name = "AMD Radeon 780M Graphics (Hawk Point)",
        .gfx_target = "gfx1103",
        .gfx_ip = {11u, 0u, 1u, 0u},
        .dcn_ip = {3u, 1u, 4u, 0u},
        .vcn_ip = {4u, 0u, 2u, 0u},
        .smu_ip = {13u, 0u, 4u, 0u},
        .psp_ip = {13u, 0u, 4u, 0u},
        .mmhub_ip = {3u, 0u, 1u, 0u},
        .sdma_ip = {6u, 0u, 1u, 0u},
        .num_se = 1u,
        .num_sa_per_se = 2u,
        .num_cu_per_sa = 6u,
        .num_rb_pipes = 4u,
        .cu_active_count = 12u,
        .pc_lines = 1024u,
        .fw = {
            .gc = "gc_11_0_1",
            .psp = "psp_13_0_4",
            .sdma = "sdma_6_0_1",
            .vcn = "vcn_4_0_2",
            .dcn = "dcn_3_1_4",
            .smu = "smu_13_0_4",
        },
        .caps = kCapsRdna3ApuBase,
    },
    /* Phoenix2 / Little Phoenix (0x15c8): Radeon 740M (4 CU default) */
    {
        .vendor_id = PHX_PCI_VENDOR_AMD,
        .device_id = PHX_PCI_DEV_PHOENIX2,
        .rev_id = PHX_PCI_REV_ANY,
        .family = PHX_HW_FAMILY_PHOENIX2,
        .support_tier = PHX_HW_TIER_EXPERIMENTAL,
        .is_apu = true,
        .ip_discovery_applied = false,
        .psp_mbox_base_idx = 0u,
        .smu_mbox_base_idx = 0u,
        .name = "AMD Radeon 740M Graphics (Phoenix2)",
        .gfx_target = "gfx1103",
        .gfx_ip = {11u, 0u, 4u, 0u},
        .dcn_ip = {3u, 1u, 4u, 0u},
        .vcn_ip = {4u, 0u, 2u, 0u},
        .smu_ip = {13u, 0u, 11u, 0u},
        .psp_ip = {13u, 0u, 11u, 0u},
        .mmhub_ip = {3u, 0u, 1u, 0u},
        .sdma_ip = {6u, 0u, 1u, 0u},
        .num_se = 1u,
        .num_sa_per_se = 2u,
        .num_cu_per_sa = 4u,
        .num_rb_pipes = 2u,
        .cu_active_count = 4u,
        .pc_lines = 1024u,
        .fw = {
            .gc = "gc_11_0_4",
            .psp = "psp_13_0_11",
            .sdma = "sdma_6_0_1",
            .vcn = "vcn_4_0_2",
            .dcn = "dcn_3_1_4",
            .smu = "smu_13_0_11",
        },
        .caps = kCapsRdna3ApuBase,
    },
    /* Hawk Point 2 (0x1901): Radeon 740M/760M variant */
    {
        .vendor_id = PHX_PCI_VENDOR_AMD,
        .device_id = PHX_PCI_DEV_HAWK_POINT_2,
        .rev_id = PHX_PCI_REV_ANY,
        .family = PHX_HW_FAMILY_PHOENIX2,
        .support_tier = PHX_HW_TIER_EXPERIMENTAL,
        .is_apu = true,
        .ip_discovery_applied = false,
        .psp_mbox_base_idx = 0u,
        .smu_mbox_base_idx = 0u,
        .name = "AMD Radeon 740M Graphics (Hawk Point 2)",
        .gfx_target = "gfx1103",
        .gfx_ip = {11u, 0u, 4u, 0u},
        .dcn_ip = {3u, 1u, 4u, 0u},
        .vcn_ip = {4u, 0u, 2u, 0u},
        .smu_ip = {13u, 0u, 11u, 0u},
        .psp_ip = {13u, 0u, 11u, 0u},
        .mmhub_ip = {3u, 0u, 1u, 0u},
        .sdma_ip = {6u, 0u, 1u, 0u},
        .num_se = 1u,
        .num_sa_per_se = 2u,
        .num_cu_per_sa = 4u,
        .num_rb_pipes = 2u,
        .cu_active_count = 4u,
        .pc_lines = 1024u,
        .fw = {
            .gc = "gc_11_0_4",
            .psp = "psp_13_0_11",
            .sdma = "sdma_6_0_1",
            .vcn = "vcn_4_0_2",
            .dcn = "dcn_3_1_4",
            .smu = "smu_13_0_11",
        },
        .caps = kCapsRdna3ApuBase,
    },
    /* Strix Point (0x150e): Radeon 890M (16 CU) / 880M (12 CU) */
    {
        .vendor_id = PHX_PCI_VENDOR_AMD,
        .device_id = PHX_PCI_DEV_STRIX_POINT,
        .rev_id = PHX_PCI_REV_ANY,
        .family = PHX_HW_FAMILY_STRIX_POINT,
        .support_tier = PHX_HW_TIER_PLANNED,
        .is_apu = true,
        .ip_discovery_applied = false,
        .psp_mbox_base_idx = 0u,
        .smu_mbox_base_idx = 0u,
        .name = "AMD Radeon 890M Graphics (Strix Point)",
        .gfx_target = "gfx1150",
        .gfx_ip = {11u, 5u, 0u, 0u},
        .dcn_ip = {3u, 5u, 0u, 0u},
        .vcn_ip = {4u, 0u, 5u, 0u},
        .smu_ip = {14u, 0u, 0u, 0u},
        .psp_ip = {14u, 0u, 0u, 0u},
        .mmhub_ip = {3u, 3u, 0u, 0u},
        .sdma_ip = {6u, 1u, 0u, 0u},
        .num_se = 1u,
        .num_sa_per_se = 2u,
        .num_cu_per_sa = 8u,
        .num_rb_pipes = 4u,
        .cu_active_count = 16u,
        .pc_lines = 1024u,
        .fw = {
            .gc = "gc_11_5_0",
            .psp = "psp_14_0_0",
            .sdma = "sdma_6_1_0",
            .vcn = "vcn_4_0_5",
            .dcn = "dcn_3_5_0",
            .smu = "smu_14_0_0",
        },
        .caps = kCapsRdna35ApuBase,
    },
    /* Strix Halo (0x1586): Radeon 8060S (40 CU) / 8050S (32 CU) */
    {
        .vendor_id = PHX_PCI_VENDOR_AMD,
        .device_id = PHX_PCI_DEV_STRIX_HALO,
        .rev_id = PHX_PCI_REV_ANY,
        .family = PHX_HW_FAMILY_STRIX_HALO,
        .support_tier = PHX_HW_TIER_PLANNED,
        .is_apu = true,
        .ip_discovery_applied = false,
        .psp_mbox_base_idx = 0u,
        .smu_mbox_base_idx = 0u,
        .name = "AMD Radeon 8060S Graphics (Strix Halo)",
        .gfx_target = "gfx1151",
        .gfx_ip = {11u, 5u, 1u, 0u},
        .dcn_ip = {3u, 5u, 1u, 0u},
        .vcn_ip = {4u, 0u, 5u, 0u},
        .smu_ip = {14u, 0u, 0u, 0u},
        .psp_ip = {14u, 0u, 4u, 0u},
        .mmhub_ip = {3u, 3u, 0u, 0u},
        .sdma_ip = {6u, 1u, 1u, 0u},
        .num_se = 2u,
        .num_sa_per_se = 2u,
        .num_cu_per_sa = 10u,
        .num_rb_pipes = 8u,
        .cu_active_count = 40u,
        .pc_lines = 1024u,
        .fw = {
            .gc = "gc_11_5_1",
            .psp = "psp_14_0_4",
            .sdma = "sdma_6_1_1",
            .vcn = "vcn_4_0_5",
            .dcn = "dcn_3_5_1",
            .smu = "smu_14_0_0",
        },
        .caps = kCapsRdna35ApuBase,
    },
    /* Krackan Point (0x1114): Radeon 860M (8 CU) / 840M (4 CU) */
    {
        .vendor_id = PHX_PCI_VENDOR_AMD,
        .device_id = PHX_PCI_DEV_KRACKAN_POINT,
        .rev_id = PHX_PCI_REV_ANY,
        .family = PHX_HW_FAMILY_KRACKAN_POINT,
        .support_tier = PHX_HW_TIER_PLANNED,
        .is_apu = true,
        .ip_discovery_applied = false,
        .psp_mbox_base_idx = 0u,
        .smu_mbox_base_idx = 0u,
        .name = "AMD Radeon 860M Graphics (Krackan Point)",
        .gfx_target = "gfx1152",
        .gfx_ip = {11u, 5u, 2u, 0u},
        .dcn_ip = {3u, 5u, 0u, 0u},
        .vcn_ip = {4u, 0u, 5u, 0u},
        .smu_ip = {14u, 0u, 1u, 0u},
        .psp_ip = {14u, 0u, 1u, 0u},
        .mmhub_ip = {3u, 3u, 1u, 0u},
        .sdma_ip = {6u, 1u, 2u, 0u},
        .num_se = 1u,
        .num_sa_per_se = 2u,
        .num_cu_per_sa = 4u,
        .num_rb_pipes = 4u,
        .cu_active_count = 8u,
        .pc_lines = 1024u,
        .fw = {
            .gc = "gc_11_5_2",
            .psp = "psp_14_0_1",
            .sdma = "sdma_6_1_2",
            .vcn = "vcn_4_0_5",
            .dcn = "dcn_3_5_0",
            .smu = "smu_14_0_1",
        },
        .caps = kCapsRdna35ApuBase,
    },
    /* Navi 31 (0x744c): Radeon RX 7900 XTX / XT / GRE */
    {
        .vendor_id = PHX_PCI_VENDOR_AMD,
        .device_id = PHX_PCI_DEV_NAVI31,
        .rev_id = PHX_PCI_REV_ANY,
        .family = PHX_HW_FAMILY_NAVI31,
        .support_tier = PHX_HW_TIER_PLANNED,
        .is_apu = false,
        .ip_discovery_applied = false,
        .psp_mbox_base_idx = 0u,
        .smu_mbox_base_idx = 0u,
        .name = "AMD Radeon RX 7900 XTX (Navi 31)",
        .gfx_target = "gfx1100",
        .gfx_ip = {11u, 0u, 0u, 0u},
        .dcn_ip = {3u, 2u, 0u, 0u},
        .vcn_ip = {4u, 0u, 0u, 0u},
        .smu_ip = {13u, 0u, 0u, 0u},
        .psp_ip = {13u, 0u, 0u, 0u},
        .mmhub_ip = {3u, 0u, 0u, 0u},
        .sdma_ip = {6u, 0u, 0u, 0u},
        .num_se = 6u,
        .num_sa_per_se = 2u,
        .num_cu_per_sa = 8u,
        .num_rb_pipes = 24u,
        .cu_active_count = 96u,
        .pc_lines = 4096u,
        .fw = {
            .gc = "gc_11_0_0",
            .psp = "psp_13_0_0",
            .sdma = "sdma_6_0_0",
            .vcn = "vcn_4_0_0",
            .dcn = "dcn_3_2_0",
            .smu = "smu_13_0_0",
        },
        .caps = kCapsRdna3DgpuBase,
    },
    /* Navi 32 (0x747e): Radeon RX 7800 XT / 7700 XT */
    {
        .vendor_id = PHX_PCI_VENDOR_AMD,
        .device_id = PHX_PCI_DEV_NAVI32,
        .rev_id = PHX_PCI_REV_ANY,
        .family = PHX_HW_FAMILY_NAVI32,
        .support_tier = PHX_HW_TIER_PLANNED,
        .is_apu = false,
        .ip_discovery_applied = false,
        .psp_mbox_base_idx = 0u,
        .smu_mbox_base_idx = 0u,
        .name = "AMD Radeon RX 7800 XT (Navi 32)",
        .gfx_target = "gfx1101",
        .gfx_ip = {11u, 0u, 3u, 0u},
        .dcn_ip = {3u, 2u, 0u, 0u},
        .vcn_ip = {4u, 0u, 0u, 0u},
        .smu_ip = {13u, 0u, 10u, 0u},
        .psp_ip = {13u, 0u, 10u, 0u},
        .mmhub_ip = {3u, 0u, 0u, 0u},
        .sdma_ip = {6u, 0u, 3u, 0u},
        .num_se = 3u,
        .num_sa_per_se = 2u,
        .num_cu_per_sa = 10u,
        .num_rb_pipes = 16u,
        .cu_active_count = 60u,
        .pc_lines = 2048u,
        .fw = {
            .gc = "gc_11_0_3",
            .psp = "psp_13_0_10",
            .sdma = "sdma_6_0_3",
            .vcn = "vcn_4_0_0",
            .dcn = "dcn_3_2_0",
            .smu = "smu_13_0_10",
        },
        .caps = kCapsRdna3DgpuBase,
    },
    /* Navi 33 (0x7480): Radeon RX 7600 / 7600 XT / 7600M */
    {
        .vendor_id = PHX_PCI_VENDOR_AMD,
        .device_id = PHX_PCI_DEV_NAVI33,
        .rev_id = PHX_PCI_REV_ANY,
        .family = PHX_HW_FAMILY_NAVI33,
        .support_tier = PHX_HW_TIER_PLANNED,
        .is_apu = false,
        .ip_discovery_applied = false,
        .psp_mbox_base_idx = 0u,
        .smu_mbox_base_idx = 0u,
        .name = "AMD Radeon RX 7600 (Navi 33)",
        .gfx_target = "gfx1102",
        .gfx_ip = {11u, 0u, 2u, 0u},
        .dcn_ip = {3u, 2u, 1u, 0u},
        .vcn_ip = {4u, 0u, 4u, 0u},
        .smu_ip = {13u, 0u, 7u, 0u},
        .psp_ip = {13u, 0u, 7u, 0u},
        .mmhub_ip = {3u, 0u, 2u, 0u},
        .sdma_ip = {6u, 0u, 2u, 0u},
        .num_se = 2u,
        .num_sa_per_se = 2u,
        .num_cu_per_sa = 8u,
        .num_rb_pipes = 8u,
        .cu_active_count = 32u,
        .pc_lines = 1024u,
        .fw = {
            .gc = "gc_11_0_2",
            .psp = "psp_13_0_7",
            .sdma = "sdma_6_0_2",
            .vcn = "vcn_4_0_4",
            .dcn = "dcn_3_2_1",
            .smu = "smu_13_0_7",
        },
        .caps = kCapsRdna3DgpuBase,
    },
};

static void phx_refine_subsku(phx_hw_profile_t *p, uint16_t rev_id, uint16_t cu_count) {
    if (!p) {
        return;
    }
    if (p->device_id == PHX_PCI_DEV_PHOENIX1 || p->device_id == PHX_PCI_DEV_HAWK_POINT) {
        const bool is_hawk = (p->device_id == PHX_PCI_DEV_HAWK_POINT);
        bool is_760m = false;
        bool is_740m = false;

        if (cu_count != PHX_CU_COUNT_UNKNOWN) {
            if (cu_count <= 4u) {
                is_740m = true;
            } else if (cu_count <= 8u) {
                is_760m = true;
            }
            p->cu_active_count = cu_count;
        } else if (rev_id != PHX_PCI_REV_ANY) {
            /* Known 760M rev IDs on Phoenix1/Hawk Point (e.g. 0x05, 0x06, 0xc2, 0xc3, 0xca). */
            if (rev_id == 0x05u || rev_id == 0x06u || rev_id == 0xc2u ||
                rev_id == 0xc3u || rev_id == 0xcau || rev_id == 0xcbu) {
                is_760m = true;
            }
        }

        if (is_740m) {
            p->cu_active_count = (cu_count != PHX_CU_COUNT_UNKNOWN) ? cu_count : 4u;
            p->num_rb_pipes = 2u;
            phx_strlcpy(p->name,
                        is_hawk ? "AMD Radeon 740M Graphics (Hawk Point)"
                                : "AMD Radeon 740M Graphics (Phoenix1)",
                        sizeof(p->name));
        } else if (is_760m) {
            p->cu_active_count = (cu_count != PHX_CU_COUNT_UNKNOWN) ? cu_count : 8u;
            p->num_rb_pipes = 4u;
            phx_strlcpy(p->name,
                        is_hawk ? "AMD Radeon 760M Graphics (Hawk Point)"
                                : "AMD Radeon 760M Graphics (Phoenix1)",
                        sizeof(p->name));
        }
    } else if (p->device_id == PHX_PCI_DEV_STRIX_POINT && cu_count != PHX_CU_COUNT_UNKNOWN) {
        p->cu_active_count = cu_count;
        if (cu_count <= 12u) {
            phx_strlcpy(p->name, "AMD Radeon 880M Graphics (Strix Point)", sizeof(p->name));
        } else {
            phx_strlcpy(p->name, "AMD Radeon 890M Graphics (Strix Point)", sizeof(p->name));
        }
    } else if (p->device_id == PHX_PCI_DEV_NAVI31) {
        if (cu_count != PHX_CU_COUNT_UNKNOWN) {
            p->cu_active_count = cu_count;
            if (cu_count <= 80u) {
                phx_strlcpy(p->name, "AMD Radeon RX 7900 GRE (Navi 31)", sizeof(p->name));
            } else if (cu_count <= 84u) {
                phx_strlcpy(p->name, "AMD Radeon RX 7900 XT (Navi 31)", sizeof(p->name));
            } else {
                phx_strlcpy(p->name, "AMD Radeon RX 7900 XTX (Navi 31)", sizeof(p->name));
            }
        } else if (rev_id == 0xc9u || rev_id == 0xcau || rev_id == 0xccu) {
            p->cu_active_count = 84u;
            phx_strlcpy(p->name, "AMD Radeon RX 7900 XT (Navi 31)", sizeof(p->name));
        } else if (rev_id == 0xcfu) {
            p->cu_active_count = 80u;
            phx_strlcpy(p->name, "AMD Radeon RX 7900 GRE (Navi 31)", sizeof(p->name));
        }
    } else if (p->device_id == PHX_PCI_DEV_NAVI32) {
        if (cu_count != PHX_CU_COUNT_UNKNOWN) {
            p->cu_active_count = cu_count;
            if (cu_count <= 54u) {
                phx_strlcpy(p->name, "AMD Radeon RX 7700 XT (Navi 32)", sizeof(p->name));
            } else {
                phx_strlcpy(p->name, "AMD Radeon RX 7800 XT (Navi 32)", sizeof(p->name));
            }
        } else if (rev_id == 0xcfu) {
            p->cu_active_count = 54u;
            phx_strlcpy(p->name, "AMD Radeon RX 7700 XT (Navi 32)", sizeof(p->name));
        }
    } else if (p->device_id == PHX_PCI_DEV_NAVI33 && rev_id != PHX_PCI_REV_ANY) {
        if (rev_id == 0xc0u) {
            phx_strlcpy(p->name, "AMD Radeon RX 7600M XT (Navi 33)", sizeof(p->name));
        } else if (rev_id == 0xc3u) {
            p->cu_active_count = 28u;
            phx_strlcpy(p->name, "AMD Radeon RX 7600M (Navi 33)", sizeof(p->name));
        } else if (rev_id == 0xcfu) {
            phx_strlcpy(p->name, "AMD Radeon RX 7600 XT (Navi 33)", sizeof(p->name));
        }
    }
}

bool phx_hw_profile_lookup(uint16_t vendor_id, uint16_t device_id, uint16_t rev_id,
                           uint16_t cu_count_hint, phx_hw_profile_t *out) {
    if (!out) {
        return false;
    }
    phx_memzero(out, sizeof(*out));
    out->support_tier = PHX_HW_TIER_UNSUPPORTED;

    if (vendor_id != PHX_PCI_VENDOR_AMD) {
        return false;
    }

    const size_t n = sizeof(kHwProfiles) / sizeof(kHwProfiles[0]);
    for (size_t i = 0; i < n; i++) {
        if (kHwProfiles[i].device_id == device_id) {
            *out = kHwProfiles[i];
            out->rev_id = (rev_id == PHX_PCI_REV_ANY) ? PHX_PCI_REV_ANY : (rev_id & 0x00FFu);
            phx_refine_subsku(out, out->rev_id, cu_count_hint);
            return true;
        }
    }
    return false;
}

size_t phx_hw_profile_count(void) {
    return sizeof(kHwProfiles) / sizeof(kHwProfiles[0]);
}

const phx_hw_profile_t *phx_hw_profile_at(size_t index) {
    const size_t n = sizeof(kHwProfiles) / sizeof(kHwProfiles[0]);
    return (index < n) ? &kHwProfiles[index] : NULL;
}

bool phx_hw_profile_apply_ip_discovery(phx_hw_profile_t *profile,
                                       const phx_ip_discovery_override_t *disc) {
    if (!profile || !disc) {
        return false;
    }

    /* Validate all flagged entries before mutating profile (atomic failure). */
    if ((disc->flags & PHX_IP_DISC_HAS_GFX_IP) && !phx_ip_ver_valid(disc->gfx_ip)) return false;
    if ((disc->flags & PHX_IP_DISC_HAS_DCN_IP) && !phx_ip_ver_valid(disc->dcn_ip)) return false;
    if ((disc->flags & PHX_IP_DISC_HAS_VCN_IP) && !phx_ip_ver_valid(disc->vcn_ip)) return false;
    if ((disc->flags & PHX_IP_DISC_HAS_SMU_IP) && !phx_ip_ver_valid(disc->smu_ip)) return false;
    if ((disc->flags & PHX_IP_DISC_HAS_PSP_IP) && !phx_ip_ver_valid(disc->psp_ip)) return false;
    if ((disc->flags & PHX_IP_DISC_HAS_MMHUB_IP) && !phx_ip_ver_valid(disc->mmhub_ip)) return false;
    if ((disc->flags & PHX_IP_DISC_HAS_SDMA_IP) && !phx_ip_ver_valid(disc->sdma_ip)) return false;
    if ((disc->flags & PHX_IP_DISC_HAS_GEOMETRY) &&
        (disc->num_se == 0u || disc->num_sa_per_se == 0u || disc->num_cu_per_sa == 0u)) {
        return false;
    }
    if ((disc->flags & PHX_IP_DISC_HAS_CU_ACTIVE) && disc->cu_active_count == 0u) {
        return false;
    }

    if (disc->flags & PHX_IP_DISC_HAS_GFX_IP) {
        profile->gfx_ip = disc->gfx_ip;
        phx_format_fw_prefix(profile->fw.gc, sizeof(profile->fw.gc), "gc", disc->gfx_ip);
        if (disc->gfx_ip.major == 11u && disc->gfx_ip.minor == 0u && disc->gfx_ip.rev == 4u) {
            profile->psp_mbox_base_idx = 0u;
            profile->smu_mbox_base_idx = 0u;
        }
    }
    if (disc->flags & PHX_IP_DISC_HAS_DCN_IP) {
        profile->dcn_ip = disc->dcn_ip;
        phx_format_fw_prefix(profile->fw.dcn, sizeof(profile->fw.dcn), "dcn", disc->dcn_ip);
    }
    if (disc->flags & PHX_IP_DISC_HAS_VCN_IP) {
        profile->vcn_ip = disc->vcn_ip;
        phx_format_fw_prefix(profile->fw.vcn, sizeof(profile->fw.vcn), "vcn", disc->vcn_ip);
    }
    if (disc->flags & PHX_IP_DISC_HAS_SMU_IP) {
        profile->smu_ip = disc->smu_ip;
        phx_format_fw_prefix(profile->fw.smu, sizeof(profile->fw.smu), "smu", disc->smu_ip);
        if (disc->smu_ip.major >= 14u) {
            profile->caps &= ~PHX_HW_CAP_SMU13_MAILBOX;
            profile->caps |= PHX_HW_CAP_SMU14_MAILBOX;
        } else if (disc->smu_ip.major == 13u) {
            profile->caps &= ~PHX_HW_CAP_SMU14_MAILBOX;
            profile->caps |= PHX_HW_CAP_SMU13_MAILBOX;
            profile->smu_mbox_base_idx = (disc->smu_ip.minor == 0u && disc->smu_ip.rev == 4u) ? 1u : 0u;
        }
    }
    if (disc->flags & PHX_IP_DISC_HAS_PSP_IP) {
        profile->psp_ip = disc->psp_ip;
        phx_format_fw_prefix(profile->fw.psp, sizeof(profile->fw.psp), "psp", disc->psp_ip);
        if (disc->psp_ip.major == 13u) {
            profile->psp_mbox_base_idx = (disc->psp_ip.minor == 0u && disc->psp_ip.rev == 4u) ? 1u : 0u;
        }
    }
    if (disc->flags & PHX_IP_DISC_HAS_MMHUB_IP) {
        profile->mmhub_ip = disc->mmhub_ip;
    }
    if (disc->flags & PHX_IP_DISC_HAS_SDMA_IP) {
        profile->sdma_ip = disc->sdma_ip;
        phx_format_fw_prefix(profile->fw.sdma, sizeof(profile->fw.sdma), "sdma", disc->sdma_ip);
    }
    if (disc->flags & PHX_IP_DISC_HAS_GEOMETRY) {
        profile->num_se = disc->num_se;
        profile->num_sa_per_se = disc->num_sa_per_se;
        profile->num_cu_per_sa = disc->num_cu_per_sa;
        if (disc->num_rb_pipes > 0u) {
            profile->num_rb_pipes = disc->num_rb_pipes;
        }
    }
    if (disc->flags & PHX_IP_DISC_HAS_CU_ACTIVE) {
        phx_refine_subsku(profile, profile->rev_id, disc->cu_active_count);
    }

    profile->ip_discovery_applied = true;
    return true;
}

bool phx_hw_profile_is_admitted(const phx_hw_profile_t *profile, bool allow_experimental) {
    if (!profile) {
        return false;
    }
    if (profile->support_tier == PHX_HW_TIER_SUPPORTED) {
        return true;
    }
    if (allow_experimental && profile->support_tier == PHX_HW_TIER_EXPERIMENTAL) {
        return true;
    }
    return false;
}

const char *phx_hw_family_name(phx_hw_family_t family) {
    switch (family) {
    case PHX_HW_FAMILY_PHOENIX1:      return "phoenix1";
    case PHX_HW_FAMILY_PHOENIX2:      return "phoenix2";
    case PHX_HW_FAMILY_HAWK_POINT:    return "hawk_point";
    case PHX_HW_FAMILY_STRIX_POINT:   return "strix_point";
    case PHX_HW_FAMILY_STRIX_HALO:    return "strix_halo";
    case PHX_HW_FAMILY_KRACKAN_POINT: return "krackan_point";
    case PHX_HW_FAMILY_NAVI31:        return "navi31";
    case PHX_HW_FAMILY_NAVI32:        return "navi32";
    case PHX_HW_FAMILY_NAVI33:        return "navi33";
    case PHX_HW_FAMILY_UNKNOWN:
    default:                          return "unknown";
    }
}

const char *phx_hw_support_tier_name(phx_hw_support_tier_t tier) {
    switch (tier) {
    case PHX_HW_TIER_SUPPORTED:    return "SUPPORTED";
    case PHX_HW_TIER_EXPERIMENTAL: return "EXPERIMENTAL";
    case PHX_HW_TIER_PLANNED:      return "PLANNED";
    case PHX_HW_TIER_UNSUPPORTED:
    default:                       return "UNSUPPORTED";
    }
}
