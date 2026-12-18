#!/usr/bin/env python3
"""Offline unit tests for src/vcn_plugin_bundle/ (Item 153).

Validates:
  1. PhxVcnVideoDecoder.bundle Info.plist schema parity against macOS stock
     /System/Library/Video/Plug-Ins/AV1DecoderSW.bundle/Contents/Info.plist
     (plus hardware-accelerated keys used by Apple's HW VideoToolbox plug-ins).
  2. Default 5 clear FourCC entries (avc1, avc3, hvc1, hev1, av01), no FairPlay
     protected FourCCs, and optional opt-in --enable-vp09 diagnostic entry.
  3. Built Mach-O MH_BUNDLE symbols (`nm -gU`), minimal framework links (`otool -L`),
     and `codesign --verify --deep --strict`.
  4. Runtime C policy & shim invariants via a tiny offline host harness (no GPU/VCN
     submissions, no live system mutations):
       - WindowServer exclusion (PhxVcnPluginProcessAllowed)
       - NVMTL_VCNVT=0 kill switch overrides conf / legacy spellings
       - nvrm610.conf fallback for cold processes before NVMTLDriver maps
       - Root-owned safety check rejects user-owned files, symlinks, and ".." paths
       - Fail-closed (-12906) CreateInstance when disabled, excluded, or unsupported codec
  5. Opt-in gen-cdhash-manifest.py `--video-plugin-bundle` integration while
     keeping default TRUST_IMAGES / live 8-CDHash behavior 100% unchanged.
  6. Guardrail checks: build script refuses live /Library/Video/Plug-Ins output
     and zero live mutations occur.
"""

from __future__ import annotations

import ctypes
import importlib.util
import os
import plistlib
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
BUNDLE_SRC_DIR = REPO_ROOT / "src" / "vcn_plugin_bundle"
BUILD_SCRIPT = BUNDLE_SRC_DIR / "build_bundle.sh"
SHIM_C = BUNDLE_SRC_DIR / "phx_vcn_cm_plugin.c"
STOCK_AV1_PLIST = Path("/System/Library/Video/Plug-Ins/AV1DecoderSW.bundle/Contents/Info.plist")
LIVE_VIDEO_PLUGINS = Path("/Library/Video/Plug-Ins")
GEN_CDHASH_SCRIPT = REPO_ROOT / "tools" / "security" / "gen-cdhash-manifest.py"

EXPECTED_DEFAULT_FOURCCS = ("avc1", "avc3", "hvc1", "hev1", "av01")
FORBIDDEN_DRM_FOURCCS = {"drmi", "zavc", "cavc", "qavc", "qhvc", "chvc", "ohvc", "qvp9", "qav1"}


def _run(argv, **kwargs):
    return subprocess.run(argv, capture_output=True, text=True, check=False, **kwargs)


def _fourcc(code: str) -> int:
    b = code.encode("ascii")
    assert len(b) == 4
    return (b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]


