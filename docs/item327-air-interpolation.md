# Item 327 — strict native Metal AIR interpolated vertex-color triangle (VS user output → PS interpolated input)

- **Status:** CPU-only original C decoder/gateway extension, strict compile
  NVSC v2 graphics metadata, pure-C strict render pipeline/capture
  interpolated interface validation, real GFX11 graphics layout contract, G1
  native render package preparation/PM4 packet-walk gate, production
  Objective-C strict render wiring, independent CPU barycentric reference,
  and a repeatable zero-dependency audit with negative self-tests. Default
  compatibility path stays unchanged; strict mode never uses LLVM, `air-opt`,
  the legacy translator, `metal2vulkan`, Vulkan/Turnip/RADV or a fallback. No
  GPU submission, pixel output, deployment, merge or live-system access is
  claimed or performed.
- **Base:** `b8d39de` (#282 Item 326, merged into `origin/main`), independent
  branch `AgnoyZ/item327-air-interpolation`.
- **Scope item:** extends the Item 326 2L clipped triangle (position-only
  vertex-buffer VS + constant PS) to per-vertex `float4` color read from the
  same vertex buffer, exported as one VS user varying (`air.vertex_output`)
  through the GFX11 attribute ring and consumed as a perspective-center
  interpolated PS input (`air.fragment_input`), then written to RT0. The PS
  never hard-codes a pixel result and no fixed pattern substitutes for shader
  semantics; GPU pixels remain unproven.
- **2L reference reused as control:** the 2L vertex-position/constant-fragment
  pair (Item 326: VS 104 B, PS 28 B, `user_sgprs=2`, binding 1, 16/16 buffer,
  PM4 520 dwords, homogeneous/winding/coverage reference) stays byte-for-byte
  unchanged and is re-verified by its own suites below. The new 327 pair adds
  the color varying/export and PS interpolation on top of the same position
  triangle; 2L's vertex positions and coverage (A: 480 pixels, 64x32) are the
  unchanged geometry control. LLVM bitcode identification block 13
  (`IDENTIFICATION_BLOCK_ID`) is deliberately not parsed by this decoder;
  fixtures ship the raw module stream without block 13, whereas an
  Apple/clang reference file contains it. Block 13 parsing is left to 2Q and
  is listed as a remaining gap.

## 1. Guarded AIR subset (hand-authored bitcode only)

All AIR inputs in this item are **handwritten / hand-authored version-2 LLVM
bitcode** emitted by the test-local writer `tests/item327_air_fixture.h`; no
Apple `xcrun metal` toolchain, no LLVM tools and no genuine Apple AIR binary
are generated or decoded. This is a deliberately narrow canonical IR text
subset, not a general LLVM/AIR implementation; handwritten bitcode limitations
apply (fixed single-block shape, canonical metadata graph, no general
CFG/SSA/name tables, no aggregates beyond the two-field float4 return, no
function constants, no `air-opt`/post-link specialization).

### 1.1 Vertex shader (`!air.vertex`, `item327_vs_interp`)

```llvm
define <{ <4 x float>, <4 x float> }> @item327_vs_interp(ptr addrspace(1) %0, i32 %1) {
entry:
  %2 = zext i32 %1 to i64
  %3 = getelementptr inbounds <{ <4 x float>, <4 x float> }>, ptr addrspace(1) %0, i64 %2, i32 0
  %4 = load <4 x float>, ptr addrspace(1) %3, align 16
  %5 = getelementptr inbounds <{ <4 x float>, <4 x float> }>, ptr addrspace(1) %0, i64 %2, i32 1
  %6 = load <4 x float>, ptr addrspace(1) %5, align 16
  %7 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %4, i32 0
  %8 = insertvalue <{ <4 x float>, <4 x float> }> %7, <4 x float> %6, i32 1
  ret <{ <4 x float>, <4 x float> }> %8
}
```

- one interleaved 32-byte vertex buffer (`air.buffer`, `air.read`,
  `air.address_space` 1, `air.arg_type_size` 32, `air.arg_type_align_size` 16,
  `air.arg_type_name` `"float4x2"`, Metal `air.location_index` in 0..30;
  fixture binding 1) indexed by `air.vertex_id`;
- the two-field anonymous struct `<{ <4 x float>, <4 x float> }>` layout is
  field 0 = clip-space position, field 1 = per-vertex `float4` color; the
  decoder admits only `TYPE_CODE_STRUCT_ANON` with exactly two `vec4f32`
  fields, `undef` (`CST_CODE_UNDEF`) struct constant, two-index GEP (i64
  vertex index + constant i32 field 0/1) and `insertvalue` (record 27:
  aggregate relative id, inserted relative id, field literal 0/1) built from
  `LOAD <4 x float>` values;
- outputs are `air.position` (`float4`) plus one `air.vertex_output`
  (`float4`, safe bare `air.arg_name` `"color"`); the fixed struct field order
  matches the output descriptor order.

### 1.2 Fragment shader (`!air.fragment`, `item327_ps_interp`)

```llvm
define <4 x float> @item327_ps_interp(<4 x float> %0) {
entry:
  ret <4 x float> %0
}
```

- input 0 is the exact 8-operand descriptor
  `{i32 0, !"air.fragment_input", !"air.center", !"air.perspective",
  !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}`;
- only `air.center` + `air.perspective` (`float4`) is proven. `air.flat`
  (FLAT_SHADE), `air.no_perspective`/linear, `air.centroid`, `air.sample`,
  `air.pull_model`, missing/extra mode tokens, non-float4 types and any buffer
  or non-identity return fail closed at the gateway guard;
- output is the single RT0 `air.render_target` 0 `float4` leaf.

### 1.3 Decoder / gateway contract

- `NVMTL_AIR_SEM_TYPE_STRUCT` (two fields), `NVMTL_AIR_SEM_CONST_UNDEF`,
  `NVMTL_AIR_SEM_INST_INSERTVALUE` (record 27), struct GEP with a field
  selector (record 43, 5 operands) and the existing `VERTEX_VBO` +
  `FLOAT_VECTOR` flags; previously accepted source bytes keep their text and
  previously rejected inputs stay rejected. The fragment PS needs no new
  decoder flag (`FLOAT_VECTOR` only).
- Gateway ABI 3 / decoder revision 4 / `AGW3` payload / isolated namespace are
  unchanged; new struct/undef/insertvalue record errors trigger the existing
  vertex retry path in keyed and auto source-identity modes; cached text is
  structurally re-validated against the exact 8-line VS sequence and the exact
  PS `ret <4 x float> %0` line plus required/forbidden metadata tokens.

### 1.4 End-to-end three-color vertex trace (AIR → NIR → ACO reflection → PM4/SPI)

The self-authored fixtures use three distinct vertex colors (A: red/green/blue;
B: (0.9,0.1,0.2)/(0.1,0.8,0.3)/(0.2,0.3,0.9); C: changed colors) — no sample
color is hard-coded in either shader. The real Mesa dump/reflection
(`AIR_NIR_DUMP_NIR`, `AIR_NIR_DUMP_ASM`, and the ABI result; diagnostics only,
not a runtime dependency) was cross-checked item by item:

| Stage | AIR source | NIR (real Mesa dump) | ACO reflection / ISA | PM4 / SPI (G1 packet walk) |
| --- | --- | --- | --- | --- |
| VS vertex input | `ptr addrspace(1)` buffer arg 0, 32-byte `float4x2`, Metal binding 1 | `load_scalar_arg_amd`/`load_vector_arg_amd` buffer BDA; `load_global_amd base=0` and `base=16` with `align_mul=16`; stride `0x20=32` | `user_sgprs=6`, direct slot 0 `BUFFER` offset 0 size 2, `global_load_dwordx4` offsets 0 and 16 | `SPI_SHADER_USER_DATA_GS_0/1` = capture-only vertex-buffer BDA; attribute-ring V# in `GS_2..5` |
| VS vertex id | `air.vertex_id` arg 1 (`uint`) | hardware vertex id drives the 32-byte index | `load_vector_arg_amd base=14` / ACO `v[5]` index math (NGG-VS v5) | no USER_DATA slot; hardware `v5` |
| VS position | struct field 0 = `LOAD float4`; `air.position` | `@export_amd target=20 enabled_channels=1 flags=2` (POS) | `SPI_SHADER_POS_FORMAT=4` (4COMP), `PA_CL_VS_OUT_CNTL=0`, `SPI_VS_OUT_CONFIG=0` | `SPI_VS_OUT_CONFIG=0`, `SPI_SHADER_IDX_FORMAT` pos format 4 |
| VS color varying | struct field 1 = `LOAD float4`; `air.vertex_output` `"color"` | `@store_buffer_amd ... mem_modes=shader_out` + `@export_amd target=12 enabled_channels=15 flags=2` (VAR0) | `vs_param_exports=1`, `vs_has_attr_ring=1`, `attr_ring_sgpr_offset=2`, `scratch=3072`, ACO `buffer_store_dwordx4 storage:vmem_output` | attribute ring base/size regs + V# in GS_2..5 with `num_params=1`; `SPI_VS_OUT_CONFIG=0` (export count 0 = 1 varying) |
| PS interpolated input | arg 0 `air.fragment_input`, `air.center`, `air.perspective`, `float4` slot 0 | 4× `@load_interpolated_input_amd ps_input_info_amd=0,32,64,96` (one VAR0 float4 slot, 4 components) | `num_inputs=1`, `spi_ps_input_cntl_count=1`, `spi_ps_input_cntl[0]=0` (OFFSET 0, smooth), ACO `lds_param_load attr0.x/y/z/w` + `v_interp_p10_f32_inreg` | `SPI_PS_INPUT_CNTL_0=0`, `SPI_PS_INPUT_ENA=ADDR=2` (PERSP_CENTER), `SPI_PS_IN_CONTROL=0x8001` (NUM_INTERP=1, W32), `SPI_BARYC_CNTL=0x20000` (1x SAMPLE) |
| PS output | `air.render_target` 0 `float4` | `@export_amd target=0 enabled_channels=3 flags=6` packed FP16 | `num_outputs=1`, `spi_shader_col_format=4`, `cb_shader_mask=0xF`, `db_shader_control=0x10`, ACO `v_fma_mix*_f16` + `exp ... en:rg** done vm mrt0` | `SPI_SHADER_COL_FORMAT=4`, `CB_SHADER_MASK=0xF`, `DB_SHADER_CONTROL` EARLY_Z_THEN_LATE_Z |

Negative slot/interface cases (wrong input index, missing color output,
swapped output slot order, wrong component count/type, VA mismatch, PS
`flat`/`no_perspective`/`centroid`/`sample`, PS `IN_CONTROL` NUM_INTERP 0/2,
`BARYC` CENTER/CENTROID without POS_FLOAT_ENA, exports/inputs mismatch) are
refused before compilation or at NVSC parse/pipeline creation.

## 2. Strict compile, NVSC v2 metadata and render capture

- `nvmtl_air_strict_compile_expected()` accepts the interpolated VS/PS pair
  only with exact metadata: VS `num_outputs=2`, `num_inputs=0`,
  `vs_param_exports=1`, `vs_has_attr_ring=1`, `attr_ring_sgpr_offset=2`,
  `user_sgprs=6` (two buffer BDA words + four attribute-ring V# words),
  `n_buffers=1` direct 2-word slot, buffer type size 32 / align 16,
  `spi_vs_out_config=0`, `pa_cl_vs_out_cntl=0`, and the ACO-required
  `scratch_bytes_per_wave` (3072 real Mesa) consistent with
  RSRC2.SCRATCH_EN; PS `num_inputs=1`, `spi_ps_input_cntl_count=1`,
  `spi_ps_input_cntl[0]=0` (OFFSET 0 smooth perspective slot),
  `spi_ps_input_ena=spi_ps_input_addr=0x2` (PERSP_CENTER only),
  `spi_ps_in_control=0x00008001` (NUM_INTERP=1 | PS_W32_EN),
  `spi_baryc_cntl=0x00020000` (1x SAMPLE; CENTER would require POS_FLOAT_ENA),
  `spi_shader_col_format=4` (FP16_ABGR RT0), `cb_shader_mask=0xF`,
  `DB_SHADER_CONTROL` EARLY_Z_THEN_LATE_Z, no buffers/User_DATA/attribute ring.
- NVSC v2 graphics fields carry all of it without changing the fixed header
  (existing reserved bytes stay zero); `SCRATCH_PER_WAVE` serializes the VS
  scratch requirement; buffer type size is 32 for the interpolated VS and 16
  for legacy shapes.
- `nvmtl_air_render_pipeline_create()` pairs either the legacy
  constant/VBO VS (position only) with the constant PS, or the interpolated
  VS (`vs_param_exports=1`, `num_outputs=2`, attribute ring offset 2) with the
  interpolated PS (`num_inputs=1`, `spi_ps_input_cntl_count=1`); every mixed
  pair (exports/inputs mismatch, wrong slot/SPI config/binding) is refused as
  `NVMTL_AIR_RENDER_ERR_PIPELINE_INTERFACE`.
- `nvmtl_air_render_capture_draw()` requires the declared vertex buffer,
  enforces 16-byte offset alignment and `offset + 3*32 <= length` (96 bytes),
  retains resources for the command lifetime, and runs the real G1 native
  render package preparation/PM4 packet-walk gate: GS USER_DATA words
  `[0:1]` carry the capture-only synthetic vertex-buffer BDA and `[2:5]` the
  attribute-ring V# (`num_params=1`), PS `SPI_PS_INPUT_CNTL_0=0` plus the
  PS input ENA/ADDR/IN_CONTROL/BARYC registers and VS `SPI_VS_OUT_CONFIG` are
  emitted and validated. The capture-only synthetic address is never
  submitted; production strict commit still refuses submission, reports
  explicit offline status/callbacks once, states that interpolated
  vertex-color geometry is verified by CPU barycentric reference over decoded
  VS/PS semantics only, and claims **GPU pixels not claimed**.

## 3. Independent CPU reference (cannot prove GPU pixels)

`tests/item327_interpolation_ref.h` reads the raw little-endian 32-byte
vertex layout directly, performs double-precision homogeneous divide
(`ndc = clip.xyz/clip.w`, rejecting `w == 0`), Metal full-viewport transform
(y down), signed-area winding, pixel-center coverage over a 64x32 target,
screen-space barycentric weights and perspective-correct interpolation:

```
mu_i = (lambda_i / w_i) / sum_j(lambda_j / w_j)
color = sum_i mu_i * color_i
```

The C harness independently interprets the decoded VS instruction stream
(CAST/GEP field 0/1/LOAD/INSERTVALUE/RET; stride and field offsets derived
from the decoded struct type layout) and the decoded identity PS, then
compares three vertex-buffer inputs at deterministic strictly-interior pixel
center samples:

- Input A (`w=1`): 24 interior samples, NDC area `+1.8750`, screen area
  `-960.0000`, coverage 480; perspective-correct equals affine within double.
- Input B (per-vertex `w=1,2,4`, reversed winding): 24 interior samples, NDC
  area `-0.6875`, screen area `+352.0000`, coverage 180; perspective-correct
  differs from affine by up to ~0.2234 (varying `w` is actually exercised).
- Input C (same geometry as A, changed per-vertex colors): all 24 sample
  colors change while coverage is unchanged.
- Decoded-vs-reference vertex positions/colors, NDC, areas and coverage are
  bit-identical; perspective colors match bit-for-bit at all 72 samples
  (`color_diff_bits=0`). Negative reference cases reject `w == 0`,
  non-finite values, out-of-range vertex ids and outside sample points.
- Sources and tolerance reported separately: **CPU reference values** come from
  `item327_interpolation_ref.h` reading the raw 32-byte vertex buffer in
  double precision; **decoded-semantics measured values** come from the
  independent interpreter over the AIR-decoded CAST/GEP/LOAD/INSERTVALUE/RET
  VS and the decoded identity PS (never from a hard-coded pixel/color table
  and never from GPU execution). Tolerance is exact double equality
  (`tol=0.0`, bitwise equal). First interior-pixel-center sample:
  `sA_ref=sA_dec=0.022917,0.002083,0.975000,1.000000`;
  `sB_ref=sB_dec=0.224752,0.372277,0.757426,1.000000`

**This CPU reference only proves the math and decoded semantics; it cannot
prove GPU pixel output.** No GPU execution, rasterization or framebuffer write
is performed; target and vertex-buffer host bytes stay unchanged.

## 4. Negative coverage

- Unsupported interpolation modes: `air.flat`, `air.no_perspective`,
  `air.centroid`, `air.sample`, missing perspective, wrong input type
  (`float3`), wrong output/input descriptors and unsafe names all fail closed
  with no fallback.
- Unsupported VS semantics: buffer `air.write`, wrong type/size/align/binding/
  address-space, non-inbounds/field-order/duplicate-field GEP, i32 pointee,
  load misalign/volatile, STORE, extractvalue, insert value/aggregate/order
  errors, missing insertvalue, returning the loaded vec4, wrong struct field
  types/count, unreachable metadata and cross-stage fixture misuse.
- Interface/output negatives: missing color output, swapped output slot order, wrong component count/type (float3), interp VS + legacy PS, legacy VS + interp PS,
  binding 31, NVSC field corruptions (exports, outputs, attribute ring,
  PS input count/ENA/ADDR/IN_CONTROL/BARYC, reserved words), unbound/wrong
  binding, misaligned offset, 95-byte and `offset+96 > length` bounds, released
  resource, operation after `endEncoding`; production pipeline mismatch PSO
  refusal.
- Cache isolation: rejected input creates no namespace record; valid cold VS
  writes only the isolated gateway namespace; legacy `.cll` and old namespace
  sentinels stay byte-identical; warm hit returns identical text/hash; corrupt
  record is rejected and regenerated cold; PS and a different VS AIR input use
  distinct keys without disturbing the VS record.

## 5. Zero-dependency audit (strict Native Metal path) and honest scope

`tools/audit_strict_air_zero_deps.py` is repeatable and self-tested (25
negative/positive checks). It separates artifacts into production, compiler
and test-tool tiers and audits direct/transitive link deps (`otool -L`),
undefined symbols (`nm -u`), binary strings and strict-path source tokens
against metal2vulkan, Vulkan/Turnip runtime, libLLVM, `air-opt` and the legacy
translator:

- **Strict AIR/pipeline/command source path:** clean; no forbidden literals,
  includes, vk/LLVM calls, subprocess calls or unexpected `dlopen` (only
  `nvmtl_air_nir_loader.c` may `dlopen` the exact `libnullarc_air_nir.dylib`
  compiler component). Build recipes link no LLVM/Vulkan/metal2vulkan and the
  compiler build keeps `AMD_LLVM_AVAILABLE=0` / `DRAW_LLVM_AVAILABLE=0`.
- **Compiler component:** Mesa NIR/ACO is built as the standalone
  `libnullarc_air_nir.dylib`; `otool -L` lists only `libc++`, `libSystem` and
  `libz`; `nm -u` has no LLVM/Vulkan/translator symbols and no dlopen; it is an
  allowed standalone compiler component, not a renamed/bundled bypass.
- **Test tools:** the C harness/test binaries link only system frameworks and
  the test-only frontend double is clearly labelled; instrumentation proves
  the production process opens only `libnullarc_air_nir.dylib`, never spawns,
  loads no forbidden image and has no `vkCreateInstance` symbol
  (`EVIDENCE_OBJC_DEPS ... forbidden_images=0 nir_images=1
  vkcreateinstance_absent=1`).
- **Shared production driver bundle (explicit limitation/blocker):** the
  shared `NVMTLDriver` bundle has no forbidden link dependencies or undefined
  forbidden symbols, but the same binary still contains legacy non-strict
  dynamic-loader anchors for LLVM/`air-opt`/RADV (reported by the audit as
  `shared_bundle_legacy_anchors_present: true`). Those paths are guarded off in
  strict mode and are proven untaken by runtime isolation, but **a
  bundle-wide zero-anchor claim is NOT made**; if the scope requires the whole
  shared bundle to contain no such anchors, that part remains an explicit
  blocker (out of scope: removing/splitting legacy modes).

## 6. Verification commands (CPU-only; evidence)

```sh
# Repeatable zero-dependency audit/self-test:
nice -n 15 python3 -B tools/audit_strict_air_zero_deps.py --self-test --format text

# Hermetic decoded-vs-reference + negative/cache tests (no Mesa needed):
nice -n 15 python3 -B tests/test_item327_air_render_capture.py

# With external release + debug Mesa trees:
MESA_DIR=<external Mesa checkout> nice -n 15 python3 -B tests/test_item327_air_render_capture.py
MESA_DIR=<external Mesa checkout> nice -n 15 python3 -B tests/test_item327_objc_integration.py

# Focused regressions (Item 323 2I, Item 325 2K, Item 326 2L):
nice -n 15 make -j1 test-item323-air-compute-capture
nice -n 15 make -j1 test-item325-air-render-capture
nice -n 15 make -j1 test-item326-air-render-capture

# Privacy/dependency audits and full offline CI, single job:
nice -n 15 python3 -B tools/audit_native_g2_dependencies.py --format json
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 1 --json
```

Measured on this host (CPU-only; release and debug Mesa `build`/`build-dbg`):

- **Hermetic C harness** (`tests/test_item327_air_render_capture.py`, no Mesa):
  **PASS 992 checks** — decoded-vs-reference barycentric/perspective/affine
  comparison over three vertex-buffer inputs (72 interior samples), all
  unsupported-semantics/interpolation-mode negatives, cache cold/warm/corrupt/
  legacy/cross-key isolation, synthetic NVSC interpolated interface/capture
  ABI/ISA/bindings/lifetime/bounds/order/PM4 tests, zero-dependency audit
  invocation and forbidden-call probes.
- **Real Mesa release + debug** (`MESA_DIR=<mesa-min>`): **PASS 1135 checks
  each**, byte-identical evidence lines across release and debug:
  - `EVIDENCE item327_ref wA=1 wB=1,2,4 ndcA_area2=1.8750 ndcB_area2=-0.6875
    screenA_area2=-960.0000 screenB_area2=352.0000 covA=480 covB=180
    samples=72 persp_affine_B_max=0.2234 color_changed=1 color_diff_bits=0
    sA_ref=0.022917,0.002083,0.975000,1.000000
    sA_dec=0.022917,0.002083,0.975000,1.000000
    sB_ref=0.224752,0.372277,0.757426,1.000000
    sB_dec=0.224752,0.372277,0.757426,1.000000 tol=0.0
    cpu_reference_only=1 gpu_pixels_not_proven=1`;
  - `EVIDENCE item327_interp vs_isa=652 vs_fnv=bd616ec1223763e5 ps_isa=120
    ps_fnv=baf49f224451e412 vs_rsrc1=082c0003 vs_rsrc2=0000000d
    vs_rsrc4=03800001 ps_rsrc1=002cc001 ps_rsrc2=00000000 vs_exports=1
    attr_ring=1 attr_off=2 user_sgprs=6 binding=1 size=32 align=16 ps_inputs=1
    ps_cntl_count=1 ps_cntl0=0 spi_vs_out_config=0 spi_ps_input_ena=2
    spi_ps_input_addr=2 spi_ps_in_control=32769 spi_baryc_cntl=131072
    col_fmt=4 cb_mask=15 scratch=3072 pm4_dwords=527 vb_required=96
    clear_quad=0 target_unchanged=1 vb_unchanged=1 cpu_reference_only=1
    gpu_pixels_not_proven=1`.
  Real Mesa compiles both stages (VS 652 B / 163 dwords with s[0:1] NGG prefix
  and scratch 3072; PS 120 B / 30 dwords) and serialized NVSC fields, GFX11
  attribute-ring/PS-input SPI registers (`SPI_PS_INPUT_CNTL_0=0`,
  `SPI_PS_INPUT_ENA/ADDR=2`, `PS_IN_CONTROL=0x8001`, `BARYC=0x20000`,
  `VS_OUT_CONFIG=0`) and G1 PM4 package (527 dwords) pass offline; target and
  vertex-buffer host bytes stay unchanged.
- **Production Objective-C integration** (`tests/test_item327_objc_integration.py`):
  **PASS 8866 checks per mode** for `real-release`, `real-debug` and the clearly
  labelled `double` test-frontend mode (release/debug `EVIDENCE_OBJC_RENDER`
  lines identical; double mode uses its 12 B/8 B synthetic ISAs and is never
  counted as production evidence):
  - `EVIDENCE_OBJC_RENDER interp mode=real vs_isa=652
    vs_fnv=bd616ec1223763e5 ps_isa=120 ps_fnv=baf49f224451e412 user_sgprs=6
    binding=1 size=32 align=16 vs_exports=1 attr_ring=1 attr_off=2 ps_inputs=1
    ps_cntl=1 spi_vs_out_config=0 spi_ps_ena=2 spi_ps_addr=2
    spi_ps_in_control=32769 spi_baryc=131072 scratch=3072 vb_required=96
    pm4_dwords=527 load=0 clear_quad=0 covA=480 cpu_reference_only=1
    gpu_pixels_not_proven=1`;
  - `EVIDENCE_OBJC_RENDER interpb mode=real vb_required=96 pm4_dwords=515
    covB=180 cov_changed=1 winding_flipped=1 w=1,2,4 cpu_reference_only=1
    gpu_pixels_not_proven=1`;
  - `EVIDENCE_OBJC_RENDER interpc mode=real covC=480 cov_same_as_A=1
    color_changed=1 vertex_buffer_unchanged=1 cpu_reference_only=1
    gpu_pixels_not_proven=1`;
  - `EVIDENCE_OBJC_DEPS mode=real dlopen=1 dlsym=7 spawn=0 dlopen_bad=0
    dlsym_bad=0 loaded_images=343 nir_images=1 forbidden_images=0
    vkcreateinstance_absent=1`.
  Strict commit refusal reports the barycentric CPU reference and no GPU pixel
  claim; interface-mismatch PSO (interp VS + legacy constant PS) is refused in
  production; host target/vertex-buffer bytes stay unchanged; all binding/
  bounds/lifetime/order/unsupported negatives complete callbacks once.
- **Zero-dependency audit:** `tools/audit_strict_air_zero_deps.py --self-test`
  **OK (25 checks)**; strict-path source audit **OK**; artifact audit reports
  production bundle `otool -L` = CoreFoundation, Foundation, IOKit, IOSurface,
  Metal, libc++, libobjc, libSystem only, `nm -u` 778 symbols (only `_dlopen`
  legacy anchor flagged, no LLVM/Vulkan/Turnip/metal2vulkan/xlate symbols),
  and strings report the shared-driver legacy anchors present (no bundle-wide
  claim); compiler dylib `otool -L` = self id
  `@rpath/libnullarc_air_nir.dylib` + `libc++`, `libSystem`, `libz` with clean
  `nm -u`/strings; production integration binary and the labelled test double
  are clean in the test-tools tier. Existing
  `tools/audit_native_g2_dependencies.py --format json`: `ok=true`, 0
  violations, 34/34 standalone core files clean; privacy scan of changed/new
  files: 0 hits.
- **Focused regressions:** Item 323 compute capture PASS (release/debug
  evidence identical, 525 checks); Item 325 render capture PASS (release/debug
  evidence identical); Item 326 render capture PASS (release/debug evidence
  identical); Item 326 ObjC integration PASS 7669 checks per mode
  (real-release/real-debug/double).
- **Full offline CI** (`nice -n 15 python3 -B tools/nullarc_offline_ci.py
  --jobs 1 --json`, real Mesa passed via `MESA_DIR`): **OVERALL PASS**,
  110/110 suites PASS, 0 FAIL/TIMEOUT/SKIPPED (duration 1527.792 s, generated
  `2026-12-27T07:11:46Z`), including `item327-air-render-capture` PASS
  (21.609 s), `item327-air-objc-integration` PASS (45.096 s),
  `item327-zero-deps-audit` PASS (0.302 s), `item316-air-real-decode` PASS
  (13.932 s), and preserved Item 323/325/326 regressions PASS.

## 7. Remaining gaps / limitations (not claimed)

- Only the single guarded hand-authored interpolated-color VS + single
  perspective-center float4 PS varying subset is supported: other
  interpolation modes (flat/linear/centroid/sample), multiple varyings,
  arbitrary arithmetic, other buffer/varying types, textures/samplers,
  MRT>0, MSAA, depth/stencil, indexed/instanced/indirect draws, blending,
  culling and other stages fail closed. Vertex buffer is one interleaved
  32-byte float4x2 layout at a single Metal binding.
- No real Apple AIR binary is decoded or generated (`xcrun metal` is absent);
  hand-authored bitcode limitations remain, and the AIR fixtures are not real
  Apple AIR evidence. Real LLVM bitcode identification block 13 is not parsed
  (fixtures omit it; real clang reference input contains it); this is left to
  2Q. Mesa NIR/ACO diagnostic dumps (`AIR_NIR_DUMP_NIR/ASM`) are used only as
  offline evidence, never at runtime.
- No GPU execution, rasterization or pixel output is performed or claimed;
  the CPU barycentric reference verifies decoded semantics/math only and
  cannot prove GPU pixels. G1 PM4 packages are prepared and packet-walk
  validated offline with placeholder VAs only.
- Strict mode keeps LLVM, `air-opt`, `metal2vulkan`, Vulkan/Turnip/RADV and
  the legacy translator disabled; the default compatibility path is unchanged.
- Shared-driver bundle-wide legacy anchors are reported honestly and not
  claimed clean; see §5 for the explicit blocker if that scope is required.

- Fidelity note: single color attachment, single-sample, non-indexed, offline capture, pre-submission, ASan/UBSan, no submission.
