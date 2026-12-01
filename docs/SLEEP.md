# Sleep on Phoenix laptops: hibernation (S4)

Phoenix / Hawk Point laptops ship with Modern Standby only. The firmware has no working S3 (the DSDT carries the S3
package under the name `XS3`, and a forced S3 never wakes). What does work is hibernation: macOS writes the memory
image, the machine powers off, and the next power-on restores the session, GPU included.

Verified on a MECHREVO WUJIE15XA (Ryzen 7 8745HS, Radeon 780M, macOS 26.7): sleep from the Apple menu or by closing
the lid, power button to wake, the desktop is back with every window about 2 s after the kernel has resumed.

## What each piece does

| Piece | Why |
|---|---|
| ACPI patch `XS3_` -> `_S3_` (DSDT, count 1) | Without an `_S3` object the platform expert reports "sleep unsupported" and every sleep request ends in `System sleep prevented by kPMPCIUnsupported`. S3 itself is never entered. |
| `PhxSleepPolicy.kext` (src/sleeppolicy), injected right after Lilu | X86PlatformPlugin's sleep policy answers "deep idle" (S3) even with `hibernatemode 25`. `IOPMrootDomain` takes one policy handler, first come first served; this one answers "hibernate" when hibernation is on and aborts the sleep otherwise. It also copies the hibernation key (`IOHibernateRTCVariables`) to NVRAM from its own `setPowerState(0)`: on a PC nothing stores it, and `boot.efi` then fails with `EB|H:FAIL`. |
| OpenCore `Misc > Boot > HibernateMode = Auto`, `HibernateSkipsPicker = true` | OpenCore hands the key to `boot.efi` and goes straight to the wake. |
| `pmset -a hibernatemode 25 standby 0 autopoweroff 0 powernap 0` | Hibernate at once; nothing else is supported. |
| `PhxSleepPolicy.kext`, once the ACPI EC driver is up | Evaluates the embedded controller's `_REG(3, 1)` (found by `_HID` PNP0C09). macOS' ACPI interpreter runs `_REG(EmbeddedControl, 1)` only for OperationRegions of that space and not the "orphan" EC `_REG` that Linux and Windows run: on an ACEMAGIC RX16 every EC field is in a SystemMemory window, so `_REG` never ran, `OSFG` ("ACPI OS present") stayed 0 and the EC handled the lid itself (backlight off, no `_Q0C`/`_Q0D`, no clamshell sleep). Where macOS did run it, this repeats the same call. The boot-arg `-phxsleepnoecreg` skips it. |
| `PhxSleepPolicy.kext`, two seconds after every wake | Evaluates the embedded controller's `_REG(3, 1)` again (the EC is found by its `_HID`, PNP0C09). The EC has been through a power cycle and is back in its non-ACPI mode: it raises no queries, so a second lid close does nothing and the brightness keys are dead, while keys the keyboard controller reports itself still work. On the WUJIE15XA the firmware repeats `XSEC = OSEC` only in `_WAK(4)`, which macOS does not pass on this path. `debug.phxsleep_ecreg` counts the evaluations, `debug.phxsleep_ecreg_last` is the last result, writing 1 to `debug.phxsleep_ecreg_now` runs it by hand. |
| PhxBringup, PhxAMDFB, NMXAccel (this branch) | Hold GPU submissions over the sleep, drop stale VMID bindings, open IOFramebuffer's paging gate, close the display machine's pending mode change. |
| `tools/phxwake/phxresume.py setup` (only with a boot menu in front of OpenCore) | A wake from hibernation is a cold boot, so a menu that comes first would show up on every wake. With a menu that implements the Boot Loader Interface (Limine, systemd-boot), `setup` records the entry this macOS was started from (`LoaderEntrySelected`); `phxwaked` writes `LoaderEntryOneShot` = that entry and `LoaderConfigTimeoutOneShot` = `menu-disabled` (a one-shot `0` would show the menu with no timeout) when the system goes to sleep (only when PhxSleepPolicy makes it a hibernation), so the menu starts it once without showing up, and deletes both after the wake or an aborted sleep. Without the interface, `--mode bootnext` adds a firmware option `Boot####` (not in `BootOrder`) for the OpenCore whose config has `HibernateMode` and sets UEFI `BootNext`; that needs `RequestBootVarRouting` off, since with it OpenCore moves every `Boot*` variable macOS writes into its own namespace. Record: `/usr/local/etc/phxwake-resume`; `status`, `remove`. |
| `tools/phxwake` (`phxwaked` + `phxwake.sh`, LaunchDaemon) | After every wake: run the GPU bring-up again when `GRBM_STATUS` reads 0, then `debug.phxfb_wake=1` and `debug.nvaccelfb=9`. |

