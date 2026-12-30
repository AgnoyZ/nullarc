/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 NullArc Contributors
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "item323_air_fixture.h"
#include "nvmtl_native_objc_bridge.h"

typedef id (^FailureCall)(NSError *__autoreleasing *);

// The uninitialized Metal superclass requires an accelerator-backed init
// before deallocation. Root this CPU-only fixture for the process lifetime.
static id<MTLDevice> fixtureDevice;

static void check_failure(FailureCall call, NSString *reason)
{
    NSError *error;
    @autoreleasepool {
        NSError *previous = [NSError errorWithDomain:@"Test" code:1 userInfo:nil];
        error = previous;
        assert(call(&error) == nil);
        assert(error != previous);
        assert([error isKindOfClass:NSError.class]);
        assert([error.localizedDescription containsString:reason]);
    }
    assert([error.localizedDescription containsString:reason]);
    NSString *description = [error description];
    assert(description.length > 0);
    assert(call(NULL) == nil);
}

static void check_caps(Class deviceClass, id<MTLDevice> device)
{
    SEL selector = @selector(maxThreadsPerThreadgroup);
    Method method = class_getInstanceMethod(deviceClass, selector);
    assert(method && method_getNumberOfArguments(method) == 2);
    struct objc_method_description protocolMethod =
        protocol_getMethodDescription(@protocol(MTLDevice), selector, YES, YES);
    assert(protocolMethod.types);
    assert(strcmp(method_getTypeEncoding(method), protocolMethod.types) == 0);
    char *returnType = method_copyReturnType(method);
    assert(returnType && strcmp(returnType, "{?=QQQ}") == 0);
    free(returnType);
    _Static_assert(sizeof(MTLSize) == 24, "x86_64 MTLSize must use a structure return");
    MTLSize size = [device maxThreadsPerThreadgroup];
    assert(size.width == 1024 && size.height == 1024 && size.depth == 1024);
    assert([device supportsFamily:MTLGPUFamilyMac2]);
    assert(![device supportsFamily:MTLGPUFamilyApple9]);

    // A synthetic caps snapshot lets the production getter run without device init.
    Ivar ivar = class_getInstanceVariable(deviceClass, "_strictNativeCaps");
    assert(ivar);
    nvmtl_strict_device_caps_t caps = { .wired_budget_bytes = 2ull << 30 };
    memcpy((char *)(__bridge void *)device + ivar_getOffset(ivar), &caps, sizeof(caps));
    assert([device recommendedMaxWorkingSetSize] == caps.wired_budget_bytes);
}

static NSData *fixture_library(void)
{
    spec_t spec = {0};
    meta_handles_t handles = {0};
    make_add_one(&spec, &handles);
    fixture_t fixture = {0};
    build_fixture(&spec, &fixture);
    assert(fixture.size && !g_failures);
    fixture_t wrapped = {0};
    wrap_fixture(&fixture, &wrapped);
    return [NSData dataWithBytes:wrapped.data length:wrapped.size];
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        assert(argc == 3);
        void *bundle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!bundle) {
            fprintf(stderr, "%s\n", dlerror());
            return 1;
        }
        Class deviceClass = NSClassFromString(@"NVMTLDevice");
        assert(deviceClass);
        fixtureDevice = [deviceClass alloc];
        id<MTLDevice> device = fixtureDevice;
        assert(device);
        check_caps(deviceClass, device);

        NSString *path = [@(argv[2]) stringByAppendingPathComponent:@"invalid.metallib"];
        assert([@"bad metallib" writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
        check_failure(^id(NSError **error) { return [device newLibraryWithFile:path error:error]; },
                      @"translation produced nothing");
        check_failure(^id(NSError **error) {
            return [device newLibraryWithURL:[NSURL fileURLWithPath:path] error:error];
        }, @"translation produced nothing");
        check_failure(^id(NSError **error) {
            return [device newLibraryWithData:dispatch_data_empty error:error];
        }, @"no library bytes");
        check_failure(^id(NSError **error) {
            return [device newLibraryWithSource:@"" options:nil error:error];
        }, @"precompiled metallib");
        check_failure(^id(NSError **error) {
            return [device newRenderPipelineStateWithDescriptor:[MTLRenderPipelineDescriptor new] error:error];
        }, @"vertex and fragment functions are required");
        check_failure(^id(NSError **error) {
            id<MTLFunction> function = nil;
            return [device newComputePipelineStateWithFunction:function error:error];
        }, @"compute pipeline refused");

        id<MTLLibrary> library;
        @autoreleasepool {
            NSData *bytes = fixture_library();
            dispatch_data_t first = dispatch_data_create(bytes.bytes, 16, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            dispatch_data_t rest = dispatch_data_create((const char *)bytes.bytes + 16, bytes.length - 16,
                                                         NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            dispatch_data_t data = dispatch_data_create_concat(first, rest);
            NSError *error = [NSError errorWithDomain:@"Test" code:1 userInfo:nil];
            library = [device newLibraryWithData:data error:&error];
            assert(library && !error);
        }
        assert([library.functionNames containsObject:@"item319_add_one"]);
        check_failure(^id(NSError **error) {
            return [library newFunctionWithName:@"missing" constantValues:[MTLFunctionConstantValues new] error:error];
        }, @"function has no compiled entry");
        puts("test_p4_2_objc_errors_caps: PASS");
    }
    return 0;
}
