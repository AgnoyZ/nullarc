#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 291 offline tests: SceneKit 1x snapshot PNG export contract + deterministic pixel diff.

Strictly offline: no Metal device, no GPU, no live probe, no sudo, no host state. The probe is only
compiled and executed in its offline modes (gpu_calls=0); --live is exercised only without the
explicit acknowledgement (must refuse with exit 3 and create no snapshot file).
"""
from __future__ import annotations

import importlib.util
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

ROOT = Path(__file__).resolve().parent.parent
PIXEL_DIFF = ROOT / "tools" / "pixel_diff.py"
PROBE_SRC = ROOT / "tools" / "metal_realapp_scenekit_probe.m"
PROBE_DIR = ROOT / "build" / "tests" / "item291_scenekit_pixel_diff"
XCRUN = shutil.which("xcrun")
CLANG = shutil.which("clang") or "clang"


def _load_pixel_diff():
    spec = importlib.util.spec_from_file_location("item291_pixel_diff", str(PIXEL_DIFF))
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


pd = _load_pixel_diff()


def _chunk(ctype: bytes, data: bytes, *, corrupt_crc: bool = False) -> bytes:
    crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
    if corrupt_crc:
        crc ^= 0x00000001
    return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", crc)


def _filter_row(row: bytes, prev: bytes, ftype: int, bpp: int) -> bytes:
    out = bytearray(len(row))
    for i, val in enumerate(row):
        left = row[i - bpp] if i >= bpp else 0
        up = prev[i]
        up_left = prev[i - bpp] if i >= bpp else 0
        if ftype == 0:
            pred = 0
        elif ftype == 1:
            pred = left
        elif ftype == 2:
            pred = up
        elif ftype == 3:
            pred = (left + up) >> 1
        elif ftype == 4:
            p = left + up - up_left
            pa, pb, pc = abs(p - left), abs(p - up), abs(p - up_left)
            pred = left if (pa <= pb and pa <= pc) else (up if pb <= pc else up_left)
        else:
            raise ValueError("bad test filter")
        out[i] = (val - pred) & 0xFF
    return bytes(out)


def build_png(width: int, height: int, channels: int, pixels: bytes, *,
              bit_depth: int = 8, color_type: int | None = None, interlace: int = 0,
              filters: list[int] | None = None, raw_override: bytes | None = None,
              idat_override: bytes | None = None, corrupt_idat_crc: bool = False,
              include_iend: bool = True, trailing: bytes = b"") -> bytes:
    """Build a PNG for tests (supports arbitrary filters and malformed variants)."""
    if color_type is None:
        color_type = 2 if channels == 3 else 6
    stride = width * channels
    if raw_override is None:
        fts = filters if filters is not None else [0] * height
        if len(fts) != height:
            raise ValueError("filters length must equal height")
        raw = bytearray()
        prev = bytes(stride)
        for y in range(height):
            row = pixels[y * stride:(y + 1) * stride]
            raw.append(fts[y])
            raw.extend(_filter_row(row, prev, fts[y], channels))
            prev = row
        raw_bytes = bytes(raw)
    else:
        raw_bytes = raw_override
    ihdr = struct.pack(">IIBBBBB", width, height, bit_depth, color_type, 0, 0, interlace)
    idat_data = idat_override if idat_override is not None else zlib.compress(raw_bytes)
    out = bytearray(pd.PNG_SIGNATURE)
    out.extend(_chunk(b"IHDR", ihdr))
    out.extend(_chunk(b"IDAT", idat_data, corrupt_crc=corrupt_idat_crc))
    if include_iend:
        out.extend(_chunk(b"IEND", b""))
    out.extend(trailing)
    return bytes(out)


def gradient(width: int, height: int, channels: int) -> bytes:
    buf = bytearray()
    for y in range(height):
        for x in range(width):
            for c in range(channels):
                buf.append((x * 17 + y * 31 + c * 53 + 7) & 0xFF)
    return bytes(buf)


def mutate_pixel(pixels: bytes, width: int, channels: int, x: int, y: int,
                 deltas: list[int]) -> bytes:
    buf = bytearray(pixels)
    off = (y * width + x) * channels
    for c, delta in enumerate(deltas):
        buf[off + c] = (buf[off + c] + delta) & 0xFF
    return bytes(buf)


class PixelDiffUnitTests(unittest.TestCase):
    def test_exact_match(self) -> None:
        pixels = gradient(5, 4, 4)
        ref = pd.parse_png(build_png(5, 4, 4, pixels))
        cand = pd.parse_png(build_png(5, 4, 4, pixels))
        self.assertEqual(ref.format, "RGBA8")
        res = pd.compare_images(ref, cand, 0)
        self.assertTrue(res.passed)
        self.assertEqual((res.pixels, res.exact, res.within_tol, res.over_tol), (20, 20, 20, 0))
        self.assertEqual(res.max_delta, 0)
        self.assertEqual(res.channel_max, (0, 0, 0, 0))
        self.assertIsNone(res.first_mismatch)
        self.assertIn("status=PASS", pd.format_result(res))
        with tempfile.TemporaryDirectory() as td:
            rp = Path(td) / "ref.png"
            cp = Path(td) / "cand.png"
            rp.write_bytes(build_png(5, 4, 4, pixels))
            cp.write_bytes(build_png(5, 4, 4, pixels))
            proc = subprocess.run(
                [sys.executable, "-B", str(PIXEL_DIFF), "--reference", str(rp),
                 "--candidate", str(cp), "--tolerance", "0"],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("status=PASS", proc.stdout)
            self.assertIn("exact=20 within_tol=20 over_tol=0 tolerance=0 max_delta=0", proc.stdout)

    def test_within_tolerance(self) -> None:
        base = gradient(5, 4, 4)
        cand_pixels = mutate_pixel(base, 5, 4, 2, 1, [3, 1, 2, 0])
        ref = pd.parse_png(build_png(5, 4, 4, base))
        cand = pd.parse_png(build_png(5, 4, 4, cand_pixels))
        res = pd.compare_images(ref, cand, 3)
        self.assertTrue(res.passed)
        self.assertEqual((res.pixels, res.exact, res.within_tol, res.over_tol), (20, 19, 20, 0))
        self.assertEqual(res.max_delta, 3)
        self.assertEqual(res.channel_max, (3, 1, 2, 0))
        self.assertIsNone(res.first_mismatch)
        # The same delta is over tolerance at 2 LSB.
        strict = pd.compare_images(ref, cand, 2)
        self.assertFalse(strict.passed)
        self.assertEqual((strict.exact, strict.within_tol, strict.over_tol), (19, 19, 1))

    def test_over_tolerance_and_first_mismatch(self) -> None:
        base = gradient(5, 4, 4)
        cand_pixels = mutate_pixel(base, 5, 4, 1, 1, [0, 4, 0, 0])
        cand_pixels = mutate_pixel(cand_pixels, 5, 4, 3, 2, [0, 0, 0, 9])
        ref = pd.parse_png(build_png(5, 4, 4, base))
        cand = pd.parse_png(build_png(5, 4, 4, cand_pixels))
        res = pd.compare_images(ref, cand, 3)
        self.assertFalse(res.passed)
        self.assertEqual((res.pixels, res.exact, res.within_tol, res.over_tol), (20, 18, 18, 2))
        self.assertEqual(res.max_delta, 9)
        self.assertEqual(res.channel_max, (0, 4, 0, 9))
        self.assertIsNotNone(res.first_mismatch)
        m = res.first_mismatch
        assert m is not None
        self.assertEqual((m.x, m.y, m.max_delta), (1, 1, 4))
        self.assertEqual(m.reference, tuple(base[(1 * 5 + 1) * 4:(1 * 5 + 1) * 4 + 4]))
        self.assertEqual(m.candidate, tuple(cand_pixels[(1 * 5 + 1) * 4:(1 * 5 + 1) * 4 + 4]))
        with tempfile.TemporaryDirectory() as td:
            rp = Path(td) / "ref.png"
            cp = Path(td) / "cand.png"
            rp.write_bytes(build_png(5, 4, 4, base))
            cp.write_bytes(build_png(5, 4, 4, cand_pixels))
            proc = subprocess.run(
                [sys.executable, "-B", str(PIXEL_DIFF), "--reference", str(rp),
                 "--candidate", str(cp), "--tolerance", "3"],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
            self.assertIn("status=FAIL reason=over_tolerance", proc.stdout)
            self.assertIn("first_mismatch=x=1 y=1", proc.stdout)
            self.assertIn("over_tol=2", proc.stdout)

    def test_dimensions_mismatch(self) -> None:
        ref = pd.parse_png(build_png(5, 4, 4, gradient(5, 4, 4)))
        cand = pd.parse_png(build_png(5, 3, 4, gradient(5, 3, 4)))
        with self.assertRaises(pd.PixelDiffError) as ctx:
            pd.compare_images(ref, cand, 0)
        self.assertEqual(ctx.exception.kind, "dimension_mismatch")
        self.assertIn("dimension mismatch: reference=5x4 candidate=5x3", str(ctx.exception))
        with tempfile.TemporaryDirectory() as td:
            rp = Path(td) / "ref.png"
            cp = Path(td) / "cand.png"
            rp.write_bytes(build_png(5, 4, 4, gradient(5, 4, 4)))
            cp.write_bytes(build_png(5, 3, 4, gradient(5, 3, 4)))
            proc = subprocess.run(
                [sys.executable, "-B", str(PIXEL_DIFF), "--reference", str(rp),
                 "--candidate", str(cp)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
            self.assertIn("status=ERROR reason=dimension_mismatch", proc.stdout)

    def test_format_mismatch(self) -> None:
        ref = pd.parse_png(build_png(5, 4, 4, gradient(5, 4, 4)))
        cand = pd.parse_png(build_png(5, 4, 3, gradient(5, 4, 3)))
        with self.assertRaises(pd.PixelDiffError) as ctx:
            pd.compare_images(ref, cand, 0)
        self.assertEqual(ctx.exception.kind, "format_mismatch")
        self.assertIn("format mismatch: reference=RGBA8 candidate=RGB8", str(ctx.exception))
        # RGB8 compared against RGB8 is supported when formats agree.
        rgb_a = pd.parse_png(build_png(5, 4, 3, gradient(5, 4, 3)))
        rgb_b = pd.parse_png(build_png(5, 4, 3, gradient(5, 4, 3)))
        self.assertTrue(pd.compare_images(rgb_a, rgb_b, 0).passed)
        with tempfile.TemporaryDirectory() as td:
            rp = Path(td) / "ref.png"
            cp = Path(td) / "cand.png"
            rp.write_bytes(build_png(5, 4, 4, gradient(5, 4, 4)))
            cp.write_bytes(build_png(5, 4, 3, gradient(5, 4, 3)))
            proc = subprocess.run(
                [sys.executable, "-B", str(PIXEL_DIFF), "--reference", str(rp),
                 "--candidate", str(cp)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
            self.assertIn("status=ERROR reason=format_mismatch", proc.stdout)

    def test_png_filters_decode(self) -> None:
        pixels = gradient(6, 5, 4)
        png = build_png(6, 5, 4, pixels, filters=[0, 1, 2, 3, 4])
        img = pd.parse_png(png)
        self.assertEqual(img.pixels, pixels)
        # 3-channel RGB8 uses a 3-byte pixel stride for filters.
        rgb = gradient(6, 5, 3)
        img_rgb = pd.parse_png(build_png(6, 5, 3, rgb, filters=[4, 3, 2, 1, 0]))
        self.assertEqual(img_rgb.pixels, rgb)

    def test_malformed_inputs(self) -> None:
        base_pixels = gradient(4, 3, 4)
        valid = build_png(4, 3, 4, base_pixels)
        cases = {
            "empty": (b"", "malformed"),
            "bad-signature": (b"not a png at all", "malformed"),
            "truncated": (valid[:20], "malformed"),
            "bad-crc": (build_png(4, 3, 4, base_pixels, corrupt_idat_crc=True), "malformed"),
            "bad-zlib": (build_png(4, 3, 4, base_pixels, idat_override=b"not-zlib-data"), "malformed"),
            "short-scanlines": (
                build_png(4, 3, 4, base_pixels, idat_override=zlib.compress(b"\x00\x00")),
                "malformed",
            ),
            "bad-filter": (
                build_png(4, 3, 4, base_pixels,
                          raw_override=(bytes([5]) + bytes(4 * 4)) + bytes(2 * (1 + 4 * 4))),
                "malformed",
            ),
            "missing-iend": (build_png(4, 3, 4, base_pixels, include_iend=False), "malformed"),
            "trailing-bytes": (build_png(4, 3, 4, base_pixels, trailing=b"junk"), "malformed"),
            "bit-depth-16": (
                build_png(4, 3, 4, base_pixels, bit_depth=16),
                "unsupported_format",
            ),
            "grayscale": (
                build_png(4, 3, 4, base_pixels, color_type=0),
                "unsupported_format",
            ),
            "interlaced": (
                build_png(4, 3, 4, base_pixels, interlace=1),
                "unsupported_format",
            ),
        }
        for name, (data, expected_kind) in cases.items():
            with self.subTest(case=name):
                with self.assertRaises(pd.PixelDiffError) as ctx:
                    pd.parse_png(data)
                self.assertEqual(ctx.exception.kind, expected_kind, str(ctx.exception))
        # Missing reference file is an explicit IO error (exit 2).
        with tempfile.TemporaryDirectory() as td:
            missing = Path(td) / "missing.png"
            present = Path(td) / "present.png"
            present.write_bytes(valid)
            for args, reason in (
                (["--reference", str(missing), "--candidate", str(present)], "io_error"),
                (["--reference", str(present), "--candidate", str(missing)], "io_error"),
            ):
                proc = subprocess.run(
                    [sys.executable, "-B", str(PIXEL_DIFF), *args],
                    capture_output=True, text=True, check=False,
                )
                self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
                self.assertIn(f"status=ERROR reason={reason}", proc.stdout)
            malformed_path = Path(td) / "bad.png"
            malformed_path.write_bytes(b"not a png")
            proc = subprocess.run(
                [sys.executable, "-B", str(PIXEL_DIFF), "--reference", str(present),
                 "--candidate", str(malformed_path)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
            self.assertIn("status=ERROR reason=malformed", proc.stdout)

    def test_tolerance_validation(self) -> None:
        img = pd.parse_png(build_png(4, 3, 4, gradient(4, 3, 4)))
        for bad in (-1, 256, True, "1"):
            with self.subTest(tolerance=bad):
                with self.assertRaises(pd.PixelDiffError) as ctx:
                    pd.compare_images(img, img, bad)  # type: ignore[arg-type]
                self.assertEqual(ctx.exception.kind, "usage")

    def test_json_output_is_deterministic(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            rp = Path(td) / "ref.png"
            cp = Path(td) / "cand.png"
            pixels = gradient(4, 3, 4)
            rp.write_bytes(build_png(4, 3, 4, pixels))
            cp.write_bytes(build_png(4, 3, 4, pixels))
            outs = []
            for _ in range(2):
                proc = subprocess.run(
                    [sys.executable, "-B", str(PIXEL_DIFF), "--reference", str(rp),
                     "--candidate", str(cp), "--json"],
                    capture_output=True, text=True, check=False,
                )
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                outs.append(proc.stdout)
            self.assertEqual(outs[0], outs[1])
            self.assertIn('"status":"PASS"', outs[0])
            self.assertIn('"pixels":12', outs[0])


class SceneKitProbeSnapshotContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.src = PROBE_SRC.read_text(encoding="utf-8")
        PROBE_DIR.mkdir(parents=True, exist_ok=True)
        cls.exe = PROBE_DIR / "metal_realapp_scenekit_probe"
        prefix = [XCRUN, "clang"] if XCRUN else [CLANG]
        cmd = prefix + ["-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror"]
        for fw in ("Metal", "SceneKit", "AppKit", "QuartzCore", "Foundation"):
            cmd += ["-framework", fw]
        cmd += [str(PROBE_SRC), "-o", str(cls.exe)]
        cls.compile_rc = None
        cls.compile_err = ""
        if shutil.which((XCRUN or CLANG)):
            comp = subprocess.run(cmd, capture_output=True, text=True, timeout=240)
            cls.compile_rc = comp.returncode
            cls.compile_err = comp.stderr.strip()

    def test_probe_source_snapshot_contract(self) -> None:
        for token in (
            "--snapshot-out",
            "--snapshot-out requires --live",
            "scn_snapshot_write_png",
            "NSBitmapImageRep",
            "NSBitmapImageFileTypePNG",
            "writeToFile:ns_path atomically:YES",
            "snapshot_out && f == 0u",
            "snapshot_saved_1x=%d",
            "snapshot_width=%u snapshot_height=%u snapshot_samples=%u",
            "SCNAntialiasingModeNone",
            "SCNP_DIM",
            "SCNP_G2_FB_UNSUPPORTED_MSAA",
            "SCNP_G2_FB_UNSUPPORTED_RESOLVE",
            "scn_classify_msaa_refusal",
            "gpu_calls=0",
            "i-understand-live-gpu",
        ):
            self.assertIn(token, self.src, f"probe missing snapshot/refusal token: {token}")
        # The snapshot path is only reachable through --live; offline modes never write it.
        self.assertEqual(self.src.count("scn_snapshot_write_png("), 2,
                         "snapshot writer must be defined once and called once in the live loop")
        self.assertNotIn("NVMTL_RENDER_G2_PRIVATE_BUF", self.src)
        self.assertNotIn("NVMTL_RENDER_G2_MANAGED_BUF", self.src)
        self.assertNotIn("NVMTL_AIR_COMPILER_GFX_TEX_EXT", self.src)

    def test_probe_offline_modes_and_refusal(self) -> None:
        if self.compile_rc is None:
            self.skipTest("no clang available")
        self.assertEqual(self.compile_rc, 0, f"probe compile failed: {self.compile_err[:1200]}")
        for args, must in (
            (("--self-test",), ["failed=0", "gpu_calls=0"]),
            (("--validate-source",), ["failed=0", "gpu_calls=0"]),
            (("--dry-run",), ["gpu_calls=0", "aa_plan aa_none_1x", "expected_g2_mask=0x0",
                              "aa_plan aa_msaa_4x", "expected_g2_mask=0x400",
                              "msaa4x_policy:", "deferred_wave17"]),
        ):
            proc = subprocess.run([str(self.exe), *args], capture_output=True, text=True,
                                  timeout=60, cwd=str(ROOT))
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            for token in must:
                self.assertIn(token, proc.stdout, f"{args} missing {token}")
        with tempfile.TemporaryDirectory() as td:
            snap = Path(td) / "should_not_exist.png"
            # --snapshot-out is rejected outside --live and never creates a file.
            for args in (
                ("--dry-run", "--snapshot-out", str(snap)),
                ("--self-test", "--snapshot-out", str(snap)),
                ("--validate-source", "--snapshot-out", str(snap)),
            ):
                proc = subprocess.run([str(self.exe), *args], capture_output=True, text=True,
                                      timeout=60, cwd=str(ROOT))
                self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
                self.assertIn("--snapshot-out requires --live", proc.stderr)
                self.assertFalse(snap.exists(), f"{args} wrote the snapshot file")
            # --live without the explicit acknowledgement still refuses with gpu_calls=0.
            proc = subprocess.run([str(self.exe), "--live", "--snapshot-out", str(snap)],
                                  capture_output=True, text=True, timeout=60, cwd=str(ROOT))
            self.assertEqual(proc.returncode, 3, proc.stdout + proc.stderr)
            self.assertIn("gpu_calls=0", proc.stdout)
            self.assertFalse(snap.exists(), "--live refusal wrote the snapshot file")
            # Missing value is a usage error and writes nothing.
            proc = subprocess.run([str(self.exe), "--snapshot-out"], capture_output=True,
                                  text=True, timeout=60, cwd=str(ROOT))
            self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
            proc = subprocess.run([str(self.exe), "--help"], capture_output=True, text=True,
                                  timeout=60, cwd=str(ROOT))
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("--snapshot-out", proc.stdout + proc.stderr)

    def test_frozen_invariants_and_wiring(self) -> None:
        tables = (ROOT / "src/phxbringup/v2/PhxV2Tables.h").read_text(encoding="utf-8")
        self.assertRegex(tables, r"kKextBuild\s*=\s*36\b")
        g2_rt = (ROOT / "src/nmplugin/nvmtl_native_render_g2_runtime.c").read_text(encoding="utf-8")
        self.assertIn("NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA", g2_rt)
        mk = (ROOT / "Makefile").read_text(encoding="utf-8")
        self.assertRegex(mk, r"(?m)^test-item291-scenekit-pixel-diff:")
        ci = (ROOT / "tools/nullarc_offline_ci.py").read_text(encoding="utf-8")
        self.assertIn('name="item291-scenekit-pixel-diff"', ci)
        self.assertTrue((ROOT / "docs/item291-scenekit-pixel-diff.md").is_file())


if __name__ == "__main__":
    unittest.main()
