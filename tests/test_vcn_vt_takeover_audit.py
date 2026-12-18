#!/usr/bin/env python3
"""Offline unit tests for tools/vcn_vt_takeover_audit.py (Item 130).

Zero live system mutations, zero GPU/VCN submissions, zero network/IOKit calls.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))

import vcn_vt_takeover_audit as audit  # noqa: E402


SAMPLE_SYSTEM_SB = """
;; simplified system.sb excerpt
(define (system-graphics)
  (allow iokit-open-service
         (iokit-registry-entry-class "IOAccelerator" "IOSurfaceRoot"))
  (allow iokit-open-user-client
         (iokit-connection "IOAccelerator")
         (iokit-user-client-class "IOAccelerationUserClient"
                                  "IOSurfaceRootUserClient"))
  (allow file-read* file-test-existence
         (subpath "/Library/GPUBundles")))
"""

SAMPLE_VT_DECODER_SB = """
(version 1)
(deny default)
(import "system.sb")
(allow file-read*
       (subpath "/Library/Video/Plug-Ins"))
(system-graphics)
(allow iokit-open
       (iokit-user-client-class "AppleAVDUserClient")
       (iokit-user-client-class "AppleProResUserClient"))
"""

SAMPLE_WEBKIT_GPU_SB = """
(version 1)
(deny default)
(allow iokit-open-service
    (iokit-connection "IOAccelerator"))
(if (equal? (param "ENABLE_SANDBOX_MESSAGE_FILTER") "YES")
    (allow iokit-open-user-client
        (iokit-connection "IOAccelerator")
        (apply-message-filter
            (allow (with report) (with telemetry)
                iokit-async-external-method
                iokit-external-method
                iokit-external-trap)
            (when (not (equal? (param "CPU") "arm64"))
                (allow iokit-external-method
                    (iokit-method-number 1 4 9 11 12 20 24)))
            (allow iokit-external-method
                (iokit-method-number 0 2 5 6 7 8 15 16 17))
            (with-filter (iokit-registry-entry-class "AGXDeviceUserClient")
                (allow iokit-external-method
                    (iokit-method-number 21 22 23)))))
    (allow iokit-open-user-client
        (iokit-connection "IOAccelerator")))
(deny iokit-get-properties)
(allow iokit-get-properties
    (iokit-property "MetalPluginName")
    (iokit-property-prefix "IOGVA"))
