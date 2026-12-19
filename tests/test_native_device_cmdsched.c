/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * test_native_device_cmdsched.c - Offline synthetic ASan + UBSan test suite for Item 186 (P8-1):
 * standalone native Metal device/GPUVM layer and GFX+Compute command scheduler.
 *
 * Strictly synthetic MIT-style fixtures (freshly authored PM4 dwords, fake
 * surface IDs and in-memory mock transport state; no real shader/firmware
 * binaries, no Apple dumps). Zero live GPU, zero IOKit, zero Vulkan/RADV
 * dependency; no filesystem, network or live system access.
 */
#include "nvmtl_native_device.h"
#include "nvmtl_native_cmdsched.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define PM4_TYPE3_HDR(op, payload_dwords) \
    ((3u << 30) | (((uint32_t)(op) & 0xFFu) << 8) | ((((uint32_t)(payload_dwords) - 1u) & 0x3FFFu) << 16))

#define CB_LOG_CAP 3000

typedef struct {
    int count;
    nvmtl_native_queue_kind queue[CB_LOG_CAP];
    uint64_t seq[CB_LOG_CAP];
    nvmtl_native_status status[CB_LOG_CAP];
    int order_errors;
    uint64_t last_seq[NVMTL_NATIVE_QUEUE_COUNT];
} cb_log;

static cb_log g_log;

static void reset_log(void)
{
    memset(&g_log, 0, sizeof(g_log));
}

static void test_cb(void *user_ctx, nvmtl_native_queue_kind queue_kind, uint64_t submit_seq,
                    nvmtl_native_status status)
{
    cb_log *log = (cb_log *)user_ctx;
    if (!log) return;
    if (log->count < CB_LOG_CAP) {
        int i = log->count;
        log->queue[i] = queue_kind;
        log->seq[i] = submit_seq;
        log->status[i] = status;
        log->count++;
    }
    if ((unsigned)queue_kind < (unsigned)NVMTL_NATIVE_QUEUE_COUNT) {
        if (submit_seq != log->last_seq[queue_kind] + 1ull) log->order_errors++;
        log->last_seq[queue_kind] = submit_seq;
    }
}

static uint32_t fill_nop_ib(uint32_t *out, uint32_t payload_dwords, uint32_t seed)
{
    out[0] = PM4_TYPE3_HDR(0x10u, payload_dwords);
    for (uint32_t i = 0u; i < payload_dwords; i++) out[1u + i] = seed + i;
    return 1u + payload_dwords;
}

static nvmtl_native_cmdsched *make_sched(nvmtl_native_mock_transport *m, nvmtl_native_device **out_dev,
                                         uint32_t slots, uint32_t max_ib, uint32_t max_pinned,
                                         uint32_t depth, uint32_t threshold)
{
    nvmtl_native_mock_init(m);
    nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(m);
    nvmtl_native_device_config dcfg;
    nvmtl_native_device_config_init(&dcfg, ops);
    nvmtl_native_device *dev = NULL;
    nvmtl_native_status rc = nvmtl_native_device_create(&dcfg, &dev);
    CHECK(rc == NVMTL_NATIVE_OK);
    CHECK(dev != NULL);
    if (!dev) return NULL;

    nvmtl_native_cmdsched_config scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.device = dev;
    scfg.ring_slot_count = slots;
    scfg.max_ib_dwords = max_ib;
    scfg.max_pinned_bos = max_pinned;
    scfg.retire_depth = depth;
    scfg.hang_timeout_threshold = threshold;
    nvmtl_native_cmdsched *sched = NULL;
    rc = nvmtl_native_cmdsched_create(&scfg, &sched);
    CHECK(rc == NVMTL_NATIVE_OK);
    CHECK(sched != NULL);
    *out_dev = dev;
    return sched;
}

/* ---- Test 1: capability validation and invalid vtable rejection ------------------------------------------------ */

static void test_device_caps_and_invalid_vtable(void)
{
    nvmtl_native_mock_transport m;
    nvmtl_native_mock_init(&m);
    nvmtl_native_transport_ops good_ops = nvmtl_native_mock_ops(&m);

    nvmtl_native_device *dev = NULL;
    CHECK(nvmtl_native_device_create(NULL, &dev) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(dev == NULL);
    CHECK(nvmtl_native_device_create(NULL, NULL) == NVMTL_NATIVE_ERR_INVALID);

    nvmtl_native_device_config cfg;
    nvmtl_native_device_config_init(&cfg, good_ops);
    cfg.flags = 1u;
    CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(dev == NULL);

    /* Every required vtable callback must be present; missing any one fails closed. */
    for (int which = 0; which < 8; which++) {
        nvmtl_native_transport_ops ops = good_ops;
        switch (which) {
        case 0: ops.bo_alloc = NULL; break;
        case 1: ops.bo_free = NULL; break;
        case 2: ops.bo_import_iosurface = NULL; break;
        case 3: ops.submit_ib = NULL; break;
        case 4: ops.query_fence = NULL; break;
        case 5: ops.wait_fence = NULL; break;
        case 6: ops.query_device_caps = NULL; break;
        default: ops.reset_or_quarantine = NULL; break;
        }
        nvmtl_native_device_config badcfg;
        nvmtl_native_device_config_init(&badcfg, ops);
        CHECK(nvmtl_native_device_create(&badcfg, &dev) != NVMTL_NATIVE_OK);
        CHECK(dev == NULL);
    }
    {
        nvmtl_native_device_config_init(&cfg, good_ops);
        cfg.transport.ctx = NULL;
        CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_ERR_INVALID);
    }

    /* Capability query failure returns transport error. */
    m.fail_caps = 1;
    nvmtl_native_device_config_init(&cfg, good_ops);
    CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_ERR_TRANSPORT);
    CHECK(dev == NULL);
    m.fail_caps = 0;

    /* Fail-closed caps validation. */
    struct { int field; uint64_t value; } bad_caps[] = {
        { 0, 12u },  /* gfx_ip_major */
        { 1, 1u },   /* gfx_ip_rev */
        { 2, 0u },   /* cu_count */
        { 2, 257u },
        { 3, 0u },   /* supports_wave32 */
        { 4, 2u },   /* supports_wave64 */
        { 5, 0u },   /* max_waves_per_cu */
        { 6, 3000u },/* page_size */
        { 7, 0u },   /* max_ib_dwords */
        { 8, 0u },   /* max_bos */
        { 9, 1u },   /* vram_visible > vram */
        { 10, 1ull << 47 }, /* va_low_last crossing */
        { 11, 0ull }, /* max_bo > 64 GiB */
    };
    for (size_t i = 0; i < sizeof(bad_caps) / sizeof(bad_caps[0]); i++) {
        nvmtl_native_mock_init(&m);
        nvmtl_native_device_caps *c = &m.caps;
        switch (bad_caps[i].field) {
        case 0: c->gfx_ip_major = (uint32_t)bad_caps[i].value; break;
        case 1: c->gfx_ip_rev = (uint32_t)bad_caps[i].value; break;
        case 2: c->cu_count = (uint32_t)bad_caps[i].value; break;
        case 3: c->supports_wave32 = (uint32_t)bad_caps[i].value; break;
        case 4: c->supports_wave64 = (uint32_t)bad_caps[i].value; break;
        case 5: c->max_waves_per_cu = (uint32_t)bad_caps[i].value; break;
        case 6: c->page_size_bytes = (uint32_t)bad_caps[i].value; break;
        case 7: c->max_ib_dwords = (uint32_t)bad_caps[i].value; break;
        case 8: c->max_bos = (uint32_t)bad_caps[i].value; break;
        case 9: c->vram_visible_bytes = c->vram_bytes + 1ull; break;
        case 10: c->va_low_last = bad_caps[i].value; break;
        default: c->max_bo_bytes = NVMTL_NATIVE_MAX_BO_BYTES + 4096ull; break;
        }
        nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&m);
        nvmtl_native_device_config_init(&cfg, ops);
        dev = NULL;
        CHECK(nvmtl_native_device_create(&cfg, &dev) != NVMTL_NATIVE_OK);
        CHECK(dev == NULL);
    }
    /* All-zero budgets rejected. */
    nvmtl_native_mock_init(&m);
    m.caps.vram_bytes = 0;
    m.caps.vram_visible_bytes = 0;
    m.caps.gtt_bytes = 0;
    m.caps.wired_budget_bytes = 0;
    {
        nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&m);
        nvmtl_native_device_config_init(&cfg, ops);
        CHECK(nvmtl_native_device_create(&cfg, &dev) != NVMTL_NATIVE_OK);
    }

    /* Config limit violations. */
    nvmtl_native_mock_init(&m);
    {
        nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&m);
        nvmtl_native_device_config_init(&cfg, ops);
        cfg.max_bos = m.caps.max_bos + 1u;
        CHECK(nvmtl_native_device_create(&cfg, &dev) != NVMTL_NATIVE_OK);
        nvmtl_native_device_config_init(&cfg, ops);
        cfg.max_ib_dwords = m.caps.max_ib_dwords + 1u;
        CHECK(nvmtl_native_device_create(&cfg, &dev) != NVMTL_NATIVE_OK);
    }

    /* Default device creation, caps snapshot, and budget/IB/BO overrides. */
    nvmtl_native_mock_init(&m);
    {
        nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&m);
        nvmtl_native_device_config_init(&cfg, ops);
        CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_OK);
        CHECK(dev != NULL);
        nvmtl_native_device_caps caps;
        CHECK(nvmtl_native_device_query_caps(dev, &caps) == NVMTL_NATIVE_OK);
        CHECK(caps.gfx_ip_major == 11u && caps.gfx_ip_minor == 0u && caps.gfx_ip_rev == 3u);
        CHECK(caps.cu_count == 12u);
        CHECK(caps.supports_wave32 == 1u && caps.supports_wave64 == 1u);
        CHECK(caps.vram_bytes == (4ull << 30));
        CHECK(caps.vram_visible_bytes == (4032ull << 20));
        CHECK(caps.gtt_bytes == (8ull << 30));
        CHECK(caps.wired_budget_bytes == (2ull << 30));
        CHECK(caps.max_ib_dwords == 131072u);
        CHECK(caps.max_ibs_per_submit == 64u);
        CHECK(caps.max_ring_dwords == (1u << 20));
        CHECK(caps.max_doorbell_slots == 16u);
        CHECK(caps.max_fence_slots == 16u);
        CHECK(caps.max_bos == NVMTL_NATIVE_MOCK_MAX_BOS);
        CHECK(caps.page_size_bytes == 4096u);
        CHECK(caps.ring_alignment_bytes == 256u);
        CHECK(caps.tiled_alignment_bytes == 65536u);
        CHECK(caps.va_low_first == 0x10000ull);
        CHECK(caps.va_high_first == NVMTL_NATIVE_VA_HIGH_BASE);
        CHECK(nvmtl_native_device_query_caps(dev, NULL) == NVMTL_NATIVE_ERR_INVALID);
        nvmtl_native_device_destroy(dev);
        dev = NULL;
    }
    nvmtl_native_mock_init(&m);
    {
        nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&m);
        nvmtl_native_device_config_init(&cfg, ops);
        cfg.wired_budget_bytes = 65536ull;
        cfg.max_ib_dwords = 32u;
        cfg.max_bos = 8u;
        CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_OK);
        nvmtl_native_device_caps caps;
        CHECK(nvmtl_native_device_query_caps(dev, &caps) == NVMTL_NATIVE_OK);
        CHECK(caps.wired_budget_bytes == 65536ull);
        CHECK(caps.max_ib_dwords == 32u);
        CHECK(caps.max_bos == 8u);
        /* Over-budget config clamps to hardware cap (overflow-safe). */
        nvmtl_native_device_destroy(dev);
        dev = NULL;
        nvmtl_native_device_config_init(&cfg, ops);
        cfg.wired_budget_bytes = UINT64_MAX;
        CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_OK);
        CHECK(nvmtl_native_device_query_caps(dev, &caps) == NVMTL_NATIVE_OK);
        CHECK(caps.wired_budget_bytes == (2ull << 30));
        nvmtl_native_device_destroy(dev);
        dev = NULL;
    }

    /* Device destroy frees every live BO (including pinned/deferred ones). */
    nvmtl_native_mock_init(&m);
    {
        nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&m);
        nvmtl_native_device_config_init(&cfg, ops);
        CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_OK);
        uint64_t h1 = 0, h2 = 0, h3 = 0;
        CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, NVMTL_NATIVE_BO_CPU_MAPPED, &h1, NULL) == NVMTL_NATIVE_OK);
        CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &h2, NULL) == NVMTL_NATIVE_OK);
        CHECK(nvmtl_native_device_bo_import_iosurface(dev, 77, 8192, 0, 0, &h3, NULL) == NVMTL_NATIVE_OK);
        CHECK(nvmtl_native_device_bo_pin(dev, h2) == NVMTL_NATIVE_OK);
        CHECK(nvmtl_native_device_bo_unref(dev, h2) == NVMTL_NATIVE_OK); /* deferred free due to pin */
        CHECK(m.live_bos == 3u);
        CHECK(nvmtl_native_device_bo_unref(dev, h1) == NVMTL_NATIVE_OK);
        CHECK(m.live_bos == 2u);
        nvmtl_native_device_destroy(dev);
        dev = NULL;
        CHECK(m.live_bos == 0u);
        CHECK(m.total_bo_allocs == 2u);
        CHECK(m.total_imports == 1u);
        CHECK(m.total_bo_frees == 3u);
    }
    nvmtl_native_mock_cleanup(&m);
}

/* ---- Test 2: PhxBringup ('N48N') descriptor alignment --------------------------------------------------------- */

static nvmtl_phxn_info make_valid_phxn_info(void)
{
    nvmtl_phxn_info info;
    memset(&info, 0, sizeof(info));
    info.abi_version = 1u;
    info.kext_build = 36u;
    info.vmid = 8u;
    info.max_ibs = 64u;
    info.ring_size_dw = 1u << 18;
    info.vram_vis_total = 4032ull << 20;
    info.vram_hi_total = 4ull << 30;
    info.gtt_cap = 2ull << 30;
    info.max_bos = 4096u;
    info.fence_slots = 16u;
    info.va_low_first = 0x10000ull;
    info.va_low_last = NVMTL_NATIVE_VA_LOW_LIMIT - 1ull;
    info.va_high_first = NVMTL_NATIVE_VA_HIGH_BASE;
    info.va_high_last = 0xFFFFFFFFFFFFF000ull;
    return info;
}

