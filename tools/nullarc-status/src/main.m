// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
// ErhaiStatus: a lightweight macOS menu bar utility. Shows live CPU, memory, network and power telemetry in a Retina
// menu bar item and a Control Center–style popover; a device profile adds its own readings, quick controls and a
// switch to restart into other operating systems.
#import <AppKit/AppKit.h>
#import <IOKit/ps/IOPowerSources.h>
#import <QuartzCore/QuartzCore.h>
#import <ServiceManagement/ServiceManagement.h>
#import "BootSwitch.h"
#import "Controls.h"
#import "MenuBarRenderer.h"
#import "Prefs.h"
#import "Profile.h"
#import "StatusFormat.h"
#import "StatusPopoverView.h"
#import "UpdateChecker.h"
#include <math.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void limitedPowerCallback(void *context);
static void *kAppearanceKVOContext = &kAppearanceKVOContext;

@interface ErhaiStatusApp : NSObject <NSApplicationDelegate, NSPopoverDelegate, ErhaiStatusPopoverDelegate>
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSPopover *popover;
@property (nonatomic, strong) NSMenu *moreMenu;
@end

@implementation ErhaiStatusApp {
    ErhaiProfile *_profile;
    ErhaiPrefStore *_store;
    ErhaiMetricsCollector *_metrics;
    ErhaiMenuBarRenderer *_barRenderer;
    ErhaiStatusPopoverController *_popoverController;
    ErhaiUpdateController *_toolUpdater;
    ErhaiUpdateController *_platformUpdater;
    NSArray<ErhaiControl *> *_controls;
    NSMutableDictionary<NSString *, NSStatusItem *> *_controlItems;
    NSString *_toolVersion;
    NSString *_toolCommit;
    NSURL *_toolURL;

    NSString *_lastBarSignature;
    CALayer *_barContentLayer;
    ErhaiBarLayerState _barState;
    NSAppearanceName _lastAppearanceName;
    NSStatusBarButton *_observedButton;

    ErhaiCpuSample _cpu;
    ErhaiMemSample _mem;
    ErhaiNetSample _net;
    ErhaiPanelDetails _details;
    ErhaiPowerSample _power;
    ErhaiGpuSample _gpu;
    ErhaiNullArcSample _nullArc;
    NSProcessInfoThermalState _thermalState;

    double _cpuHistory[kErhaiSparklineCap];
    unsigned _cpuHistoryCount;
    double _rxHistory[kErhaiSparklineCap];
    double _txHistory[kErhaiSparklineCap];
    unsigned _netHistoryCount;

    BOOL _popoverOpen;
    BOOL _screenAsleep;
    BOOL _sessionActive;
    uint64_t _lastPopoverCloseTick;
    NSTimer *_launchOpenTimer;
    unsigned _launchOpenStepsLeft;
    NSTimer *_idleTimer;
    double _idleTimerInterval;
    NSTimer *_popoverTimer;
    CFRunLoopSourceRef _limitedPowerSource;

    NSMenuItem *_updateMenuItem;
    NSMenuItem *_toolUpdateMenuItem;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    _profile = [ErhaiProfile load];
    _store = [[ErhaiPrefStore alloc] initWithProfileDefaults:_profile.defaultPrefs];
    _controls = ErhaiMakeControls(_profile, _store);

    NSDictionary *info = [NSBundle mainBundle].infoDictionary;
    _toolVersion = info[@"CFBundleShortVersionString"];
    _toolCommit = info[@"NullArcStatusCommit"] ?: info[@"ErhaiStatusCommit"];
    NSString *repository = info[@"NullArcStatusRepository"] ?: info[@"ErhaiStatusRepository"];
    _toolURL = repository.length ? [NSURL URLWithString:[@"https://github.com/" stringByAppendingString:repository]] : nil;

    _metrics = [[ErhaiMetricsCollector alloc] initWithProfile:_profile];
    _thermalState = [NSProcessInfo processInfo].thermalState;
    _popoverController = [[ErhaiStatusPopoverController alloc]
        initWithModel:[ErhaiPanelModel modelWithProfile:_profile metrics:_metrics controls:_controls] store:_store];
    _popoverController.delegate = self;
    __weak typeof(self) weakSelf = self;
    for (ErhaiControl *control in _controls) {
        control.onChange = ^{
            [weakSelf controlChanged];
        };
    }

    NSString *snapshotPath = [defaults stringForKey:@"SnapshotPath"];
    if (snapshotPath.length > 0) {
        [self runSnapshot:snapshotPath.stringByExpandingTildeInPath];
        return;
    }

    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    _sessionActive = session ? [session[(__bridge NSString *)kCGSessionOnConsoleKey] boolValue] : YES;
    _screenAsleep = CGDisplayIsAsleep(CGMainDisplayID());
    _barRenderer = [[ErhaiMenuBarRenderer alloc] init];

    // A development build, without a version, is not offered updates.
    if (!_profile.managesApp && _toolVersion && repository.length) {
        _toolUpdater = [[ErhaiUpdateController alloc] initWithRepository:repository
                                                          currentVersion:_toolVersion
                                                                   title:info[@"CFBundleName"]
                                                                    hint:L(@"changelog.toolHint")
                                                              upgradeURL:nil];
        _toolUpdater.onStateChange = ^{
            [weakSelf refreshUpdateState];
        };
    }
    if (_profile.platformGithub && _profile.platformVersion) {
        _platformUpdater = [[ErhaiUpdateController alloc] initWithRepository:_profile.platformGithub
                                                              currentVersion:_profile.platformVersion
                                                                       title:_profile.platformName
                                                                        hint:L(@"changelog.platformHint")
                                                                  upgradeURL:_profile.upgradeURL];
        _platformUpdater.onStateChange = ^{
            [weakSelf refreshUpdateState];
        };
    }

    [self buildStatusBarAndPopover];
    [self buildMoreMenu];
    [self rebuildControlItems];
    for (ErhaiControl *control in _controls) [control refresh];
    _popoverController.launchAtLogin = SMAppService.mainAppService.status == SMAppServiceStatusEnabled;

    NSNotificationCenter *ws = [NSWorkspace sharedWorkspace].notificationCenter;
    [ws addObserver:self selector:@selector(onScreenSleep:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onScreenWake:) name:NSWorkspaceScreensDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onWillSleep:) name:NSWorkspaceWillSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onDidWake:) name:NSWorkspaceDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionResign:) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionBecome:) name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onThermalChange:)
                                                 name:NSProcessInfoThermalStateDidChangeNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onScreenParametersChange:)
                                                 name:NSApplicationDidChangeScreenParametersNotification
                                               object:nil];

    // Baseline sample so the menu bar renders live metrics immediately.
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _net = [_metrics sampleNetwork];
    _power = [_metrics readPowerFull:NO];
    _gpu = [_metrics sampleGpu];
    _nullArc = [_metrics sampleNullArc];
    [self pushNetSparklineSample];
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];

    // For measuring and photographing the panel: opens it once the status item's button is on a screen, checking
    // every 0.25 s for up to 3 s.
    if ([defaults boolForKey:@"OpenMenuAtLaunch"]) {
        _launchOpenStepsLeft = 12;
        _launchOpenTimer = [NSTimer scheduledTimerWithTimeInterval:0.25
                                                            target:self
                                                          selector:@selector(stepLaunchOpenPopover:)
                                                          userInfo:nil
                                                           repeats:YES];
    }
}

