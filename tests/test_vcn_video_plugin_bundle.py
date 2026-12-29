#!/usr/bin/env python3
"""Offline unit tests for src/vcn_plugin_bundle/ (Item 153 + UU host encoder path).

Validates:
  1. PhxVcnVideoDecoder.bundle Info.plist schema parity against macOS stock
     /System/Library/Video/Plug-Ins/AV1DecoderSW.bundle/Contents/Info.plist
     (plus hardware-accelerated keys used by Apple's HW VideoToolbox plug-ins).
  2. Default 5 clear decoder FourCC entries (avc1, avc3, hvc1, hev1, av01), no FairPlay
     protected FourCCs, optional opt-in --enable-vp09 diagnostic decoder entry, and two
     static hardware videoencoder entries (avc1, hvc1) for UURemoteServer/VTEncoderXPCService.
  3. Built Mach-O MH_BUNDLE symbols (`nm -gU`), minimal framework links (`otool -L`),
     and `codesign --verify --deep --strict`.
  4. Runtime C policy & shim invariants via a tiny offline host harness (no GPU/VCN
     submissions, no live system mutations):
       - WindowServer exclusion (PhxVcnPluginProcessAllowed)
       - NVMTL_VCNVT=0 kill switch overrides conf / legacy spellings
       - nvrm610.conf fallback for cold processes before NVMTLDriver maps
       - Root-owned safety check rejects user-owned files, symlinks, and ".." paths
       - Fail-closed (-12906 decoder / -12908 encoder) CreateInstance when disabled,
         excluded, or unsupported codec
  5. Opt-in gen-cdhash-manifest.py `--video-plugin-bundle` integration while
     keeping default TRUST_IMAGES / live 8-CDHash behavior 100% unchanged.
  6. Guardrail checks: build script refuses live /Library/Video/Plug-Ins output
     and zero live mutations occur.
  7. Offline build of libphxvcnvt.dylib + exact nm -gU export-surface check
     (confirming _PhxVcnVtCreateInstance and _PhxVcnVtCreateEncoderInstance are exported
     alongside existing exports with zero unexpected symbols) and offline dlopen/dlsym
     resolution without invoking live IOKit/VCN hardware.
"""

from __future__ import annotations

import ctypes
import importlib.util
import os
import plistlib
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

_TESTS_DIR = Path(__file__).resolve().parent
if str(_TESTS_DIR) not in __import__("sys").path:
    __import__("sys").path.insert(0, str(_TESTS_DIR))
import nullarc_offline_host_fixture as offline_host_fixture

# Item 457 hostfix: explicit fixed host fixture + counting stubs + subprocess guard.
HOST_FIXTURE_ENV = offline_host_fixture.install_test_environment()

REPO_ROOT = Path(__file__).resolve().parent.parent
BUNDLE_SRC_DIR = REPO_ROOT / "src" / "vcn_plugin_bundle"
BUILD_SCRIPT = BUNDLE_SRC_DIR / "build_bundle.sh"
SHIM_C = BUNDLE_SRC_DIR / "phx_vcn_cm_plugin.c"
STOCK_AV1_PLIST = Path("/System/Library/Video/Plug-Ins/AV1DecoderSW.bundle/Contents/Info.plist")
LIVE_VIDEO_PLUGINS = Path("/Library/Video/Plug-Ins")
GEN_CDHASH_SCRIPT = REPO_ROOT / "tools" / "security" / "gen-cdhash-manifest.py"
BUILD_PHXVCNVT_SCRIPT = REPO_ROOT / "src" / "nmplugin" / "build-phxvcnvt.sh"

