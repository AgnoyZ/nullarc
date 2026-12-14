/*
 * phx_vk_audit.c — RADV Darwin device audit and runtime Wave32 interlock probe.
 *
 * SPDX-License-Identifier: MIT
 *
 * Usage: phx_vk_audit [--json]
 *
 * Enumerates the first Vulkan physical device, prints identity, memory heaps,
 * compute queue families and subgroup properties, then dispatches a 64-lane
 * compute shader that records the effective subgroup split.  Exit status:
 *   0  effective wave size is 32 (Wave32 interlock satisfied)
 *   2  audit could not run
 *   3  effective wave size is not 32 (STOP: do not run inference)
 *
 * The caller is responsible for pointing the loader at the verified RADV ICD
 * (VK_ICD_FILENAMES / VK_DRIVER_FILES) and for exporting RADV_PERFTEST=cswave32.
 * The tool deliberately does not mutate the environment or the driver.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "phx_vk_audit_spv.h"

#define AUDIT_BUFFER_U32 1024u
#define AUDIT_LOCAL_SIZE 64u

#define CK(expr)                                                              \
    do {                                                                      \
        VkResult r_ = (expr);                                                 \
        if (r_ != VK_SUCCESS) {                                               \
            fprintf(stderr, "phx_vk_audit: %s failed: %d\n", #expr, (int)r_); \
            return 2;                                                         \
        }                                                                     \
    } while (0)

static void json_string(const char *s) {
    putchar('"');
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            putchar('\\');
            putchar(c);
        } else if (c < 0x20) {
            printf("\\u%04x", c);
        } else {
            putchar(c);
        }
    }
    putchar('"');
}

static int has_device_local(const VkMemoryHeap *h) {
    return (h->flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
}

int main(int argc, char **argv) {
    int json = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("usage: %s [--json]\n", argv[0]);
            return 0;
        } else {
            fprintf(stderr, "phx_vk_audit: unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "phx_vk_audit",
        .applicationVersion = 1,
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    VkInstance inst;
    CK(vkCreateInstance(&ici, NULL, &inst));

    uint32_t count = 0;
    CK(vkEnumeratePhysicalDevices(inst, &count, NULL));
    if (count == 0) {
        fprintf(stderr, "phx_vk_audit: no Vulkan physical devices (check VK_ICD_FILENAMES)\n");
        vkDestroyInstance(inst, NULL);
        return 2;
    }
    VkPhysicalDevice pd;
    count = 1;
    CK(vkEnumeratePhysicalDevices(inst, &count, &pd));

    VkPhysicalDeviceDriverProperties drv = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
    };
    VkPhysicalDeviceSubgroupProperties sg = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES,
        .pNext = &drv,
    };
    VkPhysicalDeviceProperties2 p2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &sg,
    };
    vkGetPhysicalDeviceProperties2(pd, &p2);
    const VkPhysicalDeviceProperties *props = &p2.properties;

    VkPhysicalDeviceSubgroupSizeControlProperties ssc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES,
    };
    VkPhysicalDeviceProperties2 p3 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &ssc,
    };
    vkGetPhysicalDeviceProperties2(pd, &p3);

    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);

    uint32_t qcount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, NULL);
    VkQueueFamilyProperties qf[32];
    if (qcount > 32) {
        qcount = 32;
    }
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, qf);

    uint32_t compute_family = UINT32_MAX;
    for (uint32_t i = 0; i < qcount; i++) {
        if ((qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
            !(qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            compute_family = i;
            break;
        }
    }
    if (compute_family == UINT32_MAX) {
        for (uint32_t i = 0; i < qcount; i++) {
            if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                compute_family = i;
                break;
            }
        }
    }
    if (compute_family == UINT32_MAX) {
        fprintf(stderr, "phx_vk_audit: no compute queue family\n");
        vkDestroyInstance(inst, NULL);
        return 2;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = compute_family,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
    };
    VkDevice dev;
    CK(vkCreateDevice(pd, &dci, NULL, &dev));

    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(phx_vk_audit_spv),
        .pCode = phx_vk_audit_spv,
    };
    VkShaderModule sm;
    CK(vkCreateShaderModule(dev, &smci, NULL, &sm));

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
    CK(vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl));

    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &dsl,
    };
    VkPipelineLayout pl;
    CK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));

    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = sm,
            .pName = "main",
        },
        .layout = pl,
    };
    VkPipeline pipe;
    CK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe));

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = AUDIT_BUFFER_U32 * sizeof(uint32_t),
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
    };
    VkBuffer buf;
    CK(vkCreateBuffer(dev, &bci, NULL, &buf));

    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, buf, &mr);
    const VkMemoryPropertyFlags want =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t mt = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((mr.memoryTypeBits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & want) == want) {
            mt = i;
            break;
        }
    }
    if (mt == UINT32_MAX) {
        fprintf(stderr, "phx_vk_audit: no host-visible coherent memory type\n");
        return 2;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = mt,
    };
    VkDeviceMemory mem;
    CK(vkAllocateMemory(dev, &mai, NULL, &mem));
    CK(vkBindBufferMemory(dev, buf, mem, 0));

    uint32_t *data = NULL;
    CK(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&data));
    memset(data, 0xFF, AUDIT_BUFFER_U32 * sizeof(uint32_t));

    VkDescriptorPoolSize ps = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &ps,
    };
    VkDescriptorPool dp;
    CK(vkCreateDescriptorPool(dev, &dpci, NULL, &dp));

    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dp,
        .descriptorSetCount = 1,
        .pSetLayouts = &dsl,
    };
    VkDescriptorSet ds;
    CK(vkAllocateDescriptorSets(dev, &dsai, &ds));

    VkDescriptorBufferInfo dbi = {
        .buffer = buf,
        .offset = 0,
        .range = VK_WHOLE_SIZE,
    };
    VkWriteDescriptorSet wds = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = ds,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &dbi,
    };
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);

    VkCommandPoolCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = compute_family,
    };
    VkCommandPool pool;
    CK(vkCreateCommandPool(dev, &cpi, NULL, &pool));

    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cb;
    CK(vkAllocateCommandBuffers(dev, &cbai, &cb));

    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    };
    CK(vkBeginCommandBuffer(cb, &cbbi));
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    vkCmdDispatch(cb, 1, 1, 1);
    CK(vkEndCommandBuffer(cb));

    VkQueue queue;
    vkGetDeviceQueue(dev, compute_family, 0, &queue);
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CK(vkCreateFence(dev, &fci, NULL, &fence));
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };
    CK(vkQueueSubmit(queue, 1, &si, fence));
    CK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ull));

    uint32_t max_sid = 0, max_lane = 0;
    for (uint32_t i = 0; i < AUDIT_LOCAL_SIZE; i++) {
        if (data[i] > max_sid) {
            max_sid = data[i];
        }
        if (data[AUDIT_LOCAL_SIZE + i] > max_lane) {
            max_lane = data[AUDIT_LOCAL_SIZE + i];
        }
    }
    uint32_t reported_size = data[2 * AUDIT_LOCAL_SIZE + 0];
    uint32_t reported_count = data[2 * AUDIT_LOCAL_SIZE + 1];
    uint32_t marker = data[2 * AUDIT_LOCAL_SIZE + 2];
    uint32_t effective_wave = max_lane + 1;
    int marker_ok = marker == 0xC0FFEEu;
    int wave32_ok = marker_ok && effective_wave == 32 && max_sid == 1;

    if (json) {
        printf("{\"device\":");
        json_string(props->deviceName);
        printf(",\"driver\":");
        json_string(drv.driverName);
        printf(",\"driver_info\":");
        json_string(drv.driverInfo);
        printf(",\"api_version\":\"%u.%u.%u\"",
               VK_API_VERSION_MAJOR(props->apiVersion),
               VK_API_VERSION_MINOR(props->apiVersion),
               VK_API_VERSION_PATCH(props->apiVersion));
        printf(",\"vendor_id\":%u,\"device_id\":%u", props->vendorID, props->deviceID);
        printf(",\"physical_subgroup_size\":%u", sg.subgroupSize);
        printf(",\"min_subgroup_size\":%u", ssc.minSubgroupSize);
        printf(",\"max_subgroup_size\":%u", ssc.maxSubgroupSize);
        printf(",\"compute_queue_family\":%u", compute_family);
        printf(",\"compute_queue_count\":%u", qf[compute_family].queueCount);
        printf(",\"heaps\":[");
        for (uint32_t h = 0; h < mp.memoryHeapCount; h++) {
            if (h) {
                putchar(',');
            }
            printf("{\"index\":%u,\"size_mib\":%llu,\"device_local\":%s}",
                   h, (unsigned long long)(mp.memoryHeaps[h].size >> 20),
                   has_device_local(&mp.memoryHeaps[h]) ? "true" : "false");
        }
        printf("],\"effective_wave_size\":%u", effective_wave);
        printf(",\"max_subgroup_id\":%u", max_sid);
        printf(",\"max_lane\":%u", max_lane);
        printf(",\"gl_subgroup_size_reported\":%u", reported_size);
        printf(",\"gl_num_subgroups\":%u", reported_count);
        printf(",\"marker_ok\":%s", marker_ok ? "true" : "false");
        printf(",\"wave32_ok\":%s}\n", wave32_ok ? "true" : "false");
    } else {
        printf("device=%s\n", props->deviceName);
        printf("driver=%s %s\n", drv.driverName, drv.driverInfo);
        printf("api=%u.%u.%u\n",
               VK_API_VERSION_MAJOR(props->apiVersion),
               VK_API_VERSION_MINOR(props->apiVersion),
               VK_API_VERSION_PATCH(props->apiVersion));
        printf("vendor=0x%04x device=0x%04x\n", props->vendorID, props->deviceID);
        printf("physical_subgroup_size=%u\n", sg.subgroupSize);
        printf("min_subgroup_size=%u\n", ssc.minSubgroupSize);
        printf("max_subgroup_size=%u\n", ssc.maxSubgroupSize);
        printf("compute_queue_family=%u queues=%u\n",
               compute_family, qf[compute_family].queueCount);
        for (uint32_t h = 0; h < mp.memoryHeapCount; h++) {
            printf("heap%u=%lluMiB%s\n", h,
                   (unsigned long long)(mp.memoryHeaps[h].size >> 20),
                   has_device_local(&mp.memoryHeaps[h]) ? " device-local" : "");
        }
        printf("effective_wave_size=%u\n", effective_wave);
        printf("max_subgroup_id=%u\n", max_sid);
        printf("max_lane=%u\n", max_lane);
        printf("gl_subgroup_size_reported=%u\n", reported_size);
        printf("gl_num_subgroups=%u\n", reported_count);
        printf("marker_ok=%s\n", marker_ok ? "true" : "false");
        printf("wave32_ok=%s\n", wave32_ok ? "true" : "false");
    }

    if (!wave32_ok) {
        fprintf(stderr,
                "phx_vk_audit: effective Wave%u (max lane %u) — Wave32 interlock "
                "FAILED; export RADV_PERFTEST=cswave32 and re-check the ICD\n",
                effective_wave, max_lane);
    }

    return wave32_ok ? 0 : 3;
}
