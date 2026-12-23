# Wave 16 W16-NM3 — Real-App Opt-In, Coherency/Auto-Demotion, 13-Bucket Telemetry & Real-App Probes (Item 266)

**Status:** Offline-complete. Userland only (`NVMTLDriver.bundle` + probes/tests/docs): no
`libnullarc_air_nir.dylib` rebuild, no kext/EFI/NVRAM/AuxKC/system changes, `kKextBuild` stays
**36**, zero GPU submissions in the verification suite. Live probes remain owner-gated
(`--live --i-understand-live-gpu`) and were **not** run here.

Builds on the Wave 16 audit (`/Users/Shared/nullarc-wave16-audit-20261223/WAVE16-NATIVE-METAL-AUDIT.md`
§3, §4, §5.1, §5.4) and the frozen cross-track interfaces I-1..I-4.

---

## 1. Deliverables

| Area | Files | Summary |
| --- | --- | --- |
| Telemetry formatter + counters | `src/nmplugin/nvmtl_native_telemetry.{c,h}` | Wave 16 counters (G2 attempts/submits/passes/CB-level hit-rate, 13-bucket refusal histogram, CB-level mixed-encoder / uncommitted-enqueue / event-overflow fallbacks, coherency, multipass, blit, AIR->NIR graphics failures, auto-demotion state, sanitized `app`). Legacy Wave 14 KV/JSON keys preserved byte-for-byte. |
| Telemetry collection & commit wiring | `src/nmplugin/NVMTLObjects.m` | `nvmtl_g2_runtime_stats_get()` + CB stats + multipass + blit + AIR-NIR + resilience + coherency collected; generic `0x10` refusal collapse removed at single-pass and multipass commit sites; exact capture masks propagated. |
| Color/sampled VMID-B backing wiring | `src/nmplugin/NVMTLDevice.m`, `NVMTLObjects.m` | `newTextureWithDescriptor:` calls `nvmtl_g2_runtime_plan_surface_backing()` for plain 1x color textures (non-multisample); `nvmtl_g2_fill_color_att` accepts `_g2NativeBuf` with pitch*height span validation; `nvmtl_g1_shadow_fill_surface` emits `LINEAR_BUFFER` for `_g2NativeBuf` sampled textures; non-zero `level`/`slice`/`depthPlane` and mipmapped/arrayed/MSAA/non-2D sampled textures fail closed. |
| Mixed native/RADV coherency + fail-closed policy | `src/nmplugin/nvmtl_native_driver.h`, `nvmtl_vk.c`, `NVMTLEventSync.m` | `_g2NativeBuf` (depth/stencil AND color/sampled) tracked in the RADV boundary state machine; dirty B<->A transfers without a RADV alias latch sticky `desync`; native G1/G2/multipass commits refuse fail-closed when any bound VMID-B plane is incoherent. |
| Multipass exact refusal mask | `src/nmplugin/nvmtl_native_render_multipass.{c,h}` | `nvmtl_mp_cb_capture_g2_pass_count` / `_g1_pass_count` / `_g2_ineligible_mask` accessors. |
| FC forwarding wrapper (I-1) | `src/nmplugin/nvmtl_native_render_g1_runtime.{c,h}`, `NVMTLObjects.{h,m}` | Additive `nvmtl_g1_runtime_compile_graphics_air_fc()` via the existing `nvmtl_air_nir_compile_graphics[_g2]_ex()` entries + `nvmtl_g2_pipeline_fc_specs()` hand-off gated by the loader's `NVMTL_AIR_COMPILER_FC=1`. |
| Real-app probes | `tools/metal_native_realapp_e2e_probe.m`, `tools/metal_realapp_mtkview_probe.m`, `tools/metal_realapp_scenekit_probe.m` | Windowed `CAMetalLayer` + sRGB drawable + plain private-RT mode; minimal MTKView harness; SceneKit 4x MSAA fail-closed harness. All support offline `--self-test` / `--validate-source` / `--dry-run` (`gpu_calls=0`). |
| Tests | `tests/test_wave16_nm3_telemetry.{c,py}`, `tests/test_wave16_nm3_coherency.c`, `tests/test_wave16_nm3_mixed_cb.{c,py}`, `tests/test_wave16_nm3_probes.py` | ASan/UBSan C suites + offline static wiring checks. |

---

## 2. Telemetry Schema (KV + JSON)

`NVMTL_TELEMETRY_SUMMARY=1|json` emits the legacy 14 Wave 14 counters first, unchanged. New Wave 16
keys are appended and emitted **only when non-zero** (`app` when non-empty) so pre-Wave-16
fixed-size (1024-byte) consumers still observe a complete legacy line/JSON object.

