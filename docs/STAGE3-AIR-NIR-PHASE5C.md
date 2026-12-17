# Stage 3 Phase 5C — AIR -> NIR -> ACO ISA wired into the live 780M Native Compute PM4 path

**Status: Phase 5C complete.** The GFX11 Wave32 ISA produced by `libnullarc_air_nir.dylib` is now uploaded into a
VMID B executable BO and executed directly on the Radeon 780M through the Native Compute PM4 path when
`NVMTL_COMPUTE_BACKEND=native`, `NVMTL_AIR_COMPILER=nir` and Wave32 (`NVMTL_COMPUTE_WAVE_SIZE=32`) are set. Real
Metal MSL kernels (`vecadd_f32`, `scale_bias_f32`, `accum_f32`) ran their AIR-compiled ISA bit-exactly with
`dispatches_air_nir=396`; `matmul_128_f32` and texture/indirect dispatches fell back cleanly to the existing
Native Set-0 / RADV path bit-exactly; all five fault counters stayed `0`, WindowServer PID **204** was unchanged
and the zero-copy gates read **1/1/1/1/1**.
Date: 2026-12-17.
Branch: `AgnoyZ/stage3-air-nir-phase5c`, based on `origin/main` `d06f2bd` (PR #62, the Phase 5B baseline).

The default path (`NVMTL_COMPUTE_BACKEND` unset/`radv`, or `NVMTL_AIR_COMPILER` unset/`spirv`) has zero behavior
change and never calls `dlopen`; the AIR compiler telemetry remains `attempts=0 hits=0 fallbacks=0 dlopen_ok=0`
and `dispatches_air_nir=0` on every non-opt-in run.

---

## 1. Result in one table

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **AIR ISA execution** | `native` + `NVMTL_AIR_COMPILER=nir` + Wave32 executes AIR -> NIR -> ACO ISA from a VMID B executable BO | `dispatches_air_nir=396` of `417` native dispatches (`vecadd_f32`, `scale_bias_f32`, `accum_f32`); 120/96/100 B ISA hits; bit-exact | **PASS** |
| **Direct USER_DATA** | Buffers and inline `setBytes` scalars at the exported slot offsets (`<=16` words) | `nvmtl_native_async_air_layout` direct encoding verified by C runtime tests (7-word `vecadd` shape) and live MSL kernels | **PASS** |
| **Overflow argument table** | `>16` words / `>8` buffers or scalars use a VMID B argument-table BO (`USER_DATA[0:1]`, `user_sgpr=2`) | `wide_arg_buffer` layout (9 buffers + 4 scalars, 88 B); C runtime test inspects table BO contents | **PASS** |
| **GFX11 compute scratch** | `scratch_bytes_per_wave > 0` emits `R_00B840`/`R_00B844` + `COMPUTE_TMPRING_SIZE` with a VMID B scratch BO | C runtime test verifies base pair, TMPRING word and alignment; invalid size refused before submit | **PASS** |
| **Failure closed** | Any binding/offset/scalar-size/tg/texture/indirect/scratch mismatch falls back to Native Set-0 / RADV | `matmul_128_f32` AIR refusal (`unknown value '%add32'`) used Native Set-0 (16384/16384 bit-exact); texture and indirect used RADV (256/256 and 4096/4096 bit-exact) | **PASS** |
| **Default path** | 0 `dlopen`, 0 AIR attempts, 0 AIR dispatches, zero regression | default unset and `radv` runs: all AIR counters `0`, all outputs bit-exact (4096/4096, 16384/16384, 256/256) | **PASS** |
| **Native without AIR** | `native` with `NVMTL_AIR_COMPILER` unset never calls `dlopen` | `attempts=0 hits=0 fallbacks=0 dlopen_ok=0 dispatches_air_nir=0`; `dispatches_native=417 radv=2`; all bit-exact | **PASS** |
| **Live install** | Signed bundle swapped atomically, trust list + AuxKC regenerated, rollback ready | driver UUID `303DAFC3-B3F4-3C01-9880-A8A30B352EEF`, SHA `28787da7...`, CDHash `3023f997...`; `NMTrustList.kext` 8 unique CDHashes; AuxKC 5 kexts preserved; rollback `rollback-phase5c.sh` | **PASS** |
| **System health** | 0 fault counters, WindowServer PID 204, gates 1/1/1/1/1, kext build 36 | all 5 counters `0` before/after every submission; PID **204**; gates **1/1/1/1/1**; `phx-build = 36` | **PASS** |

---

## 2. Implementation

### 2.1 Loader layout and AIR binding map (`src/nmplugin/nvmtl_air_nir_loader.{h,c}`)

The versioned ABI is unchanged (`NULLARC_AIR_NIR_ABI_VERSION == 1`; `libnullarc_air_nir.dylib` is the Phase 5B
install). The driver-side `nvmtl_air_nir_compiled` now also carries:

* `layout_valid` and the per-buffer/scalar binding map parsed from the AIR `!air.kernel` metadata: each
  `air.buffer` argument's `air.location_index` (Metal binding index), `air.arg_type_size` and
  `air.arg_type_align_size`; each by-value scalar's binding index and 4-byte size. The parser mirrors the front
  end's metadata-order slot walk and fails closed (`layout_valid = 0`) on any metadata that does not agree
  exactly with the compiled `arg_slots` list.
* `nvmtl_air_nir_get_layout()` exports a validated `nvmtl_air_nir_layout` (layout slots + binding map) for the
  driver.
* `nvmtl_air_nir_note_dispatch()` increments the new `dispatches_air_nir` telemetry counter only for dispatches
  that were actually submitted on AIR-compiled ISA.

### 2.2 Async runtime AIR dispatch (`src/nmplugin/nvmtl_native_async.{h,c}`)

`nvmtl_native_async_dispatch` gains `air` and `nvmtl_native_async_air_layout`:

* **direct (`<=16` words)**: the runtime writes each mapped buffer's VMID B GPU address (low/high) and each
  inline scalar word into `USER_DATA` at the exported slot offsets; `n_user_data == user_sgpr_count`.
* **overflow (`>16` words)**: a lazily allocated, persistent VMID B argument-table BO holds 1024-byte-strided
  padded tables; the runtime writes buffer BDAs and scalar words at the slot byte offsets and puts the table
  GPUVA in `USER_DATA[0:1]` (`user_sgpr=2`).
* **GFX11 scratch**: a lazily allocated, 256-byte-aligned persistent VMID B scratch BO is sized to the required
  wave count; the encoder emits `COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI` (`R_00B840`/`R_00B844`) and
  `COMPUTE_TMPRING_SIZE` through the existing Stage 1C emitter.
* **Validation**: AIR layouts are validated against the bounded contract (slot kinds/indices/coverage/overlap,
  user-SGPR agreement, buffer-index bounds, scratch encodability) before any BO or IB write. All AIR buffer,
  table and scratch addresses pass the VMID B arena and VMID A poison gates, and the whole IB passes the CP
  packet walk and poison scan. Staged and zero-copy native-backed buffers both work through the same binding
  table.
* `nvmtl_native_async_stats.air_dispatches` records dispatches encoded from an AIR layout.

### 2.3 Driver commit path (`src/nmplugin/nvmtl_vk.{h,c}`)

* `nvmtl_native_air_var` caches one compiled AIR result per `(pipeline, tg[3])`; `nvmtl_vk_native_try_air`
  compiles once per shape and records telemetry.
* At commit, when the AIR compiler is selected and `NVMTL_COMPUTE_WAVE_SIZE=32` is set, the driver builds an AIR
  plan for every dispatch: it validates the compiled layout, tg equality, buffer binding presence/size/alignment,
  4-byte `setBytes` scalar bindings, and the scratch wave count (`<= 4095` GFX11 waves). It registers each
  compiled ISA through `nvmtl_native_async_register_shader` into a VMID B executable BO (cached as
  `native_air_var.isa_gpu_va`) and binds the AIR buffers (zero-copy VMID B VAs or staged host buffers).
* If **any** dispatch or validation fails, the AIR plan is abandoned and the existing Native Set-0 path runs
  unchanged; if that also refuses, the commit returns `-1` and RADV runs. The AIR plan only becomes active when
  every dispatch succeeded (`use_air = 1`).
* Successful AIR submissions call `nvmtl_air_nir_note_dispatch(rec->n_disp)`; native dispatch statistics still
  count them as `NVMTL_NATIVE_OK`.

### 2.4 Harness (`tools/native_compute_metal_e2e.mm`)

The Metal E2E harness prints `dispatches_air_nir` in `air_nir_telemetry` and requires:

* opt-in (`native` + `NVMTL_AIR_COMPILER=nir`): `dlopen_ok >= 1`, `hits > 0`, `dispatches_air_nir > 0`;
* every other path: `attempts = hits = fallbacks = dlopen_ok = dispatches_air_nir = 0`.

---

## 3. Verification

### 3.1 Offline gates (no GPU, host-only)

```
nice -n 15 make check-native-compute-compile     # 7 translation units, zero warnings
nice -n 15 make test-native-compute-backend      # backend 3390 checks + zero-copy 333 checks, ASan/UBSan
nice -n 15 make check-stage3-air-nir-phase5      # loader 297 checks + Phase 5/5C Python contract tests (37)
MESA_DIR=... MESA_BUILD=... nice -n 15 python3 -B tests/test_stage3_phase5.py
```

Additions:

* `tests/test_air_nir_loader.c`: layout/binding-map extraction, layout_valid refusal, `dispatches_air_nir`
  telemetry increments/reset; `--compile` output now reports `layout_valid` and `bindings`. All five MIT
  fixtures compile with `layout_valid=1` and expected binding maps (`vecadd`: `0,1,2;3`;
  `wide_arg_buffer`: `0,1,2,3,4,5,6,7,8;9,10,11,12`; etc.).
* `tests/test_native_compute_backend.c`: async runtime direct AIR dispatch (7-word `vecadd` shape, USER_DATA
  inspection), overflow argument-table BO (VTABLE contents), GFX11 scratch registers/TMPRING, and fail-closed
  refusals for conflicting fields, out-of-range buffer index, bad slots and bad scratch size.
* `tests/test_stage3_phase5.py`: Phase 5C contract tests (loader/runtime/driver/harness wiring), Mesa binding-map
  assertions, and the RAW privacy audit over all modified files and this document.

### 3.2 Staged install

Built with `nice -n 15`; staged and ad-hoc signed in `/tmp/nullarc-phase5c-stage/` only. No live file was
re-signed. The live install ran as root:

| Artifact | UUID | SHA-256 | CDHash |
| --- | --- | --- | --- |
| `NVMTLDriver` (new, live) | `303DAFC3-B3F4-3C01-9880-A8A30B352EEF` | `28787da79522ac71af714a7359bc0fd4a43f354953f2671d27008ba496305f05` | `3023f997aa8716376a9c77b64496e2b3fb26ffdd` |
| `NVMTLDriver` (previous, backed up) | `71C39DB8-D167-310B-A569-E350689F9FFE` | `1e8437957b4d85567ca454d348a7cf3fcf145c23b674b5eab00bdcc623aba6b0` | `5d9b7b903a29220a8ed30103e5def37778788260` |
| `libnullarc_air_nir.dylib` (unchanged) | `8AD4F5E2-C785-363D-9421-CBC7DA091FE3` | `ac6e3237396de553a8e0b2df640b0688745ff9446ce407e47f60d55d8d5b6f6f` | `c37ac5bdc924516d878110426df5bb4788a6ce2d` |

The idempotent installer (`/tmp/nullarc-phase5c-stage/install-phase5c.sh`):

1. backed up the live driver, `NMTrustList.kext` and `AuxiliaryKernelExtensions.kc` under
   `/private/var/db/nullarc-phase5c-20261217/` and wrote `rollback-phase5c.sh` there;
2. atomically swapped `Contents/MacOS/NVMTLDriver` via `renamex_np(RENAME_SWAP)` from a same-directory sibling,
   then verified the live bundle with `codesign --verify --deep --strict`;
3. regenerated `/Library/Extensions/NMTrustList.kext` with
   `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext … --extra-binary /Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib`
   — **8 unique CDHashes**, including both the new driver and the dylib;
4. rebuilt `AuxiliaryKernelExtensions.kc` with `kmutil create` and verified all **5** existing AuxKC entries were
   preserved (`com.luuumi.PhxAccel`, `com.nullarc.NMTrustList`, `com.highpoint-tech.kext.HighPointIOP`,
   `com.highpoint-tech.kext.HighPointRR`, `com.apple.driver.AppleMobileDevice`);
5. post-checked WindowServer PID 204 unchanged, all fault counters unchanged, `phx-build = 36` (robust
   `ioreg` extraction), driver/dylib hashes and CDHashes, trust list and AuxKC membership.

**Rollback:** `/private/var/db/nullarc-phase5c-20261217/rollback-phase5c.sh` atomically restores the previous
driver, `NMTrustList.kext` and `AuxiliaryKernelExtensions.kc`; the Phase 5B dylib is untouched. No reboot is
required by the script.

### 3.3 Live 780M Metal API runs (`euid=501`, `nice -n 15`, `--iters 20`)

Every run used the Wave32 interlock already set for the session (`NVMTL_COMPUTE_WAVE_SIZE=32`, `RADV_PERFTEST`
carrying the Wave32 token) and `NVMTL_AIR_NIR_DYLIB` unset so the installed path was exercised. Each run sampled
the five `debug.phx*` counters and WindowServer PID before and after every submission.

| Run | Env | Native / RADV dispatches | AIR telemetry | Outputs | Verdict |
| --- | --- | --- | --- | --- | --- |
| Default unset | `NVMTL_COMPUTE_BACKEND` and `NVMTL_AIR_COMPILER` unset | `native=0 radv=0` | attempts 0, hits 0, fallbacks 0, dlopen_ok 0, dispatches_air_nir 0 | all bit-exact (max abs err 0) | **PASS** |
| Default `radv` | `NVMTL_COMPUTE_BACKEND=radv` | `native=0 radv=0` | all 0 | all bit-exact | **PASS** |
| Native without AIR | `NVMTL_COMPUTE_BACKEND=native`, `NVMTL_AIR_COMPILER` unset | `native=417 radv=2` | attempts 0, hits 0, fallbacks 0, dlopen_ok 0, dispatches_air_nir 0 | all bit-exact | **PASS** |
| Opt-in `native` + `nir` | `NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir` | `native=417 radv=2` | attempts 4, hits **3**, fallbacks 1, dlopen_ok 1, compile_failures 1, **dispatches_air_nir=396** | all bit-exact (max abs err 0) | **PASS** |

Opt-in AIR compiler results (real Metal MSL kernels):

| MSL kernel | tg | AIR result | ISA / RSRC / layout |
| --- | --- | --- | --- |
| `vecadd_f32` | 64×1×1 | **hit** | 120 B ISA, RSRC `202C0001/0000008C/00000030`, user_sgpr 6, direct |
| `scale_bias_f32` | 64×1×1 | **hit** | 96 B ISA, RSRC `202C0001/00000088/00000030`, user_sgpr 4, direct |
| `accum_f32` | 64×1×1 | **hit** | 100 B ISA, RSRC `202C0001/00000088/00000030`, user_sgpr 4, direct |
| `matmul_128_f32` | 16×16×1 | **fallback** (`unknown value '%add32'`) | existing Native Set-0 path, 16384/16384 bit-exact |

The 396 AIR dispatches are all `vecadd_f32`, `scale_bias_f32` and `accum_f32` dispatches (single, chained and
async batch); 21 `matmul_128_f32` dispatches stayed on Native Set-0 and 2 texture/indirect dispatches stayed on
RADV. `dispatches_native=417` still matches the Stage 2D expectation.

### 3.4 Latency comparison (20-iteration medians from the runs above)

| Run | `vecadd_f32` median | `scale_bias_f32` median | `matmul_128_f32` median | 16-CB async batch |
| --- | ---: | ---: | ---: | ---: |
| `radv` baseline | 0.143 ms | 0.178 ms | 0.154 ms | 1.720 ms/batch (107.5 µs/CB) |
| default unset (RADV path) | 0.154 ms | 0.178 ms | 0.155 ms | 1.112 ms/batch (69.5 µs/CB) |
| `native` + SPIR-V Set-0 | 0.137 ms | 0.364 ms | 0.119 ms | 0.881 ms/batch (55.1 µs/CB) |
| `native` + AIR (`nir`) | 0.112 ms | 0.126 ms | 0.295 ms | 0.898 ms/batch (56.1 µs/CB) |

`matmul_128_f32` in the opt-in row is the Native Set-0 fallback (its AIR compile refused); these are single-run
20-iteration medians recorded for comparison, not a statistical benchmark claim.

### 3.5 System health

```
before/after every run: WindowServer=204
debug.phx_pm_errors: 0        debug.phx_hang_kills: 0
debug.phx_soft_resets: 0      debug.phx_uma_vram_faults: 0
debug.phxfb_zc_faults: 0
debug.phx_surfshare: 1        debug.nvaccel_iop: 1
debug.nvaccel_iop_flip: 1     debug.phxfb_zerocopy: 1
debug.phxfb_zc_async: 1
phx-build = 36
```

---

## 4. Files changed in Phase 5C

| Path | Role |
| --- | --- |
| `src/nmplugin/nvmtl_air_nir_loader.{h,c}` | AIR `!air.kernel` binding-map parser, `nvmtl_air_nir_layout` / `nvmtl_air_nir_get_layout()`, `dispatches_air_nir` telemetry |
| `src/nmplugin/nvmtl_native_async.{h,c}` | AIR direct USER_DATA, argument-table BO, GFX11 scratch BO, AIR layout validation and `air_dispatches` stats |
| `src/nmplugin/nvmtl_vk.{h,c}` | Per-`(pipeline, tg)` AIR var cache, VMID B ISA upload, AIR commit plan with fail-closed binding/scratch checks, fallback to Native Set-0 / RADV |
| `tools/native_compute_metal_e2e.mm` | Prints `dispatches_air_nir`; requires `dispatches_air_nir > 0` on opt-in and `0` on default paths |
| `tests/test_air_nir_loader.c`, `tests/test_native_compute_backend.c`, `tests/test_stage3_phase5.py` | Loader/runtime/driver/harness contract and fail-closed tests; RAW privacy audit |
| `docs/STAGE3-AIR-NIR-PHASE5C.md` | This report |

No dylib, kext, trust-list or EFI source was changed; the installed `libnullarc_air_nir.dylib` is the Phase 5B
artifact. Build artifacts under `build/` and temporary install files under `/tmp/nullarc-phase5c-stage/` are not
committed.

---

## 5. Reproduction

```
# offline gates
nice -n 15 make check-native-compute-compile
nice -n 15 make test-native-compute-backend
nice -n 15 make check-stage3-air-nir-phase5

# live runs (owner approval, euid 501, Wave32 interlock required)
nice -n 15 build/tools/native_compute_metal_e2e --iters 20
NVMTL_COMPUTE_BACKEND=radv nice -n 15 build/tools/native_compute_metal_e2e --iters 20
NVMTL_COMPUTE_BACKEND=native nice -n 15 build/tools/native_compute_metal_e2e --iters 20
NVMTL_COMPUTE_BACKEND=native NVMTL_AIR_COMPILER=nir nice -n 15 build/tools/native_compute_metal_e2e --iters 20
```

Use `env -u NVMTL_AIR_COMPILER NVMTL_COMPUTE_BACKEND=...` (option ordering) to unset variables on macOS. The
installer's idempotent preflight is `sudo /tmp/nullarc-phase5c-stage/install-phase5c.sh --dry-run`.
