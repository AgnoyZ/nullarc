#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""build34 opt-in: free a BO only once the GPU is done with it (upstream PR #18, composed on the UMA-staged driver).

Nothing here edits the baseline. `candidate_driver()` is a deterministic transform of the *UMA-staged*
PhxBringup.cpp (the output of build34_uma_stage.stage_driver()); every anchor must match exactly once or it refuses.
It never builds, installs or loads a kext and touches no hardware.

Why: doBoFree() released a BO's backing the moment the client freed it. A submission still in flight that reads or
writes that BO then lands in pages the kernel had already handed to someone else (and the L2's write-backs land
there after the fence). amdgpu keeps a BO until its fences signal; this does the same: the BO's GPU mappings are
dropped at once (map slots, PTEs, TLB), its backing is held on a zombie list until gpuRetired() >= the client's
lastSeq, and only then released. clientClose() tears the VMID down before freeAll(), which the UMA staging already
does (closingVmid/closingSeq) and this keeps; a client that still has work running after vmidFree's bounded wait is
counted in debug.phx_bo_close_busy.

UMA-aware: on this driver a high-UMA BO has uma == true and md == nullptr, and goes back to PhxUmaPool through
owner->umaFree(ownerId, slot, serial, lastSeq). A zombie therefore carries the whole Bo, and reaping releases
either the IOMemoryDescriptor (host: complete() first) or the pool region, never dereferencing a null md and never
leaking a pool region. umaFree() itself waits (bounded, 2 s) and quarantines on timeout, so a UMA zombie is reaped
only once gpuRetired() has passed it, as the staged doBoFree() already does.

