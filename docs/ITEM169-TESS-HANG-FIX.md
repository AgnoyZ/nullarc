# Item #169 — Tessellation GFX11 ring hang: root cause and fix

Date: 2026-12-19 (UTC+8)
Branch: `AgnoyZ/fix-tessellation-gpu-hang` (based on `origin/main` `23b846f`)
Scope: read-only log/cache inspection, offline source audit, offline code and
tests. **No live GPU work was submitted**: no Metal or Vulkan tessellation draw
was run, no GPU probe was issued, and no live bundle, kext, config, EFI, NVRAM
or SIP state was touched. `kKextBuild` is unchanged at 36 and the legacy
`src/phxbringup/PhxBringup.cpp` is untouched.

## 1. Incident

A stock macOS avatar picker (a Metal app built on OpenSubdiv) opened from System
Settings and hung the Radeon 780M:

| Time (local) | Event |
| --- | --- |
| 16:15:57 | The app is launched and loads `NVMTLDriver` + `libvulkan_radeon` + `libnvmtl_translate`. |
| 16:16:01–04 | OpenSubdiv compute pipelines are compiled (`eval_stencils`, `eval_patches`, `compute_opensubdiv`, an index-sync pass, a linear→gamma in-place convert, and a video compute function). A 330x330 4-sample colour target plus `DEPTH32F` is created. Five tessellation graphics pipelines are created, each logged as `quad patch, 16 control points, partition 0, winding 1, factor step 1, scale 0, cp index 0, max 64, 0 vertex buffer(s) pulled, patch_id at Location 0, instance_id Location -1`. |
| 16:16:04 | Two warnings before the hang: a `pixel format 71` texture asked for ShaderWrite and was replaced by a dummy, and `vk: storage texture 0 is declared by the shader ... but nothing writable is bound there — dummy`. |
| 16:16:04–14 | The GFX ring stops making progress. `PhxBringup killWaves` trips three times (`hang=0->3`, 3000 ms detector). The app reports `slowest submit so far 9514 ms` and then `keep witness 159 NOT seen after 1000 ms (slot holds 0)` / `completion witness missing; disabling backend`. |
| 16:16:16 | The `phx-zerocopy` watchdog sees `hang=0->3` and reverts zero-copy. |
| 16:16:50 | Forced reboot (no kernel panic). |

So the ring dies on a submit issued around 16:16:03–04 — the render pass that
binds the tessellation pipelines, immediately after the compute pass that
touched the dummy storage texture. Every earlier compute and surface submit
completed.

Reading the shape of the workload: a 16-control-point quad patch with
`partition 0` (pow2), `stepfn 1` (per-patch factors), `scale 0` (no
normalisation), and a 330x330 4-sample target. That is exactly the corner where
the synthesized tessellation control stage does arithmetic on factors it did
not validate, and where the draw path hands the factor/patch-index/
control-point-index buffers to the GPU without checking that the draw fits in
them.

## 2. Audit

The audit was split in four tiers. Tier 1 produced every proven defect; Tier 2
and Tier 3 are recorded so the negative results are on the record.

### Tier 1 — NVMTL tessellation synthesis, descriptors and draw encoding

The driver does not compile the app's tessellation control shader; it
synthesizes one (`nvmtl_tess_make_tcs`) and rewrites the app's tessellation
evaluation shader to read its inputs from a push-constant block instead of the
usual `gl_TessLevel*`/patch-variable interface (`nvmtl_tess_patch_tese`). That
synthesized stage is the whole tessellation front end, so any arithmetic bug in
it is a driver bug, not a shader bug.

Defects found and fixed:

