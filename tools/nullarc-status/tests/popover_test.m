// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
#import "StatusPopoverView.h"
#import "StatusFormat.h"
#include <assert.h>
#include <stdlib.h>

// Preferences come from the registration domain only, so a run writes nothing to the user's defaults.
static ErhaiPrefStore *store(BOOL expanded, BOOL compute) {
    return [[ErhaiPrefStore alloc] initWithProfileDefaults:@{
        @"ShowPanelCompute": @(compute),
        @"ShowPanelGpu": @YES,
        @"ShowPanelNetwork": @YES,
        @"ShowPanelPower": @YES,
        @"ShowPanelNullArc": @YES,
        @"ShowPanelBootSwitch": @YES,
        @"ExpandAllDetails": @(expanded),
    }];
}

// The panel as the profile given with -ProfilePath configures it, with that device's facts in place of this Mac's.
static ErhaiPanelModel *model(ErhaiProfile *profile, ErhaiPrefStore *prefs) {
    ErhaiMetricsCollector *metrics = [[ErhaiMetricsCollector alloc] initWithProfile:profile];
    ErhaiPanelModel *m = [ErhaiPanelModel modelWithProfile:profile metrics:metrics
                                                  controls:ErhaiMakeControls(profile, prefs)];
    m.deviceName = @"Tablet Pro";
    m.macOSLabel = @"macOS 27.2.1";
    m.platformVersion = @"0.14.0";
    m.platformCommit = @"abc1234def";
    m.author = @"author";
    m.kernelRelease = @"25.0.0";
    return m;
}

static ErhaiStatusPopoverController *panel(ErhaiProfile *profile, BOOL expanded) {
    ErhaiPrefStore *prefs = store(expanded, YES);
    ErhaiStatusPopoverController *c = [[ErhaiStatusPopoverController alloc] initWithModel:model(profile, prefs)
                                                                                    store:prefs];
    (void)c.view;
    NSMutableArray *targets = [NSMutableArray array];
    for (ErhaiBootTarget *t in profile.bootSwitch.targets) if (t.button) [targets addObject:t];
    [c updateBootTargets:targets pendingLabel:nil];
    return c;
}

static ErhaiGpuSample sampleGpu(void) {
    ErhaiGpuSample g = {0};
    g.valid = YES;
    g.utilizationValid = YES;
    g.utilizationPct = 30;
    g.vramValid = YES;
    g.vramUsedBytes = 672432128ULL;
    g.vramFreeBytes = 3622535168ULL;
    g.vramTotalBytes = 4294967296ULL;
    g.vidUsedValid = YES;
    g.inUseVidMemoryBytes = 672432128ULL;
    g.sysUsedValid = YES;
    g.inUseSysMemoryBytes = 1275940864ULL;
    g.gartValid = YES;
    g.gartUsedBytes = 336195584ULL;
    g.gartTotalBytes = 536870912ULL;
    g.coreClockValid = YES;
    g.coreClockMhz = 800;
    g.memClockValid = YES;
    g.memClockMhz = 937;
    g.tempValid = YES;
    g.tempC = 39;
    g.powerValid = YES;
    g.powerW = 18.857;
    g.totalPowerValid = YES;
    g.totalPowerW = 25;
    return g;
}

static ErhaiNullArcSample sampleNullArc(void) {
    ErhaiNullArcSample n = {0};
    n.present = YES;
    n.cpuTempValid = YES;
    n.cpuTempC = 36.62;
    n.gfxTempValid = YES;
    n.gfxTempC = 34.87;
    n.stapmValid = YES;
    n.stapmCurW = 8;
    n.stapmOpnW = 54;
    n.socketValid = YES;
    n.socketW = 4.75;
    n.pmfValid = YES;
    n.pmfSupported = YES;
    n.pmfDisarmed = NO;
    n.pmfAppliesValid = YES;
    n.pmfApplies = 97;
    n.throttlerValid = YES;
    n.throttler = 1;
    n.cppcBoostValid = YES;
    n.cppcBoost = 1;
    n.cppcMaxValid = YES;
    n.cppcMax = 160;
    n.cppcEppValid = YES;
    n.cppcEpp = 160;
    n.refreshValid = YES;
    n.refreshHz = 120;
    n.brightnessValid = YES;
    n.brightnessPct = 100;
    n.zerocopyValid = YES;
    n.zerocopy = 1;
    n.asyncZcValid = YES;
    n.asyncZc = 0;
    n.hwCursorValid = YES;
    n.hwCursor = 1;
    n.vcnGpuvmValid = YES;
    n.vcnGpuvm = 1;
    n.vcnErrorsValid = YES;
    n.vcnErrors = 0;
    n.vcnResetsValid = YES;
    n.vcnResets = 0;
    n.faultsValid = YES;
    for (unsigned i = 0; i < kErhaiFaultCount; ++i) n.faultPresent[i] = YES;
    return n;
}

