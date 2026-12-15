#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Static wiring checks for Item #81 display size, color override and DRR refresh support.

These are CPU-only source checks; they do not compile or run the kext. The C++ unit tests
exercise the pure size/refresh/override logic and the runtime build verifies compilation.
"""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
PHXFB = ROOT / "src/phxaccel/accel/phxfb.cpp"
HIDPI = ROOT / "src/phxaccel/accel/phx_hidpi_modes.h"
DRR_HEADER = ROOT / "src/phxaccel/accel/phx_drr_refresh.h"
SIZE_HEADER = ROOT / "src/phxaccel/accel/phx_panel_size.h"
TABLES = ROOT / "src/phxbringup/v2/PhxV2Tables.h"


def function_body(src: str, signature_pattern: str) -> str:
    match = re.search(signature_pattern + r"\s*\{(.*?)\n    \}", src, re.S)
    if match is None:
        raise AssertionError(f"function body not found for pattern: {signature_pattern}")
    return match.group(1)


class DisplayWiringTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.src = PHXFB.read_text()
        cls.hidpi = HIDPI.read_text()
        cls.drr = DRR_HEADER.read_text()
        cls.size = SIZE_HEADER.read_text()

    def test_headers_exist_and_are_included(self):
        self.assertTrue(SIZE_HEADER.exists())
        self.assertTrue(DRR_HEADER.exists())
        self.assertIn('#include "phx_panel_size.h"', self.src)
        self.assertIn('#include "phx_drr_refresh.h"', self.src)
        self.assertIn("namespace phx::panelsize", self.size)
        self.assertIn("namespace phx::drr", self.drr)
        self.assertIn("needsLateAttachNotify", self.size)
        self.assertIn("fillImageDimensions", self.size)
        self.assertIn("vTotalForRefresh", self.drr)
        self.assertIn("restoreSnapshot", self.drr)

    def test_panel_size_wired_at_all_callbacks(self):
        get_info = function_body(
            self.src,
            r"IOReturn\s+getInformationForDisplayMode\s*\([^)]*\)\s*override")
        self.assertLess(get_info.index("refreshPanelSizeFromEdid();"),
                        get_info.index("ensureModes();"))
        self.assertIn("phx::panelsize::fillImageDimensions(*info, size);", get_info)
        self.assertIn("e->refreshMilliHz ? e->refreshMilliHz : fRefreshMilliHz", get_info)

        validate = function_body(
            self.src,
            r"IOReturn\s+validateDetailedTiming\s*\([^)]*\)\s*override")
        self.assertIn("refreshPanelSizeFromEdid();", validate)
        self.assertIn("phx::panelsize::fillImageDimensions(*info, size);", validate)

        enable = function_body(self.src, r"IOReturn\s+enableController\s*\(\s*\)\s*override")
        self.assertIn("refreshPanelSizeFromEdid();", enable)

        attach = function_body(
            self.src, r"void\s+onDisplayAttached\s*\(\s*IODisplay\s*\*\s*display\s*\)")
        self.assertIn("refreshPanelSizeFromEdid(display);", attach)

        backlight = function_body(self.src, r"bool\s+setDisplay\s*\(\s*IODisplay\s*\*\s*display\s*\)\s*override")
        self.assertIn("fFB->onDisplayAttached(display);", backlight)

        start_match = re.search(r"bool\s+PhxAMDFB::start\s*\(\s*IOService\s*\*\s*provider\s*\)\s*\{(.*?)\n\}", self.src, re.S)
        self.assertIsNotNone(start_match)
        start = start_match.group(1)
        self.assertIn("refreshPanelSizeFromEdid();", start)
        self.assertLess(start.index("refreshPanelSizeFromEdid();"), start.index("measureRefresh();"))
        self.assertLess(start.index("refreshPanelSizeFromEdid();"), start.index("IOFramebuffer::start(provider)"))
        self.assertIn("maybeSchedulePanelSizeNotify();", start)
        self.assertIn("maybeScheduleDrrNotify();", start)
        self.assertIn("publishDrrState();", start)

        read_edid = function_body(self.src, r"bool\s+tryReadEdidSizeFromEntry\s*\([^)]*\)")
        self.assertIn("phx::panelsize::fromEdid", read_edid)
        self.assertIn("phx::panelsize::needsLateAttachNotify", self.src)
        self.assertIn("PhxFBPanelWidthMm", self.src)
        self.assertIn("PhxFBPanelHeightMm", self.src)
        # Deferred notification reuses the same connect/dims callback path as ten-bit.
        self.assertIn("deliverFramebufferNotification(kIOFBNotifyDisplayDimsChange);", self.src)
        self.assertIn("fVblWorkLoop->runAction(panelSizeNotifyThunk", self.src)
        self.assertIn("fVblWorkLoop->runAction(drrNotifyThunk", self.src)

    def test_mode_table_drr_gate_and_sysctl(self):
        self.assertIn("int gPhxDrr = 0;", self.src)
        self.assertIn('SYSCTL_PROC(_debug, OID_AUTO, phxfb_drr', self.src)
        self.assertIn("&sysctl__debug_phxfb_drr,", self.src)
        handler = function_body(self.src, r"static\s+int\s+phxfb_drr_sysctl\s+SYSCTL_HANDLER_ARGS")
        self.assertNotIn("EAGAIN", handler)
        self.assertIn("drrGateSet(", handler)
        gate = function_body(self.src, r"int\s+drrGateSet\s*\(\s*bool\s+enable\s*\)")
        self.assertIn("drrSecondaryActiveLocked()", gate)
        self.assertIn("drrSupported()", gate)
        self.assertIn("return EBUSY;", gate)
        self.assertNotIn("EAGAIN", gate)

        ensure = function_body(self.src, r"void\s+ensureModes\s*\(\s*\)")
        self.assertIn("phx::hidpi::build(fPanelInfo, fModeLimits, fHiRes, drrEnabled, fModes)", ensure)
        self.assertIn("refreshOptions[0].refreshMilliHz = phx::drr::kSecondaryRefreshMilliHz;", ensure)
        self.assertIn("fNativeRefreshMilliHz", ensure)
        self.assertIn("fNativeVTotal", ensure)

        self.assertIn("kSecondaryRefreshIdFlag", self.hidpi)
        self.assertIn("bool multiRefreshRequested", self.hidpi)
        self.assertIn("inline bool build(const PanelInfo &panel, const Limits &limits, bool hiResRequested, ModeSet &set)", self.hidpi)
        self.assertIn("phx::drr::kSecondaryRefreshMilliHz", self.hidpi)

    def test_drr_controller_wired_into_modeset(self):
        mode_set = function_body(self.src, r"IOReturn\s+setDisplayModeLocked\s*\([^)]*\)")
        self.assertIn("phx::drr::apply(drrOps(), e.vTotal, fHeight)", mode_set)
        self.assertIn("phx::drr::restoreSnapshot(drrOps(), drrResult.snapshot)", mode_set)
        self.assertIn("drrRollback();", mode_set)
        self.assertIn("phx::drr::vTotalForRefresh", mode_set)
        self.assertIn("recordDrrResult(drrResult);", mode_set)
        self.assertIn("publishDrrState();", mode_set)
        self.assertIn("fPanelTiming.vTotal = e.vTotal;", mode_set)
        self.assertIn("fFrameNs = e.refreshMilliHz ? (1000000000000ull / e.refreshMilliHz) : fFrameNs;", mode_set)
        self.assertIn("nanoseconds_to_absolutetime(fFrameNs, &gPhxFrameAbs);", mode_set)
        self.assertIn("scheduleVblResync();", mode_set)
        self.assertIn("publishDrrState();", mode_set)

        publish = function_body(self.src, r"void\s+publishCurrentMode\s*\(\s*\)")
        self.assertIn('setProperty("PhxFBRefreshMilliHz", fRefreshMilliHz, 32);', publish)
        self.assertIn('setProperty("PhxFBVTotal", fVTotal, 32);', publish)
        self.assertIn('setProperty("NVRMFlipWaitUs"', publish)

        timing = function_body(
            self.src, r"IOReturn\s+getTimingInfoForDisplayMode\s*\([^)]*\)\s*override")
        self.assertIn("e->vTotal ? e->vTotal : p.vTotal", timing)

        ops = function_body(self.src, r"phx::drr::Ops\s+drrOps\s*\(\s*\)")
        self.assertIn("drrReadThunk", ops)
        self.assertIn("zcLockOtg", self.src)
        self.assertIn("kRegOtgVUpdateKeepout", self.drr)
        self.assertIn("kRegOtgDoubleBuffer", self.drr)
        self.assertIn("kRegOtgMasterLock", self.drr)

    def test_build_identity_stays_36(self):
        tables = TABLES.read_text()
        match = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
        self.assertIsNotNone(match)
        self.assertEqual(match.group(1), "36")


if __name__ == "__main__":
    unittest.main(verbosity=2)
