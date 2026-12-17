# Stage 3 Phase 5 — standalone versioned-C-ABI compiler dylib and strict opt-in `dlopen` integration

**Status: Phase 5 complete (offline/host-only verification only).** The AIR -> NIR -> ACO compiler is packaged as
`libnullarc_air_nir.dylib` behind a narrow, versioned C ABI, and `NVMTLDriver` gains a strict opt-in `dlopen`
loader. The default path (`NVMTL_AIR_COMPILER` unset or `spirv`) is unchanged and never calls `dlopen`; only
`NVMTL_COMPUTE_BACKEND=native` with `NVMTL_AIR_COMPILER=nir` enables the compiler, and every failure on the opt-in
path fails closed to the existing SPIR-V/RADV path. No live system file was modified:
`NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI, `PhxBringup.kext` (`kKextBuild = 36`)
and the live `/Library/GPUBundles/` dylib layout are untouched. No live GPU submission was made; all builds and
tests ran with `nice -n 15`.

---

## 1. Result in one table

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **Narrow ABI** | versioned header shared by `tools/stage3_air_nir_poc/` and `src/nmplugin/`; version query, AIR -> GFX11 Wave32 compiler, result-free | `src/nmplugin/nvmtl_air_nir_abi.h`, ABI version `1`; 3 exported symbols | **PASS** |
| **Dylib exports** | `nm -gU` only the narrow C ABI symbols | exactly `_nullarc_air_nir_abi_version`, `_nullarc_air_nir_compile`, `_nullarc_air_nir_result_free` | **PASS** |
| **Dylib dependencies** | `otool -L` only `libc++.1.dylib`, `libSystem.B.dylib`, `libz.1.dylib` | exactly those three; zero LLVM/RADV/IOKit/Vulkan/Metal | **PASS** |
| **Default no-`dlopen`** | `NVMTL_AIR_COMPILER` unset/`spirv`: zero behavior change, never `dlopen` | constructor-marker fake dylib never loaded; telemetry all zero (`attempts=0 hits=0 fallbacks=0 dlopen_ok=0`) | **PASS** |
| **Fail-closed matrix** | missing dylib, ABI mismatch, missing symbol, unsupported request, compile error -> fallback | every case returns a negative status, increments `fallbacks`, never emits a partial dispatch | **PASS** |
| **PM4 wiring** | direct `<=16`-word USER_DATA, overflow `>16`-word argument-table BO (`USER_DATA[0:1]`, `user_sgpr=2`), GFX11 scratch (`R_00B840/R_00B844` + `TMPRING_SIZE`) | real fixtures + synthetic shapes emit valid IBs through the proven Stage 1C encoder and pass `nvmtl_pm4_validate_ib` | **PASS** |
| **Real fixture end-to-end** | `dlopen` `libnullarc_air_nir.dylib`, compile Phase 4A/4B MIT fixtures into validated PM4 IBs | 5/5 fixtures on `build-dbg` and `build` (release); values match Phase 4B hardware-verified table bit-for-bit | **PASS** |
| **Existing suites** | `check-native-compute-compile` (`-std=c11 -Wall -Wextra -Werror`), `test-native-compute-backend`, Stage 3 Phase 0-4B tests | all green, zero warnings | **PASS** |
| **No-Mesa skip** | targets exit 0 and print skipping when `MESA_DIR`/`MESA_BUILD` are unset | `stage3-air-nir-dylib`, `stage3-air-nir-phase5-dry-run`, `stage3-air-nir-phase5` | **PASS** |

---

## 2. Narrow versioned C ABI (`src/nmplugin/nvmtl_air_nir_abi.h`)

The header names no Mesa type and includes only `<stddef.h>` and `<stdint.h>`. It is included by both
`tools/stage3_air_nir_poc/air_nir_dylib.c` (the producer) and `src/nmplugin/nvmtl_air_nir_loader.c` (the consumer).
The ABI version is `NULLARC_AIR_NIR_ABI_VERSION == 1`; the loader requires exact equality and fails closed on any
mismatch.

### 2.1 Exported symbols (the complete Mach-O export list)

| Symbol | Role |
| --- | --- |
| `nullarc_air_nir_abi_version` | returns `NULLARC_AIR_NIR_ABI_VERSION` (`1`) |
| `nullarc_air_nir_compile` | AIR LLVM IR text -> GFX11 Wave32 ISA + RSRC + argument-layout metadata + diagnostic |
| `nullarc_air_nir_result_free` | releases the owned ISA bytes and zeroes the result |

`nullarc_air_nir_opts` carries `struct_size` (layout guard), `stage` (`1` = compute), `wave_size` (`32`), `tg[3]`
and reserved `flags` (`0`).

`nullarc_air_nir_result` returns:

* `isa` / `isa_bytes` — owned ISA bytes, a non-zero multiple of 4, ending in `s_endpgm` (`0xBFB00000`), with ACO's
  five end-of-code markers stripped;
* `instructions`, `vgprs`, `sgprs`, `lds_bytes`;
* `rsrc1`, `rsrc2`, `rsrc3`, `wave_size`, `exec_size`;
* `scratch_bytes_per_wave` — non-zero implies `RSRC2.SCRATCH_EN` and a scratch BO;
* `user_sgpr_count` — `COMPUTE_PGM_RSRC2.USER_SGPR`;
* **argument layout metadata**: `arg_abi` (`DIRECT` or `ARG_TABLE`), `arg_buffer_bytes`, `n_buffers`,
  `n_scalars`, `n_arg_slots`, and `arg_slots[]` (`kind`, `index`, `offset`, `size`);
* `diagnostic[256]` — single-line reason on failure, empty on success.

Layout units are explicit per mode:

* `NULLARC_AIR_NIR_LAYOUT_DIRECT` (buffers `<= 8`, scalars `<= 8`, total `<= 16` words): `offset` is the
  `USER_DATA` word index and `size` is the width in words (`2` for a buffer device address, `1` for a scalar).
  Buffers occupy words `0..2*n_buffers-1` in metadata buffer order; scalars follow in metadata scalar order.
* `NULLARC_AIR_NIR_LAYOUT_ARG_TABLE` (overflow `> 16` words / `> 8` buffers / `> 8` scalars):
  `user_sgpr_count == 2`, `USER_DATA[0:1]` is the 64-bit GPUVA of an 8-byte-aligned argument-table BO,
  `arg_buffer_bytes` is its padded size (`<= 1024`), `offset` is the byte offset in that BO and `size` is `8`
  for a buffer BDA or `4` for a scalar.

The compiler fails closed at every stage: parse refusal, unsupported construct, NIR validation (G1), ACO
zero-diagnostics gate (G2), non-`s_endpgm` ISA, or inconsistent layout returns a negative status with
`isa == NULL` and the reason in `diagnostic`.

### 2.2 Dylib build (`tools/stage3_air_nir_poc/build_dylib.sh`)

```
MESA_DIR=<mesa checkout> MESA_BUILD=<build-dir> sh tools/stage3_air_nir_poc/build_dylib.sh
# -> tools/stage3_air_nir_poc/libnullarc_air_nir.dylib
```

The script uses the same host-only Mesa static-library link boundary as `build.sh` (`libnir.a`,
`libcompiler.a`, `libaco.a` with `-force_load`, `libamd_common.a`, `libaddrlib.a`, `libmesa_util.a`,
`libblake3.a`, `libmesa_util_c11.a`) and links `-dynamiclib -fvisibility=hidden` plus an explicit
`-exported_symbols_list`. No IOKit/Vulkan/Metal framework or live system path is involved.

---

## 3. Strict opt-in `dlopen` loader (`src/nmplugin/nvmtl_air_nir_loader.{h,c}`)

### 3.1 Selection rule

```
nvmtl_air_nir_selected(compute_backend_env, air_compiler_env, progname)
  == 1  iff  compute_backend_env == "native"
         &&  air_compiler_env    == "nir"          (exact spelling; unset/"spirv"/anything else -> 0)
         &&  !nvmtl_compute_backend_excluded_process(progname)
