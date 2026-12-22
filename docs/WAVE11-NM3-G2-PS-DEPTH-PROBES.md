# Wave 11 W11-NM3 (Item 237) — G2 PS AIR→NIR Compile Fix, Opt-In Depth/MSAA VMID-B Backing, Diagnostic Logging & Probe Completion

Branch: `AgnoyZ/wave11-nm3-g2-ps-compile-depth-probes` (strictly offline CPU validation; no `--live`, no system/EFI/AuxKC/NVRAM/config mutations, no live hardware acceptance claim).
`kKextBuild` remains **36** (`src/phxbringup/v2/PhxV2Tables.h`, untouched). `libnullarc_air_nir.dylib` keeps the **exact 6 exported symbols** and **exact 3 `/usr/lib` dependencies** (`libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib`).

## 1. Root Cause & Fix: Wave 10B 4/4 PS Graphics ABI v2 Compile Reject

During Wave 10B Stage S2 on the 780M host, all 4 vertex shader AIR→NIR compiles succeeded while all 4 probe fragment shaders (`g2_solid_fs`, `g2_premul_fs`, `g2_mrt_fs`, `g2_textured_fs`) failed with `g2_last_error = "PS Graphics ABI v2 compile rejected"`, and the loader error string was discarded inside `g1_rt_loader_compile`.

### Exact root cause
Apple's Metal frontend flattens a `[[stage_in]]` struct containing `float4 position [[position]]` into fragment parameter 0 carrying **both** `!"air.position"` and `!"air.arg_unused"` metadata whenever the fragment body does not read `in.position`. In `tools/stage3_air_nir_poc/air_nir_frontend.c`, argument scanning set `sh->ps_uses_frag_coord = true` (and likewise `ps_uses_front_face` / `ps_uses_sample_mask_in`) unconditionally without checking `m->is_arg_unused`. That forced `SPI_BARYC_CNTL = 0x00000000` (`POS_FLOAT_LOCATION = 0`) instead of `0x00020000`, causing `nvmtl_air_nir_gfx_layout_validate()` to reject all 4 probe PS shaders with:

```text
rc=-5 reason=8 (sanity_gate) diag="PS SPI_BARYC_CNTL must be 0x00020000 for interpolated inputs"
```

### Compiler & G2 runtime fixes
1. **`tools/stage3_air_nir_poc/air_nir_frontend.c`**:
   - Gated `sh->ps_uses_frag_coord`, `sh->ps_uses_front_face`, and `sh->ps_uses_sample_mask_in` on `if (!m->is_arg_unused)`.
   - Made `load_named_arg()` fail closed if a shader body ever tries to read an `air.arg_unused` built-in.
   - Shaders that genuinely consume `[[position]]` (e.g., `gfx_ps_rounded_rect_mask.ll`) keep `SPI_PS_INPUT_ENA = 0x00000F02` and `SPI_BARYC_CNTL = 0x00000000` unchanged.
2. **Secondary G2 probe shader blockers uncovered offline**:
   - **0-buffer textured PS (`g2_textured_fs`)**: real `g2_textured_fs` declares 0 constant buffers + 1 texture + 1 sampler (`n_buffers = 0`, `desc_table_sgpr_offset = 0`, `user_sgprs = 2`). Updated the 3 G2 runtime PS validators (`nvmtl_native_render_g2_runtime.c`) to accept `desc_table_sgpr_offset == 2u * n_buffers` and `user_sgprs >= 2u * n_buffers + 2u` for `n_buffers >= 0`, while preserving fail-closed checks on non-contiguous offsets and missing `n_textures`.
   - **Stage-in VS (`g2_stage_in_vs`) + `MTLVertexFormatUChar4`**:
     - `nvmtl_g1_runtime_validate_vs()` (`src/nmplugin/nvmtl_native_render_g1_runtime.c`) now gates the classic `0xBE8E010C` `dw[0]` check on `num_inputs == 0 && n_buffers <= 1 && n_scalars == 0` (matching `nvmtl_air_nir_gfx_layout.c`), allowing `g2_stage_in_vs` (`dw[0] = 0xBFB50003`).
     - Added `NVMTL_G2_MTL_VFMT_UCHAR4` (`3`) → `NVMTL_G2_VBO_FMT_R8G8B8A8_UINT` → GFX11 `V_008F0C_GFX11_FORMAT_8_8_8_8_UINT` (`46`) in `nvmtl_native_render_g2.{h,c}` and `nvmtl_native_render_g2_runtime.{h,c}`.
