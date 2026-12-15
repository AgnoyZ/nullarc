# Item #77 — In-kernel firmware staging and MES/KIQ bring-up without `phxdebug=1` (B-35 / KI-05)

**Status: Stage 1 + Stage 2 offline complete; live acceptance and boot-args removal pending owner approval.**
`kKextBuild` stays `36`; legacy `src/phxbringup/PhxBringup.cpp` is untouched. Offline tests do not authorize a
hardware acceptance claim.

## Why

The GPU's queues and PSP firmware were brought up at boot by userspace `tools/phxctl/bringup5.sh`,
`tools/phxctl/full.sh` and `tools/phxctl/mesboot`, which speak the **root-only debug selectors** (`100..114`) of
`PhxBringup`. Those selectors are compiled behind the boot-arg `phxdebug=1`, so `phxdebug=1` had to stay in
`boot-args` for the whole uptime — exposing arbitrary root MMIO/VRAM/doorbell writes (selectors `108`, `109`, `110`)
and queue adoption (`112`) for the life of the machine.

Item #77 moves both halves into the kernel behind additive, root-only, **boot-latched** selectors that do not
depend on `phxdebug=1`:

* **selector 129** `PHXN_SEL_BOOT_FW_STAGE` — bounded PSP firmware staging (TOC, PSP create/TMR, the fixed 17
  `LOAD_IP_FW` entries, `AUTOLOAD_RLC` and SMU `0x3 / 0x2 / 0x16`), replacing `bringup5.sh` (`100/101/104–107`).
* **selector 128** `PHXN_SEL_BOOT_BRINGUP` — one-shot MES/KIQ/GART/queue bring-up and claim, replacing `mesboot`
  (`102/108–113`) and `full.sh`.

## Boot-path audit: `phxdebug=1` (phxdebug) dependencies

Audit scope: every default boot-path component in the tree, read from source. `phxdebug` is the boot-arg
`phxdebug=1`; debug selectors `100..114` are refused unless the kext has both `debugEnabled()` and root
(`PhxNativeClient::debugAllowed()` / `PhxV2Tables.h`). Selectors `125`, `126`, `127`, `128` and `129` are **not**
behind `phxdebug`.

