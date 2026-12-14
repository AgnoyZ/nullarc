/*
 * vk_imageblock_cmp.c — isolated 780M Vulkan compute comparison for Item 35.
 *
 * Runs a small compute shader translated from AIR (the synthetic 2x2 per-lane
 * imageblock fixture) through the NVMTL RADV ICD, and compares the output
 * buffer against a CPU reference model of the imageblock linearisation.
 *
 * Safety: compute only, one 18x1x1 dispatch, a single 4 KiB storage buffer,
 * no NN/CoreML, no system file touched. VK_EXT_subgroup_size_control is used
 * to require a Wave32 subgroup when the driver offers it.
 *
 * Usage: vk_imageblock_cmp <shader.spv> [cells]
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define CHECK(expr)                                                                    \
    do {                                                                               \
        VkResult r_ = (expr);                                                          \
        if (r_ != VK_SUCCESS) {                                                        \
            fprintf(stderr, "%s failed: %d\n", #expr, (int)r_);                        \
            return 1;                                                                  \
        }                                                                              \
    } while (0)

#define THREADS_X 18
#define CELL_SCALE 2

static int has_extension(VkPhysicalDevice pd, const char *name) {
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
    if (!n) return 0;
    VkExtensionProperties *props = calloc(n, sizeof(*props));
    if (!props) return 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &n, props);
    int found = 0;
    for (uint32_t i = 0; i < n; i++)
        if (strcmp(props[i].extensionName, name) == 0) found = 1;
    free(props);
    return found;
}

static uint32_t host_visible_type(VkPhysicalDevice pd, VkMemoryRequirements mr) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    const VkMemoryPropertyFlags want =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
        if ((mr.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & want) == want)
            return t;
    return UINT32_MAX;
}

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long len = ftell(f);
    if (len < 0 || (len % 4) != 0) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *data = malloc((size_t)len);
    if (!data) { fclose(f); return NULL; }
    if (fread(data, 1, (size_t)len, f) != (size_t)len) { free(data); fclose(f); return NULL; }
    fclose(f);
    *size = (size_t)len;
    return data;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <shader.spv> [cells]\n", argv[0]);
        return 2;
    }
    const uint32_t cells = argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 0) : 72;
    size_t spv_size = 0;
    uint8_t *spv = read_file(argv[1], &spv_size);
    if (!spv) {
        fprintf(stderr, "cannot read %s\n", argv[1]);
        return 2;
    }
    alarm(60);

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "item35-imageblock-cmp",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, NULL, &inst));

    uint32_t ndev = 0;
    CHECK(vkEnumeratePhysicalDevices(inst, &ndev, NULL));
    if (ndev == 0) { fprintf(stderr, "no Vulkan physical device\n"); return 1; }
    VkPhysicalDevice pds[8];
    if (ndev > 8) ndev = 8;
    CHECK(vkEnumeratePhysicalDevices(inst, &ndev, pds));
    VkPhysicalDevice pd = pds[0];

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    printf("device: %s (vendor 0x%04x device 0x%04x)\n", props.deviceName, props.vendorID, props.deviceID);

    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, NULL);
    VkQueueFamilyProperties qf[16];
    if (qn > 16) qn = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf);
    uint32_t qfam = 0;
    for (uint32_t q = 0; q < qn; q++)
        if ((qf[q].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            qfam = q;
            break;
        }
    printf("compute queue family: %u\n", qfam);

    int subgroup_control = has_extension(pd, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
    VkPhysicalDeviceSubgroupSizeControlFeaturesEXT ssc_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES_EXT,
    };
    VkPhysicalDeviceSubgroupSizeControlPropertiesEXT ssc_props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES_EXT,
    };
    VkPhysicalDeviceProperties2 p2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &ssc_props,
    };
    vkGetPhysicalDeviceProperties2(pd, &p2);
    if (subgroup_control) {
        VkPhysicalDeviceFeatures2 f2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = &ssc_feature,
        };
        vkGetPhysicalDeviceFeatures2(pd, &f2);
    }
    int require_wave32 = 0;
    if (subgroup_control && ssc_feature.subgroupSizeControl &&
        (ssc_props.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) &&
        ssc_props.minSubgroupSize <= 32 && 32 <= ssc_props.maxSubgroupSize)
        require_wave32 = 1;
    printf("subgroup size control: %s; sizes %u..%u; requiring Wave32: %s\n",
           subgroup_control ? "yes" : "no", ssc_props.minSubgroupSize, ssc_props.maxSubgroupSize,
           require_wave32 ? "yes" : "no");

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = qfam,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    const char *exts[1] = {VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = subgroup_control ? 1u : 0u,
        .ppEnabledExtensionNames = subgroup_control ? exts : NULL,
    };
    if (require_wave32) {
        ssc_feature.subgroupSizeControl = VK_TRUE;
        ssc_feature.computeFullSubgroups = VK_FALSE;
        dci.pNext = &ssc_feature;
    }
    VkDevice dev;
    VkResult devr = vkCreateDevice(pd, &dci, NULL, &dev);
    if (devr != VK_SUCCESS && require_wave32) {
        fprintf(stderr, "device creation with subgroup size control failed (%d); retrying without\n", (int)devr);
        require_wave32 = 0;
        dci.pNext = NULL;
        dci.enabledExtensionCount = 0;
        dci.ppEnabledExtensionNames = NULL;
        devr = vkCreateDevice(pd, &dci, NULL, &dev);
    }
    if (devr != VK_SUCCESS) { fprintf(stderr, "vkCreateDevice failed: %d\n", (int)devr); return 1; }

    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spv_size,
        .pCode = (const uint32_t *)spv,
    };
    VkShaderModule sm;
    CHECK(vkCreateShaderModule(dev, &smci, NULL, &sm));

    VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkDescriptorSetLayout dsl;
    CHECK(vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl));
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &dsl,
    };
    VkPipelineLayout pl;
    CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));

    VkSpecializationMapEntry entries[3] = {
        {.constantID = 0, .offset = 0, .size = sizeof(uint32_t)},
        {.constantID = 1, .offset = sizeof(uint32_t), .size = sizeof(uint32_t)},
        {.constantID = 2, .offset = 2 * sizeof(uint32_t), .size = sizeof(uint32_t)},
    };
    uint32_t local[3] = {THREADS_X, 1, 1};
    VkSpecializationInfo spec = {
        .mapEntryCount = 3,
        .pMapEntries = entries,
        .dataSize = sizeof(local),
        .pData = local,
    };
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT required = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT,
        .requiredSubgroupSize = 32,
    };
    VkPipelineShaderStageCreateInfo stage = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_COMPUTE_BIT,
        .module = sm,
        .pName = "main",
        .pSpecializationInfo = &spec,
        .pNext = require_wave32 ? &required : NULL,
    };
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = stage,
        .layout = pl,
    };
    VkPipeline pipe;
    CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe));
    printf("compute pipeline compiled (local size %ux1x1, cell scale %u, width %u)\n",
           THREADS_X, CELL_SCALE, THREADS_X * CELL_SCALE);

    const uint64_t sentinel = 0xDEADBEEFCAFEF00DULL;
    VkDeviceSize bytes = (VkDeviceSize)cells * sizeof(uint64_t);
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
    };
    VkBuffer buf;
    CHECK(vkCreateBuffer(dev, &bci, NULL, &buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, buf, &mr);
    uint32_t type = host_visible_type(pd, mr);
    if (type == UINT32_MAX) { fprintf(stderr, "no host-visible coherent memory type\n"); return 1; }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = type,
    };
    VkDeviceMemory mem;
    CHECK(vkAllocateMemory(dev, &mai, NULL, &mem));
    CHECK(vkBindBufferMemory(dev, buf, mem, 0));
    uint64_t *data;
    CHECK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&data));
    for (uint32_t i = 0; i < cells; i++) data[i] = sentinel;

    VkDescriptorPoolSize ps = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1};
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &ps,
    };
    VkDescriptorPool dp;
    CHECK(vkCreateDescriptorPool(dev, &dpci, NULL, &dp));
    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dp,
        .descriptorSetCount = 1,
        .pSetLayouts = &dsl,
    };
    VkDescriptorSet ds;
    CHECK(vkAllocateDescriptorSets(dev, &dsai, &ds));
    VkDescriptorBufferInfo dbi = {.buffer = buf, .offset = 0, .range = VK_WHOLE_SIZE};
    VkWriteDescriptorSet wds = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = ds,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &dbi,
    };
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);

    VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = qfam};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(dev, &cpi, NULL, &pool));
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cb;
    CHECK(vkAllocateCommandBuffers(dev, &cbai, &cb));
    VkCommandBufferBeginInfo cbbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    CHECK(vkBeginCommandBuffer(cb, &cbbi));
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    vkCmdDispatch(cb, 1, 1, 1);
    CHECK(vkEndCommandBuffer(cb));

    VkQueue q;
    vkGetDeviceQueue(dev, qfam, 0, &q);
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CHECK(vkCreateFence(dev, &fci, NULL, &fence));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    CHECK(vkQueueSubmit(q, 1, &si, fence));
    VkResult wr = vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull);
    if (wr != VK_SUCCESS) {
        fprintf(stderr, "dispatch did not finish in 5 s (%d); leaving the GPU alone\n", (int)wr);
        _exit(3);
    }
    printf("dispatch completed\n");

    uint32_t good = 0, first_bad = UINT32_MAX;
    for (uint32_t i = 0; i < cells; i++) {
        if (data[i] == (uint64_t)i) {
            good++;
        } else if (first_bad == UINT32_MAX) {
            first_bad = i;
        }
    }
    printf("result: %u/%u cells hold their own linear index", good, cells);
    if (first_bad != UINT32_MAX)
        printf("; first mismatch out[%u]=0x%016llx expected 0x%016llx", first_bad,
               (unsigned long long)data[first_bad], (unsigned long long)first_bad);
    printf("\n");
    printf("item35 gpu comparison: %s\n", good == cells ? "PASS" : "FAIL");

    vkDeviceWaitIdle(dev);
    vkDestroyFence(dev, fence, NULL);
    vkDestroyCommandPool(dev, pool, NULL);
    vkDestroyDescriptorPool(dev, dp, NULL);
    vkUnmapMemory(dev, mem);
    vkFreeMemory(dev, mem, NULL);
    vkDestroyBuffer(dev, buf, NULL);
    vkDestroyPipeline(dev, pipe, NULL);
    vkDestroyPipelineLayout(dev, pl, NULL);
    vkDestroyDescriptorSetLayout(dev, dsl, NULL);
    vkDestroyShaderModule(dev, sm, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    free(spv);
    return good == cells ? 0 : 1;
}