static void test_phxbringup_descriptor(void)
{
    CHECK(sizeof(nvmtl_phxn_gem_create_in) == 32u);
    CHECK(sizeof(nvmtl_phxn_gem_va) == 64u);
    CHECK(sizeof(nvmtl_phxn_ctx) == 16u);
    CHECK(sizeof(nvmtl_phxn_cs_ib) == 32u);
    CHECK(sizeof(nvmtl_phxn_cs_in) == 32u);
    CHECK(sizeof(nvmtl_phxn_info) == 192u);

    nvmtl_phxn_info info = make_valid_phxn_info();
    nvmtl_phxbringup_transport_desc desc;
    CHECK(nvmtl_phxbringup_desc_from_info(&desc, &info, 12u, 1u, 1u) == NVMTL_NATIVE_OK);
    CHECK(desc.uc_type == NVMTL_PHXN_UC_TYPE);
    CHECK(desc.abi_version == 1u && desc.abi_minor == 12u && desc.kext_build == 36u && desc.vmid == 8u);
    CHECK(desc.cu_count == 12u && desc.supports_wave32 == 1u && desc.supports_wave64 == 1u);
    CHECK(desc.max_ib_dwords == (1u << 18));
    CHECK(desc.max_bos == 4096u && desc.fence_slots == 16u);
    CHECK(desc.ring_size_dwords == (1u << 18));
    CHECK(desc.max_doorbell_slots == 16u);
    CHECK(desc.vram_bytes == (4ull << 30));
    CHECK(desc.vram_visible_bytes == (4032ull << 20));
    CHECK(desc.gtt_bytes == (2ull << 30));
    CHECK(desc.wired_budget_bytes == (2ull << 30));
    CHECK(desc.ops.bo_alloc == NULL && desc.ops.bo_free == NULL && desc.ops.submit_ib == NULL);

    nvmtl_native_device_caps caps;
    CHECK(nvmtl_phxbringup_desc_to_caps(&desc, &caps) == NVMTL_NATIVE_OK);
    CHECK(caps.gfx_ip_major == 11u && caps.gfx_ip_minor == 0u && caps.gfx_ip_rev == 3u);
    CHECK(caps.cu_count == 12u && caps.max_waves_per_cu == 32u);
    CHECK(caps.supports_wave32 == 1u && caps.supports_wave64 == 1u);
    CHECK(caps.vram_bytes == (4ull << 30));
    CHECK(caps.vram_visible_bytes == (4032ull << 20));
    CHECK(caps.gtt_bytes == (2ull << 30));
    CHECK(caps.wired_budget_bytes == (2ull << 30));
    CHECK(caps.max_ib_dwords == (1u << 18));
    CHECK(caps.max_ibs_per_submit == 64u);
    CHECK(caps.max_ring_dwords == (1u << 18));
    CHECK(caps.max_doorbell_slots == 16u);
    CHECK(caps.max_fence_slots == 16u);
    CHECK(caps.max_bos == 4096u);
    CHECK(caps.page_size_bytes == 4096u);
    CHECK(caps.ring_alignment_bytes == 256u);
    CHECK(caps.tiled_alignment_bytes == 65536u);
    CHECK(caps.va_low_first == 0x10000ull);
    CHECK(caps.va_low_last == NVMTL_NATIVE_VA_LOW_LIMIT - 1ull);
    CHECK(caps.va_high_first == NVMTL_NATIVE_VA_HIGH_BASE);

    /* Config from descriptor requires all 8 ops bound. */
    nvmtl_native_device_config dcfg;
    CHECK(nvmtl_native_device_config_from_phxbringup(&desc, &dcfg) == NVMTL_NATIVE_ERR_INVALID);
    nvmtl_native_mock_transport m;
    nvmtl_native_mock_init(&m);
    m.caps.vram_bytes = caps.vram_bytes;
    m.caps.vram_visible_bytes = caps.vram_visible_bytes;
    m.caps.gtt_bytes = caps.gtt_bytes;
    m.caps.wired_budget_bytes = caps.wired_budget_bytes;
    m.caps.max_ib_dwords = caps.max_ib_dwords;
    m.caps.max_bos = caps.max_bos;
    m.caps.max_ring_dwords = caps.max_ring_dwords;
    m.caps.max_doorbell_slots = caps.max_doorbell_slots;
    m.caps.max_fence_slots = caps.max_fence_slots;
    m.caps.va_low_first = caps.va_low_first;
    m.caps.va_low_last = caps.va_low_last;
    m.caps.va_high_first = caps.va_high_first;
    m.caps.va_high_last = caps.va_high_last;
    desc.ops = nvmtl_native_mock_ops(&m);
    CHECK(nvmtl_native_device_config_from_phxbringup(&desc, &dcfg) == NVMTL_NATIVE_OK);
    CHECK(dcfg.transport.ctx == &m);
    nvmtl_native_device *dev = NULL;
    CHECK(nvmtl_native_device_create(&dcfg, &dev) == NVMTL_NATIVE_OK);
    CHECK(dev != NULL);
    nvmtl_native_device_caps live_caps;
    CHECK(nvmtl_native_device_query_caps(dev, &live_caps) == NVMTL_NATIVE_OK);
    CHECK(live_caps.max_ib_dwords == caps.max_ib_dwords);
    CHECK(live_caps.cu_count == 12u);
    CHECK(live_caps.wired_budget_bytes == caps.wired_budget_bytes);
    nvmtl_native_device_destroy(dev);
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);

    /* Descriptor identity/drift rejection. */
    {
        nvmtl_phxbringup_transport_desc d = desc;
        memset(&d.ops, 0, sizeof(d.ops));
        nvmtl_native_device_caps tmp;
        d = desc; memset(&d.ops, 0, sizeof(d.ops));
        CHECK(nvmtl_phxbringup_desc_to_caps(NULL, &tmp) == NVMTL_NATIVE_ERR_INVALID);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.uc_type = 0x58585858u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.abi_version = 2u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.abi_minor = 11u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.kext_build = 37u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) == NVMTL_NATIVE_ERR_UNSUPPORTED);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.vmid = 7u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.cu_count = 0u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.supports_wave32 = 0u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.max_ib_dwords = 8u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.max_bos = 0u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.max_bos = 4097u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.fence_slots = 0u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.fence_slots = 17u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.ring_size_dwords = 0u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.max_doorbell_slots = 0u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.vram_visible_bytes = d.vram_bytes + 1ull;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.gtt_bytes = 64ull << 20; /* wired > gtt */
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops));
        d.vram_bytes = 0; d.vram_visible_bytes = 0; d.gtt_bytes = 0; d.wired_budget_bytes = 0;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops)); d.va_low_last = 0u;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
        d = desc; memset(&d.ops, 0, sizeof(d.ops));
        d.va_high_first = NVMTL_NATIVE_VA_LOW_LIMIT;
        CHECK(nvmtl_phxbringup_desc_to_caps(&d, &tmp) != NVMTL_NATIVE_OK);
    }

    /* QUERYINFO snapshot drift rejection. */
    {
        nvmtl_phxn_info bad = make_valid_phxn_info();
        nvmtl_phxbringup_transport_desc d;
        bad.abi_version = 2u;
        CHECK(nvmtl_phxbringup_desc_from_info(&d, &bad, 12, 1, 1) != NVMTL_NATIVE_OK);
        bad = make_valid_phxn_info(); bad.kext_build = 37u;
        CHECK(nvmtl_phxbringup_desc_from_info(&d, &bad, 12, 1, 1) == NVMTL_NATIVE_ERR_UNSUPPORTED);
        bad = make_valid_phxn_info(); bad.vmid = 7u;
        CHECK(nvmtl_phxbringup_desc_from_info(&d, &bad, 12, 1, 1) != NVMTL_NATIVE_OK);
        bad = make_valid_phxn_info(); bad.max_ibs = 0u;
        CHECK(nvmtl_phxbringup_desc_from_info(&d, &bad, 12, 1, 1) != NVMTL_NATIVE_OK);
        bad = make_valid_phxn_info(); bad.ring_size_dw = 15u;
        CHECK(nvmtl_phxbringup_desc_from_info(&d, &bad, 12, 1, 1) != NVMTL_NATIVE_OK);
        bad = make_valid_phxn_info(); bad.max_bos = 4097u;
        CHECK(nvmtl_phxbringup_desc_from_info(&d, &bad, 12, 1, 1) != NVMTL_NATIVE_OK);
        bad = make_valid_phxn_info(); bad.fence_slots = 17u;
        CHECK(nvmtl_phxbringup_desc_from_info(&d, &bad, 12, 1, 1) != NVMTL_NATIVE_OK);
        bad = make_valid_phxn_info(); bad.gtt_cap = 0u; bad.vram_vis_total = 0u; bad.vram_hi_total = 0u;
        CHECK(nvmtl_phxbringup_desc_from_info(&d, &bad, 12, 1, 1) != NVMTL_NATIVE_OK);
        CHECK(nvmtl_phxbringup_desc_from_info(&d, &bad, 12, 0, 1) != NVMTL_NATIVE_OK);
        CHECK(nvmtl_phxbringup_desc_from_info(NULL, &info, 12, 1, 1) == NVMTL_NATIVE_ERR_INVALID);
        CHECK(nvmtl_phxbringup_desc_from_info(&d, NULL, 12, 1, 1) == NVMTL_NATIVE_ERR_INVALID);
    }

    /* Config from descriptor fails if any op is missing. */
    nvmtl_native_mock_init(&m);
    {
        nvmtl_phxbringup_transport_desc d = desc;
        d.ops = nvmtl_native_mock_ops(&m);
        d.ops.reset_or_quarantine = NULL;
        CHECK(nvmtl_native_device_config_from_phxbringup(&d, &dcfg) == NVMTL_NATIVE_ERR_INVALID);
    }
    nvmtl_native_mock_cleanup(&m);
}

/* ---- Test 3: VA helpers ---------------------------------------------------------------------------------------- */

