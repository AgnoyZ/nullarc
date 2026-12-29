#!/usr/bin/env python3
"""gen-cdhash-manifest.py -- offline, read-only CDHash manifest for NMTrust.

SPDX-License-Identifier: MIT

Item #48 / NMTrust. The live 780M stack loads ad-hoc-signed Mach-O images into
Apple-signed processes whose library validation would otherwise refuse them. The
current boot relies on the blunt `amfi_get_out_of_my_way=0x1` / `amfi=0x80`
switch, which disables AMFI's library-validation check for *every* image. NMTrust
replaces that with a per-image allow-list keyed by CDHash.

This tool is the auditable half of that design:

  * it computes the exact CDHash (SHA-256 over the embedded CodeDirectory, the
    20-byte form codesign prints) and the full 32-byte digest, by parsing the
    Mach-O LC_CODE_SIGNATURE itself -- no codesign state is trusted for the
    manifest,
  * it cross-checks its own parse against `codesign -dvvv` when available,
  * it records unsigned images explicitly (NMTrust cannot allow-list an image
    that has no CodeDirectory until it is at least ad-hoc signed),
  * it records the AMFI / Lilu / AMFIPass / SIP readiness of the running host.

The tool never writes outside --output, never touches EFI/AuxKC/NVRAM, and only
runs read-only system commands (sw_vers, csrutil, nvram, sysctl, kextstat,
codesign -d, uname).

Usage:
    python3 tools/security/gen-cdhash-manifest.py
    python3 tools/security/gen-cdhash-manifest.py --json manifest.json
    python3 tools/security/gen-cdhash-manifest.py --verify manifest.json
"""

from __future__ import annotations

import argparse
import base64
import datetime as _dt
import hashlib
import json
import os
import pathlib
import re
import struct
import subprocess
import sys

SCHEMA = "nmtrust-cdhash-manifest/1"

LC_CODE_SIGNATURE = 0x1D
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_CODEDIRECTORY_OLD = 0xFADE0C01
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSSLOT_CODEDIRECTORY = 0

DEFAULT_BUNDLES = [
    "/Library/GPUBundles/NVMTLDriver.bundle",
    "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle",
]
DEFAULT_DYLIB_DIRS = [
    "/Library/GPUBundles/nvmtl",
]
OPTIONAL_VIDEO_PLUGIN_BUNDLE = "/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle"
OPTIONAL_VIDEO_PLUGIN_BINARY = (
    OPTIONAL_VIDEO_PLUGIN_BUNDLE + "/Contents/MacOS/PhxVcnVideoDecoder"
)

# The resolved live GPU tree on this machine (/Library/GPUBundles/NVMTLDriver.bundle is a symlink into it).
# NMTrust matches on the vnode path csfg_get_path() reports, which is this resolved prefix.
GPU_ROOT = "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU"
GPU_NVMTL_MACOS = "NVMTLDriver.bundle/Contents/MacOS"
# Every Mach-O image NMTrust must let through, exactly as the live tree lays it out. Symlinks
# (libvulkan.1.dylib, libvulkan.dylib) are not separate images: their target's cdhash covers them.
TRUST_IMAGES = [
    GPU_NVMTL_MACOS + "/NVMTLDriver",
    GPU_NVMTL_MACOS + "/libnvmtl_translate.dylib",
    GPU_NVMTL_MACOS + "/libnmxvt.dylib",
    GPU_NVMTL_MACOS + "/libnvencvt.dylib",
    GPU_NVMTL_MACOS + "/air-runtime/libLLVM.dylib",
    GPU_NVMTL_MACOS + "/air-runtime/libzstd.1.dylib",
    "nvmtl/libphxvcnvt.dylib",
    "nvmtl/libvulkan.1.4.362.dylib",
    "nvmtl/libvulkan_radeon.dylib",
]
STRICT_TRUST_IMAGES = [
    GPU_NVMTL_MACOS + "/NVMTLDriver",
    GPU_NVMTL_MACOS + "/libnmxvt.dylib",
    GPU_NVMTL_MACOS + "/libnvencvt.dylib",
    "nvmtl/libphxvcnvt.dylib",
    "nvmtl/libnullarc_air_nir.dylib",
]
TRUST_LIST_TEMPLATE = os.path.join(
    os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))),
    "src", "nmtrust", "NMTrustList-Info.plist.in")
