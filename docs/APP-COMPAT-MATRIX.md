# NullArc Real-World App Compatibility & Stability Matrix (Item 125)

**Status:** Phase 1 — Offline Harness, Read-Only Host Inventory & Test Plan (0 live GPU/VCN benchmarks run).  
**Harness:** `tools/nullarc_compat_matrix.py` (stdlib-only Python 3)  
**Offline Unit Suite:** `tests/test_nullarc_compat_matrix.py`  
**Target Stack:** macOS 26.7.2 (`25G332`, Darwin `25.6.0` `x86_64`) on AMD RDNA 3 `gfx1103` (Radeon 780M), `PhxBringup` v2 (`kKextBuild = 36`, `phx-boot-state = 2`).

> **Phase 1 Boundary:** This document and harness establish reproducible inventory, dry-run planning, pass/fail thresholds, and fail-fast hardware watchdog gating. Live matrix execution (`--run --i-understand-live-gpu --suite <name>`) is intentionally deferred until owner-approved Phase 2 testing after P0 VCN 4K HEVC Main10 and P2B compute fixes land.

---

## 1. Quick Usage

```sh
# 1. Read-only inventory of installed real-world apps, CLIs, NVMTL profiles & baseline telemetry
nice -n 15 python3 tools/nullarc_compat_matrix.py --inventory

# 2. Dry-run full matrix (prints exact commands, Wave32 env vars, fault gates & thresholds; 0 GPU submits)
nice -n 15 python3 tools/nullarc_compat_matrix.py --dry-run --suite all
nice -n 15 python3 tools/nullarc_compat_matrix.py --dry-run --json --probe-dir build-wave5 > /dev/null

# 3. Export sanitized Markdown + JSON reports
nice -n 15 python3 tools/nullarc_compat_matrix.py --dry-run --suite compute \
    --md-out /tmp/nullarc-matrix-plan.md --json-out /tmp/nullarc-matrix-plan.json

# 4. Offline unit tests (synthetic fixtures, 0 GPU submits)
nice -n 15 python3 -m unittest -v tests/test_nullarc_compat_matrix.py

# 5. Phase 2 gated live execution (ONLY when explicitly approved by owner)
nice -n 15 python3 tools/nullarc_compat_matrix.py --run --i-understand-live-gpu --suite compute
```

---

## 2. Fail-Fast Hardware Watchdog & Safety Invariants

Every live workload case executed via `--run --i-understand-live-gpu` is bracketed by pre- and post-execution telemetry snapshots:

| Gate | Source | Pass Requirement | On Violation |
|---|---|---|---|
| Kext build identity | `ioreg -r -c PhxBringup -d 1` (`phx-build`) | `== 36` (`kKextBuild` invariant) | Refuse suite before launching any case |
| Compositor liveness | `pgrep -x WindowServer` | Present and PID unchanged (`pre == post`) | Fail case + **abort all remaining cases** |
| Fault counters (all 7) | `debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`, `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`, `debug.phx_vcn_errors`, `debug.phx_vcn_resets` | Every counter `delta == 0` (`post - pre == 0`) | Fail case + **abort all remaining cases** |
| Wave32 compute interlock | Process environment | `NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST` contains `cswave32`; `NVMTL_ALLOW_NN` scoped to exact executable (never `1`, `all`, `*`) | Fail before launch (0 GPU submits) |
| VRAM accounting | `PhxBringup:phx-vram-used-bytes` (fallback `NMXAccel:vramUsedBytes`) | Post-run delta within case `vram_leak_max_mib` | Fail case |
| VCN activity | `debug.phx_vcn_decodes`, `debug.phx_vcn_encodes` | Increment `>= threshold` for hardware video cases | Fail case |
| Power / thermals | `debug.phx_pm_stapm_cur_mw` (SMU13 `StapmCurrentLimit`, live unit W), `debug.phx_pm_gfx_temp` / `debug.phx_pm_soc_temp` (centi-°C), `SMCPhxSensor` (`debug.phx_smc_temp_mc` milli-°C, `debug.phx_smc_pkg_mw` mW) | Recorded pre/post; soak enforces `gfx <= 90°C`, `cpu <= 95°C` | Fail soak threshold |
| Public-repo sanitization | Built-in PII scrubber (mirrors `nullarc-ctl diag`) | Strips `/Users/<name>`, hostnames, platform serials/UUIDs, MACs, private IPv4s, emails | Applied to all JSON & Markdown outputs |

The harness never mutates EFI, AuxKC, NVRAM, SIP, AMFI, kexts, `NVMTLDriver.bundle`, or `nvrm610.conf`.

---

## 3. Sanitized Host Inventory (Read-Only Snapshot)

Captured via read-only `python3 tools/nullarc_compat_matrix.py --inventory` (zero GPU submissions, no usernames/paths/serials):

- **OS:** macOS `26.7.2` (`25G332`) / Darwin `25.6.0` (`x86_64`)
- **Kernel Stack:** `PhxBringup` `phx-build=36`, `phx-boot-state=2`, `phx-startup=31`, `phx-vcn-fw-loaded=Yes`, `debug.phxfb_zerocopy=1`, `debug.phx_smc_enabled=1`