static void test_va_helpers(void)
{
    CHECK(!nvmtl_native_va_is_canonical_48(0ull));
    CHECK(nvmtl_native_va_is_canonical_48(0x1000ull));
    CHECK(nvmtl_native_va_is_canonical_48((1ull << 47) - 1ull));
    CHECK(!nvmtl_native_va_is_canonical_48(1ull << 47));
    CHECK(!nvmtl_native_va_is_canonical_48(0x0000800000000000ull));
    CHECK(nvmtl_native_va_is_canonical_48(NVMTL_NATIVE_VA_HIGH_BASE));
    CHECK(nvmtl_native_va_is_canonical_48(UINT64_MAX));
    CHECK(!nvmtl_native_va_is_canonical_48(0xFFFF7FFFFFFFFFFFull));

    CHECK(nvmtl_native_va_validate_range(0x10000ull, 4096ull, 4096ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_va_validate_range(0x10000ull, 4096ull, 8192ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_va_validate_range(0x11000ull, 4096ull, 8192ull) == NVMTL_NATIVE_ERR_INVALID); /* unaligned */
    CHECK(nvmtl_native_va_validate_range(0x10000ull, 0ull, 4096ull) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_va_validate_range(0ull, 4096ull, 4096ull) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_va_validate_range(0x10000ull, 4096ull, 2048ull) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_va_validate_range(0x10000ull, 4096ull, 6000ull) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_va_validate_range((1ull << 47), 4096ull, 4096ull) == NVMTL_NATIVE_ERR_INVALID);
    /* Low canonical range ending exactly at 2^47 is valid; crossing is overflow. */
    CHECK(nvmtl_native_va_validate_range((1ull << 47) - 4096ull, 4096ull, 4096ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_va_validate_range((1ull << 47) - 4096ull, 8192ull, 4096ull) == NVMTL_NATIVE_ERR_OVERFLOW);
    CHECK(nvmtl_native_va_validate_range(NVMTL_NATIVE_VA_HIGH_BASE, 4096ull, 4096ull) == NVMTL_NATIVE_OK);
    /* High-half range wrapping past 2^64 is overflow. */
    CHECK(nvmtl_native_va_validate_range(0xFFFFFFFFFFFFF000ull, 4096ull, 4096ull) == NVMTL_NATIVE_ERR_OVERFLOW);
}

/* ---- Test 4: BO lifecycle, generation handles, budget, alignment, overlap, import ------------------------------- */

static void test_device_bo_lifecycle_and_budget(void)
{
    nvmtl_native_mock_transport m;
    nvmtl_native_mock_init(&m);
    nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&m);
    nvmtl_native_device_config cfg;
    nvmtl_native_device_config_init(&cfg, ops);
    nvmtl_native_device *dev = NULL;
    CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_OK);

    nvmtl_native_device_stats st;
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.active_bos == 0u && st.wired_bytes_current == 0u && st.wired_bytes_peak == 0u);
    nvmtl_native_device_get_stats(NULL, &st);
    CHECK(st.active_bos == 0u && st.bo_alloc_ok == 0u);

    /* Basic alloc/get/ref/unref/double-free/stale generation. */
    uint64_t h = 0;
    nvmtl_native_bo_info info;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, NVMTL_NATIVE_BO_CPU_MAPPED, &h, &info) == NVMTL_NATIVE_OK);
    CHECK(h != 0ull);
    CHECK(info.handle == h);
    CHECK(info.size == 4096ull && info.alignment == 4096ull);
    CHECK(info.refcount == 1u && info.pin_count == 0u && info.generation == 1u);
    CHECK(info.cpu_ptr != NULL);
    CHECK(info.surface_id == 0u && info.flags == NVMTL_NATIVE_BO_CPU_MAPPED);
    CHECK((info.gpu_va & 4095ull) == 0ull);
    CHECK(nvmtl_native_va_is_canonical_48(info.gpu_va));
    CHECK((info.gpu_va >> 47) == 0ull);
    const nvmtl_native_mock_bo *mbo = nvmtl_native_mock_find_bo_va(&m, info.gpu_va);
    CHECK(mbo != NULL);
    if (mbo) {
        CHECK(mbo->handle == info.transport_handle);
        CHECK(mbo->size == 4096ull);
        CHECK(mbo->cpu_ptr == info.cpu_ptr);
        CHECK(mbo->live == 1);
    }
    nvmtl_native_bo_info gi;
    CHECK(nvmtl_native_device_bo_get(dev, h, &gi) == NVMTL_NATIVE_OK);
    CHECK(gi.gpu_va == info.gpu_va && gi.transport_handle == info.transport_handle);
    CHECK(nvmtl_native_device_bo_get(dev, 0xDEADBEEFull, NULL) == NVMTL_NATIVE_ERR_STALE);

    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.bo_alloc_ok == 1u && st.active_bos == 1u);
    CHECK(st.wired_bytes_current == 4096u && st.wired_bytes_peak == 4096u);
    CHECK(st.handle_stale_rejects == 1u);

    CHECK(nvmtl_native_device_bo_ref(dev, h) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_get(dev, h, &gi) == NVMTL_NATIVE_OK && gi.refcount == 2u);
    CHECK(nvmtl_native_device_bo_unref(dev, h) == NVMTL_NATIVE_OK);
    CHECK(m.live_bos == 1u);
    CHECK(nvmtl_native_device_bo_unref(dev, h) == NVMTL_NATIVE_OK);
    CHECK(m.live_bos == 0u);
    CHECK(nvmtl_native_device_bo_get(dev, h, NULL) == NVMTL_NATIVE_ERR_STALE);
    /* Double free of the same handle is rejected stale without touching the transport. */
    uint64_t frees_before = m.bo_free_calls;
    CHECK(nvmtl_native_device_bo_unref(dev, h) == NVMTL_NATIVE_ERR_STALE);
    CHECK(m.bo_free_calls == frees_before);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.bo_free_ok == 1u && st.bo_free_stale_reject == 1u && st.active_bos == 0u);
    CHECK(st.wired_bytes_current == 0u && st.wired_bytes_peak == 4096u);

    /* Slot reuse bumps the generation; old handle remains stale forever. */
    uint64_t h2 = 0;
    nvmtl_native_bo_info info2;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, NVMTL_NATIVE_BO_CPU_MAPPED, &h2, &info2) == NVMTL_NATIVE_OK);
    CHECK(h2 != h);
    CHECK(info2.generation == 2u);
    CHECK(nvmtl_native_device_bo_get(dev, h, NULL) == NVMTL_NATIVE_ERR_STALE);
    CHECK(nvmtl_native_device_bo_unref(dev, h) == NVMTL_NATIVE_ERR_STALE);
    CHECK(nvmtl_native_device_bo_get(dev, h2, NULL) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, h2) == NVMTL_NATIVE_OK);
    CHECK(m.live_bos == 0u);

    /* Refcount underflow and pin-until-unpin deferred physical free. */
    uint64_t h3 = 0;
    nvmtl_native_bo_info info3;
    CHECK(nvmtl_native_device_bo_alloc(dev, 8192, 0, 0, &h3, &info3) == NVMTL_NATIVE_OK);
    CHECK(info3.cpu_ptr == NULL);
    CHECK(nvmtl_native_device_bo_pin(dev, h3) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_get(dev, h3, &gi) == NVMTL_NATIVE_OK);
    CHECK(gi.pin_count == 1u && gi.refcount == 1u);
    CHECK(nvmtl_native_device_bo_unref(dev, h3) == NVMTL_NATIVE_OK);
    /* Deferred: logical refcount 0, pin 1, still live and VA reserved. */
    CHECK(m.live_bos == 1u);
    CHECK(nvmtl_native_device_bo_get(dev, h3, &gi) == NVMTL_NATIVE_OK);
    CHECK(gi.refcount == 0u && gi.pin_count == 1u);
    frees_before = m.bo_free_calls;
    CHECK(nvmtl_native_device_bo_unref(dev, h3) == NVMTL_NATIVE_ERR_STALE); /* double unref while deferred */
    CHECK(m.bo_free_calls == frees_before && m.live_bos == 1u);
    CHECK(nvmtl_native_device_bo_unpin(dev, h3) == NVMTL_NATIVE_OK);
    CHECK(m.live_bos == 0u);
    CHECK(m.bo_free_calls == frees_before + 1u);
    CHECK(nvmtl_native_device_bo_get(dev, h3, NULL) == NVMTL_NATIVE_ERR_STALE);
    CHECK(nvmtl_native_device_bo_unpin(dev, h3) == NVMTL_NATIVE_ERR_STALE);

    uint64_t h4 = 0;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &h4, NULL) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_pin(dev, h4) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_pin(dev, h4) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unpin(dev, h4) == NVMTL_NATIVE_OK);
    CHECK(m.live_bos == 1u);
    CHECK(nvmtl_native_device_bo_unpin(dev, h4) == NVMTL_NATIVE_OK);
    CHECK(m.live_bos == 1u); /* refcount still 1 */
    CHECK(nvmtl_native_device_bo_unpin(dev, h4) == NVMTL_NATIVE_ERR_INVALID); /* pin underflow */
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.pin_underflow_rejects == 1u && st.total_pins == 0u);
    CHECK(nvmtl_native_device_bo_unref(dev, h4) == NVMTL_NATIVE_OK);
    CHECK(m.live_bos == 0u);

    /* Alignment rules: power-of-two, >= 4 KiB, tiled requires 64 KiB. */
    uint64_t ha = 0;
    nvmtl_native_bo_info ia;
    CHECK(nvmtl_native_device_bo_alloc(dev, 100, 8192, 0, &ha, &ia) == NVMTL_NATIVE_OK);
    CHECK(ia.alignment == 8192ull && ia.size == 8192ull);
    CHECK((ia.gpu_va & 8191ull) == 0ull);
    CHECK(mbo != NULL);
    CHECK(nvmtl_native_device_bo_unref(dev, ha) == NVMTL_NATIVE_OK);

    nvmtl_native_device_get_stats(dev, &st);
    uint64_t align_rej_before = st.alignment_rejects;
    uint64_t fail_before = st.bo_alloc_fail;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 8193, 0, &ha, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 2048, 0, &ha, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 1ull << 33, 0, &ha, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, NVMTL_NATIVE_BO_TILED, &ha, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_device_bo_alloc(dev, 0, 4096, 0, &ha, NULL) == NVMTL_NATIVE_ERR_INVALID);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.alignment_rejects == align_rej_before + 4u);
    CHECK(st.bo_alloc_fail == fail_before + 5u);
    CHECK(ha == 0ull);

    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, NVMTL_NATIVE_BO_TILED, &ha, &ia) == NVMTL_NATIVE_OK);
    CHECK(ia.alignment == 65536ull && ia.size == 65536ull);
    CHECK((ia.gpu_va & 65535ull) == 0ull);
    CHECK(nvmtl_native_device_bo_unref(dev, ha) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 131072, NVMTL_NATIVE_BO_SW_MODE24, &ha, &ia) == NVMTL_NATIVE_OK);
    CHECK(ia.alignment == 131072ull && ia.size == 131072ull);
    CHECK((ia.gpu_va & 131071ull) == 0ull);
    CHECK(nvmtl_native_device_bo_unref(dev, ha) == NVMTL_NATIVE_OK);

    /* Overflow: absurd sizes fail closed with EOVERFLOW semantics. */
    nvmtl_native_device_get_stats(dev, &st);
    fail_before = st.bo_alloc_fail;
    CHECK(nvmtl_native_device_bo_alloc(dev, UINT64_MAX, 4096, 0, &ha, NULL) == NVMTL_NATIVE_ERR_OVERFLOW);
    CHECK(nvmtl_native_device_bo_alloc(dev, NVMTL_NATIVE_MAX_BO_BYTES + 1ull, 4096, 0, &ha, NULL) == NVMTL_NATIVE_ERR_OVERFLOW);
    CHECK(nvmtl_native_device_bo_alloc(dev, UINT64_MAX - 4095ull, 4096, 0, &ha, NULL) == NVMTL_NATIVE_ERR_OVERFLOW);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.bo_alloc_fail == fail_before + 3u);

    /* Flags fail closed. */
    uint64_t flag_before = st.flag_rejects;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 1u << 20, &ha, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, NVMTL_NATIVE_BO_IOSURFACE, &ha, NULL) == NVMTL_NATIVE_ERR_INVALID);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.flag_rejects == flag_before + 2u);

    /* VA overlap detection and rollback (including partial overlap and adjacent non-overlap). */
    uint64_t hbase = 0;
    nvmtl_native_bo_info ibase;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &hbase, &ibase) == NVMTL_NATIVE_OK);
    uint32_t live_before = m.live_bos;
    uint64_t frees_b = m.bo_free_calls;
    nvmtl_native_device_get_stats(dev, &st);
    uint64_t overlap_before = st.va_overlap_rejects;
    m.override_next_va = 1;
    m.next_alloc_va = ibase.gpu_va;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &ha, NULL) == NVMTL_NATIVE_ERR_VA_OVERLAP);
    m.override_next_va = 1;
    m.next_alloc_va = ibase.gpu_va + 2048ull; /* misaligned to 4096 -> invalid VA first; use 8192/partial aligned? */
    /* Aligned partial overlap: allocate 8192 aligned at ibase.gpu_va + 4096 overlaps next? No; create second VA range. */
    m.override_next_va = 0;
    uint64_t hb = 0;
    nvmtl_native_bo_info ib;
    CHECK(nvmtl_native_device_bo_alloc(dev, 8192, 4096, 0, &hb, &ib) == NVMTL_NATIVE_OK);
    /* ibase [base, base+4096), ib [ib.gpu_va, ib.gpu_va+8192) don't overlap. Next override at ib.gpu_va+4096 is
     * overlapping and 4096-aligned. */
    m.override_next_va = 1;
    m.next_alloc_va = ib.gpu_va + 4096ull;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &ha, NULL) == NVMTL_NATIVE_ERR_VA_OVERLAP);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.va_overlap_rejects == overlap_before + 2u);
    CHECK(m.live_bos == live_before + 1u); /* rollback freed rejected transport BOs */
    CHECK(m.bo_free_calls >= frees_b + 2u);
    /* Adjacent VA is not an overlap. */
    m.override_next_va = 1;
    m.next_alloc_va = ibase.gpu_va + 4096ull;
    /* ib starts elsewhere; construct adjacent to ibase specifically if ibase+4096 free: check ib range; just use
     * a fresh dedicated range: free hb & hbase first then test adjacency cleanly. */
    CHECK(nvmtl_native_device_bo_unref(dev, hb) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, hbase) == NVMTL_NATIVE_OK);
    uint64_t hlow = 0;
    nvmtl_native_bo_info ilow;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &hlow, &ilow) == NVMTL_NATIVE_OK);
    m.override_next_va = 1;
    m.next_alloc_va = ilow.gpu_va + 4096ull;
    uint64_t hadj = 0;
    nvmtl_native_bo_info iadj;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &hadj, &iadj) == NVMTL_NATIVE_OK);
    CHECK(iadj.gpu_va == ilow.gpu_va + 4096ull);
    CHECK(nvmtl_native_device_bo_unref(dev, hlow) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, hadj) == NVMTL_NATIVE_OK);

    /* Invalid VA returned by transport: rollback freed, no slot committed, high canonical VA accepted. */
    nvmtl_native_device_get_stats(dev, &st);
    uint64_t va_inv_before = st.va_invalid_rejects;
    uint32_t live_now = m.live_bos;
    m.override_next_va = 1;
    m.next_alloc_va = 0x0000800000000000ull; /* non-canonical bit 47 */
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &ha, NULL) == NVMTL_NATIVE_ERR_TRANSPORT);
    m.override_next_va = 1;
    m.next_alloc_va = 0x0000000100000100ull; /* misaligned */
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &ha, NULL) == NVMTL_NATIVE_ERR_TRANSPORT);
    m.override_next_va = 1;
    m.next_alloc_va = 0ull;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &ha, NULL) == NVMTL_NATIVE_ERR_TRANSPORT);
    m.override_next_va = 1;
    m.next_alloc_va = NVMTL_NATIVE_VA_LOW_LIMIT - 4096ull; /* 4096-byte range ok, but 8192 crosses limit */
    CHECK(nvmtl_native_device_bo_alloc(dev, 8192, 4096, 0, &ha, NULL) == NVMTL_NATIVE_ERR_TRANSPORT);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.va_invalid_rejects == va_inv_before + 4u);
    CHECK(m.live_bos == live_now);
    CHECK(m.override_next_va == 0);
    m.override_next_va = 1;
    m.next_alloc_va = NVMTL_NATIVE_VA_HIGH_BASE;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &ha, &ia) == NVMTL_NATIVE_OK);
    CHECK(ia.gpu_va == NVMTL_NATIVE_VA_HIGH_BASE);
    CHECK(nvmtl_native_device_bo_unref(dev, ha) == NVMTL_NATIVE_OK);

    /* IOSurface import: tagging, surfaceless rejection, rollback, pin lifetime. */
    uint64_t hs = 0;
    nvmtl_native_bo_info is;
    CHECK(nvmtl_native_device_bo_import_iosurface(dev, 0u, 4096, 0, 0, &hs, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_device_bo_import_iosurface(dev, 55u, 4096, 0, NVMTL_NATIVE_BO_CPU_MAPPED, &hs, NULL)
          == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_device_bo_import_iosurface(dev, 55u, 4096, 4096, NVMTL_NATIVE_BO_TILED, &hs, NULL)
          == NVMTL_NATIVE_ERR_INVALID);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.iosurface_import_fail >= 3u);
    uint64_t imports_before = st.iosurface_imports;
    CHECK(nvmtl_native_device_bo_import_iosurface(dev, 0x1234u, 8192, 0, 0, &hs, &is) == NVMTL_NATIVE_OK);
    CHECK((is.flags & NVMTL_NATIVE_BO_IOSURFACE) != 0u);
    CHECK(is.surface_id == 0x1234u && is.cpu_ptr == NULL);
    CHECK(is.refcount == 1u && is.pin_count == 0u);
    const nvmtl_native_mock_bo *imbo = nvmtl_native_mock_find_bo_va(&m, is.gpu_va);
    CHECK(imbo != NULL);
    if (imbo) {
        CHECK(imbo->surface_id == 0x1234u);
        CHECK((imbo->flags & NVMTL_NATIVE_BO_IOSURFACE) != 0u);
        CHECK(imbo->cpu_ptr == NULL);
    }
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.iosurface_imports == imports_before + 1u);
    CHECK(nvmtl_native_device_bo_pin(dev, hs) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, hs) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_get(dev, hs, &gi) == NVMTL_NATIVE_OK);
    CHECK(gi.refcount == 0u && gi.pin_count == 1u);
    CHECK(nvmtl_native_mock_find_bo_va(&m, is.gpu_va) != NULL);
    CHECK(nvmtl_native_device_bo_unpin(dev, hs) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_mock_find_bo_va(&m, is.gpu_va) == NULL);

    /* Import overlap rollback. */
    uint64_t hkeep = 0;
    nvmtl_native_bo_info ikeep;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &hkeep, &ikeep) == NVMTL_NATIVE_OK);
    live_now = m.live_bos;
    m.override_next_va = 1;
    m.next_alloc_va = ikeep.gpu_va;
    CHECK(nvmtl_native_device_bo_import_iosurface(dev, 9u, 4096, 4096, 0, &hs, NULL) == NVMTL_NATIVE_ERR_VA_OVERLAP);
    CHECK(m.live_bos == live_now);
    CHECK(nvmtl_native_device_bo_unref(dev, hkeep) == NVMTL_NATIVE_OK);

    /* Transport allocation/import failures are counted and leak nothing. */
    m.fail_bo_alloc = 1;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &ha, NULL) == NVMTL_NATIVE_ERR_TRANSPORT);
    m.fail_bo_alloc = 0;
    m.fail_import = 1;
    CHECK(nvmtl_native_device_bo_import_iosurface(dev, 4u, 4096, 0, 0, &ha, NULL) == NVMTL_NATIVE_ERR_TRANSPORT);
    m.fail_import = 0;
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.bo_alloc_fail >= 1u && st.iosurface_import_fail >= 1u);
    CHECK(m.live_bos == 0u);

    /* Transport bo_free failure telemetry (bookkeeping still released fail-closed). */
    uint64_t hf = 0;
    nvmtl_native_bo_info ifo;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &hf, &ifo) == NVMTL_NATIVE_OK);
    m.fail_bo_free = 1;
    uint64_t free_ok_b = st.bo_free_ok;
    uint64_t free_fail_b = st.bo_free_fail;
    CHECK(nvmtl_native_device_bo_unref(dev, hf) == NVMTL_NATIVE_OK);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.bo_free_fail == free_fail_b + 1u && st.bo_free_ok == free_ok_b);
    CHECK(st.active_bos == 0u && st.wired_bytes_current == 0u);
    m.fail_bo_free = 0;
    /* Clean up the mock handle the injected transport free refused. */
    CHECK(ops.bo_free(ops.ctx, ifo.transport_handle) == NVMTL_NATIVE_OK);

    nvmtl_native_device_destroy(dev);
    dev = NULL;
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);

    /* Wired budget enforcement with checked arithmetic and fail-closed -ENOMEM. */
    nvmtl_native_mock_init(&m);
    ops = nvmtl_native_mock_ops(&m);
    nvmtl_native_device_config_init(&cfg, ops);
    cfg.wired_budget_bytes = 3ull * 4096ull;
    CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_OK);
    uint64_t hb1 = 0, hb2 = 0, hb3 = 0, hb4 = 0;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &hb1, NULL) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, NULL, NULL) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &hb2, NULL) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &hb3, NULL) == NVMTL_NATIVE_OK);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.wired_bytes_current == 12288u && st.wired_bytes_peak == 12288u);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &hb4, NULL) == NVMTL_NATIVE_ERR_NOMEM);
    CHECK((int)NVMTL_NATIVE_ERR_NOMEM == -12);
    CHECK(nvmtl_native_device_bo_alloc(dev, 1, 4096, 0, &hb4, NULL) == NVMTL_NATIVE_ERR_NOMEM);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.budget_rejects == 2u);
    CHECK(st.active_bos == 3u && m.live_bos == 3u);
    CHECK(nvmtl_native_device_bo_unref(dev, hb2) == NVMTL_NATIVE_OK);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.wired_bytes_current == 8192u);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &hb4, NULL) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, hb1) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, hb3) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, hb4) == NVMTL_NATIVE_OK);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.wired_bytes_current == 0u && st.wired_bytes_peak == 12288u);
    nvmtl_native_device_destroy(dev);
    dev = NULL;
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);

    /* VRAM / ReBAR visible aperture budget enforcement. */
    nvmtl_native_mock_init(&m);
    m.caps.vram_bytes = 1ull << 30;
    m.caps.vram_visible_bytes = 512ull << 20;
    m.caps.wired_budget_bytes = 64ull << 20;
    ops = nvmtl_native_mock_ops(&m);
    nvmtl_native_device_config_init(&cfg, ops);
    cfg.vram_budget_bytes = 2ull * 4096ull;
    CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_OK);
    uint64_t hv1 = 0, hv2 = 0, hv3 = 0, hw = 0;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, NVMTL_NATIVE_BO_VRAM, &hv1, NULL) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, NVMTL_NATIVE_BO_VRAM, &hv2, NULL) == NVMTL_NATIVE_OK);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.vram_bytes_current == 8192u && st.vram_bytes_peak == 8192u);
    CHECK(st.wired_bytes_current == 0u); /* VRAM allocs do not consume wired budget */
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, NVMTL_NATIVE_BO_VRAM, &hv3, NULL)
          == NVMTL_NATIVE_ERR_NOMEM);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &hw, NULL) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, hw) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, hv1) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, hv2) == NVMTL_NATIVE_OK);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.vram_bytes_current == 0u && st.vram_bytes_peak == 8192u);
    nvmtl_native_device_destroy(dev);
    dev = NULL;
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);

    /* ReBAR visible cap tighter than total VRAM when no explicit vram budget override. */
    nvmtl_native_mock_init(&m);
    m.caps.vram_bytes = 1ull << 30;
    m.caps.vram_visible_bytes = 4096ull;
    m.caps.wired_budget_bytes = 64ull << 20;
    ops = nvmtl_native_mock_ops(&m);
    nvmtl_native_device_config_init(&cfg, ops);
    CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_OK);
    uint64_t hr1 = 0, hr2 = 0;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, NVMTL_NATIVE_BO_VRAM, &hr1, NULL) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, NVMTL_NATIVE_BO_VRAM, &hr2, NULL) == NVMTL_NATIVE_ERR_NOMEM);
    CHECK(nvmtl_native_device_bo_unref(dev, hr1) == NVMTL_NATIVE_OK);
    nvmtl_native_device_destroy(dev);
    dev = NULL;
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);

    /* Per-BO cap overflow check and table-full rejection. */
    nvmtl_native_mock_init(&m);
    ops = nvmtl_native_mock_ops(&m);
    nvmtl_native_device_config_init(&cfg, ops);
    cfg.max_bo_bytes = 8192ull;
    cfg.max_bos = 2u;
    CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_OK);
    uint64_t hc1 = 0, hc2 = 0, hc3 = 0;
    CHECK(nvmtl_native_device_bo_alloc(dev, 8192, 4096, 0, &hc1, NULL) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_alloc(dev, 12288, 4096, 0, &hc2, NULL) == NVMTL_NATIVE_ERR_OVERFLOW);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 16384, 0, &hc2, NULL) == NVMTL_NATIVE_ERR_OVERFLOW);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &hc2, NULL) == NVMTL_NATIVE_OK);
    nvmtl_native_device_get_stats(dev, &st);
    uint64_t tfull_b = st.table_full_rejects;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &hc3, NULL) == NVMTL_NATIVE_ERR_NOMEM);
    nvmtl_native_device_get_stats(dev, &st);
    CHECK(st.table_full_rejects == tfull_b + 1u);
    CHECK(nvmtl_native_device_bo_unref(dev, hc1) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 4096, 0, &hc3, NULL) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, hc2) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, hc3) == NVMTL_NATIVE_OK);
    nvmtl_native_device_destroy(dev);
    dev = NULL;
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);
}

