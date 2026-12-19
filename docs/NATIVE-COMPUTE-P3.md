# Native Compute P3: GFX11 Storage Texture UAV Store, AIR→NIR P2/P3 ABI Bridge & `llama.cpp`/`MLX` Operator Patterns

**Status:** Offline-verified (CPU + ASan/UBSan + synthetic Metal API P3 probe offline modes; **0 live GPU submissions**). Live Radeon 780M hardware execution requires explicit owner approval.

---

## 1. Overview & Safety Gates

Native Compute P3 builds on Native Compute P2 (`docs/NATIVE-COMPUTE-P2.md`) and AIR→NIR Phase 12 while keeping default `unset`/`radv` and all P0/P1/P2 paths byte-for-byte unchanged. All new fields on `nvmtl_native_async_set0_entry`, `nvmtl_native_async_dispatch`, and `nvmtl_pm4_set0_mixed_entry` are additive and zero-initialized by existing callers.

1. **GFX11 2D / 2D-Array Storage Texture (UAV Image Store)** (`src/nmplugin/nvmtl_pm4_gfx11_tex.*`, `src/nmplugin/nvmtl_native_compute_p3.*`):
   - Builds and validates 8-dword GFX11 writable storage SRDs (`SQ_IMG_RSRC_WORD0..7`) for `MTLTextureType2D` (`SQ_RSRC_IMG_2D = 9`) and `MTLTextureType2DArray` (`SQ_RSRC_IMG_2D_ARRAY = 13`, `ARRAY_LEN = 1..8192`, `DEPTH = array_len - 1`).
   - Admitted writable formats (6): `RGBA8Unorm`, `BGRA8Unorm`, `RGBA16Float`, `RGBA32Float`, `R32Float`, `R32Uint`.
   - Strict fail-closed refusal before writing any output dword (`nvmtl_pm4_write_gfx11_uav_tex_srd()`):
     - Read-only textures (`writable == 0`)
     - Direct sRGB formats (`RGBA8_SRGB`, `BGRA8_SRGB`) without a linear UNORM twin
     - Unsupported formats (e.g., `R8_UNORM`, `RG8_UNORM`, `R16_FLOAT`, `R32_SINT`, compressed BC/ASTC)
     - MSAA (`sample_count > 1` or `TEX_TYPE_2D_MS`)
     - Multi-mip (`mip_levels > 1`)
     - Unsupported types (`INVALID`, `1D`, `3D`, `Cube`)
     - Misaligned VA (`!= 256 B`), misaligned pitch (`!= 256 B` or not a multiple of bpp), non-canonical 2D-Array pitch, or misaligned/non-canonical slice stride (`!= row_pitch * height`)
     - Out-of-bounds backing buffer (`size_bytes < slice_stride * layers`)
   - Extends Set-0 mixed descriptor tables with `NVMTL_SET0_DESC_SAMPLED_IMAGE_ARRAY` (32 B, align 32) and `NVMTL_SET0_DESC_STORAGE_IMAGE_ARRAY` (32 B, align 32), plus `u.tex_array` / `u.uav` entries.

2. **Post-UAV-Store L1/L2 Coherency**:
   - Every dispatch that writes a storage UAV texture (`has_uav_store`, `STORAGE_IMAGE_ARRAY`, strict P3 `STORAGE_IMAGE`, or AIR `access_write == 1`) automatically forces a GFX11 coherency sequence before any subsequent dispatch and, when `require_trailing_flush` / `p3_uav_trailing_flush` is set, after the final dispatch before the `0xFFFF1000` tail:
     1. `PKT3_EVENT_WRITE(CS_PARTIAL_FLUSH)` (`0xC0004600, 0x0407`) — drains all in-flight compute waves.
     2. `PKT3_ACQUIRE_MEM` (`0xC0065800`, `GCR_CNTL = 0x0000C381` = `GLI_INV | GLK_INV | GLV_INV | GL1_INV | GL2_INV | GL2_WB`) — writes back GL2 and invalidates TCP/GL1/GL2 so subsequent compute, blit, or host readback passes observe fresh image stores.

3. **Pure-C11 AIR→NIR + P2/P3 ABI Bridge** (`nvmtl_native_p3_air_prepare()`):
   - Links `nvmtl_air_nir_compiled` + `nvmtl_air_nir_bindings` (buffers, scalars, overflow arg-table, 2D/2D-Array SRV/UAV/Sampler Set-0 table) directly with P2 dynamic threadgroup LDS (`COMPUTE_PGM_RSRC2.LDS_SIZE`, 512-byte blocks, `<= 64 KiB`) and atomics coherency gating.
   - Enforces Wave32 compute interlock (`compiled->wave_size == 32`, never weakened; Wave64 on NN shaders fails closed) and validates every AIR `access_write == 1` slot through `nvmtl_pm4_write_gfx11_uav_tex_srd()`.

4. **`llama.cpp` / `MLX` ML/LLM Operator Dispatch Patterns**:
   - **RMSNorm / Softmax** (`NVMTL_P3_PATTERN_RMSNORM_SOFTMAX`): 2D/1D grid + dynamic Threadgroup LDS reduction + chained dispatch barrier.
   - **Quantized Matmul / GEMV** (`NVMTL_P3_PATTERN_QUANT_MATMUL`): multi-buffer read-only weights + output buffer + 2D `TGID_X_EN | TGID_Y_EN` + `TIDIG_COMP_CNT >= 1` + Wave32 pin.
   - **Batched Token / MoE Indirect** (`NVMTL_P3_PATTERN_MOE_INDIRECT`): 2+ consecutive `PKT3_DISPATCH_INDIRECT` (`0xC0021602`, 3-payload 64-bit VA), zero `PKT3_SET_BASE`, shared atomic counters + coherency, single EOP fence.
   - **2D / 2D-Array Image Filter UAV** (`NVMTL_P3_PATTERN_UAV_IMG_FILTER`): sampled input SRD + writable storage UAV SRD + post-UAV-store L1/L2 coherency flush.

