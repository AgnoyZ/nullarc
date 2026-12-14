# NullArc local AI — 780M RADV Vulkan inference wrapper

Safety-interlocked launcher and reproducible benchmark harness for local LLM
inference on the AMD Radeon 780M (`gfx1103`, RDNA3) macOS bring-up stack.

The 780M bring-up executes compute correctly only at **Wave32**. Apple's
Metal/CoreML/MPSNeuralNetwork path uses 32-lane simdgroup barriers that hard-lock
this RDNA3 part under Wave64, so this tool deliberately stays on **RADV Vulkan**
and refuses to start unless the runtime Wave32 interlock is proven.

## What the wrapper enforces

`tools/ai/nullarc-ai.sh` refuses to launch any inference process unless all of
the following hold:

| Interlock | Behaviour |
| --- | --- |
| `RADV_PERFTEST` | Injects `cswave32` only when the caller left it unset. A set-but-empty value, a value without `cswave32`, or any `cswave64`/`wave64` request is rejected. |
| `NVMTL_COMPUTE_WAVE_SIZE` | Injects `32` when unset; any other value is rejected. |
| `NVMTL_ALLOW_NN` | Rejects scalar enablement (`1`, `all`, `*`, `yes`, …) and any allow-list naming the inference process. Scoped Metal-only lists pass with a warning. |
| Vulkan ICD | Forces `VK_ICD_FILENAMES` and `VK_DRIVER_FILES` to a readable RADV `*vulkan_radeon*` ICD. MoltenVK, SwiftShader and lavapipe are rejected; there is no silent fallback. |
| Runtime wave width | Runs `phx_vk_audit`, which dispatches a 64-invocation compute shader and proves the effective split. Wave64 exits non-zero. |
| Phx health counters | Requires `debug.phx_hang_kills`, `debug.phx_soft_resets`, `debug.phx_uma_vram_faults`, `debug.phxfb_zc_faults` and `debug.phx_pm_errors` to be clean before the run, and fails the run if any counter increases. |
| UMA/GTT budget | Caps the weight estimate + 256 MiB reserve at `--max-gpu-mb` (default 1800 MiB, under the live 2048 MiB GTT cap) and validates `--ngl`. |

Why a runtime probe is required: RADV Darwin reports `subgroupSize = 64` as the
physical maximum even when `RADV_PERFTEST=cswave32` is active. The physical
property alone cannot distinguish Wave32 from Wave64. The audit shader records
`gl_SubgroupID` / `gl_SubgroupInvocationID` for a 64-lane workgroup:

| `RADV_PERFTEST` | effective wave | max subgroup id | max lane | `gl_NumSubgroups` |
| --- | ---: | ---: | ---: | ---: |
| `cswave32` | **32** | 1 | 31 | 2 |
| *(unset)* | 64 | 0 | 63 | 1 |

## Prerequisites

* The live Build34 stack: `org.drip.PhxBringup` with
  `debug.phx_uma_vram = 2` (4 GiB UMA carve-out, 2048 MiB GTT cap) and the
  RADV Darwin ICD at `/Library/GPUBundles/nvmtl/radeon_icd.json`.
* `llama.cpp` built with the Vulkan backend. Keep the build outside the repo:

  ```sh
  mkdir -p /tmp/nullarc-ai-build && cd /tmp/nullarc-ai-build
  git clone --depth 1 https://github.com/ggml-org/llama.cpp.git
  cmake -S llama.cpp -B llama.cpp/build-vulkan \
    -DCMAKE_BUILD_TYPE=Release -DGGML_VULKAN=ON -DGGML_METAL=OFF \
    -DLLAMA_CURL=OFF -DGGML_CCACHE=OFF \
    -DVulkan_INCLUDE_DIR="$HOME/gpu/Vulkan-Headers/include" \
    -DVulkan_GLSLC_EXECUTABLE="$(command -v glslc)" \
    -DSPIRV-Headers_DIR=/opt/local/share/cmake/SPIRV-Headers
  cmake --build llama.cpp/build-vulkan -j 16 --target llama-cli llama-bench
  ```

  On macOS, build the default shared-library configuration (`BUILD_SHARED_LIBS=ON`).
  A fully static build can drop the Vulkan backend registration, and
  `GGML_BACKEND_DL=ON` plugin builds were not reliable with the RADV Darwin
  loader in this environment; the shared non-DL build enumerates `Vulkan0`
  for both `llama-cli` and `llama-bench`.

* `glslangValidator` (or set `NULLARC_AI_AUDIT_BIN` to a prebuilt audit tool),
  `clang`, and `python3`. Vulkan headers default to
  `$HOME/gpu/Vulkan-Headers/include`.

## Usage

```sh
# Static + live checks, device audit, and Wave32 proof (no inference).
tools/ai/nullarc-ai.sh preflight

# Print the resolved environment and exact command without touching the GPU.
tools/ai/nullarc-ai.sh run --model /path/model.gguf --dry-run

# Deterministic single-prompt inference (seed 42, temp 0) with pre/post checks.
tools/ai/nullarc-ai.sh run --model /path/model.gguf -n 64

# Vulkan GPU benchmark plus CPU (-ngl 0) baseline, JSON + markdown report.
tools/ai/nullarc-ai.sh bench --model /path/model.gguf

# Device identity, heaps, queues, subgroup properties, effective wave width.
tools/ai/nullarc-ai.sh audit
```

