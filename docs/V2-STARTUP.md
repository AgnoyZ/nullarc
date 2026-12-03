# PhxBringup v2 startup contract and first-fault diagnostics

Status: offline implementation on `phx-v2-autostart-submit-diagnostics` (baseline `8b43eba`), building on
the live build-36 acceptance of 2026-12-03 (`/Users/zhazhatao/nullarc-build36-accept-20261203/REPORT.md`,
logs in that directory). The independent-acceptance pass (`c76d6e8` delivery history preserved) hardened
the startup runner to execute only the audited protected entry, prove the pre-login claim window, use
next-boot sealed-contract semantics and verify lazy sysctl registration, and made the first-fault
diagnostics exact about ticket attribution and publication. A second pass closed the two remaining
cold-boot boundaries: the desktop the panel actually shows (firmware vs PhxAMDFB/M2) now decides the
claim window from per-framebuffer evidence instead of a global client, and `--pm-ready` enforces the
configured build (the trial config requires the v2 contract) with `--boot-state` plus the PR #53
phx-power-tune daemon integrated through an explicit, rollback-ordered gate. A third pass closed the
delivery boundaries those two left: a `pm-gate.conf` path that exists but is unusable (bad format,
missing/relative references, unreadable, non-regular, dangling symlink) now fails closed instead of
falling back to `state==1`, and the cutover persistently disables the old `RunAtLoad` startup labels
(`local.phxboot` and the guardian that shares its private runner) in launchd's override store before a
cold boot, stages the new jobs to the next boot without bootstrapping them, and restores the owner's
config and enable states on rollback. A fourth pass made the documented resealed-contract alternative
actually work for the live options-only boot (`/options phxfb-hidpi=1`, no `phxfbhires`): a supplied
`sealed_contract` that matches this boot's args and names an earlier preparation boot now admits
options-only, while unsealed, mismatched, same-boot, wrong-desktop-mode and unreadable-input cases stay
refused; the cutover backup/rollback also accounts for the gate file. Nothing here was installed,
loaded, run on the GPU, or written to EFI/NVRAM/launchd during the offline work.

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