| Component | Selectors / kernel interface used | `phxdebug=1` required? | Notes / replacement |
|---|---|---|---|
| `tools/phx_v2_startup.py` (legacy default, `in_kernel_boot=false`) | `mesboot layout` (geometry), `phxctl hello` (selector 0), `phxctl fault` (selector 114), `full.sh` via `bash` -> `bringup5.sh` + debug selectors, `mesboot claim` (selector 113) | **Yes** for bring-up/fault/claim (`full.sh`, `bringup5.sh`, `mesboot`, `phxctl`) | Legacy fallback is unchanged. |
| `tools/phx_v2_startup.py` (`--in-kernel-boot` / `--in-kernel-fw-stage` / `in_kernel_boot=true`) | `phx_boot_bringup layout`, `stage-fw --fw-dir <install_root>/gpu/fw` (129), `boot` (128), `claim` (128), plus `ioreg`/`sysctl`/`nvram`/`stat` | **No** | No `mesboot`, `phxctl`, `full.sh` or `bringup5.sh` call remains on this path; `fault()` reads the kernel's read-only counters (`debug.phx_uma_vram_faults`, `debug.phx_hang_kills`, `debug.phx_soft_resets`, `debug.phx_pm_errors`) instead of selector 114. |
| `tools/phxctl/bringup5.sh` | debug `100/101/104/105/106/107` (`psp destroy/create`, TOC/TMR, 17 `LOAD_IP_FW`, `AUTOLOAD_RLC`, SMU) | **Yes** | Replaced by selector 129 + `phx_boot_bringup stage-fw`. Not called in-kernel. |
| `tools/phxctl/full.sh` | always `bash ~/gpu/bringup5.sh`, then `phxctl wreg` (108), `mesboot gart/gfx/kiqsched/claim` (108/109/110/112/113) | **Yes** | Legacy only; never invoked by the in-kernel startup. |
| `tools/phxctl/mesboot.c` | debug `102/108/109/110/111/112/113`; `layout`/`claim` helpers | **Yes** | Replaced by selector 128 + `phx_boot_bringup`. |
| `tools/phxctl/phxctl.c` | debug `100..109`, `114`; selector 0 for `hello`/`layout` | **Yes** for debug commands | Legacy only; in-kernel service identity now uses `phx_boot_bringup layout` + `ioreg`. |
| `tools/launchd/phx-vcn.sh` | invokes installed `/Library/Application Support/Nullarc/phx-vcnstage stage <fw>`; sysctls `debug.phx_vcn_*`; `phx_v2_startup.py --boot-state/--pm-ready` gate | **No** (script itself) | No debug selector or debug token in the script. `phx-vcnstage` source (`tools/vcn/phx_vcnstage.c`) is **not tracked** in this repository; the installed binary is an owner-supplied asset. Per `PhxVcnABI.h`/`PhxV2Tables.h`: selector `125 VCN_STAGE_FW` is root-only and not phxdebug-gated; selectors `126 VCN_ARENA_IO` and `127 VCN_BULK_IO` are bounded arena copy selectors (126/127 unprivileged) and are also not phxdebug-gated. No `phxdebug=1` dependency is declared by the kernel ABI or the script. |
| `tools/launchd/phx-zerocopy.sh` | writes/reads only sysctls (`debug.phx_surfshare`, `debug.nvaccel_iop_flip`, `debug.phxfb_zerocopy`, `debug.phxfb_hwcursor`); v2 startup gate | **No** | No user-client selector call; no debug token dependency. |
| `tools/launchd/phx-power-tune.sh` | writes/reads only sysctls (`debug.phx_pm_*`, `debug.phx_cppc_*`); v2 startup gate | **No** | No user-client selector call. Default `PHX_SDMA_UNHALT=0` (SDMA0 halted) needs no debug selectors; selector 128 defaults to halted (flags `0`). **Note:** `PHX_SDMA_UNHALT` is not defined anywhere in this tree; the historical opt-in is `MESBOOT_SDMA=1` in `tools/phxctl/mesboot.c`, which runs through legacy debug selectors `108/109/110/112` and **does** require `phxdebug=1`. The in-kernel equivalent is selector 128 `boot --sdma` (`PHXN_BOOT_F_UNHALT_SDMA`, flags bit 0), root-only and not phxdebug-gated. An opt-in `PHX_SDMA_UNHALT=1` through the legacy path needs debug selectors; treat any external config setting it as requiring debug until migrated. |
| `tools/launchd/phx-m2-rearm.sh` | sysctls/ioreg/pgrep; `nvram phxfb-boot=1` and `IONVRAM-FORCESYNCNOW-PROPERTY`; v2 startup gate | **No** | No user-client selectors or debug token dependency. |
| `tools/launchd/phx-bootguard.sh`, `phx-lastgood.sh`, `phx-ota-finish.sh` | sysctls / files / logs only | **No** | No user-client selectors. |

**Stage 2 result:** every default boot path that used `phxdebug=1` (`bringup5.sh`, `full.sh`, `mesboot`,
`phxctl` debug) now has an in-kernel selector-129 / selector-128 replacement. The only remaining references are the
legacy fallback and operator diagnostics; they do not run when the startup config has `in_kernel_boot: true`.

## Selector 129 — `PHXN_SEL_BOOT_FW_STAGE`

Pure core state machine: `src/phxbringup/core/ip/fw_stage_bootstrap.{h,cpp}` (OS-agnostic C++17, no STL/OS calls,
injected `FwStageIo` seam). Shell adapter: `PhxBringupService::{bootFwStage, FwStageHw}`,
`PhxNativeClient::doBootFwStage`, ABI in `PhxNativeABI.h`, table in `PhxV2Tables.h` (`kSelectorCount == 36`).

