// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
// Offline unit tests for the NullArcStatus GPU PerformanceStatistics parser and the JSON5 device profiles.
#import <Foundation/Foundation.h>
#import "Profile.h"
#import "SystemMetrics.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static BOOL closeTo(double a, double b, double eps) {
    return fabs(a - b) <= eps;
}

static void testGpuParserAmd(void) {
    NSDictionary *stats = @{
        @"Device Utilization %": @30,
        @"vramUsedBytes": @672432128,
        @"vramFreeBytes": @3622535168ULL,
        @"inUseVidMemoryBytes": @672432128,
        @"inUseSysMemoryBytes": @1275940864,
        @"gartUsedBytes": @336195584,
        @"gartSizeBytes": @536870912,
        @"GPU Core Clock(MHz)": @800,
        @"GPU Memory Clock": @937,
        @"Temperature(C)": @39,
        @"GPU Power(mW)": @18857,
        @"Total Power(W)": @25,
    };
    ErhaiGpuSample g = ErhaiParseGpuPerformanceStatistics(stats, 4096);
    assert(g.valid);
    assert(g.utilizationValid && closeTo(g.utilizationPct, 30.0, 1e-6));
    assert(g.vramValid);
    assert(g.vramUsedBytes == 672432128ULL);
    assert(g.vramFreeBytes == 3622535168ULL);
    assert(g.vramTotalBytes == 4294967296ULL);
    assert(g.vidUsedValid && g.inUseVidMemoryBytes == 672432128ULL);
    assert(g.sysUsedValid && g.inUseSysMemoryBytes == 1275940864ULL);
    assert(g.gartValid && g.gartUsedBytes == 336195584ULL && g.gartTotalBytes == 536870912ULL);
    assert(g.coreClockValid && closeTo(g.coreClockMhz, 800.0, 1e-6));
    assert(g.memClockValid && closeTo(g.memClockMhz, 937.0, 1e-6));
    assert(g.tempValid && closeTo(g.tempC, 39.0, 1e-6));
    assert(g.powerValid && closeTo(g.powerW, 18.857, 1e-6));
    assert(g.totalPowerValid && closeTo(g.totalPowerW, 25.0, 1e-6));
}

static void testGpuParserVramFallbackAndAltKeys(void) {
    // Only vramUsedBytes is published; VRAM,totalMB supplies the total.
    NSDictionary *stats = @{
        @"vramUsedBytes": @268435456,
        @"GPU Activity(%)": @12,
        @"GPU Core Clock": @1100,
        @"GPU Memory Clock(MHz)": @1000,
        @"GPU Power(mW)": @5000,
    };
    ErhaiGpuSample g = ErhaiParseGpuPerformanceStatistics(stats, 4096);
    assert(g.valid);
    assert(g.utilizationValid && closeTo(g.utilizationPct, 12.0, 1e-6));
    assert(g.vramValid && g.vramUsedBytes == 268435456ULL);
    assert(g.vramTotalBytes == 4096ULL * 1048576ULL);
    assert(g.vramFreeBytes == g.vramTotalBytes - g.vramUsedBytes);
    assert(g.coreClockValid && closeTo(g.coreClockMhz, 1100.0, 1e-6));
    assert(g.memClockValid && closeTo(g.memClockMhz, 1000.0, 1e-6));
    assert(g.powerValid && closeTo(g.powerW, 5.0, 1e-6));
    assert(!g.tempValid && !g.gartValid && !g.sysUsedValid);
}

static void testGpuParserAppleSiliconFallback(void) {
    NSDictionary *stats = @{
        @"Device Utilization %": @5,
        @"In use system memory": @123456789,
        @"In use video memory": @987654,
        @"GPU Core Clock(MHz)": @1000,
    };
    ErhaiGpuSample g = ErhaiParseGpuPerformanceStatistics(stats, 0);
    assert(g.valid);
    assert(g.sysUsedValid && g.inUseSysMemoryBytes == 123456789ULL);
    assert(g.vidUsedValid && g.inUseVidMemoryBytes == 987654ULL);
    assert(g.utilizationValid && closeTo(g.utilizationPct, 5.0, 1e-6));
    assert(g.coreClockValid && closeTo(g.coreClockMhz, 1000.0, 1e-6));
    assert(!g.vramValid);
}

static void testGpuParserMissingKeys(void) {
    assert(!ErhaiParseGpuPerformanceStatistics(nil, 4096).valid);
    assert(!ErhaiParseGpuPerformanceStatistics(@{}, 4096).valid);
    NSDictionary *other = @{ @"surfaceCount": @3, @"clientSharedAllocatedBytes": @1024 };
    ErhaiGpuSample g = ErhaiParseGpuPerformanceStatistics(other, 4096);
    assert(!g.valid && !g.utilizationValid && !g.vramValid && !g.coreClockValid && !g.tempValid && !g.powerValid);

    // gartUsedBytes without a size/free total is not a valid GTT total.
    NSDictionary *noGartTotal = @{ @"gartUsedBytes": @1024 };
    g = ErhaiParseGpuPerformanceStatistics(noGartTotal, 0);
    assert(g.valid && !g.gartValid && g.gartUsedBytes == 1024ULL);
}

