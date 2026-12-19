# NullArc Public Reproducible Performance & Stability Benchmark Dashboard (Item 140 + Item 164)

**Tool:** `tools/nullarc_bench_dashboard.py` (stdlib-only Python 3, 100% offline by default)
**Collector:** `tools/bench/nullarc_bench.sh` (Wave32-interlocked, 7-fault guarded)
**Offline Unit Tests:** `tests/test_nullarc_bench_dashboard.py`, `tests/test_nullarc_bench_wave6.py`
**Target Stack:** macOS 26.7.2 (`25G332`, Darwin `25.6.0` `x86_64`) on AMD RDNA 3 `gfx1103` (Radeon 780M), `PhxBringup` v2 (`kKextBuild = 36`, strict AMFI via `NMTrust.kext` + `NMTrustList.kext`).

**Wave 4-6 & Wave 6 Final Coverage Additions:** Native Render G1 multi-layer compositor (4 scenes × 3-run repeatability), Native Render G1 Metal opt-in API probe (`tools/metal_native_render_g1_probe.m`, PR `#127`), Native Render G2 3D probes (`tools/native_render_g2_probe.c` PR `#124` + `tools/metal_native_render_g2_probe.m` PR `#129`), Stage 3 AIR→NIR compute + opt-in 2D texture (`NVMTL_AIR_COMPILER_TEX=1`, pure-buffer `894/900 = 99.3%`, Phase 10 `541/744 = 72.7%` → Phase 11 `665/744 = 89.4%` Release / `89.1%` Debug, pure-2D `574/576 = 99.7%`, graphics `48/113`, PR `#126`), post-PR `#128` tessellation safety regression gate (offline synth/wiring + controlled live readiness), P3B native blit 7/7 suite (`blit_compute_blit` + `fallback_unaligned_fill`), VCN 4.0.2 4K GPUVM decode (H.264 / HEVC 8-bit / HEVC Main10 P010 `refs>=3` / AV1 1080p) with `debug.phx_vcn_decodes`/`errors`/`resets` + `BO drain=0`, GPU sensor telemetry (`SMCPhxSensor` `TG0D`/`PCPG` + `IOAccelerator` clocks/power), and structured 7-fault guard pre/post delta assertions (`evaluate_7_fault_deltas`).

> **Scope & Safety Boundary:** `nullarc_bench_dashboard.py` is strictly an **offline aggregator, regression gate, and Markdown/SVG-HTML report generator**. It never opens GPU devices, never submits GPU/VCN workloads, and never mutates EFI, AuxKC, NVRAM, SIP, AMFI, kexts, or `NVMTLDriver.bundle`. Every historical figure in Section 4 is cited verbatim from already-published NullArc verification reports in `docs/` — offline tests never authorize a new hardware acceptance claim.

---

## 1. Quick Usage

