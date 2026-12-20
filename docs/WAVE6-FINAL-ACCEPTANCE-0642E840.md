# NullArc Wave 6 Final r2 (`0642e840`) — 780M Live Acceptance Summary

**Status: PASS — full Wave 6 Final live acceptance suite passed (0 hardware faults, 0 regressions).**
**Release `v0.8.0`: prepared, not tagged and not published — publication follows the owner-approved
release closeout PR merge (Stage 3B packaging).**

- **Date:** 2026-12-20 (post-reboot clean boot `Sun Dec 20 18:00:54 2026`, verified via `kern.boottime`)
- **Target:** Lenovo ThinkBook 16 G6 AHP, AMD Ryzen 7 8845H / Radeon 780M (`gfx1103`, `hawk_point`),
  macOS Tahoe 26.7.2 (`25G332`), `x86_64`
- **Architecture baseline:** zero-`phxdebug=1` host (`phx-build=36`, `phx-boot-state=2`,
  `phx-startup=31`, `phx-debug=No`); `boot-args` untouched
- **Source baseline:** `origin/main` `0642e84076e78e69eef7495fdc5371e7bdfacdc8` (PR `#64`–`#154`),
  detached HEAD, clean worktree; runtime source directories are unchanged by the release closeout PR
- **Staging:** offline user-space staging tree outside the repository (refreshed r2 candidate)
- **Wave32 interlock:** `NVMTL_COMPUTE_WAVE_SIZE=32` plus the Wave32 `RADV_PERFTEST` token exported on
  every live compute / Metal / NN / VCN probe
- **7-fault guard:** checked after every live probe: all 7 fault counters `0 → 0`
  (`debug.phx_pm_errors`, `debug.phx_hang_kills`, `debug.phx_soft_resets`,
  `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults`, `debug.phx_vcn_errors`,
  `debug.phx_vcn_resets`), `WindowServer` PID unchanged, `nvrm610.conf` hardlink inode unchanged at
  both paths
- **Safety:** no live system mutation (`/System`, `/Library`, EFI, `nvrm610.conf`, `boot-args`, AuxKC,
  `NMTrustList.kext` untouched; rollback script staged and never needed)

---

## 1. Verified Live Binary, Trust & Kext Identities (`0642e840`)

### 1.1 User-space images

| Artifact | Mach-O UUID | CDHash (20-byte SHA-256) | SHA-256 |
| --- | --- | --- | --- |
| `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` | `88CF7B6B-0C23-39E3-8C4C-23A338FE9231` | `b374afda5bfa488357b55ce6d4214e0b09aee59d` | `689d24dabac41648ef7d5af159232fb3f53d8026a4b7649b92a0d464a1763f97` |
| `NVMTLDriver.bundle/Contents/MacOS/libnmxvt.dylib` | `BAD2A66A-6DB3-35D1-A5E5-F9E15C8F89A1` | `db9542823f9790d82fb6157d67e30dd5dfef5040` | `18a635407eaf6854b6acec0e86d03128723bb0fb70e073538d990ca1982b7021` |
| `NVMTLDriver.bundle/Contents/MacOS/libnvencvt.dylib` | `BAD2A66A-6DB3-35D1-A5E5-F9E15C8F89A1` | `db9542823f9790d82fb6157d67e30dd5dfef5040` | `18a635407eaf6854b6acec0e86d03128723bb0fb70e073538d990ca1982b7021` |
| `nvmtl/libphxvcnvt.dylib` | `BAD2A66A-6DB3-35D1-A5E5-F9E15C8F89A1` | `db9542823f9790d82fb6157d67e30dd5dfef5040` | `18a635407eaf6854b6acec0e86d03128723bb0fb70e073538d990ca1982b7021` |
| `nvmtl/libnullarc_air_nir.dylib` (Release) | `3841A77D-B284-34B9-BD0D-13524867E15E` | `f60692b0e904c8dfb2c9d1a07e8cfc4629f5e6ce` | `b278e29f235bd15ebbba8e63e9ba4086f35b74d588637fdf2190d3ebc1b9431c` |
| `PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder` | `65EF6591-E6A4-34AD-85DD-211F13359EE2` | `ed3251db5b7808d59254887acfb0166a6d5e67c0` | `342c08bd6b8d915899fbf36eaeea11a0027d1b471c62a038286974a66a42db63` |

