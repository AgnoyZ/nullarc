#ifndef NVMTL_VIDEO_DECODE_GATE_H
#define NVMTL_VIDEO_DECODE_GATE_H

#include <stdint.h>
#include <string.h>

// The opt-in has two spellings so the conf can carry it and old notes keep working:
//   NVMTL_VCNVT=1  in nvrm610.conf (the loader only accepts NVMTL_/NVK_/NVRM_ keys), or
//   NMXVT=1        in the environment (the NullMoth reference spelling).
// Anything other than the exact string "1" is off; unset is off.
static inline const char *nvmtl_vcnvt_opt_in(const char *conf_value, const char *legacy_value)
{
    if (conf_value && strcmp(conf_value, "1") == 0) return conf_value;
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
