# Native Render G0.5 — GFX11 `IP_GFX` Offscreen Textured Quad Compositor Prototype (Item 120)

Status: **Offline implementation & ASan+UBSan verification complete** (0 live system mutations,
0 `NVMTLObjects.m` / WindowServer / kext modifications, 0 live GPU submissions executed).
Gated `--live --i-understand-live-gpu` execution on Radeon 780M (`gfx1103`, `PhxBringup` build 36)
is ready for a separate owner-approved hardware acceptance wave.

---

## 1. Deliverables & Strict Ownership Boundaries

| File | Role | Dependencies |
| --- | --- | --- |
| `src/nmplugin/nvmtl_native_render_g05.h` | Pure-C11 G0.5 multi-layer textured quad compositor API, GFX11 attribute ring & scissor register map | `nvmtl_pm4_gfx11_render.h`, `nvmtl_pm4_gfx11_tex.h` |
| `src/nmplugin/nvmtl_native_render_g05.c` | Multi-layer PM4 encoder, ACO-compiled Wave32 textured-quad NGG-VS & PS ISA blobs, GFX11 attribute-ring `V#` builder, strict fail-closed CP validator, deterministic software reference compositor | `<math.h>`, `<string.h>` only (zero IOKit/ObjC/Vulkan/Mesa) |
| `tools/native_render_g05_probe.c` | Standalone offscreen compositor probe (`--dry-run` default: 0 IOKit calls; gated `--live --i-understand-live-gpu` `IP_GFX` 4-case suite with pre/post WindowServer PID + 5 fault sysctl guards and full pixel + padding readback) | `nvmtl_native_render_g05.{h,c}`, `nvmtl_pm4_phxn_c.{h,c}`, `IOKit`/`CoreFoundation` (live path only) |
| `tests/test_native_render_g05.c` | Offline ASan+UBSan unit test suite (339 assertions: Mesa GFX11 register pins, ACO ISA words, `T#`/`S#`/attr-ring `V#` packing, scissor validation, 4-case IB encode/validate including `va_high_first = 0xFFFF800000000000` -> `SPI_ATTRIBUTE_RING_BASE = 0x80000000`, pre-draw VRS 1x1 reset (`PA_SC_VRS_OVERRIDE_CNTL=0`, `GE_VRS_RATE=0`) + 1x sample-location defaults, fail-closed rejections for truncated/zero ring base and non-zero VRS rates, software compositor golden math & row-padding OOB detection) | Pure-C11 offline only |
| `Makefile` | Added `check-native-render-g05-compile`, `native-render-g05-probe-build`, and `test-native-render-g05` targets | Offline C11 compiler |

Unchanged: P2 (`nvmtl_pm4_gfx11_tex.{h,c}`), `NVMTLObjects.m`,
`nvmtl_pm4_gfx11_blit*`, `tools/stage3_air_nir_poc/**`, and `src/phxbringup/**` (`kKextBuild` remains `36`).
Shared GFX11 preamble in `nvmtl_pm4_gfx11_render.{h,c}` was hardened in Item 125 to explicitly reset
VRS and 1x sample-location context/UCONFIG registers before draws.

---

## 2. GFX11 (`gfx1103` Phoenix) Architecture & Mesa Verification

Every register address, bitfield shift/mask, PM4 cache-coherency packet, and Wave32 shader instruction
was verified directly against Mesa RADV / ACO (`amdgfxregs.h`, `ac_cmdbuf_cp.c`, `ac_barrier.c`,
`ac_descriptors.c`, `ac_gpu_info.c`, `radv_queue.c`, `radv_shader.c`, `radv_cmd_buffer.c`,
`ac_nir_lower_ngg.c`, `ac_nir_lower_fs_input_loads.c`, `ac_nir_lower_ps_late.c`, `libaco.a`).

### 2.1 Critical GFX11 Varying Export Finding: Attribute Ring (`has_attr_ring = true`)

