# Item #85 — SMCPhxSensor.kext: read-only AMD Zen 4 CPU sensors for VirtualSMC

Status: **Stage 1 (offline build and host tests only; nothing installed or loaded)** — 2026-12-15
Base: `AgnoyZ/item85-smc-phx-sensor` from `AgnoyZ/nullarc:origin/main` (`f03d258`)
Host: macOS 26.7.2, AMD Ryzen 7 8845H (Family 19h, Model 75h Hawk Point) + Radeon 780M

`SMCPhxSensor.kext` (`com.nullarc.SMCPhxSensor`) is a VirtualSMC plugin that publishes CPU
temperature and package power as ordinary AppleSMC keys so Stats, iStat Menus and `smc` show
them. It reads three hardware registers and writes none.

---

## 1. Why not SMCAMDProcessor

Upstream `trulyspinach/SMCAMDProcessor` is a plugin of `AMDRyzenCPUPowerManagement.kext`, which
writes `MSR_AMD_CPPC_*`, `HWCR` and P-state MSRs. On this machine `PhxCPPC.kext` already owns
CPPC/EPP and boost control, so two writers would fight over the same MSRs; on a mobile Zen 4 APU
an unintended P-state/CPB write is also a real thermal risk. `SMCPhxSensor` therefore shares
none of that code and does not depend on `AMDRyzenCPUPowerManagement`:

| | SMCAMDProcessor | SMCPhxSensor |
|---|---|---|
| MSR writes | yes (CPPC, HWCR, P-states) | **none** |
| SMU/MP1 mailbox | yes (through the provider) | **none** (PhxBringup owns the GPU SMU13 mailbox) |
| Temperature source | SMN `0x00059800` | SMN `0x00059800` |
| Power source | `MSR_AMD_PKG_ENERGY_STATUS` | `MSR_AMD_PKG_ENERGY_STATUS` |
| Kext dependencies | Lilu, VirtualSMC, AMDRyzenCPUPowerManagement | Lilu, VirtualSMC, IOPCIFamily |

Do not load `SMCAMDProcessor`/`AMDRyzenCPUPowerManagement` next to this plugin: both would
register the same `TC0*`/`PC*` keys in VirtualSMC.

## 2. Read-only guarantee

The complete hardware surface of the kext:

| Access | Register | Direction | Serialization |
|---|---|---|---|
| PCI config write | `0:0:0` offset `0x60` (NB_SMN_INDEX) | write, **only** the fixed value `0x00059800` | `smnLock_` (IOLock) |
| PCI config read | `0:0:0` offset `0x64` (NB_SMN_DATA) | read | same `IOLock`, same transaction |
| RDMSR | `0xC0010299` `MSR_AMD_RAPL_POWER_UNIT` | read | none needed (read-only MSR) |
| RDMSR | `0xC001029B` `MSR_AMD_PKG_ENERGY_STATUS` | read | none needed (read-only MSR) |
| ACPI method | `\_SB.GZFD.WMAE(0, 0x11, {TYP,0,3,4})` | read-only getter branch (`EC0.FA1S`/`FA2S`) | dedicated 2 s fan workloop timer |

* There is **no WRMSR anywhere in the image**. `src/smcphx/build.sh` refuses to ship a binary
  whose disassembly contains the `wrmsr` mnemonic, and refuses a source tree that names it.
* There is **no SMU/MP1 mailbox access** of any kind, so `PhxBringup`'s SMU13 mailbox is never
  contended with.
* The SMN data port `0x64` is never written; the only config-space write is the index latch
  `0x60`, always with the read-only k10temp address `0x00059800`.
* Locking choice: `IOPCIDevice::configWrite32`/`configRead32` may sleep, so the index+data pair
  is protected by an `IOLock` (a sleeping mutex), not an `IOSimpleLock`. The lock is held for the
  two accesses and nothing else.
* The SMC key handlers never touch hardware. The timer decodes one sample per second into two
  atomics; `readAccess()` copies them with `__atomic_load_n`. This is required because VirtualSMC
  may call `readAccess()` from `IOSimpleLock` context, where a sleeping lock would be illegal.
* If the boot argument `-smcphxoff` is present the kext returns from `start()` before any CPUID
  or register access and registers no keys.

