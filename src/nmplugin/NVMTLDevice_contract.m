/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#import <Metal/Metal.h>
#import "NVMTLObjects.h"
#import <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

/* Pin a private zero-copy Mach VM alias (copy=FALSE) over newBufferWithBytesNoCopy:'s client range.
 * QuartzCore wraps cross-process CA::Render::Shmem mappings via newBufferWithBytesNoCopy: and unmaps its own
 * virtual range via mach_vm_deallocate (CA::Render::Shmem::~Shmem on TerminateWindow) as soon as the layer
 * dies, while nvmtl.execution may still be running nvmtl_buffer_sync_in on a queued command buffer. Sharing
 * the underlying vm_object under our own private VM range costs 0 extra physical RAM, sees live shared writes,
 * and remains mapped until NVMTLBuffer -dealloc runs after all in-flight command buffers release the buffer. */
static void nvmtl_buffer_pin_host_alias(NVMTLBuffer *b, void *ptr, size_t len)
{
    if (!b || !ptr || !len || !vm_page_size) return;
    const mach_vm_size_t pmask = (mach_vm_size_t)vm_page_size - 1u;
    const mach_vm_size_t poff  = (mach_vm_size_t)((uintptr_t)ptr & pmask);
    if ((uint64_t)len > UINT64_MAX - (uint64_t)poff - (uint64_t)pmask) return;
    const mach_vm_address_t src_page = (mach_vm_address_t)((uintptr_t)ptr - (uintptr_t)poff);
    const mach_vm_size_t map_size    = ((mach_vm_size_t)len + poff + pmask) & ~pmask;
    mach_vm_address_t dst_page = 0;
    vm_prot_t cur_prot = 0, max_prot = 0;
    const kern_return_t kr = mach_vm_remap(mach_task_self(), &dst_page, map_size, 0,
                                           VM_FLAGS_ANYWHERE, mach_task_self(), src_page,
                                           FALSE, &cur_prot, &max_prot, VM_INHERIT_NONE);
    if (kr == KERN_SUCCESS && dst_page) {
        if (cur_prot & VM_PROT_READ) {
            b->_hostRemapBase = (uint64_t)dst_page;
            b->_hostRemapSize = (uint64_t)map_size;
            b->_hostRemapProt = (int)cur_prot;
            b->_hostSyncPtr   = (void *)((uintptr_t)dst_page + (uintptr_t)poff);
            static int said;
            if (!said++) nvlog("newBufferWithBytesNoCopy: pinned private Mach VM alias (prot 0x%x) over %zu-byte client pages",
                               (unsigned)cur_prot, len);
        } else {
            (void)mach_vm_deallocate(mach_task_self(), dst_page, map_size);
        }
    }
}

