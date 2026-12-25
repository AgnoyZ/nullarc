# Item 285 — explicit AIR/NIR `air.arg_unused` graphics buffer slots across the Private G2 path

- **Status:** offline implementation and tests. No live deployment, no GPU probe, no hardware acceptance
  claim, no kext/driver/EFI/NVRAM/sysctl changes.
- **Frozen gates:** `NVMTL_RENDER_G2_PRIVATE_BUF` stays default-OFF exact-`"1"`,
  `NVMTL_AIR_COMPILER_GFX_TEX_EXT` stays default-OFF exact-`"1"`, 4x MSAA stays fail-closed, P3 stays
  disabled for G2, `kKextBuild` stays `36`, and native-write refusal is unchanged.

## Contract

Apple's Metal AIR compiler marks some entry-point buffer arguments `!"air.arg_unused"` while the
Graphics ABI v2 compiled layout still counts them as dense buffer slots. Item 285 treats that explicit
metadata as bounded per-stage liveness:

- **Parse:** `nvmtl_air_nir_parse_graphics_bindings()` records dense-slot bits in
  `nvmtl_air_nir_gfx_binding_map.buffer_unused_mask`; the new
  `nvmtl_air_nir_parse_graphics_buffer_usage()` exposes the same buffer-slot usage without compiled-layout
  counts so the G2 capture can precompute liveness. Only an explicit, well-formed bare
  `!"air.arg_unused"` metadata key on an `air.buffer`/`air.indirect_*` (or live `array_ref`) buffer
  argument marks a slot unused. Texture/sampler unused metadata never sets a buffer bit. Missing,
  malformed, duplicated, or value-ambiguous usage metadata fails closed as **live** (bit stays 0), as do
  missing graphics stage metadata and unknown shapes.
- **Compiled layout:** the mask is copied into
  `nvmtl_g1_runtime_compiled_shader.buffer_unused_mask` on both the G1/direct loader path and the G2
  FC-direct path. G2 rejects a mask with bits beyond the declared dense slots. Synthetic hook shaders
  without a binding map have no unused bits (legacy dense identity, all live).
- **Capture:** `nvmtl_g2_runtime_capture_set_pipeline()` parses per-stage buffer usage once and stores
  bounded `vs/ps_live_metal_mask` + `*_usage_valid` on the captured pipeline. Native buffers are tagged
  with their origin (attachment/IBO/texture always-live vs VS/PS buffer slot).
- **Validation:** explicit unused declared slots are skipped for binding presence and Private mirror
  validation (no refusal, no DESYNC latch, no side effect). Unused BDA slots receive a safe aligned
  placeholder from a validated live buffer slot or a validated attachment target; a bound invalid
  Private mirror's VA is never emitted. Live slots keep the full Item 284 16-byte alignment,
  canonical-48-bit, non-overflowing range and declared-size/bounds validation, including vertex-descriptor
  and index-buffer liveness. Capture-time usage and strict compiled usage are cross-checked before emit;
  any disagreement fails closed. Vertex-descriptor compact-slot union and legacy slot-0 stride checks
  ignore unused shader args but never ignore vertex-descriptor attribute slots.
- **Commit acquisition:** `nvmtl_g2_runtime_capture_native_buf_count/at()` (used by the G2 single-pass
  commit bridge in `nvmtl_vk.c`, the multipass capture, and chain coherence checks) only reports native
  buffers that are always-live origins or referenced by a draw's live buffer slots (plus vertex-descriptor
  attribute slots). Explicit unused declared slots and undeclared extra bound slots are not acquired, so
  they cannot trigger Private mirror refresh/fence/native-read reference acquisition or block commit.
  When usage metadata is absent/malformed/ambiguous the stage fails closed as live and all bound slots
  stay in the acquisition list.

## Offline verification

- `tests/test_air_nir_loader.c`: explicit unused declared slots, live slots, unused texture/sampler
  separation, duplicate/value-ambiguous/malformed usage fail-closed-as-live, and missing-metadata usage
  API refusal.
- `tests/test_native_render_g2_runtime.c`: unused declared slot unbound commits with safe fallback BDA;
  unused declared slot bound to an invalid Private mirror commits with no DESYNC/refresh/fence/native ref
  and never emits the invalid VA; live missing slots fail closed with slot/mask diagnostics; live
  invalid Private slots still latch DESYNC under Item 284; capture acquisition list keeps attachments and
  live slots but excludes unused declared and undeclared extra bound buffers; absent and ambiguous
  metadata fail closed as live.
- No GPU/Metal hardware execution and no live-state writes were performed.
