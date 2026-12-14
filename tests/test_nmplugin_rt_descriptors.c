/*
 * Offline regression tests for src/nmplugin/nvmtl_rt_desc.h (Item #70 Stage 1B).
 *
 * Covers the production slot-update logic used by nvmtl_vk_bind_slot /
 * nvmtl_vk_bind_as (AS vs buffer mutual exclusion, dirty/chg transitions,
 * bounds clamping, set clearing), the Vulkan descriptor-write plan for a
 * mutable buffer-band slot (VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR with
 * a chained VkWriteDescriptorSetAccelerationStructureKHR, and the safe
 * STORAGE_BUFFER/dummy fallback when AS descriptors are disabled or the slot
 * holds no handle), and the supportsRaytracing fail-closed contract / env
 * escape hatch. No Vulkan instance, device or GPU work is created.
 *
 * Build: clang -std=c11 -O1 -g -Wall -Wextra -Werror \
 *        -fsanitize=address,undefined -fno-sanitize-recover=all \
 *        -fno-omit-frame-pointer -DVK_NO_PROTOTYPES \
 *        -I$HOME/gpu/Vulkan-Headers/include -Isrc/nmplugin \
 *        tests/test_nmplugin_rt_descriptors.c -o build/tests/test_nmplugin_rt_descriptors
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <vulkan/vulkan.h>
#ifndef VK_KHR_acceleration_structure
#error "Vulkan headers without VK_KHR_acceleration_structure cannot test the AS descriptor plan"
#endif

#include "nvmtl_rt_desc.h"

static int g_checks, g_failures;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { g_failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

#define CHECK_EQ_INT(got, want) do { \
    g_checks++; \
    long g_ = (long)(got), w_ = (long)(want); \
    if (g_ != w_) { g_failures++; fprintf(stderr, "FAIL %s:%d: %s = %ld, want %ld\n", __FILE__, __LINE__, #got, g_, w_); } \
} while (0)

static int bit64(const uint64_t *m, uint32_t i)
{
    return (int)((m[i >> 6] >> (i & 63)) & 1ull);
}

static uint64_t count_bits(const uint64_t *m, uint32_t words)
{
    uint64_t n = 0;
    for (uint32_t i = 0; i < words; i++) n += (uint64_t)__builtin_popcountll(m[i]);
    return n;
}

typedef struct {
    nvmtl_slot slots[2][NVMTL_SD_NBIND];
    uint8_t dirty[2];
    uint64_t chg[2][NVMTL_SD_BIND_WORDS];
    uint64_t texgen[2];
} bind_fixture;

static void reset_fixture(bind_fixture *f)
{
    memset(f, 0, sizeof *f);
}

static uint64_t handle_bits(uint64_t v)
{
    /* Opaque handles in Vulkan may be pointers on 64-bit; keep the test free of
       implementation-defined casts by building the value through a union. */
    uint64_t out = 0;
    CHECK_EQ_INT(sizeof(VkAccelerationStructureKHR) <= sizeof out ? 1 : 0, 1);
    if (sizeof(VkAccelerationStructureKHR) == sizeof out) memcpy(&out, &v, sizeof out);
    return out;
}

