// SPDX-License-Identifier: MIT
// PhxPmfCore.h -- pure, OS-agnostic runtime ACPI PMF core for PhxCPPC.kext (Item 245).
//
// This file has no IOKit, libkern or libc dependency: the same bytes compile on the host under
// ASan/UBSan (tests/test_phx_pmf_core.cpp) and inside the kext build. The thin bridge in
// PhxCPPC.cpp supplies the two ACPI evaluations and a millisecond clock through Backend.
//
// Contract (verified on the ThinkBook 16 G6+ AHP, Lenovo SSDT OEM Table ID "CB-01"):
//   VPC0.DYTC(0x00000000)  read-only DYTC v5 QUERY (version/caps; DYTC_CMD_QUERY)
//   VPC0.DYTC(0x00000002)  read-only DYTC v5 GET status (function/mode; DYTC_CMD_GET)
//   VPC0.DYTC(0x000FB001)  clear any BIOS MMC override (DYTC SET: function 11, mode 0xF, valid 0)
//   VPC0.DYTC(0x00105001)  enter DUAP (DYTC SET: function 5, mode 0, valid 1; AC 50 W OEM table)
//   VPC0.DYTC(0x0012B001)  enter DUPF (DYTC SET: function 11 MMC, mode 2, valid 1; AC 65 W OEM table)
//   VPC0.DYTC(0x0013B001)  enter DUBT (DYTC SET: function 11 MMC, mode 3, valid 1; AC 22 W OEM table)
//   \_SB.ALIB(0x0C, Buffer(17))  legacy 17-byte STAPM/fPPT/sPPT packet, kept backward-compatible.
//       CB-01 Item 267 RCA: the OEM power path is the 27-byte XSMU packet sent by VPC0.TCAM/DYTC
//       (tags 0x2E/0x26/0x27/0x2C/0x22 -> MP1 0x4A/0x37/0x38/0x3D/0x33), not these ALIB tags
//       0x05/0x06/0x07 (a proven no-op for StapmCurrentLimit on CB-01). The sysctl/encoder remain
//       unchanged for existing tests and ABI compatibility.
//
// Item 267: DYTC v5 command/status bit positions now follow Linux
// drivers/platform/x86/ideapad-laptop.c (DYTC_CMD_* / DYTC_GET_*):
//   command word: bits[3:0] opcode (0 QUERY, 1 SET, 2 GET, 0x1FF RESET); a SET word carries
//                 function bits[15:12], mode bits[19:16], valid bit[20]
//   GET status:   function bits[11:8], mode bits[15:12]; every other bit is a vendor status
//                 field preserved verbatim in `raw` (CB-01 reply 0x0021F501 = function 5,
//                 mode 0xF BALANCE). The old 0x1 "query" was DYTC_CMD_SET and its [3:0]/[5:4]/
//                 [7:6]/[17:16] decode fabricated lapmode/mmc fields that DYTC v5 does not have.
//
// Safety rails enforced here (never EAGAIN: XNU sysctl_root() spins forever on EAGAIN):
//   * ALIB mW is 0 (disabled, no call) or strictly within [15000, 50000]; anything else returns
//     EINVAL and counts in `rejected` without touching the firmware.
//   * DYTC reassert is a strict whitelist: 0 (noop), 1 (DUAP: 0x000FB001 then 0x00105001),
//     2 (DUPF: 0x0012B001), 3 (DUBT: 0x0013B001). No raw 32-bit command can be injected; unknown
//     modes return EINVAL and count in `rejected` without touching the firmware.
//   * Two write actions must be at least 1000 ms apart; a faster request returns EBUSY.
//   * Three consecutive ACPI failures latch `disarmed` (writes return EBUSY) until reset/reboot.
//   * Default state is disabled: probe() only issues read-only queries; no write happens until a
//     sysctl explicitly asks for one.

#ifndef PHX_PMF_CORE_H
#define PHX_PMF_CORE_H

