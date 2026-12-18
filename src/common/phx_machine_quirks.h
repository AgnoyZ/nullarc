/* SPDX-License-Identifier: MIT OR GPL-2.0-only
 * phx_machine_quirks.h — Table-driven machine and display quirk registry.
 *
 * Pure C11, kernel+userspace portable, zero external dependencies.
 * Decouples chassis- and panel-specific workarounds (such as the ThinkBook 16 G6+ AHP
 * EC 50 W STAPM cliff and CSOT MNG007DA1-J EDID fallback) from core driver logic.
 * Unknown hosts always receive NULLARC_QUIRK_GENERIC with zero vendor EC hacks.
 */
#ifndef PHX_MACHINE_QUIRKS_H
#define PHX_MACHINE_QUIRKS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum phx_quirk_id {
    NULLARC_QUIRK_GENERIC = 0,
    NULLARC_QUIRK_THINKBOOK_16_G6_PLUS_AHP = 1,
} phx_quirk_id_t;

/* Quirk behavior bitmask flags */
#define PHX_QUIRK_FLAG_EC_STAPM_CLIFF        (1u << 0) /* EC chops STAPM on unconstrained boost */
#define PHX_QUIRK_FLAG_PANEL_EDID_MM_FALLBACK (1u << 1)/* Override 0x0 EDID mm only on exact panel */
#define PHX_QUIRK_FLAG_PANEL_EDID_FE_NAME    (1u << 2) /* Panel uses 0xFE string instead of 0xFC */
#define PHX_QUIRK_FLAG_DML_2560X1600_120HZ   (1u << 3) /* Panel has verified 2560x1600@120 DML plan */
#define PHX_QUIRK_FLAG_DYTC_EC_MANAGED       (1u << 4) /* Chassis uses Lenovo DYTC/EC thermal loop */

/* Known sanitized hardware identifiers (no serials, UUIDs, or host paths). */
#define PHX_SUBSYS_VENDOR_LENOVO             0x17AAu
#define PHX_SUBSYS_DEV_THINKBOOK_16_G6_AHP   0x3801u

/* CSOT MNG007DA1-J EDID vendor/product IDs.
 * Live EDID on the 16" 2560x1600 panel reports vendor 0x0e6f ("CSO") / product 0x1615.
 * Note: 0x0e14 is also tracked as an alias key for legacy reference matching.
 */
#define PHX_EDID_VENDOR_CSOT                 0x0E6Fu
#define PHX_EDID_VENDOR_CSOT_LEGACY_ALIAS    0x0E14u
#define PHX_EDID_PRODUCT_MNG007DA1_J         0x1615u

#define PHX_QUIRK_STR_MAX 64u

/* Sanitized DMI/ACPI/IOReg input identity used for matching. */
typedef struct phx_machine_identity {
    char board_vendor[PHX_QUIRK_STR_MAX];  /* e.g. "LENOVO" (empty if unknown/spoofed) */
    char board_product[PHX_QUIRK_STR_MAX]; /* e.g. "LNVNB161216" or "ThinkBook 16 G6+ AHP" */
    uint16_t edid_manufacturer;            /* EDID bytes 8..9 (0 if unavailable) */
    uint16_t edid_product_id;              /* EDID bytes 10..11 LE (0 if unavailable) */
    uint16_t pci_subsys_vendor;            /* GPU PCI subsystem vendor ID (0 if unavailable) */
    uint16_t pci_subsys_device;            /* GPU PCI subsystem device ID (0 if unavailable) */
} phx_machine_identity_t;

typedef struct phx_panel_mm {
    uint16_t width_mm;
    uint16_t height_mm;
} phx_panel_mm_t;

typedef struct phx_machine_quirk {
    phx_quirk_id_t id;
    uint32_t flags;
    char profile_name[PHX_QUIRK_STR_MAX];

    /* Power / EC / CPPC recommendations (0 or -2 = no chassis-specific override). */
    uint16_t ec_stapm_cliff_watts;         /* 0 = none; 50 on ThinkBook 16 G6+ AHP */
    int16_t recommended_cppc_max;          /* -2 = CPU highest default; 160 on ThinkBook */
    uint8_t recommended_cppc_epp;          /* 128 = generic safe default; 160 on ThinkBook */
    uint8_t min_safe_cppc_epp;             /* 96 = floor below which APU throttler may trip */

    /* Panel physical size fallback (applied ONLY if real EDID mm is 0x0 and panel matches). */
    uint16_t expected_edid_manufacturer;   /* 0 = any / no panel override */
    uint16_t expected_edid_product_id;     /* 0 = any / no panel override */
    phx_panel_mm_t panel_edid_override_mm; /* {0, 0} on generic; {344, 215} on CSOT MNG007DA1-J */
} phx_machine_quirk_t;

/* Match a sanitized machine identity against the quirk table.
 * Always writes a valid profile to *out (NULLARC_QUIRK_GENERIC when no specific entry matches).
 * Returns true if a specific vendor/machine quirk matched, false if generic fallback was used.
 */
bool phx_machine_quirk_match(const phx_machine_identity_t *id, phx_machine_quirk_t *out);

/* Return the generic fallback profile (zero vendor EC hacks, CPPC_EPP=128, no panel override). */
void phx_machine_quirk_get_generic(phx_machine_quirk_t *out);

/* Resolve effective panel physical size in millimetres.
 * Always trusts valid non-zero EDID dimensions (edid_width_mm > 0 && edid_height_mm > 0).
 * Only falls back to quirk->panel_edid_override_mm when EDID mm is missing (0) AND the
 * PHX_QUIRK_FLAG_PANEL_EDID_MM_FALLBACK flag is set AND the connected panel's EDID vendor/product
 * matches the quirk's expected panel (or its documented alias).
 *
 * Returns true if the override fallback was applied; false if real EDID (or 0x0) was kept.
 */
bool phx_machine_quirk_resolve_panel_mm(const phx_machine_quirk_t *quirk,
                                        uint16_t edid_manufacturer, uint16_t edid_product_id,
                                        uint16_t edid_width_mm, uint16_t edid_height_mm,
                                        phx_panel_mm_t *out_mm);

/* Return total number of specific (non-generic) quirk entries in the registry. */
size_t phx_machine_quirk_count(void);

/* Return human-readable enum name (never NULL). */
const char *phx_quirk_id_name(phx_quirk_id_t id);

#ifdef __cplusplus
}
#endif

#endif /* PHX_MACHINE_QUIRKS_H */
