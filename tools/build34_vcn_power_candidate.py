#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the build34 VCN power candidate privately, beside a control rebuilt from the baseline.

Two bundles come out of this, through the unchanged src/phxbringup/build.sh recipe and the pinned MacKernelSDK:

  * the control: the exact accepted baseline source (PhxBringup.cpp 81f45aa2...). Its binary must be the accepted R1b
    image byte for byte (0414c221...). If it is not, the toolchain, the SDK or the recipe has moved and nothing the
    candidate bundle shows could be attributed to the four lines, so the run refuses.
  * the candidate: the same inputs with only tools/upstream34_layout/vcn_power.py's transform applied. Its import set
    must equal the control's: the change adds no symbol.

It never installs, mounts the EFI, opens a client, loads or unloads a kext, sends an SMU message or touches a register.
"""

import argparse
from collections import Counter
import json
from pathlib import Path
import platform
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from upstream34_layout import ring_padding_candidate as common
from upstream34_layout import vcn_power

EXE = "Contents/MacOS/PhxBringup"
BUNDLE = "src/phxbringup/build/PhxBringup.kext"
UNCHANGED_BUNDLE_FILES = ("Contents/Info.plist", "Contents/_CodeSignature/CodeResources")
ACCEPTED_R1B_BINARY = "0414c22119bad9526a33ec97bb56b9e7a8fd26320976cf24e0cb541d0d882d10"
ACCEPTED_WARNINGS = {"declaration shadows a field of 'PhxBringup' [-Wshadow]": 3}
BRANCH = "upstream34/vram-layout-fix"
INPUTS = common.SOURCE_INPUTS


def read_sources():
    """The worktree's build inputs, each equal to the committed one on the default branch."""
    if subprocess.check_output(["/usr/bin/git", "symbolic-ref", "--short", "HEAD"], cwd=ROOT,
                               text=True, timeout=15).strip() != BRANCH:
        raise ValueError("Default build34 only")
    inputs = {}
    for name in INPUTS:
        path = ROOT / name
        if path.is_symlink() or not path.is_file():
            raise ValueError("regular source required: " + name)
        inputs[name] = path.read_bytes()
        if subprocess.check_output(["/usr/bin/git", "show", "HEAD:" + name], cwd=ROOT,
                                   timeout=15) != inputs[name]:
            raise ValueError("worktree build input differs from HEAD: " + name)
    return inputs


def candidate_inputs(inputs):
    """The baseline with vcn_power's transform applied and nothing else."""
    proposed = dict(inputs)
    proposed.update(vcn_power.candidate_sources(inputs[common.DRIVER], inputs["src/phxbringup/PhxNativeABI.h"]))
    for name in INPUTS:
        if name not in (common.DRIVER, "src/phxbringup/PhxNativeABI.h") and proposed[name] != inputs[name]:
            raise ValueError("protected build input changed")
    return proposed


def freeze(directory, inputs):
    for name, blob in inputs.items():
        path = directory / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(blob)


def imports(binary):
    """Undefined (imported) symbols of a kext bundle binary, as a set."""
    out = subprocess.run(["/usr/bin/nm", "-arch", "x86_64", "-u", str(binary)], capture_output=True, text=True,
                         check=True, timeout=60).stdout
    return {line.strip() for line in out.splitlines() if line.strip()}


def section_table(data):
    """Every section as (segment, name, address, size, file offset), read from the Mach-O header."""
    _, _, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", data, 0)
    offset, sections = 32, []
    for _ in range(ncmds):
        command, length = struct.unpack_from("<II", data, offset)
        if command == 0x19:
            for s in range(struct.unpack_from("<I", data, offset + 64)[0]):
                so = offset + 72 + s * 80
                sections.append((data[so + 16:so + 32].rstrip(b"\0").decode(), data[so:so + 16].rstrip(b"\0").decode(),
                                 *struct.unpack_from("<QQI", data, so + 32)))
        offset += length
    return sections


