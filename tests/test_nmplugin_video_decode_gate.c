#include <stdio.h>
#include <string.h>

#include "../src/nmplugin/nvmtl_video_decode_gate.h"

static int failures;

static void expect(const char *name, int actual, int expected)
{
    if (actual != expected) {
        fprintf(stderr, "FAIL %s: got %d, expected %d\n", name, actual, expected);
        failures++;
    }
}

int main(void)
{
    expect("AMD opt-in", nvmtl_nmxvt_registration_allowed(0x1002, "Zen", "1"), 1);
    expect("AMD decode service opt-in", nvmtl_nmxvt_registration_allowed(0x1002, "VTDecoderXPCService", "1"), 1);
    expect("off by default", nvmtl_nmxvt_registration_allowed(0x1002, "Zen", NULL), 0);
    expect("zero disables", nvmtl_nmxvt_registration_allowed(0x1002, "Zen", "0"), 0);
    expect("noncanonical opt-in refused", nvmtl_nmxvt_registration_allowed(0x1002, "Zen", "true"), 0);
    expect("WindowServer excluded", nvmtl_nmxvt_registration_allowed(0x1002, "WindowServer", "1"), 0);
    expect("NVIDIA excluded", nvmtl_nmxvt_registration_allowed(0x10de, "Zen", "1"), 0);
    expect("Intel excluded from AMD fork", nvmtl_nmxvt_registration_allowed(0x8086, "Zen", "1"), 0);
    expect("missing process refused", nvmtl_nmxvt_registration_allowed(0x1002, NULL, "1"), 0);

    /* Both original opt-in spellings resolve through nvmtl_vcnvt_opt_in: NVMTL_VCNVT (conf) and NMXVT (env). */
    expect("conf spelling accepted", nvmtl_vcnvt_opt_in("1", NULL) != NULL, 1);
    expect("legacy env spelling accepted", nvmtl_vcnvt_opt_in(NULL, "1") != NULL, 1);
    expect("conf spelling beats an off env spelling", nvmtl_vcnvt_opt_in("1", "0") != NULL, 1);
    expect("explicit off conf spelling disables legacy on", nvmtl_vcnvt_opt_in("0", "1") == NULL, 1);
    expect("unset is off", nvmtl_vcnvt_opt_in(NULL, NULL) == NULL, 1);
    expect("zero conf is off", nvmtl_vcnvt_opt_in("0", NULL) == NULL, 1);
    expect("noncanonical conf refused", nvmtl_vcnvt_opt_in("true", NULL) == NULL, 1);
    expect("noncanonical legacy refused", nvmtl_vcnvt_opt_in(NULL, "yes") == NULL, 1);
    expect("empty strings refused", nvmtl_vcnvt_opt_in("", "") == NULL, 1);

    /* Unified four-spelling gate: canonical NVMTL_VCNVT first, then legacy
     * NVMTL_VCN_VT, NMXVT, PHXVCNVT_REAL. First non-empty spelling decides. */
    expect("canonical enables", nvmtl_vcnvt_enabled("1", NULL, NULL, NULL) != NULL, 1);
    expect("NVMTL_VCN_VT enables", nvmtl_vcnvt_enabled(NULL, "1", NULL, NULL) != NULL, 1);
    expect("NMXVT enables", nvmtl_vcnvt_enabled(NULL, NULL, "1", NULL) != NULL, 1);
    expect("PHXVCNVT_REAL enables", nvmtl_vcnvt_enabled(NULL, NULL, NULL, "1") != NULL, 1);
    expect("canonical wins over legacy off", nvmtl_vcnvt_enabled("1", "0", "0", "0") != NULL, 1);
    expect("explicit canonical off disables all lower spellings",
           nvmtl_vcnvt_enabled("0", "1", "1", "1") == NULL, 1);
    expect("explicit NVMTL_VCN_VT off disables lower spellings",
           nvmtl_vcnvt_enabled(NULL, "0", "1", "1") == NULL, 1);
    expect("explicit NMXVT off disables PHXVCNVT_REAL",
           nvmtl_vcnvt_enabled(NULL, NULL, "0", "1") == NULL, 1);
    expect("explicit PHXVCNVT_REAL off stays off",
           nvmtl_vcnvt_enabled(NULL, NULL, NULL, "0") == NULL, 1);
    expect("all unset is off", nvmtl_vcnvt_enabled(NULL, NULL, NULL, NULL) == NULL, 1);
    expect("all empty is off", nvmtl_vcnvt_enabled("", "", "", "") == NULL, 1);
    expect("noncanonical first spelling refused without fallback",
           nvmtl_vcnvt_enabled("true", "1", "1", "1") == NULL, 1);

    /* The conf spelling reaches the same registration gate, including the WindowServer exclusion. */
    expect("conf spelling enables AMD registration",
           nvmtl_nmxvt_registration_allowed(0x1002, "QuickTime Player",
                                            nvmtl_vcnvt_opt_in("1", NULL)), 1);
    expect("conf spelling still excludes WindowServer",
           nvmtl_nmxvt_registration_allowed(0x1002, "WindowServer",
                                            nvmtl_vcnvt_opt_in("1", NULL)), 0);
    expect("legacy spelling enables AMD registration",
           nvmtl_nmxvt_registration_allowed(0x1002, "Zen",
                                            nvmtl_vcnvt_opt_in(NULL, "1")), 1);
    expect("canonical spelling enables AMD registration",
           nvmtl_nmxvt_registration_allowed(0x1002, "Zen",
                                            nvmtl_vcnvt_enabled("1", NULL, NULL, NULL)), 1);
    expect("legacy transport spelling enables AMD registration",
           nvmtl_nmxvt_registration_allowed(0x1002, "Zen",
                                            nvmtl_vcnvt_enabled(NULL, "1", NULL, NULL)), 1);
    expect("explicit canonical zero disables AMD registration",
           nvmtl_nmxvt_registration_allowed(0x1002, "Zen",
                                            nvmtl_vcnvt_enabled("0", "1", "1", "1")), 0);

    if (failures) return 1;
    puts("video decode registration gate: all cases passed");
    return 0;
}
