#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Installer safety: the pre-flight diagnostic tells an injected-but-unattached PhxBringup from a missing binary."""
from pathlib import Path
import os
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
INSTALL = ROOT / 'install/install.sh'


def method(source: str, signature: str) -> str:
    """The body of the function whose line starts with `signature` (production C, extracted for a host build)."""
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


class InstallAttachmentDiagnostics(unittest.TestCase):
    def check_attachment(self, registry, loaded, kmutil_status=0):
        # run the real diagnostic block with ioreg/kmutil replaced by fixed output; say/fail record the verdict
        source = INSTALL.read_text()
        start = source.index('IOR=$(ioreg -l -w0)')
        end = source.index('for f in EFI/OC/Kexts/', start)
        harness = """say() { printf '%s\\n' "$*"; }
fail() { say "  ✗ $*"; FAILED=1; }
FAILED=0
ioreg() { printf '%s\\n' "$REGISTRY"; }
kmutil() { printf '%s\\n' "$LOADED"; return "$KMUTIL_STATUS"; }
""" + source[start:end] + '\nexit "$FAILED"\n'
        return subprocess.run(['bash', '-c', harness], capture_output=True, text=True,
                              env=dict(os.environ, REGISTRY=registry, LOADED=loaded, KMUTIL_STATUS=str(kmutil_status)))

    def test_injected_binary_without_service_explains_attachment_failure(self):
        result = self.check_attachment('', 'org.drip.PhxBringup (1.0.0)')
        self.assertEqual(result.returncode, 1)
        self.assertIn('binary is loaded, but no attached service', result.stdout)
        self.assertIn('PCI/subsystem IDs', result.stdout)
        self.assertIn('injection', result.stdout)
        self.assertNotIn('Kernel -> Add', result.stdout)

    def test_missing_binary_explains_opencore_configuration(self):
        result = self.check_attachment('', '')
        self.assertEqual(result.returncode, 1)
        self.assertIn('Kernel -> Add', result.stdout)
        self.assertNotIn('binary is loaded', result.stdout)

    def test_kmutil_failure_reads_as_not_loaded(self):
        # the installer runs under `set -euo pipefail`: a failing `kmutil showloaded` must neither abort the script
        # nor print a misleading "binary is loaded"; the user gets the OpenCore hint instead
        result = self.check_attachment('', 'org.drip.PhxBringup (1.0.0)', kmutil_status=1)
        self.assertEqual(result.returncode, 1)
        self.assertNotIn('binary is loaded', result.stdout)
        self.assertIn('Kernel -> Add', result.stdout)
        self.assertEqual(result.stdout.count('✗'), 1)

    def test_attached_service_reports_start_success(self):
        result = self.check_attachment('"phx-build" = 34', '')
        self.assertEqual(result.returncode, 0)
        self.assertIn('attached and started (build 34)', result.stdout)

    def test_installer_never_touches_the_system_before_the_checks_pass(self):
        source = INSTALL.read_text()
        checks_end = source.index('[ $CHECK = 1 ] && { say "All checks passed')
        head = source[:checks_end]
        for word in ('ditto ', 'install -m', 'ln -sfn', 'rm -rf /Library', 'launchctl'):
            self.assertNotIn(word, head, word)


class InstallerBackupSafety(unittest.TestCase):
    def test_phxgpu_copy_is_written_after_signing_and_before_linking(self):
        source = INSTALL.read_text()
        self.assertIn('mkdir -p "$G/phxctl" "$G/fw" "$G/backup"', source)
        self.assertLess(source.index('codesign --verify --strict "$H/NVMTLDriver.bundle"'),
                        source.index('-czf "$G/backup/PhxGPU.tgz"'))
        self.assertLess(source.index('-czf "$G/backup/PhxGPU.tgz"'), source.index('ln -sfn "$H/$n" "$L/$n"'))


if __name__ == '__main__':
    unittest.main()
