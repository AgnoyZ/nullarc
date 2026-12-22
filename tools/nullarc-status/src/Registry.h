// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
// Reading the IORegistry: services, properties and the Core Foundation values they hold.
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>

NS_ASSUME_NONNULL_BEGIN

// The first service of an IOKit class, looked up until it is found and then kept: the app may start before the
// driver matches.
@interface ErhaiService : NSObject
@property (nonatomic, readonly, copy) NSString *className;
- (instancetype)initWithClass:(NSString *)className;
- (io_service_t)service;
@end

id _Nullable ErhaiRegProperty(io_registry_entry_t entry, NSString *key);
// A number or boolean. A 32-bit OSNumber holding a negative value arrives zero-extended; it is sign-extended here.
BOOL ErhaiRegInt(id _Nullable value, int64_t *out);
BOOL ErhaiRegDouble(id _Nullable value, double *out);
// A string, or UTF-8 data such as a device tree property without its trailing NULs; nil when empty.
NSString *_Nullable ErhaiRegString(id _Nullable value);
// Whether entry or one of its ancestors in the service plane is a className.
BOOL ErhaiRegConformsUpward(io_registry_entry_t entry, const char *className);
// NullArcStatus: YES when the NullArc driver stack (PhxBringup / PhxAccel / debug.phx_* sysctls) is present.
BOOL ErhaiIsNullArcHost(void);

NS_ASSUME_NONNULL_END
