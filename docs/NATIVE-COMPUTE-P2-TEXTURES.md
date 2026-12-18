# Native Compute P2: GFX11 T#/S# Descriptors & 2D LINEAR Texture Path

## Overview

Native Compute P2 adds the shared GFX11 (RDNA 3) texture (`T#`, 8-dword) and sampler (`S#`, 4-dword) descriptor builders along with RADV's exact 2-pass Set-0 mixed descriptor-table layout, and wires **plain 2D LINEAR textures + samplers** into NVMTLDriver's opt-in Native Compute backend (`NVMTL_COMPUTE_BACKEND=native`).

The GFX11 descriptor builders (`src/nmplugin/nvmtl_pm4_gfx11_tex.{h,c}`) are pure C11 with zero Vulkan, Objective-C, or IOKit dependencies so they can be shared directly by both Native Compute P2 and upcoming Native Render G0.

## Invariants & Safety Boundaries

- **Default path unchanged:** when `NVMTL_COMPUTE_BACKEND` is unset or `radv`, or in excluded processes (`WindowServer`, `loginwindow`, `CoreDisplay`, `Dock`, `WindowManager`), `nvmtl_vk_native_optin_process()` stays `0`. Zero descriptor work, zero staging allocations, and zero native runtime calls occur.
- **Wave32 hard interlock preserved:** all native dispatches remain strictly Wave32-validated (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` carrying `cswave32`, `vgpr_encoding_matches_wave32`, `CS_W32_EN`).
- **VMID A / VMID B isolation preserved:** every texture pixel backing buffer enters the VMID B arena and passes the VMID A poison check and 256-byte VA alignment check before any `T#` is materialized into the high-window Set-0 table BO.
- **Zero kernel changes:** `kKextBuild` stays `36`.
- **AIR compiler boundary:** `NVMTL_AIR_COMPILER=nir` remains pure-buffer only; when a dispatch binds textures, the AIR plan fails closed cleanly so the Native Set-0 texture path runs instead.
- **Fail-closed refusals:** any unsupported texture or sampler immediately latches `NVMTL_NATIVE_FALLBACK_TEXTURE` and falls back cleanly to RADV with zero native side effects:
  - Texture types other than plain `MTLTextureType2D` (1D, 1DArray, 2DArray, 2DMultisample, 2DMultisampleArray, 3D, Cube, CubeArray, TextureBuffer)
  - `mipmapLevelCount > 1`, `sampleCount > 1`, `arrayLength > 1`
  - Compressed, depth/stencil, `A8Unorm`, or unsupported pixel formats
  - IOSurface-backed, texture views/parents, buffer-backed/aliased, heap/sub-heap, swizzled, or non-CPU-accessible (`MTLStorageModePrivate`) textures
  - Custom border colors (`SQ_TEX_BORDER_COLOR_REGISTER`), depth-comparison samplers, `maxAnisotropy > 1`, or unnormalized pixel-coordinate samplers (which specialize the metal2vulkan shader variant)
  - SPIR-V descriptor arrays (`OpTypeArray` / `OpTypeRuntimeArray`), texel buffers (`Dim=Buffer`), non-2D/depth/arrayed/MSAA `OpTypeImage`, or bindings outside the supported Set-0 bands

## Architecture

### 1. GFX11 `T#` (`SQ_IMG_RSRC_WORD0..7`) & `S#` (`SQ_IMG_SAMP_WORD0..3`) Builders

Implemented in `src/nmplugin/nvmtl_pm4_gfx11_tex.{h,c}` and cross-checked bit-for-bit against Mesa (`src/amd/common/ac_descriptors.c`, `build/src/amd/common/amdgfxregs.h`, `src/amd/vulkan/radv_sampler.c`):

- **Supported 2D `SW_LINEAR` formats (`nvmtl_gfx11_tex_format`):**
  - `R8_UNORM` (1), `R8_UINT` (5), `RG8_UNORM` (14), `R16_FLOAT` (13)
  - `R32_FLOAT` (22), `R32_UINT` (20), `R32_SINT` (21)
  - `RGBA8_UNORM` (42), `BGRA8_UNORM` (42, `ZYXW` + `BC_SWIZZLE_ZYXW`)
  - `RGBA8_SRGB` (66), `BGRA8_SRGB` (66, `ZYXW` + `BC_SWIZZLE_ZYXW`)
  - `RGBA16_FLOAT` (57), `RGBA32_FLOAT` (63)
- **Alignment & bounds (fail-closed):**
  - `gpu_va` non-zero, 256-byte aligned, masked to 48-bit (`NVMTL_PM4_VA_MASK`)
  - `width`, `height` in `1..16384`
  - `row_pitch_bytes` non-zero, 256-byte aligned (GFX11 custom linear pitch requirement), `>= width * bpp`, multiple of `bpp`, and `pitch_pixels = row_pitch_bytes / bpp` in `1..16384`
  - `size_bytes >= (uint64_t)row_pitch_bytes * height` (overflow-safe)
- **GFX11 `T#` encoding:**
  - `WORD0`: `(va & VA_MASK) >> 8` (`tile_swizzle == 0` for `SW_LINEAR`)
  - `WORD1`: `BASE_ADDRESS_HI(va >> 40) | MAX_MIP_GFX11(0) | FORMAT_GFX10(fmt) | WIDTH_LO(w - 1)`
  - `WORD2`: `WIDTH_HI((w - 1) >> 2) | HEIGHT(h - 1)` (`RESOURCE_LEVEL` bit 31 is `0` on GFX11)
  - `WORD3`: `DST_SEL_X/Y/Z/W | BASE_LEVEL(0) | LAST_LEVEL_GFX10(0) | SW_MODE(0) | BC_SWIZZLE | TYPE(9 /* 2D */)`
  - `WORD4`: `DEPTH_GFX10(pitch_pixels - 1) | PITCH_MSB_GFX103((pitch_pixels - 1) >> 13) | BASE_ARRAY(0)`
  - `WORD5`: `PERF_MOD(4)` (`0x00400000`)
  - `WORD6..7`: `0` (linear uncompressed, no DCC)
- **GFX11 `S#` encoding:**
  - Matches `ac_build_sampler_descriptor(GFX11, ...)` and `radv_make_sampler_descriptor()`: wrap modes (`REPEAT`, `MIRRORED_REPEAT`, `CLAMP_TO_EDGE`, `MIRROR_CLAMP_TO_EDGE`, `CLAMP_TO_BORDER`), XY filters (`NEAREST`, `LINEAR`), mip filters (`NONE`, `NEAREST`, `LINEAR`), `TRUNC_COORD = (min == NEAREST && mag == NEAREST)`, 4.8 unsigned fixed `MIN_LOD`/`MAX_LOD` clamped to `[0, 15]`, `BORDER_COLOR_TYPE` (`TRANS_BLACK`, `OPAQUE_BLACK`, `OPAQUE_WHITE`).

### 2. RADV 2-Pass Set-0 Mixed Descriptor Layout

In `radv_CreateDescriptorSetLayout` (`src/amd/vulkan/radv_descriptor_set.c:100-233`), RADV sorts Set-0 bindings by binding number ascending, determines the alignment of the last sorted binding (`16` for buffers/samplers, `32` for GFX11 sampled/storage images), sets `first_alignment = (last_alignment == 32) ? 16 : 32`, and runs two layout passes:

1. Pass 0 places every binding whose alignment equals `first_alignment` (in ascending binding order).
2. Pass 1 places the remaining bindings (in ascending binding order).

`nvmtl_gfx11_set0_compute_layout()` and `nvmtl_pm4_write_set0_mixed_table()` implement this exact algorithm in pure C. The private `VkDescriptorSetLayout` created in `nvmtl_vk_native_compile_var()` passes the exact sorted Set-0 bindings declared by `p->native_spv` (`0..31` storage buffers, `32..63` sampled images, `160..175` samplers, `480..511` storage images), so the compiled Wave32 ISA reads every `V#`, `T#`, and `S#` at the exact byte offset materialized into the high-window Set-0 table BO (strided at `1024 B` per dispatch slot).

### 3. Driver & Async Runtime Wiring

- **`nvmtl_native_abi.h`:** parses `OpTypeImage` (verifying `Dim=2D`, `Depth=0`, `Arrayed=0`, `MS=0`), `OpTypeSampler`, and rejects `OpTypeArray`/`OpTypeRuntimeArray`. Classifies valid mixed Set-0 shaders as `NVMTL_NATIVE_ABI_SET0_MIXED` while preserving Stage 1C / Stage 2D eligibility behavior.
- **`nvmtl_compute_backend.h`:** appends `uint64_t dispatches_native_textures` to `NVMTLNativeComputeStats` and adds `nvmtl_native_compute_stats_note_textures()`.
- **`nvmtl_native_async.{h,c}`:** extends `nvmtl_native_async_dispatch` with `set0_mixed` + `set0_entries[]`, widens `NVMTL_NATIVE_ASYNC_TABLE_STRIDE` to `1024 B`, enforces VMID B ownership + VMID A poison + 256-byte VA alignment on texture buffers, materializes mixed Set-0 tables, and counts `dispatches_textures`.
- **`NVMTLObjects.m` & `nvmtl_vk.c`:**
  - `setTexture:atIndex:` and `setSamplerState:atIndex:` (and `lodMinClamp:lodMaxClamp:`) inspect texture/sampler eligibility in opt-in processes and record them into `nvmtl_drv_native_rec` (or latch `NVMTL_NATIVE_FALLBACK_TEXTURE`).
  - `nvmtl_vk_native_commit()` stages each bound 2D texture into a 256-byte-pitch-aligned linear host buffer via `nvmtl_vk_image_read()`, retains the `NVMTLTexture` across async flight, submits via `nvmtl_native_async_submit()`, and drains storage texture outputs back via `nvmtl_vk_image_write()` on retirement before freeing staging buffers and invoking user callbacks.

## Offline Validation Summary

All validation is strictly offline (CPU + ASan/UBSan + compile + descriptor-mask checks; zero live bundle/kext mutations and zero GPU submissions):

- `make check-native-compute-compile` (8 pure-C11 translation units, `-Wall -Wextra -Werror`)
- `make test-native-compute-backend` (ASan+UBSan: GFX11 `T#`/`S#` bitfields across all 13 formats, `PITCH_MSB_GFX103`, fail-closed refusals, RADV 2-pass Set-0 mixed offsets, SPIR-V ABI mixed/refusal classifier, mock async E2E mixed submission + VMID A poison rejection)
- `make check-stage3-air-nir-phase5`
- `make check-nmplugin-compile`
- `make check-native-compute-r3n`
- `make native-compute-metal-e2e-build` (compile-only: `tex_copy_f32` native path + `tex_array_copy_f32` fail-closed texture fallback)
- `python3 -B tests/test_nmplugin_descriptor_mask.py`
- Full `NVMTLDriver.bundle` link check into temporary staging directory (removed immediately after verification)

Hardware execution on Radeon 780M (`gfx1103`) is explicitly separate and requires owner approval.
