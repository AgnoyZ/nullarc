# Native Render G1 — WindowServer Metal Compositor Architecture Plan & Eligibility Contract (Item 128)

**Status:** Offline architecture plan, pure-C11 eligibility/barrier/batch contract (`nvmtl_native_render_g1_plan.{h,c}`), and ASan+UBSan unit test suite complete. **Zero live system mutations, zero GPU submissions, zero `WindowServer` modifications.**

Base: `origin/main` (`1ee24f4`). Builds directly on:
- `docs/WINDOWSERVER-NATIVE-RENDER-AUDIT.md` (WindowServer live hotspot profile & G0/G1 ROI audit),
- `docs/NATIVE-RENDER-G0-PROTOTYPE.md` (standalone GFX11 `IP_GFX` PM4 encoder, NGG-VS/PS ABI, `SW_LINEAR` CB0, PWS flush),
- `docs/NATIVE-RENDER-G05-TEXTURED-QUAD.md` (GFX11 `IP_GFX` textured quad compositor prototype with `T#`/`S#` Set-0 descriptors & premul/srcAlpha blend),
- `src/nmplugin/nvmtl_pm4_gfx11_tex.{h,c}` (shared GFX11 `T#`/`S#` and Set-0 mixed descriptor-table builders),
- `docs/STAGE3-AIR-NIR-PHASE7.md` & `src/nmplugin/nvmtl_air_nir_abi.h` (Stage 3 AIR → NIR → ACO Wave32 compiler dylib),
- `docs/BUILD36-DCN-ZC.md` & `docs/WINDOWSERVER-OPT-AUDIT.md` (selector 22/23 zero-copy display present & exact-receipt ordering).

---

## 1. Executive Summary

| Dimension | Finding / Contract |
| --- | --- |
| **Goal** | Define the exact fail-closed contract, barrier model, Stage 3 graphics compiler ABI extension, and phased rollout required to move macOS 26 `WindowServer` / CoreAnimation desktop compositing off Vulkan/RADV onto NullArc's direct GFX11 (`gfx1103` Phoenix) `PHX_AMDGPU_HW_IP_GFX` native render engine, while keeping RADV as a bit-exact, zero-crash fallback. |
| **Kernel prerequisite** | **Zero kernel changes required.** `PhxBringup` v2 (`kKextBuild == 36`) already adopts GFX ring `q[1]` (`phx-startup=31`), routes selector 7 `PHXN_SEL_SUBMIT` with `PHX_AMDGPU_HW_IP_GFX (0)` to `q[1]`, and retires sequences across both queues via selector 8 `PHXN_SEL_WAITSEQ`. |
| **Driver-side WindowServer footprint** | Per `docs/WINDOWSERVER-NATIVE-RENDER-AUDIT.md`, `NVMTLDriver` accounts for **23.9%** of all active `WindowServer` CPU (`33.4%` of main thread, ~1.46 ms/60 Hz frame): texture import/wrap **31.3%**, render state/pipeline/bind **29.5%**, draws **24.4%**, dealloc **5.5%**, commit **4.1%**, samplers **3.2%**, CB **1.8%**, plus **42** background pump samples. |
| **Tiered G1 coverage** | **G1a** (fixed 2D compositor passes: solid fill, textured quad, premul/srcAlpha blend, viewport/scissor, `BGRA8`/`RGBA8` linear IOSurface) targets an estimated **~55–70%** of simple desktop composite draws. **G1b** (Stage 3 AIR → NIR → ACO VS+PS for rounded-rect clip, Gaussian blur / backdrop filters, A8/R8 glyph masks, `BGR10A2Unorm` 10-bit SDR & `RGBA16Float` EDR/tonemap) pushes compositor draw coverage to **~90–95%+**, leaving only exotic/3D/MSAA/depth-stencil/dual-source passes on RADV. |
| **Safety invariant** | Default backend is strictly **`radv`**. `WindowServer`, `loginwindow`, `CoreDisplay`, `Dock`, and `WindowManager` are **never** opted in unless `NVMTL_RENDER_BACKEND=native` (or `shadow`), `NVMTL_RENDER_ALLOW_PROC` contains an exact process-name match (wildcards `*`/`all`/`1` are rejected fail-closed), and kill switch `NVMTL_NO_NATIVE_RENDER` is not `1`. Wave32 interlock (`wave_size == 32`) is enforced on every draw. |

---

