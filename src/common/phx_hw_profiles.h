/* SPDX-License-Identifier: MIT OR GPL-2.0-only
 * phx_hw_profiles.h — RDNA 3 / RDNA 3.5 PCI ID and IP Discovery hardware profile registry.
 *
 * Pure C11, kernel+userspace portable, zero external dependencies (stdint/stddef/stdbool only).
 * Unknown PCI vendor/device IDs fail closed unless an explicit override is requested.
 */
#ifndef PHX_HW_PROFILES_H
#define PHX_HW_PROFILES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PHX_PCI_VENDOR_AMD 0x1002u

/* Known RDNA 3 / RDNA 3.5 PCI device IDs (AMD vendor 0x1002). */
#define PHX_PCI_DEV_PHOENIX1      0x15bfu /* Radeon 780M / 760M / 740M (sub-SKU via rev/CU) */
#define PHX_PCI_DEV_PHOENIX2      0x15c8u /* Radeon 740M / 760M (Phoenix2 / Little Phoenix) */
#define PHX_PCI_DEV_HAWK_POINT    0x1900u /* Radeon 780M / 760M (Hawk Point refresh) */
#define PHX_PCI_DEV_HAWK_POINT_2  0x1901u /* Hawk Point 2 / Ryzen 8040U variant */
#define PHX_PCI_DEV_STRIX_POINT   0x150eu /* Radeon 890M / 880M (Strix Point, gfx1150) */
#define PHX_PCI_DEV_STRIX_HALO    0x1586u /* Radeon 8060S / 8050S (Strix Halo, gfx1151) */
#define PHX_PCI_DEV_KRACKAN_POINT 0x1114u /* Radeon 860M / 840M (Krackan Point, gfx1152) */
#define PHX_PCI_DEV_NAVI31        0x744cu /* Radeon RX 7900 XTX / XT / GRE (gfx1100) */
#define PHX_PCI_DEV_NAVI32        0x747eu /* Radeon RX 7800 XT / 7700 XT (gfx1101) */
#define PHX_PCI_DEV_NAVI33        0x7480u /* Radeon RX 7600 / 7600 XT / 7600M (gfx1102) */

/* Known revision sentinel when a revision is unspecified / wildcarded. */
#define PHX_PCI_REV_ANY 0xFFFFu

/* Known CU count sentinel when unknown. */
#define PHX_CU_COUNT_UNKNOWN 0u

typedef enum phx_hw_family {
    PHX_HW_FAMILY_UNKNOWN = 0,
    PHX_HW_FAMILY_PHOENIX1 = 1,
    PHX_HW_FAMILY_PHOENIX2 = 2,
    PHX_HW_FAMILY_HAWK_POINT = 3,
    PHX_HW_FAMILY_STRIX_POINT = 4,
    PHX_HW_FAMILY_STRIX_HALO = 5,
    PHX_HW_FAMILY_KRACKAN_POINT = 6,
    PHX_HW_FAMILY_NAVI31 = 7,
    PHX_HW_FAMILY_NAVI32 = 8,
    PHX_HW_FAMILY_NAVI33 = 9,
} phx_hw_family_t;

typedef enum phx_hw_support_tier {
    PHX_HW_TIER_UNSUPPORTED = 0, /* Unknown or explicitly rejected (fail closed) */
    PHX_HW_TIER_SUPPORTED = 1,   /* Verified live-capable baseline family */
    PHX_HW_TIER_EXPERIMENTAL = 2,/* Partial support / requires bring-up verification */
    PHX_HW_TIER_PLANNED = 3,     /* Cataloged for future enablement; not live-ready */
} phx_hw_support_tier_t;

