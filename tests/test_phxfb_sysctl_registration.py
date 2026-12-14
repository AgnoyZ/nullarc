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


# Item #47 Stage 5A review fix: ordering inside PhxAMDFB::start() is correctness-critical.
# measureRefresh() is the only writer of fPanelTimingValid, which tenBitEligible() requires.
# If it runs after IOFramebuffer::start(provider), IOFramebuffer's first getPixelFormats()/
# maxDepthIndex queries see depth 1 as ineligible, defeating both -phxfb10bit and
# nvram phxfb-10bit=1 at boot. The NVRAM gate read must also precede that call.
START_BODY = re.compile(
    r"bool\s+PhxAMDFB::start\s*\(\s*IOService\s*\*\s*provider\s*\)\s*\{(.*?)\n\}",
    re.S,
)
CAPTURE_BODY = re.compile(
    r"void\s+captureTenBitDcnLocked\s*\(\s*\)\s*\{(.*?)\n    \}", re.S
)
PUBLISH_BODY = re.compile(
    r"void\s+publishTenBitState\s*\(\s*\)\s*\{(.*?)\n    \}", re.S
)
NOTE_FORMAT_BODY = re.compile(
    r"void\s+noteProgrammedSurfaceFormatLocked\s*\([^)]*\)\s*\{(.*?)\n    \}", re.S
)


class StartupOrderTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.src = SOURCE.read_text()
        match = START_BODY.search(cls.src)
        if match is None:
            raise AssertionError("PhxAMDFB::start body not found in phxfb.cpp")
        cls.start = match.group(1)
        if "IOFramebuffer::start(provider)" not in cls.start:
            raise AssertionError("IOFramebuffer::start(provider) not found in start()")

    def test_measure_refresh_precedes_framebuffer_start(self):
        self.assertIn("measureRefresh();", self.start)
        self.assertLess(
            self.start.index("measureRefresh();"),
            self.start.index("IOFramebuffer::start(provider)"),
            "measureRefresh() must run before IOFramebuffer::start(provider): "
            "otherwise fPanelTimingValid is false during the first depth-table query",
        )

    def test_nvram_gate_precedes_framebuffer_start(self):
        self.assertIn("nvramTenBitGate()", self.start)
        self.assertLess(
            self.start.index("nvramTenBitGate()"),
            self.start.index("IOFramebuffer::start(provider)"),
            "the phxfb-10bit NVRAM gate must be resolved before IOFramebuffer::start()",
        )


class DcnTelemetryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.src = SOURCE.read_text()

    def test_dp_link_is_captured(self):
        match = CAPTURE_BODY.search(self.src)
        self.assertIsNotNone(match, "captureTenBitDcnLocked() body not found")
        self.assertIn("fDcnDpLink = snap.dpLinkCntl;", match.group(1))

    def test_dp_link_is_restored_and_published(self):
        match = PUBLISH_BODY.search(self.src)
        self.assertIsNotNone(match, "publishTenBitState() body not found")
        body = match.group(1)
        self.assertIn("snap.dpLinkCntl = fDcnDpLink;", body)
        self.assertIn('setProperty("PhxFB10BitDpLink"', body)

    def test_flip_paths_refresh_the_cached_formats(self):
        # Stage 5C stale-telemetry fix: a zero-copy or scaled handoff programs HUBP/CNVC
        # directly, so both paths must feed the cached scalars (and republish only on change).
        self.assertGreaterEqual(self.src.count("noteProgrammedSurfaceFormatLocked("), 3)
        helper = NOTE_FORMAT_BODY.search(self.src)
        self.assertIsNotNone(helper, "noteProgrammedSurfaceFormatLocked() body not found")
        body = helper.group(1)
        self.assertIn("fDcnHubpFmt = surfCfg;", body)
        self.assertIn("fDcnCnvcFmt = cnvcFmt;", body)
        self.assertIn("publishTenBitState();", body)


# XNU's sysctl_root() (bsd/kern/kern_sysctl.c) treats EAGAIN as its internal retry sentinel:
#     if (error == EAGAIN) goto retry;
# A SYSCTL_PROC handler that returns EAGAIN therefore spins __sysctl at 100% in kernel space,
# unkillable, until the condition clears. Stage 5C proved this with debug.phxfb_10bit=0 while
# depth 1 was active. Every handler here must use EBUSY for a transient refusal.
SYSCTL_FN = re.compile(
    r"static int\s+(phxfb_[A-Za-z0-9_]+_sysctl)\s+SYSCTL_HANDLER_ARGS\s*\{(.*?)\n\}", re.S
)
TENBIT_GATE_SET = re.compile(
    r"int\s+tenBitGateSet\s*\(\s*bool\s+enable\s*\)\s*\{(.*?)\n    \}", re.S
)


class SysctlEagainTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.src = SOURCE.read_text()
        cls.handlers = SYSCTL_FN.findall(cls.src)
        if len(cls.handlers) < 6:
            raise AssertionError(f"expected several phxfb_*_sysctl handlers, found {len(cls.handlers)}")

    def test_no_sysctl_handler_returns_eagain(self):
        offenders = [name for name, body in self.handlers if "EAGAIN" in body]
        self.assertEqual([], offenders, f"handlers returning EAGAIN would spin XNU sysctl: {offenders}")

    def test_ten_bit_gate_set_does_not_return_eagain(self):
        match = TENBIT_GATE_SET.search(self.src)
        self.assertIsNotNone(match, "tenBitGateSet() body not found")
        self.assertNotIn("EAGAIN", match.group(1))

    def test_ten_bit_depth_active_refusal_is_ebusy(self):
        match = TENBIT_GATE_SET.search(self.src)
        self.assertIsNotNone(match, "tenBitGateSet() body not found")
        body = match.group(1)
        self.assertIn("tenBitActive()", body)
        self.assertIn("return EBUSY;", body)


if __name__ == "__main__":
    unittest.main(verbosity=2)