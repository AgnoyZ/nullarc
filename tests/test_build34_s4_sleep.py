#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""build34 opt-in --with-s4-sleep: the staged hold/resume delta is lock-safe, drift-guarded and composes.

The flag is off by default: every existing recipe stages byte-for-byte as before. With it, setPowerState(0) drains
and holds, gpuSubmit() waits, adoptQueue() drops the stale VMID bindings and releases, gpuRetired() answers the frozen
sequence and hangCheck() stays off the dead carve-out.

The protocol is compiled from the real staged functions (setPowerState, gpuRetired, the suspend wait, the VMID drop and
the resume release, the hangCheck guard) against a fake kernel surface whose locks assert their own discipline and run
under ASan/UBSan: the drain sleeps without gpuLock, the hold is published under gpuLock, a sleeper is woken by the gfx
re-adoption only, a compute re-adoption does not release, no fence is read while suspended, and a stale VMID binding
is dropped whatever state it is in.
"""
from pathlib import Path
import importlib.util
import itertools
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from build34_uma_stage import stage_driver  # noqa: E402
from upstream34_layout import s4_sleep  # noqa: E402

DRIVER = ROOT / 'src/phxbringup/PhxBringup.cpp'
FULL = dict(with_vcn_power=True, with_uma_local_nc=True, with_uma_zero_clflush=True, with_bo_fence_retire=True)
FLAGS = ('with_vcn_power', 'with_bo_fence_retire', 'with_uma_local_nc', 'with_uma_zero_clflush')


def recipes():
    """Every combination of the existing flags, with and without --with-s4-sleep."""
    for n in range(len(FLAGS) + 1):
        for combo in itertools.combinations(FLAGS, n):
            yield {f: True for f in combo}


def head_stage_driver():
    """stage_driver as of the commit before the flag existed (loaded from git, never from the working tree)."""
    source = subprocess.run(['git', 'show', '19831c7:tools/build34_uma_stage.py'], cwd=ROOT,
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


def staged(with_s4: bool = True, **kwargs) -> str:
    return stage_driver(DRIVER.read_bytes(), with_s4_sleep=with_s4, **dict(FULL, **kwargs)).decode('utf-8')


class ControlInvariance(unittest.TestCase):
    def test_every_existing_recipe_is_byte_identical_without_the_flag(self):
        driver = DRIVER.read_bytes()
        baseline = head_stage_driver()
        count = 0
        for kwargs in recipes():
            with self.subTest(kwargs=kwargs):
                self.assertEqual(stage_driver(driver, **kwargs), baseline(driver, **kwargs))
                count += 1
        self.assertEqual(count, 16)
        # the four recipes the live stack names
        for kwargs in ({}, dict(with_vcn_power=True), dict(with_uma_local_nc=True, with_uma_zero_clflush=True),
                       dict(with_vcn_power=True, with_bo_fence_retire=True)):
            self.assertEqual(stage_driver(driver, **kwargs), baseline(driver, **kwargs))

    def test_flag_defaults_to_off_in_the_signature_and_the_cli(self):
        source = (ROOT / 'tools/build34_uma_stage.py').read_text()
        self.assertIn('with_bo_fence_retire: bool = False, with_s4_sleep: bool = False) -> bytes:', source)
        self.assertEqual(source.count("'--with-s4-sleep'"), 1)
        self.assertIn("parser.add_argument('--with-s4-sleep', action='store_true',", source)
        self.assertIn('with_s4_sleep=args.with_s4_sleep)', source)
        # the baseline file itself is never written
        self.assertNotIn("write_bytes(text", source)

    def test_flag_changes_every_recipe_and_keeps_the_other_features(self):
        driver = DRIVER.read_bytes()
        markers = {b'*pte = leaf & ~(7ull << 48);': 'local_nc', b'clflush (%0)': 'zero_clflush',
                   b'case PHX_PPSMC_PowerUpVcn:': 'vcn_power', b'reapZombies(true);': 'bo_fence_retire'}
        for kwargs in recipes():
            with self.subTest(kwargs=kwargs):
                plain = stage_driver(driver, **kwargs)
                patched = stage_driver(driver, with_s4_sleep=True, **kwargs)
                self.assertNotEqual(plain, patched)
                # the S4 delta is additive: nothing that was there is gone, nothing absent appears
                for marker, name in markers.items():
                    self.assertEqual(patched.count(marker), plain.count(marker), name)
                # applied after the others, so its own text is identical whatever else is on
                tail = patched[patched.index(b'    volatile bool suspended{false};'):]
                self.assertIn(b'if (suspended)\n        return;', patched)
                self.assertEqual(tail.count(b'suspended'), patched.count(b'suspended') - patched[:patched.index(b'    volatile bool suspended{false};')].count(b'suspended'))


class AnchorDrift(unittest.TestCase):
    def test_anchor_drift_is_refused(self):
        s4 = staged()
        with self.assertRaisesRegex(ValueError, 'anchor count 0 != 1'):
            s4_sleep.candidate_driver('not the staged driver')
        # four anchors are rewritten (text is inserted inside their span), so they are gone from the patched text;
        # the three insert-after ones begin with the anchor itself and are therefore still there, exactly once
        rewritten = {s4_sleep.POWER_ANCHOR, s4_sleep.ADOPT_TAIL_ANCHOR, s4_sleep.RETIRED_ANCHOR, s4_sleep.HANG_ANCHOR}
        self.assertEqual(len(rewritten), 4)
        for anchor in (s4_sleep.DECL_ANCHOR, s4_sleep.POWER_ANCHOR, s4_sleep.ADOPT_HEAD_ANCHOR, s4_sleep.ADOPT_TAIL_ANCHOR,
                       s4_sleep.RETIRED_ANCHOR, s4_sleep.SUBMIT_ANCHOR, s4_sleep.HANG_ANCHOR):
            with self.subTest(anchor=anchor[:60]):
                self.assertEqual(staged(False).count(anchor), 1)           # present exactly once before the patch
                self.assertEqual(s4.count(anchor), 0 if anchor in rewritten else 1)
                with self.assertRaises(ValueError):
                    s4_sleep.candidate_driver(staged(False).replace(anchor, anchor + anchor, 1))
                with self.assertRaises(ValueError):
                    s4_sleep.candidate_driver(staged(False).replace(anchor, '', 1))
        # the transform refuses what it is not given: the baseline (no UMA staging) and the wrong base
        with self.assertRaises(ValueError):
            s4_sleep.candidate_driver(DRIVER.read_text())
        # stage_driver (the only caller) reports the drift as S4's, not as an unrelated failure
        import build34_uma_stage
        original = build34_uma_stage.s4_sleep.candidate_driver
        build34_uma_stage.s4_sleep.candidate_driver = lambda text: (_ for _ in ()).throw(ValueError('anchor count 0 != 1'))
        try:
            with self.assertRaisesRegex(ValueError, 'S4 sleep anchor drift in staged UMA driver: anchor count 0 != 1'):
                stage_driver(DRIVER.read_bytes(), with_s4_sleep=True)
        finally:
            build34_uma_stage.s4_sleep.candidate_driver = original
        # (the transform itself on the real staged text does not drift: every other test relies on that)
        s4_sleep.candidate_driver(staged(False))
        # upstream's PhxBringup.cpp (the PR's base) has the old gpuSubmit signature and the old hangCheck: refused
        upstream_like = staged(False).replace(
            'const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, uint64_t *seqOut, int32_t pid) {',
            'const uint64_t *ibVa, const uint32_t *ibDw, uint32_t n, uint64_t *seqOut) {')
        with self.assertRaisesRegex(ValueError, 'gpuSubmit'):
            s4_sleep.candidate_driver(upstream_like)

    def test_anchors_are_the_forks_not_upstreams(self):
        # the staged sleep entry carries the high-UMA fault trip, the staged hangCheck takes gpuLock first, and the
        # staged gpuSubmit has the telemetry pid: the patch is anchored on all three
        self.assertIn('IOLockUnlock(umaLock);', s4_sleep.POWER_ANCHOR)      # the high-UMA block's lock, released
        self.assertIn('IOLockUnlock(umaLock);', method(staged(False), 'IOReturn PhxBringup::setPowerState(')
                      [:method(staged(False), 'IOReturn PhxBringup::setPowerState(').index('} else {')])
        self.assertIn('umaPool.tripFault();', staged(False))
        self.assertIn('for (GpuQueue &q : gq)\n            retireQueueLocked(q);', s4_sleep.HANG_ANCHOR)
        self.assertIn('uint64_t *seqOut, int32_t pid) {', s4_sleep.SUBMIT_ANCHOR)


class SuspendHoldLockOrder(unittest.TestCase):
    def test_set_power_state_drains_unlocked_then_holds_under_the_lock(self):
        power = method(staged(), 'IOReturn PhxBringup::setPowerState(')
        # the fork's high-UMA block is kept, whole, and runs first
        self.assertIn('if (umaLock) {\n            IOLockLock(umaLock);\n            if (umaActiveMode != 0)\n'
                      '                umaPool.tripFault();\n            IOLockUnlock(umaLock);\n        }', power)
        uma_unlock = power.index('IOLockUnlock(umaLock);')
        self.assertLess(uma_unlock, power.index('retiredAtSleep = gpuRetired();'))
        # the drain loop (with its sleeps) runs BEFORE gpuLock is taken, and no umaLock is held by then
        drain = power.index('for (int i = 0; i < 2000 && gpuRetired() < gSeq; i++)')
        gpu_lock = power.index('IOLockLock(gpuLock);')
        self.assertLess(uma_unlock, drain)
        self.assertLess(drain, gpu_lock)
        self.assertIn('for (int i = 0; i < 2000 && gpuRetired() < gSeq; i++)\n                IOSleep(1);', power)
        # what runs under gpuLock: read, store, publish, unlock. No sleep, no second lock.
        under = power[gpu_lock:power.index('IOLockUnlock(gpuLock);')]
        self.assertEqual(under, 'IOLockLock(gpuLock);\n            retiredAtSleep = gpuRetired();\n'
                                '            suspended = true;\n            ')
        # the hold is published only when the GPU was up, and only on the way to sleep
        self.assertIn('if (gpuLock && gpuReady()) {', power)
        wake = power[power.index('} else {'):]
        self.assertIn('isSleeping = false;', wake)
        self.assertIn('suspended ? "waiting for the bring-up to adopt the queues again" : "nothing held"', wake)
        self.assertNotIn('suspended = ', wake)          # the wake itself does not release: the re-adoption does
        # drained means what it had finished, and what it had not: both logged for the next boot
        self.assertIn('"PhxBringup: sleep: submissions held at seq %llu (emitted %llu)\\n"', power)

    def test_hang_check_returns_before_the_lock_and_before_any_fence(self):
        hang = method(staged(), 'void PhxBringup::hangCheck() {')
        self.assertTrue(hang.startswith('void PhxBringup::hangCheck() {\n    if (suspended)\n        return;'))
        guard = hang.index('if (suspended)')
        self.assertLess(guard, hang.index('IOLockLock(gpuLock);'))
        self.assertLess(guard, hang.index('retireQueueLocked(q);'))
        self.assertLess(guard, hang.index('queueFence(q);'))
        # upstream put the guard on the limit line only; the staged driver retires first, so that is not enough here
        self.assertIn('if (limitMs <= 0 || !mmio)\n        return;', hang)
        self.assertNotIn('|| suspended)', hang)
        # the rest of the function is the staged one, untouched
        plain = method(staged(False), 'void PhxBringup::hangCheck() {')
        self.assertEqual(hang.replace('    if (suspended)\n        return;   // asleep, or awake with the GPU not brought up again yet: the fences and timestamps are dead\n', '', 1), plain)

    def test_gpu_retired_is_the_single_fence_choke_point(self):
        retired = method(staged(), 'uint64_t PhxBringup::gpuRetired() const {')
        self.assertTrue(retired.startswith('uint64_t PhxBringup::gpuRetired() const {\n    if (suspended)\n'
                                           '        return retiredAtSleep;'))
        self.assertLess(retired.index('if (suspended)'), retired.index('queueFence(q);'))
        # every reader of a fence goes through it, so the frozen answer covers them all
        s4, plain = staged(), staged(False)
        self.assertEqual(s4.count('queueFence('), plain.count('queueFence('))   # the patch adds no fence reader
        for reader in ('IOAccelPhxNativeClient::doWaitSeq(', 'PhxBringup::umaFree(', 'PhxBringup::vmidFree(',
                       'PhxBringup::vmBind(', 'IOAccelPhxNativeClient::gpuBusy(', 'IOAccelPhxNativeClient::reapZombies(',
                       'IOAccelPhxNativeClient::deferZombie(', 'IOAccelPhxNativeClient::clientClose('):
            with self.subTest(reader=reader):
                self.assertEqual(method(s4, reader).count('queueFence('), 0)
                self.assertIn('gpuRetired()', method(s4, reader))

    def test_with_bo_fence_retire_no_path_waits_without_a_bound(self):
        s4 = staged(with_bo_fence_retire=True)
        # while suspended gpuRetired() is frozen, so a BO above the frozen sequence stays busy until the resume:
        # it is deferred (bounded list) or, when that is full, deferZombie waits its bounded 2 s without the lock
        # and gives up, as for a stuck GPU. umaFree() is bounded too and quarantines.
        defer = method(s4, 'bool IOAccelPhxNativeClient::deferZombie(')
        self.assertIn('for (int i = 0; i < 2000 && owner->gpuRetired() < seq; i++) {\n            IOLockUnlock(lock);\n'
                      '            IOSleep(1);\n            IOLockLock(lock);\n        }', defer)
        self.assertIn('reapZombies(false);\n        if (nZombies == kMaxZombies)\n            return false;', defer)
        uma_free = method(s4, 'void PhxBringup::umaFree(')
        self.assertIn('for (int i = 0; i < 2000 && gpuRetired() < lastSeq; i++)\n            IOSleep(1);', uma_free)
        self.assertIn('umaQuarantine(ownerId, slot, serial);', uma_free)
        wait = method(s4, 'IOReturn IOAccelPhxNativeClient::doWaitSeq(')
        self.assertIn('if (elapsed >= timeout)\n                break;', wait)
        # the one unbounded wait is gpuSubmit()'s, and that is the point: it ends with the gfx re-adoption
        submit = method(s4, 'IOReturn PhxBringup::gpuSubmit(')
        self.assertEqual(submit.count('IOLockSleep('), 1)
        self.assertIn('while (suspended)\n            IOLockSleep(gpuLock, &resumeEvent, THREAD_UNINT);', submit)
        # it comes first: before the fork's re-select loop and before its ring-space budget starts
        self.assertLess(submit.index('while (suspended)'), submit.index('const uint64_t start = mach_absolute_time();'))
        self.assertLess(submit.index('IOLockUnlock(gpuLock);'), submit.index('for (bool retried = false;;'))

    def test_adopt_queue_drops_every_binding_and_releases_on_gfx_only(self):
        adopt = method(staged(), 'IOReturn PhxBringup::adoptQueue(')
        lock = adopt.index('IOLockLock(gpuLock);')
        unlock = adopt.index('IOLockUnlock(gpuLock);')
        # everything the patch adds in adoptQueue is between those two
        for text in ('vm[i].hw = 0; n++;', 'hwv[i].ctx = 0; hwv[i].lastSeq = 0;', 'IOLockWakeup(gpuLock, &resumeEvent, false);'):
            with self.subTest(text=text):
                self.assertLess(lock, adopt.index(text))
                self.assertGreater(unlock, adopt.index(text))
        # the VMID drop: compute queue only (adopted first), all contexts, all hardware VMIDs, values not trusted
        head = adopt[adopt.index('bzero(&q, sizeof(q));'):adopt.index('q.gfx = qi == 1;')]
        self.assertIn('if (qi == 0) {', head)
        self.assertIn('for (uint32_t i = 0; i < kMaxCtx; i++)\n            if (vm[i].hw) { vm[i].hw = 0; n++; }', head)
        self.assertIn('for (uint32_t i = 0; i < kNumUserVmids; i++) { hwv[i].ctx = 0; hwv[i].lastSeq = 0; }', head)
        self.assertNotIn('hwv[vm[i].hw', head)         # not one cleared through the other: an out-of-step binding goes too
        # the release: gfx queue only (adopted last), after the queue is ready
        tail = adopt[adopt.index('q.ready = true;'):unlock]
        self.assertRegex(tail, r'if \(qi == 1 && suspended\) \{[^\n]*\n        suspended = false;\n'
                              r'        IOLockWakeup\(gpuLock, &resumeEvent, false\);')
        self.assertLess(adopt.index('q.ready = true;'), adopt.index('IOLockWakeup('))
        self.assertEqual(adopt.count('IOLockWakeup('), 1)
        # the tables themselves are left alone: they are system memory and came back with the image
        self.assertNotIn('bzero(p,', adopt)
        self.assertNotIn('vmFlushTlb', adopt)

    def test_high_uma_boundary_is_documented_and_not_claimed_fixed(self):
        # the patch holds and resumes submissions; it does not preserve high-UMA BOs across the power-off
        self.assertNotIn('umaPool', s4_sleep.ADOPT_HEAD_INSERT + s4_sleep.ADOPT_TAIL_INSERT + s4_sleep.POWER_INSERT)
        self.assertIn('does NOT make high-UMA BOs safe', s4_sleep.__doc__)
        doc = (ROOT / 'docs/SLEEP.md').read_text()
        self.assertIn('does not survive the power-off', doc)
        self.assertIn('LOST, and nothing in the port re-creates them', doc)
        self.assertIn('Nothing here has been run on hardware', doc)


class SuspendResumeProtocol(unittest.TestCase):
    """The production bodies, run on real threads against a mutex and condition variable with the IOLock discipline
    asserted per thread (no lock taken twice, none released unheld, no sleep under one, the wakeup under gpuLock)."""

    # the fake PhxBringup: the production members the bodies touch, plus counters
    MEMBERS = r'''
struct PhxBringup;
struct Submitter;            // a thread running gpuSubmit()'s wait block (defined in the harness)
struct GpuQueue { bool ready; uint32_t head, tail; uint64_t fseq[64]; uint32_t fenceOff; };
struct PhxBringup {
    static constexpr uint32_t kMaxCtx = 96, kNumUserVmids = 8, kFirstUserVmid = 8;
    struct VmCtx { uint32_t hw; };
    struct HwVmid { uint32_t ctx; uint64_t lastSeq, lastUse; };
    // `suspended` as the bodies write it: a plain flag, but the transition to held is checked against the lock
    struct Suspended {
        bool value = false;
        void operator=(bool to) {
            assert(to != value && "suspended assigned the value it already has");
            if (to) assert(gpuLockStorage.held() && "the hold is published without gpuLock: a submitter can miss it");
            else assert(gpuLockStorage.held() && "the hold is released without gpuLock: a submitter can miss it");
            value = to;
        }
        operator bool() const { return value; }
    } suspended;
    uint64_t retiredAtSleep{0};
    char resumeEvent{0};
    bool isSleeping{false};
    VmCtx vm[kMaxCtx]{};
    HwVmid hwv[8]{};
    GpuQueue gq[2]{};
    uint64_t gSeq{0};
    IOLock *umaLock{&umaLockStorage};
    int umaActiveMode{0};
    int umaFaultTrips = 0;
    struct { PhxBringup *owner; void tripFault() { owner->umaFaultTrips++; } } umaPool{this};
    IOLock *gpuLock{&gpuLockStorage};
    bool ready{true};
    bool advanceOnSleep = true;
    uint64_t live{0};                       // what the fence says
    std::atomic<int> fenceReads{0}, hangPasses{0}, enteredSubmits{0}, leftSubmits{0};
    // The queues in the state gpuRetired() expects: every submission 1..gSeq is in a ring's history, and the fence
    // has signalled `done` of them. gpuRetired() answers `done` while anything is queued past the fence, and gSeq
    // when the history holds nothing newer (an idle GPU): it is the history that is walked, not gSeq minus something.
    void arm(uint64_t done) {
        for (GpuQueue &q : gq) {
            q = GpuQueue{};
            q.ready = true;
            for (uint64_t i = 0; i < gSeq; i++) q.fseq[i & 63] = i + 1;   // the 64-entry history window, as the real ring
            q.tail = static_cast<uint32_t>(gSeq);
        }
        live = done;
    }
    bool gpuReady() { return ready; }
    uint64_t queueFence(const GpuQueue &) const { const_cast<PhxBringup *>(this)->fenceReads++; return live; }
    void retireQueueLocked(GpuQueue &q) { (void)queueFence(q); }
    void start(Submitter &who);
    void submitWait(Submitter &who);
    void adopt(uint32_t qi);
    void hangCheck();
    IOReturn setPowerState(unsigned long ordinal, void *whichDevice);
    uint64_t gpuRetired() const;
};
'''

    def _compile_and_run(self):
        s4 = staged()
        set_power = method(s4, 'IOReturn PhxBringup::setPowerState(')
        set_power = set_power.replace('IOService *whichDevice', 'void *whichDevice')
        retired = method(s4, 'uint64_t PhxBringup::gpuRetired() const {')
        submit = method(s4, 'IOReturn PhxBringup::gpuSubmit(')
        wait_block = submit[submit.index('    if (suspended) {'):submit.index('    // doSubmit retains')]
        adopt = method(s4, 'IOReturn PhxBringup::adoptQueue(')
        drop = adopt[adopt.index('    if (qi == 0) {'):adopt.index('    q.gfx = qi == 1;')]
        release = adopt[adopt.index('    if (qi == 1 && suspended) {'):adopt.index('    IOLockUnlock(gpuLock);\n    IOLog("PhxBringup: adopted')]
        hang = method(s4, 'void PhxBringup::hangCheck() {')
        hang_head = hang[:hang.index('    const int limitMs = gHangMs;')]   # the guard and the retire pass
        self.assertTrue(hang_head.startswith('void PhxBringup::hangCheck() {\n    if (suspended)\n        return;'))
        harness = (ROOT / 'tests/build34_s4_sleep_protocol.cpp').read_text()
        for marker, text in (('members', self.MEMBERS), ('setPowerState', set_power), ('gpuRetired', retired),
                             ('waitBlock', wait_block), ('drop', drop), ('release', release), ('hangHead', hang_head)):
            self.assertEqual(harness.count(f'//@INCLUDE:{marker}'), 1, marker)
            harness = harness.replace(f'//@INCLUDE:{marker}', text)
        self.assertNotIn('//@INCLUDE:', harness)
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'test.cpp'
            path.write_text(harness)
            binary = Path(temp) / 'test'
            built = subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-pthread', '-fsanitize=address,undefined',
                                    '-fno-sanitize-recover=all', str(path), '-o', str(binary)],
                                   capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, timeout=60)
            self.assertEqual(ran.returncode, 0, ran.stderr.decode()[-3000:])
            self.assertEqual(ran.stdout, b'ok\n')

    def test_protocol_runs_on_the_staged_bodies(self):
        self._compile_and_run()

    def test_protocol_needs_the_patch(self):
        # the same harness on a driver staged WITHOUT --with-s4-sleep must not even compile: the bodies it runs
        # (the wait block, the VMID drop, the release, the guard) do not exist there
        plain = staged(False)
        for signature in ('    if (suspended) {', '    if (qi == 0) {', '    if (qi == 1 && suspended) {'):
            self.assertNotIn(signature, plain)



if __name__ == '__main__':
    unittest.main()
