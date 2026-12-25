# Item 296 — SceneKit 1x blocker audit after Items 294–295 and staged capture-only plan (offline)

- **Status:** offline audit + CPU-only model/contract tests + source-backed staged plan. No runtime source change,
  no Metal/GPU call, no live probe, no live-state read/write, no driver build/sign/install, no deployment, no
  reboot, no gate default change, no hardware claim.
- **Base:** `origin/main` = `418dd4c5bd920c355906a526c78e048881cd91af` (PR #256 merge of
  `AgnoyZ/item295-next-scenekit-blocker`; PR #256 `MERGED` at `2026-12-25T13:40:57Z`, head `4a68130671b5d9ebb79bf9888e933efa2bfaee13`,
  base `292fd3d45684b97c288a78b789c51a2f2b492648`, no status checks reported). Worktree branch
  `AgnoyZ/item296-next-scenekit-blocker` at that base; this item adds only this record, a Python contract
  test and one C model test, and wires them into `Makefile` / `tools/nullarc_offline_ci.py`.
- **Frozen invariants kept:** `NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF` and
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain exact-`"1"` default-OFF; `NVMTL_AIR_COMPILER_FC` stays default-ON
  with exact `FC=0` kill-switch; 4x MSAA stays fail-closed (`0x400`/`0x800`); the 37 capture diagnostic bits
  and 13 G2 fallback buckets are unchanged; `kKextBuild=36`; Wave32 compute interlock untouched.

## 1. Evidence reviewed (read-only) and what it does not contain

Repository: `docs/item275-private-buffer-g2-safety-audit.md`, `docs/item285-g2-unused-buffer-slots.md`,
`docs/item287-managed-g2-mirror.md`, `docs/item291-scenekit-pixel-diff.md`,
`docs/item292-scenekit-sampled-texture-blockers.md`, `docs/item293-unused-sampled-texture-native-buf.md`,
`docs/item294-binding-capture-diagnostics.md`, `docs/item295-index-buffer-binding-capture.md`,
`docs/wave18c-scenekit-followup.md`, `KNOWN_ISSUES.md`, the Items 291–295 tests, and
`src/nmplugin/nvmtl_native_render_g2_runtime.{h,c}` /
`src/nmplugin/nvmtl_native_render_g2.c` / `src/nmplugin/NVMTLObjects.m`.

Retained local stage artifacts (read-only; none is part of the repository):
`/Users/Shared/nullarc-wave18c-live-20261225/` (including `logs/diag/scn_air/commonprofile_{vert,frag}.ll`),
`/Users/Shared/nullarc-wave18c-followup2-20261225/`,
`/Users/Shared/nullarc-item289-native-live-prep-20261225/REPORT.md`,
`/Users/Shared/nullarc-item290-native-candidate-20261225/ITEM290-PHASE-A-REPORT.md` and its logs.

Findings from that evidence:

1. **The bounded VS/PS/IBO diagnostic rows do not exist in any retained evidence.** No `*.log`, `*.out`,
   `*.txt` or `*.md` under the retained `/Users/Shared/nullarc-*` stages contains `nvmtl-g2: bind` (VS, PS
   or IBO). The Item 290 candidate was built from base `22288d0`, which predates Items 291–295, and the
   retained SceneKit live logs predate Items 285/287/292 (their last refusals are `missing declared VS
   buffer BDA`, `PS buffer binding lacks valid aligned native VMID B backing`, and `non2d_or_mip_tex`).
   Their `g2_native_draws=0`/`g2_submits=0` and 4x `mask=0x800` lines are from older builds and are not
   evidence for current `main`.
2. **Current source parses the retained SceneKit AIR metadata exactly as the diagnostic contract requires.**
   An offline, read-only probe linked against current `nvmtl_air_nir_loader.c` was run on the retained
   `commonprofile_vert.ll` / `commonprofile_frag.ll`: both report `arg_list_present=1`; VS reports
   `n_buffers=3`, `unused=0x4`, Metal indices `0/1/2`; PS reports `n_buffers=6`, `unused=0x36`, Metal
   indices `0..5`; both report empty live texture masks (`tex_mask=0x0 samp_mask=0x0`). Therefore a capture
   run will classify the SceneKit slots as `live`/`unused` (and extra bound Metal slots such as 18 as
   `undeclared`), not `slot=unknown`.