- (void)stepLaunchOpenPopover:(NSTimer *)timer {
    (void)timer;
    NSStatusBarButton *btn = self.statusItem.button;
    BOOL ready = ![self isSuspended] && btn.window.screen && NSWidth(btn.bounds) > 0.0;
    if (!ready && --_launchOpenStepsLeft > 0) return;
    [_launchOpenTimer invalidate];
    _launchOpenTimer = nil;
    if (!ready || self.popover.shown) return;
    self.popover.behavior = NSPopoverBehaviorApplicationDefined;
    self.popover.animates = NO;
    [NSApp activateIgnoringOtherApps:YES];
    [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
    self.popover.animates = YES;
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    [self stopAllTimersAndPowerSources];
    if (_observedButton) {
        [_observedButton removeObserver:self forKeyPath:@"effectiveAppearance" context:kAppearanceKVOContext];
        _observedButton = nil;
    }
    [[NSWorkspace sharedWorkspace].notificationCenter removeObserver:self];
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

#pragma mark - Snapshot

// Draws the panel into a PNG and quits: no status item, network, permission prompt or login item.
- (void)runSnapshot:(NSString *)path {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSString *appearance = [defaults stringForKey:@"SnapshotAppearance"];
    if (appearance) {
        NSApp.appearance = [NSAppearance appearanceNamed:[appearance isEqualToString:@"dark"] ? NSAppearanceNameDarkAqua
                                                                                            : NSAppearanceNameAqua];
    }
    (void)_popoverController.view;
    _popoverController.expanded = [defaults boolForKey:@"SnapshotExpanded"];
    _popoverController.customizeMode = [defaults boolForKey:@"SnapshotCustomize"];
    [self sampleAllForPanel];
    // CPU usage and network rates are differences between two samples.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [self sampleAllForPanel];
        [self refreshPopoverBootSwitch];
        if (![[self->_popoverController snapshotPNG] writeToFile:path atomically:YES]) {
            fprintf(stderr, "ErhaiStatus: cannot write %s\n", path.UTF8String);
        }
        [NSApp terminate:nil];
    });
}

- (void)sampleAllForPanel {
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _net = [_metrics sampleNetwork];
    _details = [_metrics sampleDetails:[_popoverController detailsNeeded] primaryInterface:_net.primaryInterface];
    _power = [_metrics readPowerFull:YES];
    _gpu = [_metrics sampleGpu];
    _nullArc = [_metrics sampleNullArc];
    _thermalState = [NSProcessInfo processInfo].thermalState;
    [self pushCpuSparklineSample];
    [self pushNetSparklineSample];
    [self refreshPopoverTelemetry];
}

#pragma mark - Status Items & Menus

- (void)buildStatusBarAndPopover {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSStatusBarButton *btn = self.statusItem.button;
    btn.title = @"";
    btn.imagePosition = NSImageOnly;
    if (btn) {
        btn.wantsLayer = YES;
        _barContentLayer = [CALayer layer];
        _barContentLayer.contentsGravity = kCAGravityCenter;
        _barContentLayer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        _barContentLayer.frame = btn.bounds;
        [btn.layer addSublayer:_barContentLayer];
        [btn addObserver:self forKeyPath:@"effectiveAppearance" options:0 context:kAppearanceKVOContext];
        _observedButton = btn;
    }
    btn.target = self;
    btn.action = @selector(togglePopover:);
    [btn sendActionOn:(NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown)];

    self.popover = [[NSPopover alloc] init];
    self.popover.behavior = NSPopoverBehaviorTransient;
    self.popover.animates = YES;
    self.popover.delegate = self;
    self.popover.contentViewController = _popoverController;
    _popoverController.owningPopover = self.popover;
}

// The one More menu, grouped as an app menu: about, updates, customizing, quit.
- (void)buildMoreMenu {
    self.moreMenu = [[NSMenu alloc] initWithTitle:@""];
    self.moreMenu.autoenablesItems = NO;
    NSMenuItem *(^add)(NSString *, SEL, NSString *) = ^NSMenuItem *(NSString *title, SEL action, NSString *key) {
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:key];
        item.target = self;
        [self.moreMenu addItem:item];
        return item;
    };
    add([NSString stringWithFormat:L(@"about.menu"), NSProcessInfo.processInfo.processName], @selector(showAbout:), @"");
    [self.moreMenu addItem:[NSMenuItem separatorItem]];
    if (_platformUpdater) {
        _updateMenuItem = add(L(@"update.check"), @selector(handleUpdateAction:), @"");
        add(L(@"menu.changelog"), @selector(showChangelog:), @"");
    }
    if (_toolUpdater) {
        _toolUpdateMenuItem = add(@"", @selector(showToolUpdate:), @"");
        _toolUpdateMenuItem.hidden = YES;
    }
    if (_platformUpdater) [self.moreMenu addItem:[NSMenuItem separatorItem]];
    add(L(@"menu.customize"), @selector(openCustomizeFromMenu:), @",");
    [self.moreMenu addItem:[NSMenuItem separatorItem]];
    add(L(@"app.quit"), @selector(quitApp:), @"q");
}

