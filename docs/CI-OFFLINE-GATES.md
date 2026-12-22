# NullArc Offline Gates CI Guide

The [offline-gates.yml](../.github/workflows/offline-gates.yml) GitHub Actions workflow runs fast, parallel, **100% offline** regression gates on stock macOS runners (`macos-15-intel`) for every push to `main`, every pull request targeting `main`, and manual `workflow_dispatch` triggers.

All jobs are strictly offline:
- Zero GPU hardware calls, zero IOKit live device opens, and zero Metal/Vulkan live submissions.
- Zero `sudo` calls and zero mutations to `/Library`, `/System`, EFI, AuxKC, or NVRAM.
- Zero external Mesa or Kernel SDK (KDK) prerequisites; targets requiring Mesa are verified to skip cleanly with exit `0` when `MESA_DIR` / `MESA_BUILD` are unset.

---

## CI Jobs Overview

### 1. `native-metal-gates` (`timeout-minutes: 15`)
Covers strict C11/C++17 syntax checks, ASan+UBSan offline unit suites, dry-run probes, and `--live` refusal gates:
- **Native Compute**: `check-native-compute-compile`, `check-native-compute-r3n`, `test-native-compute-backend`
- **Native Blit**: `check-native-blit-compile`, `test-native-blit`
- **Native Render (G0 / G0.5 / G1 Plan)**:
  - `check-native-render-g0-compile`, `test-native-render-g0`
  - `check-native-render-g05-compile`, `test-native-render-g05`
  - `check-native-render-g1-plan-compile`, `test-native-render-g1-plan`
- **Plugin & Stage 3 AIR→NIR (no-Mesa safe)**:
  - `test-nmplugin-descriptor-mask`
  - `check-stage3-air-nir-poc`, `check-stage3-air-nir-phase1`, `check-stage3-air-nir-phase3`
  - No-Mesa skip verification (`env -u MESA_DIR -u MESA_BUILD`): `stage3-air-nir-poc`, `stage3-air-nir-phase1`, `stage3-air-nir-phase2`, `stage3-air-nir-phase3`, `stage3-air-nir-phase4a-dry-run`, `stage3-air-nir-phase4b-dry-run`, `stage3-air-nir-dylib`, `stage3-air-nir-phase5-dry-run`, `stage3-air-nir-phase6-dry-run`, `stage3-air-nir-phase7-dry-run`
- **Optional upcoming targets** (automatically executed once merged into `Makefile`): `test-native-compute`, `test-ctx-recovery`, `test-app-compat-matrix`

### 2. `core-vcn-and-ops-gates` (`timeout-minutes: 15`)
Covers hardware generalization, unified ops CLI, local AI/display/SMC offline suites, and simulator/host C++ suites:
- **Hardware Generalization**: `check-hw-gen-compile`, `test-hw-gen`
- **Ops / AI / Display / SMC**: `test-nullarc-ctl`, `test-ai`, `test-display`, `test-smcphx`
- **NullArcStatus.app port**: `test-nullarc-status` (offline C11/ObjC per-core CPU, GPU VRAM parser, JSON5 profiles, localization & popover tests; see [NULLARC-STATUS.md](NULLARC-STATUS.md))
- **Core & VCN Host Unit Suites**: `test-core`, `test-vcn` (`-j4`, with `NVMTL_VCN_VT` and `NVMTL_VCNVT` unset)
- **Optional upcoming targets** (automatically executed once merged into `Makefile`): `test-vcn-browser-audit`, `test-gfxoff-sdma0`

### 3. `hygiene-and-privacy-gates` (`timeout-minutes: 15`)
Covers repository-wide static hygiene and PII/RAW leak prevention:
- **Shell script syntax**: `bash -n` across every tracked `*.sh` file (`git ls-files -z '*.sh'`).
- **Privacy & RAW hygiene audit** ([privacy_audit.py](../.github/scripts/privacy_audit.py)):
  - Built-in unit self-test (`--self-test`).
  - Full tracked repository scan (enforces zero new leaks; legacy pre-Item-133 entries and synthetic test fixtures are explicitly allowlisted).
  - Strict pull-request diff scan (`--diff <base_sha>`, where the legacy allowlist is disabled so even edits to legacy files cannot introduce new PII or proprietary markers).

---

## Local Reproduction

Run all three gate groups locally with conservative CPU priority (`nice -n 15`):

```sh
# 1. Native Metal, Render, Compute, Blit & Stage 3 no-Mesa gates
nice -n 15 make \
  check-native-compute-compile check-native-compute-r3n test-native-compute-backend \
  check-native-blit-compile test-native-blit \
  check-native-render-g0-compile test-native-render-g0 \
  check-native-render-g05-compile test-native-render-g05 \
  check-native-render-g1-plan-compile test-native-render-g1-plan \
  test-nmplugin-descriptor-mask \
  check-stage3-air-nir-poc check-stage3-air-nir-phase1 check-stage3-air-nir-phase3

env -u MESA_DIR -u MESA_BUILD nice -n 15 make \
  stage3-air-nir-poc stage3-air-nir-phase1 stage3-air-nir-phase2 stage3-air-nir-phase3 \
  stage3-air-nir-phase4a-dry-run stage3-air-nir-phase4b-dry-run stage3-air-nir-dylib \
  stage3-air-nir-phase5-dry-run stage3-air-nir-phase6-dry-run stage3-air-nir-phase7-dry-run

# 2. Core, VCN, Hardware Generalization & Ops gates
nice -n 15 make check-hw-gen-compile test-hw-gen test-nullarc-ctl test-ai test-display test-smcphx test-nullarc-status
env -u NVMTL_VCN_VT -u NVMTL_VCNVT nice -n 15 make -j4 test-core test-vcn

# 3. Shell syntax & Privacy audit gates
while IFS= read -r -d '' s; do nice -n 15 bash -n "$s" || exit 1; done < <(git ls-files -z '*.sh')
nice -n 15 python3 -B .github/scripts/privacy_audit.py --self-test
nice -n 15 python3 -B .github/scripts/privacy_audit.py
nice -n 15 python3 -B .github/scripts/privacy_audit.py --diff origin/main
```

---

## Adding New Offline Gates

1. **Ensure the target is 100% offline**:
   - Must compile and pass on stock macOS (`clang` / `clang++` + Python 3 stdlib) with no GPU, no live kext, no `sudo`, and no external SDK unless it skips cleanly with exit `0` when env vars are unset.
   - Use `-fsanitize=address,undefined -fno-sanitize-recover=all` for C/C++ offline unit tests where feasible.
2. **Wire it into `offline-gates.yml`**:
   - Once the target is merged on `main`, promote it from the optional `grep -qE "^target:" Makefile` loop (or add it directly) to the hard-failing loop in the matching job (`native-metal-gates` or `core-vcn-and-ops-gates`).
3. **Privacy audit allowlisting**:
   - Never add real host paths (`/Users/<name>/`), serials, MAC addresses, private keys, or proprietary Apple/AIR strings.
   - If a test file intentionally embeds a *synthetic* pattern to test a scrubber or validator, either construct the token programmatically or add an explicit `(path, rule)` entry to `SYNTHETIC_FIXTURE_ALLOWLIST` in [privacy_audit.py](../.github/scripts/privacy_audit.py), or annotate a single intentional doc line with `# privacy-audit: allow`.
