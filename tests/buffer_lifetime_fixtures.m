/*
 * CPU-only doubles for tests/test_item308_buffer_lifetime.py.
 *
 * The runner extracts the production NVMTLDevice (Contract) -newBufferWithBytesNoCopy:... method, the production
 * -[NVMTLBuffer dealloc], the production nvmtl_buffer_sync_in/out helpers and the production submission-copy
 * selection helpers from the shipped sources and links them against these doubles. No Metal device, Vulkan
 * instance, IOSurface or GPU object is created and no hardware behavior is measured; the host buffers are plain
 * malloc'd pages poisoned/freed by the test deallocator so ASan catches any use after the caller's storage dies.
 *
 * The nvk_buffer / NVMTLBuffer / NVMTLTexture field names and types match the production code touched by the
 * extracted functions. Every mock seam records its calls in order ('I'=sync_in, 'O'=sync_out, 'C'=managed GPU
 * copy, 'R'=buffer retire, 'D'=caller deallocator) so the cases can pin lifetime and order deterministically.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ---- nvk structs used by the extracted production methods ---- */
typedef struct { int unused; } nvk_image;
typedef struct { nvk_image img; } nvmtl_park_t;
typedef struct {
    void *buf; void *mem; void *map; size_t size; size_t alloc; int placed; void *pool; size_t poff;
    int imported; int bar1; size_t moff; int sparse, sysmem; int htype;
} nvk_buffer;
typedef struct nvk_queue nvk_queue;

/* ---- deterministic event log ---- */
static char g_events[128];
static int g_event_n;
static void ev(char c) { if (g_event_n < (int)sizeof(g_events) - 1) { g_events[g_event_n++] = c; g_events[g_event_n] = 0; } }
static void reset_events(void) { g_event_n = 0; g_events[0] = 0; }

/* ---- mock control state ---- */
static int g_import_fail, g_create_fail;
static int g_import_calls, g_create_calls, g_create_host_visible_last, g_retire_calls;
static int g_copy_calls, g_sync_in_notes, g_sync_out_notes, g_modify_calls;
static NSUInteger g_modify_length;
static int g_len_calls, g_len_no_native_during;
static int g_dealloc_calls, g_dealloc_first_byte, g_host_freed;
static void *g_dealloc_ptr;
static size_t g_dealloc_len;
static void *g_last_device_map;

static void reset_mocks(void) {
    g_import_fail = g_create_fail = 0;
    g_import_calls = g_create_calls = g_create_host_visible_last = g_retire_calls = 0;
    g_copy_calls = g_sync_in_notes = g_sync_out_notes = g_modify_calls = 0;
    g_modify_length = 0;
    g_len_calls = g_len_no_native_during = 0;
    g_dealloc_calls = g_dealloc_first_byte = g_host_freed = 0;
    g_dealloc_ptr = NULL;
    g_dealloc_len = 0;
    g_last_device_map = NULL;
    reset_events();
}

/* ---- verbatim log seam ---- */
static void nvlog(const char *fmt, ...) { (void)fmt; }
static void nvmtl_alloc_failed(const char *what) { (void)what; }
static int nvmtl_trace_on(void) { return 0; }
#define nvtrace(...) do { } while (0)
static uint64_t __attribute__((unused)) nvmtl_vk_buffer_address(nvk_buffer *b) { (void)b; return 0; }
static void nvmtl_vk_native_buf_owner_released(void *p) { (void)p; }
static void nvmtl_vk_image_destroy(nvk_image *i) { (void)i; }
static size_t nvmtl_vk_host_import_align(void) { return 16; }

/* perf tokens referenced by the extracted sync helpers */
enum { NVP_SYNCIN = 1, NVP_SYNCOUT = 2 };
static uint64_t nvmtl_perf_clock;
static uint64_t nvmtl_perf_now(void) { return ++nvmtl_perf_clock; }
static void nvmtl_perf_note(int what, uint64_t t0, uint64_t bytes) {
    (void)t0; (void)bytes;
    if (what == NVP_SYNCIN) { g_sync_in_notes++; ev('I'); }
    else if (what == NVP_SYNCOUT) { g_sync_out_notes++; ev('O'); }
}

/* ---- host import / buffer backing seams ---- */
static int nvmtl_vk_buffer_import_host(void *ptr, size_t size, nvk_buffer *out) {
    memset(out, 0, sizeof *out);
    g_import_calls++;
    if (g_import_fail || !ptr || !size) return -1;
    out->buf = (void *)(uintptr_t)0x1A000001u;
    out->mem = (void *)(uintptr_t)0x1B000001u;
    out->map = ptr;
    out->size = size;
    out->alloc = size;
    out->imported = 1;
    out->htype = 1;
    return 0;
}
static int nvmtl_vk_buffer_create(size_t size, int host_visible, nvk_buffer *out) {
    memset(out, 0, sizeof *out);
    g_create_calls++;
    g_create_host_visible_last = host_visible;
    if (g_create_fail) return -1;   /* production zeroes the out struct on failure */
    out->buf = (void *)(uintptr_t)(0xB0000000u + (unsigned)g_create_calls);
    out->size = size;
    out->alloc = size;
    out->htype = 1;
    if (host_visible) {
        const size_t n = size ? size : 1;
        void *m = malloc(n);
        assert(m != NULL);
        memset(m, 0, n);
        out->mem = (void *)(uintptr_t)0x1C000000u;
        out->map = m;
        g_last_device_map = m;
    }
    return 0;
}
/* Mirrors nvmtl_vk_buffer_retire: every retired backing is destroyed or parked and the nvk_buffer is zeroed
 * before dealloc proceeds. Imported caller pages are never freed here (the caller's deallocator owns them). */