3. **No retained evidence measures the required binding facts.** The exact SceneKit 1x Private PS slot
   (0 or 3) and byte offset, the VS slot 0/1 and extra Metal index 18 offsets/sizes/storage classes, and
   every indexed draw's Managed IBO offset/size remain unmeasured.
4. **The follow-on synthetic probe has no Private/Managed buffer scenes.** `tools/metal_native_render_g2_probe.m`
   allocates every `MTLBuffer` with `alloc_shared_buffer()` (`MTLResourceStorageModeShared`) and every buffer
   offset is zero; `MTLStorageModePrivate` there is used only for texture/depth descriptors. Item 275 §6
   synthetic probe 1B (`Private` at offset 0), 1C (`Private` offsets `0/16/256/4096` and non-16-aligned
   `4/8/12` refusal), 1D (`Managed` VBO/IBO only) and 1E (combined) are therefore not representable by any
   existing probe scene. Item 275 §6's "existing G2 synthetic probe harness" cannot run them as written.

## 2. Source audit result: the next actionable blocker

**Primary blocker — missing runtime evidence, not an offline source defect.**

With every runtime gate default-OFF, the current SceneKit 1x pass still fails closed to RADV; there is no
new source defect that should be changed without measurements. Item 295 §5's decision boundary cannot be
applied until a fresh, owner-approved **capture-only** SceneKit 1x run on a candidate built from current
`main` (containing Items 291–295 and this item) records the complete bounded `nvmtl-g2: bind` rows. The
lines already exist in current code: `nvmtl_g2_capture_bind_buffer()` records the real Metal storage class
unconditionally, `drawIndexedPrimitives` records `ibo_storage_class` unconditionally, VS slots `0..31`
(including Metal index 18) are captured, and `nvmtl_g2_runtime_capture_log_buffer_bindings()` is gated by
exact `NVMTL_RENDER_G2_LOG=1` only with the 64-line bound. The missing piece is the runtime evidence.

The offline model test added here (`test_item296_scenekit_binding_diag_model` in
`tests/test_native_render_g2_runtime.c`) pins a synthetic SceneKit `commonprofile`-shaped pass (3 indexed
draws; VS live 0/1 + bound extra Metal slot 18 + unused dense slot 2; PS live 0/3 with slot 3 as the
262144-byte Private binding + unused dense slots 1/2/4/5; Managed 8712-byte IBO at offsets 16/32/48) and
proves the current diagnostic emits 13 complete, deduplicated rows with no `slot=unknown`,
`storage=unknown` or truncation, and with no raw VA/pointer/object identity. No runtime behavior changed.

**Secondary offline prerequisite (after the capture rows decide the boundary):** implement the Item 275
§6 / Item 295 §5 synthetic probe scenes 1B–1E (Private/Managed buffer bindings and aligned/misaligned
offsets) in `tools/metal_native_render_g2_probe.m` with CPU-only `--dry-run`/`--self-test` coverage, before
any owner-approved synthetic hardware run. This item does not add them: no evidence yet says whether the
SceneKit offsets are aligned, and live probe scenes must not be authored to fit an unmeasured hypothesis.

## 3. Exact missing runtime evidence and staged capture-only run (not executed here)

**Required evidence run (owner-approved; capture-only, fail-closed):** one fresh candidate built from
current `main` with Items 291–296, recorded SHA-256/UUID/CDHash and a fresh candidate-specific rollback
pack; hardened read-only pre/post gate (WindowServer PID, all fault counters, device loss, no reboot);
one process, `--frames 1`, no shadow-diff, no `NVMTL_COMPUTE_P3`, Wave32 interlock untouched.

Environment (exact G2 opt-in + log only; every feature/mirror gate unset):

```sh
NVMTL_RENDER_BACKEND=native
NVMTL_RENDER_ALLOW_PROC=metal_realapp_scenekit_probe
NVMTL_RENDER_G2=1
NVMTL_RENDER_G2_AIR_NIR=1
NVMTL_RENDER_G2_LOG=1
# unset/off: NVMTL_RENDER_G2_PRIVATE_BUF, NVMTL_RENDER_G2_MANAGED_BUF,
#             NVMTL_AIR_COMPILER_GFX_TEX_EXT, NVMTL_RENDER_SHADOW_DIFF, NVMTL_COMPUTE_P3
```