@implementation NVMTLDevice (Contract)
- (NSUInteger)doubleFPConfig { return 0; }
- (NSUInteger)featureProfile { return 10002; }
- (NSUInteger)getTimestampFrequency { return 1000000000ULL; }
- (NSUInteger)halfFPConfig { return 0; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return YES; }
- (BOOL)metalAssertionsEnabled { return NO; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)a0 { return 256; }
static void nvbt(const char *tag, int *count, int max);
- (id)newBufferWithBytesNoCopy:(void *)a0 length:(NSUInteger)a1 options:(NSUInteger)a2 deallocator:(id)a3
{
    const MTLStorageMode sm = (MTLStorageMode)((a2 >> MTLResourceStorageModeShift) & 0xF);
    if (nvmtl_air_native_only()) {
        if (!a0 || !a1 || a1 > UINTPTR_MAX - (uintptr_t)a0 ||
            (sm != MTLStorageModeShared && sm != MTLStorageModeManaged))
            return nil;
        NVMTLBuffer *b = [NVMTLBuffer new];
        b->_storage = sm;
        b->_ropt = a2 & ((MTLResourceOptions)0xF | ((MTLResourceOptions)0x3 << MTLResourceHazardTrackingModeShift));
        // The native resource allocator has no import for caller-owned memory.
        b->_strictMem = a0;
        b->_strictMemLen = (size_t)a1;
        b->_strictMemOwned = NO;
        b->_b.size = (size_t)a1;
        b->_hostBytes = a0; b->_hostBytesLen = (size_t)a1;
        b->_hostDealloc = [a3 copy];
        return b;
    }
    if (!a1) { nvlog("newBufferWithBytesNoCopy: zero length -> nil (the deallocator is not called)"); return nil; }
    if (sm == MTLStorageModePrivate || sm == MTLStorageModeMemoryless) {
        nvlog("newBufferWithBytesNoCopy: storage mode %d -> nil (a real driver ABORTS: storageModePrivate incompatible with ...WithBytes variant of newBuffer)", (int)sm);
        return nil; }
    if (!a0) {
        const int prevNoNative = gNoNativeBuf; gNoNativeBuf = 1;
        NVMTLBuffer *z = (NVMTLBuffer *)[self newBufferWithLength:a1 options:a2];
        gNoNativeBuf = prevNoNative;
        if (!z) { nvlog("newBufferWithBytesNoCopy: NULL pointer, %lu bytes: no buffer to stand in -> nil", (unsigned long)a1); return nil; }
        void *zc = [z contents];
        if (zc) { memset(zc, 0, a1); if (z->_shadow.map) [z didModifyRange:NSMakeRange(0, a1)]; }
        if (a3) { void (^user)(void *, NSUInteger) = [a3 copy]; const NSUInteger n = a1;
                  z->_hostBytes = NULL; z->_hostBytesLen = (size_t)n;
                  z->_hostDealloc = ^(void *p, NSUInteger l) { (void)p; (void)l; user(NULL, n); }; }
        { static int said; if (!said++) nvlog("newBufferWithBytesNoCopy: NULL pointer, %lu bytes -> a zero-filled buffer of our own; its deallocator gets (NULL, %lu)", (unsigned long)a1, (unsigned long)a1); }
        return z;
    }
    NVMTLBuffer *b = [NVMTLBuffer new];
    b->_storage = sm;
    b->_ropt = a2 & ((MTLResourceOptions)0xF | ((MTLResourceOptions)0x3 << MTLResourceHazardTrackingModeShift));
    b->_hostDealloc = a3 ? [a3 copy] : nil;
    b->_hostBytes = a0; b->_hostBytesLen = (size_t)a1;
    // Managed on a discrete GPU means the GPU works on its own copy, synchronized by didModifyRange (CPU -> GPU) and
    // synchronizeResource (GPU -> CPU). Apple's OpenCL wraps every cl_mem this way; importing the pages zero-copy put
    // every kernel access across PCIe instead (a 5600x4200 byte-image rotate: 6.6 s per dispatch, Geekbench 6 OpenCL
    // Horizon Detection hit the 60 s GPU watchdog). The caller's pages become the managed shadow, so contents is still
    // the caller's pointer, and the GPU side lives in VRAM. Under 1 MiB the transfer outweighs the win (the same
    // threshold the Shared pair uses), so small buffers stay zero-copy.
    if (sm == MTLStorageModeManaged && a1 >= (1u << 20) && nvmtl_vk_buffer_import_host(a0, a1, &b->_shadow) == 0) {
        if (nvmtl_vk_buffer_create(a1, 0, &b->_b) == 0) {
            [b didModifyRange:NSMakeRange(0, a1)];
            { static int said; if (!said++) nvlog("newBufferWithBytesNoCopy: managed %lu bytes -> VRAM copy, caller's pages are the shadow", (unsigned long)a1); }
            return b;
        }
        nvlog("newBufferWithBytesNoCopy: managed %lu bytes: VRAM refused - the GPU reads the caller's pages directly", (unsigned long)a1);
        b->_b = b->_shadow; memset(&b->_shadow, 0, sizeof b->_shadow);
        nvmtl_buffer_pin_host_alias(b, a0, (size_t)a1);
        return b;
    }
    if (nvmtl_vk_buffer_import_host(a0, a1, &b->_b) == 0) {
        nvmtl_buffer_pin_host_alias(b, a0, (size_t)a1);
        static int said; if (!said++) nvlog("newBufferWithBytesNoCopy: IMPORTED the caller's pages (%lu bytes at %p) \u2014 zero copy", (unsigned long)a1, a0);
        return b;
    }
    if (nvmtl_vk_buffer_create(a1, 1, &b->_b) || !b->_b.map) {
        nvmtl_alloc_failed("newBufferWithBytesNoCopy");
        nvlog("newBufferWithBytesNoCopy: could neither import nor allocate %lu bytes -> nil (the deallocator is not called)", (unsigned long)a1);
        // Returning nil: no wrapper is returned, so clear the caller callback. Apple's makeBuffer(bytesNoCopy:...)
        // documentation covers deallocation of an existing buffer and nil on failure without an explicit
        // nil-callback guarantee; clearing here is NullArc's ownership policy/inference (from its observed
        // zero-length nil branch above), not a documented Metal nil guarantee.
        b->_hostDealloc = nil;
        return nil;
    }
    nvmtl_buffer_pin_host_alias(b, a0, (size_t)a1);
    memcpy(b->_b.map, b->_hostSyncPtr ? b->_hostSyncPtr : a0, a1);
    b->_hostPtr = a0; b->_hostLen = (size_t)a1;
    { static int said; if (!said++) nvlog("newBufferWithBytesNoCopy: COPIED %lu bytes at %p (import alignment %zu) \u2014 resynced at every submission",
                                          (unsigned long)a1, a0, nvmtl_vk_host_import_align()); }
    return b;
}
- (id)newBufferWithDescriptor:(id)a0 { nvlog("newBufferWithDescriptor: -> nil (not built yet)"); return nil; }
- (id)newBufferWithIOSurface:(IOSurfaceRef)a0 { nvlog("newBufferWithIOSurface: -> nil (not built yet)"); return nil; }
- (id)newIndirectCommandBufferWithDescriptor:(id)a0 maxCount:(NSUInteger)a1 options:(NSUInteger)a2 { nvlog("newIndirectCommandBufferWithDescriptor:maxCount:options: -> nil (not built yet)"); return nil; }
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)a0 { nvlog("newIndirectComputeCommandEncoderWithBuffer: -> nil (not built yet)"); return nil; }
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)a0 { nvlog("newIndirectRenderCommandEncoderWithBuffer: -> nil (not built yet)"); return nil; }
- (id)newMotionEstimationPipelineWithDescriptor:(id)a0 { nvlog("newMotionEstimationPipelineWithDescriptor: -> nil (not built yet)"); return nil; }
- (id)newVisibleFunctionTableWithDescriptor:(id)a0 { nvlog("newVisibleFunctionTableWithDescriptor: -> nil (not built yet)"); return nil; }
- (void)receive:(id)a0 { nvlog("receive: (ignored)"); }
- (void)reserveResourceIndicesForResourceType:(NSUInteger)a0 indices:(NSUInteger *)a1 indexCount:(NSUInteger)a2 { nvlog("reserveResourceIndicesForResourceType:indices:indexCount: (ignored)"); }
- (NSUInteger)resourcePatchingTypeForResourceType:(NSUInteger)a0 { return 0; }
- (void)setMetalAssertionsEnabled:(BOOL)a0 { nvlog("setMetalAssertionsEnabled: (ignored)"); }
- (NSUInteger)singleFPConfig { return 0; }
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)a0 pixelFormat:(NSUInteger)a1 sampleCount:(NSUInteger)a2 { return MTLSizeMake(32, 32, 1); }
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)a0 pixelFormat:(NSUInteger)a1 sampleCount:(NSUInteger)a2 sparsePageSize:(NSInteger)a3 { return MTLSizeMake(32, 32, 1); }
- (MTLSize)tileSizeWithTextureType:(NSUInteger)a0 pixelFormat:(NSUInteger)a1 sampleCount:(NSUInteger)a2 { return MTLSizeMake(32, 32, 1); }
@end
