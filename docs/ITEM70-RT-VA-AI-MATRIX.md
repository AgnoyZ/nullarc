# Item #70 — Metal RT, vertex amplification and Wave32 AI matrix (Stage 1)

Status: **offline + live-probe stage complete; the live Metal RT probe exercised
the 780M and failed at the plugin descriptor boundary, and it raised
`debug.phx_hang_kills` from 0 to 1.** All further live GPU work in this session
was aborted under the Wave32/fault-counter safety rule. Nothing was installed,
replaced or loaded; no kext, EFI, AuxKC, NVRAM, WindowServer or live bundle was
touched.

## Environment

| Item | Value |
|---|---|
| OS | macOS 26.7.2 (`25G332`), Darwin 25.6.0 x86_64 |
| GPU | AMD Radeon 780M, `gfx1103`, 4 GiB UMA |
| Live kext | `org.drip.PhxBringup` 1.0.0, UUID `D5FDA1EF-DB5E-325D-BD8F-1011F3675485`, build 36 / stage V2 |
| Live accel | `com.luuumi.PhxAccel` 0.3, UUID `96594E77-4593-3299-862E-FE6DF3455F6F` |
| Live Metal plugin | `/System/.../PhxGPU/NVMTLDriver.bundle` (via `/Library/GPUBundles/NVMTLDriver.bundle`) |
| Translator | `libnvmtl_translate.dylib`, SHA-256 `adee7bf5…3b92e50a2` (14.4 MiB) |
| WindowServer | PID 204 before, during and after every probe |
| Clean baseline | all five Phx counters 0 before the first GPU experiment |
| Dirty after | `debug.phx_hang_kills = 1`; the other four stayed 0 |

The live translator is the deployed one; the worktree's `src/nmplugin/` was
only compiled offline (`src/nmplugin/build.sh`, 334 pre-existing warnings) and
never installed.

## Part A — Metal ray tracing end to end

### Tool

`tools/rtprobe/mtl_rt_probe.m` (built by `tools/rtprobe/build.sh`, `make
mtl-rtprobe`) is the Metal counterpart of the Vulkan `rtprobe.c`. It uses the
same one-triangle scene, the same 64×64 ray grid and the same
`tools/rtprobe/rtprobe_analytic.h` reference:

1. creates the NVMTL device and checks `supportsRaytracing` /
   `supportsRaytracingFromRender`;
2. builds a one-triangle BLAS (`MTLPrimitiveAccelerationStructureDescriptor`)
   and a one-instance TLAS (`MTLInstanceAccelerationStructureDescriptor`) with
   `MTLAccelerationStructureCommandEncoder`;
3. compiles a Metal compute kernel using
   `metal::raytracing::intersector<triangle_data, instancing>` and
   `acceleration_structure<instancing>` (the ray-query equivalent);
4. dispatches with `RADV_PERFTEST=cswave32` + `NVMTL_COMPUTE_WAVE_SIZE=32`,
   reads back hit mask, barycentrics and `t`, and compares every pixel with the
   CPU reference.

The probe refuses to dispatch unless both Wave32 variables are set, refuses to
start on a dirty Phx counter, and fails if any counter increments or if the
WindowServer PID changes.

### Live result (first and only GPU experiment)

```sh
RADV_PERFTEST=cswave32 NVMTL_COMPUTE_WAVE_SIZE=32 \
  build/tests/mtl_rt_probe --size 64
```

```
phx health (before): hang_kills=0 soft_resets=0 uma_vram_faults=0 zc_faults=0 pm_errors=0
WindowServer pid: 204
device: AMD Phoenix captured profile (RADV PHOENIX) (class NVMTLDevice)
supportsRaytracing: YES
supportsRaytracingFromRender: YES
maxThreadsPerThreadgroup: 1024
BLAS: size 384, scratch 504, refit 504
TLAS: size 448, scratch 536, refit 536
compute pipeline: threadExecutionWidth 32
dispatch: 64x64 rays in 3027.289 ms
pixels: 4096  analytic hits: 512  gpu hits: 0
hit/miss mismatches: 512  barycentric bad: 0  t bad: 0
phx health (after, in-process): hang_kills=0 soft_resets=0 uma_vram_faults=0 zc_faults=0 pm_errors=0
WindowServer pid after: 204
RESULT: FAIL
```

A later process start saw `debug.phx_hang_kills = 1`. The 3.0 s dispatch for a
4096-ray triangle, followed by the watchdog kill after the process had already
printed its post-check, is a hung traversal, not a slow dispatch. The display
stayed up (WindowServer 204 unchanged), and no other counter moved.

### Root cause (plugin side, not the translator)

