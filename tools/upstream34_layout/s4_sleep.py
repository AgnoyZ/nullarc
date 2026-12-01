#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""build34 opt-in: hold GPU submissions over a system sleep, resume them after the wake, and carry the high-UMA
pool's contents across the power-off (upstream PR #20 plus this fork's high-UMA save/restore).

Nothing here edits the baseline. `candidate_driver()` is a deterministic transform of the *UMA-staged*
PhxBringup.cpp (the output of build34_uma_stage.stage_driver()); every anchor must match exactly once or it refuses.
It never builds, installs or loads a kext and touches no hardware.

Why: Phoenix laptops have no S3. With PhxSleepPolicy (src/sleeppolicy) a system sleep is a hibernation: the image is
written and the machine powers off, so the GPU comes back in its power-on state and tools/phxwake runs the bring-up
again. Until the queues are adopted a second time nothing may reach the hardware:

  setPowerState(0)   lets the GPU finish what it has (bounded), records the retired sequence and holds new submissions.
  gpuSubmit()        sleeps on `resumeEvent` while suspended; the gfx adoptQueue() (adopted last) wakes it.
  adoptQueue()       forgets the hardware VMID bindings: the page tables are system memory and come back with the
                     image, the page-table base registers do not, so vmBind() programs them again.
  gpuRetired()       answers the frozen sequence while suspended: the fences are in the carve-out, which is dead.
  hangCheck()        does nothing while suspended.

Where this differs from upstream, because the staged driver differs from upstream's base:

  hangCheck(): upstream only had the `limitMs` guard, so `|| suspended` on that line was enough. The staged driver
  starts hangCheck() by taking gpuLock and running retireQueueLocked() over both queues, which reads each fence and the
  timestamp scratch through the BAR0 aperture: after the power went those read as garbage, and a garbage fence retires
  unfinished work as done and charges its (garbage) time to a client. The guard therefore goes first, before the lock.

The high-UMA save and restore (this fork's part; the bodies are in s4_sleep_uma.cpp, beside this file):

  setPowerState(0): the staged driver trips the pool's fault state under umaLock at the sleep, because a hibernation
  loses the carve-out's contents while the pool's records come back with the image (a client would then read garbage
  with debug.phx_uma_vram_faults at 0). A permanent fault is right when nothing can save the contents and wrong when
  something can, since `faulted_` makes allocate() refuse: every high-UMA allocation after a *successful* wake would
  fall back to system memory for good. The trip is replaced by a save; the trip is what a failed save or restore does.

  Sleep: once the GPU has drained and `suspended` is published (the GPU is idle and no submission can touch the
  carve-out), every live slot is copied, in bounded pieces through a write-combining mapping, into an
  IOBufferMemoryDescriptor. That is kernel memory, so XNU writes it into the hibernation image with everything else.

  Wake: the gfx adoptQueue() (the last thing the bring-up does) copies each saved range back into the carve-out, in
  bounded pieces, and BEFORE each piece's mapping is released it runs clflush over every 64-byte line it wrote, then
  mfence and sfence. The high-UMA leaf PTE is SYSTEM=0 / SNOOPED=0: the GPU does not snoop the CPU caches, so a dirty
  line left behind would be evicted to the carve-out later and overwrite the data (the corruption zeroUmaRange()
  showed, which --with-uma-zero-clflush fixed). Only then is `suspended` cleared and the sleepers woken.

  Fail closed: if the save or the restore fails (live slots above debug.phx_s4_uma_cap_mb, a descriptor or a mapping
  that cannot be had), every copy is released, the pool is tripped and every page-table entry that points into the
  high-UMA window is cleared, so the GPU takes a real VM fault instead of reading what the firmware left there.

  The slot mirror: PhxUmaPool keeps its records private and is compiled into the control build too, so the driver
  does not read them. It keeps a table indexed by the pool's own slot index, filled as slots are given out and given
  back under the same umaLock: umaAlloc() adds; umaFree(), umaQuarantine() and the zero-failure path of umaAlloc()
  itself take away.

  No mutation while suspended: the mirror must stay as the copies describe it. umaAlloc() refuses (the request falls
  back to system memory, as when the pool is full), with the check inside umaLock so a sleep cannot land between the
  allocation and the mirror entry. umaFree() marks the slot and returns at once; the slot stays allocated, is saved and
  restored like any other, and is given back once the hold has ended (umaReleaseDeferred()).

  A release that slipped past: umaFree() reads `suspended` without the lock, so one can be on its way into the pool's
  release when the hold is published, or be frozen there by the image and finish during the restore. What it meets is
  an entry that holds a copy: s4SlotRemoveLocked() then leaves the entry, orphaned, for the copy alone. The copy is
  released by umaDropBackups() and is not written back (the pool no longer has the slot, and nothing can be given it
  while the hold lasts). Every walk of the mirror reads an entry under umaLock and does the sleeping part (a
  descriptor, a mapping, a copy, a release) outside it.

  A sleep called off (no power lost): no re-adoption ever comes, so the hold would never end. tools/phxwake writes
  debug.phx_s4_abort=1 when it finds the GPU still up; the kext releases the copies, ends the hold and wakes the
  sleepers without restoring and without reading a register (the carve-out never lost its contents).

Locking: client lock -> gpuLock -> umaLock is the driver's order and no edge is added. Nothing that can sleep (a
descriptor allocation, a mapping, a copy, IOSleep) runs under gpuLock or umaLock. adoptQueue() releases gpuLock
around the restore and takes it again to publish, as the hold was published: `suspended` keeps every submitter
parked through the gap, so nothing reaches the half-adopted queue.