- `NVMTLDriver.bundle` identifier `com.nullmoth.NVMTLDriver`, signed ad-hoc, `codesign --verify
  --deep --strict` PASS (nested unchanged libraries retain their live CDHashes).
- `libphxvcnvt.dylib` / `libnmxvt.dylib` / `libnvencvt.dylib` are byte-identical copies sharing one
  signed-binary CDHash, exact 18 exports including `_PhxVcnVtCreateInstance`.
- `libnullarc_air_nir.dylib` Release/Debug parity: exact 6 exports, exact 3 `/usr/lib` dependencies
  (`libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib`), `MAX_LABELS=8192`.
- `PhxVcnVideoDecoder.bundle`: `com.nullarc.PhxVcnVideoDecoder` / `org.nullarc.PhxVcnVideoDecoder`,
  5 clear codecs (`avc1`, `avc3`, `hvc1`, `hev1`, `av01`), 0 DRM fourccs, exports
  `_PhxVcnVideoDecoder_CreateInstance`.

### 1.2 `NMTrustList.kext` (exact 9 unique CDHashes across 11 trust images)

- Bundle CDHash: `8debcaebb1eb4ee2cb8e5f165933768bfbab8be3`
- `Contents/Info.plist` SHA-256: `1deddff9c6a307f316926fd1735dd2dd0e7acc3e8fef1cd81e62c16532239c1d`
- `plutil -lint` OK, `codesign --verify --deep --strict` PASS, `debug.nmtrust_hashes=9`,
  `debug.nmtrust_routed=2`, `debug.nmtrust_elsewhere=0`

| CDHash | Covered image(s) |
| --- | --- |
| `b374afda5bfa488357b55ce6d4214e0b09aee59d` | `NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` |
| `f60692b0e904c8dfb2c9d1a07e8cfc4629f5e6ce` | `nvmtl/libnullarc_air_nir.dylib` |
| `db9542823f9790d82fb6157d67e30dd5dfef5040` | `nvmtl/libphxvcnvt.dylib`, `libnmxvt.dylib`, `libnvencvt.dylib` (3 identical copies) |
| `7a3d5b10ace6c3d21d6d02c54c851f1e5528d462` | `NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib` |
| `cc6e91c737330392ed8e5c111495866d2b4975c4` | `NVMTLDriver.bundle/Contents/MacOS/air-runtime/libLLVM.dylib` |
| `eb0b2195688537171afec10e8442b0beca54f516` | `NVMTLDriver.bundle/Contents/MacOS/air-runtime/libzstd.1.dylib` |
| `76382ae84de9b3f51308d889e47f38c6d50ede2f` | `nvmtl/libvulkan.1.4.362.dylib` |
| `8b3c737ffbab111c3f9c95ba81c14a5f0c985219` | `nvmtl/libvulkan_radeon.dylib` |
| `ed3251db5b7808d59254887acfb0166a6d5e67c0` | `PhxVcnVideoDecoder.bundle/Contents/MacOS/PhxVcnVideoDecoder` |

### 1.3 Loaded kexts & AuxKC

| Kext | Mach-O UUID | Notes |
| --- | --- | --- |
| `NMTrust` (`com.nullarc.NMTrust`) | `E5E800F4-1D9D-3636-95B5-68C2C8EA5672` | Strict AMFI allow-list plugin |
| `SMCPhxSensor` (`com.nullarc.SMCPhxSensor`) | `5425B172-CAFB-32D7-846C-59A060F2F3CF` | 11/11 AppleSMC sensor keys |
| `PhxCPPC` (`org.drip.PhxCPPC`) | `C21B84A9-8BBA-3D35-95DD-92322FE3D8CD` | Bounded boost ceiling |
| `PhxBringup` (`kKextBuild=36`, v2) | `A3FE3DB6-91C1-3EA8-831A-405A738EAFF6` | `phx-build=36`, `boot-state=2`, `startup=31`, `phx-debug=No` |
| `PhxAccel` (`com.nullarc.PhxAccel`) | `F7775D61-CFF7-3610-B018-D196DB13732B` | `NMXAccel` / `PhxAMDFB` / `PhxAGDC` |

