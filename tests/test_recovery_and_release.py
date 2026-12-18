#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Comprehensive offline unit tests for recovery-rescue.sh, build_release_bundle.py,
and documentation hygiene (docs/HCL.md, docs/MACOS-VERSION-RESILIENCE.md).

100% offline: operates strictly inside TemporaryDirectory fake volumes and stage dirs.
Never touches live EFI, AuxKC, NMTrustList, NVRAM, or system paths.
"""

from __future__ import annotations

import base64
import gzip
import hashlib
import io
import json
import os
import pathlib
import plistlib
import re
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
TOOLS_DIR = REPO_ROOT / "tools"
DOCS_DIR = REPO_ROOT / "docs"
RESCUE_SCRIPT = TOOLS_DIR / "recovery-rescue.sh"
BUNDLER_SCRIPT = TOOLS_DIR / "build_release_bundle.py"

sys.path.insert(0, str(TOOLS_DIR))
import build_release_bundle as brb  # noqa: E402


# ---------------------------------------------------------------------------
# Synthetic Mach-O builder (pure Python: LC_UUID + LC_CODE_SIGNATURE SuperBlob)
# ---------------------------------------------------------------------------
def build_fake_macho(
    seed: bytes,
    *,
    uuid_bytes: bytes | None = None,
    include_signature: bool = True,
    hash_type: int = 2,
) -> tuple[bytes, str | None, str | None]:
    """Build a minimal 64-bit little-endian Mach-O binary with optional LC_UUID and
    LC_CODE_SIGNATURE (Embedded SuperBlob -> CodeDirectory).

    Returns (binary_bytes, uuid_str, expected_cdhash20_hex).
    """
    if uuid_bytes is None:
        uuid_bytes = hashlib.sha256(b"uuid:" + seed).digest()[:16]
    hx = uuid_bytes.hex().upper()
    uuid_str = f"{hx[0:8]}-{hx[8:12]}-{hx[12:16]}-{hx[16:20]}-{hx[20:32]}"

    # LC_UUID command: cmd (4B), cmdsize=24 (4B), uuid (16B)
    lc_uuid = struct.pack("<II", brb.LC_UUID, 24) + uuid_bytes

    cmds = [lc_uuid]
    payload = b"NULLARC_TEST_MACH_O_PAYLOAD:" + seed
    sig_blob = b""
    expected_cdhash20: str | None = None

    if include_signature:
        # Build minimal 64-byte CodeDirectory blob with hashType at offset 37
        cd_body = bytearray(64)
        struct.pack_into(">II", cd_body, 0, brb.CSMAGIC_CODEDIRECTORY, len(cd_body))
        struct.pack_into(">I", cd_body, 8, 0x20400)  # version
        cd_body[36] = 32 if hash_type == 2 else 20  # hashSize
        cd_body[37] = hash_type  # hashType: 2=SHA-256, 1=SHA-1
        # Mix seed into trailing bytes so distinct binaries produce distinct CDHashes
        seed_hash = hashlib.sha256(b"cd:" + seed).digest()
        cd_body[40:64] = seed_hash[:24]
        cd_bytes = bytes(cd_body)

        if hash_type == 1:
            expected_cdhash20 = hashlib.sha1(cd_bytes).digest()[:20].hex()
        else:
            expected_cdhash20 = hashlib.sha256(cd_bytes).digest()[:20].hex()

        # SuperBlob header (12B) + 1 BlobIndex (8B) + CodeDirectory
        cd_offset = 20
        sb_len = cd_offset + len(cd_bytes)
        sig_blob = (
            struct.pack(">III", brb.CSMAGIC_EMBEDDED_SIGNATURE, sb_len, 1)
            + struct.pack(">II", brb.CSSLOT_CODEDIRECTORY, cd_offset)
            + cd_bytes
        )

        # Calculate exact offset of signature blob after header + load commands + payload
        # mach_header_64 (32B) + lc_uuid (24B) + lc_codesig (16B) + payload
        data_off = 32 + 24 + 16 + len(payload)
        lc_sig = struct.pack("<IIII", brb.LC_CODE_SIGNATURE, 16, data_off, len(sig_blob))
        cmds.append(lc_sig)

    cmds_bytes = b"".join(cmds)
    header = struct.pack(
        "<IIIIIIII",
        0xFEEDFACF,  # MH_MAGIC_64
        0x01000007,  # CPU_TYPE_X86_64
        3,           # CPU_SUBTYPE_X86_64_ALL
        6,           # MH_DYLIB
        len(cmds),
        len(cmds_bytes),
        0,
        0,
    )
    return header + cmds_bytes + payload + sig_blob, uuid_str, expected_cdhash20


def write_nmtrustlist_plist(plist_path: pathlib.Path, cdhashes: list[str]) -> None:
    plist_path.parent.mkdir(parents=True, exist_ok=True)
    payload = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleIdentifier": "com.nullarc.NMTrustList",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "NMTrustList",
        "CFBundlePackageType": "KEXT",
        "CFBundleShortVersionString": "1.0.0",
        "CFBundleVersion": "1.0.0",
        "IOKitPersonalities": {
            "NMTrustList": {
                "CFBundleIdentifier": "com.apple.kpi.iokit",
                "IOClass": "IOService",
                "IOMatchCategory": "NMTrustList",
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
                "NMTrustList": True,
                "NMTrustCDHashes": [bytes.fromhex(h) for h in sorted(set(cdhashes))],
            }
        },
        "OSBundleRequired": "Root",
    }
    plist_path.write_bytes(plistlib.dumps(payload, fmt=plistlib.FMT_XML))


def create_minimal_plist(path: pathlib.Path, bundle_id: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    data = {
        "CFBundleIdentifier": bundle_id,
        "CFBundleVersion": "1.0.0",
        "CFBundleShortVersionString": "1.0.0",
    }
    path.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_XML))


def build_valid_stage_dir(
    stage_dir: pathlib.Path,
    *,
    include_optional_air_nir: bool = True,
    unsigned_rel: str | None = None,
    drop_trust_hash_for: str | None = None,
    extra_stale_hash: str | None = None,
) -> dict[str, tuple[str | None, str | None]]:
    """Populate a complete synthetic release stage directory.

    Returns mapping rel_path -> (uuid, cdhash20) for every Mach-O written.
    """
    macho_meta: dict[str, tuple[str | None, str | None]] = {}

    # 1. Kext plists & binaries
    create_minimal_plist(
        stage_dir / "EFI/OC/Kexts/PhxBringup.kext/Contents/Info.plist",
        "org.drip.PhxBringup",
    )
    create_minimal_plist(
        stage_dir / "EFI/OC/Kexts/NMTrust.kext/Contents/Info.plist",
        "com.nullarc.NMTrust",
    )
    create_minimal_plist(
        stage_dir / "Library/Extensions/PhxAccel.kext/Contents/Info.plist",
        "com.luuumi.PhxAccel",
    )

    kext_bins = [
        "EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/PhxBringup",
        "EFI/OC/Kexts/NMTrust.kext/Contents/MacOS/NMTrust",
        "Library/Extensions/PhxAccel.kext/Contents/MacOS/PhxAccel",
    ]
    for rel in kext_bins:
        raw, u, cd = build_fake_macho(
            rel.encode("utf-8"),
            include_signature=(rel != unsigned_rel),
        )
        p = stage_dir / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(raw)
        p.chmod(0o755)
        macho_meta[rel] = (u, cd)

    # 2. Trust-listed GPU binaries
    trust_list = list(brb.CORE_TRUST_IMAGES)
    if include_optional_air_nir:
        trust_list.extend(brb.OPTIONAL_TRUST_IMAGES)

    trust_cdhashes: list[str] = []
    for rel in trust_list:
        raw, u, cd = build_fake_macho(
            rel.encode("utf-8"),
            include_signature=(rel != unsigned_rel),
        )
        p = stage_dir / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(raw)
        p.chmod(0o755)
        macho_meta[rel] = (u, cd)
        if cd is not None and rel != drop_trust_hash_for:
            trust_cdhashes.append(cd)

    if extra_stale_hash is not None:
        trust_cdhashes.append(extra_stale_hash)

    write_nmtrustlist_plist(
        stage_dir / "Library/Extensions/NMTrustList.kext/Contents/Info.plist",
        trust_cdhashes,
    )

    # 3. Support files + internal relative symlink
    create_minimal_plist(
        stage_dir / "PhxGPU/NVMTLDriver.bundle/Contents/Info.plist",
        "com.nullarc.NVMTLDriver",
    )
    (stage_dir / "PhxGPU/nvmtl/nvrm610.conf").write_text(
        "NVMTL_COMPUTE_WAVE_SIZE=32\nRADV_PERFTEST=cswave32\n"
        "NVMTL_ALLOW_NN=Preview,qlmanage,QuickLookUIService\n",
        encoding="utf-8",
    )
    (stage_dir / "PhxGPU/nvmtl/radeon_icd.json").write_text(
        json.dumps({"file_format_version": "1.0.0", "ICD": {"library_path": "./libvulkan_radeon.dylib"}})
        + "\n",
        encoding="utf-8",
    )
    os.symlink("libvulkan.1.4.362.dylib", stage_dir / "PhxGPU/nvmtl/libvulkan.1.dylib")

    (stage_dir / "LICENSE").write_text("PolyForm Noncommercial 1.0.0 / MIT\n", encoding="utf-8")
    (stage_dir / "THIRD_PARTY_NOTICES.md").write_text("# Third Party Notices\n", encoding="utf-8")

    return macho_meta


# ---------------------------------------------------------------------------
# 1. Tests for tools/recovery-rescue.sh
# ---------------------------------------------------------------------------
class TestRecoveryRescueScript(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="nullarc-rescue-test-")
        self.root = pathlib.Path(self.tmp.name)
        self.volumes = self.root / "Volumes"
        self.fake_mac = self.volumes / "TestMac"
        self.fake_mac.mkdir(parents=True)

        # Standard macOS dirs on fake volume
        (self.fake_mac / "Users/Shared/gpu").mkdir(parents=True)
        (self.fake_mac / "Library/LaunchDaemons").mkdir(parents=True)
        (self.fake_mac / "Library/Extensions").mkdir(parents=True)
        (self.fake_mac / "Library/KernelCollections").mkdir(parents=True)
        (self.fake_mac / "private/var/db").mkdir(parents=True)
        (self.fake_mac / "var/db").mkdir(parents=True)
        phxgpu = (
            self.fake_mac
            / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
        )
        (phxgpu / "NVMTLDriver.bundle/Contents/MacOS").mkdir(parents=True)
        (phxgpu / "nvmtl").mkdir(parents=True)

        # Live target files (to verify dry-run does not alter them, apply replaces them)
        (phxgpu / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver").write_bytes(b"LIVE_BROKEN_NVMTL")
        (phxgpu / "nvmtl/libphxvcnvt.dylib").write_bytes(b"LIVE_BROKEN_VCNVT")
        (phxgpu / "nvmtl/libnullarc_air_nir.dylib").write_bytes(b"LIVE_BROKEN_AIR_NIR")
        (self.fake_mac / "Library/Extensions/NMTrustList.kext/Contents").mkdir(parents=True)
        (self.fake_mac / "Library/Extensions/NMTrustList.kext/Contents/Info.plist").write_text(
            "LIVE_BROKEN_TRUSTLIST", encoding="utf-8"
        )
        (self.fake_mac / "Library/KernelCollections/AuxiliaryKernelExtensions.kc").write_bytes(
            b"LIVE_BROKEN_AUXKC"
        )

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _run_rescue(
        self,
        args: list[str],
        *,
        extra_env: dict[str, str] | None = None,
        shell: str = "/bin/sh",
    ) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env["NULLARC_VOLUMES_ROOT"] = str(self.volumes)
        if extra_env:
            env.update(extra_env)
        return subprocess.run(
            [shell, str(RESCUE_SCRIPT), *args],
            capture_output=True,
            text=True,
            env=env,
            timeout=30,
        )

    def test_syntax_check_sh_and_bash(self) -> None:
        for shell in ("/bin/sh", "/bin/bash"):
            res = subprocess.run([shell, "-n", str(RESCUE_SCRIPT)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"{shell} -n failed: {res.stderr}")

    def test_zero_python_or_network_dependencies(self) -> None:
        text = RESCUE_SCRIPT.read_text(encoding="utf-8")
        # Strip comment lines before checking commands
        code = "\n".join(ln for ln in text.splitlines() if not ln.lstrip().startswith("#"))
        for forbidden in ("python3", "python ", "curl ", "wget ", "brew "):
            self.assertNotIn(forbidden, code, f"recovery-rescue.sh must not invoke {forbidden!r}")

    def test_safe_mode_dry_run_default_makes_zero_mutations(self) -> None:
        ld_dir = self.fake_mac / "Library/LaunchDaemons"
        plist_names = [
            "local.nullarc.phx-zerocopy.plist",
            "local.nullarc.phx-power-tune.plist",
            "local.nullarc.phx-vcn.plist",
            "local.phxv2startup.plist",
            "com.apple.unrelated.plist",
        ]
        for name in plist_names:
            (ld_dir / name).write_text("<plist/>", encoding="utf-8")
        pending = self.fake_mac / "var/db/phxvcn.pending"
        pending.write_text("1", encoding="utf-8")

        # Note: omitting --dry-run tests that --dry-run is strictly the default!
        res = self._run_rescue(["--safe-mode", "--volume", str(self.fake_mac)])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("DRY-RUN", res.stdout)

        # Verify ZERO kill switches were created and ZERO daemons were touched
        gpu_dir = self.fake_mac / "Users/Shared/gpu"
        self.assertEqual(list(gpu_dir.iterdir()), [])
        for name in plist_names:
            self.assertTrue((ld_dir / name).is_file())
            self.assertFalse((ld_dir / f"{name}.disabled-rescue").exists())
        self.assertTrue(pending.is_file())

    def test_safe_mode_apply_writes_all_kill_switches_and_disables_daemons(self) -> None:
        ld_dir = self.fake_mac / "Library/LaunchDaemons"
        nullarc_plists = [
            "local.nullarc.phx-zerocopy.plist",
            "local.nullarc.phx-power-tune.plist",
            "local.nullarc.phx-vcn.plist",
            "local.nullarc.phx-m2-rearm.plist",
            "local.phxv2startup.plist",
        ]
        for name in nullarc_plists:
            (ld_dir / name).write_text("<plist/>", encoding="utf-8")
        unrelated = ld_dir / "com.apple.unrelated.plist"
        unrelated.write_text("<plist/>", encoding="utf-8")
        pending = self.fake_mac / "var/db/phxgfxoff.pending"
        pending.write_text("pending", encoding="utf-8")

        res = self._run_rescue(["--safe-mode", "--volume", str(self.fake_mac), "--apply"])
        self.assertEqual(res.returncode, 0, res.stderr)

        required_switches = [
            "phxzc-off",
            "phxzc-async-off",
            "phxhwcursor-off",
            "phxpm-off",
            "phxvcn-off",
            "phxvcn-gpuvm-off",
            "phxgfxoff-off",
            "phx-off",
        ]
        gpu_dir = self.fake_mac / "Users/Shared/gpu"
        for sw in required_switches:
            self.assertTrue((gpu_dir / sw).is_file(), f"missing kill switch {sw}")

        for name in nullarc_plists:
            self.assertFalse((ld_dir / name).exists(), f"{name} should be disabled")
            self.assertTrue((ld_dir / f"{name}.disabled-rescue").is_file())
        # Unrelated daemon must remain untouched
        self.assertTrue(unrelated.is_file())
        # Pending loop marker cleared
        self.assertFalse(pending.exists())

    def test_auto_detect_volume_with_spaces_in_name(self) -> None:
        mac_hd = self.volumes / "Macintosh HD - Data"
        (mac_hd / "Users/Shared/gpu").mkdir(parents=True)
        (mac_hd / "Library/LaunchDaemons").mkdir(parents=True)

        res = self._run_rescue(["--safe-mode", "--apply"])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("Macintosh HD - Data", res.stdout)
        self.assertTrue((mac_hd / "Users/Shared/gpu/phxzc-off").is_file())

    def _populate_backup_snapshot(self, snap: pathlib.Path, tag: bytes) -> None:
        (snap / "PhxGPU/NVMTLDriver.bundle/Contents/MacOS").mkdir(parents=True)
        (snap / "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver").write_bytes(b"NVMTL_" + tag)
        (snap / "PhxGPU/nvmtl").mkdir(parents=True)
        (snap / "PhxGPU/nvmtl/libphxvcnvt.dylib").write_bytes(b"VCNVT_" + tag)
        (snap / "PhxGPU/nvmtl/libnullarc_air_nir.dylib").write_bytes(b"AIRNIR_" + tag)
        (snap / "Library/Extensions/NMTrustList.kext/Contents").mkdir(parents=True)
        (snap / "Library/Extensions/NMTrustList.kext/Contents/Info.plist").write_bytes(b"TLIST_" + tag)
        (snap / "Library/KernelCollections").mkdir(parents=True)
        (snap / "Library/KernelCollections/AuxiliaryKernelExtensions.kc").write_bytes(b"AUXKC_" + tag)

    def test_restore_backup_auto_discovers_latest_snapshot_dry_run_and_apply(self) -> None:
        db = self.fake_mac / "private/var/db"
        self._populate_backup_snapshot(db / "nullarc-20261201-100000", b"OLD")
        self._populate_backup_snapshot(db / "nullarc-20261215-220000", b"NEWEST")

        phxgpu = (
            self.fake_mac
            / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
        )

        # Dry-run first: zero mutations
        res_dry = self._run_rescue(["--restore-backup", "--volume", str(self.fake_mac)])
        self.assertEqual(res_dry.returncode, 0, res_dry.stderr)
        self.assertIn("nullarc-20261215-220000", res_dry.stdout)
        self.assertEqual(
            (phxgpu / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver").read_bytes(),
            b"LIVE_BROKEN_NVMTL",
        )

        # Apply: restores all 5 artifacts from latest snapshot
        res_apply = self._run_rescue(["--restore-backup", "--volume", str(self.fake_mac), "--apply"])
        self.assertEqual(res_apply.returncode, 0, res_apply.stderr)
        self.assertEqual(
            (phxgpu / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver").read_bytes(),
            b"NVMTL_NEWEST",
        )
        self.assertEqual((phxgpu / "nvmtl/libphxvcnvt.dylib").read_bytes(), b"VCNVT_NEWEST")
        self.assertEqual(
            (phxgpu / "nvmtl/libnullarc_air_nir.dylib").read_bytes(),
            b"AIRNIR_NEWEST",
        )
        self.assertEqual(
            (self.fake_mac / "Library/Extensions/NMTrustList.kext/Contents/Info.plist").read_bytes(),
            b"TLIST_NEWEST",
        )
        self.assertEqual(
            (self.fake_mac / "Library/KernelCollections/AuxiliaryKernelExtensions.kc").read_bytes(),
            b"AUXKC_NEWEST",
        )

    def test_restore_backup_fails_closed_on_incomplete_or_empty_backup(self) -> None:
        bad_snap = self.fake_mac / "private/var/db/nullarc-20261218-000000"
        (bad_snap / "PhxGPU/NVMTLDriver.bundle/Contents").mkdir(parents=True)
        # Missing Contents/MacOS/NVMTLDriver!
        res = self._run_rescue(
            ["--restore-backup", "--volume", str(self.fake_mac), "--backup-dir", str(bad_snap), "--apply"]
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("incomplete", res.stderr)
        # Live target must remain untouched
        phxgpu = (
            self.fake_mac
            / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
        )
        self.assertEqual(
            (phxgpu / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver").read_bytes(),
            b"LIVE_BROKEN_NVMTL",
        )

    def test_restore_backup_refuses_restore_incomplete_marker(self) -> None:
        snap = self.fake_mac / "private/var/db/nullarc-20261218-010000"
        self._populate_backup_snapshot(snap, b"MARKED")
        (snap / "restore-incomplete").write_text("failed earlier\n", encoding="utf-8")

        res = self._run_rescue(
            ["--restore-backup", "--volume", str(self.fake_mac), "--backup-dir", str(snap), "--apply"]
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("restore-incomplete", res.stderr)

    def test_restore_efi_handles_spaces_in_volume_name_and_unmounts(self) -> None:
        # Mock EFI partition mounted at "/Volumes/NO NAME" (with space!)
        efi_mount = self.volumes / "NO NAME"
        (efi_mount / "EFI/OC/Kexts/PhxBringup.kext/Contents").mkdir(parents=True)
        (efi_mount / "EFI/OC/Kexts/PhxBringup.kext/Contents/Info.plist").write_text(
            "BROKEN_EFI_KEXT", encoding="utf-8"
        )
        (efi_mount / "EFI/OC/config.plist").write_text("BROKEN_EFI_PLIST", encoding="utf-8")

        # Backed-up EFI files
        efi_bak = self.root / "efi-backup"
        (efi_bak / "EFI/OC/Kexts/PhxBringup.kext/Contents").mkdir(parents=True)
        create_minimal_plist(
            efi_bak / "EFI/OC/Kexts/PhxBringup.kext/Contents/Info.plist",
            "org.drip.PhxBringup",
        )
        create_minimal_plist(efi_bak / "EFI/OC/config.plist", "org.opencore.config")

        # Create recording mock diskutil binary
        state_file = self.root / "diskutil_mounted"
        log_file = self.root / "diskutil.log"
        mock_diskutil = self.root / "mock-diskutil.sh"
        mock_diskutil.write_text(
            f"""#!/bin/sh