Useful options: `--ngl N`, `--ctx-size N`, `--max-gpu-mb N`, `--threads N`,
`--seed N`, `--temp N`, `-n N`, `--prompt TEXT`, `--report-dir DIR`,
`--no-cpu-baseline`, `--interactive` (omit `-st`), `--quiet`.

Point the wrapper at a local llama.cpp build with:

```sh
export NULLARC_AI_LLAMA_CLI=/tmp/nullarc-ai-build/llama.cpp/build-vulkan/bin/llama-cli
export NULLARC_AI_LLAMA_BENCH=/tmp/nullarc-ai-build/llama.cpp/build-vulkan/bin/llama-bench
```

Reports are written under `build/ai/runs/<UTC>/` unless `--report-dir` is given.
`build/` is ignored, so benchmark logs and model metadata never enter git.

## Bounded Metal / MPS sanity probe (`phx_mtl_audit`)

`tools/ai/phx_mtl_audit.m` is the opt-in Metal-side companion to `phx_vk_audit`.
It never runs as part of `make test` and it refuses to dispatch unless the same
Wave32 interlock holds (`RADV_PERFTEST` contains `cswave32` **and**
`NVMTL_COMPUTE_WAVE_SIZE=32`) and all five Phx health counters are zero.

```sh
make phx-mtl-audit
# device identity only, no pipeline and no GPU work:
build/ai/phx_mtl_audit --api

# bounded GPU checks, only after the interlock and a clean counter baseline:
RADV_PERFTEST=cswave32 NVMTL_COMPUTE_WAVE_SIZE=32 \
  build/ai/phx_mtl_audit --wave --mps
```

`--wave` dispatches one 64-lane workgroup and reads
`[[thread_index_in_simdgroup]]`. The translator lowers that to SPIR-V
`SubgroupLocalInvocationId`, so the observed maximum lane is the driver's real
value: 31 means Wave32 (two subgroups), 63 means Wave64 (STOP). `--mps` runs a
16x16 `MPSMatrixMultiplication` and compares the readback with the CPU.
Neither mode implies that Apple NN/CoreML kernels are safe; see
`docs/ITEM70-RT-VA-AI-MATRIX.md` for the audited boundaries.

## Offline tests

```sh
make test-ai
# or
python3 -m unittest discover -s tests/ai -p 'test_*.py' -v
```

The suite is GPU-free and drives the wrapper with fake ICD/sysctl/audit/llama
binaries. It covers Wave32 enforcement, empty/`nogtt`/`cswave64` overrides,
non-32 `NVMTL_COMPUTE_WAVE_SIZE`, unguarded `NVMTL_ALLOW_NN`, MoltenVK /
SwiftShader / missing / non-radeon ICDs, dirty and post-run-increment health
counters, missing sysctl fail-closed behaviour, dry-run command generation,
VRAM/GPU-layer caps, and llama-bench JSON/markdown parsing.

## Live acceptance (2026-12-14)

Verified on macOS 26.7.2 (`25G332`), AMD Radeon 780M, RADV
`Mesa 26.3.0-devel`, llama.cpp `5dbb191`:

* `vkprobe` compute: 256/256 results correct, fence signalled.
* Runtime audit: `driver=radv`, `effective_wave_size=32` (max lane 31).
* SmolLM2-135M-Instruct Q4_K_M (98.9 MiB): GPU pp 4749.5 t/s, tg 162.8 t/s
  vs CPU pp 715.1 t/s, tg 103.6 t/s (6.64x / 1.57x).
* SmolLM2-360M-Instruct Q4_K_M (256.4 MiB): GPU pp 3186.0 t/s, tg 127.3 t/s
  vs CPU pp 219.2 t/s, tg 71.2 t/s (14.53x / 1.79x).
* Greedy `--seed 42 --temp 0` output is byte-identical between `-ngl 99` and
  `-ngl 0`: “The capital of France is Paris.”
* All five Phx counters remained 0 before and after; WindowServer PID 204
  unchanged.

The full evidence report lives outside the repo at
`/Users/zhazhatao/phx-live-evidence/item51-local-ai/LIVE-780M-LOCAL-AI-ACCEPTANCE.md`.

## Known non-fatal driver message

At model load, RADV may print several `radv/amdgpu: Failed to allocate a buffer`
lines as it probes a direct VRAM route and then falls back to the GTT/UMA path.
Inference completes correctly and no Phx fault counter changes. This is a
driver allocation-policy fallback, not a GPU hang; the wrapper still treats any
counter increase as a hard failure.

## Scope and safety

This tool never installs, replaces, or reloads kexts, never touches EFI/AuxKC,
`PhxBringup`, `PhxAccel` or `NVMTLDriver.bundle`, and never invokes
Metal/CoreML/MPSNeuralNetwork inference. It only launches RADV Vulkan compute
after the interlocks above pass.