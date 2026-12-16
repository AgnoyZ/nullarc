/*
 * native_compute_radv_bench.cpp - Stage 1C: the RADV side of the Native-vs-RADV comparison.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Runs the *same* vecadd_u32 kernel the native PM4 path runs - same GLSL source, same SPIR-V, same 4096-element
 * workload - through the project's live RADV/ACO Vulkan driver, and reports submit-to-fence latency over N
 * iterations. The point is an apples-to-apples number: the native path submits a hand-built PM4 IB on the compute
 * ring; this submits the equivalent Vulkan command buffer on the same ring, through the same kernel and the same
 * Mesa RADV build.
 *
 * The kernel takes three 64-bit buffer device addresses plus a count in its push constants, exactly as the native
 * path's COMPUTE_USER_DATA_0..6 do. RADV lowers the same push-constant block the same way, so the two dispatches
 * differ only in who built the command stream.
 *
 * This tool does submit GPU work: it is a live benchmark, run only after owner approval. It changes nothing on the
 * system - no kext, bundle, AuxKC, EFI, NMTrustList or WindowServer state - and it uses only the Vulkan API.
 *
 * Usage: native_compute_radv_bench [--iters N] [--elements N] [--batch N] [--verify-only] [--no-submit]
 *   --iters N        latency iterations (default 50)
 *   --elements N     element count (default 4096)
 *   --batch N        record N dispatches in ONE command buffer, each after a compute-to-compute memory barrier,
 *                    and submit them in a single vkQueueSubmit (default 1). The apples-to-apples Phase 2 comparison
 *                    for the native batch engine's single-IB path.
 *   --verify-only    one dispatch, verify the result, do not time anything
 *   --no-submit      create everything and stop before the first vkQueueSubmit
 *
 * Exit codes: 0 ok; 2 usage; 3 no ICD/device; 4 a Vulkan call failed; 5 allocation failed;
 *             6 pipeline failed; 7 submit/fence failed; 8 readback mismatch.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dlfcn.h>
#include <time.h>
#include <mach/mach_time.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "nvmtl_gfx1103_vecadd_spv.h"
#include "nvmtl_gfx1103_vecadd_set0_u32_spv.h"
#include "nvmtl_gfx1103_matmul_f32_spv.h"
#include "nvmtl_gfx1103_conv2d_f32_spv.h"
#include "nvmtl_gfx1103_reduce_f32_spv.h"

static const char *kDefaultIcd = "/Library/GPUBundles/nvmtl/libvulkan.1.4.362.dylib";
static const char *kDefaultManifest = "/Library/GPUBundles/nvmtl/radeon_icd.json";

typedef PFN_vkGetInstanceProcAddr (*gipa_t)(VkInstance, const char *);
typedef VkResult (*negotiate_fn)(uint32_t *);

static void *g_icd;
static gipa_t g_gipa;
static VkInstance g_inst;

static PFN_vkVoidFunction G(const char *name)
{
    return (PFN_vkVoidFunction)g_gipa(g_inst, name);
}

static double now_ms(void)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

/* The push-constant block the kernel declares:
 *   layout(push_constant) uniform { U32Buf A; U32Buf B; U32Buf C; uint count; } p;
 * std430, buffer_reference_align 4: two 64-bit addresses, a third, then a uint. 28 bytes, padded to 32. */
struct PushConstants {
    uint64_t A;
    uint64_t B;
    uint64_t C;
    uint32_t count;
    uint32_t pad;
};

