# Item 277 — Safe Hardware-Test Plan for the M2 Shadow-Diff Desync Fix

**Status: PLAN ONLY. Nothing in this document was executed for Item 277. It is not a deployment
request and does not authorize any live GPU, kext, EFI, NVRAM, AuxKC, sysctl, or reboot action.**

## Preconditions (all must hold before any owner-approved attempt)

1. The Item 277 fix is reviewed and merged into `main`; its offline gates pass:
   `make test-wave18c`, `make check-wave18c`, `make test-nmplugin-descriptor-mask`, and the privacy
   audit.
2. The owner explicitly approves a **single isolated hardware candidate** and records a rollback pack
   for the current live `NVMTLDriver.bundle` and `NMTrustList.kext`/AuxKC. Do not deploy from this task.
3. Live baseline is inspected read-only and the staged control reproduces the live binary byte-for-byte
   before any delta is applied (AGENTS.md requirement).
4. No `NVMTL_COMPUTE_P3=1`; no private-buffer P3 path; no 4x MSAA native path; no changes to boot-args,
   EFI, NVRAM, SIP, AMFI, `kKextBuild` (stays 36), or the Wave32 compute interlock.

## Candidate scope

- Pure userland `NVMTLDriver.bundle` delta only; `libnullarc_air_nir.dylib` unchanged; `GFX_TEX_EXT`
  remains exact-`"1"` default-OFF and is only passed as an opt-in env token for the Shadow-diff probe.
- Single variable: Item 277 shadow-diff coherency isolation. No other follow-up changes bundled.

## Test matrix (owner approval required; stop before any mutation not approved)

| Step | Environment | Expected invariant |
|---|---|---|
| Control (A4-M1 equivalent) | `NVMTL_RENDER_G2=1`, `NVMTL_AIR_COMPILER_FC=1`, `NVMTL_AIR_COMPILER_GFX_TEX_EXT=1`, `NVMTL_RENDER_G2_LOG=1` | Existing fail-closed behavior unchanged; no new desync rejects; 4x MSAA still `fail_closed_0x400` |
| Target (A4-M2 equivalent) | Same as control + `NVMTL_RENDER_SHADOW_DIFF=1` | `g2_coh_desync_rejects` absent (= 0) or 0 in telemetry; **no** `coh desync reject site=g2_commit` lines; RADV boundary latch logs may still appear; probe `rc=0`, `snapshot_1x_ok=4`, `snapshot_4x_ok=4`, `state=done` |
| Negative control | `NVMTL_AIR_COMPILER_GFX_TEX_EXT=true` (not exact `"1"`) | Still default-OFF / fail-closed (no 2DArray native admission) |
| Regression | Existing Wave 16–18C offline-approved live probe suite as owner permits | No new fail-closed regressions; 4x MSAA stays `0x400`/`0x800`; WindowServer PID/faults unchanged |

## Safety gates and stop conditions

- Run only with the owner present; stop immediately if any GPU fault sysctl increments, WindowServer
  crashes/reboots, `phx_device_lost`/`phx_hang_kills` becomes non-zero, or `disk0s1` mounts unexpectedly.
- Do not run `NVMTL_COMPUTE_P3=1`; if the remaining PS private-buffer `mask=0x10` blocker appears, record
  it as an expected non-target gate and stop — do not work around it.
- No shadow-diff success claim is based on `snapshot_*_ok` alone (it only checks non-empty snapshots);
  native pixel acceptance is tracked separately.

## Rollback and reporting

- Rollback must be the pre-staged backup/rollback pack, verified dry-run before apply; no in-place
  `codesign` on the live bundle; no EFI/NVRAM/boot-arg changes.
- Record exact driver UUID/CDHash, telemetry summary lines, reject/latch lines, gate results, and
  WindowServer/kext health in a release record — not in this audit.
- If any expectation fails, treat Item 277 as **not live-verified** and return to the offline model.