TRUST_LIST_MARKER = "<!-- NMTRUST_CDHASHES -->"

# Mach-O magic numbers, keyed by the first four bytes on disk.
MH_MAGIC_64_LE = b"\xcf\xfa\xed\xfe"
MH_MAGIC_LE = b"\xce\xfa\xed\xfe"
MH_CIGAM_64 = b"\xfe\xed\xfa\xcf"
MH_CIGAM = b"\xfe\xed\xfa\xce"


def _host_tool(name, default):
    """Offline test hook: NULLARC_<NAME>_BIN overrides a read-only host query binary."""
    override = os.environ.get(f"NULLARC_{name}_BIN")
    return override if override else default


def run_readonly(argv):
    try:
        p = subprocess.run(argv, capture_output=True, text=True, timeout=15)
        return p.returncode, p.stdout.strip(), p.stderr.strip()
    except (OSError, subprocess.SubprocessError) as exc:
        return 127, "", str(exc)


def safe_realpath(path):
    """realpath() raises PermissionError on macOS when an intermediate directory
    is not searchable; the manifest must still record the image (as unreadable)
    instead of aborting the whole run."""
    try:
        return os.path.realpath(path)
    except OSError:
        return os.path.abspath(path)


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_macho_codedirectory(path):
    """Return (cdhash20_hex, cdhash_full_hex, hash_type_name, signed) or None.

    The CDHash is the hash of the CodeDirectory blob itself. codesign prints the
    first 20 bytes; the full 32-byte SHA-256 is what modern AMFI code-sign
    checks use for ad-hoc images.
    """
    with open(path, "rb") as fh:
        data = fh.read()
    if len(data) < 32:
        return None
    magic = data[:4]
    if magic == MH_MAGIC_64_LE:
        endian, is64 = "<", True
    elif magic == MH_CIGAM_64:
        endian, is64 = ">", True
    elif magic == MH_MAGIC_LE:
        endian, is64 = "<", False
    elif magic == MH_CIGAM:
        endian, is64 = ">", False
    else:
        return None
    # mach_header(_64): magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds,
    # flags [, reserved]. ncmds is at offset 16 for both widths.
    ncmds = struct.unpack_from(endian + "I", data, 16)[0]
    off = 32 if is64 else 28
    for _ in range(ncmds):
        if off + 8 > len(data):
            break
        cmd, cmdsize = struct.unpack_from(endian + "II", data, off)
        if cmdsize < 8:
            break
        if cmd == LC_CODE_SIGNATURE:
            dataoff, datasize = struct.unpack_from(endian + "II", data, off + 8)
            blob = data[dataoff:dataoff + datasize]
            cd = _extract_codedirectory(blob)
            if cd is None or len(cd) < 38:
                return None
            # The CDHash is the hash of the whole CodeDirectory blob (its own
            # big-endian `length` field bounds it), NOT of the file or of the
            # enclosing SuperBlob.
            hash_type = cd[37]
            if hash_type == 2:      # SHA-256
                digest = hashlib.sha256(cd).digest()
                name = "sha256"
            elif hash_type == 1:    # SHA-1
                digest = hashlib.sha1(cd).digest()
                name = "sha1"
            else:
                digest = hashlib.sha256(cd).digest()
                name = "sha256?"
            return digest[:20].hex(), digest.hex(), name, True
        off += cmdsize
    return None


def _extract_codedirectory(blob):
    """LC_CODE_SIGNATURE points at an embedded-signature SuperBlob; return the
    CodeDirectory it contains (or the blob itself for an older direct layout)."""
    if len(blob) < 12:
        return None
    magic, length = struct.unpack_from(">II", blob, 0)
    if magic == CSMAGIC_EMBEDDED_SIGNATURE:
        count = struct.unpack_from(">I", blob, 8)[0]
        for i in range(count):
            index_off = 12 + i * 8
            if index_off + 8 > len(blob):
                break
            slot_type, cd_off = struct.unpack_from(">II", blob, index_off)
            if slot_type != CSSLOT_CODEDIRECTORY:
                continue
            if cd_off + 8 > len(blob):
                return None
            cd_magic, cd_len = struct.unpack_from(">II", blob, cd_off)
            if cd_magic not in (CSMAGIC_CODEDIRECTORY, CSMAGIC_CODEDIRECTORY_OLD):
                return None
            return blob[cd_off:cd_off + min(cd_len, len(blob) - cd_off)]
        return None
    if magic in (CSMAGIC_CODEDIRECTORY, CSMAGIC_CODEDIRECTORY_OLD):
        return blob[:min(length, len(blob))]
    return None


