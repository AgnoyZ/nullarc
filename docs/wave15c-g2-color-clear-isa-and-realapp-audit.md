# Wave 15C (Item 264) — G2 Color-Clear Reference ISA Registration Fix + Real-App Full-Chain Audit

Pure offline user-mode changes in `src/nmplugin/` and `tests/` (no changes to `src/phxbringup/`,
`src/phxaccel/`, `src/smcphx/`, `src/phxcppc/`, `tools/stage3_air_nir_poc/` or EFI; `kKextBuild`
remains `36`). 0 live GPU runs, 0 system mutations, 0 kext/bundle/NVRAM edits.

## 1. Verified live Gate S2-1 root cause

`metal_native_realapp_e2e_probe --live` fell back 45/45 CBs with
`nvmtl-g2: refuse mask=0x100 reason=color clear reference ISA registration failed` (telemetry
`g2_native_draws=0 g2_radv_fallbacks=45 air_nir_graphics_hits=108`: every shader compiled, every CB
reached the color-clear prefix).

* Every real-app scene uses `MTLLoadActionClear` on RT0, so `g2_rt_emit_color_clear_prefix()`
  (`nvmtl_native_render_g2_runtime.c`) registers the checked-in G0 reference shaders
  `k_ref_fullscreen_ngg_vs_isa[34]` / `k_ref_solid_ps_isa[12]` (`nvmtl_pm4_gfx11_render.c`) through
  `io->register_isa` -> `nvmtl_render_io_register_isa()` -> `nvmtl_native_async_register_shader()`.
* Those reference shaders end in `s_endpgm` (`0xBFB00000`, index 28 / 6) followed by **5x `s_code_end`**
  (`0xBF9F0000`, indices 29..33 / 7..11) hardware instruction-prefetch padding.
* `nvmtl_native_async_register_shader()` required `isa[isa_dwords - 1] == s_endpgm`; the last dword is
  `0xBF9F0000`, so every clear-prefix registration was refused 100% of the time.

### Fix (`src/nmplugin/nvmtl_native_async.c`, doc in `nvmtl_native_async.h`)

* New `async_isa_terminated()` walks backwards over zero or more trailing `NVMTL_GFX11_S_NOP`
  (`0xBF9F0000` s_code_end / s_nop 0) dwords (bounded) and requires the last real instruction to be
  `s_endpgm`. All-`s_code_end` (no `s_endpgm`), a non-padding trailing dword after `s_endpgm`, and
  missing terminators still fail closed (`-1`).
* **The padding is NOT truncated**: the full `isa_dwords` (hash, copy, `async_bo_alloc(bytes)`, VMID-B
  upload) is kept intact, so the GFX11 prefetcher always reads valid padded memory.
* Edge cases now covered: `s_endpgm` + 0..5 trailing `s_code_end` accepted (0 preserves the existing
  ACO-compiled ISA shape); `s_endpgm` + non-`s_code_end` rejected.

### Other strict `isa[dwords-1] == s_endpgm` checks audited

`nvmtl_air_nir_gfx_layout.c`, `nvmtl_air_nir_loader.c` (4 sites), `nvmtl_air_nir_isa_cache.c` (2),
`nvmtl_native_render_g1_runtime.c` (`validate_vs`/`validate_ps`), `nvmtl_pm4_compute.c`
(`nvmtl_pm4_stage1c_validate`) all validate ISAs returned by `libnullarc_air_nir.dylib`, and the dylib
strips the five UMR end-of-code markers before returning `isa` (`air_nir_compiler.c:1442-1451`), so they
never see a padded ACO shader. `k_ref_*` shaders only ever pass through
`nvmtl_native_async_register_shader()`, which is fixed here. `nvmtl_radv_binary.c` only locates the
`s_endpgm`-terminated code region in legacy binaries. No other validator needed changing.

## 2. Full-chain real-app audit findings (second genuine bug fixed)

Auditing every step the 5 feature scenes execute on 780M after the clear-registration fix found one
latent, live-blocking orientation bug that all earlier G2 live probes missed because every prior scene
was vertically symmetric (left/right halves or uniform colors):

### **G2 viewport Y transform was mirrored relative to Metal (`PA_CL_VPORT_YSCALE` sign)**