1. **Unsanitized tessellation levels in the synthesized control stage.**
   The factor block was read straight from the app's factor buffer, optionally
   scaled, and pushed through `Log2`/`Ceil`/`Exp2` for the pow2 partition and
   then stored to the factor ring. Negative, NaN and infinite values were never
   filtered, the pow2 rounding ran on the raw value (so `Log2` of a negative or
   NaN factor), and inner levels were neither sanitized nor gated by whether the
   outer levels were usable at all.
   RADV's tessellation-level lowering discards a patch only when an *outer*
   level is `<= 0` or NaN (an unordered `0 >= outer` vote) and explicitly leaves
   inner levels alone; the levels are otherwise written to the factor ring
   unchanged. A NaN or negative inner level, or a NaN produced by the pow2
   rounding, therefore reaches the GFX11 tessellator, which can stall the
   primitive pipeline instead of discarding the patch.
   Fixed in `src/nmplugin/nvmtl_tess_synth.h`: every level is clamped to the
   device maximum with an ordered compare, tested for ordered positivity
   (`x > 0`, false for NaN, `-Inf` and `<= 0`), substituted with `1.0` when
   unusable, pow2-rounded up with a floor of `1.0`, and every stored level is
   gated by an "all outer levels usable" mask — an unusable patch writes zero
   outer levels, which is the discard condition RADV and the hardware already
   honour. The inner-level fallback is `1.0`, the tessellator minimum, so a
   patch with good outer levels and a bad inner level still draws something
   defined. `maxTessellationFactor` is also clamped NaN-safely (see item 5).

2. **Per-patch factor offsets indexed by draw order instead of patch id.**
   When the app binds a patch index buffer, the synthesized stage loads the real
   patch id from `patchIndexBuffer[position]` and uses it for control-point
   indexing and for the `patch_id` the evaluation stage sees. The per-patch
   factor address, however, was computed from `position`. With a remapping patch
   index buffer that reads the wrong patch's factors — and can read past the end
   of the factor buffer, which is defect 3. Fixed to use the loaded patch id, so
   factor addressing, control-point addressing and `patch_id` agree.

3. **No bounds validation before a patch draw.**
   `nvmtlPatches:` only checked that each buffer offset was inside its buffer and
   correctly aligned. Nothing checked that the draw's patch range actually fit:
   the factor buffer for `(start + count)` patches and for the per-instance
   stride, the patch index buffer, the control-point index buffer, or the
   16-byte indirect argument struct. The synthesized stage reads all of these
   through raw physical-storage-buffer addresses, so an out-of-range draw is a
   GPUVM fault or a wave parked on a missing page — which matches the observed
   "wave never retires, witness never arrives" signature far better than a
   shader arithmetic bug alone.
   Fixed with `src/nmplugin/nvmtl_tess_draw.h`
   (`nvmtl_tess_draw_bounds_check`), called from `nvmtlPatches:` before
   anything is encoded. It is overflow-safe, reports which buffer is short and
   how many bytes the draw needed, and refuses the draw instead of submitting
   it. Indirect draws can only be checked for the argument struct, because their
   counts live in GPU memory; those are left to the GPU's own robustness.

4. **`instanceCount == 0` became one instance.**
   `nvmtl_vk_cmd_draw_patches` encoded `instances ? instances : 1`, so a Metal
   draw with zero instances became a one-instance draw. With per-instance
   factors that reads a factor slot the app never wrote — the same
   out-of-range-read class as defect 3. Fixed: a direct patch draw with zero
   patches or zero instances is not encoded at all, and the shadow/capture
   record now stores the real counts instead of a substituted `1`.

5. **NaN-unsafe `maxTessellationFactor` clamp.**
   `NVMTLDevice.m` clamped with `if (mf > 64) ... if (mf < 1)`, both of which are
   false for NaN, so a NaN limit propagated into the synthesized stage. Fixed
   with ordered comparisons (`!(mf <= 64.0f)`, `!(mf >= 1.0f)`).

6. **Compute-side factor source.** The OpenSubdiv compute pass writes factors
   under a `globalId < patchCount` guard, so slots beyond the patch count stay
   unwritten, and its inputs can legitimately produce NaN or negative factors.
   Nothing on the compute side is wrong, but it means the control stage must
   assume arbitrary factor values — which is why defect 1 is a real fix rather
   than defensive noise.

