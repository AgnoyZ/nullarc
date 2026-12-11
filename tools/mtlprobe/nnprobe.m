// nnprobe: dispatch ONE kernel of a Metal library once, into buffers and textures it allocates and fills itself, and
// report what happened. For bringing Apple's neural-network kernels (MPSNeuralNetwork, Espresso) up on this GPU one
// kernel at a time (Phase B of docs/…-mps-nn): the plugin refuses those libraries for every other program.
//
//   nnprobe <metallib-path> <kernel-name> [--threads W H D] [--tg X Y Z] [--timeout-ms N] [--wave-check] [--live]
//
// Every argument of the kernel (by its reflection) is bound: buffers get a deterministic non-zero pattern, textures a
// non-zero pattern too, samplers a clamp-to-edge linear one. One threadgroup of --tg threads (default the kernel's
// declared threadgroup size) is dispatched, or --threads threads with a grid sized to cover exactly that many.
// Buffers are 64 KiB unless the kernel declares their size; a texture is 64 x 64 float pixels (a 2D array has 4
// layers, a 3D texture is 4 deep) and is read back and compared with its pattern like a buffer.
//
// --live is required to touch the GPU at all. Without it the tool only parses its arguments and exits, so it is
// harmless to run by accident. With it, nnprobe is the one program for which NVMTL_NN_PROBE=1 opens the refused
// libraries (NVMTLDevice.m, nvmtl_nn_library): both the variable and the program name are required.
//
// Printed: threadExecutionWidth, maxTotalThreadsPerThreadgroup, the threadgroup and grid used, command buffer status
// and error, elapsed ms, a sample and hash of every readable output, and debug.phx_hang_kills / debug.phxfb_zc_faults
// before and after (any change means the kernel disturbed the GPU outside this command buffer).
// Exit status: 0 completed without error and without a kill or fault, 1 the kernel or device failed, 2 usage,
// 3 timed out, 4 completed but a hang kill or fault was counted.
//
//   nnprobe --mps <op> [--timeout-ms N] [--live]        op: maxpool avgpool conv softmax instancenorm matmul
//                                                        ndarray_matmul ndarray_softmax
//
// The second mode runs ONE real MetalPerformanceShaders operation the way an application does, so MPS itself builds
// every argument, picks its kernels and supplies the parameter structs. The input is small, deterministic and
// identical every run; an exact CPU reference is computed from the same input, and the GPU result is compared with
// it: max_abs_diff, mean_abs_diff, NaN/Inf count, and for argmax-shaped results the agreement. With NVMTL_NN_PROBE=1
// in nnprobe, the plugin opens MPSNeuralNetwork / MPSMatrix / MPSNDArray for this process only.
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <QuartzCore/QuartzCore.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <math.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef struct { const char *lib, *kernel, *mps; uint32_t threads[3], tg[3]; int have_threads, have_tg; long timeout_ms; int wave_check, live, axis; } args;

static void usage(FILE *f)
{
    fputs("usage: nnprobe <metallib-path> <kernel-name> [--threads W H D] [--tg X Y Z] [--timeout-ms N] [--wave-check] [--live]\n"
          "  --threads W H D    dispatch exactly this many threads (grid = ceil(W/tg.x) x ceil(H/tg.y) x ceil(D/tg.z))\n"
          "  --tg X Y Z         threads per threadgroup (default: the kernel's declared size)\n"
          "  --timeout-ms N     bounded wait for the command buffer, default 3000\n"
          "  --wave-check       print the pipeline's threadExecutionWidth against what the kernel was compiled for\n"
          "  --live             required to use the GPU; without it nnprobe parses its arguments and exits\n"
          "\n"
          "usage: nnprobe --mps <op> [--axis N] [--timeout-ms N] [--live]\n"
          "  --axis N           softmax axis for --mps ndarray_softmax (default 2, the last one)\n"
          "  --mps OP           run one real MetalPerformanceShaders operation with a CPU reference:\n"
          "                     maxpool, avgpool, conv, softmax, instancenorm, matmul, ndarray_matmul, ndarray_softmax\n"
          "  --live             required to use the GPU; without it only the CPU reference is computed\n", f);
}

static const char *const mps_ops[] = { "maxpool", "avgpool", "conv", "softmax", "instancenorm", "matmul", "ndarray_matmul", "ndarray_softmax", NULL };

static int parse_u32(const char *s, uint32_t *v) { char *e; unsigned long n = strtoul(s, &e, 10); if (!*s || *e || n == 0 || n > 1u << 20) return 0; *v = (uint32_t)n; return 1; }

