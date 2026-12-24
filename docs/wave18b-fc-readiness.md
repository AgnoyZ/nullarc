# Wave 18B — Function Constants Graduation Readiness (Item 272, Track C / W18B-NM3)

- **Status:** Offline hardening complete. **NO-GO for default-ON** in Wave 18B; `NVMTL_AIR_COMPILER_FC` remains
  exact-`"1"` opt-in and **default-OFF**.
- **Scope:** Pure userland `NVMTLDriver.bundle` / loader / probe / tests. `kKextBuild=36` unchanged, Wave32
  compute interlock unchanged, zero kext/EFI/AuxKC/NVRAM edits, zero live GPU runs.
- **Related:** `/Users/Shared/nullarc-wave18b-audit-20261224/WAVE18B-READONLY-AUDIT.md` §1.5 (read-only audit),
  `docs/wave17-nm2-g2-coverage-matrix.md`, `docs/STAGE3-AIR-NIR-PHASE18.md`.

## 1. Gate Contract (Frozen for Wave 18B)

`NVMTL_AIR_COMPILER_FC` stays an exact-`"1"` opt-in. No default flip is claimed or prepared in this wave.

| `NVMTL_AIR_COMPILER_PHASE15` | `NVMTL_AIR_COMPILER_FC` | Loader / G2 (`nvmtl_air_nir_fc_selected`) | G1 mirror (`nvmtl_g1_runtime_fc_optin_enabled`) |
|---|---|---|---|
| unset | unset | 0 | 0 |
| `"1"` | unset | 1 | 1 |
| `"1"` | `"0"` | **0** (strict fail-closed override) | **0** (strict fail-closed override) |
| `"1"` | `"1"` | 1 | 1 |
| unset | `"1"` | 1 | 1 |
| unset | `"true"` | 0 (not exact `"1"`) | 0 |
| `"0"` | `"1"` | 1 (granular `"1"` wins) | 1 |

**G1/G2 gate parity:** `nvmtl_g1_runtime_fc_optin_enabled()` in
`src/nmplugin/nvmtl_native_render_g1_runtime.c` now delegates directly to
`nvmtl_air_nir_fc_selected()` in `src/nmplugin/nvmtl_air_nir_loader.c`. Before Wave 18B the G1 mirror accepted
`PHASE15=1` even when `FC=0` was set; both paths now share identical `PHASE15=1 FC=0` fail-closed semantics.
`NVMTLObjects.m` still calls `nvmtl_air_nir_fc_enabled()` for G2 pipeline FC specs; the G1 wrapper and the G2
hand-off now agree on every `(PHASE15, FC)` combination.

## 2. Verified Offline FC Matrix

All entries below are CPU-only (ASan/UBSan C unit suites and offline AIR→NIR→ACO compiles through the installed
`libnullarc_air_nir.dylib`; no Metal device, no GPU submission, no `--live`).

| Area | Fixture / test | Verified behavior |
|---|---|---|
| Scalar & vector FCs (VS) | `tests/fixtures/stage3_air/phase18_gfx_vs_fc_types.ll` | `bool`, `int32`, `uint32`, `float`, `half`, `float2`, `float4` (indices 0..6) all specialize; typed `--fc-metal` and string `--fc-spec` produce identical ISA; distinct values produce distinct ISA |
| Scalar & vector FCs (PS) | `tests/fixtures/stage3_air/phase18_gfx_ps_fc_types.ll` | Same seven types across the fragment stage, both G2 (`--g2`) and legacy Graphics ABI v2 paths |
| Multi-FC module | `tests/fixtures/stage3_air/phase18_gfx_ps_fc_multi.ll` | Two required (`bool`, `float`) + two optional (`int32`, `float4`); partial specialization compiles, omitted optional constants fold deterministically |
| `air.is_function_constant_defined` | `tests/fixtures/stage3_air/phase18_gfx_ps_fc_defined.ll` | Required defined=true vs defined=false (fail-closed); optional defined=true (explicit value, including `0`) vs defined=false (omitted → deterministic zero/false); distinct ISA per branch |
| Compute-stage FC path | `tests/fixtures/stage3_air/phase18_compute_fc_types.ll`, `phase14_funcconst_fold.ll` | Seven-type compute kernel compiles with `FC=1` / `PHASE15=1`, `layout_valid=1`, `ib_checks_ok=1`; `FC=0` overrides `PHASE15=1` pre-dlopen (`rc=-6`, `dlopen_ok=0`) |
| ISA cache-key distinctness | `tests/test_air_nir_loader.c` (`test_wave18b_fc_cache_key_distinctness`), `tests/test_wave18b_fc_hardening.py` | `airc_spec_digest` distinct for different FC values, types (same raw bytes), byte sizes, index sets and counts; identical for identical specs in any input order; distinct cache entries on disk for distinct FC values |
| Unsupported FC types | `phase18_fc_unsupported_{double,struct,array,matrix}.ll`, `phase18_compute_fc_unsupported_double.ll` | Explicit fail-closed refusal before dlopen with deterministic diagnostics (see §3) |
| G1/G2 gate parity | `tests/test_wave18a_fc_handoff.m`, `tests/test_wave18b_fc_hardening.py`, `tests/test_air_nir_loader.c` | All nine `(PHASE15, FC)` combinations agree between G1 and G2 and match the frozen table above |
| Probe scene | `tools/metal_wave17_coverage_probe.m` (`fc_matrix`) | Opt-in `--scene fc_matrix` only (not in the 10 default scenes or `--scene all`); CPU self-test and source validation pass offline |

