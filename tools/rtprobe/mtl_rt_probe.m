// SPDX-License-Identifier: MIT
/*
 * mtl_rt_probe — end-to-end Metal ray-tracing probe for the 780M (gfx1103).
 *
 * It is the Metal counterpart of tools/rtprobe/rtprobe.c: the same one-triangle
 * scene, the same ray grid and the same analytic reference (rtprobe_analytic.h)
 * are used, but every stage goes through Metal and the live NVMTL plugin:
 *
 *   MTLDevice (NVMTLDevice)
 *     -> MTLPrimitiveAccelerationStructureDescriptor  (BLAS, one triangle)
 *     -> MTLInstanceAccelerationStructureDescriptor   (TLAS, one instance)
 *     -> MTLAccelerationStructureCommandEncoder       (GPU builds)
 *     -> Metal compute kernel with metal::raytracing::intersector
 *     -> readback of hit mask, barycentrics and t, compared with the CPU.
 *
 * HARD SAFETY INTERLOCK: RDNA3 on this stack only runs compute at Wave32.
 * The probe refuses to create a pipeline or dispatch anything unless BOTH
 * RADV_PERFTEST contains the exact token cswave32 and
 * NVMTL_COMPUTE_WAVE_SIZE=32. There is no override. The five Phx health
 * counters are read before and after; a dirty start aborts and any increment
 * fails the run.
 *
 * This tool never installs, replaces or reloads a kext/bundle and never
 * touches EFI, AuxKC, NVRAM or WindowServer.
 *
 * Build: tools/rtprobe/build.sh (or the `make mtl-rtprobe` target)
 * Run:
 *   RADV_PERFTEST=cswave32 NVMTL_COMPUTE_WAVE_SIZE=32 \
 *     tools/rtprobe/mtl_rt_probe --size 64
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <libproc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>

#include "rtprobe_analytic.h"

static const char *kCounterNames[5] = {
    "debug.phx_hang_kills",
    "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults",
    "debug.phxfb_zc_faults",
    "debug.phx_pm_errors",
};

typedef struct {
    int available;
    long long v[5];
} health_t;

static health_t read_health(void)
{
    health_t h = {0, {0, 0, 0, 0, 0}};
    h.available = 1;
    for (int i = 0; i < 5; i++) {
        long long v = 0;
        size_t len = sizeof v;
        if (sysctlbyname(kCounterNames[i], &v, &len, NULL, 0) != 0) {
            h.available = 0;
            v = -1;
        }
        h.v[i] = v;
    }
    return h;
}

static void print_health(const char *when, const health_t *h)
{
    if (!h->available) {
        printf("phx health (%s): unavailable on this kernel\n", when);
        return;
    }
    printf("phx health (%s):", when);
    for (int i = 0; i < 5; i++)
        printf(" %s=%lld", kCounterNames[i], h->v[i]);
    printf("\n");
}

static pid_t window_server_pid(void)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0) return 0;
    struct kinfo_proc *kp = malloc(len);
    if (!kp) return 0;
    if (sysctl(mib, 4, kp, &len, NULL, 0) != 0) { free(kp); return 0; }
    const size_t n = len / sizeof *kp;
    pid_t found = 0;
    for (size_t i = 0; i < n; i++) {
        if (strcmp(kp[i].kp_proc.p_comm, "WindowServer") == 0) {
            found = kp[i].kp_proc.p_pid;
            break;
        }
    }
    free(kp);
    return found;
}

/* Exact-token search, the same rule the plugin uses for cswave32. */
static int has_token(const char *value, const char *token)
{
    if (!value) return 0;
    const size_t want = strlen(token);
    for (const char *p = value; *p;) {
        const char *q = strchr(p, ',');
        const size_t len = q ? (size_t)(q - p) : strlen(p);
        if (len == want && !memcmp(p, token, want)) return 1;
        if (!q) break;
        p = q + 1;
    }
    return 0;
}

static id<MTLDevice> nvmtl_device(void)
{
    for (id<MTLDevice> d in MTLCopyAllDevices())
        if ([NSStringFromClass([d class]) hasPrefix:@"NVMTL"]) return d;
    return MTLCreateSystemDefaultDevice();
}

static NSString *describe(NSError *e)
{
    if (!e) return @"(no error)";
    NSString *s = e.localizedDescription;
    return s.length ? s : @"(empty error)";
}

