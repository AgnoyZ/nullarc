// SPDX-License-Identifier: MIT
// uma_pool.cpp — see mm/uma_pool.h. Pure C++17 over os_iface; compiles -nostdinc++ -fno-rtti -fno-exceptions.
#include "uma_pool.h"
#include "../phx_atomic.h"

namespace phx {
namespace mm {

namespace {
void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = static_cast<uint8_t>(v >> (8 * i)); }
void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = static_cast<uint8_t>(v >> (8 * i)); }
const uint32_t kBootArgsImageBytes = 4096;
const uint32_t kMaxEfiDescs = 512;              // classifyBootMap's own limit
const uint32_t kMapImageBytes = kMaxEfiDescs * 40u;
const uint32_t kDescStride = 40u;               // sizeof(EFI_MEMORY_DESCRIPTOR) on x86_64
} // namespace

Status UmaPool::init(phx_os_ctx *os, RetireSource *retire) {
    os_ = os; retire_ = retire;
    umaLock_ = phx_os_mutex_alloc(os_, "phx_uma", PHX_OS_RANK_UMA);
    return umaLock_ ? Status::Ok : Status::NoMemory;
}

void UmaPool::destroy() {
    if (umaLock_) { phx_os_mutex_free(umaLock_); umaLock_ = nullptr; }
    pool_.reset();
    activeMode_ = 0;
}

// ---- the boot-args image the pinned classifyBootMap() reads ---------------------------------------------
// phx::uma::classifyBootMap(bootArgs, 4096, mapBytes, mapLen, mapPhys, base, len) is kept byte-exact from the
// pinned header (the function tools/build34_uma_boot_map.c verifies). os_iface hands out the EFI map as TYPED
// descriptors (a copy, never a kernel struct), so this rebuilds the two byte images it reads: a 4096-byte
// boot_args carrying the fields it checks (Revision 1, Version 2, EFI mode 64, and the map address / size /
// stride / version at 1032..1044) and the packed 40-byte descriptors. Nothing else of boot_args is consulted.
// Both images live in one SYS_PAGES block (24 KiB: too large for a kernel stack, G4 caps frames at 1024 bytes).
bool UmaPool::classifyWindows(const FbGeometry &fb, Probe *out) {
    phx_os_efi_desc descs[16];   // 640 B on the stack (G4 caps frames at 1024): drained 16 at a time into the image
    const uint32_t count = phx_os_bootargs_efi_map(os_, nullptr, 0);
    if (!count || count > kMaxEfiDescs) {
        out->pilotHostStatus = out->fullHostStatus = count
            ? phx::uma::HostExclusionStatus::Refused
            : phx::uma::HostExclusionStatus::BootArgsUnavailable;
        return false;
    }
    phx_os_mem *img = nullptr;
    if (phx_os_mem_alloc(os_, PHX_OS_MEM_SYS_PAGES, kBootArgsImageBytes + kMapImageBytes, PHX_OS_PAGE_BYTES, &img) != 0)
        return false;
    struct phx_os_mem_info info;
    if (phx_os_mem_info(os_, img, 0, &info) != 0 || !info.kva) { phx_os_mem_free(os_, img); return false; }
    uint8_t *const base = static_cast<uint8_t *>(info.kva);
    uint8_t *const bootArgs = base;
    uint8_t *const mapBytes = base + kBootArgsImageBytes;
    uint64_t mapPhys = 0;
    for (uint32_t done = 0; done < count;) {
        const uint32_t n = phx_os_bootargs_efi_map(os_, descs, 16);
        if (!n) break;
        for (uint32_t d = 0; d < n; d++) {
            uint8_t *e = mapBytes + static_cast<size_t>(done + d) * kDescStride;
            put32(e + 0,  descs[d].type);
            put64(e + 8,  descs[d].physical);
            put64(e + 24, descs[d].pages);
            put64(e + 32, descs[d].attributes);
            mapPhys = descs[d].map_physical;
        }
        done += n;
    }
    put32(bootArgs + 0, 1);      // Revision
    put32(bootArgs + 2, 2);      // Version
    bootArgs[4] = 64;            // EFI mode
    put32(bootArgs + 1032, static_cast<uint32_t>(mapPhys));
    put32(bootArgs + 1036, count * kDescStride);
    put32(bootArgs + 1040, kDescStride);
    put32(bootArgs + 1044, 1);   // map descriptor version
    const size_t mapLen = static_cast<size_t>(count) * kDescStride;

    out->pilotHostStatus = phx::uma::classifyBootMap(
        bootArgs, 4096, mapBytes, mapLen, mapPhys,
        fb.physBase + out->plan.pilotWindow.offset, out->plan.pilotWindow.bytes);
    out->fullHostStatus = phx::uma::classifyBootMap(
        bootArgs, 4096, mapBytes, mapLen, mapPhys,
        fb.physBase + out->plan.fullHighWindow.offset, out->plan.fullHighWindow.bytes);
    phx_os_mem_free(os_, img);
    return true;
}