static NSString *rootPath(void) {
    const char *root = getenv("NULLARC_STATUS_ROOT");
    assert(root && root[0] != '\0');
    return [NSString stringWithUTF8String:root];
}

static void testBuiltinNullArcProfile(void) {
    NSString *path = [rootPath() stringByAppendingPathComponent:@"resources/profiles/nullarc-thinkbook-780m.json5"];
    ErhaiProfile *profile = [ErhaiProfile profileAtPath:path];
    assert(profile != nil);
    assert([profile.path isEqualToString:path]);
    assert([profile.deviceSymbol isEqualToString:@"laptopcomputer"]);
    assert([profile.deviceName isEqualToString:@"ThinkBook 16 G6+ AHP"]);
    assert([profile.platformGithub isEqualToString:@"AgnoyZ/nullarc"]);
    assert([profile.platformAuthor isEqualToString:@"AgnoyZ"]);
    assert([profile.platformName isEqualToString:@"nullarc"]);
    assert([profile.clusterNames isEqualToArray:@[@"Zen 4"]]);
    assert(profile.bootSwitch == nil);
    assert(profile.controls.count == 0);
    assert([profile.defaultPrefs[@"ShowBarGpu"] isEqual:@YES]);
    assert([profile.defaultPrefs[@"ShowPanelGpu"] isEqual:@YES]);
    assert([profile.defaultPrefs[@"ShowPanelNullArc"] isEqual:@YES]);
    assert([profile.defaultPrefs[@"ShowHTCores"] isEqual:@NO]);

    NSArray<NSString *> *slots = profile.hardwareSlots;
    for (NSString *slot in @[@"cpu_temp", @"gpu_name", @"gpu_max_freq", @"gpu_limit_freq", @"gpu_temp",
                             @"skin_temp", @"refresh_rate"]) {
        assert([slots containsObject:slot]);
    }
    assert([[profile source:kErhaiSlotGpuName] string] && [[[profile source:kErhaiSlotGpuName] string] isEqualToString:@"AMD Radeon 780M"]);
    assert(!profile.managesApp);
}

static void testExampleProfileSchemaCompatibility(void) {
    NSString *path = [rootPath() stringByAppendingPathComponent:@"docs/examples/onepluspad-2pro.json5"];
    ErhaiProfile *profile = [ErhaiProfile profileAtPath:path];
    assert(profile != nil);
    assert(profile.bootSwitch != nil);
    assert(profile.bootSwitch.targets.count == 5);
    assert(profile.controls.count == 1);
    assert([profile.controls.firstObject.identifier isEqualToString:@"auto-rotate"]);
    assert([profile.platformGithub isEqualToString:@"yzddmr6/onepluspad-2pro-macos"]);
    assert(profile.managesApp);
    assert(profile.networkClasses.count == 3);
    assert([[profile source:kErhaiSlotGpuName] string] && [[[profile source:kErhaiSlotGpuName] string] isEqualToString:@"Adreno 830"]);
}

static void testProfileRejectsInvalid(void) {
    NSString *dir = NSTemporaryDirectory();
    NSString *schema2 = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"nullarc-status-schema2-%d.json5", getpid()]];
    NSString *broken = [dir stringByAppendingPathComponent:[NSString stringWithFormat:@"nullarc-status-broken-%d.json5", getpid()]];
    [@"{ schema: 2 }" writeToFile:schema2 atomically:YES encoding:NSUTF8StringEncoding error:nil];
    [@"{ not valid json5" writeToFile:broken atomically:YES encoding:NSUTF8StringEncoding error:nil];
    assert([ErhaiProfile profileAtPath:schema2] == nil);
    assert([ErhaiProfile profileAtPath:broken] == nil);
    assert([ErhaiProfile profileAtPath:@"/nonexistent/nullarc-status/profile.json5"] == nil);
    [[NSFileManager defaultManager] removeItemAtPath:schema2 error:nil];
    [[NSFileManager defaultManager] removeItemAtPath:broken error:nil];
}

int main(void) {
    @autoreleasepool {
        testGpuParserAmd();
        testGpuParserVramFallbackAndAltKeys();
        testGpuParserAppleSiliconFallback();
        testGpuParserMissingKeys();
        testBuiltinNullArcProfile();
        testExampleProfileSchemaCompatibility();
        testProfileRejectsInvalid();
        puts("nullarc_metrics_test: passed");
    }
    return 0;
}
