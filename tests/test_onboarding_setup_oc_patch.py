#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline tests for NullArc onboarding: preflight, oc-patch, setup, TUI menu,
scripts/install.sh bootstrap, self-contained release bundle round-trip, and docs links.

100% offline and isolated in temporary directories: zero live system mutations,
zero GPU/IOKit/NVRAM/EFI writes. Uses mock runners for system probes and a
synthetic release archive built by tools/build_release_bundle.py.
"""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import pathlib
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
TOOLS_DIR = REPO_ROOT / "tools"
TESTS_DIR = REPO_ROOT / "tests"
for _p in (str(TOOLS_DIR), str(TESTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import build_release_bundle as brb  # noqa: E402
import nullarc_offline_host_fixture as offline_host_fixture  # noqa: E402

# Item 457 hostfix: explicit fixed host fixture + counting stubs + subprocess guard.
HOST_FIXTURE_ENV = offline_host_fixture.install_test_environment()
import test_nullarc_ctl as base_test  # noqa: E402
from nullarc_ctl import common  # noqa: E402
from nullarc_ctl import inspect_ops  # noqa: E402
from nullarc_ctl import lifecycle_ops  # noqa: E402
from nullarc_ctl import nullarc_ctl as cli  # noqa: E402
from nullarc_ctl import onboarding_ops  # noqa: E402
from nullarc_ctl import tui_ops  # noqa: E402

BOOT_ARGS_CLEAN = "alcid=11 phx780m=1 phx_uma_vram=2 -btleadv"
BOOT_ARGS_DIRTY = (
    "-v keepsyms=1 alcid=11 amfi=0x80 amfi_get_out_of_my_way=0x1 "
    "-amfipassbeta phxdebug=1 -btleadv"
)
FIXTURE_HARNESS = TESTS_DIR / "nullarc_offline_setup_harness.py"
DEVICE_FIXTURE_SCHEMA = "nullarc.offline-device-fixture/v1"


# --------------------------------------------------------------------------- #
# Fixtures: release bundle (built once), fake root, EFI config, mock runner
# --------------------------------------------------------------------------- #

def _extract_tar(archive: pathlib.Path, dest: pathlib.Path) -> None:
    with tarfile.open(archive, "r:gz") as tf:
        if hasattr(tarfile, "data_filter"):
            tf.extractall(dest, filter="data")
        else:
            tf.extractall(dest)


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _sha256_file(path: pathlib.Path) -> str:
    return _sha256_bytes(path.read_bytes())


def build_efi(
    base: pathlib.Path,
    *,
    with_lilu: bool = True,
    boot_args: str = BOOT_ARGS_DIRTY,
    csr: bytes = bytes.fromhex("00000000"),
    secure_boot: str = "Default",
    with_amfipass: bool = True,
) -> pathlib.Path:
    efi = base / "EFI_MOUNT"
    oc = efi / "EFI" / "OC"
    kexts = oc / "Kexts"
    kexts.mkdir(parents=True, exist_ok=True)

    # Pre-existing old PhxBringup.kext to verify backup + replacement behavior.
    old_pb = kexts / "PhxBringup.kext" / "Contents"
    (old_pb / "MacOS").mkdir(parents=True, exist_ok=True)
    (old_pb / "Info.plist").write_bytes(plistlib.dumps({
        "CFBundleIdentifier": "org.drip.PhxBringup",
        "CFBundleExecutable": "PhxBringup",
    }))
    (old_pb / "MacOS" / "PhxBringup").write_bytes(b"OLD-PHXBRINGUP-MARKER")

    def entry(name: str, *, enabled: bool = True, min_kernel: str = "") -> dict:
        stem = name[:-5] if name.endswith(".kext") else name
        return {
            "Arch": "Any",
            "BundlePath": name,
            "Comment": "user-config",
            "Enabled": enabled,
            "ExecutablePath": f"Contents/MacOS/{stem}",
            "MaxKernel": "",
            "MinKernel": min_kernel,
            "PlistPath": "Contents/Info.plist",
        }

    add: list[dict] = []
    if with_lilu:
        add.append(entry("Lilu.kext"))
    add.append(entry("VirtualSMC.kext"))
    if with_amfipass:
        add.append(entry("AMFIPass.kext"))
    add.append(entry("SomeUser.kext"))

    config = {
        "ACPI": {"Add": [{"Comment": "SSDT-EC", "Enabled": True, "Path": "SSDT-EC.aml"}]},
        "Booter": {"Quirks": {"AvoidRuntimeDefrag": True}},
        "DeviceProperties": {
            "Add": {"PciRoot(0x0)/Pci(0x1,0x0)": {"AAPL,ig-platform-id": b"\x00\x00\x00\x00"}},
            "Delete": {},
        },
        "Kernel": {
            "Add": add,
            "Block": [],
            "Emulate": {"Cpuid1Data": b"\x00" * 16},
            "Force": [],
            "Patch": [],
            "Quirks": {"AppleXcpmCfgLock": True},
            "Scheme": {"Custom": {"Kernel": []}},
        },
        "Misc": {
            "Boot": {"HideAuxiliary": False},
            "Debug": {"Target": 3},
            "Security": {"AllowNvramReset": False, "SecureBootModel": secure_boot},
            "Tools": [],
        },
        "NVRAM": {
            "Add": {
                onboarding_ops.NV_GUID: {
                    "boot-args": boot_args,
                    "csr-active-config": csr,
                }
            },
            "Delete": {onboarding_ops.NV_GUID: []},
        },
        "PlatformInfo": {
            "Generic": {
                "SystemProductName": "MacBookPro16,3",
                "SystemSerialNumber": "EXAMPLE000000001",
            },
            "UpdateDataHub": True,
        },
        "UEFI": {"Drivers": ["OpenRuntime.efi"], "Quirks": {"ResizeAppleGpuBars": -1}},
    }
    (oc / "config.plist").write_bytes(plistlib.dumps(config, fmt=plistlib.FMT_XML))
    return efi


def _iopci_output(gpu_id: str) -> str:
    vendor_hex, device_hex = gpu_id.split(":")
    v = int(vendor_hex, 16).to_bytes(4, "little").hex()
    d = int(device_hex, 16).to_bytes(4, "little").hex()
    return (
        "+-o AMDGPU@0 <class IOPCIDevice>\n"
        "    {\n"
        f'      "vendor-id" = <{v}>\n'
        f'      "device-id" = <{d}>\n'
        "    }\n"
    )


def write_device_fixture(path: pathlib.Path, gpu_id: str = "1002:1900") -> pathlib.Path:
    path.write_text(
        json.dumps(
            {
                "schema": DEVICE_FIXTURE_SCHEMA,
                "ioreg_iopci": _iopci_output(gpu_id),
            },
            indent=2,
            sort_keys=True,
        )
        + "\n",
        encoding="utf-8",
    )
    return path


def _run_fixture_harness(
    release_root: pathlib.Path,
    cli_args: list[str],
    *,
    fixture: pathlib.Path | None,
    record: pathlib.Path,
    env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    cmd = [
        sys.executable,
        "-B",
        str(FIXTURE_HARNESS),
        "--release-root",
        str(release_root),
        "--record",
        str(record),
    ]
    if fixture is not None:
        cmd += ["--fixture", str(fixture)]
    cmd += ["--"] + list(cli_args)
    base = dict(os.environ if env is None else env)
    base.pop("PYTHONPATH", None)
    base["PYTHONDONTWRITEBYTECODE"] = "1"
    base["NO_COLOR"] = "1"
    return subprocess.run(
        cmd,
        cwd=str(release_root),
        env=base,
        capture_output=True,
        text=True,
        timeout=180,
    )


def make_runner(
    root: pathlib.Path,
    *,
    boot_args: str = BOOT_ARGS_CLEAN,
    csr_active: str = "csr-active-config\t03080000",
    gpu_id: str = "1002:1900",
    ocvalidate_rc: int = 0,
    plutil_fail: bool = False,
    codesign_fail_substr: str | None = None,
    faults: dict[str, int] | None = None,
    recorded_cmds: list[list[str]] | None = None,
) -> common.CommandRunner:
    base = base_test.make_mock_runner(
        root,
        boot_args=boot_args,
        fault_overrides=faults,
        codesign_fail_substr=codesign_fail_substr,
    )
    base_exec = base._exec_fn

    def exec_fn(argv, timeout):
        cmd = list(argv)
        prog = os.path.basename(cmd[0])
        if recorded_cmds is not None:
            recorded_cmds.append(cmd)
        if prog == "csrutil":
            return common.CmdResult(0, "System Integrity Protection status: enabled.", "")
        if prog == "nvram" and "csr-active-config" in cmd:
            return common.CmdResult(0, csr_active, "")
        if prog == "ioreg" and "IOPCIDevice" in cmd:
            return common.CmdResult(0, _iopci_output(gpu_id), "")
        if prog == "plutil" and plutil_fail:
            return common.CmdResult(1, "", "plutil: simulated lint failure")
        if "ocvalidate" in prog:
            return common.CmdResult(
                ocvalidate_rc,
                "",
                "" if ocvalidate_rc == 0 else "ocvalidate: simulated validation failure",
            )
        return base_exec(argv, timeout)

    return common.CommandRunner(root=str(root), exec_fn=exec_fn)


def healthy_probes(boot_args: str = BOOT_ARGS_CLEAN) -> dict:
    return {
        "os_info": {
            "product_version": "26.7.2",
            "build_version": "25G332",
            "kernel_release": "25.6.0",
            "kernel_version": "Darwin Kernel Version 25.6.0",
            "arch": "x86_64",
        },
        "gpu_pci_ids": ["1002:1900"],
        "boot_args": boot_args,
        "boot_args_source": "explicit",
        "sip_status": "System Integrity Protection status: enabled.",
        "csr_active_config_int": 0x803,
        "disk_free_bytes": 10 * 1024**3,
        "phxgpu_present": True,
        "phxgpu_partial": True,
        "auxkc_bundle_ids": list(common.REQUIRED_AUXKC_KEXTS),
    }


def snapshot_tree(root: pathlib.Path) -> dict[str, str]:
    """Map every regular file under root to its sha256 (symlinks by target)."""
    out: dict[str, str] = {}
    for dirpath, dirnames, filenames in os.walk(root, followlinks=False):
        dirnames.sort()
        for name in sorted(filenames):
            full = pathlib.Path(dirpath) / name
            rel = full.relative_to(root).as_posix()
            if full.is_symlink():
                out[rel] = "symlink:" + os.readlink(full)
            else:
                out[rel] = _sha256_file(full)
    return out


class OnboardingReleaseCase(unittest.TestCase):
    """Shared class-level extracted release archive (built once, read-only)."""

    @classmethod
    def setUpClass(cls) -> None:
        cls._class_tmp = tempfile.TemporaryDirectory(prefix="test-onboarding-release-")
        cls.class_root = pathlib.Path(cls._class_tmp.name)
        stage = cls.class_root / "stage"
        brb.build_synthetic_v080_stage(stage, ssdt_length=brb.EXPECTED_V0130_SSDT_LENGTH)
        out = cls.class_root / "out"
        res = brb.build_release_bundle(
            version="v0.13.0",
            stage_dir=stage,
            out_dir=out,
            codesign_verifier=brb.synthetic_codesign_verifier(),
            git_commit="test00000000",
        )
        cls.archive_path = pathlib.Path(res.archive_path)
        extract_dir = cls.class_root / "extracted"
        extract_dir.mkdir()
        _extract_tar(cls.archive_path, extract_dir)
        cls.release_dir = extract_dir / "nullarc-v0.13.0-macos26-x86_64"
        cls.manifest_info = res

    @classmethod
    def tearDownClass(cls) -> None:
        cls._class_tmp.cleanup()

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="test-onboarding-")
        self.tmp = pathlib.Path(self._tmp.name)
        self.root = self.tmp / "fakeroot"
        self.root.mkdir()
        self.fixture = base_test.build_fake_root(self.root)

    def tearDown(self) -> None:
        self._tmp.cleanup()


# --------------------------------------------------------------------------- #
# preflight
# --------------------------------------------------------------------------- #

class TestPreflight(OnboardingReleaseCase):
    def test_preflight_pass_matrix_and_json(self) -> None:
        runner = make_runner(self.root)
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = cli.main(
                [
                    "preflight",
                    "--root",
                    str(self.root),
                    "--release-dir",
                    str(self.release_dir),
                    "--json",
                ],
                runner=runner,
            )
        self.assertEqual(rc, 0, buf.getvalue())
        rep = json.loads(buf.getvalue())
        self.assertTrue(rep["ready"])
        self.assertEqual(rep["blocking_failures"], [])
        by_name = {c["name"]: c for c in rep["checks"]}
        for name in (
            "macos_version",
            "architecture",
            "gpu",
            "sip",
            "amfi_boot_args",
            "disk_space",
            "phxgpu_state",
            "auxkc_state",
            "boot_args_seal",
            "release",
        ):
            self.assertEqual(by_name[name]["status"], "PASS", f"{name}: {by_name[name]}")
        self.assertEqual(by_name["efi_config"]["status"], "WARN")
        self.assertIn("--efi", by_name["efi_config"]["details"]["remediation"])
        self.assertTrue(any(r["check"] == "efi_config" for r in rep["remediations"]))

    def test_preflight_warn_fail_matrix_and_remediations(self) -> None:
        bad_dir = self.tmp / "bad_release"
        bad_dir.mkdir()
        efi_missing = self.tmp / "no_efi_mount"
        efi_missing.mkdir()
        probes = {
            "os_info": {
                "product_version": "15.0",
                "build_version": "24A1",
                "kernel_release": "24.0.0",
                "kernel_version": "Darwin",
                "arch": "arm64",
            },
            "gpu_pci_ids": ["1002:1234"],
            "boot_args": "amfi=0x80 amfi_get_out_of_my_way=0x1 -amfipassbeta phxdebug=1",
            "boot_args_source": "explicit",
            "sip_status": "System Integrity Protection status: disabled.",
            "csr_active_config_int": 0x7F08,
            "disk_free_bytes": 500 * 1024**2,
            "phxgpu_present": False,
            "phxgpu_partial": False,
            "auxkc_bundle_ids": ["com.apple.driver.AppleMobileDevice"],
        }
        runner = make_runner(self.root)
        rep = onboarding_ops.run_preflight(
            runner,
            release_dir=str(bad_dir),
            efi_root=str(efi_missing),
            probes=probes,
        )
        by_name = {c["name"]: c for c in rep["checks"]}
        self.assertFalse(rep["ready"])
        self.assertEqual(by_name["macos_version"]["status"], "FAIL")
        self.assertTrue(by_name["macos_version"]["details"]["blocking"])
        self.assertEqual(by_name["architecture"]["status"], "FAIL")
        self.assertEqual(by_name["gpu"]["status"], "FAIL")
        self.assertEqual(by_name["sip"]["status"], "WARN")
        self.assertEqual(by_name["amfi_boot_args"]["status"], "WARN")
        self.assertIn("amfi=0x80", by_name["amfi_boot_args"]["summary"])
        self.assertIn("phxdebug=1", by_name["amfi_boot_args"]["summary"])
        self.assertEqual(by_name["disk_space"]["status"], "FAIL")
        self.assertEqual(by_name["phxgpu_state"]["status"], "WARN")
        self.assertEqual(by_name["auxkc_state"]["status"], "WARN")
        self.assertEqual(by_name["efi_config"]["status"], "FAIL")
        self.assertEqual(by_name["release"]["status"], "FAIL")
        self.assertEqual(
            set(rep["blocking_failures"]),
            {"macos_version", "architecture", "gpu", "disk_space", "efi_config", "release"},
        )
        remediation_checks = {r["check"] for r in rep["remediations"]}
        self.assertTrue(
            {"macos_version", "architecture", "gpu", "sip", "amfi_boot_args",
             "disk_space", "phxgpu_state", "auxkc_state", "efi_config", "release"}
            <= remediation_checks
        )
        for r in rep["remediations"]:
            self.assertTrue(r["command"].strip())
        # Human-readable checklist includes [FAIL]/[WARN] and fix lines.
        text = onboarding_ops.format_preflight_text(rep)
        self.assertIn("[FAIL]", text)
        self.assertIn("[WARN]", text)
        self.assertIn("fix:", text)
        self.assertIn("Blocking failures:", text)

    def test_preflight_boot_args_seal_drift_warn(self) -> None:
        # Change live boot-args vs sealed startup-config digest.
        runner = make_runner(self.root, boot_args="alcid=11 phx780m=1 phx_uma_vram=2")
        rep = onboarding_ops.run_preflight(runner, probes=healthy_probes("alcid=11 phx780m=1 phx_uma_vram=2"))
        by_name = {c["name"]: c for c in rep["checks"]}
        self.assertEqual(by_name["boot_args_seal"]["status"], "WARN")
        self.assertIn("hidpi-contract-digest-mismatch", by_name["boot_args_seal"]["summary"])
        self.assertIn("reseal", by_name["boot_args_seal"]["details"]["remediation"])

    def test_preflight_efi_readiness_good_and_bad(self) -> None:
        efi_bad = build_efi(self.tmp / "bad_efi_base", with_lilu=False)
        rep_bad = onboarding_ops.run_preflight(
            make_runner(self.root),
            efi_root=str(efi_bad),
            probes=healthy_probes(),
        )
        by_bad = {c["name"]: c for c in rep_bad["checks"]}
        self.assertEqual(by_bad["efi_kernel_add"]["status"], "FAIL")
        self.assertTrue(by_bad["efi_kernel_add"]["details"]["blocking"])
        self.assertIn("Lilu.kext", by_bad["efi_kernel_add"]["summary"])
        self.assertEqual(by_bad["efi_boot_args"]["status"], "WARN")
        self.assertEqual(by_bad["efi_nvram"]["status"], "WARN")
        self.assertEqual(by_bad["efi_secure_boot"]["status"], "WARN")

        efi_good = build_efi(self.tmp / "good_efi_base")
        runner = make_runner(self.root)
        onboarding_ops.run_oc_patch(runner, efi_root=str(efi_good), release_dir=str(self.release_dir), dry_run=False)
        rep_good = onboarding_ops.run_preflight(
            runner,
            efi_root=str(efi_good),
            probes=healthy_probes(),
        )
        by_good = {c["name"]: c for c in rep_good["checks"]}
        for name in ("efi_config", "efi_kernel_add", "efi_boot_args", "efi_nvram", "efi_secure_boot"):
            self.assertEqual(by_good[name]["status"], "PASS", f"{name}: {by_good[name]}")

    def test_preflight_default_probe_parsing_via_mock_runner(self) -> None:
        # No probes injected: default probes parse ioreg IOPCIDevice + nvram csr-active-config.
        runner = make_runner(self.root, gpu_id="1002:15bf", csr_active="csr-active-config\t03080000")
        rep = onboarding_ops.run_preflight(runner)
        by_name = {c["name"]: c for c in rep["checks"]}
        self.assertEqual(by_name["gpu"]["status"], "PASS")
        self.assertIn("1002:15bf", by_name["gpu"]["summary"])
        self.assertEqual(by_name["sip"]["status"], "PASS")
        self.assertEqual(by_name["macos_version"]["status"], "PASS")
        self.assertEqual(by_name["architecture"]["status"], "PASS")


# --------------------------------------------------------------------------- #
# oc-patch
# --------------------------------------------------------------------------- #

class TestOcPatch(OnboardingReleaseCase):
    def test_oc_patch_dry_run_zero_mutation_and_diff(self) -> None:
        efi = build_efi(self.tmp)
        config_path = efi / "EFI" / "OC" / "config.plist"
        before = config_path.read_bytes()
        old_pb = efi / "EFI" / "OC" / "Kexts" / "PhxBringup.kext" / "Contents" / "MacOS" / "PhxBringup"
        old_pb_before = old_pb.read_bytes()
        runner = make_runner(self.root)

        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = cli.main(
                [
                    "oc-patch",
                    "--efi",
                    str(efi),
                    "--release-dir",
                    str(self.release_dir),
                    "--dry-run",
                    "--json",
                ],
                runner=runner,
            )
        self.assertEqual(rc, 0, buf.getvalue())
        rep = json.loads(buf.getvalue())
        self.assertTrue(rep["dry_run"])
        self.assertFalse(rep["applied"])
        self.assertEqual(rep["boot_args_before"], BOOT_ARGS_DIRTY)
        self.assertEqual(
            rep["boot_args_after"], "-v keepsyms=1 alcid=11 -btleadv phx780m=1 phx_uma_vram=2"
        )
        self.assertEqual(rep["csr_active_config_after"], "03080000")
        self.assertEqual(rep["secure_boot_model_after"], "Disabled")
        self.assertIn("NMTrust.kext", rep["diff"])
        self.assertIn("phx_uma_vram=2", rep["diff"])
        self.assertTrue(rep["changes"])
        self.assertTrue(rep["rollback_command"].startswith("sudo cp -p"))
        self.assertIn(rep["backup_dir"], rep["rollback_command"])
        # Zero mutation on dry-run.
        self.assertEqual(config_path.read_bytes(), before)
        self.assertEqual(old_pb.read_bytes(), old_pb_before)
        self.assertFalse(pathlib.Path(rep["backup_dir"]).exists())
        self.assertFalse((efi / "EFI" / "OC" / "Kexts" / "NMTrust.kext").exists())

        # Text renderer shows unified diff + dry-run banner.
        text = onboarding_ops.format_oc_patch_text(rep)
        self.assertIn("DRY-RUN (no mutations)", text)
        self.assertIn("Unified diff:", text)
        self.assertIn("No files were modified", text)

    def test_oc_patch_apply_backup_ordering_validation_and_preservation(self) -> None:
        efi = build_efi(self.tmp)
        oc = efi / "EFI" / "OC"
        config_path = oc / "config.plist"
        orig_bytes = config_path.read_bytes()
        orig = plistlib.loads(orig_bytes)
        old_pb = oc / "Kexts" / "PhxBringup.kext" / "Contents" / "MacOS" / "PhxBringup"
        backup_dir = self.tmp / "oc-backup"
        runner = make_runner(self.root)

        rep = onboarding_ops.run_oc_patch(
            runner,
            efi_root=str(efi),
            release_dir=str(self.release_dir),
            backup_dir=str(backup_dir),
            dry_run=False,
        )
        self.assertTrue(rep["applied"])
        self.assertFalse(rep["dry_run"])
        self.assertTrue((backup_dir / "config.plist").is_file())
        self.assertEqual((backup_dir / "config.plist").read_bytes(), orig_bytes)
        self.assertEqual(
            (backup_dir / "Kexts" / "PhxBringup.kext" / "Contents" / "MacOS" / "PhxBringup").read_bytes(),
            b"OLD-PHXBRINGUP-MARKER",
        )
        self.assertTrue((backup_dir / "oc-patch-manifest.json").is_file())
        self.assertEqual(rep["validation"]["plutil_lint"], True)
        self.assertTrue(rep["validation"]["round_trip"])

        patched = plistlib.loads(config_path.read_bytes())
        add = patched["Kernel"]["Add"]
        bundle_paths = [e["BundlePath"] for e in add]
        lilu_idx = bundle_paths.index("Lilu.kext")
        self.assertEqual(bundle_paths[lilu_idx + 1], "NMTrust.kext")
        self.assertEqual(bundle_paths.count("NMTrust.kext"), 1)
        self.assertTrue(add[lilu_idx + 1]["Enabled"])
        # Unrelated user kexts preserved verbatim (same order and fields).
        self.assertEqual(add[lilu_idx], orig["Kernel"]["Add"][0])
        self.assertIn("VirtualSMC.kext", bundle_paths)
        self.assertIn("SomeUser.kext", bundle_paths)
        self.assertEqual(
            add[bundle_paths.index("SomeUser.kext")],
            orig["Kernel"]["Add"][[e["BundlePath"] for e in orig["Kernel"]["Add"]].index("SomeUser.kext")],
        )
        # AMFIPass disabled, never deleted.
        amfi = [e for e in add if e["BundlePath"] == "AMFIPass.kext"]
        self.assertEqual(len(amfi), 1)
        self.assertFalse(amfi[0]["Enabled"])
        # PhxBringup enabled with MinKernel 25.0.0; sensor kext enabled.
        pb = [e for e in add if e["BundlePath"] == "PhxBringup.kext"][0]
        self.assertTrue(pb["Enabled"])
        self.assertEqual(pb["MinKernel"], "25.0.0")
        smc = [e for e in add if e["BundlePath"] == onboarding_ops.SMC_KEXT_NAME][0]
        self.assertTrue(smc["Enabled"])
        # All new OpenCore Kernel->Add entries use only standard keys.
        standard = {"Arch", "BundlePath", "Comment", "Enabled", "ExecutablePath",
                    "MaxKernel", "MinKernel", "PlistPath"}
        for e in add:
            if e["BundlePath"] in ("NMTrust.kext", "PhxBringup.kext", onboarding_ops.SMC_KEXT_NAME):
                self.assertTrue(set(e.keys()) <= standard, e)

        nv_add = patched["NVRAM"]["Add"][onboarding_ops.NV_GUID]
        tokens = nv_add["boot-args"].split()
        self.assertEqual(
            nv_add["boot-args"], "-v keepsyms=1 alcid=11 -btleadv phx780m=1 phx_uma_vram=2"
        )
        for banned in ("amfi=0x80", "amfi_get_out_of_my_way=0x1", "-amfipassbeta", "phxdebug=1"):
            self.assertNotIn(banned, tokens)
        for kept in ("-v", "keepsyms=1", "alcid=11", "-btleadv", "phx780m=1", "phx_uma_vram=2"):
            self.assertIn(kept, tokens)
        self.assertEqual(nv_add["csr-active-config"], b"\x03\x08\x00\x00")
        delete = patched["NVRAM"]["Delete"][onboarding_ops.NV_GUID]
        self.assertEqual(delete.count("boot-args"), 1)
        self.assertEqual(delete.count("csr-active-config"), 1)
        self.assertEqual(patched["Misc"]["Security"]["SecureBootModel"], "Disabled")

        # Unrelated sections preserved verbatim.
        for section in ("ACPI", "Booter", "DeviceProperties", "PlatformInfo", "UEFI"):
            self.assertEqual(patched[section], orig[section], section)
        # Staged kexts copied into EFI/OC/Kexts.
        for name in ("PhxBringup.kext", "NMTrust.kext", onboarding_ops.SMC_KEXT_NAME):
            self.assertTrue((oc / "Kexts" / name / "Contents" / "Info.plist").is_file(), name)
        self.assertNotEqual(old_pb.read_bytes(), b"OLD-PHXBRINGUP-MARKER")

    def test_oc_patch_missing_lilu_fails_closed(self) -> None:
        efi = build_efi(self.tmp, with_lilu=False)
        config_path = efi / "EFI" / "OC" / "config.plist"
        before = config_path.read_bytes()
        runner = make_runner(self.root)
        with self.assertRaises(common.OpsError) as ctx:
            onboarding_ops.run_oc_patch(
                runner, efi_root=str(efi), release_dir=str(self.release_dir), dry_run=True
            )
        self.assertIn("Lilu.kext", str(ctx.exception))
        self.assertIn("fail-closed", str(ctx.exception))
        self.assertEqual(config_path.read_bytes(), before)
        # CLI returns 1 and leaves the original untouched.
        buf = io.StringIO()
        with contextlib.redirect_stderr(buf):
            rc = cli.main(
                ["oc-patch", "--efi", str(efi), "--release-dir", str(self.release_dir), "--apply"],
                runner=runner,
            )
        self.assertEqual(rc, 1)
        self.assertEqual(config_path.read_bytes(), before)

    def test_oc_patch_ocvalidate_failure_leaves_original_untouched(self) -> None:
        efi = build_efi(self.tmp)
        oc = efi / "EFI" / "OC"
        config_path = oc / "config.plist"
        before = config_path.read_bytes()
        old_pb = oc / "Kexts" / "PhxBringup.kext" / "Contents" / "MacOS" / "PhxBringup"
        ocv = self.tmp / "fake-ocvalidate"
        ocv.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
        ocv.chmod(0o755)
        runner = make_runner(self.root, ocvalidate_rc=1)
        backup_dir = self.tmp / "ocv-backup"
        with self.assertRaises(common.OpsError) as ctx:
            onboarding_ops.run_oc_patch(
                runner,
                efi_root=str(efi),
                release_dir=str(self.release_dir),
                backup_dir=str(backup_dir),
                ocvalidate_bin=str(ocv),
                dry_run=False,
            )
        self.assertIn("ocvalidate failed", str(ctx.exception))
        self.assertEqual(config_path.read_bytes(), before)
        self.assertEqual(old_pb.read_bytes(), b"OLD-PHXBRINGUP-MARKER")
        self.assertFalse((oc / "Kexts" / "NMTrust.kext").exists())

    def test_oc_patch_plutil_failure_leaves_original_untouched(self) -> None:
        efi = build_efi(self.tmp)
        config_path = efi / "EFI" / "OC" / "config.plist"
        before = config_path.read_bytes()
        runner = make_runner(self.root, plutil_fail=True)
        with self.assertRaises(common.OpsError) as ctx:
            onboarding_ops.run_oc_patch(
                runner,
                efi_root=str(efi),
                release_dir=str(self.release_dir),
                backup_dir=str(self.tmp / "plutil-backup"),
                dry_run=False,
            )
        self.assertIn("plutil -lint failed", str(ctx.exception))
        self.assertEqual(config_path.read_bytes(), before)

    def test_oc_patch_keep_phxdebug_flag(self) -> None:
        efi = build_efi(self.tmp)
        runner = make_runner(self.root)
        rep_keep = onboarding_ops.run_oc_patch(
            runner,
            efi_root=str(efi),
            release_dir=str(self.release_dir),
            keep_phxdebug=True,
            dry_run=True,
        )
        tokens = rep_keep["boot_args_after"].split()
        self.assertIn("phxdebug=1", tokens)
        self.assertNotIn("amfi=0x80", tokens)
        self.assertIn("phx780m=1", tokens)
        self.assertIn("phx_uma_vram=2", tokens)

        rep_strip = onboarding_ops.run_oc_patch(
            runner,
            efi_root=str(efi),
            release_dir=str(self.release_dir),
            dry_run=True,
        )
        self.assertNotIn("phxdebug=1", rep_strip["boot_args_after"].split())

    def test_mutating_onboarding_subcommands_default_to_dry_run(self) -> None:
        parser = cli.build_parser()
        for argv in (
            ["setup"],
            ["oc-patch", "--efi", "/tmp/efi"],
        ):
            ns = parser.parse_args(argv)
            self.assertFalse(ns.apply, f"{argv[0]} must default to --dry-run")
            ns_apply = parser.parse_args(argv + ["--apply"])
            self.assertTrue(ns_apply.apply)
        # menu / tui aliases parse.
        for alias in ("menu", "tui"):
            ns = parser.parse_args([alias, "--non-interactive-script", "8"])
            self.assertEqual(ns.command, alias)


# --------------------------------------------------------------------------- #
# setup
# --------------------------------------------------------------------------- #

class TestSetup(OnboardingReleaseCase):
    def test_setup_dry_run_zero_mutation_and_auto_discover(self) -> None:
        efi = build_efi(self.tmp)
        config_path = efi / "EFI" / "OC" / "config.plist"
        config_before = config_path.read_bytes()
        root_before = snapshot_tree(self.root)
        runner = make_runner(self.root)

        # Simulate invoking the bundled release ./nullarc-ctl (auto-discovery).
        fake_argv = [
            str(self.release_dir / "nullarc-ctl"),
            "setup",
            "--root",
            str(self.root),
            "--efi",
            str(efi),
            "--dry-run",
            "--json",
        ]
        buf = io.StringIO()
        with mock.patch.object(sys, "argv", fake_argv):
            with contextlib.redirect_stdout(buf):
                rc = cli.main(fake_argv[1:], runner=runner)
        self.assertEqual(rc, 0, buf.getvalue())
        rep = json.loads(buf.getvalue())
        self.assertTrue(rep["dry_run"])
        self.assertFalse(rep["applied"])
        self.assertEqual(rep["release_dir"], os.path.realpath(self.release_dir))
        self.assertGreaterEqual(rep["release_verification"]["manifest"]["verified_count"], 40)
        self.assertGreaterEqual(rep["release_verification"]["codesign_verified_count"], 4)
        self.assertTrue(rep["preflight"]["ready"])
        self.assertTrue(rep["repatch"]["dry_run"])
        self.assertIsNotNone(rep["oc_patch"])
        self.assertEqual(
            rep["target_boot_args"],
            "-v keepsyms=1 alcid=11 -btleadv phx780m=1 phx_uma_vram=2",
        )
        self.assertTrue(any("reboot" in s for s in rep["next_steps"]))
        self.assertTrue(any("doctor" in s for s in rep["next_steps"]))
        self.assertTrue(any("Rollback" in s for s in rep["next_steps"]))
        # Zero mutation.
        self.assertEqual(config_path.read_bytes(), config_before)
        self.assertEqual(snapshot_tree(self.root), root_before)
        self.assertFalse((efi / "EFI" / "OC" / "nullarc-backups").exists())

        text = onboarding_ops.format_setup_text(rep)
        self.assertIn("DRY-RUN (no mutations)", text)
        self.assertIn("Next steps:", text)

    def test_setup_stops_on_blocking_preflight_unless_forced(self) -> None:
        efi = build_efi(self.tmp)
        bad_runner = make_runner(self.root, gpu_id="1002:1234")
        with self.assertRaises(common.OpsError) as ctx:
            onboarding_ops.run_setup(
                bad_runner,
                release_dir=str(self.release_dir),
                efi_root=str(efi),
                dry_run=True,
            )
        self.assertIn("preflight failed with blocking issue", str(ctx.exception))
        self.assertIn("gpu", str(ctx.exception))

        rep = onboarding_ops.run_setup(
            bad_runner,
            release_dir=str(self.release_dir),
            efi_root=str(efi),
            dry_run=True,
            force_preflight=True,
        )
        self.assertTrue(rep["dry_run"])
        self.assertIn("gpu", rep["preflight"]["blocking_failures"])

    def test_setup_release_tarball_extract_and_verify(self) -> None:
        runner = make_runner(self.root)
        rep = onboarding_ops.run_setup(
            runner,
            release_tarball=str(self.archive_path),
            dry_run=True,
            force_preflight=True,
            rebuild_auxkc=False,
        )
        self.assertTrue(rep["dry_run"])
        self.assertTrue(rep["release_verification"]["manifest"]["present"])
        self.assertGreaterEqual(rep["release_verification"]["manifest"]["verified_count"], 40)
        self.assertTrue(rep["repatch"]["dry_run"])

    def test_setup_tampered_release_fails_closed(self) -> None:
        tampered = self.tmp / "tampered-release"
        shutil.copytree(self.release_dir, tampered, symlinks=True)
        target = tampered / "PhxGPU" / "nvmtl" / "nvrm610.conf"
        target.write_text("TAMPERED=1\n", encoding="utf-8")
        runner = make_runner(self.root)
        with self.assertRaises(common.OpsError) as ctx:
            onboarding_ops.run_setup(
                runner,
                release_dir=str(tampered),
                dry_run=True,
                force_preflight=True,
                rebuild_auxkc=False,
            )
        self.assertIn("MANIFEST", str(ctx.exception))
        self.assertIn("mismatch", str(ctx.exception))

    @unittest.skipUnless(sys.platform == "darwin", "renamex_np(RENAME_SWAP) is macOS-specific")
    def test_setup_apply_installs_patches_and_reseals_boot_args(self) -> None:
        efi = build_efi(self.tmp)
        config_path = efi / "EFI" / "OC" / "config.plist"
        backup_dir = self.tmp / "setup-backup"
        cmds: list[list[str]] = []
        runner = make_runner(self.root, recorded_cmds=cmds)

        rep = onboarding_ops.run_setup(
            runner,
            release_dir=str(self.release_dir),
            efi_root=str(efi),
            backup_dir=str(backup_dir),
            dry_run=False,
        )
        self.assertTrue(rep["applied"])
        self.assertFalse(rep["dry_run"])

        # 1. System-side PhxGPU installed from release (byte parity with staged bundle).
        live_driver = self.root / common.LIVE_BUNDLE_REAL.lstrip("/") / "Contents" / "MacOS" / "NVMTLDriver"
        staged_driver = self.release_dir / "PhxGPU" / "NVMTLDriver.bundle" / "Contents" / "MacOS" / "NVMTLDriver"
        self.assertEqual(live_driver.read_bytes(), staged_driver.read_bytes())
        # 2. NMTrustList.kext regenerated from installed images.
        trust_plist = self.root / (common.NMTRUST_LIST_KEXT + "/Contents/Info.plist").lstrip("/")
        installed_hashes = set(common.read_trust_list_cdhashes(str(trust_plist)))
        expected_hashes = set()
        for rel in list(common.CORE_TRUST_IMAGES) + list(common.OPTIONAL_TRUST_IMAGES):
            src = self.root / common.PHXGPU_ROOT.lstrip("/") / rel
            if not src.is_file():
                continue
            cd = common.parse_macho_info(str(src))["cdhash20"]
            expected_hashes.add(cd)
        self.assertEqual(installed_hashes, expected_hashes)
        # 3. AuxKC rebuilt via kmutil create preserving all 5 required bundle paths.
        km_creates = [c for c in cmds if os.path.basename(c[0]) == "kmutil" and "create" in c and "--help" not in c]
        self.assertEqual(len(km_creates), 1)
        for short in common.REQUIRED_AUXKC_SHORT_NAMES:
            self.assertTrue(any(short in tok for tok in km_creates[0]), short)
        self.assertFalse(any("PhxBringup.kext" in tok for tok in km_creates[0]))
        # 4. EFI patched with backup.
        patched = plistlib.loads(config_path.read_bytes())
        patched_boot_args = patched["NVRAM"]["Add"][onboarding_ops.NV_GUID]["boot-args"]
        self.assertEqual(
            patched_boot_args, "-v keepsyms=1 alcid=11 -btleadv phx780m=1 phx_uma_vram=2"
        )
        self.assertTrue((backup_dir / "oc-patch" / "config.plist").is_file())
        # 5. boot_args_sha256 sealed to the patched EFI boot-args in BOTH startup configs.
        want_sha = common.sha256_text(common.canonical_boot_args(patched_boot_args))
        for cfg_sys in common.STARTUP_CONFIGS:
            cfg_p = self.root / cfg_sys.lstrip("/")
            data = json.loads(cfg_p.read_text(encoding="utf-8"))
            self.assertEqual(data["sealed_contract"]["boot_args_sha256"], want_sha)
            self.assertEqual(data["expect_build"], 36)
            self.assertEqual(stat.S_IMODE(cfg_p.stat().st_mode), 0o600)
        # 6. Doctor accepts the installed stack (live boot-args now match patched EFI).
        runner_after = make_runner(self.root, boot_args=patched_boot_args)
        doc = inspect_ops.run_doctor(runner_after)
        self.assertTrue(doc["healthy"], [c for c in doc["checks"] if c["status"] == "FAIL"])

    @unittest.skipUnless(sys.platform == "darwin", "renamex_np(RENAME_SWAP) is macOS-specific")
    def test_setup_apply_with_consolidate_daemons(self) -> None:
        efi = build_efi(self.tmp)
        backup_dir = self.tmp / "setup-backup-dc"
        runner = make_runner(self.root)
        rep = onboarding_ops.run_setup(
            runner,
            release_dir=str(self.release_dir),
            efi_root=str(efi),
            backup_dir=str(backup_dir),
            consolidate_daemons=True,
            rebuild_auxkc=False,
            dry_run=False,
        )
        self.assertTrue(rep["applied"])
        self.assertIsNotNone(rep["daemon_consolidate"])
        self.assertTrue((self.root / common.UNIFIED_DAEMON_PLIST.lstrip("/")).is_file())
        self.assertTrue((backup_dir / "daemon-consolidate" / "consolidate-manifest.json").is_file())


# --------------------------------------------------------------------------- #
# Interactive TUI menu
# --------------------------------------------------------------------------- #

class TestTuiMenu(OnboardingReleaseCase):
    def _run(self, answers: list[str], *, runner=None, probes=None, color=False,
             release_dir=None, efi_root=None, diag_dir=None):
        lines: list[str] = []
        rc = tui_ops.run_menu(
            runner or make_runner(self.root),
            input_fn=tui_ops.scripted_input_fn(answers),
            output_fn=lines.append,
            color=color,
            probes=probes if probes is not None else healthy_probes(),
            release_dir=release_dir if release_dir is not None else str(self.release_dir),
            efi_root=efi_root,
            diag_dir=diag_dir or str(self.tmp / "diag"),
        )
        return rc, "\n".join(lines)

    def test_menu_read_only_actions_and_quit(self) -> None:
        root_before = snapshot_tree(self.root)
        rc, out = self._run(["1", "2", "7", "8"], diag_dir=str(self.tmp / "diag"))
        self.assertEqual(rc, 0)
        self.assertNotIn("\x1b[", out)
        self.assertIn("NullArc Onboarding Menu", out)
        self.assertIn("nullarc-ctl preflight", out)
        self.assertIn("Summary: READY", out)
        self.assertIn("nullarc-ctl doctor", out)
        self.assertIn("HEALTHY", out)
        self.assertIn("Saved privacy-scrubbed diagnostic report to", out)
        self.assertIn("Bye.", out)
        self.assertEqual(snapshot_tree(self.root), root_before)
        diag_files = list((self.tmp / "diag").glob("nullarc-diag-*.md"))
        self.assertEqual(len(diag_files), 1)
        self.assertIn("NullArc Sanitized Diagnostic Bundle", diag_files[0].read_text(encoding="utf-8"))

    def test_menu_invalid_input_and_eof(self) -> None:
        rc, out = self._run(["9", "abc", "8"])
        self.assertEqual(rc, 0)
        self.assertEqual(out.count("Invalid selection. Enter 1-8."), 2)
        self.assertIn("Bye.", out)

        rc_eof, out_eof = self._run([])
        self.assertEqual(rc_eof, 0)
        self.assertIn("Bye.", out_eof)

    def test_menu_setup_declined_apply_keeps_zero_mutation(self) -> None:
        efi = build_efi(self.tmp)
        config_path = efi / "EFI" / "OC" / "config.plist"
        before = config_path.read_bytes()
        root_before = snapshot_tree(self.root)
        rc, out = self._run(
            ["3", str(self.release_dir), str(efi), "no", "8"],
            efi_root=None,
        )
        self.assertEqual(rc, 0)
        self.assertIn("DRY-RUN (no mutations)", out)
        self.assertIn("Type APPLY to proceed with setup", out)
        self.assertIn("Cancelled — no changes were made.", out)
        self.assertEqual(config_path.read_bytes(), before)
        self.assertEqual(snapshot_tree(self.root), root_before)

    def test_menu_oc_patch_requires_exact_apply_word(self) -> None:
        efi = build_efi(self.tmp)
        config_path = efi / "EFI" / "OC" / "config.plist"
        before = config_path.read_bytes()
        rc, out = self._run(["4", str(efi), str(self.release_dir), "apply", "8"])
        self.assertEqual(rc, 0)
        self.assertIn("Cancelled — no changes were made.", out)
        self.assertEqual(config_path.read_bytes(), before)

        rc2, out2 = self._run(["4", str(efi), str(self.release_dir), "APPLY", "8"])
        self.assertEqual(rc2, 0)
        self.assertIn("nullarc-ctl oc-patch [APPLIED]", out2)
        self.assertNotEqual(config_path.read_bytes(), before)
        patched = plistlib.loads(config_path.read_bytes())
        add = patched["Kernel"]["Add"]
        paths = [e["BundlePath"] for e in add]
        self.assertEqual(paths[paths.index("Lilu.kext") + 1], "NMTrust.kext")

    def test_menu_oc_patch_requires_efi_path(self) -> None:
        rc, out = self._run(["4", "", "8"])
        self.assertEqual(rc, 0)
        self.assertIn("EFI mount path is required", out)

    def test_menu_unpatch_and_repatch_dry_run_then_apply(self) -> None:
        bak = self.tmp / "ota-bak"
        rc, out = self._run(["5", str(bak), "APPLY", "8"])
        self.assertEqual(rc, 0)
        self.assertIn("nullarc-ctl unpatch [DRY-RUN (no mutations)]", out)
        self.assertIn("nullarc-ctl unpatch [APPLIED]", out)
        self.assertTrue((bak / "unpatch-manifest.json").is_file())
        self.assertTrue((self.root / "Users/Shared/gpu/phx-off").is_file())

        # repatch dry-run preview then apply (on darwin the live bundle exists).
        if sys.platform == "darwin":
            rc2, out2 = self._run(["6", str(self.release_dir), "APPLY", "8"])
            self.assertEqual(rc2, 0)
            self.assertIn("nullarc-ctl repatch [DRY-RUN (no mutations)]", out2)
            self.assertIn("nullarc-ctl repatch [APPLIED]", out2)
        else:
            rc2, out2 = self._run(["6", str(self.release_dir), "nope", "8"])
            self.assertEqual(rc2, 0)
            self.assertIn("Cancelled — no changes were made.", out2)

    def test_menu_no_color_and_noninteractive_cli_script(self) -> None:
        script_file = self.tmp / "answers.txt"
        script_file.write_text("8\n", encoding="utf-8")
        env = dict(os.environ)
        env["NO_COLOR"] = "1"
        proc = subprocess.run(
            [sys.executable, "-B", str(TOOLS_DIR / "nullarc-ctl"), "menu",
             "--non-interactive-script", str(script_file), "--no-color"],
            capture_output=True,
            text=True,
            env=env,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("NullArc Onboarding Menu", proc.stdout)
        self.assertIn("Bye.", proc.stdout)
        self.assertNotIn("\x1b[", proc.stdout)

        for alias in ("menu", "tui"):
            hp = subprocess.run(
                [sys.executable, "-B", str(TOOLS_DIR / "nullarc-ctl"), alias, "--help"],
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertEqual(hp.returncode, 0, hp.stderr)
            self.assertIn("--non-interactive-script", hp.stdout)


# --------------------------------------------------------------------------- #
# scripts/install.sh offline fixture tests
# --------------------------------------------------------------------------- #

BOOTSTRAP = REPO_ROOT / "scripts" / "install.sh"


def _make_release_fixture(
    base: pathlib.Path,
    version: str,
    *,
    include_cli: bool = True,
    corrupt_archive_hash: bool = False,
    list_missing_extra: bool = False,
) -> pathlib.Path:
    top = f"nullarc-{version}-macos26-x86_64"
    src = base / "src" / top
    src.mkdir(parents=True, exist_ok=True)
    manifest_text = f"# NullArc Release Manifest — {version}\n# Schema: nullarc-release-manifest/2\n"
    notes_text = f"# NullArc {version}\n"
    (src / "MANIFEST.txt").write_text(manifest_text, encoding="utf-8")
    (src / "RELEASE_NOTES.md").write_text(notes_text, encoding="utf-8")
    (base / "MANIFEST.txt").write_text(manifest_text, encoding="utf-8")
    (base / "RELEASE_NOTES.md").write_text(notes_text, encoding="utf-8")
    if include_cli:
        ctl = src / "nullarc-ctl"
        ctl.write_text(
            "#!/bin/sh\n"
            'printf \'%s\\n\' "$@" >> "${NULLARC_MOCK_LOG:?}"\n'
            "exit 0\n",
            encoding="utf-8",
        )
        ctl.chmod(0o755)
        wrapper = src / "install.sh"
        wrapper.write_text("#!/bin/sh\nexec \"$(dirname \"$0\")/nullarc-ctl\" setup \"$@\"\n", encoding="utf-8")
        wrapper.chmod(0o755)
    archive = base / f"{top}.tar.gz"
    with tarfile.open(archive, "w:gz") as tf:
        tf.add(src, arcname=top)

    lines = []
    archive_hash = "0" * 64 if corrupt_archive_hash else _sha256_file(archive)
    lines.append(f"{archive_hash}  {archive.name}")
    lines.append(f"{_sha256_file(base / 'MANIFEST.txt')}  MANIFEST.txt")
    lines.append(f"{_sha256_file(base / 'RELEASE_NOTES.md')}  RELEASE_NOTES.md")
    if list_missing_extra:
        lines.append(f"{'1' * 64}  MISSING_EXTRA.bin")
    (base / "SHA256SUMS.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    if include_cli:
        (base / "tag_name").write_text(version + "\n", encoding="utf-8")
    return base


class TestInstallBootstrapScript(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="test-bootstrap-")
        self.tmp = pathlib.Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_script_syntax_and_executable(self) -> None:
        self.assertTrue(BOOTSTRAP.is_file())
        self.assertTrue(os.access(BOOTSTRAP, os.X_OK))
        proc = subprocess.run(["bash", "-n", str(BOOTSTRAP)], capture_output=True, text=True, timeout=20)
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_valid_fixture_download_verify_extract_launch_dry_run(self) -> None:
        fixture = _make_release_fixture(self.tmp / "fixture", "v9.9.9")
        dest = self.tmp / "dest"
        log = self.tmp / "mock-ctl.log"
        env = dict(os.environ)
        env["NULLARC_LOCAL_FIXTURE_DIR"] = str(fixture)
        env["NULLARC_MOCK_LOG"] = str(log)
        proc = subprocess.run(
            ["bash", str(BOOTSTRAP), "--version", "v9.9.9", "--dest", str(dest)],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("Verifying SHA-256 checksums", proc.stdout)
        self.assertIn("Verified and extracted to:", proc.stdout)
        self.assertIn("Dry-run complete", proc.stdout)
        self.assertIn("sudo", proc.stdout)
        self.assertTrue((dest / "nullarc-v9.9.9-macos26-x86_64" / "nullarc-ctl").is_file())
        recorded = log.read_text(encoding="utf-8").splitlines()
        self.assertIn("preflight", recorded)
        self.assertIn("setup", recorded)
        self.assertIn("--dry-run", recorded)
        self.assertNotIn("--apply", recorded)

    def test_menu_flag_launches_menu(self) -> None:
        fixture = _make_release_fixture(self.tmp / "fixture", "v9.9.9")
        dest = self.tmp / "dest-menu"
        log = self.tmp / "mock-menu.log"
        env = dict(os.environ)
        env["NULLARC_LOCAL_FIXTURE_DIR"] = str(fixture)
        env["NULLARC_MOCK_LOG"] = str(log)
        proc = subprocess.run(
            ["bash", str(BOOTSTRAP), "--version", "v9.9.9", "--dest", str(dest), "--menu"],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("menu", log.read_text(encoding="utf-8").splitlines())

    def test_skip_run_does_not_execute(self) -> None:
        fixture = _make_release_fixture(self.tmp / "fixture", "v9.9.9")
        dest = self.tmp / "dest-skip"
        log = self.tmp / "mock-skip.log"
        env = dict(os.environ)
        env["NULLARC_LOCAL_FIXTURE_DIR"] = str(fixture)
        env["NULLARC_MOCK_LOG"] = str(log)
        proc = subprocess.run(
            ["bash", str(BOOTSTRAP), "--version", "v9.9.9", "--dest", str(dest), "--skip-run"],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("Skipping execution", proc.stdout)
        self.assertFalse(log.exists())

    def test_corrupted_checksum_fails_closed_before_extraction(self) -> None:
        fixture = _make_release_fixture(
            self.tmp / "fixture-bad", "v9.9.9", corrupt_archive_hash=True
        )
        dest = self.tmp / "dest-bad"
        env = dict(os.environ)
        env["NULLARC_LOCAL_FIXTURE_DIR"] = str(fixture)
        proc = subprocess.run(
            ["bash", str(BOOTSTRAP), "--version", "v9.9.9", "--dest", str(dest)],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("SHA-256 verification FAILED", proc.stderr)
        self.assertFalse((dest / "nullarc-v9.9.9-macos26-x86_64").exists())
        self.assertEqual(list(dest.glob("*.part")), [])

    def test_invalid_version_tag_rejected(self) -> None:
        for bad in ("not-a-version", "v1.2", "0.13.0", "v1.2.3/../../x"):
            proc = subprocess.run(
                ["bash", str(BOOTSTRAP), "--version", bad, "--dest", str(self.tmp / "d")],
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertNotEqual(proc.returncode, 0, bad)
            self.assertIn("invalid release version tag", proc.stderr)

    def test_api_and_download_base_url_overrides_offline(self) -> None:
        release_root = self.tmp / "gh"
        version = "v9.9.9"
        dl_dir = release_root / "download" / version
        dl_dir.mkdir(parents=True)
        fixture = _make_release_fixture(self.tmp / "fixture-src", version)
        for name in ("SHA256SUMS.txt", f"nullarc-{version}-macos26-x86_64.tar.gz",
                     "MANIFEST.txt", "RELEASE_NOTES.md"):
            shutil.copy2(fixture / name, dl_dir / name)
        api_file = release_root / "latest.json"
        api_file.write_text(json.dumps({"tag_name": version}) + "\n", encoding="utf-8")
        dest = self.tmp / "dest-url"
        log = self.tmp / "mock-url.log"
        env = dict(os.environ)
        env.pop("NULLARC_LOCAL_FIXTURE_DIR", None)
        env["NULLARC_API_URL"] = api_file.as_uri()
        env["NULLARC_DOWNLOAD_BASE_URL"] = (release_root / "download").as_uri()
        env["NULLARC_MOCK_LOG"] = str(log)
        proc = subprocess.run(
            ["bash", str(BOOTSTRAP), "--dest", str(dest)],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("Dry-run complete", proc.stdout)
        self.assertTrue((dest / f"nullarc-{version}-macos26-x86_64" / "nullarc-ctl").is_file())
        self.assertTrue(log.is_file())

    def test_missing_listed_file_fails_and_cleans_partials(self) -> None:
        fixture = _make_release_fixture(
            self.tmp / "fixture-missing", "v9.9.9", list_missing_extra=True
        )
        dest = self.tmp / "dest-missing"
        env = dict(os.environ)
        env["NULLARC_LOCAL_FIXTURE_DIR"] = str(fixture)
        proc = subprocess.run(
            ["bash", str(BOOTSTRAP), "--version", "v9.9.9", "--dest", str(dest)],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("fixture is missing required asset", proc.stderr)
        self.assertEqual(list(dest.glob("*.part")), [])

    def test_older_archive_without_cli_prints_next_commands(self) -> None:
        fixture = _make_release_fixture(
            self.tmp / "fixture-old", "v0.13.0", include_cli=False
        )
        dest = self.tmp / "dest-old"
        env = dict(os.environ)
        env["NULLARC_LOCAL_FIXTURE_DIR"] = str(fixture)
        proc = subprocess.run(
            ["bash", str(BOOTSTRAP), "--version", "v0.13.0", "--dest", str(dest)],
            capture_output=True,
            text=True,
            env=env,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("does not bundle the self-contained nullarc-ctl CLI", proc.stdout)
        self.assertIn("sudo tools/nullarc-ctl setup --release-dir", proc.stdout)
        self.assertIn("--dry-run", proc.stdout)


# --------------------------------------------------------------------------- #
# Self-contained release bundle round-trip (outside the repo)
# --------------------------------------------------------------------------- #

class TestReleaseBundleSelfContained(unittest.TestCase):
    def test_synthetic_release_bundle_standalone_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory(prefix="test-bundle-standalone-") as td:
            tmp = pathlib.Path(td)
            out = tmp / "out"
            proc = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    str(TOOLS_DIR / "build_release_bundle.py"),
                    "--version",
                    "v0.13.0",
                    "--synthetic-fixture",
                    "--out-dir",
                    str(out),
                    "--json",
                ],
                cwd=str(REPO_ROOT),
                capture_output=True,
                text=True,
                timeout=240,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            data = json.loads(proc.stdout)
            archive = pathlib.Path(data["archive_path"])
            self.assertTrue(archive.is_file())
            bundled = set(data["bundled_cli_files"])
            for expected in (
                "nullarc-ctl",
                "install.sh",
                "tools/nullarc_ctl/nullarc_ctl.py",
                "tools/nullarc_ctl/onboarding_ops.py",
                "tools/nullarc_ctl/transaction.py",
                "tools/nullarc_ctl/tui_ops.py",
                "tools/security/gen-cdhash-manifest.py",
            ):
                self.assertIn(expected, bundled)

            # Tarball member modes + manifest coverage.
            with tarfile.open(archive, "r:gz") as tf:
                names = {m.name: m for m in tf.getmembers()}
                top = "nullarc-v0.13.0-macos26-x86_64"
                for rel in ("nullarc-ctl", "install.sh"):
                    member = names[f"{top}/{rel}"]
                    self.assertTrue(member.mode & 0o111, f"{rel} must be executable in tarball")
                for rel in bundled:
                    self.assertIn(f"{top}/{rel}", names)
            manifest_text = (out / "MANIFEST.txt").read_text(encoding="utf-8")
            for rel in bundled:
                self.assertIn(rel, manifest_text)

            # Extract completely outside the repo and run with no PYTHONPATH.
            standalone = tmp / "standalone"
            standalone.mkdir()
            _extract_tar(archive, standalone)
            rel_root = standalone / top
            for pyc in rel_root.rglob("*.pyc"):
                self.fail(f"bundled CLI must not include .pyc: {pyc}")
            self.assertEqual(list(rel_root.rglob("__pycache__")), [])

            mock_codesign = tmp / "mock-codesign.sh"
            mock_codesign.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            mock_codesign.chmod(0o755)
            fake_root = tmp / "fake-root"
            fake_root.mkdir()
            env = dict(os.environ)
            env.pop("PYTHONPATH", None)
            env["NULLARC_CODESIGN_BIN"] = str(mock_codesign)
            env["PYTHONDONTWRITEBYTECODE"] = "1"
            env["NO_COLOR"] = "1"

            def run_cli(*args: str) -> subprocess.CompletedProcess[str]:
                return subprocess.run(
                    list(args),
                    cwd=str(rel_root),
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=180,
                )

            p_help = run_cli(str(rel_root / "nullarc-ctl"), "--help")
            self.assertEqual(p_help.returncode, 0, p_help.stderr)
            self.assertIn("preflight", p_help.stdout)
            self.assertIn("setup", p_help.stdout)
            self.assertIn("oc-patch", p_help.stdout)

            p_menu_help = run_cli(str(rel_root / "nullarc-ctl"), "menu", "--help")
            self.assertEqual(p_menu_help.returncode, 0, p_menu_help.stderr)
            self.assertIn("--non-interactive-script", p_menu_help.stdout)

            p_install_help = run_cli(str(rel_root / "install.sh"), "--help")
            self.assertEqual(p_install_help.returncode, 0, p_install_help.stderr)
            self.assertIn("--release-dir", p_install_help.stdout)
            self.assertIn("--dry-run", p_install_help.stdout)

            # The standalone setup invocation must use the deterministic offline
            # device fixture harness: it stays isolated from the host `ioreg` and
            # `system_profiler` while preserving the same CLI output assertions.
            fixture = write_device_fixture(tmp / "device-fixture.json", "1002:1900")
            record = tmp / "setup-record.json"
            p_setup = _run_fixture_harness(
                rel_root,
                [
                    "setup",
                    "--dry-run",
                    "--force-preflight",
                    "--no-auxkc",
                    "--root",
                    str(fake_root),
                ],
                fixture=fixture,
                record=record,
                env=env,
            )
            self.assertEqual(p_setup.returncode, 0, p_setup.stdout + p_setup.stderr)
            self.assertIn("DRY-RUN (no mutations)", p_setup.stdout)
            self.assertIn("release integrity", p_setup.stdout)
            self.assertIn("Next steps:", p_setup.stdout)
            rec = json.loads(record.read_text(encoding="utf-8"))
            self.assertIsNone(rec["refused_reason"])
            self.assertTrue(rec["authorized_offline_dry_run"])
            self.assertEqual(rec["device_ids"], ["1002:1900"])
            self.assertEqual(
                rec["fixture_sha256"],
                hashlib.sha256(fixture.read_bytes()).hexdigest(),
            )
            self.assertEqual(rec["host_exec_attempts"], [])
            self.assertTrue(all(c["source"] != "unhandled_refused" for c in rec["commands"]))
            ioreg_calls = [c for c in rec["commands"] if c["program"] == "ioreg"]
            self.assertTrue(ioreg_calls)
            self.assertTrue(any("IOPCIDevice" in c["argv"] for c in ioreg_calls))
            for call in ioreg_calls:
                self.assertEqual(call["source"], "device_fixture", call)
            self.assertFalse(any(c["program"] == "system_profiler" for c in rec["commands"]))
            # Dry-run left the isolated fake root untouched.
            self.assertEqual(list(fake_root.iterdir()), [])


# --------------------------------------------------------------------------- #
# Offline device-fixture harness: present / missing / wrong / unauthorized
# --------------------------------------------------------------------------- #

class TestOfflineDeviceFixtureHarness(OnboardingReleaseCase):
    def _run(self, cli_args, *, fixture=None, record_name="record.json"):
        record = self.tmp / record_name
        proc = _run_fixture_harness(
            self.release_dir,
            cli_args,
            fixture=fixture,
            record=record,
        )
        rec = json.loads(record.read_text(encoding="utf-8"))
        return proc, rec

    def test_present_fixture_reports_device_with_zero_host_calls(self) -> None:
        fixture = write_device_fixture(self.tmp / "present.json", "1002:1900")
        root = self.tmp / "empty-root"
        root.mkdir()
        proc, rec = self._run(
            [
                "setup",
                "--dry-run",
                "--force-preflight",
                "--no-auxkc",
                "--root",
                str(root),
                "--json",
            ],
            fixture=fixture,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        rep = json.loads(proc.stdout)
        self.assertTrue(rep["dry_run"])
        checks = {c["name"]: c for c in rep["preflight"]["checks"]}
        self.assertEqual(checks["gpu"]["status"], "PASS", checks["gpu"])
        self.assertIn("1002:1900", checks["gpu"]["summary"])
        self.assertIsNone(rec["refused_reason"])
        self.assertTrue(rec["authorized_offline_dry_run"])
        self.assertEqual(rec["device_ids"], ["1002:1900"])
        self.assertEqual(rec["host_exec_attempts"], [])
        self.assertEqual(rec["fixture_sha256"], hashlib.sha256(fixture.read_bytes()).hexdigest())
        ioreg_calls = [c for c in rec["commands"] if c["program"] == "ioreg"]
        self.assertTrue(ioreg_calls)
        self.assertTrue(any("IOPCIDevice" in c["argv"] for c in ioreg_calls))
        for call in ioreg_calls:
            self.assertEqual(call["source"], "device_fixture")
            self.assertEqual(call["rc"], 0)
        self.assertFalse(any(c["program"] == "system_profiler" for c in rec["commands"]))
        self.assertEqual(list(root.iterdir()), [])

    def test_missing_fixture_refuses_without_host_fallback(self) -> None:
        for mode, fixture in (
            ("omitted", None),
            ("nonexistent", self.tmp / "does-not-exist-device-fixture.json"),
        ):
            root = self.tmp / f"empty-root-{mode}"
            root.mkdir()
            proc, rec = self._run(
                [
                    "setup",
                    "--dry-run",
                    "--force-preflight",
                    "--no-auxkc",
                    "--root",
                    str(root),
                ],
                fixture=fixture,
                record_name=f"missing-{mode}.json",
            )
            self.assertEqual(proc.returncode, 90, proc.stderr)
            self.assertIn("missing_device_fixture", proc.stderr)
            self.assertEqual(rec["refused_reason"], "missing_device_fixture")
            self.assertFalse(rec["authorized_offline_dry_run"])
            self.assertEqual(rec["commands"], [])
            self.assertEqual(rec["host_exec_attempts"], [])
            self.assertEqual(rec["result_rc"], 90)
            self.assertNotIn("/usr/sbin/ioreg", proc.stdout + proc.stderr)
            self.assertEqual(list(root.iterdir()), [])

    def test_wrong_input_fixture_refuses_without_host_fallback(self) -> None:
        bad_payloads = {
            "malformed-json": "{ this is not json",
            "not-object": json.dumps(["1002:1900"]),
            "wrong-schema": json.dumps(
                {"schema": "other-schema/1", "ioreg_iopci": _iopci_output("1002:1900")}
            ),
            "missing-ioreg": json.dumps({"schema": DEVICE_FIXTURE_SCHEMA}),
            "empty-ioreg": json.dumps({"schema": DEVICE_FIXTURE_SCHEMA, "ioreg_iopci": "  "}),
            "bad-hex": json.dumps(
                {
                    "schema": DEVICE_FIXTURE_SCHEMA,
                    "ioreg_iopci": (
                        '+-o AMDGPU@0 <class IOPCIDevice>\n'
                        f'      "vendor-id" = <zzzz>\n'
                        f'      "device-id" = <oooo>\n'
                    ),
                }
            ),
        }
        for name, payload in bad_payloads.items():
            fixture = self.tmp / f"bad-{name}.json"
            if isinstance(payload, str):
                fixture.write_text(payload, encoding="utf-8")
            root = self.tmp / f"empty-root-{name}"
            root.mkdir()
            proc, rec = self._run(
                [
                    "setup",
                    "--dry-run",
                    "--force-preflight",
                    "--no-auxkc",
                    "--root",
                    str(root),
                ],
                fixture=fixture,
                record_name=f"wrong-{name}.json",
            )
            self.assertEqual(proc.returncode, 91, f"{name}: {proc.stderr}")
            self.assertIn("invalid_device_fixture", proc.stderr)
            self.assertEqual(rec["refused_reason"], "invalid_device_fixture", name)
            self.assertEqual(rec["commands"], [], name)
            self.assertEqual(rec["host_exec_attempts"], [], name)
            self.assertEqual(rec["device_ids"], [], name)
            self.assertEqual(list(root.iterdir()), [], name)

    def test_well_formed_unsupported_device_fails_preflight_without_host(self) -> None:
        for gpu_id in ("1002:1234", "8086:1234"):
            tag = gpu_id.replace(":", "_")
            fixture = write_device_fixture(self.tmp / f"unsupported-{tag}.json", gpu_id)
            root = self.tmp / f"empty-root-unsupported-{tag}"
            root.mkdir()
            proc, rec = self._run(
                [
                    "setup",
                    "--dry-run",
                    "--force-preflight",
                    "--no-auxkc",
                    "--root",
                    str(root),
                    "--json",
                ],
                fixture=fixture,
                record_name=f"unsupported-{tag}.json",
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            rep = json.loads(proc.stdout)
            checks = {c["name"]: c for c in rep["preflight"]["checks"]}
            self.assertEqual(checks["gpu"]["status"], "FAIL", checks["gpu"])
            self.assertIn(gpu_id, checks["gpu"]["summary"])
            self.assertEqual(rec["device_ids"], [gpu_id])
            self.assertEqual(rec["host_exec_attempts"], [])
            self.assertFalse(any(c["program"] == "system_profiler" for c in rec["commands"]))
            self.assertTrue(any(
                c["program"] == "ioreg" and c["source"] == "device_fixture"
                for c in rec["commands"]
            ))
            self.assertEqual(list(root.iterdir()), [])

    def test_unauthorized_paths_refuse_before_any_probe(self) -> None:
        fixture = write_device_fixture(self.tmp / "auth.json", "1002:1900")
        cases = (
            (
                "apply",
                [
                    "setup",
                    "--apply",
                    "--force-preflight",
                    "--no-auxkc",
                    "--root",
                    str(self.tmp / "empty-root-apply"),
                ],
                "unauthorized_apply",
            ),
            (
                "implicit-dry-run",
                [
                    "setup",
                    "--force-preflight",
                    "--no-auxkc",
                    "--root",
                    str(self.tmp / "empty-root-implicit"),
                ],
                "missing_dry_run",
            ),
            (
                "preflight",
                ["preflight", "--root", str(self.tmp / "empty-root-preflight")],
                "unsupported_subcommand",
            ),
        )
        for name, args, reason in cases:
            root = pathlib.Path(args[-1])
            root.mkdir()
            proc, rec = self._run(
                args,
                fixture=fixture,
                record_name=f"auth-{name}.json",
            )
            self.assertEqual(proc.returncode, 92, f"{name}: {proc.stderr}")
            self.assertIn(reason, proc.stderr)
            self.assertEqual(rec["refused_reason"], reason)
            self.assertFalse(rec["authorized_offline_dry_run"])
            self.assertEqual(rec["commands"], [])
            self.assertEqual(rec["host_exec_attempts"], [])
            self.assertEqual(list(root.iterdir()), [])


# --------------------------------------------------------------------------- #
# Documentation links & key content
# --------------------------------------------------------------------------- #

class TestDocumentation(unittest.TestCase):
    DOC_FILES = (
        "README.md",
        "README_ZH.md",
        "docs/INSTALL.md",
        "docs/INSTALL_ZH.md",
        "docs/NULLARC-CTL.md",
    )

    def test_relative_links_resolve(self) -> None:
        fence = re.compile(r"^\s*```")
        link_re = re.compile(r"\[[^\]]*\]\(([^)]+)\)")
        href_re = re.compile(r'href="([^"]+)"')
        broken: list[tuple[str, int, str]] = []
        for rel in self.DOC_FILES:
            path = REPO_ROOT / rel
            self.assertTrue(path.is_file(), f"missing {rel}")
            in_fence = False
            for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
                if fence.match(line):
                    in_fence = not in_fence
                    continue
                if in_fence:
                    continue
                targets = [m.group(1) for m in link_re.finditer(line)]
                targets += [m.group(1) for m in href_re.finditer(line)]
                for target in targets:
                    target = target.strip().split()[0].strip("<>")
                    if not target or target.startswith(("#", "http://", "https://", "mailto:")):
                        continue
                    rel_target = target.split("#", 1)[0]
                    if not rel_target:
                        continue
                    if not (path.parent / rel_target).exists():
                        broken.append((rel, lineno, target))
        self.assertEqual(broken, [], f"broken relative links: {broken}")

    def test_install_docs_are_current_and_complete(self) -> None:
        en = (REPO_ROOT / "docs" / "INSTALL.md").read_text(encoding="utf-8")
        zh = (REPO_ROOT / "docs" / "INSTALL_ZH.md").read_text(encoding="utf-8")
        for doc, name in ((en, "INSTALL.md"), (zh, "INSTALL_ZH.md")):
            self.assertNotIn("7F080000", doc, name)
            for token in (
                "1002:15bf",
                "1002:1900",
                "1002:150e",
                "1002:1586",
                "03080000",
                "0x803",
                "phx780m=1",
                "phx_uma_vram=2",
                "shasum -a 256 -c SHA256SUMS.txt",
                "nullarc-ctl setup --dry-run",
                "nullarc-ctl setup --apply",
                "oc-patch",
                "nullarc-ctl doctor",
                "unpatch",
                "repatch",
                "daemon-consolidate",
                "debug.phxfb_10bit=1",
                "DUPF",
                "AppleHDA",
                "recovery-rescue.sh",
                "scripts/install.sh",
                "nullarc-ctl menu",
                "<details>",
            ):
                self.assertIn(token, doc, f"{name} missing {token!r}")
        self.assertNotIn("# Installing nullarc (`v0.4.0`)", en)
        self.assertIn("INSTALL_ZH.md", en)
        self.assertIn("INSTALL.md", zh)

    def test_readme_quick_start_and_cli_doc_updated(self) -> None:
        for rel in ("README.md", "README_ZH.md"):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            for token in (
                "docs/INSTALL.md",
                "docs/INSTALL_ZH.md",
                "scripts/install.sh",
                "nullarc-ctl setup --dry-run",
                "nullarc-ctl setup --apply",
                "oc-patch",
                "nullarc-ctl doctor",
                "nullarc-ctl menu",
                "v0.14.0",
                "v0.13.0",
            ):
                self.assertIn(token, text, f"{rel} missing {token!r}")
        ctl_doc = (REPO_ROOT / "docs" / "NULLARC-CTL.md").read_text(encoding="utf-8")
        for token in (
            "preflight",
            "oc-patch",
            "setup",
            "menu",
            "tui",
            "scripts/install.sh",
            "nullarc-ctl.sh",
            "non-interactive-script",
            "03080000",
            "MinKernel 25.0.0",
            "Lilu.kext",
            "SecureBootModel",
            "APPLY",
            "NO_COLOR",
        ):
            self.assertIn(token, ctl_doc, f"NULLARC-CTL.md missing {token!r}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
