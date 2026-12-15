# GFXOFF & SDMA6 Audit (Item #73 Stage 1)

Offline, read-only source and history audit of the SDMA 6.0.1 (`gfx1103`) path and the opt-in
`debug.phx_gfxoff` idle controller, plus the Stage 1 hardening and Stage 2 trial criteria.

No live state was mutated for this audit: no EFI/AuxKC/NVRAM change, no sysctl write, no GPU
workload, no `mesboot` execution against hardware. Only read-only `sysctl debug.phx*` baseline
reads were used.

## Evidence taxonomy

Every claim below is tagged as one of:

- **[SRC]** — proven by source in this repository (file:line cited).
- **[LINUX]** — expected from upstream Linux `amdgpu` RDNA3 / SDMA 6.0.1 / GFXOFF behavior. This
  repository does not vendor the Linux kernel source, so these are design expectations, not
  locally re-verified lines.
- **[HYP]** — live-hardware hypothesis, explicitly unverified until Stage 2 on the ThinkBook 16 G6
  AHP (Radeon 780M / gfx1103).

---

## 1. Register and SMU-message map

| Name | BAR0 dword | Bits / values | Used for | Source |
|---|---|---|---|---|
| `RLC_PG_CNTL` | `0xEC43` | bit 0 = `GFX_POWER_GATING_ENABLE`; target `0x1` | GFXOFF arm | [SRC] `gfxoff.h:32`, `gfxoff.cpp:86` |
| `RLC_PG_DELAY_3` | `0xEC78` | GC 11.0.1 default `0x1388` | GFXOFF idle delay | [SRC] `gfxoff.h:34` |
| `RLC_SAFE_MODE` | `0xA980` | write `0x3` enter, `0x1` exit; bit 0 clear = entered | serialize RLC register writes | [SRC] `gfxoff.h:36`, `smu13.cpp:157` |
| `GRBM_STATUS` | `0x2004` (`0x1260+0x0DA4`) | `0` = GC unpowered; live powered values `0x302c` / `0xA800302C` | wait for GFX wake | [SRC] `gfxoff.h:42`, `phxctl.c` `gc_regs`, `docs/stage3-acceleration-plan.md` |
| HDP flush read-back barrier | `0x0DE3` | read after HDP flush; **not** `GRBM_STATUS` | HDP barrier only | [SRC] `backend_iokit.cpp:70`, `docs/BUILD34-VIDEO-DECODE.md:240` |
| `SMU AllowGfxOff` | msg `0x19` | PMFW result `0x01` | allow GFX power-down | [SRC] `gfxoff.h:55` |
| `SMU DisallowGfxOff` | msg `0x1A` | PMFW result `0x01` | wake / hold | [SRC] `gfxoff.h:56` |
| `SDMA0_F32_CNTL` | `0xF89A` (`0xA000+0x589A`) | bit 0 `HALT`; E4a unhalt value `0x08084000` | SDMA0 run/halt | [SRC] `gfxoff.h:44`, `mesboot.c:606`, `docs/stage3-acceleration-plan.md` |
| `SDMA0_CNTL` | `0x127C` (`0x1260+0x001C`) | bit 28 set by Linux resume; Linux value `0x10002440` | CGCG/engine init | [SRC] `gfxoff.h:46`, `mesboot.c:607` |
| `SDMA0_RLC_CGCG_CTRL` | `0x12BC` (`0x1260+0x005C`) | bit 1 `CGCG_INT_ENABLE` | RLC CGCG handshake | [SRC] `gfxoff.h:48`, `smu13.cpp:42`, `mesboot.c:608` |
| `SDMA0_STATUS_REG` | `0x1285` (`0x1260+0x0025`) | bit 11 `CGCG_FENCE`; live full-power value `0x46dee557` (bit 11 = 0) | CGCG diagnostic | [SRC] `gfxoff.h:50`, `mesboot.c:617`, `docs/stage3-acceleration-plan.md` |
| `SDMA0_GFX_RB_CNTL` | `0x12E0` (`0x1260+0x0080`) | E4a ring config `0x841815` | ring diagnostic only | [SRC] `gfxoff.h:52`, `docs/stage3-acceleration-plan.md` |
| `MINOR_PTR_UPDATE` | `0x1315` | WPTR updates only inside `=1 … =0` | full SDMA ring setup (not used in Stage 2) | [SRC] `docs/stage3-acceleration-plan.md` E4a |

