// SPDX-License-Identifier: MIT
// tests/test_smcphx.cpp: host unit tests for src/smcphx/phx_smc_math.h (SMCPhxSensor.kext's pure core).
//
// These are the decoders that decide whether a live AMD number reaches Stats/iStat at all, so every
// branch that can turn a bad register read into a plausible-looking sensor value is pinned here:
// CPUID admission, k10temp's SMN word, RAPL's wrapping 32-bit counter and the AppleSMC wire bytes.
// Built by `make test-smcphx` (also part of `make test`) under ASan + UBSan.
#include "phx_smc_math.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static int fails = 0;
#define CHECK(c, msg)                                                                   \
    do {                                                                                \
        if (c) std::printf("[PASS] %s\n", msg);                                          \
        else {                                                                          \
            std::printf("[FAIL] %s (%s:%d)\n", msg, __FILE__, __LINE__);                 \
            fails++;                                                                    \
        }                                                                               \
    } while (0)

namespace {

// CPUID leaf 1 EAX for a given family/model/stepping, using the AMD extended-field encoding.
uint32_t leaf1(uint8_t baseFamily, uint8_t extFamily, uint8_t baseModel, uint8_t extModel,
               uint8_t stepping) {
    return (static_cast<uint32_t>(stepping) & 0xF) | ((static_cast<uint32_t>(baseModel) & 0xF) << 4) |
           ((static_cast<uint32_t>(baseFamily) & 0xF) << 8) |
           ((static_cast<uint32_t>(extModel) & 0xF) << 16) |
           ((static_cast<uint32_t>(extFamily) & 0xFF) << 20);
}

void testCpuid() {
    using namespace phxsmc;
    // Ryzen 7 8845H: Family 19h, Model 75h, Stepping 2 (verified with machdep.cpu on the ThinkBook).
    CpuIdentity h = decodeCpuIdentity(kVendorAmdEbx, kVendorAmdEcx, kVendorAmdEdx,
                                      leaf1(0xF, 0xA, 0x5, 0x7, 0x2));
    CHECK(h.authenticAmd, "8845H is AuthenticAMD");
    CHECK(h.family == 0x19, "8845H effective family is 19h");
    CHECK(h.model == 0x75, "8845H effective model is 75h (Hawk Point)");
    CHECK(h.stepping == 2, "8845H stepping is 2");
    CHECK(cpuAdmitted(h), "8845H is admitted");
    CHECK(h.knownMobileApu, "8845H is a known mobile APU");

    CpuIdentity phoenix = decodeCpuIdentity(kVendorAmdEbx, kVendorAmdEcx, kVendorAmdEdx,
                                            leaf1(0xF, 0xA, 0x4, 0x7, 0x1));
    CHECK(phoenix.model == 0x74 && cpuAdmitted(phoenix) && phoenix.knownMobileApu,
          "Phoenix model 74h is admitted and classified");

    CpuIdentity phoenix2 = decodeCpuIdentity(kVendorAmdEbx, kVendorAmdEcx, kVendorAmdEdx,
                                             leaf1(0xF, 0xA, 0x8, 0x7, 0x1));
    CHECK(phoenix2.model == 0x78 && cpuAdmitted(phoenix2) && phoenix2.knownMobileApu,
          "Phoenix 2 model 78h is admitted and classified");

    CpuIdentity genoa = decodeCpuIdentity(kVendorAmdEbx, kVendorAmdEcx, kVendorAmdEdx,
                                          leaf1(0xF, 0xA, 0x1, 0x1, 0x1));
    CHECK(genoa.family == 0x19 && genoa.model == 0x11 && cpuAdmitted(genoa) && !genoa.knownMobileApu,
          "Zen 4 model 11h (Genoa) is admitted as family 19h, not classified as a mobile APU");

    CpuIdentity cezanne = decodeCpuIdentity(kVendorAmdEbx, kVendorAmdEcx, kVendorAmdEdx,
                                            leaf1(0xF, 0xA, 0x0, 0x5, 0x0));
    CHECK(cezanne.family == 0x19 && cezanne.model == 0x50 && cpuAdmitted(cezanne) &&
              !cezanne.knownMobileApu,
          "Zen 3 Cezanne 19h/50h is admitted, not classified as Phoenix");

    CpuIdentity zen2 = decodeCpuIdentity(kVendorAmdEbx, kVendorAmdEcx, kVendorAmdEdx,
                                         leaf1(0xF, 0x8, 0x1, 0x7, 0x0));
    CHECK(zen2.family == 0x17 && !cpuAdmitted(zen2) &&
              zen2.verdict == CpuVerdict::UnsupportedFamily,
          "Zen 2 family 17h is refused");

    CpuIdentity zen1 = decodeCpuIdentity(kVendorAmdEbx, kVendorAmdEcx, kVendorAmdEdx,
                                         leaf1(0xF, 0x8, 0x1, 0x0, 0x1));
    CHECK(zen1.family == 0x17 && !cpuAdmitted(zen1), "family 17h model 01h is refused");

    // "GenuineIntel": EBX 0x756e6547, EDX 0x49656e69, ECX 0x6c65746e.
    CpuIdentity intel = decodeCpuIdentity(0x756e6547u, 0x6c65746eu, 0x49656e69u,
                                          leaf1(0x6, 0x0, 0xE, 0x9, 0x2));
    CHECK(!intel.authenticAmd && intel.verdict == CpuVerdict::NotAmd && !cpuAdmitted(intel),
          "GenuineIntel is refused without touching the family path");

    // "HygonGenuine" (a licence-built Zen 1 derivative) is a different vendor string: refused.
    CpuIdentity hygon = decodeCpuIdentity(0x6f677948u, 0x69676e75u, 0x656e6547u,
                                          leaf1(0xF, 0x8, 0x0, 0x0, 0x1));
    CHECK(!hygon.authenticAmd && hygon.verdict == CpuVerdict::NotAmd && !cpuAdmitted(hygon),
          "HygonGenuine is refused by the vendor string, even though its family is 17h");

    // Non-extended encoding: base family 6 must not have the extended fields folded in.
    CpuIdentity fam6 = decodeCpuIdentity(0x756e6547u, 0x6c65746eu, 0x49656e69u,
                                         leaf1(0x6, 0xA, 0xA, 0x0, 0x3));
    CHECK(fam6.family == 0x6 && fam6.model == 0xA, "base family 6 ignores extFamily/extModel");
}

void testK10Temp() {
    using namespace phxsmc;

    CHECK(!decodeK10Temp(0x00000000u).valid, "raw 0x00000000 is a failed read, not 0 C");
    CHECK(!decodeK10Temp(0xFFFFFFFFu).valid, "raw 0xFFFFFFFF is a failed read");

    // 400 counts * 125 = 50000 mC = 50.0 C.
    const uint32_t at50 = 400u << 21;
    TempSample t50 = decodeK10Temp(at50);
    CHECK(t50.valid && t50.milliC == 50000, "normal decode: 400 counts = 50.0 C");

    // Same word with the -49 C range-adjust bit set.
    TempSample adjusted = decodeK10Temp(at50 | kK10TempAdjustBit);
    CHECK(adjusted.valid && adjusted.milliC == 1000, "bit 19 set subtracts 49.0 C");

    // Zero counts with a non-zero word is a real 0 C reading (the all-zero word was rejected above).
    TempSample zero = decodeK10Temp(1u);
    CHECK(zero.valid && zero.milliC == 0, "a non-zero word with count 0 decodes to 0 C");

    // 0x7FF counts = 255875 mC, over the sane ceiling with and without the adjust.
    const uint32_t maxCounts = (0x7FFu << 21);
    TempSample hi = decodeK10Temp(maxCounts);
    CHECK(hi.valid && hi.milliC == kMaxSaneMilliC, "over-range decode clamps to 125.0 C");
    TempSample hiAdj = decodeK10Temp(maxCounts | kK10TempAdjustBit);
    CHECK(hiAdj.valid && hiAdj.milliC == kMaxSaneMilliC,
          "over-range decode with the adjust still clamps to 125.0 C");

    // 10 counts = 1250 mC; adjusted that is -47750 mC, under the -40 C floor.
    TempSample lo = decodeK10Temp((10u << 21) | kK10TempAdjustBit);
    CHECK(lo.valid && lo.milliC == kMinSaneMilliC, "under-range adjusted decode clamps to -40.0 C");

    // 100 counts = 12500 mC; adjusted -36500 mC is inside the range and must not be clamped.
    TempSample inside = decodeK10Temp((100u << 21) | kK10TempAdjustBit);
    CHECK(inside.valid && inside.milliC == -36500, "-36.5 C adjusted value is kept as-is");
}

void testRapl() {
    using namespace phxsmc;

    // 0x000A1003: power unit 3, energy unit 16 (bits 12:8), time unit 0xA (bits 19:16).
    CHECK(decodeRaplPowerUnit(0x000A1003ull).energyExp == 0x10 &&
              decodeRaplPowerUnit(0x000A1003ull).valid,
          "power unit 0x000A1003 selects esu 16");
    CHECK(!decodeRaplPowerUnit(0ull).valid, "esu 0 is refused");
    CHECK(!decodeRaplPowerUnit(29ull << 8).valid, "esu 29 is refused (nanojoule product overflows)");
    CHECK(decodeRaplPowerUnit(28ull << 8).valid, "esu 28 is the largest admitted exponent");
    CHECK(decodeRaplPowerUnit(0xFFFF0000ull | (16ull << 8)).energyExp == 16,
          "only bits 12:8 of the unit MSR are the energy exponent");

    // 65536 counts at esu 16 = 1 J; over 1 s that is exactly 1 W.
    PowerSample oneWatt = raplEnergyDeltaToMilliW(0, 65536, 1000000000ull, 16);
    CHECK(oneWatt.valid && oneWatt.milliW == 1000, "65536 counts over 1 s = 1000 mW");

    // 131072 counts = 2 J over 1 s.
    PowerSample two = raplEnergyDeltaToMilliW(0, 131072, 1000000000ull, 16);
    CHECK(two.valid && two.milliW == 2000, "131072 counts over 1 s = 2000 mW");

    // 28.5 W: 28.5 * 65536 = 1867776 counts over 1 s.
    PowerSample load = raplEnergyDeltaToMilliW(0, 1867776u, 1000000000ull, 16);
    CHECK(load.valid && load.milliW == 28500, "1867776 counts over 1 s = 28500 mW");

    // 32-bit wrap: 0xFFFFFF00 -> 0x00000100 is +512 counts (7.8125 mJ -> 7 mW truncated).
    PowerSample wrapped = raplEnergyDeltaToMilliW(0xFFFFFF00u, 0x00000100u, 1000000000ull, 16);
    CHECK(wrapped.valid && wrapped.milliW == 7, "32-bit counter wrap: +512 counts = 7 mW");

    // Same delta but at esu 21 is 512/2^21 J = 244 uJ -> 0 mW, still valid.
    PowerSample wrapped21 = raplEnergyDeltaToMilliW(0xFFFFFF00u, 0x00000100u, 1000000000ull, 21);
    CHECK(wrapped21.valid && wrapped21.milliW == 0, "wrap at esu 21 is valid and below 1 mW");

    PowerSample flat = raplEnergyDeltaToMilliW(123456, 123456, 1000000000ull, 16);
    CHECK(flat.valid && flat.milliW == 0, "an unchanged counter is 0 mW, not an error");

    CHECK(!raplEnergyDeltaToMilliW(0, 1000, 49999999ull, 16).valid,
          "a 49.999 ms window is refused");
    CHECK(raplEnergyDeltaToMilliW(0, 1000, 50000000ull, 16).valid, "a 50 ms window is admitted");
    CHECK(raplEnergyDeltaToMilliW(0, 1000, 10000000000ull, 16).valid, "a 10 s window is admitted");
    CHECK(!raplEnergyDeltaToMilliW(0, 1000, 10000000001ull, 16).valid,
          "a 10.000000001 s window is refused");

    CHECK(!raplEnergyDeltaToMilliW(0, 1000, 1000000000ull, 0).valid, "esu 0 is refused at use");
    CHECK(!raplEnergyDeltaToMilliW(0, 1000, 1000000000ull, 29).valid, "esu 29 is refused at use");

    // All-ones delta at a 50 ms window is ~1.3 MW and must clamp to the 200 W ceiling.
    PowerSample absurd = raplEnergyDeltaToMilliW(0, 0xFFFFFFFFu, 50000000ull, 16);
    CHECK(absurd.valid && absurd.milliW == kMaxSaneMilliW, "absurd delta clamps to 200000 mW");
}

void testEncoders() {
    using namespace phxsmc;

    uint8_t sp78[2] = {0xAA, 0xAA};
    encodeSp78(45500, sp78);  // 45.5 C
    CHECK(sp78[0] == 0x2D && sp78[1] == 0x80,
          "sp78 45.5 C is 0x2D80 big-endian (VirtualSMC encodeSp + OSSwapInt16)");
    CHECK(decodeSp78(sp78) == 45500, "sp78 45.5 C round-trips");

    encodeSp78(-5250, sp78);  // -5.25 C
    CHECK(sp78[0] == 0x85 && sp78[1] == 0x40,
          "sp78 -5.25 C is 0x8540 big-endian (sign bit + 0x0540)");
    CHECK(decodeSp78(sp78) == -5250, "sp78 -5.25 C round-trips");

    encodeSp78(0, sp78);
    CHECK(sp78[0] == 0 && sp78[1] == 0, "sp78 0 C is 0x0000");

    encodeSp78(100000, sp78);  // 100.0 C
    CHECK(sp78[0] == 0x64 && sp78[1] == 0x00, "sp78 100.0 C is 0x6400");

    uint8_t sp96[2] = {0xAA, 0xAA};
    encodeSp96(28500, sp96);  // 28.5 W
    CHECK(sp96[0] == 0x07 && sp96[1] == 0x20,
          "sp96 28.5 W is 0x0720 big-endian (28.5 * 64)");
    CHECK(decodeSp96(sp96) == 28500, "sp96 28.5 W round-trips");

    encodeSp96(0, sp96);
    CHECK(sp96[0] == 0 && sp96[1] == 0, "sp96 0 W is 0x0000");
    encodeSp96(200000, sp96);  // the clamp ceiling, 200 W * 64 = 12800
    CHECK(sp96[0] == 0x32 && sp96[1] == 0x00, "sp96 200 W is 0x3200");

    uint8_t flt[4] = {0xAA, 0xAA, 0xAA, 0xAA};
    encodeFlt(28.5f, flt);
    CHECK(flt[0] == 0x00 && flt[1] == 0x00 && flt[2] == 0xE4 && flt[3] == 0x41,
          "flt 28.5 is 0x41E40000 little-endian on the wire");
    CHECK(decodeFlt(flt) == 28.5f, "flt 28.5 round-trips");

    encodeFlt(0.0f, flt);
    CHECK(flt[0] == 0 && flt[1] == 0 && flt[2] == 0 && flt[3] == 0, "flt 0.0 is 0x00000000");

    // The byte order must be explicit, not host memory layout: a big-endian reader sees the value.
    uint8_t big[2] = {0x2D, 0x80};
    CHECK(decodeSp78(big) == 45500, "decode reads the big-endian byte pair, as AppleSMC sends it");
}

void testGpuMirrorAndKeys() {
    using namespace phxsmc;

    // GPU temperature validation from PhxBringup's phx-pm-gfx-temp-mc mirror.
    CHECK(!decodeGpuTempMilliC(0).valid, "GPU temp 0 mC is rejected as unpopulated");
    CHECK(!decodeGpuTempMilliC(-1).valid, "GPU temp -1 mC sentinel is rejected");
    CHECK(!decodeGpuTempMilliC(-50000).valid, "GPU temp below 0 C is rejected as invalid");
    TempSample gt41 = decodeGpuTempMilliC(40870);
    CHECK(gt41.valid && gt41.milliC == 40870, "GPU temp 40.87 C (40870 mC) is accepted");
    TempSample gtCeil = decodeGpuTempMilliC(kMaxGpuSaneMilliC);
    CHECK(gtCeil.valid && gtCeil.milliC == kMaxGpuSaneMilliC, "GPU temp 120.0 C ceiling is accepted");
    TempSample gtClamp = decodeGpuTempMilliC(kMaxGpuSaneMilliC + 5001);
    CHECK(gtClamp.valid && gtClamp.milliC == kMaxGpuSaneMilliC,
          "GPU temp above 120 C clamps to 120.0 C");

    // Encode GPU die temperature as sp78 (TG0D / TG0P).
    uint8_t tg[2] = {0, 0};
    encodeSp78(gt41.milliC, tg);
    const int32_t decodedGt = decodeSp78(tg);
    CHECK(decodedGt >= 40860 && decodedGt <= 40875, "TG0D/TG0P sp78 encodes 40.87 C within 1/256 C");

    // GPU rail power validation from PhxBringup's phx-pm-gpu-mw mirror.
    PowerSample gp0 = decodeGpuPowerMilliW(0u);
    CHECK(gp0.valid && gp0.milliW == 0u, "GPU power 0 mW (idle/GFXOFF) is valid");
    PowerSample gp15 = decodeGpuPowerMilliW(15250u);
    CHECK(gp15.valid && gp15.milliW == 15250u, "GPU power 15250 mW is accepted");
    PowerSample gpHi = decodeGpuPowerMilliW(999999u);
    CHECK(gpHi.valid && gpHi.milliW == kMaxSaneMilliW, "GPU power clamps to 200 W ceiling");

    // PCPG (flt , little-endian IEEE-754 float32 Watts) encoding of GPU power.
    uint8_t pcpg[4] = {0xAA, 0xAA, 0xAA, 0xAA};
    encodeGpuPowerFlt(15250u, pcpg);
    CHECK(decodeFlt(pcpg) == 15.25f, "PCPG flt encodes 15.25 W exactly");

    // PG0R (flt , little-endian IEEE-754 float32 Watts) pure-integer encoder matches float32 exactly.
    uint8_t pg0r[4] = {0xAA, 0xAA, 0xAA, 0xAA};
    encodeGpuPowerFlt(0u, pg0r);
    CHECK(pg0r[0] == 0 && pg0r[1] == 0 && pg0r[2] == 0 && pg0r[3] == 0,
          "PG0R pure-int flt 0 mW is 0x00000000");

    encodeGpuPowerFlt(28500u, pg0r);
    CHECK(pg0r[0] == 0x00 && pg0r[1] == 0x00 && pg0r[2] == 0xE4 && pg0r[3] == 0x41,
          "PG0R pure-int flt 28500 mW matches IEEE-754 28.5f little-endian");

    // Live-verified 4-byte flt  golden vectors (Wave 14B S2B: 6.236 W was truncated to 2 bytes).
    uint8_t flt4[4] = {0xAA, 0xAA, 0xAA, 0xAA};
    encodeGpuPowerFlt(6236u, flt4);
    CHECK(flt4[0] == 0x50 && flt4[1] == 0x8D && flt4[2] == 0xC7 && flt4[3] == 0x40,
          "PCPG flt 6236 mW is 6.236f LE {50 8d c7 40}");
    CHECK(decodeFlt(flt4) == 6.236f, "PCPG flt 6.236f round-trips through 4 bytes");
    encodeGpuPowerFlt(10925u, flt4);
    CHECK(flt4[0] == 0xCD && flt4[1] == 0xCC && flt4[2] == 0x2E && flt4[3] == 0x41,
          "PCPG flt 10925 mW is 10.925f LE {cd cc 2e 41}");
    CHECK(decodeFlt(flt4) == 10.925f, "PCPG flt 10.925f round-trips through 4 bytes");
    encodeGpuPowerFlt(0u, flt4);
    CHECK(flt4[0] == 0x00 && flt4[1] == 0x00 && flt4[2] == 0x00 && flt4[3] == 0x00,
          "PCPG flt 0 mW is 0.0f LE {00 00 00 00}");

    // Exhaustive bit-for-bit verification of pure-integer milliWToFloat32Bits across key samples & sweep.
    bool allExact = true;
    for (uint32_t mw = 0; mw <= kMaxSaneMilliW; mw += 37u) {
        uint8_t got[4] = {}, ref[4] = {};
        encodeGpuPowerFlt(mw, got);
        encodeFlt(static_cast<float>(mw) / 1000.0f, ref);
        if (std::memcmp(got, ref, 4) != 0) {
            allExact = false;
            break;
        }
    }
    CHECK(allExact, "PG0R pure-integer flt encoder matches IEEE-754 float(mW/1000) bit-for-bit");

    // Clamp above 200 W in encodeGpuPowerFlt.
    uint8_t pgMax[4] = {}, pgOver[4] = {};
    encodeGpuPowerFlt(kMaxSaneMilliW, pgMax);
    encodeGpuPowerFlt(500000u, pgOver);
    CHECK(std::memcmp(pgMax, pgOver, 4) == 0, "PG0R clamps >200 W to 200.0f");

    // Freshness tracker: stale after >5 identical ticks, resets on 0, recovers on new update.
    GpuMirrorFreshness fresh{};
    CHECK(!fresh.observe(0u), "freshness rejects updates == 0");
    CHECK(fresh.observe(1u), "freshness accepts first non-zero update");
    for (uint32_t i = 0; i < kGpuMirrorMaxStaleTicks; ++i) {
        CHECK(fresh.observe(1u), "freshness tolerates up to 5 unchanged ticks");
    }
    CHECK(!fresh.observe(1u), "freshness expires on 6th unchanged tick (returns SmcNotFound)");
    CHECK(fresh.observe(2u), "freshness recovers immediately when updates advances");
    CHECK(!fresh.observe(0u), "freshness clears on updates == 0 (PM reset)");

    // Ascending VirtualSMC KeyStorage sort order invariant for all 26 keys
    // (15 fan + 7 CPU + 4 GPU).
    auto makeKey = [](char a, char b, char c, char d) -> uint32_t {
        return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
               (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
               (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
               static_cast<uint32_t>(static_cast<uint8_t>(d));
    };
    const uint32_t orderedKeys[] = {
        makeKey('F', '0', 'A', 'c'),
        makeKey('F', '0', 'I', 'D'),
        makeKey('F', '0', 'M', 'd'),
        makeKey('F', '0', 'M', 'n'),
        makeKey('F', '0', 'M', 'x'),
        makeKey('F', '0', 'S', 'f'),
        makeKey('F', '0', 'T', 'g'),
        makeKey('F', '1', 'A', 'c'),
        makeKey('F', '1', 'I', 'D'),
        makeKey('F', '1', 'M', 'd'),
        makeKey('F', '1', 'M', 'n'),
        makeKey('F', '1', 'M', 'x'),
        makeKey('F', '1', 'S', 'f'),
        makeKey('F', '1', 'T', 'g'),
        makeKey('F', 'N', 'u', 'm'),
        makeKey('P', 'C', 'P', 'C'),
        makeKey('P', 'C', 'P', 'G'),
        makeKey('P', 'C', 'P', 'T'),
        makeKey('P', 'G', '0', 'R'),
        makeKey('P', 'S', 'T', 'R'),
        makeKey('T', 'C', '0', 'D'),
        makeKey('T', 'C', '0', 'E'),
        makeKey('T', 'C', '0', 'F'),
        makeKey('T', 'C', '0', 'P'),
        makeKey('T', 'G', '0', 'D'),
        makeKey('T', 'G', '0', 'P'),
    };
    bool strictlyAscending = true;
    for (size_t i = 1; i < sizeof(orderedKeys) / sizeof(orderedKeys[0]); ++i) {
        if (orderedKeys[i - 1] >= orderedKeys[i]) {
            strictlyAscending = false;
            break;
        }
    }
    CHECK(strictlyAscending, "all 26 SMC keys (15 fan + 7 CPU + 4 GPU) are strictly ascending");
}

void testFanRpm() {
    using namespace phxsmc;

    // GZFD.WMAE getter returns EC0.FAxS * 100 RPM. 0/4500/10000 are valid; over-range clamps.
    FanRpmSample f0 = decodeFanRpm(0u);
    CHECK(f0.valid && f0.rpm == 0u, "fan RPM 0 is valid (stopped fan)");
    FanRpmSample f45 = decodeFanRpm(4500u);
    CHECK(f45.valid && f45.rpm == 4500u, "fan RPM 4500 is accepted");
    FanRpmSample fMax = decodeFanRpm(kFanRpmMax);
    CHECK(fMax.valid && fMax.rpm == kFanRpmMax, "fan RPM 10000 ceiling is accepted");
    FanRpmSample fClamp = decodeFanRpm(10100u);
    CHECK(fClamp.valid && fClamp.rpm == kFanRpmMax, "fan RPM above 10000 clamps to 10000");
    CHECK(!decodeFanRpm(kFanRawSentinelRpm).valid,
          "fan raw 25500 (FAxS=0xFF * 100) is rejected as an absent/invalid sentinel");
    CHECK(!decodeFanRpm(25500u).valid,
          "fan raw 25500 (0xFF * 100, true FAxS=0xFF sentinel) is rejected, not clamped");
    CHECK(!decodeFanRpm(0xFF00u).valid,
          "fan raw 0xFF00 legacy sentinel word is rejected");
    CHECK(!decodeFanRpm(kFanRpmSentinel16).valid, "fan raw 0xFFFF error sentinel is rejected");
    CHECK(!decodeFanRpm(0xFFFFFFFFu).valid, "fan raw 0xFFFFFFFF error sentinel is rejected");

    // Fan topology: valid 0 RPM is a stopped installed fan; only an invalid channel removes a fan.
    FanTopology bothSpinning = computeFanTopology(true, 2200u, true, 1900u);
    CHECK(bothSpinning.count == 2 && bothSpinning.fan0Valid && bothSpinning.fan1Valid &&
              bothSpinning.fan0Rpm == 2200 && bothSpinning.fan1Rpm == 1900,
          "dual fan 2200/1900 -> count=2, F0Ac=2200, F1Ac=1900");
    FanTopology bothStopped = computeFanTopology(true, 0u, true, 0u);
    CHECK(bothStopped.count == 2 && bothStopped.fan0Valid && bothStopped.fan1Valid &&
              bothStopped.fan0Rpm == 0 && bothStopped.fan1Rpm == 0,
          "dual fan both stopped 0/0 -> count=2, F0Ac=0, F1Ac=0 (F1Ac stays readable)");
    FanTopology bootCool = computeFanTopology(true, 0u, true, 0u);
    CHECK(bootCool.count == 2 && bootCool.fan1Valid,
          "boot-time cool start 0/0 valid -> count=2, both F0*/F1* keys registered");
    FanRpmSample absentFan2 = decodeFanRpm(25500u);
    FanTopology single = computeFanTopology(true, 2200u, absentFan2.valid, absentFan2.rpm);
    CHECK(single.count == 1 && single.fan0Valid && !single.fan1Valid && single.fan0Rpm == 2200 &&
              single.fan1Rpm == -1,
          "single fan (fan 2 = 0xFF sentinel) -> count=1, F1Ac invalid");
    FanTopology absent = computeFanTopology(false, 0u, false, 0u);
    CHECK(absent.count == 0 && !absent.fan0Valid && !absent.fan1Valid && absent.fan0Rpm == -1 &&
              absent.fan1Rpm == -1,
          "absent GZFD/WMAE (both channels invalid) -> fail-closed count=0");
    FanTopology orphanFan2 = computeFanTopology(false, 0u, true, 1900u);
    CHECK(orphanFan2.count == 0 && !orphanFan2.fan0Valid && !orphanFan2.fan1Valid,
          "fan 1 invalid with fan 2 valid -> fail-closed count=0");

    // WMAE Arg2 buffer: CreateWordField TYP0 (LE) + FEA0=0x03 + DEV0=0x04.
    uint8_t req[4] = {0, 0, 0, 0};
    encodeFanWmiRequest(kFanWmiTypeFan1, req);
    CHECK(req[0] == 1 && req[1] == 0 && req[2] == 3 && req[3] == 4,
          "WMAE fan 1 request is {TYP0=1, 0, FEA0=3, DEV0=4}");
    encodeFanWmiRequest(kFanWmiTypeFan2, req);
    CHECK(req[0] == 2 && req[1] == 0 && req[2] == 3 && req[3] == 4,
          "WMAE fan 2 request is {TYP0=2, 0, FEA0=3, DEV0=4}");

    // AppleSMC fpe2 big-endian wire format, matching Stats v3.1.5 SMC.swift getValue().
    uint8_t fpe[2] = {0xAA, 0xAA};
    encodeFpe2(0u, fpe);
    CHECK(fpe[0] == 0x00 && fpe[1] == 0x00, "fpe2 0 RPM is 0x0000");
    encodeFpe2(2500u, fpe);
    CHECK(fpe[0] == 0x27 && fpe[1] == 0x10, "fpe2 2500 RPM is 0x2710 (2500 << 2 = 10000)");
    CHECK(decodeFpe2(fpe) == 2500u, "fpe2 2500 RPM round-trips");
    encodeFpe2(4500u, fpe);
    CHECK(fpe[0] == 0x46 && fpe[1] == 0x50, "fpe2 4500 RPM is 0x4650");
    encodeFpe2(10000u, fpe);
    CHECK(fpe[0] == 0x9C && fpe[1] == 0x40, "fpe2 10000 RPM is 0x9C40");
    encodeFpe2(12000u, fpe);
    CHECK(fpe[0] == 0x9C && fpe[1] == 0x40, "fpe2 encoder clamps >10000 RPM");
    for (uint32_t rpm = 0; rpm <= kFanRpmMax; rpm += 137u) {
        uint8_t b[2] = {0, 0};
        encodeFpe2(rpm, b);
        const uint32_t statsDecoded = (static_cast<uint32_t>(b[0]) << 6) + (b[1] >> 2);
        if (statsDecoded != rpm || decodeFpe2(b) != rpm) {
            CHECK(false, "fpe2 sweep must match Stats getValue() decode exactly");
            break;
        }
    }

    // {fds 16-byte FanTypeDescStruct: type/zone/location/rsvd + 12-byte space-padded name.
    uint8_t desc[kFanDescSize] = {};
    encodeFanDesc(desc, "CPU Fan", kFanDescLocationLeftMidRear);
    CHECK(desc[0] == 0 && desc[1] == 1 && desc[2] == 0x0C && desc[3] == 0,
          "F0ID header is type=0 zone=1 location=0x0C rsvd=0");
    CHECK(std::memcmp(desc + 4, "CPU Fan     ", 12) == 0,
          "F0ID name bytes 4..15 are space-padded 'CPU Fan' for Stats getStringValue()");
    encodeFanDesc(desc, "System Fan", kFanDescLocationRightMidRear);
    CHECK(desc[2] == 0x0E && std::memcmp(desc + 4, "System Fan  ", 12) == 0,
          "F1ID name bytes 4..15 are space-padded 'System Fan' at location 0x0E");
}

}  // namespace

int main() {
    testCpuid();
    testK10Temp();
    testRapl();
    testEncoders();
    testGpuMirrorAndKeys();
    testFanRpm();
    if (fails) {
        std::printf("%d smcphx checks FAILED\n", fails);
        return EXIT_FAILURE;
    }
    std::printf("=== All smcphx tests PASSED ===\n");
    return 0;
}