The synthesis block moved out of `nvmtl_vk.c` into `nvmtl_tess_synth.h` so the
offline test can compile and inspect it directly; `nvmtl_vk.c` includes it and
keeps no copy. `nvk_pipeline` now records the factor size, step function,
control-point index width and pulled vertex-buffer list so the draw path can
validate ranges without re-deriving them.

### Tier 2 — RADV GFX11 tessellation and PhxBringup

Read-only audit, no defect found:

- Tessellation ring sizing and register programming in RADV's GFX11 path
  (attribute ring 768 KiB, offchip tessellation 1,572,864 B, factor ring
  36,864 B, `VGT_LS_HS_CONFIG.NUM_PATCHES = 12`,
  `GE_CNTL.PRIM_GRP_SIZE = 12`, `IA_MULTI_VGT_PARAM.PRIMGROUP_SIZE = 11`)
  match upstream and are self-consistent for the patch sizes in play.
- The Darwin winsys path is upstream-shaped: the kernel interface requires
  `bo_list_handle == 0`, the userspace ignores `AMDGPU_CHUNK_ID_BO_HANDLES`, and
  submits through `ac_drm_cs_submit_raw2(..., 0, ...)` accordingly. No
  mismatch between what the winsys sends and what the kext expects.
- The PhxBringup v2 kext contains no tessellation-specific register writes
  (`VGT_TF*`, `SPI_ATTRIBUTE*` and the related offsets have no matches), so it
  neither sets up nor breaks the tessellation path; it only detects the hang
  and trips `killWaves`, which is what the log shows.

Conclusion: no Mesa/RADV and no PhxBringup change is warranted by this incident.
The driver-side defects in Tier 1 are sufficient to explain a stuck ring.

### Tier 3 — the 16:16:04 warnings, ruled in or out

- **Dummy storage texture for pixel format 71.** The app asked for ShaderWrite
  on a format NVK cannot expose as a storage image; the driver substitutes a
  1x1 RGBA8 texture, zeroed and transitioned to GENERAL at init, and the shader
  bounds-checks its writes. This is a correctness caveat (writes are dropped),
  not a hang: the substituted image is always resident and always in a legal
  layout. Ruled out as the hang cause, left as-is.
- **`G12 a second pipeline was bound inside one encoder`.** A log line plus a
  compatibility check; the encoder restarts the pipeline with per-draw dynamic
  topology (including `PATCH_LIST`) and `primitiveRestartEnable` false. Ruled
  out.
- **Compute wave-size pin.** `RADV_PERFTEST` carries `cswave32`, the
  pin is applied through `nvmtl_wave_pin` with `REQUIRE_FULL_SUBGROUPS`, and
  the dispatch PC byte count is 48. Unchanged by this work and untouched by the
  incident workload's tessellation path (which is graphics, not compute). Ruled
  out.
- **Deferred pipeline destruction (`psofree`).** Frees happen only after the
  command buffers that used the pipelines have completed, which the log
  confirms. Ruled out.

### Tier 4 — fix, tests, docs

Delivered in this branch; see sections 3 and 4.

## 3. Changes

