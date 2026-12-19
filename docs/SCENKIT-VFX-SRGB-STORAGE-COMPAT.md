# SceneKit / VFX / System App Graphics Compatibility Hardening (Item 174 / P5-5)

## Overview

This change hardens three GPU-path Vulkan compatibility gaps in `NVMTLDriver.bundle` (`src/nmplugin/`) surfaced during SceneKit / VFX and macOS system UI rendering:

1. **`MTLPixelFormatRGBA8Unorm_sRGB` (71) / `MTLPixelFormatBGRA8Unorm_sRGB` (81) + `MTLTextureUsageShaderWrite`**:
   - **Root cause**: Vulkan disallows `VK_IMAGE_USAGE_STORAGE_BIT` directly on sRGB formats unless the image is created with `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT` and a `VkImageFormatListCreateInfo` pairing `{sRGB, linear UNORM}` whose linear twin supports `VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT`. Previously `nvmtl_vk` stripped `VK_IMAGE_USAGE_STORAGE_BIT`, silently dropping shader writes.
   - **GPU-path fix**:
     - Added pure-C11 planner (`src/nmplugin/nvmtl_srgb_storage_compat.h`: `nvmtl_srgb_linear_twin`, `nvmtl_srgb_storage_decide`, `nvmtl_srgb_select_view`, `nvmtl_view_must_strip_storage`, `nvmtl_srgb_subview_storage_plan`).
     - Added `nvmtl_vk_srgb_extended_storage_ok()` in `src/nmplugin/nvmtl_vk.c` to probe `vkGetPhysicalDeviceImageFormatProperties2` with `MUTABLE_FORMAT | EXTENDED_USAGE` + `VkImageFormatListCreateInfo` for optimal-tiled non-MSAA sRGB images.
     - Kept the primary sRGB `VkImageView` (`nvk_image::view`) with `VkImageViewUsageCreateInfo` stripping `VK_IMAGE_USAGE_STORAGE_BIT` for sampled and render-attachment uses, and created a dedicated linear UNORM `nvk_image::storage_view` for `VK_DESCRIPTOR_TYPE_STORAGE_IMAGE` descriptors.
     - Wired `NVMTLTexture` (`-nvstorageview`, `_ownStorageView`, retired-backing cleanup, and `newTextureViewWithPixelFormat:` sRGB <-> linear UNORM subview planning) so storage bindings use `storage_view` while sampled/attachment paths keep sRGB decoding/encoding.
     - Preserved fail-closed guards: MSAA, compressed, A8-swizzled, linear/IOSurface-tiled, and unsupported-device formats do not enable mutable extended storage.

2. **Unbound Storage Texture Dummy Hardening (`g_dummyStex`)**:
   - **Root cause**: A single 2D `g_dummyStex` view was bound whenever a shader declared a storage texture slot without a bound writable texture, even for `1D`, `1DArray`, `2DArray`, `3D`, `Cube`, or `CubeArray` bindings. Additionally, `nvmtl_vk_zero_dummies()` leaked its temporary `VkCommandPool`, omitted `VK_ACCESS_SHADER_WRITE_BIT` on the `GENERAL` layout transition, and set `done = 1` before confirming completion.
   - **GPU-path fix**:
     - Allocated a dimension-matched dummy storage backing pool (`g_dummyStexPool[3]`: 1D, 6-layer Cube-compatible 2D, 3D) and per-dimension views (`g_dummyStexViews[7]`: `1D`, `1DArray`, `2D`, `2DArray`, `3D`, `Cube`, `CubeArray`).
     - Extracted per-slot `OpTypeImage` dimensions for storage bindings `480..607` (including descriptor arrays / runtime arrays) at graphics and compute pipeline creation (`nvmtl_spirv_stex_dims_impl`) into `nvk_pipeline::stex_dim`.
     - Tracked `last_stex_dim` per descriptor bindtable (`nvmtl_stex_dims_match`) so switching between pipelines with different unbound storage dimensions invalidates stale cached descriptor sets and rewrites the differing slots.
     - Fixed `nvmtl_vk_zero_dummies()` to zero/transition all pool layers with `VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT`, destroy the temporary command pool on all paths, and mark `done = 1` only after `vkWaitForFences` succeeds.

3. **Multi-Pipeline Render Encoder Switching (`G12`) & 4x MSAA + `DEPTH32F` State Isolation**:
   - **Root cause**: Binding a second render pipeline inside one `MTLRenderCommandEncoder` could carry stale graphics descriptor sets, tessellation patch topology, stencil-emulation / vertex-fetch state, or dynamic cull/viewport/scissor/depth-stencil/sample-location state across pipelines. Render passes using `LOAD` on attachments resting in `GENERAL` or `SHADER_READ_ONLY_OPTIMAL` (including 4x MSAA color + `DEPTH32F`) could enter the pass without an explicit pre-pass layout barrier.
   - **GPU-path fix**:
     - Added `nvmtl_g12_plan_switch()` in `nvmtl_srgb_storage_compat.h` and wired it into `nvmtl_vk_cmd_bind_pipeline()` (`nvmtl_vk.c`) along with `nvmtl_vk_cmd_reapply_sample_locations()`.
     - Re-synchronized dynamic cull, viewport, scissor, and depth/stencil state in `NVMTLObjects.m:setRenderPipelineState:` on `G12` second-pipeline switches.
     - Added pre-pass `LOAD` layout transitions (`nvmtl_pass_load_needs_pre_barrier`) in `nvmtl_vk_cmd_begin_pass_impl()` for color and depth/stencil attachments resting in `GENERAL` or `SHADER_READ_ONLY_OPTIMAL`, and widened `nvmtl_vk_cmd_prepare_sampled_image()` destination stages to cover vertex, fragment, and compute shaders.

## Offline Verification

All checks below are CPU-only / offline and do **not** execute live GPU submissions or mutate any live system files:

- `make test-nmplugin-srgb-storage-compat` (ASan + UBSan, synthetic C11 unit tests covering all three areas)
- `make test-nmplugin-srgb-storage-wiring` (Python static wiring and no-blocklist audit)
- `make check-nmplugin-compile` & `src/nmplugin/build.sh` (full `NVMTLDriver` bundle compile + link check to a temporary directory)
- Existing nmplugin regression suites (`test_nmplugin_desc_array`, `test_nmplugin_tess_synth`, `test_nmplugin_tess_wiring`, `test_nmplugin_surface_epoch`, `test_nmplugin_render_pass_integrity`, `test_nmplugin_multisample_copy_guard`)
- `python3 .github/scripts/privacy_audit.py` (0 violations)

> **Hardware Validation Status**: Live Radeon 780M GPU verification (staging/signing `NVMTLDriver.bundle` and re-testing SceneKit / VFX / System Settings) is intentionally deferred pending owner-authorized hardware deployment.