### ABI

`IOConnectCallMethod(selector 129)` with **exactly 3 scalar inputs, 8 scalar outputs**, plus structure input only
for `STAGE_CHUNK` (1..4096 bytes); structure output must be 0.

* Input: `[0] op`, `[1] arg0`, `[2] arg1` (all <= 32 bits).
* Output: `[0] phase` (`0 idle`, `1 busy`, `2 tmr_ready`, `3 done`, `4 failed`), `[1] loadedMask` (17 bits),
  `[2] geometryValid`, `[3] lastStep`, `[4] lastError` (`phx::Status`), `[5] tocStagedBytes`,
  `[6] loadedEntries`, `[7] 0`.
* Ops:
  * `1 STAGE_CHUNK(slot, relOffset)` + structure bytes: sequential chunk into slot 0 (TOC, 2304 B) while `Idle`,
    or slot 1..17 (entry `slot-1`) while `TmrReady`; `relOffset` must equal the slot's staged byte count, chunk
    <= 4096 bytes, and fit inside the fixed slot size.
  * `2 PRELUDE`: requires slot 0 fully staged; runs `pspDestroy -> pspCreate(0x1100000) -> pspLoadToc(tocMc, 0x900)
    -> pspSetupTmr(tmrMc, 0x4000000, tmrPa)`, then `TmrReady`.
  * `3 LOAD_ENTRY(index)` (0..16): requires `TmrReady`, entry fully staged and not yet loaded; calls
    `pspLoadIpFw(fwType, fwBufMc + bufOffset, size)` once; duplicate load is refused.
  * `4 FINALIZE`: requires all 17 loaded bits; runs `pspAutoloadRlc() -> smuSend(0x3,0) -> smuSend(0x2,0) ->
    smuSend(0x16,1)`, then `delayMs(2000)` with **no lock or GFXOFF hold**, then latches `Done`.
  * `5 STATUS`: read-only snapshot.
* Root only (`privileged_` checked before shape/op); **not** gated on `phxdebug=1`.
* Geometry is derived from the kernel's live `phx-fb-*` registers and validated against the proven layout
  (`0x8000000000` MC base, 16 MiB alignment, 256 MiB aperture, TMR/fw_buf windows); an invalid geometry returns
  `kIOReturnUnsupported` with **zero** hardware callbacks.
* Terminal latch: once `Done` or `Failed` is set, every mutating op returns `kIOReturnExclusiveAccess` (a step
  already running returns `kIOReturnBusy`) with **zero** callbacks. Argument/phase refusals do not latch.
* Shell locking: `fwStageBusy_` serializes selector calls; `writeFwBuf`, `pspRing`, `pspRaw`, `loadIpFw` and
  `smuSend` take their existing locks (SMU send also takes the `GfxoffGuard`); `delayMs` takes none. TOC and TMR
  are submitted via `pspRaw(0x20, ...)` and `pspRaw(0x5, ...)` with the geometry-derived addresses (the
  `bringup5.sh` raw words), not `pspCtl`'s legacy TMR offset.

### Fixed firmware table (byte-for-byte `tools/phxctl/bringup5.sh`)

Slots 0 = TOC: `psp_13_0_4_toc.bin`, file offset `256`, size `2304` (`0x900`), staged at `fw_buf + 0x0`.

