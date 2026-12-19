# Native Render P6-2 — Unified Multi-Pass & RenderTarget-to-Texture Pipeline (Item 179)

**Status:** Offline-complete. The unified multi-pass offscreen rendering coordinator (`nvmtl_native_render_multipass.{h,c}`) chains G2 3D passes and G1 2D compositor passes inside a single command buffer with GFX11 inter-pass barriers, cold-state isolation resets, full packet-level invariant validation, opt-in shadow pixel diff reporting, and structured telemetry. The module is pure C11 with zero Objective-C, Vulkan, Mesa, or IOKit dependencies and is verified with a pure-C11 ASan+UBSan unit suite with **zero live system mutations, zero GPU submissions, and zero live Metal/Vulkan device opens**.

`NVMTL_RENDER_BACKEND` unset (or anything other than exact `native`) keeps 100% of command buffers on the existing RADV path with zero behavioral change. All G1/G2/multi-pass/shadow-diff gates remain strictly fail-closed.

Builds on:
- `src/nmplugin/nvmtl_native_render_g2_runtime.{h,c}` (PR #129) — G2 3D opt-in runtime (VBO/IBO + D32F/D32F_S8 + MRT0/MRT1).
- `src/nmplugin/nvmtl_native_render_g1_runtime.{h,c}` (PR #127) — G1 2D opt-in offscreen runtime.
- `src/nmplugin/nvmtl_native_render_shadow_diff.{h,c}` (PR #130) — opt-in shadow pixel diff framework.
- `src/nmplugin/nvmtl_native_render_g2.{h,c}` and `src/nmplugin/nvmtl_native_render_g1_{plan,exec}.{h,c}` — GFX11 PM4 emitters, classifiers, and validators.

---

## 1. Deliverables

| File | Purpose |
| --- | --- |
| `src/nmplugin/nvmtl_native_render_multipass.h` | Pure-C11 public surface: pass kinds, fallback reason bitmask, transition descriptor, multi-pass shadow diff report (`nvmtl_mp_shadow_diff_report_init`, `_record_pass`, `_format_json`, `_format_text`), capture coordinator (`nvmtl_mp_cb_capture_*`), inter-pass barrier / final flush emitters, unified IB validator (`nvmtl_mp_validate_ib`), encode & submit bridge (`nvmtl_mp_encode_and_submit`), telemetry, and thread-local diagnostic (`nvmtl_mp_last_error`). |
| `src/nmplugin/nvmtl_native_render_multipass.c` | Implementation: atomic telemetry + sanitized formatter, shadow diff multi-pass report and JSON/text exporters, capture accumulation with deduplicated native-buffer/poison tracking, GFX11 inter-pass barrier + cold-state reset emitter with atomic rollback, final split PWS flush + separate 64-bit EOP fence emitter, packet-level multi-pass validator enforcing all 7 GFX11 hardware invariants, cross-pass RT/texture feedback-loop and attachment-aliasing pre-flight scan, per-pass G1/G2 encode via the shared pass-IB helpers, Set-0 64-byte slot slicing, single unified submission, and fail-closed refusal accounting. |
| `src/nmplugin/nvmtl_native_render_g1_runtime.{h,c}` | Added `nvmtl_g1_runtime_surface_usage` + `nvmtl_g1_runtime_capture_surface_usage()` (RT/sampled texture VMID B ranges, depth/stencil flags) and `nvmtl_g1_runtime_encode_pass_ib()` (encodes a G1 pass into a caller-owned IB without submitting, tail NOPs, or telemetry mutation; existing `nvmtl_g1_runtime_encode_and_submit()` is a thin wrapper around the same internal path with unchanged behavior). |
| `src/nmplugin/nvmtl_native_render_g2_runtime.{h,c}` | Added `nvmtl_g2_runtime_surface_usage` + `nvmtl_g2_runtime_capture_surface_usage()` (color/depth/stencil VMID B ranges, dims, pitch, format) and `nvmtl_g2_runtime_encode_pass_ib()` (same pass-only encode contract with `_Thread_local` telemetry suppression so multi-pass attempts do not pollute G2 single-pass counters; existing `nvmtl_g2_runtime_encode_and_submit()` unchanged in behavior). |
| `src/nmplugin/NVMTLObjects.m` | Minimal multi-pass hooks: `-[NVMTLRenderCommandEncoder endEncoding]` lazily creates an `nvmtl_mp_cb_capture` when a command buffer accumulates more than one captured render pass of the same kind, appending the earlier pass (borrowed) and the new pass (owned) while keeping the single-pass capture ineligible as before; `computeCommandEncoder`, `blitCommandEncoder`, and `accelerationStructureCommandEncoder` latch `NVMTL_MP_FB_MIXED_UNSUPPORTED`; `-dealloc` and `nvmtlTryNativeCommit` destroy the capture (forced fallback records `NVMTL_MP_FB_GATE_OFF`, normal commit records `NVMTL_MP_FB_COMMIT_BRIDGE_OFF` and leaves the RADV recording untouched). |
| `src/nmplugin/build.sh` | Compiles and links `nvmtl_native_render_multipass.c` into the driver bundle. |
| `tests/test_native_render_multipass.c` | Pure-C11 ASan+UBSan unit suite: 8 test functions, 206 checks, zero GPU submissions. |
| `Makefile` | Adds `check-native-render-multipass-compile` and `test-native-render-multipass` targets. |
| `docs/NATIVE-RENDER-MULTIPASS-PIPELINE.md` | This document. |

---

## 2. Strict Default-OFF Gate Contract

Multi-pass coordination is active **only** when all of the following hold:

1. `NVMTL_NO_NATIVE_RENDER != "1"` (kill switch is checked first and always forces RADV).
2. `NVMTL_RENDER_BACKEND == "native"` (exact match; unset or `radv` leaves RADV untouched).
3. `NVMTL_RENDER_ALLOW_PROC` exactly matches the current process basename (no wildcards, no `1`, no `all`, no `*`).
4. Any sequence containing a G2 3D pass additionally requires `NVMTL_RENDER_G2 == "1"` (or `NVMTL_RENDER_G2_ENABLE == "1"`).

Shadow pixel diff at pass boundaries is strictly opt-in via `NVMTL_RENDER_SHADOW_DIFF=1` (tolerance via `NVMTL_RENDER_SHADOW_DIFF_TOL`, default `1`). When off (default), `nvmtl_mp_shadow_diff_record_pass()` returns immediately after a single acquire atomic load with zero pixel comparison work and zero GPU overhead.

If any gate is off, any pass is ineligible, any hazard is detected, or the unified IB fails validation, `nvmtl_mp_encode_and_submit()` fails **closed** with **zero calls to `io->submit_ib()`**, populates `res_out->fallback_mask`, updates telemetry, and sets the thread-local diagnostic returned by `nvmtl_mp_last_error()`.

---

## 3. Unified Multi-Pass Flow

```
Pass 0 (e.g. G2 3D offscreen: VBO/IBO + D32F depth SW_MODE=24 + MRT0/MRT1)
  │
  ├─ nvmtl_mp_emit_interpass_barrier()   (CB+DB PWS flush → TCP/GL1/GL2 invalidate → cold-state reset)
  │
Pass 1 (e.g. G1 2D compositor sampling Pass 0 RT0 as a 2D texture, premul SrcOver blend + scissor)
  │
  ├─ nvmtl_mp_emit_final_flush_and_fence()  (PWS flush + ACQUIRE_MEM + separate 64-bit EOP fence)
  │
  └─ 2 × NVMTL_PM4_VERIFIED_CLEAR_NOP (0xFFFF1000) tail NOPs
```

`nvmtl_mp_encode_and_submit()` executes these steps:

1. **Gates & arguments**: strict default-off opt-in gates, null/malformed checks, fence 8-byte alignment (`NVMTL_G2_FENCE_ALIGN`).
2. **Latched CB ineligibility & bounds**: rejects `NVMTL_MP_FB_EMPTY_OR_OVERFLOW` (0 passes, `> NVMTL_MP_MAX_PASSES` = 16, native-buffer/poison/IB overflow), `NVMTL_MP_FB_MIXED_UNSUPPORTED` (interleaved unsupported encoder), and `NVMTL_MP_FB_NULL_OR_MALFORMED`.
3. **Cross-pass hazard & RT-to-texture dependency scan** (zero GPU work): for every pass, inspects active color/depth/stencil VMID B ranges and sampled fragment texture ranges via `nvmtl_g1_runtime_capture_surface_usage()` / `nvmtl_g2_runtime_capture_surface_usage()`:
   - G1 pass: active color RT must not overlap any sampled input texture (same-pass feedback loop → `NVMTL_MP_FB_FEEDBACK_LOOP`).
   - G2 pass: MRT0 must not overlap MRT1; depth and stencil targets must not overlap each other or any color RT (→ `NVMTL_MP_FB_FEEDBACK_LOOP`).
   - Records every written color RT range; a later pass sampling an earlier pass's RT marks `rt_to_texture_edge = 1` on the transition descriptor.
4. **Per-pass encode**: each G1/G2 pass is encoded into a scratch pass IB via `nvmtl_g1_runtime_encode_pass_ib()` / `nvmtl_g2_runtime_encode_pass_ib()` with `fence_va = 0` (no per-pass 64-bit fence). G1 textured passes share the caller's Set-0 descriptor BO sliced in `NVMTL_G1_RUNTIME_SET0_SLOT_BYTES` (64-byte) aligned slots across passes.
5. **Inter-pass barrier**: appended after every pass except the last (see §4).
6. **Final flush + fence**: PWS flush + ACQUIRE_MEM (GCR_CNTL=0) and one optional separate 64-bit EOP fence (see §4).
7. **Tail NOPs**: two `NVMTL_PM4_VERIFIED_CLEAR_NOP` dwords for the raw-IB submitter.
8. **Full re-validation**: `nvmtl_mp_validate_ib(unified_ib, ndw, transitions_emitted, fence_va != 0 ? 1 : 0, &vinfo)` enforces all 7 GFX11 invariants (§5) across the entire unified IB.
9. **Single submission**: deduplicated VMID A poison ranges across all passes are collected (`NVMTL_MP_MAX_POISON` = 256) and `io->submit_ib()` is called **exactly once**.

Result metadata (`nvmtl_mp_submit_result`): `seqno`, `pass_count`, `g1_pass_count`, `g2_pass_count`, `transitions_emitted`, `rt_to_texture_transitions`, `total_draws`, `ib_dwords`, `set0_bytes_written`, `fallback_mask`, per-transition descriptors, and `validate_info`.

---

## 4. Inter-Pass Barrier & Cold-State Isolation

### 4.1 Inter-pass barrier (`nvmtl_mp_emit_interpass_barrier`)

Between Pass N and Pass N+1 (nested inside the unified IB, atomic rollback on IB overflow):

1. `EVENT_WRITE` — `VGT_FLUSH` (drain VGT geometry).
2. `EVENT_WRITE` — `FLUSH_AND_INV_CB_META` when Pass N did not use depth/stencil (`!flush_db`).
3. `RELEASE_MEM` (7 payload dwords, `PWS_ENABLE = 1`):
   - `EVENT_TYPE = CACHE_FLUSH_AND_INV_TS` when Pass N used depth/stencil (`flush_db = 1`), else `FLUSH_AND_INV_CB_DATA_TS`;
   - `EVENT_INDEX = END_OF_PIPE`, `GLM_WB`, `GLM_INV`, `GLV_INV`, `GL1_INV`, `GL2_INV`, `GL2_WB`, `SEQ = FORWARD`;
   - payload dwords `w2..w7` are always `0` (PWS release is never merged with a 64-bit data fence).
4. `ACQUIRE_MEM` (7 payload dwords, PWS enabled):
   - `PWS_STAGE_SEL = CP_ME`, `PWS_COUNTER_SEL = TS_SELECT`, `PWS_ENA2 = 1`, `PWS_ENA = 1`, `PWS_COUNT = 0`;
   - `GCR_CNTL = SEQ_FORWARD | GLV_INV | GL1_INV | GL2_INV | GLK_INV | GLI_INV(ALL)` (`NVMTL_MP_INTERPASS_GCR_INV_MASK` plus K$/I$ invalidation) so Pass N+1 texture samplers read fresh Pass N offscreen RT pixels cleanly.
5. **Cold-state reset** (`cold_state_reset = 1`):
   - VRS 1x1: `PA_SC_VRS_OVERRIDE_CNTL (0x283D0) = 0`, `GE_VRS_RATE (0x3098C) = 0`;
   - Depth/stencil: `DB_DEPTH_CONTROL (0x28800) = 0`, `DB_Z_INFO (0x28040) = 0`, `DB_STENCIL_INFO (0x28044) = 0`, `DB_STENCIL_CONTROL (0x2842C) = 0`;
   - Blend/output: `CB_BLEND0_CONTROL (0x28780) = 0`, `CB_BLEND1_CONTROL (0x28784) = 0`, `CB_COLOR_CONTROL (0x28808) = CB_NORMAL | ROP3_COPY`, `CB_TARGET_MASK (0x28238) = 0xF`;
   - Scissor: `PA_SC_GENERIC_SCISSOR_TL/BR (0x28240/0x28244)` reset to the next pass RT bounds (defaults to 16384×16384 when unknown);
   - Barycentric invariant: `SPI_BARYC_CNTL (0x286E0) = 0x00020000`.

### 4.2 Final post-pass flush & fence (`nvmtl_mp_emit_final_flush_and_fence`)

- `VGT_FLUSH` (+ `FLUSH_AND_INV_CB_META` if the last pass did not use depth/stencil);
- PWS `RELEASE_MEM` (combined CB+DB or CB-only per `last_pass_used_db`);
- PWS `ACQUIRE_MEM` with `GCR_CNTL = 0` (waits in `CP_ME` for the PWS release; matching G1/G2 post-pass flush semantics);
- optional **separate** 64-bit EOP fence `RELEASE_MEM` (`BOTTOM_OF_PIPE_TS`, `DATA_SEL = 64BIT`, `PWS_ENABLE = 0`, `fence_va` must be 8-byte aligned, `fence_seq`). When `fence_va == 0`, no fence packet is emitted.

---

## 5. Proven GFX11 Hardware Invariants Enforced

`nvmtl_mp_validate_ib()` walks the unified IB packet by packet and rejects with a descriptive `error_reason` on any violation:

1. **PM4 framing & opcode hygiene**: Type-3 packets only; no compute `SHADER_TYPE`; no compute opcodes (`DISPATCH_DIRECT`, `DISPATCH_INDIRECT`, `SET_SH_REG_INDEX`); no legacy VS register `SPI_SHADER_PGM_LO_VS` (`0xB120`); register ranges validated against `CONTEXT/SH/UCONFIG` register spaces.
2. **Split PWS flush vs 64-bit EOP fence**: `nvmtl_g1_runtime_check_release_mem_split()` plus packet-level check that PWS `RELEASE_MEM` has `w2..w7 == 0` and the non-PWS 64-bit fence appears at most once, at the very end, after the final `ACQUIRE_MEM`, with no draws after it.
3. **Inter-pass transition completeness**: every transition (`expected_transitions`) must include a full-invalidation PWS `ACQUIRE_MEM` (`GLV | GL1 | GL2 | SEQ_FORWARD` in `GCR_CNTL`) followed by a complete cold-state reset (VRS ctx + GE, `DB_DEPTH_CONTROL = 0`, `CB_BLEND0_CONTROL = 0`, scissor TL/BR pair, `SPI_BARYC_CNTL = 0x00020000`) before the next draw.
4. **`SPI_PS_INPUT_ENA` / `SPI_PS_INPUT_ADDR` Mesa dual invariant**: every write validated by `nvmtl_g1_runtime_spi_ps_input_valid()`.
5. **`SPI_BARYC_CNTL` sample invariant**: the effective value at every draw must equal `0x00020000` (G1/G2 cold-state preambles reset it to `0` before the PS pipeline programs `0x00020000`; any other value is rejected).
6. **Depth-buffer layout invariant**: active `DB_Z_INFO` / `DB_STENCIL_INFO` require `SW_MODE == 24` (`SW_64KB_Z_X`) and `ITERATE_256 == 1`; active `DB_Z_READ_BASE`, `DB_Z_WRITE_BASE`, `DB_STENCIL_READ_BASE`, `DB_STENCIL_WRITE_BASE` must be 64 KiB aligned (low 8 bits of the VA>>8 register value == 0).
7. **Post-pass flush & framing**: at least one draw; post-final-draw PWS `RELEASE_MEM` + `ACQUIRE_MEM` required; exactly two tail verified clear NOPs; `expected_transitions` and `expect_fence` must match the emitted stream.

---

## 6. Fail-Closed Hazard & Fallback Matrix

| Bit | Key | Triggering conditions |
| --- | --- | --- |
| 0 | `gate_off` | G1 gate inactive (unset/`radv`/proc mismatch/kill switch) or a sequence containing a G2 pass while G2 gate is off; forced-fallback path in `nvmtlTryNativeCommit`. |
| 1 | `empty_or_overflow` | 0 passes, `> 16` passes, native-buffer/poison/IB/Set-0 overflow, barrier or final flush emission overflow. |
| 2 | `feedback_loop` | G1 active color RT VA range overlaps a sampled input texture in the same pass; G2 MRT0/MRT1 overlap; G2 depth/stencil overlap with each other or with any color RT. |
| 3 | `pass_ineligible` | Any pass capture marked ineligible by G1/G2 eligibility (format, blend, sample count, load/store action, unaligned DB VA, ineligible MSAA/attachment layout) or pass encode refusal. |
| 4 | `invariant_reject` | `nvmtl_mp_validate_ib()` (or G2's internal invariant validator) rejects the emitted stream. |
| 5 | `mixed_unsupported` | A compute, blit, or acceleration-structure encoder is recorded after a multi-pass capture was created; latched atomically on the capture. |
| 6 | `io_or_submit` | ISA registration, scratch allocation, Set-0 slicing, or the single raw IB submission fails. |
| 7 | `null_or_malformed` | Null capture/io/result/callbacks, unknown pass kind, unfinalized pass, misaligned fence VA, malformed descriptor. |
| 8 | `commit_bridge_off` | A multi-pass capture reached `nvmtlTryNativeCommit`; live multi-pass transport wiring is intentionally fail-closed to RADV in this offline PR (see §9). |

On every refusal: **zero GPU submissions**, thread-local `nvmtl_mp_last_error()` populated, `fallback_mask` reported, and the command buffer remains on the untouched RADV path.

---

## 7. Opt-In Shadow Pixel Diff Multi-Pass Report

Wired into multi-pass pass boundaries via `nvmtl_native_render_shadow_diff.{h,c}`:

- `nvmtl_mp_shadow_diff_report_init(rep)` clears the report and snapshots the configured tolerance.
- `nvmtl_mp_shadow_diff_record_pass(rep, pass_index, mode, native_img, ref_img, roi)`:
  - **Default OFF fast path**: single acquire atomic load via `nvmtl_g1_shadow_diff_enabled()`; returns `0` immediately with zero pixel comparison and zero allocations.
  - **Enabled** (`NVMTL_RENDER_SHADOW_DIFF=1`): calls `nvmtl_g1_shadow_diff_compare_if_enabled()` using `NVMTL_RENDER_SHADOW_DIFF_TOL`, records the per-pass entry (`pass_index`, `mode = G1/G2`, `compared`, `exact_match`, `within_tol`, `total_pixels`, `exact_pixels`, `within_tol_pixels`, `mismatched_pixels`, `max_delta`, `channel_max_delta[4]`, `mismatch_bbox`), updates aggregate counters (`pass_count`, `compared_count`, `exact_passes`, `within_tol_passes`, `mismatched_passes`, `worst_max_delta`), and returns `1` if compared. Supports arbitrary padded row pitches (e.g. 44800-byte scanlines), RGBA8/BGRA8 canonicalization, and clamped ROI/scissor rects.
- `nvmtl_mp_shadow_diff_format_json(rep, buf, buf_len)` emits a sanitized JSON summary (no pointers, host paths, or PII):
  ```json
  {"pass_count":2,"compared_count":2,"exact_passes":1,"within_tol_passes":2,
   "mismatched_passes":0,"worst_max_delta":1,"tolerance":1,
   "passes":[
     {"pass_index":0,"mode":"G2","compared":true,"exact_match":true,"within_tol":true,
      "total_pixels":4096,"exact_pixels":4096,"within_tol_pixels":4096,"mismatched_pixels":0,
      "max_delta":0,"channel_max_delta":[0,0,0,0],"mismatch_bbox":null},
     {"pass_index":1,"mode":"G1","compared":true,"exact_match":false,"within_tol":true,
      "total_pixels":4096,"exact_pixels":4095,"within_tol_pixels":4096,"mismatched_pixels":0,
      "max_delta":1,"channel_max_delta":[1,0,0,0],"mismatch_bbox":null}
   ]}
  ```
- `nvmtl_mp_shadow_diff_format_text(rep, buf, buf_len)` emits a multi-line plain-text summary (`multipass_shadow_diff ...` header plus one line per pass with `pass_index`, `mode`, `exact_pixels`, `within_tol`, `max_delta`, `mismatch_bbox`).
- Both formatters always NUL-terminate when `buf_len > 0`, truncate safely, and return bytes written excluding the NUL.

---

## 8. Structured Telemetry

`nvmtl_mp_stats` (atomic counters, `nvmtl_mp_stats_reset()` / `nvmtl_mp_stats_get()`):

- `multipass_attempts`, `multipass_submits`, `multipass_fallbacks`, `multipass_passes_emitted`, `multipass_transitions_emitted`, `multipass_rt_to_tex_edges`;
- `fallback_reason_hist[9]` keyed by the reason bits in §6.

`nvmtl_mp_format_stats()` emits a single sanitized line (`multipass_attempts=... multipass_submits=... ... fb_gate_off=... fb_feedback_loop=... fb_commit_bridge_off=...`) suitable for inclusion in offline acceptance reports.

---

## 9. NVMTLObjects.m Hooks & Live Boundary

- `-[NVMTLRenderCommandEncoder endEncoding]`: when a command buffer accumulates more than one captured render pass of the same kind, a multi-pass capture (`_nativeRenderMP`) is created lazily and the earlier pass (borrowed) plus the newly finalized pass (owned) are appended; the single-pass capture remains marked ineligible so the existing single-pass paths never double-submit.
- `computeCommandEncoder`, `blitCommandEncoder`, `accelerationStructureCommandEncoder`: latch `NVMTL_MP_FB_MIXED_UNSUPPORTED` on `_nativeRenderMP` if it exists.
- `-dealloc` and `nvmtlTryNativeCommit`: destroy `_nativeRenderMP`. Forced fallback records `NVMTL_MP_FB_GATE_OFF`; the normal commit path records `NVMTL_MP_FB_COMMIT_BRIDGE_OFF` and leaves the RADV recording untouched.
- **Live boundary**: this change is strictly offline. No live GPU submission, no transport open, and no `/System`, `/Library`, `/Users/Shared`, EFI, `nvrm610.conf`, or `NMTrustList.kext` mutation is performed. `nvmtl_vk.c` is intentionally untouched; wiring the live single-submission commit bridge is isolated to a follow-up hardware-gated change that can live in `nvmtl_vk.c` alongside the existing G1/G2 commit bridges and call `nvmtl_mp_encode_and_submit()`.

---

## 10. Offline Verification

All commands run offline with `nice -n 15` and `-j2` (zero IOKit calls, zero GPU submissions):

```sh
nice -n 15 make -j2 check-native-render-multipass-compile
nice -n 15 make -j2 test-native-render-multipass
nice -n 15 make -j2 test-native-render-g1-runtime test-native-render-g1-compositor \
    test-native-render-g2-runtime test-native-render-g2 test-native-render-g2-probe \
    test-native-render-multipass
nice -n 15 make -j2 check-nmplugin-compile
python3 -B .github/scripts/privacy_audit.py
```

`tests/test_native_render_multipass.c` covers:

1. Strict default-OFF gates (unset / `radv` / `NVMTL_NO_NATIVE_RENDER=1` / G2 pass without `NVMTL_RENDER_G2=1`).
2. G2 3D → inter-pass barrier → G1 2D RT-to-texture compositor chain: unified IB packet walk (1 `DRAW_INDEX_2` + 1 `DRAW_INDEX_AUTO`, PWS CB+DB and CB-only flushes with `w2..w7 == 0`, full-inv `ACQUIRE_MEM`, cold-state resets, exactly one separate 64-bit EOP fence with exact VA/sequence, 2 tail NOPs, deduplicated poison ranges), transition descriptor, and `validate_info` counters.
3. G1 textured → G2 3D → G1 textured 3-pass sequence: 2 inter-pass barriers, Set-0 64-byte slot slicing, `rt_to_texture_transitions == 1`, `expected_transitions = 2`, no EOP fence when `fence_va == 0`.
4. RT/texture feedback-loop rejection: same-VA, partial byte overlap, G2 MRT0/MRT1 alias, G2 depth-vs-color overlap — all with zero submissions.
5. Hazard and tamper rejection: merged PWS+fence `RELEASE_MEM`, stripped TCP/GL1/GL2 invalidation, `SPI_BARYC_CNTL != 0x00020000`, `SPI_PS_INPUT_ENA = 0`, `DB_Z_INFO SW_MODE != 24`, unaligned `DB_Z_WRITE_BASE`, legacy VS `0xB120`, compute `DISPATCH_DIRECT`, PWS-on-fence, `expect_fence` mismatch, plus atomic barrier rollback checks.
6. Mixed supported/unsupported pass clean fallback without state leakage or pollution of G1/G2 single-pass telemetry.
7. Shadow pixel diff multi-pass report: default-OFF zero-op, exact match, `tol=1` pass, 44800-byte padded row pitch, mismatch bbox, sanitized JSON/text export and truncation.
8. Multi-pass telemetry counters and sanitized `nvmtl_mp_format_stats()`.
