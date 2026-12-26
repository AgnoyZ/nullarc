#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline regression tests for the NullArc v0.8.0 release pipeline upgrade.

Covers:
  - synthetic fixture CLI (--synthetic-fixture --dry-run / package determinism)
  - exact 9-CDHash NMTrustList.kext parity gate (missing / stale / duplicate / count override)
  - trust image coverage (unlisted Mach-O under PhxGPU/)
  - libnullarc_air_nir.dylib exact 6-symbol / 3-syslib ABI gate
  - libphxvcnvt.dylib exact 19-export gate + PhxVcnVideoDecoder.bundle decoder/encoder / zero-DRM gate
  - source invariants (kKextBuild=36, 11 SMC keys, phxfb_bl_gamma, Graphics ABI v2, TEX gate)
  - PCI ID match gate for staged PhxBringup.kext and PhxAccel.kext
  - SSDT-DYTC-50W.aml header/checksum gate and recovery/install static checks
  - MANIFEST schema (nullarc-release-manifest/2) validation and tamper rejection
  - tools/release/build_release.sh static checks + release docs hygiene

100% offline: synthetic Mach-O/SSDT fixtures in TemporaryDirectory only; zero live
system paths, zero root, zero GPU workloads, zero git tag / Release publication.
"""

from __future__ import annotations

import json
import pathlib
import plistlib
import re
import struct
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
TOOLS_DIR = REPO_ROOT / "tools"
DOCS_DIR = REPO_ROOT / "docs"
BUNDLER_SCRIPT = TOOLS_DIR / "build_release_bundle.py"
RELEASE_HELPER = TOOLS_DIR / "release" / "build_release.sh"

sys.path.insert(0, str(TOOLS_DIR))
import build_release_bundle as brb  # noqa: E402

PERSONAL_PATH_RE = re.compile(r"/Users/(?!Shared/)")
TOP_PREFIX = "nullarc-v0.8.0-macos26-x86_64"


def _run_cli(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, "-B", str(BUNDLER_SCRIPT), *args],
        cwd=str(REPO_ROOT),
        capture_output=True,
        text=True,
        timeout=60,
    )


def _codec_entry(codec: str) -> dict[str, object]:
    return {
        "CMClassID": "com.apple.videotoolbox.videodecoder",
        "CMClassImplementationID": f"org.nullarc.phxvcnvt.plugin.{codec}",
        "CMClassImplementationName": f"NullArc synthetic {codec}",
        "CMClassImplementationVersion": 1,
        "CMFactoryFunction": "PhxVcnVideoDecoder_CreateInstance",
        "CMMatchingInfo": {
            "VTCodecType": codec,
            "VTIsHardwareAccelerated": True,
            "VTRating": 1100,
        },
    }


class SyntheticStageTestCase(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="nullarc-v080-release-test-")
        self.root = pathlib.Path(self.tmp.name)
        self.stage = self.root / "stage"
        self.out = self.root / "out"
        self.stage.mkdir()
        self.meta = brb.build_synthetic_v080_stage(self.stage)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _build(self, **kwargs):
        kwargs.setdefault("version", "v0.8.0")
        kwargs.setdefault("stage_dir", self.stage)
        kwargs.setdefault("out_dir", self.out)
        kwargs.setdefault("codesign_verifier", brb.synthetic_codesign_verifier())
        kwargs.setdefault("git_commit", "abc123456789")
        return brb.build_release_bundle(**kwargs)


# ---------------------------------------------------------------------------
# 1. Synthetic fixture CLI
# ---------------------------------------------------------------------------
class TestSyntheticFixtureCLI(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="nullarc-v080-cli-test-")
        self.root = pathlib.Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_synthetic_fixture_dry_run_json(self) -> None:
        proc = _run_cli(
            "--synthetic-fixture",
            "--dry-run",
            "--json",
            "--git-commit",
            "feedface1234",
            "--expect-trust-cdhashes",
            "9",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertTrue(data["dry_run"])
        self.assertEqual(data["version"], "v0.8.0")
        self.assertEqual(data["kext_build"], 36)
        self.assertEqual(data["manifest_schema"], "nullarc-release-manifest/2")
        self.assertEqual(data["trust_cdhash_count"], 9)
        self.assertEqual(len(set(data["trust_cdhashes"])), 9)
        self.assertTrue(data["verified_roundtrip"])
        verification = data["verification"]
        self.assertEqual(verification["trust_image_count"], 11)
        self.assertEqual(len(verification["air_nir_exports"]), 6)
        self.assertEqual(len(verification["air_nir_system_libs"]), 3)
        self.assertEqual(len(verification["phxvcnvt_exports"]), 19)
        self.assertIn("_PhxVcnVtCreateInstance", verification["phxvcnvt_exports"])
        self.assertIn("_PhxVcnVtCreateEncoderInstance", verification["phxvcnvt_exports"])
        self.assertEqual(
            verification["video_bundle_codecs"], ["avc1", "avc3", "hvc1", "hev1", "av01"]
        )
        self.assertEqual(verification["video_bundle_encoder_codecs"], ["avc1", "hvc1"])
        self.assertEqual(verification["acpi_ssdt"], "extras/firebat-u6c/SSDT-DYTC-50W.aml")
        self.assertEqual(verification["recovery_script"], "tools/recovery-rescue.sh")
        self.assertEqual(verification["smc_key_count"], 11)
        self.assertTrue(verification["phxfb_bl_gamma"])
        self.assertIn("feedface1234", json.dumps(data))

    def test_dry_run_never_writes_out_dir(self) -> None:
        out_dir = self.root / "dry-out"
        proc = _run_cli(
            "--synthetic-fixture",
            "--dry-run",
            "--out-dir",
            str(out_dir),
            "--json",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertTrue(data["dry_run"])
        self.assertFalse(out_dir.exists(), "--dry-run must not create --out-dir")

    def test_synthetic_fixture_packages_deterministically(self) -> None:
        out1 = self.root / "out1"
        out2 = self.root / "out2"
        p1 = _run_cli(
            "--synthetic-fixture",
            "--out-dir",
            str(out1),
            "--git-commit",
            "abc123456789",
            "--json",
        )
        p2 = _run_cli(
            "--synthetic-fixture",
            "--out-dir",
            str(out2),
            "--git-commit",
            "abc123456789",
            "--json",
        )
        self.assertEqual(p1.returncode, 0, p1.stderr)
        self.assertEqual(p2.returncode, 0, p2.stderr)
        d1 = json.loads(p1.stdout)
        d2 = json.loads(p2.stdout)
        self.assertFalse(d1["dry_run"])
        self.assertEqual(d1["archive_sha256"], d2["archive_sha256"])

        archive = out1 / "nullarc-v0.8.0-macos26-x86_64.tar.gz"
        manifest = out1 / "MANIFEST.txt"
        sums = out1 / "SHA256SUMS.txt"
        notes = out1 / "RELEASE_NOTES.md"
        for path in (archive, manifest, sums, notes):
            self.assertTrue(path.is_file(), f"missing emitted artifact: {path.name}")

        manifest_text = manifest.read_text(encoding="utf-8")
        self.assertIn("# Schema: nullarc-release-manifest/2", manifest_text)
        self.assertIn("# Kext build: 36", manifest_text)
        self.assertIn("# NMTrustList unique CDHashes: 9", manifest_text)
        self.assertIn("# Trust images: 11", manifest_text)
        self.assertEqual(manifest_text, (out2 / "MANIFEST.txt").read_text(encoding="utf-8"))

        notes_text = notes.read_text(encoding="utf-8")
        self.assertIn("kKextBuild=36", notes_text)
        self.assertIn("9 unique CDHashes across 11 trust images", notes_text)
        self.assertIn("Graphics ABI v2", notes_text)
        self.assertIn("abc123456789", notes_text)

        rt = brb.verify_roundtrip_archive(
            archive,
            sums,
            manifest,
            TOP_PREFIX,
            expected_cdhashes=d1["trust_cdhashes"],
            expected_version="v0.8.0",
        )
        self.assertEqual(rt["verified_files"], d1["file_count"])
        self.assertEqual(rt["manifest_cdhashes"], 9)

    def test_cli_expect_trust_cdhashes_override_fails(self) -> None:
        proc = _run_cli(
            "--synthetic-fixture",
            "--dry-run",
            "--expect-trust-cdhashes",
            "10",
            "--json",
        )
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("CDHash count gate FAILED", proc.stderr)
        self.assertIn("expected exactly 10", proc.stderr)


# ---------------------------------------------------------------------------
# 2. Exact 9-CDHash NMTrustList gate
# ---------------------------------------------------------------------------
class TestTrustCdhashGate(SyntheticStageTestCase):
    def test_default_9_unique_over_11_trust_images_passes(self) -> None:
        res = self._build()
        self.assertEqual(len(res.trust_cdhashes), 9)
        self.assertEqual(len(set(res.trust_cdhashes)), 9)
        self.assertEqual(res.verification["trust_image_count"], 11)
        self.assertEqual(res.verification["trust_cdhash_count"], 9)

    def test_dry_run_with_real_stage_writes_nothing(self) -> None:
        res = self._build(dry_run=True)
        self.assertTrue(res.dry_run)
        self.assertEqual(res.archive_path, "nullarc-v0.8.0-macos26-x86_64.tar.gz")
        self.assertEqual(res.manifest_path, "MANIFEST.txt")
        self.assertFalse(self.out.exists(), "dry-run must not create out_dir")

    def test_count_gate_rejects_10_or_8(self) -> None:
        for expected in (10, 8):
            with self.subTest(expected=expected):
                with self.assertRaises(brb.ReleaseError) as ctx:
                    self._build(expected_trust_cdhashes=expected)
                self.assertIn("CDHash count gate FAILED", str(ctx.exception))
                self.assertIn(f"expected exactly {expected}", str(ctx.exception))

    def test_duplicate_cdhash_entry_fails(self) -> None:
        plist_path = self.stage / "Library/Extensions/NMTrustList.kext/Contents/Info.plist"
        hashes = brb.read_nmtrustlist_cdhashes(plist_path)
        brb.write_nmtrustlist_plist(plist_path, hashes + [hashes[0]], dedupe=False)
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("duplicate CDHash entries", str(ctx.exception))

    def test_missing_cdhash_fails(self) -> None:
        air_nir_cd = brb.parse_macho_info(self.stage / brb.AIR_NIR_DYLIB_REL).cdhash20
        self.assertIsNotNone(air_nir_cd)
        plist_path = self.stage / "Library/Extensions/NMTrustList.kext/Contents/Info.plist"
        hashes = [h for h in brb.read_nmtrustlist_cdhashes(plist_path) if h != air_nir_cd]
        brb.write_nmtrustlist_plist(plist_path, hashes)
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("missing from NMTrustList.kext", msg)
        self.assertIn("libnullarc_air_nir.dylib", msg)

    def test_missing_video_plugin_cdhash_fails(self) -> None:
        plugin_cd = brb.parse_macho_info(self.stage / brb.VIDEO_PLUGIN_BINARY).cdhash20
        self.assertIsNotNone(plugin_cd)
        plist_path = self.stage / "Library/Extensions/NMTrustList.kext/Contents/Info.plist"
        hashes = [h for h in brb.read_nmtrustlist_cdhashes(plist_path) if h != plugin_cd]
        brb.write_nmtrustlist_plist(plist_path, hashes)
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("missing from NMTrustList.kext", msg)
        self.assertIn("PhxVcnVideoDecoder", msg)

    def test_stale_cdhash_fails(self) -> None:
        stale = "bb" * 20
        plist_path = self.stage / "Library/Extensions/NMTrustList.kext/Contents/Info.plist"
        hashes = brb.read_nmtrustlist_cdhashes(plist_path) + [stale]
        brb.write_nmtrustlist_plist(plist_path, hashes)
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("stale/unmatched in NMTrustList.kext", msg)
        self.assertIn(stale, msg)

    def test_unlisted_macho_under_phxgpu_fails(self) -> None:
        raw, _u, _cd = brb.build_synthetic_macho(
            b"unlisted-extra", dylibs=("/usr/lib/libSystem.B.dylib",)
        )
        extra = self.stage / "PhxGPU/nvmtl/libunlisted.dylib"
        extra.write_bytes(raw)
        extra.chmod(0o755)
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("unlisted Mach-O binary under PhxGPU/", msg)
        self.assertIn("libunlisted.dylib", msg)


# ---------------------------------------------------------------------------
# 3. AIR-NIR + VCN ABI / video plugin gates
# ---------------------------------------------------------------------------
class TestAirNirAndVcnGates(SyntheticStageTestCase):
    def _rewrite_air_nir(
        self,
        *,
        symbols: list[str] | None = None,
        dylibs: list[str] | None = None,
        dylib_id: str | None = "@rpath/libnullarc_air_nir.dylib",
    ) -> None:
        raw, _u, _cd = brb.build_synthetic_macho(
            b"PhxGPU/nvmtl/libnullarc_air_nir.dylib",
            exported_symbols=symbols if symbols is not None else list(brb.EXPECTED_AIR_NIR_SYMBOLS),
            dylibs=dylibs if dylibs is not None else list(brb.EXPECTED_AIR_NIR_SYSLIBS),
            dylib_id=dylib_id,
            filetype=6,
        )
        p = self.stage / brb.AIR_NIR_DYLIB_REL
        p.write_bytes(raw)
        p.chmod(0o755)

    def _rewrite_phxvcnvt(self, *, symbols: list[str] | None = None) -> None:
        raw, _u, _cd = brb.build_synthetic_macho(
            b"shared:vcnvt_dylib",
            exported_symbols=symbols if symbols is not None else sorted(brb.EXPECTED_VCNVT_EXPORTS),
            dylibs=("/usr/lib/libSystem.B.dylib",),
            dylib_id="@rpath/libphxvcnvt.dylib",
            filetype=6,
        )
        p = self.stage / brb.PHXVCNVT_DYLIB_REL
        p.write_bytes(raw)
        p.chmod(0o755)

    def _rewrite_plugin_binary(self, *, exports: list[str] | None = None) -> None:
        default_exports = [
            "_PhxVcnVideoDecoder_CreateInstance",
            "_PhxVcnVideoDecoder_EnsureRegistered",
            "_PhxVcnVideoEncoder_CreateInstance",
            "_PhxVcnPluginProcessAllowed",
            "_PhxVcnPluginPathIsRootOwnedSafe",
            "_PhxVcnPluginEvaluateGateWithConf",
        ]
        raw, _u, _cd = brb.build_synthetic_macho(
            b"PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder",
            exported_symbols=exports if exports is not None else default_exports,
            dylibs=(
                "/usr/lib/libSystem.B.dylib",
                "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation",
            ),
            filetype=8,
        )
        p = self.stage / brb.VIDEO_PLUGIN_BINARY
        p.write_bytes(raw)
        p.chmod(0o755)

    def _load_video_plist(self) -> dict:
        return plistlib.loads((self.stage / brb.VIDEO_PLUGIN_INFO_PLIST).read_bytes())

    def _save_video_plist(self, data: dict) -> None:
        (self.stage / brb.VIDEO_PLUGIN_INFO_PLIST).write_bytes(
            plistlib.dumps(data, fmt=plistlib.FMT_XML)
        )

    def test_air_nir_missing_export_fails(self) -> None:
        dropped = "_nullarc_air_nir_free_graphics_result"
        self._rewrite_air_nir(
            symbols=[s for s in brb.EXPECTED_AIR_NIR_SYMBOLS if s != dropped]
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("exported-symbol gate FAILED", msg)
        self.assertIn("expected exact 6", msg)
        self.assertIn(dropped, msg)

    def test_air_nir_extra_export_fails(self) -> None:
        self._rewrite_air_nir(symbols=list(brb.EXPECTED_AIR_NIR_SYMBOLS) + ["_extra_export"])
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("exported-symbol gate FAILED", msg)
        self.assertIn("_extra_export", msg)

    def test_air_nir_missing_syslib_fails(self) -> None:
        self._rewrite_air_nir(dylibs=list(brb.EXPECTED_AIR_NIR_SYSLIBS)[:-1])
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("linked-dylib gate FAILED", msg)
        self.assertIn("3 /usr/lib system libs", msg)

    def test_air_nir_extra_syslib_fails(self) -> None:
        self._rewrite_air_nir(dylibs=list(brb.EXPECTED_AIR_NIR_SYSLIBS) + ["/usr/lib/libobjc.A.dylib"])
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("linked-dylib gate FAILED", str(ctx.exception))

    def test_air_nir_non_system_dylib_fails(self) -> None:
        self._rewrite_air_nir(
            dylibs=[
                "/usr/lib/libSystem.B.dylib",
                "/usr/lib/libc++.1.dylib",
                "/usr/local/lib/libz.1.dylib",
            ]
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("linked-dylib gate FAILED", str(ctx.exception))

    def test_air_nir_bad_install_name_fails(self) -> None:
        self._rewrite_air_nir(dylib_id="@rpath/libwrong_air_nir.dylib")
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("install name mismatch", str(ctx.exception))

    def test_phxvcnvt_missing_create_instance_export_fails(self) -> None:
        self._rewrite_phxvcnvt(
            symbols=sorted(brb.EXPECTED_VCNVT_EXPORTS - {"_PhxVcnVtCreateInstance"})
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("exported-symbol gate FAILED", msg)
        self.assertIn("_PhxVcnVtCreateInstance", msg)

    def test_phxvcnvt_extra_export_fails(self) -> None:
        self._rewrite_phxvcnvt(symbols=sorted(brb.EXPECTED_VCNVT_EXPORTS) + ["_BogusVcnExport"])
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("exported-symbol gate FAILED", msg)
        self.assertIn("_BogusVcnExport", msg)

    def test_video_bundle_forbidden_drm_codec_fails(self) -> None:
        data = self._load_video_plist()
        data["CMClassImplementations"].append(_codec_entry("drmi"))
        self._save_video_plist(data)
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("forbidden DRM/FairPlay", msg)
        self.assertIn("drmi", msg)

    def test_video_bundle_missing_default_codec_fails(self) -> None:
        data = self._load_video_plist()
        data["CMClassImplementations"] = [
            im
            for im in data["CMClassImplementations"]
            if im["CMMatchingInfo"]["VTCodecType"] != "av01"
        ]
        self._save_video_plist(data)
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("missing default codec(s): av01", str(ctx.exception))

    def test_video_bundle_unexpected_codec_fails(self) -> None:
        data = self._load_video_plist()
        data["CMClassImplementations"].append(_codec_entry("vp99"))
        self._save_video_plist(data)
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("unexpected codec(s): vp99", str(ctx.exception))

    def test_video_bundle_optional_vp09_is_allowed(self) -> None:
        data = self._load_video_plist()
        data["CMClassImplementations"].append(_codec_entry("vp09"))
        self._save_video_plist(data)
        res = self._build()
        self.assertEqual(
            res.verification["video_bundle_codecs"],
            ["avc1", "avc3", "hvc1", "hev1", "av01", "vp09"],
        )

    def test_video_bundle_missing_hardware_encoder_fails(self) -> None:
        data = self._load_video_plist()
        data["CMClassImplementations"] = [
            im
            for im in data["CMClassImplementations"]
            if not (
                im.get("CMClassID") == "com.apple.videotoolbox.videoencoder"
                and im.get("CMMatchingInfo", {}).get("VTCodecType") == "hvc1"
            )
        ]
        self._save_video_plist(data)
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("missing hardware encoder codec(s): hvc1", str(ctx.exception))

    def test_video_bundle_requires_hardware_acceleration(self) -> None:
        data = self._load_video_plist()
        data["CMClassImplementations"][0]["CMMatchingInfo"]["VTIsHardwareAccelerated"] = False
        self._save_video_plist(data)
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("VTIsHardwareAccelerated=true", str(ctx.exception))

    def test_video_plugin_missing_create_instance_export_fails(self) -> None:
        self._rewrite_plugin_binary(
            exports=[
                "_PhxVcnVideoDecoder_EnsureRegistered",
                "_PhxVcnPluginProcessAllowed",
            ]
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn(
            "missing required export _PhxVcnVideoDecoder_CreateInstance",
            str(ctx.exception),
        )

    def test_video_plugin_missing_encoder_create_instance_export_fails(self) -> None:
        self._rewrite_plugin_binary(
            exports=[
                "_PhxVcnVideoDecoder_CreateInstance",
                "_PhxVcnVideoDecoder_EnsureRegistered",
                "_PhxVcnPluginProcessAllowed",
                "_PhxVcnPluginPathIsRootOwnedSafe",
                "_PhxVcnPluginEvaluateGateWithConf",
            ]
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn(
            "missing required export _PhxVcnVideoEncoder_CreateInstance",
            str(ctx.exception),
        )


# ---------------------------------------------------------------------------
# 4. Source invariants & PCI match gate
# ---------------------------------------------------------------------------
class TestSourceAndPciGates(SyntheticStageTestCase):
    def _make_fake_source_repo(
        self,
        *,
        kext_build: str | None = "36",
        keys: list[str] | None = None,
        gamma: bool = True,
        abi_version: str = "2u",
        declarations: list[str] | None = None,
        tex: bool = True,
    ) -> pathlib.Path:
        root = self.root / "fake_repo"
        (root / "src/phxbringup/v2").mkdir(parents=True, exist_ok=True)
        (root / "src/smcphx").mkdir(parents=True, exist_ok=True)
        (root / "src/phxaccel/accel").mkdir(parents=True, exist_ok=True)
        (root / "src/nmplugin").mkdir(parents=True, exist_ok=True)

        tables = (
            f"static constexpr uint32_t kKextBuild = {kext_build};\n"
            if kext_build is not None
            else "// no build constant here\n"
        )
        (root / "src/phxbringup/v2/PhxV2Tables.h").write_text(tables, encoding="utf-8")

        key_list = list(brb.EXPECTED_SMC_KEYS) if keys is None else keys
        smc_lines = [
            "static constexpr SMC_KEY k" + k + " = SMC_MAKE_IDENTIFIER("
            + ", ".join("'" + ch + "'" for ch in k)
            + ");"
            for k in key_list
        ]
        (root / "src/smcphx/SMCPhxSensor.cpp").write_text(
            "\n".join(smc_lines) + "\n", encoding="utf-8"
        )

        (root / "src/phxaccel/accel/phxfb.cpp").write_text(
            "SYSCTL_INT(_debug, OID_AUTO, phxfb_bl_gamma, 0, 0);\n"
            if gamma
            else "// backlight gamma sysctl absent\n",
            encoding="utf-8",
        )

        syms = (
            list(brb.EXPECTED_AIR_NIR_SYMBOLS) if declarations is None else declarations
        )
        abi_lines = [f"#define NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION {abi_version}"]
        for sym in syms:
            cname = sym[1:] if sym.startswith("_") else sym
            abi_lines.append(f"NULLARC_AIR_NIR_API void {cname}(void);")
        (root / "src/nmplugin/nvmtl_air_nir_abi.h").write_text(
            "\n".join(abi_lines) + "\n", encoding="utf-8"
        )
        (root / "src/nmplugin/nvmtl_air_nir_loader.h").write_text(
            '#define NVMTL_AIR_NIR_ENV_TEX "NVMTL_AIR_COMPILER_TEX"\n'
            if tex
            else "// texture env absent\n",
            encoding="utf-8",
        )
        return root

    def test_source_invariants_pass_on_repo(self) -> None:
        info = brb.verify_source_invariants(REPO_ROOT)
        self.assertEqual(info["kkext_build"], 36)
        self.assertEqual(info["smc_keys"], list(brb.EXPECTED_SMC_KEYS))
        self.assertEqual(info["smc_key_count"], 11)
        self.assertTrue(info["phxfb_bl_gamma"])
        self.assertEqual(info["air_nir_graphics_abi"], 2)
        self.assertEqual(info["air_nir_texture_env"], "NVMTL_AIR_COMPILER_TEX")

    def test_kkext_build_37_fails(self) -> None:
        repo = self._make_fake_source_repo(kext_build="37")
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_source_invariants(repo)
        self.assertIn("kKextBuild=37 (must remain 36)", str(ctx.exception))

    def test_missing_kkext_build_declaration_fails(self) -> None:
        repo = self._make_fake_source_repo(kext_build=None)
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_source_invariants(repo)
        self.assertIn("kKextBuild declaration not found", str(ctx.exception))

    def test_missing_smc_key_fails(self) -> None:
        repo = self._make_fake_source_repo(
            keys=[k for k in brb.EXPECTED_SMC_KEYS if k != "TG0D"]
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_source_invariants(repo)
        msg = str(ctx.exception)
        self.assertIn("missing SMC key(s)", msg)
        self.assertIn("TG0D", msg)

    def test_missing_gamma_backlight_fails(self) -> None:
        repo = self._make_fake_source_repo(gamma=False)
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_source_invariants(repo)
        self.assertIn("phxfb_bl_gamma", str(ctx.exception))

    def test_graphics_abi_v1_fails(self) -> None:
        repo = self._make_fake_source_repo(abi_version="1u")
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_source_invariants(repo)
        self.assertIn("NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION must be 2u", str(ctx.exception))

    def test_missing_air_nir_declaration_fails(self) -> None:
        repo = self._make_fake_source_repo(
            declarations=[
                s for s in brb.EXPECTED_AIR_NIR_SYMBOLS if s != "_nullarc_air_nir_compile_graphics"
            ]
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_source_invariants(repo)
        self.assertIn("nullarc_air_nir_compile_graphics", str(ctx.exception))

    def test_missing_tex_gate_fails(self) -> None:
        repo = self._make_fake_source_repo(tex=False)
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_source_invariants(repo)
        self.assertIn("NVMTL_AIR_COMPILER_TEX", str(ctx.exception))

    def test_pci_mismatch_phxbringup_fails(self) -> None:
        plist_path = self.stage / "EFI/OC/Kexts/PhxBringup.kext/Contents/Info.plist"
        data = plistlib.loads(plist_path.read_bytes())
        for personality in data["IOKitPersonalities"].values():
            if "IOPCIMatch" in personality:
                personality["IOPCIMatch"] = "0x19001002"
        plist_path.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_XML))
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("PCI matches differ from source", str(ctx.exception))
        self.assertIn("PhxBringup.kext", str(ctx.exception))

    def test_pci_mismatch_phxaccel_fails(self) -> None:
        plist_path = self.stage / "Library/Extensions/PhxAccel.kext/Contents/Info.plist"
        data = plistlib.loads(plist_path.read_bytes())
        for personality in data["IOKitPersonalities"].values():
            if "IOPCIMatch" in personality:
                personality["IOPCIMatch"] = "0x15bf1002"
        plist_path.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_XML))
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("PCI matches differ from source", str(ctx.exception))
        self.assertIn("PhxAccel.kext", str(ctx.exception))

    def test_source_pci_table_missing_token_fails(self) -> None:
        fake_repo = self.root / "pci_repo"
        (fake_repo / "src/phxbringup").mkdir(parents=True, exist_ok=True)
        (fake_repo / "src/phxaccel").mkdir(parents=True, exist_ok=True)
        for component in ("phxbringup", "phxaccel"):
            match = (
                "0x19001002" if component == "phxbringup"
                else "0x19001002 0x15bf1002 0x15c81002 0x164e1002"
            )
            plist = {
                "CFBundleIdentifier": f"test.{component}",
                "IOKitPersonalities": {
                    component: {
                        "IOProviderClass": "IOPCIDevice",
                        "IOPCIMatch": match,
                    }
                },
            }
            (fake_repo / f"src/{component}/Info.plist").write_bytes(
                plistlib.dumps(plist, fmt=plistlib.FMT_XML)
            )
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_pci_matches(self.stage, fake_repo)
        msg = str(ctx.exception)
        self.assertIn("source PCI match mismatch", msg)
        self.assertIn("phxbringup/Info.plist", msg)

    def test_smcphx_missing_library_fails(self) -> None:
        plist_path = self.stage / "EFI/OC/Kexts/SMCPhxSensor.kext/Contents/Info.plist"
        data = plistlib.loads(plist_path.read_bytes())
        data["OSBundleLibraries"].pop("as.vit9696.VirtualSMC", None)
        plist_path.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_XML))
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("missing required OSBundleLibraries", msg)
        self.assertIn("as.vit9696.VirtualSMC", msg)

    def test_bundle_identifier_mismatch_fails(self) -> None:
        plist_path = self.stage / "EFI/OC/Kexts/NMTrust.kext/Contents/Info.plist"
        data = plistlib.loads(plist_path.read_bytes())
        data["CFBundleIdentifier"] = "com.example.WrongIDs"
        plist_path.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_XML))
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("unexpected CFBundleIdentifier", str(ctx.exception))


# ---------------------------------------------------------------------------
# 5. ACPI SSDT, recovery rescue & install script gates
# ---------------------------------------------------------------------------
class TestAcpiRecoveryAndInstallGates(SyntheticStageTestCase):
    SSDT_REL = "extras/firebat-u6c/SSDT-DYTC-50W.aml"

    def test_ssdt_missing_fails(self) -> None:
        (self.stage / self.SSDT_REL).unlink()
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("missing required release artifact", msg)
        self.assertIn("SSDT-DYTC-50W.aml", msg)

    def test_ssdt_bad_signature_fails(self) -> None:
        bad = bytearray(brb.build_synthetic_ssdt_aml())
        bad[0:4] = b"FACP"
        (self.stage / self.SSDT_REL).write_bytes(bytes(bad))
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("invalid ACPI signature", str(ctx.exception))

    def test_ssdt_bad_checksum_fails(self) -> None:
        bad = bytearray(brb.build_synthetic_ssdt_aml())
        bad[10] ^= 0xFF
        (self.stage / self.SSDT_REL).write_bytes(bytes(bad))
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("ACPI checksum mismatch", str(ctx.exception))

    def test_ssdt_bad_length_fails(self) -> None:
        bad = bytearray(brb.build_synthetic_ssdt_aml())
        struct.pack_into("<I", bad, 4, 999)
        (self.stage / self.SSDT_REL).write_bytes(bytes(bad))
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("invalid ACPI table length", str(ctx.exception))

    def test_ssdt_fallback_path_accepted(self) -> None:
        src = self.stage / self.SSDT_REL
        dst = self.stage / "EFI/OC/ACPI/SSDT-DYTC-50W.aml"
        dst.parent.mkdir(parents=True, exist_ok=True)
        src.rename(dst)
        res = self._build()
        self.assertEqual(
            res.verification["acpi_ssdt"], "EFI/OC/ACPI/SSDT-DYTC-50W.aml"
        )

    def test_recovery_script_missing_fails(self) -> None:
        (self.stage / "tools/recovery-rescue.sh").unlink()
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("missing required release artifact", msg)
        self.assertIn("tools/recovery-rescue.sh", msg)

    def test_recovery_script_fallback_path_accepted(self) -> None:
        src = self.stage / "tools/recovery-rescue.sh"
        dst = self.stage / "tools/recovery/recovery-rescue.sh"
        dst.parent.mkdir(parents=True, exist_ok=True)
        src.rename(dst)
        res = self._build()
        self.assertEqual(
            res.verification["recovery_script"], "tools/recovery/recovery-rescue.sh"
        )

    def test_recovery_script_missing_mode_token_fails(self) -> None:
        (self.stage / "tools/recovery-rescue.sh").write_text(
            "#!/bin/sh\n--safe-mode\nexit 0\n", encoding="utf-8"
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("missing required mode", msg)
        self.assertIn("--restore-backup", msg)

    def test_recovery_script_forbidden_python_fails(self) -> None:
        p = self.stage / "tools/recovery-rescue.sh"
        p.write_text(
            p.read_text(encoding="utf-8") + "\npython3 -c 'pass'\n",
            encoding="utf-8",
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("zero-dependency", str(ctx.exception))
        self.assertIn("python3", str(ctx.exception))

    def test_install_scripts_required_and_non_empty(self) -> None:
        (self.stage / "install/uninstall.sh").unlink()
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        self.assertIn("install/uninstall.sh", str(ctx.exception))

        (self.stage / "install/uninstall.sh").write_text(
            "#!/bin/sh\nexit 0\n", encoding="utf-8"
        )
        (self.stage / "install/install.sh").write_text("", encoding="utf-8")
        with self.assertRaises(brb.ReleaseError) as ctx2:
            self._build()
        self.assertIn("install script missing or empty", str(ctx2.exception))

        (self.stage / "install/install.sh").write_text("echo hi\n", encoding="utf-8")
        with self.assertRaises(brb.ReleaseError) as ctx3:
            self._build()
        self.assertIn("missing shebang", str(ctx3.exception))


# ---------------------------------------------------------------------------
# 6. MANIFEST schema validation
# ---------------------------------------------------------------------------
class TestManifestSchemaValidation(SyntheticStageTestCase):
    def _valid_manifest(self) -> tuple[str, dict]:
        res = self._build()
        text = pathlib.Path(res.manifest_path).read_text(encoding="utf-8")
        parsed = brb.validate_manifest_text(
            text, version="v0.8.0", expected_cdhashes=res.trust_cdhashes
        )
        return text, parsed

    def test_valid_manifest_passes(self) -> None:
        text, parsed = self._valid_manifest()
        self.assertEqual(parsed["schema"], "nullarc-release-manifest/2")
        self.assertEqual(parsed["kext_build"], 36)
        self.assertGreater(parsed["file_count"], 20)
        self.assertEqual(len(parsed["cdhashes"]), 9)
        self.assertIn("# Schema: nullarc-release-manifest/2", text)

    def test_missing_title_and_schema_fail(self) -> None:
        text, _ = self._valid_manifest()
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.validate_manifest_text("plain header\n" + text)
        self.assertIn("missing title header", str(ctx.exception))

        no_schema = "\n".join(
            ln for ln in text.splitlines() if not ln.startswith("# Schema:")
        )
        with self.assertRaises(brb.ReleaseError) as ctx2:
            brb.validate_manifest_text(no_schema)
        self.assertIn("missing required schema header", str(ctx2.exception))

    def test_version_mismatch_fails(self) -> None:
        text, _ = self._valid_manifest()
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.validate_manifest_text(text, version="v0.8.1")
        self.assertIn("version mismatch", str(ctx.exception))

    def test_header_count_mismatches_fail(self) -> None:
        text, parsed = self._valid_manifest()
        bad_files = re.sub(
            r"^# Files: \d+$",
            f"# Files: {parsed['file_count'] + 1}",
            text,
            count=1,
            flags=re.M,
        )
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.validate_manifest_text(bad_files)
        self.assertIn("file count header mismatch", str(ctx.exception))

        bad_cd = re.sub(
            r"^# NMTrustList unique CDHashes: \d+$",
            "# NMTrustList unique CDHashes: 8",
            text,
            count=1,
            flags=re.M,
        )
        with self.assertRaises(brb.ReleaseError) as ctx2:
            brb.validate_manifest_text(bad_cd)
        self.assertIn("CDHash count header mismatch", str(ctx2.exception))

        bad_kext = re.sub(
            r"^# Kext build: \d+$", "# Kext build: 37", text, count=1, flags=re.M
        )
        with self.assertRaises(brb.ReleaseError) as ctx3:
            brb.validate_manifest_text(bad_kext)
        self.assertIn("kKextBuild invariant mismatch", str(ctx3.exception))

    def test_expected_cdhash_set_mismatch_fails(self) -> None:
        text, parsed = self._valid_manifest()
        expected = list(parsed["cdhashes"])
        expected[0] = "cc" * 20
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.validate_manifest_text(text, expected_cdhashes=expected)
        msg = str(ctx.exception)
        self.assertIn("CDHash set mismatch", msg)
        self.assertIn("missing=", msg)
        self.assertIn("extra=", msg)

    def test_duplicate_file_path_fails(self) -> None:
        text, _ = self._valid_manifest()
        lines = text.splitlines()
        for idx, ln in enumerate(lines):
            s = ln.strip()
            if s and not s.startswith("#") and not s.startswith("cdhash "):
                lines.insert(idx + 1, ln)
                break
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.validate_manifest_text("\n".join(lines) + "\n")
        self.assertIn("duplicate path", str(ctx.exception))

    def test_invalid_sha256_and_unknown_token_fail(self) -> None:
        text, _ = self._valid_manifest()
        lines = text.splitlines()
        target_idx = None
        for idx, ln in enumerate(lines):
            s = ln.strip()
            if s and not s.startswith("#") and not s.startswith("cdhash "):
                target_idx = idx
                break
        assert target_idx is not None
        bad_sha = list(lines)
        bad_sha[target_idx] = "g" + bad_sha[target_idx][1:]
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.validate_manifest_text("\n".join(bad_sha) + "\n")
        self.assertIn("invalid sha256", str(ctx.exception))

        bad_tok = list(lines)
        bad_tok[target_idx] = bad_tok[target_idx] + " bogus=1"
        with self.assertRaises(brb.ReleaseError) as ctx2:
            brb.validate_manifest_text("\n".join(bad_tok) + "\n")
        self.assertIn("unknown token", str(ctx2.exception))

    def test_cdhash_line_validation(self) -> None:
        text, _ = self._valid_manifest()
        lines = text.splitlines()
        cd_idx = next(i for i, ln in enumerate(lines) if ln.startswith("cdhash  "))
        dup = list(lines)
        dup.insert(cd_idx + 1, lines[cd_idx])
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.validate_manifest_text("\n".join(dup) + "\n")
        self.assertIn("duplicate CDHash entry", str(ctx.exception))

        bad_cd = list(lines)
        bad_cd[cd_idx] = "cdhash  not-a-hex"
        with self.assertRaises(brb.ReleaseError) as ctx2:
            brb.validate_manifest_text("\n".join(bad_cd) + "\n")
        self.assertIn("malformed cdhash line", str(ctx2.exception))

    def test_unsafe_path_and_empty_cdhashes_fail(self) -> None:
        minimal_bad_path = "\n".join(
            [
                "# NullArc Release Manifest — v0.8.0",
                "# Schema: nullarc-release-manifest/2",
                "# Files: 1",
                "# NMTrustList unique CDHashes: 1",
                "# Kext build: 36",
                f"{'a' * 64}  1  ../escape  ",
                f"cdhash  {'b' * 40}",
            ]
        ) + "\n"
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.validate_manifest_text(minimal_bad_path)
        self.assertIn("unsafe relative path", str(ctx.exception))

        minimal_no_cd = "\n".join(
            [
                "# NullArc Release Manifest — v0.8.0",
                "# Schema: nullarc-release-manifest/2",
                "# Files: 0",
                "# NMTrustList unique CDHashes: 0",
                "# Kext build: 36",
            ]
        ) + "\n"
        with self.assertRaises(brb.ReleaseError) as ctx2:
            brb.validate_manifest_text(minimal_no_cd)
        self.assertIn("contains no verified NMTrustList CDHash entries", str(ctx2.exception))


# ---------------------------------------------------------------------------
# 7. build_release.sh static checks + release documentation
# ---------------------------------------------------------------------------
class TestReleaseScriptAndDocs(unittest.TestCase):
    def test_build_release_sh_syntax_and_static_contract(self) -> None:
        proc = subprocess.run(
            ["bash", "-n", str(RELEASE_HELPER)],
            capture_output=True,
            text=True,
            timeout=30,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        script = RELEASE_HELPER.read_text(encoding="utf-8")
        # Stale upstream URL must be gone; release repo URL present.
        self.assertNotIn("https://github.com/luuumi-dev/nullarc", script)
        self.assertIn("https://github.com/AgnoyZ/nullarc", script)
        # Wired/documentation pointer to the verified bundler, never auto-run offline.
        self.assertIn("tools/build_release_bundle.py", script)
        self.assertIn("set -euo pipefail", script)
        for needle in (
            "PhxBringup.kext",
            "NMTrust.kext",
            "SMCPhxSensor.kext",
            "PhxAccel.kext",
            "phx_boot_bringup",
            "libphxvcnvt.dylib",
            "libnullarc_air_nir.dylib",
            "PhxVcnVideoDecoder.bundle",
            "SSDT-DYTC-50W.aml",
            "recovery-rescue.sh",
            "check_pci_matches.py",
        ):
            self.assertIn(needle, script, f"build_release.sh missing {needle}")
        self.assertIn("tools/release/build_release.sh", script)

    def test_release_draft_doc_structure_and_no_pii(self) -> None:
        doc_path = DOCS_DIR / "RELEASE-v0.8.0-DRAFT.md"
        self.assertTrue(doc_path.is_file(), "docs/RELEASE-v0.8.0-DRAFT.md missing")
        doc = doc_path.read_text(encoding="utf-8")
        for needle in (
            "DRAFT",
            "v0.8.0",
            "v0.7.0",
            "9770450",
            "56",
            "#64",
            "#119",
            "VCN 4.0.2",
            "debug.phx_vcn_gpuvm=1",
            "4K HEVC Main10 P010",
            "BO drain=0",
            "PhxVcnVideoDecoder.bundle",
            "Stage 3",
            "99.3%",
            "894 / 900",
            "NVMTL_AIR_COMPILER_TEX=1",
            "541 / 744",
            "Graphics ABI v2",
            "G0.5",
            "G1",
            "G2",
            "3/3 × 4/4",
            "PR #113",
            "PR #119",
            "Native Compute",
            "P1",
            "P2B",
            "P3B",
            "7/7",
            "SPV",
            "SMCPhxSensor",
            "11",
            "TG0D",
            "TG0P",
            "PCPG",
            "PG0R",
            "Gamma-2.2",
            "debug.phxfb_bl_gamma=1",
            "hang isolation",
            "tools/recovery-rescue.sh",
            "PR #89",
            "PR #110",
            "Compatibility Matrix",
            "rollback",
            "0x803",
            "kKextBuild=36",
            "Wave32",
            "Wave 6",
            "pending",
            "RELEASE-PROCESS.md",
        ):
            self.assertIn(needle, doc, f"RELEASE-v0.8.0-DRAFT.md missing token: {needle}")
        self.assertIsNone(PERSONAL_PATH_RE.search(doc), "release draft leaked personal home path")
        self.assertNotIn("{{", doc)

    def test_release_process_doc(self) -> None:
        doc_path = DOCS_DIR / "RELEASE-PROCESS.md"
        self.assertTrue(doc_path.is_file(), "docs/RELEASE-PROCESS.md missing")
        doc = doc_path.read_text(encoding="utf-8")
        for needle in (
            "tools/build_release_bundle.py",
            "--dry-run",
            "--synthetic-fixture",
            "--expect-trust-cdhashes",
            "nullarc-release-manifest/2",
            "9",
            "NMTrustList.kext",
            "gen-cdhash-manifest.py",
            "--emit-trust-list-kext",
            "--video-plugin-bundle",
            "privacy_audit.py",
            "bash -n",
            "py_compile",
            "build_release.sh",
            "tools/recovery-rescue.sh",
            "kKextBuild=36",
        ):
            self.assertIn(needle, doc, f"RELEASE-PROCESS.md missing token: {needle}")
        self.assertIsNone(PERSONAL_PATH_RE.search(doc), "release process doc leaked personal home path")
        self.assertNotIn("{{", doc)

    def test_wave6_final_source_invariants_and_privacy_gate(self) -> None:
        inv = brb.verify_source_invariants(REPO_ROOT)
        self.assertEqual(inv["kkext_build"], 36)
        self.assertTrue(inv.get("tessellation_hardened"))
        self.assertTrue(inv.get("native_render_g1_optin"))
        self.assertTrue(inv.get("native_render_g2_optin"))

        # Verify privacy audit helper runs offline and passes on a clean diff or fails cleanly on violation.
        res = brb.verify_privacy_audit(REPO_ROOT)
        self.assertTrue(res["passed"])
        self.assertEqual(res["violations"], 0)

        # Verify --synthetic-fixture --dry-run --check-privacy-audit --json CLI succeeds.
        proc = subprocess.run(
            [
                sys.executable,
                "-B",
                str(REPO_ROOT / "tools" / "build_release_bundle.py"),
                "--synthetic-fixture",
                "--dry-run",
                "--check-privacy-audit",
                "--json",
            ],
            capture_output=True,
            text=True,
            timeout=60,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertEqual(payload["kext_build"], 36)
        self.assertEqual(payload["trust_cdhash_count"], 9)
        self.assertTrue(payload["verified_roundtrip"])

    def test_wave6_final_release_notes_and_runbook_docs(self) -> None:
        draft = (DOCS_DIR / "RELEASE-v0.8.0-DRAFT.md").read_text(encoding="utf-8")
        for needle in (
            "bf4e0100",
            "#129",
            "89.4%",
            "89.1%",
            "99.7%",
            "48/113",
            "PR #121",
            "PR #124",
            "PR #126",
            "PR #127",
            "PR #128",
            "PR #129",
            "metal_native_render_g1_probe",
            "metal_native_render_g2_probe",
            "native_render_g2_probe",
            "WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md",
            "Live-Verified vs. Wave 6 Final Pending Live Acceptance",
        ):
            self.assertIn(needle, draft, f"RELEASE-v0.8.0-DRAFT.md missing Wave 6 Final token: {needle}")

        runbook_path = DOCS_DIR / "WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md"
        self.assertTrue(runbook_path.is_file(), "docs/WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md missing")
        runbook = runbook_path.read_text(encoding="utf-8")
        for needle in (
            "Step 0:",
            "Step 1:",
            "Step 2:",
            "Step 3:",
            "Step 4:",
            "Step 5:",
            "Step 6:",
            "Step 7:",
            "Step 8:",
            "Step 9:",
            "Step 10:",
            "Step 11:",
            "Step 12:",
            "verify_wave6_staging.py",
            "apply-wave6.sh",
            "rollback-wave6.sh",
            "RENAME_SWAP",
            "nvrm610.conf",
            "nullarc_compat_matrix.py",
            "NVMTL_AIR_COMPILER_TEX=1",
            "metal_native_render_g1_probe",
            "native_render_g2_probe",
            "metal_native_render_g2_probe",
            "avc3",
            "hev1",
            "debug.phx_hang_kills",
            "nullarc_bench_dashboard.py",
            "build_release_bundle.py",
            "kKextBuild == 36",
            "recovery-rescue.sh",
        ):
            self.assertIn(needle, runbook, f"WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md missing token: {needle}")
        self.assertIsNone(PERSONAL_PATH_RE.search(runbook), "runbook leaked personal home path")
        self.assertNotIn("{{", runbook)

    def test_v080_final_release_notes_and_wave6_acceptance_docs(self) -> None:
        release_path = DOCS_DIR / "RELEASE-v0.8.0.md"
        acceptance_path = DOCS_DIR / "WAVE6-FINAL-ACCEPTANCE-0642E840.md"
        self.assertTrue(release_path.is_file(), "docs/RELEASE-v0.8.0.md missing")
        self.assertTrue(acceptance_path.is_file(), "docs/WAVE6-FINAL-ACCEPTANCE-0642E840.md missing")
        release_doc = release_path.read_text(encoding="utf-8")
        acceptance_doc = acceptance_path.read_text(encoding="utf-8")
        for needle in (
            "v0.8.0",
            "0642e840",
            "PR `#64`–`#155`",
            "NVMTL_BACKEND=native",
            "Native Compute P0–P3",
            "Phase 14",
            "Function Constants",
            "Argument Buffer",
            "PR `#154`",
            "4K AV1",
            "-12906",
            "SMCPhxSensor",
            "11/11 AppleSMC keys",
            "88CF7B6B",
            "3841A77D",
            "BAD2A66A",
            "65EF6591",
            "A3FE3DB6",
            "F7775D61",
            "5425B172",
            "E5E800F4",
            "9 unique CDHashes",
            "39/39",
            "tools/build_release_bundle.py",
        ):
            self.assertIn(needle, release_doc, f"RELEASE-v0.8.0.md missing token: {needle}")
        for needle in (
            "0642e840",
            "Wave 6 Final",
            "88CF7B6B",
            "3841A77D",
            "BAD2A66A",
            "65EF6591",
            "A3FE3DB6",
            "F7775D61",
            "5425B172",
            "E5E800F4",
            "8debcaeb",
            "all 7 fault counters `0 → 0`",
            "8 PASS / 0 WARN / 0 FAIL",
            "4K AV1",
            "-12906",
            "video_uuremote_vcn_observer",
            "not needed / not executed",
        ):
            self.assertIn(needle, acceptance_doc, f"WAVE6-FINAL-ACCEPTANCE-0642E840.md missing token: {needle}")
        for name, doc in (("RELEASE-v0.8.0.md", release_doc), ("WAVE6-FINAL-ACCEPTANCE-0642E840.md", acceptance_doc)):
            self.assertIsNone(PERSONAL_PATH_RE.search(doc), f"{name} leaked personal home path")
            self.assertNotIn("{{", doc, f"{name} contains unresolved template braces")


if __name__ == "__main__":
    unittest.main()
