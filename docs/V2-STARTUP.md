# PhxBringup v2 startup contract and first-fault diagnostics

Status: offline implementation on `phx-v2-autostart-submit-diagnostics` (baseline `8b43eba`), building on
the live build-36 acceptance of 2026-12-03 (`/Users/zhazhatao/nullarc-build36-accept-20261203/REPORT.md`,
logs in that directory). The independent-acceptance pass (`c76d6e8` delivery history preserved) hardened
the startup runner to execute only the audited protected entry, prove the pre-login claim window, use
next-boot sealed-contract semantics and verify lazy sysctl registration, and made the first-fault
diagnostics exact about ticket attribution and publication. Nothing here was installed, loaded, run on the
GPU, or written to EFI/NVRAM/launchd during the offline work.

## Why

The live build-36 acceptance showed three startup-order defects and one diagnostic gap:

1. the same-source tools admitted only build 34, so `full.sh`/`mesboot` refused the v2 build 36 before any
   client opened (geometry admission and the HELLO build check were both pinned to 34);
2. because no client opened, the v2 sysctls (registered lazily in `newUserClient`) never appeared, and the
   PM launch job timed out waiting for `debug.phx_pm_state`; a later read-only HELLO/QUERYINFO woke it;
3. the sealed HiDPI display contract was rejected at its boot-args digest assertion (the live boot-args digest
   no longer matched the sealed one, and the prepared boot session was not the current boot session), so the
   supervised path never ran;
4. the first failed/hung submission left no retained evidence once the watchdog killed waves or reset a
   queue.

Plus one measured readiness rule: before queue adoption the SMU reported `state=1` with `DPM 0..0`; only the
first `adoptQueue`'s `lazyBringup()`/`hwInitAll()` re-ran `smu13::setup()` after `EnableGfxImu` and produced
`DPM 800..2700 MHz`. **A valid DPM range, not `state=1`, is GPU PM policy readiness.** Early temperature and
power readings were already valid before adoption and are retained.

## The contract

The v2 shell publishes `phx-startup` (u32 IORegistry property) as an OR of phases:

| bit | name | set when |
| --- | --- | --- |
| 0 | service | the service has started (property exists before `registerService`) |
| 1 | compute queue | compute adopted, geometry matches the first adoption |
| 2 | gfx queue | gfx adopted, geometry matches |
| 3 | PM ready | **both** queues adopted **and** `pm.state == 1 && pm.dpmMin > 0 && pm.dpmMax > pm.dpmMin` |
| 4 | claimed | the once-per-boot accelerator claim succeeded |
| 5 | fault | a first-fault snapshot is valid |

`tools/phx_v2_startup.py` enforces the order **service → sysctl read-back → HiDPI contract → compute/gfx
adoption → PM readiness (dual queue + DPM range) → pre-login window → NMXAccel claim**, with read-only
identity checks before any write. If `phx-startup` is absent (the stable build 34 entry and the accepted
build-36 image), the same order is checked from the same-source tools' output: both
`adopt queue -> kr 0x0` and `adopt gfx queue -> kr 0x0`, then the DPM-range sysctls (build 36) or the
legacy claim signal (build 34). The v2 sysctl table is registered lazily from the first user client
(`newUserClient`), not at BootKC IOKit start (BSD may not be ready there); `HELLO` opens that client as part
of identity, and for build 36 the startup then READ-BACK of `debug.phx_wait_timeouts` is a required step.

Startup refusals that prevent reinitialization:

* one queue adopted but not the other (`queue-adoption-partial`) — re-running bring-up would reinitialize
  the active ring;
* a contract that was visible and then disappears (`startup-contract-disappeared`) or loses a queue bit
  (`queue-adoption-lost`);
* an already-claimed accelerator while no `phx-startup` contract is readable
  (`active-device-without-contract`): the device is already driving and cannot report readiness.

Queue adoption itself remains idempotent in the kernel: `Scheduler::adopt` returns `Ok` for the same
geometry and `Busy` for a different one.

Identity admission (before any client open or register write):

* build 34 (stable entry, stage absent/`B34`/`V1`) or build 36 with `phx-stage == "V2"`; anything else is
  refused, including withdrawn build 41/42 numbers;