Command (live run only under explicit owner approval):

```sh
metal_realapp_scenekit_probe --live --i-understand-live-gpu --frames 1 --snapshot-out <RADV-control.png>
```

Acceptance for this capture-only step: every SceneKit 1x draw still fails closed
(`g2_native_draws=0`, `g2_submits=0`, `refuse mask=0x10` RADV fallback; 4x MSAA stays `0x400`/`0x800`),
the run only collects bounded `nvmtl-g2: bind` rows, and the required rows are complete with no
`slot=unknown` for a declared live slot and no `bind truncated max=64`:

- `stage=ps`: the live PS slots 0 and 3 with exact `metal_index`, `offset`, `size` and which row is
  `storage=private` (the 262144-byte buffer), plus `unused` rows for the sparse unused slots.
- `stage=vs`: live slots 0/1 and the extra bound VS slot (Metal index 18, `state=undeclared`) with exact
  `offset`/`size`/`storage` and state.
- `stage=ibo`: every indexed draw's `offset`, `size` and `storage` (SceneKit's Managed index buffer) with
  `state=indexed`; `state=unknown`/`storage=unknown` means the capture is incomplete.

## 4. Decision boundary and implementation boundary

1. **If all live VS/PS/IBO offsets and sizes satisfy the Item 284/287 static contract** (offset and bound
   VA 16-byte aligned, canonical, declared size matches buffer length, no truncation): no source change is
   supported. The next staged step is the Item 275 §6 synthetic probe 1A–1E (after adding scenes 1B–1E)
   with `NVMTL_RENDER_G2_PRIVATE_BUF` and `NVMTL_RENDER_G2_MANAGED_BUF` enabled one at a time, then Phase C
   `--frames 1` with the Item 291 pixel diff (fresh owner approval each).
2. **If a `stage=ibo` (or live VS/PS) row shows a nonzero non-16-byte offset (for example 2/4/6/8/12) or a
   size mismatch:** current Item 284/287 validation correctly refuses fail-closed (`va_align16`/`bounds`,
   sticky DESYNC). An offset-aware or relaxed slice admission would be a new, separately owner-approved
   design with its own CPU-only tests; **do not** weaken validation or flip gates to admit it.
3. **If any `stage=ibo` row is `state=unknown`/`storage=unknown` or output is truncated:** the capture is
   incomplete; next offline work is diagnostic completeness (capture-path coverage/bounds) with CPU-only
   tests, before any live attempt.

**Implementation boundary (do not cross without evidence/approval):** do not enable or change defaults of
`NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF`, `NVMTL_AIR_COMPILER_GFX_TEX_EXT` or any other
runtime gate; never use `NVMTL_COMPUTE_P3` as a Private switch; do not relax Item 284/287 16-byte/canonical/
bounds checks, Item 285/292/293 liveness, or Item 294/295 diagnostic/line bounds; do not touch kernel, kext,
EFI, NVRAM, AuxKC, SIP or AMFI; do not run GPU/hardware probes, deploy, or reboot in this item.

**Tests required before any future evidence-driven code change:** a C model test in
`tests/test_native_render_g2_runtime.c` plus a Python contract test and offline-CI wiring, covering
misaligned offsets, canonical/bounds overflows, Private/Managed gate interactions, and fail-closed
unknown/truncated captures; keep the SceneKit-shaped row model test green.

## 5. Offline verification (CPU only; no hardware claim)

```sh
nice -n 15 make -j2 test-native-render-g2-runtime
nice -n 15 make -j2 test-item296-next-scenekit-blocker
nice -n 15 make -j2 test-item294-binding-capture-diag test-item295-ibo-binding-capture
nice -n 15 make -j2 test-wave18c check-wave18c test-native-render-g2
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
```

## 6. Remaining / not claimed

- No SceneKit hardware success claim. No GPU run, hardware probe, live-state read/write, deployment or
  reboot was performed; `NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF` and
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain default-OFF and unverified on hardware.
- The exact SceneKit 1x VS/PS/IBO offsets, sizes and storage classes remain unmeasured in retained
  evidence; the owner-approved capture-only run above is still required. Synthetic probe scenes 1B–1E
  remain to be added offline after that evidence decides the decision boundary.
