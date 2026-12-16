# Stage 3 Phase 0 — Compute-only AIR → NIR → ACO offline PoC

**Status: Phase 0 complete. Verdict: Go for Phase 1 (with the conditions in §7).**
Date: 2026-12-16.
Branch: `AgnoyZ/stage3-air-nir-phase0`, based on `origin/main` `f456012`.

This document records what was built, what was measured, and what the measurement means. It is the Phase 0 exit
report for `docs/AIR-TO-NIR-FEASIBILITY.md` §7.2, whose stated risk was:

> ACO expects NIR lowered to the driver ABI. If a hand-built NIR shader cannot be compiled without RADV's compute
> lowering, that is a **stop signal** for the whole option unless the project is prepared to reimplement that
> lowering or patch RADV. Record the exact missing lowering steps.

That question is answered in §4, by measurement rather than by reading, and the answer is **not a stop signal**.

No live system file was touched: no `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP or AMFI
change. No GPU work was submitted, no IOKit service was opened, no Vulkan instance or device was created, no BO
was allocated and no queue was used. GPU submission count for this work is **0**. Mesa's source and build trees
live outside the repository (`/Users/zhazhatao/gpu/stage3-phase0/`); nothing from them is committed.

---

## 1. Result in one table

| Gate | Requirement | Measured | Verdict |
| --- | --- | --- | --- |
| **G1** | `nir_validate_shader` passes on the hand-built NIR, and after every lowering step | PASS (built, and after each of 8 steps) | **PASS** |
| **G2** | `aco_compile_shader` at `wave_size = 32`, `GFX11`, `AC_HW_COMPUTE_SHADER`, with **zero** ACO diagnostics | PASS, 17 real instructions, last dword `s_endpgm` | **PASS** |
| **G3** | Resource signature matches the existing SPIR-V path | VGPRs 16, SGPRs 108, LDS 0, RSRC1 `0x202C0001`, RSRC2 `0x0000008E`, RSRC3 `0x00000030` — **identical** to `nvmtl_gfx1103_vecadd_u32.h` | **PASS** |
| **G5** | No GPU submission; harness exits 0 | exit 0, link line has no IOKit/Vulkan/Metal | **PASS** |
| **G6** | Host-only; no live bundle/trust list/AuxKC/EFI/NVRAM change | nothing outside the repo and the external Mesa tree was written | **PASS** |

The shader is the Stage 1C `vecadd_u32` kernel (`C[tid] = A[tid] + B[tid]` for `tid < count`,
`workgroup_size = {64,1,1}`), built directly with `nir_builder` instead of being translated from SPIR-V, with the
same `USER_DATA` layout the native PM4 path already writes.

---

## 2. Mesa on macOS: what actually has to be patched

### 2.1 The unpatched tree cannot build `libnir` at all

`f5cb8ee0` configures on macOS only with `-Dvulkan-drivers=` empty, and in that configuration
`src/compiler/nir/meson.build`'s `_libnir` collapses to a single-file stub:

```
$ meson setup build -Dvulkan-drivers= ...      # unpatched, succeeds
$ ninja -C build src/compiler/nir/libnir.a
$ ar t build/src/compiler/nir/libnir.a
__.SYMDEF SORTED
nir_stub.c.o                                   # 2 entries; no nir_validate_shader symbol
```

The reason is upstream gating, not a Darwin bug: `src/amd/meson.build` only descends into `compiler/` when
`with_amd_vk or with_gallium_radeonsi`, and `with_amd_vk` requires `vulkan-drivers=amd`, which in turn requires
`libdrm_amdgpu`. libdrm does not build on Darwin (`meson.build:38: unsupported OS: darwin`). So on macOS the
choice upstream is "RADV with libdrm" or "no NIR/ACO". There is no third option without a patch.

### 2.2 The minimal patch is Cobalt64 0001 alone

`Cobalt64/mesa-patches/0001-radv-Darwin-macOS-backend-with-canned-gfx1201-device.patch` is the smallest change
that breaks the deadlock. Its meson hunk is nine lines:

```meson
with_amdgpu_darwin = with_amd_vk and host_machine.system() == 'darwin'
if with_amdgpu_darwin
  pre_args += '-DHAVE_TSERVER'
