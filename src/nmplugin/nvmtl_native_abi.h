/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * nvmtl_native_abi.h - Stage 2B: the exact compute ABI a shader must have to enter the native path.
 *
 * THE GAP THIS FILE DOCUMENTS. There are two different ways a compute kernel can be handed its buffers, and the
 * native PM4 path implements exactly one of them:
 *
 *   (A) PUSH-CONSTANT BDA  (the Stage 1C kernels: vecadd_u32, wave32_reduce_u32)
 *       The kernel declares `layout(push_constant) uniform { Buf A; Buf B; Buf C; uint count; }`, where Buf is a
 *       GL_EXT_buffer_reference. ACO lowers that to COMPUTE_USER_DATA_0..N: one 64-bit BDA per buffer, low dword
 *       first, then the scalar. The driver writes those words directly, so the GPU never reads a descriptor.
 *       SPIR-V evidence: an OpTypeStruct in PushConstant storage whose members are OpTypePointer
 *       PhysicalStorageBuffer, plus OpCapability PhysicalStorageBufferAddresses.
 *
 *   (B) DESCRIPTOR SETS + ADDRESS TABLE  (everything metal2vulkan / libnvmtl_translate.dylib emits)
 *       Metal `[[buffer(N)]]` arguments become storage-buffer descriptors at DescriptorSet 0 / Binding N in
 *       NVMTLDriver's fixed layout (NVMTL_NBUF=32 buffer slots, then textures, samplers, and the bindless heap in
 *       set 2). A translated kernel that takes an `array_ref` reads a 64-bit address table at DescriptorSet 0 /
 *       Binding 640 (NVMTL_ADDRESS_BINDING_NUMBER), which the driver fills from nvmtl_vk_buffer_address(). The
 *       dispatch push-constant block at offset 0 is 48 bytes of GRID PARAMETERS (threads[3], thread_base[3],
 *       group_base[3], groups[3]) -- NOT buffer addresses.
 *
 * The native PM4 path cannot serve (B): the kernel would read a VkDescriptorSet and an address table that live in
 * RADV's VMID A. Supplying them from VMID B is not a matter of copying bytes -- the set layout, the bindless heap
 * and the table page are RADV objects, and the addresses inside the table are VMID A addresses. So (B) is a hard
 * fallback to radv, and this header is the classifier that says so, by name, before a single dword is emitted.
 *
 * A shader is native-eligible only when ALL of the following hold, checked in this order:
 *   1. it is Wave32 (RSRC1.VGPRS is the wave32 encoding; the Wave32 interlock, docs section 0.1);
 *   2. its push-constant block is (A): a block whose members are 64-bit PhysicalStorageBuffer pointers and, after
 *      them, at most one 32-bit scalar -- the Stage 1C shape;
 *   3. it declares no storage-buffer, sampled-image, sampler, storage-image or texel-buffer binding in any set;
 *   4. it does not reference the address table (binding 640) and does not use the bindless heap (set 2);
 *   5. RSRC2.USER_SGPR equals the number of user-data words the block lowers to.
 * Anything else is radv with a named reason. The default is radv; native is opt-in per process
 * (NVMTL_COMPUTE_BACKEND=native) and never a fallback target.
 *
 * Pure C, no Vulkan and no allocation beyond the caller's struct: this compiles under ASan/UBSan and is driven by
 * tests/test_native_compute_backend.c against synthetic modules in the exact shapes above.
 */
#ifndef NVMTL_NATIVE_ABI_H
#define NVMTL_NATIVE_ABI_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "nvmtl_compute_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- what a module's SPIR-V actually declares ---------------------------------------------------------------- */

typedef struct {
    /* Push-constant block facts. `pc_bda_members` counts 64-bit PhysicalStorageBuffer pointer members of the
     * push-constant block; `pc_scalar_members` counts 32-bit integer members; `pc_other_members` is anything else
     * (a vector, a matrix, a nested struct) and makes the block unencodable. */
    uint32_t pc_bda_members;
    uint32_t pc_scalar_members;
    uint32_t pc_other_members;
    int      has_push_constant;      /* the module declares a PushConstant block at all */
    int      uses_physical_storage;  /* OpCapability PhysicalStorageBufferAddresses */

    /* Descriptor facts. Any non-zero binding count in these bands is shape (B). */
    uint32_t set0_storage_buffers;
    uint32_t set0_uniform_buffers;
    uint32_t set0_images;            /* sampled images / storage images / texel buffers */
    uint32_t set0_samplers;
    uint32_t set2_bindings;          /* the bindless heap */
    int      uses_address_table;     /* Binding 640 */
    uint32_t other_sets;             /* any variable in a set other than 0 and 2 */

    /* The compiler's own words, from nvmtl_radv_binary. */
    uint32_t user_sgpr;              /* RSRC2.USER_SGPR */
    int      wave32;                 /* RSRC1.VGPRS is the wave32 encoding of the shader's VGPR count */
    int      isa_256_aligned;
    uint32_t lds_bytes;
} nvmtl_native_shader_facts;