static void feedWith(ErhaiStatusPopoverController *c, double totalGiB, double swapGiB, int pressure,
                     ErhaiCpuSample cpu, ErhaiGpuSample gpu, ErhaiNullArcSample nullArc) {
    const uint64_t gib = 1ULL << 30;
    double history[kErhaiSparklineCap] = { 10, 20, 15, 30, 25, 23 };
    uint64_t total = (uint64_t)(totalGiB * gib);
    ErhaiMemSample mem = { .valid = YES, .totalBytes = total, .usedBytes = total / 1000 * 999,
                           .appBytes = total / 10 * 7, .wiredBytes = total / 10 * 2, .compressedBytes = total / 10,
                           .usedPercent = 99.9 };
    ErhaiPanelDetails d = { .available = ErhaiAvailableClusterFreq | ErhaiAvailableCpuTemp | ErhaiAvailableSpeedLimit |
                                         ErhaiAvailableGpuFreq,
                            .clusterCount = 2, .cpuTempValid = YES, .cpuTempC = 45, .speedLimitValid = YES,
                            .speedLimitPct = 100, .loadValid = YES, .load = { 11.5, 1.2, 0.9 }, .swapValid = YES,
                            .swapUsedBytes = (uint64_t)(swapGiB * gib), .pressureValid = YES,
                            .pressureLevel = pressure, .addressInterface = "en10", .address = "192.168.177.200",
                            .gpuIrqActive = YES, .gpuTempValid = YES, .gpuTempC = 105, .skinTempValid = YES,
                            .skinTempC = 55, .gpuFreqValid = YES, .gpuMaxMhz = 1100, .gpuLimitMhz = 900,
                            .displayValid = YES, .displayWidthPx = 2800, .displayHeightPx = 2000,
                            .displayRefreshHz = 144, .brightnessValid = YES, .brightnessPct = 100,
                            .storageValid = YES, .storageTotalBytes = 1907 * gib, .storageUsedBytes = 1000 * gib,
                            .uptimeSeconds = 99 * 86400 + 23 * 3600 };
    d.clusters[0] = (ErhaiClusterInfo){ .cores = 2, .freqValid = YES, .mhz = 4320, .limitMhz = 4320 };
    d.clusters[1] = (ErhaiClusterInfo){ .cores = 6, .freqValid = YES, .mhz = 3532.8, .limitMhz = 3532.8 };
    ErhaiNetSample net = { .valid = YES, .activeLink = YES, .primaryKind = ErhaiNetLinkWiFi, .primaryInterface = "en0",
                           .rxBytesPerSec = 1258291, .txBytesPerSec = 30720, .totalRxPackets = 123456789,
                           .totalTxPackets = 98765432, .totalErrors = 12345 };
    ErhaiPowerSample p = { .valid = YES, .batteryInstalled = YES, .online = YES, .charging = YES, .percent = 76,
                           .temperatureC = 32, .temperatureValid = YES, .timeToFullMin = 125,
                           .adapterDescription = "PD 3.0 USB-C Power Adapter", .healthValid = YES, .healthPct = 100,
                           .cyclesValid = YES, .cycleCount = 1500, .inputMv = 11000, .inputMa = 5900,
                           .inputW = 65, .loadW = 15, .batteryW = 50, .fastCharging = YES };
    [c updateWithCpu:cpu cpuSparkline:history cpuCount:6 memory:mem details:d network:net rxSparkline:history
         txSparkline:history netCount:6 power:p gpu:gpu nullArc:nullArc thermalState:NSProcessInfoThermalStateCritical];
}