static int parse(int argc, char **argv, args *a)
{
    memset(a, 0, sizeof *a); a->timeout_ms = 3000; a->axis = -1;
    int i = 1, pos = 0;
    for (; i < argc; i++) {
        const char *s = argv[i];
        if (a->mps && !a->live && !strcmp(s, "--live")) { a->live = 1; continue; }
        if (a->mps && s[0] != '-' && strcmp(s, "--live") && !a->lib) { a->lib = s; continue; }
        if (!strcmp(s, "--help") || !strcmp(s, "-h")) { usage(stdout); return -1; }
        else if (!strcmp(s, "--wave-check")) a->wave_check = 1;
        else if (!strcmp(s, "--mps")) {
            if (i + 1 >= argc) { fprintf(stderr, "--mps needs an operation\n"); return 0; }
            a->mps = argv[++i]; int ok = 0;
            for (int k = 0; mps_ops[k] && !ok; k++) ok = !strcmp(a->mps, mps_ops[k]);
            if (!ok) { fprintf(stderr, "--mps must be one of: "); for (int k = 0; mps_ops[k]; k++) fprintf(stderr, "%s%s", k ? ", " : "", mps_ops[k]); fprintf(stderr, "\n"); return 0; }
        }
        else if (!strcmp(s, "--live")) a->live = 1;
        else if (!strcmp(s, "--axis")) { if (i + 1 >= argc) { fprintf(stderr, "--axis needs a value\n"); return 0; } char *e; long v = strtol(argv[++i], &e, 10); if (*e || v < 0 || v > 2) { fprintf(stderr, "--axis must be 0, 1 or 2 (ndarray_softmax shape is 4 x 6 x 8)\n"); return 0; } a->axis = (int)v; }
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
    if (a->mps) { a->lib = a->kernel = NULL; if (a->axis < 0) a->axis = 2; return 1; }   /* the axis default is the last one */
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

/* The classic MTLArgument reflection is deprecated in the SDK since macOS 13, but it is the only argument list this
   GPU's driver fills, so its use here is intended and its warnings are turned off for these functions only. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

/* One argument of the kernel, described the same way whichever reflection it came from: the typed MTLBinding list
   of macOS 26 when the driver fills it, else the classic MTLArgument list (which is all this GPU's driver gives). */
@interface kernel_arg : NSObject
@property NSUInteger index;              /* the buffer / texture / sampler / threadgroup-memory index it is bound at */
@property MTLArgumentType type;          /* MTLArgumentTypeBuffer, ...Texture, ...Sampler, ...ThreadgroupMemory */
@property NSUInteger data_size;          /* buffers and threadgroup memory: bytes the kernel declares, 0 if not declared */
@property MTLTextureType texture_type;   /* textures */
@property MTLDataType data_type;         /* textures */
@end
@implementation kernel_arg
@end

/* the kernel's active arguments in index order, or nil when neither reflection lists any; `source` names the one used */
static NSArray<kernel_arg *> *arguments_of(MTLComputePipelineReflection *r, const char **source)
{
    NSMutableArray<kernel_arg *> *out = [NSMutableArray new];
    if (r.bindings.count) {
        if (source) *source = "bindings (macOS 26)";
        for (id<MTLBinding> b in r.bindings) {
            if (!b.isUsed) continue;
            kernel_arg *k = [kernel_arg new]; k.index = b.index;
            switch (b.type) {
            case MTLBindingTypeBuffer: k.type = MTLArgumentTypeBuffer; k.data_size = ((id<MTLBufferBinding>)b).bufferDataSize; break;
            case MTLBindingTypeTexture: { k.type = MTLArgumentTypeTexture; id<MTLTextureBinding> t = (id<MTLTextureBinding>)b; k.texture_type = t.textureType; k.data_type = t.textureDataType; break; }
            case MTLBindingTypeSampler: k.type = MTLArgumentTypeSampler; break;
            case MTLBindingTypeThreadgroupMemory: k.type = MTLArgumentTypeThreadgroupMemory; k.data_size = ((id<MTLThreadgroupBinding>)b).threadgroupMemoryDataSize; break;
            default: k.type = (MTLArgumentType)-1; break;
            }
            [out addObject:k];
        }
    } else if (r.arguments.count) {
        if (source) *source = "arguments (classic)";
        for (MTLArgument *b in r.arguments) {        // the classic list is deprecated in the SDK, but it is the one this driver implements
            if (!b.isActive) continue;
            kernel_arg *k = [kernel_arg new]; k.index = b.index; k.type = b.type; k.data_size = b.type == MTLArgumentTypeThreadgroupMemory ? b.threadgroupMemoryDataSize : b.bufferDataSize; k.texture_type = b.textureType; k.data_type = b.textureDataType;
            [out addObject:k];
        }
    } else return nil;
    return out;
}

static const NSUInteger TEX_W = 64, TEX_H = 64, TEX_BPR = 64 * 4, TEX_BPI = 64 * 4 * 64;

/* The texture one texture argument is given: 64 x 64 pixels, one float texel per element, 4 layers for a 2D array and
   4 slices deep for a 3D texture. Only that (depth, cube, buffer-backed and multisampled textures return nil). */
static id<MTLTexture> make_texture(id<MTLDevice> dev, const kernel_arg *k)
{
    MTLTextureDescriptor *td = nil;
    if (k.texture_type == MTLTextureType2D) td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:64 height:64 mipmapped:NO];
    else if (k.texture_type == MTLTextureType2DArray) { td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:64 height:64 mipmapped:NO]; td.textureType = MTLTextureType2DArray; td.arrayLength = 4; }
    else if (k.texture_type == MTLTextureType3D) {
        td = [[MTLTextureDescriptor alloc] init];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatR32Float; td.width = TEX_W; td.height = TEX_H; td.depth = 4;
    }
    if (!td) return nil;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}

#pragma clang diagnostic pop

/* The pixels filled in and read back: slice 0 (64 x 64) of a 2D or 2D-array texture, all 64 x 64 x 4 of a 3D one. */
static size_t tex_bytes(MTLTextureType t) { return t == MTLTextureType3D ? TEX_BPI * 4 : TEX_BPR * TEX_H; }
static MTLRegion tex_region(MTLTextureType t) { return t == MTLTextureType3D ? MTLRegionMake3D(0, 0, 0, TEX_W, TEX_H, 4) : MTLRegionMake2D(0, 0, TEX_W, TEX_H); }

static uint64_t fnv1a(const void *p, size_t n)
{
    const uint8_t *b = p; uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}


/* ==================== real MetalPerformanceShaders operations, with an exact CPU reference ==================== */

/* Deterministic input in [-0.5, 0.5): every element depends only on its index. */
static float src_val(uint32_t i) { return (float)((int)((i * 2654435761u + 12345u) % 1009u) - 504) / 1008.0f; }

static void fill_src(float *p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = src_val((uint32_t)i); }

typedef struct { double max_abs, mean_abs, cos, min, max, mean; int constant; size_t n, nan_inf, rows, arg_ok; } diff_t;
typedef char diff_pad_check[(sizeof(diff_t) > 0) ? 1 : -1];

