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

    /* Stage 2D: which push-constant members the module actually reads, and how many. RADV/ACO packs only the
     * used members into consecutive user-data words (after the descriptor-set pointer for a Set-0 kernel), in
     * ascending member order; metal2vulkan's `metal2vulkan_dispatch_region` has 12 uint32 members and a kernel
     * that reads `thread_position_in_grid` references member 3 (`thread_base.x`) and sometimes 4/5. */
    uint32_t pc_scalar_used;
    uint32_t pc_scalar_mask;         /* bit i = member i is referenced by an OpAccessChain */

    /* Stage 2D / P2B: the compiler-derived descriptor-set ABI, filled by the caller from nvmtl_radv_binary. A
     * metal2vulkan Set-0 kernel has DescriptorSet 0 in user SGPR 0 with num_sgprs 1 (32-bit pointer) or 2.
     * On GFX11 compute shaders that use a sampler, RADV also appends one trailing AC_UD_CS_STATE SGPR
     * (`cs_state_sgprs == 1` at `set0_ptr_sgprs + pc_scalar_used`) carrying `CS_STATE_IS_COMPUTE_QUEUE = 1`. */
    uint32_t set0_ptr_sgprs;         /* 0 = not a Set-0 module, 1 = 32-bit high-window pointer, 2 = 64-bit */
    uint32_t set0_user_sgpr;         /* where DescriptorSet 0's pointer starts in user data (normally 0) */
    uint32_t cs_state_sgprs;         /* P2B: 0 or 1 (RADV AC_UD_CS_STATE trailing user SGPR for samplers) */
    uint32_t cs_state_user_sgpr;     /* P2B: SGPR index of AC_UD_CS_STATE (must be set0_ptr_sgprs + pc_scalar_used) */

    /* Descriptor facts. Any non-zero binding count in these bands is shape (B). */
    uint32_t set0_storage_buffers;
    uint32_t set0_storage_mask;      /* bit N = DescriptorSet 0 Binding N is a storage buffer */
    uint32_t set0_uniform_buffers;
    uint32_t set0_images;            /* total sampled images + storage images + texel buffers */
    uint32_t set0_samplers;
    uint32_t set0_sampled_textures;  /* P2: Set-0 bindings 32..63 (Metal [[texture(0..31)]] read) */
    uint32_t set0_sampled_mask;      /* bit N = Metal texture index N (Set-0 binding 32 + N) */
    uint32_t set0_sampled_array_mask; /* Phase 12: bit N = sampled 2D image is Arrayed=1 (allow_2d_array only) */
    uint32_t set0_storage_textures;  /* P2: Set-0 bindings 480..511 (Metal [[texture(0..31)]] write/rw) */
    uint32_t set0_storage_tex_mask;  /* bit N = Metal texture index N (Set-0 binding 480 + N) */
    uint32_t set0_storage_array_mask; /* Phase 12: bit N = storage 2D image is Arrayed=1 (allow_2d_array only) */
    uint32_t set0_sampler_mask;      /* bit N = Metal sampler index N (Set-0 binding 160 + N) */
    uint32_t set0_unsupported_tex;   /* non-2D / depth / array / MSAA / texel buffer / descriptor array / high idx */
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
#define NVMTL_ABI_NATIVE_MAX_TEX        32u   /* P2: supported Metal texture indices 0..31 */
#define NVMTL_ABI_NATIVE_MAX_SAMP       16u   /* P2: supported Metal sampler indices 0..15 */
#define NVMTL_ABI_TEX_BINDING_BASE      32u   /* Set-0 binding 32 + N for [[texture(N)]] sampled */
#define NVMTL_ABI_SAMP_BINDING_BASE     160u  /* Set-0 binding 160 + N for [[sampler(N)]] */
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
    NVMTL_SPV_OP_TYPE_IMAGE     = 25,
    NVMTL_SPV_OP_TYPE_SAMPLER   = 26,
    NVMTL_SPV_OP_TYPE_SAMPLED_IMAGE = 27,
    NVMTL_SPV_OP_TYPE_ARRAY     = 28,
    NVMTL_SPV_OP_TYPE_RUNTIME_ARRAY = 29,
    NVMTL_SPV_OP_TYPE_POINTER   = 32,
    NVMTL_SPV_OP_TYPE_STRUCT    = 30,
    NVMTL_SPV_OP_VARIABLE       = 59,
    NVMTL_SPV_OP_LOAD           = 61,   /* OpLoad; NOT 59 (that is OpVariable) */
    NVMTL_SPV_OP_CONSTANT       = 43,
    NVMTL_SPV_OP_ACCESS_CHAIN   = 65,
    NVMTL_SPV_OP_IN_BOUNDS_ACCESS_CHAIN = 66,
    NVMTL_SPV_OP_DECORATE       = 71,
    NVMTL_SPV_DEC_BINDING       = 33,
    NVMTL_SPV_DEC_DESCRIPTOR_SET = 34,
    NVMTL_SPV_DIM_2D            = 1,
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
 * left for the caller: they come from nvmtl_radv_binary, not from the SPIR-V.
 *
 * `allow_2d_array` (Phase 12) admits Arrayed=1 2D sampled/storage images in addition to plain 2D. Only the opt-in
 * AIR compute AIR->NIR runtime path (NVMTL_AIR_COMPILER=nir + NVMTL_AIR_COMPILER_TEX=1 + Wave32) passes 1; every
 * other caller uses nvmtl_native_facts_from_spirv() below, which keeps array textures refused fail-closed. */