`tools/phx_v2_startup.py` enforces the order **service → sysctl read-back → HiDPI contract → desktop
classification → compute/gfx adoption → PM readiness (dual queue + DPM range) → pre-login window →
NMXAccel claim**, with read-only identity checks before any write. The desktop classification reads
`ioreg -rc IOFramebuffer -d2`: a PhxAMDFB (M2) panel refuses the candidate before bring-up and is left to
the existing supervised `phxboot.sh`; the firmware framebuffer (`IONDRVFramebuffer`) keeps the firmware
desktop and is the only desktop this delivery claims under. If `phx-startup` is absent (the stable build 34 entry and the accepted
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
| only `/options phxfb-hidpi = 1` | `options-only` (old sealed-contract shape) | **refused** (`stale-hidpi-contract`) unless intentionally resealed: a `sealed_contract` whose digest matches THIS boot and whose `prepared_boot` is an earlier boot admits it |
| neither | `off` | accepted only when HiDPI is configured off |
| sealed contract supplied | digest + next-boot check | refused with `hidpi-contract-digest-mismatch` or `hidpi-contract-same-boot`; an options-only boot with unreadable boot-args is `hidpi-input-unreadable` |

The live ThinkBook boot is options-only (`/options phxfb-hidpi = 1`, no `phxfbhires`), so it is refused
until one of the two owner decisions below is made. The tool never edits boot-args or NVRAM.

* **New candidate:** add `phxfbhires` to the boot-args, set `"hidpi": "explicit"` in the startup config;
* **Resealed contract (supported for the options-only boot without changing boot-args):** regenerate the
  owner-private contract for the current boot-args digest and the preparation boot session, pass it as
  `sealed_contract` (`boot_args_sha256`, `prepared_boot`) and use `"hidpi": "auto"` (or `"explicit"`;
  both are HiDPI-on modes). Sealing follows the existing next-trial semantics: `prepared_boot` is the
  boot the contract was prepared in, and startup requires `boot != prepared_boot` (the boot session id
  after a reboot cannot be known when the contract is sealed). `check_hidpi` admits options-only only
  after BOTH the digest and the different-prepared-boot checks pass; an unsealed, mismatched, same-boot,
  wrong-desktop-mode (`hidpi: "off"`) or unreadable-boot-args observation is still refused. It retains
  the boot-journal anti-reentry.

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
`RunAtLoad`/`LaunchOnlyOnce`, and attributed to the framebuffer that actually owns the panel:

* `LiveIO.claim_window()` parses `ioreg -rc IOFramebuffer -d2` as a tree: every `IOFramebufferUserClient`
  is counted for the framebuffer instance printing it, never globally. The mode is the classes that are
  actually present: `PhxAMDFB` = the M2 panel, `IONDRVFramebuffer` = the firmware desktop.
* **Firmware desktop (supported).** The firmware framebuffer keeps WindowServer. The window requires the
  firmware target's OWN panel client to be open, the console to be readable and not a logged-in desktop,
  and the live `phxboot-off` kill switch absent. A client on another framebuffer is not evidence: the
  wait ends as `claim-window-missed`.
* **PhxAMDFB / M2 (not this delivery).** Under the PhxAMDFB busy hold, claim/arming must complete BEFORE
  WindowServer opens the target panel; `ioreg -rc PhxAMDFB -d2` containing `IOFramebufferUserClient` is
  the existing supervised path's failure condition (`m2_fail`). The candidate therefore fails closed at
  the entry, before bring-up: an open target panel is `m2-panel-open`, a hold that is no longer held is
  `m2-hold-released`, an unreadable `debug.phxfb_hold` is `m2-hold-unknown`, and a still-held window with
  the target panel closed is `m2-supervised-path` — left to the existing supervised `phxboot.sh`, never
  claimed here. Another display's client cannot make the target panel look open or closed.
* An unreadable console (`stat /dev/console` failure) or IORegistry is never treated as pre-login
  evidence: the wait ends as `claim-window-unknown`, distinct from the proven-but-missed window. The
  claim is verified by the claimed contract bit and NMXAccel presence; `mesboot claim` returns 74 when
  selector 113 refuses, so an early claim failure is a failed startup step, not a silent success.

The PM policy daemon is the repository's PR #53 `phx-power-tune` kit (`tools/phx-power-tune`, installed as
`local.nullarc.phx-power-tune`), integrated through the gate file
`/Users/Shared/phx-v2/startup/pm-gate.conf` (plain `KEY=value`, never sourced; it names the runner and the
startup config). Before GPU PM it runs `phx_v2_startup.py --config ... --boot-state` (this boot's journal:
0 ready, 1 failed, 2 pending/running/other-boot, 3 boot unknown) and then `--pm-ready`; GPU PM runs only
when both exit 0. A failed startup refuses at once, a pending one is retried for the wait budget and then
refused. `--pm-ready` is strict about the configured build: `expect_build: 36` (the trial config) requires
the v2 contract — both adopted queues and the contract PM bit, i.e. `state==1` **and** a valid DPM
range — and never falls back to the missing-contract legacy path (the live 701B7D47 probe returned exit 0
with `source=legacy-dpm` and `startup_bits=null`; that result is now `pm-not-ready`,
`startup-contract-missing`). The build-34 configuration keeps the legacy DPM-range rule. A detected build
that does not match the config is `build-not-expected`; an unidentified build is `build-unknown`. The
CPPC tuning stays independent of the GPU gate. A `pm-gate.conf` path that exists but is unusable — bad
format, missing/relative tool or config, unreadable file, non-regular file or dangling symlink — skips
GPU PM instead of downgrading to the legacy gate; only a definitely absent path keeps the original
`state==1` gate, which is what a plain build-34 machine without the v2 package continues to use.
`power-tune/install.sh --stage` installs the files and persistently enables the label for the next boot
without bootstrapping the daemon into the current domain. The staged launchd template documents the same
rule and does not itself apply any PM policy.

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
python3 -B tools/phx_v2_startup.py --config <root>/startup/startup-config.trial.json --boot-state
python3 -B tools/phx_v2_startup.py --config <root>/startup/startup-config.trial.json --status
sudo python3 -B tools/phx_v2_startup.py --config <root>/startup/startup-config.trial.json   # bring-up + PM + claim
```

The package carries `startup-config.trial.json` (`expect_build: 36`) and `startup-config.build34.json`
(`expect_build: 34`, the production entry); they differ only in the admitted build. Both set
`"hidpi": "explicit"`, journal `/var/db/phx-v2-startup`, and the live `phxboot-off` kill switch path.

Exit codes: 0 started / ready-unclaimed / observed / pm-ready / already-started; 2 invalid config;
75 failed/closed/pm-not-ready; 77 root required; `--boot-state` additionally returns 1 for a failed
startup this boot, 2 for pending/running/other-boot, and 3 when the boot identity cannot be read. The
result is one JSON object (phases, observations, `desktop`, `pm_before`, `pm_early`, rollback plan on
failure). The adapter's command paths are the explicit `commands` config values (defaults: absolute
system paths); they are not resolved through PATH or the environment. The staged configs pin the
defaults, and the pseudo-environment tests use this key to run the real runner against fake binaries.

* `tools/v2_startup_stage.py DEST [--kernel-sdk <MacKernelSDK>]` — stages the pinned same-source tools
  (materialized from upstream `9dd76b604fca5e0125bd3caa5723df0f611ff27f` + `layout-fix.patch`, compiled and
  ad-hoc signed), the protected `full.sh`/`bringup5.sh` generated by
  `tools/build34_exact_bootstrap_once.py`, the startup runner and tests, the trial and build-34 configs,
  the launchd template, the cutover tool and its offline test, the PR #53 `tools/phx-power-tune` kit with
  its offline test and the generated `pm-gate.conf`, `install-map.json` (layout, per-file
  destination/mode, the `--boot-state` + `--pm-ready` PM gate, the `power_tune` files, the `cutover`
  contract and the activation/rollback order that keeps `local.phxboot` and `local.phxv2startup` from
  ever running in parallel), this document, the rollback dry run and either the signed `PhxBringup.kext`
  candidate or the exact `make kext-v2-compile`/`kext-v2-bundle` recipe. `manifest.json` hashes every
  file, records the protected-script hashes, the cutover tool/test hashes and the power-tune kit/gate
  hashes, and states `hardware_actions: false`, `installed: false`, `efi_or_nvram_written: false`,
  `launchd_installed: false`. It refuses an existing destination.

* `tools/v2_startup_cutover.py [--root <prefix>] [--launchctl <path>] backup|prepare|rollback|verify` —
  the launchd side of the trial. `backup` records every old startup label's enable/disable and loaded
  state (the old supervisor plus any job whose `ProgramArguments` name the same private python runner,
  which is how the live `local.nullarc.build34-startup-admission` guardian is found), its plist, the
  power-tune script, the owner's power-tune config and any pre-existing `pm-gate.conf`. `prepare` persistently disables and boots out the
  old labels (`launchctl disable`, because their plists are `RunAtLoad=true` and a plain `bootout` is
  undone by the next cold boot), installs the v2 plist and power-tune files, and persistently enables
  only `local.phxv2startup` and `local.nullarc.phx-power-tune` for the next boot: it never calls
  `launchctl bootstrap`, starts no daemon and writes no sysctl. `rollback` disables and boots out the new
  startup label before any reboot, then restores the backed-up plists, power-tune script, owner config
  and gate file (or removes a gate that did not exist) byte-for-byte and every original enable/disable
  state; it deliberately does not run
  `phx-power-tune/uninstall.sh`, which deletes the live PM config. `verify` checks the prepared or
  rolled-back state and prints the explicit backout criteria listed in the install map. The offline test
  simulates two cold boots with a fake launchctl and asserts that the new labels start in the first and
  the old labels in the second (never both), and that the owner's config comes back byte-for-byte.

## Offline gates

```
make test-core                      # 18 core tests, ASan+UBSan (includes test_fault_capture, test_watchdog)
make test-core-tsan                 # 6 TSan tests, including tsan_fault_churn (publication race)
python3 -B tests/test_phx_v2_startup.py -v          # 76 tests: desktop/claim window, PM gate, boot-state, LiveIO, resealed options-only
python3 -B tests/test_v2_startup_stage.py -v        # configs, install map, cutover contract, power-tune gate, package
python3 -B tests/test_v2_startup_cutover.py -v      # 6 tests: two cold boots, fake launchctl, original config restored
make test-phx-power-tune                            # 40 tests: the real daemon entry point, installer, stage mode and gate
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
3. **Install the staged files and cut over launchd** into the owner-private pre-login location
   `/Users/Shared/phx-v2`, following `install-map.json` (root 0700; `HOME` for the protected scripts is
   that root). The trial install uses `startup-config.trial.json` (`expect_build: 36`); the stable build 34
   entry keeps `startup-config.build34.json`. Both are HiDPI-on: add `phxfbhires` to the boot-args and keep
   `hidpi: "explicit"`, **or** keep this machine's options-only boot unchanged and pass a
   `sealed_contract` prepared in an EARLIER boot for the current boot-args digest (supported in both
   `"explicit"` and `"auto"`; the runner admits options-only only after the digest and different-prepared-
   boot checks pass). Follow the install map's `activation_order` in this order and do not reorder:
   install every `files` entry (including `startup/v2_startup_cutover.py`) but **do NOT install
   `power_tune.files` or `power-tune/pm-gate.conf` yet** — they are installed by `prepare` after the
   backup so a pre-existing gate is captured first. Then run
   `sudo python3 /Users/Shared/phx-v2/startup/v2_startup_cutover.py backup --backup <new dir>` (records
   every old startup label's enable/loaded state, its plist, the power-tune script, the owner's config and
   any pre-existing `pm-gate.conf`), then
   `prepare --backup <dir> --package <delivery package>`, then
   `verify --backup <dir> --phase prepared`. `prepare` persistently disables `local.phxboot` and every job
   that shares its private runner (the live `local.nullarc.build34-startup-admission` guardian), boots out
   any loaded copy, stages the v2 plist and power-tune files including the package gate, and enables only
   `local.phxv2startup` and `local.nullarc.phx-power-tune` for the next boot. It never calls
   `launchctl bootstrap` and writes no sysctl: nothing starts on the old kernel or the current desktop.
   Do not run `power-tune/install.sh` without `--stage` during the cutover; its default bootstraps the
   daemon now. The power-tune daemon reads the gate file when it starts at the next boot (the original
   `state==1` gate is kept only when the gate path is definitely absent; an existing-but-unusable gate
   skips GPU PM). **Recovery if prepare (or the file install) exits partway: do NOT reboot.** Run
   `rollback --backup <dir>` first — it restores the backed-up plists, script, config and gate bytes and
   the original enable states — then fix the failing step and run `backup` (fresh) and `prepare` again.
   This delivery supports the firmware desktop only: if `ioreg -rc PhxAMDFB -d0` shows PhxAMDFB, stop —
   the candidate refuses M2 and the existing supervised `phxboot.sh` path owns it.