## 3. Explicit Fail-Closed Boundaries

The loader rejects unsupported function-constant declarations **before dlopen** with deterministic single-line
diagnostics (compute and graphics paths alike, once FC is opted in):

- **Unsupported FC types** — `double`, `struct.*`, arrays (`float[4]`), matrices (`float2x2`), and vector
  64-bit types (`long2`) are refused with
  `AIR function constant type '<type>' is not supported at runtime (fail closed)`.
  Supported FC type names are scalar/vector `bool`/`boolean`/`char`/`uchar`/`short`/`ushort`/`int`/`uint`/`half`/
  `float` (1..4 components) and scalar `long`/`ulong`. Before Wave 18B, an optional struct FC without a
  specialization silently compiled and a double FC surfaced as a generic `compile_failure`; both now fail
  closed as `unsupported_fallbacks` (`rc=-6`, `dlopen_ok=0`).
- **Malformed metadata** — a `!air.function_constants` reference to a missing metadata node fails closed with
  `AIR function constant metadata node !N is missing (fail closed)`.
- **Metal marshaling** — `MTLDataTypeStruct` (1), `MTLDataTypeArray` (2), matrix types (7..15),
  `MTLDataTypeTexture` (58), `MTLDataTypeBFloat*` (121..124) and any other unmapped MTLDataType fail closed in
  `nvmtl_air_nir_fc_marshal_metal()` with `FC marshal: unsupported Metal MTLDataType (fail closed)`.
- **Required vs optional** — an unspecialized required FC fails closed on load or on
  `air.is_function_constant_defined` (`function constant '...' is required but not specialized`); an
  unspecialized optional FC folds deterministically to zero/false and reports defined=false.
- **`air.static_init` alias shape** — only straight-line `load`/`store` pairs from a declared
  `!air.function_constants` global (max 64 SSA values) are resolved; other initializer shapes leave the
  destination as a non-FC constant (correctness risk for optional, fail-closed for required) and are not
  graduated in this wave.
- **Default path** — without `NVMTL_AIR_COMPILER_FC=1` (or `PHASE15=1` without `FC=0`), any module carrying FC
  metadata or FC spec input is refused pre-dlopen with the existing
  `AIR function constants ... are not supported at runtime (fail closed)` message and `dlopen_ok=0`.

## 4. Graduation Criteria for a Future Wave

Wave 18B is **NO-GO** for default-ON because only one live FC scene (single bool, graphics) exists and the
following gaps remain. A future wave may propose graduation only when **all** of the following are true:

1. **Live FC matrix on the 780M** — owner-gated `tools/metal_wave17_coverage_probe.m --live --scene fc_matrix`
   with `NVMTL_RENDER_BACKEND=native`, `NVMTL_RENDER_ALLOW_PROC=metal_wave17_coverage_probe`,
   `NVMTL_RENDER_G2=1`, `NVMTL_AIR_GRAPHICS_COMPILER=nir`, `NVMTL_AIR_COMPILER_FC=1` (plus
   `NVMTL_RENDER_SHADOW_DIFF=1` where supported) reports `variant0_exact=4096/4096`,
   `variant1_exact=4096/4096`, `gpu_calls=1`, `g2_native_draws>0`, zero RADV fallbacks and zero GPU faults.
   This exercises bool+int32 (VS), float+float4 (PS), and `is_function_constant_defined` defined/omitted.
