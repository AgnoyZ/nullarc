# Wave 16 W16-NM2 — G2 Draw / Pipeline / Format / Clear / T# Coverage (Item 266)

- **Track:** W16-NM2 (exclusive ownership: `nvmtl_native_render_g2*`, `nvmtl_native_render_g1_exec*`,
  `nvmtl_native_async*`, `nvmtl_pm4_gfx11_tex*`, `nvmtl_pm4_gfx11_render*`, `tools/metal_native_render_g2_probe.m`,
  G2 tests, this doc).
- **Status:** 100 % offline C11 implementation + ASan/UBSan tests. Zero live GPU submissions, zero kext/EFI/AuxKC/
  NVRAM/bundle changes, `kKextBuild=36` untouched, Wave32 interlock untouched, default-OFF opt-in gates unchanged.
- **Not in scope (deferred to Wave 17):** 4x MSAA native resolve (`0x800` / `sample_count != 1` stays strictly
  fail-closed), indirect draw PM4, geometry/mesh/tessellation, dual-source blend, argument buffers, VS textures.

## 1. Deliverables summary

| Area | Change |
| --- | --- |
| Color clears | G0 solid fullscreen clear now supports **1x** `RGBA8Unorm`, `BGRA8Unorm`, `RGBA8Unorm_sRGB`, `BGRA8Unorm_sRGB`, `R8Unorm`, `RG8Unorm`, `RGBA16Float`, `RGBA32Float`, and **MRT0..MRT3** clears (one standalone G0 clear segment per RT with `LoadActionClear`). `NVMTL_G2_FB_UNSUPPORTED_CLEAR` remains for non-finite clear values / MSAA. |
| sRGB clear math | `CB_COLOR0_INFO.NUMBER_TYPE = NUMBER_SRGB (6)`, `SX_PS_DOWNCONVERT = SX_RT_EXPORT_8_8_8_8`, `SX_BLEND_OPT_EPSILON = 0` for sRGB. Linear clear float32 values are exported through the same `v_cvt_pkrtz_f16_f32` FP16_ABGR path RADV's meta clear shader uses, then the CB applies linear→sRGB encoding on write — matching RADV golden behavior for the same `VkClearColorValue`. |
| HDR / 32F clear | `RGBA16Float` uses `CB COLOR_16_16_16_16 / NUMBER_FLOAT` with FP16_ABGR export (same as RADV). `RGBA32Float` uses a new checked-in 32-bit FP32 solid PS (`SPI_SHADER_32_ABGR`, `v_mov_b32 v0..v3, s0..s3` + `exp mrt0 v0..v3 done`) so float32 clear values are written without an intermediate FP16 quantization. |
| MRT 3/4 | `NVMTL_G2_RUNTIME_MAX_COLOR_TARGETS` 2 → 4; contiguous RT0..RTn capture/encode validation; `g2_rt_validate_shader_meta` generalised to require per-MRT `SPI_SHADER_COL_FORMAT = 4` (`0x44/0x444/0x4444`) and `CB_SHADER_MASK = 0xF` per target (`0xFF/0xFFF/0xFFFF`). Per-target blend/write-mask/clear emission already looped over 4 in `g2.c`. |
| Vertex formats | `nvmtl_g2_vbo_format_t` expanded from 9 → 34 formats with a single source-of-truth decoder `nvmtl_g2_vbo_format_info()` used by both the V# builder and runtime validator: Float1, Half2/3/4, Short2/3/4 (+Normalized), UChar2/3 (+Normalized), UShort2/3/4 (+Normalized), Int2/3/4, UInt2/3/4, UChar4/UShort2 existing. 3-component formats use the 4-component GFX11 format code with `DST_SEL=(X,Y,Z,1)` (Mesa `ac_vtx_format_info` convention) and exact 3/6/12-byte element footprints. |
| Sampled T# breadth | `nvmtl_g1_exec_encode_tex_desc` now strictly fails closed on `mip_count > 1`, `sample_count > 1`, unsupported `tex_type` (2D_MS/3D/CUBE/1D), array metadata on non-array types, or array lengths > 8192 — previously silently ignored. Adds 2D-array T# (`SQ_RSRC_IMG_2D_ARRAY`, `DEPTH = layers-1`, canonical linear pitch) and an explicit-format builder `nvmtl_g1_exec_encode_tex_desc_ex` for RGBA32F, R16F, RG16F, R32F, BGR10A2Unorm, BGRA8/RGBA8 sRGB and sampleable linear Depth32Float/Depth16Unorm. |
| Compare samplers | `nvmtl_gfx11_sampler_desc.depth_compare_func` + `nvmtl_g1_exec_encode_sampler_desc_ex()` encode GFX11 `SQ_IMG_SAMP_WORD0.DEPTH_COMPARE_FUNC` (MTLCompareFunction raw 1..7). Enable/function mismatch fails closed. G2 capture adds `nvmtl_g2_runtime_capture_set_frag_sampler_compare()`. |
| LineStrip | `NVMTL_G2_PRIM_LINESTRIP` emitted via `VGT_PRIMITIVE_TYPE = 3`; `VGT_GS_OUT_PRIM_TYPE` is now derived per topology (`POINTLIST=0`, `LINESTRIP=1`, `TRISTRIP=2`, matching RADV `radv_cmd_buffer.c:257-259`) instead of always TRISTRIP; validator enforces parity. |
| Limits | `NVMTL_G2_MAX_DRAWS` 64 → 256, `NVMTL_G2_RUNTIME_MAX_PIPELINES` 32 → 128, `NVMTL_NATIVE_ASYNC_IB_DWORDS` 16384 → 32768 (aligned with `NVMTL_G2_RUNTIME_MAX_IB_DWORDS = 32768`). Per-draw descriptor arrays in the encoder are heap-allocated. |
| Shader pool | `NVMTL_NATIVE_ASYNC_MAX_SHADERS` 256 → 1024 with safe LRU eviction: when full, the least-recently-used shader that was registered before the current submit epoch **and** is not referenced by any queued/submitted slot IB (`PGM_LO = va >> 8` scan) is freed and its BO recycled. In-flight shaders are never freed; exhaustion with no safe candidate fails closed cleanly. `nvmtl_native_async_stats.shaders_evicted` added. |
| Depth bias | Remains strictly fail-closed (`NVMTL_G2_FB_UNSUPPORTED_STATE`); `PA_SU_POLY_OFFSET_*` encoding was not live-verified and is left for a dedicated wave. |