`debug.phx_smc_*` sysctls are read-only diagnostics; there is no write path and no `EAGAIN`
return (the handlers use `SYSCTL_INT`/`SYSCTL_QUAD`, never `SYSCTL_PROC`).

CPUID admission is by vendor **and** effective family, and fails closed:

* vendor must be `AuthenticAMD` (otherwise `CpuVerdict::NotAmd`), and
* effective family must be `0x19` (`CpuVerdict::UnsupportedFamily` otherwise).

Family 19h covers Zen 3 and Zen 4; the mobile APUs this work was verified against are classified
separately for the log line: Phoenix model `0x74`, Hawk Point model `0x75` (the 8845H), Phoenix 2
model `0x78`. Other 19h parts (e.g. Genoa model `0x11`, Cezanne model `0x50`) are admitted as
family 19h and simply do not get the "mobile APU" tag.

## 3. SMC keys

Registered keys (26), all read-only (`SMC_KEY_ATTRIBUTE_READ`), added in ascending key order
because VirtualSMC's `KeyStorage` must stay sorted and `addKey()` appends:

| Key | Type | Bytes | Source | Scale |
|---|---|---|---|---|
| `F0Ac`, `F1Ac` | `fpe2` | 2, big-endian | ACPI `GZFD.WMAE` getter (`EC0.FA1S`/`FA2S`) | `rpm << 2` |
| `F0ID`, `F1ID` | `{fds` | 16 | static `FanTypeDescStruct` (`CPU Fan` / `System Fan`) | — |
| `F0Md`, `F1Md` | `ui8 ` | 1 | static `0` (automatic; no fan-control path) | — |
| `F0Mn`, `F0Mx`, `F0Sf`, `F0Tg` (and `F1*`) | `fpe2` | 2, big-endian | static `0` (min/max/safe/target not exposed by EC; not fabricated) | — |
| `FNum` | `ui8 ` | 1 | dynamic fan count `0/1/2` (0 until first valid sample) | — |
| `PCPC` | `sp96` | 2, big-endian | RAPL package energy delta | × 64 |
| `PCPG` | `flt ` | 4, little-endian IEEE-754 | PhxBringup `phx-pm-gpu-mw` mirror | Watts |
| `PCPT` | `sp96` | 2, big-endian | RAPL package energy delta | × 64 |
| `PG0R` | `flt ` | 4, little-endian IEEE-754 | PhxBringup `phx-pm-gpu-mw` mirror | Watts |
| `PSTR` | `sp96` | 2, big-endian | RAPL package energy delta | × 64 |
| `TC0D` | `sp78` | 2, big-endian | k10temp SMN `0x00059800` | × 256 |
| `TC0E` | `sp78` | 2, big-endian | same sample | × 256 |
| `TC0F` | `sp78` | 2, big-endian | same sample | × 256 |
| `TC0P` | `sp78` | 2, big-endian | same sample | × 256 |
| `TG0D` | `sp78` | 2, big-endian | PhxBringup `phx-pm-gfx-temp-mc` mirror | × 256 |
| `TG0P` | `sp78` | 2, big-endian | PhxBringup `phx-pm-gfx-temp-mc` mirror | × 256 |

CPU temperature keys are registered as soon as an admitted Family 19h part is seen; CPU power keys
only when the RAPL unit MSR and the first package-energy read succeed. The GPU keys are registered
unconditionally and answer `SmcNotFound` until PhxBringup's 1 Hz mirror is present and fresh, so
nothing is fabricated during early boot. A Mac without a CPU counter shows no CPU key rather than a
constant zero.

### Wire format (verified against VirtualSMC 1.3.8)

`VirtualSMCAPI::encodeSp()` stores `OSSwapInt16(value < 0 ? (mag | 0x8000) : mag)`, i.e. the two
`SMC_DATA` bytes are **big-endian**, with scale `2^(15 - integral)`: `sp78 → 256`, `sp96 → 64`.
`encodeFlt()` stores the IEEE-754 bits in host order (little-endian on x86_64). Golden vectors
pinned in `tests/test_smcphx.cpp`:

| Value | Type | Wire bytes |
|---|---|---|
| `45.5 °C` | `sp78` | `2D 80` |
| `-5.25 °C` | `sp78` | `85 40` |
| `100.0 °C` | `sp78` | `64 00` |
| `28.5 W` | `sp96` | `07 20` |
| `200 W` (clamp) | `sp96` | `32 00` |
| `28.5` | `flt ` | `00 00 E4 41` |

CPU power is `sp96`: `sp96` is what VirtualSMC's own `SMCProcessor` registers for
`PCPC`/`PCPT`/`PCTR`, and it is what the iStat Menus key list expects for `PCPC`/`PCPT`/`PSTR`.
GPU power (`PCPG`, `PG0R`) is `flt ` (4-byte little-endian IEEE-754 Watts). AppleSMC clients
including Stats v3.1.5 decode by the type the key advertises (`SMC/smc.swift getValue()`), so both
encodings are unambiguous. `PSTR` ("System Total") carries the same package counter as `PCPC`: on
a monolithic APU that is the closest available number.

### Decode rules

* k10temp: `millidegC = ((raw >> 21) & 0x7FF) * 125`; if bit 19 is set subtract `49000`
  (`-49.0 °C` range adjust); clamp to `[-40.0, 125.0] °C`. `raw == 0` and `raw == 0xFFFFFFFF`
  are rejected as failed reads, not clamped.
* RAPL: `esu = (unit >> 8) & 0x1F`, energy unit `1 / 2^esu` J; energy is the 32-bit wrapping
  delta `after - before`; the measurement window must be `[50 ms, 10 s]`; the result is clamped
  to `[0, 200000] mW`. `esu == 0` and `esu > 28` are refused.
* Only the **package** counter is read. The per-core counter `0xC001029A` is not used because
  reading it from one logical CPU measures one core, and summing it across all 16 SMT threads
  would double-count the 8 physical cores.

## 4. GPU keys (`TG0D` / `TG0P` / `PCPG` / `PG0R`)

PhxBringup v2 publishes a 1 Hz read-only IORegistry mirror of its already-cached SMU13 telemetry:
`phx-pm-gfx-temp-mc` (GPU die temperature in milli-°C), `phx-pm-gpu-mw` (GPU rail power in mW),
`phx-pm-socket-mw`, `phx-pm-gfxclk-mhz`, `phx-pm-memclk-mhz`, and `phx-pm-updates` (monotonic
freshness counter). `SMCPhxSensor` looks up PhxBringup lazily by class name with zero
`OSBundleLibraries` dependency, polls the properties with `copyProperty()` once per second, and:

* `TG0D` / `TG0P` — GPU die and proximity temperature as `sp78`, sanitized to `[0, 120] °C`
  (0/negative sentinels rejected; over-range clamped to 120 °C);
* `PCPG` / `PG0R` — GPU rail power as `flt ` (little-endian IEEE-754 Watts), clamped to
  `[0, 200] W`, encoded with a pure-integer bit-exact float32 encoder (no FPU in the kext);
* `SmcNotFound` is returned whenever PhxBringup is absent, inactive, or its `phx-pm-updates`
  counter has been stale for more than 5 consecutive 1 s ticks (sleep/stall), so stale values are
  never served. `debug.phx_smc_gpu_temp_mc` / `debug.phx_smc_gpu_mw` read `-1` when unavailable.

`SMCPhxSensor.kext` is version `1.2.1`. `PCPG`/`PG0R` are registered with `VirtualSMCAPI::valueWithFlt()`
(4-byte `SmcKeyTypeFloat` payload); `valueWithFp()` is 2-byte `fp*`/`sp*` only and would advertise
`dataSize=2`, truncating the upper two bytes of the float. The strict 0-`wrmsr`, 0-SMU-mailbox contract
is unchanged.

### Fan RPM keys (Item 252, ThinkBook 16 G6+ AHP only)

Live ACPI audit of the ThinkBook 16 G6+ AHP (`DSDT` + `SSDT-1` `CB-01   `, verified against the
current tables) found:

* `\_TZ.VFAN._FST` is a **static placeholder**: it maps `\_SB.FANL` (0/1 → 0, 2 → 2500, 3 → 3500,
  4 → 4500 RPM) and reads no EC register. It is not used.