* NVMTL compiles Metal AIR without a clip-space Y flip (verified in `tools/stage3_air_nir_poc`), and the
  proven RADV path programs Metal viewports as a **negative-height** Vulkan viewport
  (`{x, y + h, w, -h}`, `nvmtl_vk_cmd_set_viewport`), mapping Metal clip `+Y` (up) to the viewport's top
  edge (`originY`).
* The G2 emitter instead programmed `PA_CL_VPORT_YSCALE = +h/2` (pass-level
  `g2_emit_viewport_scissor_raster` and per-draw `g2_emit_state_delta`), mapping clip `+Y` to the bottom
  edge. GFX11 window Y increases downward from the top-left, so every G2 image was vertically flipped
  vs Metal, and `PA_SU_SC_MODE_CNTL.FACE` winding/culling inverted with it (`MTLWindingCounterClockwise`
  became visually clockwise on screen).
* Fixed: `PA_CL_VPORT_YSCALE = -h/2` (YOFFSET unchanged at `originY + h/2`) in the emitter (pass level
  and per-draw deltas), the runtime expected-register table (`g2_rt_build_state_tbl`), the G2 core
  validator (`PA_CL_VPORT_YSCALE must be < 0`, negative test added), and the software golden rasterizer
  (`(1 - ndc.y) * h / 2`). Culling/winding now matches Metal (and the RADV path).
  Evidence that the probe's CPU reference expects Metal orientation: `rap_sim_bounds` maps
  `rect.y` to `(1 - y - h)*H .. (1 - y)*H`; `rap_sim_front_facing` treats the quad order
  `(0,0)->(1,0)->(0,1)` as visually CCW.

### Other audit checks (verified, no change needed)

* **Clear prefix + G2 pass IB composition:** clear prefix is a complete G0 draw IB (`CONTEXT_CONTROL` at
  offset 0, CB0, NGG-VS/PS, `DRAW_INDEX_AUTO`, `FLUSH_AND_INV_CB_DATA_TS` PWS flush + GL2 invalidation
  + PWS wait) followed by a self-contained G2 pass that re-emits `PKT3_CONTEXT_CONTROL` (payload
  `0x80000000, 0x80000000` = RADV's idempotent write of the load/shadow enable registers to 0; no state
  reset, legal mid-IB) and re-establishes all cold state/registers. Validators run per slice (prefix:
  `nvmtl_pm4_gfx11_render_validate_ib`; pass: `nvmtl_g2_validate_ib_ex` + runtime invariant validator).
  Combined IB sizes measured by the new regression: 1065–1233 dwords (premul 1233, straight 1065,
  additive 1077, multitex 1068, mini3d 1161), far below the 16384-dword `NVMTL_NATIVE_ASYNC_IB_DWORDS`
  bound, with the 2 `0xFFFF1000` tail NOPs appended by the runtime.
* **BGRA8 clear color:** clear RGBA floats go to `SPI_SHADER_USER_DATA_PS_0..3` in R,G,B,A order; the
  solid PS exports `FP16_ABGR`; `CB_COLOR0_INFO.COMP_SWAP = SWAP_ALT` for BGRA8 writes B,G,R,A to
  memory (identical to the RGBA8 path with `SWAP_STD`). Non-gray clear values follow the same path as
  all other neutral-color G2 draws; asserted in the new regression (`PS user data == clear RGBA`).
* **`ui_premul_stack`:** 2 pipelines, `BlendColor` / `OneMinusSourceAlpha` blend state and
  `SX_MRT0_BLEND_OPT` conservative encoding (BlendColor factor -> `PRESERVE_NONE_IGNORE_NONE`),
  `CB_TARGET_MASK` 0xF -> 0x7 for the RGB-only write mask, `CB_BLEND_RED..ALPHA` per-draw delta, per-draw
  viewport/scissor deltas all emitted from the per-draw snapshot; setBytes ring writes are mirrored
  into the VMID-B mapping at distinct 256B-aligned offsets (Wave 15B fix), preserving all 5 `Xform`
  values.
* **`multitex_quad`:** buffer-backed 16x16 RGBA8 textures (pitch 256) are mirrored to their VMID-B BOs
  by `replaceRegion` (`before_radv` / `after_radv`), T#/S# Set-0 table order `t0,t1,s0,s1` matches the
  compiled shader's slot numbering, `samp0` nearest/clamp + `samp1` linear/repeat encode cleanly.
