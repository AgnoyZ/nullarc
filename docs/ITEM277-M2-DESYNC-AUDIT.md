# Item 277 — Wave 18C M2 Texture-Plane Coherency Desync Audit (Offline)

- **Scope:** offline audit + minimal `NVMTLDriver.bundle` source fix for the Wave 18C A4-M2
  `g2_coh_desync_rejects=3` condition. No GPU probes, no Metal device creation, no live/system/EFI/NVRAM/
  AuxKC/sysctl changes, no reboot.
- **Baseline:** `origin/main` `bea5f92` (PR #243, Wave 18C integration). Worktree branch
  `AgnoyZ/item277-m2-desync-audit`.
- **Frozen invariants kept:** `NVMTL_AIR_COMPILER_GFX_TEX_EXT` stays exact-`"1"` default-OFF; 4x MSAA
  stays fail-closed (`0x400`/`0x800`); `kKextBuild = 36`; Wave32 compute interlock untouched.
- **No live acceptance claim:** this is CPU/offline evidence only. A separate owner-gated hardware plan is
  in [`docs/ITEM277-M2-HARDWARE-TEST-PLAN.md`](ITEM277-M2-HARDWARE-TEST-PLAN.md).

## 1. Live evidence reviewed

Inputs (no reads outside the repo and the named Wave 18C report artifacts):

- Wave 18C live acceptance report (merged `main`, Item 273): Group A **A4-M1** and **A4-M2** lines and
  `/logs/live/A4-M2-scenekit-fc-texext-shadowdiff.log`.
- Wave 18C follow-up 1 and follow-up 2 live acceptance reports and their `A4-M1`/`A4-M2` logs.
- Merged Wave 18C source and offline suites under `src/nmplugin/` and `tests/`.

| Run (780M live, offline-transcribed) | Native G2 attempts | Desync rejects | Key evidence |
|---|---|---|---|
| A4-M1 `FC=1 GFX_TEX_EXT=1` (no shadow-diff) | 8 (`0x10` VS BDA ×4, `0x800` 4x MSAA ×4) | 0 (key absent) | 20 RADV boundaries; 9 `after_radv` latch lines (`radv_wrote=1`, `act=5`, `has_alias=0`) |
| **A4-M2 `FC=1 GFX_TEX_EXT=1 SHADOW_DIFF=1`** | **4** (`0x10` VS BDA ×1) | **3** | 3× `coh desync reject site=g2_commit plane=1 role=unknown desync=1 coh=BOTH_CLEAN in_flight_native=1 in_flight_radv=0 allow_overwrite=0`; 20 RADV boundaries; 9 `after_radv` latch lines (`radv_wrote=1`) |
| Follow-up 1/2 (unused-BDA + Managed-buffer/PS-buffer fixes, shadow-diff isolation present) | 4, later blocked at PS VMID-B buffer | 0 (key absent) | Desync reject lines absent; the remaining M2 blocker is a PS private buffer without VMID-B backing |

Exact A4-M2 telemetry on merged `main`:

```
g2_native_draws=0 g2_radv_fallbacks=4 air_nir_graphics_hits=2 g2_attempts=4
g2_pass_attempts=8 g2_cb_total=8 g2_fallback_unsupported_state=4
g2_coh_radv_boundaries=20 g2_coh_desync_rejects=3 blit_native_fallbacks=2
```

The three reject lines are interleaved with the RADV reference submission's `after_radv` latches. Frame 1
passes the coherency gate and only fails at encode (`refuse mask=0x10 reason=missing declared VS buffer
BDA`, emitted once); frames 2–4 are refused before encode, which is why the `mask=0x10` line appears once
while `g2_coh_desync_rejects=3`.

## 2. Ownership trace through the merged code

1. **VMID-B-only plane allocation.** Under `NVMTL_AIR_COMPILER_GFX_TEX_EXT=1`,
   `NVMTLDevice.m:1018` (`nvmtl_g2_maybe_attach_surface_backing`) allocates a dedicated VMID-B BO for the
   1x color and 3-layer 2DArray sampled texture planes (`_g2NativeBuf`, `radv_map == NULL`,
   `is_g2_surface = 1`, `BOTH_CLEAN`).
2. **ObjC capture and per-CB hooks (`NVMTLObjects.m`).**
   - `setFragmentTexture:atIndex:` (`:5078`) marks a sampled plane `mark_read` unless it is a storage /
     `ShaderWrite` binding (`:5084-5092`), adds the sampled `_g2NativeBuf` to the G2 capture native-buffer
     list (`:5232`), and notes it `NVMTL_G2_PLANE_F_UNSAFE` (`:5236`).
   - Color/depth/stencil/resolve capture notes and `mark_write` hooks run in
     `nvmtl_g2_runtime_capture_pass` (`:4066-4074`, `:4169-4180`).
   - The shadow-diff branch (`:10696-10720`) leaves the normal RADV recording intact and calls
     `nvmtl_vk_native_render_g2_shadow_diff_start(g2cap, ...)` (`:10706`).
3. **CB snapshot at seal (`NVMTLEventSync.m:716-734`).** The part copies `_g2Planes` / `_g2PlaneCount`,
   encoder write classification, and explicit `g2WriteBufs` / `g2ReadBufs` marks.
4. **RADV fallback boundary (`NVMTLEventSync.m:139-190`).** `nvmtl_native_radv_before/after` walks the CB
   resources and passes each texture's `_g2NativeBuf` through `nvmtl_vk_native_buf_before_radv` /
   `nvmtl_vk_native_buf_after_radv_ex` with `nvmtl_part_g2_plane_radv_wrote(part, nb)`. The classifier
   returns READ only on positive proof (`nvmtl_native_driver.h:750`); attachments and unproven planes
   are WRITE. The live `radv_wrote=1` lines show the latched planes were classed WRITE, not a read-only
   sampled plane: the ObjC `mark_read`/`mark_write` hooks are working and are not the root cause.
5. **RADV write latches sticky desync (`nvmtl_vk.c:6849-6870`).** With no RADV alias, a WRITE release
   calls `nvmtl_g2_coh_radv_after(..., gpu_wrote=1, has_alias=0, &desync)` → state `RADV`, `desync=1`
   (`act=5`, `has_alias=0`, `radv_wrote=1` — exactly the latch lines). This fail-closed latch is correct
   for future normal native reuse.
6. **Shadow-diff commit still claims ownership (`nvmtl_vk.c`).**
   `nvmtl_vk_native_render_g2_shadow_diff_start` redirects only `cap->color[0].gpu_va` onto the isolated
   shadow BO via `nvmtl_g2_runtime_capture_override_color0_va` (`nvmtl_native_render_g2_runtime.c:2472`),
   then calls `nvmtl_vk_native_render_g2_commit(cap, ...)`. That entry forwards `planes = NULL,
   n_planes = 0` (unlike the normal ObjC `commit_ex2` path with `_g2Planes`).
   - `nvmtl_g2_runtime_capture_set_color_attachment` had already added the **original** color0/depth/
     sampled planes to `cap->native_bufs` (`nvmtl_native_render_g2_runtime.c:1383-1412`), and the
     override does not remove `color[0].native_buf` or the native-buffer list entries.
   - `nvmtl_g2_commit_ex_locked` acquired every capture native buffer before encode
     (`nvmtl_vk.c:13256-13275`), then checked `nvmtl_vk_native_buf_is_coherent` and counted a desync
     reject (`nvmtl_vk.c:13280-13290`).
   - Passing `planes = NULL` also explains `role=unknown` and `allow_overwrite=0` in the live reject
     line: the CB plane usage table / overwrite-recovery classification was not available to the
     shadow-diff commit.

## 3. Root cause and state-transition match

The isolated shadow-diff native pass renders `color0` into its own shadow BO while RADV remains
authoritative for the user's planes and submits the reference render. It therefore must not acquire,
mark or release the user's original G2 planes as native-owned. On merged `main` it still did, so:

1. Frame 1: original plane acquired cleanly (`BOTH_CLEAN`), encode failed (VS BDA), release with
   `gpu_wrote=0` restored `BOTH_CLEAN` (Wave 18C 1D fix). No reject.
2. The RADV reference submission writes the plane → `after_radv` latches sticky `desync=1`, state `RADV`.
3. Frame 2 (and 3, 4): shadow-diff commit acquires the original plane. `nvmtl_coh_native_acquire`
   moves `RADV → BOTH_CLEAN` and `in_flight_native → 1`, then `nvmtl_g2_coh_native_acquire` reports
   fail-closed without an alias; `is_coherent()` is false and `pending_recover` is empty
   (`allow_overwrite=0`), so the commit rejects. This reproduces the live line field-for-field
   (`desync=1 coh=BOTH_CLEAN in_flight_native=1 in_flight_radv=0 allow_overwrite=0`), and the failure
   path releases with `gpu_wrote=0` leaving the sticky latch set.
4. Frames 2–4 produce **3** `g2_coh_desync_rejects`; frame 1 does not. A4-M1 (no shadow-diff) has 0
   rejects in the same acceptance.

Secondary diagnostic defect: because the shadow-diff start used the 8-argument
`nvmtl_vk_native_render_g2_commit()` wrapper, its log had no CB plane role and no overwrite-recovery
eligibility. The fix removes the need to classify those planes for this submission; normal commits
still pass the full `_g2Planes` snapshot.

## 4. Minimal fix

1. `nvmtl_native_render_g2_runtime.{c,h}`:
   - `struct nvmtl_g2_runtime_capture` gains `int shadow_diff_override;` (zero-initialized).
   - `nvmtl_g2_runtime_capture_override_color0_va()` sets it only after the existing alignment / span /
     shadow-bytes checks pass.
   - New accessor `int nvmtl_g2_runtime_capture_shadow_diff_active(const nvmtl_g2_runtime_capture *cap)`.
2. `nvmtl_vk.c` (`nvmtl_g2_commit_ex_locked`): derive
   `g2_shadow_diff = nvmtl_g2_runtime_capture_shadow_diff_active(cap)` and use
   `n_nb = g2_shadow_diff ? 0u : nvmtl_g2_runtime_capture_native_buf_count(cap)`. The isolated
   shadow-diff submission performs no native-buffer coherency acquire/check/release; normal
   (non-shadow-diff) commits keep the unchanged fail-closed coherency gate, including sticky-desync
   rejection and overwrite-aware recovery.
3. Tests:
   - `tests/test_wave18c_coherency.c`: new pure-C model `test_m2_shadow_diff_desync_model()` replays the
     four-frame A4-M2 sequence with the production header policy: pre-fix model = **3 rejects**, fixed
     isolated model = **0 rejects**, sticky desync remains latched and a later normal commit still
     refuses fail-closed.
   - `tests/test_native_render_g2_runtime.c`: accessor/flag contract (NULL and fresh capture = 0,
     successful override = 1, failed override does not set it).
   - `tests/test_wave18c_m2_shadow_diff_desync.py`: source/contract pins for the accessor, the commit
     isolation, the intact ObjC per-CB hooks / RADV classifier / latch, the model test, and frozen
     invariants; wired into `make test-wave18c-nm3`.
   - `tests/test_nmplugin_descriptor_mask.py`: `nvmtl_vk.c` source hash re-pinned (descriptor refresh
     patch context unchanged).

## 5. Offline verification

All commands run offline from the worktree with `nice -n 15`:

```sh
nice -n 15 make -j2 test-wave18c-nm1
nice -n 15 make -j2 test-wave18c-nm2
nice -n 15 make -j2 test-wave18c-nm3
nice -n 15 make -j2 test-wave18c-integration
nice -n 15 make -j2 check-wave18c
nice -n 15 make -j2 test-nmplugin-descriptor-mask
nice -n 15 python3 -B tools/nullarc_offline_ci.py --suite wave18c-nm1-compile-fc \
  --suite wave18c-nm2-g2-texture-baryc --suite wave18c-nm3-coherency-diag \
  --suite wave18c-integration-cross-track --jobs 2
python3 -B .github/scripts/privacy_audit.py --diff origin/main...HEAD
```

Observed results (offline, this worktree):

| Gate | Result |
|---|---|
| `build/tests/test_wave18c_coherency` | `109 passed, 0 failed` (includes the A4-M2 model: pre-fix 3 rejects, isolated 0) |
| `tests/test_wave18c_m2_shadow_diff_desync.py` | 5/5 OK |
| `make test-wave18c-nm1` | OK (loader/compile/FC suites) |
| `make test-wave18c-nm2` | OK (`test_native_render_g2` 228 passed; `test_native_render_g2_runtime` 1276 passed, 0 failed; real-dylib subtests skipped as env unset) |
| `make test-wave18c-nm3` | OK (coherency, multipass 363 passed, cross-track, diag + Item 277 contract) |
| `make test-wave18c-integration` | OK (C harness 133 passed; Python 9 tests OK) |
| `make check-wave18c` | OK (integration + G2/runtime/multipass/W17-NM2 130 passed/W16-NM3) |
| `make test-nmplugin-descriptor-mask` | cases=324, `legacy_mismatches=0`, all modes |
| `tools/nullarc_offline_ci.py` (4 Wave 18C suites, `-j2`) | 4 PASS / 0 FAIL / 0 TIMEOUT in ~55 s |
| `privacy_audit.py --files <changed+new>` | 10 files scanned, 0 violations |

No GPU execution, live probe, sudo, system mutation, or reboot was performed.

## 6. Residual notes / out of scope

- M2 is still blocked from native pixel execution by the separate PS private-buffer VMID-B blocker
  (`mask=0x10 PS buffer binding lacks valid aligned native VMID B backing`); this task does not address
  that, does not enable `NVMTL_COMPUTE_P3`, and does not claim SceneKit 1x native acceptance.
- Skipping native coherency ownership for the isolated shadow-diff submission also skips ref tracking
  for read-only VBO/FBO/sampled planes during that diagnostic shadow submit; the shadow session and the
  CB resource set retain those objects, and normal commits are unaffected. This matches the follow-up
  live evidence (M2 desync rejects absent).
- `GFX_TEX_EXT` stays exact-`"1"` default-OFF; the 3-layer 2DArray plane is only allocated under that
  opt-in.
