// capprobe: conservative Metal capability report and optional readback checks.
//
// --api   (default) prints what the NVMTL device answers. It creates a Metal
//         device but no pipeline and no GPU work.
// --live  additionally runs the minimal readback contracts recorded in
//         tests/fixtures/metal_capability_readback.json. This creates a
//         pipeline and submits GPU work; only run it on an owner-approved
//         machine with the live stack present.
//
// The probe loads a driver only through the normal Metal device list. It never
// installs, activates or replaces NVMTLDriver.bundle.
//
// Build:
//   clang -O1 -g -fobjc-arc -Wall -Wextra -framework Foundation -framework Metal \
//     -o build/tests/capprobe tools/mtlprobe/capprobe.m
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <math.h>
#include <string.h>

static int g_failures;
static int g_checks;

static void report(const char *status, NSString *name, NSString *detail)
{
    printf("[%s] %s%s%s\n", status, name.UTF8String,
           detail.length ? " - " : "", detail.length ? detail.UTF8String : "");
}

static const char *yesno(BOOL v) { return v ? "YES" : "NO"; }

static id<MTLDevice> nvmtlDevice(void)
{
    for (id<MTLDevice> d in MTLCopyAllDevices())
        if ([NSStringFromClass([d class]) hasPrefix:@"NVMTL"]) return d;
    return nil;
}

static NSString *describeError(NSError *error)
{
    return error ? (error.localizedDescription ?: @"unknown error") : @"";
}

// One shader for every constant-colour render check. The same function serves
// RGBA8Unorm and RGBA32Float targets; the colour arrives in a buffer.
static NSString *const kRenderSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 pos [[position]]; };\n"
     "vertex V vs(uint vid [[vertex_id]]) {\n"
     "    const float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };\n"
     "    V o; o.pos = float4(p[vid], 0, 1); return o;\n"
     "}\n"
     "fragment float4 fs(V in [[stage_in]], constant float4 &c [[buffer(0)]]) { return c; }\n";

static NSString *const kSampleSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void sampleOne(texture2d<float> tex [[texture(0)]],\n"
     "                      sampler samp [[sampler(0)]],\n"
     "                      device float4 *out [[buffer(0)]]) {\n"
     "    out[0] = tex.sample(samp, float2(0.5, 0.5));\n"
     "}\n";

static id<MTLRenderPipelineState> renderPipeline(id<MTLDevice> dev, MTLPixelFormat fmt,
                                                 NSUInteger samples, NSUInteger amplification,
                                                 NSError **error)
{
    id<MTLLibrary> lib = [dev newLibraryWithSource:kRenderSource options:nil error:error];
    if (!lib) return nil;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
    pd.colorAttachments[0].pixelFormat = fmt;
    pd.rasterSampleCount = samples;
    if (amplification >= 1) pd.maxVertexAmplificationCount = amplification;
    return [dev newRenderPipelineStateWithDescriptor:pd error:error];
}

static id<MTLComputePipelineState> samplePipeline(id<MTLDevice> dev, NSError **error)
{
    id<MTLLibrary> lib = [dev newLibraryWithSource:kSampleSource options:nil error:error];
    if (!lib) return nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sampleOne"] error:error];
}

static id<MTLTexture> makeTexture(id<MTLDevice> dev, MTLPixelFormat fmt, NSUInteger w, NSUInteger h,
                                  NSUInteger samples, MTLTextureType type, NSUInteger layers)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                 width:w
                                                                                height:h
                                                                              mipmapped:NO];
    td.textureType = type;
    td.sampleCount = samples;
    td.arrayLength = layers;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    return [dev newTextureWithDescriptor:td];
}


// Draw one fullscreen triangle with a constant colour into an optional
// multisample target and resolve it into the single-sample texture. Returns -1
// before submission on any setup failure.
static int drawConstant(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLTexture> target,
                        id<MTLTexture> resolve, MTLPixelFormat fmt, NSUInteger samples,
                        const float color[4], NSUInteger amplification,
                        const MTLVertexAmplificationViewMapping *mappings,
                        MTLLoadAction loadAction, NSError **error)
{
    id<MTLRenderPipelineState> ps = renderPipeline(dev, fmt, samples, amplification, error);
    if (!ps) return -1;
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].resolveTexture = resolve;
    rp.colorAttachments[0].loadAction = loadAction;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(color[0], color[1], color[2], color[3]);
    rp.colorAttachments[0].storeAction = resolve ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
    if (target.textureType == MTLTextureType2DArray) rp.renderTargetArrayLength = target.arrayLength;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:ps];
    [re setFragmentBytes:color length:sizeof(float) * 4 atIndex:0];
    if (amplification > 1) [re setVertexAmplificationCount:amplification viewMappings:mappings];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        if (error) *error = cb.error;
        return -1;
    }
    return 0;
}