```

`nvmtl_compute_backend_parse` supplies the exact `native` match and `nvmtl_compute_backend_excluded_process`
supplies the hard exclusions (WindowServer, loginwindow, CoreDisplay, Dock, WindowManager). The default path
returns `NVMTL_AIR_NIR_ERR_NOT_SELECTED` before any allocation, telemetry increment, `dlopen` or `dlsym`.

### 3.2 Load flow

1. `nvmtl_air_nir_enabled()` evaluates the environment. If false, return immediately.
2. `nvmtl_air_nir_compile()` increments `attempts`, validates the compute/Wave32/workgroup request, refuses
   `NVMTL_AIR_NIR_FLAG_INDIRECT` / `NVMTL_AIR_NIR_FLAG_TEXTURE` requests before any dylib load, then resolves
   the path: `NVMTL_AIR_NIR_DYLIB` when set and non-empty, else
   `/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib`.
3. `dlopen(path, RTLD_NOW | RTLD_LOCAL)`, then `dlsym` all three ABI symbols, then call
   `nullarc_air_nir_abi_version()` and require exact equality with `NULLARC_AIR_NIR_ABI_VERSION`.
4. Call `nullarc_air_nir_compile()` and re-verify the returned result: `struct_size`, `abi_version`,
   non-empty 4-byte-aligned ISA ending in `s_endpgm`, `wave_size == 32`, layout bounds/alignment, and
   `user_sgpr_count == 2` for the argument-table ABI.
5. On success transfer ISA ownership to the caller, increment `hits`, and release the dylib result with
   `nullarc_air_nir_result_free()`.
6. On any refusal call `nvmtl_air_nir_result_free()` on the partial result (if loaded), increment the relevant
   failure counter and `fallbacks`, return a negative status, and let the caller run the existing SPIR-V/RADV
   path unchanged.

### 3.3 Telemetry counters

| Counter | Meaning |
| --- | --- |
| `attempts` | compile calls made while the strict opt-in was active |
| `hits` | successful AIR -> NIR -> ACO compilations |
| `fallbacks` | compile calls that failed closed and fell back to the existing path |
| `dlopen_ok` | successful `dlopen` plus ABI-version verification (`0` until a usable dylib is loaded) |
| `dlopen_failures` | `dlopen` failures (missing file, bad image) |
| `abi_mismatches` | missing ABI symbol or version mismatch |
| `compile_failures` | unsupported request, compiler refusal, or invalid result |

`nvmtl_air_nir_telemetry_get()` and `nvmtl_air_nir_telemetry_reset()` expose the counters for diagnostics and
offline tests; `nvmtl_air_nir_loader_reset()` unloads the cached handle so tests can switch `NVMTL_AIR_NIR_DYLIB`
in one process.

### 3.4 Driver hook

* `NVMTLDevice.m` calls `nvmtl_vk_compute_pipeline_attach_air(&ps->_p, f->_air.UTF8String)` after a compute
  pipeline is created. It is a no-op outside the strict opt-in (no allocation, no `dlopen`).
* `nvmtl_vk_native_rec_record_dispatch()` calls `nvmtl_vk_native_try_air(p, tg)`, which compiles for the actual
  threadgroup shape, caches the result or refusal per pipeline/tg, and counts the outcome through the loader
  telemetry. A texture-bearing pipeline passes `NVMTL_AIR_NIR_FLAG_TEXTURE` and falls back before any load.
* Every attempt is fail-closed: the SPIR-V pipeline was built exactly as before, its existing native Set-0 / RADV
  routing is unchanged, and any missing dylib, ABI mismatch, unsupported AIR construct, texture/indirect request,
  or compile failure leaves that existing path in charge. Live dispatch routing through the AIR layout is the
  Phase 5B step (§6).

---

## 4. PM4 wiring (`nvmtl_air_nir_loader.c`, `nvmtl_native_compute.{h,c}`)

`nvmtl_native_air_emit_ib()` is the single bridge from a compiled AIR shader to the native compute PM4 path:

1. `nvmtl_air_nir_prepare_dispatch()` validates the compiled layout, matches the bindings, and builds a
   `nvmtl_pm4_stage1c_dispatch`:
   * **direct (`<=16` words)**: writes each buffer BDA as low/high words and each scalar word at the slot offsets
     from `arg_slots[]`; `n_user_data == user_sgpr_count <= 16`;
   * **overflow (`>16` words)**: writes `USER_DATA[0]`/`USER_DATA[1]` = low/high of `arg_table_va` (must be
     non-zero and 8-byte aligned) and `n_user_data == 2`; `nvmtl_air_nir_fill_arg_table()` writes the BDAs
     (8-byte slots) and scalars (4-byte slots) into the table BO from the same exported slot list;
   * **GFX11 scratch**: when `scratch_bytes_per_wave != 0`, requires `scratch_va` (256-byte aligned) and
     `scratch_size`, and sets the dispatch scratch fields (and refuses a scratch BO on a scratch-free shader);
   * validates the resulting dispatch with `nvmtl_pm4_stage1c_validate()`.
2. `nvmtl_pm4_emit_compute_dispatch_bda()` emits the proven Stage 1C preamble, the compiler's RSRC1/2/3, the
   workgroup shape, `USER_DATA`, and the `DISPATCH_DIRECT` with `CS_W32_EN`. For scratch shaders the encoder
   emits the `R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO` / `R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI`
   pair (`va >> 8`, `va >> 40`) plus `COMPUTE_TMPRING_SIZE` computed with the GFX11 256-byte granule
   (`nvmtl_pm4_gfx11_tmpring`).
3. `nvmtl_pm4_validate_ib()` walks the entire emitted stream with the CP's packet rules; a refusal returns the
   exact status and no caller may submit the buffer.

The direct, overflow and scratch fields are all part of the same `nvmtl_pm4_stage1c_dispatch`, so the existing
Stage 1C/batch encoder, CP gate, and `nvmtl_native_compute` submit path cannot drift from a second encoder.

---

## 5. Fallback matrix

| Condition | Result | Counters (per attempt) | Existing path |
| --- | --- | --- | --- |
| `NVMTL_AIR_COMPILER` unset / `spirv` / anything but exact `nir` | `ERR_NOT_SELECTED` | no attempt, no `dlopen`, all zero | untouched |
| `NVMTL_COMPUTE_BACKEND` not exact `native`, or excluded process | `ERR_NOT_SELECTED` | no attempt, no `dlopen`, all zero | untouched |
| `NVMTL_AIR_NIR_FLAG_INDIRECT` or `_TEXTURE` | `ERR_UNSUPPORTED` | `attempts+1 fallbacks+1 compile_failures+1` | untouched |
| dylib missing / `dlopen` refused | `ERR_DLOPEN` | `attempts+1 fallbacks+1 dlopen_failures+1` | untouched |
| ABI symbol missing or version mismatch | `ERR_ABI` | `attempts+1 fallbacks+1 abi_mismatches+1` | untouched |
| AIR parse / unsupported construct / NIR / ACO diagnostic / invalid result | `ERR_COMPILE` or `ERR_UNSUPPORTED` | `attempts+1 fallbacks+1 compile_failures+1` | untouched |
| successful compilation | `OK` | `attempts+1 hits+1`, `dlopen_ok` set when loaded+verified | native PM4 layout helpers available; default driver routing unchanged until Phase 5B |

Tested by the always-on C harness (`tests/test_air_nir_loader.c`) and `tests/test_stage3_phase5.py`: a
constructor-marker fake dylib proves the default path never calls `dlopen`; fake dylibs with wrong ABI version,
missing symbols and compile errors prove each fail-closed row; real fixtures prove the success row.

---

## 6. Verification results

### 6.1 Always-on (no Mesa, no GPU)

```
make check-native-compute-compile       # 7 translation units, -std=c11 -Wall -Wextra -Werror, zero warnings
make test-native-compute-backend        # existing native backend suite green
make check-stage3-air-nir-phase5        # C loader suite + Python Phase 5 suite
make check-stage3-air-nir-poc check-stage3-air-nir-phase1 check-stage3-air-nir-phase2 \
     check-stage3-air-nir-phase3 check-stage3-air-nir-phase4a check-stage3-air-nir-phase4b
