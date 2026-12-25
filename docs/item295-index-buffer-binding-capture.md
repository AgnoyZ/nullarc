# Item 295 — next SceneKit 1x blocker after Item 294: indexed-draw IBO binding capture (offline)

- **Status:** offline audit + bounded additive diagnostic only. No Metal/GPU call, no live probe, no host
  state change, no driver build/sign/install, no deployment, no reboot, no gate default change, no hardware
  claim.
- **Base:** `origin/main` = `292fd3d45684b97c288a78b789c51a2f2b492648` (PR #255 / Item 294 merge; Items
  291–294 preserved). Worktree branch `AgnoyZ/item295-next-scenekit-blocker` at base.
- **Frozen invariants kept:** `NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF` and
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain exact-`"1"` default-OFF; `NVMTL_AIR_COMPILER_FC` stays default-ON
  with exact `FC=0` kill-switch; 4x MSAA stays fail-closed (`0x400`/`0x800`); the 37 capture diagnostic bits
  and 13 G2 fallback buckets are unchanged; `kKextBuild=36`; Wave32 compute interlock untouched.

## 1. Evidence chain and next actual blocker

- Item 275 §3/§6 documented the SceneKit 1x Private 262144-byte fragment buffer (`storage 2`) and required a
  capture-only `stage/slot/metal_index/offset/size/storage` diagnostic before any live attempt. Item 294
  implemented that bounded diagnostic for VS/PS buffer slots (`docs/item294-binding-capture-diagnostics.md`).
- The retained Wave 18C follow-up documentation records that SceneKit's **vertex/index buffers are
  `MTLStorageModeManaged`** (`docs/wave18c-scenekit-followup.md` §3). Item 287 made Managed buffers
  G2-admissible only through the ordered snapshot mirror and states that **VS/PS/IBO bound slices** enforce
  the Item 284 16-byte alignment, canonical VA, non-overflowing and declared-size/bounds contract.
- `src/nmplugin/nvmtl_native_render_g2_runtime.c` validates an indexed draw's IBO through
  `g2_rt_managed_slice_validate()` / `g2_rt_private_slice_validate()` with `ibo_offset`, `ibo_buf_size` and
  `ibo_va_b`; a Managed IBO bound with a legal Metal slice offset that is not 16-byte aligned (for example
  offset 4, 8 or 12) would refuse `va_align16` and latch sticky DESYNC under
  `NVMTL_RENDER_G2_MANAGED_BUF=1`.
- Item 294's diagnostic walks only `draw_vs_bufs` / `draw_ps_bufs`; it never emits the indexed draw's IBO
  `offset`/`size`/`storage`. In addition, `g2dd.ibo_is_managed` is set only when the Managed gate is active,
  so a capture-only run with gates default-OFF cannot infer the real IBO Metal storage class from flags.
- **Next actual actionable blocker:** the indexed-draw **IBO binding facts** (offset, bound size, real Metal
  storage class, and whether an indexed draw supplied IBO metadata at all) are absent from the bounded
  binding diagnostic. Without them, a capture-only SceneKit run cannot tell whether the Managed/Private IBO
  would satisfy the Item 284/287 slice contract (or would fail closed `va_align16`/`bounds`) before enabling
  the default-OFF mirrors. Retained logs also predate Items 291–295 and contain no `nvmtl-g2: bind` rows; the
  Item 290 candidate was built from base `22288d0`, before Items 291–295, so no retained evidence
  contains these rows.
- **Staged evidence plan:** the actual missing evidence is a fresh owner-approved capture-only SceneKit 1x run
  on a candidate built from current main, with `NVMTL_RENDER_G2_LOG=1` and the Private/Managed/GFX_TEX_EXT
  gates default-OFF so every draw fails closed (`g2_native_draws=0`, `g2_submits=0`, RADV fallback intact),
  recording exact `stage=vs`, `stage=ps` and `stage=ibo` rows (see §5). No GPU/hardware probe, live-state read
  or write, deployment or reboot was performed by this item.

## 2. Offline implementation (additive, read-only, same gate)

- **Captured IBO storage class:** `nvmtl_g2_runtime_draw_desc.ibo_storage_class` is recorded unconditionally
  from `b->_storage` in `-[NVMTLRenderCommandEncoder drawIndexedPrimitives:...]` (using
  `NVMTL_G2_BUF_STORAGE_SHARED|MANAGED|PRIVATE|UNKNOWN`), independent of the Private/Managed mirror gates.
  This is diagnostic metadata only and never changes validation/commit or mirror ownership.
- **Bounded IBO rows:** the existing `nvmtl_g2_runtime_capture_log_buffer_bindings()` entrypoint is gated by
  exact `"1"` `NVMTL_RENDER_G2_LOG=1` only (default-OFF; read-only) and appends, for each captured indexed
  draw, at most one deduplicated line:
  `nvmtl-g2: bind stage=ibo offset=<byte offset> size=<bound size> storage=<shared|managed|private|none|unknown> state=<indexed|unknown>`.
- Non-indexed draws emit no IBO row. An indexed draw with no captured IBO facts (indirect/tessellation stub,
  `ibo_buf_size == 0`) fails closed as `offset=0 size=0 storage=none state=unknown`; an unset/ambiguous
  storage class reports `unknown` and never fabricates `shared`.
- IBO rows share the existing global 64-line bound and one `nvmtl-g2: bind truncated max=64` summary; no raw
  GPU VAs, native pointers, object identity or unbounded data are emitted. VS/PS rows, their states, and the
  gate are unchanged; no validation, liveness, commit or mirror behavior changes.

## 3. Source paths