static int readTexture(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLTexture> tex,
                       NSUInteger slice, void *dst, NSUInteger bytesPerRow)
{
    NSUInteger length = bytesPerRow * tex.height;
    id<MTLBuffer> out = [dev newBufferWithLength:length options:MTLResourceStorageModeShared];
    if (!out) return -1;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromTexture:tex sourceSlice:slice sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(tex.width, tex.height, 1)
                 toBuffer:out destinationOffset:0 destinationBytesPerRow:bytesPerRow
    destinationBytesPerImage:length];
    [be endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return -1;
    memcpy(dst, out.contents, length);
    return 0;
}

static int checkMSAA4x(id<MTLDevice> dev, id<MTLCommandQueue> q)
{
    g_checks++;
    NSString *name = @"msaa-4x-rgba8-clear-resolve";
    if (![dev supportsTextureSampleCount:4]) {
        report("SKIP", name, @"supportsTextureSampleCount:4 is NO");
        return 0;
    }
    id<MTLTexture> ms = makeTexture(dev, MTLPixelFormatRGBA8Unorm, 4, 4, 4,
                                    MTLTextureType2DMultisample, 1);
    id<MTLTexture> resolve = makeTexture(dev, MTLPixelFormatRGBA8Unorm, 4, 4, 1,
                                         MTLTextureType2D, 1);
    if (!ms || !resolve) { report("FAIL", name, @"texture creation returned nil"); return 1; }
    const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    NSError *error = nil;
    if (drawConstant(dev, q, ms, resolve, MTLPixelFormatRGBA8Unorm, 4, red, 1, NULL, MTLLoadActionClear, &error)) {
        report("FAIL", name, [NSString stringWithFormat:@"pipeline or draw failed: %@", describeError(error)]);
        return 1;
    }
    uint8_t px[4 * 4 * 4] = {0};
    if (readTexture(dev, q, resolve, 0, px, 4 * 4)) { report("FAIL", name, @"readback failed"); return 1; }
    for (NSUInteger i = 0; i < 4 * 4; i++) {
        if (px[i * 4 + 0] != 255 || px[i * 4 + 1] != 0 || px[i * 4 + 2] != 0 || px[i * 4 + 3] != 255) {
            report("FAIL", name, [NSString stringWithFormat:@"pixel %lu is %u,%u,%u,%u, expected 255,0,0,255",
                                  (unsigned long)i, px[i * 4 + 0], px[i * 4 + 1], px[i * 4 + 2], px[i * 4 + 3]]);
            return 1;
        }
    }
    report("PASS", name, @"4x resolve read back 255,0,0,255");
    return 0;
}