Misnomer note: `src/phxbringup/core/ip/gfx11.cpp:41` (`isIdle`) and
`src/phxbringup/core/phx_vm.h:239` still name `0x0DE3` as `GRBM_STATUS`. Stage 1 corrected the
GFXOFF path to `0x2004`; changing `gfx11::isIdle` semantics is out of scope and tracked as a
follow-up (its current bit-31 test is not a hardware idle proof).

---

## 2. Q(a) — Why RLC GFXOFF needs SDMA0 unhalted/initialized

### [SRC] What the code concludes

- `mesboot.c:592-599` states the observed hardware rule: `SDMA0` is loaded by PSP but stays halted
  (`SDMA0_F32_CNTL.HALT = 1`); the RLC asks every engine before coarse-grain clock gating, and a
  halted SDMA never answers. Its `SDMA0_STATUS_REG.CGCG_FENCE` stays 0, `RLC_RLCS_CGCG_REQUEST`
  stays 3 and `RLC_RLCS_CGCG_STATUS` stays `0x24` (both GFX clocks running), regardless of the CGCG
  configuration registers.
- A Ryzen 7 8745HS observation recorded there: clearing HALT and setting `SDMA0_CNTL` bit 28 with no
  ring let firmware idle and answer, dropping idle package power from 6.5 W to 5.8 W and moving
  `RLC_GPM_STAT` from `0x00140016` to Linux's `0x000c001a`.
- v2 did not run this unhalt at boot: `tools/phxctl/full.sh` / startup sets no `MESBOOT_SDMA`
  [SRC], and `src/phxbringup/core/ip/sdma6.cpp` is an inert stub [SRC]. Therefore the live v2
  baseline has SDMA0 halted and any GFXOFF arm must be refused.
- `Gfxoff::tick()` samples `SDMA0_F32_CNTL`, `SDMA0_CNTL`, `SDMA0_RLC_CGCG_CTRL` before arming
  [SRC] `gfxoff.cpp:241-256`; HALT set → `SdmaHalted`, missing bit 28 / bit 1 → `SdmaCgcgNotReady`.

### [LINUX] RDNA3 / SDMA 6 expectation

- GFXOFF entry requires all GC engines idle and clock-gated: the RLC's CGCG/clock-gating sequencer
  requests gating from each engine (GFX, SDMA, others) and waits for acknowledgements. A halted
  SDMA cannot acknowledge, so the GFX clock cannot be gated.
