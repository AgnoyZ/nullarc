// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
// The device profile: an optional JSON5 file, parsed once at launch, that adds device names, data sources,
// controls and a boot switch to what every Mac has.
#import <Foundation/Foundation.h>
#import "Registry.h"

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, ErhaiNetLinkKind) {
    ErhaiNetLinkNone = 0,
    ErhaiNetLinkWiFi,
    ErhaiNetLinkEthernet,
    ErhaiNetLinkUSB,
    ErhaiNetLinkCellular,
};

// A number or string from a sysctl, an IORegistry property or a literal. An IORegistry key may name nested dictionary
// members with "/" and may hold "{i}", which expands to every index from 0 that the service has.
@interface ErhaiSource : NSObject
- (NSUInteger)count;
- (BOOL)read:(double *)value;
- (BOOL)read:(double *)value at:(NSUInteger)index;
- (nullable NSString *)string;
@end

@interface ErhaiControlSpec : NSObject
@property (nonatomic, readonly, copy) NSString *identifier;
@property (nonatomic, readonly, copy) NSString *label;
@property (nonatomic, readonly, copy) NSString *symbol;
@property (nonatomic, readonly, copy) NSString *domain;
@property (nonatomic, readonly, copy) NSString *key;
@property (nonatomic, readonly) BOOL invert;
@property (nonatomic, readonly, copy, nullable) NSString *notify;
@end

@interface ErhaiBootTarget : NSObject
@property (nonatomic, readonly, copy) NSString *identifier;
@property (nonatomic, readonly, copy) NSString *label;
@property (nonatomic, readonly, copy, nullable) NSString *presentKey;
@property (nonatomic, readonly, copy) NSString *symbol;
// NO for a target that only names a pending request made elsewhere, such as the boot menu.
@property (nonatomic, readonly) BOOL button;
@end

@interface ErhaiBootSwitchSpec : NSObject
@property (nonatomic, readonly) ErhaiService *service;
@property (nonatomic, readonly, copy) NSString *requestKey;
@property (nonatomic, readonly, copy) NSString *pendingKey;
@property (nonatomic, readonly, copy) NSString *cancelValue;
@property (nonatomic, readonly, copy) NSArray<ErhaiBootTarget *> *targets;
@end

// Hardware slots, named by what the panel shows. Frequencies are in MHz, temperatures in °C, limits and brightness in %.
extern NSString *const kErhaiSlotClusterFreq;
extern NSString *const kErhaiSlotClusterMaxFreq;
extern NSString *const kErhaiSlotClusterLimitFreq;
extern NSString *const kErhaiSlotCpuTemp;
extern NSString *const kErhaiSlotCpuSpeedLimit;
extern NSString *const kErhaiSlotGpuName;
extern NSString *const kErhaiSlotGpuMaxFreq;
extern NSString *const kErhaiSlotGpuLimitFreq;
extern NSString *const kErhaiSlotGpuIrq;
extern NSString *const kErhaiSlotGpuTemp;
extern NSString *const kErhaiSlotSkinTemp;
extern NSString *const kErhaiSlotRefreshRate;
extern NSString *const kErhaiSlotBrightness;

@interface ErhaiProfile : NSObject

// -ProfilePath alone if given; otherwise ~/Library/Application Support/NullArcStatus/profile.json5, then the
// system-wide NullArcStatus profiles. On a NullArc/Phx host the bundled nullarc-thinkbook-780m profile is the
// fallback when no user profile exists.
+ (instancetype)load;
// Reads one JSON5 profile file; nil when missing, not JSON, or not schema 1.
+ (nullable instancetype)profileAtPath:(NSString *)path;

@property (nonatomic, readonly, copy, nullable) NSString *path;
// YES when loaded from the bundle's built-in NullArc profile.
@property (nonatomic, readonly) BOOL builtin;
@property (nonatomic, readonly, copy, nullable) NSString *deviceSymbol;
// Optional localized device display name (NullArcStatus addition; falls back to the product name).
@property (nonatomic, readonly, copy, nullable) NSString *deviceName;
// Names of the hardware slots the profile configures (without resolving them against this host).
@property (nonatomic, readonly, copy) NSArray<NSString *> *hardwareSlots;

// The platform is a GitHub repository, "owner/name": its name, author and page follow from it.
@property (nonatomic, readonly, copy, nullable) NSString *platformGithub;
@property (nonatomic, readonly, copy, nullable) NSString *platformName;
@property (nonatomic, readonly, copy, nullable) NSString *platformAuthor;
@property (nonatomic, readonly, copy, nullable) NSURL *platformURL;
// The installed release, from VERSION in the platform's directory: the version, then key=value lines such as commit=.
@property (nonatomic, readonly, copy, nullable) NSString *platformVersion;
@property (nonatomic, readonly, copy, nullable) NSString *platformCommit;
@property (nonatomic, readonly, copy, nullable) NSURL *noticesURL;
@property (nonatomic, readonly, copy, nullable) NSURL *upgradeURL;
@property (nonatomic, readonly) BOOL managesApp;

@property (nonatomic, readonly, copy) NSArray<NSString *> *clusterNames;
// IOKit class of a network controller -> its ErhaiNetLinkKind.
@property (nonatomic, readonly, copy) NSDictionary<NSString *, NSNumber *> *networkClasses;
@property (nonatomic, readonly, copy, nullable) NSString *fastChargeMarker;
@property (nonatomic, readonly, copy) NSArray<ErhaiControlSpec *> *controls;
@property (nonatomic, readonly, nullable) ErhaiBootSwitchSpec *bootSwitch;
@property (nonatomic, readonly, copy) NSDictionary<NSString *, id> *defaultPrefs;

- (nullable ErhaiSource *)source:(NSString *)slot;

@end

// A value, or a dictionary of values by language: the one for the app's language, with "en" as the fallback.
id _Nullable ErhaiLocalized(id _Nullable value);

NS_ASSUME_NONNULL_END