/* ---- Test 5: scheduler queue setup, EOP fence emission, basic submit/poll -------------------------------------- */

static void test_cmdsched_queues_and_eop(void)
{
    nvmtl_native_mock_transport m;
    nvmtl_native_device *dev = NULL;
    nvmtl_native_cmdsched *sched = make_sched(&m, &dev, 4u, 64u, 16u, 4u, 2u);
    if (!sched) return;

    nvmtl_native_device_stats dst;
    nvmtl_native_device_get_stats(dev, &dst);
    /* Two fence BOs + two ring slab BOs allocated at scheduler create. */
    CHECK(dst.active_bos == 4u);
    CHECK(m.live_bos == 4u);

    nvmtl_native_queue_info gfx, comp;
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gfx) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_COMPUTE, &comp) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_COUNT, &gfx) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, NULL) == NVMTL_NATIVE_ERR_INVALID);

    CHECK(gfx.queue_kind == NVMTL_NATIVE_QUEUE_GFX && comp.queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE);
    CHECK(gfx.fence_va != 0ull && comp.fence_va != 0ull && gfx.fence_va != comp.fence_va);
    CHECK((gfx.fence_va & 7ull) == 0ull && (comp.fence_va & 7ull) == 0ull);
    CHECK(gfx.ring_va != comp.ring_va && gfx.ring_va != 0ull && comp.ring_va != 0ull);
    CHECK((gfx.ring_va & 255ull) == 0ull && (comp.ring_va & 255ull) == 0ull);
    CHECK(gfx.ring_slot_count == 4u && comp.ring_slot_count == 4u);
    CHECK(gfx.slot_stride_bytes == 256u && comp.slot_stride_bytes == 256u);
    CHECK(gfx.ring_bytes == 4096ull && comp.ring_bytes == 4096ull);
    CHECK(gfx.max_ib_dwords == 64u && comp.max_ib_dwords == 64u);
    CHECK(gfx.active_slot_count == 0u && gfx.pending_retirements == 0u);
    CHECK(gfx.last_submitted_seq == 0ull && gfx.completed_seq == 0ull && gfx.ring_wraps == 0ull);
    CHECK(gfx.fence_bo_handle != 0ull && gfx.ring_bo_handle != 0ull);
    CHECK(comp.fence_bo_handle != 0ull && comp.ring_bo_handle != 0ull);
    CHECK(gfx.fence_bo_handle != gfx.ring_bo_handle);

    const nvmtl_native_mock_bo *fence_mbo = nvmtl_native_mock_find_bo_va(&m, gfx.fence_va);
    const nvmtl_native_mock_bo *ring_mbo = nvmtl_native_mock_find_bo_va(&m, gfx.ring_va);
    CHECK(fence_mbo != NULL && ring_mbo != NULL);
    if (fence_mbo) CHECK(fence_mbo->flags == NVMTL_NATIVE_BO_RING && fence_mbo->size == 4096ull);
    if (ring_mbo) {
        CHECK(ring_mbo->size == 4096ull);
        CHECK(ring_mbo->flags == (NVMTL_NATIVE_BO_CPU_MAPPED | NVMTL_NATIVE_BO_RING));
        CHECK(ring_mbo->cpu_ptr != NULL);
    }

    /* Direct trailing EOP fence packet emitter for both queue families. */
    uint32_t dw[8];
    CHECK(nvmtl_native_emit_eop_fence(NVMTL_NATIVE_QUEUE_GFX, dw, 0x10000ull, 0x1122334455667788ull)
          == NVMTL_NATIVE_OK);
    CHECK(dw[0] == 0xC0064900u);
    CHECK(dw[1] == 0x00400528u);
    CHECK(dw[2] == 0x40000000u);
    CHECK(dw[3] == 0x00010000u && dw[4] == 0u);
    CHECK(dw[5] == 0x55667788u && dw[6] == 0x11223344u);
    CHECK(dw[7] == 0u);
    CHECK(nvmtl_native_emit_eop_fence(NVMTL_NATIVE_QUEUE_COMPUTE, dw, 0x10000ull, 0x1122334455667788ull)
          == NVMTL_NATIVE_OK);
    CHECK(dw[0] == 0xC0064900u);
    CHECK(dw[1] == 0x06603514u);
    CHECK(dw[2] == 0x40000000u);
    CHECK(nvmtl_native_emit_eop_fence(NVMTL_NATIVE_QUEUE_GFX, NULL, 0x10000ull, 1ull) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_emit_eop_fence(NVMTL_NATIVE_QUEUE_COUNT, dw, 0x10000ull, 1ull) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_emit_eop_fence(NVMTL_NATIVE_QUEUE_GFX, dw, 0ull, 1ull) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_emit_eop_fence(NVMTL_NATIVE_QUEUE_GFX, dw, 0x10004ull, 1ull) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_emit_eop_fence(NVMTL_NATIVE_QUEUE_GFX, dw, 0x0000800000000000ull, 1ull)
          == NVMTL_NATIVE_ERR_INVALID);
    CHECK(nvmtl_native_emit_eop_fence(NVMTL_NATIVE_QUEUE_GFX, dw, 0x10000ull, 0ull) == NVMTL_NATIVE_ERR_INVALID);
    /* High canonical fence VA is accepted. */
    CHECK(nvmtl_native_emit_eop_fence(NVMTL_NATIVE_QUEUE_GFX, dw, NVMTL_NATIVE_VA_HIGH_BASE, 1ull)
          == NVMTL_NATIVE_OK);
    CHECK(dw[3] == 0u && dw[4] == 0xFFFF8000u);

    /* Submit GFX seq 1: trailing fence packet appended right after user IB in slot 0. */
    uint32_t ib[8];
    uint32_t ib_dw = fill_nop_ib(ib, 1u, 0x11110000u);
    nvmtl_native_submit_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = ib;
    sd.ib_dwords = ib_dw;
    sd.callback = test_cb;
    reset_log();
    sd.user_ctx = &g_log;
    uint64_t seq = 0;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK);
    CHECK(seq == 1ull);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_GFX) == 1ull);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_COMPUTE) == 0ull);
    CHECK(nvmtl_native_cmdsched_completed_seq(sched, NVMTL_NATIVE_QUEUE_GFX) == 0ull);
    CHECK(m.total_submits == 1u);
    const nvmtl_native_mock_submit *s0 = nvmtl_native_mock_submit_nth(&m, 0);
    CHECK(s0 != NULL);
    if (s0) {
        CHECK(s0->queue_kind == NVMTL_NATIVE_QUEUE_GFX);
        CHECK(s0->ib_va == gfx.ring_va);
        CHECK(s0->ib_dwords == ib_dw + 8u);
        CHECK(s0->fence_va == gfx.fence_va);
        CHECK(s0->fence_seq == 1ull);
        CHECK(s0->submit_id == 1ull);
    }
    if (ring_mbo && ring_mbo->cpu_ptr) {
        const uint32_t *words = (const uint32_t *)ring_mbo->cpu_ptr;
        for (uint32_t i = 0u; i < ib_dw; i++) CHECK(words[i] == ib[i]);
        uint32_t expected[8];
        CHECK(nvmtl_native_emit_eop_fence(NVMTL_NATIVE_QUEUE_GFX, expected, gfx.fence_va, 1ull) == NVMTL_NATIVE_OK);
        for (uint32_t i = 0u; i < 8u; i++) CHECK(words[ib_dw + i] == expected[i]);
    }
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gfx) == NVMTL_NATIVE_OK);
    CHECK(gfx.active_slot_count == 1u && gfx.pending_retirements == 1u);

    /* Independent COMPUTE queue starts its own sequence at 1 and uses the MEC fence encoding. */
    uint32_t cib[8];
    uint32_t cib_dw = fill_nop_ib(cib, 2u, 0x22220000u);
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_COMPUTE;
    sd.ib = cib;
    sd.ib_dwords = cib_dw;
    sd.callback = test_cb;
    sd.user_ctx = &g_log;
    seq = 0;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK);
    CHECK(seq == 1ull);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_COMPUTE) == 1ull);
    const nvmtl_native_mock_submit *s1 = nvmtl_native_mock_submit_nth(&m, 1);
    CHECK(s1 != NULL);
    if (s1) {
        CHECK(s1->queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE);
        CHECK(s1->ib_va == comp.ring_va);
        CHECK(s1->ib_dwords == cib_dw + 8u);
        CHECK(s1->fence_va == comp.fence_va);
        CHECK(s1->fence_seq == 1ull);
    }
    const nvmtl_native_mock_bo *comp_ring_mbo = nvmtl_native_mock_find_bo_va(&m, comp.ring_va);
    CHECK(comp_ring_mbo != NULL && comp_ring_mbo->cpu_ptr != NULL);
    if (comp_ring_mbo && comp_ring_mbo->cpu_ptr) {
        const uint32_t *words = (const uint32_t *)comp_ring_mbo->cpu_ptr;
        for (uint32_t i = 0u; i < cib_dw; i++) CHECK(words[i] == cib[i]);
        uint32_t expected[8];
        CHECK(nvmtl_native_emit_eop_fence(NVMTL_NATIVE_QUEUE_COMPUTE, expected, comp.fence_va, 1ull)
              == NVMTL_NATIVE_OK);
        for (uint32_t i = 0u; i < 8u; i++) CHECK(words[cib_dw + i] == expected[i]);
        CHECK(expected[1] == 0x06603514u);
        /* GFX slot 0 bytes are untouched by the compute submission. */
    }

    /* Second GFX submission lands in slot 1 (stride 256 bytes). */
    uint32_t ib2[8];
    uint32_t ib2_dw = fill_nop_ib(ib2, 3u, 0x33330000u);
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = ib2;
    sd.ib_dwords = ib2_dw;
    sd.callback = test_cb;
    sd.user_ctx = &g_log;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK);
    CHECK(seq == 2ull);
    const nvmtl_native_mock_submit *s2 = nvmtl_native_mock_submit_nth(&m, 2);
    CHECK(s2 != NULL);
    if (s2) CHECK(s2->ib_va == gfx.ring_va + 256ull && s2->fence_seq == 2ull);
    if (ring_mbo && ring_mbo->cpu_ptr) {
        const uint32_t *slot1 = (const uint32_t *)((const uint8_t *)ring_mbo->cpu_ptr + 256u);
        for (uint32_t i = 0u; i < ib2_dw; i++) CHECK(slot1[i] == ib2[i]);
    }

    /* Poll with nothing completed retires nothing and invokes no callbacks. */
    nvmtl_native_poll_result pr;
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_completed_seq == 0ull && pr.compute_completed_seq == 0ull);
    CHECK(pr.gfx_retired == 0u && pr.compute_retired == 0u && pr.callbacks_invoked == 0u);
    CHECK(g_log.count == 0);

    /* Batched completion on GFX up to seq 1: only seq 1 retires, compute stays untouched. */
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, 1ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_completed_seq == 1ull && pr.gfx_retired == 1u && pr.callbacks_invoked == 1u);
    CHECK(pr.compute_completed_seq == 0ull && pr.compute_retired == 0u);
    CHECK(g_log.count == 1 && g_log.queue[0] == NVMTL_NATIVE_QUEUE_GFX && g_log.seq[0] == 1ull);
    CHECK(g_log.status[0] == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gfx) == NVMTL_NATIVE_OK);
    CHECK(gfx.completed_seq == 1ull && gfx.active_slot_count == 1u && gfx.pending_retirements == 1u);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_COMPUTE, &comp) == NVMTL_NATIVE_OK);
    CHECK(comp.completed_seq == 0ull && comp.active_slot_count == 1u && comp.pending_retirements == 1u);

    /* Seq 3 lands in slot 2 (scan continues forward); completing 3 retires seq 2 and 3 FIFO. */
    uint32_t ib3[8];
    uint32_t ib3_dw = fill_nop_ib(ib3, 1u, 0x44440000u);
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = ib3;
    sd.ib_dwords = ib3_dw;
    sd.callback = test_cb;
    sd.user_ctx = &g_log;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK);
    CHECK(seq == 3ull);
    const nvmtl_native_mock_submit *s3 = nvmtl_native_mock_submit_nth(&m, 3);
    CHECK(s3 != NULL);
    if (s3) CHECK(s3->ib_va == gfx.ring_va + 512ull);
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, 3ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_completed_seq == 3ull && pr.gfx_retired == 2u && pr.callbacks_invoked == 2u);
    CHECK(g_log.count == 3);
    CHECK(g_log.seq[1] == 2ull && g_log.seq[2] == 3ull);
    CHECK(g_log.order_errors == 0);

    /* Complete COMPUTE seq 1. */
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_COMPUTE, 1ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.compute_completed_seq == 1ull && pr.compute_retired == 1u && pr.callbacks_invoked == 1u);
    CHECK(g_log.count == 4 && g_log.queue[3] == NVMTL_NATIVE_QUEUE_COMPUTE && g_log.seq[3] == 1ull);

    nvmtl_native_cmdsched_stats ss;
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.submits_ok == 4u && ss.completed_submissions == 4u && ss.callbacks_invoked == 4u);
    CHECK(ss.retire_slot_errors == 0u && ss.retire_unpin_errors == 0u);

    nvmtl_native_cmdsched_destroy(sched);
    nvmtl_native_device_get_stats(dev, &dst);
    CHECK(dst.active_bos == 0u && dst.wired_bytes_current == 0u);
    CHECK(m.live_bos == 0u);
    nvmtl_native_device_destroy(dev);
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);
}