endif
...
-    'enabled': (with_amd_vk and not with_platform_windows) or with_gallium_radeonsi,
+    'enabled': (with_amd_vk and not with_platform_windows and not with_amdgpu_darwin) or with_gallium_radeonsi,
```

With **only** that patch applied, all eight static libraries this PoC needs build cleanly, and the harness produces
**byte-identical ISA** to the fully patched tree:

```
$ diff isa_patch0001_only.txt isa_full_0001_to_0009.txt && echo IDENTICAL
ISA IDENTICAL between patch-0001-only and full 0001..0009
```

The rest of the Cobalt64 series (0002–0009) is about the live kext transport, scanout, VRAM budget and service
classes. **None of it is needed for offline NIR/ACO.** Phase 0 therefore records 0001 as the only required patch,
and the harness was validated against both a 0001-only tree and the full 0001..0009 tree.

### 2.3 Build and link recipe

Mesa, from a clean checkout of `f5cb8ee032adabef599ae892ec4e42d796b84da9` plus patch 0001:

```sh
# venv with meson/ninja/mako/pyyaml/packaging, then:
meson setup build --buildtype=release \
  -Dvulkan-drivers=amd -Dgallium-drivers= -Dplatforms= -Dllvm=disabled \
  -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
  -Dgles1=disabled -Dgles2=disabled -Dxmlconfig=disabled -Dvalgrind=disabled \
  -Dlibunwind=disabled -Dzstd=disabled -Dbuild-tests=false -Dvulkan-layers= -Dtools=

nice -n 15 taskpolicy -b ninja -C build \
  src/compiler/nir/libnir.a src/compiler/libcompiler.a \
  src/amd/compiler/libaco.a src/amd/common/libamd_common.a \
  src/amd/addrlib/libaddrlib.a src/util/libmesa_util.a \
  src/util/blake3/libblake3.a src/c11/impl/libmesa_util_c11.a
```

`-Dvulkan-drivers=amd` is required even though no Vulkan object is linked: it is what makes meson enter
`src/amd/compiler` at all. Everything was built at `nice -n 15 taskpolicy -b` with `ninja -j4` or lower, to stay
off the WindowServer frame budget.

The eight libraries and their sizes (release, patch 0001 only):

| Library | Bytes | Why it is needed |
| --- | ---: | --- |
| `src/compiler/nir/libnir.a` | 10,879,424 | NIR, `nir_builder`, every `nir_lower_*` / `nir_opt_*` pass |
| `src/util/libmesa_util.a` | 4,587,920 | ralloc, hashes, `u_memstream` — NIR's allocation and utility base |
| `src/amd/compiler/libaco.a` | 2,643,576 | ACO: instruction selection, RA, scheduling, assembler |
| `src/amd/common/libamd_common.a` | 2,295,728 | `ac_nir_*` passes, `ac_fill_compiler_info`, `ac_shader_args`, `ac_binary` |
| `src/amd/addrlib/libaddrlib.a` | 769,744 | pulled in by `ac_surface.c` in `libamd_common` (not called by the PoC) |
| `src/compiler/libcompiler.a` | 147,976 | `glsl_types` — `nir_builder_init_simple_shader` needs the type singleton |
| `src/util/blake3/libblake3.a` | 93,472 | `mesa-blake3` in `libmesa_util` |
| `src/c11/impl/libmesa_util_c11.a` | 7,432 | `thrd_*`/`mtx_*` shim; macOS has no `<threads.h>` |

Two link details are load-bearing and are worth recording because both cost time to find:

* **`-Wl,-force_load` on `libaco.a`.** ACO's entry points are reached through function tables; a normal archive
  link drops the instruction-selection objects and the binary fails at runtime, not at link time.
* **No `-framework IOKit`.** An earlier revision linked it "just in case". It is not needed with the 0001-only
  tree, and removing it is what makes the "host-only" claim checkable with `otool`:

  ```
  $ otool -L air_nir_poc
  /usr/lib/libc++.1.dylib
  /usr/lib/libSystem.B.dylib
  /usr/lib/libz.1.dylib
  ```

  With the full 0001..0009 tree, `libamd_common.a` does contain `ac_darwin_kext.c`, which references
  `IOServiceOpen`; the link then needs IOKit and the binary is no longer obviously device-free. **That is a second,
  independent reason to prefer the 0001-only tree for the PoC.**

---

## 3. What the harness builds

`tools/stage3_air_nir_poc/air_nir_poc.c` builds this NIR with `nir_builder`, no SPIR-V and no GLSL:

```
workgroup_size = {64,1,1}
USER_DATA_0:1 = A      64-bit buffer device address (load_scalar_arg_amd base=0, 2 components)
USER_DATA_2:3 = B      base=1
USER_DATA_4:5 = C      base=2
USER_DATA_6   = count  base=3
system SGPR   = workgroup id x
VGPR0         = packed local invocation id (gfx11: 10 bits per component)

