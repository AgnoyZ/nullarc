# Native Metal & Full-Repository Offline CI Matrix (Item 193 / P9-3)

**Status:** All PR #136–#149 offline suites are wired into the unified offline CI
runner (`tools/nullarc_offline_ci.py`) and the standalone `make test-native-all`
sweep. Every check executes strictly on CPU with zero GPU/IOKit submissions and
zero live-system mutations.

> **Offline vs. Hardware Boundary:** `tools/nullarc_offline_ci.py`,
> `make test-native-all`, and `tools/nullarc_health_check.py` never submit GPU
> work, never load a live kext, and never mutate `/System`, `/Library`, EFI,
> AuxKC, NVRAM, `NVMTLDriver.bundle`, or `nvrm610.conf`. Offline PASS results
> are regression evidence only and never authorize a live GPU/VCN hardware
> acceptance claim.

---

## 1. Running the Gates

```sh
# 1. Standalone Native Metal C11 sweep (sequential, nice -n 15, 34 targets)
nice -n 15 make -j2 test-native-all

# 2. Full unified offline CI (all 39 suites, nice -n 15, bounded --jobs 2)
nice -n 15 python3 -B tools/nullarc_offline_ci.py --jobs 2 \
    --json-out build/offline-ci-report.json \
    --markdown-out build/offline-ci-report.md

# 3. Focused group sweeps (repeatable; legacy groups remain valid)
nice -n 15 python3 -B tools/nullarc_offline_ci.py --group native-metal
nice -n 15 python3 -B tools/nullarc_offline_ci.py --group stage3-air-nir
nice -n 15 python3 -B tools/nullarc_offline_ci.py --group vcn
nice -n 15 python3 -B tools/nullarc_offline_ci.py --group winsys
nice -n 15 python3 -B tools/nullarc_offline_ci.py --group nmplugin-compile
nice -n 15 python3 -B tools/nullarc_offline_ci.py --group privacy

# 4. Single suite / inventory / dry-run (zero execution)
nice -n 15 python3 -B tools/nullarc_offline_ci.py --list
nice -n 15 python3 -B tools/nullarc_offline_ci.py --suite native-metal-icb-query
nice -n 15 python3 -B tools/nullarc_offline_ci.py --dry-run --jobs 2

# 5. Strictly read-only driver health diagnostic + privacy gate
nice -n 15 python3 -B tools/nullarc_health_check.py --strict
nice -n 15 python3 -B .github/scripts/privacy_audit.py
```

### Runner safety guarantees

- Every subprocess runs under `nice -n 15`; `--jobs` defaults to `2`.
- Ambient live-host `NVMTL_*`, `NMXVT`, `PHXVCNVT_REAL`, and `RADV_PERFTEST`
  variables are stripped from every child process (`build_sanitized_env`).
- `make`-based suites serialize on an internal lock so parallel `build/` object
  races cannot occur; pure Python suites run concurrently up to `--jobs`.
- On a per-suite timeout, the entire child process group is killed
  (`start_new_session=True` + `os.killpg`), so no orphaned compilers survive.
- The catalog is self-validated against live/mutating tokens
  (`--i-understand-live-gpu`, `kmutil`, `codesign --force`, `sysctl -w`).

---

## 2. Group Matrix (39 suites total)

A suite may belong to more than one group (`extra_groups`): its primary group
keeps legacy `--group` selections 100 % backward compatible, while new groups
provide focused sweeps (for example `compute-native-blit` is in both `compute`
and `native-metal`).