| Key(s) | Source | Meaning |
| --- | --- | --- |
| `app` | `getprogname()` sanitized | Exact executable basename only (`[A-Za-z0-9_.-]`, directory prefix stripped). Zero paths/PII. |
| `g2_attempts`, `g2_submits`, `g2_compile_rejects` | `nvmtl_g2_runtime_stats` | G2 pass attempts / native submits / VS-PS compile rejects. |
| `g2_pass_attempts`, `g2_passes_native` | CB-level (`nvmtl_native_telemetry`) | True pass-level denominator/numerator across single-pass and multipass CBs. |
| `g2_cb_total`, `g2_cb_native` | CB-level | Command buffers that attempted G2 / submitted >=1 native G2 pass. |
| `g2_pass_hit_rate_ppm`, `g2_cb_hit_rate_ppm` | derived | Integer parts-per-million ratios (omitted when denominator is 0). |
| `g2_fallback_*` (13 keys) | `nvmtl_g2_runtime_stats.fallback_reason_hist[0..12]` | Exact mask-bit buckets `0x1..0x1000`: `gate_off`, `depth_unaligned_or_linear`, `unsupported_mrt`, `unsupported_format`, `unsupported_state`, `shader_compile_reject`, `invariant_reject`, `null_or_malformed`, `io_or_submit`, `unsupported_texture`, `unsupported_msaa`, `unsupported_resolve`, `unsupported_clear`. |
| `g2_cb_mixed_encoder_fallbacks`, `g2_cb_uncommitted_enqueue_fallbacks`, `g2_cb_event_overflow_fallbacks` | CB-level | Distinct reasons a G2 CB did not submit natively (render+blit/compute/multi-encoder, uncommitted enqueued predecessor, >1 wait/signal event). |
| `g2_coh_radv_boundaries`, `g2_coh_desync_rejects` | `nvmtl_vk_native_coh_stats` | RADV submissions touching a G2-surface plane / native commits refused fail-closed due to coherency desync. |
| `multipass_attempts/submits/fallbacks/passes_emitted/transitions_emitted/rt_to_tex_edges` | `nvmtl_mp_stats_get` | Unified multipass coordinator counters. |
| `blit_native_ok/fallbacks/cb_submitted/bytes/copy_buf/fill_buf/buf_to_tex/tex_to_buf/tex_to_tex` | `nvmtl_vk_native_blit_stats` | Opt-in MEC CP-DMA blit backend counters. |
| `air_nir_graphics_unsupported_fallbacks`, `air_nir_graphics_compile_failures` | `nvmtl_air_nir_telemetry_get` | Graphics ABI v2 loader refusals. |
| `native_fallback_forced`, `native_transport_failures` | `nvmtl_vk_native_resilience_stats` | Auto-demotion latch (1 once RADV fallback is forced) and cumulative native transport failures. |

### Exact refusal-mask propagation (I-3)

`origin/main` exposes the exact capture-level mask through
`nvmtl_g2_runtime_capture_ineligible_mask(cap)` (the unmerged W16-NM2 `last_fail_mask()` accessor is
not required). Commit sites in `-[NVMTLCommandBuffer nvmtlTryNativeCommit]` now use it instead of
collapsing to `NVMTL_G2_FB_UNSUPPORTED_STATE` (`0x10`):

- single-pass G2 refusal branch: `why = capture_mask ? capture_mask : UNSUPPORTED_STATE`; a NULL
  capture still reports `NULL_OR_MALFORMED`;
- event-overflow branch: counts `g2_cb_event_overflow_fallbacks` and refuses with the exact capture
  mask (falling back to `UNSUPPORTED_STATE` only if the capture has none);
- multipass refusal: `nvmtl_mp_cb_capture_g2_ineligible_mask()` ORs every captured G2 pass's exact
  mask; a returned `0` falls back to `UNSUPPORTED_STATE`;
- CB-level reasons are classified by the pure-C helper `nvmtl_native_g2_cb_fallback_reasons()`.

---

## 3. Color/Sampled VMID-B Backing & Coherency

### 3.1 Planner wiring (I-2)

`nvmtl_g2_runtime_plan_surface_backing()` on `origin/main` only returns eligible for depth/stencil
plans, so the color path is **inert until W16-NM2 merges** (it returns `eligible=0`). The wiring:

- `NVMTLDevice.m` `nvmtl_g2_maybe_attach_surface_backing()` calls the planner for every
  non-multisample color texture and validates `is_depth == 0` plans (`pitch_bytes != 0`,
  `pitch*height <= primary_bytes`) before allocating the `_g2NativeBuf` BO. A transport allocation
  failure leaves `_g2NativeBuf` unset; the texture remains fully usable on RADV and native G2 capture
  fails closed.