AuxKC rebuilt with all 5 required kexts preserved: `AppleMobileDevice`, `HighPointIOP`, `HighPointRR`,
`PhxAccel`, `NMTrustList`.

---

## 2. Step Results

| Step | Probe / Check | Result | Key Metrics |
| --- | --- | --- | --- |
| 0 | Post-reboot baseline, signatures, trust | **PASS** | Boot `Sun Dec 20 18:00:54 2026`; `WindowServer` PID `204`; live UUIDs/CDHashes match §1; `NMTrustList.kext` 9 data entries; 5 kexts loaded; `nvrm610.conf` hardlink inode `7384478`; all 7 fault sysctls `0`; `nullarc_health_check.py --strict` **8 PASS / 0 WARN / 0 FAIL** |
| 1 | Default RADV control & compatibility matrix | **PASS** | Dry-run exit `0`; live **11 PASS / 0 FAIL / 9 SKIPPED / 0 ABORTED**, `passed: true`. Skipped rows are missing optional external prerequisites (`native_compute_metal_e2e` ×3, MPS microbench, llama-bench/model, MLX, ffmpeg, Chrome) plus the documented interactive observer `video_uuremote_vcn_observer` (no active remote stream, 0 faults). VCN deltas: 1080p `+186` decodes, 4K Main10 `+96` decodes |
| 2a | `native_compute_probe` P0–P1 (10 modes) | **PASS 20/20** | All 10 modes (`clear`, `vecadd`, `reduce`, `batch-vecadd --batch 64`, `set0-vecadd`, `set0-batch-vecadd --batch 64`, `matmul`, `conv2d`, `reduce-f32`, `async-pipeline --total 64 --inflight 16`) bit-exact in both RADV control and opt-in native/nir; guard OK after each run |
| 2b | `metal_air_tex_probe` Stage 3 AIR→NIR 2D texture | **PASS 2/2 + 2/2** | Both `NVMTL_AIR_COMPILER_TEX=0` control and `=1` opt-in: `tex_copy_f32 PASS 4096/4096 max_delta=0.000000`, `tex_sample_f32 PASS 4096/4096 max_delta=0.000000`, `kernels=2 passed=2 failed=0`, `compile_failures=0` |
| 2c | `metal_native_compute_p2_probe` | **PASS 4/4 + 4/4** | `lds_reduction`, `atomic_histogram`, `indirect_batch_chain`, `failclosed_lds_64k` (`66048 > 65536` rejected pre-dispatch) all PASS in control and opt-in |
| 2d | `metal_native_compute_p3_probe` (PR `#154` re-test) | **PASS** | Previous r1 `library_compile` error in `p3_quant_matmul_gemv` gone: both control and opt-in exit `0`, `MODE=live gpu_calls=1 state=compiled`; offline `--self-test` **6/6 PASS** (`quant_matmul_gemv rows=64 y0=120.00 tiled_match=1`), `--validate-source OK kernels=4 tokens=12 source_bytes=3868` |
| 3a | Native render G1 & G1 Metal probes | **PASS 4/4 + 4/4** | `native_render_g1_probe --live --suite`: 4-scene suite PASS both modes (3 live scenes + 1 dry-run fallback rejection, 0 faults, 0 leaked BOs); `metal_native_render_g1_probe --live`: `scenes=3 passed=3 failed=0`, all `4096/4096` exact in both modes |
| 3b | `metal_native_render_g1_compositor_probe` | **PASS 3/3** | Control, opt-in, and opt-in + `NVMTL_RENDER_SHADOW_DIFF=1 NVMTL_RENDER_SHADOW_DIFF_TOL=1`: all `status=PASS gpu_calls=1`; guard OK after each |
| 3c | Native render G2 3D & G2 Metal probes | **PASS 4/4 + 6/6** | `native_render_g2_probe --live --suite`: 4-scene suite PASS both modes (`3d-indexed-triangle-color`, `3d-depth-occlusion`, `3d-mrt2-dual-target`, `3d-fallback-rejection`); `metal_native_render_g2_probe --live`: `scenes=5 checks=6 passed=6 failed=0`, all `4096/4096` exact in both modes |
| 3d | `native_blit_metal_e2e` | **PASS 3/3** | Tests 1–7 ALL PASS each; native stats `ok=10 fallback=3 cbs=10 bytes=464477`; native+compute run `dispatches_native=1 dispatches_radv=0` |
| 4a | VCN 1080p full live matrix | **PASS** | H.264 8-bit / HEVC 8-bit / HEVC Main10 encode+decode hardware + `libphxvcnvt` selected, 3 frames, 0 errors; VP9 preflight `-12906` INFO (0 plugin calls); AV1 8/10-bit preflight `hw=1`; decodes `284→308`, encodes `147→162`, errors `0→0`, resets `0→0` |
| 4b | VCN 4K UHD (`3840x2160`, 15 frames) | **PASS** | H.264 NV12, HEVC 8-bit NV12, HEVC Main10 P010 (`0x78343230`) all 15 frames 0 errors; GPUVM active; decodes `308→404`, encodes `162→213`, errors `0→0`, resets `0→0` |
| 4c | VCN AV1 8-bit 1080p real fixture | **PASS** | `av1_pattern_8_1080p.ivf`: `hw=1`, 3 frames, 0 errors, NV12 (`0x34323076`), luma mean `119.250` (min 16 / max 235), hash `0xd75838c5`, exact pattern match; decodes `404→407`, errors `0→0` |
| 4d | VCN AV1 10-bit 1080p real fixture | **PASS** | `av1_pattern_10_1080p.ivf`: `hw=1`, 3 frames, 0 errors, P010 (`0x78343230`), luma mean `477.000` (min 64 / max 940), hash `0xc3f0d1c5`, exact pattern match; decodes `407→408`, errors `0→0` |
| 4e | VCN VP9 8-bit 1080p broker check | **PASS** | Documented macOS x86_64 VT codec-set boundary reproduced: `status=-12906 kVTCouldNotFindVideoDecoderErr`, `plugin factory calls=0`; errors `0→0`, resets `0→0` |
| 4f | VCN 1080p synthetic VP9/AV1 submit (PR `#154` re-test) | **PASS (AV1 8-bit + 10-bit)** | Synthetic AV1 8-bit PASS (`created=1 hw=1 frames=1 errors=0 pixfmt=0x34323076 1920x1080`); synthetic AV1 10-bit PASS (`created=1 hw=1 frames=1 errors=0 pixfmt=0x78343230 1920x1080`); both `libphxvcnvt decoder selected (1 calls)`; decodes `412→416`, encodes `213→213`, errors `0→0`, resets `0→0`, `gpuvm_faults 0→0`, `gpuvm_bos 0→0`, `phx-vcn-timeout-status=0`; HEVC RE fallback PASS |
| 4g–4h | 4K AV1 8-bit / 10-bit IVF fixtures | **NOT RUN (blocked)** | No valid 4K AV1 fixture: the staged r2 probe embeds spec-valid 1920x1080 lossless keyframes only; r1 4K synthetic AV1 files are the withdrawn non-conformant bitstream and were intentionally not submitted. No local AV1 encoder exists. 1080p AV1 8/10-bit covered by 4c/4d/4f. Guards OK |
| 4i | 4K VP9 8-bit broker check | **PASS** | `status=-12906 kVTCouldNotFindVideoDecoderErr`, `plugin factory calls=0` on a 3840x2160 synthetic VP9 IVF; decodes `416→416`, errors `0→0`, resets `0→0` |
| 5.1 | Offline tessellation gates (PR `#128`) | **PASS** | `test_nmplugin_tess_synth: 84 checks, 0 failure(s)`; wiring `Ran 5 tests … OK`; make rc=0 |
| 5.2 | SceneKit Metal probe (`scenetest.m`, 4x MSAA PBR + shadow) | **PASS** | `scn 1280x720 frames 226 fps 45.2 frame ms avg 22.14 p50 16.97 p95 41.71 max 54.5 cpu ms/frame 3.59`; exit 0; guard OK (two informational `surface 23 export refused (-2/2)` lines, no fault counters) |
| 5.3 | P9-1 opt-in `NVMTL_BACKEND=native` smoke | **PASS 3/3** | `metal_air_tex_probe` 2/2 PASS `4096/4096`; `metal_native_compute_p2_probe` 4/4 PASS; `metal_native_compute_p3_probe` control compile PASS; default passthrough, 0 faults |
| 5.4 | Benchmark dashboard & telemetry | **PASS (offline)** | During r2, the clean filtered run exited `0`, `passed: true`, `has_any_fault_drift: false`, 0 regressions, 0 PII tokens; the raw full-JSON run exited `1` solely because the old classifier mapped the documented SKIPPED interactive observer `video_uuremote_vcn_observer` to `bit_exact=False` (matrix overall PASS, 0 faults). The release closeout PR fixes `tools/nullarc_bench_dashboard.py` so SKIPPED rows stay informational (`bit_exact=None`); raw input now exits `0`, `passed: true`, 0 regressions while FAIL/ABORTED/fault-drift/bit-exact mismatches still gate |
| 6 | Final Wave 6 health check & invariants | **PASS** | `nullarc_health_check.py --strict` **8 PASS / 0 WARN / 0 FAIL**; all 7 fault sysctls `0`; `WindowServer` PID `204`; `nvrm610.conf` inode `7384478`; UUIDs/CDHashes unchanged; VCN `decodes=416 encodes=213 errors=0 resets=0 gpuvm_bos=0 gpuvm_bytes=0 gpuvm_faults=0`; `nmtrust_hashes=9` |