// Mirrors probeUmaReadOnly(): rreg() is phx_os_mmio_read on BAR5; vramReadMmIndex() is the same MMIO-indexed
// read (kRegMmIndex / kRegMmIndexHi / kRegMmData). The BAR0-vs-FB-alias check (verifyUmaAliasReadOnly) needs
// the BAR0 aperture's kernel VA, which is the shell's (it maps BAR0 at start): the shell runs it and passes the
// result in FbGeometry::aliasMatched; this probe never touches BAR0.
bool UmaPool::probe(const FbGeometry &fb, Probe *out) {
    if (!out) return false;
    Probe p{};
    p.geometry = phx::uma::Geometry{fb.mcBase, fb.physBase, fb.fbBytes, fb.bar0Bytes};
    p.aliasMatched = fb.aliasMatched;
    p.aliasSame = fb.aliasSame;
    p.aliasTotal = fb.aliasTotal;
    p.aliasNonZero = fb.aliasNonZero;
    if (phx::uma::geometryValid(p.geometry) && os_) {
        const uint32_t memsizeMb = phx_os_mmio_read(os_, phx::uma::kRegRccConfigMemsize);
        const uint32_t ipVer     = phx_os_mmio_read(os_, phx::uma::kRegIpDiscoveryVersion);
        const uint32_t scratch0  = phx_os_mmio_read(os_, phx::uma::kRegDriverScratch0);
        const uint32_t scratch1  = phx_os_mmio_read(os_, phx::uma::kRegDriverScratch1);
        const uint32_t scratch2  = phx_os_mmio_read(os_, phx::uma::kRegDriverScratch2);
        uint64_t discOff = 0;
        uint32_t discBytes = phx::uma::kDiscoveryTmrSize;
        uint32_t discSig = 0;
        if (memsizeMb != 0 && memsizeMb != 0xFFFFFFFFu &&
            (static_cast<uint64_t>(memsizeMb) << 20) >= phx::uma::kDiscoveryTmrOffset) {
            discOff = (static_cast<uint64_t>(memsizeMb) << 20) - phx::uma::kDiscoveryTmrOffset;
            discSig = vramReadMmIndex(discOff);
        }
        if (discSig != phx::uma::kDiscoverySignature && scratch2 != 0) {
            discOff = (static_cast<uint64_t>(scratch1) << 32) | scratch0;
            discBytes = scratch2;
            if (discOff + 4 <= fb.fbBytes)
                discSig = vramReadMmIndex(discOff);
        }
        p.discovery = phx::uma::classifyDiscoveryProbe(fb.fbBytes, memsizeMb, ipVer, discOff, discBytes, discSig);
        p.plan = phx::uma::planHighUmaWindows(p.geometry, p.discovery);
        if (p.plan.valid)
            classifyWindows(fb, &p);
    }
    probe_ = p;
    fb_ = fb;
    *out = p;
    return phx::uma::geometryValid(p.geometry);
}

