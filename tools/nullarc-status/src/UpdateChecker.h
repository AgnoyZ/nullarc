// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
// Privacy-preserving GitHub Releases update checker and release notes panel, one per project.
#import <AppKit/AppKit.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, ErhaiUpdateState) {
    ErhaiUpdateStateIdle = 0,
    ErhaiUpdateStateChecking,
    ErhaiUpdateStateUpToDate,
    ErhaiUpdateStateAvailable,
    ErhaiUpdateStateFailed,
};

@interface ErhaiUpdateController : NSObject

@property (nonatomic, readonly) ErhaiUpdateState state;
@property (nonatomic, readonly, copy, nullable) NSString *latestAvailableVersion;
@property (nonatomic, copy, nullable) void (^onStateChange)(void);

// repository is "owner/repo"; a development build, without a version, has no updater.
- (instancetype)initWithRepository:(NSString *)repository
                    currentVersion:(NSString *)currentVersion
                             title:(NSString *)title
                              hint:(NSString *)hint
                        upgradeURL:(nullable NSURL *)upgradeURL;
- (void)checkIfDue;
- (void)checkNow;
- (void)showChangelogPanel;

@end

NS_ASSUME_NONNULL_END