## 2. Frozen cross-track interfaces for W16-NM3

1. **I-1 (Function Constants):**
   - `nvmtl_g2_runtime_pipeline` has two trailing additive fields: `const void *fc_specs; uint32_t fc_specs_len;`
     (`fc_specs_len` = count of `nullarc_air_nir_fc_spec_t` entries; default NULL/0 keeps existing callers unchanged).
   - `nvmtl_g2_runtime_set_pipeline_fc(cap, fc_specs, fc_specs_len)` deep-copies specs onto the current pipeline or
     stages them for the next `nvmtl_g2_runtime_capture_set_pipeline()` call; NULL/0 clears; malformed count marks
     the capture ineligible with `NVMTL_G2_FB_SHADER_COMPILE_REJECT`.
   - When FC specs are present, the encode path calls `nvmtl_air_nir_compile_graphics_g2_ex(air, opts, specs,
     count, NULL, ...)` (via `nvmtl_g2_runtime_compile_graphics_air_fc`) instead of the hook/direct path; NULL/0
     uses the existing path unchanged.
2. **I-2 (Color surface backing planner):**
   - `nvmtl_g2_runtime_plan_surface_backing()` now returns `eligible=1, is_depth=0, has_stencil=0,
     align_bytes=256, sw_mode=0, pitch_bytes=align(width*bpp,256), primary_bytes=pitch_bytes*height,
     secondary_bytes=0` for 1x 2D `R8Unorm`, `RG8Unorm`, `RGBA8Unorm`, `RGBA8Unorm_sRGB`, `BGRA8Unorm`,
     `BGRA8Unorm_sRGB`, `RGBA16Float`, `RGBA32Float`, capped at 64 MiB. 4x MSAA (`sample_count != 1`), arrays,
     mip chains, 3D and unsupported formats still return 0. Depth plans (D32F/D32F_S8/D16) are unchanged.
3. **I-3 (Exact fail mask):**
   - `uint32_t nvmtl_g2_runtime_last_fail_mask(const nvmtl_g2_runtime_capture *cap)` returns the exact encode-time
     refusal bitmask recorded on the capture (or the calling thread's last refusal mask when `cap == NULL` / the
     capture has not recorded one). A successful encode clears the capture's recorded mask to 0.

## 3. Fail-closed / safety invariants preserved

