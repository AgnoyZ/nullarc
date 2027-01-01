// SPDX-License-Identifier: MIT
// PhxDebugClient.cpp — selectors 100..113: root AND phxdebug=1, exactly the live kext's gate. Selector 114 is
// split: op 0 (first-fault snapshot) keeps that debugAllowed() gate, while op 1 (Item 268 log-ring readout) is
// root-only, needs no phxdebug=1, and is compiled in even when PHX_DEBUG_SELECTORS == 0 (read-only, bounded,
// allocation-free, no GPU hardware access).
//
// These are the selectors tools/phxctl/{vcnboot,vcndecode} and the bring-up scripts drive: a register read or
// write, a VRAM dword, a doorbell, a system-memory window, the PSP GPCOM ring, and the one SMU mailbox. They are
// marshalling: the PSP/SMU register sequences live in PhxBringupService.cpp (the equivalent of the pinned file's
// owner methods), and the SMU lock they take is the ip::Device's own smuLock, so a debug message and the PM tick
// cannot interleave in the mailbox.
#include "PhxNativeClient.h"
#include "../core/phx_log_ring.h"
#include <string.h>

using namespace phx::v2;

static_assert(sizeof(phxn_log_entry) == sizeof(phx_log_ring_entry), "ABI log entry matches the core ring entry");
static_assert(sizeof(phxn_log_entry) == 192, "log ring entry is 192 B");

// Item 268: selector 114 op 1 — read-only bounded snapshot of the in-kernel 12 KiB static log ring (64 x 192 B).
// Root-only (privileged_); it does NOT require phxdebug=1 and is compiled in even when PHX_DEBUG_SELECTORS == 0,
// like selectors 128/129: it is strictly read-only, bounded, allocation-free and never touches GPU hardware.
// Copies at most maxEntries entries directly into structureOutput; no stack array of entries, no writes.
// macOS IOKit switches structureOutput > 4096 B to an out-of-line structureOutputDescriptor, which op 1 rejects,
// so a single call is capped at kMaxInlineEntries = 21 (21 * 192 = 4032 B <= 4096 B; PHXN_LOG_RING_MAX_INLINE_ENTRIES);
// callers paginate with from_seq = last returned entry.seq + 1.
static constexpr uint64_t kMaxInlineEntries = PHXN_LOG_RING_MAX_INLINE_ENTRIES;
static_assert(kMaxInlineEntries == 21 && kMaxInlineEntries * sizeof(phxn_log_entry) <= 4096,
              "single-call log-ring readout must stay inline (<= 4096 B)");
IOReturn IOAccelPhxNativeClient::doDbgLogRing(IOExternalMethodArguments *a) {
    if (a->scalarInputCount != 3 || a->scalarOutputCount != 6 || a->structureInputSize != 0 ||
        a->structureInputDescriptor || a->structureOutputDescriptor || !a->structureOutput)
        return kIOReturnBadArgument;
    const uint64_t fromSeq = a->scalarInput[1];
    const uint64_t maxEntries = a->scalarInput[2];
    if (maxEntries < 1 || maxEntries > kMaxInlineEntries ||
        a->structureOutputSize != maxEntries * sizeof(phxn_log_entry))
        return kIOReturnBadArgument;
    struct phx_log_ring_info ri;
    if (!phx_log_ring_get_info(&ri)) return kIOReturnError;
    uint64_t start = fromSeq ? fromSeq : ri.first_seq;
    if (start && start < ri.first_seq) start = ri.first_seq;
    uint64_t copied = 0;
    for (uint64_t seq = start; start && seq <= ri.last_seq && copied < maxEntries; seq++) {
        struct phx_log_ring_entry e;
        if (!phx_log_ring_read(seq, &e)) continue;
        bcopy(&e, static_cast<uint8_t *>(a->structureOutput) + copied * sizeof(phxn_log_entry),
              sizeof(phxn_log_entry));
        copied++;
    }
    for (uint32_t i = 0; i < 6; i++) a->scalarOutput[i] = 0;
    a->scalarOutput[0] = 0x50484C31u;   // 'PHL1': proves selector 114 op 1 answers, also when the ring is empty
    a->scalarOutput[1] = ri.last_seq;
    a->scalarOutput[2] = ri.first_seq;
    a->scalarOutput[3] = ri.count;
    a->scalarOutput[4] = ri.capacity;
    a->scalarOutput[5] = copied;
    return kIOReturnSuccess;
}

