#!/usr/bin/env python3
"""Offline contract checks for conservative Metal capability reporting.

Compiles and runs the CPU-only capability contract against its fixture, checks
that the plugin selectors and RADV query paths are wired to it, and validates
the readback fixture. No Vulkan device, Metal device, plugin load or GPU work.
"""
import json
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEVICE = (ROOT / "src/nmplugin/NVMTLDevice.m").read_text()
VK = (ROOT / "src/nmplugin/nvmtl_vk.c").read_text()
CONTRACT = (ROOT / "src/nmplugin/nvmtl_capability_contract.h").read_text()
API_FIXTURE = ROOT / "tests/fixtures/metal_capability_api_cases.tsv"
READBACK_FIXTURE = ROOT / "tests/fixtures/metal_capability_readback.json"
CONTRACT_TEST = ROOT / "tests/test_nmplugin_capability_contract.c"
PROBE = ROOT / "tools/mtlprobe/capprobe.m"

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


def run_contract_test():
    with tempfile.TemporaryDirectory() as td:
        exe = Path(td) / "test_capability_contract"
        subprocess.run([
            "xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I" + str(ROOT / "src/nmplugin"), str(CONTRACT_TEST), "-o", str(exe),
        ], check=True, timeout=120)
        proc = subprocess.run([str(exe), str(API_FIXTURE)], check=True, timeout=60,
                              capture_output=True, text=True)
        return proc.stdout


def check_api_fixture():
    rows = [line.rstrip("\n").split("\t") for line in API_FIXTURE.read_text().splitlines()
            if line and not line.startswith("#")]
    check("API fixture has cases", len(rows) >= 15, f"{len(rows)} rows")
    check("API fixture rows have 16 fields", all(len(r) == 16 for r in rows))
    by_name = {r[0]: r for r in rows}
    check("API fixture exercises a RADV 16x mask the plugin cannot carry",
          by_name.get("radv_16_not_carried", [None] * 15 + [None])[10:12] == ["15", "0"])
    check("API fixture exercises vertex amplification count 2 refused",
          by_name.get("radv_full_count2_not_carried") is not None)
    check("API fixture exercises vertex amplification count 2 carried",
          by_name.get("radv_full_count2_carried") is not None)
    check("API fixture exercises a missing 32-bit float format",
          by_name.get("radv_f32_missing_rgba32f") is not None)
    check("API fixture exercises a missing 32-bit MSAA format",
          by_name.get("radv_msaa32_missing_one_format") is not None)


def check_contract_header():
    check("contract carries only sample counts 1/2/4/8",
          "NVMTL_CAP_SAMPLE_CARRIED" in CONTRACT and
          "NVMTL_CAP_SAMPLE_1 | NVMTL_CAP_SAMPLE_2 | NVMTL_CAP_SAMPLE_4 | NVMTL_CAP_SAMPLE_8" in CONTRACT)
    check("contract refuses counts above 8", "count > NVMTL_CAP_SAMPLE_8" in CONTRACT)
    for name in ("R32F", "RG32F", "RGBA32F", "R32U", "R32S",
                 "RG32U", "RG32S", "RGBA32U", "RGBA32S"):
        check(f"contract names format {name}", f"NVMTL_CAP_FMT_{name}" in CONTRACT)
    check("contract requires multiview and a carried encoder for vertex amplification",
          "s->vertex_amplification_carried && s->multiview" in CONTRACT)
    check("contract treats vertex amplification count 1 as the identity path",
          "if (count == 1) return 1;" in CONTRACT)


def check_device_selectors():
    check("supports32BitFloatFiltering is implemented",
          "- (BOOL)supports32BitFloatFiltering {" in DEVICE)
    check("supports32BitMSAA is implemented",
          "- (BOOL)supports32BitMSAA {" in DEVICE)
    check("supportsVertexAmplificationCount: is implemented",
          "- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count {" in DEVICE)
    bc = function_body(DEVICE, "- (BOOL)supportsBCTextureCompression {")
    check("supportsBCTextureCompression is queried, not hardcoded YES",
          "nvmtl_cap_supports_bc_texture_compression" in bc and "return YES;" not in bc)
    samples = function_body(DEVICE, "- (BOOL)nvmtlSampleCountOK:(NSUInteger)n {")
    check("supportsTextureSampleCount uses the contract", "nvmtl_cap_supports_texture_sample_count" in samples)
    check("supportsTextureSampleCount no longer answers from the raw RADV mask",
          "nvmtl_vk_pubcaps(&col, &dep" not in samples)
    f32 = function_body(DEVICE, "- (BOOL)supports32BitFloatFiltering {")
    check("supports32BitFloatFiltering uses the contract", "nvmtl_cap_supports_32bit_float_filtering" in f32)
    msaa = function_body(DEVICE, "- (BOOL)supports32BitMSAA {")
    check("supports32BitMSAA uses the contract", "nvmtl_cap_supports_32bit_msaa" in msaa)
    va = function_body(DEVICE, "- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count {")
    check("supportsVertexAmplificationCount uses the contract",
          "nvmtl_cap_supports_vertex_amplification_count" in va)