| Slot | Index | File | File offset | FW type | fw_buf offset | Size |
|---:|---:|---|---:|---:|---|---:|
| 1 | 0 | `gc_11_0_1_pfp.bin` | 256 | 2 | `0x000000` | 263168 |
| 2 | 1 | `gc_11_0_1_me.bin` | 256 | 1 | `0x100000` | 263168 |
| 3 | 2 | `gc_11_0_1_mec.bin` | 256 | 4 | `0x200000` | 267008 |
| 4 | 3 | `sdma_6_0_1.bin` | 256 | 71 | `0x380000` | 17408 |
| 5 | 4 | `sdma_6_0_1.bin` | 17664 | 72 | `0x3C0000` | 16896 |
| 6 | 5 | `gc_11_0_1_mes_2.bin` | 256 | 33 | `0x400000` | 135648 |
| 7 | 6 | `gc_11_0_1_mes_2.bin` | 135904 | 34 | `0x440000` | 131072 |
| 8 | 7 | `gc_11_0_1_mes1.bin` | 256 | 81 | `0x480000` | 104272 |
| 9 | 8 | `gc_11_0_1_mes1.bin` | 104528 | 82 | `0x4C0000` | 131072 |
| 10 | 9 | `gc_11_0_1_imu.bin` | 256 | 68 | `0x500000` | 66048 |
| 11 | 10 | `gc_11_0_1_imu.bin` | 66304 | 69 | `0x600000` | 66048 |
| 12 | 11 | `gc_11_0_1_rlc.bin` | 25344 | 20 | `0x700000` | 2560 |
| 13 | 12 | `gc_11_0_1_rlc.bin` | 27904 | 21 | `0x720000` | 21104 |
| 14 | 13 | `gc_11_0_1_rlc.bin` | 49008 | 26 | `0x800000` | 66048 |
| 15 | 14 | `gc_11_0_1_rlc.bin` | 115056 | 48 | `0x840000` | 33280 |
| 16 | 15 | `gc_11_0_1_rlc.bin` | 148336 | 25 | `0x880000` | 8704 |
| 17 | 16 | `gc_11_0_1_rlc.bin` | 256 | 8 | `0x300000` | 25088 |

The CLI validates the complete Linux-firmware set before any I/O (`openat` with `O_NOFOLLOW`, `S_ISREG`, exact
size): `psp_13_0_4_toc.bin` 2560 B, `gc_11_0_1_pfp.bin` 263424 B, `gc_11_0_1_me.bin` 263424 B,
`gc_11_0_1_mec.bin` 267264 B, `sdma_6_0_1.bin` 34560 B, `gc_11_0_1_mes_2.bin` 266976 B,
`gc_11_0_1_mes1.bin` 235600 B, `gc_11_0_1_imu.bin` 132352 B, `gc_11_0_1_rlc.bin` 157040 B.

### `tools/phxctl/phx_boot_bringup.c`

Subcommands: `layout | boot [--sdma] | claim | status | stage-fw --fw-dir DIR | fw-status`.
`stage-fw` stages the TOC, calls `PRELUDE`, stages and `LOAD_ENTRY`s each of the 17 fixed entries in table order
(chunks <= 4096 B), then calls `FINALIZE`. Exit codes: 0 ok, 1 usage, 74 selector step failed, 75 firmware
directory/file rejected, 77 not root. `layout` also prints `hello_abi`/`hello_build` for in-kernel identity;
`fw-status` prints phase, mask, geometry validity, last step/error, TOC bytes and loaded entries.

### `tools/phx_v2_startup.py`

* `--in-kernel-boot` (and alias `--in-kernel-fw-stage`) or config `in_kernel_boot: true` selects the in-kernel path;
  default remains the legacy path unchanged.
* Identity reads `phx_boot_bringup layout` + `ioreg` (`phx-build`, `phx-stage`), never `mesboot`/`phxctl`.
* `_queues` runs `phx_boot_bringup stage-fw --fw-dir <install_root>/gpu/fw` **before** `phx_boot_bringup boot`,
  then verifies queue bits and claims via `phx_boot_bringup claim`. A failed `stage-fw` refuses with reason
  `boot-fw-stage-failed` and never runs `boot`.