- `NVMTLObjects.m` `nvmtl_g2_fill_color_att()` accepts `_g2NativeBuf` color textures once
  `pitch*height <= _g2NativeSize` and the VMID-B VA is non-zero; `vmid_a_va` stays 0 (no poison).
- `nvmtl_g1_shadow_fill_surface()` emits the same `NVMTL_G1_TILING_LINEAR_BUFFER` descriptor used by
  buffer-backed textures for a coherent `_g2NativeBuf` sampled texture.
- Sampled `_g2NativeBuf` textures are added to the G1/G2 capture native-buffer lists so the commit
  reference/coherency machinery covers them.

### 3.2 Capture fail-closed guards

- **Attachment subresources**: `nvmtl_g2_attachment_subresource_supported(level, slice, depth_plane)`
  requires all three to be 0 for every color and depth/stencil attachment; any non-zero value latches
  `UNSUPPORTED_STATE` and clears the attachment VA. Render-to-mip / render-to-slice never silently
  targets mip 0 / slice 0.
- **Sampled textures**: `nvmtl_g2_sampled_texture_supported(type, mips, array, samples)` accepts only
  1-mip, non-array, 1x `MTLTextureType2D`; mipmapped / arrayed / MSAA / 1D / cube / 3D textures latch
  `UNSUPPORTED_TEXTURE` (G2) or `UNSUPPORTED_LAYOUT` (G1) until the T# encoder supports them.
- **Mixed-encoder CBs / 4x MSAA** remain fail-closed and are measured (CB counters + 13 buckets);
  mixed-IP native splitting and 4x MSAA resolve stay deferred to Wave 17.

### 3.3 Mixed native/RADV coherency policy

G2 surface planes (`_g2NativeBuf` for depth/stencil and for planned color/sampled textures, plus
`_g2StencilNativeBuf`) are dedicated VMID-B BOs with `radv_map == NULL`. `NVMTLEventSync.m`
`nvmtl_native_radv_before/after/abort` now walk `root->_g2NativeBuf` and
`root->_g2StencilNativeBuf` (following texture views to their root) through the same coherency state
machine as buffers. The pure-C policy in `nvmtl_native_driver.h`
(`nvmtl_g2_coh_native_acquire`, `nvmtl_g2_coh_radv_before`, `nvmtl_g2_coh_radv_after`,
`nvmtl_g2_coh_radv_abort`, `nvmtl_g2_coh_native_usable`) is shared by `nvmtl_vk.c` and the offline
tests:

| Boundary | With a CPU-mappable RADV alias (`radv_map != NULL`) | G2 surface (`radv_map == NULL`) |
| --- | --- | --- |
| native -> RADV (`before_radv`) | wait native refs; copy B -> A when native-dirty | wait native refs; if native-dirty, the B -> A transfer is impossible -> latch sticky `desync` (fail closed), count `g2_coh_radv_boundaries` |
| RADV -> native (`acquire`, e.g. `LoadActionLoad`) | wait RADV refs; copy A -> B when RADV-dirty | if RADV-dirty -> latch `desync`; native commit refuses |
| RADV retirement (`after_radv`) | copy A -> B writeback when the GPU may have written | writeback impossible -> stays `desync` |
| RADV abort | drop the RADV ref without writeback | same |
| native commit | bind B after acquire | `nvmtl_vk_native_buf_is_coherent()` returns 0 when `desync` or a RADV ref is live; G1/G2/multipass commits refuse fail-closed with `UNSUPPORTED_STATE` (G2) / `UNSUPPORTED_LAYOUT` (G1) and increment `g2_coh_desync_rejects` |

No new GPU copy is issued at RADV boundaries: the RADV image is a tiled `nvk_image` with tracked
layout state and a boundary copy at submit time would invalidate recorded layout barriers. Linear
color/sampled B<->A transfer through the existing RADV image<->buffer path is a Wave 17 follow-up;
until then any mixed native/RADV use of a G2-surface plane is detected and latched fail-closed for
native reuse, and is observable through the coherency counters.

### 3.4 Function constants (I-1)