---

## 3. Fault & Invariant Summary

| Invariant | Start | End | Delta / Status |
| --- | --- | --- | --- |
| `debug.phx_pm_errors` | 0 | 0 | 0 |
| `debug.phx_hang_kills` | 0 | 0 | 0 |
| `debug.phx_soft_resets` | 0 | 0 | 0 |
| `debug.phx_uma_vram_faults` | 0 | 0 | 0 |
| `debug.phxfb_zc_faults` | 0 | 0 | 0 |
| `debug.phx_vcn_errors` | 0 | 0 | 0 |
| `debug.phx_vcn_resets` | 0 | 0 | 0 |
| `debug.phx_vcn_gpuvm_faults` | 0 | 0 | 0 |
| `WindowServer` PID | 204 | 204 | unchanged |
| `nvrm610.conf` inode (both paths) | 7384478 | 7384478 | unchanged |
| `phx-build` / `phx-boot-state` / `phx-startup` | 36 / 2 / 31 | 36 / 2 / 31 | unchanged |
| `NMTrustList.kext` data entries / `nmtrust_hashes` | 9 / 9 | 9 / 9 | unchanged |
| `kern.boottime` | `Sun Dec 20 18:00:54 2026` | `Sun Dec 20 18:00:54 2026` | no reboot during run |
| Live UUIDs | `88CF7B6B`, `3841A77D`, `BAD2A66A`, `65EF6591` | same | unchanged |
| Rollback script | staged | present | not needed / not executed |