def machine_code_delta(binary, control, candidate):
    """Account for every byte that differs between the control and the candidate image.

    The compiler turned doDbgSmu's switch into a 64-bit bitmap (`movabs $bitmap` ... `bt %esi`): one bit per message id
    the allow-list names. So the whole change is expected to be two bits of one immediate. This reads the images and
    checks that: the only bytes that differ inside a section's contents lie in one aligned 8-byte word of __TEXT,__text,
    and that word's two readings differ by exactly the bits of PowerDownVcn (0x06) and PowerUpVcn (0x07) and nothing else.
    Whatever else differs must sit outside section contents (the load commands: the image UUID and the code signature,
    which change with any change to the code).
    """
    if len(control) != len(candidate):
        raise ValueError("images differ in length")
    sections = section_table(control)
    if sections != section_table(candidate):
        raise ValueError("section layout differs between control and candidate")
    differing = [i for i in range(len(control)) if control[i] != candidate[i]]
    runs = []
    for i in differing:
        if runs and i - runs[-1][1] <= 16:
            runs[-1][1] = i
        else:
            runs.append([i, i])
    text = [s for s in sections if s[0] == "__TEXT" and s[1] == "__text"]
    if len(text) != 1:
        raise ValueError("expected one __TEXT,__text section")
    _, _, taddr, tsize, toff = text[0]
    # doDbgSmu's range: its symbol and the next symbol in address order, from the image's own symbol table
    symbols = []
    for l in subprocess.run(["/usr/bin/nm", "-arch", "x86_64", "-n", str(binary)], capture_output=True, text=True,
                           check=True, timeout=60).stdout.splitlines():
        parts = l.split()
        if len(parts) == 3 and parts[1] in ("t", "T"):
            symbols.append((int(parts[0], 16), parts[2]))
    sig = next((i for i, (_, n) in enumerate(symbols) if "8doDbgSmuE" in n), None)
    if sig is None or sig + 1 >= len(symbols):
        raise ValueError("doDbgSmu not found in the symbol table")
    smu_lo, smu_hi = symbols[sig][0], symbols[sig + 1][0]
    inside = [i for i in differing if toff <= i < toff + tsize]
    in_doDbgSmu = [i for i in inside if smu_lo <= taddr + (i - toff) < smu_hi]
    # every differing byte inside any section's contents
    in_contents = [i for i in differing if any(s[4] <= i < s[4] + s[3] for s in sections)]
    # the differing bytes of __text must form one run and lie inside one instruction immediate; which instruction
    # is read from the disassembly at that address, not assumed from alignment (movabs has none)
    runs_inside = []
    for i in inside:
        if runs_inside and i - runs_inside[-1][1] <= 8:
            runs_inside[-1][1] = i
        else:
            runs_inside.append([i, i])
    one_run = in_contents == inside and len(runs_inside) == 1
    in_that_function = in_doDbgSmu == inside
    bitmap = None
    if one_run:
        listing = subprocess.run(["/usr/bin/otool", "-arch", "x86_64", "-tvV", str(binary)],
                                capture_output=True, check=True, timeout=120).stdout.decode(errors="replace")
        lo, hi = runs_inside[0]
        line = next((l for l in listing.splitlines()
                     if re.match(r"^[0-9a-f]{16}\s+movabsq\s+\$0x[0-9a-f]+, %rcx", l)
                     and toff + (int(l[:16], 16) - taddr) + 2 <= lo and hi < toff + (int(l[:16], 16) - taddr) + 10), None)
        if line is not None:
            imm = toff + (int(line[:16], 16) - taddr) + 2
            if control[imm - 2:imm] == b"\x48\xb9":
                bitmap = (imm, int(line.split("$")[1].split(",")[0], 16))
    result = {
        "image_length_equal": True,
        "differing_bytes": len(differing),
        "differing_runs": [{"file_offset": "0x%x" % s, "length": e - s + 1,
                           "where": next(("%s,%s" % (x[0], x[1]) for x in sections if x[4] <= s and s < x[4] + x[3]),
                                         "load commands (UUID / code signature)")}
                          for s, e in runs],
        "differing_bytes_inside_section_contents": len(in_contents),
        "all_code_differences_inside_doDbgSmu": in_that_function,
        "doDbgSmu_range": {"start": "0x%x" % smu_lo, "end": "0x%x" % smu_hi, "bytes": smu_hi - smu_lo},
        "all_code_differences_in_one_instruction_immediate": one_run and in_that_function and bitmap is not None,
    }
    if bitmap is None:
        return result
    w, _ = bitmap
    c, d = struct.unpack_from("<Q", control, w)[0], struct.unpack_from("<Q", candidate, w)[0]
    added, removed = d & ~c, c & ~d
    result.update({
        "allow_list_word": {"file_offset": "0x%x" % w, "vm_address": "0x%x" % (taddr + w - toff),
                            "instruction": line.split("\t", 1)[1].split("##")[0].strip(),
                            "inside": "IOAccelPhxNativeClient::doDbgSmu"},
        "allow_list_bitmap_control": "0x%016x" % c,
        "allow_list_bitmap_candidate": "0x%016x" % d,
        "allow_list_ids_control": [i for i in range(64) if c >> i & 1],
        "allow_list_ids_candidate": [i for i in range(64) if d >> i & 1],
        "allow_list_ids_added": [i for i in range(64) if added >> i & 1],
        "allow_list_ids_removed": [i for i in range(64) if removed >> i & 1],
    })
    return result


