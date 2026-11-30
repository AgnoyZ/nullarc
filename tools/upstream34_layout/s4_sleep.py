# SPDX-License-Identifier: MIT
"""build34 opt-in: hold GPU submissions over a system sleep and resume them after the wake (upstream PR #20).

Nothing here edits the baseline. `candidate_driver()` is a deterministic transform of the *UMA-staged*
PhxBringup.cpp (the output of build34_uma_stage.stage_driver()); every anchor must match exactly once or it refuses.
It never builds, installs or loads a kext and touches no hardware.

Why: Phoenix laptops have no S3. With PhxSleepPolicy (src/sleeppolicy) a system sleep is a hibernation: the image is
written and the machine powers off, so the GPU comes back in its power-on state and tools/phxwake runs the bring-up
again. Until the queues are adopted a second time nothing may reach the hardware:

  setPowerState(0)   lets the GPU finish what it has (bounded), records the retired sequence and holds new submissions.
  gpuSubmit()        sleeps on `resumeEvent` while suspended; adoptQueue() of the gfx queue (adopted last) wakes it.
  adoptQueue()       forgets the hardware VMID bindings: the page tables are system memory and come back with the
                     image, the page-table base registers do not, so vmBind() programs them again.
  gpuRetired()       answers the frozen sequence while suspended: the fences are in the carve-out, which is dead.
  hangCheck()        does nothing while suspended.

Where this differs from upstream, because the staged driver differs from upstream's base:

  hangCheck(): upstream only had the `limitMs` guard, so `|| suspended` on that line was enough. The staged driver
  starts hangCheck() by taking gpuLock and running retireQueueLocked() over both queues, which reads each fence and the
  timestamp scratch through the BAR0 aperture: after the power went those read as garbage, and a garbage fence retires
  unfinished work as done and charges its (garbage) time to a client. The guard therefore goes first, before the lock.

  setPowerState(0): the staged driver already trips the high-UMA pool's fault state under umaLock. That block is kept
  as it is and the drain/hold is added after it, with umaLock released: no lock is nested and no lock order changes.
  The IOSleep(1) drain loop runs before gpuLock is taken, as upstream has it.

Everything that reads a fence goes through gpuRetired() (doWaitSeq, umaFree, vmidFree, vmBind, clientClose and the
BO fence-retire helpers), so the frozen answer covers them all. With --with-bo-fence-retire that means a BO whose
sequence is above the frozen one stays busy until the resume: it is held on the zombie list (or, when that list is
full, deferZombie() waits its bounded 2 s without the client lock and then gives up and releases at once, as it does
for a stuck GPU). No path waits without a bound.

This patch does NOT make high-UMA BOs safe across the power-off: the pool's records come back with the image and the
DRAM contents of its slots do not (docs/SLEEP.md). It holds and resumes submissions only.
"""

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

# The staged sleep entry already trips the high-UMA pool's fault state under umaLock; keep it, then drain and hold.
POWER_ANCHOR = '''            IOLockUnlock(umaLock);
        }
    } else {
        IOLog("PhxBringup: powerStateDidChange from sleep (state 1)\\n");
        isSleeping = false;
    }
    return IOPMAckImplied;
}
'''
POWER_INSERT = '''            IOLockUnlock(umaLock);
        }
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
    if (qi == 1 && suspended) {   // the gfx queue is adopted last: the GPU is whole again
        suspended = false;
        IOLockWakeup(gpuLock, &resumeEvent, false);
        IOLog("PhxBringup: resume: submissions released\\n");
    }
    IOLockUnlock(gpuLock);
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


def candidate_driver(staged: str) -> str:
    """Apply the sleep/wake hold to an already UMA-staged PhxBringup.cpp; refuse any anchor drift."""
    text = staged
    replacements = [
        (DECL_ANCHOR, DECL_INSERT),
        (POWER_ANCHOR, POWER_INSERT),
        (ADOPT_HEAD_ANCHOR, ADOPT_HEAD_INSERT),
        (ADOPT_TAIL_ANCHOR, ADOPT_TAIL_INSERT),
        (RETIRED_ANCHOR, RETIRED_INSERT),
        (SUBMIT_ANCHOR, SUBMIT_ANCHOR + SUBMIT_INSERT),
        (HANG_ANCHOR, HANG_INSERT),
    ]
    for old, new in replacements:
        count = text.count(old)
        if count != 1:
            raise ValueError(f'S4 sleep anchor count {count} != 1 for: {old[:70]!r}')
        text = text.replace(old, new, 1)
    return text