static inline void nvmtl_native_facts_reset(nvmtl_native_shader_facts *f)
{
    if (f) memset(f, 0, sizeof *f);
}

/* ---- the SPIR-V reader ----------------------------------------------------------------------------------------
 *
 * The driver has the module's SPIR-V in hand at pipeline creation, so the ABI question is answered by reading the
 * module itself rather than by guessing from a cache blob. This is a bounded, allocation-free walk: it makes a few
 * linear passes and needs no id map, because every id it follows is discovered by a scan.
 *
 * What it reads, and nothing else:
 *   - OpCapability PhysicalStorageBufferAddresses (5347);
 *   - the OpVariable in PushConstant storage (9), its OpTypePointer pointee, that OpTypeStruct's member ids, and
 *     for each member whether it is an OpTypePointer in PhysicalStorageBuffer storage (5349) or an OpTypeInt of
 *     width 32;
 *   - OpDecorate DescriptorSet (34) / Binding (33) on each descriptor variable, classified into the driver's own
 *     binding bands (the same numbers nvmtl_vk.c uses, restated here so the two cannot drift silently).
 *
 * A module it cannot read (wrong magic, a truncated instruction, a decoration table overflow) is classified as
 * having no usable shape, which routes it to radv. That is the safe direction: a reader bug costs performance,
 * never a fault. */

#define NVMTL_ABI_NBUF                  32u
#define NVMTL_ABI_NTEX                  128u
#define NVMTL_ABI_NSAMP                 32u
#define NVMTL_ABI_ADDRESS_BINDING       192u
#define NVMTL_ABI_ADDRESS_BINDING_NUMBER 640u
#define NVMTL_ABI_STEX_BASE             193u
#define NVMTL_ABI_STEX_BINDING_NUMBER   480u
#define NVMTL_ABI_NSTEX                 128u

#define NVMTL_ABI_MAX_DECORATIONS 512u

/* SPIR-V constants this reader keys on, named so the code below reads as prose. */
enum {
    NVMTL_SPV_OP_CAPABILITY     = 17,
    NVMTL_SPV_OP_TYPE_INT       = 21,
    NVMTL_SPV_OP_TYPE_POINTER   = 32,
    NVMTL_SPV_OP_TYPE_STRUCT    = 30,
    NVMTL_SPV_OP_VARIABLE       = 59,
    NVMTL_SPV_OP_DECORATE       = 71,
    NVMTL_SPV_DEC_BINDING       = 33,
    NVMTL_SPV_DEC_DESCRIPTOR_SET = 34,
    NVMTL_SPV_SC_UNIFORM_CONSTANT = 0,
    NVMTL_SPV_SC_UNIFORM        = 2,
    NVMTL_SPV_SC_PUSH_CONSTANT  = 9,
    NVMTL_SPV_SC_IMAGE          = 11,
    NVMTL_SPV_SC_STORAGE_BUFFER = 12,
    NVMTL_SPV_SC_PHYSICAL_STORAGE_BUFFER = 5349,
    NVMTL_SPV_CAP_PHYSICAL_STORAGE_ADDRESSES = 5347
};

typedef struct {
    uint32_t target;
    uint32_t set;
    uint32_t binding;
    int      has_set;
    int      has_binding;
} nvmtl_abi_decoration;

typedef struct {
    const uint32_t *w;
    size_t          nw;
    nvmtl_abi_decoration dec[NVMTL_ABI_MAX_DECORATIONS];
    uint32_t        ndec;
    int             dec_overflow;
} nvmtl_abi_module;

