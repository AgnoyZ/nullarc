// SPDX-License-Identifier: MIT
// phx_smc_math.h — the pure, OS-agnostic half of SMCPhxSensor.kext.
//
// Everything here is plain C++17 with no IOKit, no Lilu and no VirtualSMC: CPUID admission, the AMD
// k10temp SMN temperature decode, the AMD RAPL energy-counter decode, and the three AppleSMC wire
// encoders the plugin uses. tests/test_smcphx.cpp builds this header on the host under ASan+UBSan;
// the kext includes the same bytes, so a decode bug is caught before any hardware is involved.
//
// READ-ONLY BY CONSTRUCTION: this file has no writer. It decodes register values the kext already
// read; it cannot start an MSR write or an SMN data write even if a caller wanted one.
//
// Sources for the bit layouts (kept in sync with what the decoders below implement):
//   Linux drivers/hwmon/k10temp.c: F17H_M01H_REPORTED_TEMP_CTRL_OFFSET = 0x00059800,
//     read_tempreg_nb_f17(): `*temp = ((regval >> 21) & 0x7FF) * 125;` and, when
//     F17H_TEMP_ADJUST_MASK (1 << 19) is set, `*temp -= 49000;` (millidegrees).
//   Linux arch/x86/include/asm/msr-index.h: MSR_AMD_RAPL_POWER_UNIT = 0xC0010299,
//     MSR_AMD_CORE_ENERGY_STATUS = 0xC001029A, MSR_AMD_PKG_ENERGY_STATUS = 0xC001029B.
//     Energy in Joules is `delta / 2^esu` with `esu = (unit >> 8) & 0x1F`.
//   VirtualSMC 1.3.8 VirtualSMC/kern_vsmcapi.cpp: encodeSp() stores
//     `(value < 0 ? (mag | 0x8000) : mag)` after OSSwapInt16(), i.e. the two SMC_DATA bytes are
//     big-endian, and the scale is 2^(15 - integral) (sp78 -> 256, sp96 -> 64). encodeFlt() stores
//     the IEEE-754 bits in host order, which on x86_64 is little-endian on the wire.

#ifndef PHX_SMC_MATH_H
#define PHX_SMC_MATH_H

#include <stdint.h>

