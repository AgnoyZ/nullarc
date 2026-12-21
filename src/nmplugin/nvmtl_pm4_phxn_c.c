/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_pm4_phxn_c.c - Stage 2D: the pure-C PhxNativeABI transport (see nvmtl_pm4_phxn_c.h).
 *
 * Unprivileged: IOServiceOpen(PhxBringup, PHXN_UC_TYPE) and selectors 0..8 need no root and touch no system
 * state beyond this connection's own BOs and submissions. Nothing here is called unless a caller explicitly opens
 * a connection (the opt-in native probe or NVMTLDriver with NVMTL_COMPUTE_BACKEND=native).
 */
#include "nvmtl_pm4_phxn_c.h"
#include "nvmtl_phxn_wait_policy.h"

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The ABI header uses C++ `static_assert`; the C11 spelling is _Static_assert. It only declares types, constants
 * and struct layouts, so this is the one adaptation needed to include it from C. */
#if !defined(__cplusplus)
#undef static_assert
#define static_assert _Static_assert
#endif
#include "../phxbringup/PhxNativeABI.h"

/* The ABI header declares C struct tags without typedefs (it is included from C++ as `phxn_*` directly). Give C
 * the same short names here. */
typedef struct phxn_info phxn_info;
typedef struct phxn_ctx phxn_ctx;
typedef struct phxn_gem_create_in phxn_gem_create_in;
typedef struct phxn_gem_va phxn_gem_va;
typedef struct phxn_cs_in phxn_cs_in;
typedef struct phxn_cs_ib phxn_cs_ib;

#define NVMTL_PHXN_C_MAX_BOS 1024u

typedef struct {
    uint32_t handle;
    uint64_t gpu_va;
    uint64_t size;
    void    *cpu;
    int      live;
    int      high;
    int32_t  next_free;
} nvmtl_phxn_c_slot;

struct nvmtl_phxn_c {
    pthread_mutex_t lock;
    io_connect_t    connection;
    uint32_t        context;
    int             opened;
    uint32_t        abi_version;
    uint32_t        kext_build;
    uint32_t        vmid;
    uint64_t        va_low_first, va_low_last;
    uint64_t        va_high_first, va_high_last;
    uint64_t        low_next, high_next;
    int             have_high;
    nvmtl_phxn_c_slot slots[NVMTL_PHXN_C_MAX_BOS];
    int32_t         free_head;
    uint32_t        live_bos;
};

static void set_err(char *err, size_t err_len, const char *msg)
{
    if (err && err_len) {
        snprintf(err, err_len, "%s", msg ? msg : "");
    }
}

static int phxn_call(io_connect_t c, uint32_t sel, const uint64_t *in, uint32_t in_n,
                     const void *data, size_t data_bytes, uint64_t *out, uint32_t out_n,
                     void *reply, size_t reply_bytes)
{
    uint32_t count = out_n;
    size_t size = reply_bytes;
    const kern_return_t kr = IOConnectCallMethod(c, sel, in, in_n, data, data_bytes,
                                                 out, out_n ? &count : NULL,
                                                 reply, reply_bytes ? &size : NULL);
    if (kr != KERN_SUCCESS) return 0;
    if (out_n && count != out_n) return 0;
    if (reply_bytes && size != reply_bytes) return 0;
    return 1;
}

static uint64_t align_up(uint64_t v, uint64_t a)
{
    if (!a) a = 4096;
    return (v + a - 1u) & ~(a - 1u);
}

/* Free a live slot. Caller holds the lock. */
static int free_slot_locked(nvmtl_phxn_c *c, int32_t idx)
{
    if (!c || idx < 0 || (uint32_t)idx >= NVMTL_PHXN_C_MAX_BOS) return 0;
    nvmtl_phxn_c_slot *s = &c->slots[idx];
    if (!s->live) return 0;
    const uint32_t handle = s->handle;
    if (s->cpu)
        (void)IOConnectUnmapMemory64(c->connection, handle, mach_task_self(), (mach_vm_address_t)s->cpu);
    phxn_gem_va unmap;
    memset(&unmap, 0, sizeof unmap);
    unmap.handle = handle;
    unmap.operation = PHX_AMDGPU_VA_OP_UNMAP;
    unmap.va_address = s->gpu_va;
    unmap.map_size = s->size;
    (void)phxn_call(c->connection, PHXN_SEL_GEMVA, NULL, 0, &unmap, sizeof unmap, NULL, 0, NULL, 0);
    const uint64_t sc[1] = { handle };
    if (!phxn_call(c->connection, PHXN_SEL_BOFREE, sc, 1, NULL, 0, NULL, 0, NULL, 0)) {
        /* The kernel still owns the handle: keep the slot live so close() retries and never frees it twice. */
        s->cpu = NULL;
        return 0;
    }
    s->handle = 0;
    s->gpu_va = 0;
    s->size = 0;
    s->cpu = NULL;
    s->live = 0;
    s->next_free = c->free_head;
    c->free_head = idx;
    if (c->live_bos) c->live_bos--;
    return 1;
}

