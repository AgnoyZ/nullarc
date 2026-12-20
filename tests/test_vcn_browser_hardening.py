#!/usr/bin/env python3
"""Offline hardening tests for VCN browser/streaming decode (Item 163).

Covers:
  1. VCN-TAKEOVER-04: NMXVT_Register() registers all six clear FourCCs
     (avc1, avc3, hvc1, hev1, vp09, av01), PhxVcnVtProfileSupported() and
     phxvcnvtIsSupportedCodec() handle avc3/hev1, and the CM plug-in bundle
     Info.plist.in advertises the matching default sample entries.
  2. VCN-TAKEOVER-02: nvmtl_vk.c::nvmtl_phx_mark_open(),
     nvmtl_pm4_phxn_c.c::nvmtl_phxn_c_open() and
     phx_vcn_userclient_transport.cpp::openFirstService() try NMXAccel first
     and fail closed when NMXAccel exists but refuses the open (no direct
     PhxBringup IOAccelPhxNativeClient sandbox denial).
  3. Routing: phx_vt_routing.{h,cpp} models Avc3/Hev1 (in-band and out-of-band
     parameter sets), and test_phx_vt_routing.cpp verifies avc3/hev1 routing
     plus 4K HEVC Main10 / 4K AV1 GPUVM budget checks. The C++ routing test is
     compiled into a temporary directory and executed offline (zero GPU/VCN
     submissions).

Strictly offline: no system files are read or written, no IOKit/GPU calls are
made by this test.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
PHXVCNVT_M = REPO_ROOT / "src/nmplugin/phxvcnvt.m"
PHXVCNVT_H = REPO_ROOT / "src/nmplugin/phxvcnvt.h"
INFO_PLIST_IN = REPO_ROOT / "src/vcn_plugin_bundle/Info.plist.in"
PLUGIN_SHIM = REPO_ROOT / "src/vcn_plugin_bundle/phx_vcn_cm_plugin.c"
NVMTL_VK = REPO_ROOT / "src/nmplugin/nvmtl_vk.c"
NVMTL_PM4 = REPO_ROOT / "src/nmplugin/nvmtl_pm4_phxn_c.c"
VCN_TRANSPORT = REPO_ROOT / "src/vcn/phx_vcn_userclient_transport.cpp"
NVMTL_OBJECTS = REPO_ROOT / "src/nmplugin/NVMTLObjects.m"
VT_ROUTING_H = REPO_ROOT / "src/vcn/phx_vt_routing.h"
VT_ROUTING_CPP = REPO_ROOT / "src/vcn/phx_vt_routing.cpp"
VT_ROUTING_TEST = REPO_ROOT / "tests/test_phx_vt_routing.cpp"

EXPECTED_SIX_FOURCCS = ("avc1", "avc3", "hvc1", "hev1", "vp09", "av01")
FORBIDDEN_DRM_FOURCCS = ("drmi", "zavc", "cavc", "qavc", "qhvc", "chvc", "ohvc", "qvp9", "qav1")


def _read(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace")


def _balanced_braces(text: str, brace_pos: int) -> str:
    depth = 0
    for idx in range(brace_pos, len(text)):
        ch = text[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return text[brace_pos : idx + 1]
    return text[brace_pos:]


def _extract_function(text: str, pattern: str) -> str:
    match = re.search(pattern, text)
    if not match:
        return ""
    brace = text.find("{", match.start())
    if brace < 0:
        return ""
    return _balanced_braces(text, brace)


def _fourcc(code: str) -> int:
    b = code.encode("ascii")
    assert len(b) == 4
    return (b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]


class TestFourccRegistration(unittest.TestCase):
    def test_nmxvt_register_registers_all_six_clear_fourccs(self) -> None:
        src = _read(PHXVCNVT_M)
        body = _extract_function(src, r"int NMXVT_Register\(int rating\)\s*\{")
        self.assertTrue(body, "NMXVT_Register() not found")
        for code in EXPECTED_SIX_FOURCCS:
            fcc = f"0x{_fourcc(code):08x}u"
            self.assertRegex(
                body,
                rf"\breg\s*\(\s*{re.escape(fcc)}\b",
                f"NMXVT_Register() does not register {code} ({fcc})",
            )
        for impl_id in (
            "org.nullarc.phxvcnvt.avc",
            "org.nullarc.phxvcnvt.avc3",
            "org.nullarc.phxvcnvt.hevc",
            "org.nullarc.phxvcnvt.hev1",
            "org.nullarc.phxvcnvt.vp9",
            "org.nullarc.phxvcnvt.av1",
        ):
            self.assertIn(f'@"{impl_id}"', body)
        self.assertIn("VTIsHardwareAccelerated", body)
        self.assertIn("@YES", body)
        # Fail-closed: every registration result participates in ok and is returned in order.
        for rc_var in ("avcRc", "avc3Rc", "hevcRc", "hev1Rc", "vp9Rc", "av1Rc"):
            self.assertIn(rc_var, body)
        reserved = {"drmi", "zavc", "cavc", "qavc", "qhvc", "chvc", "ohvc", "qvp9", "qav1"}
        for prohibited in reserved:
            fcc = f"0x{_fourcc(prohibited):08x}u"
            self.assertNotIn(fcc, body, f"prohibited FourCC {prohibited} registered")

    def test_profile_and_factory_support_include_avc3_and_hev1(self) -> None:
        src = _read(PHXVCNVT_M)
        profile = _extract_function(src, r"int PhxVcnVtProfileSupported\([^)]*\)\s*\{")
        self.assertTrue(profile)
        self.assertIn("0x61766333u", profile)  # avc3
        self.assertIn("0x68657631u", profile)  # hev1
        supported = _extract_function(src, r"static int phxvcnvtIsSupportedCodec\([^)]*\)\s*\{")
        self.assertTrue(supported)
        for fcc in ("0x61766331u", "0x61766333u", "0x68766331u", "0x68657631u"):
            self.assertIn(fcc, supported)
        # Header advertises all six codecs.
        header = _read(PHXVCNVT_H)
        for code in EXPECTED_SIX_FOURCCS:
            self.assertIn(f"'{code}'", header)

    def test_plugin_bundle_plist_and_shim_cover_avc3_hev1(self) -> None:
        plist = _read(INFO_PLIST_IN)
        codec_types = re.findall(
            r"<key>VTCodecType</key>\s*<string>([^<]+)</string>", plist
        )
        self.assertTrue(codec_types)
        for code in ("avc1", "avc3", "hvc1", "hev1", "av01"):
            self.assertIn(code, codec_types)
        for code in FORBIDDEN_DRM_FOURCCS:
            self.assertNotIn(code, codec_types)
        self.assertIn("org.nullarc.phxvcnvt.plugin.avc3", plist)
        self.assertIn("org.nullarc.phxvcnvt.plugin.hev1", plist)

        shim = _read(PLUGIN_SHIM)
        allowed = _extract_function(shim, r"phx_vcn_plugin_codec_allowed\([^)]*\)\s*\{")
        self.assertTrue(allowed)
        self.assertIn("0x61766333u", allowed)
        self.assertIn("0x68657631u", allowed)


class TestSandboxSafeServiceOpen(unittest.TestCase):
    def test_nvmtl_vk_mark_open_is_nmxaccel_first_and_fails_closed(self) -> None:
        src = _read(NVMTL_VK)
        body = _extract_function(src, r"static void nvmtl_phx_mark_open\(void\)\s*\{")
        self.assertTrue(body, "nvmtl_phx_mark_open() not found")
        order = re.search(r"kServices\[\]\s*=\s*\{([^}]+)\}", body)
        self.assertIsNotNone(order)
        services = re.findall(r'"([^"]+)"', order.group(1))
        self.assertEqual(services, ["NMXAccel", "PhxBringup"])
        self.assertNotIn('IOServiceMatching("PhxBringup")', body)
        self.assertLess(body.find('"NMXAccel"'), body.find('"PhxBringup"'))
        # If NMXAccel exists but IOServiceOpen fails (e.g. kIOReturnNotPermitted in a sandbox),
        # return without attempting a direct PhxBringup open.
        self.assertIn("if (i == 0) return;", body)
        self.assertIn("IOServiceOpen(s, mach_task_self(), 0x4E34384Eu", body)
        self.assertGreater(body.find("if (i == 0) return;"), body.find("IOServiceOpen("))

    def test_nvmtl_pm4_phxn_open_is_nmxaccel_first_and_fails_closed(self) -> None:
        src = _read(NVMTL_PM4)
        body = _extract_function(src, r"int nvmtl_phxn_c_open\([^)]*\)\s*\{")
        self.assertTrue(body, "nvmtl_phxn_c_open() not found")
        order = re.search(r"kServices\[\]\s*=\s*\{([^}]+)\}", body)
        self.assertIsNotNone(order)
        services = re.findall(r'"([^"]+)"', order.group(1))
        self.assertEqual(services, ["NMXAccel", "PhxBringup"])
        self.assertNotIn('IOServiceMatching("PhxBringup")', body)
        self.assertLess(body.find('"NMXAccel"'), body.find('"PhxBringup"'))
        self.assertIn("kIOReturnNotPermitted", body)
        guard = re.search(r"if \(i == 0\)\s*\{(.*?)\}", body, re.DOTALL)
        self.assertIsNotNone(guard, "missing NMXAccel fail-closed guard")
        self.assertIn("goto fail;", guard.group(1))
        self.assertIn("IOServiceOpen(svc, mach_task_self(), PHXN_UC_TYPE", body)

    def test_vcn_transport_open_is_nmxaccel_first_and_fails_closed(self) -> None:
        src = _read(VCN_TRANSPORT)
        body = _extract_function(src, r"bool openFirstService\(UserClientOps &ops\)\s*\{")
        self.assertTrue(body, "openFirstService() not found")
        order = re.search(r"kCandidates\[\]\s*=\s*\{([^}]+)\}", body)
        self.assertIsNotNone(order)
        self.assertEqual(re.findall(r'"([^"]+)"', order.group(1)), ["NMXAccel", "PhxBringup"])
        self.assertIn("kIokitNotPermitted", body)
        guard = re.search(r"if \(i == 0 && kr == kIokitNotPermitted\)\s*(.*)", body)
        self.assertIsNotNone(guard)
        self.assertIn("return false;", guard.group(1))

    def test_no_direct_phxbringup_open_literal_outside_audited_sites(self) -> None:
        # Literal IOServiceMatching("PhxBringup") remains only in:
        #   - VCN transport read-only property lookups (never opened),
        #   - the legacy C++ probe header used only by tools/native_compute_probe.cpp, and
        #   - the audited direct PhxBringup kernel transport adapter
        #     (src/nmplugin/nvmtl_native_phx_transport.c, Item 194 / P9-4): its system IOKit
        #     table is gated behind an explicit opt-in (allow_system_iokit +
        #     nvmtl_phx_iokit_system_set_enabled) and is not reachable from browser/VCN paths.
        # Every other user-space IOServiceOpen path tries NMXAccel first.
        literal = 'IOServiceMatching("PhxBringup")'
        hits = set()
        for rel_dir in ("src/nmplugin", "src/vcn"):
            base = REPO_ROOT / rel_dir
            for path in sorted(base.rglob("*")):
                if not path.is_file() or path.suffix not in {".c", ".cpp", ".h", ".m", ".mm"}:
                    continue
                if literal in _read(path):
                    hits.add(str(path.relative_to(REPO_ROOT)))
        self.assertEqual(
            hits,
            {
                "src/nmplugin/nvmtl_native_phx_transport.c",
                "src/nmplugin/nvmtl_pm4_phxn_transport.h",
                "src/vcn/phx_vcn_userclient_transport.cpp",
            },
        )
        # NVMTLObjects.m is out of scope for edits; record that it has no direct PhxBringup open.
        if NVMTL_OBJECTS.is_file():
            objects_src = _read(NVMTL_OBJECTS)
            self.assertNotIn(literal, objects_src)
            self.assertNotIn('IOServiceMatching("NMXAccel")', objects_src)


class TestVtRoutingInBandAndGpuVmBudgets(unittest.TestCase):
    def test_routing_sources_model_avc3_hev1_and_inband_parameter_sets(self) -> None:
        header = _read(VT_ROUTING_H)
        self.assertIn("Avc3 = 0x61766333u", header)
        self.assertIn("Hev1 = 0x68657631u", header)
        self.assertIn("inBandParameterSets", header)
        cpp = _read(VT_ROUTING_CPP)
        for impl_id in (
            "org.nullarc.vt.vcn.avc3",
            "org.nullarc.vt.vcn.hev1",
            "org.nullarc.vt.vcn.hev1.main10",
        ):
            self.assertIn(impl_id, cpp)
        self.assertIn("Codec::Avc3", cpp)
        self.assertIn("Codec::Hev1", cpp)

        test_src = _read(VT_ROUTING_TEST)
        self.assertIn("Codec::Avc3", test_src)
        self.assertIn("Codec::Hev1", test_src)
        self.assertIn("gpuVmDpbSlotsForStream", test_src)
        self.assertIn("coherentDpbSlotsForStream", test_src)
        self.assertIn("PHXN_VCN_CODEC_AV1", test_src)
        self.assertIn("PHXN_VCN_CODEC_HVC1", test_src)
        self.assertIn("3840, 2160", test_src)

    def test_routing_cpp_test_compiles_and_passes_offline(self) -> None:
        compiler = shutil.which("clang++") or shutil.which("c++")
        if not compiler:
            self.skipTest("no C++ compiler available")
        with tempfile.TemporaryDirectory(prefix="nullarc-vcn-routing-test-") as tmp:
            binary = Path(tmp) / "test_phx_vt_routing"
            cmd = [
                compiler,
                "-std=c++17",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-O1",
                "-Isrc",
                "-Isrc/amd",
                "-Isrc/uapi",
                "-Isrc/winsys",
                str(VT_ROUTING_TEST),
                str(VT_ROUTING_CPP),
                "-o",
                str(binary),
            ]
            res = subprocess.run(cmd, cwd=REPO_ROOT, capture_output=True, text=True, check=False)
            self.assertEqual(
                res.returncode,
                0,
                f"routing test compile failed:\n{res.stdout}\n{res.stderr}",
            )
            env = dict(os.environ)
            for key in ("NVMTL_VCNVT", "NVMTL_VCN_VT", "NMXVT", "PHXVCNVT_REAL"):
                env.pop(key, None)
            run = subprocess.run(
                [str(binary)], cwd=REPO_ROOT, env=env, capture_output=True, text=True, check=False
            )
            self.assertEqual(
                run.returncode,
                0,
                f"routing test failed:\n{run.stdout}\n{run.stderr}",
            )
            self.assertIn("test_phx_vt_routing: all checks passed", run.stdout)


# ---- VCN-TAKEOVER-06 (Wave 7C / P12-2b / Item 208): additive pool-bytes exposure --------------
PHX_VCN_ABI = REPO_ROOT / "src/phxbringup/PhxVcnABI.h"
PHX_NATIVE_CLIENT = REPO_ROOT / "src/phxbringup/v2/PhxNativeClient.cpp"
PHX_V2_TABLES = REPO_ROOT / "src/phxbringup/v2/PhxV2Tables.h"
PHX_VCN_LAUNCHD = REPO_ROOT / "tools/launchd/phx-vcn.sh"


class TestVcnPoolSelectorExposure(unittest.TestCase):
    def test_abi_is_additive_and_struct_sizes_unchanged(self) -> None:
        abi = _read(PHX_VCN_ABI)
        native_abi = _read(REPO_ROOT / "src/phxbringup/PhxNativeABI.h")
        self.assertRegex(abi, r"#define\s+PHXN_VCN_POOLS_ABI\s+1u")
        self.assertIn("sizeof(struct phxn_info) == 192", native_abi)
        self.assertIn("sizeof(struct phxn_vcn_stats_out) == 48", abi)
        self.assertIn("reserved[1] == PHXN_VCN_POOLS_ABI", abi)
        # kKextBuild stays pinned at 36 (startup contracts refuse 37).
        self.assertIn("kKextBuild = 36", _read(PHX_V2_TABLES))

    def test_kernel_exposes_pool_budgets_over_selectors(self) -> None:
        src = _read(PHX_NATIVE_CLIENT)
        # QUERYINFO carries the coherent pool in reserved[0] behind the reserved[1] ABI word.
        self.assertIn("vcnCoherentPoolBytes()", src)
        self.assertIn("inf.reserved[0] =", src)
        self.assertIn("inf.reserved[1] = PHXN_VCN_POOLS_ABI", src)
        # VCN_STATS (handle 0) carries the dynamic GPUVM pool in the reserved tail.
        self.assertIn("out.reserved = owner_->vcnGpuVmPoolBytes();", src)

    def test_userland_transport_prefers_selector_and_falls_back_to_property(self) -> None:
        src = _read(VCN_TRANSPORT)
        self.assertIn("readSelectorPoolBudgets", src)
        self.assertIn("querySelectorPoolBudgets", src)
        self.assertIn("PHXN_SEL_VCN_STATS", src)
        self.assertIn("info.reserved[1] != PHXN_VCN_POOLS_ABI", src)
        # The standalone query helper only falls back to the property seam after the selector path.
        self.assertIn("if (querySelectorPoolBudgets(ops, &coherent, &gpuVm))", src)
        self.assertIn("return ops.queryCoherentPoolBytes();", src)
        self.assertIn("return ops.queryGpuVmPoolBytes();", src)
        # The transport open still uses NMXAccel first and never touches raw ioreg imports directly
        # beyond the two audited property readbacks in IOKitUserClientOps.
        self.assertEqual(src.count('IOServiceMatching("PhxBringup")'), 2)


class TestVcnGpuvmLaunchdOptIn(unittest.TestCase):
    def test_script_default_off_and_guard_present(self) -> None:
        src = _read(PHX_VCN_LAUNCHD)
        # Default OFF: empty default for PHX_VCN_GPUVMB, opt-in flag path, kill switch preserved.
        self.assertIn('GPUVMB_ENABLE="${PHX_VCN_GPUVMB:-}"', src)
        self.assertIn('GPUVMB_ON_SWITCH="${PHX_VCN_GPUVMB_ON_SWITCH:-/Users/Shared/gpu/phxvcn-gpuvm-on}"', src)
        self.assertIn("/Users/Shared/gpu/phxvcn-gpuvm-off", src)
        for token in (
            "gpuvm_decide",
            "gpuvm_fault_bad_list",
            "debug.phx_pm_errors",
            "debug.phx_hang_kills",
            "debug.phx_soft_resets",
            "debug.phx_uma_vram_faults",
            "debug.phxfb_zc_faults",
            "debug.phx_vcn_errors",
            "debug.phx_vcn_resets",
            "--self-test",
        ):
            self.assertIn(token, src)
        # Existing safety guards preserved.
        for token in (
            'if [ -e "$KILL_SWITCH" ]',
            'if [ -e "$VCN_MARK" ]',
            "v2_gate_present",
            "debug.phx_vcn_powerdown_mode",
        ):
            self.assertIn(token, src)

    def test_script_self_test_passes_offline(self) -> None:
        res = subprocess.run(
            ["/bin/bash", str(PHX_VCN_LAUNCHD), "--self-test"],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("--self-test: OK", res.stdout)


class TestVp9FourKFixtures(unittest.TestCase):
    def test_fixtures_and_generator_are_deterministic(self) -> None:
        import struct

        fixtures = REPO_ROOT / "tests/fixtures/vp9"
        gen = REPO_ROOT / "tools/vcn/gen_vp9_4k_fixtures.py"
        self.assertTrue(gen.is_file())
        self.assertTrue((fixtures / "README.md").is_file())
        for name in (
            "vp9_4k_8bit_3840x2160.ivf",
            "vp9_4k_10bit_3840x2160.ivf",
            "vp9_keyframes_4k.inc",
        ):
            self.assertTrue((fixtures / name).is_file(), f"missing fixture {name}")

        for name in ("vp9_4k_8bit_3840x2160.ivf", "vp9_4k_10bit_3840x2160.ivf"):
            raw = (fixtures / name).read_bytes()
            self.assertEqual(raw[:4], b"DKIF")
            self.assertEqual(raw[8:12], b"VP90")
            width, height = struct.unpack_from("<HH", raw, 12)
            self.assertEqual((width, height), (3840, 2160))
            frames, = struct.unpack_from("<I", raw, 24)
            self.assertEqual(frames, 1)
            frame_size, = struct.unpack_from("<I", raw, 32)
            self.assertEqual(len(raw), 32 + 12 + frame_size)
            # Sync code appears at frame byte offset 1..3 (after the 8-bit marker/profile/key
            # flags); frame data starts at 32 (IVF header) + 12 (frame header).
            self.assertEqual(raw[45:48], bytes([0x49, 0x83, 0x42]))

        with tempfile.TemporaryDirectory(prefix="nullarc-vp9-fixtures-") as tmp:
            res = subprocess.run(
                ["python3", "-B", str(gen), "--out-dir", tmp],
                cwd=REPO_ROOT,
                capture_output=True,
                text=True,
                timeout=60,
            )
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            for name in (
                "vp9_4k_8bit_3840x2160.ivf",
                "vp9_4k_10bit_3840x2160.ivf",
                "vp9_keyframes_4k.inc",
            ):
                self.assertEqual(
                    (Path(tmp) / name).read_bytes(),
                    (fixtures / name).read_bytes(),
                    f"fixture drift for {name}; regenerate with tools/vcn/gen_vp9_4k_fixtures.py",
                )


# Run the full offline phx-vcn.sh opt-in guard suite when this file is executed directly
# (tools/nullarc_offline_ci.py runs this file as part of vcn-browser-and-bundle).
import sys as _sys  # noqa: E402

_sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_phx_vcn_launchd_gpuvm import PhxVcnLaunchdGpuvmTest  # noqa: E402,F401



if __name__ == "__main__":
    unittest.main()
