# Stage 3 Phase 5B — live atomic install of `libnullarc_air_nir.dylib` and 780M Metal verification

**Status: Phase 5B complete.** The signed release `libnullarc_air_nir.dylib` and the updated
`NVMTLDriver` were installed atomically on the live machine (strict-AMFI trust list and AuxKC
regenerated, rollback ready), and the live 780M Metal end-to-end harness passed on the default
(`NVMTL_COMPUTE_BACKEND` unset and `radv`) and opt-in (`native` + `NVMTL_AIR_COMPILER=nir`)
paths with 0 fault counters, WindowServer PID **204** unchanged and zero-copy gates
**1/1/1/1/1**. Three real Metal MSL kernels (`vecadd_f32`, `scale_bias_f32`, `accum_f32`)
compiled through `libnullarc_air_nir.dylib` (`air_nir_dlopen_ok=1`, `air_nir_hits=3`); their
native runs were bit-exact.
Date: 2026-12-17.
Branch: `AgnoyZ/stage3-air-nir-phase5b`, based on `origin/main` `5a17055` (PR #60/#61, the
Phase 4B/5 baseline).

No EFI, NVRAM, SIP, AMFI, `boot-args`, `PhxBringup.kext` (`kKextBuild = 36`) or WindowServer was
modified. The AIR compiler hit path compiles and caches the AIR result; live dispatch execution
remains the existing Stage 2D native Set-0 / SPIR-V-RADV path (see §6).

---

## 1. Result in one table

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **Dylib ABI** | Release dylib exports only 3 symbols and links only libc++/libSystem/libz | `nm -gU`: `_nullarc_air_nir_abi_version`, `_nullarc_air_nir_compile`, `_nullarc_air_nir_result_free`; `otool -L`: `libc++.1`, `libSystem.B`, `libz.1` | **PASS** |
| **Live swap** | Atomic `renamex_np(RENAME_SWAP)` of `Contents/MacOS/NVMTLDriver`; dylib installed root:wheel 0755 | driver UUID `71C39DB8-D167-310B-A569-E350689F9FFE`, dylib UUID `8AD4F5E2-C785-363D-9421-CBC7DA091FE3`; WindowServer PID 204 unchanged | **PASS** |
| **Trust / AuxKC** | `NMTrustList.kext` includes new driver + dylib CDHashes; AuxKC preserves all 5 existing kexts | 8 unique CDHashes (both new CDHashes present); AuxKC retains `PhxAccel`, `NMTrustList`, `HighPointIOP`, `HighPointRR`, `AppleMobileDevice` | **PASS** |
| **Default path (unset / `radv`)** | 0 AIR `dlopen`, 0 native dispatches, zero regression | `air_nir_attempts=0 hits=0 fallbacks=0 dlopen_ok=0`; `dispatches_native=0`; all outputs bit-exact | **PASS** |
| **Native without AIR** | `native` + `NVMTL_AIR_COMPILER` unset still never calls `dlopen` | `air_nir_attempts=0 hits=0 fallbacks=0 dlopen_ok=0`; `dispatches_native=56`, `radv=2` | **PASS** |
| **Opt-in `native` + `nir`** | Real Metal MSL kernels hit the dylib, bit-exact on 780M | `air_nir_attempts=4 hits=3 fallbacks=1 dlopen_ok=1`; `dispatches_native=417`, `radv=2`; all outputs bit-exact | **PASS** |
| **Fail-closed** | Texture / indirect / mixed blit stay clean on the existing path | texture `selected=1 fallbacks=1`, indirect `selected=1 fallbacks=1`; mixed blit 4096/4096 intact; `matmul_128_f32` AIR refusal falls back cleanly, 16384/16384 bit-exact | **PASS** |
| **System health** | 0 fault counters, WindowServer unchanged, gates `1/1/1/1/1`, kext build 36 | all 5 counters `0` before/after; PID **204**; gates **1/1/1/1/1**; `phx-build = 36` | **PASS** |

---

## 2. Staged artifacts and live install

Built off-line with `nice -n 15` against the external release Mesa tree
(`MESA_DIR=…/mesa-min`, `MESA_BUILD=…/mesa-min/build`), copied to `/tmp/nullarc-phase5b-stage/`
and ad-hoc signed in staging only. The live bundle was never re-signed in place.

| Artifact | UUID | SHA-256 | CDHash |
| --- | --- | --- | --- |
| `libnullarc_air_nir.dylib` (live path `/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib`) | `8AD4F5E2-C785-363D-9421-CBC7DA091FE3` | `ac6e3237396de553a8e0b2df640b0688745ff9446ce407e47f60d55d8d5b6f6f` | `c37ac5bdc924516d878110426df5bb4788a6ce2d` |
| `NVMTLDriver` (live bundle `Contents/MacOS/NVMTLDriver`) | `71C39DB8-D167-310B-A569-E350689F9FFE` | `1e8437957b4d85567ca454d348a7cf3fcf145c23b674b5eab00bdcc623aba6b0` | `5d9b7b903a29220a8ed30103e5def37778788260` |
| previous live `NVMTLDriver` (backed up) | `01A4AED6-5BE0-3EB9-858E-DB6CED4E2676` | `f4f521734ab90199c53c237d6a590eb82c9fe8a51e0168651b6bd689eda6f75f` | `8240589dff700b579e8e061bbed574029f5a3c2e` |

