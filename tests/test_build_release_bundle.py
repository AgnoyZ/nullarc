#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 AgnoyZ / NullArc Contributors
"""Offline unit tests for the v0.9.0 / Wave 7 upgrades to tools/build_release_bundle.py.

Covers:
  - v0.8.0 backward compatibility (profile auto-detection, manifest schema)
  - v0.9.0 synthetic release profile (Wave 7 docs inventory, strict 5-codec
    default video bundle, optional 19-export translator ABI, Phase 15 source gate)
  - --expect-trust-cdhashes enforcement for v0.9.0
  - source invariant / Wave 7 gate failures on synthetic fake repos
  - documentation sync (BUGS.md B-35, KNOWN_ISSUES.md KI-05, docs/roadmap.md,
    docs/WAVE7-ACCEPTANCE-RUNBOOK.md, docs/RELEASE-v0.9.0-DRAFT.md)

100% offline: synthetic stages in TemporaryDirectory only; zero live system paths,
zero root, zero GPU/VCN workloads, zero release publication.
"""

from __future__ import annotations

import json
import pathlib
import plistlib
import re
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
TOOLS_DIR = REPO_ROOT / "tools"
DOCS_DIR = REPO_ROOT / "docs"
BUNDLER_SCRIPT = TOOLS_DIR / "build_release_bundle.py"

sys.path.insert(0, str(TOOLS_DIR))
import build_release_bundle as brb  # noqa: E402

PERSONAL_PATH_RE = re.compile(r"/Users/(?!Shared/)")


def _run_cli(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, "-B", str(BUNDLER_SCRIPT), *args],
        cwd=str(REPO_ROOT),
        capture_output=True,
        text=True,
        timeout=90,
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


class ReleaseProfileTests(unittest.TestCase):
    def test_release_profile_for_version(self) -> None:
        self.assertEqual(brb.release_profile_for_version("v0.8.0"), "v0.8.0")
        self.assertEqual(brb.release_profile_for_version("v0.8.1"), "v0.8.0")
        self.assertEqual(brb.release_profile_for_version("v0.9.0"), "v0.9.0")
        self.assertEqual(brb.release_profile_for_version("v0.9.0-rc1"), "v0.9.0")
        self.assertEqual(brb.release_profile_for_version("v0.11.0"), "v0.9.0")
        self.assertEqual(brb.release_profile_for_version("v0.12.0"), "v0.12.0")
        self.assertEqual(brb.release_profile_for_version("v0.12.0-rc1"), "v0.12.0")
        self.assertEqual(brb.release_profile_for_version("v0.13.0"), "v0.13.0")
        self.assertEqual(brb.release_profile_for_version("v0.13.0-rc1"), "v0.13.0")
        self.assertEqual(brb.release_profile_for_version("v1.0.0"), "v0.13.0")
        with self.assertRaises(brb.ReleaseError):
            brb.release_profile_for_version("not-a-version")

    def test_v0130_source_gate_contract(self) -> None:
        self.assertEqual(len(brb.V0130_SOURCE_GATES), 8)
        tokens = {token for _rel, token in brb.V0130_SOURCE_GATES}
        for token in (
            "kSlotBytes = 192",
            "PHXN_LOG_RING_MAX_INLINE_ENTRIES 21u",
            "registerPmSttTelemetrySysctls",
            "phx_pm_avg_socket_mw",
            "G2 SPI_SHADER_POS_FORMAT",
            "NVMTL_AIR_COMPILER_FC",
            "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
        ):
            self.assertIn(token, tokens)
        self.assertEqual(brb.EXPECTED_V0130_SSDT_LENGTH, 355)
        self.assertTrue(brb.profile_includes_wave7_gates("v0.13.0"))
        self.assertTrue(brb.profile_includes_v0120_smc_contract("v0.13.0"))

    def test_smc_fan_key_contract_is_exact_15(self) -> None:
        self.assertEqual(len(brb.EXPECTED_SMC_FAN_KEYS), 15)
        self.assertEqual(len(set(brb.EXPECTED_SMC_FAN_KEYS)), 15)
        self.assertEqual(set(brb.EXPECTED_SMC_FAN_KEYS) & set(brb.EXPECTED_SMC_KEYS), set())
        for key in ("FNum", "F0Ac", "F1Ac"):
            self.assertIn(key, brb.EXPECTED_SMC_FAN_KEYS)

    def test_translator_export_constant_is_exact_19(self) -> None:
        self.assertEqual(len(brb.EXPECTED_TRANSLATOR_EXPORTS), 19)
        self.assertIn(
            "_nvmtl_translate_set_vertex_amplification_count",
            brb.EXPECTED_TRANSLATOR_EXPORTS,
        )
        self.assertEqual(brb.EXPECTED_TRANSLATOR_EXPORTS & set(brb.EXPECTED_AIR_NIR_SYMBOLS), set())


