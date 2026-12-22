// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent).
#import "BootSwitch.h"
#import "StatusFormat.h"
#include <ApplicationServices/ApplicationServices.h>
#include <CoreServices/CoreServices.h>

NSArray<ErhaiBootTarget *> *ErhaiBootTargetsPresent(ErhaiBootSwitchSpec *spec) {
    io_service_t svc = spec.service.service;
    if (!svc) return @[];
    NSMutableArray *present = [NSMutableArray array];
    for (ErhaiBootTarget *target in spec.targets) {
        if (!target.presentKey || [ErhaiRegProperty(svc, target.presentKey) isEqual:@YES]) [present addObject:target];
    }
    return present;
}

NSString *ErhaiBootPending(ErhaiBootSwitchSpec *spec) {
    return ErhaiRegString(ErhaiRegProperty(spec.service.service, spec.pendingKey));
}

static OSStatus sendLoginWindowRestart(void) {
    ProcessSerialNumber psn = { 0, kSystemProcess };
    AEAddressDesc targetDesc;
    OSStatus err = AECreateDesc(typeProcessSerialNumber, &psn, sizeof(psn), &targetDesc);
    if (err != noErr) return err;

    AppleEvent event = { typeNull, NULL };
    err = AECreateAppleEvent(kCoreEventClass, kAERestart, &targetDesc,
                             kAutoGenerateReturnID, kAnyTransactionID, &event);
    AEDisposeDesc(&targetDesc);
    if (err != noErr) return err;

    err = AESendMessage(&event, NULL, kAENoReply, kAEDefaultTimeout);
    AEDisposeDesc(&event);
    return err;
}

BOOL ErhaiBootRequest(ErhaiBootSwitchSpec *spec, NSString *value, BOOL restart, NSString **error) {
    io_service_t svc = spec.service.service;
    if (!svc) {
        if (error) *error = [NSString stringWithFormat:L(@"switch.error.unavailable"), spec.service.className];
        return NO;
    }
    kern_return_t kr = IORegistryEntrySetCFProperties(svc, (__bridge CFDictionaryRef)@{ spec.requestKey: value });
    if (kr != KERN_SUCCESS) {
        if (error) *error = [NSString stringWithFormat:L(@"switch.error.rejected"), kr];
        return NO;
    }
    OSStatus err = restart ? sendLoginWindowRestart() : noErr;
    if (err != noErr) {
        if (error) *error = [NSString stringWithFormat:L(@"switch.error.restart"), (int)err];
        return NO;
    }
    return YES;
}
