// SPDX-License-Identifier: MIT
// The high-UMA save and restore bodies of tools/upstream34_layout/s4_sleep.py (--with-s4-sleep).
// Not compiled here: s4_sleep.py inserts this text into the UMA-staged PhxBringup.cpp, just before adoptQueue()
// and after flushLine()/kPtAddrMask, so these are members of PhxBringup and see its private state. tests/test_build34_s4_sleep.py compiles them
// against a simulated carve-out under ASan/UBSan.

// One range of the carve-out, to or from a system-memory buffer, in bounded pieces. A piece is mapped write-
// combining (the mapping zeroUmaRange uses), copied, and unmapped before the next piece is mapped: no multi-
// hundred-MiB kernel virtual range, no large frame, no lock (the caller sees to that).
//  toBuffer = true:   carve-out -> buffer. hdpFlush() and mfence come first, so what the GPU last wrote is in the
//                     carve-out before the CPU reads it. The buffer is ordinary kernel memory that nothing else
//                     touches, so it needs no flush of its own.
//  toBuffer = false:  buffer -> carve-out. After the copy and BEFORE the mapping is released, every 64-byte line of
//                     what was written is written back and invalidated, then fenced. The high-UMA leaf PTE is
//                     SYSTEM=0 / SNOOPED=0: the GPU does not snoop the CPU caches, so a dirty line left behind would
//                     be evicted to the carve-out later and overwrite the data just restored (the corruption
//                     zeroUmaRange() showed). hdpFlush() then makes the GPU's view of it current.
bool PhxBringup::umaCopyRange(uint64_t carveOutOffset, uint64_t bytes, void *buffer, bool toBuffer) {
    if (!buffer || !bytes || (carveOutOffset & 4095ull) || (bytes & 4095ull))
        return false;
    uint8_t *const buf = static_cast<uint8_t *>(buffer);
    for (uint64_t off = 0; off < bytes; off += kS4UmaChunkBytes) {
        const uint64_t n = bytes - off < kS4UmaChunkBytes ? bytes - off : kS4UmaChunkBytes;
        if (toBuffer) {
            hdpFlush();
            __asm__ __volatile__("mfence" ::: "memory");
        }
        IODeviceMemory *dm = IODeviceMemory::withRange(fbPhys + carveOutOffset + off, n);
        if (!dm)
            return false;
        IOMemoryMap *map = dm->map(kIOMapWriteCombineCache);
        dm->release();
        if (!map)
            return false;
        uint8_t *const va = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
        if (toBuffer) {
            bcopy(va, buf + off, static_cast<size_t>(n));
        } else {
            bcopy(buf + off, va, static_cast<size_t>(n));
            // write back + invalidate every 64-byte CPU cache line of the restored piece while the mapping is live
            for (uintptr_t p = reinterpret_cast<uintptr_t>(va); p < reinterpret_cast<uintptr_t>(va + n); p += 64)
                __asm__ __volatile__("clflush (%0)" :: "r"(p) : "memory");
            __asm__ __volatile__("mfence" ::: "memory");
            __asm__ __volatile__("sfence" ::: "memory");
        }
        map->release();
        if (!toBuffer)
            hdpFlush();
    }
    return true;
}

// The entry's index is the pool's own slot index, so a slot given out again after it was given back is the same
// entry with its new serial, and an old identity never matches it. umaLock held.
bool PhxBringup::s4SlotAdd(uint32_t slot, uint64_t ownerId, uint64_t serial, uint64_t offset, uint64_t bytes) {
    if (!s4Slots || slot >= kS4UmaMaxSlots)
        return false;
    S4UmaSlot &e = s4Slots[slot];
    if (e.ownerId == ownerId && e.serial == serial)
        return true;
    if (e.md)
        return false;   // a copy of another allocation is still held here: it is not this one's place
    e = S4UmaSlot{};
    e.ownerId = ownerId;
    e.serial = serial;
    e.offset = offset;
    e.bytes = bytes;
    e.slot = slot;
    return true;
}

