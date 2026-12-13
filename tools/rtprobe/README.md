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