class SyntheticV090CLITests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="nullarc-v090-release-test-")
        self.root = pathlib.Path(self.tmp.name)
        self.stage = self.root / "stage"
        self.stage.mkdir()
        self.meta = brb.build_synthetic_v080_stage(self.stage)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _build(self, **kwargs):
        kwargs.setdefault("version", "v0.9.0")
        kwargs.setdefault("stage_dir", self.stage)
        kwargs.setdefault("out_dir", self.root / "out")
        kwargs.setdefault("codesign_verifier", brb.synthetic_codesign_verifier())
        kwargs.setdefault("git_commit", "abc123456789")
        return brb.build_release_bundle(**kwargs)

    def test_v090_synthetic_cli_dry_run_json(self) -> None:
        proc = _run_cli(
            "--version",
            "v0.9.0",
            "--synthetic-fixture",
            "--dry-run",
            "--json",
            "--expect-trust-cdhashes",
            "9",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertTrue(data["dry_run"])
        self.assertEqual(data["version"], "v0.9.0")
        self.assertEqual(data["kext_build"], 36)
        self.assertEqual(data["trust_cdhash_count"], 9)
        self.assertTrue(data["verified_roundtrip"])
        v = data["verification"]
        self.assertEqual(v["release_profile"], "v0.9.0")
        self.assertEqual(len(v["air_nir_exports"]), 6)
        self.assertEqual(len(v["air_nir_system_libs"]), 3)
        self.assertTrue(v["air_nir_phase15_env"])
        self.assertEqual(len(v["phxvcnvt_exports"]), 19)
        self.assertIn("_PhxVcnVtCreateEncoderInstance", v["phxvcnvt_exports"])
        self.assertEqual(
            v["video_bundle_codecs"], ["avc1", "avc3", "hvc1", "hev1", "av01"]
        )
        self.assertEqual(v["video_bundle_encoder_codecs"], ["avc1", "hvc1"])
        self.assertTrue(v["translator_abi"]["staged"])
        self.assertTrue(v["translator_abi"]["validated"])
        self.assertEqual(v["translator_abi"]["export_count"], 19)
        self.assertTrue(v["wave7_docs"]["checked"])
        self.assertIn(brb.WAVE7_RUNBOOK_REL, v["wave7_docs"]["docs"])
        self.assertIn(brb.WAVE7_RELEASE_DRAFT_REL, v["wave7_docs"]["docs"])
        self.assertTrue(all(v["wave7_gates"].values()), v["wave7_gates"])

    def test_v0120_synthetic_cli_dry_run_json(self) -> None:
        proc = _run_cli("--version", "v0.12.0", "--synthetic-fixture", "--dry-run", "--json")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertTrue(data["dry_run"])
        self.assertEqual(data["version"], "v0.12.0")
        self.assertEqual(data["kext_build"], 36)
        self.assertEqual(data["trust_cdhash_count"], 9)
        self.assertTrue(data["verified_roundtrip"])
        v = data["verification"]
        self.assertEqual(v["release_profile"], "v0.12.0")
        self.assertEqual(v["smc_key_count"], 11)
        self.assertEqual(v["smc_fan_key_count"], 15)
        self.assertEqual(v["smc_total_key_count"], 26)
        self.assertTrue(v["wave7_docs"]["checked"])
        self.assertTrue(v["translator_abi"]["validated"])
        self.assertEqual(v["translator_abi"]["export_count"], 19)

    def test_v0120_package_manifest_profile_and_notes(self) -> None:
        out = self.root / "out-v0120"
        res = self._build(version="v0.12.0", out_dir=out)
        manifest = (out / "MANIFEST.txt").read_text(encoding="utf-8")
        self.assertIn("# Release profile: v0.12.0 (Wave 7+ / Waves 10-14E)", manifest)
        self.assertIn("# Schema: nullarc-release-manifest/2", manifest)
        self.assertIn("# Kext build: 36", manifest)
        notes = (out / "RELEASE_NOTES.md").read_text(encoding="utf-8")
        self.assertIn("Wave 7 (`v0.9.0`) Artifact Inventory", notes)
        self.assertIn("Wave 10-14E (`v0.12.0`) Artifact Inventory", notes)
        self.assertIn("26 read-only AppleSMC keys", notes)
        self.assertIn("SMCPhxSensor 1.2.1", notes)
        self.assertEqual(res.verification["smc_total_key_count"], 26)
        self.assertEqual(len(res.verification["smc_fan_keys"]), 15)

    def test_v0130_synthetic_cli_dry_run_json(self) -> None:
        proc = _run_cli("--version", "v0.13.0", "--synthetic-fixture", "--dry-run", "--json")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertTrue(data["dry_run"])
        self.assertEqual(data["version"], "v0.13.0")
        self.assertEqual(data["kext_build"], 36)
        self.assertEqual(data["trust_cdhash_count"], 9)
        self.assertTrue(data["verified_roundtrip"])
        v = data["verification"]
        self.assertEqual(v["release_profile"], "v0.13.0")
        self.assertEqual(v["smc_key_count"], 11)
        self.assertEqual(v["smc_fan_key_count"], 15)
        self.assertEqual(v["smc_total_key_count"], 26)
        self.assertTrue(v["v0130_gates_checked"])
        self.assertTrue(all(v["v0130_gates"].values()), v["v0130_gates"])
        self.assertEqual(v["acpi_ssdt_length"], 355)
        self.assertEqual(len(v["acpi_ssdt_sha256"]), 64)
        self.assertTrue(v["wave7_docs"]["checked"])
        self.assertIn(brb.V0130_RELEASE_NOTES_REL, v["wave7_docs"]["docs"])
        self.assertTrue(v["translator_abi"]["validated"])
        self.assertEqual(v["translator_abi"]["export_count"], 19)

    def test_v0130_package_manifest_profile_and_notes(self) -> None:
        out = self.root / "out-v0130"
        stage13 = self.root / "stage-v0130"
        brb.build_synthetic_v080_stage(stage13, ssdt_length=355)
        res = self._build(version="v0.13.0", stage_dir=stage13, out_dir=out)
        manifest = (out / "MANIFEST.txt").read_text(encoding="utf-8")
        self.assertIn(
            "# Release profile: v0.13.0 (Wave 7+ / Waves 10-14E / Waves 15-18A)", manifest
        )
        self.assertIn("# Schema: nullarc-release-manifest/2", manifest)
        self.assertIn("# Kext build: 36", manifest)
        notes = (out / "RELEASE_NOTES.md").read_text(encoding="utf-8")
        self.assertIn("Wave 7 (`v0.9.0`) Artifact Inventory", notes)
        self.assertIn("Wave 10-14E (`v0.12.0`) Artifact Inventory", notes)
        self.assertIn("Wave 15-18A (`v0.13.0`) Artifact Inventory", notes)
        self.assertIn("26 read-only AppleSMC keys", notes)
        self.assertIn("SMCPhxSensor 1.2.1", notes)
        self.assertIn("pending owner approval", notes)
        self.assertEqual(res.verification["smc_total_key_count"], 26)
        self.assertEqual(res.verification["acpi_ssdt_length"], 355)
        self.assertTrue(res.verification["v0130_gates_checked"])
        self.assertTrue(all(res.verification["v0130_gates"].values()))

    def test_v080_synthetic_backward_compatible(self) -> None:
        proc = _run_cli("--synthetic-fixture", "--dry-run", "--json")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertEqual(data["version"], "v0.8.0")
        self.assertEqual(data["verification"]["release_profile"], "v0.8.0")
        self.assertEqual(data["manifest_schema"], "nullarc-release-manifest/2")
        self.assertEqual(data["trust_cdhash_count"], 9)
        self.assertFalse(data["verification"]["wave7_docs"]["checked"])
        self.assertFalse(data["verification"]["translator_abi"]["validated"])

    def test_v090_package_deterministic_and_manifest_profile(self) -> None:
        out1 = self.root / "out1"
        out2 = self.root / "out2"
        r1 = self._build(out_dir=out1)
        r2 = self._build(out_dir=out2)
        self.assertEqual(r1.archive_sha256, r2.archive_sha256)
        manifest = (out1 / "MANIFEST.txt").read_text(encoding="utf-8")
        self.assertIn("# Release profile: v0.9.0 (Wave 7)", manifest)
        self.assertIn("# Schema: nullarc-release-manifest/2", manifest)
        self.assertIn("# Kext build: 36", manifest)
        notes = (out1 / "RELEASE_NOTES.md").read_text(encoding="utf-8")
        self.assertIn("Wave 7 (`v0.9.0`) Artifact Inventory", notes)
        self.assertIn("PR #156", notes)
        self.assertIn("PR #162", notes)
        self.assertIn("pending owner approval", notes)
        self.assertIn("libnvmtl_translate.dylib ABI", notes)
        self.assertNotIn("phxdebug=1` boot-arg invariant remain in force", notes)
        self.assertIn("Zero-`phxdebug=1` in-kernel boot", notes)

    def test_v090_expect_trust_cdhashes_override_fails(self) -> None:
        proc = _run_cli(
            "--version",
            "v0.9.0",
            "--synthetic-fixture",
            "--dry-run",
            "--expect-trust-cdhashes",
            "10",
            "--json",
        )
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("CDHash count gate FAILED", proc.stderr)
        self.assertIn("expected exactly 10", proc.stderr)

    def test_v090_rejects_vp09_in_default_bundle_but_v080_allows(self) -> None:
        plist_path = self.stage / brb.VIDEO_PLUGIN_INFO_PLIST
        data = plistlib.loads(plist_path.read_bytes())
        data["CMClassImplementations"].append(_codec_entry("vp09"))
        plist_path.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_XML))
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("default 5-codec set violated", msg)
        self.assertIn("vp09", msg)
        # v0.8.0 profile keeps the original optional-vp09 compatibility.
        res = self._build(version="v0.8.0", out_dir=self.root / "out-v080")
        self.assertEqual(len(res.verification["video_bundle_codecs"]), 6)

    def test_v090_translator_abi_validation(self) -> None:
        path = self.stage / brb.TRANSLATOR_DYLIB_REL
        raw18, _u, _cd = brb.build_synthetic_macho(
            b"PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib",
            exported_symbols=sorted(brb.EXPECTED_TRANSLATOR_EXPORTS)[:-1],
            dylibs=("/usr/lib/libSystem.B.dylib",),
            dylib_id=brb.TRANSLATOR_INSTALL_NAME,
            filetype=6,
        )
        path.write_bytes(raw18)
        with self.assertRaises(brb.ReleaseError) as ctx:
            self._build()
        msg = str(ctx.exception)
        self.assertIn("exported-symbol gate FAILED (expected exact 19 symbols", msg)
        self.assertIn("_nvmtl_translate_set_vertex_amplification_count", msg)

        raw_bad_id, _u, _cd = brb.build_synthetic_macho(
            b"PhxGPU/NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib",
            exported_symbols=sorted(brb.EXPECTED_TRANSLATOR_EXPORTS),
            dylibs=("/usr/lib/libSystem.B.dylib",),
            dylib_id="@rpath/libwrong_translate.dylib",
            filetype=6,
        )
        path.write_bytes(raw_bad_id)
        with self.assertRaises(brb.ReleaseError) as ctx2:
            self._build()
        self.assertIn("install name mismatch", str(ctx2.exception))