// Takes the entry away only if it is the one named: a release that comes late, for an allocation the pool has
// already given out again, must not remove the new one. umaLock held.
// A copy held in the entry is never dropped here: that is umaDropBackups()'.
void PhxBringup::s4SlotRemoveLocked(uint64_t ownerId, uint32_t slot, uint64_t serial) {
    if (!s4Slots || slot >= kS4UmaMaxSlots)
        return;
    S4UmaSlot &e = s4Slots[slot];
    if (e.ownerId != ownerId || e.serial != serial)
        return;
    if (e.md) {
        // A copy of it is still held: the pool has given the slot up (a umaFree() that passed its own check before
        // the hold was published), but the entry stays for the copy alone, which is dropped unrestored.
        e.orphan = true;
        return;
    }
    e = S4UmaSlot{};
}

// umaFree() while suspended: the release waits for the resume. The entry is marked, not removed: the slot is still
// the pool's and is saved and restored like any other. Takes umaLock itself; called with no lock held.
void PhxBringup::s4SlotMarkFreeing(uint64_t ownerId, uint32_t slot, uint64_t serial) {
    IOLockLock(umaLock);
    if (s4Slots && slot < kS4UmaMaxSlots) {
        S4UmaSlot &e = s4Slots[slot];
        if (e.ownerId == ownerId && e.serial == serial)
            e.freeing = true;
    }
    IOLockUnlock(umaLock);
}
// ---- the save, the restore, the abort, and the fail-closed path ----

// Releases every copy the mirror holds: the pointer is taken under umaLock, the release is outside it (it may
// sleep), so a drop racing another drop or the restore releases each copy exactly once. Called from the restore,
// from the abort, and from stop(). The slots that were freed while suspended are NOT given back here: that is
// umaReleaseDeferred()'s, once the hold has ended.
void PhxBringup::umaDropBackups() {
    if (!s4Slots || !umaLock)
        return;
    for (uint32_t i = 0; i < kS4UmaMaxSlots; i++) {
        S4UmaSlot &e = s4Slots[i];
        IOBufferMemoryDescriptor *md = nullptr;
        IOLockLock(umaLock);
        md = e.md;   // claimed: nobody else can release it
        e.md = nullptr;
        if (e.orphan)
            e = S4UmaSlot{};   // its slot was already given up: the entry lived for the copy alone
        IOLockUnlock(umaLock);
        if (md)
            md->release();
    }
    s4Held = 0;
}

// The slots freed while suspended, given back now that the hold has ended and gpuRetired() reads a live fence
// again. The identities are read under umaLock and released outside it: umaFree() may wait for the GPU. It defers
// again only if a new sleep began meanwhile, which is correct.
void PhxBringup::umaReleaseDeferred() {
    if (!s4Slots || !umaLock)
        return;
    for (uint32_t i = 0; i < kS4UmaMaxSlots; i++) {
        uint64_t ownerId = 0, serial = 0;
        uint32_t slot = 0;
        IOLockLock(umaLock);
        S4UmaSlot &e = s4Slots[i];
        if (e.freeing && e.serial) {
            ownerId = e.ownerId;
            serial = e.serial;
            slot = e.slot;
            e.freeing = false;
        }
        IOLockUnlock(umaLock);
        if (serial)
            umaFree(ownerId, slot, serial, 0);
    }
}