uint32_t UmaPool::vramReadMmIndex(uint64_t pos) {
    phx_os_mmio_write(os_, phx::uma::kRegMmIndex, static_cast<uint32_t>(pos) | 0x80000000u);
    phx_os_mmio_write(os_, phx::uma::kRegMmIndexHi, static_cast<uint32_t>(pos >> 31));
    return phx_os_mmio_read(os_, phx::uma::kRegMmData);
}

// ---- query / admission ---------------------------------------------------------------------------------
bool UmaPool::queryHiPool(uint64_t *totalOut, uint64_t *freeOut, int *activeModeOut) {
    if (activeModeOut) *activeModeOut = 0;
    if (mode_ <= 0 || !umaLock_) return false;
    phx_os_mutex_lock(umaLock_);
    const bool admitted = ensureAdmittedLocked(mode_, false);
    const phx::uma::HighUmaAllocator::Stats st = pool_.stats();
    const int activeMode = activeMode_;
    phx_os_mutex_unlock(umaLock_);
    if (!admitted || !st.admitted || st.faulted || !st.capacityBytes) return false;
    if (totalOut) *totalOut = st.capacityBytes;
    if (freeOut)  *freeOut  = st.capacityBytes > st.usedBytes ? st.capacityBytes - st.usedBytes : 0;
    if (activeModeOut) *activeModeOut = activeMode;
    return true;
}

bool UmaPool::ensureAdmittedLocked(int requestedMode, bool sleeping) {
    if (requestedMode <= 0 || sleeping || !probe_.plan.valid) return false;
    if (pool_.stats().faulted) return false;
    const int targetMode = (requestedMode >= 2) ? 2 : 1;
    if (activeMode_ != 0) {
        if (activeMode_ == targetMode) return true;
        const auto st = pool_.stats();
        if (st.liveCount == 0 && st.quarantinedCount == 0 && !st.faulted) {
            pool_.reset();
            activeMode_ = 0;
        } else {
            return true;
        }
    }
    // The pinned ensureUmaAdmittedLocked re-runs the read-only alias check here if the first probe was taken before
    // scanout was live. The shell owns BAR0's VA, so the pool asks it; a successful re-check updates the probe and
    // admission proceeds. This runs under umaLock exactly where the pinned code ran it.
    if (!probe_.aliasMatched && aliasVerifier_) {
        uint32_t same = 0, total = 0, nonZero = 0;
        if (aliasVerifier_->verifyAlias(&same, &total, &nonZero)) {
            probe_.aliasMatched = true;
            probe_.aliasSame = same;
            probe_.aliasTotal = total;
            probe_.aliasNonZero = nonZero;
        }
    }
    if (!probe_.aliasMatched) return false;
    const phx::uma::Range target = (targetMode == 2) ? probe_.plan.fullHighWindow : probe_.plan.pilotWindow;
    const phx::uma::HostExclusionStatus hostStatus =
        (targetMode == 2) ? probe_.fullHostStatus : probe_.pilotHostStatus;
    if (!pool_.admit(probe_.geometry, target, probe_.plan.discoveryRange, hostStatus, probe_.aliasMatched))
        return false;
    activeMode_ = targetMode;
    phx_os_log(os_, PHX_OS_LOG_INFO, "UmaPool: high-VRAM pool admitted (mode=%d, offset=0x%llx, size=%llu MiB)",
               activeMode_, static_cast<unsigned long long>(target.offset),
               static_cast<unsigned long long>(target.bytes >> 20));
    return true;
}