static uint32_t find_memory_type(VkPhysicalDevice phys, uint32_t bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    ((PFN_vkGetPhysicalDeviceMemoryProperties)G("vkGetPhysicalDeviceMemoryProperties"))(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}


/* ---- Stage 2D: Set-0 storage-buffer operators and the async multi-CB RADV comparison -----------------------------
 *
 * The native side (tools/native_compute_probe.cpp --mode matmul|conv2d|reduce-f32|async-pipeline) runs the same
 * SPIR-V through the Set-0 native PM4 path. These functions run that exact SPIR-V through the live RADV Vulkan
 * driver with the same inputs, the same grid/tg and the same 8 interleaved rounds, and carry the same abort
 * discipline as the native probe: the five debug.phx* counters and the WindowServer PID are sampled before the run
 * and after EVERY submission; any drift stops with exit 9. No kext, bundle or live state is touched. */

static const char *const kRadvFaultSysctls[] = {
    "debug.phx_pm_errors", "debug.phx_hang_kills", "debug.phx_soft_resets",
    "debug.phx_uma_vram_faults", "debug.phxfb_zc_faults",
};
static const int kRadvFaultCount = (int)(sizeof kRadvFaultSysctls / sizeof kRadvFaultSysctls[0]);

struct RadvSnap { pid_t ws; uint64_t fault[kRadvFaultCount]; int ok; };

static int radv_read_u64(const char *name, uint64_t *out)
{
    uint64_t v = 0; size_t n = sizeof v;
    if (sysctlbyname(name, &v, &n, nullptr, 0) != 0) return 0;
    *out = v; return 1;
}

static pid_t radv_ws_pid(void)
{
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t len = 0;
    if (sysctl(mib, 4, nullptr, &len, nullptr, 0) != 0 || len == 0) return 0;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(len);
    if (!procs) return 0;
    if (sysctl(mib, 4, procs, &len, nullptr, 0) != 0) { free(procs); return 0; }
    const size_t count = len / sizeof(struct kinfo_proc);
    pid_t found = 0;
    for (size_t i = 0; i < count; i++)
        if (!strcmp(procs[i].kp_proc.p_comm, "WindowServer")) { found = procs[i].kp_proc.p_pid; break; }
    free(procs);
    return found;
}

static RadvSnap radv_snapshot(void)
{
    RadvSnap s;
    memset(&s, 0, sizeof s);
    s.ws = radv_ws_pid();
    s.ok = s.ws != 0;
    for (int i = 0; i < kRadvFaultCount; i++) s.ok = s.ok && radv_read_u64(kRadvFaultSysctls[i], &s.fault[i]);
    return s;
}

static int radv_drifted(const RadvSnap *base, const char *when)
{
    const RadvSnap now = radv_snapshot();
    if (!now.ok) { fprintf(stderr, "%s: cannot read the fault counters -- stopping\n", when); return 1; }
    int moved = 0;
    if (now.ws != base->ws) { fprintf(stderr, "%s: WindowServer PID changed %d -> %d -- stopping\n", when, (int)base->ws, (int)now.ws); moved = 1; }
    for (int i = 0; i < kRadvFaultCount; i++) {
        if (now.fault[i] != base->fault[i]) {
            fprintf(stderr, "%s: fault counter %s moved %llu -> %llu -- stopping\n", when, kRadvFaultSysctls[i],
                    (unsigned long long)base->fault[i], (unsigned long long)now.fault[i]);
            moved = 1;
        }
    }
    return moved;
}

struct RadvBuf { VkBuffer buf; VkDeviceMemory mem; void *map; VkDeviceSize size; };

static int radv_create_buf(VkDevice dev, VkPhysicalDevice phys, VkDeviceSize size, RadvBuf *out)
{
    memset(out, 0, sizeof *out);
    out->size = size;
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    if (((PFN_vkCreateBuffer)G("vkCreateBuffer"))(dev, &bci, NULL, &out->buf) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    ((PFN_vkGetBufferMemoryRequirements)G("vkGetBufferMemoryRequirements"))(dev, out->buf, &mr);
    const uint32_t type = find_memory_type(phys, mr.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type == UINT32_MAX) return 0;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size, .memoryTypeIndex = type };
    if (((PFN_vkAllocateMemory)G("vkAllocateMemory"))(dev, &mai, NULL, &out->mem) != VK_SUCCESS) return 0;
    if (((PFN_vkBindBufferMemory)G("vkBindBufferMemory"))(dev, out->buf, out->mem, 0) != VK_SUCCESS) return 0;
    if (((PFN_vkMapMemory)G("vkMapMemory"))(dev, out->mem, 0, VK_WHOLE_SIZE, 0, &out->map) != VK_SUCCESS) return 0;
    return 1;
}

struct RadvKernel {
    const char *name;
    const uint32_t *spv;
    size_t spv_bytes;
    uint32_t n_bindings;
    VkDeviceSize buf_bytes[4];
    uint32_t tg[3], grid[3];
    uint32_t pc_bytes;
    int out_begin, n_out;
    int is_f32_operator;
};

static int radv_kernel_get(const char *mode, RadvKernel *k)
{
    memset(k, 0, sizeof *k);
    if (!strcmp(mode, "matmul")) {
        k->name = "matmul_f32"; k->spv = nvmtl_gfx1103_matmul_f32_spv; k->spv_bytes = sizeof nvmtl_gfx1103_matmul_f32_spv;
        k->n_bindings = 3;
        for (int i = 0; i < 3; i++) k->buf_bytes[i] = 128u * 128u * 4u;
        k->tg[0] = 16; k->tg[1] = 16; k->tg[2] = 1; k->grid[0] = 8; k->grid[1] = 8; k->grid[2] = 1;
        k->pc_bytes = 48; k->out_begin = 2; k->n_out = 1; k->is_f32_operator = 1;
        return 1;
    }
    if (!strcmp(mode, "conv2d")) {
        k->name = "conv2d_f32"; k->spv = nvmtl_gfx1103_conv2d_f32_spv; k->spv_bytes = sizeof nvmtl_gfx1103_conv2d_f32_spv;
        k->n_bindings = 4;
        k->buf_bytes[0] = 16u * 32u * 32u * 4u; k->buf_bytes[1] = 16u * 16u * 9u * 4u;
        k->buf_bytes[2] = 16u * 4u; k->buf_bytes[3] = 16u * 32u * 32u * 4u;
        k->tg[0] = 8; k->tg[1] = 8; k->tg[2] = 1; k->grid[0] = 4; k->grid[1] = 4; k->grid[2] = 16;
        k->pc_bytes = 48; k->out_begin = 3; k->n_out = 1; k->is_f32_operator = 1;
        return 1;
    }
    if (!strcmp(mode, "reduce-f32")) {
        k->name = "reduce_f32"; k->spv = nvmtl_gfx1103_reduce_f32_spv; k->spv_bytes = sizeof nvmtl_gfx1103_reduce_f32_spv;
        k->n_bindings = 3;
        k->buf_bytes[0] = 65536u * 4u; k->buf_bytes[1] = 256u * 4u; k->buf_bytes[2] = 256u * 4u;
        k->tg[0] = 64; k->tg[1] = 1; k->tg[2] = 1; k->grid[0] = 256; k->grid[1] = 1; k->grid[2] = 1;
        k->pc_bytes = 48; k->out_begin = 1; k->n_out = 2; k->is_f32_operator = 1;
        return 1;
    }
    if (!strcmp(mode, "async-pipeline")) {
        k->name = "vecadd_set0";
        k->spv = nvmtl_gfx1103_vecadd_set0_u32_spv; k->spv_bytes = sizeof nvmtl_gfx1103_vecadd_set0_u32_spv;
        k->n_bindings = 3;
        k->buf_bytes[0] = 16384u; k->buf_bytes[1] = 16384u; k->buf_bytes[2] = 16384u;
        k->tg[0] = 64; k->tg[1] = 1; k->tg[2] = 1; k->grid[0] = 64; k->grid[1] = 1; k->grid[2] = 1;
        k->pc_bytes = 4; k->out_begin = 2; k->n_out = 1; k->is_f32_operator = 0;
        return 1;
    }
    return 0;
}

static void radv_fill_and_ref(const RadvKernel *k, void *maps[4], float *ref[4])
{
    if (!strcmp(k->name, "matmul_f32")) {
        float *A = (float *)maps[0], *B = (float *)maps[1];
        for (uint32_t i = 0; i < 128u * 128u; i++) {
            A[i] = (float)((int)((i * 7u) % 11u) - 5);
            B[i] = (float)((int)((i * 5u) % 13u) - 6);
        }
        for (uint32_t i = 0; i < 128u * 128u; i++) { ref[0][i] = A[i]; ref[1][i] = B[i]; }
        for (uint32_t r = 0; r < 128u; r++)
            for (uint32_t c = 0; c < 128u; c++) {
                float acc = 0.0f;
                for (uint32_t x = 0; x < 128u; x++) acc += ref[0][r * 128u + x] * ref[1][x * 128u + c];
                ref[2][r * 128u + c] = acc;
            }
    } else if (!strcmp(k->name, "conv2d_f32")) {
        float *x = (float *)maps[0], *w = (float *)maps[1], *b = (float *)maps[2];
        for (uint32_t i = 0; i < 16u * 32u * 32u; i++) x[i] = (float)((int)((i * 3u) % 7u) - 3);
        for (uint32_t i = 0; i < 16u * 16u * 9u; i++) w[i] = (float)((int)((i * 5u) % 5u) - 2);
        for (uint32_t i = 0; i < 16u; i++) b[i] = (float)((int)i - 8);
        for (uint32_t i = 0; i < 16u * 32u * 32u; i++) ref[0][i] = x[i];
        for (uint32_t i = 0; i < 16u * 16u * 9u; i++) ref[1][i] = w[i];
        for (uint32_t i = 0; i < 16u; i++) ref[2][i] = b[i];
        for (int oc = 0; oc < 16; oc++)
            for (int oy = 0; oy < 32; oy++)
                for (int ox = 0; ox < 32; ox++) {
                    float acc = ref[2][oc];
                    for (int ic = 0; ic < 16; ic++)
                        for (int ky = 0; ky < 3; ky++) {
                            int iy = oy + ky - 1;
                            if (iy < 0 || iy >= 32) continue;
                            for (int kx = 0; kx < 3; kx++) {
                                int ix = ox + kx - 1;
                                if (ix < 0 || ix >= 32) continue;
                                acc += ref[0][(ic * 32 + iy) * 32 + ix] * ref[1][((oc * 16 + ic) * 3 + ky) * 3 + kx];
                            }
                        }
                    if (acc < 0.0f) acc = 0.0f;
                    ref[3][(oc * 32 + oy) * 32 + ox] = acc;
                }
    } else {
        float *x = (float *)maps[0];
        for (uint32_t i = 0; i < 65536u; i++) x[i] = (float)((int)(i % 17u) - 8);
        for (uint32_t i = 0; i < 65536u; i++) ref[0][i] = x[i];
        for (uint32_t wg = 0; wg < 256u; wg++) {
            float s = 0.0f, mx = -1.0e38f;
            for (uint32_t j = 0; j < 256u; j++) {
                const float v = ref[0][wg * 256u + j];
                s += v; if (v > mx) mx = v;
            }
            ref[1][wg] = s; ref[2][wg] = mx;
        }
    }
}

static int radv_compare(const RadvKernel *k, void *maps[4], float *ref[4], uint32_t *out_bad, double *out_max)
{
    uint32_t bad = 0; double mx = 0.0;
    for (int o = 0; o < k->n_out; o++) {
        const int b = k->out_begin + o;
        const float *got = (const float *)maps[b];
        const uint32_t n = (uint32_t)(k->buf_bytes[b] / 4u);
        for (uint32_t i = 0; i < n; i++) {
            const double d = (double)got[i] - (double)ref[b][i];
            const double ad = d < 0 ? -d : d;
            if (ad > mx) mx = ad;
            if (!(ad <= 1e-5)) bad++;
        }
    }
    if (out_bad) *out_bad = bad;
    if (out_max) *out_max = mx;
    return bad == 0;
}

static void radv_push_block(const RadvKernel *k, uint8_t out[48])
{
    uint32_t w[12];
    for (int d = 0; d < 3; d++) w[d] = k->grid[d] * k->tg[d];
    w[3] = w[4] = w[5] = 0; w[6] = w[7] = w[8] = 0;
    w[9] = k->grid[0]; w[10] = k->grid[1]; w[11] = k->grid[2];
    memcpy(out, w, sizeof w);
}

static int radv2d_run_operator(const char *mode, int iters, VkDevice dev, VkPhysicalDevice phys,
                               VkQueue queue, const RadvSnap *before)
{
    RadvKernel k;
    if (!radv_kernel_get(mode, &k)) { fprintf(stderr, "unknown mode %s\n", mode); return 2; }
    printf("%s: RADV live run, %u Set-0 storage buffers, %u used push constants, iters %d\n",
           k.name, k.n_bindings, k.pc_bytes == 48 ? 0u : 1u, iters);

    VkDescriptorSetLayoutBinding binds[4];
    memset(binds, 0, sizeof binds);
    for (uint32_t b = 0; b < k.n_bindings; b++) {
        binds[b].binding = b;
        binds[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binds[b].descriptorCount = 1;
        binds[b].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = k.n_bindings, .pBindings = binds };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (((PFN_vkCreateDescriptorSetLayout)G("vkCreateDescriptorSetLayout"))(dev, &dslci, NULL, &dsl) != VK_SUCCESS) return 4;

    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, k.pc_bytes };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (((PFN_vkCreatePipelineLayout)G("vkCreatePipelineLayout"))(dev, &plci, NULL, &layout) != VK_SUCCESS) return 4;

    VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = k.spv_bytes, .pCode = k.spv };
    VkShaderModule module = VK_NULL_HANDLE;
    if (((PFN_vkCreateShaderModule)G("vkCreateShaderModule"))(dev, &smci, NULL, &module) != VK_SUCCESS) return 6;
    VkComputePipelineCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main" },
        .layout = layout };
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (((PFN_vkCreateComputePipelines)G("vkCreateComputePipelines"))(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline) != VK_SUCCESS) return 6;

    RadvBuf bufs[4];
    void *maps[4] = { NULL, NULL, NULL, NULL };
    float *ref[4] = { NULL, NULL, NULL, NULL };
    for (uint32_t b = 0; b < k.n_bindings; b++) {
        if (!radv_create_buf(dev, phys, k.buf_bytes[b], &bufs[b])) return 5;
        maps[b] = bufs[b].map;
        ref[b] = (float *)calloc(1, (size_t)k.buf_bytes[b]);
        if (!ref[b]) return 5;
    }
    radv_fill_and_ref(&k, maps, ref);

    VkDescriptorPoolSize psz = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, k.n_bindings };
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &psz };
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    if (((PFN_vkCreateDescriptorPool)G("vkCreateDescriptorPool"))(dev, &dpci, NULL, &dpool) != VK_SUCCESS) return 4;
    VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    VkDescriptorSet dset = VK_NULL_HANDLE;
    if (((PFN_vkAllocateDescriptorSets)G("vkAllocateDescriptorSets"))(dev, &dsai, &dset) != VK_SUCCESS) return 4;
    VkDescriptorBufferInfo dbi[4];
    VkWriteDescriptorSet writes[4];
    for (uint32_t b = 0; b < k.n_bindings; b++) {
        dbi[b] = (VkDescriptorBufferInfo){ bufs[b].buf, 0, VK_WHOLE_SIZE };
        writes[b] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = dset, .dstBinding = b, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[b] };
    }
    ((PFN_vkUpdateDescriptorSets)G("vkUpdateDescriptorSets"))(dev, k.n_bindings, writes, 0, NULL);

    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandPool cpool = VK_NULL_HANDLE;
    if (((PFN_vkCreateCommandPool)G("vkCreateCommandPool"))(dev, &pci, NULL, &cpool) != VK_SUCCESS) return 4;
    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (((PFN_vkAllocateCommandBuffers)G("vkAllocateCommandBuffers"))(dev, &cbai, &cmd) != VK_SUCCESS) return 4;
    VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    ((PFN_vkBeginCommandBuffer)G("vkBeginCommandBuffer"))(cmd, &cbbi);
    ((PFN_vkCmdBindPipeline)G("vkCmdBindPipeline"))(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    ((PFN_vkCmdBindDescriptorSets)G("vkCmdBindDescriptorSets"))(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &dset, 0, NULL);
    uint8_t pc[48]; memset(pc, 0, sizeof pc);
    if (k.pc_bytes == 48) radv_push_block(&k, pc);
    else { const uint32_t count = 4096u; memcpy(pc, &count, sizeof count); }
    ((PFN_vkCmdPushConstants)G("vkCmdPushConstants"))(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, k.pc_bytes, pc);
    ((PFN_vkCmdDispatch)G("vkCmdDispatch"))(cmd, k.grid[0], k.grid[1], k.grid[2]);
    if (((PFN_vkEndCommandBuffer)G("vkEndCommandBuffer"))(cmd) != VK_SUCCESS) return 4;

    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    if (((PFN_vkCreateFence)G("vkCreateFence"))(dev, &fci, NULL, &fence) != VK_SUCCESS) return 4;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };

    /* First (risky) submission. */
    for (int o = 0; o < k.n_out; o++) memset(maps[k.out_begin + o], 0xA5, (size_t)k.buf_bytes[k.out_begin + o]);
    __sync_synchronize();
    const double t0 = now_ms();
    if (((PFN_vkQueueSubmit)G("vkQueueSubmit"))(queue, 1, &si, fence) != VK_SUCCESS) return 7;
    if (((PFN_vkWaitForFences)G("vkWaitForFences"))(dev, 1, &fence, VK_TRUE, 2000000000ull) != VK_SUCCESS) return 7;
    const double t1 = now_ms();
    if (radv_drifted(before, "after the first RADV submit")) return 9;
    __sync_synchronize();
    uint32_t bad = 0; double max_err = 0;
    int ok = radv_compare(&k, maps, ref, &bad, &max_err);
    printf("%s: RADV first submit %.3f ms, readback %s (max abs err %.3g, %u mismatches)\n",
           k.name, t1 - t0, ok ? "bit-exact within 1e-5" : "MISMATCH", max_err, bad);
    if (!ok) return 8;

    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) return 5;
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        for (int o = 0; o < k.n_out; o++) memset(maps[k.out_begin + o], 0xA5, (size_t)k.buf_bytes[k.out_begin + o]);
        __sync_synchronize();
        ((PFN_vkResetFences)G("vkResetFences"))(dev, 1, &fence);
        const double a = now_ms();
        if (((PFN_vkQueueSubmit)G("vkQueueSubmit"))(queue, 1, &si, fence) != VK_SUCCESS) break;
        if (((PFN_vkWaitForFences)G("vkWaitForFences"))(dev, 1, &fence, VK_TRUE, 2000000000ull) != VK_SUCCESS) break;
        lat[measured++] = now_ms() - a;
        if (radv_drifted(before, "during the RADV latency loop")) { free(lat); return 9; }
    }
    if (!measured) { free(lat); return 7; }
    qsort(lat, (size_t)measured, sizeof(double), cmp_double);
    const double median = lat[measured / 2];
    free(lat);
    __sync_synchronize();
    ok = radv_compare(&k, maps, ref, &bad, &max_err);
    if (!ok) { fprintf(stderr, "%s: RADV readback mismatch after timing\n", k.name); return 8; }
    printf("%s: RADV latency %d/%d submissions, median %.3f ms, max abs err %.3g\n", k.name, measured, iters, median, max_err);
    printf("RESULT: PASS - RADV %s, %d submissions, median %.3f ms, max abs err %.3g\n", k.name, measured, median, max_err);
    return 0;
}