static void feed(ErhaiStatusPopoverController *c, double totalGiB, double swapGiB, int pressure) {
    ErhaiCpuSample cpu = { .valid = YES, .totalPercent = 23, .userPercent = 15, .systemPercent = 8,
                           .physicalCount = 2, .logicalCount = 4, .coreLoadValid = YES };
    cpu.corePercent[0] = 10; cpu.corePercent[1] = 20; cpu.corePercent[2] = 30; cpu.corePercent[3] = 40;
    feedWith(c, totalGiB, swapGiB, pressure, cpu, sampleGpu(), sampleNullArc());
}

static unsigned truncated(NSView *view) {
    unsigned n = 0;
    for (NSView *sub in view.subviews) {
        if (sub.hidden) continue;
        if ([sub isKindOfClass:[NSTextField class]]) {
            NSTextField *f = (NSTextField *)sub;
            CGFloat need = [f.cell cellSizeForBounds:NSMakeRect(0, 0, CGFLOAT_MAX, f.frame.size.height)].width;
            if (need > f.frame.size.width + 0.5) {
                fprintf(stderr, "truncated: \"%s\" needs %.1f, has %.1f\n", f.stringValue.UTF8String, need,
                        f.frame.size.width);
                ++n;
            }
        }
        n += truncated(sub);
    }
    return n;
}

// Memory of 8 to 128 GiB nearly full, swap up to tens of GiB, every pressure level: no text may be cut off.
static void testNothingTruncated(ErhaiProfile *profile) {
    ErhaiStatusPopoverController *c = panel(profile, YES);
    const double totals[] = { 8, 16, 24, 64, 128 };
    const double swaps[] = { 0, 0.1, 9.96, 45.5, 99.4 };
    const int pressures[] = { 1, 2, 4 };
    unsigned failures = 0;
    for (unsigned t = 0; t < 5; ++t) {
        for (unsigned w = 0; w < 5; ++w) {
            for (unsigned p = 0; p < 3; ++p) {
                feed(c, totals[t], swaps[w], pressures[p]);
                failures += truncated(c.view);
            }
        }
    }
    assert(failures == 0);
}

static void assertInside(NSView *view, NSView *parent) {
    if (!NSContainsRect(parent.bounds, view.frame)) {
        fprintf(stderr, "outside: %s %s frame=%s parent=%s bounds=%s\n",
                NSStringFromClass(view.class).UTF8String, view.description.UTF8String,
                NSStringFromRect(view.frame).UTF8String, NSStringFromClass(parent.class).UTF8String,
                NSStringFromRect(parent.bounds).UTF8String);
    }
    assert(NSContainsRect(parent.bounds, view.frame));
}

// The visible rows of a card's details stack 17 points apart inside the card.
static void assertRows(NSView *list, NSView *card) {
    if (list.hidden) return;
    assert(NSMaxY(list.frame) <= NSHeight(card.frame));
    NSRect previous = NSZeroRect;
    for (NSView *row in list.subviews) {
        if (row.hidden || ![row isKindOfClass:[NSTextField class]]) continue;
        assertInside(row, list);
        if (!NSIsEmptyRect(previous) && NSMinY(row.frame) != NSMinY(previous)) {
            assert(NSMinY(row.frame) == NSMinY(previous) + 17.0);
        }
        previous = row.frame;
    }
}