```sh
# 1. Compare two or more release snapshots (Markdown + offline HTML/SVG + JSON)
nice -n 15 python3 tools/nullarc_bench_dashboard.py \
  --inputs baseline.json candidate.json \
  --out-md /tmp/nullarc-dashboard.md \
  --out-html /tmp/nullarc-dashboard.html \
  --out-json /tmp/nullarc-dashboard.json

# 2. Enforce CI/release regression gate (exit 1 if latency/P99 regresses >5%,
#    VCN FPS drops >5%, WindowServer PID changes, or ANY of the 7 fault sysctls drifts)
nice -n 15 python3 tools/nullarc_bench_dashboard.py \
  --inputs v070.json v080.json \
  --fail-on-regression 5.0 \
  --out-md /tmp/nullarc-gate.md \
  --out-html /tmp/nullarc-gate.html

# 3. Ingest JSON directly from tools/nullarc_compat_matrix.py or tools/bench/nullarc_bench.sh
nice -n 15 python3 tools/nullarc_bench_dashboard.py \
  --inputs compat_matrix_run.json nullarc_bench_live.json \
  --release-name compat-v0.8 --release-name bench-v0.7 \
  --out-html /tmp/nullarc-combined.html

# 4. Generate the full Wave 4-6 dashboard from the synthetic offline fixture (0 GPU submits)
nice -n 15 python3 tools/nullarc_bench_dashboard.py --dry-run \
  --out-md build/bench/dashboard.md --out-html build/bench/dashboard.html --out-json build/bench/dashboard.json

# 5. Import existing subsystem reports (G1/G1-Metal/G2/Tessellation/Blit/AIR-NIR/VCN/sensors text or JSON)
nice -n 15 python3 tools/nullarc_bench_dashboard.py --dry-run \
  --g1-report G1-LIVE-REPORT-V0400.txt --g1-metal-report g1_metal_optin.log \
  --g2-report g2_standalone.log --g2-report g2_metal_optin.log \
  --tess-gate-report tess_gate.log --blit-report blit_e2e.log \
  --air-nir-report air_nir_e2e.log --vcn-report vcn_4k_gpuvm.log \
  --sensors-report sensors.log --out-md build/bench/imported.md

# 6. Opt-in live collection (owner-approved hardware run only; NEVER run in offline CI)
#    Requires --i-understand-live-gpu, Wave32 interlock env, clean 7-fault baseline,
#    and user-supplied probe binary paths; aborts with exit 3 on any fault drift or
#    WindowServer PID change:
#      RADV_PERFTEST=<contains token> NVMTL_COMPUTE_WAVE_SIZE=32 \
#      nice -n 15 python3 tools/nullarc_bench_dashboard.py --live --i-understand-live-gpu \
#        --g1-probe build/bench/native_render_g1_probe --g1-runs 3 \
#        --blit-probe build/tools/native_blit_metal_e2e \
#        --air-nir-probe build/tools/native_compute_metal_e2e \
#        --out-json build/bench/live.json

# 7. Run offline unit tests (0 GPU submits)
nice -n 15 python3 -m unittest -v \
  tests/test_nullarc_bench_dashboard.py tests/test_nullarc_bench_wave6.py

# 8. Shell collector offline validation (builds helpers with -Werror; 0 GPU submits)
nice -n 15 bash tools/bench/nullarc_bench.sh --dry-run
```

`--dry-run` synthesizes all four G1 scenes × 3 runs, the 7/7 blit suite, AIR→NIR coverage
(`894/900` pure-buffer, `541/744` opt-in 2D texture), four VCN 4.0.2 rows (4K H.264, 4K HEVC
8-bit, 4K HEVC Main10 P010 `refs=4`, AV1 1080p), clean 7-fault desktop metrics, and GPU sensor
telemetry through the real report parsers; it never opens a GPU device or touches live sysctls.

---

## 2. Standardized Benchmark Methodology & Metric Definitions

### 2.1 Mandatory Hardware Execution Preconditions (For Data Producers)

Live measurements fed into the dashboard must be collected under reproducible, safety-gated conditions:

1. **Kext & Security Identity:** `PhxBringup` v2 `kKextBuild = 36`, strict AMFI enabled (`NMTrust.kext` + `NMTrustList.kext`).
2. **Wave32 Compute Interlock:** `NVMTL_COMPUTE_WAVE_SIZE=32` and `RADV_PERFTEST` containing `cswave32`; `NVMTL_ALLOW_NN` scoped to exact executable names only (never `1`, `all`, or `*`).
3. **7-Fault Sysctl Watchdog (Hard Fail on Any Non-Zero Delta):**
   - `debug.phx_pm_errors`
   - `debug.phx_hang_kills`
   - `debug.phx_soft_resets`
   - `debug.phx_uma_vram_faults`
   - `debug.phxfb_zc_faults`
   - `debug.phx_vcn_errors`
   - `debug.phx_vcn_resets`
   - Plus `WindowServer` PID stability (`pre == post`).