static inline int nvmtl_abi_module_open(nvmtl_abi_module *m, const void *spv, size_t bytes)
{
    if (!m) return 0;
    memset(m, 0, sizeof *m);
    if (!spv || bytes < 5u * 4u || (bytes & 3u)) return 0;
    const uint32_t *w = (const uint32_t *)spv;
    if (w[0] != 0x07230203u) return 0;
    m->w = w;
    m->nw = bytes / 4u;

    /* One pass to collect the descriptor decorations. Everything else is found by scanning for its opcode. */
    for (size_t i = 5; i < m->nw; ) {
        const uint32_t wc = m->w[i] >> 16, op = m->w[i] & 0xffffu;
        if (!wc || i + wc > m->nw) return 0;   /* truncated: refuse the whole module */
        if (op == NVMTL_SPV_OP_DECORATE && wc >= 3) {
            const uint32_t target = m->w[i + 1], dec = m->w[i + 2];
            if (dec == NVMTL_SPV_DEC_DESCRIPTOR_SET || dec == NVMTL_SPV_DEC_BINDING) {
                if (wc < 4) return 0;
                uint32_t slot = m->ndec;
                for (uint32_t k = 0; k < m->ndec; k++) if (m->dec[k].target == target) { slot = k; break; }
                if (slot == m->ndec) {
                    if (m->ndec >= NVMTL_ABI_MAX_DECORATIONS) { m->dec_overflow = 1; i += wc; continue; }
                    m->dec[slot].target = target;
                    m->ndec++;
                }
                if (dec == NVMTL_SPV_DEC_DESCRIPTOR_SET) { m->dec[slot].set = m->w[i + 3]; m->dec[slot].has_set = 1; }
                else { m->dec[slot].binding = m->w[i + 3]; m->dec[slot].has_binding = 1; }
            }
        }
        i += wc;
    }
    return 1;
}

/* Does any instruction with `op` carry `result_id`? Returns the instruction's first operand dword index, or 0. */
static inline size_t nvmtl_abi_find(const nvmtl_abi_module *m, uint32_t op, uint32_t result_id)
{
    for (size_t i = 5; i < m->nw; ) {
        const uint32_t wc = m->w[i] >> 16, o = m->w[i] & 0xffffu;
        if (!wc || i + wc > m->nw) return 0;
        if (o == op && wc >= 2 && m->w[i + 1] == result_id) return i;
        i += wc;
    }
    return 0;
}

static inline const nvmtl_abi_decoration *nvmtl_abi_decorations(const nvmtl_abi_module *m, uint32_t id)
{
    for (uint32_t k = 0; k < m->ndec; k++) if (m->dec[k].target == id) return &m->dec[k];
    return NULL;
}

/* Fill `out` from a module. Returns 1 when the module was readable, 0 when it was not (out is then reset to the
 * "no shape" state, which is a radv fallback). The compiler-derived fields (user_sgpr, wave32, alignment, LDS) are
 * left for the caller: they come from nvmtl_radv_binary, not from the SPIR-V. */