- `src/nmplugin/nvmtl_native_render_g2_runtime.h` — captured IBO storage field and diagnostic API doc.
- `src/nmplugin/nvmtl_native_render_g2_runtime.c` — bounded IBO row helper/call inside the Item 294 block.
- `src/nmplugin/NVMTLObjects.m` — unconditional `ibo_storage_class` capture in the indexed-draw G2 path.
- `tests/test_native_render_g2_runtime.c` — `test_item295_index_buffer_binding_diag()` model coverage.
- `tests/test_item295_ibo_binding_capture_diag.py` — source/invariant contract.
- `docs/item295-index-buffer-binding-capture.md` — this record.

## 4. Offline verification (CPU only; no hardware claim)

```sh
nice -n 15 make -j2 test-native-render-g2-runtime
nice -n 15 make -j2 test-item295-ibo-binding-capture
nice -n 15 make -j2 test-item294-binding-capture-diag test-item292-scenekit-texture-blockers test-item293-unused-texture-liveness
nice -n 15 make -j2 check-stage3-air-nir-phase5
nice -n 15 make -j2 test-wave18c check-wave18c test-native-render-g2
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
```

Model coverage: indexed draw from the capture path emits the existing VS/PS rows plus one IBO row with exact
`offset`/`size` and unconditional `managed` storage; default-OFF and non-`"1"` gate silence; private/shared
explicit classes; unknown class not fabricated; legacy managed flag fallback; indirect/no-captured IBO fails
closed as `storage=none state=unknown`; 70 indexed draws share the 64-line bound with one truncation summary;
no raw VA/pointer/object identity; read-only (no latch, native acquisition, compile or submit).

## 5. Exact missing evidence and staged next steps (not executed here)

**Next evidence run (owner-approved; capture-only, fail-closed):** fresh candidate built from current main
with Items 291–295, recorded SHA-256/UUID/CDHash and a fresh rollback pack; hardened read-only pre/post gate;
one process, `--frames 1`, no shadow-diff, no `NVMTL_COMPUTE_P3`, Wave32 interlock preserved, exact G2 opt-in
and `NVMTL_RENDER_G2_LOG=1`, while `NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF`,
`NVMTL_AIR_COMPILER_GFX_TEX_EXT` and `NVMTL_RENDER_SHADOW_DIFF` stay unset/off. Every SceneKit 1x draw must
fail closed (`g2_native_draws=0`, `g2_submits=0`, `refuse mask=0x10` RADV fallback) and 4x MSAA must stay
`0x400`/`0x800`; the run only collects the bounded `nvmtl-g2: bind` rows.

Required rows (complete, no `slot=unknown` for a declared live slot, no `bind truncated max=64`):

- `stage=ps`: the live PS slot 0/3 rows with exact `metal_index`, `offset`, `size` and which row is
  `storage=private` (the 262144-byte buffer), plus `unused` rows for the sparse unused slots.
- `stage=vs`: live slots 0/1 and any extra bound VS slot (for example vertex data at Metal index 18) with
  exact `offset`/`size`/`storage=shared|managed|private` and state.
- `stage=ibo`: every indexed draw's `offset`, `size` and `storage` (SceneKit's Managed index buffer);
  `state=indexed` is required — `state=unknown` or `storage=unknown` means the capture is incomplete.
- **Not covered by this diagnostic:** IBO driver-side mirror flags/ownership and binding-offset effects beyond
  captured facts; the Item 291 pixel diff and telemetry acceptance still require the separate Phase C run.

**Decision boundary before any later code change:**

1. If all live VS/PS/IBO offsets are 16-byte aligned, declared sizes match the buffer lengths, and IBO rows
   are complete: the Item 284/287 static contract is satisfied; extend the staged work to the Item 275 §6
   synthetic probe (1A–1E) with Private and Managed gates enabled one at a time, then Phase C `--frames 1`
   with the Item 291 pixel diff (fresh owner approval each). No offset-specific source change is supported.
2. If `stage=ibo` (or a PS/VS live row) shows a nonzero non-16-byte offset (for example 2/4/6/8/12) or a
   size mismatch: current Item 284/287 validation correctly refuses fail-closed (`va_align16`/`bounds`, sticky
   DESYNC). Any relaxation or offset-aware slice admission would be a new, separately owner-approved design
   with reusable CPU-only tests; do **not** flip gates or weaken validation to admit it.
3. If any `stage=ibo` row is `state=unknown`/`storage=unknown` or the output is truncated, the capture is
   incomplete: next offline work is diagnostic completeness (capture-path coverage/bounds) with CPU-only
   tests, before any live attempt.

**Implementation boundary (do not cross without evidence/approval):** do not enable or change defaults of
`NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF`, `NVMTL_AIR_COMPILER_GFX_TEX_EXT` or any other
runtime gate; never use `NVMTL_COMPUTE_P3` as a Private switch; do not relax Item 284/287 16-byte/canonical/
bounds checks, Item 285/292/293 liveness, or Item 294/295 diagnostic/line bounds; do not touch kernel, kext,
EFI, NVRAM, AuxKC, SIP or AMFI; do not run GPU/hardware probes, deploy, or reboot in this item. Future tests
for any evidence-driven change belong in `tests/test_native_render_g2_runtime.c` plus a Python contract test and
offline-CI wiring, covering misaligned offsets, canonical/bounds overflows, Private/Managed gate interactions,
and fail-closed unknown/truncated captures.

## 6. Remaining / not claimed

- No SceneKit hardware success claim. No GPU run, hardware probe, live-state read/write, deployment or reboot
  was performed. `NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF` and
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain default-OFF and unverified on hardware.
- The exact SceneKit 1x Private PS slot/offset and Managed IBO offset remain unmeasured in retained evidence;
  a fresh candidate containing Items 291–295 and an owner-approved capture-only run are still required.
