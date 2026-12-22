// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
// Apple Control Center–style Bento popover view controller for ErhaiStatus: Dashboard Mode with Progressive
// Disclosure ("Expand All Parameters"), quick controls, the boot switch and inline Customize Mode.
#import <AppKit/AppKit.h>
#import "Controls.h"
#import "Prefs.h"
#import "Profile.h"
#import "SystemMetrics.h"
#import "UpdateChecker.h"

NS_ASSUME_NONNULL_BEGIN

// What the panel shows that does not change while the app runs.
@interface ErhaiPanelModel : NSObject
+ (instancetype)modelWithProfile:(ErhaiProfile *)profile
                         metrics:(ErhaiMetricsCollector *)metrics
                        controls:(NSArray<ErhaiControl *> *)controls;
@property (nonatomic, copy) NSString *deviceName;
@property (nonatomic, copy) NSString *deviceSymbol;
@property (nonatomic, copy) NSString *macOSLabel;
@property (nonatomic, copy, nullable) NSString *platformVersion;
@property (nonatomic, copy, nullable) NSString *platformCommit;
// The platform's author, else the app's.
@property (nonatomic, copy, nullable) NSString *author;
@property (nonatomic, copy) NSArray<NSString *> *clusterNames;
@property (nonatomic, copy, nullable) NSString *gpuName;
@property (nonatomic, copy, nullable) NSString *kernelRelease;
@property (nonatomic) BOOL hasBootSwitch;
@property (nonatomic) BOOL showsLaunchAtLogin;
@property (nonatomic, copy) NSArray<ErhaiControl *> *controls;
@end

// The panel reads the preferences from the store and asks its delegate to change them.
@protocol ErhaiStatusPopoverDelegate <NSObject>
- (void)popoverDidChangePrefs:(ErhaiPrefs)prefs;
- (void)popoverDidPlaceControl:(ErhaiControl *)control inBar:(BOOL)bar shown:(BOOL)shown;
- (void)popoverDidResetPrefs;
- (void)popoverRequestLaunchAtLogin:(BOOL)enabled;
- (void)popoverRequestOpenProjectURL;
- (void)popoverRequestShowChangelog;
- (void)popoverRequestShowMoreMenuFromView:(NSView *)anchorView;
- (void)popoverRequestBoot:(ErhaiBootTarget *)target;
- (void)popoverRequestCancelPendingBoot;
@end

@interface ErhaiStatusPopoverController : NSViewController

@property (nonatomic, weak, nullable) id<ErhaiStatusPopoverDelegate> delegate;
@property (nonatomic, weak, nullable) NSPopover *owningPopover;
@property (nonatomic, assign, getter=isCustomizeMode) BOOL customizeMode;
// Whether all parameters show now; the preference only sets it at launch.
@property (nonatomic, assign) BOOL expanded;
@property (nonatomic, assign) BOOL launchAtLogin;

- (instancetype)initWithModel:(ErhaiPanelModel *)model store:(ErhaiPrefStore *)store;

// After the store changed.
- (void)prefsChanged;

// What the visible cards need from a details sample.
- (ErhaiDetail)detailsNeeded;

- (void)updateWithCpu:(ErhaiCpuSample)cpu
         cpuSparkline:(const double *)cpuHistory
             cpuCount:(unsigned)cpuCount
               memory:(ErhaiMemSample)mem
              details:(ErhaiPanelDetails)details
              network:(ErhaiNetSample)net
          rxSparkline:(const double *)rxHistory
          txSparkline:(const double *)txHistory
             netCount:(unsigned)netCount
                power:(ErhaiPowerSample)power
                  gpu:(ErhaiGpuSample)gpu
              nullArc:(ErhaiNullArcSample)nullArc
         thermalState:(NSProcessInfoThermalState)thermalState;

- (void)updateControls;

- (void)updateBootTargets:(NSArray<ErhaiBootTarget *> *)targets pendingLabel:(nullable NSString *)pendingLabel;

// A newer release of the platform shows on the version pill; of the app, as a dot on the More button.
- (void)updatePlatformRelease:(ErhaiUpdateState)state latestVersion:(nullable NSString *)latestVersion;
- (void)setToolUpdateAvailable:(BOOL)available;

// The panel as a PNG at twice its size: on an opaque stand-in for the popover's material, which has no desktop to blend
// with offscreen, with the popover's rounded corners and shadow and transparency around them.
- (NSData *)snapshotPNG;

@end

NS_ASSUME_NONNULL_END