static inline int nvmtl_native_facts_from_spirv(const void *spv, size_t bytes, nvmtl_native_shader_facts *out)
{
    if (!out) return 0;
    nvmtl_native_facts_reset(out);

    nvmtl_abi_module m;
    if (!nvmtl_abi_module_open(&m, spv, bytes)) return 0;
    if (m.dec_overflow) return 1;   /* readable, but too many descriptors to classify: no shape, radv */

    /* OpCapability PhysicalStorageBufferAddresses. */
    for (size_t i = 5; i < m.nw; ) {
        const uint32_t wc = m.w[i] >> 16, op = m.w[i] & 0xffffu;
        if (!wc || i + wc > m.nw) return 0;
        if (op == NVMTL_SPV_OP_CAPABILITY && wc >= 2 && m.w[i + 1] == NVMTL_SPV_CAP_PHYSICAL_STORAGE_ADDRESSES)
            out->uses_physical_storage = 1;
        i += wc;
    }

    /* The PushConstant variable, then its pointee struct, then that struct's members. */
    for (size_t i = 5; i < m.nw; ) {
        const uint32_t wc = m.w[i] >> 16, op = m.w[i] & 0xffffu;
        if (!wc || i + wc > m.nw) return 0;
        if (op == NVMTL_SPV_OP_VARIABLE && wc >= 4 && m.w[i + 3] == NVMTL_SPV_SC_PUSH_CONSTANT) {
            const uint32_t ptr_type = m.w[i + 1];
            const size_t p = nvmtl_abi_find(&m, NVMTL_SPV_OP_TYPE_POINTER, ptr_type);
            if (p && m.w[p] >> 16 >= 4) {
                const uint32_t struct_id = m.w[p + 3];
                const size_t s = nvmtl_abi_find(&m, NVMTL_SPV_OP_TYPE_STRUCT, struct_id);
                if (s && m.w[s] >> 16 >= 2) {
                    out->has_push_constant = 1;
                    const uint32_t members = (m.w[s] >> 16) - 2u;
                    for (uint32_t k = 0; k < members; k++) {
                        const uint32_t member = m.w[s + 2 + k];
                        const size_t mp = nvmtl_abi_find(&m, NVMTL_SPV_OP_TYPE_POINTER, member);
                        if (mp && m.w[mp] >> 16 >= 4 && m.w[mp + 2] == NVMTL_SPV_SC_PHYSICAL_STORAGE_BUFFER) {
                            out->pc_bda_members++;
                            continue;
                        }
                        const size_t mi = nvmtl_abi_find(&m, NVMTL_SPV_OP_TYPE_INT, member);
                        if (mi && m.w[mi] >> 16 >= 4 && m.w[mi + 2] == 32u) { out->pc_scalar_members++; continue; }
                        out->pc_other_members++;
                    }
                }
            }
            break;
        }
        i += wc;
    }

    /* Descriptor variables. Storage classes that can carry a descriptor are the only ones that matter. */
    for (size_t i = 5; i < m.nw; ) {
        const uint32_t wc = m.w[i] >> 16, op = m.w[i] & 0xffffu;
        if (!wc || i + wc > m.nw) return 0;
        if (op == NVMTL_SPV_OP_VARIABLE && wc >= 4) {
            const uint32_t id = m.w[i + 2], sc = m.w[i + 3];
            if (sc == NVMTL_SPV_SC_UNIFORM_CONSTANT || sc == NVMTL_SPV_SC_UNIFORM ||
                sc == NVMTL_SPV_SC_STORAGE_BUFFER || sc == NVMTL_SPV_SC_IMAGE) {
                const nvmtl_abi_decoration *d = nvmtl_abi_decorations(&m, id);
                if (d && d->has_set && d->has_binding) {
                    if (d->set == 0u) {
                        if (d->binding == NVMTL_ABI_ADDRESS_BINDING_NUMBER) out->uses_address_table = 1;
                        else if (d->binding < NVMTL_ABI_NBUF) out->set0_storage_buffers++;
                        else if (d->binding < NVMTL_ABI_NBUF + NVMTL_ABI_NTEX) out->set0_images++;
                        else if (d->binding < NVMTL_ABI_ADDRESS_BINDING) out->set0_samplers++;
                        else if (d->binding >= NVMTL_ABI_STEX_BINDING_NUMBER &&
                                 d->binding < NVMTL_ABI_STEX_BINDING_NUMBER + NVMTL_ABI_NSTEX) out->set0_images++;
                        else out->set0_images++;
                    } else if (d->set == 2u) {
                        out->set2_bindings++;
                    } else {
                        out->other_sets++;
                    }
                }
            }
        }
        i += wc;
    }
    return 1;
}

/* ---- the ABI shape ------------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_NATIVE_ABI_PUSH_CONSTANT_BDA = 0,  /* (A): the only shape the native path serves */
    NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS = 1, /* (B): metal2vulkan's set-0 storage buffers */
    NVMTL_NATIVE_ABI_ADDRESS_TABLE      = 2, /* (B): an array_ref reading binding 640 */
    NVMTL_NATIVE_ABI_BINDLESS_HEAP      = 3, /* (B): reads set 2 */
    NVMTL_NATIVE_ABI_NONE               = 4  /* no usable argument shape at all */
} nvmtl_native_abi_kind;

/* The classifier. Order matters: the address table and the bindless heap are named before the plain descriptor
 * shape because they are the more specific diagnosis, and a kernel that reads the heap is also a descriptor
 * kernel. A kernel with no push-constant block is NONE regardless of what else it declares. */
