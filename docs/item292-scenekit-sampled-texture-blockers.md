# Item 292 — SceneKit `commonprofile` sampled-texture blocker audit & deferred unused-slot pruning (offline)

- **Status:** offline audit + bounded source/runtime-model fix only. No Metal/GPU call, no live probe,
  no host state change, no driver build/sign/install, no reboot, no gate default change.
- **Base audited:** `origin/main` = `48a2457e8cb2f6d63d838e94207afd9a2748e129` (PR #252 merge, Item 291
  pixel-diff/offline-CI changes present). Source base is `22288d0` items plus PR #252.
- **Frozen invariants kept:** `NVMTL_AIR_COMPILER_GFX_TEX_EXT`, `NVMTL_RENDER_G2_PRIVATE_BUF` and
  `NVMTL_RENDER_G2_MANAGED_BUF` remain exact-`"1"` default-OFF; `NVMTL_AIR_COMPILER_FC` stays
  default-ON with exact `FC=0` kill-switch; 4x MSAA stays fail-closed (`0x400`/`0x800`); the 37
  capture diagnostic bits and 13 G2 fallback buckets are unchanged; `kKextBuild` stays `36`; the
  Wave32 compute interlock is untouched. No `libnullarc_air_nir.dylib` rebuild.
- **Evidence scope:** repository docs/tests/fixtures and retained stage evidence from Wave 18C
  (`/Users/Shared/nullarc-wave18c-live-20261225/`, `/Users/Shared/nullarc-wave18c-followup*-20261225/`),
  Item 275/277/285/287 docs, and the Item 289 live-acceptance plan (`REPORT.md`). No Item 286 artifact
  was present in the repository, retained `/Users/Shared/nullarc-*` stages, or Orca scratch at audit
  time; Item 286 is therefore treated as unavailable rather than inferred.

## 1. Evidence chain

1. Wave 18C live `A4c` (default gates) and `A4d` (`FC=1` only) recorded the exact SceneKit 1x blocker:
   `8× nvmtl-g2: capture latch mask=0x200 sub=0x4000000 [non2d_or_mip_tex]`
   `tex={slot=0 type=3 mips=1 array=3 samples=1 format=125}`. The captured AIR
   (`commonprofile_frag.ll`) declares three texture arguments
   (`texture2d_array<float, sample>`, `texture2d_array<half, sample>`, `texture3d<ushort, sample>`), all
   marked `!"air.arg_unused"`, and the runtime/SDK reflection reports no live sampler.
2. Wave 18C `A4-M1` with `FC=1 GFX_TEX_EXT=1` admitted the 2DArray capture and compiled
   `commonprofile_frag` (`shadow-compile pipe=0 vs=ok ps=ok`, no compile rejects, 0 desync in M1).
   Retained follow-up 2 then hit the known PS buffer-backing gates (`missing declared VS buffer BDA`
   fixed by Item 285; `PS buffer binding lacks valid aligned native VMID B backing` addressed offline
   by Items 275/284/287). SPI_BARYC_CNTL no longer blocks (`ps=ok`; the shared whitelist accepts
   `0x00020000` and `0x00000000` only with `SPI_PS_INPUT_ENA` `POS_*_FLOAT_ENA`).
3. Item 289 authorizes no live step and records that Phase C (SceneKit 1x) still needs a fresh owner
   approval, candidate identity, rollback pack and a pixel comparison (Item 291 supplies the offline
   PNG export + CPU-only diff).

## 2. Audit result — the actual next blocker

The **capture-time sampled-texture shape guard** rejected a bound fragment texture slot even when the
compiled PS never declares that texture:

- `nvmtl_air_nir_parse_graphics_bindings()` and the Wave 18C live-argument scan correctly skip
  `!"air.arg_unused"` texture/sampler arguments, so `commonprofile_frag` compiles with
  `has_textures=0`, `n_textures=0`, `n_samplers=0` (no Set-0 table, no T#/S# encoding).
- `NVMTLObjects.m -[NVMTLEncoder setFragmentTexture:atIndex:]` nevertheless evaluated
  `nvmtl_g2_sampled_texture_supported_ex()` for every bound slot and latched
  `NVMTL_G2_FB_UNSUPPORTED_TEXTURE` / `non2d_or_mip_tex` immediately. SceneKit binds a 3-layer
  `RGBA32Float` 2DArray texture to the unused slot, so the default gate (`GFX_TEX_EXT` unset) stopped
  the pass before compile; with `GFX_TEX_EXT=1` the shape was admitted and the later buffer gates were
  reachable.
- For a PS with **live** textures, `g2_rt_build_set0_table()` also required the bound texture mask to
  equal the declared texture mask (`n_tex_bound != psc->n_textures` and
  `frag_tex_mask & ~tex_decl_mask`), so a bound-but-undeclared unused texture/sampler would fail Set-0
  construction instead of being pruned per Metal semantics.

This mirrors the Item 285 unused-buffer rule: a declared slot the shader never reads must not require
native backing or block capture; a live declared slot must stay strictly fail-closed.

## 3. Offline fix

- **AIR/NIR texture liveness (`nvmtl_air_nir_loader.c/.h`):**
  `nvmtl_air_nir_parse_graphics_texture_usage()` parses the entry argument list without compiled
  counts and returns Metal `[[texture(N)]]` / `[[sampler(N)]]` bitmasks. It rejects missing argument
  metadata strictly (fail-closed "unknown => every bound slot is live") and reuses the existing
  `!"air.arg_unused"` skip and duplicate/range checks. No gate behavior changes.
- **Deferred capture verdict (`nvmtl_native_render_g2_runtime.c/.h`):**
  `nvmtl_g2_runtime_capture_note_texture_shape_deferred()` records the exact rejected shape per slot
  without changing `ineligible_mask` at capture time; rebinding/clearing the slot drops the pending
  rejection. At encode, before shader compilation, the runtime resolves the pending mask against each
  draw's PS live texture mask (unknown AIR metadata stays all-live):
  - **unused slot** — not declared by the PS: inert, pruned; no refusal;
  - **live declared slot** — fail closed with the historical
    `NVMTL_G2_FB_UNSUPPORTED_TEXTURE` + `non2d_or_mip_tex` diag bit and the exact
    `tex={slot=.. type=.. mips=.. array=.. samples=.. format=..}` detail, before compile/submit.
- **Set-0 pruning (`g2_rt_build_set0_table` caller):** bound-but-undeclared texture/sampler slots are
  pruned from the masks passed to the table builder for a compiled PS, while a declared-but-unbound
  texture still fails closed. Live 2DArray admission still requires the exact
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT=1` token; the T# encoder's mip/sample/array/pitch/view-offset
  checks are unchanged.
- **ObjC capture (`NVMTLObjects.m`):** records exact shape detail and calls the deferred API after
  admitting the texture; the structural texture-view rejection (nonzero base slice/level or changed
  format/type) remains an eager fail-closed latch.

## 4. Source paths

- `src/nmplugin/nvmtl_air_nir_loader.{h,c}` — texture usage parser.
- `src/nmplugin/nvmtl_native_render_g2_runtime.{h,c}` — deferred shape API, pre-compile live-slot
  resolution, Set-0 mask pruning.
- `src/nmplugin/NVMTLObjects.m` — SceneKit capture call site.
- `tests/test_native_render_g2_runtime.c` — `test_item292_deferred_texture_shape_guard()`.
- `tests/test_item292_scenekit_texture_blockers.py` — source/invariant contract.

## 5. Offline verification (CPU only; no hardware claim)

```sh
nice -n 15 make -j2 test-native-render-g2-runtime
nice -n 15 make -j2 test-item292-scenekit-texture-blockers
nice -n 15 make -j2 test-wave18c check-wave18c test-native-render-g2
nice -n 15 make -j2 check-nmplugin-compile
nice -n 15 python3 -B tests/test_item292_scenekit_texture_blockers.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
```

Coverage: SceneKit-like `commonprofile_frag` AIR with three unused texture args (empty live mask); live
`texture2d_array` + sampler slot masks; missing metadata fail-closed; bound unused 2DArray
(`type=3 array=3 format=125`) inert for a live-texture-free PS; live 2DArray shape rejection keeps
`UNSUPPORTED_TEXTURE`/`non2d_or_mip_tex` + exact shape before compile/submit; bound unused cube slot 0
pruned for live 2DArray slot 1 with an exact `IMG_FMT=63 TYPE=13 DEPTH=2` Set-0 T#; rebind clears the
deferred rejection.

## 6. Remaining / not claimed

- No SceneKit hardware success claim: native 1x execution still needs an owner-approved candidate build
  and the Item 289/291 Phase C runbook (fresh identity/rollback pack, pixel diff).
- Items 275/284/287 Private and Managed G2 mirrors, 4x MSAA, and the live full regression remain
  offline-only; G2 Private/Managed and `GFX_TEX_EXT` stay default-OFF.
