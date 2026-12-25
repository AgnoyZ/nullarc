# Item 293 — unused sampled-texture native-buffer liveness across G2 commit & surface usage (offline)

- **Status:** offline audit + bounded source/model fix only. No Metal/GPU call, no live probe, no host state
  change, no driver build/sign/install, no reboot, no gate default change.
- **Base:** `origin/main` = `4df4a3b0d7312234acfa7cb6fa9f01e9e202cea5` (PR #253 / Item 292 merge; Item 291
  pixel-diff/offline-CI preserved). Worktree branch `AgnoyZ/item292-scenekit-texture-blockers` at base.
- **Frozen invariants kept:** `NVMTL_AIR_COMPILER_GFX_TEX_EXT`, `NVMTL_RENDER_G2_PRIVATE_BUF` and
  `NVMTL_RENDER_G2_MANAGED_BUF` remain exact-`"1"` default-OFF; `NVMTL_AIR_COMPILER_FC` stays default-ON
  with exact `FC=0` kill-switch; 4x MSAA stays fail-closed (`0x400`/`0x800`); the 37 capture diagnostic bits
  and 13 G2 fallback buckets are unchanged; `kKextBuild=36`; Wave32 compute interlock untouched; no dylib
  rebuild.

## 1. Evidence chain

- Retained Wave 18C live diagnostics (`A4-M1`/`A4-M2`) and follow-up 2 `A4-M1` logs show SceneKit binds a
  3-layer `MTLTextureType2DArray` `RGBA32Float` (`type=3 array=3 format=125`) texture at fragment slot 0.
  The captured `commonprofile_frag.ll` marks all three texture arguments `!"air.arg_unused"`; the compiled
  PS has `n_textures=0`, `n_samplers=0`, `has_textures=0` (confirmed offline with the installed
  `libnullarc_air_nir.dylib`: `rc=0`, `n_tex=0`, `n_samp=0`; `baryc=0x00000000`, `ena=0x00000F02`).
- Item 292 made the capture-time shape check defer to encode-time PS liveness, so the bound unused 2DArray
  no longer latches `non2d_or_mip_tex` and is pruned from Set-0 construction.
- Item 277's ownership audit records that under `GFX_TEX_EXT=1` the 1x color and 3-layer 2DArray sampled
  planes receive `_g2NativeBuf` VMID-B surface planes and that `setFragmentTexture:` adds the sampled
  `_g2NativeBuf` to the G2 capture native-buffer list. `A4-M1` retains `g2_coh_radv_boundaries=20` and
  nine `after_radv` sticky-desync latch lines; `A4-M2` has three `g2_coh_desync_rejects=3`.
- Current source still treated every `G2_RT_NB_ORIGIN_OTHER` native buffer as always live at commit
  (`g2_rt_commit_native_buf_needed`) and included every bound fragment texture in
  `nvmtl_g2_runtime_capture_surface_usage()`. The unused 2DArray texture therefore still participated in
  native-buffer coherency acquisition (refresh/fence/native-read ref and possible sticky-DESYNC rejection)
  and sampled-surface / feedback-loop accounting even though no shader samples it — the next ownership
  blocker in the Item 292 sequence.

## 2. Offline fix

- **Pipeline texture liveness (`nvmtl_native_render_g2_runtime.c`):** capture-time
  `g2_rt_pipeline_parse_texture_usage()` reuses Item 292's
  `nvmtl_air_nir_parse_graphics_texture_usage()` on the PS AIR and stores `ps_tex_usage_valid` +
  `ps_live_tex_mask` (Metal `[[texture(N)]]` bits 0..7). Missing/malformed metadata stays invalid so every
  bound texture remains live (fail-closed). `g2_rt_draw_live_texture_mask()` returns that mask per draw
  (unknown pipeline -> all live).
- **Commit acquisition (`g2_rt_commit_native_buf_needed` +
  `g2_rt_native_buf_needed_by_live_texture_slots`):** an `ORIGIN_OTHER` native buffer that is only
  referenced by a bound fragment texture slot is required only when some draw binds it to a live PS
  texture slot. Attachments, resolve targets and indexed IBOs are checked first and remain always live;
  native buffers also bound to VS/PS buffer slots follow the existing Item 285 live-slot view; unknown
  origin or no-draw captures fail closed (retain acquisition).
- **Surface usage (`nvmtl_g2_runtime_capture_surface_usage`):** per-draw sampled surface enumeration masks
  `draw_frag_tex_mask` with the PS live texture mask, so unused bound textures are excluded from
  sampled-surface / feedback-loop hazard accounting. Unknown metadata keeps the previous all-live view.
- No gate or default changed. The unused texture's shape verdict and Set-0 pruning from Item 292 are
  unchanged; a live declared texture still requires the exact `NVMTL_AIR_COMPILER_GFX_TEX_EXT=1` token and
  still enters Set-0/T# payloads and commit acquisition.

## 3. Source paths

- `src/nmplugin/nvmtl_native_render_g2_runtime.c` — texture-usage capture, commit liveness filter,
  sampled-surface filter.
- `tests/test_native_render_g2_runtime.c` — `test_item293_unused_texture_commit_liveness()`.
- `tests/test_item293_unused_texture_commit_liveness.py` — source/invariant contract.
- `docs/item293-unused-sampled-texture-native-buf.md` — this record.

## 4. Offline verification (CPU only; no hardware claim)

```sh
nice -n 15 make -j2 test-native-render-g2-runtime
nice -n 15 make -j2 test-item293-unused-texture-liveness
nice -n 15 make -j2 test-wave18c check-wave18c test-native-render-g2
nice -n 15 python3 -B tests/test_item293_unused_texture_commit_liveness.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2
```

Model coverage: SceneKit-style unused bound 2DArray native buffer excluded from commit acquisition and
sampled usage while attachments remain; live declared texture stays acquired/sampled; unknown AIR texture
metadata fails closed (all live); no-draw capture fails closed; full G2 encode with the unused texture and
its native buffer still succeeds natively (mock submit).

## 5. Remaining / not claimed

- No SceneKit hardware success claim. The default-off `NVMTL_RENDER_G2_PRIVATE_BUF` and
  `NVMTL_RENDER_G2_MANAGED_BUF` mirrors, 4x MSAA and the live full regression remain offline-only; the
  next step remains an owner-approved candidate build plus the Item 289/291 Phase C runbook and pixel diff.
- Item 275 §6's capture-only `stage/slot/metal_index/offset/size/storage` binding log was still absent from
  retained evidence at Item 293 time. Item 294 now supplies the offline capture-only bounded diagnostic contract
  (`docs/item294-binding-capture-diagnostics.md`); retained live evidence still lacks those captured values and
  remains an explicit gap for any live SceneKit attempt.