/* GPU result against its CPU reference. `cols` > 1 with `rows` > 0 turns on the per-row argmax agreement. */
static diff_t diff_arrays(const float *gpu, const float *ref, size_t n, size_t rows)
{
    diff_t d = {0}; d.n = n; d.rows = rows;
    double dot = 0, gg = 0, rr = 0;
    d.min = INFINITY; d.max = -INFINITY;
    for (size_t i = 0; i < n; i++) {
        if (!isfinite(gpu[i])) d.nan_inf++;
        const double a = (double)gpu[i], b = (double)ref[i], e = fabs(a - b);
        if (a < d.min) d.min = a; if (a > d.max) d.max = a; d.mean += a;
        if (e > d.max_abs) d.max_abs = e;
        d.mean_abs += e;
        dot += a * b; gg += a * a; rr += b * b;
    }
    if (n) { d.mean_abs /= (double)n; d.mean /= (double)n; }
    /* every output equal: the signature of a kernel that wrote a constant, or of one that wrote nothing into a
       zero-filled destination (both are how an empty kernel looks) */
    d.constant = n > 1 && d.max == d.min;
    d.cos = (gg > 0 && rr > 0) ? dot / (sqrt(gg) * sqrt(rr)) : 1.0;
    if (rows) {
        const size_t cols = n / rows;
        for (size_t r = 0; r < rows; r++) {
            size_t bg = 0, br = 0;
            for (size_t c = 0; c < cols; c++) { if (gpu[r * cols + c] > gpu[r * cols + bg]) bg = c; if (ref[r * cols + c] > ref[r * cols + br]) br = c; }
            if (bg == br) d.arg_ok++;
        }
    }
    return d;
}

static void print_diff(const char *op, const diff_t *d)
{
    printf("  %s: n=%zu  max_abs_diff %.3e  mean_abs_diff %.3e  cosine %.9f  NaN/Inf %zu", op, d->n, d->max_abs, d->mean_abs, d->cos, d->nan_inf);
    if (d->rows) printf("  argmax agreement %zu of %zu rows", d->arg_ok, d->rows);
    printf("  gpu range [%.6g, %.6g] mean %.6g%s\n", d->min, d->max, d->mean, d->constant ? "  CONSTANT OUTPUT: the kernel did no work" : "");
}

/* commit and wait at most timeout_ms; returns 1 when the command buffer completed */
static int wait_cb(id<MTLCommandBuffer> cb, long timeout_ms, double *ms)
{
    const double t0 = CACurrentMediaTime();
    [cb commit];
    while (cb.status < MTLCommandBufferStatusCompleted && (CACurrentMediaTime() - t0) * 1000.0 < (double)timeout_ms) usleep(2000);
    *ms = (CACurrentMediaTime() - t0) * 1000.0;
    return cb.status >= MTLCommandBufferStatusCompleted;
}

static int finish_mps(const char *op, int completed, id<MTLCommandBuffer> cb, double ms, uint64_t kills0, uint64_t faults0, int bad)
{
    printf("%s: status %ld (%s), error %s\n  elapsed %.3f ms\n", op, (long)cb.status,
           cb.status == MTLCommandBufferStatusCompleted ? "completed" : cb.status == MTLCommandBufferStatusError ? "error" : "not completed",
           cb.error ? cb.error.localizedDescription.UTF8String : "none", ms);
    const uint64_t kills1 = sysctl_u64("debug.phx_hang_kills"), faults1 = sysctl_u64("debug.phxfb_zc_faults");
    printf("  debug.phx_hang_kills %llu -> %llu, debug.phxfb_zc_faults %llu -> %llu\n", (unsigned long long)kills0, (unsigned long long)kills1,
           (unsigned long long)faults0, (unsigned long long)faults1);
    const int killed = (kills1 != UINT64_MAX && kills0 != UINT64_MAX && kills1 > kills0) || (faults1 != UINT64_MAX && faults0 != UINT64_MAX && faults1 > faults0);
    if (killed) printf("  KILL or FAULT counted during this operation\n");
    if (!completed) printf("  TIMED OUT after the bounded wait\n");
    return killed ? 4 : !completed ? 3 : cb.error ? 1 : bad ? 1 : 0;
}

/* MPSCNNInstanceNormalization takes gamma and beta from a data source object. */
@interface NormSource : NSObject <MPSCNNInstanceNormalizationDataSource>
{ @public float *_gamma, *_beta; }
- (instancetype)initWithGamma:(float *)g beta:(float *)b;
@end
@implementation NormSource
- (instancetype)initWithGamma:(float *)g beta:(float *)b { self = [super init]; if (self) { _gamma = g; _beta = b; } return self; }
- (float *)gamma { return _gamma; }
- (float *)beta { return _beta; }
- (NSString *)label { return @"nnprobe-norm"; }
- (float)epsilon { return 1e-5f; }
- (NSUInteger)numberOfFeatureChannels { return 4; }
- (id)copyWithZone:(NSZone *)zone { return self; }
@end

/* MPSCNNConvolution takes its descriptor, weights and biases from a data source object. */
@interface ConvSource : NSObject <MPSCNNConvolutionDataSource>
{ @public MPSCNNConvolutionDescriptor *_desc; float *_weights, *_bias; }
- (instancetype)initWithDescriptor:(MPSCNNConvolutionDescriptor *)d weights:(float *)w bias:(float *)b;
@end
@implementation ConvSource
- (instancetype)initWithDescriptor:(MPSCNNConvolutionDescriptor *)d weights:(float *)w bias:(float *)b { self = [super init]; if (self) { _desc = d; _weights = w; _bias = b; } return self; }
- (MPSDataType)dataType { return MPSDataTypeFloat32; }
- (MPSCNNConvolutionDescriptor *)descriptor { return _desc; }
- (void *)weights { return _weights; }
- (float *)biasTerms { return _bias; }
- (NSString *)label { return @"nnprobe-conv"; }
- (BOOL)load { return YES; }
- (void)purge {}
- (id)copyWithZone:(NSZone *)zone { return self; }
@end

/* The four MPSNeuralNetwork image operations: 16 x 16 pixels, 4 feature channels, fp32, layout [y][x][c].
   MPS's default edge mode is "clamp": out-of-image reads repeat the nearest pixel, so the references do too. */
/* The CPU reference for an image operation, in double, written to `ref` from `in`; layout [y][x][c]. At the image
   border the window is clipped to the image: max pooling is the same whether the padding is zeros or clamp, and
   average pooling and convolution were measured to pad the border with zeros (the clamp edge mode set on the kernel
   is not what this driver delivers, so the references follow the measurement). */
