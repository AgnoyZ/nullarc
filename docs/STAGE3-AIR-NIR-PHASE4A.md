# Stage 3 Phase 4A — AIR → NIR → ACO on the Radeon 780M: the first bit-exact hardware run

**Status: Phase 4A complete. All 10 cases (9 AIR fixtures, `simdgroup_reduce` at 64×1×1 and 48×1×1,
`ptr_phi_store` at `cond=1` and `cond=0`) run bit-exactly on the live 780M with 0 faults. Three AIR front-end
bugs and one probe-reference bug were exposed by the hardware and fixed.**
Date: 2026-12-17.
Branch: `AgnoyZ/stage3-air-nir-phase4a`, based on `origin/main` `427c34b` (PR #57, the Phase 3 baseline).

No live system file was modified: `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP, AMFI and
`PhxBringup.kext` (`kKextBuild = 36`) are untouched. The probe runs unprivileged (`euid = 501`) and submits only
on the compute queue through its own context.

---

## 1. Result in one table

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **GFX11 scratch** | RSRC2.SCRATCH_EN, base registers and `COMPUTE_TMPRING_SIZE` encode exactly, fail closed | `ptr_phi_store` scratch=256 B/wave, `tmpring=0x1008` (WAVES=512, WAVESIZE=1), base `va>>8`/`va>>40`; 3 new backend tests | **PASS** |
| **Offline dry run** | 10/10 compile, G1, G2, PM4 encode, CP walk, scratch gate; no device | 10/10 PASS, exit 0 | **PASS** |
| **Tier 1 (no LDS/scratch)** | `vecadd@64x1x1` 4096/4096 bit-exact | **4096/4096** | **PASS** |
| **Tier 2 (LDS + barrier + Wave32)** | `simdgroup_reduce@64x1x1` and `@48x1x1` | **64/64** and **64/64** workgroup sums (48-thread group included) | **PASS** |
| **Tier 3 (Phase 3 widening)** | `switch_select`, `shufflevector_shapes`, `air_math_family`, `threadgroup_buffer`, `parser_shapes` | 4096/4096, 256/256, 64/64, 64/64, 256/256 after 3 front-end fixes | **PASS** |
| **Tier 4 (B-29 scratch)** | `ptr_phi_store@64x1x1` `cond=1` (alloca) and `cond=0` (private global) | **64/64** each (word 0 = 11, rest of buffer still poisoned) | **PASS** |
| **System health** | 0 fault counters, WindowServer PID unchanged, zero-copy online, kext build 36 | all 5 counters `0` before/after and after every submit; WS PID **204** unchanged; gates **1/1/1/1/1**; kext build **36** | **PASS** |

Both Mesa trees were exercised: `mesa-min/build-dbg` (G1 asserts) and `mesa-min/build` (release) — the same
10/10 result on both.

---

## 2. GFX11 compute scratch encoding (Deliverable 1)

### 2.1 What Mesa actually encodes

An earlier note suggested `R_00B8A4`/`R_00B8A8` for the scratch base; the external Mesa source shows that
on gfx10+ those two addresses are `COMPUTE_DDID_INDEX` and `COMPUTE_SHADER_CHKSUM`
(`build/src/amd/common/amdgfxregs.h:9220-9224`). The real gfx9+ scratch-base pair is:

| Register | MMIO address | SH index `(reg - 0xB000) >> 2` | Value written |
| --- | --- | --- | --- |
| `COMPUTE_DISPATCH_SCRATCH_BASE_LO` | `0x00B840` | `0x210` | `scratch_va >> 8` |
| `COMPUTE_DISPATCH_SCRATCH_BASE_HI` | `0x00B844` | `0x211` | `scratch_va >> 40` |

Provenance: `amdgfxregs.h:8932/8934`; `radv_queue.c:505-507` writes them as
`radeon_set_sh_reg_seq(R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO, 2)` followed by `scratch_va >> 8` and
`scratch_va >> 40`. `COMPUTE_TMPRING_SIZE` is `0x00B860` (SH index `0x218`), with:

| Field | Bits | Meaning |
| --- | --- | --- |
| `S_00B860_WAVES` | `[11:0]` | number of scratch wave slots |
| `S_00B860_WAVESIZE` | `[29:12]` | scratch stride in **256-byte** units on GFX11 |

Provenance: `amdgfxregs.h:9083-9089`; `ac_binary.c:87-91` decodes `WAVESIZE * 256` for `gfx_level >= GFX11`
(versus `* 1024` below GFX11); `ac_gpu_info.c:1642` sets `scratch_wavesize_granularity_shift = 8` for GFX11
(10 below); `ac_compute_scratch_wavesize()` (`ac_shader_util.c:1039-1051`) ORs `bytes_per_wave` with 256 so the
item count is odd; `ac_get_scratch_tmpring_size()` (`ac_shader_util.c:1054-1084`) encodes
`WAVESIZE = bytes_per_wave >> 8` and, on GFX11, `WAVES = num_scratch_waves / max_se`. Phoenix (gfx1103) reports
`num_shader_engines = 1` (`amdgpu_devices.c`, "phoenix"), so `WAVES` here is the total wave count.

### 2.2 What was added to `src/nmplugin/nvmtl_pm4_compute.{h,c}`

* **Backward-compatible optional fields** (`scratch_bytes_per_wave`, `scratch_va`, `scratch_size`) appended to
  `nvmtl_pm4_stage1c_dispatch` and `nvmtl_native_compute_shader`. All-zero keeps the emitted stream
  byte-for-byte identical (confirmed by the existing Stage 1C byte-layout tests and the new one): no scratch
  base packet, preamble's `COMPUTE_TMPRING_SIZE = 0` untouched.
* **`nvmtl_pm4_gfx11_tmpring(bytes_per_wave, scratch_size, &tmpring, &waves)`** computes the exact register word:
  `stride = bytes_per_wave | 256`, `WAVESIZE = stride >> 8`, `waves = scratch_size / stride`, rejecting any
  unaligned size, zero/oversized count or out-of-range field with `NVMTL_PM4_ERR_SCRATCH`.
* **Fail-closed validation** (`scratch_validate_fields`): if *any* of `RSRC2.SCRATCH_EN`, `bytes_per_wave`,
  `scratch_va`, `scratch_size` is non-zero, the complete set is required — `SCRATCH_EN` set, `bytes_per_wave`
  a non-zero multiple of 256, `scratch_va` non-zero and 256-byte aligned, `scratch_size` yielding 1..4095 waves.
  A dispatch with `SCRATCH_EN=1` and `scratch_va=0` is never emitted. Both `nvmtl_pm4_stage1c_validate()` and
  `nvmtl_pm4_validate()` (and `nvmtl_pm4_build_rsrc()`) enforce it.
* **Emission**: the scratch-enabled path appends one `SET_SH_REG n=3` packet (`0xC0027602`, index `0x210`,
  `va>>8`, `va>>40`) and a `SET_SH_REG` packet for `0x218` with the computed word (+7 dwords), in both the
  single-dispatch Stage 1C emitter and the batch engine's per-dispatch body. The batch's `same_pipeline`
  identity now includes the scratch fields so a state-skipping append cannot reuse a different scratch base.
* **CP packet-walk gate** (`nvmtl_pm4_validate_ib()`): decodes `SET_SH_REG` writes and tracks
  `RSRC2`, `SCRATCH_BASE_LO/HI` and `TMPRING_SIZE`. A `DISPATCH_DIRECT` with `SCRATCH_EN=1` requires a non-zero
  base pair, a non-zero `TMPRING_SIZE` with non-zero `WAVES` and `WAVESIZE`; a dispatch with `SCRATCH_EN=0` must
  not leave a non-zero scratch base or ring behind. Any violation returns `NVMTL_PM4_ERR_STATE`.
* **Tests** in `tests/test_native_compute_backend.c`: `test_gfx11_scratch_tmpring`,
  `test_stage1c_scratch_encoding` (byte layout, batch path, general builder), `test_stage1c_scratch_refusals`
  and `test_validate_ib_scratch_gate` (zero base, zero ring, cleared `SCRATCH_EN`). Total: 3341 checks, ASan/UBSan
  clean.

For `ptr_phi_store` ACO reports `scratch_bytes_per_wave = 256` (8 bytes/thread × 32 lanes rounded to 256). The
probe allocates 512 wave slots (512 × 256 = 128 KiB; the largest grid here is 128 waves), giving
`WAVES = 512`, `WAVESIZE = 1`, `TMPRING_SIZE = 0x00001008`.

---

## 3. Live probe (`tools/stage3_live_probe/air_nir_live_probe.c`)

The probe lives outside `tools/stage3_air_nir_poc/` so that directory keeps its host-only boundary (its tests
forbid `IOServiceOpen` and `-framework IOKit` there). It links the same `air_nir_frontend.c` +
`air_nir_compiler.c` translation units, `nvmtl_pm4_compute.c`, `nvmtl_pm4_phxn_c.c` and the external Mesa static
libraries, plus `-framework IOKit -framework CoreFoundation`.

* `--dry-run` (never calls IOKit, opens no device): compiles each fixture through the narrow ABI
  (`air_nir_compile_text` → `air_nir_validate` → `air_nir_to_isa`), checks `wave_size == 32`, USER_SGPR,
  LDS_SIZE and scratch, packs USER_DATA as 2 dwords per buffer + 1 per scalar, emits the Stage 1C IB, and walks
  it with `nvmtl_pm4_validate_ib()` plus the preamble/terminator/`CS_W32_EN` checks.
* `--live` (euid 501 only, kext build 36 only): samples the five fault counters, WindowServer PID and the five
  zero-copy gates before the run, after **every** submission (any movement aborts with exit 9, nothing is
  retried), and at the end.
* `--only=<substring>` selects a tier/case; `--fixtures-dir=` overrides the fixture directory.

### 3.1 Per-case workload and result (`build-dbg` and `build` identical)

| # | Case | Fixture | tg / grid | insn | VGPR | SGPR | LDS | USER_SGPR | Scratch | RSRC1/2/3 | IB dwords | Bit-exact |
| ---: | --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- | ---: | --- |
| 1 | `vecadd` | `vecadd.ll` | 64×1×1 / 64×1×1 | 34 | 16 | 108 | 0 | 7 | 0 | `202C0001/0000008E/00000030` | 89 | **4096/4096** |
| 2 | `simdgroup_reduce@64x1x1` | `simdgroup_reduce.ll` | 64×1×1 / 64×1×1 | 63 | 64 | 108 | 256 | 5 | 0 | `002C0007/0001008A/00000040` | 83 | **64/64** |
| 3 | `simdgroup_reduce@48x1x1` | `simdgroup_reduce.ll` | 48×1×1 / 64×1×1 | 64 | 64 | 108 | 256 | 5 | 0 | `002C0007/0001008A/00000040` | 83 | **64/64** |
| 4 | `switch_select` | `switch_select.ll` | 64×1×1 / 64×1×1 | 50 | 16 | 108 | 0 | 4 | 0 | `202C0001/00000088/00000040` | 80 | **4096/4096** |
| 5 | `shufflevector_shapes` | `shufflevector_shapes.ll` | 64×1×1 / 4×1×1 | 45 | 16 | 108 | 0 | 6 | 0 | `202C0001/0000008C/00000030` | 86 | **256/256** |
| 6 | `air_math_family` | `air_math_family.ll` | 64×1×1 / 1×1×1 | 91 | 64 | 108 | 0 | 4 | 0 | `202C0007/00000088/00000050` | 80 | **64/64** |
| 7 | `threadgroup_buffer` | `threadgroup_buffer.ll` | 64×1×1 / 1×1×1 | 28 | 16 | 108 | 256 | 4 | 0 | `002C0001/00010088/00000030` | 80 | **64/64** |
| 8 | `parser_shapes` | `parser_shapes.ll` | 64×1×1 / 4×1×1 | 43 | 16 | 108 | 0 | 6 | 0 | `202C0001/0000008C/00000030` | 86 | **256/256** |
| 9 | `ptr_phi_store@cond=1` | `ptr_phi_store.ll` | 64×1×1 / 1×1×1 | 20 | 16 | 108 | 0 | 3 | 256 | `202C0001/00000007/00000030` | 84 | **64/64** |
| 10 | `ptr_phi_store@cond=0` | `ptr_phi_store.ll` | 64×1×1 / 1×1×1 | 20 | 16 | 108 | 0 | 3 | 256 | `202C0001/00000007/00000030` | 84 | **64/64** |

Notes on the ABI / semantics the hardware confirmed:

* **`threadgroup_buffer`**: the `air.address_space 3` argument consumes a slice of the workgroup's LDS (256 B,
  from `air.arg_type_size`), not a USER_DATA BDA. `n_user_data` is 4 (the `in` and `out` BDAs only) and
  `RSRC2.LDS_SIZE` encodes `2` (256 B aligned to the 1024-byte GFX10.3+ allocation granule, 512-byte units).
  The kernel indexes LDS with the *global* thread id, so the probe uses one 64-thread workgroup (global ids
  0..63 fit the 256-byte LDS exactly). 64/64 bit-exact.
* **`simdgroup_reduce@48x1x1`**: a 48-thread group is 1.5 waves; tid 0 is lane 0 of wave 0, whose `simd_sum`
  covers lanes 0..31 (gids `wg*48 + 0..31`). Vulkan cannot pin this shape today; the NIR → ACO path compiles and
  runs it Wave32 as-is. 64/64 workgroup sums bit-exact.
* **`ptr_phi_store`**: both branches store/load through the merged pointer in scratch; the probe poisons the
  whole output buffer, and `out[0] == 11` with the remaining 63 words still poisoned confirms no overrun.
  Both `cond=1` (alloca) and `cond=0` (`@g_private`) are 64/64 bit-exact with the real scratch base and
  `TMPRING_SIZE` programmed.
* **`shufflevector_shapes` / `parser_shapes` / `air_math_family`**: the first hardware run of these three
  exposed the front-end bugs in §4; the table shows their post-fix numbers.
* LDS cases: both `simdgroup_reduce` and `threadgroup_buffer` report `lds_bytes = 256`, `RSRC2.LDS_SIZE = 2`,
  which is consistent with the 1024-byte allocation granule / 512-byte encoding unit.

---

## 4. Bugs exposed on hardware and fixed

The first tiered run found four issues; three are real AIR front-end defects that offline G1/G2 could not see
(they produced valid NIR and valid ISA, just the wrong arithmetic/address), and one was in the probe's own
reference.

### 4.1 GEP first-index stride for vector/array pointees (`air_nir_frontend.c`)

`getelementptr <3 x float>, ptr %a, i64 %idx` must advance `idx * 12` bytes; `getelementptr <2 x i32>, ptr %b,
i64 %idx` must advance `idx * 8`. The front end scaled *every* index by the element size, so it used 4 for
both; the first hardware run of `shufflevector_shapes` read overlapping elements (256/256 wrong, first mismatch
`0x11` vs `0x1A`, which decodes exactly to the `idx * 4` address). Fix: the first index is a pointer advance
scaled by the whole pointee type and leaves the current type unchanged; only later array/vector indices scale
by the element size. Arrays whose first index is 0 (the reduce/threadgroup kernels) are unaffected.
Result: `shufflevector_shapes` 256/256 bit-exact (45 instructions).

### 4.2 Explicit float-to-float conversions were folded away by an imprecise NIR rule (`air_nir_frontend.c`)

Mesa's `nir_opt_algebraic` has an imprecise rule (`~f2f32` applied to `f2f16`, `nir_opt_algebraic.py:1271`)
that rewrites `f2f32(f2f16(x))` to `f2f32(x)`. Because the front end emitted plain NIR f2f ops without the
`nir_fp_exact` bit, the explicit `fptrunc` to half followed by `air.convert.f.v4f32.f.v4f16` in
`air_math_family` was folded to the unrounded float. Hardware measured all 32 wave-0 lanes as `0x412E413F`
instead of the half-rounded `0x412E4002` (wave 1, the `+inf` path, matched).
Fix: a `nir_f2f_exact()` helper sets `b->fp_math_ctrl = nir_fp_exact` around every front-end `nir_f2fN` call
(`fptrunc`/`fpext`, `air.convert`, operand coercions, lane conversions). Result: `air_math_family` 64/64
bit-exact (91 instructions; the conversion instruction is no longer elided).

### 4.3 LLVM hex half literal passed as a float value instead of bits (`air_nir_frontend.c`)

LLVM spells half 1.0 as `0xH3C00` (raw bits `0x3C00`). The decoder passed `0x3C00` directly to
`nir_imm_float16()`, which takes a float *value*, not a bit pattern — producing the float `15360.0`
(`0x46700000`) instead of `1.0` (`0x3F800000`). On `parser_shapes` every output differed by `sv * 15360`
(0/256 match; first value `0x4E88FC1C` vs `0x4E88C01D`). Fix: decode the half bit pattern with Mesa's
`_mesa_half_to_float()` and pass that value to `nir_imm_float16()` (32-bit literals keep the existing bit-cast
spelling). Result: `parser_shapes` 256/256 bit-exact (43 instructions).

### 4.4 Probe reference bug for `switch_select` (not a front-end defect)

The fixture's cases add the selector (`sel + 1`, `sel + 2`, `sel + 3`, default `sel + 100`); the probe's first
reference used constant 1/2/3. The hardware produced `3` for `sel=1` as the AIR specifies; the reference was
corrected. No front-end change was needed.

All three front-end fixes are pinned by static regression tests in `tests/test_stage3_phase4a.py`
(`FrontendHardwareFixTests`), and the existing Phase 1/2/3 tests remain green unchanged.

---

## 5. System health (live measurements)

Preflight, immediately before the first live case:

```
euid=501 WindowServer=204
debug.phx_pm_errors: 0
debug.phx_hang_kills: 0
debug.phx_soft_resets: 0
debug.phx_uma_vram_faults: 0
debug.phxfb_zc_faults: 0
phx-build = 36
```

During the run the probe re-sampled all five counters and WindowServer after every one of the 10 submissions
(no movement). Post-run:

```
after    : euid=501 WindowServer=204 phx_pm_errors=0 phx_hang_kills=0 phx_soft_resets=0
           phx_uma_vram_faults=0 phxfb_zc_faults=0 zc_gates=1/1/1/1/1
```

The zero-copy gates read `1/1/1/1/1` at preflight and post-run (`debug.phx_surfshare`, `debug.nvaccel_iop`,
`debug.nvaccel_iop_flip`, `debug.phxfb_zerocopy`, `debug.phxfb_zc_async`). `PHXN_SEL_QUERYINFO` reported
`kext_build=36`, `vmid=8`. The tiers were also run individually (`--only=...`) in order: Tier 1, Tier 2,
Tier 3, Tier 4; every one exited 0 with the same snapshot.

---

## 6. Tests and commands

Always-on (no Mesa, no GPU):

```
make check-native-compute-compile
make test-native-compute-backend          # ASan+UBSan backend unit tests (3341 checks)
make check-stage3-air-nir-poc check-stage3-air-nir-phase1 check-stage3-air-nir-phase2 \
     check-stage3-air-nir-phase3 check-stage3-air-nir-phase4a
make stage3-air-nir-phase4a-dry-run       # without MESA_DIR/MESA_BUILD: prints skipping, exit 0
```

With the external Mesa tree (host-only; `--live` is never invoked by `make`):

```
export MESA_DIR=/path/to/mesa-min   # the external Mesa checkout
export MESA_BUILD=$MESA_DIR/build-dbg
make stage3-air-nir-phase4a-dry-run
python3 -B tests/test_stage3_phase4a.py   # builds the probe and re-runs --dry-run
python3 -B tests/test_stage3_air_nir_poc.py
python3 -B tests/test_stage3_phase1.py
python3 -B tests/test_stage3_phase2.py
python3 -B tests/test_stage3_phase3.py
```

Manual hardware run (requires explicit owner approval and the hardware safety gate; euid 501):

```
MESA_DIR=$MESA_DIR MESA_BUILD=$MESA_BUILD sh tools/stage3_live_probe/build.sh build/tools/air_nir_live_probe
nice -n 15 build/tools/air_nir_live_probe --dry-run
# tiered, one tier at a time:
nice -n 15 build/tools/air_nir_live_probe --live --only=vecadd
nice -n 15 build/tools/air_nir_live_probe --live --only=simdgroup_reduce@64x1x1
nice -n 15 build/tools/air_nir_live_probe --live --only=simdgroup_reduce@48x1x1
nice -n 15 build/tools/air_nir_live_probe --live --only=switch_select
nice -n 15 build/tools/air_nir_live_probe --live --only=shufflevector_shapes
nice -n 15 build/tools/air_nir_live_probe --live --only=air_math_family
nice -n 15 build/tools/air_nir_live_probe --live --only=threadgroup_buffer
nice -n 15 build/tools/air_nir_live_probe --live --only=parser_shapes
nice -n 15 build/tools/air_nir_live_probe --live --only='ptr_phi_store@cond=1'
nice -n 15 build/tools/air_nir_live_probe --live --only='ptr_phi_store@cond=0'
# full run (all 10 cases, one process):
nice -n 15 build/tools/air_nir_live_probe --live
# release Mesa tree:
MESA_DIR=$MESA_DIR MESA_BUILD=$MESA_DIR/build sh tools/stage3_live_probe/build.sh \
    build/tools/air_nir_live_probe-release
nice -n 15 build/tools/air_nir_live_probe-release --live
```

Post-run health check:

```
sysctl debug.phx_pm_errors debug.phx_hang_kills debug.phx_soft_resets \
       debug.phx_uma_vram_faults debug.phxfb_zc_faults \
       debug.phx_surfshare debug.nvaccel_iop debug.nvaccel_iop_flip \
       debug.phxfb_zerocopy debug.phxfb_zc_async
pgrep -x WindowServer
```

`build/tools/air_nir_live_probe` is a build artifact and is in `.gitignore`; no binary or captured log is
committed.