## 2. Read-Only Audit of WindowServer's Real Metal Render Surface (`src/nmplugin/`)

Audited `src/nmplugin/NVMTLObjects.m` (`-[NVMTLRenderCommandEncoder nvmtlBuildPass:]`, `setRenderPipelineState:`, `drawPrimitives:`, `drawIndexedPrimitives:`, `setFragmentTexture:atIndex:`, `setFragmentSamplerState:atIndex:`, `setViewport:`, `setScissorRect:`, `setBlendColorRed:...`, `endEncoding`), `src/nmplugin/NVMTLDevice.m` (`nvmtl_pixfmt`, `nvmtl_blend_from`, `nvmtlNewSurfaceTexture`, `newRenderPipelineStateWithDescriptor:`), `src/nmplugin/nvmtl_vk.c` (`nvmtl_make_render_pass`, `NVMTL_RP_LIGHT`, `NVMTL_FBFETCH_WS`), `src/nmplugin/NVMTLEventSync.m` (`nvmtl_ws_mark_pending`, `nvmtl_ws_part_landed`, `nvmtl_ws_publish_part_receipt`), `src/nmplugin/nvmtl_surf_share.{h,c}`, and `src/nmplugin/nvmtl_surface_keep.h`.

### 2.1 RenderPass Attachments & Load/Store Actions

| Metal Feature | WindowServer / CoreAnimation Usage on macOS 26 | Current RADV Path (`NVMTLObjects.m` / `nvmtl_vk.c`) | Native Render G1 Disposition |
| --- | --- | --- | --- |
| **Color attachment count** | Predominantly **1** (`colorAttachments[0]`, display backbuffer or intermediate layer surface). Occasional 0-attachment or MRT in apps, rare in compositor. | `NVMTL_NCOL = 8`; builds single-subpass `VkRenderPass`. | **G1a/G1b:** strictly `color_attachment_count == 1`. Multi-RT or 0-RT fails closed (`NVMTL_G1_FB_MULTI_COLOR_ATTACH`). |
| **Primary SDR formats** | `MTLPixelFormatBGRA8Unorm` (Vk 44, bpp 4), `MTLPixelFormatBGRA8Unorm_sRGB` (Vk 50), `MTLPixelFormatRGBA8Unorm` (Vk 37), `MTLPixelFormatRGBA8Unorm_sRGB` (Vk 43). | Mapped in `NVMTLDevice.m:788-794`. | **G1a supported** as both CB0 color target (`COLOR_8_8_8_8`, `SWAP_ALT`/`SWAP_STD`, `NUMBER_UNORM`/`NUMBER_SRGB`) and sampled `T#`. |
| **10-bit SDR & EDR/HDR formats** | `MTLPixelFormatBGR10A2Unorm` (Vk 58, IOSurface `'l10r'`, Item 47 10-bit SDR scanout), `MTLPixelFormatRGBA16Float` (Vk 97, bpp 8, CoreAnimation wide-gamut / backdrop / EDR intermediate buffers). | Mapped in `NVMTLDevice.m:797,807`; `'l10r'` exported as `PHXN_SS_FMT_BGR10A2 (3)`. | **G1b supported** (gated behind `allow_g1b = 1` until `COLOR_2_10_10_10` / `COLOR_16_16_16_16` CB0 + `SX_PS_DOWNCONVERT` modes are verified bit-exact). Refused in G1a (`NVMTL_G1_FB_UNSUPPORTED_FMT`). |
| **Mask / glyph textures** | `MTLPixelFormatA8Unorm` (red-lane emulated on Vulkan), `MTLPixelFormatR8Unorm`, `MTLPixelFormatRG8Unorm`. | `NVMTLDevice.m:1883` remaps A8 alpha to red lane (`ta8`). | **G1a/G1b sampled-only** via `T#` (`SQ_SEL_0/0/0/X` swizzle for `A8Unorm`, `NVMTL_GFX11_IMG_FMT_8_UNORM`). Rendering *into* `A8Unorm` stays on RADV initially. |
| **`loadAction`** | `MTLLoadActionClear` (fresh display frame / scratch layer), `MTLLoadActionLoad` (partial dirty-rect damage updates), `MTLLoadActionDontCare` (full-surface overwrite; `NVMTLObjects.m:2980` preserves contents like Apple GPU). | Encoded in `_pass.load` bitmask (`NVMTL_LOAD_COLOUR(0)`). | **G1a/G1b:** `Load` and `DontCare` bind CB0 directly; `Clear` emits a G0-proven fullscreen opaque clear triangle as draw 0 (`requires_clear_draw = 1`). |
| **`storeAction`** | `MTLStoreActionStore` (display & offscreen layers), `MTLStoreActionDontCare` (transient passes). | Handled in `VkRenderPass` attachment storeOp. | **G1a/G1b:** `Store` and `DontCare` supported. `MultisampleResolve` / `StoreAndMultisampleResolve` / custom depth store fail closed (`NVMTL_G1_FB_UNSUPPORTED_LOAD_STORE` + `NVMTL_G1_FB_MSAA`). |

