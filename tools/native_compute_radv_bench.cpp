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
#include <vulkan/vulkan.h>

#include "nvmtl_gfx1103_vecadd_spv.h"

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

int main(int argc, char **argv)
{
    int iters = 50;
    uint32_t elements = 4096;
    uint32_t batch = 1;
    int verify_only = 0;
    int no_submit = 0;
    const char *icd = kDefaultIcd;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--iters") && i + 1 < argc) iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--elements") && i + 1 < argc) elements = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--batch") && i + 1 < argc) batch = (uint32_t)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--verify-only")) verify_only = 1;
        else if (!strcmp(argv[i], "--no-submit")) no_submit = 1;
        else if (!strcmp(argv[i], "--icd") && i + 1 < argc) icd = argv[++i];
        else {
            fprintf(stderr, "usage: %s [--iters N] [--elements N] [--batch N] [--verify-only] [--no-submit]\n",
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