// The cards stack 8 points apart across the full width in the order of the panel, the popover fits them, every row
// and button stays inside its card, and the header's pills follow its labels.
static void testLayout(ErhaiProfile *profile) {
    CGFloat collapsedPower = 0;
    for (int expanded = 0; expanded < 2; ++expanded) {
        ErhaiStatusPopoverController *c = panel(profile, expanded);
        feed(c, 16, 0, 1);
        NSMutableArray<NSString *> *order = [@[@"computeRow", @"gpuCard", @"netCard", @"powerCard", @"nullArcCard",
                                               @"hwCard", @"expandToggleBtn", @"controlsCard", @"switchCard"] mutableCopy];
        if (!expanded) [order removeObject:@"hwCard"];
        if (!profile.bootSwitch) [order removeObject:@"switchCard"];
        CGFloat y = 0.0;
        for (NSString *name in order) {
            NSView *card = [c valueForKey:name];
            assert(!card.hidden && NSMinX(card.frame) == 0.0 && NSWidth(card.frame) == 336.0);
            assert(NSMinY(card.frame) == (y > 0.0 ? y + 8.0 : 0.0));
            y = NSMaxY(card.frame);
        }
        if (!profile.bootSwitch) assert(((NSView *)[c valueForKey:@"switchCard"]).hidden);
        assert(((NSView *)[c valueForKey:@"hwCard"]).hidden == !expanded);
        assert(NSHeight(((NSView *)[c valueForKey:@"dashboardGroup"]).frame) == y);
        assert(c.preferredContentSize.height == 60.0 + y + 12.0);

        NSView *cpu = [c valueForKey:@"cpuCard"], *mem = [c valueForKey:@"memCard"];
        assert(NSEqualSizes(cpu.frame.size, mem.frame.size) && NSMinX(mem.frame) == NSMaxX(cpu.frame) + 8.0);
        assert(NSHeight(cpu.frame) == NSHeight(((NSView *)[c valueForKey:@"computeRow"]).frame));
        NSView *power = [c valueForKey:@"powerCard"];
        if (!expanded) collapsedPower = NSHeight(power.frame);
        else assert(NSHeight(power.frame) > collapsedPower);
        for (NSArray *pair in @[@[@"cpuDetail", @"cpuCard"], @[@"memDetail", @"memCard"], @[@"gpuDetail", @"gpuCard"],
                                @[@"netDetail", @"netCard"], @[@"powerDetail", @"powerCard"],
                                @[@"nullArcDetail", @"nullArcCard"], @[@"hwDetail", @"hwCard"]]) {
            NSView *list = [c valueForKey:pair[0]], *card = [c valueForKey:pair[1]];
            if (card.hidden) continue;
            assert(list.hidden == !expanded);
            assertRows(list, card);
        }
        for (NSString *name in @[@"controlsCard", @"switchCard"]) {
            NSView *card = [c valueForKey:name];
            if (card.hidden) continue;
            for (NSView *button in card.subviews) {
                if (!button.hidden) assertInside(button, card);
            }
        }

        NSView *title = [c valueForKey:@"titleLabel"], *version = [c valueForKey:@"versionPill"];
        NSView *os = [c valueForKey:@"macOSField"], *author = [c valueForKey:@"authorPill"];
        NSView *more = [c valueForKey:@"moreBtn"];
        assert(NSMinX(version.frame) > NSMaxX(title.frame) && NSMaxX(version.frame) < NSMinX(more.frame));
        assert(NSMinX(author.frame) > NSMaxX(os.frame) && NSMaxX(author.frame) < NSMinX(more.frame));
    }
}

// NullArcStatus: the per-core grid lives inside the expanded CPU card, folds 8C/16T to 8 bars by default and keeps
// 12 non-2x threads as 12 bars; it is hidden when collapsed.
static void testCoreGrid(ErhaiProfile *profile) {
    ErhaiStatusPopoverController *collapsed = panel(profile, NO);
    feed(collapsed, 16, 0, 1);
    NSView *gridC = [collapsed valueForKey:@"cpuCoreView"];
    assert(gridC.hidden);

    ErhaiStatusPopoverController *c = panel(profile, YES);
    ErhaiCpuSample cpu = { .valid = YES, .totalPercent = 50, .userPercent = 30, .systemPercent = 20,
                           .physicalCount = 8, .logicalCount = 16, .coreLoadValid = YES };
    for (unsigned i = 0; i < 16; ++i) cpu.corePercent[i] = (double)(i * 5);
    feedWith(c, 16, 0, 1, cpu, sampleGpu(), sampleNullArc());
    NSView *grid = [c valueForKey:@"cpuCoreView"];
    assert(!grid.hidden);
    assertInside(grid, [c valueForKey:@"cpuCard"]);
    assert([[grid valueForKey:@"count"] unsignedIntValue] == 8);
    assert([[grid valueForKey:@"folded"] boolValue]);
    // 8 bars in 4 columns = 2 rows, so the grid is taller than collapsed and detail rows start below it.

    cpu.physicalCount = 8;
    cpu.logicalCount = 12;
    feedWith(c, 16, 0, 1, cpu, sampleGpu(), sampleNullArc());
    assert(!grid.hidden);
    assert([[grid valueForKey:@"count"] unsignedIntValue] == 12);
    assert(![[grid valueForKey:@"folded"] boolValue]);
}