### 2.2 Depth/Stencil, MSAA, and Framebuffer Fetch

- **Pure 2D color-only passes (majority of desktop compositing):** CoreAnimation's 2D layer compositor draws pre-sorted back-to-front windows, Dock icons, menu bar, and backdrop rectangles with `depthAttachment.texture == nil`, `stencilAttachment.texture == nil`, and `sampleCount == 1`. These qualify directly for G1.
- **Depth/Stencil passes:** Used for 3D transforms (`CATransform3D` perspective intersections), arbitrary non-rect clip paths via stencil mask, or 3D apps. **Fail closed** (`NVMTL_G1_FB_DEPTH_STENCIL`).
- **MSAA & Custom Sample Positions:** `NVMTLObjects.m:2941-2958` supports `getSamplePositions:count:` and MSAA resolve textures (`_pass.res[i]`). WindowServer rarely uses MSAA on the root display backbuffer (native 2560×1600 / 2x HiDPI backing). Any `sampleCount > 1`, resolve texture, or custom sample position **fails closed** (`NVMTL_G1_FB_MSAA`).
- **Framebuffer Fetch (`[[color(n)]]`):** Already **disabled by default in WindowServer** (`nvmtl_vk.c:3611`, opt-in via `NVMTL_FBFETCH_WS=1`). Any pipeline declaring `fetch_mask != 0` **fails closed** (`NVMTL_G1_FB_FRAMEBUFFER_FETCH`).

### 2.3 Vertex / Fragment Shader Archetypes & Estimated Draw Breakdown

Based on CoreAnimation's Metal compositor pipeline families observed in `NVMTLObjects.m` traces and the 5-second `WindowServer` sample (`drawIndexedPrimitives:` 46 samples vs `drawPrimitives:` 7 samples — ~87% indexed quad draws):

| Archetype | Tier | Metal Binding Shape | Estimated Share of Desktop Compositor Draws* | Native G1 Strategy |
| --- | --- | --- | --- | --- |
| **Solid color fill** (clear, backdrop rect, window chrome) | **G1a** | Quad/triangle VS + constant RGBA PS (user SGPRs `s0..s3`) | ~10–15% | Fixed checked-in GFX11 Wave32 ACO ISA (proven in G0) |
| **Textured 2D quad** (window IOSurface blit, Dock icon, wallpaper, video overlay) | **G1a** | Indexed quad VB (pos + UV) + 1× `T#` + 1× `S#` + optional opacity scalar | ~45–55% | Fixed checked-in GFX11 Wave32 NGG-VS + textured PS (G0.5) |
| **Textured quad + A8/R8 clip or glyph mask** | **G1b** | 2× `T#` (color + A8/R8 mask) + `S#` + premul modulate | ~10–15% | G1b fixed shader or Stage 3 AIR → NIR VS+PS |
| **Rounded-rect SDF clip / corner radius / border** | **G1b** | Analytic SDF fragment math + frag uniform bytes + 0–1× `T#` | ~10–15% | Stage 3 AIR → NIR → ACO VS+PS |
| **Gaussian blur / backdrop material filter** | **G1b** | Separable H/V multi-tap `air.sample_texture_2d` loop + weights buffer | ~5–10% | Stage 3 AIR → NIR → ACO VS+PS (uses Phase 7 2D texture frontend) |
| **Color-space conversion / HDR-SDR tonemap** | **G1b** | 3×3 matrix / transfer function LUT / `RGBA16Float` ↔ `BGRA8`/`BGR10A2` | ~3–5% | Stage 3 AIR → NIR → ACO VS+PS |
| **Arbitrary / 3D / dual-source LCD subpixel / custom CIFilter** | **RADV** | Dual-source blend, depth/stencil, MSAA, storage writes, visible functions | ~5–10% | Fail-closed RADV fallback |

