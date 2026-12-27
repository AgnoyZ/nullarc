# Item 326 — strict native Metal AIR vertex-buffer triangle VS / constant PS and offline geometry validation

- **Status:** CPU-only original C decoder/gateway extension, strict compile
  NVSC v2 graphics metadata, pure-C strict render pipeline/capture
  vertex-buffer validation, real GFX11 graphics layout contract and pure-C G1
  native render package preparation/IB packet-walk gate, production
  Objective-C strict render wiring, and independent CPU reference validation
  of homogeneous clip-space coordinates, winding and pixel-center coverage.
  Default compatibility path stays unchanged. Strict mode never uses LLVM,
  `air-opt`, the legacy translator or a Vulkan/RADV fallback; no GPU
  submission, deployment, merge or live-system access is claimed or performed.
- **Base:** `e184cb7` (#281 Item 325 strict native AIR render pipeline capture),
  independent branch `AgnoyZ/item326-air-triangle`.
- **Scope item:** 2L — minimal verifiable guarded `vertex_id`-indexed
  restricted vertex buffer read producing three distinct clip-space positions
  (a non-zero-area triangle inside the viewport) with a constant fragment
  shader. No hard-coded vertex output, no decoder bypass.

## 1. Guarded AIR subset (hand-authored bitcode only)

All AIR inputs remain **handwritten / hand-authored version-2 LLVM bitcode**
emitted by the test-local writer; no Apple `xcrun metal` toolchain, no LLVM
tools and no genuine Apple AIR binary are generated or decoded. This is a
deliberately narrow canonical IR text subset, not a general LLVM/AIR
implementation; handwritten bitcode limitations apply (fixed single-block
shape, canonical metadata graph, no general CFG/SSA/name tables/aggregates,
no air-opt/post-link specialization, no function constants).

The vertex fixture (`!air.vertex`, `item326_vs_vbo`) adds exactly one guarded
shape to the gateway/decoder:

```llvm
define <4 x float> @item326_vs_vbo(ptr addrspace(1) %0, i32 %1) {
entry:
  %2 = zext i32 %1 to i64
  %3 = getelementptr inbounds <4 x float>, ptr addrspace(1) %0, i64 %2
  %4 = load <4 x float>, ptr addrspace(1) %3, align 16
  ret <4 x float> %4
}
```

- input 0 is the canonical 16-operand `air.buffer` descriptor with `air.read`,
  `air.address_space` 1, `air.arg_type_size`/align 16/16, `air.arg_type_name`
  `"float4"`, safe `air.arg_name`, and Metal `air.location_index` in 0..30
  (fixture binding 1);
- input 1 is the canonical 6-operand `air.vertex_id` descriptor (`uint`,
  safe `air.arg_name`);
- output is the existing single `air.position` `float4` descriptor;
- decoder opt-in: `NVMTL_AIR_SEMANTIC_FLAG_VERTEX_VBO` (combined with
  `NVMTL_AIR_SEMANTIC_FLAG_FLOAT_VECTOR`) allows only CAST `zext i32->i64`,
  GEP with an inbounds `<4 x float>` pointee stride and i64 index, non-volatile
  aligned `<4 x float>` LOAD and non-void RET of the loaded instruction value;
  any other type/flag/opcode/metadata/reference fails closed;
- fragment stays the guarded constant-color `item326_ps_const` shape (constant
  `<4 x float>` RT0 output, zero inputs).

The canonical gateway text keeps gateway ABI 3 / decoder revision 4 /
`AGW3` payload / isolated namespace identity unchanged; previously accepted
source bytes keep the same text and previously rejected inputs stay rejected.
Warm cached text is structurally re-validated for the exact VBO instruction
sequence (no constant return bypass).

## 2. Pure-C strict render capture and G1 PM4 preparation

The render target contract stays one single color attachment (single-sample
2D 8-bit UNORM/sRGB) with a non-indexed three-vertex triangle draw; this is
offline capture / pre-submission validation only, with no submission.

- `nvmtl_air_strict_compile_expected()` accepts a vertex stage with one
  guarded direct-ABI buffer (`user_sgprs=2`, one 2-word buffer slot at offset
  0, `n_arg_slots=1`, no scalar/attr-ring/descriptor-table/texture, position
  output only) in addition to the legacy constant VS, and serializes the
  Metal buffer binding, READ access, 16/16 type metadata and arg slot into
  NVSC v2 graphics fields.
- `nvmtl_air_render_pipeline_create()` accepts the vertex-buffer VS/constant
  PS pair, validates the shared GFX11 graphics layout contract, checks stage
  interfaces, buffer bindings and USER_DATA layout, exposes
  `has_vertex_buffer`, `vertex_buffer_binding`, type size/align 16/16 and is
  refcounted.
- `nvmtl_air_render_capture_draw()` requires the declared vertex buffer
  binding (Metal index), enforces 16-byte offset alignment and
  `offset + 3*16 <= length` bounds (48 bytes for the three vertices), retains
  the vertex resource for the command lifetime, rejects released/unbound/
  wrong-stage/misaligned/out-of-bounds buffers with structured statuses, and
  runs the real G1 native render package preparation/PM4 packet-walk gate.
  The capture-only G1 VS USER_DATA packet (`SPI_SHADER_USER_DATA_GS_0/1`)
  carries the synthetic vertex-buffer BDA base+offset as capture evidence
  only; nothing is submitted. Constant-VS captures remain degenerate pipeline
  preparation only.
- Strict commit still validates offline, reports an explicit error, completes
  scheduled/completed callbacks once and never submits GPU work. For a
  vertex-buffer draw its message states that triangle geometry is verified by
  a CPU reference over decoded VS semantics only and **GPU pixels are not
  claimed**; it never claims GPU execution or pixel output.

## 3. Independent CPU reference (cannot prove GPU pixels)

A test-local independent reference (`tests/item326_vertex_ref.h`) reads the
raw little-endian float4 vertex buffer layout directly, performs double
precision homogeneous divide (`ndc = clip.xyz / clip.w`, rejects `w == 0`),
Metal full-viewport transform (origin top-left, y down, NDC z in [0,1]),
signed-area winding (NDC versus framebuffer y-down sign flip), in-viewport
containment, and deterministic pixel-center rasterization over a 64x32 target.
The C harness independently interprets the decoded semantic instruction stream
(from `nvmtl_air_decode_semantic_ex` with the VBO flag) and compares its three
vertices, NDC coordinates, signed areas and coverage mask word-for-word against
the raw-buffer reference.

- Input A (`w=1`): three distinct clip-space vertices, NDC signed area
  `+1.875`, framebuffer signed area `-960`, coverage 480 pixels inside the
  viewport.
- Input B (`w=2`, reversed order): homogeneous divide actually applied,
  NDC signed area `-0.5` (winding flips), framebuffer signed area `+256`,
  coverage 128 pixels. Changing the vertex-buffer input changes all three
  decoded vertices, winding and coverage.
- Negative reference cases: `w == 0` and out-of-range vertex id are rejected;
  out-of-viewport cases are not accepted as inside.
- **The CPU reference only proves the math/decoded semantics/coverage model;
  it cannot prove GPU pixel output.** No GPU execution, rasterization or
  framebuffer write is performed; the host target bytes stay unchanged.

## 4. Negative coverage

- Unsupported semantics (gateway/decoder): `air.write` access, non-float4 type,
  wrong output/vertex-id/type-name metadata, wrong size/align/address-space/
  location count, `sext` cast, i32 GEP stride, i32 load width, GEP without
  inbounds, load align 4, volatile load, load from buffer base without GEP,
  STORE instruction, missing load, wrong CAST/GEP operands/uncast index,
  unreachable metadata and fragment-stage VBO text all fail closed with no
  fallback.
- Capture bounds/lifetime: missing vertex buffer, wrong binding index, wrong
  stage binding, misaligned offset, offset+48 past length (48-byte and 47-byte
  bound), offset==length, released resource, unbound nil, ordering/end/
  pipeline-switch, and capture retention after app resource release.
- Cache isolation: rejected VBO input creates no namespace record; accepted VBO
  cold decode writes only the isolated gateway namespace record while legacy
  `.cll` and old gateway namespace sentinels stay byte-identical; warm decode
  hits the identical hash; corrupt record is rejected and regenerated cold;
  constant PS has a distinct key.

## 5. Verification (CPU-only; evidence)

```sh
# Hermetic decoded/reference + negative/cache tests (no Mesa needed)
nice -n 15 python3 -B tests/test_item326_air_render_capture.py

# With external release + debug Mesa trees:
MESA_DIR=<external Mesa checkout> nice -n 15 python3 -B tests/test_item326_air_render_capture.py

# macOS CPU-only production Objective-C integration (real Mesa when available,
# plus clearly labelled external-frontend double):
MESA_DIR=<external Mesa checkout> nice -n 15 python3 -B tests/test_item326_objc_integration.py
nice -n 15 python3 -B tests/test_item326_objc_integration.py

# Focused regressions (Item 323 2I and Item 325 2K):
nice -n 15 make -j1 test-item323-air-compute-capture
nice -n 15 make -j1 test-item323-objc-integration
nice -n 15 make -j1 test-item325-air-render-capture
nice -n 15 make -j1 test-item325-objc-integration

# Privacy/dependency audits and full offline CI, single job:
nice -n 15 python3 -B tools/audit_native_g2_dependencies.py --format json
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 1 --json
```

Measured on this host (release and debug Mesa `build`/`build-dbg`, CPU-only):

- **Hermetic ASan/UBSan C harness** (`tests/test_item326_air_render_capture.py`, no Mesa):
  **PASS 347 checks** — decoded-vs-reference homogeneous/winding/coverage
  comparison, unsupported-semantics fixtures, cache cold/warm/corrupt/legacy
  isolation, synthetic NVSC vertex-buffer pipeline/capture ABI/bounds/
  lifetime/order/PM4 tests; forbidden-call probes and ObjC wiring audit.
- **Real Mesa release + debug** (`MESA_DIR=<mesa-min>`): **PASS 463 checks
  each**, byte-identical evidence lines across release and debug:
  - `EVIDENCE item326_ref wA=1 wB=2 ndcA_area2=1.8750 ndcB_area2=-0.5000
    screenA_area2=-960.0000 screenB_area2=256.0000 covA=480 covB=128
    covA_box=9,4..54,23 changed=1 cpu_reference_only=1
    gpu_pixels_not_proven=1`;
  - `EVIDENCE item326_vbo vs_isa=104 vs_fnv=0748250d622f16ee ps_isa=28
    ps_fnv=80631e497e666f82 vs_rsrc1=082c0001 vs_rsrc2=00000004 pos_fmt=4
    col_fmt=4 cb_mask=15 user_sgprs=2 binding=1 size=16 align=16
    pm4_dwords=520 attr_ring=1 clear_quad=0 vb_required=48`.
  The real Mesa two-stage vertex-buffer VS/constant PS ISA (`104`/`28`
  bytes), RSRC/ABI metadata (`user_sgprs=2`, direct buffer slot, binding 1),
  serialized NVSC graphics fields, and G1 PM4 package preparation (including
  the `SPI_SHADER_USER_DATA_GS_0/1` vertex-buffer BDA packet) pass offline.
- **Production Objective-C integration**
  (`tests/test_item326_objc_integration.py`): **PASS 7669 checks per mode**,
  executing real `NVMTLDevice.m` strict methods for `real-release`,
  `real-debug` and clearly labelled Graphics ABI v2 `double` external-frontend
  modes (real evidence identical across release/debug):
  - `EVIDENCE_OBJC_RENDER vbo mode=real vs_isa=104
    vs_fnv=0748250d622f16ee ps_isa=28 ps_fnv=80631e497e666f82
    user_sgprs=2 binding=1 size=16 align=16 vb_required=48 pm4_dwords=520
    load=0 clear_quad=0 covA=480 cpu_reference_only=1
    gpu_pixels_not_proven=1`;
  - `EVIDENCE_OBJC_RENDER vbob mode=real vb_required=48 pm4_dwords=508
    covB=128 cov_changed=1 winding_flipped=1 cpu_reference_only=1
    gpu_pixels_not_proven=1`;
  - `EVIDENCE_OBJC_RENDER ref_A/ref_B` homogeneous/winding/coverage lines;
  both strict vertex-buffer input commits validate offline and report no
  pixels claimed; target/vertex-buffer host bytes stay unchanged; all
  binding/bounds/lifetime/order/unsupported negatives refuse with structured
  errors and still complete callbacks.
- **Production link/dependency boundary:** `nm -u` production `NVMTLDevice.m`
  object 778 symbols and instrumented native loader 39 symbols (only
  `item323_dlopen/_dlsym/_posix_spawn` instrumentation, no direct libc
  loader/subprocess or LLVM/Vulkan/translator imports); `otool -L` lists only
  system frameworks/libs; runtime checks assert only the exact
  `libnullarc_air_nir.dylib` filename is opened, `posix_spawn` never runs,
  `vkCreateInstance` is absent, no forbidden image is mapped, and production
  logs show strict gateway decodes plus strict render refusals.
- **Focused regressions:** Item 323 capture PASS 525 checks release/debug
  evidence identical; Item 323 ObjC PASS 14076 checks (real/double); Item 325
  capture PASS release/debug evidence identical (263 hermetic checks);
  Item 325 ObjC PASS 9084 checks (real-release/real-debug/double). Item 316
  decoder/real frontend PASS 667 checks; Item 317/318 gateway/strict-loader
  regressions PASS.
- **Focused audits:** `tools/audit_native_g2_dependencies.py --format json`
  `ok=true`, 0 violations and `--self-test OK`; added/new-file privacy scan
  0 violations.
- **Full offline CI** (`nice -n 15 python3 -B tools/nullarc_offline_ci.py
  --jobs 1 --json`, real Mesa passed via `MESA_DIR`): **OVERALL PASS**,
  106/106 suites PASS, 0 FAIL/TIMEOUT/SKIPPED (duration 1835.030 s, generated
  `2026-12-27T00:19:43Z`), including `item326-air-render-capture` PASS
  (18.223 s), `item326-air-objc-integration` PASS (44.227 s), and preserved
  Item 323/325 regressions PASS.

## 6. Remaining gaps / limitations (not claimed)

- Only the single guarded hand-authored VBO VS + constant PS subset is
  supported; general AIR bitcode/LLVM IR, arithmetic/arbitrary vertex_id
  computation, multiple/large vertex buffers, other buffer types, textures/
  samplers, MRT>0, MSAA, depth/stencil, indexed/instanced/indirect/other
  primitives, blending, culling, descriptor tables, argument-table ABI,
  tessellation, mesh/object/blit and other stages fail closed.
- No real Apple AIR binary is decoded/generated (`xcrun metal` is absent);
  handwritten bitcode limitations remain.
- No GPU execution, rasterization or pixel output is performed or claimed;
  the CPU reference verifies homogeneous/winding/coverage math over decoded
  semantics only and **cannot prove GPU pixels**. G1 PM4 packages are prepared
  and packet-walk validated offline with placeholder VAs only.
- Strict mode keeps LLVM, `air-opt`, the legacy translator and Vulkan/RADV
  fallback disabled; default path is unchanged.