Locking: client lock -> gpuLock -> umaLock is the driver's order. gpuRetired() is a lock-free reader and vmUnmap()
takes gpuLock only, so both may be called under the client lock. umaFree() and md->release() may sleep, so the
reaper pops a bounded batch under the client lock, drops it, releases the batch outside the lock, and repeats: no
1024-entry array on the kernel stack, no sleep under the client lock. doBoFree() clears the handle's slot before
dropping the lock (a concurrent free of the same handle then finds nothing) and re-checks the zombie count after
re-acquiring it.
"""

# The staged sysctl block ends with phx_vram_used_bytes: the two counters go right after it.
SYSCTL_ANCHOR = '''SYSCTL_QUAD(_debug, OID_AUTO, phx_vram_used_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gVramUsedBytes,
            "total live VRAM bytes tracked across all GPU clients");
'''
SYSCTL_INSERT = SYSCTL_ANCHOR + '''// debug.phx_bo_deferred / phx_bo_close_busy: how often a BO was freed while the GPU still had the client's work (its
// memory is then held until the GPU retires it), and how often a client closed with work still running after the wait.
static volatile SInt32 gBoDeferred, gBoCloseBusy;
SYSCTL_INT(_debug, OID_AUTO, phx_bo_deferred, CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&gBoDeferred, 0,
           "BOs freed while the GPU still had the client's work: released once it retired");
SYSCTL_INT(_debug, OID_AUTO, phx_bo_close_busy, CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&gBoCloseBusy, 0,
           "clients closed while the GPU was still running their work after the wait");
'''

SYSCTL_UNREGISTER_ANCHOR = '        sysctl_unregister_oid(&sysctl__debug_phx_vram_used_bytes);\n'
SYSCTL_UNREGISTER_INSERT = (SYSCTL_UNREGISTER_ANCHOR +
                            '        sysctl_unregister_oid(&sysctl__debug_phx_bo_deferred);\n'
                            '        sysctl_unregister_oid(&sysctl__debug_phx_bo_close_busy);\n')

SYSCTL_REGISTER_ANCHOR = '        sysctl_register_oid(&sysctl__debug_phx_vram_used_bytes);\n'
SYSCTL_REGISTER_INSERT = (SYSCTL_REGISTER_ANCHOR +
                          '        sysctl_register_oid(&sysctl__debug_phx_bo_deferred);\n'
                          '        sysctl_register_oid(&sysctl__debug_phx_bo_close_busy);\n')

# class declarations: the zombie list and its reaper next to boRelease/freeAll.
DECL_ANCHOR = '''    void boRelease(Bo &b);
    IOReturn doGemVa(IOExternalMethodArguments *a);
'''
DECL_INSERT = '''    void boRelease(Bo &b);
    void boUnmapAll(uint32_t h);
    void reapZombies(bool all);
    // A BO freed while the GPU may still run this client's work: its backing is held until the GPU retires seq, as
    // amdgpu keeps a BO until its fences signal. Releasing it at once let the GPU (and its L2's write-backs) land in
    // pages the kernel had already handed to someone else. The whole Bo travels: a high-UMA BO has md == nullptr and
    // goes back to PhxUmaPool (owner->umaFree), an ordinary one releases its IOMemoryDescriptor.
    struct Zombie {
        Bo bo;
        uint64_t seq;
    };
    static constexpr uint32_t kMaxZombies = 1024;
    static constexpr uint32_t kZombieBatch = 32;   // released per pass outside the lock: bounded kernel stack
    Zombie *zombies{nullptr};
    uint32_t nZombies{0};
    IOReturn doGemVa(IOExternalMethodArguments *a);
'''

INIT_ANCHOR = '    return lock && bos && maps;\n'
INIT_INSERT = '''    zombies = static_cast<Zombie *>(IOMallocZero(sizeof(Zombie) * kMaxZombies));
    return lock && bos && maps && zombies;
'''

FREE_ANCHOR = '''    if (maps)
        IOFree(maps, sizeof(Map) * kMaxMaps);
    if (lock)
        IOLockFree(lock);
    IOUserClient::free();
'''
FREE_INSERT = '''    if (maps)
        IOFree(maps, sizeof(Map) * kMaxMaps);
    if (zombies)
        IOFree(zombies, sizeof(Zombie) * kMaxZombies);
    if (lock)
        IOLockFree(lock);
    IOUserClient::free();
'''

# clientClose(): the UMA staging already tears the VMID down first (closingVmid/closingSeq); count a close that
# still had work running after vmidFree's bounded wait, and drain the zombies after freeAll().
CLOSE_BUSY_ANCHOR = '''    if (closingVmid && owner)
        owner->vmidFree(closingVmid, closingSeq);
    if (lock)
        IOLockLock(lock);
    freeAll();
    if (lock)
        IOLockUnlock(lock);
'''
CLOSE_BUSY_INSERT = '''    if (closingVmid && owner) {
        if (owner->gpuReady() && owner->gpuRetired() < closingSeq)
            OSIncrementAtomic(&gBoCloseBusy);
        owner->vmidFree(closingVmid, closingSeq);
    }
    if (lock)
        IOLockLock(lock);
    freeAll();
    if (lock)
        IOLockUnlock(lock);
'''

FREE_ALL_ANCHOR = '''    visUsed = hiUsed = umaUsed = gttUsed = hostUsed = 0;
}
'''
FREE_ALL_INSERT = '''    visUsed = hiUsed = umaUsed = gttUsed = hostUsed = 0;
    reapZombies(true);
}
'''

# doBoCreate(): reap what the GPU has retired before looking for a free slot.
BOCREATE_ANCHOR = '''    if (align < 4096)
        align = 4096;
    const uint64_t d = in->domains, f = in->domain_flags;
'''
BOCREATE_INSERT = '''    if (align < 4096)
        align = 4096;
    reapZombies(false);
    const uint64_t d = in->domains, f = in->domain_flags;
'''

# doBoFree(): unmap every GPU mapping of the handle first (all BOs, not only UMA ones), then either defer the
# backing or release it. The UMA branch keeps its lock-dropped umaFree(); the ordinary branch gains the deferral.
BOFREE_ANCHOR = '''    for (int i = 0; i < kMaxMaps; i++) {
        if (maps[i].used && maps[i].handle == h) {
            if (b->uma && vmid)
                owner->vmUnmap(vmid, maps[i].va, maps[i].size);
            maps[i].used = false;
        }
    }
    if (b->uma) {
        const uint32_t slot = b->umaSlot;
        const uint64_t serial = b->umaSerial;
        const uint64_t seq = lastSeq;
        const uint64_t freedBytes = b->size;
        umaUsed = umaUsed >= freedBytes ? umaUsed - freedBytes : 0;
        *b = Bo{};
        if (owner) {
            owner->telemetryAddMemory(clientPid, -static_cast<int64_t>(freedBytes), 0, 0);
            IOLockUnlock(lock);
            owner->umaFree(umaOwnerId, slot, serial, seq);
            IOLockLock(lock);
        }
        return kIOReturnSuccess;
    }
'''
BOFREE_INSERT = '''    reapZombies(false);
    boUnmapAll(h);
    if (b->uma) {
        const uint32_t slot = b->umaSlot;
        const uint64_t serial = b->umaSerial;
        const uint64_t seq = lastSeq;
        const uint64_t freedBytes = b->size;
        umaUsed = umaUsed >= freedBytes ? umaUsed - freedBytes : 0;
        // the slot is cleared before the lock is dropped: a concurrent free of this handle finds nothing
        const Bo freed = *b;
        *b = Bo{};
        if (owner && gpuBusy(seq)) {
            bool deferred = deferZombie(freed, seq);
            if (!deferred) {
                // the list is full and the GPU is stuck: the tables no longer reach these pages (boUnmapAll), so
                // the held ones are released now (outside the lock) and this one goes back to the pool like an
                // idle free: nothing of it is left behind, neither the slot nor its bytes
                reapZombies(true);
            }
            if (deferred)
                return kIOReturnSuccess;
        }
        if (owner) {
            owner->telemetryAddMemory(clientPid, -static_cast<int64_t>(freedBytes), 0, 0);
            IOLockUnlock(lock);
            owner->umaFree(umaOwnerId, slot, serial, seq);
            IOLockLock(lock);
        }
        return kIOReturnSuccess;
    }
'''

BOFREE_TAIL_ANCHOR = '''        visUsed -= b->size;
        if (owner) owner->telemetryAddMemory(clientPid, -static_cast<int64_t>(b->size), 0, 0);
    }
    boRelease(*b);
    return kIOReturnSuccess;
}
'''
BOFREE_TAIL_INSERT = '''        visUsed -= b->size;
        if (owner) owner->telemetryAddMemory(clientPid, -static_cast<int64_t>(b->size), 0, 0);
    }
    if (owner && gpuBusy(lastSeq)) {
        const Bo freed = *b;
        *b = Bo{};
        if (!deferZombie(freed, lastSeq)) {
            // the list is full and the GPU is stuck: the tables no longer reach these pages (boUnmapAll), so
            // the held ones are released now and this one is released like an idle free (its charge goes back)
            reapZombies(true);
            Bo held = freed;
            boRelease(held);
        }
        return kIOReturnSuccess;
    }
    boRelease(*b);
    return kIOReturnSuccess;
}

// True while the GPU may still run this client's work: a ready GPU whose retired sequence is behind lastSeq.
bool IOAccelPhxNativeClient::gpuBusy(uint64_t seq) {
    return owner && owner->gpuReady() && seq != 0 && owner->gpuRetired() < seq;
}

// Drops every GPU mapping of handle h: the map slots and the page table entries (and the TLB) behind them.
void IOAccelPhxNativeClient::boUnmapAll(uint32_t h) {
    for (int i = 0; i < kMaxMaps; i++) {
        if (maps[i].used && maps[i].handle == h) {
            if (vmid && owner)
                owner->vmUnmap(vmid, maps[i].va, maps[i].size);
            maps[i].used = false;
        }
    }
}

// Holds a freed BO's backing until the GPU retires seq. False when the list is full (the caller then waits for the
// GPU without the client lock, reaps, and gives up only if the GPU is stuck). Client lock held.
bool IOAccelPhxNativeClient::deferZombie(const Bo &freed, uint64_t seq) {
    if (nZombies == kMaxZombies) {
        for (int i = 0; i < 2000 && owner->gpuRetired() < seq; i++) {
            IOLockUnlock(lock);
            IOSleep(1);
            IOLockLock(lock);
        }
        reapZombies(false);
        if (nZombies == kMaxZombies)
            return false;
    }
    zombies[nZombies].bo = freed;
    zombies[nZombies].seq = seq;
    nZombies++;
    OSIncrementAtomic(&gBoDeferred);
    return true;
}

// Releases the deferred BOs the GPU is done with (all of them when all is set). A batch is moved out under the
// client lock and released outside it: md->release() and umaFree() may sleep (umaFree waits, bounded, for the GPU).
void IOAccelPhxNativeClient::reapZombies(bool all) {
    if (!zombies)
        return;
    for (;;) {
        const uint64_t done = (owner && owner->gpuReady()) ? owner->gpuRetired() : ~0ull;
        Zombie batch[kZombieBatch];
        uint32_t n = 0;
        for (uint32_t i = 0; i < nZombies && n < kZombieBatch; i++) {
            if (!all && zombies[i].seq > done)
                continue;
            batch[n++] = zombies[i];
            zombies[i--] = zombies[--nZombies];
        }
        if (!n)
            return;
        IOLockUnlock(lock);
        for (uint32_t i = 0; i < n; i++)
            boRelease(batch[i].bo);
        IOLockLock(lock);
        if (nZombies)
            continue;
        return;
    }
}
'''

REPLACEMENTS = [
    (SYSCTL_ANCHOR, SYSCTL_INSERT),
    (SYSCTL_UNREGISTER_ANCHOR, SYSCTL_UNREGISTER_INSERT),
    (SYSCTL_REGISTER_ANCHOR, SYSCTL_REGISTER_INSERT),
    (DECL_ANCHOR, DECL_INSERT),
    (INIT_ANCHOR, INIT_INSERT),
    (FREE_ANCHOR, FREE_INSERT),
    (CLOSE_BUSY_ANCHOR, CLOSE_BUSY_INSERT),
    (FREE_ALL_ANCHOR, FREE_ALL_INSERT),
    (BOCREATE_ANCHOR, BOCREATE_INSERT),
    (BOFREE_ANCHOR, BOFREE_INSERT),
    (BOFREE_TAIL_ANCHOR, BOFREE_TAIL_INSERT),
]

# the private helper declarations, placed next to freeAll()
HELPER_DECL_ANCHOR = '    void freeAll();\n'
HELPER_DECL_INSERT = '''    void freeAll();
    bool gpuBusy(uint64_t seq);
    bool deferZombie(const Bo &freed, uint64_t seq);
'''


def candidate_driver(staged: str) -> str:
    """Apply the BO fence-retire delta to an already UMA-staged PhxBringup.cpp; refuse any anchor drift."""
    text = staged
    for old, new in [(HELPER_DECL_ANCHOR, HELPER_DECL_INSERT)] + REPLACEMENTS:
        count = text.count(old)
        if count != 1:
            raise ValueError(f'BO fence-retire anchor count {count} != 1 for: {old[:70]!r}')
        text = text.replace(old, new, 1)
    return text