- (void)rebuildControlItems {
    if (!_controlItems) _controlItems = [NSMutableDictionary dictionary];
    for (ErhaiControl *control in _controls) {
        BOOL wanted = [_store control:control.identifier inBar:YES];
        NSStatusItem *item = _controlItems[control.identifier];
        if (wanted && !item) {
            item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSSquareStatusItemLength];
            NSImage *img = [NSImage imageWithSystemSymbolName:control.symbol accessibilityDescription:control.label];
            img.template = YES;
            item.button.image = img;
            item.button.toolTip = control.label;
            item.button.target = control;
            item.button.action = @selector(toggle);
            _controlItems[control.identifier] = item;
        } else if (!wanted && item) {
            [[NSStatusBar systemStatusBar] removeStatusItem:item];
            [_controlItems removeObjectForKey:control.identifier];
        }
    }
    [self refreshControlItems];
}

// A control's own menu bar item is dimmed while the control is off, or not yet allowed.
- (void)refreshControlItems {
    for (ErhaiControl *control in _controls) {
        NSStatusItem *item = _controlItems[control.identifier];
        if (!item) continue;
        item.button.alphaValue = control.state == ErhaiControlOn ? 1.0 : 0.4;
    }
}

- (void)controlChanged {
    [_popoverController updateControls];
    [self refreshControlItems];
}

#pragma mark - Sparklines & Bar Image

- (void)pushCpuSparklineSample {
    if (!_cpu.valid) return;
    erhai_sparkline_push(_cpuHistory, kErhaiSparklineCap, &_cpuHistoryCount, erhai_clamp_percent(_cpu.totalPercent));
}

- (void)pushNetSparklineSample {
    if (!_net.valid) return;
    unsigned rxCount = _netHistoryCount;
    unsigned txCount = _netHistoryCount;
    erhai_sparkline_push(_rxHistory, kErhaiSparklineCap, &rxCount, (double)_net.rxBytesPerSec);
    erhai_sparkline_push(_txHistory, kErhaiSparklineCap, &txCount, (double)_net.txBytesPerSec);
    _netHistoryCount = rxCount;
}

- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
    if (context == kAppearanceKVOContext) {
        __weak typeof(self) weakSelf = self;
        dispatch_async(dispatch_get_main_queue(), ^{
            ErhaiStatusApp *strongSelf = weakSelf;
            if (!strongSelf || [strongSelf isSuspended]) return;
            [strongSelf updateStatusBarImage];
        });
        return;
    }
    [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
}

- (BOOL)powerInBar {
    ErhaiPrefs prefs = _store.prefs;
    return prefs.flags[ErhaiFlagBarPower] && (_power.online || prefs.flags[ErhaiFlagBarPowerOnBattery]);
}

- (void)onScreenParametersChange:(NSNotification *)notification {
    (void)notification;
    [_metrics displayChanged];
    if ([self isSuspended]) return;
    [self updateStatusBarImage];
}

- (void)updateStatusBarImage {
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn || !_barContentLayer) return;

    ErhaiPrefs prefs = _store.prefs;
    NSString *sig = [_barRenderer signatureForPrefs:prefs cpu:_cpu memory:_mem network:_net power:_power gpu:_gpu];
    NSAppearance *appearance = btn.effectiveAppearance ?: [NSAppearance currentDrawingAppearance];
    NSAppearanceName appearanceName = appearance.name ?: @"";
    CGFloat scale = btn.window.backingScaleFactor;
    if (scale < 1.0) scale = [NSScreen mainScreen].backingScaleFactor;
    if (scale < 1.0) scale = 1.0;

    if (!erhai_bar_should_render(&_barState,
                                 [sig isEqualToString:_lastBarSignature],
                                 [appearanceName isEqualToString:_lastAppearanceName],
                                 scale)) {
        return;
    }

    CGFloat newWidth = 0.0;
    CGImageRef cgImg = [_barRenderer createBarCGImageForPrefs:prefs
                                                          cpu:_cpu
                                                       memory:_mem
                                                      network:_net
                                                        power:_power
                                                          gpu:_gpu
                                                   appearance:appearance
                                                        scale:scale
                                                     outWidth:&newWidth];
    if (!cgImg) return;

    _lastBarSignature = sig;
    _lastAppearanceName = [appearanceName copy];

    if (erhai_bar_commit_needs_resize(&_barState, newWidth, scale)) {
        self.statusItem.length = newWidth;
    }

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _barContentLayer.contentsScale = scale;
    _barContentLayer.contents = (__bridge id)cgImg;
    [CATransaction commit];
    CGImageRelease(cgImg);
}

- (void)refreshPopoverTelemetry {
    [_popoverController updateWithCpu:_cpu
                         cpuSparkline:_cpuHistory
                             cpuCount:_cpuHistoryCount
                               memory:_mem
                              details:_details
                              network:_net
                          rxSparkline:_rxHistory
                          txSparkline:_txHistory
                             netCount:_netHistoryCount
                                power:_power
                                  gpu:_gpu
                              nullArc:_nullArc
                         thermalState:_thermalState];
}

- (void)refreshPopoverBootSwitch {
    ErhaiBootSwitchSpec *spec = _profile.bootSwitch;
    if (!spec || !_store.prefs.flags[ErhaiFlagPanelBootSwitch]) return;
    NSString *pending = ErhaiBootPending(spec);
    NSString *pendingLabel = pending;
    for (ErhaiBootTarget *target in spec.targets) {
        if ([target.identifier isEqualToString:pending]) pendingLabel = target.label;
    }
    [_popoverController updateBootTargets:ErhaiBootTargetsPresent(spec) pendingLabel:pendingLabel];
}