4. **Replace the candidate kext and read it back cold, before rebooting.** With the full EFI backup from
   step 1 in hand, replace `OC/Kexts/PhxBringup.kext` with the package kext, then read the file back
   (not the running kext) and require all of: binary SHA-256
   `961f34561fff48778fcb2a210ceda66a4ed6f9a5dc82a9a15d535f8912e728fa`, Info.plist
   `05d17cf6d755730497021298d4f57153066d4d64228fdcf28e358b61a82375a5`, `xcrun dwarfdump --uuid` =
   `449631D4-A524-375E-8957-D40671EC73DA`, and `codesign --verify --deep --strict` on the bundle. A
   mismatch means stop and restore the EFI backup; do not boot the candidate. The running baseline UUID
   stays `701B7D47-69B9-35C5-BC47-F36AA7287DBB` until this replacement takes effect at the reboot.
5. **Cold boot.** The job runs once. Expected in `/var/log/phxv2startup.log` (JSON): phases service →
   sysctls registered → hidpi → desktop (`firmware IONDRVFramebuffer`) → queues → pm (`DPM 800..2700`) →
   claim window → claim verified; `pm_before` shows `state=1, dpm 0..0` with valid temperature/power;
   journal outcome `started`. An M2 boot instead records `m2-panel-open` / `m2-hold-released` /
   `m2-hold-unknown` / `m2-supervised-path` and performs no bring-up or claim.
