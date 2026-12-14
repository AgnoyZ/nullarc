/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Acceleration-structure descriptor binding helpers.
 *
 * The Metal translator emits SPV_KHR_ray_query acceleration structures as
 * OpTypeAccelerationStructureKHR variables at DescriptorSet 0 / Binding N
 * (the Metal buffer index). The driver's fixed set layout exposes the buffer
 * band 0..31 as a mutable descriptor band: when the device reports
 * VK_EXT_mutable_descriptor_type and accepts
 * {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR}
 * in VkDescriptorSetLayoutSupport, binding N can hold either a storage buffer
 * or a VkAccelerationStructureKHR handle.
 *
 * This header is pure C for the slot/mutual-exclusion logic and the
 * fail-closed capability gate; the Vulkan write-plan builder is compiled when
 * <vulkan/vulkan.h> (VK_KHR_acceleration_structure) is available. nvmtl_vk.c
 * and the offline ASan/UBSan tests exercise the same code.
 */
#ifndef NVMTL_RT_DESC_H
#define NVMTL_RT_DESC_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "nvmtl_spirv_desc.h"

/* Binding-table slot kinds. Buffer-band slots (0..31) may hold BUF or AS. */
enum {
    NVMTL_SLOT_NONE = 0,
    NVMTL_SLOT_BUF,
    NVMTL_SLOT_TEX,
    NVMTL_SLOT_SAMP,
    NVMTL_SLOT_TEXBUF,
    NVMTL_SLOT_AS
};

typedef struct {
    uint8_t kind;
    void *h;
    size_t off;
    size_t size;
    uint64_t address;
} nvmtl_slot;

/* Environment escape hatch (NVMTL_MUT_NOAS=1) mirroring NVMTL_MUT_NOSTEX:
 * only an explicit non-zero value disables the AS mutable band. */
static inline int nvmtl_rt_as_descriptor_allowed(const char *noas_env)
{
    return !(noas_env && noas_env[0] && noas_env[0] != '0');
}

/* supportsRaytracing fails closed unless BOTH the Vulkan ray-tracing entry
 * points are present AND the acceleration-structure descriptor band is
 * active (mutable layout accepted and NVMTL_MUT_NOAS not set). */
static inline int nvmtl_rt_supports_raytracing(int rt_available, int as_descriptor_ready)
{
    return rt_available && as_descriptor_ready;
}

/* Update one binding-table slot. Enforces:
 *  - set in [0,1], binding in [0,NVMTL_SD_NBIND), dirty word in range;
 *  - an acceleration structure (or storage buffer) only in the buffer band
 *    0..NVMTL_SD_NBUF-1;
 *  - AS and buffer bindings are mutually exclusive: writing either kind into
 *    a slot replaces whatever was there, clears stale buffer address/size on
 *    AS/NONE transitions, and marks the slot dirty + changed; a repeated
 *    identical binding leaves dirty/chg untouched.
 * Returns 0 on success, -1 on a refused binding. */
static inline int nvmtl_rt_slot_bind(nvmtl_slot slots[2][NVMTL_SD_NBIND],
                                     uint8_t dirty[2],
                                     uint64_t chg[2][NVMTL_SD_BIND_WORDS],
                                     uint64_t texgen[2],
                                     uint32_t set, uint32_t binding,
                                     uint8_t kind, void *h, size_t off)
{
    if (!slots || !dirty || !chg || !texgen) return -1;
    if (set > 1 || binding >= NVMTL_SD_NBIND || (binding >> 6) >= NVMTL_SD_BIND_WORDS) return -1;
    if ((kind == NVMTL_SLOT_AS || kind == NVMTL_SLOT_BUF) && binding >= NVMTL_SD_NBUF) return -1;
    nvmtl_slot *sl = &slots[set][binding];
    if (sl->kind != kind || sl->h != h || sl->off != off) {
        dirty[set] = 1;
        chg[set][binding >> 6] |= 1ull << (binding & 63);
        if (kind != NVMTL_SLOT_BUF || sl->kind != NVMTL_SLOT_BUF) texgen[set]++;
        sl->kind = kind;
        sl->h = h;
        sl->off = off;
        if (kind == NVMTL_SLOT_AS || kind == NVMTL_SLOT_NONE) {
            sl->size = 0;
            sl->address = 0;
        }
    }
    return 0;
}

#if defined(VK_VERSION_1_0) && defined(VK_KHR_acceleration_structure)
/* Choose the descriptor write for one buffer-band slot. Returns 1 when an
 * acceleration-structure write was built: descriptorType is
 * VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, pBufferInfo is NULL, and
 * pNext chains a VkWriteDescriptorSetAccelerationStructureKHR with
 * accelerationStructureCount == 1 and pAccelerationStructures == as_handle.
 * Otherwise returns 0 and builds a STORAGE_BUFFER write (also clearing the
 * AS pNext payload) so an unbound or disabled slot falls back to the dummy
 * storage buffer and never passes VK_NULL_HANDLE as an AS descriptor. */
static inline int nvmtl_rt_build_buffer_write(VkWriteDescriptorSet *w,
                                              VkWriteDescriptorSetAccelerationStructureKHR *asinfo,
                                              VkDescriptorSet set, uint32_t binding,
                                              uint8_t slot_kind,
                                              const VkAccelerationStructureKHR *as_handle,
                                              const VkDescriptorBufferInfo *bufinfo,
                                              int as_enabled)
{
    if (!w) return 0;
    if (as_enabled && slot_kind == NVMTL_SLOT_AS && as_handle && asinfo &&
        *as_handle != VK_NULL_HANDLE) {
        asinfo->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
        asinfo->pNext = NULL;
        asinfo->accelerationStructureCount = 1;
        asinfo->pAccelerationStructures = as_handle;
        w->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w->pNext = asinfo;
        w->dstSet = set;
        w->dstBinding = binding;
        w->dstArrayElement = 0;
        w->descriptorCount = 1;
        w->descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        w->pImageInfo = NULL;
        w->pBufferInfo = NULL;
        w->pTexelBufferView = NULL;
        return 1;
    }
    if (asinfo) {
        asinfo->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
        asinfo->pNext = NULL;
        asinfo->accelerationStructureCount = 0;
        asinfo->pAccelerationStructures = NULL;
    }
    w->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w->pNext = NULL;
    w->dstSet = set;
    w->dstBinding = binding;
    w->dstArrayElement = 0;
    w->descriptorCount = 1;
    w->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w->pImageInfo = NULL;
    w->pBufferInfo = bufinfo;
    w->pTexelBufferView = NULL;
    return 0;
}
#endif

#endif /* NVMTL_RT_DESC_H */