* `VPC0` has no fan-RPM getter. Its `DYTC`/`ALIB` paths belong to `PhxCPPC.kext` and are untouched.
* The real values are `EC0.FA1S` and `EC0.FA2S`, 8-bit fields in EC0's SystemMemory OperationRegion
  `CCMM` (`0xFC7E0400`) at offsets `0x104` / `0x12B`, in units of 100 RPM. The firmware WMI device
  `\_SB.GZFD` exposes them through the **read-only** `WMAE` getter branch: `Arg1=0x11`, `Arg2` =
  4-byte buffer `{TYP0=1|2, 0, FEA0=0x03, DEV0=0x04}` returns `FAxS * 100`. That branch only reads
  the two fields; it performs no EC writes and never calls the mutating `ERCD`/`ERWT`/`EIDW` paths.
  No companion SSDT is required.

`SMCPhxSensor` locates `\_SB.GZFD` lazily in the IOACPIPlane and polls `WMAE` on a dedicated
`IOWorkLoop` + `IOTimerEventSource` every 2000 ms, **outside** all SMC key reads (the ACPI call can
take seconds). Results are sanitized (reject `25500`/`0xFF00`/`0xFFFF`/`0xFFFFFFFF` sentinels, clamp to
`[0, 10000]` RPM) and stored in atomics. `FNum` is `0` until a valid sample (fail closed when
`GZFD`/`WMAE` is absent), `1` for `FA1S`, and `2` when `FA2S` is also valid — including a stopped
`0 RPM` fan (topology follows channel validity, not RPM, so `FNum` stays `2` and `F1Ac` stays readable
when both fans idle to a stop). The `FAxS = 0xFF` sentinel (`25500` RPM) and `0xFF00`/`0xFFFF`/`0xFFFFFFFF`
are rejected as absent/invalid instead of clamped. VirtualSMC
core ships `FNum = 0` from its Generic provider ("Total fan number, this should be put to a
plugin"); `VirtualSMCKeystore::loadPlugin()` allows this one-time core-key override, so there is no
conflict. `F0Mn`/`F0Mx`/`F0Sf`/`F0Tg` report `0` because the EC exposes no such limits; `F0Tg` is
read-only and all fan write attempts return `SmcNotWritable`. No fan control exists.

## 5. Load order and kill switch

OpenCore `Kernel → Add`, in this order:

1. `Lilu.kext`
2. `VirtualSMC.kext`
3. `SMCPhxSensor.kext`
4. (existing) `SMCBatteryManager.kext`, `PhxCPPC.kext`, …

`OSBundleLibraries` names `as.vit9696.Lilu`, `as.vit9696.VirtualSMC`,
`com.apple.iokit.IOACPIFamily`, `com.apple.iokit.IOPCIFamily` plus the KPIs the image imports.
`PhxBringup.kext` is deliberately absent, so the plugin loads and samples even when PhxBringup is
disabled or fails.

Boot arguments:

| Argument | Effect |
|---|---|
| `-smcphxoff` | skip probing/registration entirely; no CPUID, no MSR, no PCI access |
| `-smcphxdbg` | verbose logging through Lilu (`ADDPR(debugEnabled)`) |

## 6. Diagnostics (`sysctl debug.phx_smc_*`)

| sysctl | Meaning |
|---|---|
| `debug.phx_smc_enabled` | 1 = CPU admitted and keys registered; 0 with `-smcphxoff` or on refusal |
| `debug.phx_smc_temp_mc` | last decoded CPU temperature, millidegrees Celsius |
| `debug.phx_smc_pkg_mw` | last decoded package power, milliwatts |
| `debug.phx_smc_gpu_temp_mc` | last GPU die temperature from the PhxBringup mirror (millidegrees; `-1` when unavailable) |
| `debug.phx_smc_gpu_mw` | last GPU rail power from the PhxBringup mirror (milliwatts; `-1` when unavailable) |
| `debug.phx_smc_samples` | successful samples since load |
| `debug.phx_smc_errors` | invalid/failed samples since load |
| `debug.phx_smc_fan_count` | read-only fan count from `GZFD.WMAE` (0: unavailable) |
| `debug.phx_smc_fan0_rpm` | last fan 0 RPM (`-1` when unavailable) |
| `debug.phx_smc_fan1_rpm` | last fan 1 RPM (`-1` when unavailable/absent) |
| `debug.phx_smc_fan_samples` | successful read-only fan samples since load |
| `debug.phx_smc_fan_errors` | failed/invalid read-only fan samples since load |

The oids are registered by a delayed `thread_call` 20 s after `start()` (the same reason
PhxCPPC defers: `sysctl_register_oid` is not usable that early in boot).

## 7. Offline build and verification

```
taskpolicy -b nice -n 15 sh src/smcphx/build.sh
```

Inputs (downloaded only into `/tmp`, never committed): Lilu 1.7.2 DEBUG and VirtualSMC 1.3.8
DEBUG. The live machine reports Lilu 1.7.3 and VirtualSMC 1.3.9, which are locally built — no
upstream release asset exists for either version. The plugin ABI in use is
`VirtualSMCAPI::Version == 1`, unchanged between 1.3.8 and 1.3.9.

The script produces `<out>/SMCPhxSensor.kext` (x86_64, ad-hoc signed as
`com.nullarc.SMCPhxSensor`) and verifies, failing closed on any miss:

* `plutil -lint`, `_kmod_info` defined, `OSBundleLibraries` complete;
* every undefined symbol is exported by `BootKernelExtensions.kc`, `Lilu` or `VirtualSMC`;
* **no `wrmsr` mnemonic in the image**; exactly one `configWrite32` in the source and it is the
  `0x60` SMN index latch;
* every stack frame under 1024 B (`-Wframe-larger-than=1024`, plus a measured maximum reported
  in the build output);
* `codesign --verify --deep --strict`.

Host tests:

```
taskpolicy -b nice -n 15 make -j2 test-smcphx test-core test-security
env -u NVMTL_VCN_VT -u NVMTL_VCNVT taskpolicy -b nice -n 15 make -j2 test
```

`test-smcphx` (in `make test`) covers CPUID admission, the k10temp word (normal, bit-19 adjust,
all-zero/all-ones rejection, both clamps), RAPL (normal delta, 32-bit wrap, `esu` 0/29, window
bounds, clamp), the `sp78`/`sp96`/`flt ` wire bytes and the fan `fpe2`/`{fds`/WMAE getter helpers,
under ASan + UBSan. `tests/test_smcphx_fan.py` checks the Stats v3.1.5 fan key schema, encoding
parity, sentinel/clamp rules, fail-closed behavior, read-only source contract and 0-`wrmsr`
disassembly.

## 8. Stage 2 live verification (not performed here)

Only after the offline gates pass and with explicit owner approval:

1. Stage `SMCPhxSensor.kext` into OpenCore `Kernel → Add` between `VirtualSMC.kext` and
   `SMCBatteryManager.kext`; keep the previous `config.plist` as rollback.
2. Boot with `-smcphxoff` first: the kext must load and log nothing but the kill-switch line;
   `sysctl debug.phx_smc_enabled` must be 0 and no `TC0*`/`PC*` key may appear.
3. Boot without the flag: `kextstat | grep SMCPhxSensor`, then
   `sysctl debug.phx_smc_*` (temp close to the firmware's idle reading, power rising under load,
   `samples` increasing once a second, `errors` flat).
4. `smc -k TC0P -r` / `smc -k PCPC -r` (or `smctemp`) and Stats → Sensors: CPU diode/proximity
   and CPU package power must match `debug.phx_smc_temp_mc` / `debug.phx_smc_pkg_mw`.
5. Confirm no interference with `PhxCPPC.kext`: `debug.phx_cppc_*` unchanged, no new
   `phx_pm_errors`, and `PhxBringup` SMU telemetry (`debug.phx_pm_*`) keeps updating.
6. Rollback: remove the `Kernel → Add` entry and reboot; the plugin has no persistent state.

## 9. Limits

* Package power only (no per-core power), and `PSTR`/`PCPC`/`PCPT` are the same number.
* One temperature for the whole APU; `TC0D`/`TC0E`/`TC0F`/`TC0P` are aliases of the same sample.
* Fan RPM is read-only telemetry from the OEM `GZFD.WMAE` getter (no control path); min/max/safe/
  target keys report `0` because the EC exposes no limits, and `FNum` is 0 on non-ThinkBook hosts.
* The kext never unloads (`kern_stop` returns `KERN_FAILURE`): keys already submitted to
  VirtualSMC cannot be withdrawn.