2. **Existing live FC baseline preserved** — `fc_shader` remains 4096/4096 for both bool specializations and
   all Wave 18A C1a–C7 / 32-run 64 GATE_OK checks stay unchanged with 0 faults and WindowServer PID stable.
3. **Real-app shadow-diff with FC candidate** — owner-gated shadow-diff on a real app using FC shaders shows
   bit-exact parity (or documented, accepted diffs) before any default flip.
4. **Cache-key live evidence** — distinct FC values and index sets hit distinct ISA cache entries and repeated
   compiles hit warm entries byte-for-byte; no cross-specialization cache contamination.
5. **Gap closure or documented fail-closed** — struct/double/array/matrix FC and non-straight-line
   `air.static_init` shapes are either implemented with the same offline matrix + live evidence, or explicitly
   rejected fail-closed with the deterministic diagnostics in §3 (already true for the offline paths).
6. **Gate parity and telemetry parity** — G1/G2 gate parity (§1) and all 13 G2 fallback buckets + refusal
   logging (`NVMTL_RENDER_G2_LOG=1`) remain intact; `kKextBuild=36` and the Wave32 compute interlock are
   unchanged.
7. **Full offline CI + privacy audit** — `make test` equivalents for all FC/loader/probe suites and
   `.github/scripts/privacy_audit.py --diff origin/main` pass with zero violations.

Flipping default-ON is a **separate wave** and requires owner approval plus a live acceptance stage. It must
remain localized to `nvmtl_air_nir_fc_selected()` (and the `NVMTLObjects.m` stage3 FC opt-in), with the exact
`FC=0` kill-switch preserved.

## 5. Future Owner-Gated Live Run (Reference Only — NOT Run in Wave 18B)

```sh
# Bundle-only candidate (no dylib rebuild; air_nir_frontend.c untouched in Wave 18B).
# Stage/sign/swap per AGENTS.md (renamex_np RENAME_SWAP + NMTrustList.kext regen), then:
env NVMTL_RENDER_BACKEND=native \
    NVMTL_RENDER_ALLOW_PROC=metal_wave17_coverage_probe \
    NVMTL_RENDER_G2=1 NVMTL_AIR_GRAPHICS_COMPILER=nir \
    NVMTL_AIR_COMPILER_FC=1 NVMTL_RENDER_G2_LOG=1 \
    metal_wave17_coverage_probe --live --i-understand-live-gpu --scene fc_matrix
```

Offline-only validation (safe for CI/workers; `gpu_calls=0`):

```sh
metal_wave17_coverage_probe --self-test
metal_wave17_coverage_probe --validate-source
metal_wave17_coverage_probe --dry-run --scene fc_matrix
```

## 6. Wave 18B File Touch Summary

- `src/nmplugin/nvmtl_native_render_g1_runtime.c` — G1 FC gate delegates to `nvmtl_air_nir_fc_selected()`.
- `src/nmplugin/nvmtl_air_nir_loader.c` / `.h` — pre-dlopen unsupported FC type guard + deterministic
  diagnostics; header contract comment updated. `tools/stage3_air_nir_poc/air_nir_frontend.c` was **not**
  modified (no dylib rebuild required; Wave 18B stays a bundle-only swap).
- `tools/metal_wave17_coverage_probe.m` — opt-in `fc_matrix` scene only; the 10 default scenes are unchanged.
- `tests/fixtures/stage3_air/phase18_*fc*.ll` — new FC matrix / unsupported-type fixtures.
- `tests/test_air_nir_loader.c`, `tests/test_wave18a_fc_handoff.m`, `tests/test_wave18b_fc_hardening.py`,
  `tests/test_stage3_phase15_loader_unblock.py`, `tests/test_stage3_phase18_graphics.py`,
  `tests/test_wave17_nm2_g2_coverage.py`, `tests/test_wave17_integration_wiring.py`,
  `tests/test_build_release_bundle.py` — offline FC matrix, gate parity, cache-key distinctness and contract
  coverage.