def codesign_info(path):
    rc, out, err = run_readonly(["/usr/bin/codesign", "-dvvv", path])
    text = out + "\n" + err
    info = {"codesign_ok": rc == 0, "cdhash": None, "flags": None, "identifier": None,
            "team": None, "raw": None}
    if rc != 0:
        return info
    info["raw"] = text.strip().splitlines()
    m = re.search(r"^CDHash=([0-9a-fA-F]{20,64})", text, re.M)
    if m:
        info["cdhash"] = m.group(1).lower()
    m = re.search(r"flags=([^ ]+)", text)
    if m:
        info["flags"] = m.group(1)
    m = re.search(r"^Identifier=(.+)$", text, re.M)
    if m:
        info["identifier"] = m.group(1).strip()
    m = re.search(r"^TeamIdentifier=(.+)$", text, re.M)
    if m:
        info["team"] = m.group(1).strip()
    return info


def bundle_executables(bundle):
    """Every Mach-O under a bundle: the CFBundleExecutable plus Contents/MacOS/*."""
    exes = []
    p = pathlib.Path(bundle)
    if not p.exists():
        return exes
    macos = p / "Contents" / "MacOS"
    if macos.is_dir():
        for f in sorted(macos.iterdir()):
            if f.is_file() and not f.name.startswith("."):
                exes.append(f)
    return exes


def dylibs_in(directory):
    p = pathlib.Path(directory)
    if not p.is_dir():
        return []
    out = []
    try:
        children = sorted(p.iterdir())
    except OSError:
        return out
    for f in children:
        try:
            if f.is_file() and f.suffix == ".dylib":
                out.append(f)
        except OSError:
            continue
    return out


def image_entry(path):
    real = safe_realpath(path)
    entry = {
        "path": str(path),
        "realpath": real,
        "size": None,
        "sha256_file": None,
        "signed": False,
        "cdhash_sha256_20": None,
        "cdhash_full_sha256": None,
        "hash_type": None,
        "codesign": None,
        "error": None,
    }
    try:
        entry["size"] = os.path.getsize(real)
        entry["sha256_file"] = sha256_file(real)
    except OSError as exc:
        entry["error"] = f"read: {exc}"
        return entry
    parsed = None
    try:
        parsed = parse_macho_codedirectory(real)
    except (OSError, struct.error, ValueError) as exc:
        entry["error"] = f"parse: {exc}"
    if parsed:
        entry["signed"] = True
        entry["cdhash_sha256_20"], entry["cdhash_full_sha256"], entry["hash_type"], _ = parsed
    cs = codesign_info(real)
    entry["codesign"] = {k: v for k, v in cs.items() if k != "raw"}
    # Cross-check: our parser against codesign's printed CDHash (first 20 bytes).
    if parsed and cs.get("cdhash"):
        mine = entry["cdhash_sha256_20"]
        theirs = cs["cdhash"][:40]
        entry["codesign_matches_parser"] = (mine == theirs)
    elif parsed:
        entry["codesign_matches_parser"] = None
    return entry


def kext_rows():
    rc, out, _ = run_readonly([_host_tool("KEXTSTAT", "/usr/sbin/kextstat")])
    rows = []
    if rc != 0:
        return rows
    for line in out.splitlines():
        if any(k in line for k in ("as.vit9696.Lilu", "com.dhinakg.AMFIPass",
                                    "org.drip.PhxBringup", "com.luuumi.PhxAccel")):
            rows.append(line.strip())
    return rows