4. **Public-Repo Sanitization:** All outputs pass through `scrub_pii_text` / `scrub_pii_obj`, stripping `/Users/<name>`, hostnames, SMBIOS/platform serials, UUIDs, MAC addresses, private IPv4s, `/private/var/folders/...`, and emails.

### 2.2 Supported Metric Categories

| Category | Backends / Workloads | Primary Metrics | Regression Direction |
|---|---|---|---|
| **Compute** | `radv`, `native_compute_spirv` (Native Set-0), `native_compute_air_nir` (`AIR->NIR->ACO`) | Median latency (`latency_ms`), per-CB cost (`us_per_cb`), speedup ratio vs `radv` (`radv / candidate`), `bit_exact` (`max abs err == 0`) | Lower latency is better; `bit_exact == false` is a hard fail |
| **Blit** | `radv` vs `native_blit` (GFX11 MEC CP-DMA `PKT3_DMA_DATA`) | Median latency (`latency_ms`), `us_per_cb`, speedup vs `radv`, byte-exactness | Lower latency is better; byte mismatch is a hard fail |
| **Render** | `radv` vs `native_render_g0` (solid PM4) & `native_render_g05` (multi-layer textured quad) | Median latency (`latency_ms`), speedup vs `radv`, pixel + `0xA5` row-padding exactness | Lower latency is better; pixel/OOB mismatch is a hard fail |
| **Media & Power (VCN 4.0.2)** | 1080p / 4K HEVC Main10, AV1 8/10-bit decode | `decode_fps`, `cpu_pct_hw` vs `cpu_pct_sw` (`cpu_reduction_pct`), `stapm_watts` (SMU13 `StapmCurrentLimit` in **W** despite `_mw` sysctl name), `gfx_temp_c`, `soc_temp_c`, `cpu_temp_c` | Higher FPS is better; FPS drop beyond threshold fails gate |
| **120 Hz Desktop Smoothness** | `WindowServer` zero-copy display pacing | `refresh_hz`, `p50_frame_ms`, `p95_frame_ms`, `p99_frame_ms` (vs `8.33 ms` 120 Hz budget), `zc_hit_rate_pct`, `vbl_late_avg_us`, `windowserver_pid_stable`, all 7 fault sysctl deltas | Lower P99 is better; **any non-zero fault delta or PID change hard-flags RED and fails exit code** |
| **Render G1 (Wave 6)** | Native `native_render_g1` multi-layer compositor, 4 scenes (`ws-desktop-bg-window`, `ws-three-layer-stack`, `ws-rounded-window-clip`, `ws-fallback-rejection`) × 3 runs | Per-scene median/min/max `gpu_ms`, spread %, `exact_pixels`, `within_tol_pixels`, `tol_lsb`, `max_delta`, `pad_bytes` + `pad_corruptions`, `fence_ok`, 3-run `repeatable` | Any pixel/OOB-padding/fence failure, non-repeatable scene, or missing scene/run fails/warns the gate |
| **Stage 3 AIR→NIR + 2D Tex** | `radv`, `native_compute_spirv`, `native_compute_air_nir`, `native_compute_air_nir_tex` (`NVMTL_AIR_COMPILER_TEX=1`), optional `metal_air_tex_probe` (`tex_copy_f32`, `tex_sample_f32`) | Dispatch latency (ms), speedup vs RADV, AIR→NIR hits/attempts/fallbacks (`hit_rate_pct`), `compile_failures=0`, `crashes=0`, pure-buffer coverage `894/900 = 99.3%` (overall `882/1196`), 2D texture coverage `541/744 = 72.7%` | Compile failures, crashes, probe bit mismatch, or FAIL status are hard fails |
| **P3B Native Blit 7/7** | `native_blit` (`blit_compute_blit`, `fallback_unaligned_fill`, buffer/fill/tex paths) vs `radv` | 7/7 suite pass count, per-case matrix, native vs RADV latency, speedup, throughput (MiB/s) | Incomplete/failed suite or failed `blit_compute_blit` / `fallback_unaligned_fill` is a hard fail |
| **VCN 4.0.2 4K GPUVM** | 4K H.264, 4K HEVC 8-bit, 4K HEVC Main10 (P010, `refs>=3`), AV1 1080p (`debug.phx_vcn_gpuvm=1`) | `decode_fps` / `decode_ms`, `pixel_format` + `refs`, GPUVM on/off, `vcn_decodes_delta` / `vcn_errors_delta` / `vcn_resets_delta`, `bo_drain` | Non-zero errors/resets, `bo_drain != 0`, or FAIL status is a hard fail |
| **Render G1 Metal Opt-In (PR `#127`)** | `tools/metal_native_render_g1_probe.m` (`solid_quad`, `textured_quad`, `rounded_rect_clip`) | Per-scene pixel exactness (`4096/4096`), `elapsed_ms`, `mode` (`control` vs `optin`), `gpu_calls` (`--g1-metal-report`) | Any scene `FAIL` or pixel mismatch is a hard fail |
| **Render G2 3D Probes (PR `#124` / `#129`)** | `tools/native_render_g2_probe.c` (4 scenes) & `tools/metal_native_render_g2_probe.m` (5 scenes / 6 checks) | Per-scene pixel exactness, `gpu_ms`, `rt_count` (MRT1/MRT2), `fence_ok`, `depth_write_ok`, `fail_closed_ok` (`--g2-report`, repeatable) | Any scene `FAIL`, pixel mismatch, fence mismatch, missing depth write, or failed fail-closed gate is a hard fail |
| **Tessellation Safety Gate (PR `#128`)** | Offline `test_nmplugin_tess_synth` (84 checks + `spirv-val`) & `test_nmplugin_tess_wiring` (5 tests) + controlled live readiness | `offline_ready`, `controlled_live_ready` (staged bundle + 9-CDHash trust list + rollback verified), `hang_kills_delta`, `fault_deltas_clean` (`--tess-gate-report`) | Offline check/wiring/`spirv-val` failure or any non-zero `hang_kills_delta` / dirty fault delta is a hard fail |
| **GPU Sensor Telemetry** | `SMCPhxSensor` `TG0D` (°C) / `PCPG` (W), `IOAccelerator` GPU core/memory clocks, temp, total power, `PhxBringup` `debug.phx_pm_*` | Reported in dashboard Section 9 alongside fault gate; optional offline fixtures via `--sensors-report` | Telemetry-only (no gate failure); values preserved through PII scrubbing |

