#!/usr/bin/env python3
"""Offline Item #37 checks for packed YCbCr 4:2:2.

Compiles and runs the CPU-only packed-422 fixtures, then audits the production
plugin:

  * nvmtl_pixfmt() must not map MTLPixelFormatGBGR422/BGRG422 to anything the
    plugin cannot make. On the live 780M RADV reports no 4:2:2 image features,
    so the correct answer today is the refusal (-1); if cases are ever added
    they must carry the exact VkFormat and 2 bytes per pixel from the contract.
  * copyIOSurfaceSharedTextureProperties: must keep refusing the packed
    formats before it builds an IOSurface dictionary.
  * the IOSurface path must keep using the plane row/element queries the
    offset fixture models.

No Vulkan device, Metal device, plugin load or GPU work is performed.
"""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEVICE = (ROOT / "src/nmplugin/NVMTLDevice.m").read_text()
OBJECTS = (ROOT / "src/nmplugin/NVMTLObjects.m").read_text()
CONTRACT = (ROOT / "src/nmplugin/nvmtl_packed_yuv422.h").read_text()
FIXTURE = ROOT / "tests/fixtures/packed_yuv422_support.tsv"
TEST_C = ROOT / "tests/test_nmplugin_packed_yuv422.c"
PRESENT_COPY = (ROOT / "docs/BUILD34-PRESENT-COPY.md").read_text()

VK_GBGR422 = "1000156000"
VK_BGRG422 = "1000156001"

CHECKS = []


def check(name, condition, detail=""):
    CHECKS.append(bool(condition))
    print(("ok   " if condition else "FAIL ") + name + ((" — " + detail) if detail and not condition else ""))


def function_body(text, signature):
    start = text.index(signature)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def run_fixture():
    with tempfile.TemporaryDirectory() as td:
        exe = Path(td) / "test_packed_yuv422"
        subprocess.run([
            "xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I" + str(ROOT / "src/nmplugin"), str(TEST_C), "-o", str(exe),
        ], check=True, timeout=120)
        proc = subprocess.run([str(exe), str(FIXTURE)], check=True, timeout=60,
                              capture_output=True, text=True)
        return proc.stdout


def probe_production_pixfmt():
    """Compile the real nvmtl_pixfmt() with the SDK enum and ask it for 240/241."""
    src = DEVICE
    body = function_body(src, "static int nvmtl_pixfmt(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8)")
    public = function_body(src, "int nvmtl_pixfmt_public(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8)")
    program = (
        "#import <Metal/MTLPixelFormat.h>\n"
        "#include <stdio.h>\n"
        "#include <string.h>\n"
        "static void nvlog(const char *f, ...) { (void)f; }\n"
        + body + "\n" + public + "\n"
        "int main(void) {\n"
        "  uint32_t vk = 0, bpp = 0; int a8 = 0;\n"
        "  int r0 = nvmtl_pixfmt_public((MTLPixelFormat)240, &vk, &bpp, &a8);\n"
        "  printf(\"240 %d %u %u %d\\n\", r0, vk, bpp, a8);\n"
        "  vk = bpp = 0; a8 = 0;\n"
        "  int r1 = nvmtl_pixfmt_public((MTLPixelFormat)241, &vk, &bpp, &a8);\n"
        "  printf(\"241 %d %u %u %d\\n\", r1, vk, bpp, a8);\n"
        "  return 0;\n"
        "}\n"
    )
    sdk = subprocess.run(["xcrun", "--show-sdk-path"], check=True,
                         capture_output=True, text=True).stdout.strip()
    with tempfile.TemporaryDirectory() as td:
        src_path = Path(td) / "pixfmt_probe.m"
        src_path.write_text(program)
        exe = Path(td) / "pixfmt_probe"
        subprocess.run([
            "xcrun", "clang", "-x", "objective-c", "-fobjc-arc", "-O0", "-w",
            "-isysroot", sdk, str(src_path), "-framework", "Foundation", "-o", str(exe),
        ], check=True, timeout=120)
        out = subprocess.run([str(exe)], check=True, timeout=30, capture_output=True, text=True).stdout
    rows = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 5:
            rows[int(parts[0])] = tuple(int(p) for p in parts[1:])
    return rows


def check_contract():
    check("contract names Metal 240/241", "240u" in CONTRACT and "241u" in CONTRACT)
    check("contract names Vulkan G8B8G8R8_422_UNORM", VK_GBGR422 in CONTRACT)
    check("contract names Vulkan B8G8R8G8_422_UNORM", VK_BGRG422 in CONTRACT)
    check("contract keeps bytes per pixel (2) and per element (4) apart",
          "bytes_per_pixel" in CONTRACT and "bytes_per_element" in CONTRACT and
          "NOT 2" in CONTRACT)
    check("contract fixes the YUY2 lane order", "NVMTL_PACKED422_Y0, NVMTL_PACKED422_CB, NVMTL_PACKED422_Y1, NVMTL_PACKED422_CR" in CONTRACT)
    check("contract fixes the UYVY lane order", "NVMTL_PACKED422_CB, NVMTL_PACKED422_Y0, NVMTL_PACKED422_CR, NVMTL_PACKED422_Y1" in CONTRACT)
    check("contract documents the (Cr, Y, Cb, 1) sample", "(Cr, Y, Cb, 1)" in CONTRACT)
    check("contract gates a direct image on sampled + both transfers",
          "NVMTL_PACKED422_VKFEATURE_ALIAS_REQUIRED" in CONTRACT and
          "SAMPLED_IMAGE" in CONTRACT and "TRANSFER_SRC" in CONTRACT and "TRANSFER_DST" in CONTRACT)