#include <stdint.h>

namespace phxpmf {

// DYTC v5 commands (Linux drivers/platform/x86/ideapad-laptop.c DYTC protocol).
//   0 = QUERY (read-only version/caps reply), 1 = SET (write), 2 = GET (read-only status),
//   0x1FF = RESET (never sent by this core).
constexpr uint32_t kDytcCmdQuery = 0x00000000u;
constexpr uint32_t kDytcCmdSet = 0x00000001u;
constexpr uint32_t kDytcCmdGet = 0x00000002u;
constexpr uint32_t kDytcCmdReset = 0x000001FFu;
// CB-01 SET words verified from the live SSDT-1 VPC0.DYTC ASL: clear MMC override, then enter DUAP
// (function 5, valid 1 -> ITSV |= 0x20, ITSM=5). DUPF/DUBT use the MMC function 11 with mode 2/3:
//   DUPF 0x0012B001 -> ITSV |= 0x800, MMCM=0x15, ITSM=0x15, XSMU [65000, 13, 512, 3751, 10880]
//   DUBT 0x0013B001 -> ITSV |= 0x800, MMCM=0x19, ITSM=0x19, XSMU [22000, 171, 169, 4796, 7936]
// Because ITSV bit 11 (0x800) outranks DUAP's ITSV bit 5 (0x20) in the ASL priority chain, reverting
// from DUPF/DUBT to DUAP must send 0x000FB001 (clear MMC) before 0x00105001 (DUAP).
constexpr uint32_t kDytcCmdClearMmcOverride = 0x000FB001u;
constexpr uint32_t kDytcCmdDuap = 0x00105001u;
constexpr uint32_t kDytcCmdDupf = 0x0012B001u;
constexpr uint32_t kDytcCmdDubt = 0x0013B001u;
// DYTC SET word encoding (Linux DYTC_SET_FUNCTION / DYTC_SET_VALID_CMD / DYTC_CMD_SET):
constexpr uint32_t kDytcOpcodeMask = 0x0000000Fu;
constexpr uint32_t kDytcSetFunctionMask = 0x0000F000u;
constexpr uint32_t kDytcSetFunctionShift = 12u;
constexpr uint32_t kDytcSetModeMask = 0x000F0000u;
constexpr uint32_t kDytcSetModeShift = 16u;
constexpr uint32_t kDytcSetValidMask = 0x00100000u;
constexpr uint32_t kDytcSetValidShift = 20u;

// ALIB power-limit packet (SSDT-DYTC-50W.aml PLVL / firmware A032->A018 contract):
//   { 0x11, 0x00, 0x05, mw_le32, 0x06, mw_le32, 0x07, mw_le32 }
// Tags 0x05 = STAPM, 0x06 = fPPT, 0x07 = sPPT, each little-endian mW. Kept backward-compatible for
// the existing Item 245 sysctl ABI; on CB-01 the OEM modes above use the 27-byte XSMU table via
// VPC0.TCAM instead (see the header contract note).
constexpr uint32_t kAlibFuncPowerLimit = 0x0Cu;
constexpr uint32_t kAlibPacketBytes = 17u;
constexpr uint32_t kAlibMinMw = 15000u;
constexpr uint32_t kAlibMaxMw = 50000u;

constexpr uint32_t kMinWriteCooldownMs = 1000u;
constexpr uint32_t kMaxConsecutiveFailures = 3u;
// Item 248: debug.phx_pmf_dytc_status serves the cached DYTC(2) result and refreshes it at most once
// per TTL. A DYTC(2) evaluation is a live ACPI call that took 0.27-3.63 s on CB-01; the cache keeps
// reads instant and lets the bridge evaluate ACPI outside the PMF state lock.
constexpr uint32_t kStatusCacheTtlMs = 5000u;

// Reassert whitelist (strict enum; a raw DYTC word is never accepted as a mode):
//   0 noop, 1 DUAP (clear MMC then DUAP), 2 DUPF (0x0012B001), 3 DUBT (0x0013B001).
constexpr uint32_t kReassertNoop = 0u;
constexpr uint32_t kReassertDuap = 1u;
constexpr uint32_t kReassertDupf = 2u;
constexpr uint32_t kReassertDubt = 3u;

// Errno values, mirrored from XNU/Linux <sys/errno.h>. EAGAIN (35) is deliberately absent.
constexpr int kErrEIO = 5;
constexpr int kErrEBUSY = 16;
constexpr int kErrEINVAL = 22;
constexpr int kErrENOTSUP = 45;

// DYTC v5 GET status decode (Linux ideapad-laptop.c DYTC_GET_FUNCTION_MASK / DYTC_GET_MODE_MASK):
//   bits [11:8]  function (0 STD, 1 CQL, 6 PSC, 11 MMC; CB-01 DUAP = 5)
//   bits [15:12] mode     (2 PERFORM, 3 LOW_POWER, 0xF BALANCE)
// All other bits are vendor status bits preserved verbatim in DytcStatus::raw; this core never
// interprets them as lapmode or MMC state.
constexpr uint32_t kDytcFunctionMask = 0x00000F00u;
constexpr uint32_t kDytcFunctionShift = 8u;
constexpr uint32_t kDytcModeMask = 0x0000F000u;
constexpr uint32_t kDytcModeShift = 12u;
// Vendor ITSV status lives in bits [31:16]; ITSV bit 11 (0x800) is the MMC override flag set by the
// DUPF/DUBT SET words (CB-01 GET replies 0x08212B01 / 0x08213B01) and cleared by 0x000FB001.
constexpr uint32_t kDytcItsvShift = 16u;
constexpr uint32_t kDytcItsvMmcMask = 0x00000800u;

struct DytcStatus {
    uint32_t raw;       // raw DYTC(2) GET reply, vendor status bits preserved verbatim
    uint32_t function;  // (raw >> 8) & 0xF
    uint32_t mode;      // (raw >> 12) & 0xF
};

// DYTC v5 QUERY (DYTC(0)) result decode (Linux ideapad-laptop.c DYTC_QUERY_*):
//   bits [31:28] revision, bits [27:16] subrevision, bit [8] enabled.
// revision == 0 means the reply is not a DYTC v5 version word (the old DYTC(1) SET probe answered
// 0x0021F502: its high nibble is 0, so every decoded field is 0 = unknown).
constexpr uint32_t kDytcVerRevisionMask = 0xF0000000u;
constexpr uint32_t kDytcVerRevisionShift = 28u;
constexpr uint32_t kDytcVerSubrevisionMask = 0x0FFF0000u;
constexpr uint32_t kDytcVerSubrevisionShift = 16u;
constexpr uint32_t kDytcVerEnabledMask = 0x00000100u;
constexpr uint32_t kDytcVerEnabledShift = 8u;

struct DytcVersion {
    uint32_t raw;
    uint32_t revision;     // (raw >> 28) & 0xF
    uint32_t subrevision;  // (raw >> 16) & 0xFFF
    uint32_t enabled;      // (raw >> 8) & 1
};

// 0 = disabled; nonzero must be in [15000, 50000] mW (hard ceiling aligned with the DUAP 50 W wall).
bool isValidAlibMw(uint32_t mw);

// Fill `out` with the exact 17-byte little-endian ALIB(0x0C) packet. Returns false for mw == 0 or
// any out-of-range value (no packet is ever built for a value the core would reject).
bool encodeAlibPacket(uint32_t mw, uint8_t out[kAlibPacketBytes]);

DytcStatus decodeDytcStatus(uint32_t raw);
DytcVersion decodeDytcVersionInfo(uint32_t raw);
// Packed (revision << 12) | subrevision for a DYTC v5 QUERY reply; 0 (unknown) when
// revision == 0, i.e. the word is not a DYTC v5 version reply.
uint32_t decodeDytcVersion(uint32_t raw);
// Packs the decoded function/mode back into their DYTC GET status bit positions ([11:8]/[15:12]).
uint32_t dytcModePacked(const DytcStatus &s);

bool isAllowedReassertMode(uint32_t mode);
// Returns 0 (noop/invalid/no commands) or 1/2 and fills cmds with the fixed whitelisted sequence
// (DUAP: 0x000FB001 then 0x00105001; DUPF: 0x0012B001; DUBT: 0x0013B001).
uint32_t reassertCommands(uint32_t mode, uint32_t cmds[2]);

struct Backend {
    void *ctx;
    bool (*dytc)(void *ctx, uint32_t cmd, uint32_t *result);
    bool (*alib)(void *ctx, uint32_t func, const uint8_t *packet, uint32_t len);
    uint64_t (*nowMs)(void *ctx);
};

class Core {
public:
    Core();