/* Capability bitmask flags for phx_hw_profile_t.caps */
#define PHX_HW_CAP_WAVE32           (1u << 0) /* Native Wave32 compute execution */
#define PHX_HW_CAP_WAVE64           (1u << 1) /* Wave64 compute support */
#define PHX_HW_CAP_RAYTRACING       (1u << 2) /* Hardware RT intersection (BVH) */
#define PHX_HW_CAP_VCN_GPUVM        (1u << 3) /* VCN dynamic GPUVM page-table path */
#define PHX_HW_CAP_VCN_AV1_DEC      (1u << 4) /* VCN hardware AV1 decode */
#define PHX_HW_CAP_VCN_AV1_ENC      (1u << 5) /* VCN hardware AV1 encode */
#define PHX_HW_CAP_REBAR_CAPABLE    (1u << 6) /* PCIe Resizable BAR capable */
#define PHX_HW_CAP_GFXOFF           (1u << 7) /* GFXOFF idle power gating supported */
#define PHX_HW_CAP_IP_DISCOVERY     (1u << 8) /* Runtime IP Discovery table supported */
#define PHX_HW_CAP_DCN_DEEP_COLOR   (1u << 9) /* 10-bit SDR / deep color scanout */
#define PHX_HW_CAP_SMU13_MAILBOX    (1u << 10)/* SMU13 MP1 mailbox interface */
#define PHX_HW_CAP_SMU14_MAILBOX    (1u << 11)/* SMU14 MP1 mailbox interface */
#define PHX_HW_CAP_WMMA             (1u << 12)/* RDNA3+ Wave Matrix Multiply-Accumulate */

/* Packed IP block version (major.minor.rev). */
typedef struct phx_ip_version {
    uint8_t major;
    uint8_t minor;
    uint8_t rev;
    uint8_t reserved;
} phx_ip_version_t;

static inline phx_ip_version_t phx_ip_ver(uint8_t major, uint8_t minor, uint8_t rev) {
    phx_ip_version_t v = {major, minor, rev, 0u};
    return v;
}

static inline bool phx_ip_ver_valid(phx_ip_version_t v) {
    return v.major != 0u || v.minor != 0u || v.rev != 0u;
}

static inline bool phx_ip_ver_eq(phx_ip_version_t a, phx_ip_version_t b) {
    return a.major == b.major && a.minor == b.minor && a.rev == b.rev;
}

#define PHX_FW_SET_NAME_MAX 24u
#define PHX_HW_NAME_MAX     48u
#define PHX_GFX_TARGET_MAX  16u

typedef struct phx_fw_set {
    char gc[PHX_FW_SET_NAME_MAX];   /* e.g. "gc_11_0_1" */
    char psp[PHX_FW_SET_NAME_MAX];  /* e.g. "psp_13_0_4" */
    char sdma[PHX_FW_SET_NAME_MAX]; /* e.g. "sdma_6_0_1" */
    char vcn[PHX_FW_SET_NAME_MAX];  /* e.g. "vcn_4_0_2" */
    char dcn[PHX_FW_SET_NAME_MAX];  /* e.g. "dcn_3_1_4" */
    char smu[PHX_FW_SET_NAME_MAX];  /* e.g. "smu_13_0_4" or "" for APU ROM */
} phx_fw_set_t;

typedef struct phx_hw_profile {
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t rev_id;                /* Matched revision or PHX_PCI_REV_ANY */
    uint16_t reserved0;

    phx_hw_family_t family;
    phx_hw_support_tier_t support_tier;
    bool is_apu;
    bool ip_discovery_applied;
    uint8_t psp_mbox_base_idx;      /* MP0 segment base_idx (1 on PHX1, 0 on PHX2) */
    uint8_t smu_mbox_base_idx;      /* MP1 segment base_idx (1 on PHX1, 0 on PHX2) */

    char name[PHX_HW_NAME_MAX];           /* Human-readable SKU/family name */
    char gfx_target[PHX_GFX_TARGET_MAX];  /* LLVM/RADV target, e.g. "gfx1103" */

    /* Hardware IP block versions */
    phx_ip_version_t gfx_ip;
    phx_ip_version_t dcn_ip;
    phx_ip_version_t vcn_ip;
    phx_ip_version_t smu_ip;
    phx_ip_version_t psp_ip;
    phx_ip_version_t mmhub_ip;
    phx_ip_version_t sdma_ip;

    /* Compute & shader array geometry (static defaults, overridden by IP Discovery) */
    uint8_t num_se;
    uint8_t num_sa_per_se;
    uint8_t num_cu_per_sa;
    uint8_t num_rb_pipes;
    uint16_t cu_active_count;
    uint16_t pc_lines;              /* Parameter cache lines for GE_PC_ALLOC */

    /* Expected firmware set prefixes */
    phx_fw_set_t fw;

    /* Capability flags (PHX_HW_CAP_*) */
    uint32_t caps;
    uint32_t reserved1;
} phx_hw_profile_t;