def check_radv_paths():
    check("RADV format properties are queried", "vkGetPhysicalDeviceFormatProperties" in VK)
    check("32-bit float filtering requires SAMPLED_IMAGE",
          "VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT" in VK)
    check("32-bit float filtering requires linear filtering",
          "VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT" in VK)
    for name in ("VK_FORMAT_R32_SFLOAT", "VK_FORMAT_R32G32_SFLOAT", "VK_FORMAT_R32G32B32A32_SFLOAT",
                 "VK_FORMAT_R32_UINT", "VK_FORMAT_R32_SINT", "VK_FORMAT_R32G32_UINT",
                 "VK_FORMAT_R32G32_SINT", "VK_FORMAT_R32G32B32A32_UINT", "VK_FORMAT_R32G32B32A32_SINT"):
        check(f"32-bit MSAA probe names {name}", name in VK)
    check("32-bit MSAA probe queries image format properties",
          "vkGetPhysicalDeviceImageFormatProperties" in VK)
    check("32-bit MSAA probe mirrors the colour-attachment + transfer + sampled usage",
          all(k in VK for k in ("VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT", "VK_IMAGE_USAGE_TRANSFER_SRC_BIT",
                                "VK_IMAGE_USAGE_TRANSFER_DST_BIT", "VK_IMAGE_USAGE_SAMPLED_BIT")))
    check("32-bit MSAA probe requires the carried 2/4/8 sample counts",
          "VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT" in VK)
    check("BC capability reads textureCompressionBC", "textureCompressionBC" in VK)
    check("vertex amplification reads Vulkan multiview", "q11.multiview" in VK)
    check("render passes never enable a multiview viewMask (count-1 stays one layer per draw)",
          "viewMask" not in VK)
    check("vertex amplification encoder path is reported as not carried",
          "out->vertex_amplification_carried = 0;" in VK)
    snapshot = function_body(VK, "int nvmtl_vk_capability_snapshot(")
    check("capability snapshot fails closed when Vulkan is down",
          "if (g_state != 1) return -1;" in snapshot)
    check("capability snapshot zeroes the output first", "memset(out, 0, sizeof *out);" in snapshot)


def check_readback_fixture():
    data = json.loads(READBACK_FIXTURE.read_text())
    check("readback fixture schema version", data.get("schema_version") == 1)
    check("readback fixture is explicitly not executed", data.get("executed") is False)
    check("readback fixture does not claim hardware acceptance", data.get("hardware_accepted") is False)
    ids = {c.get("id") for c in data.get("checks", [])}
    expected = {
        "msaa-4x-rgba8-clear-resolve",
        "float32-linear-filter-midpoint",
        "msaa-4x-rgba32float-resolve",
        "msaa-4x-r32uint-allocation",
        "bc1-constant-red-sample",
        "msaa-16x-refused",
        "vertex-amplification-count-2-two-slices",
        "vertex-amplification-count-1-identity",
        "vertex-amplification-count-2-pipeline-refused",
    }
    check("readback fixture names every contract", ids == expected, f"missing {expected - ids}, extra {ids - expected}")
    for case in data.get("checks", []):
        check(f"readback case {case.get('id')} has capability and readback",
              bool(case.get("capability")) and bool(case.get("readback")))
    remaining = data.get("live_checks_remaining", [])
    check("live readback checks remain listed", len(remaining) >= 5)
    check("vertex amplification live check is called out as blocked",
          any("Vertex amplification" in item for item in remaining))
    sixteen = next(c for c in data["checks"] if c["id"] == "msaa-16x-refused")
    check("readback fixture expects 16x texture creation to fail",
          sixteen["readback"].get("expected") is False)
    va1 = next(c for c in data["checks"] if c["id"] == "vertex-amplification-count-1-identity")
    check("readback fixture expects count-1 amplification to answer YES",
          va1.get("expected_api") is True)
    va1p = va1.get("pipeline", {})
    preclear = va1p.get("target_preclear", {})
    draw = va1p.get("draw", {})
    check("count-1 fixture preclears a layered target (both slices red)",
          preclear.get("render_target_array_length") == va1p.get("array_length") == 2)
    check("count-1 fixture draws with a load pass, not a clear pass",
          draw.get("load_action") == "load")
    va2 = next(c for c in data["checks"] if c["id"] == "vertex-amplification-count-2-pipeline-refused")
    check("readback fixture expects count-2 pipeline creation to fail",
          va2["readback"].get("expected") is False and va2["readback"].get("type") == "pipeline_created")