---

## 3. Input JSON Schemas

`tools/nullarc_bench_dashboard.py` auto-detects three JSON formats:

1. **`nullarc-compat-matrix/1`** — native JSON output from `tools/nullarc_compat_matrix.py --run ... --json-out <file>`. Maps `compute_metal_e2e_{radv,native,air_nir}`, `render_native_g0{,5}_probe`, `video_vcn_probe_*`, watchdog `fault_deltas`, `windowserver_pid_changed`, and `zc_flips_delta` automatically.
2. **`nullarc_bench`** — native JSON output from `tools/bench/nullarc_bench.sh` (`"tool": "nullarc_bench"`). Maps `surface.relaxed_commit_p50_us`, `vcn.*`, `vcn4k.<slug>.*`, `g1.<scene>.r<N>.*`, `blit.*` / `blit.case.*`, `air_nir.*`, `sensors.*` / `telemetry.*`, `display.*`, and `gate.*`.
3. **Standardized Benchmark Snapshot (`nullarc-bench-snapshot/2`, legacy `/1` accepted)** — canonical multi-backend schema for release tracking. Version `/2` adds optional `g1_scenes`, `blit_suite`, `air_nir`, `sensors`, `mode`, and extended `media` fields (`decode_ms`, `pixel_format`, `refs`, `gpuvm_enabled`, `vcn_errors_delta`, `vcn_resets_delta`, `bo_drain`). Inputs are validated offline before ingestion (schema/version, numeric types, finite numbers, fault delta integers). The dashboard output JSON uses schema `nullarc-bench-dashboard/2` and includes `release_notes_rows`, `g1_rows`, `g1_run_rows`, `blit_rows`, `air_nir_rows`, `sensor_rows`, and `regressions`:

```json
{
  "schema": "nullarc-bench-snapshot/2",
  "release": "v0.8.0",
  "mode": "live",
  "g1_scenes": [
    {
      "scene": "ws-desktop-bg-window",
      "tier": "g1a",
      "run": 1,
      "status": "PASS",
      "gpu_ms": 0.182,
      "total_pixels": 65536,
      "exact_pixels": 65490,
      "within_tol_pixels": 65536,
      "tol_lsb": 8,
      "max_delta": 4,
      "pad_bytes": 0,
      "pad_corruptions": 0,
      "fence_ok": true
    }
  ],
  "blit_suite": {
    "tests_total": 7,
    "cases": {"blit_compute_blit": true, "fallback_unaligned_fill": true},
    "native_latency_ms": 1.9,
    "radv_latency_ms": 4.8,
    "throughput_mib_s": 2140.0,
    "status": "PASS"
  },
  "air_nir": {
    "radv_compute_ms": 0.950,
    "native_compute_ms": 0.645,
    "native_air_nir_ms": 0.610,
    "air_nir_attempts": 417,
    "air_nir_hits": 417,
    "air_nir_fallbacks": 0,
    "compile_failures": 0,
    "crashes": 0,
    "pure_buffer_covered": 894,
    "pure_buffer_total": 900,
    "pure_buffer_overall_covered": 882,
    "pure_buffer_overall_total": 1196,
    "tex_opt_in_enabled": true,
    "tex_covered": 541,
    "tex_total": 744,
    "tex_probe": [
      {"kernel": "tex_copy_f32", "radv_ms": 0.42, "native_ms": 0.31, "bit_exact": true, "status": "PASS"}
    ],
    "status": "PASS"
  },
  "sensors": {
    "smc_tg0d_c": 41.25,
    "smc_pcpg_w": 14.8,
    "ioaccel_gpu_core_clock_mhz": 1800.0,
    "ioaccel_gpu_memory_clock_mhz": 1200.0,
    "ioaccel_temp_c": 41.0,
    "ioaccel_total_power_w": 14.5
  }
}
```

---

## 4. Verified Historical Baseline Summary (Sourced Strictly from Published `docs/`)

All measurements below are taken verbatim from published NullArc reports on the reference Radeon 780M (`gfx1103`, Ryzen 7 8845H, macOS 26.7.2 `25G332`, `PhxBringup` v2 `kKextBuild = 36`, Wave32 interlock enabled). Every live run recorded **0 fault-counter drift** and **WindowServer PID unchanged**.

### 4.1 Compute: RADV vs Native Compute (SPIR-V Set-0) vs Native Compute (AIR→NIR→ACO)

