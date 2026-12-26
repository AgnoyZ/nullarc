/*
 * Deterministic CPU mock lifetime/order cases for tests/test_item308_buffer_lifetime.py.
 * Compiled with the extracted production methods/functions from buffer_lifetime_fixtures.m.
 */
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); abort(); } } while (0)

static uint8_t *host_alloc(size_t n, uint8_t fill) {
    uint8_t *p = malloc(n ? n : 1);
    CHECK(p != NULL);
    memset(p, fill, n);
    return p;
}
static const NSUInteger kSharedOpt = ((NSUInteger)MTLStorageModeShared << MTLResourceStorageModeShift);
static const NSUInteger kManagedOpt = ((NSUInteger)MTLStorageModeManaged << MTLResourceStorageModeShift);
static const NSUInteger kPrivateOpt = ((NSUInteger)MTLStorageModePrivate << MTLResourceStorageModeShift);
static const NSUInteger kMemorylessOpt = ((NSUInteger)MTLStorageModeMemoryless << MTLResourceStorageModeShift);

static void test_zero_private_memoryless_never_call_deallocator(NVMTLDevice *dev) {
    reset_mocks();
    uint8_t *host = host_alloc(64, 0xA5);
    id dealloc = make_host_deallocator();
    __weak NVMTLBuffer *wb = nil;
    @autoreleasepool {
        id r0 = [dev newBufferWithBytesNoCopy:host length:0 options:kSharedOpt deallocator:dealloc];
        CHECK(r0 == nil);
        id rp = [dev newBufferWithBytesNoCopy:host length:64 options:kPrivateOpt deallocator:dealloc];
        CHECK(rp == nil);
        id rm = [dev newBufferWithBytesNoCopy:host length:64 options:kMemorylessOpt deallocator:dealloc];
        CHECK(rm == nil);
        (void)r0; (void)rp; (void)rm;
        wb = nil;
    }
    CHECK(wb == nil);
    CHECK(g_dealloc_calls == 0);
    CHECK(g_host_freed == 0);
    CHECK(g_import_calls == 0 && g_create_calls == 0 && g_len_calls == 0);
    CHECK(host[0] == 0xA5 && host[63] == 0xA5);
    free(host);
    printf("PASS zero/private/memoryless refusal never invokes deallocator\n");
}

static void test_null_pointer_standin_deallocator_contract(NVMTLDevice *dev) {
    reset_mocks();
    id dealloc = make_host_deallocator();
    __weak NVMTLBuffer *wb = nil;
    const NSUInteger len = 64;
    @autoreleasepool {
        id r = [dev newBufferWithBytesNoCopy:NULL length:len options:kSharedOpt deallocator:dealloc];
        CHECK(r != nil);
        CHECK(g_len_calls == 1);
        CHECK(g_len_no_native_during == 1);
        CHECK(gNoNativeBuf == 0);
        CHECK(g_dealloc_calls == 0);
        NVMTLBuffer *b = (NVMTLBuffer *)r;
        uint8_t *p = (uint8_t *)[b contents];
        CHECK(p != NULL);
        for (NSUInteger i = 0; i < len; i++) CHECK(p[i] == 0);
        CHECK(g_modify_calls == 0);
        CHECK(b->_hostBytes == NULL && b->_hostBytesLen == len);
        wb = b;
    }
    CHECK(wb == nil);
    CHECK(g_dealloc_calls == 1);
    CHECK(g_dealloc_ptr == NULL);
    CHECK(g_dealloc_len == len);
    CHECK(g_retire_calls == 1);
    printf("PASS NULL-pointer stand-in keeps zero-filled contents and reports (NULL,len) once\n");
}

static void test_create_failure_never_calls_deallocator(NVMTLDevice *dev) {
    reset_mocks();
    g_import_fail = 1;
    g_create_fail = 1;
    uint8_t *host = host_alloc(64, 0x5A);
    id dealloc = make_host_deallocator();
    @autoreleasepool {
        id r = [dev newBufferWithBytesNoCopy:host length:64 options:kSharedOpt deallocator:dealloc];
        CHECK(r == nil);
        CHECK(g_import_calls == 1 && g_create_calls == 1);
        /* NullArc ownership policy/inference (not a documented Metal nil-callback guarantee): Apple's
         * makeBuffer(bytesNoCopy:...) page documents deallocation of an existing buffer and nil on failure
         * without explicitly promising nil-callback behavior; NullArc's zero-length branch observes no
         * callback on nil. Pre-fix NVMTLBuffer -dealloc ran it with (NULL,0). */
        CHECK(g_dealloc_calls == 0);
        CHECK(g_host_freed == 0);
        CHECK(host[0] == 0x5A && host[63] == 0x5A);
        host[0] = 0x77;
        CHECK(host[0] == 0x77);
    }
    CHECK(g_dealloc_calls == 0);
    CHECK(g_host_freed == 0);
    CHECK(host[0] == 0x77);
    free(host);
    printf("PASS failed allocation returns nil without calling the caller deallocator\n");
}