VCN cumulative counters across Step 4: `debug.phx_vcn_decodes 284 → 416 (+132)`,
`debug.phx_vcn_encodes 147 → 213 (+66)`, `debug.phx_vcn_errors 0 → 0`,
`debug.phx_vcn_resets 0 → 0`, `debug.phx_vcn_gpuvm_faults 0 → 0`, final
`debug.phx_vcn_gpuvm_bos = 0`, `gpuvm_bytes = 0`.

Transient note: after 4c (AV1 8-bit real fixture) `debug.phx_vcn_gpuvm_bos` read `9` immediately
post-exit, then `1` after 4d, and drained to `0` by 4e; all subsequent probes (4f, 4i, final) read `0`
with `gpuvm_bytes = 0`.

---

## 4. PR `#154` Re-Test Verdict

- **Synthetic AV1 10-bit timeout fix (Step 4f):** PASS. Spec-valid 1080p AV1 Main10 lossless keyframe
  decoded in hardware (`hw=1 frames=1 errors=0 pixfmt=0x78343230 1920x1080`) with
  `debug.phx_vcn_errors 0→0`, `debug.phx_vcn_resets 0→0`, `debug.phx_vcn_gpuvm_faults 0`,
  `phx-vcn-timeout-status=0`, clean BO drain (`gpuvm_bos=0`). The r1 failure
  (`phx-vcn-timeout-status=38`, `errors 0→2`, `gpuvm_bos 12→0`) did not reproduce.
