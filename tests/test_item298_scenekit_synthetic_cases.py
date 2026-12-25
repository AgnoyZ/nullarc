#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 298 offline contract: CPU-only synthetic SceneKit 1x cases 1B-1E.

Pins the CPU-only model coverage added to tests/test_native_render_g2_runtime.c without any
runtime behavior or gate change:
  - 1A control, 1B Private offset 0, 1C Private aligned/misaligned offsets, 1D Managed-only
    VBO/IBO offsets/storage, and 1E Managed+Private combined gating/4x MSAA/2DArray-layer;
  - every synthetic numeric value is marked synthetic (not a live SceneKit measurement);
  - indexed IBO shape/offset/storage rows and 2D-array layer fail-closed/T# behavior;
  - frozen default-OFF exact-"1" gates, fail-closed 4x MSAA (0x400/0x800), kKextBuild=36;
  - Makefile / offline-CI wiring and documentation.

No GPU, hardware, live-state read/write, deployment or reboot claim is made here.
"""
from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8")


def main() -> int:
    failures: list[str] = []

    test_c = read("tests/test_native_render_g2_runtime.c")
    rt_c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    pm_h = read("src/nmplugin/nvmtl_g2_private_mirror.h")
    mm_h = read("src/nmplugin/nvmtl_g2_managed_mirror.h")
    loader_c = read("src/nmplugin/nvmtl_air_nir_loader.c")
    tables = read("src/phxbringup/v2/PhxV2Tables.h")
    probe = read("tools/metal_native_render_g2_probe.m")
    scn_probe = read("tools/metal_realapp_scenekit_probe.m")
    doc = read("docs/item298-scenekit-synthetic-cases.md")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")

    # --- C model coverage: 1A control and synthetic 1B-1E cases ---
    for tok in (
        "ITEM298_SCN_VS0_SIZE   39200ull",
        "ITEM298_SCN_VS1_SIZE   13824ull",
        "ITEM298_SCN_VS18_SIZE  37632ull",
        "ITEM298_SCN_PS0_SIZE   256ull",
        "ITEM298_SCN_PS3_SIZE   262144ull",
        "ITEM298_SCN_IBO_SIZE   8712ull",
        "synthetic SceneKit-shaped model value",
        "not a live-scene measurement",
        "test_item298_scenekit_synthetic_cases_1b_1e",
        "Item298: Private/Managed gates remain exact-'1' default-OFF selectors",
        "Item298 case 1A synthetic control",
        "Item298 case 1B synthetic",
        "Item298 case 1C synthetic",
        "Item298 case 1D synthetic",
        "Item298 case 1E synthetic",
        "ibo_flag_managed",
        "o.ibo_managed_mirror = &vmi",
        "item298_bind_private_ps3",
        "item298_bind_managed_vs",
        "item298_init_pmirror",
        "item298_init_mmirror",
    ):
        if tok not in test_c:
            failures.append(f"runtime model test missing Item 298 token: {tok!r}")
    if "test_item298_scenekit_synthetic_cases_1b_1e();" not in test_c:
        failures.append("runtime model test main does not invoke the Item 298 synthetic cases")

    # Exact synthetic rows / fail-closed reasons for offsets, storage, gates, IBO and 2DArray.
    for tok in (
        "stage=vs slot=0 metal_index=0 offset=0 size=39200 storage=managed state=live",
        "stage=vs slot=1 metal_index=1 offset=0 size=13824 storage=managed state=live",
        "stage=vs slot=none metal_index=18 offset=256 size=37632 storage=managed state=undeclared",
        "stage=ps slot=3 metal_index=3 offset=%llu size=262144 storage=private state=live",
        "stage=ibo offset=16 size=8712 storage=shared state=indexed",
        "stage=ibo offset=%llu size=8712 storage=managed state=indexed",
        "PS buffer binding lacks valid aligned native VMID B backing",
        "private slot=3; G2 private mirror absent",
        "PS private buffer mirror refused: va_align16 (slot=3 offset=%llu size=262144)",
        "VS managed buffer mirror refused: va_align16 (slot=1 offset=4 size=13824)",
        "index managed buffer mirror refused: va_align16 (offset=%llu size=8712)",
        "index buffer managed binding lacks valid aligned native VMID B backing",
        "index buffer lacks native VMID B backing",
        "NVMTL_G2_PMIRROR_STATE_DESYNC",
        "NVMTL_G2_MMIRROR_ERR_VA_ALIGN16",
        "4x MSAA without resolve stays fail-closed (0x400) with mirrors CLEAN",
        "4x MSAA resolve stays fail-closed (0x800) with mirrors CLEAN",
        "NVMTL_G2_FB_UNSUPPORTED_MSAA",
        "NVMTL_G2_FB_UNSUPPORTED_RESOLVE",
        "default-OFF GFX_TEX_EXT keeps a live 3-layer 2DArray fail-closed",
        "GFX_TEX_EXT=1 encodes live 2DArray T# TYPE=13 IMG_FMT=63 depth=2",
        "tex={slot=0 type=3 mips=1 array=3 samples=1 format=125}",
        "bound unused 3-layer 2DArray records a deferred shape rejection",
        "combined Managed VBO/IBO + Private PS encodes one draw; unused 2DArray inert",
    ):
        if tok not in test_c:
            failures.append(f"runtime model test missing Item 298 assertion token: {tok!r}")

    # The offset matrices must contain the Item 275 §6 aligned/misaligned values explicitly.
    for tok in (
        "0ull, 16ull, 256ull, 4096ull, ITEM298_SCN_PS3_SIZE - 16ull",
        "4ull, 8ull, 12ull, ITEM298_SCN_PS3_SIZE - 4ull",
        "static const uint64_t ibo_valid[] = { 0ull, 16ull, 256ull, 4096ull };",
        "static const uint64_t bad_ibo[] = { 4ull, 8ull, 12ull };",
    ):
        if tok not in test_c:
            failures.append(f"runtime model test missing synthetic offset matrix token: {tok!r}")

    # --- Frozen gate / invariant policy ---
    m = re.search(r"kKextBuild\s*=\s*(\d+)", tables)
    if not m or m.group(1) != "36":
        failures.append("kKextBuild must remain 36")
    if "return (env && env[0] == '1' && env[1] == '\\0') ? 1 : 0;" not in pm_h:
        failures.append("NVMTL_RENDER_G2_PRIVATE_BUF exact-'1' selection missing")
    if "return (env && env[0] == '1' && env[1] == '\\0') ? 1 : 0;" not in mm_h:
        failures.append("NVMTL_RENDER_G2_MANAGED_BUF exact-'1' selection missing")
    for tok in (
        "gfx_tex_ext_env[0] == '1' && gfx_tex_ext_env[1] == '\\0'",
        "return nvmtl_air_nir_gfx_tex_ext_selected(getenv(NVMTL_AIR_NIR_ENV_GFX_TEX_EXT)) ||",
    ):
        if tok not in loader_c:
            failures.append(f"GFX_TEX_EXT exact-1 default-OFF invariant missing: {tok}")
    for tok in (
        "opts.wave_size = 32u;",
        "resolve action requires 4x MSAA source",
        "wants_resolve ? NVMTL_G2_FB_UNSUPPORTED_RESOLVE : NVMTL_G2_FB_UNSUPPORTED_MSAA",
    ):
        if tok not in rt_c:
            failures.append(f"4x MSAA / Wave32 invariant missing: {tok}")
    if "NVMTL_G2_CAP_DIAG_COUNT                        37u" not in rt_h:
        failures.append("capture diagnostic bit count changed (must stay 37)")
    if "NVMTL_G2_FB_REASON_COUNT = 13" not in rt_h:
        failures.append("G2 fallback bucket count changed (must stay 13)")
    for tok in ("NVMTL_COMPUTE_P3", "nvmtl_vk_native_p3_optin_process"):
        if tok in rt_c:
            failures.append(f"g2_runtime.c must not consult compute P3 gate: {tok}")

    # --- Probe contracts stay offline-only and 4x MSAA fail-closed; no live 1B-1E scene added ---
    if "MTLStorageModeManaged" in probe:
        failures.append("synthetic G2 probe unexpectedly gained a Managed buffer path; update this contract")
    if "newBufferWithLength:len options:MTLResourceStorageModeShared" not in probe:
        failures.append("synthetic G2 probe shared-buffer allocator token missing")
    if "alloc_private_buffer" in probe or "alloc_managed_buffer" in probe:
        failures.append("synthetic G2 probe unexpectedly gained Private/Managed buffer scenes; update this contract")
    for tok in (
        "SCNP_G2_FB_UNSUPPORTED_MSAA    (1ull << 10) /* 0x400 */",
        "SCNP_G2_FB_UNSUPPORTED_RESOLVE (1ull << 11) /* 0x800 */",
        'SCN_CHECK(scn_classify_msaa_refusal(4u, 0) == SCNP_G2_FB_UNSUPPORTED_MSAA, "4x MSAA classifies 0x400");',
        'SCN_CHECK(scn_classify_msaa_refusal(4u, 1) == SCNP_G2_FB_UNSUPPORTED_RESOLVE, "4x MSAA resolve classifies 0x800");',
        "msaa4x_policy=fail_closed_0x400 RADV_fallback",
    ):
        if tok not in scn_probe:
            failures.append(f"SceneKit probe lost 4x MSAA fail-closed contract token: {tok!r}")

    # --- Wiring: Makefile target + check-wave18c + offline CI suite ---
    if "test-item298-scenekit-synthetic-cases:" not in makefile:
        failures.append("Makefile missing test-item298-scenekit-synthetic-cases target")
    if "tests/test_item298_scenekit_synthetic_cases.py" not in makefile:
        failures.append("Makefile target does not run tests/test_item298_scenekit_synthetic_cases.py")
    check_recipe_tail = makefile.split("check-wave18c:", 1)[-1].split("\n", 1)[0]
    if "test-item298-scenekit-synthetic-cases" not in check_recipe_tail:
        failures.append("check-wave18c does not include test-item298-scenekit-synthetic-cases")
    if "item298-scenekit-synthetic-cases" not in ci:
        failures.append("tools/nullarc_offline_ci.py missing item298 suite entry")

    # --- Documentation contract ---
    for tok in (
        "Item 298",
        "7168871949649eba4dc70c42b12b9c76d371356d",
        "PR #258",
        "offline",
        "synthetic",
        "not a live-scene measurement",
        "1A",
        "1B",
        "1C",
        "1D",
        "1E",
        "262144",
        "39200",
        "13824",
        "37632",
        "8712",
        "va_align16",
        "16-byte",
        "state=indexed",
        "state=undeclared",
        "2DArray",
        "depth=2",
        "pixel",
        "NVMTL_RENDER_G2_PRIVATE_BUF",
        "NVMTL_RENDER_G2_MANAGED_BUF",
        "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
        "4x MSAA",
        "0x400",
        "0x800",
        "kKextBuild=36",
        "docs/item275-private-buffer-g2-safety-audit.md",
        "docs/item296-next-scenekit-blocker-audit.md",
        "No SceneKit hardware success claim",
        "Remaining / not claimed",
        "exact evidence-backed gaps",
    ):
        if tok not in doc:
            failures.append(f"docs/item298-scenekit-synthetic-cases.md missing {tok!r}")

    # --- Privacy: synthetic model must not embed host paths or secret material ---
    for name, text in (("runtime model test", test_c), ("docs/item298...md", doc)):
        for bad in ("/Users/", "/Volumes/", "{{SECRET_"):
            if bad in text:
                failures.append(f"{name} contains disallowed privacy token {bad!r}")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_item298_scenekit_synthetic_cases: OK (CPU-only synthetic SceneKit 1x 1A-1E model coverage, "
          "Private/Managed offsets and gates, indexed IBO rows, 2DArray layer gate, fail-closed 4x MSAA, "
          "frozen gates/kKextBuild=36, wiring; strictly offline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