/* ---- Test 6: ring wrap-around backpressure, callbacks and pin release ------------------------------------------ */

static void test_cmdsched_ring_wrap_backpressure(void)
{
    nvmtl_native_mock_transport m;
    nvmtl_native_device *dev = NULL;
    nvmtl_native_cmdsched *sched = make_sched(&m, &dev, 4u, 32u, 8u, 4u, 3u);
    if (!sched) return;
    reset_log();

    uint64_t bo = 0;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &bo, NULL) == NVMTL_NATIVE_OK);

    nvmtl_native_queue_info gfx;
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gfx) == NVMTL_NATIVE_OK);
    uint32_t ib[8];
    uint64_t seqs[4];
    for (uint32_t i = 0u; i < 4u; i++) {
        uint32_t dw = fill_nop_ib(ib, 1u, 0xA0000000u + i);
        nvmtl_native_submit_desc sd;
        memset(&sd, 0, sizeof(sd));
        sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
        sd.ib = ib;
        sd.ib_dwords = dw;
        sd.bo_handles = &bo;
        sd.n_bo_handles = 1u;
        sd.callback = test_cb;
        sd.user_ctx = &g_log;
        CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seqs[i]) == NVMTL_NATIVE_OK);
        CHECK(seqs[i] == (uint64_t)(i + 1u));
        const nvmtl_native_mock_submit *ms = nvmtl_native_mock_submit_nth(&m, i);
        CHECK(ms != NULL);
        if (ms) CHECK(ms->ib_va == gfx.ring_va + (uint64_t)i * (uint64_t)gfx.slot_stride_bytes);
    }
    CHECK(m.total_submits == 4u);
    nvmtl_native_bo_info bi;
    CHECK(nvmtl_native_device_bo_get(dev, bo, &bi) == NVMTL_NATIVE_OK);
    CHECK(bi.pin_count == 4u && bi.refcount == 1u);
    nvmtl_native_cmdsched_stats ss;
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.pins_acquired == 4u && ss.pins_released == 0u);
    nvmtl_native_queue_info gi;
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gi) == NVMTL_NATIVE_OK);
    CHECK(gi.active_slot_count == 4u && gi.pending_retirements == 4u);
    /* Cursor passed slot 3 and wrapped back to slot 0. */
    CHECK(gi.ring_wraps == 1ull && ss.ring_wraps == 1ull);

    /* Preserve slot 0 contents to prove a full ring never overwrites in-flight slots. */
    const nvmtl_native_mock_bo *rmbo = nvmtl_native_mock_find_bo_va(&m, gfx.ring_va);
    CHECK(rmbo != NULL && rmbo->cpu_ptr != NULL);
    uint32_t slot0_word1_before = 0u;
    if (rmbo && rmbo->cpu_ptr) slot0_word1_before = ((const uint32_t *)rmbo->cpu_ptr)[1];
    CHECK(slot0_word1_before == 0xA0000000u);

    /* Fifth submit fails closed BUSY (backpressure), consumes no seq, no pins, no memory overwrite. */
    uint32_t ib5[8];
    uint32_t ib5_dw = fill_nop_ib(ib5, 1u, 0xBEEF0005u);
    nvmtl_native_submit_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = ib5;
    sd.ib_dwords = ib5_dw;
    sd.bo_handles = &bo;
    sd.n_bo_handles = 1u;
    sd.callback = test_cb;
    sd.user_ctx = &g_log;
    uint64_t seq5 = 999ull;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq5) == NVMTL_NATIVE_ERR_BUSY);
    CHECK(seq5 == 0ull);
    CHECK(m.total_submits == 4u);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_GFX) == 4ull);
    CHECK(nvmtl_native_device_bo_get(dev, bo, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 4u);
    if (rmbo && rmbo->cpu_ptr) CHECK(((const uint32_t *)rmbo->cpu_ptr)[1] == 0xA0000000u);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.reject_ring_full == 1u && ss.submits_rejected == 1u && ss.submits_ok == 4u);
    CHECK(ss.pins_acquired == 4u && ss.pins_released == 0u);

    /* Complete seq 1 and poll: callback fires, slot 0 recycles, pin released. */
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, 1ull) == NVMTL_NATIVE_OK);
    nvmtl_native_poll_result pr;
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_retired == 1u && pr.callbacks_invoked == 1u);
    CHECK(g_log.count == 1 && g_log.seq[0] == 1ull && g_log.queue[0] == NVMTL_NATIVE_QUEUE_GFX);
    CHECK(nvmtl_native_device_bo_get(dev, bo, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 3u);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gi) == NVMTL_NATIVE_OK);
    CHECK(gi.active_slot_count == 3u && gi.pending_retirements == 3u);

    /* Retry seq 5: reuses slot 0 (wrap-around) and overwrites only the retired slot. */
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq5) == NVMTL_NATIVE_OK);
    CHECK(seq5 == 5ull);
    const nvmtl_native_mock_submit *ms5 = nvmtl_native_mock_submit_nth(&m, 4);
    CHECK(ms5 != NULL);
    if (ms5) CHECK(ms5->ib_va == gfx.ring_va && ms5->fence_seq == 5ull);
    if (rmbo && rmbo->cpu_ptr) CHECK(((const uint32_t *)rmbo->cpu_ptr)[1] == 0xBEEF0005u);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gi) == NVMTL_NATIVE_OK);
    CHECK(gi.ring_wraps == 1ull);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.ring_wraps == 1ull && ss.pins_acquired == 5u && ss.pins_released == 1u);

    /* Ring full again (4 slots in flight: seq 2,3,4,5). */
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq5) == NVMTL_NATIVE_ERR_BUSY);

    /* Batched retirement seq 2..5 in strict FIFO order; all remaining pins released. */
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, 5ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_completed_seq == 5ull && pr.gfx_retired == 4u && pr.callbacks_invoked == 4u);
    CHECK(g_log.count == 5 && g_log.order_errors == 0);
    for (int i = 0; i < 5; i++) CHECK(g_log.seq[i] == (uint64_t)(i + 1));
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.pins_acquired == 5u && ss.pins_released == 5u);
    CHECK(ss.completed_submissions == 5u && ss.callbacks_invoked == 5u);
    CHECK(nvmtl_native_device_bo_get(dev, bo, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 0u);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gi) == NVMTL_NATIVE_OK);
    CHECK(gi.active_slot_count == 0u && gi.pending_retirements == 0u);

    CHECK(nvmtl_native_device_bo_unref(dev, bo) == NVMTL_NATIVE_OK);
    nvmtl_native_cmdsched_destroy(sched);
    nvmtl_native_device_destroy(dev);
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);
}

/* ---- Test 7: IB validation (empty, oversized, malformed PM4, BO list, transport failure) ------------------------ */

static void test_cmdsched_ib_validation(void)
{
    nvmtl_native_mock_transport m;
    nvmtl_native_device *dev = NULL;
    nvmtl_native_cmdsched *sched = make_sched(&m, &dev, 4u, 32u, 4u, 4u, 3u);
    if (!sched) return;
    reset_log();

    nvmtl_native_submit_desc sd;
    uint64_t seq = 123ull;
    uint32_t ib[64];
    fill_nop_ib(ib, 1u, 0x55u);

    /* Empty / NULL IB. */
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = NULL;
    sd.ib_dwords = 0u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(seq == 0ull);
    sd.ib = ib;
    sd.ib_dwords = 0u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_INVALID);
    nvmtl_native_cmdsched_stats ss;
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.reject_empty_ib == 2u && ss.submits_rejected == 2u);
    CHECK(m.total_submits == 0u);

    /* Oversized: max_ib_dwords=32 includes trailing 8-dword EOP fence => user limit 24. */
    uint32_t big[32];
    uint32_t big_dw = fill_nop_ib(big, 24u, 0x1000u); /* 25 dwords */
    sd.ib = big;
    sd.ib_dwords = big_dw;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_OVERFLOW);
    CHECK(seq == 0ull && m.total_submits == 0u);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.reject_oversized_ib == 1u);

    /* Exact boundary: 24 user dwords + 8 fence = 32 max dwords succeeds. */
    uint32_t exact[24];
    uint32_t exact_dw = fill_nop_ib(exact, 23u, 0x2000u);
    CHECK(exact_dw == 24u);
    sd.ib = exact;
    sd.ib_dwords = exact_dw;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK);
    CHECK(seq == 1ull && m.total_submits == 1u);
    const nvmtl_native_mock_submit *exm = nvmtl_native_mock_submit_nth(&m, 0);
    CHECK(exm != NULL && exm->ib_dwords == 32u);
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, 1ull) == NVMTL_NATIVE_OK);
    nvmtl_native_poll_result pr;
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_retired == 1u);

    /* Malformed PM4 Type-3 framing cases. */
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    uint64_t bad_before = 0;
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    bad_before = ss.reject_malformed_ib;

    uint32_t non_type3[2] = { 0x00001000u, 0u };
    sd.ib = non_type3; sd.ib_dwords = 2u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_INVALID);

    uint32_t truncated1[2] = { PM4_TYPE3_HDR(0x10u, 3u), 0u }; /* needs 3 payload, only 1 present */
    sd.ib = truncated1; sd.ib_dwords = 2u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_INVALID);

    uint32_t truncated2[3] = { PM4_TYPE3_HDR(0x10u, 1u), 0u, PM4_TYPE3_HDR(0x10u, 2u) };
    sd.ib = truncated2; sd.ib_dwords = 3u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_INVALID);

    uint32_t reserved_op[2] = { (3u << 30) | (0u << 8) | (0u << 16), 0u };
    sd.ib = reserved_op; sd.ib_dwords = 2u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_INVALID);

    uint32_t terminator1[1] = { 0xFFFF1000u };
    sd.ib = terminator1; sd.ib_dwords = 1u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_INVALID);

    uint32_t terminator2[2] = { 0xFFFF1000u, 0xFFFF1000u };
    sd.ib = terminator2; sd.ib_dwords = 2u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_INVALID);

    uint32_t trailing_garbage[3] = { PM4_TYPE3_HDR(0x10u, 1u), 0u, 0x00000000u };
    sd.ib = trailing_garbage; sd.ib_dwords = 3u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_INVALID);

    uint32_t payload_mismatch[2] = { PM4_TYPE3_HDR(0x49u, 7u), 0u }; /* RELEASE_MEM payload truncated */
    sd.ib = payload_mismatch; sd.ib_dwords = 2u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_INVALID);

    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.reject_malformed_ib == bad_before + 8u);
    CHECK(m.total_submits == 1u);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_GFX) == 1ull);

    /* Multi-packet valid IB: short NOP + a well-framed RELEASE_MEM packet. */
    uint32_t multi[10];
    multi[0] = PM4_TYPE3_HDR(0x10u, 1u);
    multi[1] = 0xCAFEu;
    multi[2] = PM4_TYPE3_HDR(0x49u, 7u);
    for (uint32_t i = 3u; i < 10u; i++) multi[i] = i;
    sd.ib = multi; sd.ib_dwords = 10u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK);
    CHECK(seq == 2ull);
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, 2ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_retired == 1u);

    /* Referenced BO list validation. */
    uint64_t bo = 0;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &bo, NULL) == NVMTL_NATIVE_OK);
    uint32_t valid_ib[2];
    uint32_t valid_dw = fill_nop_ib(valid_ib, 1u, 0x77u);
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = valid_ib; sd.ib_dwords = valid_dw;
    sd.n_bo_handles = 1u;
    sd.bo_handles = NULL;
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    uint64_t inv_bo_b = ss.reject_invalid_bo;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_INVALID);
    uint64_t many[5] = { bo, bo, bo, bo, bo };
    sd.bo_handles = many;
    sd.n_bo_handles = 5u; /* > max_pinned_bos 4 */
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_OVERFLOW);
    uint64_t stale = 0x123456789ABCDEF0ull;
    sd.bo_handles = &stale;
    sd.n_bo_handles = 1u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_STALE);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.reject_invalid_bo == inv_bo_b + 3u);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_GFX) == 2ull);
    nvmtl_native_device_stats dst;
    nvmtl_native_device_get_stats(dev, &dst);
    CHECK(dst.total_pins == 0u);

    /* Valid submission pins BO; a transport submit failure rolls back pin, slot and sequence. */
    sd.bo_handles = &bo;
    sd.n_bo_handles = 1u;
    sd.callback = test_cb;
    sd.user_ctx = &g_log;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK);
    CHECK(seq == 3ull);
    nvmtl_native_bo_info bi;
    CHECK(nvmtl_native_device_bo_get(dev, bo, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 1u);
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, 3ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_retired == 1u && g_log.count == 1 && g_log.seq[0] == 3ull);
    CHECK(nvmtl_native_device_bo_get(dev, bo, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 0u);

    uint64_t submits_before = m.total_submits;
    m.fail_submit = 1;
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    uint64_t pins_acq_b = ss.pins_acquired;
    uint64_t pins_rel_b = ss.pins_released;
    uint64_t fail_tr_b = ss.submits_fail_transport;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_ERR_TRANSPORT);
    CHECK(seq == 0ull);
    m.fail_submit = 0;
    CHECK(m.total_submits == submits_before);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_GFX) == 3ull);
    CHECK(nvmtl_native_device_bo_get(dev, bo, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 0u);
    nvmtl_native_device_get_stats(dev, &dst);
    CHECK(dst.total_pins == 0u);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.submits_fail_transport == fail_tr_b + 1u);
    /* Rolled-back pins are not counted as acquired/released scheduler pins. */
    CHECK(ss.pins_acquired == pins_acq_b && ss.pins_released == pins_rel_b);
    /* Next successful submit gets seq 4 (failed attempt consumed no sequence). */
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK);
    CHECK(seq == 4ull);
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, 4ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);

    CHECK(nvmtl_native_device_bo_unref(dev, bo) == NVMTL_NATIVE_OK);
    nvmtl_native_cmdsched_destroy(sched);
    nvmtl_native_device_destroy(dev);
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);
}

