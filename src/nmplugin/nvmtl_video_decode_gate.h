#ifndef NVMTL_VIDEO_DECODE_GATE_H
#define NVMTL_VIDEO_DECODE_GATE_H

#include <stdint.h>
#include <string.h>

// The opt-in has one canonical spelling and three legacy spellings so nvrm610.conf,
// the GUI video provider and the production VCN UserClient transport all agree:
//   NVMTL_VCNVT=1  in nvrm610.conf or the environment (canonical), or
//   NVMTL_VCN_VT=1 (legacy transport/conf spelling), or
//   NMXVT=1        in the environment (the NullMoth reference spelling), or
//   PHXVCNVT_REAL=1 (legacy libphxvcnvt/tool spelling).
// Precedence is canonical first, then the legacy spellings in that order.  The
// first non-empty value decides: exact "1" is on; "0" (or any other non-empty
// value) is an explicit off and does NOT fall through to a lower-priority
// spelling.  Unset/empty everywhere is off.
static inline const char *nvmtl_vcnvt_enabled(const char *canonical,
                                              const char *legacy_vcn_vt,
                                              const char *legacy_nmxvt,
                                              const char *legacy_phx)
{
    const char *const values[] = { canonical, legacy_vcn_vt, legacy_nmxvt, legacy_phx };
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        const char *value = values[i];
        if (!value || !value[0]) continue;
        return strcmp(value, "1") == 0 ? value : 0;
    }
    return 0;
}

/* Backwards-compatible two-argument form (canonical conf + NMXVT legacy). */
static inline const char *nvmtl_vcnvt_opt_in(const char *conf_value, const char *legacy_value)
{
    if (conf_value && conf_value[0] != '\0') {
        if (strcmp(conf_value, "1") == 0) return conf_value;
        return 0;
    }
    if (legacy_value && strcmp(legacy_value, "1") == 0) return legacy_value;
    return 0;
}

static inline int nvmtl_nmxvt_registration_allowed(uint16_t vendor_id,
                                                   const char *process_name,
                                                   const char *enable_value)
{
    return vendor_id == 0x1002 && process_name && strcmp(process_name, "WindowServer") != 0 &&
           enable_value && strcmp(enable_value, "1") == 0;
}

#endif
