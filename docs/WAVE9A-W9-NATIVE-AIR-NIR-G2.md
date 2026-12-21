# Wave 9A W9-NATIVE (Item 227) — Stage 3 AIR → NIR Graphics ABI v2 → Native Render G2

Branch: `AgnoyZ/wave9a-w9-native-air-nir-g2` (offline-first; no `--live`, no install, no system mutation).
`kKextBuild` remains **36** (`src/phxbringup/v2/PhxV2Tables.h`). `libnullarc_air_nir.dylib` keeps the
**exact 6 exported symbols** and **exact 3 `/usr/lib` dependencies** — this wave does not change the dylib at all.

## 1. What was missing

Wave 8 shipped Stage 3 Phase 17 graphics lowering (110–111/113) and the W8-N2 G2 IOSurface VMID-B path, but the
Native Render G2 runtime could only reach the AIR → NIR Graphics ABI v2 compiler through the shared G1 hook, with
no dedicated, explicitly-gated G2 bridge, no bridge-specific binding-layout/invariant gate, no offline harness
that drives real AIR fixtures through the dylib into a G2 PM4 stream, and no structured `shadow-diff[g2]` sink
visible to a live probe (the release log filter dropped passing lines).

## 2. G2 AIR → NIR bridge (opt-in, fail-closed)

New explicit env flag: **`NVMTL_RENDER_G2_AIR_NIR=1`** (exact `"1"` only; default OFF).

* **Loader** (`src/nmplugin/nvmtl_air_nir_loader.{h,c}`)
  * `nvmtl_air_nir_g2_air_nir_selected()` / `nvmtl_air_nir_g2_air_nir_enabled()` — pure/process selectors.
  * `nvmtl_air_nir_compile_graphics_g2()` / `_g2_ex()` — the same Graphics ABI v2 compile path (dylib probe,
    exact ABI v2 check, disk ISA cache, GFX11 sanity gate, pre-`dlopen` fail-closed feature guards), selected by
    `NVMTL_AIR_GRAPHICS_COMPILER=nir` **or** `NVMTL_RENDER_G2_AIR_NIR=1`.
  * Non-v2 / missing dylib, `air.patch`, textures outside opt-in, FC/argbuf/3D-cube, and every other refused
    construct stay fail-closed before or at `dlopen`.

* **G1 shared compiler** (`src/nmplugin/nvmtl_native_render_g1_runtime.{h,c}`)
  * `nvmtl_g1_runtime_compile_graphics_air_direct()` — direct loader compile that bypasses the injectable test
    hook and optionally enables the G2 selection bit. `graphics_air_nir_*` telemetry is unchanged for G1 callers.

* **G2 runtime** (`src/nmplugin/nvmtl_native_render_g2_runtime.{h,c}`)
  * When `NVMTL_RENDER_G2_AIR_NIR=1`, `nvmtl_g2_runtime_compile_graphics_air()` routes VS/PS through
    `nvmtl_g1_runtime_compile_graphics_air_direct(..., allow_g2_air_nir=1, ...)`, bypassing any test hook.
  * A refusal returns -1, increments `g2_compile_rejects` / `g2_air_nir_fallbacks`, and the pass then falls
    back to the untouched G2/RADV path with `NVMTL_G2_FB_SHADER_COMPILE_REJECT` and **zero GPU submission**.
  * New telemetry: `g2_air_nir_attempts`, `g2_air_nir_hits`, `g2_air_nir_fallbacks` (formatted by
    `nvmtl_g2_runtime_format_stats`). The flag OFF path is byte-for-byte the previous behaviour.

### Enforced GFX11 NGG-VS/PS invariants

`nvmtl_g2_runtime_validate_shader_invariants(stage, shader, &err)` is applied to every G2 bridge compile:

1. **NGG-VS `s[0:1]` ring_offsets prefix** — first ISA dword `0xBE8E010C` + `s_endpgm` (via `validate_vs`).
2. **`SPI_PS_INPUT_ENA` / `SPI_PS_INPUT_ADDR`** — Mesa GFX11 validity (non-zero baryc/stipple, POS_W-only-with-PERSP)
   plus `SPI_PS_IN_CONTROL.PS_W32_EN`.
3. **`GE_PC_ALLOC` derived from VS `RSRC4.LATE_ALLOC_GS`** — `late_alloc == 0 ⇒ GE_PC_ALLOC = 0`
   (`OVERSUB_EN=0`), otherwise `OVERSUB_EN=1 | NUM_PC_LINES=255`, verified again against the emitted PM4 packet.
4. **Split PWS flush + 64-bit EOP fence** — `nvmtl_g1_runtime_check_release_mem_split()` / the G2 IB invariant
   walker require a standalone PWS RELEASE_MEM followed by PWS ACQUIRE_MEM and a separate non-PWS DATA_SEL=64BIT
   fence RELEASE_MEM.
5. **`SPI_BARYC_CNTL == 0x00020000` + `DB_SHADER_CONTROL` parity** — `Z_ORDER=EARLY_Z_THEN_LATE_Z` and
   `KILL_ENABLE ⇔ has_discard`, no unconditional-discard dword.

