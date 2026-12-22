// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
// Quick controls: one-click switches shown at the top of the panel or as their own menu bar items.
#import <Foundation/Foundation.h>
#import "Prefs.h"
#import "Profile.h"

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, ErhaiControlState) {
    ErhaiControlOff = 0,
    ErhaiControlOn,
    ErhaiControlNeedsAuthorization,
};

@interface ErhaiControl : NSObject
@property (nonatomic, readonly, copy) NSString *identifier;
@property (nonatomic, readonly, copy) NSString *label;
@property (nonatomic, readonly, copy) NSString *symbol;
@property (nonatomic, readonly) ErhaiControlState state;
// Called on the main queue whenever the state may have changed.
@property (nonatomic, copy, nullable) void (^onChange)(void);
- (void)toggle;
- (void)refresh;
@end

// The controls of this Mac: the profile's preference toggles, then keeping the display awake and reversing the
// scroll direction of mice and of trackpads, which the store keeps. The scroll tap is installed by the first refresh.
NSArray<ErhaiControl *> *ErhaiMakeControls(ErhaiProfile *profile, ErhaiPrefStore *store);

NS_ASSUME_NONNULL_END