The install script (`/tmp/nullarc-phase5b-stage/install-phase5b.sh`, idempotent, `bash -n` clean):
1. backed up the live `NVMTLDriver`, `NMTrustList.kext` and `AuxiliaryKernelExtensions.kc` under
   `/private/var/db/nullarc-phase5b-20261217/` and wrote `rollback-phase5b.sh` there;
2. installed the signed dylib as `root:wheel 0755` at `/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib`;
3. copied the signed driver to a same-directory sibling and swapped it into
   `Contents/MacOS/NVMTLDriver` with `renamex_np(..., RENAME_SWAP)`, then verified the live bundle
   with `codesign --verify --deep --strict`;
4. regenerated `/Library/Extensions/NMTrustList.kext` with
   `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext … --extra-binary <installed dylib>`:
   **8 unique CDHashes**, including both the new driver and new dylib CDHashes;
5. rebuilt `AuxiliaryKernelExtensions.kc` with `kmutil create` and verified by `kmutil inspect`
   before publishing; all 5 existing AuxKC entries were preserved:
   `com.luuumi.PhxAccel`, `com.nullarc.NMTrustList`, `com.highpoint-tech.kext.HighPointIOP`,
   `com.highpoint-tech.kext.HighPointRR`, `com.apple.driver.AppleMobileDevice`.

Live post-install observations: WindowServer PID 204, all 5 fault counters 0, zero-copy gates
`1/1/1/1/1`, `phx-build = 36`; the 5 loaded nullarc/Phx kexts (including `PhxBringup`,
`PhxAccel`, `SMCPhxSensor`, `NMTrust`, `PhxCPPC`) remained loaded with unchanged UUIDs.

**Rollback:** `/private/var/db/nullarc-phase5b-20261217/rollback-phase5b.sh` atomically restores
`NVMTLDriver` and `NMTrustList.kext`, removes the installed dylib if it matches the staged SHA,
restores the backed-up AuxKC and verifies WindowServer PID unchanged. No reboot is required by
the script.

---

## 3. Harness telemetry surface (`tools/native_compute_metal_e2e.mm`)

The Metal e2e harness now reads the driver's exported `nvmtl_air_nir_telemetry_get` (same
`dlopen(RTLD_NOLOAD)` lookup pattern as `nvmtl_vk_compute_backend_counts`) and prints:

```
air_nir_telemetry:
  air_nir_attempts=… air_nir_hits=… air_nir_fallbacks=… air_nir_dlopen_ok=… dlopen_failures=… abi_mismatches=… compile_failures=…
```

When `NVMTL_COMPUTE_BACKEND=native` and `NVMTL_AIR_COMPILER=nir`, it requires `dlopen_ok >= 1`
and `hits > 0`; on every other path it requires `attempts = hits = fallbacks = dlopen_ok = 0`.
The log scan also reports `air_hits` / `air_fallbacks` driver markers.

---

## 4. Live 780M Metal API verification (euid 501, `nice -n 15`)

All runs used the Wave32 interlock (`NVMTL_COMPUTE_WAVE_SIZE=32` and `RADV_PERFTEST` carrying
the Wave32 token) and `NVMTL_AIR_NIR_DYLIB` unset so the default install path was exercised.
Each run sampled the five `debug.phx*` fault counters and WindowServer PID before and after
every submission; no drift occurred.

| Run | Env | Dispatches | AIR telemetry | Outputs | Verdict |
| --- | --- | --- | --- | --- | --- |
| Default unset (`--iters 20`) | `NVMTL_COMPUTE_BACKEND`, `NVMTL_AIR_COMPILER` unset | `native=0` | attempts 0, hits 0, fallbacks 0, dlopen_ok 0 | all bit-exact (max abs err 0) | **PASS** |
| Default `radv` (`--iters 20`) | `NVMTL_COMPUTE_BACKEND=radv` | `native=0` | attempts 0, hits 0, fallbacks 0, dlopen_ok 0 | all bit-exact | **PASS** |
| Native, AIR off (`--iters 1`) | `NVMTL_COMPUTE_BACKEND=native`, `NVMTL_AIR_COMPILER` unset | `native=56`, `radv=2` | attempts 0, hits 0, fallbacks 0, dlopen_ok 0 | all bit-exact | **PASS** |
| Opt-in native+nir (`--iters 20`) | `NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir` | `native=417`, `radv=2` | attempts 4, hits **3**, fallbacks 1, **dlopen_ok 1**, dlopen_failures 0, abi_mismatches 0, compile_failures 1 | all bit-exact | **PASS** |

