# v2 shared-surface userspace pair: trial package and rollback baseline

This note fixes the NVMTL plugin and the paired Mesa RADV dylib as complete,
reproducible pairs, so a trial never mixes a plugin from one commit with a
dylib from another. The machine-readable form is written by
`tools/surface_pair_package.py` to `build/surface-pair/manifest.json`
(read back with `--verify-only`).

Nothing here is installed, loaded, rebooted or changed on the live system.

## Pairs

| role | commit | NVMTL bundle SHA-256 | Mesa dylib SHA-256 | Mesa inputs |
|---|---|---|---|---|
| candidate | `1d66df7` | `adea6fe9d31b1821ea063182210ec461508e3935b16254c85ee42ed60c47d2bc` | `28d588c88dbe2d4fdc4015229274340c4ebb975b104dfc3a27ea6d91634afaa1` | baseline + patches 01..19 + 0008 + 0009 + 0010 |
| rollback (this trial) | `e826c41` | `0daad8d08fc3117feafcac75e8a4aabde1e9b7f0139dc4888532f6fdcf773cf2` | `2cb548dd291cab636923a191a0fdaf0caa0fb41f3b2b9d5f91c12b42f1d06782` | baseline + 01..19 + 0008 + 0009 |
| previous offline baseline | `973673e` | `4b5370755e27932c3e52388f03caa4f6fab8dd3ad537089381f1ffca0563566e` | `9937129714db35d95d242346a525e2d6729e8e16dfbe033d7cac3204b8368067` | baseline + 01..19 + 0008 |

The earlier receipt paired e826c41's NVMTL `0daad8d0` with the 973673e Mesa
`99371297`. Corrected: `0daad8d0` belongs to e826c41 and pairs with Mesa
`2cb548dd`; `99371297` is the provider-only dylib of 973673e, whose plugin is
`4b537075`. The rollback for this trial is the complete e826c41 pair.

Both sides were rebuilt from pinned sources this pass and their hashes checked;
the Mesa rebuild is deterministic in both directions (0009 state -> `2cb548dd`,
0010 state -> `28d588c8`).

## Build inputs and patch order

- Mesa baseline archive SHA-256 `b66b7e4b8a5a6a9049e0266209f6f719895777932f2cbcd5eeb7bcbbfd47767d`.
- Candidate Mesa patches 01..19 (Cobalt64 0001-0009, radv-phoenix 0001-0007,
  downstream 0001-0003), then the repo patches:
  - `0008-radv-darwin-surface-share-provider.patch`
  - `0009-radv-darwin-nominate-canonical-bo.patch`
  - `0010-radv-darwin-token-nominate-result.patch` (token-keyed nomination,
    import result, bounds check, live-connection check)
- Per-file patch hashes are in `build/surface-pair/manifest.json`.
- NVMTL: `src/nmplugin/build.sh` at each commit with
  `~/gpu/Vulkan-Headers/include`; bundle is Mach-O x86_64.
- Mesa toolchain: Meson 1.9.1, Ninja 1.13.0, glslang 16.5.0; the build tree
  and its logs live under `build/mesa-surfshare-verify/round2/`.
- `0010` applies with `patch -p1` on the 0009 tree and reproduces its seven
  files byte-for-byte; its provenance is pinned by
  `tests/test_mesa_nominate_patch.py`.

## Nomination consumes only the authorizing connection

Before `acd_create_bo_from_user_mem` wraps a nominated handle it now compares
the nomination's claimed connection with the process's live kext connection
(`acd_surf_share_current_connection`, acquire/release). A nomination from a
closed or replaced connection reports `wrapped = 0` and falls back to an
ordinary Host BO; the plugin then owns nothing. `tests/test_mesa_nominate.cpp`
pins the wrong-connection fallback and the matching-connection wrap, and the
provider test pins that a grant from a dead registration never touches the
replacement selector.

## Switches

| switch | default | effect |
|---|---|---|
| `NVMTL_PHX_SURFSHARE` (env or `nvrm610.conf`) | unset | 1 runs the nominated host import; unset keeps the copy/mark path |
| `debug.phx_surfshare` | 0 | kernel selector-23 mutating ops stay off |
| `debug.phxfb_zerocopy` | 0 | DCN direct scan stays off |
| `debug.phxfb_hwcursor` | 0 | hardware cursor stays off |

Kernel ABI, provider ABI v2, EFI, AuxKC, NVRAM, sysctls and WindowServer are
not changed by this package.

## Verification this pass (offline)

- `make test`: RC=0 (log `build/receipt-verify/make-test-6a9d.log`).
- Publish-direction tests under watchdogs: `test_phx_surf_provider`,
  `test_surf_share_publish`, `test_nvmtl_publish` pass
  (`build/receipt-verify/publish-directed-6a9d.log`).
- `make test-core`: 21 tests pass under ASan+UBSan
  (`build/receipt-verify/test-core-6a9d.log`).
- `tests/test_mesa_nominate_patch.py` and `build36_surface_package.py
  --verify-only` pass.
- No GPU workload, install, load, reboot, EFI/AuxKC/NVRAM/WindowServer or
  sysctl change.

## Trial checklist (real machine; evidence vs pending)

1. **Two-process pixel readback.** Existing: `tools/phx_surface_xfer_probe.c`
   8/8 proves OS IOSurface authority across processes; `test_surface_binding`
   pins the CPU grant rules. Pending: a real GPU write on one shared backing
   read back pixel-exact by a second process.
2. **Same-load head 0 latch and CPU scanout copy count/time.** Existing:
   offline latch/fence and DCN handoff unit tests; counter names documented in
   `docs/BUILD36-DCN-ZC.md`. Pending: hardware A/B where `phxfb_zc_presented`
   and head 0 latch counters rise while CPU scanout copies/time for the
   direct-scan window are zero.
3. **P0 drop classification.** Existing: the NullMoth P0 drop rule is
   documented and unit-tested offline. Pending: no new P0 drops during the A/B
   window.
4. **Copy-present after disable.** Existing: the stage script removes the knob
   and restores byte-identical backups; the kernel gates default to 0.
   Pending: after relaunch the picture is normal and the CPU copy path is
   visibly restored.

## Staging and recovery

`build/surface-pair/trial-stage.sh` (root; not run by the package) supports
`status`, `stage` and `recover` for `--gpubundles`, `--phxgpu` or `--both`.
`stage` backs up the installed bundle, dylib and conf, installs the candidate
pair, and adds `NVMTL_PHX_SURFSHARE=1`; `recover` restores those backups and
removes the knob.

Live copy-present recovery path: the production plugin keeps copy-present
whenever `NVMTL_PHX_SURFSHARE` is unset (the default). The live NVMTL bundle
(UUID `D41A9465-5446-3156-916C-C7CC41994EE5`) is not shipped in this package;
the stage-time backup is its recovery source. After `recover`, relaunch the
application (and WindowServer separately) before accepting copy-present.

Rollback outside a trial: install the complete e826c41 pair above; do not mix
it with candidate files. No EFI or boot-set change is involved.