namespace phxsmc {

// ---- CPU admission -----------------------------------------------------------------------------

// CPUID leaf 0 vendor string "AuthenticAMD", as the three little-endian dwords it returns.
constexpr uint32_t kVendorAmdEbx = 0x68747541u;  // "Auth"
constexpr uint32_t kVendorAmdEdx = 0x69746e65u;  // "enti"
constexpr uint32_t kVendorAmdEcx = 0x444d4163u;  // "cAMD"

// The only effective family this plugin admits. Zen 3 (19h models 0x00..0x5F), Zen 4 (0x10..0x7F,
// including Phoenix 0x74, Hawk Point 0x75 and Phoenix 2 0x78) and the Zen 4 refresh all report it.
constexpr uint8_t kAdmittedFamily = 0x19;

enum class CpuVerdict : uint8_t {
    NotAmd,            // vendor is not AuthenticAMD: fail closed
    UnsupportedFamily, // AuthenticAMD, but not family 19h (Zen 3/4): fail closed
    Admitted,          // family 19h
};

struct CpuIdentity {
    bool authenticAmd;
    uint8_t baseFamily;
    uint8_t extFamily;
    uint8_t family;  // effective family: base + ext when base == 0xF
    uint8_t baseModel;
    uint8_t extModel;
    uint8_t model;    // effective model: (ext << 4) | base
    uint8_t stepping;
    CpuVerdict verdict;
    // The mobile APUs this work was verified against. Informational only: admission is by family,
    // so other Zen 3/4 parts are admitted and classified as `false` here.
    bool knownMobileApu;
};

// Decode CPUID leaf 0 (EBX/ECX/EDX vendor dwords) and leaf 1 EAX (stepping/family/model).
// Pure: no CPUID instruction is executed here.
inline CpuIdentity decodeCpuIdentity(uint32_t leaf0Ebx, uint32_t leaf0Ecx, uint32_t leaf0Edx,
                                     uint32_t leaf1Eax) {
    CpuIdentity id{};
    id.authenticAmd = leaf0Ebx == kVendorAmdEbx && leaf0Edx == kVendorAmdEdx &&
                      leaf0Ecx == kVendorAmdEcx;

    id.stepping = static_cast<uint8_t>(leaf1Eax & 0xFu);
    id.baseModel = static_cast<uint8_t>((leaf1Eax >> 4) & 0xFu);
    id.baseFamily = static_cast<uint8_t>((leaf1Eax >> 8) & 0xFu);
    id.extModel = static_cast<uint8_t>((leaf1Eax >> 16) & 0xFu);
    id.extFamily = static_cast<uint8_t>((leaf1Eax >> 20) & 0xFFu);

    id.family = id.baseFamily == 0xFu ? static_cast<uint8_t>(id.baseFamily + id.extFamily)
                                      : id.baseFamily;
    id.model = id.baseFamily == 0xFu ? static_cast<uint8_t>((id.extModel << 4) | id.baseModel)
                                     : id.baseModel;

    if (!id.authenticAmd)
        id.verdict = CpuVerdict::NotAmd;
    else if (id.family != kAdmittedFamily)
        id.verdict = CpuVerdict::UnsupportedFamily;
    else
        id.verdict = CpuVerdict::Admitted;

    // 0x74 = Phoenix, 0x75 = Hawk Point (Ryzen 7 8845H, the verified part), 0x78 = Phoenix 2.
    id.knownMobileApu = id.verdict == CpuVerdict::Admitted &&
                        (id.model == 0x74 || id.model == 0x75 || id.model == 0x78);
    return id;
}

inline bool cpuAdmitted(const CpuIdentity &id) {
    return id.verdict == CpuVerdict::Admitted;
}

// ---- k10temp: SMN 0x00059800 -------------------------------------------------------------------

constexpr uint32_t kK10TempSmnOffset = 0x00059800u;  // F17H_M01H_REPORTED_TEMP_CTRL_OFFSET
constexpr uint32_t kK10TempAdjustBit = 1u << 19;     // F17H_TEMP_ADJUST_MASK
constexpr int32_t kK10TempAdjustMilliC = 49000;      // the -49.0 C range adjust
constexpr int32_t kMinSaneMilliC = -40000;           // -40.0 C
constexpr int32_t kMaxSaneMilliC = 125000;           // 125.0 C

struct TempSample {
    bool valid;
    int32_t milliC;
};

// raw == 0 is an unpopulated register and raw == 0xFFFFFFFF is a failed config-space read (or a
// register the firmware never wrote); both are rejected rather than clamped, so a dead sample is
// never mistaken for a cold CPU.
inline TempSample decodeK10Temp(uint32_t raw) {
    TempSample s{false, 0};
    if (raw == 0u || raw == 0xFFFFFFFFu)
        return s;

    int32_t milliC = static_cast<int32_t>((raw >> 21) & 0x7FFu) * 125;
    if ((raw & kK10TempAdjustBit) != 0u)
        milliC -= kK10TempAdjustMilliC;
    if (milliC < kMinSaneMilliC)
        milliC = kMinSaneMilliC;
    if (milliC > kMaxSaneMilliC)
        milliC = kMaxSaneMilliC;

    s.valid = true;
    s.milliC = milliC;
    return s;
}

// ---- AMD RAPL energy -> power ------------------------------------------------------------------

constexpr uint32_t kMsrAmdRaplPowerUnit = 0xC0010299u;
constexpr uint32_t kMsrAmdCoreEnergyStatus = 0xC001029Au;
constexpr uint32_t kMsrAmdPkgEnergyStatus = 0xC001029Bu;

// A delta window outside these bounds is a scheduling artefact, not a load: a shorter one turns
// counter quantisation into a spike, a longer one smears a burst over an idle second.
constexpr uint64_t kMinPowerDeltaNs = 50000000ull;    // 50 ms
constexpr uint64_t kMaxPowerDeltaNs = 10000000000ull; // 10 s
constexpr uint32_t kMaxSaneMilliW = 200000u;          // 200 W, well over a 55 W mobile APU

struct RaplUnit {
    bool valid;
    uint8_t energyExp;  // esu
};

// esu == 0 would make one count 1 J (not what any shipping part reports) and esu > 28 overflows the
// nanojoule product below; both are refused instead of guessed.
inline RaplUnit decodeRaplPowerUnit(uint64_t msr) {
    RaplUnit u{false, 0};
    u.energyExp = static_cast<uint8_t>((msr >> 8) & 0x1Fu);
    u.valid = u.energyExp != 0u && u.energyExp <= 28u;
    return u;
}

struct PowerSample {
    bool valid;
    uint32_t milliW;
};

// The two energy counters are 32-bit and wrap; `after - before` in uint32 arithmetic is correct
// across the wrap. Power is (delta / 2^esu) J over dtNs:
//   nanojoules = delta * 1e9 / 2^esu        (delta <= 2^32-1, so the product < 2^64)
//   milliwatts = nanojoules * 1e3 / dtNs    (computed as whole watts + remainder to stay exact)
// Truncating toward zero, like VirtualSMC's own encodeSp().
inline PowerSample raplEnergyDeltaToMilliW(uint32_t before, uint32_t after, uint64_t dtNs,
                                           uint8_t energyExp) {
    PowerSample p{false, 0};
    if (energyExp == 0u || energyExp > 28u)
        return p;
    if (dtNs < kMinPowerDeltaNs || dtNs > kMaxPowerDeltaNs)
        return p;

    const uint32_t delta = after - before;  // mod 2^32
    const uint64_t nanojoules = static_cast<uint64_t>(delta) * 1000000000ull / (1ull << energyExp);
    const uint64_t wholeWatts = nanojoules / dtNs;
    const uint64_t remainder = nanojoules % dtNs;
    uint64_t milliW = wholeWatts * 1000ull + (remainder * 1000ull) / dtNs;

    if (milliW > kMaxSaneMilliW)
        milliW = kMaxSaneMilliW;
    p.valid = true;
    p.milliW = static_cast<uint32_t>(milliW);
    return p;
}

// ---- AppleSMC wire encoders --------------------------------------------------------------------

// sp78: sign bit 15, 7 integral bits, 8 fractional bits => scale 256, big-endian on the wire.
inline void encodeSp78(int32_t milliC, uint8_t out[2]) {
    const int64_t magnitude = milliC < 0 ? -static_cast<int64_t>(milliC) : milliC;
    uint16_t raw = static_cast<uint16_t>((magnitude * 256) / 1000);
    raw &= 0x7FFFu;
    if (milliC < 0)
        raw |= 0x8000u;
    out[0] = static_cast<uint8_t>(raw >> 8);
    out[1] = static_cast<uint8_t>(raw & 0xFFu);
}

inline int32_t decodeSp78(const uint8_t in[2]) {
    const uint16_t raw = static_cast<uint16_t>((static_cast<uint16_t>(in[0]) << 8) | in[1]);
    const int32_t magnitude =
        static_cast<int32_t>((static_cast<uint32_t>(raw & 0x7FFFu) * 1000u) / 256u);
    return (raw & 0x8000u) != 0u ? -magnitude : magnitude;
}

// sp96: sign bit 15, 9 integral bits, 6 fractional bits => scale 64, big-endian on the wire.
// The plugin's package power is unsigned and clamped, so the sign bit is never set.
inline void encodeSp96(uint32_t milliW, uint8_t out[2]) {
    uint64_t raw = (static_cast<uint64_t>(milliW) * 64ull) / 1000ull;
    if (raw > 0x7FFFull)
        raw = 0x7FFFull;
    out[0] = static_cast<uint8_t>(raw >> 8);
    out[1] = static_cast<uint8_t>(raw & 0xFFu);
}

inline uint32_t decodeSp96(const uint8_t in[2]) {
    const uint32_t raw = (static_cast<uint32_t>(in[0]) << 8) | in[1];
    return static_cast<uint32_t>((static_cast<uint64_t>(raw & 0x7FFFu) * 1000ull) / 64ull);
}

// flt : four bytes, the IEEE-754 single stored little-endian (x86_64 host order, as encodeFlt() in
// VirtualSMC does with a union). PCPG/PG0R use this type, so the key must be registered with
// VirtualSMCAPI::valueWithFlt() (4-byte uint32 payload), never valueWithFp() (2-byte fp/sp payload).
inline void encodeFlt(float value, uint8_t out[4]) {
    uint32_t bits = 0;
    __builtin_memcpy(&bits, &value, sizeof bits);
    out[0] = static_cast<uint8_t>(bits & 0xFFu);
    out[1] = static_cast<uint8_t>((bits >> 8) & 0xFFu);
    out[2] = static_cast<uint8_t>((bits >> 16) & 0xFFu);
    out[3] = static_cast<uint8_t>((bits >> 24) & 0xFFu);
}

inline float decodeFlt(const uint8_t in[4]) {
    const uint32_t bits = static_cast<uint32_t>(in[0]) | (static_cast<uint32_t>(in[1]) << 8) |
                          (static_cast<uint32_t>(in[2]) << 16) |
                          (static_cast<uint32_t>(in[3]) << 24);
    float value = 0.0f;
    __builtin_memcpy(&value, &bits, sizeof value);
    return value;
}

// ---- GPU telemetry mirror helpers (read-only IOReg mirror published by PhxBringup at 1 Hz) -----

// Stale threshold: after >5 consecutive 1 s samples without an advancing phx-pm-updates counter,
// GPU SMC keys answer SmcNotFound rather than serving frozen readings across sleep/stall.
constexpr uint32_t kGpuMirrorMaxStaleTicks = 5u;

// GPU die/proximity temperature bounds: 0 C and below are sentinel/unavailable readings (never a
// plausible GPU die temperature on this APU), and over-range spikes are clamped to the 120 C ceiling
// rather than forwarded raw into AppleSMC clients (Stats / iStat Menus expect [0, 120] C).
constexpr int32_t kMaxGpuSaneMilliC = 120000;  // 120.0 C

// Sanitize a GPU die temperature (milli-°C) read from PhxBringup's phx-pm-gfx-temp-mc mirror.
// Rejects 0 and negative sentinels; clamps over-range readings to kMaxGpuSaneMilliC.
inline TempSample decodeGpuTempMilliC(int32_t milliC) {
    TempSample s{false, 0};
    if (milliC <= 0)
        return s;
    if (milliC > kMaxGpuSaneMilliC)
        milliC = kMaxGpuSaneMilliC;
    s.valid = true;
    s.milliC = milliC;
    return s;
}

// Sanitize GPU rail power (milliwatts) read from PhxBringup's phx-pm-gpu-mw mirror.
// Clamps absurd spikes to kMaxSaneMilliW (200 W). 0 mW is valid (idle / GFXOFF).
inline PowerSample decodeGpuPowerMilliW(uint32_t milliW) {
    PowerSample p{true, milliW > kMaxSaneMilliW ? kMaxSaneMilliW : milliW};
    return p;
}

// Pure-integer (zero FPU/SSE instructions) IEEE-754 single-precision encoding of (milliW / 1000.0) W
// in little-endian wire order (AppleSMC `flt ` format for PG0R). Exact round-to-nearest-even across
// the entire [0, kMaxSaneMilliW] range (bit-identical to IEEE-754 float(milliW) / 1000.0f).
inline uint32_t milliWToFloat32Bits(uint32_t milliW) {
    if (milliW > kMaxSaneMilliW)
        milliW = kMaxSaneMilliW;
    if (milliW == 0u)
        return 0u;

    const uint64_t num = milliW;
    const uint64_t den = 1000ull;
    int32_t exp = 0;
    if (num >= den) {
        while (num >= (den << (exp + 1)))
            exp++;
    } else {
        while ((num << (-exp)) < den)
            exp--;
    }
    // 2^exp <= num/den < 2^(exp+1), with exp in [-10, 7] so shift in [16, 33] and (num << shift) < 2^51.
    const uint32_t shift = static_cast<uint32_t>(23 - exp);
    const uint64_t scaled = num << shift;
    uint64_t q = scaled / den;
    const uint64_t r = scaled % den;
    const uint64_t twiceR = r * 2ull;
    if (twiceR > den || (twiceR == den && (q & 1ull) != 0ull))
        q++;
    if (q == (1ull << 24)) {
        q >>= 1;
        exp++;
    }
    return (static_cast<uint32_t>(exp + 127) << 23) | static_cast<uint32_t>(q & 0x7FFFFFu);
}

inline void encodeGpuPowerFlt(uint32_t milliW, uint8_t out[4]) {
    const uint32_t bits = milliWToFloat32Bits(milliW);
    out[0] = static_cast<uint8_t>(bits & 0xFFu);
    out[1] = static_cast<uint8_t>((bits >> 8) & 0xFFu);
    out[2] = static_cast<uint8_t>((bits >> 16) & 0xFFu);
    out[3] = static_cast<uint8_t>((bits >> 24) & 0xFFu);
}

// Track freshness of PhxBringup's monotonic phx-pm-updates counter across 1 Hz polls.
struct GpuMirrorFreshness {
    uint32_t lastUpdates{0};
    uint32_t staleTicks{0};
    bool hasSeenUpdate{false};