* **`mini3d_transformed`:** private `Depth32Float` texture gets a 64 KiB-aligned host-mapped VMID-B Z
  plane (`nvmtl_g2_maybe_attach_surface_backing` -> `fill_native` with `0x3F800000`, clearDepth 1.0),
  `LessEqual` + write, `MTLDepthClipModeClip` -> `PA_CL_CLIP_CNTL` without ZCLIP disable; per-draw cull /
  winding / clip mode captured in `draw_fixed[]`.
* **Readback:** `[rt getBytes:]` calls `nvmtl_vk_native_buf_before_radv()` after the completion
  trampoline has released the native reference (`nvmtl_native_buf_release(gpu_wrote=1)` -> NATIVE), so
  the RADV buffer-alias image is synced from the VMID-B host mapping before the Vulkan copy.
* **Known fail-closed limitation (documented, unchanged):** a same-CB multi-pass G2 command buffer where
  a pass uses `MTLLoadActionClear` now emits the clear prefix (with its own `CONTEXT_CONTROL`) inside
  that pass segment; `nvmtl_g2_validate_multipass_ib()` counts pass preambles as
  `expected_passes` and therefore fails the whole CB closed to the untouched RADV recording (no wrong
  pixels). The real-app probe uses one render pass per command buffer and is unaffected.

### Follow-on consequences of the Y flip (updated with the fix)

* `tools/native_render_g2_probe.c`: its scene vertices were authored for the old mirrored viewport
  (with `PA_SU_SC_MODE_CNTL.FACE = CW`, "front" triangle `(-0.8,-0.8),(0.2,-0.8),(-0.8,0.2)`). Under the
  Metal convention that triangle is visually CCW and gets culled. The three scene vertex blocks were
  Y-mirrored (negating NDCL y keeps every screen-space position, winding and golden-check coordinate
  identical while expressing them in Metal clip space, +Y up). `test-native-render-g2-probe`: 235 passed,
  0 failed; `native_render_g2_probe --dry-run --suite`: 4/4 PASS.
* `tests/test_wave9a_g2_air_nir.py` compiles `tests/test_native_render_g2_runtime.c` with its own
  hard-coded source list; it now includes `nvmtl_native_async.c` and `nvmtl_native_runtime.c` (the
  runtime suite links the real async shader pool).

## 3. Offline verification

```
W15C_COLOR_CLEAR_REAL_REGISTER_SHADER checks=100 failed=0   (part of test_native_render_g2_runtime)
test_native_render_g2_runtime: 1006 passed, 0 failed
test_native_render_g2: 182 passed, 0 failed
test_native_compute_backend: OK (5745 checks)
```

* `tests/test_native_compute_backend.c`: `test_async_register_shader_s_code_end_padding` — accepts the
  exact 34-dw / 12-dw reference ISAs and verifies the full padded bytes landed in the VMID-B BO,
  256B-aligned VAs, dedup including padding, `s_endpgm` + 0/1/2 trailing `s_code_end` accepted,
  all-`s_code_end` and `s_endpgm` + garbage rejected with no BO alloc/slot consumed, clean close.
* `tests/test_native_render_g2_runtime.c`: `test_wave15c_realapp_color_clear_real_register_shader`
  wires the **real** `nvmtl_native_async_register_shader()` and `nvmtl_native_async_submit_raw_ib_ip()`
  (host-memory mock transport) into the G2 runtime with the **real** `libnullarc_air_nir.dylib` and the
  five real-app scenes (`MTLLoadActionClear` on every one): exact draw counts 5/2/2/2/4, `clear_emitted=1`,
  IB sizes 1065–1233 <= 16384, tail NOPs intact, 22 register calls deduplicated to 5 distinct ISAs,
  full 34/12-dw reference ISA bytes in the VMID-B BO, per-slice validation of prefix and pass, clear
  color in PS user data, `PA_CL_VPORT_YSCALE = -64`.
* `tests/test_wave14e_shader_pool_and_surfshare_exit.py`: new structural test for the padded-terminator
  contract.
* `make test-wave15c` registered as offline CI suite `wave15c-g2-color-clear-isa-realapp-audit`
  (`native-metal`, `render`); `test_native_render_g2_runtime` now links `nvmtl_native_async.c` +
  `nvmtl_native_runtime.c` in the Makefile.