def check_pipeline_refusal():
    probe = PROBE.read_text()
    body = function_body(DEVICE, "- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)err {")
    check("pipeline builder reads maxVertexAmplificationCount",
          "maxVertexAmplificationCount" in body)
    check("pipeline builder refuses an unsupported amplification count",
          "REFUSED - maxVertexAmplificationCount" in body)
    check("pipeline refusal names the missing encoder path",
          "setVertexAmplificationCount:viewMappings:" in body)
    check("pipeline refusal happens before Vulkan init",
          body.index("maxVertexAmplificationCount") < body.index("nvmtl_vk_init()"))
    check("probe measures the count-1 identity path",
          "checkAmplificationCount1" in probe and "vertex-amplification-count-1-identity" in probe)
    check("probe measures the count-2 pipeline refusal independently of the selector",
          "checkAmplificationCount2Refused" in probe and "vertex-amplification-count-2-pipeline-refused" in probe)


def simulate_layered_identity(array_length, preclear_layers, draw_load_action, draw_layers, draw_layer=0):
    """Model load-op scope on a layered attachment view.

    A clear load covers every layer of the attachment view; a load keeps what is
    there; a draw reaches only the layer the shader selects (0 by default).
    """
    red, green = (255, 0, 0, 255), (0, 255, 0, 255)
    slices = [None] * array_length
    for i in range(min(preclear_layers, array_length)):
        slices[i] = red
    if draw_load_action == "clear":
        for i in range(min(draw_layers, array_length)):
            slices[i] = green
    slices[draw_layer] = green
    return slices


def check_amplification_identity_path():
    probe = PROBE.read_text()
    body = function_body(probe, "static int checkAmplificationCount1(")
    dc = function_body(probe, "static int drawConstant(")
    draw_calls = [line for line in body.splitlines() if "drawConstant(" in line]
    check("count-1 probe has exactly one constant draw", len(draw_calls) == 1)
    call = draw_calls[0] if draw_calls else ""
    check("count-1 preclear sets renderTargetArrayLength (clears every slice)",
          "rp.renderTargetArrayLength = target.arrayLength;" in body)
    check("count-1 draw passes MTLLoadActionLoad (does not clear slice 1 green)",
          "MTLLoadActionLoad" in call and "MTLLoadActionClear" not in call)
    check("drawConstant applies the caller's load action",
          "rp.colorAttachments[0].loadAction = loadAction;" in dc)
    check("drawConstant still makes array draws layered",
          "rp.renderTargetArrayLength = target.arrayLength;" in dc)
    # The old sequence: a one-slice red preclear, then a clear-load green draw
    # over both layers. That is what read 0,255,0,255 from both slices live.
    old = simulate_layered_identity(2, preclear_layers=1, draw_load_action="clear", draw_layers=2)
    check("pre-fix sequence reproduces both slices green (root cause)",
          old == [(0, 255, 0, 255), (0, 255, 0, 255)], str(old))
    # The fixed sequence: clear both slices red, then load and draw slice 0.
    new = simulate_layered_identity(2, preclear_layers=2, draw_load_action="load", draw_layers=2)
    check("fixed sequence reads slice 0 green and slice 1 red",
          new == [(0, 255, 0, 255), (255, 0, 0, 255)], str(new))


def main():
    check("capability contract test source exists", CONTRACT_TEST.is_file())
    check("probe source exists", PROBE.is_file())
    stdout = run_contract_test()
    check("compiled contract test passes its fixture", "0 failed" in stdout, stdout.strip()[-200:])
    check_api_fixture()
    check_contract_header()
    check_device_selectors()
    check_radv_paths()
    check_pipeline_refusal()
    check_amplification_identity_path()
    check_readback_fixture()
    subprocess.run([
        "xcrun", "clang", "-fobjc-arc", "-Wall", "-Wextra", "-Werror",
        "-fsyntax-only", str(PROBE),
    ], check=True, timeout=120)
    check("probe compiles under -Werror (syntax only)", True)
    print(f"{sum(CHECKS)}/{len(CHECKS)} checks passed")
    return 0 if all(CHECKS) else 1


if __name__ == "__main__":
    raise SystemExit(main())