6. **Verify** (read-only): `ioreg -l -n PhxBringup -r | grep phx-startup` shows service+compute+gfx+PM+claimed;
   `sysctl debug.phx_pm_state/dpm_min/dpm_max` = 1 / 800 / 2700;
   `sysctl debug.phx_wait_timeouts` is readable and 0; `ioreg -rc NMXAccel -d0` present before login;
   `debug.phx_hang_kills = debug.phx_soft_resets = 0`; `phxctl fault` reports `valid: 0`. Confirm
   `--boot-state` exits 0 for this boot and `--pm-ready` exits 0 (build 36: `source=contract-bits` with
   both queues and the PM bit) before `/var/log/phx-power-tune.log` shows `v2 gate: pm-ready` and
   `GPU PM OK`; a missing contract, `state=1` with `DPM 0..0`, or a failed startup leaves GPU PM
   skipped while CPPC still applies.
7. **Existing offscreen check**: rerun the accepted `vkprobe` (256/256 readback, fence signalled) and the
   256 MiB High-UMA alloc/free with no fault/fallback.

Failure criteria and rollback:

* identity/geometry/ABI mismatch, stale HiDPI contract (or unreadable boot-args on an options-only boot,
  `hidpi-input-unreadable`), `debug.phx_wait_timeouts` not registered after
  HELLO, partial/lost/disappeared queue contract, an active accelerator without a contract, PM never
  reaching a valid DPM range, a missed (`claim-window-missed`) or unreadable (`claim-window-unknown`)
  window, `phxboot-off` present, claim refused by selector 113, any fault bit, or any M2 refusal
  (`m2-panel-open`, `m2-hold-released`, `m2-hold-unknown`, `m2-supervised-path`) → the runner records
  `failed` and does **not** claim; the boot stays closed (no retry). Rollback is a reboot; the tool
  changes no persisted state.
