#!/usr/bin/env python3
from __future__ import annotations
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent

def main() -> int:
    with tempfile.TemporaryDirectory(prefix="p2d-fc-cache-") as tmp:
        binary = pathlib.Path(tmp) / "test_p2d"
        sources = [
            "tests/test_p2d_fc_cache_render_closure.c",
            "src/nmplugin/nvmtl_air_nir_isa_cache.c",
            "src/nmplugin/nvmtl_native_isa_cache.c",
            "src/nmplugin/nvmtl_pm4_compute.c",
            "src/nmplugin/nvmtl_air_nir_fc_encode.c",
            "src/nmplugin/nvmtl_air_nir_loader.c",
            "src/nmplugin/nvmtl_air_nir_gfx_layout.c",
            "src/nmplugin/nvmtl_air_strict_compile.c",
            "src/nmplugin/nvmtl_air_loader_strict.c",
            "src/nmplugin/nvmtl_air_gateway.c",
            "src/nmplugin/nvmtl_air_decode.c",
            "src/nmplugin/nvmtl_air_render_capture.c",
            "src/nmplugin/nvmtl_pm4_gfx11_render.c",
            "src/nmplugin/nvmtl_pm4_gfx11_tex.c",
            "src/nmplugin/nvmtl_native_render_g1_plan.c",
            "src/nmplugin/nvmtl_native_render_g1_exec.c",
        ]
        variants = [
            ["-O2"],
            ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
        ]
        for index, variant in enumerate(variants):
            cmd = ["cc", "-std=c11", *variant, "-Wall", "-Wextra", "-Werror",
                   "-DNVMTL_NATIVE_ISA_CACHE_EXTERNAL", "-DNVMTL_AIR_NIR_ISA_CACHE_EXTERNAL",
                   "-DNVMTL_AIR_NIR_FC_ENCODE_EXTERNAL", "-DNVMTL_AIR_NIR_GFX_LAYOUT_EXTERNAL",
                   "-Isrc/nmplugin", *sources, "-pthread", "-o", str(binary)]
            built = subprocess.run(cmd, cwd=ROOT, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            if built.returncode:
                print(built.stdout)
                return built.returncode
            env = dict(__import__("os").environ)
            env["ASAN_OPTIONS"] = "detect_leaks=0"
            run = subprocess.run([str(binary)], cwd=ROOT, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            print(run.stdout, end="")
            if run.returncode:
                print(run.stdout)
                print(f"p2d variant {index} exited {run.returncode}")
                return run.returncode
        return 0

if __name__ == "__main__":
    raise SystemExit(main())
