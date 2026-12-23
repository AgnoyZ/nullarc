// SPDX-License-Identifier: MIT
// PhxPmfCore.cpp -- pure runtime ACPI PMF core (see PhxPmfCore.h).

#include "PhxPmfCore.h"

namespace phxpmf {

bool isValidAlibMw(uint32_t mw) {
    return mw == 0u || (mw >= kAlibMinMw && mw <= kAlibMaxMw);
}

bool encodeAlibPacket(uint32_t mw, uint8_t out[kAlibPacketBytes]) {
    if (!out || mw == 0u || !isValidAlibMw(mw))
        return false;
    const uint8_t le[4] = {
        static_cast<uint8_t>(mw & 0xFFu),
        static_cast<uint8_t>((mw >> 8) & 0xFFu),
        static_cast<uint8_t>((mw >> 16) & 0xFFu),
        static_cast<uint8_t>((mw >> 24) & 0xFFu),
    };
    out[0] = 0x11u;
    out[1] = 0x00u;
    out[2] = 0x05u;   // STAPM
    out[3] = le[0];
    out[4] = le[1];
    out[5] = le[2];
    out[6] = le[3];
    out[7] = 0x06u;   // fPPT
    out[8] = le[0];
    out[9] = le[1];
    out[10] = le[2];
    out[11] = le[3];
    out[12] = 0x07u;  // sPPT
    out[13] = le[0];
    out[14] = le[1];
    out[15] = le[2];
    out[16] = le[3];
    return true;
}

DytcStatus decodeDytcStatus(uint32_t raw) {
    DytcStatus s;
    s.raw = raw;
    s.function = (raw & kDytcFunctionMask) >> kDytcFunctionShift;
    s.mode = (raw & kDytcModeMask) >> kDytcModeShift;
    return s;
}

DytcVersion decodeDytcVersionInfo(uint32_t raw) {
    DytcVersion v;
    v.raw = raw;
    v.revision = (raw & kDytcVerRevisionMask) >> kDytcVerRevisionShift;
    if (v.revision == 0u) {
        // Not a DYTC v5 QUERY reply: keep `raw` only, never fabricate rev/subrev/enable fields.
        v.subrevision = 0u;
        v.enabled = 0u;
        return v;
    }
    v.subrevision = (raw & kDytcVerSubrevisionMask) >> kDytcVerSubrevisionShift;
    v.enabled = (raw & kDytcVerEnabledMask) >> kDytcVerEnabledShift;
    return v;
}

uint32_t decodeDytcVersion(uint32_t raw) {
    const DytcVersion v = decodeDytcVersionInfo(raw);
    if (v.revision == 0u)
        return 0u;
    return ((v.revision & 0xFu) << 12) | (v.subrevision & 0xFFFu);
}

uint32_t dytcModePacked(const DytcStatus &s) {
    return ((s.function << kDytcFunctionShift) & kDytcFunctionMask) |
           ((s.mode << kDytcModeShift) & kDytcModeMask);
}

bool isAllowedReassertMode(uint32_t mode) {
    switch (mode) {
    case kReassertNoop:
    case kReassertDuap:
    case kReassertDupf:
    case kReassertDubt:
        return true;
    default:
        return false;
    }
}

uint32_t reassertCommands(uint32_t mode, uint32_t cmds[2]) {
    if (!cmds)
        return 0u;
    cmds[0] = 0u;
    cmds[1] = 0u;
    switch (mode) {
    case kReassertDuap:
        cmds[0] = kDytcCmdClearMmcOverride;
        cmds[1] = kDytcCmdDuap;
        return 2u;
    case kReassertDupf:
        cmds[0] = kDytcCmdDupf;
        return 1u;
    case kReassertDubt:
        cmds[0] = kDytcCmdDubt;
        return 1u;
    default:
        return 0u;
    }
}

Core::Core() {
    reset();
}

void Core::reset() {
    backend_.ctx = nullptr;
    backend_.dytc = nullptr;
    backend_.alib = nullptr;
    backend_.nowMs = nullptr;
    hasBackend_ = false;
    supported_ = false;
    status_.raw = 0u;
    status_.function = 0u;
    status_.mode = 0u;
    statusFetchedMs_ = 0u;
    statusAttemptMs_ = 0u;
    statusValid_ = false;
    statusAttempted_ = false;
    dytcVerRaw_ = 0u;
    dytcMode_ = 0u;
    alibMw_ = 0u;
    applies_ = 0u;
    errors_ = 0u;
    rejected_ = 0u;
    lastErr_ = 0u;
    consecutiveErrors_ = 0u;
    disarmed_ = false;
    hasWritten_ = false;
    lastWriteMs_ = 0u;
}

void Core::setBackend(const Backend &b) {
    backend_ = b;
    hasBackend_ = b.dytc != nullptr || b.alib != nullptr || b.nowMs != nullptr;
}

void Core::clear() {
    reset();
}

void Core::setSupported(bool supported) {
    supported_ = supported;
}

uint64_t Core::nowMs() const {
    if (!hasBackend_ || !backend_.nowMs)
        return 0u;
    return backend_.nowMs(backend_.ctx);
}

bool Core::cooldownActive(uint64_t now) const {
    if (!hasWritten_)
        return false;
    if (now < lastWriteMs_)
        return true;
    return (now - lastWriteMs_) < static_cast<uint64_t>(kMinWriteCooldownMs);
}

void Core::noteSuccess() {
    consecutiveErrors_ = 0u;
    lastErr_ = 0u;
}

void Core::noteFailure(uint32_t err) {
    errors_++;
    lastErr_ = err;
    if (consecutiveErrors_ < 0xFFFFFFFFu)
        consecutiveErrors_++;
    if (consecutiveErrors_ >= kMaxConsecutiveFailures)
        disarmed_ = true;
}

bool Core::dytcCall(uint32_t cmd, uint32_t *result) {
    if (!hasBackend_ || !backend_.dytc)
        return false;
    return backend_.dytc(backend_.ctx, cmd, result);
}

int Core::queryVersion() {
    if (!supported_ || !hasBackend_ || !backend_.dytc)
        return kErrENOTSUP;
    uint32_t raw = 0u;
    if (!dytcCall(kDytcCmdQuery, &raw)) {
        noteFailure(kErrEIO);
        return kErrEIO;
    }
    dytcVerRaw_ = raw;
    noteSuccess();
    return 0;
}

void Core::commitStatusSuccess(uint32_t raw) {
    status_ = decodeDytcStatus(raw);
    dytcMode_ = dytcModePacked(status_);
    statusFetchedMs_ = nowMs();
    statusAttemptMs_ = statusFetchedMs_;
    statusValid_ = true;
    statusAttempted_ = true;
    noteSuccess();
}

void Core::commitStatusFailure(uint32_t err) {
    statusValid_ = false;
    statusAttemptMs_ = nowMs();
    statusAttempted_ = true;
    noteFailure(err);
}

void Core::invalidateStatusCache() {
    statusValid_ = false;
    statusFetchedMs_ = 0u;
    statusAttemptMs_ = nowMs();
    statusAttempted_ = true;
}

bool Core::statusCacheFresh() const {
    if (!statusValid_)
        return false;
    const uint64_t now = nowMs();
    if (now < statusFetchedMs_)
        return false;
    return (now - statusFetchedMs_) < static_cast<uint64_t>(kStatusCacheTtlMs);
}

bool Core::statusRefreshDue() const {
    if (statusCacheFresh())
        return false;
    if (!statusAttempted_)
        return true;
    const uint64_t now = nowMs();
    if (now < statusAttemptMs_)
        return true;
    return (now - statusAttemptMs_) >= static_cast<uint64_t>(kStatusCacheTtlMs);
}

int Core::refreshStatus() {
    if (!supported_ || !hasBackend_ || !backend_.dytc)
        return kErrENOTSUP;
    uint32_t raw = 0u;
    if (!dytcCall(kDytcCmdGet, &raw)) {
        commitStatusFailure(kErrEIO);
        return kErrEIO;
    }
    commitStatusSuccess(raw);
    return 0;
}

int Core::refreshStatusIfStale() {
    if (!supported_ || !hasBackend_ || !backend_.dytc)
        return kErrENOTSUP;
    if (statusCacheFresh())
        return 0;
    return refreshStatus();
}

int Core::probe() {
    if (!supported_ || !hasBackend_ || !backend_.dytc)
        return kErrENOTSUP;
    int rc = queryVersion();
    if (rc != 0)
        return rc;
    return refreshStatus();
}

int Core::reassertDytc(uint32_t mode) {
    if (mode == kReassertNoop)
        return 0;
    if (!isAllowedReassertMode(mode)) {
        rejected_++;
        return kErrEINVAL;
    }
    if (!supported_ || !hasBackend_ || !backend_.dytc)
        return kErrENOTSUP;
    if (disarmed_)
        return kErrEBUSY;
    uint32_t cmds[2] = {0u, 0u};
    const uint32_t n = reassertCommands(mode, cmds);
    if (n == 0u) {
        rejected_++;
        return kErrEINVAL;
    }
    const uint64_t now = nowMs();
    if (cooldownActive(now))
        return kErrEBUSY;
    for (uint32_t i = 0u; i < n; i++) {
        if (!dytcCall(cmds[i], nullptr)) {
            noteFailure(kErrEIO);
            return kErrEIO;
        }
    }
    noteSuccess();
    applies_++;
    lastWriteMs_ = now;
    hasWritten_ = true;
    // Item 248: refresh the cached DYTC status after every successful apply. Best effort: a failed
    // status query must not turn a completed apply into a write failure; invalidate the cache so the
    // next dytc_status read retries through the normal refresh path.
    uint32_t raw = 0u;
    if (dytcCall(kDytcCmdGet, &raw)) {
        commitStatusSuccess(raw);
    } else {
        invalidateStatusCache();
    }
    return 0;
}

int Core::applyAlibMw(uint32_t mw) {
    if (mw == 0u) {
        alibMw_ = 0u;
        return 0;
    }
    if (!isValidAlibMw(mw)) {
        rejected_++;
        return kErrEINVAL;
    }
    if (!supported_ || !hasBackend_ || !backend_.alib)
        return kErrENOTSUP;
    if (disarmed_)
        return kErrEBUSY;
    const uint64_t now = nowMs();
    if (cooldownActive(now))
        return kErrEBUSY;
    uint8_t packet[kAlibPacketBytes];
    if (!encodeAlibPacket(mw, packet)) {
        rejected_++;
        return kErrEINVAL;
    }
    if (!backend_.alib(backend_.ctx, kAlibFuncPowerLimit, packet, kAlibPacketBytes)) {
        noteFailure(kErrEIO);
        return kErrEIO;
    }
    noteSuccess();
    applies_++;
    lastWriteMs_ = now;
    hasWritten_ = true;
    alibMw_ = mw;
    return 0;
}

} // namespace phxpmf
