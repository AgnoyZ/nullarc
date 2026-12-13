#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Every debug.phxfb_* sysctl declared with a SYSCTL_* macro must also be registered.

A `SYSCTL_PROC`/`SYSCTL_INT`/... declaration only defines an oid structure; PhxAMDFB
registers the oids it serves by walking `kFbOids[]` in `start()`. An oid that is declared
but missing from that array still compiles, links and boots, but the name never appears at
runtime (`sysctl` returns ENOENT) — exactly how `debug.phxfb_10bit` shipped unregisterable
in the 127C11F9 candidate. This static check turns that omission into a test failure.

It also rejects the reverse drift (an entry in the array with no declaration here), so the
two lists stay a matched pair.
"""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "src/phxaccel/accel/phxfb.cpp"

DECL = re.compile(r"SYSCTL_[A-Z_]+\(\s*_debug\s*,\s*OID_AUTO\s*,\s*([A-Za-z0-9_]+)")
ARRAY = re.compile(
    r"static\s+struct\s+sysctl_oid\s*\*\s*const\s+kFbOids\s*\[\s*\]\s*=\s*\{(.*?)\}\s*;",
    re.S,
)
ENTRY = re.compile(r"sysctl__debug_([A-Za-z0-9_]+)")


class SysctlRegistrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.src = SOURCE.read_text()
        array = ARRAY.search(cls.src)
        if array is None:
            raise AssertionError("kFbOids[] initializer not found in phxfb.cpp")
        cls.declared = set(DECL.findall(cls.src))
        cls.registered = set(ENTRY.findall(array.group(1)))
        if "for (auto *o : kFbOids) sysctl_register_oid(o);" not in cls.src:
            raise AssertionError("start() no longer registers kFbOids[]")

    def test_every_declared_oid_is_registered(self):
        missing = sorted(self.declared - self.registered)
        self.assertEqual([], missing, f"declared but never registered: {missing}")

    def test_no_registered_oid_is_missing_a_declaration(self):
        stale = sorted(self.registered - self.declared)
        self.assertEqual([], stale, f"registered but not declared here: {stale}")

    def test_ten_bit_gate_is_registered(self):
        self.assertIn("phxfb_10bit", self.declared)
        self.assertIn("phxfb_10bit", self.registered)


if __name__ == "__main__":
    unittest.main(verbosity=2)