- **P3 probe MSL compile fix (Step 2d):** PASS. `metal_native_compute_p3_probe --live` exits `0` with
  `state=compiled` in both control and opt-in (`NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_P3=1`); the r1
  input-declaration error in `p3_quant_matmul_gemv` is resolved.

---

## 5. Deviations & Boundaries

1. **Zero-`phxdebug=1` host:** this host runs the in-kernel boot baseline (`phx-debug=No`,
   `phx-build=36`, `phx-boot-state=2`, `phx-startup=31`); `boot-args` was not modified.
2. **4K AV1 8/10-bit (Steps 4g/4h):** not run — no valid 4K AV1 fixture exists (r1 files are the
   withdrawn non-conformant bitstream; no local AV1 encoder). 1080p AV1 8/10-bit is covered by 4c/4d
   (real fixtures) and 4f (synthetic).
3. **P3 live probe:** the staged `--live` path compiles the 4-kernel MSL library and exits
   (`gpu_calls=1 state=compiled`); it does not dispatch P3 workloads. Workload correctness was verified
   offline via `--self-test` (6/6) and `--validate-source`.
4. **VP9 boundary:** macOS x86_64 VideoToolbox returns `-12906 kVTCouldNotFindVideoDecoderErr` before the
   plugin factory is called (OS codec-set boundary); 1080p and 4K broker checks pass with 0 plugin calls
   and 0 faults.
5. **Dashboard classifier:** the r2 raw-JSON exit `1` was caused solely by the SKIPPED observer mapping;
   fixed in the release closeout PR (see Step 5.4).
6. **SceneKit probe:** `scenetest scn` prints two informational `surface 23 export refused (-2/2)` lines;
   no fault counters changed.
7. **No live system mutation:** `/System`, `/Library`, EFI, `nvrm610.conf`, `boot-args`, AuxKC, and
   `NMTrustList.kext` were not modified during acceptance; only read-only `codesign` checks were run.

---

## 6. Evidence Archive Index (sanitized filenames)

- `guard.sh`, `lib.sh`, `step2.sh`, `step3.sh`, `step4.sh` — 7-fault guard and probe runner scripts
- `step0-baseline.txt` — post-reboot baseline, UUIDs/CDHashes, trust, ioreg, health check
- `step1-radv-compat.txt`, `step1-compat-dry-run.md`, `wave6_compat_live.{json,md,stdout.txt,stderr.txt}`
- `step2a-native-compute.txt`, `step2b-air-tex.txt`, `step2c-compute-p2.txt`, `step2d-compute-p3.txt`
- `step3a-render-g1.txt`, `step3b-render-g1-compositor.txt`, `step3c-render-g2.txt`, `step3d-blit-e2e.txt`
- `step4-dry-run.txt`, `step4-vcn-media.txt`, `step4-individual/4a…4f,4i.{txt,stdout,stderr}`
- `step5-extra-runbook.txt`, `step5-tess-gate.txt`, `scenetest`, `scenetest-build.log`
- `wave6_final_dashboard.{md,html,json}`, `wave6_final_dashboard.raw.{md,html,json}`,
  `wave6_compat_live_dashboard_input.json`, `dashboard.{stdout,stderr}.txt`,
  `dashboard.raw.{stdout,stderr}.txt`
- `step6-final-health.txt`, `ACCEPTANCE-SUMMARY.md`

Related repository documents:
[`RELEASE-v0.8.0.md`](RELEASE-v0.8.0.md) ·
[`RELEASE-v0.8.0-DRAFT.md`](RELEASE-v0.8.0-DRAFT.md) ·
[`RELEASE-PROCESS.md`](RELEASE-PROCESS.md) ·
[`WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md`](WAVE6-FINAL-ACCEPTANCE-RUNBOOK.md) ·
[`WAVE6-FINAL-STAGING-1AA491DF.md`](WAVE6-FINAL-STAGING-1AA491DF.md).