static int32_t alloc_slot_locked(nvmtl_phxn_c *c)
{
    if (c->free_head < 0) return -1;
    const int32_t idx = c->free_head;
    c->free_head = c->slots[idx].next_free;
    c->slots[idx].next_free = -1;
    return idx;
}

int nvmtl_phxn_c_query_info(nvmtl_phxn_c *c, nvmtl_phxn_c_info *out)
{
    if (!c || !out) return 0;
    phxn_info info;
    memset(&info, 0, sizeof info);
    pthread_mutex_lock(&c->lock);
    if (!c->opened || !c->connection) { pthread_mutex_unlock(&c->lock); return 0; }
    const int ok = phxn_call(c->connection, PHXN_SEL_QUERYINFO, NULL, 0, NULL, 0, NULL, 0, &info,
                             sizeof info);
    if (ok) {
        c->abi_version = info.abi_version;
        c->kext_build = info.kext_build;
        c->vmid = info.vmid;
        c->va_low_first = info.va_low_first;
        c->va_low_last = info.va_low_last;
        c->va_high_first = info.va_high_first;
        c->va_high_last = info.va_high_last;
        if (info.va_high_first && info.va_high_last > info.va_high_first) {
            if (!c->high_next || c->high_next < info.va_high_first)
                c->high_next = align_up(info.va_high_first, 0x10000ull);
            c->have_high = 1;
        }
        out->va_low_first = info.va_low_first;
        out->va_low_last = info.va_low_last;
        out->va_high_first = info.va_high_first;
        out->va_high_last = info.va_high_last;
        out->abi_version = info.abi_version;
        out->kext_build = info.kext_build;
        out->vmid = info.vmid;
        out->max_bos = info.max_bos;
        out->vram_vis_total = info.vram_vis_total;
        out->gtt_cap = info.gtt_cap;
    }
    pthread_mutex_unlock(&c->lock);
    return ok;
}

int nvmtl_phxn_c_enable_high_window(nvmtl_phxn_c *c)
{
    if (!c) return 0;
    nvmtl_phxn_c_info info;
    if (!nvmtl_phxn_c_query_info(c, &info)) return 0;
    if (!info.va_high_first || info.va_high_last <= info.va_high_first) return 0;
    pthread_mutex_lock(&c->lock);
    c->have_high = 1;
    if (!c->high_next || c->high_next < info.va_high_first)
        c->high_next = align_up(info.va_high_first, 0x10000ull);
    const int ok = c->high_next <= info.va_high_last;
    pthread_mutex_unlock(&c->lock);
    return ok;
}