- (void)refreshUpdateState {
    switch (_platformUpdater.state) {
        case ErhaiUpdateStateIdle:
            _updateMenuItem.title = L(@"update.check");
            _updateMenuItem.enabled = YES;
            break;
        case ErhaiUpdateStateChecking:
            _updateMenuItem.title = L(@"update.checking");
            _updateMenuItem.enabled = NO;
            break;
        case ErhaiUpdateStateUpToDate:
            _updateMenuItem.title = L(@"update.upToDate");
            _updateMenuItem.enabled = YES;
            break;
        case ErhaiUpdateStateAvailable:
            _updateMenuItem.title = [NSString stringWithFormat:L(@"update.available"),
                                     _platformUpdater.latestAvailableVersion ?: @""];
            _updateMenuItem.enabled = YES;
            break;
        case ErhaiUpdateStateFailed:
            _updateMenuItem.title = L(@"update.failed");
            _updateMenuItem.enabled = YES;
            break;
    }
    [_popoverController updatePlatformRelease:_platformUpdater.state
                                latestVersion:_platformUpdater.latestAvailableVersion];
    BOOL toolUpdate = _toolUpdater.state == ErhaiUpdateStateAvailable;
    _toolUpdateMenuItem.hidden = !toolUpdate;
    if (toolUpdate) {
        _toolUpdateMenuItem.title = [NSString stringWithFormat:L(@"update.to"), _toolUpdater.latestAvailableVersion];
    }
    [_popoverController setToolUpdateAvailable:toolUpdate];
}

#pragma mark - Timers, Power Sources, and Zero-Wakeup Sleep Lifecycle

- (BOOL)isSuspended {
    return _screenAsleep || !_sessionActive;
}

- (void)attachLimitedPowerSource {
    if (_limitedPowerSource) return;
    _limitedPowerSource = IOPSCreateLimitedPowerNotification(limitedPowerCallback, (__bridge void *)self);
    if (_limitedPowerSource) {
        CFRunLoopAddSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    }
}

- (void)detachLimitedPowerSource {
    if (!_limitedPowerSource) return;
    CFRunLoopRemoveSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    CFRelease(_limitedPowerSource);
    _limitedPowerSource = NULL;
}

- (void)stopAllTimersAndPowerSources {
    [_launchOpenTimer invalidate];
    _launchOpenTimer = nil;
    [_idleTimer invalidate];
    _idleTimer = nil;
    _idleTimerInterval = 0.0;
    [_popoverTimer invalidate];
    _popoverTimer = nil;
    [self detachLimitedPowerSource];
}

- (void)updateActiveSubscriptions {
    if ([self isSuspended]) {
        if (self.popover.shown) {
            [self.popover performClose:nil];
        }
        [self stopAllTimersAndPowerSources];
        return;
    }

    [self attachLimitedPowerSource];

    if (_popoverOpen) {
        [_idleTimer invalidate];
        _idleTimer = nil;
        _idleTimerInterval = 0.0;

        // The open panel refreshes every second, the shortest interval offered.
        if (!_popoverTimer) {
            _popoverTimer = [NSTimer timerWithTimeInterval:kErhaiRefreshChoices[0]
                                                    target:self
                                                  selector:@selector(tickPopoverOpen:)
                                                  userInfo:nil
                                                   repeats:YES];
            _popoverTimer.tolerance = 0.1 * kErhaiRefreshChoices[0];
            [[NSRunLoop mainRunLoop] addTimer:_popoverTimer forMode:NSRunLoopCommonModes];
        }
        return;
    }

    [_popoverTimer invalidate];
    _popoverTimer = nil;

    ErhaiPrefs prefs = _store.prefs;
    BOOL needIdleTimer = prefs.flags[ErhaiFlagBarCpu] || prefs.flags[ErhaiFlagBarMemory] ||
                         prefs.flags[ErhaiFlagBarNetwork] || prefs.flags[ErhaiFlagBarGpu] || [self powerInBar];
    double desiredIv = prefs.refreshSec;

    if (needIdleTimer) {
        if (_idleTimer && fabs(_idleTimerInterval - desiredIv) > 0.05) {
            [_idleTimer invalidate];
            _idleTimer = nil;
        }
        if (!_idleTimer) {
            _idleTimerInterval = desiredIv;
            _idleTimer = [NSTimer timerWithTimeInterval:desiredIv
                                                 target:self
                                               selector:@selector(tickIdle:)
                                               userInfo:nil
                                                repeats:YES];
            _idleTimer.tolerance = 0.25 * desiredIv;
            [[NSRunLoop mainRunLoop] addTimer:_idleTimer forMode:NSDefaultRunLoopMode];
        }
    } else if (_idleTimer) {
        [_idleTimer invalidate];
        _idleTimer = nil;
        _idleTimerInterval = 0.0;
    }
}

- (void)onScreenSleep:(NSNotification *)n   { (void)n; _screenAsleep = YES; [self updateActiveSubscriptions]; }
- (void)onWillSleep:(NSNotification *)n     { (void)n; _screenAsleep = YES; [self updateActiveSubscriptions]; }
- (void)onScreenWake:(NSNotification *)n    { (void)n; _screenAsleep = NO; [self resumeAfterWake]; }
- (void)onDidWake:(NSNotification *)n       { (void)n; _screenAsleep = NO; [self resumeAfterWake]; }
- (void)onSessionResign:(NSNotification *)n { (void)n; _sessionActive = NO; [self updateActiveSubscriptions]; }
- (void)onSessionBecome:(NSNotification *)n { (void)n; _sessionActive = YES; [self resumeAfterWake]; }

- (void)resumeAfterWake {
    if ([self isSuspended]) return;
    _power = [_metrics readPowerFull:_popoverOpen];
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _net = [_metrics sampleNetwork];
    _gpu = [_metrics sampleGpu];
    _nullArc = [_metrics sampleNullArc];
    [self pushCpuSparklineSample];
    [self pushNetSparklineSample];
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];
    if (_popoverOpen) {
        _details = [_metrics sampleDetails:[_popoverController detailsNeeded] primaryInterface:_net.primaryInterface];
        [self refreshPopoverTelemetry];
        [self refreshPopoverBootSwitch];
    }
}

- (void)applyThermalStateChange {
    _thermalState = [NSProcessInfo processInfo].thermalState;
    if (_popoverOpen) {
        [self refreshPopoverTelemetry];
    }
}

- (void)onThermalChange:(NSNotification *)n {
    (void)n;
    // NSProcessInfoThermalStateDidChangeNotification may arrive on a background queue;
    // serialize ivar updates and AppKit view mutations onto the main queue.
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        [weakSelf applyThermalStateChange];
    });
}

