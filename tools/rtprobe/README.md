# rtprobe — RDNA3 hardware ray tracing probe (780M)

`rtprobe` proves whether the live RADV Darwin stack traverses a real BVH in
hardware. It builds a BLAS (one triangle) and a TLAS (one instance) with
`VK_KHR_acceleration_structure`, dispatches an N×N `VK_KHR_ray_query` grid from
a compute shader, reads the hit/miss flag, barycentrics and `t` back, and
compares all N² pixels with an analytic ray/triangle intersection on the CPU.

```sh
tools/rtprobe/build.sh
RADV_PERFTEST=cswave32 \
VK_ICD_FILENAMES=/Library/GPUBundles/nvmtl/radeon_icd.json \
  tools/rtprobe/rtprobe --size 128
```

The probe refuses to run unless `RADV_PERFTEST` contains `cswave32`
(`RTPROBE_ALLOW_UNPINNED=1` overrides this for an explicit experiment). It never
loads the NVMTL plugin and never touches the kext, EFI or the GPU firmware.

`RESULT: PASS` requires every pixel's hit/miss to match exactly and every
barycentric/`t` value to agree within `1e-4`. The CPU reference lives in
`rtprobe_analytic.h`; `tests/test_rtprobe_analytic.c` exercises it offline with
ASan/UBSan.

## Metal end-to-end probe (`mtl_rt_probe`)

`build.sh` also builds `mtl_rt_probe`, the same scene through the live NVMTL
plugin: a one-triangle BLAS + one-instance TLAS built with
`MTLAccelerationStructureCommandEncoder`, then a
`metal::raytracing::intersector<triangle_data, instancing>` compute kernel and
the same CPU comparison.

```sh
RADV_PERFTEST=cswave32 NVMTL_COMPUTE_WAVE_SIZE=32 \
  tools/rtprobe/mtl_rt_probe --size 64
```

The Wave32 interlock is mandatory (no override). On the v0.4.0 stack the probe
builds both acceleration structures and creates a Wave32 pipeline, but every
ray misses: the translator emits a `UniformConstant` acceleration-structure
descriptor at set 0 binding 1 while `NVMTLDriver` declares that binding as a
storage buffer and `setAccelerationStructure:atBufferIndex:` binds the backing
buffer. The invalid traversal also raised `debug.phx_hang_kills`. The full
evidence and the plugin-side fix outline are in
`docs/ITEM70-RT-VA-AI-MATRIX.md`; do not repeat Metal ray-query dispatch on the
current stack without the descriptor fix.

`mtl_rt_probe --api` performs only the device query (no acceleration structure,
no dispatch). `make test-mtl-rtprobe-assets` checks the source and build wiring
offline.