// magpie_coreml_probe: load ONE compiled CoreML model and ask for ONE prediction with tiny, zero-filled inputs, so
// the hang a guard process hits inside MPSNeuralNetwork / Espresso can be reproduced with the smallest possible
// input. For Phase B of the neural-network bring-up (docs/…-mps-nn); Phase A only compiles it.
//
//   magpie_coreml_probe <model-dir.mlmodelc> [--units cpuOnly|cpuAndGPU|cpuAndNeuralEngine|all] [--timeout-ms N] [--dump-out <path>] [--live]
//
// --live is required before a model is loaded: without it the tool parses its arguments and exits, so it is
// harmless to run by accident. --units cpuOnly (the default) keeps CoreML off the GPU even with --live: that is the
// control run, which must complete. The other values let CoreML use the GPU, which on this machine means Metal over
// RADV through NVMTLDriver.bundle; that is the run under test.
//
// --dump-out <path> writes every output multiarray to a text file, so two runs (cpuOnly and cpuAndGPU) can be compared
// numerically. Format, one feature after another:
//   feature <name> shape <d1,x,d2,...> dtype <float32|float16|double|int32>
//   <one value per line, row-major, %.9g, nan or inf spelled out>
// All inputs are zero, the same in every run, so a difference between two runs is the compute path's, not the input's.
//
// Limits, stated so a result is not over-read:
//   - CoreML may run the model in this process or hand it to a system service. The NN-probe gate in the plugin
//     (NVMTL_NN_PROBE=1) is keyed on the program name "nnprobe", so it does NOT open the refused Metal libraries for
//     this tool. Phase B needs NVMTL_ALLOW_NN=1 in the environment of whichever process creates the Metal device.
//   - prediction is synchronous, so --timeout-ms bounds the wait from another thread; a timed-out prediction cannot
//     be cancelled and the tool exits, leaving that to the system.
//
// Printed: the model's inputs with their shapes, the compute units requested, whether loading and one prediction
// completed, elapsed ms, and debug.phx_hang_kills / debug.phxfb_zc_faults before and after.
// Exit status: 0 prediction completed without error and without a kill or fault, 1 failure, 2 usage, 3 timed out,
// 4 completed but a hang kill or fault was counted.
#import <CoreML/CoreML.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef struct { const char *model, *units, *dump_out; long timeout_ms; int live; } args;

static void usage(FILE *f)
{
    fputs("usage: magpie_coreml_probe <model-dir.mlmodelc> [--units cpuOnly|cpuAndGPU|cpuAndNeuralEngine|all] [--timeout-ms N] [--live]\n"
          "  --units U      cpuOnly (default) is the control run and must complete; the others let CoreML use the GPU\n"
          "  --timeout-ms N bounded wait for the prediction, default 3000\n"
          "  --dump-out P   write every output multiarray to this text file (one value per line, see the header)\n"
          "  --live         required to load the model; without it the tool parses its arguments and exits\n", f);
}

static int parse(int argc, char **argv, args *a)
{
    memset(a, 0, sizeof *a); a->units = "cpuOnly"; a->timeout_ms = 3000;
    int pos = 0;
    for (int i = 1; i < argc; i++) {
        const char *s = argv[i];
        if (!strcmp(s, "--help") || !strcmp(s, "-h")) { usage(stdout); return -1; }
        else if (!strcmp(s, "--live")) a->live = 1;
        else if (!strcmp(s, "--dump-out")) {
            if (i + 1 >= argc) { fprintf(stderr, "--dump-out needs a value\n"); return 0; }
            a->dump_out = argv[++i];
        } else if (!strcmp(s, "--units")) {
            if (i + 1 >= argc) { fprintf(stderr, "--units needs a value\n"); return 0; }
            const char *u = argv[++i];
            if (strcmp(u, "cpuOnly") && strcmp(u, "cpuAndGPU") && strcmp(u, "cpuAndNeuralEngine") && strcmp(u, "all")) {
                fprintf(stderr, "--units must be cpuOnly, cpuAndGPU, cpuAndNeuralEngine or all\n"); return 0;
            }
            a->units = u;
        } else if (!strcmp(s, "--timeout-ms")) {
            if (i + 1 >= argc) { fprintf(stderr, "--timeout-ms needs a value\n"); return 0; }
            char *e; a->timeout_ms = strtol(argv[++i], &e, 10);
            if (*e || a->timeout_ms <= 0 || a->timeout_ms > 600000) { fprintf(stderr, "--timeout-ms must be 1..600000\n"); return 0; }
        } else if (s[0] == '-') { fprintf(stderr, "unknown option %s\n\n", s); usage(stderr); return 0; }
        else if (pos == 0) a->model = s;
        else { fprintf(stderr, "unexpected argument %s\n\n", s); usage(stderr); return 0; }
        if (s[0] != '-') pos++;
    }
    if (pos != 1) {
        if (argc == 1) { usage(stdout); return -1; }
        fprintf(stderr, "a compiled model directory (.mlmodelc) is required\n\n"); usage(stderr); return 0;
    }
    return 1;
}