static void test_slot_mutual_exclusion(void)
{
    bind_fixture f;
    reset_fixture(&f);
    void *buf1 = (void *)(uintptr_t)0x1001;
    void *buf2 = (void *)(uintptr_t)0x1002;
    void *as1 = (void *)(uintptr_t)0x2001;
    void *as2 = (void *)(uintptr_t)0x2002;

    /* A storage buffer binding in set 0 slot 1. */
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, 1, NVMTL_SLOT_BUF, buf1, 16), 0);
    CHECK_EQ_INT(f.slots[0][1].kind, NVMTL_SLOT_BUF);
    CHECK(f.slots[0][1].h == buf1);
    CHECK_EQ_INT(f.slots[0][1].off, 16);
    CHECK_EQ_INT(f.dirty[0], 1);
    CHECK_EQ_INT(f.dirty[1], 0);
    CHECK(bit64(f.chg[0], 1));
    CHECK_EQ_INT(count_bits(f.chg[0], NVMTL_SD_BIND_WORDS), 1);
    /* Buffer address/size are stamped by nvmtl_vk_bind_buffer after the slot bind. */
    f.slots[0][1].size = 4096;
    f.slots[0][1].address = 0xfeed0000ull;

    /* Re-binding the same buffer/handle/offset changes nothing (no dirty, no chg). */
    f.dirty[0] = 0;
    memset(f.chg[0], 0, sizeof f.chg[0]);
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, 1, NVMTL_SLOT_BUF, buf1, 16), 0);
    CHECK_EQ_INT(f.dirty[0], 0);
    CHECK_EQ_INT(count_bits(f.chg[0], NVMTL_SD_BIND_WORDS), 0);

    /* Binding an AS to the same slot clears the buffer binding and marks dirty. */
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, 1, NVMTL_SLOT_AS, as1, 0), 0);
    CHECK_EQ_INT(f.slots[0][1].kind, NVMTL_SLOT_AS);
    CHECK(f.slots[0][1].h == as1);
    CHECK_EQ_INT(f.slots[0][1].off, 0);
    CHECK_EQ_INT(f.slots[0][1].size, 0);
    CHECK_EQ_INT(f.slots[0][1].address, 0);
    CHECK_EQ_INT(f.dirty[0], 1);
    CHECK(bit64(f.chg[0], 1));
    CHECK_EQ_INT(count_bits(f.chg[0], NVMTL_SD_BIND_WORDS), 1);

    /* Re-binding the identical AS is a no-op for the dirty mask. */
    f.dirty[0] = 0;
    memset(f.chg[0], 0, sizeof f.chg[0]);
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, 1, NVMTL_SLOT_AS, as1, 0), 0);
    CHECK_EQ_INT(f.dirty[0], 0);
    CHECK_EQ_INT(count_bits(f.chg[0], NVMTL_SD_BIND_WORDS), 0);

    /* A different AS handle is a real change. */
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, 1, NVMTL_SLOT_AS, as2, 0), 0);
    CHECK(f.slots[0][1].h == as2);
    CHECK_EQ_INT(f.dirty[0], 1);
    CHECK(bit64(f.chg[0], 1));

    /* Binding a regular buffer back clears the AS binding in that slot. */
    f.dirty[0] = 0;
    memset(f.chg[0], 0, sizeof f.chg[0]);
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, 1, NVMTL_SLOT_BUF, buf2, 0), 0);
    CHECK_EQ_INT(f.slots[0][1].kind, NVMTL_SLOT_BUF);
    CHECK(f.slots[0][1].h == buf2);
    CHECK_EQ_INT(f.slots[0][1].size, 0);
    CHECK_EQ_INT(f.slots[0][1].address, 0);
    CHECK_EQ_INT(f.dirty[0], 1);
    CHECK(bit64(f.chg[0], 1));

    /* Explicit clear (nil AS / sampler unbind) leaves the slot empty and dirty. */
    f.dirty[0] = 0;
    memset(f.chg[0], 0, sizeof f.chg[0]);
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, 1, NVMTL_SLOT_NONE, NULL, 0), 0);
    CHECK_EQ_INT(f.slots[0][1].kind, NVMTL_SLOT_NONE);
    CHECK(f.slots[0][1].h == NULL);
    CHECK_EQ_INT(f.slots[0][1].size, 0);
    CHECK_EQ_INT(f.slots[0][1].address, 0);
    CHECK_EQ_INT(f.dirty[0], 1);
    CHECK(bit64(f.chg[0], 1));
}