static uint8_t *read_shared(id<MTLBuffer> b, NSUInteger len)
{
    if (!b) return NULL;
    void *p = b.contents;
    if (!p) return NULL;
    uint8_t *out = malloc(len ? len : 1);
    if (!out) return NULL;
    memcpy(out, p, len);
    return out;
}

/* Commit and wait with a bound: a wedged GPU must not hang the probe forever.
 * Returns 1 on completion, 0 on timeout/error; `why` carries the reason. */
static int commit_wait(id<MTLCommandBuffer> cb, int seconds, NSString **why)
{
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        (void)done;
        dispatch_semaphore_signal(sem);
    }];
    [cb commit];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)seconds * NSEC_PER_SEC)) != 0) {
        *why = [NSString stringWithFormat:@"command buffer did not complete within %d s (GPU wedged?)", seconds];
        return 0;
    }
    if (cb.status != MTLCommandBufferStatusCompleted) {
        *why = [NSString stringWithFormat:@"command buffer status %lu: %@",
                (unsigned long)cb.status, describe(cb.error)];
        return 0;
    }
    return 1;
}

/* One kernel that mirrors rayquery.comp. `intersector<triangle_data, instancing>`
 * traverses the TLAS; the BLAS holds the single analytic triangle. */
static NSString *const kKernelSource =
    @"#include <metal_stdlib>\n"
     "#include <metal_raytracing>\n"
     "using namespace metal;\n"
     "using namespace raytracing;\n"
     "kernel void rtprobe_kernel(device float4 *out [[buffer(0)]],\n"
     "                           acceleration_structure<instancing> accel [[buffer(1)]],\n"
     "                           constant uint &width [[buffer(2)]],\n"
     "                           uint2 gid [[thread_position_in_grid]]) {\n"
     "    if (gid.x >= width || gid.y >= width) return;\n"
     "    float fx = (float(gid.x) + 0.5f) / float(width);\n"
     "    float fy = (float(gid.y) + 0.5f) / float(width);\n"
     "    float3 origin = float3(fx * 2.0f - 1.0f, fy * 2.0f - 1.0f, 1.0f);\n"
     "    ray r(origin, float3(0.0f, 0.0f, -1.0f), 0.001f, 100.0f);\n"
     "    intersector<triangle_data, instancing> isect;\n"
     "    isect.assume_geometry_type(geometry_type::triangle);\n"
     "    auto res = isect.intersect(r, accel);\n"
     "    float4 v = float4(0.0f);\n"
     "    if (res.type == intersection_type::triangle) {\n"
     "        float2 b = res.triangle_barycentric_coord;\n"
     "        v = float4(1.0f, b.x, b.y, res.distance);\n"
     "    }\n"
     "    out[gid.y * width + gid.x] = v;\n"
     "}\n";

typedef struct {
    id<MTLDevice> dev;
    id<MTLCommandQueue> queue;
    id<MTLAccelerationStructure> blas, tlas;
    id<MTLBuffer> blas_scratch, tlas_scratch, instances, constants;
} scene_t;

