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


if __name__ == '__main__':
    unittest.main()
