// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
#import "Registry.h"
#include <sys/sysctl.h>

@implementation ErhaiService {
    io_service_t _service;
}

- (instancetype)initWithClass:(NSString *)className {
    self = [super init];
    if (self) _className = [className copy];
    return self;
}

- (void)dealloc {
    if (_service) IOObjectRelease(_service);
}

- (io_service_t)service {
    if (!_service) _service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(_className.UTF8String));
    return _service;
}

@end

id ErhaiRegProperty(io_registry_entry_t entry, NSString *key) {
    if (!entry) return nil;
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(entry, (__bridge CFStringRef)key, kCFAllocatorDefault, 0));
}

BOOL ErhaiRegInt(id value, int64_t *out) {
    if (![value isKindOfClass:[NSNumber class]]) return NO;
    int64_t n = [value longLongValue];
    if (n > INT32_MAX && n <= UINT32_MAX) n = (int32_t)(uint32_t)n;
    *out = n;
    return YES;
}

BOOL ErhaiRegDouble(id value, double *out) {
    if ([value isKindOfClass:[NSNumber class]] && CFNumberIsFloatType((__bridge CFNumberRef)value)) {
        *out = [value doubleValue];
        return YES;
    }
    int64_t n = 0;
    if (!ErhaiRegInt(value, &n)) return NO;
    *out = (double)n;
    return YES;
}

NSString *ErhaiRegString(id value) {
    NSString *s = nil;
    if ([value isKindOfClass:[NSString class]]) {
        s = value;
    } else if ([value isKindOfClass:[NSData class]]) {
        s = [[[NSString alloc] initWithData:value encoding:NSUTF8StringEncoding]
             stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"\0"]];
    }
    return s.length > 0 ? [s copy] : nil;
}

BOOL ErhaiRegConformsUpward(io_registry_entry_t entry, const char *className) {
    IOObjectRetain(entry);
    while (entry) {
        if (IOObjectConformsTo(entry, className)) {
            IOObjectRelease(entry);
            return YES;
        }
        io_registry_entry_t parent = 0;
        kern_return_t kr = IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent);
        IOObjectRelease(entry);
        entry = kr == KERN_SUCCESS ? parent : 0;
    }
    return NO;
}

BOOL ErhaiIsNullArcHost(void) {
    static const char *const classes[] = { "PhxBringup", "PhxAccel" };
    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); ++i) {
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(classes[i]));
        if (svc) {
            IOObjectRelease(svc);
            return YES;
        }
    }
    int value = 0;
    size_t size = sizeof(value);
    return sysctlbyname("debug.phx_pm_state", &value, &size, NULL, 0) == 0;
}