static void nvmtl_vk_buffer_retire(nvk_buffer *b) {
    if (!b || !b->buf) return;
    g_retire_calls++;
    ev('R');
    if (b->map && !b->imported) free(b->map);
    memset(b, 0, sizeof *b);
}
static nvk_queue *nvmtl_device_queue(void) { return NULL; }
static int nvmtl_vk_copy_buffer(nvk_queue *q, nvk_buffer *src, size_t srcOff, nvk_buffer *dst, size_t dstOff, size_t size) {
    (void)q;
    g_copy_calls++;
    ev('C');
    if (!src || !dst || !src->map || !dst->map) return -1;
    if (srcOff + size > src->size || dstOff + size > dst->size) return -1;
    memcpy((uint8_t *)dst->map + dstOff, (const uint8_t *)src->map + srcOff, size);
    return 0;
}

/* ---- minimal NVMTL classes carrying the fields of the extracted production code ---- */
@interface NVMTLHeap : NSObject
- (void)nvmtlGiveRange:(NSUInteger)off length:(NSUInteger)len;
- (void)nvmtlReleaseSubAllocation:(NSUInteger)bytes;
@end
@implementation NVMTLHeap
- (void)nvmtlGiveRange:(NSUInteger)off length:(NSUInteger)len { (void)off; (void)len; }
- (void)nvmtlReleaseSubAllocation:(NSUInteger)bytes { (void)bytes; }
@end

@class NVMTLBuffer;
@interface NVMTLTexture : NSObject {
@public
    NSUInteger _usage;
    NVMTLBuffer *_backBuf;
    NVMTLTexture *_parent;
}
@end
@implementation NVMTLTexture @end

@interface NVMTLBuffer : NSObject {
@public
    nvk_buffer _b;
    MTLStorageMode _storage;
    NVMTLHeap *_heap;
    NSUInteger _heapOffset;
    void *_hostPtr;
    size_t _hostLen;
    id _hostDealloc;
    void *_hostBytes;
    size_t _hostBytesLen;
    NVMTLHeap *_subHeap;
    NSUInteger _subCharge;
    BOOL _aliased;
    nvk_buffer _shadow;
    int _syncOut;
    int _zshadow;
    NSUInteger _dirtyLo, _dirtyHi;
    void *_nativeBuf;
    MTLResourceOptions _ropt;
    nvmtl_park_t *_bpk;
    uint32_t _nbpk;
    BOOL _subPlaced;
}
- (void *)contents;
- (void)didModifyRange:(NSRange)r;
@end
@implementation NVMTLBuffer
- (void *)contents {
    if (self->_shadow.map) return self->_shadow.map;
    if (self->_hostPtr) return self->_hostPtr;
    return self->_b.map;
}
- (void)didModifyRange:(NSRange)r {
    g_modify_calls++;
    g_modify_length = r.length;
}
@end

/* Production submission-copy selection reads only these fields of NVMTLSubmissionPart. */
@interface NVMTLSubmissionPart : NSObject {
@public
    NSSet *resources;
    NSArray<NVMTLBuffer *> *copyInputs;
    BOOL copyInputsPrepared, hasHostCopies;
}
@end
@implementation NVMTLSubmissionPart @end

/* The thread-local no-native gate set by the NULL-pointer stand-in path lives at file scope in NVMTLDevice.m. */
static __thread int gNoNativeBuf;

@interface NVMTLDevice : NSObject
@end
@implementation NVMTLDevice @end
@interface NVMTLDevice (TestStandIn)
- (id)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)opt;
@end
@implementation NVMTLDevice (TestStandIn)
- (id)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)opt {
    g_len_calls++;
    g_len_no_native_during = gNoNativeBuf;
    NVMTLBuffer *z = [NVMTLBuffer new];
    z->_storage = (MTLStorageMode)((opt >> MTLResourceStorageModeShift) & 0xF);
    z->_ropt = opt;
    const size_t n = len ? (size_t)len : 1;
    z->_b.buf = (void *)(uintptr_t)0x7FF00001u;
    z->_b.size = len;
    z->_b.alloc = len;
    z->_b.htype = 1;
    z->_b.map = calloc(1, n);
    assert(z->_b.map != NULL);
    g_last_device_map = z->_b.map;
    return z;
}
@end

/* Caller deallocator block used by the cases: records the exact pointer/length and destroys the caller's pages,
 * modeling CoreAnimation/CA::Shmem storage ownership release tied to the no-copy deallocator block. */
static id make_host_deallocator(void) {
    return [^(void *p, NSUInteger l) {
        g_dealloc_calls++;
        g_dealloc_ptr = p;
        g_dealloc_len = (size_t)l;
        g_dealloc_first_byte = p ? (int)*(const uint8_t *)p : -1;
        ev('D');
        if (p) {
            memset(p, 0xDD, (size_t)l);   /* poisoned; ASan flags any later read through the old pointer */
            free(p);
            g_host_freed = 1;
        }
    } copy];
}