| Group | Suites | Scope |
|---|---:|---|
| `nmplugin` | 9 | Plugin compile check, Wave32 interlock, app-profile, tessellation, cache, descriptors, surface/render guards, Python guards |
| `nmplugin-compile` | 1 | Focused alias for `check-nmplugin-compile` |
| `native-metal` | 16 | All standalone Native Metal C11 suites: compute P0–P3, blit + blit engine, render G0/G0.5/G1/G2, multi-pass, render extensions, ISA cache, scratch/heap/sync, device/cmd-sched, argbuf/funcconst, ICB/query, core runtime |
| `render` | 7 | Native Render compile checks, G0/G0.5, G1 (plan/runtime/compositor/probe), G2, multi-pass, render extensions, display |
| `compute` | 7 | Native compute & blit compile checks, compute backend, blit, RADV ISA selftest, Stage 3 AIR→NIR phases |
| `stage3-air-nir` | 3 | Stage 3 AIR→NIR phase 1–11 Python suites, phase 12–13 (`texture2d_array`, `texture3d`/`texturecube`), C11 `test_air_nir_loader` ASan/UBSan suite |
| `vcn` | 3 | VCN 4.0.2 C++ suites (incl. PR #139 AV1/VP9 hardening), VideoToolbox offline suites, browser/bundle audits |
| `winsys` | 1 | RADV winsys compile check + context resilience / hang diagnostics (PR #137) |
| `security` | 5 | Security/hardening, nullarc-ctl/AI/display audit, release/bench/health-CI, Wave 6 staging dry-run, privacy audit |
| `privacy` | 1 | Focused alias for `.github/scripts/privacy_audit.py` |

---

## 3. Full Suite Catalog

| Suite | Primary Group | Extra Groups | Source PR / Item | Command (make) / Python entry |
|---|---|---|---|---|
| `nmplugin-compile` | `nmplugin` | `nmplugin-compile` | Item 176 / #135 | `make -j1 check-nmplugin-compile` |
| `nmplugin-wave-size` | `nmplugin` | — | #135 | `make -j1 test-nmplugin-wave-size` |
| `nmplugin-app-profile` | `nmplugin` | — | #135 | `make -j1 test-nmplugin-app-profile-wiring` |
| `nmplugin-tess-synth` | `nmplugin` | — | #135 | `make -j1 test-nmplugin-tess-synth` |
| `nmplugin-tess-wiring` | `nmplugin` | — | #135 | `make -j1 test-nmplugin-tess-wiring` |
| `nmplugin-cache` | `nmplugin` | — | #135 | `make -j1 test-nmplugin-cache-integrity test-nmplugin-cache-wiring` |
| `nmplugin-descriptors` | `nmplugin` | — | #135 | `make -j1 test-nmplugin-sampler-key … descriptor-mask` |
| `nmplugin-surface-and-render-guards` | `nmplugin` | — | #135 | `make -j1 test-nmplugin-surface-key … video-decode` |
| `nmplugin-py-guards` | `nmplugin` | — | #135/#137 | `tests/test_windowserver_opt.py` … `test_translator_pipeline.py` |
| `compute-compile-checks` | `compute` | `native-metal` | #135/#138/#145 | `make -j1 check-native-compute-compile check-native-compute-r3n check-native-blit-compile` |
| `compute-native-backend` | `compute` | `native-metal` | #135/#138 | `make -j1 test-native-compute-backend` (runs P0/P1/P2/P3) |
| `compute-native-blit` | `compute` | `native-metal` | #135/#145 | `make -j1 test-native-blit` (`test_native_blit` + `test_native_blit_engine`) |
| `compute-radv-isa-selftest` | `compute` | — | #135 | `make -j1 radv-isa-extract-selftest` |
| `compute-stage3-air-nir-offline` | `compute` | `stage3-air-nir` | #135 | Python phase 1–11 Stage 3 suites |
| `stage3-air-nir-phase12-13` | `stage3-air-nir` | `compute` | #133/#149 | `make -j1 check-stage3-air-nir-phase12 check-stage3-air-nir-phase13` |
| `stage3-air-nir-loader` | `stage3-air-nir` | — | #149 | `make -j1 build/tests/test_air_nir_loader` + ASan run |
| `native-metal-compute-p3` | `native-metal` | `compute` | #138 | `make -j1 test-native-compute-p3 test-metal-native-compute-p3-probe` |
| `native-metal-render-multipass` | `native-metal` | `render` | #140 | `make -j1 check-native-render-multipass-compile test-native-render-multipass` |
| `native-metal-isa-cache` | `native-metal` | — | #141 | `make -j1 test-native-isa-cache` |
| `native-metal-scratch-heap-sync` | `native-metal` | — | #142 | `make -j1 test-native-scratch-heap-sync` |
| `native-metal-device-cmdsched` | `native-metal` | — | #143 | `make -j1 test-native-device-cmdsched` |
| `native-metal-render-ext` | `native-metal` | `render` | #144 | `make -j1 check-native-render-ext-compile test-native-render-ext` |
| `native-metal-argbuf-funcconst` | `native-metal` | — | #146 | `make -j1 test-native-argbuf-funcconst` |
| `native-metal-icb-query` | `native-metal` | — | #147 | `make -j1 test-native-icb-query` |
| `native-metal-core-runtime` | `native-metal` | — | #148 | `make -j1 test-native-core-runtime` |
| `render-compile-checks` | `render` | `native-metal` | #135 | `make -j1 check-native-render-g0-compile … g2-runtime-compile` |
| `render-native-g0-g05` | `render` | `native-metal` | #135 | `make -j1 test-native-render-g0 test-native-render-g05` |
| `render-native-g1` | `render` | `native-metal` | #130/#135 | `make -j1 check-native-render-g1-* test-native-render-g1-* test-metal-native-render-g1-compositor-probe` |
| `render-native-g2` | `render` | `native-metal` | #129/#135 | `make -j1 test-native-render-g2 test-native-render-g2-probe test-native-render-g2-runtime test-metal-native-render-g2-probe` |
| `render-display-offline` | `render` | — | #135 | `make -j1 test-display` |
| `winsys-compile-and-resilience` | `winsys` | — | #137 | `make -j1 check-winsys-compile test-winsys-resilience-hang-diag` |
| `vcn-core-offline` | `vcn` | — | #135/#139 | `make -j1 test-vcn` (incl. `test_phx_av1_vp9_hardening`; per-suite timeout 600s) |
| `vcn-vt-offline` | `vcn` | — | #135 | `make -j1 test-vt` (per-suite timeout 900s) |
| `vcn-browser-and-bundle` | `vcn` | — | #135 | `tests/test_vcn_vt_takeover_audit.py`, `test_vcn_browser_hardening.py`, `test_vcn_video_plugin_bundle.py` |
| `security-hardening` | `security` | — | #135 | `make -j1 test-security test-hw-gen test-ctx-recovery test-smcphx` |
| `security-ctl-ai-audit` | `security` | — | #135 | `make -j1 test-nullarc-ctl test-ai test-sleep-display-audit` |
| `security-release-and-bench` | `security` | — | #135 | Release/compat/benchmark dashboard/health-CI Python suites |
| `security-wave6-staging` | `security` | — | #136 | `make -j1 test-wave6-staging` (`test_wave6_staging_checker.py` + `verify_wave6_staging.py --synthetic-fixture --dry-run --json`) |
| `privacy-audit` | `security` | `privacy` | #135 | `python3 -B .github/scripts/privacy_audit.py` |

---

## 4. `make test-native-all` Sweep (34 targets)

`make test-native-all` runs every standalone Native Metal C11 suite in
sequence with `nice -n 15 $(MAKE) -j1 <target>` so `build/` objects never race
and the 120 Hz desktop compositor is protected:

- **Compile checks (12):** `check-native-compute-compile`,
  `check-native-compute-r3n`, `check-native-blit-compile`,
  `check-native-render-g0-compile`, `check-native-render-g05-compile`,
  `check-native-render-g1-plan-compile`, `check-native-render-g1-runtime-compile`,
  `check-native-render-g1-compositor-compile`, `check-native-render-g2-compile`,
  `check-native-render-g2-runtime-compile`, `check-native-render-multipass-compile`,
  `check-native-render-ext-compile`
- **ASan/UBSan suites (22):** `test-native-compute-backend`,
  `test-native-compute-p3`, `test-metal-native-compute-p3-probe`,
  `test-native-blit`, `test-native-render-g0`, `test-native-render-g05`,
  `test-native-render-g1-plan`, `test-native-render-g1-runtime`,
  `test-native-render-g1-compositor`,
  `test-metal-native-render-g1-compositor-probe`, `test-native-render-g2`,
  `test-native-render-g2-probe`, `test-native-render-g2-runtime`,
  `test-metal-native-render-g2-probe`, `test-native-render-multipass`,
  `test-native-render-ext`, `test-native-isa-cache`,
  `test-native-scratch-heap-sync`, `test-native-device-cmdsched`,
  `test-native-argbuf-funcconst`, `test-native-icb-query`,
  `test-native-core-runtime`

---

## 5. Drift Fixed on `main` (`5a8ebac`)

| File | Root Cause | Invariant-Preserving Fix |
|---|---|---|
| `tests/test_stage3_phase5.py` | PR #138 added `nvmtl_native_compute_p3.c` to `check-native-compute-compile`, making it 9 translation units instead of 8; the test pinned the literal `"8 translation units"`. | Counts actual `-fsyntax-only` recipe lines (must be `>= 8`) and asserts the `@echo` summary declares that exact count (currently 9). |
| `tests/test_sip_and_gfxoff_soak.py` | `test_live_mock_soak_writes_csv_json_and_restores_gate` ran the soak harness with `--duration 1`; when preflight/arming straddles a wall-clock second boundary (common under `nice -n 15`), the sampling loop exits before the first row and `soak.csv` has only the header. | Widened the synthetic soak window to `--duration 5 --sample-sec 1`; all assertions (write ordering, CSV header columns, summary pass, entries delta, WS PID stability) are unchanged. |
| `tools/nullarc_offline_ci.py` | Timeouts on `make`-heavy suites (`test-vcn`, `test-vt`) left orphaned compilers and held stdout pipes open; `duration_s` also included internal `make` lock wait. | Per-suite timeouts (`vcn-core-offline` 600s, `vcn-vt-offline` 900s, `security-hardening` 420s), `Popen(start_new_session=True)` + process-group `SIGKILL` on timeout, and per-suite timing measured around actual execution. |

---

## 6. Recorded Verification (offline, `nice -n 15`, on `5a8ebac`)

| Gate | Result |
|---|---|
| `make -j2 test-native-all` | **PASS** — 34 / 34 targets, 0 GPU submissions |
| `python3 -B tools/nullarc_offline_ci.py --jobs 2` | **PASS** — 39 / 39 suites (`39` PASS, `0` FAIL, `0` TIMEOUT, `0` SKIPPED; 335.17s warm-cache) |
| `python3 -B tools/nullarc_health_check.py --strict --json` | **PASS** — 8 PASS / 0 WARN / 0 FAIL (strictly read-only) |
| `python3 -B .github/scripts/privacy_audit.py` | **PASS** — 0 violations across 1760 tracked files |
| `python3 -B -m unittest tests/test_nullarc_health_and_ci.py` | **PASS** — 17 / 17 tests |

Cold-build baseline observations (before this sync, on `5a8ebac`): `26` suites —
`22` PASS, `2` FAIL (`compute-stage3-air-nir-offline`, `security-hardening`),
`2` TIMEOUT (`vcn-core-offline`, `vcn-vt-offline`). After the drift fixes and
per-suite timeout updates above, the full catalog passes 39 / 39. Cold builds
of the VCN C++ / VideoToolbox dylibs take several minutes on the first run;
warm runs complete in ~5.5 minutes under `nice -n 15 --jobs 2`.

### Per-group warm-cache timings (final sweep)

| Suite | Group | Duration (s) |
|---|---|---:|
| `nmplugin-compile` … `nmplugin-py-guards` (9 suites) | `nmplugin` | 44.73 total |
| `compute-compile-checks` | `compute` | 1.41 |
| `compute-native-backend` | `compute` | 1.84 |
| `compute-native-blit` | `compute` | 2.14 |
| `compute-radv-isa-selftest` | `compute` | 0.10 |
| `compute-stage3-air-nir-offline` | `compute` / `stage3-air-nir` | 14.02 |
| `stage3-air-nir-phase12-13` | `stage3-air-nir` / `compute` | 1.30 |
| `stage3-air-nir-loader` | `stage3-air-nir` | 3.11 |
| `native-metal-compute-p3` | `native-metal` / `compute` | 3.10 |
| `native-metal-render-multipass` | `native-metal` / `render` | 0.41 |
| `native-metal-isa-cache` | `native-metal` | 0.24 |
| `native-metal-scratch-heap-sync` | `native-metal` | 0.21 |
| `native-metal-device-cmdsched` | `native-metal` | 0.48 |
| `native-metal-render-ext` | `native-metal` / `render` | 1.31 |
| `native-metal-argbuf-funcconst` | `native-metal` | 0.21 |
| `native-metal-icb-query` | `native-metal` | 0.22 |
| `native-metal-core-runtime` | `native-metal` | 0.24 |
| `render-compile-checks` | `render` / `native-metal` | 1.33 |
| `render-native-g0-g05` | `render` / `native-metal` | 0.44 |
| `render-native-g1` | `render` / `native-metal` | 2.36 |
| `render-native-g2` | `render` / `native-metal` | 4.10 |
| `render-display-offline` | `render` | 1.14 |
| `winsys-compile-and-resilience` | `winsys` | 6.20 |
| `vcn-core-offline` | `vcn` | 84.80 |
| `vcn-vt-offline` | `vcn` | 117.34 |
| `vcn-browser-and-bundle` | `vcn` | 43.28 |
| `security-hardening` | `security` | 48.34 |
| `security-ctl-ai-audit` | `security` | 9.15 |
| `security-release-and-bench` | `security` | 16.49 |
| `security-wave6-staging` | `security` | 1.12 |
| `privacy-audit` | `security` / `privacy` | 6.91 |

---

## 7. Related Documents

- [CI-OFFLINE-GATES.md](CI-OFFLINE-GATES.md) — GitHub Actions offline workflow
- [OFFLINE-CI-AND-HEALTH-GATE.md](OFFLINE-CI-AND-HEALTH-GATE.md) — CI runner & health tool design
- [NATIVE-METAL-CORE-RUNTIME.md](NATIVE-METAL-CORE-RUNTIME.md),
  [NATIVE-METAL-DEVICE-CMDSCHED.md](NATIVE-METAL-DEVICE-CMDSCHED.md),
  [NATIVE-METAL-ARGBUF-FUNCCONST.md](NATIVE-METAL-ARGBUF-FUNCCONST.md),
  [NATIVE-METAL-ICB-QUERY.md](NATIVE-METAL-ICB-QUERY.md),
  [NATIVE-METAL-BLIT-ENGINE.md](NATIVE-METAL-BLIT-ENGINE.md),
  [NATIVE-METAL-ISA-CACHE.md](NATIVE-METAL-ISA-CACHE.md),
  [NATIVE-METAL-SCRATCH-HEAP-SYNC.md](NATIVE-METAL-SCRATCH-HEAP-SYNC.md),
  [NATIVE-RENDER-MULTIPASS-PIPELINE.md](NATIVE-RENDER-MULTIPASS-PIPELINE.md),
  [NATIVE-RENDER-PRESENT-MSAA-INDIRECT.md](NATIVE-RENDER-PRESENT-MSAA-INDIRECT.md)