The translator emits valid `SPV_KHR_ray_query`. The cached SPIR-V for the probe
kernel (`~/Library/Caches/nvmtl/spvcache/<sha>.kernel…spv`) contains:

```
%38 = OpTypeAccelerationStructureKHR
%_ptr_UniformConstant_38 = OpTypePointer UniformConstant %38
%40 = OpVariable %_ptr_UniformConstant_38 UniformConstant
...
OpDecorate %40 DescriptorSet 0
OpDecorate %40 Binding 1
...
%68 = OpLoad %38 %40
OpRayQueryInitializeKHR %62 %68 %96 …
```

The plugin side cannot satisfy that binding:

* `src/nmplugin/nvmtl_vk.c:2688` `binding_type()` returns only storage buffer,
  uniform buffer, sampled image, sampler and storage image. There is **no**
  `VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR` anywhere in `nvmtl_vk.c`.
* The fixed set layout (`g_setLayout`, `nvmtl_vk.c:2739`) therefore declares
  binding 1 as `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`, while the shader reads it as
  a `UniformConstant` acceleration structure.
* `src/nmplugin/NVMTLObjects.m:4549`
  `setAccelerationStructure:atBufferIndex:` only calls
  `setBuffer:offset:atIndex:`, i.e. binds the AS backing `VkBuffer`, not the
  `VkAccelerationStructureKHR` handle.

A storage-buffer descriptor read as an acceleration-structure handle is an
invalid traversal input: the shader sees no hits, and the invalid handle is the
most plausible cause of the watchdog kill.

### Verdict

`supportsRaytracing` is honest about Vulkan availability, and BLAS/TLAS builds
work, but **Metal ray-query dispatch is not usable on this stack**. The failure
is in the open `src/nmplugin/` descriptor model, not in the closed
`libnvmtl_translate.dylib`. It is not a one-line fix: the global binding table
and set layout must gain a per-pipeline acceleration-structure descriptor
(mutable descriptor or a per-pipeline layout) plus an AS slot kind and an AS
descriptor write, and the change must be live-verified. That verification is
forbidden in this session by the now-dirty hang counter, so no speculative
change was landed.

Minimal reproducer: `tools/rtprobe/mtl_rt_probe.m`. The Vulkan-side
`tools/rtprobe/rtprobe.c` still passes and is unaffected.

## Part B — Vertex amplification `count=2`

### Translator evidence (read-only)

A vertex shader with `[[amplification_id]]` and `[[amplification_count]]`
compiles through the live translator, but the translated SPIR-V **drops the
builtins and substitutes constants**:

```
%ushort_0 = OpConstant %ushort 0
%ushort_1 = OpConstant %ushort 1
...
OpConvertUToF %float %ushort_0      ; amplification_id  -> 0
OpConvertUToF %float %ushort_1      ; amplification_count -> 1
```

The entry point declares only `%gl_VertexIndex` and `%gl_Position`; there is no
`BuiltIn ViewIndex`, and the SPIR-V does not use `SPV_KHR_multiview` for it.
The AIR still carries `air.amplification_id` / `air.amplification_count`, so the
information is present at the AIR boundary and discarded by the translator's
lowering. This reconfirms the boundary recorded in
`src/nmplugin/nvmtl_vertex_amplification.h`: enabling multiview would draw both
views with identical geometry.

### Plugin evidence

* `src/nmplugin/NVMTLDevice.m:1860` refuses any
  `maxVertexAmplificationCount > 1` pipeline with a readable error.
* `setVertexAmplificationCount:viewMappings:` has no implementation; it falls
  through the forwarding net as a no-op (`nvmtl_vk.c:1466` notes it is
  "forwarded, not implemented").
* `nvmtl_vk.c:1468` keeps `vertex_amplification_carried = 0`, so
  `supportsVertexAmplificationCount:2` stays NO. The live device confirmed
  `supportsVertexAmplificationCount2=0`.

### Conclusion

`count=2` is blocked in the closed translator, not in `src/nmplugin/`. There is
no clean open-side staging that keeps the selector NO: carrying view mappings
without a `ViewIndex` lowering would produce two identical views. Keep the
current conservative answer; do not wire the encoder until the translator emits
`ViewIndex` (or `SPV_KHR_multiview` view masks) for `[[amplification_id]]`.

## Part C — Wave32 local AI matrix

### Runtime inventory (read-only, this host)

`ollama`, `llama-cli`, `llama-bench`, `mlx_lm.generate` are absent; the Python
environment has no `mlx`, `coremltools`, `torch` or `numpy`. The only local
inference evidence is the earlier item #51 acceptance report
(`~/phx-live-evidence/item51-local-ai/LIVE-780M-LOCAL-AI-ACCEPTANCE.md`) and
the RADV Vulkan wrapper `tools/ai/nullarc-ai.sh`. No package was installed and
no model was downloaded.