This is offline-verified only. No S4 cycle has been run with it (docs/SLEEP.md).
"""
from pathlib import Path

# The high-UMA bodies, as a file: they are compiled against a stub before they get here, and nothing is retyped
# between that and the patch (the directory's other patches ship their headers and probes the same way).
UMA_BODIES = (Path(__file__).resolve().parent / 's4_sleep_uma.cpp').read_text()

# ---- declarations: the hold ----
DECL_ANCHOR = '''    const phx_topology *topology{nullptr};
    bool isSleeping{false};
'''
DECL_INSERT = '''    const phx_topology *topology{nullptr};
    bool isSleeping{false};
    // From system sleep until the queues are adopted again after the wake: submissions wait, the retired sequence is
    // frozen at what the GPU had finished before the power went.
    volatile bool suspended{false};
    uint64_t retiredAtSleep{0};
    char resumeEvent{0};   // what gpuSubmit() sleeps on
'''

# ---- declarations: the slot mirror and the helper prototypes, after the pool ----
UMA_DECL_ANCHOR = '''    int umaActiveMode{0};
    phx::uma::HighUmaAllocator umaPool{};
};
'''
UMA_DECL_INSERT = '''    int umaActiveMode{0};
    phx::uma::HighUmaAllocator umaPool{};
    // The high-UMA contents across a hibernation: one entry per live slot, filled as slots are given out and given
    // back under umaLock, so it always describes the pool. At the sleep each entry takes a system-memory copy of its
    // slot: kernel memory, which XNU writes into the image (the carve-out is not in the image).
    // PhxUmaPool keeps its records private and is compiled into the control build too, so the driver keeps this
    // mirror rather than reading them.
    struct S4UmaSlot {
        IOBufferMemoryDescriptor *md{nullptr};   // the copy, from the sleep until the wake
        uint64_t ownerId{0};                     // the pool's key for the slot: (ownerId, slot, serial)
        uint64_t serial{0};
        uint64_t offset{0}, bytes{0};            // the slot's place in the carve-out
        uint32_t slot{0};
        bool freeing{false};                    // freed while suspended: given back once the hold ends
        bool orphan{false};                     // its slot was given up with a copy held: the copy is dropped, not restored
    };
    static constexpr uint32_t kS4UmaMaxSlots = phx::uma::HighUmaAllocator::kMaxAllocs;
    // A slot is copied in pieces of this size: one mapping of a whole slot would be a multi-hundred-MiB kernel
    // virtual range, and one copy would be a single burst on the sleep path.
    static constexpr uint64_t kS4UmaChunkBytes = 2ull << 20;
    S4UmaSlot *s4Slots{nullptr};            // kS4UmaMaxSlots entries, taken once in start(); index = the pool's slot
    volatile uint32_t s4Held{0};            // entries that hold a copy: what the save made, the wake releases
    // The mirror. Each follows a pool call in the same critical section, umaLock held.
    bool s4SlotAdd(uint32_t slot, uint64_t ownerId, uint64_t serial, uint64_t offset, uint64_t bytes);
    void s4SlotRemoveLocked(uint64_t ownerId, uint32_t slot, uint64_t serial);
    void s4SlotMarkFreeing(uint64_t ownerId, uint32_t slot, uint64_t serial);
    bool umaSaveUma();               // setPowerState(0), once the GPU is held
    void umaRestore();               // the gfx adoptQueue(), before the hold ends
    void umaReleaseDeferred();       // the slots freed while suspended, once the hold has ended
    void umaDropBackups();           // releases every copy
    void umaFailClosed();            // trips the pool and clears every PTE that points into the window
    bool umaCopyRange(uint64_t carveOutOffset, uint64_t bytes, void *buffer, bool toBuffer);
public:
    void umaAbort();                 // debug.phx_s4_abort, from the S4 sysctl handler: the power was never lost
};
'''

# ---- the object pointer for the S4 sysctl that needs it ----
SELF_DECL_ANCHOR = 'static volatile UInt32 gSysctlUp;\n'
SELF_DECL_INSERT = '''class PhxBringup;   // gPhxSelf is declared before the class is
static volatile UInt32 gSysctlUp;
static PhxBringup *volatile gPhxSelf{nullptr};   // for the S4 sysctls, which need the object
'''

# ---- sysctls: the cap, the counters, the abort ----
# Before the fork's last UMA telemetry counter, a line that is there with and without --with-bo-fence-retire.
SYSCTL_ANCHOR = '''SYSCTL_QUAD(_debug, OID_AUTO, phx_vram_used_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gVramUsedBytes,
            "total live VRAM bytes tracked across all GPU clients");
'''
SYSCTL_INSERT = '''// The high-UMA save and restore across a hibernation. debug.phx_s4_uma_cap_mb bounds the system memory the copies
// take: 0 saves nothing (the pool is tripped at the sleep instead), and a sleep whose live slots exceed it fails
// closed. Each fail is one sleep or wake at which the pool was tripped and every high-UMA mapping was cleared.
static int gS4UmaCapMb = 2048;
static volatile SInt64 gS4UmaSavedBos, gS4UmaSavedBytes, gS4UmaRestoredBos, gS4UmaFails;
static int sysctl_s4_abort SYSCTL_HANDLER_ARGS;
SYSCTL_INT(_debug, OID_AUTO, phx_s4_uma_cap_mb, CTLFLAG_RW | CTLFLAG_LOCKED, &gS4UmaCapMb, 0,
           "system RAM in MiB the high-UMA copies may take at a sleep (0 = do not save: trip the pool)");
SYSCTL_QUAD(_debug, OID_AUTO, phx_s4_uma_saved_bos, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gS4UmaSavedBos,
           "high-UMA slots saved at the last sleep");
SYSCTL_QUAD(_debug, OID_AUTO, phx_s4_uma_saved_bytes, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gS4UmaSavedBytes,
           "bytes saved at the last sleep");
SYSCTL_QUAD(_debug, OID_AUTO, phx_s4_uma_restored_bos, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gS4UmaRestoredBos,
           "high-UMA slots restored at the last wake");
SYSCTL_QUAD(_debug, OID_AUTO, phx_s4_uma_fails, CTLFLAG_RD | CTLFLAG_LOCKED, (SInt64 *)&gS4UmaFails,
           "save or restore failures: each tripped the pool and cleared every high-UMA mapping");
SYSCTL_PROC(_debug, OID_AUTO, phx_s4_abort, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_s4_abort, "I",
            "write 1 when a wake found the GPU still up (no power was lost): ends the hold without a restore");
''' + SYSCTL_ANCHOR

SYSCTL_REGISTER_ANCHOR = '        sysctl_register_oid(&sysctl__debug_phx_vram_used_bytes);\n'
SYSCTL_REGISTER_INSERT = '''        sysctl_register_oid(&sysctl__debug_phx_s4_uma_cap_mb);
        sysctl_register_oid(&sysctl__debug_phx_s4_uma_saved_bos);
        sysctl_register_oid(&sysctl__debug_phx_s4_uma_saved_bytes);
        sysctl_register_oid(&sysctl__debug_phx_s4_uma_restored_bos);
        sysctl_register_oid(&sysctl__debug_phx_s4_uma_fails);
        sysctl_register_oid(&sysctl__debug_phx_s4_abort);
''' + SYSCTL_REGISTER_ANCHOR
SYSCTL_UNREGISTER_ANCHOR = '        sysctl_unregister_oid(&sysctl__debug_phx_vram_used_bytes);\n'
# unregistered in the reverse of the registration order, as the fork does for its own list
SYSCTL_UNREGISTER_INSERT = (SYSCTL_UNREGISTER_ANCHOR + '''        sysctl_unregister_oid(&sysctl__debug_phx_s4_abort);
        sysctl_unregister_oid(&sysctl__debug_phx_s4_uma_fails);
        sysctl_unregister_oid(&sysctl__debug_phx_s4_uma_restored_bos);
        sysctl_unregister_oid(&sysctl__debug_phx_s4_uma_saved_bytes);
        sysctl_unregister_oid(&sysctl__debug_phx_s4_uma_saved_bos);
        sysctl_unregister_oid(&sysctl__debug_phx_s4_uma_cap_mb);
''')

# ---- start(): the table and the object pointer. stop(): the copies, then the table ----
# The table is taken at start, not at the sleep: the sleep is the one moment an allocation must not fail.
START_ANCHOR = '''    umaLock = IOLockAlloc();
    telemetryLock = IOLockAlloc();
'''
START_INSERT = '''    umaLock = IOLockAlloc();
    telemetryLock = IOLockAlloc();
    s4Slots = static_cast<S4UmaSlot *>(IOMallocZero(sizeof(S4UmaSlot) * kS4UmaMaxSlots));
'''
SELF_SET_ANCHOR = '''    registerService();
    return true;
}

void PhxBringup::stop(IOService *provider) {
'''
SELF_SET_INSERT = '''    registerService();
    gPhxSelf = this;
    return true;
}

void PhxBringup::stop(IOService *provider) {
    gPhxSelf = nullptr;   // first: nothing may reach the object once it goes
'''
STOP_UMA_ANCHOR = '''    if (umaLock) {
        IOLockLock(umaLock);
        umaPool.reset();
        umaActiveMode = 0;
        IOLockUnlock(umaLock);
        IOLockFree(umaLock);
        umaLock = nullptr;
    }
'''
STOP_UMA_INSERT = '''    umaDropBackups();   // a sleep that never reached its wake: the copies are released here, not leaked
''' + STOP_UMA_ANCHOR + '''    if (s4Slots) {
        IOFree(s4Slots, sizeof(S4UmaSlot) * kS4UmaMaxSlots);
        s4Slots = nullptr;
    }
'''

# ---- setPowerState ----
# Anchored from the top of the function, so that the staged fault trip (a whole block under umaLock) is removed
# exactly and the drain, the hold and the save are put in its place.
POWER_ANCHOR = '''IOReturn PhxBringup::setPowerState(unsigned long ordinal, IOService *whichDevice) {
    if (ordinal == 0) {
        IOLog("PhxBringup: powerStateWillChange to sleep (state 0)\\n");
        isSleeping = true;
        if (umaLock) {
            IOLockLock(umaLock);
            if (umaActiveMode != 0)
                umaPool.tripFault();
            IOLockUnlock(umaLock);
        }
    } else {
        IOLog("PhxBringup: powerStateDidChange from sleep (state 1)\\n");
        isSleeping = false;
    }
    return IOPMAckImplied;
}
'''
POWER_INSERT = '''IOReturn PhxBringup::setPowerState(unsigned long ordinal, IOService *whichDevice) {
    if (ordinal == 0) {
        IOLog("PhxBringup: powerStateWillChange to sleep (state 0)\\n");
        isSleeping = true;
        // The GPU loses power in a system sleep (S4 here: no S3 on Phoenix laptops) and comes back in its power-on
        // state; the bring-up then runs again from user space and adopts the queues once more. Until that has happened
        // nothing may reach the hardware: a submission into the dead ring made its client wait out the ring-space
        // timeout and fail (loginwindow died in RenderBox one second after a wake, and WindowServer closed with it).
        // Let the GPU finish what it has, then hold new submissions in gpuSubmit(). The drain runs before gpuLock is
        // taken, and umaLock is not held here.
        if (gpuLock && gpuReady()) {
            for (int i = 0; i < 2000 && gpuRetired() < gSeq; i++)
                IOSleep(1);
            IOLockLock(gpuLock);
            retiredAtSleep = gpuRetired();
            suspended = true;
            IOLockUnlock(gpuLock);
            IOLog("PhxBringup: sleep: submissions held at seq %llu (emitted %llu)\\n",
                  static_cast<unsigned long long>(retiredAtSleep), static_cast<unsigned long long>(gSeq));
            // The GPU is idle and held. The high-UMA pool this driver used to trip here loses its contents with the
            // power, so they are carried in the image instead: copied out now, written back by the gfx re-adoption.
            // Nothing can write a slot and none can be taken or given up while suspended. Not under a lock: this sleeps.
            umaSaveUma();
        }
    } else {
        IOLog("PhxBringup: powerStateDidChange from sleep (state 1)\\n");
        isSleeping = false;
        IOLog("PhxBringup: wake: %s\\n", suspended ? "waiting for the bring-up to adopt the queues again" : "nothing held");
    }
    return IOPMAckImplied;
}
'''

ADOPT_HEAD_ANCHOR = '''    IOLockLock(gpuLock);
    GpuQueue &q = gq[qi];
    bzero(&q, sizeof(q));
'''
ADOPT_HEAD_INSERT = '''    IOLockLock(gpuLock);
    GpuQueue &q = gq[qi];
    bzero(&q, sizeof(q));
    // A queue is adopted at boot and again after a wake from hibernation, when the GPU has been through a power cycle
    // and the bring-up ran a second time. The page tables of every client context are system memory and came back with
    // the hibernation image, but the page-table base registers of the hardware VMIDs did not: forget the bindings, so
    // the next submission of each context programs its VMID again (vmBind) instead of running on an unmapped one.
    // (vmBind, vmidFree and a steal keep vm[h-1].hw and hwv[v].ctx in step; both are cleared here rather than one
    // through the other, so a binding that is out of step after the image came back is dropped as well.)
    if (qi == 0) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < kMaxCtx; i++)
            if (vm[i].hw) { vm[i].hw = 0; n++; }
        for (uint32_t i = 0; i < kNumUserVmids; i++) { hwv[i].ctx = 0; hwv[i].lastSeq = 0; }
        if (n)
            IOLog("PhxBringup: re-adoption: %u VMID binding(s) dropped\\n", n);
    }
'''

ADOPT_TAIL_ANCHOR = '''    hdpFlush();
    q.ready = true;
    IOLockUnlock(gpuLock);
    IOLog("PhxBringup: adopted %s queue ring=+0x%llx (%llu dw) wptr=%llu doorbell=+0x%llx\\n",
'''
ADOPT_TAIL_INSERT = '''    hdpFlush();
    q.ready = true;
    IOLockUnlock(gpuLock);
    // The gfx queue is adopted last, so the GPU is whole again. Before the held submissions are released the saved
    // high-UMA contents go back into the carve-out. gpuLock was held from the top of this function and is released
    // above for the restore: the copies and the mappings sleep, and no lock may be held across them. Nothing can use
    // the gap: `suspended` still parks every submitter, and no slot can change while it is set.
    if (qi == 1 && suspended)
        umaRestore();
    IOLockLock(gpuLock);
    if (qi == 1 && suspended) {   // the gfx queue is adopted last: the GPU is whole again
        suspended = false;
        IOLockWakeup(gpuLock, &resumeEvent, false);
        IOLog("PhxBringup: resume: submissions released\\n");
    }
    IOLockUnlock(gpuLock);
    if (qi == 1)
        umaReleaseDeferred();   // the hold has ended: the slots freed over the sleep go back to the pool
    IOLog("PhxBringup: adopted %s queue ring=+0x%llx (%llu dw) wptr=%llu doorbell=+0x%llx\\n",
'''

RETIRED_ANCHOR = '''uint64_t PhxBringup::gpuRetired() const {
    uint64_t r = gSeq;
'''
RETIRED_INSERT = '''uint64_t PhxBringup::gpuRetired() const {
    if (suspended)
        return retiredAtSleep;   // the fences are in the carve-out, which is dead until the queues are adopted again
    uint64_t r = gSeq;
'''

# the staged signature: the UMA staging adds the telemetry pid parameter
SUBMIT_ANCHOR = '''IOReturn PhxBringup::gpuSubmit(uint32_t handle, bool gfx, const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, uint64_t *seqOut, int32_t pid) {
'''
SUBMIT_INSERT = '''    if (suspended) {   // asleep, or awake with the GPU not brought up again yet
        IOLockLock(gpuLock);
        while (suspended)
            IOLockSleep(gpuLock, &resumeEvent, THREAD_UNINT);
        IOLockUnlock(gpuLock);
    }
'''

# The staged hangCheck() takes gpuLock and retires both queues (reading each fence and the timestamp scratch through
# the aperture) before the hang limit is even looked at, so the guard goes first.
HANG_ANCHOR = '''void PhxBringup::hangCheck() {
    if (gpuLock) {
        IOLockLock(gpuLock);
        for (GpuQueue &q : gq)
            retireQueueLocked(q);
        IOLockUnlock(gpuLock);
    }
'''
HANG_INSERT = '''void PhxBringup::hangCheck() {
    if (suspended)
        return;   // asleep, or awake with the GPU not brought up again yet: the fences and timestamps are dead
    if (gpuLock) {
        IOLockLock(gpuLock);
        for (GpuQueue &q : gq)
            retireQueueLocked(q);
        IOLockUnlock(gpuLock);
    }
'''

# ---- the mirror follows the pool; no slot changes while suspended ----
# umaAlloc(): the mirror entry is written in the same critical section as the allocation, and a sleep cannot land
# between the two: `suspended` is read under the lock the save lists under. A new slot would have no copy, so while
# suspended the request falls back to system memory, as when the pool is full.
ALLOC_ANCHOR = '''    IOLockLock(umaLock);
    const bool ok = ensureUmaAdmittedLocked(mode) && umaPool.allocate(ownerId, size, align, out);
    IOLockUnlock(umaLock);
'''
ALLOC_INSERT = '''    IOLockLock(umaLock);
    const bool ok = !suspended && s4Slots && ensureUmaAdmittedLocked(mode) && umaPool.allocate(ownerId, size, align, out) &&
                    s4SlotAdd(out.slot, ownerId, out.serial, out.vramOffset, out.bytes);
    IOLockUnlock(umaLock);
'''
# umaAlloc()'s own zero-failure path quarantines the slot inline (it does not go through umaQuarantine()), so the
# mirror entry is taken away there too, in the same critical section. (A slot given out while suspended cannot exist:
# umaAlloc() refuses before the pool is asked.)
ALLOC_ZERO_FAIL_ANCHOR = '''    if (!zeroUmaRange(out.physBase, out.bytes)) {
        IOLockLock(umaLock);
        umaPool.quarantine(ownerId, out.slot, out.serial);
        IOLockUnlock(umaLock);
'''
ALLOC_ZERO_FAIL_INSERT = '''    if (!zeroUmaRange(out.physBase, out.bytes)) {
        IOLockLock(umaLock);
        umaPool.quarantine(ownerId, out.slot, out.serial);
        s4SlotRemoveLocked(ownerId, out.slot, out.serial);
        IOLockUnlock(umaLock);
'''

# umaFree(): while suspended the release is put off. The BO is gone from the client's point of view (doBoFree drops
# its mappings before it gets here); the slot stays allocated, is saved and restored like any other, and nothing can
# be given it (umaAlloc refuses). Nothing waits here.
FREE_ANCHOR = '''void PhxBringup::umaFree(uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t lastSeq) {
    if (!umaLock || !serial)
        return;
'''
FREE_INSERT = '''void PhxBringup::umaFree(uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t lastSeq) {
    if (!umaLock || !serial)
        return;
    if (suspended) {
        s4SlotMarkFreeing(ownerId, slot, serial);
        return;
    }
'''
# A release that goes through takes the mirror entry away with it, in the same critical section.
FREE_RELEASE_ANCHOR = '''    const bool released = umaPool.release(ownerId, slot, serial);
'''
FREE_RELEASE_INSERT = '''    const bool released = umaPool.release(ownerId, slot, serial);
    if (released)
        s4SlotRemoveLocked(ownerId, slot, serial);
'''
# A quarantined slot is not restored: the GPU may still be writing it, and the pool will not give it out again.
QUARANTINE_ANCHOR = '''    IOLockLock(umaLock);
    umaPool.quarantine(ownerId, slot, serial);
    IOLockUnlock(umaLock);
'''
QUARANTINE_INSERT = '''    IOLockLock(umaLock);
    umaPool.quarantine(ownerId, slot, serial);
    s4SlotRemoveLocked(ownerId, slot, serial);
    IOLockUnlock(umaLock);
'''
# umaPool.reset() in ensureUmaAdmittedLocked() happens only when the pool is empty, when the mirror is empty too.

# ---- the bodies, before adoptQueue() ----
# After flushLine and kPtAddrMask (the E8 section), which umaFailClosed() uses.
HELPERS_ANCHOR = '// PhxAccel (the NullMoth accelerator in its AMD configuration) starts only on a GPU marked as driven; matching is\n'
ABORT_SYSCTL = '''static int sysctl_s4_abort SYSCTL_HANDLER_ARGS
{
    int v = 0;
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    // Written by tools/phxwake.sh once it has read GRBM_STATUS and found the GPU up: the power was never lost.
    if (v == 1 && gPhxSelf)
        gPhxSelf->umaAbort();
    return 0;
}

'''
HELPERS_INSERT = UMA_BODIES + '\n' + ABORT_SYSCTL + HELPERS_ANCHOR


def candidate_driver(staged: str) -> str:
    """Apply the sleep/wake hold and the high-UMA save/restore to an already UMA-staged PhxBringup.cpp; refuse any
    anchor drift."""
    text = staged
    replacements = [
        (DECL_ANCHOR, DECL_INSERT),
        (POWER_ANCHOR, POWER_INSERT),
        (ADOPT_HEAD_ANCHOR, ADOPT_HEAD_INSERT),
        (ADOPT_TAIL_ANCHOR, ADOPT_TAIL_INSERT),
        (RETIRED_ANCHOR, RETIRED_INSERT),
        (SUBMIT_ANCHOR, SUBMIT_ANCHOR + SUBMIT_INSERT),
        (HANG_ANCHOR, HANG_INSERT),
        (UMA_DECL_ANCHOR, UMA_DECL_INSERT),
        (SELF_DECL_ANCHOR, SELF_DECL_INSERT),
        (SYSCTL_ANCHOR, SYSCTL_INSERT),
        (SYSCTL_REGISTER_ANCHOR, SYSCTL_REGISTER_INSERT),
        (SYSCTL_UNREGISTER_ANCHOR, SYSCTL_UNREGISTER_INSERT),
        (START_ANCHOR, START_INSERT),
        (SELF_SET_ANCHOR, SELF_SET_INSERT),
        (STOP_UMA_ANCHOR, STOP_UMA_INSERT),
        (ALLOC_ANCHOR, ALLOC_INSERT),
        (FREE_ANCHOR, FREE_INSERT),
        (FREE_RELEASE_ANCHOR, FREE_RELEASE_INSERT),
        (QUARANTINE_ANCHOR, QUARANTINE_INSERT),
        (ALLOC_ZERO_FAIL_ANCHOR, ALLOC_ZERO_FAIL_INSERT),
        (HELPERS_ANCHOR, HELPERS_INSERT),
    ]
    for old, new in replacements:
        count = text.count(old)
        if count != 1:
            raise ValueError(f'S4 sleep anchor count {count} != 1 for: {old[:70]!r}')
        text = text.replace(old, new, 1)
    return text
