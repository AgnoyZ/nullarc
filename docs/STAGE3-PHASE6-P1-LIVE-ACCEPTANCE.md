# Stage 3 Phase 6 + Native Compute P1 — combined live 780M acceptance

**Status: accepted live on the Radeon 780M.** The merged Stage 3 Phase 6 AIR compiler (PR #65) and Native
Compute P1 indirect dispatch (PR #64) were built together, installed atomically, and exercised by the real
Metal API harness on the live 780M. All four runs pass 100% bit-exactly with zero fault-counter drift and
WindowServer PID **204** unchanged. Two live-only defects were found and fixed before acceptance:

1. **P1 MEC indirect dispatch** — the first combined install emitted `PKT3_SET_BASE` + the 2-payload
   `PKT3_DISPATCH_INDIRECT`; the GFX11 MEC compute queue does not accept `SET_BASE`, the CP hung, and the host
   panicked on a WindowServer watchdog timeout. P1 now emits the 4-dword MEC 3-payload
   `PKT3_DISPATCH_INDIRECT` (`0xC0021602`, 64-bit effective VA, initiator `0x00008005`) and the CP-walk gate
   rejects `SET_BASE` and the legacy 2-payload form.
2. **Stage 3 2-D built-in RSRC2** — `matmul_128_f32` (`16×16×1`, three `uint2` built-ins) compiled with
   `RSRC2=0x0002008C` (`TGID_Y_EN=0`, `TIDIG_COMP_CNT=0`), so the hardware never populated `workgroup_id.y` or
   `local_invocation_id.y` and every element was wrong. The front end now registers `workgroup_ids[0..2]` for the
   declared vector width and the compiler enables the matching `TGID_Y/Z_EN` and `TIDIG_COMP_CNT` bits; the live
   matmul kernel reports `RSRC2=0x0002098C` (`TGID_Y_EN=1`, `TIDIG_COMP_CNT=1`) and is bit-exact.

Date: 2026-12-18.
Branch: `AgnoyZ/phase6-p1-live-acceptance`, based on `origin/main` `e404012` (PR #65 `a06503a` + PR #64 `e404012`).
Default paths (`NVMTL_COMPUTE_BACKEND` unset/`radv`, or `NVMTL_AIR_COMPILER` unset) never `dlopen` the AIR dylib
and keep every AIR telemetry counter at zero.

---

## 1. Result in one table

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **Default unset** | No behavior change; no `dlopen`; bit-exact | `dispatches_native=0 radv=0 indirect=0`; all AIR counters 0; all outputs bit-exact; 0 faults; PID 204 | **PASS** |
| **Default `radv`** | Same as unset | `native=0 radv=0 indirect=0`; all AIR counters 0; all outputs bit-exact; 0 faults; PID 204 | **PASS** |
| **Native without AIR** | Direct + MEC indirect native; texture fails closed to RADV; no `dlopen` | `dispatches_native=418 radv=1 native_indirect=1`; 1 texture fallback; all AIR counters 0; indirect CB 4096/4096 bit-exact; all outputs bit-exact; 0 faults; PID 204 | **PASS** |
| **Opt-in native + `nir`** | AIR ISA executes all four MSL kernels; MEC indirect native; 0 fallbacks | `attempts=4 hits=4 fallbacks=0 dlopen_ok=1 compile_failures=0 dispatches_air_nir=417`; `native=418 radv=1 indirect=1`; matmul 16384/16384 and indirect 4096/4096 bit-exact; 0 faults; PID 204 | **PASS** |
| **P1 MEC indirect** | 4-dword `PKT3_DISPATCH_INDIRECT`, no `SET_BASE`, 64-bit effective VA | live indirect-dispatch CB 4096/4096 max abs err 0 on both native runs; offline CP-walk gate rejects legacy forms | **PASS** |
| **Stage 3 2-D RSRC2** | Enable Y workgroup/local IDs for `uint2` built-ins | fixture `RSRC2=0x0002098C` (`TGID_Y_EN=1`, `TIDIG_COMP_CNT=1`); live matmul `RSRC2=0002098C`; 16384/16384 bit-exact | **PASS** |
| **Live install** | Atomic swaps, 8-CDHASH trust list, 5-kext AuxKC, rollback | driver `7B8520DB…` (`8d6f2a43…`) + dylib `1B1D9799…` (`ffffd73d…`); trust list 8 unique CDHashes; AuxKC 5 kexts; rollback scripts retained | **PASS** |
| **System health** | 0 faults, PID 204, zerocopy unchanged, kext build 36 | all 5 counters 0 before/after every run; PID 204; zerocopy `0/1/0/0/0`; `phx-build = 36` | **PASS** |

---

## 2. Two root causes and fixes

### 2.1 Native Compute P1 — GFX11 MEC `PKT3_DISPATCH_INDIRECT` (`src/nmplugin/nvmtl_pm4_compute.{h,c}`)

Native Compute submits to `NVMTL_PM4_IP_COMPUTE`, the GFX11 **MEC** compute queue, not the GFX/PFP front end.
The first combined install (r1) emitted the non-MEC sequence `PKT3_SET_BASE` (`0xC0021102`) + 2-payload
`PKT3_DISPATCH_INDIRECT` (`0xC0011602`). Live run 3 failed at the indirect-dispatch CB with command-buffer
status 5; `debug.phx_hang_kills` and `debug.phx_soft_resets` moved, WindowServer crashed repeatedly and the host
panicked on a userspace watchdog timeout. The offline tests did not catch it because they validated the packet
walk against the same non-MEC assumption.

Mesa's GFX11 compute path (`radv_cmd_buffer.c:15153-15188`) shows MEC does not use `SET_BASE`; MEC
`PKT3_DISPATCH_INDIRECT` carries the full 64-bit effective VA in a 4-dword (3-payload) packet:

```
PKT3_DISPATCH_INDIRECT (opcode 0x16)
  dword 0  header        PKT3(0x16, 3) | PKT3_SHADER_TYPE_S(1)              = 0xC0021602
  dword 1  effective_va  (uint32_t)((indirect_va + indirect_offset) & 0xFFFFFFFF)
  dword 2  effective_va  (uint32_t)((indirect_va + indirect_offset) >> 32)
  dword 3  initiator     COMPUTE_SHADER_EN | FORCE_START_AT_000 | CS_W32_EN = 0x00008005
```

Changes:

- `nvmtl_pm4_validate_indirect` keeps non-zero 4-byte-aligned VA, 4-byte-aligned offset, `offset + 12 <= size`
  without overflow, 64-bit effective-VA wrap refusal and GFX11 threadgroup limits; the `SET_BASE` 8-byte fold
  and its 32-bit `data_offset` bound are gone.
- `nvmtl_pm4_stage1c_dwords` / `nvmtl_pm4_batch_dispatch_dwords` size an indirect dispatch at **4** dwords
  (one fewer than `DISPATCH_DIRECT`'s 5).
- `nvmtl_pm4_validate_ib` refuses `PKT3_SET_BASE` (`0x11`) on MEC streams and accepts only the exact 3-payload
  `0xC0021602` header with a non-zero 4-byte-aligned 64-bit VA and `COMPUTE_SHADER_EN | CS_W32_EN`; the legacy
  2-payload form and wrong payload counts fail closed. Scratch validation is unchanged.
- `nvmtl_pm4_validate_indirect` still feeds the runtime and async VMID B arena/poison gates unchanged.

See `docs/NATIVE-COMPUTE-P1-INDIRECT.md` for the full packet and validation contract.

### 2.2 Stage 3 Phase 6 — 2-D built-in RSRC2 (`tools/stage3_air_nir_poc/air_nir_{frontend,compiler}.c`)

The r2 live run 4 showed `matmul_128_f32` (`16×16×1`, `uint2` `gid`/`tid`/`grp`) compiling cleanly through ACO
but producing 16384/16384 wrong elements (first `[0]` got 276.9706, expected 37). Its AIR hit reported
`RSRC2 = 0x0002008C`: `USER_SGPR=6`, `TGID_X_EN=1`, **`TGID_Y_EN=0`**, **`TIDIG_COMP_CNT=0`**, `LDS_SIZE=4`
blocks. Two independent front-end/compiler bugs caused it:

1. `air_nir_compile_text` registered only `args.workgroup_ids[0]`. `ac_nir_lower_intrinsics_to_args` leaves
   `workgroup_id.y`/`.z` as `undef` when `workgroup_ids[1..2].used` are false.
2. `air_nir_to_isa` computed `uses_block_id[3]`/`uses_thread_id[3]` from a single boolean per kind, always setting
   index 0 only. `derive_rsrc` therefore never set `RSRC2.TGID_Y_EN` (bit 8) or `TIDIG_COMP_CNT` (bits
   `[12:11]`), so the hardware never packed `local_invocation_id.y` into VGPR0 or supplied `TGID_Y`.

Fixes:

- `air_arg_meta` vector width (`uint`/`uint2`/`uint3`) now drives the width: `air_nir_arg_type_components()` is
  shared with the compiler. `air_nir_shader.has_wg_id` becomes `bool has_wg_id[3]`.
- The front end marks `has_wg_id[0..comps-1]` for `threadgroup_position_in_grid` and `thread_position_in_grid`,
  registers `workgroup_ids[0]`, `[1]`, `[2]` in RADV order after the USER_DATA SGPRs, and extends the
  fail-closed SGPR-offset invariant to every registered dimension.
- `air_nir_to_isa` sets `uses_block_id[d]`/`uses_thread_id[d]` for each declared component; `derive_rsrc` then
  emits `TGID_X/Y/Z_EN` and `TIDIG_COMP_CNT = last_dim` (0/1/2).
- Fixture `matmul_128_f32`: ISA stays 404 B / 101 instructions; `RSRC2` is now `0x0002098C`
  (`USER_SGPR=6`, `TGID_X_EN=1`, `TGID_Y_EN=1`, `TIDIG_COMP_CNT=1`, `LDS_SIZE=4`). The lowered NIR shows
  `workgroup_id` loaded from `base=3` (X) and `base=4` (Y) and `local_invocation_id.y` extracted from VGPR0
  bits `[19:10]`, matching RADV's compute layout.
- `tests/test_stage3_phase6.py` pins the new `RSRC2` and asserts `TGID_Y_EN=1` and `TIDIG_COMP_CNT>=1` for the
  2-D `matmul_128_f32` fixture.

---

## 3. Staged and live artifacts

Every artifact was built with `nice -n 15`, ad-hoc signed ONLY inside `/tmp/nullarc-phase6-p1-{r2,r3}-stage/`,
verified there, and installed as root by copying to a same-directory sibling on the resolved
`/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU` tree and swapping with
`renamex_np(..., RENAME_SWAP)`. No live file was `codesign`ed in place.

### 3.1 Artifact identity

| Stage | Artifact | UUID | SHA-256 | CDHash |
| --- | --- | --- | --- | --- |
| Pre-install baseline (v0.7.0) | `NVMTLDriver` | `303DAFC3-B3F4-3C01-9880-A8A30B352EEF` | `28787da79522ac71af714a7359bc0fd4a43f354953f2671d27008ba496305f05` | `3023f997aa8716376a9c77b64496e2b3fb26ffdd` |
| Pre-install baseline (v0.7.0) | `libnullarc_air_nir.dylib` | `8AD4F5E2-C785-363D-9421-CBC7DA091FE3` | `ac6e3237396de553a8e0b2df640b0688745ff9446ce407e47f60d55d8d5b6f6f` | `c37ac5bdc924516d878110426df5bb4788a6ce2d` |
| r1 (combined, before fixes) | `NVMTLDriver` | `BDBA65C5-7B52-3DC3-A3A3-A9C849C7F11B` | `3069c1c6b4c5abebb8d810bcc59093dc830805790240bc729863197e3ccb8b7a` | `b87b57cd5708f86975821cbc21c78fb4c5280932` |
| r1 (combined, before fixes) | `libnullarc_air_nir.dylib` | `F886D933-6098-3A41-9030-4BFC081FCD14` | `7892c4761f59aa6532762c23b7aa064efdb5328e65225e4e1798b4b1e9d5a615` | `bf66732ee2b5d05803732ccc3fec4c51362ac8c3` |
| r2 (MEC fix) | `NVMTLDriver` (final live) | `7B8520DB-86DE-3E65-BD9C-729DF306248D` | `92bbe9a61661c23283c80aaa85a0269d2f84905c0abe36ff49c4ab59f8e5308c` | `8d6f2a43bcf8127bcd9e08b393e78dacb20be348` |
| r3 (2-D RSRC2 fix) | `libnullarc_air_nir.dylib` (final live) | `1B1D9799-5927-3E10-8B5A-E65220F6729F` | `55d7d5448523161d7c04ed20395008f59aea61eed13bf50abdce46933b012a73` | `ffffd73d84ea1d469283828996e08c4c411c451d` |

Final live files: `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/PhxGPU/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver`
(1,815,056 bytes, `root:wheel 0755`, identifier `com.nullmoth.NVMTLDriver`) and
`.../PhxGPU/nvmtl/libnullarc_air_nir.dylib` (13,970,912 bytes, `root:wheel 0755`). Staged dylib checks:
`nm -gU` exports only `_nullarc_air_nir_abi_version`, `_nullarc_air_nir_compile`,
`_nullarc_air_nir_result_free`; `otool -L` links only the install name plus `libc++.1.dylib`,
`libSystem.B.dylib`, `libz.1.dylib`.

### 3.2 Trust list, AuxKC and rollback

- `/Library/Extensions/NMTrustList.kext` regenerated with
  `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext ... --extra-binary /Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib`:
  **8 unique CDHashes**, including the final driver `8d6f2a43bcf8127bcd9e08b393e78dacb20be348` and dylib
  `ffffd73d84ea1d469283828996e08c4c411c451d`.
- `AuxiliaryKernelExtensions.kc` rebuilt with `kmutil create`; `kmutil inspect` verified all **5** existing
  entries are preserved: `com.luuumi.PhxAccel`, `com.nullarc.NMTrustList`,
  `com.highpoint-tech.kext.HighPointIOP`, `com.highpoint-tech.kext.HighPointRR`,
  `com.apple.driver.AppleMobileDevice`.
- `codesign --verify --deep --strict` passes on the live bundle and `codesign --verify --strict` on the live
  dylib.
- Rollback state (all retained; earlier backups were checksum-verified untouched by later installs):
  - Final r3 rollback: `/private/var/db/nullarc-phase6-p1-r3-20261218/rollback-r3.sh` restores the previous
    dylib (`F886D933`), `NMTrustList.kext` and `AuxiliaryKernelExtensions.kc`.
  - r2 rollback: `/private/var/db/nullarc-phase6-p1-r2-20261218/rollback-r2.sh` restores the r1 driver
    (`BDBA65C5`), trust list and AuxKC.
  - Golden v0.7.0 rollback: `/private/var/db/nullarc-phase6-p1-20261218/rollback-phase6-p1.sh` atomically
    restores both the original baseline driver (`303DAFC3`) and dylib (`8AD4F5E2`) plus trust list and AuxKC.

### 3.3 OS-side note

Swapping `/Library/Extensions/NMTrustList.kext` fires a `kernelmanagerd` fsevents callback over
`/Library/Extensions`. During the r1 install this transiently loaded the AuxKC HighPoint storage kexts and their
system-KC dependency `IOSCSIParallelFamily`; the HighPoint kexts unloaded themselves about 60 s later while
`IOSCSIParallelFamily` remained until the OS reboot that followed the run-3 panic. After the reboot and the r2/r3
installs the loaded kext baseline is unchanged; the nullarc/Phx kexts (`NMTrust`, `PhxBringup`, `PhxAccel`,
`SMCPhxSensor`, `PhxCPPC`) stayed loaded throughout.

---

## 4. Live 780M Metal API runs

All runs: `euid=501`, `nice -n 15`, `--iters 20`, Wave32 interlock (`NVMTL_COMPUTE_WAVE_SIZE=32`,
`RADV_PERFTEST=cswave32`), `NVMTL_AIR_NIR_DYLIB` unset so the installed dylib was exercised, isolated
`NVMTL_LOG_PATH`, sequential, fail-fast. Each run samples WindowServer PID and the five `debug.phx*` counters
before and after every submission.

### 4.1 Result table

| Run | Env | Native / RADV / indirect | AIR telemetry | Outputs | Verdict |
| --- | --- | --- | --- | --- | --- |
| Default unset | `NVMTL_COMPUTE_BACKEND` and `NVMTL_AIR_COMPILER` unset | `native=0 radv=0 indirect=0` | attempts 0, hits 0, fallbacks 0, dlopen_ok 0, dispatches_air_nir 0 | all bit-exact (max abs err 0) | **PASS** |
| Default `radv` | `NVMTL_COMPUTE_BACKEND=radv` | `native=0 radv=0 indirect=0` | all 0 | all bit-exact | **PASS** |
| Native without AIR | `NVMTL_COMPUTE_BACKEND=native`, `NVMTL_AIR_COMPILER` unset | `native=418 radv=1 indirect=1` (1 texture fallback) | attempts 0, hits 0, fallbacks 0, dlopen_ok 0, dispatches_air_nir 0 | all bit-exact, incl. indirect CB 4096/4096 | **PASS** |
| Opt-in `native` + `nir` | `NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir` | `native=418 radv=1 indirect=1` (1 texture fallback) | attempts 4, hits **4**, fallbacks 0, dlopen_ok 1, compile_failures 0, **dispatches_air_nir=417** | all bit-exact, incl. matmul 16384/16384 and indirect 4096/4096 | **PASS** |

Bit-exact elements per run: `vecadd_f32` 4096/4096, `scale_bias_f32` 4096/4096, `matmul_128_f32` 16384/16384,
`accum_f32` chained ×16 4096/4096, async 16×4096, MTLSharedEvent chain 4096/4096, mixed blit+compute 4096/4096,
texture-bound 256/256, indirect-dispatch 4096/4096 — all with max abs err 0.

### 4.2 Opt-in AIR compiler results (real Metal MSL kernels, Run 4)

| MSL kernel | tg | AIR result | ISA | RSRC1/2/3 | user_sgpr | layout |
| --- | --- | --- | ---: | --- | ---: | --- |
| `vecadd_f32` | 64×1×1 | **hit** | 120 B | `202C0001/0000008C/00000030` | 6 | direct, bindings valid |
| `scale_bias_f32` | 64×1×1 | **hit** | 96 B | `202C0001/00000088/00000030` | 4 | direct, bindings valid |
| `accum_f32` | 64×1×1 | **hit** | 100 B | `202C0001/00000088/00000030` | 4 | direct, bindings valid |
| `matmul_128_f32` | 16×16×1 | **hit** | 412 B | `002C0003/0002098C/00000050` | 6 | direct, bindings valid |

`dispatches_air_nir=417` is every direct native dispatch (418 native minus the 1 MEC indirect dispatch, which
uses the Native Set-0 path); the single texture-bound dispatch falls back to RADV.

### 4.3 P1 MEC indirect proof

Both native runs execute `indirect-dispatch CB: 4096/4096 elements OK (max abs err 0)` and report
`dispatches_native_indirect=1`; the texture-bound CB reports `dispatches_radv=1` with the texture fallback
counter at 1. No `SET_BASE` packet is emitted or accepted; 20-iteration latency and the whole chain complete
with zero fault drift.

### 4.4 Latency comparison (20-iteration medians)

| Run | `vecadd_f32` | `scale_bias_f32` | `matmul_128_f32` | 16-CB async batch |
| --- | ---: | ---: | ---: | ---: |
| Default unset (RADV path) | 0.167 ms | 0.207 ms | 0.159 ms | 1.097 ms/batch (68.6 µs/CB) |
| `radv` baseline | 0.157 ms | 0.216 ms | 0.160 ms | 0.950 ms/batch (59.4 µs/CB) |
| `native` without AIR | 0.148 ms | 0.142 ms | 0.140 ms | 0.645 ms/batch (40.3 µs/CB) |
| `native` + AIR (`nir`) | 0.129 ms | 0.142 ms | 0.155 ms | 0.991 ms/batch (62.0 µs/CB) |

Single-run 20-iteration medians recorded for comparison, not a statistical benchmark claim.

### 4.5 System health snapshot

Before and after every live run:

```
WindowServer PID = 204 (unchanged across all four runs)
debug.phx_pm_errors = 0        debug.phx_hang_kills = 0
debug.phx_soft_resets = 0      debug.phx_uma_vram_faults = 0
debug.phxfb_zc_faults = 0
debug.phx_surfshare = 0        debug.nvaccel_iop = 1
debug.nvaccel_iop_flip = 0     debug.phxfb_zerocopy = 0
debug.phxfb_zc_async = 0
phx-build = 36
```

The zero-copy sysctls were recorded read-only and stayed at the pre-install baseline `0/1/0/0/0` with zero
drift. `nvrm610.conf`, `app-profiles.conf`, EFI, NVRAM, SIP, AMFI, `boot-args`, `PhxBringup.kext` and
`PhxAccel.kext` were not touched.

---

## 5. Offline validation

All commands run with `nice -n 15`; CPU only, no device opened, no GPU work.

| Check | Result |
| --- | --- |
| `make check-native-compute-compile` | **OK** — 7 TUs, `-std=c11 -Wall -Wextra -Werror`, zero warnings |
| `make test-native-compute-backend` | **PASS** — backend 3718 checks + zero-copy 333 checks (ASan+UBSan) |
| `make check-stage3-air-nir-phase5` | **OK** — 38 tests (6 Mesa-dependent skipped) |
| `python3 -B tests/test_stage3_phase6.py` with `MESA_BUILD=.../build-dbg` | **OK** — 20 tests |
| `python3 -B tests/test_stage3_phase6.py` with `MESA_BUILD=.../build` | **OK** — 20 tests |
| `make check-nmplugin-compile` | **OK** — full umbrella syntax-only |
| `python3 -B tests/test_nmplugin_descriptor_mask.py` | **PASS** — 324 cases × 3 mask modes |
| `make native-compute-metal-e2e-build` | **OK** — harness compiled |

P1 offline coverage now includes a 4-dword MEC `DISPATCH_INDIRECT` layout check (`effective_va = va + offset`),
rejection of `PKT3_SET_BASE`, the legacy 2-payload `0xC0011602` header and wrong payload counts, 64-bit VA
alignment/wrap refusal, and the runtime/async 16-CB indirect paths. Stage 3 offline coverage pins
`matmul_128_f32` `RSRC2=0x0002098C` and asserts `TGID_Y_EN=1`, `TIDIG_COMP_CNT>=1`, 404 B / 101 instructions,
LDS 2048, `user_sgpr=6`, 86-dword IB, plus the existing G1/G2 zero-diagnostics and Wave32 checks.

---

## 6. Files changed

| Path | Role |
| --- | --- |
| `src/nmplugin/nvmtl_pm4_compute.{h,c}` | MEC 3-payload `DISPATCH_INDIRECT` emission, 4-dword sizing, CP-walk gate rejecting `SET_BASE`/2-payload, 64-bit effective-VA validation |
| `src/nmplugin/nvmtl_native_{compute.c,driver.h,runtime.c}` | comment updates for the MEC packet |
| `tools/stage3_air_nir_poc/air_nir_internal.h` | `has_wg_id[3]`; shared `air_nir_arg_type_components()` |
| `tools/stage3_air_nir_poc/air_nir_frontend.c` | register `workgroup_ids[0..2]` for declared 2-D/3-D vector width; invariant loop |
| `tools/stage3_air_nir_poc/air_nir_compiler.c` | per-component `uses_block_id`/`uses_thread_id` so RSRC2 sets `TGID_Y/Z_EN` and `TIDIG_COMP_CNT` |
| `tests/test_native_compute_backend.c` | MEC `DISPATCH_INDIRECT` tests and `SET_BASE`/legacy rejection |
| `tests/test_stage3_phase6.py` | `matmul_128_f32` `RSRC2=0x0002098C`; `TGID_Y_EN`/`TIDIG_COMP_CNT` assertions |
| `tests/test_nmplugin_descriptor_mask.py` | comment refresh only |
| `tools/native_compute_metal_e2e.mm` | comment refresh only |
| `docs/NATIVE-COMPUTE-P1-INDIRECT.md` | MEC packet format and corrected contract |
| `docs/STAGE3-AIR-NIR-PHASE6.md` | matmul `RSRC2` updated to `0002098C`; 2-D fix note |
| `docs/STAGE3-PHASE6-P1-LIVE-ACCEPTANCE.md` | this report |

No kext, kernel, EFI, trust-list or installer source was changed; `kKextBuild` remains 36. Build artifacts under
`build/` and temporary install files under `/tmp/nullarc-phase6-p1-{r2,r3}-stage/` are not committed.

---

## 7. Reproduction

```
# offline gates
nice -n 15 make check-native-compute-compile
nice -n 15 make test-native-compute-backend
nice -n 15 make check-stage3-air-nir-phase5
nice -n 15 make check-nmplugin-compile
nice -n 15 make native-compute-metal-e2e-build
MESA_DIR=<mesa> MESA_BUILD=<mesa>/build-dbg nice -n 15 python3 -B tests/test_stage3_phase6.py
MESA_DIR=<mesa> MESA_BUILD=<mesa>/build     nice -n 15 python3 -B tests/test_stage3_phase6.py
nice -n 15 python3 -B tests/test_nmplugin_descriptor_mask.py

# staged Release dylib + driver build (staging dirs only; never codesign live files)
MESA_DIR=<mesa> MESA_BUILD=<mesa>/build nice -n 15 sh tools/stage3_air_nir_poc/build_dylib.sh /tmp/nullarc-phase6-p1-r3-stage/libnullarc_air_nir.dylib
OUT=/tmp/nullarc-phase6-p1-r2-stage/nmplugin-obj DRIVER_OUT=/tmp/nullarc-phase6-p1-r2-stage/NVMTLDriver.new nice -n 15 sh src/nmplugin/build.sh
# then ad-hoc sign in staging, atomically swap with renamex_np(RENAME_SWAP), regenerate NMTrustList.kext,
# rebuild AuxKC preserving all 5 kexts, and verify WindowServer PID + fault counters.

# live runs (owner approval, euid 501, Wave32 interlock required)
env -u NVMTL_COMPUTE_BACKEND -u NVMTL_AIR_COMPILER -u NVMTL_AIR_NIR_DYLIB NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST=cswave32 \
  nice -n 15 build/tools/native_compute_metal_e2e --iters 20
env -u NVMTL_AIR_COMPILER -u NVMTL_AIR_NIR_DYLIB NVMTL_COMPUTE_BACKEND=radv NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST=cswave32 \
  nice -n 15 build/tools/native_compute_metal_e2e --iters 20
env -u NVMTL_AIR_COMPILER -u NVMTL_AIR_NIR_DYLIB NVMTL_COMPUTE_BACKEND=native NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST=cswave32 \
  nice -n 15 build/tools/native_compute_metal_e2e --iters 20
env -u NVMTL_AIR_NIR_DYLIB NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir NVMTL_COMPUTE_WAVE_SIZE=32 RADV_PERFTEST=cswave32 \
  nice -n 15 build/tools/native_compute_metal_e2e --iters 20
```

**Rollback:** `/private/var/db/nullarc-phase6-p1-20261218/rollback-phase6-p1.sh` restores the v0.7.0 baseline
driver + dylib + trust list + AuxKC; `/private/var/db/nullarc-phase6-p1-r3-20261218/rollback-r3.sh` restores
the previous dylib only; no reboot is required by the scripts.