* `fault()` returns `None` on the in-kernel path (no selector 114).
* `--no-phxdebug-plan` prints: `selector: 128`, `fw_stage_selector: 129`, `selectors: [129, 128]`, the exact
  `boot_args_after` without `phxdebug=1`, its SHA-256, both `startup/startup-config.{m2,trial}.json`
  reseal commands, the ordered verification steps for selectors 129 and 128, and explicit rollback steps.

## Stage 1 recap: selector 128 and core MES/KIQ bring-up

`src/phxbringup/core/ip/mes11_bootstrap.{h,cpp}` (+ `csb_gfx11.h`) is the STL-free `BootIo` state machine with
exact `mesboot.c` parity (`tests/core/test_mes11_bootstrap.cpp`): prelude, GART PT/invalidation, MES start, KIQ,
B-34 CP init, scheduler `SET_HW_RESOURCES`/`ADD_QUEUE`, gfx clear-state (`wptr 960` only), SDMA0 halted by default
with audited opt-in flag `0x1`, and `Scheduler::adopt` for both queues. Selector 128 is root-only, boot-latched,
2 scalars in/8 out with no address/opcode/payload input, not behind `phxdebug=1`; layout/status are
read-only, and a geometry mismatch returns `kIOReturnUnsupported` with zero writes.

## Deployment (pending owner approval) and rollback

No live EFI, kext, AuxKC, NVRAM or boot-arg change is made by this work.

1. Build the v2 kext (`sh src/phxbringup/v2/build.sh <MacKernelSDK>`), stage, sign, atomically swap with
   `renamex_np(RENAME_SWAP)`, regenerate `NMTrustList.kext`, rebuild AuxKC preserving existing kexts — per
   `AGENTS.md`. Install `phx_boot_bringup` at `<install_root>/gpu/phxctl/phx_boot_bringup` and the fixed firmware
   files at `<install_root>/gpu/fw` (owner-supplied; validated by `stage-fw`).
2. Offline gate: `make test-core test-security`, both CLI/startup Python suites, full `make test`, offline kext
   build, and `check_core_arch.py --audit-kext-bundle` (UUID/SHA-256/max stack frame recorded in the release
   record; `kKextBuild == 36`).
3. On an owner-approved boot with `phxdebug=1` still present, verify read-only:
   `phx_boot_bringup layout` (`geometry_valid=1`, `hello_build=36`), `phx_boot_bringup fw-status`, and run
   `phx_boot_bringup stage-fw --fw-dir <install_root>/gpu/fw` (expect `stage-fw: ok`, `phase=3(done)`), then
   `phx_boot_bringup boot` (`state=2(succeeded)`), then `phx_boot_bringup claim`. Do **not** also run
   `bringup5.sh`/`full.sh`/`mesboot` in that boot.
4. Apply `--no-phxdebug-plan`: remove exactly `phxdebug=1` from OpenCore `boot-args`, set
   `sealed_contract.boot_args_sha256` to `sha256(boot_args_after)` in both startup configs in the same change,
   reboot, and run `phx_v2_startup.py --config ... --in-kernel-boot`.
5. Rollback: restore the previous boot-args token list including `phxdebug=1`, reseal both startup
   configs with the previous digest, reboot. No installed file, NVRAM variable or EFI entry was changed by the
   plan; keep the kext/AuxKC and EFI backups intact.

## Offline verification

```
taskpolicy -b nice -n 15 make -j2 test-core test-security
python3 -B tests/test_phx_boot_bringup.py -v
python3 -B tests/test_phx_v2_startup.py -v
env -u NVMTL_VCN_VT -u NVMTL_VCNVT taskpolicy -b nice -n 15 make -j2 test
sh src/phxbringup/v2/build.sh <MacKernelSDK>   # offline kext build, kKextBuild == 36
python3 -B tools/check_core_arch.py --audit-kext-bundle <staged>/PhxBringup.kext --kernel-sdk <MacKernelSDK>
```