"""


class TestNvrmConfAndGate(unittest.TestCase):
    def test_parse_nvrm_conf_filters_and_strips(self) -> None:
        raw = """
        # comment
        NVMTL_COMPUTE_WAVE_SIZE = 32
        NVMTL_VCN_VT=1
        NVMTL_VCNVT=1
        IGNORED_KEY=123
        NVRM_FOO = bar
        """
        parsed = audit.parse_nvrm_conf(raw)
        self.assertEqual(parsed["NVMTL_COMPUTE_WAVE_SIZE"], "32")
        self.assertEqual(parsed["NVMTL_VCNVT"], "1")
        self.assertEqual(parsed["NVRM_FOO"], "bar")
        self.assertNotIn("IGNORED_KEY", parsed)

    def test_gate_precedence_canonical_zero_overrides_legacy(self) -> None:
        conf = {"NVMTL_VCN_VT": "1", "NVMTL_VCNVT": "0", "NVMTL_COMPUTE_WAVE_SIZE": "32"}
        gate = audit.evaluate_vcnvt_gate(conf, env={})
        self.assertFalse(gate["enabled"])
        self.assertEqual(gate["deciding_key"], "NVMTL_VCNVT")
        self.assertEqual(gate["deciding_value"], "0")
        self.assertTrue(gate["wave32_interlock"])

    def test_gate_env_overrides_conf(self) -> None:
        conf = {"NVMTL_VCNVT": "0"}
        gate = audit.evaluate_vcnvt_gate(conf, env={"NVMTL_VCNVT": "1"})
        self.assertTrue(gate["enabled"])
        self.assertEqual(gate["deciding_key"], "NVMTL_VCNVT")

    def test_gate_default_off_when_unset(self) -> None:
        gate = audit.evaluate_vcnvt_gate({}, env={})
        self.assertFalse(gate["enabled"])
        self.assertIsNone(gate["deciding_key"])


class TestSandboxProfileParser(unittest.TestCase):
    def test_vt_decoder_denies_phx_native_allows_ioaccelerator(self) -> None:
        sys_p = audit.parse_sandbox_profile(SAMPLE_SYSTEM_SB, name="system")
        vt_p = audit.parse_sandbox_profile(SAMPLE_VT_DECODER_SB, name="vt_decoder")
        self.assertTrue(vt_p["uses_system_graphics"])
        self.assertTrue(vt_p["allows_gpu_bundles_read"])
        self.assertTrue(vt_p["allows_video_plugins_read"])
        self.assertIn("AppleAVDUserClient", vt_p["allowed_user_client_classes"])

        ev = audit.evaluate_sandbox_iokit_access(vt_p, system_profile=sys_p)
        self.assertFalse(ev["ioaccel_phx_native_client_direct_allowed"])
        self.assertTrue(ev["ioaccelerator_connection_allowed"])
        self.assertTrue(ev["nmxaccel_n48n_proxy_allowed"])
        self.assertFalse(ev["has_ioaccel_message_filter"])
        self.assertEqual(ev["vcn_selectors_not_in_allowlist_after_remap"], [])

    def test_webkit_gpu_message_filter_and_ioreg_property_deny(self) -> None:
        wk_p = audit.parse_sandbox_profile(SAMPLE_WEBKIT_GPU_SB, name="webkit_gpu")
        self.assertTrue(wk_p["denies_iokit_get_properties_default"])
        self.assertFalse(wk_p["allows_phx_vcn_iokit_properties"])
        self.assertTrue(wk_p["ioaccel_message_filter_telemetry_allow"])
        # Selector 21 is AGX-only and must not pollute generic IOAccelerator allowlist
        self.assertNotIn(21, wk_p["ioaccel_message_filter_selectors_x86"])
        self.assertIn(15, wk_p["ioaccel_message_filter_selectors_x86"])

        ev = audit.evaluate_sandbox_iokit_access(wk_p)
        self.assertFalse(ev["ioaccel_phx_native_client_direct_allowed"])
        self.assertTrue(ev["nmxaccel_n48n_proxy_allowed"])
        self.assertTrue(ev["has_ioaccel_message_filter"])
        self.assertFalse(ev["phx_vcn_ioreg_properties_readable"])
        # Selector 3 is remapped to 15, so 3 must NOT appear in unlisted_after_remap
        self.assertNotIn(3, ev["vcn_selectors_not_in_allowlist_after_remap"])
        # VCN selectors 120..127, 130..131 are not in Apple's static IOAccelerator list
        self.assertIn(120, ev["vcn_selectors_not_in_allowlist_after_remap"])
        self.assertIn(122, ev["vcn_selectors_not_in_allowlist_after_remap"])
        self.assertIn(130, ev["vcn_selectors_not_in_allowlist_after_remap"])


class TestSysctlAndIORegParsers(unittest.TestCase):
    def test_parse_sysctl_output(self) -> None:
        raw = (
            "debug.phx_vcn_vt: 1\n"
            "debug.phx_vcn_arena_source: 1\n"
            "debug.phx_vcn_gpuvm: 0\n"
            "debug.phx_vcn_errors: 0\n"
        )
        parsed = audit.parse_sysctl_output(raw)
        self.assertEqual(parsed["debug.phx_vcn_vt"], 1)
        self.assertEqual(parsed["debug.phx_vcn_gpuvm"], 0)
        self.assertEqual(parsed["debug.phx_vcn_errors"], 0)

    def test_parse_ioreg_properties(self) -> None:
        raw = '''
          | "phx-build" = 36
          | "phx-vcn-arena-backing" = "uma-wb-chunk"
          | "phx-vcn-arena-pool-bytes" = 134217728
          | "phx-vcn-gpuvm" = No
          | "phx-vcn-gpuvm-pool-bytes" = 2998034432
          | "phx-vcn-fw-loaded" = Yes
          | "IOClass" = "NMXAccel"
          | "MetalPluginName" = "../../../Library/GPUBundles/NVMTLDriver"
        '''
        props = audit.parse_ioreg_properties(raw)
        self.assertEqual(props["phx-build"], 36)
        self.assertEqual(props["phx-vcn-arena-backing"], "uma-wb-chunk")
        self.assertEqual(props["phx-vcn-arena-pool-bytes"], 134217728)
        self.assertFalse(props["phx-vcn-gpuvm"])
        self.assertTrue(props["phx-vcn-fw-loaded"])
        self.assertEqual(props["IOClass"], "NMXAccel")


class TestSourceTreeAndReportPipeline(unittest.TestCase):
    def test_sanitize_text_scrubs_users_paths(self) -> None:
        s = audit.sanitize_text("path=/Users/alice/Documents/test.mp4 and /Users/bob")
        self.assertNotIn("alice", s)
        self.assertNotIn("bob", s)
        self.assertIn("/Users/<redacted>/Documents/test.mp4", s)

    def test_audit_real_repo_source_tree_reflects_landed_fixes(self) -> None:
        sa = audit.audit_source_tree(REPO_ROOT)
        self.assertTrue(sa["repo_root_present"])
        checks = sa["checks"]
        self.assertEqual(checks["vcn_transport_open_order"], ["NMXAccel", "PhxBringup"])
        self.assertTrue(checks["phxaccel_has_ioaccel_nmx_native_proxy"])
        self.assertTrue(checks["nvmtl_device_has_vt_xpc_ctor_for_nvidia"])
        self.assertTrue(checks["nvmtl_device_has_vt_xpc_ctor_for_amd"])
        self.assertFalse(checks["nvmtl_vk_mark_opens_phxbringup_directly"])
        self.assertTrue(checks["nvmtl_pm4_phxn_opens_nmxaccel_first"])
        self.assertEqual(
            checks["phxvcnvt_registered_fourccs"],
            ["avc1", "avc3", "hvc1", "hev1", "vp09", "av01"],
        )
        self.assertEqual(checks["phxvcnvt_missing_inband_fourcc_registrations"], [])
        finding_ids = {f["id"] for f in sa["findings"]}
        self.assertNotIn("VCN-TAKEOVER-01", finding_ids)
        self.assertNotIn("VCN-TAKEOVER-02B", finding_ids)
        self.assertNotIn("VCN-TAKEOVER-02C", finding_ids)
        self.assertNotIn("VCN-TAKEOVER-04", finding_ids)

    def test_audit_synthetic_unpatched_repo_flags_all_takeover_gaps(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "src/nmplugin").mkdir(parents=True)
            (root / "src/vcn").mkdir(parents=True)
            (root / "src/nmplugin/NVMTLDevice.m").write_text(
                '__attribute__((constructor)) static void nvmtl_nvdec_in_decode_service(void) {\n'
                '  if (v == 0x10de) {}\n'
                '  nvlog("no NVIDIA GPU");\n'
                '}\n',
                encoding="utf-8",
            )
            (root / "src/nmplugin/phxvcnvt.m").write_text(
                'reg(0x61766331u, a, f); reg(0x68766331u, b, f);\n',
                encoding="utf-8",
            )
            (root / "src/vcn/phx_vcn_userclient_transport.cpp").write_text(
                'static const char *const kCandidates[] = {"PhxBringup", "NMXAccel"};\n',
                encoding="utf-8",
            )
            (root / "src/nmplugin/nvmtl_vk.c").write_text(
                'static void nvmtl_phx_mark_open(void) {\n'
                '  IOServiceMatching("PhxBringup");\n'
                '}\n',
                encoding="utf-8",
            )
            (root / "src/nmplugin/nvmtl_pm4_phxn_c.c").write_text(
                'int nvmtl_phxn_c_open(nvmtl_phxn_c **out, char *err, size_t err_len) {\n'
                '  IOServiceMatching("PhxBringup");\n'
                '}\n',
                encoding="utf-8",
            )
            sa = audit.audit_source_tree(root)
            finding_ids = {f["id"] for f in sa["findings"]}
            self.assertIn("VCN-TAKEOVER-01", finding_ids)
            self.assertIn("VCN-TAKEOVER-02A", finding_ids)
            self.assertIn("VCN-TAKEOVER-02B", finding_ids)
            self.assertIn("VCN-TAKEOVER-02C", finding_ids)
            self.assertIn("VCN-TAKEOVER-04", finding_ids)

    def test_collect_audit_report_offline_synthetic_fs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            nvmtl = root / "nvmtl"
            bundle = root / "bundle"
            sb_dir = root / "sb"
            nvmtl.mkdir()
            bundle.mkdir()
            sb_dir.mkdir()

            payload = b"synthetic-phxvcnvt-dylib"
            (nvmtl / "libphxvcnvt.dylib").write_bytes(payload)
            (bundle / "libnmxvt.dylib").write_bytes(payload)
            (bundle / "libnvencvt.dylib").write_bytes(payload)
            conf = nvmtl / "nvrm610.conf"
            conf.write_text("NVMTL_COMPUTE_WAVE_SIZE=32\nNVMTL_VCNVT=1\n", encoding="utf-8")

            sys_sb = sb_dir / "system.sb"
            vt_sb = sb_dir / "vt.sb"
            wk_sb = sb_dir / "wk.sb"
            sys_sb.write_text(SAMPLE_SYSTEM_SB, encoding="utf-8")
            vt_sb.write_text(SAMPLE_VT_DECODER_SB, encoding="utf-8")
            wk_sb.write_text(SAMPLE_WEBKIT_GPU_SB, encoding="utf-8")

            report = audit.collect_audit_report(
                repo_root=REPO_ROOT,
                nvmtl_dir=nvmtl,
                bundle_macos_dir=bundle,
                nvrm_conf_path=conf,
                sandbox_paths={"system": sys_sb, "vt_decoder": vt_sb, "webkit_gpu": wk_sb},
                offline=True,
                query_vt=False,
            )
            self.assertEqual(report["gpu_submissions"], 0)
            self.assertEqual(report["live_mutations"], 0)
            self.assertTrue(report["installed_plugins"]["all_present"])
            self.assertTrue(report["installed_plugins"]["hashes_match"])
            self.assertTrue(report["nvrm610_conf"]["gate"]["enabled"])
            self.assertTrue(report["kernel_state"]["skipped"])
            self.assertTrue(report["vt_capability_query"]["skipped"])

            text = audit.format_text_report(report)
            self.assertIn("NullArc VCN 4.0.2 VideoToolbox", text)
            self.assertIn("nvmtl_device_has_vt_xpc_ctor_for_amd: True", text)

    def test_cli_offline_json_executes_cleanly(self) -> None:
        cp = subprocess.run(
            [
                sys.executable,
                str(REPO_ROOT / "tools/vcn_vt_takeover_audit.py"),
                "--offline",
                "--json",
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(cp.returncode, 0, msg=cp.stderr)
        data = json.loads(cp.stdout)
        self.assertEqual(data["mode"], "offline")
        self.assertEqual(data["gpu_submissions"], 0)
        self.assertEqual(data["live_mutations"], 0)
        self.assertIn("source_audit", data)


if __name__ == "__main__":
    unittest.main()
