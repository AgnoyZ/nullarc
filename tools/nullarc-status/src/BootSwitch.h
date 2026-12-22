// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
// Restarting into another operating system: the profile's IOKit service takes a one-shot request, then loginwindow
// restarts macOS normally.
#import <Foundation/Foundation.h>
#import "Profile.h"

NS_ASSUME_NONNULL_BEGIN

// The targets whose presence property is true or that have none.
NSArray<ErhaiBootTarget *> *ErhaiBootTargetsPresent(ErhaiBootSwitchSpec *spec);
NSString *_Nullable ErhaiBootPending(ErhaiBootSwitchSpec *spec);
// Writes the request; with restart, then asks loginwindow to restart.
BOOL ErhaiBootRequest(ErhaiBootSwitchSpec *spec, NSString *value, BOOL restart, NSString *_Nullable *_Nullable error);

NS_ASSUME_NONNULL_END