/* ---- Test 8: deferred retirement, callbacks FIFO, out-of-order/batched completions, IOSurface pinning ---------- */

static void test_cmdsched_retirement_callbacks_out_of_order(void)
{
    nvmtl_native_mock_transport m;
    nvmtl_native_device *dev = NULL;
    nvmtl_native_cmdsched *sched = make_sched(&m, &dev, 8u, 64u, 8u, 8u, 3u);
    if (!sched) return;
    reset_log();

    uint64_t ba = 0, bb = 0, bc = 0, bi_os = 0;
    nvmtl_native_bo_info ia, ib_info, ic, ios;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &ba, &ia) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &bb, &ib_info) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &bc, &ic) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_import_iosurface(dev, 0xBEEFu, 4096, 0, 0, &bi_os, &ios) == NVMTL_NATIVE_OK);

    uint32_t nib[8];
    uint32_t nib_dw = fill_nop_ib(nib, 1u, 0x99u);
    uint64_t s1 = 0, s2 = 0, s3 = 0, c1 = 0, c2 = 0;
    nvmtl_native_submit_desc sd;

    /* GFX seq 1: BO A; GFX seq 2: BO B; GFX seq 3: BO A + B. */
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = nib; sd.ib_dwords = nib_dw;
    sd.bo_handles = &ba; sd.n_bo_handles = 1u;
    sd.callback = test_cb; sd.user_ctx = &g_log;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &s1) == NVMTL_NATIVE_OK && s1 == 1ull);

    sd.bo_handles = &bb;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &s2) == NVMTL_NATIVE_OK && s2 == 2ull);

    uint64_t ab[2] = { ba, bb };
    sd.bo_handles = ab; sd.n_bo_handles = 2u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &s3) == NVMTL_NATIVE_OK && s3 == 3ull);

    /* COMPUTE seq 1: BO C; COMPUTE seq 2: imported IOSurface. */
    sd.queue_kind = NVMTL_NATIVE_QUEUE_COMPUTE;
    sd.bo_handles = &bc; sd.n_bo_handles = 1u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &c1) == NVMTL_NATIVE_OK && c1 == 1ull);
    sd.bo_handles = &bi_os; sd.n_bo_handles = 1u;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &c2) == NVMTL_NATIVE_OK && c2 == 2ull);

    nvmtl_native_bo_info gi;
    CHECK(nvmtl_native_device_bo_get(dev, ba, &gi) == NVMTL_NATIVE_OK && gi.pin_count == 2u);
    CHECK(nvmtl_native_device_bo_get(dev, bb, &gi) == NVMTL_NATIVE_OK && gi.pin_count == 2u);
    CHECK(nvmtl_native_device_bo_get(dev, bc, &gi) == NVMTL_NATIVE_OK && gi.pin_count == 1u);
    CHECK(nvmtl_native_device_bo_get(dev, bi_os, &gi) == NVMTL_NATIVE_OK && gi.pin_count == 1u);
    CHECK((gi.flags & NVMTL_NATIVE_BO_IOSURFACE) != 0u && gi.surface_id == 0xBEEFu);

    nvmtl_native_cmdsched_stats ss;
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.pins_acquired == 6u && ss.pins_released == 0u);

    /* Unref while pinned defers physical free until EOP retirement. */
    uint64_t frees_before = m.bo_free_calls;
    CHECK(nvmtl_native_device_bo_unref(dev, ba) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, bb) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, bc) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, bi_os) == NVMTL_NATIVE_OK);
    CHECK(m.bo_free_calls == frees_before);
    CHECK(nvmtl_native_device_bo_get(dev, ba, &gi) == NVMTL_NATIVE_OK && gi.refcount == 0u && gi.pin_count == 2u);
    CHECK(nvmtl_native_device_bo_get(dev, bi_os, &gi) == NVMTL_NATIVE_OK && gi.refcount == 0u && gi.pin_count == 1u);
    CHECK(m.live_bos == 8u); /* 4 user BOs + 4 scheduler BOs */
    /* Double unref of deferred BOs rejected stale, no early free. */
    CHECK(nvmtl_native_device_bo_unref(dev, ba) == NVMTL_NATIVE_ERR_STALE);
    CHECK(nvmtl_native_device_bo_unref(dev, bi_os) == NVMTL_NATIVE_ERR_STALE);
    CHECK(m.bo_free_calls == frees_before);

    /* Batched completion GFX 1..2 while COMPUTE still pending. */
    nvmtl_native_poll_result pr;
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, 2ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_completed_seq == 2ull && pr.gfx_retired == 2u && pr.callbacks_invoked == 2u);
    CHECK(pr.compute_completed_seq == 0ull && pr.compute_retired == 0u);
    CHECK(g_log.count == 2 && g_log.queue[0] == NVMTL_NATIVE_QUEUE_GFX && g_log.seq[0] == 1ull);
    CHECK(g_log.queue[1] == NVMTL_NATIVE_QUEUE_GFX && g_log.seq[1] == 2ull);
    CHECK(g_log.order_errors == 0);
    /* A still pinned by seq 3, B still pinned by seq 3; neither physically freed yet. */
    CHECK(m.bo_free_calls == frees_before);
    CHECK(nvmtl_native_device_bo_get(dev, ba, &gi) == NVMTL_NATIVE_OK && gi.pin_count == 1u && gi.refcount == 0u);
    CHECK(nvmtl_native_device_bo_get(dev, bb, &gi) == NVMTL_NATIVE_OK && gi.pin_count == 1u && gi.refcount == 0u);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.pins_acquired == 6u && ss.pins_released == 2u && ss.completed_submissions == 2u);

    /* Out-of-order across queues: complete COMPUTE seq 1 while GFX seq 3 pending. C retires and frees. */
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_COMPUTE, 1ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_completed_seq == 2ull && pr.gfx_retired == 0u);
    CHECK(pr.compute_completed_seq == 1ull && pr.compute_retired == 1u && pr.callbacks_invoked == 1u);
    CHECK(g_log.count == 3 && g_log.queue[2] == NVMTL_NATIVE_QUEUE_COMPUTE && g_log.seq[2] == 1ull);
    CHECK(g_log.order_errors == 0);
    CHECK(m.bo_free_calls == frees_before + 1u); /* BO C physically freed */
    CHECK(nvmtl_native_device_bo_get(dev, bc, NULL) == NVMTL_NATIVE_ERR_STALE);
    CHECK(m.live_bos == 7u);

    /* wait_seq GFX 3 succeeds via forward-progress mock; retires seq 3 and frees A + B. */
    m.wait_completes_pending = 1;
    CHECK(nvmtl_native_cmdsched_wait_seq(sched, NVMTL_NATIVE_QUEUE_GFX, 3ull, 5000ull) == NVMTL_NATIVE_OK);
    m.wait_completes_pending = 0;
    CHECK(nvmtl_native_cmdsched_completed_seq(sched, NVMTL_NATIVE_QUEUE_GFX) == 3ull);
    CHECK(g_log.count == 4 && g_log.queue[3] == NVMTL_NATIVE_QUEUE_GFX && g_log.seq[3] == 3ull);
    CHECK(m.bo_free_calls == frees_before + 3u); /* A and B now physically freed */
    CHECK(nvmtl_native_device_bo_get(dev, ba, NULL) == NVMTL_NATIVE_ERR_STALE);
    CHECK(nvmtl_native_device_bo_get(dev, bb, NULL) == NVMTL_NATIVE_ERR_STALE);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.pins_acquired == 6u && ss.pins_released == 5u);
    CHECK(ss.wait_ok == 1u && ss.wait_timeouts == 0u && ss.wait_errors == 0u);

    /* Complete COMPUTE seq 2: IOSurface import pin released and freed at EOP. */
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_COMPUTE, 2ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.compute_completed_seq == 2ull && pr.compute_retired == 1u && pr.callbacks_invoked == 1u);
    CHECK(g_log.count == 5 && g_log.queue[4] == NVMTL_NATIVE_QUEUE_COMPUTE && g_log.seq[4] == 2ull);
    CHECK(m.bo_free_calls == frees_before + 4u);
    CHECK(nvmtl_native_device_bo_get(dev, bi_os, NULL) == NVMTL_NATIVE_ERR_STALE);
    CHECK(nvmtl_native_mock_find_bo_va(&m, ios.gpu_va) == NULL);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.pins_acquired == 6u && ss.pins_released == 6u);
    CHECK(ss.retire_unpin_errors == 0u && ss.retire_slot_errors == 0u);

    /* Idle poll retires nothing. */
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_retired == 0u && pr.compute_retired == 0u && pr.callbacks_invoked == 0u);

    nvmtl_native_cmdsched_destroy(sched);
    nvmtl_native_device_destroy(dev);
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);
}

/* ---- Test 9: cross-queue dependency ordering ------------------------------------------------------------------- */

static void test_cmdsched_dependency_ordering(void)
{
    nvmtl_native_mock_transport m;
    nvmtl_native_device *dev = NULL;
    nvmtl_native_cmdsched *sched = make_sched(&m, &dev, 4u, 64u, 4u, 4u, 4u);
    if (!sched) return;
    reset_log();

    uint64_t bo_a = 0, bo_c = 0;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &bo_a, NULL) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &bo_c, NULL) == NVMTL_NATIVE_OK);

    uint32_t ib[8];
    uint32_t ib_dw = fill_nop_ib(ib, 1u, 0x1234u);
    nvmtl_native_submit_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = ib; sd.ib_dwords = ib_dw;
    sd.bo_handles = &bo_a; sd.n_bo_handles = 1u;
    sd.callback = test_cb; sd.user_ctx = &g_log;
    uint64_t gfx_seq = 0;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &gfx_seq) == NVMTL_NATIVE_OK && gfx_seq == 1ull);
    /* Defer BO A free until GFX seq 1 retires inside the dependency wait. */
    CHECK(nvmtl_native_device_bo_unref(dev, bo_a) == NVMTL_NATIVE_OK);

    /* Invalid dependency descriptors reject without consuming seq or touching transport. */
    nvmtl_native_submit_desc ds;
    memset(&ds, 0, sizeof(ds));
    ds.queue_kind = NVMTL_NATIVE_QUEUE_COMPUTE;
    ds.ib = ib; ds.ib_dwords = ib_dw;
    ds.bo_handles = &bo_c; ds.n_bo_handles = 1u;
    ds.callback = test_cb; ds.user_ctx = &g_log;
    ds.has_dependency = 1;
    ds.dep_queue = NVMTL_NATIVE_QUEUE_COMPUTE; ds.dep_seq = 1ull; /* same queue */
    uint64_t cseq = 777ull;
    CHECK(nvmtl_native_cmdsched_submit(sched, &ds, &cseq) == NVMTL_NATIVE_ERR_INVALID);
    ds.dep_queue = (nvmtl_native_queue_kind)9; ds.dep_seq = 1ull;
    CHECK(nvmtl_native_cmdsched_submit(sched, &ds, &cseq) == NVMTL_NATIVE_ERR_INVALID);
    ds.dep_queue = NVMTL_NATIVE_QUEUE_GFX; ds.dep_seq = 0ull;
    CHECK(nvmtl_native_cmdsched_submit(sched, &ds, &cseq) == NVMTL_NATIVE_ERR_INVALID);
    ds.dep_queue = NVMTL_NATIVE_QUEUE_GFX; ds.dep_seq = 2ull; /* not submitted yet */
    CHECK(nvmtl_native_cmdsched_submit(sched, &ds, &cseq) == NVMTL_NATIVE_ERR_INVALID);
    CHECK(cseq == 0ull);
    nvmtl_native_cmdsched_stats ss;
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.reject_dependency == 4u && ss.submits_rejected == 4u);
    CHECK(m.total_submits == 1u);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_COMPUTE) == 0ull);
    CHECK(m.live_bos == 6u); /* 2 user BOs + 4 scheduler ring/fence BOs */

    /* Dependency timeout (mock does not complete pending targets): below threshold -> TIMEOUT, no submit. */
    m.wait_completes_pending = 0;
    ds.dep_queue = NVMTL_NATIVE_QUEUE_GFX;
    ds.dep_seq = 1ull;
    ds.dep_timeout_ns = 500ull;
    CHECK(nvmtl_native_cmdsched_submit(sched, &ds, &cseq) == NVMTL_NATIVE_ERR_TIMEOUT);
    CHECK(cseq == 0ull);
    CHECK(m.total_submits == 1u);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_COMPUTE) == 0ull);
    nvmtl_native_cmdsched_stats ss2;
    nvmtl_native_cmdsched_get_stats(sched, &ss2);
    CHECK(ss2.reject_dependency == 5u && ss2.submits_rejected == 5u);
    CHECK(ss2.wait_timeouts == 1u && ss2.wait_ok == 0u);
    nvmtl_native_queue_info gi;
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gi) == NVMTL_NATIVE_OK);
    CHECK(gi.consecutive_timeouts == 1u);
    nvmtl_native_bo_info bi;
    CHECK(nvmtl_native_device_bo_get(dev, bo_c, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 0u);
    nvmtl_native_hang_diag diag;
    CHECK(nvmtl_native_cmdsched_get_hang_diag(sched, &diag) == 0);
    CHECK(!nvmtl_native_cmdsched_is_quarantined(sched));
    /* Callback for GFX seq 1 still not invoked; BO A still pinned/deferred. */
    CHECK(g_log.count == 0);
    CHECK(nvmtl_native_device_bo_get(dev, bo_a, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 1u && bi.refcount == 0u);

    /* Forward progress during dependency wait: completes GFX seq 1, retires callback and frees BO A,
     * resets the timeout streak, then submits COMPUTE seq 1 after GFX seq 1 in the submit log. */
    m.wait_completes_pending = 1;
    ds.dep_timeout_ns = 0ull; /* uses scheduler default */
    CHECK(nvmtl_native_cmdsched_submit(sched, &ds, &cseq) == NVMTL_NATIVE_OK);
    CHECK(cseq == 1ull);
    m.wait_completes_pending = 0;
    CHECK(m.total_submits == 2u);
    const nvmtl_native_mock_submit *ms0 = nvmtl_native_mock_submit_nth(&m, 0);
    const nvmtl_native_mock_submit *ms1 = nvmtl_native_mock_submit_nth(&m, 1);
    CHECK(ms0 && ms1);
    if (ms0 && ms1) {
        CHECK(ms0->queue_kind == NVMTL_NATIVE_QUEUE_GFX && ms0->fence_seq == 1ull);
        CHECK(ms1->queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE && ms1->fence_seq == 1ull);
    }
    CHECK(nvmtl_native_cmdsched_completed_seq(sched, NVMTL_NATIVE_QUEUE_GFX) == 1ull);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_COMPUTE) == 1ull);
    CHECK(g_log.count == 1 && g_log.queue[0] == NVMTL_NATIVE_QUEUE_GFX && g_log.seq[0] == 1ull);
    CHECK(nvmtl_native_device_bo_get(dev, bo_a, NULL) == NVMTL_NATIVE_ERR_STALE); /* freed on GFX retirement */
    CHECK(nvmtl_native_device_bo_get(dev, bo_c, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 1u);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gi) == NVMTL_NATIVE_OK);
    CHECK(gi.consecutive_timeouts == 0u);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.dependencies_waited == 1u);
    CHECK(ss.wait_ok == 1u && ss.wait_timeouts == 1u);

    /* Finish COMPUTE seq 1 and poll (retires callback, releases/pins BO C). */
    nvmtl_native_poll_result pr;
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_COMPUTE, 1ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, 1ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.compute_retired == 1u && g_log.count == 2 && g_log.queue[1] == NVMTL_NATIVE_QUEUE_COMPUTE);
    CHECK(g_log.seq[1] == 1ull && g_log.order_errors == 0);
    CHECK(nvmtl_native_device_bo_get(dev, bo_c, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 0u);

    /* Dependency already completed: no wait call needed, submits immediately. */
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.bo_handles = NULL; sd.n_bo_handles = 0u;
    uint64_t gseq2 = 0;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &gseq2) == NVMTL_NATIVE_OK && gseq2 == 2ull);
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, 2ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_completed_seq(sched, NVMTL_NATIVE_QUEUE_GFX) == 2ull);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    uint64_t waits_ok_before = ss.wait_ok;
    ds.dep_queue = NVMTL_NATIVE_QUEUE_GFX;
    ds.dep_seq = 2ull; /* already completed */
    ds.bo_handles = NULL; ds.n_bo_handles = 0u;
    uint64_t cseq2 = 0;
    CHECK(nvmtl_native_cmdsched_submit(sched, &ds, &cseq2) == NVMTL_NATIVE_OK && cseq2 == 2ull);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.dependencies_waited == 2u);
    CHECK(ss.wait_ok == waits_ok_before); /* completed dependency resolved without a wait */
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_COMPUTE, 2ull) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.compute_retired == 1u);

    CHECK(nvmtl_native_device_bo_unref(dev, bo_c) == NVMTL_NATIVE_OK);
    nvmtl_native_cmdsched_destroy(sched);
    nvmtl_native_device_destroy(dev);
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);
}

