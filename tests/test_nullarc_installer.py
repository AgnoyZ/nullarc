#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline acceptance suite for tools/nullarc-ctl.sh (item #52).

Every live path is a temporary fake root and every mutating system command is
a recording mock reached through the documented ``*_BIN`` hooks.  The suite
asserts the safety invariants the toolkit exists for:

* audit is read-only and reports hardlinks, AuxKC third-party kexts and old
  rollback manifests;
* install --dry-run changes not one byte, inode or timestamp;
* install signs the Metal plugin only in a private stage, installs it with a
  new inode, writes nvrm610.conf in place (same inode), preserves every
  non-nullarc AuxKC kext and generates a bash -n-clean rollback;
* a fault after the plugin and config were applied rolls both back byte for
  byte (config inode included);
* a dropped preserved kext and SIP enabled both fail closed;
* rollback --backup and uninstall restore/preserve exactly what they promise.
"""
from __future__ import annotations

import json
import os
import plistlib
import shutil
import shlex
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from tools.nullarc_ctl import common, mutate_ops  # noqa: E402
from tools import assemble_nvmtl_bundle_offline as strict_assembler  # noqa: E402
CTL = ROOT / "tools/installer/nullarc_ctl.py"
WRAPPER = ROOT / "tools/nullarc-ctl.sh"

# --------------------------------------------------------------------------- #
# Mock tools
# --------------------------------------------------------------------------- #

MOCK = r'''#!/usr/bin/env python3
import json, os, plistlib, stat, sys

TOOL = os.path.basename(sys.argv[0])
ARGS = sys.argv[1:]
ROOT = os.environ.get("MOCK_ROOT", "")
STATE = os.environ["MOCK_STATE"]
os.makedirs(STATE, exist_ok=True)
with open(os.path.join(STATE, "calls.jsonl"), "a", encoding="utf-8") as fh:
    fh.write(json.dumps({"tool": TOOL, "argv": ARGS}) + "\n")

def fail(message):
    sys.stderr.write(message + "\n")
    sys.exit(1)

def arg_after(flag):
    if flag in ARGS:
        i = ARGS.index(flag)
        if i + 1 < len(ARGS):
            return ARGS[i + 1]
    return None

if TOOL == "csrutil":
    print(os.environ.get("MOCK_SIP", "System Integrity Protection status: disabled."))
    sys.exit(0)

if TOOL == "codesign":
    if "--force" in ARGS and "--sign" in ARGS:
        target = ARGS[-1]
        marker = os.path.join(target, "Contents/MacOS/.nullarc-adhoc-signed")
        os.makedirs(os.path.dirname(marker), exist_ok=True)
        with open(marker, "w") as fh:
            fh.write("ad-hoc")
        sys.exit(0)
    if "--verify" in ARGS:
        sys.exit(int(os.environ.get("MOCK_CODESIGN_VERIFY_RC", "0")))
    print("Identifier=" + os.environ.get("MOCK_CODESIGN_ID", "com.example.mock"))
    print("CDHash=0123456789abcdef0123456789abcdef01234567")
    print("Signature=adhoc")
    sys.exit(0)

if TOOL == "plutil":
    def load(path):
        with open(path, "rb") as fh:
            return plistlib.load(fh)
    if "-lint" in ARGS:
        try:
            load(ARGS[-1])
        except Exception as exc:
            sys.stderr.write("%s: %s\n" % (ARGS[-1], exc))
            sys.exit(1)
        print(ARGS[-1] + ": OK")
        sys.exit(0)
    if "-extract" in ARGS:
        key = ARGS[ARGS.index("-extract") + 1]
        try:
            value = load(ARGS[-1])[key]
        except KeyError:
            sys.exit(1)
        sys.stdout.write(str(value))
        sys.exit(0)
    print("{}", flush=True)
    sys.exit(0)

if TOOL == "kmutil":
    if "showloaded" in ARGS:
        print("   95    0 0xffffff8004295000 0x3c000 0x3c000 org.drip.PhxBringup (1.0.0) "
              "9F68F89A-71FE-3135-B0ED-E6754525AE11 <94 19 9 7 6 3 1>")
        print("  153    0 0xffffff7f96db8000 0x39a50 0x39a50 com.luuumi.PhxAccel (0.3) "
              "5382862F-13FB-38EF-8DDA-B9429981EE7E <152 141 129 94 19 7 6 3 1>")
        sys.exit(0)
    if "inspect" in ARGS:
        path = arg_after("-A") or arg_after("-p")
        if not path or not os.path.exists(path):
            fail("inspect: no such collection: %s" % path)
        print("Extension Information:")
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            sys.stdout.write(fh.read())
        sys.exit(0)
    if "create" in ARGS:
        if os.environ.get("MOCK_KMUTIL_CREATE_FAIL") == "1":
            fail("kmutil: simulated create failure")
        out = arg_after("-A")
        drop = {x for x in os.environ.get("MOCK_KMUTIL_DROP", "").split(",") if x}
        rows = []
        repos = [os.path.join(ROOT, "Library/Extensions"),
                 os.path.join(ROOT, "Library/Apple/System/Library/Extensions")]
        for repo in repos:
            if not os.path.isdir(repo):
                continue
            for name in sorted(os.listdir(repo)):
                if not name.endswith(".kext"):
                    continue
                info = os.path.join(repo, name, "Contents/Info.plist")
                try:
                    with open(info, "rb") as fh:
                        data = plistlib.load(fh)
                except Exception:
                    continue
                bid = data.get("CFBundleIdentifier")
                if not bid or bid in drop:
                    continue
                rows.append("%s\t%s\t%s\t(00000000-0000-0000-0000-000000000000)" % (
                    bid, data.get("CFBundleVersion", ""), os.path.join(repo, name)))
        with open(out, "w", encoding="utf-8") as fh:
            fh.write("\n".join(rows) + ("\n" if rows else ""))
        print("created aux kc with %d kexts" % len(rows))
        sys.exit(0)
    sys.exit(0)

if TOOL == "ocvalidate":
    sys.exit(int(os.environ.get("MOCK_OCVALIDATE_RC", "0")))

if TOOL == "launchctl":
    sys.exit(0)

if TOOL == "diskutil":
    if "mount" in ARGS:
        print("/Volumes/EFI")
    sys.exit(0)

if TOOL == "kextstat":
    sys.exit(0)

if TOOL == "shasum":
    import hashlib
    path = ARGS[-1]
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    print("%s  %s" % (h.hexdigest(), path))
    sys.exit(0)

sys.exit(0)
'''

TOOLS = ("csrutil", "codesign", "plutil", "kmutil", "ocvalidate", "launchctl",
         "diskutil", "kextstat", "shasum")


class Env:
    """A temporary fake root, staging tree and mock-tool bin directory."""

    def __init__(self, base: Path):
        self.base = base
        self.root = base / "root"
        self.stage = base / "stage"
        self.bin = base / "bin"
        self.state = base / "state"
        self.root.mkdir()
        self.stage.mkdir()
        self.bin.mkdir()
        self.state.mkdir()
        self.mock = self.bin / "mock.py"
        self.mock.write_text(MOCK)
        self.mock.chmod(0o755)
        for name in TOOLS:
            link = self.bin / name
            os.symlink(self.mock, link)
        make_stage(self.stage)
        make_root(self.root)
        self.env = dict(os.environ)
        self.env.update({
            "PYTHONDONTWRITEBYTECODE": "1",
            "MOCK_ROOT": str(self.root),
            "MOCK_STATE": str(self.state),
            "KMUTIL_BIN": str(self.bin / "kmutil"),
            "CODESIGN_BIN": str(self.bin / "codesign"),
            "CSRUTIL_BIN": str(self.bin / "csrutil"),
            "DISKUTIL_BIN": str(self.bin / "diskutil"),
            "OCVALIDATE_BIN": str(self.bin / "ocvalidate"),
            "LAUNCHCTL_BIN": str(self.bin / "launchctl"),
            "PLUTIL_BIN": str(self.bin / "plutil"),
            "KEXTSTAT_BIN": str(self.bin / "kextstat"),
            "SHASUM_BIN": str(self.bin / "shasum"),
        })
        ditto = shutil.which("ditto")
        if ditto:
            self.env["DITTO_BIN"] = ditto

    def run(self, *args: str, extra: dict | None = None, wrapper: bool = False,
            timeout: int = 120) -> subprocess.CompletedProcess:
        env = dict(self.env)
        if extra:
            env.update(extra)
        cmd = ([sys.executable, "-B", str(CTL)] if not wrapper
               else ["bash", str(WRAPPER)]) + list(args)
        return subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=timeout)

    def calls(self, tool: str) -> list[list[str]]:
        path = self.state / "calls.jsonl"
        if not path.exists():
            return []
        rows = []
        for line in path.read_text().splitlines():
            if not line.strip():
                continue
            row = json.loads(line)
            if row["tool"] == tool:
                rows.append(row["argv"])
        return rows

    def reset_calls(self) -> None:
        path = self.state / "calls.jsonl"
        if path.exists():
            path.unlink()

    def backup_dirs(self) -> list[Path]:
        base = self.root / "private/var/db/nullarc-installer"
        if not base.is_dir():
            return []
        # The OTA PhxGPU snapshot also lives here; only transaction
        # directories (those carrying a manifest) are install backups.
        return sorted(p for p in base.iterdir()
                      if p.is_dir() and p.name != "ota-phxgpu"
                      and (p / "manifest.json").is_file())


# --------------------------------------------------------------------------- #
# Fake live system and staging tree
# --------------------------------------------------------------------------- #

def _write_plist(path: Path, data: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as fh:
        plistlib.dump(data, fh)


def _kext(path: Path, bundle_id: str, version: str, binary_name: str, payload: bytes) -> None:
    macos = path / "Contents/MacOS"
    macos.mkdir(parents=True, exist_ok=True)
    (macos / binary_name).write_bytes(payload)
    _write_plist(path / "Contents/Info.plist", {
        "CFBundleIdentifier": bundle_id,
        "CFBundleVersion": version,
        "CFBundleShortVersionString": version,
        "CFBundlePackageType": "KEXT",
    })
    sig = path / "Contents/_CodeSignature"
    sig.mkdir(exist_ok=True)
    (sig / "CodeResources").write_text("old-code-resources")


def make_root(root: Path) -> None:
    phxgpu = (root / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU")
    plugin = phxgpu / "NVMTLDriver.bundle"
    (plugin / "Contents/MacOS").mkdir(parents=True)
    (plugin / "Contents/MacOS/NVMTLDriver").write_text("old-plugin-v1")
    _write_plist(plugin / "Contents/Info.plist", {
        "CFBundleIdentifier": "com.nullmoth.NVMTLDriver",
        "CFBundleVersion": "0.1",
    })
    (plugin / "Contents/_CodeSignature").mkdir()
    (plugin / "Contents/_CodeSignature/CodeResources").write_text("old-plugin-cr")

    nvmtl = phxgpu / "nvmtl"
    nvmtl.mkdir()
    conf = nvmtl / "nvrm610.conf"
    conf.write_text("NVMTL_OLD=1\n")
    (nvmtl / "libphxvcnvt.dylib").write_text("old-vcnvt")

    gpu = root / "Library/GPUBundles"
    gpu.mkdir(parents=True)
    os.symlink(plugin, gpu / "NVMTLDriver.bundle")
    alias_dir = gpu / "nvmtl"
    alias_dir.mkdir()
    os.link(conf, alias_dir / "nvrm610.conf")     # a genuine second hardlink
    (gpu / "nvmtl-allow.txt").write_text("*\n")

    _kext(root / "Library/Extensions/PhxAccel.kext", "com.luuumi.PhxAccel", "0.3",
          "PhxAccel", b"old-kext")
    _kext(root / "Library/Extensions/HighPointIOP.kext",
          "com.highpoint-tech.kext.HighPointIOP", "4.4.5", "HighPointIOP", b"iop")
    _kext(root / "Library/Extensions/HighPointRR.kext",
          "com.highpoint-tech.kext.HighPointRR", "4.22.1", "HighPointRR", b"rr")
    _kext(root / "Library/Apple/System/Library/Extensions/AppleMobileDevice.kext",
          "com.apple.driver.AppleMobileDevice", "4.0", "AppleMobileDevice", b"amd")

    kc = root / "Library/KernelCollections/AuxiliaryKernelExtensions.kc"
    kc.parent.mkdir(parents=True)
    kc.write_text("\n".join([
        "com.highpoint-tech.kext.HighPointIOP\t4.4.5\t%s\t(00000000-0000-0000-0000-000000000001)" %
        (root / "Library/Extensions/HighPointIOP.kext"),
        "com.highpoint-tech.kext.HighPointRR\t4.22.1\t%s\t(00000000-0000-0000-0000-000000000002)" %
        (root / "Library/Extensions/HighPointRR.kext"),
        "com.apple.driver.AppleMobileDevice\t4.0\t%s\t(00000000-0000-0000-0000-000000000003)" %
        (root / "Library/Apple/System/Library/Extensions/AppleMobileDevice.kext"),
        "com.luuumi.PhxAccel\t0.3\t%s\t(00000000-0000-0000-0000-000000000004)" %
        (root / "Library/Extensions/PhxAccel.kext"),
    ]) + "\n")

    daemons = root / "Library/LaunchDaemons"
    daemons.mkdir(parents=True)
    # v0.4.0 daemons plus the legacy phxboot plist (present on upgraded machines).
    for name in ("local.phxboot.plist", "local.phxv2startup.plist",
                 "local.nullarc.phx-vcn.plist", "local.nullarc.phx-power-tune.plist",
                 "local.nullarc.phx-m2-rearm.plist", "local.nullarc.phx-zerocopy.plist"):
        _write_plist(daemons / name, {"Label": name[:-6], "RunAtLoad": True})
    _write_plist(daemons / "com.example.unrelated.plist", {"Label": "com.example.unrelated"})

    support = root / "Library/Application Support/NullArc"
    support.mkdir(parents=True)
    for name in ("phx-power-tune.sh", "phx-m2-rearm.sh", "phx-zerocopy.sh", "phx-vcn.sh"):
        (support / name).write_text("#!/bin/bash\n# old\n")

    shared = root / "Users/Shared/gpu"
    shared.mkdir(parents=True)
    (shared / "phxzc-off").write_text("")      # one kill switch present for the audit
    (shared / "phxboot.sh").write_text("#!/bin/bash\n")

    backup = root / "private/var/db/nullarc-item-test-20260101"
    backup.mkdir(parents=True)
    (backup / "rollback-nvmtl.sh").write_text(
        "#!/bin/bash\nset -euo pipefail\necho restore\n")

    efi = root / "Volumes/EFI/EFI/OC"
    efi.mkdir(parents=True)
    _kext(efi / "Kexts/PhxBringup.kext", "org.drip.PhxBringup", "1.0.0",
          "PhxBringup", b"old-bringup")
    _write_plist(efi / "config.plist", {"Kernel": {"Add": []}})


def make_stage(stage: Path) -> None:
    plugin = stage / "NVMTLDriver.bundle"
    (plugin / "Contents/MacOS").mkdir(parents=True)
    (plugin / "Contents/MacOS/NVMTLDriver").write_text("new-plugin-v2")
    _write_plist(plugin / "Contents/Info.plist", {
        "CFBundleIdentifier": "com.nullmoth.NVMTLDriver", "CFBundleVersion": "0.2"})
    (plugin / "Contents/_CodeSignature").mkdir()
    (plugin / "Contents/_CodeSignature/CodeResources").write_text("new-plugin-cr")

    (stage / "nvmtl").mkdir()
    (stage / "nvmtl/nvrm610.conf").write_text("NVMTL_NEW=1\n")
    (stage / "nvmtl/libphxvcnvt.dylib").write_text("new-vcnvt")

    _kext(stage / "PhxAccel.kext", "com.luuumi.PhxAccel", "9.9",
          "PhxAccel", b"new-kext")

    for name in ("local.phxv2startup.plist", "local.nullarc.phx-vcn.plist",
                 "local.nullarc.phx-power-tune.plist", "local.nullarc.phx-m2-rearm.plist",
                 "local.nullarc.phx-zerocopy.plist"):
        _write_plist(stage / "LaunchDaemons" / name, {"Label": name[:-6], "RunAtLoad": True})
    # A v0.4.0 release may still carry the legacy plist; the installer must
    # ignore it rather than freshly install it.
    _write_plist(stage / "LaunchDaemons/local.phxboot.plist",
                 {"Label": "local.phxboot", "RunAtLoad": True})
    (stage / "NullArc").mkdir()
    for name in ("phx-power-tune.sh", "phx-m2-rearm.sh", "phx-zerocopy.sh", "phx-vcn.sh"):
        (stage / "NullArc" / name).write_text("#!/bin/bash\n# new\n")

    _kext(stage / "EFI/OC/Kexts/PhxBringup.kext", "org.drip.PhxBringup", "2.0.0",
          "PhxBringup", b"new-bringup")


# --------------------------------------------------------------------------- #
# Filesystem snapshots
# --------------------------------------------------------------------------- #

def sha(path: Path) -> str:
    import hashlib
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def snapshot(root: Path) -> dict[str, tuple]:
    out: dict[str, tuple] = {}
    for dirpath, dirnames, filenames in os.walk(root, followlinks=False):
        for name in dirnames + filenames:
            path = Path(dirpath) / name
            rel = str(path.relative_to(root))
            st = os.lstat(path)
            if stat.S_ISLNK(st.st_mode):
                out[rel] = ("L", os.readlink(path), st.st_ino, st.st_mtime_ns)
            elif stat.S_ISDIR(st.st_mode):
                out[rel] = ("D", st.st_ino, stat.S_IMODE(st.st_mode), st.st_mtime_ns)
            else:
                out[rel] = ("F", st.st_ino, stat.S_IMODE(st.st_mode), st.st_size,
                            st.st_mtime_ns, sha(path))
    return out


# --------------------------------------------------------------------------- #
# Tests
# --------------------------------------------------------------------------- #

class InstallerTestCase(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.base = Path(self._tmp.name)
        self.env = Env(self.base)

    def tearDown(self):
        self._tmp.cleanup()

    def install(self, *extra: str, env_extra: dict | None = None,
                components: str | None = "all") -> subprocess.CompletedProcess:
        args = ["install", "--root", str(self.env.root), "--stage-dir", str(self.env.stage)]
        if components:
            args += ["--component", components]
        return self.env.run(*(args + list(extra)), extra=env_extra)

    def backup_dir(self) -> Path:
        dirs = self.env.backup_dirs()
        self.assertTrue(dirs, "no backup directory was created")
        return dirs[-1]

    def build_macho(self, output: Path, source: str, *flags: str) -> None:
        clang = shutil.which("clang")
        codesign = shutil.which("codesign")
        if not clang or not codesign:
            self.fail("clang and codesign are required for Mach-O preflight fixtures")
        output.parent.mkdir(parents=True, exist_ok=True)
        src = self.base / (output.name + "-fixture.c")
        src.write_text(source)
        sdk = None
        xcrun = shutil.which("xcrun")
        if xcrun:
            sdk_result = subprocess.run([xcrun, "--show-sdk-path"], capture_output=True, text=True)
            if sdk_result.returncode == 0 and sdk_result.stdout.strip():
                sdk = sdk_result.stdout.strip()
        command = [clang, "-target", "x86_64-apple-macosx10.15"]
        if sdk:
            command += ["-isysroot", sdk]
        command += [*flags, str(src), "-o", str(output)]
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode != 0:
            self.fail("Mach-O compiler failed (rc=%d)\ncommand: %s\nstdout:\n%s\nstderr:\n%s" %
                      (result.returncode, " ".join(command), result.stdout, result.stderr))
        sign_command = [codesign, "-s", "-", str(output)]
        sign_result = subprocess.run(sign_command, capture_output=True, text=True)
        if sign_result.returncode != 0:
            self.fail("Mach-O codesign failed (rc=%d)\ncommand: %s\nstdout:\n%s\nstderr:\n%s" %
                      (sign_result.returncode, " ".join(sign_command),
                       sign_result.stdout, sign_result.stderr))

    def strict_macho_stage(self, *, missing_export: bool = False) -> tuple[Path, Path]:
        main = self.env.stage / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
        self.build_macho(main, "int nvmtl_entry(void) { return 0; }\n",
                         "-bundle", "-Wl,-undefined,dynamic_lookup")
        air = self.env.stage / "PhxGPU/nvmtl/libnullarc_air_nir.dylib"
        symbols = [
            "int nullarc_air_nir_abi_version(void) { return 1; }",
            "int nullarc_air_nir_compile(void) { return 1; }",
            "int nullarc_air_nir_compile_graphics(void) { return 1; }",
            "void nullarc_air_nir_free_graphics_result(void) {}",
            "int nullarc_air_nir_graphics_abi_version(void) { return 1; }",
            "void nullarc_air_nir_result_free(void) {}",
        ]
        if missing_export:
            symbols.pop()
        self.build_macho(air, "\n".join(symbols) + "\n", "-dynamiclib",
                         "-Wl,-install_name,@rpath/libnullarc_air_nir.dylib")
        (self.env.stage / "bundle_manifest.json").write_text(json.dumps({
            "schema": "nullarc-offline-nvmtl-bundle/1",
            "driver_mode": "strict-standalone",
            "zero_dependency_eligible": True,
        }))
        return main, air


class P4HardeningGateTest(InstallerTestCase):
    def test_auxkc_bootstrap_four_kexts_then_defaults_to_five(self):
        required = list(common.REQUIRED_AUXKC_KEXTS)
        bootstrap = [x for x in required if x != "com.nullarc.NMTrustList"]
        self.assertEqual(mutate_ops._validate_auxkc_ids(bootstrap, require_required=False), sorted(bootstrap))
        discovered = {x: "/fake/" + x for x in bootstrap}
        for bid, default_path in common.AUXKC_KEXT_PATHS.items():
            discovered.setdefault(bid, default_path)
        self.assertEqual(mutate_ops._validate_auxkc_ids(discovered), sorted(required))
        for bad in ("org.drip.PhxBringup", "com.example.RogueKext"):
            with self.assertRaises(Exception):
                mutate_ops._validate_auxkc_ids(bootstrap + [bad], require_required=False)

    def test_auxkc_exact_five_and_optional_rvi_six_pass(self):
        required = list(common.REQUIRED_AUXKC_KEXTS)
        self.assertEqual(mutate_ops._validate_auxkc_ids(required), sorted(required))
        self.assertEqual(
            mutate_ops._validate_auxkc_ids(required + ["com.apple.nke.rvi"]),
            sorted(required + ["com.apple.nke.rvi"]),
        )

    def test_auxkc_missing_forbidden_and_unknown_fail_closed(self):
        required = list(common.REQUIRED_AUXKC_KEXTS)
        for ids, fragment in (
            ([x for x in required if x != "com.luuumi.PhxAccel"], "missing required"),
            (required + ["org.drip.PhxBringup"], "forbidden"),
            (required + ["com.example.RogueKext"], "unexpected"),
        ):
            with self.subTest(ids=ids):
                with self.assertRaisesRegex(Exception, fragment):
                    mutate_ops._validate_auxkc_ids(ids)

    def test_signed_input_expected_sha_and_tamper_gate(self):
        image = self.base / "signed-input"
        self.build_macho(image, "int entry(void) { return 0; }\n", "-bundle")
        digest = strict_assembler.sha256_file(image)
        self.assertEqual(strict_assembler.verify_signed_input(image, digest, "driver"), [])
        with image.open("r+b") as fh:
            fh.seek(4096)
            byte = fh.read(1)
            fh.seek(4096)
            fh.write(bytes([byte[0] ^ 1]))
        errors = strict_assembler.verify_signed_input(image, digest, "driver")
        self.assertTrue(any("codesign --verify --strict failed" in e for e in errors))

    def test_forbidden_vulkan_dylib_is_rejected(self):
        clang = shutil.which("clang")
        self.assertIsNotNone(clang)
        sdk = subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()
        lib = self.base / "libvulkan.1.dylib"
        src = self.base / "vulkan.c"
        src.write_text("int forbidden_symbol(void) { return 1; }\n")
        result = subprocess.run([clang, "-target", "x86_64-apple-macosx10.15", "-isysroot", sdk, "-dynamiclib", str(src), "-o", str(lib)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        bundle = self.base / "forbidden.bundle"
        bsrc = self.base / "bundle.c"
        bsrc.write_text("extern int forbidden_symbol(void); int entry(void) { return forbidden_symbol(); }\n")
        result = subprocess.run([clang, "-target", "x86_64-apple-macosx10.15", "-isysroot", sdk, "-bundle", str(bsrc), "-L" + str(self.base), "-lvulkan.1", "-o", str(bundle)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        subprocess.run(["codesign", "-s", "-", str(bundle)], check=True, capture_output=True)
        main, _air = self.strict_macho_stage()
        (self.env.stage / "PhxGPU/NVMTLDriver.bundle/Contents/MacOS").mkdir(parents=True, exist_ok=True)
        shutil.copy2(bundle, self.env.stage / "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver")
        report = strict_assembler.verify_staged_bundle(self.env.stage, driver_mode="strict-standalone")
        self.assertFalse(report["ok"])
        self.assertIn("vulkan", repr(report).lower())


class AuditTest(InstallerTestCase):
    def test_audit_json_reports_components_hardlink_auxkc_and_old_rollbacks(self):
        result = self.env.run("audit", "--root", str(self.env.root), "--json")
        self.assertEqual(result.returncode, 0, result.stderr)
        data = json.loads(result.stdout)
        self.assertEqual(data["platform"]["sip"], "disabled")
        conf = data["components"]["nvrm-conf"]
        self.assertTrue(conf["same_inode"])
        self.assertEqual(conf["relation"], "hardlink")
        self.assertEqual(conf["canonical"]["sha256"], conf["partner"]["sha256"])
        ids = {row["bundle_id"] for row in data["auxkc"]["third_party"]}
        self.assertIn("com.highpoint-tech.kext.HighPointIOP", ids)
        self.assertIn("com.highpoint-tech.kext.HighPointRR", ids)
        self.assertIn("com.apple.driver.AppleMobileDevice", ids)
        self.assertIn("com.luuumi.PhxAccel", {r["bundle_id"] for r in data["auxkc"]["nullarc"]})
        self.assertTrue(any(k == "phxzc-off" and v for k, v in data["kill_switches"].items()))
        self.assertIn("local.phxboot.plist", data["daemons"]["legacy_present"])
        self.assertTrue(any("legacy daemon" in w for w in data["warnings"]))
        self.assertTrue(data["components"]["phxbringup-efi"]["mounted"])
        self.assertEqual(len(data["backups"]), 1)
        self.assertEqual(data["backups"][0]["rollback_scripts"][0]["bash_n"], "PASS")
        loaded = {row["id"] for row in data["loaded_kexts"]}
        self.assertIn("org.drip.PhxBringup", loaded)
        self.assertIn("com.luuumi.PhxAccel", loaded)

    def test_audit_text_is_structured_and_the_shell_wrapper_works(self):
        result = self.env.run("audit", "--root", str(self.env.root), wrapper=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("nullarc installer audit", result.stdout)
        self.assertIn("same-inode", result.stdout)
        self.assertIn("HighPointIOP", result.stdout)
        self.assertIn("bash -n PASS", result.stdout)
        self.assertIn("phxzc-off present", result.stdout)


class DryRunTest(InstallerTestCase):
    def test_install_dry_run_makes_zero_filesystem_mutations(self):
        before = snapshot(self.env.root)
        result = self.install("--dry-run")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("0 filesystem mutations", result.stdout)
        self.assertEqual(before, snapshot(self.env.root))

    def test_strict_standalone_forbidden_stage_fails_before_mutation(self):
        manifest = self.env.stage / "bundle_manifest.json"
        manifest.write_text(json.dumps({"schema": "nullarc-offline-nvmtl-bundle/1",
                                        "driver_mode": "strict-standalone",
                                        "zero_dependency_eligible": True}))
        forbidden = self.env.stage / "NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib"
        forbidden.parent.mkdir(parents=True, exist_ok=True)
        forbidden.write_bytes(b"forbidden")
        before = snapshot(self.env.root)
        result = self.install(components="nvmtl")
        self.assertNotEqual(0, result.returncode)
        self.assertIn("forbidden artifacts", result.stderr)
        self.assertEqual(before, snapshot(self.env.root))

    def test_nvmtl_air_nir_install_and_rollback_restore_exact_bytes(self):
        staged = self.env.stage / "nvmtl/libnullarc_air_nir.dylib"
        staged.parent.mkdir(parents=True, exist_ok=True)
        staged.write_bytes(b"new-air-nir-image")
        target = self.env.root / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(b"old-air-nir-image")
        original_inode = target.stat().st_ino
        result = self.install(components="nvmtl")
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)
        self.assertEqual(b"new-air-nir-image", target.read_bytes())
        self.assertNotEqual(original_inode, target.stat().st_ino)
        backup = self.backup_dir()
        rollback = self.env.run("rollback", "--root", str(self.env.root),
                                "--backup", str(backup))
        self.assertEqual(0, rollback.returncode, rollback.stdout + rollback.stderr)
        self.assertEqual(b"old-air-nir-image", target.read_bytes())

    def test_real_macho_strict_install_and_rollback(self):
        main, air = self.strict_macho_stage()
        codesign = shutil.which("codesign")
        self.assertIsNotNone(codesign)
        old_main = self.env.root / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
        old_plugin_sha = sha(old_main)
        old_air = self.env.root / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib"
        old_air.parent.mkdir(parents=True, exist_ok=True)
        old_air.write_bytes(b"pre-install-air-nir")
        old_air_sha = sha(old_air)
        staged_vcn = self.env.stage / "nvmtl/libphxvcnvt.dylib"
        self.build_macho(staged_vcn, "int phx_vcn_entry(void) { return 0; }\n", "-dynamiclib")
        result = self.install(components="nvmtl", env_extra={"CODESIGN_BIN": codesign})
        self.assertEqual(0, result.returncode, result.stdout + result.stderr)
        target = self.env.root / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib"
        self.assertTrue(target.is_file())
        self.assertEqual(0o755, stat.S_IMODE(target.stat().st_mode))
        self.assertNotEqual(air.stat().st_ino, target.stat().st_ino)
        self.assertNotEqual(sha(air), old_air_sha)
        sys.path.insert(0, str(ROOT / "tools/installer"))
        from nullarc_lib import trust
        trust_output = self.base / "trust-list"
        trust.emit_trust_list(str(self.env.root), str(trust_output), strict_standalone=True)
        hashes = trust.read_trust_cdhashes(str(trust_output / "Contents/Info.plist"))
        self.assertIn(trust.compute_cdhash(str(self.env.root / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver")), hashes)
        self.assertIn(trust.compute_cdhash(str(target)), hashes)
        backup = self.backup_dir()
        manifest = json.loads((backup / "manifest.json").read_text())
        self.assertIn("/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib",
                      {entry["rel"] for entry in manifest["entries"]})
        installed_main = target.parents[1] / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver"
        # The bundle and compiler are restored to their original fixture hashes.
        rollback = self.env.run("rollback", "--root", str(self.env.root), "--backup", str(backup))
        self.assertEqual(0, rollback.returncode, rollback.stdout + rollback.stderr)
        self.assertEqual(old_plugin_sha, sha(installed_main))
        self.assertEqual(old_air_sha, sha(target))

    def test_real_macho_missing_abi_export_fails_before_mutation(self):
        self.strict_macho_stage(missing_export=True)
        before = snapshot(self.env.root)
        result = self.install(components="nvmtl")
        self.assertNotEqual(0, result.returncode)
        self.assertIn("required C ABI exports", result.stderr)
        self.assertEqual(before, snapshot(self.env.root))


class InstallHappyPathTest(InstallerTestCase):
    def setUp(self):
        super().setUp()
        self.plugin_bin = (self.env.root / "System/Library/CoreServices/CoreTypes.bundle/"
                           "Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver")
        self.plugin_bundle = self.plugin_bin.parents[2]
        self.conf = self.env.root / "System/Library/CoreServices/CoreTypes.bundle/" \
                                  "Contents/Library/PhxGPU/nvmtl/nvrm610.conf"
        self.conf_alias = self.env.root / "Library/GPUBundles/nvmtl/nvrm610.conf"
        self.kext = self.env.root / "Library/Extensions/PhxAccel.kext"
        self.auxkc = self.env.root / "Library/KernelCollections/AuxiliaryKernelExtensions.kc"
        self.efi_kext = self.env.root / "Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext"
        self.old_plugin_inode = self.plugin_bin.stat().st_ino
        self.old_conf_inode = self.conf.stat().st_ino

    def test_install_happy_path_enforces_every_safety_invariant(self):
        result = self.install("--efi-mount", str(self.env.root / "Volumes/EFI"))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        # 1. Metal plugin: new inode, staged signing only, verified in stage.
        self.assertNotEqual(self.plugin_bin.stat().st_ino, self.old_plugin_inode)
        self.assertEqual(self.plugin_bin.read_text(), "new-plugin-v2")
        self.assertTrue((self.env.root / "Library/GPUBundles/NVMTLDriver.bundle").is_symlink())
        self.assertTrue((self.plugin_bundle / "Contents/MacOS/.nullarc-adhoc-signed").exists())
        sign_calls = [c for c in self.env.calls("codesign")
                      if "--force" in c and "--sign" in c]
        self.assertTrue(sign_calls, "the plugin was never signed")
        for call in sign_calls:
            target = call[-1]
            self.assertIn("staged", target)
            self.assertNotEqual(os.path.realpath(target), os.path.realpath(self.plugin_bundle))
            self.assertNotIn(str(self.plugin_bundle), target)
        for call in self.env.calls("codesign"):
            for arg in call:
                self.assertNotEqual(os.path.realpath(arg), os.path.realpath(self.plugin_bundle))
                self.assertNotEqual(os.path.realpath(arg), os.path.realpath(self.kext))

        # 2. nvrm610.conf: same inode, partner sees the new bytes.
        self.assertEqual(self.conf.stat().st_ino, self.old_conf_inode)
        self.assertEqual(self.conf_alias.stat().st_ino, self.old_conf_inode)
        self.assertEqual(self.conf.read_text(), "NVMTL_NEW=1\n")
        self.assertEqual(self.conf_alias.read_text(), "NVMTL_NEW=1\n")

        # 3. AuxKC keeps every unrelated third-party kext and adds PhxAccel.
        entries = model_inspect(self.auxkc)
        self.assertIn("com.highpoint-tech.kext.HighPointIOP", entries)
        self.assertIn("com.highpoint-tech.kext.HighPointRR", entries)
        self.assertIn("com.apple.driver.AppleMobileDevice", entries)
        self.assertIn("com.luuumi.PhxAccel", entries)

        # 4. Backup manifest and a bash -n-clean rollback.
        backup = self.backup_dir()
        self.assertTrue((backup / "manifest.json").is_file())
        self.assertTrue((backup / "manifest.tsv").is_file())
        script = backup / "rollback.sh"
        self.assertTrue(script.is_file())
        check = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
        self.assertEqual(check.returncode, 0, check.stderr)
        manifest = json.loads((backup / "manifest.json").read_text())
        self.assertIn("com.highpoint-tech.kext.HighPointIOP", manifest["preserved_auxkc"])

        # 5. Daemons and EFI.  The live legacy plist survives untouched (an
        # upgrade must not delete it); the five v0.4.0 plists are installed.
        self.assertEqual(
            model_list(self.env.root / "Library/LaunchDaemons"),
            sorted(["com.example.unrelated.plist", "local.phxboot.plist",
                    "local.phxv2startup.plist", "local.nullarc.phx-m2-rearm.plist",
                    "local.nullarc.phx-power-tune.plist", "local.nullarc.phx-vcn.plist",
                    "local.nullarc.phx-zerocopy.plist"]))
        self.assertEqual((self.efi_kext / "Contents/MacOS/PhxBringup").read_text(), "new-bringup")


class FaultInjectionTest(InstallerTestCase):
    def setUp(self):
        super().setUp()
        self.plugin_bin = (self.env.root / "System/Library/CoreServices/CoreTypes.bundle/"
                           "Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver")
        self.conf = self.env.root / "System/Library/CoreServices/CoreTypes.bundle/" \
                                  "Contents/Library/PhxGPU/nvmtl/nvrm610.conf"
        self.conf_alias = self.env.root / "Library/GPUBundles/nvmtl/nvrm610.conf"
        self.old_conf_inode = self.conf.stat().st_ino

    def test_kmutil_create_failure_rolls_back_plugin_and_config(self):
        result = self.install("--efi-mount", str(self.env.root / "Volumes/EFI"),
                              env_extra={"MOCK_KMUTIL_CREATE_FAIL": "1"})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("kmutil create failed", result.stderr + result.stdout)
        self.assertEqual(self.plugin_bin.read_text(), "old-plugin-v1")
        self.assertEqual(self.conf.read_text(), "NVMTL_OLD=1\n")
        self.assertEqual(self.conf_alias.read_text(), "NVMTL_OLD=1\n")
        self.assertEqual(self.conf.stat().st_ino, self.old_conf_inode)
        self.assertEqual(self.conf_alias.stat().st_ino, self.old_conf_inode)
        # The failed AuxKC never replaced the original.
        self.assertIn("com.luuumi.PhxAccel", model_inspect(
            self.env.root / "Library/KernelCollections/AuxiliaryKernelExtensions.kc"))
        # Even the failed run leaves a complete manual recovery record.
        backup = self.backup_dir()
        self.assertTrue((backup / "manifest.json").is_file())
        self.assertTrue((backup / "manifest.tsv").is_file())
        self.assertEqual(subprocess.run(["bash", "-n", str(backup / "rollback.sh")],
                                        capture_output=True).returncode, 0)

    def test_missing_preserved_kext_fails_closed_and_rolls_back(self):
        result = self.install("--efi-mount", str(self.env.root / "Volumes/EFI"),
                              env_extra={"MOCK_KMUTIL_DROP":
                                         "com.highpoint-tech.kext.HighPointIOP"})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("HighPointIOP", result.stderr + result.stdout)
        self.assertEqual(self.plugin_bin.read_text(), "old-plugin-v1")
        self.assertEqual(self.conf.read_text(), "NVMTL_OLD=1\n")
        self.assertEqual(self.conf.stat().st_ino, self.old_conf_inode)

    def test_sip_enabled_fails_closed_with_zero_mutations(self):
        before = snapshot(self.env.root)
        result = self.install("--efi-mount", str(self.env.root / "Volumes/EFI"),
                              env_extra={"MOCK_SIP":
                                         "System Integrity Protection status: enabled."})
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("System Integrity Protection", result.stderr + result.stdout)
        self.assertEqual(before, snapshot(self.env.root))
        self.assertEqual(self.env.backup_dirs(), [])


class RollbackTest(InstallerTestCase):
    def test_explicit_rollback_restores_everything_byte_for_byte(self):
        root = self.env.root
        plugin_bin = (root / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/"
                      "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver")
        conf = root / "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/" \
                     "PhxGPU/nvmtl/nvrm610.conf"
        conf_alias = root / "Library/GPUBundles/nvmtl/nvrm610.conf"
        auxkc = root / "Library/KernelCollections/AuxiliaryKernelExtensions.kc"
        old_inode = conf.stat().st_ino
        old_auxkc = auxkc.read_text()
        old_efi = (root / "Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/"
                   "PhxBringup").read_text()

        result = self.install("--efi-mount", str(root / "Volumes/EFI"))
        self.assertEqual(result.returncode, 0, result.stderr)
        backup = self.backup_dir()

        rollback = self.env.run("rollback", "--backup", str(backup))
        self.assertEqual(rollback.returncode, 0, rollback.stdout + rollback.stderr)
        self.assertEqual(plugin_bin.read_text(), "old-plugin-v1")
        self.assertEqual(conf.read_text(), "NVMTL_OLD=1\n")
        self.assertEqual(conf_alias.read_text(), "NVMTL_OLD=1\n")
        self.assertEqual(conf.stat().st_ino, old_inode)
        self.assertEqual(auxkc.read_text(), old_auxkc)
        self.assertEqual((root / "Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext/Contents/MacOS/"
                          "PhxBringup").read_text(), old_efi)
        self.assertEqual((root / "Library/Extensions/PhxAccel.kext/Contents/MacOS/"
                          "PhxAccel").read_text(), "old-kext")
        self.assertEqual(model_list(root / "Library/LaunchDaemons"),
                         sorted(["com.example.unrelated.plist", "local.phxboot.plist",
                                 "local.phxv2startup.plist", "local.nullarc.phx-m2-rearm.plist",
                                 "local.nullarc.phx-power-tune.plist",
                                 "local.nullarc.phx-vcn.plist",
                                 "local.nullarc.phx-zerocopy.plist"]))


class UninstallTest(InstallerTestCase):
    def test_uninstall_removes_only_nullarc_and_preserves_unrelated_kexts(self):
        root = self.env.root
        result = self.install("--efi-mount", str(root / "Volumes/EFI"))
        self.assertEqual(result.returncode, 0, result.stderr)

        result = self.env.run("uninstall", "--root", str(root),
                              "--efi-mount", str(root / "Volumes/EFI"))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        self.assertFalse((root / "Library/Extensions/PhxAccel.kext").exists())
        self.assertTrue((root / "Library/Extensions/HighPointIOP.kext").is_dir())
        self.assertTrue((root / "Library/Extensions/HighPointRR.kext").is_dir())
        self.assertTrue((root / "Library/Apple/System/Library/Extensions/"
                                "AppleMobileDevice.kext").is_dir())

        entries = model_inspect(root / "Library/KernelCollections/AuxiliaryKernelExtensions.kc")
        self.assertIn("com.highpoint-tech.kext.HighPointIOP", entries)
        self.assertIn("com.highpoint-tech.kext.HighPointRR", entries)
        self.assertIn("com.apple.driver.AppleMobileDevice", entries)
        self.assertNotIn("com.luuumi.PhxAccel", entries)

        daemons = model_list(root / "Library/LaunchDaemons")
        self.assertIn("com.example.unrelated.plist", daemons)
        self.assertNotIn("local.phxboot.plist", daemons)
        self.assertNotIn("local.phxv2startup.plist", daemons)
        self.assertNotIn("local.nullarc.phx-power-tune.plist", daemons)
        self.assertNotIn("local.nullarc.phx-vcn.plist", daemons)

        # The EFI kext is deliberately opt-in for uninstall: it must survive.
        self.assertTrue((root / "Volumes/EFI/EFI/OC/Kexts/PhxBringup.kext").is_dir())


# --------------------------------------------------------------------------- #
# Small readers
# --------------------------------------------------------------------------- #

def model_inspect(kc: Path) -> set[str]:
    ids = set()
    for line in kc.read_text().splitlines():
        parts = line.split("\t")
        if len(parts) >= 3 and parts[0].strip():
            ids.add(parts[0].strip())
    return ids


def model_list(directory: Path) -> list[str]:
    return sorted(os.listdir(directory))


if __name__ == "__main__":
    unittest.main(verbosity=2)
