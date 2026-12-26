#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Regression tests for safe publication of shared offline test binaries.

Covers the Item 311 failure mode where concurrent Python suites / make rules
rebuilt build/tests/test_air_nir_loader in place (Apple ld unlinks the output
path while linking), letting a reader that just passed ensure_loader_bin() hit
FileNotFoundError before exec.

Strictly CPU-only: fake compilers and tiny real C compiles in a private build
temp directory; no GPU, Metal, IOKit, live probes or host state changes.
"""
from __future__ import annotations

import json
import os
from pathlib import Path
import re
import socket
import stat
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import nullarc_test_build as build_helper  # noqa: E402

MAKEFILE = ROOT / "Makefile"

FAKE_CC = r'''#!/usr/bin/env python3
import os
from pathlib import Path
import socket
import sys

args = sys.argv[1:]
out_idx = max(i for i, tok in enumerate(args) if tok == "-o")
out = Path(args[out_idx + 1])
log = os.environ.get("FAKE_CC_LOG")
if log:
    fd = os.open(log, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
    try:
        os.write(fd, (" ".join(args) + "\n").encode("utf-8"))
    finally:
        os.close(fd)
if os.environ.get("FAKE_CC_UNLINK_OUT") == "1":
    try:
        out.unlink()
    except FileNotFoundError:
        pass
gate = os.environ.get("FAKE_CC_GATE")
if gate:
    s = socket.create_connection(("127.0.0.1", int(gate)))
    s.sendall(b"ready\n")
    s.recv(1)
    s.close()
fail_exit = os.environ.get("FAKE_CC_FAIL_EXIT")
if fail_exit:
    out.write_bytes(os.environ.get("FAKE_CC_PARTIAL", "PARTIAL").encode("utf-8"))
    out.chmod(0o755)
    dsym = Path(str(out) + ".dSYM")
    dsym.mkdir(parents=True, exist_ok=True)
    (dsym / "partial").write_text("partial", encoding="utf-8")
    sys.exit(int(fail_exit))
payload = os.environ.get("FAKE_CC_PAYLOAD", "#!/bin/sh\necho NEW\n").encode("utf-8")
out.write_bytes(payload)
os.chmod(out, 0o755)
'''

DRIVER = r'''#!/usr/bin/env python3
import json
import os
import socket
import sys

sys.path.insert(0, sys.argv[1])
import nullarc_test_build as helper

cfg = json.loads(sys.argv[2])
barrier = os.environ.get("BARRIER_PORT")
if barrier:
    s = socket.create_connection(("127.0.0.1", int(barrier)))
    s.sendall(b"ready\n")
    s.recv(1)
    s.close()
helper.ensure_binary(
    cfg["bin"],
    cfg["sources"],
    cfg["cmd"],
    cwd=cfg["cwd"],
    env=os.environ,
    timeout=60,
)
'''


def _write_exec(path: Path, text: str) -> Path:
    path.write_text(text, encoding="utf-8")
    path.chmod(0o755)
    return path


class OfflineTestBuildSafetyTests(unittest.TestCase):
    def setUp(self) -> None:
        base = ROOT / "build"
        base.mkdir(parents=True, exist_ok=True)
        self.tmp = self.enterContext(
            tempfile.TemporaryDirectory(prefix="offline-test-build-", dir=str(base))
        )
        self.tmp_path = Path(self.tmp)
        self.fake_cc = _write_exec(self.tmp_path / "fake_cc.py", FAKE_CC)
        self.driver = _write_exec(self.tmp_path / "driver.py", DRIVER)

    def _fake_command(self, bin_path: Path, *flags: str):
        return [sys.executable, str(self.fake_cc), *flags, "-o", str(bin_path)]

    def _rule_block(self, target: str) -> str:
        text = MAKEFILE.read_text(encoding="utf-8")
        needle = "\n" + target + ":"
        idx = text.find(needle)
        self.assertNotEqual(idx, -1, f"missing Makefile target {target}")
        start = idx + 1
        m = re.search(r"\n\t", text[start:])
        self.assertIsNotNone(m, f"missing recipe for {target}")
        recipe_idx = start + m.start()
        end = text.find("\n\n", recipe_idx)
        return text[start:end if end != -1 else len(text)]

    def _makefile_prereqs(self, target: str):
        block = self._rule_block(target)
        prereq_text = block[: block.index("\n\t")]
        return set(
            re.findall(r"(?:tests|src|tools)/[A-Za-z0-9_./+-]+|(?<![\w/])Makefile(?![\w/])", prereq_text)
        )

    def _cc_mm_closure(self, sources):
        r = subprocess.run(
            ["cc", "-std=c11", "-Isrc/nmplugin", "-MM", *[str(s) for s in sources]],
            cwd=str(ROOT),
            capture_output=True,
            text=True,
            check=True,
        )
        return set(re.findall(r"(?:tests|src)/[A-Za-z0-9_./+-]+\.(?:c|h)", r.stdout))

    def test_dependency_lists_cover_full_compile_closure_and_makefile(self):
        cases = [
            (
                "$(TEST_BIN_DIR)/test_air_nir_loader",
                build_helper.air_nir_loader_deps(ROOT),
                build_helper.AIR_NIR_LOADER_SOURCES,
                build_helper.AIR_NIR_LOADER_DEPS,
            ),
            (
                "$(TEST_BIN_DIR)/test_native_compute_backend",
                build_helper.native_compute_backend_deps(ROOT),
                build_helper.NATIVE_COMPUTE_BACKEND_SOURCES,
                build_helper.NATIVE_COMPUTE_BACKEND_DEPS,
            ),
        ]
        for target, deps, sources, rel_deps in cases:
            with self.subTest(target=target):
                closure = self._cc_mm_closure(sources)
                dep_set = {str(p.relative_to(ROOT)) for p in deps}
                self.assertIn("Makefile", dep_set)
                self.assertLessEqual(closure, dep_set, f"missing deps: {sorted(closure - dep_set)}")
                self.assertEqual(dep_set - closure, {"Makefile"})
                prereqs = self._makefile_prereqs(target)
                self.assertLessEqual(
                    closure | {"Makefile"},
                    prereqs,
                    f"Makefile rule missing deps: {sorted((closure | {'Makefile'}) - prereqs)}",
                )
                self.assertEqual(set(rel_deps), dep_set)

    def test_flags_and_atomic_publication_contracts(self):
        for cmd, bin_rel in (
            (build_helper.air_nir_loader_command(ROOT), build_helper.AIR_NIR_LOADER_BIN),
            (build_helper.native_compute_backend_command(ROOT), build_helper.NATIVE_COMPUTE_BACKEND_BIN),
        ):
            for flag in build_helper.COMPILE_FLAGS:
                self.assertIn(flag, cmd)
            self.assertEqual(cmd[0], "cc")
            self.assertEqual(cmd[-2:], ["-o", str(ROOT / bin_rel)])
        for target in (
            "$(TEST_BIN_DIR)/test_air_nir_loader",
            "$(TEST_BIN_DIR)/test_native_compute_backend",
            "$(TEST_BIN_DIR)/test_wave18c_integration_cross_track",
        ):
            with self.subTest(target=target):
                block = self._rule_block(target)
                recipe = block[block.index("\n\t"):]
                for flag in (
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-O1",
                    "-g",
                    "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all",
                    "-Isrc/nmplugin",
                ):
                    self.assertIn(flag, recipe)
                self.assertNotIn("-o $@", recipe, "recipe must not link directly into shared output path")
                self.assertIn('tmp="$@.tmp.$$$$"', recipe)
                self.assertIn('-o "$$tmp" && \\\n\tmv -f "$$tmp" "$@"', recipe)
                self.assertIn("trap 'rm -rf \"$$tmp\" \"$$tmp.dSYM\"' EXIT HUP INT TERM", recipe)

    def test_make_compiler_failure_does_not_publish_partial_output(self):
        for target_name in (
            "test_air_nir_loader",
            "test_native_compute_backend",
            "test_wave18c_integration_cross_track",
        ):
            for existing in (False, True):
                with self.subTest(target=target_name, existing=existing):
                    bin_dir = self.tmp_path / "make" / target_name / ("existing" if existing else "absent")
                    bin_dir.mkdir(parents=True, exist_ok=True)
                    bin_path = bin_dir / target_name
                    if existing:
                        _write_exec(bin_path, "#!/bin/sh\necho GOOD\n")
                        os.utime(bin_path, (1000, 1000))
                        before_stat = bin_path.stat()
                        before_bytes = bin_path.read_bytes()
                    else:
                        self.assertFalse(bin_path.exists())
                    rel_dir = bin_dir.relative_to(ROOT).as_posix()
                    target = f"{rel_dir}/{target_name}"
                    log = self.tmp_path / f"make-{target_name}-{existing}.log"
                    env = dict(
                        os.environ,
                        FAKE_CC_LOG=str(log),
                        FAKE_CC_FAIL_EXIT="1",
                        FAKE_CC_PARTIAL="#!/bin/sh\necho PARTIAL\n",
                    )
                    r = subprocess.run(
                        ["make", "-j1", f"TEST_BIN_DIR={rel_dir}", f"CC={self.fake_cc}", target],
                        cwd=str(ROOT),
                        env=env,
                        capture_output=True,
                        text=True,
                        timeout=120,
                    )
                    self.assertTrue(log.is_file(), f"fake compiler was not invoked:\n{r.stdout}\n{r.stderr}")
                    self.assertEqual(len(log.read_text(encoding="utf-8").splitlines()), 1)
                    self.assertNotEqual(
                        r.returncode, 0,
                        f"make must propagate compiler failure:\n{r.stdout}\n{r.stderr}",
                    )
                    if existing:
                        self.assertTrue(bin_path.is_file(), "previously good target must be preserved")
                        after = bin_path.stat()
                        self.assertEqual(after.st_ino, before_stat.st_ino,
                                         "previously good target inode must be preserved")
                        self.assertEqual(bin_path.read_bytes(), before_bytes)
                        run = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
                        self.assertEqual(run.stdout, "GOOD\n")
                    else:
                        self.assertFalse(bin_path.exists(), "absent target must stay absent")
                    entries = {p.name for p in bin_dir.iterdir()}
                    allowed = {target_name} if existing else set()
                    self.assertLessEqual(entries, allowed, f"temp/dSYM leftovers: {sorted(entries)}")
                    self.assertFalse(any(".tmp." in n or n.endswith(".dSYM") for n in entries))

    def test_python_builder_failure_preserves_target_and_cleans_temp(self):
        src = self.tmp_path / "prog.c"
        src.write_text("x\n", encoding="utf-8")
        os.utime(src, (2000, 2000))
        for existing in (False, True):
            with self.subTest(existing=existing):
                bin_dir = self.tmp_path / "py" / ("existing" if existing else "absent")
                bin_dir.mkdir(parents=True, exist_ok=True)
                bin_path = bin_dir / "prog"
                if existing:
                    _write_exec(bin_path, "#!/bin/sh\necho GOOD\n")
                    os.utime(bin_path, (1000, 1000))
                    before_stat = bin_path.stat()
                    before_bytes = bin_path.read_bytes()
                else:
                    self.assertFalse(bin_path.exists())
                env = dict(
                    os.environ,
                    FAKE_CC_FAIL_EXIT="1",
                    FAKE_CC_PARTIAL="#!/bin/sh\necho PARTIAL\n",
                )
                with self.assertRaises(subprocess.CalledProcessError) as ctx:
                    build_helper.ensure_binary(
                        bin_path,
                        [src],
                        self._fake_command(bin_path),
                        cwd=ROOT,
                        env=env,
                        timeout=60,
                    )
                self.assertEqual(ctx.exception.returncode, 1)
                if existing:
                    self.assertTrue(bin_path.is_file(), "previously good target must be preserved")
                    after = bin_path.stat()
                    self.assertEqual(after.st_ino, before_stat.st_ino,
                                     "previously good target inode must be preserved")
                    self.assertEqual(bin_path.read_bytes(), before_bytes)
                    run = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
                    self.assertEqual(run.stdout, "GOOD\n")
                else:
                    self.assertFalse(bin_path.exists(), "absent target must stay absent")
                entries = {p.name for p in bin_dir.iterdir()}
                allowed = {"prog", ".locks"} if existing else {".locks"}
                self.assertLessEqual(entries, allowed, f"temp/dSYM leftovers: {sorted(entries)}")
                self.assertFalse(any(".tmp." in n or n.endswith(".dSYM") for n in entries))

    def test_rebuilds_on_transitive_dependency_change_and_reuses_fresh_binary(self):
        src = self.tmp_path / "prog.c"
        hdr = self.tmp_path / "dep.h"
        mk = self.tmp_path / "Makefile"
        for p in (src, hdr, mk):
            p.write_text("x\n", encoding="utf-8")
        bin_path = self.tmp_path / "bin" / "prog"
        log = self.tmp_path / "cc.log"
        env = dict(os.environ, FAKE_CC_LOG=str(log), FAKE_CC_PAYLOAD="#!/bin/sh\necho V1\n")
        sources = [src, hdr, mk]
        cmd = self._fake_command(bin_path)
        for p in sources:
            os.utime(p, (1000, 1000))

        build_helper.ensure_binary(bin_path, sources, cmd, env=env)
        self.assertEqual(len(log.read_text().splitlines()), 1)
        r = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
        self.assertEqual(r.stdout, "V1\n")
        build_helper.ensure_binary(bin_path, sources, cmd, env=env)
        self.assertEqual(len(log.read_text().splitlines()), 1, "fresh binary must be reused")

        os.utime(bin_path, (1500, 1500))
        os.utime(hdr, (2000, 2000))
        env["FAKE_CC_PAYLOAD"] = "#!/bin/sh\necho V2\n"
        build_helper.ensure_binary(bin_path, sources, cmd, env=env)
        self.assertEqual(len(log.read_text().splitlines()), 2, "newer header must trigger rebuild")
        r = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
        self.assertEqual(r.stdout, "V2\n")

        for p in sources:
            os.utime(p, (1000, 1000))
        os.utime(bin_path, (1500, 1500))
        build_helper.ensure_binary(bin_path, sources, cmd, env=env)
        self.assertEqual(len(log.read_text().splitlines()), 2, "newer binary must stay fresh")

    def test_real_compiler_publishes_runnable_executable(self):
        src = self.tmp_path / "hello.c"
        src.write_text('#include <stdio.h>\nint main(void){puts("helper-ok");return 0;}\n',
                       encoding="utf-8")
        bin_path = self.tmp_path / "real" / "hello"
        cmd = [
            "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
            str(src), "-o", str(bin_path),
        ]
        out = build_helper.ensure_binary(bin_path, [src], cmd, cwd=ROOT, timeout=120)
        self.assertEqual(out, bin_path)
        self.assertTrue(bin_path.is_file())
        self.assertTrue(bin_path.stat().st_mode & stat.S_IXUSR)
        r = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
        self.assertEqual(r.stdout, "helper-ok\n")

    def test_reader_never_sees_missing_binary_during_rebuild(self):
        src = self.tmp_path / "prog.c"
        src.write_text("x\n", encoding="utf-8")
        bin_path = self.tmp_path / "out" / "prog"
        bin_path.parent.mkdir(parents=True)
        _write_exec(bin_path, "#!/bin/sh\necho OLD\n")
        os.utime(bin_path, (1000, 1000))
        os.utime(src, (1500, 1500))
        log = self.tmp_path / "cc.log"
        server = self._start_tcp_server(1)
        env = dict(
            os.environ,
            FAKE_CC_LOG=str(log),
            FAKE_CC_UNLINK_OUT="1",
            FAKE_CC_GATE=str(server.getsockname()[1]),
            FAKE_CC_PAYLOAD="#!/bin/sh\necho NEW\n",
        )
        cfg = {
            "bin": str(bin_path),
            "sources": [str(src)],
            "cmd": self._fake_command(bin_path),
            "cwd": str(ROOT),
        }
        proc = subprocess.Popen(
            [sys.executable, str(self.driver), str(ROOT / "tools"), json.dumps(cfg)],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        self.addCleanup(lambda: proc.kill() if proc.poll() is None else None)
        conn, _ = server.accept()
        try:
            # The fake compiler has already unlinked its -o argument (like Apple ld)
            # and is blocked mid-build. The published binary must still be intact.
            self.assertTrue(bin_path.is_file())
            r = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
            self.assertEqual(r.stdout, "OLD\n")
            logged = log.read_text(encoding="utf-8")
            self.assertNotIn(str(bin_path), logged,
                             "compiler must target a private temp path, not the published path")
        finally:
            conn.sendall(b"x")
            conn.close()
            server.close()
        out, err = proc.communicate(timeout=60)
        self.assertEqual(proc.returncode, 0, out + err)
        r = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
        self.assertEqual(r.stdout, "NEW\n")
        self.assertEqual(list(bin_path.parent.glob(".*.tmp.*")), [])

    def _start_tcp_server(self, count: int):
        server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        server.bind(("127.0.0.1", 0))
        server.listen(count)
        server.settimeout(30)
        self.addCleanup(server.close)
        return server

    def test_concurrent_builders_same_target_compile_once(self):
        src = self.tmp_path / "prog.c"
        src.write_text("x\n", encoding="utf-8")
        bin_path = self.tmp_path / "same" / "prog"
        log = self.tmp_path / "same.log"
        server = self._start_tcp_server(3)
        cfg = {
            "bin": str(bin_path),
            "sources": [str(src)],
            "cmd": self._fake_command(bin_path),
            "cwd": str(ROOT),
        }
        env = dict(
            os.environ,
            FAKE_CC_LOG=str(log),
            BARRIER_PORT=str(server.getsockname()[1]),
            FAKE_CC_PAYLOAD="#!/bin/sh\necho SAME\n",
        )
        procs = [
            subprocess.Popen(
                [sys.executable, str(self.driver), str(ROOT / "tools"), json.dumps(cfg)],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            for _ in range(3)
        ]
        conns = [server.accept()[0] for _ in procs]
        for conn in conns:
            conn.sendall(b"x")
            conn.close()
        server.close()
        for proc in procs:
            out, err = proc.communicate(timeout=60)
            self.assertEqual(proc.returncode, 0, out + err)
        self.assertEqual(len(log.read_text(encoding="utf-8").splitlines()), 1,
                         "per-target lock + fresh recheck must build exactly once")
        r = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
        self.assertEqual(r.stdout, "SAME\n")

    def test_distinct_targets_build_in_parallel(self):
        src = self.tmp_path / "prog.c"
        src.write_text("x\n", encoding="utf-8")
        server = self._start_tcp_server(2)
        server.settimeout(20)
        log = self.tmp_path / "parallel.log"
        env = dict(
            os.environ,
            FAKE_CC_LOG=str(log),
            FAKE_CC_GATE=str(server.getsockname()[1]),
            FAKE_CC_PAYLOAD="#!/bin/sh\necho PAR\n",
        )
        bins = [self.tmp_path / "a" / "prog", self.tmp_path / "b" / "prog"]
        procs = []
        for bin_path in bins:
            cfg = {
                "bin": str(bin_path),
                "sources": [str(src)],
                "cmd": self._fake_command(bin_path),
                "cwd": str(ROOT),
            }
            procs.append(
                subprocess.Popen(
                    [sys.executable, str(self.driver), str(ROOT / "tools"), json.dumps(cfg)],
                    env=env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                )
            )
        try:
            conns = [server.accept()[0] for _ in range(2)]
        except Exception:
            for proc in procs:
                if proc.poll() is None:
                    proc.kill()
            raise
        for conn in conns:
            conn.sendall(b"x")
            conn.close()
        server.close()
        for proc in procs:
            out, err = proc.communicate(timeout=60)
            self.assertEqual(proc.returncode, 0, out + err)
        for bin_path in bins:
            r = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
            self.assertEqual(r.stdout, "PAR\n")


if __name__ == "__main__":
    unittest.main(verbosity=2)
