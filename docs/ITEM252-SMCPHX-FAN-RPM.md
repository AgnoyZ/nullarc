# Item 252 — Read-only ThinkBook EC fan RPM in `SMCPhxSensor.kext` (`FNum`/`F0Ac`/`F1Ac`)

Status: **offline implementation, offline kext build, host tests and staging bundle only**
(no live kext/EFI/AuxKC/NVRAM/EC mutation; no hardware acceptance claim).

## Stage 1 — live ACPI audit (read-only)

The live ACPI tables were read without root through the read-only `AppleACPIPlatformExpert`
`"ACPI Tables"` IORegistry property and compared with the decompiled reference set. Only the expected OpenCore deltas differ (`DSDT` checksum + `_PTS(5)` `PWDE` patch;
`SSDT-1` checksum + `DINI -> XINI`; locally loaded `SSDT-DYTC-50W`). Findings:

* `\_TZ.VFAN._FST` is a **static placeholder** driven by `\_SB.FANL` (0/1 → 0, 2 → 2500, 3 → 3500,
  4 → 4500 RPM); it reads no EC register and is **not used**.
* `VPC0` has no fan-RPM getter; `DYTC`/`ALIB` remain owned by `PhxCPPC.kext`.
* Real fan speeds are `EC0.FA1S` and `EC0.FA2S`, 8-bit fields in EC0's SystemMemory OperationRegion
  `CCMM` (`0xFC7E0400`) at offsets `0x104` / `0x12B`, in units of 100 RPM. The OEM WMI device
  `\_SB.GZFD` exposes them through the read-only `WMAE` getter branch:
  `Arg1 = 0x11`, `Arg2 = {TYP0 = 1|2, 0, FEA0 = 0x03, DEV0 = 0x04}` → `FAxS * 100` RPM.
  That branch only reads the two fields; it performs no EC writes and never calls the mutating
  `ERCD`/`ERWT`/`ERRD`/`EIDW` mailbox paths.
* No companion SSDT is required.
* `DSDT` `EIDR`/`EIDW`/`FANG`/`FANW` (EC mailbox writes) and raw `0x62`/`0x66` I/O are rejected.

## Stage 2 — implementation (`SMCPhxSensor.kext 1.2.0`)

* Dedicated `IOWorkLoop` + `IOTimerEventSource` polls `\_SB.GZFD.WMAE` every 2000 ms; no ACPI call
  runs inside an AppleSMC key-read callback (`readAccess()` only copies atomics / encodes `fpe2`).
* `FNum` (`ui8 `) is 0 until a valid sample (fail closed when `GZFD`/`WMAE` is absent), 1 for
  `FA1S`, and 2 when `FA2S` is also valid and non-zero. VirtualSMC's Generic provider ships
  `FNum = 0` ("Total fan number, this should be put to a plugin"); `VirtualSMCKeystore::loadPlugin()`
  permits this one-time core-key override, so there is no conflict.
* `F0Ac` / `F1Ac` (`fpe2`, big-endian `rpm << 2`) sanitize `WMAE` results: reject
  `0xFF00`/`0xFFFF`/`0xFFFFFFFF` sentinels, clamp to `[0, 10000]` RPM.
* `F0ID` / `F1ID` (`{fds`, 16 bytes) carry space-padded `CPU Fan` / `System Fan` descriptors;
  `F0Md` / `F1Md` (`ui8 `) are static `0` (automatic); `F0Mn`/`F0Mx`/`F0Sf`/`F0Tg` (and `F1*`)
  are static `0` because the EC exposes no limits (nothing is fabricated).
* All fan keys are read-only (`SMC_KEY_ATTRIBUTE_READ` only, never `WRITE`); there is no fan-control
  path. All 11 existing CPU/GPU keys are preserved untouched.
* `OSBundleLibraries` adds `com.apple.iokit.IOACPIFamily`; strict 0-`wrmsr` and single
  `configWrite32` (SMN index latch) contracts are unchanged.
* Read-only sysctls: `debug.phx_smc_fan_count`, `debug.phx_smc_fan0_rpm`,
  `debug.phx_smc_fan1_rpm`, `debug.phx_smc_fan_samples`, `debug.phx_smc_fan_errors`.

## Verification (offline)

* `test_smcphx` (ASan/UBSan): fan `fpe2`/`{fds`/WMAE request helpers, sentinel/clamp rules and
  26-key ascending order.
* `tests/test_smcphx_fan.py`: Stats v3.1.5 fan key schema, encoding parity, fail-closed behavior,
  strict read-only source contract and 0-`wrmsr` disassembly.
* `src/smcphx/build.sh` under `nice -n 15`: `codesign --verify --deep --strict` PASS, 0 `wrmsr`,
  max frame 120 B.
* Full `tools/nullarc_offline_ci.py` and `.github/scripts/privacy_audit.py` (0 violations).
* Staging bundle: `/Users/Shared/nullarc-fan-stage-20261222/` (`ACPI-FAN-AUDIT.md`,
  `SMCPhxSensor.kext 1.2.0`, `install-fan-stage.sh`, `rollback-fan-stage.sh`, `MANIFEST.txt`).
  Both scripts `--dry-run` rc=0; zero live mutations.