static int radv2d_run_async_pipeline(uint32_t total, int iters, VkDevice dev, VkPhysicalDevice phys,
                                     VkQueue queue, const RadvSnap *before)
{
    RadvKernel k;
    if (!radv_kernel_get("async-pipeline", &k)) return 2;
    if (total == 0 || total > 256) { fprintf(stderr, "--total out of range\n"); return 2; }
    printf("async-pipeline: RADV live run, %u command buffers/batch, %d batches, vecadd_set0 4096 elements\n",
           total, iters);

    VkDescriptorSetLayoutBinding binds[3];
    memset(binds, 0, sizeof binds);
    for (uint32_t b = 0; b < 3; b++) {
        binds[b].binding = b; binds[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        binds[b].descriptorCount = 1; binds[b].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 3, .pBindings = binds };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (((PFN_vkCreateDescriptorSetLayout)G("vkCreateDescriptorSetLayout"))(dev, &dslci, NULL, &dsl) != VK_SUCCESS) return 4;
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (((PFN_vkCreatePipelineLayout)G("vkCreatePipelineLayout"))(dev, &plci, NULL, &layout) != VK_SUCCESS) return 4;
    VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = k.spv_bytes, .pCode = k.spv };
    VkShaderModule module = VK_NULL_HANDLE;
    if (((PFN_vkCreateShaderModule)G("vkCreateShaderModule"))(dev, &smci, NULL, &module) != VK_SUCCESS) return 6;
    VkComputePipelineCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main" },
        .layout = layout };
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (((PFN_vkCreateComputePipelines)G("vkCreateComputePipelines"))(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline) != VK_SUCCESS) return 6;

    const VkDeviceSize bytes = 4096u * 4u;
    RadvBuf A, B;
    if (!radv_create_buf(dev, phys, bytes, &A) || !radv_create_buf(dev, phys, bytes, &B)) return 5;
    uint32_t *am = (uint32_t *)A.map, *bm = (uint32_t *)B.map;
    for (uint32_t i = 0; i < 4096u; i++) { am[i] = i; bm[i] = i * 3u; }
    RadvBuf *C = (RadvBuf *)calloc(total, sizeof *C);
    if (!C) return 5;
    for (uint32_t i = 0; i < total; i++) if (!radv_create_buf(dev, phys, bytes, &C[i])) return 5;

    VkDescriptorPoolSize psz = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, total * 3u };
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = total, .poolSizeCount = 1, .pPoolSizes = &psz };
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    if (((PFN_vkCreateDescriptorPool)G("vkCreateDescriptorPool"))(dev, &dpci, NULL, &dpool) != VK_SUCCESS) return 4;
    VkDescriptorSet *sets = (VkDescriptorSet *)calloc(total, sizeof *sets);
    VkDescriptorSetLayout *layouts = (VkDescriptorSetLayout *)calloc(total, sizeof *layouts);
    VkCommandBuffer *cmds = (VkCommandBuffer *)calloc(total, sizeof *cmds);
    VkFence *fences = (VkFence *)calloc(total, sizeof *fences);
    if (!sets || !layouts || !cmds || !fences) return 5;
    for (uint32_t i = 0; i < total; i++) layouts[i] = dsl;
    VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dpool, .descriptorSetCount = total, .pSetLayouts = layouts };
    if (((PFN_vkAllocateDescriptorSets)G("vkAllocateDescriptorSets"))(dev, &dsai, sets) != VK_SUCCESS) return 4;
    VkDescriptorBufferInfo dbi[3];
    VkWriteDescriptorSet w[3];
    for (uint32_t i = 0; i < total; i++) {
        dbi[0] = (VkDescriptorBufferInfo){ A.buf, 0, VK_WHOLE_SIZE };
        dbi[1] = (VkDescriptorBufferInfo){ B.buf, 0, VK_WHOLE_SIZE };
        dbi[2] = (VkDescriptorBufferInfo){ C[i].buf, 0, VK_WHOLE_SIZE };
        for (int b = 0; b < 3; b++) w[b] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = sets[i], .dstBinding = (uint32_t)b, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi[b] };
        ((PFN_vkUpdateDescriptorSets)G("vkUpdateDescriptorSets"))(dev, 3, w, 0, NULL);
    }

    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandPool cpool = VK_NULL_HANDLE;
    if (((PFN_vkCreateCommandPool)G("vkCreateCommandPool"))(dev, &pci, NULL, &cpool) != VK_SUCCESS) return 4;
    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = total };
    if (((PFN_vkAllocateCommandBuffers)G("vkAllocateCommandBuffers"))(dev, &cbai, cmds) != VK_SUCCESS) return 4;
    const uint32_t count = 4096u;
    for (uint32_t i = 0; i < total; i++) {
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        ((PFN_vkBeginCommandBuffer)G("vkBeginCommandBuffer"))(cmds[i], &bi);
        ((PFN_vkCmdBindPipeline)G("vkCmdBindPipeline"))(cmds[i], VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        ((PFN_vkCmdBindDescriptorSets)G("vkCmdBindDescriptorSets"))(cmds[i], VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &sets[i], 0, NULL);
        ((PFN_vkCmdPushConstants)G("vkCmdPushConstants"))(cmds[i], layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &count);
        ((PFN_vkCmdDispatch)G("vkCmdDispatch"))(cmds[i], 64, 1, 1);
        if (((PFN_vkEndCommandBuffer)G("vkEndCommandBuffer"))(cmds[i]) != VK_SUCCESS) return 4;
        VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        if (((PFN_vkCreateFence)G("vkCreateFence"))(dev, &fci, NULL, &fences[i]) != VK_SUCCESS) return 4;
    }
    (void)count;

    double *async_lat = (double *)calloc((size_t)iters, sizeof *async_lat);
    double *sync_lat = (double *)calloc((size_t)iters, sizeof *sync_lat);
    if (!async_lat || !sync_lat) return 5;
    /* One verification batch first: submit all, wait all, verify every CB. */
    {
        for (uint32_t i = 0; i < total; i++) memset(C[i].map, 0xEF, (size_t)bytes);
        __sync_synchronize();
        for (uint32_t i = 0; i < total; i++) {
            VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmds[i] };
            if (((PFN_vkQueueSubmit)G("vkQueueSubmit"))(queue, 1, &si, fences[i]) != VK_SUCCESS) return 7;
            if (radv_drifted(before, "after a RADV async-pipeline submit")) return 9;
        }
        if (((PFN_vkWaitForFences)G("vkWaitForFences"))(dev, total, fences, VK_TRUE, 5000000000ull) != VK_SUCCESS) return 7;
        __sync_synchronize();
        uint32_t bad = 0;
        for (uint32_t i = 0; i < total; i++) {
            const uint32_t *ci = (const uint32_t *)C[i].map;
            for (uint32_t j = 0; j < 4096u; j++) if (ci[j] != j * 4u) bad++;
        }
        if (bad) { fprintf(stderr, "async-pipeline: RADV verification batch had %u wrong elements\n", bad); return 8; }
        for (uint32_t i = 0; i < total; i++) ((PFN_vkResetFences)G("vkResetFences"))(dev, 1, &fences[i]);
    }

    int am_measured = 0;
    for (int it = 0; it < iters; it++) {
        for (uint32_t i = 0; i < total; i++) memset(C[i].map, 0xEF, (size_t)bytes);
        __sync_synchronize();
        const double a = now_ms();
        for (uint32_t i = 0; i < total; i++) {
            VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmds[i] };
            if (((PFN_vkQueueSubmit)G("vkQueueSubmit"))(queue, 1, &si, fences[i]) != VK_SUCCESS) break;
            if (radv_drifted(before, "during the RADV async-pipeline loop")) { free(async_lat); free(sync_lat); return 9; }
        }
        if (((PFN_vkWaitForFences)G("vkWaitForFences"))(dev, total, fences, VK_TRUE, 5000000000ull) != VK_SUCCESS) break;
        async_lat[am_measured++] = now_ms() - a;
        for (uint32_t i = 0; i < total; i++) ((PFN_vkResetFences)G("vkResetFences"))(dev, 1, &fences[i]);
    }
    if (!am_measured) { free(async_lat); free(sync_lat); return 7; }
    qsort(async_lat, (size_t)am_measured, sizeof(double), cmp_double);
    const double async_med = async_lat[am_measured / 2];

    int sm_measured = 0;
    for (int it = 0; it < iters; it++) {
        for (uint32_t i = 0; i < total; i++) memset(C[i].map, 0xEF, (size_t)bytes);
        __sync_synchronize();
        const double a = now_ms();
        for (uint32_t i = 0; i < total; i++) {
            VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmds[i] };
            if (((PFN_vkQueueSubmit)G("vkQueueSubmit"))(queue, 1, &si, fences[i]) != VK_SUCCESS) break;
            if (((PFN_vkWaitForFences)G("vkWaitForFences"))(dev, 1, &fences[i], VK_TRUE, 2000000000ull) != VK_SUCCESS) break;
            if (radv_drifted(before, "during the RADV sync-pipeline loop")) { free(async_lat); free(sync_lat); return 9; }
            ((PFN_vkResetFences)G("vkResetFences"))(dev, 1, &fences[i]);
        }
        sync_lat[sm_measured++] = now_ms() - a;
    }
    if (!sm_measured) { free(async_lat); free(sync_lat); return 7; }
    qsort(sync_lat, (size_t)sm_measured, sizeof(double), cmp_double);
    const double sync_med = sync_lat[sm_measured / 2];
    free(async_lat); free(sync_lat);
    const double async_per_cb = async_med / (double)total;
    const double sync_per_cb = sync_med / (double)total;
    printf("async-pipeline: RADV %u CBs/batch, %d batches; async median %.3f ms/batch (%.3f us/CB), sync median %.3f ms/batch (%.3f us/CB)\n",
           total, iters, async_med, async_per_cb * 1000.0, sync_med, sync_per_cb * 1000.0);
    printf("RESULT: PASS - RADV async-pipeline, %u CBs/batch, async median %.3f ms (%.3f us/CB), sync median %.3f ms (%.3f us/CB)\n",
           total, async_med, async_per_cb * 1000.0, sync_med, sync_per_cb * 1000.0);
    return 0;
}