| File | Change |
| --- | --- |
| `src/nmplugin/nvmtl_tess_synth.h` | New. The synthesized VS/TCS builder and TESE rewriter, moved out of `nvmtl_vk.c`. Factor sanitization, patch-id factor addressing, NaN-safe maximum. |
| `src/nmplugin/nvmtl_tess_draw.h` | New. Pure-C direct-draw predicate and patch-draw bounds check shared by the driver and the tests. |
| `src/nmplugin/nvmtl_vk.c` | Includes the two headers, drops the inline copy, records tessellation pipeline facts, refuses zero-patch/zero-instance direct draws, and no longer substitutes one instance. |
| `src/nmplugin/nvmtl_vk.h` | `nvk_pipeline` carries `tess_fsz`, `tess_stepfn`, `tess_cpidx`, `tess_nvb`, `tess_vb[]`. |
| `src/nmplugin/NVMTLObjects.m` | Validates the factor, patch-index, control-point-index and indirect ranges of every patch draw before encoding it; shadow/capture records real counts. |
| `src/nmplugin/NVMTLDevice.m` | NaN-safe `maxTessellationFactor` clamp. |
| `tests/test_nmplugin_tess_synth.c` | New MIT-licensed offline test: a small SPIR-V assembler plus a synthetic evaluation-shader builder, checking the TESE rewrite and the structural properties of the generated control stage, and the draw bounds checker. |
| `tests/test_nmplugin_tess_wiring.py` | New. Proves the driver actually uses the shared headers, that the old patterns are gone, and that no process-name blocklist or CPU fallback was introduced. |
| `Makefile` | Builds and runs both new tests. |

No process-name special case, no CPU fallback, no per-app blocklist: the fix is
in the shared GPU path and applies to every Metal app that tessellates.

## 4. Offline verification

All builds and tests ran with `nice -n 15` and at most `-j2`, so the 120 Hz
`WindowServer` frame budget was not starved.

- `make test-nmplugin-tess-synth` — 84 checks, 0 failures, under
  `-fsanitize=address,undefined -fno-sanitize-recover=all -Wall -Wextra -Werror`.
- `make test-nmplugin-tess-wiring` — 5 tests, OK.
- The generated modules were assembled to SPIR-V and validated with
  `spirv-val --target-env vulkan1.3`: the rewritten evaluation stage, the
  synthesized control stage and the synthesized vertex stage are all valid.
- `make check-nmplugin-compile` — exit 0, no new warning mentioning the new
  headers (the pre-existing warning count is unchanged).
- Offline bundle build with `OUT`/`DRIVER_OUT` redirected to a scratch
  directory — exit 0, same warning count as the documented baseline, produces a
  staged `NVMTLDriver.new` that was **not** signed, swapped or installed.
- Adjacent suites re-run green: `test-nmplugin-desc-array` (2423 checks),
  `test-nmplugin-render-pass-integrity` (13), `test-nmplugin-vertex-amplification`,
  `test-nmplugin-cache-integrity` (1708 checks), `test-nmplugin-cache-wiring`,
  `test-nmplugin-device-loss`, `test-nmplugin-surface-epoch`,
  `test-nmplugin-release-logging`.
- Two suites fail on this branch **and on unmodified `origin/main`**, so they are
  pre-existing and unrelated: `test-nmplugin-wave-size`
  (`test_variant_creation_pins_and_falls_back` expects one `nvmtl_wave_pin(`
  call site, the source has two) and `test-nmplugin-app-profile-wiring`
  (`test_every_shader_cache_key_carries_the_profile` expects two profile tags in
  `NVMTLLibraryLoad.m`, the source has three). Both were re-run against
  `git show origin/main:src/nmplugin/...` to confirm.
- Privacy audit: 0 violations, and the new files contain no captured shader
  text, no cache paths, no local usernames and no application-internal symbol
  names. Every fixture is freshly authored synthetic code.

## 5. What is left

- The fix lives in `NVMTLDriver.bundle`, so acceptance needs a staged rebuild of
  that bundle (stage, sign, validate, `renamex_np(RENAME_SWAP)`, regenerate
  `NMTrustList.kext`, rebuild AuxKC) — all of which requires explicit owner
  approval and was deliberately not done here.
- No Mesa/RADV or PhxBringup rebuild is needed for this incident.
- **No live GPU validation has been performed.** Whether the patched driver
  keeps the 780M alive on this workload can only be answered by an
  owner-approved staging run; until then the claim is offline-only.
- If that run still hangs, the next offline step is to log the exact factor
  values and the resolved buffer ranges of the first patch draw, and to compare
  the emitted draw against the ring contents PhxBringup dumps on `killWaves`.