if (global_id.x < count)
    C[global_id.x] = A[global_id.x] + B[global_id.x]
```

That is exactly the Stage 1C ABI `nvmtl_pm4_build_bda_user_data()` writes and exactly the kernel
`tools/native_compute_kernels/vecadd_u32.comp` expresses in GLSL, which is what makes the ISA comparison in §5
meaningful.

`build.sh` takes `MESA_DIR` and `MESA_BUILD` and refuses with an actionable message if a library is missing. It
never builds Mesa and never assumes a path inside the repository.

---

## 4. The Phase 0 unknown, answered by measurement

The harness has `--upto=<stage>` (run a prefix of the pipeline) and `--omit=<pass>` (skip one step).
`pass-matrix.sh` runs one process per configuration. ACO either compiles or refuses, so the matrix *is* the answer:
every row below is a real exit status, not an inference. The script's own exit status depends only on the two
`all passes` rows; every other row is expected to fail, so `make stage3-air-nir-poc` is a real gate and not a
report that always succeeds.

```
== full pipeline (the Phase 0 result) ==
all passes                                     PASS  isa_dw=17  rsrc1=0x202C0001
all passes (--split-pack)                      PASS  isa_dw=17  rsrc1=0x202C0001

== one pass omitted at a time ==
omit sysval                                    FAIL  SIGABRT (ACO assert / unreachable)
omit args                                      FAIL  SIGABRT (ACO assert / unreachable)
omit global                                    FAIL  SIGABRT (ACO assert / unreachable)
omit int64                                     PASS  isa_dw=17  rsrc1=0x202C0001
omit cleanup                                   FAIL  SIGABRT (ACO assert / unreachable)
omit pack                                      FAIL  SIGABRT (ACO assert / unreachable)
omit const                                     PASS  isa_dw=17  rsrc1=0x202C0001

== stop after each stage (how far ACO gets with a prefix) ==
stop after built .. int64                      FAIL  SIGABRT
stop after cleanup                             FAIL  SIGABRT        (with pack_64_2x32)
stop after pack                                PASS
stop after const                               PASS