### Wave32 audit

* `tools/ai/phx_vk_audit.c` still compiles offline (glslang + Vulkan headers +
  the live loader) and exits 0 only on a 32-lane split. **Its live run was not
  repeated in this session**: `debug.phx_hang_kills` was 1 after the RT probe,
  and the safety rule forbids another GPU test from a dirty baseline. The
  previously recorded live acceptance (2026-12-14) is Wave32 (max lane 31,
  `gl_NumSubgroups = 2`).
* New `tools/ai/phx_mtl_audit.m` (`make phx-mtl-audit`) is the Metal-side,
  bounded companion:
  * `--api` (no pipeline, no GPU work) was run live:
    `supportsRaytracing=1`, `supportsVertexAmplificationCount2=0`,
    `maxThreadsPerThreadgroup=1024`, counters unchanged at `1 0 0 0 0`.
  * `--wave` dispatches one 64-lane workgroup and reads
    `[[thread_index_in_simdgroup]]`; the translator lowers it to SPIR-V
    `SubgroupLocalInvocationId` (verified in the cached SPIR-V), so a maximum
    lane of 31 proves Wave32 and 63 proves Wave64. Do **not** trust
    `threads_per_simdgroup`: the translator hardcodes it to `uint_32` and
    computes `simdgroup_index = local_index >> 5`.
  * `--mps` runs a 16×16 float `MPSMatrixMultiplication` and compares it with
    the CPU.
  * Both modes refuse to start unless `RADV_PERFTEST` contains `cswave32`,
    `NVMTL_COMPUTE_WAVE_SIZE=32` and all five counters are zero. They were
    implemented and built but **not executed live** in this session because the
    baseline is dirty.

### Verified-safe and blocked paths on the 780M (v0.4.0 strict AMFI)

| Path | State | Condition |
|---|---|---|
| RADV Vulkan compute / llama.cpp | verified safe (item #51; Wave32) | `RADV_PERFTEST=cswave32`, `NVMTL_COMPUTE_WAVE_SIZE=32`, clean counters |
| Generic Metal compute kernels | safe when wave-pinned | both Wave32 variables; clean counters |
| `MPSMatrixMultiplication` (16×16 probe) | implemented, live run pending clean baseline | Wave32 interlock; bounded size |
| `MPSNeuralNetwork` / Espresso (depthwiseConv_3x3 etc.) | blocked by default | only with `NVMTL_ALLOW_NN=<exact process>` **and** `NVMTL_COMPUTE_WAVE_SIZE=32`; kernels remain translation-dependent and unverified |
| CoreML / MPSGraph GPU path | unverified | CoreML may run out-of-process; the plugin's NN gate is keyed on the process name |
| Metal ray query | **unsafe on this stack** | plugin has no AS descriptor support; probe caused a hang kill |
| `[[amplification_id]]` / count 2 | blocked | translator substitutes constants; no `ViewIndex` |

`NVMTL_ALLOW_NN` candidates: only short-lived, bounded, exact-named helper
processes whose Metal work is a single known MPS/NeuralNetwork kernel, with both
Wave32 variables in the environment. The live `nvrm610.conf` currently names
`Preview,qlmanage,QuickLookUIService`; do not enable `1`, `all`, `*`, or an
interactive/always-on process.

## Offline checks (all green)

```sh
make test-mtl-rtprobe-assets          # test_mtl_rtprobe_assets: OK
make test-rtprobe-analytic            # test_rtprobe_analytic: OK
make test-rtprobe-assets              # test_rtprobe_assets: OK
make test-nmplugin-vertex-amplification  # OK
make test-nmplugin-metal-capabilities    # 87/87 checks passed
make test-ai                          # OK
make test-phx-mtl-audit-assets        # test_phx_mtl_audit_assets: OK
make mtl-rtprobe                      # compiles tools/rtprobe/mtl_rt_probe.m
make phx-mtl-audit                    # compiles tools/ai/phx_mtl_audit.m
OUT=… sh src/nmplugin/build.sh        # plugin bundle builds offline
```

## Remaining work (owner-gated)

1. Reboot (or otherwise return the five Phx counters to 0) before any further
   GPU experiment; this session must not run more work from a dirty baseline.
2. Add acceleration-structure descriptors to the plugin (per-pipeline layout or
   mutable descriptor plus an AS slot kind and `VkWriteDescriptorSetAccelerationStructureKHR`),
   rebuild, and only then retry `mtl_rt_probe`.
3. Re-run the live `phx_vk_audit` and `phx_mtl_audit --wave --mps` after a clean
   baseline.
4. Vertex amplification stays NO until the translator lowers
   `[[amplification_id]]` to `ViewIndex`.