*\*Estimated ranges pending live read-only census via `NVMTL_RENDER_BACKEND=shadow` (Phase 1 below). As noted in `docs/WINDOWSERVER-NATIVE-RENDER-AUDIT.md` §7, exact percentages must be measured by the shadow profiler on the live desktop before activating G1a on `WindowServer`.*

### 2.4 Texture Bindings, Samplers, Viewport, Scissor & Blend States

- **IOSurface Zero-Copy Layout (`NVMTLDevice.m:1407-1446`):**
  - Hot WindowServer textures are **host-backed `SW_LINEAR` IOSurfaces** (`_hostOn == YES`, 256-byte row-pitch alignment, retained across frames by `nvmtl_surface_keep` with 500 ms grace / 64 entries / 256 MiB cap).
  - Native G1 binds these surfaces directly in **VMID B** (`nvmtl_g1_surface_desc.tiling == NVMTL_G1_TILING_LINEAR_IOSURFACE`, `row_pitch_bytes % 256 == 0`, `vmid_b_va % 256 == 0`, `alloc_bytes >= row_pitch_bytes * height`).
  - Optimal-tiled RADV private images (`NVMTL_G1_TILING_OPTIMAL_TILED`) and CPU private-copy surfaces (`NVMTL_G1_TILING_PRIVATE_COPY`) **fail closed** (`NVMTL_G1_FB_TILED_SURFACE`).
- **Samplers (`nvmtl_sampler_desc.h`, `nvmtl_pm4_gfx11_tex.h`):**
  - WindowServer predominantly uses `nearest` or `linear` min/mag filters with `clamp_to_edge` (occasional `repeat` / `clamp_to_border` transparent black), `maxAnisotropy == 1`, no comparison mode, no custom border colors.
  - All map 1:1 to `nvmtl_pm4_write_gfx11_sampler()` (`SQ_IMG_SAMP_WORD0..3`). Anisotropy > 1, compare samplers, and custom border colors fail closed (`NVMTL_G1_FB_UNSUPPORTED_SAMPLER`).
- **Viewport & Scissor (`NVMTLObjects.m:3488-3500`):**
  - Single viewport (`PA_CL_VPORT_*`) and single scissor rect (`PA_SC_VPORT_SCISSOR_0_TL/BR`, `PA_SC_GENERIC_SCISSOR_TL/BR`), updated per dirty rect / clipped window layer (`setScissorRect:`).
  - Supported dynamically per draw in G1a with state diffing in `nvmtl_g1_plan_batch()`.