// ---- zeroing: the live zeroUmaRange fix, through a WC window --------------------------------------------
// The high-UMA leaf PTE is SYSTEM=0 / SNOOPED=0: the GPU does not snoop the CPU caches. A WC window is opened
// over the new range, cleared, and then every line is written back AND invalidated BEFORE the window is closed
// (PHX_OS_CACHE_WB_INV: clflush / mfence / sfence), then the HDP is flushed so the GPU's view is current. In the
// sim with dirty_cache on, skipping the WB_INV leaves the GPU reading stale carve-out bytes: test_uma_pool's
// negative test does exactly that.
bool UmaPool::zeroRange(uint64_t physBase, uint64_t bytes) {
    if (!bytes || (physBase & 4095ull) || (bytes & 4095ull)) return false;
    // Map in bounded <= 4 MiB chunks (matching S4SaveRestore::copyRange) so large allocations (e.g. 64-128 MiB)
    // never demand a multi-hundred-MiB contiguous kernel virtual range in one IODeviceMemory::map().
    static constexpr uint64_t kZeroChunkBytes = 4ull << 20;
    for (uint64_t off = 0; off < bytes; off += kZeroChunkBytes) {
        const uint64_t n = (bytes - off < kZeroChunkBytes) ? (bytes - off) : kZeroChunkBytes;
        phx_os_mem *win = nullptr;
        if (phx_os_mem_alloc(os_, PHX_OS_MEM_WC_ALIAS, n, physBase + off, &win) != 0) return false;
        struct phx_os_mem_info info;
        if (phx_os_mem_info(os_, win, 0, &info) != 0 || !info.kva) { phx_os_mem_free(os_, win); return false; }
        uint8_t *const va = static_cast<uint8_t *>(info.kva);
        for (uint64_t i = 0; i < n; i++) va[i] = 0;
        phx::atomic_sfence();
        const bool flushed = phx_os_cache_maint(os_, PHX_OS_CACHE_WB_INV, va, n) == 0;   // MANDATORY, before close
        phx_os_mem_free(os_, win);       // closes the window (the sim counts lines left dirty here)
        if (!flushed) return false;
    }
    phx_os_cache_maint(os_, PHX_OS_CACHE_WC_DRAIN, nullptr, 0);   // hdpFlush(): the backend writes the HDP dword
    return true;
}

// ---- alloc / free ---------------------------------------------------------------------------------------
Status UmaPool::alloc(uint64_t ownerId, uint64_t size, uint64_t align, phx::uma::HighUmaAllocator::Allocation *out) {
    *out = phx::uma::HighUmaAllocator::Allocation{};
    if (mode_ <= 0 || !umaLock_) return Status::NoMemory;
    phx_os_mutex_lock(umaLock_);
    const bool ok = !suspended_ && ensureAdmittedLocked(mode_, false) && pool_.allocate(ownerId, size, align, *out);
    if (ok && observer_) observer_->onAllocated(out->slot, ownerId, out->serial, out->vramOffset, out->bytes);
    phx_os_mutex_unlock(umaLock_);
    if (!ok) {
        phx::atomic_fetch_add_i64(&counters_.fallbacks, 1);
        return Status::NoMemory;
    }
    if (!zeroRange(out->physBase, out->bytes)) {
        phx_os_mutex_lock(umaLock_);
        pool_.quarantine(ownerId, out->slot, out->serial);
        phx_os_mutex_unlock(umaLock_);
        phx::atomic_fetch_add_i64(&counters_.faults, 1);
        phx::atomic_fetch_add_i64(&counters_.fallbacks, 1);
        *out = phx::uma::HighUmaAllocator::Allocation{};
        return Status::Faulted;
    }
    phx::atomic_fetch_add_i64(&counters_.allocs, 1);
    phx::atomic_fetch_add_i64(&counters_.bytesLive, static_cast<int64_t>(out->bytes));
    return Status::Ok;
}