Binding layout is also enforced fail-closed: VS varyings require `vs_has_attr_ring` with
`attr_ring_sgpr_offset == 2` (`USER_DATA_GS[2:5]`); a textured PS requires `n_buffers > 0` and
`desc_table_sgpr_offset == 2` (`USER_DATA_PS[2:3]`); non-textured PS must report `NONE`; `n_scalars == 0`,
direct argument ABI, at most one buffer BDA, and exactly the emitter's `user_sgprs` layout.

## 3. `shadow-diff[g2]` telemetry / log sink

* `nvmtl_log_failure.h` now keeps any `shadow-diff[` line in release syslog (passing scenes previously had no
  "FAIL"/"unsupported" keyword and were dropped).
* `nvmtl_native_render_shadow_diff.c` adds `nvmtl_g1_shadow_diff_format_live_line()` (canonical
  `shadow-diff[g1|g2]: <summary>`), emits a skipped line on the compare-invalid branch, and, when **no** sink is
  registered, writes the bounded structured line to `stderr` (standalone probes / offline tests).
* The plugin sink (`nvmtl_vk.c`) keeps `nvlog()` (now release-visible) and mirrors the line to `stderr`, so a
  live probe that captures the driver process output sees the literal `shadow-diff[g2]: status=exact N/N` line.

## 4. Headless vs windowed `CAMetalLayer` present contract

`src/nmplugin/nvmtl_native_present_iosurface.{h,c}` adds a pure classifier:

* `nvmtl_present_drawable_contract(window_attached, desc, fence_va, fence_seq, gate_on, &verdict)` —
  a **headless** drawable is never native-eligible (reject mask always includes
  `NVMTL_PRESENT_REJECT_HEADLESS_DRAWABLE`, plus the exact descriptor bits, e.g. zero VA / zero share cookie);
  a **windowed** drawable is eligible only with `NVMTL_RENDER_PRESENT=1`, a valid linear IOSurface descriptor and
  a 64-bit fence witness. Contracts: `headless_radv_fallback`, `windowed_radv_fallback`, `windowed_native`.
* `nvmtl_present_native_execute_ex(..., window_attached, ...)` — windowed delegates to the proven native present
  path; headless returns a clean RADV fallback with **zero** wait/present side effects and counts
  `present_headless_rejects`.
* Both Metal probes document/verify the two contracts offline (headless must stay RADV; windowed + valid linear
  drawable takes the native fence-sync present).

## 5. Offline verification

* `tests/test_native_render_g2_runtime.c` — `test_air_nir_bridge_gate_and_fail_closed` (exact-`"1"` selector,
  missing dylib / non-v2 dylib / encode-path `SHADER_COMPILE_REJECT`, hook-bypass, flag-OFF unchanged) and
  `test_air_nir_bridge_real_dylib` (real `gfx_vs_3d_vbo_color.ll` / `gfx_ps_3d_vertex_color.ll` /
  `gfx_ps_3d_mrt2_color.ll` / `gfx_ps_textured_quad.ll` through the dylib → exact rsrc/metadata → explicit
  invariant gate + negative mutations → G2 PM4 encode with `GE_PC_ALLOC`/`SPI_PS_INPUT_ENA`/`SPI_BARYC_CNTL`/
  `SPI_SHADER_COL_FORMAT`/`CB_SHADER_MASK`/`USER_DATA_GS`/`USER_DATA_PS` checks, split PWS+fence, multi-draw,
  MRT2, textured Set-0, and `air.patch` fail-closed). Real-dylib checks are skipped cleanly when no dylib is
  wired; `NVMTL_G2_TEST_DYLIB` selects one.
* `tests/test_native_iosurface_vmidb_shadowdiff.c` — release log filter + default no-sink `shadow-diff[g2]`
  emission and canonical formatter.
* `tests/test_native_present_closure.c` — headless vs windowed contract verdicts and `execute_ex` telemetry.
* `tests/test_metal_native_render_g2_probe.py` / `tests/test_metal_native_present_probe.py` — probe source,
  compile, offline modes and the new `air_nir_bridge` / `headless_contract` / `windowed_contract` tokens.
* `tests/test_wave9a_g2_air_nir.py` — always-on source/contract checks + G2 ASan/UBSan binary run (fail-closed
  bridge always; full real-dylib bridge when a dylib is available or built from `MESA_DIR`/`MESA_BUILD`).
* Wired as `make check-wave9a-g2-air-nir` / `test-wave9a-g2-air-nir` and the `wave9a-g2-air-nir` suite in
  `tools/nullarc_offline_ci.py`.

## 6. Residuals (honest)

* Live windowed `objc.present` acceptance (real WindowServer drawable) is still a Wave 9A live item; the contract
  and probe are offline-only here.
* The last 2/113 Stage 3 graphics shaders remain `UNSUPPORTED:VISFN:table` (indirect-call visible-function
  tables) and stay intentionally fail-closed; no dylib ABI change was made to chase them.