def build_one(out, label, inputs, sdk_copy, tool_hashes):
    source = out / (label + "-source")
    freeze(source, inputs)
    evidence = {}

    def run(step, *args):
        result = subprocess.run([str(a) for a in args], cwd=source, stdin=subprocess.DEVNULL, capture_output=True,
                                timeout=300)
        (out / (label + "-" + step + ".log")).write_bytes(result.stdout + result.stderr)
        evidence[step] = {"returncode": result.returncode,
                          "stdout_sha256": common.sha(result.stdout),
                          "stderr_sha256": common.sha(result.stderr)}
        if result.returncode:
            raise RuntimeError(label + ": " + step + " failed; see the private log")
        return result.stderr.decode(errors="replace")

    log = run("compile", "/usr/bin/nice", "-n", "10", "/bin/sh",
              str(source / "src/phxbringup/build.sh"), str(sdk_copy))
    bundle = source / "src/phxbringup/build/PhxBringup.kext"
    binary = bundle / EXE
    (bundle / "Contents/Info.plist").write_bytes(common.control_metadata(inputs["src/phxbringup/Info.plist"]))
    identity = common.macho_identity(binary.read_bytes())
    run("sign", "/usr/bin/codesign", "--force", "--sign", "-", str(bundle))
    run("signature", "/usr/bin/codesign", "--verify", "--strict", str(bundle))
    run("architecture", "/usr/bin/lipo", str(binary), "-verify_arch", "x86_64")
    signed = common.macho_identity(binary.read_bytes())
    if any(signed[key] != identity[key] for key in ("architecture", "filetype", "image_uuid_private")):
        raise ValueError("Mach-O identity drift during signing")
    if any((source / name).read_bytes() != blob for name, blob in inputs.items()):
        raise ValueError("frozen source drift")
    if any(common.file_sha(path) != digest for path, digest in tool_hashes.items()):
        raise ValueError("toolchain drift during the build")
    warnings = Counter(line.split("warning:", 1)[1].strip() for line in log.splitlines() if "warning:" in line)
    report = {
        "input_sha256": {name: common.sha(blob) for name, blob in inputs.items()},
        "identity_private": signed,
        "bundle_files_sha256_private": common.tree_files(bundle),
        "import_count": len(imports(binary)),
        "warnings": dict(warnings),
        "checks": evidence,
    }
    return report, binary, signed, dict(warnings)