def host_state():
    rc, ver, _ = run_readonly([_host_tool("SW_VERS", "/usr/bin/sw_vers"), "-productVersion"])
    _, build, _ = run_readonly([_host_tool("SW_VERS", "/usr/bin/sw_vers"), "-buildVersion"])
    _, uname, _ = run_readonly([_host_tool("UNAME", "/usr/bin/uname"), "-m"])
    rc, bootargs, _ = run_readonly([_host_tool("NVRAM", "/usr/sbin/nvram"), "boot-args"])
    if rc != 0 or not bootargs:
        _, bootargs, _ = run_readonly([_host_tool("SYSCTL", "/usr/sbin/sysctl"), "-n", "kern.bootargs"])
    bootargs = bootargs.replace("boot-args\t", "").strip()
    _, sip, _ = run_readonly([_host_tool("CSRUTIL", "/usr/bin/csrutil"), "status"])
    # amfi=0x80 sets the "allow untrusted kexts / unsigned" AMFI debug flags;
    # amfi_get_out_of_my_way=0x1 / 0x2 disables library validation entirely.
    amfi = {
        "boot_args": bootargs,
        "amfi_get_out_of_my_way": bool(re.search(r"amfi_get_out_of_my_way=0x[1-9a-fA-F]", bootargs)),
        "amfi_flag": bool(re.search(r"(?:^|\s)amfi=0x[1-9a-fA-F]", bootargs)),
        "amfipass": "-amfipassbeta" in bootargs or "AMFIPass" in " ".join(kext_rows()),
        "sip_status": sip,
        "sip_disabled": "disabled" in sip.lower(),
    }
    return {
        "os_version": ver,
        "os_build": build,
        "arch": uname,
        "amfi": amfi,
        "kexts": kext_rows(),
    }


def build_manifest(extra_paths, root=""):
    entries = []
    seen = set()

    def _rooted(live_path):
        if root in (None, "", "/"):
            return live_path
        return os.path.join(root.rstrip("/"), live_path.lstrip("/"))

    for bundle in DEFAULT_BUNDLES:
        for exe in bundle_executables(_rooted(bundle)):
            real = safe_realpath(exe)
            if real not in seen:
                seen.add(real)
                entries.append(image_entry(exe))
    for directory in DEFAULT_DYLIB_DIRS:
        for lib in dylibs_in(_rooted(directory)):
            real = safe_realpath(lib)
            if real not in seen:
                seen.add(real)
                entries.append(image_entry(lib))
    for p in extra_paths:
        real = safe_realpath(p)
        if real not in seen:
            seen.add(real)
            entries.append(image_entry(p))
    return {
        "schema": SCHEMA,
        "generated_utc": _dt.datetime.now(_dt.timezone.utc).isoformat(timespec="seconds"),
        "host": host_state(),
        "entries": entries,
        "summary": {
            "images": len(entries),
            "signed": sum(1 for e in entries if e["signed"]),
            "unsigned": sum(1 for e in entries if not e["signed"]),
            "unreadable": sum(1 for e in entries if e["error"]),
            "parser_disagrees_with_codesign": sum(
                1 for e in entries if e.get("codesign_matches_parser") is False),
        },
    }


def print_human(manifest):
    h = manifest["host"]
    a = h["amfi"]
    print(f"NMTrust CDHash manifest  ({manifest['generated_utc']})")
    print(f"host: macOS {h['os_version']} ({h['os_build']}) {h['arch']}")
    print(f"  SIP: {a['sip_status']}")
    print(f"  boot-args: {a['boot_args'] or '(none)'}")
    print(f"  amfi_get_out_of_my_way={'yes' if a['amfi_get_out_of_my_way'] else 'no'}  "
          f"amfi=0x80={'yes' if a['amfi_flag'] else 'no'}  AMFIPass={'yes' if a['amfipass'] else 'no'}")
    for row in h["kexts"]:
        print(f"  kext: {row}")
    print()
    print(f"{'CDHash (20B sha256)':42}  {'signed':6}  path")
    for e in manifest["entries"]:
        cd = e["cdhash_sha256_20"] or "-"
        ok = "yes" if e["signed"] else "NO"
        note = ""
        if e.get("codesign_matches_parser") is False:
            note = "  [codesign disagrees]"
        if e.get("error"):
            note += f"  [{e['error']}]"
        print(f"{cd:42}  {ok:6}  {e['path']}{note}")
    s = manifest["summary"]
    print()
    print(f"images={s['images']} signed={s['signed']} unsigned={s['unsigned']} "
          f"unreadable={s['unreadable']} parser_disagreements={s['parser_disagrees_with_codesign']}")