3. **All 6 probe shaders + 5 VS+PS pairs verified offline** against the rebuilt `libnullarc_air_nir.dylib`:
   - `g2_vbo_vs + g2_solid_fs`, `g2_vbo_vs + g2_premul_fs`, `g2_vbo_vs + g2_mrt_fs`, `g2_vbo_vs + g2_textured_fs`, and `g2_stage_in_vs + g2_premul_fs` all compile (`rc = 0`), pass `nvmtl_air_nir_gfx_layout_validate()`, pass `nvmtl_g2_runtime_validate_shader_invariants()`, emit complete GFX11 PM4 IBs, and pass `nvmtl_g2_runtime_validate_ib_invariants()`.

## 2. Diagnostic Error Propagation & Opt-In `NVMTL_RENDER_G2_LOG=1`

- `src/nmplugin/nvmtl_native_render_g1_runtime.{h,c}` adds `nvmtl_g1_runtime_last_compile_error()`, preserving the exact loader `rc`, `reason`, and diagnostic string (`err` / `res.diagnostic`) or validator rejection detail in thread-local storage.
- `src/nmplugin/nvmtl_native_render_g2_runtime.{h,c}` propagates the exact detail into `nvmtl_g2_runtime_last_compile_error()` and `nvmtl_g2_runtime_last_error()` (`"PS Graphics ABI v2 compile rejected: <detail>"`), and adds `NVMTL_RENDER_G2_LOG=1` (exact `"1"`, default OFF) plus a test-injectable log hook (`nvmtl_g2_runtime_set_log_hook`).
- When `NVMTL_RENDER_G2_LOG=1` is active, refusals emit `nvmtl-g2: refuse mask=0x... reason=...` and `nvmtl_vk_native_render_g2_commit()` logs `nvmtl_g2_runtime_last_error()` via `nvlog()` with no `DYLD_INSERT_LIBRARIES` required. Default behavior (env unset) remains completely silent.

## 3. Opt-In 64 KiB-Aligned VMID-B Backing for G2 Depth & 4x MSAA Color

Wave 10B Stage S2 recorded `g2_fallback_depth_unaligned_or_linear = 2` (`depth_d32f_overlap`, `stencil_mrt`) and unbacked device-private `msaa4x_resolve` textures (`_backBuf == nil`, `gpu_va = 0`).

### Design (zero RADV regression when `NVMTL_RENDER_G2` is unset)
1. **Pure-C planner (`nvmtl_g2_runtime_plan_surface_backing`)**:
   - `MTLPixelFormatDepth32Float` (1x 2D or 4x 2DMultisample): eligible, `SW_MODE = 24` (`SW_64KB_Z_X`), 64 KiB-aligned Z plane.
   - `MTLPixelFormatDepth32Float_Stencil8` (1x 2D): eligible, split into **two independent 64 KiB-aligned planes** (Z plane + S8 plane, `SW_MODE = 24`), honoring GFX11 DB's separate Z/stencil base registers.
   - `MTLPixelFormatDepth16Unorm`, `MTLPixelFormatDepth24Unorm_Stencil8`, standalone `Stencil8`, 4x `Depth32Float_Stencil8`, mipmapped/array/3D, and allocations > 64 MiB: **strictly fail-closed** (`eligible = 0`).
   - 4x MSAA color (`RGBA8Unorm`, `RGBA8Unorm_sRGB`, `BGRA8Unorm`, `RGBA16Float`, `RGBA32Float`): eligible, 256-byte-aligned linear row pitch, 64 KiB-aligned total size (`SW_MODE = 0`).
2. **Gated VMID-B allocator (`nvmtl_vk_native_buf_create_g2_surface`)**:
   - Returns `NULL` immediately unless `nvmtl_vk_native_render_g2_optin_process()` is active (`NVMTL_RENDER_BACKEND=native`, exact `NVMTL_RENDER_ALLOW_PROC`, `NVMTL_RENDER_G2=1`, kill switch unset).
   - Allocates 64 KiB-aligned VMID-B `nvmtl_native_buf` BOs, verifies alignment and size, zero-fills, marks `BOTH_CLEAN`, and releases via `nvmtl_vk_native_buf_owner_released()` in `-[NVMTLTexture dealloc]` (also excluded from idle purge).