| Benchmark / Workload | RADV Baseline | Native Compute (SPIR-V Set-0) | Native Compute (AIR→NIR→ACO) | Verified Speedup / Outcome | Source Report |
|---|---:|---:|---:|---|---|
| **16-CB Async Zero-Copy (16 KiB, 20 rounds)** | `0.907 ms/batch` (`56.7 µs/CB`) | **`0.407 ms/batch` (`25.4 µs/CB`)** *(direct native zero-copy)* | — | **2.23× faster vs RADV**; **3.18× faster vs staged** (`1.294 ms`, `80.9 µs/CB`); 100% bit-exact | `docs/NATIVE-COMPUTE-ZEROCOPY.md` (§4) |
| **16-CB Async Zero-Copy (256 KiB, 20 rounds)** | `0.905 ms/batch` (`56.6 µs/CB`) | **`0.464 ms/batch` (`29.0 µs/CB`)** *(direct native zero-copy)* | — | **1.95× faster vs RADV**; **14.2× faster vs staged** (`6.594 ms`, `412.1 µs/CB`); 100% bit-exact | `docs/NATIVE-COMPUTE-ZEROCOPY.md` (§4) |
| **Metal E2E `vecadd_f32` (20-iter median, Phase 5C)** | `0.143 ms` | `0.137 ms` | **`0.112 ms`** | **1.28× faster vs RADV**; 396 AIR dispatches, bit-exact | `docs/STAGE3-AIR-NIR-PHASE5C.md` (§3.4) |
| **Metal E2E `scale_bias_f32` (20-iter median, Phase 5C)** | `0.178 ms` | `0.364 ms` | **`0.126 ms`** | **1.41× faster vs RADV**; bit-exact | `docs/STAGE3-AIR-NIR-PHASE5C.md` (§3.4) |
| **Metal E2E 16-CB Async Batch (Phase 5C)** | `1.720 ms` (`107.5 µs/CB`) | **`0.881 ms` (`55.1 µs/CB`)** | `0.898 ms` (`56.1 µs/CB`) | **1.95× / 1.92× faster vs RADV**; bit-exact | `docs/STAGE3-AIR-NIR-PHASE5C.md` (§3.4) |
| **Metal E2E `vecadd_f32` (20-iter median, Phase 6 + P1)** | `0.157 ms` | `0.148 ms` | **`0.129 ms`** | **1.22× faster vs RADV**; 4/4 MSL kernels AIR-hit (`417` AIR dispatches, `0` fallbacks), bit-exact | `docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md` (§4.1, §4.4) |
| **Metal E2E `scale_bias_f32` (20-iter median, Phase 6 + P1)** | `0.216 ms` | **`0.142 ms`** | **`0.142 ms`** | **1.52× faster vs RADV**; bit-exact | `docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md` (§4.4) |
| **Metal E2E `matmul_128_f32` (20-iter median, Phase 6 + P1)** | `0.160 ms` | **`0.140 ms`** | `0.155 ms` | **1.14× / 1.03× faster vs RADV**; `16384/16384` bit-exact (`RSRC2=0x0002098C`) | `docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md` (§4.2, §4.4) |
| **Metal E2E 16-CB Async Batch (Phase 6 + P1)** | `0.950 ms` (`59.4 µs/CB`) | **`0.645 ms` (`40.3 µs/CB`)** | `0.991 ms` (`62.0 µs/CB`) | **1.47× faster (SPIR-V Set-0 vs RADV)**; P1 MEC indirect `4096/4096` bit-exact | `docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md` (§4.3, §4.4) |
| **AIR→NIR Pure-Buffer Corpus Coverage (1,196 modules)** | — | — | Phase 4B: `361` (`30.2%`) → Phase 6: `457` (`38.2%`) → **Phase 7: `746` (`62.4%`)** *(release)* | **+32.2 pp** release coverage, **0 parse/G1 crashes** | `docs/STAGE3-AIR-NIR-PHASE6.md` (§3.1), `docs/STAGE3-AIR-NIR-PHASE7.md` (§2.1) |

*(Note: Metal E2E 20-iteration medians in Phase 5C and Phase 6+P1 are single-run live verification snapshots recorded for comparison, not cross-device statistical claims.)*

### 4.2 Blit & Native Render G0 / G0.5 Readiness (Offline-Verified; Live Hardware Acceptance Pending)

