/* SPDX-License-Identifier: MIT OR GPL-2.0-only
 * phx_machine_quirks.c — Table-driven machine and display quirk registry.
 *
 * Pure C11, freestanding-friendly (no libc stdio/stdlib/string dependency required).
 */
#include "phx_machine_quirks.h"

static char ascii_tolower(char c) {
    if (c >= 'A' && c <= 'Z') {
        return (char)(c - 'A' + 'a');
    }
    return c;
}

static bool ascii_str_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    for (size_t i = 0; haystack[i] != '\0'; i++) {
        size_t j = 0;
        while (needle[j] != '\0' && haystack[i + j] != '\0' &&
               ascii_tolower(haystack[i + j]) == ascii_tolower(needle[j])) {
            j++;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

static bool is_csot_mng007_panel(uint16_t mfg, uint16_t prod) {
    if (prod != PHX_EDID_PRODUCT_MNG007DA1_J) {
        return false;
    }
    return mfg == PHX_EDID_VENDOR_CSOT || mfg == PHX_EDID_VENDOR_CSOT_LEGACY_ALIAS;
}

static const phx_machine_quirk_t kGenericQuirk = {
    .id = NULLARC_QUIRK_GENERIC,
    .flags = 0u,
    .profile_name = "Generic RDNA3/3.5 Host",
    .ec_stapm_cliff_watts = 0u,
    .recommended_cppc_max = -2,
    .recommended_cppc_epp = 128u,
    .min_safe_cppc_epp = 96u,
    .expected_edid_manufacturer = 0u,
    .expected_edid_product_id = 0u,
    .panel_edid_override_mm = {0u, 0u},
};

typedef struct phx_quirk_rule {
    const char *vendor_substr;    /* Optional case-insensitive board_vendor match */
    const char *product_substr;   /* Optional case-insensitive board_product match */
    uint16_t pci_subsys_vendor;   /* 0 = wildcard */
    uint16_t pci_subsys_device;   /* 0 = wildcard */
    bool require_panel_if_no_dmi; /* If SMBIOS is spoofed (OpenCore), require subsys or panel */
    phx_machine_quirk_t quirk;
} phx_quirk_rule_t;

static const phx_quirk_rule_t kQuirkTable[] = {
    {
        .vendor_substr = "LENOVO",
        .product_substr = "ThinkBook 16 G6",
        .pci_subsys_vendor = PHX_SUBSYS_VENDOR_LENOVO,
        .pci_subsys_device = PHX_SUBSYS_DEV_THINKBOOK_16_G6_AHP,
        .require_panel_if_no_dmi = false,
        .quirk = {
            .id = NULLARC_QUIRK_THINKBOOK_16_G6_PLUS_AHP,
            .flags = PHX_QUIRK_FLAG_EC_STAPM_CLIFF |
                     PHX_QUIRK_FLAG_PANEL_EDID_MM_FALLBACK |
                     PHX_QUIRK_FLAG_PANEL_EDID_FE_NAME |
                     PHX_QUIRK_FLAG_DML_2560X1600_120HZ |
                     PHX_QUIRK_FLAG_DYTC_EC_MANAGED,
            .profile_name = "Lenovo ThinkBook 16 G6+ AHP",
            .ec_stapm_cliff_watts = 50u,
            .recommended_cppc_max = 160,
            .recommended_cppc_epp = 160u,
            .min_safe_cppc_epp = 96u,
            .expected_edid_manufacturer = PHX_EDID_VENDOR_CSOT,
            .expected_edid_product_id = PHX_EDID_PRODUCT_MNG007DA1_J,
            .panel_edid_override_mm = {344u, 215u},
        },
    },
};

void phx_machine_quirk_get_generic(phx_machine_quirk_t *out) {
    if (!out) {
        return;
    }
    *out = kGenericQuirk;
}

static bool rule_matches(const phx_quirk_rule_t *r, const phx_machine_identity_t *id) {
    /* 1. Direct PCI subsystem vendor+device match (works even under OpenCore SMBIOS spoofing). */
    if (r->pci_subsys_vendor != 0u && r->pci_subsys_device != 0u &&
        id->pci_subsys_vendor == r->pci_subsys_vendor &&
        id->pci_subsys_device == r->pci_subsys_device) {
        if (!r->require_panel_if_no_dmi ||
            is_csot_mng007_panel(id->edid_manufacturer, id->edid_product_id)) {
            return true;
        }
    }

    /* 2. Exact DMI board vendor + product match (when unspoofed DMI is supplied). */
    if (r->vendor_substr && r->product_substr) {
        if (ascii_str_contains_ci(id->board_vendor, r->vendor_substr) &&
            ascii_str_contains_ci(id->board_product, r->product_substr)) {
            return true;
        }
    }

    return false;
}

bool phx_machine_quirk_match(const phx_machine_identity_t *id, phx_machine_quirk_t *out) {
    if (!out) {
        return false;
    }
    *out = kGenericQuirk;
    if (!id) {
        return false;
    }

    const size_t n = sizeof(kQuirkTable) / sizeof(kQuirkTable[0]);
    for (size_t i = 0; i < n; i++) {
        if (rule_matches(&kQuirkTable[i], id)) {
            *out = kQuirkTable[i].quirk;
            return true;
        }
    }

    return false;
}

bool phx_machine_quirk_resolve_panel_mm(const phx_machine_quirk_t *quirk,
                                        uint16_t edid_manufacturer, uint16_t edid_product_id,
                                        uint16_t edid_width_mm, uint16_t edid_height_mm,
                                        phx_panel_mm_t *out_mm) {
    if (!out_mm) {
        return false;
    }
    out_mm->width_mm = edid_width_mm;
    out_mm->height_mm = edid_height_mm;

    /* Always trust valid real EDID physical dimensions. */
    if (edid_width_mm > 0u && edid_height_mm > 0u) {
        return false;
    }

    if (!quirk || !(quirk->flags & PHX_QUIRK_FLAG_PANEL_EDID_MM_FALLBACK)) {
        return false;
    }
    if (quirk->panel_edid_override_mm.width_mm == 0u ||
        quirk->panel_edid_override_mm.height_mm == 0u) {
        return false;
    }

    /* Require exact panel identity match before applying fallback mm override. */
    bool panel_ok = false;
    if (quirk->id == NULLARC_QUIRK_THINKBOOK_16_G6_PLUS_AHP) {
        panel_ok = is_csot_mng007_panel(edid_manufacturer, edid_product_id);
    } else if (quirk->expected_edid_manufacturer != 0u &&
               edid_manufacturer == quirk->expected_edid_manufacturer &&
               edid_product_id == quirk->expected_edid_product_id) {
        panel_ok = true;
    }

    if (!panel_ok) {
        return false;
    }

    *out_mm = quirk->panel_edid_override_mm;
    return true;
}

size_t phx_machine_quirk_count(void) {
    return sizeof(kQuirkTable) / sizeof(kQuirkTable[0]);
}

const char *phx_quirk_id_name(phx_quirk_id_t id) {
    switch (id) {
    case NULLARC_QUIRK_THINKBOOK_16_G6_PLUS_AHP: return "NULLARC_QUIRK_THINKBOOK_16_G6_PLUS_AHP";
    case NULLARC_QUIRK_GENERIC:
    default:                                     return "NULLARC_QUIRK_GENERIC";
    }
}