static void test_imported_shared_deallocator_gets_original_bytes(NVMTLDevice *dev) {
    reset_mocks();
    uint8_t *host = host_alloc(64, 0x11);
    id dealloc = make_host_deallocator();
    __weak NVMTLBuffer *wb = nil;
    @autoreleasepool {
        NVMTLBuffer *b = (NVMTLBuffer *)[dev newBufferWithBytesNoCopy:host length:64 options:kSharedOpt deallocator:dealloc];
        CHECK(b != nil);
        CHECK(g_import_calls == 1 && g_create_calls == 0);
        CHECK(g_dealloc_calls == 0 && g_retire_calls == 0);
        CHECK(b->_hostPtr == NULL && b->_hostLen == 0);   /* imported pages are zero-copy: no sync_in/out */
        CHECK(b->_b.imported == 1 && b->_b.map == host && b->_b.size == 64);
        CHECK(b->_hostBytes == host && b->_hostBytesLen == 64);
        CHECK((uint8_t *)[b contents] == host);
        host[5] = 0x22;
        CHECK(((uint8_t *)[b contents])[5] == 0x22);
        nvmtl_buffer_sync_in(b);
        CHECK(g_sync_in_notes == 0 && g_dealloc_calls == 0 && host[5] == 0x22);
        wb = b;
    }
    CHECK(wb == nil);
    CHECK(g_retire_calls == 1);
    CHECK(g_dealloc_calls == 1);
    CHECK(g_dealloc_ptr == (void *)host && g_dealloc_len == 64);
    CHECK(g_host_freed == 1);
    CHECK(strcmp(g_events, "RD") == 0);
    printf("PASS imported zero-copy buffer retires before handing the original bytes/length to deallocator\n");
}

static void test_managed_large_deallocator_and_order(NVMTLDevice *dev) {
    reset_mocks();
    const NSUInteger len = 1u << 20;
    uint8_t *host = host_alloc(len, 0x33);
    id dealloc = make_host_deallocator();
    __weak NVMTLBuffer *wb = nil;
    @autoreleasepool {
        NVMTLBuffer *b = (NVMTLBuffer *)[dev newBufferWithBytesNoCopy:host length:len options:kManagedOpt deallocator:dealloc];
        CHECK(b != nil);
        CHECK(g_import_calls == 1 && g_create_calls == 1 && g_create_host_visible_last == 0);
        CHECK(b->_storage == MTLStorageModeManaged);
        CHECK(b->_shadow.map == host && b->_shadow.imported == 1);
        CHECK(b->_b.map == NULL && b->_b.buf != NULL && b->_b.size == len);
        CHECK(b->_hostBytes == host && b->_hostBytesLen == len);
        CHECK(g_modify_calls == 1 && g_modify_length == len);
        CHECK((uint8_t *)[b contents] == host);
        CHECK(g_dealloc_calls == 0);
        wb = b;
    }
    CHECK(wb == nil);
    CHECK(g_retire_calls == 2);   /* _b and _shadow are both retired before caller storage is released */
    CHECK(g_dealloc_calls == 1);
    CHECK(g_dealloc_ptr == (void *)host && g_dealloc_len == len);
    CHECK(g_host_freed == 1);
    CHECK(strcmp(g_events, "RRD") == 0);
    printf("PASS managed VRAM-copy buffer retires both backings then reports the shadow pages to deallocator\n");
}

static void test_managed_vram_refusal_fallback_deallocator(NVMTLDevice *dev) {
    reset_mocks();
    const NSUInteger len = 1u << 20;
    uint8_t *host = host_alloc(len, 0x44);
    id dealloc = make_host_deallocator();
    g_create_fail = 1;
    __weak NVMTLBuffer *wb = nil;
    @autoreleasepool {
        NVMTLBuffer *b = (NVMTLBuffer *)[dev newBufferWithBytesNoCopy:host length:len options:kManagedOpt deallocator:dealloc];
        CHECK(b != nil);
        CHECK(g_import_calls == 1 && g_create_calls == 1);
        CHECK(b->_b.map == host && b->_b.imported == 1);
        CHECK(b->_shadow.buf == NULL && b->_shadow.map == NULL);
        CHECK(b->_hostBytes == host && b->_hostBytesLen == len);
        CHECK((uint8_t *)[b contents] == host);
        CHECK(g_dealloc_calls == 0);
        wb = b;
    }
    CHECK(wb == nil);
    CHECK(g_retire_calls == 1);
    CHECK(g_dealloc_calls == 1);
    CHECK(g_dealloc_ptr == (void *)host && g_dealloc_len == len);
    CHECK(g_host_freed == 1);
    CHECK(strcmp(g_events, "RD") == 0);
    printf("PASS managed VRAM refusal fallback preserves caller pages and original deallocator args\n");
}