// What a failed save or a failed restore comes to: nothing is left half-true. The pool is tripped, so no further
// slot is given out and no PTE is encoded for one, and every page-table entry that points into the high-UMA window
// is cleared, so the GPU faults on the next access to a high-UMA BO instead of reading what the firmware left in
// the carve-out. umaLock, released, then gpuLock: the driver's order (gpuLock -> umaLock is the nesting; here the
// two are never held together, so no order is added).
void PhxBringup::umaFailClosed() {
    phx::uma::Range window{};
    IOLockLock(umaLock);
    umaPool.tripFault();
    window = umaPool.window();
    IOLockUnlock(umaLock);
    const uint64_t lo = fbPhys + window.offset, hi = fbPhys + window.end();
    IOLockLock(gpuLock);
    if (hi > lo) {
        for (VmCtx &c : vm) {
            if (!c.busy)
                continue;
            // Every table page the context has: leaf entries carry a page's physical address, directory entries a
            // table's (system memory, outside the carve-out), so one test on the address sorts them.
            for (uint32_t k = 0; k < kPtChunks && c.chunk[k] && k * kPtChunkPages < c.used; k++) {
                const uint32_t pages = c.used - k * kPtChunkPages < kPtChunkPages ? c.used - k * kPtChunkPages : kPtChunkPages;
                uint64_t *table = static_cast<uint64_t *>(c.chunk[k]->getBytesNoCopy());
                for (uint32_t p = 0; p < pages; p++, table += 512) {
                    for (uint32_t i = 0; i < 512; i++) {
                        const uint64_t entry = table[i];
                        if ((entry & 1) == 0)
                            continue;
                        const uint64_t pa = entry & kPtAddrMask;
                        if (pa >= lo && pa < hi) {
                            table[i] = 0;
                            flushLine(&table[i]);
                        }
                    }
                }
            }
            if (c.hw)
                vmFlushTlb(c.hw);
        }
    }
    IOLockUnlock(gpuLock);
    OSAddAtomic64(1, &gS4UmaFails);
}

// setPowerState(0), once the GPU is drained and held. With umaLock: the pool's live bytes against the cap, and
// per slot what the mirror says of it. With no lock held: the descriptor and the copy. Any failure: every copy is
// released and the pool fails closed. Nothing is listed on the stack: the mirror is walked in place. It cannot gain
// an entry meanwhile (umaAlloc() refuses while suspended), but one can still leave: a umaFree() that passed its
// own check before the hold was published. So each slot is read under umaLock, and the copy is kept only if the
// entry still names the same allocation when it is done.
bool PhxBringup::umaSaveUma() {
    if (!s4Slots || !umaLock)
        return true;   // nothing was ever mirrored: the table or the lock could not be taken at start
    IOLockLock(umaLock);
    const bool active = umaActiveMode != 0;
    const uint64_t used = umaPool.stats().usedBytes;
    const int capMb = gS4UmaCapMb;
    IOLockUnlock(umaLock);
    if (!active)
        return true;   // nothing in the pool to carry
    const uint64_t cap = capMb > 0 ? static_cast<uint64_t>(capMb) << 20 : 0;
    if (used > cap) {
        IOLog("PhxBringup: sleep: high-UMA %llu MiB live, cap %d MiB: failing closed\n",
              static_cast<unsigned long long>(used >> 20), capMb);
        umaFailClosed();
        return false;
    }
    bool ok = true;
    for (uint32_t i = 0; i < kS4UmaMaxSlots && ok; i++) {
        S4UmaSlot &e = s4Slots[i];
        uint64_t ownerId = 0, serial = 0, offset = 0, len = 0;
        IOLockLock(umaLock);
        const bool live = e.serial != 0 && e.bytes != 0 && !e.orphan && !e.md;
        ownerId = e.ownerId;
        serial = e.serial;
        offset = e.offset;
        len = e.bytes;
        IOLockUnlock(umaLock);
        if (!live)
            continue;
        IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, len, PAGE_SIZE);
        if (!md) {
            IOLog("PhxBringup: sleep: high-UMA copy of slot %u (%llu bytes) could not be allocated\n",
                  i, static_cast<unsigned long long>(len));
            ok = false;
            break;
        }
        if (!umaCopyRange(offset, len, md->getBytesNoCopy(), true)) {
            md->release();
            IOLog("PhxBringup: sleep: high-UMA slot %u could not be read back\n", i);
            ok = false;
            break;
        }
        IOLockLock(umaLock);
        const bool same = e.ownerId == ownerId && e.serial == serial && !e.orphan && !e.md;
        if (same)
            e.md = md;   // kept in the mirror: it travels into the image with the rest of the kernel
        IOLockUnlock(umaLock);
        if (!same) {
            md->release();   // the slot was given up while it was being read: there is nothing to carry
            continue;
        }
    }
    if (!ok) {
        umaDropBackups();
        umaFailClosed();
        return false;
    }
    // What is held, over the whole mirror: a repeated sleep (a second setPowerState(0) before any wake) saves
    // nothing new, since every live slot already has its copy, and must not report 0 for what it still holds.
    uint32_t held = 0;
    uint64_t heldBytes = 0;
    IOLockLock(umaLock);
    for (uint32_t i = 0; i < kS4UmaMaxSlots; i++) {
        const S4UmaSlot &e = s4Slots[i];
        if (e.md && !e.orphan) {
            held++;
            heldBytes += e.bytes;
        }
    }
    IOLockUnlock(umaLock);
    s4Held = held;
    gS4UmaSavedBos = held;
    gS4UmaSavedBytes = static_cast<SInt64>(heldBytes);
    IOLog("PhxBringup: sleep: %u high-UMA slot(s), %llu MiB saved into system memory\n",
          held, static_cast<unsigned long long>(heldBytes >> 20));
    return true;
}

