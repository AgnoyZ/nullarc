#!/usr/bin/env python3
"""Offline symlink/hardlink attack tests for src/nmplugin/nvmtl_file_safety.h.

SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

The plugin loads into signed processes (WindowServer, WebKit, Metal apps). Its
log and diagnostic files live at predictable paths such as /tmp/nvmtl.log, so a
local user can pre-create a symlink or hardlink and turn an append into a write
to a file the victim can reach.

This test compiles a tiny harness against the *same header the plugin includes*
and runs the attacks in a private temporary directory. Nothing outside that
directory is read or written.
"""

import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
HEADER_DIR = ROOT / "src" / "nmplugin"
HARNESS = r"""
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "nvmtl_file_safety.h"

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    FILE *f = nvmtl_safe_fopen(argv[1], argv[2]);
    if (!f) {
        printf("REFUSED:%d\n", errno);
        return 0;
    }
    const char *msg = "HARNESS\n";
    if (argv[2][0] != 'r') {
        if (fwrite(msg, 1, strlen(msg), f) != strlen(msg)) {
            fclose(f);
            printf("WRITEFAIL\n");
            return 0;
        }
    }
    fclose(f);
    printf("OK\n");
    return 0;
}
"""


class Failure(Exception):
    pass


def check(cond, message):
    if not cond:
        raise Failure(message)


def build_harness(build_dir):
    src = build_dir / "harness.c"
    src.write_text(HARNESS)
    out = build_dir / "harness"
    subprocess.run(
        ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
         "-I", str(HEADER_DIR), str(src), "-o", str(out)],
        check=True,
    )
    return out


def run(harness, path, mode):
    proc = subprocess.run([str(harness), str(path), mode],
                          capture_output=True, text=True, check=True)
    return proc.stdout.strip()


def expect(harness, path, mode, verdict, label):
    got = run(harness, path, mode)
    check(got.startswith(verdict), f"{label}: expected {verdict}, got {got!r}")
    return got


def test_regular_file(harness, work):
    target = work / "regular.log"
    expect(harness, target, "a", "OK", "new regular file is writable")
    check(target.exists(), "regular file was not created")
    check("HARNESS" in target.read_text(), "regular file did not receive the append")
    expect(harness, target, "r", "OK", "regular file is readable")


def test_symlink_new_target(harness, work):
    target = work / "victim-new.txt"
    link = work / "symlink-new.log"
    os.symlink(target, link)
    expect(harness, link, "a", "REFUSED", "append through a symlink is refused")
    check(not target.exists(), "symlink target was created by the refused append")
    expect(harness, link, "w", "REFUSED", "truncate through a symlink is refused")
    expect(harness, link, "r", "REFUSED", "read through a symlink is refused")


def test_symlink_existing_victim(harness, work):
    victim = work / "victim-existing.txt"
    victim.write_text("ORIGINAL\n")
    link = work / "symlink-existing.log"
    os.symlink(victim, link)
    expect(harness, link, "a", "REFUSED", "append through a symlink to a real file is refused")
    check(victim.read_text() == "ORIGINAL\n", "victim file was modified through a symlink")
    check("HARNESS" not in victim.read_text(), "attacker content reached the victim file")


def test_hardlink(harness, work):
    victim = work / "victim-hardlink.txt"
    victim.write_text("ORIGINAL\n")
    hard = work / "hardlink.log"
    os.link(victim, hard)
    st = os.stat(victim)
    check(st.st_nlink == 2, "hardlink fixture did not produce nlink == 2")
    got = expect(harness, hard, "a", "REFUSED", "append to a multi-link file is refused")
    check("EMLINK" in got or got.startswith("REFUSED"), f"unexpected hardlink verdict {got!r}")
    check(victim.read_text() == "ORIGINAL\n", "victim file was modified through a hardlink")


def test_directory(harness, work):
    d = work / "adir"
    d.mkdir()
    expect(harness, d, "a", "REFUSED", "a directory path is refused")
    expect(harness, d, "r", "REFUSED", "reading a directory path is refused")


def test_missing_parent(harness, work):
    expect(harness, work / "no-such-dir" / "x.log", "a", "REFUSED",
           "a missing parent directory fails closed")


def main():
    if shutil.which("cc") is None:
        print("test_file_safety: cc not found", file=sys.stderr)
        return 2
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="nvmtl-fs-"))
    try:
        harness = build_harness(tmp)
        work = tmp / "work"
        work.mkdir()
        cases = [
            ("regular", test_regular_file),
            ("symlink-new", test_symlink_new_target),
            ("symlink-existing", test_symlink_existing_victim),
            ("hardlink", test_hardlink),
            ("directory", test_directory),
            ("missing-parent", test_missing_parent),
        ]
        for name, fn in cases:
            fn(harness, work)
            print(f"PASS {name}")
        print(f"test_file_safety: {len(cases)} cases passed")
        return 0
    except Failure as exc:
        print(f"FAIL {exc}", file=sys.stderr)
        return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())