class SourceInvariantAndDocGateTests(unittest.TestCase):
    def _make_fake_repo(self, *, kext_build: str = "36", wave7_tokens: dict[str, str] | None = None,
                         docs: dict[str, str] | None = None,
                         smc_fan_keys: bool = False) -> pathlib.Path:
        tmp = tempfile.TemporaryDirectory(prefix="nullarc-fake-repo-v090-")
        self.addCleanup(tmp.cleanup)
        root = pathlib.Path(tmp.name)
        (root / "src/phxbringup/v2").mkdir(parents=True)
        (root / "src/smcphx").mkdir(parents=True)
        (root / "src/phxaccel/accel").mkdir(parents=True)
        (root / "src/nmplugin").mkdir(parents=True)
        (root / "docs").mkdir(parents=True)
        (root / "src/phxbringup/v2/PhxV2Tables.h").write_text(
            f"static constexpr uint32_t kKextBuild = {kext_build};\n", encoding="utf-8"
        )
        smc_keys = list(brb.EXPECTED_SMC_KEYS)
        if smc_fan_keys:
            smc_keys += list(brb.EXPECTED_SMC_FAN_KEYS)
        smc_lines = [
            "SMC_MAKE_IDENTIFIER(" + ", ".join(f"'{ch}'" for ch in key) + ");"
            for key in smc_keys
        ]
        (root / "src/smcphx/SMCPhxSensor.cpp").write_text(
            "\n".join(smc_lines) + "\n", encoding="utf-8"
        )
        if smc_fan_keys:
            (root / "src/smcphx/Info.plist").write_text(
                "<key>CFBundleShortVersionString</key><string>1.2.1</string>\n",
                encoding="utf-8",
            )
        (root / "src/phxaccel/accel/phxfb.cpp").write_text(
            "SYSCTL_INT(_debug, OID_AUTO, phxfb_bl_gamma, 0, 0);\n", encoding="utf-8"
        )
        abi_lines = ["#define NULLARC_AIR_NIR_GRAPHICS_ABI_VERSION 2u"]
        for sym in brb.EXPECTED_AIR_NIR_SYMBOLS:
            abi_lines.append(f"void {sym[1:]}(void);")
        (root / "src/nmplugin/nvmtl_air_nir_abi.h").write_text(
            "\n".join(abi_lines) + "\n", encoding="utf-8"
        )
        (root / "src/nmplugin/nvmtl_air_nir_loader.h").write_text(
            '#define NVMTL_AIR_NIR_ENV_TEX "NVMTL_AIR_COMPILER_TEX"\n', encoding="utf-8"
        )
        default_tokens = {rel: token for rel, token in brb.WAVE7_SOURCE_GATES}
        if wave7_tokens is not None:
            default_tokens.update(wave7_tokens)
        for rel, token in default_tokens.items():
            p = root / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            existing = p.read_text(encoding="utf-8") if p.is_file() else ""
            p.write_text(existing + f"\n/* {token} */\n", encoding="utf-8")
        doc_texts = {
            brb.WAVE7_RUNBOOK_REL: "Phase A Phase B verify_wave7_staging.py NVMTL_WS_HOTPATH_OPT "
            "PHX_VCN_ZEROCOPY_OUT NVMTL_AIR_COMPILER_PHASE15 NVMTL_RENDER_SHADOW_DIFF "
            "compute_metal_e2e NVMTL_BACKEND=native phx_gfxoff_soak.sh debug.phx_vcn_gpuvm=1\n",
            brb.WAVE7_RELEASE_DRAFT_REL: "DRAFT v0.9.0 Wave 7 PR #156 PR #162 pending kKextBuild=36\n",
            brb.WAVE7_ROADMAP_REL: "Wave 7C P13-E\n",
        }
        if docs is not None:
            doc_texts.update(docs)
        for rel, text in doc_texts.items():
            p = root / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text, encoding="utf-8")
        return root

    def test_real_repo_passes_v090_source_invariants_and_docs(self) -> None:
        inv = brb.verify_source_invariants(REPO_ROOT, profile="v0.9.0")
        self.assertEqual(inv["kkext_build"], 36)
        self.assertEqual(inv["release_profile"], "v0.9.0")
        self.assertTrue(inv["air_nir_phase15_env"])
        self.assertTrue(all(inv["wave7_gates"].values()), inv["wave7_gates"])
        docs = brb.verify_wave7_doc_inventory(REPO_ROOT, profile="v0.9.0")
        self.assertTrue(docs["checked"])
        self.assertIn(brb.WAVE7_RUNBOOK_REL, docs["docs"])
        self.assertIn(brb.WAVE7_RELEASE_DRAFT_REL, docs["docs"])

    def test_real_repo_passes_v0120_source_invariants_and_26_smc_keys(self) -> None:
        inv = brb.verify_source_invariants(REPO_ROOT, profile="v0.12.0")
        self.assertEqual(inv["release_profile"], "v0.12.0")
        self.assertEqual(inv["kkext_build"], 36)
        self.assertEqual(inv["smc_key_count"], 11)
        self.assertEqual(inv["smc_fan_key_count"], 15)
        self.assertEqual(inv["smc_total_key_count"], 26)
        self.assertEqual(inv["smc_fan_keys"], list(brb.EXPECTED_SMC_FAN_KEYS))
        self.assertTrue(all(inv["wave7_gates"].values()), inv["wave7_gates"])
        self.assertFalse(inv["v0130_gates_checked"])
        docs = brb.verify_wave7_doc_inventory(REPO_ROOT, profile="v0.12.0")
        self.assertTrue(docs["checked"])
        self.assertIn(brb.WAVE7_RUNBOOK_REL, docs["docs"])
        self.assertNotIn(brb.V0130_RELEASE_NOTES_REL, docs["docs"])

    def test_real_repo_passes_v0130_source_invariants_and_wave15_18a_gates(self) -> None:
        inv = brb.verify_source_invariants(REPO_ROOT, profile="v0.13.0")
        self.assertEqual(inv["release_profile"], "v0.13.0")
        self.assertEqual(inv["kkext_build"], 36)
        self.assertEqual(inv["smc_total_key_count"], 26)
        self.assertTrue(inv["v0130_gates_checked"])
        self.assertTrue(all(inv["v0130_gates"].values()), inv["v0130_gates"])
        self.assertTrue(all(inv["wave7_gates"].values()), inv["wave7_gates"])
        docs = brb.verify_wave7_doc_inventory(REPO_ROOT, profile="v0.13.0")
        self.assertTrue(docs["checked"])
        self.assertIn(brb.V0130_RELEASE_NOTES_REL, docs["docs"])
        self.assertEqual(
            docs["docs"][brb.V0130_RELEASE_NOTES_REL]["tokens_verified"],
            docs["docs"][brb.V0130_RELEASE_NOTES_REL]["tokens_expected"],
        )

    def test_v0120_fake_repo_missing_fan_keys_fails_while_v090_passes(self) -> None:
        repo = self._make_fake_repo()  # legacy 11-key-only SMCPhxSensor source
        legacy = brb.verify_source_invariants(repo, profile="v0.9.0")
        self.assertEqual(legacy["smc_key_count"], 11)
        self.assertEqual(legacy["smc_fan_key_count"], 0)
        self.assertEqual(legacy["smc_total_key_count"], 11)
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_source_invariants(repo, profile="v0.12.0")
        msg = str(ctx.exception)
        self.assertIn("missing SMC fan key(s)", msg)
        self.assertIn("FNum", msg)
        self.assertIn("F0Ac", msg)

    def test_v0130_fake_repo_missing_wave15_18a_gates_fails_while_v0120_passes(self) -> None:
        repo = self._make_fake_repo(smc_fan_keys=True)
        # v0.12.0 does not enforce the v0.13.0 source gates.
        inv = brb.verify_source_invariants(repo, profile="v0.12.0")
        self.assertEqual(inv["kkext_build"], 36)
        self.assertFalse(inv["v0130_gates_checked"])
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_source_invariants(repo, profile="v0.13.0")
        msg = str(ctx.exception)
        self.assertIn("Wave 15-18A gates", msg)
        self.assertIn("phx_log_ring.h", msg)
        self.assertIn("PHXN_LOG_RING_MAX_INLINE_ENTRIES 21u", msg)

    def test_fake_repo_missing_wave7_gate_fails_v090(self) -> None:
        repo = self._make_fake_repo(wave7_tokens={brb.WAVE7_SOURCE_GATES[0][0]: "MISSING"})
        # The fake repo writes the token string verbatim, so overwrite with a missing token.
        (repo / brb.WAVE7_SOURCE_GATES[0][0]).write_text("// no hotpath gate\n", encoding="utf-8")
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_source_invariants(repo, profile="v0.9.0")
        self.assertIn("Wave 7 gates", str(ctx.exception))
        self.assertIn(brb.WAVE7_SOURCE_GATES[0][1], str(ctx.exception))
        # v0.8.0 profile remains tolerant of absent Wave 7 gates.
        inv = brb.verify_source_invariants(repo, profile="v0.8.0")
        self.assertEqual(inv["kkext_build"], 36)

    def test_fake_repo_kkext_build_37_fails_v090(self) -> None:
        repo = self._make_fake_repo(kext_build="37")
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_source_invariants(repo, profile="v0.9.0")
        self.assertIn("kKextBuild=37 (must remain 36)", str(ctx.exception))

    def test_fake_repo_missing_or_incomplete_wave7_docs_fails(self) -> None:
        repo = self._make_fake_repo(docs={brb.WAVE7_RELEASE_DRAFT_REL: "DRAFT v0.9.0\n"})
        with self.assertRaises(brb.ReleaseError) as ctx:
            brb.verify_wave7_doc_inventory(repo, profile="v0.9.0")
        msg = str(ctx.exception)
        self.assertIn("Wave 7 documentation inventory gate FAILED", msg)
        self.assertIn(brb.WAVE7_RELEASE_DRAFT_REL, msg)

        repo2 = self._make_fake_repo(docs={brb.WAVE7_RUNBOOK_REL: "empty\n"})
        with self.assertRaises(brb.ReleaseError) as ctx2:
            brb.verify_wave7_doc_inventory(repo2, profile="v0.9.0")
        self.assertIn(brb.WAVE7_RUNBOOK_REL, str(ctx2.exception))

        # v0.8.0 profile skips Wave 7 doc inventory.
        res = brb.verify_wave7_doc_inventory(repo, profile="v0.8.0")
        self.assertFalse(res["checked"])