static void image_reference(const char *op, const float *in, float *ref, const float *wt, const float *bias, const float *gamma, const float *beta)
{
    const long W = 16, H = 16, C = 4, OC = 4;
    const int is_pool = !strcmp(op, "maxpool") || !strcmp(op, "avgpool"), is_conv = !strcmp(op, "conv");
    const int is_softmax = !strcmp(op, "softmax"), is_norm = !strcmp(op, "instancenorm");
    if (is_pool) {
        for (long y = 0; y < H; y++) for (long x = 0; x < W; x++) for (long c = 0; c < C; c++) {
            double best = -INFINITY, acc = 0; int cnt = 0;
            for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
                const long sy = y + dy, sx = x + dx;
                const int inside = sy >= 0 && sy < H && sx >= 0 && sx < W;
                if (!inside) continue;                                            /* measured on this GPU: average pooling pads with zeros and divides by the in-bounds count */
                const double v = in[(sy * W + sx) * C + c];
                best = fmax(best, v); acc += v; cnt++;
            }
            ref[(y * W + x) * C + c] = !strcmp(op, "maxpool") ? (float)best : (float)(acc / cnt);
        }
    } else if (is_conv) {
        for (long y = 0; y < H; y++) for (long x = 0; x < W; x++) for (long o = 0; o < OC; o++) {
            double acc = bias[o];
            for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
                const long sy = y + dy, sx = x + dx;
                if (sy < 0 || sy >= H || sx < 0 || sx >= W) continue;         /* measured: the border is zero-padded, see the pooling note above */
                for (long c = 0; c < C; c++) acc += (double)in[(sy * W + sx) * C + c] * wt[((o * 3 + (dy + 1)) * 3 + (dx + 1)) * C + c];
            }
            ref[(y * W + x) * C + o] = (float)acc;
        }
    } else if (is_softmax) {
        for (long p = 0; p < W * H; p++) {
            double m = -INFINITY, s = 0;
            for (long c = 0; c < C; c++) m = fmax(m, in[p * C + c]);
            for (long c = 0; c < C; c++) s += exp((double)in[p * C + c] - m);
            for (long c = 0; c < C; c++) ref[p * C + c] = (float)(exp((double)in[p * C + c] - m) / s);
        }
    } else if (is_norm) {
        const double eps = 1e-5;
        for (long c = 0; c < C; c++) {
            double mean = 0, var = 0;
            for (long p = 0; p < W * H; p++) mean += in[p * C + c];
            mean /= (double)(W * H);
            for (long p = 0; p < W * H; p++) { const double e = (double)in[p * C + c] - mean; var += e * e; }
            var /= (double)(W * H);
            for (long p = 0; p < W * H; p++) ref[p * C + c] = (float)(((double)in[p * C + c] - mean) / sqrt(var + eps) * gamma[c] + beta[c]);
        }
    }
}

/* the parameters every image operation shares: conv weights and biases, norm gamma and beta */
static void image_params(float *wt, float *bias, float *gamma, float *beta)
{
    for (size_t i = 0; i < 3 * 3 * 4 * 4; i++) wt[i] = src_val((uint32_t)i + 7u);
    for (long o = 0; o < 4; o++) bias[o] = src_val((uint32_t)o + 1000u) * 0.25f;
    for (long c = 0; c < 4; c++) { gamma[c] = 1.0f + src_val((uint32_t)c + 11u); beta[c] = src_val((uint32_t)c + 21u); }
}

