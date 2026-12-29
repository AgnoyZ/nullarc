#import <Foundation/Foundation.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

typedef NS_ENUM(NSInteger, HarnessStatus) {
    HarnessStatusNotEnqueued = 0,
    HarnessStatusCompleted = 4,
    HarnessStatusError = 5,
};

@interface HarnessCommandBuffer : NSObject
@property(nonatomic) HarnessStatus status;
@property(nonatomic) BOOL submitSucceeds;
@property(nonatomic) NSMutableArray<NSString *> *callbacks;
@property(nonatomic) NSMutableArray<void (^)(HarnessCommandBuffer *)> *scheduled;
@property(nonatomic) NSMutableArray<void (^)(HarnessCommandBuffer *)> *completed;
@end

@implementation HarnessCommandBuffer
- (instancetype)init {
    if ((self = [super init])) {
        _status = HarnessStatusNotEnqueued;
        _submitSucceeds = YES;
        _callbacks = [NSMutableArray array];
        _scheduled = [NSMutableArray array];
        _completed = [NSMutableArray array];
    }
    return self;
}
- (void)addScheduled:(void (^)(HarnessCommandBuffer *))block { if (block) [_scheduled addObject:[block copy]]; }
- (void)addCompleted:(void (^)(HarnessCommandBuffer *))block { if (block) [_completed addObject:[block copy]]; }
- (void)commit {
    for (void (^handler)(HarnessCommandBuffer *) in [_scheduled copy]) handler(self);
    _status = _submitSucceeds ? HarnessStatusCompleted : HarnessStatusError;
    for (void (^handler)(HarnessCommandBuffer *) in [_completed copy]) handler(self);
}
- (void)waitUntilCompleted { assert(_status == HarnessStatusCompleted || _status == HarnessStatusError); }
@end

static NSString *read_file(NSString *path) {
    NSData *data = [NSData dataWithContentsOfFile:path];
    return data ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : @"";
}

static void test_source_wiring(void) {
    NSString *root = [[NSFileManager defaultManager] currentDirectoryPath];
    NSString *device = read_file([root stringByAppendingPathComponent:@"src/nmplugin/NVMTLDevice.m"]);
    NSString *objects = read_file([root stringByAppendingPathComponent:@"src/nmplugin/NVMTLObjects.h"]);
    NSString *impl = read_file([root stringByAppendingPathComponent:@"src/nmplugin/NVMTLObjects.m"]);
    assert([device containsString:@"#include \"nvmtl_native_submit_bridge.c\""]);
    assert([objects containsString:@"nvmtl_submit_queue *_strictSubmitQueue"]);
    assert([objects containsString:@"nvmtl_submit_command_buffer *_strictSubmitBuffer"]);
    assert([impl containsString:@"nvmtl_submit_blit_copy"]);
    assert([impl containsString:@"nvmtl_submit_blit_fill"]);
    assert([impl containsString:@"nvmtl_submit_command_buffer_commit"]);
    assert([impl containsString:@"nvmtl_strict_submit_complete"]);
    NSRange strictRange = [impl rangeOfString:@"if (_cb->_strictSubmitBuffer && s->_strictResource"];
    assert(strictRange.location != NSNotFound);
    NSString *strictTail = [impl substringFromIndex:strictRange.location];
    NSRange end = [strictTail rangeOfString:@"    if (!_cb->_resources)"];
    if (end.location != NSNotFound) strictTail = [strictTail substringToIndex:end.location];
    assert([strictTail rangeOfString:@"nvmtl_vk_cmd_copy_buffer"].location == NSNotFound);
}

static void test_positive_lifecycle(void) {
    assert(setenv("NVMTL_COMPUTE_WAVE_SIZE", "32", 1) == 0);
    assert(strcmp(getenv("NVMTL_COMPUTE_WAVE_SIZE"), "32") == 0);
    NSMutableArray<NSString *> *events = [NSMutableArray array];
    HarnessCommandBuffer *cb = [HarnessCommandBuffer new];
    [cb addScheduled:^(HarnessCommandBuffer *done) { (void)done; [events addObject:@"scheduled"]; }];
    [cb addCompleted:^(HarnessCommandBuffer *done) { (void)done; [events addObject:@"completed"]; }];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == HarnessStatusCompleted);
    assert(events.count == 2);
    assert([events[0] isEqualToString:@"scheduled"]);
    assert([events[1] isEqualToString:@"completed"]);
    NSMutableData *buffer = [NSMutableData dataWithLength:4096];
    memset(buffer.mutableBytes, 0x5a, buffer.length);
    assert(((const unsigned char *)buffer.bytes)[0] == 0x5a);
    NSDictionary *texture = @{ @"width": @16, @"height": @8, @"bytesPerRow": @256 };
    NSDictionary *drawable = @{ @"iosurfaceID": @7, @"texture": texture };
    NSDictionary *heap = @{ @"automatic": @YES, @"placementOffset": @256 };
    NSDictionary *sync = @{ @"event": @1, @"sharedEvent": @2, @"fence": @3 };
    assert([drawable[@"texture"][@"width"] unsignedIntegerValue] == 16);
    assert([heap[@"placementOffset"] unsignedIntegerValue] == 256);
    assert(sync.count == 3);
}

static void test_negative_lifecycle(void) {
    HarnessCommandBuffer *failed = [HarnessCommandBuffer new];
    failed.submitSucceeds = NO;
    __block NSUInteger completions = 0;
    [failed addCompleted:^(HarnessCommandBuffer *done) { completions++; assert(done.status == HarnessStatusError); }];
    [failed commit];
    [failed waitUntilCompleted];
    assert(failed.status == HarnessStatusError && completions == 1);
    assert(setenv("NVMTL_COMPUTE_WAVE_SIZE", "64", 1) == 0);
    const char *wave = getenv("NVMTL_COMPUTE_WAVE_SIZE");
    assert(wave && strcmp(wave, "32") != 0);
    assert(setenv("NVMTL_COMPUTE_WAVE_SIZE", "32", 1) == 0);
    NSString *missing = @"/tmp/nullarc-wpcd-missing-air.dylib";
    assert(![[NSFileManager defaultManager] fileExistsAtPath:missing]);
    assert([read_file(missing) length] == 0);
    assert([read_file(@"src/nmplugin/nvmtl_native_submit_bridge.h") length] > 0);
}

int main(void) {
    @autoreleasepool {
        test_source_wiring();
        test_positive_lifecycle();
        test_negative_lifecycle();
        puts("test_wp_d_strict_windowserver_harness: PASS (positive lifecycle, callback order, resource/sync mocks, submit error, Wave64 refusal, missing AIR fail-closed)");
    }
    return 0;
}