Status UmaPool::free(uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t lastSeq) {
    if (!umaLock_ || !serial) return Status::BadArgument;
    // While an S4 hold lasts the release waits for the resume: the mirror marks the entry (s4SlotMarkFreeing)
    // and the slot stays the pool's, so it is saved and restored like any other.
    if (suspended_) {
        // The mirror marks the entry freeing (s4SlotMarkFreeing); the slot stays the pool's.
        if (observer_) observer_->onFreeDeferred(slot, ownerId, serial);
        return Status::Busy;
    }
    // Wait (bounded) for the GPU to be past the user's last submission, with no lock held; quarantine on timeout.
    if (retire_ && retire_->gpuReady() && lastSeq != 0) {
        for (int i = 0; i < kWaitSleeps && retire_->gpuRetired() < lastSeq; i++)
            phx_os_sleep_us(os_, 1000);
        if (retire_->gpuRetired() < lastSeq)
            return quarantine(ownerId, slot, serial) == Status::Ok ? Status::Busy : Status::NotFound;
    }
    uint64_t freedBytes = 0;
    phx_os_mutex_lock(umaLock_);
    const auto before = pool_.stats();
    const bool released = pool_.release(ownerId, slot, serial);
    const auto after = pool_.stats();
    if (released && before.usedBytes >= after.usedBytes) freedBytes = before.usedBytes - after.usedBytes;
    if (released && observer_) observer_->onFreed(slot, ownerId, serial);
    phx_os_mutex_unlock(umaLock_);
    if (!released) return Status::NotFound;
    phx::atomic_fetch_add_i64(&counters_.frees, 1);
    phx::atomic_fetch_add_i64(&counters_.bytesLive, -static_cast<int64_t>(freedBytes));
    return Status::Ok;
}

Status UmaPool::quarantine(uint64_t ownerId, uint32_t slot, uint64_t serial) {
    if (!umaLock_ || !serial) return Status::BadArgument;
    phx_os_mutex_lock(umaLock_);
    const bool ok = pool_.quarantine(ownerId, slot, serial);
    phx_os_mutex_unlock(umaLock_);
    if (ok) phx::atomic_fetch_add_i64(&counters_.faults, 1);
    return ok ? Status::Ok : Status::NotFound;
}

void UmaPool::tripFault() {
    phx_os_mutex_lock(umaLock_);
    pool_.tripFault();
    phx_os_mutex_unlock(umaLock_);
}

// ---- read-only views ------------------------------------------------------------------------------------
// Every view of the allocator takes umaLock: its counters and page tables are written under it (allocate, release,
// quarantine). "Read-only" is about what the CALLER does; without the lock a reader tears a counter in half. The
// live kext reads umaPool.stats() under IOLockLock(umaLock) too; the sim-backed churn test (tsan_uma_churn) is what
// caught this port reading it bare.
bool UmaPool::pagePhysAddress(uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t boOffset, uint64_t *physOut) const {
    if (!umaLock_) return false;
    phx_os_mutex_lock(umaLock_);
    const bool ok = pool_.pagePhysAddress(ownerId, slot, serial, boOffset, *physOut);
    phx_os_mutex_unlock(umaLock_);
    return ok;
}
bool UmaPool::encodePagePte(uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t boOffset, bool writable, uint64_t *pteOut) const {
    if (!umaLock_) return false;
    phx_os_mutex_lock(umaLock_);
    const bool ok = pool_.encodePagePte(ownerId, slot, serial, boOffset, writable, *pteOut);
    phx_os_mutex_unlock(umaLock_);
    return ok;
}
phx::uma::HighUmaAllocator::Stats UmaPool::stats() const {
    if (!umaLock_) return phx::uma::HighUmaAllocator::Stats{};
    phx_os_mutex_lock(umaLock_);
    const phx::uma::HighUmaAllocator::Stats st = pool_.stats();
    phx_os_mutex_unlock(umaLock_);
    return st;
}
uint64_t UmaPool::freeBytes() const {
    const phx::uma::HighUmaAllocator::Stats st = stats();
    return (st.admitted && !st.faulted && st.capacityBytes > st.usedBytes) ? st.capacityBytes - st.usedBytes : 0;
}
// Caller holds umaLock (the admitted window is set by admission and reset under it): S4's fail-closed path reads it
// between taking the lock and dropping it. Not self-locking, because that caller is about to trip the pool.
phx::uma::Range UmaPool::window() const { return pool_.window(); }

} // namespace phx::mm
} // namespace phx
