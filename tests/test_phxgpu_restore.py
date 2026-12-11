#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""PhxGPU survives a macOS update: install.sh keeps a copy, phxboot.sh restores it and keeps the copy current.

A macOS update rebuilds CoreTypes.bundle/Contents/Library and deletes PhxGPU (the Metal plugin and Mesa); the
next boot's WindowServer then asserts "Failed to create MetalDevice". The copy lives in $G/backup/PhxGPU.tgz.
The scripts run with every system command replaced by a recording stub; tar, find and the filesystem are real.
"""
from pathlib import Path
import io
import os
import subprocess
import tarfile
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
INSTALL = ROOT / 'install/install.sh'
PHXBOOT = ROOT / 'tools/phxctl/phxboot.sh'

# every external command phxboot.sh runs: record the call, answer enough for the script to reach the restore logic
STUB = r'''#!/bin/bash
echo "$*" >> "$EVENTS"
case "$1" in
    date) date "$@" ;;
    ioreg) case "$*" in
               *' -l') echo '    "phx-build" = 34' ;;
               *-rc\ PhxAMDFB*) [ "${BOOT_M2:-0}" = 1 ] && echo "+-o class <class PhxAMDFB, id 1, registered, matched, active>" ;;
               *-rc\ NMXAccel*) [ "${BOOT_ACCEL:-1}" = 1 ] && echo "+-o class <class NMXAccel, id 2, registered, matched, active>" ;;
               *-rc\ IOFramebuffer*) echo "+-o class <class PhxAMDFB, id 1, registered, matched, active>" ;;
           esac ;;
    sysctl) case "$*" in *-n*) echo 0 ;; esac ;;
    ls) printf '%s\n' "$LS_OUT" ;;
esac
# after "done" the script only watches for hangs (while sleep 15): the test ends there
if [ "$1" = sleep ] && grep -q '^done ' "$LOG" 2>/dev/null; then kill -TERM "$PPID"; fi
exit 0
'''


def run_phxboot(gpu, *, m2=False, restored=None, accel=True):
    """Run phxboot.sh against $gpu as $G. Returns (log text, recorded commands, the PhxGPU copy's bytes)."""
    shared = gpu.parent
    events = gpu / 'events'
    commands = gpu / 'bin'
    commands.mkdir(exist_ok=True)
    (gpu / 'DiagnosticReports').mkdir(exist_ok=True)
    (gpu / 'phxctl').mkdir(exist_ok=True)
    for name in ('full.sh', 'phxctl/mesboot'):
        (gpu / name).write_text('#!/bin/bash\nexit 0\n')
        (gpu / name).chmod(0o755)
    (commands / 'stub').write_text(STUB)
    (commands / 'stub').chmod(0o755)
    for name in ('ioreg', 'sysctl', 'nvram', 'shutdown', 'sync', 'killall', 'pgrep', 'sleep', 'ls', 'touch'):
        (commands / name).write_text('#!/bin/bash\nexec "%s" "%s" "$@"\n' % (commands / 'stub', name))
        (commands / name).chmod(0o755)
    phx = shared / 'System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU'
    backup = gpu / 'backup/PhxGPU.tgz'
    backup.parent.mkdir(parents=True, exist_ok=True)
    # every scenario starts from an installed PhxGPU and a copy of it
    make_phxgpu(phx)
    make_backup(phx, backup)
    if restored == 'missing':        # the macOS update deleted PhxGPU, the copy survived
        remove_phxgpu(phx)
    elif restored == 'stale':        # a newer plugin build was installed after the copy was made
        make_phxgpu(phx, marker='new-plugin-build')
    elif restored == 'uptodate':     # the copy is newer than everything in PhxGPU
        future = time.time() + 60
        os.utime(backup, (future, future))
    script = gpu / 'phxboot.sh'
    log_path = gpu / 'phxboot.log'
    script.write_text(PHXBOOT.read_text()
                      .replace('G=/Users/Shared/gpu;', 'G=%s;' % gpu)
                      .replace('LOG=/var/log/phxboot.log;', 'LOG=%s;' % log_path)
                      .replace('PG=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU;', 'PG=%s;' % phx)
                      .replace('ALLOW=/Library/GPUBundles/nvmtl-allow.txt;', 'ALLOW=%s;' % (gpu / 'nvmtl-allow.txt'))
                      .replace('DR=/Library/Logs/DiagnosticReports', 'DR=%s' % (gpu / 'DiagnosticReports')))
    env = dict(os.environ, PATH='%s:/usr/bin:/bin' % commands, BOOT_M2=str(int(m2)), BOOT_ACCEL=str(int(accel)),
               EVENTS=str(events), LS_OUT='', LOG=str(log_path))
    events.write_text('')
    subprocess.run(['/bin/bash', str(script)], env=env, capture_output=True, text=True, timeout=60)
    return log_path.read_text(), events.read_text().splitlines(), (backup.read_bytes() if backup.exists() else b'')


def make_phxgpu(phx, marker='installed'):
    driver = phx / 'NVMTLDriver.bundle/Contents/MacOS'
    driver.mkdir(parents=True, exist_ok=True)
    (driver / 'NVMTLDriver').write_text(marker)
    (phx / 'nvmtl').mkdir(exist_ok=True)
    (phx / 'nvmtl/libvulkan_radeon.dylib').write_text('dylib')
    for cache in ('aircache', 'spvcache'):
        (phx / 'nvmtl' / cache).mkdir(exist_ok=True)
        (phx / 'nvmtl' / cache / ('%s.bin' % cache)).write_text('cache')
    os.utime(phx / 'nvmtl/libvulkan_radeon.dylib', None)


def remove_phxgpu(phx):
    subprocess.run(['/bin/rm', '-rf', str(phx)], check=True)


def make_backup(phx, backup):
    subprocess.run(['/usr/bin/tar', '-C', str(phx.parent), '--exclude', 'aircache', '--exclude', 'spvcache',
                    '-czf', str(backup), 'PhxGPU'], check=True)


class InstallKeepsPhxGPUCopy(unittest.TestCase):
    def test_installer_writes_backup_archive_without_shader_caches(self):
        source = INSTALL.read_text()
        self.assertIn('tar -C "$(dirname "$H")" --exclude aircache --exclude spvcache -czf "$G/backup/PhxGPU.tgz" PhxGPU',
                      source)
        # the copy is made after the plugin is signed and before it is linked: the archive holds the signed bundle
        self.assertLess(source.index('codesign --verify --strict "$H/NVMTLDriver.bundle"'),
                        source.index('-czf "$G/backup/PhxGPU.tgz"'))
        self.assertLess(source.index('-czf "$G/backup/PhxGPU.tgz"'), source.index('ln -sfn "$H/$n" "$L/$n"'))
        self.assertIn('mkdir -p "$G/phxctl" "$G/fw" "$G/backup"', source)


class PhxbootRestoresPhxGPU(unittest.TestCase):
    def test_restores_missing_phxgpu_from_backup(self):
        with tempfile.TemporaryDirectory() as tmp:
            gpu = Path(tmp) / 'Users/Shared/gpu'
            gpu.mkdir(parents=True)
            log, _, _ = run_phxboot(gpu, restored='missing')
            self.assertIn('PhxGPU was missing (macOS update?): restored from', log)
            phx = gpu.parent / 'System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU'
            self.assertEqual((phx / 'NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver').read_text(), 'installed')
            self.assertTrue((phx / 'nvmtl/libvulkan_radeon.dylib').exists())
            # tar keeps the archived mtimes: the restored tree is not newer than its copy, which therefore stays
            self.assertNotIn('PhxGPU copy refreshed', log)

    def test_keeps_m2_armed_when_first_attempt_fails_right_after_restore(self):
        with tempfile.TemporaryDirectory() as tmp:
            gpu = Path(tmp) / 'Users/Shared/gpu'
            gpu.mkdir(parents=True)
            # BOOT_M2=1 and no NMXAccel: the script takes m2_fail("NMXAccel did not start")
            log, events, _ = run_phxboot(gpu, m2=True, restored='missing', accel=False)
            self.assertIn('right after the PhxGPU restore: rebooting with M2 kept', log)
            self.assertFalse(any('phxagdc=0' in e for e in events), 'the normal M2 failure path must not run')
            self.assertTrue(any(e.startswith('shutdown -r now') for e in events), 'a reboot is requested')
            self.assertFalse((gpu / 'phxboot-off').exists())

    def test_without_restore_m2_failure_still_disables_m2(self):
        with tempfile.TemporaryDirectory() as tmp:
            gpu = Path(tmp) / 'Users/Shared/gpu'
            gpu.mkdir(parents=True)
            log, events, _ = run_phxboot(gpu, m2=True, restored='uptodate', accel=False)
            self.assertIn('M2 failed (NMXAccel did not start): PhxAMDFB off, rebooting', log)
            self.assertTrue(any('phxagdc=0' in e for e in events))

    def test_refreshes_backup_when_installed_phxgpu_is_newer(self):
        with tempfile.TemporaryDirectory() as tmp:
            gpu = Path(tmp) / 'Users/Shared/gpu'
            gpu.mkdir(parents=True)
            backup = gpu / 'backup/PhxGPU.tgz'
            log, _, archive_bytes = run_phxboot(gpu, restored='stale')
            self.assertIn('PhxGPU copy refreshed:', log)
            self.assertFalse((gpu / 'backup/PhxGPU.tgz.new').exists())
            with tarfile.open(fileobj=io.BytesIO(archive_bytes)) as archive:
                driver = archive.extractfile('PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver')
                self.assertEqual(driver.read(), b'new-plugin-build')
                self.assertEqual([n for n in archive.getnames() if 'cache' in n], [],
                                 'shader caches are left out of the copy')

    def test_leaves_current_backup_alone(self):
        with tempfile.TemporaryDirectory() as tmp:
            gpu = Path(tmp) / 'Users/Shared/gpu'
            gpu.mkdir(parents=True)
            log, _, after = run_phxboot(gpu, restored='uptodate')
            self.assertNotIn('PhxGPU copy refreshed', log)
            # unchanged: the copy the boot ended with is the one the scenario started from (same plugin content)
            with tarfile.open(fileobj=io.BytesIO(after)) as archive:
                driver = archive.extractfile('PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver')
                self.assertEqual(driver.read(), b'installed')


if __name__ == '__main__':
    unittest.main()