- **Blend States (`NVMTLDevice.m:1836-1910`, `nvmtl_pm4_gfx11_render.h:476-480`):**
  - **G1a:** `OPAQUE` (`blendingEnabled == NO`), `PREMUL_SRCOVER` (`One / OneMinusSrcAlpha`, `Add` — CoreAnimation's primary compositing mode, `CB_BLEND0_CONTROL = 0x65010501`), `SRC_ALPHA_OVER` (`SrcAlpha / OneMinusSrcAlpha`, alpha `One / OneMinusSrcAlpha`, `0x65010504`), full `RGBA` write mask (`0xF`).
  - **G1b:** adds `CONST_ALPHA_OVER` (`BlendColor` / `BlendAlpha` via `CB_BLEND_RED/GREEN/BLUE/ALPHA` registers + `PS_PARTIAL_FLUSH` on constant color changes).
  - **RADV fallback:** dual-source (`Source1*`), partial color write masks (`!= 0xF`), `Min`/`Max`/`Subtract`, or custom blend factor combinations (`NVMTL_G1_FB_UNSUPPORTED_BLEND`).

### 2.5 Synchronization with `PhxAccel` Zero-Copy Display Present & `IP_GFX` Queue Ordering

On the live stack (`debug.phx_surfshare=1`, `debug.nvaccel_iop=1`, `debug.nvaccel_iop_flip=1`, `debug.phxfb_zerocopy=1`, `debug.phxfb_zc_async=1`):

1. **Exact-Receipt Display Contract (`NVMTLEventSync.m`, `nvmtl_surf_share.h`, `docs/BUILD36-DCN-ZC.md`):**
   - `PhxSurfaceShare::Arm` requires that the submit ticket (`seq`) come from the **same `IOAccelPhxNativeClient` connection** that exported/imported the writable shared `Bo` for `(surfaceID, plane, generation)`.
   - `PhxAccel` waits on selector-22 pending/ready marks (`debug.nvaccel_surface_gpu_marks`) and flips only after selector-23 `ARM` + `COMPOSITE` advances the surface version using the exact submit receipt.
   - **G1 Architecture Requirement:** To render directly into a display-bound IOSurface on `IP_GFX`, the native VMID B client MUST hold a valid selector-23 shared `Bo` import/export grant (`surfshare_bound == 1`, `generation != 0`) on its own `PhxNativeClient` connection so `ARM`/`COMPOSITE` names the native `IP_GFX` submit sequence number. If a display target lacks this binding, `nvmtl_g1_classify_pass()` **fails closed** with `NVMTL_G1_FB_SURFSHARE_UNBOUND` and falls back to RADV.
2. **Same-Queue (`q[1]`) Ordering & Cross-VMID Coherency:**
   - Both RADV (VMID A) and Native Render G1 (VMID B) submit to `PhxBringup` scheduler GFX ring `q[1]` via selector 7, sharing global monotonic sequence numbers (`Scheduler::submit`).
   - However, VMID A and VMID B maintain **separate GPUVM page tables** and independent userspace submit queues. Therefore:
     - **VMID A Poison Isolation:** Every RADV GPU VA is treated as poison; `nvmtl_g1_check_vmidb_va()` refuses any VA matching a known VMID A address (`NVMTL_G1_FB_VMID_A_POISON`).
     - **RADV → Native Boundary:** When a command buffer has a prior RADV encoder, a `MTLSharedEvent` wait, or binds a surface with `last_owner == NVMTL_G1_OWNER_RADV`, `nvmtl_g1_plan_barriers()` emits `NVMTL_G1_BARRIER_RADV_TO_NATIVE_DRAIN` (wait RADV `seqno` + host/cache sync) followed by `NVMTL_G1_BARRIER_PRE_PASS_ACQUIRE_MEM`.
     - **Native → RADV Boundary:** When a following RADV encoder or `MTLSharedEvent` signal exists in the same command buffer, `nvmtl_g1_plan_barriers()` emits `NVMTL_G1_BARRIER_POST_PASS_CB_RELEASE` (`FLUSH_AND_INV_CB_META` + PWS `RELEASE_MEM` `0x8070352D` + `ACQUIRE_MEM`) followed by `NVMTL_G1_BARRIER_NATIVE_TO_RADV_HANDOFF` (wait native `IP_GFX` `seqno` before submitting the following RADV part).
     - **Inter-Draw RAW Hazard:** If draw *i* samples the same IOSurface/VMID B VA written by draw *< i* (or the pass's `LOAD_CLEAR` quad), `nvmtl_g1_plan_barriers()` inserts `NVMTL_G1_BARRIER_INTER_DRAW_CB_GL2_RAW` before draw *i*.

---

## 3. Standalone C11 G1 Contract Module (`nvmtl_native_render_g1_plan.{h,c}`)

Implemented strictly offline in pure C11 (`-std=c11 -Wall -Wextra -Werror`, zero ObjC/Vulkan/IOKit/Mesa dependencies):

| File | Purpose |
| --- | --- |
| `src/nmplugin/nvmtl_native_render_g1_plan.h` | Public structs (`nvmtl_g1_gate_config`, `nvmtl_g1_surface_desc`, `nvmtl_g1_render_pass_desc`, `nvmtl_g1_draw_desc`, `nvmtl_g1_pass_verdict`, `nvmtl_g1_barrier_plan`, `nvmtl_g1_batch_plan`, `nvmtl_g1_telemetry`), 22-bit `NVMTL_G1_FB_*` fail-closed fallback bitmask, and pure-C11 APIs. |
| `src/nmplugin/nvmtl_native_render_g1_plan.c` | Gate/allowlist parser (`nvmtl_g1_parse_gate_env`), per-draw & per-pass fail-closed classifiers (`nvmtl_g1_classify_draw`, `nvmtl_g1_classify_pass`), barrier & coherency planner (`nvmtl_g1_plan_barriers`), state-diff batch estimator (`nvmtl_g1_plan_batch`), and telemetry histogram recorder. |
| `tests/test_native_render_g1_plan.c` | Offline ASan+UBSan test suite (138 assertions) verifying all gate/allowlist/kill-switch rules, eligible G1a/G1b multi-layer compositor passes, all 21 active fallback bits individually & combined, inter-draw RAW & cross-backend barriers, and telemetry accounting. |

### 3.1 Environment Gate Contract

| Environment Variable | Values | Default | Behavior |
| --- | --- | --- | --- |
| `NVMTL_RENDER_BACKEND` | `radv` \| `shadow` \| `native` | `radv` | `radv`: unchanged RADV path. `shadow`: runs classifier + telemetry profiler on live render passes while executing 100% on RADV. `native`: executes eligible passes on native `IP_GFX`, falling back fail-closed to RADV per pass. Any unrecognized spelling fails closed to `radv`. |
| `NVMTL_RENDER_ALLOW_PROC` | Comma-separated exact `getprogname()` list | unset | **Required** for critical system processes (`WindowServer`, `loginwindow`, `CoreDisplay`, `Dock`, `WindowManager`). Wildcards (`*`, `all`, `ALL`, `1`, `any`, glob chars) invalidate the entire allowlist and force `radv` fail-closed. |
| `NVMTL_NO_NATIVE_RENDER` | `1` | unset | Immediate kill switch; checked first and forces `radv` regardless of all other settings. |

---

## 4. Stage 3 AIR → NIR → ACO Graphics Contract (Extending `nvmtl_air_nir_abi.h` for G1b)

Today `libnullarc_air_nir.dylib` (`NVMTL_AIR_NIR_ABI_VERSION == 1`) compiles **compute (`stage == 1`)** shaders only (`nvmtl_air_nir_abi.h:59`), achieving **62.4%** pure-buffer coverage on release Mesa plus opt-in 2D compute texture/sampler lowering (`Phase 7`). Moving from **G1a** (fixed 2D solid/textured quads) to **G1b** (arbitrary CoreAnimation rounded-rect, Gaussian blur, mask, and tonemap shaders) requires a clean **ABI v2** extension without breaking compute ABI v1.

### 4.1 Required Compiler Frontend & Lowering Additions (`tools/stage3_air_nir_poc/` — Future PR)

1. **AIR Metadata & Stage Entry Points (`MESA_SHADER_VERTEX`, `MESA_SHADER_FRAGMENT`):**
   - Parse `!air.vertex` and `!air.fragment` metadata nodes alongside `!air.kernel`.
   - Map `air.vertex_id` → `nir_load_vertex_id_zero_base`, `air.instance_id` → `nir_load_instance_id`, `[[stage_in]]` vertex inputs → `nir_load_input` (lowered to V# vertex-fetch or pull-model buffer loads), and `[[position]]` / user varyings → `nir_store_output` (`VARYING_SLOT_POS`, `VARYING_SLOT_VAR0..N`).
   - Map `[[position]]` fragment input → `nir_load_frag_coord`, interpolated varyings → `nir_load_interpolated_input` (`PERSP_CENTER` / `LINEAR_CENTER` / `FLAT`), `air.discard_fragment` → `nir_demote`, and color outputs → `nir_store_output` (`FRAG_RESULT_DATA0`).
   - Reuse Phase 7's 2D texture/sampler frontend (`air.sample_texture_2d`, `air.read_texture_2d`, `air.get_width_texture_2d`, `air.get_height_texture_2d`), adding implicit-derivative `nir_texop_tex` (automatic LOD in fragment shaders) alongside explicit `nir_texop_txl`.
2. **GFX11 NGG-VS & PS NIR Lowering + ACO Compilation:**
   - **Vertex Stage (`MESA_SHADER_VERTEX` → `AC_HW_NEXT_GEN_GEOMETRY_SHADER`):**
     - Run `ac_nir_lower_ngg_nogs` targeting `GFX11`, `CHIP_PHOENIX`, `wave_size = 32`, `can_cull = false` (simplest passthrough NGG for 2D quads), `export_prim_id = false`, emitting `exp prim` + `exp pos0` + `exp param0..K`.
     - Compile via `aco_compile_shader` (Wave32) and export `RSRC1_GS..RSRC4_GS`, `SPI_VS_OUT_CONFIG`, `SPI_SHADER_POS_FORMAT`, `VGT_SHADER_STAGES_EN`, `GE_CNTL`, and the exact `vs_output_param_map` (mapping `VARYING_SLOT_VARi` → param index `0..K`).
   - **Fragment Stage (`MESA_SHADER_FRAGMENT` → `AC_HW_PIXEL_SHADER`):**
     - Run `ac_nir_lower_ps_early` + `ac_nir_lower_ps_late` targeting `GFX11`, `CHIP_PHOENIX`, `wave_size = 32`, `bc_optimize_for_persp`, `color_export_format = V_028714_SPI_SHADER_FP16_ABGR` (for `BGRA8`/`RGBA8`/`RGBA16F`) or `SPI_SHADER_32_ABGR` / `SPI_SHADER_2_10_10_10` (for `BGR10A2Unorm`).
     - Enforce GFX11 invariant: `SPI_PS_INPUT_ENA` / `SPI_PS_INPUT_ADDR` non-zero (at least `PERSP_CENTER_ENA = 0x2`).
     - Export `RSRC1_PS..RSRC4_PS`, `SPI_PS_IN_CONTROL`, `SPI_PS_INPUT_ENA/ADDR`, `SPI_PS_INPUT_CNTL_0..K`, `SPI_SHADER_COL_FORMAT`, `DB_SHADER_CONTROL` (early-Z / `KILL_ENABLE` when discard is used), and Set-0 `T#`/`S#`/uniform buffer `arg_slots`.

### 4.2 Proposed `nvmtl_air_nir_abi.h` v2 Graphics Extension (Backward-Compatible Design)

```c
/* Proposed ABI v2 additions (illustrative contract — not yet implemented in nvmtl_air_nir_abi.h): */
#define NULLARC_AIR_NIR_STAGE_COMPUTE  1u
#define NULLARC_AIR_NIR_STAGE_VERTEX   2u  /* Lowered to GFX11 NGG-VS (HW GS/ES stage), Wave32 */
#define NULLARC_AIR_NIR_STAGE_FRAGMENT 3u  /* Lowered to GFX11 PS stage, Wave32 */

typedef struct {
    uint32_t rsrc4;                    /* SPI_SHADER_PGM_RSRC4_{GS,PS} (new for GFX11 graphics) */
    uint32_t spi_vs_out_config;        /* VS: VS_EXPORT_COUNT / NO_PC_EXPORT */
    uint32_t spi_ps_input_ena;         /* PS: interpolant enables (non-zero on GFX11) */
    uint32_t spi_ps_input_addr;        /* PS: interpolant addresses */
    uint32_t spi_ps_in_control;        /* PS: NUM_INTERP | PS_W32_EN */
    uint32_t spi_shader_col_format;    /* PS: MRT0 export format (FP16_ABGR / 32_ABGR) */
    uint32_t db_shader_control;        /* PS: KILL_ENABLE / Z_ORDER */
    uint32_t n_ps_input_cntl;          /* PS: count of SPI_PS_INPUT_CNTL_i entries */
    uint32_t ps_input_cntl[16];        /* PS: OFFSET | FLAT_SHADE mapping to VS param exports */
    uint32_t has_discard;              /* 1 if shader executes nir_demote */
    uint32_t uses_fbfetch;             /* 1 -> fail-closed to RADV in G1 */
} nullarc_air_nir_gfx_meta;
```

**Linkage invariant:** The dylib continues to export only minimal C symbols (`-exported_symbols_list`), enforces `wave_size == 32`, validates NIR with zero ACO diagnostics, and fails closed to RADV on any unsupported AIR intrinsic, geometry/tessellation stage, or varying mismatch between VS and PS.

---

## 5. Phased Rollout & Zero-Crash WindowServer Safety Gates

| Phase | Target Process | Mode & Gate | Exit Criteria (Must ALL Pass Before Advancing) | Rollback |
| --- | --- | --- | --- | --- |
| **Phase 0 (Done / Ready)** | Standalone `native_render_g0_probe` + G0.5 textured quad probe | Offscreen `--live --i-understand-live-gpu` (0 WindowServer touch) | Byte-exact (`tol=0` opaque, `<=1 LSB` premul/srcAlpha) on `BGRA8`/`RGBA8` solid + textured quad; zero fault/reset/hang sysctls; measured native encode+submit CPU clearly below RADV per-draw cost. | Standalone binary; no live driver touch. |
| **Phase 1 — Shadow Profiler** | `WindowServer` (opt-in) | `NVMTL_RENDER_BACKEND=shadow` + `NVMTL_RENDER_ALLOW_PROC=WindowServer` | **Zero native GPU execution** (100% RADV). Runs `nvmtl_g1_classify_pass()` + `nvmtl_g1_telemetry` on live desktop sessions to measure exact G1a / G1b pass eligibility % and top `fallback_reason_hist[]` blockers. Confirms G1a eligibility is high enough to justify G1 ROI. | Unset env var (`NVMTL_NO_NATIVE_RENDER=1`). |
| **Phase 2 — Offscreen Metal Test App** | Dedicated Metal test harness (`native_render_g1_test`) | `NVMTL_RENDER_BACKEND=native` + `NVMTL_RENDER_ALLOW_PROC=native_render_g1_test` | Multi-layer premul textured quads, dynamic scissor/viewport, `LOAD_CLEAR`/`LOAD_LOAD`, inter-draw RAW hazard, and mixed Native↔RADV encoders in one CB match RADV reference images bit-for-bit under ASan/UBSan and on 780M hardware with 0 faults. | Unset env var; test binary only. |
| **Phase 3 — Opt-In Single-Pass WindowServer (G1a)** | `WindowServer` (explicit opt-in) | `NVMTL_RENDER_BACKEND=native` + `NVMTL_RENDER_ALLOW_PROC=WindowServer` (`allow_g1b=0`, kill switch `NVMTL_NO_NATIVE_RENDER=1` ready) | Selector-23 VMID B IOSurface import + native `IP_GFX` exact-receipt `ARM`/`COMPOSITE` proven with 0 `zc_present_refused`, 0 `zc_faults`, 0 `hang_kills`, 0 visual defects across typing/Dock/menus/drag/video; measurable net reduction in `WindowServer` main-thread CPU in 60 s A/B snapshot. | Flip `NVMTL_NO_NATIVE_RENDER=1` or atomic `renamex_np` swap back to backup `NVMTLDriver.bundle`. |
| **Phase 4 — Full G1b Compositor (AIR → NIR VS/PS)** | `WindowServer` + CoreAnimation apps | `NVMTL_RENDER_BACKEND=native` + `allow_g1b=1` (rounded-rect, blur, `BGR10A2`, `RGBA16F`) | `>= 90%` of desktop compositor render passes execute natively on `IP_GFX`; RADV only invoked for rare fallback passes; 10-bit SDR (`l10r`) and backdrop blur visually & numerically verified. | Flip `allow_g1b=0` (drop back to G1a) or `NVMTL_NO_NATIVE_RENDER=1` (drop back to RADV). |
| **Phase 5 — Retiring RADV for Compositing & Path to 3D Apps** | Desktop first, then general Metal 3D apps | Native `IP_GFX` default for compositor; RADV retained for 3D until G2 (depth/stencil, MSAA, MRT, tiled images, tessellation/mesh) lands | Desktop compositing runs with 0 RADV `VkDevice` graphics submissions in steady state (eliminating dual-VMID surface import churn and `nvmtlNewSurfaceTexture` RADV `radv_bo_from_ptr` overhead — the 31.3% texture wrap hotspot). G2 extends the same `IP_GFX` encoder + Stage 3 AIR → NIR compiler to full 3D Metal apps. | Keep RADV backend selectable via `NVMTL_RENDER_BACKEND=radv` until full Metal conformance passes. |

### 5.1 Non-Negotiable Safety Gates (Stop Conditions)

Execution **MUST** halt and remain on RADV if any of the following occur:
1. `WindowServer` PID changes or any fault counter (`debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`, `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`, `debug.phxfb_zc_present_refused`) increments by `>= 1`.
2. Shadow profiling (Phase 1) shows G1a eligible pass coverage is too low to beat RADV's CPU cost (unless paired with G1b AIR → NIR VS/PS).
3. Native `IP_GFX` connection cannot participate in selector-23 exact-receipt `ARM`/`COMPOSITE` without breaking `kKextBuild == 36` or zero-copy display ordering.
4. Any Wave32 interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST=cswave32`, scoped `NVMTL_ALLOW_NN`) would be weakened.

---

## 6. Offline Verification Evidence

Executed strictly offline (`nice -n 15 make -j2`, zero GPU submissions, zero live file edits):

```text
$ nice -n 15 make -j2 check-native-render-g1-plan-compile test-native-render-g1-plan
check-native-render-g1-plan-compile: OK (2 pure-C11 TUs, -Wall -Wextra -Werror, 0 warnings)
test_native_render_g1_plan: 138 passed, 0 failed
test-native-render-g1-plan: OK (ASan+UBSan unit suite, 0 GPU submissions)
```
