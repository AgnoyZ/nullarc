#!/usr/bin/env python3
import pathlib
import subprocess
import tempfile
import os

ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = ROOT / "src" / "nmplugin"
TEST = ROOT / "tests" / "test_p3a_multipass_mixed_cb.c"

COMPANIONS = ["nvmtl_native_render_multipass.c", "nvmtl_native_render_g2_runtime.c", "nvmtl_native_render_g2.c", "nvmtl_pm4_gfx11_render_ext.c", "nvmtl_native_render_g1_runtime.c", "nvmtl_native_iosurface_vmidb.c", "nvmtl_native_render_g1_plan.c", "nvmtl_native_render_g1_exec.c", "nvmtl_native_render_shadow_diff.c", "nvmtl_air_nir_loader.c", "nvmtl_pm4_gfx11_render.c", "nvmtl_pm4_gfx11_tex.c", "nvmtl_pm4_compute.c"]
COMPANIONS += ["nvmtl_g2_pipeline_shape.c", "nvmtl_g2_backend_ops.c", "nvmtl_g2_runtime_adapter.c", "nvmtl_g2_shape_fb_map.c"]

def run(flags):
    with tempfile.TemporaryDirectory() as td:
        out = pathlib.Path(td) / "p3a"
        cmd = ["clang", *flags, "-Isrc/nmplugin", str(TEST)]
        cmd += [str(SRC / x) for x in COMPANIONS] + ["-lm", "-o", str(out)]
        subprocess.run(cmd, cwd=ROOT, check=True)
        subprocess.run([str(out)], cwd=ROOT, check=True, env={**os.environ, "ASAN_OPTIONS":"detect_leaks=0"})

def main():
    run(["-std=c11", "-O2", "-Wall", "-Wextra", "-Werror"])
    run(["-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
         "-fsanitize=address,undefined", "-fno-sanitize-recover=all"])
    print("p3a multipass mixed command-buffer syntax checks passed")

if __name__ == "__main__":
    main()
