# NullArc Public Reproducible Performance & Stability Benchmark Dashboard (Item 140)

**Tool:** `tools/nullarc_bench_dashboard.py` (stdlib-only Python 3, 100% offline)  
**Offline Unit Tests:** `tests/test_nullarc_bench_dashboard.py`  
**Target Stack:** macOS 26.7.2 (`25G332`, Darwin `25.6.0` `x86_64`) on AMD RDNA 3 `gfx1103` (Radeon 780M), `PhxBringup` v2 (`kKextBuild = 36`, strict AMFI via `NMTrust.kext` + `NMTrustList.kext`).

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

# 4. Run offline unit tests (0 GPU submits)
nice -n 15 python3 -m unittest -v tests/test_nullarc_bench_dashboard.py
```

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

---

## 3. Input JSON Schemas

`tools/nullarc_bench_dashboard.py` auto-detects three JSON formats:

1. **`nullarc-compat-matrix/1`** — native JSON output from `tools/nullarc_compat_matrix.py --run ... --json-out <file>`. Maps `compute_metal_e2e_{radv,native,air_nir}`, `render_native_g0{,5}_probe`, `video_vcn_probe_*`, watchdog `fault_deltas`, `windowserver_pid_changed`, and `zc_flips_delta` automatically.
2. **`nullarc_bench`** — native JSON output from `tools/bench/nullarc_bench.sh` (`"tool": "nullarc_bench"`). Maps `surface.relaxed_commit_p50_us`, `vcn.*`, `display.*`, `telemetry.*`, and `gate.*`.
3. **Standardized Benchmark Snapshot (`nullarc-bench-snapshot/1`)** — canonical multi-backend schema for release tracking:

```json
{
  "schema": "nullarc-bench-snapshot/1",
  "release": "v0.8.0",
  "timestamp_utc": "2026-12-18T12:00:00Z",
  "git_commit": "<short-sha>",
  "hardware": "Radeon 780M (gfx1103)",
  "macos_version": "26.7.2 (25G332)",
  "kext_build": 36,
  "wave32_interlock": true,
  "backends": [
    {
      "workload": "async_16cb_16kib",
      "category": "compute",
      "backend": "radv",
      "latency_ms": 0.907,
      "us_per_cb": 56.7,
      "bit_exact": true,
      "status": "PASS"
    },
    {
      "workload": "async_16cb_16kib",
      "category": "compute",
      "backend": "native_compute_spirv",
      "latency_ms": 0.407,
      "us_per_cb": 25.4,
      "bit_exact": true,
      "status": "PASS"
    }
  ],
  "media": [
    {
      "workload": "vcn_hevc_main10_4k",
      "codec": "HEVC Main10",
      "resolution": "4K",
      "decode_fps": 120.0,
      "cpu_pct_hw": 11.2,
      "cpu_pct_sw": 68.4,
      "stapm_watts": 19.2,
      "gfx_temp_c": 44.5,
      "soc_temp_c": 46.0,
      "cpu_temp_c": 52.3,
      "vcn_decodes_delta": 120,
      "bit_exact": true,
      "status": "PASS"
    }
  ],
  "desktop": {
    "refresh_hz": 120.3,
    "p50_frame_ms": 3.20,
    "p95_frame_ms": 6.40,
    "p99_frame_ms": 7.80,
    "zc_flips": 1430,
    "zc_fallbacks": 0,
    "vbl_late_avg_us": 127.0,
    "windowserver_pid_stable": true,
    "fault_deltas": {
      "debug.phx_pm_errors": 0,
      "debug.phx_hang_kills": 0,
      "debug.phx_soft_resets": 0,
      "debug.phx_uma_vram_faults": 0,
      "debug.phxfb_zc_faults": 0,
      "debug.phx_vcn_errors": 0,
      "debug.phx_vcn_resets": 0
    }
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

---

## 5. Regression Gate Exit Codes

| Exit Code | Meaning |
|---|---|
| `0` | All snapshots parsed, 0 fault sysctl drift, WindowServer PID stable, 0 bit-exactness failures, and all metrics within `--fail-on-regression <pct>` (if set). |
| `1` | Stability or regression failure detected (any non-zero fault delta across the 7 sysctls, WindowServer PID change, bit-exactness/status `FAIL`, or latency/P99/FPS regression exceeding `<pct>%`). |
| `2` | Invalid CLI arguments, unreadable input file, or malformed JSON. |