On GFX11 (`gfx1103`), hardware **removed** legacy `exp param*` instructions (`ac_gpu_info.c:359`:
`has_attr_ring = gfx_level >= GFX11`). Interpolated vertex-to-pixel parameters `(u, v)` flow through
a GPUVM memory ring (**SPI Attribute Ring**):

1. **UCONFIG Hardware Ring Setup (`ac_cmdbuf_cp.c:295-310`, `radv_queue.c:606-627`):**
   - Emit PWS EOP idle wait (`RELEASE_MEM(BOTTOM_OF_PIPE_TS | PWS_ENABLE)` + `ACQUIRE_MEM(CP_ME | PWS_ENA)`)
     before programming the attribute ring registers.
   - Emit 4 consecutive UCONFIG registers starting at `R_031110_SPI_GS_THROTTLE_CNTL1`:
     - `0x031110` (`SPI_GS_THROTTLE_CNTL1`) = `0x12355123`
     - `0x031114` (`SPI_GS_THROTTLE_CNTL2`) = `0x0001544D`
     - `0x031118` (`SPI_ATTRIBUTE_RING_BASE`) = `(uint32_t)(attr_ring_va >> 16)` (VA bits `[47:16]`, i.e., `0x8000xxxx` in `PhxBringup`'s high GPUVM window; matches `ac_cmdbuf_cp.c:306` verbatim)
     - `0x03111C` (`SPI_ATTRIBUTE_RING_SIZE`) = `MEM_SIZE((bytes >> 16) - 1) | BIG_PAGE(0) | L1_POLICY(1)` (`0x0002000B` for 768 KiB)
   - **High-window VA invariant (Item 146 fix):** `SPI_ATTRIBUTE_RING_BASE` carries 48-bit GPUVM VA bits
     `[47:16]` (`(uint32_t)(va >> 16)` -> `0x8000xxxx`), NOT `(va & 0xFFFFFFFF) >> 16`. Masking off bits
     `[47:32]` previously collapsed `va_high_first = 0xFFFF800000000000` (the first live high-window BO
     returned by `nvmtl_phxn_c_bo_alloc(..., high=1)`) to `0x00000000`, causing the validator to reject
     submission at `dw=510` (and would have directed SPI hardware to low-window `0x00000000_00000000`
     instead of `0x8000_00000000`). Both `--dry-run` (now starting at `0xFFFF800000000000`) and the
     strict CP validator enforce `SPI_ATTRIBUTE_RING_BASE` non-zero with upper 16 bits `== 0x8000`,
     64 KiB alignment, `hi32 == 0xFFFF8000`, and size in `[64 KiB..16 MiB]` (default `768 KiB` for
     Phoenix 1 SE per `ac_gpu_info.c:1740-1747`).
2. **Attribute-Ring `V#` Descriptor (`ac_descriptors.c:907-927`, `radv_nir_lower_abi.c:113-116`):**
   - `word0`: `va & 0xFFFFFFFF`
   - `word1`: `((va >> 32) & 0xFFFF) | STRIDE(16 * num_params) | SWIZZLE_ENABLE_GFX11(3 /* 16B */)`
   - `word2`: `attr_ring_bytes`
   - `word3`: `DST_SEL_XYZW (0xFAC) | FORMAT_GFX10(63 /* 32_32_32_32_FLOAT */) | INDEX_STRIDE(2 /* 32 */) | OOB_SELECT(0)` (`0x0043FFAC`)
3. **SPI Parameter Routing:**
   - `R_0286C4_SPI_VS_OUT_CONFIG` = `VS_EXPORT_COUNT(0) | NO_PC_EXPORT(0)` (`0x00000000` for 1 param)
   - `R_0286D8_SPI_PS_IN_CONTROL` = `NUM_INTERP(1) | PS_W32_EN(1)` (`0x00008001`)
   - `R_028644_SPI_PS_INPUT_CNTL_0` = `OFFSET(0) | FLAT_SHADE(0)` (`0x00000000`)
   - `R_0286CC_SPI_PS_INPUT_ENA` / `R_0286D0_SPI_PS_INPUT_ADDR` = `PERSP_CENTER_ENA(1)` (`0x00000002`)
   - `R_02881C_PA_CL_VS_OUT_CNTL` = `0x00000000`
4. **GFX11 `has_attr_ring_wait_bug` (`ac_gpu_info.c:423`):**
   - NGG-VS issues `s_waitcnt_vscnt null, 0` (`0xBC7C0000`) between `buffer_store_dwordx4` and `exp pos0 done`.

### 2.2 Per-Layer Scissor, Multi-Layer Blend, and Cache Coherency

- **Scissor Clipping (`nvmtl_g05_emit_scissor`):** validates `(x, y, width, height)` inside
  `[0..rt_width] x [0..rt_height]` with non-zero area and programs `PA_SC_WINDOW_SCISSOR_TL/BR`
  (`0x28204..0x28208`), `PA_SC_GENERIC_SCISSOR_TL/BR` (`0x28240..0x28244`), and
  `PA_SC_VPORT_SCISSOR_0_TL/BR` (`0x28250..0x28254`) with `WINDOW_OFFSET_DISABLE(1)`.
- **Multi-Layer Alpha Blending (`nvmtl_g05_emit_blend_state`):** supports `opaque` (`0x00000000`),
  `premul` (`0x65010501`, `ONE / ONE_MINUS_SRC_ALPHA`), and `srcalpha` (`0x65010504`,
  `SRC_ALPHA / ONE_MINUS_SRC_ALPHA`) plus matching `SX_MRT0_BLEND_OPT` per layer inside one pass.
- **Pre-Draw Texture Cache Invalidation (`nvmtl_g05_emit_tex_cache_inv`):** emits GFX11 `ACQUIRE_MEM`
  in `CP_ME` with `GCR_CNTL = GLI_ALL | GLM_WB | GLM_INV | GLK_INV | GLV_INV | GL1_INV | GL2_INV | GL2_WB | SEQ_FORWARD`
  (`0x0001C3B1`) before sampling.
- **Post-Pass Flush & Teardown (`nvmtl_g05_emit_pass_flush`):** emits `EVENT_WRITE(VGT_FLUSH=36)` +
  `EVENT_WRITE(FLUSH_AND_INV_CB_META=46)` + PWS `RELEASE_MEM(FLUSH_AND_INV_CB_DATA_TS=45 | GLM_WB/INV | GLV_INV | GL1_INV | GL2_WB/INV | SEQ=FWD | PWS)`
  + PWS `ACQUIRE_MEM(CP_ME | TS_SELECT | PWS_ENA2 | PWS_ENA)`.

### 2.3 Cold-State GFX11 VRS & Sample-Location Hardening (Item 125)

Because GFX11 does not support `PKT3_CLEAR_STATE` (`ac_gpu_info.c:1126`) and `IP_GFX` is shared
with `WindowServer` / Mesa RADV, any context or UCONFIG register omitted from the preamble
retains whatever state the prior RADV draw left on the hardware:

- **Root cause of Run-1 `nearest-rgba8-quad` mismatch (`exact=4096/16384`, `max_delta=3`,
  `(0,0) got=0xFF200202 want=0xFF200000`):** Mesa RADV's `radv_emit_override_vrs_state()`
  (`radv_cmd_buffer.c:4275-4304`) enables `2x2` coarse VRS (`R_0283D0_PA_SC_VRS_OVERRIDE_CNTL = 0x51`:
  `VRS_OVERRIDE_RATE_COMBINER_MODE=OVERRIDE(1) | VRS_RATE=2X2(5)`) whenever a flat-shaded
  fragment shader runs (`ps->info.ps.allow_flat_shading`, e.g., solid clears / rects from
  WindowServer or RADV). When G0.5 ran cold after such a draw without writing
  `R_0283D0_PA_SC_VRS_OVERRIDE_CNTL` or `R_03098C_GE_VRS_RATE`, GFX11 rasterized the
  `128x128` quad at `2x2` VRS (sampling the `(1, 1)` bottom-right pixel of each `2x2` block
  where `u, v = (2k+1.5)/128` and broadcasting it to all 4 pixels in the block). For the
  `CHECKER_GRAD` texture (`R = floor(x * 255 / 127)`, `G = floor(y * 255 / 127)`, `B = 0x20`
  on 8x8 blocks), `(0, 0)` received texel `(1, 1)` (`R=2, G=2, B=0x20, A=0xFF` = `0xFF200202`
  instead of `0xFF200000`), exactly `4096/16384` pixels (`1/4`, the odd `(2k+1, 2m+1)` corners)
  matched, and `max_delta` was `floor(127*255/127) - floor(126*255/127) = 3` (on the 1-step
  overflow boundary where `255/127 = 2.00787...`).
- **Fix (`nvmtl_pm4_gfx11_render.c` + `nvmtl_native_render_g05.c`):** `nvmtl_gfx11_emit_preamble()`
  now explicitly programs `R_0283D0_PA_SC_VRS_OVERRIDE_CNTL = 0` (`PASSTHRU`, `1x1`,
  `VRS_SURFACE_ENABLE=0`), `R_03098C_GE_VRS_RATE = 0` (`1x1`), `R_02882C_PA_SU_PRIM_FILTER_CNTL = 0xC0000000`
  (1x default exclusion), `R_028BD4..028BD8_PA_SC_CENTROID_PRIORITY_0/1 = 0`, and
  `R_028BF8/028C08/028C18/028C28_PA_SC_AA_SAMPLE_LOCS_PIXEL_*_0 = 0` (1x center sample locations),
  and `nvmtl_g05_validate_pass_ib()` fails closed if either `PA_SC_VRS_OVERRIDE_CNTL` or
  `GE_VRS_RATE` is missing or non-zero before draw.
- **Note for G1a (`nvmtl_native_render_g1_exec.c`):** `g1_emit_preamble()` duplicates the G0
  preamble inline rather than calling `nvmtl_gfx11_emit_preamble()`, so it currently omits the
  same VRS/sample-location registers and should receive the same reset in its own G1a follow-up.

---

## 3. ACO-Compiled GFX11 Wave32 Reference Shaders

Both shaders were compiled offline from NIR through Mesa's `ac_nir_lower_ngg_nogs` /
`ac_nir_lower_fs_input_loads` / `ac_nir_lower_ps_late` / `aco_compile_shader` targeting
`GFX11` / `CHIP_PHOENIX` / `Wave32` and checked into `src/nmplugin/nvmtl_native_render_g05.c`.

### 3.1 Sub-Rect Textured Quad NGG-VS (`k_g05_quad_ngg_vs_isa`, 62 dwords / 228 exec bytes)

- **User SGPRs (`SPI_SHADER_USER_DATA_GS_0..11` -> `s8..s19`, `USER_SGPR = 12`):**
  - `s8..s11`: NDC rect `(x0, y0, x1, y1)`
  - `s12..s15`: UV rect `(u0, v0, u1, v1)`
  - `s16..s19`: 4-dword GFX11 attribute-ring `V#` (stride = 16 B)
- **RSRC Words:** `RSRC1 = 0x082C0001`, `RSRC2 = 0x00000018`, `RSRC3 = 0x003FFFFD`, `RSRC4 = 0x023F0001`
- **Geometry:** 6-vertex `DI_PT_TRILIST` (`x_sel = (0x1A >> v5) & 1`, `y_sel = (0x34 >> v5) & 1`),
  covering `[x0, x1] x [y0, y1]` with interpolated `(u, v)`.

```text
BB0:   s_setprio 3; compute prim mask from s3; s_cbranch_execz BB6
BB1:   exp prim v0, off, off, off done
BB6:   compute vertex mask s0 from s3; s_waitcnt expcnt(0); exec_lo = s0; s_cbranch_execz BB12
BB7:   x_sel = (26 >> v5) & 1; y_sel = (52 >> v5) & 1
       v1 = cndmask(s8, s10, x_sel)   ; pos.x
       v2 = cndmask(s9, s11, y_sel)   ; pos.y
       v4 = cndmask(s12, s14, x_sel)  ; uv.u
       v5 = cndmask(s13, s15, y_sel)  ; uv.v
BB12:  align export lane count to 8; exec_lo = attr_store_mask; s_cbranch_execz BB18
BB13:  s5 = bfe_u32(s5, 0..14) << 9   ; gs_attr_offset in 512B units
       v0 = v_mbcnt_lo_u32_b32(-1, 0) ; lane index
       buffer_store_dwordx4 s[16:19], v0, s5, v[4:7] idxen swizzled
BB18:  exec_lo = s0; s_cbranch_execz BB24
BB19:  v0 = 0.0; v3 = 1.0
       s_waitcnt_vscnt null, 0        ; GFX11 has_attr_ring_wait_bug WA (0xBC7C0000)
       exp pos0 v1, v2, v0, v3 done
BB24:  s_endpgm (+ 5x 0xBF9F0000 s_code_end)
```

### 3.2 Textured Quad PS (`k_g05_textured_ps_isa`, 31 dwords / 104 exec bytes)

- **User SGPRs (`SPI_SHADER_USER_DATA_PS_0..11` -> `s0..s11`, `USER_SGPR = 12`):**
  - `s0..s7`: 8-dword GFX11 `T#` (`SQ_IMG_RSRC_WORD0..7`, built by `nvmtl_pm4_write_gfx11_tex2d_linear`)
  - `s8..s11`: 4-dword GFX11 `S#` (`SQ_IMG_SAMP_WORD0..3`, built by `nvmtl_pm4_write_gfx11_sampler`)
- **System Inputs:** `s12 = prim_mask`, `v0..v1 = persp_center` barycentrics
- **RSRC Words:** `RSRC1 = 0x002C0001`, `RSRC2 = 0x00000018`, `RSRC3 = 0x007F003F`, `RSRC4 = 0x00030000`

```text
BB0:
  s13 = exec_lo; exec_lo = s_wqm_b32(exec_lo)
  m0 = s12                                           ; prim_mask
  v2 = lds_param_load m0, attr0.x                    ; 0xCE0F0002
  v3 = lds_param_load m0, attr0.y                    ; 0xCE0F0103
  s14 = exec_lo
  v4 = v_interp_p10_f32_inreg v2, v0, v2 wait_exp:1
  v0 = v_interp_p10_f32_inreg v3, v0, v3 wait_exp:0
  s_delay_alu valu_dep_2
  v4 = v_interp_p2_f32_inreg v2, v1, v4              ; interpolated U
  v5 = v_interp_p2_f32_inreg v3, v1, v0              ; interpolated V
  exec_lo = s13
  v[0:3] = image_sample_lz v[4:5], s[0:7], s[8:11] dmask:0xf dim:2D ; 0xF07C0F04 0x08000004
  exec_lo = s14
  s_waitcnt vmcnt(0)
  v0 = v_cvt_pkrtz_f16_f32 v0, v1                    ; pack (R, G) -> fp16x2
  v2 = v_cvt_pkrtz_f16_f32 v2, v3                    ; pack (B, A) -> fp16x2
  exec_lo = s13
  exp mrt0 v0, v2, off, off compr done vm            ; FP16_ABGR export
  s_endpgm (+ 5x 0xBF9F0000 s_code_end)
```

---

## 4. 4-Case Compositor Suite & Authorized Live Usage

1. `nearest-rgba8-quad`: 128x128 `RGBA8Unorm` checkerboard+gradient, 1:1 nearest-neighbor (`tol=0`, exact).
2. `bgra8-scissor-quad`: 128x128 `BGRA8Unorm` stripes with scissor `(24, 16, 72, 80)` (`tol=0`, exact texels inside, untouched `0x11223344` outside).
3. `two-layer-premul-composite`: 128x128 `BGRA8Unorm` pass with Layer 0 opaque solid background + Layer 1 64x64 premultiplied semi-transparent textured foreground at `(32, 32, 64, 64)` (`PREMUL_SRCOVER`, `tol=1`).
4. `linear-scaled-pad-oob`: 50x50 `RGBA8Unorm` smooth gradient bilinear-scaled to 100x100 `BGRA8Unorm` (`pitch=512B`, 112B/row `0xA5` sentinel OOB padding check, `tol=2`).

Authorized live execution (ONLY after explicit owner approval):

```sh
./build/native_render_g05_probe --live --i-understand-live-gpu --suite
```

---

## 5. Offline Verification Evidence

Executed strictly offline with `nice -n 15 make -j2` (0 GPU submissions, 0 IOKit opens, 0 live mutations):

```text
$ nice -n 15 make -j2 check-native-render-g0-compile test-native-render-g0 check-native-render-g05-compile test-native-render-g05 check-native-render-g1-plan-compile test-native-render-g1-plan
check-native-render-g05-compile: OK (3 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)
test_native_render_g05: 339 passed, 0 failed
native_render_g05_probe: DRY-RUN (0 IOKit calls, 0 GPU submissions)
  quad_vs: ndw=62 exec=228B rsrc1=0x082C0001 rsrc2=0x00000018 rsrc3=0x003FFFFD rsrc4=0x023F0001 user_sgprs=12
  tex_ps:  ndw=31 exec=104B rsrc1=0x002C0001 rsrc2=0x00000018 rsrc3=0x007F003F rsrc4=0x00030000 user_sgprs=12
  DRY-RUN [nearest-rgba8-quad        ] PASS ib=535dw pkts=148 draws=1 attr_ring=1 ps_ic0=1 tex_inv=1 vgt_fl=1 sw_corner=0xFF200000 sw_center=0xFF208080 pad=0B(corrupt=0)
  DRY-RUN [bgra8-scissor-quad        ] PASS ib=535dw pkts=148 draws=1 attr_ring=1 ps_ic0=1 tex_inv=1 vgt_fl=1 sw_corner=0x11223344 sw_center=0xFF687C50 pad=0B(corrupt=0)
  DRY-RUN [two-layer-premul-composite] PASS ib=610dw pkts=166 draws=2 attr_ring=1 ps_ic0=1 tex_inv=1 vgt_fl=1 sw_corner=0xFF4080BF sw_center=0xFF607C7F pad=0B(corrupt=0)
  DRY-RUN [linear-scaled-pad-oob     ] PASS ib=535dw pkts=148 draws=1 attr_ring=1 ps_ic0=1 tex_inv=1 vgt_fl=1 sw_corner=0xFF0000F0 sw_center=0xFF7979B4 pad=11200B(corrupt=0)
native_render_g05_probe: DRY-RUN PASS (0 IOKit calls, 0 GPU submissions)
test-native-render-g05: OK (ASan+UBSan unit suite + dry-run probe + --live refusal gate, 0 GPU submissions)
test_native_render_g0: 293 passed, 0 failed
test-native-render-g0: OK (ASan+UBSan unit suite + dry-run probe + --live refusal gate, 0 GPU submissions)
test_native_render_g1_plan: 138 passed, 0 failed
test-native-render-g1-plan: OK (ASan+UBSan unit suite, 0 GPU submissions)
```
