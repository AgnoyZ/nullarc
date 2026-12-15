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
| `debug.phx_pm_stapm_opn_mw` | `StapmOpnLimit` | +88 | mW |
| `debug.phx_pm_stapm_cur_mw` | `StapmCurrentLimit` | +90 | mW |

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

### The mW/W question

`StapmOpnLimit` is a `uint16_t` whose header comment says `//[W]`. The value this firmware reports is **mW**, and
the fields are named `_mw` for that reason:

* The field is 16-bit. A 65 W-class part's sustained limit does not fit in a `uint16_t` **in watts** but does in
  mW (45000), which is also the unit the task's `[15000, 65000]` window assumes.
* Linux's own Phoenix reader (`smu_v13_0_4_ppt.c`, `METRICS_SS_APU_SHARE`) computes
  `(metrics->ApuPower * 100) / metrics->StapmOpnLimit`. `ApuPower` is documented mW in the same struct, so the
  division only yields a percentage if `StapmOpnLimit` is mW.
* Yellow Carp (`yellow_carp_ppt.c`) uses the same `SmuMetrics_t` and says the opposite — it divides `ApuPower` by
  1000 first and treats `StapmOpnLimit` as watts. **The two AMD readers disagree.** The header comment and Yellow
  Carp say W; Phoenix's own arithmetic says mW.

We publish the raw value with no scaling and name it `_mw`, and the leveling feature's comparison uses mW. If a
future measurement shows this part reporting watts, the fix is one scaling factor in `step()` and a rename — the
raw value is what is stored, so nothing is lost. Do not "fix" this by trusting the header comment alone; verify
against `debug.phx_pm_stapm_opn_mw` on the live part first.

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