* `hello_build == build` and `hello_abi == 0xc0001` (ABI 1.12) from `phxctl hello`;
* the pinned geometry from `mesboot layout`: `MC_base 0x8000000000`, `physical_base 0x780000000`,
  `VRAM_bytes 0x100000000` (4 GiB UMA), `aperture_bytes 0x10000000`, `table_physical 0x782400000`,
  `default_physical 0x782440000`, `TMR_physical 0x788000000`, `system_aperture_high 0x203fff`, and
  `GPU_commands == 0` (the layout read is proven to have issued no GPU command);
* the C tools enforce the same layout/reserved-region plan and both identity checks before opening a client.

## HiDPI: explicit configuration, supervised, stale vs new

The kernel's `hiResRequested()` (`src/phxaccel/accel/phxfb.cpp:1830`) accepts either the `phxfbhires`
boot-arg or the `/options` `phxfb-hidpi` byte. The live boot presented only `/options phxfb-hidpi = '1'`;
that is the old contract shape, and the owner-private startup's boot-args digest assertion rejected it
because the boot-args no longer matched the sealed contract.

The startup tool classifies what it observes:

| observed | classification | action |
| --- | --- | --- |
| `phxfbhires` boot-arg present | `explicit` / `explicit+options` (new candidate) | accepted when the explicit configuration asks for it |
| only `/options phxfb-hidpi = 1` | `options-only` (old sealed-contract shape) | **refused**: `stale-hidpi-contract`; reseal or move to the boot-arg |
| neither | `off` | accepted only when HiDPI is configured off |
| sealed contract supplied | digest + next-boot check | refused with `hidpi-contract-digest-mismatch` or `hidpi-contract-same-boot` |

The tool never edits boot-args or NVRAM. Two owner decisions are possible and stay explicit:

* **New candidate:** add `phxfbhires` to the boot-args, set `"hidpi": "explicit"` in the startup config;
* **Resealed contract:** regenerate the owner-private contract for the current boot-args digest and the
  preparation boot session, pass it as `sealed_contract` (`boot_args_sha256`, `prepared_boot`) and use
  `"hidpi": "auto"`. Sealing follows the existing next-trial semantics: `prepared_boot` is the boot the
  contract was prepared in, and startup requires `boot != prepared_boot` (the boot session id after a
  reboot cannot be known when the contract is sealed). It retains the boot-args digest check, wrong-boot
  refusal and the boot-journal anti-reentry.

Supervised means: the runner is invoked by the owner-installed launch job (template in the staged package),
not by a logged-in user; it refuses to act without an explicit config, and it requires root for an action
run. `--observe` is read-only and needs no root.

## Once per boot and anti-reentry

* The journal (`/var/db/phx-v2-startup`, owner-only, `flock`, `O_NOFOLLOW`, fsync) records `running` **before
  the first device action**. A crash or partial failure therefore closes the boot.
* A second invocation in the same boot never re-runs bring-up and never claims again: it returns
  `already-started` (after a success) or `closed` / `previous-attempt-failed` (exit 75).
* A new boot replaces the record and is a fresh attempt.
* Device-level guards compose with the journal: `Scheduler::adopt` returns `Ok` for the same geometry and
  `Busy` for a different one (no reinitialization); the claim is a `OSCompareAndSwap` once per boot, and a
  failed matching re-run rolls the claim back so a later retry may claim.
* If `phx-startup` already reports both queues adopted, the runner skips bring-up entirely and goes to PM
  readiness and claim. If the fault bit is set, startup fails fast and never claims.

## Protected entry, claim window and the PM daemon

The runner executes bring-up only through the audited protected scripts, generated by
`tools/build34_exact_bootstrap_once.py` from the pinned `tools/phxctl/full.sh` / `bringup5.sh`:

* both staged scripts must carry the require-supervision gate (`PHX34_WATCHDOG_ACK` and its `-f` check) and
  must contain no `nohup shutdown`, `killall shutdown` or `shutdown -r`; otherwise the runner refuses to
  execute them (`bringup-script-unprotected`);