## Order of events

Sleep: priority notifications -> `IOHibernateSystemSleep()` creates the key -> drivers power down (PhxBringup drains and
holds submissions; PhxSleepPolicy copies the key) -> `IOHibernateSystemHasSlept()` stores `boot-image` and syncs NVRAM ->
image written -> power off.

Wake: OpenCore -> `boot.efi` restores the image -> kernel resumes, GPU in its power-on state, WindowServer waits in
IOFramebuffer's gate and Metal clients wait in `gpuSubmit()` -> `phxwaked` runs the bring-up (about 3 s) -> queues adopted,
submissions released -> gate opened, accelerator enabled -> the desktop is drawn again.

## Limits and notes

- Waking needs the power button (or lid plus power button); it is a cold start of the firmware.
- Do not test with `-v` or `debug=0x100`: the machine hung on the way into sleep with them.
- With the GPU switched off (`phxboot-off`) the boot display `.Display_boot` prevents system sleep altogether.
- HibernationFixup 1.5.4 did not store the key on macOS 26.7; it is not needed with PhxSleepPolicy.
- A sleep that fails half-way can leave an MT7922 Wi-Fi/Bluetooth card dead until the machine has been fully drained
  (shut down, unplug, hold the power button for 20 s). Reboots alone do not reset it.
- USB controllers come back with MSI enabled; anything that changed their interrupt mode has to redo it after the wake.

## This fork (build34): what is ported, and what is not verified

Everything above is upstream's record (MECHREVO WUJIE15XA, ACEMAGIC RX16). **Nothing here has been run on hardware
on this branch**: `PhxSleepPolicy`, the two PhxAccel sysctls, `tools/phxwake` and the `--with-s4-sleep` staging patch
are an offline port, compile- and unit-tested only. The desktop resume PR #20 describes has **not** been observed on
the build34 stack.

Two things differ from upstream's machine and both matter for a wake. Both are handled here, by code that is
**offline-verified only (not yet hardware-verified in a live S4 cycle)**: unit-tested against the real bodies, built
and disassembled, never run through a sleep on this stack.

### 1. The high-UMA pool (`debug.phx_uma_vram = 2`) is saved into the image and written back

Upstream's statement "buffer objects need no saving: every BO is an `IOBufferMemoryDescriptor` in system memory" is
true of upstream's driver and of the *ordinary* build34 BO path. It is not true of a build34 high-UMA BO
(`b.uma == true`, `md == nullptr`), whose backing is a slot of `PhxUmaPool` inside the firmware UMA carve-out: the
carve-out is not part of the image XNU writes. `--with-s4-sleep` carries it:

| When | What |
|---|---|
| `setPowerState(0)`, after the GPU has drained and submissions are held | Every live slot is copied, in 2 MiB pieces through a write-combining mapping, into an `IOBufferMemoryDescriptor`. That is kernel memory, so it goes into the hibernation image with everything else. Before each piece is read, `hdpFlush()` and `mfence`, so what the GPU last wrote is in the carve-out. |
| The gfx `adoptQueue()` (the last thing the bring-up does), before submissions are released | Each saved range is copied back into the carve-out, and **before each piece's mapping is released** every 64-byte line just written is `clflush`ed, then `mfence`, `sfence`, then `hdpFlush()`. A high-UMA leaf PTE is `SYSTEM=0 / SNOOPED=0`: the GPU does not snoop the CPU caches, so a dirty line left behind would be evicted later over the restored data (the corruption `zeroUmaRange()` showed). Only then is `suspended` cleared. |

The pool's own records are kernel memory and come back with the image, so after the wake they and the carve-out
agree. Nothing is tripped, nothing falls back: a session with high-UMA BOs live resumes with them intact.

