# Wave 15 W15-NM1 (Item 262) — Native Render G2 Same-CommandBuffer Multi-Pass RTT Closure

Status: pure offline implementation + ASan/UBSan unit tests + real-dylib G2 Bridge tests + open PR (not merged).
Scope: `src/nmplugin/`, `tools/metal_native_render_g2_probe.m`, `tests/`, `Makefile`,
`tools/nullarc_offline_ci.py`, `docs/` only. No `src/phxbringup/`, `src/phxaccel/`,
`src/smcphx/`, `src/phxcppc/`, `tools/stage3_air_nir_poc/` (`libnullarc_air_nir.dylib`) or EFI
changes; `kKextBuild` remains `36`.

## Root causes found in Wave 14E live acceptance

`multipass_two_pass` and `multipass_rtt_same_cb` fell back to RADV (`g2_radv_fallbacks`) for four
concrete reasons:

1. **Bridge default-OFF** — `nvmtl_mp_bridge_enabled()` only accepted `NVMTL_RENDER_MULTIPASS=1`
   exact. A normal `NVMTL_RENDER_G2=1` run left the same-CB multi-pass coordinator disabled, so
   every captured multi-pass CB hit `COMMIT_BRIDGE_OFF`.
2. **Prior-encoder ineligibility latch** — `renderCommandEncoderWithDescriptor:` passed
   `_nEnc > 1` as `has_prior_radv_encoder` and explicitly latched `NVMTL_G2_FB_UNSUPPORTED_STATE`
   on both the prior and the new capture. Every pass after the first (and the first pass itself)
   was therefore permanently ineligible; `nvmtl_mp_encode_and_submit` refused the whole CB.
3. **Capture ownership / duplicate passes** — `endEncoding` borrowed the first pass into
   `_nativeRenderMP` with `take_ownership=0`, left `_nativeRenderG2`/`_nativeRender` pointing at
   it, and marked it ineligible. A 3rd encoder re-added pass 1 (`[A, B, A, C]`) and leaked.
4. **Telemetry** — the single-pass G2 refusal branch counted a `g2_radv_fallbacks` attempt for
   multi-pass CBs (even when the multi-pass bridge owned them), and multi-pass G2 draws were never
   reflected in `g2_native_draws` because `nvmtl_g2_runtime_encode_pass_ib` suppresses per-pass
   telemetry.

## 1. Gate contract (default-on under `NVMTL_RENDER_G2=1`, kill switch `NVMTL_RENDER_MULTIPASS=0`)

`nvmtl_mp_bridge_parse_env_ex(enable_env, g2_optin_active)`:

| `NVMTL_RENDER_MULTIPASS` | `NVMTL_RENDER_G2` | bridge |
|---|---|---|
| `0` | any | **OFF** (kill switch, unconditional) |
| `1` | any | **ON** (legacy explicit opt-in; G1/G2 gates still required by `nvmtl_mp_encode_and_submit`) |
| unset / empty | `1` | **ON** (default-on same-CB multi-pass under G2) |
| unset / empty | unset / `0` | **OFF** (default behavior 100% identical to before) |
| any other value | any | **OFF** (strict fail-closed) |

`nvmtl_mp_bridge_init_from_env()` and `nvmtl_mp_bridge_configure()` both use the same decision; the
legacy pure parser `nvmtl_mp_bridge_parse_env()` (exact `"1"`) is preserved.

## 2. Multi-pass capture & eligibility wiring

* `NVMTLObjects.m` `renderCommandEncoderWithDescriptor:`:
  * `mp_on = nvmtl_mp_bridge_enabled() != 0`.
  * `prior_radv_enc = (_nEnc > 1) && !mp_on`. While the multi-pass bridge is armed, a later render
    encoder is a native multi-pass sibling, not a prior RADV encoder, so neither capture is latched
    ineligible and `has_prior_radv_encoder` is 0. When the bridge is OFF, behavior is byte-for-byte
    unchanged (the single-pass-only `UNSUPPORTED_STATE` latch still applies).
* `NVMTLObjects.m` `endEncoding`:
  * The first G1/G2 capture stays in `_nativeRender` / `_nativeRenderG2` (single-pass path).
  * On the 2nd render encoder, `_nativeRenderMP` is created and the prior pass is moved into it
    **with ownership transfer (`take_ownership=1`) and the CB pointer is set to NULL**, then the new
    pass is added. A 3rd/4th encoder appends to `_nativeRenderMP` in order — no duplicate pass 1.
  * If the bridge is OFF, the whole `_nativeRenderMP` is latched
    `NVMTL_MP_FB_MIXED_UNSUPPORTED` (old whole-CB fail-closed behavior).