class TestVcnVideoPluginBundle(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._tmpdir_obj = tempfile.TemporaryDirectory(prefix="nullarc-vcn-plugin-test-")
        cls.tmpdir = Path(cls._tmpdir_obj.name)

        # Snapshot /Library/Video/Plug-Ins before tests to verify zero live mutations.
        cls.live_plugins_before = (
            sorted(p.name for p in LIVE_VIDEO_PLUGINS.iterdir())
            if LIVE_VIDEO_PLUGINS.is_dir()
            else None
        )

        # Build default bundle (5 clear codecs: avc1, avc3, hvc1, hev1, av01).
        cls.default_out = cls.tmpdir / "default"
        res = _run([str(BUILD_SCRIPT), "--out-dir", str(cls.default_out)])
        if res.returncode != 0:
            raise RuntimeError(
                f"build_bundle.sh failed ({res.returncode}):\n{res.stdout}\n{res.stderr}"
            )
        cls.default_bundle = cls.default_out / "PhxVcnVideoDecoder.bundle"
        cls.default_plist = cls.default_bundle / "Contents" / "Info.plist"
        cls.default_bin = cls.default_bundle / "Contents" / "MacOS" / "PhxVcnVideoDecoder"

        # Build opt-in vp09 diagnostic variant.
        cls.vp09_out = cls.tmpdir / "vp09"
        res_vp9 = _run(
            [str(BUILD_SCRIPT), "--out-dir", str(cls.vp09_out), "--enable-vp09", "--rating", "1200"]
        )
        if res_vp9.returncode != 0:
            raise RuntimeError(
                f"build_bundle.sh --enable-vp09 failed ({res_vp9.returncode}):\n"
                f"{res_vp9.stdout}\n{res_vp9.stderr}"
            )
        cls.vp09_bundle = cls.vp09_out / "PhxVcnVideoDecoder.bundle"
        cls.vp09_plist = cls.vp09_bundle / "Contents" / "Info.plist"

        # Also compile the shim as a small host dylib (pointing default dylib/conf to nonexistent
        # paths inside tmpdir so no live /Library/GPUBundles files are ever opened during unit tests)
        # for deterministic ctypes unit testing of gate / WindowServer / fail-closed semantics.
        cls.test_dylib = cls.tmpdir / "libphx_vcn_cm_plugin_test.dylib"
        cc_res = _run(
            [
                "xcrun",
                "clang",
                "-arch",
                "x86_64",
                "-dynamiclib",
                "-O1",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fvisibility=hidden",
                f"-I{REPO_ROOT / 'src'}",
                f'-DPHX_VCN_PLUGIN_DEFAULT_DYLIB="{cls.tmpdir / "missing_libphxvcnvt.dylib"}"',
                f'-DPHX_VCN_PLUGIN_DEFAULT_CONF="{cls.tmpdir / "missing_nvrm610.conf"}"',
                "-o",
                str(cls.test_dylib),
                str(SHIM_C),
                "-framework",
                "CoreFoundation",
                "-framework",
                "VideoToolbox",
            ]
        )
        if cc_res.returncode != 0:
            raise RuntimeError(
                f"compiling offline test dylib failed:\n{cc_res.stdout}\n{cc_res.stderr}"
            )

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmpdir_obj.cleanup()

    def test_01_info_plist_lints_and_matches_stock_av1_schema(self) -> None:
        lint = _run(["plutil", "-lint", str(self.default_plist)])
        self.assertEqual(lint.returncode, 0, lint.stdout + lint.stderr)

        data = plistlib.loads(self.default_plist.read_bytes())

        # Required top-level bundle keys matching AV1DecoderSW.bundle.
        required_top = {
            "CFBundleDevelopmentRegion",
            "CFBundleExecutable",
            "CFBundleIdentifier",
            "CFBundleInfoDictionaryVersion",
            "CFBundleName",
            "CFBundlePackageType",
            "CFBundleShortVersionString",
            "CFBundleSupportedPlatforms",
            "CFBundleVersion",
            "CMClassImplementations",
            "LSMinimumSystemVersion",
        }
        self.assertTrue(
            required_top.issubset(data.keys()),
            f"missing top-level keys: {required_top - set(data.keys())}",
        )
        self.assertEqual(data["CFBundlePackageType"], "BNDL")
        self.assertEqual(data["CFBundleExecutable"], "PhxVcnVideoDecoder")
        self.assertEqual(data["CFBundleIdentifier"], "org.nullarc.PhxVcnVideoDecoder")
        self.assertEqual(data["CFBundleSupportedPlatforms"], ["MacOSX"])

        # Cross-check exact schema against stock /System/Library/Video/Plug-Ins/AV1DecoderSW.bundle
        # when running on macOS.
        if STOCK_AV1_PLIST.is_file():
            stock = plistlib.loads(STOCK_AV1_PLIST.read_bytes())
            stock_impl = stock["CMClassImplementations"][0]
            stock_impl_keys = set(stock_impl.keys())
            for impl in data["CMClassImplementations"]:
                self.assertTrue(
                    stock_impl_keys.issubset(impl.keys()),
                    f"missing CMClassImplementations keys vs AV1DecoderSW: "
                    f"{stock_impl_keys - set(impl.keys())}",
                )
                self.assertEqual(impl["CMClassID"], stock_impl["CMClassID"])
                self.assertIsInstance(impl["CMClassImplementationVersion"], int)
                self.assertIsInstance(impl["CMExecutableArchitectures"], list)
                self.assertIn("x86_64", impl["CMExecutableArchitectures"])

    def test_02_default_codecs_hw_flags_and_no_fairplay_fourccs(self) -> None:
        data = plistlib.loads(self.default_plist.read_bytes())
        impls = data["CMClassImplementations"]
        codecs = []
        ids = set()
        for impl in impls:
            self.assertEqual(impl["CMClassID"], "com.apple.videotoolbox.videodecoder")
            self.assertEqual(impl["CMFactoryFunction"], "PhxVcnVideoDecoder_CreateInstance")
            # Must NOT depend on Apple GVA / Apple AVD IORegistry keys.
            self.assertNotIn("CMDependencies", impl)
            impl_id = impl["CMClassImplementationID"]
            self.assertNotIn(impl_id, ids, f"duplicate CMClassImplementationID: {impl_id}")
            ids.add(impl_id)

            match = impl["CMMatchingInfo"]
            codec = match["VTCodecType"]
            self.assertNotIn(codec, FORBIDDEN_DRM_FOURCCS)
            self.assertIs(match["VTIsHardwareAccelerated"], True)
            self.assertEqual(match["VTRating"], 1100)
            codecs.append(codec)

        self.assertEqual(tuple(codecs), EXPECTED_DEFAULT_FOURCCS)
        self.assertNotIn("vp09", codecs)

    def test_03_optional_vp09_flag_and_custom_rating(self) -> None:
        lint = _run(["plutil", "-lint", str(self.vp09_plist)])
        self.assertEqual(lint.returncode, 0, lint.stdout + lint.stderr)

        data = plistlib.loads(self.vp09_plist.read_bytes())
        codecs = [im["CMMatchingInfo"]["VTCodecType"] for im in data["CMClassImplementations"]]
        self.assertEqual(tuple(codecs), EXPECTED_DEFAULT_FOURCCS + ("vp09",))
        for im in data["CMClassImplementations"]:
            self.assertEqual(im["CMMatchingInfo"]["VTRating"], 1200)
            self.assertIs(im["CMMatchingInfo"]["VTIsHardwareAccelerated"], True)

    def test_04_macho_bundle_type_symbols_deps_and_codesign(self) -> None:
        # 1. File type must be Mach-O x86_64 bundle.
        ft = _run(["file", str(self.default_bin)])
        self.assertEqual(ft.returncode, 0, ft.stderr)
        self.assertIn("Mach-O 64-bit bundle x86_64", ft.stdout)

        # 2. Exported symbols must contain CMFactoryFunction and helper symbols.
        nm = _run(["nm", "-gU", str(self.default_bin)])
        self.assertEqual(nm.returncode, 0, nm.stderr)
        exported = {line.split()[-1] for line in nm.stdout.splitlines() if line.strip()}
        self.assertIn("_PhxVcnVideoDecoder_CreateInstance", exported)
        self.assertIn("_PhxVcnVideoDecoder_EnsureRegistered", exported)
        self.assertIn("_PhxVcnPluginProcessAllowed", exported)
        self.assertIn("_PhxVcnPluginPathIsRootOwnedSafe", exported)
        self.assertIn("_PhxVcnPluginEvaluateGateWithConf", exported)

        # 3. Minimal framework dependencies (never links libphxvcnvt directly, never links Metal/IOKit).
        ot = _run(["otool", "-L", str(self.default_bin)])
        self.assertEqual(ot.returncode, 0, ot.stderr)
        self.assertIn("CoreFoundation.framework", ot.stdout)
        self.assertIn("VideoToolbox.framework", ot.stdout)
        self.assertNotIn("libphxvcnvt", ot.stdout)
        self.assertNotIn("NVMTLDriver", ot.stdout)
        self.assertNotIn("Metal.framework", ot.stdout)

        # 4. Strict codesign verification.
        cs = _run(["codesign", "--verify", "--deep", "--strict", str(self.default_bundle)])
        self.assertEqual(cs.returncode, 0, cs.stdout + cs.stderr)

    def test_05_windowserver_exclusion_and_gate_kill_switch(self) -> None:
        lib = ctypes.CDLL(str(self.test_dylib))
        lib.PhxVcnPluginProcessAllowed.argtypes = [ctypes.c_char_p]
        lib.PhxVcnPluginProcessAllowed.restype = ctypes.c_int

        lib.PhxVcnPluginPathIsRootOwnedSafe.argtypes = [ctypes.c_char_p]
        lib.PhxVcnPluginPathIsRootOwnedSafe.restype = ctypes.c_int

        lib.PhxVcnPluginEvaluateGateWithConf.argtypes = [
            ctypes.c_char_p,
            ctypes.c_char_p,
            ctypes.c_int,
        ]
        lib.PhxVcnPluginEvaluateGateWithConf.restype = ctypes.c_int

        lib.PhxVcnVideoDecoder_CreateInstance.argtypes = [
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.POINTER(ctypes.c_void_p),
        ]
        lib.PhxVcnVideoDecoder_CreateInstance.restype = ctypes.c_int32

        # WindowServer is strictly excluded; browser/player/XPC processes are allowed.
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(b"WindowServer"), 0)
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(b""), 0)
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(None), 0)
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(b"VTDecoderXPCService"), 1)
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(b"Google Chrome Helper (GPU)"), 1)
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(b"com.apple.WebKit.GPU"), 1)

        # Root-owned safety check rejects user-owned files, symlinks, and ".." traversal.
        user_file = self.tmpdir / "user_owned.dylib"
        user_file.write_bytes(b"not root owned")
        symlink_file = self.tmpdir / "link.dylib"
        symlink_file.symlink_to(user_file)
        if os.geteuid() != 0:
            self.assertEqual(lib.PhxVcnPluginPathIsRootOwnedSafe(str(user_file).encode()), 0)
        self.assertEqual(lib.PhxVcnPluginPathIsRootOwnedSafe(str(symlink_file).encode()), 0)
        self.assertEqual(
            lib.PhxVcnPluginPathIsRootOwnedSafe(b"/Library/GPUBundles/../tmp/x.dylib"), 0
        )
        self.assertEqual(lib.PhxVcnPluginPathIsRootOwnedSafe(b"relative/path.dylib"), 0)

        # Conf-file fallback and NVMTL_VCNVT=0 kill-switch precedence.
        conf_on = self.tmpdir / "nvrm610_on.conf"
        conf_on.write_text("# comment\nNVMTL_COMPUTE_WAVE_SIZE=32\nNVMTL_VCNVT=1\n", encoding="utf-8")
        conf_off = self.tmpdir / "nvrm610_off.conf"
        conf_off.write_text("NVMTL_VCN_VT=1\nNVMTL_VCNVT=0\n", encoding="utf-8")

        gate_keys = ("NVMTL_VCNVT", "NVMTL_VCN_VT", "NMXVT", "PHXVCNVT_REAL")
        saved = {k: os.environ.get(k) for k in gate_keys}
        try:
            for k in gate_keys:
                os.environ.pop(k, None)

            # Cold process with nvrm610.conf NVMTL_VCNVT=1 -> allowed for VTDecoderXPCService,
            # still denied for WindowServer.
            self.assertEqual(
                lib.PhxVcnPluginEvaluateGateWithConf(
                    b"VTDecoderXPCService", str(conf_on).encode(), 0
                ),
                1,
            )
            self.assertEqual(
                lib.PhxVcnPluginEvaluateGateWithConf(b"WindowServer", str(conf_on).encode(), 0),
                0,
            )
            # Canonical NVMTL_VCNVT=0 in conf overrides legacy NVMTL_VCN_VT=1.
            self.assertEqual(
                lib.PhxVcnPluginEvaluateGateWithConf(
                    b"VTDecoderXPCService", str(conf_off).encode(), 0
                ),
                0,
            )
            # Env NVMTL_VCNVT=0 overrides conf NVMTL_VCNVT=1.
            os.environ["NVMTL_VCNVT"] = "0"
            self.assertEqual(
                lib.PhxVcnPluginEvaluateGateWithConf(
                    b"VTDecoderXPCService", str(conf_on).encode(), 0
                ),
                0,
            )

            # Fail-closed CreateInstance: NULL out ptr -> -12909; disabled or missing dylib -> -12906.
            self.assertEqual(
                lib.PhxVcnVideoDecoder_CreateInstance(_fourcc("avc1"), None, None),
                -12909,
            )
            out_ptr = ctypes.c_void_p(0x1234)
            rc = lib.PhxVcnVideoDecoder_CreateInstance(
                _fourcc("avc1"), None, ctypes.byref(out_ptr)
            )
            self.assertEqual(rc, -12906)
            self.assertIsNone(out_ptr.value)

            # Protected DRM FourCC fails closed even when NVMTL_VCNVT=1.
            os.environ["NVMTL_VCNVT"] = "1"
            out_ptr = ctypes.c_void_p(0x5678)
            rc_drm = lib.PhxVcnVideoDecoder_CreateInstance(
                _fourcc("drmi"), None, ctypes.byref(out_ptr)
            )
            self.assertEqual(rc_drm, -12906)
            self.assertIsNone(out_ptr.value)
        finally:
            for k, v in saved.items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v

    def test_06_gen_cdhash_manifest_opt_in_preserves_default_list(self) -> None:
        spec = importlib.util.spec_from_file_location("gen_cdhash_manifest", GEN_CDHASH_SCRIPT)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        # Default TRUST_IMAGES must remain untouched (9 paths -> 8 unique live CDHashes).
        self.assertEqual(len(mod.TRUST_IMAGES), 9)
        self.assertFalse(any("PhxVcnVideoDecoder" in p for p in mod.TRUST_IMAGES))

        # Our built signed bundle binary must parse cleanly and match `codesign -dvvv`.
        entry = mod.image_entry(str(self.default_bin))
        self.assertTrue(entry["signed"], entry)
        self.assertIs(entry["codesign_matches_parser"], True, entry)
        self.assertEqual(len(entry["cdhash_sha256_20"]), 40)

        # Opt-in --video-plugin-bundle includes our bundle binary in a fake-root manifest.
        fake_root = self.tmpdir / "fake_root"
        fake_root.mkdir(exist_ok=True)
        manifest_path = self.tmpdir / "manifest.json"
        res = _run(
            [
                "python3",
                str(GEN_CDHASH_SCRIPT),
                "--root",
                str(fake_root),
                "--video-plugin-bundle",
                str(self.default_bundle),
                "--json",
                str(manifest_path),
                "--quiet",
            ]
        )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        import json

        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        paths = [e["path"] for e in manifest["entries"]]
        self.assertIn(str(self.default_bin), paths)
        self.assertEqual(manifest["summary"]["parser_disagrees_with_codesign"], 0)

    def test_07_build_script_refuses_live_dir_and_zero_live_mutations(self) -> None:
        refused = _run([str(BUILD_SCRIPT), "--out-dir", "/Library/Video/Plug-Ins"])
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("refusing", refused.stderr.lower())

        live_plugins_after = (
            sorted(p.name for p in LIVE_VIDEO_PLUGINS.iterdir())
            if LIVE_VIDEO_PLUGINS.is_dir()
            else None
        )
        self.assertEqual(self.live_plugins_before, live_plugins_after)
        self.assertFalse((LIVE_VIDEO_PLUGINS / "PhxVcnVideoDecoder.bundle").exists())


if __name__ == "__main__":
    unittest.main()
