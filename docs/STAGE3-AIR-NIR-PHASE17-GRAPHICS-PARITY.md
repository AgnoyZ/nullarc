# Stage 3 AIR → NIR Phase 17 — Post-Tessellation Vertex Lowering & Native Set-0 Push-Constant Mask Fix

Branch: `AgnoyZ/wave8a-c1-phase17-gfx-and-gemv` (Wave 8A / W8-C1, Item 219)
Status: **strictly offline**; no `--live` GPU/Metal/VCN probe, no install into `/System`, `/Library` or EFI.
`kKextBuild` remains **36** (`src/phxbringup/v2/PhxV2Tables.h`). `MAX_LABELS 8192` is unchanged.

This phase closes the remaining safe graphics VS/PS lowering gap and the Compute P3 `p3_quant_matmul_gemv`
native Set-0 refusal. Everything here is CPU-only: the dylib links Mesa NIR/ACO statically, opens no device, and
never touches a live driver bundle.

---

## 1. Graphics VS/PS corpus parity

| Gate | Requirement | Release `build` | Debug `build-dbg` | Verdict |
| --- | --- | --- | --- | --- |
| **Graphics VS/PS window** (`--graphics --allow-textures --timeout=2 --limit=1000`) | ≥ 105/113, 0 crashes | **109/113** (110/113 when the borderline module fits the 2 s cap; **111/113** with `--timeout=5`), 0 crashes | **105/113**, 0 crashes (106/113 with `--timeout=5`) | **PASS (0 crashes)** |
| **Dylib ABI & link boundary** | exact 6 exported symbols; exact 3 `/usr/lib` deps | **6 exported symbols**, **3 system libs** (`/usr/lib/libc++.1.dylib`, `/usr/lib/libSystem.B.dylib`, `/usr/lib/libz.1.dylib`) | same | **PASS** |
| **Pure-buffer compute / bounded texture** | zero regressions | unchanged (no compute/2D-texture path edits) | unchanged | **PASS** |
| **Runtime fail-closed boundary** | `air.patch` refused before `dlopen` | `rc = -6`, `reason = unsupported_feature`, `dlopen_ok = 0` | same | **PASS** |

Before this phase the same window was **92–93/113**: 18 post-tessellation vertex shaders were refused by the
blanket `air.patch` metadata gate and 2 visible-function-table modules were refused fail-closed. After lowering
the 18 post-tessellation vertex shaders, **111/113** compile cleanly when the per-module timeout is not
exceeded; the remaining 2 are `UNSUPPORTED:VISFN:table` (indirect-call/visible-function tables, still strictly
fail-closed by design). At the 2 s cap the two largest uber-fragment modules sit on the timing boundary on
Release (109/113, 110/113 when one fits) and five release-passing large modules time out on Debug (105/113), all
with **0 crashes**.

---

## 2. Post-tessellation vertex shader lowering (`!"air.patch"`)

Apple's AIR emits a tessellation post-vertex function as an `!air.vertex` entry whose third metadata child is
`!{!"air.patch", "quad", "air.patch_control_point", i32 16}` and whose entry arguments include:

* `air.patch_id` — `uint` patch index (one 32-bit value), and
* `air.position_in_patch` — `float2` in-patch coordinate (two 32-bit values).

**Fix.** `air_nir_frontend.c` no longer refuses `!"air.patch"` on `!air.vertex`. The patch metadata child is
skipped as an input list, and the two arguments are modelled as explicit argument kinds:

* `AIR_ARG_PATCH_ID` — one USER_DATA word (or one 4-byte overflow-table slot).
* `AIR_ARG_POSITION_IN_PATCH` — two USER_DATA words (or an 8-byte overflow-table slot), validated as
  `float2`/`uint2`; both lanes are loaded and kept live. Collapsing it into the single-word scalar path would
  have zeroed the second lane and silently miscompiled the basis weights.

Both direct USER_DATA and overflow argument-table layouts account for the new widths (`air_nir_frontend.c`,
`air_nir_dylib.c`), and the `!air.patch` runtime loader guard (`nvmtl_air_nir_loader.c`, `strstr(ll, "air.patch")`)
is **unchanged**: a runtime graphics request is still refused pre-`dlopen` fail-closed. Offline compilation of
post-tessellation vertex functions therefore produces valid GFX11 Wave32 NGG-VS ISA with an explicit ABI contract
for the patch inputs rather than silently miscompiling or weakening the runtime boundary.

Fixtures (MIT): `tests/fixtures/stage3_air/phase17_gfx_vs_patch_direct.ll` (direct USER_DATA; `user_sgpr=11`) and
`phase17_gfx_vs_patch_argtable.ll` (overflow table; 7 buffers + patch slots at bytes 56/64, `user_sgpr=6`).

Remaining graphics window blockers after Phase 17:
* `UNSUPPORTED:VISFN:table` — 2 visible-function-table dispatch modules (fail-closed).
* `TIMEOUT:2s` — 1–2 borderline large uber-fragment modules on Release (0 at 5 s), 5 on Debug at both 2 s and 5 s.

---

## 3. W8-C1b — `p3_quant_matmul_gemv` native Set-0 ISA refusal root cause & fix

