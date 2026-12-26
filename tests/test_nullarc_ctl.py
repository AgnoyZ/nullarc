#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Comprehensive offline unit tests for `tools/nullarc_ctl/`.

100% offline, isolated in temporary directories: zero live system mutations,
zero GPU/IOKit/NVRAM/EFI touches. Uses real macOS `renamex_np(RENAME_SWAP)` on
temporary files/directories and real `bash -n` on the generated unified
orchestrator script.
"""

from __future__ import annotations

import hashlib
import io
import json
import os
import pathlib
import plistlib
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from contextlib import redirect_stdout

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
if str(REPO_ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tools"))

from nullarc_ctl import common
from nullarc_ctl import inspect_ops
from nullarc_ctl import lifecycle_ops
from nullarc_ctl import mutate_ops
from nullarc_ctl import nullarc_ctl as cli


# --------------------------------------------------------------------------- #
# Synthetic Mach-O builder (minimal valid 64-bit Mach-O with LC_UUID +
# LC_CODE_SIGNATURE carrying an embedded SuperBlob + SHA-256 CodeDirectory)
# --------------------------------------------------------------------------- #

def build_synthetic_macho(seed: bytes, uuid_bytes: bytes | None = None) -> tuple[bytes, str, str]:
    """Return ``(macho_bytes, cdhash20_hex, uuid_str)`` parseable by common.parse_macho_info."""
    if uuid_bytes is None:
        uuid_bytes = hashlib.sha256(b"uuid:" + seed).digest()[:16]
    hex_u = uuid_bytes.hex().upper()
    uuid_str = f"{hex_u[0:8]}-{hex_u[8:12]}-{hex_u[12:16]}-{hex_u[16:20]}-{hex_u[20:32]}"

    # Construct a minimal 44-byte CodeDirectory with hashType=2 (SHA-256) at offset 37
    cd_body = bytearray(44)
    struct.pack_into(">II", cd_body, 0, common.CSMAGIC_CODEDIRECTORY, len(cd_body))
    struct.pack_into(">I", cd_body, 8, 0x20400)  # version
    cd_body[36] = 32  # hashSize
    cd_body[37] = 2   # hashType = SHA-256
    cd_body[38:44] = hashlib.sha256(b"cd:" + seed).digest()[:6]
    cd_bytes = bytes(cd_body)
    cdhash20 = hashlib.sha256(cd_bytes).digest()[:20].hex()

    # SuperBlob: magic(4) + length(4) + count(4) + index(slot=0, offset=20) + cd_bytes
    super_len = 20 + len(cd_bytes)
    superblob = struct.pack(">IIIII", common.CSMAGIC_EMBEDDED_SIGNATURE, super_len, 1, 0, 20) + cd_bytes

    # Mach-O 64 header (32 bytes) + LC_UUID (24 bytes) + LC_CODE_SIGNATURE (16 bytes)
    ncmds = 2
    sizeofcmds = 24 + 16
    sig_offset = 32 + sizeofcmds
    header = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x01000007, 3, 2, ncmds, sizeofcmds, 0, 0)
    lc_uuid = struct.pack("<II", common.LC_UUID, 24) + uuid_bytes
    lc_sig = struct.pack("<IIII", common.LC_CODE_SIGNATURE, 16, sig_offset, len(superblob))
    return header + lc_uuid + lc_sig + superblob, cdhash20, uuid_str


def _write_plist(path: pathlib.Path, obj: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(plistlib.dumps(obj, fmt=plistlib.FMT_XML))


def _default_nvrm610_text() -> str:
    return (
        "NVMTL_WS_WAIT_INTERNAL=1\n"
        "NVMTL_SURFACE_COMMIT_WAIT=1\n"
        "NVMTL_SCHEDULE_AFTER_SURFACE_WRITES=1\n"
        "NVMTL_COMPUTE_WAVE_SIZE=32\n"
        "NVMTL_ALLOW_NN=Preview,qlmanage\n"
        "NVMTL_VCN_VT=1\n"
        "NVMTL_VCNVT=1\n"
    )


def _default_app_profiles_text() -> str:
    return (
        "# Short safe comment header\n"
        "profile strict_sync surface_commit_wait=1 schedule_after_surface_writes=1\n"
        "profile relaxed surface_commit_wait=0 schedule_after_surface_writes=0\n"
        "app FaceTime strict_sync\n"
        "app * relaxed\n"
    )


def build_fake_root(base: pathlib.Path, *, include_air_nir: bool = True) -> dict:
    """Populate a complete healthy fake system root under ``base``."""
    gpu_root = base / common.PHXGPU_ROOT.lstrip("/")
    bundle_dir = gpu_root / "NVMTLDriver.bundle"
    nvmtl_dir = gpu_root / "nvmtl"
    (bundle_dir / "Contents" / "MacOS" / "air-runtime").mkdir(parents=True, exist_ok=True)
    nvmtl_dir.mkdir(parents=True, exist_ok=True)

    _write_plist(bundle_dir / "Contents" / "Info.plist", {
        "CFBundleIdentifier": "com.nullmoth.NVMTLDriver",
        "CFBundleExecutable": "NVMTLDriver",
    })

    hashes: dict[str, str] = {}
    all_imgs = list(common.CORE_TRUST_IMAGES) + (list(common.OPTIONAL_TRUST_IMAGES) if include_air_nir else [])
    for rel in all_imgs:
        # Share identical Mach-O for libnmxvt/libnvencvt/libphxvcnvt like live stack
        seed_name = "vcnvt" if rel.endswith(("libnmxvt.dylib", "libnvencvt.dylib", "libphxvcnvt.dylib")) else rel
        data, cd, _uuid = build_synthetic_macho(seed_name.encode("utf-8"))
        dst = gpu_root / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        dst.chmod(0o755)
        hashes[rel] = cd

    # nvrm610.conf & app-profiles.conf inside PhxGPU/nvmtl
    nvrm_real = nvmtl_dir / "nvrm610.conf"
    nvrm_real.write_text(_default_nvrm610_text(), encoding="utf-8")
    nvrm_real.chmod(0o644)

    ap_real = nvmtl_dir / "app-profiles.conf"
    ap_real.write_text(_default_app_profiles_text(), encoding="utf-8")
    ap_real.chmod(0o644)

    # /Library/GPUBundles symlinks pointing into fake root's PhxGPU
    gpubundles = base / common.GPUBUNDLES_DIR.lstrip("/")
    gpubundles.mkdir(parents=True, exist_ok=True)
    os.symlink(str(bundle_dir), str(gpubundles / "NVMTLDriver.bundle"))
    os.symlink(str(nvmtl_dir), str(gpubundles / "nvmtl"))

    # NMTrustList.kext + other 4 AuxKC kext bundles
    for bid, sys_kext_path in common.AUXKC_KEXT_PATHS.items():
        kdir = base / sys_kext_path.lstrip("/")
        (kdir / "Contents").mkdir(parents=True, exist_ok=True)
        if bid != "com.nullarc.NMTrustList":
            _write_plist(kdir / "Contents" / "Info.plist", {"CFBundleIdentifier": bid})

    trust_plist_path = base / (common.NMTRUST_LIST_KEXT + "/Contents/Info.plist").lstrip("/")
    trust_plist_path.write_text(common.render_trust_list_plist(hashes.values()), encoding="utf-8")

    # AuxiliaryKernelExtensions.kc placeholder
    auxkc_file = base / common.AUXKC_PATH.lstrip("/")
    auxkc_file.parent.mkdir(parents=True, exist_ok=True)
    auxkc_file.write_bytes(b"FAKE_AUXKC")

    # 4 LaunchDaemons + scripts
    for d in common.LEGACY_DAEMONS:
        pl = base / d["plist"].lstrip("/")
        _write_plist(pl, {"Label": d["label"], "ProgramArguments": [d["script"]], "RunAtLoad": True})
        sc = base / d["script"].lstrip("/")
        sc.parent.mkdir(parents=True, exist_ok=True)
        sc.write_text("#!/bin/bash\nexit 0\n", encoding="utf-8")
        sc.chmod(0o755)

    # /Users/Shared/gpu directory (empty = no active kill switches)
    (base / common.GPU_KILL_SWITCH_DIR.lstrip("/")).mkdir(parents=True, exist_ok=True)

    # Startup configs sealed to test boot-args
    boot_args = "alcid=11 phx780m=1 phx_uma_vram=2 -btleadv"
    boot_sha = common.sha256_text(boot_args)
    for cfg_sys in common.STARTUP_CONFIGS:
        cfg_p = base / cfg_sys.lstrip("/")
        cfg_p.parent.mkdir(parents=True, exist_ok=True)
        cfg_p.write_text(
            json.dumps({
                "version": 2,
                "expect_build": 36,
                "sealed_contract": {"boot_args_sha256": boot_sha},
            }, indent=2) + "\n",
            encoding="utf-8",
        )
        cfg_p.chmod(0o600)

    return {"hashes": hashes, "boot_args": boot_args, "boot_sha": boot_sha}


def make_mock_runner(
    root: pathlib.Path,
    *,
    boot_args: str = "alcid=11 phx780m=1 phx_uma_vram=2 -btleadv",
    fault_overrides: dict[str, int] | None = None,
    auxkc_missing: set[str] | None = None,
    codesign_fail_substr: str | None = None,
    ws_pid: int | None = 204,
    phx_build: int = 36,
    recorded_cmds: list[list[str]] | None = None,
) -> common.CommandRunner:
    faults = {k: 0 for k in common.FAULT_SYSCTLS}
    if fault_overrides:
        faults.update(fault_overrides)

    auxkc_rows = [
        ("com.luuumi.PhxAccel", "0.3", "/Library/Extensions/PhxAccel.kext"),
        ("com.nullarc.NMTrustList", "1.0.0", "/Library/Extensions/NMTrustList.kext"),
        ("com.apple.driver.AppleMobileDevice", "4.0", "/Library/Apple/System/Library/Extensions/AppleMobileDevice.kext"),
        ("com.highpoint-tech.kext.HighPointIOP", "4.4.5", "/Library/Extensions/HighPointIOP.kext"),
        ("com.highpoint-tech.kext.HighPointRR", "4.22.1", "/Library/Extensions/HighPointRR.kext"),
    ]
    if auxkc_missing:
        auxkc_rows = [r for r in auxkc_rows if r[0] not in auxkc_missing]

    def exec_fn(argv, _timeout):
        cmd = list(argv)
        if recorded_cmds is not None:
            recorded_cmds.append(cmd)
        prog = os.path.basename(cmd[0])

        if prog == "sw_vers":
            if "-productVersion" in cmd:
                return common.CmdResult(0, "26.7.2", "")
            return common.CmdResult(0, "25G332", "")
        if prog == "uname":
            if "-r" in cmd:
                return common.CmdResult(0, "25.6.0", "")
            if "-m" in cmd:
                return common.CmdResult(0, "x86_64", "")
            return common.CmdResult(0, "Darwin Kernel Version 25.6.0", "")
        if prog == "pgrep":
            if ws_pid is None:
                return common.CmdResult(1, "", "")
            return common.CmdResult(0, str(ws_pid), "")
        if prog == "nvram":
            return common.CmdResult(0, f"boot-args\t{boot_args}", "")
        if prog == "sysctl":
            oid = cmd[-1]
            if oid == "kern.bootargs":
                return common.CmdResult(0, boot_args, "")
            if oid in faults:
                return common.CmdResult(0, str(faults[oid]), "")
            if oid in common.TELEMETRY_SYSCTLS:
                return common.CmdResult(0, "1", "")
            return common.CmdResult(1, "", f"unknown oid {oid}")
        if prog == "ioreg":
            if "PhxBringup" in cmd:
                out = (
                    "+-o PhxBringup  <class PhxBringup>\n"
                    "    {\n"
                    f'      "phx-build" = {phx_build}\n'
                    '      "phx-boot-state" = 2\n'
                    '      "phx-startup" = 31\n'
                    '      "phx-stage" = "V2"\n'
                    '      "phx-vcn-fw-loaded" = Yes\n'
                    '      "phx-vcn-decodes" = 12\n'
                    '      "phx-vcn-encodes" = 4\n'
                    "    }\n"
                )
                return common.CmdResult(0, out, "")
            if "NMXAccel" in cmd:
                return common.CmdResult(0, '+-o NMXAccel\n  {\n  "IOClass" = "NMXAccel"\n  }\n', "")
            if "IOPlatformExpertDevice" in cmd:
                return common.CmdResult(
                    0,
                    '  "IOPlatformSerialNumber" = "C02FAKE12345"\n  "IOPlatformUUID" = "11111111-2222-3333-4444-555555555555"\n',
                    "",
                )
            return common.CmdResult(0, "", "")
        if prog == "kextstat":
            rows = [
                "   58    0 0xffffff8004246000 0x11000    0x11000    com.nullarc.NMTrust (1.0.0) E5E800F4-1D9D-3636-95B5-68C2C8EA5672 <1>",
                "   60    0 0xffffff8004270000 0x10000    0x10000    com.nullarc.SMCPhxSensor (1.0.0) F5883FC8-C8EC-348E-B2BC-789231283CB6 <1>",
                "   96    0 0xffffff8004280000 0x4b000    0x4b000    org.drip.PhxBringup (1.0.0) 3E5D54A9-5A72-314C-B3C8-2BE548F98256 <1>",
                "  154    0 0xffffff7f96dbc000 0x436c0    0x436c0    com.luuumi.PhxAccel (0.3) FD45A10D-C362-3610-B596-FAE5AD7A1C93 <1>",
            ]
            return common.CmdResult(0, "\n".join(rows), "")
        if prog == "kmutil":
            if "--help" in cmd:
                return common.CmdResult(
                    0,
                    "Usage: kmutil create [options]\n"
                    "  -a, --arch <arch>\n"
                    "  -n, --new <variant>\n"
                    "  --volume-root <path>\n"
                    "  --allow-missing-kdk\n"
                    "  --kernel <path>\n"
                    "  -B, --boot-path <path>\n"
                    "  -S, --system-path <path>\n"
                    "  --repository <path>\n"
                    "  --bundle-path <path>\n"
                    "  -A, --auxiliary-path <path>\n"
                    "  -z\n",
                    "",
                )
            if "inspect" in cmd:
                inspect_path = cmd[-1] if cmd else ""
                if inspect_path and os.path.isfile(inspect_path):
                    try:
                        content = pathlib.Path(inspect_path).read_text(encoding="utf-8")
                    except Exception:
                        content = ""
                    if content.startswith("#NULLARC-CANDIDATE"):
                        return common.CmdResult(0, content, "")
                lines = ["Extension Information:"] + [f"{b}\t{v}\t{p}" for b, v, p in auxkc_rows]
                return common.CmdResult(0, "\n".join(lines), "")
            if "create" in cmd:
                if "--help" in cmd:
                    return common.CmdResult(0, "kmutil create help", "")
                try:
                    cand = cmd[cmd.index("-A") + 1]
                except (ValueError, IndexError):
                    return common.CmdResult(2, "", "kmutil: missing -A")
                bundle_paths = [
                    cmd[i + 1] for i, tok in enumerate(cmd)
                    if tok == "--bundle-path" and i + 1 < len(cmd)
                ]
                id_by_name = {
                    "AppleMobileDevice.kext": "com.apple.driver.AppleMobileDevice",
                    "HighPointIOP.kext": "com.highpoint-tech.kext.HighPointIOP",
                    "HighPointRR.kext": "com.highpoint-tech.kext.HighPointRR",
                    "PhxAccel.kext": "com.luuumi.PhxAccel",
                    "NMTrustList.kext": "com.nullarc.NMTrustList",
                }
                rows_out = []
                for bp in bundle_paths:
                    bid = None
                    info = os.path.join(bp, "Contents", "Info.plist")
                    if os.path.isfile(info):
                        try:
                            with open(info, "rb") as fh:
                                bid = plistlib.load(fh).get("CFBundleIdentifier")
                        except Exception:
                            bid = None
                    if not bid:
                        bid = id_by_name.get(os.path.basename(bp), os.path.basename(bp))
                    base = os.path.basename(bp)
                    # kmutil records the path as given at build time (final bundle path).
                    rows_out.append(f"{bid}\t1.0.0\t{bp}")
                os.makedirs(os.path.dirname(cand) or ".", exist_ok=True)
                with open(cand, "w", encoding="utf-8") as fh:
                    fh.write("#NULLARC-CANDIDATE\n" + "\n".join(rows_out) + "\n")
                return common.CmdResult(0, "kmutil create ok", "")
        if prog == "codesign":
            if codesign_fail_substr and any(codesign_fail_substr in a for a in cmd):
                return common.CmdResult(1, "", "code object is not signed at all")
            return common.CmdResult(0, "", "")
        if prog == "plutil":
            # Actually lint plist via plistlib so offline tests catch broken XML
            try:
                with open(cmd[-1], "rb") as fh:
                    plistlib.load(fh)
                return common.CmdResult(0, f"{cmd[-1]}: OK", "")
            except Exception as exc:
                return common.CmdResult(1, "", str(exc))
        if prog == "bash" and "-n" in cmd:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=10)
            return common.CmdResult(proc.returncode, proc.stdout, proc.stderr)
        if prog == "launchctl":
            return common.CmdResult(0, "", "")
        return common.CmdResult(0, "", "")

    return common.CommandRunner(root=str(root), exec_fn=exec_fn)


def build_release_tree(release_dir: pathlib.Path, *, seed_tag: bytes = b"rel-v2") -> dict[str, str]:
    """Build a signed synthetic release directory with MANIFEST.json."""
    phxgpu = release_dir / "PhxGPU"
    bundle = phxgpu / "NVMTLDriver.bundle"
    nvmtl = phxgpu / "nvmtl"
    (bundle / "Contents" / "MacOS" / "air-runtime").mkdir(parents=True, exist_ok=True)
    nvmtl.mkdir(parents=True, exist_ok=True)
    _write_plist(bundle / "Contents" / "Info.plist", {
        "CFBundleIdentifier": "com.nullmoth.NVMTLDriver",
        "CFBundleExecutable": "NVMTLDriver",
    })

    manifest_files: dict[str, str] = {}
    cdhashes: dict[str, str] = {}
    for rel in list(common.CORE_TRUST_IMAGES) + list(common.OPTIONAL_TRUST_IMAGES):
        data, cd, _u = build_synthetic_macho(seed_tag + b":" + rel.encode("utf-8"))
        dst = phxgpu / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        dst.chmod(0o755)
        rel_key = f"PhxGPU/{rel}"
        manifest_files[rel_key] = common.sha256_file(str(dst))
        cdhashes[rel] = cd

    nvrm = nvmtl / "nvrm610.conf"
    nvrm.write_text(_default_nvrm610_text(), encoding="utf-8")
    manifest_files["PhxGPU/nvmtl/nvrm610.conf"] = common.sha256_file(str(nvrm))

    (release_dir / "MANIFEST.json").write_text(
        json.dumps({"version": "1.0.0", "files": manifest_files}, indent=2) + "\n",
        encoding="utf-8",
    )
    return cdhashes


# --------------------------------------------------------------------------- #
# Test Suite
# --------------------------------------------------------------------------- #

class TestNullArcCtl(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="test-nullarc-ctl-")
        self.tmp = pathlib.Path(self._tmp.name)
        self.root = self.tmp / "fakeroot"
        self.root.mkdir()
        self.fixture = build_fake_root(self.root)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    # ---- doctor tests ----

    def test_doctor_healthy_exit_0(self) -> None:
        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"])
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = cli.main(["doctor", "--root", str(self.root), "--json"], runner=runner)
        self.assertEqual(rc, 0)
        rep = json.loads(buf.getvalue())
        self.assertTrue(rep["healthy"])
        self.assertEqual(rep["counts"]["FAIL"], 0)
        self.assertEqual(rep["counts"]["WARN"], 0)
        self.assertEqual(rep["windowserver_pid"], 204)

    def test_doctor_detects_stale_and_missing_cdhash(self) -> None:
        # Inject one stale hash and drop one live hash
        trust_plist = self.root / (common.NMTRUST_LIST_KEXT + "/Contents/Info.plist").lstrip("/")
        existing = common.read_trust_list_cdhashes(str(trust_plist))
        mutated = existing[:-1] + ["deadbeef" * 5]
        trust_plist.write_text(common.render_trust_list_plist(mutated), encoding="utf-8")

        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"])
        rep = inspect_ops.run_doctor(runner)
        self.assertFalse(rep["healthy"])
        chk = {c["name"]: c for c in rep["checks"]}["nmtrust_list"]
        self.assertEqual(chk["status"], "FAIL")
        self.assertEqual(chk["details"]["stale_in_trust"], ["deadbeef" * 5])
        self.assertEqual(len(chk["details"]["missing_from_trust"]), 1)

    def test_doctor_detects_missing_auxkc_kext(self) -> None:
        runner = make_mock_runner(
            self.root,
            boot_args=self.fixture["boot_args"],
            auxkc_missing={"com.highpoint-tech.kext.HighPointRR"},
        )
        rep = inspect_ops.run_doctor(runner)
        self.assertFalse(rep["healthy"])
        chk = {c["name"]: c for c in rep["checks"]}["auxkc"]
        self.assertEqual(chk["status"], "FAIL")
        self.assertIn("com.highpoint-tech.kext.HighPointRR", chk["details"]["missing_required"])

    def test_doctor_detects_nonzero_fault_counter(self) -> None:
        runner = make_mock_runner(
            self.root,
            boot_args=self.fixture["boot_args"],
            fault_overrides={"debug.phx_hang_kills": 2},
        )
        rep = inspect_ops.run_doctor(runner)
        self.assertFalse(rep["healthy"])
        chk = {c["name"]: c for c in rep["checks"]}["fault_sysctls"]
        self.assertEqual(chk["status"], "FAIL")
        self.assertIn("debug.phx_hang_kills=2", chk["summary"])

    def test_doctor_detects_broken_nvrm610_hardlink_or_symlink(self) -> None:
        # Replace /Library/GPUBundles/nvmtl symlink with an independent directory + separate nvrm610.conf inode
        nvmtl_link = self.root / common.LIVE_NVMTL_SYMLINK.lstrip("/")
        nvmtl_link.unlink()
        nvmtl_link.mkdir()
        (nvmtl_link / "nvrm610.conf").write_text(_default_nvrm610_text(), encoding="utf-8")

        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"])
        rep = inspect_ops.run_doctor(runner)
        self.assertFalse(rep["healthy"])
        chk = {c["name"]: c for c in rep["checks"]}["nvrm610_conf"]
        self.assertEqual(chk["status"], "FAIL")
        self.assertFalse(chk["details"]["same_inode_via_gpubundles"])

    def test_doctor_detects_app_profiles_comment_over_7_words(self) -> None:
        ap = self.root / common.APP_PROFILES_CONF.lstrip("/")
        ap.write_text(
            "# This comment intentionally contains way more than seven words here\n"
            "profile relaxed surface_commit_wait=0\n"
            "app * relaxed\n",
            encoding="utf-8",
        )
        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"])
        rep = inspect_ops.run_doctor(runner)
        self.assertFalse(rep["healthy"])
        chk = {c["name"]: c for c in rep["checks"]}["app_profiles"]
        self.assertEqual(chk["status"], "FAIL")
        self.assertEqual(chk["details"]["long_comments"][0]["line"], 1)
        self.assertGreater(chk["details"]["long_comments"][0]["word_count"], 7)

    # ---- nvrm610.conf in-place write invariant ----

    def test_nvrm610_inplace_write_preserves_hardlink_inode(self) -> None:
        d = self.tmp / "nvrm_test"
        d.mkdir()
        f1 = d / "nvrm610.conf"
        f2 = d / "nvrm610.conf.hardlink"
        f1.write_text("NVMTL_COMPUTE_WAVE_SIZE=32\n", encoding="utf-8")
        os.link(str(f1), str(f2))
        ino_before = f1.stat().st_ino
        self.assertEqual(ino_before, f2.stat().st_ino)

        dry = common.write_nvrm610_inplace(str(f1), "NVMTL_COMPUTE_WAVE_SIZE=32\nNVMTL_VCNVT=1\n", dry_run=True)
        self.assertTrue(dry["dry_run"])
        self.assertNotIn("NVMTL_VCNVT", f1.read_text(encoding="utf-8"))

        res = common.write_nvrm610_inplace(str(f1), "NVMTL_COMPUTE_WAVE_SIZE=32\nNVMTL_VCNVT=1\n", dry_run=False)
        self.assertTrue(res["inode_preserved"])
        self.assertEqual(f1.stat().st_ino, ino_before)
        self.assertEqual(f2.stat().st_ino, ino_before)
        self.assertIn("NVMTL_VCNVT=1", f2.read_text(encoding="utf-8"))

    # ---- diag PII scrubbing ----

    def test_diag_scrubs_all_pii(self) -> None:
        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"])
        out_md = self.tmp / "diag.md"
        res = inspect_ops.run_diag(
            runner,
            out_path=str(out_md),
            extra_usernames=("alice_dev",),
            extra_hostnames=("Alice-MacBook-Pro.local",),
            extra_serials=("C02FAKE12345",),
        )
        self.assertTrue(out_md.is_file())
        md_text = out_md.read_text(encoding="utf-8")
        self.assertIn("NullArc Sanitized Diagnostic Bundle", md_text)
        self.assertNotIn("C02FAKE12345", md_text)
        self.assertNotIn("alice_dev", md_text)

        # Direct scrubber unit checks for all PII classes
        dirty = (
            "path=/Users/alice_dev/secret host=Alice-MacBook-Pro.local "
            "mac=aa:bb:cc:dd:ee:ff ip=192.168.1.42 email=alice@example.com "
            "IOPlatformSerialNumber=C02FAKE12345 user=alice_dev"
        )
        clean = inspect_ops.scrub_pii_text(
            dirty,
            usernames=("alice_dev",),
            hostnames=("Alice-MacBook-Pro.local",),
            serials=("C02FAKE12345",),
        )
        for token in ("alice_dev", "Alice-MacBook-Pro.local", "aa:bb:cc:dd:ee:ff", "192.168.1.42", "alice@example.com", "C02FAKE12345"):
            self.assertNotIn(token, clean)
        self.assertIn("/Users/<REDACTED_USER>", clean)
        self.assertIn("<REDACTED_MAC>", clean)
        self.assertIn("<REDACTED_SERIAL>", clean)
        self.assertIn("<REDACTED_HOST>", clean)
        self.assertEqual(res["format"], "markdown")

    # ---- ota-check drift detection ----

    def test_ota_check_healthy_and_drift(self) -> None:
        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"])
        ok_rep = inspect_ops.run_ota_check(runner)
        self.assertTrue(ok_rep["ota_ready"])

        # Simulate OTA wipe of PhxGPU bundle + boot-args seal drift
        shutil.rmtree(self.root / common.LIVE_BUNDLE_REAL.lstrip("/"))
        runner_drift = make_mock_runner(self.root, boot_args="alcid=11 phx780m=1")
        bad_rep = inspect_ops.run_ota_check(runner_drift)
        self.assertFalse(bad_rep["ota_ready"])
        by_name = {c["name"]: c["status"] for c in bad_rep["checks"]}
        self.assertEqual(by_name["phxgpu_symlinks"], "FAIL")
        self.assertEqual(by_name["boot_args_seal"], "FAIL")
        self.assertTrue(any("repatch" in s for s in bad_rep["recovery_steps"]))
        self.assertTrue(any("reseal" in s for s in bad_rep["recovery_steps"]))

    # ---- reseal dry-run vs apply ----

    def test_reseal_dry_run_vs_apply_preserves_mode_and_build36(self) -> None:
        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"])
        new_args = "alcid=11 phx780m=1 phx_uma_vram=2"
        want_sha = common.sha256_text(new_args)
        cfg_m2 = self.root / common.STARTUP_CONFIGS[0].lstrip("/")

        # Default CLI mode is --dry-run (zero mutations)
        dry_rep = mutate_ops.run_reseal(runner, boot_args=new_args, dry_run=True)
        self.assertTrue(dry_rep["dry_run"])
        self.assertEqual(dry_rep["boot_args_sha256"], want_sha)
        before_json = json.loads(cfg_m2.read_text(encoding="utf-8"))
        self.assertEqual(before_json["sealed_contract"]["boot_args_sha256"], self.fixture["boot_sha"])

        # Explicit --apply mutates atomically, keeps 0600, creates backup, preserves expect_build=36
        apply_rep = mutate_ops.run_reseal(runner, boot_args=new_args, dry_run=False)
        self.assertFalse(apply_rep["dry_run"])
        after_json = json.loads(cfg_m2.read_text(encoding="utf-8"))
        self.assertEqual(after_json["sealed_contract"]["boot_args_sha256"], want_sha)
        self.assertEqual(after_json["expect_build"], 36)
        self.assertEqual(stat.S_IMODE(cfg_m2.stat().st_mode), 0o600)
        self.assertTrue(pathlib.Path(str(cfg_m2) + ".bak-reseal").is_file())

    # ---- trust-sync with 5-kext guard ----

    def test_trust_sync_dry_run_and_apply_with_5kext_guard(self) -> None:
        cmds: list[list[str]] = []
        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"], recorded_cmds=cmds)

        # Inject a stale hash so trust-sync reports stale_removed
        trust_plist = self.root / (common.NMTRUST_LIST_KEXT + "/Contents/Info.plist").lstrip("/")
        old_hashes = common.read_trust_list_cdhashes(str(trust_plist))
        trust_plist.write_text(common.render_trust_list_plist(old_hashes + ["11223344" * 5]), encoding="utf-8")

        dry = mutate_ops.run_trust_sync(runner, dry_run=True)
        self.assertTrue(dry["dry_run"])
        self.assertEqual(dry["stale_removed"], ["11223344" * 5])
        self.assertEqual(len(dry["cdhashes"]), len(set(self.fixture["hashes"].values())))
        # Dry run must not invoke kmutil create
        self.assertFalse(any("create" in c for c in cmds))

        applied = mutate_ops.run_trust_sync(runner, dry_run=False)
        self.assertTrue(applied["applied"])
        new_hashes = common.read_trust_list_cdhashes(str(trust_plist))
        self.assertNotIn("11223344" * 5, new_hashes)
        self.assertEqual(set(new_hashes), set(self.fixture["hashes"].values()))
        km_creates = [c for c in cmds if os.path.basename(c[0]) == "kmutil" and "create" in c and "--help" not in c]
        self.assertEqual(len(km_creates), 1)
        for short_name in common.REQUIRED_AUXKC_SHORT_NAMES:
            self.assertTrue(any(short_name in tok for tok in km_creates[0]), f"missing {short_name} in kmutil create")

        # Removing one required kext on disk must fail closed
        shutil.rmtree(self.root / common.AUXKC_KEXT_PATHS["com.highpoint-tech.kext.HighPointIOP"].lstrip("/"))
        with self.assertRaises(common.OpsError):
            mutate_ops.run_trust_sync(runner, dry_run=True)

    # ---- atomic swap & rollback using real renamex_np(RENAME_SWAP) ----

    @unittest.skipUnless(sys.platform == "darwin", "renamex_np(RENAME_SWAP) is macOS-specific")
    def test_swap_and_rollback_real_renamex_np(self) -> None:
        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"])
        live_bundle = self.root / common.LIVE_BUNDLE_REAL.lstrip("/")
        live_vcn = self.root / (common.LIVE_NVMTL_REAL + "/libphxvcnvt.dylib").lstrip("/")
        old_bundle_ino = live_bundle.stat().st_ino
        old_vcn_ino = live_vcn.stat().st_ino
        old_vcn_bytes = live_vcn.read_bytes()

        # Prepare staged bundle + dylib with distinct content and allow-listed CDHashes
        stage_dir = self.tmp / "staged"
        staged_bundle = stage_dir / "NVMTLDriver.bundle"
        shutil.copytree(live_bundle, staged_bundle)
        new_drv_bytes, new_drv_cd, _ = build_synthetic_macho(b"new-nvmtl-driver-v2")
        (staged_bundle / "Contents" / "MacOS" / "NVMTLDriver").write_bytes(new_drv_bytes)

        staged_vcn = stage_dir / "libphxvcnvt.dylib"
        new_vcn_bytes, new_vcn_cd, _ = build_synthetic_macho(b"new-phxvcnvt-v2")
        staged_vcn.write_bytes(new_vcn_bytes)

        # Refused when staged CDHashes are not yet in NMTrustList.kext
        backup_dir = self.tmp / "swap-backup"
        with self.assertRaises(common.OpsError):
            mutate_ops.run_swap(
                runner,
                bundle=str(staged_bundle),
                dylibs=[str(staged_vcn)],
                backup_dir=str(backup_dir),
                dry_run=True,
            )

        # Allow-list the new hashes (or pass allow_unlisted_cdhash) and verify dry-run leaves live untouched
        dry_swap = mutate_ops.run_swap(
            runner,
            bundle=str(staged_bundle),
            dylibs=[str(staged_vcn)],
            backup_dir=str(backup_dir),
            dry_run=True,
            allow_unlisted_cdhash=True,
        )
        self.assertTrue(dry_swap["dry_run"])
        self.assertEqual(live_bundle.stat().st_ino, old_bundle_ino)
        self.assertFalse(backup_dir.exists())

        # Apply real renamex_np(RENAME_SWAP)
        app_swap = mutate_ops.run_swap(
            runner,
            bundle=str(staged_bundle),
            dylibs=[str(staged_vcn)],
            backup_dir=str(backup_dir),
            dry_run=False,
            allow_unlisted_cdhash=True,
        )
        self.assertFalse(app_swap["dry_run"])
        self.assertTrue(app_swap["postflight"]["ok"])
        self.assertNotEqual(live_bundle.stat().st_ino, old_bundle_ino)
        self.assertNotEqual(live_vcn.stat().st_ino, old_vcn_ino)
        self.assertEqual((live_bundle / "Contents" / "MacOS" / "NVMTLDriver").read_bytes(), new_drv_bytes)
        self.assertEqual(live_vcn.read_bytes(), new_vcn_bytes)
        self.assertTrue((backup_dir / "swap-manifest.json").is_file())

        # Rollback using real renamex_np(RENAME_SWAP)
        rb = mutate_ops.run_rollback(runner, backup_dir=str(backup_dir), dry_run=False)
        self.assertTrue(rb["postflight"]["ok"])
        self.assertEqual(live_vcn.read_bytes(), old_vcn_bytes)
        self.assertNotEqual((live_bundle / "Contents" / "MacOS" / "NVMTLDriver").read_bytes(), new_drv_bytes)

    # ---- OCLP-style unpatch, repatch, and verified tarball install ----

    def test_unpatch_dry_run_and_apply(self) -> None:
        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"])
        bak = self.tmp / "ota-backup"

        dry = lifecycle_ops.run_unpatch(runner, backup_dir=str(bak), park_kill_switches=True, dry_run=True)
        self.assertTrue(dry["dry_run"])
        self.assertFalse(bak.exists())
        self.assertFalse((self.root / "Users/Shared/gpu/phx-off").exists())

        app = lifecycle_ops.run_unpatch(runner, backup_dir=str(bak), park_kill_switches=True, dry_run=False)
        self.assertTrue(app["applied"])
        self.assertTrue((bak / "unpatch-manifest.json").is_file())
        self.assertTrue((bak / "PhxGPU" / "NVMTLDriver.bundle").is_dir())
        self.assertTrue((bak / "Extensions" / "NMTrustList.kext").is_dir())
        self.assertTrue((bak / "LaunchDaemons" / "local.phxv2startup.plist").is_file())
        self.assertTrue((self.root / "Users/Shared/gpu/phx-off").is_file())

    def test_repatch_restores_wiped_phxgpu_and_syncs_trust(self) -> None:
        # Simulate macOS OTA wiping PhxGPU tree
        shutil.rmtree(self.root / common.PHXGPU_ROOT.lstrip("/"))
        rel_dir = self.tmp / "release-v2"
        rel_hashes = build_release_tree(rel_dir, seed_tag=b"ota-repatch-v2")
        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"])

        # Dry-run must not recreate PhxGPU
        dry = lifecycle_ops.run_repatch(runner, release_dir=str(rel_dir), dry_run=True)
        self.assertTrue(dry["dry_run"])
        self.assertFalse((self.root / common.LIVE_BUNDLE_REAL.lstrip("/")).exists())

        # Apply restores PhxGPU, preserves/creates symlinks, syncs NMTrustList, reseals
        app = lifecycle_ops.run_repatch(runner, release_dir=str(rel_dir), dry_run=False)
        self.assertTrue(app["applied"])
        self.assertTrue((self.root / common.LIVE_BUNDLE_REAL.lstrip("/")).is_dir())
        trust_plist = self.root / (common.NMTRUST_LIST_KEXT + "/Contents/Info.plist").lstrip("/")
        got_hashes = set(common.read_trust_list_cdhashes(str(trust_plist)))
        self.assertEqual(got_hashes, set(rel_hashes.values()))

    def test_install_tarball_validates_manifest_and_codesign(self) -> None:
        rel_dir = self.tmp / "pkg-src" / "nullarc-release-1.0"
        build_release_tree(rel_dir, seed_tag=b"tarball-v1")
        tar_path = self.tmp / "nullarc-release-1.0.tar.gz"
        with tarfile.open(tar_path, "w:gz") as tf:
            tf.add(rel_dir, arcname="nullarc-release-1.0")

        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"])

        # Dry-run succeeds with MANIFEST verification and zero mutations
        dry = lifecycle_ops.run_install(runner, release_tarball=str(tar_path), dry_run=True)
        self.assertTrue(dry["dry_run"])
        self.assertTrue(dry["manifest_check"]["present"])
        self.assertGreaterEqual(dry["manifest_check"]["verified_count"], 10)

        # Apply succeeds
        app = lifecycle_ops.run_install(runner, release_tarball=str(tar_path), dry_run=False)
        self.assertTrue(app["applied"])

        # Tampered file in tarball must fail closed on MANIFEST SHA-256 check
        (rel_dir / "PhxGPU" / "nvmtl" / "nvrm610.conf").write_text("TAMPERED=1\n", encoding="utf-8")
        bad_tar = self.tmp / "tampered.tar.gz"
        with tarfile.open(bad_tar, "w:gz") as tf:
            tf.add(rel_dir, arcname="nullarc-release-1.0")
        with self.assertRaises(common.OpsError):
            lifecycle_ops.run_install(runner, release_tarball=str(bad_tar), dry_run=True)

        # Codesign failure must fail closed
        bad_cs_runner = make_mock_runner(
            self.root,
            boot_args=self.fixture["boot_args"],
            codesign_fail_substr="NVMTLDriver.bundle",
        )
        with self.assertRaises(common.OpsError):
            lifecycle_ops.run_install(bad_cs_runner, release_tarball=str(tar_path), dry_run=True)

    # ---- 4-LaunchDaemon consolidation ----

    def test_daemon_consolidate_bash_n_and_conf_validation(self) -> None:
        cmds: list[list[str]] = []
        runner = make_mock_runner(self.root, boot_args=self.fixture["boot_args"], recorded_cmds=cmds)
        bak = self.tmp / "daemon-bak"

        # Seed legacy power-tune conf to test migration into local.nullarc.conf
        pt_conf = self.root / "Library/Preferences/local.nullarc.phx-power-tune.conf"
        pt_conf.parent.mkdir(parents=True, exist_ok=True)
        pt_conf.write_text("PM_CG=1\nCPPC_EPP=144\n", encoding="utf-8")

        dry = lifecycle_ops.run_daemon_consolidate(runner, backup_dir=str(bak), dry_run=True)
        self.assertTrue(dry["dry_run"])
        self.assertFalse((self.root / common.UNIFIED_DAEMON_PLIST.lstrip("/")).exists())
        self.assertIn("CPPC_EPP=144", dry["conf_preview"])

        # Validate unsafe EPP (<96) is rejected by schema validator
        bad_conf = lifecycle_ops.validate_unified_conf("CPPC_EPP=32\n")
        self.assertFalse(bad_conf["ok"])

        # Apply generates script, plist, conf, runs real `bash -n`, backs up 4 legacy plists
        app = lifecycle_ops.run_daemon_consolidate(runner, backup_dir=str(bak), dry_run=False)
        self.assertTrue(app["applied"])
        script_path = self.root / common.UNIFIED_DAEMON_SCRIPT.lstrip("/")
        plist_path = self.root / common.UNIFIED_DAEMON_PLIST.lstrip("/")
        conf_path = self.root / common.UNIFIED_CONF_PATH.lstrip("/")
        self.assertTrue(script_path.is_file())
        self.assertTrue(plist_path.is_file())
        self.assertTrue(conf_path.is_file())
        self.assertTrue((bak / "consolidate-manifest.json").is_file())
        for d in common.LEGACY_DAEMONS:
            self.assertTrue((bak / "plists" / os.path.basename(d["plist"])).is_file())

        # Explicit bash -n syntax verification on generated orchestrator script
        bn = subprocess.run(["/bin/bash", "-n", str(script_path)], capture_output=True, text=True, check=False)
        self.assertEqual(bn.returncode, 0, f"bash -n failed: {bn.stderr}")

        # Verify generated orchestrator preserves all kill-switches & pending guards
        script_text = script_path.read_text(encoding="utf-8")
        for marker in ("phx-off", "phxboot-off", "phxzc-off", "phxpm-off", "phxvcn-off",
                       "phxboot.pending", "phxzc.pending", "phxvcn.pending", "--boot-state", "--pm-ready"):
            self.assertIn(marker, script_text)

        # Doctor should also accept consolidated unified daemon cleanly
        doc_rep = inspect_ops.run_doctor(runner)
        ld_chk = {c["name"]: c for c in doc_rep["checks"]}["launchdaemons"]
        self.assertEqual(ld_chk["status"], "PASS")
        self.assertTrue(ld_chk["details"]["unified_daemon_installed"])

    def test_cli_mutating_subcommands_default_to_dry_run(self) -> None:
        """Verify CLI parser defaults to dry-run (apply=False) for every mutating subcommand."""
        parser = cli.build_parser()
        cases = [
            ["reseal"],
            ["trust-sync"],
            ["swap", "--bundle", "/tmp/b", "--backup-dir", "/tmp/bak"],
            ["rollback", "--backup-dir", "/tmp/bak"],
            ["unpatch", "--backup-dir", "/tmp/bak"],
            ["repatch", "--release-dir", "/tmp/rel"],
            ["install", "--release-tarball", "/tmp/rel.tar.gz"],
            ["daemon-consolidate"],
        ]
        for argv in cases:
            ns = parser.parse_args(argv)
            self.assertFalse(ns.apply, f"{argv[0]} must default to --dry-run (apply=False)")
            ns_apply = parser.parse_args(argv + ["--apply"])
            self.assertTrue(ns_apply.apply, f"{argv[0]} --apply must set apply=True")


if __name__ == "__main__":
    unittest.main(verbosity=2)
