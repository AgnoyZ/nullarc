#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""PhxAccel S4 wake: debug.nvaccelfb=9 closes the display machine's open mode change, debug.phxfb_wake=1 opens the
IOFramebuffer paging gate, and neither touches the zero-copy scanout or hardware-cursor paths (upstream PR #20).

resumeDisplay() is compiled from the real body against a fake display machine and run under ASan/UBSan: under fRegLock,
each open display_mode_will_change is closed with its did_change (bounded), and the accelerator is enabled only when
the enabled bit is clear, so a second write after a successful resume is a no-op and never enables twice.
"""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
ACCEL = ROOT / 'src/phxaccel/accel'
NV = (ACCEL / 'nvrm-accel.cpp').read_text()
FB = (ACCEL / 'phxfb.cpp').read_text()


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


class NvAccelResumeDisplay(unittest.TestCase):
    def test_sysctl_9_dispatches_to_resume_display_before_the_level_ladder(self):
        trigger = method(NV, '    static void triggerFromSysctl(int how) {')
        # the resume is a thing of its own: it is dispatched first and returns, never falling into how >= 4/3
        self.assertLess(trigger.index('if (how == 9) { gAccel->resumeDisplay(); return; }'),
                        trigger.index('if (how >= 4) gNvAperture = 1;'))
        self.assertIn('if (how >= 3) {', trigger)   # the existing level ladder, kept
        self.assertIn('gAccel->deliverModeChange();', trigger)
        self.assertIn('gAccel->registerFramebuffer(how);', trigger)

    def test_resume_display_closes_open_mode_changes_under_the_lock_and_enables_once(self):
        body = method(NV, '    void resumeDisplay() {')
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#define ALOG(...) do { } while (0)
// the display machine's nest count lives at +0x10c and its pipe count at +0x108 (fork offsets, as reportPipeGates
// reads them): the fake is padded past both so the production reads stay inside the object
struct DisplayMachine { uint8_t pad[0x108]; uint32_t pipes = 0; uint32_t nest = 0; uint8_t rest[0x40] = {};
                      int did = 0; void display_mode_did_change(int) { did++; if (nest) nest--; } };
static int lockHeld = 0, enables = 0, gates = 0;
#define IOLockLock(l) do { assert(!lockHeld); lockHeld = 1; } while (0)
#define IOLockUnlock(l) do { assert(lockHeld); lockHeld = 0; } while (0)
#define IOLockSleep(l, e, t) do { assert(lockHeld); lockHeld = 0; lockHeld = 1; } while (0)
// the accelerator flags byte sits at object offset 0xc78: pad the fake object so the production read lands on it
struct NVAccel {
    uint8_t pad[0xc78]; uint8_t accelFlags = 0;
    DisplayMachine *fDM = nullptr; int *fRegLock = nullptr;
    void enableFromHook(const char *) { enables++; accelFlags |= 0x2; }
    void reportPipeGates(const char *) { gates++; }
    void resumeDisplay();
};
'''
        # the fork's offsets: the nest count lives at fDM + 0x10c, the accelerator flags at this + 0xc78
        self.assertIn('dm + 0x10c', body)
        self.assertIn('(const uint8_t *)this + 0xc78', body)
        # the body is compiled as the NVAccel member it is: its unqualified fDM / fRegLock / enableFromHook resolve
        harness += body.replace('void resumeDisplay() {', 'void NVAccel::resumeDisplay() {') + r'''
int main() {
    NVAccel a; DisplayMachine dm; int lock = 0;
    a.fDM = &dm; a.fRegLock = &lock;
    // asleep: one mode change open, accelerator disabled -> closed once, enabled once, all under the lock
    dm.nest = 1; a.accelFlags = 0;
    a.resumeDisplay();
    assert(dm.nest == 0 && dm.did == 1 && enables == 1 && gates == 1 && !lockHeld);
    // awake again (a second write): nothing open, already enabled -> no did_change, no second enable
    a.resumeDisplay();
    assert(dm.nest == 0 && dm.did == 1 && enables == 1);
    // a nest the hardware never clears is bounded: at most four did_change per resume
    DisplayMachine stuck; NVAccel b; b.fDM = &stuck; b.fRegLock = &lock;
    stuck.nest = 3; b.resumeDisplay();
    assert(stuck.did == 3 && stuck.nest == 0 && (b.accelFlags & 0x2));
    // a nest above four: closed four times and then left alone (bounded, no spin)
    DisplayMachine deep; NVAccel e; e.fDM = &deep; e.fRegLock = &lock; deep.nest = 9; e.resumeDisplay();
    assert(deep.did == 4 && deep.nest == 5 && (e.accelFlags & 0x2));
    // no display machine: nothing happens at all (and the lock is never taken)
    NVAccel c; c.fRegLock = &lock; c.resumeDisplay();
    assert(!lockHeld && enables == 3);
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

    def test_struct_offsets_match_the_fork(self):
        # the same two offsets the fork's own diagnostics already read (deliverModeChange / reportPipeGates)
        self.assertEqual(NV.count('dm + 0x10c'), 3)        # deliverModeChange log, resumeDisplay log x2
        self.assertEqual(NV.count('this + 0xc78'), 2)      # reportPipeGates, resumeDisplay
        self.assertEqual(NV.count('dm + 0x108'), 3)


class PhxFbWake(unittest.TestCase):
    def test_wake_sysctl_is_registered_once_with_the_framebuffer_and_removed_on_stop(self):
        self.assertIn('SYSCTL_PROC(_debug, OID_AUTO, phxfb_wake, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, 0, 0, sysctl_fbwake, "I",',
                      FB)
        self.assertEqual(FB.count('sysctl_register_oid(&sysctl__debug_phxfb_wake);'), 1)
        self.assertEqual(FB.count('sysctl_unregister_oid(&sysctl__debug_phxfb_wake);'), 1)
        # installed from start() right after registerPowerDriver, uninstalled first thing in stop()
        start = method(FB, 'bool PhxAMDFB::start(IOService *provider)')
        self.assertIn('{ extern void phxFbWakeInstall(void *); phxFbWakeInstall(this); }', start)
        self.assertLess(start.index('registerPowerDriver(this, states, 2);'), start.index('phxFbWakeInstall(this);'))
        stop = method(FB, 'void PhxAMDFB::stop(IOService *provider)')
        self.assertIn('if (gFbSelf == this) { gFbSelf = nullptr; sysctl_unregister_oid(&sysctl__debug_phxfb_wake); }', stop)
        # gFbSelf is cleared before anything can still hand it out to a sysctl writer
        self.assertLess(stop.index('gFbSelf = nullptr;'), stop.index('curDisableImmediate();'))
        # the installer is idempotent: a second framebuffer cannot take the oid over
        install = method(FB, 'void phxFbWakeInstall(void *fb) {')
        self.assertIn('if (!gFbSelf) {', install)

    def test_force_wake_opens_the_gate_under_the_controller_work_loop(self):
        gate = method(FB, '    static IOReturn wakeGated(OSObject *o, void *, void *, void *, void *) {')
        self.assertIn('me->pagingState = true;', gate)
        self.assertIn('wl->runAction(&PhxAMDFB::wakeGated, this);', FB)
        self.assertIn('wakeupGate(e, false)', gate)   # oneThread = false: every sleeper on fServerConnect is woken
        self.assertIn('Gate::wake(wl, &me->fServerConnect);', gate)
        force = method(FB, '    void forceWake() {')
        # no work loop: the gate is still opened, and the DidWake / DidPowerOn pair is delivered either way
        self.assertIn('if (wl) wl->runAction(&PhxAMDFB::wakeGated, this); else pagingState = true;', force)
        self.assertIn('deliverFramebufferNotification(kIOFBNotifyDidWake, (void *)true);', force)
        self.assertIn('deliverFramebufferNotification(kIOFBNotifyDidPowerOn, (void *)false);', force)
        self.assertLess(force.index('kIOFBNotifyDidWake'), force.index('kIOFBNotifyDidPowerOn'))
        # only a write of 1 (any non-zero) forces a wake, and the counter only then moves
        handler = method(FB, 'static int sysctl_fbwake SYSCTL_HANDLER_ARGS {')
        self.assertIn('if (err || !req->newptr) return err;', handler)   # a read returns the count
        self.assertIn('if (v && gFbSelf) { gFbSelf->forceWake(); gFbWakes++;', handler)

    def test_zero_copy_and_cursor_hooks_are_untouched(self):
        # the wake gate is additive: nothing of the fork's zero-copy scanout or hardware cursor is routed through it
        for oid in ('phxfb_alias', 'phxfb_zerocopy', 'phxfb_zc_flips', 'phxfb_zc_faults', 'phxfb_hwcursor'):
            self.assertEqual(FB.count(f'&sysctl__debug_{oid}'), 1, oid)   # one kFbOids entry, registered by the loop
        self.assertNotIn('phxfb_wake', FB[FB.index('kFbOids[] ='):FB.index('kFbOids[] =') + 600])
        force = method(FB, '    void forceWake() {')
        for hook in ('zcHome', 'curDisableImmediate', 'curFreeBuffer', 'zcCleanupPageTables', 'hwcursor', 'zerocopy'):
            self.assertNotIn(hook, force, hook)
        gate = method(FB, '    static IOReturn wakeGated(')
        for hook in ('zcHome', 'curDisableImmediate', 'hwcursor', 'zerocopy'):
            self.assertNotIn(hook, gate, hook)
        # the sleep entry (setPowerState(0)) keeps its zero-copy teardown exactly as before
        set_power = method(FB, '    IOReturn setPowerState(unsigned long ordinal, IOService *) override {')
        self.assertIn('curDisableImmediate();\n            (void)zcHome(true);', set_power)
        self.assertIn('handleEvent(ordinal ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff);', set_power)
        self.assertIn('return kIOPMAckImplied;', set_power)
        # stop() still tears the zero-copy path down in order: home, page tables, cursor buffer
        stop = method(FB, 'void PhxAMDFB::stop(IOService *provider)')
        self.assertLess(stop.index('zcHome(true)'), stop.index('zcCleanupPageTables();'))
        self.assertLess(stop.index('zcCleanupPageTables();'), stop.index('curFreeBuffer();'))


class PhxFbZeroCopyPostWake(unittest.TestCase):
    """Option A (the coordinator's ruling): no eager DCN re-arm. zcFlip() re-arms lazily and falls back to a copy;
    this adds only read-only observability of that, and changes no boot behaviour."""

    def test_the_two_sysctls_are_read_only_and_travel_with_the_fb_table(self):
        # both in kFbOids[], so start()'s loop registers them and stop()'s loop takes them away: nothing is added
        # to either function by hand
        table = FB[FB.index('kFbOids[] ='):FB.index('static bool gFbSysctl;')]
        for oid in ('phxfb_zc_state', 'phxfb_zc_arm_refused'):
            self.assertEqual(FB.count(f'&sysctl__debug_{oid}'), 1, oid)
            self.assertIn(f'&sysctl__debug_{oid}', table)
        self.assertIn('SYSCTL_PROC(_debug, OID_AUTO, phxfb_zc_state, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,\n'
                      '            phxfb_zc_state_sysctl, "I",', FB)
        self.assertIn('SYSCTL_QUAD(_debug, OID_AUTO, phxfb_zc_arm_refused, CTLFLAG_RD | CTLFLAG_LOCKED, &gZcArmRefused,',
                      FB)
        # the table is what is registered: one loop each way, and no oid of ours outside it
        self.assertEqual(FB.count('if (!gFbSysctl) { for (auto *o : kFbOids) sysctl_register_oid(o); gFbSysctl = true; }'), 1)
        self.assertEqual(FB.count('if (gFbSysctl) { for (auto *o : kFbOids) sysctl_unregister_oid(o); gFbSysctl = false; }'), 1)
        for oid in ('phxfb_zc_state', 'phxfb_zc_arm_refused'):
            self.assertNotIn(f'sysctl_register_oid(&sysctl__debug_{oid})', FB)
            self.assertNotIn(f'sysctl_unregister_oid(&sysctl__debug_{oid})', FB)

    def test_state_is_read_only_and_reads_under_the_zero_copy_lock(self):
        # the definition: the name appears before this as a forward declaration
        handler = method(FB, 'static int phxfb_zc_state_sysctl SYSCTL_HANDLER_ARGS\n{')
        self.assertIn('if (req->newptr) return EPERM;', handler)            # a write is refused
        self.assertNotIn('__atomic_store_n', handler)                        # and it stores nothing
        self.assertIn('value = fb->zcState();', handler)
        # no framebuffer: it reads 0 (disarmed), and never dereferences a null instance
        self.assertIn('if (PhxAMDFB *fb = __atomic_load_n(&gPhxFbInstance, __ATOMIC_ACQUIRE)) value = fb->zcState();', handler)
        state = method(FB, '    int zcState() {')
        self.assertIn('IOLockLock(fZcLock);', state)
        self.assertIn('IOLockUnlock(fZcLock);', state)
        self.assertIn('if (!fZcLock) return 0;', state)
        # tripped wins over armed: zcFlip() refuses a tripped framebuffer whether or not it is armed
        self.assertIn('const int state = fZcTripped ? 2 : (fZcArmed ? 1 : 0);', state)
        for write in ('fZcArmed =', 'fZcTripped =', 'gPhxZeroCopy =', 'zcWrite', 'zcRead', 'zcArm', 'zcHome'):
            self.assertNotIn(write, state, write)
        # public, because the handler is a free function; and that is the one new public member
        public = FB[FB.index('    IOReturn zcDisableImmediate() { return zcHome(true); }'):]
        self.assertLess(public.index('int zcState()'), 600)

    def test_lazy_re_arm_is_the_only_arming_path_and_a_refusal_is_counted_where_it_bites(self):
        # zcArm() has exactly one caller: zcFlip(), lazily, on a flip. Nothing calls it from a wake path.
        code = chr(10).join(line.split('//')[0] for line in FB.split(chr(10)))   # the code, without its comments
        self.assertEqual(code.count('zcArm()'), 2, 'its definition and the one call')
        flip = method(FB, '    IOReturn zcFlip(PhxZeroCopyFlipRequest *request) {')
        self.assertIn('        if (!zcArm()) {', flip)
        # the count is taken inside that branch, before the lock is let go
        branch = flip[flip.index('        if (!zcArm()) {'):flip.index('        IOMemoryDescriptor *memory = static_cast<IOMemoryDescriptor *>(request->memoryDescriptor);')]
        self.assertIn('OSAddAtomic64(1, &gZcArmRefused);', branch)
        self.assertLess(branch.index('OSAddAtomic64(1, &gZcArmRefused);'), branch.index('IOLockUnlock(fZcLock);'))
        # and nowhere else: a refusal that is not acted on is not a refusal
        # declared once, read by its sysctl once, and written in exactly one place: that branch
        self.assertEqual(FB.count('gZcArmRefused'), 3)
        self.assertEqual(FB.count('static SInt64 gZcArmRefused;'), 1)
        self.assertIn('CTLFLAG_RD | CTLFLAG_LOCKED, &gZcArmRefused,', FB)
        for name in ('forceWake', 'wakeGated', 'setPowerState', 'stop', 'start', 'phxFbWakeInstall', 'sysctl_fbwake'):
            signature = {'forceWake': '    void forceWake() {', 'wakeGated': '    static IOReturn wakeGated(',
                         'setPowerState': '    IOReturn setPowerState(unsigned long ordinal, IOService *) override {',
                         'stop': 'void PhxAMDFB::stop(IOService *provider)', 'start': 'bool PhxAMDFB::start(IOService *provider)',
                         'phxFbWakeInstall': 'void phxFbWakeInstall(void *fb) {',
                         'sysctl_fbwake': 'static int sysctl_fbwake SYSCTL_HANDLER_ARGS {'}[name]
            for hook in ('zcArm', 'gZcArmRefused', 'zcState'):
                self.assertNotIn(hook, method(FB, signature), f'{name}: {hook}')

    def test_zc_state_runs_against_the_real_body(self):
        # the real zcState() and the real handler, compiled against a fake lock and framebuffer, under ASan/UBSan.
        # The handler is taken from its definition: its name appears earlier in the file as a forward declaration.
        state = method(FB, '    int zcState() {')
        handler = method(FB, 'static int phxfb_zc_state_sysctl SYSCTL_HANDLER_ARGS\n{')
        harness = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cerrno>
// the instance pointer is a plain one here: its atomics are the kernel's, not what is under test
#define __atomic_load_n(p, o) (*(p))
struct IOLock {};
static IOLock theLock;
static int lockDepth = 0, lockTaken = 0;
static void IOLockLock(IOLock *) { assert(lockDepth == 0); lockDepth = 1; lockTaken++; }
static void IOLockUnlock(IOLock *) { assert(lockDepth == 1); lockDepth = 0; }
struct Req { void *newptr = nullptr; };
struct Oid {};
static int handled = 0;
static int sysctl_handle_int(Oid *, int *v, int, Req *) { handled++; return 0; }
struct PhxAMDFB {
    IOLock *fZcLock = &theLock;
    bool fZcArmed = false, fZcTripped = false;
    int zcState();
};
static PhxAMDFB *gPhxFbInstance = nullptr;
#define SYSCTL_HANDLER_ARGS (Oid *oidp, void *arg1, int arg2, Req *req)   // the parentheses are part of it
"""
        harness += state.replace('    int zcState() {', 'int PhxAMDFB::zcState() {') + '\n' + handler + r"""
int main() {
    PhxAMDFB fb; gPhxFbInstance = &fb;
    Oid oid; void *arg = nullptr; Req read;
    int value = 99;
    // disarmed (as after a sleep: zcHome(true) cleared fZcArmed)
    assert(fb.zcState() == 0 && lockDepth == 0);
    // armed, as the next flip's lazy zcArm() leaves it
    fb.fZcArmed = true; assert(fb.zcState() == 1);
    // tripped wins over armed
    fb.fZcTripped = true; assert(fb.zcState() == 2);
    fb.fZcArmed = false; assert(fb.zcState() == 2);
    fb.fZcTripped = false; assert(fb.zcState() == 0);
    // the handler: a read goes through and the lock is taken for it, and is not held after
    const int before = lockTaken;
    int rc = phxfb_zc_state_sysctl(&oid, arg, 0, &read);
    assert(rc == 0 && handled == 1 && lockTaken == before + 1 && lockDepth == 0);
    // a write is refused before anything is read: the state is untouched, the lock is not taken
    fb.fZcArmed = true;
    Req write; int dummy; write.newptr = &dummy;
    const int taken = lockTaken; const int did = handled;
    rc = phxfb_zc_state_sysctl(&oid, arg, 0, &write);
    assert(rc == EPERM && handled == did && lockTaken == taken && fb.fZcArmed == true);
    assert(fb.zcState() == 1);                       // (this takes the lock itself, so the baseline moves)
    const int taken2 = lockTaken;
    // no framebuffer: it answers 0, handles the read, and takes no lock
    gPhxFbInstance = nullptr;
    rc = phxfb_zc_state_sysctl(&oid, arg, 0, &read);
    assert(rc == 0 && handled == did + 1 && lockTaken == taken2);
    // a framebuffer with no lock yet: 0, and no lock
    gPhxFbInstance = &fb; fb.fZcLock = nullptr;
    assert(fb.zcState() == 0 && lockTaken == taken2);
    fb.fZcArmed = true;
    printf("ok\n");
}
"""
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'test.cpp'
            path.write_text(harness)
            binary = Path(temp) / 'test'
            built = subprocess.run(['clang++', '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                                    str(path), '-o', str(binary)], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            result = subprocess.run([str(binary)], capture_output=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr.decode()[-2000:])
            self.assertEqual(result.stdout, b'ok\n')


if __name__ == '__main__':
    unittest.main()