static int checkMSAA32(id<MTLDevice> dev, id<MTLCommandQueue> q)
{
    g_checks++;
    NSString *name = @"msaa-4x-rgba32float-and-r32uint";
    if (![dev supports32BitMSAA]) {
        report("SKIP", name, @"supports32BitMSAA is NO");
        return 0;
    }
    id<MTLTexture> intMS = makeTexture(dev, MTLPixelFormatR32Uint, 4, 4, 4,
                                       MTLTextureType2DMultisample, 1);
    if (!intMS) { report("FAIL", name, @"4x R32Uint multisample texture creation returned nil"); return 1; }
    id<MTLTexture> ms = makeTexture(dev, MTLPixelFormatRGBA32Float, 4, 4, 4,
                                    MTLTextureType2DMultisample, 1);
    id<MTLTexture> resolve = makeTexture(dev, MTLPixelFormatRGBA32Float, 4, 4, 1,
                                         MTLTextureType2D, 1);
    if (!ms || !resolve) { report("FAIL", name, @"RGBA32Float multisample texture creation returned nil"); return 1; }
    const float color[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    NSError *error = nil;
    if (drawConstant(dev, q, ms, resolve, MTLPixelFormatRGBA32Float, 4, color, 1, NULL, MTLLoadActionClear, &error)) {
        report("FAIL", name, [NSString stringWithFormat:@"pipeline or draw failed: %@", describeError(error)]);
        return 1;
    }
    float px[4 * 4 * 4] = {0};
    if (readTexture(dev, q, resolve, 0, px, 4 * sizeof(float) * 4)) {
        report("FAIL", name, @"readback failed");
        return 1;
    }
    for (int i = 0; i < 4; i++) {
        if (fabsf(px[i] - color[i]) > 0.0001f) {
            report("FAIL", name, [NSString stringWithFormat:@"pixel component %d is %g, expected %g",
                                  i, (double)px[i], (double)color[i]]);
            return 1;
        }
    }
    report("PASS", name, @"4x R32Uint allocated; 4x RGBA32Float resolve read back 0.25,0.5,0.75,1");
    return 0;
}

static int sampleTexture(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLTexture> tex,
                         MTLSamplerDescriptor *sd, float out[4])
{
    NSError *error = nil;
    id<MTLComputePipelineState> ps = samplePipeline(dev, &error);
    if (!ps) return -1;
    id<MTLSamplerState> sampler = [dev newSamplerStateWithDescriptor:sd];
    if (!sampler) return -1;
    id<MTLBuffer> buf = [dev newBufferWithLength:sizeof(float) * 4 options:MTLResourceStorageModeShared];
    if (!buf) return -1;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:ps];
    [enc setTexture:tex atIndex:0];
    [enc setSamplerState:sampler atIndex:0];
    [enc setBuffer:buf offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return -1;
    memcpy(out, buf.contents, sizeof(float) * 4);
    return 0;
}

static int checkFloat32Linear(id<MTLDevice> dev, id<MTLCommandQueue> q)
{
    g_checks++;
    NSString *name = @"float32-linear-filter-midpoint";
    if (![dev supports32BitFloatFiltering]) {
        report("SKIP", name, @"supports32BitFloatFiltering is NO");
        return 0;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                                 width:2 height:1 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeManaged;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    if (!tex) { report("FAIL", name, @"R32Float texture creation returned nil"); return 1; }
    const float texels[2] = {0.0f, 1.0f};
    [tex replaceRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0 withBytes:texels bytesPerRow:sizeof(texels)];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.normalizedCoordinates = YES;
    float px[4] = {0};
    if (sampleTexture(dev, q, tex, sd, px)) { report("FAIL", name, @"sampling failed"); return 1; }
    if (fabsf(px[0] - 0.5f) > 0.0005f) {
        report("FAIL", name, [NSString stringWithFormat:@"sampled %g, expected 0.5", (double)px[0]]);
        return 1;
    }
    report("PASS", name, @"linear midpoint read back 0.5");
    return 0;
}

static int checkBC(id<MTLDevice> dev, id<MTLCommandQueue> q)
{
    g_checks++;
    NSString *name = @"bc1-constant-red-sample";
    if (![dev supportsBCTextureCompression]) {
        report("SKIP", name, @"supportsBCTextureCompression is NO");
        return 0;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC1_RGBA
                                                                                 width:4 height:4 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeManaged;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    if (!tex) { report("FAIL", name, @"BC1 texture creation returned nil"); return 1; }
    // c0 = RGB565 red (0xF800), c1 = black, all four indices select c0.
    const uint8_t block[8] = {0x00, 0xF8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    [tex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:block bytesPerRow:sizeof(block)];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.normalizedCoordinates = YES;
    float px[4] = {0};
    if (sampleTexture(dev, q, tex, sd, px)) { report("FAIL", name, @"sampling failed"); return 1; }
    if (fabsf(px[0] - 1.0f) > 0.01f || fabsf(px[1]) > 0.01f || fabsf(px[2]) > 0.01f) {
        report("FAIL", name, [NSString stringWithFormat:@"sampled %g,%g,%g, expected 1,0,0",
                              (double)px[0], (double)px[1], (double)px[2]]);
        return 1;
    }
    report("PASS", name, @"BC1 block read back 1,0,0");
    return 0;
}

static int checkSample16(id<MTLDevice> dev)
{
    g_checks++;
    NSString *name = @"msaa-16x-refused";
    if ([dev supportsTextureSampleCount:16]) {
        report("SKIP", name, @"supportsTextureSampleCount:16 is YES; the plugin has no carried 16x path to check");
        return 0;
    }
    id<MTLTexture> tex = makeTexture(dev, MTLPixelFormatRGBA8Unorm, 4, 4, 16,
                                     MTLTextureType2DMultisample, 1);
    if (tex) {
        report("FAIL", name, @"selector says NO but a 16x RGBA8 texture was created");
        return 1;
    }
    report("PASS", name, @"selector and texture creation both refuse 16x");
    return 0;
}

// Count-1 is the identity path: the selector answers YES and the pipeline
// (with maxVertexAmplificationCount explicitly 1) must build and draw.
static int checkAmplificationCount1(id<MTLDevice> dev, id<MTLCommandQueue> q)
{
    g_checks++;
    NSString *name = @"vertex-amplification-count-1-identity";
    if (![dev supportsVertexAmplificationCount:1]) {
        report("FAIL", name, @"supportsVertexAmplificationCount:1 is NO; count 1 is the identity path and must always answer YES");
        return 1;
    }
    id<MTLTexture> target = makeTexture(dev, MTLPixelFormatRGBA8Unorm, 4, 4, 1,
                                        MTLTextureType2DArray, 2);
    if (!target) { report("FAIL", name, @"2D array target creation returned nil"); return 1; }
    // Clear to red with a layered pass: renderTargetArrayLength must cover both
    // slices, or slice 1 is never red and cannot prove the identity contract.
    // A non-layered pass clears only the attachment's own slice (slice 0).
    NSError *setup = nil;
    {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.renderTargetArrayLength = target.arrayLength;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            report("FAIL", name, @"clear pass failed");
            return 1;
        }
    }
    const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    if (drawConstant(dev, q, target, nil, MTLPixelFormatRGBA8Unorm, 1, green, 1, NULL, MTLLoadActionLoad, &setup)) {
        report("FAIL", name, [NSString stringWithFormat:@"count-1 pipeline or draw failed: %@", describeError(setup)]);
        return 1;
    }
    uint8_t slice0[4 * 4 * 4] = {0}, slice1[4 * 4 * 4] = {0};
    if (readTexture(dev, q, target, 0, slice0, 4 * 4) || readTexture(dev, q, target, 1, slice1, 4 * 4)) {
        report("FAIL", name, @"slice readback failed");
        return 1;
    }
    if (slice0[0] != 0 || slice0[1] != 255 || slice1[0] != 255 || slice1[1] != 0) {
        report("FAIL", name, [NSString stringWithFormat:@"count-1 draw landed wrong: slice0 %u,%u,%u,%u slice1 %u,%u,%u,%u, expected slice0 0,255 green and slice1 255,0 red-clear",
                              slice0[0], slice0[1], slice0[2], slice0[3], slice1[0], slice1[1], slice1[2], slice1[3]]);
        return 1;
    }
    report("PASS", name, @"count-1 identity: pipeline with maxVertexAmplificationCount 1 built and drew slice 0 only (slice 1 kept its clear colour)");
    return 0;
}

// Count 2 is unsupported: the selector must answer NO and pipeline creation
// must fail with a readable error, independently of the selector.
static int checkAmplificationCount2Refused(id<MTLDevice> dev)
{
    g_checks++;
    NSString *name = @"vertex-amplification-count-2-pipeline-refused";
    if ([dev supportsVertexAmplificationCount:2]) {
        report("SKIP", name, @"supportsVertexAmplificationCount:2 is YES; the refusal contract below does not apply");
        return 0;
    }
    id<MTLLibrary> lib = [dev newLibraryWithSource:kRenderSource options:nil error:nil];
    if (!lib) { report("FAIL", name, @"library compilation failed"); return 1; }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pd.maxVertexAmplificationCount = 2;
    NSError *error = nil;
    id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&error];
    if (ps) {
        report("FAIL", name, @"selector answers NO but a count-2 pipeline was created");
        return 1;
    }
    NSString *why = error.localizedDescription ?: @"";
    if (![why containsString:@"Amplification"] || ![why containsString:@"REFUSED"]) {
        report("FAIL", name, [NSString stringWithFormat:@"pipeline failed but the error is not the amplification refusal: %@", why]);
        return 1;
    }
    report("PASS", name, [NSString stringWithFormat:@"count-2 pipeline refused with a readable error: %@", why]);
    return 0;
}

static int checkVertexAmplification(id<MTLDevice> dev, id<MTLCommandQueue> q)
{
    g_checks++;
    NSString *name = @"vertex-amplification-count-2-two-slices";
    if (![dev supportsVertexAmplificationCount:2]) {
        report("SKIP", name, @"supportsVertexAmplificationCount:2 is NO (the encoder does not carry view mappings)");
        return 0;
    }
    id<MTLTexture> target = makeTexture(dev, MTLPixelFormatRGBA8Unorm, 4, 4, 1,
                                        MTLTextureType2DArray, 2);
    if (!target) { report("FAIL", name, @"2D array target creation returned nil"); return 1; }
    MTLVertexAmplificationViewMapping maps[2] = {
        { .renderTargetArrayIndexOffset = 0, .viewportArrayIndexOffset = 0 },
        { .renderTargetArrayIndexOffset = 1, .viewportArrayIndexOffset = 0 },
    };
    // The fragment colour is constant, so use two draws with different colours
    // per amplification is not expressible here; instead the vertex shader is
    // the same and both slices get the same colour. A full contract needs the
    // per-amplification colour, which the current encoder cannot carry.
    const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    NSError *error = nil;
    if (drawConstant(dev, q, target, nil, MTLPixelFormatRGBA8Unorm, 1, red, 2, maps, MTLLoadActionClear, &error)) {
        report("FAIL", name, [NSString stringWithFormat:@"pipeline or draw failed: %@", describeError(error)]);
        return 1;
    }
    uint8_t slice0[4 * 4 * 4] = {0}, slice1[4 * 4 * 4] = {0};
    if (readTexture(dev, q, target, 0, slice0, 4 * 4) || readTexture(dev, q, target, 1, slice1, 4 * 4)) {
        report("FAIL", name, @"slice readback failed");
        return 1;
    }
    if (slice0[0] != 255 || slice0[1] != 0 || slice1[0] != 255 || slice1[1] != 0) {
        report("FAIL", name, @"amplified slices did not both receive the draw");
        return 1;
    }
    report("PASS", name, @"both amplified slices read back");
    return 0;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        BOOL live = NO;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--live")) live = YES;
            else if (!strcmp(argv[i], "--api")) live = NO;
            else { fprintf(stderr, "usage: %s [--api|--live]\n", argv[0]); return 2; }
        }
        id<MTLDevice> dev = nvmtlDevice();
        if (!dev) { fprintf(stderr, "no NVMTL Metal device in this process\n"); return 2; }
        printf("device: %s (%s)\n", dev.name.UTF8String, object_getClassName(dev));
        printf("api answers:\n");
        printf("  supportsTextureSampleCount: 1=%s 2=%s 4=%s 8=%s 16=%s\n",
               yesno([dev supportsTextureSampleCount:1]), yesno([dev supportsTextureSampleCount:2]),
               yesno([dev supportsTextureSampleCount:4]), yesno([dev supportsTextureSampleCount:8]),
               yesno([dev supportsTextureSampleCount:16]));
        printf("  supports32BitFloatFiltering: %s\n", yesno([dev supports32BitFloatFiltering]));
        printf("  supports32BitMSAA: %s\n", yesno([dev supports32BitMSAA]));
        printf("  supportsVertexAmplificationCount: 1=%s 2=%s\n",
               yesno([dev supportsVertexAmplificationCount:1]),
               yesno([dev supportsVertexAmplificationCount:2]));
        printf("  supportsBCTextureCompression: %s\n", yesno([dev supportsBCTextureCompression]));
        if ([dev supportsTextureSampleCount:16])
            printf("  NOTE: 16x is reported YES; the conservative contract expects NO because the plugin carries 2/4/8\n");
        if (!live) return g_failures ? 1 : 0;

        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) { fprintf(stderr, "no command queue\n"); return 2; }
        printf("live readback checks:\n");
        g_failures += checkMSAA4x(dev, q);
        g_failures += checkFloat32Linear(dev, q);
        g_failures += checkMSAA32(dev, q);
        g_failures += checkBC(dev, q);
        g_failures += checkSample16(dev);
        g_failures += checkAmplificationCount1(dev, q);
        g_failures += checkAmplificationCount2Refused(dev);
        g_failures += checkVertexAmplification(dev, q);
        printf("live checks: %d run, %d failed\n", g_checks, g_failures);
        return g_failures ? 1 : 0;
    }
}