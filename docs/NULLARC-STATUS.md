# NullArcStatus.app (Item 247)

`NullArcStatus.app` is a standalone, userland macOS menu bar status app ported from
[`yzddmr6/ErhaiStatus`](https://github.com/yzddmr6/ErhaiStatus) (commit
`f8a592f925c4b17701b66b7a0e8b21e913e82e07`, BSD-2-Clause-Patent) and adapted for
x86_64 macOS on the NullArc Radeon 780M driver stack (`PhxBringup`, `PhxAccel`,
`PhxCPPC`, `SMCPhxSensor`). It lives entirely under `tools/nullarc-status/`; it does
not modify or load any kext, plugin, AuxKC, NVRAM, or system configuration.

## Features

- **Per-core CPU load** from native `host_processor_info(PROCESSOR_CPU_LOAD_INFO)`,
  rendered as compact AppKit bars in the expanded CPU card. On 8C/16T Phoenix hosts
  adjacent SMT threads are folded into 8 physical-core bars by default; enable
  *Show Hyper-Threading Threads* in Customize to show all 16 threads.
- **GPU & VRAM telemetry** from `IOAccelerator` (`PhxAccel`) `PerformanceStatistics`
  plus the parent `IOPCIDevice` `VRAM,totalMB`: utilization %, VRAM used/free/total
  with progress bar, GTT, in-use system GPU memory, core/memory clocks, temperature,
  GPU power and total power. Apple Silicon `In use system memory` keys are supported
  as a fallback. Optional GPU % / VRAM menu bar item (`ShowBarGpu`, on by default in
  the built-in NullArc profile).
- **NullArc driver telemetry** (read-only, gracefully hidden on other Macs):
  STAPM current/open limits (`debug.phx_pm_stapm_cur_mw` / `_opn_mw`, raw **watts**
  on Phoenix), socket power (`debug.phx_pm_socket_mw`, mW → W), CPU/GPU temperatures
  (centi-°C), PMF guard state (`supported`, `disarmed`, `applies`, `throttler`), CPPC
  (`boost`, `max`, `EPP`), panel refresh (`PhxAMDFB` `PhxFBDrrActiveRefreshMilliHz`),
  brightness (`PhxFBBacklightDiag` / `IODisplayParameters`), ZeroCopy / AsyncZC /
  HWCursor / VCN GPUVM, and the seven NullArc fault counters (`debug.phx_pm_errors`,
  `debug.phx_hang_kills`, `debug.phx_soft_resets`, `debug.phx_uma_vram_faults`,
  `debug.phxfb_zc_faults`, `debug.phx_vcn_errors`, `debug.phx_vcn_resets`).
- **JSON5 device profiles** preserving the ErhaiStatus schema. A built-in
  `resources/profiles/nullarc-thinkbook-780m.json5` profile is loaded automatically
  on a NullArc/Phx host when no user profile exists
  (`~/Library/Application Support/NullArcStatus/profile.json5`,
  `/Library/Application Support/Nullarc/status-profile.json5`,
  `/Library/Application Support/NullArcStatus/profile.json5`, or `-ProfilePath`).
- **Controls**: Keep Awake, independent mouse/trackpad natural-scroll reversal,
  Customize panel, Open at Login, `en` + `zh-Hans` localization. OnePlus Pad-only
  controls and the multi-OS boot switch remain profile-driven and are absent from the
  built-in NullArc profile.
- **Headless read-only CLI**: `NullArcStatus --self-test` and
  `NullArcStatus --dump-json` exercise live `host_processor_info`, `IOAccelerator`,
  and Phx sysctl readback without opening a GUI, and exit 0.

## Build & test (offline, low priority)

```sh
nice -n 15 make build-nullarc-status     # build/nullarc-status/NullArcStatus.app
nice -n 15 make test-nullarc-status      # C11/ObjC/localization/popover tests
nice -n 15 python3 -B tools/nullarc_offline_ci.py --suite nullarc-status-port
nice -n 15 build/nullarc-status/NullArcStatus.app/Contents/MacOS/NullArcStatus --self-test
nice -n 15 build/nullarc-status/NullArcStatus.app/Contents/MacOS/NullArcStatus --dump-json
```

`build.py` discovers `xcrun`/`codesign` automatically; `SDK`, `CC`, `LD`, `LIPO`,
`SIGNER` (rcodesign), and `ARCHS` (default host arch; e.g. `ARCHS="x86_64 arm64"`)
remain overridable. Output defaults to `build/` (ignored) and is never installed into
`/Applications` or registered as a Login Item by the build or tests.

## Licensing & attribution

Ported files retain their upstream `SPDX-License-Identifier: BSD-2-Clause-Patent`
headers and `Copyright (c) 2026 yzddmr6 and contributors` lines, with NullArc
modification notices added. Full texts and attribution:

- `tools/nullarc-status/LICENSE` and `LICENSES/BSD-2-Clause-Patent-ErhaiStatus.txt`
- `tools/nullarc-status/NOTICE`
- `THIRD_PARTY_NOTICES.md`
- In-app **About** panel credits both `AgnoyZ/nullarc` and upstream
  `yzddmr6/ErhaiStatus`.
