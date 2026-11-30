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

Two things differ from upstream's machine and both matter for a wake:

### 1. The high-UMA pool (`debug.phx_uma_vram = 2`) does not survive the power-off

Upstream's statement "buffer objects need no saving: every BO is an `IOBufferMemoryDescriptor` in system memory" is
true of upstream's driver and of the *ordinary* build34 BO path. It is **not** true of a build34 high-UMA BO
(`b.uma == true`, `md == nullptr`), whose backing is a slot of `PhxUmaPool` inside the firmware UMA carve-out.

| What | Across S4 | Why |
|---|---|---|
| Client page tables (`c.chunk[]`), PTEs, `Bo`/`Map` records, `vm[]`, `hwv[]`, `gSeq` | **Restored** | Kernel memory, in the image. |
| Hardware VMID page-table base registers | **Lost**, re-programmed | `adoptQueue()` drops every `vm[i].hw`, the next `vmBind()` writes the bases again. |
| Ring, write-back, fence scratch, GART/PSP firmware in BAR0 | **Lost**, re-created | `phxwake.sh` runs the bring-up again, which re-adopts the queues. |
| **DRAM contents of every live high-UMA slot** | **LOST, and nothing in the port re-creates them** | The carve-out is not part of the image XNU writes. |
| `PhxUmaPool` records (`ownerId`, `serial`, `range`, `nextSerial_`) | **Restored, and stale** | They still say the slots are allocated; nothing marks them invalid. |

Concretely, after a wake from hibernation with high-UMA BOs live:

- The mappings come back **valid**: PTEs still point at the carve-out pages, and `vmBind()` re-programs the bases, so
  the GPU reads and writes those addresses without a fault. The *content* is whatever the firmware left there (on a
  cold power-on, typically zeros or boot-time leftovers). This is a **silent** data loss, not a VM fault: the
  `debug.phx_uma_vram_faults` will not show it.
- The client (RADV/Mesa) believes its VRAM heap is intact: shader-constant buffers, descriptor sets, index/vertex
  buffers, rendered-but-not-presented images allocated in the high-UMA pool are garbage. Expect corrupted rendering or
  GPU hangs, not a clean failure.
- The pool cannot recover by itself: `umaFree()` will release slots as clients close them, so the leak is not
  permanent, but within the restored session every pre-sleep high-UMA BO is suspect.

**What works cleanly:** a session where no high-UMA BO is live at the sleep (all GPU BOs on the ordinary system-memory
path, or no Metal clients at all). That is upstream's configuration. The staging patch does not change the pool and
does not add a suspend hook, so this boundary is architectural and intentional for this port; **do not treat S4 with
`debug.phx_uma_vram = 2` high-UMA BOs live as safe.** The live stack has `debug.phx_uma_vram = 2` (3776 MiB
high-UMA pool) by default, so on the live machine this is the *default* situation once anything allocates there.

A real fix (out of scope for this port) needs the driver to either (a) save live high-UMA slots into the image on
`setPowerState(0)` and restore them after re-adoption, or (b) refuse the sleep / fail affected submissions while a
high-UMA BO is live. Neither is implemented; `setPowerState(0)` in the staged patch only drains and holds.

### 2. Zero-copy scanout (`debug.phxfb_zerocopy = 1`): torn down at sleep, flags left on, never re-armed

The fork's `phxboot.sh` enables DCN 3.1.4 zero-copy *after* the bring-up, once the panel is clean, and the live stack
runs with it on. The ported `phxwake.sh` comes from upstream, which has no zero-copy: it re-runs the bring-up and
writes `debug.phxfb_wake=1` and `debug.nvaccelfb=9`, and nothing else. What that leaves after a wake:

| | At sleep | After the ported wake |
|---|---|---|
| `PhxAMDFB::setPowerState(0)` | `curDisableImmediate()` (cursor off), `zcHome(true)` = **full teardown**: contexts cleared, aperture restored, `fZcArmed = false` | not re-run |
| DCN hardware (VMID slots, HUBP addresses, flat page tables) | lost with the power | **not re-programmed** (`zcArm()` is never called) |
| `debug.phxfb_zerocopy` (`gPhxZeroCopy`) | unchanged | still **1** |
| `debug.nvaccel_iop_flip` (`gIopFlip`) | unchanged | still **1** |
| `debug.phxfb_hwcursor` | unchanged | still **1** if it was on |

So the two flags say "zero-copy on" while the framebuffer is disarmed. The framebuffer's flip path checks `fZcArmed`
first and refuses (counted in `debug.phxfb_zc_fallbacks`, the accelerator then copies: `nvaccel_iop_flip_refused`),
so the expected result is a **copied** panel, which is a working picture. That expectation is from reading the code,
not from a wake: this flag/armed mismatch has not been exercised, and it is the first thing to check on hardware
(`sysctl debug.phxfb_zc_fallbacks` should climb and `debug.nvaccel_iop_ok` should climb with it).

The scan-out surface itself is an IOSurface in **system memory**, so its content is in the image; only the DCN's
programming is gone. If the surface was allocated in the high-UMA pool, section 1 applies to it as well.

**Do not add `debug.phxfb_zerocopy=0/1` or `debug.phxfb_hwcursor=1` to `phxwake.sh` without hardware testing.** A
re-arm would need `zcArm()` to rebuild the flat page tables against the re-adopted GPU and the cursor to be
re-programmed; neither is part of this port, and `forceWake()` deliberately touches neither
(`tests/test_phxaccel_s4_wake.py` pins that).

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