* `nvmtlTryNativeCommit`:
  * `mp_candidate` requires `mp_bridge_on`, `pass_count >= 2`, `ineligible_mask == NONE`, and
    **`(uint32_t)_nEnc == pass_count`** — every encoder in the CB must be one of the captured native
    render passes. An interleaved blit/compute/parallel encoder therefore forces the whole CB back
    to RADV instead of abandoning its RADV recording.
  * When `mp_candidate` is true, the single-pass G1/G2 refusal branches are skipped (no false
    `g2_radv_fallbacks`).
  * When a multi-pass attempt fails closed, exactly one G2 (and/or G1) RADV refusal is counted, so
    `g2_radv_fallbacks` reflects the refusal without per-pass double counting.

## 3. Intermediate RTT & Depth VMID-B backing + Producer→Consumer parity

* Every pass is captured through the existing `nvmtl_g2_runtime_capture_*` API. A buffer-backed
  color target (`_backBuf->_nativeBuf`) records its exact VMID-B VA (`gpu_va`) in the color
  attachment; when a later pass binds the same `NVMTLTexture` via `setFragmentTexture:`, the T#
  descriptor is encoded from the same `_nativeBuf` VMID-B VA (`vmid_b_va = native_va + _backOff`)
  with matching format/pitch.
* Supported intermediate formats: `RGBA8Unorm`, `BGRA8Unorm`, `RGBA16Float` (`IMG_FMT 57`), `R8`,
  `RG8`, sRGB variants. Depth: `Depth32Float` (`D32F`, `SW_64KB_Z_X`), `Depth16Unorm` (`D16`),
  split `D32F_S8`; each pass carries its own depth attachment (shared depth works through the DB
  flush + cold reset). `DB_Z_INFO` keeps `SW_MODE=24` + `ITERATE_256=1` + 64 KiB aligned base.
* The unified coordinator keeps the pass order and pins all native VMID-B BOs (via
  `nvmtl_mp_bridge_retain_resources`) across async flight; any refusal calls
  `release_resources` exactly once (zero BO / IOSurface lease leak). The Wave 14E
  `nvmtl_native_async_register_shader()` dedup/reuse pool is shared across all passes in the CB
  (identical ISA registered once).
* `nvmtl_mp_encode_and_submit` aggregates per-G2-pass draws and calls
  `nvmtl_g2_runtime_note_attempt_hit()` / `note_closure_hit()` / `note_switch_hit()` once on
  success so `g2_native_draws` (and indexed/depth/mrt/textured counters) account for multi-pass
  commits accurately.

## 4. Inter-pass hardware barrier & validator parity

* Between Pass N and Pass N+1 the coordinator emits the proven `nvmtl_mp_emit_interpass_barrier()`
  sequence (same packet contract as `nvmtl_g2_emit_interpass_barrier()`):
  1. `VGT_FLUSH` (+ `FLUSH_AND_INV_CB_META` when Pass N did not use DB),
  2. PWS `RELEASE_MEM` (`PWS_ENABLE=1`, `CACHE_FLUSH_AND_INV_TS` when Pass N used depth/stencil,
     else `FLUSH_AND_INV_CB_DATA_TS`; `GLM WB+INV`, `GLV/GL1/GL2 INV`, `GL2 WB`, `SEQ=FORWARD`,
     `w2..w7 == 0` — never merged with the 64-bit EOP fence),
  3. PWS `ACQUIRE_MEM` (`CP_ME`, `TS_SELECT`, `PWS_ENA2/ENA=1`, `GCR_CNTL` =
     `GLV_INV|GL1_INV|GL2_INV|GLK_INV|GLI_INV|SEQ=FORWARD` so sampled RTT reads are fresh),
  4. cold-state reset (`PA_SC_VRS_OVERRIDE_CNTL=0`, `GE_VRS_RATE=0`, `DB_DEPTH_CONTROL=0`,
     `DB_Z_INFO=0`, `DB_STENCIL_INFO=0`, `DB_STENCIL_CONTROL=0`, `CB_BLEND0/1_CONTROL=0`,
     `CB_COLOR_CONTROL=CB_NORMAL|ROP3_COPY`, `CB_TARGET_MASK=0xF`,
     `PA_SC_GENERIC_SCISSOR_TL/BR` to next RT bounds, `SPI_BARYC_CNTL=0x00020000`).