    void setBackend(const Backend &b);
    void clear();
    void setSupported(bool supported);
    bool supported() const { return supported_; }
    void reset();

    // Read-only probe: DYTC(1) then DYTC(2). Returns 0 or an errno.
    int probe();
    int queryVersion();
    // Force a live DYTC(2) query and refresh the cached status (probe / explicit refresh).
    int refreshStatus();
    // TTL-bounded refresh: returns 0 without an ACPI call while the cached status is fresh.
    int refreshStatusIfStale();
    bool statusCacheFresh() const;
    // True when a TTL refresh is due (cache missing/expired and the last attempt is at least TTL old,
    // so failed DYTC(2) attempts are bounded to one per TTL as well).
    bool statusRefreshDue() const;
    bool statusCacheValid() const { return statusValid_; }
    uint64_t statusFetchedMs() const { return statusFetchedMs_; }
    // Bridge helpers so the slow ACPI DYTC(2) evaluation can run outside the state lock: the bridge
    // evaluates the backend, then commits the result here under the state lock.
    void commitStatusSuccess(uint32_t raw);
    void commitStatusFailure(uint32_t err);
    void invalidateStatusCache();

    // Opt-in write actions. Return 0 or errno (EINVAL / EBUSY / ENOTSUP / EIO).
    int reassertDytc(uint32_t mode);
    int applyAlibMw(uint32_t mw);