def check_fixture_data():
    rows = [line.rstrip("\n").split("\t") for line in FIXTURE.read_text().splitlines()
            if line and not line.startswith("#")]
    check("support fixture has cases", len(rows) >= 8, f"{len(rows)} rows")
    check("support fixture rows have 10 fields", all(len(r) == 10 for r in rows))
    by_name = {r[0]: r for r in rows}
    live = [by_name.get("live_radv_780m_gbgr422"), by_name.get("live_radv_780m_bgrg422")]
    check("fixture records the live 780M zero-feature result",
          all(r and r[5] == "0x00000000" and r[6] == "0x00000000" and r[9] == "0" for r in live))
    gen = [by_name.get("generic_profile_gbgr422"), by_name.get("generic_profile_bgrg422")]
    check("fixture records the generic supporting profile branch",
          all(r and r[7] == "1" and r[8] == "1" and r[9] == "1" for r in gen))
    check("fixture exercises a missing transfer bit",
          any(r[7] == "0" or r[8] == "0" for r in rows if r[0].startswith("linear_") or r[0].startswith("optimal_")))


def pixfmt_case(body, name):
    m = re.search(r"case MTLPixelFormat" + name + r":\s*(.*?)(?=\n\s*case |\n\s*default:)", body, re.S)
    return m.group(1) if m else None


def live_features_are_zero():
    found = 0
    for line in FIXTURE.read_text().splitlines():
        if line.startswith("live_radv_780m_"):
            found += 1
            fields = line.split("\t")
            if len(fields) < 7 or fields[5] != "0x00000000" or fields[6] != "0x00000000":
                return False
    return found == 2


def check_pixfmt_sources():
    body = function_body(DEVICE, "static int nvmtl_pixfmt(MTLPixelFormat f, uint32_t *vk, uint32_t *bpp, int *a8)")
    cases = {"GBGR422": pixfmt_case(body, "GBGR422"), "BGRG422": pixfmt_case(body, "BGRG422")}
    mapped = [name for name, case in cases.items() if case is not None]
    zero = live_features_are_zero()

    check("support fixture still says the live features are zero", zero)
    if zero:
        check("nvmtl_pixfmt does not map packed 422 while the live stack cannot make it",
              not mapped)
    for name, want_vk in (("GBGR422", VK_GBGR422), ("BGRG422", VK_BGRG422)):
        case = cases[name]
        if case is None:
            continue
        vk = re.search(r"\*vk\s*=\s*(\d+)", case)
        bpp = re.search(r"\*bpp\s*=\s*(\d+)", case)
        check(f"a future GBGR422 case carries the contract VkFormat" if name == "GBGR422"
              else "a future BGRG422 case carries the contract VkFormat",
              vk is not None and vk.group(1) == want_vk, str(vk and vk.group(1)))
        check(f"a future {name} case carries 2 bytes per pixel",
              bpp is not None and bpp.group(1) == "2", str(bpp and bpp.group(1)))
    check("nvmtl_pixfmt still ends in the refusal", "return -1;" in body)
    check("packed formats are named in the refusal log", "packed YUV" in body)
    return mapped


def check_production_probe(mapped):
    rows = probe_production_pixfmt()
    check("production nvmtl_pixfmt probe ran", set(rows) == {240, 241}, str(rows))
    for fmt, name in ((240, "GBGR422"), (241, "BGRG422")):
        got = rows.get(fmt)
        if name in mapped:
            check(f"nvmtl_pixfmt({fmt}) maps today and the probe agrees",
                  got is not None and got[0] == 0, str(got))
        else:
            check(f"nvmtl_pixfmt({fmt}) refuses today (live RADV has no 4:2:2 features)",
                  got is not None and got[0] == -1, str(got))


def check_copyiosurface_guard():
    body = function_body(
        DEVICE, "- (NSMutableDictionary *)copyIOSurfaceSharedTextureProperties:(MTLTextureDescriptor *)d {")
    check("copyIOSurfaceSharedTextureProperties refuses 130..249 before building a dictionary",
          re.search(r"f\s*>=\s*130\s*&&\s*f\s*<\s*250", body) is not None)
    check("the packed formats are covered by that range", 130 <= 240 < 250 and 130 <= 241 < 250)
    check("copyIOSurfaceSharedTextureProperties still consults nvmtl_pixfmt after the range",
          "nvmtl_pixfmt(" in body)


def check_surface_path():
    check("IOSurface rows come from IOSurfaceGetBytesPerRowOfPlane",
          "IOSurfaceGetBytesPerRowOfPlane" in OBJECTS)
    check("IOSurface plane base comes from IOSurfaceGetBaseAddressOfPlane",
          "IOSurfaceGetBaseAddressOfPlane" in OBJECTS)
    check("the element query is present but is not used as bytes per pixel",
          "IOSurfaceGetBytesPerElementOfPlane" in OBJECTS and "_i.w * _i.bpp" in OBJECTS)
    check("the copyability guard checks the allocation, not just the row",
          "IOSurfaceGetAllocSize" in OBJECTS and "inAlloc" in OBJECTS)


def check_live_evidence():
    check("BUILD34-PRESENT-COPY.md still records the live 4:2:2 measurement",
          "linear=0x00000000" in PRESENT_COPY and "optimal=0x00000000" in PRESENT_COPY)
    check("the live note names both packed formats",
          "G8B8G8R8_422_UNORM" in PRESENT_COPY and "B8G8R8G8_422_UNORM" in PRESENT_COPY)


def main():
    print(run_fixture().rstrip())
    check_contract()
    check_fixture_data()
    mapped = check_pixfmt_sources()
    check_production_probe(mapped)
    check_copyiosurface_guard()
    check_surface_path()
    check_live_evidence()
    failed = CHECKS.count(False)
    print(f"packed 4:2:2 audit: {len(CHECKS) - failed} ok, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())