echo "$*" >> "{log_file}"
case "$1" in
    info)
        if [ -f "{state_file}" ]; then
            printf '   Device Identifier:        disk0s1\\n'
            printf '   Volume Name:              NO NAME\\n'
            printf '   Mount Point:              {efi_mount}\\n'
        else
            printf '   Device Identifier:        disk0s1\\n'
            printf '   Volume Name:              NO NAME\\n'
            printf '   Mount Point:              \\n'
        fi
        exit 0
        ;;
    mount)
        touch "{state_file}"
        echo "Volume NO NAME on $2 mounted"
        exit 0
        ;;
    unmount)
        rm -f "{state_file}"
        echo "Volume NO NAME on $2 unmounted"
        exit 0
        ;;
esac
exit 1
""",
            encoding="utf-8",
        )
        mock_diskutil.chmod(0o755)

        # 1. Dry-run: diskutil must NOT mount or modify EFI
        res_dry = self._run_rescue(
            ["--restore-efi", "disk0s1", "--efi-backup-dir", str(efi_bak)],
            extra_env={"NULLARC_DISKUTIL_BIN": str(mock_diskutil)},
        )
        self.assertEqual(res_dry.returncode, 0, res_dry.stderr)
        self.assertFalse(log_file.exists(), "dry-run must not call diskutil")
        self.assertEqual((efi_mount / "EFI/OC/config.plist").read_text(encoding="utf-8"), "BROKEN_EFI_PLIST")

        # 2. Apply: mounts, restores both kext and config.plist into "NO NAME", and unmounts cleanly
        res_apply = self._run_rescue(
            ["--restore-efi", "disk0s1", "--efi-backup-dir", str(efi_bak), "--apply"],
            extra_env={"NULLARC_DISKUTIL_BIN": str(mock_diskutil)},
        )
        self.assertEqual(res_apply.returncode, 0, res_apply.stderr)
        self.assertFalse(state_file.exists(), "EFI partition must be unmounted after restore")
        actions = log_file.read_text(encoding="utf-8").splitlines()
        self.assertIn("mount disk0s1", actions)
        self.assertIn("unmount disk0s1", actions)

        # Verify restored files match backup byte-for-byte
        self.assertEqual(
            (efi_mount / "EFI/OC/config.plist").read_bytes(),
            (efi_bak / "EFI/OC/config.plist").read_bytes(),
        )
        self.assertEqual(
            (efi_mount / "EFI/OC/Kexts/PhxBringup.kext/Contents/Info.plist").read_bytes(),
            (efi_bak / "EFI/OC/Kexts/PhxBringup.kext/Contents/Info.plist").read_bytes(),
        )

    def test_rejects_path_traversal_and_invalid_efi_disk(self) -> None:
        res1 = self._run_rescue(["--safe-mode", "--volume", "/Volumes/../etc"])
        self.assertNotEqual(res1.returncode, 0)
        res2 = self._run_rescue(["--restore-efi", "disk0s1;rm -rf /", "--backup-dir", str(self.root)])
        self.assertNotEqual(res2.returncode, 0)


# ---------------------------------------------------------------------------
# 2. Tests for tools/build_release_bundle.py
# ---------------------------------------------------------------------------
class TestBuildReleaseBundle(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="nullarc-release-test-")
        self.root = pathlib.Path(self.tmp.name)
        self.stage = self.root / "stage"
        self.out = self.root / "out"
        self.stage.mkdir()

    def tearDown(self) -> None:
        self.tmp.cleanup()

    @staticmethod
    def _ok_codesign(_path: str) -> tuple[bool, str]:
        return True, "valid on disk"

    def test_end_to_end_packaging_determinism_and_roundtrip(self) -> None:
        macho_meta = build_valid_stage_dir(self.stage, include_optional_air_nir=True)

        res1 = brb.build_release_bundle(
            version="v0.8.0",
            stage_dir=self.stage,
            out_dir=self.out / "run1",
            codesign_verifier=self._ok_codesign,
            git_commit="abc123456789",
        )
        res2 = brb.build_release_bundle(
            version="v0.8.0",
            stage_dir=self.stage,
            out_dir=self.out / "run2",
            codesign_verifier=self._ok_codesign,
            git_commit="abc123456789",
        )

        self.assertTrue(res1.verified_roundtrip)
        # Reproducible build: identical archive SHA-256 across two runs!
        self.assertEqual(res1.archive_sha256, res2.archive_sha256)
        self.assertEqual(
            pathlib.Path(res1.manifest_path).read_text(encoding="utf-8"),
            pathlib.Path(res2.manifest_path).read_text(encoding="utf-8"),
        )
        self.assertEqual(
            pathlib.Path(res1.sha256sums_path).read_text(encoding="utf-8"),
            pathlib.Path(res2.sha256sums_path).read_text(encoding="utf-8"),
        )

        # Verify expected artifact filename
        self.assertEqual(pathlib.Path(res1.archive_path).name, "nullarc-v0.8.0-macos26-x86_64.tar.gz")

        # Verify MANIFEST.txt & RELEASE_NOTES.md contain Mach-O UUIDs and CDHashes
        manifest_text = pathlib.Path(res1.manifest_path).read_text(encoding="utf-8")
        notes_text = pathlib.Path(res1.release_notes_path).read_text(encoding="utf-8")
        for rel, (u, cd) in macho_meta.items():
            assert u is not None and cd is not None
            self.assertIn(f"uuid={u}", manifest_text)
            self.assertIn(f"cdhash={cd}", manifest_text)
            self.assertIn(u, notes_text)
            self.assertIn(cd, notes_text)
        # 9 core + 1 optional libnullarc_air_nir.dylib = 10 unique CDHashes
        self.assertEqual(len(res1.trust_cdhashes), 10)
        self.assertIn("abc123456789", notes_text)

    def test_cli_with_mock_codesign_binary(self) -> None:
        build_valid_stage_dir(self.stage, include_optional_air_nir=False)
        mock_cs = self.root / "mock-codesign.sh"
        mock_cs.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
        mock_cs.chmod(0o755)

        proc = subprocess.run(
            [
                sys.executable,
                str(BUNDLER_SCRIPT),
                "--version",
                "v0.8.1-rc1",
                "--stage-dir",
                str(self.stage),
                "--out-dir",
                str(self.out),
                "--codesign-bin",
                str(mock_cs),
                "--git-commit",
                "deadbeef1234",
                "--json",
            ],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertEqual(data["version"], "v0.8.1-rc1")
        self.assertEqual(data["trust_cdhash_count"], 9)
        self.assertTrue(data["verified_roundtrip"])

    def test_fails_closed_on_missing_required_artifact(self) -> None:
        build_valid_stage_dir(self.stage)
        (self.stage / "PhxGPU/nvmtl/libphxvcnvt.dylib").unlink()
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.build_release_bundle(
                version="v0.8.0",
                stage_dir=self.stage,
                out_dir=self.out,
                codesign_verifier=self._ok_codesign,
            )
        self.assertIn("libphxvcnvt.dylib", str(ctx.exception))

    def test_fails_closed_on_missing_cdhash_in_nmtrustlist(self) -> None:
        build_valid_stage_dir(
            self.stage,
            drop_trust_hash_for="PhxGPU/nvmtl/libphxvcnvt.dylib",
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.build_release_bundle(
                version="v0.8.0",
                stage_dir=self.stage,
                out_dir=self.out,
                codesign_verifier=self._ok_codesign,
            )
        self.assertIn("missing from NMTrustList.kext", str(ctx.exception))
        self.assertIn("libphxvcnvt.dylib", str(ctx.exception))

    def test_fails_closed_on_stale_cdhash_in_nmtrustlist(self) -> None:
        stale = "aa" * 20
        build_valid_stage_dir(self.stage, extra_stale_hash=stale)
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.build_release_bundle(
                version="v0.8.0",
                stage_dir=self.stage,
                out_dir=self.out,
                codesign_verifier=self._ok_codesign,
            )
        self.assertIn("stale/unmatched in NMTrustList.kext", str(ctx.exception))
        self.assertIn(stale, str(ctx.exception))

    def test_fails_closed_on_unsigned_macho(self) -> None:
        build_valid_stage_dir(
            self.stage,
            unsigned_rel="PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.build_release_bundle(
                version="v0.8.0",
                stage_dir=self.stage,
                out_dir=self.out,
                codesign_verifier=self._ok_codesign,
            )
        self.assertIn("LC_CODE_SIGNATURE", str(ctx.exception))

    def test_fails_closed_on_codesign_verify_failure(self) -> None:
        build_valid_stage_dir(self.stage)

        def fail_nvmtl(path: str) -> tuple[bool, str]:
            if path.endswith("NVMTLDriver.bundle"):
                return False, "code object is not signed at all"
            return True, "ok"

        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.build_release_bundle(
                version="v0.8.0",
                stage_dir=self.stage,
                out_dir=self.out,
                codesign_verifier=fail_nvmtl,
            )
        self.assertIn("codesign --verify --deep --strict failed", str(ctx.exception))

    def test_roundtrip_tampering_detection(self) -> None:
        build_valid_stage_dir(self.stage)
        res = brb.build_release_bundle(
            version="v0.8.0",
            stage_dir=self.stage,
            out_dir=self.out,
            codesign_verifier=self._ok_codesign,
        )
        archive = pathlib.Path(res.archive_path)
        sums = pathlib.Path(res.sha256sums_path)
        manifest = pathlib.Path(res.manifest_path)
        top = "nullarc-v0.8.0-macos26-x86_64"

        # Case A: Tamper a file inside the tarball AND re-seal SHA256SUMS.txt, leaving MANIFEST.txt intact
        tampered_tar = self.out / "tampered.tar.gz"
        with tarfile.open(archive, "r:gz") as src_tf:
            with open(tampered_tar, "wb") as raw_fh:
                with gzip.GzipFile(filename="", mode="wb", fileobj=raw_fh, mtime=0) as gz:
                    with tarfile.open(fileobj=gz, mode="w", format=tarfile.USTAR_FORMAT) as dst_tf:
                        for m in src_tf.getmembers():
                            if m.isfile():
                                content = src_tf.extractfile(m).read()  # type: ignore[union-attr]
                                if m.name.endswith("nvrm610.conf"):
                                    content = content + b"\n# TAMPERED\n"
                                    m.size = len(content)
                                dst_tf.addfile(m, io.BytesIO(content))
                            else:
                                dst_tf.addfile(m)
        tampered_tar.replace(archive)

        # First: SHA256SUMS.txt immediately catches archive tampering
        with self.assertRaises(brb.ReleaseError) as ctx1:
            brb.verify_roundtrip_archive(archive, sums, manifest, top)
        self.assertIn("SHA256SUMS.txt mismatch", str(ctx1.exception))

        # Second: Even if attacker updates SHA256SUMS.txt, MANIFEST.txt catches inner file tampering!
        new_sums = (
            f"{brb.sha256_file(archive)}  {archive.name}\n"
            f"{brb.sha256_file(manifest)}  {manifest.name}\n"
            f"{brb.sha256_file(res.release_notes_path)}  RELEASE_NOTES.md\n"
        )
        sums.write_text(new_sums, encoding="utf-8")
        with self.assertRaises(brb.ReleaseError) as ctx2:
            brb.verify_roundtrip_archive(archive, sums, manifest, top)
        self.assertIn("nvrm610.conf", str(ctx2.exception))

    def test_rejects_invalid_version_and_out_dir_inside_stage_dir(self) -> None:
        build_valid_stage_dir(self.stage)
        with self.assertRaises(brb.ReleaseError):
            brb.build_release_bundle(
                version="0.8.0",  # missing leading 'v'
                stage_dir=self.stage,
                out_dir=self.out,
                codesign_verifier=self._ok_codesign,
            )
        with self.assertRaises(brb.ReleaseError):
            brb.build_release_bundle(
                version="v0.8.0",
                stage_dir=self.stage,
                out_dir=self.stage / "nested-out",
                codesign_verifier=self._ok_codesign,
            )


# ---------------------------------------------------------------------------
# 3. Documentation completeness & privacy/hygiene checks
# ---------------------------------------------------------------------------
class TestDocsHygieneAndCoverage(unittest.TestCase):
    def test_hcl_doc_structure_and_no_pii(self) -> None:
        hcl = (DOCS_DIR / "HCL.md").read_text(encoding="utf-8")
        for needle in (
            "ThinkBook 16 G6+ AHP",
            "0x1002:0x1900",
            "0x1002:0x15bf",
            "760M",
            "740M",
            "890M",
            "gfx1150",
            "Navi 31",
            "512 MiB",
            "2 GiB",
            "4 GiB",
            "recovery-rescue.sh",
        ):
            self.assertIn(needle, hcl, f"docs/HCL.md missing expected section/token: {needle}")
        # Must not leak user home paths
        self.assertIsNone(re.search(r"/Users/(?!Shared/)", hcl), "docs/HCL.md leaked a personal /Users/<name> path")

    def test_resilience_doc_audits_all_five_subsystems(self) -> None:
        doc = (DOCS_DIR / "MACOS-VERSION-RESILIENCE.md").read_text(encoding="utf-8")
        for needle in (
            "src/phxbringup/",
            "src/phxaccel/",
            "src/nmplugin/",
            "src/nmtrust/",
            "src/smcphx/",
            "tahoe_fwd.h",
            "OSMetaClass::getClassSize()",
            "VTRegisterVideoDecoderWithInfo",
            "_mac_file_check_library_validation",
            "rdmsr_carefully",
            "Darwin 25",
            "macOS 27",
        ):
            self.assertIn(needle, doc, f"docs/MACOS-VERSION-RESILIENCE.md missing: {needle}")
        self.assertIsNone(
            re.search(r"/Users/(?!Shared/)", doc),
            "docs/MACOS-VERSION-RESILIENCE.md leaked a personal /Users/<name> path",
        )


if __name__ == "__main__":
    unittest.main()