int main(int argc, char **argv)
{
    int iters = 50;
    uint32_t elements = 4096;
    uint32_t batch = 1;
    uint32_t total = 64;
    int verify_only = 0;
    int no_submit = 0;
    const char *mode = "vecadd";
    const char *icd = kDefaultIcd;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--iters") && i + 1 < argc) iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--elements") && i + 1 < argc) elements = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--batch") && i + 1 < argc) batch = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--total") && i + 1 < argc) total = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--mode") && i + 1 < argc) mode = argv[++i];
        else if (!strcmp(argv[i], "--verify-only")) verify_only = 1;
        else if (!strcmp(argv[i], "--no-submit")) no_submit = 1;
        else if (!strcmp(argv[i], "--icd") && i + 1 < argc) icd = argv[++i];
        else {
            fprintf(stderr, "usage: %s [--iters N] [--elements N] [--batch N] [--total N] "
                            "[--mode vecadd|matmul|conv2d|reduce-f32|async-pipeline] [--verify-only] [--no-submit]\n",
                    argv[0]);
            return 2;
        }
    }
    if (iters < 1 || iters > 10000) { fprintf(stderr, "iters out of range\n"); return 2; }
    if (elements == 0 || elements > (1u << 22)) { fprintf(stderr, "elements out of range\n"); return 2; }
    if (batch == 0 || batch > 256u) { fprintf(stderr, "--batch out of range (1..256)\n"); return 2; }

    /* The ICD is reached directly, but the driver still reads the ICD manifest path to find its own state, and
     * Mesa's RADV_PERFTEST must carry cswave32 so the kernel compiles Wave32 exactly as the native ISA was
     * extracted. Setting both here makes a plain `./build/tools/native_compute_radv_bench` work. */
    setenv("VK_ICD_FILENAMES", kDefaultManifest, 0);
    setenv("VK_DRIVER_FILES", kDefaultManifest, 0);
    setenv("RADV_PERFTEST", "cswave32", 0);

    g_icd = dlopen(icd, RTLD_NOW | RTLD_LOCAL);
    if (!g_icd) { fprintf(stderr, "%s: cannot open %s\n", argv[0], icd); return 3; }
    g_gipa = (gipa_t)dlsym(g_icd, "vkGetInstanceProcAddr");
    if (!g_gipa) { fprintf(stderr, "%s: %s is not a Vulkan loader\n", argv[0], icd); return 3; }
    /* The loader performs this handshake itself; when it is absent the ICD still needs the version agreed. */
    negotiate_fn negotiate = (negotiate_fn)dlsym(g_icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (negotiate) { uint32_t v = 7; (void)negotiate(&v); }

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "native_compute_radv_bench",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)G("vkCreateInstance");
    if (!create_instance || create_instance(&ici, NULL, &g_inst) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreateInstance failed\n", argv[0]);
        return 4;
    }

    uint32_t phys_count = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    PFN_vkEnumeratePhysicalDevices enum_phys = (PFN_vkEnumeratePhysicalDevices)G("vkEnumeratePhysicalDevices");
    if (!enum_phys || enum_phys(g_inst, &phys_count, &phys) != VK_SUCCESS || !phys) {
        fprintf(stderr, "%s: no physical device\n", argv[0]);
        return 3;
    }
    VkPhysicalDeviceProperties props;
    ((PFN_vkGetPhysicalDeviceProperties)G("vkGetPhysicalDeviceProperties"))(phys, &props);
    printf("%s: device %s (vendor 0x%04X device 0x%04X)\n", argv[0], props.deviceName, props.vendorID,
           props.deviceID);

    uint32_t qf_count = 0;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_qf =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)G("vkGetPhysicalDeviceQueueFamilyProperties");
    get_qf(phys, &qf_count, NULL);
    VkQueueFamilyProperties qf[16];
    if (qf_count > 16) qf_count = 16;
    get_qf(phys, &qf_count, qf);
    uint32_t qfam = 0;
    for (uint32_t q = 0; q < qf_count; q++)
        if ((qf[q].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            qfam = q;
            break;
        }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = qfam,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    /* The kernel addresses buffers through buffer device addresses, so the feature must be on. */
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .bufferDeviceAddress = VK_TRUE,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &f12,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
    };
    VkDevice dev = VK_NULL_HANDLE;
    PFN_vkCreateDevice create_device = (PFN_vkCreateDevice)G("vkCreateDevice");
    if (!create_device || create_device(phys, &dci, NULL, &dev) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreateDevice failed\n", argv[0]);
        return 4;
    }
    VkQueue queue = VK_NULL_HANDLE;
    ((PFN_vkGetDeviceQueue)G("vkGetDeviceQueue"))(dev, qfam, 0, &queue);

    if (strcmp(mode, "vecadd") != 0) {
        const RadvSnap before = radv_snapshot();
        if (!before.ok) { fprintf(stderr, "cannot read the pre-run snapshot\n"); return 3; }
        printf("%s: WindowServer=%d", argv[0], (int)before.ws);
        for (int i = 0; i < kRadvFaultCount; i++) printf(" %s=%llu", kRadvFaultSysctls[i] + 6, (unsigned long long)before.fault[i]);
        printf("\n");
        int rc;
        if (!strcmp(mode, "matmul") || !strcmp(mode, "conv2d") || !strcmp(mode, "reduce-f32"))
            rc = radv2d_run_operator(mode, iters, dev, phys, queue, &before);
        else if (!strcmp(mode, "async-pipeline"))
            rc = radv2d_run_async_pipeline(total, iters, dev, phys, queue, &before);
        else { fprintf(stderr, "unknown mode '%s'\n", mode); return 2; }
        const RadvSnap after = radv_snapshot();
        printf("after : WindowServer=%d", (int)after.ws);
        for (int i = 0; i < kRadvFaultCount; i++) printf(" %s=%llu", kRadvFaultSysctls[i] + 6, (unsigned long long)after.fault[i]);
        printf("\n");
        if (after.ok && rc == 0) {
            if (after.ws != before.ws) rc = 9;
            for (int i = 0; i < kRadvFaultCount; i++) if (after.fault[i] != before.fault[i]) rc = 9;
            if (rc == 9) fprintf(stderr, "fault counter or WindowServer moved after the run\n");
        }
        return rc;
    }

    /* ---- the pipeline: the exact same SPIR-V the native path's ISA came from ---- */
    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof nvmtl_gfx1103_vecadd_spv,
        .pCode = nvmtl_gfx1103_vecadd_spv,
    };
    VkShaderModule module = VK_NULL_HANDLE;
    if (((PFN_vkCreateShaderModule)G("vkCreateShaderModule"))(dev, &smci, NULL, &module) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreateShaderModule failed\n", argv[0]);
        return 6;
    }
    VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
                                .offset = 0, .size = sizeof(PushConstants) };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (((PFN_vkCreatePipelineLayout)G("vkCreatePipelineLayout"))(dev, &plci, NULL, &layout) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreatePipelineLayout failed\n", argv[0]);
        return 6;
    }
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = module,
            .pName = "main",
        },
        .layout = layout,
    };
    VkPipeline pipeline = VK_NULL_HANDLE;
    if (((PFN_vkCreateComputePipelines)G("vkCreateComputePipelines"))(dev, VK_NULL_HANDLE, 1, &cpci, NULL,
                                                                     &pipeline) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreateComputePipelines failed\n", argv[0]);
        return 6;
    }

    /* ---- three buffers, device-addressable and host visible, so the addresses match the native path ---- */
    const VkDeviceSize bytes = (VkDeviceSize)elements * sizeof(uint32_t);
    VkBuffer buffers[3] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkDeviceMemory memory[3] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    uint32_t *cpu[3] = { NULL, NULL, NULL };
    uint64_t bda[3] = { 0, 0, 0 };

    for (int b = 0; b < 3; b++) {
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = bytes,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        };
        if (((PFN_vkCreateBuffer)G("vkCreateBuffer"))(dev, &bci, NULL, &buffers[b]) != VK_SUCCESS) {
            fprintf(stderr, "%s: vkCreateBuffer %d failed\n", argv[0], b);
            return 5;
        }
        VkMemoryRequirements mr;
        ((PFN_vkGetBufferMemoryRequirements)G("vkGetBufferMemoryRequirements"))(dev, buffers[b], &mr);
        const uint32_t type = find_memory_type(phys, mr.memoryTypeBits,
                                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (type == UINT32_MAX) { fprintf(stderr, "%s: no host-visible memory type\n", argv[0]); return 5; }
        VkMemoryAllocateFlagsInfo flags = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
            .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
        };
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &flags,
            .allocationSize = mr.size,
            .memoryTypeIndex = type,
        };
        if (((PFN_vkAllocateMemory)G("vkAllocateMemory"))(dev, &mai, NULL, &memory[b]) != VK_SUCCESS) {
            fprintf(stderr, "%s: vkAllocateMemory %d failed\n", argv[0], b);
            return 5;
        }
        if (((PFN_vkBindBufferMemory)G("vkBindBufferMemory"))(dev, buffers[b], memory[b], 0) != VK_SUCCESS) {
            fprintf(stderr, "%s: vkBindBufferMemory %d failed\n", argv[0], b);
            return 5;
        }
        if (((PFN_vkMapMemory)G("vkMapMemory"))(dev, memory[b], 0, VK_WHOLE_SIZE, 0,
                                                (void **)&cpu[b]) != VK_SUCCESS) {
            fprintf(stderr, "%s: vkMapMemory %d failed\n", argv[0], b);
            return 5;
        }
        VkBufferDeviceAddressInfo bdai = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
            .buffer = buffers[b],
        };
        bda[b] = ((PFN_vkGetBufferDeviceAddress)G("vkGetBufferDeviceAddress"))(dev, &bdai);
        if (!bda[b]) { fprintf(stderr, "%s: buffer %d has no device address\n", argv[0], b); return 5; }
    }

    /* Stage the inputs exactly as the native probe does: A[i] = i, B[i] = i * 3, so C[i] = i * 4. */
    for (uint32_t i = 0; i < elements; i++) {
        cpu[0][i] = i;
        cpu[1][i] = i * 3u;
        cpu[2][i] = 0xDEADBEEFu;
    }

    /* ---- the command buffer: one dispatch, recorded once and resubmitted ---- */
    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = qfam,
    };
    VkCommandPool pool = VK_NULL_HANDLE;
    if (((PFN_vkCreateCommandPool)G("vkCreateCommandPool"))(dev, &pci, NULL, &pool) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreateCommandPool failed\n", argv[0]);
        return 4;
    }
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (((PFN_vkAllocateCommandBuffers)G("vkAllocateCommandBuffers"))(dev, &cbai, &cmd) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkAllocateCommandBuffers failed\n", argv[0]);
        return 4;
    }
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    ((PFN_vkBeginCommandBuffer)G("vkBeginCommandBuffer"))(cmd, &bi);
    ((PFN_vkCmdBindPipeline)G("vkCmdBindPipeline"))(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);

    /* --batch N: N dispatches in ONE command buffer, submitted in ONE vkQueueSubmit, which is the RADV-side
     * apples-to-apples for the native batch engine's single-IB path.
     *
     * With N == 1 the shape is the Stage 1C benchmark: C = A + B.
     *
     * With N > 1 the dispatches form the SAME dependent chain the native --mode batch-vecadd builds: dispatch 0 is
     * C = A + B, and every later dispatch is C = C + B, so after N steps C[i] == A[i] + N*B[i]. Each step after the
     * first is separated by a compute-to-compute memory barrier (a full pipeline barrier with COMPUTE_SHADER stages
     * and SHADER_WRITE|SHADER_READ access), so RADV emits the same kind of CS_PARTIAL_FLUSH + cache flush the native
     * inter-dispatch sync does. That is what makes the two numbers comparable: same kernel, same chain, same
     * visibility requirement, one submit. */
    const uint32_t groups = (elements + 63u) / 64u;
    const PFN_vkCmdDispatch dispatch = (PFN_vkCmdDispatch)G("vkCmdDispatch");
    const PFN_vkCmdPushConstants push_constants = (PFN_vkCmdPushConstants)G("vkCmdPushConstants");
    const PFN_vkCmdPipelineBarrier barrier = (PFN_vkCmdPipelineBarrier)G("vkCmdPipelineBarrier");

    if (batch > 1 && !barrier) {
        fprintf(stderr, "%s: vkCmdPipelineBarrier is unavailable, cannot record a %u-dispatch chain\n", argv[0], batch);
        return 4;
    }

    for (uint32_t step = 0; step < batch; step++) {
        if (step > 0) {
            /* Compute writes -> compute reads. A full memory barrier, so the next dispatch's loads observe the
             * previous dispatch's stores, exactly the visibility the native ACQUIRE_MEM provides. */
            VkMemoryBarrier mb = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            };
            barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, NULL, 0, NULL);
        }
        /* Step 0: C = A + B. Step k > 0: C = C + B (A aliases C, so the kernel accumulates). */
        const uint64_t a = (step == 0) ? bda[0] : bda[2];
        PushConstants step_pc = { .A = a, .B = bda[1], .C = bda[2], .count = elements, .pad = 0 };
        push_constants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof step_pc, &step_pc);
        dispatch(cmd, groups, 1, 1);
    }
    if (((PFN_vkEndCommandBuffer)G("vkEndCommandBuffer"))(cmd) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkEndCommandBuffer failed\n", argv[0]);
        return 4;
    }
    if (batch > 1)
        printf("command buffer: %u dispatches (dependent chain C += B) in one submit, %u groups each\n", batch, groups);

    if (no_submit) {
        printf("--no-submit: pipeline and command buffer ready, nothing submitted\n");
        return 0;
    }

    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    if (((PFN_vkCreateFence)G("vkCreateFence"))(dev, &fci, NULL, &fence) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreateFence failed\n", argv[0]);
        return 4;
    }
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };

    /* ---- one dispatch, verify ---- */
    for (uint32_t i = 0; i < elements; i++) cpu[2][i] = 0xDEADBEEFu;
    __sync_synchronize();
    if (((PFN_vkQueueSubmit)G("vkQueueSubmit"))(queue, 1, &si, fence) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkQueueSubmit failed\n", argv[0]);
        return 7;
    }
    if (((PFN_vkWaitForFences)G("vkWaitForFences"))(dev, 1, &fence, VK_TRUE, 2000000000ull) != VK_SUCCESS) {
        fprintf(stderr, "%s: the first fence did not signal\n", argv[0]);
        return 7;
    }
    __sync_synchronize();
    uint32_t mismatches = 0, first_bad = 0;
    for (uint32_t i = 0; i < elements; i++) {
        /* batch == 1: C[i] = A[i] + B[i] = i + i*3 = i*4. batch > 1: C[i] = A[i] + batch*B[i] = i + batch*i*3. */
        const uint32_t want = i + batch * (i * 3u);
        if (cpu[2][i] != want) { if (!mismatches) first_bad = i; mismatches++; }
    }
    printf("readback: %u/%u elements match (C[i] == A[i] + %u*B[i]), %u mismatches", elements - mismatches,
           elements, batch, mismatches);
    if (mismatches) printf(" (first bad index %u: got 0x%08X, want 0x%08X)", first_bad, cpu[2][first_bad],
                           first_bad + batch * (first_bad * 3u));
    printf("\n");
    if (mismatches) return 8;

    if (verify_only) {
        printf("RESULT: PASS - RADV ran the vecadd_u32 kernel bit-exactly on %u elements, %u-dispatch chain\n",
               elements, batch);
        return 0;
    }

    /* ---- N iterations of submit-to-fence ---- */
    double *lat = (double *)calloc((size_t)iters, sizeof(double));
    if (!lat) return 5;
    int measured = 0;
    for (int i = 0; i < iters; i++) {
        ((PFN_vkResetFences)G("vkResetFences"))(dev, 1, &fence);
        const double t0 = now_ms();
        if (((PFN_vkQueueSubmit)G("vkQueueSubmit"))(queue, 1, &si, fence) != VK_SUCCESS) break;
        if (((PFN_vkWaitForFences)G("vkWaitForFences"))(dev, 1, &fence, VK_TRUE, 2000000000ull) != VK_SUCCESS)
            break;
        lat[measured++] = now_ms() - t0;
    }
    if (measured == 0) { free(lat); fprintf(stderr, "%s: nothing measured\n", argv[0]); return 7; }
    qsort(lat, (size_t)measured, sizeof(double), cmp_double);
    const double median = lat[measured / 2];
    printf("latency: %d/%d submissions, median %.3f ms, min %.3f ms, max %.3f ms\n", measured, iters, median,
           lat[0], lat[measured - 1]);
    free(lat);

    /* The result must still be correct after the timing loop. */
    __sync_synchronize();
    uint32_t late = 0;
    for (uint32_t i = 0; i < elements; i++) if (cpu[2][i] != i + batch * (i * 3u)) late++;
    if (late) { fprintf(stderr, "%s: %u elements wrong after the timing loop\n", argv[0], late); return 8; }

    printf("RESULT: PASS - %u elements bit-exact, %u-dispatch chain, %d submissions, median %.3f ms\n", elements,
           batch, measured, median);
    return 0;
}