static uint64_t sysctl_u64(const char *name)
{
    uint64_t v = 0; size_t n = sizeof v;
    return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : UINT64_MAX;
}

static MLComputeUnits compute_units(const char *s)
{
    if (!strcmp(s, "cpuAndGPU")) return MLComputeUnitsCPUAndGPU;
    if (!strcmp(s, "cpuAndNeuralEngine")) return MLComputeUnitsCPUAndNeuralEngine;
    if (!strcmp(s, "all")) return MLComputeUnitsAll;
    return MLComputeUnitsCPUOnly;
}

static NSString *shape(MLFeatureDescription *d)
{
    if (d.type != MLFeatureTypeMultiArray) return [NSString stringWithFormat:@"type %ld", (long)d.type];
    NSArray<NSNumber *> *s = d.multiArrayConstraint.shape;
    NSMutableArray<NSString *> *p = [NSMutableArray new];
    for (NSNumber *n in s) [p addObject:n.stringValue];
    static NSDictionary<NSNumber *, NSString *> *names = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        names = @{@(MLMultiArrayDataTypeFloat32): @"float32", @(MLMultiArrayDataTypeFloat16): @"float16",
                  @(MLMultiArrayDataTypeDouble): @"double", @(MLMultiArrayDataTypeInt32): @"int32"};
    });
    return [NSString stringWithFormat:@"multiarray [%@] %@", [p componentsJoinedByString:@","],
            names[@(d.multiArrayConstraint.dataType)] ?: @"dataType"];
}

/* a zero-filled multiarray of the shape the model asks for; the values do not matter for "does this hang" */
static MLFeatureValue *zeros(MLFeatureDescription *d)
{
    NSArray<NSNumber *> *s = d.multiArrayConstraint.shape;
    NSMutableArray<NSNumber *> *shape_ = [NSMutableArray new];
    for (NSNumber *n in s) [shape_ addObject:n];
    MLMultiArray *array = [[MLMultiArray alloc] initWithShape:shape_ dataType:d.multiArrayConstraint.dataType error:NULL];
    return array ? [MLFeatureValue featureValueWithMultiArray:array] : nil;
}

/* Write one output multiarray as text. Returns 0, or -1 with a message if a value cannot be read. */
static int dump_feature(FILE *f, NSString *name, MLMultiArray *m)
{
    static NSDictionary<NSNumber *, NSString *> *names = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        names = @{@(MLMultiArrayDataTypeFloat32): @"float32", @(MLMultiArrayDataTypeFloat16): @"float16",
                  @(MLMultiArrayDataTypeDouble): @"double", @(MLMultiArrayDataTypeInt32): @"int32"};
    });
    NSMutableArray<NSString *> *dims = [NSMutableArray new];
    for (NSNumber *n in m.shape) [dims addObject:n.stringValue];
    fprintf(f, "feature %s shape %s dtype %s\n", name.UTF8String, [dims componentsJoinedByString:@"x"].UTF8String,
            (names[@(m.dataType)] ?: [NSString stringWithFormat:@"%ld", (long)m.dataType]).UTF8String);
    const NSUInteger n = m.count;
    for (NSUInteger i = 0; i < n; i++) {
        double v;
        switch (m.dataType) {
        case MLMultiArrayDataTypeFloat32: v = [m[i] floatValue]; break;
        case MLMultiArrayDataTypeFloat16: v = [m[i] floatValue]; break;
        case MLMultiArrayDataTypeDouble: v = [m[i] doubleValue]; break;
        case MLMultiArrayDataTypeInt32: v = (double)[m[i] intValue]; break;
        default: fprintf(stderr, "output %s has dataType %ld, which this tool cannot read\n", name.UTF8String, (long)m.dataType); return -1;
        }
        if (isnan(v)) fputs("nan\n", f);
        else if (isinf(v)) fputs(v > 0 ? "inf\n" : "-inf\n", f);
        else fprintf(f, "%.9g\n", v);
    }
    return 0;
}