int nvmtl_phxn_c_open(nvmtl_phxn_c **out, char *err, size_t err_len)
{
    if (!out) return 0;
    *out = NULL;
    set_err(err, err_len, "");
    nvmtl_phxn_c *c = (nvmtl_phxn_c *)calloc(1, sizeof *c);
    if (!c) { set_err(err, err_len, "out of memory"); return 0; }
    if (pthread_mutex_init(&c->lock, NULL) != 0) { free(c); set_err(err, err_len, "mutex init failed"); return 0; }
    c->connection = IO_OBJECT_NULL;
    for (uint32_t i = 0; i < NVMTL_PHXN_C_MAX_BOS; i++) {
        c->slots[i].next_free = (i + 1u < NVMTL_PHXN_C_MAX_BOS) ? (int32_t)(i + 1u) : -1;
    }
    c->free_head = 0;

    static const char *const kServices[] = { "NMXAccel", "PhxBringup" };
    int found_any = 0;
    for (size_t i = 0; i < sizeof(kServices) / sizeof(kServices[0]); i++) {
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kServices[i]));
        if (!svc) continue;
        found_any = 1;
        const kern_return_t kr = IOServiceOpen(svc, mach_task_self(), PHXN_UC_TYPE, &c->connection);
        IOObjectRelease(svc);
        if (kr == KERN_SUCCESS && c->connection != IO_OBJECT_NULL) break;
        c->connection = IO_OBJECT_NULL;
        if (i == 0) {
            // NMXAccel exists but refused the open (e.g. kIOReturnNotPermitted inside a sandboxed
            // VTDecoderXPCService / WebKit.GPU): fail closed instead of poking PhxBringup directly
            // and triggering an iokit-open-user-client IOAccelPhxNativeClient denial.
            set_err(err, err_len, kr == kIOReturnNotPermitted
                                      ? "IOServiceOpen(NMXAccel) not permitted"
                                      : "IOServiceOpen(NMXAccel) failed");
            goto fail;
        }
    }
    if (!found_any) { set_err(err, err_len, "NMXAccel/PhxBringup service not found"); goto fail; }
    if (c->connection == IO_OBJECT_NULL) {
        set_err(err, err_len, "IOServiceOpen(NMXAccel/PhxBringup) failed");
        goto fail;
    }

    const uint64_t hi[2] = { PHXN_ABI_VERSION, PHXN_HELLO_F_MINOR };
    uint64_t hello[4] = { 0, 0, 0, 0 };
    if (!phxn_call(c->connection, PHXN_SEL_HELLO, hi, 2, NULL, 0, hello, 4, NULL, 0)) {
        set_err(err, err_len, "PHXN_SEL_HELLO failed");
        goto fail;
    }
    if (hello[0] != (PHXN_ABI_VERSION | ((uint64_t)PHXN_ABI_MINOR << 16)) ||
        hello[2] != PHXN_MAX_IBS || hello[3] != PHXN_VMID) {
        set_err(err, err_len, "PhxBringup ABI mismatch (expected 1.12, max_ibs 64, vmid 8)");
        goto fail;
    }

    phxn_info info;
    memset(&info, 0, sizeof info);
    if (!phxn_call(c->connection, PHXN_SEL_QUERYINFO, NULL, 0, NULL, 0, NULL, 0, &info, sizeof info)) {
        set_err(err, err_len, "PHXN_SEL_QUERYINFO failed");
        goto fail;
    }
    c->abi_version = info.abi_version;
    c->kext_build = info.kext_build;
    c->vmid = info.vmid;
    c->va_low_first = info.va_low_first;
    c->va_low_last = info.va_low_last;
    c->va_high_first = info.va_high_first;
    c->va_high_last = info.va_high_last;
    if (info.va_high_first && info.va_high_last > info.va_high_first) {
        c->high_next = align_up(info.va_high_first, 0x10000ull);
        c->have_high = 1;
    }
    c->low_next = align_up(info.va_low_first, 0x10000ull);

    phxn_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.op = PHX_AMDGPU_CTX_OP_ALLOC_CTX;
    phxn_ctx ctx_out;
    memset(&ctx_out, 0, sizeof ctx_out);
    if (!phxn_call(c->connection, PHXN_SEL_CTX, NULL, 0, &ctx, sizeof ctx, NULL, 0, &ctx_out, sizeof ctx_out)) {
        set_err(err, err_len, "PHXN_SEL_CTX(ALLOC_CTX) failed");
        goto fail;
    }
    if (!ctx_out.op || ctx_out.op > PHXN_MAX_CTX) {
        set_err(err, err_len, "PHXN_SEL_CTX returned an invalid context id");
        goto fail;
    }
    c->context = ctx_out.op;
    c->opened = 1;
    *out = c;
    return 1;

fail:
    if (c->connection != IO_OBJECT_NULL) { IOServiceClose(c->connection); c->connection = IO_OBJECT_NULL; }
    pthread_mutex_destroy(&c->lock);
    free(c);
    return 0;
}