def build(sdk, out):
    if platform.system() != "Darwin" or platform.machine() != "x86_64":
        raise RuntimeError("Intel macOS required")
    out = out.resolve()
    if out.exists() or ROOT / "build" not in out.parents or not out.name.endswith("-private"):
        raise ValueError("fresh ignored output directory inside the worktree build directory, ending -private")
    subprocess.run(["/usr/bin/git", "check-ignore", "-q", str(out)], cwd=ROOT, check=True, timeout=15)

    inputs = read_sources()
    proposed = candidate_inputs(inputs)
    sdk_blobs = common.sdk_inputs(sdk)
    compiler = Path(subprocess.check_output(["/usr/bin/xcrun", "--find", "clang++"], text=True, timeout=15).strip()).resolve()
    tool_hashes = {p: common.file_sha(p) for p in
                   [compiler, Path("/usr/bin/codesign"), Path("/usr/bin/nm"), Path("/usr/bin/lipo"),
                    Path("/usr/bin/clang"), Path("/usr/bin/clang++"), Path("/bin/sh")]}
    transform = Path(vcn_power.__file__).read_bytes()
    recipe = Path(__file__).read_bytes()

    out.mkdir(parents=True, mode=0o700)
    sdk_copy = out / "MacKernelSDK-pinned-private"
    freeze(sdk_copy, sdk_blobs)
    report = {
        "schema_version": 1,
        "status": "building-private-vcn-power-candidate",
        "kernel_build": 34,
        "branch": BRANCH,
        "head": subprocess.check_output(["/usr/bin/git", "rev-parse", "HEAD"], cwd=ROOT, text=True,
                                        timeout=15).strip(),
        "sdk_commit": common.SDK_PIN,
        "transform": "tools/upstream34_layout/vcn_power.py",
        "transform_sha256": common.sha(transform),
        "recipe_sha256": common.sha(recipe),
        "tool_sha256_private": {str(p): d for p, d in tool_hashes.items()},
        "change": "debug SMU allow-list names PowerUpVcn (0x07) and PowerDownVcn (0x06); nothing else",
        "installed": False, "loaded": False, "GPU_executed": False, "smu_messages_sent": 0, "power_actions": 0,
        "deployment_admitted": False, "fresh_scope_and_authorization_required": True,
    }

    def save():
        (out / "build-report-private.json").write_text(json.dumps(report, indent=2) + "\n")

    save()
    control, control_binary, control_identity, control_warnings = build_one(out, "control", inputs, sdk_copy, tool_hashes)
    save()
    # The control is the proof the toolchain still produces the accepted image. Without it the candidate says nothing.
    if control_identity["binary_sha256"] != ACCEPTED_R1B_BINARY:
        raise ValueError("control rebuild is not the accepted R1b image (toolchain, SDK or recipe drift)")
    if control_warnings != ACCEPTED_WARNINGS:
        raise ValueError("control warnings differ from the accepted build")
    candidate, candidate_binary, candidate_identity, candidate_warnings = build_one(
        out, "candidate", proposed, sdk_copy, tool_hashes)
    save()
    control_imports, candidate_imports = imports(control_binary), imports(candidate_binary)
    control_files = common.tree_files(out / "control-source" / BUNDLE)
    candidate_files = common.tree_files(out / "candidate-source" / BUNDLE)
    # The bundle holds exactly the executable, its metadata and the ad-hoc signature's resource seal. Only the
    # executable carries the change: the metadata is the accepted control's, and the seal covers files that did not
    # change.
    bundle_shape_ok = (sorted(control_files) == sorted(candidate_files) == sorted((EXE,) + UNCHANGED_BUNDLE_FILES)
                       and all(control_files[n] == candidate_files[n] for n in UNCHANGED_BUNDLE_FILES))

    if read_sources() != inputs or candidate_inputs(inputs) != proposed:
        raise ValueError("worktree inputs drifted during the build")
    if Path(vcn_power.__file__).read_bytes() != transform or Path(__file__).read_bytes() != recipe:
        raise ValueError("transform or recipe drift during the build")
    if any(common.file_sha(p) != d for p, d in tool_hashes.items()):
        raise ValueError("toolchain drift during the build")
    if {n: common.sha(b) for n, b in common.sdk_inputs(sdk).items()} != {n: common.sha(b) for n, b in sdk_blobs.items()}:
        raise ValueError("SDK drift during the build")
    if control_identity["image_uuid_private"] == candidate_identity["image_uuid_private"]:
        raise ValueError("candidate has the control's image UUID")

    report.update({
        "status": "built-private-vcn-power-candidate-not-installed",
        "control": control,
        "candidate": candidate,
        "control_is_accepted_r1b_image": control_identity["binary_sha256"] == ACCEPTED_R1B_BINARY,
        "candidate_import_set_equals_control": candidate_imports == control_imports,
        "candidate_warnings_equal_control": candidate_warnings == control_warnings,
        "candidate_differs_from_control_only_in": "Contents/MacOS/PhxBringup",
        "bundle_shape_ok": bundle_shape_ok,
        "bundle_files_differing": sorted(n for n in control_files if control_files[n] != candidate_files.get(n)),
        "machine_code": machine_code_delta(control_binary, control_binary.read_bytes(), candidate_binary.read_bytes()),
        "limitation": "A built and statically checked bundle. The hypothesis it rests on (that the VCN reads all ones "
                      "because it is power-gated and a PowerUpVcn will wake it) has not been tested on the hardware. "
                      "Installing it replaces the boot-injected kernel and needs its own authorization and rollback.",
    })
    machine = report["machine_code"]
    machine_ok = (machine["all_code_differences_in_one_instruction_immediate"]
                  and machine.get("allow_list_ids_added") == [0x6, 0x7]
                  and machine.get("allow_list_ids_removed") == []
                  and all(i in machine.get("allow_list_ids_control", []) for i in
                          (0x1, 0x2, 0x3, 0x12, 0x13, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x23)))
    save()
    print(json.dumps({
        "status": report["status"],
        "control_binary_sha256": control_identity["binary_sha256"],
        "candidate_binary_sha256": candidate_identity["binary_sha256"],
        "candidate_image_uuid_private": candidate_identity["image_uuid_private"],
        "imports": [len(control_imports), len(candidate_imports)],
        "import_set_equal": candidate_imports == control_imports,
        "warnings_equal": candidate_warnings == control_warnings,
        "bundle_files_differing": report["bundle_files_differing"],
        "bundle_shape_ok": bundle_shape_ok,
        "machine_code_differing_bytes": report["machine_code"]["differing_bytes"],
        "code_difference_is_only_the_allow_list_bits": machine_ok,
        "allow_list_ids_added": report["machine_code"].get("allow_list_ids_added"),
        "allow_list_ids_removed": report["machine_code"].get("allow_list_ids_removed"),
        "installed": False, "loaded": False, "GPU_executed": False,
    }, indent=1))
    if not (report["control_is_accepted_r1b_image"] and report["candidate_import_set_equals_control"]
            and report["candidate_warnings_equal_control"] and bundle_shape_ok and machine_ok
            and report["bundle_files_differing"] == [EXE]):
        raise SystemExit(3)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--sdk", required=True, type=Path, help="the pinned MacKernelSDK checkout")
    parser.add_argument("--out", required=True, type=Path, help="fresh build/<name>-private directory")
    args = parser.parse_args()
    build(args.sdk, args.out)