3. **Pass capture & runtime validation (`NVMTLDevice.m`, `NVMTLObjects.m`, `nvmtl_native_render_g2_runtime.c`)**:
   - `NVMTLTexture` attaches `_g2NativeBuf` (Z or 4x MSAA color) and `_g2StencilNativeBuf` (split S8 for `Depth32Float_Stencil8`) on creation when G2 opt-in is active.
   - `nvmtl_g2_fill_color_att` binds `_g2NativeBuf` when `_backBuf == nil` and always captures `resolveTexture`; `nvmtl_g2_fill_depth_plane` / `nvmtl_g2_runtime_capture_pass` bind `_g2NativeBuf` + split `_g2StencilNativeBuf` (`stencil_separate = 1`); `setFragmentTexture` pins buffer-backed `_nativeBuf` into `_g2Cap`.
   - `g2_rt_encode_pass_internal` accepts `DEPTH32_FLOAT_STENCIL8` **only** when `stencil_separate == 1` with two distinct 64 KiB-aligned VAs (`z_gpu_va != stencil_gpu_va`); unsplit or aliased combined `DEPTH32_FLOAT_STENCIL8` continues to fail closed (`NVMTL_G2_FB_DEPTH_UNALIGNED_OR_LINEAR`).

## 4. Probe & Test Suite Fixes

- **`tools/metal_native_render_g2_probe.m`**: wired `multi_pipeline_state` (opaque draw 0 + premul src-over pipeline switch + left/right viewport+scissor state switches → exact `(64, 128, 191, 255)`) and `vertex_descriptor_stage_in` (16-byte interleaved `float3 pos` + `uchar4 color` via `MTLVertexDescriptor` → `g2_stage_in_vs` + `g2_premul_fs` → exact `(64, 128, 191, 255)`) into `live_main` (`scenes=12 checks=13 gpu_calls=13`).
- **`.gitignore` & `tests/fixtures/stage3_air_nir/`**: un-ignored `tests/fixtures/stage3_air_nir/*.ll` so the 4 Wave 10 MIT fixtures are tracked in git, and added 2 synthetic MIT Wave 11 regression fixtures (`gfx_ps_unused_position.ll`, `gfx_ps_unused_position_tex0buf.ll`).
- **`tests/test_wave10_air_nir_multibuf_fc.py`**: added `NVMTL_AIR_NIR_DYLIB` override, read-only `/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib` fallback, and canonical fixture path resolution so real-dylib tests run with **0 skipped** whenever a dylib is present (and also verify the new Wave 11 unused-`air.position` fixtures when a rebuilt dylib is supplied).

## 5. Offline Verification Scope

All checks were executed strictly offline (CPU/ASan/UBSan/Python/offline builds only; zero `--live` GPU runs, zero system mutations):

- `libnullarc_air_nir.dylib` rebuilt into `/tmp` and verified: **exact 6 exported symbols**, **exact 3 `/usr/lib` dependencies** (`libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib`).
- `NVMTLDriver.new` built offline into `/tmp` via `src/nmplugin/build.sh`.
- `tests/test_native_render_g2_runtime.c` (ASan/UBSan): mock suite + real-dylib bridge suite (including Wave 11 surface-backing planner, split `DEPTH32_FLOAT_STENCIL8`, 0-buffer textured PS, `UChar4` `stage_in` VS, and `NVMTL_RENDER_G2_LOG` hook).
- `tests/test_metal_native_render_g2_probe.py`: zero-warning compile + offline modes + `live_main` wiring checks.
- `tests/test_wave10_air_nir_multibuf_fc.py`: 8/8 PASS, **0 SKIPPED** (both default fallback and rebuilt dylib).
- `tools/nullarc_offline_ci.py --jobs 2`: **0 FAIL / 0 TIMEOUT / 0 SKIPPED**.
- `.github/scripts/privacy_audit.py --diff origin/main...HEAD`: **0 violations**.

Live 780M GPU acceptance (rebuilding/staging `libnullarc_air_nir.dylib` + `NVMTLDriver.bundle` and running `metal_native_render_g2_probe --live --i-understand-live-gpu`) remains an explicit owner-gated follow-up outside this offline PR.