* a PM gate that is not ready (`startup-contract-missing`, `queues-not-adopted`, `pm-bit-absent`,
  `dpm-not-valid`, `build-not-expected`, `build-unknown`) skips only GPU PM; CPPC stays independent. An
  existing-but-unusable `pm-gate.conf` path (bad format, missing or relative reference, unreadable,
  non-regular file, dangling symlink) also skips GPU PM; only a definitely absent gate path keeps the
  legacy `state==1` gate.
* after a failed claim: do not retry in the same boot (kernel CAS once per boot); verify and reboot.
* to remove the candidate — or whenever `prepare`/the file install exited partway — follow the install
  map's `rollback_order`. **Before the reboot**, run
  `sudo python3 /Users/Shared/phx-v2/startup/v2_startup_cutover.py rollback --backup <dir>`: it
  persistently disables and boots out `local.phxv2startup`, restores the backed-up plists, power-tune
  script, owner config and any pre-existing `pm-gate.conf` byte-for-byte (a gate that did not exist at
  backup is removed), and restores every original enable/disable state (including the old `local.phxboot`
  supervisor and its guardian). Never reboot into a half-cutover state. Do **not** run
  `uninstall.sh --revert-runtime` here:
  it deletes the live PM config, and deletion is not restoration. `verify --phase rolledback` must pass
  (new label disabled, not loaded, all hashes match the backup), then restore the full EFI backup
  (`OC/Kexts/PhxBringup.kext` and the rest) and reboot. After reboot confirm the baseline UUID/build and
  that only the original startup labels ran; never bootstrap an old job beside a new one. The startup
  runner never touches EFI/NVRAM/launchd, so this cutover is the only launchd rollback.

## Reuse, upstream and licenses