* All 5 GFX11 NGG-VS/PS invariants are preserved: NGG-VS `s[0:1]` ring_offsets → `USER_DATA_GS_0`
  (`s8`), `alpha_func=ALWAYS`, `GE_PC_ALLOC` derived from `rsrc4.LATE_ALLOC_GS`, split post-pass
  PWS `RELEASE_MEM` vs separate 64-bit EOP fence `RELEASE_MEM`, and `SPI_PS_INPUT_ENA/ADDR` Mesa
  dual invariants. Every pass is still self-validated by `nvmtl_g2_emit_pass_ex()`.
* **New** `nvmtl_g2_validate_multipass_ib(ib, ndw, expected_passes, expect_fence, info)` in
  `nvmtl_native_render_g2.c` (`=== nvmtl_g2_validate_ib_ex()` parity for multi-pass streams):
  * splits the unified IB at every `PKT3_CONTEXT_CONTROL` pass preamble (pass 1 must be at offset 0),
  * re-validates every pass segment with the core `nvmtl_g2_validate_ib_ex()` (1x-only
    `CB_COLORi_ATTRIB.NUM_FRAGMENTS == 0`, `PA_SC_AA_CONFIG != 4x`, VRS/sample-loc reset,
    `SPI_PS_INPUT_*`, DB `SW_MODE=24`/`ITERATE_256`/64 KiB alignment, PWS split, tail flush),
  * requires `expected_passes` segments, each with ≥1 draw,
  * requires between consecutive passes a PWS `ACQUIRE_MEM` with full `GLV|GL1|GL2` invalidation
    after the pass's last draw and a `DB_DEPTH_CONTROL=0` cold reset,
  * requires exactly `expect_fence ? 1 : 0` separate 64-bit EOP fence `RELEASE_MEM`, only after
    the final draw; rejects PWS `RELEASE_MEM` with non-zero `w2..w7` and any compute/MEC opcode.
  `nvmtl_mp_encode_and_submit()` calls it for every all-G2 sequence after the unified validator;
  rejection fails the whole CB closed with `INVARIANT_REJECT`.

## 5. Strict fail-closed whole-CB semantics

* If ANY pass is ineligible (e.g. Pass 2 uses 4x MSAA / 2x MSAA, unsupported format/blend/shader,
  missing VMID-B backing, DB misalignment), or the pass cap (`NVMTL_MP_MAX_PASSES = 16`) is
  exceeded, or any validator rejects, the ENTIRE CB fails closed: **zero GPU submission**, zero
  partial native write, retained BOs/leases released once (`retain_resources` → `release_resources`),
  and a non-empty refusal diagnostic (`nvmtl_mp_last_error()` / `nvmtl_mp_stats`).
* 1x-linear-only and strict 4x-MSAA fail-closed remain intact: `msaa4x_resolve` (`mask=0x800`),
  `failclosed_msaa2x` (`mask=0x400`), `failclosed_depth24s8` (`mask=0x2`) still fail closed to RADV
  in both single-pass and multi-pass (`NVMTL_G2_FB_UNSUPPORTED_RESOLVE`/`UNSUPPORTED_MSAA`).
* Default behavior when `NVMTL_RENDER_G2` is unset/`0` (or `NVMTL_NO_NATIVE_RENDER=1`): the bridge
  is OFF and every single-pass / multi-encoder path behaves exactly as before.

## 6. Multi-pass `NVMTL_RENDER_SHADOW_DIFF=1` semantics (exact)

Shadow-diff is a **single-pass** verification contract:

* For a 1-pass CB, `nvmtl_vk_native_render_g2_shadow_diff_start()` redirects color0 to an isolated
  shadow BO (exact span check) and leaves the RADV target untouched.
* For a **same-CB multi-pass** capture (≥ 2 passes), native intermediate passes would write their
  RTT/depth VMID-B buffers that RADV also owns for the authoritative recording, corrupting the
  producer→consumer intermediate pixels. `nvmtl_vk_native_render_multipass_shadow_diff_start()`
  therefore **fails the whole CB closed to RADV** (no shadow BO allocation, no native submission)
  and records the structured skip reason `multipass_unsupported`
  (`NVMTL_G1_DIFF_SKIP_MULTIPASS_UNSUPPORTED`).
