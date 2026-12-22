// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
// The user's preferences: one table of keys and built-in defaults, a device profile's defaults over it, and in the
// user defaults only what the user changed.
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSUInteger, ErhaiFlag) {
    ErhaiFlagBarCpu,
    ErhaiFlagBarMemory,
    ErhaiFlagBarNetwork,
    ErhaiFlagBarPower,
    ErhaiFlagBarPowerOnBattery,
    ErhaiFlagBarNetDualStacked,
    ErhaiFlagPanelCompute,
    ErhaiFlagPanelNetwork,
    ErhaiFlagPanelPower,
    ErhaiFlagPanelBootSwitch,
    ErhaiFlagExpandByDefault,
    ErhaiFlagReverseMouse,
    ErhaiFlagReverseTrackpad,
    // NullArcStatus additions.
    ErhaiFlagBarGpu,
    ErhaiFlagPanelGpu,
    ErhaiFlagPanelNullArc,
    ErhaiFlagShowHTCores,
    ErhaiFlagCount,
};

enum { kErhaiRefreshChoiceCount = 4 };
extern const double kErhaiRefreshChoices[kErhaiRefreshChoiceCount];

typedef struct {
    BOOL flags[ErhaiFlagCount];
    double refreshSec;
} ErhaiPrefs;

@interface ErhaiPrefStore : NSObject
- (instancetype)initWithProfileDefaults:(NSDictionary<NSString *, id> *)profileDefaults;
@property (nonatomic, readonly) ErhaiPrefs prefs;
// Writes only the keys whose values changed; a value equal to its default removes the user's.
- (void)save:(ErhaiPrefs)prefs;
// A quick control shows in the panel and not as its own menu bar item unless the profile or the user says otherwise.
- (BOOL)control:(NSString *)identifier inBar:(BOOL)bar;
- (void)setControl:(NSString *)identifier inBar:(BOOL)bar shown:(BOOL)shown;
- (void)reset;
@end

NS_ASSUME_NONNULL_END