/* Runtime IP Discovery override fields. Zeroed/unflagged fields leave static defaults intact. */
#define PHX_IP_DISC_HAS_GFX_IP      (1u << 0)
#define PHX_IP_DISC_HAS_DCN_IP      (1u << 1)
#define PHX_IP_DISC_HAS_VCN_IP      (1u << 2)
#define PHX_IP_DISC_HAS_SMU_IP      (1u << 3)
#define PHX_IP_DISC_HAS_PSP_IP      (1u << 4)
#define PHX_IP_DISC_HAS_MMHUB_IP    (1u << 5)
#define PHX_IP_DISC_HAS_SDMA_IP     (1u << 6)
#define PHX_IP_DISC_HAS_GEOMETRY    (1u << 7)
#define PHX_IP_DISC_HAS_CU_ACTIVE   (1u << 8)

typedef struct phx_ip_discovery_override {
    uint32_t flags;
    uint32_t reserved;
    phx_ip_version_t gfx_ip;
    phx_ip_version_t dcn_ip;
    phx_ip_version_t vcn_ip;
    phx_ip_version_t smu_ip;
    phx_ip_version_t psp_ip;
    phx_ip_version_t mmhub_ip;
    phx_ip_version_t sdma_ip;
    uint8_t num_se;
    uint8_t num_sa_per_se;
    uint8_t num_cu_per_sa;
    uint8_t num_rb_pipes;
    uint16_t cu_active_count;
    uint16_t reserved2;
} phx_ip_discovery_override_t;

/* Look up a hardware profile by PCI vendor/device ID, optional revision ID (or PHX_PCI_REV_ANY),
 * and optional discovered active CU count (or PHX_CU_COUNT_UNKNOWN).
 *
 * Returns true on an exact supported/experimental/planned match and writes *out.
 * Returns false and zero-initializes *out (tier = UNSUPPORTED) on unknown vendor/device IDs
 * or NULL output pointer (strict fail-closed).
 */
bool phx_hw_profile_lookup(uint16_t vendor_id, uint16_t device_id, uint16_t rev_id,
                           uint16_t cu_count_hint, phx_hw_profile_t *out);

/* Return the number of built-in PCI profile entries in the static registry. */
size_t phx_hw_profile_count(void);

/* Retrieve built-in profile entry by index (0 .. phx_hw_profile_count()-1). */
const phx_hw_profile_t *phx_hw_profile_at(size_t index);

/* Apply runtime IP Discovery overrides onto an existing profile.
 * Non-zero/flagged IP versions update the corresponding IP version and regenerate matching
 * firmware prefix strings (e.g. "gc_11_0_4", "vcn_4_0_5") where applicable.
 * Sub-SKU naming (e.g. 780M vs 760M vs 740M, 890M vs 880M) is refined if CU count is provided.
 *
 * Returns true if profile and disc were valid and applied; returns false without mutating
 * *profile on invalid input (NULL pointers or inconsistent/zero IP versions for flagged fields).
 */
bool phx_hw_profile_apply_ip_discovery(phx_hw_profile_t *profile,
                                       const phx_ip_discovery_override_t *disc);

/* Returns true if the profile may be admitted under default (fail-closed) or experimental policy. */
bool phx_hw_profile_is_admitted(const phx_hw_profile_t *profile, bool allow_experimental);

/* Return human-readable enum strings (never NULL). */
const char *phx_hw_family_name(phx_hw_family_t family);
const char *phx_hw_support_tier_name(phx_hw_support_tier_t tier);

#ifdef __cplusplus
}
#endif

#endif /* PHX_HW_PROFILES_H */