static void test_slot_bounds_and_sets(void)
{
    bind_fixture f;
    reset_fixture(&f);
    void *as = (void *)(uintptr_t)0x3001;

    /* AS is only legal in the buffer band 0..NVMTL_SD_NBUF-1. */
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, NVMTL_SD_NBUF - 1, NVMTL_SLOT_AS, as, 0), 0);
    CHECK_EQ_INT(f.slots[0][NVMTL_SD_NBUF - 1].kind, NVMTL_SLOT_AS);
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, NVMTL_SD_NBUF, NVMTL_SLOT_AS, as, 0), -1);
    CHECK_EQ_INT(f.slots[0][NVMTL_SD_NBUF].kind, NVMTL_SLOT_NONE);
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, NVMTL_SD_NBIND - 1, NVMTL_SLOT_AS, as, 0), -1);
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, NVMTL_SD_NBIND, NVMTL_SLOT_AS, as, 0), -1);
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, 0xffffffffu, NVMTL_SLOT_AS, as, 0), -1);

    /* Out-of-range set is refused; set 1 is independent of set 0. */
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 2, 0, NVMTL_SLOT_AS, as, 0), -1);
    f.dirty[0] = 0;
    memset(f.chg[0], 0, sizeof f.chg[0]);
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 1, 5, NVMTL_SLOT_AS, as, 0), 0);
    CHECK_EQ_INT(f.slots[1][5].kind, NVMTL_SLOT_AS);
    CHECK_EQ_INT(f.dirty[1], 1);
    CHECK_EQ_INT(f.dirty[0], 0);
    CHECK(bit64(f.chg[1], 5));
    CHECK(!bit64(f.chg[0], 5));
    CHECK_EQ_INT(f.slots[0][5].kind, NVMTL_SLOT_NONE);

    /* Non-buffer kinds are still accepted in their bands. */
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, NVMTL_SD_NBUF + 3, NVMTL_SLOT_TEX, as, 0), 0);
    CHECK_EQ_INT(f.slots[0][NVMTL_SD_NBUF + 3].kind, NVMTL_SLOT_TEX);
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, f.dirty, f.chg, f.texgen, 0, NVMTL_SD_NBUF + 3, NVMTL_SLOT_NONE, NULL, 0), 0);
    CHECK_EQ_INT(f.slots[0][NVMTL_SD_NBUF + 3].kind, NVMTL_SLOT_NONE);

    /* Null arguments fail closed. */
    CHECK_EQ_INT(nvmtl_rt_slot_bind(NULL, f.dirty, f.chg, f.texgen, 0, 0, NVMTL_SLOT_AS, as, 0), -1);
    CHECK_EQ_INT(nvmtl_rt_slot_bind(f.slots, NULL, f.chg, f.texgen, 0, 0, NVMTL_SLOT_AS, as, 0), -1);
}

