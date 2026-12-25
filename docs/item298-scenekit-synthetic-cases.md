# Item 298 — CPU-only synthetic SceneKit 1x cases 1B–1E (offline)

- **Status:** offline CPU-only model tests, source contract and documentation. No runtime source change,
  no Metal/GPU call, no live probe, no live-state read/write, no driver build/sign/install, no deployment,
  no reconnect/reboot, no gate default change, and no hardware claim.
- **Base:** `origin/main` = `7168871949649eba4dc70c42b12b9c76d371356d` (PR #258 merge of
  `AgnoyZ/item297-g2-probe-timeout` after Item 296; PR #258 head `19cf6366dd9585f2300bebf7a741c24d79eb1b88`).
  This item adds only CPU-only tests, this record, and `Makefile` / offline-CI wiring.
- **Frozen invariants kept:** `NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF` and
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain exact-`"1"` default-OFF; `NVMTL_AIR_COMPILER_FC` stays default-ON
  with exact `FC=0` kill-switch; 4x MSAA stays fail-closed (`0x400`/`0x800`); the 37 capture diagnostic bits
  and 13 G2 fallback buckets are unchanged; `kKextBuild=36`; the Wave32 compute interlock is untouched.

## 1. Why these cases are synthetic

Item 296 recorded that the exact SceneKit 1x VS/PS/IBO offsets, sizes, storage classes and pixels are still
unmeasured in retained evidence and that `tools/metal_native_render_g2_probe.m` has no Private/Managed buffer
scenes. This item therefore adds **CPU-only synthetic model cases** for the Item 275 §6 / Item 296 staged
probe dimensions 1B–1E, **only where the current source contracts support meaningful assertions**.

**Every numeric size, offset, storage class and expected value in the new tests is synthetic and is marked
as such in the C model and this record; it is not a live-scene measurement.** The model reuses the
Item 287/296 `commonprofile` fixture sizes (`262144`, `39200`, `13824`, `37632`, `8712`, `256`) and the
Item 275 §6 planned offsets (`0/16/256/4096`, last valid 16-aligned, misaligned `4/8/12`). The existing
16-byte alignment/canonical/bounds validation contract (`va_align16`) is exercised unchanged. The tests prove
the runtime's existing validation, diagnostic-row, gate and fail-closed contracts for those synthetic inputs;
they do not measure any real SceneKit binding.

## 2. Implemented CPU-only cases (in `tests/test_native_render_g2_runtime.c`)

`test_item298_scenekit_synthetic_cases_1b_1e()` builds a SceneKit `commonprofile`-shaped synthetic pass from
`kItem296ScnVsAir` / `kItem296ScnPsAir`: VS live slots 0/1 + dense unused slot 2 (`0x4`), PS live slots 0/3 +
dense unused slots 1/2/4/5 (`0x36`), one UInt32 indexed draw with a 8712-byte IBO, and mock compiled shader
metadata matching the AIR shape. All values are synthetic.

- **1A synthetic control:** Shared VS/PS/IBO bindings only (no Private/Managed mirror) encode one draw; the
  bounded diagnostic emits 10 complete VS/PS/IBO rows with exact offsets/sizes/storage, no `slot=unknown`,
  no `storage=unknown` and no truncation.
- **1B synthetic Private offset 0:** PS slot 3 is a 262144-byte Private binding at offset 0.
  - Default-OFF Private gate model (no native backing) fails closed with zero submissions and mask `0x10`.
  - A non-G2 backing shape (compute-P3-only backing with no G2 private mirror) refuses with
    `private slot=3; G2 private mirror absent`.
  - Gate-selected Private mirror accepts the binding, encodes one draw, leaves the mirror CLEAN with no
    copy/fence/ref, and emits the exact
    `stage=ps slot=3 metal_index=3 offset=0 size=262144 storage=private state=live` row plus indexed IBO row.
- **1C synthetic Private offsets:** aligned offsets `0/16/256/4096` and the last valid 16-aligned offset
  (`262144 - 16`) encode one draw, keep the mirror CLEAN and report exact per-offset
  `stage=ps slot=3 ... offset=<N> size=262144 storage=private state=live` rows. Misaligned offsets
  `4/8/12` and the trailing 4-byte offset refuse `PS private buffer mirror refused: va_align16
  (slot=3 offset=<N> size=262144)`, latch sticky DESYNC, report `NVMTL_G2_PMIRROR_ERR_VA_ALIGN16`, make zero
  submissions and leave no copy/fence/ref side effect.
- **1D synthetic Managed-only VBO/IBO (no Private buffer):** Managed VS slots 0/1 and a Managed indexed IBO
  at aligned offsets `0/16/256/4096` encode one draw while PS slots remain Shared; mirrors stay CLEAN.
  Default-OFF Managed gate refuses fail-closed (`VS buffer binding lacks valid aligned native VMID B
  backing`); a Managed IBO with no gate backing or with the gate active but its mirror absent fails closed
  with exact errors; misaligned Managed IBO offsets `4/8/12` and a misaligned Managed VS slot 1 offset 4
  refuse `va_align16`, latch DESYNC only on the offending mirror, and make zero submissions. Exact
  `stage=ibo offset=<N> size=8712 storage=managed state=indexed` rows are asserted.
- **1E synthetic combined Managed VBO/IBO + Private PS buffer:** with both gates/mirrors selected, one
  indexed draw encodes with Managed VS slots 0/1, an undeclared extra VS slot 18 (`offset=256 size=37632
  state=undeclared`), Shared PS slot 0, Private PS slot 3 (`storage=private state=live`) and a Managed IBO;
  all 11 rows are complete under the 64-line bound and every mirror stays CLEAN. Gate independence is
  asserted: Managed gate alone never admits the Private PS binding; Private gate alone never admits the
  Managed VBO/IBO. A bound unused 3-layer 2DArray texture is inert (`textured=0`, no Set-0 write).
- **4x MSAA fail-closed (1E combined):** with every combined mirror ready, 4x MSAA without resolve still
  refuses `NVMTL_G2_FB_UNSUPPORTED_MSAA` (`0x400`) and 4x MSAA resolve still refuses
  `NVMTL_G2_FB_UNSUPPORTED_RESOLVE` (`0x800`); both make zero submissions, emit no resolve, and leave all
  mirrors CLEAN.
- **SceneKit 2DArray/layer dimension:** a live 3-layer `texture2d_array` is fail-closed with default-OFF
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` (`NVMTL_G2_FB_UNSUPPORTED_TEXTURE`, `non2d_or_mip_tex`,
  `tex={slot=0 type=3 mips=1 array=3 samples=1 format=125}`), while with the exact `GFX_TEX_EXT=1` token the
  Set-0 table encodes the live 2DArray T# with `TYPE=13`, `IMG_FMT=63` and `depth=2` for its 3 layers.

## 3. Pixel behavior: exact evidence-backed gap

There is **no CPU-only source contract for pixels or readback in cases 1B–1E**: the probe has no
Private/Managed buffer scenes, and the runtime model tests above exercise validate/encode/emit paths without
executing a GPU or producing real pixel bytes. Therefore this item **adds no synthetic pixel claim** for
1B–1E. The only CPU pixel contracts remain the existing probe CPU reference self-tests for existing scenes
and the Item 291 deterministic `tools/pixel_diff.py` comparator; live 1B–1E pixel content still requires an
owner-approved synthetic GPU run with readback and pixel comparison (Item 275 §6 Phase 1 / Phase 2), after
the Item 296 capture-only SceneKit evidence decides the binding boundary.

## 4. Remaining / not claimed (exact evidence-backed gaps and next steps)

Source records referenced: `docs/item275-private-buffer-g2-safety-audit.md` (§6 probe plan),
`docs/item296-next-scenekit-blocker-audit.md` (staged capture-only plan and synthetic probe gap),
`docs/item287-managed-g2-mirror.md`, `docs/item294-binding-capture-diagnostics.md` and
`docs/item295-index-buffer-binding-capture.md`.

- **Live SceneKit 1x measurements remain missing.** The actual VS/PS/IBO offsets, sizes, storage classes and
  pixels are still unmeasured; the staged Item 296 capture-only, owner-approved run on a candidate from
  current `main` (with `NVMTL_RENDER_G2_LOG=1` and all mirror/extension gates default-OFF) is still the
  prerequisite before any admission or source change.
- **Live probe scenes 1B–1E are not added to `tools/metal_native_render_g2_probe.m`.** Adding them would
  require live Private/Managed `MTLBuffer` allocation/upload paths and GPU readback/pixel verification that
  cannot be meaningfully asserted on CPU; the Item 296 contract also still records that the probe binds only
  Shared buffers at offset 0. Next step after the capture evidence: implement the actual probe scenes with
  owner approval and run them one variable at a time under the Wave32 interlock, then wire the existing Item
  291 pixel diff. This item deliberately does not weaken the probe contract or author live scenes to fit an
  unmeasured hypothesis.
- **No SceneKit hardware success claim.** No GPU/hardware/transport execution, live-state read/write,
  deployment or reboot was performed. `NVMTL_RENDER_G2_PRIVATE_BUF`, `NVMTL_RENDER_G2_MANAGED_BUF` and
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` remain default-OFF and unverified on hardware; 4x MSAA remains
  fail-closed (`0x400`/`0x800`); `kKextBuild` remains `36`.

## 5. Offline verification (CPU only; no hardware claim)

```sh
nice -n 15 make -j2 test-native-render-g2-runtime
nice -n 15 make -j2 test-item298-scenekit-synthetic-cases
nice -n 15 make -j2 test-item296-next-scenekit-blocker test-item297-g2-probe-timeout
nice -n 15 make -j2 test-wave18c check-wave18c test-native-render-g2
nice -n 15 python3 -B tests/test_item296_next_scenekit_blocker_audit.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
```

Coverage: synthetic 1A Shared control, 1B Private offset 0 and gate/P3-only refusal, 1C aligned and
misaligned Private offsets, 1D Managed-only VBO/IBO aligned/misaligned offsets and gate/mirror-absent
refusals, 1E combined gates, undeclared VS slot 18, indexed IBO rows, 4x MSAA `0x400`/`0x800` fail-closed,
unused/live 2DArray layer behavior; frozen exact-`"1"` default-OFF gates, 37 diagnostic bits, 13 fallback
buckets, `kKextBuild=36`, Wave32 interlock, probe/4x-MSAA contracts, Makefile/offline-CI wiring.

Observed on this offline validation: `test_native_render_g2_runtime` 1519 passed / 0 failed; full
`tools/nullarc_offline_ci.py --jobs 2` 91 PASS / 0 FAIL / 0 TIMEOUT / 0 SKIPPED; `privacy_audit.py` 0
violations (diff and explicit changed/new files). These are CPU-only results, not a hardware acceptance claim.
