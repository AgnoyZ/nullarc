# Wave 18B W18B-NM1 — Multipass G0 Clear-Prefix Closure, Per-Draw Set-0 Table & MP Refusal Log (Item 272)

Track A of the Wave 18B 3-track parallel plan. 100% offline: no live GPU runs, no
kext/EFI/AuxKC/NVRAM mutations, `kKextBuild` stays `36`, `FC` and `GFX_TEX_EXT` stay
exact-`"1"` default-OFF. This note records the design and contract; ASan/UBSan C
suites and `tests/test_wave18b_multipass_clear.py` enforce the details below.

## Scope

Make same-CB multi-pass G2 command buffers whose passes use `MTLLoadActionClear`
(which emit standalone G0 color-clear prefix IBs) validate and submit cleanly,
closing the Wave 18A blocker for `compare_sampler_shadow` and `gfx_tex_ext_formats`,
and provide the per-draw Set-0 table + multipass refusal diagnostics Track B needs.

## G0 color-clear prefix BARYC

`nvmtl_pm4_gfx11_render.c`'s shared GFX11 cold-state preamble now emits
`SPI_BARYC_CNTL = 0x00020000u` (`POS_FLOAT_LOCATION=SAMPLE`) instead of `0x0`.
This matches the G1/G2/multipass invariant, so every G0 clear-prefix draw observes the
required value at draw time. The G0 validator (`nvmtl_pm4_gfx11_render_validate_ib`)
does not inspect BARYC, and all G0/G0.5/G1/G2 offline suites still pass.

## G2 multi-pass validator segmentation

`nvmtl_g2_validate_multipass_ib` splits the unified IB at every `PKT3_CONTEXT_CONTROL`.
Each segment is classified:

- A **G2 pass segment** validates with `nvmtl_g2_validate_ib_ex` and must contain at
  least one draw; only G2 pass segments count against `expected_passes`.
- A **G0 color-clear prefix segment** validates strictly with
  `nvmtl_pm4_gfx11_render_validate_ib` and must contain exactly one clear draw.
- A segment carrying G2-only state (`SPI_TMPRING_SIZE`) that fails the G2 validator is
  never reclassified as a clear prefix — it fails closed.

Every G2 pass may be preceded by `0..NVMTL_G2_MAX_CLEAR_PREFIXES_PER_PASS` (4, for
MRT0–3) clear prefixes. The IB must end with a G2 pass (no trailing clear), the G2 pass
count must equal `expected_passes`, and every consecutive G2 pass pair requires the
inter-pass PWS ACQUIRE_MEM TCP/GL1/GL2 invalidation + `DB_DEPTH_CONTROL=0` cold reset.
The validator also enforces the GFX11 sample-location invariant at every draw: the
effective `SPI_BARYC_CNTL` at a clear-prefix or G2 draw must be `0x00020000`.

The per-pass multipass walk (`nvmtl_mp_validate_ib`, invariant 5) already required the
effective BARYC at every draw; with the preamble fix it now passes across clear-prefix
draws plus G2 draws. `nvmtl_mp_validate_ib` remains fail-closed on any unexpected
packet, missing barrier, bad BARYC, or excess prefix.

## Depth-RT dependency tracking

`nvmtl_mp_encode_and_submit`'s pre-flight `written_rts` now records `su.depth_va` and
`su.stencil_va` (G2 surface usage) alongside color-RT VAs. A prior-depth → sampled-depth
edge (`samples_prior_rt` / `rt_to_texture_edge`) is therefore counted accurately for
compare/tex_ext scenes. The inter-pass TCP/GL1/GL2 barrier invalidations remain
unconditional.

## Per-draw PS Set-0 descriptor table

Shared contract (`nvmtl_native_render_g2.h`):

```c
#define NVMTL_G2_DRAW_HAS_PS_DESC_TABLE 1
/* nvmtl_g2_draw_t */
uint64_t ps_desc_table_va;    /* 0 => inherit pass->set0_table_va */
uint32_t ps_desc_table_dirty; /* 1 => force SET_SH_REG re-emit */
```

The G2 draw loop tracks `cur_ps_desc_table_va` (initialized from
`pass->set0_table_va`). For each draw, `want_va` is the per-draw override or the
pass-level table. When `ps_desc_table_dirty` is set or `want_va != cur_ps_desc_table_va`,
the emitter validates `want_va` (non-zero, 64B-aligned, high-window
`NVMTL_PM4_DESC_PTR_HIGH`; fail closed otherwise) and emits a `SET_SH_REG` for the PS
descriptor-table SGPR pair at `SPI_SHADER_USER_DATA_PS_0 + off` (`off = 2 * ps_nb`, the
Set-0 slot after the PS buffer BDAs). The classifier rejects misaligned/zero per-draw
table VAs, and the IB validator rejects a zero trailing PS user-data SGPR pair. (Wave 18B
integration refinement: the raw IB validator does not enforce 64B alignment on that trailing
pair because a non-textured PS's trailing pair is its last buffer BDA, which is valid at 4B
alignment; 64B table alignment stays fail-closed in the metadata-aware classifier and
emitter.)

Zero-initialized fields preserve pass-level behavior for all existing callers.

## Multipass refusal log

`mp_fail` records the exact TLS fallback mask in
`nvmtl_mp_last_fail_mask()` (cleared at multipass entry and success) and, when
`NVMTL_RENDER_G2_LOG` is exact `"1"`, emits:

```
nvmtl-g2: mp-refuse mp_mask=0x%llx pass=%u reason=%s
```

`pass=` is the current pass index (0 outside pass loops). `NVMTL_MP_HAS_LAST_FAIL_MASK 1`
marks the shared contract for Track B's commit-site attribution.

## Tests

- `tests/test_native_render_multipass.c`: 3-pass clear-prefix chain (mirrors
  `compare_sampler_shadow`), multi-RT (MRT0–3) 4-prefix pass, negative tests (bad BARYC
  in a clear prefix, malformed clear prefix, stray preamble, wrong pass count, excess
  prefix), tiled-depth `SW_64KB_Z_X` T# + `written_rts` depth-RT edge, and the
  `NVMTL_RENDER_G2_LOG=1` refusal-log/fail-mask contract.
- `tests/test_native_render_g2.c`: 7-draw per-draw `ps_desc_table_va` switching (mirrors
  `gfx_tex_ext_formats` Pass C), dirty re-emit, pass-level inheritance, and
  classifier/validator rejection of misaligned/zero table VAs.
- `tests/test_wave18b_multipass_clear.py`: static/contract checks across the modified
  sources, tests, doc, `kKextBuild == 36`, and privacy.

All offline tests run under ASan/UBSan; zero GPU submissions and zero live probes.
