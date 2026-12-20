#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline validation for tools/metal_native_compute_p3_probe.m (Item 180 P6-3 compute probe).

Strictly offline - zero Metal/GPU calls; `--live --i-understand-live-gpu` is NEVER invoked:
  * Source contract: MIT SPDX header, synthetic MSL compute kernels for all 4 P3 ML/LLM workloads
    (dynamic-LDS RMSNorm/Softmax reduction, 2D quantized GEMV, 4-stage MoE indirect batch with
    buffer atomics, 2D-Array sampled input + writable storage texture UAV filter).
  * Clean compilation with `xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror` (zero warnings)
    and framework linkage check (Metal + Foundation only).
  * Offline modes (`--help`, `--dry-run`, `--self-test`, `--validate-source`) exit 0 with
    `gpu_calls=0` under control, opt-in, and kill-switch environments.
  * `--live` without `--i-understand-live-gpu` exits 3 with `gpu_calls=0` and `state=refused`.
  * Usage errors exit 2 without touching Metal.
"""

from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PROBE_SRC = ROOT / "tools/metal_native_compute_p3_probe.m"

# All Metal probes that embed MSL shader source in the repository (Item 195 Step 2d audit).
EMBEDDED_MSL_PROBES = (
    "tools/metal_air_tex_probe.m",
    "tools/metal_native_compute_p2_probe.m",
    "tools/metal_native_compute_p3_probe.m",
    "tools/metal_native_render_g1_compositor_probe.m",
    "tools/metal_native_render_g1_probe.m",
    "tools/metal_native_render_g2_probe.m",
    "tools/native_blit_metal_e2e.m",
    "tools/native_compute_metal_e2e.mm",
)

THREAD_POSITION_ATTRS = {
    "thread_position_in_grid",
    "threadgroup_position_in_grid",
    "thread_position_in_threadgroup",
    "threads_per_threadgroup",
    "threadgroups_per_grid",
    "thread_index_in_threadgroup",
}


def decode_c_string_literal(source, start):
    """Decode one double-quoted C/Objective-C string literal starting at the quote."""
    assert source[start] == '"'
    i = start + 1
    n = len(source)
    out = []
    escapes = {
        "n": "\n", "t": "\t", "r": "\r", '"': '"', "\\": "\\", "'": "'",
        "0": "\0", "a": "\a", "b": "\b", "f": "\f", "v": "\v",
    }
    while i < n:
        c = source[i]
        if c == '"':
            return "".join(out), i + 1
        if c == "\\":
            i += 1
            if i >= n:
                raise ValueError("unterminated escape in string literal")
            e = source[i]
            if e in escapes:
                out.append(escapes[e])
                i += 1
            elif e == "x":
                i += 1
                hx = source[i:i + 2]
                if len(hx) == 2 and all(ch in "0123456789abcdefABCDEF" for ch in hx):
                    out.append(chr(int(hx, 16)))
                    i += 2
                else:
                    out.append("x")
            elif e in "01234567":
                j = 0
                while j < 3 and i + j < n and source[i + j] in "01234567":
                    j += 1
                out.append(chr(int(source[i:i + j], 8)))
                i += j
            else:
                out.append(e)
                i += 1
            continue
        out.append(c)
        i += 1
    raise ValueError("unterminated string literal")


def extract_string_constant(source, name, objc=True):
    """Extract a static NSString *const / const char *const concatenated string literal."""
    if objc:
        pat = rf"static\s+NSString\s*\*\s*const\s+{re.escape(name)}\s*="
    else:
        pat = rf"static\s+const\s+char\s*\*\s*const\s+{re.escape(name)}\s*="
    m = re.search(pat, source)
    if not m:
        return None
    i = m.end()
    n = len(source)
    parts = []
    while i < n:
        while i < n and source[i] in " \t\r\n":
            i += 1
        if i < n and source[i] == "@":
            i += 1
        if i >= n or source[i] != '"':
            break
        literal, i = decode_c_string_literal(source, i)
        parts.append(literal)
        j = i
        while j < n and source[j] in " \t\r\n":
            j += 1
        if j < n and source[j] == "@" and j + 1 < n and source[j + 1] == '"':
            i = j + 1
            continue
        if j < n and source[j] == '"':
            i = j
            continue
        break
    return "".join(parts)


def extract_probe_msl_sources(probe_path):
    """Return [(constant_name, msl_source)] for every embedded MSL string in a probe file."""
    source = probe_path.read_text(encoding="utf-8")
    names = re.findall(r"static\s+NSString\s*\*\s*const\s+(\w+)\s*=", source)
    c_names = re.findall(r"static\s+const\s+char\s*\*\s*const\s+(\w+)\s*=", source)
    results = []
    for name in names:
        text = extract_string_constant(source, name, objc=True)
        if text and ("#include <metal_stdlib>" in text or "kernel void" in text or
                     "vertex " in text or "fragment " in text):
            results.append((name, text))
    for name in c_names:
        text = extract_string_constant(source, name, objc=False)
        if text and ("#include <metal_stdlib>" in text or "kernel void" in text or
                     "vertex " in text or "fragment " in text):
            results.append((name, text))
    return results


def strip_msl_comments_and_literals(msl):
    no_block = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), msl, flags=re.S)
    no_line = re.sub(r"//[^\n]*", "", no_block)
    no_str = re.sub(r'"(?:\\.|[^"\\])*"', '""', no_line)
    no_chr = re.sub(r"'(?:\\.|[^'\\])*'", "''", no_str)
    return no_chr


def split_top_level_commas(text):
    parts = []
    depth_paren = depth_angle = depth_bracket = 0
    start = 0
    for i, ch in enumerate(text):
        if ch == "(":
            depth_paren += 1
        elif ch == ")":
            depth_paren -= 1
        elif ch == "<":
            depth_angle += 1
        elif ch == ">":
            depth_angle = max(0, depth_angle - 1)
        elif ch == "[":
            depth_bracket += 1
        elif ch == "]":
            depth_bracket -= 1
        elif ch == "," and depth_paren == 0 and depth_angle == 0 and depth_bracket == 0:
            parts.append(text[start:i])
            start = i + 1
    if text[start:].strip():
        parts.append(text[start:])
    return parts


def check_msl_static_contract(msl):
    """Deterministic offline checks for common Metal compiler errors.

    Catches the Step 2d failure class: mixing scalar and vector thread/threadgroup position
    attributes in one kernel/vertex/fragment signature (Apple Metal rejects with
    'expecting input declarations with either all scalar types or all vector types with the
    same number of elements').
    """
    errors = []
    stripped = strip_msl_comments_and_literals(msl)
    if "#include <metal_stdlib>" not in msl:
        errors.append("missing #include <metal_stdlib>")
    if "using namespace metal;" not in msl:
        errors.append("missing using namespace metal;")
    for open_ch, close_ch in (("{", "}"), ("(", ")"), ("[", "]")):
        if stripped.count(open_ch) != stripped.count(close_ch):
            errors.append(f"unbalanced {open_ch}{close_ch}: {stripped.count(open_ch)} vs {stripped.count(close_ch)}")

    fn_re = re.compile(r"\b(kernel|vertex|fragment)\s+([A-Za-z_][\w:<>,\s\*&]*?)\s+([A-Za-z_]\w*)\s*\(")
    fn_count = 0
    for m in fn_re.finditer(stripped):
        fn_count += 1
        kind, ret_type, name = m.group(1), m.group(2).strip(), m.group(3)
        start = m.end()
        depth = 1
        i = start
        while i < len(stripped) and depth > 0:
            if stripped[i] == "(":
                depth += 1
            elif stripped[i] == ")":
                depth -= 1
            i += 1
        if depth != 0:
            errors.append(f"{kind} {name}: unbalanced parameter list")
            continue
        params = stripped[start:i - 1]
        widths = []
        for param in split_top_level_commas(params):
            attrs = re.findall(r"\[\[([^\]]+)\]\]", param)
            attr_names = {a.strip().split("(")[0].strip() for a in attrs}
            hit = attr_names & THREAD_POSITION_ATTRS
            if not hit:
                continue
            before_attr = param.split("[[", 1)[0]
            tm = re.search(r"\b(u?int|u?short|u?char|float|half|bool)([1-4])?(?![A-Za-z0-9_])",
                           before_attr)
            if not tm:
                errors.append(f"{kind} {name}: cannot parse type for {sorted(hit)} in '{param.strip()}'")
                continue
            vec_width = int(tm.group(2)) if tm.group(2) else 1
            widths.append((sorted(hit)[0], tm.group(0), vec_width))
        if widths:
            distinct = {w[2] for w in widths}
            if len(distinct) > 1:
                detail = ", ".join(f"{a}={t}" for a, t, _ in widths)
                errors.append(
                    f"{kind} {name}: mixed scalar/vector thread attributes ({detail}); "
                    "expecting input declarations with either all scalar types or all vector "
                    "types with the same number of elements"
                )
    if fn_count == 0:
        errors.append("no kernel/vertex/fragment functions found")
    return errors


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("NVMTL_")}
    if extra:
        env.update(extra)
    return env


def nice_prefix():
    return ["nice", "-n", "15"] if shutil.which("nice") else []


class MetalNativeComputeP3ProbeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="metal-native-compute-p3-probe-")
        cls.binary = Path(cls._tmp.name) / "metal_native_compute_p3_probe"
        cls.source = PROBE_SRC.read_text(encoding="utf-8")
        cls.build = subprocess.run(
            nice_prefix()
            + [
                "xcrun",
                "clang",
                "-fobjc-arc",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-framework",
                "Metal",
                "-framework",
                "Foundation",
                str(PROBE_SRC),
                "-o",
                str(cls.binary),
            ],
            capture_output=True,
            text=True,
            timeout=180,
        )

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def test_source_contract_and_license(self):
        src = self.source
        self.assertIn("SPDX-License-Identifier: MIT", src)
        self.assertIn("#import <Metal/Metal.h>", src)
        self.assertIn("#import <Foundation/Foundation.h>", src)

        for token in (
            "kernel void p3_rmsnorm_softmax",
            "threadgroup float shared[256]",
            "setThreadgroupMemoryLength:",
            "kernel void p3_quant_matmul_gemv",
            "kernel void p3_moe_indirect_stage",
            "atomic_fetch_add_explicit",
            "kernel void p3_uav_image_filter",
            "texture2d_array<float, access::sample>",
            "texture2d_array<float, access::write>",
            "dispatchThreadgroupsWithIndirectBuffer:",
            "NVMTL_COMPUTE_BACKEND",
            "NVMTL_COMPUTE_P3",
            "NVMTL_NO_NATIVE_COMPUTE",
            "NVMTL_COMPUTE_WAVE_SIZE",
            "gpu_calls=0",
            "state=refused",
            "reason=missing_i_understand_live_gpu",
            "--i-understand-live-gpu",
        ):
            self.assertIn(token, src)

        # Ensure MTLCreateSystemDefaultDevice() appears only once inside live_main().
        self.assertEqual(src.count("MTLCreateSystemDefaultDevice()"), 2)  # comment + live_main()

    def test_clean_compile_zero_warnings(self):
        self.assertEqual(
            self.build.returncode,
            0,
            msg=f"clang failed:\nstdout:\n{self.build.stdout}\nstderr:\n{self.build.stderr}",
        )
        self.assertEqual(self.build.stderr.strip(), "")
        self.assertTrue(self.binary.exists())

    def test_help_and_usage_errors(self):
        res = subprocess.run([str(self.binary), "--help"], capture_output=True, text=True, env=clean_env())
        self.assertEqual(res.returncode, 0)
        for flag in ("--self-test", "--dry-run", "--validate-source", "--live"):
            self.assertIn(flag, res.stdout)

        bad = subprocess.run([str(self.binary), "--bogus-flag"], capture_output=True, text=True, env=clean_env())
        self.assertEqual(bad.returncode, 2)

        no_args = subprocess.run([str(self.binary)], capture_output=True, text=True, env=clean_env())
        self.assertEqual(no_args.returncode, 2)

        ack_only = subprocess.run(
            [str(self.binary), "--dry-run", "--i-understand-live-gpu"],
            capture_output=True,
            text=True,
            env=clean_env(),
        )
        self.assertEqual(ack_only.returncode, 2)

    def test_offline_dry_run_env_modes(self):
        r_ctrl = subprocess.run(
            [str(self.binary), "--dry-run"], capture_output=True, text=True, env=clean_env()
        )
        self.assertEqual(r_ctrl.returncode, 0)
        self.assertIn("MODE=dry-run gpu_calls=0 state=skipped", r_ctrl.stdout)
        self.assertIn("compute_p3_mode=control", r_ctrl.stdout)
        for workload in ("rmsnorm_softmax", "quant_matmul_gemv", "moe_indirect_batch", "uav_image_filter"):
            self.assertIn(f"workload={workload}", r_ctrl.stdout)

        r_opt = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True,
            text=True,
            env=clean_env(
                {
                    "NVMTL_COMPUTE_BACKEND": "native",
                    "NVMTL_COMPUTE_P3": "1",
                    "NVMTL_COMPUTE_WAVE_SIZE": "32",
                }
            ),
        )
        self.assertEqual(r_opt.returncode, 0)
        self.assertIn("compute_p3_mode=optin", r_opt.stdout)

        r_kill = subprocess.run(
            [str(self.binary), "--dry-run"],
            capture_output=True,
            text=True,
            env=clean_env(
                {
                    "NVMTL_COMPUTE_BACKEND": "native",
                    "NVMTL_COMPUTE_P3": "1",
                    "NVMTL_NO_NATIVE_COMPUTE": "1",
                }
            ),
        )
        self.assertEqual(r_kill.returncode, 0)
        self.assertIn("compute_p3_mode=control", r_kill.stdout)

    def test_offline_self_test_and_validate_source(self):
        r_self = subprocess.run(
            [str(self.binary), "--self-test"], capture_output=True, text=True, env=clean_env()
        )
        self.assertEqual(r_self.returncode, 0, msg=r_self.stdout + r_self.stderr)
        self.assertIn("MODE=self-test gpu_calls=0", r_self.stdout)
        self.assertIn("summary: mode=self-test checks=6 failed=0 gpu_calls=0", r_self.stdout)
        for check in (
            "env_gate_matrix",
            "rmsnorm_softmax",
            "quant_matmul_gemv",
            "moe_indirect_batch",
            "uav_image_filter",
            "lds_boundary_64k",
        ):
            self.assertIn(f"self_test: PASS check={check}", r_self.stdout)

        r_val = subprocess.run(
            [str(self.binary), "--validate-source"], capture_output=True, text=True, env=clean_env()
        )
        self.assertEqual(r_val.returncode, 0, msg=r_val.stdout + r_val.stderr)
        self.assertIn("validate: OK kernels=4", r_val.stdout)
        self.assertIn("gpu_calls=0", r_val.stdout)

    def test_live_refused_without_ack(self):
        r_live = subprocess.run(
            [str(self.binary), "--live"],
            capture_output=True,
            text=True,
            env=clean_env({"NVMTL_COMPUTE_BACKEND": "native", "NVMTL_COMPUTE_P3": "1"}),
        )
        self.assertEqual(r_live.returncode, 3)
        self.assertIn(
            "MODE=live gpu_calls=0 state=refused reason=missing_i_understand_live_gpu", r_live.stdout
        )

    def test_workload_and_iterations_cli_offline(self):
        for sel, expected_wl in (
            ("rmsnorm", "rmsnorm_softmax"),
            ("gemv", "quant_matmul_gemv"),
            ("moe", "moe_indirect_batch"),
            ("uav", "uav_image_filter"),
        ):
            res = subprocess.run(
                [str(self.binary), "--dry-run", "--workload", sel, "--iterations", "3"],
                capture_output=True,
                text=True,
                env=clean_env(),
            )
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)
            self.assertIn("MODE=dry-run gpu_calls=0 state=skipped", res.stdout)
            self.assertIn(f"config: workload={sel} iterations=3", res.stdout)
            self.assertIn(f"plan: workload={expected_wl}", res.stdout)

        for bad_args in (
            ["--dry-run", "--workload", "unknown"],
            ["--dry-run", "--workload"],
            ["--dry-run", "--iterations", "0"],
            ["--dry-run", "--iterations", "1001"],
            ["--dry-run", "--iterations", "abc"],
        ):
            bad = subprocess.run(
                [str(self.binary)] + bad_args,
                capture_output=True,
                text=True,
                env=clean_env(),
            )
            self.assertEqual(bad.returncode, 2, msg=f"args={bad_args}: {bad.stdout} {bad.stderr}")

    def test_live_dispatch_implementation_contract(self):
        """Verify live_main() wires all 4 workloads with real Metal dispatch & CPU readback checks."""
        src = self.source
        for token in (
            "live_workload_rmsnorm_softmax",
            "live_workload_quant_matmul",
            "live_workload_moe_indirect",
            "live_workload_uav_filter",
            "MTLResourceStorageModePrivate",
            "MTLTextureType2DArray",
            "replaceRegion:",
            "getBytes:",
            "memoryBarrierWithScope:MTLBarrierScopeBuffers",
            "max_abs_err",
            "summary: mode=live workloads=",
        ):
            self.assertIn(token, src)

    def test_all_embedded_msl_static_contract(self):
        """Offline deterministic audit of every Metal probe's embedded MSL source."""
        found = {}
        for rel in EMBEDDED_MSL_PROBES:
            path = ROOT / rel
            self.assertTrue(path.exists(), msg=f"missing Metal probe {rel}")
            sources = extract_probe_msl_sources(path)
            self.assertTrue(sources, msg=f"no embedded MSL extracted from {rel}")
            found[rel] = sources
            for name, msl in sources:
                errors = check_msl_static_contract(msl)
                self.assertEqual(errors, [], msg=f"{rel}:{name}: " + "; ".join(errors))

        p3_msl = "\n".join(msl for _, msl in found["tools/metal_native_compute_p3_probe.m"])
        gemv_start = p3_msl.index("kernel void p3_quant_matmul_gemv")
        gemv_end = p3_msl.index("/* Pattern 3", gemv_start)
        gemv_msl = p3_msl[gemv_start:gemv_end]
        for token in (
            "uint2 gid [[thread_position_in_grid]]",
            "uint2 tg_pos [[threadgroup_position_in_grid]]",
            "uint2 tid [[thread_position_in_threadgroup]]",
            "uint2 tg_size [[threads_per_threadgroup]]",
            "threadgroup float partial[2][32]",
            "threadgroup_barrier(mem_flags::mem_threadgroup)",
        ):
            self.assertIn(token, gemv_msl)
        self.assertNotIn("uint gid [[thread_position_in_grid]]", gemv_msl)

        # Also sweep any other tools/*.m/.mm file that embeds MSL outside the explicit list.
        for extra in sorted((ROOT / "tools").iterdir()):
            if extra.suffix not in (".m", ".mm"):
                continue
            rel = extra.relative_to(ROOT).as_posix()
            if rel in found:
                continue
            for name, msl in extract_probe_msl_sources(extra):
                errors = check_msl_static_contract(msl)
                self.assertEqual(errors, [], msg=f"{rel}:{name}: " + "; ".join(errors))

    def test_embedded_msl_compiles_with_metal_if_available(self):
        """Compile every embedded MSL source with the real Metal toolchain when available."""
        xcrun = shutil.which("xcrun")
        if not xcrun:
            self.skipTest("xcrun unavailable; requires Xcode Metal toolchain")
        probe = subprocess.run([xcrun, "-find", "metal"], capture_output=True, text=True)
        if probe.returncode != 0:
            self.skipTest(
                "xcrun Metal compiler unavailable ("
                + (probe.stderr.strip() or "not found")
                + "); static MSL contract checks still ran"
            )
        with tempfile.TemporaryDirectory(prefix="metal-probe-msl-") as td:
            for rel in EMBEDDED_MSL_PROBES:
                for name, msl in extract_probe_msl_sources(ROOT / rel):
                    src = Path(td) / f"{Path(rel).stem}-{name}.metal"
                    air = src.with_suffix(".air")
                    src.write_text(msl, encoding="utf-8")
                    res = subprocess.run(
                        nice_prefix()
                        + [xcrun, "-sdk", "macosx", "metal", "-c", str(src), "-o", str(air)],
                        capture_output=True,
                        text=True,
                        timeout=180,
                    )
                    self.assertEqual(
                        res.returncode,
                        0,
                        msg=f"{rel}:{name} Metal compile failed:\n{res.stdout}\n{res.stderr}",
                    )
                    self.assertEqual(
                        res.stderr.strip(), "", msg=f"{rel}:{name} Metal warnings:\n{res.stderr}"
                    )
                    self.assertTrue(air.exists())


if __name__ == "__main__":
    unittest.main()
