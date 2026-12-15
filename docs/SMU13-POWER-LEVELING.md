# SMU 13.0.4 Power-Limit Telemetry and Opt-In Leveling

Status: **telemetry shipped; leveling implemented and gated OFF.** Nothing in this document authorizes a live
mailbox write on the ThinkBook 16 G6+ AHP. Read the "Why leveling transmits nothing" section before touching
`kPowerLimitOpcodesVerified`.

Scope: `src/phxbringup/core/ip/smu13.cpp` (v2 core block) and the v2 shell
(`src/phxbringup/v2/PhxBringupService.cpp`). `kKextBuild` stays **36**; the legacy
`src/phxbringup/PhxBringup.cpp` is untouched; the `phxdebug=1` boot-arg contract is unchanged.

---

## 1. Read-only power-limit telemetry (shipped, always on)

`SmuMetrics_t` is transferred every PM tick into `Metrics m{}` in `smu13.cpp`. Two fields of it were already read
by the firmware but never published; they now are:

| sysctl | field | offset | unit |
| --- | --- | --- | --- |
| `debug.phx_pm_stapm_opn_mw` | `StapmOpnLimit` | +88 | **W** (name says `_mw`; see below) |
| `debug.phx_pm_stapm_cur_mw` | `StapmCurrentLimit` | +90 | **W** (name says `_mw`; see below) |

Offsets are pinned with `static_assert`s in `smu13.cpp` and were cross-checked by compiling AMD's real
`smu13_driver_if_v13_0_4.h` on this host:

```
sizeof(SmuMetrics_t) = 160
ThrottlerStatus=84  CurrentSocketPower=86  StapmOpnLimit=88  StapmCurrentLimit=90
ApuPower=92         AverageGfxclkFrequency=120              MetricsCounter=156
```

That matches the struct's existing asserts (`ApuPower` 92, averages 120, `MetricsCounter` 156), so the two new
offsets are consistent with the layout the block already trusts. These rows are read-only, additive (outside the
pinned 66-row live table), and cost nothing when unread.

### The mW/W question — RESOLVED: Watts

> **Live hardware settled this.** `debug.phx_pm_stapm_opn_mw = 54` and `debug.phx_pm_stapm_cur_mw = 50` on the
> ThinkBook 16 G6+ AHP (see the Live Verification appendix). A 50 W sustained limit reported as `50`, next to a
> `CurrentSocketPower` in the tens of thousands of mW, means these two fields are **Watts**, exactly as the header
> comment says. The reasoning below reached the wrong answer from AMD's Phoenix arithmetic; the hardware is
> authoritative. **The `_mw` suffix in the two sysctl names is therefore a misnomer** — it is retained only
> because renaming the rows would change the shipped kext's UUID and invalidate the live-verified identity.
> Treat the values as Watts.

`StapmOpnLimit` is a `uint16_t` whose header comment says `//[W]`. That comment is correct. The reasoning that
once suggested mW, and why it is wrong:

* ~~The field is 16-bit, so a 65 W-class limit cannot fit in watts.~~ It fits easily: the limit is ~50 W, and a
  16-bit watt field reaches 65535 W. The `[15000, 65000]` window used by the leveling feature is in **mW** and is
  a different quantity from what this field reports.
* Linux's Phoenix reader (`smu_v13_0_4_ppt.c`, `METRICS_SS_APU_SHARE`) computes
  `(metrics->ApuPower * 100) / metrics->StapmOpnLimit`, mixing mW and W. That expression is an upstream **unit
  bug**, not evidence about the field. It also explains why `METRICS_SS_APU_SHARE` reads implausibly high on this
  part.
* Yellow Carp (`yellow_carp_ppt.c`) uses the same `SmuMetrics_t`, divides `ApuPower` by 1000 first, and treats
  `StapmOpnLimit` as watts — the reading the hardware confirms.

We publish the raw value with no scaling. The leveling feature's own comparison is in mW, so a future
implementation must convert (W × 1000) before comparing against `debug.phx_pm_power_limit_mw`. The raw value is
what is stored, so a unit correction costs one scaling factor in `step()` and nothing else. Do not re-derive this
from the header comment or from upstream's arithmetic — read `debug.phx_pm_stapm_opn_mw` on the live part, which
is how it was settled.

---

## 2. The mailbox (verified)

`SetStapmLimit` / `SetFastLimit` / `SetSlowLimit`, where they exist, go to the **MP1** mailbox — the same one
`smu13.cpp`'s `send()` already speaks. It is not the RSMU/PSMU table path.

| source | request | response | argument |
| --- | --- | --- | --- |
| Linux `smu_v13_0_4_init_msg_ctl` (`smu_v13_0_4_ppt.c`) | `MP1_SMN_C2PMSG_66` | `MP1_SMN_C2PMSG_90` | `MP1_SMN_C2PMSG_82` |
| RyzenAdj `get_smu(TYPE_MP1)` for `FAM_PHOENIX` | `0x3B10528` | `0x3B10578` | `0x3B10998` |