// NullArcStatus: GPU and NullArc cards hide cleanly when their samples are unavailable.
static void testUnavailableCards(ErhaiProfile *profile) {
    ErhaiStatusPopoverController *c = panel(profile, NO);
    feed(c, 16, 0, 1);
    assert(!((NSView *)[c valueForKey:@"gpuCard"]).hidden);
    assert(!((NSView *)[c valueForKey:@"nullArcCard"]).hidden);

    ErhaiCpuSample cpu = { .valid = YES, .totalPercent = 5, .userPercent = 3, .systemPercent = 2,
                           .physicalCount = 8, .logicalCount = 16, .coreLoadValid = YES };
    ErhaiGpuSample gpu = {0};
    ErhaiNullArcSample na = {0};
    feedWith(c, 16, 0, 1, cpu, gpu, na);
    assert(((NSView *)[c valueForKey:@"gpuCard"]).hidden);
    assert(((NSView *)[c valueForKey:@"nullArcCard"]).hidden);
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        // Run with -ProfilePath naming a profile with a boot switch and controls, and the localizations beside the binary.
        assert(![NSLocalizedString(@"panel.cpu.title", nil) isEqualToString:@"panel.cpu.title"]);
        ErhaiProfile *profile = [ErhaiProfile load];
        assert(profile.bootSwitch && profile.controls.count > 0);

        ErhaiPrefStore *prefs = store(NO, YES);
        ErhaiStatusPopoverController *controller = [[ErhaiStatusPopoverController alloc]
            initWithModel:model(profile, prefs) store:prefs];
        NSView *root = controller.view;
        NSView *container = root.subviews.firstObject;
        NSSize dashboard = root.frame.size;
        controller.customizeMode = YES;

        // Stand in for the origin assigned by NSPopover after the mode switch.
        [root setFrameOrigin:NSMakePoint(13, 9)];
        NSRect customize = root.frame;
        assert(!NSEqualSizes(customize.size, dashboard));
        [controller prefsChanged];
        assert(NSEqualRects(root.frame, customize));
        assert(NSEqualRects(container.frame, root.bounds));

        controller.customizeMode = NO;
        assert(NSEqualSizes(root.frame.size, dashboard));
        assert(NSEqualPoints(root.frame.origin, customize.origin));
        assert(NSEqualRects(container.frame, root.bounds));

        // When hosted in an NSPopover, relayout must drive NSPopover.contentSize without
        // mutating the content view frame directly (which prevents NSPopover from growing
        // its window when expanding details and clips the top).
        NSPopover *popover = [[NSPopover alloc] init];
        ErhaiStatusPopoverController *hosted = [[ErhaiStatusPopoverController alloc] initWithModel:model(profile, prefs)
                                                                                             store:prefs];
        popover.contentViewController = hosted;
        hosted.owningPopover = popover;
        NSView *hostedRoot = hosted.view;
        NSSize collapsed = hosted.preferredContentSize;
        assert(NSEqualSizes(popover.contentSize, collapsed));
        [hostedRoot setFrameOrigin:NSMakePoint(13, 9)];
        NSRect beforeExpand = hostedRoot.frame;
        hosted.expanded = YES;
        assert(hosted.preferredContentSize.height > collapsed.height);
        assert(NSEqualSizes(popover.contentSize, hosted.preferredContentSize));
        assert(NSEqualPoints(hostedRoot.frame.origin, beforeExpand.origin));
        assert(NSEqualSizes(hostedRoot.frame.size, beforeExpand.size));

        testNothingTruncated(profile);
        testLayout(profile);
        testCoreGrid(profile);
        testUnavailableCards(profile);

        // The built-in NullArc profile has no boot switch and no OnePlus-only controls.
        const char *rootEnv = getenv("NULLARC_STATUS_ROOT");
        assert(rootEnv && rootEnv[0]);
        NSString *builtinPath = [[NSString stringWithUTF8String:rootEnv]
            stringByAppendingPathComponent:@"resources/profiles/nullarc-thinkbook-780m.json5"];
        ErhaiProfile *builtin = [ErhaiProfile profileAtPath:builtinPath];
        assert(builtin && builtin.bootSwitch == nil && builtin.controls.count == 0);
        assert(builtin.defaultPrefs[@"ShowBarGpu"] != nil);
        testLayout(builtin);
        testCoreGrid(builtin);
    }
    return 0;
}