| item | source | pinned | license | local adaptation |
| --- | --- | --- | --- | --- |
| mesboot, phxctl, `full.sh`, `bringup5.sh`, `mes_v11_api_def.h`, `csb_gfx11.h` | nullarc upstream `tools/phxctl` | `9dd76b604fca5e0125bd3caa5723df0f611ff27f` (materialized by `tools/upstream34_layout/build.py`) | MIT OR GPL-2.0-only (LICENSE, LICENSES/, THIRD_PARTY_NOTICES shipped in the package) | build 34 **and** v2 build 36 admission (same geometry/reserved-region plan, double identity check), `hello`, `layout` JSON with build/stage, `fault` selector 114 |
| protected `full.sh`/`bringup5.sh` (supervision gate replacing the reboot arming and `killall shutdown`) | local `tools/build34_exact_bootstrap_once.py` (`stage_full`, `stage_bringup`) | branch baseline `8b43eba` | MIT | the staged scripts are regenerated by that exact transform and re-verified by the runner before execution |
| once-per-boot private journal semantics (`flock`, owner-only, `O_NOFOLLOW`, fsync, terminal decision) | local `tools/build34_startup_recovery.py` (`StartupRecovery`) | branch baseline `8b43eba` | MIT | reduced to one record per boot for a daily startup, same I/O rules |
| startup host/preflight contracts and supervised ordering | local `tools/build34_startup_host.py`, `tools/build34_startup_preflight.py` | `8b43eba` | MIT | same explicit-config/supervised pattern; no sealed owner files are copied |
| pre-login claim-window evidence (per-framebuffer `IOFramebufferUserClient`, PhxAMDFB hold/panel rule, console user, `phxboot-off` kill switch) | live `phxboot.sh` and `src/phxaccel/accel/phxagdc.cpp` busy-hold behavior (read-only reference, no code ported) | live build-36 host | MIT | reimplemented as a read-only `claim_window()` probe over `ioreg -rc IOFramebuffer -d2` with a bounded wait; firmware window accepted, M2 refused to the supervised path, unknown observation never pre-login |
| PR #53 phx-power-tune daemon (boot-time #14 GPU PM + #21 PhxCPPC) | repository PR #53 commits `0187601` + `3cb7aa4` | `0187601`, `3cb7aa4` | MIT | minimal v2 gate: `pm-gate.conf` names the runner/config, `--boot-state` + `--pm-ready` before GPU PM, legacy `state==1` only when the gate path is definitely absent (an existing-but-unusable gate skips GPU PM, incl. bad format, missing/relative reference, unreadable, non-regular or dangling symlink), `install.sh --stage` stages without bootstrap, CPPC independent; daemon tests run the real entry point through every gate path |
| watchdog stages, queue history/generation, soft reset, VMID lender/GPUVM binding | local `src/phxbringup/core/sched/*`, `core/vm/gpuvm.*` | `8b43eba` | MIT (core) | capture points added at stage 1/2/3, soft reset and wait timeout; no behavior change on the healthy path |
| process telemetry name resolution | local `src/phxbringup/PhxTelemetry.h`, `v2/PhxBringupService.*` | `8b43eba` | MIT | bounded copy at capture under the existing lock rank |
| PM readiness and DPM window | local `core/ip/smu13.cpp`, live build-36 evidence | `8b43eba` + acceptance report | MIT (core) | readiness test moved to the startup contract (DPM range); no kernel retry added |
| job-timeout capture-before-recovery design | Linux amdgpu (`amdgpu_job.c`, `amdgpu_device.c`) and Mesa/RADV fence-wait paths — **behavioral reference only, no code ported** | none (no fixed commit claim) | GPL-2.0 / MIT respectively | reimplemented with this repository's primitives (`gpuLock`, queue history, VMID lender) |

Evidence: `/Users/zhazhatao/nullarc-build36-accept-20261203/REPORT.md` and `logs/` (live build 36, DPM
0→800..2700 after adoption, vkprobe 256/256, 256 MiB High-UMA, zero faults). Offline evidence for this
branch: `tests/core/test_fault_capture.cpp`, `tests/test_phx_v2_startup.py`,
`tests/test_upstream34_layout.py`, and the staging manifest.

## Artefact identities (do not conflate)

The #28 boot and the earlier build-36 EFI are different artefacts with
different rollback targets. Restoring one when the other is meant leaves a
boot whose kext does not match its startup contract.