def verify(manifest_path):
    manifest = json.load(open(manifest_path, "r", encoding="utf-8"))
    if manifest.get("schema") != SCHEMA:
        print(f"verify: unknown schema {manifest.get('schema')!r}", file=sys.stderr)
        return 2
    drift = 0
    for e in manifest.get("entries", []):
        cur = image_entry(e["path"])
        if not e.get("signed"):
            # An unsigned image has no CDHash to compare; record the file hash.
            same = cur.get("sha256_file") == e.get("sha256_file")
            if not same:
                drift += 1
                print(f"DRIFT (file hash) {e['path']}")
            continue
        same = cur.get("cdhash_sha256_20") == e.get("cdhash_sha256_20")
        if not same:
            drift += 1
            print(f"DRIFT {e['path']}: manifest {e.get('cdhash_sha256_20')} "
                  f"now {cur.get('cdhash_sha256_20')}")
    print(f"verify: {len(manifest.get('entries', []))} images, {drift} drifted")
    return 0 if drift == 0 else 1


def emit_trust_list_kext(extra_paths, out_dir, gpu_root=None, strict_standalone=False):
    """Write <out_dir>/Contents/Info.plist from the live GPU tree plus --extra-binary.

    ``gpu_root`` remaps the PhxGPU tree into a fake root (``--root``); the
    installer uses exactly this entry point so the list always describes the
    bytes that were just installed.  Every image must be signed and this
    tool's parsed cdhash must match `codesign -dvvv` exactly: NMTrust is
    fail-closed, so an image with no CodeDirectory cannot be allow-listed and
    is a hard error, not a warning.
    Duplicate 20-byte cdhashes (the live tree ships several identical dylibs) are stored once.
    """
    gpu = gpu_root or GPU_ROOT
    if strict_standalone:
        required = {STRICT_TRUST_IMAGES[0], STRICT_TRUST_IMAGES[-1]}
        paths = [os.path.join(gpu, rel) for rel in STRICT_TRUST_IMAGES
                 if rel in required or os.path.exists(os.path.join(gpu, rel))]
    else:
        paths = [os.path.join(gpu, rel) for rel in TRUST_IMAGES]
    paths.extend(extra_paths)

    rows = []
    seen = {}
    for path in paths:
        if not os.path.exists(path):
            print(f"STOP: missing trust image {path}", file=sys.stderr)
            return 1
        e = image_entry(path)
        if not e.get("signed"):
            print(f"STOP: {path} has no CodeDirectory ({e.get('error') or 'unsigned'}); cannot allow-list it",
                  file=sys.stderr)
            return 1
        if e.get("codesign_matches_parser") is not True:
            print(f"STOP: {path}: parser/codesign disagree "
                  f"(parser {e.get('cdhash_sha256_20')} vs codesign "
                  f"{(e.get('codesign') or {}).get('cdhash')})", file=sys.stderr)
            return 1
        cd = e["cdhash_sha256_20"]
        if cd in seen:
            rows.append((cd, path, seen[cd]))
            continue
        seen[cd] = path
        rows.append((cd, path, None))

    out_kext = pathlib.Path(out_dir)
    contents = out_kext / "Contents"
    contents.mkdir(parents=True, exist_ok=True)
    try:
        template = pathlib.Path(TRUST_LIST_TEMPLATE).read_text(encoding="utf-8")
    except OSError as exc:
        print(f"STOP: cannot read {TRUST_LIST_TEMPLATE}: {exc}", file=sys.stderr)
        return 1
    if template.count(TRUST_LIST_MARKER) != 1:
        print(f"STOP: {TRUST_LIST_TEMPLATE} lacks exactly one {TRUST_LIST_MARKER}", file=sys.stderr)
        return 1
    lines = []
    for cd in sorted(seen):
        b64 = base64.b64encode(bytes.fromhex(cd)).decode("ascii")
        lines.append("\t\t\t\t<data>%s</data>" % b64)
    info = template.replace(TRUST_LIST_MARKER, "\n".join(lines))
    info_path = contents / "Info.plist"
    info_path.write_text(info, encoding="utf-8")

    lint = subprocess.run(["/usr/bin/plutil", "-lint", str(info_path)], capture_output=True, text=True)
    if lint.returncode != 0:
        print(f"STOP: generated Info.plist does not lint: {lint.stdout}{lint.stderr}", file=sys.stderr)
        return 1

    print(f"NMTrustList.kext: {len(seen)} unique cdhash(es) from {len(paths)} image(s)")
    print(f"{'CDHash (20B sha256)':42}  image")
    for cd, path, dup_of in rows:
        note = f"  (same cdhash as {dup_of})" if dup_of else ""
        print(f"{cd:42}  {path}{note}")
    print(f"wrote {info_path}")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description="Compute/verify NMTrust CDHash manifests (offline).")
    ap.add_argument("--root", default="", metavar="DIR",
                    help="map every live system path under DIR (offline/fake-root testing)")
    ap.add_argument("--json", metavar="PATH", help="write the manifest JSON here")
    ap.add_argument("--verify", metavar="MANIFEST", help="verify a previously written manifest")
    ap.add_argument("--extra", action="append", default=[], metavar="PATH",
                    help="additional Mach-O image to include in the JSON manifest (repeatable)")
    ap.add_argument("--extra-binary", action="append", default=[], metavar="PATH",
                    help="additional Mach-O image to allow-list in --emit-trust-list-kext (repeatable; e.g. the "
                         "staged hardened NVMTLDriver)")
    ap.add_argument("--emit-trust-list-kext", metavar="DIR",
                    help="write DIR/Contents/Info.plist (pass the NMTrustList.kext directory) from the live GPU "
                         "tree + --extra-binary")
    ap.add_argument("--include-video-plugin", action="store_true",
                    help="opt-in: also include PhxVcnVideoDecoder.bundle binary (default: "
                         "/Library/Video/Plug-Ins/PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder, "
                         "remapped by --root or overridden by --video-plugin-bundle); default behavior is unchanged")
    ap.add_argument("--video-plugin-bundle", metavar="DIR",
                    help="explicit path to a staged PhxVcnVideoDecoder.bundle (implies --include-video-plugin)")
    ap.add_argument("--strict-standalone", action="store_true",
                    help="trust the strict standalone Native Metal and VCN images")
    ap.add_argument("--gpu-root", metavar="DIR",
                    help="explicit PhxGPU tree (default: GPU_ROOT, remapped by --root)")
    ap.add_argument("--quiet", action="store_true", help="only print the JSON")
    args = ap.parse_args(argv)

    root = "" if args.root in (None, "", "/") else args.root
    gpu_root = args.gpu_root
    if gpu_root is None and root:
        gpu_root = os.path.join(root.rstrip("/"), GPU_ROOT.lstrip("/"))

    extra_manifest = list(args.extra)
    extra_trust = list(args.extra_binary)
    if args.include_video_plugin or args.video_plugin_bundle:
        if args.video_plugin_bundle:
            plugin_bin = os.path.join(
                args.video_plugin_bundle, "Contents", "MacOS", "PhxVcnVideoDecoder")
        elif root:
            plugin_bin = os.path.join(
                root.rstrip("/"), OPTIONAL_VIDEO_PLUGIN_BINARY.lstrip("/"))
        else:
            plugin_bin = OPTIONAL_VIDEO_PLUGIN_BINARY
        if plugin_bin not in extra_manifest:
            extra_manifest.append(plugin_bin)
        if plugin_bin not in extra_trust:
            extra_trust.append(plugin_bin)

    if args.emit_trust_list_kext:
        return emit_trust_list_kext(extra_trust, args.emit_trust_list_kext,
                                    gpu_root=gpu_root, strict_standalone=args.strict_standalone)

    if args.verify:
        return verify(args.verify)

    manifest = build_manifest(extra_manifest, root=root)
    if args.json:
        with open(args.json, "w", encoding="utf-8") as fh:
            json.dump(manifest, fh, indent=2, sort_keys=True)
            fh.write("\n")
        print(f"wrote {args.json}")
    if not args.quiet:
        print_human(manifest)
    else:
        print(json.dumps(manifest, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