EXPECTED_DEFAULT_FOURCCS = ("avc1", "avc3", "hvc1", "hev1", "av01")
EXPECTED_DEFAULT_ENCODER_FOURCCS = ("avc1", "hvc1")
FORBIDDEN_DRM_FOURCCS = {"drmi", "zavc", "cavc", "qavc", "qhvc", "chvc", "ohvc", "qvp9", "qav1"}
EXPECTED_LIBPHXVCNVT_EXPORTS = frozenset(
    {
        "_NMXVT_Register",
        "_NVEncVT_Register",
        "_PhxVcnVtCreateEncoderInstance",
        "_PhxVcnVtCreateInstance",
        "_PhxVcnVtDecoderAbiAvailable",
        "_PhxVcnVtEncoderAbiAvailable",
        "_PhxVcnVtEncoderFactoryCalls",
        "_PhxVcnVtFactoryCalls",
        "_PhxVcnVtIsEncoderRegistered",
        "_PhxVcnVtIsRegistered",
        "_PhxVcnVtLastDeclineReason",
        "_PhxVcnVtLiveDecoderObjects",
        "_PhxVcnVtLiveEncoderObjects",
        "_PhxVcnVtProfileSupported",
        "_PhxVcnVtResetDiagnostics",
        "_PhxVcnVtResetEncoderDiagnostics",
        "_PhxVcnVtSetTestEncodeTransport",
        "_PhxVcnVtSetTestTransport",
        "_PhxVcnVtSupportedCodecCalls",
    }
)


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

        # Build default bundle (5 clear decoder codecs + 2 hardware encoder entries).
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

        # A second shim points at a root-owned regular file that exists but is not a provider
        # with PhxVcnVtCreateEncoderInstance (/bin/sh). This lets the gate + root-owned path
        # check succeed and exercises the missing-provider/missing-symbol fail-closed path.
        cls.missing_provider_dylib = cls.tmpdir / "libphx_vcn_cm_plugin_missing_provider.dylib"
        cc_mp = _run(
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
                '-DPHX_VCN_PLUGIN_DEFAULT_DYLIB="/bin/sh"',
                f'-DPHX_VCN_PLUGIN_DEFAULT_CONF="{cls.tmpdir / "missing_nvrm610.conf"}"',
                "-o",
                str(cls.missing_provider_dylib),
                str(SHIM_C),
                "-framework",
                "CoreFoundation",
                "-framework",
                "VideoToolbox",
            ]
        )
        if cc_mp.returncode != 0:
            raise RuntimeError(
                f"compiling missing-provider test dylib failed:\n{cc_mp.stdout}\n{cc_mp.stderr}"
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
                self.assertIn(
                    impl["CMClassID"],
                    (
                        "com.apple.videotoolbox.videodecoder",
                        "com.apple.videotoolbox.videoencoder",
                    ),
                )
                self.assertIsInstance(impl["CMClassImplementationVersion"], int)
                self.assertIsInstance(impl["CMExecutableArchitectures"], list)
                self.assertIn("x86_64", impl["CMExecutableArchitectures"])

    def test_02_default_codecs_hw_flags_and_no_fairplay_fourccs(self) -> None:
        data = plistlib.loads(self.default_plist.read_bytes())
        impls = data["CMClassImplementations"]
        decoder_impls = [
            im for im in impls if im["CMClassID"] == "com.apple.videotoolbox.videodecoder"
        ]
        encoder_impls = [
            im for im in impls if im["CMClassID"] == "com.apple.videotoolbox.videoencoder"
        ]
        self.assertEqual(len(decoder_impls), 5)
        self.assertEqual(len(encoder_impls), 2)
        self.assertEqual(len(impls), 7)
        codecs = []
        ids = set()
        for impl in impls:
            self.assertIn(
                impl["CMClassID"],
                (
                    "com.apple.videotoolbox.videodecoder",
                    "com.apple.videotoolbox.videoencoder",
                ),
            )
            expected_factory = (
                "PhxVcnVideoDecoder_CreateInstance"
                if impl["CMClassID"] == "com.apple.videotoolbox.videodecoder"
                else "PhxVcnVideoEncoder_CreateInstance"
            )
            self.assertEqual(impl["CMFactoryFunction"], expected_factory)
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
            if impl["CMClassID"] == "com.apple.videotoolbox.videodecoder":
                codecs.append(codec)

        self.assertEqual(tuple(codecs), EXPECTED_DEFAULT_FOURCCS)
        self.assertNotIn("vp09", codecs)
        encoder_codecs = [im["CMMatchingInfo"]["VTCodecType"] for im in encoder_impls]
        self.assertEqual(tuple(encoder_codecs), EXPECTED_DEFAULT_ENCODER_FOURCCS)
        for encoder in encoder_impls:
            self.assertEqual(encoder["CMMatchingInfo"]["VTQualityRating"], 90)
            selection = encoder["SupportedSelectionProperties"]
            self.assertEqual(selection["EnableLowLatencyRateControl"], [True, False])
            if encoder["CMMatchingInfo"]["VTCodecType"] == "avc1":
                self.assertEqual(selection["ProfileLevel"], ["H264_Baseline_AutoLevel",
                                 "H264_Main_AutoLevel", "H264_High_AutoLevel"])
            else:
                self.assertEqual(encoder["CMMatchingInfo"]["VTSupportedProfileArray"], [1, 2])
                self.assertEqual(selection["ProfileLevel"], ["HEVC_Main_AutoLevel",
                                 "HEVC_Main10_AutoLevel"])
        # Release-gate parity: the default bundle advertises exactly 5 clear decoder codecs (no
        # vp09 diagnostic entry, no protected DRM entries) plus the 2 hardware encoder entries,
        # and the Info.plist template itself carries no literal vp09 entry (only the placeholder).
        template = (BUNDLE_SRC_DIR / "Info.plist.in").read_text(encoding="utf-8")
        self.assertIn("@OPTIONAL_VP09_ENTRY@", template)
        self.assertNotIn("phxvcnvt.plugin.vp09", template)
        self.assertNotIn("VP9 (vp09)", template)
        self.assertEqual(
            [im["CMClassImplementationID"] for im in decoder_impls],
            [
                "org.nullarc.phxvcnvt.plugin.avc1",
                "org.nullarc.phxvcnvt.plugin.avc3",
                "org.nullarc.phxvcnvt.plugin.hvc1",
                "org.nullarc.phxvcnvt.plugin.hev1",
                "org.nullarc.phxvcnvt.plugin.av01",
            ],
        )
        self.assertEqual(
            [im["CMClassImplementationID"] for im in encoder_impls],
            [
                "org.nullarc.phxvcnvt.plugin.encoder.avc",
                "org.nullarc.phxvcnvt.plugin.encoder.hevc",
            ],
        )
        for impl in encoder_impls:
            self.assertIn("VTEncoderName", impl)
            self.assertIn("VTCodecName", impl)

    def test_03_optional_vp09_flag_and_custom_rating(self) -> None:
        lint = _run(["plutil", "-lint", str(self.vp09_plist)])
        self.assertEqual(lint.returncode, 0, lint.stdout + lint.stderr)

        data = plistlib.loads(self.vp09_plist.read_bytes())
        impls = data["CMClassImplementations"]
        decoder_impls = [
            im for im in impls if im["CMClassID"] == "com.apple.videotoolbox.videodecoder"
        ]
        encoder_impls = [
            im for im in impls if im["CMClassID"] == "com.apple.videotoolbox.videoencoder"
        ]
        codecs = [im["CMMatchingInfo"]["VTCodecType"] for im in decoder_impls]
        self.assertEqual(tuple(codecs), EXPECTED_DEFAULT_FOURCCS + ("vp09",))
        self.assertEqual(len(decoder_impls), 6)
        self.assertEqual(len(encoder_impls), 2)
        self.assertEqual(len(impls), 8)
        for im in impls:
            self.assertEqual(im["CMMatchingInfo"]["VTRating"], 1200)
            self.assertIs(im["CMMatchingInfo"]["VTIsHardwareAccelerated"], True)
        # The single experimental vp09 entry carries stable metadata and no Apple GVA keys.
        vp09 = data["CMClassImplementations"][-1]
        self.assertEqual(vp09["CMClassID"], "com.apple.videotoolbox.videodecoder")
        self.assertEqual(vp09["CMClassImplementationID"], "org.nullarc.phxvcnvt.plugin.vp09")
        self.assertEqual(vp09["CMFactoryFunction"], "PhxVcnVideoDecoder_CreateInstance")
        self.assertEqual(vp09["CMExecutableArchitectures"], ["x86_64"])
        self.assertNotIn("CMDependencies", vp09)
        ids = [im["CMClassImplementationID"] for im in impls]
        self.assertEqual(len(ids), len(set(ids)))
        # Cross-check the exact schema against the stock AV1DecoderSW bundle when present.
        if STOCK_AV1_PLIST.is_file():
            stock = plistlib.loads(STOCK_AV1_PLIST.read_bytes())
            stock_impl = stock["CMClassImplementations"][0]
            self.assertTrue(set(stock_impl.keys()).issubset(vp09.keys()))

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
        self.assertIn("_PhxVcnVideoEncoder_CreateInstance", exported)
        self.assertIn("_PhxVcnPluginProcessAllowed", exported)
        self.assertIn("_PhxVcnPluginEncoderProcessAllowed", exported)
        self.assertIn("_PhxVcnPluginEncoderEnabled", exported)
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

    def test_04b_optional_vp09_bundle_macho_exports_and_codesign(self) -> None:
        # The opt-in --enable-vp09 bundle must be a fully valid MH_BUNDLE: same Mach-O type,
        # CMFactoryFunction export surface, minimal framework links, and strict codesign as the
        # default 5-codec release bundle (ready for an isolated owner-approved live experiment).
        vp09_bin = self.vp09_bundle / "Contents" / "MacOS" / "PhxVcnVideoDecoder"
        ft = _run(["file", str(vp09_bin)])
        self.assertEqual(ft.returncode, 0, ft.stderr)
        self.assertIn("Mach-O 64-bit bundle x86_64", ft.stdout)

        nm = _run(["nm", "-gU", str(vp09_bin)])
        self.assertEqual(nm.returncode, 0, nm.stderr)
        exported = {line.split()[-1] for line in nm.stdout.splitlines() if line.strip()}
        for sym in (
            "_PhxVcnVideoDecoder_CreateInstance",
            "_PhxVcnVideoDecoder_EnsureRegistered",
            "_PhxVcnVideoEncoder_CreateInstance",
            "_PhxVcnPluginProcessAllowed",
            "_PhxVcnPluginEvaluateGateWithConf",
        ):
            self.assertIn(sym, exported)

        ot = _run(["otool", "-L", str(vp09_bin)])
        self.assertEqual(ot.returncode, 0, ot.stderr)
        self.assertIn("CoreFoundation.framework", ot.stdout)
        self.assertIn("VideoToolbox.framework", ot.stdout)
        self.assertNotIn("libphxvcnvt", ot.stdout)
        self.assertNotIn("NVMTLDriver", ot.stdout)

        cs = _run(["codesign", "--verify", "--deep", "--strict", str(self.vp09_bundle)])
        self.assertEqual(cs.returncode, 0, cs.stdout + cs.stderr)
        # Default bundle binary and vp09 bundle binary are the same shim (shim accepts vp09 via
        # PHXVCNVT_NO_VP9-gated allowlist); only Info.plist differs.
        self.assertNotEqual(
            (self.default_bundle / "Contents" / "Info.plist").read_bytes(),
            self.vp09_plist.read_bytes(),
        )

    def test_05_windowserver_exclusion_and_gate_kill_switch(self) -> None:
        lib = ctypes.CDLL(str(self.test_dylib))
        lib.PhxVcnPluginProcessAllowed.argtypes = [ctypes.c_char_p]
        lib.PhxVcnPluginProcessAllowed.restype = ctypes.c_int
        lib.PhxVcnPluginEncoderProcessAllowed.argtypes = [ctypes.c_char_p]
        lib.PhxVcnPluginEncoderProcessAllowed.restype = ctypes.c_int
        lib.PhxVcnPluginEncoderEnabled.restype = ctypes.c_int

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

        lib.PhxVcnVideoEncoder_CreateInstance.argtypes = [
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.POINTER(ctypes.c_void_p),
        ]
        lib.PhxVcnVideoEncoder_CreateInstance.restype = ctypes.c_int32

        # WindowServer is strictly excluded; browser/player/XPC processes are allowed.
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(b"WindowServer"), 0)
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(b""), 0)
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(None), 0)
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(b"VTDecoderXPCService"), 1)
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(b"Google Chrome Helper (GPU)"), 1)
        self.assertEqual(lib.PhxVcnPluginProcessAllowed(b"com.apple.WebKit.GPU"), 1)
        for name in (b"NormalApp", b"UURemoteServer", b"VTEncoderXPCService"):
            self.assertEqual(lib.PhxVcnPluginEncoderProcessAllowed(name), 1)
        for name in (None, b"", b"WindowServer", b"VTDecoderXPCService"):
            self.assertEqual(lib.PhxVcnPluginEncoderProcessAllowed(name), 0)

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
            self.assertEqual(lib.PhxVcnPluginEncoderEnabled(), 1)
            os.environ["PHXVCNVT_NO_ENCODER"] = "1"
            self.assertEqual(lib.PhxVcnPluginEncoderEnabled(), 0)
            out_disabled = ctypes.c_void_p(0x9abc)
            self.assertEqual(lib.PhxVcnVideoEncoder_CreateInstance(
                _fourcc("avc1"), None, ctypes.byref(out_disabled)), -12908)
            self.assertIsNone(out_disabled.value)
            os.environ.pop("PHXVCNVT_NO_ENCODER", None)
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

            # Encoder CreateInstance mirrors the decoder's fail-closed contract with -12908.
            self.assertEqual(
                lib.PhxVcnVideoEncoder_CreateInstance(_fourcc("avc1"), None, None),
                -12909,
            )
            out_enc = ctypes.c_void_p(0x2468)
            rc_enc_disabled = lib.PhxVcnVideoEncoder_CreateInstance(
                _fourcc("avc1"), None, ctypes.byref(out_enc)
            )
            self.assertEqual(rc_enc_disabled, -12908)
            self.assertIsNone(out_enc.value)

            # Protected DRM FourCC fails closed even when NVMTL_VCNVT=1, and unsupported codecs
            # (no VP9/AV1 encoder in VCN) fail closed before any delegate load.
            os.environ["NVMTL_VCNVT"] = "1"
            out_ptr = ctypes.c_void_p(0x5678)
            rc_drm = lib.PhxVcnVideoDecoder_CreateInstance(
                _fourcc("drmi"), None, ctypes.byref(out_ptr)
            )
            self.assertEqual(rc_drm, -12906)
            self.assertIsNone(out_ptr.value)
            for bad_codec in ("drmi", "vp09", "av01", "avc3", "hev1"):
                out_enc = ctypes.c_void_p(0x9abc)
                rc_bad = lib.PhxVcnVideoEncoder_CreateInstance(
                    _fourcc(bad_codec), None, ctypes.byref(out_enc)
                )
                self.assertEqual(rc_bad, -12908, bad_codec)
                self.assertIsNone(out_enc.value)
            out_enc = ctypes.c_void_p(0xdef0)
            rc_enc_missing = lib.PhxVcnVideoEncoder_CreateInstance(
                _fourcc("avc1"), None, ctypes.byref(out_enc)
            )
            self.assertEqual(rc_enc_missing, -12908)
            self.assertIsNone(out_enc.value)

            # Gate enabled + root-owned path accepted, but the provider has no VCN factory
            # symbol (or dlopen fails): encoder factory must fail closed with -12908.
            mp = ctypes.CDLL(str(self.missing_provider_dylib))
            mp.PhxVcnVideoEncoder_CreateInstance.argtypes = [
                ctypes.c_uint32,
                ctypes.c_void_p,
                ctypes.POINTER(ctypes.c_void_p),
            ]
            mp.PhxVcnVideoEncoder_CreateInstance.restype = ctypes.c_int32
            os.environ["NVMTL_VCNVT"] = "1"
            out_enc = ctypes.c_void_p(0x1357)
            rc_mp = mp.PhxVcnVideoEncoder_CreateInstance(
                _fourcc("avc1"), None, ctypes.byref(out_enc)
            )
            self.assertEqual(rc_mp, -12908)
            self.assertIsNone(out_enc.value)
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
        # Verify the offline build never created or modified PhxVcnVideoDecoder.bundle in the live directory.
        # (A live NullArc host may already have the bundle installed prior to running offline tests.)
        if self.live_plugins_before is None or "PhxVcnVideoDecoder.bundle" not in self.live_plugins_before:
            self.assertFalse((LIVE_VIDEO_PLUGINS / "PhxVcnVideoDecoder.bundle").exists())

    def test_08_libphxvcnvt_exports_and_dlsym_create_instance_offline(self) -> None:
        # Build libphxvcnvt.dylib offline into tmpdir (-Wall -Wextra -Werror enforced by script).
        dylib_path = self.tmpdir / "libphxvcnvt.dylib"
        res = _run(["sh", str(BUILD_PHXVCNVT_SCRIPT), str(dylib_path)])
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertEqual(res.stderr.strip(), "", f"unexpected compiler output:\n{res.stderr}")
        self.assertTrue(dylib_path.is_file())

        # Verify exact exported symbol surface: _PhxVcnVtCreateInstance and
        # _PhxVcnVtCreateEncoderInstance exported cleanly alongside the existing exports, with
        # zero unexpected symbols (internal helpers remain hidden).
        nm = _run(["nm", "-gU", str(dylib_path)])
        self.assertEqual(nm.returncode, 0, nm.stderr)
        exported_entries = []
        for line in nm.stdout.splitlines():
            parts = line.split()
            if len(parts) >= 3:
                exported_entries.append((parts[1], parts[2]))
        exported_syms = {sym for _, sym in exported_entries}
        self.assertIn(("T", "_PhxVcnVtCreateInstance"), exported_entries)
        self.assertIn(("T", "_PhxVcnVtCreateEncoderInstance"), exported_entries)
        self.assertEqual(
            exported_syms,
            EXPECTED_LIBPHXVCNVT_EXPORTS,
            f"unexpected export delta: extra={sorted(exported_syms - EXPECTED_LIBPHXVCNVT_EXPORTS)} "
            f"missing={sorted(EXPECTED_LIBPHXVCNVT_EXPORTS - exported_syms)}",
        )
        self.assertNotIn("_PhxVcnVtSetTestRealOpener", exported_syms)
        self.assertNotIn("_PhxVcnVtVp9Disabled", exported_syms)
        self.assertNotIn("_PhxVcnVtAv1Disabled", exported_syms)

        # Verify dlopen + dlsym("PhxVcnVtCreateInstance") and dlsym("NMXVT_Register") resolve to
        # non-NULL pointers offline via a small C helper using the exact RTLD_NOW | RTLD_LOCAL
        # flags from phx_vcn_cm_plugin.c, plus pure fail-closed ABI checks that never touch IOKit.
        probe_c = self.tmpdir / "probe_dlsym.c"
        probe_bin = self.tmpdir / "probe_dlsym"
        probe_c.write_text(
            """
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

typedef int32_t (*CreateInstanceFn)(uint32_t codec, CFAllocatorRef allocator, void **instanceOut);
typedef int (*RegisterFn)(int rating);

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: probe_dlsym <dylib>\\n");
        return 2;
    }
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "dlopen failed: %s\\n", dlerror());
        return 3;
    }
    CreateInstanceFn create_fn = (CreateInstanceFn)dlsym(h, "PhxVcnVtCreateInstance");
    CreateInstanceFn create_encoder_fn =
        (CreateInstanceFn)dlsym(h, "PhxVcnVtCreateEncoderInstance");
    RegisterFn reg_fn = (RegisterFn)dlsym(h, "NMXVT_Register");
    if (!create_fn) {
        fprintf(stderr, "dlsym(PhxVcnVtCreateInstance) returned NULL\\n");
        dlclose(h);
        return 4;
    }
    if (!create_encoder_fn) {
        fprintf(stderr, "dlsym(PhxVcnVtCreateEncoderInstance) returned NULL\\n");
        dlclose(h);
        return 5;
    }
    if (!reg_fn) {
        fprintf(stderr, "dlsym(NMXVT_Register) returned NULL\\n");
        dlclose(h);
        return 5;
    }
    /* Pure validation paths only (never probes IOKit or VCN hardware):
     *   1. NULL instanceOut returns kVTVideoDecoderBadDataErr (-12909) before codec/transport checks.
     *   2. Unsupported FourCC ('drmi') returns kVTCouldNotFindVideoDecoderErr (-12906) before
     *      transport checks.
     *   3. Encoder NULL instanceOut returns kVTParameterErr (-12902); unsupported codec and a
     *      disabled VCN gate (NVMTL_VCNVT=0) fail closed with kVTCouldNotFindVideoEncoderErr (-12908).
     */
    int32_t rc_null = create_fn(0x61766331u, NULL, NULL);
    if (rc_null != -12909) {
        fprintf(stderr, "unexpected rc for NULL instanceOut: %d\\n", rc_null);
        dlclose(h);
        return 6;
    }
    void *out_obj = (void *)0x1234;
    int32_t rc_drm = create_fn(0x64726d69u, NULL, &out_obj);
    if (rc_drm != -12906 || out_obj != NULL) {
        fprintf(stderr, "unexpected rc/out for 'drmi': rc=%d out=%p\\n", rc_drm, out_obj);
        dlclose(h);
        return 7;
    }
    int32_t rc_enc_null = create_encoder_fn(0x61766331u, NULL, NULL);
    if (rc_enc_null != -12902) {
        fprintf(stderr, "unexpected encoder rc for NULL instanceOut: %d\\n", rc_enc_null);
        dlclose(h);
        return 8;
    }
    void *out_enc = (void *)0x1234;
    int32_t rc_enc_bad = create_encoder_fn(0x76703039u, NULL, &out_enc);
    if (rc_enc_bad != -12908 || out_enc != NULL) {
        fprintf(stderr, "unexpected encoder rc/out for 'vp09': rc=%d out=%p\\n", rc_enc_bad,
                out_enc);
        dlclose(h);
        return 9;
    }
    out_enc = (void *)0x1234;
    int32_t rc_enc_disabled = create_encoder_fn(0x61766331u, NULL, &out_enc);
    if (rc_enc_disabled != -12908 || out_enc != NULL) {
        fprintf(stderr, "unexpected disabled encoder rc/out for 'avc1': rc=%d out=%p\\n",
                rc_enc_disabled, out_enc);
        dlclose(h);
        return 10;
    }
    dlclose(h);
    return 0;
}
""".lstrip(),
            encoding="utf-8",
        )
        cc_probe = _run(
            [
                "xcrun",
                "clang",
                "-arch",
                "x86_64",
                "-O1",
                "-Wall",
                "-Wextra",
                "-Werror",
                str(probe_c),
                "-o",
                str(probe_bin),
            ]
        )
        self.assertEqual(cc_probe.returncode, 0, cc_probe.stdout + cc_probe.stderr)
        self.assertEqual(cc_probe.stderr.strip(), "", cc_probe.stderr)

        # Run probe in a clean env (NVMTL_VCNVT=0) so no live hardware probe can ever run.
        clean_env = {
            k: v
            for k, v in os.environ.items()
            if k not in ("NVMTL_VCNVT", "NVMTL_VCN_VT", "NMXVT", "PHXVCNVT_REAL")
        }
        clean_env["NVMTL_VCNVT"] = "0"
        probe_res = _run([str(probe_bin), str(dylib_path)], env=clean_env)
        self.assertEqual(probe_res.returncode, 0, probe_res.stdout + probe_res.stderr)

        # Also check ctypes dlsym lookup directly from Python (no invocation of hardware paths).
        vcn_lib = ctypes.CDLL(str(dylib_path))
        create_sym = getattr(vcn_lib, "PhxVcnVtCreateInstance", None)
        self.assertIsNotNone(create_sym)
        self.assertNotEqual(ctypes.cast(create_sym, ctypes.c_void_p).value, 0)
        create_encoder_sym = getattr(vcn_lib, "PhxVcnVtCreateEncoderInstance", None)
        self.assertIsNotNone(create_encoder_sym)
        self.assertNotEqual(ctypes.cast(create_encoder_sym, ctypes.c_void_p).value, 0)

    def test_09_staged_plugin_discovery_boundary_offline(self) -> None:
        """Document the stock VideoToolbox discovery boundary without live installation.

        CoreMedia's static plug-in scan is expected to use system plugin directories
        (/System/Library/Video/Plug-Ins and /Library/Video/Plug-Ins). A staged bundle placed
        under a temporary HOME/Library/Video/Plug-Ins or an app bundle's PlugIns /
        Library/Video/Plug-Ins / Resources directories is not discovered by a fresh
        VTCopyVideoEncoderList process on this macOS build. We give the staged copy unique
        CMClassImplementationIDs so a live installed bundle cannot satisfy the probe by
        accident, and keep NVMTL_VCNVT=0 so no dynamic NVMTLDriver registration can mask the
        result. Therefore ordinary selection/factory reach of the new static encoder entries
        cannot be exercised offline without an owner-approved installation; this regression
        only pins the current no-live-install boundary and fails loudly if macOS adds one of
        these staged scan locations.
        """
        staged_root = self.tmpdir / "staged_discovery"
        staged_root.mkdir()
        probe_bundle = staged_root / "PhxVcnStagedProbe.bundle"
        shutil.copytree(self.default_bundle, probe_bundle)
        plist_path = probe_bundle / "Contents" / "Info.plist"
        plist_data = plistlib.loads(plist_path.read_bytes())
        plist_data["CFBundleIdentifier"] = "org.nullarc.PhxVcnStagedProbe"
        for impl in plist_data["CMClassImplementations"]:
            if impl.get("CMClassID") == "com.apple.videotoolbox.videoencoder":
                impl["CMClassImplementationID"] = impl["CMClassImplementationID"].replace(
                    "org.nullarc.phxvcnvt.plugin.encoder.",
                    "org.nullarc.stagedprobe.plugin.encoder.",
                )
        plist_path.write_bytes(plistlib.dumps(plist_data, fmt=plistlib.FMT_XML))
        resign = _run(
            [
                "codesign",
                "--force",
                "--sign",
                "-",
                "--identifier",
                "org.nullarc.PhxVcnStagedProbe",
                str(probe_bundle),
            ]
        )
        self.assertEqual(resign.returncode, 0, resign.stdout + resign.stderr)

        home_dir = staged_root / "home"
        user_plugin_parent = home_dir / "Library" / "Video" / "Plug-Ins"
        user_plugin_parent.mkdir(parents=True)
        shutil.copytree(probe_bundle, user_plugin_parent / probe_bundle.name)

        app_contents = staged_root / "Probe.app" / "Contents"
        (app_contents / "MacOS").mkdir(parents=True)
        for rel in (
            ("PlugIns",),
            ("Library", "Video", "Plug-Ins"),
            ("Resources",),
        ):
            parent = app_contents.joinpath(*rel)
            parent.mkdir(parents=True, exist_ok=True)
            shutil.copytree(probe_bundle, parent / probe_bundle.name)

        probe_c = staged_root / "probe_discovery.c"
        probe_bin = staged_root / "probe_discovery"
        probe_c.write_text(
            """
#include <CoreFoundation/CoreFoundation.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdio.h>

int main(void) {
    for (int pass = 0; pass < 2; ++pass) {
        CFArrayRef list = NULL;
        OSStatus st = VTCopyVideoEncoderList(NULL, &list);
        printf("pass=%d status=%d count=%ld\\n", pass, (int)st,
               list ? (long)CFArrayGetCount(list) : -1L);
        if (!list)
            continue;
        for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
            CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
            CFStringRef eid = (CFStringRef)CFDictionaryGetValue(d, kVTVideoEncoderList_EncoderID);
            if (!eid)
                continue;
            char id[256] = {0};
            if (CFStringGetCString(eid, id, sizeof(id), kCFStringEncodingUTF8))
                printf("id=%s\\n", id);
        }
        CFRelease(list);
    }
    return 0;
}
""".lstrip(),
            encoding="utf-8",
        )
        cc = _run(
            [
                "xcrun",
                "clang",
                "-arch",
                "x86_64",
                "-O1",
                "-Wall",
                "-Wextra",
                "-Werror",
                str(probe_c),
                "-framework",
                "CoreFoundation",
                "-framework",
                "VideoToolbox",
                "-o",
                str(probe_bin),
            ]
        )
        self.assertEqual(cc.returncode, 0, cc.stdout + cc.stderr)
        shutil.copy2(probe_bin, app_contents / "MacOS" / "probe_discovery")

        clean_env = {
            k: v
            for k, v in os.environ.items()
            if k not in ("NVMTL_VCNVT", "NVMTL_VCN_VT", "NMXVT", "PHXVCNVT_REAL")
        }
        clean_env["NVMTL_VCNVT"] = "0"
        clean_env["HOME"] = str(home_dir)
        clean_env["CFFIXED_USER_HOME"] = str(home_dir)

        for label, exe in (
            ("user_plugin_path", probe_bin),
            ("app_bundle_path", app_contents / "MacOS" / "probe_discovery"),
        ):
            res = _run([str(exe)], env=clean_env)
            self.assertEqual(res.returncode, 0, f"{label}: {res.stdout}{res.stderr}")
            self.assertIn(
                "id=com.apple.videotoolbox.videoencoder.h264",
                res.stdout,
                f"{label}: encoder list probe did not reach stock registry",
            )
            self.assertIn(
                "id=com.apple.videotoolbox.videoencoder.hevc.vcp",
                res.stdout,
                f"{label}: HEVC stock encoder missing",
            )
            self.assertNotIn(
                "stagedprobe",
                res.stdout,
                f"{label}: macOS unexpectedly discovered a staged VideoToolbox plug-in "
                "outside the system plugin directories; live-install discovery may now be "
                "testable and the unproven boundary should be revisited",
            )


if __name__ == "__main__":
    unittest.main()