static int build_scene(scene_t *s, uint32_t n, NSString **why)
{
    const float verts[9] = {-0.5f, -0.5f, 0.0f, 0.5f, -0.5f, 0.0f, 0.0f, 0.5f, 0.0f};
    id<MTLBuffer> vb = [s->dev newBufferWithBytes:verts length:sizeof verts options:MTLResourceStorageModeShared];
    if (!vb) { *why = @"vertex buffer allocation failed"; return 1; }

    MTLAccelerationStructureTriangleGeometryDescriptor *g =
        [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    g.vertexBuffer = vb;
    g.vertexBufferOffset = 0;
    g.vertexStride = 3 * sizeof(float);
    g.vertexFormat = MTLAttributeFormatFloat3;
    g.triangleCount = 1;
    g.opaque = YES;

    MTLPrimitiveAccelerationStructureDescriptor *bd = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    bd.geometryDescriptors = @[g];

    MTLAccelerationStructureSizes bs = [s->dev accelerationStructureSizesWithDescriptor:bd];
    printf("BLAS: size %lu, scratch %lu, refit %lu\n",
           (unsigned long)bs.accelerationStructureSize,
           (unsigned long)bs.buildScratchBufferSize,
           (unsigned long)bs.refitScratchBufferSize);
    if (!bs.accelerationStructureSize || !bs.buildScratchBufferSize) {
        *why = @"device reported zero BLAS build sizes (no ray tracing on this device)";
        return 1;
    }
    s->blas = [s->dev newAccelerationStructureWithSize:bs.accelerationStructureSize];
    s->blas_scratch = [s->dev newBufferWithLength:bs.buildScratchBufferSize + 256
                                          options:MTLResourceStorageModePrivate];
    if (!s->blas || !s->blas_scratch) { *why = @"BLAS allocation failed"; return 1; }

    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> enc = [cb accelerationStructureCommandEncoder];
    if (!enc) { *why = @"no MTLAccelerationStructureCommandEncoder"; return 1; }
    [enc buildAccelerationStructure:s->blas descriptor:bd
                      scratchBuffer:s->blas_scratch scratchBufferOffset:0];
    [enc endEncoding];
    if (!commit_wait(cb, 20, why)) return 1;

    MTLAccelerationStructureInstanceDescriptor inst;
    memset(&inst, 0, sizeof inst);
    const float identity[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    memcpy(inst.transformationMatrix.columns, identity, sizeof identity);
    inst.options = MTLAccelerationStructureInstanceOptionDisableTriangleCulling |
                   MTLAccelerationStructureInstanceOptionOpaque;
    inst.mask = 0xFF;
    inst.intersectionFunctionTableOffset = 0;
    inst.accelerationStructureIndex = 0;

    s->instances = [s->dev newBufferWithBytes:&inst length:sizeof inst options:MTLResourceStorageModeShared];
    if (!s->instances) { *why = @"instance descriptor buffer allocation failed"; return 1; }

    MTLInstanceAccelerationStructureDescriptor *td = [MTLInstanceAccelerationStructureDescriptor descriptor];
    td.instanceDescriptorBuffer = s->instances;
    td.instanceDescriptorBufferOffset = 0;
    td.instanceDescriptorStride = sizeof inst;
    td.instanceCount = 1;
    td.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeDefault;
    td.instancedAccelerationStructures = @[s->blas];

    MTLAccelerationStructureSizes ts = [s->dev accelerationStructureSizesWithDescriptor:td];
    printf("TLAS: size %lu, scratch %lu, refit %lu\n",
           (unsigned long)ts.accelerationStructureSize,
           (unsigned long)ts.buildScratchBufferSize,
           (unsigned long)ts.refitScratchBufferSize);
    if (!ts.accelerationStructureSize || !ts.buildScratchBufferSize) {
        *why = @"device reported zero TLAS build sizes";
        return 1;
    }
    s->tlas = [s->dev newAccelerationStructureWithSize:ts.accelerationStructureSize];
    s->tlas_scratch = [s->dev newBufferWithLength:ts.buildScratchBufferSize + 256
                                          options:MTLResourceStorageModePrivate];
    if (!s->tlas || !s->tlas_scratch) { *why = @"TLAS allocation failed"; return 1; }

    cb = [s->queue commandBuffer];
    enc = [cb accelerationStructureCommandEncoder];
    if (!enc) { *why = @"no MTLAccelerationStructureCommandEncoder for TLAS"; return 1; }
    [enc buildAccelerationStructure:s->tlas descriptor:td
                      scratchBuffer:s->tlas_scratch scratchBufferOffset:0];
    [enc endEncoding];
    if (!commit_wait(cb, 20, why)) return 1;

    uint32_t width = n;
    s->constants = [s->dev newBufferWithBytes:&width length:sizeof width options:MTLResourceStorageModeShared];
    if (!s->constants) { *why = @"constant buffer allocation failed"; return 1; }
    return 0;
}

static int run_probe(scene_t *s, uint32_t n, uint8_t **pixels_out, size_t *bytes_out,
                     double *ms_out, NSString **why)
{
    const size_t bytes = (size_t)n * n * 4 * sizeof(float);
    id<MTLBuffer> out = [s->dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!out) { *why = @"result buffer allocation failed"; return 1; }

    NSError *err = nil;
    MTLCompileOptions *opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion3_0;
    id<MTLLibrary> lib = [s->dev newLibraryWithSource:kKernelSource options:opts error:&err];
    if (!lib) {
        *why = [NSString stringWithFormat:@"newLibraryWithSource failed (AIR->SPIR-V): %@", describe(err)];
        return 1;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:@"rtprobe_kernel"];
    if (!fn) { *why = @"rtprobe_kernel not found in the compiled library"; return 1; }

    err = nil;
    id<MTLComputePipelineState> pso = [s->dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        *why = [NSString stringWithFormat:@"newComputePipelineStateWithFunction failed: %@", describe(err)];
        return 1;
    }
    printf("compute pipeline: threadExecutionWidth %lu\n", (unsigned long)pso.threadExecutionWidth);

    id<MTLCommandBuffer> cb = [s->queue commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    if (!ce) { *why = @"no MTLComputeCommandEncoder"; return 1; }
    [ce setComputePipelineState:pso];
    [ce setBuffer:out offset:0 atIndex:0];
    [ce setAccelerationStructure:s->tlas atBufferIndex:1];
    [ce setBuffer:s->constants offset:0 atIndex:2];
    const NSUInteger tg = 8;
    [ce dispatchThreadgroups:MTLSizeMake(n / tg, n / tg, 1)
        threadsPerThreadgroup:MTLSizeMake(tg, tg, 1)];
    [ce endEncoding];

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC_RAW, &t0);
    const int ok = commit_wait(cb, 30, why);
    clock_gettime(CLOCK_MONOTONIC_RAW, &t1);
    *ms_out = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +
              (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    if (!ok) return 1;

    uint8_t *px = read_shared(out, bytes);
    if (!px) { *why = @"result buffer is not host-readable (storage mode)"; return 1; }
    *pixels_out = px;
    *bytes_out = bytes;
    return 0;
}

static int verify(uint32_t n, const uint8_t *bytes)
{
    const float k_v0[3] = {-0.5f, -0.5f, 0.0f};
    const float k_v1[3] = {0.5f, -0.5f, 0.0f};
    const float k_v2[3] = {0.0f, 0.5f, 0.0f};
    const float *px = (const float *)bytes;
    uint64_t expect_hits = 0, gpu_hits = 0, miss_mismatch = 0, bary_bad = 0, t_bad = 0;
    double max_bary_err = 0.0, max_t_err = 0.0;

    for (uint32_t y = 0; y < n; y++)
        for (uint32_t x = 0; x < n; x++) {
            const float fx = ((float)x + 0.5f) / (float)n;
            const float fy = ((float)y + 0.5f) / (float)n;
            const float o[3] = {fx * 2.0f - 1.0f, fy * 2.0f - 1.0f, 1.0f};
            const float d[3] = {0.0f, 0.0f, -1.0f};
            const rtprobe_hit want = rtprobe_ray_triangle(o, d, k_v0, k_v1, k_v2, 0.001f, 100.0f);
            const float *q = px + ((size_t)y * n + x) * 4;
            const int got = q[0] != 0.0f;
            expect_hits += (uint64_t)want.hit;
            gpu_hits += (uint64_t)got;
            if (want.hit != got) {
                if (miss_mismatch < 5)
                    fprintf(stderr, "mismatch at (%u,%u): analytic hit=%d gpu hit=%d\n", x, y, want.hit, got);
                miss_mismatch++;
                continue;
            }
            if (!got) continue;
            const double eu = fabs((double)q[1] - (double)want.u);
            const double ev = fabs((double)q[2] - (double)want.v);
            const double et = fabs((double)q[3] - (double)want.t);
            if (eu > max_bary_err) max_bary_err = eu;
            if (ev > max_bary_err) max_bary_err = ev;
            if (et > max_t_err) max_t_err = et;
            if (eu > 1e-4 || ev > 1e-4) bary_bad++;
            if (et > 1e-4) t_bad++;
        }

    printf("pixels: %u  analytic hits: %llu  gpu hits: %llu\n", n * n,
           (unsigned long long)expect_hits, (unsigned long long)gpu_hits);
    printf("hit/miss mismatches: %llu  barycentric bad: %llu  t bad: %llu\n",
           (unsigned long long)miss_mismatch, (unsigned long long)bary_bad,
           (unsigned long long)t_bad);
    printf("max barycentric error: %.3e  max t error: %.3e\n", max_bary_err, max_t_err);
    return (miss_mismatch == 0 && bary_bad == 0 && t_bad == 0 && expect_hits > 0) ? 0 : 1;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        uint32_t n = 64;
        int api_only = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--size") && i + 1 < argc) {
                long v = strtol(argv[++i], NULL, 10);
                if (v < 8 || v > 1024 || (v & (v - 1))) {
                    fprintf(stderr, "--size must be a power of two in [8, 1024]\n");
                    return 2;
                }
                n = (uint32_t)v;
            } else if (!strcmp(argv[i], "--api")) {
                api_only = 1;
            } else if (!strcmp(argv[i], "--help")) {
                printf("usage: mtl_rt_probe [--size N] [--api]\n");
                printf("  --size N  N x N rays (power of two, default 64)\n");
                printf("  --api     query the Metal device only; build and dispatch nothing\n");
                printf("Live dispatch requires RADV_PERFTEST=cswave32 and NVMTL_COMPUTE_WAVE_SIZE=32\n");
                return 0;
            } else {
                fprintf(stderr, "mtl_rt_probe: unknown argument %s\n", argv[i]);
                return 2;
            }
        }

        const health_t before = read_health();
        print_health("before", &before);
        const pid_t ws_before = window_server_pid();
        printf("WindowServer pid: %d\n", (int)ws_before);
        if (before.available) {
            for (int i = 0; i < 5; i++)
                if (before.v[i] != 0) {
                    fprintf(stderr, "mtl_rt_probe: REFUSED - %s is %lld before the run; the GPU is not clean\n",
                            kCounterNames[i], before.v[i]);
                    return 2;
                }
        }

        id<MTLDevice> dev = nvmtl_device();
        if (!dev) { fprintf(stderr, "mtl_rt_probe: no Metal device\n"); return 1; }
        printf("device: %s (class %s)\n", dev.name.UTF8String,
               NSStringFromClass([dev class]).UTF8String);
        printf("supportsRaytracing: %s\n", dev.supportsRaytracing ? "YES" : "NO");
        printf("supportsRaytracingFromRender: %s\n", dev.supportsRaytracingFromRender ? "YES" : "NO");
        printf("maxThreadsPerThreadgroup: %lu\n",
               (unsigned long)dev.maxThreadsPerThreadgroup.width);
        if (!dev.supportsRaytracing) {
            fprintf(stderr, "RESULT: FAIL (device reports no ray tracing)\n");
            return 1;
        }
        if (api_only) {
            printf("RESULT: API-ONLY (device query done; no acceleration structure built)\n");
            return 0;
        }

        const char *pt = getenv("RADV_PERFTEST");
        const char *ws = getenv("NVMTL_COMPUTE_WAVE_SIZE");
        if (!has_token(pt, "cswave32") || !ws || strcmp(ws, "32") != 0) {
            fprintf(stderr,
                    "mtl_rt_probe: REFUSED - Wave32 interlock not satisfied "
                    "(RADV_PERFTEST='%s' must contain cswave32, NVMTL_COMPUTE_WAVE_SIZE='%s' must be 32)\n",
                    pt ? pt : "(unset)", ws ? ws : "(unset)");
            return 2;
        }

        scene_t s = {};
        s.dev = dev;
        s.queue = [dev newCommandQueue];
        if (!s.queue) { fprintf(stderr, "mtl_rt_probe: no command queue\n"); return 1; }

        NSString *why = nil;
        int failed = 0;
        if (build_scene(&s, n, &why)) {
            fprintf(stderr, "mtl_rt_probe: scene build FAILED: %s\n", why.UTF8String);
            failed = 1;
        }
        if (!failed) {
            uint8_t *px = NULL;
            size_t bytes = 0;
            double ms = 0;
            if (run_probe(&s, n, &px, &bytes, &ms, &why)) {
                fprintf(stderr, "mtl_rt_probe: dispatch FAILED: %s\n", why.UTF8String);
                failed = 1;
            } else {
                printf("dispatch: %ux%u rays in %.3f ms\n", n, n, ms);
                failed = verify(n, px);
                free(px);
            }
        }

        const health_t after = read_health();
        print_health("after", &after);
        const pid_t ws_after = window_server_pid();
        printf("WindowServer pid after: %d\n", (int)ws_after);
        int dirty = 0;
        if (before.available && after.available) {
            for (int i = 0; i < 5; i++)
                if (after.v[i] > before.v[i]) {
                    fprintf(stderr, "mtl_rt_probe: %s increased %lld -> %lld\n",
                            kCounterNames[i], before.v[i], after.v[i]);
                    dirty = 1;
                }
        } else {
            printf("phx health: at least one counter is unavailable; increment check skipped\n");
        }
        if (dirty) failed = 1;
        if (ws_before && ws_after && ws_before != ws_after) {
            fprintf(stderr, "mtl_rt_probe: WindowServer pid changed %d -> %d\n", (int)ws_before, (int)ws_after);
            failed = 1;
        }

        printf("RESULT: %s\n", failed ? "FAIL" : "PASS (100% exact hit/miss, barycentrics within 1e-4, 0 phx faults)");
        return failed ? 1 : 0;
    }
}