* the runner creates the owner-private supervision token in the journal directory (0600), exports
  `PHX34_WATCHDOG_ACK`, `HOME=<install root>`, `MC=CS=ADOPT=GFX=AG=1`, and runs `/bin/bash full.sh kiqsched`
  in its own process group; a timeout kills the whole group and returns 124 — no timer is armed and no
  timer is cancelled by the normal, failure or timeout path;
* `HOME` is the private install root, so the scripts' `~/gpu/...` references resolve to the same audited
  files the tool verified. The tool never executes an unprotected copy from the live `HOME/gpu` tree.

The claim is allowed only inside the approved pre-login window, proven from evidence rather than from
`RunAtLoad`/`LaunchOnlyOnce`: the framebuffer exists (`ioreg -rc IOFramebuffer`), a panel-opened
`IOFramebufferUserClient` exists, the console is not a logged-in desktop, and the live `phxboot-off` kill
switch is absent. A kill switch refuses at once (`phxboot-off`); a window that never opens refuses the
claim (`claim-window-missed`) instead of forcing it. The claim is verified by the claimed contract bit
and NMXAccel presence; `mesboot claim` now returns 74 when selector 113 refuses, so an early claim failure
is a failed startup step, not a silent success.

The PM policy daemon (an owner installation, not part of this package) must gate on the contract, not on
`state=1`: run `phx_v2_startup.py --config ... --pm-ready` and proceed only on exit 0 / `pm-ready`. That
probe requires both adopted queues and the contract PM bit, i.e. `state==1` **and** a valid DPM range. The
kernel sets the bit under the same rule, so a policy cannot run on the measured pre-adoption
`state=1, DPM 0..0` state. The staged launchd template documents the same rule and does not itself apply
any PM policy.

## First-fault diagnostics

`Scheduler` captures a single retained snapshot at the first fault event, under `gpuLock`, with no allocation
and no logging:

| event | reason | captured before |
| --- | --- | --- |
| confirmed client `WAITSEQ` timeout (`noteWaitTimeout`) | `WaitTimeout` | the client gives up |
| watchdog stage 1 | `HangStage1` | `killWaves` |
| watchdog stage 2 | `HangStage2` | kill all waves |
| watchdog stage 3 | `HangStage3` | soft reset |
| soft reset with no earlier capture | `SoftReset` | the hardware callback and `restartQueue` |

`noteWaitTimeout` no longer captures on the caller's word alone. Under `gpuLock` it locates the exact
ticket sequence in the queue history (`queueHoldingLocked`), drops the record unless the slot's pid and
generation match the caller and the queue generation, and re-reads the real fence; if `fence >= seq` the
wait had already completed and nothing is captured. A matched client budget timeout increments the
read-only `debug.phx_wait_timeouts` counter and records `lastWaitTimeout`; it becomes the retained first
fault only when the watchdog cannot confirm a hang (`hangMs <= 0`). With the watchdog armed it is an
observation, so a short normal wait cannot permanently occupy the first-fault slot or mask the watchdog's
first real failure.

`softReset` snapshots the in-flight ticket under `gpuLock` **before** calling `ops.softReset` (the
hardware callback still runs with no lock held, preserving the baseline lock scope), then restarts the
queues under the lock. The snapshot records reason, queue, stage, generation, sequence, fence, VMID, pid,
submit time, ring head/tail/wptr/doneEnd, the queue's reset count, the GPUVM binding (`ctx`, `lastSeq`)
from the VMID lender, and the process name resolved through telemetry at capture time. Later fault events
only increment `laterEvents`; the first cause is never rewritten. A healthy submission that retires
creates no snapshot, and a wait on a sequence retired before the call is not a fault.

Publication is explicit: the snapshot struct is written only under `gpuLock`, and a separate
release-published `faultPublished` word is the only value read lock-free (`faultValid()` acquire-loads
it). The snapshot readers copy under `gpuLock`.

Read it through the existing diagnostics client: selector 114 (`PHXN_SEL_DBG_FAULT`, 16 scalars, magic
`0x50484631`), or `phxctl fault` (JSON). The startup property's fault bit and the `phxctl fault` output are
the supported observability; no per-submit logging was added. The v2 shell publishes 66 `debug.phx_*`
sysctls (61 live + 5 v2), including read-only `debug.phx_wait_timeouts`; the whole table is registered
lazily by the first user client and read back by the startup.

