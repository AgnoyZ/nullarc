#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""build34 opt-in --with-bo-fence-retire: the staged BO-lifetime delta is UMA-aware, lock-safe and composes.

The flag is off by default: every existing recipe stages byte-for-byte as before. With it, a BO freed while the GPU
may still run the client's work is unmapped at once and its backing is held on a zombie list until the GPU retires
that sequence. A high-UMA BO (md == nullptr, uma == true) goes back to PhxUmaPool through owner->umaFree(), an
ordinary one releases its IOMemoryDescriptor; neither dereferences a null descriptor, neither leaks.
The reaper and the full-list fallback are compiled from the real staged source against fakes and run under
ASan/UBSan: the batch is released outside the client lock, and the fallback waits without the lock.
"""
from pathlib import Path
import importlib.util
import io
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from build34_uma_stage import stage_driver  # noqa: E402
from upstream34_layout import bo_fence_retire  # noqa: E402

DRIVER = ROOT / 'src/phxbringup/PhxBringup.cpp'
FULL = dict(with_vcn_power=True, with_uma_local_nc=True, with_uma_zero_clflush=True)


def head_stage_driver():
    """stage_driver as of the commit before the flag existed (loaded from git, never from the working tree)."""
    source = subprocess.run(['git', 'show', '0a988b7:tools/build34_uma_stage.py'], cwd=ROOT,
                            capture_output=True, text=True, check=True).stdout
    spec = importlib.util.spec_from_loader('baseline_stage', loader=None)
    module = importlib.util.module_from_spec(spec)
    module.__file__ = str(ROOT / 'tools/build34_uma_stage.py')
    exec(compile(source, 'baseline_stage', 'exec'), module.__dict__)
    return module.stage_driver


def method(source: str, signature: str) -> str:
    """The function whose line starts with `signature`, through its matching closing brace."""
    start = source.index(signature)
    brace = source.index('{', start)
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == '{':
            depth += 1
        elif source[i] == '}':
            depth -= 1
            if depth == 0:
                return source[start:i + 1] + '\n'
    raise ValueError(signature)


class BoFenceRetireStaging(unittest.TestCase):
    def test_control_invariance_without_the_flag(self):
        driver = DRIVER.read_bytes()
        baseline = head_stage_driver()
        for kwargs in ({}, dict(with_vcn_power=True), FULL, dict(with_uma_local_nc=True),
                       dict(with_vcn_power=True, with_uma_local_nc=True), dict(with_uma_zero_clflush=True)):
            with self.subTest(kwargs=kwargs):
                self.assertEqual(stage_driver(driver, **kwargs), baseline(driver, **kwargs))
        # the flag changes nothing but the BO lifetime: every staged invariant the UMA tests check still holds
        for kwargs in ({}, FULL):
            plain, patched = stage_driver(driver, **kwargs), stage_driver(driver, with_bo_fence_retire=True, **kwargs)
            self.assertNotEqual(plain, patched)
            for marker in (b'*pte = leaf & ~(7ull << 48);', b'ringPut(q, k++, 0x06603514);', b'kPteLocalRwFlags',
                           b'clflush (%0)', b'case PHX_PPSMC_PowerUpVcn:', b'owner->telemetryClientOpen(clientPid'):
                if marker in plain:
                    self.assertEqual(patched.count(marker), plain.count(marker), marker)

    def test_anchor_drift_is_refused(self):
        staged = stage_driver(DRIVER.read_bytes()).decode('utf-8')
        with self.assertRaisesRegex(ValueError, 'anchor count 0 != 1'):
            bo_fence_retire.candidate_driver('not the staged driver')
        for anchor, insert in bo_fence_retire.REPLACEMENTS:
            with self.subTest(anchor=anchor[:50]):
                self.assertEqual(staged.count(anchor), 1)
                self.assertIn(insert, bo_fence_retire.candidate_driver(staged))
                with self.assertRaises(ValueError):
                    bo_fence_retire.candidate_driver(staged.replace(anchor, anchor + anchor, 1))
        # the staged input is what the transform refuses, not the baseline: the baseline lacks the UMA anchors
        with self.assertRaises(ValueError):
            bo_fence_retire.candidate_driver(DRIVER.read_bytes().decode('utf-8'))

    def test_sysctls_counters_and_allocation(self):
        patched = stage_driver(DRIVER.read_bytes(), with_bo_fence_retire=True, **FULL).decode('utf-8')
        self.assertIn('static volatile SInt32 gBoDeferred, gBoCloseBusy;', patched)
        self.assertIn('SYSCTL_INT(_debug, OID_AUTO, phx_bo_deferred,', patched)
        self.assertIn('SYSCTL_INT(_debug, OID_AUTO, phx_bo_close_busy,', patched)
        self.assertEqual(patched.count('sysctl_register_oid(&sysctl__debug_phx_bo_deferred);'), 1)
        self.assertEqual(patched.count('sysctl_register_oid(&sysctl__debug_phx_bo_close_busy);'), 1)
        self.assertEqual(patched.count('sysctl_unregister_oid(&sysctl__debug_phx_bo_deferred);'), 1)
        self.assertEqual(patched.count('sysctl_unregister_oid(&sysctl__debug_phx_bo_close_busy);'), 1)
        self.assertIn('zombies = static_cast<Zombie *>(IOMallocZero(sizeof(Zombie) * kMaxZombies));\n'
                      '    return lock && bos && maps && zombies;', patched)
        self.assertIn('IOFree(zombies, sizeof(Zombie) * kMaxZombies);', patched)
        # the batch released outside the lock is bounded: no 1024-entry array on the kernel stack
        self.assertIn('static constexpr uint32_t kZombieBatch = 32;', patched)
        self.assertIn('Zombie batch[kZombieBatch];', patched)
        self.assertNotIn('Zombie batch[kMaxZombies];', patched)

    def test_client_close_keeps_vmid_free_before_free_all_and_counts_busy_closes(self):
        patched = stage_driver(DRIVER.read_bytes(), with_bo_fence_retire=True, **FULL).decode('utf-8')
        close = method(patched, 'IOReturn IOAccelPhxNativeClient::clientClose()')
        self.assertIn('closingVmid = vmid;', close)   # the UMA staging's ordering, kept intact
        self.assertLess(close.index('owner->vmidFree(closingVmid, closingSeq);'), close.index('freeAll();'))
        self.assertLess(close.index('owner->gpuRetired() < closingSeq'), close.index('owner->vmidFree('))
        self.assertIn('OSIncrementAtomic(&gBoCloseBusy);', close)
        self.assertEqual(close.count('vmidFree'), 1)
        # free() (no user client left) still tears the VMID down first, then freeAll drains the zombies
        free = method(patched, 'void IOAccelPhxNativeClient::free()')
        self.assertLess(free.index('owner->vmidFree('), free.index('freeAll();'))
        free_all = method(patched, 'void IOAccelPhxNativeClient::freeAll()')
        self.assertIn('reapZombies(true);', free_all)
        self.assertLess(free_all.index('boRelease(bos[h]);'), free_all.index('reapZombies(true);'))

    def test_do_bo_free_unmaps_everything_then_defers_or_releases(self):
        patched = stage_driver(DRIVER.read_bytes(), with_bo_fence_retire=True, **FULL).decode('utf-8')
        free = method(patched, 'IOReturn IOAccelPhxNativeClient::doBoFree(')
        self.assertLess(free.index('reapZombies(false);'), free.index('boUnmapAll(h);'))
        self.assertLess(free.index('boUnmapAll(h);'), free.index('if (b->uma) {'))
        # both branches: the slot is cleared before anything can drop the lock, and a busy GPU defers
        uma_branch = free[free.index('if (b->uma) {'):free.index('if (b->host) {')]
        self.assertLess(uma_branch.index('*b = Bo{};'), uma_branch.index('IOLockUnlock(lock);'))
        self.assertIn('if (owner && gpuBusy(seq)) {', uma_branch)
        # the deferral is held in a flag: when the list is full and the GPU is stuck, the held ones are reaped
        # and this BO falls through to the idle free (umaFree), so its pool slot is never dropped
        self.assertIn('bool deferred = deferZombie(freed, seq);', uma_branch)
        self.assertIn('if (!deferred) {', uma_branch)
        self.assertLess(uma_branch.index('reapZombies(true);'), uma_branch.index('if (deferred)'))
        self.assertIn('if (deferred)\n                return kIOReturnSuccess;', uma_branch)
        self.assertLess(uma_branch.index('if (owner && gpuBusy(seq))'), uma_branch.index('owner->umaFree('))
        tail = free[free.index('if (b->host) {'):]
        self.assertIn('if (owner && gpuBusy(lastSeq)) {', tail)
        self.assertLess(tail.index('*b = Bo{};'), tail.index('boRelease(*b);'))
        # idle free releases *b; the full-list fallback releases the held copy as well (its charge goes back)
        self.assertEqual(tail.count('boRelease(*b);'), 1)
        self.assertEqual(tail.count('boRelease(held);'), 1)
        self.assertLess(tail.index('reapZombies(true);'), tail.index('boRelease(held);'))
        unmap = method(patched, 'void IOAccelPhxNativeClient::boUnmapAll(')
        self.assertIn('if (vmid && owner)\n                owner->vmUnmap(vmid, maps[i].va, maps[i].size);', unmap)
        self.assertNotIn('b->uma && vmid', unmap)   # every BO's PTEs are cleared, not only UMA ones
        create = method(patched, 'IOReturn IOAccelPhxNativeClient::doBoCreate(')
        self.assertEqual(create.count('reapZombies(false);'), 1)

    def test_zombies_reap_uma_and_host_backings_without_null_dereference_or_leak(self):
        patched = stage_driver(DRIVER.read_bytes(), with_bo_fence_retire=True, **FULL).decode('utf-8')
        # the real production bodies, with the owner's two calls and umaFree replaced by recording fakes
        bodies = (method(patched, 'bool IOAccelPhxNativeClient::gpuBusy(') +
                  method(patched, 'bool IOAccelPhxNativeClient::deferZombie(') +
                  method(patched, 'void IOAccelPhxNativeClient::reapZombies(') +
                  method(patched, 'void IOAccelPhxNativeClient::boRelease('))
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>
#include <cstdio>
static int lockHeld = 0, sleeps = 0;
#define IOLockLock(l) do { assert(!lockHeld); lockHeld = 1; } while (0)
#define IOLockUnlock(l) do { assert(lockHeld); lockHeld = 0; } while (0)
#define IOSleep(ms) do { assert(!lockHeld); sleeps++; } while (0)   // never sleep under the client lock
static volatile int gBoDeferred = 0, gUmaVramFrees = 0;
#define OSIncrementAtomic(p) (__atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST), 0)
#define OSAddAtomic64(v, p) 0
static int gUmaVramBytesLive = 0;
struct IOMemoryDescriptor { int released = 0, completed = 0; void release() { assert(!lockHeld); released++; }
                            void complete() { assert(!lockHeld); completed++; } };
struct Allocation { uint32_t slot; uint64_t serial; };
struct Pool { int released = 0; bool release(uint64_t, uint32_t, uint64_t) { assert(!lockHeld); released++; return true; }
              int stats() const { return 0; } } umaPool;
struct PhxBringup {
    uint64_t retired = 0; bool ready = true; uint64_t lastFreedSeq = ~0ull;
    bool gpuReady() { return ready; }
    uint64_t gpuRetired() { return retired; }
    void umaFree(uint64_t ownerId, uint32_t slot, uint64_t serial, uint64_t lastSeq) {
        // the real one: wait (bounded) for the GPU, then quarantine if it never gets there; here just record
        assert(!lockHeld); lastFreedSeq = lastSeq; if (gpuReady() && lastSeq != 0 && gpuRetired() < lastSeq) return;
        umaPool.release(ownerId, slot, serial); gUmaVramFrees++;
    }
};
using IOReturn = int; constexpr int kIOReturnSuccess = 0;
struct Bo { IOMemoryDescriptor *md; uint64_t size; uint32_t domain; uint32_t bits; uint8_t *kva; bool host;
            bool uma; uint32_t umaSlot; uint64_t umaSerial; uint64_t umaOffset; };
struct IOAccelPhxNativeClient {
    struct Zombie { Bo bo; uint64_t seq; };
    static constexpr uint32_t kMaxZombies = 1024, kZombieBatch = 32;
    PhxBringup *owner; Zombie *zombies; uint32_t nZombies; uint64_t umaOwnerId = 7, lastSeq = 0;
    void boRelease(Bo &b);
    void reapZombies(bool all);
    bool deferZombie(const Bo &freed, uint64_t seq);
    bool gpuBusy(uint64_t seq);
};
'''
        harness += bodies
        harness += r'''
static IOMemoryDescriptor mds[4];
static PhxBringup bringup;
// in the driver every caller (externalMethod, clientClose, free) holds the client lock around these
template <class F> static void locked(F f) { lockHeld = 1; f(); assert(lockHeld); lockHeld = 0; }
template <class F> static bool deferred(F f) { lockHeld = 1; bool r = f(); assert(lockHeld); lockHeld = 0; return r; }
int main() {
    IOAccelPhxNativeClient c{&bringup, new IOAccelPhxNativeClient::Zombie[IOAccelPhxNativeClient::kMaxZombies], 0};
    bringup.retired = 10; c.lastSeq = 20;                 // the GPU is 10 behind: a free now must defer
    Bo host{&mds[0], 4096, 2, 0, nullptr, true, false, 0, 0, 0};
    Bo uma{nullptr, 4096, 4, 0, nullptr, false, true, 3, 99, 0x100000};
    assert(c.gpuBusy(20) && !c.gpuBusy(10) && !c.gpuBusy(0));
    assert(deferred([&] { return c.deferZombie(host, 20); }) && deferred([&] { return c.deferZombie(uma, 20); }));
    assert(c.nZombies == 2 && gBoDeferred == 2 && !mds[0].released && !umaPool.released && !sleeps);
    locked([&] { c.reapZombies(false); });
    assert(c.nZombies == 2 && !mds[0].released && !umaPool.released);   // GPU not past 20 yet
    bringup.retired = 20;
    locked([&] { c.reapZombies(false); });
    assert(c.nZombies == 0 && mds[0].released == 1 && mds[0].completed == 1);   // host: complete() then release()
    assert(umaPool.released == 1 && gUmaVramFrees == 1 && bringup.lastFreedSeq == 20);   // UMA: back to the pool, once
    // a GPU that is not ready: nothing counts as busy, and every zombie is at once "done" (done = ~0ull)
    bringup.ready = false;
    assert(!c.gpuBusy(1000));
    assert(deferred([&] { return c.deferZombie(host, 1000); }));
    locked([&] { c.reapZombies(false); });
    assert(c.nZombies == 0 && mds[0].released == 2);
    // batch draining: 100 zombies, released 32 at a time outside the lock, each exactly once
    bringup.ready = true; bringup.retired = 5; c.nZombies = 0; mds[0].released = 0;
    std::vector<IOMemoryDescriptor> many(100);
    for (int i = 0; i < 100; i++) { Bo b{&many[i], 4096, 2, 0, nullptr, false, false, 0, 0, 0}; assert(deferred([&] { return c.deferZombie(b, 5); })); }
    bringup.retired = 5;
    locked([&] { c.reapZombies(false); });
    int released = 0; for (auto &m : many) released += m.released;
    assert(c.nZombies == 0 && released == 100 && sleeps == 0);
    // full list, GPU stuck: deferZombie waits without the lock, reaps, and gives up (the caller releases at once)
    bringup.retired = 0; c.lastSeq = 50; c.nZombies = 0;
    for (int i = 0; i < (int)IOAccelPhxNativeClient::kMaxZombies; i++) { Bo b{&mds[1], 4096, 2, 0, nullptr, false, false, 0, 0, 0}; assert(deferred([&] { return c.deferZombie(b, 50); })); }
    sleeps = 0;
    Bo extra{&mds[2], 4096, 2, 0, nullptr, false, false, 0, 0, 0};
    assert(!deferred([&] { return c.deferZombie(extra, 50); }));
    assert(sleeps == 2000 && !lockHeld);
    delete[] c.zombies;
    printf("ok\n");
}
'''
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'test.cpp'
            path.write_text(harness)
            binary = Path(temp) / 'test'
            subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            str(path), '-o', str(binary)], check=True, capture_output=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, timeout=20)
            self.assertEqual(result.stdout, b'ok\n')

    def test_full_list_fallback_in_do_bo_free_releases_the_freed_bo(self):
        """The caller's side of the full-list fallback, compiled from the real doBoFree.

        Before the fix the caller cleared the slot, called deferZombie (false: list full, GPU stuck), reaped the
        held ones and returned: the freed BO itself was dropped, so its descriptor (or UMA pool slot) leaked,
        and with --with-apu-mem-budgets its charge stayed in phx_mem_bytes for good. Nothing tested this
        path: test_zombies_reap_uma_and_host_backings... only checks deferZombie's return value.
        """
        patched = stage_driver(DRIVER.read_bytes(), with_bo_fence_retire=True, **FULL).decode('utf-8')
        bodies = (method(patched, 'bool IOAccelPhxNativeClient::gpuBusy(') +
                  method(patched, 'bool IOAccelPhxNativeClient::deferZombie(') +
                  method(patched, 'void IOAccelPhxNativeClient::reapZombies(') +
                  method(patched, 'void IOAccelPhxNativeClient::boRelease(') +
                  method(patched, 'void IOAccelPhxNativeClient::boUnmapAll(') +
                  method(patched, 'IOAccelPhxNativeClient::Bo *IOAccelPhxNativeClient::findBo(') +
                  method(patched, 'IOReturn IOAccelPhxNativeClient::doBoFree('))
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
static int lockHeld = 0, sleeps = 0;
#define IOLockLock(l) do { assert(!lockHeld); lockHeld = 1; } while (0)
#define IOLockUnlock(l) do { assert(lockHeld); lockHeld = 0; } while (0)
#define IOSleep(ms) do { assert(!lockHeld); sleeps++; } while (0)
static volatile int gBoDeferred = 0;
#define OSIncrementAtomic(p) (__atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST), 0)
static int liveMds = 0, umaFrees = 0;
struct IOMemoryDescriptor { int released = 0, completed = 0; void release() { assert(!released); released++; liveMds--; }
                            void complete() { completed++; } };
struct PhxBringup {
    uint64_t retired = 0; bool ready = true;
    bool gpuReady() { return ready; }
    uint64_t gpuRetired() { return retired; }
    void umaFree(uint64_t, uint32_t, uint64_t, uint64_t) { assert(!lockHeld); umaFrees++; }   // the real one waits/quarantines internally
    void vmUnmap(uint32_t, uint64_t, uint64_t) {}
    void telemetryAddMemory(int, int64_t, int64_t, int64_t) {}
};
struct IOExternalMethodArguments { uint32_t scalarInputCount = 1, scalarOutputCount = 0; uint64_t scalarInput[8] = {0};
    size_t structureInputSize = 0, structureOutputSize = 0; const void *structureInputDescriptor = nullptr;
    void *structureOutputDescriptor = nullptr; };
static bool shape(const IOExternalMethodArguments *a, uint32_t sin, uint32_t sout, uint32_t stin, uint32_t stout) {
    return a->scalarInputCount == sin && a->scalarOutputCount == sout && a->structureInputSize == stin &&
           a->structureOutputSize == stout && !a->structureInputDescriptor && !a->structureOutputDescriptor;
}
using IOReturn = int; constexpr int kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnNotFound = 2;
constexpr uint32_t PHXN_PLACED_HI_POOL = 1u << 2, PHXN_MAX_BOS = 16;
struct IOAccelPhxNativeClient {
    struct Bo { IOMemoryDescriptor *md; uint64_t size; uint32_t domain; uint32_t bits; uint8_t *kva; bool host;
                bool uma; uint32_t umaSlot; uint64_t umaSerial; uint64_t umaOffset; };
    struct Map { bool used; uint32_t handle; uint64_t va, size; };
    struct Zombie { Bo bo; uint64_t seq; };
    static constexpr uint32_t kMaxZombies = 1024, kZombieBatch = 32;
    static constexpr int kMaxMaps = 4;
    PhxBringup *owner; Zombie *zombies; uint32_t nZombies; Bo *bos; Map *maps;
    uint64_t umaOwnerId = 7, lastSeq = 0; void *lock = nullptr; uint32_t vmid = 0; int clientPid = 1;
    uint64_t visUsed = 0, hiUsed = 0, umaUsed = 0, gttUsed = 0, hostUsed = 0;
    void boRelease(Bo &b);
    void reapZombies(bool all);
    void boUnmapAll(uint32_t h);
    bool deferZombie(const Bo &freed, uint64_t seq);
    bool gpuBusy(uint64_t seq);
    Bo *findBo(uint32_t h);
    IOReturn doBoFree(IOExternalMethodArguments *a);
};
'''
        harness += bodies
        harness += r'''
static IOMemoryDescriptor mds[2 * IOAccelPhxNativeClient::kMaxZombies + 2];   // one per BO ever made
static int mdsNext = 0;
static PhxBringup bringup;
int main() {
    IOAccelPhxNativeClient c{&bringup, new IOAccelPhxNativeClient::Zombie[IOAccelPhxNativeClient::kMaxZombies], 0,
                             new IOAccelPhxNativeClient::Bo[PHXN_MAX_BOS](), new IOAccelPhxNativeClient::Map[IOAccelPhxNativeClient::kMaxMaps]()};
    bringup.retired = 0; c.lastSeq = 50;                    // the GPU is stuck 50 behind
    // the list fills up with 1024 zombies: each BO lives in slot (i % 15) + 1 and is freed while busy
    for (int i = 0; i < (int)IOAccelPhxNativeClient::kMaxZombies; i++) {
        uint32_t h = (i % 15) + 1;
        c.bos[h] = IOAccelPhxNativeClient::Bo{&mds[mdsNext++], 4096, 2, 0, nullptr, false, false, 0, 0, 0}; liveMds++; c.gttUsed += 4096;   // domain 2: a GTT BO, as doBoCreate would account it
        IOExternalMethodArguments a; a.scalarInput[0] = h;
        lockHeld = 1; assert(c.doBoFree(&a) == kIOReturnSuccess); assert(lockHeld); lockHeld = 0;
        assert(!c.bos[h].md && c.bos[h].size == 0);          // the slot was cleared under the lock
    }
    assert(c.nZombies == IOAccelPhxNativeClient::kMaxZombies && liveMds == 1024);
    // the 1025th wired BO: the list is full, the GPU is stuck. The fallback must release the held ones AND
    // this BO: no descriptor left alive, visUsed back to 0.
    sleeps = 0;
    c.bos[1] = IOAccelPhxNativeClient::Bo{&mds[mdsNext++], 4096, 2, 0, nullptr, false, false, 0, 0, 0}; liveMds++; c.gttUsed += 4096;   // domain 2: a GTT BO, as doBoCreate would account it
    {
        IOExternalMethodArguments a; a.scalarInput[0] = 1;
        lockHeld = 1; assert(c.doBoFree(&a) == kIOReturnSuccess); assert(lockHeld); lockHeld = 0;
    }
    assert(sleeps == 2000);                                  // deferZombie waited for the GPU, without the lock
    assert(c.nZombies == 0 && liveMds == 0 && c.gttUsed == 0);
    // the same through the UMA branch: the slot goes back to the pool like an idle free
    c.nZombies = 0;
    for (int i = 0; i < (int)IOAccelPhxNativeClient::kMaxZombies; i++) {
        uint32_t h = (i % 15) + 1;
        c.bos[h] = IOAccelPhxNativeClient::Bo{nullptr, 4096, 4, 0, nullptr, false, true, h, (uint64_t)(100 + i), 0}; c.umaUsed += 4096;
        IOExternalMethodArguments a; a.scalarInput[0] = h;
        lockHeld = 1; assert(c.doBoFree(&a) == kIOReturnSuccess); assert(lockHeld); lockHeld = 0;
    }
    assert(c.nZombies == IOAccelPhxNativeClient::kMaxZombies && umaFrees == 0);
    c.bos[1] = IOAccelPhxNativeClient::Bo{nullptr, 4096, 4, 0, nullptr, false, true, 1, 999, 0}; c.umaUsed += 4096;
    {
        IOExternalMethodArguments a; a.scalarInput[0] = 1;
        lockHeld = 1; assert(c.doBoFree(&a) == kIOReturnSuccess); assert(lockHeld); lockHeld = 0;
    }
    assert(c.nZombies == 0 && umaFrees == (int)IOAccelPhxNativeClient::kMaxZombies + 1 && c.umaUsed == 0);
    assert(gBoDeferred == 2 * IOAccelPhxNativeClient::kMaxZombies);   // the two refusals were not counted as deferrals
    delete[] c.zombies; delete[] c.bos; delete[] c.maps;
    printf("ok\n");
}
'''
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'test.cpp'
            path.write_text(harness)
            binary = Path(temp) / 'test'
            subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            str(path), '-o', str(binary)], check=True, capture_output=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, timeout=20)
            self.assertEqual(result.stdout, b'ok\n')


if __name__ == '__main__':
    unittest.main()