/* ---- Test 10: hang timeout diagnostics, fail-closed quarantine, clean shutdown --------------------------------- */

static void test_cmdsched_hang_timeout_quarantine(void)
{
    nvmtl_native_mock_transport m;
    nvmtl_native_device *dev = NULL;
    nvmtl_native_cmdsched *sched = make_sched(&m, &dev, 4u, 64u, 4u, 4u, 2u);
    if (!sched) return;
    reset_log();

    uint64_t bo = 0, ios_h = 0;
    nvmtl_native_bo_info bo_info, ios_info;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, NVMTL_NATIVE_BO_CPU_MAPPED, &bo, &bo_info) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_import_iosurface(dev, 0x777u, 8192, 0, 0, &ios_h, &ios_info) == NVMTL_NATIVE_OK);

    nvmtl_native_queue_info gfx, comp;
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gfx) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_COMPUTE, &comp) == NVMTL_NATIVE_OK);

    uint32_t ib[8];
    uint32_t ib_dw = fill_nop_ib(ib, 1u, 0xDEADu);
    uint64_t bop[2] = { bo, ios_h };
    nvmtl_native_submit_desc sd;
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = ib; sd.ib_dwords = ib_dw;
    sd.bo_handles = bop; sd.n_bo_handles = 2u;
    sd.callback = test_cb; sd.user_ctx = &g_log;
    uint64_t gseq = 0;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &gseq) == NVMTL_NATIVE_OK && gseq == 1ull);

    /* A pending compute submission with no BOs too; destroy must cleanly cancel it. */
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_COMPUTE;
    sd.ib = ib; sd.ib_dwords = ib_dw;
    sd.callback = test_cb; sd.user_ctx = &g_log;
    uint64_t cseq = 0;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &cseq) == NVMTL_NATIVE_OK && cseq == 1ull);

    /* Defer user BOs until EOP; pins keep them alive. */
    CHECK(nvmtl_native_device_bo_unref(dev, bo) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_device_bo_unref(dev, ios_h) == NVMTL_NATIVE_OK);
    nvmtl_native_bo_info bi;
    CHECK(nvmtl_native_device_bo_get(dev, bo, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 1u && bi.refcount == 0u);
    CHECK(nvmtl_native_device_bo_get(dev, ios_h, &bi) == NVMTL_NATIVE_OK && bi.pin_count == 1u && bi.refcount == 0u);

    nvmtl_native_device_stats dst;
    nvmtl_native_device_get_stats(dev, &dst);
    CHECK(dst.active_bos == 6u && dst.total_pins == 2u);

    /* First timeout: below threshold, no quarantine, no diagnostic. */
    nvmtl_native_hang_diag diag;
    CHECK(nvmtl_native_cmdsched_wait_seq(sched, NVMTL_NATIVE_QUEUE_GFX, 1ull, 1000ull)
          == NVMTL_NATIVE_ERR_TIMEOUT);
    CHECK(!nvmtl_native_cmdsched_is_quarantined(sched));
    CHECK(!nvmtl_native_device_is_quarantined(dev));
    CHECK(nvmtl_native_cmdsched_get_hang_diag(sched, &diag) == 0);
    CHECK(diag.failure_reason == NVMTL_NATIVE_HANG_REASON_NONE && diag.stuck_ib_va == 0ull);
    CHECK(m.reset_calls == 0u);
    nvmtl_native_cmdsched_stats ss;
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.wait_timeouts == 1u && ss.hang_quarantines == 0u);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gfx) == NVMTL_NATIVE_OK);
    CHECK(gfx.consecutive_timeouts == 1u);

    /* Second consecutive timeout hits threshold 2: capture diag, latch quarantine, notify transport. */
    CHECK(nvmtl_native_cmdsched_wait_seq(sched, NVMTL_NATIVE_QUEUE_GFX, 1ull, 1000ull)
          == NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(nvmtl_native_cmdsched_is_quarantined(sched));
    CHECK(nvmtl_native_device_is_quarantined(dev));
    CHECK(nvmtl_native_cmdsched_get_hang_diag(sched, &diag) == 1);
    CHECK(diag.queue_kind == NVMTL_NATIVE_QUEUE_GFX);
    CHECK(diag.wait_target_seq == 1ull);
    CHECK(diag.last_submitted_seq == 1ull);
    CHECK(diag.last_completed_seq == 0ull);
    CHECK(diag.stuck_submit_seq == 1ull);
    CHECK(diag.stuck_ib_va == gfx.ring_va);
    CHECK(diag.stuck_ib_va != 0ull);
    CHECK(diag.stuck_ib_dwords == ib_dw + NVMTL_NATIVE_EOP_FENCE_DWORDS);
    CHECK(diag.stuck_ib_slot == 0u);
    CHECK(diag.pinned_bo_count == 2u);
    CHECK(diag.pending_pinned_total == 2u);
    CHECK(diag.consecutive_timeouts == 2u);
    CHECK(diag.timeout_threshold == 2u);
    CHECK(diag.timeout_ns == 1000ull);
    CHECK(diag.failure_status == NVMTL_NATIVE_ERR_TIMEOUT);
    CHECK(diag.failure_reason == NVMTL_NATIVE_HANG_REASON_WAIT_TIMEOUT);
    CHECK(diag.failure_reason_text[0] != '\0');
    CHECK(strstr(diag.failure_reason_text, "/") == NULL);
    CHECK(strstr(diag.failure_reason_text, "\\") == NULL);
    CHECK(strcmp(nvmtl_native_hang_reason_name(diag.failure_reason), "WAIT_TIMEOUT") == 0);
    CHECK(m.reset_calls == 1u && m.reset_queue_count[NVMTL_NATIVE_QUEUE_GFX] == 1u);
    CHECK(m.last_reset_queue == NVMTL_NATIVE_QUEUE_GFX);
    CHECK(m.last_reset_reason == NVMTL_NATIVE_FAULT_REASON_WAIT_TIMEOUT);
    CHECK(m.last_reset_reason == 4u);
    nvmtl_native_device_get_stats(dev, &dst);
    CHECK(dst.quarantined == 1u && dst.device_lost_count == 1u && dst.quarantine_events == 1u);
    CHECK(dst.last_fault_queue == NVMTL_NATIVE_QUEUE_GFX);
    CHECK(dst.last_fault_reason == NVMTL_NATIVE_FAULT_REASON_WAIT_TIMEOUT);
    CHECK(dst.total_pins == 2u);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.wait_timeouts == 2u && ss.hang_quarantines == 1u);
    CHECK(ss.post_quarantine_rejects == 0u);

    /* Every subsequent alloc/submit/query/wait fails closed DEVICE_LOST without transport growth. */
    uint64_t submits_before = m.total_submits;
    uint64_t allocs_before = m.total_bo_allocs;
    uint64_t imports_before = m.total_imports;
    uint64_t hnew = 0;
    CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &hnew, NULL) == NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(nvmtl_native_device_bo_import_iosurface(dev, 5u, 4096, 0, 0, &hnew, NULL) == NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(nvmtl_native_device_bo_pin(dev, ios_h) == NVMTL_NATIVE_ERR_DEVICE_LOST);
    uint64_t dummy_id = 0, dummy_completed = 0;
    CHECK(nvmtl_native_device_submit_ib(dev, NVMTL_NATIVE_QUEUE_GFX, gfx.ring_va,
                                        ib_dw + 8u, gfx.fence_va, 2ull, &dummy_id)
          == NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(nvmtl_native_device_query_fence(dev, NVMTL_NATIVE_QUEUE_GFX, gfx.fence_va, &dummy_completed)
          == NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(nvmtl_native_device_wait_fence(dev, NVMTL_NATIVE_QUEUE_GFX, gfx.fence_va, 1ull, 1ull)
          == NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(m.total_submits == submits_before && m.total_bo_allocs == allocs_before &&
          m.total_imports == imports_before);
    CHECK(m.reset_calls == 1u); /* no extra reset notification on rejected calls */

    uint64_t qseq = 0;
    memset(&sd, 0, sizeof(sd));
    sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
    sd.ib = ib; sd.ib_dwords = ib_dw;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &qseq) == NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(qseq == 0ull);
    sd.queue_kind = NVMTL_NATIVE_QUEUE_COMPUTE;
    CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &qseq) == NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(nvmtl_native_cmdsched_wait_seq(sched, NVMTL_NATIVE_QUEUE_GFX, 1ull, 100ull)
          == NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(nvmtl_native_cmdsched_wait_seq(sched, NVMTL_NATIVE_QUEUE_COMPUTE, 1ull, 100ull)
          == NVMTL_NATIVE_ERR_DEVICE_LOST);
    nvmtl_native_poll_result pr;
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_ERR_DEVICE_LOST);
    CHECK(m.total_submits == submits_before);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_GFX) == 1ull);
    CHECK(nvmtl_native_cmdsched_last_submitted_seq(sched, NVMTL_NATIVE_QUEUE_COMPUTE) == 1ull);
    CHECK(nvmtl_native_cmdsched_quarantine(sched, NVMTL_NATIVE_QUEUE_GFX, 4u)
          == NVMTL_NATIVE_ERR_DEVICE_LOST);
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.reject_quarantined == 2u);
    CHECK(ss.post_quarantine_rejects >= 5u);
    /* First diagnostic snapshot is preserved (not overwritten by later rejected calls). */
    nvmtl_native_hang_diag diag2;
    CHECK(nvmtl_native_cmdsched_get_hang_diag(sched, &diag2) == 1);
    CHECK(diag2.queue_kind == NVMTL_NATIVE_QUEUE_GFX && diag2.wait_target_seq == 1ull);
    CHECK(memcmp(&diag, &diag2, sizeof(diag)) == 0);

    /* Clean shutdown under quarantine: destroy releases every pin/ring/fence BO exactly once, no leaks. */
    nvmtl_native_cmdsched_destroy(sched);
    sched = NULL;
    nvmtl_native_device_get_stats(dev, &dst);
    CHECK(dst.total_pins == 0u);
    CHECK(dst.active_bos == 0u);
    CHECK(dst.wired_bytes_current == 0u && dst.vram_bytes_current == 0u);
    CHECK(m.live_bos == 0u);
    CHECK(g_log.count == 0); /* pending callbacks cancelled by destroy, never invoked */
    /* Handles are physically gone; stale cleanup rejects without double-free. */
    uint64_t free_ok_before = dst.bo_free_ok;
    CHECK(nvmtl_native_device_bo_unref(dev, bo) == NVMTL_NATIVE_ERR_STALE);
    CHECK(nvmtl_native_device_bo_unpin(dev, ios_h) == NVMTL_NATIVE_ERR_STALE);
    nvmtl_native_device_get_stats(dev, &dst);
    CHECK(dst.bo_free_ok == free_ok_before);
    CHECK(dst.bo_free_stale_reject == 1u);
    nvmtl_native_device_destroy(dev);
    CHECK(m.live_bos == 0u);
    nvmtl_native_mock_cleanup(&m);
}

/* ---- Test 11: threshold=1, explicit quarantine, external quarantine, device-level quarantine -------------------- */