## Tools and usage

* `phxctl hello` — prints the HELLO ABI/build the open already required.
* `phxctl layout` — pinned raw TOC/TMR words; `mesboot layout` — build/stage/geometry JSON.
* `phxctl fault` — first-fault snapshot JSON (selector 114; a healthy device answers with `valid: 0`).
* `phxctl/mesboot` admit builds 34 and 36 (36 requires stage `V2`); build 34 remains the stable entry.
* `tools/phx_v2_startup.py` (one private install root, `/Users/Shared/phx-v2`; every configured path is
  validated against it):

```
python3 -B tools/phx_v2_startup.py --rollback-dry-run
python3 -B tools/phx_v2_startup.py --config <root>/startup/startup-config.trial.json --observe
python3 -B tools/phx_v2_startup.py --config <root>/startup/startup-config.trial.json --pm-ready
python3 -B tools/phx_v2_startup.py --config <root>/startup/startup-config.trial.json --status
sudo python3 -B tools/phx_v2_startup.py --config <root>/startup/startup-config.trial.json   # bring-up + PM + claim
```

The package carries `startup-config.trial.json` (`expect_build: 36`) and `startup-config.build34.json`
(`expect_build: 34`, the production entry); they differ only in the admitted build. Both set
`"hidpi": "explicit"`, journal `/var/db/phx-v2-startup`, and the live `phxboot-off` kill switch path.

Exit codes: 0 started / ready-unclaimed / observed / pm-ready / already-started; 2 invalid config;
75 failed/closed/pm-not-ready; 77 root required. The result is one JSON object (phases, observations,
`pm_before`, `pm_early`, rollback plan on failure).

* `tools/v2_startup_stage.py DEST [--kernel-sdk <MacKernelSDK>]` — stages the pinned same-source tools
  (materialized from upstream `9dd76b604fca5e0125bd3caa5723df0f611ff27f` + `layout-fix.patch`, compiled and
  ad-hoc signed), the protected `full.sh`/`bringup5.sh` generated by
  `tools/build34_exact_bootstrap_once.py`, the startup runner and tests, the trial and build-34 configs,
  the launchd template, `install-map.json` (layout, per-file destination/mode, the PM `--pm-ready` gate),
  this document, the rollback dry run and either the signed `PhxBringup.kext` candidate or the exact
  `make kext-v2-compile`/`kext-v2-bundle` recipe. `manifest.json` hashes every file, records the
  protected-script hashes and states `hardware_actions: false`, `installed: false`,
  `efi_or_nvram_written: false`, `launchd_installed: false`. It refuses an existing destination.

## Offline gates

```
make test-core                      # 18 core tests, ASan+UBSan (includes test_fault_capture, test_watchdog)
make test-core-tsan                 # 6 TSan tests, including tsan_fault_churn (publication race)
python3 -B tests/test_phx_v2_startup.py -v          # 44 tests, pseudo-environment + real LiveIO adapter
python3 -B tests/test_v2_startup_stage.py -v        # configs, install map, protected scripts, package
python3 -B tests/test_upstream34_layout.py -v
make check-arch KERNEL_SDK=<MacKernelSDK>
make kext-v2-compile KERNEL_SDK=<MacKernelSDK>
make kext-v2-bundle KERNEL_SDK=<MacKernelSDK>
python3 -B tools/v2_startup_stage.py <staging dir> [--kernel-sdk <MacKernelSDK>]
```

