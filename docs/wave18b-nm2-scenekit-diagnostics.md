# Wave 18B Track B (W18B-NM2, Item 272) — SceneKit 1x Capture/Remap Breadth & Refusal Diagnostics

- **Track:** Wave 18B Track B (pure userland `NVMTLDriver.bundle`; `kKextBuild` stays `36`).
- **Mode:** 100% offline implementation + unit/contract tests. No live GPU run, no kext/EFI/AuxKC/NVRAM edits.
- **Frozen invariants kept:** `NVMTL_AIR_COMPILER_FC` and `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain exact-`"1"`
  default-OFF; the Wave32 compute interlock is untouched; 4x MSAA stays fail-closed (`0x400` / `0x800`); the 13 G2
  fallback buckets and all existing capture diagnostic bit positions are unchanged. No new public env vars.

## 1. Sparse Metal buffer capture breadth (`0..30`, 32 capture slots)

- `NVMTL_G2_RUNTIME_MAX_VERTEX_BUFFERS` / `NVMTL_G2_RUNTIME_MAX_FRAGMENT_BUFFERS` are widened from `8` to `32`
  (Metal buffer indices `0..30`; slot `31` spare). `vbuf_slot_oob` / `fbuf_slot_oob` now latch **only** for
  `slot >= 32`, and the exact offending slot is recorded in the capture diagnostic detail.
- `MTLVertexDescriptor` layouts are captured for Metal `bufferIndex` `0..30` (`NVMTL_G2_RUNTIME_MAX_VERTEX_LAYOUTS`).
  At encode/compile validation the union of Metal buffer indices referenced by vertex attributes and the VS shader's
  declared `[[buffer(N)]]` bindings is remapped to compact G2 BDA slots `0..7`; more than 8 distinct slots fails
  closed with an explicit diagnostic.
- Compiled sparse `buffer_binding[b]` (Metal index `0..30`, `n_buffers <= 8`) is validated by
  `nvmtl_air_nir_gfx_layout_validate_sparse_buffers()` and the G2 compile validator; dense compiler slot `b` maps to
  compact G2 BDA slot `b`. `> 8` declared buffers per stage or Metal index `>= 31` fails closed.
- Bound-but-undeclared buffer slots are **pruned** at draw encode (Metal semantics); every declared slot must still
  be bound and have valid aligned native VMID-B backing (missing declared slot fails closed).

## 2. Per-draw fragment texture/sampler snapshot & Set-0 table plan

- `nvmtl_g2_runtime_capture_record_draw()` snapshots `frag_tex[0..7]` and `frag_samp[0..7]` (plus format override
  and compare function) per draw, so an encoder that binds different textures to slot 0 across draws (e.g.
  `gfx_tex_ext_formats` Pass C: 7 draws / 7 textures) preserves each draw's exact state.
- Pass encode builds distinct 64B-aligned Set-0 descriptor tables inside the existing Set-0 staging buffer for each
  distinct draw state (identical states share one table). `nvmtl_g2_runtime_submit_result` exposes
  `draw_ps_desc_table_count` and `draw_ps_desc_table_va[]`; staging-capacity exhaustion fails closed.
- **Shared contract with Track A:** under `#ifdef NVMTL_G2_DRAW_HAS_PS_DESC_TABLE` the runtime wires
  `nvmtl_g2_draw_t.ps_desc_table_va` / `ps_desc_table_dirty` (0 = use pass-level `pass->set0_table_va`). On
  `origin/main` (without Track A) the code compiles cleanly and the runtime plan is still observable via the result.

## 3. Refusal, texture-shape & shadow-compile diagnostics (`NVMTL_RENDER_G2_LOG=1`)

- Exported helpers: `nvmtl_g2_runtime_log_enabled()` (existing) and `nvmtl_g2_runtime_log_line()` (new).
- Pass-level `nvmtl-g2: refuse mask=... reason=...` is emitted when `NVMTL_RENDER_G2_LOG=1` **even under
  `g2_rt_suppress_telemetry=1`** (multipass sub-encodes), without double-counting fallback telemetry.
- Capture diagnostic detail (additive; frozen diag bits unchanged):
  - rejected sampled texture shape: `tex={slot=.. type=.. mips=.. array=.. samples=.. format=..}` via
    `nvmtl_g2_runtime_capture_note_texture_shape()`;
  - offending buffer slot: `buf_oob={stage=vertex|fragment slot=..}`;
  - attachment subresource: `subres={kind=color|depth|stencil index=.. level=.. slice=.. plane=..}` via
    `nvmtl_g2_runtime_capture_note_attachment_subresource()`.
- When a capture is ineligible at capture time and `NVMTL_RENDER_G2_LOG=1`, a bounded read-only shadow compile of the
  captured pipelines runs (`nvmtl-g2: shadow-compile pipe=.. vs=ok|reject ps=ok|reject vs_err=".." ps_err=".."`)
  without registering ISA or submitting anything. With the log unset/0 there is zero extra compile overhead.
- **Commit-site attribution (`NVMTLObjects.m`):** under `#ifdef NVMTL_MP_HAS_LAST_FAIL_MASK` the multipass failure
  mask from `nvmtl_mp_last_fail_mask()` is mapped to the exact frozen G2 buckets (`INVARIANT_REJECT`, `IO_OR_SUBMIT`,
  `GATE_OFF`, `NULL_OR_MALFORMED`, and `UNSUPPORTED_STATE` for feedback/mixed/pass-ineligible), and a
  `nvmtl-g2: mp-refuse mp_mask=.. g2_mask=.. reason=..` line is emitted when the log is enabled. Standalone builds
  fall back to `nvmtl_mp_last_error()` text. The bucket count stays exactly 13.

## 4. Offline verification

```
nice -n 15 make -j2 test-native-render-g2-runtime
nice -n 15 make -j2 test-wave17-nm2 test-wave16-nm3 test-wave15-nm2 test-wave17-integration
nice -n 15 python3 -B tests/test_wave18b_scenekit_contract.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
```

`tests/test_native_render_g2_runtime.c` covers sparse VS/PS buffer remap + pruning, vertex descriptor at
`bufferIndex=16/24`, `> 8` declared buffers fail-closed, `slot >= 32` OOB detail, 7-draw per-draw Set-0 table VAs,
texture-shape diagnostic, suppressed pass-level refusal logging, shadow-compile diagnostics, and the
`nvmtl_air_nir_gfx_layout` sparse binding contract. The SceneKit probe gains offline-only self-test/telemetry for the
same breadth (`--live` is never run by tests).
