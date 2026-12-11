# Item 35 — per-lane imageblock coordinate scale

The NVMTL translator refuses compute kernels whose imageblock cell coordinate
is assembled lane by lane (a 2x2 cell block built with `extractelement` / `or` /
`insertelement`). WindowServer's variable-blur kernel is such a kernel, so the
frame never reaches the 780M and falls back to CPU work.

This directory carries the minimal fix, an original synthetic regression
fixture, and an isolated 780M Vulkan comparison harness.

## Reproducible sample

| | |
|---|---|
| Module | `82434d29d6768a20eae9cfcc1688a2ba26f41059be00bacf4e746c7261f55746.ll` in `~/Library/Caches/nvmtl/aircache/` |
| sha256 | `faa6a788c04ed3ad4ee36b25befe1a697f355f18bdb5ac9ed3cb22d9b9e4413b` |
| Stage | kernel `variable_blur_copy_base_mip_compute` |
| Translator | 2.4.1, `libnvmtl_translate.dylib` sha256 `adee7bf50a4f1fd4d1e604cc87f736363eba2f5f23d2e82b1bb31143b92e50a2` |
| Refusal | `native emitter: an imageblock cell coordinate is not a linear function of a thread position, so the tile has no row stride that keeps every coordinate inside it and two of its cells would share one linearised index` |
| After fix | 10,476-byte SPIR-V, sha256 `40b164a074950f31d58e11af105b2733594a5236237daacbd761c6a3bdfb9509`, validator VALID |

The module itself is Apple-generated IR and is not committed (see
`THIRD_PARTY_NOTICES.md`); it stays in the read-only cache.

## Fix

`TileCoordinates::scale` in `translator/translator/src/native/ir/mod.rs` walks
the operands of the coordinate until it reaches `thread_position_in_threadgroup`.
A coordinate that goes through `extractelement`, `insertelement` or
`shufflevector` fell through to the lane-agnostic use walk, which only admits a
per-thread scale of 0 or 1. The three added arms keep a sound scalar bound:

- `extractelement` — a lane is never wider than the vector it is read from;
- `insertelement` — the result is at most `max(vector, element)` bound;
- `shufflevector` — at most `max(lhs, rhs)`.

The same per-lane design exists in upstream tag v3.4
(`e819c66e455fc48202289ba3b5ecc3046e3e9199`); v3.4 still refuses this sample
because it lacks these three arms for the variable-blur shape.

Apply from the extracted translator source root (the directory that contains
`translator/translator`):

```sh
git apply 0001-imageblock-per-lane-coordinate-scale.patch
```

The patch is LGPL-3.0-or-later, like the translator it changes. The fixture and
the test are original to nullarc (MIT).

## Build and test

With the offline vendored toolchain used for Item 35:

```sh
cargo test --lib --offline imageblock
cargo test --lib --offline
```

`native_kernel_imageblock_lane_assembled_cells_take_a_two_cell_tile` renders
`item35_imageblock_lane2x2.ll` and checks the emitted module: Workgroup storage,
a row stride multiplied by the cell scale 2, and a `cell_capacity(8, 2) = 2048`
cell array. The suite's validator calls an external `spirv-val`; offline runs
need a validator on `PATH` (an in-process `spirv_tools::val` wrapper is enough).

## 780M GPU comparison

`item35_imageblock_lane2x2.ll` is a reduced, original kernel with the same
coordinate shape: 18 threads, a 2x2 cell block per thread, 72 cells, and a
unique token per cell. Correct lowering makes `out[i] == i` for all 72 cells,
which is exactly the CPU reference.

```sh
python3 tools/item35-air-imageblock/translate_air.py \
    "$TRANSLATOR/libnvmtl_translate.dylib" \
    tools/item35-air-imageblock/item35_imageblock_lane2x2.ll kernel /tmp/item35.spv

clang -O1 -o /tmp/vk_imageblock_cmp \
    tools/item35-air-imageblock/vk_imageblock_cmp.c \
    -I"$VULKAN_HEADERS/include" \
    -L/Library/GPUBundles/nvmtl -lvulkan.1 \
    -Wl,-rpath,/Library/GPUBundles/nvmtl

VK_DRIVER_FILES=/Library/GPUBundles/nvmtl/radeon_icd.json \
    /tmp/vk_imageblock_cmp /tmp/item35.spv 72
```

The harness is compute-only: one 18x1x1 dispatch, one 576-byte storage buffer,
Wave32 required where `VK_EXT_subgroup_size_control` offers it, a 5 s fence
timeout and a 60 s alarm. It never loads or modifies the installed driver.

Verified result on macOS 26.7.2 / Radeon 780M (RADV PHOENIX, compute queue 1):

```
subgroup size control: yes; sizes 32..64; requiring Wave32: yes
compute pipeline compiled (local size 18x1x1, cell scale 2, width 36)
dispatch completed
result: 72/72 cells hold their own linear index
item35 gpu comparison: PASS
```

## Remaining sample classes

Two cached MPS Lanczos kernels (`011be9...`, `d67d5e...`, entry
`lanczosVerticalScale`) use a strided coordinate term that needs upstream
v3.4's `strided_term` / `max_value` / `loop_counter_max` analysis; this three-arm
patch does not fix them. Three `normalized integer fetch unsupported dimension`
modules also fail identically on upstream v3.4, so no upstream fix exists to
port yet.