**Symptom.** During Wave 7 Phase A live acceptance, `metal_native_compute_p3_probe` logged
`native backend: pipeline … tg 32x2x1 native Set-0 ISA compile/extract REFUSED -- radv fallback` for
`p3_quant_matmul_gemv` (result remained bit-exact on RADV).

**Root cause.** The translated SPIR-V declares `uint2 gid [[thread_position_in_grid]]`; metal2vulkan lowers the
grid builtins to PushConstant members of `metal2vulkan_dispatch_region` (members 3..5 = `thread_base`, 6..8 =
`group_base`). The kernel uses `gid.y` and `tg_pos.xy` only, but the SPIR-V still contains the dead
`OpAccessChain`/`OpLoad` for member 3 (`gid.x`). `nvmtl_native_facts_from_spirv_ex()` counts every statically
referenced member, so `pc_scalar_mask = 0xD8` (members 3,4,6,7) and `pc_scalar_used = 4`. RADV/ACO removes the
dead constant load before user-data allocation and packs only members 4,6,7
(`radv_shader_info.inline_push_constant_mask = 0xD0`, `pc_num_sgprs = 3`, `USER_SGPR = 4`).
`nvmtl_vk_native_compile_var()` compared `ex.abi.pc_num_sgprs (3) != p->native_pc_count (4)` and took
`goto done`, refusing a valid kernel.

**Fix.**
* `src/nmplugin/nvmtl_radv_binary.{h,c}` decodes `radv_shader_info.inline_push_constant_mask` at binary offset
  **0x48** (uint64; `radv_shader_info` starts at 0x40, `workgroup_size` 0x40, `nir_shared_size` 0x44), only when
  the blob is long enough to carry the userdata table. Verified against live RADV cache blobs: popcount(mask)
  equals `pc_num_sgprs` in every Set-0 object.
* `src/nmplugin/nvmtl_native_abi.h` adds `nvmtl_native_abi_reconcile_pc_mask(static_mask, packed_mask,
  packed_count)`: the compiled mask must be a subset of the static mask and its popcount must equal the packed
  SGPR count (fail closed otherwise).
* `src/nmplugin/nvmtl_vk.c` uses the reconciled effective mask/count for `nvmtl_native_abi_eligible()`, stores it
  per compiled variant (`nvmtl_native_var.pc_mask/pc_count`), and packs dispatch scalars from that effective mask
  in ascending member order (members 4,6,7 -> three USER_DATA words). The static mask remains the conservative
  check for indirect dispatch eligibility.

Wave32 interlock, exact Set-0 descriptor/texture ABI checks, `AC_UD_CS_STATE` checks, and all fail-closed
refusals are unchanged.

---

## 4. dylib ABI unchanged

`libnullarc_air_nir.dylib` still exports exactly **6 exported symbols** and depends on exactly **3** system
libraries:

```
_nullarc_air_nir_abi_version
_nullarc_air_nir_compile
_nullarc_air_nir_result_free
_nullarc_air_nir_graphics_abi_version
_nullarc_air_nir_compile_graphics
_nullarc_air_nir_free_graphics_result
```

```
/usr/lib/libc++.1.dylib
/usr/lib/libSystem.B.dylib
/usr/lib/libz.1.dylib
```

`air.patch` runtime tessellation, ray tracing, mesh shaders and visible-function tables remain strictly
fail-closed.

---

## 5. Tests and evidence (all strictly offline)

* `tests/test_native_compute_backend.c` — new `test_w8c1b_set0_inline_pc_mask_gemv` drives the exact gemv shape
  offline: hand-assembled SPIR-V with 4 Set-0 storage buffers and 12-word grid block referencing members 3,4,6,7;
  synthetic RADV cache blob with `inline_push_constant_mask = 0xD0` at offset 0x48 and `pc_num_sgprs = 3`;
  asserts the static facts (0xD8/4), the old refusal shape, reconciliation, eligibility (`USER_SGPR = 4`),
  ascending dispatch packing (block words 4,6,7), and fail-closed refusals for undeclared bits/popcount mismatch.
  The dylib batch decoder also asserts minimal blobs report `have_inline_pc_mask == 0`. ASan/UBSan suite: 4784
  checks, 0 failures.
* `tests/test_stage3_phase17_graphics.py` — always-on source/contract/layout/privacy/kKextBuild checks plus the
  C suites and dry-run skip; with `MESA_DIR`/`MESA_BUILD` set it builds the dylib and harness, asserts the exact
  6-export / 3-dependency ABI, compiles both MIT fixtures via `air_nir_phase1` and directly through
  `nullarc_air_nir_compile_graphics` (ISA ends in `s_endpgm`, exact direct / argument-table patch slot layouts),
  confirms scanner 2/2 pass with 0 crashes, loader fail-closes `air.patch` pre-`dlopen`, and checks Release/Debug
  dylib layout parity.
* `make check-stage3-air-nir-phase17`, `test-stage3-phase17`, and `stage3-air-nir-phase17-dry-run` (skips cleanly
  when Mesa is unset) are wired into `tools/nullarc_offline_ci.py` as `stage3-air-nir-phase17`.

Measured corpus summary (read-only cache scans, `nice -n 15`):
* Release: **109/113** (110/113 when the borderline module fits) at `--timeout=2`, **111/113** at `--timeout=5`, 0 crashes.
* Debug: **105/113** at `--timeout=2`, **106/113** at `--timeout=5`, 0 crashes.
