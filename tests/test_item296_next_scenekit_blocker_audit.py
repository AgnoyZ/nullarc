#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 NullArc Contributors
"""Item 296 offline contract: post-Item-295 SceneKit 1x blocker audit and staged capture-only plan.

Pins the audit's source-backed findings without any runtime behavior change:
  - the Item 294/295 bounded VS/PS/IBO diagnostic contract and exact-"1" default-OFF log gate remain intact;
  - a synthetic SceneKit commonprofile-shaped pass emits complete, nontruncated rows in the CPU-only model
    test (tests/test_native_render_g2_runtime.c);
  - the synthetic G2 probe still binds only Shared buffers at offset 0 (scenes 1B-1E are the documented
    offline prerequisite after the missing capture-only runtime evidence);
  - all frozen gates/invariants stay default-OFF / fail-closed with kKextBuild=36 and 4x MSAA rejection.

No GPU, hardware, live-state, deployment or reboot claim is made here.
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

    rt_c = read("src/nmplugin/nvmtl_native_render_g2_runtime.c")
    rt_h = read("src/nmplugin/nvmtl_native_render_g2_runtime.h")
    objs = read("src/nmplugin/NVMTLObjects.m")
    pm_h = read("src/nmplugin/nvmtl_g2_private_mirror.h")
    mm_h = read("src/nmplugin/nvmtl_g2_managed_mirror.h")
    loader_c = read("src/nmplugin/nvmtl_air_nir_loader.c")
    tables = read("src/phxbringup/v2/PhxV2Tables.h")
    test_c = read("tests/test_native_render_g2_runtime.c")
    probe = read("tools/metal_native_render_g2_probe.m")
    doc = read("docs/item296-next-scenekit-blocker-audit.md")
    makefile = read("Makefile")
    ci = read("tools/nullarc_offline_ci.py")

    # --- Item 294/295 bounded diagnostic contract is unchanged ---
    for tok in (
        "#define G2_RT_BINDING_LOG_MAX_LINES 64u",
        "int nvmtl_g2_runtime_capture_log_buffer_bindings(const nvmtl_g2_runtime_capture *cap)",
        "if (!cap || !nvmtl_g2_runtime_log_enabled()) return 0;",
        "stage=%s slot=%s metal_index=%s offset=%llu size=%llu storage=%s state=%s",
        "nvmtl-g2: bind stage=ibo offset=%llu size=%llu storage=%s state=indexed",
        "nvmtl-g2: bind truncated max=%u",
        "static void g2_rt_binding_emit_ibo(g2_rt_binding_log_ctx *ctx, const nvmtl_g2_runtime_draw_desc *d)",
    ):
        if tok not in rt_c:
            failures.append(f"g2_runtime.c lost diagnostic contract token: {tok!r}")
    for tok in (
        "return nvmtl_g2_runtime_log_selected(getenv(NVMTL_G2_ENV_LOG));",
        "return (log_env && strcmp(log_env, \"1\") == 0) ? 1 : 0;",
    ):
        if tok not in rt_c:
            failures.append(f"g2 runtime lost exact-'1' log gate token: {tok!r}")
    if "ibo_storage_class" not in rt_h or "ibo_storage_class" not in rt_c:
        failures.append("g2 runtime lost IBO storage-class field/diagnostic token")
    if "g2dd.ibo_storage_class = (b->_storage == MTLStorageModePrivate) ? NVMTL_G2_BUF_STORAGE_PRIVATE" not in objs:
        failures.append("ObjC IBO storage-class capture token missing")

    # --- Item 296 SceneKit-shaped model test is present and invoked ---
    for tok in (
        "kItem296ScnVsAir",
        "kItem296ScnPsAir",
        "test_item296_scenekit_binding_diag_model",
        "Item296: SceneKit-shaped pass emits complete VS/PS/IBO rows within the 64-line bound",
        "stage=ibo offset=16 size=8712 storage=managed state=indexed",
        "stage=vs slot=none metal_index=18 offset=256 size=37632 storage=managed state=undeclared",
        "stage=ps slot=3 metal_index=3 offset=0 size=262144 storage=private state=live",
        "Item296: SceneKit-shaped rows are complete (no unknown slot/storage and no truncation)",
    ):
        if tok not in test_c:
            failures.append(f"runtime test missing Item 296 SceneKit model token: {tok!r}")
    if "test_item296_scenekit_binding_diag_model();" not in test_c:
        failures.append("runtime test main does not invoke test_item296_scenekit_binding_diag_model")

    # --- Documented offline prerequisite: synthetic probe binds only Shared buffers at offset 0 ---
    if "MTLStorageModeManaged" in probe:
        failures.append("synthetic G2 probe unexpectedly gained a Managed buffer path; update this contract")
    if "newBufferWithLength:len options:MTLResourceStorageModeShared" not in probe:
        failures.append("synthetic G2 probe shared-buffer allocator token missing")
    if "alloc_private_buffer" in probe or "alloc_managed_buffer" in probe:
        failures.append("synthetic G2 probe unexpectedly gained Private/Managed buffer scenes; update this contract")

    # --- Frozen gate/invariant policy ---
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

    # --- Wiring: Makefile target + offline CI suite + doc contract ---
    if "test-item296-next-scenekit-blocker:" not in makefile:
        failures.append("Makefile missing test-item296-next-scenekit-blocker target")
    if "tests/test_item296_next_scenekit_blocker_audit.py" not in makefile:
        failures.append("Makefile target does not run tests/test_item296_next_scenekit_blocker_audit.py")
    if "item296-next-scenekit-blocker" not in ci:
        failures.append("tools/nullarc_offline_ci.py missing item296 suite entry")

    for tok in (
        "Item 296",
        "418dd4c5bd920c355906a526c78e048881cd91af",
        "PR #256",
        "offline",
        "capture-only",
        "nvmtl-g2: bind",
        "stage=ps",
        "stage=vs",
        "stage=ibo",
        "state=indexed",
        "state=undeclared",
        "NVMTL_RENDER_G2_PRIVATE_BUF",
        "NVMTL_RENDER_G2_MANAGED_BUF",
        "NVMTL_AIR_COMPILER_GFX_TEX_EXT",
        "NVMTL_RENDER_G2_LOG=1",
        "NVMTL_COMPUTE_P3",
        "kKextBuild=36",
        "4x MSAA",
        "0x400",
        "0x800",
        "16-byte",
        "va_align16",
        "owner-approved",
        "Exact missing runtime evidence",
        "Decision boundary",
        "Implementation boundary",
        "synthetic probe",
        "1B",
        "1E",
        "No SceneKit hardware success claim",
    ):
        if tok not in doc:
            failures.append(f"docs/item296-next-scenekit-blocker-audit.md missing {tok!r}")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("test_item296_next_scenekit_blocker_audit: OK (SceneKit 1x blocker audit, complete VS/PS/IBO rows "
          "for a SceneKit-shaped model pass, synthetic probe 1B-1E gap, frozen gates/4x MSAA/kKextBuild=36; "
          "strictly offline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