static void test_copied_fallback_lifetime_sync_and_order(NVMTLDevice *dev) {
    reset_mocks();
    g_import_fail = 1;
    const NSUInteger len = 64;
    uint8_t *host = host_alloc(len, 0x41);
    id dealloc = make_host_deallocator();
    NVMTLSubmissionPart *part = [NVMTLSubmissionPart new];
    NSMutableSet *resources = [[NSMutableSet alloc] init];
    __weak NVMTLBuffer *wb = nil;
    @autoreleasepool {
        NVMTLBuffer *b = (NVMTLBuffer *)[dev newBufferWithBytesNoCopy:host length:len options:kSharedOpt deallocator:dealloc];
        CHECK(b != nil);
        CHECK(g_import_calls == 1 && g_create_calls == 1 && g_create_host_visible_last == 1);
        CHECK(b->_hostPtr == host && b->_hostLen == len);
        CHECK(b->_hostBytes == host && b->_hostBytesLen == len);
        CHECK(b->_b.map != NULL && b->_b.map != host && b->_b.imported == 0);
        CHECK(((uint8_t *)b->_b.map)[0] == 0x41 && ((uint8_t *)b->_b.map)[len - 1] == 0x41);
        CHECK((uint8_t *)[b contents] == host);
        [resources addObject:b];
        part->resources = resources;
        wb = b;
        /* The production prepare helper returns an autoreleased allObjects array: drain the temporary pool so the
         * part and its copyInputs are the only remaining owners before asserting completion-time release. */
        @autoreleasepool { nvmtl_prepare_submission_copies(part); }
        CHECK(part->copyInputsPrepared);
        CHECK(part->copyInputs.count == 1 && part->copyInputs[0] == wb);
        CHECK(part->hasHostCopies);
        NSArray *first = part->copyInputs;
        @autoreleasepool { nvmtl_prepare_submission_copies(part); }
        CHECK(part->copyInputs == first);
        first = nil;
        resources = nil;
    }
    CHECK(wb != nil);                 /* wrapper retained by part->resources and part->copyInputs */
    CHECK(g_dealloc_calls == 0);      /* storage still valid while the command buffer owns the wrapper */
    NVMTLBuffer *held = wb;
    CHECK(held != nil);

    /* Caller CPU update is copied into the driver's staging buffer by the production sync_in helper. */
    host[0] = 0x42; host[len - 1] = 0x43;
    for (NVMTLBuffer *buffer in part->copyInputs) nvmtl_buffer_sync_in(buffer);
    CHECK(((uint8_t *)held->_b.map)[0] == 0x42 && ((uint8_t *)held->_b.map)[len - 1] == 0x43);
    CHECK(g_sync_in_notes == 1);
    CHECK(g_dealloc_calls == 0);

    /* Simulate GPU output into the staging buffer, then the production completion-time writeback selection. */
    ((uint8_t *)held->_b.map)[0] = 0x99;
    ((uint8_t *)held->_b.map)[len - 1] = 0x77;
    held = nil;
    @autoreleasepool {
        NSArray *writes = nvmtl_submission_copies(part->resources, YES);
        CHECK(writes.count == 1 && writes[0] == wb);
        for (NVMTLBuffer *buffer in writes) nvmtl_buffer_sync_out(buffer);
    }
    CHECK(host[0] == 0x99 && host[len - 1] == 0x77);
    CHECK(g_sync_out_notes == 1);
    CHECK(g_dealloc_calls == 0);
    CHECK(strcmp(g_events, "IO") == 0);

    /* Command completion drops the last wrapper references; retire precedes the caller deallocator, which must
     * receive the original pages/bytes after the writeback has landed. */
    part->copyInputs = nil;
    part->resources = nil;
    part = nil;
    CHECK(wb == nil);
    CHECK(g_retire_calls == 1);
    CHECK(g_dealloc_calls == 1);
    CHECK(g_dealloc_ptr == (void *)host && g_dealloc_len == len);
    CHECK(g_dealloc_first_byte == 0x99);   /* valid output visible to the host pages at release */
    CHECK(g_host_freed == 1);
    CHECK(strcmp(g_events, "IORD") == 0);
    printf("PASS copied fallback retains wrapper/storage through sync_in+sync_out, then retires and frees\n");
}