#if PHX_DEBUG_SELECTORS

// The SMU driver table page (smu13's kSmuTableVramOff): a PSP ring over it would corrupt the PMFW table.
static constexpr uint64_t kSmuTableOff = 0x1200000ull;
static constexpr uint64_t kSmuTableLen = 0x1000ull;

static bool shape(const IOExternalMethodArguments *a, uint32_t sin, uint32_t sout, uint32_t stin, uint32_t stout) {
    return a->scalarInputCount == sin && a->scalarOutputCount == sout && a->structureInputSize == stin &&
           a->structureOutputSize == stout && !a->structureInputDescriptor && !a->structureOutputDescriptor;
}

IOReturn IOAccelPhxNativeClient::doDbgSmu(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 2, 2, 0, 0) || a->scalarInput[1] > 0xFFFFFFFFull) return kIOReturnBadArgument;
    switch (a->scalarInput[0]) {
    case PHX_PPSMC_TestMessage:
    case PHX_PPSMC_GetPmfwVersion:
    case PHX_PPSMC_GetDriverIfVersion:
    case PHX_PPSMC_GetEnabledSmuFeatures:
    case PHX_PPSMC_AllowGfxOff:
    case PHX_PPSMC_DisallowGfxOff:
    case PHX_PPSMC_EnableGfxImu:
    case PHX_PPSMC_GetGfxclkFrequency:
    case PHX_PPSMC_GetFclkFrequency:
    case PHX_PPSMC_SetHardMinGfxClk:
    case PHX_PPSMC_SetSoftMaxGfxClk:
    case PHX_PPSMC_SetHardMinFclkByFreq:
    case PHX_PPSMC_SetSoftMaxFclkByFreq:
    case PHX_PPSMC_SetHardMinSocclkByFreq:
    case PHX_PPSMC_SetSoftMaxSocclkByFreq:
    case 0x06u:   // PowerDownVcn (stage34's allow-list)
    case 0x07u:   // PowerUpVcn
        break;
    default:
        return kIOReturnNotPermitted;
    }
    uint32_t resp = 0, after = 0;
    phx::ip::Device &dev = owner_->ipDevice();
    // Wake GFX before the mailbox: the SMU may power the block back up as part of the message's effect. Rank
    // order is Client (controller) -> SMU leaf, exactly the debug path's documented order.
    PhxBringup::GfxoffGuard hold(owner_);
    if (!hold.ok) return kIOReturnBusy;
    phx_os_mutex_lock(dev.smuLock);
    const IOReturn r = owner_->smuMessage(static_cast<uint32_t>(a->scalarInput[0]),
                                          static_cast<uint32_t>(a->scalarInput[1]), &resp, &after);
    phx_os_mutex_unlock(dev.smuLock);
    a->scalarOutput[0] = resp;
    a->scalarOutput[1] = after;
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgPspRing(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 2, 4, 0, 0)) return kIOReturnBadArgument;
    // The ring + cmd + fence region (48 KiB) must not overlap the SMU driver table page: a ring over the PMFW's
    // table would zero it on creation and the next SMU transfer would land in the ring.
    const uint64_t carve = a->scalarInput[1];
    if (a->scalarInput[0] == 1 && carve < kSmuTableOff + kSmuTableLen &&
        carve + PHX_PSP_FENCE_REL + 0x1000 > kSmuTableOff)
        return kIOReturnExclusiveAccess;
    uint64_t out[4] = {0, 0, 0, 0};
    const IOReturn r = owner_->pspRing(static_cast<uint32_t>(a->scalarInput[0]), carve, out);
    for (int i = 0; i < 4; i++) a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgVramRead(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (a->scalarInputCount != 2 || a->scalarOutputCount != 0 || a->structureInputSize != 0)
        return kIOReturnBadArgument;
    const uint64_t off = a->scalarInput[0], count = a->scalarInput[1];
    if (count < 1 || count > 256 || off > 0xFFFFFFFFull || a->structureOutputSize != count * 4)
        return kIOReturnBadArgument;
    return owner_->vramRead(static_cast<uint32_t>(off), static_cast<uint32_t>(count),
                            static_cast<uint32_t *>(a->structureOutput));
}