- (void)handleLimitedPowerEvent {
    if ([self isSuspended]) return;
    _power = [_metrics readPowerFull:_popoverOpen];
    [self updateActiveSubscriptions];
    [self updateStatusBarImage];
    if (_popoverOpen) {
        [self refreshPopoverTelemetry];
    }
}

- (void)tickIdle:(NSTimer *)timer {
    (void)timer;
    if ([self isSuspended] || _popoverOpen) return;
    [self sampleForBar];
    [self updateStatusBarImage];
}

// What the menu bar shows and has no sample of yet, or every tick.
- (void)sampleForBar {
    ErhaiPrefs prefs = _store.prefs;
    if (prefs.flags[ErhaiFlagBarCpu]) {
        _cpu = [_metrics sampleCpu];
        [self pushCpuSparklineSample];
    }
    if (prefs.flags[ErhaiFlagBarMemory]) _mem = [_metrics sampleMemory];
    if (prefs.flags[ErhaiFlagBarNetwork]) {
        _net = [_metrics sampleNetwork];
        [self pushNetSparklineSample];
    }
    if ([self powerInBar]) _power = [_metrics readPowerFull:_popoverOpen];
    if (prefs.flags[ErhaiFlagBarGpu]) _gpu = [_metrics sampleGpu];
}

- (void)tickPopoverOpen:(NSTimer *)timer {
    (void)timer;
    if (!_popoverOpen || [self isSuspended]) return;
    [self sampleAllForPanel];
    [self updateStatusBarImage];
}

#pragma mark - Popover Opening & NSPopoverDelegate

- (void)togglePopover:(id)sender {
    (void)sender;
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;

    self.popover.behavior = NSPopoverBehaviorTransient;

    NSEvent *ev = [NSApp currentEvent];
    BOOL isRightClick = ev.type == NSEventTypeRightMouseDown ||
                        (ev.type == NSEventTypeLeftMouseDown && (ev.modifierFlags & NSEventModifierFlagControl));
    if (isRightClick) {
        if (self.popover.shown) {
            [self.popover performClose:nil];
        }
        [self popoverRequestShowMoreMenuFromView:btn];
        return;
    }

    if (self.popover.shown) {
        [self.popover performClose:nil];
    } else {
        uint64_t nowTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (_lastPopoverCloseTick > 0 && nowTick >= _lastPopoverCloseTick &&
            (nowTick - _lastPopoverCloseTick) < 150000000ULL) {
            return;
        }
        [NSApp activateIgnoringOtherApps:YES];
        [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
    }
}

- (void)popoverWillShow:(NSNotification *)notification {
    (void)notification;
    _popoverOpen = YES;
    for (ErhaiControl *control in _controls) [control refresh];
    [self sampleAllForPanel];
    [self updateStatusBarImage];
    [self refreshPopoverBootSwitch];
    [self refreshUpdateState];
    [self updateActiveSubscriptions];
    [_toolUpdater checkIfDue];
    [_platformUpdater checkIfDue];
}

- (void)popoverDidClose:(NSNotification *)notification {
    (void)notification;
    _popoverOpen = NO;
    _lastPopoverCloseTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (_popoverController.isCustomizeMode) {
        _popoverController.customizeMode = NO;
    }
    [self updateActiveSubscriptions];
}

#pragma mark - ErhaiStatusPopoverDelegate & Menu Actions

// After the store changed: the menu bar, its control items, the timers and the panel follow it.
- (void)prefsChanged {
    [self sampleForBar];
    [self refreshPopoverBootSwitch];
    [self rebuildControlItems];
    for (ErhaiControl *control in _controls) [control refresh];
    [_popoverController prefsChanged];
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];
}

- (void)popoverDidChangePrefs:(ErhaiPrefs)prefs {
    [_store save:prefs];
    [self prefsChanged];
}

- (void)popoverDidPlaceControl:(ErhaiControl *)control inBar:(BOOL)bar shown:(BOOL)shown {
    [_store setControl:control.identifier inBar:bar shown:shown];
    [self prefsChanged];
}

- (void)popoverDidResetPrefs {
    [_store reset];
    [self prefsChanged];
}

- (void)showAlert:(NSString *)title text:(NSString *)text {
    if (self.popover.shown) [self.popover performClose:nil];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = title;
    alert.informativeText = text ?: @"";
    [NSApp activateIgnoringOtherApps:YES];
    [alert runModal];
}

- (void)popoverRequestLaunchAtLogin:(BOOL)enabled {
    NSError *error = nil;
    BOOL ok = enabled ? [SMAppService.mainAppService registerAndReturnError:&error]
                      : [SMAppService.mainAppService unregisterAndReturnError:&error];
    if (!ok) [self showAlert:L(@"login.errorTitle") text:error.localizedDescription];
    _popoverController.launchAtLogin = SMAppService.mainAppService.status == SMAppServiceStatusEnabled;
}

// The author pill opens the project of the author it names.
- (void)popoverRequestOpenProjectURL {
    NSURL *url = _profile.platformURL ?: _toolURL;
    if (url) [[NSWorkspace sharedWorkspace] openURL:url];
}

- (void)popoverRequestShowChangelog {
    if (!_platformUpdater) return;
    if (self.popover.shown) [self.popover performClose:nil];
    [_platformUpdater showChangelogPanel];
}

- (void)popoverRequestShowMoreMenuFromView:(NSView *)anchorView {
    [self refreshUpdateState];
    NSPoint pt = NSMakePoint(0.0, anchorView.bounds.size.height + 4.0);
    [self.moreMenu popUpMenuPositioningItem:nil atLocation:pt inView:anchorView];
}

- (void)popoverRequestBoot:(ErhaiBootTarget *)target {
    if (self.popover.shown) [self.popover performClose:nil];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    alert.messageText = [NSString stringWithFormat:L(@"switch.confirmTitle"), target.label];
    alert.informativeText = L(@"switch.confirmBody");
    [alert addButtonWithTitle:L(@"switch.confirmButton")];
    [alert addButtonWithTitle:L(@"switch.cancelButton")];
    [NSApp activateIgnoringOtherApps:YES];
    if ([alert runModal] != NSAlertFirstButtonReturn) return;
    NSString *err = nil;
    if (!ErhaiBootRequest(_profile.bootSwitch, target.identifier, YES, &err)) [self showAlert:L(@"switch.errorTitle") text:err];
}

