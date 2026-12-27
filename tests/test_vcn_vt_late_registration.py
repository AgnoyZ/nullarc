#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Independent-process offline verification for Item 320 late encoder registration.

Each child process loads the built libphxvcnvt.dylib, installs the CPU mock VCN transport, and
drives real VTCompressionSessionCreate calls. A small probe VTVideoEncoder registered through
VTRegisterVideoEncoderWithInfo is requested by explicit EncoderID; its factory is invoked by
VideoToolbox inside the real create call and runs the production one-shot NMXVT_Register entry
once on that call chain. No synthetic function name is used.

Only the exact UURemoteServer host process name may register late; it must then select/encode
through VCN for automatic and explicit H.264/HEVC sessions at 1728x1080 and 1920x1080, including
the -12902 LTRC rejection followed by normal automatic fallback, with the first successful
session and later sessions producing identical parameter sets. Generic/wildcard process names and
the generic VTEncoderXPCService system-service name must keep the upstream nvencvt.c guard (no
Apple -> VCN switch); VTEncoderXPCService is shared by arbitrary clients, so process name alone
does not identify a UU client. These children set argv0/getprogname with setprogname() to exercise
the allowlist; this is a name-level simulation, not proof of real XPC service/client identity.
The live NVMTLDriver bundle load is intentionally not exercised here (no live GPU/driver); this
is the offline boundary substitute documented in docs/ITEM320-UU-HOST-ENCODER.md.
"""

from __future__ import annotations

import os
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "build" / "tests" / "test_phx_vcn_vt_enc_session"
LIB = ROOT / "build" / "libphxvcnvt.dylib"
CHILD_TIMEOUT_S = 45

STRIPPED_ENV = (
    "NVMTL_VCNVT",
    "NVMTL_VCN_VT",
    "NMXVT",
    "PHXVCNVT_REAL",
    "PHXVCNT_LATE",
    "PHXVCNVT_NO_ENCODER",
    "PHXVCNVT_NO_VP9",
    "PHXVCNVT_NO_AV1",
    "NVMTL_CONF_SET",
)


def _run_child(args: list[str], timeout: int = CHILD_TIMEOUT_S) -> subprocess.CompletedProcess:
    if not BIN.exists() or not LIB.exists():
        raise unittest.SkipTest("build/tests/test_phx_vcn_vt_enc_session and build/libphxvcnvt.dylib not built")
    env = os.environ.copy()
    for k in STRIPPED_ENV:
        env.pop(k, None)
    try:
        return subprocess.run(
            [str(BIN), str(LIB), *args],
            cwd=str(ROOT),
            env=env,
            text=True,
            capture_output=True,
            timeout=timeout,
        )
    except subprocess.TimeoutExpired as exc:
        out = (exc.stdout or b"") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = (exc.stderr or b"") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        raise AssertionError(
            f"child timed out after {timeout}s: {args!r}\nstdout={out!r}\nstderr={err!r}"
        ) from exc


class VtLateRegistrationProductionTest(unittest.TestCase):
    def _assert_ok(self, args: list[str], expected: str) -> str:
        res = _run_child(args)
        combined = (res.stdout or "") + "\n" + (res.stderr or "")
        self.assertEqual(
            res.returncode,
            0,
            f"child failed rc={res.returncode} args={args!r}\n{combined[-2000:]}",
        )
        self.assertIn(expected, combined, f"missing {expected!r} in child output:\n{combined[-2000:]}")
        return combined

    def test_allowed_uuremote_server_late_registration(self) -> None:
        out = self._assert_ok(["--production-late-allowed", "UURemoteServer"],
                              "production-late-allowed: OK process=UURemoteServer")
        self.assertIn("actual_register_calls=1", out)
        self.assertIn("production_late_process=UURemoteServer", out)
        self.assertIn("production_late_parameter_sets=consistent", out)

    def test_xpc_service_process_name_is_not_uu_authorization(self) -> None:
        # Simulated process name only (setprogname); VTEncoderXPCService is a shared system
        # service, not evidence of a UU client, so it must retain the generic late guard.
        out = self._assert_ok(
            ["--production-late-blocked", "VTEncoderXPCService"],
            "production-late-blocked: OK process=VTEncoderXPCService",
        )
        self.assertIn("actual_register_calls=1", out)
        self.assertIn("create_status=-12908", out)
        self.assertIn("production_late_process=VTEncoderXPCService", out)

    def test_generic_process_guard_preserved(self) -> None:
        out = self._assert_ok(
            ["--production-late-blocked", "ffmpeg"],
            "production-late-blocked: OK process=ffmpeg",
        )
        self.assertIn("actual_register_calls=1", out)
        self.assertIn("create_status=-12908", out)

    def test_wildcard_or_all_names_do_not_bypass_guard(self) -> None:
        for name in ("all", "1", "*"):
            with self.subTest(process=name):
                out = self._assert_ok(
                    ["--production-late-blocked", name],
                    f"production-late-blocked: OK process={name}",
                )
                self.assertIn("create_status=-12908", out)

    def test_concurrent_registration(self) -> None:
        self._assert_ok(["--production-late-concurrent"],
                        "production-late-concurrent: OK threads=8")

    def test_concurrent_reentrant_create_registration(self) -> None:
        self._assert_ok(["--production-late-concurrent-create"],
                        "production-late-concurrent-create: OK threads=4")


if __name__ == "__main__":
    unittest.main()
