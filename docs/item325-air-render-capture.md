# Item 325 — strict native Metal AIR constant VS/PS render pipeline, encoder capture & offline pre-submission validation

- **Status:** CPU-only original C wiring of the guarded constant VS/PS AIR pair
  into strict gateway v3, strict compile NVSC v2 graphics metadata, pure-C
  strict render pipeline/capture validation over the real GFX11 graphics layout
  contract and pure-C G1 native render package preparation/IB packet-walk gate,
  and strict Objective-C render PSO/texture/encoder/commit wiring. Default
  compatibility path and all other pipelines stay unchanged. No LLVM,
  `air-opt`, legacy translator or Vulkan/RADV fallback is used in the strict
  path; no GPU submission, deployment, merge or live-system access is claimed
  or performed.
- **Base:** `b22adb4` (PR #279 Item 323 strict compute capture), independent
  branch `AgnoyZ/item325-air-render`; independent PR without depending on #280.

## 1. Guarded subset and scope

The minimal supported render target is **one single color attachment** at index
0, **single-sample** 2D 1-mip 1-slice 8-bit UNORM/sRGB (`BGRA8Unorm`,
`RGBA8Unorm`, `BGRA8Unorm_sRGB`, `RGBA8Unorm_sRGB`), and a **non-indexed**
`MTLPrimitiveTypeTriangle` draw of exactly three vertices, one instance, zero
start/base. The VS/PS pair reuses the verified Item 316 constant AIR shapes:

- vertex (`!air.vertex`, `item325_vs_const`): constant `<4 x float>` position,
  no arguments/outputs besides `air.position`, zero varying exports;
- fragment (`!air.fragment`, `item325_ps_const` or `item325_ps_buf`): constant PS
  `<4 x float>` RT0 color, zero interpolated inputs, optionally one direct-ABI
  `ptr addrspace(1)` float4 buffer binding (Metal index parsed from stage
  metadata, fixture index 2).

**Degenerate geometry / pipeline preparation only:** the constant vertex shader
returns the same clip-space position for all three vertices, so the triangle is
geometrically degenerate and produces no valid pixels. This item validates
render pipeline preparation (ABI/ISA/stage interface/bindings/lifetime/bounds/
PM4 package) only and claims **no valid pixels** or GPU output. Strict commit
always refuses GPU submission and completes callbacks with an explicit error.

## 2. Strict compile NVSC v2 graphics metadata

`nvmtl_air_strict_compile_expected()` now validates the real native graphics
result with `nvmtl_air_nir_gfx_layout_validate()` and
`nvmtl_air_nir_parse_graphics_bindings()` before serialization, requiring the
guarded direct ABI, Wave32, one RT0 output, zero inputs/textures/scratch/LDS,
no discard/attribute-ring/descriptor-table, and at most one fragment float4
buffer (fixed guarded 16/16 size/align, Metal binding index stored).
The NVSC v2 fixed 640-byte header retains compute layout/summary fields and
uses the 72-byte graphics field region at offset 568 for:

- `spi_vs_out_config`, `spi_shader_pos_format`, `pa_cl_vs_out_cntl`,
  `vs_param_exports`, `spi_ps_input_ena`, `spi_ps_input_addr`,
  `spi_ps_in_control`, `spi_shader_col_format`, `cb_shader_mask`,
  `spi_baryc_cntl`, `db_shader_control`, `spi_ps_input_cntl_count`,
  `desc_table_sgpr_offset`, `attr_ring_sgpr_offset`, `num_outputs` and
  feature-flag bits (`has_discard`, `has_textures`, `vs_has_attr_ring`,
  `num_inputs`, `n_textures`, `n_samplers`);
- buffer binding/access/type-size/type-align/flags and arg-slot records for
  the guarded fragment buffer; compute entries keep the region zero.

## 3. Pure-C render pipeline/capture (`nvmtl_air_render_capture.{h,c}`)

- `nvmtl_air_render_pipeline_create()` parses VS and PS NVSC entries
  independently, checks container/field/ISA/layout invariants, re-runs the
  shared `nvmtl_air_nir_gfx_layout_validate()` gate on the reconstructed
  two-stage result, verifies the VS/PS stage interface (constant VS position
  output, zero PS inputs), and cross-checks bindings and USER_DATA layout.
  Pipeline lifetime is refcounted.
- `nvmtl_air_render_capture_*` records one strict render pass per command
  buffer: start token registry/lifetime refs, single color target geometry and
  canonical 256-byte linear pitch/bounds, single pipeline, stage bindings,
  viewport/scissor bounds, non-indexed triangle draw validation, structured
  rejection of invalid combinations/bounds/order, and resource lifetime
  retention. `validate()` re-checks pre-submission state and re-runs the real
  `nvmtl_g1_exec_validate_ib()` CP packet-walk gate on the recorded PM4.
- **Reachable native render package preparation:** `capture_draw()` builds the
  pure-C G1 render pass/draw/shader metadata from NVSC and invokes
  `nvmtl_g1_exec_encode_pass()` (pre-flight classify/barrier plan, GFX11 NGG-VS
  + PS + CB0 + draw + post-pass flush/fence + built-in packet-walk validation)
  with capture-only placeholder placement VAs (`0x10000000` VS ISA,
  `0x10010000` PS ISA, `0x10020000` target, high-window attribute-ring and
  clear scratch placeholders). The PM4 dwords are recorded for offline
  verification only and are never submitted or handed to a transport/device.
- **Commit:** strict commit validates the render capture (or refuses empty/
  open/mixed/expired captures), sets `MTLCommandBufferStatusError`, records an
  explicit error containing `strict AIR offline capture validated` (or the
  refusal reason) and `GPU submission disabled in strict mode`, notes pipeline
  preparation only / degenerate triangle / no valid pixels claimed, invokes
  scheduled and completed callbacks exactly once, and returns promptly without
  calling Vulkan/native submission.

## 4. Objective-C production wiring

`NVMTLDevice.m` adds strict-only render PSO creation through
`nvmtl_air_render_pipeline_create()` (single color attachment, single-sample,
opaque/all write mask, no blit archive/linked functions/indirect buffers/vertex
attributes/depth-stencil; default path unchanged) and strict host-backed
single-sample 2D render textures with canonical 256-byte pitch. The umbrella
`renderCommandEncoderWithDescriptor:` creates the strict capture, validates the
single attachment/sample/load-store subset, and hands back a strict
`NVMTLRenderCommandEncoder`; render encoder branches capture pipeline, stage
buffers, viewport/scissor, triangle draw, endEncoding and reject invalid
operations (indexed/indirect draws, textures/samplers/bytes, blend/cull/fill/
depth state, post-endEncoding, second pass) before any Vulkan call. Default
(non-strict) branches, legacy render pipeline, texture creation, blit and
compute paths are unchanged.

## 5. Verification (CPU-only; evidence)

```sh
# Hermetic synthetic NVSC + capture negatives (no Mesa needed)
nice -n 15 python3 -B tests/test_item325_air_render_capture.py

# With external release + debug Mesa trees:
MESA_DIR=<external Mesa checkout> nice -n 15 python3 -B tests/test_item325_air_render_capture.py

# macOS CPU-only production Objective-C integration (real Mesa when available,
# plus clearly labelled external-frontend double):
MESA_DIR=<external Mesa checkout> nice -n 15 python3 -B tests/test_item325_objc_integration.py
nice -n 15 python3 -B tests/test_item325_objc_integration.py

# Full offline CI, single job:
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 1 --json
```

Measured on this host (release and debug Mesa `build`/`build-dbg`, CPU-only):

- **Hermetic C harness** (`tests/test_item325_air_render_capture.py`, no Mesa):
  **PASS 263 checks** — synthetic NVSC graphics parser negatives (magic/version/
  stage/kind/size/field/ISA/layout/summary, reserved bytes, wrong stage pair,
  stage interface, PS invariant, binding range/duplicates, entry name), capture
  pass/target/pitch/bounds/load-store negatives, binding index/alignment/bounds/
  lifetime negatives, order/end/empty/validate negatives, resource and pipeline
  retention lifetime, clear-quad and fragment-buffer PM4 package tests.
- **Real Mesa release + debug** (`MESA_DIR=<mesa-min>`): **PASS 392 checks each**,
  byte-identical evidence lines across release and debug:
  - `EVIDENCE item325_const vs_isa=80 vs_fnv=ca1870fe3e3539e9 ps_isa=28
    ps_fnv=80631e497e666f82 vs_rsrc1=082c0001 ps_rsrc1=002c0001 pos_fmt=4
    col_fmt=4 cb_mask=15 user_sgprs=0 binding=0 pm4_dwords=504 attr_ring=1
    clear_quad=0`;
  - `EVIDENCE item325_clear pm4_dwords=628 attr_ring=1 clear_quad=1 draws=2`;
  - `EVIDENCE item325_psbuf ps_isa=28 ps_fnv=9bf6b8a739593bba user_sgprs=2
    binding=2 size=16 align=16 pm4_dwords=508`.
  The real Mesa two-stage constant VS/PS ISA (`80`/`28` bytes), RSRC/ABI
  metadata, stage interface, serialized NVSC graphics fields/arg slots, Metal
  fragment binding index `2` (`size/align 16/16`), and G1 PM4 package preparation
  (including clear-quad path) pass the CP packet-walk gate offline.
- **Production Objective-C integration** (`tests/test_item325_objc_integration.py`,
  `make -j1 test-item325-objc-integration`): **PASS 9084 checks per mode**,
  executing real `NVMTLDevice.m` methods in strict mode for `real-release`,
  `real-debug` and clearly labelled Graphics ABI v2 `double` external-frontend
  modes (real evidence identical across Mesa release/debug):
  - `EVIDENCE_OBJC_RENDER valid mode=real vs_isa=80 vs_fnv=ca1870fe3e3539e9
    ps_isa=28 ps_fnv=80631e497e666f82 user_sgprs=0 binding=0 pm4_dwords=516
    load=0 clear_quad=0` (explicit viewport/scissor adds 12 PM4 dwords);
  - `EVIDENCE_OBJC_RENDER psbuf mode=real ps_isa=28 ps_fnv=9bf6b8a739593bba
    user_sgprs=2 binding=2 size=16 align=16 pm4_dwords=508`;
  - the test double reports its deterministic 8-byte ISA; the clear load-action
    pass records `clear_quad=1` and validates.
  Negative descriptor/PSO/texture/pass/binding/bounds/lifetime/order cases
  refuse with structured errors and still complete callbacks; target/buffer
  contents stay unchanged (no GPU write).
- **Production link/dependency boundary:** `nm -u` production `NVMTLDevice.m`
  object 777 symbols and instrumented native loader 39 symbols (only
  `_item323_dlopen/_dlsym/_posix_spawn` instrumentation, no direct
  libc loader/subprocess or LLVM/Vulkan/translator imports); binary `otool -L`
  lists only system frameworks/libs; runtime checks assert only the exact
  `libnullarc_air_nir.dylib` filename is opened, `posix_spawn` never runs,
  `vkCreateInstance` is absent, no forbidden image is mapped, and production
  logs show strict gateway decodes plus strict render refusals.
- **Focused audits:** `make -j1 check-nmplugin-compile VULKAN_HEADERS=...` **OK**
  (syntax only, no bundle written); `tools/audit_native_g2_dependencies.py
  --format json` `ok=true` with 0 violations and `--self-test OK`; privacy audit
  explicit-files and base-diff scans **0 violations**.
- **Full offline CI** (`nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 1
  --json`): **OVERALL PASS**, 104/104 suites PASS, 0 FAIL/TIMEOUT/SKIPPED
  (duration 1704.162 s, generated `2026-12-26T23:14:21Z`), including
  `item325-air-render-capture` PASS (9.139 s),
  `item325-air-objc-integration` PASS (33.652 s), and preserved Item 323
  regressions `item323-air-compute-capture` PASS (11.801 s) /
  `item323-air-objc-integration` PASS (33.156 s).

All fixtures are **hand-authored** version-2 LLVM bitcode emitted by test-local
writers. No Apple `xcrun metal` toolchain runs here and no genuine **Apple AIR**
binary is generated or decoded; real Apple AIR remains unsupported/not claimed.
Evidence includes real Mesa NIR/ACO two-stage release/debug ISA, ABI, stage
interface/binding metadata and G1 PM4 package dwords, ASan/UBSan C harnesses,
Objective-C production entry execution, dependency nm/otool audits and privacy
audits. No GPU/Metal/IOKit device, no GPU submission and no submission of any
kind, and no live-system modification are used.

## 6. Remaining gaps / limitations (not claimed)

- Only the guarded constant VS/PS subset is supported; real Apple AIR modules,
  varying exports/inputs, textures/samplers, MRT>0, MSAA, depth/stencil,
  indexed/instanced/indirect/other primitive draws, blending, vertex attributes,
  descriptors tables, argument-table ABI, tessellation and mesh/object/blit/
  compute-other stages fail closed.
- The constant VS output is a degenerate triangle; no valid pixels, raster
  result, GPU execution or hardware acceptance is claimed. The PM4 package is
  prepared and packet-walk validated offline with non-submittable placeholder
  VAs only.
- The strict cache/loader trust boundary is unchanged from Item 318/323; no
  LLVM, `air-opt`, legacy translator, Vulkan or RADV fallback is used.