/* Write every output multiarray to `path`; returns the number written, or -1 on failure (message printed). */
static int dump_outputs(id<MLFeatureProvider> out, const char *path)
{
    if (!path) return 0;
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); return -1; }
    int n = 0;
    for (NSString *name in out.featureNames) {
        MLFeatureValue *v = [out featureValueForName:name];
        if (!v || v.type != MLFeatureTypeMultiArray) continue;
        if (dump_feature(f, name, v.multiArrayValue) != 0) { fclose(f); return -1; }
        n++;
    }
    if (fclose(f) != 0) { fprintf(stderr, "writing %s failed\n", path); return -1; }
    return n;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        args a; const int pa = parse(argc, argv, &a);
        if (pa <= 0) return pa < 0 ? 0 : 2;
        if (!a.live) {
            printf("arguments parsed (no model loaded; pass --live to run):\n  model %s\n  units %s\n  timeout %ld ms\n  dump-out %s\n", a.model, a.units, a.timeout_ms, a.dump_out ?: "(none)");
            return 0;
        }
        /* -- --live: from here on a model is loaded and run. -- */
        NSString *path = [NSString stringWithUTF8String:a.model];
        if (![NSFileManager.defaultManager fileExistsAtPath:path]) { fprintf(stderr, "no model at %s\n", a.model); return 1; }
        const uint64_t kills0 = sysctl_u64("debug.phx_hang_kills"), faults0 = sysctl_u64("debug.phxfb_zc_faults");
        MLModelConfiguration *cfg = [MLModelConfiguration new];
        cfg.computeUnits = compute_units(a.units);
        NSError *err = nil;
        MLModel *model = [MLModel modelWithContentsOfURL:[NSURL fileURLWithPath:path] configuration:cfg error:&err];
        if (!model) { fprintf(stderr, "model: %s\n", err.localizedDescription.UTF8String); return 1; }
        MLModelDescription *desc = model.modelDescription;
        NSMutableDictionary<NSString *, MLFeatureValue *> *values = [NSMutableDictionary new];
        for (NSString *name in desc.inputDescriptionsByName) {
            MLFeatureDescription *d = desc.inputDescriptionsByName[name];
            printf("  input %s: %s\n", name.UTF8String, shape(d).UTF8String);
            MLFeatureValue *v = zeros(d);
            if (!v) { fprintf(stderr, "input %s is not a multiarray: this tool binds only multiarray inputs\n", name.UTF8String); return 1; }
            values[name] = v;
        }
        NSError *derr = nil;
        MLDictionaryFeatureProvider *input = [[MLDictionaryFeatureProvider alloc] initWithDictionary:values error:&derr];
        if (!input) { fprintf(stderr, "inputs: %s\n", derr.localizedDescription.UTF8String); return 1; }
        printf("  model %s\n  units %s\n", a.model, a.units);
        __block NSError *perr = nil;
        __block id<MLFeatureProvider> out = nil;
        __block int done = 0;
        const double t0 = CACurrentMediaTime();
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            out = [model predictionFromFeatures:input options:[MLPredictionOptions new] error:&perr];
            done = 1;
        });
        while (!done && (CACurrentMediaTime() - t0) * 1000.0 < (double)a.timeout_ms) usleep(2000);
        const double ms = (CACurrentMediaTime() - t0) * 1000.0;
        const uint64_t kills1 = sysctl_u64("debug.phx_hang_kills"), faults1 = sysctl_u64("debug.phxfb_zc_faults");
        const int killed = (kills1 != UINT64_MAX && kills0 != UINT64_MAX && kills1 > kills0) || (faults1 != UINT64_MAX && faults0 != UINT64_MAX && faults1 > faults0);
        printf("  prediction %s, error %s\n  elapsed %.3f ms\n", done ? "returned" : "TIMED OUT", perr ? perr.localizedDescription.UTF8String : "none", ms);
        int dumped = 0;
        if (out) {
            for (NSString *name in out.featureNames) printf("  output %s\n", name.UTF8String);
            dumped = dump_outputs(out, a.dump_out);
            if (dumped >= 0) printf("  dumped %d multiarray output(s) to %s\n", dumped, a.dump_out);
        }
        printf("  debug.phx_hang_kills %llu -> %llu, debug.phxfb_zc_faults %llu -> %llu\n", (unsigned long long)kills0, (unsigned long long)kills1,
               (unsigned long long)faults0, (unsigned long long)faults1);
        return killed ? 4 : !done ? 3 : perr || dumped < 0 ? 1 : 0;
    }
}