Both name the MP1 mailbox; they differ only in how the register is reached (Linux `SOC15_REG_OFFSET(MP1, 0, …)`
inside the MP1 segment, RyzenAdj by absolute SMN address). The existing `PHX_SMU_MSG_REG 0x16282` /
`PHX_SMU_ARG_REG 0x16292` / `PHX_SMU_RESP_REG 0x1629A` constants in `PhxNativeABI.h` are that same mailbox reached
through BAR5, and `send()` is what every other message in the block uses. RyzenAdj's `PSMU`/`TYPE_PSMU` handle is
only its *table* path (messages `0x66` / `0x65`), not the limit path.

Response codes (`smu_v13_0_4_ppsmc.h`): `0x01` OK, `0xFF` Failed, `0xFE` UnknownCmd, `0xFD` CmdRejectedPrereq,
`0xFC` CmdRejectedBusy. Only `0x01` is success.

---

## 3. Why leveling transmits nothing (the gate)

There is **no opcode for these three messages that an authoritative source for SMU 13.0.4 agrees on**, so the
feature is compiled, fully tested, and refuses to transmit.

AMD's `smu_v13_0_4_ppsmc.h` — the header generated for exactly this IP — defines no STAPM/fPPT/sPPT setter
anywhere in `0x01..0x30` (`PPSMC_Message_Count == 0x31`). Its low ids are:

| id | `smu_v13_0_4_ppsmc.h` says | RyzenAdj sends on `FAM_PHOENIX` |
| --- | --- | --- |
| `0x14` | `PPSMC_MSG_SetSoftMinFclk` | `set_stapm_limit` |
| `0x15` | `PPSMC_MSG_SetSoftMinVcn` | `set_fast_limit` |
| `0x16` | `PPSMC_MSG_EnableGfxImu` | `set_slow_limit` |

Taken literally on Phoenix, RyzenAdj's sequence is *two clock-range messages and a GFX IMU power-up*. A 45000 mW
"limit" written to `0x16` would ask the PMFW to power up GFX with `45000` as its argument. Linux's
`smu_v13_0_4_ppt_funcs` assigns no `set_power_limit` at all and its message map has no such entry, so it offers no
third opinion.

RyzenAdj's ids are therefore **not** a verified mapping for this part — they may be a different numbering that
happens to work through some other firmware path, but that is a hypothesis, not a citation, and the cost of being
wrong is an unrelated firmware command (one of which powers up GFX).

Consequently:

* `kPowerLimitOpcodesVerified` is `false` in the production build. `smu13SetPowerLimit()` answers `Unsupported`
  and sends **zero** messages for a valid in-range request. `test_smu13_dpm` section 13 pins this.
* The gate is a preprocessor macro (`PHX_POWER_LIMIT_OPCODES_VERIFIED`) so one offline test binary
  (`test_smu13_power_limit`) can force it open and prove the wire behaviour that must be correct *before* anyone
  opens it. The production build never defines it.
* The three ids in `smu13.cpp` are labelled placeholders in comments; they are not a claim about Phoenix.

### Opening the gate

Only with (a) an authoritative citation for this IP — an AMD PMFW/PPS interface header, a firmware blob's
message table, or a live trace — that names the three ids, and (b) a reviewer who can check it. Add the citation
here, flip `kPowerLimitOpcodesVerified`, and re-run `test_smu13_power_limit`. A live write still needs owner
approval and the hardware safety gate.

---

## 4. Leveling behaviour once the gate is open

`debug.phx_pm_power_limit_mw` (RW, default **0**):

* **`0`** — disabled. No message, no lock, firmware state untouched. The default path is byte-identical to
  before this feature.
* **outside `[15000, 65000]` mW, including negative** — refused before any lock or mailbox access. The core
  returns `BadArgument`; the shell counts it in `phx_pm_power_limit_rejected` and ignores the write.
* **a valid value** — sends `SetStapmLimit`, then `SetFastLimit`, then `SetSlowLimit`, each with the value in mW,
  under the SMU leaf lock (per message, the same discipline every other message here follows). The first non-`OK`
  response aborts the rest of the sequence, counts one error, sets `powerLimitAppliedMw` to 0, **disarms the
  re-apply**, and returns `Faulted`. There is no retry loop.

`debug.phx_pm_power_limit_hold` (RW, default **0**): `0` = the single write only; `1` = re-apply the same three
messages at most every ~2 s of PM ticks, so an EC that overwrites `StapmCurrentLimit` is countered. The hold
disarms permanently on the first refusal — a broken firmware is never retried.

Read-only observables: `phx_pm_power_limit_applied` (mW a completed sequence accepted), `phx_pm_power_limit_errors`
(refused sequences), `phx_pm_power_limit_rejected` (writes refused by the bounds check).

### EINVAL, never EAGAIN

XNU's `sysctl_root()` spins forever on `EAGAIN`. An out-of-range write must not produce one. The kernel backend
registers variable-backed sysctls only (no `SYSCTL_PROC` handler; the `phx_os_*` primitive budget is at its cap of
20/20), so the write cannot be refused at the sysctl layer. Instead the value is **validated and latched on the
PM tick**: an out-of-range value is logged once per transition, counted, and dropped, and the last good value
stays in force. A refused write never reaches the firmware and never becomes `EAGAIN`.