// The gfx adoptQueue(), before the hold ends: each saved range goes back into the carve-out and is flushed out of
// the CPU caches, so the GPU reads what was saved. On any failure the pool fails closed. Either way every copy is
// released afterwards: they were only needed until the data was back. Each copy is claimed under umaLock and
// released outside it, so a umaFree() that is still on its way (it passed its check before the hold) cannot take
// the entry away under this loop.
void PhxBringup::umaRestore() {
    if (!s4Slots || !umaLock)
        return;
    uint32_t n = 0;
    bool ok = true;
    for (uint32_t i = 0; i < kS4UmaMaxSlots && ok; i++) {
        S4UmaSlot &e = s4Slots[i];
        IOBufferMemoryDescriptor *md = nullptr;
        uint64_t offset = 0, len = 0;
        bool orphan = false;
        IOLockLock(umaLock);
        md = e.md;   // claimed: umaDropBackups() below will not see it again
        e.md = nullptr;
        orphan = e.orphan;
        offset = e.offset;
        len = e.bytes;
        IOLockUnlock(umaLock);
        if (!md)
            continue;
        // An orphaned copy is not written back: the pool no longer has the slot, and nothing can be given it while
        // the hold lasts.
        if (!orphan && !umaCopyRange(offset, len, md->getBytesNoCopy(), false)) {
            IOLog("PhxBringup: resume: high-UMA slot %u could not be written back\n", i);
            ok = false;
        }
        md->release();
        if (ok && !orphan)
            n++;
    }
    umaDropBackups();
    if (!ok) {
        umaFailClosed();
        return;
    }
    gS4UmaRestoredBos = n;
    IOLog("PhxBringup: resume: %u high-UMA slot(s) restored\n", n);
}

// debug.phx_s4_abort: the wake found the GPU still up, so the power was never lost. The carve-out still holds
// what it held, so nothing is restored; the copies are released, the hold ends and the sleepers are woken as the
// gfx re-adoption would have done it, and the deferred releases go through. No register is read. No lock held
// across another call.
void PhxBringup::umaAbort() {
    umaDropBackups();
    IOLockLock(gpuLock);
    if (suspended) {
        suspended = false;
        IOLockWakeup(gpuLock, &resumeEvent, false);
    }
    IOLockUnlock(gpuLock);
    umaReleaseDeferred();
    IOLog("PhxBringup: sleep called off: hold released, nothing restored\n");
}