IOReturn IOAccelPhxNativeClient::doDbgPspSubmit(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 1, 4, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull) return kIOReturnBadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    const IOReturn r = owner_->pspSubmit(static_cast<uint32_t>(a->scalarInput[0]), out);
    for (int i = 0; i < 4; i++) a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgFwStage(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (a->scalarInputCount != 1 || a->scalarOutputCount != 0 || a->structureOutputSize != 0)
        return kIOReturnBadArgument;
    if (a->structureInputDescriptor || !a->structureInput || a->structureInputSize == 0 ||
        a->structureInputSize > 4096 || a->scalarInput[0] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    return owner_->fwStage(static_cast<uint32_t>(a->scalarInput[0]), a->structureInput, a->structureInputSize);
}

IOReturn IOAccelPhxNativeClient::doDbgLoadIpFw(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 3, 4, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull ||
        a->scalarInput[2] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    const IOReturn r = owner_->loadIpFw(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]),
                                        static_cast<uint32_t>(a->scalarInput[2]), out);
    for (int i = 0; i < 4; i++) a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgPspCtl(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 2, 4, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    uint64_t out[4] = {0, 0, 0, 0};
    const IOReturn r = owner_->pspCtl(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]), out);
    for (int i = 0; i < 4; i++) a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgPspRaw(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 7, 4, 0, 0)) return kIOReturnBadArgument;
    uint32_t w[6];
    for (int i = 0; i < 6; i++) w[i] = static_cast<uint32_t>(a->scalarInput[i + 1]);
    uint64_t out[4] = {0, 0, 0, 0};
    const IOReturn r = owner_->pspRaw(static_cast<uint32_t>(a->scalarInput[0]), w, out);
    for (int i = 0; i < 4; i++) a->scalarOutput[i] = out[i];
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgWriteReg(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    const bool okShape = shape(a, 2, 1, 0, 0) || shape(a, 3, 1, 0, 0);
    if (!okShape || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    const bool noReadback = (a->scalarInputCount == 3 && a->scalarInput[2] != 0);
    uint32_t rb = 0;
    // The write targets BAR0: wake GFX first, and refuse (EBUSY) if it cannot be proven powered.
    PhxBringup::GfxoffGuard hold(owner_);
    if (!hold.ok) return kIOReturnBusy;
    const IOReturn r = owner_->writeReg(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]),
                                        noReadback ? nullptr : &rb);
    a->scalarOutput[0] = noReadback ? 0ull : rb;
    return r;
}

IOReturn IOAccelPhxNativeClient::doDbgVramWrite(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 2, 0, 0, 0) || a->scalarInput[0] > 0xFFFFFFFFull || a->scalarInput[1] > 0xFFFFFFFFull)
        return kIOReturnBadArgument;
    return owner_->vramWrite(static_cast<uint32_t>(a->scalarInput[0]), static_cast<uint32_t>(a->scalarInput[1]));
}

IOReturn IOAccelPhxNativeClient::doDbgDoorbell(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 3, 0, 0, 0)) return kIOReturnBadArgument;
    // A doorbell write can wake a ring whose CP sits behind a parked GFX: fail closed (EBUSY) unless GFX is up.
    // Default off: disallow() is the lock-free NotNeeded fast path and takes no MMIO/SMU.
    PhxBringup::GfxoffGuard hold(owner_);
    if (!hold.ok) return kIOReturnBusy;
    return owner_->doorbellWrite(a->scalarInput[0], a->scalarInput[1] | (a->scalarInput[2] << 32));
}

IOReturn IOAccelPhxNativeClient::doDbgSysMem(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 3, 2, 0, 0)) return kIOReturnBadArgument;
    return owner_->sysMem(a->scalarInput[0], a->scalarInput[1], a->scalarInput[2], &a->scalarOutput[0], &a->scalarOutput[1]);
}

IOReturn IOAccelPhxNativeClient::doDbgAdoptQueue(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 6, 0, 0, 0)) return kIOReturnBadArgument;
    return owner_->adoptQueue(a->scalarInput);
}