    uint32_t dytcVerRaw() const { return dytcVerRaw_; }
    uint32_t dytcStatusRaw() const { return status_.raw; }
    uint32_t dytcMode() const { return dytcMode_; }
    uint32_t alibMw() const { return alibMw_; }
    uint32_t applies() const { return applies_; }
    uint32_t errors() const { return errors_; }
    uint32_t rejected() const { return rejected_; }
    uint32_t lastErr() const { return lastErr_; }
    uint32_t consecutiveErrors() const { return consecutiveErrors_; }
    bool disarmed() const { return disarmed_; }
    bool hasWritten() const { return hasWritten_; }
    uint64_t lastWriteMs() const { return lastWriteMs_; }
    const DytcStatus &status() const { return status_; }

private:
    void noteSuccess();
    void noteFailure(uint32_t err);
    bool cooldownActive(uint64_t now) const;
    bool dytcCall(uint32_t cmd, uint32_t *result);
    uint64_t nowMs() const;

    Backend backend_;
    bool hasBackend_;
    bool supported_;
    DytcStatus status_;
    uint64_t statusFetchedMs_;
    uint64_t statusAttemptMs_;
    bool statusValid_;
    bool statusAttempted_;
    uint32_t dytcVerRaw_;
    uint32_t dytcMode_;
    uint32_t alibMw_;
    uint32_t applies_;
    uint32_t errors_;
    uint32_t rejected_;
    uint32_t lastErr_;
    uint32_t consecutiveErrors_;
    bool disarmed_;
    bool hasWritten_;
    uint64_t lastWriteMs_;
};

} // namespace phxpmf

#endif // PHX_PMF_CORE_H