| Component | Status | Verified Offline Evidence | Live Latency | Source Report |
|---|---|---|---|---|
| **Native Blit P3B (MEC CP-DMA)** | Offline-verified (`NVMTL_BLIT_BACKEND=native` opt-in) | `154,333` ASan+UBSan checks (`test-native-blit`), 0 failures; `4,248 + 333` compute backend checks; 5 Metal blit ops + `Blit->Compute->Blit` coherency harness built | Pending owner-approved live wave | `docs/NATIVE-COMPUTE-P3B-WIRING.md` (§7) |
| **Native Render G0 (`IP_GFX` solid quad)** | Offline-verified (`--live` probe ready) | `293` ASan+UBSan assertions (`test-native-render-g0`), 0 failures; ACO Wave32 NGG-VS (`116 B`) + solid PS (`28 B`) | Pending owner-approved live wave | `docs/NATIVE-RENDER-G0-PROTOTYPE.md` (§1, §3) |
| **Native Render G0.5 (`IP_GFX` textured quad)** | Offline-verified (`--live` probe ready) | `203` ASan+UBSan assertions (`test-native-render-g05`), 0 failures; 4 compositor cases (`510–585 dw` IBs, `0` corrupt padding bytes) | Pending owner-approved live wave | `docs/NATIVE-RENDER-G05-TEXTURED-QUAD.md` (§4, §5) |

### 4.3 VCN 4.0.2 Hardware Media, Power & 120 Hz Desktop Smoothness Baselines

| Domain | Workload / Telemetry | Live-Verified Measurement | Fault Drift | Source Report |
|---|---|---|---|---|
| **VCN 4.0.2 VideoToolbox Suite** | H.264 / HEVC / HEVC Main10 + AV1 (128 MiB coherent arena) | `42 PASS / 0 FAIL`; `decodes 128→156`, `encodes 108→123`; `errors 0→0`, `resets 0→0` | `0` | `docs/VCN-AV1-VP9-AND-BENCH-REPORT.md` (§3.3) |
| **VCN 4.0.2 AV1 8-bit & 10-bit** | 1080p deterministic 3-frame IVF fixtures | 8-bit NV12 luma mean `119.250` (exact), 10-bit P010 luma mean `477.000` (exact); `0` errors | `0` | `docs/VCN-AV1-VP9-AND-BENCH-REPORT.md` (§1.2) |
| **IOSurface Commit Latency** | `relaxed` vs `strict_sync` (`FaceTime`) app profiles | `relaxed`: commit p50 **`8.7 µs`** / p95 **`16.2 µs`**; `strict_sync`: commit p50 `1516.3 µs` / p95 `4564.3 µs` | `0` | `docs/VCN-AV1-VP9-AND-BENCH-REPORT.md` (§3.3) |
| **120 Hz Zero-Copy Pacing (25 s quiet baseline)** | `WindowServer` (PID `204`) @ 2560×1600 120 Hz | VBL **`120.37 Hz`** (`+3028` / 25.156 s), ZC flips `+1431` (`56.9/s`), ZC fallbacks **`0`** (`100%` ZC hit rate), late-VBL avg **`127 µs`** | `0` | `docs/ITEM68-SYNC-AUDIT-AND-120HZ-BASELINE.md` (§2.1) |
| **120 Hz Zero-Copy Pacing (3 s live bench)** | `nullarc_bench.sh --live` display stage | ZC flips `44`, presented `44`, fallbacks **`0`** (`100%` ZC hit rate); late-VBL avg `179 µs`; APU `18.94 W`, GFX temp `39.37 °C` | `0` | `docs/VCN-AV1-VP9-AND-BENCH-REPORT.md` (§3.3) |
| **SMU 13.0.4 STAPM Thermal Envelope** | 8/12-core sustained load (`CPPC_BOOST=1, MAX=160, EPP=160`) | `StapmCurrentLimit = 50 W` (rock-solid, `6/6` samples), sustained package power `49.3–50.0 W`, `memclk = 937 MHz`, temp `59 °C` | `0` | `docs/SMU13-POWER-LEVELING.md` (Appendix A.3) |

### 4.4 Wave 4-6 Subsystem Baseline Notes (Sourced Strictly from Published `docs/`)

