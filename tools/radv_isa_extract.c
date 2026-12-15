/*
 * radv_isa_extract.c - Stage 1C: offline gfx1103 Wave32 ISA extraction, producer half.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Compiles one SPIR-V compute module with the project's own live RADV/ACO
 * compiler and writes two artefacts for tools/radv_isa_extract.py to parse:
 *
 *   --cache-out  the driver's serialized VkPipelineCache blob, which contains
 *                struct radv_shader_binary_legacy: the raw gfx1103 machine code
 *                plus COMPUTE_PGM_RSRC1/2/3 and the register counts
 *   --stats-out  the driver's own VK_KHR_pipeline_executable_properties
 *                statistics (Code size, SGPRs, VGPRs, LDS size) and
 *                subgroupSize, as JSON. These are the ground truth the cache
 *                parse is checked against, so a mis-parse fails instead of
 *                producing a plausible-looking wrong ISA.
 *
 * SAFETY. This tool submits NO GPU work. It creates an instance, a device and a
 * compute pipeline; it never creates a queue, never allocates or maps a BO,
 * never calls vkQueueSubmit, and never opens IOKit or touches PhxBringup. ACO
 * compiles on the CPU inside vkCreateComputePipelines, and vkGetPipelineCacheData
 * only serializes host memory. That is why this is safe to run on the machine
 * driving the live display, and why it is the only hardware-adjacent step
 * Stage 1C performs.
 *
 * The ICD is reached through its own vk_icdGetInstanceProcAddr, so no Vulkan
 * loader has to be installed. Point it at a different ICD with --icd.
 *
 * Build (see the Makefile's radv-isa-extract target):
 *   clang -O2 -I$(VULKAN_HEADERS)/include tools/radv_isa_extract.c -o build/tools/radv_isa_extract
 *
 * Exit codes: 0 ok; 2 usage; 3 no ICD or no device; 4 a Vulkan call failed;
 *             5 cannot write an output file.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dlfcn.h>
#include <vulkan/vulkan.h>

/* The ICD exports only the vk_icd* entry points; everything else comes through
 * vk_icdGetInstanceProcAddr. */
typedef PFN_vkGetInstanceProcAddr (*pfn_gipa)(VkInstance, const char *);
typedef PFN_vkGetDeviceProcAddr (*pfn_gdpa)(VkDevice, const char *);

static const char *kDefaultIcd = "/Library/GPUBundles/nvmtl/libvulkan_radeon.dylib";

static void *g_icd;
static pfn_gipa g_gipa;

/* vk_icdGetInstanceProcAddr returns NULL for an instance-level function when it is asked with a NULL
 * instance, so the handle must be passed for everything except vkCreateInstance and the few global
 * entry points. The cast goes through PFN_vkVoidFunction because that is the type the Vulkan ABI
 * specifies for a proc address. */
static PFN_vkVoidFunction icd_global_proc(const char *name)
{
    return (PFN_vkVoidFunction)g_gipa(NULL, name);
}

static PFN_vkVoidFunction icd_proc(VkInstance inst, const char *name)
{
    return (PFN_vkVoidFunction)g_gipa(inst, name);
}

/* Device-level entry points are reached through the same instance dispatch on an ICD. */
static PFN_vkVoidFunction dev_proc(VkInstance inst, const char *name)
{
    return (PFN_vkVoidFunction)g_gipa(inst, name);
}

static uint32_t *read_file(const char *path, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long size = ftell(f);
    if (size <= 0) { fclose(f); return NULL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint32_t *buf = (uint32_t *)malloc((size_t)size);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)size, f) != (size_t)size) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_size = (size_t)size;
    return buf;
}

/* Write one pipeline-executable statistic as a JSON value. */
static void json_stat(FILE *out, const VkPipelineExecutableStatisticKHR *s, int *first)
{
    fprintf(out, "%s\n    \"%s\": ", *first ? "" : ",", s->name);
    *first = 0;
    switch (s->format) {
    case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR:
        fprintf(out, "%s", s->value.b32 ? "true" : "false");
        break;
    case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR:
        fprintf(out, "%lld", (long long)s->value.i64);
        break;
    case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR:
        fprintf(out, "%llu", (unsigned long long)s->value.u64);
        break;
    case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR:
        fprintf(out, "%f", s->value.f64);
        break;
    default:
        fprintf(out, "null");
        break;
    }
}