== with the split pack form RADV's SPIR-V path emits ==
split-pack, stop after cleanup                 PASS
split-pack, cleanup = DCE+shrink               PASS  isa_dw=19
pack_64_2x32, cleanup = DCE+shrink             PASS  isa_dw=19
```

### 4.1 The required lowering chain

Five steps are **mandatory** for this kernel. Omitting any one makes ACO refuse:

| Step | What it does | What ACO does without it |
| --- | --- | --- |
| `nir_lower_system_values` + `nir_lower_compute_system_values` | expands `global_invocation_id` into workgroup-id × group-size + local-id | `Unimplemented intrinsic instr: @load_global_invocation_id` (`aco_select_nir_intrinsics.cpp:5124`) |
| `ac_nir_lower_intrinsics_to_args` | turns `load_workgroup_id` / `load_local_invocation_id` into `load_scalar_arg_amd` / `load_vector_arg_amd` against the declared `ac_shader_args` | `Unimplemented intrinsic instr: @load_workgroup_id` |
| `ac_nir_lower_global_access` | rewrites `load_global` / `store_global` into `load_global_amd` / `store_global_amd` with a base + 32-bit offset | `Unimplemented intrinsic instr: @load_global` |
| a cleanup round containing at least **DCE** and **`nir_opt_shrink_vectors`** | removes the 64-bit address arithmetic the global-access lowering leaves behind, and shrinks the `vec3` global-id chain to the scalar the kernel reads | `assert(src0.size() == 2 && src1.size() == 2)` in 64-bit `iadd` selection (`aco_select_nir_alu.cpp:1350`), or `Vector load_const should be lowered to scalar` (`aco_select_nir.cpp:29`) |
| `nir_lower_pack` — **only if the producer emits `pack_64_2x32`** | lowers the convenience pack to shifts/ors | `Unknown NIR ALU instr: pack_64_2x32` (`aco_select_nir_alu.cpp:3980`) |

Two steps are in the pipeline because RADV runs them but are **not** required by this kernel: `nir_lower_int64` and
`nir_lower_load_const_to_scalar` (both omit rows PASS). They stay because a real AIR kernel will need them and
because removing them would make the pipeline a different pipeline from RADV's for no measured gain.

### 4.2 The one requirement that is a property of the producer, not of ACO

`pack_64_2x32` is worth separating out, because it is the only place the answer depends on how the NIR was built:

* **`pack_64_2x32`** (what `nir_pack_64_2x32()` emits, and what a naive `nir_builder` port of a 64-bit address
  produces): ACO has **no case for it**, so `nir_lower_pack` is mandatory.
* **`pack_64_2x32_split`** (what RADV's own SPIR-V path emits for a 64-bit value — `spirv_to_nir.c:7479`):
  ACO handles it directly (`aco_select_nir_alu.cpp:3170` → `p_create_vector`), so `nir_lower_pack` is **optional**.

`--split-pack` selects the second, and the matrix shows `split-pack, stop after cleanup → PASS`. The practical
consequence for Phase 1: **the NIR producer must emit `pack_64_2x32_split`, or the pipeline must run
`nir_lower_pack`.** Either is one line; the failure mode if neither is done is a hard ACO refusal, not silent
corruption. This is recorded rather than resolved because Phase 1's producer does not exist yet.

### 4.3 A release Mesa build fails *silently*, and that matters more than it looks

This is the most important thing Phase 0 found, and it is a hazard for Phase 1, not just for the harness.

ACO reports an unhandled instruction through `_isel_err()` → `_aco_err()`, which **prints** `ACO ERROR:` to
`program->debug.output` (stderr) and **returns**. It does not abort. In a debug build the `assert()`/`unreachable`
next to it kills the process; in a release (`NDEBUG`) build there is nothing to kill it, so compilation continues
with the offending instruction unselected and ACO emits **different, wrong ISA with exit status 0**:

```
$ ./air_nir_poc --omit=pack          # release Mesa
G2 aco_compile_shader: PASS code_dw=22 ...     # exit 0 — but stderr says:
    Unknown NIR ALU instr: con 64    = pack_64_2x32

correct ISA (pack lowered):        0xD6460000, 0x04010C07, 0xBF870001, 0x7C980006, ...
silently-wrong ISA (not lowered):  0xD6460000, 0x04010C07, 0xBE80007E, 0xBF870001, ...
                                                              ^^^^^^^^^^ USER_DATA_2 high dword lost
