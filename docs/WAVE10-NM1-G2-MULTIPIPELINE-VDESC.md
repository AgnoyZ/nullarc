# Wave 10 W10-NM1 — Native Render G2 Multi-Pipeline, Multi-Slot Buffers & `MTLVertexDescriptor`

**Status:** Offline-complete. Branch `AgnoyZ/wave10-nm1-g2-multipipeline-vdesc`, based on `origin/main` `a354477c`.
Strictly offline: zero GPU submissions, zero live Metal/IOKit probes, zero system/EFI/AuxKC/NVRAM/sysctl mutations.
Everything below is reachable only with the existing `NVMTL_RENDER_G2=1` opt-in; the default
(`NVMTL_RENDER_BACKEND` unset/`radv`, or `NVMTL_RENDER_G2` unset/`!=1`) is byte-for-byte untouched.

## Scope

Native Render G2 previously allowed one `MTLRenderPipelineState`, identical fixed state across all draws in a
render pass, only `buffer(0)` per stage, and rejected `MTLVertexDescriptor` (`[[stage_in]]`). W10-NM1 lifts those
three restrictions behind clean, fail-closed gates:

### A. Multi-pipeline & per-draw dynamic state
- Every draw carries its own pipeline index and full dynamic-state snapshot
  (`viewport`, `scissor`, `cullMode`, `winding`, `depthStencilState`, stencil refs, blend/write mask).
- `nvmtl_g2_emit_pass()` emits only changed state deltas between consecutive draws:
  `PA_SC_VPORT_*`/`PA_CL_VPORT_*`, `PA_SC_WINDOW/GENERIC/VPORT_SCISSOR_*`, `PA_SU_SC_MODE_CNTL`,
  `PA_CL_CLIP_CNTL`, `DB_DEPTH_CONTROL`/`DB_STENCIL_CONTROL`/`DB_STENCILREFMASK[_BF]`,
  `CB_TARGET_MASK`/`CB_BLENDn_CONTROL`/`SX_MRTn_BLEND_OPT`.
- Pipeline registers (`SPI_SHADER_PGM_LO/HI_ES|PS`, `RSRC1..4`, `GE_PC_ALLOC`, `SPI_PS_INPUT_*`,
  `SPI_BARYC_CNTL`, `DB_SHADER_CONTROL`, `SPI_SHADER_COL_FORMAT`, `CB_SHADER_MASK`, `SPI_VS_OUT_CONFIG`,
  `VGT_PRIMITIVE_TYPE`, `VGT_INDEX_TYPE`) are re-emitted only when the pipeline/state actually changes, while
  per-draw `USER_DATA_GS/PS`, `GE_INDX_OFFSET`, `VGT_INSTANCE_BASE_ID` and the draw packet remain per draw.
- New telemetry: `g2_pipeline_switches`, `g2_state_switches` (runtime `nvmtl_g2_runtime_stats` +
  `nvmtl_g2_runtime_note_switch_hit()`), and `nvmtl_g2_validate_info_t.pipeline_switch_count` /
  `state_delta_count` from the core validator.

### B. Multi-slot buffers (`0..7`) + `setVertexBytes:` / `setFragmentBytes:`
- Capture snapshots every bound vertex/fragment buffer slot per draw (not only slot 0).
- Direct Graphics ABI v2 USER_DATA layout generalized to `N` buffer BDAs:
  - VS: `[0..2N-1]` buffer BDAs, `[2N..2N+3]` attribute ring, optional 2-dw vertex-input table, optional
    inline V# descriptors or VBO table BDA, trailing `base_vertex`/`first_instance`.
  - PS: `[0..2N-1]` buffer BDAs, then the Set-0 T#/S# table BDA at `[2N..2N+1]` when textured.
  - `N = 1` is byte-identical to the previous single-buffer layout.
- Fail-closed `UNSUPPORTED_STATE` when a bound slot exceeds the shader's declared `n_buffers`, a declared BDA is
  missing, or the buffer lacks an aligned native VMID-B backing. `setVertexBytes:`/`setFragmentBytes:` ring or
  scratch buffers are given a native VMID-B backing before capture.
- Single-buffer (`slot 0`) legacy stride/range validation is preserved unchanged.

### C. Bounded `MTLVertexDescriptor` (`[[stage_in]]`)
- Capture records attributes (location, buffer index, raw `MTLVertexFormat`, offset) and buffer layouts
  (stride, dynamic-stride flag, step function, step rate 1).
- Supported formats: `Float2`, `Float3`, `Float4`, `UChar4Normalized`, `UShort2`, `UInt`, `Int`;
  `MTLVertexStepFunctionPerVertex` and `MTLVertexStepFunctionPerInstance` with `stepRate == 1`.
- Per-attribute GFX11 V# (`SQ_BUF_RSRC_WORD0..3`) built with exact `gpu_va = buffer_va + attribute.offset`,
  layout stride (static or dynamic `attributeStride`), format encoding, and `NUM_RECORDS = avail / stride`.
- A 32-entry × 16-byte VS vertex-input table (`{ u64 buffer_va; u32 stride; u32 offset; }`) is staged in a
  64-byte-aligned high-window VMID-B aux slot and its BDA is emitted in `USER_DATA_GS` for `[[stage_in]]`.
  When inline V# budget is exhausted, an 8-entry V# table is staged in the same aux slot.
- Fail-closed `UNSUPPORTED_STATE` on unsupported vertex formats, undeclared layout buffers, bad stride, an
  attribute offset exceeding its stride, out-of-bounds buffered ranges, or a declared `stage_in` VS with no
  vertex descriptor.

## Invariants preserved

- `kKextBuild` remains 36; `src/phxbringup/` untouched.
- All seven proven GFX11 hardware invariants in `nvmtl_native_render_g2.c` /
  `nvmtl_native_render_g2_runtime.c` remain: NGG-VS `s[0:1]` prefix `0xBE8E010C`, PS alpha-function/`DB_SHADER_CONTROL`
  parity, dynamic `GE_PC_ALLOC` from VS `RSRC4`, split PWS `RELEASE_MEM` + 64-bit EOP fence, `SPI_PS_INPUT_ENA/ADDR`
  validity + `SPI_BARYC_CNTL == 0x00020000`, DB `SW_MODE=24` + 64 KiB alignment, MRT0/MRT1 parity.
- Default/off path unchanged; G2 remains default-OFF and fail-closed with zero GPU submission on any unsupported
  state.

## Offline verification

- `tests/test_native_render_g2_runtime.c` (ASan/UBSan): multi-pipeline pass (opaque + premul overlay), per-draw
  viewport/scissor/cull/winding switches, multi-slot VS/PS buffers + emitted USER_DATA, slot-beyond-`n_buffers`
  rejection, vertex descriptor `[[stage_in]]` (Float3 pos + UChar4Normalized color) with table/V# emission and
  invalid format/stride/offset rejections, plus all pre-existing fail-closed and IB-mutation suites.
- `tests/test_native_render_g2.c`: core emitter/validator incl. new delta validation and V# format table.
- `tools/metal_native_render_g2_probe.m` + `tests/test_metal_native_render_g2_probe.py`: new offline scene plans
  `multi_pipeline_state` and `vertex_descriptor_stage_in` under `--dry-run` / `--self-test` / `--validate-source`
  (never `--live`).

## Non-goals / fail-closed

Tessellation/geometry/mesh shaders, MSAA > 4x, multiple MRT > 2, exotic vertex formats, `PerPatch`/dynamic step
functions, `stepRate != 1`, and indirection/argument-buffer vertex fetching remain unsupported and fall back to
RADV with an explicit telemetry reason.