* The capture accessors `nvmtl_mp_cb_capture_last_color0_info()` /
  `nvmtl_mp_cb_capture_override_last_color0_va()` remain exact-span (`shadow_bytes >= pitch*height`,
  256B aligned VA) and rewrite ONLY the last pass's color0; earlier passes' color0 and the
  producer T# sampled by later passes are never modified (verified by unit tests). They are used
  by offline span/override safety tests and single-pass diagnostics.

## 7. Probe coverage (`tools/metal_native_render_g2_probe.m`)

Added two Wave 15 scenes (22 scenes / 23 checks / 25 gpu_calls total; `--self-test` 81/81):

* `multipass_three_pass_chain` — 3 render encoders in one CB: Pass 1 depth D32F (Clear 1.0, Less
  write) + RGBA8 → Pass 2 postprocess sampling Pass 1 into RGBA16Float → Pass 3 final sampling
  Pass 2 into RGBA8. Native multi-pass under `NVMTL_RENDER_G2=1` (2 inter-pass barriers, 2
  RT-to-texture edges, zero RADV fallback).
* `failclosed_multipass_msaa4x_pass2` — Pass 1 valid 1x offscreen; Pass 2 4x MSAA + resolve.
  Whole CB must fail closed to RADV (`whole_cb_fallback=1`) and still resolve the grounded RADV
  pixel result.

Existing `multipass_two_pass` (RGBA8 → RGBA8) and `multipass_rtt_same_cb` (RGBA16Float → RGBA8)
now execute natively with zero RADV fallbacks when `NVMTL_RENDER_G2=1` (unless
`NVMTL_RENDER_MULTIPASS=0`).

## 8. Offline gates (`make test-wave15-nm1`)

C / ASan+UBSan tests (`tests/test_native_render_multipass.c`, 288 checks):

* `nvmtl_mp_bridge_parse_env_ex` default-on/kill-switch contract; kill switch `0` →
  `COMMIT_BRIDGE_OFF` telemetry with 0 submissions; default-ON under `NVMTL_RENDER_G2=1`.
* `test_wave15_g2_three_pass_rtt_chain` — 3-pass G2 RTT IB emission + validation (2 barriers,
  2 RT-to-texture edges, 1 indexed + 2 auto draws), producer→consumer VMID-B VA parity
  (`CB_COLOR0_BASE_lo == T#_w0` for BGRA8→RGBA16F→BGRA8, T# format 42/57, pitch 64px),
  `nvmtl_g2_validate_multipass_ib` accept + negative parity (wrong pass count, unexpected EOP
  fence, missing inter-pass GCR invalidation, 4x MSAA `NUM_FRAGMENTS` tamper), `g2_native_draws`
  accounting (3 draws / 1 indexed / 1 depth / 2 textured).
* `test_wave15_multipass_failclose_pass2_msaa` — Pass 2 4x MSAA rejects the whole CB
  (`PASS_INELIGIBLE`, 0 submissions, 1 fallback), bridge retain/release once (zero BO leak),
  single-pass G2 telemetry untouched.
* `test_wave15_shadow_diff_multipass_span_safety` — `last_color0_info` reports the final pass;
  undersized/unaligned shadow BO refused; exact-span override rewrites ONLY the final pass color0
  while intermediate RTT VA and Pass 2 producer T# remain unchanged.

Real-dylib G2 Bridge (`tests/test_native_render_g2_runtime.c`,
`NVMTL_G2_TEST_DYLIB=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/nvmtl/libnullarc_air_nir.dylib`):

* `test_wave15_multipass_real_dylib_bridge` — compiles real VS + solid PS + textured PS through
  Graphics ABI v2 into two G2 pass IBs (`nvmtl_g2_runtime_encode_pass_ib`), binds Pass 1's exact
  RT VMID-B VA in Pass 2's Set-0 T# (BGRA8, 64x64, pitch 64px), assembles
  `Pass 1 + nvmtl_g2_emit_interpass_barrier + Pass 2`, and validates with
  `nvmtl_g2_validate_multipass_ib` (2 passes, 2 draws, 1 barrier, VRS+DB cold reset, 0 failed).

Static/contract test (`tests/test_wave15_nm1_g2_multipass_rtt.py`) checks gate/wiring/validator/
shadow-diff/probe/Makefile/CI/docs tokens, `kKextBuild == 36`, and that forbidden paths are not
referenced. Full offline CI (`nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 1`),
`NVMTLDriver.bundle` offline rebuild + ad-hoc codesign (no AppKit linkage) and
`.github/scripts/privacy_audit.py` (0 violations) are run before opening the PR.