**Fail closed.** A save or restore that cannot complete never leaves the pool half-true. If the live slots are over
the cap, or a system-memory copy or a mapping cannot be had, every copy is released, the pool is tripped
(`umaPool.tripFault()`) and every page-table entry of every client context that points into the high-UMA window is
cleared and the TLB flushed, so the GPU takes a real VM fault on the next access to a high-UMA BO instead of
reading what the firmware left in the carve-out. `debug.phx_uma_vram_faults` and `debug.phx_s4_uma_fails` show it.

**No slot changes while held.** `umaAlloc()` refuses while suspended (the request falls back to system memory, as
when the pool is full). `umaFree()` marks the slot and returns at once: it stays allocated, is saved and restored
like any other, and is given back once the hold has ended. The save lists the slots from a table the driver keeps
(`s4Slots`, indexed by the pool's own slot index) rather than from `PhxUmaPool`'s private records, so
`PhxUmaPool.h` and the control build are untouched.

**Locking.** The order is unchanged (client lock -> `gpuLock` -> `umaLock`). Nothing that can sleep runs under
`gpuLock` or `umaLock`: not a descriptor allocation, a mapping, a copy or `IOSleep`. `adoptQueue()` lets go of
`gpuLock` for the restore and takes it again to publish the release, as the hold was published; `suspended` keeps
every submitter parked through the gap.

| Sysctl | | |
|---|---|---|
| `debug.phx_s4_uma_cap_mb` | read-write, default **2048** | System RAM in MiB the copies may take. `0` = do not save: the pool is tripped at the sleep instead. |
| `debug.phx_s4_uma_saved_bos` | read-only | Slots saved at the last sleep (what is held after a repeated sleep). |
| `debug.phx_s4_uma_saved_bytes` | read-only | Bytes saved at the last sleep. |
| `debug.phx_s4_uma_restored_bos` | read-only | Slots restored at the last wake. |
| `debug.phx_s4_uma_fails` | read-only | Save or restore failures. Each tripped the pool and cleared every high-UMA mapping. |
| `debug.phx_s4_abort` | write `1` | The wake found the GPU still up, so no power was lost: the copies are released, the hold ends and nothing is restored. `tools/phxwake/phxwake.sh` writes it. |

The live stack's pool is 3776 MiB, larger than the default cap: on the live machine, a sleep with more than 2048 MiB
of high-UMA slots live fails closed (the pool is tripped, the session resumes on system memory for new allocations).
Raise the cap before the first hardware trial only if the image has room for it: the copies are wired kernel memory
for as long as the sleep lasts, and the hibernation image grows by the same amount.

A slot that is quarantined is not restored: the GPU may still be writing it, and the pool will not give it out again.

### 2. Zero-copy scanout (`debug.phxfb_zerocopy = 1`): re-armed lazily by the next flip

At the sleep `PhxAMDFB::setPowerState(0)` runs `curDisableImmediate()` and `zcHome(true)`: contexts cleared, aperture
restored, `fZcArmed = false`. The DCN's programming is lost with the power, and the two flags
(`debug.phxfb_zerocopy`, `debug.nvaccel_iop_flip`) stay on. **Nothing re-arms it eagerly.** `forceWake()` makes no
DCN write, and `phxwake.sh` adds none: on a GPU that has just come back from a power cycle an eager re-arm would be
an untested register write, and the framebuffer already has a safe path.

The safe path is the flip's: `zcFlip()` calls `zcArm()` lazily, so the **first flip after the wake** re-arms zero-copy
against the re-adopted GPU and, if `zcArm()` refuses, falls back to a copy. The framebuffer's `zcHomeLocked()` returns
before it reads any fault status while disarmed, so a wake cannot latch `fZcTripped`. The expected result on
hardware is zero-copy again after one or two flips; a copied panel that never goes back to zero-copy is the sign that
`zcArm()` is refusing, and that is what to look at, not a failure of the display.

| Sysctl | | |
|---|---|---|
| `debug.phxfb_zc_state` | read-only | `0` disarmed, `1` armed, `2` tripped. |
| `debug.phxfb_zc_arm_refused` | read-only | Times `zcArm()` refused. It climbs after a wake if the lazy re-arm is not getting through. |
| `debug.phxfb_zc_flips`, `debug.phxfb_zc_fallbacks`, `debug.phxfb_zc_faults` | read-only | As before: flips that scanned out directly, that fell back to a copy, DCN faults. |

`zcFlip()` reads the DCN's fault status itself, and when a flip sees a fault it trips the framebuffer and clears
`debug.phxfb_zerocopy`. The guard in `tools/phxwake/phxwake.sh` is the backstop for a fault no flip reports, and it
mirrors `phxboot.sh`'s boot watch: it writes no display register, it only ever takes the two flags away, and it never
*sets* zero-copy. In `/var/log/phxwake.log`:

- `zero-copy before: faults N, state S, flips F, fallbacks B`, read before the wake's bring-up, and `zero-copy after`
  once the gate has been opened: the four counters on both sides of the bring-up.
- **`zc_faults` grew across the wake: `debug.phxfb_zerocopy=0 debug.nvaccel_iop_flip=0`**, and the log line says so
  (`zero-copy at wake: DCN faults went 0 -> 1, ...`). The panel is copied from then on. A count that was already
  there and did not grow is left alone: `phxboot.sh`'s own runtime watcher deals with a standing fault. A reading
  that is not a number (`n/a`: no such sysctl) is not compared.
- The re-arm is on the **first flip after the wake**, which is after the script has returned, so a fault of that
  re-arm cannot be in the readings above. A detached watch keeps reading for 60 s (every 3 s), and takes the flags
  away the same way (`zero-copy watch: DCN faults went ...`). It ends earlier once flips have come and the panel has
  gone still (`zero-copy watch: flipped and then still, no fault`), and is not started at all with zero-copy off
  (`zero-copy watch: not started`). The script itself returns as soon as the gate is open; `phxwaked` is free.

Do not add an eager `zcArm()`, `debug.phxfb_zerocopy=1` or `debug.phxfb_hwcursor=1` to `phxwake.sh` without a
hardware trial: `tests/test_phxaccel_s4_wake.py` pins that `forceWake()` touches none of it, and
`tests/test_phxwake.py` runs the script and pins every write it can make.

### 3. `phxwake.sh` and the fork's bring-up path

The PR's script assumes upstream's tree. Against this fork:

| PR #20 assumes | This fork | Status |
|---|---|---|
| `/Users/Shared/gpu/full.sh kiqsched` with `MC=1 CS=1 ADOPT=1 GFX=1 AG=1` | `tools/phxctl/full.sh` is installed to the same `$G/full.sh` by the fork's installer; `phxboot.sh` uses the identical line | **Matches.** |
| `phxctl` at `$G/phxctl/phxctl` | same | **Matches.** |
| `debug.phxbos_flush=0` | exists in build34 (`gBosFlush`) | **Matches.** |
| `ioreg -rc NMXAccel`, `debug.nvaccel_iop_ok` | exist | **Matches.** |
| kill switch `$G/phxboot-off` | same file | **Matches.** |
| `$P smu 0x1b 800` (clock cap) | `0x1b` is `PHX_PPSMC_SetSoftMaxGfxClk`, in the baseline `doDbgSmu` allow-list (no flag needed) | **Matches.** |
| **`bringup5.sh` / `phxctl layout` admission** | the fork's `bringup5.sh` refuses to run unless `phxctl layout` returns the exact build34 TOC/TMR layout (exit 75 otherwise), and arms a 3-minute reboot watchdog | **Not referenced by `phxwake.sh`.** |

Notes on the last two rows:

- `full.sh` in this fork is the wrapper that `bringup5.sh`-style admission expects to sit behind; a wake is a
  *re-run of the bring-up on a GPU in its power-on state*, which is exactly what `phxboot` does at boot, so the
  admission and the watchdog apply unchanged. `phxwake.sh` relies on `full.sh` to do that, and does not bypass it.
- `killall shutdown` in `phxwake.sh` cancels the watchdog `full.sh` arms. **This kills every pending `shutdown` on
  the system**, including one another agent scheduled; on the live machine `phxboot.sh` itself uses `shutdown -r +3`
  the same way, so the behaviour matches the fork's own convention, but be aware of it.
- `phxresume.py` needs **no** build34 awareness: it only reads `debug.phxsleep_installed`, `nvram`, `diskutil` and
  the ESP's `config.plist`; it never touches `bringup5.sh`, `phxctl` or the GPU. The one coupling is
  `hibernating_boot()`, which requires `PhxSleepPolicy`'s sysctl to read `1` — i.e. the policy must have won the
  handler race, or `setup` refuses.

### A sleep called off

`--with-s4-sleep` holds submissions from `setPowerState(0)` until the gfx queue is adopted again. A hibernation that is
called off after that point (the image is not written, the machine does not power off) never re-adopts the queues,
so without help the hold would last until a reboot. `phxwake.sh` finds the GPU still up (`GRBM_STATUS` is not 0),
writes `debug.phx_s4_abort=1`, and the kext releases the copies, ends the hold and wakes the sleepers without
restoring and without reading a register (the carve-out never lost its contents).

## First hardware trial checklist

Nothing below has been run. The first S4 cycle on this stack is an experiment with a rollback, not a confirmation.
Stage the kext with `--with-s4-sleep`, keep the EFI backup from `tools/vcn_uma_power_trial.py`, and read:

Before the sleep (with a Metal client holding high-UMA BOs):

- `sysctl debug.phx_uma_vram debug.phx_uma_vram_bytes` — the pool is live (`phx_uma_vram` is `2`), and how
  many bytes are in it against the cap.
- `sysctl debug.phx_s4_uma_cap_mb debug.phx_s4_uma_fails debug.phx_s4_uma_saved_bos` — the cap as staged, and
  both counters at 0.
- `sysctl debug.phxfb_zc_state debug.phxfb_zc_flips debug.phxfb_zc_fallbacks debug.phxfb_zc_faults
  debug.phxfb_zc_arm_refused debug.phxfb_zerocopy` — zero-copy on (`zerocopy` is 1, `zc_state` is 0 or 1), and
  where the counters stand. The wake guard takes its own baseline of `zc_faults` when it runs.
- `grep -c . /var/log/phxwake.log` — the lines to compare the next wake's output against.

After the wake:

- `sysctl debug.phx_s4_uma_saved_bos debug.phx_s4_uma_saved_bytes debug.phx_s4_uma_restored_bos
  debug.phx_s4_uma_fails` — `saved_bos == restored_bos`, `saved_bytes` within the cap, `fails == 0`. `fails` above
  0 means the pool was tripped: the session is on system memory for new allocations and the high-UMA BOs that were
  live are not to be trusted.
- `sysctl debug.phx_uma_vram_faults` — still what it was: no new fault from the wake.
- `tail -n 20 /var/log/phxwake.log` — `zero-copy before`, `zero-copy after`, and how the watch ended. Expected:
  `zc_faults` the same in both lines, and `zero-copy watch: flipped and then still, no fault`. A line
  `zero-copy at wake: DCN faults went a -> b` or `zero-copy watch: DCN faults went a -> b` means the fault came
  with the wake and the guard has dropped the flags (`... the flag could not be dropped` if the write was refused).
  `zero-copy watch: 60 s are up` is not a failure: nothing moved on the panel for a minute.
- `sysctl debug.phxfb_zc_state debug.phxfb_zc_flips debug.phxfb_zc_fallbacks debug.phxfb_zc_faults
  debug.phxfb_zc_arm_refused debug.phxfb_zerocopy` — `zc_state` should reach `1` (armed) after the first flips,
  `zc_flips` should climb, `zc_fallbacks` should stop climbing, `zc_arm_refused` should stay at 0. `zc_faults`
  should be what it was before the sleep. If it grew and `phxfb_zerocopy` reads `0`, the display was served by
  copy from the wake on: safe, and the wake's DCN programming is what to look at, not the high-UMA restore.
- The desktop: a correct picture, not corruption. If `fails == 0` and the picture is wrong, stop: that is the case
  the offline tests cannot see, and the `clflush` ordering in the disassembly is the first thing to doubt.

Then a second sleep in the same session, and a sleep called off (sleep, wake the machine before the image is written),
to see `phx_s4_abort` end the hold.
