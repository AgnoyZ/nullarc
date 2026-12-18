#!/usr/bin/env python3
"""Offline repository and git-diff privacy / PII / RAW hygiene linter.

Stdlib-only. Scans tracked files (or changed/added lines in a git diff) for:
  - Personal macOS/Linux/Windows home directory paths (e.g. /Users/<name>/,
    excluding generic /Users/Shared/)
  - Private keys (PEM / OpenSSH / PGP) and cloud/VCS tokens
  - Hardware serial numbers and platform UUID assignments
  - MAC addresses
  - Proprietary Apple Metal/AIR cache markers and mangled internal IR symbols
  - Raw VBIOS / ACPI / firmware dump markers

Historical legacy entries already present on `origin/main` before this linter
was introduced are tracked in an explicit, minimal allowlist so full-repo scans
exit 0 on clean `main` while blocking ANY new leak in new files, edits, or
`--diff` mode.

Usage:
  python3 -B .github/scripts/privacy_audit.py                # full tracked repo scan
  python3 -B .github/scripts/privacy_audit.py --diff BASE    # scan added lines since BASE
  python3 -B .github/scripts/privacy_audit.py --self-test    # run built-in unit self-test
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable, List, Optional, Sequence, Set, Tuple


@dataclass(frozen=True)
class Rule:
    name: str
    pattern: re.Pattern[str]
    message: str


# Construct sensitive Apple/AIR substrings via concatenation so this script
# itself never carries literal proprietary symbol strings or personal paths.
_PROPRIETARY_AIR_MARKERS = (
    "_ZN5" + "metal",
    "MPSNDArray" + "KernelParameters",
    "MPS" + "KernelInOut",
    "Espresso" + "::",
    "external_scene_" + "constants_encoder",
    "copy_params_" + "packed_and_aligned",
)

RULES: Tuple[Rule, ...] = (
    Rule(
        name="personal-home-path",
        pattern=re.compile(
            r"(?:/Users/(?!Shared(?:/|$)|<[^>]+>|%s|\.\.\.(?:/|$)|\$\{?[A-Za-z_][A-Za-z0-9_]*\}?)[A-Za-z0-9._-]+/"
            r"|/home/(?!runner(?:/|$)|<[^>]+>|\$\{?[A-Za-z_][A-Za-z0-9_]*\}?)[A-Za-z0-9._-]+/"
            r"|C:\\\\Users\\\\(?!Public\\\\|<[^>]+>)[A-Za-z0-9._-]+\\\\)"
        ),
        message="Personal host home directory path (use $HOME, ~, or /Users/Shared/ instead)",
    ),
    Rule(
        name="private-key",
        pattern=re.compile(
            r"-----BEGIN (?:RSA |EC |DSA |OPENSSH |PGP |ENCRYPTED )?PRIVATE KEY-----"
        ),
        message="Private key material must never be committed",
    ),
    Rule(
        name="secret-token",
        pattern=re.compile(
            r"\b(?:AKIA[0-9A-Z]{16}|(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{36}|github_pat_[A-Za-z0-9_]{22,})\b"
        ),
        message="Credential or access token detected",
    ),
    Rule(
        name="hardware-serial",
        pattern=re.compile(
            r"\b(?:IOPlatformSerialNumber|SerialNumber|Serial_Number|SystemSerialNumber|MLB)"
            r"\s*[:=]\s*[\"']?(?!<|REDACTED|EXAMPLE|XXXXXXXX)[A-Z0-9]{10,17}\b"
        ),
        message="Hardware serial number assignment detected",
    ),
    Rule(
        name="platform-uuid",
        pattern=re.compile(
            r"\b(?:IOPlatformUUID|SystemUUID|HardwareUUID)\s*[:=]\s*[\"']?"
            r"[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\b"
        ),
        message="Personal platform/hardware UUID assignment detected",
    ),
    Rule(
        name="mac-address",
        pattern=re.compile(
            r"\b(?!(?:00:00:00:00:00:00|ff:ff:ff:ff:ff:ff|FF:FF:FF:FF:FF:FF))"
            r"(?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}\b"
        ),
        message="Hardware MAC address detected",
    ),
    Rule(
        name="proprietary-air-marker",
        pattern=re.compile(
            "|".join(re.escape(m) for m in _PROPRIETARY_AIR_MARKERS)
            + r"|@" + r"_Z[A-Za-z0-9_]{12,}"
        ),
        message="Proprietary Apple/AIR symbol or internal IR marker detected",
    ),
    Rule(
        name="raw-firmware-dump-marker",
        pattern=re.compile(
            r"(?:BEGIN\s+(?:VBIOS|ACPI|FIRMWARE)\s+(?:RAW\s+)?DUMP"
            r"|\b(?:" + "VBIOS_RAW_" + "DUMP|" + "RAW_ACPI_" + "DUMP|" + "ACPI_DUMP_" + "RAW)\b)",
            re.IGNORECASE,
        ),
        message="Raw VBIOS/ACPI/firmware dump marker detected",
    ),
)

# Files that legitimately contain synthetic test fixtures exercising scrubbers,
# policy checks, or regex assertions against fake PII/proprietary strings.
SYNTHETIC_FIXTURE_ALLOWLIST: Set[Tuple[str, str]] = {
    ("tests/security/test_nmtrust_policy.cpp", "personal-home-path"),
    ("tests/test_audit_peripherals_audio_usb4.py", "personal-home-path"),
    ("tests/test_audit_peripherals_audio_usb4.py", "hardware-serial"),
    ("tests/test_audit_peripherals_audio_usb4.py", "platform-uuid"),
    ("tests/test_audit_peripherals_audio_usb4.py", "mac-address"),
    ("tests/test_audit_sleep_display_topo.py", "personal-home-path"),
    ("tests/test_audit_sleep_display_topo.py", "hardware-serial"),
    ("tests/test_audit_sleep_display_topo.py", "mac-address"),
    ("tests/test_nullarc_bench_dashboard.py", "personal-home-path"),
    ("tests/test_nullarc_bench_dashboard.py", "hardware-serial"),
    ("tests/test_nullarc_bench_dashboard.py", "platform-uuid"),
    ("tests/test_nullarc_bench_dashboard.py", "mac-address"),
    ("tests/test_nullarc_compat_matrix.py", "personal-home-path"),
    ("tests/test_nullarc_compat_matrix.py", "mac-address"),
    ("tests/test_nullarc_ctl.py", "personal-home-path"),
    ("tests/test_nullarc_ctl.py", "hardware-serial"),
    ("tests/test_nullarc_ctl.py", "mac-address"),
    ("tests/test_nullarc_power_profile.py", "personal-home-path"),
    ("tests/test_vcn_vt_takeover_audit.py", "personal-home-path"),
    ("tests/test_stage3_phase2.py", "proprietary-air-marker"),
    ("tests/test_stage3_phase3.py", "proprietary-air-marker"),
    ("tests/test_stage3_phase4a.py", "proprietary-air-marker"),
    ("tests/test_stage3_phase4b.py", "proprietary-air-marker"),
    ("tests/test_stage3_phase5.py", "proprietary-air-marker"),
    ("tests/test_stage3_phase6.py", "proprietary-air-marker"),
    ("tests/test_stage3_phase7.py", "proprietary-air-marker"),
}

# Pre-existing legacy occurrences already on origin/main prior to Item 133.
# Allowlisted ONLY in full-repo scan mode; `--diff` mode does NOT exempt new
# lines added to these files, preventing regressions while avoiding touching
# unrelated files in this PR.
LEGACY_MAIN_ALLOWLIST: Set[Tuple[str, str]] = {
    ("docs/BUILD34-HWCURSOR.md", "personal-home-path"),
    ("docs/BUILD34-UMA-VRAM.md", "personal-home-path"),
    ("docs/ITEM48-SECURITY-AUDIT-AND-NMTRUST.md", "personal-home-path"),
    ("docs/STAGE3-AIR-NIR-PHASE1.md", "personal-home-path"),
    ("docs/STAGE3-AIR-NIR-PHASE5.md", "personal-home-path"),
    ("docs/STAGE3-AIR-NIR-POC.md", "personal-home-path"),
    ("docs/V2-STARTUP.md", "personal-home-path"),
    ("src/amd/phx_dcn314_deepcolor.h", "personal-home-path"),
    ("tests/test_a2_preflight_parse.py", "personal-home-path"),
    ("tests/test_phx_marker_replay.py", "personal-home-path"),
    ("tests/test_phx_surface_accept.py", "personal-home-path"),
    ("tools/ai/README.md", "personal-home-path"),
    ("tools/anim/fpstest.sh", "personal-home-path"),
    ("tools/phxctl/plugdeploy.sh", "personal-home-path"),
    ("tools/stage2_frameflow/trial_plan.sh", "personal-home-path"),
    ("hardware/dumps/firebat_u6c/linux_amdgpu_trace/dmesg_init.txt", "hardware-serial"),
    ("hardware/dumps/firebat_u6c/linux_amdgpu_trace/dmesg_init.txt", "mac-address"),
    ("tools/ue200/ue200watch.sh", "mac-address"),
}

# Binary file extensions skipped without reading.
BINARY_EXTENSIONS: Set[str] = {
    ".png", ".jpg", ".jpeg", ".gif", ".ico", ".icns", ".pdf",
    ".zip", ".tar", ".gz", ".tgz", ".bz2", ".xz", ".7z",
    ".bin", ".fw", ".rom", ".dylib", ".so", ".a", ".o", ".spv",
    ".metallib", ".air", ".kext",
}

# Self-path (relative POSIX) skipped for pattern-definition lines only if needed.
SELF_REL_PATH = ".github/scripts/privacy_audit.py"


@dataclass(frozen=True)
class Finding:
    path: str
    line: int
    rule: str
    message: str
    snippet: str


def _is_binary_bytes(sample: bytes) -> bool:
    return b"\x00" in sample[:8192]


def _is_allowlisted(rel_path: str, rule_name: str, diff_mode: bool) -> bool:
    key = (rel_path, rule_name)
    if key in SYNTHETIC_FIXTURE_ALLOWLIST:
        return True
    if not diff_mode and key in LEGACY_MAIN_ALLOWLIST:
        return True
    return False


def scan_lines(
    rel_path: str,
    lines: Iterable[Tuple[int, str]],
    *,
    diff_mode: bool = False,
) -> List[Finding]:
    findings: List[Finding] = []
    if Path(rel_path).suffix.lower() in BINARY_EXTENSIONS:
        return findings

    for lineno, text in lines:
        if "privacy-audit: allow" in text:
            continue
        for rule in RULES:
            if _is_allowlisted(rel_path, rule.name, diff_mode):
                continue
            match = rule.pattern.search(text)
            if match:
                snippet = text.strip()
                if len(snippet) > 120:
                    snippet = snippet[:117] + "..."
                findings.append(
                    Finding(
                        path=rel_path,
                        line=lineno,
                        rule=rule.name,
                        message=rule.message,
                        snippet=snippet,
                    )
                )
    return findings


def scan_file(repo_root: Path, rel_path: str, *, diff_mode: bool = False) -> List[Finding]:
    full_path = repo_root / rel_path
    if not full_path.is_file() or full_path.is_symlink():
        return []
    if full_path.suffix.lower() in BINARY_EXTENSIONS:
        return []
    try:
        raw = full_path.read_bytes()
    except OSError:
        return []
    if _is_binary_bytes(raw):
        return []
    text = raw.decode("utf-8", errors="replace")
    return scan_lines(
        rel_path,
        enumerate(text.splitlines(), start=1),
        diff_mode=diff_mode,
    )


def git_tracked_files(repo_root: Path) -> List[str]:
    out = subprocess.check_output(
        ["git", "ls-files", "-z"],
        cwd=str(repo_root),
    )
    return [p for p in out.decode("utf-8", errors="replace").split("\x00") if p]


def git_diff_added_lines(repo_root: Path, base_ref: str) -> List[Tuple[str, List[Tuple[int, str]]]]:
    cmd = ["git", "diff", "--unified=0", "--no-color", "--diff-filter=ACMR", base_ref]
    out = subprocess.check_output(cmd, cwd=str(repo_root)).decode("utf-8", errors="replace")

    results: List[Tuple[str, List[Tuple[int, str]]]] = []
    cur_file: Optional[str] = None
    cur_lines: List[Tuple[int, str]] = []
    cur_lineno = 0

    hunk_re = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,\d+)? @@")

    for line in out.splitlines():
        if line.startswith("+++ b/"):
            if cur_file is not None and cur_lines:
                results.append((cur_file, cur_lines))
            cur_file = line[6:]
            cur_lines = []
            cur_lineno = 0
        elif line.startswith("+++ /dev/null"):
            if cur_file is not None and cur_lines:
                results.append((cur_file, cur_lines))
            cur_file = None
            cur_lines = []
        elif line.startswith("@@ ") and cur_file is not None:
            m = hunk_re.match(line)
            if m:
                cur_lineno = int(m.group(1))
        elif line.startswith("+") and not line.startswith("+++") and cur_file is not None:
            cur_lines.append((cur_lineno, line[1:]))
            cur_lineno += 1

    if cur_file is not None and cur_lines:
        results.append((cur_file, cur_lines))
    return results


def run_self_test() -> int:
    # 1. Clean text must produce 0 findings (including /Users/Shared/ and placeholders).
    clean_samples = [
        (1, "export PATH=/Users/Shared/gpu/bin:$HOME/bin"),
        (2, "install under /Users/<name>/scratch or /Users/$USER/tmp"),
        (3, "MAC=00:00:00:00:00:00 broadcast=ff:ff:ff:ff:ff:ff"),
        (4, "IOPlatformSerialNumber=REDACTED"),
    ]
    clean_findings = scan_lines("docs/example.md", clean_samples, diff_mode=True)
    assert not clean_findings, f"Unexpected findings on clean text: {clean_findings}"

    # 2. Each forbidden class must trigger in diff mode (strings concatenated so
    #    this script itself stays clean under strict `--files` / `--diff` scans).
    bad_cases = [
        ("personal-home-path", "path=/Users/" + "exampleuser/work/repo"),
        ("private-key", "-----BEGIN OPENSSH " + "PRIVATE KEY-----"),
        ("secret-token", "token=" + "ghp_" + "A" * 36),
        ("hardware-serial", "IOPlatformSerial" + "Number=C02TEST98765"),
        ("platform-uuid", "IOPlatform" + "UUID=12345678-1234-1234-1234-1234567890ab"),
        ("mac-address", "eth0 12:34:56:" + "78:9a:bc"),
        ("proprietary-air-marker", "symbol " + "_ZN5" + "metal3foo"),
        ("raw-firmware-dump-marker", "BEGIN VBIOS " + "RAW DUMP"),
    ]
    for expected_rule, sample in bad_cases:
        found = scan_lines("src/new_file.c", [(10, sample)], diff_mode=True)
        rules_hit = {f.rule for f in found}
        assert expected_rule in rules_hit, (
            f"Expected rule {expected_rule!r} to trigger on sample, got {rules_hit}"
        )

    # 3. Inline allow comment must suppress a specific intentional line.
    suppressed = scan_lines(
        "docs/example.md",
        [(1, "path=/Users/exampleuser/foo # privacy-audit: allow")],
        diff_mode=True,
    )
    assert not suppressed, f"Expected inline allow to suppress finding, got {suppressed}"

    # 4. Binary file detection skips NUL-containing files cleanly.
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        bin_file = root / "blob.dat"
        bin_file.write_bytes(b"\x00\x01/Users/" + b"exampleuser/secret\x00")
        assert not scan_file(root, "blob.dat", diff_mode=True)

    print("privacy_audit.py self-test: PASS (all positive, negative, allowlist, and binary checks)")
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Offline privacy, PII, and RAW-hygiene linter for NullArc."
    )
    parser.add_argument(
        "--repo-root",
        default=".",
        help="Repository root directory (default: current working directory)",
    )
    parser.add_argument(
        "--diff",
        metavar="BASE_REF",
        help="Scan only added lines in `git diff BASE_REF` (strict: legacy allowlist disabled)",
    )
    parser.add_argument(
        "--files",
        nargs="+",
        help="Scan only the listed repo-relative file paths (strict: legacy allowlist disabled)",
    )
    parser.add_argument(
        "--self-test",
        action="store_true",
        help="Run built-in unit self-tests and exit",
    )
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()

    repo_root = Path(args.repo_root).resolve()
    findings: List[Finding] = []
    scanned_files = 0

    if args.diff:
        diff_entries = git_diff_added_lines(repo_root, args.diff)
        scanned_files = len(diff_entries)
        for rel_path, added_lines in diff_entries:
            findings.extend(scan_lines(rel_path, added_lines, diff_mode=True))
    elif args.files:
        scanned_files = len(args.files)
        for rel_path in args.files:
            findings.extend(scan_file(repo_root, rel_path, diff_mode=True))
    else:
        tracked = git_tracked_files(repo_root)
        scanned_files = len(tracked)
        for rel_path in tracked:
            findings.extend(scan_file(repo_root, rel_path, diff_mode=False))

    if findings:
        print(f"privacy_audit: FAIL ({len(findings)} violation(s) across {scanned_files} file(s)):")
        for f in findings:
            print(f"  {f.path}:{f.line}: [{f.rule}] {f.message}")
            print(f"    {f.snippet}")
        return 1

    mode_desc = f"diff vs {args.diff}" if args.diff else (
        "explicit files" if args.files else "full tracked repo"
    )
    print(f"privacy_audit: OK ({mode_desc}, {scanned_files} file(s) scanned, 0 violations)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
