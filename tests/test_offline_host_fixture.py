#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Item 457 hostfix self-tests: positive / missing / corrupt / unauthorized + simulated violation."""
from __future__ import annotations

import importlib.util
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
TESTS_DIR = pathlib.Path(__file__).resolve().parent
for _p in (str(REPO_ROOT / "tools"), str(TESTS_DIR)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import nullarc_offline_host_fixture as hostfix  # noqa: E402
from nullarc_ctl import common, onboarding_ops  # noqa: E402

GEN_CDHASH = REPO_ROOT / "tools" / "security" / "gen-cdhash-manifest.py"


def _load_gen():
    spec = importlib.util.spec_from_file_location("gen_cdhash_hostfix", GEN_CDHASH)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _call_stub(env: dict, tool: str, args: list[str]):
    return subprocess.run([env[f"NULLARC_{hostfix.ENV_TOOL_NAMES[tool]}_BIN"], *args],
                          env=env, capture_output=True, text=True, timeout=30)


class OfflineHostFixtureTests(unittest.TestCase):
    def setUp(self):
        self._td = tempfile.TemporaryDirectory(prefix="hostfix-selftest-")
        self.tmp = pathlib.Path(self._td.name)
        self.addCleanup(self._td.cleanup)
        self.workdir = self.tmp / "wd"

    def _env(self, fixture_path=None, mode="block"):
        return hostfix.create_stub_environment(self.workdir, fixture_path=fixture_path, mode=mode)

    def test_positive_onboarding_gpu_probe_and_zero_host_calls(self):
        env = self._env()
        with mock.patch.dict(os.environ, env, clear=False):
            hostfix.reset_process_guard_for_test()
            hostfix.install_process_guard()
            try:
                ids = onboarding_ops._detect_gpu_pci_ids(common.CommandRunner(root=""))
            finally:
                hostfix.reset_process_guard_for_test()
        self.assertEqual(ids, ["1002:1900"])
        calls = hostfix.read_events(pathlib.Path(env["NULLARC_OFFLINE_HOST_CALL_LOG"]))
        self.assertTrue(any(e["tool"] == "ioreg" and e["decision"] == "stub_served" and e["rc"] == 0
                            for e in calls), calls)
        self.assertTrue(all(e.get("source") == "counting_stub" for e in calls))
        self.assertFalse(any(e["tool"] == "system_profiler" for e in calls), calls)
        guard = hostfix.read_events(pathlib.Path(env["NULLARC_OFFLINE_HOST_GUARD_LOG"]))
        self.assertEqual(guard, [], "positive path must not attempt real host commands")

    def test_positive_gen_cdhash_host_state_fixed_and_zero_host_calls(self):
        env = self._env()
        mod = _load_gen()
        with mock.patch.dict(os.environ, env, clear=False):
            hostfix.reset_process_guard_for_test()
            hostfix.install_process_guard()
            try:
                host = mod.host_state()
            finally:
                hostfix.reset_process_guard_for_test()
        self.assertEqual(host["os_version"], "26.7.2")
        self.assertEqual(host["os_build"], "25G332")
        self.assertEqual(host["arch"], "x86_64")
        self.assertEqual(host["amfi"]["boot_args"], "alcid=11 phx780m=1 phx_uma_vram=2 -btleadv")
        self.assertIn("enabled", host["amfi"]["sip_status"])
        self.assertEqual(host["kexts"], [])
        calls = hostfix.read_events(pathlib.Path(env["NULLARC_OFFLINE_HOST_CALL_LOG"]))
        tools = {e["tool"] for e in calls}
        self.assertTrue({"sw_vers", "uname", "nvram", "csrutil", "kextstat"} <= tools, tools)
        self.assertTrue(all(e["decision"] == "stub_served" for e in calls), calls)
        guard = hostfix.read_events(pathlib.Path(env["NULLARC_OFFLINE_HOST_GUARD_LOG"]))
        self.assertEqual(guard, [])

    def test_missing_fixture_refused_no_fallback(self):
        env = self._env(fixture_path=self.tmp / "does-not-exist.json")
        with mock.patch.dict(os.environ, env, clear=False):
            hostfix.reset_process_guard_for_test()
            hostfix.install_process_guard()
            try:
                ids = onboarding_ops._detect_gpu_pci_ids(common.CommandRunner(root=""))
            finally:
                hostfix.reset_process_guard_for_test()
        self.assertEqual(ids, [])
        calls = hostfix.read_events(pathlib.Path(env["NULLARC_OFFLINE_HOST_CALL_LOG"]))
        self.assertTrue(calls and all(e["decision"] == "refused" and
                                      e.get("refused_reason") == "missing_host_fixture" and
                                      e.get("rc") == 90 for e in calls), calls)
        guard = hostfix.read_events(pathlib.Path(env["NULLARC_OFFLINE_HOST_GUARD_LOG"]))
        self.assertEqual(guard, [])

    def test_corrupt_fixture_refused_no_fallback(self):
        bad = self.tmp / "bad.json"
        bad.write_text('{"schema": "wrong/1"}\n', encoding="utf-8")
        env = self._env(fixture_path=bad)
        with mock.patch.dict(os.environ, env, clear=False):
            hostfix.reset_process_guard_for_test()
            hostfix.install_process_guard()
            try:
                ids = onboarding_ops._detect_gpu_pci_ids(common.CommandRunner(root=""))
            finally:
                hostfix.reset_process_guard_for_test()
        self.assertEqual(ids, [])
        calls = hostfix.read_events(pathlib.Path(env["NULLARC_OFFLINE_HOST_CALL_LOG"]))
        self.assertTrue(calls and all(e["decision"] == "refused" and
                                      e.get("refused_reason") == "corrupt_host_fixture" and
                                      e.get("rc") == 91 for e in calls), calls)

    def test_unauthorized_command_refused_no_fallback(self):
        env = self._env()
        r = _call_stub(env, "ioreg", ["-r", "-c", "PhxBringup", "-d", "1"])
        self.assertEqual(r.returncode, 92, r.stderr)
        calls = hostfix.read_events(pathlib.Path(env["NULLARC_OFFLINE_HOST_CALL_LOG"]))
        self.assertEqual(calls[-1]["decision"], "refused")
        self.assertEqual(calls[-1]["refused_reason"], "unauthorized_host_command")
        self.assertEqual(calls[-1]["rc"], 92)

    def test_gen_cdhash_missing_fixture_refused_no_fallback(self):
        env = self._env(fixture_path=self.tmp / "missing-gen.json")
        mod = _load_gen()
        with mock.patch.dict(os.environ, env, clear=False):
            hostfix.reset_process_guard_for_test()
            hostfix.install_process_guard()
            try:
                host = mod.host_state()
            finally:
                hostfix.reset_process_guard_for_test()
        self.assertEqual(host["os_version"], "")
        self.assertEqual(host["os_build"], "")
        self.assertEqual(host["arch"], "")
        self.assertEqual(host["kexts"], [])
        calls = hostfix.read_events(pathlib.Path(env["NULLARC_OFFLINE_HOST_CALL_LOG"]))
        self.assertTrue(calls and all(e["decision"] == "refused" and
                                      e.get("refused_reason") == "missing_host_fixture" and
                                      e.get("rc") == 90 for e in calls), calls)
        guard = hostfix.read_events(pathlib.Path(env["NULLARC_OFFLINE_HOST_GUARD_LOG"]))
        self.assertEqual(guard, [])

    def test_counting_stub_detects_simulated_violation(self):
        env = self._env()
        with mock.patch.dict(os.environ, env, clear=False):
            hostfix.reset_process_guard_for_test()
            hostfix.install_process_guard()
            try:
                with self.assertRaises(hostfix.HostViolationError):
                    subprocess.run(["/usr/sbin/ioreg", "-l", "-w0", "-r", "-c", "IOPCIDevice"],
                                   capture_output=True, text=True, timeout=10)
            finally:
                hostfix.reset_process_guard_for_test()
        guard = hostfix.read_events(pathlib.Path(env["NULLARC_OFFLINE_HOST_GUARD_LOG"]))
        self.assertTrue(any(e["decision"] == "blocked_violation" and
                            e["tool"] == "ioreg" and "/usr/sbin/ioreg" in e["argv"][0]
                            for e in guard), guard)


if __name__ == "__main__":
    unittest.main()