---

## 5. Tests

| test | gate | proves |
| --- | --- | --- |
| `test_smu13_dpm` (§10) | closed | `StapmOpnLimit`/`StapmCurrentLimit` published from +88/+90, not a neighbour's value |
| `test_smu13_dpm` (§11) | closed | default 0 sends nothing (0 writes, 0 errors) |
| `test_smu13_dpm` (§12) | closed | `< 15000`, `> 65000`, negative → `BadArgument`, nothing sent |
| `test_smu13_dpm` (§13) | closed | a valid 45000 → `Unsupported`, zero messages (esp. not `0x16`) |
| `test_smu13_power_limit` (§1) | forced open | exactly STAPM, fPPT, sPPT in order, each 45000 |
| `test_smu13_power_limit` (§2–4) | forced open | refusal/timeout aborts at the failing message; later ones never sent; one error; applied 0 |
| `test_smu13_power_limit` (§5) | forced open | hold re-applies at ~2 s and stops for good after a refusal |
| `test_smu13_power_limit` (§6–8) | forced open | hold 0 is one-shot; 0 disables without sending; bounds still enforced |

Both are in `CORE_UNIT_TESTS`, so `make test-core` runs them (ASan + UBSan).

---

## 6. What this does NOT do

* No voltage, no VRM overclocking, no `kKextBuild` change (stays 36).
* No live mailbox write while the gate is closed, and no claim that any opcode is correct.
* No `PhxAccel`, `NVMTLDriver`, `SMCPhxSensor`, `NMTrust`, or legacy `PhxBringup.cpp` change.
* Nothing installed, loaded, staged to EFI/AuxKC, or rebooted.

---

## Appendix A. Live verification — ThinkBook 16 G6+ AHP

Hardware: ThinkBook 16 G6+ AHP, Ryzen 7 8845H / Phoenix 1 (SMU 13.0.4, DriverIf 8), Radeon 780M.
Kext under test: **PhxBringup UUID `33E38673-3A4D-328C-8141-0CB295334D57`**, `kKextBuild` 36 — the identity this
branch builds. The telemetry half of this document is what was exercised; **the leveling gate stayed closed
throughout** (`debug.phx_pm_power_limit_mw = 0`), so nothing here is evidence for any opcode.

### A.1 The fields report Watts

```
debug.phx_pm_stapm_opn_mw = 54
debug.phx_pm_stapm_cur_mw = 50
```

These are the values section 1's "mW/W question" turned on, and they answer it: **Watts**. A sustained limit of
50 W reads back as `50`, not `50000`. `CurrentSocketPower` in the same table reports in the tens of thousands
(mW), so the two fields are not in the same unit as the power reading beside them. This confirms the header
comment `//[W]` and Yellow Carp's reader, and identifies Phoenix's `METRICS_SS_APU_SHARE` arithmetic as the
upstream unit bug described in section 1. The `_mw` in the two sysctl names is a misnomer kept for UUID stability.

### A.2 The SPL cliff this feature exists to avoid

With `CPPC_BOOST=1`, `MAX=-2` (the 5.1 GHz single/few-core boost ceiling) and `EPP=128`, single-core boost draws
**64.6 W spikes**. The ThinkBook EC responds by chopping `StapmCurrentLimit` from 50 W down to **17–24 W**, which
drops the part through the SPL hysteresis cliff: **545 MHz GFX / 400 MHz memclk**. That is the failure mode
described in the task that motivated this work — full boost is not usable while the EC is allowed to see the
spike.

### A.3 A boost ceiling that does not trip the EC

Holding `CPPC_BOOST=1` but setting `MAX=160` (~4.18 GHz) and `EPP=160` keeps the EC out of the loop entirely:

| observation | value |
| --- | --- |
| `StapmCurrentLimit` under 8-core and 12-core full load | **50 W, rock-solid, 6/6 s samples** |
| memclk | **locked at 937 MHz** |
| sustained package power | **49.3–50.0 W** |
| all-core `pst=0` clock | **~4.14–4.17 GHz** |
| temperature | **59 °C** |
| faults | **0** |

So the cliff is a function of the requested boost ceiling, not of the 50 W STAPM limit itself: the limit holds
perfectly when the spike that provokes the EC is not requested. This is the empirical basis for preferring a
bounded `MAX` over an unrestricted one on this chassis, and it is why an opt-in *power* lever (this feature) is a
poor substitute for the *clock* ceiling that actually avoids the EC reaction.

### A.4 What this does and does not establish

Establishes: the telemetry rows work on real hardware, the two STAPM fields are Watts, and the SPL cliff is
reproducible and avoidable via the boost ceiling.

Does **not** establish: that any STAPM/fPPT/sPPT opcode is correct. The gate was closed, `debug.phx_pm_power_limit_mw`
was 0, and the transmit path is not compiled into this kext. Section 3's blocker stands unchanged.