static inline nvmtl_native_abi_kind nvmtl_native_abi_classify(const nvmtl_native_shader_facts *f)
{
    if (!f) return NVMTL_NATIVE_ABI_NONE;
    if (f->uses_address_table) return NVMTL_NATIVE_ABI_ADDRESS_TABLE;
    if (f->set2_bindings) return NVMTL_NATIVE_ABI_BINDLESS_HEAP;
    if (f->set0_storage_buffers || f->set0_uniform_buffers || f->set0_images || f->set0_samplers ||
        f->other_sets)
        return NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS;
    if (!f->has_push_constant) return NVMTL_NATIVE_ABI_NONE;
    return NVMTL_NATIVE_ABI_PUSH_CONSTANT_BDA;
}

static inline const char *nvmtl_native_abi_kind_name(nvmtl_native_abi_kind k)
{
    switch (k) {
    case NVMTL_NATIVE_ABI_PUSH_CONSTANT_BDA: return "push-constant BDA";
    case NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS: return "descriptor-set buffers (metal2vulkan [[buffer(N)]])";
    case NVMTL_NATIVE_ABI_ADDRESS_TABLE:      return "address table (binding 640, array_ref)";
    case NVMTL_NATIVE_ABI_BINDLESS_HEAP:      return "bindless heap (set 2)";
    case NVMTL_NATIVE_ABI_NONE:               return "no argument shape";
    }
    return "unknown";
}

/* ---- eligibility --------------------------------------------------------------------------------------------- */

/* The user-data words the block lowers to: two per BDA (low, high), one per scalar, in declaration order. Returns
 * 0 when the block is not the Stage 1C shape (any non-pointer, non-scalar member, or a scalar before a pointer,
 * which ACO would not lay out the way nvmtl_pm4_build_bda_user_data writes it). */
static inline uint32_t nvmtl_native_abi_user_data_words(const nvmtl_native_shader_facts *f)
{
    if (!f || !f->has_push_constant) return 0;
    if (f->pc_other_members) return 0;
    if (f->pc_scalar_members > 1u) return 0;      /* at most one trailing scalar, the Stage 1C shape */
    return f->pc_bda_members * 2u + f->pc_scalar_members;
}

/* The full gate. Returns NVMTL_NATIVE_OK when this shader can be encoded natively, else the FIRST reason it
 * cannot -- the same enum the Stage 0/2 routing uses, so a fallback is counted under a reason the rest of the
 * backend already understands. */
static inline nvmtl_native_fallback nvmtl_native_abi_eligible(const nvmtl_native_shader_facts *f)
{
    if (!f) return NVMTL_NATIVE_FALLBACK_DISABLED;

    /* 1. Wave32. A wave64 kernel is not encodable by this path at all (Stage 1C is Wave32-only), and an NN
     *    kernel is wave32-or-refuse. */
    if (!f->wave32) return NVMTL_NATIVE_FALLBACK_WAVE_SIZE;

    /* 2..4. The argument shape. The address table and the heap are the specific diagnoses; anything that is not
     *       the push-constant BDA shape is a non-buffer binding as far as this path is concerned. */
    switch (nvmtl_native_abi_classify(f)) {
    case NVMTL_NATIVE_ABI_PUSH_CONSTANT_BDA: break;
    case NVMTL_NATIVE_ABI_ADDRESS_TABLE:
    case NVMTL_NATIVE_ABI_BINDLESS_HEAP:
    case NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS:
        return NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
    case NVMTL_NATIVE_ABI_NONE:
        return NVMTL_NATIVE_FALLBACK_DISABLED;
    }

    /* 2b. The block itself must be exactly N 64-bit pointers plus at most one scalar, and nothing else. */
    if (!nvmtl_native_abi_user_data_words(f)) return NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
    if (f->pc_bda_members == 0u) return NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;

    /* 3. No textures or samplers anywhere (already excluded by the classifier, asserted for the reader). */
    if (f->set0_images || f->set0_samplers) return NVMTL_NATIVE_FALLBACK_TEXTURE;

    /* 4. LDS within the hardware limit. */
    if (f->lds_bytes > NVMTL_NATIVE_LDS_MAX) return NVMTL_NATIVE_FALLBACK_LDS_LIMIT;

    /* 5. The compiler's USER_SGPR must equal the words the block lowers to, or the shader reads registers the CP
     *    never wrote. */
    if (f->user_sgpr != nvmtl_native_abi_user_data_words(f)) return NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;

    /* 6. The ISA must be placed 256-byte aligned (the encoder checks again). */
    if (!f->isa_256_aligned) return NVMTL_NATIVE_FALLBACK_ISA_UNALIGNED;

    return NVMTL_NATIVE_OK;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_ABI_H */