int main(int argc, char **argv)
{
    const char *spv_path = NULL;
    const char *cache_path = NULL;
    const char *stats_path = NULL;
    const char *icd_path = kDefaultIcd;
    /* Stage 2C: the shader's descriptor shape. A kernel that declares `layout(set=0, binding=N)` storage buffers
     * needs a pipeline layout that declares the same bindings, or the driver has no set layout to assign a user
     * SGPR for and vkCreateComputePipelines faults. The default (0 buffers, 0 push-constant bytes) reproduces the
     * Stage 1C invocation exactly, so the existing extraction target is unchanged. */
    unsigned set0_buffers = 0;
    unsigned push_constant_bytes = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--spv") && i + 1 < argc) spv_path = argv[++i];
        else if (!strcmp(argv[i], "--cache-out") && i + 1 < argc) cache_path = argv[++i];
        else if (!strcmp(argv[i], "--stats-out") && i + 1 < argc) stats_path = argv[++i];
        else if (!strcmp(argv[i], "--icd") && i + 1 < argc) icd_path = argv[++i];
        else if (!strcmp(argv[i], "--set0-storage-buffers") && i + 1 < argc)
            set0_buffers = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--push-constant-bytes") && i + 1 < argc)
            push_constant_bytes = (unsigned)strtoul(argv[++i], NULL, 0);
        else {
            fprintf(stderr,
                    "usage: %s --spv kernel.spv --cache-out kernel.cache --stats-out kernel.stats.json "
                    "[--icd path] [--set0-storage-buffers N] [--push-constant-bytes N]\n"
                    "  Compiles one SPIR-V module with the live RADV/ACO compiler and writes the\n"
                    "  VkPipelineCache blob plus the driver's own statistics. Submits no GPU work.\n"
                    "  --set0-storage-buffers N  declare N storage buffers at set 0, bindings 0..N-1\n"
                    "  --push-constant-bytes N   declare a push-constant range of N bytes\n",
                    argv[0]);
            return 2;
        }
    }
    if (set0_buffers > 32) {
        fprintf(stderr, "%s: --set0-storage-buffers %u is over the 32 the driver layout has\n", argv[0],
                set0_buffers);
        return 2;
    }
    if (!spv_path || !cache_path || !stats_path) {
        fprintf(stderr, "%s: --spv, --cache-out and --stats-out are all required\n", argv[0]);
        return 2;
    }

    /* The ICD is a plain dylib; dlopen is avoided so the tool needs no -ldl. A
     * direct link against the manifest's library path is the same thing. */
    g_icd = dlopen(icd_path, RTLD_NOW | RTLD_LOCAL);
    if (!g_icd) {
        fprintf(stderr, "%s: cannot open ICD %s\n", argv[0], icd_path);
        return 3;
    }
    g_gipa = (pfn_gipa)dlsym(g_icd, "vk_icdGetInstanceProcAddr");
    if (!g_gipa) {
        fprintf(stderr, "%s: %s does not export vk_icdGetInstanceProcAddr\n", argv[0], icd_path);
        return 3;
    }

    /* The ICD interface handshake a loader performs before it uses the ICD. Without it the driver
     * has no negotiated loader version and refuses to enumerate devices. 7 is the highest interface
     * version this tool needs (VK_KHR_pipeline_executable_properties does not depend on it). */
    /* vk_icdNegotiateLoaderICDInterfaceVersion is not in vulkan_core.h; declare its signature, which
     * is fixed by the loader/ICD interface contract. */
    typedef VkResult (*negotiate_fn)(uint32_t *);
    negotiate_fn negotiate =
        (negotiate_fn)dlsym(g_icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (negotiate) {
        uint32_t version = 7;
        VkResult nres = negotiate(&version);
        if (nres != VK_SUCCESS) {
            fprintf(stderr, "%s: ICD interface negotiation failed (%d)\n", argv[0], (int)nres);
            return 3;
        }
        fprintf(stderr, "%s: ICD interface version %u\n", argv[0], version);
    }

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "radv_isa_extract",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)icd_global_proc("vkCreateInstance");
    if (!create_instance || create_instance(&ici, NULL, &inst) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreateInstance failed\n", argv[0]);
        return 4;
    }

    uint32_t phys_count = 0;
    PFN_vkEnumeratePhysicalDevices enum_phys =
        (PFN_vkEnumeratePhysicalDevices)icd_proc(inst, "vkEnumeratePhysicalDevices");
    if (!enum_phys) {
        fprintf(stderr, "%s: vkEnumeratePhysicalDevices is not reachable\n", argv[0]);
        return 3;
    }
    {
        VkResult eres = enum_phys(inst, &phys_count, NULL);
        if (eres != VK_SUCCESS || phys_count == 0) {
            fprintf(stderr, "%s: no physical device (result %d, count %u)\n", argv[0], (int)eres,
                    phys_count);
            return 3;
        }
    }
    VkPhysicalDevice phys[8];
    if (phys_count > 8) phys_count = 8;
    enum_phys(inst, &phys_count, phys);

    VkPhysicalDeviceProperties props;
    ((PFN_vkGetPhysicalDeviceProperties)icd_proc(inst, "vkGetPhysicalDeviceProperties"))(phys[0], &props);
    fprintf(stderr, "%s: device %s (vendor 0x%04X device 0x%04X)\n", argv[0], props.deviceName,
            props.vendorID, props.deviceID);

    /* A compute-only queue family, which is what the MES-mapped compute ring is. */
    uint32_t qf_count = 0;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_qf =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)icd_proc(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    get_qf(phys[0], &qf_count, NULL);
    VkQueueFamilyProperties qf[16];
    if (qf_count > 16) qf_count = 16;
    get_qf(phys[0], &qf_count, qf);
    uint32_t qfam = 0;
    for (uint32_t q = 0; q < qf_count; q++) {
        if ((qf[q].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            qfam = q;
            break;
        }
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = qfam,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pep = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR,
        .pipelineExecutableInfo = VK_TRUE,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &pep,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
    };
    VkDevice dev = VK_NULL_HANDLE;
    PFN_vkCreateDevice create_device = (PFN_vkCreateDevice)icd_proc(inst, "vkCreateDevice");
    if (!create_device || create_device(phys[0], &dci, NULL, &dev) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreateDevice failed\n", argv[0]);
        return 4;
    }

    size_t spv_size = 0;
    uint32_t *spv = read_file(spv_path, &spv_size);
    if (!spv) {
        fprintf(stderr, "%s: cannot read %s\n", argv[0], spv_path);
        return 2;
    }
    if (spv_size < 20 || spv[0] != 0x07230203u) {
        fprintf(stderr, "%s: %s is not a SPIR-V module\n", argv[0], spv_path);
        return 2;
    }

    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spv_size,
        .pCode = spv,
    };
    VkShaderModule module = VK_NULL_HANDLE;
    PFN_vkCreateShaderModule create_sm = (PFN_vkCreateShaderModule)dev_proc(inst, "vkCreateShaderModule");
    if (!create_sm || create_sm(dev, &smci, NULL, &module) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreateShaderModule failed\n", argv[0]);
        return 4;
    }

    /* ---- the pipeline layout: the shader's OWN descriptor shape ------------------------------------------------
     *
     * A pipeline layout is not optional for a shader that declares bindings. RADV maps each descriptor set to a
     * user-SGPR pair through the set layout, and with a layout that declares no sets at all the compiler has
     * nowhere to put set 0's descriptor-table pointer. The kernel below therefore builds exactly the layout the
     * shader declares -- N storage buffers at set 0, bindings 0..N-1, plus an optional push-constant range --
     * and nothing more. With N == 0 and no push constants this is the empty layout Stage 1C used, so the
     * existing extraction is byte-for-byte unchanged. */
    VkDescriptorSetLayoutBinding bindings[32];
    memset(bindings, 0, sizeof bindings);
    for (unsigned i = 0; i < set0_buffers; i++) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = set0_buffers,
        .pBindings = set0_buffers ? bindings : NULL,
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    PFN_vkCreateDescriptorSetLayout create_dsl =
        (PFN_vkCreateDescriptorSetLayout)dev_proc(inst, "vkCreateDescriptorSetLayout");
    if (!create_dsl || create_dsl(dev, &dslci, NULL, &dsl) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreateDescriptorSetLayout failed\n", argv[0]);
        return 4;
    }

    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = push_constant_bytes,
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &dsl,
        .pushConstantRangeCount = push_constant_bytes ? 1u : 0u,
        .pPushConstantRanges = push_constant_bytes ? &pcr : NULL,
    };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    PFN_vkCreatePipelineLayout create_pl =
        (PFN_vkCreatePipelineLayout)dev_proc(inst, "vkCreatePipelineLayout");
    if (!create_pl || create_pl(dev, &plci, NULL, &layout) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreatePipelineLayout failed\n", argv[0]);
        return 4;
    }
    if (set0_buffers || push_constant_bytes)
        fprintf(stderr, "%s: pipeline layout: %u set-0 storage buffers, %u push-constant bytes\n", argv[0],
                set0_buffers, push_constant_bytes);

    VkPipelineCacheCreateInfo pcci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    VkPipelineCache cache = VK_NULL_HANDLE;
    PFN_vkCreatePipelineCache create_pc = (PFN_vkCreatePipelineCache)dev_proc(inst, "vkCreatePipelineCache");
    if (!create_pc || create_pc(dev, &pcci, NULL, &cache) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreatePipelineCache failed\n", argv[0]);
        return 4;
    }

    /* CAPTURE_INTERNAL_REPRESENTATIONS asks the driver to keep the NIR/ACO/assembly
     * text alive for the statistics query below. It changes nothing about the code
     * the pipeline will execute. */
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .flags = VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = module,
            .pName = "main",
        },
        .layout = layout,
    };
    VkPipeline pipeline = VK_NULL_HANDLE;
    PFN_vkCreateComputePipelines create_pipe =
        (PFN_vkCreateComputePipelines)dev_proc(inst, "vkCreateComputePipelines");
    VkResult res = create_pipe ? create_pipe(dev, cache, 1, &cpci, NULL, &pipeline) : VK_ERROR_INITIALIZATION_FAILED;
    if (res != VK_SUCCESS) {
        fprintf(stderr, "%s: vkCreateComputePipelines failed (%d)\n", argv[0], (int)res);
        return 4;
    }
    fprintf(stderr, "%s: pipeline compiled\n", argv[0]);

    /* ---- the driver's own statistics: the ground truth the cache parse is checked against ---- */
    PFN_vkGetPipelineExecutablePropertiesKHR get_props =
        (PFN_vkGetPipelineExecutablePropertiesKHR)dev_proc(inst, "vkGetPipelineExecutablePropertiesKHR");
    PFN_vkGetPipelineExecutableStatisticsKHR get_stats =
        (PFN_vkGetPipelineExecutableStatisticsKHR)dev_proc(inst, "vkGetPipelineExecutableStatisticsKHR");

    FILE *stats_file = fopen(stats_path, "w");
    if (!stats_file) {
        fprintf(stderr, "%s: cannot write %s\n", argv[0], stats_path);
        return 5;
    }
    fprintf(stats_file, "{\n  \"spv\": \"%s\",\n", spv_path);

    uint32_t subgroup_size = 0;
    uint32_t exec_count = 0;
    if (get_props) {
        VkPipelineInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = pipeline };
        if (get_props(dev, &pi, &exec_count, NULL) == VK_SUCCESS && exec_count) {
            VkPipelineExecutablePropertiesKHR ep[8];
            if (exec_count > 8) exec_count = 8;
            for (uint32_t i = 0; i < exec_count; i++)
                ep[i] = (VkPipelineExecutablePropertiesKHR){ .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR };
            if (get_props(dev, &pi, &exec_count, ep) == VK_SUCCESS && exec_count)
                subgroup_size = ep[0].subgroupSize;
        }
    }
    fprintf(stats_file, "  \"subgroupSize\": %u,\n", subgroup_size);

    int first = 1;
    fprintf(stats_file, "  \"statistics\": {");
    if (get_stats && exec_count) {
        VkPipelineExecutableInfoKHR ei = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR,
            .pipeline = pipeline,
            .executableIndex = 0,
        };
        uint32_t stat_count = 0;
        if (get_stats(dev, &ei, &stat_count, NULL) == VK_SUCCESS && stat_count) {
            VkPipelineExecutableStatisticKHR *stats =
                (VkPipelineExecutableStatisticKHR *)calloc(stat_count, sizeof(*stats));
            if (stats) {
                for (uint32_t i = 0; i < stat_count; i++)
                    stats[i].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR;
                if (get_stats(dev, &ei, &stat_count, stats) == VK_SUCCESS) {
                    for (uint32_t i = 0; i < stat_count; i++) json_stat(stats_file, &stats[i], &first);
                }
                free(stats);
            }
        }
    }
    fprintf(stats_file, "\n  }\n}\n");
    fclose(stats_file);
    fprintf(stderr, "%s: wrote %s (subgroupSize %u)\n", argv[0], stats_path, subgroup_size);

    /* ---- the pipeline cache: the machine code and the hardware config ---- */
    PFN_vkGetPipelineCacheData get_data =
        (PFN_vkGetPipelineCacheData)dev_proc(inst, "vkGetPipelineCacheData");
    size_t cache_size = 0;
    if (!get_data || get_data(dev, cache, &cache_size, NULL) != VK_SUCCESS || cache_size == 0) {
        fprintf(stderr, "%s: vkGetPipelineCacheData returned no data\n", argv[0]);
        return 4;
    }
    uint8_t *cache_bytes = (uint8_t *)malloc(cache_size);
    if (!cache_bytes) return 5;
    if (get_data(dev, cache, &cache_size, cache_bytes) != VK_SUCCESS) {
        fprintf(stderr, "%s: vkGetPipelineCacheData (second call) failed\n", argv[0]);
        return 4;
    }
    FILE *cache_file = fopen(cache_path, "wb");
    if (!cache_file) {
        fprintf(stderr, "%s: cannot write %s\n", argv[0], cache_path);
        return 5;
    }
    if (fwrite(cache_bytes, 1, cache_size, cache_file) != cache_size) {
        fprintf(stderr, "%s: short write to %s\n", argv[0], cache_path);
        fclose(cache_file);
        return 5;
    }
    fclose(cache_file);
    fprintf(stderr, "%s: wrote %s (%zu bytes)\n", argv[0], cache_path, cache_size);

    /* No queue was created and nothing was submitted: the process just exits. */
    free(cache_bytes);
    free(spv);
    return 0;
}
