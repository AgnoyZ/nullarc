// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
#import "Prefs.h"

const double kErhaiRefreshChoices[kErhaiRefreshChoiceCount] = { 1.0, 2.0, 5.0, 10.0 };

static const struct {
    __unsafe_unretained NSString *key;
    BOOL on;
} kFlags[ErhaiFlagCount] = {
    [ErhaiFlagBarCpu] = { @"ShowCPU", YES },
    [ErhaiFlagBarMemory] = { @"ShowMemory", YES },
    [ErhaiFlagBarNetwork] = { @"ShowBarNetwork", YES },
    [ErhaiFlagBarPower] = { @"ShowPower", YES },
    [ErhaiFlagBarPowerOnBattery] = { @"ShowPowerOnBattery", NO },
    [ErhaiFlagBarNetDualStacked] = { @"BarNetDualStacked", NO },
    [ErhaiFlagPanelCompute] = { @"ShowPanelCompute", YES },
    [ErhaiFlagPanelNetwork] = { @"ShowPanelNetwork", YES },
    [ErhaiFlagPanelPower] = { @"ShowPanelPower", YES },
    [ErhaiFlagPanelBootSwitch] = { @"ShowPanelBootSwitch", YES },
    [ErhaiFlagExpandByDefault] = { @"ExpandAllDetails", NO },
    [ErhaiFlagReverseMouse] = { @"ReverseMouseScroll", NO },
    [ErhaiFlagReverseTrackpad] = { @"ReverseTrackpadScroll", NO },
    [ErhaiFlagBarGpu] = { @"ShowBarGpu", NO },
    [ErhaiFlagPanelGpu] = { @"ShowPanelGpu", YES },
    [ErhaiFlagPanelNullArc] = { @"ShowPanelNullArc", YES },
    [ErhaiFlagShowHTCores] = { @"ShowHTCores", NO },
};
static NSString *const kRefreshKey = @"RefreshIntervalSec";
static const double kRefreshDefault = 2.0;
static NSString *const kInPanelPrefix = @"ShowControl.";
static NSString *const kInBarPrefix = @"BarControl.";

@implementation ErhaiPrefStore {
    NSUserDefaults *_defaults;
    NSDictionary<NSString *, id> *_registered;
    ErhaiPrefs _prefs;
}

- (instancetype)initWithProfileDefaults:(NSDictionary<NSString *, id> *)profileDefaults {
    self = [super init];
    if (!self) return nil;
    _defaults = [NSUserDefaults standardUserDefaults];
    NSMutableDictionary *registered = [NSMutableDictionary dictionary];
    for (NSUInteger i = 0; i < ErhaiFlagCount; ++i) registered[kFlags[i].key] = @(kFlags[i].on);
    registered[kRefreshKey] = @(kRefreshDefault);
    [registered addEntriesFromDictionary:profileDefaults];
    _registered = [registered copy];
    [_defaults registerDefaults:_registered];
    [self load];
    return self;
}

- (void)load {
    for (NSUInteger i = 0; i < ErhaiFlagCount; ++i) _prefs.flags[i] = [_defaults boolForKey:kFlags[i].key];
    double sec = [_defaults doubleForKey:kRefreshKey];
    _prefs.refreshSec = kRefreshDefault;
    for (NSUInteger i = 0; i < kErhaiRefreshChoiceCount; ++i) {
        if (sec == kErhaiRefreshChoices[i]) _prefs.refreshSec = sec;
    }
}

- (void)write:(id)value forKey:(NSString *)key fallback:(id)fallback {
    if ([(_registered[key] ?: fallback) isEqual:value]) {
        [_defaults removeObjectForKey:key];
    } else {
        [_defaults setObject:value forKey:key];
    }
}

- (void)save:(ErhaiPrefs)prefs {
    for (NSUInteger i = 0; i < ErhaiFlagCount; ++i) {
        if (prefs.flags[i] != _prefs.flags[i]) [self write:@(prefs.flags[i]) forKey:kFlags[i].key fallback:nil];
    }
    if (prefs.refreshSec != _prefs.refreshSec) [self write:@(prefs.refreshSec) forKey:kRefreshKey fallback:nil];
    [self load];
}

- (BOOL)control:(NSString *)identifier inBar:(BOOL)bar {
    id value = [_defaults objectForKey:[(bar ? kInBarPrefix : kInPanelPrefix) stringByAppendingString:identifier]];
    return value ? [value boolValue] : !bar;
}

- (void)setControl:(NSString *)identifier inBar:(BOOL)bar shown:(BOOL)shown {
    [self write:@(shown) forKey:[(bar ? kInBarPrefix : kInPanelPrefix) stringByAppendingString:identifier]
       fallback:@(!bar)];
}

- (void)reset {
    for (NSString *key in _defaults.dictionaryRepresentation) {
        if ([key hasPrefix:kInPanelPrefix] || [key hasPrefix:kInBarPrefix]) [_defaults removeObjectForKey:key];
    }
    for (NSUInteger i = 0; i < ErhaiFlagCount; ++i) [_defaults removeObjectForKey:kFlags[i].key];
    [_defaults removeObjectForKey:kRefreshKey];
    [self load];
}

@end
