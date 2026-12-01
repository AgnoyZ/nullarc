// nnprobe: dispatch ONE kernel of a Metal library once, into buffers and textures it allocates and fills itself, and
// report what happened. For bringing Apple's neural-network kernels (MPSNeuralNetwork, Espresso) up on this GPU one
// kernel at a time (Phase B of docs/…-mps-nn): the plugin refuses those libraries for every other program.
//
//   nnprobe <metallib-path> <kernel-name> [--threads W H D] [--tg X Y Z] [--timeout-ms N] [--wave-check] [--live]
//
// Every argument of the kernel (by its reflection) is bound: buffers get a deterministic non-zero pattern, textures a
// non-zero pattern too, samplers a clamp-to-edge linear one. One threadgroup of --tg threads (default the kernel's
// declared threadgroup size, at most threadExecutionWidth in x) is dispatched, or --threads threads with a grid sized
// to cover exactly that many.
//
// --live is required to touch the GPU at all. Without it the tool only parses its arguments and exits, so it is
// harmless to run by accident. With it, nnprobe is the one program for which NVMTL_NN_PROBE=1 opens the refused
// libraries (NVMTLDevice.m, nvmtl_nn_library): both the variable and the program name are required.
//
// Printed: threadExecutionWidth, maxTotalThreadsPerThreadgroup, the threadgroup and grid used, command buffer status
// and error, elapsed ms, a sample and hash of every readable output, and debug.phx_hang_kills / debug.phx_faults
// before and after (any change means the kernel disturbed the GPU outside this command buffer).
// Exit status: 0 completed without error and without a kill or fault, 1 the kernel or device failed, 2 usage,
// 3 timed out, 4 completed but a hang kill or fault was counted.
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef struct { const char *lib, *kernel; uint32_t threads[3], tg[3]; int have_threads, have_tg; long timeout_ms; int wave_check, live; } args;

static void usage(FILE *f)
{
    fputs("usage: nnprobe <metallib-path> <kernel-name> [--threads W H D] [--tg X Y Z] [--timeout-ms N] [--wave-check] [--live]\n"
          "  --threads W H D    dispatch exactly this many threads (grid = ceil(W/tg.x) x ceil(H/tg.y) x ceil(D/tg.z))\n"
          "  --tg X Y Z         threads per threadgroup (default: the kernel's declared size)\n"
          "  --timeout-ms N     bounded wait for the command buffer, default 3000\n"
          "  --wave-check       print the pipeline's threadExecutionWidth against what the kernel was compiled for\n"
          "  --live             required to use the GPU; without it nnprobe parses its arguments and exits\n", f);
}

static int parse_u32(const char *s, uint32_t *v) { char *e; unsigned long n = strtoul(s, &e, 10); if (!*s || *e || n == 0 || n > 1u << 20) return 0; *v = (uint32_t)n; return 1; }

static int parse(int argc, char **argv, args *a)
{
    memset(a, 0, sizeof *a); a->timeout_ms = 3000;
    int i = 1, pos = 0;
    for (; i < argc; i++) {
        const char *s = argv[i];
        if (!strcmp(s, "--help") || !strcmp(s, "-h")) { usage(stdout); return -1; }
        else if (!strcmp(s, "--wave-check")) a->wave_check = 1;
        else if (!strcmp(s, "--live")) a->live = 1;
        else if (!strcmp(s, "--timeout-ms")) { if (i + 1 >= argc) { fprintf(stderr, "--timeout-ms needs a value\n"); return 0; } char *e; a->timeout_ms = strtol(argv[++i], &e, 10); if (*e || a->timeout_ms <= 0 || a->timeout_ms > 600000) { fprintf(stderr, "--timeout-ms must be 1..600000\n"); return 0; } }
        else if (!strcmp(s, "--threads") || !strcmp(s, "--tg")) {
            const int is_threads = s[2] == 't' && s[3] == 'h';
            if (i + 3 >= argc) { fprintf(stderr, "%s needs three values\n", s); return 0; }
            uint32_t v[3];
            for (int k = 0; k < 3; k++) if (!parse_u32(argv[++i], &v[k])) { fprintf(stderr, "%s values must be 1..%u\n", s, 1u << 20); return 0; }
            memcpy(is_threads ? a->threads : a->tg, v, sizeof v);
            if (is_threads) a->have_threads = 1; else a->have_tg = 1;
        }
        else if (s[0] == '-') { fprintf(stderr, "unknown option %s\n\n", s); usage(stderr); return 0; }
        else if (pos == 0) a->lib = s;
        else if (pos == 1) a->kernel = s;
        else { fprintf(stderr, "unexpected argument %s\n\n", s); usage(stderr); return 0; }
        if (s[0] != '-' && pos < 2) pos++;
    }
    if (pos != 2) {
        if (argc == 1) { usage(stdout); return -1; }
        fprintf(stderr, "a metallib path and a kernel name are required\n\n"); usage(stderr); return 0;
    }
    return 1;
}

