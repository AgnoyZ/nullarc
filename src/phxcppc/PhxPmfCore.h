// SPDX-License-Identifier: MIT
// PhxPmfCore.h -- pure, OS-agnostic runtime ACPI PMF core for PhxCPPC.kext (Item 245).
//
// This file has no IOKit, libkern or libc dependency: the same bytes compile on the host under
// ASan/UBSan (tests/test_phx_pmf_core.cpp) and inside the kext build. The thin bridge in
// PhxCPPC.cpp supplies the two ACPI evaluations and a millisecond clock through Backend.
//
// Contract (verified on the ThinkBook 16 G6+ AHP, Lenovo SSDT OEM Table ID "CB-01"):
//   VPC0.DYTC(0x00000001)  read-only DYTC version/caps query
//   VPC0.DYTC(0x00000002)  read-only DYTC v5 status query (function/mode/lapmode/MMC)
//   VPC0.DYTC(0x000FB001)  clear any BIOS MMC override
//   VPC0.DYTC(0x00105001)  enter DUAP (AC 50 W SPL/sPPT, 65 W fPPT)
//   \_SB.ALIB(0x0C, Buffer(17))  equalized SMU13 STAPM = fPPT = sPPT power limit in mW
//
// Safety rails enforced here (never EAGAIN: XNU sysctl_root() spins forever on EAGAIN):
//   * ALIB mW is 0 (disabled, no call) or strictly within [15000, 50000]; anything else returns
//     EINVAL and counts in `rejected` without touching the firmware.
//   * DYTC reassert is whitelisted to 0 (noop) and 1 (DUAP: 0x000FB001 then 0x00105001). No raw
//     32-bit command can be injected; unknown modes return EINVAL.
//   * Two write actions must be at least 1000 ms apart; a faster request returns EBUSY.
//   * Three consecutive ACPI failures latch `disarmed` (writes return EBUSY) until reset/reboot.
//   * Default state is disabled: probe() only issues read-only queries; no write happens until a
//     sysctl explicitly asks for one.

#ifndef PHX_PMF_CORE_H
#define PHX_PMF_CORE_H

#include <stdint.h>

namespace phxpmf {

// DYTC v5 commands (Linux drivers/platform/x86/ideapad-laptop.c DYTC protocol).
constexpr uint32_t kDytcCmdQuery = 0x00000001u;
constexpr uint32_t kDytcCmdGet = 0x00000002u;
// The two CB-01 words verified by SSDT-DYTC-50W.aml: clear MMC override, then enter DUAP.
constexpr uint32_t kDytcCmdClearMmcOverride = 0x000FB001u;
constexpr uint32_t kDytcCmdDuap = 0x00105001u;

// ALIB power-limit packet (SSDT-DYTC-50W.aml PLVL / firmware A032->A018 contract):
//   { 0x11, 0x00, 0x05, mw_le32, 0x06, mw_le32, 0x07, mw_le32 }
// Tags 0x05 = STAPM, 0x06 = fPPT, 0x07 = sPPT, each little-endian mW.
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

// Reassert whitelist. Modes 2/3 (Balanced/Quiet) are intentionally not accepted: only the DUAP
// encoding is verified on CB-01.
constexpr uint32_t kReassertNoop = 0u;
constexpr uint32_t kReassertDuap = 1u;

// Errno values, mirrored from XNU/Linux <sys/errno.h>. EAGAIN (35) is deliberately absent.
constexpr int kErrEIO = 5;
constexpr int kErrEBUSY = 16;
constexpr int kErrEINVAL = 22;
constexpr int kErrENOTSUP = 45;

// DYTC v5 status decode (Linux ideapad-laptop DYTC v5 bit positions):
//   bits [3:0]  function (0 STD, 1 CQL, 2 MMC, 6 PSC)
//   bits [5:4]  mode     (1 balance, 2 performance, 3 quiet)
//   bits [7:6]  lapmode
//   bits [17:16] mmc
constexpr uint32_t kDytcFunctionMask = 0x0000000Fu;
constexpr uint32_t kDytcModeMask = 0x00000030u;
constexpr uint32_t kDytcModeShift = 4u;
constexpr uint32_t kDytcLapmodeMask = 0x000000C0u;
constexpr uint32_t kDytcLapmodeShift = 6u;
constexpr uint32_t kDytcMmcMask = 0x00030000u;
constexpr uint32_t kDytcMmcShift = 16u;

struct DytcStatus {
    uint32_t raw;
    uint32_t function;
    uint32_t mode;
    uint32_t lapmode;
    uint32_t mmc;
};

// 0 = disabled; nonzero must be in [15000, 50000] mW (hard ceiling aligned with the DUAP 50 W wall).
bool isValidAlibMw(uint32_t mw);

// Fill `out` with the exact 17-byte little-endian ALIB(0x0C) packet. Returns false for mw == 0 or
// any out-of-range value (no packet is ever built for a value the core would reject).
bool encodeAlibPacket(uint32_t mw, uint8_t out[kAlibPacketBytes]);

DytcStatus decodeDytcStatus(uint32_t raw);
uint32_t decodeDytcVersion(uint32_t raw);
uint32_t dytcModePacked(const DytcStatus &s);

bool isAllowedReassertMode(uint32_t mode);
// Returns 0 (invalid/no commands) or 2 and fills cmds for the whitelisted mode.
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