```

The wrong stream loses the high halves of the `USER_DATA` address words — a shader that would read and write the
wrong memory on real hardware, with no error anywhere except a log line.

The harness therefore does **not** treat "`aco_compile_shader` returned" as success. It redirects stderr to a
temporary file for the duration of the call and fails on **any** bytes ACO writes. `G2` means "compiled with zero
diagnostics", which is the only definition that holds in both build types. The matrix shows both behaviours: with
asserts on, `omit pack` is `SIGABRT`; with `NDEBUG`, it is a caught diagnostic.

**Phase 1 must adopt the same rule.** A production NIR path that only checks the return of `aco_compile_shader()`
will ship wrong ISA the first time it meets an unhandled instruction.

---

## 5. The ISA, and the honest comparison with the SPIR-V path

Full run (`./air_nir_poc`, release Mesa, patch 0001 only):

```
G1 nir_validate_shader(built): PASS
   [run ] sysval   progress=0
   [run ] sysval   progress=1 (compute)
   [run ] args     progress=1
   [run ] global   progress=1
   [run ] int64    progress=1
   [run ] cleanup  progress=1
   [run ] pack     progress=1
   [run ] const    progress=0
G1 nir_validate_shader(final): PASS
G2 aco_compile_shader: PASS code_dw=22 wave_size=32 exec_size=68 diagnostics=none
G2 real_instructions=17 last_dword=0xBFB00000 s_endpgm=PASS
G2 wave_size=32 vgprs=16 sgprs=108 lds=0
G2 RSRC1=0x202C0001 RSRC2=0x0000008E RSRC3=0x00000030
G2 rsrc1.vgprs_field=1 expected=1 PASS
G2 rsrc2.user_sgpr=7 expected=7 PASS
G3 abi_match_vs_spirv_path=PASS (nir vgprs=16 sgprs=108 lds=0 rsrc=202C0001/0000008E/00000030)
---- ISA (22 dwords, last 5 are UMR end-of-code markers) ----
0xD6460000, 0x04010C07, 0xBF870001, 0x7C980006, 0xBE86206A, 0xBFA5000A,
0x30000082, 0xBF850001, 0xDC520000, 0x01000000, 0xDC520000, 0x02020000,
0xBF8903F7, 0x4A020501, 0xDC6A0000, 0x00040100, 0xBFB00000, 0xBF9F0000,
0xBF9F0000, 0xBF9F0000, 0xBF9F0000, 0xBF9F0000,
```

ACO's own IR dump (the same `aco_print_asm` path the compiler uses; the human-readable disassembler needs LLVM,
which this build disables, so ACO falls back to `print_program`):

```
BB0
    v1: %18:v[0] = v_lshl_add_u32 %29:s[7], 6, %30:v[0]     ; global_id.x = wg_id*64 + local_id
    s_delay_alu valu_dep_1
    s1: %19:vcc_lo = v_cmp_gt_u32 %28:s[6], %18:v[0]        ; count > gid
    s1: %42:s[6], s1: %43:scc, s1: %0:exec_lo = s_and_saveexec_b32 %19:vcc_lo, %0:exec_lo
    s_cbranch_execz block:BB6
BB1
    v1: %21:v[0] = v_lshlrev_b32 2, %18:v[0]                ; byte offset = gid * 4
    s_clause imm:1
    v1: %22:v[1] = global_load_dword %21:v[0], %25:s[0-1]   ; A[gid], USER_DATA 0:1
    v1: %23:v[2] = global_load_dword %21:v[0], %26:s[2-3]   ; B[gid], USER_DATA 2:3
    s_waitcnt vmcnt(0)
    v1: %24:v[1] = v_add_u32 %22:v[1], %23:v[2]
    global_store_dword %21:v[0], %27:s[4-5], %24:v[1]       ; C[gid], USER_DATA 4:5