`nvmtl_g1_runtime_compile_graphics_air_fc()` forwards optional FC specs through the existing
`nvmtl_air_nir_compile_graphics[_g2]_ex()` entry points; the loader's `NVMTL_AIR_COMPILER_FC=1` /
`NVMTL_AIR_COMPILER_PHASE15=1` gate is unchanged and any refusal fails closed.
`nvmtl_g2_pipeline_fc_specs()` returns a pipeline stage's retained FC specialization table/string
only when that opt-in is active (otherwise 0 fail-closed). Populating W16-NM2's additive
`nvmtl_g2_runtime_pipeline` FC fields remains the frozen I-1 hand-off for integration once NM2 lands;
the FC/TEX/P2 opt-in defaults are deliberately **not** added to `NVMTLLibraryLoad.m` yet (they stay
operator-set until NM1/NM2 FC/TEX/P2 checks are green).

---

## 4. Opt-In / Auto-Demotion Audit

- Critical-process guard (`WindowServer`, `loginwindow`, `CoreDisplay`, `Dock`, `WindowManager`,
  `SystemUIServer`), the `NVMTL_NO_NATIVE_OPTIN=1` kill switch, the exact-name allowlist rules, and
  the `NVMTL_NATIVE_OPTIN_ALLOW_CRITICAL=1` debug override remain unchanged and are covered by static
  checks in `tests/test_wave16_nm3_mixed_cb.py`.
- When `nvmtl_vk_native_fallback_forced()` is latched (>=2 native transport failures in 30 s, or a
  kernel fail-closed state), G2 captures are refused with `GATE_OFF` and CB telemetry counts the CB
  attempt as non-native; `native_fallback_forced` and `native_transport_failures` are emitted.
- G2 transport/hardware errors reach `nvmtl_native_done_cb` -> `nvmtlFinishNativeStatus`, which calls
  `nvmtl_vk_note_native_transport_failure()`; failures before submit return `-1` and leave the RADV
  recording untouched.
- Wave32 compute interlock and existing opt-in defaults in `NVMTLLibraryLoad.m` are unchanged.

---

## 5. Real-App Probes (Offline-Verified Only)

| Probe | Offline modes (gpu_calls=0) | Live mode (owner-gated) |
| --- | --- | --- |
| `tools/metal_native_realapp_e2e_probe.m` (`--windowed`, `--plain-rt`) | `--self-test` (sRGB transfer, plain-private RT descriptor policy, 4x MSAA 0x400/0x800 classification, resize sequence), `--validate-source` (+ `plain_rt_fs`), `--dry-run --windowed --plain-rt` plan lines | Plain `MTLStorageModePrivate` BGRA8Unorm RT + private D32F depth scene with blit readback verification; windowed `CAMetalLayer` resolved via `NSClassFromString` (no QuartzCore link dependency), sRGB `BGRA8Unorm_sRGB` drawable, resize sequence 128x128/256x128/64x64, `presentDrawable:` |
| `tools/metal_realapp_mtkview_probe.m` | `--self-test`, `--validate-source`, `--dry-run` (MTKView contract, 3 pipelines, 6 draws/frame, 4x MSAA refused) | Minimal MTKView app: sRGB drawable + private D32F depth, opaque/premul/depth pipelines |
| `tools/metal_realapp_scenekit_probe.m` | `--self-test`, `--validate-source`, `--dry-run` AA plan (`SCNAntialiasingModeNone` 1x native-eligible; 2x/4x/16x fail closed 0x400; resolve 0x800) | Offscreen `SCNRenderer` snapshots at 1x and 4x (4x documented fail-closed to RADV, deferred Wave 17) |

`--live` without `--i-understand-live-gpu` exits 3 with `gpu_calls=0` for all three probes.

---

## 6. Offline Verification

```sh
nice -n 15 make check-nmplugin-compile
nice -n 15 python3 -B tests/test_wave16_nm3_telemetry.py
nice -n 15 python3 -B tests/test_wave16_nm3_mixed_cb.py
nice -n 15 python3 -B tests/test_wave16_nm3_coherency.py
nice -n 15 python3 -B tests/test_wave16_nm3_probes.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py
```

CI wiring (`Makefile` target, `tools/nullarc_offline_ci.py`) is intentionally left to the post-merge
integration step, as with the other Wave 16 tracks.

---

## 7. Known Limits / Deferred to Wave 17

- Native 4x MSAA resolve (`0x400` / `0x800` refusal buckets) and mixed-IP same-CB splitting remain
  deferred; both are measured by the new telemetry.
- Linear color/sampled B<->A transfer for G2-surface planes at RADV boundaries (currently fail-closed
  desync latch).
- G2 runtime FC-spec forwarding into the compile path once W16-NM2's pipeline fields land (I-1).
- `NVMTL_AIR_COMPILER_FC=1` / `NVMTL_AIR_COMPILER_TEX=1` / `NVMTL_COMPUTE_P2=1` opt-in defaults stay
  operator-set until W16-NM1/NM2 checks are green.