### 3.1 Live `/Library/GPUBundles/nvmtl/app-profiles.conf` Mapping (Read-Only)

The active root-owned runtime-only `app-profiles.conf` defines three profiles (empty shader cache tag, preserving Item #32 cache names):

- `strict_sync`: `surface_commit_wait=1 schedule_after_surface_writes=1`
  - Assigned to: `FaceTime`, `Zoom`, `zoom.us`, `Tencent Meeting`, `wemeetapp`, `VTDecoderXPCService`, `VTEncoderXPCService`, `avconferenced`, `Camera`, `Photo Booth`, `QuickTime Player`, `screencapture`, `replayd`, `UURemote`, `UURemoteServer`, `UURemoteHelper`, `UURemoteService`.
- `compositor`: `surface_commit_wait=1 schedule_after_surface_writes=1 ws_wait_internal=1`
  - Assigned to: `WindowServer`.
- `relaxed`: `surface_commit_wait=0 schedule_after_surface_writes=0 ws_wait_internal=0`
  - Assigned to: `*` (all ordinary apps, browsers, benchmarks, and compute tools).

### 3.2 Installed GUI Applications

| Application | Category | Status on Host | Version | Active NVMTL Profile |
|---|---|---|---|---|
| QuickTime Player | `video` | Installed | `10.5` | `strict_sync` |
| UURemote | `remote_streaming` | Installed | `4.49.1` | `strict_sync` |
| Safari | `browser` | Installed | `27.2` | `relaxed` |
| Zen Browser | `browser` | Installed | `1.26b` | `relaxed` |
| FaceTime | `video_call` | Installed | `36` | `strict_sync` |
| Photo Booth | `camera` | Installed | `13.1` | `strict_sync` |
| Apple TV | `video` | Installed | `1.6.6` | `relaxed` |
| Geekbench 7 | `benchmark` | Installed | `7.1.0` | `relaxed` |
| magpie | `ai_ml` | Installed | `0.1.6649` | `relaxed` |
| IINA | `video` | Not installed | `-` | `relaxed` (if installed) |
| VLC | `video` | Not installed | `-` | `relaxed` (if installed) |
| Google Chrome | `browser` | Not installed | `-` | `relaxed` (if installed) |
| Firefox | `browser` | Not installed | `-` | `relaxed` (if installed) |
| DaVinci Resolve | `pro_creative` | Not installed | `-` | `relaxed` (if installed) |
| Blender | `pro_creative` | Not installed | `-` | `relaxed` (if installed) |
| Final Cut Pro | `pro_creative` | Not installed | `-` | `relaxed` (if installed) |
| CrossOver | `gaming_compat` | Not installed | `-` | `relaxed` (if installed) |
| OBS Studio | `streaming` | Not installed | `-` | `relaxed` (if installed) |

### 3.3 CLI Tools & Python AI/ML Runtime

| Tool / Module | Category | Status on Host | Version |
|---|---|---|---|
| `python3` | `runtime` | Installed | `Python 3.12.16` |
| `xcrun` | `toolchain` | Installed | `xcrun version 72.` |
| `ffmpeg` / `ffprobe` | `video` | Not installed | `-` |
| `mpv` | `video` | Not installed | `-` |
| `llama-cli` / `llama-bench` / `ollama` | `llm` | Not installed | `-` |
| `python:mlx` / `mlx_lm` / `torch` / `coremltools` | `ai_ml` | Not installed | `-` |

*(Optional tools marked "Not installed" are gracefully `SKIPPED` by the harness rather than failing a suite.)*

---

## 4. Compatibility & Stability Matrix Test Plan

All cases require:
- `fault_delta_max == 0` across all 7 fault sysctls, and
- `windowserver_pid_stable == true`.

### Suite 1: `compute` — Metal Compute / Local LLM

All compute cases strictly inject `NVMTL_COMPUTE_WAVE_SIZE=32` and `RADV_PERFTEST=cswave32`.

| Case ID | Mode | Build / Prereq | Extra Env | Pass Thresholds |
|---|---|---|---|---|
| `compute_metal_e2e_radv` | Automated | `make native-compute-metal-e2e-build` | `NVMTL_COMPUTE_BACKEND=radv` | `exit_code=0`, `wall <= 60s`, `VRAM delta <= 16 MiB` |
| `compute_metal_e2e_native` | Automated | `make native-compute-metal-e2e-build` | `NVMTL_COMPUTE_BACKEND=native` | `exit_code=0`, `wall <= 60s`, `VRAM delta <= 16 MiB` |
| `compute_metal_e2e_air_nir` | Automated | `make native-compute-metal-e2e-build` | `NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir` | `exit_code=0`, `wall <= 60s`, `VRAM delta <= 16 MiB` |
| `compute_mps_wave32_microbench` | Automated | `make build/tools/native_compute_mps_bench` | `NVMTL_ALLOW_NN=native_compute_mps_bench` | `exit_code=0`, `wall <= 60s`, `VRAM delta <= 16 MiB` |
| `compute_llama_cpp_metal` | Automated (optional) | `llama-bench` + `--model-path <gguf>` | `NVMTL_ALLOW_NN=llama-bench` | `exit_code=0`, `>= 5.0 tok/s`, `VRAM delta <= 64 MiB` |
| `compute_mlx_metal_smoke` | Automated (optional) | `python3` + `mlx` | `NVMTL_ALLOW_NN=python3` | `exit_code=0`, `wall <= 30s` |

### Suite 2: `video` — Video & Remote Streaming (VCN 4.0.2)

| Case ID | Mode | Build / Prereq | Extra Env | Pass Thresholds |
|---|---|---|---|---|
| `video_vcn_probe_1080p` | Automated | `tools/vcn/vcn_media_e2e.sh` + `xcrun` | `NVMTL_VCNVT=1 NVMTL_VCN_VT=1` | `exit_code=0`, `vcn_decodes delta >= 1`, `wall <= 60s` |
| `video_vcn_probe_4k_hevc_main10` | Automated | `tools/vcn/vcn_media_e2e.sh` + `xcrun` (or staged `vcn_media_probe` via `--probe-dir`) | `NVMTL_VCNVT=1 NVMTL_VCN_VT=1` | Self-contained 3840x2160 encode+decode (`--skip-encode --input <clip>` only when `--media-file` is passed); `exit_code=0`, `vcn_decodes delta >= 1`, `vcn_resets delta == 0`, post-settle `vcn_gpuvm_bos delta <= 0`, `wall <= 90s` |
| `video_ffmpeg_iina_vt_decode` | Automated (optional) | `ffmpeg` + `--media-file <clip>` (plus IINA/QuickTime checklist) | `NVMTL_VCNVT=1 NVMTL_VCN_VT=1` | `exit_code=0`, `vcn_decodes delta >= 1`, `>= 60 fps` |
| `video_uuremote_vcn_observer` | Observer | `UURemote.app` (`4.49.1`, `strict_sync`) | — | `vcn_decodes + vcn_encodes delta >= 1`, `VRAM delta <= 64 MiB`; reports `SKIPPED` (`interactive_stream_required`) when idle with 0 faults unless `--require-interactive` is set (any VCN error/reset/fault still fails immediately) |

### Suite 3: `browser` — Browser Graphics & Media

| Case ID | Mode | Prereq | Checklist & Pass Thresholds |
|---|---|---|---|
| `browser_safari_webgl_vt_observer` | Observer | `Safari.app` (`27.2`, `relaxed`) | WebGL/WebGL2 smoke + 1080p60/4K60 HTML5 VideoToolbox playback; `zc_flip_rate_hz >= 5.0` over the actual observation window (`--observe-sec`, default 5 s ≈ 25 flips; observed idle cadence ~10.4 Hz) with a 3-segment freeze guard (final segment delta `>= 1`), `VRAM delta <= 96 MiB` after closing tab; 0-flip regressions and counter resets fail |
| `browser_chrome_webgl_webgpu_observer` | Observer (optional) | `Google Chrome.app` (not installed on host) | `chrome://gpu` hardware Metal ANGLE + WebGPU + VT decode; `zc_flip_rate_hz >= 5.0` over the actual observation window with the same 3-segment freeze guard, `VRAM delta <= 96 MiB` |

### Suite 4: `render` — Native Offscreen Render & Desktop Soak

| Case ID | Mode | Build / Prereq | Pass Thresholds |
|---|---|---|---|
| `render_native_g0_probe` | Automated | `make native-render-g0-probe-build` | `exit_code=0` (pixel + `0xA5` row padding exact), `wall <= 30s`, `VRAM delta <= 4 MiB` |
| `render_native_g05_probe` | Automated | `make native-render-g05-probe-build` | `exit_code=0` (4 textured quad scenarios), `wall <= 30s`, `VRAM delta <= 4 MiB` |
| `render_windowserver_120hz_soak` | Observer | Live `WindowServer` (`compositor` profile) | `debug.phxfb_zerocopy == 1`, `VRAM delta <= 32 MiB`, `gfx_temp <= 90°C`, `cpu_temp <= 95°C` |

---

## 5. Phase 2 Execution Checklist (Deferred Until Owner Approval)

1. Confirm P0 VCN 4K HEVC Main10 and P2B bindless compute fixes are landed and live-verified.
2. Build repo probes offline with conservative priority:
   ```sh
   nice -n 15 make native-compute-metal-e2e-build build/tools/native_compute_mps_bench \
       native-render-g0-probe-build native-render-g05-probe-build
   nice -n 15 tools/vcn/vcn_media_e2e.sh --dry-run
   ```
3. Run `tools/nullarc-ctl doctor` and verify all 7 fault sysctls are baseline-stable before starting.
4. Execute one suite at a time with explicit `--run --i-understand-live-gpu --suite <suite>` and save sanitized `--md-out` / `--json-out` reports for release record tracking.