static void test_descriptor_write_plan(void)
{
    uint64_t as_bits = 0x1122334455667788ull;
    uint64_t buf_bits = 0x8877665544332211ull;
    VkAccelerationStructureKHR ash;
    VkBuffer vkbuf;
    memset(&ash, 0, sizeof ash);
    memset(&vkbuf, 0, sizeof vkbuf);
    memcpy(&ash, &as_bits, sizeof as_bits);
    memcpy(&vkbuf, &buf_bits, sizeof buf_bits);
    CHECK(handle_bits(as_bits) != 0);

    VkDescriptorSet set = (VkDescriptorSet)(uintptr_t)0x5001;
    VkDescriptorBufferInfo bi = { vkbuf, 0, VK_WHOLE_SIZE };
    VkWriteDescriptorSet w;
    VkWriteDescriptorSetAccelerationStructureKHR asinfo;
    memset(&w, 0, sizeof w);
    memset(&asinfo, 0, sizeof asinfo);

    /* Active AS slot in the mutable buffer band: AS descriptor + chained pNext. */
    CHECK_EQ_INT(nvmtl_rt_build_buffer_write(&w, &asinfo, set, 1, NVMTL_SLOT_AS, &ash, &bi, 1), 1);
    CHECK_EQ_INT(w.sType, VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    CHECK(w.pNext == &asinfo);
    CHECK(w.dstSet == set);
    CHECK_EQ_INT(w.dstBinding, 1);
    CHECK_EQ_INT(w.dstArrayElement, 0);
    CHECK_EQ_INT(w.descriptorCount, 1);
    CHECK_EQ_INT(w.descriptorType, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR);
    CHECK(w.pImageInfo == NULL);
    CHECK(w.pBufferInfo == NULL);
    CHECK(w.pTexelBufferView == NULL);
    CHECK_EQ_INT(asinfo.sType, VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR);
    CHECK(asinfo.pNext == NULL);
    CHECK_EQ_INT(asinfo.accelerationStructureCount, 1);
    CHECK(asinfo.pAccelerationStructures == &ash);
    CHECK(asinfo.pAccelerationStructures && asinfo.pAccelerationStructures[0] == ash);

    /* AS descriptors disabled (NVMTL_MUT_NOAS / unsupported layout): dummy
       STORAGE_BUFFER write, no AS pNext chain, AS payload cleared. */
    memset(&w, 0, sizeof w);
    memset(&asinfo, 0, sizeof asinfo);
    CHECK_EQ_INT(nvmtl_rt_build_buffer_write(&w, &asinfo, set, 1, NVMTL_SLOT_AS, &ash, &bi, 0), 0);
    CHECK_EQ_INT(w.descriptorType, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    CHECK(w.pNext == NULL);
    CHECK(w.pBufferInfo == &bi);
    CHECK(w.pImageInfo == NULL);
    CHECK_EQ_INT(w.descriptorCount, 1);
    CHECK_EQ_INT(w.dstBinding, 1);
    CHECK_EQ_INT(asinfo.accelerationStructureCount, 0);
    CHECK(asinfo.pAccelerationStructures == NULL);

    /* A regular buffer slot always writes STORAGE_BUFFER even with AS enabled. */
    memset(&w, 0, sizeof w);
    memset(&asinfo, 0, sizeof asinfo);
    CHECK_EQ_INT(nvmtl_rt_build_buffer_write(&w, &asinfo, set, 0, NVMTL_SLOT_BUF, NULL, &bi, 1), 0);
    CHECK_EQ_INT(w.descriptorType, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    CHECK(w.pNext == NULL);
    CHECK(w.pBufferInfo == &bi);

    /* An empty slot falls back to the storage dummy. */
    memset(&w, 0, sizeof w);
    memset(&asinfo, 0, sizeof asinfo);
    CHECK_EQ_INT(nvmtl_rt_build_buffer_write(&w, &asinfo, set, 2, NVMTL_SLOT_NONE, NULL, &bi, 1), 0);
    CHECK_EQ_INT(w.descriptorType, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    CHECK(w.pBufferInfo == &bi);
    CHECK_EQ_INT(w.dstBinding, 2);

    /* An AS slot with a nil handle never becomes a null AS descriptor. */
    memset(&w, 0, sizeof w);
    memset(&asinfo, 0, sizeof asinfo);
    VkAccelerationStructureKHR nil_as;
    memset(&nil_as, 0, sizeof nil_as);
    CHECK_EQ_INT(nvmtl_rt_build_buffer_write(&w, &asinfo, set, 1, NVMTL_SLOT_AS, &nil_as, &bi, 1), 0);
    CHECK_EQ_INT(w.descriptorType, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    CHECK(w.pNext == NULL);
    CHECK(w.pBufferInfo == &bi);

    /* Missing asinfo storage falls back safely too. */
    memset(&w, 0, sizeof w);
    CHECK_EQ_INT(nvmtl_rt_build_buffer_write(&w, NULL, set, 1, NVMTL_SLOT_AS, &ash, &bi, 1), 0);
    CHECK_EQ_INT(w.descriptorType, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    CHECK(w.pNext == NULL);
    CHECK(w.pBufferInfo == &bi);

    /* Null output pointer is refused as a no-op. */
    CHECK_EQ_INT(nvmtl_rt_build_buffer_write(NULL, &asinfo, set, 1, NVMTL_SLOT_AS, &ash, &bi, 1), 0);
}

static void test_raytracing_fail_closed(void)
{
    /* supportsRaytracing is the conjunction of Vulkan RT entry points and an
       active acceleration-structure descriptor band. */
    CHECK_EQ_INT(nvmtl_rt_supports_raytracing(0, 0), 0);
    CHECK_EQ_INT(nvmtl_rt_supports_raytracing(1, 0), 0);   /* AS descriptor layout disabled */
    CHECK_EQ_INT(nvmtl_rt_supports_raytracing(0, 1), 0);   /* no Vulkan RT entry points */
    CHECK_EQ_INT(nvmtl_rt_supports_raytracing(1, 1), 1);

    /* NVMTL_MUT_NOAS escape hatch: unset/empty/0 keep the band enabled; any
       other value disables it. */
    CHECK_EQ_INT(nvmtl_rt_as_descriptor_allowed(NULL), 1);
    CHECK_EQ_INT(nvmtl_rt_as_descriptor_allowed(""), 1);
    CHECK_EQ_INT(nvmtl_rt_as_descriptor_allowed("0"), 1);
    CHECK_EQ_INT(nvmtl_rt_as_descriptor_allowed("1"), 0);
    CHECK_EQ_INT(nvmtl_rt_as_descriptor_allowed("yes"), 0);
}

int main(void)
{
    test_slot_mutual_exclusion();
    test_slot_bounds_and_sets();
    test_descriptor_write_plan();
    test_raytracing_fail_closed();
    if (g_failures) {
        fprintf(stderr, "test_nmplugin_rt_descriptors: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_nmplugin_rt_descriptors: OK (%d checks)\n", g_checks);
    return 0;
}