    void reset() {
        lastUpdates = 0u;
        staleTicks = 0u;
        hasSeenUpdate = false;
    }

    // Returns true while the mirror is fresh (non-zero updates and not stalled > maxStaleTicks).
    bool observe(uint32_t updates, uint32_t maxStaleTicks = kGpuMirrorMaxStaleTicks) {
        if (updates == 0u) {
            reset();
            return false;
        }
        if (!hasSeenUpdate || updates != lastUpdates) {
            hasSeenUpdate = true;
            lastUpdates = updates;
            staleTicks = 0u;
            return true;
        }
        if (staleTicks < 0xFFFFFFFFu)
            staleTicks++;
        return staleTicks <= maxStaleTicks;
    }
};

// ---- Read-only EC fan RPM (ThinkBook 16 G6+ AHP GZFD.WMAE getter) ------------------------------
//
// Live ACPI audit (DSDT + SSDT-1 "CB-01   "):
//   \_SB.GZFD.WMAE (Arg0, Arg1=0x11, Arg2 buffer) with DEV0=0x04, FEA0=0x03 returns:
//     TYP0=1 -> \_SB.PCI0.LPC0.EC0.FA1S * 100
//     TYP0=2 -> \_SB.PCI0.LPC0.EC0.FA2S * 100
//   FA1S/FA2S are 8-bit fields in EC0's SystemMemory OperationRegion CCMM (0xFC7E0400) at offsets
//   0x104 and 0x12B, in units of 100 RPM. The Arg1=0x11 branch only reads those fields; it performs
//   no EC writes and never calls the mutating ERCD/ERWT/EIDW/ERCD mailbox paths. VFAN._FST is a
//   static placeholder (FANL -> 0/2500/3500/4500) and is intentionally not used.
constexpr uint32_t kFanWmiGetFeature = 0x11u;
constexpr uint8_t kFanWmiDeviceFan = 0x04u;
constexpr uint8_t kFanWmiFeatureSpeed = 0x03u;
constexpr uint8_t kFanWmiTypeFan1 = 1u;
constexpr uint8_t kFanWmiTypeFan2 = 2u;

constexpr uint32_t kFanRpmMax = 10000u;        // sane ceiling (8-bit FAxS * 100 can reach 25500)
// FAxS is an 8-bit EC field returned as FAxS * 100 RPM. 0xFF (255) is the absent/invalid sentinel
// and produces 25500 (0x639C), NOT 0xFF00; reject it instead of clamping it to 10000 RPM.
constexpr uint32_t kFanRawSentinelRpm = 25500u;    // 0xFF * 100: EC absent/invalid sentinel
constexpr uint32_t kFanRawSentinelWord = 0xFF00u;  // defensive legacy sentinel form
constexpr uint32_t kFanRpmSentinel16 = 0xFFFFu;

struct FanRpmSample {
    bool valid;
    uint32_t rpm;
};

// Sanitize the integer returned by GZFD.WMAE (already FAxS * 100 RPM). Rejects the 0xFF00 and
// 25500 (0xFF*100) absent sentinels and the 0xFFFF/0xFFFFFFFF error sentinels instead of clamping
// them into a plausible-looking fan speed; clamps any remaining over-range value to [0, 10000] RPM.
// A 0 RPM reading is valid: it is an installed fan that is currently stopped.
inline FanRpmSample decodeFanRpm(uint32_t rawRpm) {
    FanRpmSample s{false, 0};
    if (rawRpm == kFanRawSentinelRpm || rawRpm == kFanRawSentinelWord ||
        rawRpm == kFanRpmSentinel16 || rawRpm == 0xFFFFFFFFu)
        return s;
    if (rawRpm > kFanRpmMax)
        rawRpm = kFanRpmMax;
    s.valid = true;
    s.rpm = rawRpm;
    return s;
}

// Published fan topology derived from one pair of WMAE channel samples. Each channel is independent:
// a valid 0 RPM reading means an installed fan that is stopped (both fans idle on the ThinkBook), not
// an absent fan. An absent/unreadable channel is valid == false (ACPI error or 0xFF sentinel), so the
// count never depends on whether the fans happen to be spinning. Fail closed: no fan 1 -> count 0.
struct FanTopology {
    int32_t count;    // 0 (no fan path / no fan 1), 1 (fan 1 only), 2 (fan 1 + fan 2)
    bool fan0Valid;   // F0Ac readable
    bool fan1Valid;   // F1Ac readable
    int32_t fan0Rpm;  // -1 when unavailable
    int32_t fan1Rpm;  // -1 when unavailable
};

inline FanTopology computeFanTopology(bool fan0Valid, uint32_t fan0Rpm,
                                      bool fan1Valid, uint32_t fan1Rpm) {
    FanTopology t{0, false, false, -1, -1};
    if (!fan0Valid)
        return t;
    t.count = fan1Valid ? 2 : 1;
    t.fan0Valid = true;
    t.fan0Rpm = static_cast<int32_t>(fan0Rpm);
    t.fan1Valid = fan1Valid;
    t.fan1Rpm = fan1Valid ? static_cast<int32_t>(fan1Rpm) : -1;
    return t;
}

// Build the 4-byte WMAE Arg2 buffer: CreateWordField(Arg2, 0, TYP0) + byte 2 FEA0 + byte 3 DEV0.
inline void encodeFanWmiRequest(uint8_t type, uint8_t out[4]) {
    out[0] = type;
    out[1] = 0u;
    out[2] = kFanWmiFeatureSpeed;
    out[3] = kFanWmiDeviceFan;
}

// AppleSMC fpe2: unsigned 14.2 fixed point, big-endian on the wire (raw = rpm << 2).
// Stats v3.1.5 SMC.swift decodes it as (bytes[0] << 6) + (bytes[1] >> 2).
inline void encodeFpe2(uint32_t rpm, uint8_t out[2]) {
    if (rpm > kFanRpmMax)
        rpm = kFanRpmMax;
    const uint32_t raw = rpm << 2;
    out[0] = static_cast<uint8_t>((raw >> 8) & 0xFFu);
    out[1] = static_cast<uint8_t>(raw & 0xFFu);
}

inline uint32_t decodeFpe2(const uint8_t in[2]) {
    const uint32_t raw = (static_cast<uint32_t>(in[0]) << 8) | in[1];
    return raw >> 2;
}

// {fds 16-byte FanTypeDescStruct: type/zone/location/rsvd + 12-byte space-padded name.
// Stats v3.1.5 getStringValue() reads bytes 4..15 and trims whitespace.
constexpr uint8_t kFanDescTypePwmTach = 0u;
constexpr uint8_t kFanDescZone = 1u;
constexpr uint8_t kFanDescLocationLeftMidRear = 0x0Cu;
constexpr uint8_t kFanDescLocationRightMidRear = 0x0Eu;
constexpr uint32_t kFanDescSize = 16u;
constexpr uint32_t kFanDescNameLen = 12u;

inline void encodeFanDesc(uint8_t out[kFanDescSize], const char *name, uint8_t location) {
    out[0] = kFanDescTypePwmTach;
    out[1] = kFanDescZone;
    out[2] = location;
    out[3] = 0u;
    uint32_t i = 0;
    if (name) {
        for (; i < kFanDescNameLen && name[i] != '\0'; i++)
            out[4 + i] = static_cast<uint8_t>(name[i]);
    }
    for (; i < kFanDescNameLen; i++)
        out[4 + i] = static_cast<uint8_t>(' ');
}

}  // namespace phxsmc

#endif  // PHX_SMC_MATH_H