- `sdma_v6_0_gfx_resume` clears `SDMA0_F32_CNTL.HALT` early, sets the engine control bits
  (`SDMA0_CNTL` bit 28 in this code's observation), programs `SDMA0_RLC_CGCG_CTRL.CGCG_INT_ENABLE`,
  and also sets up rings/queues, RPTR/WPTR, doorbells, IH and the per-queue resume registers. Linux
  does not unhalt by writing two registers alone; its full resume state is larger [LINUX].

### Halted vs unhalted behavior without ring/doorbell/IH/MES queues

| State | [SRC] | [LINUX]/[HYP] |
|---|---|---|
| Halted (`F32.HALT=1`) | GFXOFF gate refuses (`SdmaHalted`), `errors` counts once per persistent refusal, no SMU Allow sent. No GS register touched after. | RLC CGCG never completes; allowing GFXOFF anyway would leave the GPU unable to enter the gated state and has caused `CP_STALLED_STAT2 = 0x20` in an earlier trial until `DisallowGfxOff` (`docs/stage3-acceleration-plan.md` E4b). |
| Unhalted, control bits present, no ring | Gate accepts; `SDMA0_STATUS_REG.CGCG_FENCE` may stay 0 because no fence is requested; this bit is published read-only, not a refusal condition. | Idle SDMA firmware should answer the CGCG request without a ring; a ring is only required for copy work, not for the clock-gating handshake. This is the core Stage 2 hypothesis, already hinted by the 8745HS `RLC_GPM_STAT` observation [HYP]. |
| Unhalted, writes dropped / wrong value | Stage 1 now verifies all three writes and re-halts on mismatch (`mesboot.c:610-616`). GFXOFF additionally re-reads the three registers on every arm attempt. | A silently dropped unhalt is indistinguishable from "SDMA running" if unverified; that was an RX16 risk candidate. |

---

## 3. Q(b) — What `MESBOOT_SDMA=1` programs, and the RX16 reset analysis

### [SRC] Exact writes

`tools/phxctl/mesboot.c:600-618` (`sdma_unhalt`, gated by `env_on("MESBOOT_SDMA")` as its first
statement, called from `sched_test()` at `mesboot.c:623`, after `linux_cp_init()` and before MES
queue setup):

1. Read `f32_orig = rd(SEG1(0x589a))`, `cntl_orig = rd(SEG0(0x001c))`,
   `cgcg_orig = rd(SEG0(0x005c))`.
2. Write `SDMA0_F32_CNTL` = `f32_orig & ~1` (clear HALT).
3. Write `SDMA0_CNTL` = `cntl_orig | (1 << 28)`.
4. Write `SDMA0_RLC_CGCG_CTRL` = `cgcg_orig | 2`.
5. Read back all three. If HALT is still set, or bit 28 or bit 1 is missing: write `f32_orig | 1`
   (re-halt) and print `sdma0: unhalt verify failed (...)`, returning without claiming success.
   This readback/re-halt verification is the Stage 1 fix; previously the three writes were
   unverified and the success line printed unconditionally.
6. On success, print `f32_cntl`, `status` and `CGCG_FENCE`.

What it does **not** program: no ring base/size, no RPTR/WPTR writeback, no doorbell, no IH vector,
no `SDMA0_GFX_RB_CNTL`/`IB_CNTL`, no `MINOR_PTR_UPDATE` window, no UTCL1/GB_ADDR_CONFIG rewrite,
no queue teardown/reset path, no firmware reload, no per-platform quirk handling.

### [SRC] Observed evidence

- On a Ryzen 7 8745HS, `MESBOOT_SDMA=1` with only unhalt + bit 28 (per `mesboot.c` comment) reduced
  idle package power 6.5 W → 5.8 W and improved `RLC_GPM_STAT` to Linux's value.
- On an ACEMAGIC RX16 (Ryzen 7 255), the same kind of "SDMA running" trial (per `mesboot.c:598`)
  reset three times in 45 minutes; with SDMA halted no reset was seen. A WUJIE15XA ran 13 hours
  with SDMA running without a reset. The cause was recorded as unknown.
- Earlier E4a successfully executed an SDMA0 `WRITE_LINEAR` only after a fuller setup: firmware
  loaded on TH0/TH1 types 71/72, `F32_CNTL=0x08084000`, `RB_CNTL=0x841815`, `IB_CNTL=0x101`, WPTR
  inside the `MINOR_PTR_UPDATE` window, MC address aperture [SRC] `docs/stage3-acceleration-plan.md`.

### Plausible defects (ranked; all unverified until Stage 2)

1. **[HYP] Unhalted engine without full Linux resume state.** `sdma_v6_0_gfx_resume` sets more
   state than HALT clear + `SDMA0_CNTL` bit 28 + CGCG bit 1: queue/ring registers, RPTR/WPTR,
   doorbell ranges, IH, GB/UTCL1 context and per-instance resume ordering. An SDMA whose clock is
   running but whose resume/teardown state was never initialized can misbehave under clock gating
   or low-power transitions, especially on a firmware revision/BIOS that differs from the 8745HS
   test unit. The RX16 resets could be a missing-init/clock-gating interaction rather than the
   unhalt itself.
2. **[HYP] Platform/firmware/BIOS difference.** RX16 and 8845HS/WUJIE15XA are different APU
   firmware/BIOS combinations. SDMA 6.0.1 microcode/PFWF may reset or expect a handshake sequence
   not reproduced by three DW writes; the same writes could be benign on one platform and racy on
   another. The WUJIE15XA 13-hour run only proves that platform.
3. **[HYP] Old unverified path hid dropped/partial writes.** Before Stage 1, `mesboot.c` wrote all
   three registers and printed success without readback. A partial write (e.g. HALT cleared but
   control bit missing, or timing before PSP/SMU state ready) could leave an inconsistent engine
   state. Stage 1 closes this observable gap; it does not prove absence of hardware-side races.
4. **[HYP] Interaction with `cgPolicy` / clock gating.** With `phx_pm_cg=1`, `cgPolicy` writes
   `0x12BC |= 2` inside RLC safe mode and rewrites the six `kCgRegs` on mismatch. If a previous
   driver version allowed GFXOFF or ran `cgPolicy` against a powered-down/half-initialized SDMA,
   the register writes could land on a parked engine. Stage 1 now skips `cgPolicy` while GFXOFF is
   parked (`smu13.cpp:165-170`), removing that path for Stage 2.
5. **[HYP] No teardown/halt restoration.** `MESBOOT_SDMA=1` leaves SDMA unhalted for the life of
   the boot and provides no safe re-halt on driver stop/suspend/reset. If a later path resets GC or
   unloads the driver while SDMA is running, state can be left inconsistent. For Stage 2, the
   harness must explicitly restore/record the prior `F32_CNTL` and avoid suspend/reset; full SDMA
   lifecycle is future work.

### Why Stage 2 should not repeat RX16 blindly

Stage 2 is a controlled, short, reversible A/B on the target ThinkBook 16 G6 AHP, with a boot-loop
guard, kill-switch, explicit preflight register readback and fault-delta checks. It tests only the
minimal clean unhalt + CGCG-armed idle state under GFXOFF, not DMA copy queues and not long soak
duration. Any reset/fault aborts to `debug.phx_gfxoff=0` and requires re-evaluating the RX16 risk
before further trials.

---

## 4. Q(c) — Making safe unhalt / idle-ready bring-up safer, and preflight diagnostics

### Stage 1 hardening already applied [SRC]

- **Correct GRBM status register**: `kGfxoffRegGrbmStatus = 0x2004` (`gfxoff.h:42`). The previous
  `0x0DE3` poll read the HDP flush barrier, not `GRBM_STATUS`; `0` and `0xFFFFFFFF` are now both
  refused as "not powered" (`gfxoff.cpp:59-83`).
- **SDMA gate widened**: beyond `F32.HALT`, arming now requires `SDMA0_CNTL` bit 28 and
  `SDMA0_RLC_CGCG_CTRL` bit 1 (`gfxoff.cpp:241-257`), matching the Linux resume control bits.
- **RLC arm verification**: safe-mode entry timeout now fails closed (`RlcArmUnverified`), and
  `RLC_PG_CNTL` / `RLC_PG_DELAY_3` are read back after safe-mode exit; mismatch refuses with
  `Faulted` instead of trusting blind writes (`gfxoff.cpp:86-132`).
- **Wake-failure masking fixed**: a failed `DisallowGfxOff`/wake leaves `allowed_ = true` and
  `Refused`; `tick()` now retries the wake and returns `Busy`/`NotReady` instead of flipping back to
  `Allowed` (`gfxoff.cpp:201-213`).
- **PM clock-gating interlock**: `smu13` skips `cgPolicy` (all raw GC register reads/writes,
  including the 16-tick `0xEC48` poll) while GFXOFF is parked (`phx_ip.h`, `smu13.cpp:165-170`,
  `PhxBringupService.cpp:649`). Default-off behavior is unchanged (`gfxoff_.parked()` is a
  lock-free false atomic read).
- **Debug selector guard**: `doDbgDoorbell` now takes `GfxoffGuard` like `doReadRegs`/`doDbgWriteReg`
  (`PhxDebugClient.cpp:167`).
- **Telemetry**: `debug.phx_gfxoff_reason` (0 none, 1 SDMA halted, 2 SDMA CGCG not ready, 3 Disallow
  failed, 4 GFX wake timeout, 5 Allow failed, 6 RLC arm unverified), `phx_gfxoff_entry_us`, and
  read-only SDMA snapshots `phx_gfxoff_sdma_{f32,cntl,cgcg,status,rb_cntl}` (`-1` / all-ones when
  unsampled) (`PhxBringupService.cpp:1671-1704`).
- **mesboot verify/re-halt**: see Q(b).

### Recommended preflight (all read-only) before enabling GFXOFF

Through `phxctl regs` (or `sysctl` after enabling briefly) confirm:

| Check | Expected | Why |
|---|---|---|
| `GRBM_STATUS` `0x2004` | non-zero, plausible (`0x302c`-class, not `0xFFFFFFFF`) | GFX powered and decode sane |
| `SDMA0_F32_CNTL` `0xF89A` | bit 0 = 0 | HALT clear before any AllowGfxOff |
| `SDMA0_CNTL` `0x127C` | bit 28 = 1 | Linux resume control bit |
| `SDMA0_RLC_CGCG_CTRL` `0x12BC` | bit 1 = 1 | CGCG interrupt enable |
| `SDMA0_STATUS_REG` `0x1285` | readable; record bit 11 | diagnostic baseline (not a refusal bit) |
| `SDMA0_GFX_RB_CNTL` `0x12E0` | readable; record value | prove no unexpected ring ownership; no queue touched by Stage 2 |
| `RLC_PG_CNTL` / `RLC_PG_DELAY_3` | `1` / `0x1388` or readable | arm will verify and rewrite under safe mode |
| `phx_pm_cg`, `phx_pm_ms` | record (`1`, `250` on live baseline) | cgPolicy now parked-safe; PM tick cadence governs arming |
| `phx_gfxoff_*` | gate 0, entries 0, state 0 | start clean; `errors`/`wakes` may be historical |
| fault counters | record baseline deltas (`hang_kills`, `soft_resets`, `uma_vram_faults`, `phxfb_zc_faults`, `pm_errors`, `wait_timeouts`) | live `wait_timeouts` is non-zero historically; compare deltas, never assume 0 |

### Recommended bring-up sequence for Stage 2

1. Baseline read-only sample; verify hardware identity/kext build (`kKextBuild=36`, PhxBringup v2).
2. Clean unhalt through one controlled path (`MESBOOT_SDMA=1` at boot, or the debug write selector
   with `phx_gfxoff=0` and immediate readback of the three registers). Do not arm GFXOFF until the
   three writes read back; on failure restore the original `F32_CNTL` and abort.
3. Arm `debug.phx_gfxoff=1` with `phx_gfxoff_ms=500`; expect state `1` then `2`, `entries > 0`,
   `reason=0`, `sdma_ok=1`; if `reason=1/2`, abort (unhalt did not stick or CGCG bits missing).
4. Keep the display on the existing zero-copy DCN path (DCN flips do not touch GC registers and do
   not take `GfxoffGuard` [SRC] `PhxSurfaceShare.cpp` registry-only, `phx_dcn_zerocopy.h` HUBP
   registers), while interactive/app submissions take `GfxoffGuard` and wake the block.
5. Measure 20 s OFF, 20 s ON, 60 s ON soak (idle desktop, no input); record `entries`, `wakes`,
   `reason`, `entry_us`, SDMA snapshots, power/clock/temps, WindowServer PID and fault deltas on
   every phase; always restore gate 0 via trap.

---

## 5. Q(d) — Relationship between the `sdma6.cpp` stub, GFXOFF, and DMA copy queues

### [SRC]

- `src/phxbringup/core/ip/sdma6.cpp` is a pure no-op block: `earlyInit/hwInit/suspend/resume/
  hwFini` all return `Ok`; `isIdle` returns `true`. Its context is a dummy static word. It does
  not program `SDMA0_F32_CNTL`, rings, doorbells, IH or firmware, and `isIdle` is not used as
  hardware evidence by `Gfxoff` (which reads the SDMA0 registers directly). A comment now records
  this explicitly.
- The IP DAG (`ip_table.cpp:13-25`) gives `Sdma6` dependencies `Mes11` and `Psp13`, and binds it
  in `bind780m`; this is lifecycle ordering only, not a working copy engine.
- GFXOFF arming depends on `Gfxoff::ready()` (SMU/GFX/MES blocks Ready, both scheduler queues
  adopted) plus the hardware SDMA0 register gate described above. It does not call any SDMA6 op.
- Real copy queues are required for DMA transfers, not for the RLC CGCG handshake. Linux resumes
  SDMA0 fully because Linux is a complete driver that will use the engine; minimal unhalt + control
  bits are sufficient to let an idle engine answer CGCG if the firmware behaves as on the 8745HS
  observation [HYP].

### Conclusion

- Full SDMA6 rings/IH/queues are **not** required for the Stage 2 GFXOFF gate, and Stage 1 does not
  add them. Only a clean, verified unhalt + required control bits + idle verification is in scope.
- `sdma6.cpp` remains intentionally inert; adding partial bring-up there without teardown, doorbell
  and firmware validation would increase the RX16-class risk. Any future full SDMA copy engine is
  a separate multi-stage project.

---

## 6. Q(e) — Idle timer, 120 Hz zero-copy flips, and active-work interlocks

### Idle timer behavior [SRC]

- `debug.phx_gfxoff_ms` defaults to `500` (controller constant; `Gfxoff::kGfxoffDefaultIdleMs`).
  Shell sysctls are registered separately (`registerGfxoffSysctls`, 15 rows; pinned 66-row table
  untouched).
- PM timer period is `debug.phx_pm_ms` (default `250` ms; clamped ≥50 ms when nonzero; `0` keeps a
  1 s timer but skips SMU step). `gfxoffTick()` runs on every PM tick after `applyTuningInputs`,
  `smu13Tick` (now parked-aware), `refreshSysctls` and `surfaceTick`.
- Arming requires: gate enabled, both scheduler queues adopted, all published submissions retired
  (`retired() >= gSeq`), no holds (`refcount == 0`), VCN not active, no new soft reset, controller
  ready, and `now - lastUseNs >= idleMs` (500 ms). Any hold/VCN/reset/not-idle resets `lastUseNs`.
- Consequence: with a quiet desktop and no GC submissions, `idleMs=500` is satisfied after roughly
  500–750 ms of PM ticks. A 20 s ON phase is far longer than needed; however, any wake hold resets
  the window, so arming may occur multiple times during interactive activity. The harness records
  `entries`, `wakes` and state transitions rather than assuming one arm.

### 120 Hz zero-copy flip cadence [SRC + HYP]

- Measured on the live stack: VBL ≈120.37 Hz, zero-copy `debug.phxfb_zc_flips` ≈56.9/s on a light
  desktop; static screen still receives VBL ticks at 120 Hz; new zero-copy flips are issued when
  the compositor presents changed pixels (`docs/ITEM68-SYNC-AUDIT-AND-120HZ-BASELINE.md`).
- Zero-copy flips are DCN/HUBP register operations in `PhxAccel` (`phx_dcn_zerocopy.h` HUBP
  registers; `phxfb.cpp` `gZcFlips`); they do not enter `PhxBringup` GC MMIO and do not take
  `GfxoffGuard`. The surface bridge (selector 23 resolve/present/DcnAcquire/DcnRelease) only
  updates in-memory registries and `dcnLock_` [SRC] `PhxSurfaceShare.cpp`, `PhxBringupService.cpp`
  surface dispatcher. Therefore a steady stream of DCN flips does not, by source inspection, reset
  the GFXOFF idle window or touch GC pages.
- Interactive rendering does submit through the N48N selector 7 path; `doSubmit` takes
  `GfxoffGuard` (`PhxNativeClient.cpp:489`), so active GPU work keeps GFX awake. Read-only debug
  reads/writes, doorbell, SMU debug, VMID/revoke TLB flushes, adopt queue, reset/kill and VCN
  power-up/down are also guarded.
- [HYP] Does DCN scanout/flip keep working while the GC power domain is gated? This is the core
  Stage 2 display-stability hypothesis. Source shows the paths are separate register domains and
  registries, but hardware power-domain coupling is unverified. The harness checks WindowServer
  PID stability, flip progress, fault deltas and (if visible) a no-hang soak; it does not require a
  120 Hz flip rate change.

### Interlocks summary

| Activity | Reset idle / take hold? | Guard | Source |
|---|---|---|---|
| N48N submit (selector 7) | yes (`GfxoffGuard` around scheduler submit) | yes | `PhxNativeClient.cpp:489` |
| Ring/VMID TLB flush, revoke window | yes | yes | `PhxBringupService.cpp:1126,1211` |
| Adopt queue | yes | yes | `PhxBringupService.cpp:1252` |
| Kill waves / soft reset | yes (reset flag + guard) | yes | `PhxBringupService.cpp:1296,1303` |
| VCN power up/down | yes (guard + `vcn_.powerRef()`) | yes | `PhxBringupService.cpp:2163,2284` |
| Debug read/write reg, SMU message, doorbell | yes | yes | `PhxNativeClient.cpp:304`, `PhxDebugClient.cpp:53,148,167` |
| DCN zero-copy flip / surface selector 23 | no GC access per source; does not take guard | none | `PhxSurfaceShare.cpp`, `phx_dcn_zerocopy.h` |
| PM tick | evaluates idle; `smu13Tick` CG skipped when parked | `parked()` lock-free flag | `PhxBringupService.cpp:642-654`, `smu13.cpp:169` |
| Watchdog tick | only runs reset/kill on hang; then guarded | via callbacks | `sched/watchdog.cpp`, service guards |

### Stage 1 bug found by this audit: `cgPolicy` GC access during GFXOFF

Before Stage 1, `pmTick` ran `ip::smu13Tick()` unconditionally before `gfxoffTick()`;
`step()` → `cgPolicy()` reads `kCgRegs[0]` (`0xEC48`) every 16th tick and, on mismatch, enters RLC
safe mode and writes six GC registers including `0x12BC`, even when GFXOFF was `Allowed`. That
violated the controller's no-GC-MMIO-while-parked invariant. Stage 1 fixed it by exposing
`Gfxoff::parked()` and `smu13SetGfxParked()`, skipping `cgPolicy` while parked (SMU telemetry and
clock-range policy still run). A unit test drives 40 parked ticks and asserts zero `0xEC48` reads,
then asserts the poll resumes after wake.

---

## 7. Risk matrix

| Risk | Likelihood | Impact | Detection / mitigation | Stage 2 action |
|---|---|---|---|---|
| RX16-class reset with SDMA unhalted | Medium [HYP] | High | abort on any fault delta / hang / WS PID change; boot-loop `.pending` guard; kill-switch file | yes, short 20+20+60 s only |
| SDMA unhalt writes not sticking | Medium [SRC fix] | Medium | readback in mesboot/phxctl and GFXOFF `SdmaHalted`/`SdmaCgcgNotReady` refusal | preflight + abort before enabling |
| GC register access while parked | Low after Stage 1 fix | High | parked-aware `cgPolicy`, guards on all GC-touching selectors | watch refusal/fault counters |
| GRBM wake timeout / stale park | Low | High | `0x2004` poll `!=0 && !=0xFFFFFFFF`; `reason=4`; retry `DisallowGfxOff` fail-closed | abort on reason≠0 or state Refused |
| DCN/display instability while GC off | Medium [HYP] | High | WindowServer PID check, fault deltas, optional flip count | abort/report; no unattended long soak |
| VCN/decode conflict | Low | Medium | VCN hold/refcount and guards | keep VCN idle in Stage 2 |
| Suspend/resume with parked/recently-unhalted SDMA | Medium [HYP] | High | `gfxoff_.shutdown()` + parked-aware suspend; Stage 2 avoids sleep | abort if sleep occurs |
| Stale baseline `wait_timeouts=8` | Certain [SRC live] | Low | compare deltas, not absolute zero | harness records baseline and deltas |
| Telemetry entry/error counters reset when gate 0 | Expected [SRC] | Low | `entries`/`errors`/`wakes` historical; state/reason/snapshots zeroed/disabled | read while gate 1, record after |

---

## 8. Stage 2 go/no-go criteria (ThinkBook 16 G6 AHP)

**Go (proceed to live trial only after all Stage 1 checks pass):**

- `make test-core` (ASan+UBSan) and `make test-security` all pass; mesboot build verifies; offline
  v2 kext build identity/import checks pass; `kKextBuild == 36`; legacy `PhxBringup.cpp` SHA-256
  unchanged.
- Stage 2 harness `--dry-run` passes with zero live mutations (no sysctl write, no MMIO, no file
  under `/Users/Shared/...` generated or changed).
- Operator has read-only baseline: `phx_gfxoff=0`, `state=0`, `refcount=0`, `entries=0`, `wakes=0`,
  fault counters recorded (including non-zero `wait_timeouts`), and target service is v2 build 36.

**Pre-arm checks in the live run:**

- Preflight `0x2004` non-zero and not all-ones; `F32.HALT` clear; `SDMA0_CNTL` bit 28 set;
  `RLC_CGCG_CTRL` bit 1 set; readback matches.
- Enable `debug.phx_gfxoff=1`; within 5 s expect `state=2`, `entries≥1`, `reason=0`, `sdma_ok=1`.
  If `reason=1` or `2` or state stays `1`/`3`, abort (no GFXOFF was entered; diagnose SDMA state).
- Fault deltas (`hang_kills`, `soft_resets`, `uma_vram_faults`, `phxfb_zc_faults`, `pm_errors`,
  `wait_timeouts`) remain 0 relative to baseline, WindowServer PID unchanged.

**No-go / immediate abort triggers (trap restores `debug.phx_gfxoff=0`):**

- Any fault counter delta, hang, reset, panic, display freeze, WindowServer PID change, missing
  `entries`, or `reason != 0`.
- Any refusal to return state to `0` after disable, or any unexpected GPU load during the idle
  phases.
- Boot-loop guard `.pending` present at start (require manual clear after inspection).

**Stage 2 acceptance (to report back, not automatic long soak):**

- 20 s OFF vs 20 s ON and 60 s ON soak complete with `entries > 0`, `state` reaching 2, zero fault
  deltas, WindowServer PID stable, and recorded `avg_socket_mw`, `avg_apu_mw`, `avg_gfxclk_mhz`,
  temperatures and SDMA snapshots. Any power savings are reported only if observed under identical
  idle conditions; no long soak is started by the harness itself.
