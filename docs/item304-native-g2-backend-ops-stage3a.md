# Item 304 — Native render G2 backend-ops + pipeline-shape contracts, stage 3A

- **Status:** CPU-only source + test + documentation change; stage 3A was originally an **unwired**
  contract. Stage 3B added the production adapter and Item 315 stage 3C
  (`docs/item315-g2-runtime-draw-stage3c.md`) now wires that adapter into the production G2 runtime
  preflight/draw path with committed-shape construction; default-OFF gates and standalone remain
  unchanged. No AIR, RADV/Vulkan, translator or LLVM change; no GPU/Metal/IOKit probe; no live-state
  read/write; no build/sign/install; no deployment/reboot; no hardware acceptance claim.
- **Base:** `origin/main` = `3a7cdda845e429e7e3ce4d15bb7c84697c0d566f` (Item 302 PR #260 merge).
- **Scope:** Item 301 PR 3 first half (contracts + checked pipeline-shape builder), including the
  review follow-up on commit `b75597c` that removed the public prebuilt-shape submit API. Stage 3A
  introduces two new isolated pure-C contracts and their tested builder without touching any existing
  production translation unit, gate, build recipe or CI runner:
  - `nvmtl_g2_pipeline_shape` — normalized Metal descriptor + AIR metadata -> backend-neutral G2
    pipeline shape, with fail-closed rejection bits/reasons;
  - `nvmtl_g2_backend_ops` — checked ABI-v1 backend handoff table (`commit_pipeline_shape`) plus
    pre-call shape validation.
- **Not changed:** `NVMTL_RENDER_G2`, `NVMTL_RENDER_G2_ENABLE`, `NVMTL_RENDER_G2_AIR_NIR`,
  `NVMTL_RENDER_G2_STANDALONE`, `NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF`,
  `NVMTL_RENDER_BACKEND`, `NVMTL_RENDER_ALLOW_PROC`, `NVMTL_NO_NATIVE_RENDER`, `kKextBuild=36`, the
  Wave32 compute interlock, RADV fallback/control behavior, and every existing `.c`/`.h`/`.m`/`.mm`
  runtime/AIR/gate file. There is no new opt-in gate and no automatic enable.

## 1. Stage 3A contracts

### 1.1 `src/nmplugin/nvmtl_g2_pipeline_shape.h` (design-only header, ABI v1)

Self-contained C11 header (only `<stddef.h>`, `<stdint.h>`), numeric parity with the existing
`nvmtl_native_render_g2_runtime.h` raw Metal capture values and `nvmtl_native_render_g2.h` G2 enums:

- **Normalized Metal input (`nvmtl_g2_metal_pipeline_desc`)**: raw MTL pixel formats (RGBA8/BGRA8
  UNORM+sRGB, R8, RG8, RGBA16F, RGBA32F; Depth32Float, Depth16Unorm, Stencil8, combined forms),
  color write masks, blend ops/factors for 1..4 targets, `sample_count`, unsupported feature flags
  (`tessellation`, `fbfetch`, `storage_write`, `depth_bias`), sparse `MTLVertexDescriptor`
  attributes/layouts, depth/stencil attachment formats and separate-plane flag, `MTLDepthStencilDescriptor`
  fields, depth clip mode, cull/winding/line-fill.
- **Normalized AIR metadata input (`nvmtl_g2_air_metadata`)**: per-stage Graphics ABI v2 metadata for
  VS/PS (stage, Wave32, RSRC1..4, scratch bytes, user SGPRs, buffer binding map/unused mask, vertex
  exports/attr-ring offsets, PSPI input ENA/ADDR, `SPI_PS_IN_CONTROL`, col format, CB mask,
  `SPI_BARYC_CNTL`, `DB_SHADER_CONTROL`, PS input control table, texture/sampler counts, Set-0 table
  offset, direct argument layout).
- **Shape output (`nvmtl_g2_pipeline_shape`)**: eligible flag, reject mask, reason, color target
  shape (G2 format/bpp/write-mask/blend tuple and legacy blend mode), depth/stencil shape (G2 depth
  format D32F/D32F_S8/D16, compare/clamp/stencil faces after raw-to-G2 op mapping), raster shape,
  attr-ring/scratch needs, compact vertex layout/attribute mapping (`metal_slot[31]`), effective
  VS/PS metadata (`num_interp`, default POS0=4COMP `SPI_SHADER_POS_FORMAT`), and a diagnostic string.
- **Reject bits**: bits 0..20 preserve the exact numeric values of `nvmtl_g2_reject_bit_t`; stage 3A
  adds `PIPELINE_FEATURE` (bit 21), `MALFORMED` (bit 22), `BUFFER_BINDING` (bit 23) and
  `BACKEND_OPS` (bit 24, stale diagnostic output invalidation on an invalid ops table). The existing
  `REJECT_MSAA_UNSUPPORTED` bit is reused for every `sample_count != 1`, including explicit 4x MSAA
  refusals.

### 1.2 Checked builder (`src/nmplugin/nvmtl_g2_pipeline_shape.c`)

`nvmtl_g2_pipeline_shape_build(metal, air, out, err, err_len)` is a pure function (no allocation, no
I/O, no env reads, no global state, no backend calls) that validates and shapes in this order:

1. null / malformed normalized descriptor and unsupported feature flags;
2. 1x-only sample count (0 resolves to 1 as in the current runtime; 2/4/8x MSAA fails closed with
   `REJECT_MSAA_UNSUPPORTED`);
3. 1..4 contiguous color targets, format map, MTL->G2 write-mask bit permutation (A1/B2/G4/R8 ->
   R1/G2/B4/A8), zero/out-of-range mask refusal, full 1-source blend validation (dual-source factors
   15..18 refused) and legacy blend-mode parity;
4. raster cull/winding/line-fill validation and raw winding -> G2 front-face inversion;
5. depth format/state shaping mirroring the current runtime: combined D24S8/D32F_S8 refused unless
   split, D32F_S8 requires separate planes, D16 depth-only, stencil only with D32F_S8, full
   `MTLStencilOperation` -> GFX11 `DB_STENCIL_CONTROL` mapping, backface auto-enable when back != front;
6. VS/PS AIR metadata invariants: Wave32, direct layout with zero scalars, <=8 sparse buffers
   (`0..30`), exact direct-layout user-SGPR budget, attr-ring/Set-0 offsets, POS0/POS1 export and
   `USE_VTX_POINT_SIZE` parity, `SPI_PS_INPUT_ENA/ADDR` invariants, 1x `SPI_BARYC_CNTL` whitelist,
   `PS_W32_EN`, `DB_SHADER_CONTROL` Z_ORDER/KILL parity, scratch 256B consistency, texture/sampler
   counts and Set-0 layout;
7. MRT shader output parity (single RT low nibble only; 2..4 RT `col_format=4<<4*i`,
   `cb_shader_mask=0xF<<4*i`);
8. sparse `MTLVertexDescriptor` validation (attribute cap 8, layout count, step function/rate,
   stride 0..0x3fff or dynamic, attribute offset/element bounds, supported 33-entry vertex-format
   table) and exact compact-slot algorithm: attributes in capture order first, then VS declared
   buffer bindings in dense order excluding `air.arg_unused` slots; output active layouts in ascending
   Metal buffer index order.

Every rejection leaves `out->eligible == 0`, records one reject bit/reason, and writes a diagnostic
into `out->error` and the caller `err` buffer. Rejection occurs before any backend callback.

### 1.3 `src/nmplugin/nvmtl_g2_backend_ops.{h,c}` contract (ABI v1)

`nvmtl_g2_backend_ops` is an ABI-versioned table (`abi_version`, `struct_size`, optional `name`,
`ctx`, `commit_pipeline_shape`, zero `reserved[4]`):

- `nvmtl_g2_backend_ops_check()` validates the table only; it never invokes a callback.
- There is **no public prebuilt-shape submit API**: the contract exposes no function accepting a
  caller-supplied `nvmtl_g2_pipeline_shape`. A mutable caller-owned shape is diagnostic output only
  and can never be handed to the backend.
- `nvmtl_g2_backend_build_and_commit()` is the only handoff. It validates ops, builds a **fresh checked stack-local shape** with `nvmtl_g2_pipeline_shape_build()`, copies that local snapshot to
  `out_shape` for diagnostics, revalidates the fresh local shape (ABI/size, eligible, reject mask,
  reason, 1x sample count, MRT mask parity), and invokes `commit_pipeline_shape(ctx, &local)` only
  with the fresh local shape. Rejected input returns `NVMTL_G2_BACKEND_ERR_REJECTED` with zero
  callback calls and rejected diagnostics in `out_shape`.
- **Invalid ops invalidate stale output**: when `nvmtl_g2_backend_ops_check()` fails, `out_shape`
  (if non-NULL) is cleared and marked `eligible=0`, `reject_mask=NVMTL_G2_SHAPE_REJECT_BACKEND_OPS`,
  `reason=NVMTL_G2_SHAPE_REASON_BACKEND_OPS` with the error copied into `out_shape->error` and the
  caller `err` buffer, so a previously successful snapshot cannot be mistaken for a current result.
- **Reused output**: mutating `out_shape` fields (for example setting `sample_count=4` or
  `eligible=2` on a stale successful snapshot) cannot affect a later `build_and_commit()` call: a
  fresh local shape is rebuilt from the normalized Metal/AIR input each time. Reusing the same
  output variable with an invalid 4x MSAA descriptor returns `NVMTL_G2_BACKEND_ERR_REJECTED` with
  zero callback calls and replaces the output with fail-closed rejection diagnostics.
- Stage 3A provides no production adapter and no runtime caller. CPU mocks in the test suite stand in
  for both future in-tree G2 emitter and RADV adapters. The callback receives a stack-local shape
  valid only for the duration of the call; a future adapter that retains state must copy it.

### 1.4 Review follow-up on b75597c (unchecked public handoff)

The initial stage 3A commit exposed a public prebuilt-shape submit helper that trusted mutable status
fields (`eligible`, reject mask, and shaped fields such as `sample_count`) from caller memory. The
follow-up removes that public entry point entirely. The callback is reachable only through
`nvmtl_g2_backend_build_and_commit()` with a fresh checked stack-local shape; the test suite proves reused
output, mutated stale output, invalid 4x MSAA input and invalid ops never reach the callback, and the
source/symbol audit rejects both the obsolete symbol name and any exported object symbol for it.

## 2. Grounding in real current G2 shapes

The C test suite uses the exact Stage 3 fixture metadata (`tests/fixtures/stage3_air` and
`tools/native_render_g2_probe.c`):

- `gfx_vs_3d_vbo_color`: `rsrc1..4 = 082C0003/0000000D/003FFFFF/03800001`, Wave32, 6 user SGPRs,
  1 param export + attr ring offset 2, SCRATCH_EN=1 with 3072 B/wave.
- `gfx_ps_3d_vertex_color`: `rsrc = 002CC001/00000000/007F003F/00030000`, `spi_ps_input_ena/addr=2`,
  `spi_ps_in_control=0x8001`, `col_format=0x04`, `cb_shader_mask=0x0F`, `baryc=0x00020000`,
  `db_shader_control=0x10`, no textures/scratch.
- `gfx_ps_3d_mrt2_color`: `rsrc = 002C0003/00000001/007F003F/00070000`, `col_format=0x44`,
  `cb_shader_mask=0xFF`, PS scratch 3072 B/wave.
- Real scenes: 1x BGRA8 indexed triangle, D32F LESS depth occlusion, 2-RT MRT2, and MRT4
  (`0x4444`/`0xFFFF`).
- Parity is pinned by compile-time `_Static_assert`s against existing G2/core/AIR/baryc headers for
  all supported raw Metal formats/enums, G2 color/depth/compare/stencil/cull/front-face/blend/VBO
  enums, reject bits 0..20, SPI/baryc/DB shader masks, SGPR sentinel, and bounds; runtime tables in
  the test cover all 8 color formats, all 33 supported vertex formats + element bytes, write-mask
  permutation, blend-mode derivation, stencil op mapping, and compact-slot sparse mapping.
- Rejection tests cover malformed input, unsupported MSAA (2x/4x/8x), combined depth/stencil,
  unsupported formats, dual-source blend, MRT shader mismatch, pipeline feature flags, vertex
  descriptor bounds, AIR metadata invariants, sparse buffer binding errors and ops/shape malformed
  states; every rejection asserts the CPU mock backend callback count is zero.
- Review follow-up tests prove no public unchecked handoff is reachable: a valid build followed by
  caller-side mutation of `out_shape` (`sample_count=4`, `eligible=2`, `wave_size=16`) still gives
  the callback a fresh valid local shape; reused output with invalid 4x MSAA input or an invalid ops
  table keeps callback count zero and replaces/invalidates the stale output (`BACKEND_OPS`); the mock
  records that the callback pointer is never the caller-owned output address; valid Stage 3/MRT
  parity remains unchanged (1,635 checks, 0 failures). The Python source/symbol audit rejects the
  obsolete public handoff symbol in every new file and checks `nm -g` on the production objects.

The source/symbol/dependency audit in `tests/test_item304_g2_backend_stage3a.py` also strips C
comments/strings from the four new production files, rejects Vulkan/SPIR-V/LLVM/RADV/translator/
IOKit/Metal includes and tokens, checks `nm -u` on both production objects against a strict
libc/stack allowlist, rejects forbidden undefined symbols, and checks `otool -L` on the test binary
contains only `/usr/lib/` + compiler sanitizer runtime with no Vulkan/LLVM/translator/RADV names.

## 3. Exact later RADV adapter extraction and stage 3B integration

Stage 3A deliberately stops at the pipeline-shape boundary. The following is the exact handoff for the
next PRs (no part of it is implemented or wired here):

### 3.1 Existing runtime mapping to replace in 3B

`src/nmplugin/nvmtl_native_render_g2_runtime.c` currently duplicates the mappings now frozen in the
shape builder. Stage 3B should move the following functions onto the shape builder outputs (removing
the duplicate mapping only after parity tests pass; the existing RADV fallback path stays intact):

- `g2_rt_map_color_format`, `g2_rt_map_vfmt`, `g2_rt_validate_vdesc`;
- `g2_rt_map_blend_state`, `g2_rt_map_blend`, `g2_rt_map_stencil_op`, `g2_rt_convert_ds`,
  `g2_rt_cull_from_raw`, `g2_rt_winding_from_raw`;
- the descriptor-vs-compiled shader checks in `g2_rt_validate_shader_meta` that the shape builder
  already enforces at metadata level (MRT col_format/CB mask, SPI input/baryc, DB shader control,
  direct-layout user SGPR budget, scratch consistency, sparse buffer maps); ISA bytes/endpgm/
  unconditional-discard checks remain in the runtime/G1 validators, not in the shape TU;
- the compact `vd_compact_of` logic in the per-draw encoder must read
  `shape.metal_slot[0..30]`, `shape.vertex_layouts[]` and `shape.vertex_attrs[]` instead of
  recomputing attribute-first + VS-binding-order slots; layout output order and dynamic-stride
  deferral must match exactly.

### 3.2 Exact RADV adapter extraction boundary (later PR, not 3A)

When extracting the RADV/compiler/loader edges, keep the shape TU free of them and move these pieces
behind a separate backend adapter module (suggested `nvmtl_g2_radv_adapter.c` plus a second
`nvmtl_g2_backend_ops` ABI version if pass/draw callbacks are added):

1. **RADV/Vulkan runtime edge** — `src/nmplugin/nvmtl_vk.{h,c}` (ICD `dlopen`/loader, `nvmtl_vk_*`
   calls used by capture/sync) stays the existing default path; no Vulkan header or call may enter
   the shape/builder translation units.
2. **Compiler edge** — AIR -> NIR -> ACO compilation (`nvmtl_air_nir_loader.c/.h`,
   `nvmtl_air_nir_compile_graphics_g2_ex`, `nvmtl_g2_runtime_compile_graphics_air_fc`) becomes an
   optional backend/compiler service invoked outside the pure builder. The shape builder consumes
   only the already-produced normalized AIR metadata (`nvmtl_g2_air_metadata`), never the compiler
   or dylib handle; the existing `NVMTL_RENDER_G2_AIR_NIR` default-OFF behavior is untouched.
3. **Commit/encode edge** — the backend-specific parts of
   `nvmtl_g2_runtime_encode_and_submit` (compile hook invocation, `g2_rt_register_isa`, native
   scratch/BO preparation, `nvmtl_native_*` submit/fence paths) are wrapped by the future
   `nvmtl_g2_backend_ops.commit_pipeline_shape` / later pass-draw callbacks. That callback receives
   only the fresh stack-local shape from `nvmtl_g2_backend_build_and_commit()`; a future adapter that
   retains shape state must copy it before returning (the pointer is not caller memory and does not
   outlive the call). The first adapter should wrap the existing G2 emitter (`nvmtl_g2_emit_pass`)
   for parity; the RADV fallback adapter remains behind the existing default-OFF gates and must
   preserve exact current fallback decisions, telemetry and `NVMTL_G2_FB_*` bucket mapping (add a
   `shape.reject_mask -> NVMTL_G2_FB_*` mapping table in 3B instead of reusing the runtime's
   `g2_rt_reject_bits_to_fb` blindly for new bits, including `BACKEND_OPS`).
4. **No runtime behavior change in 3A** — because this PR adds no include/caller to existing files,
   default-OFF gates, kill switch, exact `NVMTL_RENDER_ALLOW_PROC`, critical-process refusal, Wave32
   interlock and 4x MSAA/resolve refusals are byte-for-byte unchanged; stage 3A source is audited
   unwired at that stage. Item 315 stage 3C later scopes the single production consumer
   (`nvmtl_native_render_g2_runtime.c`, via the Item 309 adapter) while preserving all of those
   default gates and legacy fallback precedence.

### 3.3 Stage 3B integration steps (separate PR)

1. Include the new headers in the runtime only in the 3B PR; call
   `nvmtl_g2_pipeline_shape_build()` once per captured pipeline during preflight (before compile,
   `register_isa`, scratch allocation or submit). On failure map `shape.reject_mask` to the existing
   fallback telemetry bucket and fail closed exactly as the current preflight does.
2. Replace the mapping/validation duplicates listed in 3.1 by consuming `nvmtl_g2_pipeline_shape`
   (color targets, depth/stencil, raster, VS/PS metadata, compact vertex slots). Keep capture APIs,
   pass/draw decoding, native VMID-B/mirror checks, fence/flush packets and the G2 emitter unchanged.
3. Implement a thin default-in-tree `nvmtl_g2_backend_ops` adapter whose `commit_pipeline_shape`
   stores the validated shape and confirms the runtime pipeline record is complete; keep CPU mock
   hook coverage proving every unsupported/malformed pipeline returns before compile/register/submit.
4. Only after runtime parity passes may a follow-up PR extract the RADV/Vulkan/compiler edge into a
   separate adapter implementation selected behind the existing opt-in; removal of direct
   dependencies from the standalone core is a later level-1/level-2 independence claim, not made by
   3A.

## 4. Files changed

- `src/nmplugin/nvmtl_g2_pipeline_shape.h` — new pure-C normalized Metal/AIR input + G2 shape output
  contract and reject/reason enum (ABI v1).
- `src/nmplugin/nvmtl_g2_pipeline_shape.c` — new checked builder (pure C11, standard headers only).
- `src/nmplugin/nvmtl_g2_backend_ops.h` — new backend-ops ABI-v1 contract.
- `src/nmplugin/nvmtl_g2_backend_ops.c` — new checked ops table + fresh-local
  build-and-commit boundary (no public prebuilt-shape submit API).
- `tests/test_item304_g2_pipeline_shape.c` — CPU-only parity/rejection/mock-backend test suite.
- `tests/test_item304_g2_backend_stage3a.py` — source/symbol/dependency/documentation audit +
  compiler/test driver.
- `tests/run_item304_g2_backend_stage3a.sh` — standalone offline test runner (no Makefile/CI edits).
- `docs/item304-native-g2-backend-ops-stage3a.md` — this record.

No existing runtime, AIR, build, CI, gate or Makefile file is modified.

## 5. Verification (CPU only; no hardware claim)

```sh
nice -n 15 sh tests/run_item304_g2_backend_stage3a.sh
# or directly:
nice -n 15 python3 -B tests/test_item304_g2_backend_stage3a.py

# focused direct C run under ASan/UBSan (same command the runner uses):
nice -n 15 clang -std=c11 -Wall -Wextra -Werror -O1 -g \
  -fsanitize=address,undefined -fno-sanitize-recover=all -Isrc/nmplugin \
  src/nmplugin/nvmtl_g2_pipeline_shape.c src/nmplugin/nvmtl_g2_backend_ops.c \
  tests/test_item304_g2_pipeline_shape.c -o /tmp/item304_g2_shape && \
  ASAN_OPTIONS=detect_leaks=0 /tmp/item304_g2_shape

# privacy audit for the PR diff:
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
```

Expected C summary: `Item304 stage 3A: 1635 checks, 0 failures` (C suite, CPU mocks only). The Python
runner also audits the four new production files for forbidden includes/tokens, rejects the obsolete
public prebuilt-shape submit symbol in every new file and in production-object `nm -g` output,
confirms stage 3A is unwired and frozen invariants (`kKextBuild=36`, G2 fallback bucket count 13,
capture diag count 37, 4x MSAA/refuse invariants) are unchanged, and checks object symbols/dylib
dependencies.

## 6. Limitations / remaining

- Stage 3A covers the pipeline shape contract and checked builder only: no pass/draw/command-buffer
  adaptation, no resource/VA/fence/surface validation, no ISA byte/endpgm/unconditional-discard
  validation (still enforced by existing runtime/G1 validators), no compiler service extraction, no
  runtime wiring, and no RADV/Vulkan/libLLVM dependency removal. There is no public prebuilt-shape
  submit API; only the fresh-local `build_and_commit()` handoff exists. Item 315 stage 3C now wires
  the adapter per draw into the production runtime while retaining those legacy nonshape validations.
- No live GPU/Metal/IOKit read/write, no hardware probe, no deployment, no full CI run (full CI is at
  integration); all evidence above is CPU/offline only.
- Full CI integration, runtime wiring, and RADV adapter extraction remain for stage 3B and later
  stages. No merge is performed by this change.