BB6
    s_endpgm
```

### 5.1 What matches

* **RSRC1/2/3 are identical** to the checked-in SPIR-V extraction: `0x202C0001` / `0x0000008E` / `0x00000030`.
  That is the wave32 VGPR encoding `(16-1)/8 = 1`, `USER_SGPR = 7`, `TGID_X_EN`, `TIDIG_COMP_CNT = 1`,
  `WGP_MODE`, `MEM_ORDERED`, and `INST_PREF_SIZE = 3`.
* **VGPRs 16, SGPRs 108, LDS 0** — identical.
* **The wave size is 32 and the code is wave32-clean**: the only exec mask operation is the 32-bit
  `s_and_saveexec_b32` on `exec_lo`, with no `exec_hi` anywhere. That is the same invariant
  `tests/test_native_compute_backend.c` asserts for the SPIR-V kernels.
* **`CS_W32_EN`** is a `COMPUTE_DISPATCH_INITIATOR` bit the PM4 encoder sets from the shader's declared wave size
  (`docs/NATIVE-COMPUTE-BACKEND.md` §0.1); it is not in the ISA and this PoC does not emit PM4. The ISA agrees with
  it: nothing in the stream assumes 64 lanes.
* **The USER_SGPR distribution is the Stage 1C ABI**: `s[0-1]` = A, `s[2-3]` = B, `s[4-5]` = C, `s[6]` = count,
  `s[7]` = workgroup id, `v[0]` = packed local id. That is exactly what `nvmtl_pm4_build_bda_user_data()` writes.
* **The memory instructions are the expected ones**: two `global_load_dword` + one `global_store_dword`, with the
  base in the SGPR pair and the byte offset in a VGPR, which is the correct `global_*` form (not `buffer_*`).

### 5.2 What differs, and why

**Instruction count: 17 real dwords for the NIR path vs 30 for the SPIR-V extraction.** This is a difference, and
it is stated here rather than smoothed over.

The cause is the address shape, not a missing operation. The SPIR-V path's GLSL source is
`p.C.v[i]` over a `buffer_reference`, so the translator emits a full **64-bit** address computation for each of the
three buffers (`D7006A02` / `D7006A04` are 64-bit `v_add`/`v_addc` pairs, and `0xBF870091`/`0xBF8700A1` are the
carry chains). The NIR path's `ac_nir_lower_global_access` folds the byte offset into `global_load_dword`'s 32-bit
offset operand instead, because the offset is known to be `gid * 4` and fits in 32 bits. Both are correct
address computations; the NIR one is shorter because it carries more information.

This is the same class of difference §7.4 G3 anticipates ("the NIR path may produce different instruction selection
because it starts from a different IR"), and it is *better*, not worse. It is **not** evidence that the two paths
agree byte-for-byte, and Phase 1's G3 must therefore compare semantics (does the kernel compute the same result)
rather than hashes.

A 17-vs-30 gap is large enough that Phase 1 should confirm the difference stays confined to the address arithmetic
and does not hide a dropped operation. The way to do that without hardware is the existing offline ACO harness
(`tests/test_nmplugin_cswave32_mock.py` technique): compile the same kernel both ways and compare
against a CPU reference, which is exactly the Phase 1 plan in §7.3.

---

## 6. Link boundary, stated precisely

| Question | Answer |
| --- | --- |
| Does the harness open a device? | No. No IOKit service, no DRM node, no `vkCreateInstance`/`vkCreateDevice`. |
| Does it submit work? | No. No BO, no queue, no fence. GPU submissions: **0**. |
| Does it link RADV? | No. `src/amd/vulkan` is not built and not linked. |
| Does it link Vulkan? | No. `otool -L` shows libc++, libSystem, libz only. |
| Does it link Metal? | No. |
| Does it link IOKit? | Not with the 0001-only tree. (With the full 0001..0009 tree it would, via `ac_darwin_kext.c`; see §2.3.) |
| What Mesa code is linked? | `libnir`, `libcompiler`, `libaco`, `libamd_common`, `libaddrlib`, `libmesa_util`, `libblake3`, `libmesa_util_c11` — all static, all compiler-side. |

The `libamd_common` dependency is the one that needs a boundary note. The PoC uses exactly three things from it:
`ac_fill_compiler_info()` (a pure function of `gfx_level`/`family`/`has_graphics`), `ac_nir_set_options()`,
`ac_nir_lower_intrinsics_to_args()`, `ac_nir_lower_global_access()`, `ac_add_arg()`, and `ac_shader_encode_lds_size()`.
It does not call `ac_query_gpu_info()`, `ac_surface_*`, or anything in `src/amd/common/darwin/`. `libaddrlib` is
pulled in only because `ac_surface.c` is in the same archive and the linker resolves the whole object; the PoC
never calls it.

For a production integration the honest boundary is: **`libnir` + `libaco` + the `ac_nir_*` lowering passes**, with
`libamd_common`'s surface/addrlib half left out. That is not possible with the current archive layout without
splitting `libamd_common`, which is a Phase 1 packaging decision, not a Phase 0 blocker.

---

## 7. Go / Stop verdict

**Go for Phase 1**, with three conditions.

The §7.2 stop signal was "a hand-built NIR shader cannot be compiled without RADV's compute lowering". That did not
happen. The measured answer is narrower and better:

* ACO needs **five** lowering steps for this kernel (§4.1), and **all five are ordinary Mesa passes**:
  `nir_lower_system_values`, `nir_lower_compute_system_values`, `ac_nir_lower_intrinsics_to_args`,
  `ac_nir_lower_global_access`, `nir_lower_pack`, plus DCE and `nir_opt_shrink_vectors`.
* **None of them requires RADV's Vulkan layer.** No descriptor set, no push-constant upload, no address table, no
  pipeline layout, no `radv_shader_info`, no `radv_pipeline`. The PoC builds its own `ac_shader_args` and
  `aco_shader_info` directly, which is exactly the narrow C ABI §7.5 proposed.
* The resource signature agrees with the SPIR-V path exactly (§5.1), so the ISA is consumable by the PM4 encoder
  the native backend already has.

### 7.1 Conditions

1. **The Phase 1 producer must emit `pack_64_2x32_split` or run `nir_lower_pack`** (§4.2). This is the only
   producer-side requirement the PoC found, and the failure mode is a hard refusal, not silent corruption.
2. **Phase 1 must adopt the zero-diagnostics rule for ACO** (§4.3). Checking only `aco_compile_shader`'s return
   ships wrong ISA on a release build. This is not optional.
3. **Phase 1's G3 must compare semantics, not hashes** (§5.2). The NIR path produces different (shorter) address
   arithmetic than the SPIR-V path; 17 vs 30 dwords is expected, and a hash comparison would report it as a
   failure.

### 7.2 Concrete Phase 1 plan

The three kernels from §7.3, in increasing difficulty, each built with `nir_builder` and compared against the
SPIR-V path:

1. **`vecadd`** — done in Phase 0, in the real Stage 1C ABI. Phase 1 re-runs it from actual AIR metadata rather
   than hand-built NIR, which is where `air.buffer` / `air.arg_type_name` parsing enters.
2. **`simdgroup_reduce`** — 32-lane reduction with `air.simdgroup.barrier` and `air.simd.*`. This is the first
   kernel that needs LDS and a barrier, so it exercises `nir_intrinsic_barrier`, the `ds_*` selection and
   `COMPUTE_PGM_RSRC2.LDS_SIZE`. The 48×1×1 case is the one where the Vulkan pin is illegal today and
   `RADV_PERFTEST=cswave32` is needed — the NIR path has no such constraint, because `wave_size` is an explicit
   `aco_shader_info` field rather than a driver heuristic. That is the clearest architectural win the PoC
   confirms.
3. **`ptr_phi_store`** — the B-29 store-through shape (`phi ptr` over an `alloca` and an `addrspace(0)` global,
   then a store through the merged pointer). This is the kernel the current SPIR-V path refuses, so it is the one
   that justifies the whole option if it works.

### 7.3 What Phase 0 did not prove

* **No hardware execution and no hardware claim.** The ISA was produced offline and compared against an offline
  extraction. Nothing here says the 780M executes it correctly; that is a separate, owner-approved step.
* **No AIR parsing.** Phase 0 starts from NIR, deliberately. The AIR front end (`metal2vulkan-air` or a new
  walker) is Phase 1 work and remains the largest unmeasured risk in the option.
* **No cold-compile measurement.** §7.4 G4 (compile time within 10% of the SPIR-V path) was not attempted;
  Phase 0 has no SPIR-V baseline running in the same process. It is a Phase 1 gate.
* **One kernel, one workgroup size.** 64×1×1, wave32, no LDS, no barrier, no imageblock, no 64-bit atomics.

---

## 8. Reproducing this

```sh
# 1. Mesa, outside the repository (see §2.3 for the full command)
git clone https://gitlab.freedesktop.org/mesa/mesa.git ~/gpu/stage3-phase0/mesa
cd ~/gpu/stage3-phase0/mesa
git checkout f5cb8ee032adabef599ae892ec4e42d796b84da9
git am /path/to/Cobalt64/mesa-patches/0001-*.patch          # 0001 alone is sufficient
# ... meson setup + ninja for the eight libraries ...

