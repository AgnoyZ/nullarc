#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""P1-A offline counting-stub & fallback-isolation regression suite.

Compiles the real production NVMTLDevice.m umbrella and native companion
objects in both:
  1. Default zero-dependency production mode (`NVMTL_NATIVE_STANDALONE=1` +
     `strict_config.h`, matching the production `src/nmplugin/build.sh` target),
     tested in both normal and ASAN+UBSan builds;
  2. Explicit legacy comparison mode (matching `src/nmplugin/build_legacy.sh`,
     non-production) to verify that the runtime `NVMTL_AIR_STRICT=1` guard in
     `NVMTLDevice.m` isolates device init while non-strict control cases still
     exercise and detect the legacy boundary calls, and that lifecycle cleanup
     never leaks `gNVMTLMainDevice` or calls `bus_dealloc` erroneously.

Strictly CPU-only and offline: all external loader, Vulkan, IOKit, sysctl,
and host-file boundaries are replaced with non-forwarding counting stubs.
Zero GPU, zero IOKit device open, zero WindowServer, zero live bundle touch.

Run:
  nice -n 15 python3 -B tests/test_p1_prod_zerodep_driver.py [--keep]
"""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "src" / "nmplugin"
STRICT_CFG = ROOT / "tools" / "item328_native_standalone" / "strict_config.h"
INSTRUMENT_H = ROOT / "tests" / "p1_prod_zerodep_instrument.h"
TEST_M = ROOT / "tests" / "p1_prod_zerodep_init_test.m"

VK_SHIM_TEMPLATE = """\
#include <stdatomic.h>

int p1a_vk_init_count;
int p1a_vk_stub_mode;

#define nvmtl_vk_init p1a_vk_init_impl
#include "@REAL_VK_C@"
#undef nvmtl_vk_init

int nvmtl_vk_init(void)
{
    __atomic_fetch_add(&p1a_vk_init_count, 1, __ATOMIC_RELAXED);
    if (p1a_vk_stub_mode == 1) return 0;
    if (p1a_vk_stub_mode == 2) return -1;
    return p1a_vk_init_impl();
}
"""

BUS_SHIM_TEMPLATE = """\
#include <stdatomic.h>

int p1a_bus_init_count;
int p1a_bus_dealloc_count;

#define nvmtl_native_bus_objc_device_init p1a_bus_init_impl
#define nvmtl_native_bus_objc_device_dealloc p1a_bus_dealloc_impl
#include "@REAL_BUS_C@"
#undef nvmtl_native_bus_objc_device_init
#undef nvmtl_native_bus_objc_device_dealloc

void nvmtl_native_bus_objc_device_init(void)
{
    __atomic_fetch_add(&p1a_bus_init_count, 1, __ATOMIC_RELAXED);
    p1a_bus_init_impl();
}