static void test_copyinputs_selection_and_written_only(NVMTLDevice *dev) {
    (void)dev;
    reset_mocks();
    NVMTLBuffer *hostBuf = [NVMTLBuffer new];
    hostBuf->_hostPtr = (void *)(uintptr_t)0x1111;
    hostBuf->_hostLen = 16;
    NVMTLBuffer *shadowBuf = [NVMTLBuffer new];
    shadowBuf->_shadow.map = (void *)(uintptr_t)0x2222;
    shadowBuf->_shadow.size = 16;
    NVMTLBuffer *readBuf = [NVMTLBuffer new];
    readBuf->_hostPtr = (void *)(uintptr_t)0x3333;
    readBuf->_hostLen = 16;
    NVMTLBuffer *writeBuf = [NVMTLBuffer new];
    writeBuf->_hostPtr = (void *)(uintptr_t)0x4444;
    writeBuf->_hostLen = 16;
    NVMTLBuffer *unknownBuf = [NVMTLBuffer new];
    unknownBuf->_hostPtr = (void *)(uintptr_t)0x5555;
    unknownBuf->_hostLen = 16;
    NVMTLBuffer *parentBuf = [NVMTLBuffer new];
    parentBuf->_hostPtr = (void *)(uintptr_t)0x6666;
    parentBuf->_hostLen = 16;
    NVMTLBuffer *plainBuf = [NVMTLBuffer new];

    NVMTLTexture *readTex = [NVMTLTexture new];
    readTex->_usage = MTLTextureUsageShaderRead; readTex->_backBuf = readBuf;
    NVMTLTexture *writeTex = [NVMTLTexture new];
    writeTex->_usage = MTLTextureUsageShaderWrite; writeTex->_backBuf = writeBuf;
    NVMTLTexture *unknownTex = [NVMTLTexture new];
    unknownTex->_usage = MTLTextureUsageUnknown; unknownTex->_backBuf = unknownBuf;
    NVMTLTexture *parentRoot = [NVMTLTexture new];
    parentRoot->_usage = MTLTextureUsageShaderRead; parentRoot->_backBuf = parentBuf;
    NVMTLTexture *parentTex = [NVMTLTexture new];
    parentTex->_usage = MTLTextureUsageShaderRead; parentTex->_parent = parentRoot;
    NVMTLTexture *plainTex = [NVMTLTexture new];
    plainTex->_usage = MTLTextureUsageShaderWrite; plainTex->_backBuf = plainBuf;
    NVMTLTexture *emptyTex = [NVMTLTexture new];
    emptyTex->_usage = MTLTextureUsageShaderWrite;

    /* read/write/unknown/parent buffers are reached only through textures; keeping them out of the set directly
     * makes the writtenOnly texture filter observable.  Local strong references own them for this case. */
    NSMutableSet *res = [[NSMutableSet alloc] init];
    for (id o in @[hostBuf, shadowBuf, plainBuf, readTex, writeTex, unknownTex, parentRoot, parentTex, plainTex, emptyTex])
        [res addObject:o];

    NVMTLSubmissionPart *part = [NVMTLSubmissionPart new];
    part->resources = res;
    @autoreleasepool { nvmtl_prepare_submission_copies(part); }
    CHECK(part->copyInputsPrepared);
    CHECK(part->hasHostCopies);
    NSArray<NVMTLBuffer *> *inputs = part->copyInputs;
    CHECK(inputs.count == 6);
    CHECK([inputs containsObject:hostBuf]);
    CHECK([inputs containsObject:shadowBuf]);
    CHECK([inputs containsObject:readBuf]);
    CHECK([inputs containsObject:writeBuf]);
    CHECK([inputs containsObject:unknownBuf]);
    CHECK([inputs containsObject:parentBuf]);
    CHECK(![inputs containsObject:plainBuf]);

    NSArray<NVMTLBuffer *> *writes = nil;
    @autoreleasepool { writes = nvmtl_submission_copies(res, YES); }
    /* Direct host/shadow buffers always write back; ShaderRead-only textures and ShaderRead parent textures do
     * not, ShaderWrite and Unknown-usage textures do. */
    CHECK(writes.count == 4);
    CHECK([writes containsObject:hostBuf]);
    CHECK([writes containsObject:shadowBuf]);
    CHECK([writes containsObject:writeBuf]);
    CHECK([writes containsObject:unknownBuf]);
    CHECK(![writes containsObject:readBuf]);
    CHECK(![writes containsObject:parentBuf]);
    CHECK(![writes containsObject:plainBuf]);

    /* A sealed part with only a managed shadow input has copyInputs but no host-copy hold flag. */
    NVMTLSubmissionPart *managedOnly = [NVMTLSubmissionPart new];
    NSMutableSet *mres = [[NSMutableSet alloc] init];
    [mres addObject:shadowBuf];
    managedOnly->resources = mres;
    @autoreleasepool { nvmtl_prepare_submission_copies(managedOnly); }
    CHECK(managedOnly->copyInputs.count == 1 && managedOnly->copyInputs[0] == shadowBuf);
    CHECK(!managedOnly->hasHostCopies);

    managedOnly->copyInputs = nil; managedOnly->resources = nil; managedOnly = nil;
    part->copyInputs = nil; part->resources = nil; part = nil;
    res = nil; mres = nil;
    printf("PASS submission copyInputs selects direct/texture host+shadow backings and written-only writebacks\n");
}

