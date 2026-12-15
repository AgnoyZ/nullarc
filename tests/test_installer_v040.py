#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Item #66: v0.4.0 installer acceptance -- strict AMFI, launchd, OTA recovery.

These tests extend ``test_nullarc_installer`` with the v0.4.0 surface:

* ``kmutil create`` always receives ``--bundle-path`` for NMTrustList.kext
  (and NMTrust.kext / AppleHDA) and never strips them from an AuxKC rebuild;
* installing nvmtl regenerates NMTrustList.kext from the *installed* Mach-O
  images, and audit reports CDHash drift;
* the v0.4.0 daemon set is installed, the legacy phxboot plist is warned about
  and never freshly installed, and uninstall removes it safely;
* the OTA PhxGPU snapshot restores a wiped tree, repairs the GPUBundles
  aliases and the nvrm610.conf hardlink, and cross-checks CDHashes;
* every file under tools/launchd passes ``bash -n`` / ``plutil -lint``.

Everything runs against a temporary fake root with recording tool mocks.
"""
from __future__ import annotations

import hashlib
import json
import os
import plistlib
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent
sys.path.insert(0, str(TESTS))

import test_nullarc_installer as base  # noqa: E402

CTL = ROOT / "tools/installer/nullarc_ctl.py"
GEN_REAL = ROOT / "tools/security/gen-cdhash-manifest.py"
LAUNCHD = ROOT / "tools/launchd"


# --------------------------------------------------------------------------- #
# A minimal but real Mach-O with an embedded CodeDirectory
# --------------------------------------------------------------------------- #

def macho_with_cdhash(seed: int) -> tuple[bytes, str]:
    """Return (file bytes, 20-byte CDHash hex) for a parsable ad-hoc image.

    The CodeDirectory hashes itself, so varying ``codeLimit`` (``seed``) gives
    each fixture a distinct CDHash exactly like a real rebuild would.
    """
    cd = bytearray(44)
    struct.pack_into(">I", cd, 0, 0xFADE0C02)       # CSMAGIC_CODEDIRECTORY
    struct.pack_into(">I", cd, 4, len(cd))          # length
    struct.pack_into(">I", cd, 8, 0x00020400)       # version
    struct.pack_into(">I", cd, 12, 0x2)             # adhoc flag
    struct.pack_into(">I", cd, 16, len(cd))         # hashOffset
    struct.pack_into(">I", cd, 20, 0)               # identOffset
    struct.pack_into(">I", cd, 24, 0)               # nSpecialSlots
    struct.pack_into(">I", cd, 28, 1)               # nCodeSlots
    struct.pack_into(">I", cd, 32, seed)            # codeLimit (unique per fixture)
    cd[36] = 32                                     # hashSize
    cd[37] = 2                                      # hashType: SHA-256
    cd[38] = 0                                      # platform
    cd[39] = 12                                     # pageSize
    cdhash = hashlib.sha256(bytes(cd)).hexdigest()[:40]
    blob = (struct.pack(">III", 0xFADE0CC0, 12 + 8 + len(cd), 1)
            + struct.pack(">II", 0, 20) + bytes(cd))
    header = struct.pack("<IiiIIIII", 0xFEEDFACF, 0x01000007, 3, 2, 1, 16, 0, 0)
    command = struct.pack("<IIII", 0x1D, 16, 48, len(blob))
    return header + command + blob, cdhash


MOCK_GEN = r'''#!/usr/bin/env python3
"""Offline stand-in for gen-cdhash-manifest.py: same parser, no global checks."""
import importlib.util, json, os, plistlib, sys

ARGS = sys.argv[1:]
state = os.environ.get("MOCK_STATE")
if state:
    with open(os.path.join(state, "calls.jsonl"), "a", encoding="utf-8") as fh:
        fh.write(json.dumps({"tool": "gen-cdhash", "argv": ARGS}) + "\n")

gen = os.environ["GEN_REAL"]
spec = importlib.util.spec_from_file_location("gen_real", gen)
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)

root = "/"
if "--root" in ARGS and ARGS.index("--root") + 1 < len(ARGS):
    root = ARGS[ARGS.index("--root") + 1]
gpu = os.path.join(root, "System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU")
paths = [os.path.join(gpu, rel) for rel in mod.TRUST_IMAGES]
paths += [ARGS[i + 1] for i, a in enumerate(ARGS) if a == "--extra-binary" and i + 1 < len(ARGS)]

hashes = []
for path in paths:
    if not os.path.exists(path):
        continue
    parsed = mod.parse_macho_codedirectory(path)
    if parsed and parsed[0] not in hashes:
        hashes.append(parsed[0])

if "--emit-trust-list-kext" in ARGS:
    out = ARGS[ARGS.index("--emit-trust-list-kext") + 1]
    os.makedirs(os.path.join(out, "Contents"), exist_ok=True)
    data = {
        "CFBundleIdentifier": "com.nullarc.NMTrustList",
        "IOKitPersonalities": {"NMTrustList": {
            "NMTrustCDHashes": [bytes.fromhex(h) for h in hashes]}},
    }
    with open(os.path.join(out, "Contents", "Info.plist"), "wb") as fh:
        plistlib.dump(data, fh)
    sys.exit(0)

if "--json" in ARGS:
    print(json.dumps({"entries": [{"cdhash": h} for h in hashes]}))
sys.exit(0)
'''


class V040Env(base.Env):
    def __init__(self, base_dir: Path):
        super().__init__(base_dir)
        gen = self.bin / "gen-cdhash"
        gen.write_text(MOCK_GEN)
        gen.chmod(0o755)
        self.env["NMTRUST_GEN_BIN"] = str(gen)
        self.env["GEN_REAL"] = str(GEN_REAL)

    def trust_list_hashes(self) -> list[str]:
        info = self.root / "Library/Extensions/NMTrustList.kext/Contents/Info.plist"
        with open(info, "rb") as fh:
            data = plistlib.load(fh)
        return [bytes(v).hex() for v in
                data["IOKitPersonalities"]["NMTrustList"]["NMTrustCDHashes"]]


# --------------------------------------------------------------------------- #
# Fixtures
# --------------------------------------------------------------------------- #

PLUGIN_BIN_REL = ("System/Library/CoreServices/CoreTypes.bundle/Contents/Library/"
                  "PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver")


def add_macho_plugin(env: V040Env, seed: int = 7) -> str:
    payload, cdhash = macho_with_cdhash(seed)
    (env.stage / "NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver").write_bytes(payload)
    (env.root / PLUGIN_BIN_REL).write_bytes(macho_with_cdhash(seed - 1)[0])
    vcnvt, _ = macho_with_cdhash(seed + 1)
    (env.stage / "nvmtl/libphxvcnvt.dylib").write_bytes(vcnvt)
    return cdhash


def add_nmtrust(env: V040Env) -> None:
    """Install an existing NMTrust.kext plus a deliberately stale list."""
    extensions = env.root / "Library/Extensions"
    kext = extensions / "NMTrust.kext"
    base._kext(kext, "com.nullarc.NMTrust", "1.0.0", "NMTrust", b"nmtrust")
    list_kext = extensions / "NMTrustList.kext/Contents"
    list_kext.mkdir(parents=True, exist_ok=True)
    with open(list_kext / "Info.plist", "wb") as fh:
        plistlib.dump({
            "CFBundleIdentifier": "com.nullarc.NMTrustList",
            "IOKitPersonalities": {"NMTrustList": {
                "NMTrustCDHashes": [bytes.fromhex("11" * 20)]}},
        }, fh)


def add_apple_hda(env: V040Env) -> None:
    hda = env.root / "Library/Extensions/AppleHDA.kext"
    base._kext(hda, "com.apple.driver.AppleHDA", "1.0", "AppleHDA", b"hda")
    base._kext(hda / "Contents/PlugIns/IOHDAFamily.kext",
               "com.apple.driver.IOHDAFamily", "1.0", "IOHDAFamily", b"iohda")


# --------------------------------------------------------------------------- #
# Tests
# --------------------------------------------------------------------------- #

class StrictAmfiTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.env = V040Env(Path(self._tmp.name))

    def tearDown(self):
        self._tmp.cleanup()

    def install(self, components="all", extra=None):
        args = ["install", "--root", str(self.env.root),
                "--stage-dir", str(self.env.stage),
                "--efi-mount", str(self.env.root / "Volumes/EFI"),
                "--component", components]
        return self.env.run(*args, extra=extra)

    def test_nvmtl_regenerates_trust_list_and_audit_agrees(self):
        plugin_cdhash = add_macho_plugin(self.env)
        add_nmtrust(self.env)
        add_apple_hda(self.env)

        result = self.install()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        # The list was regenerated from the installed images, not copied stale.
        self.assertIn(plugin_cdhash, self.env.trust_list_hashes())
        self.assertNotIn("11" * 20, self.env.trust_list_hashes())

        # nmutil create must name every strict-AMFI bundle explicitly.
        creates = [c for c in self.env.calls("kmutil") if "create" in c]
        self.assertTrue(creates)
        bundle_paths = [c[i + 1] for c in creates for i, a in enumerate(c)
                        if a == "--bundle-path" and i + 1 < len(c)]
        for rel in ("Library/Extensions/PhxAccel.kext",
                    "Library/Extensions/NMTrust.kext",
                    "Library/Extensions/NMTrustList.kext",
                    "Library/Extensions/AppleHDA.kext"):
            self.assertIn(str(self.env.root / rel), bundle_paths)

        audit = self.env.run("audit", "--root", str(self.env.root), "--json")
        self.assertEqual(audit.returncode, 0, audit.stderr)
        data = json.loads(audit.stdout)
        trust = data["components"]["nmtrust-list"]["trust"]
        self.assertTrue(trust["present"])
        self.assertTrue(trust["ok"], trust)
        self.assertEqual(trust["missing"], [])
        self.assertEqual(trust["extra"], [])
        self.assertEqual(data["issues"], [])
        self.assertTrue(data["components"]["nmtrust-list"]["auxkc_membership"]
                        ["com.nullarc.NMTrustList"])

    def test_audit_reports_cdhash_drift(self):
        add_macho_plugin(self.env)
        add_nmtrust(self.env)
        result = self.install()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        # Corrupt the list exactly as a hand-edited or stale kext would be.
        info = self.env.root / "Library/Extensions/NMTrustList.kext/Contents/Info.plist"
        with open(info, "wb") as fh:
            plistlib.dump({
                "CFBundleIdentifier": "com.nullarc.NMTrustList",
                "IOKitPersonalities": {"NMTrustList": {
                    "NMTrustCDHashes": [bytes.fromhex("22" * 20)]}},
            }, fh)

        audit = self.env.run("audit", "--root", str(self.env.root), "--json")
        self.assertEqual(audit.returncode, 0, audit.stderr)
        data = json.loads(audit.stdout)
        trust = data["components"]["nmtrust-list"]["trust"]
        self.assertFalse(trust["ok"])
        self.assertTrue(trust["missing"])
        self.assertTrue(trust["extra"])
        self.assertTrue(any("missing CDHashes" in issue for issue in data["issues"]))

    def test_install_without_nmtrust_does_not_invent_one(self):
        result = self.install("nvmtl,nvrm-conf")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse((self.env.root / "Library/Extensions/NMTrustList.kext").exists())
        self.assertEqual(self.env.calls("gen-cdhash"), [])

    def test_staged_nmtrust_kext_and_optional_efi_variant(self):
        staged_kext = self.env.stage / "NMTrust.kext"
        base._kext(staged_kext, "com.nullarc.NMTrust", "1.0.0", "NMTrust", b"staged")
        staged_efi = self.env.stage / "EFI/OC/Kexts/NMTrust.kext"
        base._kext(staged_efi, "com.nullarc.NMTrust", "1.0.0", "NMTrust", b"efi")

        result = self.install("nmtrust-list,nmtrust-efi")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue((self.env.root / "Library/Extensions/NMTrust.kext").is_dir())
        self.assertTrue((self.env.root /
                         "Library/Extensions/NMTrustList.kext/Contents/Info.plist").is_file())
        self.assertTrue((self.env.root /
                         "Volumes/EFI/EFI/OC/Kexts/NMTrust.kext").is_dir())
        listed = self.env.calls("gen-cdhash")
        self.assertTrue(listed, "the staged NMTrust.kext must trigger list regeneration")


class DaemonV040Test(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.env = V040Env(Path(self._tmp.name))

    def tearDown(self):
        self._tmp.cleanup()

    def test_v040_daemons_legacy_warning_and_uninstall(self):
        # The live legacy plist must survive an upgrade untouched.
        legacy = self.env.root / "Library/LaunchDaemons/local.phxboot.plist"
        with open(legacy, "wb") as fh:
            plistlib.dump({"Label": "local.phxboot", "Marker": "live"}, fh)

        result = self.env.run("install", "--root", str(self.env.root),
                              "--stage-dir", str(self.env.stage),
                              "--efi-mount", str(self.env.root / "Volumes/EFI"))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        daemons = self.env.root / "Library/LaunchDaemons"
        for name in ("local.phxv2startup.plist", "local.nullarc.phx-vcn.plist",
                     "local.nullarc.phx-zerocopy.plist",
                     "local.nullarc.phx-power-tune.plist",
                     "local.nullarc.phx-m2-rearm.plist"):
            self.assertTrue((daemons / name).is_file(), name)
        with open(legacy, "rb") as fh:
            self.assertEqual(plistlib.load(fh).get("Marker"), "live",
                             "the staged legacy plist must be ignored")
        support = self.env.root / "Library/Application Support/NullArc"
        for name in ("phx-zerocopy.sh", "phx-power-tune.sh", "phx-vcn.sh",
                     "phx-m2-rearm.sh"):
            self.assertTrue((support / name).is_file(), name)

        audit = self.env.run("audit", "--root", str(self.env.root), "--json")
        data = json.loads(audit.stdout)
        self.assertIn("local.phxboot.plist", data["daemons"]["legacy_present"])
        self.assertTrue(any("legacy daemon" in w for w in data["warnings"]))

        result = self.env.run("uninstall", "--root", str(self.env.root),
                              "--efi-mount", str(self.env.root / "Volumes/EFI"))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(legacy.exists())
        self.assertFalse((daemons / "local.phxv2startup.plist").exists())
        self.assertFalse((support / "phx-vcn.sh").exists())


class OtaRecoveryTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.env = V040Env(Path(self._tmp.name))

    def tearDown(self):
        self._tmp.cleanup()

    def install(self):
        self.plugin_cdhash = add_macho_plugin(self.env, seed=11)
        add_nmtrust(self.env)
        result = self.env.run("install", "--root", str(self.env.root),
                              "--stage-dir", str(self.env.stage),
                              "--efi-mount", str(self.env.root / "Volumes/EFI"))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_snapshot_exists_and_restores_a_wiped_phxgpu(self):
        self.install()
        backup = self.env.root / "private/var/db/nullarc-installer/ota-phxgpu"
        self.assertTrue((backup / "manifest.json").is_file())
        manifest = json.loads((backup / "manifest.json").read_text())
        self.assertEqual(manifest["schema"], "nullarc-ota-phxgpu/1")
        self.assertTrue(manifest["summary"]["cdhashes"] >= 1)

        phxgpu = (self.env.root / "System/Library/CoreServices/CoreTypes.bundle/"
                  "Contents/Library/PhxGPU")
        conf_alias = self.env.root / "Library/GPUBundles/nvmtl/nvrm610.conf"
        shutil.rmtree(phxgpu)          # the OTA rebuild deletes the whole tree

        check = self.env.run("restore-phxgpu", "--root", str(self.env.root),
                             "--check-only", "--json")
        self.assertEqual(check.returncode, 0, check.stderr)
        report = json.loads(check.stdout)
        self.assertEqual(report["status"], "needs-restore")
        self.assertFalse(phxgpu.exists())

        dry = self.env.run("restore-phxgpu", "--root", str(self.env.root),
                           "--dry-run", "--json")
        self.assertEqual(dry.returncode, 0, dry.stderr)
        self.assertEqual(json.loads(dry.stdout)["status"], "would-restore")
        self.assertFalse(phxgpu.exists())

        restored = self.env.run("restore-phxgpu", "--root", str(self.env.root), "--json")
        self.assertEqual(restored.returncode, 0, restored.stdout + restored.stderr)
        report = json.loads(restored.stdout)
        self.assertEqual(report["status"], "restored", report)
        self.assertTrue(report["restored"])

        plugin = self.env.root / PLUGIN_BIN_REL
        self.assertTrue(plugin.is_file())
        self.assertTrue((phxgpu / "nvmtl/nvrm610.conf").is_file())
        alias = self.env.root / "Library/GPUBundles/NVMTLDriver.bundle"
        self.assertTrue(alias.is_symlink())
        self.assertEqual(os.path.realpath(alias),
                         os.path.realpath(phxgpu / "NVMTLDriver.bundle"))
        # The conf alias was a stale hardlink after the restore; it is relinked.
        self.assertEqual(conf_alias.stat().st_ino,
                         (phxgpu / "nvmtl/nvrm610.conf").stat().st_ino)
        # codesign verification ran against the restored bundle.
        self.assertTrue(any("--verify" in c and any("NVMTLDriver.bundle" in a for a in c)
                            for c in self.env.calls("codesign")))
        # CDHashes were cross-checked against the regenerated NMTrustList.kext.
        self.assertTrue(report["trust"]["ok"], report["trust"])
        self.assertIn(self.plugin_cdhash, self.env.trust_list_hashes())

    def test_restore_without_snapshot_fails_cleanly(self):
        result = self.env.run("restore-phxgpu", "--root", str(self.env.root), "--json")
        self.assertEqual(result.returncode, 1)
        self.assertIn("no PhxGPU OTA snapshot", result.stderr)


class LaunchdFilesTest(unittest.TestCase):
    def test_every_launchd_asset_lints(self):
        scripts = sorted(LAUNCHD.glob("*.sh"))
        plists = sorted(LAUNCHD.glob("*.plist"))
        self.assertEqual([p.name for p in scripts],
                         ["phx-bootguard.sh", "phx-lastgood.sh",
                          "phx-m2-rearm.sh", "phx-ota-finish.sh",
                          "phx-power-tune.sh", "phx-vcn.sh",
                          "phx-zerocopy.sh"])
        self.assertEqual(sorted(p.name for p in plists),
                         sorted(["local.phxv2startup.plist",
                                 "local.nullarc.bootguard.plist",
                                 "local.nullarc.lastgood.plist",
                                 "local.nullarc.ota-finish.plist",
                                 "local.nullarc.phx-vcn.plist",
                                 "local.nullarc.phx-zerocopy.plist",
                                 "local.nullarc.phx-power-tune.plist",
                                 "local.nullarc.phx-m2-rearm.plist"]))
        for script in scripts:
            check = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
            self.assertEqual(check.returncode, 0, "%s: %s" % (script, check.stderr))
        for plist in plists:
            check = subprocess.run(["plutil", "-lint", str(plist)], capture_output=True, text=True)
            self.assertEqual(check.returncode, 0, "%s: %s" % (plist, check.stdout))
            with open(plist, "rb") as fh:
                data = plistlib.load(fh)
            self.assertTrue(data.get("Label"))
            self.assertTrue(data.get("ProgramArguments"))
        # No credentials or personal identifiers may be committed with the
        # runtime copies.
        forbidden = ("PRIVATE KEY", "password=", "secret=", "api_key", "apikey")
        for path in scripts + plists:
            text = path.read_text(errors="replace")
            for needle in forbidden:
                self.assertNotIn(needle.lower(), text.lower(), "%s contains %r" % (path, needle))


if __name__ == "__main__":
    unittest.main(verbosity=2)