| Subsystem | Verified Baseline / Scope | Offline Dashboard / Collector Support | Source Report |
|---|---|---|---|
| **Native Render G1 Multi-Layer Compositor** | 4 scenes (`ws-desktop-bg-window`, `ws-three-layer-stack`, `ws-rounded-window-clip`, `ws-fallback-rejection`); 3-run repeatability, exact/within-tol pixel counts, `max_delta`, `0` corrupt padding bytes, fence OK | `parse_g1_report_file` (live report text/JSON), `--g1-report`, `--g1-probe` `--live`, shell `g1.<scene>.r<N>.*` | `docs/NATIVE-RENDER-G1C-PROBE.md` |
| **Stage 3 AIR→NIR + Opt-In 2D Texture** | Pure-buffer self-contained coverage `894/900 = 99.3%` (overall `882/1196`); bounded 2D texture opt-in `NVMTL_AIR_COMPILER_TEX=1` coverage `541/744 = 72.7%`; `compile_failures=0`; optional `metal_air_tex_probe` (`tex_copy_f32`, `tex_sample_f32`) | `parse_air_nir_report_file` (text/JSON), `--air-nir-report`, `--air-nir-probe`, `--metal-air-tex-probe`, shell `air_nir.*` | `docs/STAGE3-AIR-NIR-PHASE10-TEX-COV85.md` |
| **P3B Native Blit & Cross-Queue Coherence** | 7/7 suite including `blit_compute_blit` and `fallback_unaligned_fill`; RADV vs Native latency + throughput | `parse_blit_report_file` (text/JSON), `--blit-report`, `--blit-probe`, shell `blit.case.*` | `docs/NATIVE-COMPUTE-P3B-WIRING.md` |
| **VCN 4.0.2 4K GPUVM Decode** | 4K H.264, 4K HEVC 8-bit, 4K HEVC Main10 (P010, `refs>=3`), AV1 1080p; `debug.phx_vcn_gpuvm=1`, `debug.phx_vcn_decodes`/`errors`/`resets`, `BO drain=0` | `parse_vcn_report_file` (text/JSON), `--vcn-report`, `--vcn-probe`, shell `vcn4k.<slug>.*` | `docs/VCN-GPUVM-DYNAMIC-BO-DESIGN.md`, `docs/VCN-402-AV1-VP9-ENC-ENHANCEMENTS.md` |
| **GPU Sensor Telemetry** | `SMCPhxSensor` `TG0D` (°C) / `PCPG` (W), `IOAccelerator` clocks/temp/power, `debug.phx_pm_*` | `parse_sensors_report_file`, `--sensors-report`, live telemetry stage, shell `sensors.*` | `docs/SMCPHX-SENSOR.md`, `docs/POWER-SENSORS-BACKLIGHT-UX.md` |

---

## 5. Regression Gate Exit Codes

| Exit Code | Meaning |
|---|---|
| `0` | All snapshots parsed, 0 fault sysctl drift, WindowServer PID stable, 0 bit-exactness failures, and all metrics within `--fail-on-regression <pct>` (if set). |
| `1` | Stability or regression failure detected (any non-zero fault delta across the 7 sysctls, WindowServer PID change, bit-exactness/status `FAIL`, G1/blit/AIR-NIR/VCN integrity failure, or latency/P99/FPS regression exceeding `<pct>%`). |
| `2` | Invalid CLI arguments, unreadable input file, malformed JSON, schema validation error, or `--live` invoked without `--i-understand-live-gpu` / Wave32 interlock. |
| `3` | `--live` 7-fault sysctl guard abort (pre-run baseline not clean, any of the 7 fault counters changed, or WindowServer PID changed during a stage). |

---

## 6. Privacy & Offline Reproduction

- All Markdown/HTML/JSON outputs are passed through `scrub_pii_text` / `scrub_pii_obj` before being written; Wave 4-6 fields (G1 notes, blit/AIR-NIR/VCN/sensor notes) receive the same redaction.
- `tools/nullarc_bench_dashboard.py --dry-run` and `tools/bench/nullarc_bench.sh --dry-run` make **zero GPU/Metal/Vulkan/VCN submissions** and never write sysctls or live system files. `--live` is strictly opt-in with explicit acknowledgement, Wave32 interlock verification, and the full 7-sysctl + WindowServer PID guard.