static inline int nvmtl_native_facts_from_spirv_ex(const void *spv, size_t bytes, int allow_2d_array,
                                                   nvmtl_native_shader_facts *out)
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
    uint32_t pc_var_id = 0;
    for (size_t i = 5; i < m.nw; ) {
        const uint32_t wc = m.w[i] >> 16, op = m.w[i] & 0xffffu;
        if (!wc || i + wc > m.nw) return 0;
        if (op == NVMTL_SPV_OP_VARIABLE && wc >= 4 && m.w[i + 3] == NVMTL_SPV_SC_PUSH_CONSTANT) {
            pc_var_id = m.w[i + 2];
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

    /* Stage 2D: which push-constant members the module reads. An OpAccessChain on the PushConstant variable with
     * a constant first index names member N; RADV packs exactly the referenced members into user data in
     * ascending member order. OpLoad of the whole variable (rare) marks every member. */
    if (pc_var_id) {
        for (size_t i = 5; i < m.nw; ) {
            const uint32_t wc = m.w[i] >> 16, op = m.w[i] & 0xffffu;
            if (!wc || i + wc > m.nw) return 0;
            if ((op == NVMTL_SPV_OP_ACCESS_CHAIN || op == NVMTL_SPV_OP_IN_BOUNDS_ACCESS_CHAIN) &&
                wc >= 5 && m.w[i + 3] == pc_var_id) {
                const uint32_t idx_id = m.w[i + 4];
                for (size_t k = 5; k < m.nw; ) {
                    const uint32_t kc = m.w[k] >> 16, kop = m.w[k] & 0xffffu;
                    if (!kc || k + kc > m.nw) return 0;
                    if (kop == NVMTL_SPV_OP_CONSTANT && kc >= 4 && m.w[k + 2] == idx_id) {
                        const uint32_t member = m.w[k + 3];
                        if (member < 32u) out->pc_scalar_mask |= 1u << member;
                        break;
                    }
                    k += kc;
                }
            } else if (op == NVMTL_SPV_OP_LOAD && wc >= 4 && m.w[i + 3] == pc_var_id) {
                /* OpLoad: word 1 is the result type, word 2 the result id, word 3 the pointer id. */
                out->pc_scalar_mask = 0xFFFFFFFFu;
            }
            i += wc;
        }
        uint32_t mask = out->pc_scalar_mask;
        uint32_t used = 0;
        while (mask) { used += mask & 1u; mask >>= 1; }
        out->pc_scalar_used = used;
    }

    /* Descriptor variables. Storage classes that can carry a descriptor are the only ones that matter. */
    for (size_t i = 5; i < m.nw; ) {
        const uint32_t wc = m.w[i] >> 16, op = m.w[i] & 0xffffu;
        if (!wc || i + wc > m.nw) return 0;
        if (op == NVMTL_SPV_OP_VARIABLE && wc >= 4) {
            const uint32_t ptr_type = m.w[i + 1], id = m.w[i + 2], sc = m.w[i + 3];
            if (sc == NVMTL_SPV_SC_UNIFORM_CONSTANT || sc == NVMTL_SPV_SC_UNIFORM ||
                sc == NVMTL_SPV_SC_STORAGE_BUFFER || sc == NVMTL_SPV_SC_IMAGE) {
                const nvmtl_abi_decoration *d = nvmtl_abi_decorations(&m, id);
                if (d && d->has_set && d->has_binding) {
                    /* Resolve pointee type for array/image/sampler validation (fail-closed). */
                    uint32_t pointee = 0;
                    {
                        const size_t pt = nvmtl_abi_find(&m, NVMTL_SPV_OP_TYPE_POINTER, ptr_type);
                        if (pt && (m.w[pt] >> 16) >= 4u) pointee = m.w[pt + 3];
                    }
                    const int is_array = pointee &&
                        (nvmtl_abi_find(&m, NVMTL_SPV_OP_TYPE_ARRAY, pointee) != 0 ||
                         nvmtl_abi_find(&m, NVMTL_SPV_OP_TYPE_RUNTIME_ARRAY, pointee) != 0);

                    if (d->set == 0u) {
                        if (d->binding == NVMTL_ABI_ADDRESS_BINDING_NUMBER) {
                            out->uses_address_table = 1;
                        } else if (d->binding < NVMTL_ABI_NBUF) {
                            if (sc == NVMTL_SPV_SC_UNIFORM) {
                                /* metal2vulkan uses StorageBuffer for [[buffer(N)]]; Uniform without BufferBlock
                                 * or an array of descriptors is refused fail-closed. */
                                if (is_array) out->set0_unsupported_tex++;
                                else {
                                    out->set0_storage_buffers++;
                                    out->set0_storage_mask |= 1u << d->binding;
                                }
                            } else if (sc == NVMTL_SPV_SC_STORAGE_BUFFER) {
                                if (is_array) out->set0_unsupported_tex++;
                                else {
                                    out->set0_storage_buffers++;
                                    out->set0_storage_mask |= 1u << d->binding;
                                }
                            } else {
                                out->set0_unsupported_tex++;
                            }
                        } else if (d->binding < NVMTL_ABI_NBUF + NVMTL_ABI_NTEX) {
                            /* Sampled texture band: Set-0 binding 32 + idx. Must be plain OpTypeImage(Dim=2D,
                             * Depth=0, Arrayed=0, MS=0) — reject texel buffers (Dim=Buffer=5), 1D/3D/Cube,
                             * depth images, arrays, MSAA, combined image-samplers, descriptor arrays, and
                             * indices >= 32. */
                            out->set0_images++;
                            const uint32_t tex_idx = d->binding - NVMTL_ABI_TEX_BINDING_BASE;
                            const size_t im = (!is_array && pointee)
                                ? nvmtl_abi_find(&m, NVMTL_SPV_OP_TYPE_IMAGE, pointee) : 0;
                            if (im && (m.w[im] >> 16) >= 8u && tex_idx < NVMTL_ABI_NATIVE_MAX_TEX) {
                                /* OpTypeImage: [1]=id [2]=SampledType [3]=Dim [4]=Depth [5]=Arrayed [6]=MS [7]=Sampled */
                                const uint32_t dim     = m.w[im + 3];
                                const uint32_t depth   = m.w[im + 4];
                                const uint32_t arrayed = m.w[im + 5];
                                const uint32_t ms      = m.w[im + 6];
                                const uint32_t sampled = m.w[im + 7];
                                if (dim == NVMTL_SPV_DIM_2D && depth == 0u && ms == 0u &&
                                    (arrayed == 0u || (allow_2d_array && arrayed == 1u)) &&
                                    (sampled == 1u || sampled == 0u)) {
                                    out->set0_sampled_textures++;
                                    out->set0_sampled_mask |= 1u << tex_idx;
                                    if (arrayed == 1u) out->set0_sampled_array_mask |= 1u << tex_idx;
                                } else {
                                    out->set0_unsupported_tex++;
                                }
                            } else {
                                out->set0_unsupported_tex++;
                            }
                        } else if (d->binding < NVMTL_ABI_ADDRESS_BINDING) {
                            /* Sampler band: Set-0 binding 160 + idx. Must be scalar OpTypeSampler and idx < 16. */
                            out->set0_samplers++;
                            const uint32_t samp_idx = d->binding - NVMTL_ABI_SAMP_BINDING_BASE;
                            const size_t sm = (!is_array && pointee)
                                ? nvmtl_abi_find(&m, NVMTL_SPV_OP_TYPE_SAMPLER, pointee) : 0;
                            if (sm && samp_idx < NVMTL_ABI_NATIVE_MAX_SAMP) {
                                out->set0_sampler_mask |= 1u << samp_idx;
                            } else {
                                out->set0_unsupported_tex++;
                            }
                        } else if (d->binding >= NVMTL_ABI_STEX_BINDING_NUMBER &&
                                   d->binding < NVMTL_ABI_STEX_BINDING_NUMBER + NVMTL_ABI_NSTEX) {
                            /* Storage image band: Set-0 binding 480 + idx. Must be plain OpTypeImage(Dim=2D,
                             * Depth=0, Arrayed=0, MS=0, Sampled=2) and idx < 32. */
                            out->set0_images++;
                            const uint32_t stex_idx = d->binding - NVMTL_ABI_STEX_BINDING_NUMBER;
                            const size_t im = (!is_array && pointee)
                                ? nvmtl_abi_find(&m, NVMTL_SPV_OP_TYPE_IMAGE, pointee) : 0;
                            if (im && (m.w[im] >> 16) >= 8u && stex_idx < NVMTL_ABI_NATIVE_MAX_TEX) {
                                const uint32_t dim     = m.w[im + 3];
                                const uint32_t depth   = m.w[im + 4];
                                const uint32_t arrayed = m.w[im + 5];
                                const uint32_t ms      = m.w[im + 6];
                                const uint32_t sampled = m.w[im + 7];
                                if (dim == NVMTL_SPV_DIM_2D && depth == 0u && ms == 0u &&
                                    (arrayed == 0u || (allow_2d_array && arrayed == 1u)) &&
                                    (sampled == 2u || sampled == 0u)) {
                                    out->set0_storage_textures++;
                                    out->set0_storage_tex_mask |= 1u << stex_idx;
                                    if (arrayed == 1u) out->set0_storage_array_mask |= 1u << stex_idx;
                                } else {
                                    out->set0_unsupported_tex++;
                                }
                            } else {
                                out->set0_unsupported_tex++;
                            }
                        } else {
                            out->set0_images++;
                            out->set0_unsupported_tex++;
                        }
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

/* Default facts parser: rejects arrayed images fail-closed (unchanged Stage 2D/P2 contract). */
static inline int nvmtl_native_facts_from_spirv(const void *spv, size_t bytes, nvmtl_native_shader_facts *out)
{
    return nvmtl_native_facts_from_spirv_ex(spv, bytes, 0, out);
}

/* ---- the ABI shape ------------------------------------------------------------------------------------------- */

typedef enum {
    NVMTL_NATIVE_ABI_PUSH_CONSTANT_BDA = 0,  /* (A): the Stage 1C push-constant BDA shape */
    NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS = 1, /* (B): metal2vulkan's set-0 descriptors with an unsupported extra */
    NVMTL_NATIVE_ABI_ADDRESS_TABLE      = 2, /* (B): an array_ref reading binding 640 */
    NVMTL_NATIVE_ABI_BINDLESS_HEAP      = 3, /* (B): reads set 2 */
    NVMTL_NATIVE_ABI_NONE               = 4, /* no usable argument shape at all */
    NVMTL_NATIVE_ABI_SET0_STORAGE       = 5, /* Stage 2D: pure Set-0 storage buffers + the grid push-constant block */
    NVMTL_NATIVE_ABI_SET0_MIXED         = 6  /* P2: Set-0 storage buffers + 2D sampled/storage images + samplers */
} nvmtl_native_abi_kind;

/* The classifier. Order matters: the address table and the bindless heap are named before the plain descriptor
 * shape because they are the more specific diagnosis, and a kernel that reads the heap is also a descriptor
 * kernel. A kernel with no push-constant block is NONE regardless of what else it declares.
 *
 * Stage 2D: a module that declares ONLY storage buffers in DescriptorSet 0, no images/samplers/uniform buffers,
 * no set 2 and no binding 640, and whose push-constant block is either absent or metal2vulkan's 12-word grid
 * region is SET0_STORAGE -- the shape the native Set-0 descriptor table serves.
 *
 * P2: a module that declares eligible 2D sampled/storage textures and/or samplers (with or without storage
 * buffers) in DescriptorSet 0, zero unsupported texture types (no 1D/3D/Cube/Array/MSAA/depth/texel-buffer/
 * descriptor-array), no uniform buffers, no set 2, no binding 640, and at most metal2vulkan's 12-word grid
 * push-constant block is SET0_MIXED. Everything else stays refused by name. */
static inline nvmtl_native_abi_kind nvmtl_native_abi_classify(const nvmtl_native_shader_facts *f)
{
    if (!f) return NVMTL_NATIVE_ABI_NONE;
    if (f->uses_address_table) return NVMTL_NATIVE_ABI_ADDRESS_TABLE;
    if (f->set2_bindings) return NVMTL_NATIVE_ABI_BINDLESS_HEAP;
    if (f->other_sets || f->set0_unsupported_tex) return NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS;
    if (f->set0_images || f->set0_samplers) {
        /* P2: eligible only when every declared image/sampler was verified as plain 2D non-array non-MSAA /
         * scalar sampler (counted in set0_sampled_textures + set0_storage_textures / set0_sampler_mask). A raw
         * hand-filled struct with only set0_images=1 (and 0 verified textures) stays DESCRIPTOR_BUFFERS so
         * Stage 2B backward-compatibility checks remain intact. */
        const uint32_t verified_imgs = f->set0_sampled_textures + f->set0_storage_textures;
        uint32_t verified_samps = 0u, sm = f->set0_sampler_mask;
        while (sm) { verified_samps += sm & 1u; sm >>= 1; }
        if (verified_imgs == f->set0_images && verified_samps == f->set0_samplers &&
            (verified_imgs > 0u || verified_samps > 0u) &&
            f->set0_uniform_buffers == 0u && f->pc_bda_members == 0u && f->pc_other_members == 0u &&
            (!f->has_push_constant || f->pc_scalar_members == 12u)) {
            return NVMTL_NATIVE_ABI_SET0_MIXED;
        }
        return NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS;
    }
    if (f->set0_storage_buffers > 0 && f->set0_uniform_buffers == 0 && f->pc_bda_members == 0 &&
        f->pc_other_members == 0 && (!f->has_push_constant || f->pc_scalar_members == 12u))
        return NVMTL_NATIVE_ABI_SET0_STORAGE;
    if (f->set0_storage_buffers || f->set0_uniform_buffers) return NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS;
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
    case NVMTL_NATIVE_ABI_SET0_STORAGE:       return "Set-0 storage buffers (metal2vulkan)";
    case NVMTL_NATIVE_ABI_SET0_MIXED:         return "Set-0 mixed buffers/textures/samplers (metal2vulkan P2)";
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

/* Stage 2D: pack the push-constant words a Set-0 kernel reads into the user-data order RADV/ACO assigns.
 * `block` is the kernel's push-constant block (metal2vulkan's 12 uint32 grid words); the used members are
 * emitted in ascending member order, exactly as the compiler packed them after the descriptor-set pointer. Returns
 * the number of words written, or 0 on a bad argument/mask overflow. */
static inline uint32_t nvmtl_native_abi_pack_scalars(const nvmtl_native_shader_facts *f,
                                                     const uint32_t *block, uint32_t block_words,
                                                     uint32_t *out, uint32_t out_cap)
{
    if (!f || !block || !out) return 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < 32u; i++) {
        if (!((f->pc_scalar_mask >> i) & 1u)) continue;
        if (i >= block_words || n >= out_cap) return 0;
        out[n++] = block[i];
    }
    return n;
}

/* W8-C1b: reconcile the SPIR-V's statically referenced push-constant member set with the inline mask RADV
 * actually packed into user data (nvmtl_radv_abi.inline_push_constant_mask / radv_shader_info+0x08). The
 * static OpAccessChain scan sees every referenced member, including dead lanes of a multi-lane builtin that NIR
 * DCE removes before argument allocation; RADV packs only the live members, in ascending order. The compiled
 * mask must be a subset of the static mask (never a member the module does not reference) and its popcount must
 * equal the packed SGPR count. Returns 1 with the effective mask and word count, or 0 (fail closed). */
static inline int nvmtl_native_abi_reconcile_pc_mask(uint32_t static_mask, uint32_t packed_mask,
                                                     uint32_t packed_count, uint32_t *out_mask,
                                                     uint32_t *out_count)
{
    if ((packed_mask & ~static_mask) != 0u) return 0;
    uint32_t used = 0u, m = packed_mask;
    while (m) { used += m & 1u; m >>= 1; }
    if (used != packed_count) return 0;
    if (out_mask) *out_mask = packed_mask;
    if (out_count) *out_count = used;
    return 1;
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
     *       a shape this path serves is a non-buffer binding as far as this path is concerned. */
    const nvmtl_native_abi_kind kind = nvmtl_native_abi_classify(f);
    switch (kind) {
    case NVMTL_NATIVE_ABI_PUSH_CONSTANT_BDA:
    case NVMTL_NATIVE_ABI_SET0_STORAGE:
    case NVMTL_NATIVE_ABI_SET0_MIXED:
        break;
    case NVMTL_NATIVE_ABI_ADDRESS_TABLE:
    case NVMTL_NATIVE_ABI_BINDLESS_HEAP:
    case NVMTL_NATIVE_ABI_DESCRIPTOR_BUFFERS:
        if (f->set0_unsupported_tex)
            return NVMTL_NATIVE_FALLBACK_TEXTURE;
        return NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
    case NVMTL_NATIVE_ABI_NONE:
        return NVMTL_NATIVE_FALLBACK_DISABLED;
    }

    /* 3. Non-mixed shapes must carry no images or samplers (asserted for the reader). */
    if (kind != NVMTL_NATIVE_ABI_SET0_MIXED && (f->set0_images || f->set0_samplers))
        return NVMTL_NATIVE_FALLBACK_TEXTURE;

    /* 4. LDS within the hardware limit. */
    if (f->lds_bytes > NVMTL_NATIVE_LDS_MAX) return NVMTL_NATIVE_FALLBACK_LDS_LIMIT;

    /* 6. The ISA must be placed 256-byte aligned (the encoder checks again). */
    if (!f->isa_256_aligned) return NVMTL_NATIVE_FALLBACK_ISA_UNALIGNED;

    if (kind == NVMTL_NATIVE_ABI_SET0_STORAGE || kind == NVMTL_NATIVE_ABI_SET0_MIXED) {
        /* 2b. The Set-0 pointer width must be one RADV actually passes (1 = 32-bit high-window, 2 = 64-bit),
         *     the set must sit at user-data word 0, and the used push-constant count plus optional trailing
         *     AC_UD_CS_STATE (1 SGPR on SET0_MIXED shaders with samplers) must agree with the compiler's
         *     USER_SGPR count: USER_SGPR == set0_ptr_sgprs + pc_scalar_used + cs_state_sgprs. */
        const nvmtl_native_fallback bad_why = (kind == NVMTL_NATIVE_ABI_SET0_MIXED)
            ? NVMTL_NATIVE_FALLBACK_TEXTURE : NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
        if (f->set0_ptr_sgprs != 1u && f->set0_ptr_sgprs != 2u) return bad_why;
        if (f->set0_user_sgpr != 0u) return bad_why;
        if (f->pc_scalar_used > f->pc_scalar_members) return bad_why;
        if (f->pc_scalar_members && f->pc_scalar_members != 12u) return bad_why;
        if (f->cs_state_sgprs > 1u) return bad_why;
        if (f->cs_state_sgprs == 1u) {
            if (kind != NVMTL_NATIVE_ABI_SET0_MIXED || f->set0_samplers == 0u) return bad_why;
            if (f->cs_state_user_sgpr != f->set0_ptr_sgprs + f->pc_scalar_used) return bad_why;
        }
        const uint32_t words = f->set0_ptr_sgprs + f->pc_scalar_used + f->cs_state_sgprs;
        if (words > 16u) return bad_why;
        if (f->user_sgpr != words) return bad_why;
        return NVMTL_NATIVE_OK;
    }

    /* 2b. The block itself must be exactly N 64-bit pointers plus at most one scalar, and nothing else. */
    if (!nvmtl_native_abi_user_data_words(f)) return NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;
    if (f->pc_bda_members == 0u) return NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;

    /* 5. The compiler's USER_SGPR must equal the words the block lowers to, or the shader reads registers the CP
     *    never wrote. */
    if (f->user_sgpr != nvmtl_native_abi_user_data_words(f)) return NVMTL_NATIVE_FALLBACK_NON_BUFFER_BINDING;

    return NVMTL_NATIVE_OK;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NVMTL_NATIVE_ABI_H */