class DocumentationSyncTests(unittest.TestCase):
    def test_new_docs_no_pii_no_template_braces(self) -> None:
        for name in (
            "WAVE7-ACCEPTANCE-RUNBOOK.md",
            "RELEASE-v0.9.0-DRAFT.md",
        ):
            path = DOCS_DIR / name
            self.assertTrue(path.is_file(), f"missing docs/{name}")
            text = path.read_text(encoding="utf-8")
            self.assertIsNone(PERSONAL_PATH_RE.search(text), f"{name} leaked personal home path")
            self.assertNotIn("{{", text, f"{name} contains unresolved template braces")

    def test_wave7_runbook_phase_a_and_b_tokens(self) -> None:
        runbook = (DOCS_DIR / "WAVE7-ACCEPTANCE-RUNBOOK.md").read_text(encoding="utf-8")
        for needle in (
            "Phase A",
            "Phase B",
            "verify_wave7_staging.py",
            "--mode userland",
            "--mode full",
            "Step 0:",
            "7-fault",
            "NVMTL_WS_HOTPATH_OPT=0",
            "NVMTL_WS_HOTPATH_OPT=1",
            "sample",
            "Liquid Glass",
            "PHX_VCN_ZEROCOPY_OUT=1",
            "PHX_VCN_ZEROCOPY_OUT=0",
            "P10-1",
            "RADV",
            "native+P3+Wave32",
            "P10-3a/b",
            "NVMTL_RENDER_SHADOW_DIFF=1",
            "NVMTL_AIR_COMPILER_PHASE15=1",
            "cold-vs-warm ISA cache",
            "compute_metal_e2e",
            "P13-D",
            "NVMTL_BACKEND=native",
            "P10-2",
            "rollback-wave7.sh",
            "P12-3",
            "phx_gfxoff_soak.sh --live",
            "--duration 1800",
            "CPPC_EPP=160",
            "debug.phx_vcn_gpuvm=1",
            "4K AV1",
            "VP9",
            "WebKit.GPU",
            "pool-bytes",
            "reboot-rollback/rollback-reboot.sh",
            "kKextBuild == 36",
            "RENAME_SWAP",
            "nvrm610.conf",
            "recovery-rescue.sh",
        ):
            self.assertIn(needle, runbook, f"runbook missing token: {needle}")

    def test_release_v090_draft_tokens_and_placeholders(self) -> None:
        draft = (DOCS_DIR / "RELEASE-v0.9.0-DRAFT.md").read_text(encoding="utf-8")
        for needle in (
            "DRAFT",
            "v0.9.0",
            "Wave 7",
            "PR #156",
            "PR #162",
            "P12-1",
            "P10-1",
            "P10-3a",
            "P12-2",
            "P12-3",
            "P11-1",
            "P13-D",
            "P10-2",
            "P10-3b",
            "P11-2",
            "P12-2b",
            "P13-E",
            "NVMTL_WS_HOTPATH_OPT",
            "PHX_VCN_ZEROCOPY_OUT",
            "NVMTL_AIR_COMPILER_PHASE15=1",
            "NVMTL_RENDER_SHADOW_DIFF=1",
            "compute_metal_e2e",
            "pending",
            "PENDING",
            "kKextBuild=36",
            "9-CDHash",
            "6 exports / 3 `/usr/lib` deps",
            "19-export",
            "WAVE7-ACCEPTANCE-RUNBOOK.md",
            "never fabricated",
        ):
            self.assertIn(needle, draft, f"RELEASE-v0.9.0-DRAFT.md missing token: {needle}")

    def test_bugs_and_known_issues_phxdebug_drift_fixed(self) -> None:
        bugs = (REPO_ROOT / "BUGS.md").read_text(encoding="utf-8")
        b35_lines = [ln for ln in bugs.splitlines() if ln.startswith("| B-35 |")]
        self.assertEqual(len(b35_lines), 1, "BUGS.md must contain exactly one B-35 row")
        b35 = b35_lines[0]
        self.assertIn("Fixed and live-verified since Wave 3 / `v0.7.0`", b35)
        self.assertIn("re-verified in `v0.8.0`", b35)
        self.assertIn("phx-boot-state=2", b35)
        self.assertIn("phx-debug=No", b35)
        self.assertNotIn("await owner approval", b35)
        self.assertNotIn("| in progress |", b35)
        # B-35 must no longer sit in the Active / Tracked table.
        active_section = bugs.split("## Fixed after `v0.4.0`", 1)[0]
        self.assertNotIn("| B-35 |", active_section)

        ki = (REPO_ROOT / "KNOWN_ISSUES.md").read_text(encoding="utf-8")
        self.assertNotIn("### [KI-05]", ki)
        ki_lines = [ln for ln in ki.splitlines() if ln.startswith("| **KI-05**")]
        self.assertEqual(len(ki_lines), 1, "KNOWN_ISSUES.md must have one resolved KI-05 row")
        ki05 = ki_lines[0]
        self.assertIn("Resolved and live-verified since Wave 3 / `v0.7.0`", ki05)
        self.assertIn("re-verified in `v0.8.0`", ki05)
        self.assertIn("phx-boot-state=2", ki05)
        self.assertIn("phx-debug=No", ki05)
        self.assertNotIn("live acceptance pending owner approval", ki)
        self.assertNotIn("Still required before removing `phxdebug=1`", ki)

    def test_roadmap_wave7_landed_and_active_lanes(self) -> None:
        rm = (DOCS_DIR / "roadmap.md").read_text(encoding="utf-8")
        for needle in (
            "Wave 7A+7B is landed offline on `main`",
            "awaiting Wave 7 live acceptance",
            "PR `#156`–`#162`",
            "P10-1",
            "P10-3a",
            "P11-1",
            "P12-1",
            "P12-2",
            "P12-3",
            "P13-D",
            "Wave 7C",
            "P10-2",
            "P10-3b",
            "P11-2",
            "P12-2b",
            "P13-E",
            "NVMTL_AIR_COMPILER_PHASE15=1",
            "Explicitly Out of Scope / Deferred",
            "External display bring-up",
            "S3 / S0ix system sleep/wake",
            "WAVE7-ACCEPTANCE-RUNBOOK.md",
            "RELEASE-v0.9.0-DRAFT.md",
        ):
            self.assertIn(needle, rm, f"docs/roadmap.md missing {needle!r}")
        self.assertIsNone(PERSONAL_PATH_RE.search(rm))
        self.assertNotIn("Library/Caches/nvmtl", rm)

    def test_kkext_build_remains_36_in_source(self) -> None:
        tables = (REPO_ROOT / "src/phxbringup/v2/PhxV2Tables.h").read_text(encoding="utf-8")
        match = re.search(r"\bkKextBuild\s*=\s*(\d+)\s*;", tables)
        self.assertIsNotNone(match)
        assert match is not None
        self.assertEqual(int(match.group(1)), 36)

    def test_wave18b_fc_default_off_and_gate_parity_contract(self) -> None:
        """Wave 18B (Item 272): NVMTL_AIR_COMPILER_FC stays exact-"1" default-OFF (no default flip in this
        wave), FC=0 overrides PHASE15=1, the G1 mirror gate delegates to the loader gate, and the FC
        readiness doc records the graduation criteria."""
        loader = (REPO_ROOT / "src/nmplugin/nvmtl_air_nir_loader.c").read_text(encoding="utf-8")
        g1 = (REPO_ROOT / "src/nmplugin/nvmtl_native_render_g1_runtime.c").read_text(encoding="utf-8")
        self.assertIn("int nvmtl_air_nir_fc_selected(const char *phase15_env, const char *fc_env)", loader)
        self.assertIn("if (granular_env[0] == '0' && granular_env[1] == '\\0')", loader)
        self.assertIn("return nvmtl_air_nir_fc_selected(phase15_env, fc_env);", g1)
        self.assertIn("air_fc_metadata_types_supported", loader)
        doc = (REPO_ROOT / "docs/wave18b-fc-readiness.md").read_text(encoding="utf-8")
        for tok in (
            "Wave 18B", "Item 272", "NVMTL_AIR_COMPILER_FC", "default-OFF", "FC=0",
            "G1", "G2", "parity", "double", "struct", "air.static_init",
            "fc_matrix", "GO", "NO-GO", "kKextBuild=36",
        ):
            self.assertIn(tok, doc, f"docs/wave18b-fc-readiness.md missing {tok!r}")
        self.assertIsNone(PERSONAL_PATH_RE.search(doc))


if __name__ == "__main__":
    unittest.main()