make stage3-air-nir-dylib               # without MESA_DIR/MESA_BUILD: prints skipping, exit 0
make stage3-air-nir-phase5-dry-run      # without MESA_DIR/MESA_BUILD: prints skipping, exit 0
```

The C harness (`tests/test_air_nir_loader.c`) ran 274 checks with ASan + UBSan: selection matrix, default no-
`dlopen` invariant, missing-dylib fail-closed, texture/indirect pre-load refusal, direct USER_DATA encode and
decode, overflow argument-table fill/pointer/`user_sgpr=2` encode, and GFX11 scratch `R_00B840`/`R_00B844` +
`TMPRING_SIZE` decode.

### 6.2 Real dylib export and link boundary

`nm -gU` on `libnullarc_air_nir.dylib` (both Mesa trees) reports exactly:

```
_nullarc_air_nir_abi_version
_nullarc_air_nir_compile
_nullarc_air_nir_result_free
```

`otool -L` reports the dylib's own `@rpath/libnullarc_air_nir.dylib` install name plus exactly
`/usr/lib/libc++.1.dylib`, `/usr/lib/libSystem.B.dylib`, `/usr/lib/libz.1.dylib` — zero LLVM, zero RADV, zero
IOKit, zero Vulkan/Metal.

### 6.3 End-to-end `dlopen` compile + PM4 IB (Phase 4A/4B MIT fixtures)

Run on both `/Users/zhazhatao/gpu/stage3-phase0/mesa-min/build-dbg` (assertions + G1 `nir_validate_shader`
active) and `/Users/zhazhatao/gpu/stage3-phase0/mesa-min/build` (release `-O3`); the two trees produced identical
numbers.

| Fixture | tg | insn | VGPR | SGPR | LDS | USER_SGPR | Scratch | RSRC1/2/3 | Layout | IB dwords |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- | ---: |
| `vecadd.ll` | 64×1×1 | 34 | 16 | 108 | 0 | 7 | 0 | `202C0001/0000008E/00000030` | direct (3B+1S, 4 slots) | 89 |
| `simdgroup_reduce.ll` | 48×1×1 | 64 | 64 | 108 | 256 | 5 | 0 | `002C0007/0001008A/00000040` | direct (2B+1S, 3 slots) | 83 |
| `ptr_phi_store.ll` | 64×1×1 | 20 | 16 | 108 | 0 | 3 | 256 | `202C0001/00000007/00000030` | direct (1B+1S, 2 slots) | 84 |
| `helper_inline_basic.ll` | 64×1×1 | 60 | 16 | 108 | 0 | 3 | 256 | `202C0001/00000087/00000040` | direct (1B+1S, 2 slots) | 84 |
| `wide_arg_buffer.ll` | 64×1×1 | 146 | 32 | 108 | 0 | 2 | 0 | `202C0003/00000084/00000070` | arg-table (9B+4S, 13 slots, 88 B) | 74 |

For every case the harness verified `layout_ok=1`, `pm4_rc=0`, `ib_checks_ok=1` (the emitted IB carries the
expected direct BUFFER/SCALAR USER_DATA words, the overflow `USER_DATA[0:1]` table pointer, and the scratch
`R_00B840`/`R_00B844` + `TMPRING_SIZE` registers), telemetry `attempts=1 hits=1 fallbacks=0 dlopen_ok=1`, and a
malformed IR input returned a negative status with `hits=0 fallbacks=1 compile_failures=1`. No device, Vulkan
instance, BO or GPU submission was created by any of this.

---

## 7. Future Phase 5B — live atomic swap and `NMTrustList.kext` checklist

Phase 5 deliberately stops at offline/host-only integration: no live bundle or library location was written, no
hardware run was performed. Phase 5B requires explicit owner approval and must follow `AGENTS.md` invariants:

1. **Stage and sign off-line:** build `libnullarc_air_nir.dylib` for the release Mesa tree, verify `nm -gU`
   (three ABI symbols), `otool -L` (system runtime only), and record its CDHash in the release record (never in
   `AGENTS.md`).
2. **Staged install with rollback:** stage the dylib under a temporary path; keep the previous copy and a rollback
   script. Never modify the live `NVMTLDriver.bundle` or run `codesign` in-place on it.
3. **Atomic swap:** for an updated driver bundle, validate the staged bundle, then `renamex_np(..., RENAME_SWAP)`
   into place; for the dylib, install atomically at `/Library/GPUBundles/nvmtl/libnullarc_air_nir.dylib` (or
   stage-test with `NVMTL_AIR_NIR_DYLIB` pointing at the staged path first).
4. **Trust manifest:** regenerate `NMTrustList.kext` with
   `tools/security/gen-cdhash-manifest.py --emit-trust-list-kext` covering the new dylib and bundle CDHashes,
   rebuild AuxKC preserving every existing AuxKC kext, and keep `kKextBuild = 36` unchanged.
5. **Startup sync:** any `boot-args`/startup config change must stay synchronized with the sealed
   `boot_args_sha256` configs; `phxdebug=1` remains until the userspace selectors move in-kernel.
6. **Hardware acceptance gate:** before any live candidate, inspect `kextstat`, `ioreg -rn PhxBringup`,
   `ioreg -rn PhxAccel`, `sysctl debug.phx*`, confirm the staged control reproduces the live binary
   byte-for-byte, and verify `NVMTL_COMPUTE_WAVE_SIZE=32`, `NVMTL_ALLOW_NN` stays scoped to exact bounded process
   names, and the `RADV_PERFTEST` Wave32 interlock token remains intact (never removed to work around a hang).
7. **Live routing decision (Phase 5B):** extend the native commit path to map AIR direct/overflow/scratch
   dispatches to runtime buffers and table BOs, keep `NVMTL_AIR_COMPILER` defaulted to `spirv`, exercise the
   fallback matrix on hardware, then test the opt-in `NVMTL_AIR_COMPILER=nir` one fixture at a time with the
   existing fault-counter / WindowServer PID snapshot discipline and rollback ready.
8. **Cleanup:** remove temporary staging artifacts and confirm `git status` is clean; never commit local build
   evidence, paths, serials or raw logs.

---

## 8. Files

| Path | Role |
| --- | --- |
| `src/nmplugin/nvmtl_air_nir_abi.h` | **new.** Versioned narrow C ABI shared by the dylib producer and the driver loader |
| `tools/stage3_air_nir_poc/air_nir_dylib.c` | **new.** ABI shim: compile request -> front end -> G1/G2 -> layout metadata -> result |
| `tools/stage3_air_nir_poc/build_dylib.sh` | **new.** Hidden-visibility `-dynamiclib` builder with three-symbol export list |
| `src/nmplugin/nvmtl_air_nir_loader.{h,c}` | **new.** Strict opt-in `dlopen` loader, telemetry, fail-closed validation, direct/overflow/scratch PM4 helpers |
| `src/nmplugin/nvmtl_native_compute.{h,c}` | `nvmtl_native_air_emit_ib()`: Stage 1C emit + CP packet-walk gate |
| `src/nmplugin/nvmtl_vk.{h,c}`, `NVMTLDevice.m`, `build.sh` | Opt-in attach/attempt hook, pipeline cleanup, loader object linked into the plugin |
| `tests/test_air_nir_loader.c` | **new.** Always-on C unit/integration harness + `--compile` fixture driver |
| `tests/test_stage3_phase5.py` | **new.** Contract, fallback, Makefile, RAW privacy and Mesa end-to-end tests |
| `Makefile` | `check-stage3-air-nir-phase5`, `stage3-air-nir-dylib`, `stage3-air-nir-phase5[-dry-run]`, loader test binary, `check-native-compute-compile` update |
| `docs/STAGE3-AIR-NIR-PHASE5.md` | this report |