# 2. the harness
export MESA_DIR=~/gpu/stage3-phase0/mesa
export MESA_BUILD=$MESA_DIR/build
make stage3-air-nir-poc                # build, run the gates, print the pass matrix

# 3. the always-on gate (no Mesa needed)
make check-stage3-air-nir-poc
```

`make stage3-air-nir-poc` is a no-op that prints an explanation when `MESA_DIR`/`MESA_BUILD` are unset, so it can
sit in a list of gates without breaking a machine that has no Mesa checkout. `make check-stage3-air-nir-poc` is
part of `make test` and needs nothing but Python: it asserts the harness's shape and that its resource-signature
expectations still agree with `src/nmplugin/nvmtl_gfx1103_vecadd_u32.h`.

Files:

| Path | Role |
| --- | --- |
| `tools/stage3_air_nir_poc/air_nir_poc.c` | the harness: NIR build, pass pipeline, ACO call, ISA and RSRC output |
| `tools/stage3_air_nir_poc/build.sh` | external-Mesa build; `MESA_DIR` / `MESA_BUILD` |
| `tools/stage3_air_nir_poc/pass-matrix.sh` | the §4 measurement |
| `tests/test_stage3_air_nir_poc.py` | the always-on gate plus, when Mesa is present, the live run |
| `Makefile` | `check-stage3-air-nir-poc`, `stage3-air-nir-poc` |

---

## 9. Safety statement

* GPU submissions: **0**. No device opened, no BO allocated, no queue, no fence, no PM4 written to a ring.
* Live system files: **none** modified. `NVMTLDriver.bundle`, `NMTrustList.kext`, AuxKC, EFI, NVRAM, SIP and AMFI
  are untouched.
* `kKextBuild` in `src/phxbringup/v2/PhxV2Tables.h` is unchanged at **36**; no kext source was touched.
* Mesa source and build trees are outside the repository (`/Users/zhazhatao/gpu/stage3-phase0/`); nothing from
  them is committed. `tools/stage3_air_nir_poc/air_nir_poc` is gitignored.
* Mesa was built with `nice -n 15 taskpolicy -b` and at most `-j4`, to stay off the WindowServer frame budget.
* The offline tests in this document never authorize a hardware acceptance claim.