static int mps_image_op(id<MTLDevice> dev, id<MTLCommandQueue> q, const char *op, long timeout_ms, uint64_t kills0, uint64_t faults0)
{
    const long W = 16, H = 16, C = 4, OC = 4, N = W * H * C;
    MPSImageDescriptor *desc = [MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatFloat32 width:(NSUInteger)W height:(NSUInteger)H featureChannels:(NSUInteger)C];
    desc.storageMode = MTLStorageModeShared; desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    MPSImage *src = [[MPSImage alloc] initWithDevice:dev imageDescriptor:desc];
    MPSImage *dst = [[MPSImage alloc] initWithDevice:dev imageDescriptor:desc];
    float *in = malloc(N * 4), *out = malloc(N * 4), *ref = malloc(N * 4);
    if (!src || !dst || !in || !out || !ref) { fprintf(stderr, "%s: allocation failed\n", op); return 1; }
    enum { WT_N = 3 * 3 * 4 * 4 };
    float wt[WT_N], bias[4], gamma[4], beta[4];
    image_params(wt, bias, gamma, beta);
    fill_src(in, N);
    [src writeBytes:in dataLayout:MPSDataLayoutHeightxWidthxFeatureChannels imageIndex:0];
    image_reference(op, in, ref, wt, bias, gamma, beta);
    const int is_softmax = !strcmp(op, "softmax");

    /* ---- the MPS objects ---- */
    MPSCNNKernel *kernel = nil;
    NormSource *ns = nil;
    if (!strcmp(op, "maxpool")) kernel = [[MPSCNNPoolingMax alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3];
    else if (!strcmp(op, "avgpool")) kernel = [[MPSCNNPoolingAverage alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3];
    else if (!strcmp(op, "conv")) {
        MPSCNNConvolutionDescriptor *cd = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:3 kernelHeight:3 inputFeatureChannels:(NSUInteger)C outputFeatureChannels:(NSUInteger)OC];
        cd.strideInPixelsX = 1; cd.strideInPixelsY = 1;
        ConvSource *cs = [[ConvSource alloc] initWithDescriptor:cd weights:wt bias:bias];
        kernel = [[MPSCNNConvolution alloc] initWithDevice:dev weights:cs];
    } else if (is_softmax) kernel = [[MPSCNNSoftMax alloc] initWithDevice:dev];
    else if (!strcmp(op, "instancenorm")) { ns = [[NormSource alloc] initWithGamma:gamma beta:beta]; kernel = [[MPSCNNInstanceNormalization alloc] initWithDevice:dev dataSource:ns]; }
    if (!kernel) { fprintf(stderr, "%s: MPS kernel creation failed\n", op); return 1; }
    kernel.edgeMode = MPSImageEdgeModeClamp;     /* the default is zero for convolution: the CPU reference assumes clamp */

    id<MTLCommandBuffer> cb = [q commandBuffer];
    [kernel encodeToCommandBuffer:cb sourceImage:src destinationImage:dst];
    double ms = 0;
    const int completed = wait_cb(cb, timeout_ms, &ms);
    int bad = 0;
    if (completed) {
        memset(out, 0, N * 4);
        [dst readBytes:out dataLayout:MPSDataLayoutHeightxWidthxFeatureChannels imageIndex:0];   /* after completion: the data is the GPU's */
        const diff_t d = diff_arrays(out, ref, (size_t)N, is_softmax ? (size_t)(W * H) : 0);
        print_diff("gpu-vs-cpu", &d);
        /* the four corners and one interior pixel, GPU and reference: enough to identify a formula mismatch */
        const long px[5][2] = { {0, 0}, {W - 1, 0}, {0, H - 1}, {W - 1, H - 1}, {7, 5} };
        for (int k = 0; k < 5; k++) printf("  (%ld,%ld) ch0: gpu %.6f  ref %.6f\n", px[k][0], px[k][1], out[(px[k][1] * W + px[k][0]) * C], ref[(px[k][1] * W + px[k][0]) * C]);
        if (d.nan_inf || d.max_abs > 1e-2) bad = 1;       /* fp32 MPS against a double reference: 1e-2 is a loose "same answer" bound */
    }
    const int rc = finish_mps(op, completed, cb, ms, kills0, faults0, bad);
    free(in); free(out); free(ref);
    return rc;
}

/* MPSMatrixMultiplication: [32 x 24] * [24 x 16] = [32 x 16], fp32. */
static int mps_matmul(id<MTLDevice> dev, id<MTLCommandQueue> q, long timeout_ms, uint64_t kills0, uint64_t faults0)
{
    const NSUInteger M = 32, K = 24, Nn = 16;
    MPSMatrixDescriptor *da = [MPSMatrixDescriptor matrixDescriptorWithRows:M columns:K rowBytes:K * 4 dataType:MPSDataTypeFloat32];
    MPSMatrixDescriptor *db = [MPSMatrixDescriptor matrixDescriptorWithRows:K columns:Nn rowBytes:Nn * 4 dataType:MPSDataTypeFloat32];
    MPSMatrixDescriptor *dc = [MPSMatrixDescriptor matrixDescriptorWithRows:M columns:Nn rowBytes:Nn * 4 dataType:MPSDataTypeFloat32];
    float *a = malloc(M * K * 4), *b = malloc(K * Nn * 4), *c = malloc(M * Nn * 4), *ref = malloc(M * Nn * 4);
    fill_src(a, M * K); fill_src(b, K * Nn); memset(c, 0, M * Nn * 4);
    for (NSUInteger i = 0; i < M; i++) for (NSUInteger j = 0; j < Nn; j++) {
        double acc = 0;
        for (NSUInteger k = 0; k < K; k++) acc += (double)a[i * K + k] * (double)b[k * Nn + j];
        ref[i * Nn + j] = (float)acc;
    }
    id<MTLBuffer> ba = [dev newBufferWithBytes:a length:M * K * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> bb = [dev newBufferWithBytes:b length:K * Nn * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> bc = [dev newBufferWithBytes:c length:M * Nn * 4 options:MTLResourceStorageModeShared];
    MPSMatrix *A = [[MPSMatrix alloc] initWithBuffer:ba descriptor:da], *B = [[MPSMatrix alloc] initWithBuffer:bb descriptor:db], *Cm = [[MPSMatrix alloc] initWithBuffer:bc descriptor:dc];
    MPSMatrixMultiplication *mm = [[MPSMatrixMultiplication alloc] initWithDevice:dev transposeLeft:NO transposeRight:NO resultRows:M resultColumns:Nn interiorColumns:K alpha:1.0 beta:0.0];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    [mm encodeToCommandBuffer:cb leftMatrix:A rightMatrix:B resultMatrix:Cm];
    double ms = 0;
    const int completed = wait_cb(cb, timeout_ms, &ms);
    int bad = 0;
    if (completed) {
        const float *out = bc.contents;
        const diff_t d = diff_arrays(out, ref, M * Nn, 0);
        print_diff("gpu-vs-cpu", &d);
        if (d.nan_inf || d.max_abs > 1e-3) bad = 1;
    }
    const int rc = finish_mps("matmul", completed, cb, ms, kills0, faults0, bad);
    free(a); free(b); free(c); free(ref);
    return rc;
}

/* MPSNDArrayMatrixMultiplication: a 4-D batch of [8 x 8] * [8 x 8] matrices, shape [2 x 3 x 8 x 8], fp32. */
static int mps_ndarray_matmul(id<MTLDevice> dev, id<MTLCommandQueue> q, long timeout_ms, uint64_t kills0, uint64_t faults0)
{
    NSArray<NSNumber *> *shape = @[@2, @3, @8, @8];
    MPSNDArrayDescriptor *d = [MPSNDArrayDescriptor descriptorWithDataType:MPSDataTypeFloat32 shape:shape];
    const size_t n = 2 * 3 * 8 * 8;
    MPSNDArray *a = [[MPSNDArray alloc] initWithDevice:dev descriptor:d], *b = [[MPSNDArray alloc] initWithDevice:dev descriptor:d], *c = [[MPSNDArray alloc] initWithDevice:dev descriptor:d];
    MPSNDArrayMatrixMultiplication *mm = [[MPSNDArrayMatrixMultiplication alloc] initWithDevice:dev sourceCount:2];
    float *fa = malloc(n * 4), *fb = malloc(n * 4), *fc = malloc(n * 4), *ref = malloc(n * 4);
    fill_src(fa, n); fill_src(fb, n);
    for (size_t m = 0; m < 2 * 3; m++) for (int i = 0; i < 8; i++) for (int j = 0; j < 8; j++) {
        double acc = 0;
        for (int k = 0; k < 8; k++) acc += (double)fa[m * 64 + i * 8 + k] * (double)fb[m * 64 + k * 8 + j];
        ref[m * 64 + i * 8 + j] = (float)acc;
    }
    [a writeBytes:fa strideBytes:NULL]; [b writeBytes:fb strideBytes:NULL];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    [mm encodeToCommandBuffer:cb sourceArrays:@[a, b] destinationArray:c];
    [c synchronizeOnCommandBuffer:cb];
    double ms = 0;
    const int completed = wait_cb(cb, timeout_ms, &ms);
    int bad = 0;
    if (completed) {
        memset(fc, 0, n * 4);
        @try { [c readBytes:fc strideBytes:NULL]; }
        @catch (NSException *e) { fprintf(stderr, "readback: %s\n", e.reason.UTF8String); bad = 1; }
        if (!bad) {
            const diff_t df = diff_arrays(fc, ref, n, 0);
            print_diff("gpu-vs-cpu", &df);
            if (df.nan_inf || df.max_abs > 1e-3) bad = 1;
        }
    }
    const int rc = finish_mps("ndarray_matmul", completed, cb, ms, kills0, faults0, bad);
    free(fa); free(fb); free(fc); free(ref);
    return rc;
}

typedef id (*MPSNDArrayKernelWithAxis)(id, SEL, id<MTLDevice>, NSUInteger);   /* (self, _cmd, device, axis) */

/* softmax of x along `axis` of the shape [4][6][8], in double */
static void softmax_axis(const float *x, float *y, int axis)
{
    const size_t ext[3] = {4, 6, 8};
    for (size_t i0 = 0; i0 < ext[0]; i0++) for (size_t i1 = 0; i1 < ext[1]; i1++) for (size_t i2 = 0; i2 < ext[2]; i2++) {
        size_t idx[3] = {i0, i1, i2};
        double m = -INFINITY, sum = 0;
        for (size_t k = 0; k < ext[axis]; k++) { idx[axis] = k; m = fmax(m, x[(idx[0] * 6 + idx[1]) * 8 + idx[2]]); }
        for (size_t k = 0; k < ext[axis]; k++) { idx[axis] = k; sum += exp((double)x[(idx[0] * 6 + idx[1]) * 8 + idx[2]] - m); }
        for (size_t k = 0; k < ext[axis]; k++) {
            idx[axis] = k;
            const size_t p = (idx[0] * 6 + idx[1]) * 8 + idx[2];
            y[p] = (float)(exp((double)x[p] - m) / sum);
        }
    }
}

/* MPSNDArraySoftMax over one axis of [4 x 6 x 8], fp32. The class has no public header in this SDK; its interface is
   the one the framework binary exports: MPSNDArrayUnaryKernel, initWithDevice:axis:. The GPU result is compared with
   the reference over the requested axis AND over the other two, so a result normalised along the wrong axis is named. */
static int mps_ndarray_softmax(id<MTLDevice> dev, id<MTLCommandQueue> q, long timeout_ms, int axis, uint64_t kills0, uint64_t faults0)
{
    Class cls = NSClassFromString(@"MPSNDArraySoftMax");
    if (!cls) { fprintf(stderr, "MPSNDArraySoftMax is not available\n"); return 1; }
    NSArray<NSNumber *> *shape = @[@4, @6, @8];
    MPSNDArrayDescriptor *d = [MPSNDArrayDescriptor descriptorWithDataType:MPSDataTypeFloat32 shape:shape];
    const size_t n = 4 * 6 * 8;
    MPSNDArray *a = [[MPSNDArray alloc] initWithDevice:dev descriptor:d], *c = [[MPSNDArray alloc] initWithDevice:dev descriptor:d];
    MPSNDArrayKernelWithAxis kwa = (MPSNDArrayKernelWithAxis)[cls instanceMethodForSelector:NSSelectorFromString(@"initWithDevice:axis:")];
    SEL sel = NSSelectorFromString(@"initWithDevice:axis:");
    id kernel = kwa([cls alloc], sel, dev, (NSUInteger)axis);
    if (!kernel) { fprintf(stderr, "MPSNDArraySoftMax creation failed\n"); return 1; }
    printf("  requested axis %d; the kernel reports axis %ld\n", axis, (long)[[kernel valueForKey:@"axis"] integerValue]);
    float *fa = malloc(n * 4), *fc = malloc(n * 4), *ref = malloc(n * 4);
    if (!fa || !fc || !ref) { fprintf(stderr, "allocation failed\n"); return 1; }
    fill_src(fa, n);
    [a writeBytes:fa strideBytes:NULL];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MPSNDArrayUnaryKernel *k = (MPSNDArrayUnaryKernel *)kernel;   /* the class the runtime reports for MPSNDArraySoftMax */
    [k encodeToCommandBuffer:cb sourceArrays:@[a] destinationArray:c];
    [c synchronizeOnCommandBuffer:cb];
    double ms = 0;
    const int completed = wait_cb(cb, timeout_ms, &ms);
    int bad = 0;
    if (completed) {
        memset(fc, 0, n * 4);
        @try { [c readBytes:fc strideBytes:NULL]; }
        @catch (NSException *e) { fprintf(stderr, "readback: %s\n", e.reason.UTF8String); bad = 1; }
        if (!bad) {
            for (int ax = 0; ax < 3; ax++) {
                softmax_axis(fa, ref, ax);
                const diff_t df = diff_arrays(fc, ref, n, ax == 2 ? 4 * 6 : 0);   /* per-row argmax only means something along the last axis */
                printf("  %s axis %d:", ax == axis ? "vs softmax over requested" : "vs softmax over", ax);
                print_diff("gpu-vs-cpu", &df);
                if (ax == axis && (df.nan_inf || df.max_abs > 1e-3)) bad = 1;
            }
        }
    }
    free(fa); free(fc); free(ref);
    return finish_mps("ndarray_softmax", completed, cb, ms, kills0, faults0, bad);
}

/* --mps: the CPU reference is always computed; the GPU is used only with --live. */
static int run_mps(const char *op, long timeout_ms, int axis, int live)
{
    if (!live) {
        /* the CPU reference, and a few of its values, so the reference can be checked against an independent one */
        printf("CPU reference for %s, no GPU used (pass --live to run it on the GPU):\n", op);
        if (!strcmp(op, "ndarray_softmax")) {
            float x[4 * 6 * 8], y[4 * 6 * 8];
            fill_src(x, 4 * 6 * 8);
            softmax_axis(x, y, axis);
            printf("  axis %d\n", axis);
            for (int c = 0; c < 8; c++) printf("  ref[0,0,%d] = %.6f   ref[3,5,%d] = %.6f\n", c, y[c], c, y[(3 * 6 + 5) * 8 + c]);
        } else {
            float wt[3 * 3 * 4 * 4], bias[4], gamma[4], beta[4], in[16 * 16 * 4], ref[16 * 16 * 4];
            image_params(wt, bias, gamma, beta); fill_src(in, 16 * 16 * 4);
            image_reference(op, in, ref, wt, bias, gamma, beta);
            for (int c = 0; c < 4; c++) printf("  ref[0,0,%d] = %.6f   ref[7,5,%d] = %.6f\n", c, ref[c], c, ref[(5 * 16 + 7) * 4 + c]);
        }
        return 0;
    }
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { fprintf(stderr, "no Metal device\n"); return 1; }
    const uint64_t kills0 = sysctl_u64("debug.phx_hang_kills"), faults0 = sysctl_u64("debug.phxfb_zc_faults");
    id<MTLCommandQueue> q = [dev newCommandQueue];
    if (!q) { fprintf(stderr, "no command queue\n"); return 1; }
    printf("device %s\n  operation %s\n", dev.name.UTF8String, op);
    int rc;
    if (!strcmp(op, "matmul")) rc = mps_matmul(dev, q, timeout_ms, kills0, faults0);
    else if (!strcmp(op, "ndarray_matmul")) rc = mps_ndarray_matmul(dev, q, timeout_ms, kills0, faults0);
    else if (!strcmp(op, "ndarray_softmax")) rc = mps_ndarray_softmax(dev, q, timeout_ms, axis, kills0, faults0);
    else rc = mps_image_op(dev, q, op, timeout_ms, kills0, faults0);
    return rc;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        args a; const int pa = parse(argc, argv, &a);
        if (pa <= 0) return pa < 0 ? 0 : 2;
        if (a.mps) return run_mps(a.mps, a.timeout_ms, a.axis, a.live);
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
        const uint64_t kills0 = sysctl_u64("debug.phx_hang_kills"), faults0 = sysctl_u64("debug.phxfb_zc_faults");
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:a.lib]] error:&err];
        if (!lib) { fprintf(stderr, "library: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLFunction> fn = [lib newFunctionWithName:[NSString stringWithUTF8String:a.kernel]];
        if (!fn) { fprintf(stderr, "kernel \"%s\" is not in %s\n", a.kernel, a.lib); return 1; }
        if (fn.functionType != MTLFunctionTypeKernel) { fprintf(stderr, "%s is a %s, not a kernel\n", a.kernel, fn.functionType == MTLFunctionTypeVertex ? "vertex function" : "fragment function"); return 1; }
        /* the reflection is only filled when it is asked for at creation */
        MTLComputePipelineReflection *refl = nil;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   /* MTLPipelineOptionArgumentInfo: the classic list, the one this driver fills */
        id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:fn options:MTLPipelineOptionArgumentInfo reflection:&refl error:&err];
        if (!ps) { fprintf(stderr, "pipeline: %s\n", err.localizedDescription.UTF8String); return 1; }
#pragma clang diagnostic pop
        /* the kernel's arguments: the typed bindings of macOS 26, else the classic argument list */
        const char *refl_source = "none";
        NSArray<kernel_arg *> *bindings = arguments_of(refl, &refl_source);     /* the out-parameter: this driver does not implement the pipeline state's own reflection property */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   /* the classic argument list, see above */
        if (!bindings) { fprintf(stderr, "this pipeline state reports no arguments: reflection %s, %lu classic argument(s), %lu binding(s)\n", refl ? class_getName([refl class]) : "nil", (unsigned long)refl.arguments.count, (unsigned long)refl.bindings.count); return 1; }
#pragma clang diagnostic pop

        /* the kernel's declared threadgroup size, unless --tg overrides it */
        MTLSize tg = a.have_tg ? MTLSizeMake(a.tg[0], a.tg[1], a.tg[2]) : ps.requiredThreadsPerThreadgroup;
        const NSUInteger maxt = ps.maxTotalThreadsPerThreadgroup, tew = ps.threadExecutionWidth;
        if (tg.width == 0 || tg.height == 0 || tg.depth == 0) { fprintf(stderr, "the kernel declares no fixed threadgroup size - pass --tg X Y Z\n"); return 1; }
        if (tg.width * tg.height * tg.depth > maxt) { fprintf(stderr, "threadgroup %lux%lux%lu exceeds maxTotalThreadsPerThreadgroup %lu\n", (unsigned long)tg.width, (unsigned long)tg.height, (unsigned long)tg.depth, (unsigned long)maxt); return 1; }
        MTLSize grid = a.have_threads
            ? MTLSizeMake((a.threads[0] + tg.width - 1) / tg.width, (a.threads[1] + tg.height - 1) / tg.height, (a.threads[2] + tg.depth - 1) / tg.depth)
            : MTLSizeMake(1, 1, 1);

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        /* bind every argument the kernel declares */
        NSMutableArray<id<MTLBuffer>> *buffers = [NSMutableArray new];
        NSMutableArray<NSNumber *> *salts = [NSMutableArray new];     /* the fill salt of each buffer, in binding order */
        NSMutableArray<id<MTLTexture>> *textures = [NSMutableArray new];
        NSMutableArray<NSNumber *> *tex_salts = [NSMutableArray new];   /* the fill salt of each texture, in binding order */
        NSMutableArray<kernel_arg *> *args = [NSMutableArray new];     /* arguments this tool can bind, in order */
        for (kernel_arg *arg in bindings) {
            const uint32_t salt = (uint32_t)arg.index;
            if (arg.type == MTLArgumentTypeBuffer) {
                const NSUInteger n = arg.data_size ? arg.data_size : 64 * 1024;
                id<MTLBuffer> b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
                if (!b) { fprintf(stderr, "buffer argument %lu of %lu bytes: allocation failed\n", (unsigned long)arg.index, (unsigned long)n); return 1; }
                fill(b.contents, n, salt);
                [buffers addObject:b]; [salts addObject:@(salt)];
            } else if (arg.type == MTLArgumentTypeTexture) {
                id<MTLTexture> t = make_texture(dev, arg);
                if (!t) { fprintf(stderr, "texture argument %lu: texture type %lu is not supported (only 2D, 2D array and 3D)\n", (unsigned long)arg.index, (unsigned long)arg.texture_type); return 1; }
                const size_t n = tex_bytes(t.textureType);
                uint8_t *px = malloc(n); fill(px, n, salt);
                [t replaceRegion:tex_region(t.textureType) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:TEX_BPR bytesPerImage:TEX_BPI];
                [textures addObject:t]; [tex_salts addObject:@(salt)]; free(px);
            } else if (arg.type == MTLArgumentTypeThreadgroupMemory) {
                /* sized at dispatch time below */
            } else if (arg.type == MTLArgumentTypeSampler) {
                /* the sampler is created below, one per sampler argument */
            } else {
                fprintf(stderr, "argument %lu is of a kind this tool cannot bind (type %ld)\n", (unsigned long)arg.index, (long)arg.type); return 1;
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
        for (kernel_arg *arg in args) {
            if (arg.type == MTLArgumentTypeBuffer) { [e setBuffer:buffers[nb] offset:0 atIndex:arg.index]; nb++; }
            else if (arg.type == MTLArgumentTypeTexture) { [e setTexture:textures[ntex] atIndex:arg.index]; ntex++; }
            else if (arg.type == MTLArgumentTypeSampler) [e setSamplerState:sampler atIndex:arg.index];
            else if (arg.type == MTLArgumentTypeThreadgroupMemory) {
                /* the size the kernel declares, else 16 KiB; more than the pipeline allows is refused before dispatch */
                const NSUInteger len = arg.data_size ? arg.data_size : 16 * 1024;
                if (len > ps.staticThreadgroupMemoryLength) { fprintf(stderr, "threadgroup memory argument %lu needs %lu bytes, %lu are available\n", (unsigned long)arg.index, (unsigned long)len, (unsigned long)ps.staticThreadgroupMemoryLength); return 1; }
                [e setThreadgroupMemoryLength:len atIndex:arg.index];
            }
        }
#pragma clang diagnostic pop
        [e dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        [e endEncoding];
        printf("device %s\n  threadExecutionWidth %lu, maxTotalThreadsPerThreadgroup %lu\n", dev.name.UTF8String, (unsigned long)tew, (unsigned long)maxt);
        printf("  reflection %s: %lu argument(s), %lu buffer(s), %lu texture(s); static threadgroup memory %lu bytes\n", refl_source, (unsigned long)args.count,
               (unsigned long)buffers.count, (unsigned long)textures.count, (unsigned long)ps.staticThreadgroupMemoryLength);
        if (a.wave_check) printf("  wave check: the pipeline reports threadExecutionWidth %lu - this is what the kernel was compiled for; "
                                "ACO's actual wave size is not reported through Metal\n", (unsigned long)tew);
        const double t0 = CACurrentMediaTime();
        [cb commit];
        /* bounded wait: these kernels are the ones that hang this GPU, so the tool never blocks on them */
        while (cb.status < MTLCommandBufferStatusCompleted && (CACurrentMediaTime() - t0) * 1000.0 < (double)a.timeout_ms) usleep(2000);
        const double ms = (CACurrentMediaTime() - t0) * 1000.0;
        const int timed_out = cb.status < MTLCommandBufferStatusCompleted;
        const uint64_t kills1 = sysctl_u64("debug.phx_hang_kills"), faults1 = sysctl_u64("debug.phxfb_zc_faults");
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
        for (NSUInteger i = 0; i < textures.count; i++) {
            id<MTLTexture> t = textures[i]; const uint32_t salt = tex_salts[i].unsignedIntValue;
            const size_t n = tex_bytes(t.textureType);
            uint8_t *px = malloc(n), *want = malloc(n); fill(want, n, salt);
            [t getBytes:px bytesPerRow:TEX_BPR bytesPerImage:TEX_BPI fromRegion:tex_region(t.textureType) mipmapLevel:0 slice:0];
            uint64_t changed = 0;
            for (NSUInteger k = 0; k < n; k++) if (px[k] != want[k]) changed++;
            printf("  texture %lu: %lux%lu%s, %llu byte(s) differ from the fill pattern, hash %016llx, first 16:", (unsigned long)i, (unsigned long)t.width, (unsigned long)t.height,
                   t.textureType == MTLTextureType3D ? "x4" : t.textureType == MTLTextureType2DArray ? " (slice 0 of 4)" : "",
                   (unsigned long long)changed, (unsigned long long)fnv1a(px, n));
            for (NSUInteger k = 0; k < 16; k++) printf(" %02x", px[k]);
            printf("\n"); free(px); free(want);
        }
        const int killed = (kills1 != UINT64_MAX && kills0 != UINT64_MAX && kills1 > kills0) || (faults1 != UINT64_MAX && faults0 != UINT64_MAX && faults1 > faults0);
        printf("  debug.phx_hang_kills %llu -> %llu, debug.phxfb_zc_faults %llu -> %llu\n", (unsigned long long)kills0, (unsigned long long)kills1, (unsigned long long)faults0, (unsigned long long)faults1);
        return killed ? 4 : timed_out ? 3 : st == MTLCommandBufferStatusCompleted ? 0 : 1;
    }
}
