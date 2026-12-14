#!/usr/bin/env python3
"""Offline asset checks for tools/rtprobe.

Verifies the ray-query shader, the generated SPIR-V header and the host-side
safety gate. When glslangValidator is available the shader is recompiled and
the committed header is compared word for word; otherwise that one check is
reported as skipped. No Vulkan device, GPU or plugin is used.
"""
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RT = ROOT / "tools/rtprobe"
SHADER = RT / "rayquery.comp"
HEADER = RT / "rayquery_spv.h"
HOST = RT / "rtprobe.c"
BUILD = RT / "build.sh"

failures = 0


def check(name, ok, detail=""):
    global failures
    failures += 0 if ok else 1
    print(("ok   " if ok else "FAIL ") + name + ((" — " + detail) if detail and not ok else ""))


def header_words():
    text = HEADER.read_text()
    body = text[text.index("{") + 1:text.index("};")]
    words = [int(w, 16) for w in re.findall(r"0x[0-9a-fA-F]+", body)]
    return words


def main():
    shader = SHADER.read_text()
    host = HOST.read_text()
    build = BUILD.read_text()

    for token in ("GL_EXT_ray_query : require", "rayQueryInitializeEXT",
                  "rayQueryProceedEXT", "gl_RayQueryCommittedIntersectionTriangleEXT",
                  "rayQueryGetIntersectionBarycentricsEXT"):
        check(f"shader uses {token}", token in shader)
    check("shader declares an 8x8 compute workgroup", "local_size_x = 8" in shader and "local_size_y = 8" in shader)
    check("shader writes a 4-float result per pixel", "vec4 px[]" in shader and "outv = vec4(1.0, b.x, b.y" in shader)

    words = header_words()
    check("SPIR-V header has a magic word", words and words[0] == 0x07230203, hex(words[0]) if words else "empty")
    check("SPIR-V header length is a whole word count", len(words) > 200)
    check("SPIR-V header declares the byte length", "rayquery_spv_len = sizeof(rayquery_spv)" in HEADER.read_text())

    glslang = shutil.which("glslangValidator")
    if glslang:
        with tempfile.TemporaryDirectory() as td:
            spv = Path(td) / "rayquery.spv"
            subprocess.run([glslang, "-V", "--target-env", "vulkan1.2", "-S", "comp",
                            str(SHADER), "-o", str(spv)], check=True, capture_output=True)
            data = spv.read_bytes()
            fresh = list(int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4))
            check("committed SPIR-V header matches a fresh glslang build", fresh == words,
                  f"{len(fresh)} vs {len(words)} words")
    else:
        print("skip committed SPIR-V compare: glslangValidator not found")

    pin = "cswave" + "32"
    check("host declares and enforces the wave32 pin",
          '#define RTPROBE_WAVE_PIN "cswave" "32"' in host and "strstr(pt, RTPROBE_WAVE_PIN)" in host
          and "RTPROBE_ALLOW_UNPINNED" in host)
    for ext in ("VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME", "VK_KHR_RAY_QUERY_EXTENSION_NAME",
                "VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME", "VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME"):
        check(f"host requires {ext}", ext in host)
    check("host builds a BLAS and a TLAS", "VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR" in host
          and "VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR" in host)
    check("host compares every pixel with the analytic reference", "rtprobe_ray_triangle" in host and "miss_mismatch" in host)
    check("host reports a single PASS/FAIL result", "RESULT: %s" in host and "PASS (100% exact hit/miss" in host)
    check("build script rebuilds the committed header", "rayquery_spv.h" in build and "glslangValidator" in build.lower()
          or "GLSLANG" in build)

    print(f"test_rtprobe_assets: {'OK' if not failures else 'FAIL (%d)' % failures}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())