static void test_managed_sync_out_branch_and_order(void) {
    reset_mocks();
    const NSUInteger len = 32;
    uint8_t *host = host_alloc(len, 0x10);
    uint8_t *devmap = host_alloc(len, 0x5A);
    NVMTLBuffer *b = [NVMTLBuffer new];
    b->_b.buf = (void *)(uintptr_t)0x9001;
    b->_b.map = devmap;
    b->_b.size = len;
    b->_b.alloc = len;
    b->_shadow.buf = (void *)(uintptr_t)0x9002;
    b->_shadow.map = host;
    b->_shadow.size = len;
    b->_shadow.alloc = len;
    b->_shadow.imported = 1;
    b->_syncOut = 1;
    b->_zshadow = 1;

    nvmtl_buffer_sync_out(b);
    CHECK(b->_syncOut == 0 && b->_zshadow == 0);
    CHECK(g_copy_calls == 1);
    CHECK(host[0] == 0x5A && host[len - 1] == 0x5A);
    CHECK(g_events[0] == 'C');
    host[0] = 0;
    nvmtl_buffer_sync_out(b);   /* cleared _syncOut: no second GPU copy */
    CHECK(g_copy_calls == 1 && host[0] == 0);
    b = nil;
    CHECK(g_retire_calls == 2); /* retire frees only the driver-owned map, never the imported host pages */
    CHECK(host[0] == 0);
    free(host);
    printf("PASS managed sync_out executes one ordered GPU writeback and clears _syncOut\n");
}

static void test_sync_helpers_guard_missing_backing(void) {
    reset_mocks();
    uint8_t *host = host_alloc(16, 0x66);
    NVMTLBuffer *b = [NVMTLBuffer new];
    b->_hostPtr = host;
    b->_hostLen = 16;
    b->_b.buf = (void *)(uintptr_t)0x7001;
    b->_b.map = NULL;
    b->_b.size = 16;
    nvmtl_buffer_sync_in(b);
    nvmtl_buffer_sync_out(b);
    CHECK(g_sync_in_notes == 0 && g_sync_out_notes == 0);
    CHECK(host[0] == 0x66);
    /* A normal host-copy buffer with a nonnull staging map does sync both directions. */
    uint8_t *devmap = host_alloc(16, 0x00);
    b->_b.map = devmap;
    nvmtl_buffer_sync_in(b);
    CHECK(devmap[0] == 0x66 && g_sync_in_notes == 1);
    devmap[0] = 0x77;
    nvmtl_buffer_sync_out(b);
    CHECK(host[0] == 0x77 && g_sync_out_notes == 1);
    b->_hostPtr = NULL; b->_hostLen = 0;
    b = nil;
    CHECK(g_retire_calls == 1);
    free(host);
    printf("PASS sync helpers preserve guarded behavior for missing backing and normal copy backing\n");
}

int main(void) {
    @autoreleasepool {
        NVMTLDevice *dev = [NVMTLDevice new];
        test_zero_private_memoryless_never_call_deallocator(dev);
        test_null_pointer_standin_deallocator_contract(dev);
        test_create_failure_never_calls_deallocator(dev);
        test_imported_shared_deallocator_gets_original_bytes(dev);
        test_managed_large_deallocator_and_order(dev);
        test_managed_vram_refusal_fallback_deallocator(dev);
        test_copied_fallback_lifetime_sync_and_order(dev);
        test_copyinputs_selection_and_written_only(dev);
        test_managed_sync_out_branch_and_order();
        test_sync_helpers_guard_missing_backing();
    }
    printf("test_item308_buffer_lifetime: all CPU mock cases PASS\n");
    return 0;
}