void nvmtl_native_bus_objc_device_dealloc(void)
{
    __atomic_fetch_add(&p1a_bus_dealloc_count, 1, __ATOMIC_RELAXED);
    p1a_bus_dealloc_impl();
}
"""


def vulkan_headers_dir() -> pathlib.Path | None:
    cands = [
        os.environ.get("VULKAN_HEADERS"),
        os.environ.get("VULKAN_HEADERS_INCLUDE"),
        str(pathlib.Path.home() / "gpu" / "Vulkan-Headers" / "include"),
    ]
    for c in cands:
        if c and (pathlib.Path(c) / "vulkan" / "vulkan_core.h").is_file():
            return pathlib.Path(c)
    return None


def clean_env(extra: dict[str, str] | None = None) -> dict[str, str]:
    env = {
        "PATH": "/usr/bin:/bin",
        "HOME": os.environ.get("HOME", "/tmp"),
        "TMPDIR": os.environ.get("TMPDIR", "/tmp"),
    }
    if extra:
        env.update(extra)
    return env


def run(cmd: list[str], *, env: dict[str, str] | None = None, cwd: pathlib.Path = ROOT) -> subprocess.CompletedProcess:
    return subprocess.run(
        [str(c) for c in cmd],
        cwd=str(cwd),
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        errors="replace",
    )


def parse_kv(line: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for tok in line.split()[1:]:
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def parse_build_units() -> list[str]:
    text = (SRC / "build.sh").read_text(encoding="utf-8")
    m = re.search(r"for u in (.*?); do", text, re.S)
    if not m:
        raise RuntimeError("could not parse TU list from src/nmplugin/build.sh")
    return m.group(1).split()


def compile_companions(objdir: pathlib.Path, *, strict: bool, sanitize: bool) -> list[pathlib.Path]:
    objdir.mkdir(parents=True, exist_ok=True)
    cc = ["xcrun", "clang"]
    cxx = ["xcrun", "clang++"]
    san = ["-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if sanitize else []
    strict_flags = ["-DNVMTL_NATIVE_STANDALONE=1", "-include", str(STRICT_CFG)] if strict else []

    objs: list[pathlib.Path] = []
    steps = [
        (cc + ["-arch", "x86_64", "-O1"] + san + ["-I", str(ROOT / "src")] + strict_flags +
         ["-c", str(SRC / "nvmtl_surf_share.c"), "-o", str(objdir / "nvmtl_surf_share.o")],
         objdir / "nvmtl_surf_share.o"),
        (cxx + ["-arch", "x86_64", "-std=c++17", "-O1", "-fno-rtti", "-fno-exceptions"] + san +
         ["-c", str(ROOT / "src/uapi/phx_surf_share_client.cpp"), "-o", str(objdir / "phx_surf_share_client.o")],
         objdir / "phx_surf_share_client.o"),
        (cxx + ["-arch", "x86_64", "-std=c++17", "-O1", "-fno-rtti", "-fno-exceptions"] + san +
         ["-c", str(ROOT / "src/uapi/phx_surf_share_c.cpp"), "-o", str(objdir / "phx_surf_share_c.o")],
         objdir / "phx_surf_share_c.o"),
        (cc + ["-std=c11", "-arch", "x86_64", "-Wall", "-Wextra", "-Werror", "-O1"] + san +
         ["-I", str(ROOT / "src/common")] + strict_flags +
         ["-c", str(ROOT / "src/common/phx_ctx_recovery.c"), "-o", str(objdir / "phx_ctx_recovery.o")],
         objdir / "phx_ctx_recovery.o"),
    ]
    for u in parse_build_units():
        if u == "nvmtl_native_metal_bus":
            continue
        out_o = objdir / f"{u}.o"
        cmd = (cc + ["-std=c11", "-arch", "x86_64", "-Wall", "-Wextra", "-Werror", "-O1"] + san +
               ["-I", str(SRC), "-I", str(ROOT / "src")] + strict_flags +
               ["-DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL", "-DNVMTL_NATIVE_ISA_CACHE_EXTERNAL",
                "-DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL", "-DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL",
                "-c", str(SRC / f"{u}.c"), "-o", str(out_o)])
        steps.append((cmd, out_o))

    for cmd, out_o in steps:
        p = run(["nice", "-n", "15"] + cmd, env=clean_env())
        if p.returncode != 0:
            raise RuntimeError(f"compile failed for {out_o.name}:\n{p.stdout[-3000:]}")
        objs.append(out_o)
    return objs


def build_harness(out_dir: pathlib.Path, vk: pathlib.Path, companions: list[pathlib.Path],
                  *, strict: bool, sanitize: bool) -> pathlib.Path:
    stage = out_dir / "stage"
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)

    shutil.copy2(SRC / "NVMTLDevice.m", stage / "NVMTLDevice.m")
    (stage / "nvmtl_vk.c").write_text(
        VK_SHIM_TEMPLATE.replace("@REAL_VK_C@", str(SRC / "nvmtl_vk.c")), encoding="utf-8"
    )
    (stage / "p1a_bus_shim.c").write_text(
        BUS_SHIM_TEMPLATE.replace("@REAL_BUS_C@", str(SRC / "nvmtl_native_metal_bus.c")), encoding="utf-8"
    )

    san = ["-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if sanitize else []
    strict_flags = ["-DNVMTL_NATIVE_STANDALONE=1", "-include", str(STRICT_CFG)] if strict else []

    umb_obj = stage / "NVMTLDevice.harness.o"
    p = run(
        ["nice", "-n", "15", "xcrun", "clang", "-arch", "x86_64", "-fobjc-arc", "-O1"] + san +
        ["-Wno-protocol", "-Wno-incomplete-implementation", "-Wno-deprecated-declarations",
         "-I", str(vk), "-I", str(SRC), "-I", str(ROOT / "src")] + strict_flags +
        ["-include", str(INSTRUMENT_H), "-c", str(stage / "NVMTLDevice.m"), "-o", str(umb_obj)],
        env=clean_env(),
    )
    if p.returncode != 0:
        raise RuntimeError(f"umbrella compile failed:\n{p.stdout[-3000:]}")

    bus_obj = stage / "p1a_bus_shim.o"
    p = run(
        ["nice", "-n", "15", "xcrun", "clang", "-std=c11", "-arch", "x86_64",
         "-Wall", "-Wextra", "-Werror", "-O1"] + san +
        ["-I", str(SRC), "-I", str(ROOT / "src")] + strict_flags +
        ["-DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL", "-DNVMTL_NATIVE_ISA_CACHE_EXTERNAL",
         "-DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL", "-DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL",
         "-c", str(stage / "p1a_bus_shim.c"), "-o", str(bus_obj)],
        env=clean_env(),
    )
    if p.returncode != 0:
        raise RuntimeError(f"bus shim compile failed:\n{p.stdout[-3000:]}")

    test_obj = stage / "p1a_init_test.o"
    p = run(
        ["nice", "-n", "15", "xcrun", "clang", "-arch", "x86_64", "-O1"] + san +
        ["-Wno-deprecated-declarations", "-Wno-unused-function",
         "-I", str(vk), "-I", str(SRC), "-I", str(ROOT / "src"), "-I", str(ROOT / "tests"),
         "-c", str(TEST_M), "-o", str(test_obj)],
        env=clean_env(),
    )
    if p.returncode != 0:
        raise RuntimeError(f"test compile failed:\n{p.stdout[-3000:]}")

    binary = out_dir / "p1_prod_zerodep_init_test"
    p = run(
        ["nice", "-n", "15", "xcrun", "clang", "-arch", "x86_64"] + san +
        ["-o", str(binary), str(test_obj), str(umb_obj), str(bus_obj)] +
        [str(o) for o in companions] +
        ["-framework", "CoreFoundation", "-framework", "Foundation",
         "-framework", "IOKit", "-framework", "IOSurface", "-framework", "Metal", "-lc++"],
        env=clean_env(),
    )
    if p.returncode != 0:
        raise RuntimeError(f"link failed:\n{p.stdout[-3000:]}")
    return binary


def run_case(binary: pathlib.Path, work: pathlib.Path, name: str, mode: str,
             extra_env: dict[str, str], argv_extra: tuple[str, ...] = ()) -> dict:
    run_dir = work / f"run-{name}"
    if run_dir.exists():
        shutil.rmtree(run_dir)
    run_dir.mkdir(parents=True)
    env = clean_env({
        "HOME": str(run_dir),
        "TMPDIR": str(run_dir),
        "P1A_ALLOW_DIR": str(run_dir),
        "NVMTL_LOG_PATH": str(run_dir / "nvmtl.log"),
        "NVMTL_AIRCACHE": str(run_dir / "aircache"),
        "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
        "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1",
    })
    env.update(extra_env)
    cmd = ["nice", "-n", "15", str(binary), mode] + list(argv_extra)
    p = run(cmd, env=env, cwd=run_dir)
    ev: dict[str, str] = {}
    lc: dict[str, object] = {}
    lr: dict[str, str] = {}
    gate: dict[str, object] = {}
    for line in p.stdout.splitlines():
        if line.startswith("EVIDENCE "):
            tag = line.split()[1]
            kv = parse_kv(line)
            if tag == "after_cleanup":
                for k, v in kv.items():
                    ev["after_cleanup_" + k] = v
            else:
                ev.update(kv)
        elif line.startswith("LIFECYCLE "):
            parts = line.split()
            if parts[1].startswith("failures="):
                lc["failures"] = int(parts[1].split("=")[1])
            else:
                lc[parts[1]] = parse_kv(line)
        elif line.startswith("LOADER_ROUTING "):
            lr.update(parse_kv(line))
        elif line.startswith("GATE_CASES "):
            gate["cases"] = line.split()[1]
            gate["failures"] = int(line.split("failures=")[1])
    return {"rc": p.returncode, "evidence": ev, "lifecycle": lc,
            "loader_routing": lr, "gate": gate, "stdout": p.stdout}


def intv(d: dict[str, str], k: str) -> int:
    return int(d.get(k, "-999"))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--json-out", default="")
    args = ap.parse_args()

    vk = vulkan_headers_dir()
    if vk is None:
        print("test_p1_prod_zerodep_driver: SKIP (Vulkan headers not found; set VULKAN_HEADERS)")
        return 0

    build_root = ROOT / "build"
    build_root.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="p1-prod-zerodep-test-", dir=str(build_root)))
    failures: list[str] = []
    results: dict[str, dict] = {}

    def expect(cond: bool, msg: str) -> None:
        if not cond:
            failures.append(msg)

    strict_zero_keys = [
        "super_calls", "iokit_calls", "sysctl_calls", "dlopen_calls",
        "dlopen_forbidden", "dlsym_calls", "dlclose_calls", "spawn_calls",
        "vk_init_calls", "host_file_calls", "bus_init_calls",
        "bus_dealloc_calls", "after_cleanup_bus_dealloc_calls",
        "forbidden_images", "vk_symbol", "llvm_symbol", "translate_symbol",
    ]
    env_matrix = [
        ("unset", {}),
        ("zero", {"NVMTL_AIR_STRICT": "0"}),
        ("exact_1", {"NVMTL_AIR_STRICT": "1"}),
        ("nonexact_true", {"NVMTL_AIR_STRICT": "true"}),
        ("nonexact_01", {"NVMTL_AIR_STRICT": "01"}),
        ("nonexact_1space", {"NVMTL_AIR_STRICT": "1 "}),
        ("nonexact_space1", {"NVMTL_AIR_STRICT": " 1"}),
        ("nonexact_2", {"NVMTL_AIR_STRICT": "2"}),
        ("nonexact_empty", {"NVMTL_AIR_STRICT": ""}),
    ]

    try:
        # 1. Production zero-dependency mode (normal + ASAN/UBSan)
        for label, sanitize in (("prod_zerodep", False), ("prod_zerodep_asan", True)):
            print(f"  building {label} harness (strict=True, sanitize={sanitize})...")
            objs = compile_companions(tmp / f"obj_{label}", strict=True, sanitize=sanitize)
            binary = build_harness(tmp / f"bin_{label}", vk, objs, strict=True, sanitize=sanitize)
            work = tmp / f"work_{label}"
            results[label] = {}

            # Every env value (unset/0/non-exact/1) must remain strictly zero-dep fail-closed.
            for name, envx in env_matrix:
                e = {"NVMTL_ENABLE": "1",
                     "NVMTL_AIR_NIR_DYLIB": str(work / "missing-libnullarc_air_nir.dylib")}
                e.update(envx)
                res = run_case(binary, work, name, "single", e)
                results[label][name] = res
                ev = res["evidence"]
                expect(res["rc"] == 0, f"{label}/{name}: rc={res['rc']}")
                expect(intv(ev, "init_nil") == 1, f"{label}/{name}: expected nil")
                expect(intv(ev, "main_device_set") == 0, f"{label}/{name}: main_device_set != 0")
                for k in strict_zero_keys:
                    expect(intv(ev, k) == 0, f"{label}/{name}: {k}={ev.get(k)} != 0")
                expect(res["gate"].get("failures") == 0, f"{label}/{name}: gate failures")

            # Legacy success double must never bypass zero-dep production refusal.
            res = run_case(binary, work, "legacy_success_double", "single",
                           {"NVMTL_ENABLE": "1", "P1A_VK_STUB": "ok"})
            results[label]["legacy_success_double"] = res
            ev = res["evidence"]
            expect(res["rc"] == 0 and intv(ev, "init_nil") == 1, f"{label}/legacy_success_double: not nil")
            for k in strict_zero_keys:
                expect(intv(ev, k) == 0, f"{label}/legacy_success_double: {k}={ev.get(k)} != 0")

            # Loader routing positive + negative matrix (unset & exact 1)
            for rname, renv in (("loader_routing_default", {}),
                                ("loader_routing_strict1", {"NVMTL_AIR_STRICT": "1"})):
                e = {"NVMTL_AIR_NIR_DYLIB": str(work / "missing-libnullarc_air_nir.dylib")}
                e.update(renv)
                res = run_case(binary, work, rname, "loader_routing", e, (str(work / f"cache-{rname}"),))
                results[label][rname] = res
                lr = res["loader_routing"]
                expect(res["rc"] == 0 and intv(lr, "failures") == 0, f"{label}/{rname}: rc={res['rc']} lr={lr}")
                for k in ("decode_ok", "missing_fail_closed", "corrupt_decode_rejected",
                          "corrupt_compile_rejected", "empty_rejected", "adapter_rejected", "repeat_ok"):
                    expect(intv(lr, k) == 1, f"{label}/{rname}: {k}={lr.get(k)} != 1")
                for k in ("super_calls", "iokit_calls", "dlopen_calls", "dlopen_forbidden",
                          "spawn_calls", "vk_init_calls", "bus_init_calls", "bus_dealloc_calls",
                          "forbidden_images", "vk_symbol", "llvm_symbol", "translate_symbol"):
                    expect(intv(lr, k) == 0, f"{label}/{rname}: {k}={lr.get(k)} != 0")

        # 2. Explicit legacy comparison mode (normal + ASAN/UBSan) to verify runtime
        #    NVMTL_AIR_STRICT=1 guard & lifecycle cleanup in NVMTLDevice.m
        for label, sanitize in (("legacy_cmp", False), ("legacy_cmp_asan", True)):
            print(f"  building {label} harness (strict=False, sanitize={sanitize})...")
            objs = compile_companions(tmp / f"obj_{label}", strict=False, sanitize=sanitize)
            binary = build_harness(tmp / f"bin_{label}", vk, objs, strict=False, sanitize=sanitize)
            work = tmp / f"work_{label}"
            results[label] = {}

            for name, envx in env_matrix:
                e = {"NVMTL_ENABLE": "1"}
                e.update(envx)
                res = run_case(binary, work, name, "single", e)
                results[label][name] = res
                ev = res["evidence"]
                expect(res["rc"] == 0, f"{label}/{name}: rc={res['rc']}")
                if name == "exact_1":
                    expect(intv(ev, "init_nil") == 1, f"{label}/{name}: expected nil")
                    expect(intv(ev, "main_device_set") == 0, f"{label}/{name}: main_device_set != 0")
                    for k in strict_zero_keys:
                        expect(intv(ev, k) == 0, f"{label}/{name}: {k}={ev.get(k)} != 0")
                else:
                    # Non-strict control group detects the original legacy calls and cleans up properly.
                    expect(intv(ev, "super_calls") == 1, f"{label}/{name}: control super_calls != 1")
                    expect(intv(ev, "iokit_calls") > 0, f"{label}/{name}: control iokit not detected")
                    expect(intv(ev, "vk_init_calls") == 1, f"{label}/{name}: control vk_init != 1")
                    expect(intv(ev, "dlopen_calls") > 0, f"{label}/{name}: control dlopen not detected")
                    expect(intv(ev, "main_device_set") == 0, f"{label}/{name}: dangling main_device_set")
                    expect(intv(ev, "after_cleanup_bus_dealloc_calls") == 0,
                           f"{label}/{name}: erroneous bus_dealloc")

            # Strict + legacy success double must still refuse cleanly
            res = run_case(binary, work, "strict_legacy_success_double", "single",
                           {"NVMTL_ENABLE": "1", "NVMTL_AIR_STRICT": "1", "P1A_VK_STUB": "ok"})
            results[label]["strict_legacy_success_double"] = res
            ev = res["evidence"]
            expect(res["rc"] == 0 and intv(ev, "init_nil") == 1, f"{label}/strict_legacy_success_double: not nil")
            for k in strict_zero_keys:
                expect(intv(ev, k) == 0, f"{label}/strict_legacy_success_double: {k}={ev.get(k)} != 0")

            # Lifecycle (duplicate create/release, strict refusal alongside live device, super_nil, vk_fail)
            res = run_case(binary, work, "lifecycle", "lifecycle",
                           {"NVMTL_ENABLE": "1", "P1A_VK_STUB": "ok"})
            results[label]["lifecycle"] = res
            expect(res["rc"] == 0 and res["lifecycle"].get("failures") == 0,
                   f"{label}/lifecycle failed: rc={res['rc']} {res['lifecycle']}")

            # Missing allow-list (non-strict)
            res = run_case(binary, work, "allow_missing", "allow_missing", {})
            results[label]["allow_missing"] = res
            ev = res["evidence"]
            expect(intv(ev, "init_nil") == 1 and intv(ev, "super_calls") == 1 and
                   intv(ev, "vk_init_calls") == 0 and intv(ev, "dlopen_calls") == 0 and
                   intv(ev, "bus_dealloc_calls") == 0,
                   f"{label}/allow_missing unexpected counts: {ev}")

            # Missing native dylib (strict)
            res = run_case(binary, work, "missing_dylib_strict", "missing_dylib",
                           {"NVMTL_ENABLE": "1", "NVMTL_AIR_STRICT": "1",
                            "NVMTL_AIR_NIR_DYLIB": str(work / "no-such.dylib")})
            results[label]["missing_dylib_strict"] = res
            ev = res["evidence"]
            expect(intv(ev, "init_nil") == 1, f"{label}/missing_dylib_strict: expected nil")
            for k in strict_zero_keys:
                expect(intv(ev, k) == 0, f"{label}/missing_dylib_strict: {k}={ev.get(k)} != 0")

        if args.json_out:
            outp = pathlib.Path(args.json_out)
            outp.parent.mkdir(parents=True, exist_ok=True)
            outp.write_text(json.dumps({"results": results, "failures": failures}, indent=1), encoding="utf-8")

        if failures:
            for f in failures:
                print(f"test_p1_prod_zerodep_driver: FAIL: {f}", file=sys.stderr)
            print(f"test_p1_prod_zerodep_driver: FAIL ({len(failures)} failure(s))", file=sys.stderr)
            return 1
        print("test_p1_prod_zerodep_driver: PASS (prod_zerodep + prod_zerodep_asan + legacy_cmp + legacy_cmp_asan)")
        return 0
    finally:
        if not args.keep:
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            print(f"  kept workspace: {tmp}")


if __name__ == "__main__":
    raise SystemExit(main())