static void test_quarantine_variants(void)
{
    /* Threshold = 1 trips on the very first timeout. */
    {
        nvmtl_native_mock_transport m;
        nvmtl_native_device *dev = NULL;
        nvmtl_native_cmdsched *sched = make_sched(&m, &dev, 2u, 64u, 4u, 2u, 1u);
        if (sched) {
            uint32_t ib[4];
            uint32_t dw = fill_nop_ib(ib, 1u, 0x10u);
            nvmtl_native_submit_desc sd;
            memset(&sd, 0, sizeof(sd));
            sd.queue_kind = NVMTL_NATIVE_QUEUE_COMPUTE;
            sd.ib = ib; sd.ib_dwords = dw;
            uint64_t seq = 0;
            CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK && seq == 1ull);
            CHECK(nvmtl_native_cmdsched_wait_seq(sched, NVMTL_NATIVE_QUEUE_COMPUTE, 1ull, 42ull)
                  == NVMTL_NATIVE_ERR_DEVICE_LOST);
            nvmtl_native_hang_diag diag;
            CHECK(nvmtl_native_cmdsched_get_hang_diag(sched, &diag) == 1);
            CHECK(diag.queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE);
            CHECK(diag.consecutive_timeouts == 1u && diag.timeout_threshold == 1u);
            CHECK(diag.timeout_ns == 42ull);
            CHECK(diag.failure_reason == NVMTL_NATIVE_HANG_REASON_WAIT_TIMEOUT);
            CHECK(diag.stuck_ib_va != 0ull && diag.stuck_ib_dwords == dw + 8u);
            CHECK(m.reset_calls == 1u && m.last_reset_queue == NVMTL_NATIVE_QUEUE_COMPUTE);
            CHECK(m.last_reset_reason == NVMTL_NATIVE_FAULT_REASON_WAIT_TIMEOUT);
            nvmtl_native_cmdsched_destroy(sched);
            nvmtl_native_device_destroy(dev);
            CHECK(m.live_bos == 0u);
        }
        nvmtl_native_mock_cleanup(&m);
    }

    /* Explicit scheduler quarantine captures explicit diag, latches device, blocks later calls. */
    {
        nvmtl_native_mock_transport m;
        nvmtl_native_device *dev = NULL;
        nvmtl_native_cmdsched *sched = make_sched(&m, &dev, 2u, 64u, 4u, 2u, 3u);
        if (sched) {
            uint32_t ib[4];
            uint32_t dw = fill_nop_ib(ib, 1u, 0x20u);
            nvmtl_native_submit_desc sd;
            memset(&sd, 0, sizeof(sd));
            sd.queue_kind = NVMTL_NATIVE_QUEUE_COMPUTE;
            sd.ib = ib; sd.ib_dwords = dw;
            uint64_t seq = 0;
            CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &seq) == NVMTL_NATIVE_OK && seq == 1ull);
            CHECK(nvmtl_native_cmdsched_quarantine(sched, NVMTL_NATIVE_QUEUE_COMPUTE,
                                                   NVMTL_NATIVE_FAULT_REASON_HANG_STAGE2)
                  == NVMTL_NATIVE_OK);
            CHECK(nvmtl_native_cmdsched_is_quarantined(sched));
            CHECK(nvmtl_native_device_is_quarantined(dev));
            nvmtl_native_hang_diag diag;
            CHECK(nvmtl_native_cmdsched_get_hang_diag(sched, &diag) == 1);
            CHECK(diag.queue_kind == NVMTL_NATIVE_QUEUE_COMPUTE);
            CHECK(diag.last_submitted_seq == 1ull && diag.stuck_submit_seq == 1ull);
            CHECK(diag.failure_reason == NVMTL_NATIVE_HANG_REASON_EXPLICIT);
            CHECK(diag.failure_status == NVMTL_NATIVE_ERR_DEVICE_LOST);
            CHECK(m.reset_calls == 1u && m.last_reset_queue == NVMTL_NATIVE_QUEUE_COMPUTE);
            CHECK(m.last_reset_reason == NVMTL_NATIVE_FAULT_REASON_HANG_STAGE2);
            nvmtl_native_device_stats dst;
            nvmtl_native_device_get_stats(dev, &dst);
            CHECK(dst.quarantined == 1u && dst.device_lost_count == 1u && dst.quarantine_events == 1u);
            CHECK(nvmtl_native_cmdsched_quarantine(sched, NVMTL_NATIVE_QUEUE_COMPUTE,
                                                   NVMTL_NATIVE_FAULT_REASON_HANG_STAGE2)
                  == NVMTL_NATIVE_ERR_DEVICE_LOST);
            nvmtl_native_cmdsched_stats ss;
            nvmtl_native_cmdsched_get_stats(sched, &ss);
            CHECK(ss.hang_quarantines == 1u && ss.post_quarantine_rejects == 1u);
            nvmtl_native_cmdsched_destroy(sched);
            nvmtl_native_device_destroy(dev);
            CHECK(m.live_bos == 0u);
        }
        nvmtl_native_mock_cleanup(&m);
    }

    /* Direct device quarantine: idempotent latch, blocks alloc/submit, cleanup remains possible. */
    {
        nvmtl_native_mock_transport m;
        nvmtl_native_mock_init(&m);
        nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&m);
        nvmtl_native_device_config cfg;
        nvmtl_native_device_config_init(&cfg, ops);
        nvmtl_native_device *dev = NULL;
        CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_OK);
        uint64_t h = 0;
        nvmtl_native_bo_info hi;
        CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &h, &hi) == NVMTL_NATIVE_OK);
        CHECK(nvmtl_native_device_quarantine(dev, NVMTL_NATIVE_QUEUE_GFX, NVMTL_NATIVE_FAULT_REASON_TRANSPORT)
              == NVMTL_NATIVE_OK);
        CHECK(nvmtl_native_device_is_quarantined(dev));
        CHECK(nvmtl_native_device_quarantine(dev, NVMTL_NATIVE_QUEUE_COMPUTE, NVMTL_NATIVE_FAULT_REASON_SOFT_RESET)
              == NVMTL_NATIVE_OK);
        nvmtl_native_device_stats dst;
        nvmtl_native_device_get_stats(dev, &dst);
        CHECK(dst.device_lost_count == 1u && dst.quarantine_events == 2u);
        CHECK(dst.last_fault_queue == NVMTL_NATIVE_QUEUE_COMPUTE && dst.last_fault_reason == NVMTL_NATIVE_FAULT_REASON_SOFT_RESET);
        CHECK(m.reset_calls == 2u && m.reset_queue_count[NVMTL_NATIVE_QUEUE_GFX] == 1u &&
              m.reset_queue_count[NVMTL_NATIVE_QUEUE_COMPUTE] == 1u);
        uint64_t h2 = 0;
        CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &h2, NULL) == NVMTL_NATIVE_ERR_DEVICE_LOST);
        uint64_t sid = 0;
        CHECK(nvmtl_native_device_submit_ib(dev, NVMTL_NATIVE_QUEUE_GFX, hi.gpu_va, 2u, hi.gpu_va + 8ull, 1ull, &sid)
              == NVMTL_NATIVE_ERR_DEVICE_LOST);
        nvmtl_native_device_get_stats(dev, &dst);
        CHECK(dst.post_quarantine_rejects >= 2u);
        /* Cleanup allowed: unref and destroy still free the BO. */
        CHECK(nvmtl_native_device_bo_unref(dev, h) == NVMTL_NATIVE_OK);
        CHECK(m.live_bos == 0u);
        nvmtl_native_device_destroy(dev);
        CHECK(m.live_bos == 0u);
        nvmtl_native_mock_cleanup(&m);
    }

    /* Scheduler created on an externally quarantined device rejects create with DEVICE_LOST (no leak). */
    {
        nvmtl_native_mock_transport m;
        nvmtl_native_mock_init(&m);
        nvmtl_native_transport_ops ops = nvmtl_native_mock_ops(&m);
        nvmtl_native_device_config cfg;
        nvmtl_native_device_config_init(&cfg, ops);
        nvmtl_native_device *dev = NULL;
        CHECK(nvmtl_native_device_create(&cfg, &dev) == NVMTL_NATIVE_OK);
        CHECK(nvmtl_native_device_quarantine(dev, NVMTL_NATIVE_QUEUE_GFX, NVMTL_NATIVE_FAULT_REASON_TRANSPORT)
              == NVMTL_NATIVE_OK);
        nvmtl_native_cmdsched_config scfg;
        memset(&scfg, 0, sizeof(scfg));
        scfg.device = dev;
        nvmtl_native_cmdsched *sched = NULL;
        CHECK(nvmtl_native_cmdsched_create(&scfg, &sched) == NVMTL_NATIVE_ERR_DEVICE_LOST);
        CHECK(sched == NULL);
        CHECK(m.live_bos == 0u);
        nvmtl_native_device_destroy(dev);
        CHECK(m.live_bos == 0u);
        nvmtl_native_mock_cleanup(&m);
    }

    /* External quarantine after scheduler creation fails closed and still cleans up. */
    {
        nvmtl_native_mock_transport m;
        nvmtl_native_device *dev = NULL;
        nvmtl_native_cmdsched *sched = make_sched(&m, &dev, 2u, 64u, 4u, 2u, 2u);
        if (sched) {
            uint64_t gseq = 0;
            nvmtl_native_submit_desc sd;
            memset(&sd, 0, sizeof(sd));
            uint32_t ib[4];
            uint32_t dw = fill_nop_ib(ib, 1u, 0x30u);
            sd.queue_kind = NVMTL_NATIVE_QUEUE_GFX;
            sd.ib = ib; sd.ib_dwords = dw;
            CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &gseq) == NVMTL_NATIVE_OK);
            CHECK(nvmtl_native_device_quarantine(dev, NVMTL_NATIVE_QUEUE_GFX, NVMTL_NATIVE_FAULT_REASON_TRANSPORT)
                  == NVMTL_NATIVE_OK);
            CHECK(nvmtl_native_cmdsched_is_quarantined(sched));
            CHECK(nvmtl_native_cmdsched_submit(sched, &sd, &gseq) == NVMTL_NATIVE_ERR_DEVICE_LOST);
            nvmtl_native_hang_diag diag;
            CHECK(nvmtl_native_cmdsched_get_hang_diag(sched, &diag) == 1);
            CHECK(diag.failure_reason == NVMTL_NATIVE_HANG_REASON_DEVICE_LOST);
            CHECK(diag.failure_status == NVMTL_NATIVE_ERR_DEVICE_LOST);
            CHECK(diag.queue_kind == NVMTL_NATIVE_QUEUE_GFX);
            nvmtl_native_cmdsched_stats ss;
            nvmtl_native_cmdsched_get_stats(sched, &ss);
            CHECK(ss.hang_quarantines == 1u && ss.reject_quarantined == 1u);
            nvmtl_native_cmdsched_destroy(sched);
            nvmtl_native_device_stats dst;
            nvmtl_native_device_get_stats(dev, &dst);
            CHECK(dst.active_bos == 0u && m.live_bos == 0u);
            nvmtl_native_device_destroy(dev);
            CHECK(m.live_bos == 0u);
        }
        nvmtl_native_mock_cleanup(&m);
    }
}

/* ---- Test 12: high-iteration stress (1000+ ring wraps per test, deferred free, callbacks FIFO) ----------------- */

static void test_cmdsched_stress_ring_wraps(void)
{
    nvmtl_native_mock_transport m;
    nvmtl_native_device *dev = NULL;
    nvmtl_native_cmdsched *sched = make_sched(&m, &dev, 2u, 32u, 4u, 2u, 3u);
    if (!sched) return;
    reset_log();

    const uint32_t ITERS = 1200u;
    uint64_t busy_gfx = 0, busy_comp = 0;
    uint32_t ib[2];
    uint64_t last_seq_gfx = 0, last_seq_comp = 0;

    for (uint32_t i = 0u; i < ITERS; i++) {
        for (uint32_t qi = 0u; qi < 2u; qi++) {
            nvmtl_native_queue_kind qk = (nvmtl_native_queue_kind)qi;
            uint32_t dw = fill_nop_ib(ib, 1u, 0xC0000000u + (qi << 20) + i);
            uint64_t bo_h = 0;
            CHECK(nvmtl_native_device_bo_alloc(dev, 4096, 0, 0, &bo_h, NULL) == NVMTL_NATIVE_OK);
            nvmtl_native_submit_desc sd;
            memset(&sd, 0, sizeof(sd));
            sd.queue_kind = qk;
            sd.ib = ib; sd.ib_dwords = dw;
            sd.bo_handles = &bo_h; sd.n_bo_handles = 1u;
            sd.callback = test_cb; sd.user_ctx = &g_log;
            uint64_t seq = 0;
            if (i >= 2u) {
                /* Both ring slots are still in flight: backpressure must reject without overwriting. */
                nvmtl_native_status brc = nvmtl_native_cmdsched_submit(sched, &sd, &seq);
                CHECK(brc == NVMTL_NATIVE_ERR_BUSY);
                if (qi == 0u) busy_gfx++;
                else busy_comp++;
                CHECK(seq == 0ull);
                /* Retire exactly seq i-1 on this queue to free one slot. */
                CHECK(nvmtl_native_mock_complete_up_to(&m, qk, (uint64_t)(i - 1u)) == NVMTL_NATIVE_OK);
                nvmtl_native_poll_result pr;
                CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
                CHECK((qi == 0u ? pr.gfx_retired : pr.compute_retired) == 1u);
                CHECK(pr.callbacks_invoked == 1u);
            }
            nvmtl_native_status rc = nvmtl_native_cmdsched_submit(sched, &sd, &seq);
            CHECK(rc == NVMTL_NATIVE_OK);
            CHECK(seq == (uint64_t)(i + 1u));
            if (qi == 0u) last_seq_gfx = seq;
            else last_seq_comp = seq;
            /* Drop caller reference immediately: BO stays alive pinned until EOP retirement. */
            CHECK(nvmtl_native_device_bo_unref(dev, bo_h) == NVMTL_NATIVE_OK);
            nvmtl_native_bo_info bi;
            CHECK(nvmtl_native_device_bo_get(dev, bo_h, &bi) == NVMTL_NATIVE_OK);
            CHECK(bi.refcount == 0u && bi.pin_count == 1u);
        }
    }

    /* Finish last two seqs per queue. */
    nvmtl_native_poll_result pr;
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_GFX, ITERS) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_mock_complete_up_to(&m, NVMTL_NATIVE_QUEUE_COMPUTE, ITERS) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_poll_completions(sched, &pr) == NVMTL_NATIVE_OK);
    CHECK(pr.gfx_completed_seq == ITERS && pr.compute_completed_seq == ITERS);
    CHECK(pr.gfx_retired == 2u && pr.compute_retired == 2u && pr.callbacks_invoked == 4u);
    CHECK(g_log.count == (int)(ITERS * 2u));
    CHECK(g_log.order_errors == 0);
    CHECK(busy_gfx == ITERS - 2u && busy_comp == ITERS - 2u);
    CHECK(last_seq_gfx == ITERS && last_seq_comp == ITERS);

    nvmtl_native_cmdsched_stats ss;
    nvmtl_native_cmdsched_get_stats(sched, &ss);
    CHECK(ss.submits_ok == (uint64_t)ITERS * 2ull);
    CHECK(ss.completed_submissions == (uint64_t)ITERS * 2ull);
    CHECK(ss.callbacks_invoked == (uint64_t)ITERS * 2ull);
    CHECK(ss.pins_acquired == (uint64_t)ITERS * 2ull);
    CHECK(ss.pins_released == (uint64_t)ITERS * 2ull);
    CHECK(ss.reject_ring_full == (uint64_t)(ITERS - 2u) * 2ull);
    CHECK(ss.retire_unpin_errors == 0u && ss.retire_slot_errors == 0u);
    CHECK(ss.ring_wraps >= 1000ull); /* 2 slots x 1200 submits x 2 queues => 1200 wraps */
    nvmtl_native_queue_info gi_gfx, gi_comp;
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_GFX, &gi_gfx) == NVMTL_NATIVE_OK);
    CHECK(nvmtl_native_cmdsched_get_queue_info(sched, NVMTL_NATIVE_QUEUE_COMPUTE, &gi_comp) == NVMTL_NATIVE_OK);
    CHECK(ss.ring_wraps == gi_gfx.ring_wraps + gi_comp.ring_wraps);
    CHECK(gi_gfx.completed_seq == ITERS && gi_comp.completed_seq == ITERS);
    CHECK(gi_gfx.active_slot_count == 0u && gi_comp.active_slot_count == 0u);

    nvmtl_native_device_stats dst;
    nvmtl_native_device_get_stats(dev, &dst);
    CHECK(dst.active_bos == 4u); /* only scheduler ring/fence BOs remain */
    CHECK(dst.total_pins == 0u);
    CHECK(dst.bo_alloc_ok == (uint64_t)ITERS * 2ull + 4ull);
    CHECK(dst.bo_free_ok == (uint64_t)ITERS * 2ull);
    CHECK(m.live_bos == 4u);

    nvmtl_native_cmdsched_destroy(sched);
    nvmtl_native_device_get_stats(dev, &dst);
    CHECK(dst.active_bos == 0u && dst.wired_bytes_current == 0u);
    CHECK(dst.bo_free_ok == dst.bo_alloc_ok);
    CHECK(m.live_bos == 0u);
    CHECK(m.total_bo_allocs == dst.bo_alloc_ok);
    CHECK(m.total_bo_frees == dst.bo_free_ok);
    nvmtl_native_device_destroy(dev);
    nvmtl_native_mock_cleanup(&m);
}

int main(void)
{
    test_device_caps_and_invalid_vtable();
    test_phxbringup_descriptor();
    test_va_helpers();
    test_device_bo_lifecycle_and_budget();
    test_cmdsched_queues_and_eop();
    test_cmdsched_ring_wrap_backpressure();
    test_cmdsched_ib_validation();
    test_cmdsched_retirement_callbacks_out_of_order();
    test_cmdsched_dependency_ordering();
    test_cmdsched_hang_timeout_quarantine();
    test_quarantine_variants();
    test_cmdsched_stress_ring_wraps();

    if (g_failures != 0) {
        fprintf(stderr, "test_native_device_cmdsched: FAILED (%d/%d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    printf("test_native_device_cmdsched: OK (%d checks passed)\n", g_checks);
    return 0;
}