### 4.1 Opt-in AIR compiler attempts (real Metal MSL kernels)

| MSL kernel | tg | AIR result | ISA / RSRC / layout |
| --- | --- | --- | --- |
| `vecadd_f32` | 64×1×1 | **hit** | 120 B ISA, RSRC `202C0001/0000008C/00000030`, user_sgpr 6, direct |
| `scale_bias_f32` | 64×1×1 | **hit** | 96 B ISA, RSRC `202C0001/00000088/00000030`, user_sgpr 4, direct |
| `accum_f32` | 64×1×1 | **hit** | 100 B ISA, RSRC `202C0001/00000088/00000030`, user_sgpr 4, direct |
| `matmul_128_f32` | 16×16×1 | **fallback** (unsupported AIR value form) | existing SET0_STORAGE path, 656 dwords, 16384/16384 bit-exact |

The texture-bound kernel (`tex_copy_f32`) never enters the AIR attempt: the native recorder marks
the command buffer ineligible at the texture binding before dispatch recording, so it stays on
the existing RADV path (bit-exact 256/256).

### 4.2 Bit-exact outputs and fail-closed cases (native+nir, 20 iterations)

* `vecadd_f32`: 4096/4096 (max abs err 0); `scale_bias_f32`: 4096/4096; `matmul_128_f32`:
  16384/16384; `accum_f32` chained ×16: 4096/4096.
* async 16-CB batch: handlers 16/16, FIFO order, 16×4096 outputs bit-exact (median
  8.216 ms/batch); `MTLSharedEvent` 2-CB chain bit-exact, `signaledValue=1`.
* mixed blit→compute CB: blit copy 4096/4096 intact, compute 4096/4096 bit-exact.
* texture-bound CB: 256/256 texels bit-exact (`textures/samplers bound selected=1 fallbacks=1`).
* indirect-dispatch CB: 4096/4096 bit-exact (`indirect dispatch selected=1 fallbacks=1`);
  these are the two `dispatches_radv`.
* `matmul_128_f32` AIR compile refusal falls back to the existing path cleanly and remains
  bit-exact (partial AIR compile failure is counted as `compile_failures=1`, `fallbacks=1`).

### 4.3 Post-run health (all runs)

```
euid=501 WindowServer=204
debug.phx_pm_errors: 0
debug.phx_hang_kills: 0
debug.phx_soft_resets: 0
debug.phx_uma_vram_faults: 0
debug.phxfb_zc_faults: 0
debug.phx_surfshare: 1
debug.nvaccel_iop: 1
debug.nvaccel_iop_flip: 1
debug.phxfb_zerocopy: 1
debug.phxfb_zc_async: 1
phx-build = 36
```

---

## 5. What was changed in this branch

| Path | Role |
| --- | --- |
| `tools/native_compute_metal_e2e.mm` | Reads and prints `nvmtl_air_nir_telemetry_get`; asserts `dlopen_ok=1`, `hits>0` on `native+nir`, and zero attempts/dlopen on the default paths; reports AIR log markers. |
| `docs/STAGE3-AIR-NIR-PHASE5B.md` | This report. |

No driver, dylib, kext, trust-list or EFI source was changed in this branch: the installed driver
and dylib are built from `origin/main` `5a17055`.

---

## 6. Scope note and remaining work

The live run proves the Phase 5 integration end to end: the strict opt-in loader resolves the
installed dylib, compiles real Metal MSL AIR in the live driver process, caches the result and
fails closed on refusals and unsupported bindings, while the default paths remain
byte-for-byte behaviourally unchanged with zero `dlopen`.

**The AIR-compiled ISA is not yet submitted to the GPU.** Dispatch execution in this phase still
uses the existing native Set-0 / SPIR-V-RADV path; the bit-exact results above therefore validate
the existing execution path with the AIR compiler active alongside it, not execution of the
AIR-derived ISA. Wiring `nvmtl_native_air_emit_ib()` / `nvmtl_air_nir_prepare_dispatch()` into the
live commit path (including AIR direct/overflow/scratch buffer and table BO mapping) is the
remaining Phase 5B follow-up and requires a separately approved hardware candidate.

Reproduction (live runs require owner approval, euid 501 and the Wave32 interlock):

```
nice -n 15 make native-compute-metal-e2e-build
# default
nice -n 15 build/tools/native_compute_metal_e2e --iters 20
# radv baseline
NVMTL_COMPUTE_BACKEND=radv nice -n 15 build/tools/native_compute_metal_e2e --iters 20
# opt-in AIR compiler
NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir nice -n 15 build/tools/native_compute_metal_e2e --iters 20
```