- (void)popoverRequestCancelPendingBoot {
    NSString *err = nil;
    if (!ErhaiBootRequest(_profile.bootSwitch, _profile.bootSwitch.cancelValue, NO, &err)) {
        [self showAlert:L(@"switch.errorTitle") text:err];
        return;
    }
    [self refreshPopoverBootSwitch];
}

- (void)openCustomizeFromMenu:(id)sender {
    (void)sender;
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;
    _popoverController.customizeMode = YES;
    if (!self.popover.shown) {
        [NSApp activateIgnoringOtherApps:YES];
        [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
    }
}

- (void)handleUpdateAction:(id)sender {
    (void)sender;
    if (_platformUpdater.state == ErhaiUpdateStateAvailable) {
        [self popoverRequestShowChangelog];
    } else {
        [_platformUpdater checkNow];
    }
}

- (void)showChangelog:(id)sender {
    (void)sender;
    [self popoverRequestShowChangelog];
}

- (void)showToolUpdate:(id)sender {
    (void)sender;
    if (self.popover.shown) [self.popover performClose:nil];
    [_toolUpdater showChangelogPanel];
}

- (void)showAbout:(id)sender {
    (void)sender;
    if (self.popover.shown) {
        [self.popover performClose:nil];
    }
    NSMutableParagraphStyle *center = [[NSMutableParagraphStyle alloc] init];
    center.alignment = NSTextAlignmentCenter;
    center.lineSpacing = 3.0;
    NSDictionary *base = @{
        NSFontAttributeName: [NSFont systemFontOfSize:11.5],
        NSForegroundColorAttributeName: [NSColor labelColor],
        NSParagraphStyleAttributeName: center,
    };
    NSMutableAttributedString *credits = [[NSMutableAttributedString alloc] init];
    void (^text)(NSString *) = ^(NSString *s) {
        [credits appendAttributedString:[[NSAttributedString alloc] initWithString:s attributes:base]];
    };
    void (^link)(NSString *, NSURL *) = ^(NSString *s, NSURL *url) {
        NSMutableDictionary *attrs = [base mutableCopy];
        if (url) attrs[NSLinkAttributeName] = url;
        [credits appendAttributedString:[[NSAttributedString alloc] initWithString:s attributes:attrs]];
    };

    NSDictionary *info = [NSBundle mainBundle].infoDictionary;
    NSString *author = info[@"NullArcStatusAuthor"] ?: info[@"ErhaiStatusAuthor"] ?: @"NullArc Contributors";
    text([NSString stringWithFormat:@"%@ · %@\n", [NSString stringWithFormat:L(@"about.author"), author],
          L(@"about.license")]);
    text(L(@"about.nullarcLabel"));
    link(@"AgnoyZ/nullarc", [NSURL URLWithString:@"https://github.com/AgnoyZ/nullarc"]);
    text(@"\n");
    text(L(@"about.upstreamLabel"));
    link(@"yzddmr6/ErhaiStatus", [NSURL URLWithString:@"https://github.com/yzddmr6/ErhaiStatus"]);
    text(@"\n\n");
    if (!_profile.path) {
        text(L(@"about.profile.generic"));
    } else {
        text([[NSString stringWithFormat:L(@"about.profile.device"), _profile.deviceName ?: _metrics.machineName]
              stringByAppendingString:@"\n"]);
        NSString *name = _profile.platformName ?: _profile.path.lastPathComponent;
        text([(_profile.platformVersion ? [NSString stringWithFormat:@"%@ %@", name,
                                           ErhaiVersionLabel(_profile.platformVersion, _profile.platformCommit)]
                                        : name) stringByAppendingString:@"\n"]);
        if (_profile.platformURL) {
            link([_profile.platformURL.host stringByAppendingString:_profile.platformURL.path], _profile.platformURL);
        }
        if (_profile.platformURL && _profile.noticesURL) text(@" · ");
        if (_profile.noticesURL) link(L(@"about.noticesLink"), _profile.noticesURL);
    }

    NSMutableDictionary<NSAboutPanelOptionKey, id> *opts = [NSMutableDictionary dictionary];
    opts[NSAboutPanelOptionApplicationName] = NSProcessInfo.processInfo.processName;
    opts[NSAboutPanelOptionApplicationVersion] = ErhaiVersionLabel(_toolVersion, _toolCommit);
    opts[NSAboutPanelOptionVersion] = @"";
    opts[NSAboutPanelOptionCredits] = credits;
    [NSApp activateIgnoringOtherApps:YES];
    [NSApp orderFrontStandardAboutPanelWithOptions:opts];
}

- (void)quitApp:(id)sender {
    (void)sender;
    [NSApp terminate:nil];
}

@end

static void limitedPowerCallback(void *context) {
    ErhaiStatusApp *app = (__bridge ErhaiStatusApp *)context;
    [app handleLimitedPowerEvent];
}

#pragma mark - Headless read-only snapshot (--self-test / --dump-json)

static NSNumber *numDecimal(double v, unsigned decimals) {
    if (!isfinite(v)) v = 0.0;
    return [NSDecimalNumber decimalNumberWithString:[NSString stringWithFormat:@"%.*f", (int)decimals, v]];
}

static NSArray<NSNumber *> *loadsJSON(const double *loads, unsigned count) {
    NSMutableArray<NSNumber *> *arr = [NSMutableArray arrayWithCapacity:count];
    for (unsigned i = 0; i < count; ++i) [arr addObject:numDecimal(loads[i], 1)];
    return arr;
}

static id optDouble(BOOL valid, double value, unsigned decimals) {
    return valid ? (id)numDecimal(value, decimals) : (id)[NSNull null];
}

static id optU64(BOOL valid, uint64_t value) {
    return valid ? (id)@(value) : (id)[NSNull null];
}

static NSDictionary<NSString *, id> *buildSnapshot(ErhaiProfile *profile, ErhaiMetricsCollector *metrics,
                                                   ErhaiCpuSample cpu, ErhaiMemSample mem, ErhaiGpuSample gpu,
                                                   ErhaiNullArcSample na, ErhaiPanelDetails details) {
    NSMutableDictionary *root = [NSMutableDictionary dictionary];
    root[@"schema"] = @"nullarc-status-snapshot/1";
    root[@"profile"] = profile.path ?: (id)[NSNull null];
    root[@"profile_builtin"] = @(profile.builtin);
    root[@"machine"] = metrics.machineName ?: @"";
    root[@"gpu_name"] = metrics.gpuName ?: (id)[NSNull null];
    root[@"kernel"] = metrics.kernelRelease ?: (id)[NSNull null];
    root[@"nullarc_host"] = @(ErhaiIsNullArcHost());

    NSMutableDictionary *cpuDict = [NSMutableDictionary dictionary];
    cpuDict[@"valid"] = @(cpu.valid);
    cpuDict[@"total_percent"] = optDouble(cpu.valid, cpu.totalPercent, 1);
    cpuDict[@"user_percent"] = optDouble(cpu.valid, cpu.userPercent, 1);
    cpuDict[@"system_percent"] = optDouble(cpu.valid, cpu.systemPercent, 1);
    cpuDict[@"physical_cores"] = @(cpu.physicalCount);
    cpuDict[@"logical_cores"] = @(cpu.logicalCount);
    cpuDict[@"core_load_valid"] = @(cpu.coreLoadValid);
    cpuDict[@"per_core_percent"] = cpu.coreLoadValid ? loadsJSON(cpu.corePercent, cpu.logicalCount)
                                                     : (id)[NSNull null];
    if (cpu.coreLoadValid && cpu.physicalCount > 0 && cpu.logicalCount == 2 * cpu.physicalCount) {
        double folded[kErhaiMaxCpuCores];
        unsigned n = erhai_cpu_fold_smt(cpu.corePercent, cpu.logicalCount, folded, kErhaiMaxCpuCores);
        cpuDict[@"per_core_folded_percent"] = loadsJSON(folded, n);
    } else {
        cpuDict[@"per_core_folded_percent"] = cpuDict[@"per_core_percent"];
    }
    root[@"cpu"] = cpuDict;

    NSMutableDictionary *memDict = [NSMutableDictionary dictionary];
    memDict[@"valid"] = @(mem.valid);
    memDict[@"total_bytes"] = @(mem.totalBytes);
    memDict[@"used_bytes"] = @(mem.usedBytes);
    memDict[@"used_percent"] = optDouble(mem.valid, mem.usedPercent, 1);
    root[@"memory"] = memDict;

    NSMutableDictionary *gpuDict = [NSMutableDictionary dictionary];
    gpuDict[@"valid"] = @(gpu.valid);
    gpuDict[@"utilization_percent"] = optDouble(gpu.utilizationValid, gpu.utilizationPct, 1);
    gpuDict[@"vram_valid"] = @(gpu.vramValid);
    gpuDict[@"vram_used_bytes"] = optU64(gpu.vramValid, gpu.vramUsedBytes);
    gpuDict[@"vram_total_bytes"] = optU64(gpu.vramValid, gpu.vramTotalBytes);
    gpuDict[@"vram_free_bytes"] = optU64(gpu.vramValid, gpu.vramFreeBytes);
    gpuDict[@"vram_used_gb"] = gpu.vramValid ? numDecimal((double)gpu.vramUsedBytes / (1024.0 * 1024.0 * 1024.0), 2) : (id)[NSNull null];
    gpuDict[@"vram_total_gb"] = gpu.vramValid ? numDecimal((double)gpu.vramTotalBytes / (1024.0 * 1024.0 * 1024.0), 2) : (id)[NSNull null];
    gpuDict[@"in_use_vid_memory_bytes"] = optU64(gpu.vidUsedValid, gpu.inUseVidMemoryBytes);
    gpuDict[@"in_use_sys_memory_bytes"] = optU64(gpu.sysUsedValid, gpu.inUseSysMemoryBytes);
    gpuDict[@"gart_used_bytes"] = optU64(gpu.gartValid, gpu.gartUsedBytes);
    gpuDict[@"gart_total_bytes"] = optU64(gpu.gartValid, gpu.gartTotalBytes);
    gpuDict[@"core_clock_mhz"] = optDouble(gpu.coreClockValid, gpu.coreClockMhz, 1);
    gpuDict[@"mem_clock_mhz"] = optDouble(gpu.memClockValid, gpu.memClockMhz, 1);
    gpuDict[@"temperature_c"] = optDouble(gpu.tempValid, gpu.tempC, 1);
    gpuDict[@"gpu_power_w"] = optDouble(gpu.powerValid, gpu.powerW, 2);
    gpuDict[@"total_power_w"] = optDouble(gpu.totalPowerValid, gpu.totalPowerW, 2);
    root[@"gpu"] = gpuDict;

    NSMutableDictionary *naDict = [NSMutableDictionary dictionary];
    naDict[@"present"] = @(na.present);
    naDict[@"cpu_temp_c"] = optDouble(na.cpuTempValid, na.cpuTempC, 1);
    naDict[@"gfx_temp_c"] = optDouble(na.gfxTempValid, na.gfxTempC, 1);
    naDict[@"stapm_cur_w"] = optDouble(na.stapmValid, na.stapmCurW, 1);
    naDict[@"stapm_opn_w"] = optDouble(na.stapmValid, na.stapmOpnW, 1);
    naDict[@"socket_w"] = optDouble(na.socketValid, na.socketW, 2);
    naDict[@"pmf_supported"] = na.pmfValid ? (id)@(na.pmfSupported) : (id)[NSNull null];
    naDict[@"pmf_disarmed"] = na.pmfValid ? (id)@(na.pmfDisarmed) : (id)[NSNull null];
    naDict[@"pmf_applies"] = optU64(na.pmfAppliesValid, na.pmfApplies);
    naDict[@"throttler"] = na.throttlerValid ? (id)@(na.throttler) : (id)[NSNull null];
    naDict[@"cppc_boost"] = na.cppcBoostValid ? (id)@(na.cppcBoost) : (id)[NSNull null];
    naDict[@"cppc_max"] = na.cppcMaxValid ? (id)@(na.cppcMax) : (id)[NSNull null];
    naDict[@"cppc_epp"] = na.cppcEppValid ? (id)@(na.cppcEpp) : (id)[NSNull null];
    naDict[@"refresh_hz"] = optDouble(na.refreshValid, na.refreshHz, 1);
    naDict[@"brightness_percent"] = optDouble(na.brightnessValid, na.brightnessPct, 1);
    naDict[@"zerocopy"] = na.zerocopyValid ? (id)@(na.zerocopy) : (id)[NSNull null];
    naDict[@"async_zc"] = na.asyncZcValid ? (id)@(na.asyncZc) : (id)[NSNull null];
    naDict[@"hwcursor"] = na.hwCursorValid ? (id)@(na.hwCursor) : (id)[NSNull null];
    naDict[@"vcn_gpuvm"] = na.vcnGpuvmValid ? (id)@(na.vcnGpuvm) : (id)[NSNull null];
    naDict[@"vcn_errors"] = na.vcnErrorsValid ? (id)@(na.vcnErrors) : (id)[NSNull null];
    naDict[@"vcn_resets"] = na.vcnResetsValid ? (id)@(na.vcnResets) : (id)[NSNull null];
    naDict[@"faults_total"] = na.faultsValid ? (id)@(na.faultTotal) : (id)[NSNull null];
    static const char *const faultNames[kErhaiFaultCount] = {
        "phx_pm_errors", "phx_hang_kills", "phx_soft_resets", "phx_uma_vram_faults",
        "phxfb_zc_faults", "phx_vcn_errors", "phx_vcn_resets",
    };
    NSMutableDictionary *faults = [NSMutableDictionary dictionary];
    for (unsigned i = 0; i < kErhaiFaultCount; ++i) {
        if (na.faultPresent[i]) faults[@(faultNames[i])] = @(na.faultCounters[i]);
    }
    naDict[@"faults"] = faults;
    root[@"nullarc"] = naDict;

    NSMutableDictionary *display = [NSMutableDictionary dictionary];
    display[@"width_px"] = @(details.displayWidthPx);
    display[@"height_px"] = @(details.displayHeightPx);
    display[@"refresh_hz"] = optDouble(details.displayRefreshHz >= 1.0, details.displayRefreshHz, 1);
    display[@"brightness_percent"] = optDouble(details.brightnessValid, details.brightnessPct, 1);
    root[@"display"] = display;
    return root;
}

static int runHeadless(BOOL dumpJSON, BOOL selfTest) {
    int status = 0;
    @autoreleasepool {
        ErhaiProfile *profile = [ErhaiProfile load];
        ErhaiMetricsCollector *metrics = [[ErhaiMetricsCollector alloc] initWithProfile:profile];
        (void)[metrics sampleCpu];
        usleep(300000);
        ErhaiCpuSample cpu = [metrics sampleCpu];
        ErhaiMemSample mem = [metrics sampleMemory];
        ErhaiGpuSample gpu = [metrics sampleGpu];
        ErhaiNullArcSample na = [metrics sampleNullArc];
        ErhaiPanelDetails details = [metrics sampleDetails:(ErhaiDetailClusters | ErhaiDetailCpuTemp |
                                                              ErhaiDetailHardware)
                                           primaryInterface:NULL];
        NSDictionary *snapshot = buildSnapshot(profile, metrics, cpu, mem, gpu, na, details);
        if (dumpJSON) {
            NSError *error = nil;
            NSData *data = [NSJSONSerialization dataWithJSONObject:snapshot
                                                           options:(NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys)
                                                             error:&error];
            if (!data) {
                fprintf(stderr, "NullArcStatus: cannot serialize snapshot: %s\n",
                        error.localizedDescription.UTF8String ?: "unknown error");
                return 1;
            }
            fwrite(data.bytes, 1, data.length, stdout);
            fputc('\n', stdout);
        }
        if (selfTest) {
            NSMutableArray<NSString *> *failures = [NSMutableArray array];
            if (!cpu.valid) [failures addObject:@"cpu sample invalid"];
            if (cpu.logicalCount == 0) [failures addObject:@"no logical CPUs"];
            if (!cpu.coreLoadValid) [failures addObject:@"per-core CPU load invalid"];
            for (unsigned i = 0; i < cpu.logicalCount && i < kErhaiMaxCpuCores; ++i) {
                double pct = cpu.corePercent[i];
                if (!isfinite(pct) || pct < 0.0 || pct > 100.0) {
                    [failures addObject:[NSString stringWithFormat:@"core %u percent out of range", i]];
                    break;
                }
            }
            if (!gpu.valid) [failures addObject:@"GPU PerformanceStatistics unavailable"];
            if (!gpu.vramValid || gpu.vramTotalBytes == 0) [failures addObject:@"GPU VRAM total unavailable"];
            if (ErhaiIsNullArcHost()) {
                if (!na.present) [failures addObject:@"NullArc telemetry present flag false on Phx host"];
                if (!(na.cpuTempValid || na.stapmValid || na.socketValid || na.pmfValid)) {
                    [failures addObject:@"no NullArc PM/PMF telemetry readable"];
                }
                if (!na.faultsValid) [failures addObject:@"NullArc fault counters unavailable"];
            }
            if (!profile.path) [failures addObject:@"no device profile loaded"];
            if (failures.count > 0) {
                for (NSString *f in failures) fprintf(stderr, "NullArcStatus self-test: FAIL: %s\n", f.UTF8String);
                status = 1;
            } else {
                printf("NullArcStatus self-test: PASS (profile=%s, %u logical CPUs, GPU=%s, VRAM=%s)\n",
                       (profile.path.lastPathComponent ?: @"none").UTF8String, cpu.logicalCount,
                       (metrics.gpuName ?: @"GPU").UTF8String,
                       gpu.vramValid ? ErhaiVramRatio(gpu.vramUsedBytes, gpu.vramTotalBytes).UTF8String : "n/a");
            }
        }
    }
    return status;
}

int main(int argc, char *argv[]) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--dump-json") == 0) return runHeadless(YES, NO);
        if (strcmp(argv[i], "--self-test") == 0) return runHeadless(NO, YES);
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: NullArcStatus [--self-test | --dump-json]\n");
            return 0;
        }
    }
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        ErhaiStatusApp *delegate = [[ErhaiStatusApp alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