- 4x MSAA / any `sample_count != 1`, 4x resolve, MRT resolve, depth/stencil resolve, indirect draws, tessellation,
  geometry/mesh shaders, dual-source blend, framebuffer fetch, storage writes, depth bias, VS textures, non-linear
  (tiled) sampled textures, mip chains (`mip_count > 1`), MSAA sampled textures, 3D/cube/1D textures, custom border
  color, anisotropy > 1, and non-finite clear values all remain fail-closed.
- GFX11 invariants unchanged: Wave32 VS/PS, `SPI_PS_INPUT_ENA/ADDR` double invariant, `SPI_BARYC_CNTL = 0x00020000`,
  `PA_CL_VPORT_YSCALE = -h/2`, DB `SW_64KB_Z_X (24)` + 64 KiB alignment, split PWS/fence `RELEASE_MEM`, `s_endpgm`
  with trailing `s_code_end` padding preserved on upload.
- Default-OFF gate (`NVMTL_RENDER_BACKEND=native`, `NVMTL_RENDER_ALLOW_PROC`, `NVMTL_RENDER_G2=1`,
  `NVMTL_RENDER_G2_AIR_NIR=1`) unchanged.

## 4. Offline verification

All commands were run under `nice -n 15` (no `sudo`, no live probes, no GPU submits):

```sh
make check-native-render-g2-runtime-compile
make check-native-render-g2-compile
make check-nmplugin-compile                      # full ObjC umbrella + nvmtl_vk.c syntax check
make build/tests/test_native_render_g2 build/tests/test_native_render_g2_runtime build/tests/test_native_render_g2_probe
ASAN_OPTIONS=detect_leaks=0 ./build/tests/test_native_render_g2                # 182 passed
ASAN_OPTIONS=detect_leaks=0 ./build/tests/test_native_render_g2_runtime        # 948 passed (offline hook)
ASAN_OPTIONS=detect_leaks=0 NVMTL_G2_TEST_DYLIB=/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib \
    ./build/tests/test_native_render_g2_runtime                                # 1174 passed (real dylib bridge, no GPU)
ASAN_OPTIONS=detect_leaks=0 ./build/tests/test_native_render_g2_probe          # 235 passed
ASAN_OPTIONS=detect_leaks=0 ./build/tests/test_native_render_g0                # 293 passed
ASAN_OPTIONS=detect_leaks=0 ./build/tests/test_native_render_g1_runtime        # 301 passed
cc -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
   -Isrc/nmplugin tests/test_wave16_nm2_g2_core.c \
   src/nmplugin/nvmtl_native_render_g2.c src/nmplugin/nvmtl_native_render_g1_exec.c \
   src/nmplugin/nvmtl_pm4_gfx11_render.c src/nmplugin/nvmtl_pm4_gfx11_render_ext.c \
   src/nmplugin/nvmtl_pm4_gfx11_tex.c src/nmplugin/nvmtl_pm4_compute.c \
   src/nmplugin/nvmtl_native_render_g1_plan.c -lm -o build/tests/test_wave16_nm2_g2_core
ASAN_OPTIONS=detect_leaks=0 ./build/tests/test_wave16_nm2_g2_core               # 171 passed
cc -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
   -Isrc/nmplugin tests/test_wave16_nm2_g2_async_pool.c \
   src/nmplugin/nvmtl_native_async.c src/nmplugin/nvmtl_pm4_compute.c \
   src/nmplugin/nvmtl_pm4_gfx11_tex.c src/nmplugin/nvmtl_native_runtime.c \
   -lpthread -lm -o build/tests/test_wave16_nm2_g2_async_pool
ASAN_OPTIONS=detect_leaks=0 ./build/tests/test_wave16_nm2_g2_async_pool        # 2066 passed
python3 -B tests/test_wave16_nm2_g2_contract.py
python3 -B tests/test_nmplugin_metal_capabilities.py                           # 87/87
python3 -B .github/scripts/privacy_audit.py                                    # 0 violations
```

### Known integration follow-ups for the final Wave 16 integration step

These two pre-existing tests pin the old shader-pool size and are outside W16-NM2's file ownership:

1. `tests/test_wave14e_shader_pool_and_surfshare_exit.py:68` asserts the literal
   `#define NVMTL_NATIVE_ASYNC_MAX_SHADERS    256u`; it must accept `1024u` (or match the new define).
2. `tests/test_native_compute_backend.c:3827` defines `HOST_MOCK_MAX_BOS 512`; filling the 1024-entry pool needs
   the mock BO table raised (e.g. 2048). Its capacity/refusal expectations then pass unchanged because a
   never-submitted pool still fails closed at capacity.

No Makefile / `tools/nullarc_offline_ci.py` edits were made (shared wiring left to the integration step).