IOReturn IOAccelPhxNativeClient::doDbgClaim(IOExternalMethodArguments *a) {
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 1, 0, 0, 0) || a->scalarInput[0] != 1) return kIOReturnBadArgument;
    return owner_->claimAccel();
}

#else   // PHX_DEBUG_SELECTORS: a release kext drops the whole block; the dispatcher still answers
IOReturn IOAccelPhxNativeClient::doDbgSmu(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgPspRing(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgVramRead(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgPspSubmit(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgFwStage(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgLoadIpFw(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgPspCtl(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgPspRaw(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgWriteReg(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgVramWrite(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgDoorbell(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgSysMem(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgAdoptQueue(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
IOReturn IOAccelPhxNativeClient::doDbgClaim(IOExternalMethodArguments *) { return kIOReturnUnsupported; }
#endif

// The first-fault snapshot, packed for exactly 16 scalar outputs (see PhxNativeABI.h's selector comment). Read
// only: nothing here captures, resets, clears or writes. A healthy device answers magic + valid == 0.
#if PHX_DEBUG_SELECTORS
static uint64_t faultNameWord(const char name[16], uint32_t word) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < 8; i++) v |= static_cast<uint64_t>(static_cast<uint8_t>(name[word * 8 + i])) << (8 * i);
    return v;
}
#endif

// Selector 114 has two ops with deliberately different gates:
//   op 1 (log ring, Item 268): root-only (privileged_); no phxdebug=1 and compiled in every build. Strictly
//        read-only, bounded, allocation-free, never touches GPU hardware.
//   op 0 (first-fault snapshot): the original gate -- debugAllowed() (privileged_ AND phxdebug=1) and only when
//        PHX_DEBUG_SELECTORS is compiled in.
IOReturn IOAccelPhxNativeClient::doDbgFault(IOExternalMethodArguments *a) {
    if (a->scalarInputCount >= 1 && a->scalarInput[0] == 1) {
        if (!privileged_) return kIOReturnNotPrivileged;
        return doDbgLogRing(a);
    }
#if PHX_DEBUG_SELECTORS
    if (!debugAllowed()) return owner_->debugEnabled() ? kIOReturnNotPrivileged : kIOReturnUnsupported;
    if (!shape(a, 1, 16, 0, 0) || a->scalarInput[0] != 0) return kIOReturnBadArgument;
    phx::sched::Fault f{};
    const bool valid = owner_->faultSnapshot(&f);
    for (uint32_t i = 0; i < 16; i++) a->scalarOutput[i] = 0;
    a->scalarOutput[0] = 0x50484631u;   // 'PHF1': proves selector 114 answers, also when nothing was captured
    if (!valid) return kIOReturnSuccess;
    a->scalarOutput[1] = static_cast<uint64_t>(f.valid & 0xFFu) | (static_cast<uint64_t>(f.reason & 0xFFu) << 8) |
                         (static_cast<uint64_t>(f.queue <= 1 ? f.queue : 0xFFu) << 16) |
                         (static_cast<uint64_t>(f.stage & 0xFFu) << 24);
    a->scalarOutput[2] = f.generation;
    a->scalarOutput[3] = f.seq;
    a->scalarOutput[4] = f.fence;
    a->scalarOutput[5] = f.vmid;
    a->scalarOutput[6] = static_cast<uint64_t>(static_cast<int64_t>(f.pid));
    a->scalarOutput[7] = f.nowNs;
    a->scalarOutput[8] = f.submitNs;
    a->scalarOutput[9] = static_cast<uint64_t>(f.resets) | (static_cast<uint64_t>(f.laterEvents) << 32);
    a->scalarOutput[10] = static_cast<uint64_t>(f.head) | (static_cast<uint64_t>(f.tail) << 32);
    a->scalarOutput[11] = static_cast<uint64_t>(f.wptr) | (static_cast<uint64_t>(f.doneEnd) << 32);
    a->scalarOutput[12] = f.vmCtx;
    a->scalarOutput[13] = f.vmLastSeq;
    a->scalarOutput[14] = faultNameWord(f.name, 0);
    a->scalarOutput[15] = faultNameWord(f.name, 1);
    return kIOReturnSuccess;
#else
    return kIOReturnUnsupported;
#endif
}