static uint64_t sysctl_u64(const char *name)
{
    uint64_t v = 0; size_t n = sizeof v;
    return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : UINT64_MAX;
}

/* deterministic, non-zero, different in every byte: 0x80 + (i * 37) mod 128, so a kernel that writes nothing is
   distinguishable from one that writes zeros, and from one that reads its own output as input */
static void fill(volatile uint8_t *p, size_t n, uint32_t salt)
{
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(0x80u + ((i * 37u + salt * 11u) & 0x7fu));
}

static uint64_t fnv1a(const void *p, size_t n)
{
    const uint8_t *b = p; uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        args a; const int pa = parse(argc, argv, &a);
        if (pa <= 0) return pa < 0 ? 0 : 2;
        if (!a.live) {
            printf("arguments parsed (no GPU used; pass --live to dispatch):\n  library %s\n  kernel  %s\n", a.lib, a.kernel);
            if (a.have_tg) printf("  threadgroup %ux%ux%u\n", a.tg[0], a.tg[1], a.tg[2]);
            if (a.have_threads) printf("  threads %ux%ux%u\n", a.threads[0], a.threads[1], a.threads[2]);
            printf("  timeout %ld ms, wave check %s\n", a.timeout_ms, a.wave_check ? "on" : "off");
            return 0;
        }
        /* Everything that can be refused without a GPU is refused first: with a missing library or a renamed binary
           no Metal device is ever created, so a mistyped command cannot open the GPU. */
        if (access(a.lib, R_OK) != 0) { fprintf(stderr, "nnprobe: cannot read %s (checked before any GPU use)\n", a.lib); return 1; }
        if (strcmp(getprogname(), "nnprobe") != 0) {
            fprintf(stderr, "nnprobe: this binary is named \"%s\"; the plugin opens refused libraries only for a program named nnprobe (checked before any GPU use)\n", getprogname()); return 1;
        }
        /* -- --live: from here on the GPU is used. -- */
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "no Metal device\n"); return 1; }
        const uint64_t kills0 = sysctl_u64("debug.phx_hang_kills"), faults0 = sysctl_u64("debug.phx_faults");
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:a.lib]] error:&err];
        if (!lib) { fprintf(stderr, "library: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithUTF8String:a.kernel]];
        if (!fn) { fprintf(stderr, "kernel \"%s\" is not in %s\n", a.kernel, a.lib); return 1; }
        if (fn.functionType != MTLFunctionTypeKernel) { fprintf(stderr, "%s is a %s, not a kernel\n", a.kernel, fn.functionType == MTLFunctionTypeVertex ? "vertex function" : "fragment function"); return 1; }
        id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!ps) { fprintf(stderr, "pipeline: %s\n", err.localizedDescription.UTF8String); return 1; }
        /* reflection (macOS 26): the pipeline's bindings, each a typed MTLBinding sub-protocol */
        NSArray<id<MTLBinding>> *bindings = ps.reflection.bindings;
        if (!bindings) { fprintf(stderr, "this pipeline state reports no reflection (macOS 26 or newer is needed to enumerate the kernel's arguments)\n"); return 1; }

        /* the kernel's declared threadgroup size, unless --tg overrides it */
        MTLSize tg = a.have_tg ? MTLSizeMake(a.tg[0], a.tg[1], a.tg[2]) : ps.requiredThreadsPerThreadgroup;
        const NSUInteger maxt = ps.maxTotalThreadsPerThreadgroup, tew = ps.threadExecutionWidth;
        if (tg.width == 0 || tg.height == 0 || tg.depth == 0) { fprintf(stderr, "the kernel declares no fixed threadgroup size - pass --tg X Y Z\n"); return 1; }
        if (tg.width * tg.height * tg.depth > maxt) { fprintf(stderr, "threadgroup %lux%lux%lu exceeds maxTotalThreadsPerThreadgroup %lu\n", (unsigned long)tg.width, (unsigned long)tg.height, (unsigned long)tg.depth, (unsigned long)maxt); return 1; }
        MTLSize grid = a.have_threads
            ? MTLSizeMake((a.threads[0] + tg.width - 1) / tg.width, (a.threads[1] + tg.height - 1) / tg.height, (a.threads[2] + tg.depth - 1) / tg.depth)
            : MTLSizeMake(1, 1, 1);

        /* bind every argument the kernel declares */
        NSMutableArray<id<MTLBuffer>> *buffers = [NSMutableArray new];
        NSMutableArray<NSNumber *> *salts = [NSMutableArray new];     /* the fill salt of each buffer, in binding order */
        NSMutableArray<id<MTLTexture>> *textures = [NSMutableArray new];
        NSMutableArray<id<MTLBinding>> *args = [NSMutableArray new];   /* bindings this tool can bind, in order */
        for (id<MTLBinding> arg in bindings) {
            if (!arg.isUsed) continue;
            const uint32_t salt = (uint32_t)arg.index;
            if (arg.type == MTLBindingTypeBuffer) {
                id<MTLBufferBinding> bb = (id<MTLBufferBinding>)arg;
                const NSUInteger n = bb.bufferDataSize ? bb.bufferDataSize : 64 * 1024;
                id<MTLBuffer> b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
                if (!b) { fprintf(stderr, "buffer argument %lu (%s) of %lu bytes: allocation failed\n", (unsigned long)arg.index, arg.name.UTF8String, (unsigned long)n); return 1; }
                fill(b.contents, n, salt);
                [buffers addObject:b]; [salts addObject:@(salt)];
            } else if (arg.type == MTLBindingTypeTexture) {
                id<MTLTextureBinding> tb = (id<MTLTextureBinding>)arg;
                /* one texel is 4 bytes in both formats below; only plain 2D float textures are covered (a depth, cube or array texture is refused) */
                if (tb.textureType != MTLTextureType2D || tb.isDepthTexture) { fprintf(stderr, "texture argument %lu (%s): only 2D textures are supported\n", (unsigned long)arg.index, arg.name.UTF8String); return 1; }
                const MTLPixelFormat pf = (tb.textureDataType == MTLDataTypeFloat || tb.textureDataType == MTLDataTypeHalf) ? MTLPixelFormatR32Float : MTLPixelFormatRGBA8Unorm;
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:64 height:64 mipmapped:NO];
                td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; td.storageMode = MTLStorageModeShared;
                id<MTLTexture> t = [dev newTextureWithDescriptor:td];
                if (!t) { fprintf(stderr, "texture argument %lu (%s): allocation failed\n", (unsigned long)arg.index, arg.name.UTF8String); return 1; }
                const size_t bytesPerRow = 64 * 4;
                uint8_t *px = malloc(bytesPerRow * 64); fill(px, bytesPerRow * 64, salt);
                [t replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:px bytesPerRow:bytesPerRow];
                free(px);
                [textures addObject:t];
            } else if (arg.type == MTLBindingTypeThreadgroupMemory) {
                /* sized at dispatch time below */
            } else if (arg.type == MTLBindingTypeSampler) {
                /* the sampler is created below, one per sampler argument */
            } else {
                fprintf(stderr, "argument %lu (%s) is of a kind this tool cannot bind (type %lu)\n", (unsigned long)arg.index, arg.name.UTF8String, (unsigned long)arg.type); return 1;
            }
            [args addObject:arg];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> sampler = [dev newSamplerStateWithDescriptor:sd];
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:ps];
        NSUInteger nb = 0, ntex = 0;
        for (id<MTLBinding> arg in args) {
            if (arg.type == MTLBindingTypeBuffer) { [e setBuffer:buffers[nb] offset:0 atIndex:arg.index]; nb++; }
            else if (arg.type == MTLBindingTypeTexture) { [e setTexture:textures[ntex] atIndex:arg.index]; ntex++; }
            else if (arg.type == MTLBindingTypeSampler) [e setSamplerState:sampler atIndex:arg.index];
            else if (arg.type == MTLBindingTypeThreadgroupMemory) {
                id<MTLThreadgroupBinding> tgb = (id<MTLThreadgroupBinding>)arg;
                const NSUInteger len = tgb.threadgroupMemoryDataSize ? tgb.threadgroupMemoryDataSize : 16 * 1024;
                if (len > ps.staticThreadgroupMemoryLength) { fprintf(stderr, "threadgroup memory argument %lu needs %lu bytes, %lu are available\n", (unsigned long)arg.index, (unsigned long)len, (unsigned long)ps.staticThreadgroupMemoryLength); return 1; }
                [e setThreadgroupMemoryLength:len atIndex:arg.index];
            }
        }
        [e dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        [e endEncoding];
        printf("device %s\n  threadExecutionWidth %lu, maxTotalThreadsPerThreadgroup %lu\n", dev.name.UTF8String, (unsigned long)tew, (unsigned long)maxt);
        if (a.wave_check) printf("  wave check: the pipeline reports threadExecutionWidth %lu - this is what the kernel was compiled for; "
                                "ACO's actual wave size is not reported through Metal\n", (unsigned long)tew);
        const double t0 = CACurrentMediaTime();
        [cb commit];
        /* bounded wait: these kernels are the ones that hang this GPU, so the tool never blocks on them */
        while (cb.status < MTLCommandBufferStatusCompleted && (CACurrentMediaTime() - t0) * 1000.0 < (double)a.timeout_ms) usleep(2000);
        const double ms = (CACurrentMediaTime() - t0) * 1000.0;
        const int timed_out = cb.status < MTLCommandBufferStatusCompleted;
        const uint64_t kills1 = sysctl_u64("debug.phx_hang_kills"), faults1 = sysctl_u64("debug.phx_faults");
        MTLCommandBufferStatus st = cb.status;
        printf("  threadgroup %lux%lux%lu, grid %lux%lux%lu\n  status %ld (%s), error %s\n  elapsed %.3f ms\n",
               (unsigned long)tg.width, (unsigned long)tg.height, (unsigned long)tg.depth, (unsigned long)grid.width, (unsigned long)grid.height, (unsigned long)grid.depth,
               (long)st, st == MTLCommandBufferStatusCompleted ? "completed" : st == MTLCommandBufferStatusError ? "error" : st == MTLCommandBufferStatusScheduled ? "scheduled" : "not completed",
               cb.error ? cb.error.localizedDescription.UTF8String : "none", ms);
        if (timed_out) printf("  TIMED OUT after %ld ms - the command buffer did not complete; the GPU may be hung\n", a.timeout_ms);
        for (NSUInteger i = 0; i < buffers.count; i++) {
            const uint8_t *p = buffers[i].contents; const NSUInteger n = buffers[i].length;
            const uint32_t salt = salts[i].unsignedIntValue;
            uint64_t changed = 0;
            for (NSUInteger k = 0; k < n; k++) if (p[k] != (uint8_t)(0x80u + ((k * 37u + salt * 11u) & 0x7fu))) changed++;
            printf("  buffer %lu: %lu bytes, %llu byte(s) differ from the fill pattern, hash %016llx, first 16:", (unsigned long)i, (unsigned long)n,
                   (unsigned long long)changed, (unsigned long long)fnv1a(p, n));
            for (NSUInteger k = 0; k < 16 && k < n; k++) printf(" %02x", p[k]);
            printf("\n");
        }
        const int killed = (kills1 != UINT64_MAX && kills0 != UINT64_MAX && kills1 > kills0) || (faults1 != UINT64_MAX && faults0 != UINT64_MAX && faults1 > faults0);
        printf("  debug.phx_hang_kills %llu -> %llu, debug.phx_faults %llu -> %llu\n", (unsigned long long)kills0, (unsigned long long)kills1, (unsigned long long)faults0, (unsigned long long)faults1);
        return killed ? 4 : timed_out ? 3 : st == MTLCommandBufferStatusCompleted ? 0 : 1;
    }
}