`make test` stops at `tests/test_build34_dcn_render_write.py` on this baseline: its
`tools/build34_dcn_render_write_stage.py` INPUTS still pin `src/nmplugin/NVMTLDevice.m` at `5cc8292a…`, but
the committed file is `375b439e…` (changed by `4592a7e`, after the stage's last update `213dc68`). That
failure is pre-existing at `8b43eba` and unrelated to startup/diagnostics; every other `make test` recipe
command passes.

## Live cold-boot acceptance (coordinator, after the existing live acceptance)

The owner has already accepted build 36 offscreen (Vulkan fence/readback, 256 MiB High-UMA, no
fault/fallback). The remaining acceptance is the automatic startup path itself. This is the exact sequence
to run, supervised, on a cold boot; nothing in this repository performs it.

1. **Baseline before the trial** (read-only): `kmutil showloaded -b org.drip.PhxBringup` (expect
   `701B7D47-69B9-35C5-BC47-F36AA7287DBB`, build 36), `ioreg -l -n PhxBringup -r | grep -E
   'phx-build|phx-stage'`, `sysctl -n debug.phx_pm_state debug.phx_pm_dpm_min debug.phx_pm_dpm_max`,
   `sysctl -n debug.phx_hang_kills debug.phx_soft_resets`, `ioreg -rc NMXAccel -d0`. Keep a full EFI backup
   and the exact rollback command before touching `OC/Kexts`.
2. **Control reproduction** (Live-Verified Baseline Rule): build the baseline `8b43eba` v2 kext with the same
   reviewed SDK in a clean worktree and confirm it reproduces the live binary/UUID before installing the
   candidate; then install only the isolated delta (this branch's kext).
3. **Install the staged package** into the owner-private pre-login location `/Users/Shared/phx-v2`
   following `install-map.json` (root 0700; `HOME` for the protected scripts is that root); install the
   launchd template only after the owner approves it. The trial install uses
   `startup-config.trial.json` (`expect_build: 36`); the stable build 34 entry keeps
   `startup-config.build34.json`. Both use `hidpi: "explicit"` with `phxfbhires` in the boot-args **or** a
   `sealed_contract` prepared in an EARLIER boot for the current boot-args digest.
4. **Cold boot.** The job runs once. Expected in `/var/log/phxv2startup.log` (JSON): phases service →
   sysctls registered → hidpi → queues → pm (`DPM 800..2700`) → claim window → claim verified;
   `pm_before` shows `state=1, dpm 0..0` with valid temperature/power; journal outcome `started`.
5. **Verify** (read-only): `ioreg -l -n PhxBringup -r | grep phx-startup` shows service+compute+gfx+PM+claimed;
   `sysctl debug.phx_pm_state/dpm_min/dpm_max` = 1 / 800 / 2700;
   `sysctl debug.phx_wait_timeouts` is readable and 0; `ioreg -rc NMXAccel -d0` present before login;
   `debug.phx_hang_kills = debug.phx_soft_resets = 0`; `phxctl fault` reports `valid: 0`. Confirm the PM
   daemon saw `--pm-ready` exit 0 rather than applying policy on `state=1` alone.
6. **Existing offscreen check**: rerun the accepted `vkprobe` (256/256 readback, fence signalled) and the
   256 MiB High-UMA alloc/free with no fault/fallback.

Failure criteria and rollback:

* identity/geometry/ABI mismatch, stale HiDPI contract, `debug.phx_wait_timeouts` not registered after
  HELLO, partial/lost/disappeared queue contract, an active accelerator without a contract, PM never
  reaching a valid DPM range, a missed claim window, `phxboot-off` present, claim refused by selector 113,
  or any fault bit → the runner records `failed` and does **not** claim; the boot stays closed (no retry).
  Rollback is a reboot; the tool changes no persisted state.
* after a failed claim: do not retry in the same boot (kernel CAS once per boot); verify and reboot.
* to remove the candidate: restore the full EFI backup (`OC/Kexts/PhxBringup.kext` and the rest), reboot,
  confirm the baseline UUID is loaded again. The startup tool never touches EFI/NVRAM/launchd, so no other
  rollback exists.

## Reuse, upstream and licenses

| item | source | pinned | license | local adaptation |
| --- | --- | --- | --- | --- |
| mesboot, phxctl, `full.sh`, `bringup5.sh`, `mes_v11_api_def.h`, `csb_gfx11.h` | nullarc upstream `tools/phxctl` | `9dd76b604fca5e0125bd3caa5723df0f611ff27f` (materialized by `tools/upstream34_layout/build.py`) | MIT OR GPL-2.0-only (LICENSE, LICENSES/, THIRD_PARTY_NOTICES shipped in the package) | build 34 **and** v2 build 36 admission (same geometry/reserved-region plan, double identity check), `hello`, `layout` JSON with build/stage, `fault` selector 114 |
| protected `full.sh`/`bringup5.sh` (supervision gate replacing the reboot arming and `killall shutdown`) | local `tools/build34_exact_bootstrap_once.py` (`stage_full`, `stage_bringup`) | branch baseline `8b43eba` | MIT | the staged scripts are regenerated by that exact transform and re-verified by the runner before execution |
| once-per-boot private journal semantics (`flock`, owner-only, `O_NOFOLLOW`, fsync, terminal decision) | local `tools/build34_startup_recovery.py` (`StartupRecovery`) | branch baseline `8b43eba` | MIT | reduced to one record per boot for a daily startup, same I/O rules |
| startup host/preflight contracts and supervised ordering | local `tools/build34_startup_host.py`, `tools/build34_startup_preflight.py` | `8b43eba` | MIT | same explicit-config/supervised pattern; no sealed owner files are copied |
| pre-login claim-window evidence (framebuffer, panel-opened `IOFramebufferUserClient`, console user, `phxboot-off` kill switch) | live `phxboot.sh` behavior (read-only reference, no code ported) | live build-36 host | MIT | reimplemented as a read-only `claim_window()` probe with a bounded wait; a missed window is refused, `LaunchOnlyOnce` is not proof |
| watchdog stages, queue history/generation, soft reset, VMID lender/GPUVM binding | local `src/phxbringup/core/sched/*`, `core/vm/gpuvm.*` | `8b43eba` | MIT (core) | capture points added at stage 1/2/3, soft reset and wait timeout; no behavior change on the healthy path |
| process telemetry name resolution | local `src/phxbringup/PhxTelemetry.h`, `v2/PhxBringupService.*` | `8b43eba` | MIT | bounded copy at capture under the existing lock rank |
| PM readiness and DPM window | local `core/ip/smu13.cpp`, live build-36 evidence | `8b43eba` + acceptance report | MIT (core) | readiness test moved to the startup contract (DPM range); no kernel retry added |
| job-timeout capture-before-recovery design | Linux amdgpu (`amdgpu_job.c`, `amdgpu_device.c`) and Mesa/RADV fence-wait paths — **behavioral reference only, no code ported** | none (no fixed commit claim) | GPL-2.0 / MIT respectively | reimplemented with this repository's primitives (`gpuLock`, queue history, VMID lender) |

Evidence: `/Users/zhazhatao/nullarc-build36-accept-20261203/REPORT.md` and `logs/` (live build 36, DPM
0→800..2700 after adoption, vkprobe 256/256, 256 MiB High-UMA, zero faults). Offline evidence for this
branch: `tests/core/test_fault_capture.cpp`, `tests/test_phx_v2_startup.py`,
`tests/test_upstream34_layout.py`, and the staging manifest.

## Not done here

No kext was installed, loaded or signed with a real identity; no EFI, NVRAM, launchd or boot-args change; no
GPU submission or hardware trial; no reboot. `src/phxbringup/PhxBringup.cpp` (baseline `81f45aa2…`) is
untouched, and withdrawn build 41/42 remain out of scope.

## Offline delivery (this branch)

`build/v2-startup-package-delivery` was staged with the reviewed MacKernelSDK from the clean branch head
that adds this section; its `manifest.json` records that commit as `repo_head`. The candidate
`PhxBringup.kext` binary SHA-256 is
`961f34561fff48778fcb2a210ceda66a4ed6f9a5dc82a9a15d535f8912e728fa` (Info.plist
`05d17cf6d755730497021298d4f57153066d4d64228fdcf28e358b61a82375a5`); a live kext UUID exists only after
the owner installs it, so the running baseline UUID remains `701B7D47-69B9-35C5-BC47-F36AA7287DBB` (build
36) until then. The package is not installed and performed no hardware, EFI, NVRAM or launchd action;
`manifest.json` hashes all 30 files, both configurations and the protected scripts. Trial entry:
`startup-config.trial.json` (`expect_build` 36); production entry: `startup-config.build34.json` (34).