### Environment Opt-In & Kill-Switch Matrix

| Variable | Value | Behavior |
|---|---|---|
| `NVMTL_COMPUTE_BACKEND` | unset / `radv` (default) | Native compute & P3 completely **OFF** (100% RADV). |
| `NVMTL_COMPUTE_BACKEND` | `native` | Enables P0/P1 opt-in native compute (non-excluded processes). |
| `NVMTL_COMPUTE_P3` | `1` (with `NVMTL_COMPUTE_BACKEND=native`) | Enables P3 storage UAV store, AIR P2/P3 bridge, and LLM pattern telemetry (`nvmtl_vk_native_p3_optin_process()`). |
| `NVMTL_NO_NATIVE_COMPUTE` | `1` | Master kill-switch; overrides all opt-in variables and forces RADV. |
| `NVMTL_COMPUTE_WAVE_SIZE` | `32` | Preserved RDNA 3 Wave32 compute interlock (never weakened). |

Excluded system processes (such as `WindowServer`, `Dock`) remain permanently excluded.

---

## 2. Writable UAV Storage Format Matrix

| `nvmtl_gfx11_tex_format` | GFX11 `FORMAT` | bpp | 2D | 2D-Array | Notes |
|---|---|---|---|---|---|
| `RGBA8_UNORM` | `42` | 4 | Yes | Yes | Identity swizzle (`X,Y,Z,W`) |
| `BGRA8_UNORM` | `42` | 4 | Yes | Yes | Swizzle `Z,Y,X,W` + `BC_SWIZZLE_ZYXW` |
| `RGBA16_FLOAT` | `57` | 8 | Yes | Yes | FP16 HDR storage |
| `RGBA32_FLOAT` | `63` | 16 | Yes | Yes | FP32 HDR storage |
| `R32_FLOAT` | `22` | 4 | Yes | Yes | Single-channel FP32 |
| `R32_UINT` | `20` | 4 | Yes | Yes | Single-channel u32 |
| `RGBA8_SRGB` / `BGRA8_SRGB` | `66` / `67` | 4 | **Refused** | **Refused** | Direct sRGB without linear UNORM twin (`NVMTL_GFX11_UAV_ERR_FORMAT_SRGB`) |
| All other formats | — | — | **Refused** | **Refused** | `NVMTL_GFX11_UAV_ERR_FORMAT_UNSUPPORTED` |

---

## 3. Key Files & Telemetry

- `src/nmplugin/nvmtl_pm4_gfx11_tex.h/.c`: `nvmtl_pm4_write_gfx11_uav_tex_srd()`, `nvmtl_gfx11_uav_validate()`, `nvmtl_gfx11_tex_format_uav_writable()`, 2D-Array Set-0 mixed table kinds.
- `src/nmplugin/nvmtl_native_compute_p3.h/.c`: `nvmtl_native_p3_emit_uav_coherency()`, `nvmtl_native_submit_batch_p3()`, `nvmtl_native_p3_air_prepare()`, `nvmtl_native_p3_audit_ib()`, `nvmtl_native_p3_verify_pattern()`, `nvmtl_native_p3_enabled_env()`, `nvmtl_vk_native_p3_optin_process()`.
- `src/nmplugin/nvmtl_native_async.h/.c`: additive P3 UAV/coherency fields and automatic inter-dispatch + trailing post-UAV-store flush emission; counters `dispatches_p3_uav`, `p3_uav_coherency_flushes`.
- `src/nmplugin/nvmtl_native_driver.h`: `nvmtl_vk_native_p3_optin_process()` declaration.
- `src/nmplugin/build.sh`: compiles and links `nvmtl_native_compute_p3.o` into `NVMTLDriver.new`.
- `tools/metal_native_compute_p3_probe.m` & `tests/test_metal_native_compute_p3_probe.py`: MIT-licensed offline Metal API P3 probe covering `rmsnorm_softmax`, `quant_matmul_gemv`, `moe_indirect_batch`, and `uav_image_filter`.
- `tests/test_native_compute_p3.c`: ASan+UBSan offline C11 test suite (312 checks).

---

## 4. Offline Verification Commands (Zero GPU Submissions)

```sh
nice -n 15 make -j2 check-native-compute-compile
nice -n 15 make -j2 test-native-compute-backend
nice -n 15 make -j2 test-native-compute-p2
nice -n 15 make -j2 test-native-compute-p3
nice -n 15 make -j2 test-metal-native-compute-p2-probe
nice -n 15 make -j2 test-metal-native-compute-p3-probe
nice -n 15 make -j2 check-nmplugin-compile
python3 -B .github/scripts/privacy_audit.py
```

### Future Owner-Approved Live Hardware Execution (Do NOT run unapproved)

```sh
xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Metal -framework Foundation \
    tools/metal_native_compute_p3_probe.m -o build/tools/metal_native_compute_p3_probe

NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_P3=1 NVMTL_COMPUTE_WAVE_SIZE=32 \
    build/tools/metal_native_compute_p3_probe --live --i-understand-live-gpu
```