void nvmtl_phxn_c_close(nvmtl_phxn_c *c)
{
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    if (c->connection != IO_OBJECT_NULL) {
        /* Free anything the caller did not. Iterate while entries are live so a failed free is retried once. */
        for (uint32_t pass = 0; pass < 2; pass++) {
            for (uint32_t i = 0; i < NVMTL_PHXN_C_MAX_BOS; i++) {
                if (c->slots[i].live) (void)free_slot_locked(c, (int32_t)i);
            }
        }
        IOServiceClose(c->connection);
        c->connection = IO_OBJECT_NULL;
    }
    c->opened = 0;
    c->context = 0;
    pthread_mutex_unlock(&c->lock);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

int nvmtl_phxn_c_bo_alloc(nvmtl_phxn_c *c, uint64_t size, uint32_t align, uint32_t domain, int high,
                          uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    if (!c || !handle || !gpu_va || !out_size || !size) return 0;
    const uint64_t alignment = align ? align : 4096u;
    if (alignment & (alignment - 1u)) return 0;

    pthread_mutex_lock(&c->lock);
    if (!c->opened || !c->connection) { pthread_mutex_unlock(&c->lock); return 0; }
    if (high && !c->have_high) { pthread_mutex_unlock(&c->lock); return 0; }

    const phxn_gem_create_in create = {
        size, alignment, domain ? domain : PHX_AMDGPU_GEM_DOMAIN_GTT,
        PHX_AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED
    };
    uint64_t bo[4] = { 0, 0, 0, 0 };
    if (!phxn_call(c->connection, PHXN_SEL_BOCREATE, NULL, 0, &create, sizeof create, bo, 4, NULL, 0)) {
        pthread_mutex_unlock(&c->lock);
        return 0;
    }
    if (!bo[0] || bo[0] >= PHXN_MAX_BOS || !bo[1]) {
        pthread_mutex_unlock(&c->lock);
        return 0;
    }

    /* Place the BO inside the kernel-reported window. A bump cursor with 64 KiB steps keeps every allocation
     * clear of the previous one (the live probe's low-window layout); frees leave holes, which is fine for a
     * bounded client. The address always comes from QUERYINFO, never from a constant. */
    uint64_t va = 0;
    if (high) {
        if (!c->high_next) { (void)phxn_call(c->connection, PHXN_SEL_BOFREE, (uint64_t[1]){ bo[0] }, 1, NULL, 0, NULL, 0, NULL, 0); pthread_mutex_unlock(&c->lock); return 0; }
        va = align_up(c->high_next, alignment < 0x10000u ? 0x10000u : alignment);
        if (va + bo[1] - 1u < va || va + bo[1] - 1u > c->va_high_last) {
            (void)phxn_call(c->connection, PHXN_SEL_BOFREE, (uint64_t[1]){ bo[0] }, 1, NULL, 0, NULL, 0, NULL, 0);
            pthread_mutex_unlock(&c->lock);
            return 0;
        }
        c->high_next = align_up(va + bo[1], 0x10000u);
    } else {
        va = align_up(c->low_next, alignment < 0x10000u ? 0x10000u : alignment);
        if (va + bo[1] - 1u < va || va + bo[1] - 1u > c->va_low_last) {
            (void)phxn_call(c->connection, PHXN_SEL_BOFREE, (uint64_t[1]){ bo[0] }, 1, NULL, 0, NULL, 0, NULL, 0);
            pthread_mutex_unlock(&c->lock);
            return 0;
        }
        c->low_next = align_up(va + bo[1], 0x10000u);
    }

    mach_vm_address_t cpu = 0;
    mach_vm_size_t cpu_bytes = 0;
    if (IOConnectMapMemory64(c->connection, (uint32_t)bo[0], mach_task_self(), &cpu, &cpu_bytes,
                             kIOMapAnywhere) != KERN_SUCCESS) {
        (void)phxn_call(c->connection, PHXN_SEL_BOFREE, (uint64_t[1]){ bo[0] }, 1, NULL, 0, NULL, 0, NULL, 0);
        pthread_mutex_unlock(&c->lock);
        return 0;
    }
    if (!cpu || (cpu & 4095u)) {
        (void)IOConnectUnmapMemory64(c->connection, (uint32_t)bo[0], mach_task_self(), cpu);
        (void)phxn_call(c->connection, PHXN_SEL_BOFREE, (uint64_t[1]){ bo[0] }, 1, NULL, 0, NULL, 0, NULL, 0);
        pthread_mutex_unlock(&c->lock);
        return 0;
    }

    phxn_gem_va map;
    memset(&map, 0, sizeof map);
    map.handle = (uint32_t)bo[0];
    map.operation = PHX_AMDGPU_VA_OP_MAP;
    map.flags = PHX_AMDGPU_VM_PAGE_READABLE | PHX_AMDGPU_VM_PAGE_WRITEABLE | PHX_AMDGPU_VM_PAGE_EXECUTABLE;
    map.va_address = va;
    map.map_size = bo[1];
    if (!phxn_call(c->connection, PHXN_SEL_GEMVA, NULL, 0, &map, sizeof map, NULL, 0, NULL, 0)) {
        (void)IOConnectUnmapMemory64(c->connection, (uint32_t)bo[0], mach_task_self(), cpu);
        (void)phxn_call(c->connection, PHXN_SEL_BOFREE, (uint64_t[1]){ bo[0] }, 1, NULL, 0, NULL, 0, NULL, 0);
        pthread_mutex_unlock(&c->lock);
        return 0;
    }

    const int32_t slot = alloc_slot_locked(c);
    if (slot < 0) {
        phxn_gem_va unmap;
        memset(&unmap, 0, sizeof unmap);
        unmap.handle = (uint32_t)bo[0];
        unmap.operation = PHX_AMDGPU_VA_OP_UNMAP;
        unmap.va_address = va;
        unmap.map_size = bo[1];
        (void)phxn_call(c->connection, PHXN_SEL_GEMVA, NULL, 0, &unmap, sizeof unmap, NULL, 0, NULL, 0);
        (void)IOConnectUnmapMemory64(c->connection, (uint32_t)bo[0], mach_task_self(), cpu);
        (void)phxn_call(c->connection, PHXN_SEL_BOFREE, (uint64_t[1]){ bo[0] }, 1, NULL, 0, NULL, 0, NULL, 0);
        pthread_mutex_unlock(&c->lock);
        return 0;
    }
    nvmtl_phxn_c_slot *s = &c->slots[slot];
    s->handle = (uint32_t)bo[0];
    s->gpu_va = va;
    s->size = bo[1];
    s->cpu = (void *)cpu;
    s->live = 1;
    s->high = high ? 1 : 0;
    c->live_bos++;

    *handle = s->handle;
    *gpu_va = va;
    *out_size = bo[1];
    pthread_mutex_unlock(&c->lock);
    return 1;
}

int nvmtl_phxn_c_bo_free(nvmtl_phxn_c *c, uint32_t handle)
{
    if (!c || !handle) return 0;
    pthread_mutex_lock(&c->lock);
    if (!c->opened || !c->connection) { pthread_mutex_unlock(&c->lock); return 0; }
    int32_t found = -1;
    for (uint32_t i = 0; i < NVMTL_PHXN_C_MAX_BOS; i++) {
        if (c->slots[i].live && c->slots[i].handle == handle) { found = (int32_t)i; break; }
    }
    const int ok = found >= 0 ? free_slot_locked(c, found) : 0;
    pthread_mutex_unlock(&c->lock);
    return ok;
}

void *nvmtl_phxn_c_bo_cpu_map(nvmtl_phxn_c *c, uint32_t handle)
{
    if (!c || !handle) return NULL;
    pthread_mutex_lock(&c->lock);
    void *cpu = NULL;
    for (uint32_t i = 0; i < NVMTL_PHXN_C_MAX_BOS; i++) {
        if (c->slots[i].live && c->slots[i].handle == handle) { cpu = c->slots[i].cpu; break; }
    }
    pthread_mutex_unlock(&c->lock);
    return cpu;
}

int nvmtl_phxn_c_bo_live_count(nvmtl_phxn_c *c)
{
    if (!c) return -1;
    pthread_mutex_lock(&c->lock);
    const int n = (int)c->live_bos;
    pthread_mutex_unlock(&c->lock);
    return n;
}

int nvmtl_phxn_c_ctx_id(nvmtl_phxn_c *c, uint32_t *ctx_id)
{
    if (!c || !ctx_id) return 0;
    pthread_mutex_lock(&c->lock);
    const int ok = c->opened && c->context != 0;
    if (ok) *ctx_id = c->context;
    pthread_mutex_unlock(&c->lock);
    return ok;
}

uint64_t nvmtl_phxn_c_connection(nvmtl_phxn_c *c)
{
    if (!c) return 0ull;
    pthread_mutex_lock(&c->lock);
    const uint64_t conn = (c->opened && c->connection != IO_OBJECT_NULL) ? (uint64_t)c->connection : 0ull;
    pthread_mutex_unlock(&c->lock);
    return conn;
}

int nvmtl_phxn_c_submit(nvmtl_phxn_c *c, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                        nvmtl_pm4_ip_type ip, uint64_t *seqno)
{
    if (!c || !seqno || !ib_dwords || (ib_gpu_va & 3u)) return 0;
    pthread_mutex_lock(&c->lock);
    if (!c->opened || !c->connection || ctx_id != c->context) { pthread_mutex_unlock(&c->lock); return 0; }

    struct Request { phxn_cs_in header; phxn_cs_ib ib; } req;
    memset(&req, 0, sizeof req);
    req.header.abi = PHXN_ABI_VERSION;
    req.header.ctx_id = ctx_id;
    req.header.num_ibs = 1;
    req.header.flags = 0;
    req.ib.va_start = ib_gpu_va;
    req.ib.ib_bytes = ib_dwords * 4u;
    req.ib.ip_type = (uint32_t)ip;

    uint64_t seq = 0;
    const int ok = phxn_call(c->connection, PHXN_SEL_SUBMIT, NULL, 0, &req, sizeof req, &seq, 1, NULL, 0);
    pthread_mutex_unlock(&c->lock);
    if (!ok || !seq || seq == PHXN_SEQ_LAST) return 0;
    *seqno = seq;
    return 1;
}

int nvmtl_phxn_c_wait_seq(nvmtl_phxn_c *c, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    if (!c || !retired) return 0;
    *retired = 0;
    pthread_mutex_lock(&c->lock);
    if (!c->opened || !c->connection) { pthread_mutex_unlock(&c->lock); return 0; }
    const io_connect_t conn = c->connection;
    pthread_mutex_unlock(&c->lock);

    /* The kernel caps the timeout itself; a zero timeout is the non-blocking query path. The call is made
     * WITHOUT the state lock so a retirement wait never blocks a concurrent submit or BO allocation. */
    const uint64_t in[3] = { seqno, nvmtl_phxn_wait_timeout_ns(timeout_ns), 0 };
    uint64_t out[3] = { 0, 0, 0 };
    if (!phxn_call(conn, PHXN_SEL_WAITSEQ, in, 3, NULL, 0, out, 3, NULL, 0)) return 0;
    /* out[0] = busy (1 = not retired), out[1] = retired sequence, out[2] = latest emitted (not the target). */
    *retired = (out[0] == 0 && out[1] >= seqno) ? 1 : 0;
    return 1;
}

int nvmtl_phxn_c_poll_seq(nvmtl_phxn_c *c, uint64_t seqno, int *retired)
{
    return nvmtl_phxn_c_wait_seq(c, seqno, 0, retired);
}

/* ---- nvmtl_pm4_transport vtable adapters ------------------------------------------------------------------------ */

static int phxn_c_bo_alloc_cb(void *ctx, uint64_t size, uint32_t align, uint32_t domain,
                              uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    return nvmtl_phxn_c_bo_alloc((nvmtl_phxn_c *)ctx, size, align, domain, 0, handle, gpu_va, out_size);
}

static int phxn_c_bo_free_cb(void *ctx, uint32_t handle)
{
    return nvmtl_phxn_c_bo_free((nvmtl_phxn_c *)ctx, handle);
}

static int phxn_c_ctx_create_cb(void *ctx, uint32_t *ctx_id)
{
    return nvmtl_phxn_c_ctx_id((nvmtl_phxn_c *)ctx, ctx_id);
}

static int phxn_c_submit_cb(void *ctx, uint32_t ctx_id, uint64_t ib_gpu_va, uint32_t ib_dwords,
                            nvmtl_pm4_ip_type ip, uint64_t *seqno)
{
    return nvmtl_phxn_c_submit((nvmtl_phxn_c *)ctx, ctx_id, ib_gpu_va, ib_dwords, ip, seqno);
}

static int phxn_c_wait_seq_cb(void *ctx, uint64_t seqno, uint64_t timeout_ns, int *retired)
{
    return nvmtl_phxn_c_wait_seq((nvmtl_phxn_c *)ctx, seqno, timeout_ns, retired);
}

int nvmtl_phxn_c_transport_ops(nvmtl_phxn_c *c, nvmtl_pm4_transport *out)
{
    if (!c || !out) return 0;
    memset(out, 0, sizeof *out);
    out->bo_alloc = phxn_c_bo_alloc_cb;
    out->bo_free = phxn_c_bo_free_cb;
    out->ctx_create = phxn_c_ctx_create_cb;
    out->submit_ib = phxn_c_submit_cb;
    out->wait_seq = phxn_c_wait_seq_cb;
    out->ctx = c;
    return 1;
}

int nvmtl_phxn_c_alloc_window_cb(void *ctx, uint64_t size, uint32_t align, uint32_t domain, int high,
                                 uint32_t *handle, uint64_t *gpu_va, uint64_t *out_size)
{
    return nvmtl_phxn_c_bo_alloc((nvmtl_phxn_c *)ctx, size, align, domain, high, handle, gpu_va, out_size);
}

void *nvmtl_phxn_c_map_cb(void *ctx, uint32_t handle)
{
    return nvmtl_phxn_c_bo_cpu_map((nvmtl_phxn_c *)ctx, handle);
}