| artefact | source commit | binary SHA-256 | UUID | what it is |
|---|---|---|---|---|
| #28 live PhxBringup | `dedb2bc` | `961f34561fff48778fcb2a210ceda66a4ed6f9a5dc82a9a15d535f8912e728fa` | `449631D4-A524-375E-8957-D40671EC73DA` | the boot the owner is running; the packaged PhxBringup **control** and the rollback target for the v2 surface increments |
| pre-#28 build-36 EFI | (older) | — | `701B7D47-69B9-35C5-BC47-F36AA7287DBB` | the earlier build-36 EFI and startup set; **not** a v2-surface rollback target |
| #30 transitional PhxBringup | `1027188` | `0e5458a6772b190206e9b596456017a3950ce152bce8ebf39c660b4f9f5304ac` | `6E0918C4-D3F8-340A-8C05-BD3487D146EC` | a mid-development candidate kept only as a transitional control |
| #30 PhxBringup candidate | this branch HEAD | `6fe4192311a5b58810b6449f893dde9aa3751ca8b8f3a6ea4f6e43f160b439d9` | `74942C6A-2DB9-35AD-88B1-A9D2A13D9AB1` | the shared/async + DCN-lease candidate (not deployable until the A/B) |
| PhxAccel B20053A6 | `d182b769` | `8e677b77caa23f404e3a011ca0648fd839bd6ab9264d8697e27f8e2e70997564` | `B20053A6-6825-3EDF-90AA-3254C1436A68` | the live accelerator; control for the DCN direct-scan candidate |
| PhxAccel DCN candidate | this branch HEAD | `9fc92152a40c21a29ef240a4f40a260c07f01f491127d1642af647697a9d1f6d` | `8632A2AB-2500-3241-876B-F95D46515B15` | the DCN direct-scan + scaled-handoff candidate |

All rebuilds listed here use MacKernelSDK
`3f750085caa17ec3a7880f11c11bf4f48cd6a164`; `tools/build36_surface_package.py
--verify-only` re-reads them from `build/phx30/manifest.json`.

## Not done here

No kext was installed, loaded or signed with a real identity; no EFI, NVRAM, launchd or boot-args change; no
GPU submission or hardware trial; no reboot. `src/phxbringup/PhxBringup.cpp` (baseline `81f45aa2…`) is
untouched, and withdrawn build 41/42 remain out of scope.

## Offline delivery (this branch)

`build/v2-startup-package-delivery` was staged with the reviewed MacKernelSDK from the clean branch head
that adds this section; its `manifest.json` records that commit as `repo_head`. The candidate
`PhxBringup.kext` binary SHA-256 is
`961f34561fff48778fcb2a210ceda66a4ed6f9a5dc82a9a15d535f8912e728fa` (Info.plist
`05d17cf6d755730497021298d4f57153066d4d64228fdcf28e358b61a82375a5`); its Mach-O UUID reads offline as
`449631D4-A524-375E-8957-D40671EC73DA` (`xcrun dwarfdump --uuid`) and becomes the live kext UUID only when
the owner installs it, so the running baseline UUID remains `701B7D47-69B9-35C5-BC47-F36AA7287DBB` (build
36) until then. The candidate kernel is unchanged in this pass, so that offline UUID and both hashes are
reused. The package is not installed and performed no hardware, EFI, NVRAM or launchd action;
`manifest.json` hashes all 40 files, both configurations, the protected scripts, the cutover tool and its
offline test, and the phx-power-tune kit (`power-tune/phx-power-tune.sh`, `install.sh`, `uninstall.sh`, its
plist/config and test, plus the `power-tune/pm-gate.conf` gate that names this package's runner and trial
config). The install map fixes the cutover: `v2_startup_cutover.py backup` records every old startup
label's enable/disable state, its plist, the power-tune script, the owner's config and any pre-existing
gate file; `prepare` persistently disables the old supervisor and the guardian that shares its private
runner (`launchctl disable`, not a bootout that the next cold boot would undo), boots any loaded copy
out, stages the new plist/power files (including the package gate) and enables only the new labels for
the next boot without bootstrapping them; `verify --phase prepared` must pass before the reboot, and a
`prepare` that exits partway is recovered with `rollback --backup` first, never a reboot. The install map
then replaces `OC/Kexts/PhxBringup.kext` and reads the binary SHA-256, Info.plist SHA-256, Mach-O UUID
and codesign result back from the file BEFORE rebooting. Rollback runs `v2_startup_cutover.py rollback`
before the reboot: the new label is disabled and booted out, the plists, power-tune script, owner config
and gate are restored byte-for-byte and the original enable states are restored — never `uninstall.sh`,
which deletes the live PM config — then the EFI backup is restored and the machine rebooted. The two
startup jobs never run beside each other. Trial entry: `startup-config.trial.json` (`expect_build` 36);
production entry: `startup-config.build34.json` (34).
